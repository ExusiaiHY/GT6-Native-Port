/*
 * ps3recomp - cellKey2char HLE
 *
 * Keyboard key code to character conversion, with the SDK's API: the title
 * owns a 128-byte handle buffer and passes its address to every call.
 */
#ifndef PS3RECOMP_CELL_KEY2CHAR_H
#define PS3RECOMP_CELL_KEY2CHAR_H

#include "ps3emu/ps3types.h"
#include "ps3emu/error_codes.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Error codes (the SDK's, as RPCS3 lists them) */
#define CELL_K2C_ERROR_FATAL               0x80121301
#define CELL_K2C_ERROR_INVALID_HANDLE      0x80121302
#define CELL_K2C_ERROR_INVALID_PARAMETER   0x80121303
#define CELL_K2C_ERROR_ALREADY_INITIALIZED 0x80121304
#define CELL_K2C_ERROR_UNINITIALIZED       0x80121305
#define CELL_K2C_ERROR_OTHER               0x80121306

/* Modes */
#define CELL_KEY2CHAR_MODE_ENGLISH 0
#define CELL_KEY2CHAR_MODE_NATIVE  1
#define CELL_KEY2CHAR_MODE_NATIVE2 2

/* Keyboard arrangements: CELL_KB_MAPPING_101 (0) .. CELL_KB_MAPPING_TURKISH_TURKEY (24) */
#define CELL_K2C_MAPPING_FIRST 0
#define CELL_K2C_MAPPING_LAST  24

#define SCE_KEY2CHAR_HANDLE_SIZE 128

/* Every pointer is a guest address. The handle is the title's 128-byte buffer. */
s32 cellKey2CharOpen(u32 handle);
s32 cellKey2CharClose(u32 handle);
s32 cellKey2CharGetChar(u32 handle, u32 kdata, u32 charCode, u32 charNum, u32 processed);
s32 cellKey2CharSetMode(u32 handle, s32 mode);
s32 cellKey2CharSetArrangement(u32 handle, s32 arrange);

#ifdef __cplusplus
}
#endif

#endif /* PS3RECOMP_CELL_KEY2CHAR_H */
