/* Actual cellKbRead / cellKbGetConfiguration over big-endian guest memory.
 * Run by tools/test_kb_read.py, which also checks the two names hash to the
 * NIDs titles import. */
#include "../cellKb.c"
#include <assert.h>

static uint8_t mem[0x1000];
void vm_write8 (unsigned long long a, unsigned char  v) { mem[a] = v; }
void vm_write16(unsigned long long a, unsigned short v) { mem[a] = (uint8_t)(v >> 8); mem[a + 1] = (uint8_t)v; }
void vm_write32(unsigned long long a, unsigned int   v) { for (int i = 0; i < 4; i++) mem[a + i] = (uint8_t)(v >> (24 - 8 * i)); }
static uint32_t rd32(uint32_t a) { return (uint32_t)mem[a] << 24 | mem[a + 1] << 16 | mem[a + 2] << 8 | mem[a + 3]; }
static uint16_t rd16(uint32_t a) { return (uint16_t)(mem[a] << 8 | mem[a + 1]); }

static int fails = 0;
#define CHECK(c, ...) do { const int ok_ = (c); printf(ok_ ? "[PASS] " : "[FAIL] "); printf(__VA_ARGS__); printf("\n"); if (!ok_) fails++; } while (0)
#define GUEST(t, ea) ((t*)(uintptr_t)(ea))

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    CHECK(cellKbRead(0, GUEST(CellKbData, 0x100)) == (s32)CELL_KB_ERROR_UNINITIALIZED,
          "cellKbRead before cellKbInit is UNINITIALIZED");
    CHECK(cellKbGetConfiguration(0, GUEST(CellKbConfig, 0x200)) == (s32)CELL_KB_ERROR_UNINITIALIZED,
          "cellKbGetConfiguration before cellKbInit is UNINITIALIZED");
    assert(cellKbInit(2) == CELL_OK);
    assert(cellKbSetReadMode(0, CELL_KB_RMODE_PACKET) == CELL_OK);
    assert(cellKbSetCodeType(0, CELL_KB_CODETYPE_RAW) == CELL_OK);

    memset(mem, 0xAA, sizeof mem);
    cellKb_keyEvent(0, CELL_KEYC_A, 1);
    CHECK(cellKbRead(0, GUEST(CellKbData, 0x100)) == CELL_OK, "cellKbRead on the connected keyboard is CELL_OK");
    CHECK(rd32(0x108) == 1 && rd16(0x10C) == CELL_KEYC_A, "it writes len 1 and the key (len %u, key 0x%X)",
          rd32(0x108), rd16(0x10C));
    CHECK(cellKbRead(0, GUEST(CellKbData, 0x100)) == CELL_OK && rd32(0x108) == 0,
          "a second read has len 0 (the packet was consumed)");
    CHECK(cellKbRead(1, GUEST(CellKbData, 0x100)) == (s32)CELL_KB_ERROR_NO_DEVICE,
          "cellKbRead on an empty port is NO_DEVICE");

    memset(mem, 0xAA, sizeof mem);
    CHECK(cellKbGetConfiguration(0, GUEST(CellKbConfig, 0x200)) == CELL_OK, "cellKbGetConfiguration is CELL_OK");
    CHECK(rd32(0x200) == CELL_KB_MAPPING_101 && rd32(0x204) == CELL_KB_RMODE_PACKET &&
          rd32(0x208) == CELL_KB_CODETYPE_RAW, "it reports layout 101, the read mode and code type set");
    CHECK(rd32(0x20C) == 0xAAAAAAAAu, "and writes nothing past the 12-byte CellKbConfig");
    CHECK(cellKbGetConfiguration(1, GUEST(CellKbConfig, 0x200)) == (s32)CELL_KB_ERROR_NO_DEVICE,
          "an empty port is NO_DEVICE");
    CHECK(cellKbGetConfiguration(CELL_KB_MAX_KEYBOARDS, GUEST(CellKbConfig, 0x200)) == (s32)CELL_KB_ERROR_INVALID_PARAMETER,
          "a port out of range is INVALID_PARAMETER");
    CHECK(cellKbGetConfiguration(0, NULL) == (s32)CELL_KB_ERROR_INVALID_PARAMETER,
          "a null config on a connected port is INVALID_PARAMETER");
    printf("%s (%d failed)\n", fails ? "FAIL" : "PASS", fails);
    return fails ? 1 : 0;
}
