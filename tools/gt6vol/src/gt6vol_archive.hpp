// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "gt6vol_crypto.hpp"
#include "gt6vol_toc.hpp"

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace gt6vol {

enum class ArchiveKind {
    None,
    VolFile,   // Single GT.VOL container file
    PdipfsDir, // Scrambled PDIPFS directory tree
};

struct ExtractOptions {
    std::string filter_substr; // optional substring match on virtual path
    int threads = 0;           // 0 = auto hardware_concurrency
    bool overwrite = true;
    std::function<void(size_t done, size_t total, std::string_view current)> progress;
};

struct ExtractStats {
    size_t files_matched = 0;
    size_t files_extracted = 0;
    size_t files_failed = 0;
    uint64_t bytes_written = 0;
};

struct PackOptions {
    VolKeyset keyset = kKeysetGT6;
    bool compress = true;
    int compress_level = 6;
    uint64_t serial = 0; // 0 = auto timestamp or preserve base serial + 1
    std::string title_id = "GT6-PISCINAS-323419048";
    bool deduplicate = true;
    bool write_bdmark = true; // for pack_pdipfs: create sibling PDIPFS_bdmark markers
};

// Thread-safe random-access reader for both GT.VOL files and PDIPFS directories.
class VolArchive {
public:
    VolArchive();
    ~VolArchive();
    VolArchive(VolArchive&&) noexcept;
    VolArchive& operator=(VolArchive&&) noexcept;
    VolArchive(const VolArchive&) = delete;
    VolArchive& operator=(const VolArchive&) = delete;

    // Auto-detects GT.VOL file vs PDIPFS directory.
    static bool open(const std::filesystem::path& path, VolArchive& out,
                     const VolKeyset& keyset = kKeysetGT6, std::string* err = nullptr);

    void close();
    bool is_open() const { return kind_ != ArchiveKind::None; }
    ArchiveKind kind() const { return kind_; }
    const std::filesystem::path& path() const { return path_; }
    const VolKeyset& keyset() const { return keyset_; }
    const VolHeader& header() const { return header_; }
    const Toc& toc() const { return toc_; }
    uint64_t file_size() const { return vol_file_size_; }

    // Read raw encrypted bytes from GT.VOL at arbitrary 64-bit byte offset (VolFile mode).
    bool read_raw_vol(uint64_t offset, uint8_t* dst, size_t len, std::string* err = nullptr) const;

    // Read, decrypt, and (if compressed) PS2ZIP-decompress a file by entry_index or virtual path.
    bool read_entry(uint32_t entry_index, std::vector<uint8_t>& out, std::string* err = nullptr) const;
    bool read_file(std::string_view virtual_path, std::vector<uint8_t>& out, std::string* err = nullptr) const;

    // Extract matching files in parallel to `out_dir`.
    bool extract(const std::filesystem::path& out_dir, const ExtractOptions& opts,
                 ExtractStats* stats = nullptr, std::string* err = nullptr) const;

    // Build a complete, standalone GTFS2 GT.VOL container from a directory of loose files.
    static bool build_vol_from_dir(const std::filesystem::path& input_dir,
                                   const std::filesystem::path& out_vol,
                                   const PackOptions& opts = {},
                                   std::string* err = nullptr);

    // Patch an existing GT.VOL with loose files from `mod_dir`, streaming unchanged payloads
    // directly from `base_vol` without decompressing/recompressing untouched entries.
    static bool patch_vol(const std::filesystem::path& base_vol,
                          const std::filesystem::path& mod_dir,
                          const std::filesystem::path& out_vol,
                          const PackOptions& opts = {},
                          std::string* err = nullptr);

    // Build or incrementally patch a PDIPFS directory tree (plus optional PDIPFS_bdmark)
    // using `base_archive` (GT.VOL or existing PDIPFS) + loose files in `mod_dir`.
    static bool pack_pdipfs(const std::filesystem::path& base_archive,
                            const std::filesystem::path& mod_dir,
                            const std::filesystem::path& out_pdipfs_dir,
                            const PackOptions& opts = {},
                            std::string* err = nullptr);

private:
    struct PlatformFile;
    ArchiveKind kind_ = ArchiveKind::None;
    std::filesystem::path path_;
    VolKeyset keyset_ = kKeysetGT6;
    VolHeader header_{};
    Toc toc_;
    uint64_t vol_file_size_ = 0;
    std::unique_ptr<PlatformFile> file_;
};

} // namespace gt6vol
