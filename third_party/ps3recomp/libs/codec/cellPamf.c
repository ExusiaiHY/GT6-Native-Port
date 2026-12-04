/*
 * ps3recomp - cellPamf HLE implementation
 *
 * Parses PAMF container headers to extract stream information.
 * The actual PAMF header format is parsed to provide correct stream
 * counts and codec parameters to cellDmux/cellVdec/cellAdec.
 */

#include "cellPamf.h"
#include "../../runtime/ppu/ppu_memory.h"   /* GUEST_PTR, vm_write*: guest EA -> host pointer */
#include <stdio.h>
#include <string.h>

/* ---------------------------------------------------------------------------
 * PAMF file header layout (big-endian), as libpamf reads it (patches 0071,
 * 0072; RPCS3's cellPamf.h is the reference, no code taken):
 *
 * 0x00  "PAMF"            0x04  version "0040" or "0041"
 * 0x08  header size, 0x0C data size (both in 2048-byte units)
 * 0x10  marks offset/size (0x14), 0x18 unknown block offset/size (0x1C)
 * 0x50  the sequence info: its size, start PTS {u16 high, u32 low} at
 *       0x56/0x58, end PTS at 0x5C/0x5E, mux rate bound (50-byte units) 0x62
 * 0x70  its one grouping period; 0x82 its one group (stream count at 0x87)
 * 0x88  48-byte stream headers (see pamf_type_channel), whose EP tables are
 *       12-byte entries at the header's EP offset (see pamf_ep_unpack).
 * -----------------------------------------------------------------------*/

#define PAMF_OFF_MAGIC            0x00
#define PAMF_OFF_VERSION          0x04
#define PAMF_OFF_DATA_OFFSET      0x08
#define PAMF_OFF_DATA_SIZE        0x0C

/* Minimum valid header size */
#define PAMF_MIN_HEADER_SIZE      0x2C

/* The stream table on the real layout (patch 0071; offsets as libpamf reads
 * them, RPCS3's cellPamf.h as the reference): the sequence info at 0x50, its one
 * grouping period at 0x70, its one group at 0x82 (stream count at 0x87), and
 * the group's 48-byte stream headers from 0x88, each starting with the stream's
 * coding type (0x1B AVC, 0x02 M2V, 0xDC ATRAC3plus, 0x80 LPCM, 0x81 AC3, 0xDD
 * user data). */
#define PAMF_SEQ_MUX_RATE         0x62   /* mux_rate_bound, 50-byte units */
#define PAMF_OFF_GROUP_STREAMS    0x87
#define PAMF_OFF_STREAM_HEADERS   0x88
#define PAMF_STREAM_DESC_SIZE     48

/* ---------------------------------------------------------------------------
 * Endian helpers (PAMF is big-endian)
 * -----------------------------------------------------------------------*/
static u32 be32(const void* p)
{
    const u8* b = (const u8*)p;
    return ((u32)b[0] << 24) | ((u32)b[1] << 16) | ((u32)b[2] << 8) | b[3];
}

static u64 be64(const void* p)
{
    const u8* b = (const u8*)p;
    return ((u64)be32(b) << 32) | be32(b + 4);
}

static u16 be16(const void* p)
{
    const u8* b = (const u8*)p;
    return ((u16)b[0] << 8) | b[1];
}

/* ---------------------------------------------------------------------------
 * Raw-type to SDK-type conversion
 * -----------------------------------------------------------------------*/
static s32 raw_type_to_sdk(u8 codingType)
{
    switch (codingType) {
    case 0x1B: return CELL_PAMF_STREAM_TYPE_AVC;
    case 0x02: return CELL_PAMF_STREAM_TYPE_M2V;
    case 0xDC: return CELL_PAMF_STREAM_TYPE_ATRAC3PLUS;
    case 0x81: return CELL_PAMF_STREAM_TYPE_AC3;
    case 0x80: return CELL_PAMF_STREAM_TYPE_PAMF_LPCM;
    case 0xDD: return CELL_PAMF_STREAM_TYPE_USER_DATA;
    default:   return -1;
    }
}

static s32 pamf_type_channel(const u8* h, u8* type, u8* ch);

/* libpamf's VIDEO (20) and AUDIO (21) count every stream of that kind. */
static int pamf_same_type(s32 sdkType, u8 asked)
{
    if (sdkType < 0) return 0;
    if (asked == 20) return sdkType == CELL_PAMF_STREAM_TYPE_AVC || sdkType == CELL_PAMF_STREAM_TYPE_M2V;
    if (asked == 21) return sdkType == CELL_PAMF_STREAM_TYPE_ATRAC3PLUS || sdkType == CELL_PAMF_STREAM_TYPE_AC3 ||
                            sdkType == CELL_PAMF_STREAM_TYPE_PAMF_LPCM;
    return sdkType == (s32)asked;
}

/* ---------------------------------------------------------------------------
 * Reader state lives HOST-side, keyed by the guest EA.
 *
 * The title allocates a CellPamfReader and passes its address in. Our
 * CellPamfReader is a HOST-layout struct -- an 8-byte void* first member, 32
 * bytes total -- while the guest's is 28 bytes with a 4-byte pointer. So we
 * cannot simply translate the pointer and write through it: that stores four
 * bytes past the end of the caller's struct, and the pamfAddr field would hold
 * a 64-bit host pointer the guest could never use. Key off the EA instead and
 * never write the guest's copy; the title treats the reader as opaque.
 *
 * ponytail: linear scan over 8 slots. A title juggling more PAMF readers than
 * that wants a hash; nothing has needed even two.
 * -----------------------------------------------------------------------*/
#define PAMF_MAX_READERS 8
static struct { u32 ea; int in_use; CellPamfReader r; u32 attribute; u32 pamfEa; } s_readers[PAMF_MAX_READERS];

/* The guest EA of the file and the reader's attribute, kept beside the
 * host-layout reader (patch 0072: the EP iterators hand out guest pointers). */
static int pamf_slot(CellPamfReader* host)
{
    for (int i = 0; i < PAMF_MAX_READERS; i++)
        if (s_readers[i].in_use && &s_readers[i].r == host) return i;
    return -1;
}

static CellPamfReader* pamf_host(CellPamfReader* guest_ea)
{
    u32 ea = (u32)(uintptr_t)guest_ea;
    if (!ea)
        return NULL;
    for (int i = 0; i < PAMF_MAX_READERS; i++)
        if (s_readers[i].in_use && s_readers[i].ea == ea)
            return &s_readers[i].r;
    for (int i = 0; i < PAMF_MAX_READERS; i++)
        if (!s_readers[i].in_use) {
            s_readers[i].in_use = 1;
            s_readers[i].ea = ea;
            memset(&s_readers[i].r, 0, sizeof(s_readers[i].r));
            return &s_readers[i].r;
        }
    return NULL;
}

/* --------------------------------------------------------------------------- 
 * Reader lifecycle
 * -----------------------------------------------------------------------*/

s32 cellPamfReaderInitialize(CellPamfReader* reader, void* pamfAddr,
                              u32 pamfSize, u32 attribute)
{
    const u32 pamfEa = (u32)(uintptr_t)pamfAddr;
    reader = pamf_host(reader);

    printf("[cellPamf] ReaderInitialize(addr=%p, size=%u)\n", pamfAddr, pamfSize);

    if (!reader || !pamfAddr || pamfSize < PAMF_MIN_HEADER_SIZE)
        return (s32)CELL_PAMF_ERROR_INVALID_ARG;

    pamfAddr = GUEST_PTR(pamfAddr, void*);
    const u8* base = (const u8*)pamfAddr;

    /* Verify magic */
    u32 magic = be32(base + PAMF_OFF_MAGIC);
    if (magic != CELL_PAMF_MAGIC) {
        printf("[cellPamf] Invalid PAMF magic: 0x%08X\n", magic);
        return (s32)CELL_PAMF_ERROR_INVALID_HEADER;
    }

    reader->pamfAddr = pamfAddr;
    reader->pamfSize = pamfSize;
    /* Sizes in 2048-byte units (0x08 header, 0x0C data); the stream table of
     * the first (only) group (patch 0071). */
    reader->dataOffset = be32(base + PAMF_OFF_DATA_OFFSET) * 2048u;
    reader->dataSize = be32(base + PAMF_OFF_DATA_SIZE) * 2048u;
    reader->streamTableOffset = PAMF_OFF_STREAM_HEADERS;
    reader->numStreams = pamfSize > PAMF_OFF_GROUP_STREAMS ? base[PAMF_OFF_GROUP_STREAMS] : 0;
    if (pamfSize < PAMF_OFF_STREAM_HEADERS + (u32)reader->numStreams * PAMF_STREAM_DESC_SIZE)
        reader->numStreams = 0;
    reader->currentStream = 0;
    reader->currentEP = 0;
    { const int k = pamf_slot(reader);
      if (k >= 0) { s_readers[k].attribute = attribute; s_readers[k].pamfEa = pamfEa; } }

    u32 muxRate = be32(base + PAMF_SEQ_MUX_RATE);

    printf("[cellPamf] PAMF v%08X: %u streams, header %u bytes, data %u bytes, mux rate bound %u\n",
           be32(base + PAMF_OFF_VERSION),
           reader->numStreams, reader->dataOffset, reader->dataSize, muxRate);

    /* Log each stream: coding type, ids, the SDK type and channel (review M-2:
     * the channel came from the wrong byte). */
    for (u32 i = 0; i < reader->numStreams; i++) {
        const u8* desc = base + reader->streamTableOffset + i * PAMF_STREAM_DESC_SIZE;
        u8 type = 0xFF, ch = 0xFF;
        pamf_type_channel(desc, &type, &ch);
        printf("[cellPamf]   stream[%u]: coding 0x%02X id 0x%02X/0x%02X -> type %d channel %u, %u EPs\n",
               i, desc[0], desc[4], desc[5], type == 0xFF ? -1 : type, ch, be32(desc + 12));
    }

    return CELL_OK;
}

s32 cellPamfReaderGetPresentationStartTime(CellPamfReader* reader, u64* startTime)
{
    reader = pamf_host(reader);
    if (!reader || !startTime)
        return (s32)CELL_PAMF_ERROR_INVALID_ARG;

    const u8* base = (const u8*)reader->pamfAddr;
    /* CellCodecTimeStamp {upper, lower}: the sequence info's start PTS (0071). */
    vm_write32((u32)(uintptr_t)startTime, be16(base + 0x56));
    vm_write32((u32)(uintptr_t)startTime + 4, be32(base + 0x58));
    return CELL_OK;
}

s32 cellPamfReaderGetPresentationEndTime(CellPamfReader* reader, u64* endTime)
{
    reader = pamf_host(reader);
    if (!reader || !endTime)
        return (s32)CELL_PAMF_ERROR_INVALID_ARG;

    const u8* base = (const u8*)reader->pamfAddr;
    vm_write32((u32)(uintptr_t)endTime, be16(base + 0x5C));
    vm_write32((u32)(uintptr_t)endTime + 4, be32(base + 0x5E));
    return CELL_OK;
}

u32 cellPamfReaderGetMuxRateBound(CellPamfReader* reader)
{
    reader = pamf_host(reader);
    if (!reader)
        return 0;

    const u8* base = (const u8*)reader->pamfAddr;
    return be32(base + PAMF_SEQ_MUX_RATE);
}

/* ---------------------------------------------------------------------------
 * Stream queries
 * -----------------------------------------------------------------------*/

s32 cellPamfReaderGetNumberOfStreams(CellPamfReader* reader)
{
    reader = pamf_host(reader);
    if (!reader)
        return (s32)CELL_PAMF_ERROR_INVALID_ARG;

    return reader->numStreams;
}

/* Get pointer to raw stream descriptor bytes by absolute index */
static const u8* get_stream_desc_raw(CellPamfReader* reader, u32 index)
{
    if (!reader || index >= reader->numStreams)
        return NULL;

    const u8* base = (const u8*)reader->pamfAddr;
    return base + reader->streamTableOffset + index * PAMF_STREAM_DESC_SIZE;
}

/* Get SDK stream type for a given absolute stream index */
static s32 get_stream_sdk_type(CellPamfReader* reader, u32 index)
{
    const u8* desc = get_stream_desc_raw(reader, index);
    if (!desc) return -1;
    return raw_type_to_sdk(desc[0]);
}

s32 cellPamfReaderGetNumberOfSpecificStreams(CellPamfReader* reader, u8 streamType)
{
    reader = pamf_host(reader);
    if (!reader)
        return (s32)CELL_PAMF_ERROR_INVALID_ARG;

    s32 count = 0;
    for (u32 i = 0; i < reader->numStreams; i++) {
        if (pamf_same_type(get_stream_sdk_type(reader, i), streamType))
            count++;
    }
    return count;
}

/* cellPamfReaderSetStreamWithTypeAndIndex(reader, type, index) (patch 0072):
 * the index-th stream of that type (VIDEO and AUDIO count every stream of
 * their kind); answers the stream's overall index, as libpamf. */
s32 cellPamfReaderSetStreamWithTypeAndIndex(CellPamfReader* reader, u8 streamType, u8 streamIndex)
{
    reader = pamf_host(reader);
    if (!reader || streamIndex >= reader->numStreams)
        return (s32)CELL_PAMF_ERROR_INVALID_ARG;

    u32 found = 0;
    for (u32 i = 0; i < reader->numStreams; i++) {
        if (pamf_same_type(get_stream_sdk_type(reader, i), streamType)) {
            if (found == streamIndex) {
                reader->currentStream = (u8)i;
                return (s32)i;
            }
            found++;
        }
    }
    return (s32)CELL_PAMF_ERROR_STREAM_NOT_FOUND;
}

/* Not an SDK name; kept as the type-and-index call for older callers. */
s32 cellPamfReaderSetStreamWithType(CellPamfReader* reader, u8 streamType, u32 streamIndex)
{
    s32 rc = cellPamfReaderSetStreamWithTypeAndIndex(reader, streamType, (u8)streamIndex);
    return rc >= 0 ? CELL_OK : rc;
}

/* cellPamfReaderSetStreamWithTypeAndChannel(reader, type, ch) (patch 0072,
 * review M-2: it treated the channel as an index): the stream whose SDK type
 * and channel match; answers its index. libpamf's own version has quirks
 * RPCS3 documents (it is "broken on LLE"); they are not reproduced. */
s32 cellPamfReaderSetStreamWithTypeAndChannel(CellPamfReader* reader, u8 streamType, u8 channel)
{
    reader = pamf_host(reader);
    if (!reader)
        return (s32)CELL_PAMF_ERROR_INVALID_ARG;
    for (u32 i = 0; i < reader->numStreams; i++) {
        u8 t, c;
        if (pamf_type_channel(get_stream_desc_raw(reader, i), &t, &c) == CELL_OK &&
            t == streamType && c == channel) {
            reader->currentStream = (u8)i;
            return (s32)i;
        }
    }
    return (s32)CELL_PAMF_ERROR_STREAM_NOT_FOUND;
}

s32 cellPamfReaderSetStreamWithIndex(CellPamfReader* reader, u32 streamIndex)
{
    reader = pamf_host(reader);
    if (!reader)
        return (s32)CELL_PAMF_ERROR_INVALID_ARG;

    if (streamIndex >= reader->numStreams)
        return (s32)CELL_PAMF_ERROR_STREAM_NOT_FOUND;

    reader->currentStream = (u8)streamIndex;
    return CELL_OK;
}

/* The current stream's header (patch 0071, the real layout): +0 coding type,
 * +4 stream_id, +5 private_stream_id, +8 EP offset, +12 EP count, +16 the 32
 * coding-specific bytes. Type and channel as libpamf maps them: the channel is
 * the stream_id's low nibble for video, the private_stream_id's for audio and
 * user data. */
static s32 pamf_type_channel(const u8* h, u8* type, u8* ch)
{
    s32 t = raw_type_to_sdk(h[0]);
    if (t < 0) return (s32)CELL_PAMF_ERROR_STREAM_NOT_FOUND;
    *type = (u8)t;
    *ch = (u8)((t == CELL_PAMF_STREAM_TYPE_AVC || t == CELL_PAMF_STREAM_TYPE_M2V ? h[4] : h[5]) & 0x0F);
    return CELL_OK;
}

/* cellPamfReaderGetStreamInfo(reader, info, size): the SDK's info structs,
 * big-endian (patch 0071). AVC: CellPamfAvcInfo (0x20 bytes) from the stream
 * header's AVC bytes; ATRAC3plus and AC3: {u32 samplingFrequency code, u8
 * channels}; LPCM also bitsPerSample. A size too small is INVALID_ARG, a stream
 * type with no info (user data) INVALID_ARG, an unknown coding type
 * INVALID_PAMF, as libpamf answers (RPCS3's model, read as a reference). */
s32 cellPamfReaderGetStreamInfo(CellPamfReader* reader, void* info, u32 infoSize)
{
    reader = pamf_host(reader);
    if (!reader || !info)
        return (s32)CELL_PAMF_ERROR_INVALID_ARG;
    const u32 ea = (u32)(uintptr_t)info;
    const u8* h = get_stream_desc_raw(reader, reader->currentStream);
    if (!h)
        return (s32)CELL_PAMF_ERROR_INVALID_ARG;
    u8 type, ch;
    if (pamf_type_channel(h, &type, &ch) != CELL_OK)
        return (s32)CELL_PAMF_ERROR_INVALID_PAMF;
    const u8* d = h + 16;
    switch (type) {
    case CELL_PAMF_STREAM_TYPE_AVC: {
        if (infoSize < 0x20) return (s32)CELL_PAMF_ERROR_INVALID_ARG;
        const int vsi = (d[2] >> 6) & 1;
        vm_write8(ea + 0x00, d[0]);                    /* profileIdc */
        vm_write8(ea + 0x01, d[1]);                    /* levelIdc */
        vm_write8(ea + 0x02, (d[2] >> 7) & 1);         /* frameMbsOnlyFlag */
        vm_write8(ea + 0x03, (u8)vsi);                 /* videoSignalInfoFlag */
        vm_write8(ea + 0x04, (u8)((d[2] & 0x0F) - 1)); /* frameRateInfo */
        vm_write8(ea + 0x05, d[3]);                    /* aspectRatioIdc */
        vm_write16(ea + 0x06, d[3] == 0xFF ? be16(d + 4) : 0);   /* sarWidth */
        vm_write16(ea + 0x08, d[3] == 0xFF ? be16(d + 6) : 0);   /* sarHeight */
        vm_write16(ea + 0x0A, (u16)(be16(d + 8) * 16));  /* horizontalSize (review M-2: both bytes) */
        vm_write16(ea + 0x0C, (u16)(be16(d + 10) * 16)); /* verticalSize */
        vm_write16(ea + 0x0E, be16(d + 12));           /* frameCrop left, right, top, bottom */
        vm_write16(ea + 0x10, be16(d + 14));
        vm_write16(ea + 0x12, be16(d + 16));
        vm_write16(ea + 0x14, be16(d + 18));
        vm_write8(ea + 0x16, vsi ? (u8)(d[20] >> 5) : 0);          /* videoFormat */
        vm_write8(ea + 0x17, vsi ? (u8)((d[20] >> 4) & 1) : 0);    /* videoFullRangeFlag */
        vm_write8(ea + 0x18, vsi ? d[21] : 0);         /* colourPrimaries */
        vm_write8(ea + 0x19, vsi ? d[22] : 0);         /* transferCharacteristics */
        vm_write8(ea + 0x1A, vsi ? d[23] : 0);         /* matrixCoefficients */
        vm_write8(ea + 0x1B, (d[24] >> 7) & 1);        /* entropyCodingModeFlag */
        vm_write8(ea + 0x1C, (d[24] >> 6) & 1);        /* deblockingFilterFlag */
        vm_write8(ea + 0x1D, (d[24] >> 4) & 3);        /* minNumSlicePerPictureIdc */
        vm_write8(ea + 0x1E, d[24] & 3);               /* nfwIdc */
        vm_write8(ea + 0x1F, d[25]);                   /* maxMeanBitrate */
        printf("[cellPamf] AVC info: profile %u level %u %ux%u\n", d[0], d[1], be16(d + 8) * 16u, be16(d + 10) * 16u);
        return CELL_OK;
    }
    case CELL_PAMF_STREAM_TYPE_ATRAC3PLUS:
    case CELL_PAMF_STREAM_TYPE_AC3:
        if (infoSize < 8) return (s32)CELL_PAMF_ERROR_INVALID_ARG;
        vm_write32(ea + 0, d[3] & 0x0F);               /* samplingFrequency (code) */
        vm_write8(ea + 4, d[2] & 0x0F);                /* numberOfChannels */
        printf("[cellPamf] %s info: %u channels, frequency code %u\n",
               type == CELL_PAMF_STREAM_TYPE_AC3 ? "AC3" : "ATRAC3plus", d[2] & 0x0Fu, d[3] & 0x0Fu);
        return CELL_OK;
    case CELL_PAMF_STREAM_TYPE_PAMF_LPCM:
        if (infoSize < 8) return (s32)CELL_PAMF_ERROR_INVALID_ARG;
        vm_write32(ea + 0, d[3] & 0x0F);
        vm_write8(ea + 4, d[2] & 0x0F);
        vm_write16(ea + 6, (u16)(d[4] >> 6));          /* bitsPerSample (code) */
        return CELL_OK;
    case CELL_PAMF_STREAM_TYPE_M2V:
        /* ponytail: CellPamfM2vInfo is not filled yet (no M2V title seen). */
        return (s32)CELL_PAMF_ERROR_NOT_AVAILABLE;
    default:
        return (s32)CELL_PAMF_ERROR_INVALID_ARG;
    }
}

/* cellPamfReaderGetStreamTypeAndChannel(reader, u8* type, u8* ch) (patch 0071). */
s32 cellPamfReaderGetStreamTypeAndChannel(CellPamfReader* reader, u8* pType, u8* pCh)
{
    reader = pamf_host(reader);
    const u8* h = reader ? get_stream_desc_raw(reader, reader->currentStream) : NULL;
    if (!h)
        return (s32)CELL_PAMF_ERROR_INVALID_ARG;
    u8 type, ch;
    s32 rc = pamf_type_channel(h, &type, &ch);
    if (rc != CELL_OK) return rc;
    if (pType) vm_write8((u32)(uintptr_t)pType, type);
    if (pCh) vm_write8((u32)(uintptr_t)pCh, ch);
    return CELL_OK;
}

/* cellPamfReaderGetEsFilterId(reader, CellCodecEsFilterId*) (patch 0071): four
 * big-endian words, the current stream's stream_id, its private_stream_id, 1
 * for AVC (else 0), and 0; always CELL_OK, as libpamf. */
s32 cellPamfReaderGetEsFilterId(CellPamfReader* reader, void* pEsFilterId)
{
    reader = pamf_host(reader);
    const u8* h = reader ? get_stream_desc_raw(reader, reader->currentStream) : NULL;
    if (!h || !pEsFilterId)
        return (s32)CELL_PAMF_ERROR_INVALID_ARG;
    const u32 ea = (u32)(uintptr_t)pEsFilterId;
    vm_write32(ea + 0, h[4]);
    vm_write32(ea + 4, h[5]);
    vm_write32(ea + 8, h[0] == 0x1B);
    vm_write32(ea + 12, 0);
    return CELL_OK;
}

s32 cellPamfReaderGetStreamIndex(CellPamfReader* reader)
{
    reader = pamf_host(reader);
    if (!reader)
        return (s32)CELL_PAMF_ERROR_INVALID_ARG;

    return reader->currentStream;
}

/* cellPamfStreamTypeToEsFilterId(type, ch, CellCodecEsFilterId*) (patch 0072:
 * it wrote two bytes through the guest EA as a host pointer): the four
 * big-endian words for that type's stream ids. */
s32 cellPamfStreamTypeToEsFilterId(u8 streamType, u8 ch, void* esFilterId)
{
    const u32 ea = (u32)(uintptr_t)esFilterId;
    if (!ea || ch > 0x0F)
        return (s32)CELL_PAMF_ERROR_INVALID_ARG;
    u32 major, minor = 0, avc = 0;
    switch (streamType) {
    case CELL_PAMF_STREAM_TYPE_AVC:        major = 0xE0u | ch; avc = 1; break;
    case CELL_PAMF_STREAM_TYPE_M2V:        major = 0xE0u | ch; break;
    case CELL_PAMF_STREAM_TYPE_ATRAC3PLUS: major = 0xBD; minor = ch; break;
    case CELL_PAMF_STREAM_TYPE_PAMF_LPCM:  major = 0xBD; minor = 0x40u | ch; break;
    case CELL_PAMF_STREAM_TYPE_AC3:        major = 0xBD; minor = 0x30u | ch; break;
    case CELL_PAMF_STREAM_TYPE_USER_DATA:  major = 0xBD; minor = 0x20u | ch; break;
    default: return (s32)CELL_PAMF_ERROR_INVALID_ARG;
    }
    vm_write32(ea + 0, major);
    vm_write32(ea + 4, minor);
    vm_write32(ea + 8, avc);
    vm_write32(ea + 12, 0);
    return CELL_OK;
}

/* ---------------------------------------------------------------------------
 * Entry points (patch 0072, review M-2: these read the invented layout's
 * header words 0x24/0x28). Each stream header holds its EP table's offset
 * (from the start of the file, +8) and entry count (+12); an entry is 12
 * bytes: u16 {2 bits indexN - 1, 1 unused, 13 bits nThRefPictureOffset in
 * 2048-byte units, minus one}, u16 PTS high, u32 PTS low, u32 rpnOffset in
 * 2048-byte units. CellPamfEp (0x18): indexN, nThRefPictureOffset, pts {upper,
 * lower}, u64 rpnOffset. CellPamfEpIterator (0x10): b8 isPamf, u32 index,
 * u32 num, u32 pCur (guest pointer to the entry).
 * -----------------------------------------------------------------------*/
static void pamf_ep_unpack(u32 entry, u32 ep)
{
    const u32 v0 = vm_read16(entry);
    vm_write32(ep + 0x00, (v0 >> 14) + 1u);
    vm_write32(ep + 0x04, (v0 & 0x1FFFu) * 0x800u + 0x800u);
    vm_write32(ep + 0x08, vm_read16(entry + 2));
    vm_write32(ep + 0x0C, vm_read32(entry + 4));
    vm_write64(ep + 0x10, (u64)vm_read32(entry + 8) * 0x800u);
}

/* The current stream's EP table: count and the guest EA of entry 0. */
static u32 pamf_eps(CellPamfReader* reader, u32* table, u32* attribute)
{
    const u8* h = get_stream_desc_raw(reader, reader->currentStream);
    const int k = pamf_slot(reader);
    if (!h || k < 0) { *table = 0; *attribute = 0; return 0; }
    *table = s_readers[k].pamfEa + be32(h + 8);
    *attribute = s_readers[k].attribute;
    return be32(h + 12);
}

/* cellPamfReaderGetNumberOfEp(reader): the count itself (u32), as libpamf;
 * this took an out-pointer. */
u32 cellPamfReaderGetNumberOfEp(CellPamfReader* reader)
{
    reader = pamf_host(reader);
    if (!reader)
        return 0;
    u32 table, attr;
    return pamf_eps(reader, &table, &attr);
}

s32 cellPamfReaderGetEpIteratorWithIndex(CellPamfReader* reader, u32 epIndex, void* pIt)
{
    reader = pamf_host(reader);
    const u32 it = (u32)(uintptr_t)pIt;
    if (!reader || !it)
        return (s32)CELL_PAMF_ERROR_INVALID_ARG;
    u32 table, attr;
    const u32 num = pamf_eps(reader, &table, &attr);
    if (epIndex >= num)
        return (s32)CELL_PAMF_ERROR_INVALID_ARG;
    if (attr & CELL_PAMF_ATTRIBUTE_MINIMUM_HEADER)
        return (s32)CELL_PAMF_ERROR_NOT_AVAILABLE;
    vm_write32(it + 0x0, 0x01000000u);                 /* isPamf */
    vm_write32(it + 0x4, epIndex);
    vm_write32(it + 0x8, num);
    vm_write32(it + 0xC, table + epIndex * 12u);
    return CELL_OK;
}

/* The last EP at or before the time stamp ({upper, lower}); entry 0 if none. */
s32 cellPamfReaderGetEpIteratorWithTimeStamp(CellPamfReader* reader, void* pTimeStamp, void* pIt)
{
    reader = pamf_host(reader);
    const u32 ts = (u32)(uintptr_t)pTimeStamp, it = (u32)(uintptr_t)pIt;
    if (!reader || !ts || !it)
        return (s32)CELL_PAMF_ERROR_INVALID_ARG;
    u32 table, attr;
    const u32 num = pamf_eps(reader, &table, &attr);
    if (attr & CELL_PAMF_ATTRIBUTE_MINIMUM_HEADER)
        return (s32)CELL_PAMF_ERROR_NOT_AVAILABLE;
    vm_write32(it + 0x0, 0x01000000u);
    vm_write32(it + 0x8, num);
    if (!num)
        return (s32)CELL_PAMF_ERROR_EP_NOT_FOUND;
    const u64 want = vm_read64(ts);
    u32 i = num - 1;
    for (; i >= 1; i--) {
        const u32 e = table + i * 12u;
        if ((((u64)vm_read16(e + 2) << 32) | vm_read32(e + 4)) <= want) break;
    }
    vm_write32(it + 0x4, i);
    vm_write32(it + 0xC, table + i * 12u);
    printf("[cellPamf] EP iterator at time %llu: entry %u of %u\n", (unsigned long long)want, i, num);
    return CELL_OK;
}

s32 cellPamfEpIteratorGetEp(void* pIt, void* pEp)
{
    const u32 it = (u32)(uintptr_t)pIt, ep = (u32)(uintptr_t)pEp;
    if (!it || !ep)
        return (s32)CELL_PAMF_ERROR_INVALID_ARG;
    pamf_ep_unpack(vm_read32(it + 0xC), ep);
    return CELL_OK;
}

/* Moves by steps, clamped to the table; answers the steps taken. */
s32 cellPamfEpIteratorMove(void* pIt, s32 steps, void* pEp)
{
    const u32 it = (u32)(uintptr_t)pIt, ep = (u32)(uintptr_t)pEp;
    if (!it)
        return (s32)CELL_PAMF_ERROR_INVALID_ARG;
    const u32 index = vm_read32(it + 0x4), num = vm_read32(it + 0x8);
    s64 ni = (s64)index + steps;
    if (ni < 0) ni = 0;
    if (num && ni >= (s64)num) ni = (s64)num - 1;
    const s32 taken = (s32)(ni - (s64)index);
    vm_write32(it + 0x4, (u32)ni);
    vm_write32(it + 0xC, vm_read32(it + 0xC) + (u32)(taken * 12));
    if (ep)
        pamf_ep_unpack(vm_read32(it + 0xC), ep);
    return taken;
}

/* ---------------------------------------------------------------------------
 * Header-only calls, on the PAMF file's real layout (big-endian):
 *   0x00 "PAMF"   0x04 version "0040" or "0041"
 *   0x08 header size, 0x0C data size (both in 2048-byte units)
 *   0x10 marks offset, 0x14 marks size, 0x18 unknown offset, 0x1C its size
 *   0x50 the sequence info, starting with its size (not counting that word)
 * Behaviour as libpamf answers (RPCS3's cellPamf.cpp is the reference; no
 * code from it): an unknown magic is UNKNOWN_TYPE, another version
 * UNSUPPORTED_VERSION, a zero header size or a file size that is not header +
 * data INVALID_PAMF; a file size of 0 skips that check.
 * -----------------------------------------------------------------------*/
#define PAMF_MAGIC_BE   0x50414D46u   /* "PAMF" */
#define PAMF_V40_BE     0x30303430u   /* "0040" */
#define PAMF_V41_BE     0x30303431u   /* "0041" */
#define PAMF_SEQ_INFO   0x50u

static s32 pamf_magic_version(u32 ea)
{
    if (vm_read32(ea) != PAMF_MAGIC_BE)
        return (s32)CELL_PAMF_ERROR_UNKNOWN_TYPE;
    const u32 v = vm_read32(ea + 4);
    if (v != PAMF_V40_BE && v != PAMF_V41_BE)
        return (s32)CELL_PAMF_ERROR_UNSUPPORTED_VERSION;
    return CELL_OK;
}

static s32 pamf_sizes(u32 ea, u64 fileSize, u64* header, u64* data)
{
    if (!ea)
        return (s32)CELL_PAMF_ERROR_INVALID_ARG;
    s32 rc = pamf_magic_version(ea);
    if (rc != CELL_OK)
        return rc;
    const u64 hs = (u64)vm_read32(ea + 8) * 0x800u;
    const u64 ds = (u64)vm_read32(ea + 12) * 0x800u;
    if (hs == 0 || (fileSize != 0 && hs + ds != fileSize))
        return (s32)CELL_PAMF_ERROR_INVALID_PAMF;
    if (header) *header = hs;
    if (data) *data = ds;
    return CELL_OK;
}

s32 cellPamfGetStreamOffsetAndSize(u32 pAddr, u64 fileSize, u32 pOffset, u32 pSize)
{
    u64 hs = 0, ds = 0;
    s32 rc = pamf_sizes(pAddr, fileSize, &hs, &ds);
    printf("[cellPamf] GetStreamOffsetAndSize(addr=0x%X, fileSize=0x%llX) -> 0x%X offset=0x%llX size=0x%llX\n",
           pAddr, (unsigned long long)fileSize, (u32)rc, (unsigned long long)hs, (unsigned long long)ds);
    if (rc != CELL_OK)
        return rc;
    if (pOffset) vm_write64(pOffset, hs);
    if (pSize) vm_write64(pSize, ds);
    return CELL_OK;
}

s32 cellPamfGetHeaderSize(u32 pAddr, u64 fileSize, u32 pSize)
{
    return cellPamfGetStreamOffsetAndSize(pAddr, fileSize, pSize, 0);
}

s32 cellPamfGetHeaderSize2(u32 pAddr, u64 fileSize, u32 attribute, u32 pSize)
{
    u64 hs = 0;
    s32 rc = pamf_sizes(pAddr, fileSize, &hs, NULL);
    if (rc == CELL_OK && (attribute & CELL_PAMF_ATTRIBUTE_MINIMUM_HEADER)) {
        /* Everything up to the end of the sequence info: no EP tables. */
        const u64 min = PAMF_SEQ_INFO + 4u + (u64)vm_read32(pAddr + PAMF_SEQ_INFO);
        if (min > hs)
            rc = (s32)CELL_PAMF_ERROR_INVALID_PAMF;
        else
            hs = min;
    }
    printf("[cellPamf] GetHeaderSize2(addr=0x%X, fileSize=0x%llX, attr=0x%X) -> 0x%X size=0x%llX\n",
           pAddr, (unsigned long long)fileSize, attribute, (u32)rc, (unsigned long long)hs);
    if (rc != CELL_OK)
        return rc;
    if (pSize) vm_write64(pSize, hs);
    return CELL_OK;
}

/* The checks of the file's top level: magic, version, sizes, and the marks,
 * unknown and sequence-info extents lying inside the header. Departure (D57):
 * libpamf goes on to check every stream and EP table entry; those checks are
 * not made here (BACKLOG), so a file broken only inside its tables verifies. */
s32 cellPamfVerify(u32 pAddr, u64 fileSize)
{
    u64 hs = 0;
    s32 rc = pamf_sizes(pAddr, fileSize, &hs, NULL);
    if (rc == CELL_OK) {
        const u32 mo = vm_read32(pAddr + 0x10), ms = vm_read32(pAddr + 0x14);
        const u32 uo = vm_read32(pAddr + 0x18), us = vm_read32(pAddr + 0x1C);
        const u64 seq_end = PAMF_SEQ_INFO + 4u + (u64)vm_read32(pAddr + PAMF_SEQ_INFO);
        if ((mo == 0) != (ms == 0) || (mo && hs < (u64)mo + ms) ||
            (uo == 0) != (us == 0) || (uo && hs < (u64)uo + us) ||
            (u64)uo < (u64)mo + ms ||   /* the unknown block follows the marks (review M-3) */
            seq_end > hs)
            rc = (s32)CELL_PAMF_ERROR_INVALID_PAMF;
    }
    printf("[cellPamf] Verify(addr=0x%X, fileSize=0x%llX) -> 0x%X\n",
           pAddr, (unsigned long long)fileSize, (u32)rc);
    return rc;
}
