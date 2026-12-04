/*
 * ps3recomp - cellFiber HLE implementation
 *
 * The SDK's scheduler-based PPU fibers (see cellFiber.h). RunFibers runs on the calling PPU thread and switches to one
 * fiber at a time; a fiber runs the guest entry through the PPU thread trampoline on its own host stack with its own
 * ppu_context, whose r1 points into the guest stack the caller passed to CreateFiber. A fiber hands control back to
 * RunFibers when it blocks (WaitSignal, JoinFiber), yields or ends.
 *
 * Not modelled: the scheduler attribute and fiber attribute contents (both are zeroed on initialisation and ignored),
 * and the fiber context-switch trace/ufiber utilities of the SDK.
 *
 * The fiber contexts (cellFiberPpuContext*, at the end of this file) do not use ucontext: each context runs on a host
 * thread of its own, see the comment there.
 */

/* Darwin gates the ucontext routines AND the shape of ucontext_t itself on _XOPEN_SOURCE, so this has to come before
 * the first system header any include below reaches -- see the static assertion further down for what defining it
 * late costs. Nothing above this line. */
#if defined(__APPLE__) && !defined(_XOPEN_SOURCE)
#  define _XOPEN_SOURCE 600
#  define _DARWIN_C_SOURCE 1   /* and back: _XOPEN_SOURCE alone hides MAP_ANONYMOUS, which vm.h uses */
#endif

#include "cellFiber.h"
#include "trace_ring.h"
#include "../../runtime/ppu/ppu_memory.h"   /* vm_base, vm_write32, vm_memset: guest EA -> host */
#include "../../runtime/syscalls/sys_ppu_thread.h"   /* ppu_context, g_ppu_thread_entry_trampoline */
#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <pthread.h>
#include <ucontext.h>
#include <sys/mman.h>

#if defined(__APPLE__)
/* getcontext() points uc_mcontext at ucontext_t's own __mcontext_data member and writes uc_mcsize (816) bytes there.
 * That member is declared only when _XOPEN_SOURCE was defined before <sys/_types/_ucontext.h> was first pulled in;
 * without it the struct is the 64-byte header alone and every getcontext, swapcontext and makecontext writes 752
 * bytes off the end of it. The define above is the fix; this is the tripwire, because moving an #include up here
 * would silently undo it. */
_Static_assert(sizeof(ucontext_t) > 64,
               "ucontext_t has no embedded machine state: _XOPEN_SOURCE was "
               "defined too late and getcontext will write past the struct");
#endif
#endif

extern PPU_THREAD_LOCAL ppu_context* g_active_ctx;
extern void ppu_resv_register(ppu_context* c);

typedef struct ppu_fiber_tls_state {
    void* sjlj_top;
    void (*trampoline_fn)(void*);
    int   dispatch_depth;
    int   vcall_sp;
} ppu_fiber_tls_state;

/* Strong definition lives in ppu_loader.cpp; weak fallback keeps standalone
 * unit tests that do not link ppu_loader.cpp building cleanly. */
#if defined(_MSC_VER)
extern void ppu_fiber_tls_swap(ppu_fiber_tls_state* slot);
#else
__attribute__((weak)) void ppu_fiber_tls_swap(ppu_fiber_tls_state* slot) { (void)slot; }
#endif

/* Host stack of each fiber. The guest stack is separate: it holds the guest's own frames, this one the host frames of
 * the lifted code and of the trampoline. 16 MB + bottom guard page prevents silent heap corruption on deep chains. */
#define FIBER_HOST_STACK       (16u * 1024u * 1024u)
#define FIBER_HOST_GUARD       (64u * 1024u)
/* Smallest guest stack CreateFiber accepts. */
#define FIBER_MIN_STACK    0x400u
/* Guest stack bytes kept free above the initial r1 (the ABI's back chain and register save area). */
#define FIBER_STACK_TOP_PAD 0x100u
/* r3 for the fiber's thread id when it is created outside a PPU thread. */
#define FIBER_FALLBACK_THREAD_ID 0x7FFF0000ull

/* ---------------------------------------------------------------------------
 * State
 *
 * One lock covers all of it, and one condition variable wakes everyone who waits on it: a RunFibers loop with nothing
 * to run (its fibers wait for a signal another thread sends), and JoinFiber callers outside any fiber. Guest
 * addresses name fibers and schedulers, never host pointers, so a waiter that wakes after FinalizeScheduler finds the
 * object gone instead of freed memory.
 * -----------------------------------------------------------------------*/

enum { F_READY, F_RUNNING, F_WAIT_SIGNAL, F_WAIT_FLAG, F_WAIT_JOIN, F_DONE };

typedef struct Sched Sched;
typedef struct Fiber Fiber;

struct Fiber {
    Fiber*  next;                /* every fiber of every scheduler, or s_fiber_free */
    Sched*  sched;
    u32     ea;                  /* the guest CellFiberPpu */
    u32     opd;
    u32     priority;
    u32     stack_ea;
    u32     stack_size;
    u64     arg;
    u64     seq;                 /* position in the run queue: creation order, then the last yield */
    int     state;
    int     signal_pending;      /* a SendSignal arrived before the WaitSignal */
    int     registered;          /* ctx is registered in g_resv_ctxs (never freed) */
    u32     wait_flag_ea;        /* F_WAIT_FLAG: guest EA of the 32-bit flag */
    u32     wait_flag_val;       /* F_WAIT_FLAG: expected value */
    u32     join_ea;             /* F_WAIT_JOIN: the fiber waited for */
    s32     status;
#ifdef _WIN32
    void*   host_fiber;
#else
    ucontext_t uc;
    void*   host_stack;
    void*   host_stack_map;      /* mmap base (includes bottom guard page) */
#endif
    ppu_fiber_tls_state tls;     /* per-fiber host-TLS state (sjlj/trampoline/dispatch) */
    ppu_context ctx;
};

struct Sched {
    Sched*  next;
    u32     ea;                  /* the guest CellFiberPpuScheduler */
    int     running;             /* a thread is inside RunFibers */
#ifdef _WIN32
    void*   back;                /* RunFibers' fiber while it runs one */
#else
    ucontext_t back;             /* RunFibers' context while it runs one */
#endif
};

static Sched* s_scheds;
static Fiber* s_fibers;
static Fiber* s_fiber_free;
static u64    s_seq;

/* The fiber running on this host thread, if any. */
static PPU_THREAD_LOCAL Fiber* t_cur;

#ifdef _WIN32
static SRWLOCK            s_lock = SRWLOCK_INIT;
static CONDITION_VARIABLE s_cv   = CONDITION_VARIABLE_INIT;
#  define LOCK()    AcquireSRWLockExclusive(&s_lock)
#  define UNLOCK()  ReleaseSRWLockExclusive(&s_lock)
#  define WAIT()    SleepConditionVariableSRW(&s_cv, &s_lock, INFINITE, 0)
#  define WAKE()    WakeAllConditionVariable(&s_cv)
#else
static pthread_mutex_t s_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  s_cv   = PTHREAD_COND_INITIALIZER;
#  define LOCK()    pthread_mutex_lock(&s_lock)
#  define UNLOCK()  pthread_mutex_unlock(&s_lock)
#  define WAIT()    pthread_cond_wait(&s_cv, &s_lock)
#  define WAKE()    pthread_cond_broadcast(&s_cv)
#endif

/* Lookups; the lock is held. */
static Sched* find_sched(u32 ea)
{
    for (Sched* s = s_scheds; s; s = s->next)
        if (s->ea == ea) return s;
    return NULL;
}

static Fiber* find_fiber(u32 ea)
{
    for (Fiber* f = s_fibers; f; f = f->next)
        if (f->ea == ea) return f;
    return NULL;
}

/* The READY fiber of the scheduler with the lowest priority number; creation (or last yield) order among equals. */
static Fiber* pick_runnable(const Sched* s)
{
    Fiber* best = NULL;
    for (Fiber* f = s_fibers; f; f = f->next) {
        if (f->sched != s || f->state != F_READY) continue;
        if (!best || f->priority < best->priority ||
            (f->priority == best->priority && f->seq < best->seq))
            best = f;
    }
    return best;
}

/* Every fiber of the scheduler has ended (or it has none). */
static int all_done(const Sched* s)
{
    for (const Fiber* f = s_fibers; f; f = f->next)
        if (f->sched == s && f->state != F_DONE) return 0;
    return 1;
}

/* Any fiber of the scheduler is waiting on a guest memory flag (WaitFlag). */
static int has_wait_flag(const Sched* s)
{
    for (const Fiber* f = s_fibers; f; f = f->next)
        if (f->sched == s && f->state == F_WAIT_FLAG) return 1;
    return 0;
}

/* Wake every F_WAIT_FLAG fiber of `s` whose guest 32-bit flag now equals its target.
 * Returns the number of fibers made ready. Lock is held. */
static int check_flags_locked(const Sched* s)
{
    int woke = 0;
    for (Fiber* f = s_fibers; f; f = f->next) {
        if (f->sched == s && f->state == F_WAIT_FLAG) {
            if (vm_read32(f->wait_flag_ea) == f->wait_flag_val) {
                f->state = F_READY;
                f->seq   = s_seq++;
                woke++;
            }
        }
    }
    return woke;
}

/* ---------------------------------------------------------------------------
 * Host context switching: ucontext on POSIX, fibers on Windows. RunFibers' own context is the "back" one every fiber
 * returns to when it blocks, yields or ends.
 * -----------------------------------------------------------------------*/

static void fiber_body(Fiber* f);

#ifdef _WIN32
static VOID CALLBACK fiber_entry(void* p)
{
    fiber_body((Fiber*)p);
}

static int host_create(Fiber* f)
{
    f->host_fiber = CreateFiberEx(0, FIBER_HOST_STACK, 0, fiber_entry, f);
    return f->host_fiber != NULL;
}

/* Releases the host stack. The fiber must not be the one running, nor be resumed again. */
static void host_destroy(Fiber* f)
{
    if (f->host_fiber) DeleteFiber(f->host_fiber);
    f->host_fiber = NULL;
}

/* RunFibers -> fiber. The calling thread becomes a fiber itself on first use. */
static void host_resume(Sched* s, Fiber* f)
{
    if (!IsThreadAFiber()) ConvertThreadToFiber(NULL);
    s->back = GetCurrentFiber();
    SwitchToFiber(f->host_fiber);
}

static void host_yield(Fiber* f)
{
    SwitchToFiber(f->sched->back);
}
#else
static void fiber_entry(unsigned hi, unsigned lo)
{
    fiber_body((Fiber*)(((uintptr_t)hi << 32) | lo));
}

static int host_create(Fiber* f)
{
    size_t total = (size_t)FIBER_HOST_STACK + (size_t)FIBER_HOST_GUARD;
    void* m = mmap(NULL, total, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (m != MAP_FAILED) {
        mprotect(m, FIBER_HOST_GUARD, PROT_NONE);
        f->host_stack_map = m;
        f->host_stack     = (char*)m + FIBER_HOST_GUARD;
    } else {
        f->host_stack_map = NULL;
        f->host_stack     = malloc(FIBER_HOST_STACK);
        if (!f->host_stack) return 0;
    }
    getcontext(&f->uc);
    f->uc.uc_stack.ss_sp   = f->host_stack;
    f->uc.uc_stack.ss_size = FIBER_HOST_STACK;
    f->uc.uc_link          = NULL;
    uintptr_t p = (uintptr_t)f;
    makecontext(&f->uc, (void (*)(void))fiber_entry, 2, (unsigned)(p >> 32), (unsigned)(p & 0xFFFFFFFFu));
    return 1;
}

/* Releases the host stack. The fiber must not be the one running, nor be resumed again. */
static void host_destroy(Fiber* f)
{
    if (f->host_stack_map) {
        munmap(f->host_stack_map, (size_t)FIBER_HOST_STACK + (size_t)FIBER_HOST_GUARD);
        f->host_stack_map = NULL;
        f->host_stack     = NULL;
    } else if (f->host_stack) {
        free(f->host_stack);
        f->host_stack = NULL;
    }
}

static void host_resume(Sched* s, Fiber* f)
{
    swapcontext(&s->back, &f->uc);
}

static void host_yield(Fiber* f)
{
    swapcontext(&f->uc, &f->sched->back);
}
#endif

/* The fiber has ended with `status`: record it and make the fibers that joined it runnable. The lock is held. */
static void fiber_finish_locked(Fiber* f, s32 status)
{
    f->status = status;
    f->state  = F_DONE;
    for (Fiber* g = s_fibers; g; g = g->next)
        if (g->state == F_WAIT_JOIN && g->join_ea == f->ea) g->state = F_READY;
}

/* Leaves the fiber for good, back into RunFibers. */
static void fiber_leave(Fiber* f)
{
#ifdef _WIN32
    SwitchToFiber(f->sched->back);
#else
    setcontext(&f->sched->back);
#endif
    abort();                     /* an ended fiber is never resumed */
}

/* The fiber's first and last frame, on its own host stack. */
static void fiber_body(Fiber* f)
{
    f->ctx.gpr[1] = (f->stack_ea + f->stack_size - FIBER_STACK_TOP_PAD) & ~0xFull;
    f->ctx.gpr[3] = f->arg;
    f->ctx.cia    = f->opd;
    vm_write64((u32)f->ctx.gpr[1], 0);           /* terminate guest stack back-chain */
    if (g_ppu_thread_entry_trampoline)
        g_ppu_thread_entry_trampoline(&f->ctx);   /* runs the entry to completion; its r3 is the status */

    LOCK();
    fiber_finish_locked(f, (s32)f->ctx.gpr[3]);
    UNLOCK();
    WAKE();
    fiber_leave(f);
}

/* ---------------------------------------------------------------------------
 * Initialisation
 * -----------------------------------------------------------------------*/

s32 _cellFiberPpuInitialize(void)
{
    return CELL_OK;
}

s32 _cellFiberPpuSchedulerAttributeInitialize(CellFiberPpuSchedulerAttribute* attr, u32 sdkVersion)
{
    (void)sdkVersion;
    if (!attr) return (s32)CELL_FIBER_ERROR_NULL_POINTER;
    vm_memset((u32)(uintptr_t)attr, 0, CELL_FIBER_PPU_SCHEDULER_ATTRIBUTE_SIZE);
    return CELL_OK;
}

s32 _cellFiberPpuAttributeInitialize(CellFiberPpuAttribute* attr, u32 sdkVersion)
{
    (void)sdkVersion;
    if (!attr) return (s32)CELL_FIBER_ERROR_NULL_POINTER;
    vm_memset((u32)(uintptr_t)attr, 0, CELL_FIBER_PPU_ATTRIBUTE_SIZE);
    return CELL_OK;
}

s32 cellFiberPpuInitializeScheduler(CellFiberPpuScheduler* scheduler, const CellFiberPpuSchedulerAttribute* attr)
{
    (void)attr;
    const u32 ea = (u32)(uintptr_t)scheduler;
    if (!ea) return (s32)CELL_FIBER_ERROR_NULL_POINTER;
    if (ea % CELL_FIBER_PPU_SCHEDULER_ALIGN) return (s32)CELL_FIBER_ERROR_ALIGN;

    LOCK();
    s32 rc = CELL_OK;
    if (find_sched(ea)) {
        rc = (s32)CELL_FIBER_ERROR_STAT;
    } else {
        Sched* s = (Sched*)calloc(1, sizeof *s);
        if (!s) {
            rc = (s32)CELL_FIBER_ERROR_NOMEM;
        } else {
            s->ea   = ea;
            s->next = s_scheds;
            s_scheds = s;
        }
    }
    UNLOCK();
    return rc;
}

s32 cellFiberPpuFinalizeScheduler(CellFiberPpuScheduler* scheduler)
{
    const u32 ea = (u32)(uintptr_t)scheduler;
    if (!ea) return (s32)CELL_FIBER_ERROR_NULL_POINTER;

    LOCK();
    Sched* s = find_sched(ea);
    s32 rc = CELL_OK;
    if (!s) {
        rc = (s32)CELL_FIBER_ERROR_INVAL;
    } else if (s->running) {
        rc = (s32)CELL_FIBER_ERROR_STAT;
    } else {
        /* Fibers that never ran to their end are dropped with their host stacks. Nothing resumes them: RunFibers is
         * not running, and a JoinFiber waiting for one finds it gone and fails with INVAL. */
        for (Fiber** pf = &s_fibers; *pf;) {
            Fiber* f = *pf;
            if (f->sched == s) {
                *pf = f->next;
                host_destroy(f);
                f->ctx.reserve_addr = 0x100000000ull;
                f->ctx.thread_id    = 0;
                f->ctx.lr           = 0;
                f->sched            = NULL;
                f->next             = s_fiber_free;
                s_fiber_free        = f;
            } else {
                pf = &f->next;
            }
        }
        for (Sched** ps = &s_scheds; *ps; ps = &(*ps)->next) {
            if (*ps == s) { *ps = s->next; break; }
        }
        free(s);
    }
    UNLOCK();
    WAKE();
    return rc;
}

s32 cellFiberPpuCreateFiber(CellFiberPpuScheduler* scheduler, CellFiberPpu* fiber, u32 entry, u64 arg,
                            u32 priority, void* eaStack, u32 sizeStack, const CellFiberPpuAttribute* attr)
{
    (void)attr;
    const u32 sched_ea = (u32)(uintptr_t)scheduler;
    const u32 fiber_ea = (u32)(uintptr_t)fiber;
    const u32 stack_ea = (u32)(uintptr_t)eaStack;
    if (!sched_ea || !fiber_ea || !entry || !stack_ea) return (s32)CELL_FIBER_ERROR_NULL_POINTER;
    if (fiber_ea % CELL_FIBER_PPU_ALIGN) return (s32)CELL_FIBER_ERROR_ALIGN;
    if (sizeStack < FIBER_MIN_STACK) return (s32)CELL_FIBER_ERROR_INVAL;

    LOCK();
    Fiber* f = s_fiber_free;
    if (f) s_fiber_free = f->next;
    UNLOCK();
    if (!f) {
        f = (Fiber*)calloc(1, sizeof *f);
        if (!f) return (s32)CELL_FIBER_ERROR_NOMEM;
    } else {
        int was_reg = f->registered;
        memset(f, 0, sizeof *f);
        f->registered = was_reg;
    }
    f->ea         = fiber_ea;
    f->opd        = entry;
    f->arg        = arg;
    f->priority   = priority;
    f->stack_ea   = stack_ea;
    f->stack_size = sizeStack;
    f->state      = F_READY;

    /* r13 stays the creator's, so the fiber's TLS is the creating thread's (0 lets the trampoline pick a block). */
    const ppu_context* parent = g_active_ctx;
    f->ctx.gpr[13]       = parent ? parent->gpr[13] : 0;
    f->ctx.thread_id     = parent ? parent->thread_id : FIBER_FALLBACK_THREAD_ID;
    f->ctx.fpscr         = parent ? parent->fpscr : 0;
    f->ctx.vscr          = parent ? parent->vscr : PPU_VSCR_NJ;
    f->ctx.reserve_addr  = 0x100000000ull;

    if (!f->registered) {
        f->registered = 1;
        ppu_resv_register(&f->ctx);
    }

    if (!host_create(f)) {
        LOCK();
        f->next = s_fiber_free;
        s_fiber_free = f;
        UNLOCK();
        return (s32)CELL_FIBER_ERROR_NOMEM;
    }

    LOCK();
    Sched* s = find_sched(sched_ea);
    s32 rc = CELL_OK;
    if (!s) {
        rc = (s32)CELL_FIBER_ERROR_INVAL;
    } else if (find_fiber(fiber_ea)) {
        rc = (s32)CELL_FIBER_ERROR_STAT;
    } else {
        f->sched = s;
        f->seq   = s_seq++;
        f->next  = s_fibers;
        s_fibers = f;
    }
    UNLOCK();
    if (rc != CELL_OK) {
        host_destroy(f);
        LOCK();
        f->next = s_fiber_free;
        s_fiber_free = f;
        UNLOCK();
        return rc;
    }
    WAKE();
    return CELL_OK;
}

/* ---------------------------------------------------------------------------
 * Running
 * -----------------------------------------------------------------------*/

s32 cellFiberPpuRunFibers(CellFiberPpuScheduler* scheduler)
{
    const u32 ea = (u32)(uintptr_t)scheduler;
    if (!ea) return (s32)CELL_FIBER_ERROR_NULL_POINTER;

    LOCK();
    Sched* s = find_sched(ea);
    if (!s) { UNLOCK(); return (s32)CELL_FIBER_ERROR_INVAL; }
    if (s->running || t_cur) { UNLOCK(); return (s32)CELL_FIBER_ERROR_STAT; }
    s->running = 1;

    for (;;) {
        Fiber* f = pick_runnable(s);
        if (!f) {
            if (check_flags_locked(s) > 0)
                f = pick_runnable(s);
        }
        if (!f) {
            if (all_done(s)) break;
            if (has_wait_flag(s)) break; /* caller updates flags & re-enters RunFibers */
            WAIT();              /* its fibers wait for a signal, or a join, that another thread delivers */
            continue;
        }
        f->state = F_RUNNING;
        UNLOCK();

        ppu_context* saved_active = g_active_ctx;
        if (saved_active) {
            f->ctx.gpr[13]   = saved_active->gpr[13];
            f->ctx.thread_id = saved_active->thread_id;
        }
        t_cur        = f;
        g_active_ctx = &f->ctx;
        ppu_fiber_tls_swap(&f->tls);
        host_resume(s, f);       /* back here when f blocks, yields or ends */
        ppu_fiber_tls_swap(&f->tls);
        g_active_ctx = saved_active;
        t_cur        = NULL;

        LOCK();
        if (f->state == F_DONE)
            host_destroy(f);     /* off its stack now; the Fiber stays for JoinFiber's status */
    }
    s->running = 0;
    UNLOCK();
    return CELL_OK;
}

s32 cellFiberPpuWaitSignal(void)
{
    Fiber* f = t_cur;
    if (!f) return (s32)CELL_FIBER_ERROR_PERM;

    LOCK();
    if (f->signal_pending) {
        f->signal_pending = 0;
        UNLOCK();
        return CELL_OK;
    }
    f->state = F_WAIT_SIGNAL;
    UNLOCK();
    host_yield(f);               /* RunFibers runs the others until SendSignal makes this one ready */
    return CELL_OK;
}

s32 cellFiberPpuWaitFlag(u32* eaFlag, u32 flagValue)
{
    Fiber* f = t_cur;
    if (!f) return (s32)CELL_FIBER_ERROR_PERM;
    const u32 ea = (u32)(uintptr_t)eaFlag;
    if (!ea) return (s32)CELL_FIBER_ERROR_NULL_POINTER;
    if (ea & 3u) return (s32)CELL_FIBER_ERROR_ALIGN;

    if (vm_read32(ea) == flagValue)
        return CELL_OK;

    LOCK();
    if (vm_read32(ea) == flagValue) {
        UNLOCK();
        return CELL_OK;
    }
    f->wait_flag_ea  = ea;
    f->wait_flag_val = flagValue;
    f->state         = F_WAIT_FLAG;
    UNLOCK();
    host_yield(f);
    return CELL_OK;
}

s32 cellFiberPpuCheckFlags(CellFiberPpuScheduler* scheduler)
{
    const u32 ea = (u32)(uintptr_t)scheduler;
    if (!ea) return (s32)CELL_FIBER_ERROR_NULL_POINTER;

    LOCK();
    Sched* s = find_sched(ea);
    if (!s) { UNLOCK(); return (s32)CELL_FIBER_ERROR_INVAL; }
    const int woke = check_flags_locked(s);
    UNLOCK();
    if (woke > 0) WAKE();
    return CELL_OK;
}

s32 cellFiberPpuSendSignal(CellFiberPpu* fiber, u32* numWorker)
{
    const u32 ea = (u32)(uintptr_t)fiber;
    if (!ea) return (s32)CELL_FIBER_ERROR_NULL_POINTER;

    LOCK();
    Fiber* f = find_fiber(ea);
    if (!f) { UNLOCK(); return (s32)CELL_FIBER_ERROR_INVAL; }
    if (f->state == F_WAIT_SIGNAL)  f->state = F_READY;
    else if (f->state != F_DONE)    f->signal_pending = 1;
    UNLOCK();
    WAKE();
    if (numWorker) vm_write32((u32)(uintptr_t)numWorker, 0);
    return CELL_OK;
}

s32 cellFiberPpuYield(void)
{
    Fiber* f = t_cur;
    if (!f) return (s32)CELL_FIBER_ERROR_PERM;

    LOCK();
    f->state = F_READY;
    f->seq   = s_seq++;          /* behind the other fibers of its priority */
    UNLOCK();
    host_yield(f);
    return CELL_OK;
}

s32 cellFiberPpuExit(s32 status)
{
    Fiber* f = t_cur;
    if (!f) return (s32)CELL_FIBER_ERROR_PERM;

    LOCK();
    fiber_finish_locked(f, status);
    UNLOCK();
    WAKE();
    fiber_leave(f);
    return CELL_OK;              /* not reached */
}

CellFiberPpu* cellFiberPpuSelf(void)
{
    const Fiber* f = t_cur;
    return (CellFiberPpu*)(uintptr_t)(f ? f->ea : 0);
}

/* Waits for the fiber to end and returns its exit status. Called from a fiber it hands control back to RunFibers
 * meanwhile (blocking the host thread would stop the scheduler that has to run the fiber waited for); from any other
 * thread it blocks. */
s32 cellFiberPpuJoinFiber(CellFiberPpu* fiber, s32* status)
{
    const u32 ea = (u32)(uintptr_t)fiber;
    if (!ea) return (s32)CELL_FIBER_ERROR_NULL_POINTER;

    Fiber* self = t_cur;
    LOCK();
    Fiber* f = find_fiber(ea);
    if (!f || f == self) { UNLOCK(); return (s32)CELL_FIBER_ERROR_INVAL; }
    if (self && f->state != F_DONE) {
        self->state   = F_WAIT_JOIN;
        self->join_ea = ea;
        UNLOCK();
        host_yield(self);        /* ready again once the fiber has ended */
        LOCK();
        self->join_ea = 0;
    }
    while ((f = find_fiber(ea)) != NULL && f->state != F_DONE)
        WAIT();
    s32 rc = CELL_OK;
    if (!f) rc = (s32)CELL_FIBER_ERROR_INVAL;      /* the scheduler was finalized under the join */
    else if (status) vm_write32((u32)(uintptr_t)status, (u32)f->status);
    UNLOCK();
    return rc;
}

/* ===========================================================================
 * Fiber contexts (cellFiberPpuContext*)
 *
 * The SDK's low-level fibers: a PPU thread runs a context with cellFiberPpuContextRun, the context runs until it
 * calls cellFiberPpuContextReturnToThread (Run then returns the cause it passed), and contexts hand control to each
 * other with cellFiberPpuContextSwitch. On the console a context is a saved register set and a guest stack, and it
 * runs on the PPU thread that resumed it.
 *
 * Lifted, a suspended context also has host frames: the lifted functions it was in the middle of, down to the import
 * call that suspended it. So every context runs on a host thread of its own, created by Initialize, and a baton
 * (one lock, a condition variable per context and per Run) lets exactly one of them, or the thread blocked in Run,
 * execute at a time. A host thread per context, rather than ucontext as the scheduler above uses, keeps every
 * host thread-local of the runtime per context with no list to keep in step: the guest setjmp chain (a guest longjmp
 * can only reach a setjmp made on its own context, and a context's chain starts empty), the indirect-call depth, the
 * tail-call trampoline, the callback stack slot. The handoff costs a few microseconds; titles switch a few times a
 * frame.
 *
 * Guest identity: a context runs on the PPU thread that resumed it, so on every Run or Switch it takes that thread's
 * thread_id and r13 (TLS). sys_ppu_thread_get_id and __thread data inside a context are the running thread's.
 *
 * Finalize on a suspended context wakes its host thread with a kill flag; the thread longjmps from the suspending call
 * back to its base frame and exits, and Finalize joins it. The longjmp skips the lifted frames and the HLE dispatch
 * frame of that call, as a guest longjmp does (runtime/ppu/ppu_sjlj.h); none of them holds a lock. The context's host
 * record (with the ppu_context the reservation set holds) is kept for the next Initialize.
 *
 * Choices where the SDK documents nothing and RPCS3 stubs the call: an entry that returns ends the context and returns
 * to the thread with cause 0, and an ended context cannot be run or switched to again (STAT); Initialize on a live
 * context is STAT; a guest stack under 1 KB is INVAL; CheckStackLimit is STAT when r1 is outside the context's
 * stack. The execution option and the attribute (zeroed by AttributeInitialize, as RPCS3 does) are not used. The
 * argument checks (NULL_POINTER, ALIGN) follow RPCS3.
 * =========================================================================*/

enum { X_READY, X_RUNNING, X_SUSPENDED, X_ENDED };

#define XCTX_HOST_STACK   (256u * 1024u * 1024u)   /* reserved, as for PPU threads (sys_ppu_thread.c) */
#define XCTX_MIN_STACK    0x400u

#ifdef _WIN32
typedef CONDITION_VARIABLE xcond;
static SRWLOCK s_xlock = SRWLOCK_INIT;
#  define XLOCK()        AcquireSRWLockExclusive(&s_xlock)
#  define XUNLOCK()      ReleaseSRWLockExclusive(&s_xlock)
#  define XCINIT(c)      InitializeConditionVariable(c)
#  define XCDESTROY(c)   ((void)(c))
#  define XWAIT(c)       SleepConditionVariableSRW((c), &s_xlock, INFINITE, 0)
#  define XWAKE(c)       WakeAllConditionVariable(c)
typedef HANDLE xthread;
#else
typedef pthread_cond_t xcond;
static pthread_mutex_t s_xlock = PTHREAD_MUTEX_INITIALIZER;
#  define XLOCK()        pthread_mutex_lock(&s_xlock)
#  define XUNLOCK()      pthread_mutex_unlock(&s_xlock)
#  define XCINIT(c)      pthread_cond_init((c), NULL)
#  define XCDESTROY(c)   pthread_cond_destroy(c)
#  define XWAIT(c)       pthread_cond_wait((c), &s_xlock)
#  define XWAKE(c)       pthread_cond_broadcast(c)
typedef pthread_t xthread;
#endif

/* One cellFiberPpuContextRun in progress, on the stack of the thread that called it. */
typedef struct {
    int   done;
    s32   cause;
    u32   from;                  /* the context that returned to the thread */
    xcond cv;
} XRun;

typedef struct XCtx XCtx;
struct XCtx {
    XCtx*   next;                /* live list, or the free list once finalized */
    u32     ea;                  /* the guest CellFiberPpuContext */
    u32     opd;
    u32     stack_ea;
    u32     stack_size;
    int     state;
    int     go;                  /* the baton: this context may run */
    int     kill;                /* Finalize: unwind and exit */
    int     exited;              /* the host thread has left its body */
    int     registered;          /* ctx is in the runtime's reservation set */
    u32     from;                /* who resumed it last: a context, or 0 for a thread */
    XRun*   run;                 /* the Run it executes for, while RUNNING */
    xcond   cv;
    xthread thread;
    jmp_buf unwind;
    ppu_context ctx;
};

static XCtx* s_xlive;
static XCtx* s_xfree;
static int   s_xthreads;         /* host threads that have not left their body */
static PPU_THREAD_LOCAL XCtx* t_xcur;

/* The runtime's lwarx/stwcx reservation set (ppu_loader.cpp): every context's ppu_context joins it, once per host
 * record, so a store by another thread breaks a reservation the context holds. */
extern void ppu_resv_register(ppu_context* c);

static XCtx* find_xctx(u32 ea)   /* the lock is held */
{
    for (XCtx* c = s_xlive; c; c = c->next)
        if (c->ea == ea) return c;
    return NULL;
}

/* Gives the baton to `c` for `run`, resumed by `from` (0: a thread) on the PPU thread `owner`. The lock is held. */
static void xctx_resume_locked(XCtx* c, XRun* run, u32 from, const ppu_context* owner)
{
    c->run  = run;
    c->from = from;
    if (owner) {
        c->ctx.gpr[13]   = owner->gpr[13];
        c->ctx.thread_id = owner->thread_id;
    } else {
        /* Resumed by a host thread with no guest context: it gets no stale identity of an earlier owner. */
        static int s_warned = 0;
        if (!s_warned) {
            s_warned = 1;
            fprintf(stderr, "[cellFiber] context 0x%08X resumed with no PPU thread context; thread_id 0x%llX\n",
                    c->ea, (unsigned long long)FIBER_FALLBACK_THREAD_ID);
        }
        c->ctx.gpr[13]   = 0;
        c->ctx.thread_id = FIBER_FALLBACK_THREAD_ID;
    }
    c->state = X_RUNNING;
    c->go    = 1;
    XWAKE(&c->cv);
}

/* `c` ends its turn: the thread blocked in Run gets `cause` back. The lock is held. */
static void xctx_return_locked(XCtx* c, s32 cause)
{
    XRun* r = c->run;
    c->run = NULL;
    if (!r) return;
    r->cause = cause;
    r->from  = c->ea;
    r->done  = 1;
    XWAKE(&r->cv);
}

/* The calling context waits for the baton. The lock is held, and is held again on return; a Finalize meanwhile
 * unwinds the host thread instead (the lock is released first). */
static void xctx_suspend_locked(XCtx* c)
{
    while (!c->go && !c->kill) XWAIT(&c->cv);
    if (c->kill) {
        XUNLOCK();
        longjmp(c->unwind, 1);
    }
    c->go = 0;
}

#ifdef _WIN32
static DWORD WINAPI xctx_thread(LPVOID p)
#else
static void* xctx_thread(void* p)
#endif
{
    XCtx* c = (XCtx*)p;
#if defined(__APPLE__)
    pthread_setname_np("ppu fiber context");
#endif
    t_xcur       = c;
    g_active_ctx = &c->ctx;

    XLOCK();
    while (!c->go && !c->kill) XWAIT(&c->cv);
    const int killed = c->kill;
    c->go = 0;
    XUNLOCK();

    if (!killed && setjmp(c->unwind) == 0) {
        c->ctx.gpr[4] = c->from;                  /* entry(arg, fiberFrom) */
        if (g_ppu_thread_entry_trampoline)
            g_ppu_thread_entry_trampoline(&c->ctx);
        XLOCK();
        c->state = X_ENDED;                       /* the entry returned */
        xctx_return_locked(c, 0);
        XUNLOCK();
    }

    XLOCK();
    c->exited = 1;
    s_xthreads--;
    XWAKE(&c->cv);
    XUNLOCK();
#ifdef _WIN32
    return 0;
#else
    return NULL;
#endif
}

static int xctx_start_thread(XCtx* c)
{
#ifdef _WIN32
    c->thread = CreateThread(NULL, XCTX_HOST_STACK, xctx_thread, c, STACK_SIZE_PARAM_IS_A_RESERVATION, NULL);
    return c->thread != NULL;
#else
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, XCTX_HOST_STACK);
    int rc = pthread_create(&c->thread, &attr, xctx_thread, c);
    if (rc) {
        /* The default stack, rather than nothing; a deep lifted call chain may then overflow it. */
        fprintf(stderr, "[cellFiber] context 0x%08X: no %u MB host stack (error %d); using the default stack\n",
                c->ea, XCTX_HOST_STACK >> 20, rc);
        rc = pthread_create(&c->thread, NULL, xctx_thread, c);
    }
    pthread_attr_destroy(&attr);
    return rc == 0;
#endif
}

static void xctx_join_thread(XCtx* c)
{
#ifdef _WIN32
    WaitForSingleObject(c->thread, INFINITE);
    CloseHandle(c->thread);
#else
    pthread_join(c->thread, NULL);
#endif
}

/* PS3_FIBER_TRACE=<n>: one line per context Run, Switch, ReturnToThread and
 * return of a Run, with the guest thread and LR, kept in a ring of the last n
 * (trace_ring.h) and written to stderr at exit or on SIGUSR1, for a title
 * whose context is never resumed (the hang is at the end of the trace). */
static int xtrace_on(void)
{
    static int on = -1;
    if (on < 0) {
        /* =1 keeps 0050's meaning, "on": the last 4000 events (0050 printed the first 4000). */
        const unsigned long n = trace_ring_lines_for(getenv("PS3_FIBER_TRACE"));
        on = n > 0 && trace_ring_open((unsigned)n,
                                      stderr, "cellFiber") == 0;
        if (on)
            fprintf(stderr, "[cellFiber] PS3_FIBER_TRACE: keeping the last %lu events; written at exit"
#ifndef _WIN32
                            " and on SIGUSR1"
#endif
                            "\n", n);
    }
    return on;
}
static void xtrace(const char* what, u32 ctx_ea, s32 v)
{
    if (!xtrace_on()) return;
    const ppu_context* a = g_active_ctx;
    /* The guest callers above the import: each frame's back chain (r1 + 0)
     * and the LR its caller saved (back chain + 16). */
    u32 up[4] = {0, 0, 0, 0};
    if (a) {
        u32 sp = (u32)a->gpr[1];
        for (int i = 0; i < 4 && sp; i++) {
            const u32 back = (u32)vm_read64(sp);
            if (!back || back <= sp) break;
            up[i] = (u32)vm_read64(back + 16u);
            sp = back;
        }
    }
    trace_ring_addf("%s ctx=0x%08X v=%d thread=0x%llX lr=0x%08X < 0x%08X < 0x%08X < 0x%08X < 0x%08X",
                    what, ctx_ea, (int)v, a ? (unsigned long long)a->thread_id : 0ull, a ? (u32)a->lr : 0u,
                    up[0], up[1], up[2], up[3]);
}

int ps3_fiber_context_host_threads(void)
{
    XLOCK();
    const int n = s_xthreads;
    XUNLOCK();
    return n;
}

s32 _cellFiberPpuContextAttributeInitialize(CellFiberPpuContextAttribute* attr, u32 sdkVersion)
{
    (void)sdkVersion;
    const u32 ea = (u32)(uintptr_t)attr;
    if (!ea) return (s32)CELL_FIBER_ERROR_NULL_POINTER;
    if (ea % CELL_FIBER_PPU_CONTEXT_ATTRIBUTE_ALIGN) return (s32)CELL_FIBER_ERROR_ALIGN;
    vm_memset(ea, 0, CELL_FIBER_PPU_CONTEXT_ATTRIBUTE_SIZE);   /* debuggerSupport false */
    return CELL_OK;
}

s32 cellFiberPpuContextInitialize(CellFiberPpuContext* context, u32 entry, u64 arg, void* eaStack, u32 sizeStack,
                                  const CellFiberPpuContextAttribute* attr)
{
    (void)attr;
    const u32 ea       = (u32)(uintptr_t)context;
    const u32 stack_ea = (u32)(uintptr_t)eaStack;
    if (!ea || !entry || !stack_ea) return (s32)CELL_FIBER_ERROR_NULL_POINTER;
    if (ea % CELL_FIBER_PPU_CONTEXT_ALIGN) return (s32)CELL_FIBER_ERROR_ALIGN;
    if (sizeStack < XCTX_MIN_STACK) return (s32)CELL_FIBER_ERROR_INVAL;

    XLOCK();
    if (find_xctx(ea)) { XUNLOCK(); return (s32)CELL_FIBER_ERROR_STAT; }
    XCtx* c = s_xfree;
    if (c) {
        s_xfree = c->next;
    } else {
        c = (XCtx*)calloc(1, sizeof *c);
        if (!c) { XUNLOCK(); return (s32)CELL_FIBER_ERROR_NOMEM; }
        XCINIT(&c->cv);
    }
    /* A reused record keeps its condition variable (it is never copied) and its place in the reservation set. */
    c->next       = NULL;
    c->go         = 0;
    c->kill       = 0;
    c->exited     = 0;
    c->from       = 0;
    c->run        = NULL;
    memset(&c->thread, 0, sizeof c->thread);
    memset(&c->unwind, 0, sizeof c->unwind);
    memset(&c->ctx, 0, sizeof c->ctx);
    c->ea         = ea;
    c->opd        = entry;
    c->stack_ea   = stack_ea;
    c->stack_size = sizeStack;
    c->state      = X_READY;

    /* The initialising thread's identity and FP state until a Run hands it the running thread's. */
    const ppu_context* me = g_active_ctx;
    c->ctx.gpr[1]    = (stack_ea + sizeStack - FIBER_STACK_TOP_PAD) & ~0xFull;
    c->ctx.gpr[3]    = arg;
    c->ctx.gpr[13]   = me ? me->gpr[13] : 0;
    c->ctx.thread_id = me ? me->thread_id : FIBER_FALLBACK_THREAD_ID;
    c->ctx.fpscr     = me ? me->fpscr : 0;
    c->ctx.vscr      = me ? me->vscr : PPU_VSCR_NJ;
    c->ctx.cia       = entry;
    vm_write64((u32)c->ctx.gpr[1], 0);          /* the back chain ends here */

    /* Joins the reservation set before its host thread can run it (ppu_resv_register takes no lock). */
    if (!c->registered) {
        c->registered = 1;
        ppu_resv_register(&c->ctx);
    }
    if (!xctx_start_thread(c)) {
        c->next = s_xfree;
        s_xfree = c;
        XUNLOCK();
        return (s32)CELL_FIBER_ERROR_AGAIN;
    }
    s_xthreads++;
    c->next = s_xlive;
    s_xlive = c;
    XUNLOCK();

    static int s_logged = 0;
    if (s_logged < 8) {
        s_logged++;
        fprintf(stderr, "[cellFiber] context 0x%08X: entry=0x%08X arg=0x%llX stack=0x%08X+0x%X\n",
                ea, entry, (unsigned long long)arg, stack_ea, sizeStack);
    }
    return CELL_OK;
}

s32 cellFiberPpuContextFinalize(CellFiberPpuContext* context)
{
    const u32 ea = (u32)(uintptr_t)context;
    if (!ea) return (s32)CELL_FIBER_ERROR_NULL_POINTER;
    if (ea % CELL_FIBER_PPU_CONTEXT_ALIGN) return (s32)CELL_FIBER_ERROR_ALIGN;

    XLOCK();
    XCtx* c = find_xctx(ea);
    if (!c) { XUNLOCK(); return (s32)CELL_FIBER_ERROR_INVAL; }
    if (c->state == X_RUNNING) { XUNLOCK(); return (s32)CELL_FIBER_ERROR_STAT; }
    for (XCtx** pc = &s_xlive; *pc; pc = &(*pc)->next)
        if (*pc == c) { *pc = c->next; break; }
    c->kill = 1;
    XWAKE(&c->cv);
    while (!c->exited) XWAIT(&c->cv);
    XUNLOCK();

    xctx_join_thread(c);

    XLOCK();
    c->next = s_xfree;
    s_xfree = c;
    XUNLOCK();
    return CELL_OK;
}

s32 cellFiberPpuContextRun(CellFiberPpuContext* context, s32* cause, CellFiberPpuContext** fiberFrom,
                           const CellFiberPpuContextExecutionOption* option)
{
    (void)option;
    const u32 ea = (u32)(uintptr_t)context;
    if (!ea || !cause) return (s32)CELL_FIBER_ERROR_NULL_POINTER;
    if (ea % CELL_FIBER_PPU_CONTEXT_ALIGN) return (s32)CELL_FIBER_ERROR_ALIGN;
    if (t_xcur || t_cur) return (s32)CELL_FIBER_ERROR_PERM;    /* threads only */

    XLOCK();
    XCtx* c = find_xctx(ea);
    if (!c) { XUNLOCK(); return (s32)CELL_FIBER_ERROR_INVAL; }
    if (c->state == X_RUNNING || c->state == X_ENDED) { XUNLOCK(); return (s32)CELL_FIBER_ERROR_STAT; }
    XRun r;
    memset(&r, 0, sizeof r);
    XCINIT(&r.cv);
    xtrace("Run", ea, c->state);
    xctx_resume_locked(c, &r, 0, g_active_ctx);
    while (!r.done) XWAIT(&r.cv);
    XUNLOCK();
    XCDESTROY(&r.cv);
    xtrace("Run returned", r.from, r.cause);

    vm_write32((u32)(uintptr_t)cause, (u32)r.cause);
    if (fiberFrom) vm_write32((u32)(uintptr_t)fiberFrom, r.from);
    return CELL_OK;
}

s32 cellFiberPpuContextSwitch(CellFiberPpuContext* context, CellFiberPpuContext** fiberFrom,
                              const CellFiberPpuContextExecutionOption* option)
{
    (void)option;
    XCtx* me = t_xcur;
    if (!me) return (s32)CELL_FIBER_ERROR_PERM;
    const u32 ea = (u32)(uintptr_t)context;
    if (!ea) return (s32)CELL_FIBER_ERROR_NULL_POINTER;
    if (ea % CELL_FIBER_PPU_CONTEXT_ALIGN) return (s32)CELL_FIBER_ERROR_ALIGN;

    XLOCK();
    XCtx* to = find_xctx(ea);
    if (!to) { XUNLOCK(); return (s32)CELL_FIBER_ERROR_INVAL; }
    if (to == me || to->state == X_RUNNING || to->state == X_ENDED) { XUNLOCK(); return (s32)CELL_FIBER_ERROR_STAT; }
    xtrace("Switch", ea, (s32)me->ea);
    XRun* run = me->run;
    me->run   = NULL;
    me->state = X_SUSPENDED;
    xctx_resume_locked(to, run, me->ea, &me->ctx);
    xctx_suspend_locked(me);
    const u32 from = me->from;
    XUNLOCK();

    if (fiberFrom) vm_write32((u32)(uintptr_t)fiberFrom, from);
    return CELL_OK;
}

s32 cellFiberPpuContextReturnToThread(s32 cause)
{
    XCtx* me = t_xcur;
    if (!me) return (s32)CELL_FIBER_ERROR_PERM;
    xtrace("ReturnToThread", me->ea, cause);
    XLOCK();
    me->state = X_SUSPENDED;
    xctx_return_locked(me, cause);
    xctx_suspend_locked(me);
    XUNLOCK();
    return CELL_OK;
}

s32 cellFiberPpuContextCheckStackLimit(void)
{
    const XCtx* me = t_xcur;
    if (!me) return (s32)CELL_FIBER_ERROR_PERM;
    const u64 sp = me->ctx.gpr[1];
    if (sp < me->stack_ea || sp > (u64)me->stack_ea + me->stack_size) return (s32)CELL_FIBER_ERROR_STAT;
    return CELL_OK;
}

CellFiberPpuContext* cellFiberPpuContextSelf(void)
{
    const XCtx* me = t_xcur;
    return (CellFiberPpuContext*)(uintptr_t)(me ? me->ea : 0);
}
