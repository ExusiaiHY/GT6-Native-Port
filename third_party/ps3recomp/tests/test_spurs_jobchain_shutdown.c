/* A job chain's host walker ends at cellSpursShutdownJobChain, and Join returns
 * only once it has; job-guard credits are taken exactly once each.
 *
 * Runs against the real libs/spurs/cellSpurs.c. The chain is the service-loop
 * shape titles use: [0] GUARD g  [1] JOB d  [2] SYNC  [3] NEXT -> [0].
 * The job descriptor names no binary, so a "run" of it is only the walk; the
 * guard's credits show what the walker did: a walker that passes the guard
 * takes one notification.
 *
 * 1. Shutdown + Join, then a notify: nothing may take the credit (the chain is
 *    shut down). A walker left running from the shut-down run takes it, and a
 *    title that creates, runs and shuts the chain down repeatedly piles up one
 *    such walker per cycle, each walking the same chain.
 * 2. Many notifies against two takers at once: the credits taken equal the
 *    notifies, and the count never wraps below zero (a wrapped count opens the
 *    guard for good, so the chain then runs with no notify at all). */
#include <ps3emu/ps3types.h>
#include "../libs/spurs/cellSpurs.c"
#include <assert.h>

uint8_t* vm_base;
uint32_t ppu_vm_size = 0x20000;
uint32_t g_ww_lo, g_ww_hi, g_barrier_sync_watch;
uint32_t g_spu_image_src_ea, g_spu_image_ls_start, g_spu_image_span;
int g_resv_store_active;
void ps3_ww_report_inline(uint32_t a, uint64_t v, int w) { (void)a; (void)v; (void)w; }
void ppu_resv_break_store(uint64_t ea) { (void)ea; }
void sys_event_queue_cancel_by_id(u32 id) { (void)id; }
void sys_event_queue_uncancel_by_id(u32 id) { (void)id; }
unsigned long long ps3_ms_now(void) { return 0; }
int sys_event_queue_push_by_id(uint32_t q, uint64_t s, uint64_t d1, uint64_t d2, uint64_t d3)
{ (void)q; (void)s; (void)d1; (void)d2; (void)d3; return 0; }

#define SPURS_EA  0x01000u
#define JC_EA     0x02000u   /* CellSpursJobChain */
#define ATTR_EA   0x02100u
#define GUARD_EA  0x02200u   /* 128-byte aligned, as the GUARD command needs */
#define DESC_EA   0x02300u   /* job descriptor: no binary */
#define ENTRY_EA  0x02400u   /* command list */

static void be64(u32 ea, u64 v) { vm_write32(ea, (u32)(v >> 32)); vm_write32(ea + 4, (u32)v); }

static u32 credits(void)
{
    int g = jg_find(GUARD_EA);
    assert(g >= 0);
    return __atomic_load_n(&s_jobguards[g].pending, __ATOMIC_ACQUIRE);
}

static int wait_credits(u32 want)
{
    for (int i = 0; i < 2000; i++) {   /* 2 s */
        if (credits() == want) return 1;
        Sleep(1);
    }
    return 0;
}

static void create_chain(void)
{
    assert(_cellSpursJobChainAttributeInitialize(0, 0, ATTR_EA, ENTRY_EA, 128, 16, 0, 1) == CELL_OK);
    assert(cellSpursCreateJobChainWithAttribute(SPURS_EA, JC_EA, ATTR_EA) == CELL_OK);
    assert(cellSpursJobGuardInitialize(JC_EA, GUARD_EA, 1, 1, 1) == CELL_OK);
}

static volatile long taken, stop_takers;
static DWORD WINAPI taker(LPVOID p)
{
    (void)p;
    int g = jg_find(GUARD_EA);
    while (!__atomic_load_n(&stop_takers, __ATOMIC_ACQUIRE))
        if (jg_take(g)) __atomic_add_fetch(&taken, 1, __ATOMIC_ACQ_REL);
    return 0;
}

int main(void)
{
    vm_base = (uint8_t*)calloc(1, ppu_vm_size);
    assert(vm_base);
    be64(ENTRY_EA + 0x00, (u64)GUARD_EA | 7u | (1u << 3));   /* GUARD */
    be64(ENTRY_EA + 0x08, (u64)DESC_EA);                     /* JOB   */
    be64(ENTRY_EA + 0x10, 2);                                /* SYNC  */
    be64(ENTRY_EA + 0x18, (u64)ENTRY_EA | 3u);               /* NEXT -> [0] */

    /* --- 1. a shut-down chain's walker is gone after Join --------------- */
    create_chain();
    assert(cellSpursRunJobChain(JC_EA) == CELL_OK);
    assert(cellSpursJobGuardNotify(GUARD_EA) == CELL_OK);
    assert(wait_credits(0));                 /* the walker took it: one lap */
    assert(cellSpursShutdownJobChain(JC_EA) == CELL_OK);
    assert(cellSpursJoinJobChain(JC_EA) == CELL_OK);
    assert(cellSpursJobGuardNotify(GUARD_EA) == CELL_OK);
    Sleep(50);                               /* a live walker polls every 1 ms */
    if (credits() != 1) {
        printf("FAIL: a notify after Shutdown+Join was taken (credits %u): the walker "
               "outlived its chain's shutdown\n", credits());
        return 1;
    }

    /* The title's next cycle: create, run. Exactly one walker takes the credit
     * left above; a second notify gives one more lap. */
    create_chain();                          /* GuardInitialize clears the credit */
    assert(cellSpursJobGuardNotify(GUARD_EA) == CELL_OK);
    assert(cellSpursRunJobChain(JC_EA) == CELL_OK);
    assert(wait_credits(0));
    assert(cellSpursShutdownJobChain(JC_EA) == CELL_OK);
    assert(cellSpursJoinJobChain(JC_EA) == CELL_OK);
    for (int i = 0; i < MAX_JOBCHAINS; i++)
        if (s_jobchains[i].jc_ea == JC_EA) assert(!s_jobchains[i].running);

    /* Run again with no Join in between is coalesced while the walk lives,
     * and a Run right after Shutdown starts a fresh walk once the old one ends. */
    create_chain();
    assert(cellSpursRunJobChain(JC_EA) == CELL_OK);
    assert(cellSpursShutdownJobChain(JC_EA) == CELL_OK);
    assert(cellSpursRunJobChain(JC_EA) == CELL_OK);
    assert(cellSpursJobGuardNotify(GUARD_EA) == CELL_OK);
    assert(wait_credits(0));                 /* the fresh walk runs the lap */
    assert(cellSpursShutdownJobChain(JC_EA) == CELL_OK);
    assert(cellSpursJoinJobChain(JC_EA) == CELL_OK);

    /* --- 3. a guard closed for a long time keeps its walker ------------- */
    /* The console's chain waits at its GUARD for as long as it takes (a pause
     * menu, a long session). A walker that gives up after a bound ends the
     * chain for good and every later notify is lost. The bound is shortened
     * here (30 polls of 1 ms) so the test stays fast. */
    s_jg_diag_spins = 30;
    create_chain();
    assert(cellSpursRunJobChain(JC_EA) == CELL_OK);
    Sleep(200);                              /* well past the shortened bound */
    assert(cellSpursJobGuardNotify(GUARD_EA) == CELL_OK);
    if (!wait_credits(0)) {
        printf("FAIL: a notify after the guard stood closed past its bound was not taken: "
               "the chain's walker gave up\n");
        return 1;
    }
    assert(cellSpursJobGuardNotify(GUARD_EA) == CELL_OK);   /* and the next lap too */
    assert(wait_credits(0));
    assert(cellSpursShutdownJobChain(JC_EA) == CELL_OK);
    assert(cellSpursJoinJobChain(JC_EA) == CELL_OK);
    s_jg_diag_spins = 20000;

    /* --- 2. credits are taken once each, never below zero --------------- */
    create_chain();
    HANDLE t[2];
    for (int i = 0; i < 2; i++) { t[i] = CreateThread(NULL, 0, taker, NULL, 0, NULL); assert(t[i]); }
    const u32 notifies = 200000;
    for (u32 i = 0; i < notifies; i++) {
        cellSpursJobGuardNotify(GUARD_EA);
        u32 c = credits();
        if (c > notifies) {
            printf("FAIL: the guard's credit count wrapped to %u\n", c);
            return 1;
        }
    }
    while (__atomic_load_n(&taken, __ATOMIC_ACQUIRE) < (long)notifies && credits()) Sleep(0);
    __atomic_store_n(&stop_takers, 1, __ATOMIC_RELEASE);
    for (int i = 0; i < 2; i++) { WaitForSingleObject(t[i], INFINITE); CloseHandle(t[i]); }
    if (taken != (long)notifies || credits() != 0) {
        printf("FAIL: %ld credits taken for %u notifies (%u left)\n", taken, notifies, credits());
        return 1;
    }

    puts("PASS: a job chain's walker ends at Shutdown and Join waits for it; guard credits are taken once each");
    return 0;
}
