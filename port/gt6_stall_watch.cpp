// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * A read-only watch on the double-buffered object GT6's race stall spins on (batch 22,
 * diagnosis only; off unless PS3_GT6_STALL_WATCH=<period ms> is set).
 *
 * In the stalled races (batch 21) one PPU thread spins in func_00B321F0, called by
 * func_00C3994C with r3 = 0x017C1900 + 0x80 and r4 = the buffer index it just switched to
 * (0x017C1900+0xD4, toggled 0/1). func_00B321F0 reads B = [0x017C1980], then for buffer i an
 * entry of eight 16-bit words at B+0x40+16*i: word 0 is a position (h), words 1-7 are seven
 * counters, and the loop waits until the smallest counter reaches h plus the run of filled
 * 8-byte records after record h in the table at [B+0x30+4*i].
 *
 * This thread reads (never writes) that state every period and prints a line when it
 * changes, so a stalled run shows which counter stopped and what it stopped at. Reads go
 * through mach_vm_read_overwrite, so a guest page that is not mapped returns an error
 * instead of faulting the game.
 */
#include "ppu_recomp.h"
#include "ps3emu/thread_name.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#ifdef __APPLE__
#  include <TargetConditionals.h>
#endif
#include <mach/mach.h>
#if !(defined(__APPLE__) && TARGET_OS_IPHONE)
#  include <mach/mach_vm.h>
#endif
#include <pthread.h>
#include <unistd.h>
#endif
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

namespace {

unsigned s_period_ms;
uint32_t s_spurs;

bool peek(uint32_t ea, void* out, size_t n)
{
    if (!vm_base) return false;
#ifdef _WIN32
    SIZE_T got = 0;
    return ReadProcessMemory(GetCurrentProcess(), vm_base + ea, out, n, &got) != 0 && got == n;
#elif defined(__APPLE__) && TARGET_OS_IPHONE
    vm_size_t got = 0;
    return vm_read_overwrite(mach_task_self(), (vm_address_t)(uintptr_t)(vm_base + ea),
                             n, (vm_address_t)(uintptr_t)out, &got) == KERN_SUCCESS &&
           got == n;
#else
    mach_vm_size_t got = 0;
    return mach_vm_read_overwrite(mach_task_self(), (mach_vm_address_t)(uintptr_t)(vm_base + ea),
                                  n, (mach_vm_address_t)(uintptr_t)out, &got) == KERN_SUCCESS &&
           got == n;
#endif
}

uint32_t be32(const uint8_t* p) { return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; }
uint16_t be16(const uint8_t* p) { return (uint16_t)(p[0] << 8 | p[1]); }

void watch_loop()
{
    ps3_thread_name("gt6 stall watch");
    const uint32_t obj = 0x017C1900u;
    char last[1024] = "";
    unsigned ticks = 0, same = 0;
    for (;;) {
#ifdef _WIN32
        Sleep(s_period_ms);
#else
        usleep(s_period_ms * 1000u);
#endif
        ticks++;
        uint8_t o[0x100];
        if (!peek(obj, o, sizeof o)) continue;
        const uint32_t b = be32(o + 0x80), idx = be32(o + 0xD4);
        char line[1024];
        int p = snprintf(line, sizeof line, "idx=%u B=0x%08X B4=0x%08X B8=0x%08X", idx, b,
                         be32(o + 0x84), be32(o + 0x88));
        uint8_t bb[0x60];
        if (b && peek(b, bb, sizeof bb)) {
            p += snprintf(line + p, sizeof line - p, " [B+8]=0x%08X", be32(bb + 8));
            for (int i = 0; i < 2; i++) {
                const uint8_t* e = bb + 0x40 + 16 * i;
                const uint32_t tab = be32(bb + 0x30 + 4 * i);
                const uint16_t h = be16(e);
                p += snprintf(line + p, sizeof line - p, " | buf%d h=%u c=", i, h);
                for (int k = 1; k < 8; k++)
                    p += snprintf(line + p, sizeof line - p, "%u%s", be16(e + 2 * k), k < 7 ? "," : "");
                uint8_t rec[8 * 6];
                if (tab && peek(tab + 8u * h, rec, sizeof rec)) {
                    p += snprintf(line + p, sizeof line - p, " tab=0x%08X rec[h..]=", tab);
                    for (int r = 0; r < 6; r++)
                        p += snprintf(line + p, sizeof line - p, "%04X/%04X/%08X ", be16(rec + 8 * r),
                                      be16(rec + 8 * r + 2), be32(rec + 8 * r + 4));
                }
            }
        }
        // A line when the state changes, and a heartbeat every 50 periods.
        const bool changed = strcmp(line, last) != 0;
        if (changed || ticks % 50 == 0) {
            fprintf(stderr, "[stall-watch] t=%u %s\n", ticks, line);
            strncpy(last, line, sizeof last - 1);
        }
        // Unchanged for 8 periods with records in flight: dump the object's whole
        // 0x100 bytes and both tables' first records, once per still spell.
        same = changed ? 0 : same + 1;
        if (same == 8) {
            char d[2048];
            int q = snprintf(d, sizeof d, "[stall-watch] still at t=%u; 0x%08X:", ticks, obj);
            for (int i = 0; i < 0x100; i += 4) q += snprintf(d + q, sizeof d - q, "%s%08X",
                                                          i % 16 ? " " : (i ? " | " : " "), be32(o + i));
            fprintf(stderr, "%s\n", d);
            // PS3_GT6_STALL_WATCH_SPURS=<ea>: the SPURS instance's first 0x100 bytes too
            // (ready counts, contention, states, signal of the workloads).
            if (s_spurs) {
                uint8_t sp[0x100];
                if (peek(s_spurs, sp, sizeof sp)) {
                    q = snprintf(d, sizeof d, "[stall-watch]   spurs 0x%08X:", s_spurs);
                    for (int i = 0; i < 0x100; i += 4)
                        q += snprintf(d + q, sizeof d - q, "%s%08X", i % 16 ? " " : (i ? " | " : " "),
                                      be32(sp + i));
                    fprintf(stderr, "%s\n", d);
                }
            }
            // The RSX side: the GCM control register (put, get, reference) and GT6's
            // user-handler queue ([0x017E7DF4]; its +0xC is the next node the handler
            // pops: {next, callback, argument}), followed for up to 8 nodes.
            {
                uint8_t c[12];
                if (peek(ppu_hle_inject_base + 0x2000u, c, sizeof c))
                    fprintf(stderr, "[stall-watch]   gcm control put=0x%08X get=0x%08X ref=0x%08X\n",
                            be32(c), be32(c + 4), be32(c + 8));
                uint8_t qp[4], qd[0x20];
                if (peek(0x017E7DF4u, qp, 4) && be32(qp) && peek(be32(qp), qd, sizeof qd)) {
                    q = snprintf(d, sizeof d, "[stall-watch]   user queue 0x%08X:", be32(qp));
                    for (int i = 0; i < 0x20; i += 4) q += snprintf(d + q, sizeof d - q, " %08X", be32(qd + i));
                    uint32_t node = be32(qd + 0xC);
                    for (int n = 0; n < 8 && node; n++) {
                        uint8_t nd[12];
                        if (!peek(node, nd, sizeof nd)) break;
                        q += snprintf(d + q, sizeof d - q, " | node 0x%08X: %08X %08X %08X", node,
                                      be32(nd), be32(nd + 4), be32(nd + 8));
                        node = be32(nd);
                    }
                    fprintf(stderr, "%s\n", d);
                }
            }
            for (int i = 0; i < 2 && b; i++) {
                uint8_t bb2[0x40];
                if (!peek(b + 0x30, bb2, 8)) break;
                const uint32_t tab = be32(bb2 + 4 * i);
                uint8_t rec[8 * 64];
                if (!tab || !peek(tab, rec, sizeof rec)) continue;
                // Each type-5 record names a guest word (the records' wait targets): show them.
                for (int r = 0; r < 64; r++) {
                    if (be16(rec + 8 * r + 2) != 5) continue;
                    const uint32_t t = be32(rec + 8 * r + 4);
                    uint8_t w[32];
                    if (!peek(t & ~15u, w, sizeof w)) continue;
                    fprintf(stderr, "[stall-watch]   tab%d[%d] type 5 -> 0x%08X: %08X %08X %08X %08X"
                                    " %08X %08X %08X %08X (at 0x%08X)\n", i, r, t, be32(w), be32(w + 4),
                            be32(w + 8), be32(w + 12), be32(w + 16), be32(w + 20), be32(w + 24),
                            be32(w + 28), t & ~15u);
                }
                q = snprintf(d, sizeof d, "[stall-watch]   tab%d 0x%08X:", i, tab);
                for (int r = 0; r < 64 && q < (int)sizeof d - 24; r++) {
                    if (!be16(rec + 8 * r + 2) && !be16(rec + 8 * r) && !be32(rec + 8 * r + 4)) continue;
                    q += snprintf(d + q, sizeof d - q, " [%d]%04X/%04X/%08X", r, be16(rec + 8 * r),
                                  be16(rec + 8 * r + 2), be32(rec + 8 * r + 4));
                }
                fprintf(stderr, "%s\n", d);
            }
        }
    }
}

#ifdef _WIN32
DWORD WINAPI watch_thread_win(LPVOID) { watch_loop(); return 0; }
#else
void* watch_thread(void*) { watch_loop(); return nullptr; }
#endif

}  // namespace

void gt6_stall_watch_start()
{
    const char* e = getenv("PS3_GT6_STALL_WATCH");
    if (!e || !*e) return;
    s_period_ms = (unsigned)atoi(e);
    if (s_period_ms < 10) s_period_ms = 10;
    if (const char* sp = getenv("PS3_GT6_STALL_WATCH_SPURS")) s_spurs = (uint32_t)strtoul(sp, nullptr, 16);
    fprintf(stderr, "[stall-watch] on, every %u ms (read only)\n", s_period_ms);
#ifdef _WIN32
    HANDLE h = CreateThread(NULL, 0, watch_thread_win, NULL, 0, NULL);
    if (h) CloseHandle(h);
#else
    pthread_t t;
    pthread_create(&t, nullptr, watch_thread, nullptr);
    pthread_detach(t);
#endif
}
