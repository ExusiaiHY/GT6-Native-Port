/*
 * rsx_pipeline_cache.h -- a persistent record of the pipelines a title has
 * built, and a prewarm that builds them again on background threads at boot,
 * before the first draw that needs one.
 *
 * Backend-neutral: a pipeline is described by its two programs' HLSL text and
 * an opaque block of the backend's pipeline state (every field the backend
 * folds into the pipeline object), and the backend supplies the build
 * function. The record holds the build's whole input, so the cache key is a
 * hash of exactly what the build reads; a file from another translator build
 * (another stamp), a corrupt file or one whose key does not match its content
 * is rejected, never used.
 *
 * Fidelity: nothing here skips or defers a draw. A draw whose pipeline a
 * worker is building waits for it; one whose pipeline is only queued is
 * claimed by the caller and built there and then; one never recorded is
 * built as before and recorded for the next run.
 *
 * Copyright (c) 2026 Gran Turismo 6 for Mac contributors. MIT licence, as
 * ps3recomp.
 */
#ifndef RSX_PIPELINE_CACHE_H
#define RSX_PIPELINE_CACHE_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct rsx_pcache_desc {
    const char* vs;    uint32_t vs_len;     /* vertex program HLSL */
    const char* ps;    uint32_t ps_len;     /* fragment program HLSL */
    const void* state; uint32_t state_len;  /* backend pipeline state bytes */
} rsx_pcache_desc;

/* FNV-1a 64 over every part, lengths included. */
uint64_t rsx_pcache_key(const rsx_pcache_desc* d);

/* Builds one pipeline; returns the backend's object or NULL on failure.
 * Called on worker threads (prewarm) only. */
typedef void* (*rsx_pcache_build_fn)(void* user, const rsx_pcache_desc* d);
/* Releases an object the cache still holds at close. May be NULL. */
typedef void (*rsx_pcache_free_fn)(void* user, void* obj);

typedef struct rsx_pcache rsx_pcache;

/* NULL when dir is NULL or empty (the cache off). stamp names the
 * translator build (at most 63 bytes); records with another stamp are
 * ignored. */
rsx_pcache* rsx_pcache_open(const char* dir, const char* stamp,
                            rsx_pcache_build_fn build, rsx_pcache_free_fn free_fn,
                            void* user);
/* Reads every record in dir (oldest first) into the prewarm queue. Returns
 * how many were queued. */
uint32_t rsx_pcache_load(rsx_pcache* c);
/* Starts the workers (threads >= 1). */
void rsx_pcache_start(rsx_pcache* c, uint32_t threads);

enum {
    RSX_PCACHE_MISS = 0,     /* never recorded: build it yourself */
    RSX_PCACHE_READY = 1,    /* prewarmed; the object is returned */
    RSX_PCACHE_WAITED = 2,   /* was building; waited for it; object returned */
    RSX_PCACHE_CLAIMED = 3,  /* queued, or its prewarm failed: build it yourself */
    RSX_PCACHE_BUILDING = 4  /* non-blocking probe: worker is currently building it */
};
/* The prewarmed object for key, handed over to the caller (the cache keeps no
 * reference), or NULL with *how saying why. Never returns NULL while a worker
 * is still building key: it waits. */
void* rsx_pcache_take(rsx_pcache* c, uint64_t key, int* how);
/* Non-blocking variant: returns the object immediately if E_READY, otherwise
 * returns NULL without waiting or claiming the entry (setting *how to
 * RSX_PCACHE_BUILDING if a worker is building it, or RSX_PCACHE_MISS). */
void* rsx_pcache_take_nowait(rsx_pcache* c, uint64_t key, int* how);

/* Writes d's record if this key has none yet (temporary name, renamed).
 * Returns 1 when written. */
int rsx_pcache_record(rsx_pcache* c, const rsx_pcache_desc* d);

typedef struct rsx_pcache_stats {
    uint32_t loaded, rejected, built, failed, done;
    uint32_t ready_hits, waited, claimed, misses, recorded;
    uint64_t prewarm_ns;    /* first worker start to last worker done */
} rsx_pcache_stats;
void rsx_pcache_get_stats(rsx_pcache* c, rsx_pcache_stats* out);
/* Blocks until every queued record is built, claimed or failed. */
void rsx_pcache_wait_idle(rsx_pcache* c);
/* Joins the workers and frees what was never taken. */
void rsx_pcache_close(rsx_pcache* c);

#ifdef __cplusplus
}
#endif
#endif
