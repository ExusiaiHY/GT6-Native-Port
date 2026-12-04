/*
 * ps3recomp - libs/spurs/trace_ring.c
 *
 * The last-N-lines ring (see trace_ring.h). One lock guards the slots; adds copy their line into the next slot and
 * dumps copy all of them out under the same lock, so a dump is always a consistent cut: every line whole, in order,
 * none missing between the first and the last shown.
 *
 * SIGUSR1: the handler writes one byte to a pipe; a dumper thread blocked on the pipe's other end does the dump. The
 * handler itself takes no lock and calls nothing that is not async-signal-safe.
 */
#include "trace_ring.h"

#include <stdarg.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <windows.h>
static SRWLOCK s_lock = SRWLOCK_INIT;
#define RLOCK()   AcquireSRWLockExclusive(&s_lock)
#define RUNLOCK() ReleaseSRWLockExclusive(&s_lock)
#else
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <unistd.h>
static pthread_mutex_t s_lock = PTHREAD_MUTEX_INITIALIZER;
#define RLOCK()   pthread_mutex_lock(&s_lock)
#define RUNLOCK() pthread_mutex_unlock(&s_lock)
#endif

typedef struct {
    unsigned long long seq;            /* 1-based number of the line */
    char text[TRACE_RING_LINE_MAX];
} Slot;

static Slot*              s_slots;     /* NULL while closed */
static unsigned           s_cap;
static unsigned long long s_added;     /* lines added; the next one is s_added + 1 */
static unsigned long long s_dumps;
static FILE*              s_out;
static char               s_tag[32];
static volatile int       s_open;

int trace_ring_is_open(void) { return __atomic_load_n(&s_open, __ATOMIC_ACQUIRE); }

unsigned long long trace_ring_dumps(void)
{
    RLOCK();
    const unsigned long long n = s_dumps;
    RUNLOCK();
    return n;
}

unsigned long long trace_ring_added(void)
{
    RLOCK();
    const unsigned long long n = s_added;
    RUNLOCK();
    return n;
}

void trace_ring_add(const char* line)
{
    if (!trace_ring_is_open() || !line) return;
    RLOCK();
    Slot* s = &s_slots[s_added % s_cap];
    s->seq = ++s_added;
    size_t n = strlen(line);
    while (n && (line[n - 1] == '\n' || line[n - 1] == '\r')) n--;
    if (n > TRACE_RING_LINE_MAX - 1) n = TRACE_RING_LINE_MAX - 1;
    memcpy(s->text, line, n);
    s->text[n] = '\0';
    RUNLOCK();
}

void trace_ring_addf(const char* fmt, ...)
{
    if (!trace_ring_is_open()) return;
    char buf[TRACE_RING_LINE_MAX];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    trace_ring_add(buf);
}

void trace_ring_dump(void)
{
    if (!trace_ring_is_open()) return;
    RLOCK();
    const unsigned long long total = s_added;
    const unsigned kept = total < s_cap ? (unsigned)total : s_cap;
    fprintf(s_out, "[%s] trace begin: last %u of %llu events\n", s_tag, kept, total);
    for (unsigned long long q = total - kept; q < total; q++) {
        const Slot* s = &s_slots[q % s_cap];
        fprintf(s_out, "[%s] #%llu %s\n", s_tag, s->seq, s->text);
    }
    fprintf(s_out, "[%s] trace end: %u events\n", s_tag, kept);
    fflush(s_out);
    s_dumps++;
    RUNLOCK();
}

static void at_exit_dump(void) { trace_ring_dump(); }

#ifndef _WIN32
static int s_pipe[2] = {-1, -1};

static void on_usr1(int sig)
{
    (void)sig;
    const int saved = errno;
    const char b = 1;
    ssize_t r = write(s_pipe[1], &b, 1);   /* async-signal-safe; a full pipe only drops a duplicate request */
    (void)r;
    errno = saved;
}

static void* dumper(void* arg)
{
    (void)arg;
    for (;;) {
        char b;
        const ssize_t r = read(s_pipe[0], &b, 1);
        if (r == 1) trace_ring_dump();
        else if (r < 0 && errno == EINTR) continue;
        else return NULL;
    }
}

static void start_signal_dump(void)
{
    if (pipe(s_pipe) != 0) return;
    pthread_t t;
    pthread_attr_t a;
    pthread_attr_init(&a);
    pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
    if (pthread_create(&t, &a, dumper, NULL) != 0) { pthread_attr_destroy(&a); return; }
    pthread_attr_destroy(&a);
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_usr1;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_RESTART;
    sigaction(SIGUSR1, &sa, NULL);
}
#endif

int trace_ring_open(unsigned n, FILE* out, const char* tag)
{
    if (trace_ring_is_open()) return 0;
    if (n < 1) n = 1;
    if (n > TRACE_RING_MAX_LINES) n = TRACE_RING_MAX_LINES;
    Slot* slots = (Slot*)calloc(n, sizeof(Slot));
    if (!slots) return -1;
    RLOCK();
    if (s_slots) { RUNLOCK(); free(slots); return 0; }   /* another thread opened it first */
    s_slots = slots;
    s_cap = n;
    s_added = 0;
    s_out = out ? out : stderr;
    snprintf(s_tag, sizeof s_tag, "%s", tag && *tag ? tag : "trace");
    __atomic_store_n(&s_open, 1, __ATOMIC_RELEASE);
    RUNLOCK();
    atexit(at_exit_dump);
#ifndef _WIN32
    start_signal_dump();
#endif
    return 0;
}

unsigned trace_ring_lines_for(const char* setting)
{
    const unsigned long v = setting ? strtoul(setting, NULL, 10) : 0ul;
    if (v == 1ul) return TRACE_RING_ON_LINES;
    return v > TRACE_RING_MAX_LINES ? TRACE_RING_MAX_LINES : (unsigned)v;
}
