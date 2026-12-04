/*
 * test_exitspawn - sys_game_process_exitspawn(2), sceNpDrmProcessExitSpawn2 and
 * _sys_process_exit2 (libs/system/sysGameExitspawn.c), with a host handler that
 * records the spawn instead of starting anything. Run by tools/test_exitspawn.py.
 */
#include "../sysGameExitspawn.c"
#include <setjmp.h>
#include <sys/stat.h>
#include <unistd.h>

uint8_t* vm_base;
int g_resv_store_active = 0;
uint32_t g_ww_lo = 0, g_ww_hi = 0;
void ppu_resv_break_store(uint64_t ea) { (void)ea; }
int  spu_coh_is_reserved(uint32_t addr) { (void)addr; return 0; }
void spu_lockline_lock(void) {}
void spu_lockline_unlock(void) {}
void spu_coh_notify_write(uint32_t addr) { (void)addr; }
void ps3_ww_report_inline(uint32_t addr, uint64_t val, int width) { (void)addr; (void)val; (void)width; }

/* The guest caller runs atexitspawn functions; record which. */
static uint32_t g_called[4]; static int n_called;
static void caller(uint32_t opd, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3,
                   uint64_t a4, uint64_t a5, uint64_t a6, uint64_t a7)
{ (void)a0;(void)a1;(void)a2;(void)a3;(void)a4;(void)a5;(void)a6;(void)a7; g_called[n_called++ & 3] = opd; }
ps3_guest_caller_fn g_ps3_guest_caller = caller;

/* sys_process_exit does not return: jump back to the test. */
static jmp_buf g_exit; static int g_exit_code = -1;
void sys_process_exit(s32 code) { g_exit_code = code; longjmp(g_exit, 1); }

/* /dev_hdd0/x maps to a scratch folder; anything else is not there. */
static char g_root[256];
int cellfs_translate_path(const char* p, char* out, size_t n)
{
    if (!p || strncmp(p, "/dev_hdd0/", 10)) return -1;
    snprintf(out, n, "%s/%s", g_root, p + 10);
    return 0;
}

static int fails;
#define CHECK(c, ...) do { const int ok_ = (c); printf(ok_ ? "[PASS] " : "[FAIL] "); printf(__VA_ARGS__); \
                           printf("\n"); if (!ok_) fails++; } while (0)

static char g_path[256], g_argv[8][64], g_envp[8][64]; static int g_argc, g_envc, g_host; static u32 g_dsize;
static void host(const char* path, const char* const* argv, const char* const* envp, const u8* data,
                 u32 data_size, s32 prio, u64 flags)
{
    (void)data; (void)prio; (void)flags;
    g_host++; snprintf(g_path, sizeof g_path, "%s", path);
    for (g_argc = 0; argv[g_argc] && g_argc < 8; g_argc++) snprintf(g_argv[g_argc], 64, "%s", argv[g_argc]);
    for (g_envc = 0; envp[g_envc] && g_envc < 8; g_envc++) snprintf(g_envp[g_envc], 64, "%s", envp[g_envc]);
    g_dsize = data_size;
}

static void put_str(u32 ea, const char* s) { strcpy((char*)vm_base + ea, s); }
static void reset(void) { g_host = 0; g_argc = g_envc = 0; g_exit_code = -1; n_called = 0; g_dsize = 0; }

#define SPAWN(call) do { reset(); if (!setjmp(g_exit)) { call; } } while (0)

int main(void)
{
    vm_base = calloc(1, 0x20000);
    ps3_exitspawn_set_host(host);
    const char* tmp = getenv("TMPDIR");
    snprintf(g_root, sizeof g_root, "%s/ps3recomp-exitspawn-XXXXXX", tmp && *tmp ? tmp : "/tmp");
    if (!mkdtemp(g_root)) { perror("mkdtemp"); return 1; }
    char f[300]; snprintf(f, sizeof f, "%s/EMAIN.SELF", g_root); fclose(fopen(f, "w"));
    put_str(0x1000, "/dev_hdd0/EMAIN.SELF");
    put_str(0x1100, "-x"); put_str(0x1140, "two"); put_str(0x1180, "HOME=/");
    vm_write32(0x1200, 0x1100); vm_write32(0x1204, 0x1140); vm_write32(0x1208, 0);   /* argv */
    vm_write32(0x1210, 0x1180); vm_write32(0x1214, 0);                               /* envp */

    SPAWN(sys_game_process_exitspawn2((const char*)0x1000, (const char* const*)0x1200, (const char* const*)0x1210,
                                      0, 0, 1001, 0));
    CHECK(g_host == 1 && !strcmp(g_path, "/dev_hdd0/EMAIN.SELF"), "exitspawn2 hands the target to the host (%s)", g_path);
    CHECK(g_argc == 3 && !strcmp(g_argv[0], "/dev_hdd0/EMAIN.SELF") && !strcmp(g_argv[1], "-x") && !strcmp(g_argv[2], "two"),
          "argv is the path, then the caller's (%d)", g_argc);
    CHECK(g_envc == 1 && !strcmp(g_envp[0], "HOME=/"), "envp is passed (%d)", g_envc);
    CHECK(g_exit_code == 0, "a host that returns leaves a process exit (%d)", g_exit_code);
    CHECK(n_called == 0, "no atexitspawn function is registered yet");

    /* atexitspawn runs for flags>>62 == 0, at_Exitspawn for 1; exitspawn2 turns 2 or 3 into 0, the
     * first-version call sets 2 (neither runs); the first registration of each is kept */
    ps3_exitspawn_register_atexitspawn(0x3000); ps3_exitspawn_register_atexitspawn(0x3010);
    ps3_exitspawn_register_at_exitspawn(0x3100);
    SPAWN(sys_game_process_exitspawn2((const char*)0x1000, 0, 0, 0, 0, 1001, 0));
    CHECK(n_called == 1 && g_called[0] == 0x3000 && g_argc == 1, "flags 0: atexitspawn runs (0x%X), argv just the path", g_called[0]);
    SPAWN(sys_game_process_exitspawn2((const char*)0x1000, 0, 0, 0, 0, 1001, 1ull << 62));
    CHECK(n_called == 1 && g_called[0] == 0x3100, "flags 1<<62: at_Exitspawn runs (0x%X)", g_called[0]);
    SPAWN(sys_game_process_exitspawn2((const char*)0x1000, 0, 0, 0, 0, 1001, 2ull << 62));
    CHECK(n_called == 1 && g_called[0] == 0x3000 && g_host == 1, "exitspawn2 flags 2<<62 become 0: atexitspawn runs");
    SPAWN(sys_game_process_exitspawn((const char*)0x1000, 0, 0, 0, 0, 1001, 0));
    CHECK(n_called == 0 && g_host == 1, "the first-version call runs neither");

    /* the data block goes along, up to 4 KB */
    SPAWN(sys_game_process_exitspawn2((const char*)0x1000, 0, 0, 0x4000, 0x2000, 1001, 2ull << 62));
    CHECK(g_dsize == 0x1000, "a data block is capped at 4 KB (%u)", g_dsize);

    /* NP DRM: a NULL path is INVALID_PARAM, a missing target ENOENT, neither spawns */
    reset();
    CHECK((u32)sceNpDrmProcessExitSpawn2(NULL, NULL, 0, 0, 0, 0, 1001, 0) == 0x80029502u && !g_host,
          "sceNpDrmProcessExitSpawn2(NULL path) is INVALID_PARAM");
    put_str(0x1300, "/dev_hdd0/NONE.SELF");
    CHECK((u32)sceNpDrmProcessExitSpawn2(NULL, (const char*)0x1300, 0, 0, 0, 0, 1001, 0) == CELL_ENOENT && !g_host,
          "a target that is not there is ENOENT");
    SPAWN(sceNpDrmProcessExitSpawn2(NULL, (const char*)0x1000, 0, 0, 0, 0, 1001, 2ull << 62));
    CHECK(g_host == 1, "sceNpDrmProcessExitSpawn2 of a present target spawns it");

    /* _sys_process_exit2: sys_exit2_param at 0x5000, args array (u64 pointers) at 0x5030 */
    vm_write64(0x5000, 0x85); vm_write64(0x5008, 0x30); vm_write64(0x5018, 1001); vm_write64(0x5020, 0);
    vm_write64(0x5028, 0x5030);
    vm_write64(0x5030, 0x1000); vm_write64(0x5038, 0x1100); vm_write64(0x5040, 0);
    vm_write64(0x5048, 0x1180); vm_write64(0x5050, 0);
    SPAWN(ps3_sys_process_exit2(7, 0x5000, 0x60));
    CHECK(g_host == 1 && g_argc == 2 && !strcmp(g_argv[1], "-x") && g_envc == 1 && g_exit_code == 7,
          "_sys_process_exit2 spawns argv[0] with its argv and envp, then exits with its status (%d)", g_exit_code);
    vm_write64(0x5030, 0);
    SPAWN(ps3_sys_process_exit2(3, 0x5000, 0x60));
    CHECK(g_host == 0 && g_exit_code == 3, "_sys_process_exit2 with no argv is a plain exit");

    /* a NULL path spawns nothing and does not exit (EFAULT), rather than crashing */
    SPAWN(sys_game_process_exitspawn2(NULL, NULL, NULL, 0, 0, 1001, 0));
    CHECK(g_host == 0 && g_exit_code == -1, "exit-spawn with a NULL path returns without spawning or exiting");
    SPAWN(sys_game_process_exitspawn(NULL, NULL, NULL, 0, 0, 1001, 0));
    CHECK(g_host == 0 && g_exit_code == -1, "exit-spawn (v1) with a NULL path returns without spawning or exiting");

    remove(f); rmdir(g_root);
    if (fails) { printf("%d check(s) failed\n", fails); return 1; }
    puts("test_exitspawn: OK");
    return 0;
}
