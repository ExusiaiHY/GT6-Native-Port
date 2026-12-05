// SPDX-License-Identifier: GPL-2.0-or-later
#include "gt6vol_crypto.hpp"

#include <cstring>

namespace gt6vol {
namespace {

constexpr std::array<uint32_t, 256> make_crc32_msb_table() {
    std::array<uint32_t, 256> tbl{};
    for (uint32_t i = 0; i < 256; ++i) {
        uint32_t c = i << 24;
        for (int b = 0; b < 8; ++b) {
            c = (c & 0x80000000u) ? ((c << 1) ^ 0x04C11DB7u) : (c << 1);
        }
        tbl[i] = c;
    }
    return tbl;
}

constexpr auto kCrcTbl = make_crc32_msb_table();

constexpr char kPdipfsAlphabet[37] = "K59W4S6H7DOVJPERUQMT8BAIC2YLG30Z1FNX";

uint32_t lfsr_scramble(uint32_t poly, uint32_t bits, uint32_t val) {
    const uint32_t mask = (bits >= 32u) ? 0u : (1u << bits);
    for (uint32_t i = 0; i < bits; ++i) {
        val <<= 1;
        if (val & mask) {
            val ^= poly;
        }
    }
    return val;
}

uint32_t lfsr_unscramble(uint32_t poly, uint32_t bits, uint32_t val) {
    // Inverse of `val <<= 1; if (val & (1<<bits)) val ^= poly;` (poly has bit 0 == 1 and bit `bits` == 1).
    for (uint32_t i = 0; i < bits; ++i) {
        if (val & 1u) {
            val ^= poly;
        }
        val >>= 1;
    }
    return val;
}

template <size_t Period>
void build_cycle(std::array<uint8_t, Period * 2>& dst, uint32_t key_word) {
    uint32_t v = key_word & ((1u << Period) - 1u);
    for (size_t i = 0; i < Period; ++i) {
        uint8_t b = static_cast<uint8_t>(v & 0xFFu);
        dst[i] = b;
        dst[i + Period] = b;
        v = (v >> 8) | ((v & 0xFFu) << (Period - 8));
    }
}

} // namespace

uint32_t crc32_msb(const uint8_t* data, size_t len, uint32_t init) {
    uint32_t c = init;
    for (size_t i = 0; i < len; ++i) {
        c = (c << 8) ^ kCrcTbl[((c >> 24) ^ data[i]) & 0xFFu];
    }
    return c;
}

uint32_t crc32_msb(std::string_view s, uint32_t init) {
    return crc32_msb(reinterpret_cast<const uint8_t*>(s.data()), s.size(), init);
}

uint32_t crc32_u32_inv(uint32_t value) {
    uint8_t be[4] = {
        static_cast<uint8_t>((value >> 24) & 0xFFu),
        static_cast<uint8_t>((value >> 16) & 0xFFu),
        static_cast<uint8_t>((value >> 8) & 0xFFu),
        static_cast<uint8_t>(value & 0xFFu),
    };
    return ~crc32_msb(be, 4, 0);
}

uint32_t gf2_step_inv(uint32_t v, uint32_t poly) {
    for (int i = 0; i < 32; ++i) {
        const bool top = (v & 0x80000000u) != 0;
        v <<= 1;
        if (top) v ^= poly;
    }
    return ~v;
}

StreamCipher::StreamCipher(const VolKeyset& keyset, uint32_t seed) {
    const uint32_t magic_crc = ~crc32_msb(std::string_view(keyset.magic), 0);
    const uint32_t k0 = gf2_step_inv(magic_crc ^ seed, keyset.keys[0]);
    const uint32_t k1 = gf2_step_inv(k0, keyset.keys[1]);
    const uint32_t k2 = gf2_step_inv(k1, keyset.keys[2]);
    const uint32_t k3 = gf2_step_inv(k2, keyset.keys[3]);
    build_cycle<17>(c0_, k0);
    build_cycle<19>(c1_, k1);
    build_cycle<23>(c2_, k2);
    build_cycle<29>(c3_, k3);
}

void StreamCipher::apply(const uint8_t* in, uint8_t* out, size_t len, uint64_t stream_offset) const {
    if (len == 0) return;

    size_t i0 = static_cast<size_t>(stream_offset % 17u);
    size_t i1 = static_cast<size_t>(stream_offset % 19u);
    size_t i2 = static_cast<size_t>(stream_offset % 23u);
    size_t i3 = static_cast<size_t>(stream_offset % 29u);

    size_t pos = 0;
    // Fast 8-byte word path using doubled cyclic tables (zero boundary checks per byte).
    while (pos + 8 <= len) {
        uint64_t v, m0, m1, m2, m3;
        std::memcpy(&v,  in + pos, 8);
        std::memcpy(&m0, c0_.data() + i0, 8);
        std::memcpy(&m1, c1_.data() + i1, 8);
        std::memcpy(&m2, c2_.data() + i2, 8);
        std::memcpy(&m3, c3_.data() + i3, 8);
        v ^= m0 ^ m1 ^ m2 ^ m3;
        std::memcpy(out + pos, &v, 8);

        pos += 8;
        i0 += 8; if (i0 >= 17) i0 -= 17;
        i1 += 8; if (i1 >= 19) i1 -= 19;
        i2 += 8; if (i2 >= 23) i2 -= 23;
        i3 += 8; if (i3 >= 29) i3 -= 29;
    }

    while (pos < len) {
        out[pos] = static_cast<uint8_t>(in[pos] ^ c0_[i0] ^ c1_[i1] ^ c2_[i2] ^ c3_[i3]);
        ++pos;
        if (++i0 == 17) i0 = 0;
        if (++i1 == 19) i1 = 0;
        if (++i2 == 23) i2 = 0;
        if (++i3 == 29) i3 = 0;
    }
}

void header_unscramble_words(uint32_t words[40]) {
    uint32_t prev = words[0];
    for (int i = 1; i < 40; ++i) {
        const uint32_t orig = words[i];
        words[i] = orig ^ crc32_u32_inv(prev);
        prev = orig;
    }
}

void header_scramble_words(uint32_t words[40]) {
    uint32_t prev = words[0];
    for (int i = 1; i < 40; ++i) {
        words[i] = words[i] ^ crc32_u32_inv(prev);
        prev = words[i];
    }
}

struct PdipfsTier {
    char prefix;
    uint32_t base;
    uint32_t count;
    uint32_t poly;
    uint32_t bits;
    uint32_t nchars;
};

static constexpr PdipfsTier kTiers[5] = {
    {'K', 0u,                              1024u,      0x00000499u, 10u, 2u},
    {'5', 1024u,                           32768u,     0x00008891u, 15u, 3u},
    {'9', 1024u + 32768u,                  1048576u,   0x00111889u, 20u, 4u},
    {'W', 1024u + 32768u + 1048576u,       33554432u,  0x02242211u, 25u, 5u},
    {'4', 1024u + 32768u + 1048576u + 33554432u, 0x80000000u, 0x88891111u, 31u, 6u},
};

std::string pdipfs_entry_to_path(uint32_t entry_index) {
    const PdipfsTier* tier = &kTiers[4];
    for (int t = 0; t < 4; ++t) {
        if (entry_index - kTiers[t].base < kTiers[t].count) {
            tier = &kTiers[t];
            break;
        }
    }
    const uint32_t local = entry_index - tier->base;
    uint32_t x = lfsr_scramble(tier->poly, tier->bits, local);

    char digits[8]{};
    for (uint32_t i = 0; i < tier->nchars; ++i) {
        digits[i] = kPdipfsAlphabet[x % 36u];
        x /= 36u;
    }

    // Format with '/' separators matching GT6's path generator:
    // 2 chars -> "K/XY", 3 chars -> "5A/BC", 4 chars -> "9/AB/CD", etc.
    std::string out;
    out.reserve(tier->nchars + 4);
    out.push_back(tier->prefix);
    int i = static_cast<int>(tier->nchars);
    if ((tier->nchars & 1u) == 0u) {
        out.push_back('/');
        out.push_back(digits[i - 1]);
        i -= 2;
        while (i >= 0) {
            out.push_back(digits[i]);
            if (i == 0) break;
            out.push_back('/');
            out.push_back(digits[i - 1]);
            i -= 2;
        }
    } else {
        i -= 1;
        for (;;) {
            out.push_back(digits[i]);
            if (i == 0) break;
            out.push_back('/');
            out.push_back(digits[i - 1]);
            i -= 2;
        }
    }
    return out;
}

std::optional<uint32_t> pdipfs_path_to_entry(std::string_view rel_path) {
    // Strip leading/interior slashes and normalize ASCII letters to uppercase.
    std::string compact;
    compact.reserve(8);
    for (char ch : rel_path) {
        if (ch == '/' || ch == '\\') continue;
        if (ch >= 'a' && ch <= 'z') ch = static_cast<char>(ch - 'a' + 'A');
        compact.push_back(ch);
    }
    if (compact.size() < 3 || compact.size() > 7) return std::nullopt;

    const PdipfsTier* tier = nullptr;
    for (const auto& t : kTiers) {
        if (t.prefix == compact[0] && compact.size() == t.nchars + 1) {
            tier = &t;
            break;
        }
    }
    if (!tier) return std::nullopt;

    uint64_t val = 0;
    for (size_t i = 1; i < compact.size(); ++i) {
        const char* p = std::strchr(kPdipfsAlphabet, compact[i]);
        if (!p) return std::nullopt;
        val = val * 36u + static_cast<uint64_t>(p - kPdipfsAlphabet);
    }
    if (val >= (1ull << tier->bits)) return std::nullopt;

    const uint32_t local = lfsr_unscramble(tier->poly, tier->bits, static_cast<uint32_t>(val));
    if (local >= tier->count) return std::nullopt;
    return tier->base + local;
}

} // namespace gt6vol
