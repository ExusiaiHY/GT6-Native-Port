// SPDX-License-Identifier: GPL-2.0-or-later
// gt6vol — Native, zero-dependency C++20 CLI for Gran Turismo 6 GT.VOL & PDIPFS archives.

#include "gt6vol_archive.hpp"
#include "gt6vol_crypto.hpp"
#include "gt6vol_toc.hpp"
#include "gt6vol_zip.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <string_view>
#include <vector>

namespace fs = std::filesystem;

namespace {

void print_usage(FILE* f = stderr) {
    std::fprintf(f,
        "gt6vol — Native C++20 Gran Turismo 6 GT.VOL & PDIPFS toolchain\n\n"
        "Usage:\n"
        "  gt6vol info <vol-or-pdipfs>\n"
        "  gt6vol list <vol-or-pdipfs> [--filter <substr>] [--json]\n"
        "  gt6vol extract <vol-or-pdipfs> <out-dir> [--filter <substr>] [--threads N] [--no-overwrite]\n"
        "  gt6vol extract-file <vol-or-pdipfs> <internal-path> <out-file|->\n"
        "  gt6vol pack-vol <in-dir> <out-vol> [--no-compress] [--level 1..9] [--serial N] [--no-dedup] [--title <id>]\n"
        "  gt6vol patch-vol <base-vol> <mod-dir> <out-vol> [--no-compress] [--level 1..9] [--serial N]\n"
        "  gt6vol pack-pdipfs <base-vol-or-pdipfs> <mod-dir> <out-pdipfs> [--no-compress] [--level 1..9] [--serial N] [--no-bdmark]\n"
        "  gt6vol path-id <entry-index | scrambled-path>\n"
        "  gt6vol verify <vol-or-pdipfs> [--sample N | --all] [--filter <substr>]\n");
}

std::string json_escape(std::string_view s) {
    std::string out;
    out.reserve(s.size() + 4);
    for (unsigned char c : s) {
        switch (c) {
            case '"':  out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20u) {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", c);
                    out += buf;
                } else {
                    out.push_back(static_cast<char>(c));
                }
        }
    }
    return out;
}

bool parse_u64(const char* s, uint64_t& out) {
    if (!s || !*s) return false;
    char* end = nullptr;
    unsigned long long v = std::strtoull(s, &end, 0);
    if (!end || *end != '\0') return false;
    out = static_cast<uint64_t>(v);
    return true;
}

std::string format_bytes(uint64_t b) {
    char buf[64];
    if (b >= (1ULL << 30)) {
        std::snprintf(buf, sizeof(buf), "%.3f GiB (%" PRIu64 " B)",
                      static_cast<double>(b) / static_cast<double>(1ULL << 30), b);
    } else if (b >= (1ULL << 20)) {
        std::snprintf(buf, sizeof(buf), "%.2f MiB (%" PRIu64 " B)",
                      static_cast<double>(b) / static_cast<double>(1ULL << 20), b);
    } else if (b >= (1ULL << 10)) {
        std::snprintf(buf, sizeof(buf), "%.2f KiB (%" PRIu64 " B)",
                      static_cast<double>(b) / static_cast<double>(1ULL << 10), b);
    } else {
        std::snprintf(buf, sizeof(buf), "%" PRIu64 " B", b);
    }
    return buf;
}

int cmd_info(int argc, char** argv) {
    if (argc < 3) {
        std::fprintf(stderr, "Usage: gt6vol info <vol-or-pdipfs>\n");
        return 2;
    }
    gt6vol::VolArchive arch;
    std::string err;
    if (!gt6vol::VolArchive::open(argv[2], arch, gt6vol::kKeysetGT6, &err)) {
        std::fprintf(stderr, "error: %s\n", err.c_str());
        return 1;
    }

    const auto& hdr = arch.header();
    const auto& toc = arch.toc();
    size_t comp_entries = 0;
    size_t raw_entries = 0;
    uint64_t sum_comp = 0;
    uint64_t sum_exp = 0;
    uint64_t max_end = hdr.data_base_offset();
    for (const auto& kv : toc.entries()) {
        const auto& fi = kv.second;
        if (fi.is_compressed()) ++comp_entries;
        else ++raw_entries;
        sum_comp += fi.comp_size;
        sum_exp += fi.exp_size;
        uint64_t end = hdr.data_base_offset() +
                       static_cast<uint64_t>(fi.sector_offset) * gt6vol::kVolSectorSize +
                       fi.comp_size;
        end = (end + gt6vol::kVolSectorSize - 1u) & ~(gt6vol::kVolSectorSize - 1u);
        if (end > max_end) max_end = end;
    }

    std::printf("Archive kind      : %s\n",
                arch.kind() == gt6vol::ArchiveKind::VolFile ? "GT.VOL (container)" : "PDIPFS (directory)");
    std::printf("Path              : %s\n", arch.path().string().c_str());
    std::printf("Header magic      : 0x%08X\n", hdr.magic);
    std::printf("Title ID          : %s\n", hdr.title_id.c_str());
    std::printf("Serial            : %" PRIu64 "\n", hdr.serial);
    std::printf("TOC entry index   : %u (PDIPFS %s)\n", hdr.toc_entry_index,
                gt6vol::pdipfs_entry_to_path(hdr.toc_entry_index).c_str());
    std::printf("TOC size          : %u compressed -> %u expanded bytes\n",
                hdr.toc_comp_size, hdr.toc_exp_size);
    std::printf("Data base offset  : 0x%" PRIX64 " (%" PRIu64 ")\n",
                hdr.data_base_offset(), hdr.data_base_offset());
    std::printf("Declared vol size : %s\n", format_bytes(hdr.total_volume_size).c_str());
    if (arch.kind() == gt6vol::ArchiveKind::VolFile) {
        std::printf("Actual file size  : %s\n", format_bytes(arch.file_size()).c_str());
        std::printf("Max payload end   : %s\n", format_bytes(max_end).c_str());
    }
    std::printf("Directories       : %u\n", toc.dir_count());
    std::printf("Virtual paths     : %zu\n", toc.files().size());
    std::printf("Unique entries    : %zu (%zu PS2ZIP compressed, %zu uncompressed)\n",
                toc.entries().size(), comp_entries, raw_entries);
    std::printf("Unique payload    : %s stored -> %s expanded\n",
                format_bytes(sum_comp).c_str(), format_bytes(sum_exp).c_str());
    return 0;
}

int cmd_list(int argc, char** argv) {
    if (argc < 3) {
        std::fprintf(stderr, "Usage: gt6vol list <vol-or-pdipfs> [--filter <substr>] [--json]\n");
        return 2;
    }
    std::string filter;
    bool as_json = false;
    for (int i = 3; i < argc; ++i) {
        std::string_view arg = argv[i];
        if (arg == "--filter" && i + 1 < argc) {
            filter = argv[++i];
        } else if (arg == "--json") {
            as_json = true;
        } else {
            std::fprintf(stderr, "Unknown option: %s\n", argv[i]);
            return 2;
        }
    }

    gt6vol::VolArchive arch;
    std::string err;
    if (!gt6vol::VolArchive::open(argv[2], arch, gt6vol::kKeysetGT6, &err)) {
        std::fprintf(stderr, "error: %s\n", err.c_str());
        return 1;
    }

    const auto& toc = arch.toc();
    if (as_json) {
        std::printf("[\n");
    }
    bool first = true;
    for (const auto& node : toc.files()) {
        if (!filter.empty() && node.path.find(filter) == std::string::npos) continue;
        const auto* fi = toc.find_entry(node.entry_index);
        if (!fi) continue;
        std::string pdipfs = gt6vol::pdipfs_entry_to_path(fi->entry_index);
        if (as_json) {
            if (!first) std::printf(",\n");
            first = false;
            std::printf("  {\"path\":\"%s\",\"entry\":%u,\"pdipfs\":\"%s\",\"compressed\":%s,"
                        "\"comp_size\":%u,\"exp_size\":%u,\"sector\":%u}",
                        json_escape(node.path).c_str(), fi->entry_index, pdipfs.c_str(),
                        fi->is_compressed() ? "true" : "false",
                        fi->comp_size, fi->exp_size, fi->sector_offset);
        } else {
            std::printf("%6u  %-7s  %c  %10u  %10u  0x%07X  %s\n",
                        fi->entry_index, pdipfs.c_str(),
                        fi->is_compressed() ? 'Z' : 'R',
                        fi->comp_size, fi->exp_size, fi->sector_offset,
                        node.path.c_str());
        }
    }
    if (as_json) {
        std::printf("\n]\n");
    }
    return 0;
}

int cmd_extract(int argc, char** argv) {
    if (argc < 4) {
        std::fprintf(stderr, "Usage: gt6vol extract <vol-or-pdipfs> <out-dir> [--filter <substr>] [--threads N] [--no-overwrite]\n");
        return 2;
    }
    gt6vol::ExtractOptions opts;
    for (int i = 4; i < argc; ++i) {
        std::string_view arg = argv[i];
        if (arg == "--filter" && i + 1 < argc) {
            opts.filter_substr = argv[++i];
        } else if (arg == "--threads" && i + 1 < argc) {
            opts.threads = std::atoi(argv[++i]);
        } else if (arg == "--no-overwrite") {
            opts.overwrite = false;
        } else {
            std::fprintf(stderr, "Unknown option: %s\n", argv[i]);
            return 2;
        }
    }

    gt6vol::VolArchive arch;
    std::string err;
    if (!gt6vol::VolArchive::open(argv[2], arch, gt6vol::kKeysetGT6, &err)) {
        std::fprintf(stderr, "error: %s\n", err.c_str());
        return 1;
    }

    auto t0 = std::chrono::steady_clock::now();
    std::atomic<size_t> last_printed{0};
    opts.progress = [&](size_t done, size_t total, std::string_view current) {
        size_t prev = last_printed.load(std::memory_order_relaxed);
        if (done == total || done - prev >= 250 || total <= 20) {
            if (last_printed.compare_exchange_strong(prev, done)) {
                std::fprintf(stderr, "\r[%zu/%zu] %.*s\033[K", done, total,
                             static_cast<int>(current.size()), current.data());
            }
        }
    };

    gt6vol::ExtractStats stats;
    bool ok = arch.extract(argv[3], opts, &stats, &err);
    std::fprintf(stderr, "\n");

    auto t1 = std::chrono::steady_clock::now();
    double sec = std::chrono::duration<double>(t1 - t0).count();
    double mb_s = sec > 0.0 ? (static_cast<double>(stats.bytes_written) / (1024.0 * 1024.0)) / sec : 0.0;

    std::printf("Extracted %zu / %zu files (%zu failed), %s in %.2fs (%.1f MiB/s)\n",
                stats.files_extracted, stats.files_matched, stats.files_failed,
                format_bytes(stats.bytes_written).c_str(), sec, mb_s);
    if (!ok) {
        std::fprintf(stderr, "error: %s\n", err.c_str());
        return 1;
    }
    return 0;
}

int cmd_extract_file(int argc, char** argv) {
    if (argc < 5) {
        std::fprintf(stderr, "Usage: gt6vol extract-file <vol-or-pdipfs> <internal-path> <out-file|->\n");
        return 2;
    }
    gt6vol::VolArchive arch;
    std::string err;
    if (!gt6vol::VolArchive::open(argv[2], arch, gt6vol::kKeysetGT6, &err)) {
        std::fprintf(stderr, "error: %s\n", err.c_str());
        return 1;
    }
    std::vector<uint8_t> data;
    if (!arch.read_file(argv[3], data, &err)) {
        std::fprintf(stderr, "error: %s\n", err.c_str());
        return 1;
    }
    if (std::string_view(argv[4]) == "-") {
        if (!data.empty()) {
            std::fwrite(data.data(), 1, data.size(), stdout);
        }
        return 0;
    }
    fs::path out_p(argv[4]);
    std::error_code ec;
    if (out_p.has_parent_path()) fs::create_directories(out_p.parent_path(), ec);
    std::ofstream ofs(out_p, std::ios::binary | std::ios::trunc);
    if (!ofs) {
        std::fprintf(stderr, "error: cannot create %s\n", argv[4]);
        return 1;
    }
    if (!data.empty()) {
        ofs.write(reinterpret_cast<const char*>(data.data()), static_cast<std::streamsize>(data.size()));
    }
    if (!ofs) {
        std::fprintf(stderr, "error: write failed for %s\n", argv[4]);
        return 1;
    }
    std::fprintf(stderr, "Wrote %zu bytes -> %s\n", data.size(), argv[4]);
    return 0;
}

bool parse_pack_flags(int start_idx, int argc, char** argv, gt6vol::PackOptions& opts) {
    for (int i = start_idx; i < argc; ++i) {
        std::string_view arg = argv[i];
        if (arg == "--no-compress") {
            opts.compress = false;
        } else if (arg == "--level" && i + 1 < argc) {
            opts.compress_level = std::atoi(argv[++i]);
        } else if (arg == "--serial" && i + 1 < argc) {
            if (!parse_u64(argv[++i], opts.serial)) {
                std::fprintf(stderr, "Invalid --serial value\n");
                return false;
            }
        } else if (arg == "--no-dedup") {
            opts.deduplicate = false;
        } else if (arg == "--no-bdmark") {
            opts.write_bdmark = false;
        } else if (arg == "--title" && i + 1 < argc) {
            opts.title_id = argv[++i];
        } else {
            std::fprintf(stderr, "Unknown option: %s\n", argv[i]);
            return false;
        }
    }
    return true;
}

int cmd_pack_vol(int argc, char** argv) {
    if (argc < 4) {
        std::fprintf(stderr, "Usage: gt6vol pack-vol <in-dir> <out-vol> [options]\n");
        return 2;
    }
    gt6vol::PackOptions opts;
    if (!parse_pack_flags(4, argc, argv, opts)) return 2;

    auto t0 = std::chrono::steady_clock::now();
    std::string err;
    if (!gt6vol::VolArchive::build_vol_from_dir(argv[2], argv[3], opts, &err)) {
        std::fprintf(stderr, "error: %s\n", err.c_str());
        return 1;
    }
    auto t1 = std::chrono::steady_clock::now();
    std::error_code ec;
    uint64_t sz = fs::file_size(argv[3], ec);
    std::printf("Built GT.VOL -> %s (%s) in %.2fs\n", argv[3], format_bytes(sz).c_str(),
                std::chrono::duration<double>(t1 - t0).count());
    return 0;
}

int cmd_patch_vol(int argc, char** argv) {
    if (argc < 5) {
        std::fprintf(stderr, "Usage: gt6vol patch-vol <base-vol> <mod-dir> <out-vol> [options]\n");
        return 2;
    }
    gt6vol::PackOptions opts;
    if (!parse_pack_flags(5, argc, argv, opts)) return 2;

    auto t0 = std::chrono::steady_clock::now();
    std::string err;
    if (!gt6vol::VolArchive::patch_vol(argv[2], argv[3], argv[4], opts, &err)) {
        std::fprintf(stderr, "error: %s\n", err.c_str());
        return 1;
    }
    auto t1 = std::chrono::steady_clock::now();
    std::error_code ec;
    uint64_t sz = fs::file_size(argv[4], ec);
    std::printf("Patched GT.VOL -> %s (%s) in %.2fs\n", argv[4], format_bytes(sz).c_str(),
                std::chrono::duration<double>(t1 - t0).count());
    return 0;
}

int cmd_pack_pdipfs(int argc, char** argv) {
    if (argc < 5) {
        std::fprintf(stderr, "Usage: gt6vol pack-pdipfs <base-vol-or-pdipfs> <mod-dir> <out-pdipfs> [options]\n");
        return 2;
    }
    gt6vol::PackOptions opts;
    if (!parse_pack_flags(5, argc, argv, opts)) return 2;

    auto t0 = std::chrono::steady_clock::now();
    std::string err;
    if (!gt6vol::VolArchive::pack_pdipfs(argv[2], argv[3], argv[4], opts, &err)) {
        std::fprintf(stderr, "error: %s\n", err.c_str());
        return 1;
    }
    auto t1 = std::chrono::steady_clock::now();
    std::printf("Packed PDIPFS -> %s in %.2fs\n", argv[4],
                std::chrono::duration<double>(t1 - t0).count());
    return 0;
}

int cmd_path_id(int argc, char** argv) {
    if (argc < 3) {
        std::fprintf(stderr, "Usage: gt6vol path-id <entry-index | scrambled-path>\n");
        return 2;
    }
    uint64_t idx = 0;
    if (parse_u64(argv[2], idx) && idx <= 0xFFFFFFFFULL) {
        std::string p = gt6vol::pdipfs_entry_to_path(static_cast<uint32_t>(idx));
        std::printf("%" PRIu64 " -> %s\n", idx, p.c_str());
        return 0;
    }
    auto rev = gt6vol::pdipfs_path_to_entry(argv[2]);
    if (!rev) {
        std::fprintf(stderr, "error: invalid entry index or PDIPFS scrambled path '%s'\n", argv[2]);
        return 1;
    }
    std::printf("%s -> %u\n", argv[2], *rev);
    return 0;
}

int cmd_verify(int argc, char** argv) {
    if (argc < 3) {
        std::fprintf(stderr, "Usage: gt6vol verify <vol-or-pdipfs> [--sample N | --all] [--filter <substr>]\n");
        return 2;
    }
    size_t sample_count = 100;
    bool verify_all = false;
    std::string filter;
    for (int i = 3; i < argc; ++i) {
        std::string_view arg = argv[i];
        if (arg == "--all") {
            verify_all = true;
        } else if (arg == "--sample" && i + 1 < argc) {
            uint64_t n = 0;
            if (!parse_u64(argv[++i], n) || n == 0) {
                std::fprintf(stderr, "Invalid --sample value\n");
                return 2;
            }
            sample_count = static_cast<size_t>(n);
        } else if (arg == "--filter" && i + 1 < argc) {
            filter = argv[++i];
        } else {
            std::fprintf(stderr, "Unknown option: %s\n", argv[i]);
            return 2;
        }
    }

    gt6vol::VolArchive arch;
    std::string err;
    if (!gt6vol::VolArchive::open(argv[2], arch, gt6vol::kKeysetGT6, &err)) {
        std::fprintf(stderr, "error: %s\n", err.c_str());
        return 1;
    }

    // Load original raw decompressed TOC bytes so we also verify O(log N) B-Tree lookup
    // directly against the archive's on-disk TOC structure.
    std::vector<uint8_t> raw_toc_enc(arch.header().toc_comp_size);
    bool have_raw_toc = false;
    if (arch.kind() == gt6vol::ArchiveKind::VolFile) {
        have_raw_toc = arch.read_raw_vol(gt6vol::kVolSectorSize, raw_toc_enc.data(), raw_toc_enc.size(), &err);
    } else {
        fs::path toc_p = arch.path() / gt6vol::pdipfs_entry_to_path(arch.header().toc_entry_index);
        std::ifstream ifs(toc_p, std::ios::binary);
        if (ifs && ifs.read(reinterpret_cast<char*>(raw_toc_enc.data()),
                            static_cast<std::streamsize>(raw_toc_enc.size()))) {
            have_raw_toc = true;
        }
    }
    std::vector<uint8_t> raw_toc;
    if (have_raw_toc) {
        gt6vol::StreamCipher toc_cipher(arch.keyset(), arch.header().toc_entry_index);
        toc_cipher.apply_inplace(raw_toc_enc.data(), raw_toc_enc.size(), 0);
        if (!gt6vol::ps2zip_decompress(raw_toc_enc.data(), raw_toc_enc.size(), raw_toc, &err)) {
            std::fprintf(stderr, "error: TOC PS2ZIP decompress failed: %s\n", err.c_str());
            return 1;
        }
    }

    std::vector<size_t> candidates;
    const auto& files = arch.toc().files();
    for (size_t i = 0; i < files.size(); ++i) {
        if (!filter.empty() && files[i].path.find(filter) == std::string::npos) continue;
        candidates.push_back(i);
    }

    std::vector<size_t> selected;
    if (verify_all || candidates.size() <= sample_count) {
        selected = candidates;
    } else {
        // Uniform stride across entire sorted TOC (exercises every B-Tree leaf & sector range).
        selected.reserve(sample_count);
        for (size_t k = 0; k < sample_count; ++k) {
            size_t idx = (k * (candidates.size() - 1)) / (sample_count - 1);
            selected.push_back(candidates[idx]);
        }
    }

    size_t passed = 0;
    size_t skipped_sparse = 0;
    size_t failed = 0;
    uint64_t verified_bytes = 0;
    auto t0 = std::chrono::steady_clock::now();

    for (size_t idx : selected) {
        const auto& node = files[idx];
        const auto* expected = arch.toc().find_entry(node.entry_index);
        if (!expected) {
            std::fprintf(stderr, "FAIL [missing FileInfo]: %s (entry %u)\n", node.path.c_str(), node.entry_index);
            ++failed;
            continue;
        }
        if (!raw_toc.empty()) {
            auto btree_res = gt6vol::Toc::btree_lookup(raw_toc.data(), raw_toc.size(), node.path);
            if (!btree_res || btree_res->entry_index != expected->entry_index ||
                btree_res->comp_size != expected->comp_size ||
                btree_res->exp_size != expected->exp_size ||
                btree_res->sector_offset != expected->sector_offset) {
                std::fprintf(stderr, "FAIL [B-Tree mismatch]: %s (entry %u)\n", node.path.c_str(), node.entry_index);
                ++failed;
                continue;
            }
        }
        if (arch.kind() == gt6vol::ArchiveKind::PdipfsDir) {
            std::error_code ec;
            fs::path ep = arch.path() / gt6vol::pdipfs_entry_to_path(node.entry_index);
            if (!fs::is_regular_file(ep, ec)) {
                // Sparse HDD PDIPFS overlay: TOC entry verified via B-Tree; payload resides on BDVD GT.VOL.
                ++skipped_sparse;
                continue;
            }
        }
        std::vector<uint8_t> payload;
        if (!arch.read_entry(node.entry_index, payload, &err)) {
            std::fprintf(stderr, "FAIL [read/decompress]: %s (%s)\n", node.path.c_str(), err.c_str());
            ++failed;
            continue;
        }
        if (payload.size() != expected->exp_size) {
            std::fprintf(stderr, "FAIL [size mismatch]: %s got %zu expected %u\n",
                         node.path.c_str(), payload.size(), expected->exp_size);
            ++failed;
            continue;
        }
        verified_bytes += payload.size();
        ++passed;
    }

    auto t1 = std::chrono::steady_clock::now();
    if (skipped_sparse > 0) {
        std::printf("Verified %zu payload(s) + %zu sparse BDVD TOC entries (%zu failed), %s checked (B-Tree + cipher + PS2ZIP) in %.2fs\n",
                    passed, skipped_sparse, failed, format_bytes(verified_bytes).c_str(),
                    std::chrono::duration<double>(t1 - t0).count());
    } else {
        std::printf("Verified %zu / %zu files (%zu failed), %s checked (B-Tree + cipher + PS2ZIP) in %.2fs\n",
                    passed, selected.size(), failed, format_bytes(verified_bytes).c_str(),
                    std::chrono::duration<double>(t1 - t0).count());
    }
    return failed == 0 ? 0 : 1;
}

} // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        print_usage();
        return 2;
    }
    std::string_view cmd = argv[1];
    if (cmd == "-h" || cmd == "--help" || cmd == "help") {
        print_usage(stdout);
        return 0;
    }
    if (cmd == "info")         return cmd_info(argc, argv);
    if (cmd == "list")         return cmd_list(argc, argv);
    if (cmd == "extract")      return cmd_extract(argc, argv);
    if (cmd == "extract-file") return cmd_extract_file(argc, argv);
    if (cmd == "pack-vol")     return cmd_pack_vol(argc, argv);
    if (cmd == "patch-vol")    return cmd_patch_vol(argc, argv);
    if (cmd == "pack-pdipfs")  return cmd_pack_pdipfs(argc, argv);
    if (cmd == "path-id")      return cmd_path_id(argc, argv);
    if (cmd == "verify")       return cmd_verify(argc, argv);

    std::fprintf(stderr, "Unknown command: %s\n", argv[1]);
    print_usage();
    return 2;
}
