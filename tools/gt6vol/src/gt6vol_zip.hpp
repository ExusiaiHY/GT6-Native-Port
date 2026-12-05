// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace gt6vol {

inline constexpr uint32_t kPs2ZipMagicLE = 0xFFF7EEC5u; // bytes: C5 EE F7 FF

bool ps2zip_is_compressed(const uint8_t* data, size_t len);
uint32_t ps2zip_expanded_size(const uint8_t* data, size_t len);

// Decompress a PS2ZIP blob (8-byte header + raw RFC 1951 deflate stream).
bool ps2zip_decompress(const uint8_t* data, size_t len, std::vector<uint8_t>& out, std::string* err = nullptr);

// Compress raw bytes into a PS2ZIP blob (8-byte header + raw RFC 1951 deflate stream).
// level: 1 (fast) .. 9 (best), default 6.
bool ps2zip_compress(const uint8_t* data, size_t len, std::vector<uint8_t>& out, int level = 6, std::string* err = nullptr);

} // namespace gt6vol
