/*
 * test_mempool_module_list - the sys_mempool_* calls and sys_prx_get_module_list
 * (libs/system/sysPrxForUser.c).
 *
 * A memory pool hands out fixed-size blocks carved from a chunk the caller
 * owns; allocate_block waits for a free one, try_allocate_block answers 0 when
 * none is left. sys_prx_get_module_list lists the PRX modules loaded into the
 * process: the runtime loads none (every library is HLE), so the list is
 * empty. Behaviour follows RPCS3, apart from the guards recorded in the
 * source (NULL id pointer, zero block size, out of ids). Run by
 * tools/test_mempool_module_list.py.
 */
#include "../sysPrxForUser.c"
#include <assert.h>

/* hooks the runtime supplies; inert here */
uint8_t* vm_base;
int g_resv_store_active = 0;
uint32_t g_ww_lo = 0, g_ww_hi = 0;
ps3_guest_caller_fn g_ps3_guest_caller;
void ppu_resv_break_store(uint64_t ea) { (void)ea; }
int  spu_coh_is_reserved(uint32_t addr) { (void)addr; return 0; }
void spu_lockline_lock(void) {}
void spu_lockline_unlock(void) {}
void spu_coh_notify_write(uint32_t addr) { (void)addr; }
void ps3_ww_report_inline(uint32_t addr, uint64_t val, int width) { (void)addr; (void)val; (void)width; }
unsigned int ppu_active_lr(void) { return 0; }

static int fails = 0;
#define CHECK(c, ...) do { const int ok_ = (c); printf(ok_ ? "[PASS] " : "[FAIL] "); printf(__VA_ARGS__); \
                           printf("\n"); if (!ok_) fails++; } while (0)
#define P(ea) ((void*)(uintptr_t)(ea))

#define ID    0x100u
#define CHUNK 0x1000u   /* 8-byte aligned */

static u32 g_pool;
static volatile u32 g_got;
static void* waiter(void* a)
{
    (void)a;
    g_got = sys_mempool_allocate_block(g_pool);   /* blocks: the pool is empty */
    return NULL;
}

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    vm_base = calloc(1, 0x10000);

    /* --- sys_mempool_create --- */
    CHECK(sys_mempool_create(P(ID), P(CHUNK), 0x100, 0x200, 0) == (s32)CELL_EINVAL,
          "create: a block larger than the chunk is EINVAL");
    CHECK(sys_mempool_create(P(ID), P(CHUNK), 0x400, 0x100, 3) == (s32)CELL_EINVAL,
          "create: an alignment that is not a power of two is EINVAL");
    CHECK(sys_mempool_create(P(ID), P(CHUNK + 4), 0x400, 0x100, 0) == (s32)CELL_EINVAL,
          "create: a chunk off 8 bytes is EINVAL");
    CHECK(sys_mempool_create(P(ID), P(CHUNK), 0x400, 0, 0) == (s32)CELL_EINVAL,
          "create: a zero block size is EINVAL");
    vm_write32(ID, 0);
    CHECK(sys_mempool_create(P(ID), P(CHUNK), 0x400, 0x100, 16) == CELL_OK && vm_read32(ID) != 0,
          "create writes a pool id (%u)", vm_read32(ID));
    const u32 pool = vm_read32(ID);
    CHECK(sys_mempool_get_count(pool) == 4, "four blocks free (%llu)", (unsigned long long)sys_mempool_get_count(pool));

    /* --- allocation: the last block first, then 0 once empty --- */
    u32 b[4];
    for (int i = 0; i < 4; i++) b[i] = sys_mempool_try_allocate_block(pool);
    CHECK(b[0] == CHUNK + 0x300 && b[1] == CHUNK + 0x200 && b[2] == CHUNK + 0x100 && b[3] == CHUNK,
          "try_allocate hands out the blocks (0x%X 0x%X 0x%X 0x%X)", b[0], b[1], b[2], b[3]);
    CHECK(sys_mempool_try_allocate_block(pool) == 0, "try_allocate on an empty pool is 0");
    CHECK(sys_mempool_get_count(pool) == 0, "none free");

    /* --- free_block --- */
    CHECK(sys_mempool_free_block(pool, P(CHUNK + 0x800)) == (s32)CELL_EINVAL, "free: a block past the chunk is EINVAL");
    CHECK(sys_mempool_free_block(pool + 7, P(b[0])) == (s32)CELL_EINVAL, "free: an unknown pool is EINVAL");
    CHECK(sys_mempool_free_block(pool, P(b[1])) == CELL_OK && sys_mempool_get_count(pool) == 1, "free returns a block");
    CHECK(sys_mempool_allocate_block(pool) == b[1], "allocate takes it again");
    /* RPCS3 refuses only a block past the chunk's end: the end itself is taken */
    CHECK(sys_mempool_free_block(pool, P(CHUNK + 0x400)) == CELL_OK && sys_mempool_try_allocate_block(pool) == CHUNK + 0x400,
          "free: the chunk's end address is accepted (RPCS3's > test)");

    /* --- allocate_block waits for a free block --- */
    g_pool = pool;
    g_got = 0xFFFFFFFFu;
    pthread_t t;
    pthread_create(&t, NULL, waiter, NULL);
    usleep(50000);
    CHECK(g_got == 0xFFFFFFFFu, "allocate on an empty pool waits");
    sys_mempool_free_block(pool, P(b[2]));
    pthread_join(t, NULL);
    CHECK(g_got == b[2], "a free wakes it with that block (0x%X)", g_got);

    /* --- destroy --- */
    sys_mempool_destroy(pool);
    CHECK(sys_mempool_try_allocate_block(pool) == 0 && sys_mempool_free_block(pool, P(b[0])) == (s32)CELL_EINVAL,
          "a destroyed pool allocates nothing and frees nothing");
    CHECK(sys_mempool_get_count(pool) == CELL_EINVAL, "get_count on a destroyed pool is EINVAL");

    /* destroying a pool a thread waits on wakes it with 0; the last one out frees the pool */
    vm_write32(ID, 0);
    assert(sys_mempool_create(P(ID), P(CHUNK), 0x100, 0x100, 0) == CELL_OK);
    g_pool = vm_read32(ID);
    assert(sys_mempool_try_allocate_block(g_pool) == CHUNK);
    g_got = 0xFFFFFFFFu;
    pthread_create(&t, NULL, waiter, NULL);
    usleep(50000);
    CHECK(g_got == 0xFFFFFFFFu, "a second pool's allocate waits");
    sys_mempool_destroy(g_pool);
    pthread_join(t, NULL);
    CHECK(g_got == 0, "destroy wakes the waiter with 0 (0x%X)", g_got);
    vm_write32(ID, 0);
    CHECK(sys_mempool_create(P(ID), P(CHUNK), 0x100, 0x100, 0) == CELL_OK && sys_mempool_get_count(vm_read32(ID)) == 1,
          "a pool created afterwards works");
    sys_mempool_destroy(vm_read32(ID));

    /* --- sys_prx_get_module_list: { u64 size; u32 max; u32 count; u32 idlist; } --- */
    const u32 INFO = 0x2000, LIST = 0x2100;
    CHECK(sys_prx_get_module_list(0, NULL) == (s32)CELL_EINVAL, "module list: NULL info is EINVAL");
    memset(vm_base + INFO, 0, 0x18);
    vm_write32(INFO + 0x08, 8);
    CHECK(sys_prx_get_module_list(0, P(INFO)) == (s32)CELL_EINVAL, "module list: a NULL id list is EINVAL");
    vm_write32(INFO + 0x0C, 0xDEAD);
    vm_write32(INFO + 0x10, LIST);
    vm_write32(LIST, 0xAAAAAAAAu);
    CHECK(sys_prx_get_module_list(0, P(INFO)) == CELL_OK && vm_read32(INFO + 0x0C) == 0 &&
          vm_read32(INFO + 0x08) == 8 && vm_read32(LIST) == 0xAAAAAAAAu,
          "module list: no PRX is loaded (count %u, max %u)", vm_read32(INFO + 0x0C), vm_read32(INFO + 0x08));

    if (fails) { printf("%d check(s) failed\n", fails); return 1; }
    puts("test_mempool_module_list: OK");
    return 0;
}
