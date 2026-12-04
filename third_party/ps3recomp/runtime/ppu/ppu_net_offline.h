/*
 * ps3recomp - sys_net offline model: bind, getsockname and inet_pton.
 *
 * Included by ppu_sysprx.cpp after its offline-model state (g_net_errno_ea,
 * s_net_next_fd, gcm_guest_alloc); a header so
 * runtime/ppu/tests/test_net_offline.cpp can drive the handlers alone.
 */
#pragma once
/* bind and getsockname: the offline stack still has local sockets, so a bind takes and a
 * getsockname reports the address it was bound to, with an ephemeral port for port 0 (as a
 * BSD stack assigns one); an unbound socket reports 0.0.0.0:0. getsockname was unresolved,
 * so it answered CELL_OK with the address left unwritten. sockaddr_in as the guest lays it
 * out: {u8 len, u8 family, u16 port, u32 addr, u8 zero[8]}, port and address in network
 * order. Errors follow libnet: -1 with errno (EBADF 9, EINVAL 22, EFAULT 14). */
#define NET_OFFLINE_FDS 1024
static uint8_t  s_net_bound[NET_OFFLINE_FDS][16];
static uint8_t  s_net_is_bound[NET_OFFLINE_FDS];
static uint16_t s_net_next_port = 49152;
static void net_fail(ppu_context* ctx, uint32_t err)
{
    if (!g_net_errno_ea) g_net_errno_ea = gcm_guest_alloc(4, 4);
    if (g_net_errno_ea) vm_write32(g_net_errno_ea, err);
    ctx->gpr[3] = (uint64_t)(int64_t)(int32_t)-1;
}
static bool net_open_fd(uint32_t s) { return s >= 3 && s < s_net_next_fd && s < NET_OFFLINE_FDS; }
static void hle_net_bind(ppu_context* ctx)
{
    const uint32_t s = (uint32_t)ctx->gpr[3], addr = (uint32_t)ctx->gpr[4], len = (uint32_t)ctx->gpr[5];
    if (!net_open_fd(s)) { net_fail(ctx, 9); return; }
    if (!addr) { net_fail(ctx, 14); return; }
    if (len < 8 || s_net_is_bound[s]) { net_fail(ctx, 22); return; }
    uint8_t* b = s_net_bound[s];
    memset(b, 0, 16);
    for (int i = 0; i < 8; i++) b[i] = vm_read8(addr + i);
    b[0] = 16; b[1] = 2;                        /* AF_INET */
    if (b[2] == 0 && b[3] == 0) {               /* port 0: an ephemeral port */
        const uint16_t port = s_net_next_port++;
        b[2] = (uint8_t)(port >> 8); b[3] = (uint8_t)port;
    }
    s_net_is_bound[s] = 1;
    ctx->gpr[3] = 0;
}
static void hle_net_getsockname(ppu_context* ctx)
{
    const uint32_t s = (uint32_t)ctx->gpr[3], addr = (uint32_t)ctx->gpr[4], lenp = (uint32_t)ctx->gpr[5];
    if (!net_open_fd(s)) { net_fail(ctx, 9); return; }
    if (!addr || !lenp) { net_fail(ctx, 14); return; }
    uint8_t unbound[16] = { 16, 2 };
    const uint8_t* b = s_net_is_bound[s] ? s_net_bound[s] : unbound;
    uint32_t n = vm_read32(lenp);
    if (n > 16) n = 16;
    for (uint32_t i = 0; i < n; i++) vm_write8(addr + i, b[i]);
    vm_write32(lenp, 16);
    ctx->gpr[3] = 0;
}
/* inet_pton(af, src, dst): AF_INET (2) only, as libnet; 1 and the 4 address bytes in network
 * order for a dotted quad, 0 (dst untouched) for anything else, -1 with EAFNOSUPPORT (47) for
 * another family. It was unresolved: 0 for every address, so every literal read as invalid. */
static void hle_net_inet_pton(ppu_context* ctx)
{
    const int32_t af = (int32_t)(uint32_t)ctx->gpr[3];
    const uint32_t src = (uint32_t)ctx->gpr[4], dst = (uint32_t)ctx->gpr[5];
    if (af != 2) { net_fail(ctx, 47); return; }
    if (!src || !dst) { net_fail(ctx, 14); return; }
    char text[64];
    uint32_t i = 0;
    for (; i + 1 < sizeof text; i++) { text[i] = (char)vm_read8(src + i); if (!text[i]) break; }
    text[i] = 0;
    /* exactly four decimal parts, each 0..255 with no leading zero, separated by '.' */
    uint8_t out[4];
    bool ok = true;
    size_t p = 0;
    for (int k = 0; ok && k < 4; k++) {
        if (text[p] < '0' || text[p] > '9') { ok = false; break; }
        if (text[p] == '0' && text[p + 1] >= '0' && text[p + 1] <= '9') { ok = false; break; }
        unsigned v = 0;
        while (text[p] >= '0' && text[p] <= '9') { v = v * 10 + (unsigned)(text[p++] - '0'); if (v > 255) break; }
        if (v > 255) { ok = false; break; }
        out[k] = (uint8_t)v;
        if (k < 3) { if (text[p] != '.') ok = false; else p++; }
    }
    if (ok && text[p] != 0) ok = false;
    if (ok) for (int k = 0; k < 4; k++) vm_write8(dst + k, out[k]);
    ctx->gpr[3] = ok ? 1 : 0;
}
