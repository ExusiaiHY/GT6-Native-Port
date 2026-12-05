/* SPDX-License-Identifier: GPL-2.0-or-later
 * Pure-C runtime bridge for VirtualGTVol: lets native gt6 / gt6.exe intercept
 * reads to /dev_bdvd/PS3_GAME/USRDIR/GT.VOL AND /dev_hdd0/.../USRDIR/PDIPFS
 * to serve loose-file overrides (PS3_VOL_LOOSE_ROOT) or 100% pure loose-file
 * unpacked boot (PS3_VOL_PURE_LOOSE=1) with on-the-fly GTFS2 encryption and
 * zero 14 GB GT.VOL repacking.
 */
#ifndef GT6VOL_VFS_H
#define GT6VOL_VFS_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Initialize VirtualGTVol if PS3_VOL_LOOSE_ROOT is set in the environment.
 * - `real_vol_host_path`: host path to GT.VOL (may be NULL/missing in pure loose mode).
 * - `real_pdipfs_host_path`: optional host path to HDD PDIPFS directory (may be NULL/missing).
 * Returns 1 if active, 0 if disabled/no overrides, -1 on error. */
int gt6vol_vfs_init_ex(const char* real_vol_host_path, const char* real_pdipfs_host_path);

/* Convenience single-argument init (GT.VOL only, no PDIPFS dir). */
int gt6vol_vfs_init(const char* real_vol_host_path);

/* Shutdown and release virtual GT.VOL / PDIPFS state. */
void gt6vol_vfs_shutdown(void);

/* Returns 1 if VirtualGTVol is currently active. */
int gt6vol_vfs_active(void);

/* Unified virtual-file dispatch for ps3recomp's ppu_fs.cpp:
 * - returns >= 0 virtual handle ID (0 = GT.VOL, 1 = PDIPFS/K/4D, 2 = PDIPFS/K/E9,
 *   100+i = virtual PDIPFS loose file) when intercepted;
 * - returns -1 when NOT intercepted (fall through to real host filesystem);
 * - returns -2 when explicitly hidden (return CELL_FS_ENOENT, e.g. stale PDIPFS_bdmark
 *   for overridden loose entries, or PDIPFS header/TOC during PS3_VOL_PURE_LOOSE=1). */
int      gt6vol_vfs_match_open(const char* guest_path);
uint64_t gt6vol_vfs_handle_size(int handle);
int64_t  gt6vol_vfs_handle_pread(int handle, uint64_t offset, void* dst, size_t len);

/* Legacy single-GT.VOL convenience wrappers (handle 0). */
int      gt6vol_vfs_matches_path(const char* guest_path);
uint64_t gt6vol_vfs_size(void);
int64_t  gt6vol_vfs_pread(uint64_t offset, void* dst, size_t len);

#ifdef __cplusplus
}
#endif

#endif /* GT6VOL_VFS_H */
