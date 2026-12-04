/*
 * ps3recomp - process exit-spawn: sys_game_process_exitspawn(2),
 * sceNpDrmProcessExitSpawn(2) and lv2's _sys_process_exit2 (syscall 26)
 *
 * A title ends its process and has the system start another executable (or
 * itself again) in its place, with a new argv and envp. The runtime cannot
 * load an executable by itself: a port that can start one registers a host
 * handler, which replaces the process (for example exec of its own binary).
 * With no handler, or when the handler cannot start the target, the process
 * exits, as it would after a spawn that fails.
 */

#ifndef PS3RECOMP_SYS_GAME_EXITSPAWN_H
#define PS3RECOMP_SYS_GAME_EXITSPAWN_H

#include "ps3emu/ps3types.h"

#ifdef __cplusplus
extern "C" {
#endif

/* The handler gets the target's guest path, its argv (argv[0] is the path,
 * as lv2 builds it) and envp, each NULL-terminated, and the data block (up to
 * 4 KB, data_size 0 for none). It does not return when it starts the target;
 * a return means it could not, and the process then exits with status 0. */
typedef void (*ps3_exitspawn_host_fn)(const char* path, const char* const* argv,
                                      const char* const* envp, const u8* data,
                                      u32 data_size, s32 prio, u64 flags);
void ps3_exitspawn_set_host(ps3_exitspawn_host_fn fn);

/* _sys_process_atexitspawn / _sys_process_at_Exitspawn: the guest functions
 * (OPDs) run before an exit-spawn, the first for the first version's flags,
 * the second for at_Exitspawn's. The first registration of each is kept. */
void ps3_exitspawn_register_atexitspawn(u32 opd);
void ps3_exitspawn_register_at_exitspawn(u32 opd);

/* The calls themselves (guest addresses). They do not return when the
 * target starts; the NP DRM forms answer an error for a bad argument. */
void sys_game_process_exitspawn(const char* path, const char* const* argv, const char* const* envp,
                                u32 data, u32 data_size, s32 prio, u64 flags);
void sys_game_process_exitspawn2(const char* path, const char* const* argv, const char* const* envp,
                                 u32 data, u32 data_size, s32 prio, u64 flags);
s32 sceNpDrmProcessExitSpawn(const u8* klicensee, const char* path, const char* const* argv,
                             const char* const* envp, u32 data, u32 data_size, s32 prio, u64 flags);
s32 sceNpDrmProcessExitSpawn2(const u8* klicensee, const char* path, const char* const* argv,
                              const char* const* envp, u32 data, u32 data_size, s32 prio, u64 flags);

/* lv2 syscall 26: _sys_process_exit2(status, sys_exit2_param* arg, arg_size, arg4). */
void ps3_sys_process_exit2(s32 status, u32 arg, u32 arg_size);

#ifdef __cplusplus
}
#endif

#endif /* PS3RECOMP_SYS_GAME_EXITSPAWN_H */
