/*
 * ps3recomp - cellOskDialog HLE implementation
 *
 * The system's on-screen keyboard, as the title sees it. LoadAsync opens the
 * dialog and the system posts CELL_SYSUTIL_OSKDIALOG_LOADED to every
 * registered sysutil callback; when the user confirms (or cancels) it posts
 * FINISHED; the title then calls UnloadAsync, which hands back the result and
 * the text and posts UNLOADED. GetInputText reads the text while it is open.
 * Abort closes it with the ABORT result and posts FINISHED.
 *
 * There is no keyboard on screen here. The "user" is the host: the dialog is
 * confirmed a short time after it opens (PS3_OSK_DELAY_MS, default 1000, so
 * the title sees LOADED and FINISHED on different polls, as it would with a
 * person typing) with the next entry of PS3_OSK_TEXT (comma-separated ASCII,
 * one entry per dialog, for scripted runs), or, past the list or without it,
 * the dialog's initial text unchanged -- what pressing Start on the PS3's
 * keyboard does. PS3_OSK_CANCEL=1 cancels instead. A Mac text field is the
 * player's version of this (BACKLOG, Mac GUI).
 *
 * Errors and argument checks follow the SDK's documented codes, with RPCS3's
 * cellOskDialog.cpp as the behaviour reference (no code taken from it).
 * Guest structs (all pointers are 4-byte guest addresses, big-endian):
 *   CellOskDialogInputFieldInfo      { u16* message; u16* init_text; u32 limit_length; }
 *   CellOskDialogCallbackReturnParam { s32 result; s32 numCharsResultString; u16* pResultString; }
 *   CellOskDialogParam               { u32 allowOskPanelFlg; u32 firstViewPanel;
 *                                      f32 controlPoint.x, .y; s32 prohibitFlgs; }
 */

#include "cellOskDialog.h"
#include "../system/cellSysutil.h"   /* cellSysutilQueueEvent, CELL_SYSUTIL_MAX_CALLBACKS */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../../runtime/ppu/ppu_memory.h"   /* vm_read/vm_write: guest EA -> host, byte-swapped */
#include "../../runtime/ppu/ppu_context.h"
#include "../guest_struct.h"                /* GUEST_EA */
#ifdef _WIN32
#  include <windows.h>
#else
#  include <pthread.h>
#  include <time.h>
#endif

#ifdef _WIN32
static SRWLOCK s_lock = SRWLOCK_INIT;
#  define OSK_LOCK()   AcquireSRWLockExclusive(&s_lock)
#  define OSK_UNLOCK() ReleaseSRWLockExclusive(&s_lock)
static unsigned long long osk_now_ms(void) { return GetTickCount64(); }
#else
static pthread_mutex_t s_lock = PTHREAD_MUTEX_INITIALIZER;
#  define OSK_LOCK()   pthread_mutex_lock(&s_lock)
#  define OSK_UNLOCK() pthread_mutex_unlock(&s_lock)
static unsigned long long osk_now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (unsigned long long)ts.tv_sec * 1000ull + (unsigned long long)ts.tv_nsec / 1000000ull;
}
#endif

extern PPU_THREAD_LOCAL ppu_context* g_active_ctx;

enum { OSK_UNLOADED, OSK_OPEN, OSK_CLOSED };

enum {
    OSKIF_O_MESSAGE = 0, OSKIF_O_INIT_TEXT = 4, OSKIF_O_LIMIT_LENGTH = 8,
    OSKRET_O_RESULT = 0, OSKRET_O_NUMCHARS = 4, OSKRET_O_PRESULTSTRING = 8
};

static int  s_state = OSK_UNLOADED;
static s32  s_result;                                   /* CELL_OSKDIALOG_INPUT_FIELD_RESULT_* */
static u16  s_text[CELL_OSKDIALOG_STRING_SIZE];         /* the dialog's text, NUL-terminated */
static u16  s_valid[CELL_OSKDIALOG_STRING_SIZE];        /* what GetInputText reports */
static u32  s_limit;                                    /* characters the field takes */
static unsigned long long s_confirm_at;                 /* osk_now_ms() of the host's answer, 0 = none */
static unsigned s_dialogs;                              /* dialogs opened, for PS3_OSK_TEXT */

/* Every registered sysutil callback gets the system's dialog events. */
static void osk_broadcast(u32 status, u32 param)
{
    for (int slot = 0; slot < CELL_SYSUTIL_MAX_CALLBACKS; ++slot)
        cellSysutilQueueEvent(slot, status, param);
}

static void osk_ascii(const u16* src, char* dst, size_t max)
{
    size_t i = 0;
    for (; i + 1 < max && src[i]; i++) dst[i] = (src[i] < 0x80) ? (char)src[i] : '?';
    dst[i] = '\0';
}

/* The n-th (0-based) comma-separated entry of PS3_OSK_TEXT into s_text, at
 * most s_limit characters; 0 when there is none (the initial text stays). */
static int osk_scripted_text(unsigned n)
{
    const char* list = getenv("PS3_OSK_TEXT");
    if (!list || !*list) return 0;
    const char* p = list;
    for (unsigned i = 0; i < n; i++) {
        p = strchr(p, ',');
        if (!p) return 0;
        p++;
    }
    u32 k = 0;
    for (; p[k] && p[k] != ',' && k < s_limit && k < CELL_OSKDIALOG_STRING_SIZE - 1; k++)
        s_text[k] = (u16)(unsigned char)p[k];
    s_text[k] = 0;
    return 1;
}

static unsigned osk_delay_ms(void)
{
    const char* e = getenv("PS3_OSK_DELAY_MS");
    return (e && *e) ? (unsigned)strtoul(e, NULL, 10) : 1000u;
}

#if defined(__APPLE__)
typedef struct {
    char prompt[160];
    char defval[128];
    unsigned dialog_id;
} OskMacPromptArgs;

static void osk_sanitize_ascii(char* dst, size_t cap, const char* src)
{
    size_t j = 0;
    for (size_t i = 0; src[i] && j + 1 < cap; i++) {
        unsigned char c = (unsigned char)src[i];
        if (c >= 0x20 && c < 0x7F && c != '"' && c != '\\' && c != '\'' && c != '$' && c != '`')
            dst[j++] = (char)c;
    }
    dst[j] = '\0';
}

static void* osk_mac_prompt_thread(void* arg)
{
    OskMacPromptArgs* a = (OskMacPromptArgs*)arg;
    char cmd[640];
    snprintf(cmd, sizeof cmd,
             "osascript -e 'display dialog \"%s\" default answer \"%s\" with title \"Gran Turismo 6\"' "
             "-e 'text returned of result' 2>/dev/null",
             a->prompt[0] ? a->prompt : "Enter text (ASCII)",
             a->defval);
    char out[256] = {0};
    int ok = 0;
    FILE* fp = popen(cmd, "r");
    if (fp) {
        if (fgets(out, sizeof out, fp)) ok = 1;
        int rc = pclose(fp);
        if (rc != 0) ok = 0;
    }
    if (ok) {
        size_t n = strlen(out);
        while (n > 0 && (out[n - 1] == '\n' || out[n - 1] == '\r')) out[--n] = '\0';
    }
    OSK_LOCK();
    if (s_state == OSK_OPEN && s_dialogs == a->dialog_id) {
        if (ok) {
            u32 k = 0;
            for (; out[k] && k < s_limit && k < CELL_OSKDIALOG_STRING_SIZE - 1; k++)
                s_text[k] = (u16)(unsigned char)out[k];
            s_text[k] = 0;
            s_result = CELL_OSKDIALOG_INPUT_FIELD_RESULT_OK;
        } else {
            s_result = CELL_OSKDIALOG_INPUT_FIELD_RESULT_CANCELED;
        }
        s_state = OSK_CLOSED;
        s_confirm_at = 0;
        char shown[128];
        osk_ascii(s_text, shown, sizeof shown);
        const s32 res = s_result;
        OSK_UNLOCK();
        printf("[cellOskDialog] macOS dialog %s with \"%s\"; FINISHED\n",
               res == CELL_OSKDIALOG_INPUT_FIELD_RESULT_OK ? "confirmed" : "cancelled", shown);
        osk_broadcast(CELL_SYSUTIL_OSKDIALOG_FINISHED, 0);
    } else {
        OSK_UNLOCK();
    }
    free(a);
    return NULL;
}

static int osk_mac_interactive_enabled(void)
{
    const char* scripted = getenv("PS3_OSK_TEXT");
    if (scripted && *scripted) return 0;
    const char* cancel = getenv("PS3_OSK_CANCEL");
    if (cancel && *cancel && *cancel != '0') return 0;
    const char* headless = getenv("PS3RECOMP_METAL_HEADLESS");
    if (headless && headless[0] == '1') return 0;
    const char* off = getenv("PS3_OSK_NATIVE_PROMPT");
    if (off && off[0] == '0') return 0;
    return 1;
}
#endif

/* ---------------------------------------------------------------------------
 * The host's answer, from cellSysutilCheckCallback.
 * -----------------------------------------------------------------------*/
void cellOskDialog_tick(void)
{
    OSK_LOCK();
    if (s_state != OSK_OPEN || !s_confirm_at || osk_now_ms() < s_confirm_at) {
        OSK_UNLOCK();
        return;
    }
    s_confirm_at = 0;
    const char* cancel = getenv("PS3_OSK_CANCEL");
    if (cancel && *cancel && *cancel != '0') {
        s_result = CELL_OSKDIALOG_INPUT_FIELD_RESULT_CANCELED;
    } else {
        osk_scripted_text(s_dialogs - 1);
        s_result = CELL_OSKDIALOG_INPUT_FIELD_RESULT_OK;
    }
    s_state = OSK_CLOSED;
    char shown[128];
    osk_ascii(s_text, shown, sizeof shown);
    const s32 result = s_result;
    OSK_UNLOCK();
    printf("[cellOskDialog] the host %s the dialog with \"%s\"; FINISHED\n",
           result == CELL_OSKDIALOG_INPUT_FIELD_RESULT_OK ? "confirmed" : "cancelled", shown);
    osk_broadcast(CELL_SYSUTIL_OSKDIALOG_FINISHED, 0);
}

/* ---------------------------------------------------------------------------
 * API
 * -----------------------------------------------------------------------*/

s32 cellOskDialogLoadAsync(u32 container, const CellOskDialogParam* dialogParam,
                           const CellOskDialogInputFieldInfo* inputFieldInfo)
{
    (void)container;
    const u32 param_ea = GUEST_EA(dialogParam);
    const u32 info_ea  = GUEST_EA(inputFieldInfo);
    if (!param_ea || !info_ea) return (s32)CELL_OSKDIALOG_ERROR_PARAM;
    const u32 message_ea = vm_read32(info_ea + OSKIF_O_MESSAGE);
    const u32 init_ea    = vm_read32(info_ea + OSKIF_O_INIT_TEXT);
    const u32 limit      = vm_read32(info_ea + OSKIF_O_LIMIT_LENGTH);
    if (!message_ea || !init_ea || limit > CELL_OSKDIALOG_STRING_SIZE)
        return (s32)CELL_OSKDIALOG_ERROR_PARAM;

    OSK_LOCK();
    if (s_state != OSK_UNLOADED) {
        OSK_UNLOCK();
        return (s32)CELL_SYSUTIL_ERROR_BUSY;
    }
    s_limit = (limit >= CELL_OSKDIALOG_STRING_SIZE) ? CELL_OSKDIALOG_STRING_SIZE - 1 : limit;
    memset(s_text, 0, sizeof s_text);
    memset(s_valid, 0, sizeof s_valid);
    for (u32 i = 0; i < s_limit; i++) {
        const u16 c = vm_read16(init_ea + i * 2u);
        if (!c) break;
        s_text[i] = c;
    }
    u16 msg[128] = {0};
    for (u32 i = 0; i + 1 < 128; i++) {
        const u16 c = vm_read16(message_ea + i * 2u);
        if (!c) break;
        msg[i] = c;
    }
    s_result = CELL_OSKDIALOG_INPUT_FIELD_RESULT_OK;
    s_state = OSK_OPEN;
    s_dialogs++;
    const unsigned cur_dialog = s_dialogs;
    s_confirm_at = osk_now_ms() + osk_delay_ms();
    if (!s_confirm_at) s_confirm_at = 1;
    char m[128], t[128];
    osk_ascii(msg, m, sizeof m);
    osk_ascii(s_text, t, sizeof t);
#if defined(__APPLE__)
    int launch_prompt = 0;
    if (osk_mac_interactive_enabled()) {
        s_confirm_at = 0;   /* wait for native macOS input dialog instead of auto-confirm */
        launch_prompt = 1;
    }
#endif
    OSK_UNLOCK();

    printf("[cellOskDialog] LoadAsync: \"%s\", initial text \"%s\", limit %u, panels 0x%X; LOADED\n",
           m, t, limit, vm_read32(param_ea));
    osk_broadcast(CELL_SYSUTIL_OSKDIALOG_LOADED, 0);
#if defined(__APPLE__)
    if (launch_prompt) {
        OskMacPromptArgs* pa = (OskMacPromptArgs*)calloc(1, sizeof *pa);
        if (pa) {
            pa->dialog_id = cur_dialog;
            osk_sanitize_ascii(pa->prompt, sizeof pa->prompt,
                               m[0] ? m : (cur_dialog == 1 ? "Enter First Name (ASCII):" : "Enter Last Name (ASCII):"));
            osk_sanitize_ascii(pa->defval, sizeof pa->defval,
                               t[0] ? t : (cur_dialog == 1 ? "GT" : "Driver"));
            pthread_t th;
            if (pthread_create(&th, NULL, osk_mac_prompt_thread, pa) == 0) {
                pthread_detach(th);
            } else {
                free(pa);
            }
        }
    }
#else
    (void)cur_dialog;
#endif
    return CELL_OK;
}

s32 cellOskDialogLoadAsyncExt(void)
{
    return CELL_OK;   /* undocumented; RPCS3 has it as a no-op and GT6 does not call it */
}

/* GetInputText (is_unload 0) and UnloadAsync (1). */
static s32 osk_get_text(u32 out_ea, int is_unload)
{
    if (!out_ea) return (s32)CELL_OSKDIALOG_ERROR_PARAM;
    const s32 max_chars = (s32)vm_read32(out_ea + OSKRET_O_NUMCHARS);
    if (max_chars < 0) return (s32)CELL_OSKDIALOG_ERROR_PARAM;

    OSK_LOCK();
    if (s_state == OSK_UNLOADED) {
        OSK_UNLOCK();
        return (s32)CELL_MSGDIALOG_ERROR_DIALOG_NOT_OPENED;
    }
    if (is_unload) memcpy(s_valid, s_text, sizeof s_valid);
    s32 result;
    if (is_unload) result = s_result;
    else result = s_valid[0] ? CELL_OSKDIALOG_INPUT_FIELD_RESULT_OK
                             : CELL_OSKDIALOG_INPUT_FIELD_RESULT_NO_INPUT_TEXT;
    vm_write32(out_ea + OSKRET_O_RESULT, (u32)result);
    const u32 str_ea = vm_read32(out_ea + OSKRET_O_PRESULTSTRING);
    const int copy = str_ea && (result == CELL_OSKDIALOG_INPUT_FIELD_RESULT_OK ||
                                (is_unload && result == CELL_OSKDIALOG_INPUT_FIELD_RESULT_NO_INPUT_TEXT));
    /* numCharsResultString is, on the way in, how many characters
     * pResultString holds, the terminator not counted (the SDK samples give
     * a buffer one character longer than the number they pass). The text is
     * cut to that many characters and one NUL follows it, so with a text that
     * long the NUL is at index numCharsResultString. */
    if (copy) {
        u32 len = 0;
        while (len + 1 < CELL_OSKDIALOG_STRING_SIZE && s_valid[len]) len++;
        const u32 n = len < (u32)max_chars ? len : (u32)max_chars;
        for (u32 k = 0; k < n; k++) vm_write16(str_ea + k * 2u, s_valid[k]);
        vm_write16(str_ea + n * 2u, 0);
    }
    if (is_unload) {
        s_state = OSK_UNLOADED;
        s_confirm_at = 0;
    }
    OSK_UNLOCK();
    if (is_unload) {
        printf("[cellOskDialog] UnloadAsync: result %d; UNLOADED\n", (int)result);
        osk_broadcast(CELL_SYSUTIL_OSKDIALOG_UNLOADED, 0);
    }
    return CELL_OK;
}

s32 cellOskDialogUnloadAsync(CellOskDialogCallbackReturnParam* OutputInfo)
{
    return osk_get_text(GUEST_EA(OutputInfo), 1);
}

s32 cellOskDialogGetInputText(CellOskDialogCallbackReturnParam* OutputInfo)
{
    return osk_get_text(GUEST_EA(OutputInfo), 0);
}

s32 cellOskDialogGetSize(u16* width, u16* height, u32 dialogType)
{
    const u32 w = GUEST_EA(width), h = GUEST_EA(height);
    if (!w || !h) return (s32)CELL_OSKDIALOG_ERROR_PARAM;
    vm_write16(w, dialogType >= CELL_OSKDIALOG_TYPE_SEPARATE_SINGLELINE_TEXT_WINDOW ? 0 : 1);
    vm_write16(h, 1);
    return CELL_OK;
}

s32 cellOskDialogAbort(void)
{
    OSK_LOCK();
    if (s_state == OSK_UNLOADED) {
        OSK_UNLOCK();
        return (s32)CELL_MSGDIALOG_ERROR_DIALOG_NOT_OPENED;
    }
    s_result = CELL_OSKDIALOG_INPUT_FIELD_RESULT_ABORT;
    s_state = OSK_CLOSED;
    s_confirm_at = 0;
    OSK_UNLOCK();
    printf("[cellOskDialog] Abort; FINISHED\n");
    osk_broadcast(CELL_SYSUTIL_OSKDIALOG_FINISHED, 0);
    return CELL_OK;
}

s32 cellOskDialogSetDeviceMask(u32 deviceMask)
{
    (void)deviceMask;
    return CELL_OK;
}

s32 cellOskDialogSetSeparateWindowOption(void* windowOption)
{
    if (!GUEST_EA(windowOption)) return (s32)CELL_OSKDIALOG_ERROR_PARAM;
    return CELL_OK;
}

s32 cellOskDialogSetInitialInputDevice(u32 inputDevice)
{
    if (inputDevice > CELL_OSKDIALOG_INPUT_DEVICE_KEYBOARD) return (s32)CELL_OSKDIALOG_ERROR_PARAM;
    return CELL_OK;
}

s32 cellOskDialogSetInitialKeyLayout(u32 initialKeyLayout)
{
    if (initialKeyLayout > CELL_OSKDIALOG_INITIAL_PANEL_LAYOUT_FULLKEY)
        return (s32)CELL_OSKDIALOG_ERROR_PARAM;
    return CELL_OK;
}

s32 cellOskDialogDisableDimmer(void)
{
    return CELL_OK;
}

s32 cellOskDialogSetKeyLayoutOption(u32 option)
{
    if (option == 0 || option > (CELL_OSKDIALOG_10KEY_PANEL | CELL_OSKDIALOG_FULLKEY_PANEL))
        return (s32)CELL_OSKDIALOG_ERROR_PARAM;
    return CELL_OK;
}

s32 cellOskDialogAddSupportLanguage(u32 supportLanguage)
{
    (void)supportLanguage;
    return CELL_OK;
}

s32 cellOskDialogSetLayoutMode(s32 layoutMode)
{
    (void)layoutMode;
    return CELL_OK;
}

/* f32 initialScale arrives in f1, which the generic HLE adapter does not pass. */
s32 cellOskDialogExtSetInitialScale(void)
{
    const double scale = g_active_ctx ? g_active_ctx->fpr[1] : 1.0;
    if (scale < (double)CELL_OSKDIALOG_SCALE_MIN || scale > (double)CELL_OSKDIALOG_SCALE_MAX)
        return (s32)CELL_OSKDIALOG_ERROR_PARAM;
    return CELL_OK;
}

/* Called by the system when it must close the dialog for a system dialog of
 * its own (the PS button); there is none here, so it is only checked. */
s32 cellOskDialogExtRegisterForceFinishCallback(u32 pCallback)
{
    if (!pCallback) return (s32)CELL_OSKDIALOG_ERROR_PARAM;
    return CELL_OK;
}

s32 cellOskDialogExtRegisterKeyboardEventHookCallback(u16 hookEventMode, u32 pCallback)
{
    (void)hookEventMode;
    (void)pCallback;
    return CELL_OK;
}

s32 cellOskDialogExtSendFinishMessage(u32 finishReason)
{
    (void)finishReason;
    return CELL_OK;
}

s32 cellOskDialogExtUpdateInputText(void)
{
    return CELL_OK;
}

s32 cellOskDialogExtRegisterConfirmWordFilterCallback(u32 pCallback)
{
    (void)pCallback;
    return CELL_OK;
}

/* Tests only: the dialog back to its boot state. */
void cellOskDialog_reset_for_test(void)
{
    OSK_LOCK();
    s_state = OSK_UNLOADED;
    s_confirm_at = 0;
    s_dialogs = 0;
    OSK_UNLOCK();
}
