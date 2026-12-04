/*
 * ps3_perf -- per-present frame times and a per-thread CPU/GPU ledger.
 *
 * Two independent switches, both off by default:
 *
 * PS3RECOMP_FRAME_TIMES=<path>: one 32-byte record per present is appended
 * to <path>, four little-endian u64s:
 *   present index (1-based, the frame series' number), guest flip index,
 *   host monotonic ns when the present was submitted (CLOCK_UPTIME_RAW, the
 *   clock CACurrentMediaTime and a drawable's presentedTime count on),
 *   host ns when the drawable was shown (0 when unknown: headless, or the
 *   compositor never said).
 * The present thread only stores into a ring; a writer thread flushes it
 * every 100 ms (and at exit), so no file write happens on the present path.
 *
 * PS3RECOMP_PERF=1: the ledger. Every PS3RECOMP_PERF_EVERY_MS (default 5000)
 * the writer thread prints two stderr lines:
 *   [perf] t=<ns> dt_ms=<ms> presents=<n> cpu ppu=<ms> spu=<ms> walker=<ms>
 *     metal=<ms> main=<ms> other=<ms> walk busy=<ms> put=<ms> park=<ms>
 *     gpu=<ms> gpu_busy=<ms> pipelines=<n>/<ms> waits <reason>=<n>/<ms>,...
 *   [perf] threads t=<ns> <name>#<id>=<ms> ...
 * CPU ms per host thread come from Mach thread_info (user + system time) and
 * are grouped by the thread's name (ps3_perf_group). "metal" is the encode
 * time measured on the walker's thread plus Metal's own threads; "walker" is
 * the rest of the walker thread. And timed event lines, each stamped with the
 * same clock as the frame-time records:
 *   [perf] t=<ns> pipeline build <ms> (shader translate <ms>, library <ms>, pipeline <ms>)   > 2 ms
 *   [perf] t=<ns> park wait <ms> at <io offset>                                              > 50 ms
 *   [perf] t=<ns> gpu wait <ms> <reason>                                                     > 5 ms
 *   [perf] t=<ns> file read <ms> <path>                                                      > 20 ms
 *   [perf] t=<ns> spu interp <image> <ms>                                                    > 5 ms
 * t is the event's end; its start is t minus the duration.
 *
 * Header-only and weak-shared like ps3_ftrace.h, so the hooked files keep
 * building on their own in self-contained tests. Off, every hook is one load
 * and a predictable branch.
 */
#ifndef PS3EMU_PS3_PERF_H
#define PS3EMU_PS3_PERF_H

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>

#if !defined(_WIN32)
#include <pthread.h>
#include <time.h>
#include <unistd.h>
#else
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <tlhelp32.h>
#endif
#if defined(__APPLE__)
#include <mach/mach_types.h>
#include <mach/thread_info.h>
#include <mach/mach_init.h>
#if defined(__aarch64__)
#include <mach/thread_status.h>
#include <dlfcn.h>
#include <mach-o/dyld.h>
#endif
/* Declared here rather than through <mach/mach.h>, whose vm_map.h collides
 * with the runtime's own vm_protect (as in ps3_tprof.h). */
#ifdef __cplusplus
extern "C" {
#endif
extern kern_return_t task_threads(task_inspect_t target_task, thread_act_array_t* act_list,
                                  mach_msg_type_number_t* act_listCnt);
extern kern_return_t thread_info(thread_inspect_t target_act, thread_flavor_t flavor,
                                 thread_info_t thread_info_out,
                                 mach_msg_type_number_t* thread_info_outCnt);
extern kern_return_t mach_port_deallocate(ipc_space_t task, mach_port_name_t name);
extern kern_return_t vm_deallocate(vm_map_t target_task, vm_address_t address, vm_size_t size);
#if defined(__aarch64__)
extern kern_return_t thread_suspend(thread_act_t target_act);
extern kern_return_t thread_resume(thread_act_t target_act);
extern kern_return_t thread_get_state(thread_act_t target_act, thread_state_flavor_t flavor,
                                      thread_state_t old_state, mach_msg_type_number_t* old_stateCnt);
#endif
#ifdef __cplusplus
}
#endif
#endif

#ifdef __cplusplus
extern "C" {
#endif

#if defined(_MSC_VER)
#  define PS3_PERF_SHARED __declspec(selectany)
#else
#  define PS3_PERF_SHARED __attribute__((weak))
#endif

enum {
    PS3_PERF_RING     = 8192,   /* frame-time records awaiting the writer */
    PS3_PERF_REASONS  = 16,     /* distinct GPU-wait reasons */
    PS3_PERF_THREADS  = 512,    /* host threads remembered between ledger lines */
    PS3_PERF_FLUSH_MS = 100,
};

/* Thresholds of the event lines (ns). */
#define PS3_PERF_PIPELINE_NS   2000000ull
#define PS3_PERF_PARK_NS      50000000ull
#define PS3_PERF_GPU_WAIT_NS   5000000ull
#define PS3_PERF_FILE_NS      20000000ull
#define PS3_PERF_SPU_NS        5000000ull
/* How long the writer holds a record for its presented time. */
#define PS3_PERF_PRESENTED_WAIT_NS 500000000ull

enum ps3_perf_group_id {
    PS3_PERF_G_PPU, PS3_PERF_G_SPU, PS3_PERF_G_WALKER, PS3_PERF_G_METAL,
    PS3_PERF_G_MAIN, PS3_PERF_G_OTHER, PS3_PERF_G_COUNT
};

typedef struct { uint64_t present, flip, submit_ns, presented_ns; } ps3_perf_frame;

typedef struct {
    ps3_perf_frame f;
    uint64_t seq;                 /* present + 1 once f is filled (release) */
} ps3_perf_slot;

typedef struct {
    int on;                       /* 0 unknown, 1 initialising, 2 initialised */
    int ledger;                   /* PS3RECOMP_PERF=1 */
    int frames;                   /* PS3RECOMP_FRAME_TIMES set */
    int presented_expected;       /* a backend asks drawables for their presented time */
    int thread_started;
    uint64_t every_ns;
    /* frame times */
    ps3_perf_slot ring[PS3_PERF_RING];
    uint64_t published;           /* records stored (present thread) */
    uint64_t written;             /* records written (writer) */
    uint64_t dropped;
    FILE* fp;
    /* Where records go: a test replaces it to count its callers. */
    size_t (*write)(const void* p, size_t n, void* ctx);
    void* write_ctx;
    /* Where event and ledger lines go (default stderr). */
    void (*line)(const char* s, void* ctx);
    void* line_ctx;
    /* ledger counters (ns unless named) */
    uint64_t walk_busy, walk_put, walk_park, walk_gpu, encode, gpu_busy;
    uint64_t pipelines, pipeline_ns, presents;
    const char* reason[PS3_PERF_REASONS];
    uint64_t reason_n[PS3_PERF_REASONS], reason_ns[PS3_PERF_REASONS];
    /* walker state (walker thread only) */
    uint64_t walk_last_end, walk_present_ns, walk_t0, walk_gpu0, walk_snap;
    uint64_t walk_gpu_total, encode_total;   /* never reset: the walker's own deltas */
    uint64_t park_since; uint32_t park_io; int parked;
    /* ledger state (writer only) */
    uint64_t last_ledger, prev_snapshot[16];
    struct { uint64_t id, cpu; unsigned hot_streak; } prev[PS3_PERF_THREADS];
    unsigned prev_n;
} ps3_perf_state;

PS3_PERF_SHARED ps3_perf_state g_ps3_perf = { 0 };

static inline uint64_t ps3_perf_now(void)
{
#if defined(__APPLE__)
    return clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
#elif defined(_WIN32)
    static LARGE_INTEGER s_freq = { 0 };
    if (!s_freq.QuadPart) QueryPerformanceFrequency(&s_freq);
    LARGE_INTEGER cnt;
    QueryPerformanceCounter(&cnt);
    return (uint64_t)((double)cnt.QuadPart * 1e9 / (double)s_freq.QuadPart);
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
#endif
}

#define PS3_PERF_ADD(field, v) __atomic_fetch_add(&g_ps3_perf.field, (uint64_t)(v), __ATOMIC_RELAXED)

static inline void ps3_perf_emit(const char* fmt, ...)
{
    /* 4 KB: a "[perf] threads" line with every busy thread named runs past
     * 1 KB in a busy title, and a cut line loses its tail. */
    char s[4096];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(s, sizeof s, fmt, ap);
    va_end(ap);
    if (g_ps3_perf.line) g_ps3_perf.line(s, g_ps3_perf.line_ctx);
    else fprintf(stderr, "%s\n", s);
}

/* Which group a host thread's name puts it in. The runtime names its threads
 * with ps3_thread_name: "ppu <guest name>", "spu <group>:<n>", "spu-hle ...",
 * "raw spu", "spu job", "spurs ..."; the walker's thread is "rsx frame clock"
 * (a port names it); Metal's are "com.Metal..." / "com.apple.Metal...". */
static inline int ps3_perf_group(const char* name)
{
    if (!name || !*name) return PS3_PERF_G_OTHER;
    if (!strncmp(name, "ppu ", 4)) return PS3_PERF_G_PPU;
    if (!strncmp(name, "spu", 3) || !strncmp(name, "raw spu", 7)) return PS3_PERF_G_SPU;
    if (strstr(name, "frame clock") || strstr(name, "fifo walker")) return PS3_PERF_G_WALKER;
    if (strstr(name, "Metal") || strstr(name, "metal") ||
        strstr(name, "Vulkan") || strstr(name, "vulkan") || strstr(name, "nvoglv")) return PS3_PERF_G_METAL;
    if (!strcmp(name, "main") || !strncmp(name, "main ", 5) || strstr(name, "harness"))
        return PS3_PERF_G_MAIN;
    return PS3_PERF_G_OTHER;
}

static inline const char* ps3_perf_group_name(int g)
{
    static const char* const n[PS3_PERF_G_COUNT] = { "ppu", "spu", "walker", "metal", "main", "other" };
    return g >= 0 && g < PS3_PERF_G_COUNT ? n[g] : "other";
}

static inline void ps3_perf_flush_frames(uint64_t now, int final);
static inline void ps3_perf_ledger_line(uint64_t now);

static inline size_t ps3_perf_fwrite(const void* p, size_t n, void* ctx)
{
    FILE* f = (FILE*)ctx;
    if (!f) return 0;
    const size_t w = fwrite(p, 1, n, f);
    return w;
}

static inline void ps3_perf_exit(void)
{
    ps3_perf_flush_frames(ps3_perf_now(), 1);
    if (g_ps3_perf.fp) fflush(g_ps3_perf.fp);
}

/* One pass of the writer: flush records, and the ledger when due. Called by
 * the writer thread and by tests. */
static inline void ps3_perf_tick(uint64_t now)
{
    ps3_perf_state* s = &g_ps3_perf;
    if (s->frames) ps3_perf_flush_frames(now, 0);
    if (s->ledger) {
        if (!s->last_ledger) s->last_ledger = now;
        else if (now - s->last_ledger >= s->every_ns) ps3_perf_ledger_line(now);
    }
}

#if !defined(_WIN32)
static inline void* ps3_perf_thread(void* arg)
{
    (void)arg;
#if defined(__APPLE__)
    pthread_setname_np("perf writer");
#endif
    struct timespec d = { 0, PS3_PERF_FLUSH_MS * 1000000L };
    for (;;) {
        nanosleep(&d, NULL);
        ps3_perf_tick(ps3_perf_now());
    }
    return NULL;
}
#else
static inline DWORD WINAPI ps3_perf_thread_win(LPVOID arg)
{
    (void)arg;
    for (;;) {
        Sleep(PS3_PERF_FLUSH_MS);
        ps3_perf_tick(ps3_perf_now());
    }
    return 0;
}
#endif

/* Reads the environment once. PS3_PERF_NO_THREAD=1 (tests) keeps the writer
 * thread from starting; ps3_perf_tick then runs only when called. */
static inline int ps3_perf_init(void)
{
    ps3_perf_state* s = &g_ps3_perf;
    int expect = 0;
    if (!__atomic_compare_exchange_n(&s->on, &expect, 1, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        while (__atomic_load_n(&s->on, __ATOMIC_ACQUIRE) == 1) {}
        return s->ledger || s->frames;
    }
    const char* l = getenv("PS3RECOMP_PERF");
    s->ledger = l && !strcmp(l, "1");
    const char* ev = getenv("PS3RECOMP_PERF_EVERY_MS");
    s->every_ns = (ev && atoi(ev) > 0 ? (uint64_t)atoi(ev) : 5000ull) * 1000000ull;
    const char* ft = getenv("PS3RECOMP_FRAME_TIMES");
    if (ft && *ft && !s->write) {
        s->fp = fopen(ft, "ab");
        if (!s->fp) fprintf(stderr, "[perf] cannot open %s for frame times\n", ft);
        else { s->write = ps3_perf_fwrite; s->write_ctx = s->fp; }
    }
    s->frames = s->write != NULL;
    if (s->ledger || s->frames) {
        atexit(ps3_perf_exit);
        const char* nt = getenv("PS3_PERF_NO_THREAD");
#if !defined(_WIN32)
        if (!(nt && *nt == '1')) {
            pthread_t t;
            if (pthread_create(&t, NULL, ps3_perf_thread, NULL) == 0) {
                pthread_detach(t);
                s->thread_started = 1;
            }
        }
#else
        if (!(nt && *nt == '1')) {
            HANDLE h = CreateThread(NULL, 0, ps3_perf_thread_win, NULL, 0, NULL);
            if (h) { CloseHandle(h); s->thread_started = 1; }
        }
#endif
        fprintf(stderr, "[perf] ledger %s, frame times %s\n", s->ledger ? "on" : "off",
                s->frames ? ft ? ft : "(test writer)" : "off");
    }
    __atomic_store_n(&s->on, 2, __ATOMIC_RELEASE);
    return s->ledger || s->frames;
}

static inline int ps3_perf_ledger_on(void)
{
    if (__builtin_expect(__atomic_load_n(&g_ps3_perf.on, __ATOMIC_ACQUIRE) != 2, 0)) ps3_perf_init();
    return g_ps3_perf.ledger;
}
static inline int ps3_perf_frames_on(void)
{
    if (__builtin_expect(__atomic_load_n(&g_ps3_perf.on, __ATOMIC_ACQUIRE) != 2, 0)) ps3_perf_init();
    return g_ps3_perf.frames;
}
/* Either: the guard for hooks that time something. */
static inline int ps3_perf_on(void)
{
    if (__builtin_expect(__atomic_load_n(&g_ps3_perf.on, __ATOMIC_ACQUIRE) != 2, 0)) ps3_perf_init();
    return g_ps3_perf.ledger | g_ps3_perf.frames;
}

/* ---- frame times -------------------------------------------------------- */

/* The present thread: store the record; nothing is written here. */
static inline void ps3_perf_present(uint64_t present, uint64_t flip, uint64_t submit_ns)
{
    ps3_perf_state* s = &g_ps3_perf;
    if (s->ledger) PS3_PERF_ADD(presents, 1);
    if (!s->frames || !present) return;
    const uint64_t pub = __atomic_load_n(&s->published, __ATOMIC_RELAXED);
    if (pub - __atomic_load_n(&s->written, __ATOMIC_ACQUIRE) >= PS3_PERF_RING) {
        PS3_PERF_ADD(dropped, 1);
        return;
    }
    ps3_perf_slot* sl = &s->ring[pub % PS3_PERF_RING];
    sl->f.present = present; sl->f.flip = flip; sl->f.submit_ns = submit_ns;
    __atomic_store_n(&sl->f.presented_ns, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&sl->seq, present + 1, __ATOMIC_RELEASE);
    __atomic_store_n(&s->published, pub + 1, __ATOMIC_RELEASE);
}

/* A drawable's presented handler (any thread): the time it was shown. */
static inline void ps3_perf_presented(uint64_t present, uint64_t presented_ns)
{
    ps3_perf_state* s = &g_ps3_perf;
    if (!s->frames || !present) return;
    for (uint64_t k = __atomic_load_n(&s->published, __ATOMIC_ACQUIRE), n = 0; k > 0 && n < 64; k--, n++) {
        ps3_perf_slot* sl = &s->ring[(k - 1) % PS3_PERF_RING];
        if (__atomic_load_n(&sl->seq, __ATOMIC_ACQUIRE) == present + 1) {
            __atomic_store_n(&sl->f.presented_ns, presented_ns, __ATOMIC_RELEASE);
            return;
        }
    }
}

/* The writer: records in order; one still waiting for its presented time is
 * held up to PS3_PERF_PRESENTED_WAIT_NS when a backend reports those. */
static inline void ps3_perf_flush_frames_locked(uint64_t now, int final);
/* One flusher at a time: the writer thread and the atexit handler may both
 * get here at exit, and two would write the same records twice. */
static inline void ps3_perf_flush_frames(uint64_t now, int final)
{
    static int busy;
    while (__atomic_exchange_n(&busy, 1, __ATOMIC_ACQUIRE)) {
#if !defined(_WIN32)
        struct timespec ts = { 0, 1000000 };
        nanosleep(&ts, NULL);
#endif
    }
    ps3_perf_flush_frames_locked(now, final);
    __atomic_store_n(&busy, 0, __ATOMIC_RELEASE);
}
static inline void ps3_perf_flush_frames_locked(uint64_t now, int final)
{
    ps3_perf_state* s = &g_ps3_perf;
    if (!s->write) return;
    ps3_perf_frame batch[256];
    unsigned n = 0;
    uint64_t w = __atomic_load_n(&s->written, __ATOMIC_RELAXED);
    const uint64_t pub = __atomic_load_n(&s->published, __ATOMIC_ACQUIRE);
    while (w < pub) {
        ps3_perf_slot* sl = &s->ring[w % PS3_PERF_RING];
        ps3_perf_frame f = sl->f;
        f.presented_ns = __atomic_load_n(&sl->f.presented_ns, __ATOMIC_ACQUIRE);
        if (!final && s->presented_expected && !f.presented_ns &&
            now - f.submit_ns < PS3_PERF_PRESENTED_WAIT_NS)
            break;
        batch[n++] = f;
        w++;
        if (n == 256) {
            s->write(batch, sizeof batch, s->write_ctx);
            n = 0;
            __atomic_store_n(&s->written, w, __ATOMIC_RELEASE);
        }
    }
    if (n) s->write(batch, n * sizeof batch[0], s->write_ctx);
    __atomic_store_n(&s->written, w, __ATOMIC_RELEASE);
    if (s->fp) fflush(s->fp);
}

/* ---- events and counters ------------------------------------------------ */

static inline void ps3_perf_pipeline(uint64_t translate_ns, uint64_t library_ns, uint64_t pipeline_ns)
{
    if (!g_ps3_perf.ledger) return;
    const uint64_t t = translate_ns + library_ns + pipeline_ns;
    PS3_PERF_ADD(pipelines, 1);
    PS3_PERF_ADD(pipeline_ns, t);
    if (t > PS3_PERF_PIPELINE_NS)
        ps3_perf_emit("[perf] t=%llu pipeline build %.2f (shader translate %.2f, library %.2f, pipeline %.2f)",
                      (unsigned long long)ps3_perf_now(), t / 1e6, translate_ns / 1e6,
                      library_ns / 1e6, pipeline_ns / 1e6);
}

/* A wait for the GPU; reason is a string literal. The walker's thread passes
 * walker = 1 so the ledger can split its time. */
static inline void ps3_perf_gpu_wait(const char* reason, uint64_t ns, int walker)
{
    ps3_perf_state* s = &g_ps3_perf;
    if (!s->ledger) return;
    if (walker) { PS3_PERF_ADD(walk_gpu, ns); PS3_PERF_ADD(walk_gpu_total, ns); }
    for (unsigned i = 0; i < PS3_PERF_REASONS; i++) {
        const char* r = __atomic_load_n(&s->reason[i], __ATOMIC_ACQUIRE);
        if (!r) {
            const char* none = NULL;
            if (!__atomic_compare_exchange_n(&s->reason[i], &none, reason, 0,
                                             __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
                r = none;
            else r = reason;
        }
        if (r == reason || !strcmp(r, reason)) {
            PS3_PERF_ADD(reason_n[i], 1);
            PS3_PERF_ADD(reason_ns[i], ns);
            break;
        }
    }
    if (ns > PS3_PERF_GPU_WAIT_NS)
        ps3_perf_emit("[perf] t=%llu gpu wait %.2f %s", (unsigned long long)ps3_perf_now(),
                      ns / 1e6, reason);
}

static inline void ps3_perf_gpu_busy(uint64_t ns)
{
    if (g_ps3_perf.ledger) PS3_PERF_ADD(gpu_busy, ns);
}

static inline void ps3_perf_encode(uint64_t ns)
{
    if (g_ps3_perf.ledger) { PS3_PERF_ADD(encode, ns); PS3_PERF_ADD(encode_total, ns); }
}

static inline void ps3_perf_file_read(const char* path, uint64_t ns)
{
    if (g_ps3_perf.ledger && ns > PS3_PERF_FILE_NS)
        ps3_perf_emit("[perf] t=%llu file read %.2f %s", (unsigned long long)ps3_perf_now(),
                      ns / 1e6, path && *path ? path : "?");
}

static inline void ps3_perf_spu_interp(const char* image, uint64_t ns)
{
    if (g_ps3_perf.ledger && ns > PS3_PERF_SPU_NS)
        ps3_perf_emit("[perf] t=%llu spu interp %s %.2f", (unsigned long long)ps3_perf_now(),
                      image && *image ? image : "?", ns / 1e6);
}

/* The walker's time between its drain passes. A present made in between is
 * passed to ps3_perf_walker_present so it is not counted as waiting. */
static inline void ps3_perf_walker_present(uint64_t ns)
{
    if (g_ps3_perf.ledger) g_ps3_perf.walk_present_ns += ns;
}

/* One drain pass on the walker's thread, from t0 to t1. stopped is 1 when it
 * ended on a park (a self-JUMP) or a blocked semaphore ACQUIRE at io offset
 * io; then the time until a pass moves past it is a park wait (a line when it
 * passes 50 ms). Otherwise the time until the next pass is a wait for put. */
static inline void ps3_perf_walker_pass(uint64_t t0, uint64_t t1, uint64_t gpu_in_pass,
                                        int stopped, uint32_t io)
{
    ps3_perf_state* s = &g_ps3_perf;
    if (!s->ledger) return;
    uint64_t busy = t1 - t0;
    busy = busy > gpu_in_pass ? busy - gpu_in_pass : 0;
    PS3_PERF_ADD(walk_busy, busy);
    if (s->walk_last_end && t0 > s->walk_last_end) {
        uint64_t gap = t0 - s->walk_last_end;
        gap = gap > s->walk_present_ns ? gap - s->walk_present_ns : 0;
        if (s->parked) PS3_PERF_ADD(walk_park, gap);
        else PS3_PERF_ADD(walk_put, gap);
    }
    s->walk_present_ns = 0;
    s->walk_last_end = t1;
    if (s->parked && (!stopped || io != s->park_io)) {
        const uint64_t waited = t0 - s->park_since;
        if (waited > PS3_PERF_PARK_NS)
            ps3_perf_emit("[perf] t=%llu park wait %.2f at 0x%X", (unsigned long long)t0,
                          waited / 1e6, s->park_io);
        s->parked = 0;
    }
    if (stopped && !s->parked) { s->parked = 1; s->park_io = io; s->park_since = t1; }
}

/* The walker's drain function brackets each pass with these two. The GPU
 * waits and encodes its thread made since the last pass (presents) are not
 * a wait for put; those inside the pass are not walker work. */
static inline void ps3_perf_walker_begin(void)
{
    ps3_perf_state* s = &g_ps3_perf;
    if (!s->ledger) return;
    s->walk_t0 = ps3_perf_now();
    const uint64_t g = __atomic_load_n(&s->walk_gpu_total, __ATOMIC_RELAXED);
    const uint64_t tot = g + __atomic_load_n(&s->encode_total, __ATOMIC_RELAXED);
    if (s->walk_snap) ps3_perf_walker_present(tot - s->walk_snap);
    s->walk_gpu0 = g;
}
static inline void ps3_perf_walker_end(int stopped, uint32_t io)
{
    ps3_perf_state* s = &g_ps3_perf;
    if (!s->ledger || !s->walk_t0) return;
    const uint64_t g = __atomic_load_n(&s->walk_gpu_total, __ATOMIC_RELAXED);
    ps3_perf_walker_pass(s->walk_t0, ps3_perf_now(), g - s->walk_gpu0, stopped, io);
    s->walk_snap = g + __atomic_load_n(&s->encode_total, __ATOMIC_RELAXED);
    s->walk_t0 = 0;
}

/* ---- the ledger --------------------------------------------------------- */

static inline uint64_t ps3_perf_take(uint64_t* p)
{
    return __atomic_exchange_n(p, 0, __ATOMIC_RELAXED);
}

typedef struct { char name[64]; uint64_t id, cpu_ns; } ps3_perf_thread_cpu;

/* Every thread of this process with its CPU ns so far; returns the count.
 * Tests may replace it. */
static inline unsigned ps3_perf_threads_default(ps3_perf_thread_cpu* out, unsigned max)
{
    unsigned n = 0;
#if defined(__APPLE__)
    thread_act_array_t list;
    mach_msg_type_number_t count = 0;
    if (task_threads(mach_task_self(), &list, &count) != KERN_SUCCESS) return 0;
    static int over_logged;
    if (count > max && !over_logged) {
        over_logged = 1;
        fprintf(stderr, "[perf] %u host threads, past the %u the ledger keeps: the rest are "
                "left out of its CPU groups\n", (unsigned)count, max);
    }
    for (mach_msg_type_number_t i = 0; i < count; i++) {
        if (n < max) {
            thread_extended_info_data_t ext;
            mach_msg_type_number_t c = THREAD_EXTENDED_INFO_COUNT;
            thread_identifier_info_data_t idi;
            mach_msg_type_number_t ci = THREAD_IDENTIFIER_INFO_COUNT;
            if (thread_info(list[i], THREAD_EXTENDED_INFO, (thread_info_t)&ext, &c) == KERN_SUCCESS &&
                thread_info(list[i], THREAD_IDENTIFIER_INFO, (thread_info_t)&idi, &ci) == KERN_SUCCESS) {
                snprintf(out[n].name, sizeof out[n].name, "%s", ext.pth_name);
                out[n].id = idi.thread_id;
                out[n].cpu_ns = ext.pth_user_time + ext.pth_system_time;
                n++;
            }
        }
        mach_port_deallocate(mach_task_self(), list[i]);
    }
    vm_deallocate(mach_task_self(), (vm_address_t)list, count * sizeof(thread_act_t));
#elif defined(_WIN32)
    typedef HRESULT (WINAPI *get_desc_fn)(HANDLE, PWSTR*);
    static get_desc_fn s_get_desc = NULL;
    static int s_desc_init = 0;
    if (!s_desc_init) {
        HMODULE k32 = GetModuleHandleA("kernel32.dll");
        if (k32) s_get_desc = (get_desc_fn)(void*)GetProcAddress(k32, "GetThreadDescription");
        s_desc_init = 1;
    }
    const DWORD pid = GetCurrentProcessId();
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snap == INVALID_HANDLE_VALUE) return 0;
    THREADENTRY32 te;
    te.dwSize = sizeof te;
    if (Thread32First(snap, &te)) {
        do {
            if (te.th32OwnerProcessID != pid) continue;
            if (n >= max) break;
            HANDLE th = OpenThread(THREAD_QUERY_LIMITED_INFORMATION, FALSE, te.th32ThreadID);
            if (!th) continue;
            FILETIME ct, et, kt, ut;
            if (GetThreadTimes(th, &ct, &et, &kt, &ut)) {
                ULARGE_INTEGER k, u;
                k.LowPart = kt.dwLowDateTime; k.HighPart = kt.dwHighDateTime;
                u.LowPart = ut.dwLowDateTime; u.HighPart = ut.dwHighDateTime;
                out[n].id = (uint64_t)te.th32ThreadID;
                out[n].cpu_ns = (k.QuadPart + u.QuadPart) * 100ull;
                out[n].name[0] = 0;
                if (s_get_desc) {
                    PWSTR w = NULL;
                    if (SUCCEEDED(s_get_desc(th, &w)) && w) {
                        int j = 0;
                        for (; w[j] && j < 63; j++) out[n].name[j] = (char)(w[j] < 128 ? w[j] : '?');
                        out[n].name[j] = 0;
                        LocalFree(w);
                    }
                }
                n++;
            }
            CloseHandle(th);
        } while (Thread32Next(snap, &te));
    }
    CloseHandle(snap);
#else
    (void)out; (void)max;
#endif
    return n;
}

PS3_PERF_SHARED unsigned (*g_ps3_perf_threads)(ps3_perf_thread_cpu*, unsigned) = 0;

/* Zero-overhead stuck-PPU-thread spin watchdog (macOS ARM64): only runs when a
 * PPU thread burns >85% CPU for >=2 consecutive ledger windows (~10s). Briefly
 * suspends that single thread to capture its PC, LR, and FP callstack so rare
 * spin/livelock bugs name their exact lifted guest function on the first hit. */
static inline void ps3_perf_dump_hot_thread(uint64_t target_tid, const char* name,
                                            double ms, double dt, unsigned streak)
{
#if defined(__APPLE__) && defined(__aarch64__)
    thread_act_array_t list;
    mach_msg_type_number_t count = 0;
    if (task_threads(mach_task_self(), &list, &count) != KERN_SUCCESS) return;
    uintptr_t pcs[16];
    unsigned depth = 0;
    for (mach_msg_type_number_t i = 0; i < count; i++) {
        if (!depth) {
            thread_identifier_info_data_t idi;
            mach_msg_type_number_t ci = THREAD_IDENTIFIER_INFO_COUNT;
            if (thread_info(list[i], THREAD_IDENTIFIER_INFO, (thread_info_t)&idi, &ci) == KERN_SUCCESS &&
                idi.thread_id == target_tid) {
                pthread_t pt = pthread_from_mach_thread_np(list[i]);
                uintptr_t hi = pt ? (uintptr_t)pthread_get_stackaddr_np(pt) : 0;
                size_t sz = pt ? pthread_get_stacksize_np(pt) : 0;
                uintptr_t lo = (hi && sz && hi > sz) ? (hi - sz) : 0;
                if (thread_suspend(list[i]) == KERN_SUCCESS) {
                    arm_thread_state64_t st;
                    mach_msg_type_number_t sc = ARM_THREAD_STATE64_COUNT;
                    if (thread_get_state(list[i], ARM_THREAD_STATE64, (thread_state_t)&st, &sc) == KERN_SUCCESS) {
                        pcs[depth++] = (uintptr_t)__darwin_arm_thread_state64_get_pc(st);
                        pcs[depth++] = (uintptr_t)__darwin_arm_thread_state64_get_lr(st);
                        uintptr_t fp = (uintptr_t)__darwin_arm_thread_state64_get_fp(st);
                        while (depth < 16 && lo && fp >= lo && fp + 16 <= hi && !(fp & 7u)) {
                            const uintptr_t next = ((const uintptr_t*)fp)[0];
                            const uintptr_t ret  = ((const uintptr_t*)fp)[1] & 0x0000FFFFFFFFFFFFull;
                            if (!ret) break;
                            pcs[depth++] = ret;
                            if (next <= fp) break;
                            fp = next;
                        }
                    }
                    thread_resume(list[i]);
                }
            }
        }
        mach_port_deallocate(mach_task_self(), list[i]);
    }
    vm_deallocate(mach_task_self(), (vm_address_t)list, count * sizeof(thread_act_t));
    if (!depth) return;
    const intptr_t slide = _dyld_get_image_vmaddr_slide(0);
    char buf[2048];
    size_t bp = (size_t)snprintf(buf, sizeof buf,
                                 "[perf-spin] %s#%llu burned %.1f/%.1f ms (streak=%u) bt:",
                                 name && *name ? name : "unnamed",
                                 (unsigned long long)target_tid, ms, dt, streak);
    for (unsigned d = 0; d < depth && bp < sizeof buf - 120; d++) {
        Dl_info di;
        if (dladdr((const void*)pcs[d], &di) && di.dli_sname) {
            bp += (size_t)snprintf(buf + bp, sizeof buf - bp, " %s+0x%lx",
                                   di.dli_sname, (unsigned long)(pcs[d] - (uintptr_t)di.dli_saddr));
        } else {
            bp += (size_t)snprintf(buf + bp, sizeof buf - bp, " 0x%llx",
                                   (unsigned long long)(pcs[d] - (uintptr_t)slide));
        }
    }
    ps3_perf_emit("%s", buf);
#elif defined(_WIN32) && (defined(_M_X64) || defined(__x86_64__))
    HANDLE th = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT, FALSE, (DWORD)target_tid);
    if (!th) return;
    uintptr_t rip = 0, rsp = 0, rbp = 0;
    if (SuspendThread(th) != (DWORD)-1) {
        CONTEXT ctx;
        memset(&ctx, 0, sizeof ctx);
        ctx.ContextFlags = CONTEXT_CONTROL;
        if (GetThreadContext(th, &ctx)) {
            rip = (uintptr_t)ctx.Rip;
            rsp = (uintptr_t)ctx.Rsp;
            rbp = (uintptr_t)ctx.Rbp;
        }
        ResumeThread(th);
    }
    CloseHandle(th);
    if (rip) {
        const uintptr_t base = (uintptr_t)GetModuleHandleA(NULL);
        ps3_perf_emit("[perf-spin] %s#%llu burned %.1f/%.1f ms (streak=%u) rip=0x%llx (img+0x%llx) rsp=0x%llx rbp=0x%llx",
                      name && *name ? name : "unnamed",
                      (unsigned long long)target_tid, ms, dt, streak,
                      (unsigned long long)rip,
                      (unsigned long long)(rip >= base ? rip - base : rip),
                      (unsigned long long)rsp, (unsigned long long)rbp);
    }
#else
    (void)target_tid; (void)name; (void)ms; (void)dt; (void)streak;
#endif
}

static inline void ps3_perf_ledger_line(uint64_t now)
{
    ps3_perf_state* s = &g_ps3_perf;
    const double dt = (now - s->last_ledger) / 1e6;
    s->last_ledger = now;
    static ps3_perf_thread_cpu th[PS3_PERF_THREADS];
    const unsigned n = (g_ps3_perf_threads ? g_ps3_perf_threads : ps3_perf_threads_default)(th, PS3_PERF_THREADS);
    double grp[PS3_PERF_G_COUNT] = { 0 };
    char tl[4096]; size_t tp = 0;
    tl[0] = 0;
    struct { uint64_t id, cpu; unsigned hot_streak; } next[PS3_PERF_THREADS];
    for (unsigned i = 0; i < n; i++) {
        uint64_t before = 0;
        unsigned prev_streak = 0;
        for (unsigned k = 0; k < s->prev_n; k++)
            if (s->prev[k].id == th[i].id) { before = s->prev[k].cpu; prev_streak = s->prev[k].hot_streak; break; }
        const double ms = th[i].cpu_ns > before ? (th[i].cpu_ns - before) / 1e6 : 0;
        const int g = ps3_perf_group(th[i].name);
        unsigned streak = (g == PS3_PERF_G_PPU && dt >= 1000.0 && ms > dt * 0.85) ? (prev_streak + 1u) : 0u;
        next[i].id = th[i].id; next[i].cpu = th[i].cpu_ns; next[i].hot_streak = streak;
        grp[g] += ms;
        if (!g_ps3_perf_threads && streak >= 2 && (streak == 2 || streak == 4 || (streak % 6) == 0))
            ps3_perf_dump_hot_thread(th[i].id, th[i].name, ms, dt, streak);
        if (ms >= 1.0 && tp < sizeof tl - 100) {
            char nm[64]; unsigned j = 0;
            for (; th[i].name[j] && j < sizeof nm - 1; j++)
                nm[j] = (th[i].name[j] == ' ' || th[i].name[j] == '=') ? '_' : th[i].name[j];
            nm[j] = 0;
            tp += (size_t)snprintf(tl + tp, sizeof tl - tp, " %s#%llu=%.1f", j ? nm : "unnamed",
                                   (unsigned long long)th[i].id, ms);
        }
    }
    memcpy(s->prev, next, n * sizeof next[0]);
    s->prev_n = n;
    /* The walker's thread also encodes: that share is Metal's. */
    const double enc = ps3_perf_take(&s->encode) / 1e6;
    const double moved = enc < grp[PS3_PERF_G_WALKER] ? enc : grp[PS3_PERF_G_WALKER];
    grp[PS3_PERF_G_WALKER] -= moved;
    grp[PS3_PERF_G_METAL] += moved;
    char wl[1024]; size_t wp = 0; wl[0] = 0;
    for (unsigned i = 0; i < PS3_PERF_REASONS; i++) {
        const char* r = __atomic_load_n(&s->reason[i], __ATOMIC_ACQUIRE);
        if (!r) break;
        const uint64_t c = ps3_perf_take(&s->reason_n[i]), ns = ps3_perf_take(&s->reason_ns[i]);
        if (c && wp < sizeof wl - 80)
            wp += (size_t)snprintf(wl + wp, sizeof wl - wp, "%s%s=%llu/%.1f", wp ? "," : "", r,
                                   (unsigned long long)c, ns / 1e6);
    }
    const uint64_t pipes = ps3_perf_take(&s->pipelines);
    ps3_perf_emit("[perf] t=%llu dt_ms=%.1f presents=%llu cpu ppu=%.1f spu=%.1f walker=%.1f "
                  "metal=%.1f main=%.1f other=%.1f walk busy=%.1f put=%.1f park=%.1f gpu=%.1f "
                  "gpu_busy=%.1f pipelines=%llu/%.1f waits %s",
                  (unsigned long long)now, dt, (unsigned long long)ps3_perf_take(&s->presents),
                  grp[0], grp[1], grp[2], grp[3], grp[4], grp[5],
                  ps3_perf_take(&s->walk_busy) / 1e6, ps3_perf_take(&s->walk_put) / 1e6,
                  ps3_perf_take(&s->walk_park) / 1e6, ps3_perf_take(&s->walk_gpu) / 1e6,
                  ps3_perf_take(&s->gpu_busy) / 1e6, (unsigned long long)pipes,
                  ps3_perf_take(&s->pipeline_ns) / 1e6, wp ? wl : "-");
    ps3_perf_emit("[perf] threads t=%llu%s", (unsigned long long)now, tl);
}

#ifdef __cplusplus
}
#endif

#endif
