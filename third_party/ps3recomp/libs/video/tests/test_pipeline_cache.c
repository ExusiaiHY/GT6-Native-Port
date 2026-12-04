/*
 * test_pipeline_cache.c -- the persistent pipeline record and its prewarm
 * (libs/video/rsx_pipeline_cache.c). Run by tools/test_pipeline_cache.py.
 */
#include "rsx_pipeline_cache.h"

#include <dirent.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int failures;
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "%s:%d: CHECK(%s) failed\n", \
                     __FILE__, __LINE__, #c); failures++; } } while (0)

static char g_dir[256];

static void clear_dir(void)
{
    DIR* d = opendir(g_dir);
    if (!d) return;
    struct dirent* e;
    char p[512];
    while ((e = readdir(d))) {
        if (e->d_name[0] == '.') continue;
        snprintf(p, sizeof p, "%s/%s", g_dir, e->d_name);
        unlink(p);
    }
    closedir(d);
}

typedef struct { uint32_t a, b, c; } State;

static rsx_pcache_desc mk(const char* vs, const char* ps, const State* s)
{
    rsx_pcache_desc d = { vs, (uint32_t)strlen(vs), ps, (uint32_t)strlen(ps),
                          s, (uint32_t)sizeof *s };
    return d;
}

/* The fake backend: an object is a malloc'd copy of the key. */
static atomic_int g_builds;
static atomic_int g_gate_closed;
static atomic_int g_in_build;
static void* fake_build(void* user, const rsx_pcache_desc* d)
{
    (void)user;
    atomic_fetch_add(&g_in_build, 1);
    while (atomic_load(&g_gate_closed)) usleep(1000);
    uint64_t* o = malloc(sizeof *o);
    *o = rsx_pcache_key(d);
    atomic_fetch_add(&g_builds, 1);
    return o;
}
static void fake_free(void* user, void* o) { (void)user; free(o); }

static void test_cache_key_changes_on_each_state_part(void)
{
    State s = { 1, 2, 3 };
    rsx_pcache_desc d = mk("vs", "ps", &s);
    const uint64_t k = rsx_pcache_key(&d);
    State s2;
    for (int part = 0; part < 3; part++) {
        s2 = s;
        ((uint32_t*)&s2)[part] ^= 0x100u;
        rsx_pcache_desc e = mk("vs", "ps", &s2);
        CHECK(rsx_pcache_key(&e) != k);
    }
    rsx_pcache_desc e = mk("vs ", "ps", &s);  CHECK(rsx_pcache_key(&e) != k);
    e = mk("vs", "ps ", &s);                  CHECK(rsx_pcache_key(&e) != k);
    /* Moving a byte from one program to the other is a different key. */
    e = mk("v", "sps", &s);                   CHECK(rsx_pcache_key(&e) != k);
    e = mk("vs", "ps", &s);                   CHECK(rsx_pcache_key(&e) == k);
}

static void record_three(const char* stamp)
{
    rsx_pcache* c = rsx_pcache_open(g_dir, stamp, fake_build, fake_free, NULL);
    CHECK(c != NULL);
    State s[3] = { { 1, 0, 0 }, { 2, 0, 0 }, { 3, 0, 0 } };
    for (int i = 0; i < 3; i++) {
        rsx_pcache_desc d = mk("vs_main", "ps_main", &s[i]);
        CHECK(rsx_pcache_record(c, &d) == 1);
        CHECK(rsx_pcache_record(c, &d) == 0);   /* once per key */
    }
    rsx_pcache_close(c);
}

static void test_cache_from_other_stamp_ignored(void)
{
    clear_dir();
    record_three("build-A");
    rsx_pcache* c = rsx_pcache_open(g_dir, "build-B", fake_build, fake_free, NULL);
    CHECK(rsx_pcache_load(c) == 0);
    rsx_pcache_stats st; rsx_pcache_get_stats(c, &st);
    CHECK(st.rejected == 3);
    State s = { 1, 0, 0 };
    rsx_pcache_desc d = mk("vs_main", "ps_main", &s);
    int how = -1;
    CHECK(rsx_pcache_take(c, rsx_pcache_key(&d), &how) == NULL && how == RSX_PCACHE_MISS);
    rsx_pcache_close(c);
    c = rsx_pcache_open(g_dir, "build-A", fake_build, fake_free, NULL);
    CHECK(rsx_pcache_load(c) == 3);
    rsx_pcache_close(c);
    CHECK(rsx_pcache_open("", "x", fake_build, fake_free, NULL) == NULL);
}

static void corrupt_one(long at)
{
    DIR* d = opendir(g_dir);
    struct dirent* e;
    char p[512] = "";
    while ((e = readdir(d)))
        if (strstr(e->d_name, ".pipe")) { snprintf(p, sizeof p, "%s/%s", g_dir, e->d_name); break; }
    closedir(d);
    FILE* f = fopen(p, "r+b");
    CHECK(f != NULL);
    if (!f) return;
    if (at < 0) { fseek(f, 0, SEEK_END); at += ftell(f); }
    fseek(f, at, SEEK_SET);
    int ch = fgetc(f);
    fseek(f, at, SEEK_SET);
    fputc(ch ^ 0x5A, f);
    fclose(f);
}

static void test_corrupt_cache_file_rejected(void)
{
    /* A payload byte (the state's last byte), then the header's magic. */
    for (int round = 0; round < 2; round++) {
        clear_dir();
        record_three("build-A");
        corrupt_one(round == 0 ? -1 : 0);
        rsx_pcache* c = rsx_pcache_open(g_dir, "build-A", fake_build, fake_free, NULL);
        CHECK(rsx_pcache_load(c) == 2);
        rsx_pcache_stats st; rsx_pcache_get_stats(c, &st);
        CHECK(st.rejected == 1);
        rsx_pcache_close(c);
    }
    /* A file cut short. */
    clear_dir();
    record_three("build-A");
    DIR* d = opendir(g_dir);
    struct dirent* e;
    char p[512] = "";
    while ((e = readdir(d)))
        if (strstr(e->d_name, ".pipe")) { snprintf(p, sizeof p, "%s/%s", g_dir, e->d_name); break; }
    closedir(d);
    CHECK(truncate(p, 20) == 0);
    rsx_pcache* c = rsx_pcache_open(g_dir, "build-A", fake_build, fake_free, NULL);
    CHECK(rsx_pcache_load(c) == 2);
    rsx_pcache_close(c);
}

static void test_prewarm_builds_recorded_pipelines(void)
{
    clear_dir();
    record_three("build-A");
    atomic_store(&g_builds, 0);
    rsx_pcache* c = rsx_pcache_open(g_dir, "build-A", fake_build, fake_free, NULL);
    CHECK(rsx_pcache_load(c) == 3);
    rsx_pcache_start(c, 2);
    rsx_pcache_wait_idle(c);
    CHECK(atomic_load(&g_builds) == 3);
    for (uint32_t i = 1; i <= 3; i++) {
        State s = { i, 0, 0 };
        rsx_pcache_desc d = mk("vs_main", "ps_main", &s);
        const uint64_t k = rsx_pcache_key(&d);
        int how = -1;
        uint64_t* o = rsx_pcache_take(c, k, &how);
        CHECK(o != NULL && how == RSX_PCACHE_READY && *o == k);
        free(o);
        /* Taken once: the next draw with this key is the backend's own
         * table's business; the cache hands it back as a miss. */
        CHECK(rsx_pcache_take(c, k, &how) == NULL);
    }
    rsx_pcache_stats st; rsx_pcache_get_stats(c, &st);
    CHECK(st.built == 3 && st.ready_hits == 3 && st.loaded == 3);
    rsx_pcache_close(c);
}

typedef struct { rsx_pcache* c; uint64_t key; void* got; int how; atomic_int done; } Taker;
static void* taker(void* p)
{
    Taker* t = p;
    t->got = rsx_pcache_take(t->c, t->key, &t->how);
    atomic_store(&t->done, 1);
    return NULL;
}

static void test_draw_waits_for_pipeline_in_flight_never_dropped(void)
{
    clear_dir();
    record_three("build-A");
    atomic_store(&g_in_build, 0);
    atomic_store(&g_gate_closed, 1);
    rsx_pcache* c = rsx_pcache_open(g_dir, "build-A", fake_build, fake_free, NULL);
    CHECK(rsx_pcache_load(c) == 3);
    rsx_pcache_start(c, 1);            /* one worker: record 1 builds, 2 and 3 wait */
    for (int i = 0; i < 2000 && atomic_load(&g_in_build) == 0; i++) usleep(1000);
    CHECK(atomic_load(&g_in_build) == 1);
    if (atomic_load(&g_in_build) != 1) { atomic_store(&g_gate_closed, 0); rsx_pcache_close(c); return; }

    State s1 = { 1, 0, 0 }, s3 = { 3, 0, 0 };
    rsx_pcache_desc d1 = mk("vs_main", "ps_main", &s1);
    rsx_pcache_desc d3 = mk("vs_main", "ps_main", &s3);
    /* Queued, not started: the draw claims it and builds it itself now. */
    int how = -1;
    CHECK(rsx_pcache_take(c, rsx_pcache_key(&d3), &how) == NULL && how == RSX_PCACHE_CLAIMED);

    /* In flight: the draw waits, and gets the object, not a miss. */
    Taker t = { c, rsx_pcache_key(&d1), NULL, -1, 0 };
    pthread_t th;
    pthread_create(&th, NULL, taker, &t);
    usleep(50 * 1000);
    CHECK(atomic_load(&t.done) == 0);  /* still waiting while the build runs */
    atomic_store(&g_gate_closed, 0);
    pthread_join(th, NULL);
    CHECK(t.got != NULL && t.how == RSX_PCACHE_WAITED);
    CHECK(t.got && *(uint64_t*)t.got == t.key);
    free(t.got);
    rsx_pcache_wait_idle(c);
    rsx_pcache_stats st; rsx_pcache_get_stats(c, &st);
    CHECK(st.waited == 1 && st.claimed == 1 && st.built == 2);
    rsx_pcache_close(c);                 /* frees record 2, never taken */
}

int main(void)
{
    snprintf(g_dir, sizeof g_dir, "%s", "/tmp/rsx-pcache-XXXXXX");
    const char* t = getenv("TMPDIR_TEST");
    if (t) snprintf(g_dir, sizeof g_dir, "%s/rsx-pcache-XXXXXX", t);
    if (!mkdtemp(g_dir)) { perror("mkdtemp"); return 2; }
    test_cache_key_changes_on_each_state_part();
    test_cache_from_other_stamp_ignored();
    test_corrupt_cache_file_rejected();
    test_prewarm_builds_recorded_pipelines();
    test_draw_waits_for_pipeline_in_flight_never_dropped();
    clear_dir();
    rmdir(g_dir);
    if (failures) { printf("test_pipeline_cache: %d failure(s)\n", failures); return 1; }
    printf("test_pipeline_cache: all passed\n");
    return 0;
}
