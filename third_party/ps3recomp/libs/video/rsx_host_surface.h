/*
 * ps3recomp - one window across an executable swap (macOS)
 *
 * A title that replaces its own executable (sys_game_process_exitspawn:
 * Resistance goes from the EBOOT's menus to game.self) loses every AppKit
 * object with the old process image, so its window closes and a new one
 * opens. To keep one window, the window lives in a small launcher process
 * (tools/host_window) that never execs, and the game renders into IOSurfaces
 * the launcher owns. The game side is the Metal backend's host-surface mode
 * (rsx_metal_backend.m, PS3RECOMP_HOST_SURFACES).
 *
 *   launcher                                   game process
 *   bootstrap_check_in(name)                   bootstrap_look_up($PS3RECOMP_HOST_SURFACES)
 *        <-- ATTACH (width, height, pid, reply port) --
 *        -- SURFACES (control page, N IOSurface ports, size) -->
 *        <-- FRAME (header only; dropped when the queue is full) --
 *
 * Nothing in the game process needs a file descriptor or a port that an exec
 * would lose: the service name is in the environment, and the image that
 * comes up after an exec looks it up and attaches exactly as the first one
 * did. The launcher keeps the same surfaces and the same control page, so the
 * window keeps showing the last frame of the old image until the new one
 * publishes its first.
 *
 * The control page is a mach memory entry both processes map. Each surface
 * has one atomic state word:
 *
 *   FREE --game--> RENDERING --game, GPU done--> READY --launcher--> READING
 *     ^                |                           |                    |
 *     +----------------+ (frame failed)            +--game (reclaim)----+--launcher, blit done--> FREE
 *
 * A side only moves a surface out of a state it is allowed to leave, and
 * always with a compare-and-swap, so neither process ever writes a surface
 * the other is reading. The game needs no CPU copy and no wait on the
 * launcher: when every surface is busy it reclaims the oldest READY one
 * (that frame is dropped, a newer one is coming).
 *
 * Header-only and plain C so the launcher, the backend and the tests share the
 * one implementation of the protocol.
 */
#ifndef PS3RECOMP_RSX_HOST_SURFACE_H
#define PS3RECOMP_RSX_HOST_SURFACE_H

#include <mach/mach.h>
#include <stdatomic.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

/* The launcher's bootstrap service name. Its presence is what puts the Metal
 * backend in host-surface mode. */
#define RSX_HOST_SURFACE_ENV     "PS3RECOMP_HOST_SURFACES"

#define RSX_HOST_MAGIC           0x50335753u     /* "P3WS" */
#define RSX_HOST_VERSION         1u
/* MTL_MAX_INFLIGHT (3) frames rendering, one being read, one READY: with five
 * the game always finds a surface it may take. */
#define RSX_HOST_SLOTS           5
#define RSX_HOST_MAX_DIM         8192u
#define RSX_HOST_CONTROL_BYTES   16384u          /* one arm64 page */

enum {
    RSX_HOST_FREE      = 0,
    RSX_HOST_RENDERING = 1,
    RSX_HOST_READY     = 2,
    RSX_HOST_READING   = 3,
};

enum {
    RSX_HOST_MSG_ATTACH   = 0x50330001,
    RSX_HOST_MSG_SURFACES = 0x50330002,
    RSX_HOST_MSG_FRAME    = 0x50330003,
};

#define RSX_HOST_EVENT_SLOTS     64u

enum {
    RSX_HOST_SEV_INFO  = 0,
    RSX_HOST_SEV_WARN  = 1,
    RSX_HOST_SEV_ERROR = 2,
    RSX_HOST_SEV_SPIKE = 3,
};

enum {
    RSX_HOST_CAT_SHADER = 0,
    RSX_HOST_CAT_GPU    = 1,
    RSX_HOST_CAT_RSX    = 2,
    RSX_HOST_CAT_FIFO   = 3,
    RSX_HOST_CAT_SPU    = 4,
    RSX_HOST_CAT_SYS    = 5,
    RSX_HOST_CAT_FRAME  = 6,
};

typedef struct {
    _Atomic uint64_t seq;            /* 1-based monotonic sequence; matches slot when committed */
    uint64_t         time_ns;        /* CLOCK_UPTIME_RAW nanoseconds */
    uint32_t         severity;       /* RSX_HOST_SEV_* */
    uint32_t         category;       /* RSX_HOST_CAT_* */
    uint32_t         value_us;       /* duration / magnitude in microseconds (0 if N/A) */
    uint32_t         aux;            /* extra count (e.g. pending PSOs) */
    char             text[96];       /* NUL-terminated summary */
} rsx_host_event;

typedef struct {
    uint32_t magic, version;
    uint32_t width, height;            /* the surfaces' size, BGRA8 */
    uint32_t generation;               /* bumped whenever the surfaces are replaced */
    int32_t  launcher_pid;
    _Atomic int32_t  producer_pid;     /* the image attached last */
    _Atomic uint32_t closed;           /* launcher: the window is closing */
    _Atomic uint64_t guest_frames;     /* rsx_metal_backend_note_guest_frame */
    _Atomic uint64_t next_seq;         /* publish order; survives the game's exec */
    _Atomic uint64_t published;        /* frames made READY */
    _Atomic uint64_t reclaimed;        /* READY frames the game took back unshown */
    _Atomic uint64_t skipped;          /* presents with no surface to render to */
    _Atomic uint32_t state[RSX_HOST_SLOTS];
    _Atomic uint64_t seq[RSX_HOST_SLOTS];
    _Atomic uint64_t publish_time[RSX_HOST_SLOTS];   /* mach_absolute_time() */
    _Atomic uint32_t host_pad_buttons;               /* CELL_PAD_CTRL_* from AppKit NSEvent */

    /* ---- Live Shader & Pipeline Profiler telemetry ---- */
    _Atomic uint32_t prewarm_total;                  /* startup shader cache pipelines queued */
    _Atomic uint32_t prewarm_done;                   /* startup shader cache pipelines built */
    _Atomic uint32_t prewarm_active;                 /* 1 while startup shader prewarm is active */
    _Atomic uint32_t prewarm_ms;                     /* startup prewarm duration in ms */
    _Atomic uint32_t compile_inflight;               /* on-demand parallel shader compiles in flight */
    _Atomic uint64_t compile_submitted;              /* total on-demand parallel jobs submitted */
    _Atomic uint64_t compile_completed;              /* total on-demand parallel jobs finished */
    _Atomic uint64_t compile_failed;                 /* total PSO/shader compile failures */
    _Atomic uint64_t compile_barrier_count;          /* eng_async_wait_batch stall events */
    _Atomic uint64_t compile_barrier_total_us;       /* cumulative barrier wait microseconds */
    _Atomic uint32_t compile_barrier_max_us;         /* worst single barrier wait microseconds */
    _Atomic uint32_t compile_barrier_last_us;        /* most recent barrier wait microseconds */
    _Atomic uint32_t compile_barrier_last_n;         /* pending PSOs waited on in last barrier */
    _Atomic uint32_t pcache_hits;                    /* pipeline cache prewarmed hits */
    _Atomic uint32_t pcache_misses;                  /* pipeline cache misses */
    _Atomic uint32_t pcache_recorded;                /* new pipelines recorded to disk this run */
    _Atomic uint32_t msl_mem_hits;                   /* MSL translator memory cache hits */
    _Atomic uint32_t msl_disk_hits;                  /* MSL translator disk cache hits */
    _Atomic uint32_t msl_translations;               /* cold HLSL->SPIR-V->MSL translations */

    /* ---- Live RSX / Metal / Memory telemetry ---- */
    _Atomic uint32_t last_frame_draws;               /* guest draws in latest presented frame */
    _Atomic uint32_t last_frame_clears;              /* guest clears in latest presented frame */
    _Atomic uint32_t active_pipelines;               /* backend Metal pipelines created */
    _Atomic uint32_t active_funcs;                   /* compiled Metal shader functions */
    _Atomic uint32_t active_surfaces;                /* tracked RSX colour surfaces */
    _Atomic uint32_t active_textures;                /* cached RSX textures */
    _Atomic uint32_t active_samplers;                /* Metal sampler states */
    _Atomic uint64_t draws_total;                    /* cumulative Metal draw calls encoded */
    _Atomic uint64_t passes_total;                   /* cumulative Metal render passes */
    _Atomic uint64_t gpu_busy_us_total;              /* cumulative Metal GPU execution us */
    _Atomic uint64_t encode_us_total;                /* cumulative CPU Metal encode us */
    _Atomic uint64_t readbacks_total;                /* GPU->CPU texture readbacks */
    _Atomic uint64_t readback_us_total;              /* cumulative readback stall us */
    _Atomic uint64_t overlap_copies_total;           /* overlapping colour surface copies */
    _Atomic uint64_t border_reads_total;             /* border texture reads */
    _Atomic uint64_t cube_reads_total;               /* cubemap surface reads */
    _Atomic uint32_t gpu_alloc_mb;                   /* Metal device currentAllocatedSize (MB) */
    _Atomic uint32_t guest_rss_mb;                   /* process physical memory footprint (MB) */

    /* ---- Live Errors / Drops / Health counters ---- */
    _Atomic uint64_t draws_dropped_rsx;              /* RSX engine pre-backend draw drops */
    _Atomic uint64_t metal_dropped_records;          /* Metal backend dropped records */
    _Atomic uint64_t cb_errors_total;                /* MTLCommandBufferStatusError count */
    _Atomic uint64_t border_refused_total;           /* border surfaces refused */
    _Atomic uint64_t error_count;                    /* total ERROR events logged */
    _Atomic uint64_t warn_count;                     /* total WARN events logged */
    _Atomic uint64_t spike_count;                    /* total SPIKE events logged */
    _Atomic uint64_t fifo_park_us_total;             /* cumulative FIFO park wait us */
    _Atomic uint32_t unlock60_hits;                  /* 60fps unlock clamp count */

    /* ---- Lock-free event ring buffer ---- */
    _Atomic uint64_t event_write_seq;                /* next 1-based sequence to allocate */
    rsx_host_event   events[RSX_HOST_EVENT_SLOTS];
} rsx_host_control;

static inline uint64_t rsx_host_now_ns(void)
{
    return (uint64_t)clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
}

static inline void rsx_host_push_event(rsx_host_control* c, uint32_t sev, uint32_t cat,
                                       uint32_t value_us, uint32_t aux, const char* fmt, ...)
{
    if (!c || !fmt) return;
    if (sev == RSX_HOST_SEV_ERROR) atomic_fetch_add(&c->error_count, 1);
    else if (sev == RSX_HOST_SEV_WARN) atomic_fetch_add(&c->warn_count, 1);
    else if (sev == RSX_HOST_SEV_SPIKE) atomic_fetch_add(&c->spike_count, 1);
    const uint64_t seq = atomic_fetch_add(&c->event_write_seq, 1) + 1;
    rsx_host_event* ev = &c->events[(seq - 1u) % RSX_HOST_EVENT_SLOTS];
    /* Mark slot uncommitted while writing, then publish with release store. */
    atomic_store_explicit(&ev->seq, 0, memory_order_relaxed);
    ev->time_ns  = rsx_host_now_ns();
    ev->severity = sev;
    ev->category = cat;
    ev->value_us = value_us;
    ev->aux      = aux;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(ev->text, sizeof ev->text, fmt, ap);
    va_end(ap);
    ev->text[sizeof(ev->text) - 1] = '\0';
    atomic_store_explicit(&ev->seq, seq, memory_order_release);
}

/* Map macOS virtual keyCode (Carbon HIToolbox kVK_*) to CELL_PAD_CTRL_* bits.
 * Shared by host_window (gt6_window) and standalone rsx_metal_backend so
 * keyboard input works natively via AppKit without Input Monitoring TCC. */
static inline uint32_t rsx_host_keycode_to_pad_bit(uint16_t vk)
{
    switch (vk) {
    case 126: return (1u << 4);   /* Up Arrow    -> UP */
    case 124: return (1u << 5);   /* Right Arrow -> RIGHT */
    case 125: return (1u << 6);   /* Down Arrow  -> DOWN */
    case 123: return (1u << 7);   /* Left Arrow  -> LEFT */
    case   6: /* Z */
    case  49: return (1u << 14);  /* Space       -> CROSS (Confirm/Accelerate) */
    case   7: /* X */
    case  51: /* Backspace */
    case  53: return (1u << 13);  /* Escape      -> CIRCLE (Back/Handbrake) */
    case   0: return (1u << 15);  /* A           -> SQUARE (Brake) */
    case   1: return (1u << 12);  /* S           -> TRIANGLE (Reverse/View) */
    case  12: return (1u << 10);  /* Q           -> L1 */
    case  13: return (1u << 11);  /* W           -> R1 */
    case  18: return (1u << 8);   /* 1           -> L2 */
    case  19: return (1u << 9);   /* 2           -> R2 */
    case  36: /* Return */
    case  76: return (1u << 3);   /* KP Enter    -> START */
    case  48: return (1u << 0);   /* Tab         -> SELECT */
    default:  return 0u;
    }
}

_Static_assert(sizeof(rsx_host_control) <= RSX_HOST_CONTROL_BYTES, "control page");

/* Messages. Both ends are built from this header, so the layouts agree. */
typedef struct {
    mach_msg_header_t header;          /* reply port: MAKE_SEND_ONCE */
    uint32_t width, height;            /* the size the game would like; 0 = keep */
    int32_t  pid;
} rsx_host_attach_msg;

typedef struct {
    mach_msg_header_t          header;
    mach_msg_body_t            body;
    mach_msg_port_descriptor_t control;                  /* memory entry */
    mach_msg_port_descriptor_t surface[RSX_HOST_SLOTS];  /* IOSurfaceCreateMachPort */
    uint32_t width, height, generation;
    int32_t  launcher_pid;
} rsx_host_surfaces_msg;

typedef struct {
    mach_msg_header_t header;
} rsx_host_frame_msg;

/* ---- game side ----------------------------------------------------------- */

/* A surface to render the next frame into: a FREE one, or failing that the
 * oldest READY one (its frame is dropped). -1 when every surface is
 * rendering or being read. */
static inline int rsx_host_begin_render(rsx_host_control* c)
{
    for (int i = 0; i < RSX_HOST_SLOTS; i++) {
        uint32_t s = RSX_HOST_FREE;
        if (atomic_compare_exchange_strong(&c->state[i], &s, RSX_HOST_RENDERING))
            return i;
    }
    for (int tries = 0; tries < 4; tries++) {
        int oldest = -1;
        uint64_t oldest_seq = UINT64_MAX;
        for (int i = 0; i < RSX_HOST_SLOTS; i++) {
            if (atomic_load(&c->state[i]) != RSX_HOST_READY) continue;
            const uint64_t q = atomic_load(&c->seq[i]);
            if (q < oldest_seq) { oldest_seq = q; oldest = i; }
        }
        if (oldest < 0) break;
        uint32_t s = RSX_HOST_READY;
        if (atomic_compare_exchange_strong(&c->state[oldest], &s, RSX_HOST_RENDERING)) {
            atomic_fetch_add(&c->reclaimed, 1);
            return oldest;
        }
    }
    atomic_fetch_add(&c->skipped, 1);
    return -1;
}

/* The GPU is done with `slot`: publish it (ok) or hand it back. */
static inline void rsx_host_end_render(rsx_host_control* c, int slot, int ok, uint64_t now)
{
    if (slot < 0 || slot >= RSX_HOST_SLOTS) return;
    if (ok) {
        atomic_store(&c->seq[slot], atomic_fetch_add(&c->next_seq, 1) + 1);
        atomic_store(&c->publish_time[slot], now);
        atomic_fetch_add(&c->published, 1);
    }
    uint32_t s = RSX_HOST_RENDERING;
    atomic_compare_exchange_strong(&c->state[slot], &s, ok ? RSX_HOST_READY : RSX_HOST_FREE);
}

/* ---- launcher side ------------------------------------------------------- */

/* The newest READY surface published after `after`, now READING; -1 if there
 * is none. Older READY surfaces are freed on the way: they will never be
 * shown. */
static inline int rsx_host_begin_read(rsx_host_control* c, uint64_t after, uint64_t* seq_out)
{
    for (int tries = 0; tries < 8; tries++) {
        int best = -1;
        uint64_t best_seq = after;
        for (int i = 0; i < RSX_HOST_SLOTS; i++) {
            if (atomic_load(&c->state[i]) != RSX_HOST_READY) continue;
            const uint64_t q = atomic_load(&c->seq[i]);
            if (q > best_seq) { best_seq = q; best = i; }
        }
        if (best < 0) return -1;
        uint32_t s = RSX_HOST_READY;
        if (!atomic_compare_exchange_strong(&c->state[best], &s, RSX_HOST_READING))
            continue;                              /* the game reclaimed it; look again */
        /* Read the sequence again now that the game cannot touch the slot:
         * it may have been reclaimed and republished between the scan and the
         * swap, which only ever makes it newer. */
        const uint64_t q = atomic_load(&c->seq[best]);
        if (q <= after) {
            s = RSX_HOST_READING;
            atomic_compare_exchange_strong(&c->state[best], &s, RSX_HOST_FREE);
            continue;
        }
        for (int i = 0; i < RSX_HOST_SLOTS; i++) {
            if (i == best || atomic_load(&c->state[i]) != RSX_HOST_READY) continue;
            if (atomic_load(&c->seq[i]) >= q) continue;
            s = RSX_HOST_READY;
            atomic_compare_exchange_strong(&c->state[i], &s, RSX_HOST_FREE);
        }
        if (seq_out) *seq_out = q;
        return best;
    }
    return -1;
}

static inline void rsx_host_end_read(rsx_host_control* c, int slot)
{
    if (slot < 0 || slot >= RSX_HOST_SLOTS) return;
    uint32_t s = RSX_HOST_READING;
    atomic_compare_exchange_strong(&c->state[slot], &s, RSX_HOST_FREE);
}

/* A new game image attached: whatever the previous image left RENDERING will
 * never be published. */
static inline void rsx_host_reset_rendering(rsx_host_control* c)
{
    for (int i = 0; i < RSX_HOST_SLOTS; i++) {
        uint32_t s = RSX_HOST_RENDERING;
        atomic_compare_exchange_strong(&c->state[i], &s, RSX_HOST_FREE);
    }
}

#endif /* PS3RECOMP_RSX_HOST_SURFACE_H */
