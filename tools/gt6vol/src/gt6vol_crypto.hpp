// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace gt6vol {

struct VolKeyset {
    const char* name;
    const char* magic;
    std::array<uint32_t, 4> keys;
};

// Built-in GT6 (GTFS2) keyset extracted from the game executable.
inline constexpr VolKeyset kKeysetGT6 = {
    "GT6",
    "PISCINAS-323419048",
    {0xAA1B6A59u, 0xE70B6FB3u, 0x62DC6095u, 0x6A594A25u},
};

inline constexpr VolKeyset kKeysetDefault = {
    "PFS_DEFAULT",
    "PDIPFSDEFAULT",
    {0x04C11DB7u, 0x04C11DB7u, 0x04C11DB7u, 0x04C11DB7u},
};

// MSB-first IEEE CRC-32 (polynomial 0x04C11DB7, no reflection).
uint32_t crc32_msb(const uint8_t* data, size_t len, uint32_t init = 0);
uint32_t crc32_msb(std::string_view s, uint32_t init = 0);
uint32_t crc32_u32_inv(uint32_t value);

// 32-round GF(2) CRC step followed by bitwise inversion.
uint32_t gf2_step_inv(uint32_t v, uint32_t poly);

// Symmetric, O(1)-seekable GTFS2 4-prime-period (17, 19, 23, 29 bytes) XOR stream cipher.
// Identical operation for both encryption and decryption.
class StreamCipher {
public:
    StreamCipher() = default;
    StreamCipher(const VolKeyset& keyset, uint32_t seed);

    // Apply XOR keystream starting at `stream_offset` (arbitrary 64-bit byte offset).
    // `in` and `out` may alias (in-place supported).
    void apply(const uint8_t* in, uint8_t* out, size_t len, uint64_t stream_offset = 0) const;

    void apply_inplace(uint8_t* buf, size_t len, uint64_t stream_offset = 0) const {
        apply(buf, buf, len, stream_offset);
    }

private:
    // Each cyclic table is duplicated so 8-byte unaligned loads never wrap mid-word.
    std::array<uint8_t, 17 * 2> c0_{};
    std::array<uint8_t, 19 * 2> c1_{};
    std::array<uint8_t, 23 * 2> c2_{};
    std::array<uint8_t, 29 * 2> c3_{};
};

// Unscramble (decrypt) / scramble (encrypt) the 40 big-endian u32 words of a 0xA0-byte GTFS2 header.
void header_unscramble_words(uint32_t words[40]);
void header_scramble_words(uint32_t words[40]);

// PDIPFS path scrambler: maps entry_index <-> relative path (e.g. 1 -> "K/4D", 11 -> "K/E9").
std::string pdipfs_entry_to_path(uint32_t entry_index);
std::optional<uint32_t> pdipfs_path_to_entry(std::string_view rel_path);

} // namespace gt6vol
