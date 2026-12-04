/* The interpreter takes SPU interrupts (CBEA, SPU ISA "SPU interrupt
 * facility"): with interrupts enabled, a pending enabled event sends execution
 * to the branch at LS 0 with srr0 holding the interrupted pc and interrupts
 * off; the handler's iret (E) returns there. Disabled, or masked, nothing is
 * taken. Another word at LS 0 is executed from there, as hardware does.
 * Real interpreter bytes; no title assets. */
#include "../spu_helpers.h"
#include "../spu_interp.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* SPU_WrEventAck (channel 2) clears the acknowledged events; nothing else is used. */
u128 spu_rdch(spu_context* c, uint32_t ch) { (void)c; (void)ch; abort(); }
void spu_wrch(spu_context* c, uint32_t ch, u128 v) { if (ch != 2) abort(); c->event_status &= ~v._u32[0]; }
uint32_t spu_rchcnt(spu_context* c, uint32_t ch) { (void)c; (void)ch; abort(); }
int g_spu_ls_watch_n, g_spu_ls_probe, g_wws_read_probe, g_wws_code_probe, g_spu_smc_watch;
spu_lifted_fn spu_lifted_lookup(const spu_context* c, uint32_t a) { (void)c; (void)a; abort(); }
void spu_spurs_taskset_syscall(spu_context* c) { (void)c; abort(); }
void spu_ls_watch_slow(uint32_t l, int w, const uint8_t* p, uint32_t pc, uint32_t lr) {
    (void)l; (void)w; (void)p; (void)pc; (void)lr; abort();
}

static void be32(uint8_t* p, uint32_t v) { p[0] = v >> 24; p[1] = v >> 16; p[2] = v >> 8; p[3] = v; }
static uint32_t il(unsigned rt, int16_t imm) { return (0x081u << 23) | ((uint32_t)(uint16_t)imm << 7) | rt; }
static uint32_t wrch(unsigned ch, unsigned rt) { return (0x10Du << 21) | (ch << 7) | rt; }
#define IRET_E   0x35440000u   /* iret, interrupts enabled on return (the WWS handler's own word) */
#define STOP     0x00000000u
static uint32_t br_to(uint32_t target) { return (0x064u << 23) | (((target >> 2) & 0xFFFFu) << 7); }
static uint32_t bra_to(uint32_t target) { return (0x060u << 23) | (((target >> 2) & 0xFFFFu) << 7); }

static spu_context ctx;
static int fails;
#define CHECK(c, ...) do { int ok_ = (c); printf(ok_ ? "[PASS] " : "[FAIL] "); printf(__VA_ARGS__); printf("\n"); if (!ok_) fails++; } while (0)

/* Main code at 0x1000: il r3,1 ; stop. Handler at 0x200: il r4,7 ; il r5,2 ;
 * wrch SPU_WrEventAck,r5 ; iret (E). */
static void setup(uint32_t vector_word, int enabled, uint32_t status, uint32_t mask)
{
    memset(&ctx, 0, sizeof ctx);
    spu_context_init(&ctx, 0);
    ctx.image_id = -1;            /* pure interpretation */
    be32(ctx.ls + 0, vector_word);
    be32(ctx.ls + 0x200, il(4, 7));
    be32(ctx.ls + 0x204, il(5, 2));
    be32(ctx.ls + 0x208, wrch(2, 5));
    be32(ctx.ls + 0x20C, IRET_E);
    be32(ctx.ls + 0x1000, il(3, 1));
    be32(ctx.ls + 0x1004, STOP);
    ctx.int_enable = enabled; ctx.event_status = status; ctx.event_mask = mask;
}

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    setup(br_to(0x200), 1, 0x2, 0x2);
    spu_interp_run(&ctx, 0x1000);
    CHECK(ctx.status == SPU_STATUS_STOPPED_BY_STOP && ctx.gpr[4]._u32[0] == 7, "enabled + pending Sn: the handler at the br vector ran (r4=%u)", ctx.gpr[4]._u32[0]);
    CHECK(ctx.srr0 == 0x1000, "srr0 holds the interrupted pc (0x%X)", ctx.srr0);
    CHECK(ctx.gpr[3]._u32[0] == 1 && ctx.pc == 0x1008, "iret resumed the interrupted code, which ran to its stop (r3=%u pc=0x%X)", ctx.gpr[3]._u32[0], ctx.pc);
    CHECK(ctx.event_status == 0 && ctx.int_enable == 1, "the handler acknowledged the event, iret re-enabled interrupts");

    setup(bra_to(0x200), 1, 0x2, 0x2);
    spu_interp_run(&ctx, 0x1000);
    CHECK(ctx.gpr[4]._u32[0] == 7 && ctx.gpr[3]._u32[0] == 1, "a bra vector is taken the same way");

    setup(br_to(0x200), 0, 0x2, 0x2);
    spu_interp_run(&ctx, 0x1000);
    CHECK(ctx.gpr[4]._u32[0] == 0 && ctx.gpr[3]._u32[0] == 1 && ctx.event_status == 2, "interrupts disabled: not taken, the event stays pending");

    setup(br_to(0x200), 1, 0x2, 0x400);
    spu_interp_run(&ctx, 0x1000);
    CHECK(ctx.gpr[4]._u32[0] == 0 && ctx.gpr[3]._u32[0] == 1, "a pending event outside the mask is not taken");

    setup(il(6, 9), 1, 0x2, 0x2);   /* LS 0: il r6,9 ; LS 4: br to the handler */
    be32(ctx.ls + 4, (0x064u << 23) | ((((0x200u - 4u) >> 2) & 0xFFFFu) << 7));
    spu_interp_run(&ctx, 0x1000);
    CHECK(ctx.gpr[6]._u32[0] == 9 && ctx.gpr[4]._u32[0] == 7 && ctx.gpr[3]._u32[0] == 1 && ctx.srr0 == 0x1000,
          "no branch at LS 0: executed from LS 0, then the handler, then back (r6=%u r4=%u srr0=0x%X)",
          ctx.gpr[6]._u32[0], ctx.gpr[4]._u32[0], ctx.srr0);

    if (fails) { printf("%d check(s) failed\n", fails); return 1; }
    puts("test_spu_interp_takes_interrupt: OK");
    return 0;
}
