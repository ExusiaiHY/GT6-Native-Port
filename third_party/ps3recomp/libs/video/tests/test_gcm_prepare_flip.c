/* cellGcmSetPrepareFlip's return value and the immediate flip that shows it:
 * the SDK returns the prepared buffer's id (0 or more) or an error, and a
 * title may keep it. GT6 stores it as the
 * id its vblank handler later passes to cellGcmSetFlipImmediate; returning
 * CELL_OK (0) made every flip show buffer 0. The prepare's command goes into
 * a context the title owns with only 2 words of room needed (the title's own
 * callback makes room when there is less), and exactly one present follows a
 * prepare + immediate flip pair, whichever reaches its point first. Built and
 * run by
 * tools/test_gcm_prepare_flip.py, which compiles cellGcmSys.c in. */
#include "../cellGcmSys.c"
void ps3_ms(const char* key) { (void)key; }   /* the milestone log is not under test */
#include <assert.h>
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
void ppu_dump_bctrl_ring(uint32_t n, const char* why) { (void)n; (void)why; }
void ppu_dump_guest_stack(ppu_context* c, const char* why) { (void)c; (void)why; }
static uint32_t noted = 0xFFu;
int  rsx_draw_engine_enabled(void) { return 1; }
void rsx_draw_engine_note_flip(uint32_t buffer_id) { noted = buffer_id; }

/* Guest memory: a context at 0x100000, its command buffer in the 1 MB page at
 * 0x200000, mapped at IO 0. */
#define CTX   0x00100000u
#define BUF   0x00200000u
#define CB    0x00300000u   /* the title's callback OPD */
static unsigned cb_calls; static uint64_t cb_ctx, cb_count;
static void guest_caller(uint32_t opd, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3,
                         uint64_t a4, uint64_t a5, uint64_t a6, uint64_t a7)
{
    (void)a2; (void)a3; (void)a4; (void)a5; (void)a6; (void)a7;
    if (opd != CB) return;                    /* the flip handler: none here */
    cb_calls++; cb_ctx = a0; cb_count = a1;
    vm_write32(CTX + 8, BUF + 0x2000);        /* the title's next segment */
    vm_write32(CTX + 4, BUF + 0x2000 + 0x800);
}
static void set_ctx(uint32_t begin, uint32_t end, uint32_t cur)
{
    vm_write32(CTX + 0, begin); vm_write32(CTX + 4, end);
    vm_write32(CTX + 8, cur);   vm_write32(CTX + 0xC, CB);
}

int main(void)
{
    vm_base = calloc(1, 0x400000); ppu_vm_size = 0x400000;
    memset(s_io_address_table, 0xFF, sizeof s_io_address_table);
    memset(s_ea_address_table, 0xFF, sizeof s_ea_address_table);
    s_io_address_table[BUF >> 20] = 0; s_ea_address_table[0] = BUF >> 20;
    g_ps3_guest_caller = guest_caller;
    s_display_buffer_set[0] = 1;
    s_display_buffer_set[1] = 1;
    s_display_buffer_set[2] = 1;
    assert(cellGcmSetPrepareFlip(NULL, 2) == 2);
    assert(cellGcmSetPrepareFlip(NULL, 1) == 1);
    assert(cellGcmSetPrepareFlip(NULL, 3) == (s32)CELL_GCM_ERROR_INVALID_VALUE);   /* not set */
    assert(cellGcmSetPrepareFlip(NULL, 9) == (s32)CELL_GCM_ERROR_INVALID_VALUE);

    /* No mapped command buffer: nothing is presented at the prepare; the
     * immediate flip presents the buffer, once. */
    u32 fc = s_flip_request_count;
    s_flip_pending = 0;
    assert(cellGcmSetPrepareFlip(NULL, 2) == 2 && s_flip_request_count == fc && !s_flip_pending);
    assert(cellGcmSetFlipImmediate(2) == CELL_OK && s_flip_pending == 1 && noted == 2);
    assert(s_flip_request_count == fc + 1);

    /* A title-owned context with 0x100 bytes left (far under the runtime ring's
     * 4 KB reserve) takes the stream: the 2-word command at current. */
    set_ctx(BUF, BUF + 0x1000, BUF + 0xF00);
    s_flip_pending = 0; noted = 0xFF; fc = s_flip_request_count;
    assert(cellGcmSetPrepareFlip((void*)(uintptr_t)CTX, 1) == 1);
    assert(vm_read32(BUF + 0xF00) == 0x0004FEACu && vm_read32(BUF + 0xF04) == 1);
    assert(vm_read32(CTX + 8) == BUF + 0xF08 && cb_calls == 0);
    assert(s_flip_request_count == fc && !s_flip_pending && noted == 0xFF);   /* no present yet */

    /* Immediate flip first, drain second: the present waits for the command,
     * then happens exactly once. */
    s_flip_direct_pending = 0;
    assert(cellGcmSetFlipImmediate(1) == CELL_OK);
    assert(s_flip_request_count == fc && !s_flip_pending && s_flip_direct_pending == 1);
    assert(cellGcmGetFlipStatus() == CELL_GCM_FLIP_STATUS_WAITING);
    assert(gcm_prepared_reached(1) == 1);
    assert(s_flip_request_count == fc + 1 && s_flip_pending == 1 && noted == 1);
    assert(gcm_prepared_reached(1) == 0 && s_flip_request_count == fc + 1);

    /* Drain first, immediate flip second: presented at the immediate flip. */
    s_flip_pending = 0; fc = s_flip_request_count;
    assert(cellGcmSetPrepareFlip((void*)(uintptr_t)CTX, 2) == 2);
    assert(gcm_prepared_reached(2) == 0 && s_flip_request_count == fc);
    assert(cellGcmSetFlipImmediate(2) == CELL_OK);
    assert(s_flip_request_count == fc + 1 && s_flip_pending == 1 && noted == 2);
    /* A second immediate flip of the same buffer, not prepared again, is the
     * old direct flip, not a replay of the prepared one. */

    /* Less than 2 words left: the title's own callback is called with
     * (context, 2), and the command goes where it moved current. */
    set_ctx(BUF, BUF + 0x1000, BUF + 0xFFC);
    assert(cellGcmSetPrepareFlip((void*)(uintptr_t)CTX, 0) == 0);
    assert(cb_calls == 1 && cb_ctx == CTX && cb_count == 2);
    assert(vm_read32(BUF + 0x2000) == 0x0004FEACu && vm_read32(BUF + 0x2004) == 0);
    assert(vm_read32(CTX + 8) == BUF + 0x2008);

    /* The race the atomics settle: both sides at once still give one present. */
    s_flip_pending = 0; fc = s_flip_request_count;
    assert(gcm_prepared_reached(0) == 0);
    assert(cellGcmSetFlipImmediate(0) == CELL_OK && s_flip_request_count == fc + 1);
    assert(!s_pf_prepared && !s_pf_wanted);
    puts("cellGcmSetPrepareFlip returns the buffer id, writes the 2-word command into the"
         " title's context (its callback makes room), and one present follows each"
         " prepare + immediate flip: passed");
    return 0;
}
