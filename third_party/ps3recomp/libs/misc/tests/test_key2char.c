/*
 * test_key2char - cellKey2char (libs/misc/cellKey2char.c) with the SDK's API.
 *
 * The handle is the title's 128-byte buffer. Open(handle) used to be read as
 * Open(arrangement, handle*), writing an index through the title's second
 * register. Checks the SDK names hash to the NIDs a title imports, that Open
 * writes only inside the handle buffer, and RPCS3's argument answers.
 * Run by tools/test_key2char.py.
 */
#include "../cellKey2char.c"

uint8_t* vm_base;
int g_resv_store_active = 0;
uint32_t g_ww_lo = 0, g_ww_hi = 0;
void ppu_resv_break_store(uint64_t ea) { (void)ea; }
int  spu_coh_is_reserved(uint32_t addr) { (void)addr; return 0; }
void spu_lockline_lock(void) {}
void spu_lockline_unlock(void) {}
void spu_coh_notify_write(uint32_t addr) { (void)addr; }
void ps3_ww_report_inline(uint32_t addr, uint64_t val, int width) { (void)addr; (void)val; (void)width; }

static int fails = 0;
#define CHECK(c, ...) do { const int ok_ = (c); printf(ok_ ? "[PASS] " : "[FAIL] "); printf(__VA_ARGS__); \
                           printf("\n"); if (!ok_) fails++; } while (0)

int main(void)
{
    static uint8_t mem[1 << 16], before[1 << 16];
    vm_base = mem;
    const u32 h = 0x1000;
    memcpy(before, mem, sizeof mem);
    CHECK(cellKey2CharOpen(h) == CELL_OK, "Open");
    int outside = 0;
    for (u32 i = 0; i < sizeof mem; i++)
        if (mem[i] != before[i] && (i < h || i >= h + SCE_KEY2CHAR_HANDLE_SIZE)) outside++;
    CHECK(outside == 0, "Open writes only inside the 128-byte handle buffer");
    CHECK(cellKey2CharOpen(h) == (s32)CELL_K2C_ERROR_ALREADY_INITIALIZED, "a second Open is ALREADY_INITIALIZED");
    CHECK(cellKey2CharOpen(0) == (s32)CELL_K2C_ERROR_INVALID_HANDLE, "Open(NULL) is INVALID_HANDLE");
    CHECK(cellKey2CharSetArrangement(h, 9) == CELL_OK && mem[h + 1] == 9, "SetArrangement keeps the arrangement");
    CHECK(cellKey2CharSetArrangement(h, 25) == (s32)CELL_K2C_ERROR_INVALID_PARAMETER, "arrangement 25 is INVALID_PARAMETER");
    CHECK(cellKey2CharSetArrangement(h, -1) == (s32)CELL_K2C_ERROR_INVALID_PARAMETER, "arrangement -1 is INVALID_PARAMETER");
    CHECK(cellKey2CharSetMode(h, CELL_KEY2CHAR_MODE_NATIVE) == CELL_OK, "SetMode NATIVE");
    CHECK(cellKey2CharSetMode(h, 3) == (s32)CELL_K2C_ERROR_INVALID_PARAMETER, "mode 3 is INVALID_PARAMETER");
    /* kdata at 0x2000: led 0, mkey 0, keycode 0x04 ('a') */
    vm_write16(0x2008, 0x04);
    vm_write32(0x3000, 0xEEEEEEEE); mem[0x3010] = 0xEE;
    CHECK(cellKey2CharGetChar(h, 0x2000, 0x3100, 0x3000, 0x3010) == CELL_OK && vm_read32(0x3000) == 0 &&
          mem[0x3010] == 0, "GetChar converts nothing (no keyboard): charNum 0, processed false");
    vm_write16(0x2008, 0);
    CHECK(cellKey2CharGetChar(h, 0x2000, 0x3100, 0x3000, 0x3010) == (s32)CELL_K2C_ERROR_INVALID_PARAMETER,
          "GetChar of key code 0 is INVALID_PARAMETER");
    CHECK(cellKey2CharClose(h) == CELL_OK, "Close");
    CHECK(cellKey2CharClose(h) == (s32)CELL_K2C_ERROR_UNINITIALIZED, "Close after Close is UNINITIALIZED");
    CHECK(cellKey2CharSetMode(h, 0) == (s32)CELL_K2C_ERROR_UNINITIALIZED, "SetMode after Close is UNINITIALIZED");
    CHECK(cellKey2CharSetArrangement(0, 0) == (s32)CELL_K2C_ERROR_INVALID_HANDLE, "SetArrangement(NULL) is INVALID_HANDLE");
    printf("%s (%d failed)\n", fails ? "FAIL" : "PASS", fails);
    return fails ? 1 : 0;
}
