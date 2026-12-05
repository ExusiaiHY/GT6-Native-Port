// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "gt6vol_crypto.hpp"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace gt6vol {

inline constexpr uint32_t kVolHeaderMagic = 0x5B745162u; // "[tQb"
inline constexpr uint32_t kTocMagic       = 0x5B74516Eu; // "[tQn"
inline constexpr size_t   kVolHeaderSize  = 0xA0u;       // 160 bytes
inline constexpr uint64_t kVolSectorSize  = 0x800u;      // 2048 bytes

struct VolHeader {
    uint32_t magic = kVolHeaderMagic;
    uint32_t toc_entry_index = 11u;
    uint32_t toc_comp_size = 0u;
    uint32_t toc_exp_size = 0u;
    uint64_t serial = 0u;
    uint64_t total_volume_size = 0u;
    std::string title_id = "GT6-PISCINAS-323419048";

    // Encrypted 0xA0-byte header <-> VolHeader.
    static bool parse_encrypted(const uint8_t raw[kVolHeaderSize], const VolKeyset& ks,
                                VolHeader& out, std::string* err = nullptr);
    std::array<uint8_t, kVolHeaderSize> serialize_encrypted(const VolKeyset& ks) const;

    // Byte offset in GT.VOL where sector 0 of file payload data starts.
    uint64_t data_base_offset() const {
        return (kVolSectorSize + static_cast<uint64_t>(toc_comp_size) + (kVolSectorSize - 1u)) &
               ~(kVolSectorSize - 1u);
    }
};

struct FileInfo {
    uint8_t  flags = 0;         // bit 0 (0x01): PS2ZIP compressed
    uint32_t entry_index = 0;   // unique payload ID & cipher seed
    uint32_t comp_size = 0;     // byte size stored in GT.VOL / PDIPFS
    uint32_t exp_size = 0;      // uncompressed byte size (== comp_size if uncompressed)
    uint32_t sector_offset = 0; // sector index relative to data_base_offset() (GT.VOL)

    bool is_compressed() const { return (flags & 1u) != 0u; }
};

struct FileNode {
    std::string path;           // normalized virtual path without leading '/', e.g. "car/0001/0001/info"
    uint32_t    entry_index = 0;
};

// In-memory representation of a GTFS2 Table of Contents ("[tQn").
class Toc {
public:
    // Parse an uncompressed "[tQn" TOC blob.
    static bool parse(const uint8_t* data, size_t len, Toc& out, std::string* err = nullptr);

    // Serialize into an uncompressed "[tQn" TOC blob with valid GT6-searchable B-Trees.
    std::vector<uint8_t> serialize() const;

    // Fast O(1) lookup by virtual path (leading '/' optional).
    const FileInfo* find_file(std::string_view path) const;
    const FileInfo* find_entry(uint32_t entry_index) const;

    // Verify O(log N) B-Tree search on a serialized TOC blob for a given virtual path
    // (mirrors GT6's own B-Tree traversal for round-trip verification).
    static std::optional<FileInfo> btree_lookup(const uint8_t* toc_data, size_t toc_len,
                                                std::string_view path);

    // Mutators for building / patching a TOC.
    void clear();
    void upsert_file(std::string_view path, const FileInfo& info);
    bool remove_file(std::string_view path);
    uint32_t allocate_entry_index() const;
    void rebuild_indices();

    const std::vector<FileNode>& files() const { return files_; }
    const std::unordered_map<uint32_t, FileInfo>& entries() const { return entries_; }
    uint32_t dir_count() const { return dir_count_; }

private:
    std::vector<FileNode> files_;
    std::unordered_map<uint32_t, FileInfo> entries_;
    std::unordered_map<std::string, size_t> path_to_file_idx_;
    uint32_t dir_count_ = 1;
};

// Varint helpers (exposed for unit testing).
bool read_varint(const uint8_t* buf, size_t len, size_t& pos, uint64_t& out);
void write_varint(std::vector<uint8_t>& out, uint64_t v);

} // namespace gt6vol
