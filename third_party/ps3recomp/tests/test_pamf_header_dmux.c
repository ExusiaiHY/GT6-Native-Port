/* cellPamf's header-only calls and cellDmux's attribute/open calls, through the
 * real libs/codec/cellPamf.c and cellDmux.c. Run by tools/test_pamf_header_dmux.py.
 *  - GetStreamOffsetAndSize / GetHeaderSize(2) / Verify read the PAMF file's
 *    real layout: sizes in 2048-byte units at 0x08 and 0x0C, the SDK's codes.
 *  - QueryAttr / OpenEx check their arguments (ARG), then answer FATAL (no
 *    demuxer core) and write nothing, unless PS3_DMUX_PAMF=1.
 *  - With PS3_DMUX_PAMF=1 (patch 0072): the PAMF demuxer core splits a
 *    synthetic program stream into AVC and ATRAC3plus AUs, with the PES time
 *    stamps, the random access point, the queue's back-pressure and a flush.
 *  - The reader's EP calls and stream selection on the real layout (0072). */
#include "../libs/codec/cellPamf.h"
#include "../libs/codec/cellDmux.h"
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <stdlib.h>
#include <pthread.h>
#include <unistd.h>
#include "../libs/codec/cellAdec.h"
#include "../libs/codec/cellVdec.h"
#include "ps3emu/guest_call.h"

uint8_t* vm_base;
static uint32_t tr32(uint32_t ea);

/* Guest callbacks: the demuxer's (OPD 0xDD00) and each ES's (0xEE00, 0xEE10)
 * are recorded in order. */
#define CB_DMUX 0xDD00u
#define CB_ES_V 0xEE00u
#define CB_ES_A 0xEE10u
static pthread_mutex_t ev_mx = PTHREAD_MUTEX_INITIALIZER;
static pthread_t ev_main;
static volatile int ev_adec_on_caller, ev_adec_other, ev_vdec_picout, ev_vdec_on_caller;
static volatile int ev_done, ev_progend, ev_au_v, ev_au_a, ev_flush_v;
static void test_caller(uint32_t opd, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3,
                        uint64_t a4, uint64_t a5, uint64_t a6, uint64_t a7)
{
    (void)a3; (void)a4; (void)a5; (void)a6; (void)a7; (void)a0;
    pthread_mutex_lock(&ev_mx);
    if (opd == 0xBB00u) {                       /* the vdec's callback (0072) */
        if (a1 == 1u /* PICOUT */) ev_vdec_picout++;
        if (pthread_equal(pthread_self(), ev_main)) ev_vdec_on_caller++;
    } else if (opd == 0xAA00u) {                       /* the adec's callback (0072) */
        if (pthread_equal(pthread_self(), ev_main)) ev_adec_on_caller++; else ev_adec_other++;
    } else if (opd == CB_DMUX) {
        const uint32_t t = tr32((uint32_t)a1);
        if (t == CELL_DMUX_MSG_TYPE_DEMUX_DONE) ev_done++;
        if (t == CELL_DMUX_MSG_TYPE_PROG_END_CODE) ev_progend++;
    } else {
        const uint32_t t = tr32((uint32_t)a2);
        if (opd == CB_ES_V && t == CELL_DMUX_ES_MSG_TYPE_AU_FOUND) ev_au_v++;
        if (opd == CB_ES_V && t == CELL_DMUX_ES_MSG_TYPE_FLUSH_DONE) ev_flush_v++;
        if (opd == CB_ES_A && t == CELL_DMUX_ES_MSG_TYPE_AU_FOUND) ev_au_a++;
    }
    pthread_mutex_unlock(&ev_mx);
}
ps3_guest_caller_fn g_ps3_guest_caller = test_caller;

static int wait_for(volatile int* v, int n)
{
    for (int i = 0; i < 400 && *v < n; i++) usleep(5000);
    return *v >= n;
}
uint32_t ppu_vm_size;
int g_resv_store_active;
uint32_t g_ww_lo, g_ww_hi;
uint32_t ppu_hle_inject_base = 0xC00000;   /* cellAdec scratch, inside the test memory */
_Thread_local void* g_active_ctx;   /* cellAdec.c reads the guest lr through it */

static int fails;
#define CHECK(c, ...) do { const int ok_ = (c); printf(ok_ ? "[PASS] " : "[FAIL] "); printf(__VA_ARGS__); \
                           printf("\n"); if (!ok_) fails++; } while (0)

static void be32w(uint32_t ea, uint32_t v) { uint8_t* p = vm_base + ea; p[0] = v >> 24; p[1] = v >> 16; p[2] = v >> 8; p[3] = v; }
static uint32_t tr32(uint32_t ea) { const uint8_t* p = vm_base + ea; return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
static uint64_t be64r(uint32_t ea) { uint64_t v = 0; for (int i = 0; i < 8; i++) v = v << 8 | vm_base[ea + i]; return v; }

#define HDR 0x10000u
#define OUT 0x20000u

static void make_header(void)
{
    memset(vm_base + HDR, 0, 0x1800);
    memcpy(vm_base + HDR, "PAMF0041", 8);
    be32w(HDR + 8, 3);            /* header: 3 x 2048 = 0x1800 */
    be32w(HDR + 12, 261476);      /* data: 261476 x 2048 */
    be32w(HDR + 0x50, 0x200);     /* sequence info: 0x200 bytes after its size word */
}

static void reader_ep_tests(void);
static void vdec_tests(void);

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    ev_main = pthread_self();
    vm_base = (uint8_t*)mmap(NULL, 0x1000000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    const char* core_env = getenv("PS3_DMUX_PAMF");
    const int core = core_env && *core_env == '1';
    if (core) { int demux_core_tests(void); return demux_core_tests(); }
    const uint64_t file = 0x1800ull + 261476ull * 0x800;
    make_header();

    memset(vm_base + OUT, 0xAA, 32);
    CHECK(cellPamfGetStreamOffsetAndSize(HDR, file, OUT, OUT + 8) == CELL_OK, "offset and size: OK");
    CHECK(be64r(OUT) == 0x1800 && be64r(OUT + 8) == 261476ull * 0x800, "offset 0x1800, size data_size x 2048");
    CHECK(cellPamfGetStreamOffsetAndSize(HDR, 0, OUT, 0) == CELL_OK, "file size 0 skips the size check");
    CHECK((uint32_t)cellPamfGetStreamOffsetAndSize(HDR, file + 0x800, OUT, OUT + 8) == CELL_PAMF_ERROR_INVALID_PAMF,
          "a file size that is not header + data: INVALID_PAMF");

    memset(vm_base + OUT, 0xAA, 16);
    CHECK(cellPamfGetHeaderSize2(HDR, file, 0, OUT) == CELL_OK && be64r(OUT) == 0x1800, "header size 2: 0x1800");
    CHECK(cellPamfGetHeaderSize2(HDR, file, CELL_PAMF_ATTRIBUTE_MINIMUM_HEADER, OUT) == CELL_OK && be64r(OUT) == 0x254,
          "minimum header: up to the end of the sequence info (0x50 + 4 + 0x200)");
    CHECK(cellPamfGetHeaderSize(HDR, file, OUT) == CELL_OK && be64r(OUT) == 0x1800, "header size: 0x1800");

    CHECK(cellPamfVerify(HDR, file) == CELL_OK, "verify: a well-formed header is OK");
    be32w(HDR + 0x10, 0x100);
    CHECK((uint32_t)cellPamfVerify(HDR, file) == CELL_PAMF_ERROR_INVALID_PAMF, "verify: marks offset without a size is INVALID_PAMF");
    be32w(HDR + 0x14, 0x10);
    CHECK((uint32_t)cellPamfVerify(HDR, file) == CELL_PAMF_ERROR_INVALID_PAMF, "verify: marks and no unknown block after them is INVALID_PAMF");
    be32w(HDR + 0x18, 0x100); be32w(HDR + 0x1C, 0x10);
    CHECK((uint32_t)cellPamfVerify(HDR, file) == CELL_PAMF_ERROR_INVALID_PAMF, "verify: an unknown block inside the marks is INVALID_PAMF");
    be32w(HDR + 0x18, 0x110);
    CHECK(cellPamfVerify(HDR, file) == CELL_OK, "verify: an unknown block right after the marks is OK");
    be32w(HDR + 0x10, 0); be32w(HDR + 0x14, 0); be32w(HDR + 0x18, 0); be32w(HDR + 0x1C, 0);
    be32w(HDR + 0x50, 0x2000);
    CHECK((uint32_t)cellPamfVerify(HDR, file) == CELL_PAMF_ERROR_INVALID_PAMF, "verify: sequence info past the header is INVALID_PAMF");
    be32w(HDR + 0x50, 0x200);

    memcpy(vm_base + HDR + 4, "0042", 4);
    CHECK((uint32_t)cellPamfVerify(HDR, file) == CELL_PAMF_ERROR_UNSUPPORTED_VERSION, "version 0042: UNSUPPORTED_VERSION");
    memcpy(vm_base + HDR + 4, "0040", 4);
    CHECK(cellPamfVerify(HDR, file) == CELL_OK, "version 0040 is accepted");
    memcpy(vm_base + HDR, "PSMF", 4);
    CHECK((uint32_t)cellPamfGetHeaderSize2(HDR, file, 0, OUT) == CELL_PAMF_ERROR_UNKNOWN_TYPE, "another magic: UNKNOWN_TYPE");
    make_header();
    be32w(HDR + 8, 0);
    CHECK((uint32_t)cellPamfGetHeaderSize2(HDR, 0, 0, OUT) == CELL_PAMF_ERROR_INVALID_PAMF, "header size 0: INVALID_PAMF");

    /* cellDmux: type {streamType 1 = CELL_DMUX_STREAM_TYPE_PAMF}, a filled CellDmuxResourceEx, a callback block, a handle slot. */
    const uint32_t type = 0x30000, res = 0x30100, cb = 0x30200, handle = 0x30300, attr = 0x30400;
    memset(vm_base + 0x30000, 0, 0x1000);
    be32w(type, 1);
    be32w(res + 0, 0x40000); be32w(res + 4, 0x10000); be32w(res + 8, 1000); be32w(res + 0xC, 0x4000);
    be32w(res + 0x10, 0x50000); be32w(res + 0x14, 0x01010101); be32w(res + 0x18, 0x01010101); be32w(res + 0x1C, 1);
    be32w(handle, 0xAAAAAAAA); memset(vm_base + attr, 0xAA, 12);

    CHECK((uint32_t)cellDmuxQueryAttr(type, attr) == CELL_DMUX_ERROR_FATAL, "QueryAttr: FATAL (no demuxer core)");
    CHECK(vm_base[attr] == 0xAA && vm_base[attr + 11] == 0xAA, "QueryAttr writes no attribute");
    CHECK((uint32_t)cellDmuxQueryAttr(0, attr) == CELL_DMUX_ERROR_ARG, "QueryAttr with no type: ARG");
    be32w(type, 0);
    CHECK((uint32_t)cellDmuxQueryAttr(type, attr) == CELL_DMUX_ERROR_ARG, "QueryAttr for stream type 0 (UNDEF): ARG");
    be32w(type, 2);
    CHECK((uint32_t)cellDmuxOpenEx(type, res, cb, handle) == CELL_DMUX_ERROR_ARG, "OpenEx for another stream type: ARG");
    be32w(type, 1);

    CHECK((uint32_t)cellDmuxOpenEx(type, res, cb, handle) == CELL_DMUX_ERROR_FATAL, "OpenEx: FATAL (no demuxer core)");
    CHECK(vm_base[handle] == 0xAA && vm_base[handle + 3] == 0xAA, "OpenEx writes no handle");
    CHECK((uint32_t)cellDmuxOpenEx(type, res, cb, 0) == CELL_DMUX_ERROR_ARG, "OpenEx with no handle slot: ARG");
    CHECK((uint32_t)cellDmuxOpenEx(type, res, 0, handle) == CELL_DMUX_ERROR_ARG, "OpenEx with no callback: ARG");
    be32w(res + 0x1C, 0);
    CHECK((uint32_t)cellDmuxOpenEx(type, res, cb, handle) == CELL_DMUX_ERROR_ARG, "OpenEx with maxContention 0: ARG");
    be32w(res + 0x1C, 1); be32w(res + 0x14, 0x10000000);
    CHECK((uint32_t)cellDmuxOpenEx(type, res, cb, handle) == CELL_DMUX_ERROR_ARG, "OpenEx with a priority byte of 0x10: ARG");
    be32w(res + 0x14, 0); be32w(res + 0x10, 0);
    CHECK((uint32_t)cellDmuxOpenEx(type, res, cb, handle) == CELL_DMUX_ERROR_ARG, "OpenEx with no SPURS: ARG");

    {   /* Open2 (review M-6): CellDmuxResource2 = isResourceEx, then the resource at +4. */
        const uint32_t r2 = 0x30500;
        be32w(res + 0x10, 0x50000); be32w(res + 0x14, 0x01010101);
        be32w(cb, 0x60000);
        vm_base[r2] = 0; memcpy(vm_base + r2 + 4, vm_base + res, 0x10);
        CHECK((uint32_t)cellDmuxOpen2(type, r2, cb, handle) == CELL_DMUX_ERROR_FATAL, "Open2 with a plain resource: FATAL (no demuxer core)");
        be32w(cb, 0);
        CHECK((uint32_t)cellDmuxOpen2(type, r2, cb, handle) == CELL_DMUX_ERROR_ARG, "Open2 with no callback function: ARG");
        be32w(cb, 0x60000);
        be32w(r2 + 4, 0);
        CHECK((uint32_t)cellDmuxOpen2(type, r2, cb, handle) == CELL_DMUX_ERROR_ARG, "Open2 with no memory: ARG");
        be32w(r2 + 4, 0x40000); be32w(r2 + 4 + 0xC, 0xFFFFFFFFu);
        CHECK((uint32_t)cellDmuxOpen2(type, r2, cb, handle) == CELL_DMUX_ERROR_ARG, "Open2 with stack size -1: ARG");
        vm_base[r2] = 1; memcpy(vm_base + r2 + 4, vm_base + res, 0x20);
        CHECK((uint32_t)cellDmuxOpen2(type, r2, cb, handle) == CELL_DMUX_ERROR_FATAL, "Open2 with a resourceEx: FATAL");
        be32w(r2 + 4 + 0x10, 0);
        CHECK((uint32_t)cellDmuxOpen2(type, r2, cb, handle) == CELL_DMUX_ERROR_ARG, "Open2 resourceEx with no SPURS: ARG");
        be32w(r2 + 4 + 0x10, 0x50000); be32w(r2 + 4 + 0x18, 0x00000020);
        CHECK((uint32_t)cellDmuxOpen2(type, r2, cb, handle) == CELL_DMUX_ERROR_ARG, "Open2 resourceEx with a priority byte of 0x20: ARG");
        CHECK(vm_base[handle] == 0xAA, "Open2 writes no handle");
    }

    {   /* Patch 0071: the reader counts the streams of the real stream table:
         * sequence info 0x50, grouping period 0x70, group 0x82 (count at 0x87),
         * 48-byte stream headers from 0x88 starting with the coding type. A
         * synthetic movie: one AVC and two ATRAC3plus streams, PTS 89310-24888030. */
        make_header();
        be32w(HDR + 0x58, 89310); be32w(HDR + 0x5E, 24888030); be32w(HDR + 0x62, 120000);
        vm_base[HDR + 0x6F] = 1;                 /* one grouping period */
        vm_base[HDR + 0x81] = 1;                 /* one group */
        vm_base[HDR + 0x87] = 3;                 /* three streams */
        vm_base[HDR + 0x88] = 0x1B; vm_base[HDR + 0x88 + 48] = 0xDC; vm_base[HDR + 0x88 + 96] = 0xDC;
        const uint32_t rd = 0x60000;
        CellPamfReader* r = (CellPamfReader*)(uintptr_t)rd;
        CHECK(cellPamfReaderInitialize(r, (void*)(uintptr_t)HDR, (u32)file, 0) == CELL_OK, "0071 reader: initialize");
        CHECK(cellPamfReaderGetNumberOfStreams(r) == 3, "0071 reader: three streams (was 0 on the invented layout)");
        CHECK(cellPamfReaderGetNumberOfSpecificStreams(r, CELL_PAMF_STREAM_TYPE_AVC) == 1, "0071 reader: one AVC stream");
        CHECK(cellPamfReaderGetNumberOfSpecificStreams(r, CELL_PAMF_STREAM_TYPE_ATRAC3PLUS) == 2, "0071 reader: two ATRAC3plus streams");
        CHECK(cellPamfReaderGetNumberOfSpecificStreams(r, 20) == 1 && cellPamfReaderGetNumberOfSpecificStreams(r, 21) == 2,
              "0071 reader: VIDEO counts the video streams, AUDIO the audio ones");
        CHECK(cellPamfReaderGetNumberOfSpecificStreams(r, CELL_PAMF_STREAM_TYPE_AC3) == 0, "0071 reader: no AC3 stream");
        memset(vm_base + OUT, 0xAA, 16);
        CHECK(cellPamfReaderGetPresentationStartTime(r, (u64*)(uintptr_t)OUT) == CELL_OK && be64r(OUT) == 89310,
              "0071 reader: start PTS from the sequence info");
        CHECK(cellPamfReaderGetPresentationEndTime(r, (u64*)(uintptr_t)OUT) == CELL_OK && be64r(OUT) == 24888030,
              "0071 reader: end PTS from the sequence info");
        CHECK(cellPamfReaderGetMuxRateBound(r) == 120000, "0071 reader: mux rate bound from the sequence info");
        CHECK(cellPamfReaderSetStreamWithIndex(r, 2) == CELL_OK && cellPamfReaderGetStreamIndex(r) == 2, "0071 reader: select stream 2");
        CHECK((uint32_t)cellPamfReaderSetStreamWithIndex(r, 3) != CELL_OK, "0071 reader: there is no stream 3");
        /* Stream headers: AVC on stream_id 0xE0, ATRAC3plus on private stream 1 sub-ids 0x00/0x01. */
        uint8_t* s0 = vm_base + HDR + 0x88;
        s0[4] = 0xE0; s0[16] = 0x64; s0[17] = 0x2A; s0[18] = 0xC7; s0[19] = 0x01; s0[25] = 0x78; s0[27] = 0x44;
        s0[34] = 0x00; s0[35] = 0x08;                 /* crop bottom 8 */
        s0[40] = 0xC0; s0[41] = 0x05;
        uint8_t* s1 = s0 + 48; s1[4] = 0xBD; s1[5] = 0x00; s1[18] = 2; s1[19] = 1;
        uint8_t* s2 = s0 + 96; s2[4] = 0xBD; s2[5] = 0x01; s2[18] = 6; s2[19] = 1;
        const uint32_t inf = 0x61000;
        memset(vm_base + inf, 0xAA, 0x40);
        CHECK(cellPamfReaderSetStreamWithIndex(r, 0) == CELL_OK && cellPamfReaderGetStreamInfo(r, (void*)(uintptr_t)inf, 0x20) == CELL_OK,
              "0071 reader: AVC stream info");
        CHECK(vm_base[inf] == 0x64 && vm_base[inf + 1] == 0x2A && vm_base[inf + 2] == 1 && vm_base[inf + 3] == 1 &&
              vm_base[inf + 4] == 6 && vm_base[inf + 5] == 1, "0071 reader: profile 100, level 4.2, frame-MBs-only, signal info, frame rate info 6, aspect 1");
        CHECK(vm_base[inf + 0x0A] == 0x07 && vm_base[inf + 0x0B] == 0x80 && vm_base[inf + 0x0C] == 0x04 && vm_base[inf + 0x0D] == 0x40,
              "0071 reader: 1920 x 1088 (big-endian halfwords)");
        CHECK(vm_base[inf + 0x15] == 8 && vm_base[inf + 0x1B] == 1 && vm_base[inf + 0x1C] == 1 && vm_base[inf + 0x1F] == 5,
              "0071 reader: crop bottom 8, CABAC, deblocking, max mean bitrate");
        CHECK(vm_base[inf + 0x20] == 0xAA, "0071 reader: nothing written past the 0x20-byte AVC info");
        CHECK((uint32_t)cellPamfReaderGetStreamInfo(r, (void*)(uintptr_t)inf, 0x1F) == CELL_PAMF_ERROR_INVALID_ARG, "0071 reader: AVC info too small: INVALID_ARG");
        const uint32_t tc = 0x62000, fid = 0x62100;
        memset(vm_base + tc, 0xAA, 2); memset(vm_base + fid, 0xAA, 16);
        CHECK(cellPamfReaderGetStreamTypeAndChannel(r, (u8*)(uintptr_t)tc, (u8*)(uintptr_t)(tc + 1)) == CELL_OK &&
              vm_base[tc] == CELL_PAMF_STREAM_TYPE_AVC && vm_base[tc + 1] == 0, "0071 reader: stream 0 is AVC channel 0");
        CHECK(cellPamfReaderGetEsFilterId(r, (void*)(uintptr_t)fid) == CELL_OK && vm_base[fid + 3] == 0xE0 && vm_base[fid + 7] == 0 &&
              vm_base[fid + 11] == 1 && vm_base[fid + 15] == 0, "0071 reader: AVC ES filter id {0xE0, 0, 1, 0}");
        memset(vm_base + inf, 0xAA, 0x40);
        CHECK(cellPamfReaderSetStreamWithIndex(r, 2) == CELL_OK && cellPamfReaderGetStreamInfo(r, (void*)(uintptr_t)inf, 8) == CELL_OK &&
              vm_base[inf + 3] == 1 && vm_base[inf] == 0 && vm_base[inf + 4] == 6, "0071 reader: ATRAC3plus info {frequency code 1, 6 channels}");
        CHECK(cellPamfReaderGetStreamTypeAndChannel(r, (u8*)(uintptr_t)tc, (u8*)(uintptr_t)(tc + 1)) == CELL_OK &&
              vm_base[tc] == CELL_PAMF_STREAM_TYPE_ATRAC3PLUS && vm_base[tc + 1] == 1, "0071 reader: stream 2 is ATRAC3plus channel 1");
        CHECK(cellPamfReaderGetEsFilterId(r, (void*)(uintptr_t)fid) == CELL_OK && vm_base[fid + 3] == 0xBD && vm_base[fid + 7] == 1 &&
              vm_base[fid + 11] == 0, "0071 reader: ATRAC3plus ES filter id {0xBD, 1, 0, 0}");
    }
    reader_ep_tests();
    vdec_tests();
    if (fails) { printf("%d check(s) failed\n", fails); return 1; }
    puts("test_pamf_header_dmux: OK");
    return 0;
}

/* Patch 0072: EPs, stream selection and the AVC size on the real layout. */
static void reader_ep_tests(void)
{
    make_header();
    vm_base[HDR + 0x87] = 3;
    uint8_t* s0 = vm_base + HDR + 0x88;
    s0[0] = 0x1B; s0[4] = 0xE0;
    s0[48] = 0xDC; s0[48 + 4] = 0xBD; s0[48 + 5] = 0x00;
    s0[96] = 0xDC; s0[96 + 4] = 0xBD; s0[96 + 5] = 0x01;
    s0[16 + 8] = 0x01; s0[16 + 9] = 0x2C;              /* 300 x 16 = 4800 wide (both bytes) */
    s0[16 + 10] = 0x00; s0[16 + 11] = 0x44;
    /* Stream 0's EP table at 0x400: three entries. */
    be32w(HDR + 0x88 + 8, 0x400); be32w(HDR + 0x88 + 12, 3);
    const uint32_t ept = HDR + 0x400;
    const uint32_t pts[3] = { 89310, 539310, 989310 };
    for (int i = 0; i < 3; i++) {
        uint8_t* e = vm_base + ept + i * 12;
        e[0] = (uint8_t)((i == 2 ? 1 : 0) << 6); e[1] = (uint8_t)(i + 1);   /* indexN-1, nThRef-1 */
        e[2] = 0; e[3] = 0;
        be32w(ept + i * 12 + 4, pts[i]);
        be32w(ept + i * 12 + 8, 100u * (uint32_t)i);
    }
    const uint32_t rd = 0x64000, it = 0x65000, ep = 0x65100, ts = 0x65200, inf = 0x65300, fid = 0x65400;
    CellPamfReader* r = (CellPamfReader*)(uintptr_t)rd;
    const uint64_t file = 0x1800ull + 261476ull * 0x800;
    CHECK(cellPamfReaderInitialize(r, (void*)(uintptr_t)HDR, (u32)file, 0) == CELL_OK, "0072 reader: initialize");
    CHECK(cellPamfReaderSetStreamWithIndex(r, 0) == CELL_OK && cellPamfReaderGetNumberOfEp(r) == 3,
          "0072 EPs: the AVC stream's header says 3 EPs (the count is the return value)");
    CHECK(cellPamfReaderGetStreamInfo(r, (void*)(uintptr_t)inf, 0x20) == CELL_OK &&
          vm_base[inf + 0x0A] == 0x12 && vm_base[inf + 0x0B] == 0xC0, "0072 AVC size from both bytes: 4800");
    be32w(ts, 0); be32w(ts + 4, 600000);
    CHECK(cellPamfReaderGetEpIteratorWithTimeStamp(r, (void*)(uintptr_t)ts, (void*)(uintptr_t)it) == CELL_OK &&
          vm_base[it] == 1 && tr32(it + 4) == 1 && tr32(it + 8) == 3 && tr32(it + 0xC) == ept + 12,
          "0072 EPs: time 600000 -> entry 1 (the last at or before it)");
    CHECK(cellPamfEpIteratorGetEp((void*)(uintptr_t)it, (void*)(uintptr_t)ep) == CELL_OK &&
          tr32(ep) == 1 && tr32(ep + 4) == 2 * 0x800 + 0x800 && tr32(ep + 0xC) == 539310 &&
          be64r(ep + 0x10) == 100ull * 0x800, "0072 EPs: entry 1 unpacked (indexN, nThRefPictureOffset, PTS, rpnOffset)");
    CHECK(cellPamfEpIteratorMove((void*)(uintptr_t)it, 5, (void*)(uintptr_t)ep) == 1 && tr32(it + 4) == 2 &&
          tr32(ep) == 2 && tr32(ep + 0xC) == 989310, "0072 EPs: moving 5 stops at the last entry (1 step)");
    CHECK(cellPamfEpIteratorMove((void*)(uintptr_t)it, -9, 0) == -2 && tr32(it + 4) == 0, "0072 EPs: moving back stops at entry 0");
    be32w(ts + 4, 10);
    CHECK(cellPamfReaderGetEpIteratorWithTimeStamp(r, (void*)(uintptr_t)ts, (void*)(uintptr_t)it) == CELL_OK && tr32(it + 4) == 0,
          "0072 EPs: a time before every EP -> entry 0");
    CHECK(cellPamfReaderGetEpIteratorWithIndex(r, 2, (void*)(uintptr_t)it) == CELL_OK && tr32(it + 0xC) == ept + 24,
          "0072 EPs: iterator at index 2");
    CHECK((uint32_t)cellPamfReaderGetEpIteratorWithIndex(r, 3, (void*)(uintptr_t)it) == CELL_PAMF_ERROR_INVALID_ARG, "0072 EPs: index 3: INVALID_ARG");
    CHECK(cellPamfReaderSetStreamWithTypeAndIndex(r, CELL_PAMF_STREAM_TYPE_ATRAC3PLUS, 1) == 2 && cellPamfReaderGetStreamIndex(r) == 2,
          "0072: the second ATRAC3plus stream is stream 2");
    CHECK(cellPamfReaderSetStreamWithTypeAndIndex(r, 21, 0) == 1, "0072: AUDIO index 0 is stream 1");
    CHECK((uint32_t)cellPamfReaderSetStreamWithTypeAndIndex(r, CELL_PAMF_STREAM_TYPE_AC3, 0) == CELL_PAMF_ERROR_STREAM_NOT_FOUND, "0072: no AC3 stream");
    CHECK(cellPamfReaderSetStreamWithTypeAndChannel(r, CELL_PAMF_STREAM_TYPE_ATRAC3PLUS, 1) == 2,
          "0072: ATRAC3plus channel 1 is stream 2 (the channel is not an index)");
    CHECK((uint32_t)cellPamfReaderSetStreamWithTypeAndChannel(r, CELL_PAMF_STREAM_TYPE_ATRAC3PLUS, 2) == CELL_PAMF_ERROR_STREAM_NOT_FOUND,
          "0072: no ATRAC3plus channel 2");
    CHECK(cellPamfReaderGetNumberOfEp(r) == 0, "0072 EPs: stream 2 has none");
    CHECK((uint32_t)cellPamfReaderGetEpIteratorWithTimeStamp(r, (void*)(uintptr_t)ts, (void*)(uintptr_t)it) == CELL_PAMF_ERROR_EP_NOT_FOUND,
          "0072 EPs: no EP: EP_NOT_FOUND");
    memset(vm_base + fid, 0xAA, 16);
    CHECK(cellPamfStreamTypeToEsFilterId(CELL_PAMF_STREAM_TYPE_ATRAC3PLUS, 1, (void*)(uintptr_t)fid) == CELL_OK &&
          tr32(fid) == 0xBD && tr32(fid + 4) == 1 && tr32(fid + 8) == 0, "0072: type-to-filter-id writes big-endian words");
    {   /* cellAdec handles are never 0; OpenEx exists (0072). */
        const uint32_t at = 0x66000, cb = 0x66100, h = 0x66200;
        be32w(at, 3); be32w(cb, 0xAA00); be32w(cb + 4, 0); be32w(h, 0);
        CHECK(cellAdecOpenEx((const CellAdecType*)(uintptr_t)at, (const void*)(uintptr_t)0x66300,
                             (const CellAdecCb*)(uintptr_t)cb, (CellAdecHandle*)(uintptr_t)h) == CELL_OK &&
              tr32(h) == 1, "0072 adec: OpenEx opens handle 1, not 0");
        {   /* Three AUs in a row: three outputs, taken in order (a single slot kept only the last). */
            const uint32_t hh = tr32(h), au = 0x66400, pi = 0x66500;
            for (int k = 0; k < 3; k++) { be32w(au + k * 0x20, 0x70000 + k); be32w(au + k * 0x20 + 4, 696); }
            for (int k = 0; k < 3; k++) cellAdecDecodeAu(hh, (const CellAdecAuInfo*)(uintptr_t)(au + k * 0x20));
            int ok = 1;
            for (int k = 0; k < 3; k++) {
                int got = 0;   /* the outputs come from the decoder's thread */
                for (int t = 0; t < 400 && !got; t++)
                    if (cellAdecGetPcmItem(hh, (const CellAdecPcmItem**)(uintptr_t)pi) == CELL_OK) got = 1; else usleep(2000);
                ok &= got && tr32(tr32(pi) + 0x18) == 0x70000u + (uint32_t)k;
                ok &= cellAdecGetPcm(hh, 0) == CELL_OK;
            }
            CHECK(ok && (uint32_t)cellAdecGetPcmItem(hh, (const CellAdecPcmItem**)(uintptr_t)pi) == CELL_ADEC_ERROR_EMPTY,
                  "0072 adec: three decoded AUs give three outputs in order, then EMPTY");
            CHECK(wait_for(&ev_adec_other, 6) && ev_adec_on_caller == 0,
                  "0072 adec: AUDONE and PCMOUT come from the decoder's own thread, never the DecodeAu caller's (%d/%d)",
                  ev_adec_on_caller, ev_adec_other);
        }
        CHECK(cellAdecClose(tr32(h)) == CELL_OK && (uint32_t)cellAdecClose(0) == CELL_ADEC_ERROR_ARG,
              "0072 adec: handle 1 closes, handle 0 is ARG");
    }
}

/* ---- the demuxer core (PS3_DMUX_PAMF=1) ---- */
static uint32_t put_pts(uint8_t* q, uint64_t pts)
{
    q[0] = (uint8_t)(0x21 | ((pts >> 29) & 0x0E)); q[1] = (uint8_t)(pts >> 22);
    q[2] = (uint8_t)(((pts >> 14) & 0xFE) | 1);   q[3] = (uint8_t)(pts >> 7);
    q[4] = (uint8_t)(((pts << 1) & 0xFE) | 1);
    return 5;
}

/* One 2048-byte pack at ea: pack header, an optional system header with a
 * private stream 2 for video channel 0, one PES. */
static void make_pack(uint32_t ea, int ps2, uint32_t sid, const uint8_t* payload, uint32_t n, uint64_t pts)
{
    uint8_t* p = vm_base + ea;
    memset(p, 0, 0x800);
    p[0] = 0; p[1] = 0; p[2] = 1; p[3] = 0xBA; p[13] = 0xF8;
    uint32_t o = 14;
    if (ps2) {
        p[o] = 0; p[o + 1] = 0; p[o + 2] = 1; p[o + 3] = 0xBB; p[o + 4] = 0; p[o + 5] = 12; o += 18;
        p[o] = 0; p[o + 1] = 0; p[o + 2] = 1; p[o + 3] = 0xBF; p[o + 4] = 0; p[o + 5] = 2; p[o + 6] = 0x00; p[o + 7] = 0xE0; o += 8;
    }
    uint8_t* q = p + o;
    q[0] = 0; q[1] = 0; q[2] = 1; q[3] = (uint8_t)sid;
    uint32_t h = 0;
    q[6] = 0x81; q[7] = pts != ~0ull ? 0x80 : 0;
    if (pts != ~0ull) h = put_pts(q + 9, pts);
    q[8] = (uint8_t)h;
    memcpy(q + 9 + h, payload, n);
    const uint32_t len = 3 + h + n;
    q[4] = (uint8_t)(len >> 8); q[5] = (uint8_t)len;
}

int demux_core_tests(void)
{
    const uint32_t type = 0x30000, res = 0x30100, cb = 0x30200, handle = 0x30300, attr = 0x30400;
    const uint32_t fv = 0x30500, fa = 0x30600, rv = 0x30700, ra = 0x30800, cbv = 0x30900, cba = 0x30A00, hv = 0x30B00, ha = 0x30C00;
    const uint32_t ppinfo = 0x30D00, ppspec = 0x30D10;
    memset(vm_base + 0x30000, 0, 0x1000);
    be32w(type, 1);
    CHECK(cellDmuxQueryAttr(type, attr) == CELL_OK && tr32(attr) == 0x3E936 && tr32(attr + 4) == 0x260000,
          "core: QueryAttr answers libdmux's memory size and version");
    be32w(res + 0, 0x100000); be32w(res + 4, 0x3E936); be32w(res + 8, 1000); be32w(res + 0xC, 0x4000);
    be32w(res + 0x10, 0x50000); be32w(res + 0x14, 0x01010101); be32w(res + 0x18, 0x01010101); be32w(res + 0x1C, 1);
    be32w(cb, CB_DMUX); be32w(cb + 4, 0x1234);
    CHECK(cellDmuxOpenEx(type, res, cb, handle) == CELL_OK && tr32(handle) == 0x100000, "core: OpenEx -> a handle in the given memory");
    const uint32_t dh = tr32(handle);
    be32w(fv, 0xE0); be32w(fv + 4, 0); be32w(fv + 8, 1);
    be32w(fa, 0xBD); be32w(fa + 4, 0); be32w(fa + 8, 0);
    CHECK(cellDmuxQueryEsAttr(type, fv, 0, attr) == CELL_OK && tr32(attr) == 0x46BA49, "core: AVC ES memory (level 4.2)");
    CHECK(cellDmuxQueryEsAttr(type, fa, 0, attr) == CELL_OK && tr32(attr) == 0x73D9, "core: ATRAC3plus ES memory");
    be32w(rv, 0x200000); be32w(rv + 4, 0x46BA48);
    be32w(cbv, CB_ES_V); be32w(cba, CB_ES_A);
    CHECK((uint32_t)cellDmuxEnableEs(dh, fv, rv, cbv, 0, hv) == CELL_DMUX_ERROR_ARG, "core: EnableEs with too little memory: ARG");
    be32w(rv + 4, 0x46BA49);
    be32w(ra, 0x700000); be32w(ra + 4, 0x73D9);
    CHECK(cellDmuxEnableEs(dh, fv, rv, cbv, 0, hv) == CELL_OK && cellDmuxEnableEs(dh, fa, ra, cba, 0, ha) == CELL_OK,
          "core: AVC and ATRAC3plus ES enabled");
    const uint32_t ev = tr32(hv), ea_ = tr32(ha);

    /* AVC: AU1 (delimiter + IDR) and the start of AU2 in PES 1 (PTS 1000, after
     * a private stream 2); the rest of AU2 and AU3 in PES 2 (PTS 4000). */
    uint8_t v1[64], v2[64], a1[64];
    uint32_t n1 = 0, n2 = 0;
    const uint8_t aud[5] = { 0, 0, 1, 9, 0xF0 };
    memcpy(v1 + n1, aud, 5); n1 += 5; memset(v1 + n1, 0x11, 20); n1 += 20;    /* AU1: 25 bytes */
    memcpy(v1 + n1, aud, 5); n1 += 5; memset(v1 + n1, 0x22, 10); n1 += 10;    /* AU2 part 1: 15 */
    memset(v2 + n2, 0x22, 20); n2 += 20;                                      /* AU2 part 2: 20 */
    memcpy(v2 + n2, aud, 5); n2 += 5; memset(v2 + n2, 0x33, 7); n2 += 7;      /* AU3: 12 */
    /* ATRAC3plus: the 4-byte private header, then two 24-byte frames. */
    uint32_t na = 0;
    a1[na++] = 0x00; a1[na++] = 0x02; a1[na++] = 0; a1[na++] = 0;
    for (int f = 0; f < 2; f++) { a1[na++] = 0x0F; a1[na++] = 0xD0; a1[na++] = 0x00; a1[na++] = 0x01;
                                  memset(a1 + na, 0x40 + f, 20); na += 20; }
    const uint32_t st = 0x800000;
    make_pack(st + 0x000, 1, 0xE0, v1, n1, 1000);
    make_pack(st + 0x800, 0, 0xBD, a1, na, 2000);
    make_pack(st + 0x1000, 0, 0xE0, v2, n2, 4000);
    vm_base[st + 0x1800] = 0; vm_base[st + 0x1801] = 0; vm_base[st + 0x1802] = 1; vm_base[st + 0x1803] = 0xB9;
    CHECK(cellDmuxSetStream(dh, st, 0x1804, 0, 0xABCDull) == CELL_OK, "core: SetStream");
    CHECK(wait_for(&ev_done, 1), "core: DEMUX_DONE after the stream");
    CHECK(ev_progend == 1, "core: the program end code is reported");
    CHECK(ev_au_v == 2 && ev_au_a == 2, "core: 2 AVC AUs (the third waits for its end) and 2 ATRAC3plus AUs found");

    CHECK(cellDmuxGetAu(ev, ppinfo, ppspec) == CELL_OK, "core: GetAu AVC 1");
    uint32_t ai = tr32(ppinfo);
    CHECK(tr32(ai + 4) == 25 && vm_base[tr32(ai)] == 0 && vm_base[tr32(ai) + 3] == 9 && vm_base[tr32(ai) + 24] == 0x11 &&
          tr32(ai + 0x1C) == 1000 && tr32(ai + 0x18) == 0 && vm_base[ai + 0x0C] == 1 && be64r(ai + 0x10) == 0xABCD &&
          tr32(ppspec) == ai + 0x30, "core: AU 1 = 25 bytes from the delimiter, PTS 1000, random access point, userData");
    CHECK(cellDmuxGetAu(ev, ppinfo, 0) == CELL_OK, "core: GetAu AVC 2");
    ai = tr32(ppinfo);
    CHECK(tr32(ai + 4) == 35 && vm_base[tr32(ai) + 34] == 0x22 && tr32(ai + 0x1C) == 0xFFFFFFFFu && vm_base[ai + 0x0C] == 0,
          "core: AU 2 spans both PES packets (35 bytes), no PTS of its own, not a random access point");
    CHECK((uint32_t)cellDmuxGetAu(ev, ppinfo, 0) == CELL_DMUX_ERROR_EMPTY, "core: no third AU yet: EMPTY");
    CHECK(cellDmuxPeekAu(ea_, ppinfo, 0) == CELL_OK && cellDmuxGetAu(ea_, ppinfo, 0) == CELL_OK, "core: PeekAu then GetAu ATRAC3plus 1");
    ai = tr32(ppinfo);
    CHECK(tr32(ai + 4) == 24 && vm_base[tr32(ai)] == 0x0F && vm_base[tr32(ai) + 23] == 0x40 && tr32(ai + 0x1C) == 2000,
          "core: ATRAC3plus AU 1 = one 24-byte frame, PTS 2000");
    CHECK(cellDmuxGetAu(ea_, ppinfo, 0) == CELL_OK && tr32(tr32(ppinfo) + 0x1C) == 0xFFFFFFFFu, "core: ATRAC3plus AU 2 has no PTS");
    CHECK(cellDmuxReleaseAu(ev) == CELL_OK && cellDmuxReleaseAu(ev) == CELL_OK && (uint32_t)cellDmuxReleaseAu(ev) == CELL_DMUX_ERROR_SEQ,
          "core: two AVC releases, a third is SEQ");
    CHECK(cellDmuxFlushEs(ev) == CELL_OK && wait_for(&ev_flush_v, 1) && ev_au_v == 3, "core: FlushEs emits AU 3, then FLUSH_DONE");
    CHECK(cellDmuxGetAu(ev, ppinfo, 0) == CELL_OK && tr32(tr32(ppinfo) + 4) == 12 && tr32(tr32(ppinfo) + 0x1C) == 4000,
          "core: AU 3 = 12 bytes, PTS 4000");
    cellDmuxReleaseAu(ev); cellDmuxReleaseAu(ea_); cellDmuxReleaseAu(ea_);

    /* Back-pressure: 0x45 one-frame packs; the queue holds 0x40 until AUs are released. */
    for (int i = 0; i < 0x45; i++) {
        uint8_t f[32]; uint32_t k = 0;
        f[k++] = 0; f[k++] = 1; f[k++] = 0; f[k++] = 0;
        f[k++] = 0x0F; f[k++] = 0xD0; f[k++] = 0x00; f[k++] = 0x01; memset(f + k, i, 20); k += 20;
        make_pack(st + (uint32_t)i * 0x800, 0, 0xBD, f, k, ~0ull);
    }
    /* Every frame completes when its 24 bytes are in, so all 0x45 are AUs. */
    const int before = ev_au_a;
    CHECK(cellDmuxSetStream(dh, st, 0x45 * 0x800, 0, 7) == CELL_OK, "core: SetStream of 0x45 ATRAC3plus frames");
    usleep(200000);
    CHECK(ev_au_a - before == 0x40 && ev_done == 1, "core: 0x40 AUs queued, then the demuxer waits (no DEMUX_DONE)");
    CHECK((uint32_t)cellDmuxSetStream(dh, st, 0x800, 0, 7) == CELL_DMUX_ERROR_BUSY, "core: SetStream while running: BUSY");
    for (int i = 0; i < 0x45; i++) {
        for (int t = 0; t < 400 && cellDmuxGetAu(ea_, ppinfo, 0) != CELL_OK; t++) usleep(2000);
        if (vm_base[tr32(tr32(ppinfo)) + 8] != (uint8_t)i) { CHECK(0, "core: AU %d out of order", i); break; }
        cellDmuxReleaseAu(ea_);
    }
    CHECK(wait_for(&ev_done, 2) && ev_au_a - before == 0x45, "core: after the releases all 0x45 AUs came, in order, and DEMUX_DONE");
    CHECK(cellDmuxDisableEs(ea_) == CELL_OK && cellDmuxDisableEs(ev) == CELL_OK && cellDmuxClose(dh) == CELL_OK, "core: disable and close");
    CHECK((uint32_t)cellDmuxClose(dh) == CELL_DMUX_ERROR_ARG, "core: a closed handle is ARG");
    if (fails) { printf("%d check(s) failed\n", fails); return 1; }
    puts("test_pamf_header_dmux (core): OK");
    return 0;
}

/* Patch 0072: the callback-only vdec takes its picture size and time from the
 * stream's SPS, sends PICOUT from its own thread, and writes its black picture
 * byte for byte. A synthetic AVC AU: delimiter + an SPS of 1920x1088 cropped
 * to 1080, VUI timing 1001/120000 (59.94 frames a second). */
static uint8_t s_bits[64]; static uint32_t s_nbits;
static void put(uint32_t v, int n) { while (n--) { if (v >> n & 1) s_bits[s_nbits >> 3] |= (uint8_t)(0x80 >> (s_nbits & 7)); s_nbits++; } }
static void put_ue(uint32_t v) { uint32_t x = v + 1; int n = 0; while ((x >> n) > 1) n++; put(0, n); put(x, n + 1); }
static void vdec_tests(void)
{
    memset(s_bits, 0, sizeof s_bits); s_nbits = 0;
    put(100, 8); put(0, 8); put(42, 8); put_ue(0);           /* High, level 4.2, sps 0 */
    put_ue(1); put_ue(0); put_ue(0); put(0, 1); put(0, 1);    /* 4:2:0, 8-bit, no scaling */
    put_ue(0); put_ue(2); put_ue(1); put(0, 1);               /* frame_num, POC type 2, 1 ref */
    put_ue(119); put_ue(67); put(1, 1); put(1, 1);            /* 120 x 68 MBs, frames only */
    put(1, 1); put_ue(0); put_ue(0); put_ue(0); put_ue(4);    /* crop bottom 8 lines */
    put(1, 1); put(0, 1); put(0, 1); put(0, 1); put(0, 1);    /* VUI: no aspect/overscan/signal/chroma loc */
    put(1, 1); put(1001, 32); put(120000, 32); put(1, 1);     /* timing info */
    const uint32_t au = 0x67000, ai = 0x67800, ty = 0x67900, cb = 0x67910, h = 0x67920, it = 0x67930, fmt = 0x67940;
    const uint32_t pic = 0x200000;
    uint8_t* p = vm_base + au; uint32_t n = 0;
    const uint8_t aud[6] = { 0, 0, 1, 9, 0xF0, 0 };
    memcpy(p, aud, 6); n = 6;
    p[n++] = 0; p[n++] = 0; p[n++] = 1; p[n++] = 0x67;
    memcpy(p + n, s_bits, (s_nbits + 7) / 8); n += (s_nbits + 7) / 8;
    be32w(ty, 1); be32w(cb, 0xBB00); be32w(cb + 4, 0); be32w(h, 0);
    CHECK(cellVdecOpen((const CellVdecType*)(uintptr_t)ty, 0, (const CellVdecCb*)(uintptr_t)cb, (CellVdecHandle*)(uintptr_t)h) == CELL_OK,
          "0072 vdec: open (callback-only)");
    const uint32_t hh = tr32(h);
    cellVdecStartSeq(hh);
    for (int k = 0; k < 2; k++) {
        memset(vm_base + ai, 0, 0x20);
        be32w(ai, au); be32w(ai + 4, n);
        be32w(ai + 8, k ? 0xFFFFFFFFu : 0); be32w(ai + 12, k ? 0xFFFFFFFFu : 90000);
        be32w(ai + 16, 0xFFFFFFFFu); be32w(ai + 20, 0xFFFFFFFFu);
        CHECK(cellVdecDecodeAu(hh, 0, (const CellVdecAuInfo*)(uintptr_t)ai) == CELL_OK, "0072 vdec: decode AU %d", k);
    }
    CHECK(wait_for(&ev_vdec_picout, 2) && ev_vdec_on_caller == 0, "0072 vdec: two PICOUTs, from the decoder's thread");
    CHECK(cellVdecGetPicItem(hh, (const CellVdecPicItem**)(uintptr_t)it) == CELL_OK, "0072 vdec: picture item 1");
    uint32_t item = tr32(it), info = tr32(item + 0x48);
    CHECK(vm_base[info] == 0x07 && vm_base[info + 1] == 0x80 && vm_base[info + 2] == 0x04 && vm_base[info + 3] == 0x38,
          "0072 vdec: the SPS's displayed size, 1920 x 1080");
    CHECK(tr32(item + 0x14) == 90000, "0072 vdec: picture 1 keeps its PTS");
    /* Patch 0073: CellVdecAvcInfo carries the stream's frame rate (VUI
     * 1001/120000 = 59.94 Hz: CELL_VDEC_AVC_FRC_60000DIV1001 = 6) and the
     * SPS's frame_mbs_only_flag; GT6 paces its movie by them. */
    CHECK(vm_base[info + 0x1C] == 6 && vm_base[info + 0x1B] == 1 && vm_base[info + 0x1D] == 1,
          "0073 vdec: frameRateCode 59.94 (6), timing info present, fixed rate");
    CHECK(vm_base[info + 0x13] == 1 && vm_base[info + 0x12] == 1 && vm_base[info + 0x0C] == 0 && vm_base[info + 0x04] == 3,
          "0073 vdec: frame_mbs_only_flag from the SPS, VUI present, frame picture, type unknown");
    be32w(fmt, 1); be32w(fmt + 4, 0); vm_base[fmt + 8] = 0x7F;
    memset(vm_base + pic, 0xAA, 1920 * 1080 * 4 + 16);
    CHECK(cellVdecGetPicture(hh, (const void*)(uintptr_t)fmt, (void*)(uintptr_t)pic) == CELL_OK &&
          vm_base[pic + 3] == 0x7F && vm_base[pic] == 0 && vm_base[pic + 1920 * 1080 * 4 - 1] == 0x7F &&
          vm_base[pic + 1920 * 1080 * 4] == 0xAA, "0072 vdec: RGBA32 black, alpha in byte 3, exactly 1920 x 1080 x 4 bytes");
    CHECK(cellVdecGetPicItem(hh, (const CellVdecPicItem**)(uintptr_t)it) == CELL_OK &&
          tr32(tr32(it) + 0x14) == 90000 + 1501,
          "0072/0073 vdec: picture 2, without a PTS, is stamped one SPS frame later (1501.5 ticks: 1501, the half carried)");
    cellVdecClose(hh);
}
