/*
 * ps3recomp - cellFs imports registered by ppu_fs_register().
 *
 * A firmware import with no registered handler takes the unresolved-NID path:
 * CELL_OK with every out-parameter left unwritten. This fixture compiles
 * ppu_fs.cpp in, records each ps3_hle_register_ctx() call, and checks four
 * imports a title can call during boot:
 *   - each is registered under the NID a title imports it by;
 *   - cellFsGetFreeSize writes a block size and a non-zero free block count
 *     (both big-endian) and returns CELL_OK;
 *   - cellFsChmod and cellFsUtime return CELL_OK;
 *   - cellFsSdataOpenByFd returns CELL_ENOSYS instead of a silent CELL_OK;
 *   - cellFsUnlink and cellFsRmdir remove for real, with RPCS3's answers
 *     (ENOENT, EISDIR, ENOTDIR, ENOTEMPTY, EROFS on /dev_bdvd), and only inside
 *     /dev_hdd0 and /dev_hdd1: '..' and symlink escapes, other devices and
 *     device-less paths, and the USRDIR fallback into the disc never delete;
 *   - cellFsMkdir, cellFsRename, cellFsTruncate and an open with write access,
 *     O_CREAT or O_TRUNC go through the same allowlist, with lv2's answers
 *     (EEXIST, EXDEV, EROFS, EPERM for an open on a read-only mount,
 *     ENOTMOUNTED, ENOENT for a relative path): nothing is created, renamed or
 *     changed outside /dev_hdd0 and /dev_hdd1.
 *
 * Driven by tools/test_ppu_fs_imports.py (writes the stub ppu_recomp.h).
 */
#include "ppu_fs.cpp"
#include <vector>

/* ---- link stubs: nothing on the paths this test drives calls them ---- */
extern "C" {
uint8_t* vm_base = nullptr;
uint32_t ppu_vm_size = 0;
void vm_write32(uint64_t a, uint32_t v) { uint32_t be = __builtin_bswap32(v); memcpy(vm_base + a, &be, 4); }
void vm_write64(uint64_t a, uint64_t v) { uint64_t be = __builtin_bswap64(v); memcpy(vm_base + a, &be, 8); }
void ppu_guest_caller(char* out, size_t n) { if (n) out[0] = 0; }
/* As sys_fs.c's fallback: a missing .../USRDIR/<x> becomes <vfs root>/PS3_GAME/USRDIR/<x>
 * when that exists. Deletes must never take it. */
void ps3_vfs_ps3game_fallback(char* path, size_t cap)
{
    struct stat st;
    const char* u = strstr(path, "/USRDIR/");
    if (!u || stat(path, &st) == 0 || !ppu_vfs_root) return;
    char alt[1100];
    snprintf(alt, sizeof alt, "%s/PS3_GAME/USRDIR/%s", ppu_vfs_root, u + 8);
    if (stat(alt, &st) == 0) snprintf(path, cap, "%s", alt);
}
void ydkj_host_bt(const char* tag) { (void)tag; }
}
ps3_guest_caller_fn g_ps3_guest_caller = nullptr;
const char* edat_resolve(const char* host_path, char* buf, size_t cap) { (void)buf; (void)cap; return host_path; }

struct Reg { uint32_t nid; const char* name; void (*fn)(ppu_context*); };
static std::vector<Reg> g_regs;
extern "C" void ps3_hle_register_ctx(uint32_t nid, const char* name, void (*fn)(ppu_context*))
{
    g_regs.push_back({nid, name, fn});
}

static void (*find(uint32_t nid))(ppu_context*)
{
    for (auto& r : g_regs) if (r.nid == nid) return r.fn;
    return nullptr;
}
static uint32_t rd32(uint32_t a) { uint32_t v; memcpy(&v, vm_base + a, 4); return __builtin_bswap32(v); }
static uint64_t rd64(uint32_t a) { uint64_t v; memcpy(&v, vm_base + a, 8); return __builtin_bswap64(v); }

static int fails = 0;
#define CHECK(c, ...) do { printf((c) ? "[PASS] " : "[FAIL] "); printf(__VA_ARGS__); printf("\n"); \
                           if (!(c)) fails++; } while (0)

int main()
{
    static uint8_t mem[1 << 16];
    vm_base = mem; ppu_vm_size = sizeof mem;
    ppu_fs_register();

    /* NIDs as they appear in a title's cellFs import table. */
    const uint32_t NID_GETFREESIZE = 0xAA3B4BCDu, NID_CHMOD = 0x99406D0Bu,
                   NID_UTIME = 0xBEF554A4u, NID_SDATAOPENBYFD = 0x6D3BB15Bu;
    struct { uint32_t nid; const char* name; } want[] = {
        {NID_GETFREESIZE, "cellFsGetFreeSize"}, {NID_CHMOD, "cellFsChmod"},
        {NID_UTIME, "cellFsUtime"},             {NID_SDATAOPENBYFD, "cellFsSdataOpenByFd"},
    };
    for (auto& w : want) {
        CHECK(ps3_compute_nid(w.name) == w.nid, "%s: NID 0x%08X is the hash of its name", w.name, w.nid);
        CHECK(find(w.nid) != nullptr, "%s: handler registered", w.name);
    }

    ppu_context ctx;
    if (auto f = find(NID_GETFREESIZE)) {   /* (path, u32* block_size, u64* free_block_count) */
        memset(&ctx, 0, sizeof ctx);
        strcpy((char*)mem + 0x100, "/dev_hdd0");
        memset(mem + 0x200, 0xEE, 16);
        ctx.gpr[3] = 0x100; ctx.gpr[4] = 0x200; ctx.gpr[5] = 0x208;
        f(&ctx);
        uint32_t bs = rd32(0x200); uint64_t fb = rd64(0x208);
        CHECK(ctx.gpr[3] == 0, "cellFsGetFreeSize returns CELL_OK");
        CHECK(bs == 4096, "cellFsGetFreeSize block_size = %u", bs);
        CHECK(fb != 0 && fb != 0xEEEEEEEEEEEEEEEEull, "cellFsGetFreeSize free_block_count = %llu",
              (unsigned long long)fb);
    }
    /* cellFsFtruncate on this layer's own fds: grows, cuts, refuses a read-only or closed fd. */
    {
        char root[512];
        const char* tmp = getenv("TMPDIR");
        snprintf(root, sizeof root, "%s/ps3recomp-fs-ftrunc-XXXXXX", tmp && *tmp ? tmp : "/tmp");
        const bool made = mkdtemp(root) != nullptr;
        CHECK(made, "scratch folder (ftruncate)");
        setenv("PS3_HDD0_ROOT", root, 1);
        auto op = find(ps3_compute_nid("cellFsOpen")), cl = find(ps3_compute_nid("cellFsClose")),
             ft = find(ps3_compute_nid("cellFsFtruncate"));
        CHECK(ft != nullptr, "cellFsFtruncate: handler registered (NID 0x%08X)", ps3_compute_nid("cellFsFtruncate"));
        auto open_ = [&](const char* g, uint32_t flags) {
            memset(&ctx, 0, sizeof ctx); strcpy((char*)mem + 0x300, g);
            ctx.gpr[3] = 0x300; ctx.gpr[4] = flags; ctx.gpr[5] = 0x400; op(&ctx);
            return std::make_pair((uint32_t)ctx.gpr[3], rd32(0x400));
        };
        auto trunc = [&](uint32_t fd, uint64_t size) {
            memset(&ctx, 0, sizeof ctx); ctx.gpr[3] = fd; ctx.gpr[4] = size; ft(&ctx);
            return (uint32_t)ctx.gpr[3];
        };
        if (op && cl && ft) {
            char p[700]; struct stat st;
            snprintf(p, sizeof p, "%s/db.dat", root);
            auto o = open_("/dev_hdd0/db.dat", 0x2 | 0x40);   /* RDWR | CREAT */
            CHECK(o.first == 0, "open for writing (0x%08X)", o.first);
            uint32_t r = trunc(o.second, 8u << 20);
            const bool grown = stat(p, &st) == 0 && st.st_size == (8 << 20);
            CHECK(r == 0 && grown, "ftruncate grows the file to 8 MB (0x%08X)", r);
            r = trunc(o.second, 100);
            const bool cut = stat(p, &st) == 0 && st.st_size == 100;
            CHECK(r == 0 && cut, "ftruncate cuts it to 100 bytes (0x%08X)", r);
            /* lv2's write has handed the bytes to the file system when it returns: another
             * reader sees them with the fd still open, and a process killed now keeps them. */
            if (auto wr = find(ps3_compute_nid("cellFsWrite"))) {
                memcpy(mem + 0x500, "LIVE", 4); memset(mem + 0x600, 0xEE, 8);
                memset(&ctx, 0, sizeof ctx);
                ctx.gpr[3] = o.second; ctx.gpr[4] = 0x500; ctx.gpr[5] = 4; ctx.gpr[6] = 0x600; wr(&ctx);
                r = (uint32_t)ctx.gpr[3];
                char got[5] = {0};
                const int hf = open(p, O_RDONLY);
                const bool seen = hf >= 0 && read(hf, got, 4) == 4 && memcmp(got, "LIVE", 4) == 0;
                if (hf >= 0) close(hf);
                CHECK(r == 0 && rd64(0x600) == 4 && seen,
                      "cellFsWrite reaches the host file before close (0x%08X, read back '%s')", r, got);
            } else CHECK(false, "cellFsWrite: handler registered");
            memset(&ctx, 0, sizeof ctx); ctx.gpr[3] = o.second; cl(&ctx);
            r = trunc(o.second, 0);
            CHECK(r == 0x8001002Au, "ftruncate of a closed fd is EBADF (0x%08X)", r);
            auto ro = open_("/dev_hdd0/db.dat", 0);       /* RDONLY */
            r = trunc(ro.second, 0);
            CHECK(ro.first == 0 && r == 0x8001002Au, "ftruncate of a read-only fd is EBADF (0x%08X)", r);
            if (auto wr = find(ps3_compute_nid("cellFsWrite"))) {   /* (fd, buf, nbytes, u64* nwrite) */
                memcpy(mem + 0x500, "data", 4); memset(mem + 0x600, 0xEE, 8);
                memset(&ctx, 0, sizeof ctx);
                ctx.gpr[3] = ro.second; ctx.gpr[4] = 0x500; ctx.gpr[5] = 4; ctx.gpr[6] = 0x600; wr(&ctx);
                r = (uint32_t)ctx.gpr[3];
                CHECK(r == 0x8001002Au && rd64(0x600) == 0 && stat(p, &st) == 0 && st.st_size == 100,
                      "cellFsWrite to a read-only fd is EBADF, 0 written, file unchanged (0x%08X)", r);
            } else CHECK(false, "cellFsWrite: handler registered");
            memset(&ctx, 0, sizeof ctx); ctx.gpr[3] = ro.second; cl(&ctx);
            unlink(p);
        }
        rmdir(root);
    }
    struct { uint32_t nid; const char* name; uint32_t ret; } rets[] = {
        {NID_CHMOD, "cellFsChmod", 0}, {NID_UTIME, "cellFsUtime", 0},
        {NID_SDATAOPENBYFD, "cellFsSdataOpenByFd", 0x80010003u /* CELL_ENOSYS */}};
    for (auto& r : rets) if (auto f = find(r.nid)) {
        memset(&ctx, 0, sizeof ctx); ctx.gpr[3] = 0x100;
        f(&ctx);
        CHECK((uint32_t)ctx.gpr[3] == r.ret, "%s returns 0x%08X (want 0x%08X)", r.name, (uint32_t)ctx.gpr[3], r.ret);
    }
    /* cellFsUnlink / cellFsRmdir on a scratch /dev_hdd0 (PS3_HDD0_ROOT, read on first use). */
    {
        char root[512];
        const char* tmp = getenv("TMPDIR");
        snprintf(root, sizeof root, "%s/ps3recomp-fs-rm-XXXXXX", tmp && *tmp ? tmp : "/tmp");
        const bool made = mkdtemp(root) != nullptr;
        CHECK(made, "scratch folder");
        setenv("PS3_HDD0_ROOT", root, 1);
        char p[700];
        snprintf(p, sizeof p, "%s/d", root);         mkdir(p, 0755);
        snprintf(p, sizeof p, "%s/d/f", root);       fclose(fopen(p, "w"));
        snprintf(p, sizeof p, "%s/e", root);         mkdir(p, 0755);
        const uint32_t NID_UNLINK = 0x7F4677A8u, NID_RMDIR = 0x2796FDF3u;
        CHECK(ps3_compute_nid("cellFsUnlink") == NID_UNLINK && ps3_compute_nid("cellFsRmdir") == NID_RMDIR,
              "cellFsUnlink / cellFsRmdir NIDs");
        auto un = find(NID_UNLINK), rm = find(NID_RMDIR);
        auto call = [&](void (*f)(ppu_context*), const char* g) {
            memset(&ctx, 0, sizeof ctx); strcpy((char*)mem + 0x300, g); ctx.gpr[3] = 0x300; f(&ctx);
            return (uint32_t)ctx.gpr[3];
        };
        if (un && rm) {   /* CHECK evaluates its condition twice: each call runs once, first */
            struct stat st;
            uint32_t r;
            r = call(rm, "/dev_hdd0/d");      CHECK(r == 0x80010036u, "rmdir of a non-empty directory is ENOTEMPTY (0x%08X)", r);
            r = call(rm, "/dev_hdd0/d/f");    CHECK(r == 0x8001002Eu, "rmdir of a file is ENOTDIR (0x%08X)", r);
            r = call(un, "/dev_hdd0/d");      CHECK(r == 0x80010012u, "unlink of a directory is EISDIR (0x%08X)", r);
            snprintf(p, sizeof p, "%s/d/f", root);
            r = call(un, "/dev_hdd0/d/f");    const int gone_f = stat(p, &st) != 0;
            CHECK(r == 0 && gone_f, "unlink removes the file (0x%08X)", r);
            r = call(un, "/dev_hdd0/d/f");    CHECK(r == 0x80010006u, "unlink of a missing file is ENOENT (0x%08X)", r);
            snprintf(p, sizeof p, "%s/d", root);
            r = call(rm, "/dev_hdd0/d");      const int gone_d = stat(p, &st) != 0;
            CHECK(r == 0 && gone_d, "rmdir removes the empty directory (0x%08X)", r);
            r = call(rm, "/dev_hdd0/d");      CHECK(r == 0x80010006u, "rmdir of a missing directory is ENOENT (0x%08X)", r);
            r = call(un, "/dev_bdvd/PS3_GAME/PARAM.SFO"); CHECK(r == 0x80010026u, "unlink on /dev_bdvd is EROFS (0x%08X)", r);
            r = call(rm, "/dev_hdd0/e");      CHECK(r == 0, "rmdir of a second empty directory (0x%08X)", r);
        }
        rmdir(root);
    }
    /* Deletes are confined to the writable mounts: canonical guest path, an allowlist of
     * /dev_hdd0 and /dev_hdd1, and the resolved parent inside the mount's resolved root. */
    {
        char base[512];
        const char* tmp = getenv("TMPDIR");
        snprintf(base, sizeof base, "%s/ps3recomp-fs-guard-XXXXXX", tmp && *tmp ? tmp : "/tmp");
        const bool made = mkdtemp(base) != nullptr;
        CHECK(made, "scratch folder (guard)");
        char hdd0[600], hdd1[600], bdvd[600], outside[600], p[900];
        snprintf(hdd0, sizeof hdd0, "%s/hdd0", base);       mkdir(hdd0, 0755);
        snprintf(hdd1, sizeof hdd1, "%s/hdd1", base);       mkdir(hdd1, 0755);
        snprintf(bdvd, sizeof bdvd, "%s/bdvd", base);       mkdir(bdvd, 0755);
        snprintf(outside, sizeof outside, "%s/outside", base); mkdir(outside, 0755);
        setenv("PS3_HDD0_ROOT", hdd0, 1);
        setenv("PS3_HDD1_ROOT", hdd1, 1);
        static char vfs[600];
        snprintf(vfs, sizeof vfs, "%s", bdvd);
        ppu_vfs_root = vfs;
        auto touch = [&](const char* rel) { snprintf(p, sizeof p, "%s/%s", base, rel); FILE* f = fopen(p, "w"); if (f) fclose(f); };
        auto exists = [&](const char* rel) { struct stat st; snprintf(p, sizeof p, "%s/%s", base, rel); return lstat(p, &st) == 0; };
        snprintf(p, sizeof p, "%s/PS3_GAME", bdvd);            mkdir(p, 0755);
        snprintf(p, sizeof p, "%s/PS3_GAME/USRDIR", bdvd);     mkdir(p, 0755);
        touch("bdvd/PS3_GAME/USRDIR/keep");
        touch("bdvd/x");
        touch("outside/f");
        snprintf(p, sizeof p, "%s/link", hdd0);
        const bool linked = symlink(outside, p) == 0;
        CHECK(linked, "symlink out of /dev_hdd0");
        snprintf(p, sizeof p, "%s/game", hdd0);                mkdir(p, 0755);
        snprintf(p, sizeof p, "%s/game/T/", hdd0);             mkdir(p, 0755);
        snprintf(p, sizeof p, "%s/game/T/USRDIR", hdd0);       mkdir(p, 0755);
        touch("hdd1/c");
        touch("hdd0/game/T/USRDIR/mine");
        auto un = find(0x7F4677A8u), rm = find(0x2796FDF3u);
        auto call = [&](void (*f)(ppu_context*), const char* g) {
            memset(&ctx, 0, sizeof ctx); strcpy((char*)mem + 0x300, g); ctx.gpr[3] = 0x300; f(&ctx);
            return (uint32_t)ctx.gpr[3];
        };
        if (un && rm) {
            uint32_t r;
            r = call(un, "/dev_hdd0/../../dev_bdvd/x");
            CHECK(r == 0x80010026u && exists("bdvd/x"), "'..' out of /dev_hdd0 into /dev_bdvd is EROFS, file kept (0x%08X)", r);
            r = call(un, "/dev_hdd0/../x");
            CHECK(r == 0x8001003Au && exists("bdvd/x"), "'..' to a device-less path is ENOTMOUNTED, file kept (0x%08X)", r);
            r = call(un, "/dev_hdd0/link/f");
            CHECK(r == 0x80010026u && exists("outside/f"), "a symlink out of /dev_hdd0 is EROFS, target kept (0x%08X)", r);
            r = call(un, "/host_root/x");
            CHECK(r == 0x8001003Au && exists("bdvd/x"), "/host_root is ENOTMOUNTED, file kept (0x%08X)", r);
            r = call(un, "/dev_usb000/x");
            CHECK(r == 0x8001003Au && exists("bdvd/x"), "/dev_usb000 is ENOTMOUNTED, file kept (0x%08X)", r);
            r = call(un, "/x");
            CHECK(r == 0x8001003Au && exists("bdvd/x"), "a device-less path is ENOTMOUNTED, file kept (0x%08X)", r);
            r = call(un, "x");
            CHECK(r == 0x80010006u && exists("bdvd/x"), "a relative path is ENOENT, file kept (0x%08X)", r);
            r = call(un, "/dev_flash/sys/x");
            CHECK(r == 0x80010026u, "/dev_flash is EROFS (0x%08X)", r);
            r = call(un, "/app_home/x");
            CHECK(r == 0x80010026u && exists("bdvd/x"), "/app_home is EROFS (0x%08X)", r);
            r = call(un, "/dev_hdd0/game/T/USRDIR/keep");
            CHECK(r == 0x80010006u && exists("bdvd/PS3_GAME/USRDIR/keep"),
                  "a missing /dev_hdd0 USRDIR file is ENOENT; the disc file it would fall back to is kept (0x%08X)", r);
            r = call(rm, "/dev_hdd0");
            CHECK(r == 0x8001000Au && exists("hdd0"), "rmdir of the /dev_hdd0 mount itself is EBUSY (0x%08X)", r);
            r = call(un, "/dev_hdd0/./game/../game/T/USRDIR/mine");
            CHECK(r == 0 && !exists("hdd0/game/T/USRDIR/mine"), "a canonical path inside /dev_hdd0 deletes (0x%08X)", r);
            r = call(un, "/dev_hdd1/c");
            CHECK(r == 0 && !exists("hdd1/c"), "/dev_hdd1 deletes (0x%08X)", r);
            r = call(un, "/dev_hdd0/link");
            CHECK(r == 0 && !exists("hdd0/link") && exists("outside/f"), "unlink of the symlink removes the link only (0x%08X)", r);
            touch("hdd0/t");
            r = call(un, "/dev_hdd0/t/");
            CHECK(r == 0x8001002Eu && exists("hdd0/t"), "unlink of a file with a trailing '/' is ENOTDIR, file kept (0x%08X)", r);
            r = call(un, "/DEV_HDD0/t");
            CHECK(r == 0x8001003Au && exists("hdd0/t"), "/DEV_HDD0 (wrong case) is ENOTMOUNTED, file kept (0x%08X)", r);
            { char longp[1000] = "/dev_hdd0/"; for (int i = 0; i < 9; i++) strcat(longp, "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa/");
              strcat(longp, "f");
              r = call(un, longp);
              /* ENOENT while the host path fits in PATH_MAX; past it lv2's answer for an
               * over-long path, ENAMETOOLONG. Which one depends on the scratch root's length. */
              char real[PATH_MAX];
              const size_t host = strlen(realpath(hdd0, real) ? real : hdd0) + strlen(longp) - strlen("/dev_hdd0");
              const bool fits = host + 1 < PATH_MAX, over = host >= PATH_MAX;
              CHECK((fits && r == 0x80010006u) || (over && r == 0x80010034u) ||
                    (!fits && !over && (r == 0x80010006u || r == 0x80010034u)),
                    "a long path whose parent is missing is ENOENT, or ENAMETOOLONG past PATH_MAX "
                    "(host length %zu, 0x%08X)", host, r); }
        }
        snprintf(p, sizeof p, "rm -rf '%s'", base);
        (void)!system(p);
    }
    /* Creating, renaming, truncating and opening for writing are confined the same way. */
    {
        char base[512];
        const char* tmp = getenv("TMPDIR");
        snprintf(base, sizeof base, "%s/ps3recomp-fs-wguard-XXXXXX", tmp && *tmp ? tmp : "/tmp");
        const bool made = mkdtemp(base) != nullptr;
        CHECK(made, "scratch folder (write guard)");
        char hdd0[600], hdd1[600], bdvd[600], outside[600], p[900];
        snprintf(hdd0, sizeof hdd0, "%s/hdd0", base);       mkdir(hdd0, 0755);
        snprintf(hdd1, sizeof hdd1, "%s/hdd1", base);       mkdir(hdd1, 0755);
        snprintf(bdvd, sizeof bdvd, "%s/bdvd", base);       mkdir(bdvd, 0755);
        snprintf(outside, sizeof outside, "%s/outside", base); mkdir(outside, 0755);
        setenv("PS3_HDD0_ROOT", hdd0, 1);
        setenv("PS3_HDD1_ROOT", hdd1, 1);
        static char vfs2[600];
        snprintf(vfs2, sizeof vfs2, "%s", bdvd);
        ppu_vfs_root = vfs2;
        auto touch = [&](const char* rel, const char* text) {
            snprintf(p, sizeof p, "%s/%s", base, rel); FILE* f = fopen(p, "w");
            if (f) { fputs(text, f); fclose(f); } };
        auto exists = [&](const char* rel) { struct stat st; snprintf(p, sizeof p, "%s/%s", base, rel); return lstat(p, &st) == 0; };
        auto size_of = [&](const char* rel) { struct stat st; snprintf(p, sizeof p, "%s/%s", base, rel);
                                              return stat(p, &st) == 0 ? (long long)st.st_size : -1LL; };
        auto count = [&](const char* rel) {       /* entries in a folder, to see nothing appeared */
            snprintf(p, sizeof p, "%s/%s", base, rel); DIR* d = opendir(p); int n = 0;
            if (d) { while (struct dirent* e = readdir(d)) if (e->d_name[0] != '.') n++; closedir(d); }
            return n; };
        snprintf(p, sizeof p, "%s/PS3_GAME", bdvd);            mkdir(p, 0755);
        snprintf(p, sizeof p, "%s/PS3_GAME/USRDIR", bdvd);     mkdir(p, 0755);
        touch("bdvd/PS3_GAME/USRDIR/keep", "disc");
        touch("bdvd/x", "disc");
        snprintf(p, sizeof p, "%s/link", hdd0);
        const bool linked = symlink(outside, p) == 0;
        CHECK(linked, "symlink out of /dev_hdd0 (write guard)");
        snprintf(p, sizeof p, "%s/game", hdd0);                mkdir(p, 0755);
        snprintf(p, sizeof p, "%s/game/T", hdd0);              mkdir(p, 0755);
        snprintf(p, sizeof p, "%s/game/T/USRDIR", hdd0);       mkdir(p, 0755);
        touch("hdd0/a", "aaaa");
        touch("hdd0/b", "bb");
        touch("hdd1/c", "c");
        const int bdvd_n = count("bdvd"), outside_n = count("outside");
        auto md = find(ps3_compute_nid("cellFsMkdir")), rn = find(0xF12EECC8u),
             tr = find(0xC9DC3AC5u), op = find(ps3_compute_nid("cellFsOpen")), cl = find(ps3_compute_nid("cellFsClose"));
        CHECK(ps3_compute_nid("cellFsRename") == 0xF12EECC8u && rn != nullptr, "cellFsRename: handler registered");
        CHECK(ps3_compute_nid("cellFsTruncate") == 0xC9DC3AC5u && tr != nullptr, "cellFsTruncate: handler registered");
        auto call1 = [&](void (*f)(ppu_context*), const char* g) {
            memset(&ctx, 0, sizeof ctx); strcpy((char*)mem + 0x300, g); ctx.gpr[3] = 0x300; f(&ctx);
            return (uint32_t)ctx.gpr[3]; };
        auto call2 = [&](void (*f)(ppu_context*), const char* g, const char* h) {
            memset(&ctx, 0, sizeof ctx); strcpy((char*)mem + 0x300, g); strcpy((char*)mem + 0x700, h);
            ctx.gpr[3] = 0x300; ctx.gpr[4] = 0x700; f(&ctx); return (uint32_t)ctx.gpr[3]; };
        auto trunc_ = [&](const char* g, uint64_t n) {
            memset(&ctx, 0, sizeof ctx); strcpy((char*)mem + 0x300, g); ctx.gpr[3] = 0x300; ctx.gpr[4] = n; tr(&ctx);
            return (uint32_t)ctx.gpr[3]; };
        auto open_ = [&](const char* g, uint32_t flags) {
            memset(&ctx, 0, sizeof ctx); strcpy((char*)mem + 0x300, g); memset(mem + 0x400, 0xEE, 4);
            ctx.gpr[3] = 0x300; ctx.gpr[4] = flags; ctx.gpr[5] = 0x400; op(&ctx);
            const uint32_t r = (uint32_t)ctx.gpr[3], fd = rd32(0x400);
            if (r == 0) { memset(&ctx, 0, sizeof ctx); ctx.gpr[3] = fd; cl(&ctx); }
            return r; };
        const uint32_t RDONLY = 0, WRONLY = 1, RDWR = 2, CREAT = 0x40, EXCL = 0x80, TRUNC = 0x200;
        if (md && rn && tr && op && cl) {
            uint32_t r;
            /* mkdir */
            r = call1(md, "database/gt6");
            CHECK(r == 0x80010006u && count("bdvd") == bdvd_n, "mkdir of a relative path is ENOENT; nothing made in the disc (0x%08X)", r);
            r = call1(md, "/database/gt6");
            CHECK(r == 0x8001003Au && count("bdvd") == bdvd_n, "mkdir on no device is ENOTMOUNTED; nothing made (0x%08X)", r);
            r = call1(md, "/dev_bdvd/new");
            CHECK(r == 0x80010026u && !exists("bdvd/new"), "mkdir on /dev_bdvd is EROFS (0x%08X)", r);
            r = call1(md, "/dev_hdd0/../dev_bdvd/new");
            CHECK(r == 0x80010026u && !exists("bdvd/new"), "mkdir '..' into /dev_bdvd is EROFS (0x%08X)", r);
            r = call1(md, "/host_root/new");
            CHECK(r == 0x8001003Au && count("bdvd") == bdvd_n, "mkdir on /host_root is ENOTMOUNTED (0x%08X)", r);
            r = call1(md, "/dev_hdd0/link/new");
            CHECK(r == 0x80010026u && count("outside") == outside_n, "mkdir through a symlink out of /dev_hdd0 is EROFS (0x%08X)", r);
            r = call1(md, "/");
            CHECK(r == 0x80010014u, "mkdir of '/' is EEXIST (0x%08X)", r);
            r = call1(md, "/dev_hdd0");
            CHECK(r == 0x80010014u, "mkdir of the /dev_hdd0 mount is EEXIST (0x%08X)", r);
            r = call1(md, "/dev_hdd0/p/q");
            CHECK(r == 0x80010006u && !exists("hdd0/p"), "mkdir with a missing parent is ENOENT; no parent made (0x%08X)", r);
            r = call1(md, "/dev_hdd0/a/q");
            CHECK(r == 0x8001002Eu, "mkdir under a file is ENOTDIR (0x%08X)", r);
            r = call1(md, "/dev_hdd0/p");
            CHECK(r == 0 && exists("hdd0/p"), "mkdir in /dev_hdd0 makes the folder (0x%08X)", r);
            r = call1(md, "/dev_hdd0/p/");
            CHECK(r == 0x80010014u, "mkdir of an existing folder is EEXIST (0x%08X)", r);
            r = call1(md, "/DEV_HDD0/q");
            CHECK(r == 0x8001003Au && !exists("hdd0/q"), "mkdir on /DEV_HDD0 (wrong case) is ENOTMOUNTED (0x%08X)", r);
            r = call1(md, "/dev_hdd1/cache");
            CHECK(r == 0 && exists("hdd1/cache"), "mkdir in /dev_hdd1 makes the folder (0x%08X)", r);
            /* rename */
            r = call2(rn, "/dev_hdd0/a", "/dev_hdd0/b");
            CHECK(r == 0x80010014u && size_of("hdd0/a") == 4 && size_of("hdd0/b") == 2,
                  "rename onto an existing file is EEXIST; both kept (0x%08X)", r);
            r = call2(rn, "/dev_hdd0/a", "/dev_hdd1/a");
            CHECK(r == 0x80010030u && exists("hdd0/a") && !exists("hdd1/a"), "rename across /dev_hdd0 and /dev_hdd1 is EXDEV (0x%08X)", r);
            r = call2(rn, "/dev_hdd0/a", "/dev_bdvd/a");
            CHECK(r == 0x80010030u && !exists("bdvd/a"), "rename into /dev_bdvd is EXDEV (0x%08X)", r);
            r = call2(rn, "/dev_hdd0/a", "/dev_hdd0/../dev_bdvd/a");
            CHECK(r == 0x80010030u && !exists("bdvd/a"), "rename '..' into /dev_bdvd is EXDEV (0x%08X)", r);
            r = call2(rn, "/dev_bdvd/x", "/dev_bdvd/y");
            CHECK(r == 0x80010026u && exists("bdvd/x") && !exists("bdvd/y"), "rename within /dev_bdvd is EROFS (0x%08X)", r);
            r = call2(rn, "x", "/dev_hdd0/y");
            CHECK(r == 0x80010006u, "rename from a relative path is ENOENT (0x%08X)", r);
            r = call2(rn, "/x", "/y");
            CHECK(r == 0x8001003Au && exists("bdvd/x") && !exists("bdvd/y"), "rename on no device is ENOTMOUNTED (0x%08X)", r);
            r = call2(rn, "/", "/dev_hdd0/y");
            CHECK(r == 0x80010009u, "rename of '/' is EPERM (0x%08X)", r);
            r = call2(rn, "/dev_hdd0/a", "/dev_hdd0/link/a");
            CHECK(r == 0x80010026u && exists("hdd0/a") && count("outside") == outside_n,
                  "rename through a symlink out of /dev_hdd0 is EROFS (0x%08X)", r);
            r = call2(rn, "/dev_hdd0/a", "/dev_hdd0/nodir/a");
            CHECK(r == 0x80010006u && !exists("hdd0/nodir"), "rename to a missing folder is ENOENT; no folder made (0x%08X)", r);
            r = call2(rn, "/dev_hdd0/none", "/dev_hdd0/z");
            CHECK(r == 0x80010006u, "rename of a missing file is ENOENT (0x%08X)", r);
            r = call2(rn, "/dev_hdd0", "/dev_hdd0/z");
            CHECK(r == 0x8001000Au, "rename of the /dev_hdd0 mount is EBUSY (0x%08X)", r);
            r = call2(rn, "/dev_hdd0/a", "/dev_hdd0/p/a2");
            CHECK(r == 0 && !exists("hdd0/a") && size_of("hdd0/p/a2") == 4, "rename within /dev_hdd0 moves the file (0x%08X)", r);
            /* truncate */
            r = trunc_("/dev_bdvd/x", 0);
            CHECK(r == 0x80010026u && size_of("bdvd/x") == 4, "truncate on /dev_bdvd is EROFS; file kept (0x%08X)", r);
            r = trunc_("/dev_hdd0/../dev_bdvd/x", 0);
            CHECK(r == 0x80010026u && size_of("bdvd/x") == 4, "truncate '..' into /dev_bdvd is EROFS (0x%08X)", r);
            r = trunc_("x", 0);
            CHECK(r == 0x80010006u && size_of("bdvd/x") == 4, "truncate of a relative path is ENOENT (0x%08X)", r);
            r = trunc_("/dev_hdd0/p", 0);
            CHECK(r == 0x80010012u, "truncate of a folder is EISDIR (0x%08X)", r);
            r = trunc_("/dev_hdd0/none", 0);
            CHECK(r == 0x80010006u && !exists("hdd0/none"), "truncate of a missing file is ENOENT (0x%08X)", r);
            r = trunc_("/dev_hdd0/p/a2", 1);
            CHECK(r == 0 && size_of("hdd0/p/a2") == 1, "truncate in /dev_hdd0 cuts the file (0x%08X)", r);
            /* open with write access, O_CREAT or O_TRUNC */
            r = open_("database/gt6/f", RDWR | CREAT);
            CHECK(r == 0x80010006u && count("bdvd") == bdvd_n, "create on a relative path is ENOENT; nothing made (0x%08X)", r);
            r = open_("/dev_bdvd/new", WRONLY | CREAT);
            CHECK(r == 0x80010009u && !exists("bdvd/new"), "create on /dev_bdvd is EPERM (0x%08X)", r);
            r = open_("/dev_hdd0/../dev_bdvd/new", WRONLY | CREAT | TRUNC);
            CHECK(r == 0x80010009u && !exists("bdvd/new"), "create '..' into /dev_bdvd is EPERM (0x%08X)", r);
            r = open_("/dev_bdvd/x", RDWR);
            CHECK(r == 0x80010009u && size_of("bdvd/x") == 4, "write access to a /dev_bdvd file is EPERM (0x%08X)", r);
            r = open_("/dev_bdvd/x", RDONLY | TRUNC);
            CHECK(r == 0x80010009u && size_of("bdvd/x") == 4, "O_TRUNC on a /dev_bdvd file is EPERM; file kept (0x%08X)", r);
            r = open_("/dev_bdvd/x", RDONLY | CREAT);
            CHECK(r == 0 && size_of("bdvd/x") == 4, "O_CREAT on an existing /dev_bdvd file opens it read-only (0x%08X)", r);
            r = open_("/dev_bdvd/none", RDONLY | CREAT);
            CHECK(r == 0x80010009u && !exists("bdvd/none"), "O_CREAT of a missing /dev_bdvd file is EPERM (0x%08X)", r);
            r = open_("/host_root/new", WRONLY | CREAT);
            CHECK(r == 0x8001003Au && count("bdvd") == bdvd_n, "create on /host_root is ENOTMOUNTED (0x%08X)", r);
            r = open_("/new", WRONLY | CREAT);
            CHECK(r == 0x8001003Au && count("bdvd") == bdvd_n, "create on no device is ENOTMOUNTED (0x%08X)", r);
            r = open_("/", WRONLY | CREAT);
            CHECK(r == 0x80010012u, "create of '/' is EISDIR (0x%08X)", r);
            r = open_("/dev_hdd0/link/new", WRONLY | CREAT);
            CHECK(r == 0x80010009u && count("outside") == outside_n, "create through a symlink out of /dev_hdd0 is EPERM (0x%08X)", r);
            r = open_("/dev_hdd0/nodir/new", WRONLY | CREAT);
            CHECK(r == 0x80010006u && !exists("hdd0/nodir"), "create in a missing folder is ENOENT (0x%08X)", r);
            r = open_("/dev_hdd0/game/T/USRDIR/keep", WRONLY | CREAT | TRUNC);
            CHECK(r == 0 && exists("hdd0/game/T/USRDIR/keep") && size_of("bdvd/PS3_GAME/USRDIR/keep") == 4,
                  "create of a /dev_hdd0 USRDIR file makes it there; the disc file it would fall back to is kept (0x%08X)", r);
            r = open_("/dev_hdd0/./p/../new", RDWR | CREAT);
            CHECK(r == 0 && exists("hdd0/new"), "create on a canonical path inside /dev_hdd0 (0x%08X)", r);
            r = open_("/dev_hdd0/new", RDWR | CREAT | EXCL);
            CHECK(r == 0x80010014u, "O_CREAT|O_EXCL of an existing file is EEXIST (0x%08X)", r);
            r = open_("/dev_hdd0/new/", RDWR);
            CHECK(r == 0x8001002Eu, "write open of a file with a trailing '/' is ENOTDIR (0x%08X)", r);
            r = call2(rn, "/dev_hdd0/new/", "/dev_hdd0/new2");
            CHECK(r == 0x8001002Eu && exists("hdd0/new"), "rename of a file with a trailing '/' is ENOTDIR (0x%08X)", r);
            r = open_("/dev_hdd0/p", RDWR);
            CHECK(r == 0x80010012u, "write access to a folder is EISDIR (0x%08X)", r);
            r = open_("/dev_hdd1/c", RDWR | TRUNC);
            CHECK(r == 0 && size_of("hdd1/c") == 0, "O_TRUNC in /dev_hdd1 cuts the file (0x%08X)", r);
            CHECK(count("bdvd") == bdvd_n && size_of("bdvd/x") == 4 && count("outside") == outside_n,
                  "the disc folder and the folder outside are unchanged");
        }
        snprintf(p, sizeof p, "rm -rf '%s'", base);
        (void)!system(p);
    }
    printf("%s (%d failed)\n", fails ? "FAIL" : "PASS", fails);
    return fails ? 1 : 0;
}
