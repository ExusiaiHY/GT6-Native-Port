// SPDX-License-Identifier: GPL-2.0-or-later
#include "gt6vol_toc.hpp"

#include <algorithm>
#include <cstring>
#include <map>
#include <set>

namespace gt6vol {
namespace {

uint32_t read_be32(const uint8_t* p) {
    return (static_cast<uint32_t>(p[0]) << 24) |
           (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) |
           static_cast<uint32_t>(p[3]);
}

void write_be32(uint8_t* p, uint32_t v) {
    p[0] = static_cast<uint8_t>((v >> 24) & 0xFFu);
    p[1] = static_cast<uint8_t>((v >> 16) & 0xFFu);
    p[2] = static_cast<uint8_t>((v >> 8) & 0xFFu);
    p[3] = static_cast<uint8_t>(v & 0xFFu);
}

uint16_t read_slot12(const uint8_t* buf, size_t page_off, uint32_t idx) {
    const size_t off = page_off + ((static_cast<size_t>(idx) * 12u) >> 3);
    const uint16_t w = static_cast<uint16_t>((static_cast<uint16_t>(buf[off]) << 8) | buf[off + 1]);
    return (idx & 1u) == 0u ? static_cast<uint16_t>(w >> 4) : static_cast<uint16_t>(w & 0x0FFFu);
}

void write_slot12(std::vector<uint8_t>& buf, size_t page_off, uint32_t idx, uint16_t val) {
    const size_t off = page_off + ((static_cast<size_t>(idx) * 12u) >> 3);
    val &= 0x0FFFu;
    if ((idx & 1u) == 0u) {
        buf[off] = static_cast<uint8_t>(val >> 4);
        buf[off + 1] = static_cast<uint8_t>((buf[off + 1] & 0x0Fu) | ((val & 0x0Fu) << 4));
    } else {
        buf[off] = static_cast<uint8_t>((buf[off] & 0xF0u) | (val >> 8));
        buf[off + 1] = static_cast<uint8_t>(val & 0xFFu);
    }
}

size_t slot_header_bytes(uint32_t count) {
    // (count + 2) slots * 12 bits, rounded up to bytes.
    return ((static_cast<size_t>(count) + 2u) * 12u + 7u) / 8u;
}

bool unsigned_str_less(const std::string& a, const std::string& b) {
    const size_t n = std::min(a.size(), b.size());
    for (size_t i = 0; i < n; ++i) {
        const auto ca = static_cast<uint8_t>(a[i]);
        const auto cb = static_cast<uint8_t>(b[i]);
        if (ca != cb) return ca < cb;
    }
    return a.size() < b.size();
}

int unsigned_str_cmp(std::string_view a, std::string_view b) {
    const size_t n = std::min(a.size(), b.size());
    for (size_t i = 0; i < n; ++i) {
        const auto ca = static_cast<uint8_t>(a[i]);
        const auto cb = static_cast<uint8_t>(b[i]);
        if (ca != cb) return ca < cb ? -1 : 1;
    }
    if (a.size() != b.size()) return a.size() < b.size() ? -1 : 1;
    return 0;
}

std::string normalize_vpath(std::string_view p) {
    std::string out;
    out.reserve(p.size());
    for (char c : p) {
        if (c == '\\') c = '/';
        if (c == '/' && (out.empty() || out.back() == '/')) continue;
        out.push_back(c);
    }
    while (!out.empty() && out.back() == '/') out.pop_back();
    return out;
}

std::pair<std::string, std::string> split_name_ext(std::string_view filename) {
    const size_t dot = filename.rfind('.');
    if (dot != std::string_view::npos && dot > 0) {
        return {std::string(filename.substr(0, dot)), std::string(filename.substr(dot))};
    }
    return {std::string(filename), std::string()};
}

bool collect_btree_leaves(const uint8_t* buf, size_t len, size_t sec_off,
                          std::vector<size_t>& out_offsets, std::string* err) {
    if (sec_off + 6 > len) {
        if (err) *err = "TOC: B-Tree section header out of range";
        return false;
    }
    const uint16_t n_leaves =
        static_cast<uint16_t>((static_cast<uint16_t>(buf[sec_off + 4]) << 8) | buf[sec_off + 5]);
    size_t page_off = sec_off + 6;
    for (uint16_t lp = 0; lp < n_leaves; ++lp) {
        if (page_off + 2 > len) {
            if (err) *err = "TOC: B-Tree leaf page out of range";
            return false;
        }
        const uint16_t cnt = static_cast<uint16_t>(read_slot12(buf, page_off, 0) & 0x7FFu);
        if (page_off + slot_header_bytes(cnt) > len) {
            if (err) *err = "TOC: B-Tree slot table out of range";
            return false;
        }
        for (uint16_t k = 1; k <= cnt; ++k) {
            const size_t entry_off = page_off + read_slot12(buf, page_off, k);
            if (entry_off >= len) {
                if (err) *err = "TOC: B-Tree entry offset out of range";
                return false;
            }
            out_offsets.push_back(entry_off);
        }
        const uint16_t page_len = read_slot12(buf, page_off, static_cast<uint32_t>(cnt) + 1u);
        if (page_len == 0 && lp + 1 < n_leaves) {
            if (err) *err = "TOC: B-Tree zero-length leaf page";
            return false;
        }
        page_off += page_len;
    }
    return true;
}

// Generic GTFS2 page packer (packs pre-encoded records into <= 4095-byte pages).
struct PackedPage {
    std::vector<uint8_t> bytes;
    uint32_t item_count = 0;
    uint32_t first_item_idx = 0;
    uint32_t leaf_items_total = 0; // total leaf items covered by this subtree
    uint32_t rel_offset = 0;
};

std::vector<PackedPage> pack_pages(const std::vector<std::vector<uint8_t>>& records,
                                   const std::vector<uint32_t>& leaf_weights,
                                   bool is_leaf) {
    std::vector<PackedPage> pages;
    if (records.empty()) {
        PackedPage empty;
        empty.bytes.resize(slot_header_bytes(0), 0);
        write_slot12(empty.bytes, 0, 0, is_leaf ? 0x800u : 0x000u);
        write_slot12(empty.bytes, 0, 1, static_cast<uint16_t>(empty.bytes.size()));
        pages.push_back(std::move(empty));
        return pages;
    }

    size_t i = 0;
    while (i < records.size()) {
        const size_t start = i;
        size_t payload_bytes = 0;
        uint32_t count = 0;
        uint32_t weight_sum = 0;
        while (i < records.size() && count < 0x7FFu) {
            const size_t next_hdr = slot_header_bytes(count + 1u);
            const size_t next_total = next_hdr + payload_bytes + records[i].size();
            if (next_total > 0xFFFu && count > 0) break;
            payload_bytes += records[i].size();
            weight_sum += leaf_weights[i];
            ++count;
            ++i;
        }

        PackedPage pg;
        pg.item_count = count;
        pg.first_item_idx = static_cast<uint32_t>(start);
        pg.leaf_items_total = weight_sum;
        const size_t hdr_sz = slot_header_bytes(count);
        pg.bytes.resize(hdr_sz + payload_bytes, 0);
        write_slot12(pg.bytes, 0, 0, static_cast<uint16_t>((is_leaf ? 0x800u : 0x000u) | count));
        size_t cursor = hdr_sz;
        for (uint32_t k = 0; k < count; ++k) {
            write_slot12(pg.bytes, 0, k + 1u, static_cast<uint16_t>(cursor));
            const auto& rec = records[start + k];
            std::memcpy(pg.bytes.data() + cursor, rec.data(), rec.size());
            cursor += rec.size();
        }
        write_slot12(pg.bytes, 0, count + 1u, static_cast<uint16_t>(cursor));
        pages.push_back(std::move(pg));
    }
    return pages;
}

template <typename MakeBranchRecFn>
std::vector<uint8_t> build_btree_section(const std::vector<std::vector<uint8_t>>& leaf_records,
                                         MakeBranchRecFn&& make_branch_rec) {
    std::vector<uint32_t> unit_weights(leaf_records.size(), 1u);
    auto cur_level = pack_pages(leaf_records, unit_weights, /*is_leaf=*/true);

    std::vector<uint8_t> out(6, 0); // placeholder for 6-byte section header
    const uint16_t leaf_page_count = static_cast<uint16_t>(cur_level.size());

    // Emit leaf pages first and record their relative offsets.
    for (auto& pg : cur_level) {
        pg.rel_offset = static_cast<uint32_t>(out.size());
        out.insert(out.end(), pg.bytes.begin(), pg.bytes.end());
    }

    uint8_t depth = 0;
    // Map each page in `cur_level` to the index of its leftmost leaf item.
    std::vector<uint32_t> first_leaf_of_page(cur_level.size());
    for (size_t i = 0; i < cur_level.size(); ++i) {
        first_leaf_of_page[i] = cur_level[i].first_item_idx;
    }

    while (cur_level.size() > 1) {
        ++depth;
        std::vector<std::vector<uint8_t>> branch_recs;
        std::vector<uint32_t> branch_weights;
        branch_recs.reserve(cur_level.size());
        branch_weights.reserve(cur_level.size());

        uint32_t cum_leaves = 0;
        for (size_t k = 0; k < cur_level.size(); ++k) {
            cum_leaves += cur_level[k].leaf_items_total;
            const bool is_last = (k + 1 == cur_level.size());
            const uint32_t sep_leaf_idx = is_last ? 0xFFFFFFFFu : first_leaf_of_page[k + 1];
            branch_recs.push_back(make_branch_rec(is_last, sep_leaf_idx, cum_leaves, cur_level[k].rel_offset));
            branch_weights.push_back(cur_level[k].leaf_items_total);
        }

        auto next_level = pack_pages(branch_recs, branch_weights, /*is_leaf=*/false);
        std::vector<uint32_t> next_first_leaf(next_level.size());
        for (size_t i = 0; i < next_level.size(); ++i) {
            next_first_leaf[i] = first_leaf_of_page[next_level[i].first_item_idx];
            next_level[i].rel_offset = static_cast<uint32_t>(out.size());
            out.insert(out.end(), next_level[i].bytes.begin(), next_level[i].bytes.end());
        }
        cur_level = std::move(next_level);
        first_leaf_of_page = std::move(next_first_leaf);
    }

    const uint32_t root_rel = cur_level[0].rel_offset;
    out[0] = depth;
    out[1] = static_cast<uint8_t>((root_rel >> 16) & 0xFFu);
    out[2] = static_cast<uint8_t>((root_rel >> 8) & 0xFFu);
    out[3] = static_cast<uint8_t>(root_rel & 0xFFu);
    out[4] = static_cast<uint8_t>((leaf_page_count >> 8) & 0xFFu);
    out[5] = static_cast<uint8_t>(leaf_page_count & 0xFFu);
    return out;
}

// Mirrors GT6's func_00A076B4 / func_00A0783C binary search on a single B-Tree page.
template <typename CmpFn>
bool btree_page_search(const uint8_t* buf, size_t len, size_t page_off, bool is_branch,
                       CmpFn&& cmp, uint32_t& out_slot_idx, size_t& out_entry_off, uint32_t& out_count) {
    if (page_off + 2 > len) return false;
    const uint32_t cnt = read_slot12(buf, page_off, 0) & 0x7FFu;
    out_count = cnt;
    uint32_t lo = 0, hi = cnt;
    while (lo < hi) {
        const uint32_t mid = (lo + hi) >> 1;
        const size_t eoff = page_off + read_slot12(buf, page_off, mid + 1u);
        const int c = cmp(eoff);
        if (c == 0) {
            out_slot_idx = mid;
            out_entry_off = eoff;
            return true;
        }
        if (c < 0) hi = mid;
        else       lo = mid + 1u;
    }
    if (is_branch && lo < cnt) {
        out_slot_idx = lo;
        out_entry_off = page_off + read_slot12(buf, page_off, lo + 1u);
        return true;
    }
    return false;
}

} // namespace

bool read_varint(const uint8_t* buf, size_t len, size_t& pos, uint64_t& out) {
    if (pos >= len) return false;
    uint64_t v = buf[pos++];
    if (v == 0xFFull) {
        if (pos + 8 > len) return false;
        uint64_t r = 0;
        for (int i = 0; i < 8; ++i) r = (r << 8) | buf[pos++];
        out = r;
        return true;
    }
    if (v & 0x80ull) {
        uint64_t mask = 0x80ull;
        while (v & mask) {
            if (pos >= len) return false;
            v = ((v - mask) << 8) + buf[pos++];
            mask <<= 7;
        }
    }
    out = v;
    return true;
}

void write_varint(std::vector<uint8_t>& out, uint64_t v) {
    if (v < 0x80ull) {
        out.push_back(static_cast<uint8_t>(v));
    } else if (v < 0x4000ull) {
        out.push_back(static_cast<uint8_t>(0x80ull | (v >> 8)));
        out.push_back(static_cast<uint8_t>(v & 0xFFull));
    } else if (v < 0x200000ull) {
        out.push_back(static_cast<uint8_t>(0xC0ull | (v >> 16)));
        out.push_back(static_cast<uint8_t>((v >> 8) & 0xFFull));
        out.push_back(static_cast<uint8_t>(v & 0xFFull));
    } else if (v < 0x10000000ull) {
        out.push_back(static_cast<uint8_t>(0xE0ull | (v >> 24)));
        out.push_back(static_cast<uint8_t>((v >> 16) & 0xFFull));
        out.push_back(static_cast<uint8_t>((v >> 8) & 0xFFull));
        out.push_back(static_cast<uint8_t>(v & 0xFFull));
    } else if (v < 0x800000000ull) {
        out.push_back(static_cast<uint8_t>(0xF0ull | (v >> 32)));
        for (int s = 24; s >= 0; s -= 8) out.push_back(static_cast<uint8_t>((v >> s) & 0xFFull));
    } else if (v < 0x40000000000ull) {
        out.push_back(static_cast<uint8_t>(0xF8ull | (v >> 40)));
        for (int s = 32; s >= 0; s -= 8) out.push_back(static_cast<uint8_t>((v >> s) & 0xFFull));
    } else if (v < 0x2000000000000ull) {
        out.push_back(static_cast<uint8_t>(0xFCull | (v >> 48)));
        for (int s = 40; s >= 0; s -= 8) out.push_back(static_cast<uint8_t>((v >> s) & 0xFFull));
    } else if (v < 0x100000000000000ull) {
        out.push_back(0xFEu);
        for (int s = 48; s >= 0; s -= 8) out.push_back(static_cast<uint8_t>((v >> s) & 0xFFull));
    } else {
        out.push_back(0xFFu);
        for (int s = 56; s >= 0; s -= 8) out.push_back(static_cast<uint8_t>((v >> s) & 0xFFull));
    }
}

bool VolHeader::parse_encrypted(const uint8_t raw[kVolHeaderSize], const VolKeyset& ks,
                                VolHeader& out, std::string* err) {
    uint8_t dec[kVolHeaderSize];
    StreamCipher cipher(ks, 1u);
    cipher.apply(raw, dec, kVolHeaderSize, 0);

    uint32_t words[40];
    for (int i = 0; i < 40; ++i) words[i] = read_be32(dec + i * 4);
    header_unscramble_words(words);

    if (words[0] != kVolHeaderMagic) {
        if (err) {
            char buf[96];
            std::snprintf(buf, sizeof(buf), "Invalid GTFS2 header magic 0x%08X (expected 0x%08X)",
                          words[0], kVolHeaderMagic);
            *err = buf;
        }
        return false;
    }

    out.magic = words[0];
    out.toc_entry_index = words[1];
    out.toc_comp_size = words[2];
    out.toc_exp_size = words[3];
    out.serial = (static_cast<uint64_t>(words[4]) << 32) | words[5];
    out.total_volume_size = (static_cast<uint64_t>(words[6]) << 32) | words[7];

    // Words 8..39 carry NUL-padded ASCII title/volume identifier.
    uint8_t title_bytes[32 * 4];
    for (int i = 0; i < 32; ++i) write_be32(title_bytes + i * 4, words[8 + i]);
    size_t tlen = 0;
    while (tlen < sizeof(title_bytes) && title_bytes[tlen] != 0) ++tlen;
    out.title_id.assign(reinterpret_cast<const char*>(title_bytes), tlen);
    return true;
}

std::array<uint8_t, kVolHeaderSize> VolHeader::serialize_encrypted(const VolKeyset& ks) const {
    uint32_t words[40]{};
    words[0] = kVolHeaderMagic;
    words[1] = toc_entry_index;
    words[2] = toc_comp_size;
    words[3] = toc_exp_size;
    words[4] = static_cast<uint32_t>(serial >> 32);
    words[5] = static_cast<uint32_t>(serial & 0xFFFFFFFFull);
    words[6] = static_cast<uint32_t>(total_volume_size >> 32);
    words[7] = static_cast<uint32_t>(total_volume_size & 0xFFFFFFFFull);

    uint8_t title_bytes[32 * 4]{};
    const size_t copy_n = std::min(title_id.size(), sizeof(title_bytes) - 1);
    if (copy_n > 0) std::memcpy(title_bytes, title_id.data(), copy_n);
    for (int i = 0; i < 32; ++i) words[8 + i] = read_be32(title_bytes + i * 4);

    header_scramble_words(words);

    std::array<uint8_t, kVolHeaderSize> buf{};
    for (int i = 0; i < 40; ++i) write_be32(buf.data() + i * 4, words[i]);

    StreamCipher cipher(ks, 1u);
    cipher.apply_inplace(buf.data(), buf.size(), 0);
    return buf;
}

bool Toc::parse(const uint8_t* data, size_t len, Toc& out, std::string* err) {
    out.clear();
    if (len < 20) {
        if (err) *err = "TOC: buffer too small";
        return false;
    }
    const uint32_t magic = read_be32(data + 0);
    if (magic != kTocMagic) {
        if (err) {
            char buf[96];
            std::snprintf(buf, sizeof(buf), "TOC: invalid magic 0x%08X (expected 0x%08X)", magic, kTocMagic);
            *err = buf;
        }
        return false;
    }
    const uint32_t name_off = read_be32(data + 4);
    const uint32_t ext_off  = read_be32(data + 8);
    const uint32_t fi_off   = read_be32(data + 12);
    const uint32_t dir_cnt  = read_be32(data + 16);
    if (20u + static_cast<size_t>(dir_cnt) * 4u > len || dir_cnt == 0) {
        if (err) *err = "TOC: directory offset table out of range";
        return false;
    }
    std::vector<uint32_t> dir_offs(dir_cnt);
    for (uint32_t i = 0; i < dir_cnt; ++i) dir_offs[i] = read_be32(data + 20u + i * 4u);

    // 1. Names string B-Tree
    std::vector<size_t> name_leaves;
    if (!collect_btree_leaves(data, len, name_off, name_leaves, err)) return false;
    std::vector<std::string> names;
    names.reserve(name_leaves.size());
    for (size_t off : name_leaves) {
        size_t pos = off;
        uint64_t slen = 0;
        if (!read_varint(data, len, pos, slen) || pos + slen > len) {
            if (err) *err = "TOC: truncated name string";
            return false;
        }
        names.emplace_back(reinterpret_cast<const char*>(data + pos), static_cast<size_t>(slen));
    }

    // 2. Extensions string B-Tree
    std::vector<size_t> ext_leaves;
    if (!collect_btree_leaves(data, len, ext_off, ext_leaves, err)) return false;
    std::vector<std::string> exts;
    exts.reserve(ext_leaves.size());
    for (size_t off : ext_leaves) {
        size_t pos = off;
        uint64_t slen = 0;
        if (!read_varint(data, len, pos, slen) || pos + slen > len) {
            if (err) *err = "TOC: truncated extension string";
            return false;
        }
        exts.emplace_back(reinterpret_cast<const char*>(data + pos), static_cast<size_t>(slen));
    }

    // 3. FileInfo B-Tree
    std::vector<size_t> fi_leaves;
    if (!collect_btree_leaves(data, len, fi_off, fi_leaves, err)) return false;
    out.entries_.reserve(fi_leaves.size());
    for (size_t off : fi_leaves) {
        size_t pos = off;
        if (pos >= len) return false;
        FileInfo fi{};
        fi.flags = data[pos++];
        uint64_t eidx = 0, cs = 0, es = 0, sec = 0;
        if (!read_varint(data, len, pos, eidx) || !read_varint(data, len, pos, cs)) {
            if (err) *err = "TOC: truncated FileInfo entry";
            return false;
        }
        es = cs;
        if (fi.flags & 1u) {
            if (!read_varint(data, len, pos, es)) {
                if (err) *err = "TOC: truncated FileInfo expanded size";
                return false;
            }
        }
        if (!read_varint(data, len, pos, sec)) {
            if (err) *err = "TOC: truncated FileInfo sector offset";
            return false;
        }
        fi.entry_index = static_cast<uint32_t>(eidx);
        fi.comp_size = static_cast<uint32_t>(cs);
        fi.exp_size = static_cast<uint32_t>(es);
        fi.sector_offset = static_cast<uint32_t>(sec);
        out.entries_[fi.entry_index] = fi;
    }

    // 4. Walk directory tree from root (dir 0)
    out.dir_count_ = dir_cnt;
    std::vector<uint8_t> visited(dir_cnt, 0);
    auto walk = [&](auto&& self, uint32_t d_idx, const std::string& prefix) -> bool {
        if (d_idx >= dir_cnt || visited[d_idx]) {
            if (err) *err = "TOC: invalid or cyclic directory index";
            return false;
        }
        visited[d_idx] = 1;
        std::vector<size_t> d_leaves;
        if (!collect_btree_leaves(data, len, dir_offs[d_idx], d_leaves, err)) return false;
        for (size_t off : d_leaves) {
            size_t pos = off;
            if (pos >= len) return false;
            const uint8_t flags = data[pos++];
            uint64_t nidx = 0, eidx = 0, target = 0;
            if (!read_varint(data, len, pos, nidx)) return false;
            if (flags & 2u) {
                if (!read_varint(data, len, pos, eidx)) return false;
            }
            if (!read_varint(data, len, pos, target)) return false;
            if (nidx >= names.size() || ((flags & 2u) && eidx >= exts.size())) {
                if (err) *err = "TOC: string index out of range";
                return false;
            }
            std::string full = prefix.empty() ? names[nidx] : (prefix + "/" + names[nidx]);
            if (flags & 2u) full += exts[eidx];
            if (flags & 1u) {
                if (!self(self, static_cast<uint32_t>(target), full)) return false;
            } else {
                out.files_.push_back(FileNode{std::move(full), static_cast<uint32_t>(target)});
            }
        }
        return true;
    };

    if (!walk(walk, 0, "")) return false;
    out.rebuild_indices();
    return true;
}

std::vector<uint8_t> Toc::serialize() const {
    // 1. Build directory tree hierarchy & collect unique names and extensions.
    struct DirNode {
        struct Child {
            std::string name;
            std::string ext;
            bool is_dir = false;
            uint32_t target = 0; // sub_dir_idx or entry_index
            uint32_t name_idx = 0;
            uint32_t ext_idx = 0;
        };
        std::map<std::string, uint32_t> subdirs;
        std::vector<Child> children;
    };

    std::vector<DirNode> dirs(1); // dirs[0] is root "/"
    std::set<std::string, decltype(&unsigned_str_less)> name_set(&unsigned_str_less);
    std::set<std::string, decltype(&unsigned_str_less)> ext_set(&unsigned_str_less);
    name_set.insert("");
    ext_set.insert("");

    for (const auto& fn : files_) {
        const std::string norm = normalize_vpath(fn.path);
        if (norm.empty()) continue;

        uint32_t cur_dir = 0;
        size_t start = 0;
        while (true) {
            const size_t slash = norm.find('/', start);
            if (slash == std::string::npos) {
                auto [base, ext] = split_name_ext(std::string_view(norm).substr(start));
                name_set.insert(base);
                if (!ext.empty()) ext_set.insert(ext);
                dirs[cur_dir].children.push_back(DirNode::Child{
                    std::move(base), std::move(ext), /*is_dir=*/false, fn.entry_index, 0, 0
                });
                break;
            }
            const std::string comp = norm.substr(start, slash - start);
            auto it = dirs[cur_dir].subdirs.find(comp);
            if (it == dirs[cur_dir].subdirs.end()) {
                const uint32_t new_id = static_cast<uint32_t>(dirs.size());
                dirs[cur_dir].subdirs[comp] = new_id;
                auto [base, ext] = split_name_ext(comp);
                name_set.insert(base);
                if (!ext.empty()) ext_set.insert(ext);
                dirs[cur_dir].children.push_back(DirNode::Child{
                    std::move(base), std::move(ext), /*is_dir=*/true, new_id, 0, 0
                });
                dirs.emplace_back();
                cur_dir = new_id;
            } else {
                cur_dir = it->second;
            }
            start = slash + 1;
        }
    }

    // 2. Finalize sorted name & extension string tables.
    std::vector<std::string> names(name_set.begin(), name_set.end());
    std::vector<std::string> exts(ext_set.begin(), ext_set.end());
    std::unordered_map<std::string, uint32_t> name_to_idx, ext_to_idx;
    name_to_idx.reserve(names.size());
    ext_to_idx.reserve(exts.size());
    for (uint32_t i = 0; i < names.size(); ++i) name_to_idx[names[i]] = i;
    for (uint32_t i = 0; i < exts.size(); ++i)  ext_to_idx[exts[i]] = i;

    auto encode_string_btree = [](const std::vector<std::string>& strs) {
        std::vector<std::vector<uint8_t>> recs;
        recs.reserve(strs.size());
        for (const auto& s : strs) {
            std::vector<uint8_t> r;
            write_varint(r, s.size());
            r.insert(r.end(), s.begin(), s.end());
            recs.push_back(std::move(r));
        }
        return build_btree_section(recs, [&](bool is_last, uint32_t sep_idx,
                                             uint32_t cum_leaves, uint32_t child_rel) {
            std::vector<uint8_t> br;
            write_varint(br, cum_leaves);
            if (is_last) {
                write_varint(br, 1u);
                br.push_back(0xFFu);
            } else {
                const auto& sep = strs[sep_idx];
                write_varint(br, sep.size());
                br.insert(br.end(), sep.begin(), sep.end());
            }
            write_varint(br, child_rel);
            return br;
        });
    };

    std::vector<uint8_t> name_sec = encode_string_btree(names);
    std::vector<uint8_t> ext_sec  = encode_string_btree(exts);

    // 3. Encode FileInfo B-Tree (sorted by ascending entry_index).
    std::vector<FileInfo> sorted_fi;
    sorted_fi.reserve(entries_.size());
    for (const auto& [k, fi] : entries_) sorted_fi.push_back(fi);
    std::sort(sorted_fi.begin(), sorted_fi.end(),
              [](const FileInfo& a, const FileInfo& b) { return a.entry_index < b.entry_index; });

    std::vector<std::vector<uint8_t>> fi_recs;
    fi_recs.reserve(sorted_fi.size());
    for (const auto& fi : sorted_fi) {
        std::vector<uint8_t> r;
        r.push_back(fi.flags);
        write_varint(r, fi.entry_index);
        write_varint(r, fi.comp_size);
        if (fi.flags & 1u) write_varint(r, fi.exp_size);
        write_varint(r, fi.sector_offset);
        fi_recs.push_back(std::move(r));
    }
    const uint32_t fi_sentinel = sorted_fi.empty() ? 1u : (sorted_fi.back().entry_index + 1u);
    std::vector<uint8_t> fi_sec = build_btree_section(
        fi_recs, [&](bool is_last, uint32_t sep_idx, uint32_t /*cum*/, uint32_t child_rel) {
            std::vector<uint8_t> br;
            write_varint(br, is_last ? fi_sentinel : sorted_fi[sep_idx].entry_index);
            write_varint(br, child_rel);
            return br;
        });

    // 4. Encode all Directory FileEntry B-Trees.
    const uint32_t num_names = static_cast<uint32_t>(names.size());
    const uint32_t num_exts  = static_cast<uint32_t>(exts.size());
    std::vector<std::vector<uint8_t>> dir_secs;
    dir_secs.reserve(dirs.size());

    for (auto& d : dirs) {
        for (auto& ch : d.children) {
            ch.name_idx = name_to_idx[ch.name];
            ch.ext_idx  = ch.ext.empty() ? 0u : ext_to_idx[ch.ext];
        }
        std::sort(d.children.begin(), d.children.end(),
                  [](const DirNode::Child& a, const DirNode::Child& b) {
                      if (a.name_idx != b.name_idx) return a.name_idx < b.name_idx;
                      return a.ext_idx < b.ext_idx;
                  });
        std::vector<std::vector<uint8_t>> drecs;
        drecs.reserve(d.children.size());
        for (const auto& ch : d.children) {
            std::vector<uint8_t> r;
            const uint8_t fl = static_cast<uint8_t>((ch.is_dir ? 1u : 0u) | (ch.ext_idx != 0u ? 2u : 0u));
            r.push_back(fl);
            write_varint(r, ch.name_idx);
            if (fl & 2u) write_varint(r, ch.ext_idx);
            write_varint(r, ch.target);
            drecs.push_back(std::move(r));
        }
        dir_secs.push_back(build_btree_section(
            drecs, [&](bool is_last, uint32_t sep_idx, uint32_t /*cum*/, uint32_t child_rel) {
                std::vector<uint8_t> br;
                if (is_last) {
                    write_varint(br, num_names);
                    write_varint(br, num_exts);
                } else {
                    write_varint(br, d.children[sep_idx].name_idx);
                    write_varint(br, d.children[sep_idx].ext_idx);
                }
                write_varint(br, child_rel);
                return br;
            }));
    }

    // 5. Assemble final "[tQn" TOC blob with 4-byte aligned section offsets.
    const uint32_t dir_cnt = static_cast<uint32_t>(dir_secs.size());
    std::vector<uint8_t> out;
    out.reserve(20u + dir_cnt * 4u + name_sec.size() + ext_sec.size() + fi_sec.size() + dir_cnt * 64u);
    out.resize(20u + static_cast<size_t>(dir_cnt) * 4u, 0);

    auto append_aligned = [&](const std::vector<uint8_t>& sec) -> uint32_t {
        while ((out.size() & 3u) != 0u) out.push_back(0);
        const uint32_t off = static_cast<uint32_t>(out.size());
        out.insert(out.end(), sec.begin(), sec.end());
        return off;
    };

    const uint32_t name_off = append_aligned(name_sec);
    const uint32_t ext_off  = append_aligned(ext_sec);
    const uint32_t fi_off   = append_aligned(fi_sec);
    std::vector<uint32_t> dir_offs(dir_cnt);
    for (uint32_t i = 0; i < dir_cnt; ++i) dir_offs[i] = append_aligned(dir_secs[i]);

    write_be32(out.data() + 0,  kTocMagic);
    write_be32(out.data() + 4,  name_off);
    write_be32(out.data() + 8,  ext_off);
    write_be32(out.data() + 12, fi_off);
    write_be32(out.data() + 16, dir_cnt);
    for (uint32_t i = 0; i < dir_cnt; ++i) write_be32(out.data() + 20u + i * 4u, dir_offs[i]);
    return out;
}

std::optional<FileInfo> Toc::btree_lookup(const uint8_t* toc, size_t len, std::string_view raw_path) {
    if (len < 20 || read_be32(toc) != kTocMagic) return std::nullopt;
    const uint32_t name_off = read_be32(toc + 4);
    const uint32_t ext_off  = read_be32(toc + 8);
    const uint32_t fi_off   = read_be32(toc + 12);
    const uint32_t dir_cnt  = read_be32(toc + 16);

    auto lookup_string_idx = [&](uint32_t sec_off, std::string_view key) -> std::optional<uint32_t> {
        if (sec_off + 6 > len) return std::nullopt;
        uint8_t depth = toc[sec_off];
        uint32_t page_rel = (static_cast<uint32_t>(toc[sec_off + 1]) << 16) |
                            (static_cast<uint32_t>(toc[sec_off + 2]) << 8) |
                            static_cast<uint32_t>(toc[sec_off + 3]);
        uint32_t cum_idx = 0;
        while (depth > 0) {
            uint32_t slot = 0, cnt = 0;
            size_t eoff = 0;
            bool ok = btree_page_search(toc, len, sec_off + page_rel, true, [&](size_t p) -> int {
                size_t cur = p;
                uint64_t cum = 0, sl = 0;
                read_varint(toc, len, cur, cum);
                read_varint(toc, len, cur, sl);
                const int c = unsigned_str_cmp(key, std::string_view(reinterpret_cast<const char*>(toc + cur), sl));
                return c == 0 ? 1 : c; // matches func_00A06500!
            }, slot, eoff, cnt);
            if (!ok) return std::nullopt;
            size_t cur = eoff;
            uint64_t cum = 0, sl = 0, child_rel = 0;
            read_varint(toc, len, cur, cum);
            read_varint(toc, len, cur, sl);
            cur += sl;
            read_varint(toc, len, cur, child_rel);
            cum_idx = static_cast<uint32_t>(cum);
            page_rel = static_cast<uint32_t>(child_rel);
            --depth;
        }
        uint32_t slot = 0, cnt = 0;
        size_t eoff = 0;
        bool found = btree_page_search(toc, len, sec_off + page_rel, false, [&](size_t p) -> int {
            size_t cur = p;
            uint64_t sl = 0;
            read_varint(toc, len, cur, sl);
            return unsigned_str_cmp(key, std::string_view(reinterpret_cast<const char*>(toc + cur), sl));
        }, slot, eoff, cnt);
        if (!found) return std::nullopt;
        // Mirrors func_00A07AB0: if depth==0 -> slot; else cum_idx - page_count + slot!
        return (toc[sec_off] == 0) ? slot : (cum_idx - cnt + slot);
    };

    const std::string norm = normalize_vpath(raw_path);
    if (norm.empty()) return std::nullopt;

    uint32_t cur_dir = 0;
    uint32_t found_entry_idx = 0;
    size_t start = 0;
    while (true) {
        const size_t slash = norm.find('/', start);
        const bool is_leaf_comp = (slash == std::string::npos);
        const std::string_view comp = is_leaf_comp
            ? std::string_view(norm).substr(start)
            : std::string_view(norm).substr(start, slash - start);
        auto [base, ext] = split_name_ext(comp);
        auto nidx_opt = lookup_string_idx(name_off, base);
        if (!nidx_opt) return std::nullopt;
        uint32_t eidx = 0;
        if (!ext.empty()) {
            auto eidx_opt = lookup_string_idx(ext_off, ext);
            if (!eidx_opt) return std::nullopt;
            eidx = *eidx_opt;
        }
        const uint32_t nidx = *nidx_opt;
        if (cur_dir >= dir_cnt) return std::nullopt;
        const uint32_t dsec = read_be32(toc + 20u + cur_dir * 4u);
        uint8_t depth = toc[dsec];
        uint32_t page_rel = (static_cast<uint32_t>(toc[dsec + 1]) << 16) |
                            (static_cast<uint32_t>(toc[dsec + 2]) << 8) |
                            static_cast<uint32_t>(toc[dsec + 3]);
        while (depth > 0) {
            uint32_t slot = 0, cnt = 0;
            size_t eoff = 0;
            bool ok = btree_page_search(toc, len, dsec + page_rel, true, [&](size_t p) -> int {
                size_t cur = p;
                uint64_t bn = 0, be = 0;
                read_varint(toc, len, cur, bn);
                read_varint(toc, len, cur, be);
                if (nidx < bn) return -1;
                if (nidx > bn) return 1;
                return (eidx < be) ? -1 : 1; // matches func_00A07370!
            }, slot, eoff, cnt);
            if (!ok) return std::nullopt;
            size_t cur = eoff;
            uint64_t bn = 0, be = 0, ch = 0;
            read_varint(toc, len, cur, bn);
            read_varint(toc, len, cur, be);
            read_varint(toc, len, cur, ch);
            page_rel = static_cast<uint32_t>(ch);
            --depth;
        }
        uint32_t slot = 0, cnt = 0;
        size_t eoff = 0;
        bool ok = btree_page_search(toc, len, dsec + page_rel, false, [&](size_t p) -> int {
            size_t cur = p;
            const uint8_t fl = toc[cur++];
            uint64_t ln = 0, le = 0;
            read_varint(toc, len, cur, ln);
            if (fl & 2u) read_varint(toc, len, cur, le);
            if (nidx != ln) return nidx < ln ? -1 : 1;
            if (eidx != le) return eidx < le ? -1 : 1;
            return 0;
        }, slot, eoff, cnt);
        if (!ok) return std::nullopt;
        size_t cur = eoff;
        const uint8_t fl = toc[cur++];
        uint64_t ln = 0, le = 0, target = 0;
        read_varint(toc, len, cur, ln);
        if (fl & 2u) read_varint(toc, len, cur, le);
        read_varint(toc, len, cur, target);
        if (is_leaf_comp) {
            if (fl & 1u) return std::nullopt; // it's a directory, not a file
            found_entry_idx = static_cast<uint32_t>(target);
            break;
        } else {
            if (!(fl & 1u)) return std::nullopt; // expected directory
            cur_dir = static_cast<uint32_t>(target);
            start = slash + 1;
        }
    }

    // Search FileInfo B-Tree for `found_entry_idx`
    uint8_t depth = toc[fi_off];
    uint32_t page_rel = (static_cast<uint32_t>(toc[fi_off + 1]) << 16) |
                        (static_cast<uint32_t>(toc[fi_off + 2]) << 8) |
                        static_cast<uint32_t>(toc[fi_off + 3]);
    while (depth > 0) {
        uint32_t slot = 0, cnt = 0;
        size_t eoff = 0;
        bool ok = btree_page_search(toc, len, fi_off + page_rel, true, [&](size_t p) -> int {
            size_t cur = p;
            uint64_t sep = 0;
            read_varint(toc, len, cur, sep);
            return (found_entry_idx < sep) ? -1 : 1; // matches func_00A074A8!
        }, slot, eoff, cnt);
        if (!ok) return std::nullopt;
        size_t cur = eoff;
        uint64_t sep = 0, ch = 0;
        read_varint(toc, len, cur, sep);
        read_varint(toc, len, cur, ch);
        page_rel = static_cast<uint32_t>(ch);
        --depth;
    }
    uint32_t slot = 0, cnt = 0;
    size_t eoff = 0;
    bool ok = btree_page_search(toc, len, fi_off + page_rel, false, [&](size_t p) -> int {
        size_t cur = p + 1; // skip flags byte
        uint64_t id = 0;
        read_varint(toc, len, cur, id);
        if (found_entry_idx != id) return found_entry_idx < id ? -1 : 1;
        return 0;
    }, slot, eoff, cnt);
    if (!ok) return std::nullopt;

    size_t cur = eoff;
    FileInfo fi{};
    fi.flags = toc[cur++];
    uint64_t id = 0, cs = 0, es = 0, sec = 0;
    read_varint(toc, len, cur, id);
    read_varint(toc, len, cur, cs);
    es = cs;
    if (fi.flags & 1u) read_varint(toc, len, cur, es);
    read_varint(toc, len, cur, sec);
    fi.entry_index = static_cast<uint32_t>(id);
    fi.comp_size = static_cast<uint32_t>(cs);
    fi.exp_size = static_cast<uint32_t>(es);
    fi.sector_offset = static_cast<uint32_t>(sec);
    return fi;
}

void Toc::clear() {
    files_.clear();
    entries_.clear();
    path_to_file_idx_.clear();
    dir_count_ = 1;
}

void Toc::rebuild_indices() {
    path_to_file_idx_.clear();
    path_to_file_idx_.reserve(files_.size());
    for (size_t i = 0; i < files_.size(); ++i) {
        path_to_file_idx_[files_[i].path] = i;
    }
}

const FileInfo* Toc::find_file(std::string_view path) const {
    const std::string norm = normalize_vpath(path);
    auto it = path_to_file_idx_.find(norm);
    if (it == path_to_file_idx_.end()) return nullptr;
    return find_entry(files_[it->second].entry_index);
}

const FileInfo* Toc::find_entry(uint32_t entry_index) const {
    auto it = entries_.find(entry_index);
    return (it == entries_.end()) ? nullptr : &it->second;
}

void Toc::upsert_file(std::string_view path, const FileInfo& info) {
    const std::string norm = normalize_vpath(path);
    entries_[info.entry_index] = info;
    auto it = path_to_file_idx_.find(norm);
    if (it != path_to_file_idx_.end()) {
        files_[it->second].entry_index = info.entry_index;
    } else {
        path_to_file_idx_[norm] = files_.size();
        files_.push_back(FileNode{norm, info.entry_index});
    }
}

bool Toc::remove_file(std::string_view path) {
    const std::string norm = normalize_vpath(path);
    auto it = path_to_file_idx_.find(norm);
    if (it == path_to_file_idx_.end()) return false;
    files_.erase(files_.begin() + static_cast<std::ptrdiff_t>(it->second));
    rebuild_indices();
    return true;
}

uint32_t Toc::allocate_entry_index() const {
    uint32_t max_id = 11u;
    for (const auto& [id, _] : entries_) {
        if (id > max_id) max_id = id;
    }
    return max_id + 1u;
}

} // namespace gt6vol
