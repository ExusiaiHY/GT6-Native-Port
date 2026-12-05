#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""
Pack macOS-cached RMSL shader files (gt6-tree/shader-cache/*/msl/*.msl) into a single
compact, O(log N) binary-searchable zlib-compressed MSLP archive (`gt6_msl_pack.bin`)
for zero-dependency, zero-stutter shading on iOS / iPadOS (and macOS).
"""
import argparse
import glob
import os
import struct
import sys
import zlib

RMSL_MAGIC = 0x4C534D52
MSLP_MAGIC = 0x504C534D
MSLP_VERSION = 1


def fnv1a_64(data: bytes) -> int:
    h = 0xCBF29CE484222325
    for b in data:
        h ^= b
        h = (h * 0x100000001B3) & 0xFFFFFFFFFFFFFFFF
    return h


def pack_msl_dir(cache_root: str, out_path: str, level: int = 6) -> None:
    pattern = os.path.join(cache_root, "**", "*.msl")
    files = sorted(glob.glob(pattern, recursive=True))
    if not files:
        raise SystemExit(f"No .msl files found under {cache_root}")

    entries = {}  # key_bytes -> (hash, msl_bytes)
    skipped = 0
    for path in files:
        with open(path, "rb") as f:
            raw = f.read()
        if len(raw) < 64:
            skipped += 1
            continue
        hdr = struct.unpack("<16I", raw[:64])
        if hdr[0] != RMSL_MAGIC or hdr[1] != 1:
            skipped += 1
            continue
        klen, mlen = hdr[14], hdr[15]
        if 64 + klen + mlen > len(raw) or klen == 0 or mlen == 0:
            skipped += 1
            continue
        key = raw[64 : 64 + klen]
        msl = raw[64 + klen : 64 + klen + mlen]
        entries[key] = (fnv1a_64(key), msl)

    if not entries:
        raise SystemExit("No valid RMSL entries found.")

    sorted_items = sorted(entries.items(), key=lambda kv: (kv[1][0], kv[0]))
    count = len(sorted_items)
    header_sz = 16
    index_sz = count * 28
    data_offset = header_sz + index_sz

    index_buf = bytearray()
    data_buf = bytearray()
    raw_total = 0

    for key, (h, msl) in sorted_items:
        payload = key + msl
        raw_total += len(payload)
        comp = zlib.compress(payload, level=level)
        if len(comp) < len(payload):
            stored = comp
            comp_sz = len(comp)
        else:
            stored = payload
            comp_sz = 0
        index_buf += struct.pack("<QQIII", h, data_offset + len(data_buf), comp_sz, len(key), len(msl))
        data_buf += stored

    os.makedirs(os.path.dirname(os.path.abspath(out_path)), exist_ok=True)
    with open(out_path, "wb") as f:
        f.write(struct.pack("<4I", MSLP_MAGIC, MSLP_VERSION, count, 0))
        f.write(index_buf)
        f.write(data_buf)

    final_sz = os.path.getsize(out_path)
    ratio = (final_sz / raw_total * 100.0) if raw_total else 0.0
    print(
        f"[pack_msl_cache] Packed {count} unique shaders ({skipped} skipped): "
        f"{raw_total / (1024*1024):.2f} MiB -> {final_sz / (1024*1024):.2f} MiB ({ratio:.1f}%) -> {out_path}"
    )


def main() -> None:
    ap = argparse.ArgumentParser(description="Pack cached RMSL shaders into a single MSLP pack for iOS/macOS.")
    ap.add_argument("cache_root", help="Directory containing cached .msl files (e.g. gt6-tree/shader-cache)")
    ap.add_argument("out_file", help="Output MSLP pack path (e.g. gt6-tree/shader-cache/gt6_msl_pack.bin)")
    ap.add_argument("--level", type=int, default=6, help="zlib compression level 1..9 (default: 6)")
    args = ap.parse_args()
    pack_msl_dir(args.cache_root, args.out_file, level=args.level)


if __name__ == "__main__":
    main()
