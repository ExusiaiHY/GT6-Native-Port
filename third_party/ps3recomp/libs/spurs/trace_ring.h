/*
 * ps3recomp - libs/spurs/trace_ring.h
 *
 * A process-wide ring of the last N diagnostic lines, for a trace whose interesting part is the end (a hang after
 * hours of normal events). Lines are kept in memory, numbered from 1 in the order they were added, and written out,
 * oldest first, between a "begin" and an "end" line:
 *   - when the process exits normally (atexit);
 *   - on SIGUSR1 (POSIX), by a thread of the ring's own, so a dump never shows a line half-copied and the signal
 *     handler does nothing but write one byte to a pipe. The process keeps running; each signal dumps again.
 *
 * Used by cellFiber's PS3_FIBER_TRACE=<n>. Off (no memory, no signal handler) until trace_ring_open is called.
 */
#ifndef PS3RECOMP_TRACE_RING_H
#define PS3RECOMP_TRACE_RING_H

#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Longest line kept (longer lines are cut, still ending in a newline). */
#define TRACE_RING_LINE_MAX 240u
/* Largest ring accepted; a bigger n is clamped to it. 200,000 slots of 248 bytes are about 50 MB: ample for the
 * events before a hang, and a mistyped n cannot take gigabytes of a game process's memory. */
#define TRACE_RING_MAX_LINES 200000u

/* Opens the ring with room for n lines (n >= 1), dumping to out (stderr if NULL) under the tag (e.g. "cellFiber").
 * Installs the exit dump and, on POSIX, the SIGUSR1 dump. Only the first call opens; later ones return 0 and change
 * nothing. Returns 0 on success, -1 if the ring could not be allocated (it then stays closed). */
int trace_ring_open(unsigned n, FILE* out, const char* tag);

/* The ring size a PS3_FIBER_TRACE-style setting asks for: 0 for none (NULL, empty, 0 or not a number); "1" keeps
 * patch 0050's meaning, "on", as the last 4000 lines; anything above TRACE_RING_MAX_LINES is clamped to it. */
#define TRACE_RING_ON_LINES 4000u
unsigned trace_ring_lines_for(const char* setting);

/* Non-zero once the ring is open. */
int trace_ring_is_open(void);

/* Adds one line (no newline needed). Thread-safe; does nothing while the ring is closed. */
void trace_ring_add(const char* line);
void trace_ring_addf(const char* fmt, ...)
#if defined(__GNUC__) || defined(__clang__)
    __attribute__((format(printf, 1, 2)))
#endif
    ;

/* Writes the ring now (what the exit and SIGUSR1 dumps do). */
void trace_ring_dump(void);

/* Dumps completed so far, and lines added so far (for tests). */
unsigned long long trace_ring_dumps(void);
unsigned long long trace_ring_added(void);

#ifdef __cplusplus
}
#endif

#endif /* PS3RECOMP_TRACE_RING_H */
