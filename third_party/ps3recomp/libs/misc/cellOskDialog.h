/*
 * ps3recomp - cellOskDialog HLE
 *
 * On-screen keyboard dialog: load/unload, get input text.
 */

#ifndef PS3RECOMP_CELL_OSK_DIALOG_H
#define PS3RECOMP_CELL_OSK_DIALOG_H

#include "ps3emu/ps3types.h"
#include "ps3emu/error_codes.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---------------------------------------------------------------------------
 * Error codes and system events (the SDK's values)
 * -----------------------------------------------------------------------*/

#define CELL_OSKDIALOG_ERROR_IME_ALREADY_IN_USE 0x8002B501
#define CELL_OSKDIALOG_ERROR_GET_SIZE_ERROR     0x8002B502
#define CELL_OSKDIALOG_ERROR_UNKNOWN            0x8002B503
#define CELL_OSKDIALOG_ERROR_PARAM              0x8002B504
#ifndef CELL_SYSUTIL_ERROR_BUSY
#define CELL_SYSUTIL_ERROR_BUSY                 0x8002B105
#endif
#ifndef CELL_MSGDIALOG_ERROR_DIALOG_NOT_OPENED
#define CELL_MSGDIALOG_ERROR_DIALOG_NOT_OPENED  0x8002B302
#endif

#define CELL_SYSUTIL_OSKDIALOG_LOADED               0x0502
#define CELL_SYSUTIL_OSKDIALOG_FINISHED             0x0503
#define CELL_SYSUTIL_OSKDIALOG_UNLOADED             0x0504
#define CELL_SYSUTIL_OSKDIALOG_INPUT_ENTERED        0x0505
#define CELL_SYSUTIL_OSKDIALOG_INPUT_CANCELED       0x0506
#define CELL_SYSUTIL_OSKDIALOG_INPUT_DEVICE_CHANGED 0x0507
#define CELL_SYSUTIL_OSKDIALOG_DISPLAY_CHANGED      0x0508

#define CELL_OSKDIALOG_INPUT_FIELD_RESULT_OK            0
#define CELL_OSKDIALOG_INPUT_FIELD_RESULT_CANCELED      1
#define CELL_OSKDIALOG_INPUT_FIELD_RESULT_ABORT         2
#define CELL_OSKDIALOG_INPUT_FIELD_RESULT_NO_INPUT_TEXT 3

#define CELL_OSKDIALOG_INITIAL_PANEL_LAYOUT_SYSTEM  0
#define CELL_OSKDIALOG_INITIAL_PANEL_LAYOUT_10KEY   1
#define CELL_OSKDIALOG_INITIAL_PANEL_LAYOUT_FULLKEY 2
#define CELL_OSKDIALOG_10KEY_PANEL                  0x00000001
#define CELL_OSKDIALOG_FULLKEY_PANEL                0x00000002
#define CELL_OSKDIALOG_INPUT_DEVICE_PAD             0
#define CELL_OSKDIALOG_INPUT_DEVICE_KEYBOARD        1
#define CELL_OSKDIALOG_TYPE_SEPARATE_SINGLELINE_TEXT_WINDOW 4
#define CELL_OSKDIALOG_STRING_SIZE                  512
#define CELL_OSKDIALOG_SCALE_MIN                    0.80f
#define CELL_OSKDIALOG_SCALE_MAX                    1.05f

/* ---------------------------------------------------------------------------
 * Layout modes
 * -----------------------------------------------------------------------*/
#define CELL_OSK_PANEL_MODE_DEFAULT             0
#define CELL_OSK_PANEL_MODE_DEFAULT_NO_JP       1
#define CELL_OSK_PANEL_MODE_ALPHABET_FULL       2
#define CELL_OSK_PANEL_MODE_NUMERAL_FULL        3
#define CELL_OSK_PANEL_MODE_NUMERAL             4
#define CELL_OSK_PANEL_MODE_URL                 5
#define CELL_OSK_PANEL_MODE_EMAIL               6
#define CELL_OSK_PANEL_MODE_PASSWORD            7

/* ---------------------------------------------------------------------------
 * Continuous mode
 * -----------------------------------------------------------------------*/
#define CELL_OSK_CONTINUOUS_MODE_NONE           0
#define CELL_OSK_CONTINUOUS_MODE_SEND           1
#define CELL_OSK_CONTINUOUS_MODE_NEWLINE        2

/* ---------------------------------------------------------------------------
 * Max sizes
 * -----------------------------------------------------------------------*/
#define CELL_OSK_MAX_TEXT_LENGTH                 512
#define CELL_OSK_MAX_TITLE_LENGTH               64

/* ---------------------------------------------------------------------------
 * Structures
 * -----------------------------------------------------------------------*/

/* UTF-16LE character (PS3 uses big-endian u16, but for HLE we use host) */
typedef u16 CellOskDialogChar;

typedef struct CellOskDialogInputFieldInfo {
    CellOskDialogChar*  message;        /* prompt text (UTF-16) */
    CellOskDialogChar*  init_text;      /* initial text (UTF-16) */
    u32                 limit_length;   /* max input chars */
} CellOskDialogInputFieldInfo;

typedef struct CellOskDialogCallbackReturnParam {
    s32                 result;         /* CELL_OSK_DIALOG_INPUT_FIELD_RESULT_* */
    u32                 numCharsResultString;
    CellOskDialogChar*  pResultString;
} CellOskDialogCallbackReturnParam;

typedef struct CellOskDialogPoint {
    float x;
    float y;
} CellOskDialogPoint;

typedef struct CellOskDialogParam {
    u32                 allowOskPanelFlg;
    u32                 firstViewPanel;
    CellOskDialogPoint  controlPoint;
    s32                 prohibitFlgs;
} CellOskDialogParam;

/* ---------------------------------------------------------------------------
 * Functions
 * -----------------------------------------------------------------------*/

s32 cellOskDialogLoadAsync(u32 container, const CellOskDialogParam* dialogParam,
                           const CellOskDialogInputFieldInfo* inputFieldInfo);
s32 cellOskDialogLoadAsyncExt(void);
s32 cellOskDialogUnloadAsync(CellOskDialogCallbackReturnParam* OutputInfo);
s32 cellOskDialogGetInputText(CellOskDialogCallbackReturnParam* OutputInfo);
s32 cellOskDialogGetSize(u16* width, u16* height, u32 dialogType);
s32 cellOskDialogAbort(void);
s32 cellOskDialogSetDeviceMask(u32 deviceMask);
s32 cellOskDialogSetSeparateWindowOption(void* windowOption);
s32 cellOskDialogSetInitialInputDevice(u32 inputDevice);
s32 cellOskDialogSetInitialKeyLayout(u32 initialKeyLayout);
s32 cellOskDialogDisableDimmer(void);
s32 cellOskDialogSetKeyLayoutOption(u32 option);
s32 cellOskDialogAddSupportLanguage(u32 supportLanguage);
s32 cellOskDialogSetLayoutMode(s32 layoutMode);
s32 cellOskDialogExtSetInitialScale(void);   /* f32 in f1, read from the guest context */
s32 cellOskDialogExtRegisterForceFinishCallback(u32 pCallback);
s32 cellOskDialogExtRegisterKeyboardEventHookCallback(u16 hookEventMode, u32 pCallback);
s32 cellOskDialogExtSendFinishMessage(u32 finishReason);
s32 cellOskDialogExtUpdateInputText(void);
s32 cellOskDialogExtRegisterConfirmWordFilterCallback(u32 pCallback);

/* The host's answer to an open dialog; cellSysutilCheckCallback calls it. */
void cellOskDialog_tick(void);
void cellOskDialog_reset_for_test(void);

#ifdef __cplusplus
}
#endif

#endif /* PS3RECOMP_CELL_OSK_DIALOG_H */
