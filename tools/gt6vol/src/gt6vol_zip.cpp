// SPDX-License-Identifier: GPL-2.0-or-later
#include "gt6vol_zip.hpp"

#include <algorithm>
#include <array>
#include <cstring>

#if defined(GT6VOL_HAVE_ZLIB)
#include <zlib.h>
#endif

namespace gt6vol {
namespace {

uint32_t read_le32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

void write_le32(uint8_t* p, uint32_t v) {
    p[0] = static_cast<uint8_t>(v & 0xFFu);
    p[1] = static_cast<uint8_t>((v >> 8) & 0xFFu);
    p[2] = static_cast<uint8_t>((v >> 16) & 0xFFu);
    p[3] = static_cast<uint8_t>((v >> 24) & 0xFFu);
}

#if !defined(GT6VOL_HAVE_ZLIB)
// ---------------------------------------------------------------------------
// Zero-dependency pure C++20 RFC 1951 raw-inflate & raw-deflate fallback
// (ensures Windows clang-cl builds require ZERO external zlib installation).
// ---------------------------------------------------------------------------
struct BitReader {
    const uint8_t* data;
    size_t len;
    size_t pos = 0;
    uint32_t bitbuf = 0;
    int bitcnt = 0;

    bool ensure(int n) {
        while (bitcnt < n) {
            if (pos >= len) return false;
            bitbuf |= static_cast<uint32_t>(data[pos++]) << bitcnt;
            bitcnt += 8;
        }
        return true;
    }
    bool read_bits(int n, uint32_t& out) {
        if (n == 0) { out = 0; return true; }
        if (!ensure(n)) return false;
        out = bitbuf & ((1u << n) - 1u);
        bitbuf >>= n;
        bitcnt -= n;
        return true;
    }
    void align_byte() {
        const int drop = bitcnt & 7;
        bitbuf >>= drop;
        bitcnt -= drop;
    }
    bool read_aligned_bytes(uint8_t* dst, size_t n) {
        align_byte();
        size_t i = 0;
        while (bitcnt >= 8 && i < n) {
            dst[i++] = static_cast<uint8_t>(bitbuf & 0xFFu);
            bitbuf >>= 8;
            bitcnt -= 8;
        }
        if (pos + (n - i) > len) return false;
        if (n > i) {
            std::memcpy(dst + i, data + pos, n - i);
            pos += (n - i);
        }
        return true;
    }
};

struct HuffTable {
    static constexpr int kMaxBits = 15;
    std::array<int, kMaxBits + 1> count{};
    std::array<uint16_t, 320> symbols{};

    bool build(const uint8_t* lengths, int n) {
        count.fill(0);
        for (int i = 0; i < n; ++i) {
            if (lengths[i] > kMaxBits) return false;
            if (lengths[i]) count[lengths[i]]++;
        }
        int left = 1;
        for (int len = 1; len <= kMaxBits; ++len) {
            left <<= 1;
            left -= count[len];
            if (left < 0) return false;
        }
        std::array<int, kMaxBits + 1> offs{};
        for (int len = 1; len < kMaxBits; ++len) offs[len + 1] = offs[len] + count[len];
        for (int sym = 0; sym < n; ++sym) {
            if (lengths[sym]) symbols[offs[lengths[sym]]++] = static_cast<uint16_t>(sym);
        }
        return true;
    }

    bool decode(BitReader& br, uint16_t& sym) const {
        int code = 0, first = 0, index = 0;
        for (int len = 1; len <= kMaxBits; ++len) {
            uint32_t bit = 0;
            if (!br.read_bits(1, bit)) return false;
            code |= static_cast<int>(bit);
            const int cnt = count[len];
            if (code - cnt < first) {
                sym = symbols[index + (code - first)];
                return true;
            }
            index += cnt;
            first = (first + cnt) << 1;
            code <<= 1;
        }
        return false;
    }
};

bool raw_inflate(const uint8_t* src, size_t src_len, std::vector<uint8_t>& out, size_t expected_size, std::string* err) {
    static constexpr uint16_t kLenBase[29] = {
        3,4,5,6,7,8,9,10,11,13,15,17,19,23,27,31,35,43,51,59,67,83,99,115,131,163,195,227,258
    };
    static constexpr uint8_t kLenExtra[29] = {
        0,0,0,0,0,0,0,0,1,1,1,1,2,2,2,2,3,3,3,3,4,4,4,4,5,5,5,5,0
    };
    static constexpr uint16_t kDistBase[30] = {
        1,2,3,4,5,7,9,13,17,25,33,49,65,97,129,193,257,385,513,769,
        1025,1537,2049,3073,4097,6145,8193,12289,16385,24577
    };
    static constexpr uint8_t kDistExtra[30] = {
        0,0,0,0,1,1,2,2,3,3,4,4,5,5,6,6,7,7,8,8,9,9,10,10,11,11,12,12,13,13
    };
    static constexpr uint8_t kClOrder[19] = {
        16,17,18,0,8,7,9,6,10,5,11,4,12,3,13,2,14,1,15
    };

    out.clear();
    out.reserve(expected_size);
    BitReader br{src, src_len};

    uint32_t bfinal = 0;
    do {
        uint32_t btype = 0;
        if (!br.read_bits(1, bfinal) || !br.read_bits(2, btype)) {
            if (err) *err = "raw_inflate: truncated block header";
            return false;
        }
        if (btype == 0) {
            uint8_t hdr[4];
            if (!br.read_aligned_bytes(hdr, 4)) {
                if (err) *err = "raw_inflate: truncated stored block";
                return false;
            }
            const uint16_t len = static_cast<uint16_t>(hdr[0] | (hdr[1] << 8));
            const uint16_t nlen = static_cast<uint16_t>(hdr[2] | (hdr[3] << 8));
            if (static_cast<uint16_t>(~len) != nlen) {
                if (err) *err = "raw_inflate: stored block length mismatch";
                return false;
            }
            const size_t base = out.size();
            out.resize(base + len);
            if (!br.read_aligned_bytes(out.data() + base, len)) {
                if (err) *err = "raw_inflate: truncated stored payload";
                return false;
            }
        } else if (btype == 1 || btype == 2) {
            HuffTable litlen_tbl{}, dist_tbl{};
            if (btype == 1) {
                uint8_t ll[288], dl[32];
                for (int i = 0; i <= 143; ++i) ll[i] = 8;
                for (int i = 144; i <= 255; ++i) ll[i] = 9;
                for (int i = 256; i <= 279; ++i) ll[i] = 7;
                for (int i = 280; i <= 287; ++i) ll[i] = 8;
                for (int i = 0; i < 32; ++i) dl[i] = 5;
                litlen_tbl.build(ll, 288);
                dist_tbl.build(dl, 32);
            } else {
                uint32_t hlit = 0, hdist = 0, hclen = 0;
                if (!br.read_bits(5, hlit) || !br.read_bits(5, hdist) || !br.read_bits(4, hclen)) {
                    if (err) *err = "raw_inflate: truncated dynamic header";
                    return false;
                }
                const int nlit = static_cast<int>(hlit) + 257;
                const int ndist = static_cast<int>(hdist) + 1;
                const int nclen = static_cast<int>(hclen) + 4;
                if (nlit > 286 || ndist > 30) {
                    if (err) *err = "raw_inflate: invalid dynamic counts";
                    return false;
                }
                uint8_t cl_lens[19]{};
                for (int i = 0; i < nclen; ++i) {
                    uint32_t v = 0;
                    if (!br.read_bits(3, v)) return false;
                    cl_lens[kClOrder[i]] = static_cast<uint8_t>(v);
                }
                HuffTable cl_tbl{};
                if (!cl_tbl.build(cl_lens, 19)) {
                    if (err) *err = "raw_inflate: invalid code-length Huffman tree";
                    return false;
                }
                std::array<uint8_t, 320> lens{};
                int idx = 0;
                while (idx < nlit + ndist) {
                    uint16_t s = 0;
                    if (!cl_tbl.decode(br, s)) return false;
                    if (s < 16) {
                        lens[idx++] = static_cast<uint8_t>(s);
                    } else {
                        uint8_t rep_val = 0;
                        uint32_t rep_cnt = 0;
                        if (s == 16) {
                            if (idx == 0 || !br.read_bits(2, rep_cnt)) return false;
                            rep_val = lens[idx - 1];
                            rep_cnt += 3;
                        } else if (s == 17) {
                            if (!br.read_bits(3, rep_cnt)) return false;
                            rep_cnt += 3;
                        } else if (s == 18) {
                            if (!br.read_bits(7, rep_cnt)) return false;
                            rep_cnt += 11;
                        } else {
                            return false;
                        }
                        if (idx + static_cast<int>(rep_cnt) > nlit + ndist) return false;
                        while (rep_cnt--) lens[idx++] = rep_val;
                    }
                }
                if (!litlen_tbl.build(lens.data(), nlit) || !dist_tbl.build(lens.data() + nlit, ndist)) {
                    if (err) *err = "raw_inflate: invalid dynamic Huffman trees";
                    return false;
                }
            }

            for (;;) {
                uint16_t sym = 0;
                if (!litlen_tbl.decode(br, sym)) {
                    if (err) *err = "raw_inflate: invalid lit/len symbol";
                    return false;
                }
                if (sym < 256) {
                    out.push_back(static_cast<uint8_t>(sym));
                } else if (sym == 256) {
                    break;
                } else {
                    const int lidx = static_cast<int>(sym) - 257;
                    if (lidx < 0 || lidx >= 29) return false;
                    uint32_t extra = 0;
                    if (!br.read_bits(kLenExtra[lidx], extra)) return false;
                    const size_t match_len = kLenBase[lidx] + extra;

                    uint16_t dsym = 0;
                    if (!dist_tbl.decode(br, dsym) || dsym >= 30) return false;
                    uint32_t dextra = 0;
                    if (!br.read_bits(kDistExtra[dsym], dextra)) return false;
                    const size_t dist = kDistBase[dsym] + dextra;
                    if (dist == 0 || dist > out.size()) {
                        if (err) *err = "raw_inflate: back-reference out of range";
                        return false;
                    }
                    const size_t start = out.size();
                    out.resize(start + match_len);
                    for (size_t k = 0; k < match_len; ++k) {
                        out[start + k] = out[start - dist + k];
                    }
                }
            }
        } else {
            if (err) *err = "raw_inflate: reserved block type 3";
            return false;
        }
    } while (!bfinal);
    return true;
}

struct BitWriter {
    std::vector<uint8_t>& out;
    uint32_t bitbuf = 0;
    int bitcnt = 0;

    void write_bits(uint32_t v, int n) {
        bitbuf |= (v << bitcnt);
        bitcnt += n;
        while (bitcnt >= 8) {
            out.push_back(static_cast<uint8_t>(bitbuf & 0xFFu));
            bitbuf >>= 8;
            bitcnt -= 8;
        }
    }
    void write_huff_msb(uint32_t code, int n) {
        // Reverse bits of `code` (width n) and emit LSB-first per RFC 1951.
        uint32_t rev = 0;
        for (int i = 0; i < n; ++i) {
            rev = (rev << 1) | ((code >> i) & 1u);
        }
        write_bits(rev, n);
    }
    void flush() {
        if (bitcnt > 0) {
            out.push_back(static_cast<uint8_t>(bitbuf & 0xFFu));
            bitbuf = 0;
            bitcnt = 0;
        }
    }
};

void emit_fixed_litlen(BitWriter& bw, uint32_t sym) {
    if (sym <= 143)      bw.write_huff_msb(0x30u + sym, 8);
    else if (sym <= 255) bw.write_huff_msb(0x190u + (sym - 144u), 9);
    else if (sym <= 279) bw.write_huff_msb(sym - 256u, 7);
    else                 bw.write_huff_msb(0xC0u + (sym - 280u), 8);
}

bool raw_deflate_fixed(const uint8_t* src, size_t len, std::vector<uint8_t>& out) {
    static constexpr uint16_t kLenBase[29] = {
        3,4,5,6,7,8,9,10,11,13,15,17,19,23,27,31,35,43,51,59,67,83,99,115,131,163,195,227,258
    };
    static constexpr uint8_t kLenExtra[29] = {
        0,0,0,0,0,0,0,0,1,1,1,1,2,2,2,2,3,3,3,3,4,4,4,4,5,5,5,5,0
    };
    static constexpr uint16_t kDistBase[30] = {
        1,2,3,4,5,7,9,13,17,25,33,49,65,97,129,193,257,385,513,769,
        1025,1537,2049,3073,4097,6145,8193,12289,16385,24577
    };
    static constexpr uint8_t kDistExtra[30] = {
        0,0,0,0,1,1,2,2,3,3,4,4,5,5,6,6,7,7,8,8,9,9,10,10,11,11,12,12,13,13
    };

    BitWriter bw{out};
    bw.write_bits(1, 1); // BFINAL = 1
    bw.write_bits(1, 2); // BTYPE = 01 (Fixed Huffman)

    constexpr size_t kHashBits = 15;
    constexpr size_t kHashSize = 1u << kHashBits;
    std::vector<int32_t> head(kHashSize, -1);

    auto hash3 = [&](size_t p) -> size_t {
        uint32_t v = static_cast<uint32_t>(src[p]) |
                     (static_cast<uint32_t>(src[p + 1]) << 8) |
                     (static_cast<uint32_t>(src[p + 2]) << 16);
        return ((v * 2654435761u) >> (32 - kHashBits)) & (kHashSize - 1);
    };

    size_t pos = 0;
    while (pos < len) {
        size_t best_len = 0, best_dist = 0;
        if (pos + 3 <= len) {
            const size_t h = hash3(pos);
            const int32_t prev = head[h];
            head[h] = static_cast<int32_t>(pos);
            if (prev >= 0 && pos - static_cast<size_t>(prev) <= 32768u) {
                const size_t dist = pos - static_cast<size_t>(prev);
                const size_t max_l = std::min<size_t>(258u, len - pos);
                size_t l = 0;
                while (l < max_l && src[static_cast<size_t>(prev) + l] == src[pos + l]) ++l;
                if (l >= 3) { best_len = l; best_dist = dist; }
            }
        }
        if (best_len >= 3) {
            int lidx = 28;
            for (int i = 0; i < 28; ++i) {
                if (best_len < kLenBase[i + 1]) { lidx = i; break; }
            }
            emit_fixed_litlen(bw, 257u + static_cast<uint32_t>(lidx));
            if (kLenExtra[lidx]) bw.write_bits(static_cast<uint32_t>(best_len - kLenBase[lidx]), kLenExtra[lidx]);

            int didx = 29;
            for (int i = 0; i < 29; ++i) {
                if (best_dist < kDistBase[i + 1]) { didx = i; break; }
            }
            bw.write_huff_msb(static_cast<uint32_t>(didx), 5);
            if (kDistExtra[didx]) bw.write_bits(static_cast<uint32_t>(best_dist - kDistBase[didx]), kDistExtra[didx]);

            for (size_t k = 1; k < best_len && pos + k + 3 <= len; ++k) {
                head[hash3(pos + k)] = static_cast<int32_t>(pos + k);
            }
            pos += best_len;
        } else {
            emit_fixed_litlen(bw, src[pos]);
            ++pos;
        }
    }
    emit_fixed_litlen(bw, 256); // EOB
    bw.flush();
    return true;
}
#endif // !GT6VOL_HAVE_ZLIB

} // namespace

bool ps2zip_is_compressed(const uint8_t* data, size_t len) {
    return len >= 8 && read_le32(data) == kPs2ZipMagicLE;
}

uint32_t ps2zip_expanded_size(const uint8_t* data, size_t len) {
    if (!ps2zip_is_compressed(data, len)) return 0;
    return static_cast<uint32_t>(0u - read_le32(data + 4));
}

bool ps2zip_decompress(const uint8_t* data, size_t len, std::vector<uint8_t>& out, std::string* err) {
    if (!ps2zip_is_compressed(data, len)) {
        if (err) *err = "ps2zip_decompress: missing C5 EE F7 FF header";
        return false;
    }
    const uint32_t exp_size = ps2zip_expanded_size(data, len);
#if defined(GT6VOL_HAVE_ZLIB)
    out.resize(exp_size);
    if (exp_size == 0) return true;

    z_stream zs{};
    zs.next_in = const_cast<Bytef*>(data + 8);
    zs.avail_in = static_cast<uInt>(len - 8);
    zs.next_out = out.data();
    zs.avail_out = exp_size;
    if (inflateInit2(&zs, -15) != Z_OK) {
        if (err) *err = "ps2zip_decompress: inflateInit2 failed";
        return false;
    }
    const int rc = inflate(&zs, Z_FINISH);
    const size_t produced = zs.total_out;
    inflateEnd(&zs);
    if (rc != Z_STREAM_END && !(rc == Z_OK && produced == exp_size)) {
        if (err) *err = "ps2zip_decompress: inflate failed (rc=" + std::to_string(rc) + ")";
        return false;
    }
    out.resize(produced);
    return produced == exp_size;
#else
    if (!raw_inflate(data + 8, len - 8, out, exp_size, err)) return false;
    if (out.size() != exp_size) {
        if (err) *err = "ps2zip_decompress: size mismatch (" + std::to_string(out.size()) +
                        " != " + std::to_string(exp_size) + ")";
        return false;
    }
    return true;
#endif
}

bool ps2zip_compress(const uint8_t* data, size_t len, std::vector<uint8_t>& out, int level, std::string* err) {
    if (len > 0xFFFFFFFFull) {
        if (err) *err = "ps2zip_compress: input exceeds 4 GiB";
        return false;
    }
    out.clear();
    out.resize(8);
    write_le32(out.data(), kPs2ZipMagicLE);
    write_le32(out.data() + 4, static_cast<uint32_t>(0u - static_cast<uint32_t>(len)));

#if defined(GT6VOL_HAVE_ZLIB)
    z_stream zs{};
    if (deflateInit2(&zs, level, Z_DEFLATED, -15, 8, Z_DEFAULT_STRATEGY) != Z_OK) {
        if (err) *err = "ps2zip_compress: deflateInit2 failed";
        return false;
    }
    const uLong bound = deflateBound(&zs, static_cast<uLong>(len));
    out.resize(8 + bound);
    zs.next_in = const_cast<Bytef*>(data);
    zs.avail_in = static_cast<uInt>(len);
    zs.next_out = out.data() + 8;
    zs.avail_out = static_cast<uInt>(bound);
    const int rc = deflate(&zs, Z_FINISH);
    const size_t comp_len = zs.total_out;
    deflateEnd(&zs);
    if (rc != Z_STREAM_END) {
        if (err) *err = "ps2zip_compress: deflate failed (rc=" + std::to_string(rc) + ")";
        return false;
    }
    out.resize(8 + comp_len);
    return true;
#else
    (void)level;
    out.reserve(8 + len / 2 + 64);
    return raw_deflate_fixed(data, len, out);
#endif
}

} // namespace gt6vol
