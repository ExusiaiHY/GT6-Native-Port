/*
 * ps3recomp - cellMusic (cellMusicUtility), the in-game music player: second API
 *
 * The player plays the user's own music (from the system's music library) over
 * a title, which drives it through the cellMusic*2 calls and hears every result
 * on its callback, cb(event, param, userData), from its next
 * cellSysutilCheckCallback. The runtime has no music library, so the player
 * starts and stops but never has anything to play: a content selection is
 * cancelled (as if the user closed the list), a saved selection context names
 * no music here (INVALID_CONTEXT), a playback command with nothing selected
 * fails, and the status stays STOP. Behaviour and error codes follow RPCS3
 * (cellMusic) with no music chosen.
 */

#include "cellMusic.h"
#include "../system/cellSysutil.h"
#include "../../runtime/ppu/ppu_memory.h"   /* vm_write32: translate + byte-swap */
#include <stdio.h>

static u32 s_func;       /* the title's callback (an OPD), 0: not initialised */
static u32 s_userdata;
/* s_func and s_userdata: guest threads are host threads. */
#ifdef _WIN32
#include <windows.h>
static SRWLOCK s_music_lock = SRWLOCK_INIT;
static void music_lock(void)   { AcquireSRWLockExclusive(&s_music_lock); }
static void music_unlock(void) { ReleaseSRWLockExclusive(&s_music_lock); }
#else
#include <pthread.h>
static pthread_mutex_t s_music_lock = PTHREAD_MUTEX_INITIALIZER;
static void music_lock(void)   { pthread_mutex_lock(&s_music_lock); }
static void music_unlock(void) { pthread_mutex_unlock(&s_music_lock); }
#endif

/* Queue `event` for the title's callback; 0 (nothing queued) when not initialised. */
static int music_event(u32 event, u32 param)
{
    music_lock();
    const u32 func = s_func;
    const u64 args[8] = { event, param, s_userdata, 0, 0, 0, 0, 0 };
    if (func) cellSysutilQueueGuestCallbackArgs(func, args);
    music_unlock();
    return func != 0;
}

/* NID 0xBE50B11E. */
s32 cellMusicInitialize2(s32 mode, s32 spuPriority, void* func, void* userData)
{
    if (mode != CELL_MUSIC2_PLAYER_MODE_NORMAL || !func || spuPriority < 16 || spuPriority > 255)
        return (s32)CELL_MUSIC2_ERROR_PARAM;
    music_lock();
    s_func = (u32)(uintptr_t)func;
    s_userdata = (u32)(uintptr_t)userData;
    music_unlock();
    printf("[cellMusic] Initialize2: no music library; nothing will play\n");
    music_event(CELL_MUSIC2_EVENT_INITIALIZE_RESULT, CELL_OK);
    return CELL_OK;
}

/* NID 0x7BE4DC31. */
s32 cellMusicFinalize2(void)
{
    music_event(CELL_MUSIC2_EVENT_FINALIZE_RESULT, CELL_OK);
    music_lock();
    s_func = 0;
    s_userdata = 0;
    music_unlock();
    return CELL_OK;
}

/* cellMusicSetVolume2(float level): the level is in f1, which this generic
 * handler does not read; nothing plays, so there is no volume to set (RPCS3
 * keeps the level; recorded as a departure). NID 0x4014C246. */
s32 cellMusicSetVolume2(void)
{
    if (!music_event(CELL_MUSIC2_EVENT_SET_VOLUME_RESULT, CELL_OK)) return (s32)CELL_MUSIC2_ERROR_GENERIC;
    return CELL_OK;
}

/* NID 0x648B7611. */
s32 cellMusicGetPlaybackStatus2(s32* status)
{
    if (!status) return (s32)CELL_MUSIC2_ERROR_PARAM;
    vm_write32((u32)(uintptr_t)status, CELL_MUSIC2_PB_STATUS_STOP);
    return CELL_OK;
}

/* The selection list has nothing in it: the user's answer is "cancel". NID 0xAD04CDDD. */
s32 cellMusicSelectContents2(void)
{
    if (!music_event(CELL_MUSIC2_EVENT_SELECT_CONTENTS_RESULT, CELL_MUSIC2_CANCELED))
        return (s32)CELL_MUSIC2_ERROR_GENERIC;
    return CELL_OK;
}

/* NID 0x8793EF97. */
s32 cellMusicGetSelectionContext2(void* context)
{
    if (!context) return (s32)CELL_MUSIC2_ERROR_PARAM;
    return (s32)CELL_MUSIC2_ERROR_NO_ACTIVE_CONTENT;   /* nothing has been selected */
}

/* A context the title saved earlier names music this library does not have. NID 0x2BDC5D6B. */
s32 cellMusicSetSelectionContext2(void* context)
{
    if (!context) return (s32)CELL_MUSIC2_ERROR_PARAM;
    if (!music_event(CELL_MUSIC2_EVENT_SET_SELECTION_CONTEXT_RESULT, CELL_MUSIC2_ERROR_INVALID_CONTEXT))
        return (s32)CELL_MUSIC2_ERROR_GENERIC;
    return CELL_OK;
}

/* STOP..FASTREVERSE; with nothing selected the command fails, now and in its result event. NID 0x98947A6E. */
s32 cellMusicSetPlaybackCommand2(s32 command, void* param)
{
    (void)param;
    if (command < CELL_MUSIC2_PB_CMD_STOP || command > CELL_MUSIC2_PB_CMD_FASTREVERSE)
        return (s32)CELL_MUSIC2_ERROR_PARAM;
    music_event(CELL_MUSIC2_EVENT_SET_PLAYBACK_COMMAND_RESULT, CELL_MUSIC2_ERROR_GENERIC);
    return (s32)CELL_MUSIC2_ERROR_GENERIC;
}
