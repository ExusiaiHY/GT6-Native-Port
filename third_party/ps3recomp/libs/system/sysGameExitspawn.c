/*
 * ps3recomp - process exit-spawn (see sysGameExitspawn.h)
 *
 * Behaviour follows RPCS3 (sys_game_.cpp, sceNp.cpp, lv2/sys_process.cpp):
 * - the new argv is the target path followed by the caller's argv entries,
 *   then its envp; when they would take more than 4 KB both are dropped;
 *   the data block is kept up to 4 KB;
 * - before the spawn the guest's atexitspawn function runs when the flags'
 *   top two bits are 0, its at_Exitspawn function when they are 1;
 *   sys_game_process_exitspawn sets them to 2 (neither runs),
 *   sys_game_process_exitspawn2 keeps 0 or 1 and turns 2 or 3 into 0;
 * - sceNpDrmProcessExitSpawn(2) answer SCE_NP_DRM_ERROR_INVALID_PARAM for a
 *   NULL path and the file system's error for a target that is not there;
 * - _sys_process_exit2 with no argv is a plain process exit.
 * The klicensee is not checked: the runtime runs executables that are already
 * decrypted.
 */

#include "sysGameExitspawn.h"
#include "sysPrxForUser.h"            /* sys_process_exit */
#include "../filesystem/cellFs.h"     /* cellfs_translate_path */
#include "../../runtime/ppu/ppu_memory.h"   /* vm_read32/64, vm_base */
#include "ps3emu/guest_call.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#define EXITSPAWN_ARGS_MAX   0x1000u   /* argv + envp, as lv2's buffer */
#define EXITSPAWN_DATA_MAX   0x1000u
#define NP_DRM_INVALID_PARAM 0x80029502u

static ps3_exitspawn_host_fn s_host;
static u32 s_atexitspawn, s_at_exitspawn;

void ps3_exitspawn_set_host(ps3_exitspawn_host_fn fn) { s_host = fn; }
void ps3_exitspawn_register_atexitspawn(u32 opd) { if (!s_atexitspawn) s_atexitspawn = opd; }
void ps3_exitspawn_register_at_exitspawn(u32 opd) { if (!s_at_exitspawn) s_at_exitspawn = opd; }

static const char* gstr(u32 ea) { return ea ? (const char*)(vm_base + ea) : NULL; }

/* Count a guest NULL-terminated array of u32 string pointers and the bytes its
 * strings take (each with its NUL, rounded to 16 as lv2 lays them out). */
static u32 count_strings(u32 arr, u32* bytes)
{
    u32 n = 0;
    if (!arr) return 0;
    for (u32 p; (p = vm_read32(arr + 4 * n)) != 0; n++)
        *bytes += ((u32)strlen(gstr(p)) + 0x10) & ~0xFu;
    return n;
}

/* Builds the host argv/envp, runs the registered guest function the flags
 * select, and hands the spawn to the host handler. Returns only when there is
 * no handler or it could not start the target; the process then exits. */
static void exitspawn(const char* path, u32 argv, u32 envp, u32 data, u32 data_size, s32 prio, u64 flags)
{
    if (!path) {   /* nothing to start: the call fails (EFAULT) and returns, the process goes on */
        fprintf(stderr, "[exitspawn] NULL path: EFAULT, nothing spawned\n");
        return;
    }
    u32 bytes = (((u32)strlen(path) + 0x10) & ~0xFu);
    u32 argc = count_strings(argv, &bytes), envc = count_strings(envp, &bytes);
    if ((argc + envc + 1) * 8 + bytes > EXITSPAWN_ARGS_MAX) { argc = envc = 0; }

    const char** hargv = (const char**)calloc(argc + 2, sizeof(char*));
    const char** henvp = (const char**)calloc(envc + 1, sizeof(char*));
    if (!hargv || !henvp) { fprintf(stderr, "[exitspawn] out of memory\n"); sys_process_exit(0); return; }
    hargv[0] = path;
    for (u32 i = 0; i < argc; i++) hargv[i + 1] = gstr(vm_read32(argv + 4 * i));
    for (u32 i = 0; i < envc; i++) henvp[i] = gstr(vm_read32(envp + 4 * i));
    const u32 dsize = data && data_size ? (data_size < EXITSPAWN_DATA_MAX ? data_size : EXITSPAWN_DATA_MAX) : 0;

    printf("[exitspawn] %s (argc %u, envc %u, data %u bytes, prio %d, flags 0x%llX)\n",
           path, argc + 1, envc, dsize, prio, (unsigned long long)flags);
    fflush(stdout);

    const u32 fn = (flags >> 62) == 0 ? s_atexitspawn : (flags >> 62) == 1 ? s_at_exitspawn : 0;
    if (fn) ps3_invoke_guest(fn, 0, 0, 0, 0, 0, 0, 0, 0);

    if (s_host)
        s_host(path, hargv, henvp, dsize ? vm_base + data : NULL, dsize, prio, flags);
    fprintf(stderr, "[exitspawn] no host handler started %s; the process exits\n", path);
    free(hargv); free(henvp);
    sys_process_exit(0);
}

void sys_game_process_exitspawn(const char* path, const char* const* argv, const char* const* envp,
                                u32 data, u32 data_size, s32 prio, u64 flags)
{
    exitspawn(gstr((u32)(uintptr_t)path), (u32)(uintptr_t)argv, (u32)(uintptr_t)envp,
              data, data_size, prio, (flags & 0xF0u) | (1ull << 63));
}

void sys_game_process_exitspawn2(const char* path, const char* const* argv, const char* const* envp,
                                 u32 data, u32 data_size, s32 prio, u64 flags)
{
    const u64 f = (flags >> 62) >= 2 ? (flags & 0xF0u) : (flags & 0xC0000000000000F0ull);
    exitspawn(gstr((u32)(uintptr_t)path), (u32)(uintptr_t)argv, (u32)(uintptr_t)envp,
              data, data_size, prio, f);
}

/* The target must be there: a NULL path is INVALID_PARAM, a missing file the file system's ENOENT. */
static s32 np_drm_target_check(const char* path)
{
    if (!path) return (s32)NP_DRM_INVALID_PARAM;
    char host[1024];
    struct stat st;
    if (cellfs_translate_path(gstr((u32)(uintptr_t)path), host, sizeof host) != 0 || stat(host, &st) != 0)
        return (s32)CELL_ENOENT;
    return CELL_OK;
}

s32 sceNpDrmProcessExitSpawn(const u8* klicensee, const char* path, const char* const* argv,
                             const char* const* envp, u32 data, u32 data_size, s32 prio, u64 flags)
{
    (void)klicensee;
    s32 rc = np_drm_target_check(path);
    if (rc) return rc;
    sys_game_process_exitspawn(path, argv, envp, data, data_size, prio, flags);
    return CELL_OK;
}

s32 sceNpDrmProcessExitSpawn2(const u8* klicensee, const char* path, const char* const* argv,
                              const char* const* envp, u32 data, u32 data_size, s32 prio, u64 flags)
{
    (void)klicensee;
    s32 rc = np_drm_target_check(path);
    if (rc) return rc;
    sys_game_process_exitspawn2(path, argv, envp, data, data_size, prio, flags);
    return CELL_OK;
}

/* sys_exit2_param: u64 0x85, u64 this_size (0x30), u64 next_size, s64 prio,
 * u64 flags, u64 args (a guest array of u64 string pointers: argv, 0, envp, 0).
 * The data block, when there is one, is the last 4 KB of the argument area. */
void ps3_sys_process_exit2(s32 status, u32 arg, u32 arg_size)
{
    if (!arg) { sys_process_exit(status); return; }
    const u32 args = (u32)vm_read64(arg + 0x28);
    const s32 prio = (s32)vm_read64(arg + 0x18);
    const u64 flags = vm_read64(arg + 0x20);
    u32 n = 0;
    while (args && vm_read64(args + 8 * n)) n++;
    if (!n) { sys_process_exit(status); return; }
    u32 e = 0;
    while (vm_read64(args + 8 * (n + 1 + e))) e++;
    const char** hargv = (const char**)calloc(n + 1, sizeof(char*));
    const char** henvp = (const char**)calloc(e + 1, sizeof(char*));
    if (!hargv || !henvp) { sys_process_exit(status); return; }
    for (u32 i = 0; i < n; i++) hargv[i] = gstr((u32)vm_read64(args + 8 * i));
    for (u32 i = 0; i < e; i++) henvp[i] = gstr((u32)vm_read64(args + 8 * (n + 1 + i)));
    const u8* data = arg_size > 0x1030 ? vm_base + arg + arg_size - EXITSPAWN_DATA_MAX : NULL;
    printf("[exitspawn] _sys_process_exit2 -> %s (argc %u, envc %u)\n", hargv[0], n, e);
    fflush(stdout);
    if (s_host) s_host(hargv[0], hargv, henvp, data, data ? EXITSPAWN_DATA_MAX : 0, prio, flags);
    fprintf(stderr, "[exitspawn] no host handler started %s; the process exits\n", hargv[0]);
    sys_process_exit(status);
}
