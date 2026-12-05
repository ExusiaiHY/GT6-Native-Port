# GT6 `GT.VOL` & `PDIPFS` Pure C++20 Toolchain (`gt6vol`) + Native Loose-File VFS

`tools/gt6vol/` is a 100% original, zero-dependency C++20 library (`gt6vol_lib`), CLI (`gt6vol`), and runtime virtual filesystem (`VirtualGTVol`) for Gran Turismo 6's `GTFS2` (`GT.VOL` / `PDIPFS`) archive format.

> **Copyright Note**: No copyrighted `GT.VOL`, `PDIPFS`, `EMAIN.SELF`, or game assets are distributed in this repository. Use `gt6vol` locally with your own legally dumped GT6 disc/update files.

---

## Architecture Overview

| Component | Source Files | Purpose |
|---|---|---|
| **GTFS2 Crypto & PDIPFS Scrambler** | `gt6vol_crypto.{hpp,cpp}` | MSB-first CRC-32 (`0x04C11DB7`), `gf2_step_inv`, O(1)-seekable 4-prime-period `(17,19,23,29)` 64-bit word-loop XOR stream cipher, CBC-XOR header scrambler, bidirectional 5-tier LFSR + base-36 PDIPFS path scrambler (`1 <-> K/4D`, `11 <-> K/E9`). |
| **PS2ZIP Compression** | `gt6vol_zip.{hpp,cpp}` | `0xFFF7EEC5` + `-exp_size` + raw RFC 1951 deflate. Automatically links `ZLIB::ZLIB` when available and falls back to a built-in pure C++20 RFC 1951 raw inflate + LZ77 fixed-Huffman raw deflate engine when ZLIB is absent (e.g. out-of-the-box Windows `clang-cl` builds). |
| **GTFS2 TOC & B-Tree Engine** | `gt6vol_toc.{hpp,cpp}` | Full 64-bit prefix-varint codec, 12-bit packed page slots, sequential leaf parser, multi-level B-Tree serializer (arbitrary depth 0/1/2+ with GT6 separator & sentinel rules), and O(log N) `Toc::btree_lookup` verifier. |
| **Archive Reader/Writer** | `gt6vol_archive.{hpp,cpp}` | Cross-platform 64-bit `pread` / Win32 `OVERLAPPED ReadFile`, multi-threaded extraction, standalone `build_vol_from_dir` with FNV-1a content deduplication, streaming zero-recompression `patch_vol`, and incremental `pack_pdipfs` (with `PDIPFS_bdmark` cleanup). |
| **Native Engine Loose-File VFS** | `gt6vol_vfs.{h,cpp}` + `ppu_fs.cpp` + `port/main.cpp` | Runtime `VirtualGTVol` intercepting `/dev_bdvd/PS3_GAME/USRDIR/GT.VOL` and `/dev_hdd0/.../USRDIR/PDIPFS` inside `gt6` / `gt6.exe` for instant loose-file overlays or 100% unpacked loose-file boot with on-the-fly O(1) stream encryption and zero 14 GB repacking. |

---

## Building `gt6vol`

### macOS / Linux
```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j8 --target gt6vol gt6vol_tests gt6vol_builtin_zip_tests
ctest --test-dir build -R gt6vol --output-on-failure
```

### Windows (x86-64 `clang-cl`, zero external libraries required)
`scripts\win_build.ps1` automatically builds both `gt6.exe` and `gt6vol.exe`:
```powershell
powershell -ExecutionPolicy Bypass -File .\scripts\win_build.ps1
```
Standalone build of just `gt6vol.exe`:
```powershell
cmake -G Ninja -S . -B build-vol -DCMAKE_BUILD_TYPE=Release -DCMAKE_C_COMPILER=clang-cl -DCMAKE_CXX_COMPILER=clang-cl
cmake --build build-vol --target gt6vol gt6vol_tests gt6vol_builtin_zip_tests
ctest --test-dir build-vol -R gt6vol --output-on-failure
```

---

## `gt6vol` CLI Commands

```bash
# 1. Inspect GT.VOL (14.35 GiB) or a PDIPFS directory
gt6vol info /path/to/GT.VOL
gt6vol info /path/to/PDIPFS

# 2. List virtual files (with optional substring filter or JSON output)
gt6vol list /path/to/GT.VOL --filter car/0001/0001
gt6vol list /path/to/GT.VOL --filter VER_INFO --json

# 3. Extract a single file (or write to stdout with '-')
gt6vol extract-file /path/to/GT.VOL VER_INFO -
gt6vol extract-file /path/to/GT.VOL car/0001/0001/hq/body ./body.mdl3

# 4. Parallel extraction of all or filtered files
gt6vol extract /path/to/GT.VOL ./unpacked --filter car/0001/ --threads 8
gt6vol extract /path/to/GT.VOL ./unpacked_full --threads 8

# 5. Cryptographic + B-Tree O(log N) + PS2ZIP verification
gt6vol verify /path/to/GT.VOL --sample 200
gt6vol verify /path/to/GT.VOL --all

# 6. Build a standalone GT.VOL from a directory of loose files
gt6vol pack-vol ./unpacked_dir ./GT_custom.VOL

# 7. Patch an existing GT.VOL (streams unchanged payloads with zero recompression)
gt6vol patch-vol ./GT.VOL ./my_mods ./GT_patched.VOL

# 8. Build / incrementally update a PDIPFS directory (+ cleans stale PDIPFS_bdmark)
gt6vol pack-pdipfs ./GT.VOL ./my_mods ./dev_hdd0/game/BCAS25018/USRDIR/PDIPFS

# 9. Bidirectional PDIPFS scrambled path lookup
gt6vol path-id 1          # -> K/4D (VolHeader)
gt6vol path-id 11         # -> K/E9 (TOC)
gt6vol path-id K/E9       # -> 11
```

---

## Running `gt6` / `gt6.exe` with Native Loose-File VFS (`VirtualGTVol`)

No need to repack a 14 GB `GT.VOL` every time you edit a car model, track, shader, or database file!

### Mode 1: Loose-File Overlay on Top of Real `GT.VOL` / `PDIPFS` (Recommended for Modding & Dev)
Put only the files you want to add or replace inside a directory (mirroring internal GT.VOL paths such as `VER_INFO`, `car/0001/0001/hq/body`, `crs/...`):

- **macOS / Linux**:
  ```bash
  PS3_VOL_LOOSE_ROOT=/path/to/my_loose_mods ./gt6 /path/to/EMAIN.SELF.elf
  ```
- **Windows (PowerShell)**:
  ```powershell
  .\scripts\win_play.ps1 -LooseRoot D:\gt6_mods
  ```

At startup, `gt6` synthesizes an updated in-memory GTFS2 header + B-Tree TOC, passes all untouched sectors straight through to your real `GT.VOL` / `PDIPFS` at native disk speed, and encrypts loose files on the fly with O(1) seekable `StreamCipher`.

### Mode 2: 100% Pure Loose-File Boot (No `GT.VOL` Required at Runtime)
If you have fully unpacked `GT.VOL` into a directory (via `gt6vol extract GT.VOL ./unpacked_full`):

- **macOS / Linux**:
  ```bash
  PS3_VOL_LOOSE_ROOT=/path/to/unpacked_full PS3_VOL_PURE_LOOSE=1 ./gt6 /path/to/EMAIN.SELF.elf
  ```
- **Windows (PowerShell)**:
  ```powershell
  .\scripts\win_play.ps1 -LooseRoot D:\gt6_unpacked -PureLoose
  ```

`gt6` boots directly from the unpacked loose directory tree without requiring `GT.VOL` on disk at all.
