/*
 * test_usbd_extra_ldd - cellUsbdRegisterExtraLdd, cellUsbdRegisterExtraLdd2,
 * cellUsbdUnregisterExtraLdd and cellUsbdSetThreadPriority2
 * (libs/hardware/cellUsbd.c).
 *
 * An extra LDD is a driver for one vendor and a product range. Registering it
 * records the name and range (as the lv2 USB daemon does); with no USB device
 * attached, none of its callbacks is ever called. Codes follow RPCS3's lv2
 * sys_usbd_register_extra_ldd / _unregister_extra_ldd: EINVAL, EEXIST, ESRCH;
 * no limit and no range check. Run by tools/test_usbd_extra_ldd.py.
 */

#include "../cellUsbd.c"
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

static int fails = 0;
#define CHECK(c, ...) do { const int ok_ = (c); printf(ok_ ? "[PASS] " : "[FAIL] "); printf(__VA_ARGS__); \
                           printf("\n"); if (!ok_) fails++; } while (0)
#define OPS(ea) ((CellUsbdLddOps*)(uintptr_t)(ea))

/* A guest CellUsbdLddOps at `ea`: the name pointer first (a 4-byte EA), then probe/attach/detach. */
static void ldd(uint32_t ea, uint32_t name_ea, const char* name)
{
    vm_write32(ea, name_ea);
    vm_write32(ea + 4, 0x10000);   /* callbacks: never called with no device */
    vm_write32(ea + 8, 0x10008);
    vm_write32(ea + 12, 0x10010);
    strcpy((char*)vm_base + name_ea, name);
}

#define EINVAL_ 0x80010002u
#define ESRCH_  0x80010005u
#define EEXIST_ 0x80010014u

int main(void)
{
    vm_base = calloc(1, 0x20000);
    ldd(0x1000, 0x1100, "wheel");
    ldd(0x1200, 0x1300, "wheel2");
    ldd(0x1400, 0x1500, "wheel");   /* a second driver with a name already registered */
    /* a name longer than 63 bytes is kept whole */
    char longname[100]; memset(longname, 'L', 99); longname[99] = 0;
    ldd(0x1600, 0x1700, longname);

    CHECK((u32)cellUsbdRegisterExtraLdd(OPS(0x1000), 0x046D, 0xC29A) == EINVAL_,
          "RegisterExtraLdd before cellUsbdInit is EINVAL");
    CHECK((u32)cellUsbdUnregisterExtraLdd(OPS(0x1000)) == EINVAL_, "UnregisterExtraLdd before cellUsbdInit is EINVAL");
    CHECK(cellUsbdInit() == CELL_OK, "cellUsbdInit");
    CHECK(cellUsbdSetThreadPriority2(1000, 1001, 1002) == CELL_OK, "SetThreadPriority2 is CELL_OK");
    CHECK((u32)cellUsbdRegisterExtraLdd(NULL, 0x046D, 0xC29A) == EINVAL_, "RegisterExtraLdd(NULL) is EINVAL");
    CHECK(cellUsbdRegisterExtraLdd(OPS(0x1000), 0x046D, 0xC29A) == CELL_OK, "RegisterExtraLdd registers");
    CHECK(cellUsbdRegisterExtraLdd2(OPS(0x1200), 0x046D, 0xC290, 0xC29F) == CELL_OK,
          "RegisterExtraLdd2 registers a product range");
    CHECK((u32)cellUsbdRegisterExtraLdd2(OPS(0x1200), 0x046D, 0xC2A0, 0xC290) == EEXIST_,
          "RegisterExtraLdd2 again is EEXIST (the range is not checked first)");
    CHECK((u32)cellUsbdRegisterExtraLdd(OPS(0x1400), 0x054C, 0x0001) == EEXIST_,
          "a second LDD with a registered name is EEXIST");
    CHECK(cellUsbdRegisterExtraLdd2(OPS(0x1600), 0x054C, 0x0200, 0x0100) == CELL_OK && s_extra_count == 3 &&
          strlen(s_extra[2].name) == 99, "an inverted range and a 99-byte name register (no range check)");
    /* no limit on their number */
    int all = 1;
    for (int i = 0; i < 40; i++) {
        char nm[16]; snprintf(nm, sizeof nm, "ldd%02d", i);
        ldd(0x2000 + i * 0x40, 0x4000 + i * 0x20, nm);
        all &= cellUsbdRegisterExtraLdd(OPS(0x2000 + i * 0x40), 0x1234, (u16)i) == CELL_OK;
    }
    CHECK(all && s_extra_count == 43, "43 extra LDDs register (%d)", s_extra_count);
    u32 n = 0xFFFF;
    CHECK(cellUsbdGetDeviceList(NULL, 0, (u32*)(uintptr_t)0x1800) == CELL_OK && (n = vm_read32(0x1800)) == 0,
          "no USB device is attached (%u)", n);
    CHECK(cellUsbdUnregisterExtraLdd(OPS(0x1000)) == CELL_OK, "UnregisterExtraLdd");
    CHECK((u32)cellUsbdUnregisterExtraLdd(OPS(0x1000)) == ESRCH_,
          "UnregisterExtraLdd of one not registered is ESRCH");
    CHECK(cellUsbdRegisterExtraLdd(OPS(0x1400), 0x054C, 0x0001) == CELL_OK, "the name is free again");
    cellUsbdEnd();
    CHECK(cellUsbdInit() == CELL_OK && s_extra_count == 0, "cellUsbdEnd drops the registrations");
    CHECK(CELL_USBD_ERROR_TRANSFER != CELL_USBD_ERROR_LDD_ALREADY_REGISTERED, "no two error names share a value");
    if (fails) { printf("%d check(s) failed\n", fails); return 1; }
    puts("test_usbd_extra_ldd: OK");
    return 0;
}
