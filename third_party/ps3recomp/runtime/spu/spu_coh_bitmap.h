/*
 * ps3recomp - the SPU reserved-line bitmap, for inline store paths
 *
 * Every guest store asks whether an SPU has reserved its 128-byte line
 * (spu_coherency.h). The PPU store paths test the bitmap here, inline, rather
 * than through a call into spu_coherency.c.
 *
 * g_spu_coh_bits is NULL until an SPU reserves its first line, so a title that
 * runs no SPU code pays one load and branch per store. It is one merged
 * definition per program (selectany / weak): a target that links the store
 * paths without spu_coherency.c, such as the PPU loader fixtures, sees NULL
 * and never a reserved line.
 */

#ifndef SPU_COH_BITMAP_H
#define SPU_COH_BITMAP_H

#include <stdint.h>

#if defined(_MSC_VER)
#  define SPU_COH_SHARED __declspec(selectany)
#else
#  define SPU_COH_SHARED __attribute__((weak))
#endif

#ifdef __cplusplus
extern "C" {
#endif

#define SPU_COH_LINE_SHIFT  7   /* 128-byte lines */
#define SPU_COH_LIVE_SLOTS  65536u

/* One bit per line over the 32-bit guest address space; spu_coherency.c
 * publishes it on the first reservation and only ever sets bits. */
SPU_COH_SHARED const unsigned char* g_spu_coh_bits = 0;
/* Live reservation + watch holder count per hashed 128-byte line; published by
 * spu_coherency.c when PS3RECOMP_SPU_LIVE_HOLDERS=1. Lets VM_WRITE_COH skip
 * spu_lockline_lock and ppu_resv_break_line on stale sticky-bitmap lines via a
 * Dekker SEQ_CST check. */
SPU_COH_SHARED const uint32_t* g_spu_coh_live = 0;
/* Per-line seqlock table (SPU_COH_LIVE_SLOTS entries, even=quiescent, odd=write
 * in progress), published by spu_coherency.c before g_spu_coh_bits. Allows
 * lock-free GETLLAR readers to guarantee atomic 128-byte reads on ARM64 without
 * taking g_lockline on uncontended lines. */
SPU_COH_SHARED uint32_t* g_spu_coh_line_seq = 0;

static inline int spu_coh_line_reserved(uint32_t addr)
{
    const unsigned char* bits = __atomic_load_n(&g_spu_coh_bits, __ATOMIC_ACQUIRE);
    if (!bits) return 0;
    const uint32_t line = addr >> SPU_COH_LINE_SHIFT;
    return (bits[line >> 3] >> (line & 7)) & 1;
}

/* Bracket multi-byte / multi-field updates to a 128-byte line performed under
 * spu_lockline_lock() so concurrent lock-free GETLLAR readers cannot observe a
 * torn 128-byte line on ARM64. */
static inline void spu_coh_write_begin(uint32_t ea)
{
    uint32_t* seq = __atomic_load_n(&g_spu_coh_line_seq, __ATOMIC_ACQUIRE);
    if (!seq) return;
    uint32_t* p = &seq[(ea >> SPU_COH_LINE_SHIFT) & (SPU_COH_LIVE_SLOTS - 1u)];
    uint32_t s = __atomic_load_n(p, __ATOMIC_RELAXED);
    __atomic_store_n(p, s + 1u, __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
}

static inline void spu_coh_write_end(uint32_t ea)
{
    uint32_t* seq = __atomic_load_n(&g_spu_coh_line_seq, __ATOMIC_ACQUIRE);
    if (!seq) return;
    uint32_t* p = &seq[(ea >> SPU_COH_LINE_SHIFT) & (SPU_COH_LIVE_SLOTS - 1u)];
    uint32_t s = __atomic_load_n(p, __ATOMIC_RELAXED);
    __atomic_store_n(p, s + 1u, __ATOMIC_RELEASE);
}

#ifdef __cplusplus
}
#endif

#endif /* SPU_COH_BITMAP_H */
