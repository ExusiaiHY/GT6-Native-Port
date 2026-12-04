/*
 * ps3recomp - cellDmux HLE
 *
 * AV stream demultiplexer. Splits multiplexed PAMF streams into
 * individual elementary streams (ES) for feeding to cellVdec/cellAdec.
 *
 * Every entry point takes the SDK's guest ABI: pointers are guest EAs,
 * handles are guest addresses inside the memory the title gave the demuxer,
 * callbacks are guest OPDs called through g_ps3_guest_caller.
 */

#ifndef PS3RECOMP_CELL_DMUX_H
#define PS3RECOMP_CELL_DMUX_H

#include "ps3emu/ps3types.h"
#include "ps3emu/error_codes.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---------------------------------------------------------------------------
 * Error codes
 * -----------------------------------------------------------------------*/
#define CELL_DMUX_ERROR_ARG            0x80610201
#define CELL_DMUX_ERROR_SEQ            0x80610202
#define CELL_DMUX_ERROR_BUSY           0x80610203
#define CELL_DMUX_ERROR_EMPTY          0x80610204
#define CELL_DMUX_ERROR_FATAL          0x80610205

/* Demux message types (CellDmuxMsg.msgType) */
#define CELL_DMUX_MSG_TYPE_DEMUX_DONE      0
#define CELL_DMUX_MSG_TYPE_FATAL_ERR       1
#define CELL_DMUX_MSG_TYPE_PROG_END_CODE   2

/* ES message types (CellDmuxEsMsg.msgType) */
#define CELL_DMUX_ES_MSG_TYPE_AU_FOUND     0
#define CELL_DMUX_ES_MSG_TYPE_FLUSH_DONE   1

typedef u32 CellDmuxHandle;
typedef u32 CellDmuxEsHandle;

/* Guest layouts (big-endian), as the SDK defines them:
 *   CellDmuxType        { s32 streamType; s32 reserved[2]; }      (PAMF = 1)
 *   CellDmuxCb/EsCb     { u32 cbFunc (OPD); u32 cbArg; }
 *   CellDmuxMsg/EsMsg   { s32 msgType; pad; u64 supplementalInfo; } (0x10)
 *   CellDmuxAttr        { u32 memSize; u32 demuxerVerUpper; u32 demuxerVerLower; }
 *   CellDmuxEsAttr      { u32 memSize; }
 *   CellDmuxEsResource  { u32 memAddr; u32 memSize; }
 *   CellCodecEsFilterId { u32 filterIdMajor; u32 filterIdMinor;
 *                         u32 supplementalInfo1; u32 supplementalInfo2; }
 *   CellDmuxAuInfo(Ex)  { u32 auAddr; u32 auSize; u32 auMaxSize; b8 isRap;
 *                         u64 userData (+0x10); u32 pts[2] (+0x18);
 *                         u32 dts[2] (+0x20); }                    (0x28) */

/* Demuxer lifecycle. Without PS3_DMUX_PAMF=1 the open calls answer
 * CELL_DMUX_ERROR_FATAL after the SDK's argument checks (D57, D104). */
s32 cellDmuxQueryAttr(u32 demuxerType, u32 demuxerAttr);
s32 cellDmuxQueryAttr2(u32 demuxerType2, u32 demuxerAttr);
s32 cellDmuxOpen(u32 demuxerType, u32 demuxerResource, u32 demuxerCb, u32 demuxerHandle);
s32 cellDmuxOpenEx(u32 demuxerType, u32 demuxerResourceEx, u32 demuxerCb, u32 demuxerHandle);
s32 cellDmuxOpen2(u32 demuxerType2, u32 demuxerResource2, u32 demuxerCb, u32 demuxerHandle);
s32 cellDmuxClose(u32 demuxerHandle);

/* Data feeding */
s32 cellDmuxSetStream(u32 demuxerHandle, u32 streamAddress, u32 streamSize,
                      u32 discontinuity, u64 userData);
s32 cellDmuxResetStream(u32 demuxerHandle);
s32 cellDmuxResetStreamAndWaitDone(u32 demuxerHandle);

/* ES management */
s32 cellDmuxQueryEsAttr(u32 demuxerType, u32 esFilterId, u32 esSpecificInfo, u32 esAttr);
s32 cellDmuxQueryEsAttr2(u32 demuxerType2, u32 esFilterId, u32 esSpecificInfo, u32 esAttr);
s32 cellDmuxEnableEs(u32 demuxerHandle, u32 esFilterId, u32 esResourceInfo,
                     u32 esCb, u32 esSpecificInfo, u32 esHandle);
s32 cellDmuxDisableEs(u32 esHandle);
s32 cellDmuxResetEs(u32 esHandle);

/* AU retrieval */
s32 cellDmuxGetAu(u32 esHandle, u32 auInfo, u32 auSpecificInfo);
s32 cellDmuxPeekAu(u32 esHandle, u32 auInfo, u32 auSpecificInfo);
s32 cellDmuxGetAuEx(u32 esHandle, u32 auInfoEx, u32 auSpecificInfo);
s32 cellDmuxPeekAuEx(u32 esHandle, u32 auInfoEx, u32 auSpecificInfo);
s32 cellDmuxReleaseAu(u32 esHandle);
s32 cellDmuxFlushEs(u32 esHandle);

#ifdef __cplusplus
}
#endif

#endif /* PS3RECOMP_CELL_DMUX_H */
