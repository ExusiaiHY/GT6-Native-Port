/* Patch 0071 (GT6 port batch 12 review I-2): an SPU section that holds the
 * lock-line lock never waits on a title's pager. Since patch 0070 an SPU access
 * to an unmapped page of a page-fault area (lv2 327) faults to the pager and
 * waits for its map; taken under the lock, a pager that needs the lock before it
 * maps (any reservation or coherent store on its way) waited for ever.
 * spu_lockline_lock_resident touches the range first, outside the lock.
 * Patch 0072 (batch 13 review M-1): the retry branch, a page the pager unmaps
 * after the touch and before the lock is touched again with the lock dropped.
 * Built by tools/test_spu_lockline_page_fault.py with sys_event.c,
 * sys_memory.c, sys_mmapper_pf.c and spu_coherency.c. */
#include "../runtime/syscalls/sys_event.h"
#include "../runtime/syscalls/sys_memory.h"
#include "../runtime/syscalls/sys_mmapper_pf.h"
#include "../runtime/spu/spu_coherency.h"
#include "../runtime/platform/win32_compat.h"
#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <signal.h>
#include <unistd.h>
#include <sys/wait.h>

/* Runtime data and hooks the files refer to; inert here. */
uint8_t* vm_base;
uint32_t ppu_vm_size;
uint32_t ppu_hle_inject_base = 0x20000000u;
uint32_t g_spu_pending_evt[3];
int      g_spu_pending_evt_valid;
PPU_THREAD_LOCAL ppu_context* g_active_ctx;
size_t spu_elf_image_size(const uint8_t* e, size_t m) { (void)e; (void)m; return 0; }
int spu_workload_dispatch_async(const uint8_t* a, uint32_t b, uint32_t c) { (void)a; (void)b; (void)c; return 0; }
void ydkj_release_pending_threads(void) {}
void ppu_thread_note_block(uint64_t tid) { (void)tid; }
int spu_dispatch_frame_by_queue(uint32_t q, uint32_t f) { (void)q; (void)f; return 0; }
void ppu_dump_guest_stack(ppu_context* c, const char* t) { (void)c; (void)t; }
void ppu_resv_break_line(uint32_t ea) { (void)ea; }
unsigned char g_vm_page_bitmap[65536 / 8];

static PVECTORED_EXCEPTION_HANDLER s_handler;
static void on_fault(int sig, siginfo_t* si, void* uc)
{
    (void)uc;
    EXCEPTION_RECORD er; memset(&er, 0, sizeof er);
    er.ExceptionCode = EXCEPTION_ACCESS_VIOLATION;
    er.NumberParameters = 2;
    er.ExceptionInformation[1] = (ULONG_PTR)(uintptr_t)si->si_addr;
    EXCEPTION_POINTERS ep; memset(&ep, 0, sizeof ep); ep.ExceptionRecord = &er;
    if (s_handler && s_handler(&ep) == EXCEPTION_CONTINUE_EXECUTION) return;
    signal(sig, SIG_DFL);
}
PVOID AddVectoredExceptionHandler(ULONG first, PVECTORED_EXCEPTION_HANDLER h)
{
    (void)first; s_handler = h;
    struct sigaction sa; memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = on_fault; sa.sa_flags = SA_SIGINFO;
    sigaction(SIGSEGV, &sa, NULL); sigaction(SIGBUS, &sa, NULL);
    return (PVOID)h;
}

static int fails;
#define CHECK(c, ...) do { const int ok_ = (c); printf(ok_ ? "[PASS] " : "[FAIL] "); printf(__VA_ARGS__); \
                           printf("\n"); if (!ok_) fails++; } while (0)

#define SCRATCH 0x10000000u
static uint32_t g_area, g_q, g_page;
static uint32_t rd32(uint32_t a)
{
    const uint8_t* p = (const uint8_t*)vm_to_host(a);
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}
static uint64_t rd64(uint32_t a) { return ((uint64_t)rd32(a) << 32) | rd32(a + 4); }

/* The "SPU": a host thread (no PPU identity) reading one line under the lock. */
static int g_resident;
static volatile uint32_t g_seen = 0xFFFFFFFFu;
static void* spu_side(void* arg)
{
    (void)arg;
    g_active_ctx = NULL;
    if (g_resident) spu_lockline_lock_resident(g_page + 0x80, 128);
    else            spu_lockline_lock();
    g_seen = *(volatile uint32_t*)vm_to_host(g_page + 0x80);
    spu_lockline_unlock();
    return NULL;
}

/* The pager takes the lock-line lock before it maps (as a reservation or a
 * coherent store on its way would), then maps a patterned object and recovers. */
static int pager_once(void)
{
    ppu_context c; memset(&c, 0, sizeof c);
    c.gpr[3] = g_q; c.gpr[4] = SCRATCH + 0x100; c.gpr[5] = 0;
    if (sys_event_queue_receive(&c) != CELL_OK) return 1;
    uint64_t addr = rd64(SCRATCH + 0x108), src = rd64(SCRATCH + 0x110);
    if ((uint32_t)addr != g_page + 0x80) return 2;
    spu_lockline_lock();
    uint32_t obj = ps3_mm_object_create(0x10000);
    int rc = ps3_mm_map(g_page, obj);
    *(volatile uint32_t*)vm_to_host(g_page + 0x80) = 0x5EED0071u;
    spu_lockline_unlock();
    if (rc != CELL_OK) return 3;
    memset(&c, 0, sizeof c);
    c.gpr[3] = src & 0xFFFFFFFFu;
    sys_ppu_thread_recover_page_fault(&c);
    return 0;
}

/* The retry round: the page hook unmaps the page (as the pager may at any
 * time) on its first check under the lock, so the section must drop the lock,
 * fault again and wait for a second map. */
static int (*s_real_hook)(uint32_t);
static volatile int s_hook_calls, s_unmapped_once;
static int unmap_once_hook(uint32_t addr)
{
    const int n = __atomic_add_fetch(&s_hook_calls, 1, __ATOMIC_ACQ_REL);
    if (n == 2 && !s_unmapped_once) {
        uint32_t id = 0;
        s_unmapped_once = ps3_mm_unmap(g_page, &id) == CELL_OK;
    }
    return s_real_hook(addr);
}

/* One round in a child process (the old lock deadlocks, so it must be killable). */
static int round_in_child(int resident)
{
    fflush(stdout); fflush(stderr);
    pid_t pid = fork();
    if (pid == 0) {
        alarm(5);
        g_resident = resident;
        if (resident == 2) { s_real_hook = spu_pf_unmapped_hook; spu_pf_unmapped_hook = unmap_once_hook; }
        pthread_t t;
        pthread_create(&t, NULL, spu_side, NULL);
        int prc = pager_once();
        if (!prc && resident == 2) prc = pager_once();   /* the second fault, after the unmap */
        pthread_join(t, NULL);
        if (resident == 2 && (!s_unmapped_once || s_hook_calls < 4)) _exit(30);
        _exit(prc ? 10 + prc : (g_seen == 0x5EED0071u ? 0 : 20));
    }
    int st = 0;
    waitpid(pid, &st, 0);
    return st;
}

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    assert(vm_init() == CELL_OK);
    assert(vm_commit(SCRATCH, 0x10000) == CELL_OK);
    {   ppu_context c; memset(&c, 0, sizeof c);
        c.gpr[3] = 0x1000000; c.gpr[4] = 0; c.gpr[5] = 0x10000000; c.gpr[6] = SCRATCH;
        assert(sys_mmapper_allocate_address(&c) == CELL_OK);
        g_area = rd32(SCRATCH);
    }
    {   ppu_context c; memset(&c, 0, sizeof c);
        c.gpr[3] = SCRATCH + 8; c.gpr[4] = 0; c.gpr[5] = 0x7171; c.gpr[6] = 16;
        assert(sys_event_queue_create(&c) == CELL_OK);
        g_q = rd32(SCRATCH + 8);
    }
    {   ppu_context c; memset(&c, 0, sizeof c);
        c.gpr[3] = g_area; c.gpr[4] = g_q;
        CHECK(sys_mmapper_enable_page_fault_notification(&c) == CELL_OK, "327 arms the area");
    }
    g_page = g_area + 0x30000;
    CHECK(spu_pf_unmapped_hook != NULL, "327 installs the lock-line page hook");
    CHECK(ps3_pf_page_unmapped(g_page), "the page is unmapped");

    int st = round_in_child(0);
    CHECK(WIFSIGNALED(st) && WTERMSIG(st) == SIGALRM,
          "the hazard: a section that faults under the plain lock-line lock never finishes when the pager needs the lock (status 0x%X)", st);
    st = round_in_child(1);
    CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0,
          "spu_lockline_lock_resident: the fault resolves before the lock, the pager maps, the section reads its data (status 0x%X)", st);
    st = round_in_child(2);
    CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0,
          "retry: a page unmapped between the touch and the lock is touched again with the lock dropped; the pager maps it twice (status 0x%X)", st);
    {   /* No area armed for the range: plain lock, no touch. */
        spu_lockline_lock_resident(SCRATCH, 128);
        spu_lockline_unlock();
        CHECK(1, "a range outside any page-fault area takes the lock directly");
    }
    if (fails) { printf("%d check(s) failed\n", fails); return 1; }
    puts("test_spu_lockline_page_fault: OK");
    return 0;
}
