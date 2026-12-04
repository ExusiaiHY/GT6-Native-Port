/* ps3_perf.h: per-present frame-time records written off the present thread,
 * the per-thread CPU ledger grouped by thread name, and the timed event lines
 * (a pipeline build over 2 ms, a park standing over 50 ms).
 *
 * cc -std=gnu17 -I include libs/video/tests/test_perf_ledger.c -pthread -o /tmp/test_perf_ledger
 */
#include "ps3emu/ps3_perf.h"
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int s_fail;
#define CHECK(c, ...) do { if (!(c)) { s_fail = 1; printf("FAIL %s:%d: ", __FILE__, __LINE__); \
                                       printf(__VA_ARGS__); printf("\n"); } } while (0)

/* The fake writer: keeps the records and who wrote them. */
static ps3_perf_frame s_got[64];
static unsigned s_got_n, s_calls, s_calls_from_present;
static pthread_t s_present_thread;
static int s_present_thread_set;
static size_t fake_write(const void* p, size_t n, void* ctx)
{
    (void)ctx;
    s_calls++;
    if (s_present_thread_set && pthread_equal(pthread_self(), s_present_thread)) s_calls_from_present++;
    const ps3_perf_frame* f = (const ps3_perf_frame*)p;
    for (size_t i = 0; i < n / sizeof *f && s_got_n < 64; i++) s_got[s_got_n++] = f[i];
    return n;
}

/* The fake line sink. */
static char s_lines[16][1024];
static unsigned s_line_n;
static void fake_line(const char* s, void* ctx)
{
    (void)ctx;
    if (s_line_n < 16) snprintf(s_lines[s_line_n++], sizeof s_lines[0], "%s", s);
}
static void lines_reset(void) { s_line_n = 0; }

/* The fake thread list for the ledger. */
static ps3_perf_thread_cpu s_th[8];
static unsigned s_th_n;
static unsigned fake_threads(ps3_perf_thread_cpu* out, unsigned max)
{
    unsigned n = s_th_n < max ? s_th_n : max;
    memcpy(out, s_th, n * sizeof *out);
    return n;
}

static void test_frame_times_record_per_present(void)
{
    s_got_n = 0;
    ps3_perf_present(1, 7, 1000);
    ps3_perf_present(2, 8, 2000);
    ps3_perf_present(3, 8, 3000);
    CHECK(s_got_n == 0, "nothing is written by the present call (%u)", s_got_n);
    ps3_perf_tick(5000);
    CHECK(s_got_n == 3, "one record per present after a flush: %u", s_got_n);
    if (s_got_n == 3) {
        CHECK(s_got[0].present == 1 && s_got[0].flip == 7 && s_got[0].submit_ns == 1000 &&
              s_got[0].presented_ns == 0, "first record");
        CHECK(s_got[2].present == 3 && s_got[2].flip == 8 && s_got[2].submit_ns == 3000,
              "third record");
    }
    /* A presented time reported before the flush lands in the record. */
    s_got_n = 0;
    ps3_perf_present(4, 9, 4000);
    ps3_perf_presented(4, 4500);
    ps3_perf_tick(6000);
    CHECK(s_got_n == 1 && s_got[0].presented_ns == 4500, "presented time kept (%u, %llu)",
          s_got_n, s_got_n ? (unsigned long long)s_got[0].presented_ns : 0ull);
    printf("frame_times_record_per_present: %s\n", s_fail ? "FAIL" : "ok");
}

static void* present_thread(void* arg)
{
    (void)arg;
    for (uint64_t k = 0; k < 40; k++) ps3_perf_present(100 + k, 50 + k, 10000 + k);
    return NULL;
}

static void test_frame_times_buffered_not_written_on_present_thread(void)
{
    const int before = s_fail;
    s_got_n = 0; s_calls = 0; s_calls_from_present = 0;
    pthread_t t;
    pthread_create(&t, NULL, present_thread, NULL);
    s_present_thread = t; s_present_thread_set = 1;
    pthread_join(t, NULL);
    CHECK(s_calls == 0, "no write while presenting (%u)", s_calls);
    ps3_perf_tick(20000);
    CHECK(s_calls_from_present == 0, "writes from the present thread: %u", s_calls_from_present);
    CHECK(s_got_n == 40, "every record written by the writer: %u", s_got_n);
    s_present_thread_set = 0;
    printf("frame_times_buffered_not_written_on_present_thread: %s\n", s_fail == before ? "ok" : "FAIL");
}

static void test_perf_ledger_groups_threads_by_name(void)
{
    const int before = s_fail;
    CHECK(ps3_perf_group("ppu main") == PS3_PERF_G_PPU, "ppu main");
    CHECK(ps3_perf_group("ppu render 0x1000002") == PS3_PERF_G_PPU, "ppu named");
    CHECK(ps3_perf_group("spu job") == PS3_PERF_G_SPU, "spu job");
    CHECK(ps3_perf_group("spu-hle grp:1") == PS3_PERF_G_SPU, "spu-hle");
    CHECK(ps3_perf_group("raw spu") == PS3_PERF_G_SPU, "raw spu");
    CHECK(ps3_perf_group("rsx frame clock (fifo walker)") == PS3_PERF_G_WALKER, "walker");
    CHECK(ps3_perf_group("com.Metal.CompletionQueueDispatch") == PS3_PERF_G_METAL, "metal");
    CHECK(ps3_perf_group("main") == PS3_PERF_G_MAIN, "main");
    CHECK(ps3_perf_group("audio mix") == PS3_PERF_G_OTHER, "other");
    CHECK(ps3_perf_group("") == PS3_PERF_G_OTHER, "unnamed");
    g_ps3_perf_threads = fake_threads;
    s_th_n = 5;
    const char* names[5] = { "ppu main", "ppu render", "spu job", "rsx frame clock (fifo walker)", "audio mix" };
    for (unsigned i = 0; i < 5; i++) {
        snprintf(s_th[i].name, sizeof s_th[i].name, "%s", names[i]);
        s_th[i].id = 10 + i; s_th[i].cpu_ns = 1000000000ull;
    }
    g_ps3_perf.last_ledger = 1;
    lines_reset();
    ps3_perf_ledger_line(2);       /* the first line sets the baseline */
    s_th[0].cpu_ns += 20000000; s_th[1].cpu_ns += 10000000; s_th[2].cpu_ns += 15000000;
    s_th[3].cpu_ns += 30000000; s_th[4].cpu_ns += 2000000;
    ps3_perf_encode(12000000);     /* of the walker thread's 30 ms, 12 were encoding */
    lines_reset();
    ps3_perf_gpu_wait("present", 7000000, 1);    /* over 5 ms: an event line */
    ps3_perf_gpu_wait("present", 1000000, 1);    /* under: none */
    CHECK(s_line_n == 1 && strstr(s_lines[0], "gpu wait 7.00 present"), "gpu wait event: %s",
          s_line_n ? s_lines[0] : "(none)");
    ps3_perf_ledger_line(5000000002ull);
    CHECK(s_line_n == 3, "the ledger and the threads line: %u", s_line_n);
    const char* l = s_line_n >= 2 ? s_lines[s_line_n - 2] : "";
    CHECK(strstr(l, "cpu ppu=30.0 spu=15.0 walker=18.0 metal=12.0 main=0.0 other=2.0") != NULL,
          "groups: %s", l);
    CHECK(strstr(l, "waits present=2/8.0") != NULL, "waits by reason: %s", l);
    CHECK(strstr(l, "walk busy=0.0 put=0.0 park=0.0 gpu=8.0") != NULL, "walker gpu: %s", l);
    const char* t = s_line_n >= 1 ? s_lines[s_line_n - 1] : "";
    CHECK(strstr(t, "ppu_main#10=20.0") && strstr(t, "rsx_frame_clock_(fifo_walker)#13=30.0"),
          "threads: %s", t);
    g_ps3_perf_threads = 0;
    printf("perf_ledger_groups_threads_by_name: %s\n", s_fail == before ? "ok" : "FAIL");
}

static void test_pipeline_build_event_over_threshold_only(void)
{
    const int before = s_fail;
    lines_reset();
    ps3_perf_pipeline(500000, 800000, 600000);       /* 1.9 ms: no line */
    CHECK(s_line_n == 0, "a 1.9 ms build logs nothing (%u)", s_line_n);
    ps3_perf_pipeline(1000000, 1500000, 500000);     /* 3 ms */
    CHECK(s_line_n == 1 && strstr(s_lines[0], "pipeline build 3.00 (shader translate 1.00, library 1.50, pipeline 0.50)"),
          "a 3 ms build logs one line: %s", s_line_n ? s_lines[0] : "(none)");
    CHECK(g_ps3_perf.pipelines == 2, "both counted: %llu", (unsigned long long)g_ps3_perf.pipelines);
    printf("pipeline_build_event_over_threshold_only: %s\n", s_fail == before ? "ok" : "FAIL");
}

static void test_park_wait_event_over_50ms(void)
{
    const int before = s_fail;
    const uint64_t ms = 1000000;
    g_ps3_perf.walk_last_end = 0; g_ps3_perf.parked = 0;
    lines_reset();
    /* A park at 0x100 standing 30 ms: no line. */
    ps3_perf_walker_pass(1 * ms, 2 * ms, 0, 1, 0x100);
    ps3_perf_walker_pass(20 * ms, 21 * ms, 0, 1, 0x100);
    ps3_perf_walker_pass(32 * ms, 33 * ms, 0, 0, 0);
    CHECK(s_line_n == 0, "30 ms park: no line (%u: %s)", s_line_n, s_line_n ? s_lines[0] : "");
    /* A park at 0x200 standing 60 ms: one line. */
    ps3_perf_walker_pass(40 * ms, 41 * ms, 0, 1, 0x200);
    ps3_perf_walker_pass(70 * ms, 71 * ms, 0, 1, 0x200);
    ps3_perf_walker_pass(101 * ms, 102 * ms, 0, 0, 0);
    CHECK(s_line_n == 1 && strstr(s_lines[0], "park wait 60.00 at 0x200"),
          "60 ms park: %s", s_line_n ? s_lines[0] : "(none)");
    /* The time between passes split: parked gaps are park, others put. */
    CHECK(g_ps3_perf.walk_park >= 18 * ms + 30 * ms + 29 * ms - 1, "park ms %llu",
          (unsigned long long)(g_ps3_perf.walk_park / ms));
    printf("park_wait_event_over_50ms: %s\n", s_fail == before ? "ok" : "FAIL");
}

int main(void)
{
    setenv("PS3RECOMP_PERF", "1", 1);
    setenv("PS3_PERF_NO_THREAD", "1", 1);
    unsetenv("PS3RECOMP_FRAME_TIMES");
    g_ps3_perf.write = fake_write;
    g_ps3_perf.line = fake_line;
    CHECK(ps3_perf_on() && ps3_perf_ledger_on() && ps3_perf_frames_on(), "switches on");
    CHECK(!g_ps3_perf.thread_started, "no writer thread under PS3_PERF_NO_THREAD");
    test_frame_times_record_per_present();
    test_frame_times_buffered_not_written_on_present_thread();
    test_perf_ledger_groups_threads_by_name();
    test_pipeline_build_event_over_threshold_only();
    test_park_wait_event_over_50ms();
    printf("%s\n", s_fail ? "test_perf_ledger: FAILED" : "test_perf_ledger: all passed");
    return s_fail;
}
