/*
 * ps3recomp - cellMusic (cellMusicUtility), the in-game music player: second API
 *
 * The player plays the user's own music over a title. No music library is
 * available to the runtime, so nothing is ever selected or played.
 */

#ifndef PS3RECOMP_CELL_MUSIC_H
#define PS3RECOMP_CELL_MUSIC_H

#include "ps3emu/ps3types.h"
#include "ps3emu/error_codes.h"

#ifdef __cplusplus
extern "C" {
#endif

#define CELL_MUSIC2_CANCELED                1
#define CELL_MUSIC2_ERROR_PARAM             0x8002c102u
#define CELL_MUSIC2_ERROR_BUSY              0x8002c103u
#define CELL_MUSIC2_ERROR_NO_ACTIVE_CONTENT 0x8002c104u
#define CELL_MUSIC2_ERROR_INVALID_CONTEXT   0x8002c106u
#define CELL_MUSIC2_ERROR_GENERIC           0x8002c1ffu

/* Callback events: cb(event, param, userData) */
#define CELL_MUSIC2_EVENT_STATUS_NOTIFICATION          0
#define CELL_MUSIC2_EVENT_INITIALIZE_RESULT            1
#define CELL_MUSIC2_EVENT_FINALIZE_RESULT              2
#define CELL_MUSIC2_EVENT_SELECT_CONTENTS_RESULT       3
#define CELL_MUSIC2_EVENT_SET_PLAYBACK_COMMAND_RESULT  4
#define CELL_MUSIC2_EVENT_SET_VOLUME_RESULT            5
#define CELL_MUSIC2_EVENT_SET_SELECTION_CONTEXT_RESULT 6

#define CELL_MUSIC2_PB_CMD_STOP        0
#define CELL_MUSIC2_PB_CMD_FASTREVERSE 6
#define CELL_MUSIC2_PB_STATUS_STOP     0
#define CELL_MUSIC2_PLAYER_MODE_NORMAL 0

s32 cellMusicInitialize2(s32 mode, s32 spuPriority, void* func, void* userData);
s32 cellMusicFinalize2(void);
s32 cellMusicSetVolume2(void);
s32 cellMusicGetPlaybackStatus2(s32* status);
s32 cellMusicSelectContents2(void);
s32 cellMusicGetSelectionContext2(void* context);
s32 cellMusicSetSelectionContext2(void* context);
s32 cellMusicSetPlaybackCommand2(s32 command, void* param);

#ifdef __cplusplus
}
#endif

#endif /* PS3RECOMP_CELL_MUSIC_H */
