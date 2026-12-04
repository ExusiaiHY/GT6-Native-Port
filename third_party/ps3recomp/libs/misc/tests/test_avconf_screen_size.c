/*
 * test_avconf_screen_size - cellVideoOutGetScreenSize (libs/misc/cellAvconfExt.c).
 *
 * The call reports the screen size of a stereoscopic (3D) display, which the
 * user sets in the system's 3D display settings. With a 2D HDMI display (the
 * 720p/1080p one cellVideoOutGetState reports) none is set: the answer is
 * CELL_VIDEO_OUT_ERROR_VALUE_IS_NOT_SET and the out-parameter is untouched.
 * Behaviour follows RPCS3 (its 3D-disabled path), argument checks included.
 * Run by tools/test_avconf_screen_size.py.
 */

#include "../cellAvconfExt.c"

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
void ps3_hle_register_ctx(uint32_t nid, const char* name, void (*fn)(ppu_context*)) { (void)nid; (void)name; (void)fn; }

static int fails = 0;
#define CHECK(c, ...) do { const int ok_ = (c); printf(ok_ ? "[PASS] " : "[FAIL] "); printf(__VA_ARGS__); \
                           printf("\n"); if (!ok_) fails++; } while (0)

int main(void)
{
    static uint8_t arena[64];
    vm_base = arena;
    memset(arena, 0xAA, sizeof arena);
    float* out = (float*)(uintptr_t)16;   /* a guest address */

    s32 rc = cellVideoOutGetScreenSize(0, out);
    CHECK(rc == (s32)0x8002b228, "primary 2D display: VALUE_IS_NOT_SET (got 0x%08X)", (unsigned)rc);
    int untouched = 1;
    for (int i = 0; i < 64; i++) untouched &= arena[i] == 0xAA;
    CHECK(untouched, "the screen size is not written");
    rc = cellVideoOutGetScreenSize(0, NULL);
    CHECK(rc == (s32)0x8002b222, "NULL screenSize: ILLEGAL_PARAMETER (got 0x%08X)", (unsigned)rc);
    rc = cellVideoOutGetScreenSize(1, out);
    CHECK(rc == (s32)0x8002b225, "secondary video out: UNSUPPORTED_VIDEO_OUT (got 0x%08X)", (unsigned)rc);
    if (fails) { printf("%d check(s) failed\n", fails); return 1; }
    puts("test_avconf_screen_size: OK");
    return 0;
}
