/* cellNetCtlGetState offline through the real libs/network/cellNetCtl.c:
 * NOT_INITIALIZED before Init, then CELL_OK with state Disconnected, as the
 * SDK and RPCS3 answer; PS3_NETCTL_OFFLINE_FAIL=1 keeps the old failing
 * answer. Run by tools/test_netctl_getstate.py. */
#include "../libs/network/cellNetCtl.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

uint8_t* vm_base;
uint32_t ppu_vm_size;
int g_resv_store_active;          /* ppu_memory.h store hooks; none armed here */
uint32_t g_ww_lo, g_ww_hi;

static int fails;
#define CHECK(c, ...) do { const int ok_ = (c); printf(ok_ ? "[PASS] " : "[FAIL] "); printf(__VA_ARGS__); \
                           printf("\n"); if (!ok_) fails++; } while (0)

static uint32_t rd32(uint32_t a)
{
    const uint8_t* p = vm_base + a;
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

int main(int argc, char** argv)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    vm_base = (uint8_t*)mmap(NULL, 0x100000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    s32* state = (s32*)(uintptr_t)0x1000;   /* a guest address, as the HLE adapter passes it */
    const int legacy = argc > 1 && strcmp(argv[1], "legacy") == 0;

    CHECK((uint32_t)cellNetCtlGetState(state) == CELL_NET_CTL_ERROR_NOT_INITIALIZED, "before Init: NOT_INITIALIZED");
    CHECK(cellNetCtlInit() == CELL_OK, "Init");
    memset(vm_base + 0x1000, 0xAA, 4);
    s32 rc = cellNetCtlGetState(state);
    if (legacy)
        CHECK((uint32_t)rc == CELL_NET_CTL_ERROR_NOT_INITIALIZED, "PS3_NETCTL_OFFLINE_FAIL=1: still NOT_INITIALIZED after Init");
    else
        CHECK(rc == CELL_OK, "after Init, offline: CELL_OK (0x%08X)", (uint32_t)rc);
    CHECK(rd32(0x1000) == CELL_NET_CTL_STATE_Disconnected, "state is Disconnected (%u)", rd32(0x1000));
    CHECK((uint32_t)cellNetCtlGetState(NULL) == CELL_NET_CTL_ERROR_INVALID_ADDR, "a NULL state is INVALID_ADDR");
    cellNetCtlTerm();
    CHECK((uint32_t)cellNetCtlGetState(state) == CELL_NET_CTL_ERROR_NOT_INITIALIZED, "after Term: NOT_INITIALIZED");

    if (fails) { printf("%d check(s) failed\n", fails); return 1; }
    puts(legacy ? "test_netctl_getstate (legacy): OK" : "test_netctl_getstate: OK");
    return 0;
}
