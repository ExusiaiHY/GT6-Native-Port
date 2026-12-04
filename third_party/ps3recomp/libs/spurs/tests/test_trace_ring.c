/*
 * ps3recomp - libs/spurs/tests/test_trace_ring.c
 *
 * The last-N-lines ring (libs/spurs/trace_ring.c) behind PS3_FIBER_TRACE=<n>. One case per run (argv[1]):
 *   keeps_last_n         10 lines into a ring of 4: a dump shows lines 7-10, in order, between begin and end.
 *   fewer_than_n         3 lines into a ring of 4: all three, nothing else.
 *   signal_dump_complete 10 lines into a ring of 4, then SIGUSR1: the process goes on, and the dump that follows is
 *                        the same complete block; a second signal dumps again.
 *   signal_under_load    a thread adds lines without pause while the main thread sends 20 SIGUSR1: every dump block
 *                        has its begin, exactly 4 whole lines with consecutive numbers, and its end.
 *   lines_for            the size a setting asks for: unset, 0 and junk none, 1 the last 4000 ("on", 0050), 2000
 *                        itself, and 999999999 clamped to TRACE_RING_MAX_LINES.
 *   exit_dump            10 lines into a ring of 4 and return from main: the runner checks stdout for the dump.
 *
 * A failure is reported by exit code (never abort), so a failed case leaves no crash report.
 */
#include "../trace_ring.h"

#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static int fails;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); fails++; } } while (0)

static FILE* g_out;

static char* slurp(size_t* len)
{
    fflush(g_out);
    long n = ftell(g_out);
    char* b = (char*)calloc((size_t)n + 1, 1);
    rewind(g_out);
    size_t got = fread(b, 1, (size_t)n, g_out);
    fseek(g_out, 0, SEEK_END);
    *len = got;
    return b;
}

static void add_n(int from, int to)
{
    for (int i = from; i <= to; i++) trace_ring_addf("event %d", i);
}

/* Checks one dump block at *p (advancing it): begin, `kept` lines numbered first..first+kept-1 whose text is
 * "event <seq>" when `texts` is set, end. Returns the first number, or 0 on a malformed block. */
static unsigned long long check_block(char** p, unsigned kept, int texts)
{
    char* s = *p;
    unsigned k = 0; unsigned long long total = 0;
    if (sscanf(s, "[t] trace begin: last %u of %llu events\n", &k, &total) != 2) { CHECK(0, "no begin line at: %.60s", s); return 0; }
    CHECK(k == kept, "block keeps %u, want %u", k, kept);
    s = strchr(s, '\n') + 1;
    unsigned long long first = 0, prev = 0;
    for (unsigned i = 0; i < k; i++) {
        unsigned long long q = 0; int ev = -1;
        char* nl = strchr(s, '\n');
        if (!nl) { CHECK(0, "line %u cut off", i); return 0; }
        int m = sscanf(s, "[t] #%llu event %d", &q, &ev);
        CHECK(m == 2, "line %u malformed: %.*s", i, (int)(nl - s), s);
        if (i == 0) first = q; else CHECK(q == prev + 1, "line %u numbered %llu after %llu", i, q, prev);
        if (texts) CHECK((unsigned long long)ev == q, "line %llu says event %d", q, ev);
        prev = q;
        s = nl + 1;
    }
    CHECK(total >= k && prev == total, "last line %llu, total %llu", prev, total);
    unsigned e = 0;
    CHECK(sscanf(s, "[t] trace end: %u events\n", &e) == 1 && e == k, "no end line at: %.60s", s);
    char* nl = strchr(s, '\n');
    *p = nl ? nl + 1 : s + strlen(s);
    return first;
}

static int wait_dumps(unsigned long long n)
{
    for (int i = 0; i < 500; i++) {   /* 5 s */
        if (trace_ring_dumps() >= n) return 1;
        struct timespec ts = {0, 10 * 1000 * 1000};
        nanosleep(&ts, NULL);
    }
    return 0;
}

static volatile int g_stop;
static void* adder(void* arg)
{
    (void)arg;
    int i = 1;
    while (!__atomic_load_n(&g_stop, __ATOMIC_ACQUIRE)) trace_ring_addf("event %d", i++);
    return NULL;
}

int main(int argc, char** argv)
{
    const char* c = argc > 1 ? argv[1] : "";
    if (!strcmp(c, "lines_for")) {
        CHECK(trace_ring_lines_for(NULL) == 0, "unset");
        CHECK(trace_ring_lines_for("") == 0 && trace_ring_lines_for("0") == 0 && trace_ring_lines_for("x") == 0, "none");
        CHECK(trace_ring_lines_for("1") == 4000u, "=1 is %u", trace_ring_lines_for("1"));
        CHECK(trace_ring_lines_for("2000") == 2000u, "=2000");
        CHECK(trace_ring_lines_for("999999999") == TRACE_RING_MAX_LINES, "clamp is %u", trace_ring_lines_for("999999999"));
        printf("%s: %s\n", c, fails ? "FAILED" : "ok");
        return fails ? 1 : 0;
    }
    if (!strcmp(c, "exit_dump")) {
        CHECK(trace_ring_open(4, stdout, "t") == 0, "open");
        add_n(1, 10);
        return fails ? 1 : 0;   /* the runner reads the atexit dump on stdout */
    }
    g_out = tmpfile();
    if (!g_out) { printf("FAIL: no tmpfile\n"); return 1; }
    CHECK(!trace_ring_is_open(), "open before trace_ring_open");
    trace_ring_add("dropped while closed");
    CHECK(trace_ring_open(4, g_out, "t") == 0, "open");
    CHECK(trace_ring_added() == 0, "a line added while closed was kept");
    size_t len; char* b; char* p;

    if (!strcmp(c, "keeps_last_n")) {
        add_n(1, 10);
        trace_ring_dump();
        b = slurp(&len); p = b;
        CHECK(check_block(&p, 4, 1) == 7, "first kept line is not 7");
        CHECK(*p == '\0', "extra output: %s", p);
        CHECK(strstr(b, "#6 ") == NULL, "line 6 still kept");
    } else if (!strcmp(c, "fewer_than_n")) {
        add_n(1, 3);
        trace_ring_dump();
        b = slurp(&len); p = b;
        CHECK(check_block(&p, 3, 1) == 1, "first line is not 1");
        CHECK(*p == '\0', "extra output: %s", p);
    } else if (!strcmp(c, "signal_dump_complete")) {
        add_n(1, 10);
        CHECK(kill(getpid(), SIGUSR1) == 0, "kill");
        CHECK(wait_dumps(1), "no dump within 5 s of SIGUSR1");
        add_n(11, 11);
        CHECK(kill(getpid(), SIGUSR1) == 0, "kill");
        CHECK(wait_dumps(2), "no second dump");
        b = slurp(&len); p = b;
        CHECK(check_block(&p, 4, 1) == 7, "first dump does not start at 7");
        CHECK(check_block(&p, 4, 1) == 8, "second dump does not start at 8");
        CHECK(*p == '\0', "extra output: %s", p);
    } else if (!strcmp(c, "signal_under_load")) {
        pthread_t t;
        pthread_create(&t, NULL, adder, NULL);
        for (int w = 0; w < 5000 && trace_ring_added() < 100; w++) { struct timespec ts = {0, 1000 * 1000}; nanosleep(&ts, NULL); }
        CHECK(trace_ring_added() >= 100, "the adder thread's lines are not kept");
        for (int i = 1; i <= 20; i++) {
            kill(getpid(), SIGUSR1);
            CHECK(wait_dumps((unsigned long long)i), "dump %d missing", i);
        }
        __atomic_store_n(&g_stop, 1, __ATOMIC_RELEASE);
        pthread_join(t, NULL);
        b = slurp(&len); p = b;
        unsigned long long last = 0;
        for (int i = 0; i < 20 && *p; i++) {
            unsigned long long f = check_block(&p, 4, 1);
            CHECK(f >= last, "dump %d starts at %llu, before %llu", i, f, last);
            last = f;
        }
        CHECK(*p == '\0', "extra output after 20 dumps");
    } else {
        printf("FAIL: unknown case '%s'\n", c);
        return 2;
    }
    printf("%s: %s\n", c, fails ? "FAILED" : "ok");
    return fails ? 1 : 0;
}
