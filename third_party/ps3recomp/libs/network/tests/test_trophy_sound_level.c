/*
 * test_trophy_sound_level - sceNpTrophySetSoundLevel (libs/network/sceNpTrophy.c).
 *
 * Sets the volume of the trophy-unlock sound for a context, 20 to 100. The
 * checks follow RPCS3's order: the level, then the options (none are
 * defined), then initialisation, the context and the handle, each with the
 * SDK's 0x800229xx code (D37). Run by tools/test_trophy_sound_level.py.
 */
#include "../sceNpTrophy.c"
#include <assert.h>
uint8_t* vm_base;
uint32_t ppu_vm_size;
int g_resv_store_active;
uint32_t g_ww_lo, g_ww_hi;
void ppu_resv_break_store(uint64_t ea) { (void)ea; }
void ps3_ww_report_inline(uint32_t a, uint64_t v, int w) { (void)a; (void)v; (void)w; }
int spu_coh_is_reserved(uint32_t a) { (void)a; return 0; }
void spu_coh_notify_write(uint32_t a) { (void)a; }
void spu_lockline_lock(void) {}
void spu_lockline_unlock(void) {}

static int fails = 0;
#define CHECK(c, ...) do { const int ok_ = (c); printf(ok_ ? "[PASS] " : "[FAIL] "); printf(__VA_ARGS__); \
                           printf("\n"); if (!ok_) fails++; } while (0)

int main(void)
{
    vm_base = calloc(1, 65536);
    memcpy(vm_base + 0x100, "NPWR00000", 9);
    CHECK(sceNpTrophySetSoundLevel(1, 1, 50, 0) == (s32)SCE_NP_TROPHY_ERROR_NOT_INITIALIZED,
          "before sceNpTrophyInit: NOT_INITIALIZED");
    assert(sceNpTrophyInit(NULL, 0, 0, 0) == CELL_OK);
    /* Review M-4: an id that is not one plain name never reaches a host path. */
    memcpy(vm_base + 0x140, "../../xx\0", 10);
    CHECK(sceNpTrophyCreateContext((void*)0x200, (void*)0x140, NULL, 0) == (s32)SCE_NP_TROPHY_ERROR_INVALID_NP_COMM_ID,
          "commId \"../../xx\": INVALID_NP_COMM_ID");
    memcpy(vm_base + 0x140, "NPWR/0000\0", 10);
    CHECK(sceNpTrophyCreateContext((void*)0x200, (void*)0x140, NULL, 0) == (s32)SCE_NP_TROPHY_ERROR_INVALID_NP_COMM_ID,
          "commId with a '/': INVALID_NP_COMM_ID");
    memset(vm_base + 0x140, 0, 10);
    CHECK(sceNpTrophyCreateContext((void*)0x200, (void*)0x140, NULL, 0) == (s32)SCE_NP_TROPHY_ERROR_INVALID_NP_COMM_ID,
          "an empty commId: INVALID_NP_COMM_ID");
    assert(sceNpTrophyCreateContext((void*)0x200, (void*)0x100, NULL, 0) == CELL_OK);
    assert(sceNpTrophyCreateHandle((void*)0x204) == CELL_OK);
    const u32 ctx = vm_read32(0x200), h = vm_read32(0x204);
    CHECK(sceNpTrophySetSoundLevel(ctx, h, 19, 0) == (s32)SCE_NP_TROPHY_ERROR_INVALID_ARGUMENT, "level 19: INVALID_ARGUMENT");
    CHECK(sceNpTrophySetSoundLevel(ctx, h, 101, 0) == (s32)SCE_NP_TROPHY_ERROR_INVALID_ARGUMENT, "level 101: INVALID_ARGUMENT");
    CHECK(sceNpTrophySetSoundLevel(ctx, h, 50, 1) == (s32)SCE_NP_TROPHY_ERROR_NOT_SUPPORTED, "options: NOT_SUPPORTED");
    CHECK(sceNpTrophySetSoundLevel(ctx + 1, h, 50, 0) == (s32)SCE_NP_TROPHY_ERROR_UNKNOWN_CONTEXT,
          "a context not open: UNKNOWN_CONTEXT");
    CHECK(sceNpTrophySetSoundLevel(ctx, h + 1, 50, 0) == (s32)SCE_NP_TROPHY_ERROR_UNKNOWN_HANDLE,
          "a handle not open: UNKNOWN_HANDLE");
    CHECK(sceNpTrophySetSoundLevel(0, h, 50, 0) == (s32)SCE_NP_TROPHY_ERROR_INVALID_ARGUMENT &&
          sceNpTrophySetSoundLevel(ctx, 0x7FFFFFFF, 50, 0) == (s32)SCE_NP_TROPHY_ERROR_INVALID_ARGUMENT,
          "an id out of range: INVALID_ARGUMENT");
    CHECK(SCE_NP_TROPHY_ERROR_INVALID_ARGUMENT == 0x80022906u && SCE_NP_TROPHY_ERROR_NOT_INITIALIZED == 0x80022902u &&
          SCE_NP_TROPHY_ERROR_UNKNOWN_CONTEXT == 0x8002290au && SCE_NP_TROPHY_ERROR_UNKNOWN_HANDLE == 0x80022911u,
          "the codes are the SDK's");
    CHECK(sceNpTrophySetSoundLevel(ctx, h, 20, 0) == CELL_OK && sceNpTrophySetSoundLevel(ctx, h, 100, 0) == CELL_OK,
          "levels 20 and 100 are CELL_OK");
    if (fails) { printf("%d check(s) failed\n", fails); return 1; }
    puts("test_trophy_sound_level: OK");
    return 0;
}
