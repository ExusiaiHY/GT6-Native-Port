/*
 * test_music2 - the cellMusic*2 calls (libs/misc/cellMusic.c).
 *
 * The music player plays the user's own music over a title. Every result
 * reaches the title's callback, cb(event, param, userData), on its next
 * cellSysutilCheckCallback. No music library is available here, so a content
 * selection is cancelled, a selection context is refused and playback stays
 * stopped. Behaviour and error codes follow RPCS3 (with no music chosen).
 * Run by tools/test_music2.py.
 */
#include "../cellMusic.c"
#include <assert.h>
#include <stdlib.h>

/* ppu_memory.h hooks the runtime supplies; inert here. */
uint8_t* vm_base;
int g_resv_store_active = 0;
uint32_t g_ww_lo = 0, g_ww_hi = 0;
void ppu_resv_break_store(uint64_t ea) { (void)ea; }
int  spu_coh_is_reserved(uint32_t addr) { (void)addr; return 0; }
void spu_lockline_lock(void) {}
void spu_lockline_unlock(void) {}
void spu_coh_notify_write(uint32_t addr) { (void)addr; }
void ps3_ww_report_inline(uint32_t addr, uint64_t val, int width) { (void)addr; (void)val; (void)width; }

/* The sysutil queue: record what would reach the title's callback. */
static u32 q_opd[16];
static u64 q_args[16][3];
static int q_n;
s32 cellSysutilQueueGuestCallbackArgs(u32 opd, const u64 args[8])
{
    q_opd[q_n] = opd; q_args[q_n][0] = args[0]; q_args[q_n][1] = args[1]; q_args[q_n][2] = args[2];
    q_n++;
    return CELL_OK;
}

static int fails = 0;
#define CHECK(c, ...) do { const int ok_ = (c); printf(ok_ ? "[PASS] " : "[FAIL] "); printf(__VA_ARGS__); \
                           printf("\n"); if (!ok_) fails++; } while (0)
#define CB   0x5000u
#define UD   0x6000u
#define OUT  0x100u
#define CTX  0x1000u

static int event_is(int i, u32 ev, u32 param)
{
    return i < q_n && q_opd[i] == CB && q_args[i][0] == ev && (u32)q_args[i][1] == param && q_args[i][2] == UD;
}

int main(void)
{
    vm_base = calloc(1, 0x10000);
    CHECK((u32)cellMusicSetVolume2() == 0x8002c1ffu, "SetVolume2 before Initialize2 is GENERIC");
    CHECK((u32)cellMusicInitialize2(1, 100, (void*)(uintptr_t)CB, (void*)(uintptr_t)UD) == 0x8002c102u,
          "Initialize2: a mode other than NORMAL is PARAM");
    CHECK((u32)cellMusicInitialize2(0, 15, (void*)(uintptr_t)CB, (void*)(uintptr_t)UD) == 0x8002c102u,
          "Initialize2: an SPU priority under 16 is PARAM");
    CHECK((u32)cellMusicInitialize2(0, 100, NULL, (void*)(uintptr_t)UD) == 0x8002c102u,
          "Initialize2: no callback is PARAM");
    CHECK(cellMusicInitialize2(0, 100, (void*)(uintptr_t)CB, (void*)(uintptr_t)UD) == CELL_OK && q_n == 1 &&
          event_is(0, 1, CELL_OK), "Initialize2 succeeds and reports INITIALIZE_RESULT, CELL_OK");

    vm_write32(OUT, 0xDEAD);
    CHECK(cellMusicGetPlaybackStatus2((s32*)(uintptr_t)OUT) == CELL_OK && vm_read32(OUT) == 0,
          "GetPlaybackStatus2: stopped");
    CHECK((u32)cellMusicGetPlaybackStatus2(NULL) == 0x8002c102u, "GetPlaybackStatus2(NULL) is PARAM");
    CHECK(cellMusicSetVolume2() == CELL_OK && event_is(1, 5, CELL_OK), "SetVolume2 reports SET_VOLUME_RESULT");

    CHECK(cellMusicSelectContents2() == CELL_OK && event_is(2, 3, 1),
          "SelectContents2: no music to choose from, SELECT_CONTENTS_RESULT CANCELED");
    CHECK((u32)cellMusicGetSelectionContext2((void*)(uintptr_t)CTX) == 0x8002c104u,
          "GetSelectionContext2 with nothing selected is NO_ACTIVE_CONTENT");
    CHECK((u32)cellMusicGetSelectionContext2(NULL) == 0x8002c102u, "GetSelectionContext2(NULL) is PARAM");
    CHECK(cellMusicSetSelectionContext2((void*)(uintptr_t)CTX) == CELL_OK && event_is(3, 6, 0x8002c106u),
          "SetSelectionContext2 reports INVALID_CONTEXT (no such music here)");
    CHECK((u32)cellMusicSetSelectionContext2(NULL) == 0x8002c102u, "SetSelectionContext2(NULL) is PARAM");

    CHECK((u32)cellMusicSetPlaybackCommand2(7, NULL) == 0x8002c102u, "SetPlaybackCommand2: an unknown command is PARAM");
    CHECK((u32)cellMusicSetPlaybackCommand2(1, NULL) == 0x8002c1ffu && event_is(4, 4, 0x8002c1ffu),
          "SetPlaybackCommand2 PLAY with nothing selected fails, and says so (GENERIC)");
    vm_write32(OUT, 0xDEAD);
    CHECK(cellMusicGetPlaybackStatus2((s32*)(uintptr_t)OUT) == CELL_OK && vm_read32(OUT) == 0, "still stopped");

    CHECK(cellMusicFinalize2() == CELL_OK && event_is(5, 2, CELL_OK), "Finalize2 reports FINALIZE_RESULT");
    CHECK((u32)cellMusicSetVolume2() == 0x8002c1ffu, "after Finalize2 the player is not initialised");
    if (fails) { printf("%d check(s) failed\n", fails); return 1; }
    puts("test_music2: OK");
    return 0;
}
