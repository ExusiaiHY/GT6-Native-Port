// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * A write watch on a guest range that sees every writer (D95, diagnosis only).
 *
 * PPU_WWATCH sees stores of the lifted PPU code, SPU_DMA_RANGE the SPU's DMA. Neither sees a
 * copy done by host code for the guest: an HLE library call, a file read, the RSX engines of
 * the FIFO walker. GT6's car textures in RSX local memory stayed zero with no writer found by
 * the first two (batch 7), so this one asks the host: PS3_PAGE_GUARD=<lo>-<hi> (guest EAs, hex)
 * makes those host pages read-only from PS3_PAGE_GUARD_DELAY seconds on (default 5). A write
 * into one faults; the handler logs the guest address, the host code (its symbol, and for a
 * lifted function the guest function), the thread and the guest PPU context's LR, makes the
 * page writable again and lets the store run. Every PS3_PAGE_GUARD_REARM seconds (default 5)
 * the whole range is made read-only again, so a page reports only its FIRST writer in each
 * period (others in the same page and period are not seen), up to PS3_PAGE_GUARD_MAX lines in
 * all (default 400).
 *
 * Seen: lifted PPU stores, SPU DMA, HLE copies and the walker's copy engines (all user-mode
 * writes through vm_base), and cellFs reads (ppu_fs.cpp's fs_prefault touches the pages
 * first). NOT seen (batch 8 review I-1): lv2 sys_fs_read and every other vm_commit caller
 * (sys_memory, sys_vm, cellSaveData): vm_commit's mprotect makes the pages writable without
 * a fault and the kernel's write is silent; the next re-arm closes them again, so such a
 * write hides at most one period. Nor a read that was asked for and failed: it writes
 * nothing.
 *
 * Risks (batch 9 review M-2): a re-arm while ANY kernel copy into the range is in flight
 * (a cellFs read or AIO between fs_prefault and the host read(), an lv2 read, any host
 * read()/recv() into guest memory) makes that copy fail with EFAULT, a short read the game
 * sees: the guard can change what it watches. A range over a page-fault area (GT6's
 * demand-paged heaps at 0x40000000-0x4FFFFFFF and 0xA0000000-0xAFFFFFFF, sys_mmapper_pf.c)
 * is made readable on arm and writable on disarm, which bypasses GT6's pager; the guard
 * warns when asked for one. The handler calls fprintf, dladdr, backtrace and pthread_getname_np, which are
 * not async-signal-safe; acceptable for a diagnostic that is off unless PS3_PAGE_GUARD is set.
 */
#include "ppu_recomp.h"
#include "win32_compat.h"
#include "ps3emu/thread_name.h"

#ifdef _WIN32
#include <dbghelp.h>
#else
#include <dlfcn.h>
#include <execinfo.h>
#include <pthread.h>
#include <sys/mman.h>
#include <unistd.h>
#endif
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern "C" PPU_THREAD_LOCAL ppu_context* g_active_ctx;
extern "C" uint32_t ppu_prof_resolve_host(void* ra);

namespace {

uintptr_t s_lo, s_hi;            // host addresses, page-aligned
size_t s_page;
uint32_t s_guest_lo;
volatile int s_armed;
volatile int s_lines, s_max = 400;
size_t s_pages;

bool pg_protect(void* addr, size_t len, bool rw)
{
#ifdef _WIN32
    DWORD old = 0;
    return VirtualProtect(addr, len, rw ? PAGE_READWRITE : PAGE_READONLY, &old) != 0;
#else
    return mprotect(addr, len, rw ? (PROT_READ | PROT_WRITE) : PROT_READ) == 0;
#endif
}

LONG WINAPI guard_handler(EXCEPTION_POINTERS* ep)
{
    if (!s_armed || ep->ExceptionRecord->ExceptionCode != EXCEPTION_ACCESS_VIOLATION ||
        ep->ExceptionRecord->NumberParameters < 2 || !ep->ExceptionRecord->ExceptionInformation[0])
        return EXCEPTION_CONTINUE_SEARCH;
    const uintptr_t a = (uintptr_t)ep->ExceptionRecord->ExceptionInformation[1];
    if (a < s_lo || a >= s_hi) return EXCEPTION_CONTINUE_SEARCH;
    const size_t pg = (a - s_lo) / s_page;
    // If the page cannot be opened the store would fault again forever (batch 9 review M-1).
    if (!pg_protect((void*)(s_lo + pg * s_page), s_page, true))
        return EXCEPTION_CONTINUE_SEARCH;
    const int line = __atomic_fetch_add((int*)&s_lines, 1, __ATOMIC_RELAXED);
    if (line < s_max) {
#if defined(_WIN32) && (defined(_M_X64) || defined(__x86_64__))
        void* pc = (void*)(uintptr_t)ep->ContextRecord->Rip;
        const char* sym = "?";
        unsigned long off = 0;
        const uint32_t gfn = ppu_prof_resolve_host(pc);
        char tname[64] = "";
        snprintf(tname, sizeof tname, "tid:%lu", (unsigned long)GetCurrentThreadId());
#else
        void* pc = (void*)(uintptr_t)ep->ContextRecord->Pc;
        Dl_info di;
        const char* sym = (dladdr(pc, &di) && di.dli_sname) ? di.dli_sname : "?";
        unsigned long off = (unsigned long)((uintptr_t)pc - (uintptr_t)(di.dli_saddr ? di.dli_saddr : pc));
        // A guest function only for lifted code (func_*); anything else resolves to noise.
        const uint32_t gfn = strncmp(sym, "func_", 5) == 0 ? ppu_prof_resolve_host(pc) : 0u;
        char tname[64] = "";
        pthread_getname_np(pthread_self(), tname, sizeof tname);
#endif
        const ppu_context* c = g_active_ctx;
        fprintf(stderr, "[page-guard] write guest 0x%08X by host %s+0x%lx (guest fn 0x%08X), thread '%s',"
                        " ppu lr 0x%08X r3 0x%08X r4 0x%08X r5 0x%08X\n",
                (unsigned)(a - (uintptr_t)vm_base), sym, off,
                gfn, tname,
                c ? (unsigned)c->lr : 0u, c ? (unsigned)c->gpr[3] : 0u,
                c ? (unsigned)c->gpr[4] : 0u, c ? (unsigned)c->gpr[5] : 0u);
#ifndef _WIN32
        // The host call chain for the first hits: which library call or engine did it.
        if (line < 24) {
            void* bt[16];
            const int n = backtrace(bt, 16);
            for (int i = 1; i < n; i++) {
                Dl_info bi;
                const char* bs = (dladdr(bt[i], &bi) && bi.dli_sname) ? bi.dli_sname : "?";
                fprintf(stderr, "[page-guard]   #%d %s (guest fn 0x%08X)\n", i, bs,
                        strncmp(bs, "func_", 5) == 0 ? ppu_prof_resolve_host(bt[i]) : 0u);
            }
        }
#endif
    }
    return EXCEPTION_CONTINUE_EXECUTION;
}

void guard_loop()
{
    ps3_thread_name("gt6 page guard");
    const char* d = getenv("PS3_PAGE_GUARD_DELAY");
    const char* r = getenv("PS3_PAGE_GUARD_REARM");
    const unsigned delay = d ? (unsigned)atoi(d) : 5u, rearm = r ? (unsigned)atoi(r) : 5u;
    Sleep(delay * 1000u);
    s_armed = 1;   // before the pages go read-only: a write in between must find the handler armed
    if (!pg_protect((void*)s_lo, s_hi - s_lo, false)) {
        fprintf(stderr, "[page-guard] protect (arm) failed\n");
        s_armed = 0;
        return;
    }
    fprintf(stderr, "[page-guard] armed on guest 0x%08X-0x%08X (%zu pages of %zu bytes)\n",
            s_guest_lo, (unsigned)(s_guest_lo + (s_hi - s_lo)), s_pages, s_page);
    if (!rearm) return;
    for (;;) {
        Sleep(rearm * 1000u);
        if (s_lines >= s_max) {
            fprintf(stderr, "[page-guard] %d lines: disarmed\n", s_lines);
            pg_protect((void*)s_lo, s_hi - s_lo, true);
            s_armed = 0;
            return;
        }
        // The whole range, not only the pages seen written: a vm_commit (lv2 sys_fs_read,
        // the memory calls) opens pages without a fault (batch 8 review I-1).
        if (!pg_protect((void*)s_lo, s_hi - s_lo, false))
            fprintf(stderr, "[page-guard] protect (re-arm) failed\n");
    }
}

#ifdef _WIN32
DWORD WINAPI guard_thread_win(LPVOID) { guard_loop(); return 0; }
#else
void* guard_thread(void*) { guard_loop(); return nullptr; }
#endif

}  // namespace

void gt6_page_guard_start()
{
    const char* e = getenv("PS3_PAGE_GUARD");
    if (!e || !vm_base) return;
    char* end = nullptr;
    const unsigned long lo = strtoul(e, &end, 16);
    const unsigned long hi = (end && *end == '-') ? strtoul(end + 1, nullptr, 16) : 0;
    if (!hi || hi <= lo) {
        fprintf(stderr, "[page-guard] PS3_PAGE_GUARD=%s: want <lo>-<hi> in hex\n", e);
        return;
    }
    if (const char* m = getenv("PS3_PAGE_GUARD_MAX")) s_max = atoi(m);
#ifdef _WIN32
    SYSTEM_INFO si; GetSystemInfo(&si);
    s_page = (size_t)si.dwPageSize;
#else
    s_page = (size_t)getpagesize();
#endif
    s_lo = ((uintptr_t)vm_base + lo) & ~(uintptr_t)(s_page - 1);
    s_hi = ((uintptr_t)vm_base + hi + s_page - 1) & ~(uintptr_t)(s_page - 1);
    s_guest_lo = (uint32_t)(s_lo - (uintptr_t)vm_base);
    s_pages = (s_hi - s_lo) / s_page;
    // GT6's page-fault areas (batch 9 review M-2): the guard would bypass its pager there.
    if (lo < 0x50000000ul && hi > 0x40000000ul) fprintf(stderr,
        "[page-guard] warning: range overlaps the page-fault area 0x40000000-0x4FFFFFFF\n");
    if (lo < 0xB0000000ul && hi > 0xA0000000ul) fprintf(stderr,
        "[page-guard] warning: range overlaps the page-fault area 0xA0000000-0xAFFFFFFF\n");
    AddVectoredExceptionHandler(1, guard_handler);
#ifdef _WIN32
    HANDLE h = CreateThread(NULL, 0, guard_thread_win, NULL, 0, NULL);
    if (h) CloseHandle(h);
#else
    pthread_t t;
    pthread_create(&t, nullptr, guard_thread, nullptr);
    pthread_detach(t);
#endif
}
