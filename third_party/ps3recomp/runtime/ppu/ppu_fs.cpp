/*
 * ps3recomp - cellFs VFS (sys_fs HLE)
 *
 * Backs the game's file I/O with the real host filesystem so it can load its
 * data/config/assets. Guest PS3 paths (/dev_bdvd/..., /app_home/..., /dev_hdd0,
 * etc.) are translated to a host root (the game directory that contains
 * PS3_GAME), set by the boot harness from the EBOOT path (or $PS3_VFS_ROOT).
 *
 * Only the calls the boot actually imports are implemented:
 *   cellFsOpen/Close/Read/Write/Lseek/Stat/Fstat/Opendir/Readdir/Closedir/
 *   Mkdir/Rmdir/Unlink/Fsync.
 *
 * Context-aware HLE: guest pointers (path, buffers, out params) are read/written
 * through vm_base in big-endian.
 */
#define PPU_NO_INLINE_STORES   /* declares its own out-of-line vm_write32/64 below */
#include "ppu_recomp.h"      /* ppu_context */
#include "../../libs/filesystem/edat.h"
#include "ps3emu/nid.h"      /* ps3_compute_nid */
#include "ps3emu/guest_call.h" /* ps3_invoke_guest: AIO completion is a guest OPD */
#include "sdata_decrypt.h"   /* SDATA/EDAT (NPD) decryption for cellFsSdataOpen */
#include "ps3emu/ps3_perf.h"  /* PS3RECOMP_PERF: reads over 20 ms */
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <errno.h>
#include <mutex>
#include <atomic>
#include <sys/stat.h>
#include <limits.h>
#ifndef PATH_MAX
#define PATH_MAX 4096
#endif
#include "../platform/win32_dirent.h"   /* <dirent.h>, or a Win32 stand-in */

/* Guest-resolving host backtrace (ppu_loader.cpp). Must be declared at file scope:
 * `extern "C"` inside a function body is ill-formed in C++. */
extern "C" void ydkj_host_bt(const char* tag);
#include <fcntl.h>
#ifdef _WIN32
#include <io.h>          /* open/close on MinGW */
#else
#include <unistd.h>
#endif
#ifndef O_BINARY
#define O_BINARY 0       /* POSIX has no text/binary distinction */
#endif

/* 64-bit file offsets and sizes. Windows is LLP64: `long` is 32 bits, so
 * fseek(long)/ftell and `struct stat` (st_size is a 32-bit _off_t on MinGW, and
 * stat() is stat64i32) cannot express a file past 2 GiB. Disc archives are
 * routinely bigger: Lseek truncated the offset, Fstat's size came from ftell's
 * overflow result and Stat's from the 32-bit wrapper, and what those return
 * differs between CRTs: MinGW-w64's own stat() wrapper (msvcrt builds) fails
 * with EOVERFLOW, UCRT's _stat64i32 (llvm-mingw) returns the size truncated, so
 * the same title took different paths depending on the toolchain. POSIX LP64
 * is unaffected. */
#ifdef _WIN32
#  define FS_SEEK64(f, o, w) _fseeki64((f), (int64_t)(o), (w))
#  define FS_TELL64(f)       ((int64_t)_ftelli64(f))
typedef struct _stat64 fs_stat64_t;
/* _stat64 rejects a trailing slash (MinGW's stat wrapper stripped it). */
static int FS_STAT64(const char* p, fs_stat64_t* s)
{
    char t[1100]; size_t n = strlen(p);
    if (n >= sizeof t) return _stat64(p, s);
    memcpy(t, p, n + 1);
    while (n > 1 && (t[n - 1] == '/' || t[n - 1] == '\\') && t[n - 2] != ':') t[--n] = 0;
    return _stat64(t, s);
}
#else
#  define FS_SEEK64(f, o, w) fseeko((f), (off_t)(o), (w))
#  define FS_TELL64(f)       ((int64_t)ftello(f))
#  define FS_STAT64(p, s)    stat((p), (s))
typedef struct stat fs_stat64_t;
#endif

extern "C" uint8_t* vm_base;
extern "C" void ppu_guest_caller(char* out, size_t n);
extern "C" uint32_t ppu_vm_size;
extern "C" void     ps3_hle_register_ctx(uint32_t nid, const char* name, void (*fn)(ppu_context*));
extern "C" void     vm_write32(uint64_t a, uint32_t v);
extern "C" void     vm_write64(uint64_t a, uint64_t v);
#include "../platform/win32_backtrace.h"   /* RtlCaptureStackBackTrace / GetModuleHandleA on POSIX */
#include "ps3emu/log_first.h"

/* Host root that the PS3 mount points map into (dir containing PS3_GAME). */
extern "C" const char* ppu_vfs_root = ".";

/* CELL_FS return / mode / flag constants. */
#define CELL_OK              0
#define CELL_FS_ENOENT       (-2147418106)   /* 0x80010006 -- was -2147418090, which is 0x80010016 = CELL_ENOTCONN, not ENOENT */
#define CELL_FS_EISDIR       (-2147418094)   /* 0x80010012 */
#define CELL_FS_EIO          (-2147418111)
#define CELL_FS_ENOSYS       (-2147418109)   /* 0x80010003 */
#define CELL_FS_EFAULT       (-2147418099)   /* 0x8001000D */
#define CELL_FS_EBADF        (-2147418070)   /* 0x8001002A */
#define CELL_FS_S_IFDIR      0x4000u
#define CELL_FS_S_IFREG      0x8000u
#define CELL_FS_O_RDONLY     0
#define CELL_FS_O_WRONLY     1
#define CELL_FS_O_RDWR       2
/* Open flags: the PS3 SDK values (octal), byte for byte the set
 * libs/filesystem/cellFs.h declares. The hex guesses that used to be here
 * (O_CREAT 0x0200, O_TRUNC 0x0400, O_APPEND 0x0100) put the right numbers on
 * the wrong names -- 0x200 and 0x400 are TRUNC and APPEND, not CREAT and
 * TRUNC -- so a title opening a file with O_RDWR|O_CREAT (flags 0x42 =
 * 000002 | 000100) hit an unnamed bit and got a plain read-only open; the file
 * was never created. */
#define CELL_FS_O_CREAT      0x0040   /* 000100 */
#define CELL_FS_O_TRUNC      0x0200   /* 001000 */
#define CELL_FS_O_APPEND     0x0400   /* 002000 */
#define CELL_FS_O_EXCL       0x0080   /* 000200 */
#define CELL_FS_SEEK_SET     0
#define CELL_FS_SEEK_CUR     1
#define CELL_FS_SEEK_END     2
#define CELL_FS_TYPE_DIR     1
#define CELL_FS_TYPE_REG     2

/* ---- guest memory string helpers ---- */
static void guest_strcpy(char* dst, uint32_t gaddr, size_t cap)
{
    size_t i = 0;
    for (; i < cap - 1; i++) {
        if (ppu_vm_size && gaddr + i >= ppu_vm_size) break;
        char c = (char)vm_base[gaddr + i];
        if (!c) break;
        dst[i] = c;
    }
    dst[i] = 0;
}

/* Defined in runtime/syscalls/sys_fs.c -- shared by all three path
 * translators. (extern "C" is ill-formed at block scope.) */
extern "C" void ps3_vfs_ps3game_fallback(char* path, size_t cap);

/* Translate a guest path to a host path under ppu_vfs_root. Known PS3 mount
 * prefixes are stripped; the rest is appended to the root. */
static void host_path(char* out, size_t cap, const char* guest)
{
    const char* rel = guest;
    /* Optional loose-file mod overlay (PS3_MOD_ROOT): checked for read-only
     * lookups before PS3_HDD0_ROOT and ppu_vfs_root. Never touches dev_bdvd
     * or writable fs_target_of() paths. */
    static const char* mod_root = nullptr; static int mod_init = 0;
    if (!mod_init) { mod_root = getenv("PS3_MOD_ROOT"); mod_init = 1; }
    if (mod_root && *mod_root && guest[0] == '/') {
        char cand[1100];
        snprintf(cand, sizeof cand, "%s/%s", mod_root, guest + 1);
        for (char* p = cand; *p; p++) if (*p == '\\') *p = '/';
        struct stat st;
        if (stat(cand, &st) == 0 && !S_ISDIR(st.st_mode)) {
            snprintf(out, cap, "%s", cand);
            return;
        }
    }
    /* /dev_hdd0 overlays the installed game-update dir (a disc title patched to
     * e.g. v1.30 runs the update's EBOOT and reads its patchN.farc from
     * /dev_hdd0/game/<title>/), mirroring the PS3/RPCS3 layout: base data on
     * /dev_bdvd (disc), update data on /dev_hdd0. Set PS3_HDD0_ROOT to the host
     * dir that /dev_hdd0 maps into (the one containing game/<title>/). */
    static const char* hdd0_root = nullptr; static int hdd0_init = 0;
    if (!hdd0_init) { hdd0_root = getenv("PS3_HDD0_ROOT"); hdd0_init = 1; }
    if (hdd0_root && strncmp(guest, "/dev_hdd0/", 10) == 0) {
        snprintf(out, cap, "%s/%s", hdd0_root, guest + 10);
        for (char* p = out; *p; p++) if (*p == '\\') *p = '/';
        return;
    }

    /* /dev_hdd1 is the CACHE partition (cellSysCacheMount mounts it), and it
     * must be WRITABLE and separate from the disc mount: without its own root
     * the mount table below resolves /dev_hdd1 to <ppu_vfs_root>/cache/..., i.e.
     * into the read-only disc tree, so a title's first cache open fails and it
     * never creates its media threads. PS3_HDD1_ROOT selects the host dir, the
     * same convention as PS3_HDD0_ROOT. */
    static const char* hdd1_root = nullptr; static int hdd1_init = 0;
    if (!hdd1_init) { hdd1_root = getenv("PS3_HDD1_ROOT"); hdd1_init = 1; }
    if (hdd1_root && *hdd1_root && strncmp(guest, "/dev_hdd1/", 10) == 0) {
        snprintf(out, cap, "%s/%s", hdd1_root, guest + 10);
        for (char* p = out; *p; p++) if (*p == '\\') *p = '/';
        return;
    }

    /* /dev_flash is FIRMWARE, not game data — mapping it into the game root (the
     * old behaviour) makes every firmware lookup miss. YDKJ's FMOD asks for
     * /dev_flash/sys/external/flashMP3.pic and, on a miss, prints "mp3 failed to
     * load MP3 codec (are you using the correct flash?)" and then crashes.
     * Serve it from a real dev_flash tree instead ($PS3_DEV_FLASH, else RPCS3's). */
    if (strncmp(guest, "/dev_flash/", 11) == 0) {
        const char* fw = getenv("PS3_DEV_FLASH");
        if (!fw || !*fw) fw = "D:/recomp/tools/rpcs3/dev_flash";
        snprintf(out, cap, "%s/%s", fw, guest + 11);
        for (char* p = out; *p; p++) if (*p == '\\') *p = '/';
        return;
    }

    static const char* mounts[] = {
        "/dev_bdvd/", "/app_home/", "/dev_hdd0/", "/dev_hdd1/",
        "/dev_flash/", "/host_root/", "/dev_usb000/", "/dev_usb/"
    };
    for (size_t i = 0; i < sizeof(mounts)/sizeof(mounts[0]); i++) {
        size_t n = strlen(mounts[i]);
        if (strncmp(guest, mounts[i], n) == 0) { rel = guest + n; break; }
        /* Every mount above ends in '/', so a BARE device root never matched
         * its own mount: "/dev_bdvd" is not a prefix-match for "/dev_bdvd/".
         * It fell through to the strip-leading-slash case and resolved to
         * <root>/dev_bdvd, which does not exist -- so a title that opendirs or
         * stats the device to check the medium is present reads it as "no
         * disc". YDKJ does exactly that, 27 times a boot, and consequently
         * loaded none of its Scaleform UI or FMOD banks: no logos, no legal
         * screen, just a clear colour.
         *
         * libs/filesystem/cellFs.c already carries this fix (Tokyo Jungle hit
         * the same wall and retried forever); ppu_fs is the other half of the
         * split filesystem and never got it. Map the bare root to the mount
         * directory itself. */
        if (n > 1 && strncmp(guest, mounts[i], n - 1) == 0 && guest[n - 1] == '\0') {
            rel = guest + n - 1;   /* points at the NUL -> <root>/ */
            break;
        }
    }
    if (rel == guest && guest[0] == '/') rel = guest + 1;   /* strip leading '/' */
    snprintf(out, cap, "%s/%s", ppu_vfs_root, rel);
    for (char* p = out; *p; p++) if (*p == '\\') *p = '/';
    ps3_vfs_ps3game_fallback(out, cap);
}

/* ---- fd / dir handle tables ---- */
#define FS_MAX 256
static FILE* g_files[FS_MAX];
static uint8_t g_fd_usm[FS_MAX];
static char    g_fd_path[FS_MAX][192];   /* guest path per fd (diagnostics) */   /* 1 if this fd is an open .usm movie (read tracker) */
static DIR*  g_dirs[FS_MAX];
/* Last transfer direction on each fd's stream: 0 none, 1 read, 2 write.
 *
 * C allows a read after a write on one stream only once it has been flushed or
 * repositioned, and a write after a read only once it has been repositioned;
 * otherwise the result is undefined. cellFs has no such rule, so a title may
 * write and then read on one fd with nothing in between. FIOS does exactly
 * that with its HDD cache: it writes a 512-byte header into a new cache.idx
 * and reads on. On the MSVC CRT that read returned 3584 bytes of stale buffer
 * and the header never reached the file (size still 0), so the index never
 * validated and FIOS rebuilt it for good -- ICO stayed on a black screen.
 * fs_set_dir() repositions in place (SEEK_CUR 0) when the direction changes. */
static uint8_t g_fd_dir[FS_MAX];
static uint32_t g_fd_flags[FS_MAX];      /* cellFsOpen flags per fd (0 = read-only) */
static void fs_set_dir(int fd, FILE* f, uint8_t dir)
{
    if (g_fd_dir[fd] && g_fd_dir[fd] != dir) FS_SEEK64(f, 0, SEEK_CUR);
    g_fd_dir[fd] = dir;
}
static char  g_dir_path[FS_MAX][1024];   /* host path per open dir (for readdir stat) */

/* Optional runtime virtual-file overlay (e.g. GT6 VirtualGTVol for loose-file GT.VOL/PDIPFS boot).
 * Registered by the port runner via ps3_fs_set_virtual_file_ops(); zero overhead when unset. */
typedef struct ps3_virtual_file_ops {
    int      (*match_open)(const char* guest_path);
    uint64_t (*size)(int handle);
    int64_t  (*pread)(int handle, uint64_t offset, void* dst, size_t len);
} ps3_virtual_file_ops;

static ps3_virtual_file_ops g_vfile_ops = {nullptr, nullptr, nullptr};
static uint8_t  g_fd_is_vfile[FS_MAX];
static int      g_fd_vhandle[FS_MAX];
static uint64_t g_fd_vpos[FS_MAX];

extern "C" void ps3_fs_set_virtual_file_ops(const ps3_virtual_file_ops* ops)
{
    if (ops) g_vfile_ops = *ops;
    else     memset(&g_vfile_ops, 0, sizeof g_vfile_ops);
}

/* Guest threads open, read and close concurrently (FIOS media threads, audio
 * streamers). Allocation and release take this lock, so two opens can no longer
 * claim the same slot, and every handler reads its slot once (fd_file/fd_dir)
 * rather than re-reading a pointer another thread's close may have cleared. */
static std::mutex g_fd_lock;
static int fd_alloc_file(FILE* f)
{
    std::lock_guard<std::mutex> hold(g_fd_lock);
    for (int i = 3; i < FS_MAX; i++)
        if (!g_files[i] && !g_dirs[i] && !g_fd_is_vfile[i]) {
            g_fd_dir[i] = 0;
            g_fd_flags[i] = 0;
            __atomic_store_n(&g_files[i], f, __ATOMIC_RELEASE);
            return i;
        }
    return -1;
}
static int fd_alloc_vfile(int vhandle)
{
    std::lock_guard<std::mutex> hold(g_fd_lock);
    for (int i = 3; i < FS_MAX; i++)
        if (!g_files[i] && !g_dirs[i] && !g_fd_is_vfile[i]) {
            g_fd_dir[i] = 0;
            g_fd_flags[i] = 0;
            g_fd_vhandle[i] = vhandle;
            g_fd_vpos[i] = 0;
            __atomic_store_n(&g_fd_is_vfile[i], (uint8_t)1, __ATOMIC_RELEASE);
            return i;
        }
    return -1;
}
static int fd_alloc_dir(DIR* d)
{
    std::lock_guard<std::mutex> hold(g_fd_lock);
    for (int i = 3; i < FS_MAX; i++)
        if (!g_files[i] && !g_dirs[i] && !g_fd_is_vfile[i]) { __atomic_store_n(&g_dirs[i], d, __ATOMIC_RELEASE); return i; }
    return -1;
}
static int fd_vfile(int fd)
{
    if (fd >= 0 && fd < FS_MAX && __atomic_load_n(&g_fd_is_vfile[fd], __ATOMIC_ACQUIRE))
        return g_fd_vhandle[fd];
    return -1;
}
static FILE* fd_file(int fd)
{
    return fd >= 0 && fd < FS_MAX ? __atomic_load_n(&g_files[fd], __ATOMIC_ACQUIRE) : nullptr;
}
static DIR* fd_dir(int fd)
{
    return fd >= 0 && fd < FS_MAX ? __atomic_load_n(&g_dirs[fd], __ATOMIC_ACQUIRE) : nullptr;
}

/* ---- calls that change the file system: the writable-mount allowlist ----
 *
 * Every call that creates, removes, renames, truncates or opens a file for writing goes
 * through fs_target_of(), because the other mounts resolve into host folders that must never
 * change (the disc image, a firmware tree):
 *   - the guest path is made canonical the way lv2's VFS reads it ('.' and empty components
 *     dropped, '..' pops one component and stops at '/'); a path that is not absolute is
 *     ENOENT, as lv2 refuses it before any lookup;
 *   - only /dev_hdd0/... and /dev_hdd1/... (PS3_HDD0_ROOT, PS3_HDD1_ROOT) may change. The
 *     read-only mounts (/dev_bdvd, /dev_flash*, /app_home) answer as lv2 answers for a
 *     read-only mount (EROFS, or EPERM for an open), every other device (or a path with no
 *     device) ENOTMOUNTED, and "/" itself what lv2 answers for its admin root;
 *   - the host path is built from the mount's root directly (no fallback into other mounts,
 *     unlike host_path()) and its parent folder is resolved with realpath(): the change
 *     happens only when that lies inside the mount's resolved root, so a symlink inside the
 *     writable folder cannot reach outside it (answered as a read-only mount would).
 * The answers otherwise follow RPCS3's sys_fs handlers (behaviour only; no RPCS3 code). */
#define CELL_FS_EPERM      (int32_t)0x80010009u
#define CELL_FS_EBUSY      (int32_t)0x8001000Au
#define CELL_FS_EEXIST     (int32_t)0x80010014u
#define CELL_FS_EROFS      (int32_t)0x80010026u
#define CELL_FS_ENOTDIR    (int32_t)0x8001002Eu
#define CELL_FS_EXDEV      (int32_t)0x80010030u
#define CELL_FS_ENAMETOOLONG (int32_t)0x80010034u
#define CELL_FS_ENOTEMPTY  (int32_t)0x80010036u
#define CELL_FS_ENOTMOUNTED (int32_t)0x8001003Au
/* lv2's reading of a guest path: '.' and empty components dropped, '..' pops
 * one component (never above '/'). false for a path that is not absolute or
 * does not fit. */
static bool fs_canonical(const char* g, char* out, size_t cap)
{
    if (!g || g[0] != '/' || cap < 2) return false;
    size_t len = 0;
    out[0] = 0;
    const char* p = g;
    while (*p) {
        while (*p == '/') p++;
        const char* e = p;
        while (*e && *e != '/') e++;
        const size_t n = (size_t)(e - p);
        if (n == 0 || (n == 1 && p[0] == '.')) { p = e; continue; }
        if (n == 2 && p[0] == '.' && p[1] == '.') {
            while (len > 0 && out[len - 1] != '/') len--;
            if (len > 0) len--;            /* drop the '/' too */
            out[len] = 0;
            p = e; continue;
        }
        if (len + 1 + n + 1 > cap) return false;
        out[len++] = '/';
        memcpy(out + len, p, n); len += n; out[len] = 0;
        p = e;
    }
    if (len == 0) { out[0] = '/'; out[1] = 0; }
    return true;
}
static bool fs_on_device(const char* v, const char* dev)
{
    const size_t n = strlen(dev);
    return strncmp(v, dev, n) == 0 && (v[n] == 0 || v[n] == '/');
}
static bool fs_resolve(const char* in, char* out)   /* out: PATH_MAX bytes */
{
#ifdef _WIN32
    return _fullpath(out, in, PATH_MAX) != nullptr;
#else
    return realpath(in, out) != nullptr;
#endif
}
enum fs_where {
    FS_WRITABLE,        /* inside /dev_hdd0 or /dev_hdd1: host is set */
    FS_READONLY,        /* a read-only mount */
    FS_ESCAPE,          /* inside a writable mount, but a symlink leads out of it */
    FS_UNMOUNTED,       /* an unknown device, or no device */
    FS_ADMIN_ROOT,      /* "/" itself */
    FS_RELATIVE,        /* not absolute (or too long) */
    FS_NO_PARENT,       /* inside a writable mount; the parent folder does not resolve, or a
                           trailing '/' follows a file (parent_errno ENOTDIR) */
    FS_TOO_LONG,        /* the host path does not fit */
};
struct fs_target {
    fs_where where;
    char dev[64];        /* the canonical device ("dev_hdd0"); cross-device renames compare it */
    bool mount_root;     /* the path is the writable mount itself */
    int  parent_errno;   /* FS_NO_PARENT: why the parent did not resolve */
    char host[PATH_MAX]; /* FS_WRITABLE: the host path */
};
static void fs_target_of(const char* gpath, fs_target* t)
{
    char v[1024];
    t->dev[0] = 0; t->host[0] = 0; t->mount_root = false; t->parent_errno = 0;
    if (!fs_canonical(gpath, v, sizeof v)) { t->where = FS_RELATIVE; return; }
    if (v[1] == 0) { t->where = FS_ADMIN_ROOT; return; }
    { const char* e = strchr(v + 1, '/');
      const size_t n = e ? (size_t)(e - v - 1) : strlen(v + 1);
      snprintf(t->dev, sizeof t->dev, "%.*s", (int)n, v + 1); }
    const char* root = nullptr;
    const char* rest = nullptr;
    if (fs_on_device(v, "/dev_hdd0"))      { root = getenv("PS3_HDD0_ROOT"); rest = v + 9; }
    else if (fs_on_device(v, "/dev_hdd1")) { root = getenv("PS3_HDD1_ROOT"); rest = v + 9; }
    else if (fs_on_device(v, "/dev_bdvd") || fs_on_device(v, "/app_home") ||
             strncmp(v, "/dev_flash", 10) == 0) { t->where = FS_READONLY; return; }
    else { t->where = FS_UNMOUNTED; return; }
    char croot[PATH_MAX];
    if (!root || !*root || !fs_resolve(root, croot)) { t->where = FS_UNMOUNTED; return; }
    if (*rest == 0) {                               /* the mount itself */
        t->where = FS_WRITABLE; t->mount_root = true;
        snprintf(t->host, sizeof t->host, "%s", croot);
        return;
    }
    char hparent[PATH_MAX], cparent[PATH_MAX];
    const char* name = strrchr(rest, '/') + 1;   /* rest starts with '/', canonical: no '.'/'..' */
    const int hn = snprintf(hparent, sizeof hparent, "%s/%.*s", root, (int)(name - rest), rest);
    if (hn < 0 || (size_t)hn >= sizeof hparent) { t->where = FS_TOO_LONG; return; }
    if (!fs_resolve(hparent, cparent)) { t->where = FS_NO_PARENT; t->parent_errno = errno; return; }
    const size_t rl = strlen(croot);
    if (strncmp(cparent, croot, rl) != 0 || (cparent[rl] != 0 && cparent[rl] != '/')) {
        t->where = FS_ESCAPE; return;             /* a symlink led out of the writable folder */
    }
    const int n = snprintf(t->host, sizeof t->host, "%s/%s", cparent, name);
    if (n < 0 || (size_t)n >= sizeof t->host) { t->where = FS_TOO_LONG; t->host[0] = 0; return; }
    t->where = FS_WRITABLE;
    /* A trailing '/' names a directory: after a file it is ENOTDIR, as POSIX and lv2 answer
     * (canonicalising dropped it, so check here). */
    const size_t gl = strlen(gpath);
    struct stat st;
#ifdef _WIN32
    if (gl > 1 && gpath[gl - 1] == '/' && stat(t->host, &st) == 0 && !S_ISDIR(st.st_mode)) {
#else
    if (gl > 1 && gpath[gl - 1] == '/' && lstat(t->host, &st) == 0 && !S_ISDIR(st.st_mode)) {
#endif
        t->where = FS_NO_PARENT; t->parent_errno = ENOTDIR;
    }
}
/* The answer for a target that may not change: `at_root` for "/" and `at_readonly` for a
 * read-only mount (or a symlink out of a writable one) are the calling call's. */
static int32_t fs_refusal(const fs_target& t, int32_t at_root, int32_t at_readonly)
{
    switch (t.where) {
    case FS_RELATIVE:   return CELL_FS_ENOENT;
    case FS_ADMIN_ROOT: return at_root;
    case FS_UNMOUNTED:  return CELL_FS_ENOTMOUNTED;
    case FS_READONLY:
    case FS_ESCAPE:     return at_readonly;
    case FS_NO_PARENT:  return t.parent_errno == ENOTDIR ? CELL_FS_ENOTDIR : CELL_FS_ENOENT;
    case FS_TOO_LONG:   return CELL_FS_ENAMETOOLONG;
    case FS_WRITABLE:   break;
    }
    return CELL_OK;
}

/* ---- handlers ---- */
static void cellFsOpen(ppu_context* ctx)
{
    char gpath[1024], hpath[1100];
    guest_strcpy(gpath, (uint32_t)ctx->gpr[3], sizeof gpath);
    uint32_t flags  = (uint32_t)ctx->gpr[4];
    uint32_t fd_ptr = (uint32_t)ctx->gpr[5];

    /* An open that can change the file system (write access, O_CREAT or O_TRUNC) goes through
     * the writable-mount allowlist (fs_target_of): on /dev_hdd0 and /dev_hdd1 it opens the
     * canonical path with no fallback into another mount. Elsewhere it answers as lv2 does
     * (RPCS3's lv2_file::open_raw): on a read-only mount, write access to an existing file,
     * O_TRUNC on one, or O_CREAT of a missing one is EPERM, and otherwise the file opens read
     * only; "/" is EISDIR, an unknown device ENOTMOUNTED, a relative path ENOENT. A symlink
     * out of a writable mount answers as a read-only mount (EPERM). host_path() resolved
     * unknown, relative and '..' paths into the VFS root (the disc image), so an open with
     * O_CREAT could make a file there. Read-only opens are unchanged. */
    const bool changes = (flags & 0x3) != CELL_FS_O_RDONLY || (flags & (CELL_FS_O_CREAT | CELL_FS_O_TRUNC));

    /* Check registered virtual-file overlay (e.g. VirtualGTVol loose-file GT.VOL / PDIPFS). */
    if (g_vfile_ops.match_open) {
        const int vh = g_vfile_ops.match_open(gpath);
        if (vh == -2) {
            ctx->gpr[3] = (uint64_t)(int64_t)CELL_FS_ENOENT;
            return;
        }
        if (vh >= 0) {
            if (changes) {
                ctx->gpr[3] = (uint64_t)(int64_t)CELL_FS_EPERM;
                return;
            }
            const int fd = fd_alloc_vfile(vh);
            if (fd < 0) {
                ctx->gpr[3] = (uint64_t)(int64_t)CELL_FS_EIO;
                return;
            }
            g_fd_flags[fd] = flags;
            if (fd_ptr) vm_write32(fd_ptr, (uint32_t)fd);
            strncpy(g_fd_path[fd], gpath, sizeof g_fd_path[fd] - 1);
            g_fd_path[fd][sizeof g_fd_path[fd] - 1] = 0;
            fprintf(stderr, "[fs] open '%s' -> fd %d (VirtualGTVol h=%d, size=%llu)\n",
                    gpath, fd, vh, (unsigned long long)g_vfile_ops.size(vh));
            ctx->gpr[3] = CELL_OK;
            return;
        }
    }

    if (changes) {
        fs_target t;
        fs_target_of(gpath, &t);
        int32_t refuse = CELL_OK;
        if (t.where == FS_WRITABLE && strlen(t.host) >= sizeof hpath) {
            refuse = CELL_FS_ENAMETOOLONG;
        } else if (t.where == FS_WRITABLE) {
            snprintf(hpath, sizeof hpath, "%s", t.host);
        } else if (t.where == FS_READONLY) {
            host_path(hpath, sizeof hpath, gpath);
            struct stat rst;
            const bool there = stat(hpath, &rst) == 0;
            if (there && (rst.st_mode & S_IFMT) == S_IFDIR) refuse = CELL_FS_EISDIR;
            else if (there && ((flags & 0x3) != CELL_FS_O_RDONLY || (flags & CELL_FS_O_TRUNC))) refuse = CELL_FS_EPERM;
            else if (!there) refuse = (flags & CELL_FS_O_CREAT) ? CELL_FS_EPERM : CELL_FS_ENOENT;
            else flags &= ~(uint32_t)(0x3 | CELL_FS_O_CREAT | CELL_FS_O_TRUNC | CELL_FS_O_APPEND | CELL_FS_O_EXCL);
        } else {
            refuse = fs_refusal(t, CELL_FS_EISDIR, CELL_FS_EPERM);
        }
        if (refuse != CELL_OK) {
            if (getenv("PS3_FSLOG")) fprintf(stderr, "[fs] open '%s' flags=0x%X -> 0x%08X\n", gpath, flags, (uint32_t)refuse);
            ctx->gpr[3] = (uint64_t)(int64_t)refuse;
            return;
        }
    } else {
        host_path(hpath, sizeof hpath, gpath);
        /* NPDRM: see the note in sys_fs.c -- an EDAT is decrypted once into a cache
         * file and that is opened in its place. */
        { char dec_path[1200];
          const char* use = edat_resolve(hpath, dec_path, sizeof dec_path);
          if (use != hpath) snprintf(hpath, sizeof hpath, "%s", use); }
    }

    /* fopen() mode strings can't express the PS3/POSIX open semantics (e.g.
     * O_WRONLY without create+truncate, or O_CREAT without O_TRUNC), so build
     * real open() flags from the access mode (low 2 bits) + the modifiers, then
     * wrap the fd in a FILE* with fdopen() (which neither creates nor truncates
     * -- that was already decided by open()). */
    int acc = flags & 0x3;
    int oflags = (acc == CELL_FS_O_RDWR)   ? O_RDWR
               : (acc == CELL_FS_O_WRONLY) ? O_WRONLY : O_RDONLY;
    if (flags & CELL_FS_O_CREAT)  oflags |= O_CREAT;
    if (flags & CELL_FS_O_TRUNC)  oflags |= O_TRUNC;
    if (flags & CELL_FS_O_APPEND) oflags |= O_APPEND;
    if ((flags & CELL_FS_O_CREAT) && (flags & CELL_FS_O_EXCL)) oflags |= O_EXCL;

    /* A bare device root ("/dev_bdvd") resolves to a DIRECTORY, and open() on a
     * directory fails on Windows. Real cellFsOpen answers EISDIR there, and a
     * title reads that as "the medium is mounted" -- YDKJ probes the disc this
     * way before loading its Scaleform UI and FMOD banks, so the ENOENT it got
     * instead read as "no disc" and it drew nothing but a clear colour.
     * S_IFMT/S_IFDIR rather than S_ISDIR: MSVC's CRT does not define the macro. */
    {
        struct stat _dst;
        if (stat(hpath, &_dst) == 0 && (_dst.st_mode & S_IFMT) == S_IFDIR) {
            ctx->gpr[3] = (uint64_t)(int64_t)CELL_FS_EISDIR;
            return;
        }
    }
    int hfd = open(hpath, oflags | O_BINARY, 0666);
    if (hfd < 0) {
        const int32_t rc = errno == EEXIST ? CELL_FS_EEXIST : errno == ENOTDIR ? CELL_FS_ENOTDIR
                         : errno == EISDIR ? CELL_FS_EISDIR : CELL_FS_ENOENT;
        fprintf(stderr, "[fs] open FAIL '%s' -> '%s' (flags=0x%X) -> 0x%08X\n", gpath, hpath, flags, (uint32_t)rc);
        ctx->gpr[3] = (uint64_t)(int64_t)rc; return;
    }
    const char* fmode = (acc == CELL_FS_O_RDWR)
                        ? ((flags & CELL_FS_O_APPEND) ? "ab+" : "rb+")
                        : (acc == CELL_FS_O_WRONLY)
                          ? ((flags & CELL_FS_O_APPEND) ? "ab" : "wb")
                          : "rb";
    FILE* f = fdopen(hfd, fmode);
    if (!f) {
        close(hfd);
        ctx->gpr[3] = (uint64_t)(int64_t)CELL_FS_EIO; return;
    }
    int fd = fd_alloc_file(f);
    if (fd < 0) { fclose(f); ctx->gpr[3] = (uint64_t)(int64_t)CELL_FS_EIO; return; }
    g_fd_flags[fd] = flags;
    if (fd_ptr) vm_write32(fd_ptr, (uint32_t)fd);
    g_fd_usm[fd] = (strstr(gpath, ".usm") != nullptr) ? 1 : 0;
    /* FS_CALLER=1: name the guest function that opened each file. A title whose
     * streaming layer opens a file and never reads it (You Don't Know Jack's
     * movies) is diagnosed from the opener: its sibling read path is the one
     * that is not running. */
    if (fd >= 0 && fd < FS_MAX) { strncpy(g_fd_path[fd], gpath, sizeof g_fd_path[fd]-1); g_fd_path[fd][sizeof g_fd_path[fd]-1]=0; }
    { char who[64] = "?";
      if (getenv("FS_CALLER")) { ppu_guest_caller(who, sizeof who);
          fprintf(stderr, "[fs] open '%s' -> fd %d  (opened by %s)\n", gpath, fd, who);
          /* FS_STACK=<substr>: every open funnels through one guest wrapper, so
           * one caller level says nothing about WHICH subsystem wanted the file.
           * Dump the guest call chain for the opens that matter. */
          { const char* want = getenv("FS_STACK");
            if (want && *want && strstr(gpath, want)) ydkj_host_bt("fs-open");
          } }
      else fprintf(stderr, "[fs] open '%s' -> fd %d\n", gpath, fd); }
    if (getenv("PS3_FSLOG_BT") && strstr(gpath, ".usm")) {
        /* Resolve to GUEST functions (raw host RVAs are useless here): this tells us
         * which criMv/criFs function opened the movie, so the reader-attach path
         * (stream+0x10, never wired => movie opened but never read) can be found. */
        fprintf(stderr,"[USMBT] open '%s' -> fd %d\n", gpath, fd); fflush(stderr);
        ydkj_host_bt("usm-open");
    }
    ctx->gpr[3] = CELL_OK;
}

/* cellFsSdataOpen(path, flags, fd*, arg*, size): opens a PS3 SDATA/EDAT
 * encrypted-data file and returns an fd whose reads yield the DECRYPTED
 * plaintext. LBP 1.30 stores its SPU job code modules inside patch.sdat (an
 * FSHb container, zlib-compressed C0DEC0DE modules) and opens it via this call;
 * leaving it faked (default CELL_OK, no handle) meant the container was never
 * read -> zero job modules loaded -> every SPU physics job dispatched into an
 * empty code buffer -> the loading freeze.
 *
 * Our run env's PS3_HDD0_ROOT (RPCS3 dev_hdd0) already holds patch.sdat in
 * DECRYPTED form (magic "FSHb", not "NPD"), so we just open it read-only --
 * no EDAT decryption needed. (A title supplying a still-encrypted NPD .sdat
 * would need the SDATA block cipher; not required here.) The license `arg`
 * (gpr[6]) and its size (gpr[7]) are ignored. */
static void cellFsSdataOpen(ppu_context* ctx)
{
    char gpath[1024], hpath[1100];
    guest_strcpy(gpath, (uint32_t)ctx->gpr[3], sizeof gpath);
    uint32_t fd_ptr = (uint32_t)ctx->gpr[5];
    host_path(hpath, sizeof hpath, gpath);

    /* Same NPDRM step cellFsOpen does: an encrypted container is decrypted once
     * into a cache file and that is opened in its place. This used to be a
     * second, weaker decryptor local to this function (sdata_decrypt below),
     * which handled the self-keyed SDATA form only and refused every real EDAT
     * -- so a title whose data file was EDAT rather than SDATA got "success
     * without a handle" here while the very same file opened fine through
     * cellFsOpen. One decryptor, reached from both doors. */
    { char dec_path[1200];
      const char* use = edat_resolve(hpath, dec_path, sizeof dec_path);
      if (use != hpath) snprintf(hpath, sizeof hpath, "%s", use); }

    int hfd = open(hpath, O_RDONLY | O_BINARY, 0666);
    if (hfd < 0) {
        fprintf(stderr, "[fs] SdataOpen FAIL '%s' -> '%s'\n", gpath, hpath);
        ctx->gpr[3] = (uint64_t)(int64_t)CELL_FS_ENOENT; return;
    }
    FILE* f = fdopen(hfd, "rb");
    if (!f) { close(hfd); ctx->gpr[3] = (uint64_t)(int64_t)CELL_FS_EIO; return; }
    /* If the file IS still NPD-encrypted, we can't serve it plaintext here --
     * warn loudly rather than hand back ciphertext the title will choke on.
     * Use portable fread/fseek (POSIX read()/ssize_t aren't available under the
     * exe's compiler). */
    unsigned char magic[4] = {0};
    size_t got = fread(magic, 1, 4, f);
    fseek(f, 0, SEEK_SET);
    if (got == 4 && magic[0]=='N' && magic[1]=='P' && magic[2]=='D') {
        /* NPD-encrypted SDATA: decrypt it in full and serve the plaintext from
         * an anonymous tmpfile so the title's reads see the real container. */
        fseek(f, 0, SEEK_END); long enc_sz = ftell(f); fseek(f, 0, SEEK_SET);
        uint8_t* enc = (enc_sz > 0) ? (uint8_t*)malloc((size_t)enc_sz) : nullptr;
        size_t rd = enc ? fread(enc, 1, (size_t)enc_sz, f) : 0;
        fclose(f);
        size_t dec_sz = 0;
        uint8_t* dec = (enc && rd == (size_t)enc_sz) ? sdata_decrypt(enc, rd, &dec_sz) : nullptr;
        free(enc);
        if (!dec) {
            fprintf(stderr, "[fs] SdataOpen '%s' NPD decrypt FAILED (unsupported "
                    "EDAT/needs license); returning success without a handle\n", gpath);
            ctx->gpr[3] = CELL_OK; return;   /* don't feed the title ciphertext */
        }
        char dmagic[4] = {0};
        if (dec_sz >= 4) memcpy(dmagic, dec, 4);
        FILE* tf = tmpfile();
        if (!tf || fwrite(dec, 1, dec_sz, tf) != dec_sz) {
            if (tf) fclose(tf); free(dec);
            ctx->gpr[3] = (uint64_t)(int64_t)CELL_FS_EIO; return;
        }
        free(dec);
        rewind(tf);
        int fd = fd_alloc_file(tf);
        if (fd < 0) { fclose(tf); ctx->gpr[3] = (uint64_t)(int64_t)CELL_FS_EIO; return; }
        if (fd_ptr) vm_write32(fd_ptr, (uint32_t)fd);
        fprintf(stderr, "[fs] SdataOpen '%s' -> fd %d (NPD decrypted, 0x%zX bytes, magic '%c%c%c%c')\n",
                gpath, fd, dec_sz,
                dmagic[0]?dmagic[0]:'?', dmagic[1]?dmagic[1]:'?',
                dmagic[2]?dmagic[2]:'?', dmagic[3]?dmagic[3]:'?');
        ctx->gpr[3] = CELL_OK;
        return;
    }
    int fd = fd_alloc_file(f);
    if (fd < 0) { fclose(f); ctx->gpr[3] = (uint64_t)(int64_t)CELL_FS_EIO; return; }
    if (fd_ptr) vm_write32(fd_ptr, (uint32_t)fd);
    fprintf(stderr, "[fs] SdataOpen '%s' -> fd %d (magic %c%c%c%c)\n", gpath, fd,
            magic[0]?magic[0]:'?', magic[1]?magic[1]:'?', magic[2]?magic[2]:'?', magic[3]?magic[3]:'?');
    ctx->gpr[3] = CELL_OK;
}

static void cellFsClose(ppu_context* ctx)
{
    int fd = (int)(uint32_t)ctx->gpr[3];
    if (getenv("FS_CALLER")) { char w[64]="?"; ppu_guest_caller(w,sizeof w);
        fprintf(stderr, "[fs] close fd=%d  (by %s)\n", fd, w); }
    FILE* f = nullptr;
    if (fd >= 0 && fd < FS_MAX) {
        std::lock_guard<std::mutex> hold(g_fd_lock);
        if (g_fd_is_vfile[fd]) {
            __atomic_store_n(&g_fd_is_vfile[fd], (uint8_t)0, __ATOMIC_RELEASE);
            g_fd_vhandle[fd] = -1;
            g_fd_vpos[fd] = 0;
            g_fd_usm[fd] = 0;
            g_fd_dir[fd] = 0;
        }
        f = g_files[fd];
        if (f) {
            if (g_fd_usm[fd] && getenv("PS3_FSLOG_READS")) fprintf(stderr, "[USMRD] CLOSE usm fd=%d\n", fd);
            __atomic_store_n(&g_files[fd], (FILE*)nullptr, __ATOMIC_RELEASE);
            g_fd_usm[fd] = 0; g_fd_dir[fd] = 0;
        }
    }
    if (f) fclose(f);
    ctx->gpr[3] = CELL_OK;
}

/* Pre-fault a guest range so the kernel can write into it.
 *
 * The flat VM is MEM_RESERVEd and each page is committed on FIRST ACCESS by a
 * vectored exception handler. That covers CPU access from lifted code, but
 * fread/fwrite move data through the kernel, and a kernel write to a reserved
 * page does not raise a user-mode exception -- the I/O just fails, returning 0
 * with ferror set. Twisted Metal hit this on every read whose destination the
 * guest had not touched yet: read 1 of a file succeeded, read 2 into a fresh
 * page came back n=0 eof=0 err=1, and the title logged its own
 * "Short read ... Possible reasons include disc eject" and gave up.
 *
 * Touch each page read-then-write so the fault happens here, in user mode,
 * where the handler can commit it. Read-then-write rather than a plain store so
 * nothing already in the buffer is disturbed. */
static inline void fs_prefault(uint32_t buf, uint64_t len)
{
    if (!vm_base || !len) return;
    volatile uint8_t* p = (volatile uint8_t*)(vm_base + buf);
    for (uint64_t o = 0; o < len; o += 0x1000) p[o] = p[o];
    p[len - 1] = p[len - 1];
}

static void cellFsRead(ppu_context* ctx)
{
    int fd          = (int)(uint32_t)ctx->gpr[3];
    uint32_t buf    = (uint32_t)ctx->gpr[4];
    uint64_t nbytes = ctx->gpr[5];
    uint32_t nread_ptr = (uint32_t)ctx->gpr[6];
    if (const int vh = fd_vfile(fd); vh >= 0 && g_vfile_ops.pread) {
        if (ppu_vm_size && (uint64_t)buf + nbytes > ppu_vm_size) nbytes = ppu_vm_size - buf;
        fs_prefault(buf, nbytes);
        uint64_t pos = 0;
        { std::lock_guard<std::mutex> hold(g_fd_lock); pos = g_fd_vpos[fd]; }
        int64_t got = g_vfile_ops.pread(vh, pos, vm_base + buf, (size_t)nbytes);
        if (got < 0) {
            if (nread_ptr) vm_write64(nread_ptr, 0);
            ctx->gpr[3] = (uint64_t)(int64_t)CELL_FS_EIO;
            return;
        }
        { std::lock_guard<std::mutex> hold(g_fd_lock); g_fd_vpos[fd] = pos + (uint64_t)got; }
        if (nread_ptr) vm_write64(nread_ptr, (uint64_t)got);
        ctx->gpr[3] = CELL_OK;
        return;
    }
    FILE* f = fd_file(fd);
    if (!f) { ctx->gpr[3] = (uint64_t)(int64_t)CELL_FS_EIO; return; }
    uint64_t raw_nbytes = ctx->gpr[5];
    long fpos_before = ftell(f);
    if (ppu_vm_size && (uint64_t)buf + nbytes > ppu_vm_size) nbytes = ppu_vm_size - buf;
    fs_prefault(buf, nbytes);
    fs_set_dir(fd, f, 1);
    const uint64_t pf0 = ps3_perf_ledger_on() ? ps3_perf_now() : 0;
    size_t n = fread(vm_base + buf, 1, (size_t)nbytes, f);   /* raw bytes, no swap */
    if (pf0) ps3_perf_file_read(fd >= 0 && fd < FS_MAX ? g_fd_path[fd] : "?", ps3_perf_now() - pf0);
    /* PS3_FSLOG_EOF=<fd>,<bytes>: report end-of-file past <bytes> on one descriptor.
     * The intro cinematic is 28 seconds and this port renders it at a few frames
     * a second, so it cannot be watched to its end -- truncating the stream makes
     * the demuxer see EOF and the movie finish, which is what advances the title
     * to whatever follows the intro. Deliberately a testing knob, not a fix. */
    { static int efd = -2; static long elim = 0;
      if (efd == -2) { const char* e = getenv("PS3_FSLOG_EOF");
          if (e) { efd = atoi(e); const char* c = strchr(e, 44); elim = c ? atol(c + 1) : 0; }
          else efd = -1; }
      if (efd >= 0 && fd == efd && elim > 0 && fpos_before >= elim) {
          static int once = 0;
          if (!once++) fprintf(stderr, "[fs] PS3_FSLOG_EOF: fd=%d truncated at %ld bytes\n", fd, elim);
          n = 0;
      } }
    if (g_fd_usm[fd] && getenv("PS3_FSLOG_READS")) fprintf(stderr, "[USMRD] READ usm fd=%d nbytes=%llu -> %zu magic=%02X%02X%02X%02X pos=%ld lr=0x%08X\n", fd, (unsigned long long)nbytes, n, vm_base[buf], vm_base[buf+1], vm_base[buf+2], vm_base[buf+3], fpos_before, (uint32_t)ctx->lr);
    /* PS3_FSLOG_READS=<fd>: log every read on one descriptor. PS3_FSLOG caps at 20
     * lines and they are all spent before a movie ever opens, so it cannot
     * answer "is the streamer reading the .avi". */
    { static int wfd = -2;
      if (wfd == -2) { const char* e = getenv("PS3_FSLOG_READS"); wfd = e ? atoi(e) : -1; }
      if (wfd >= 0 && fd == wfd)
          fprintf(stderr, "[fsread] fd=%d want=%llu got=%zu pos=%ld\n",
                  fd, (unsigned long long)nbytes, n, fpos_before); }
    if (getenv("PS3_FSLOG")) { static int _fd=0; if(PS3_LOG_FIRST(_fd, 20)) fprintf(stderr,"[FSDBG] fd=%d raw_nbytes=0x%llX clamped=0x%llX buf=0x%08X fpos_before=%ld n=%zu eof=%d err=%d\n", fd,(unsigned long long)raw_nbytes,(unsigned long long)nbytes,buf,fpos_before,n,feof(f),ferror(f)); }
#ifdef _WIN32
    if (getenv("PS3_FSLOG") && buf==0 && raw_nbytes>0x10000) { static int _b=0; if(_b++<2){ void* fr[30]; unsigned short nn=RtlCaptureStackBackTrace(0,30,fr,0); uintptr_t mb=(uintptr_t)GetModuleHandleA(0); fprintf(stderr,"[FSBT] null-buf read caller rvas:"); for(unsigned short i=0;i<nn&&i<16;i++) fprintf(stderr," %llX",(unsigned long long)((uintptr_t)fr[i]-mb)); fprintf(stderr,"\n"); } }
#endif
    /* Per-fd totals, not just the first 50 lines. The flat cap made "this file is
     * opened and never read" unfalsifiable: reads on a later-opened fd fall off
     * the end of the log and look identical to reads that never happen.
     * FS_READ_ALL=1 logs every read; otherwise a per-fd first-read line plus a
     * periodic summary is enough to tell the two apart. */
    { static uint64_t tot=0; static int _n=0;
      static uint64_t per_fd[64]; static uint32_t cnt_fd[64];
      tot+=n;
      if (fd>=0 && fd<64) { per_fd[fd]+=n; cnt_fd[fd]++; }
      int first_for_fd = (fd>=0 && fd<64 && cnt_fd[fd]==1);
      if(PS3_LOG_FIRST(_n, 50) || first_for_fd || getenv("FS_READ_ALL"))
        fprintf(stderr,"[fs] read fd=%d nbytes=%llu -> %zu (magic=%02X%02X%02X%02X, total=%llu)%s\n",
                fd,(unsigned long long)nbytes,n,vm_base[buf],vm_base[buf+1],vm_base[buf+2],vm_base[buf+3],
                (unsigned long long)tot, first_for_fd?"  <= FIRST READ ON THIS FD":"");
      if (getenv("FS_READ_PATH") && fd>=0 && fd<64 && g_fd_path[fd][0])
          fprintf(stderr, "        from %s\n", g_fd_path[fd]);
      if ((_n % 2000)==0) { fprintf(stderr,"[fs] read summary after %d reads:",_n);
          for (int i=0;i<64;i++) if (cnt_fd[i]) fprintf(stderr," fd%d=%ux/%lluB",i,cnt_fd[i],(unsigned long long)per_fd[i]);
          fprintf(stderr,"\n"); } }
    if (getenv("PS3_FSLOG_TOC") && nbytes >= 50000) {  /* data.toc read -> who parses it? */
        fprintf(stderr, "[TOC] data.toc read into buf=0x%08X n=%zu; lr=0x%08llX; guest-stack RAs:\n", buf, n, (unsigned long long)ctx->lr);
        uint32_t sp = (uint32_t)ctx->gpr[1];
        for (uint32_t i = 0; i < 128 && sp + i*4 + 4 <= ppu_vm_size; i++) {
            uint32_t a = sp + i*4; uint32_t w = (vm_base[a]<<24)|(vm_base[a+1]<<16)|(vm_base[a+2]<<8)|vm_base[a+3];
            if (w >= 0x10000u && w < 0x600000u) fprintf(stderr, "[TOC]   ra 0x%08X (@sp+0x%X)\n", w, i*4);
        }
    }
    if (nread_ptr) vm_write64(nread_ptr, n);
    ctx->gpr[3] = CELL_OK;
}

static void cellFsWrite(ppu_context* ctx)
{
    int fd          = (int)(uint32_t)ctx->gpr[3];
    uint32_t buf    = (uint32_t)ctx->gpr[4];
    uint64_t nbytes = ctx->gpr[5];
    uint32_t nwr_ptr = (uint32_t)ctx->gpr[6];
    FILE* f = fd_file(fd);
    /* lv2 (as RPCS3's sys_fs_write models it): an fd that is not open, or a write of any
     * bytes to one opened read-only, is EBADF with nothing written. */
    if (!f || (nbytes && (g_fd_flags[fd] & 0x3) == CELL_FS_O_RDONLY)) {
        if (nwr_ptr) vm_write64(nwr_ptr, 0);
        ctx->gpr[3] = (uint64_t)(int64_t)CELL_FS_EBADF;
        return;
    }
    fs_prefault(buf, nbytes);   /* kernel READS the buffer; same reserved-page trap */
    fs_set_dir(fd, f, 2);
    size_t n = fwrite(vm_base + buf, 1, (size_t)nbytes, f);
    /* lv2's write returns once the file system has the bytes; a stdio buffer would keep them
     * in this process, where a crash or a kill loses what the title already counts as
     * written (and another reader of the file does not see it). Hand them over now, as
     * cellFsWriteWithOffset does. */
    fflush(f);
    /* DIAGNOSTIC (PS3_FSLOG_BT=1): dump the guest back-chain when the game logs the
     * render-config failure, to locate setScreenRenderTargetInternal & the config obj. */
    if (getenv("PS3_FSLOG_BT") && buf && nbytes > 0 && nbytes < 4096 && vm_base) {
        char tmp[256]; uint32_t nn = (uint32_t)(nbytes < 255 ? nbytes : 255);
        memcpy(tmp, vm_base + buf, nn); tmp[nn] = 0;
        if (strstr(tmp,"config") || strstr(tmp,"Config") || strstr(tmp,"Mystery") ||
            strstr(tmp,"downsample") || strstr(tmp,"RenderTarget")) {
            uint32_t sp = (uint32_t)ctx->gpr[1];
            fprintf(stderr, "[cfgbt] write \"%.60s\" lr=0x%08X sp=0x%08X\n", tmp, (uint32_t)ctx->lr, sp);
            for (int i = 0; i < 24 && sp && sp < 0x10000000u; i++) {
                uint32_t nsp; memcpy(&nsp, vm_base + sp, 4);
                nsp = ((nsp>>24)&0xFF)|((nsp>>8)&0xFF00)|((nsp<<8)&0xFF0000)|((nsp<<24)&0xFF000000);
                if (nsp <= sp || nsp >= 0x10000000u) break;
                uint32_t lr; memcpy(&lr, vm_base + nsp + 0x10, 4);
                lr = ((lr>>24)&0xFF)|((lr>>8)&0xFF00)|((lr<<8)&0xFF0000)|((lr<<24)&0xFF000000);
                fprintf(stderr, "[cfgbt]   #%d lr=0x%08X\n", i, lr);
                sp = nsp;
            }
            fflush(stderr);
        }
    }
    if (nwr_ptr) vm_write64(nwr_ptr, n);
    ctx->gpr[3] = CELL_OK;
}

/* cellFsFGetBlockSize(int fd, u64* sector_size, u64* block_size)
 * cellFsGetBlockSize(const char* path, u64* sector_size, u64* block_size)
 *
 * Titles ask the filesystem what granularity it wants and then size and ALIGN
 * their reads to the answer. Left unregistered, the call fell through to the
 * unresolved-NID path: the out-params were never written, so the title read
 * whatever was already in them.
 *
 * The Orange Box's chooser does exactly this. With no answer it re-seeks to
 * offset 0 and re-reads the same 64 KB of APP_CHOOSER.GRP forever -- 241,997
 * reads and 15.86 GB of I/O against a 4 MB file in one run -- because the
 * offset arithmetic it derives from the block size collapses to zero.
 *
 * Both out-params are u64 and big-endian, so they go through vm_write64.
 * PS3_FS_BLOCK_SIZE overrides the value for a title that wants a different
 * granularity. */
static void fs_report_block_size(ppu_context* ctx, uint32_t sec_ptr, uint32_t blk_ptr)
{
    static uint64_t bs = 0;
    if (!bs) {
        const char* e = getenv("PS3_FS_BLOCK_SIZE");
        bs = (e && *e) ? (uint64_t)strtoull(e, nullptr, 0) : 4096ull;
        if (!bs) bs = 4096ull;
    }
    if (sec_ptr) vm_write64(sec_ptr, bs);
    if (blk_ptr) vm_write64(blk_ptr, bs);
    ctx->gpr[3] = CELL_OK;
}

static void cellFsFGetBlockSize(ppu_context* ctx)
{
    int fd = (int)(uint32_t)ctx->gpr[3];
    if (!fd_file(fd) && fd_vfile(fd) < 0) {
        ctx->gpr[3] = (uint64_t)(int64_t)CELL_FS_EIO;
        return;
    }
    fs_report_block_size(ctx, (uint32_t)ctx->gpr[4], (uint32_t)ctx->gpr[5]);
}

static void cellFsGetBlockSize(ppu_context* ctx)
{
    /* Path variant: the answer does not depend on the file, only the device,
     * and every mount we serve is backed by the same host filesystem. */
    fs_report_block_size(ctx, (uint32_t)ctx->gpr[4], (uint32_t)ctx->gpr[5]);
}

static void cellFsLseek(ppu_context* ctx)
{
    int fd        = (int)(uint32_t)ctx->gpr[3];
    int64_t off   = (int64_t)ctx->gpr[4];
    uint32_t wh   = (uint32_t)ctx->gpr[5];
    uint32_t pos_ptr = (uint32_t)ctx->gpr[6];
    if (const int vh = fd_vfile(fd); vh >= 0 && g_vfile_ops.size) {
        std::lock_guard<std::mutex> hold(g_fd_lock);
        const int64_t sz = (int64_t)g_vfile_ops.size(vh);
        int64_t np = (wh == CELL_FS_SEEK_END) ? (sz + off)
                   : (wh == CELL_FS_SEEK_CUR) ? ((int64_t)g_fd_vpos[fd] + off)
                   : off;
        if (np < 0) np = 0;
        g_fd_vpos[fd] = (uint64_t)np;
        if (pos_ptr) vm_write64(pos_ptr, (uint64_t)np);
        ctx->gpr[3] = CELL_OK;
        return;
    }
    FILE* f = fd_file(fd);
    if (!f) { ctx->gpr[3] = (uint64_t)(int64_t)CELL_FS_EIO; return; }
    if (getenv("FS_CALLER")) { char w[64]="?"; ppu_guest_caller(w,sizeof w);
        fprintf(stderr, "[fs] lseek fd=%d off=%lld whence=%u  (by %s)\n", fd, (long long)off, wh, w); }
    int worigin = (wh == CELL_FS_SEEK_END) ? SEEK_END : (wh == CELL_FS_SEEK_CUR) ? SEEK_CUR : SEEK_SET;
    FS_SEEK64(f, off, worigin);
    int64_t p = FS_TELL64(f);
    if (pos_ptr) vm_write64(pos_ptr, (uint64_t)p);
    ctx->gpr[3] = CELL_OK;
}

/* CellFsStat is 0x34 (52) bytes, 4-byte aligned -- the s64/u64 members are
 * be_t<...,4> so there is NO 4-byte pad after gid (verified vs RPCS3:
 * CHECK_SIZE_ALIGN(CellFsStat, 52, 4)). Laying it out 8-byte-aligned (0x38,
 * pad@0x0C) shifts size/blksize +4 and overruns the struct by 4 bytes -- games
 * that embed a CellFsStat inside a larger object (e.g. Dantelion's
 * DLFileDeviceStream, stat@obj+0xD8) then have the trailing blksize clobber the
 * field right after the stat (the fd at obj+0x10c), which later fails lseek.
 * Layout: mode@0 uid@4 gid@8 atime@0x0C mtime@0x14 ctime@0x1C size@0x24 blksize@0x2C. */
static void write_stat(uint32_t sb, uint32_t mode, uint64_t size)
{
    vm_write32(sb + 0x00, mode);
    vm_write32(sb + 0x04, 0);            /* uid */
    vm_write32(sb + 0x08, 0);            /* gid */
    vm_write64(sb + 0x0C, 0);            /* atime */
    vm_write64(sb + 0x14, 0);            /* mtime */
    vm_write64(sb + 0x1C, 0);            /* ctime */
    vm_write64(sb + 0x24, size);         /* size */
    vm_write64(sb + 0x2C, 0x200);        /* blksize */
}

static void cellFsStat(ppu_context* ctx)
{
    char gpath[1024], hpath[1100];
    guest_strcpy(gpath, (uint32_t)ctx->gpr[3], sizeof gpath);
    uint32_t sb = (uint32_t)ctx->gpr[4];
    if (g_vfile_ops.match_open) {
        const int vh = g_vfile_ops.match_open(gpath);
        if (vh == -2) {
            ctx->gpr[3] = (uint64_t)(int64_t)CELL_FS_ENOENT;
            return;
        }
        if (vh >= 0) {
            if (sb) write_stat(sb, CELL_FS_S_IFREG | 0x1B6, g_vfile_ops.size(vh));
            ctx->gpr[3] = CELL_OK;
            return;
        }
    }
    host_path(hpath, sizeof hpath, gpath);
    fs_stat64_t st;
    if (FS_STAT64(hpath, &st) != 0) {
        if (getenv("PS3_FSLOG")) fprintf(stderr, "[fs] stat '%s' -> ENOENT\n", gpath);
        ctx->gpr[3] = (uint64_t)(int64_t)CELL_FS_ENOENT; return;
    }
    if (getenv("PS3_FSLOG")) fprintf(stderr, "[fs] stat '%s' -> OK (size=%lld)\n", gpath, (long long)st.st_size);
    uint32_t mode = (st.st_mode & S_IFDIR) ? (CELL_FS_S_IFDIR | 0x1FF)
                                           : (CELL_FS_S_IFREG | 0x1B6);
    if (sb) write_stat(sb, mode, (uint64_t)st.st_size);
    if (getenv("PS3_FSLOG") && strstr(gpath,".toc")) fprintf(stderr,"[FSDBG] cellFsStat('%s') -> size=0x%llX\n",gpath,(unsigned long long)st.st_size);
    ctx->gpr[3] = CELL_OK;
}

static void cellFsFstat(ppu_context* ctx)
{
    int fd      = (int)(uint32_t)ctx->gpr[3];
    uint32_t sb = (uint32_t)ctx->gpr[4];
    if (const int vh = fd_vfile(fd); vh >= 0 && g_vfile_ops.size) {
        if (sb) write_stat(sb, CELL_FS_S_IFREG | 0x1B6, g_vfile_ops.size(vh));
        ctx->gpr[3] = CELL_OK;
        return;
    }
    FILE* f = fd_file(fd);
    if (!f) { ctx->gpr[3] = (uint64_t)(int64_t)CELL_FS_EIO; return; }
    if (getenv("FS_CALLER")) { char w[64]="?"; ppu_guest_caller(w,sizeof w);
        fprintf(stderr, "[fs] fstat fd=%d  (by %s)\n", fd, w); }
    int64_t cur = FS_TELL64(f);
    FS_SEEK64(f, 0, SEEK_END);
    int64_t sz = FS_TELL64(f);
    FS_SEEK64(f, cur, SEEK_SET);
    /* FS_FSTAT_CAP=<bytes>: DIAGNOSTIC. Report a smaller size than the file
     * has. You Don't Know Jack reads a 100 KB archive whole but only probes
     * (open/fstat/close) its 500 KB and 2.4 MB ones; if that branch is driven
     * by the size it just asked for, capping it makes the title take the read
     * path. Answers whether the split is size-based -- nothing more. */
    { const char* cap = getenv("FS_FSTAT_CAP");
      const char* only = getenv("FS_FSTAT_CAP_PATH");
      if (cap && only && *only && !(g_fd_path[fd][0] && strstr(g_fd_path[fd], only))) cap = 0;
      if (cap) { long long c = strtoll(cap, 0, 0);
          if (c > 0 && sz > c) {
              fprintf(stderr, "[fs] fstat fd=%d size %lld -> capped %lld (FS_FSTAT_CAP)\n", fd, (long long)sz, c);
              sz = c; } } }
    if (sb) write_stat(sb, CELL_FS_S_IFREG | 0x1B6, (uint64_t)sz);
    if (getenv("PS3_FSLOG")) { static int _n=0; if(PS3_LOG_FIRST(_n, 12)) fprintf(stderr,"[FSDBG] cellFsFstat(fd=%d) -> size=0x%llX\n",fd,(unsigned long long)sz); }
    ctx->gpr[3] = CELL_OK;
}

static void cellFsOpendir(ppu_context* ctx)
{
    char gpath[1024], hpath[1100];
    guest_strcpy(gpath, (uint32_t)ctx->gpr[3], sizeof gpath);
    uint32_t fd_ptr = (uint32_t)ctx->gpr[4];
    host_path(hpath, sizeof hpath, gpath);
    DIR* d = opendir(hpath);
    if (getenv("PS3_FSLOG")) fprintf(stderr, "[fs] opendir '%s' -> %s\n", gpath, d ? "OK" : "ENOENT");
    if (!d) { ctx->gpr[3] = (uint64_t)(int64_t)CELL_FS_ENOENT; return; }
    int fd = fd_alloc_dir(d);
    if (fd < 0) { closedir(d); ctx->gpr[3] = (uint64_t)(int64_t)CELL_FS_EIO; return; }
    strncpy(g_dir_path[fd], hpath, sizeof g_dir_path[fd] - 1);
    if (fd_ptr) vm_write32(fd_ptr, (uint32_t)fd);
    ctx->gpr[3] = CELL_OK;
}

/* CellFsDirent: d_type(1) d_namlen(1) d_name[256]; total 0x102. */
static void cellFsReaddir(ppu_context* ctx)
{
    int fd          = (int)(uint32_t)ctx->gpr[3];
    uint32_t dirent = (uint32_t)ctx->gpr[4];
    uint32_t nread_ptr = (uint32_t)ctx->gpr[5];
    DIR* d = fd_dir(fd);
    if (!d) { ctx->gpr[3] = (uint64_t)(int64_t)CELL_FS_EIO; return; }
    struct dirent* e = readdir(d);
    if (!e) { if (nread_ptr) vm_write64(nread_ptr, 0); ctx->gpr[3] = CELL_OK; return; }
    char full[1300]; struct stat st;
    snprintf(full, sizeof full, "%s/%s", g_dir_path[fd], e->d_name);
    uint8_t type = (stat(full, &st) == 0 && (st.st_mode & S_IFDIR))
                   ? CELL_FS_TYPE_DIR : CELL_FS_TYPE_REG;
    size_t nl = strlen(e->d_name); if (nl > 255) nl = 255;
    vm_base[dirent + 0] = type;
    vm_base[dirent + 1] = (uint8_t)nl;
    for (size_t i = 0; i < nl; i++) vm_base[dirent + 2 + i] = (uint8_t)e->d_name[i];
    vm_base[dirent + 2 + nl] = 0;
    if (nread_ptr) vm_write64(nread_ptr, 0x102);
    ctx->gpr[3] = CELL_OK;
}

/* CellFsDirectoryEntry is a 52-byte stat followed by a 258-byte dirent,
 * rounded to four-byte alignment: 312 bytes. entries_size is bytes, while
 * data_count is a big-endian u32 count of complete entries. The stream is
 * shared with cellFsReaddir and cellFsClosedir. */
static void cellFsGetDirectoryEntries(ppu_context* ctx)
{
    const uint32_t fd = (uint32_t)ctx->gpr[3];
    const uint32_t entries = (uint32_t)ctx->gpr[4];
    const uint32_t bytes = (uint32_t)ctx->gpr[5];
    const uint32_t count_ptr = (uint32_t)ctx->gpr[6];
    const uint64_t limit = ppu_vm_size ? ppu_vm_size : 0x100000000ull;
    if (!entries || !count_ptr || uint64_t(entries) + bytes > limit ||
        uint64_t(count_ptr) + 4 > limit) {
        ctx->gpr[3] = 0x8001000Du; // CELL_EFAULT
        return;
    }
    DIR* d = fd < 3 ? nullptr : fd_dir(fd);
    if (!d) {
        ctx->gpr[3] = 0x8001002Au; // CELL_EBADF
        return;
    }
    uint32_t count = 0;
    ctx->gpr[3] = CELL_OK;
    for (; count < bytes / 312; ++count) {
        errno = 0;
        struct dirent* entry = readdir(d);
        if (!entry) {
            if (errno) ctx->gpr[3] = 0x8001002Bu; // CELL_EIO
            break;
        }
        char path[1300];
        snprintf(path, sizeof path, "%s/%s", g_dir_path[fd], entry->d_name);
        struct stat st;
        if (stat(path, &st) != 0) {
            ctx->gpr[3] = 0x8001002Bu; // entry disappeared or cannot be inspected
            break;
        }
        uint32_t out = entries + count * 312;
        memset(vm_base + out, 0, 312);
        bool directory = (st.st_mode & S_IFDIR) != 0;
        write_stat(out, (directory ? CELL_FS_S_IFDIR : CELL_FS_S_IFREG) |
                        (uint32_t(st.st_mode) & 0777), uint64_t(st.st_size));
        vm_write64(out + 0x0C, uint64_t(st.st_atime));
        vm_write64(out + 0x14, uint64_t(st.st_mtime));
        vm_write64(out + 0x1C, uint64_t(st.st_ctime));
        size_t length = strlen(entry->d_name);
        if (length > 255) length = 255;
        vm_base[out + 52] = directory ? CELL_FS_TYPE_DIR : CELL_FS_TYPE_REG;
        vm_base[out + 53] = uint8_t(length);
        memcpy(vm_base + out + 54, entry->d_name, length);
    }
    vm_write32(count_ptr, count);
}

static void cellFsClosedir(ppu_context* ctx)
{
    int fd = (int)(uint32_t)ctx->gpr[3];
    DIR* d = nullptr;
    if (fd >= 0 && fd < FS_MAX) {
        std::lock_guard<std::mutex> hold(g_fd_lock);
        d = g_dirs[fd];
        __atomic_store_n(&g_dirs[fd], (DIR*)nullptr, __ATOMIC_RELEASE);
    }
    if (d) closedir(d);
    ctx->gpr[3] = CELL_OK;
}

#ifdef _WIN32
#include <direct.h>
#define HOST_MKDIR(p) _mkdir(p)
#else
#define HOST_MKDIR(p) mkdir((p), 0777)
#endif

/* cellFsMkdir(path, mode): create the one guest directory, only inside the writable mounts
 * (fs_target_of). It used to create every missing parent and answer CELL_OK whatever
 * happened, through host_path(), which resolves an unknown or relative path into the VFS
 * root (the disc image), so a title's mkdir made folders there. As lv2 (RPCS3's
 * sys_fs_mkdir): EEXIST when it exists (also for "/" and a mount itself), ENOENT when the
 * parent is missing, ENOTDIR when a component is a file, EROFS on a read-only mount,
 * ENOTMOUNTED on an unknown device, ENOENT for a relative path. */
static int32_t fs_mkdir(const char* gpath)
{
    fs_target t;
    fs_target_of(gpath, &t);
    if (t.where != FS_WRITABLE) return fs_refusal(t, CELL_FS_EEXIST, CELL_FS_EROFS);
    if (t.mount_root) return CELL_FS_EEXIST;
    if (HOST_MKDIR(t.host) == 0) return CELL_OK;
    if (errno == EEXIST) return CELL_FS_EEXIST;
    if (errno == ENOENT) return CELL_FS_ENOENT;
    if (errno == ENOTDIR) return CELL_FS_ENOTDIR;
    return CELL_FS_EIO;
}
static void cellFsMkdir(ppu_context* ctx)
{
    char gpath[1024];
    guest_strcpy(gpath, (uint32_t)ctx->gpr[3], sizeof gpath);
    const int32_t rc = fs_mkdir(gpath);
    if (getenv("PS3_FSLOG")) fprintf(stderr, "[fs] mkdir '%s' -> 0x%08X\n", gpath, (uint32_t)rc);
    ctx->gpr[3] = (uint64_t)(int64_t)rc;
}
/* cellFsRename(from, to): only within one writable mount. It was libs/filesystem/cellFs.c's,
 * whose mapping table sends /dev_bdvd to the disc image and which created the target's
 * missing parents, so a rename could move or create files there. As lv2 (RPCS3's
 * sys_fs_rename): EPERM when either is "/", ENOTMOUNTED when either is on no device, EXDEV
 * across devices, EROFS on a read-only mount; an existing target is EEXIST (lv2 does not
 * replace it), a missing source or target parent ENOENT. Renaming a mount itself is EBUSY. */
static int32_t fs_rename(const char* gfrom, const char* gto)
{
    fs_target a, b;
    fs_target_of(gfrom, &a);
    fs_target_of(gto, &b);
    if (a.where == FS_RELATIVE || b.where == FS_RELATIVE) return CELL_FS_ENOENT;
    if (a.where == FS_ADMIN_ROOT || b.where == FS_ADMIN_ROOT) return CELL_FS_EPERM;
    if (a.where == FS_UNMOUNTED || b.where == FS_UNMOUNTED) return CELL_FS_ENOTMOUNTED;
    if (strcmp(a.dev, b.dev) != 0) return CELL_FS_EXDEV;
    if (a.where != FS_WRITABLE) return fs_refusal(a, CELL_FS_EPERM, CELL_FS_EROFS);
    if (b.where != FS_WRITABLE) return fs_refusal(b, CELL_FS_EPERM, CELL_FS_EROFS);
    if (a.mount_root || b.mount_root) return CELL_FS_EBUSY;
#if defined(__APPLE__)
    const int r = renamex_np(a.host, b.host, RENAME_EXCL);
#elif defined(_WIN32)
    struct stat st;
    int r;
    if (stat(b.host, &st) == 0) { errno = EEXIST; r = -1; }
    else r = rename(a.host, b.host);
#else
    struct stat st;
    int r;
    if (lstat(b.host, &st) == 0) { errno = EEXIST; r = -1; }
    else r = rename(a.host, b.host);
#endif
    if (r == 0) return CELL_OK;
    if (errno == EEXIST || errno == ENOTEMPTY) return CELL_FS_EEXIST;
    if (errno == ENOENT) return CELL_FS_ENOENT;
    if (errno == ENOTDIR) return CELL_FS_ENOTDIR;
    return CELL_FS_EIO;
}
static void cellFsRename(ppu_context* ctx)
{
    char gfrom[1024], gto[1024];
    guest_strcpy(gfrom, (uint32_t)ctx->gpr[3], sizeof gfrom);
    guest_strcpy(gto, (uint32_t)ctx->gpr[4], sizeof gto);
    const int32_t rc = fs_rename(gfrom, gto);
    if (getenv("PS3_FSLOG")) fprintf(stderr, "[fs] rename '%s' -> '%s' -> 0x%08X\n", gfrom, gto, (uint32_t)rc);
    ctx->gpr[3] = (uint64_t)(int64_t)rc;
}
/* cellFsTruncate(path, size): only inside the writable mounts. It was cellFs.c's, through its
 * mapping table. As lv2 (RPCS3's sys_fs_truncate): EISDIR for "/" and for a directory,
 * EROFS on a read-only mount, ENOENT for a missing file; the file grows with zeros or is cut. */
static int32_t fs_truncate(const char* gpath, uint64_t size)
{
    fs_target t;
    fs_target_of(gpath, &t);
    if (t.where != FS_WRITABLE) return fs_refusal(t, CELL_FS_EISDIR, CELL_FS_EROFS);
    struct stat st;
    if (t.mount_root || (stat(t.host, &st) == 0 && S_ISDIR(st.st_mode))) return CELL_FS_EISDIR;
#ifdef _WIN32
    {
        int tfd = open(t.host, O_RDWR | O_BINARY);
        if (tfd >= 0) {
            int cr = _chsize_s(tfd, (long long)size);
            close(tfd);
            if (cr == 0) return CELL_OK;
        }
    }
#else
    if (truncate(t.host, (off_t)size) == 0) return CELL_OK;
#endif
    if (errno == ENOENT) return CELL_FS_ENOENT;
    if (errno == ENOTDIR) return CELL_FS_ENOTDIR;
    if (errno == EISDIR) return CELL_FS_EISDIR;
    return CELL_FS_EIO;
}
static void cellFsTruncate(ppu_context* ctx)
{
    char gpath[1024];
    guest_strcpy(gpath, (uint32_t)ctx->gpr[3], sizeof gpath);
    const int32_t rc = fs_truncate(gpath, ctx->gpr[4]);
    if (getenv("PS3_FSLOG")) fprintf(stderr, "[fs] truncate '%s' size=%llu -> 0x%08X\n", gpath,
                                     (unsigned long long)ctx->gpr[4], (uint32_t)rc);
    ctx->gpr[3] = (uint64_t)(int64_t)rc;
}
/* cellFsUnlink(path) and cellFsRmdir(path) remove for real, only inside the writable mounts
 * (fs_target_of above). Answers follow RPCS3's sys_fs_unlink / sys_fs_rmdir: a missing path
 * is ENOENT; unlink of a directory is EISDIR, rmdir of a file ENOTDIR and of a non-empty
 * directory ENOTEMPTY; a read-only mount EROFS; "/" EISDIR (unlink) or EPERM (rmdir). The
 * mount's own root is never removed (EBUSY / EISDIR). */
static int32_t fs_remove(const char* gpath, bool dir)
{
    fs_target t;
    fs_target_of(gpath, &t);
    if (t.where != FS_WRITABLE) return fs_refusal(t, dir ? CELL_FS_EPERM : CELL_FS_EISDIR, CELL_FS_EROFS);
    if (t.mount_root) return dir ? CELL_FS_EBUSY : CELL_FS_EISDIR;
    const char* hpath = t.host;
    struct stat st;
#ifdef _WIN32
    if (stat(hpath, &st) != 0) return errno == ENOTDIR ? CELL_FS_ENOTDIR : CELL_FS_ENOENT;
#else
    if (lstat(hpath, &st) != 0) return errno == ENOTDIR ? CELL_FS_ENOTDIR : CELL_FS_ENOENT;   /* a symlink is removed, not followed */
#endif
    if (!dir && S_ISDIR(st.st_mode)) return CELL_FS_EISDIR;
    if (dir && !S_ISDIR(st.st_mode)) return CELL_FS_ENOTDIR;
    if ((dir ? rmdir(hpath) : unlink(hpath)) == 0) return CELL_OK;
    if (errno == ENOENT) return CELL_FS_ENOENT;
    if (errno == ENOTEMPTY || errno == EEXIST) return CELL_FS_ENOTEMPTY;
    if (errno == ENOTDIR) return CELL_FS_ENOTDIR;
    return CELL_FS_EIO;
}
static void fs_remove_call(ppu_context* ctx, bool dir)
{
    char gpath[1024];
    guest_strcpy(gpath, (uint32_t)ctx->gpr[3], sizeof gpath);
    const int32_t rc = fs_remove(gpath, dir);
    if (getenv("PS3_FSLOG")) fprintf(stderr, "[fs] %s '%s' -> 0x%08X\n", dir ? "rmdir" : "unlink", gpath, (uint32_t)rc);
    ctx->gpr[3] = (uint64_t)(int64_t)rc;
}
static void cellFsRmdir(ppu_context* ctx)  { fs_remove_call(ctx, true); }
static void cellFsUnlink(ppu_context* ctx) { fs_remove_call(ctx, false); }
static void cellFsFsync(ppu_context* ctx)
{
    int fd = (int)(uint32_t)ctx->gpr[3];
    if (FILE* f = fd_file(fd)) fflush(f);
    ctx->gpr[3] = CELL_OK;
}
/* File-area preallocation (LBP cache warm-up spams this): host filesystems
 * grow files on write, so accepting is correct -- no preallocation needed. */
static void cellFsAllocateFileAreaWithoutZeroFill(ppu_context* ctx) { ctx->gpr[3] = CELL_OK; }

/* Free space for (path, u32* block_size, u64* free_block_count). Unregistered,
 * the call took the unresolved-NID path: CELL_OK with both out-params left as
 * unwritten, so a title sizing a cache read whatever was there. Report a
 * 4 KiB block and 32 GiB free: enough for any cache, and the same on every host. */
static void cellFsGetFreeSize(ppu_context* ctx)
{
    uint32_t bs = (uint32_t)ctx->gpr[4], fb = (uint32_t)ctx->gpr[5];
    if (bs) vm_write32(bs, 4096);
    if (fb) vm_write64(fb, (32ULL << 30) / 4096);
    ctx->gpr[3] = CELL_OK;
}
/* cellFsFtruncate(fd, size): the fds are this file's, so the call must be too. It was only
 * cellFs.c's, whose own table never holds these fds, so every call answered EBADF; GT6 then
 * stopped its first boot after the install with "Insufficient free space on HDD" when it
 * sized its user database. As lv2 (RPCS3's sys_fs_ftruncate): EBADF for a file that is not
 * open or not open for writing; the file grows with zeros or is cut. */
static void cellFsFtruncate(ppu_context* ctx)
{
    const int fd = (int)(uint32_t)ctx->gpr[3];
    const uint64_t size = ctx->gpr[4];
    FILE* f = fd_file(fd);
    const uint32_t acc = f ? (g_fd_flags[fd] & 0x3) : 0;
    int32_t rc = CELL_OK;
    if (!f || acc == CELL_FS_O_RDONLY) {
        rc = CELL_FS_EBADF;
    } else {
        std::lock_guard<std::mutex> hold(g_fd_lock);
        fflush(f);
#ifdef _WIN32
        const int bad = _chsize_s(_fileno(f), (long long)size) != 0;
#else
        const int bad = ftruncate(fileno(f), (off_t)size) != 0;
#endif
        if (bad) rc = CELL_FS_EIO;
    }
    if (getenv("PS3_FSLOG")) fprintf(stderr, "[fs] ftruncate fd=%d size=%llu -> 0x%08X\n", fd,
                                     (unsigned long long)size, (uint32_t)rc);
    ctx->gpr[3] = (uint64_t)(int64_t)rc;
}
static void cellFsChmod(ppu_context* ctx) { ctx->gpr[3] = CELL_OK; }   /* host ignores PS3 mode bits */
static void cellFsUtime(ppu_context* ctx) { ctx->gpr[3] = CELL_OK; }   /* timestamps are not modelled */
/* SDATA opened from an already-open fd is not implemented: fail visibly rather
 * than return CELL_OK with *sdata_fd never written. */
static void cellFsSdataOpenByFd(ppu_context* ctx)
{
    static int n;
    if (PS3_LOG_FIRST(n, 4)) fprintf(stderr, "[fs] cellFsSdataOpenByFd(fd=%d) not implemented -> CELL_ENOSYS\n",
                         (int)(uint32_t)ctx->gpr[3]);
    ctx->gpr[3] = (uint64_t)(int64_t)CELL_FS_ENOSYS;
}

/* ---- cellFs AIO -----------------------------------------------------------
 *
 * Scott Pilgrim loads everything through cellFsAioRead: it opens gamedata.fat
 * with cellFsOpen and then never calls cellFsRead again. With the AIO NIDs
 * unresolved, its loader thread submitted requests that nothing ever completed
 * and the whole boot parked -- one open, no reads, and the main thread spinning.
 *
 * CellFsAio, big-endian, 0x28 bytes:
 *   0x00 u32 fd    0x08 u64 offset    0x10 u32 buf    0x18 u64 size    0x20 u64 user_data
 *
 * The completion callback is (CellFsAio* aio, s32 error, s32 id, u64 size).
 *
 * ponytail: the read runs synchronously and the callback fires before the
 * submit call returns. A title that submits, THEN arms the thing the callback
 * signals, would miss it -- move completion to a worker thread if one shows up.
 */
#ifdef _WIN32
#  define HOST_FSEEK64(f,off) _fseeki64((f), (int64_t)(off), SEEK_SET)
#  define HOST_FTELL64(f)     _ftelli64(f)
#  define HOST_LOCKFILE(f)    _lock_file(f)
#  define HOST_UNLOCKFILE(f)  _unlock_file(f)
#else
#  define HOST_FSEEK64(f,off) fseeko((f), (off_t)(off), SEEK_SET)
#  define HOST_FTELL64(f)     ftello(f)
#  define HOST_LOCKFILE(f)    flockfile(f)
#  define HOST_UNLOCKFILE(f)  funlockfile(f)
#endif

static uint32_t guest_be32(uint32_t a)
{
    if (ppu_vm_size && (uint64_t)a + 4 > ppu_vm_size) return 0;
    return ((uint32_t)vm_base[a] << 24) | ((uint32_t)vm_base[a+1] << 16) |
           ((uint32_t)vm_base[a+2] << 8) | (uint32_t)vm_base[a+3];
}
static uint64_t guest_be64(uint32_t a)
{
    return ((uint64_t)guest_be32(a) << 32) | guest_be32(a + 4);
}

static void cellFsAioInit(ppu_context* ctx)   { ctx->gpr[3] = CELL_OK; }
static void cellFsAioFinish(ppu_context* ctx) { ctx->gpr[3] = CELL_OK; }
/* Nothing is ever outstanding, so a cancel has nothing to find. Real cellFs
 * answers CELL_FS_ENOENT for an unknown id and callers treat that as "already
 * done", which is exactly true here. */
static void cellFsAioCancel(ppu_context* ctx) { ctx->gpr[3] = CELL_OK; }

static void cellFsAioRead(ppu_context* ctx)
{
    uint32_t aio    = (uint32_t)ctx->gpr[3];
    uint32_t id_ptr = (uint32_t)ctx->gpr[4];
    uint32_t cb_opd = (uint32_t)ctx->gpr[5];

    int      fd     = (int)guest_be32(aio + 0x00);
    uint64_t offset = guest_be64(aio + 0x08);
    uint32_t buf    = guest_be32(aio + 0x10);
    uint64_t size   = guest_be64(aio + 0x18);

    static std::atomic<int32_t> s_next_id{1};
    int32_t id = s_next_id++;
    if (id_ptr) vm_write32(id_ptr, (uint32_t)id);

    size_t n = 0;
    int32_t err = CELL_FS_ENOENT;
    if (const int vh = fd_vfile(fd); vh >= 0 && g_vfile_ops.pread) {
        if (ppu_vm_size && (uint64_t)buf + size > ppu_vm_size) size = ppu_vm_size - buf;
        fs_prefault(buf, size);
        const uint64_t pf0 = ps3_perf_ledger_on() ? ps3_perf_now() : 0;
        const int64_t got = g_vfile_ops.pread(vh, offset, vm_base + buf, (size_t)size);
        if (pf0) ps3_perf_file_read(fd >= 0 && fd < FS_MAX ? g_fd_path[fd] : "?", ps3_perf_now() - pf0);
        if (got < 0) { n = 0; err = CELL_FS_EIO; }
        else         { n = (size_t)got; err = CELL_OK; }
    } else if (FILE* f = fd_file(fd)) {
        if (ppu_vm_size && (uint64_t)buf + size > ppu_vm_size) size = ppu_vm_size - buf;
        fs_prefault(buf, size);
        /* AIO reads are absolute: they must not move the fd's own position,
         * and the guest issues them from several threads at once (FIOS media
         * threads, audio streamers) on the same fd as its plain reads. A bare
         * seek + read on the shared FILE* did both: another thread's seek
         * could land between the two, and the next cellFsRead continued from
         * wherever the AIO stopped. Hold the stream lock across seek, read
         * and the seek back (stdio's own calls take the same lock). */
        const uint64_t pf0 = ps3_perf_ledger_on() ? ps3_perf_now() : 0;
        HOST_LOCKFILE(f);
        const int64_t pos = (int64_t)HOST_FTELL64(f);
        if (HOST_FSEEK64(f, offset) == 0)
            n = fread(vm_base + buf, 1, (size_t)size, f);
        if (pos >= 0) HOST_FSEEK64(f, pos);
        HOST_UNLOCKFILE(f);
        if (pf0) ps3_perf_file_read(fd >= 0 && fd < FS_MAX ? g_fd_path[fd] : "?", ps3_perf_now() - pf0);
        err = CELL_OK;
    }
    if (getenv("PS3_FSLOG"))
        fprintf(stderr, "[fs] aio read id=%d fd=%d off=%llu size=%llu -> %zu\n",
                id, fd, (unsigned long long)offset, (unsigned long long)size, n);

    ctx->gpr[3] = CELL_OK;
    if (cb_opd) ps3_invoke_guest(cb_opd, aio, (uint64_t)(int64_t)err,
                                 (uint64_t)(int64_t)id, (uint64_t)n, 0, 0, 0, 0);
}

/* cellFsReadWithOffset(fd, offset, buf, size, nread) and
 * cellFsWriteWithOffset(fd, offset, buf, size, nwrite): pread/pwrite. They
 * name their own offset and leave the fd's position alone, so they take the
 * stream lock across seek, transfer and seek back, as cellFsAioRead does.
 * Error answers follow RPCS3's cellFs.cpp and lv2/sys_fs.cpp (GPL-2.0), and
 * every error writes the count as 0: a NULL buffer is CELL_EFAULT; an unknown
 * fd, a read on an O_WRONLY fd, and a write on an O_RDONLY or O_APPEND fd are
 * CELL_EBADF.
 * Gran Turismo 6 reads GT.VOL and its PDIPFS files this way; unregistered,
 * the import faked CELL_OK with nothing read. */
static void fs_rw_with_offset(ppu_context* ctx, bool write)
{
    const int      fd     = (int)(uint32_t)ctx->gpr[3];
    const uint64_t offset = ctx->gpr[4];
    const uint32_t buf    = (uint32_t)ctx->gpr[5];
    uint64_t       size   = ctx->gpr[6];
    const uint32_t n_ptr  = (uint32_t)ctx->gpr[7];
    if (!buf) {
        if (n_ptr) vm_write64(n_ptr, 0);
        ctx->gpr[3] = (uint64_t)(int64_t)CELL_FS_EFAULT;
        return;
    }
    if (const int vh = fd_vfile(fd); vh >= 0 && g_vfile_ops.pread) {
        if (write) {
            if (n_ptr) vm_write64(n_ptr, 0);
            ctx->gpr[3] = (uint64_t)(int64_t)CELL_FS_EBADF;
            return;
        }
        if (ppu_vm_size && (uint64_t)buf + size > ppu_vm_size) size = ppu_vm_size - buf;
        fs_prefault(buf, size);
        const int64_t got = g_vfile_ops.pread(vh, offset, vm_base + buf, (size_t)size);
        if (got < 0) {
            if (n_ptr) vm_write64(n_ptr, 0);
            ctx->gpr[3] = (uint64_t)(int64_t)CELL_FS_EIO;
            return;
        }
        if (n_ptr) vm_write64(n_ptr, (uint64_t)got);
        ctx->gpr[3] = CELL_OK;
        return;
    }
    FILE* f = fd_file(fd);
    const uint32_t acc = f ? (g_fd_flags[fd] & 0x3) : 0;
    if (!f || (!write && acc == CELL_FS_O_WRONLY)
           || (write && (acc == CELL_FS_O_RDONLY || (g_fd_flags[fd] & CELL_FS_O_APPEND)))) {
        if (n_ptr) vm_write64(n_ptr, 0);
        ctx->gpr[3] = (uint64_t)(int64_t)CELL_FS_EBADF;
        return;
    }
    if (ppu_vm_size && (uint64_t)buf + size > ppu_vm_size) size = ppu_vm_size - buf;
    fs_prefault(buf, size);
    size_t n = 0;
    HOST_LOCKFILE(f);
    const int64_t pos = (int64_t)HOST_FTELL64(f);
    if (HOST_FSEEK64(f, offset) == 0)
        n = write ? fwrite(vm_base + buf, 1, (size_t)size, f)
                  : fread(vm_base + buf, 1, (size_t)size, f);
    if (write) fflush(f);
    if (pos >= 0) HOST_FSEEK64(f, pos);
    HOST_UNLOCKFILE(f);
    if (getenv("PS3_FSLOG")) {
        /* nz: how many of the transfer's 64-byte blocks hold a non-zero byte (a read or a
         * write of all zeros stands out). */
        size_t nz = 0;
        for (size_t o = 0; o < n; o += 64) {
            const size_t e = o + 64 < n ? o + 64 : n;
            for (size_t k = o; k < e; k++) if (vm_base[buf + k]) { nz++; break; }
        }
        fprintf(stderr, "[fs] %s with offset fd=%d off=%llu size=%llu -> %zu buf=0x%08X nz=%zu/%zu lr=0x%08X%s%s\n",
                write ? "write" : "read", fd, (unsigned long long)offset,
                (unsigned long long)size, n, buf, nz, (n + 63) / 64, (uint32_t)ctx->lr,
                (fd >= 0 && fd < FS_MAX && g_fd_path[fd][0]) ? " " : "",
                (fd >= 0 && fd < FS_MAX) ? g_fd_path[fd] : "");
    }
    if (n_ptr) vm_write64(n_ptr, n);
    ctx->gpr[3] = CELL_OK;
}
static void cellFsReadWithOffset(ppu_context* ctx)  { fs_rw_with_offset(ctx, false); }
static void cellFsWriteWithOffset(ppu_context* ctx) { fs_rw_with_offset(ctx, true); }

extern "C" void ppu_fs_register(void)
{
    ps3_hle_register_ctx(ps3_compute_nid("cellFsOpen"),     "cellFsOpen",     cellFsOpen);
    /* Register by the literal import NID: LBP imports 0xB1840B53 for
     * cellFsSdataOpen, which ps3_compute_nid("cellFsSdataOpen") does NOT match
     * (the real exported symbol name differs from the friendly name). */
    ps3_hle_register_ctx(0xB1840B53u, "cellFsSdataOpen", cellFsSdataOpen);
    ps3_hle_register_ctx(ps3_compute_nid("cellFsClose"),    "cellFsClose",    cellFsClose);
    ps3_hle_register_ctx(ps3_compute_nid("cellFsRead"),     "cellFsRead",     cellFsRead);
    ps3_hle_register_ctx(ps3_compute_nid("cellFsWrite"),    "cellFsWrite",    cellFsWrite);
    ps3_hle_register_ctx(ps3_compute_nid("cellFsReadWithOffset"),  "cellFsReadWithOffset",  cellFsReadWithOffset);
    ps3_hle_register_ctx(ps3_compute_nid("cellFsWriteWithOffset"), "cellFsWriteWithOffset", cellFsWriteWithOffset);
    ps3_hle_register_ctx(ps3_compute_nid("cellFsLseek"),    "cellFsLseek",    cellFsLseek);
    ps3_hle_register_ctx(ps3_compute_nid("cellFsFGetBlockSize"), "cellFsFGetBlockSize", cellFsFGetBlockSize);
    ps3_hle_register_ctx(ps3_compute_nid("cellFsGetBlockSize"),  "cellFsGetBlockSize",  cellFsGetBlockSize);
    ps3_hle_register_ctx(ps3_compute_nid("cellFsStat"),     "cellFsStat",     cellFsStat);
    ps3_hle_register_ctx(ps3_compute_nid("cellFsFstat"),    "cellFsFstat",    cellFsFstat);
    ps3_hle_register_ctx(ps3_compute_nid("cellFsOpendir"),  "cellFsOpendir",  cellFsOpendir);
    ps3_hle_register_ctx(ps3_compute_nid("cellFsGetDirectoryEntries"), "cellFsGetDirectoryEntries", cellFsGetDirectoryEntries);
    ps3_hle_register_ctx(ps3_compute_nid("cellFsReaddir"),  "cellFsReaddir",  cellFsReaddir);
    ps3_hle_register_ctx(ps3_compute_nid("cellFsClosedir"), "cellFsClosedir", cellFsClosedir);
    ps3_hle_register_ctx(ps3_compute_nid("cellFsMkdir"),    "cellFsMkdir",    cellFsMkdir);
    ps3_hle_register_ctx(ps3_compute_nid("cellFsRmdir"),    "cellFsRmdir",    cellFsRmdir);
    ps3_hle_register_ctx(ps3_compute_nid("cellFsRename"),   "cellFsRename",   cellFsRename);
    ps3_hle_register_ctx(ps3_compute_nid("cellFsTruncate"), "cellFsTruncate", cellFsTruncate);
    ps3_hle_register_ctx(ps3_compute_nid("cellFsUnlink"),   "cellFsUnlink",   cellFsUnlink);
    ps3_hle_register_ctx(ps3_compute_nid("cellFsFsync"),    "cellFsFsync",    cellFsFsync);
    ps3_hle_register_ctx(ps3_compute_nid("cellFsGetFreeSize"),   "cellFsGetFreeSize",   cellFsGetFreeSize);
    ps3_hle_register_ctx(ps3_compute_nid("cellFsChmod"),         "cellFsChmod",         cellFsChmod);
    ps3_hle_register_ctx(ps3_compute_nid("cellFsUtime"),         "cellFsUtime",         cellFsUtime);
    ps3_hle_register_ctx(ps3_compute_nid("cellFsFtruncate"),     "cellFsFtruncate",     cellFsFtruncate);
    ps3_hle_register_ctx(ps3_compute_nid("cellFsSdataOpenByFd"), "cellFsSdataOpenByFd", cellFsSdataOpenByFd);
    ps3_hle_register_ctx(ps3_compute_nid("cellFsAllocateFileAreaWithoutZeroFill"),
                         "cellFsAllocateFileAreaWithoutZeroFill", cellFsAllocateFileAreaWithoutZeroFill);
    /* AIO by literal import NID -- ps3_compute_nid() of the friendly name does
     * not match the exported symbols. */
    ps3_hle_register_ctx(0xDB869F20u, "cellFsAioInit",   cellFsAioInit);
    ps3_hle_register_ctx(0x9F951810u, "cellFsAioFinish", cellFsAioFinish);
    ps3_hle_register_ctx(0xC1C507E7u, "cellFsAioRead",   cellFsAioRead);
    ps3_hle_register_ctx(0x7F13FC8Cu, "cellFsAioCancel", cellFsAioCancel);
}
