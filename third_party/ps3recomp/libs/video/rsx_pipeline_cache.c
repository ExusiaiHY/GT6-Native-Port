/*
 * rsx_pipeline_cache.c -- see rsx_pipeline_cache.h.
 *
 * One file per pipeline, <dir>/<key>.pipe: a fixed header (magic, format,
 * the translator build's stamp, the key, the three lengths and an FNV-1a
 * checksum of the payload), then the vertex HLSL, the fragment HLSL and the
 * state bytes. A file is used only when every header field matches, the
 * checksum matches and the key recomputed from the payload is the header's.
 *
 * Copyright (c) 2026 Gran Turismo 6 for Mac contributors. MIT licence, as
 * ps3recomp.
 */
#include "rsx_pipeline_cache.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <dirent.h>
#include <pthread.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define PC_MAGIC   0x50495052u   /* "RPIP" */
#define PC_FORMAT  1u
#define PC_MAX_TEXT (4u << 20)

typedef struct {
    uint32_t magic, format;
    char     stamp[64];
    uint64_t key;
    uint32_t vs_len, ps_len, state_len, pad;
    uint64_t sum;
} PcHeader;

enum { E_RECORDED, E_QUEUED, E_BUILDING, E_READY, E_TAKEN, E_CLAIMED, E_FAILED };

typedef struct {
    uint64_t key;
    int      st;
    char*    payload;      /* vs, ps, state back to back (queued records) */
    uint32_t vs_len, ps_len, state_len;
    void*    obj;
} PcEntry;

struct rsx_pcache {
    char dir[1024];
    char stamp[64];
    rsx_pcache_build_fn build;
    rsx_pcache_free_fn  free_fn;
    void* user;

#ifdef _WIN32
    SRWLOCK            lock;
    CONDITION_VARIABLE cond;
    HANDLE*            threads;
#else
    pthread_mutex_t lock;
    pthread_cond_t  cond;
    pthread_t*      threads;
#endif
    PcEntry* e;  uint32_t n, cap;
    uint32_t* index; uint32_t index_cap;   /* open addressing, entry + 1 */
    uint32_t next;                          /* next entry a worker looks at */
    uint32_t pending;                       /* queued or building */
    uint32_t nthreads;
    uint64_t t_start, t_end;
    rsx_pcache_stats stats;
};

#ifdef _WIN32
#define PC_LOCK(c)      AcquireSRWLockExclusive(&(c)->lock)
#define PC_UNLOCK(c)    ReleaseSRWLockExclusive(&(c)->lock)
#define PC_WAIT(c)      SleepConditionVariableSRW(&(c)->cond, &(c)->lock, INFINITE, 0)
#define PC_BROADCAST(c) WakeAllConditionVariable(&(c)->cond)
#else
#define PC_LOCK(c)      pthread_mutex_lock(&(c)->lock)
#define PC_UNLOCK(c)    pthread_mutex_unlock(&(c)->lock)
#define PC_WAIT(c)      pthread_cond_wait(&(c)->cond, &(c)->lock)
#define PC_BROADCAST(c) pthread_cond_broadcast(&(c)->cond)
#endif

static uint64_t fnv(uint64_t h, const void* p, size_t n)
{
    const unsigned char* b = p;
    for (size_t i = 0; i < n; i++) { h ^= b[i]; h *= 0x100000001b3ull; }
    return h;
}

uint64_t rsx_pcache_key(const rsx_pcache_desc* d)
{
    uint64_t h = 0xcbf29ce484222325ull;
    const uint32_t lens[3] = { d->vs_len, d->ps_len, d->state_len };
    h = fnv(h, lens, sizeof lens);
    h = fnv(h, d->vs, d->vs_len);
    h = fnv(h, d->ps, d->ps_len);
    h = fnv(h, d->state, d->state_len);
    return h;
}

static uint64_t now_ns(void)
{
#ifdef _WIN32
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

/* ---- the key table (caller holds the lock) ----------------------------- */

static uint32_t slot_of(uint64_t key, uint32_t cap)
{
    return (uint32_t)(((key ^ (key >> 29)) * 0x9E3779B97F4A7C15ull) >> 32) & (cap - 1);
}

static void index_put(rsx_pcache* c, uint32_t i)
{
    uint32_t s = slot_of(c->e[i].key, c->index_cap);
    while (c->index[s]) s = (s + 1) & (c->index_cap - 1);
    c->index[s] = i + 1;
}

static PcEntry* find(rsx_pcache* c, uint64_t key)
{
    if (!c->index_cap) return NULL;
    uint32_t s = slot_of(key, c->index_cap);
    while (c->index[s]) {
        PcEntry* x = &c->e[c->index[s] - 1];
        if (x->key == key) return x;
        s = (s + 1) & (c->index_cap - 1);
    }
    return NULL;
}

static PcEntry* add(rsx_pcache* c, uint64_t key)
{
    if (c->n == c->cap) {
        const uint32_t nc = c->cap ? c->cap * 2 : 256;
        PcEntry* ne = realloc(c->e, nc * sizeof *ne);
        if (!ne) return NULL;
        c->e = ne; c->cap = nc;
    }
    if ((c->n + 1) * 2 > c->index_cap) {
        const uint32_t ic = c->index_cap ? c->index_cap * 2 : 512;
        uint32_t* ni = calloc(ic, sizeof *ni);
        if (!ni) return NULL;
        free(c->index);
        c->index = ni; c->index_cap = ic;
        for (uint32_t i = 0; i < c->n; i++) index_put(c, i);
    }
    PcEntry* x = &c->e[c->n];
    memset(x, 0, sizeof *x);
    x->key = key;
    c->n++;
    index_put(c, c->n - 1);
    return x;
}

/* ---- open / load ------------------------------------------------------- */

rsx_pcache* rsx_pcache_open(const char* dir, const char* stamp,
                            rsx_pcache_build_fn build, rsx_pcache_free_fn free_fn,
                            void* user)
{
    if (!dir || !*dir || strlen(dir) >= 1000) return NULL;
    rsx_pcache* c = calloc(1, sizeof *c);
    if (!c) return NULL;
    snprintf(c->dir, sizeof c->dir, "%s", dir);
    snprintf(c->stamp, sizeof c->stamp, "%s", stamp ? stamp : "");
    c->build = build; c->free_fn = free_fn; c->user = user;
#ifdef _WIN32
    InitializeSRWLock(&c->lock);
    InitializeConditionVariable(&c->cond);
#else
    pthread_mutex_init(&c->lock, NULL);
    pthread_cond_init(&c->cond, NULL);
#endif
    return c;
}

/* One record file -> a queued entry, or 0 (rejected). Caller holds the lock. */
static int load_one(rsx_pcache* c, const char* path)
{
    FILE* f = fopen(path, "rb");
    if (!f) return 0;
    PcHeader h;
    int ok = fread(&h, sizeof h, 1, f) == 1 && h.magic == PC_MAGIC &&
             h.format == PC_FORMAT && memcmp(h.stamp, c->stamp, sizeof h.stamp) == 0 &&
             h.vs_len && h.ps_len && h.vs_len <= PC_MAX_TEXT && h.ps_len <= PC_MAX_TEXT &&
             h.state_len <= 65536;
    char* payload = NULL;
    const size_t total = ok ? (size_t)h.vs_len + h.ps_len + h.state_len : 0;
    if (ok) {
        payload = malloc(total + 1);
        ok = payload && fread(payload, 1, total, f) == total && fgetc(f) == EOF;
    }
    fclose(f);
    if (ok) ok = fnv(0xcbf29ce484222325ull, payload, total) == h.sum;
    if (ok) {
        rsx_pcache_desc d = { payload, h.vs_len, payload + h.vs_len, h.ps_len,
                              payload + h.vs_len + h.ps_len, h.state_len };
        ok = rsx_pcache_key(&d) == h.key && !find(c, h.key);
    }
    if (ok) {
        PcEntry* x = add(c, h.key);
        ok = x != NULL;
        if (ok) {
            x->st = E_QUEUED; x->payload = payload;
            x->vs_len = h.vs_len; x->ps_len = h.ps_len; x->state_len = h.state_len;
        }
    }
    if (!ok) free(payload);
    return ok;
}

typedef struct { char name[32]; int64_t mt; long mtn; } PcFile;
static int by_mtime(const void* a, const void* b)
{
    const PcFile* x = a; const PcFile* y = b;
    if (x->mt != y->mt) return x->mt < y->mt ? -1 : 1;
    if (x->mtn != y->mtn) return x->mtn < y->mtn ? -1 : 1;
    return strcmp(x->name, y->name);
}

uint32_t rsx_pcache_load(rsx_pcache* c)
{
    if (!c) return 0;
    PcFile* files = NULL; uint32_t nf = 0, capf = 0;
    char path[1100];
#ifdef _WIN32
    char pattern[1100];
    snprintf(pattern, sizeof pattern, "%s/*.pipe", c->dir);
    WIN32_FIND_DATAA fd;
    HANDLE hFind = FindFirstFileA(pattern, &fd);
    if (hFind == INVALID_HANDLE_VALUE) return 0;
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        const size_t l = strlen(fd.cFileName);
        if (l != 21 || strcmp(fd.cFileName + 16, ".pipe") != 0) continue;
        if (nf == capf) {
            capf = capf ? capf * 2 : 256;
            PcFile* nfs = realloc(files, capf * sizeof *nfs);
            if (!nfs) break;
            files = nfs;
        }
        snprintf(files[nf].name, sizeof files[nf].name, "%s", fd.cFileName);
        ULARGE_INTEGER ft;
        ft.LowPart = fd.ftLastWriteTime.dwLowDateTime;
        ft.HighPart = fd.ftLastWriteTime.dwHighDateTime;
        files[nf].mt = (int64_t)ft.QuadPart;
        files[nf].mtn = 0;
        nf++;
    } while (FindNextFileA(hFind, &fd));
    FindClose(hFind);
#else
    DIR* d = opendir(c->dir);
    if (!d) return 0;
    struct dirent* de;
    while ((de = readdir(d))) {
        const size_t l = strlen(de->d_name);
        if (l != 21 || strcmp(de->d_name + 16, ".pipe") != 0) continue;
        snprintf(path, sizeof path, "%s/%s", c->dir, de->d_name);
        struct stat sb;
        if (stat(path, &sb) != 0) continue;
        if (nf == capf) {
            capf = capf ? capf * 2 : 256;
            PcFile* nfs = realloc(files, capf * sizeof *nfs);
            if (!nfs) break;
            files = nfs;
        }
        snprintf(files[nf].name, sizeof files[nf].name, "%s", de->d_name);
#ifdef __APPLE__
        files[nf].mt = (int64_t)sb.st_mtimespec.tv_sec;
        files[nf].mtn = sb.st_mtimespec.tv_nsec;
#else
        files[nf].mt = (int64_t)sb.st_mtim.tv_sec;
        files[nf].mtn = sb.st_mtim.tv_nsec;
#endif
        nf++;
    }
    closedir(d);
#endif
    if (nf) qsort(files, nf, sizeof *files, by_mtime);
    uint32_t loaded = 0;
    PC_LOCK(c);
    for (uint32_t i = 0; i < nf; i++) {
        snprintf(path, sizeof path, "%s/%s", c->dir, files[i].name);
        if (load_one(c, path)) loaded++;
        else c->stats.rejected++;
    }
    c->stats.loaded += loaded;
    c->pending += loaded;
    PC_UNLOCK(c);
    free(files);
    return loaded;
}

/* ---- prewarm ----------------------------------------------------------- */

static void worker_run(rsx_pcache* c)
{
    PC_LOCK(c);
    for (;;) {
        while (c->next < c->n && c->e[c->next].st != E_QUEUED) c->next++;
        if (c->next >= c->n) break;
        const uint32_t i = c->next++;
        c->e[i].st = E_BUILDING;
        /* The payload is not freed while BUILDING; the entry array may move
         * (record() adds), so only the payload pointer is carried out. */
        const char* p = c->e[i].payload;
        rsx_pcache_desc d = { p, c->e[i].vs_len, p + c->e[i].vs_len, c->e[i].ps_len,
                              p + c->e[i].vs_len + c->e[i].ps_len, c->e[i].state_len };
        PC_UNLOCK(c);
        void* obj = c->build ? c->build(c->user, &d) : NULL;
        PC_LOCK(c);
        PcEntry* x = &c->e[i];
        x->obj = obj;
        x->st = obj ? E_READY : E_FAILED;
        free(x->payload); x->payload = NULL;
        if (obj) c->stats.built++; else c->stats.failed++;
        c->stats.done++;
        c->pending--;
        c->t_end = now_ns();
        PC_BROADCAST(c);
    }
    PC_UNLOCK(c);
}

#ifdef _WIN32
static DWORD WINAPI worker_win(LPVOID arg) { worker_run((rsx_pcache*)arg); return 0; }
#else
static void* worker(void* arg) { worker_run((rsx_pcache*)arg); return NULL; }
#endif

void rsx_pcache_start(rsx_pcache* c, uint32_t threads)
{
    if (!c || c->threads) return;
    if (threads < 1) threads = 1;
    c->threads = calloc(threads, sizeof *c->threads);
    if (!c->threads) return;
    PC_LOCK(c);
    c->t_start = c->t_end = now_ns();
    PC_UNLOCK(c);
    for (uint32_t i = 0; i < threads; i++) {
#ifdef _WIN32
        HANDLE h = CreateThread(NULL, 0, worker_win, c, 0, NULL);
        if (h) c->threads[c->nthreads++] = h;
#else
        if (pthread_create(&c->threads[c->nthreads], NULL, worker, c) == 0) c->nthreads++;
#endif
    }
}

void* rsx_pcache_take(rsx_pcache* c, uint64_t key, int* how)
{
    int h = RSX_PCACHE_MISS;
    void* obj = NULL;
    if (c) {
        PC_LOCK(c);
        PcEntry* x = find(c, key);
        int waited = 0;
        while (x && x->st == E_BUILDING) {
            waited = 1;
            PC_WAIT(c);
            x = find(c, key);            /* the table may have grown */
        }
        if (!x || x->st == E_RECORDED || x->st == E_TAKEN || x->st == E_CLAIMED) {
            c->stats.misses++;
        } else if (x->st == E_QUEUED || x->st == E_FAILED) {
            if (x->st == E_QUEUED) {
                free(x->payload); x->payload = NULL;
                c->pending--;
                PC_BROADCAST(c);
            }
            x->st = E_CLAIMED;
            c->stats.claimed++;
            h = RSX_PCACHE_CLAIMED;
        } else {                          /* E_READY */
            obj = x->obj; x->obj = NULL;
            x->st = E_TAKEN;
            if (waited) { c->stats.waited++; h = RSX_PCACHE_WAITED; }
            else        { c->stats.ready_hits++; h = RSX_PCACHE_READY; }
        }
        PC_UNLOCK(c);
    }
    if (how) *how = h;
    return obj;
}

void* rsx_pcache_take_nowait(rsx_pcache* c, uint64_t key, int* how)
{
    int h = RSX_PCACHE_MISS;
    void* obj = NULL;
    if (c) {
        PC_LOCK(c);
        PcEntry* x = find(c, key);
        if (x && x->st == E_READY) {
            obj = x->obj; x->obj = NULL;
            x->st = E_TAKEN;
            c->stats.ready_hits++;
            h = RSX_PCACHE_READY;
        } else if (x && (x->st == E_BUILDING || x->st == E_QUEUED)) {
            h = RSX_PCACHE_BUILDING;
        }
        PC_UNLOCK(c);
    }
    if (how) *how = h;
    return obj;
}

/* ---- record ------------------------------------------------------------ */

int rsx_pcache_record(rsx_pcache* c, const rsx_pcache_desc* d)
{
    if (!c || !d || !d->vs_len || !d->ps_len) return 0;
    const uint64_t key = rsx_pcache_key(d);
    PC_LOCK(c);
    if (find(c, key)) { PC_UNLOCK(c); return 0; }
    PcEntry* x = add(c, key);
    if (x) x->st = E_RECORDED;
    PC_UNLOCK(c);
    if (!x) return 0;

    uint64_t sum = 0xcbf29ce484222325ull;
    sum = fnv(sum, d->vs, d->vs_len);
    sum = fnv(sum, d->ps, d->ps_len);
    sum = fnv(sum, d->state, d->state_len);
    PcHeader h;
    memset(&h, 0, sizeof h);
    h.magic = PC_MAGIC; h.format = PC_FORMAT;
    memcpy(h.stamp, c->stamp, sizeof h.stamp);
    h.key = key;
    h.vs_len = d->vs_len; h.ps_len = d->ps_len; h.state_len = d->state_len;
    h.sum = sum;
    char path[1100], tmp[1200];
    snprintf(path, sizeof path, "%s/%016llx.pipe", c->dir, (unsigned long long)key);
#ifdef _WIN32
    snprintf(tmp, sizeof tmp, "%s.%lu.%lu.tmp", path,
             (unsigned long)GetCurrentProcessId(), (unsigned long)GetCurrentThreadId());
#else
    snprintf(tmp, sizeof tmp, "%s.%d.%p.tmp", path, (int)getpid(), (void*)pthread_self());
#endif
    FILE* f = fopen(tmp, "wb");
    if (!f) return 0;
    int ok = fwrite(&h, sizeof h, 1, f) == 1 &&
             fwrite(d->vs, 1, d->vs_len, f) == d->vs_len &&
             fwrite(d->ps, 1, d->ps_len, f) == d->ps_len &&
             (!d->state_len || fwrite(d->state, 1, d->state_len, f) == d->state_len);
    ok = (fclose(f) == 0) && ok;
#ifdef _WIN32
    if (!ok || !MoveFileExA(tmp, path, MOVEFILE_REPLACE_EXISTING)) { remove(tmp); return 0; }
#else
    if (!ok || rename(tmp, path) != 0) { remove(tmp); return 0; }
#endif
    PC_LOCK(c);
    c->stats.recorded++;
    PC_UNLOCK(c);
    return 1;
}

/* ---- stats / close ----------------------------------------------------- */

void rsx_pcache_get_stats(rsx_pcache* c, rsx_pcache_stats* out)
{
    if (!out) return;
    memset(out, 0, sizeof *out);
    if (!c) return;
    PC_LOCK(c);
    *out = c->stats;
    out->prewarm_ns = c->t_end - c->t_start;
    PC_UNLOCK(c);
}

void rsx_pcache_wait_idle(rsx_pcache* c)
{
    if (!c) return;
    PC_LOCK(c);
    while (c->pending && c->nthreads) PC_WAIT(c);
    PC_UNLOCK(c);
}

void rsx_pcache_close(rsx_pcache* c)
{
    if (!c) return;
    PC_LOCK(c);
    for (uint32_t i = 0; i < c->n; i++)       /* stop the workers early */
        if (c->e[i].st == E_QUEUED) { c->e[i].st = E_CLAIMED; c->pending--; }
    PC_UNLOCK(c);
    for (uint32_t i = 0; i < c->nthreads; i++) {
#ifdef _WIN32
        WaitForSingleObject(c->threads[i], INFINITE);
        CloseHandle(c->threads[i]);
#else
        pthread_join(c->threads[i], NULL);
#endif
    }
    for (uint32_t i = 0; i < c->n; i++) {
        if (c->e[i].obj && c->free_fn) c->free_fn(c->user, c->e[i].obj);
        free(c->e[i].payload);
    }
    free(c->threads); free(c->e); free(c->index);
#ifndef _WIN32
    pthread_mutex_destroy(&c->lock);
    pthread_cond_destroy(&c->cond);
#endif
    free(c);
}
