/*
 * ps3recomp - cellKey2char HLE implementation
 *
 * The SDK's API: cellKey2CharOpen(handle), Close(handle), GetChar(handle,
 * kdata, charCode, charNum, processed), SetMode(handle, mode) and
 * SetArrangement(handle, arrange), where handle is the guest address of the
 * title's 128-byte handle buffer. The module used to declare invented
 * signatures (Open(arrangement, handle*), a u32 index as the handle), so a
 * title's Open(handle) was read with its second register as the out-pointer
 * and a small index was written through whatever that register held.
 *
 * Behaviour follows RPCS3's cellKey2char (behaviour only; no RPCS3 code):
 * NULL handle INVALID_HANDLE; byte 8 of the buffer is the open flag
 * (ALREADY_INITIALIZED, UNINITIALIZED); byte 0 == 255 is OTHER; the mode must
 * be at most NATIVE2 and the arrangement 0..24 (INVALID_PARAMETER). Where
 * RPCS3 leaves a TODO this module does the plain thing: Open sets the flag
 * (RPCS3 sets nothing, so every later call there answers UNINITIALIZED), Close
 * clears it, SetArrangement keeps the arrangement in byte 1, and GetChar
 * converts nothing (*charNum 0, *processed false), because no keyboard is
 * attached (cellKb reports none).
 */
#include "cellKey2char.h"
#include <stdio.h>
#include <string.h>
#include "../../runtime/ppu/ppu_memory.h"

#define K2C_OPEN_BYTE  8
#define K2C_MAP_BYTE   1

static s32 k2c_check(u32 handle)
{
    if (!handle) return (s32)CELL_K2C_ERROR_INVALID_HANDLE;
    if (vm_read8(handle + K2C_OPEN_BYTE) == 0) return (s32)CELL_K2C_ERROR_UNINITIALIZED;
    return CELL_OK;
}

s32 cellKey2CharOpen(u32 handle)
{
    printf("[cellKey2char] Open(handle=0x%08X)\n", handle);
    if (!handle) return (s32)CELL_K2C_ERROR_INVALID_HANDLE;
    if (vm_read8(handle + K2C_OPEN_BYTE) != 0) return (s32)CELL_K2C_ERROR_ALREADY_INITIALIZED;
    vm_write8(handle + K2C_OPEN_BYTE, 1);
    return CELL_OK;
}

s32 cellKey2CharClose(u32 handle)
{
    const s32 rc = k2c_check(handle);
    if (rc != CELL_OK) return rc;
    vm_write8(handle + K2C_OPEN_BYTE, 0);
    return CELL_OK;
}

s32 cellKey2CharGetChar(u32 handle, u32 kdata, u32 charCode, u32 charNum, u32 processed)
{
    const s32 rc = k2c_check(handle);
    if (rc != CELL_OK) return rc;
    /* kdata = {u32 led, u32 mkey, u16 keycode} */
    if (!charCode || !kdata || vm_read16(kdata + 8) == 0)
        return (s32)CELL_K2C_ERROR_INVALID_PARAMETER;
    if (charNum) vm_write32(charNum, 0);
    if (processed) vm_write8(processed, 0);
    return CELL_OK;
}

s32 cellKey2CharSetMode(u32 handle, s32 mode)
{
    const s32 rc = k2c_check(handle);
    if (rc != CELL_OK) return rc;
    if (mode > CELL_KEY2CHAR_MODE_NATIVE2) return (s32)CELL_K2C_ERROR_INVALID_PARAMETER;
    if (vm_read8(handle) == 255) return (s32)CELL_K2C_ERROR_OTHER;
    return CELL_OK;
}

s32 cellKey2CharSetArrangement(u32 handle, s32 arrange)
{
    const s32 rc = k2c_check(handle);
    if (rc != CELL_OK) return rc;
    if (arrange < CELL_K2C_MAPPING_FIRST || arrange > CELL_K2C_MAPPING_LAST)
        return (s32)CELL_K2C_ERROR_INVALID_PARAMETER;
    vm_write8(handle + K2C_MAP_BYTE, (uint8_t)arrange);
    return CELL_OK;
}
