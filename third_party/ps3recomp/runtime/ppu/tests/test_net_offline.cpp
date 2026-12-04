/*
 * ps3recomp - the sys_net offline model's bind, getsockname and inet_pton
 * (runtime/ppu/ppu_net_offline.h, included by ppu_sysprx.cpp).
 *
 * getsockname (0x13EFE7F5) and inet_pton (0x8AF3825E) were unresolved, so they
 * answered CELL_OK with nothing written, and bind did not record the address.
 * Checks: bind keeps the address (an ephemeral port for port 0), getsockname
 * reports it (0.0.0.0:0 when unbound) and the 16-byte length, bad descriptors
 * and NULL pointers are -1 with errno, inet_pton parses dotted quads only.
 * Run by tools/test_net_offline.py.
 */
#include "../ppu_memory.h"
#include <stdio.h>

extern "C" {
uint8_t* vm_base;
int g_resv_store_active = 0;
uint32_t g_ww_lo = 0, g_ww_hi = 0;
void ppu_resv_break_store(uint64_t ea) { (void)ea; }
int  spu_coh_is_reserved(uint32_t addr) { (void)addr; return 0; }
void spu_lockline_lock(void) {}
void spu_lockline_unlock(void) {}
void spu_coh_notify_write(uint32_t addr) { (void)addr; }
void ps3_ww_report_inline(uint32_t addr, uint64_t val, int width) { (void)addr; (void)val; (void)width; }
}
static uint32_t g_net_errno_ea = 0;
static uint32_t s_net_next_fd = 3;
static unsigned int gcm_guest_alloc(unsigned int size, unsigned int align) { (void)size; (void)align; return 0xF000; }
#include "../ppu_net_offline.h"

static int fails = 0;
#define CHECK(c, ...) do { const int ok_ = (c); printf(ok_ ? "[PASS] " : "[FAIL] "); printf(__VA_ARGS__); \
                           printf("\n"); if (!ok_) fails++; } while (0)
static ppu_context ctx;
static int32_t call(void (*f)(ppu_context*), uint64_t a, uint64_t b, uint64_t c)
{
    memset(&ctx, 0, sizeof ctx); ctx.gpr[3] = a; ctx.gpr[4] = b; ctx.gpr[5] = c; f(&ctx);
    return (int32_t)(uint32_t)ctx.gpr[3];
}

static uint32_t errno_v() { return vm_read32(0xF000); }

int main()
{
    static uint8_t mem[1 << 16];
    vm_base = mem;
    s_net_next_fd = 5;   /* sockets 3 and 4 are open */
    /* sockaddr_in at 0x100: len 16, AF_INET, port 8080, 192.168.0.2 */
    const uint8_t sa[16] = { 16, 2, 0x1F, 0x90, 192, 168, 0, 2 };
    memcpy(mem + 0x100, sa, 16);

    vm_write32(0x300, 16);
    CHECK(call(hle_net_getsockname, 3, 0x200, 0x300) == 0 && mem[0x200] == 16 && mem[0x201] == 2 &&
          mem[0x202] == 0 && mem[0x203] == 0 && vm_read32(0x204) == 0, "an unbound socket reports 0.0.0.0:0");
    CHECK(call(hle_net_bind, 3, 0x100, 16) == 0, "bind 192.168.0.2:8080");
    CHECK(call(hle_net_bind, 3, 0x100, 16) == -1 && errno_v() == 22, "a second bind is EINVAL");
    memset(mem + 0x200, 0xEE, 16);
    vm_write32(0x300, 16);
    CHECK(call(hle_net_getsockname, 3, 0x200, 0x300) == 0 && memcmp(mem + 0x200, sa, 16) == 0 &&
          vm_read32(0x300) == 16, "getsockname reports the bound address and length 16");
    memcpy(mem + 0x110, sa, 16); mem[0x112] = mem[0x113] = 0;   /* port 0 */
    CHECK(call(hle_net_bind, 4, 0x110, 16) == 0, "bind with port 0");
    vm_write32(0x300, 8);
    memset(mem + 0x200, 0xEE, 16);
    CHECK(call(hle_net_getsockname, 4, 0x200, 0x300) == 0 && (mem[0x202] << 8 | mem[0x203]) >= 49152 &&
          mem[0x208] == 0xEE && vm_read32(0x300) == 16,
          "port 0 gets an ephemeral port; only *addrlen bytes are written; the length says 16");
    CHECK(call(hle_net_getsockname, 9, 0x200, 0x300) == -1 && errno_v() == 9, "a socket never opened is EBADF");
    CHECK(call(hle_net_bind, 4, 0, 16) == -1 && errno_v() == 14, "bind with no address is EFAULT");
    CHECK(call(hle_net_getsockname, 3, 0x200, 0) == -1 && errno_v() == 14, "getsockname with no length is EFAULT");

    struct { const char* text; int ret; uint8_t b[4]; } cases[] = {
        { "127.0.0.1", 1, { 127, 0, 0, 1 } }, { "255.255.255.255", 1, { 255, 255, 255, 255 } },
        { "0.0.0.0", 1, { 0, 0, 0, 0 } },     { "256.1.1.1", 0, {} }, { "1.2.3", 0, {} },
        { "1.2.3.4.5", 0, {} },               { "01.2.3.4", 0, {} },  { "a.b.c.d", 0, {} },
        { "1.2.3.4 ", 0, {} },                { "", 0, {} },
    };
    for (auto& c : cases) {
        strcpy((char*)mem + 0x400, c.text);
        memset(mem + 0x500, 0xEE, 4);
        const int32_t r = call(hle_net_inet_pton, 2, 0x400, 0x500);
        const bool bytes = c.ret ? memcmp(mem + 0x500, c.b, 4) == 0 : mem[0x500] == 0xEE;
        CHECK(r == c.ret && bytes, "inet_pton(\"%s\") = %d", c.text, r);
    }
    CHECK(call(hle_net_inet_pton, 28, 0x400, 0x500) == -1 && errno_v() == 47, "inet_pton of AF_INET6 is EAFNOSUPPORT");
    printf("%s (%d failed)\n", fails ? "FAIL" : "PASS", fails);
    return fails ? 1 : 0;
}
