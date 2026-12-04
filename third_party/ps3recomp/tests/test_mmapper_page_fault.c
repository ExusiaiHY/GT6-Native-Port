/* lv2 page-fault notification and memory objects through the real
 * runtime/syscalls/sys_mmapper_pf.c (with sys_memory.c and sys_event.c):
 * a guest thread touching an unmapped page of an area with notification is
 * suspended, its pager gets the lv2 event, maps an object and recovers it, and
 * the access then sees the pager's data. Objects keep their contents while
 * unmapped. Built with the three files by tools/test_mmapper_page_fault.py. */
#include "../runtime/syscalls/sys_event.h"
#include "../runtime/syscalls/sys_memory.h"
#include "../runtime/syscalls/sys_mmapper_pf.h"
#include "../runtime/platform/win32_compat.h"
#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <signal.h>
#include <unistd.h>
#include <sys/wait.h>

/* Runtime data and hooks the three files refer to; inert here. */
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
/* runtime/spu/spu_vm_pagemap.c: the SPU DMA guard's committed-page cache (spu_dma.h). */
unsigned char g_vm_page_bitmap[65536 / 8];
/* runtime/spu/spu_coherency.c: the lock-line page hook 327 installs (patch 0071). */
int (*volatile spu_pf_unmapped_hook)(uint32_t addr);
static int dma_known(uint32_t a) { return (g_vm_page_bitmap[(a >> 16) >> 3] >> ((a >> 16) & 7)) & 1; }

/* The port's vectored-handler shim, reduced to the one handler under test. */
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

/* An abort this test expects ends the process with exit status 128 + SIGABRT
 * from a handler instead of dying by the signal, so macOS's crash reporter
 * writes no report for it (it reports every death by SIGABRT/SIGSEGV). */
static void quiet_abort(int sig) { _exit(128 + sig); }

/* fork() with the child's stderr going to a pipe, so the parent can require
 * the diagnostic of the abort it expects: exit status 134 alone would also
 * pass an unrelated assert() or abort() in the child (batch 10 review M-6). */
static pid_t fork_err(int* rd)
{
    int p[2];
    assert(pipe(p) == 0);
    fflush(stdout); fflush(stderr);
    pid_t pid = fork();
    if (pid == 0) { close(p[0]); dup2(p[1], 2); close(p[1]); return 0; }
    close(p[1]);
    *rd = p[0];
    return pid;
}
static int wait_err(pid_t pid, int rd, char* buf, size_t cap)
{
    size_t n = 0; ssize_t r;
    while (n + 1 < cap && (r = read(rd, buf + n, cap - 1 - n)) > 0) n += (size_t)r;
    buf[n] = 0;
    close(rd);
    int st = 0;
    waitpid(pid, &st, 0);
    return st;
}

static int fails;
#define CHECK(c, ...) do { const int ok_ = (c); printf(ok_ ? "[PASS] " : "[FAIL] "); printf(__VA_ARGS__); \
                           printf("\n"); if (!ok_) fails++; } while (0)

static uint32_t rd32(uint32_t a)
{
    const uint8_t* p = (const uint8_t*)vm_to_host(a);
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}
static uint64_t rd64(uint32_t a) { return ((uint64_t)rd32(a) << 32) | rd32(a + 4); }

#define SCRATCH 0x10000000u
static uint32_t g_area, g_q;

static int64_t enable(uint32_t start, uint32_t q)
{
    ppu_context c; memset(&c, 0, sizeof c);
    c.gpr[3] = start; c.gpr[4] = q;
    return sys_mmapper_enable_page_fault_notification(&c);
}
static int64_t recover(uint64_t tid)
{
    ppu_context c; memset(&c, 0, sizeof c);
    c.gpr[3] = tid;
    return sys_ppu_thread_recover_page_fault(&c);
}

/* The guest thread: thread id 7, reads a word in the area's third page. */
static volatile uint32_t g_seen = 0xFFFFFFFFu;
static volatile int g_read_done;
static void* guest(void* arg)
{
    (void)arg;
    ppu_context self; memset(&self, 0, sizeof self);
    self.thread_id = 7;
    g_active_ctx = &self;
    __asm__ volatile("" ::: "memory");   /* the store must precede the faulting load */
    g_seen = *(volatile uint32_t*)vm_to_host(g_area + 0x20010);
    g_read_done = 1;
    return NULL;
}

/* The pager: one event, then map an object holding a pattern and recover. */
static uint64_t g_evt[4];
static uint32_t g_obj;
static volatile int64_t g_recover_rc = 1;
static void* pager(void* arg)
{
    (void)arg;
    ppu_context c; memset(&c, 0, sizeof c);
    c.gpr[3] = g_q; c.gpr[4] = SCRATCH + 0x100; c.gpr[5] = 0;
    if (sys_event_queue_receive(&c) != CELL_OK) return NULL;
    for (int i = 0; i < 4; i++) g_evt[i] = rd64(SCRATCH + 0x100 + 8 * i);
    uint32_t page = (uint32_t)g_evt[1] & ~0xFFFFu;
    g_obj = ps3_mm_object_create(0x10000);
    if (ps3_mm_map(page, g_obj) != CELL_OK) return NULL;
    *(volatile uint32_t*)vm_to_host(page + 0x10) = 0xC0FFEE11u;
    g_recover_rc = recover(g_evt[2] & 0xFFFFFFFFu);
    return NULL;
}


/* Review I-1 and I-2: a full queue, and a thread with no PPU identity. */
static uint32_t g_area2, g_q2;
static volatile uint32_t g_seen2 = 0xFFFFFFFFu, g_seen3 = 0xFFFFFFFFu;
static uint64_t g_evt2[4], g_evt3[4];
static void* guest_full(void* arg)
{
    (void)arg;
    ppu_context self; memset(&self, 0, sizeof self);
    self.thread_id = 9;
    g_active_ctx = &self;
    __asm__ volatile("" ::: "memory");
    g_seen2 = *(volatile uint32_t*)vm_to_host(g_area2 + 0x10010);
    return NULL;
}
static void* host_toucher(void* arg)
{
    (void)arg;
    g_active_ctx = NULL;                  /* an SPU worker or HLE host thread */
    __asm__ volatile("" ::: "memory");
    g_seen3 = *(volatile uint32_t*)vm_to_host(g_area2 + 0x30010);
    return NULL;
}
/* Receive one event into out[], map a patterned object at its page, recover. */
static int64_t serve_one(uint32_t q, uint64_t* out, uint32_t pattern)
{
    ppu_context c; memset(&c, 0, sizeof c);
    c.gpr[3] = q; c.gpr[4] = SCRATCH + 0x200; c.gpr[5] = 0;
    if (sys_event_queue_receive(&c) != CELL_OK) return -1;
    for (int i = 0; i < 4; i++) out[i] = rd64(SCRATCH + 0x200 + 8 * i);
    if (out[0] != SYS_MEMORY_PAGE_FAULT_EVENT_KEY) return 0;   /* the filler */
    uint32_t page = (uint32_t)out[1] & ~0xFFFFu;
    if (ps3_mm_map(page, ps3_mm_object_create(0x10000)) != CELL_OK) return -2;
    *(volatile uint32_t*)vm_to_host(page + 0x10) = pattern;
    return recover(out[2] & 0xFFFFFFFFu);
}

/* Review M-1: a PPU thread and a host thread fault on one page, the PPU
 * thread's event first; the pager's later 57 for the host thread's event is
 * still accepted. Review M-4: a destroyed queue is forgotten. */
static uint32_t g_area3, g_q3;
static volatile uint32_t g_seen4 = 0xFFFFFFFFu, g_seen5 = 0xFFFFFFFFu;
static void* guest_ppu11(void* arg)
{
    (void)arg;
    ppu_context self; memset(&self, 0, sizeof self);
    self.thread_id = 11;
    g_active_ctx = &self;
    __asm__ volatile("" ::: "memory");
    g_seen4 = *(volatile uint32_t*)vm_to_host(g_area3 + 0x20010);
    return NULL;
}
static void* host_toucher3(void* arg)
{
    (void)arg;
    g_active_ctx = NULL;
    __asm__ volatile("" ::: "memory");
    g_seen5 = *(volatile uint32_t*)vm_to_host(g_area3 + 0x20010);
    return NULL;
}
static int64_t receive_into(uint32_t q, uint64_t* out)
{
    ppu_context c; memset(&c, 0, sizeof c);
    c.gpr[3] = q; c.gpr[4] = SCRATCH + 0x300; c.gpr[5] = 0;
    int64_t rc = sys_event_queue_receive(&c);
    for (int i = 0; i < 4; i++) out[i] = rd64(SCRATCH + 0x300 + 8 * i);
    return rc;
}


/* Batch 7 review I-1: the pager's normal order -- map the page, then 57 at
 * once -- races the host thread's own "page mapped, go on". Whichever wins,
 * the slot must come free; 100 rounds on a 64-slot table would run out. */
static uint32_t g_area4, g_q4;
static volatile uint32_t g_round_addr, g_round_seen;
static void* host_round(void* arg)
{
    (void)arg;
    g_active_ctx = NULL;
    __asm__ volatile("" ::: "memory");
    g_round_seen = *(volatile uint32_t*)vm_to_host(g_round_addr);
    return NULL;
}
static void* ppu_round(void* arg)
{
    (void)arg;
    ppu_context self; memset(&self, 0, sizeof self);
    self.thread_id = 13;
    g_active_ctx = &self;
    __asm__ volatile("" ::: "memory");
    g_round_seen = *(volatile uint32_t*)vm_to_host(g_round_addr);
    _exit(0);                             /* reached only if the fault was answered */
    return NULL;
}

/* Batch 9 review m3, forced: PPU threads T (tid 21) and U (tid 22) fault on
 * their own unmapped pages. The hook runs inside 57(T) between its state read
 * and its CAS: it maps T's page, answers T with a second 57, waits for T to
 * free its slot, then starts U and waits for U's event (U has claimed a slot,
 * the one T freed: the lowest free one). */
static uint32_t g_aba_page_t, g_aba_page_u, g_aba_tid;
static volatile uint32_t g_aba_seen_t = 0xFFFFFFFFu, g_aba_seen_u = 0xFFFFFFFFu;
static int g_aba_fired;
static uint64_t g_aba_slot_owner = ~0ull;   /* who holds the slot 57(T) was scanning, once U claimed */
static pthread_t g_aba_t, g_aba_u;
static void* aba_ppu(void* arg)
{
    ppu_context self; memset(&self, 0, sizeof self);
    self.thread_id = (uint32_t)(uintptr_t)arg;
    g_active_ctx = &self;
    __asm__ volatile("" ::: "memory");
    uint32_t page = self.thread_id == 21 ? g_aba_page_t : g_aba_page_u;
    uint32_t v = *(volatile uint32_t*)vm_to_host(page + 0x10);
    if (self.thread_id == 21) g_aba_seen_t = v; else g_aba_seen_u = v;
    return NULL;
}
static void hook_aba(int where, int slot)
{
    if (where != 1 || g_aba_fired) return;
    g_aba_fired = 1;
    ps3_mm_map(g_aba_page_t, ps3_mm_object_create(0x10000));
    *(volatile uint32_t*)vm_to_host(g_aba_page_t + 0x10) = 0x7A7Au;
    if (recover(21) != CELL_OK) return;          /* the duplicate 57 for T */
    pthread_join(g_aba_t, NULL);                 /* T read its page and freed its slot */
    pthread_create(&g_aba_u, NULL, aba_ppu, (void*)(uintptr_t)22);
    uint64_t e[4];
    if (receive_into(g_q4, e) == CELL_OK && (e[2] & 0xFFFFFFFFu) == 22) g_aba_fired = 2;
    g_aba_slot_owner = ps3_pf_test_slot_tid(slot);
}

/* Batch 8 review I-1, forced: the hook runs inside 57 at the window under
 * test; it maps the page and waits until the host thread has detached (it
 * returns from its fault only after the WAITING to DETACHED CAS). */
static int g_hook_where = -1, g_hook_fired;
static pthread_t g_hook_thread;
static uint32_t g_hook_page;
static void hook_detach_now(int where, int slot)
{
    (void)slot;
    if (where != g_hook_where || g_hook_fired) return;
    g_hook_fired = 1;
    ps3_mm_map(g_hook_page, ps3_mm_object_create(0x10000));
    *(volatile uint32_t*)vm_to_host(g_hook_page + 0x10) = 0xD00Du;
    pthread_join(g_hook_thread, NULL);
}

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    assert(vm_init() == CELL_OK);
    assert(vm_commit(SCRATCH, 0x10000) == CELL_OK);

    {   /* sys_mmapper_allocate_address(0x1000000, 0, 0x10000000, out) */
        ppu_context c; memset(&c, 0, sizeof c);
        c.gpr[3] = 0x1000000; c.gpr[4] = 0; c.gpr[5] = 0x10000000; c.gpr[6] = SCRATCH;
        assert(sys_mmapper_allocate_address(&c) == CELL_OK);
        g_area = rd32(SCRATCH);
    }
    {   ppu_context c; memset(&c, 0, sizeof c);
        c.gpr[3] = SCRATCH + 8; c.gpr[4] = 0; c.gpr[5] = 0x7777; c.gpr[6] = 16;
        assert(sys_event_queue_create(&c) == CELL_OK);
        g_q = rd32(SCRATCH + 8);
    }
    CHECK(*(volatile uint32_t*)vm_to_host(g_area + 0x20010) == 0, "before notification the area reads as the flat VM (zero)");

    CHECK((uint32_t)enable(g_area + 0x10000, g_q) == CELL_EINVAL, "327 inside the area, not at its start, is EINVAL");
    CHECK((uint32_t)enable(SCRATCH, g_q) == CELL_EINVAL, "327 outside any reserved area is EINVAL");
    CHECK((uint32_t)enable(g_area, 0x3FF) == CELL_ESRCH, "327 with an unknown queue is ESRCH");
    CHECK(enable(g_area, g_q) == CELL_OK, "327 at the area's start with a live queue");
    CHECK((uint32_t)enable(g_area, g_q) == CELL_EBUSY, "327 a second time for the area is EBUSY");
    CHECK(ps3_pf_page_unmapped(g_area + 0x20000), "the area's pages are now unmapped");
    /* Patch 0070: the SPU DMA guard (mfc_ea_range_committed, spu_dma.h) commits a page it
     * finds reserved (PROT_NONE reads as MEM_RESERVE), which made a page of the area
     * accessible with nothing mapped: the pager never heard of it, and Gran Turismo 6's
     * database later read stale bytes there. 327 marks the area's pages as known to the
     * guard, so a DMA there goes to the copy, which faults to the pager like any host
     * access, and the page stays unmapped and inaccessible until the pager maps it. */
    {   uint32_t rs = 0, re = 0;
        sys_mmapper_reservation_bounds(g_area, &rs, &re);
        CHECK(dma_known(rs) && dma_known(g_area + 0x20000) && dma_known(re - 1),
              "0070: 327 marks every page of the area (0x%08X-0x%08X) as known to the SPU DMA guard", rs, re);
        CHECK(!dma_known(re) && !dma_known(rs - 1), "0070: and not the pages around it");
        CHECK(ps3_pf_page_unmapped(g_area + 0x20000), "0070: its pages stay unmapped");
    }
    CHECK((uint32_t)recover(7) == CELL_EINVAL, "57 for a thread not on a page fault is EINVAL");

    pthread_t tp, tg;
    pthread_create(&tp, NULL, pager, NULL);
    pthread_create(&tg, NULL, guest, NULL);
    for (int i = 0; i < 400 && !g_read_done; i++) usleep(5000);
    pthread_join(tg, NULL);
    pthread_join(tp, NULL);
    CHECK(g_evt[0] == SYS_MEMORY_PAGE_FAULT_EVENT_KEY, "event source is SYS_MEMORY_PAGE_FAULT_EVENT_KEY (0x%016llX)", (unsigned long long)g_evt[0]);
    CHECK(g_evt[1] == g_area + 0x20010, "data1 is the faulting address (0x%llX)", (unsigned long long)g_evt[1]);
    CHECK(g_evt[2] == ((SYS_MEMORY_PAGE_FAULT_TYPE_PPU_THREAD << 32) | 7), "data2 is PPU thread type and thread id 7 (0x%llX)", (unsigned long long)g_evt[2]);
    CHECK(g_evt[3] == SYS_MEMORY_PAGE_FAULT_CAUSE_NON_MAPPED, "data3 is CAUSE_NON_MAPPED (%llu)", (unsigned long long)g_evt[3]);
    CHECK(g_recover_rc == CELL_OK, "57 recovers the suspended thread");
    CHECK(g_seen == 0x11EEFFC0u || g_seen == 0xC0FFEE11u, "the re-run access sees the pager's data (0x%08X)", g_seen);

    uint32_t id = 0;
    CHECK(ps3_mm_free(g_obj) == (int32_t)CELL_EBUSY, "freeing a mapped object is EBUSY");
    CHECK(ps3_mm_unmap(g_area + 0x20000, &id) == CELL_OK && id == g_obj, "unmap answers the object it unmapped (0x%X)", id);
    CHECK(ps3_pf_page_unmapped(g_area + 0x20000), "the page is unmapped again");
    CHECK(ps3_mm_unmap(g_area + 0x20000, &id) == (int32_t)CELL_EINVAL, "unmapping an address with nothing mapped is EINVAL");
    CHECK(ps3_mm_map(g_area + 0x50000, g_obj) == CELL_OK, "the object maps again at another page");
    CHECK(*(volatile uint32_t*)vm_to_host(g_area + 0x50010) == 0xC0FFEE11u, "it kept its contents while unmapped");
    CHECK(ps3_mm_map(g_area + 0x60000, g_obj) == (int32_t)CELL_EBUSY, "a second mapping inside the area is EBUSY");
    CHECK(ps3_mm_map(g_area + 0x60008, ps3_mm_object_create(0x10000)) == (int32_t)CELL_EALIGN, "an unaligned address is EALIGN");
    CHECK(ps3_mm_map(g_area + 0x60000, 0xFFFF) == (int32_t)CELL_ESRCH, "an unknown object is ESRCH");
    CHECK(ps3_mm_unmap(g_area + 0x50000, &id) == CELL_OK && ps3_mm_free(g_obj) == CELL_OK, "unmapped, it frees");
    CHECK(ps3_mm_free(g_obj) == (int32_t)CELL_ESRCH, "a freed object is ESRCH");

    {   /* A second area whose queue holds one event, already full. */
        ppu_context c; memset(&c, 0, sizeof c);
        c.gpr[3] = 0x1000000; c.gpr[4] = 0; c.gpr[5] = 0x10000000; c.gpr[6] = SCRATCH;
        assert(sys_mmapper_allocate_address(&c) == CELL_OK);
        g_area2 = rd32(SCRATCH);
        memset(&c, 0, sizeof c);
        c.gpr[3] = SCRATCH + 8; c.gpr[4] = 0; c.gpr[5] = 0x7778; c.gpr[6] = 1;
        assert(sys_event_queue_create(&c) == CELL_OK);
        g_q2 = rd32(SCRATCH + 8);
        assert(enable(g_area2, g_q2) == CELL_OK);
        CHECK(sys_event_queue_push_by_id(g_q2, 0x1234, 1, 2, 3) == 0, "the size-1 queue is filled");
    }
    pthread_t tf;
    pthread_create(&tf, NULL, guest_full, NULL);
    usleep(50000);                        /* the fault meets a full queue and retries */
    CHECK(g_seen2 == 0xFFFFFFFFu, "with the queue full, the faulting thread waits (no zeros handed out)");
    uint64_t filler[4];
    CHECK(serve_one(g_q2, filler, 0) == 0 && filler[0] == 0x1234, "the pager takes the filler event first");
    CHECK(serve_one(g_q2, g_evt2, 0xA5A5A5A5u) == CELL_OK, "then the retried fault event arrives and is recovered");
    pthread_join(tf, NULL);
    CHECK(g_evt2[2] == ((SYS_MEMORY_PAGE_FAULT_TYPE_PPU_THREAD << 32) | 9), "it is thread 9's fault (0x%llX)", (unsigned long long)g_evt2[2]);
    CHECK(g_seen2 == 0xA5A5A5A5u, "the retried access sees the pager's data (0x%08X)", g_seen2);

    pthread_t th;
    pthread_create(&th, NULL, host_toucher, NULL);
    usleep(50000);
    CHECK(g_seen3 == 0xFFFFFFFFu, "a non-PPU thread's touch waits for the pager");
    CHECK(ps3_pf_page_unmapped(g_area2 + 0x30000), "and the page is not committed empty meanwhile");
    CHECK(serve_one(g_q2, g_evt3, 0x5A5A5A5Au) == CELL_OK, "its fault reaches the pager, which maps and recovers it");
    pthread_join(th, NULL);
    CHECK((g_evt3[2] >> 32) == SYS_MEMORY_PAGE_FAULT_TYPE_PPU_THREAD && (uint32_t)g_evt3[2] > 0x7FFE0000u &&
          (uint32_t)g_evt3[2] < 0x7FFF0000u, "under a host fault id of its own (0x%llX)", (unsigned long long)g_evt3[2]);
    CHECK(g_seen3 == 0x5A5A5A5Au, "the host thread then reads the pager's data (0x%08X)", g_seen3);

    {   /* M-1 */
        ppu_context c; memset(&c, 0, sizeof c);
        c.gpr[3] = 0x1000000; c.gpr[4] = 0; c.gpr[5] = 0x10000000; c.gpr[6] = SCRATCH;
        assert(sys_mmapper_allocate_address(&c) == CELL_OK);
        g_area3 = rd32(SCRATCH);
        memset(&c, 0, sizeof c);
        c.gpr[3] = SCRATCH + 8; c.gpr[4] = 0; c.gpr[5] = 0x7779; c.gpr[6] = 8;
        assert(sys_event_queue_create(&c) == CELL_OK);
        g_q3 = rd32(SCRATCH + 8);
        assert(enable(g_area3, g_q3) == CELL_OK);
    }
    pthread_t t11, th3;
    pthread_create(&t11, NULL, guest_ppu11, NULL);
    usleep(30000);
    pthread_create(&th3, NULL, host_toucher3, NULL);
    usleep(30000);
    uint64_t e11[4], eh[4];
    CHECK(receive_into(g_q3, e11) == CELL_OK && (uint32_t)e11[2] == 11, "M-1: the PPU thread's event comes first (0x%llX)", (unsigned long long)e11[2]);
    uint32_t o3 = ps3_mm_object_create(0x10000);
    CHECK(ps3_mm_map(g_area3 + 0x20000, o3) == CELL_OK, "the pager maps the page for it");
    *(volatile uint32_t*)vm_to_host(g_area3 + 0x20010) = 0x600DF00Du;
    CHECK(recover(11) == CELL_OK, "and recovers thread 11");
    pthread_join(t11, NULL);
    pthread_join(th3, NULL);
    CHECK(g_seen4 == 0x600DF00Du && g_seen5 == 0x600DF00Du, "both threads read the pager's data (0x%08X, 0x%08X)", g_seen4, g_seen5);
    CHECK(receive_into(g_q3, eh) == CELL_OK && (uint32_t)eh[2] > 0x7FFE0000u, "the host thread's event is still the pager's to answer (0x%llX)", (unsigned long long)eh[2]);
    CHECK(recover(eh[2] & 0xFFFFFFFFu) == CELL_OK, "its 57 is accepted, as lv2 accepts it for a suspended thread");
    CHECK((uint32_t)recover(eh[2] & 0xFFFFFFFFu) == CELL_EINVAL, "a second 57 for it is EINVAL (the slot is free again)");

    {   /* M-4: destroy the queue, make another that may reuse its id, then fault. */
        ppu_context c; memset(&c, 0, sizeof c);
        c.gpr[3] = g_q3; c.gpr[4] = 0;
        CHECK(sys_event_queue_destroy(&c) == CELL_OK, "M-4: the area's queue is destroyed");
        memset(&c, 0, sizeof c);
        c.gpr[3] = SCRATCH + 8; c.gpr[4] = 0; c.gpr[5] = 0x777A; c.gpr[6] = 8;
        assert(sys_event_queue_create(&c) == CELL_OK);
        uint32_t qn = rd32(SCRATCH + 8);
        fflush(stdout);
        int rd = -1; char err[4096];
        pid_t pid = fork_err(&rd);
        if (pid == 0) {
            signal(SIGABRT, quiet_abort);
            ppu_context self; memset(&self, 0, sizeof self);
            self.thread_id = 12;
            g_active_ctx = &self;
            __asm__ volatile("" ::: "memory");
            volatile uint32_t v = *(volatile uint32_t*)vm_to_host(g_area3 + 0x40010);
            (void)v;
            _exit(0);                     /* reached only if the fault was answered */
        }
        int st = wait_err(pid, rd, err, sizeof err);
        CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 128 + SIGABRT, "a fault after that stops the process (status 0x%X), new queue %u%s", st, qn,
              qn == g_q3 ? " reused the id" : "");
        CHECK(strstr(err, "[pf] FATAL") && strstr(err, "is gone"), "and it stopped on the queue-gone diagnostic");
        uint64_t stray[4];
        memset(&c, 0, sizeof c);
        c.gpr[3] = qn; c.gpr[4] = SCRATCH + 0x300; c.gpr[5] = 1;   /* 1 us timeout */
        CHECK(sys_event_queue_receive(&c) != CELL_OK, "and the new queue got no page-fault event");
        (void)stray;
    }

    {   /* I-1: 100 host-thread faults, each mapped and recovered at once. */
        ppu_context c; memset(&c, 0, sizeof c);
        c.gpr[3] = 0x1000000; c.gpr[4] = 0; c.gpr[5] = 0x10000000; c.gpr[6] = SCRATCH;
        assert(sys_mmapper_allocate_address(&c) == CELL_OK);
        g_area4 = rd32(SCRATCH);
        memset(&c, 0, sizeof c);
        c.gpr[3] = SCRATCH + 8; c.gpr[4] = 0; c.gpr[5] = 0x777B; c.gpr[6] = 8;
        assert(sys_event_queue_create(&c) == CELL_OK);
        g_q4 = rd32(SCRATCH + 8);
        assert(enable(g_area4, g_q4) == CELL_OK);
        int good = 0, second_einval = 0;
        for (int r = 0; r < 100; r++) {
            g_round_addr = g_area4 + (uint32_t)(r + 1) * 0x10000u + 0x10;
            g_round_seen = 0xFFFFFFFFu;
            pthread_t t;
            pthread_create(&t, NULL, host_round, NULL);
            uint64_t e[4];
            if (receive_into(g_q4, e) != CELL_OK) break;
            uint32_t page = (uint32_t)e[1] & ~0xFFFFu;
            if (ps3_mm_map(page, ps3_mm_object_create(0x10000)) != CELL_OK) break;
            *(volatile uint32_t*)vm_to_host(page + 0x10) = 0x1000u + (uint32_t)r;
            int64_t rc = recover(e[2] & 0xFFFFFFFFu);   /* straight after the map */
            pthread_join(t, NULL);
            if (rc == CELL_OK && g_round_seen == 0x1000u + (uint32_t)r) good++;
            if ((uint32_t)recover(e[2] & 0xFFFFFFFFu) == CELL_EINVAL) second_einval++;
        }
        CHECK(good == 100, "I-1: 100 rounds of map-then-57 against a detaching host thread all complete (%d)", good);
        CHECK(second_einval == 100, "I-1: every slot came free, a second 57 is EINVAL each time (%d)", second_einval);
    }

    {   /* Batch 8 review I-1: the host thread detaches (0) after 57's first scan
         * passed its WAITING slot, (1) after the second scan read WAITING but
         * before its CAS. Either way 57 answers OK and the slot comes free. */
        for (int where = 0; where < 2; where++) {
            g_hook_page = g_area4 + 0x700000u + (uint32_t)where * 0x10000u;
            g_round_addr = g_hook_page + 0x10;
            g_round_seen = 0xFFFFFFFFu;
            g_hook_where = where; g_hook_fired = 0;
            pthread_create(&g_hook_thread, NULL, host_round, NULL);
            uint64_t e[4];
            if (receive_into(g_q4, e) != CELL_OK) { CHECK(0, "I-1 forced: event received"); break; }
            ps3_pf_test_57_hook = hook_detach_now;
            int64_t rc = recover(e[2] & 0xFFFFFFFFu);
            ps3_pf_test_57_hook = NULL;
            CHECK(g_hook_fired && rc == CELL_OK && g_round_seen == 0xD00Du,
                  "I-1 forced (%s): 57 answers OK for a slot that detached in the window (rc=0x%llX seen=0x%X)",
                  where ? "between read and CAS" : "between the scans", (unsigned long long)rc, g_round_seen);
            CHECK((uint32_t)recover(e[2] & 0xFFFFFFFFu) == CELL_EINVAL, "I-1 forced (%d): and freed the slot", where);
        }
    }

    {   /* Batch 9 review m3: between 57(T)'s state read and its CAS, a second 57
         * for T answers the slot, T frees it, and another thread U claims the
         * same slot (WAITING again). The first 57 must not answer U's fault: it
         * finds no slot of T's and is EINVAL, and U still waits for its own 57. */
        g_aba_page_t = g_area4 + 0x780000u;
        g_aba_page_u = g_area4 + 0x790000u;
        g_aba_tid = 21; g_aba_fired = 0;
        pthread_create(&g_aba_t, NULL, aba_ppu, (void*)(uintptr_t)21);
        uint64_t e[4];
        if (receive_into(g_q4, e) != CELL_OK || (e[2] & 0xFFFFFFFFu) != 21) {
            CHECK(0, "m3: T's event received");
        } else {
            ps3_pf_test_57_hook = hook_aba;
            int64_t rc = recover(21);
            ps3_pf_test_57_hook = NULL;
            CHECK(g_aba_fired == 2, "m3: the hook ran the second 57 and U claimed a slot (%d)", g_aba_fired);
            /* Batch 10 review M-5: U must hold the very slot 57(T) was scanning,
             * or the EINVAL below would not prove the claim-count check. */
            CHECK((g_aba_slot_owner & 0xFFFFFFFFull) == 22, "m3: U took the slot T freed (owner 0x%llX)",
                  (unsigned long long)g_aba_slot_owner);
            CHECK((uint32_t)rc == CELL_EINVAL, "m3: the first 57 for T does not answer U's reused slot (rc=0x%llX)", (unsigned long long)rc);
            CHECK(g_aba_seen_u == 0xFFFFFFFFu, "m3: U is still waiting (seen 0x%X)", g_aba_seen_u);
            ps3_mm_map(g_aba_page_u, ps3_mm_object_create(0x10000));
            *(volatile uint32_t*)vm_to_host(g_aba_page_u + 0x10) = 0xAB0Au;
            CHECK(recover(22) == CELL_OK, "m3: U's own 57 answers it");
            pthread_join(g_aba_u, NULL);
            CHECK(g_aba_seen_u == 0xAB0Au, "m3: and U reads the pager's data (0x%X)", g_aba_seen_u);
        }
    }

    {   /* M-2: a destroy with a PPU thread's event still queued stops the process;
         * afterwards 327 can arm the area again. */
        fflush(stdout);
        int rd = -1; char err[4096];
        pid_t pid = fork_err(&rd);
        if (pid == 0) {
            signal(SIGABRT, quiet_abort);
            g_round_addr = g_area4 + 0x800010u;
            pthread_t t;
            pthread_create(&t, NULL, ppu_round, NULL);
            usleep(50000);                /* its event is queued, nobody receives it */
            ppu_context c; memset(&c, 0, sizeof c);
            c.gpr[3] = g_q4; c.gpr[4] = 0;
            sys_event_queue_destroy(&c);
            pthread_join(t, NULL);
            _exit(0);
        }
        int st = wait_err(pid, rd, err, sizeof err);
        CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 128 + SIGABRT, "M-2: the waiting thread takes the abort path (status 0x%X)", st);
        CHECK(strstr(err, "[pf] FATAL") && strstr(err, "destroyed with the event in it"),
              "M-2: and it stopped on the destroyed-queue diagnostic");
        ppu_context c; memset(&c, 0, sizeof c);
        c.gpr[3] = g_q4; c.gpr[4] = 0;
        CHECK(sys_event_queue_destroy(&c) == CELL_OK, "M-2: the area's queue is destroyed");
        memset(&c, 0, sizeof c);
        c.gpr[3] = SCRATCH + 8; c.gpr[4] = 0; c.gpr[5] = 0x777C; c.gpr[6] = 8;
        assert(sys_event_queue_create(&c) == CELL_OK);
        uint32_t qn = rd32(SCRATCH + 8);
        CHECK(enable(g_area4, qn) == CELL_OK, "M-2: 327 arms the disarmed area again with a new queue");
        CHECK((uint32_t)enable(g_area4, qn) == CELL_EBUSY, "M-2: and a second 327 for it is EBUSY");
    }

    if (fails) { printf("%d check(s) failed\n", fails); return 1; }
    puts("test_mmapper_page_fault: OK");
    return 0;
}
