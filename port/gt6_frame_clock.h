/* SPDX-License-Identifier: GPL-2.0-or-later
 *
 * gt6_frame_clock.h -- the frame clock's cadences (D129).
 *
 * The frame clock thread (port/main.cpp) ticks vblank and flip on a 16 ms wall-clock grid
 * and drains GT6's command stream (the FIFO walker). Between looks it sleeps. It used to
 * sleep 4 ms, so whenever GT6 released a self-JUMP park or moved `put`, the walker saw it up
 * to 4 ms late, while the RSX reacts within microseconds; GT6 hands the RSX work several
 * times a frame and waits on labels the drain writes, so those waits added up on every frame.
 * The walker now looks every GT6_FIFO_POLL_US microseconds (default 500, 50 to 4000;
 * 4000 is the old cadence, for an A/B).
 *
 * What does not change: the vblank and flip ticks stay on their 16 ms grid in wall time
 * (gt6_frame_clock_ticks_due is the old loop's arithmetic, independent of how often it is
 * asked), and the window's event pump and the presents before the first flip keep their
 * 4 ms cadence (gt6_frame_clock_slow_due). A drain only processes commands the guest has
 * already made visible, in order, so looking sooner never runs the guest ahead of a console.
 * Tests: tests/scripts/test_gt6_frame_clock.py. */
#ifndef GT6_FRAME_CLOCK_H
#define GT6_FRAME_CLOCK_H

#include <stdlib.h>

/* The walker's poll interval in microseconds, from GT6_FIFO_POLL_US's value (NULL, empty,
 * zero or not a number: the default). Clamped to 50..4000. */
static inline unsigned gt6_fifo_poll_us(const char* env)
{
    const unsigned dflt = 50, lo = 50, hi = 4000;
    if (!env || !*env) return dflt;
    char* end = 0;
    unsigned long v = strtoul(env, &end, 10);
    if (!end || *end || v == 0) return dflt;
    if (v < lo) return lo;
    if (v > hi) return hi;
    return (unsigned)v;
}

/* How many vblank/flip ticks are due at `now` (ms, GetTickCount64), advancing *next_tick
 * by 16 ms each, at most 240; when that many are due the grid restarts at now. This is the
 * frame clock's old inner loop, unchanged. */
static inline unsigned gt6_frame_clock_ticks_due(unsigned long long now, unsigned long long* next_tick)
{
    unsigned fired = 0;
    while ((long long)(now - *next_tick) >= 0 && fired < 240) {
        *next_tick += 16;            /* ~60 Hz */
        fired++;
    }
    if (fired >= 240) *next_tick = now;   /* fell too far behind -- resync */
    return fired;
}

/* Whether the 4 ms work (window event pump, presents before the first flip) is due at `now`;
 * if so *last is set to now. */
static inline int gt6_frame_clock_slow_due(unsigned long long now, unsigned long long* last)
{
    if ((long long)(now - *last) < 4) return 0;
    *last = now;
    return 1;
}

/* Exact 60.00 Hz (16,666,667 ns) vblank/flip tick grid in monotonic nanoseconds.
 * Eliminates the 62.5 Hz (16 ms integer) beat against 60 Hz displays. */
static inline unsigned gt6_frame_clock_ticks_due_ns(unsigned long long now_ns,
                                                    unsigned long long* next_tick_ns)
{
    unsigned fired = 0;
    while ((long long)(now_ns - *next_tick_ns) >= 0 && fired < 240) {
        *next_tick_ns += 16666667ull; /* 60.00 Hz */
        fired++;
    }
    if (fired >= 240) *next_tick_ns = now_ns; /* fell too far behind -- resync */
    return fired;
}

static inline int gt6_frame_clock_slow_due_ns(unsigned long long now_ns,
                                              unsigned long long* last_ns)
{
    if ((long long)(now_ns - *last_ns) < 4000000ll) return 0;
    *last_ns = now_ns;
    return 1;
}

#endif /* GT6_FRAME_CLOCK_H */
