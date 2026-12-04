/* SPU_JOB_INTERP=1: a SPURS job binary with no lifted image runs in the SPU
 * interpreter through the real runtime/spu/spu_workload.c and spurs_job.c,
 * with jm2's staging, instead of being dropped. The job here loads 0x1234 into
 * a register, writes it to its outbound mailbox and stops; the runner captures
 * the mailbox after the run. The Python driver (tools/test_spu_job_interp.py)
 * runs this with and without the switch and checks stderr and the exit code:
 *   without: the job is dropped (dispatch returns 0), one ERROR line;
 *   with:    it runs (returns 1), the mailbox holds 0x1234, the hook saw it,
 *            and the INTERPRETED line names the fingerprint;
 *   always:  spu_policy_interp_entry enters a policy module at LS 0xA00 and
 *            reports it, and two fingerprints with the same low 28 bits get
 *            different image ids. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "spu_workload.h"
#include "spu_context.h"
extern int spu_run_with_halt(void (*)(spu_context*), spu_context*);

uint8_t* vm_base;
uint32_t ppu_vm_size = 0x20000;
uint32_t g_ww_lo, g_ww_hi, g_barrier_sync_watch;
uint32_t g_spu_image_src_ea, g_spu_image_ls_start, g_spu_image_span;
int g_resv_store_active;
void ps3_ww_report_inline(uint32_t a, uint64_t v, int w) { (void)a; (void)v; (void)w; }
void ppu_resv_break_store(uint64_t ea) { (void)ea; }
void sys_event_queue_cancel_by_id(uint32_t id) { (void)id; }
void sys_event_queue_uncancel_by_id(uint32_t id) { (void)id; }
void spu_thread_publish_ctx(uint32_t tid, void* ctx) { (void)tid; (void)ctx; }
uint32_t g_ydkj_real_spurs_ea, g_ydkj_real_taskset_ea, g_ydkj_real_taskid;
unsigned long long ps3_ms_now(void) { return 0; }
void spurs_ef_set_from_spu(uint32_t ea, uint16_t bits) { (void)ea; (void)bits; abort(); }
void ydkj_wake_all_event_flags(void) { abort(); }
uint64_t spurs_pm_build_context(uint8_t* ls, uint32_t a, uint32_t b, uint32_t c, uint32_t d)
{ (void)ls; (void)a; (void)b; (void)c; (void)d; abort(); }

#if defined(_MSC_VER)
extern __declspec(thread) uint32_t g_spurs_job_mbox;
#else
extern __thread uint32_t g_spurs_job_mbox;
#endif

static unsigned s_hook_calls;
static uint64_t s_hook_fp;
static void note(uint64_t fp, uint32_t size) { (void)size; s_hook_calls++; s_hook_fp = fp; }

static void be32(uint8_t* p, uint32_t v)
{ p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v; }

int main(void)
{
    vm_base = (uint8_t*)calloc(1, ppu_vm_size);
    g_spu_job_interp_hook = note;
    const uint32_t BIN = 0x8000, JOB = 0x2000;
    uint8_t* bin = vm_base + BIN;
    be32(bin + 0, 0x40800000u | (0x1234u << 7) | 5u);   /* il   $5, 0x1234         */
    be32(bin + 4, 0x21A00000u | (28u << 7) | 5u);       /* wrch $SPU_WrOutMbox, $5 */
    be32(bin + 8, 0x00000000u);                         /* stop 0                  */
    /* CellSpursJobHeader: eaBinary (u64), sizeBinary (u16, bytes >> 4) */
    be32(vm_base + JOB + 4, BIN);
    vm_base[JOB + 8] = 0; vm_base[JOB + 9] = 0x10;     /* 256 bytes */
    g_spurs_job_mbox = 0;
    int r = spu_workload_dispatch_job(bin, 256, JOB, 0x80);
    fprintf(stderr, "job-interp: r=%d mbox=0x%X hook=%u fp=0x%016llX\n", r, g_spurs_job_mbox,
            s_hook_calls, (unsigned long long)s_hook_fp);

    /* A policy module: the same three words at LS 0xA00, entered there. */
    static spu_context pm;
    spu_context_init(&pm, 0);
    be32(pm.ls + 0xA00, 0x40800000u | (0x5678u << 7) | 5u);
    be32(pm.ls + 0xA04, 0x21A00000u | (28u << 7) | 5u);
    be32(pm.ls + 0xA08, 0x00000000u);
    const uint64_t pm_fp = 0x1122334455667788ull;
    pm.image_id = spu_job_interp_image_id(pm_fp, 12160);
    unsigned before = s_hook_calls;
    spu_run_with_halt(spu_policy_interp_entry, &pm);
    const uint32_t pm_mbox = spu_channel_has_data(&pm.ch_out_mbox) ? pm.ch_out_mbox.value : 0;
    fprintf(stderr, "pm-interp: mbox=0x%X hook=%u fp=0x%016llX\n", pm_mbox, s_hook_calls - before,
            (unsigned long long)s_hook_fp);

    /* Ids: the same image keeps its id; a colliding fingerprint gets another. */
    int a = spu_job_interp_image_id(0xAAAA000001234567ull, 16);
    int b = spu_job_interp_image_id(0xBBBB000001234567ull, 16);
    int a2 = spu_job_interp_image_id(0xAAAA000001234567ull, 16);
    fprintf(stderr, "ids: distinct=%d stable=%d range=%d\n", a != b, a == a2,
            (a & 0xF0000000) == 0x60000000 && (b & 0xF0000000) == 0x60000000);
    return 0;
}
