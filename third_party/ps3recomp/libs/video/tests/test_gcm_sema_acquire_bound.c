/* GCM_SEMA_ACQUIRE_MS bounds each blocked semaphore ACQUIRE on its own (cellGcmSys.c).
 *
 * With GCM_SEMA_ACQUIRE=1 the walker stops at an ACQUIRE whose label does not yet hold its
 * value, as the RSX does, and GCM_SEMA_ACQUIRE_MS=<ms> ends a wait nothing ends. The bound's
 * clock used to start at the first blocked ACQUIRE of a label and value and to be reset only
 * by a give-up, so a title that ACQUIREs the same label every frame (GT6's label 0xFE) had a
 * later, briefly blocked ACQUIRE given up at once about every <ms>, the wait skipped.
 *
 * Real time (the runner sets a 400 ms bound; the margins are wide for a loaded machine):
 *   1. an ACQUIRE of label == 0 while it reads 1 blocks; at 100 ms it still waits; the label
 *      goes to 0 and the next pass is met and runs to put;
 *   2. 600 ms after the first wait began, a second ACQUIRE of the same label and value blocks
 *      (it must wait its own 400 ms, not be skipped at once), and 150 ms later it still waits;
 *   3. 550 ms into that wait it is given up: counted once, the stream runs to put, and the
 *      give-up line gives the real wait (at least 400 ms), checked by the runner on stderr.
 *
 * cc -std=gnu17 -I include -I libs/video libs/video/tests/test_gcm_sema_acquire_bound.c
 *   -ffunction-sections -fdata-sections -Wl,-dead_strip (gcc: -Wl,--gc-sections -pthread)
 */
#include "../cellGcmSys.c"
void ps3_ms(const char* key) { (void)key; }   /* the milestone log is not under test */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
uint8_t* vm_base;
uint32_t ppu_vm_size;
int g_resv_store_active;
uint32_t g_ww_lo, g_ww_hi;
void ppu_resv_break_store(uint64_t ea) { (void)ea; }
void ps3_ww_report_inline(uint32_t a, uint64_t v, int w) { (void)a; (void)v; (void)w; }
int spu_coh_is_reserved(uint32_t a) { (void)a; return 0; }
void spu_coh_notify_write(uint32_t a) { (void)a; }
void spu_lockline_lock(void) {}
void spu_lockline_unlock(void) {}
ps3_guest_caller_fn g_ps3_guest_caller;
/* The walker's other consumers: no graphics backend, no lifted program. */
PPU_THREAD_LOCAL ppu_context* g_active_ctx;
u32 g_rsx_last_reference;
void (*g_spu_put_hook)(uint32_t ea, uint32_t size);
void ppu_dump_bctrl_ring(uint32_t n, const char* why) { (void)n; (void)why; }
void ppu_dump_guest_stack(ppu_context* c, const char* why) { (void)c; (void)why; }
void rsx_state_init(rsx_state* state) { (void)state; }
int  rsx_process_method(rsx_state* state, u32 method, u32 data) { (void)state; (void)method; (void)data; return 0; }
/* No microcode or constant runs here: the walker hands every word to
 * rsx_process_method instead. */
int  rsx_process_vp_run(rsx_state* state, u32 method, const u8* src, u32 count)
{ (void)state; (void)method; (void)src; (void)count; return 0; }
int  rsx_draw_engine_enabled(void) { return 0; }
rsx_backend* rsx_get_backend(void) { return NULL; }
void rsx_draw_engine_method(u32 method, u32 arg) { (void)method; (void)arg; }
void rsx_draw_engine_note_flip(u32 buffer_id) { (void)buffer_id; }
void rsx_draw_engine_guest_read(u32 l, u32 o, u32 p, u32 w, u32 h) { (void)l; (void)o; (void)p; (void)w; (void)h; }
void rsx_draw_engine_guest_wrote(u32 l, u32 o, u32 p, u32 w, u32 h) { (void)l; (void)o; (void)p; (void)w; (void)h; }
int  rsx_live_draw_enabled(void) { return 0; }
void rsx_live_draw_method(u32 method, u32 arg) { (void)method; (void)arg; }
int  rsx_live_draw_blit(u32 a, u32 b, u32 c, u32 d, u32 e, u32 f, u32 w, u32 h)
{ (void)a; (void)b; (void)c; (void)d; (void)e; (void)f; (void)w; (void)h; return 0; }
void rsx_live_draw_note_resolve(u32 a, u32 b, u32 c, u32 d) { (void)a; (void)b; (void)c; (void)d; }
int  rsx_live_draw_resolve_blit(u32 a, u32 b, u32 c, u32 d, u32 e, u32 f, u32 g, u32 h,
                                u32 i, u32 j, u32 k, u32 l)
{ (void)a; (void)b; (void)c; (void)d; (void)e; (void)f; (void)g; (void)h; (void)i; (void)j; (void)k; (void)l; return 0; }


#include <unistd.h>
static void wait_ms(unsigned ms) { usleep(ms * 1000u); }
void rsx_raise_user_cmd(uint32_t arg) { (void)arg; }

#define SEMA_OFF  0x10u
#define LABEL_EA  (GCM_LABEL_GUEST_BASE + SEMA_OFF)
#define IO_ADDR   0x00100000u
#define IO_SIZE   0x00100000u
#define CMD_SIZE  0x00010000u

static uint32_t g_heap = 0x00400000u;
static u32 host_alloc(u32 size, u32 align)
{
    if (!align) align = 4;
    g_heap = (g_heap + align - 1u) & ~(align - 1u);
    u32 r = g_heap;
    g_heap += size;
    return r;
}
static void gw32(uint32_t ea, uint32_t v)
{
    uint8_t* p = vm_base + ea;
    p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v;
}
static void host_w32(u32 ea, u32 v) { gw32(ea, v); }

static int fails;
static void check(int ok, const char* what)
{
    printf("[%s] %s\n", ok ? "PASS" : "FAIL", what);
    fails += !ok;
}

static u32 put_cmd(u32 io, u32 subch, u32 method, u32 count, const u32* args)
{
    gw32(IO_ADDR + io, (count << 18) | (subch << 13) | method);
    for (u32 i = 0; i < count; i++) gw32(IO_ADDR + io + 4 + i * 4, args[i]);
    return io + 4 + count * 4;
}

/* OFFSET, then ACQUIRE label == 0: one wait at io. */
static u32 put_wait(u32 io)
{
    const u32 off = SEMA_OFF, zero = 0u;
    io = put_cmd(io, 0, 0x64u, 1, &off);
    return put_cmd(io, 0, 0x68u, 1, &zero);
}

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    const uint32_t vm_size = ppu_hle_inject_base + 0x10000u;
    vm_base = (uint8_t*)calloc(1, vm_size);
    if (!vm_base) { puts("FAIL: guest VM alloc"); return 1; }
    ppu_vm_size = vm_size;
    u32 ctx_out = host_alloc(4, 4);
    (void)cellGcmSetupContext(ctx_out, CMD_SIZE, IO_SIZE, IO_ADDR, host_alloc, host_w32);
    const uint32_t ctrl = (uint32_t)(uintptr_t)cellGcmGetControlRegister();
    s_fifo_getoff = 0;
    vm_write32(ctrl + 4, 0);

    /* 1. A wait, met after 100 ms. */
    const u32 put1 = put_wait(0);
    vm_write32(LABEL_EA, 1);
    vm_write32(ctrl + 0, put1);
    cellGcm_rsx_process_fifo();
    check(s_fifo_getoff < put1, "1: an ACQUIRE of a label not yet holding its value waits");
    wait_ms(100);
    cellGcm_rsx_process_fifo();
    check(s_fifo_getoff < put1, "1: at 100 ms of a 400 ms bound it still waits");
    vm_write32(LABEL_EA, 0);
    cellGcm_rsx_process_fifo();
    check(s_fifo_getoff == put1, "1: once the label holds its value the stream runs on");

    /* 2. About 600 ms after the first wait began (100 + 500), the same label and value
     * wait again. The test runs on the wall clock with 100-250 ms of margin, so a
     * heavily loaded machine could still make it flake. */
    wait_ms(500);
    const u32 put2 = put_wait(put1);
    vm_write32(LABEL_EA, 1);
    vm_write32(ctrl + 0, put2);
    cellGcm_rsx_process_fifo();
    check(s_fifo_getoff < put2, "2: a later ACQUIRE of the same label waits its own bound (not skipped at once)");
    check(cellGcm_sema_giveups() == 0, "2: nothing was given up");
    wait_ms(150);
    cellGcm_rsx_process_fifo();
    check(s_fifo_getoff < put2, "2: 150 ms into its own wait it still waits");

    /* 3. About 550 ms into it (150 + 400): given up, once. */
    wait_ms(400);
    cellGcm_rsx_process_fifo();
    check(s_fifo_getoff == put2, "3: at 550 ms the bound ends the wait and the stream runs on");
    check(cellGcm_sema_giveups() == 1, "3: the give-up is counted once");

    printf("[gcm_sema_acquire_bound] %s (%d failed)\n", fails ? "FAIL" : "PASS", fails);
    free(vm_base);
    return fails ? 1 : 0;
}
