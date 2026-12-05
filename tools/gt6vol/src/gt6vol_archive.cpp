// SPDX-License-Identifier: GPL-2.0-or-later
#include "gt6vol_archive.hpp"
#include "gt6vol_zip.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <fstream>
#include <mutex>
#include <thread>
#include <unordered_map>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace gt6vol {

struct VolArchive::PlatformFile {
#ifdef _WIN32
    HANDLE handle = INVALID_HANDLE_VALUE;
    ~PlatformFile() {
        if (handle != INVALID_HANDLE_VALUE) CloseHandle(handle);
    }
    bool open_ro(const std::filesystem::path& p, uint64_t& out_size, std::string* err) {
        handle = CreateFileW(p.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                             nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (handle == INVALID_HANDLE_VALUE) {
            if (err) *err = "Failed to open file: " + p.string();
            return false;
        }
        LARGE_INTEGER sz{};
        if (!GetFileSizeEx(handle, &sz)) {
            if (err) *err = "GetFileSizeEx failed: " + p.string();
            return false;
        }
        out_size = static_cast<uint64_t>(sz.QuadPart);
        return true;
    }
    bool pread_exact(uint64_t offset, uint8_t* dst, size_t len) const {
        size_t done = 0;
        while (done < len) {
            OVERLAPPED ov{};
            const uint64_t cur = offset + done;
            ov.Offset = static_cast<DWORD>(cur & 0xFFFFFFFFull);
            ov.OffsetHigh = static_cast<DWORD>(cur >> 32);
            const DWORD want = static_cast<DWORD>(std::min<size_t>(len - done, 0x40000000u));
            DWORD got = 0;
            if (!ReadFile(handle, dst + done, want, &got, &ov) || got == 0) return false;
            done += got;
        }
        return true;
    }
#else
    int fd = -1;
    ~PlatformFile() {
        if (fd >= 0) ::close(fd);
    }
    bool open_ro(const std::filesystem::path& p, uint64_t& out_size, std::string* err) {
        fd = ::open(p.c_str(), O_RDONLY);
        if (fd < 0) {
            if (err) *err = "Failed to open file: " + p.string();
            return false;
        }
        struct stat st{};
        if (::fstat(fd, &st) != 0) {
            if (err) *err = "fstat failed: " + p.string();
            return false;
        }
        out_size = static_cast<uint64_t>(st.st_size);
        return true;
    }
    bool pread_exact(uint64_t offset, uint8_t* dst, size_t len) const {
        size_t done = 0;
        while (done < len) {
            const ssize_t r = ::pread(fd, dst + done, len - done, static_cast<off_t>(offset + done));
            if (r <= 0) return false;
            done += static_cast<size_t>(r);
        }
        return true;
    }
#endif
};

namespace {

bool read_whole_file(const std::filesystem::path& p, std::vector<uint8_t>& out, std::string* err = nullptr) {
    std::ifstream ifs(p, std::ios::binary | std::ios::ate);
    if (!ifs) {
        if (err) *err = "Cannot open file for reading: " + p.string();
        return false;
    }
    const auto sz = ifs.tellg();
    if (sz < 0) {
        if (err) *err = "Cannot determine size of: " + p.string();
        return false;
    }
    out.resize(static_cast<size_t>(sz));
    ifs.seekg(0, std::ios::beg);
    if (sz > 0 && !ifs.read(reinterpret_cast<char*>(out.data()), sz)) {
        if (err) *err = "Read error on: " + p.string();
        return false;
    }
    return true;
}

bool write_whole_file(const std::filesystem::path& p, const uint8_t* data, size_t len, std::string* err = nullptr) {
    std::error_code ec;
    if (p.has_parent_path()) std::filesystem::create_directories(p.parent_path(), ec);
    std::ofstream ofs(p, std::ios::binary | std::ios::trunc);
    if (!ofs) {
        if (err) *err = "Cannot open file for writing: " + p.string();
        return false;
    }
    if (len > 0 && !ofs.write(reinterpret_cast<const char*>(data), static_cast<std::streamsize>(len))) {
        if (err) *err = "Write error on: " + p.string();
        return false;
    }
    return true;
}

uint64_t fnv1a64(const uint8_t* p, size_t n) {
    uint64_t h = 14695981039346656037ull;
    for (size_t i = 0; i < n; ++i) {
        h ^= p[i];
        h *= 1099511628211ull;
    }
    return h;
}

uint64_t default_serial_now() {
    // Seconds since 2001-01-01 00:00:00 UTC (GTFS2 convention).
    const std::time_t now = std::time(nullptr);
    constexpr int64_t kEpoch2001 = 978307200ll;
    return (now > kEpoch2001) ? static_cast<uint64_t>(now - kEpoch2001) : 1u;
}

std::string rel_posix_path(const std::filesystem::path& base, const std::filesystem::path& full) {
    std::error_code ec;
    auto rel = std::filesystem::relative(full, base, ec);
    std::string s = rel.generic_string();
    while (!s.empty() && s.front() == '/') s.erase(s.begin());
    return s;
}

void write_zeros(std::ofstream& ofs, size_t count) {
    static constexpr uint8_t kZero[4096]{};
    while (count > 0) {
        const size_t chunk = std::min(count, sizeof(kZero));
        ofs.write(reinterpret_cast<const char*>(kZero), static_cast<std::streamsize>(chunk));
        count -= chunk;
    }
}

bool prepare_payload(const std::vector<uint8_t>& plain, bool try_compress, int level,
                     std::vector<uint8_t>& stored, uint8_t& out_flags, std::string* err) {
    if (try_compress && plain.size() >= 16) {
        std::vector<uint8_t> comp;
        if (!ps2zip_compress(plain.data(), plain.size(), comp, level, err)) return false;
        if (comp.size() < plain.size()) {
            stored = std::move(comp);
            out_flags = 1u;
            return true;
        }
    }
    stored = plain;
    out_flags = 0u;
    return true;
}

} // namespace

VolArchive::VolArchive() = default;
VolArchive::~VolArchive() = default;
VolArchive::VolArchive(VolArchive&&) noexcept = default;
VolArchive& VolArchive::operator=(VolArchive&&) noexcept = default;

void VolArchive::close() {
    file_.reset();
    toc_.clear();
    header_ = {};
    kind_ = ArchiveKind::None;
    path_.clear();
    vol_file_size_ = 0;
}

bool VolArchive::open(const std::filesystem::path& path, VolArchive& out,
                      const VolKeyset& keyset, std::string* err) {
    out.close();
    std::error_code ec;
    if (!std::filesystem::exists(path, ec)) {
        if (err) *err = "Path does not exist: " + path.string();
        return false;
    }
    out.path_ = path;
    out.keyset_ = keyset;

    if (std::filesystem::is_directory(path, ec)) {
        // PDIPFS directory mode: entry 1 ("K/4D") holds the 0xA0-byte encrypted header.
        const auto hdr_path = path / pdipfs_entry_to_path(1u);
        std::vector<uint8_t> raw_hdr;
        if (!read_whole_file(hdr_path, raw_hdr, err) || raw_hdr.size() < kVolHeaderSize) {
            if (err && err->empty()) *err = "Invalid PDIPFS header file: " + hdr_path.string();
            return false;
        }
        if (!VolHeader::parse_encrypted(raw_hdr.data(), keyset, out.header_, err)) return false;

        const auto toc_path = path / pdipfs_entry_to_path(out.header_.toc_entry_index);
        std::vector<uint8_t> raw_toc;
        if (!read_whole_file(toc_path, raw_toc, err)) return false;
        StreamCipher tc(keyset, out.header_.toc_entry_index);
        tc.apply_inplace(raw_toc.data(), raw_toc.size(), 0);

        std::vector<uint8_t> plain_toc;
        if (ps2zip_is_compressed(raw_toc.data(), raw_toc.size())) {
            if (!ps2zip_decompress(raw_toc.data(), raw_toc.size(), plain_toc, err)) return false;
        } else {
            plain_toc = std::move(raw_toc);
        }
        if (!Toc::parse(plain_toc.data(), plain_toc.size(), out.toc_, err)) return false;
        out.kind_ = ArchiveKind::PdipfsDir;
        return true;
    }

    // Single GT.VOL container file mode.
    auto pf = std::make_unique<PlatformFile>();
    uint64_t fsize = 0;
    if (!pf->open_ro(path, fsize, err)) return false;
    if (fsize < kVolSectorSize) {
        if (err) *err = "GT.VOL file too small: " + path.string();
        return false;
    }
    uint8_t raw_hdr[kVolHeaderSize];
    if (!pf->pread_exact(0, raw_hdr, kVolHeaderSize)) {
        if (err) *err = "Failed reading GT.VOL header";
        return false;
    }
    if (!VolHeader::parse_encrypted(raw_hdr, keyset, out.header_, err)) return false;
    if (kVolSectorSize + out.header_.toc_comp_size > fsize) {
        if (err) *err = "GT.VOL TOC extends past end of file";
        return false;
    }
    std::vector<uint8_t> raw_toc(out.header_.toc_comp_size);
    if (!pf->pread_exact(kVolSectorSize, raw_toc.data(), raw_toc.size())) {
        if (err) *err = "Failed reading GT.VOL TOC";
        return false;
    }
    StreamCipher tc(keyset, out.header_.toc_entry_index);
    tc.apply_inplace(raw_toc.data(), raw_toc.size(), 0);

    std::vector<uint8_t> plain_toc;
    if (ps2zip_is_compressed(raw_toc.data(), raw_toc.size())) {
        if (!ps2zip_decompress(raw_toc.data(), raw_toc.size(), plain_toc, err)) return false;
    } else {
        plain_toc = std::move(raw_toc);
    }
    if (!Toc::parse(plain_toc.data(), plain_toc.size(), out.toc_, err)) return false;

    out.vol_file_size_ = fsize;
    out.file_ = std::move(pf);
    out.kind_ = ArchiveKind::VolFile;
    return true;
}

bool VolArchive::read_raw_vol(uint64_t offset, uint8_t* dst, size_t len, std::string* err) const {
    if (kind_ != ArchiveKind::VolFile || !file_) {
        if (err) *err = "read_raw_vol called on non-VolFile archive";
        return false;
    }
    if (offset + len > vol_file_size_) {
        if (err) *err = "read_raw_vol out of bounds";
        return false;
    }
    if (!file_->pread_exact(offset, dst, len)) {
        if (err) *err = "read_raw_vol I/O error";
        return false;
    }
    return true;
}

bool VolArchive::read_entry(uint32_t entry_index, std::vector<uint8_t>& out, std::string* err) const {
    const FileInfo* fi = toc_.find_entry(entry_index);
    if (!fi) {
        if (err) *err = "Entry index not found in TOC: " + std::to_string(entry_index);
        return false;
    }
    std::vector<uint8_t> raw;
    if (kind_ == ArchiveKind::VolFile) {
        raw.resize(fi->comp_size);
        const uint64_t abs_off = header_.data_base_offset() +
                                 static_cast<uint64_t>(fi->sector_offset) * kVolSectorSize;
        if (fi->comp_size > 0 && !read_raw_vol(abs_off, raw.data(), fi->comp_size, err)) return false;
    } else if (kind_ == ArchiveKind::PdipfsDir) {
        const auto fp = path_ / pdipfs_entry_to_path(entry_index);
        if (!read_whole_file(fp, raw, err)) return false;
    } else {
        if (err) *err = "Archive is not open";
        return false;
    }

    StreamCipher cipher(keyset_, entry_index);
    cipher.apply_inplace(raw.data(), raw.size(), 0);

    if (fi->is_compressed() || ps2zip_is_compressed(raw.data(), raw.size())) {
        if (!ps2zip_decompress(raw.data(), raw.size(), out, err)) return false;
        if (fi->exp_size != 0 && out.size() != fi->exp_size) {
            if (err) *err = "Decompressed size mismatch for entry " + std::to_string(entry_index);
            return false;
        }
    } else {
        out = std::move(raw);
    }
    return true;
}

bool VolArchive::read_file(std::string_view virtual_path, std::vector<uint8_t>& out, std::string* err) const {
    const FileInfo* fi = toc_.find_file(virtual_path);
    if (!fi) {
        if (err) *err = "Path not found in TOC: " + std::string(virtual_path);
        return false;
    }
    return read_entry(fi->entry_index, out, err);
}

bool VolArchive::extract(const std::filesystem::path& out_dir, const ExtractOptions& opts,
                         ExtractStats* stats_out, std::string* err) const {
    if (!is_open()) {
        if (err) *err = "Archive is not open";
        return false;
    }

    std::vector<const FileNode*> jobs;
    jobs.reserve(toc_.files().size());
    for (const auto& fn : toc_.files()) {
        if (!opts.filter_substr.empty() && fn.path.find(opts.filter_substr) == std::string::npos) {
            continue;
        }
        jobs.push_back(&fn);
    }

    // Pre-create all unique target parent directories on the main thread to avoid races.
    {
        std::error_code ec;
        std::filesystem::create_directories(out_dir, ec);
        std::unordered_map<std::string, bool> created_dirs;
        for (const auto* fn : jobs) {
            const auto slash = fn->path.rfind('/');
            if (slash != std::string::npos) {
                std::string d = fn->path.substr(0, slash);
                if (created_dirs.emplace(d, true).second) {
                    std::filesystem::create_directories(out_dir / d, ec);
                }
            }
        }
    }

    const int nthreads = std::max(
        1, opts.threads > 0 ? opts.threads : static_cast<int>(std::thread::hardware_concurrency()));
    std::atomic<size_t> next_idx{0};
    std::atomic<size_t> done_cnt{0};
    std::atomic<size_t> ok_cnt{0};
    std::atomic<size_t> fail_cnt{0};
    std::atomic<uint64_t> bytes_cnt{0};
    std::mutex err_mu;
    std::string first_err;

    auto worker = [&]() {
        std::vector<uint8_t> buf;
        for (;;) {
            const size_t i = next_idx.fetch_add(1, std::memory_order_relaxed);
            if (i >= jobs.size()) break;
            const FileNode* fn = jobs[i];
            const auto dst = out_dir / fn->path;
            bool ok = true;
            std::string local_err;
            std::error_code ec;
            if (!opts.overwrite && std::filesystem::exists(dst, ec)) {
                ok_cnt.fetch_add(1, std::memory_order_relaxed);
            } else {
                ok = read_entry(fn->entry_index, buf, &local_err);
                if (ok) ok = write_whole_file(dst, buf.data(), buf.size(), &local_err);
                if (ok) {
                    ok_cnt.fetch_add(1, std::memory_order_relaxed);
                    bytes_cnt.fetch_add(buf.size(), std::memory_order_relaxed);
                } else {
                    fail_cnt.fetch_add(1, std::memory_order_relaxed);
                    std::lock_guard<std::mutex> lk(err_mu);
                    if (first_err.empty()) first_err = fn->path + ": " + local_err;
                }
            }
            const size_t d = done_cnt.fetch_add(1, std::memory_order_relaxed) + 1;
            if (opts.progress && (d % 256 == 0 || d == jobs.size())) {
                std::lock_guard<std::mutex> lk(err_mu);
                opts.progress(d, jobs.size(), fn->path);
            }
        }
    };

    std::vector<std::thread> pool;
    pool.reserve(static_cast<size_t>(nthreads));
    for (int t = 0; t < nthreads; ++t) pool.emplace_back(worker);
    for (auto& th : pool) th.join();

    if (stats_out) {
        stats_out->files_matched = jobs.size();
        stats_out->files_extracted = ok_cnt.load();
        stats_out->files_failed = fail_cnt.load();
        stats_out->bytes_written = bytes_cnt.load();
    }
    if (fail_cnt.load() > 0) {
        if (err) *err = first_err;
        return false;
    }
    return true;
}

bool VolArchive::build_vol_from_dir(const std::filesystem::path& input_dir,
                                    const std::filesystem::path& out_vol,
                                    const PackOptions& opts,
                                    std::string* err) {
    std::error_code ec;
    if (!std::filesystem::is_directory(input_dir, ec)) {
        if (err) *err = "Input directory does not exist: " + input_dir.string();
        return false;
    }

    struct SrcItem {
        std::string vpath;
        std::filesystem::path disk_path;
        uint32_t entry_index = 0;
        uint8_t flags = 0;
        uint32_t comp_size = 0;
        uint32_t exp_size = 0;
        uint32_t sector_offset = 0;
        bool is_dup = false;
    };

    std::vector<SrcItem> items;
    for (const auto& de : std::filesystem::recursive_directory_iterator(input_dir, ec)) {
        if (!de.is_regular_file(ec)) continue;
        std::string vp = rel_posix_path(input_dir, de.path());
        if (vp.empty() || vp.find(".DS_Store") != std::string::npos) continue;
        items.push_back(SrcItem{std::move(vp), de.path()});
    }
    std::sort(items.begin(), items.end(),
              [](const SrcItem& a, const SrcItem& b) { return a.vpath < b.vpath; });

    // Prepare compressed payloads in a temporary payload file so we know exact TOC size first.
    const auto tmp_payload = out_vol.string() + ".payload.tmp";
    std::ofstream pfs(tmp_payload, std::ios::binary | std::ios::trunc);
    if (!pfs) {
        if (err) *err = "Cannot create temporary payload file: " + tmp_payload;
        return false;
    }

    Toc toc;
    uint32_t next_entry = 12u;
    uint32_t cur_sector = 0u;
    // Dedup map: (size, fnv1a64) -> list of (entry_index, disk_path) for exact content verification
    struct DedupRef { uint32_t entry_index; std::filesystem::path disk_path; };
    std::unordered_map<uint64_t, std::vector<DedupRef>> dedup_map;

    std::vector<uint8_t> plain, stored, other;
    for (auto& it : items) {
        if (!read_whole_file(it.disk_path, plain, err)) {
            pfs.close();
            std::filesystem::remove(tmp_payload, ec);
            return false;
        }
        bool matched_dup = false;
        if (opts.deduplicate) {
            const uint64_t h = fnv1a64(plain.data(), plain.size()) ^ (plain.size() * 0x9E3779B97F4A7C15ull);
            auto dit = dedup_map.find(h);
            if (dit != dedup_map.end()) {
                for (const auto& ref : dit->second) {
                    if (read_whole_file(ref.disk_path, other) && other == plain) {
                        it.entry_index = ref.entry_index;
                        it.is_dup = true;
                        matched_dup = true;
                        break;
                    }
                }
            }
            if (!matched_dup) {
                it.entry_index = next_entry++;
                dedup_map[h].push_back(DedupRef{it.entry_index, it.disk_path});
            }
        } else {
            it.entry_index = next_entry++;
        }

        if (matched_dup) {
            const FileInfo* existing = toc.find_entry(it.entry_index);
            toc.upsert_file(it.vpath, *existing);
            continue;
        }

        if (!prepare_payload(plain, opts.compress, opts.compress_level, stored, it.flags, err)) {
            pfs.close();
            std::filesystem::remove(tmp_payload, ec);
            return false;
        }
        it.exp_size = static_cast<uint32_t>(plain.size());
        it.comp_size = static_cast<uint32_t>(stored.size());
        it.sector_offset = cur_sector;

        StreamCipher cipher(opts.keyset, it.entry_index);
        cipher.apply_inplace(stored.data(), stored.size(), 0);
        if (!stored.empty()) {
            pfs.write(reinterpret_cast<const char*>(stored.data()), static_cast<std::streamsize>(stored.size()));
        }
        const size_t rem = stored.size() % kVolSectorSize;
        const size_t pad = (rem == 0 && !stored.empty()) ? 0 : (kVolSectorSize - rem);
        if (stored.empty()) {
            write_zeros(pfs, kVolSectorSize);
            cur_sector += 1u;
        } else {
            if (pad > 0) write_zeros(pfs, pad);
            cur_sector += static_cast<uint32_t>((stored.size() + pad) / kVolSectorSize);
        }

        FileInfo fi{};
        fi.flags = it.flags;
        fi.entry_index = it.entry_index;
        fi.comp_size = it.comp_size;
        fi.exp_size = it.exp_size;
        fi.sector_offset = it.sector_offset;
        toc.upsert_file(it.vpath, fi);
    }
    pfs.close();

    // Serialize, compress, and encrypt TOC.
    const std::vector<uint8_t> toc_plain = toc.serialize();
    std::vector<uint8_t> toc_comp;
    if (!ps2zip_compress(toc_plain.data(), toc_plain.size(), toc_comp, opts.compress_level, err)) {
        std::filesystem::remove(tmp_payload, ec);
        return false;
    }

    VolHeader hdr{};
    hdr.magic = kVolHeaderMagic;
    hdr.toc_entry_index = 11u;
    hdr.toc_comp_size = static_cast<uint32_t>(toc_comp.size());
    hdr.toc_exp_size = static_cast<uint32_t>(toc_plain.size());
    hdr.serial = opts.serial ? opts.serial : default_serial_now();
    hdr.title_id = opts.title_id;

    const uint64_t data_base = hdr.data_base_offset();
    const uint64_t payload_bytes = std::filesystem::file_size(tmp_payload, ec);
    hdr.total_volume_size = data_base + payload_bytes;

    // Encrypt header + TOC and write final GT.VOL.
    const auto enc_hdr = hdr.serialize_encrypted(opts.keyset);
    StreamCipher toc_cipher(opts.keyset, hdr.toc_entry_index);
    toc_cipher.apply_inplace(toc_comp.data(), toc_comp.size(), 0);

    if (out_vol.has_parent_path()) std::filesystem::create_directories(out_vol.parent_path(), ec);
    std::ofstream ofs(out_vol, std::ios::binary | std::ios::trunc);
    if (!ofs) {
        std::filesystem::remove(tmp_payload, ec);
        if (err) *err = "Cannot create output GT.VOL: " + out_vol.string();
        return false;
    }
    // Sector 0: 0xA0-byte header + zero padding to 0x800
    ofs.write(reinterpret_cast<const char*>(enc_hdr.data()), static_cast<std::streamsize>(enc_hdr.size()));
    write_zeros(ofs, kVolSectorSize - enc_hdr.size());
    // Sector 1..: encrypted compressed TOC + padding to data_base
    ofs.write(reinterpret_cast<const char*>(toc_comp.data()), static_cast<std::streamsize>(toc_comp.size()));
    const uint64_t toc_end = kVolSectorSize + toc_comp.size();
    if (data_base > toc_end) write_zeros(ofs, static_cast<size_t>(data_base - toc_end));

    // Stream payload temp file into final GT.VOL in 4 MB chunks.
    {
        std::ifstream ifs(tmp_payload, std::ios::binary);
        std::vector<char> chunk(4u << 20);
        while (ifs) {
            ifs.read(chunk.data(), static_cast<std::streamsize>(chunk.size()));
            const auto got = ifs.gcount();
            if (got > 0) ofs.write(chunk.data(), got);
        }
    }
    ofs.close();
    std::filesystem::remove(tmp_payload, ec);
    return true;
}

bool VolArchive::patch_vol(const std::filesystem::path& base_vol,
                           const std::filesystem::path& mod_dir,
                           const std::filesystem::path& out_vol,
                           const PackOptions& opts,
                           std::string* err) {
    VolArchive base;
    if (!VolArchive::open(base_vol, base, opts.keyset, err)) return false;
    if (base.kind() != ArchiveKind::VolFile) {
        if (err) *err = "patch_vol requires a GT.VOL file as base";
        return false;
    }
    std::error_code ec;
    if (!std::filesystem::is_directory(mod_dir, ec)) {
        if (err) *err = "Mod directory does not exist: " + mod_dir.string();
        return false;
    }

    Toc toc = base.toc();
    const uint64_t base_data_off = base.header().data_base_offset();
    const uint64_t base_data_bytes = base.file_size() - base_data_off;
    uint32_t next_sector = static_cast<uint32_t>((base_data_bytes + kVolSectorSize - 1u) / kVolSectorSize);
    uint32_t next_entry = toc.allocate_entry_index();

    struct ModBlob {
        uint32_t entry_index;
        std::vector<uint8_t> encrypted;
    };
    std::vector<ModBlob> appended;
    std::vector<uint8_t> plain, stored;

    for (const auto& de : std::filesystem::recursive_directory_iterator(mod_dir, ec)) {
        if (!de.is_regular_file(ec)) continue;
        std::string vp = rel_posix_path(mod_dir, de.path());
        if (vp.empty() || vp.find(".DS_Store") != std::string::npos) continue;
        if (!read_whole_file(de.path(), plain, err)) return false;

        uint8_t fl = 0;
        if (!prepare_payload(plain, opts.compress, opts.compress_level, stored, fl, err)) return false;

        const uint32_t eid = next_entry++;
        StreamCipher cipher(opts.keyset, eid);
        cipher.apply_inplace(stored.data(), stored.size(), 0);

        FileInfo fi{};
        fi.flags = fl;
        fi.entry_index = eid;
        fi.comp_size = static_cast<uint32_t>(stored.size());
        fi.exp_size = static_cast<uint32_t>(plain.size());
        fi.sector_offset = next_sector;
        toc.upsert_file(vp, fi);

        const uint32_t sectors = std::max<uint32_t>(
            1u, static_cast<uint32_t>((stored.size() + kVolSectorSize - 1u) / kVolSectorSize));
        next_sector += sectors;
        appended.push_back(ModBlob{eid, std::move(stored)});
    }

    const std::vector<uint8_t> toc_plain = toc.serialize();
    std::vector<uint8_t> toc_comp;
    if (!ps2zip_compress(toc_plain.data(), toc_plain.size(), toc_comp, opts.compress_level, err)) return false;

    VolHeader hdr = base.header();
    hdr.toc_comp_size = static_cast<uint32_t>(toc_comp.size());
    hdr.toc_exp_size = static_cast<uint32_t>(toc_plain.size());
    hdr.serial = opts.serial ? opts.serial : (base.header().serial + 1u);
    const uint64_t new_data_base = hdr.data_base_offset();
    hdr.total_volume_size = new_data_base + static_cast<uint64_t>(next_sector) * kVolSectorSize;

    const auto enc_hdr = hdr.serialize_encrypted(opts.keyset);
    StreamCipher toc_cipher(opts.keyset, hdr.toc_entry_index);
    toc_cipher.apply_inplace(toc_comp.data(), toc_comp.size(), 0);

    if (out_vol.has_parent_path()) std::filesystem::create_directories(out_vol.parent_path(), ec);
    std::ofstream ofs(out_vol, std::ios::binary | std::ios::trunc);
    if (!ofs) {
        if (err) *err = "Cannot create patched GT.VOL: " + out_vol.string();
        return false;
    }
    ofs.write(reinterpret_cast<const char*>(enc_hdr.data()), static_cast<std::streamsize>(enc_hdr.size()));
    write_zeros(ofs, kVolSectorSize - enc_hdr.size());
    ofs.write(reinterpret_cast<const char*>(toc_comp.data()), static_cast<std::streamsize>(toc_comp.size()));
    const uint64_t toc_end = kVolSectorSize + toc_comp.size();
    if (new_data_base > toc_end) write_zeros(ofs, static_cast<size_t>(new_data_base - toc_end));

    // Stream original payload data region directly (zero re-encryption, zero decompression).
    std::vector<uint8_t> buf(4u << 20);
    uint64_t rem = base_data_bytes;
    uint64_t cur = base_data_off;
    while (rem > 0) {
        const size_t chunk = static_cast<size_t>(std::min<uint64_t>(rem, buf.size()));
        if (!base.read_raw_vol(cur, buf.data(), chunk, err)) return false;
        ofs.write(reinterpret_cast<const char*>(buf.data()), static_cast<std::streamsize>(chunk));
        cur += chunk;
        rem -= chunk;
    }
    const size_t base_rem = static_cast<size_t>(base_data_bytes % kVolSectorSize);
    if (base_rem != 0) write_zeros(ofs, kVolSectorSize - base_rem);

    // Append new/overridden encrypted payloads.
    for (const auto& mb : appended) {
        if (!mb.encrypted.empty()) {
            ofs.write(reinterpret_cast<const char*>(mb.encrypted.data()),
                      static_cast<std::streamsize>(mb.encrypted.size()));
        }
        const size_t r = mb.encrypted.size() % kVolSectorSize;
        if (mb.encrypted.empty()) write_zeros(ofs, kVolSectorSize);
        else if (r != 0)          write_zeros(ofs, kVolSectorSize - r);
    }
    return true;
}

bool VolArchive::pack_pdipfs(const std::filesystem::path& base_archive,
                             const std::filesystem::path& mod_dir,
                             const std::filesystem::path& out_pdipfs_dir,
                             const PackOptions& opts,
                             std::string* err) {
    VolArchive base;
    if (!VolArchive::open(base_archive, base, opts.keyset, err)) return false;

    std::error_code ec;
    if (!std::filesystem::is_directory(mod_dir, ec)) {
        if (err) *err = "Mod directory does not exist: " + mod_dir.string();
        return false;
    }
    std::filesystem::create_directories(out_pdipfs_dir, ec);
    const auto bdmark_dir = out_pdipfs_dir.parent_path() / (out_pdipfs_dir.filename().string() + "_bdmark");

    Toc toc = base.toc();
    uint32_t next_entry = toc.allocate_entry_index();
    std::vector<uint8_t> plain, stored;

    for (const auto& de : std::filesystem::recursive_directory_iterator(mod_dir, ec)) {
        if (!de.is_regular_file(ec)) continue;
        std::string vp = rel_posix_path(mod_dir, de.path());
        if (vp.empty() || vp.find(".DS_Store") != std::string::npos) continue;
        if (!read_whole_file(de.path(), plain, err)) return false;

        uint8_t fl = 0;
        if (!prepare_payload(plain, opts.compress, opts.compress_level, stored, fl, err)) return false;

        // Allocate a fresh entry_index so shared/deduplicated base entries aren't clobbered.
        const uint32_t eid = next_entry++;
        StreamCipher cipher(opts.keyset, eid);
        cipher.apply_inplace(stored.data(), stored.size(), 0);

        const std::string rel = pdipfs_entry_to_path(eid);
        if (!write_whole_file(out_pdipfs_dir / rel, stored.data(), stored.size(), err)) return false;
        if (opts.write_bdmark) {
            // Remove any bdmark for this entry so GT6 reads it from HDD PDIPFS rather than BDVD GT.VOL.
            std::filesystem::remove(bdmark_dir / rel, ec);
        }

        FileInfo fi{};
        fi.flags = fl;
        fi.entry_index = eid;
        fi.comp_size = static_cast<uint32_t>(stored.size());
        fi.exp_size = static_cast<uint32_t>(plain.size());
        fi.sector_offset = 0u;
        toc.upsert_file(vp, fi);
    }

    const std::vector<uint8_t> toc_plain = toc.serialize();
    std::vector<uint8_t> toc_comp;
    if (!ps2zip_compress(toc_plain.data(), toc_plain.size(), toc_comp, opts.compress_level, err)) return false;

    VolHeader hdr = base.header();
    hdr.toc_entry_index = 11u;
    hdr.toc_comp_size = static_cast<uint32_t>(toc_comp.size());
    hdr.toc_exp_size = static_cast<uint32_t>(toc_plain.size());
    hdr.serial = opts.serial ? opts.serial : (base.header().serial + 1u);

    const auto enc_hdr = hdr.serialize_encrypted(opts.keyset);
    StreamCipher toc_cipher(opts.keyset, hdr.toc_entry_index);
    toc_cipher.apply_inplace(toc_comp.data(), toc_comp.size(), 0);

    // Write entry 1 ("K/4D") header and entry 11 ("K/E9") TOC.
    if (!write_whole_file(out_pdipfs_dir / pdipfs_entry_to_path(1u), enc_hdr.data(), enc_hdr.size(), err))
        return false;
    if (!write_whole_file(out_pdipfs_dir / pdipfs_entry_to_path(hdr.toc_entry_index),
                          toc_comp.data(), toc_comp.size(), err))
        return false;
    return true;
}

} // namespace gt6vol
