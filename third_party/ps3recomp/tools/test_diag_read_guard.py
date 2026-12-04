#!/usr/bin/env python3
"""Diagnostic guest reads survive guard pages (runtime/ppu/ppu_loader.cpp).

The unresolved-indirect-call report dumps the caller's stack, its objects and
a whole-RAM scan. It read guest memory raw, so on POSIX a scan up a shallow
stack ran into the guard page of the next stack and the report itself killed
the title with SIGBUS (Gran Turismo 6: a worker on a 16 KB stack).

Builds the real ppu_dump_readable / ppu_diag_read32 (pulled verbatim out of
ppu_loader.cpp) over a guest arena with one PROT_NONE page and checks:
  - words on readable pages read back big-endian;
  - a word on the guard page reads as 0 instead of faulting, on first and
    later reads (the cached unreadable page);
  - a scan across all four pages returns every readable word and 0 for the
    guard page's;
  - a word that straddles into the guard page, and one past the arena, read 0.
POSIX only (the probe is a no-op on Windows, whose demand-commit handler
covers these reads).
"""
import os
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]


def extract(src):
    a = src.index('static bool ppu_dump_readable(uint32_t ea, uint32_t n)')
    m = src.index('static uint32_t ppu_diag_read32(', a)
    i = src.index('{', m) + 1
    depth = 1
    while depth:
        depth += {'{': 1, '}': -1}.get(src[i], 0)
        i += 1
    return src[a:i]


HARNESS = r'''
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <sys/mman.h>
#include <unistd.h>
static uint8_t* vm_base;
static uint32_t ppu_vm_size;
static uint32_t vm_host_page_size(void) { return (uint32_t)getpagesize(); }
static int vm_oob(uint32_t a, uint32_t n) { return (uint64_t)a + n > ppu_vm_size; }
%s
static int fails = 0;
#define CHECK(c, ...) do { const bool ok_ = (c); printf(ok_ ? "[PASS] " : "[FAIL] "); printf(__VA_ARGS__); printf("\n"); if (!ok_) fails++; } while (0)
static void put(uint32_t ea, uint32_t v) { uint32_t be = __builtin_bswap32(v); memcpy(vm_base + ea, &be, 4); }
int main() {
    setvbuf(stdout, NULL, _IONBF, 0);
    const uint32_t pg = vm_host_page_size();
    ppu_vm_size = 4 * pg;
    vm_base = (uint8_t*)mmap(NULL, ppu_vm_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    for (uint32_t a = 0; a < ppu_vm_size; a += 4) put(a, 0x10000000u + a);
    mprotect(vm_base + 2 * pg, pg, PROT_NONE);            /* the guard page */
    ppu_diag_cache c;
    CHECK(ppu_diag_read32(c, pg + 8) == 0x10000000u + pg + 8, "a readable word reads back big-endian");
    CHECK(ppu_diag_read32(c, 2 * pg + 16) == 0, "a word on the guard page reads 0, no fault");
    CHECK(ppu_diag_read32(c, 2 * pg + 20) == 0, "and again from the cached unreadable page");
    uint32_t bad = 0, good = 0;
    for (uint32_t a = 0; a < ppu_vm_size; a += 4) {
        const uint32_t v = ppu_diag_read32(c, a);
        if (a >= 2 * pg && a < 3 * pg) bad += v != 0; else good += v == 0x10000000u + a;
    }
    CHECK(bad == 0 && good == 3 * pg / 4, "a scan over all pages: %%u readable words right, %%u guard words non-zero", good, bad);
    CHECK(ppu_diag_read32(c, 2 * pg - 2) == 0, "a word straddling into the guard page reads 0");
    CHECK(ppu_diag_read32(c, ppu_vm_size) == 0, "a word past the arena reads 0");
    printf("%%s (%%d failed)\n", fails ? "FAIL" : "PASS", fails);
    return fails ? 1 : 0;
}
'''


def main():
    if os.name == 'nt':
        print('SKIP: POSIX only')
        return
    cxx = os.environ.get('CXX') or shutil.which('c++') or shutil.which('g++') or shutil.which('clang++')
    if not cxx:
        print('SKIP: no C++ compiler')
        return
    src = (ROOT / 'runtime/ppu/ppu_loader.cpp').read_text()
    with tempfile.TemporaryDirectory() as tmp:
        c = Path(tmp) / 't.cpp'
        exe = Path(tmp) / 't'
        c.write_text(HARNESS % extract(src))
        r = subprocess.run([cxx, '-std=c++17', '-O1', '-w', str(c), '-o', str(exe)],
                           capture_output=True, text=True)
        if r.returncode:
            print(r.stderr[-3000:])
            raise SystemExit('FAIL: harness did not compile')
        r = subprocess.run([str(exe)], capture_output=True, text=True, timeout=60)
        print(r.stdout, end='')
        if r.returncode:
            raise SystemExit('FAIL: diagnostic reads over a guard page (exit %d)' % r.returncode)


if __name__ == '__main__':
    sys.exit(main())
