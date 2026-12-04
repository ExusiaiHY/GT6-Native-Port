/*
 * ps3recomp - PPU <-> SPU lock-line coherence
 *
 * An SPU that issues GETLLAR holds a reservation on a 128-byte line and then
 * spins, waiting for someone else to change it. On real hardware a store by
 * ANY other processor to that line kills the reservation and raises
 * SPU_EVENT_LR on the reserving SPU, which is how a parked SPURS idle service
 * learns that the PPU has posted work. Emulated, the two halves live on
 * different host threads with nothing between them, so the SPU half alone gets
 * PUTLLC right (it compares the line before committing) while the PPU half
 * never tells anyone it wrote. The service sleeps through the signal.
 *
 * This is the missing half. Every line an SPU reserves is marked in a bitmap;
 * the PPU store paths (runtime/ppu/ppu_memory.h and runtime/ppu/ppu_loader.cpp)
 * check the bitmap, and on a hit commit the store under the same lock-line lock
 * the SPU's GETLLAR/PUTLLC transaction takes, then notify. That does two things
 * at once: the store can no longer land inside a PUTLLC's compare/commit window
 * (where it would be silently reverted), and the reserving SPU gets its event.
 *
 * The bitmap check is a shift and a load against a global that stays zero until
 * an SPU actually reserves something, so a title that never runs SPU code pays
 * one predictable branch per store.
 */

#ifndef SPU_COHERENCY_H
#define SPU_COHERENCY_H

#include "spu_context.h"

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* SPU external event: lock-line reservation lost. */
#define SPU_EVENT_LR  0x400u

/* The lock-line lock. One process-wide spinlock serializing every lock-line
 * transaction, SPU and PPU alike: the SPU's GETLLAR snapshot and PUTLLC
 * compare-and-commit, and a PPU store or stwcx to a line some SPU has
 * reserved. The critical sections are two 128-byte memcpy and a memcmp. */
void spu_lockline_lock(void);
void spu_lockline_unlock(void);

/* The lock-line lock for a section that reads or writes guest [ea, ea+size).
 * A page of a page-fault area (lv2 327) that is not mapped yet is touched
 * first, outside the lock: the touch faults to the title's pager and waits for
 * its map there, so the section does not wait on the pager for a page that is
 * unmapped when it starts (a pager that needs the lock -- any reservation or
 * coherent store on its way -- would otherwise wait for ever). Under the lock
 * the range is checked again; a page the pager unmapped in between is touched
 * again with the lock dropped. Not covered (review M-1, patch 0072): the pager
 * unmapping a page while the section runs (ps3_mm_unmap does not take this
 * lock); the section then faults holding it. Without a page-fault area this
 * is spu_lockline_lock(). */
void spu_lockline_lock_resident(uint32_t ea, uint32_t size);

/* Set by lv2 327 (runtime/syscalls/sys_mmapper_pf.c) to ps3_pf_page_unmapped:
 * nonzero when the guest page holding addr is in a page-fault area and not
 * mapped. NULL until a title arms an area. */
extern int (*volatile spu_pf_unmapped_hook)(uint32_t addr);

/* Mark `ea`'s 128-byte line as SPU-reserved and remember `ctx` as a possible
 * reservation holder. Called from the SPU's GETLLAR with the lock held.
 *
 * Lines are marked and never unmarked. A line the SPURS kernel reserves is
 * reserved again microseconds later, so unmarking would buy nothing; a stale
 * mark costs one locked PPU store to a line the kernel owns anyway. */
void spu_coh_reserve(spu_context* ctx, uint32_t ea);

/* GETLLAR fast path: publish ctx's reservation of ea WITHOUT the lock-line
 * lock, when ctx is already a registered holder and ea's line already marked.
 * Returns 0 when the caller must take the lock and call spu_coh_reserve
 * instead. On 1 the caller copies the line, also without the lock. */
int spu_coh_reserve_fast(spu_context* ctx, uint32_t ea);

/* Seqlock-protected lock-free GETLLAR: publishes ctx's reservation on `ea` and
 * copies an indivisible 128-byte snapshot from `mem_in` to `ls_out` without
 * taking g_lockline when no writer is concurrently modifying `ea`'s line.
 * Returns 1 on success, 0 when the caller must fall back to the locked path. */
int spu_coh_getllar_fast(spu_context* ctx, uint32_t ea, void* ls_out, const void* mem_in);

/* Is `addr`'s line marked? The PPU store fast path -- a range-free O(1) bitmap
 * lookup guarded by a global that is zero until the first GETLLAR. */
int spu_coh_is_reserved(uint32_t addr);

/* PS3RECOMP_SPU_LIVE_HOLDERS=1 (default off): count, per line, the contexts
 * that may hold a reservation on it, so a write to a line no SPU holds now
 * skips the walk over every registered context. spu_coh_reserve and
 * spu_coh_reserve_fast count the caller; the caller ends the count with
 * spu_coh_live_end on its own thread once its reservation is consumed (PUTLLC
 * either way, PUTLLUC). Off, all three are no-ops. */
int  spu_coh_live_enabled(void);
void spu_coh_live_end(spu_context* ctx);
extern unsigned long g_spu_coh_live_skips;   /* notifies that skipped the walk */

/* A store by the PPU landed on `ea`'s line. Raise SPU_EVENT_LR on every SPU
 * whose live reservation covers it, drop that reservation, and wake the host
 * thread in case it is parked in `rdch SPU_RdEventStat`.
 *
 * Expects the lock-line lock held, so that the store this is reporting and the
 * reservation state it clears are seen by an SPU's PUTLLC as one transaction. */
void spu_coh_notify_write(uint32_t ea);
/* Remove a context from the reserving set. MUST be called before a
 * transient (stack-allocated) spu_context goes out of scope. */
void spu_coh_unregister(spu_context* ctx);
void spu_coh_forget_range(uintptr_t lo, uintptr_t hi);  /* thread exit */
/* As above, but leaves `self`'s own reservation alone: an SPU's own MFC
 * write does not cost it its reservation on hardware. */
void spu_coh_notify_write_except(uint32_t ea, const void* self);

/* Scoped host waiters for real writes to a guest 128-byte line. Add, remove,
 * and callbacks all run under the lock-line lock. A watch remains caller-owned
 * until remove returns; callbacks must not re-enter coherence or alter watches.
 * They may wake a host waiter, but must not manufacture guest state. */
typedef struct spu_coh_watch {
    uint32_t line;
    void (*wake)(void* opaque);
    void* opaque;
    struct spu_coh_watch* next;
} spu_coh_watch;
void spu_coh_watch_add(spu_coh_watch* watch, uint32_t ea,
                       void (*wake)(void*), void* opaque);
void spu_coh_watch_remove(spu_coh_watch* watch);

/* Count of LR events delivered. A parked SPURS service that never wakes with
 * this at zero is a coherence miss; nonzero moves the question downstream. */
extern unsigned long g_spu_lr_raise;

#ifdef __cplusplus
}
#endif

#endif /* SPU_COHERENCY_H */
