/* cellAudio's null host output (PS3_AUDIO_OUT=null), through the real
 * libs/audio/cellAudio.c. Run by tools/test_audio_null_output.py.
 *  - Init opens no host audio device: SDL's audio subsystem is never started.
 *  - The mixing thread still consumes blocks at the console's rate, 256
 *    samples at 48 kHz (187.5 blocks a second): the per-block notify events
 *    and a running port's read index both advance at that rate.
 *  - A port's PCM is consumed (the block is cleared after it is read). */
#include "../libs/audio/cellAudio.h"
#include "../runtime/memory/vm.h"
#include "../runtime/ppu/ppu_memory.h"
#include <SDL2/SDL.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <pthread.h>
#include <time.h>
#include <unistd.h>

uint8_t* vm_base;
uint32_t ppu_vm_size;
int g_resv_store_active;
uint32_t g_ww_lo, g_ww_hi;
uint32_t ppu_hle_inject_base;
void ppu_resv_break_store(uint64_t a) { (void)a; }

/* The event-queue calls cellAudio makes: one queue, every push counted. */
static volatile unsigned long g_pushes;
int sys_event_queue_push_by_id(uint32_t q, uint64_t s, uint64_t d1, uint64_t d2, uint64_t d3)
{ (void)q; (void)s; (void)d1; (void)d2; (void)d3; __atomic_add_fetch(&g_pushes, 1, __ATOMIC_RELAXED); return 0; }
uint32_t sys_event_find_queue_by_key(uint64_t k) { (void)k; return 7; }
uint32_t sys_event_queue_create_direct(uint64_t k, int32_t n) { (void)k; (void)n; return 7; }

static int fails;
#define CHECK(c, ...) do { const int ok_ = (c); printf(ok_ ? "[PASS] " : "[FAIL] "); printf(__VA_ARGS__); \
                           printf("\n"); if (!ok_) fails++; } while (0)

static double now_s(void)
{
    struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    if (vm_init() != CELL_OK) { printf("[FAIL] vm_init\n"); return 1; }
    vm_commit(0x10000, 0x10000);

    CHECK(cellAudioInit() == CELL_OK, "cellAudioInit with PS3_AUDIO_OUT=null");
    CHECK(SDL_WasInit(SDL_INIT_AUDIO) == 0, "no host audio device opened (SDL audio not started)");

    /* Notify queue (id at 0x10000, key at 0x10008) and one 2-channel 8-block port. */
    CHECK(cellAudioCreateNotifyEventQueue((u32*)(uintptr_t)0x10000, (u64*)(uintptr_t)0x10008)
          == CELL_OK, "notify queue created");
    vm_write64(0x10100, CELL_AUDIO_PORT_2CH);
    vm_write64(0x10108, CELL_AUDIO_BLOCK_8);
    vm_write64(0x10110, 0); vm_write64(0x10118, 0);
    CHECK(cellAudioPortOpen((const CellAudioPortParam*)(uintptr_t)0x10100,
                            (u32*)(uintptr_t)0x10200) == CELL_OK, "port opened");
    const u32 port = vm_read32(0x10200);
    float* pcm = (float*)(vm_base + VM_AUDIO_BASE + port * VM_AUDIO_PORT_SIZE);
    for (int i = 0; i < CELL_AUDIO_BLOCK_SAMPLES * 2 * 8; i++) pcm[i] = 0.5f;
    CHECK(cellAudioPortStart(port) == CELL_OK, "port started");

    /* Measure over 2 s, after a short settle. */
    usleep(100000);
    const unsigned long p0 = g_pushes;
    const double t0 = now_s();
    usleep(2000000);
    const unsigned long p1 = g_pushes;
    const double t1 = now_s();
    const double rate = (double)(p1 - p0) / (t1 - t0);
    CHECK(rate > 187.5 * 0.97 && rate < 187.5 * 1.03,
          "blocks consumed at %.1f/s (console 187.5/s, within 3%%)", rate);

    int cleared = 1;
    for (int i = 0; i < CELL_AUDIO_BLOCK_SAMPLES * 2 * 8; i++) if (pcm[i] != 0.0f) { cleared = 0; break; }
    CHECK(cleared, "the port's PCM was consumed (every block cleared)");
    CHECK(SDL_WasInit(SDL_INIT_AUDIO) == 0, "still no host audio device after mixing");

    CHECK(cellAudioPortStop(port) == CELL_OK, "port stopped");
    CHECK(cellAudioQuit() == CELL_OK, "cellAudioQuit");
    printf(fails ? "FAILED: %d\n" : "all passed\n", fails);
    return fails ? 1 : 0;
}
