// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * GT6's SPURS set-up (D33).
 *
 * GT6 runs SPU job binaries and a policy module (Wws_Job) that the translate step does not
 * find ahead of time. They must run, so they run in ps3recomp's SPU interpreter, the D9
 * fallback (SPU_JOB_INTERP=1, patch 0008), and every run is counted in the milestone log as
 * spu:interp:<fingerprint>, which scripts/boot_game.py reports. Each image is dumped once to
 * <tree>/spu-missed/ (SPU_DUMP_MISS), and scripts/translate_game.py lifts what it finds
 * there on its next run, so the next build runs it as native code.
 *
 * The runtime's job-chain walker makes up a completion event per job by default. GT6 reads
 * those events as its own (its event-queue worker indexes a callback table with data2), and
 * on hardware the job manager sends none: a job reports its own end. So they are off
 * (SPURS_JOB_SYNTH_EVENTS=0). Faking a completion corrupts game state (O10).
 *
 * GT6's command stream waits on GCM labels with NV406E ACQUIREs (D82). ps3recomp's FIFO walker
 * treats an ACQUIRE as a no-op unless GCM_SEMA_ACQUIRE is set. In the first drive the last
 * thing the RSX did before every frame stopped (about 400 s in) was such a skipped ACQUIRE:
 * label 0xFE == 0, the label GT6's GCM user handler clears after a RELEASE set it to 1. Run
 * past, the stream got ahead of that handler and GT6's frame never completed again (its SPU
 * work then waited for ever on label 0x51, a victim, not the cause). The RSX waits at an
 * ACQUIRE, so the port waits too (GCM_SEMA_ACQUIRE=1); with it the drive runs on. The bound
 * GCM_SEMA_ACQUIRE_MS=5000 ends, and logs, a wait nothing ends (patch 0056 times each wait on
 * its own; in a 600 s drive none ended that way). On macOS the runtime runs the user handler
 * only when a guest thread reaches an HLE call or a timer sleep, so the wait is longer than on
 * the console (BACKLOG).
 *
 * The RSX waits at a self-JUMP park until the title patches it, however long that takes.
 * ps3recomp's walker gives up on a park after a grace (GCM_PARK_GRACE_MS, 50 ms; a "hole" with
 * commands after it GCM_PARK_HOLE_GRACE_MS, 5 s, D76) and resyncs to `put`, dropping what lay
 * between (it rescues fences and label writes, not GET_REPORTs). In the Arcade race GT6 patched
 * a park in its main-memory command block at IO 0x0147xxxx later than 50 ms in 9 of 9 stalled
 * runs (a jump-park resync just before each stall; none in the 8 runs that went on). The
 * dropped commands held the GET_REPORT whose report a GPU-sync record of SPURS workload 5 waits
 * on, so workload 5 never finished its list and the render thread spun in func_00B321F0 for
 * ever (batch 22, D120). So parks wait as on the console: holes for ever
 * (GCM_PARK_HOLE_GRACE_MS=0) and other parks 24 hours (GCM_PARK_GRACE_MS=86400000; 0 there
 * means no grace at all). The walker still logs every 5 s while it waits at a hole.
 *
 * Each variable keeps a value the caller already set, for experiments.
 */

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <sys/stat.h>

#ifdef _WIN32
#include <direct.h>
static inline int spurs_setenv(const char* k, const char* v, int overwrite)
{
    if (!overwrite && getenv(k)) return 0;
    return _putenv_s(k, v ? v : "");
}
static inline int spurs_mkdir(const char* p) { return _mkdir(p); }
#else
static inline int spurs_setenv(const char* k, const char* v, int overwrite) { return setenv(k, v, overwrite); }
static inline int spurs_mkdir(const char* p) { return mkdir(p, 0755); }
#endif

#include "gt6_paths.h"   /* GT6_DEFAULT_SPU_MISSED (generated) */

extern "C" {
extern void (*g_spu_job_interp_hook)(uint64_t fp, uint32_t size);   /* spu_workload.c */
void ps3_msf(const char* fmt, ...);                                  /* milestone log */
}

static void count_interpreted_run(uint64_t fp, uint32_t size)
{
    (void)size;
    ps3_msf("spu:interp:%016llX", (unsigned long long)fp);
}

extern "C" void gt6_configure_spurs(void)
{
    spurs_setenv("SPU_JOB_INTERP", "1", 0);
    spurs_setenv("SPURS_JOB_SYNTH_EVENTS", "0", 0);
    spurs_setenv("GCM_SEMA_ACQUIRE", "1", 0);
    spurs_setenv("GCM_SEMA_ACQUIRE_MS", "5000", 0);
    spurs_setenv("GCM_PARK_HOLE_GRACE_MS", "0", 0);          /* D120: command-buffer holes wait */
    spurs_setenv("GCM_PARK_GRACE_MS", "15000", 0);           /* 15s bound for abandoned non-hole parks */
    /* Native 60 FPS fast defaults (all overridable by caller environment). */
    spurs_setenv("PS3_VERBOSE", "0", 0);                     /* avoid per-event stderr mutex storm */
    spurs_setenv("SPU_FLOAT_RZ", "1", 0);                    /* ARM64 hardware FPCR RZ+FZ fast path */
    spurs_setenv("SPU_MFC_LOOKUP_CACHE", "1", 0);            /* eliminate global rwlock on MFC ops */
    spurs_setenv("SPU_DISPATCH_CACHE", "1", 0);
    spurs_setenv("SPU_FAST_DISPATCH", "1", 0);
    spurs_setenv("SPU_FAST_IRQ", "1", 0);
    spurs_setenv("PS3RECOMP_USLEEP_SPIN_US", "250", 0);      /* deadline yield for short usleep */
    spurs_setenv("PS3RECOMP_SPU_LIVE_HOLDERS", "1", 0);      /* skip SPU holder walk on empty lines */
    spurs_setenv("PS3RECOMP_SPURS_WORKER_WAKE", "1", 0);     /* per-worker condvar, no thundering herd */
    spurs_setenv("PS3RECOMP_SPURS_STORE_WAKE", "1", 0);      /* 50x faster SPURS request wake */
    spurs_setenv("PS3RECOMP_RSX_RELEASE_LINE_WAKE", "1", 0); /* instant SPURS wake on RSX release */
    spurs_setenv("PS3RECOMP_GCM_SPU_PUT_KICK", "1", 0);      /* wake FIFO walker on SPU put DMA */
    spurs_setenv("PPU_ICALL_CACHE", "1", 0);
    spurs_setenv("PPU_HLE_SLOT", "1", 0);
    spurs_setenv("PPU_RA_CACHE", "1", 0);
    spurs_setenv("GCM_PUMP_PEEK", "1", 0);
    const char* dump = getenv("SPU_DUMP_MISS");
    if (!dump || !*dump) {
        spurs_mkdir(GT6_DEFAULT_SPU_MISSED);   /* exists already after the first run */
        spurs_setenv("SPU_DUMP_MISS", GT6_DEFAULT_SPU_MISSED, 1);
    }
    g_spu_job_interp_hook = count_interpreted_run;
    /* Parks: the effective bounds, for the boot line (a hole's 0 = for ever). */
    const char* hole = getenv("GCM_PARK_HOLE_GRACE_MS");
    const char* park = getenv("GCM_PARK_GRACE_MS");
    char holes[160];
    if (hole && atoi(hole) > 0)
        snprintf(holes, sizeof holes, "command-buffer holes wait up to %s ms", hole);
    else
        snprintf(holes, sizeof holes, "command-buffer holes wait for ever");
    snprintf(holes + strlen(holes), sizeof holes - strlen(holes), ", other parks %s ms",
             park ? park : "50");
    /* The effective setting: a caller's GCM_SEMA_ACQUIRE=0 is kept, and the line must say so. */
    const char* acquire = getenv("GCM_SEMA_ACQUIRE");
    if (acquire && atoi(acquire))
        printf("[boot] SPURS: unlifted SPU images run interpreted (D9), dumped to %s; "
               "no synthetic job events; the RSX waits at semaphore acquires (%s ms bound); %s\n",
               getenv("SPU_DUMP_MISS"), getenv("GCM_SEMA_ACQUIRE_MS"), holes);
    else
        printf("[boot] SPURS: unlifted SPU images run interpreted (D9), dumped to %s; "
               "no synthetic job events; the RSX does not wait at semaphore acquires "
               "(GCM_SEMA_ACQUIRE=%s from the caller); %s\n",
               getenv("SPU_DUMP_MISS"), acquire ? acquire : "", holes);
}
