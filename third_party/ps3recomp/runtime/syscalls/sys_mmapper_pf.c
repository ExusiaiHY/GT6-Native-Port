/*
 * ps3recomp - lv2 memory objects and page-fault notification
 *
 * lv2 lets a process ask to be told when one of its threads touches a page of
 * a reserved area that has no memory mapped at it
 * (sys_mmapper_enable_page_fault_notification, lv2 327). The faulting thread
 * is suspended and an event is sent to the queue the process named:
 *   source = SYS_MEMORY_PAGE_FAULT_EVENT_KEY
 *   data1  = the faulting address
 *   data2  = (SYS_MEMORY_PAGE_FAULT_TYPE_PPU_THREAD << 32) | thread id
 *   data3  = SYS_MEMORY_PAGE_FAULT_CAUSE_NON_MAPPED
 * The process's pager maps a memory object there, fills it, and resumes the
 * thread with sys_ppu_thread_recover_page_fault (lv2 57), which re-runs the
 * access. A title can build a demand-paged file view or a swap space on it.
 *
 * The flat VM has every guest address backed, so a page with nothing mapped
 * read as zeros and no fault ever reached the pager. Here an area that has
 * page-fault notification is made inaccessible on the host except where a
 * memory object is mapped, and a host fault there on a guest PPU thread is
 * turned into the lv2 event; the thread waits in the fault handler until it is
 * recovered, then the host re-runs the faulting instruction.
 *
 * Memory objects (sys_mmapper_allocate_memory / map / unmap / free) keep their
 * contents while unmapped, as lv2's do: inside a page-fault area an unmap
 * copies the page out to the object's own backing and a map copies it back in.
 * Outside such areas the flat VM is left as it was (the area is already
 * backed; map and unmap only keep the bookkeeping that unmap's mem_id answer
 * needs).
 *
 * Behaviour follows lv2 as RPCS3 models it (sys_mmapper.cpp, Thread.cpp;
 * read as a reference, no code taken): 327 is EINVAL unless start_addr is the
 * start of a reserved area, ESRCH for an unknown queue, EBUSY when the area
 * already has a notification; 57 is EINVAL for a thread that is not
 * suspended on a page fault.
 *
 * Threads with no guest PPU identity (SPU workers, HLE host threads, guest
 * callbacks on host threads): lv2 would report an SPU fault with its SPU type;
 * here the fault goes to the pager as a PPU fault under an id of the host
 * thread's own (0x7FFE0001 on), and the thread waits until the page is mapped
 * or that id is recovered. The page is never committed empty. Every such fault
 * is reported on stderr. A full queue is retried every 1 ms (RPCS3's interval;
 * lv2 retries, its interval is not documented); a queue that is gone, or
 * destroyed since 327 named it, stops the process, naming the page, and so
 * does a destroy while a thread waits on an event queued there. A destroyed
 * queue leaves its area disarmed, and 327 may arm it again. A thread still
 * waiting, for its page or for a free fault slot, prints a line every 5 s.
 */
#include "sys_mmapper_pf.h"
#include "sys_memory.h"
#include "sys_event.h"
#include "../memory/vm.h"
#include "../platform/win32_compat.h"
#include "../spu/spu_coherency.h"   /* spu_pf_unmapped_hook (0071) */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#ifndef _WIN32
#include <pthread.h>
#include <sys/mman.h>
#include <dlfcn.h>
#endif
#ifdef __APPLE__
#include <TargetConditionals.h>
#include <mach/mach_init.h>
#if TARGET_OS_IPHONE
#  include <mach/vm_prot.h>
#  include <mach/vm_inherit.h>
#  include <mach/vm_statistics.h>
extern kern_return_t vm_remap(vm_map_t target_task, vm_address_t* target_address,
                              vm_size_t size, vm_address_t mask, int flags,
                              vm_map_t src_task, vm_address_t src_address,
                              boolean_t copy, vm_prot_t* cur_protection,
                              vm_prot_t* max_protection, vm_inherit_t inheritance);
#else
#  include <mach/mach_vm.h>
#endif
#endif

#define MM_PAGE        0x10000u          /* lv2's 64 KB page */
#define MM_OBJ_BASE    0x1000u
#define MM_OBJ_MAX     16384u
#define PF_AREA_MAX    8
#define PF_FAULT_MAX   64

#ifdef _WIN32
#include <dbghelp.h>
/* Windows 10 1803+ atomic placeholder APIs (resolved at run time from
 * kernelbase.dll so we do not require linking mincore.lib/onecore.lib). */
#ifndef MEM_RESERVE_PLACEHOLDER
#define MEM_RESERVE_PLACEHOLDER  0x00040000u
#endif
#ifndef MEM_REPLACE_PLACEHOLDER
#define MEM_REPLACE_PLACEHOLDER  0x00004000u
#endif
#ifndef MEM_PRESERVE_PLACEHOLDER
#define MEM_PRESERVE_PLACEHOLDER 0x00000002u
#endif
typedef PVOID (WINAPI *pf_VirtualAlloc2_t)(HANDLE, PVOID, SIZE_T, ULONG, ULONG, void*, ULONG);
typedef PVOID (WINAPI *pf_MapViewOfFile3_t)(HANDLE, HANDLE, PVOID, ULONG64, SIZE_T, ULONG, ULONG, void*, ULONG);
typedef BOOL  (WINAPI *pf_UnmapViewOfFile2_t)(HANDLE, PVOID, ULONG);
static pf_VirtualAlloc2_t    s_VirtualAlloc2;
static pf_MapViewOfFile3_t   s_MapViewOfFile3;
static pf_UnmapViewOfFile2_t s_UnmapViewOfFile2;
static int                   s_win_ph_api_checked;
static int                   s_win_ph_api_ok;
/* Bitmask of 256 MB segments (bits 3..11 = 0x30000000..0xBFFFFFFF) currently
 * held as unmaterialized 256 MB placeholders. */
static volatile uint32_t     s_win_ph_mask;
static SRWLOCK               s_win_ph_lock = SRWLOCK_INIT;

static int win_ph_init_api(void)
{
    if (s_win_ph_api_checked) return s_win_ph_api_ok;
    HMODULE kb = GetModuleHandleA("kernelbase.dll");
    if (!kb) kb = LoadLibraryA("kernelbase.dll");
    if (kb) {
        s_VirtualAlloc2    = (pf_VirtualAlloc2_t)(void*)GetProcAddress(kb, "VirtualAlloc2");
        s_MapViewOfFile3   = (pf_MapViewOfFile3_t)(void*)GetProcAddress(kb, "MapViewOfFile3");
        s_UnmapViewOfFile2 = (pf_UnmapViewOfFile2_t)(void*)GetProcAddress(kb, "UnmapViewOfFile2");
    }
    s_win_ph_api_ok = (s_VirtualAlloc2 && s_MapViewOfFile3 && s_UnmapViewOfFile2) ? 1 : 0;
    s_win_ph_api_checked = 1;
    return s_win_ph_api_ok;
}

void ps3_win_vm_materialize_range(uint32_t addr, uint32_t size)
{
    uint32_t mask = __atomic_load_n(&s_win_ph_mask, __ATOMIC_ACQUIRE);
    if (!mask || !vm_base || !size) return;
    uint32_t seg0 = addr >> 28;
    uint32_t seg1 = (uint32_t)(((uint64_t)addr + size - 1ull) >> 28);
    if (seg1 > 15u) seg1 = 15u;
    uint32_t need = 0;
    for (uint32_t s = seg0; s <= seg1; s++) need |= (1u << s);
    if (!(mask & need)) return;
    AcquireSRWLockExclusive(&s_win_ph_lock);
    for (uint32_t s = seg0; s <= seg1; s++) {
        if (!(__atomic_load_n(&s_win_ph_mask, __ATOMIC_RELAXED) & (1u << s))) continue;
        void* p = vm_base + ((uintptr_t)s << 28);
        if (s_VirtualAlloc2(GetCurrentProcess(), p, 0x10000000ull,
                            MEM_RESERVE | MEM_REPLACE_PLACEHOLDER, PAGE_READWRITE, NULL, 0)) {
            __atomic_fetch_and(&s_win_ph_mask, ~(1u << s), __ATOMIC_RELEASE);
        }
    }
    ReleaseSRWLockExclusive(&s_win_ph_lock);
}

uint8_t* ps3_win_vm_alloc_arena(size_t vm_size)
{
    if (win_ph_init_api() && vm_size >= 0x100000000ull) {
        HANDLE proc = GetCurrentProcess();
        uint8_t* base = (uint8_t*)s_VirtualAlloc2(
            proc, NULL, vm_size, MEM_RESERVE | MEM_RESERVE_PLACEHOLDER, PAGE_NOACCESS, NULL, 0);
        if (base) {
            /* Split out [0x00000000..0x30000000) and [0xC0000000..vm_size) as
             * standard MEM_RESERVE regions, and split [0x30000000..0xC0000000)
             * into nine 256 MB placeholders for atomic pf_area demand paging. */
            int ok = 1;
            if (!VirtualFree(base, 0x30000000ull, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER)) ok = 0;
            if (ok && !s_VirtualAlloc2(proc, base, 0x30000000ull,
                                       MEM_RESERVE | MEM_REPLACE_PLACEHOLDER, PAGE_READWRITE, NULL, 0)) ok = 0;
            for (uint32_t s = 3; ok && s <= 11; s++) {
                if (!VirtualFree(base + ((uintptr_t)s << 28), 0x10000000ull,
                                 MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER))
                    ok = 0;
            }
            if (ok && !s_VirtualAlloc2(proc, base + 0xC0000000ull, vm_size - 0xC0000000ull,
                                       MEM_RESERVE | MEM_REPLACE_PLACEHOLDER, PAGE_READWRITE, NULL, 0)) ok = 0;
            if (ok) {
                __atomic_store_n(&s_win_ph_mask, 0x0FF8u, __ATOMIC_RELEASE); /* bits 3..11 */
                g_ps3_win_vm_materialize = ps3_win_vm_materialize_range;
                fprintf(stderr, "[pf] Windows atomic placeholder VM enabled (VirtualAlloc2 + MapViewOfFile3)\n");
                return base;
            }
            /* Clean up partial splits on unexpected failure and fall back. */
            VirtualFree(base, 0, MEM_RELEASE);
            for (uint32_t s = 3; s <= 11; s++) VirtualFree(base + ((uintptr_t)s << 28), 0, MEM_RELEASE);
            VirtualFree(base + 0xC0000000ull, 0, MEM_RELEASE);
        }
    }
    return (uint8_t*)VirtualAlloc(NULL, vm_size, MEM_RESERVE, PAGE_READWRITE);
}

static int win_pf_claim_atomic_area(uint32_t rs, uint32_t re)
{
    if (!s_win_ph_api_ok || !vm_base) return 0;
    if ((rs & 0x0FFFFFFFu) != 0 || (re & 0x0FFFFFFFu) != 0 || re <= rs) return 0;
    uint32_t seg0 = rs >> 28, seg1 = (re - 1u) >> 28;
    if (seg0 < 3u || seg1 > 11u) return 0;
    uint32_t need = 0;
    for (uint32_t s = seg0; s <= seg1; s++) need |= (1u << s);
    AcquireSRWLockExclusive(&s_win_ph_lock);
    if ((__atomic_load_n(&s_win_ph_mask, __ATOMIC_ACQUIRE) & need) != need) {
        ReleaseSRWLockExclusive(&s_win_ph_lock);
        return 0;
    }
    __atomic_fetch_and(&s_win_ph_mask, ~need, __ATOMIC_RELEASE);
    ReleaseSRWLockExclusive(&s_win_ph_lock);
    /* Pre-split each 256 MB placeholder into 4,096 exact 64 KB placeholders so
     * MapViewOfFile3 / UnmapViewOfFile2 never need runtime splitting or coalescing. */
    for (uint32_t p = rs; p < re; p += MM_PAGE) {
        if (((p + MM_PAGE) & 0x0FFFFFFFu) != 0 && p + MM_PAGE < re) {
            if (!VirtualFree(vm_base + p, MM_PAGE, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER)) {
                fprintf(stderr, "[pf] VirtualFree split failed at 0x%08X (err=%lu)\n",
                        p, (unsigned long)GetLastError());
                return 0;
            }
        }
    }
    return 1;
}
#endif

typedef struct mm_object {
    uint32_t size;        /* 0 = free slot */
    uint32_t mapped_at;   /* 0 = not mapped */
    uint8_t* backing;     /* contents while unmapped (page-fault areas only) */
#ifdef _WIN32
    HANDLE   section;     /* pagefile-backed section for atomic MapViewOfFile3 */
#endif
} mm_object;

typedef struct pf_area {
    uint32_t start, end;  /* 0 = free slot */
    uint32_t queue_id;
    uint8_t* mapped;      /* one byte per 64 KB page: 1 = an object is mapped */
#ifdef _WIN32
    int      win_atomic;  /* 1 = 64 KB placeholder slots managed via MapViewOfFile3 */
#endif
} pf_area;

/* A fault slot's state. One word, changed by compare-and-swap, so a 57 that
 * lands while a host thread detaches does not leave the slot taken
 * (batch 7 review I-1; batch 8 review I-1). A free slot (tid 0) may hold any state; the thread
 * that claims it sets WAITING. The low byte is the state; the bits above it
 * count claims (PF_GEN), so a CAS made against a word read before the slot was
 * freed and claimed again fails even when the new claim is WAITING too
 * (batch 9 review m3). */
enum {
    PF_WAITING   = 0,   /* the thread waits for 57 */
    PF_RECOVERED = 1,   /* 57 answered; the waiting thread frees the slot */
    PF_DETACHED  = 2,   /* its host thread went on; the event is still the pager's */
    PF_ORPHANED  = 3,   /* its queue was destroyed with the event in it */
    PF_FREEING   = 4,   /* being freed by a 57 or a destroy */
};
#define PF_STATE(w) ((w) & 0xFF)
#define PF_GEN      0x100u
typedef struct pf_fault {
    volatile uint64_t tid;        /* 0 = free slot */
    volatile uint32_t addr;
    volatile uint32_t qid;        /* the queue its event went to */
    volatile uint32_t state;      /* unsigned: the claim count above the state byte wraps (batch 10 review M-4) */
} pf_fault;

static mm_object s_obj[MM_OBJ_MAX];
static uint32_t  s_obj_next;              /* next index to try */
static pf_area   s_area[PF_AREA_MAX];
static pf_fault  s_fault[PF_FAULT_MAX];
static int       s_veh_installed;

#ifdef _WIN32
static SRWLOCK s_lock = SRWLOCK_INIT;
static void mm_lock(void)   { AcquireSRWLockExclusive(&s_lock); }
static void mm_unlock(void) { ReleaseSRWLockExclusive(&s_lock); }
#else
static pthread_mutex_t s_lock = PTHREAD_MUTEX_INITIALIZER;
static void mm_lock(void)   { pthread_mutex_lock(&s_lock); }
static void mm_unlock(void) { pthread_mutex_unlock(&s_lock); }
#endif

extern PPU_THREAD_LOCAL ppu_context* g_active_ctx;
extern void (*g_evt_queue_destroy_hook)(uint32_t queue_id);   /* sys_event.c */
extern unsigned char g_vm_page_bitmap[65536 / 8];             /* spu/spu_vm_pagemap.c */

static mm_object* obj_of(uint32_t id)
{
    uint32_t i = id - MM_OBJ_BASE;
    if (i >= MM_OBJ_MAX || !s_obj[i].size) return NULL;
    return &s_obj[i];
}

/* The area holding [addr, addr+size), or NULL. Read without the lock by the
 * fault handler: a slot's fields are written before its `end` publishes it. */
static pf_area* area_of(uint32_t addr, uint32_t size)
{
    for (int i = 0; i < PF_AREA_MAX; i++) {
        pf_area* a = &s_area[i];
        uint32_t end = __atomic_load_n(&a->end, __ATOMIC_ACQUIRE);
        if (end && addr >= a->start && (uint64_t)addr + size <= end) return a;
    }
    return NULL;
}

static void host_protect(uint32_t addr, uint32_t size, int rw)
{
#ifdef _WIN32
    DWORD old;
    if (rw) VirtualAlloc(vm_base + addr, size, MEM_COMMIT, PAGE_READWRITE);
    else    VirtualProtect(vm_base + addr, size, PAGE_NOACCESS, &old);
#else
    mprotect(vm_base + addr, size, rw ? (PROT_READ | PROT_WRITE) : PROT_NONE);
#endif
}

static void mark(pf_area* a, uint32_t addr, uint32_t size, uint8_t v)
{
    for (uint32_t p = (addr - a->start) / MM_PAGE; p < (addr - a->start + size + MM_PAGE - 1) / MM_PAGE; p++)
        __atomic_store_n(&a->mapped[p], v, __ATOMIC_RELEASE);
}

/* ---------------------------------------------------------------------------
 * Memory objects
 * -----------------------------------------------------------------------*/
uint32_t ps3_mm_object_create(uint32_t size)
{
    if (!size) return 0;
    uint32_t id = 0;
    mm_lock();
    for (uint32_t n = 0; n < MM_OBJ_MAX; n++) {
        uint32_t i = (s_obj_next + n) % MM_OBJ_MAX;
        if (!s_obj[i].size) {
            s_obj[i].size = (size + MM_PAGE - 1) & ~(MM_PAGE - 1);
            s_obj[i].mapped_at = 0;
            s_obj[i].backing = NULL;
            s_obj_next = i + 1;
            id = MM_OBJ_BASE + i;
            break;
        }
    }
    mm_unlock();
    return id;
}

uint32_t ps3_mm_object_size(uint32_t mem_id)
{
    mm_lock();
    mm_object* o = obj_of(mem_id);
    uint32_t size = o ? o->size : 0;
    mm_unlock();
    return size;
}

static uint8_t* backing_alloc(uint32_t size)
{
#ifdef __APPLE__
    void* p = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    return (p == MAP_FAILED) ? NULL : (uint8_t*)p;
#else
    return (uint8_t*)malloc(size);
#endif
}

static void backing_free(uint8_t* p, uint32_t size)
{
    if (!p) return;
#ifdef __APPLE__
    munmap(p, size);
#else
    (void)size;
    free(p);
#endif
}

int32_t ps3_mm_map(uint32_t addr, uint32_t mem_id)
{
    mm_lock();
    mm_object* o = obj_of(mem_id);
    if (!o) { mm_unlock(); return (int32_t)CELL_ESRCH; }
    if (addr & (MM_PAGE - 1)) { mm_unlock(); return (int32_t)CELL_EALIGN; }
    pf_area* a = area_of(addr, o->size);
    if (a) {
        /* One mapping at a time inside a page-fault area: its contents move with it. */
        if (o->mapped_at) { mm_unlock(); return (int32_t)CELL_EBUSY; }
        for (uint32_t p = 0; p < o->size; p += MM_PAGE)
            if (a->mapped[(addr - a->start + p) / MM_PAGE]) { mm_unlock(); return (int32_t)CELL_EBUSY; }
#ifdef __APPLE__
        /* Atomically install already-populated (or freshly zeroed) pages into
         * [vm_base + addr, +size) under the XNU vm_map lock. Calling
         * mprotect(RW) before memcpy exposed a 5-20 us window where concurrent
         * SPU DMAs / PPU threads could read zeros or torn bytes without
         * faulting, corrupting PDIPFS demand-paged blocks mid-load. */
        int installed = 0;
        if (o->backing) {
            vm_prot_t cur_prot = VM_PROT_READ | VM_PROT_WRITE;
            vm_prot_t max_prot = VM_PROT_READ | VM_PROT_WRITE;
#if TARGET_OS_IPHONE
            vm_address_t dst = (vm_address_t)(uintptr_t)(vm_base + addr);
            kern_return_t kr = vm_remap(
                mach_task_self(), &dst, (vm_size_t)o->size, 0,
                VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE,
                mach_task_self(), (vm_address_t)(uintptr_t)o->backing,
                TRUE /* copy-on-write snapshot */,
                &cur_prot, &max_prot, VM_INHERIT_NONE);
#else
            mach_vm_address_t dst = (mach_vm_address_t)(uintptr_t)(vm_base + addr);
            kern_return_t kr = mach_vm_remap(
                mach_task_self(), &dst, (mach_vm_size_t)o->size, 0,
                VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE,
                mach_task_self(), (mach_vm_address_t)(uintptr_t)o->backing,
                TRUE /* copy-on-write snapshot */,
                &cur_prot, &max_prot, VM_INHERIT_NONE);
#endif
            if (kr == KERN_SUCCESS &&
                (cur_prot & (VM_PROT_READ | VM_PROT_WRITE)) == (VM_PROT_READ | VM_PROT_WRITE)) {
                installed = 1;
            }
        } else {
            void* p = mmap(vm_base + addr, o->size, PROT_READ | PROT_WRITE,
                           MAP_FIXED | MAP_PRIVATE | MAP_ANON, -1, 0);
            if (p != MAP_FAILED) installed = 1;
        }
        if (!installed) {
            host_protect(addr, o->size, 1);
            if (o->backing) memcpy(vm_base + addr, o->backing, o->size);
            else            memset(vm_base + addr, 0, o->size);
        }
#elif defined(_WIN32)
        if (a->win_atomic) {
            HANDLE proc = GetCurrentProcess();
            if (!o->section) {
                o->section = CreateFileMappingW(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE,
                                                0, o->size, NULL);
                if (o->section && o->backing) {
                    void* tmp = MapViewOfFile(o->section, FILE_MAP_WRITE, 0, 0, o->size);
                    if (tmp) {
                        memcpy(tmp, o->backing, o->size);
                        UnmapViewOfFile(tmp);
                    }
                    backing_free(o->backing, o->size);
                    o->backing = NULL;
                }
            }
            if (!o->section) { mm_unlock(); return (int32_t)CELL_ENOMEM; }
            for (uint32_t p = 0; p < o->size; p += MM_PAGE) {
                void* v = s_MapViewOfFile3(o->section, proc, vm_base + addr + p, (ULONG64)p,
                                           MM_PAGE, MEM_REPLACE_PLACEHOLDER, PAGE_READWRITE, NULL, 0);
                if (!v) {
                    for (uint32_t q = 0; q < p; q += MM_PAGE)
                        s_UnmapViewOfFile2(proc, vm_base + addr + q, MEM_PRESERVE_PLACEHOLDER);
                    mm_unlock();
                    return (int32_t)CELL_ENOMEM;
                }
            }
        } else {
            host_protect(addr, o->size, 1);
            if (o->backing) memcpy(vm_base + addr, o->backing, o->size);
            else            memset(vm_base + addr, 0, o->size);
        }
#else
        host_protect(addr, o->size, 1);
        if (o->backing) memcpy(vm_base + addr, o->backing, o->size);
        else            memset(vm_base + addr, 0, o->size);
#endif
        mark(a, addr, o->size, 1);
    }
    o->mapped_at = addr;
    mm_unlock();
    return CELL_OK;
}

int32_t ps3_mm_unmap(uint32_t addr, uint32_t* mem_id_out)
{
    mm_lock();
    mm_object* o = NULL;
    uint32_t id = 0;
    for (uint32_t i = 0; i < MM_OBJ_MAX; i++)
        if (s_obj[i].size && s_obj[i].mapped_at == addr && addr) { o = &s_obj[i]; id = MM_OBJ_BASE + i; break; }
    if (!o) { mm_unlock(); return (int32_t)CELL_EINVAL; }
    pf_area* a = area_of(addr, o->size);
    if (a) {
#ifdef __APPLE__
        /* Freeze writes before snapshotting to o->backing, then atomically
         * tear down the remapped entry to coalesced PROT_NONE anonymous VM. */
        mprotect(vm_base + addr, o->size, PROT_READ);
        if (!o->backing) o->backing = backing_alloc(o->size);
        if (o->backing) memcpy(o->backing, vm_base + addr, o->size);
        mark(a, addr, o->size, 0);
        if (mmap(vm_base + addr, o->size, PROT_NONE,
                 MAP_FIXED | MAP_PRIVATE | MAP_ANON, -1, 0) == MAP_FAILED)
            host_protect(addr, o->size, 0);
#elif defined(_WIN32)
        if (a->win_atomic) {
            /* Contents already live in o->section; unmapping atomically restores
             * the 64 KB inaccessible placeholder with zero copy. */
            HANDLE proc = GetCurrentProcess();
            mark(a, addr, o->size, 0);
            for (uint32_t p = 0; p < o->size; p += MM_PAGE)
                s_UnmapViewOfFile2(proc, vm_base + addr + p, MEM_PRESERVE_PLACEHOLDER);
        } else {
            if (!o->backing) o->backing = backing_alloc(o->size);
            if (o->backing) memcpy(o->backing, vm_base + addr, o->size);
            mark(a, addr, o->size, 0);
            host_protect(addr, o->size, 0);
        }
#else
        if (!o->backing) o->backing = backing_alloc(o->size);
        if (o->backing) memcpy(o->backing, vm_base + addr, o->size);
        mark(a, addr, o->size, 0);
        host_protect(addr, o->size, 0);
#endif
    }
    o->mapped_at = 0;
    mm_unlock();
    if (mem_id_out) *mem_id_out = id;
    return CELL_OK;
}

int32_t ps3_mm_free(uint32_t mem_id)
{
    mm_lock();
    mm_object* o = obj_of(mem_id);
    if (!o) { mm_unlock(); return (int32_t)CELL_ESRCH; }
    if (o->mapped_at) { mm_unlock(); return (int32_t)CELL_EBUSY; }
    backing_free(o->backing, o->size);
#ifdef _WIN32
    if (o->section) CloseHandle(o->section);
#endif
    memset(o, 0, sizeof *o);
    mm_unlock();
    return CELL_OK;
}

/* Is the guest page holding addr inside a page-fault area and not mapped?
 * The fault handler's wait for a host thread uses it. */
int ps3_pf_page_unmapped(uint32_t addr)
{
    pf_area* a = area_of(addr, 1);
    return a && !__atomic_load_n(&a->mapped[(addr - a->start) / MM_PAGE], __ATOMIC_ACQUIRE);
}

/* ---------------------------------------------------------------------------
 * The fault
 * -----------------------------------------------------------------------*/
static void pf_nap(void)
{
#ifdef _WIN32
    Sleep(0);
#else
    struct timespec ts = { 0, 20000 };
    nanosleep(&ts, NULL);
#endif
}

static void pf_nap_ms(void)
{
#ifdef _WIN32
    Sleep(1);
#else
    struct timespec ts = { 0, 1000000 };
    nanosleep(&ts, NULL);
#endif
}

#ifdef PS3_PF_TEST
void (*ps3_pf_test_57_hook)(int where, int slot);
#define PF_TEST_HOOK(w, k) do { if (ps3_pf_test_57_hook) ps3_pf_test_57_hook(w, k); } while (0)
uint64_t ps3_pf_test_slot_tid(int slot)
{
    return (slot >= 0 && slot < PF_FAULT_MAX) ? __atomic_load_n(&s_fault[slot].tid, __ATOMIC_ACQUIRE) : 0;
}
#else
#define PF_TEST_HOOK(w, k) do { } while (0)
#endif

/* Move the slot from the word `seen` (as read) to state `to`, keeping its
 * claim count. Fails if anything changed the word since it was read. */
static int pf_cas_word(pf_fault* f, uint32_t seen, uint32_t to)
{
    return __atomic_compare_exchange_n(&f->state, &seen, (seen & ~0xFFu) | to, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
}

/* Move the slot from state `from` to `to` within its current claim. */
static int pf_cas_state(pf_fault* f, uint32_t from, uint32_t to)
{
    uint32_t w = __atomic_load_n(&f->state, __ATOMIC_ACQUIRE);
    return PF_STATE(w) == from && pf_cas_word(f, w, to);
}

static void pf_free(pf_fault* f) { __atomic_store_n(&f->tid, 0, __ATOMIC_RELEASE); }

static int pf_queue_alive(uint32_t qid)
{
    return qid && qid <= SYS_EVENT_QUEUE_MAX && g_sys_event_queues[qid - 1].active;
}

/* Who a NON-PPU fault is (patch 0072): the host thread's name and the host
 * code that touched the page and its caller, as symbol+offset where the image
 * exports one and as image+offset always (atos -o <binary> -l <base> <pc>
 * names the lifted function: an SPU job, an HLE call, the RSX walker). */
static void pf_host_who(char* out, size_t n, const EXCEPTION_POINTERS* ep)
{
    char name[64] = "";
#ifndef _WIN32
    pthread_getname_np(pthread_self(), name, sizeof name);
#endif
    uintptr_t pc = 0, lr = 0;
    if (ep && ep->ContextRecord) {
#if defined(_WIN32) && (defined(_M_X64) || defined(__x86_64__))
        pc = (uintptr_t)ep->ContextRecord->Rip;
#elif defined(_WIN32) && (defined(_M_IX86) || defined(__i386__))
        pc = (uintptr_t)ep->ContextRecord->Eip;
#elif defined(__aarch64__) || defined(_M_ARM64)
        pc = (uintptr_t)ep->ContextRecord->Pc;
        lr = (uintptr_t)ep->ContextRecord->Lr;
#else
        pc = (uintptr_t)ep->ContextRecord->Pc;
#endif
    }
    char at[2][160] = { "", "" };
    const uintptr_t where[2] = { pc, lr };
    for (int i = 0; i < 2; i++) {
#ifndef _WIN32
        Dl_info di;
        if (where[i] && dladdr((void*)where[i], &di) && di.dli_fbase) {
            if (di.dli_sname)
                snprintf(at[i], sizeof at[i], "%s+0x%lx (image 0x%lx)", di.dli_sname,
                         (unsigned long)(where[i] - (uintptr_t)di.dli_saddr), (unsigned long)(where[i] - (uintptr_t)di.dli_fbase));
            else
                snprintf(at[i], sizeof at[i], "image+0x%lx", (unsigned long)(where[i] - (uintptr_t)di.dli_fbase));
            continue;
        }
#endif
        snprintf(at[i], sizeof at[i], "0x%lx", (unsigned long)where[i]);
    }
    snprintf(out, n, "thread '%s', host pc %s, lr %s", name, at[0], at[1]);
}

/* Fault ids for threads with no PPU identity of their own (see pf_veh). */
#define PF_HOST_ID_BASE 0x7FFE0000u
static PPU_THREAD_LOCAL uint32_t s_host_pf_id;
static uint32_t s_host_pf_next;

static LONG WINAPI pf_veh(EXCEPTION_POINTERS* ep)
{
    if (ep->ExceptionRecord->ExceptionCode != EXCEPTION_ACCESS_VIOLATION || !vm_base)
        return EXCEPTION_CONTINUE_SEARCH;
    uintptr_t fault = (uintptr_t)ep->ExceptionRecord->ExceptionInformation[1];
    uintptr_t base  = (uintptr_t)vm_base;
    if (fault < base || fault - base > 0xFFFFFFFFull) return EXCEPTION_CONTINUE_SEARCH;
    uint32_t addr = (uint32_t)(fault - base);
    pf_area* a = area_of(addr, 1);
    if (!a) return EXCEPTION_CONTINUE_SEARCH;
    uint32_t page = addr & ~(MM_PAGE - 1);
    if (__atomic_load_n(&a->mapped[(page - a->start) / MM_PAGE], __ATOMIC_ACQUIRE))
        return EXCEPTION_CONTINUE_EXECUTION;   /* mapped meanwhile: re-run */

    ppu_context* ctx = g_active_ctx;
    uint64_t tid = ctx ? ctx->thread_id : 0;
    /* A thread with no guest PPU identity of its own: an SPU worker, an HLE
     * host thread, or a guest callback run on a host thread (which all share
     * the id 0x7FFF0000). lv2 has no such thread to suspend. Its fault is sent
     * to the pager under an id of its own (PF_HOST_ID_BASE + n, one per host
     * thread), and it waits until the page is mapped or that id is recovered
     * with lv2 57. The page is never handed out empty: a PPU thread touching
     * it later still faults (D52). Reported every time. */
    int host = 0;
    if (!tid || (tid & 0xFFFF0000ull) == 0x7FFF0000ull) {
        if (!s_host_pf_id)
            s_host_pf_id = PF_HOST_ID_BASE + __atomic_add_fetch(&s_host_pf_next, 1, __ATOMIC_ACQ_REL);
        tid = s_host_pf_id;
        host = 1;
        char who[512];
        pf_host_who(who, sizeof who, ep);
        fprintf(stderr, "[pf] NON-PPU thread (fault id 0x%08llX) touched unmapped page 0x%08X of page-fault area 0x%08X; "
                "sent to the pager, waiting for the page [%s, address 0x%08X]\n", (unsigned long long)tid, page, a->start, who, addr);
    }

    pf_fault* f = NULL;
    const ULONGLONG claim_t0 = GetTickCount64();
    ULONGLONG claim_said = claim_t0;
    for (;;) {
        for (int i = 0; i < PF_FAULT_MAX && !f; i++) {
            uint64_t z = 0;
            if (__atomic_compare_exchange_n(&s_fault[i].tid, &z, tid, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
                f = &s_fault[i];
        }
        if (f) break;
        ULONGLONG now = GetTickCount64();
        if (now - claim_said >= 5000) {
            claim_said = now;
            fprintf(stderr, "[pf] page 0x%08X (fault id 0x%08llX) waits for one of the %d fault slots, all taken, for %llu s\n",
                    page, (unsigned long long)tid, PF_FAULT_MAX, (unsigned long long)((now - claim_t0) / 1000));
        }
        pf_nap();
    }
    f->addr = addr;
    __atomic_store_n(&f->qid, 0, __ATOMIC_RELEASE);
    /* A new claim: the next claim count, WAITING. Only the claimant writes a
     * slot whose tid it has just taken; a scanner holding a word from before
     * the free cannot CAS it any more. */
    __atomic_store_n(&f->state, ((__atomic_load_n(&f->state, __ATOMIC_RELAXED) & ~0xFFu) + PF_GEN) | PF_WAITING,
                     __ATOMIC_RELEASE);
    /* A full queue refuses the event: wait and send again, as RPCS3 models
     * lv2 (every 1 ms, RPCS3's interval). Never map zeros. A queue that is gone can never be
     * answered: stop the process, naming the page, rather than hand out data
     * the pager never filled. */
    for (int tries = 0;; tries++) {
        uint32_t qid = __atomic_load_n(&a->queue_id, __ATOMIC_ACQUIRE);
        __atomic_store_n(&f->qid, qid, __ATOMIC_RELEASE);
        if (qid && sys_event_queue_push_by_id(qid, SYS_MEMORY_PAGE_FAULT_EVENT_KEY, addr,
                                       (SYS_MEMORY_PAGE_FAULT_TYPE_PPU_THREAD << 32) | (tid & 0xFFFFFFFFull),
                                       SYS_MEMORY_PAGE_FAULT_CAUSE_NON_MAPPED) == 0)
            break;
        if (!pf_queue_alive(qid)) {
            fprintf(stderr, "[pf] FATAL: page fault at 0x%08X (fault id 0x%08llX) but the queue of area 0x%08X is gone; "
                    "no pager can map it\n", addr, (unsigned long long)tid, a->start);
            abort();
        }
        if (tries == 0)
            fprintf(stderr, "[pf] page fault at 0x%08X (fault id 0x%08llX): queue %u is full; retrying every 1 ms\n",
                    addr, (unsigned long long)tid, qid);
        pf_nap_ms();
    }
    if (getenv("PS3_PFLOG"))
        fprintf(stderr, "[pf] tid 0x%llX faulted at 0x%08X -> queue %u\n", (unsigned long long)tid, addr,
                __atomic_load_n(&f->qid, __ATOMIC_ACQUIRE));
    const ULONGLONG wait_t0 = GetTickCount64();
    ULONGLONG wait_said = wait_t0;
    for (;;) {
        int st = PF_STATE(__atomic_load_n(&f->state, __ATOMIC_ACQUIRE));
        if (st == PF_RECOVERED) break;
        /* A host thread also goes on once the page is mapped, whoever asked.
         * Its event is still queued and the pager will answer it with 57, which
         * lv2 would accept (the thread it names is suspended there until then).
         * The slot stays, detached, until that 57 takes it (review M-1). A 57
         * that came first leaves RECOVERED, and the loop frees the slot. */
        if (host && !ps3_pf_page_unmapped(page)) {
            if (st == PF_ORPHANED) break;          /* nobody will answer: free it */
            if (st == PF_WAITING && pf_cas_state(f, PF_WAITING, PF_DETACHED))
                return EXCEPTION_CONTINUE_EXECUTION;
            continue;                              /* the state moved: look again */
        }
        if (st == PF_ORPHANED) {
            fprintf(stderr, "[pf] FATAL: page fault at 0x%08X (fault id 0x%08llX): its queue %u was destroyed "
                    "with the event in it; no pager can map it\n", addr, (unsigned long long)tid,
                    __atomic_load_n(&f->qid, __ATOMIC_ACQUIRE));
            abort();
        }
        ULONGLONG now = GetTickCount64();
        if (now - wait_said >= 5000) {
            wait_said = now;
            fprintf(stderr, "[pf] still waiting for page 0x%08X (fault id 0x%08llX, %s thread), %llu s\n",
                    page, (unsigned long long)tid, host ? "NON-PPU" : "PPU",
                    (unsigned long long)((now - wait_t0) / 1000));
        }
        pf_nap();
    }
    pf_free(f);
    return EXCEPTION_CONTINUE_EXECUTION;       /* re-run the access */
}

/* ---------------------------------------------------------------------------
 * lv2 327: sys_mmapper_enable_page_fault_notification(u32 start_addr, u32 event_queue_id)
 * -----------------------------------------------------------------------*/
int64_t sys_mmapper_enable_page_fault_notification(ppu_context* ctx)
{
    uint32_t start = LV2_ARG_U32(ctx, 0);
    uint32_t qid   = LV2_ARG_U32(ctx, 1);
    uint32_t rs = 0, re = 0;
    if (!sys_mmapper_reservation_bounds(start, &rs, &re) || rs != start)
        return (int64_t)(int32_t)CELL_EINVAL;
    if (qid == 0 || qid > SYS_EVENT_QUEUE_MAX || !g_sys_event_queues[qid - 1].active)
        return (int64_t)(int32_t)CELL_ESRCH;
    mm_lock();
    pf_area* slot = NULL;
    for (int i = 0; i < PF_AREA_MAX; i++) {
        if (s_area[i].end && s_area[i].start == start) {
            /* Disarmed by its queue's destroy: arm it again with the new queue
             * (batch 7 review M-2). Its pages keep their mapped state. */
            if (!__atomic_load_n(&s_area[i].queue_id, __ATOMIC_ACQUIRE)) {
                __atomic_store_n(&s_area[i].queue_id, qid, __ATOMIC_RELEASE);
                mm_unlock();
                fprintf(stderr, "[pf] page-fault notification for 0x%08X re-armed -> queue %u\n", start, qid);
                return CELL_OK;
            }
            mm_unlock(); return (int64_t)(int32_t)CELL_EBUSY;
        }
        if (!s_area[i].end && !slot) slot = &s_area[i];
    }
    if (!slot) { mm_unlock(); return (int64_t)(int32_t)CELL_EAGAIN; }
    uint32_t pages = (re - rs + MM_PAGE - 1) / MM_PAGE;
    slot->mapped = (uint8_t*)calloc(pages, 1);
    if (!slot->mapped) { mm_unlock(); return (int64_t)(int32_t)CELL_ENOMEM; }
    slot->start = rs;
    slot->queue_id = qid;
    /* Objects already mapped in the area stay reachable; everything else faults. */
    int any_pre_mapped = 0;
    for (uint32_t i = 0; i < MM_OBJ_MAX; i++) {
        mm_object* o = &s_obj[i];
        if (o->size && o->mapped_at >= rs && o->mapped_at < re) {
            any_pre_mapped = 1;
            for (uint32_t p = 0; p < o->size; p += MM_PAGE) slot->mapped[(o->mapped_at - rs + p) / MM_PAGE] = 1;
        }
    }
#ifdef _WIN32
    slot->win_atomic = (!any_pre_mapped && win_pf_claim_atomic_area(rs, re)) ? 1 : 0;
#else
    (void)any_pre_mapped;
#endif
    /* Order (patch 0071, batch 12 review M-2): publish the area (its handler,
     * then its end) first, so a fault on any page below finds it; then mark the
     * pages for the SPU DMA guard; only then make them inaccessible, so the guard
     * can no longer commit one of them in between. */
    if (!s_veh_installed) { s_veh_installed = 1; AddVectoredExceptionHandler(1, pf_veh); }
    g_evt_queue_destroy_hook = ps3_pf_queue_destroyed;
    __atomic_store_n(&slot->end, re, __ATOMIC_RELEASE);
    /* The SPU DMA guard (mfc_ea_range_committed, spu/spu_dma.h) commits a page it
     * finds reserved, and an inaccessible page reads back as reserved: an SPU's PUT
     * into an unmapped page here made it accessible with nothing mapped, so the pager
     * never learnt of it and later data placed there was never paged in (Gran
     * Turismo 6's user database, patch 0070). Mark the area's pages as known to the
     * guard: its copy then touches the page like any host access, which faults to
     * the pager below (a thread with no PPU identity, D52) and waits for the map.
     * lv2 suspends an SPU thread whose DMA meets an unmapped page of such an area
     * and tells the pager the same way (with the SPU type; see D52's departure).
     * The guard sets bits concurrently, so both sides set them atomically. */
    for (uint32_t pg = rs >> 16; pg < (uint32_t)(((uint64_t)re + 0xFFFFu) >> 16); pg++)
        __atomic_fetch_or(&g_vm_page_bitmap[pg >> 3], (unsigned char)(1u << (pg & 7)), __ATOMIC_RELAXED);
    /* SPU sections under the lock-line lock touch such a page before taking the
     * lock (spu_lockline_lock_resident, patch 0071), so they never wait on the
     * pager while holding it. */
    spu_pf_unmapped_hook = ps3_pf_page_unmapped;
#ifdef _WIN32
    if (!slot->win_atomic) {
        ps3_win_vm_materialize_range(rs, re - rs);
        for (uint32_t p = 0; p < pages; p++)
            if (!slot->mapped[p]) host_protect(rs + p * MM_PAGE, MM_PAGE, 0);
    }
#else
    for (uint32_t p = 0; p < pages; p++)
        if (!slot->mapped[p]) host_protect(rs + p * MM_PAGE, MM_PAGE, 0);
#endif
    mm_unlock();
    fprintf(stderr, "[pf] page-fault notification for 0x%08X-0x%08X -> queue %u%s\n", rs, re, qid,
#ifdef _WIN32
            slot->win_atomic ? " (atomic placeholder)" : " (VirtualProtect)"
#else
            ""
#endif
    );
    return CELL_OK;
}

/* lv2 57: sys_ppu_thread_recover_page_fault(u64 thread_id) */
int64_t sys_ppu_thread_recover_page_fault(ppu_context* ctx)
{
    uint64_t tid = LV2_ARG_U64(ctx, 0) & 0xFFFFFFFFull;
    /* A detached slot (its host thread already went on) answers first: its
     * event was sent first, and the pager answers events in order. */
    if (!tid) return (int64_t)(int32_t)CELL_EINVAL;
    for (int pass = 0; pass < 2; pass++) {
        if (pass) PF_TEST_HOOK(0, -1);
        for (int i = 0; i < PF_FAULT_MAX; i++) {
            pf_fault* f = &s_fault[i];
            if ((__atomic_load_n(&f->tid, __ATOMIC_ACQUIRE) & 0xFFFFFFFFull) != tid) continue;
            /* Each CAS below is made against a word read AFTER the tid was seen
             * to match again (batch 9 review m3). A claimant stores its tid
             * before its WAITING word (release), so a word read here that is a
             * newer claim's shows that claim's tid on the re-read; and a free and
             * re-claim after the read moves the claim count, so the CAS fails. */
            if (!pass) {   /* detached: nobody waits on it, free the slot */
                uint32_t w = __atomic_load_n(&f->state, __ATOMIC_ACQUIRE);
                if ((__atomic_load_n(&f->tid, __ATOMIC_ACQUIRE) & 0xFFFFFFFFull) != tid) continue;
                if (PF_STATE(w) == PF_DETACHED && pf_cas_word(f, w, PF_FREEING)) { pf_free(f); return CELL_OK; }
                continue;
            }
            /* Pass 1 takes a waiting slot, or a detached one: its host thread
             * may have detached after pass 0 looked, or between the read and
             * the CAS here (batch 8 review I-1). A failed CAS means the state
             * moved (WAITING to DETACHED or ORPHANED): look again. Bounded:
             * a slot's state only moves forward until it is freed. */
            for (;;) {
                uint32_t w = __atomic_load_n(&f->state, __ATOMIC_ACQUIRE), st = PF_STATE(w);
                if ((__atomic_load_n(&f->tid, __ATOMIC_ACQUIRE) & 0xFFFFFFFFull) != tid) break;
                PF_TEST_HOOK(1, i);
                if (st == PF_WAITING) {
                    if (pf_cas_word(f, w, PF_RECOVERED)) return CELL_OK;
                } else if (st == PF_DETACHED) {
                    if (pf_cas_word(f, w, PF_FREEING)) { pf_free(f); return CELL_OK; }
                } else {
                    break;     /* recovered, orphaned or being freed: not ours to answer */
                }
            }
        }
    }
    return (int64_t)(int32_t)CELL_EINVAL;
}

/* The queue a page-fault area names is being destroyed: forget it, so a later
 * fault there stops the process instead of sending its event to whichever
 * queue reuses the id (lv2 disconnects the notification's port; review M-4). */
void ps3_pf_queue_destroyed(uint32_t queue_id)
{
    for (int i = 0; i < PF_AREA_MAX; i++)
        if (__atomic_load_n(&s_area[i].end, __ATOMIC_ACQUIRE) && s_area[i].queue_id == queue_id)
            __atomic_store_n(&s_area[i].queue_id, 0, __ATOMIC_RELEASE);
    /* Threads whose events are still queued there wait for a 57 that cannot
     * come: a waiting one takes the abort path (or goes on, a host thread whose
     * page is mapped); a detached slot is freed (batch 7 review M-2). An event
     * the pager has already received is left alone: its 57 may still come.
     * Called by the destroy with the queue's lock held, before its events are
     * dropped. */
    if (!queue_id || queue_id > SYS_EVENT_QUEUE_MAX) return;
    const sys_event_queue_info* q = &g_sys_event_queues[queue_id - 1];
    /* addr and qid are read without synchronising with a thread claiming the
     * slot (batch 8 review M-4): between its tid claim and its `qid = 0` store
     * they may still be a previous fault's. That is harmless: acting needs a
     * queued event matching that stale addr AND the new tid, and the CASes
     * below only move a slot that is WAITING or DETACHED. */
    for (int i = 0; i < PF_FAULT_MAX; i++) {
        pf_fault* f = &s_fault[i];
        uint64_t tid = __atomic_load_n(&f->tid, __ATOMIC_ACQUIRE);
        if (!tid || __atomic_load_n(&f->qid, __ATOMIC_ACQUIRE) != queue_id) continue;
        int queued = 0;
        for (int k = 0; k < q->count && q->capacity > 0 && !queued; k++) {
            const sys_event_t* e = &q->buffer[(q->head + k) % q->capacity];
            queued = e->source == SYS_MEMORY_PAGE_FAULT_EVENT_KEY && e->data1 == f->addr &&
                     (e->data2 & 0xFFFFFFFFull) == (tid & 0xFFFFFFFFull);
        }
        if (!queued) continue;
        if (!pf_cas_state(f, PF_WAITING, PF_ORPHANED) && pf_cas_state(f, PF_DETACHED, PF_FREEING))
            pf_free(f);
    }
}

/* lv2 198: sys_spu_thread_recover_page_fault(u32 id). An SPU thread's access to
 * an unmapped page of an area does wait here (since patch 0070), but as a thread
 * with no PPU identity: its event carries the PPU type under a host fault id, the
 * pager answers it with 57, and the thread goes on as soon as the page is mapped,
 * not at the pager's recover call as lv2 resumes an SPU thread. That is right for
 * a pager that maps a page only once it is filled (Gran Turismo 6's fills a
 * staging page first). No SPU thread id is ever suspended, so 198 has none. */
int64_t sys_spu_thread_recover_page_fault(ppu_context* ctx)
{
    (void)ctx;
    return (int64_t)(int32_t)CELL_EINVAL;
}

void sys_mmapper_pf_init(lv2_syscall_table* tbl)
{
    lv2_syscall_register(tbl, 327, sys_mmapper_enable_page_fault_notification);
    lv2_syscall_register(tbl, 57,  sys_ppu_thread_recover_page_fault);
    lv2_syscall_register(tbl, 198, sys_spu_thread_recover_page_fault);
}
