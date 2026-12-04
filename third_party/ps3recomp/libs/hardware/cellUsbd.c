/*
 * ps3recomp - cellUsbd HLE implementation
 *
 * Stub. Init/term work, no USB devices are enumerated.
 * Games that require specific USB peripherals will need
 * proper device emulation.
 */

#include "cellUsbd.h"
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include "../../runtime/ppu/ppu_memory.h"   /* GUEST_PTR, vm_read/vm_write: guest EA -> host */

/* Internal state */

static int s_initialized = 0;

#define MAX_LDD_OPS 8
static const CellUsbdLddOps* s_ldd_ops[MAX_LDD_OPS];
static int s_ldd_count = 0;

/* API */

s32 cellUsbdInit(void)
{
    printf("[cellUsbd] Init()\n");
    if (s_initialized)
        return (s32)CELL_USBD_ERROR_ALREADY_INITIALIZED;
    s_ldd_count = 0;
    memset(s_ldd_ops, 0, sizeof(s_ldd_ops));
    s_initialized = 1;
    return CELL_OK;
}

/* Extra LDDs: a driver for one vendor and a product range, kept by name as the
 * lv2 USB daemon keeps them. No USB device is ever attached, so their probe and
 * attach callbacks are never called. Behaviour and codes follow RPCS3's lv2
 * sys_usbd_register_extra_ldd / sys_usbd_unregister_extra_ldd (RPCS3's HLE
 * libusbd calls are CELL_OK stubs): EINVAL before cellUsbdInit, EEXIST for a
 * name already registered, ESRCH to unregister one that is not, no limit on
 * their number and no check of the product range. A NULL ops (which the
 * console would read through) answers EINVAL here. */
#define USBD_EINVAL 0x80010002u
#define USBD_ESRCH  0x80010005u
#define USBD_EEXIST 0x80010014u
struct ExtraLdd {
    u32   ops_ea;
    char* name;
    u16   vendor, product_min, product_max;
};
static struct ExtraLdd* s_extra = NULL;
static int s_extra_count = 0, s_extra_cap = 0;
static s32 s_thread_prio[3] = { -1, -1, -1 };   /* event, usbd, callback; -1: the default */
/* s_extra, s_extra_count and s_thread_prio: guest threads are host threads. */
#ifdef _WIN32
#include <windows.h>
static SRWLOCK s_extra_lock = SRWLOCK_INIT;
static void extra_lock(void)   { AcquireSRWLockExclusive(&s_extra_lock); }
static void extra_unlock(void) { ReleaseSRWLockExclusive(&s_extra_lock); }
#else
#include <pthread.h>
static pthread_mutex_t s_extra_lock = PTHREAD_MUTEX_INITIALIZER;
static void extra_lock(void)   { pthread_mutex_lock(&s_extra_lock); }
static void extra_unlock(void) { pthread_mutex_unlock(&s_extra_lock); }
#endif

/* The driver's name, from the C string its ops point at first (an empty name for none). */
static char* ldd_name(u32 ops_ea)
{
    const u32 name_ea = vm_read32(ops_ea);
    const char* src = name_ea ? (const char*)(vm_base + name_ea) : "";
    const size_t n = strlen(src);
    char* out = (char*)malloc(n + 1);
    if (out) memcpy(out, src, n + 1);
    return out;
}

static void extra_clear_locked(void)
{
    for (int i = 0; i < s_extra_count; i++) free(s_extra[i].name);
    s_extra_count = 0;
}

s32 cellUsbdEnd(void)
{
    printf("[cellUsbd] End()\n");
    s_initialized = 0;
    extra_lock();
    extra_clear_locked();
    extra_unlock();
    return CELL_OK;
}

s32 cellUsbdRegisterExtraLdd2(const CellUsbdLddOps* ops, u16 vendorId, u16 productIdMin, u16 productIdMax)
{
    const u32 ops_ea = (u32)(uintptr_t)ops;
    if (!s_initialized || !ops_ea) return (s32)USBD_EINVAL;
    char* name = ldd_name(ops_ea);
    if (!name) return (s32)CELL_USBD_ERROR_NO_MEMORY;
    extra_lock();
    for (int i = 0; i < s_extra_count; i++)
        if (strcmp(s_extra[i].name, name) == 0) {   /* the daemon keys LDDs by name */
            extra_unlock(); free(name);
            return (s32)USBD_EEXIST;
        }
    if (s_extra_count == s_extra_cap) {
        const int cap = s_extra_cap ? s_extra_cap * 2 : 16;
        struct ExtraLdd* grown = (struct ExtraLdd*)realloc(s_extra, (size_t)cap * sizeof *grown);
        if (!grown) { extra_unlock(); free(name); return (s32)CELL_USBD_ERROR_NO_MEMORY; }
        s_extra = grown; s_extra_cap = cap;
    }
    struct ExtraLdd* e = &s_extra[s_extra_count++];
    e->ops_ea = ops_ea; e->name = name;
    e->vendor = vendorId; e->product_min = productIdMin; e->product_max = productIdMax;
    extra_unlock();
    printf("[cellUsbd] RegisterExtraLdd(%s, vendor 0x%04X, products 0x%04X-0x%04X): no device attached\n",
           name, vendorId, productIdMin, productIdMax);
    return CELL_OK;
}

s32 cellUsbdRegisterExtraLdd(const CellUsbdLddOps* ops, u16 vendorId, u16 productId)
{
    return cellUsbdRegisterExtraLdd2(ops, vendorId, productId, productId);
}

s32 cellUsbdUnregisterExtraLdd(const CellUsbdLddOps* ops)
{
    const u32 ops_ea = (u32)(uintptr_t)ops;
    if (!s_initialized || !ops_ea) return (s32)USBD_EINVAL;
    char* name = ldd_name(ops_ea);
    if (!name) return (s32)CELL_USBD_ERROR_NO_MEMORY;
    s32 rc = (s32)USBD_ESRCH;
    extra_lock();
    for (int i = 0; i < s_extra_count; i++) {
        if (strcmp(s_extra[i].name, name) == 0) {
            free(s_extra[i].name);
            memmove(&s_extra[i], &s_extra[i + 1], (size_t)(s_extra_count - i - 1) * sizeof s_extra[0]);
            s_extra_count--;
            rc = CELL_OK;
            break;
        }
    }
    extra_unlock();
    free(name);
    return rc;
}

/* The priorities of the library's event, USB daemon and callback threads. The
 * runtime runs no such threads (no device ever delivers an event), so they are
 * only recorded. */
s32 cellUsbdSetThreadPriority2(s32 eventPriority, s32 usbdPriority, s32 callbackPriority)
{
    extra_lock();
    s_thread_prio[0] = eventPriority;
    s_thread_prio[1] = usbdPriority;
    s_thread_prio[2] = callbackPriority;
    extra_unlock();
    return CELL_OK;
}

s32 cellUsbdRegisterLdd(const CellUsbdLddOps* ops)
{
    /* CellUsbdLddOps leads with a char* -- a 4-byte EA to the guest. */
    u32 name_ea = ops ? vm_read32((u32)(uintptr_t)ops) : 0;
    printf("[cellUsbd] RegisterLdd(%s)\n",
           name_ea ? (const char*)(vm_base + name_ea) : (ops ? "?" : "null"));
    if (!s_initialized) return (s32)CELL_USBD_ERROR_NOT_INITIALIZED;
    if (!ops) return (s32)CELL_USBD_ERROR_INVALID_ARGUMENT;
    if (s_ldd_count >= MAX_LDD_OPS) return (s32)CELL_USBD_ERROR_INVALID_ARGUMENT;
    s_ldd_ops[s_ldd_count++] = ops;
    return CELL_OK;
}

s32 cellUsbdUnregisterLdd(const CellUsbdLddOps* ops)
{
    if (!s_initialized) return (s32)CELL_USBD_ERROR_NOT_INITIALIZED;
    for (int i = 0; i < s_ldd_count; i++) {
        if (s_ldd_ops[i] == ops) {
            for (int j = i; j < s_ldd_count - 1; j++)
                s_ldd_ops[j] = s_ldd_ops[j + 1];
            s_ldd_count--;
            return CELL_OK;
        }
    }
    return CELL_OK;
}

s32 cellUsbdGetDeviceList(CellUsbdDeviceInfo* list, u32 maxDevices,
                            u32* numDevices)
{
    (void)list; (void)maxDevices;
    if (!s_initialized) return (s32)CELL_USBD_ERROR_NOT_INITIALIZED;
    if (!numDevices) return (s32)CELL_USBD_ERROR_INVALID_ARGUMENT;
    vm_write32((u32)(uintptr_t)numDevices, 0); /* no devices */
    return CELL_OK;
}

s32 cellUsbdOpenPipe(CellUsbdDeviceId deviceId, u32 endpoint,
                       CellUsbdPipeId* pipeId)
{
    (void)deviceId; (void)endpoint; (void)pipeId;
    return (s32)CELL_USBD_ERROR_NO_DEVICE;
}

s32 cellUsbdClosePipe(CellUsbdPipeId pipeId)
{
    (void)pipeId;
    return (s32)CELL_USBD_ERROR_PIPE_NOT_FOUND;
}

s32 cellUsbdBulkTransfer(CellUsbdPipeId pipeId, void* data,
                           u32 length, u32* transferred)
{
    (void)pipeId; (void)data; (void)length; (void)transferred;
    return (s32)CELL_USBD_ERROR_PIPE_NOT_FOUND;
}

s32 cellUsbdControlTransfer(CellUsbdPipeId pipeId, u8 requestType,
                              u8 request, u16 value, u16 index,
                              void* data, u32 length, u32* transferred)
{
    (void)pipeId; (void)requestType; (void)request;
    (void)value; (void)index; (void)data; (void)length; (void)transferred;
    return (s32)CELL_USBD_ERROR_PIPE_NOT_FOUND;
}
