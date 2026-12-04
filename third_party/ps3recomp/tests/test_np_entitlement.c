/* sceNpManagerGetEntitlementById through the real libs/network/sceNp.c:
 * NOT_INITIALIZED before sceNpInit, INVALID_ARGUMENT for a NULL id, and
 * ID_NOT_FOUND otherwise, as RPCS3 answers. Run by tools/test_np_entitlement.py. */
#include "../libs/network/sceNp.h"
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>

uint8_t* vm_base;
uint32_t ppu_vm_size;
int g_resv_store_active;          /* ppu_memory.h store hooks; none armed here */
uint32_t g_ww_lo, g_ww_hi;
const char* np_psnr_online_id(void) { return "PS3Player"; }   /* np_psnr.c, not linked here */

static int fails;
#define CHECK(c, ...) do { const int ok_ = (c); printf(ok_ ? "[PASS] " : "[FAIL] "); printf(__VA_ARGS__); \
                           printf("\n"); if (!ok_) fails++; } while (0)

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    vm_base = (uint8_t*)mmap(NULL, 0x200000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    const char* id = "GT6DLC00000000001";
    void* ent = (void*)(uintptr_t)0x1000;
    CHECK((uint32_t)sceNpManagerGetEntitlementById(id, ent) == SCE_NP_ERROR_NOT_INITIALIZED, "before sceNpInit: NOT_INITIALIZED");
    CHECK(sceNpInit(0x20000, (void*)(uintptr_t)0x100000) == CELL_OK, "sceNpInit");
    memset(vm_base + 0x1000, 0xAA, 64);
    CHECK((uint32_t)sceNpManagerGetEntitlementById(NULL, ent) == SCE_NP_ERROR_INVALID_ARGUMENT, "a NULL id: INVALID_ARGUMENT");
    CHECK((uint32_t)sceNpManagerGetEntitlementById(id, ent) == SCE_NP_ERROR_ID_NOT_FOUND, "an id: ID_NOT_FOUND (no entitlement offline)");
    CHECK(vm_base[0x1000] == 0xAA && vm_base[0x103F] == 0xAA, "the entitlement record is left untouched");
    if (fails) { printf("%d check(s) failed\n", fails); return 1; }
    puts("test_np_entitlement: OK");
    return 0;
}
