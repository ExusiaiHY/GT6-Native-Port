/* NV0039 (memory to memory) on subchannel 1, and which subchannels reach the 3D engine.
 *
 * libgcm binds NV0039 to subchannel 1 in its start-up command buffer, which the HLE init
 * does not write, so a title that keeps the default bindings sends its
 * cellGcmSetTransferData copies on subchannel 1 with no SET_OBJECT (Gran Turismo 6 does: about
 * 350 small local-to-local copies in its first 330 s). The walker handed subchannel 1 to the 3D
 * engine: the copies never ran, and their parameters landed in NV4097's alpha and blend
 * registers. It also fed every 2D subchannel's methods to the engine's register file.
 *
 * Checks: an unbound subchannel 1 copy moves the bytes (main to local, pitches, gaps kept);
 * an overlapping copy reads before it writes; strides other than 1 gather and scatter;
 * subchannel 1 and 6 methods do not reach the 3D engine while subchannel 0's do; a
 * SET_OBJECT of NV4097 on subchannel 1 makes it 3D (no copy, its methods reach the engine).
 *
 * cc -std=gnu17 -I include -I libs/video libs/video/tests/test_gcm_nv0039.c
 *   -ffunction-sections -fdata-sections -Wl,-dead_strip -o /tmp/test_gcm_nv0039
 *   (gcc: -Wl,--gc-sections -pthread -lm)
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
PPU_THREAD_LOCAL ppu_context* g_active_ctx;
u32 g_rsx_last_reference;
void (*g_spu_put_hook)(uint32_t ea, uint32_t size);
void ppu_dump_bctrl_ring(uint32_t n, const char* why) { (void)n; (void)why; }
void ppu_dump_guest_stack(ppu_context* c, const char* why) { (void)c; (void)why; }
void rsx_state_init(rsx_state* state) { (void)state; }
int  rsx_process_method(rsx_state* state, u32 method, u32 data) { (void)state; (void)method; (void)data; return 0; }
int  rsx_process_vp_run(rsx_state* state, u32 method, const u8* src, u32 count)
{ (void)state; (void)method; (void)src; (void)count; return 0; }
int  rsx_draw_engine_enabled(void) { return 1; }
rsx_backend* rsx_get_backend(void) { return NULL; }
/* What the 3D engine's register file is handed, with the subchannel bits. */
static u32 eng_seen[256], eng_n;
void rsx_draw_engine_method(u32 method, u32 arg) { (void)arg; if (eng_n < 256) eng_seen[eng_n++] = method; }
void rsx_draw_engine_note_flip(u32 buffer_id) { (void)buffer_id; }
static int s_reads, s_wrotes;
void rsx_draw_engine_guest_read(u32 l, u32 o, u32 p, u32 w, u32 h) { (void)l; (void)o; (void)p; (void)w; (void)h; s_reads++; }
void rsx_draw_engine_guest_wrote(u32 l, u32 o, u32 p, u32 w, u32 h) { (void)l; (void)o; (void)p; (void)w; (void)h; s_wrotes++; }
int  rsx_live_draw_enabled(void) { return 0; }
void rsx_live_draw_method(u32 method, u32 arg) { (void)method; (void)arg; }
int  rsx_live_draw_blit(u32 a, u32 b, u32 c, u32 d, u32 e, u32 f, u32 w, u32 h)
{ (void)a; (void)b; (void)c; (void)d; (void)e; (void)f; (void)w; (void)h; return 0; }
void rsx_live_draw_note_resolve(u32 a, u32 b, u32 c, u32 d) { (void)a; (void)b; (void)c; (void)d; }
int  rsx_live_draw_resolve_blit(u32 a, u32 b, u32 c, u32 d, u32 e, u32 f, u32 g, u32 h,
                                u32 i, u32 j, u32 k, u32 l)
{ (void)a; (void)b; (void)c; (void)d; (void)e; (void)f; (void)g; (void)h; (void)i; (void)j; (void)k; (void)l; return 0; }
void rsx_raise_user_cmd(uint32_t arg) { (void)arg; }

#define IO_ADDR    0x00100000u      /* IO offset 0 is here: the command buffer, then main-memory data */
#define IO_SIZE    0x00100000u
#define CMD_SIZE   0x00010000u
#define MAIN_SRC   0x00020000u      /* IO offset of the main-memory source */
#define LOCAL_BASE 0x00300000u      /* "RSX local memory" in the test's guest VM */

static uint32_t g_heap = 0x00600000u;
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

/* The command stream under construction: single-word methods, (subchannel << 13) | method. */
static u32 s_io, s_ctrl;
static void emit(u32 sm, u32 v)
{
    gw32(IO_ADDR + s_io, (1u << 18) | sm);
    gw32(IO_ADDR + s_io + 4, v);
    s_io += 8;
}
static void run(void)
{
    eng_n = 0;
    s_fifo_getoff = 0;
    vm_write32(s_ctrl + 4, 0);
    vm_write32(s_ctrl + 0, s_io);
    cellGcm_rsx_process_fifo();
    s_io = 0;
}
/* One cellGcmSetTransferData-style copy on subchannel 1. */
static void copy(u32 dma_in, u32 off_in, s32 pitch_in, u32 dma_out, u32 off_out, s32 pitch_out,
                 u32 len, u32 lines, u32 fmt)
{
    emit(0x2184, dma_in);
    emit(0x2188, dma_out);
    emit(0x230C, off_in);
    emit(0x2310, off_out);
    emit(0x2314, (u32)pitch_in);
    emit(0x2318, (u32)pitch_out);
    emit(0x231C, len);
    emit(0x2320, lines);
    emit(0x2324, fmt);
    emit(0x2328, 0);
}
static int engine_saw(u32 sm)
{
    for (u32 i = 0; i < eng_n; i++) if (eng_seen[i] == sm) return 1;
    return 0;
}

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    unsetenv("GCM_SUBCH1_3D"); unsetenv("GCM_SUBCH1_2D"); unsetenv("PS3RECOMP_ENG_2D_FEED");
    const uint32_t vm_size = ppu_hle_inject_base + 0x10000u;
    vm_base = (uint8_t*)calloc(1, vm_size);
    if (!vm_base) { puts("FAIL: guest VM alloc"); return 1; }
    ppu_vm_size = vm_size;
    u32 ctx_out = host_alloc(4, 4);
    (void)cellGcmSetupContext(ctx_out, CMD_SIZE, IO_SIZE, IO_ADDR, host_alloc, host_w32);
    s_ctrl = (uint32_t)(uintptr_t)cellGcmGetControlRegister();
    s_config.localAddress = LOCAL_BASE;

    /* 1. Main to local: 3 lines of 10 bytes, source pitch 16, destination pitch 32. */
    for (u32 i = 0; i < 64; i++) vm_base[IO_ADDR + MAIN_SRC + i] = (u8)(0x40 + i);
    memset(vm_base + LOCAL_BASE + 0x1000, 0xEE, 128);
    s_reads = s_wrotes = 0;
    copy(0xFEED0001u, MAIN_SRC, 16, 0xFEED0000u, 0x1000, 32, 10, 3, 0x0101);
    run();
    int ok = 1;
    for (u32 l = 0; l < 3; l++)
        for (u32 c = 0; c < 32; c++) {
            const u8 got = vm_base[LOCAL_BASE + 0x1000 + l * 32 + c];
            const u8 want = c < 10 ? (u8)(0x40 + l * 16 + c) : 0xEE;
            if (got != want) ok = 0;
        }
    check(ok, "an unbound subchannel 1 copy (NV0039) moves 3 lines of 10 bytes, main to local, and keeps the gaps");
    check(gcm_nv0039_copies() == 1, "one copy counted");
    check(s_wrotes == 1, "the destination is offered to the engine's surfaces");
    check(!engine_saw(0x2310) && !engine_saw(0x0310), "NV0039's OFFSET_OUT does not reach the 3D engine (its BLEND_ENABLE)");

    /* 2. Overlap: one line of 16 bytes moved 4 bytes up inside local memory. */
    for (u32 i = 0; i < 32; i++) vm_base[LOCAL_BASE + 0x2000 + i] = (u8)i;
    copy(0xFEED0000u, 0x2000, 16, 0xFEED0000u, 0x2004, 16, 16, 1, 0x0101);
    run();
    ok = 1;
    for (u32 i = 0; i < 16; i++) if (vm_base[LOCAL_BASE + 0x2004 + i] != (u8)i) ok = 0;
    check(ok, "an overlapping copy reads before it writes");

    /* 3. Strides: every second byte in, every fourth out. */
    for (u32 i = 0; i < 16; i++) vm_base[LOCAL_BASE + 0x3000 + i] = (u8)(0x80 + i);
    memset(vm_base + LOCAL_BASE + 0x3100, 0, 32);
    copy(0xFEED0000u, 0x3000, 16, 0xFEED0000u, 0x3100, 32, 4, 1, 0x0402);
    run();
    ok = vm_base[LOCAL_BASE + 0x3100] == 0x80 && vm_base[LOCAL_BASE + 0x3104] == 0x82 &&
         vm_base[LOCAL_BASE + 0x3108] == 0x84 && vm_base[LOCAL_BASE + 0x310C] == 0x86 &&
         vm_base[LOCAL_BASE + 0x3101] == 0;
    check(ok, "in stride 2, out stride 4: the columns are gathered and scattered");

    /* 4. Only subchannel 0 feeds the engine: an NV3089 parameter on 6 does not. */
    emit(0x0310, 0);            /* NV4097 BLEND_ENABLE on subchannel 0 */
    emit(0xC304, 3);            /* NV3089 SET_OPERATION on subchannel 6 */
    run();
    check(engine_saw(0x0310), "subchannel 0's methods reach the 3D engine");
    check(!engine_saw(0xC304), "subchannel 6's NV3089 methods do not reach the 3D engine (its ALPHA_TEST_ENABLE)");

    /* 5. SET_OBJECT NV4097 on subchannel 1: it is a 3D subchannel from then on. */
    const u64 before = gcm_nv0039_copies();
    emit(0x2000, GCM_HANDLE_NV4097);
    copy(0xFEED0001u, MAIN_SRC, 16, 0xFEED0000u, 0x1000, 32, 10, 3, 0x0101);
    run();
    check(gcm_nv0039_copies() == before, "after SET_OBJECT NV4097 on subchannel 1 no copy runs there");
    check(engine_saw(0x2310), "and its methods reach the 3D engine");
    emit(0x2000, GCM_HANDLE_NV0039);
    copy(0xFEED0001u, MAIN_SRC, 16, 0xFEED0000u, 0x1000, 32, 10, 3, 0x0101);
    run();
    check(gcm_nv0039_copies() == before + 1, "SET_OBJECT NV0039 on subchannel 1 makes it a copy engine again");

    /* 6. 0068: the running total reaches stderr on the first copy and then every
     * GCM_NV0039_TOTAL_FLIPS flips when it changed (a line every 4,096 copies never came). */
    check(s_nv0039_logged_copies == 1, "the first copy logs the total");
    s_nv0039_flips = 0;
    for (u32 i = 0; i + 1 < GCM_NV0039_TOTAL_FLIPS; i++) gcm_set_current_display_buffer(0);
    check(s_nv0039_logged_copies == 1, "no total line before GCM_NV0039_TOTAL_FLIPS flips");
    gcm_set_current_display_buffer(0);
    check(s_nv0039_logged_copies == gcm_nv0039_copies(), "a changed total is logged at the flip that completes the interval");
    const u64 logged = s_nv0039_logged_copies;
    for (u32 i = 0; i < GCM_NV0039_TOTAL_FLIPS; i++) gcm_set_current_display_buffer(0);
    check(s_nv0039_logged_copies == logged && s_nv0039_flips == 0, "an unchanged total is not logged again");

    printf("[gcm_nv0039] %s (%d failed)\n", fails ? "FAIL" : "PASS", fails);
    free(vm_base);
    return fails ? 1 : 0;
}
