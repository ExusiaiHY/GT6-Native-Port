// SPDX-License-Identifier: GPL-2.0-or-later
#include "gt6vol_vfs.h"
#include "gt6vol_archive.hpp"
#include "gt6vol_crypto.hpp"
#include "gt6vol_toc.hpp"
#include "gt6vol_zip.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif

namespace {

using namespace gt6vol;

constexpr int kHandleVol        = 0;
constexpr int kHandlePdipfsHdr  = 1;
constexpr int kHandlePdipfsToc  = 2;
constexpr int kHandleLooseBase  = 100;

struct LooseExtent {
    uint64_t data_byte_start = 0; // relative to virtual data_base_offset
    uint64_t data_byte_end   = 0; // aligned to kVolSectorSize
    uint32_t file_size       = 0; // actual uncompressed byte length
    uint32_t entry_index     = 0; // cipher seed
    std::filesystem::path disk_path;
};

struct VirtualVolState {
    bool active = false;
    bool has_base_vol = false;
    bool has_pdipfs = false;
    bool pure_loose = false;
    VolKeyset keyset = kKeysetGT6;
    VolArchive base_vol;
    uint64_t base_data_off = 0;
    uint64_t base_data_len = 0; // padded to sector multiple
    uint32_t toc_entry_index = 11u;

    std::array<uint8_t, kVolHeaderSize> enc_header{};
    std::vector<uint8_t> enc_toc;
    uint64_t virt_data_off = 0;
    uint64_t virt_total_size = 0;

    std::vector<LooseExtent> extents; // sorted by data_byte_start
    std::unordered_map<uint32_t, int> loose_entry_to_handle;
};

std::mutex g_vfs_mu;
std::unique_ptr<VirtualVolState> g_vfs;

bool pread_disk_file(const std::filesystem::path& p, uint64_t off, uint8_t* dst, size_t len) {
#ifdef _WIN32
    HANDLE h = CreateFileW(p.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    size_t done = 0;
    while (done < len) {
        OVERLAPPED ov{};
        const uint64_t cur = off + done;
        ov.Offset = static_cast<DWORD>(cur & 0xFFFFFFFFull);
        ov.OffsetHigh = static_cast<DWORD>(cur >> 32);
        DWORD got = 0;
        if (!ReadFile(h, dst + done, static_cast<DWORD>(len - done), &got, &ov) || got == 0) {
            CloseHandle(h);
            return false;
        }
        done += got;
    }
    CloseHandle(h);
    return true;
#else
    int fd = ::open(p.c_str(), O_RDONLY);
    if (fd < 0) return false;
    size_t done = 0;
    while (done < len) {
        const ssize_t r = ::pread(fd, dst + done, len - done, static_cast<off_t>(off + done));
        if (r <= 0) {
            ::close(fd);
            return false;
        }
        done += static_cast<size_t>(r);
    }
    ::close(fd);
    return true;
#endif
}

std::string normalize_ascii_lower(const char* s) {
    std::string out;
    if (!s) return out;
    out.reserve(std::strlen(s));
    for (const char* p = s; *p; ++p) {
        char c = *p;
        if (c == '\\') c = '/';
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
        out.push_back(c);
    }
    return out;
}

bool ends_with(std::string_view s, std::string_view suf) {
    return s.size() >= suf.size() && s.substr(s.size() - suf.size()) == suf;
}

int64_t pread_mem_blob(const uint8_t* blob, size_t blob_sz, uint64_t offset, void* dst, size_t len) {
    if (offset >= blob_sz) return 0;
    const size_t n = static_cast<size_t>(std::min<uint64_t>(len, blob_sz - offset));
    if (n > 0) std::memcpy(dst, blob + offset, n);
    return static_cast<int64_t>(n);
}

int64_t pread_virtual_vol(const VirtualVolState* st, uint64_t offset, void* dst_void, size_t len) {
    if (offset >= st->virt_total_size) return 0;

    const size_t want = static_cast<size_t>(std::min<uint64_t>(len, st->virt_total_size - offset));
    uint8_t* dst = static_cast<uint8_t*>(dst_void);
    size_t done = 0;

    while (done < want) {
        const uint64_t cur = offset + done;
        const size_t rem = want - done;

        // Region 1: Sector 0 (0x000..0x800): encrypted 0xA0-byte header + zero pad
        if (cur < kVolSectorSize) {
            const size_t chunk = static_cast<size_t>(std::min<uint64_t>(rem, kVolSectorSize - cur));
            std::memset(dst + done, 0, chunk);
            if (cur < kVolHeaderSize) {
                const size_t hcopy = static_cast<size_t>(std::min<uint64_t>(chunk, kVolHeaderSize - cur));
                std::memcpy(dst + done, st->enc_header.data() + cur, hcopy);
            }
            done += chunk;
            continue;
        }

        // Region 2: [0x800 .. virt_data_off): encrypted compressed TOC + zero pad
        if (cur < st->virt_data_off) {
            const uint64_t toc_rel = cur - kVolSectorSize;
            const size_t chunk = static_cast<size_t>(std::min<uint64_t>(rem, st->virt_data_off - cur));
            std::memset(dst + done, 0, chunk);
            if (toc_rel < st->enc_toc.size()) {
                const size_t tcopy = static_cast<size_t>(std::min<uint64_t>(chunk, st->enc_toc.size() - toc_rel));
                std::memcpy(dst + done, st->enc_toc.data() + toc_rel, tcopy);
            }
            done += chunk;
            continue;
        }

        // Region 3: [virt_data_off .. virt_data_off + base_data_len): pass-through to real GT.VOL
        const uint64_t data_rel = cur - st->virt_data_off;
        if (st->has_base_vol && data_rel < st->base_data_len) {
            const size_t chunk = static_cast<size_t>(std::min<uint64_t>(rem, st->base_data_len - data_rel));
            const uint64_t real_off = st->base_data_off + data_rel;
            const uint64_t real_avail = (real_off < st->base_vol.file_size()) ? (st->base_vol.file_size() - real_off) : 0;
            const size_t rcopy = static_cast<size_t>(std::min<uint64_t>(chunk, real_avail));
            if (rcopy > 0 && !st->base_vol.read_raw_vol(real_off, dst + done, rcopy)) return -1;
            if (rcopy < chunk) std::memset(dst + done + rcopy, 0, chunk - rcopy);
            done += chunk;
            continue;
        }

        // Region 4: Virtual loose-file extents (binary search + on-the-fly stream encryption)
        auto it = std::upper_bound(
            st->extents.begin(), st->extents.end(), data_rel,
            [](uint64_t pos, const LooseExtent& ex) { return pos < ex.data_byte_end; });
        if (it == st->extents.end() || data_rel < it->data_byte_start) {
            std::memset(dst + done, 0, rem);
            done += rem;
            break;
        }

        const uint64_t ex_rel = data_rel - it->data_byte_start;
        const size_t chunk = static_cast<size_t>(std::min<uint64_t>(rem, it->data_byte_end - data_rel));
        std::memset(dst + done, 0, chunk);
        if (ex_rel < it->file_size) {
            const size_t fcopy = static_cast<size_t>(std::min<uint64_t>(chunk, it->file_size - ex_rel));
            if (!pread_disk_file(it->disk_path, ex_rel, dst + done, fcopy)) return -1;
            StreamCipher cipher(st->keyset, it->entry_index);
            cipher.apply_inplace(dst + done, fcopy, ex_rel);
        }
        done += chunk;
    }
    return static_cast<int64_t>(done);
}

int64_t pread_loose_extent(const VirtualVolState* st, const LooseExtent& ex,
                           uint64_t offset, void* dst_void, size_t len) {
    if (offset >= ex.file_size) return 0;
    const size_t n = static_cast<size_t>(std::min<uint64_t>(len, ex.file_size - offset));
    if (n == 0) return 0;
    uint8_t* dst = static_cast<uint8_t*>(dst_void);
    if (!pread_disk_file(ex.disk_path, offset, dst, n)) return -1;
    StreamCipher cipher(st->keyset, ex.entry_index);
    cipher.apply_inplace(dst, n, offset);
    return static_cast<int64_t>(n);
}

} // namespace

extern "C" int gt6vol_vfs_init_ex(const char* real_vol_host_path, const char* real_pdipfs_host_path) {
    std::lock_guard<std::mutex> lk(g_vfs_mu);
    g_vfs.reset();

    const char* loose_env = std::getenv("PS3_VOL_LOOSE_ROOT");
    if (!loose_env || !*loose_env) return 0;

    std::error_code ec;
    const std::filesystem::path loose_root(loose_env);
    if (!std::filesystem::is_directory(loose_root, ec)) {
        std::fprintf(stderr, "[gt6vol-vfs] PS3_VOL_LOOSE_ROOT does not exist: %s\n", loose_env);
        return -1;
    }

    const char* pure_env = std::getenv("PS3_VOL_PURE_LOOSE");
    const bool pure_loose = (pure_env && pure_env[0] && pure_env[0] != '0');

    auto st = std::make_unique<VirtualVolState>();
    st->pure_loose = pure_loose;

    Toc toc;
    VolHeader hdr{};
    hdr.magic = kVolHeaderMagic;
    hdr.toc_entry_index = 11u;
    hdr.serial = 405868366ull;
    hdr.title_id = "GT6-PISCINAS-323419048";

    bool toc_loaded = false;
    uint32_t max_entry = 12u;

    if (!pure_loose) {
        if (real_vol_host_path && *real_vol_host_path &&
            std::filesystem::is_regular_file(real_vol_host_path, ec)) {
            std::string err;
            if (!VolArchive::open(real_vol_host_path, st->base_vol, st->keyset, &err)) {
                std::fprintf(stderr, "[gt6vol-vfs] Failed to open base GT.VOL (%s): %s\n",
                             real_vol_host_path, err.c_str());
                return -1;
            }
            st->has_base_vol = true;
            st->base_data_off = st->base_vol.header().data_base_offset();
            const uint64_t raw_tail = st->base_vol.file_size() - st->base_data_off;
            st->base_data_len = (raw_tail + kVolSectorSize - 1u) & ~(kVolSectorSize - 1u);
            toc = st->base_vol.toc();
            hdr = st->base_vol.header();
            toc_loaded = true;
            max_entry = std::max(max_entry, toc.allocate_entry_index());
        }

        if (real_pdipfs_host_path && *real_pdipfs_host_path &&
            std::filesystem::is_regular_file(std::filesystem::path(real_pdipfs_host_path) / "K/4D", ec)) {
            VolArchive pdipfs_arch;
            std::string err;
            if (VolArchive::open(real_pdipfs_host_path, pdipfs_arch, st->keyset, &err)) {
                st->has_pdipfs = true;
                // Prefer PDIPFS TOC so installed game updates (e.g. 1.22) remain intact!
                toc = pdipfs_arch.toc();
                hdr = pdipfs_arch.header();
                toc_loaded = true;
                max_entry = std::max(max_entry, toc.allocate_entry_index());
            } else {
                std::fprintf(stderr, "[gt6vol-vfs] Warning: could not open PDIPFS (%s): %s\n",
                             real_pdipfs_host_path, err.c_str());
            }
        }
    }

    uint32_t next_sector = static_cast<uint32_t>(st->base_data_len / kVolSectorSize);
    uint32_t next_entry = toc_loaded ? max_entry : 12u;

    std::vector<std::pair<std::string, std::filesystem::path>> loose_files;
    for (const auto& de : std::filesystem::recursive_directory_iterator(loose_root, ec)) {
        if (!de.is_regular_file(ec)) continue;
        auto rel = std::filesystem::relative(de.path(), loose_root, ec);
        std::string vp = rel.generic_string();
        while (!vp.empty() && vp.front() == '/') vp.erase(vp.begin());
        if (vp.empty() || vp.find(".DS_Store") != std::string::npos) continue;
        loose_files.emplace_back(std::move(vp), de.path());
    }
    if (loose_files.empty() && toc_loaded) {
        return 0; // Nothing to overlay; let GT6 read real GT.VOL / PDIPFS directly with zero overhead.
    }

    std::sort(loose_files.begin(), loose_files.end(),
              [](const auto& a, const auto& b) { return a.first < b.first; });

    for (const auto& [vpath, disk_p] : loose_files) {
        const uint64_t fsz = std::filesystem::file_size(disk_p, ec);
        if (ec || fsz > 0xFFFFFFFFull) continue;

        const uint32_t eid = next_entry++;
        const uint32_t fsz32 = static_cast<uint32_t>(fsz);
        const uint32_t sectors = std::max<uint32_t>(
            1u, static_cast<uint32_t>((fsz + kVolSectorSize - 1u) / kVolSectorSize));

        // Store loose overrides uncompressed (flags = 0) so pread() encrypts exact slices in O(1)!
        FileInfo fi{};
        fi.flags = 0u;
        fi.entry_index = eid;
        fi.comp_size = fsz32;
        fi.exp_size = fsz32;
        fi.sector_offset = next_sector;
        toc.upsert_file(vpath, fi);

        LooseExtent ex{};
        ex.data_byte_start = static_cast<uint64_t>(next_sector) * kVolSectorSize;
        ex.data_byte_end   = ex.data_byte_start + static_cast<uint64_t>(sectors) * kVolSectorSize;
        ex.file_size       = fsz32;
        ex.entry_index     = eid;
        ex.disk_path       = disk_p;
        const int h = kHandleLooseBase + static_cast<int>(st->extents.size());
        st->loose_entry_to_handle[eid] = h;
        st->extents.push_back(std::move(ex));

        next_sector += sectors;
    }

    const std::vector<uint8_t> toc_plain = toc.serialize();
    std::string zerr;
    if (!ps2zip_compress(toc_plain.data(), toc_plain.size(), st->enc_toc, 6, &zerr)) {
        std::fprintf(stderr, "[gt6vol-vfs] Failed compressing virtual TOC: %s\n", zerr.c_str());
        return -1;
    }
    st->toc_entry_index = hdr.toc_entry_index ? hdr.toc_entry_index : 11u;
    hdr.toc_entry_index = st->toc_entry_index;
    hdr.toc_comp_size = static_cast<uint32_t>(st->enc_toc.size());
    hdr.toc_exp_size = static_cast<uint32_t>(toc_plain.size());
    st->virt_data_off = hdr.data_base_offset();
    st->virt_total_size = st->virt_data_off + static_cast<uint64_t>(next_sector) * kVolSectorSize;
    hdr.total_volume_size = st->virt_total_size;

    st->enc_header = hdr.serialize_encrypted(st->keyset);
    StreamCipher tc(st->keyset, hdr.toc_entry_index);
    tc.apply_inplace(st->enc_toc.data(), st->enc_toc.size(), 0);
    st->active = true;

    const char* mode_desc = st->pure_loose
        ? "100% pure loose-file boot"
        : (st->has_pdipfs ? "overlay on GT.VOL + PDIPFS" : "overlay on GT.VOL");
    std::fprintf(stderr,
                 "[gt6vol-vfs] Virtual GT.VOL active (%s): %zu loose file(s), %zu TOC files, "
                 "virt_size=%.2f GiB\n",
                 mode_desc, st->extents.size(), toc.files().size(),
                 static_cast<double>(st->virt_total_size) / (1024.0 * 1024.0 * 1024.0));
    std::fflush(stderr);
    g_vfs = std::move(st);
    return 1;
}

extern "C" int gt6vol_vfs_init(const char* real_vol_host_path) {
    return gt6vol_vfs_init_ex(real_vol_host_path, nullptr);
}

extern "C" void gt6vol_vfs_shutdown(void) {
    std::lock_guard<std::mutex> lk(g_vfs_mu);
    g_vfs.reset();
}

extern "C" int gt6vol_vfs_active(void) {
    return (g_vfs && g_vfs->active) ? 1 : 0;
}

extern "C" int gt6vol_vfs_match_open(const char* guest_path) {
    const VirtualVolState* st = g_vfs.get();
    if (!guest_path || !st || !st->active) return -1;

    const std::string low = normalize_ascii_lower(guest_path);
    if (ends_with(low, "/gt.vol") || low == "gt.vol") {
        return kHandleVol;
    }

    // Intercept /PDIPFS/<scrambled> (header K/4D, TOC K/E9, and loose overrides).
    constexpr std::string_view kPdipfsMarker = "/pdipfs/";
    if (const size_t pos = low.rfind(kPdipfsMarker); pos != std::string::npos) {
        const std::string_view rel = std::string_view(low).substr(pos + kPdipfsMarker.size());
        auto eid = pdipfs_path_to_entry(rel);
        if (!eid) return -1;
        if (st->pure_loose) {
            // In pure loose mode hide any stale HDD PDIPFS so GT6 boots cleanly from virtual GT.VOL.
            return -2;
        }
        if (st->has_pdipfs) {
            if (*eid == 1u) return kHandlePdipfsHdr;
            if (*eid == st->toc_entry_index) return kHandlePdipfsToc;
            auto it = st->loose_entry_to_handle.find(*eid);
            if (it != st->loose_entry_to_handle.end()) return it->second;
        }
        return -1;
    }

    // Hide stale /PDIPFS_bdmark/<scrambled> markers for loose overrides so GT6 reads them from PDIPFS.
    constexpr std::string_view kBdmarkMarker = "/pdipfs_bdmark/";
    if (st->has_pdipfs) {
        if (const size_t pos = low.rfind(kBdmarkMarker); pos != std::string::npos) {
            const std::string_view rel = std::string_view(low).substr(pos + kBdmarkMarker.size());
            auto eid = pdipfs_path_to_entry(rel);
            if (eid && (*eid == 1u || *eid == st->toc_entry_index ||
                        st->loose_entry_to_handle.find(*eid) != st->loose_entry_to_handle.end())) {
                return -2;
            }
        }
    }

    return -1;
}

extern "C" uint64_t gt6vol_vfs_handle_size(int handle) {
    const VirtualVolState* st = g_vfs.get();
    if (!st || !st->active) return 0ull;
    if (handle == kHandleVol) return st->virt_total_size;
    if (handle == kHandlePdipfsHdr) return st->enc_header.size();
    if (handle == kHandlePdipfsToc) return st->enc_toc.size();
    if (handle >= kHandleLooseBase) {
        const size_t idx = static_cast<size_t>(handle - kHandleLooseBase);
        if (idx < st->extents.size()) return st->extents[idx].file_size;
    }
    return 0ull;
}

extern "C" int64_t gt6vol_vfs_handle_pread(int handle, uint64_t offset, void* dst, size_t len) {
    const VirtualVolState* st = g_vfs.get();
    if (!st || !st->active || !dst) return -1;
    if (handle == kHandleVol) {
        return pread_virtual_vol(st, offset, dst, len);
    }
    if (handle == kHandlePdipfsHdr) {
        return pread_mem_blob(st->enc_header.data(), st->enc_header.size(), offset, dst, len);
    }
    if (handle == kHandlePdipfsToc) {
        return pread_mem_blob(st->enc_toc.data(), st->enc_toc.size(), offset, dst, len);
    }
    if (handle >= kHandleLooseBase) {
        const size_t idx = static_cast<size_t>(handle - kHandleLooseBase);
        if (idx < st->extents.size()) {
            return pread_loose_extent(st, st->extents[idx], offset, dst, len);
        }
    }
    return -1;
}

extern "C" int gt6vol_vfs_matches_path(const char* guest_path) {
    return gt6vol_vfs_match_open(guest_path) == kHandleVol ? 1 : 0;
}

extern "C" uint64_t gt6vol_vfs_size(void) {
    return gt6vol_vfs_handle_size(kHandleVol);
}

extern "C" int64_t gt6vol_vfs_pread(uint64_t offset, void* dst_void, size_t len) {
    return gt6vol_vfs_handle_pread(kHandleVol, offset, dst_void, len);
}
