/*
 * ps3recomp - cellDmux HLE implementation: a PAMF demuxer core.
 *
 * PAMF is an MPEG-2 program stream in 2048-byte packs: a pack header, an
 * optional system header (with a private stream 2 that marks the next video
 * AU as a random access point), then one PES packet. Video is AVC or MPEG-2
 * on stream_id 0xE0-0xEF; audio and user data are private stream 1 (0xBD)
 * whose first payload byte is the private_stream_id (0x00-0x0F ATRAC3plus,
 * 0x30 AC3, 0x40 LPCM, 0x20 user data) followed by a 4-byte audio header.
 *
 * The libdmux contract (behaviour as RPCS3's cellDmux.cpp / cellDmuxPamf.cpp
 * describe it, read as a reference only; no code taken):
 *  - SetStream hands one buffer; a demux thread splits it and, for every
 *    complete access unit of an enabled ES, copies the AU into that ES's
 *    memory, queues its CellDmuxAuInfo and calls the ES callback with
 *    AU_FOUND; when the buffer is used up the demuxer callback gets
 *    DEMUX_DONE and the next SetStream is accepted (BUSY before that).
 *  - AVC AUs run from one access unit delimiter (00 00 01 09) to the next;
 *    ATRAC3plus AUs are the 0x0FD0-synced frames, ((hdr & 0x3FF) + 1) * 8 + 8
 *    bytes. An AU takes the PTS/DTS of the latest PES header seen before it
 *    began (once: later AUs get none, 0xFFFFFFFF/0xFFFFFFFF); a private
 *    stream 2 makes the next video AU a random access point.
 *  - The AU queue holds 0x40 AUs plus one kept for the AU a flush produces;
 *    when it (or the ES memory) is full the demux thread waits for ReleaseAu.
 *    GetAu/PeekAu hand out guest pointers to the AU info and its specific
 *    info; ReleaseAu frees the oldest AU taken or not.
 *  - FlushEs (only while stopped) emits the AU in progress and FLUSH_DONE.
 *
 * Callbacks run on a host thread through g_ps3_guest_caller, as the vdec idle
 * drain does; lv2 runs them on libdmux's PPU thread.
 *
 * D104 step 2. Off by default: without PS3_DMUX_PAMF=1 QueryAttr and the
 * open calls still check their arguments and answer CELL_DMUX_ERROR_FATAL
 * (D57), because the decoders behind it (cellVdec AVC, cellAdec ATRAC3plus)
 * do not decode yet. LPCM, AC3 and M2V are demuxed by stream id but not split
 * into AUs (ponytail: not needed by any title seen; their ES answers FATAL at
 * EnableEs instead of handing out wrong AUs).
 */

#include "cellDmux.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <time.h>
#include "../../runtime/ppu/ppu_memory.h"   /* vm_read*/vm_write*, vm_ptr8 */
#include "../guest_struct.h"
#include "ps3emu/guest_call.h"

#define DMUX_STREAM_TYPE_PAMF 1u   /* CELL_DMUX_STREAM_TYPE_PAMF (0 is UNDEF) */

static int dmux_core_enabled(void)
{
    static int on = -1;
    if (on < 0) {
        const char* e = getenv("PS3_DMUX_PAMF");
        on = (e && *e && *e != '0') ? 1 : 0;
    }
    return on;
}

/* ---------------------------------------------------------------------------
 * Sizes. The memory sizes follow libdmux's formulas as RPCS3 reproduces them
 * (DmuxContext 0xC0, DmuxEsContext 0x50, a queue element 0x38, the PAMF core's
 * context 0x3D880 + 0x1C + 0xE7B), so a title allocates what it would on a
 * console; this core uses less of it.
 * -----------------------------------------------------------------------*/
#define DMUX_MAX            4
#define DMUX_ES_MAX         8
#define DMUX_AUQ            0x41u          /* 0x40 + the flush slot */
#define DMUX_ES_HDR         0x80u          /* the ES handle block; message at +0x40 */
#define DMUX_SLOT           0x40u          /* AU info 0x28 at +0, specific info at +0x30 */
#define DMUX_SPEC_OFF       0x30u

static u32 align_up(u32 v, u32 a) { return (v + a - 1u) & ~(a - 1u); }

static u32 dmux_attr_mem_size(void)
{
    return align_up(0xC0u + 0x40u * 4u + 0x50u, 0x10u) + (0x1Cu + 0x3D880u + 0xE7Bu) + 0xFu;
}

/* ES kinds this core splits into AUs. */
enum { ES_INVALID = 0, ES_AVC, ES_M2V, ES_ATRACX, ES_AC3, ES_LPCM, ES_USER };

static int es_kind(u32 sid, u32 psid, u32 is_avc)
{
    if ((sid & 0xF0u) == 0xE0u) return is_avc ? ES_AVC : ES_M2V;
    if (sid != 0xBDu) return ES_INVALID;
    switch (psid & 0xF0u) {
    case 0x00: return ES_ATRACX;
    case 0x30: return ES_AC3;
    case 0x40: return ES_LPCM;
    case 0x20: return ES_USER;
    default:   return ES_INVALID;
    }
}

/* The ES memory a title must give EnableEs, for the given ES specific info
 * (AVC: { u32 level }, levels 21..42; none means 4.2). */
static u32 dmux_es_mem_size(int kind, u32 spec_ea)
{
    u32 spec_size, queue_buf;
    switch (kind) {
    case ES_AVC: {
        spec_size = 4;
        u32 level = spec_ea ? vm_read32(spec_ea) : 42;
        switch (level) {
        case 21: queue_buf = 0xB00C0;  break;
        case 30: queue_buf = 0x19F2E0; break;
        case 31: queue_buf = 0x260120; break;
        case 32: queue_buf = 0x35F6C0; break;
        case 41: queue_buf = 0x45E870; break;
        default: queue_buf = 0x46A870; break;
        }
        break; }
    case ES_ATRACX: spec_size = 0; queue_buf = 0x6400; break;
    default: return 0;
    }
    const u32 core = spec_size * 0x40u + queue_buf + 0x7Fu + 0x98u + 0xFu + 0x14u;
    return align_up(0x50u + DMUX_AUQ * (spec_size + 0x38u), 0x10u) + core + 0xFu;
}

/* ---------------------------------------------------------------------------
 * State. One mutex and condition for everything: the demux threads wait on
 * it for queue room and new streams, the API calls signal it.
 * -----------------------------------------------------------------------*/
typedef struct { u32 addr, size; } AuRec;

typedef struct {
    u8* p; size_t n, cap;
} Buf;

struct Dmux;

typedef struct {
    int used;
    struct Dmux* d;
    u32 ea;                 /* handle: the ES block in the title's memory */
    u32 sid, psid;
    int kind;
    u32 cbFunc, cbArg;
    u32 slotsEa, ringLo, ringHi;
    u32 wr, rd;             /* AU data ring */
    u32 qback, qfront, qrel, qsize, qalloc;
    AuRec rec[DMUX_AUQ];
    /* parser */
    Buf pend;
    int started;            /* an AU is in progress in pend */
    size_t scan;            /* AVC: where the delimiter search resumes */
    u64 pts, dts; int rap;  /* from the PES headers, for the next AU to begin */
    u64 apts, adts; int arap;
    /* complete AUs not yet queued */
    struct { u8* p; u32 n; u64 pts, dts; int rap; } ready[8];
    int nready;
    int flush_req;
    u32 nFound, nGot, nReleased;   /* AUs queued, taken by GetAu, released (diagnostics) */
    u64 lastPts;                   /* the last PES time stamp seen (diagnostics) */
} DmuxEs;

typedef struct Dmux {
    int used;
    u32 ea;                 /* handle */
    u32 cbFunc, cbArg;
    pthread_t th; int th_started; int quit;
    int running;            /* a stream is set and DEMUX_DONE not yet sent */
    u32 sAddr, sSize, sPos; u64 userData;
    int reset_req;
    u32 done_count;         /* DEMUX_DONEs sent (ResetStreamAndWaitDone) */
    DmuxEs es[DMUX_ES_MAX];
} Dmux;

static Dmux s_dmux[DMUX_MAX];
static pthread_mutex_t s_mx = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t s_cv = PTHREAD_COND_INITIALIZER;

static Dmux* dmux_of(u32 ea)
{
    if (!ea) return NULL;
    for (int i = 0; i < DMUX_MAX; i++)
        if (s_dmux[i].used && s_dmux[i].ea == ea) return &s_dmux[i];
    return NULL;
}

static DmuxEs* es_of(u32 ea)
{
    if (!ea) return NULL;
    for (int i = 0; i < DMUX_MAX; i++)
        if (s_dmux[i].used)
            for (int j = 0; j < DMUX_ES_MAX; j++)
                if (s_dmux[i].es[j].used && s_dmux[i].es[j].ea == ea) return &s_dmux[i].es[j];
    return NULL;
}

static void buf_append(Buf* b, const u8* p, size_t n)
{
    if (b->n + n > b->cap) {
        size_t c = b->cap ? b->cap : 0x10000;
        while (c < b->n + n) c *= 2;
        b->p = (u8*)realloc(b->p, c);
        b->cap = c;
    }
    memcpy(b->p + b->n, p, n);
    b->n += n;
}

static void buf_drop(Buf* b, size_t n)
{
    if (n >= b->n) { b->n = 0; return; }
    memmove(b->p, b->p + n, b->n - n);
    b->n -= n;
}

static void es_clear_parser(DmuxEs* e)
{
    e->pend.n = 0;
    e->started = 0;
    e->scan = 0;
    for (int i = 0; i < e->nready; i++) free(e->ready[i].p);
    e->nready = 0;
}

static void es_clear_queue(DmuxEs* e)
{
    e->qback = e->qfront = e->qrel = e->qsize = e->qalloc = 0;
    e->wr = e->rd = e->ringLo;
}

/* ---------------------------------------------------------------------------
 * Callbacks (called with s_mx released)
 * -----------------------------------------------------------------------*/
static void write_msg(u32 ea, u32 type, u64 info)
{
    vm_write32(ea, type);
    vm_write32(ea + 4, 0);
    vm_write64(ea + 8, info);
}

static void dmux_cb(u32 dmux_ea, u32 cbFunc, u32 cbArg, u32 type, u64 info)
{
    const u32 msg = dmux_ea + 0x40u;
    write_msg(msg, type, info);
    if (cbFunc && g_ps3_guest_caller)
        g_ps3_guest_caller(cbFunc, dmux_ea, msg, cbArg, 0, 0, 0, 0, 0);
}

static void es_cb(u32 dmux_ea, u32 es_ea, u32 cbFunc, u32 cbArg, u32 type, u64 info)
{
    const u32 msg = es_ea + 0x40u;
    write_msg(msg, type, info);
    if (cbFunc && g_ps3_guest_caller)
        g_ps3_guest_caller(cbFunc, dmux_ea, es_ea, msg, cbArg, 0, 0, 0, 0);
}

/* ---------------------------------------------------------------------------
 * AU parsing
 * -----------------------------------------------------------------------*/
#define TS_NONE (~0ull)

static void au_begin(DmuxEs* e)
{
    e->apts = e->pts; e->adts = e->dts; e->arap = e->rap;
    e->pts = e->dts = TS_NONE; e->rap = 0;
    e->started = 1;
}

/* Move pend[0..n) to the ready list. Returns 0 when the list is full. */
static int au_complete(DmuxEs* e, size_t n)
{
    if (e->nready == (int)(sizeof e->ready / sizeof e->ready[0])) return 0;
    u8* p = (u8*)malloc(n ? n : 1);
    memcpy(p, e->pend.p, n);
    e->ready[e->nready].p = p;
    e->ready[e->nready].n = (u32)n;
    e->ready[e->nready].pts = e->apts;
    e->ready[e->nready].dts = e->adts;
    e->ready[e->nready].rap = e->arap;
    e->nready++;
    buf_drop(&e->pend, n);
    e->started = 0;
    return 1;
}

static void parse_avc(DmuxEs* e)
{
    size_t i = e->scan;
    for (;;) {
        for (; i + 4 <= e->pend.n; i++) {
            const u8* q = e->pend.p + i;
            if (q[0] == 0 && q[1] == 0 && q[2] == 1 && q[3] == 9) break;
        }
        if (i + 4 > e->pend.n) break;
        if (!e->started) {
            buf_drop(&e->pend, i);            /* bytes before the first delimiter */
            au_begin(e);
            i = 1;
            continue;
        }
        if (i == 0) { i = 1; continue; }
        if (!au_complete(e, i)) { e->scan = 0; return; }
        au_begin(e);                          /* the delimiter starts the next AU */
        i = 1;
    }
    if (!e->started && e->pend.n > 3) buf_drop(&e->pend, e->pend.n - 3);
    e->scan = e->pend.n >= 3 ? e->pend.n - 3 : 0;
    if (e->started && e->scan == 0) e->scan = 1;
}

static u32 atracx_au_size(const u8* p)
{
    const u32 v = ((u32)p[2] << 8 | p[3]) & 0x3FFu;
    return v < 0x200u ? (v + 1u) * 8u + 8u : 0u;
}

static void parse_atracx(DmuxEs* e)
{
    for (;;) {
        if (!e->started) {
            size_t i = 0;
            while (i + 2 <= e->pend.n && !(e->pend.p[i] == 0x0F && e->pend.p[i + 1] == 0xD0)) i++;
            buf_drop(&e->pend, i);
            if (e->pend.n < 2) return;
            au_begin(e);
        }
        if (e->pend.n < 4) return;
        const u32 size = atracx_au_size(e->pend.p);
        if (!size) {                          /* not a frame header: resync */
            e->started = 0;
            buf_drop(&e->pend, 1);
            continue;
        }
        if (e->pend.n < size) return;
        if (!au_complete(e, size)) return;
    }
}

static void es_feed(DmuxEs* e, const u8* p, size_t n)
{
    buf_append(&e->pend, p, n);
    if (e->kind == ES_AVC) parse_avc(e);
    else if (e->kind == ES_ATRACX) parse_atracx(e);
}

static int es_parse_pending(DmuxEs* e)
{
    if (e->kind == ES_AVC) parse_avc(e);
    else if (e->kind == ES_ATRACX) parse_atracx(e);
    return e->nready;
}

/* ---------------------------------------------------------------------------
 * AU queue and ring (called with s_mx held)
 * -----------------------------------------------------------------------*/
static u32 ring_alloc(DmuxEs* e, u32 n)
{
    n = align_up(n ? n : 1, 0x10u);
    if (e->qalloc == 0) e->wr = e->rd = e->ringLo;
    if (e->wr >= e->rd) {
        if (e->ringHi - e->wr >= n) { u32 a = e->wr; e->wr += n; return a; }
        if (e->rd - e->ringLo > n) { e->wr = e->ringLo + n; return e->ringLo; }
        return 0;
    }
    if (e->rd - e->wr > n) { u32 a = e->wr; e->wr += n; return a; }
    return 0;
}

/* Queue ready[0]. 0: no room yet (wait), 1: queued. */
static int es_push_ready(DmuxEs* e, u64 user_data, int for_flush)
{
    if (e->qalloc >= DMUX_AUQ - (for_flush ? 0u : 1u)) return 0;
    u32 n = e->ready[0].n;
    const u32 cap = e->ringHi - e->ringLo - 0x20u;
    if (n > cap) {
        printf("[cellDmux] AU of %u bytes is larger than the ES memory (%u): cut\n", n, cap);
        n = cap;
    }
    const u32 addr = ring_alloc(e, n);
    if (!addr) return 0;
    memcpy(vm_ptr8(addr), e->ready[0].p, n);
    const u32 slot = e->slotsEa + e->qback * DMUX_SLOT;
    for (u32 o = 0; o < DMUX_SLOT; o += 4) vm_write32(slot + o, 0);
    vm_write32(slot + 0x00, addr);
    vm_write32(slot + 0x04, n);
    vm_write32(slot + 0x08, n);                       /* auMaxSize */
    vm_write8 (slot + 0x0C, (u8)(e->ready[0].rap ? 1 : 0));
    vm_write64(slot + 0x10, user_data);
    const u64 pts = e->ready[0].pts, dts = e->ready[0].dts;
    vm_write32(slot + 0x18, pts == TS_NONE ? 0xFFFFFFFFu : (u32)(pts >> 32));
    vm_write32(slot + 0x1C, pts == TS_NONE ? 0xFFFFFFFFu : (u32)pts);
    vm_write32(slot + 0x20, dts == TS_NONE ? 0xFFFFFFFFu : (u32)(dts >> 32));
    vm_write32(slot + 0x24, dts == TS_NONE ? 0xFFFFFFFFu : (u32)dts);
    e->rec[e->qback].addr = addr;
    e->rec[e->qback].size = n;
    e->qback = (e->qback + 1u) % DMUX_AUQ;
    e->qsize++;
    e->qalloc++;
    e->nFound++;
    free(e->ready[0].p);
    memmove(&e->ready[0], &e->ready[1], sizeof(e->ready[0]) * (size_t)(e->nready - 1));
    e->nready--;
    return 1;
}

/* ---------------------------------------------------------------------------
 * The demux thread
 * -----------------------------------------------------------------------*/
static u64 pes_ts(const u8* q)
{
    return ((u64)((q[0] >> 1) & 7u) << 30) | ((u64)(((u32)q[1] << 8 | q[2]) >> 1) << 15) |
           (u64)(((u32)q[3] << 8 | q[4]) >> 1);
}

static u32 be16p(const u8* p) { return (u32)p[0] << 8 | p[1]; }
static u32 be32p(const u8* p) { return (u32)p[0] << 24 | (u32)p[1] << 16 | (u32)p[2] << 8 | p[3]; }

static DmuxEs* es_find(Dmux* d, u32 sid, u32 psid)
{
    for (int j = 0; j < DMUX_ES_MAX; j++) {
        DmuxEs* e = &d->es[j];
        if (!e->used) continue;
        if ((sid & 0xF0u) == 0xE0u ? e->sid == sid : (e->sid == 0xBDu && sid == 0xBDu && e->psid == psid))
            return e;
    }
    return NULL;
}

/* One 2048-byte pack. Returns 1 for a program end code. */
static int dmux_pack(Dmux* d, const u8* p, u32 n)
{
    if (n < 4) return 0;
    const u32 code = be32p(p);
    if (code == 0x000001B9u) return 1;
    if (code != 0x000001BAu || n < 14) return 0;
    u32 o = 14u + (p[13] & 7u);
    if (o + 9 > n) return 0;
    if (be32p(p + o) == 0x000001BBu) {
        o += 6u + be16p(p + o + 4);
        if (o + 9 > n) return 0;
        if (be32p(p + o) == 0x000001BFu) {
            const u32 len = 6u + be16p(p + o + 4);
            if (o + 8 <= n) {
                DmuxEs* v = es_find(d, 0xE0u | (be16p(p + o + 6) & 0xFu), 0);
                if (v) v->rap = 1;
            }
            o += len;
            if (o + 9 > n) return 0;
        }
    }
    const u8* q = p + o;
    if ((be32p(q) >> 8) != 1u) return 0;
    const u32 sid = q[3];
    const u32 plen = 6u + be16p(q + 4);
    const u32 hlen = 9u + q[8];
    if (o + plen > n || plen <= hlen) return 0;
    const u8* data = q + hlen;
    u32 dlen = plen - hlen;
    DmuxEs* e = es_find(d, sid, sid == 0xBDu ? data[0] : 0);
    if (!e) return 0;
    /* A PTS needs 5 header bytes, PTS+DTS 10 (patch 0073: read past the
     * header before). CellDmuxAuInfoEx is CellDmuxAuInfo (RPCS3's model),
     * so +8 auMaxSize stands for both. */
    const int has_pts = (q[7] & 0x80) && q[8] >= 5, has_dts = (q[7] & 0x40) && q[8] >= 10;
    if (has_pts) e->pts = e->lastPts = pes_ts(q + 9);
    { static unsigned n_v, n_a;                 /* the first time stamps of each kind */
      unsigned* n = e->kind == ES_AVC ? &n_v : &n_a;
      if ((q[7] & 0xC0) && *n < 6) { (*n)++;
          printf("[cellDmux] PES 0x%02X/0x%02X %u bytes: PTS %llu%s\n", sid, e->psid, dlen,
                 (unsigned long long)(has_pts ? pes_ts(q + 9) : 0), q[7] & 0x40 ? " (+DTS)" : ""); } }
    if (has_dts) e->dts = pes_ts(q + 14);
    if (sid == 0xBDu) {                       /* private_stream_id + 3 header bytes */
        if (dlen < 4) return 0;
        data += 4; dlen -= 4;
    }
    es_feed(e, data, dlen);
    return 0;
}

/* Queue every ready AU of every ES, calling AU_FOUND for each; waits for
 * room. Returns with s_mx held; 0 if a reset/close interrupted it. */
static int dmux_drain_ready(Dmux* d)
{
    for (;;) {
        DmuxEs* e = NULL;
        for (int j = 0; j < DMUX_ES_MAX && !e; j++)
            if (d->es[j].used && d->es[j].nready) e = &d->es[j];
        if (!e) return 1;
        if (d->quit || d->reset_req) return 0;
        if (!es_push_ready(e, d->userData, 0)) {
            /* Waiting for room: say every 10 s which queue is full. */
            struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts); ts.tv_sec += 10;
            if (pthread_cond_timedwait(&s_cv, &s_mx, &ts) != 0) {
                for (int j = 0; j < DMUX_ES_MAX; j++) {
                    const DmuxEs* x = &d->es[j];
                    if (!x->used) continue;
                    printf("[cellDmux] waiting for room for ES 0x%02X/0x%02X's AU: ES 0x%02X/0x%02X has %u AUs queued, "
                           "%u not released, ring 0x%X-0x%X wr 0x%X rd 0x%X, %d ready; %u found, %u taken, %u released, "
                           "last PES PTS %llu; stream byte 0x%X of 0x%X\n", e->sid, e->psid,
                           x->sid, x->psid, x->qsize, x->qalloc, x->ringLo, x->ringHi, x->wr, x->rd, x->nready,
                           x->nFound, x->nGot, x->nReleased, (unsigned long long)x->lastPts, d->sPos, d->sSize);
                }
            }
            continue;
        }
        const u32 dea = d->ea, eea = e->ea, f = e->cbFunc, a = e->cbArg;
        const u64 ud = d->userData;
        pthread_mutex_unlock(&s_mx);
        es_cb(dea, eea, f, a, CELL_DMUX_ES_MSG_TYPE_AU_FOUND, ud);
        pthread_mutex_lock(&s_mx);
        /* An ES with room in pend may now complete more AUs. */
        if (e->used && !e->nready) es_parse_pending(e);
    }
}

static void* dmux_thread(void* arg)
{
    Dmux* d = (Dmux*)arg;
#ifdef __APPLE__
    pthread_setname_np("cellDmux PAMF");
#endif
    pthread_mutex_lock(&s_mx);
    while (!d->quit) {
        /* Flushes (only while stopped). */
        int did = 0;
        for (int j = 0; j < DMUX_ES_MAX; j++) {
            DmuxEs* e = &d->es[j];
            if (!e->used || !e->flush_req) continue;
            e->flush_req = 0;
            if (e->started && e->pend.n) {
                const size_t n = e->pend.n;
                if (au_complete(e, n)) {
                    while (e->used && e->nready && !d->quit) {
                        if (es_push_ready(e, d->userData, 1)) {
                            const u32 dea = d->ea, eea = e->ea, f = e->cbFunc, a = e->cbArg;
                            const u64 ud = d->userData;
                            pthread_mutex_unlock(&s_mx);
                            es_cb(dea, eea, f, a, CELL_DMUX_ES_MSG_TYPE_AU_FOUND, ud);
                            pthread_mutex_lock(&s_mx);
                        } else {
                            pthread_cond_wait(&s_cv, &s_mx);
                        }
                    }
                }
            }
            if (!e->used) continue;
            e->started = 0; e->pend.n = 0; e->scan = 0;
            const u32 dea = d->ea, eea = e->ea, f = e->cbFunc, a = e->cbArg;
            const u64 ud = d->userData;
            pthread_mutex_unlock(&s_mx);
            es_cb(dea, eea, f, a, CELL_DMUX_ES_MSG_TYPE_FLUSH_DONE, ud);
            pthread_mutex_lock(&s_mx);
            did = 1;
        }
        if (did) continue;
        if (!d->running) { pthread_cond_wait(&s_cv, &s_mx); continue; }

        if (d->reset_req || d->sPos >= d->sSize) {
            if (d->reset_req) {
                for (int j = 0; j < DMUX_ES_MAX; j++)
                    if (d->es[j].used) es_clear_parser(&d->es[j]);
                d->reset_req = 0;
            }
            d->running = 0;
            const u32 dea = d->ea, f = d->cbFunc, a = d->cbArg;
            const u64 ud = d->userData;
            pthread_mutex_unlock(&s_mx);
            dmux_cb(dea, f, a, CELL_DMUX_MSG_TYPE_DEMUX_DONE, ud);
            pthread_mutex_lock(&s_mx);
            d->done_count++;
            pthread_cond_broadcast(&s_cv);
            continue;
        }
        const u32 n = d->sSize - d->sPos < 0x800u ? d->sSize - d->sPos : 0x800u;
        const u8* p = vm_ptr8(d->sAddr + d->sPos);
        d->sPos += n;
        if (dmux_pack(d, p, n)) {
            const u32 dea = d->ea, f = d->cbFunc, a = d->cbArg;
            const u64 ud = d->userData;
            pthread_mutex_unlock(&s_mx);
            dmux_cb(dea, f, a, CELL_DMUX_MSG_TYPE_PROG_END_CODE, ud);
            pthread_mutex_lock(&s_mx);
        }
        dmux_drain_ready(d);
    }
    pthread_mutex_unlock(&s_mx);
    return NULL;
}

/* ---------------------------------------------------------------------------
 * Attribute and open calls (argument checks as libdmux makes them)
 * -----------------------------------------------------------------------*/
static s32 query_attr_common(u32 demuxerAttr)
{
    if (!dmux_core_enabled()) {
        printf("[cellDmux] QueryAttr: no PAMF demuxer core -> FATAL (PS3_DMUX_PAMF=1 enables it)\n");
        return (s32)CELL_DMUX_ERROR_FATAL;
    }
    vm_write32(demuxerAttr + 0, dmux_attr_mem_size());
    vm_write32(demuxerAttr + 4, 0x260000u);   /* demuxerVerUpper */
    vm_write32(demuxerAttr + 8, 0x280000u);   /* demuxerVerLower: the PAMF core's version */
    printf("[cellDmux] QueryAttr: memSize 0x%X\n", dmux_attr_mem_size());
    return CELL_OK;
}

s32 cellDmuxQueryAttr(u32 demuxerType, u32 demuxerAttr)
{
    if (!demuxerType || !demuxerAttr || vm_read32(demuxerType) != DMUX_STREAM_TYPE_PAMF)
        return (s32)CELL_DMUX_ERROR_ARG;
    return query_attr_common(demuxerAttr);
}

s32 cellDmuxQueryAttr2(u32 demuxerType2, u32 demuxerAttr)
{
    if (!demuxerType2 || !demuxerAttr || vm_read32(demuxerType2) != DMUX_STREAM_TYPE_PAMF)
        return (s32)CELL_DMUX_ERROR_ARG;
    return query_attr_common(demuxerAttr);
}

static s32 dmux_open(u32 mem, u32 memSize, u32 demuxerCb, u32 demuxerHandle, const char* who)
{
    if (!dmux_core_enabled()) {
        printf("[cellDmux] %s: no PAMF demuxer core -> FATAL (PS3_DMUX_PAMF=1 enables it)\n", who);
        return (s32)CELL_DMUX_ERROR_FATAL;
    }
    const u32 h = align_up(mem, 0x10u);
    if (memSize < (h - mem) + 0x100u)
        return (s32)CELL_DMUX_ERROR_ARG;
    pthread_mutex_lock(&s_mx);
    Dmux* d = NULL;
    for (int i = 0; i < DMUX_MAX && !d; i++)
        if (!s_dmux[i].used && !s_dmux[i].th_started) d = &s_dmux[i];
    if (!d) { pthread_mutex_unlock(&s_mx); return (s32)CELL_DMUX_ERROR_FATAL; }
    for (int j = 0; j < DMUX_ES_MAX; j++) free(d->es[j].pend.p);
    memset(d, 0, sizeof(*d));
    d->used = 1;
    d->ea = h;
    d->cbFunc = vm_read32(demuxerCb);
    d->cbArg = vm_read32(demuxerCb + 4);
    for (u32 o = 0; o < 0x100u; o += 4) vm_write32(h + o, 0);
    vm_write32(h, h);                                  /* _this, as libdmux keeps it */
    if (pthread_create(&d->th, NULL, dmux_thread, d) != 0) {
        d->used = 0;
        pthread_mutex_unlock(&s_mx);
        return (s32)CELL_DMUX_ERROR_FATAL;
    }
    d->th_started = 1;
    pthread_mutex_unlock(&s_mx);
    vm_write32(demuxerHandle, h);
    printf("[cellDmux] %s -> handle 0x%08X (callback 0x%08X)\n", who, h, d->cbFunc);
    return CELL_OK;
}

/* CellDmuxResource: memAddr 0, memSize 4, ppuThreadPriority 8,
 * ppuThreadStackSize 0xC, spuThreadPriority 0x10, numOfSpus 0x14. */
s32 cellDmuxOpen(u32 demuxerType, u32 demuxerResource, u32 demuxerCb, u32 demuxerHandle)
{
    if (!demuxerType || vm_read32(demuxerType) != DMUX_STREAM_TYPE_PAMF ||
        !demuxerResource || !vm_read32(demuxerResource) ||
        vm_read32(demuxerResource + 4) == 0xFFFFFFFFu ||
        vm_read32(demuxerResource + 0xC) == 0xFFFFFFFFu ||
        !demuxerCb || !vm_read32(demuxerCb) || !demuxerHandle)
        return (s32)CELL_DMUX_ERROR_ARG;
    return dmux_open(vm_read32(demuxerResource), vm_read32(demuxerResource + 4),
                     demuxerCb, demuxerHandle, "Open");
}

/* CellDmuxResourceEx: memAddr 0, memSize 4, ppuThreadPriority 8,
 * ppuThreadStackSize 0xC, spurs 0x10, priority (u64, packed) 0x14,
 * maxContention 0x1C. */
s32 cellDmuxOpenEx(u32 demuxerType, u32 demuxerResourceEx, u32 demuxerCb, u32 demuxerHandle)
{
    if (!demuxerType || vm_read32(demuxerType) != DMUX_STREAM_TYPE_PAMF ||
        !demuxerResourceEx || !vm_read32(demuxerResourceEx) ||
        vm_read32(demuxerResourceEx + 4) == 0xFFFFFFFFu ||
        vm_read32(demuxerResourceEx + 0xC) == 0xFFFFFFFFu ||
        !vm_read32(demuxerResourceEx + 0x10) ||
        ((((u64)vm_read32(demuxerResourceEx + 0x14) << 32) | vm_read32(demuxerResourceEx + 0x18))
            & 0xF0F0F0F0F0F0F0F0ull) != 0 ||
        vm_read32(demuxerResourceEx + 0x1C) == 0 ||
        !demuxerCb || !demuxerHandle)
        return (s32)CELL_DMUX_ERROR_ARG;
    return dmux_open(vm_read32(demuxerResourceEx), vm_read32(demuxerResourceEx + 4),
                     demuxerCb, demuxerHandle, "OpenEx");
}

/* CellDmuxResource2: isResourceEx (b8) at 0, then at 4 either a
 * CellDmuxResource or a CellDmuxResourceEx (as above). */
s32 cellDmuxOpen2(u32 demuxerType2, u32 demuxerResource2, u32 demuxerCb, u32 demuxerHandle)
{
    if (!demuxerType2 || vm_read32(demuxerType2) != DMUX_STREAM_TYPE_PAMF ||
        !demuxerResource2 || !demuxerCb || !vm_read32(demuxerCb) || !demuxerHandle)
        return (s32)CELL_DMUX_ERROR_ARG;
    const u32 r = demuxerResource2 + 4;
    if (!vm_read32(r) || vm_read32(r + 4) == 0xFFFFFFFFu || vm_read32(r + 0xC) == 0xFFFFFFFFu)
        return (s32)CELL_DMUX_ERROR_ARG;
    if (vm_read8(demuxerResource2) &&
        (!vm_read32(r + 0x10) || vm_read32(r + 0x1C) == 0 ||
         ((((u64)vm_read32(r + 0x14) << 32) | vm_read32(r + 0x18)) & 0xF0F0F0F0F0F0F0F0ull) != 0))
        return (s32)CELL_DMUX_ERROR_ARG;
    return dmux_open(vm_read32(r), vm_read32(r + 4), demuxerCb, demuxerHandle, "Open2");
}

s32 cellDmuxClose(u32 demuxerHandle)
{
    pthread_mutex_lock(&s_mx);
    Dmux* d = dmux_of(demuxerHandle);
    if (!d) { pthread_mutex_unlock(&s_mx); return (s32)CELL_DMUX_ERROR_ARG; }
    d->quit = 1;
    pthread_cond_broadcast(&s_cv);
    pthread_mutex_unlock(&s_mx);
    pthread_join(d->th, NULL);
    pthread_mutex_lock(&s_mx);
    for (int j = 0; j < DMUX_ES_MAX; j++) {
        es_clear_parser(&d->es[j]);
        free(d->es[j].pend.p);
        d->es[j].pend.p = NULL; d->es[j].pend.cap = 0;
        d->es[j].used = 0;
    }
    d->used = 0;
    d->th_started = 0;
    pthread_mutex_unlock(&s_mx);
    printf("[cellDmux] Close(0x%08X)\n", demuxerHandle);
    return CELL_OK;
}

/* ---------------------------------------------------------------------------
 * Data feeding
 * -----------------------------------------------------------------------*/
s32 cellDmuxSetStream(u32 demuxerHandle, u32 streamAddress, u32 streamSize,
                      u32 discontinuity, u64 userData)
{
    if (!streamSize || streamSize == 0xFFFFFFFFu) return (s32)CELL_DMUX_ERROR_ARG;
    pthread_mutex_lock(&s_mx);
    Dmux* d = dmux_of(demuxerHandle);
    if (!d) { pthread_mutex_unlock(&s_mx); return (s32)CELL_DMUX_ERROR_ARG; }
    if (d->running) { pthread_mutex_unlock(&s_mx); return (s32)CELL_DMUX_ERROR_BUSY; }
    if (discontinuity & 0xFFu)
        for (int j = 0; j < DMUX_ES_MAX; j++)
            if (d->es[j].used) { d->es[j].pend.n = 0; d->es[j].started = 0; d->es[j].scan = 0; }
    /* PS3_DMUX_DUMP=<file>: append every stream buffer to a file, to study a
     * title's stream offline (dev only; a movie's bytes must never be kept). */
    { static const char* dump = (const char*)1;
      if (dump == (const char*)1) dump = getenv("PS3_DMUX_DUMP");
      if (dump && *dump) { FILE* f = fopen(dump, "ab");
          if (f) { fwrite(vm_ptr8(streamAddress), 1, streamSize, f); fclose(f); } } }
    d->sAddr = streamAddress;
    d->sSize = streamSize;
    d->sPos = 0;
    d->userData = userData;
    d->running = 1;
    { static unsigned n = 0;
      if (n++ < 4) printf("[cellDmux] SetStream(0x%08X, addr 0x%08X, 0x%X bytes, discontinuity %u)\n",
                          demuxerHandle, streamAddress, streamSize, discontinuity & 0xFFu); }
    pthread_cond_broadcast(&s_cv);
    pthread_mutex_unlock(&s_mx);
    return CELL_OK;
}

s32 cellDmuxResetStream(u32 demuxerHandle)
{
    pthread_mutex_lock(&s_mx);
    Dmux* d = dmux_of(demuxerHandle);
    if (!d) { pthread_mutex_unlock(&s_mx); return (s32)CELL_DMUX_ERROR_ARG; }
    if (!d->running) { pthread_mutex_unlock(&s_mx); return (s32)CELL_DMUX_ERROR_SEQ; }
    d->reset_req = 1;
    pthread_cond_broadcast(&s_cv);
    pthread_mutex_unlock(&s_mx);
    return CELL_OK;
}

s32 cellDmuxResetStreamAndWaitDone(u32 demuxerHandle)
{
    pthread_mutex_lock(&s_mx);
    Dmux* d = dmux_of(demuxerHandle);
    if (!d) { pthread_mutex_unlock(&s_mx); return (s32)CELL_DMUX_ERROR_ARG; }
    if (d->running) {
        /* Wait until the DEMUX_DONE has been delivered (patch 0073): running
         * drops before the callback, and other broadcasts woke this early. */
        const u32 done0 = d->done_count;
        d->reset_req = 1;
        pthread_cond_broadcast(&s_cv);
        while (d->used && d->done_count == done0 && !d->quit) pthread_cond_wait(&s_cv, &s_mx);
    }
    pthread_mutex_unlock(&s_mx);
    return CELL_OK;
}

/* ---------------------------------------------------------------------------
 * ES management
 * -----------------------------------------------------------------------*/
static s32 query_es(u32 esFilterId, u32 esSpecificInfo, u32* size, int* kind)
{
    const u32 major = vm_read32(esFilterId), minor = vm_read32(esFilterId + 4);
    const u32 avc = vm_read32(esFilterId + 8);
    *kind = es_kind(major, minor, avc);
    *size = dmux_es_mem_size(*kind, esSpecificInfo);
    if (*kind == ES_INVALID) return (s32)CELL_DMUX_ERROR_ARG;
    if (!*size) {
        printf("[cellDmux] ES 0x%02X/0x%02X: this core does not split that stream type -> FATAL\n", major, minor);
        return (s32)CELL_DMUX_ERROR_FATAL;
    }
    return CELL_OK;
}

s32 cellDmuxQueryEsAttr(u32 demuxerType, u32 esFilterId, u32 esSpecificInfo, u32 esAttr)
{
    if (!demuxerType || vm_read32(demuxerType) != DMUX_STREAM_TYPE_PAMF || !esFilterId || !esAttr)
        return (s32)CELL_DMUX_ERROR_ARG;
    u32 size; int kind;
    s32 rc = query_es(esFilterId, esSpecificInfo, &size, &kind);
    if (rc != CELL_OK) return rc;
    vm_write32(esAttr, size);
    return CELL_OK;
}

s32 cellDmuxQueryEsAttr2(u32 demuxerType2, u32 esFilterId, u32 esSpecificInfo, u32 esAttr)
{
    return cellDmuxQueryEsAttr(demuxerType2, esFilterId, esSpecificInfo, esAttr);
}

s32 cellDmuxEnableEs(u32 demuxerHandle, u32 esFilterId, u32 esResourceInfo,
                     u32 esCb, u32 esSpecificInfo, u32 esHandle)
{
    if (!esFilterId || !esResourceInfo || !vm_read32(esResourceInfo) ||
        vm_read32(esResourceInfo + 4) == 0xFFFFFFFFu ||
        !esCb || !vm_read32(esCb) || !esHandle)
        return (s32)CELL_DMUX_ERROR_ARG;
    u32 need; int kind;
    s32 rc = query_es(esFilterId, esSpecificInfo, &need, &kind);
    if (rc != CELL_OK) return rc;
    const u32 mem = vm_read32(esResourceInfo), memSize = vm_read32(esResourceInfo + 4);
    if (memSize < need) return (s32)CELL_DMUX_ERROR_ARG;
    pthread_mutex_lock(&s_mx);
    Dmux* d = dmux_of(demuxerHandle);
    if (!d) { pthread_mutex_unlock(&s_mx); return (s32)CELL_DMUX_ERROR_ARG; }
    const u32 sid = vm_read32(esFilterId), psid = vm_read32(esFilterId + 4);
    if (es_find(d, sid, psid)) { pthread_mutex_unlock(&s_mx); return (s32)CELL_DMUX_ERROR_ARG; }
    DmuxEs* e = NULL;
    for (int j = 0; j < DMUX_ES_MAX && !e; j++)
        if (!d->es[j].used) e = &d->es[j];
    if (!e) { pthread_mutex_unlock(&s_mx); return (s32)CELL_DMUX_ERROR_ARG; }
    Buf keep = e->pend;
    memset(e, 0, sizeof(*e));
    e->pend.p = keep.p; e->pend.cap = keep.cap;
    e->used = 1;
    e->d = d;
    e->ea = align_up(mem, 0x10u);
    e->sid = sid; e->psid = psid; e->kind = kind;
    e->cbFunc = vm_read32(esCb);
    e->cbArg = vm_read32(esCb + 4);
    e->slotsEa = e->ea + DMUX_ES_HDR;
    e->ringLo = align_up(e->slotsEa + DMUX_AUQ * DMUX_SLOT, 0x80u);
    e->ringHi = (mem + memSize) & ~0xFu;
    e->pts = e->dts = TS_NONE;
    es_clear_queue(e);
    for (u32 o = 0; o < DMUX_ES_HDR; o += 4) vm_write32(e->ea + o, 0);
    vm_write32(e->ea + 0x14, e->ea);                   /* _this */
    vm_write32(e->ea + 0x20, d->ea);                   /* dmux_handle */
    for (u32 i = 0; i < DMUX_AUQ; i++)                 /* each AU info's specific info */
        for (u32 o = 0; o < DMUX_SLOT; o += 4) vm_write32(e->slotsEa + i * DMUX_SLOT + o, 0);
    pthread_mutex_unlock(&s_mx);
    vm_write32(esHandle, e->ea);
    printf("[cellDmux] EnableEs(0x%02X/0x%02X%s) -> 0x%08X, AU memory 0x%X bytes\n",
           sid, psid, kind == ES_AVC ? " AVC" : kind == ES_ATRACX ? " ATRAC3plus" : "",
           e->ea, e->ringHi - e->ringLo);
    return CELL_OK;
}

s32 cellDmuxDisableEs(u32 esHandle)
{
    pthread_mutex_lock(&s_mx);
    DmuxEs* e = es_of(esHandle);
    if (!e) { pthread_mutex_unlock(&s_mx); return (s32)CELL_DMUX_ERROR_ARG; }
    es_clear_parser(e);
    e->used = 0;
    pthread_cond_broadcast(&s_cv);
    pthread_mutex_unlock(&s_mx);
    return CELL_OK;
}

s32 cellDmuxResetEs(u32 esHandle)
{
    pthread_mutex_lock(&s_mx);
    DmuxEs* e = es_of(esHandle);
    if (!e) { pthread_mutex_unlock(&s_mx); return (s32)CELL_DMUX_ERROR_ARG; }
    if (e->d->running) { pthread_mutex_unlock(&s_mx); return (s32)CELL_DMUX_ERROR_SEQ; }
    es_clear_parser(e);
    es_clear_queue(e);
    pthread_cond_broadcast(&s_cv);
    pthread_mutex_unlock(&s_mx);
    return CELL_OK;
}

/* ---------------------------------------------------------------------------
 * AU retrieval
 * -----------------------------------------------------------------------*/
static s32 pop_au(u32 esHandle, u32 auInfo, u32 auSpecificInfo, int peek)
{
    pthread_mutex_lock(&s_mx);
    DmuxEs* e = es_of(esHandle);
    if (!e) { pthread_mutex_unlock(&s_mx); return (s32)CELL_DMUX_ERROR_ARG; }
    if (!e->qsize) { pthread_mutex_unlock(&s_mx); return (s32)CELL_DMUX_ERROR_EMPTY; }
    const u32 slot = e->slotsEa + e->qfront * DMUX_SLOT;
    if (auInfo) vm_write32(auInfo, slot);
    if (auSpecificInfo) vm_write32(auSpecificInfo, slot + DMUX_SPEC_OFF);
    if (!peek) {
        e->qfront = (e->qfront + 1u) % DMUX_AUQ;
        e->qsize--;
        e->nGot++;
    }
    pthread_mutex_unlock(&s_mx);
    return CELL_OK;
}

s32 cellDmuxGetAu(u32 esHandle, u32 auInfo, u32 auSpecificInfo)    { return pop_au(esHandle, auInfo, auSpecificInfo, 0); }
s32 cellDmuxPeekAu(u32 esHandle, u32 auInfo, u32 auSpecificInfo)   { return pop_au(esHandle, auInfo, auSpecificInfo, 1); }
s32 cellDmuxGetAuEx(u32 esHandle, u32 auInfoEx, u32 auSpecificInfo)  { return pop_au(esHandle, auInfoEx, auSpecificInfo, 0); }
s32 cellDmuxPeekAuEx(u32 esHandle, u32 auInfoEx, u32 auSpecificInfo) { return pop_au(esHandle, auInfoEx, auSpecificInfo, 1); }

s32 cellDmuxReleaseAu(u32 esHandle)
{
    pthread_mutex_lock(&s_mx);
    DmuxEs* e = es_of(esHandle);
    if (!e) { pthread_mutex_unlock(&s_mx); return (s32)CELL_DMUX_ERROR_ARG; }
    if (!e->qalloc) { pthread_mutex_unlock(&s_mx); return (s32)CELL_DMUX_ERROR_SEQ; }
    e->qrel = (e->qrel + 1u) % DMUX_AUQ;
    e->qalloc--;
    e->nReleased++;
    if (e->qalloc < e->qsize) {                        /* released before it was taken */
        e->qfront = (e->qfront + 1u) % DMUX_AUQ;
        e->qsize--;
    }
    if (e->qalloc) e->rd = e->rec[e->qrel].addr;
    else e->wr = e->rd = e->ringLo;
    pthread_cond_broadcast(&s_cv);
    pthread_mutex_unlock(&s_mx);
    return CELL_OK;
}

s32 cellDmuxFlushEs(u32 esHandle)
{
    pthread_mutex_lock(&s_mx);
    DmuxEs* e = es_of(esHandle);
    if (!e) { pthread_mutex_unlock(&s_mx); return (s32)CELL_DMUX_ERROR_ARG; }
    if (e->d->running) { pthread_mutex_unlock(&s_mx); return (s32)CELL_DMUX_ERROR_SEQ; }
    e->flush_req = 1;
    pthread_cond_broadcast(&s_cv);
    pthread_mutex_unlock(&s_mx);
    return CELL_OK;
}
