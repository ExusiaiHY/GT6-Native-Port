/* sys_event_queue_destroy through the real runtime/syscalls/sys_event.c: lv2's
 * modes (0 / SYS_EVENT_QUEUE_DESTROY_FORCE), EBUSY with a blocked receiver,
 * and a forced destroy waking it with CELL_ECANCELED. Run by
 * tools/test_event_queue_destroy.py. */
#include "../runtime/syscalls/sys_event.c"
#include <assert.h>
#include <pthread.h>
#include <unistd.h>

/* Runtime data and hooks sys_event.c refers to; inert here. */
uint8_t* vm_base;
uint32_t ppu_vm_size;
uint32_t g_spu_pending_evt[3];
int      g_spu_pending_evt_valid;
size_t spu_elf_image_size(const uint8_t* e, size_t m) { (void)e; (void)m; return 0; }
int spu_workload_dispatch_async(const uint8_t* a, uint32_t b, uint32_t c) { (void)a; (void)b; (void)c; return 0; }
void ydkj_release_pending_threads(void) {}
void ppu_thread_note_block(uint64_t tid) { (void)tid; }
int spu_dispatch_frame_by_queue(uint32_t q, uint32_t f) { (void)q; (void)f; return 0; }
void ppu_dump_guest_stack(ppu_context* c, const char* t) { (void)c; (void)t; }

static int fails;
#define CHECK(c, ...) do { const int ok_ = (c); printf(ok_ ? "[PASS] " : "[FAIL] "); printf(__VA_ARGS__); \
                           printf("\n"); if (!ok_) fails++; } while (0)

static uint32_t g_q;
static volatile int64_t g_rc = 1;
static void* receiver(void* a)
{
    (void)a;
    ppu_context c; memset(&c, 0, sizeof c);
    c.gpr[3] = g_q; c.gpr[4] = 0x2000; c.gpr[5] = 0;   /* wait forever */
    g_rc = sys_event_queue_receive(&c);
    return NULL;
}

static uint32_t create(void)
{
    ppu_context c; memset(&c, 0, sizeof c);
    c.gpr[3] = 0x1000; c.gpr[4] = 0; c.gpr[5] = 0x1234; c.gpr[6] = 8;
    assert(sys_event_queue_create(&c) == CELL_OK);
    const uint8_t* p = (const uint8_t*)vm_to_host(0x1000);
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

static int64_t destroy(uint32_t q, int32_t mode)
{
    ppu_context c; memset(&c, 0, sizeof c);
    c.gpr[3] = q; c.gpr[4] = (uint64_t)(int64_t)mode;
    return sys_event_queue_destroy(&c);
}

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    assert(vm_init() == CELL_OK);
    assert(vm_commit(0x1000, 0x10000) == CELL_OK);

    g_q = create();
    pthread_t t;
    pthread_create(&t, NULL, receiver, NULL);
    for (int i = 0; i < 200 && !g_sys_event_queues[g_q - 1].waiters; i++) usleep(5000);
    CHECK(g_sys_event_queues[g_q - 1].waiters == 1, "the receiver is blocked in the queue");
    CHECK((uint32_t)destroy(g_q, 0) == CELL_EBUSY, "destroy without FORCE while a thread waits is EBUSY");
    CHECK((uint32_t)destroy(g_q, 2) == CELL_EINVAL, "an unknown mode is EINVAL");
    CHECK((uint32_t)destroy(0x7FFF, 2) == CELL_EINVAL, "an unknown mode on an unknown id is EINVAL (the mode is checked first)");
    CHECK(g_rc == 1, "the receiver is still blocked");
    CHECK(destroy(g_q, SYS_EVENT_QUEUE_DESTROY_FORCE) == CELL_OK, "destroy with FORCE");
    for (int i = 0; i < 400 && g_rc == 1; i++) usleep(5000);
    pthread_join(t, NULL);
    CHECK((uint32_t)g_rc == CELL_ECANCELED, "the blocked receiver returns CELL_ECANCELED (0x%08X)", (uint32_t)g_rc);
    CHECK((uint32_t)destroy(g_q, SYS_EVENT_QUEUE_DESTROY_FORCE) == CELL_ESRCH, "a destroyed queue is ESRCH");
    const uint32_t q2 = create();
    CHECK(q2 == g_q, "the slot is reused once its receiver has left (%u)", q2);
    CHECK(destroy(q2, 0) == CELL_OK, "destroy of a queue nobody waits on, mode 0");

    vm_shutdown();
    if (fails) { printf("%d check(s) failed\n", fails); return 1; }
    puts("test_event_queue_destroy: OK");
    return 0;
}
