// SPDX-License-Identifier: GPL-2.0-or-later
#include "doctest.h"

#include "gt6vol_archive.hpp"
#include "gt6vol_crypto.hpp"
#include "gt6vol_toc.hpp"
#include "gt6vol_vfs.h"
#include "gt6vol_zip.hpp"

#include <array>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <random>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace {

struct TempDir {
    fs::path path;
    TempDir(const char* prefix) {
        auto now = std::chrono::steady_clock::now().time_since_epoch().count();
        std::mt19937_64 rng(static_cast<uint64_t>(now) ^ reinterpret_cast<uintptr_t>(this));
        path = fs::temp_directory_path() / (std::string(prefix) + "_" + std::to_string(rng()));
        fs::create_directories(path);
    }
    ~TempDir() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};

void write_bytes(const fs::path& p, const std::vector<uint8_t>& data) {
    fs::create_directories(p.parent_path());
    std::ofstream ofs(p, std::ios::binary | std::ios::trunc);
    REQUIRE(ofs.good());
    if (!data.empty()) {
        ofs.write(reinterpret_cast<const char*>(data.data()), static_cast<std::streamsize>(data.size()));
    }
    REQUIRE(ofs.good());
}

void write_text(const fs::path& p, std::string_view text) {
    std::vector<uint8_t> b(text.begin(), text.end());
    write_bytes(p, b);
}

void set_env_var(const char* name, const char* value) {
#ifdef _WIN32
    _putenv_s(name, value ? value : "");
#else
    if (value) setenv(name, value, 1);
    else unsetenv(name);
#endif
}

} // namespace

TEST_CASE("gt6vol_crypto: varint round-trip across boundaries") {
    const uint64_t values[] = {
        0, 1, 127, 128, 129, 0x3FFF, 0x4000, 0x1FFFFF, 0x200000,
        0xFFFFFFF, 0x10000000, 0xFFFFFFFFULL, 0x123456789ABCULL, 0xFFFFFFFFFFFFFFFFULL
    };
    std::vector<uint8_t> buf;
    for (uint64_t v : values) gt6vol::write_varint(buf, v);

    size_t pos = 0;
    for (uint64_t expected : values) {
        uint64_t got = 0;
        REQUIRE(gt6vol::read_varint(buf.data(), buf.size(), pos, got));
        CHECK(got == expected);
    }
    CHECK(pos == buf.size());
}

TEST_CASE("gt6vol_crypto: StreamCipher O(1) random-access seek matches sequential") {
    gt6vol::StreamCipher cipher(gt6vol::kKeysetGT6, 12345u);
    std::vector<uint8_t> plain(10000);
    for (size_t i = 0; i < plain.size(); ++i) {
        plain[i] = static_cast<uint8_t>((i * 73u + 19u) & 0xFFu);
    }

    std::vector<uint8_t> enc = plain;
    cipher.apply_inplace(enc.data(), enc.size(), 0);
    CHECK(enc != plain);

    // Decrypt slices at unaligned offsets.
    const size_t offsets[] = {0, 1, 7, 17, 19, 23, 29, 100, 1023, 2048, 5003, 9990};
    for (size_t off : offsets) {
        size_t len = std::min<size_t>(517, enc.size() - off);
        std::vector<uint8_t> slice(len);
        cipher.apply(enc.data() + off, slice.data(), len, off);
        CHECK(std::memcmp(slice.data(), plain.data() + off, len) == 0);
    }

    // Verify large 64-bit offset seek matches wrapping modulo 17*19*23*29 = 215441.
    constexpr uint64_t kPeriod = 17ULL * 19ULL * 23ULL * 29ULL;
    std::vector<uint8_t> a(128, 0), b(128, 0);
    cipher.apply(a.data(), a.data(), a.size(), 42);
    cipher.apply(b.data(), b.data(), b.size(), 42 + kPeriod * 100000ULL);
    CHECK(a == b);
}

TEST_CASE("gt6vol_crypto: VolHeader scramble/unscramble round-trip") {
    gt6vol::VolHeader hdr;
    hdr.toc_entry_index = 11;
    hdr.toc_comp_size = 514436;
    hdr.toc_exp_size = 844860;
    hdr.serial = 405868366ULL;
    hdr.total_volume_size = 15407310848ULL;
    hdr.title_id = "GT6-PISCINAS-323419048";

    auto enc = hdr.serialize_encrypted(gt6vol::kKeysetGT6);
    gt6vol::VolHeader parsed;
    std::string err;
    REQUIRE(gt6vol::VolHeader::parse_encrypted(enc.data(), gt6vol::kKeysetGT6, parsed, &err));
    CHECK(parsed.magic == gt6vol::kVolHeaderMagic);
    CHECK(parsed.toc_entry_index == hdr.toc_entry_index);
    CHECK(parsed.toc_comp_size == hdr.toc_comp_size);
    CHECK(parsed.toc_exp_size == hdr.toc_exp_size);
    CHECK(parsed.serial == hdr.serial);
    CHECK(parsed.total_volume_size == hdr.total_volume_size);
    CHECK(parsed.title_id == hdr.title_id);
}

TEST_CASE("gt6vol_crypto: PDIPFS path scrambler known GT6 vectors and full 5-tier round-trip") {
    // Ground-truth vectors verified directly against real GT6 PDIPFS.
    CHECK(gt6vol::pdipfs_entry_to_path(1) == "K/4D");
    CHECK(gt6vol::pdipfs_entry_to_path(11) == "K/E9");
    CHECK(gt6vol::pdipfs_path_to_entry("K/4D") == 1u);
    CHECK(gt6vol::pdipfs_path_to_entry("K/E9") == 11u);
    CHECK(gt6vol::pdipfs_path_to_entry("/K/E9") == 11u);
    CHECK(gt6vol::pdipfs_path_to_entry("k/e9") == 11u);

    // Exhaustive spot checks across all 5 bit-width tiers (13, 19, 25, 30, 32 bits).
    const uint32_t samples[] = {
        0, 1, 2, 11, 42, 1000, 8191, 8192, 22718, 30000,
        524287, 524288, 1234567, 33554431, 33554432, 0x3FFFFFFFu, 0x40000000u, 0x7FFFFFFFu
    };
    for (uint32_t idx : samples) {
        std::string p = gt6vol::pdipfs_entry_to_path(idx);
        auto back = gt6vol::pdipfs_path_to_entry(p);
        REQUIRE(back.has_value());
        CHECK(*back == idx);
    }
}

TEST_CASE("gt6vol_zip: PS2ZIP compress & decompress round-trip") {
    // 1. Empty payload
    {
        std::vector<uint8_t> comp, decomp;
        std::string err;
        REQUIRE(gt6vol::ps2zip_compress(nullptr, 0, comp, 6, &err));
        CHECK(gt6vol::ps2zip_is_compressed(comp.data(), comp.size()));
        CHECK(gt6vol::ps2zip_expanded_size(comp.data(), comp.size()) == 0u);
        REQUIRE(gt6vol::ps2zip_decompress(comp.data(), comp.size(), decomp, &err));
        CHECK(decomp.empty());
    }

    // 2. Highly compressible structured text + binary repetition
    {
        std::vector<uint8_t> src;
        for (int i = 0; i < 400; ++i) {
            std::string s = "car/0001/0001/hq/body MDL3 vertex_buffer_0000111122223333_" + std::to_string(i % 17) + "\n";
            src.insert(src.end(), s.begin(), s.end());
        }
        std::vector<uint8_t> comp, decomp;
        std::string err;
        REQUIRE(gt6vol::ps2zip_compress(src.data(), src.size(), comp, 6, &err));
        CHECK(comp.size() < src.size() / 2);
        CHECK(gt6vol::ps2zip_expanded_size(comp.data(), comp.size()) == src.size());
        REQUIRE(gt6vol::ps2zip_decompress(comp.data(), comp.size(), decomp, &err));
        CHECK(decomp == src);
    }

    // 3. Incompressible pseudo-random payload (larger than 64 KiB to test multi-block deflate)
    {
        std::vector<uint8_t> src(90000);
        std::mt19937 rng(0xDEADBEEFu);
        for (auto& b : src) b = static_cast<uint8_t>(rng() & 0xFFu);

        std::vector<uint8_t> comp, decomp;
        std::string err;
        REQUIRE(gt6vol::ps2zip_compress(src.data(), src.size(), comp, 6, &err));
        REQUIRE(gt6vol::ps2zip_decompress(comp.data(), comp.size(), decomp, &err));
        CHECK(decomp == src);
    }
}

TEST_CASE("gt6vol_toc: multi-level B-Tree serialize, parse, and O(log N) btree_lookup") {
    gt6vol::Toc toc;
    // Generate >2,500 files across nested directories so Names, FileInfo, and Dir B-Trees
    // span depth >= 1 and depth >= 2 pages.
    uint32_t entry = 12;
    uint32_t sector = 0;
    for (int d = 0; d < 30; ++d) {
        for (int f = 0; f < 90; ++f) {
            char pbuf[128];
            std::snprintf(pbuf, sizeof(pbuf), "car/%04d/part_%03d.bin", d, f);
            gt6vol::FileInfo fi;
            fi.flags = (f % 2 == 0) ? 1 : 0;
            fi.entry_index = entry++;
            fi.comp_size = 100u + static_cast<uint32_t>(f * 13);
            fi.exp_size = fi.comp_size + (fi.is_compressed() ? 500u : 0u);
            fi.sector_offset = sector;
            sector += 2;
            toc.upsert_file(pbuf, fi);
        }
    }
    // Also add root-level files and files with no extension.
    {
        gt6vol::FileInfo fi{0, entry++, 15, 15, sector};
        toc.upsert_file("VER_INFO", fi);
    }
    {
        gt6vol::FileInfo fi{1, entry++, 1234, 4321, sector + 2};
        toc.upsert_file("car/0000/hq/body", fi);
    }

    auto blob = toc.serialize();
    REQUIRE(blob.size() > 20000);

    gt6vol::Toc parsed;
    std::string err;
    REQUIRE(gt6vol::Toc::parse(blob.data(), blob.size(), parsed, &err));
    CHECK(parsed.files().size() == toc.files().size());
    CHECK(parsed.entries().size() == toc.entries().size());

    // Exercise GT6's own O(log N) B-Tree lookup on every 11th file + edge cases + missing paths.
    for (size_t i = 0; i < toc.files().size(); i += 11) {
        const auto& node = toc.files()[i];
        const auto* orig = toc.find_entry(node.entry_index);
        REQUIRE(orig != nullptr);
        auto found = gt6vol::Toc::btree_lookup(blob.data(), blob.size(), node.path);
        REQUIRE(found.has_value());
        CHECK(found->entry_index == orig->entry_index);
        CHECK(found->flags == orig->flags);
        CHECK(found->comp_size == orig->comp_size);
        CHECK(found->exp_size == orig->exp_size);
        CHECK(found->sector_offset == orig->sector_offset);
    }
    CHECK(gt6vol::Toc::btree_lookup(blob.data(), blob.size(), "VER_INFO").has_value());
    CHECK(gt6vol::Toc::btree_lookup(blob.data(), blob.size(), "/car/0000/hq/body").has_value());
    CHECK_FALSE(gt6vol::Toc::btree_lookup(blob.data(), blob.size(), "nonexistent/file.txt").has_value());
    CHECK_FALSE(gt6vol::Toc::btree_lookup(blob.data(), blob.size(), "car/0000/part_999.bin").has_value());
}

TEST_CASE("gt6vol_archive: build_vol, open, extract, patch_vol, and pack_pdipfs end-to-end") {
    TempDir tmp("gt6vol_e2e");
    fs::path src_dir = tmp.path / "src";
    fs::path vol_path = tmp.path / "GT.VOL";
    fs::path mod_dir = tmp.path / "mods";
    fs::path patched_vol = tmp.path / "GT_patched.VOL";
    fs::path pdipfs_dir = tmp.path / "PDIPFS";
    fs::path out_dir = tmp.path / "extracted";

    std::vector<uint8_t> bin_body(16384);
    for (size_t i = 0; i < bin_body.size(); ++i) {
        bin_body[i] = static_cast<uint8_t>((i * 31u + (i >> 4)) & 0xFFu);
    }

    write_text(src_dir / "VER_INFO", "20261205-000000");
    write_bytes(src_dir / "car/0001/hq/body", bin_body);
    write_bytes(src_dir / "car/0001/hq/body_dup", bin_body); // tests deduplication!
    write_text(src_dir / "text/readme.txt", "Gran Turismo 6 native C++20 GT.VOL test payload");

    gt6vol::PackOptions opts;
    opts.serial = 1000;
    std::string err;
    REQUIRE(gt6vol::VolArchive::build_vol_from_dir(src_dir, vol_path, opts, &err));

    gt6vol::VolArchive arch;
    REQUIRE(gt6vol::VolArchive::open(vol_path, arch, gt6vol::kKeysetGT6, &err));
    CHECK(arch.toc().files().size() == 4);
    // Deduplication should collapse body and body_dup into the same entry_index.
    CHECK(arch.toc().entries().size() == 3);

    std::vector<uint8_t> got;
    REQUIRE(arch.read_file("VER_INFO", got, &err));
    CHECK(std::string(got.begin(), got.end()) == "20261205-000000");
    REQUIRE(arch.read_file("car/0001/hq/body", got, &err));
    CHECK(got == bin_body);
    REQUIRE(arch.read_file("car/0001/hq/body_dup", got, &err));
    CHECK(got == bin_body);

    // Parallel extract
    gt6vol::ExtractOptions eopts;
    eopts.threads = 2;
    gt6vol::ExtractStats stats;
    REQUIRE(arch.extract(out_dir, eopts, &stats, &err));
    CHECK(stats.files_extracted == 4);
    CHECK(stats.files_failed == 0);

    // Patch GT.VOL: override VER_INFO and add a brand-new file while streaming car/0001/hq/body untouched!
    write_text(mod_dir / "VER_INFO", "PATCHED-VERSION-999");
    write_text(mod_dir / "mods/new_car/info", "CAR5_CUSTOM_DATA");

    REQUIRE(gt6vol::VolArchive::patch_vol(vol_path, mod_dir, patched_vol, opts, &err));
    gt6vol::VolArchive patched;
    REQUIRE(gt6vol::VolArchive::open(patched_vol, patched, gt6vol::kKeysetGT6, &err));
    CHECK(patched.toc().files().size() == 5);
    REQUIRE(patched.read_file("VER_INFO", got, &err));
    CHECK(std::string(got.begin(), got.end()) == "PATCHED-VERSION-999");
    REQUIRE(patched.read_file("mods/new_car/info", got, &err));
    CHECK(std::string(got.begin(), got.end()) == "CAR5_CUSTOM_DATA");
    REQUIRE(patched.read_file("car/0001/hq/body", got, &err));
    CHECK(got == bin_body);

    // Pack PDIPFS from base GT.VOL + mod_dir (also verify stale PDIPFS_bdmark removal)
    const uint32_t expected_first_new_eid = arch.toc().allocate_entry_index();
    const fs::path stale_bdmark = tmp.path / "PDIPFS_bdmark" / gt6vol::pdipfs_entry_to_path(expected_first_new_eid);
    write_text(stale_bdmark, "");
    REQUIRE(fs::exists(stale_bdmark));

    REQUIRE(gt6vol::VolArchive::pack_pdipfs(vol_path, mod_dir, pdipfs_dir, opts, &err));
    CHECK(fs::exists(pdipfs_dir / "K/4D"));
    CHECK(fs::exists(pdipfs_dir / "K/E9"));
    CHECK_FALSE(fs::exists(stale_bdmark));

    gt6vol::VolArchive pdipfs_arch;
    REQUIRE(gt6vol::VolArchive::open(pdipfs_dir, pdipfs_arch, gt6vol::kKeysetGT6, &err));
    CHECK(pdipfs_arch.kind() == gt6vol::ArchiveKind::PdipfsDir);
    REQUIRE(pdipfs_arch.read_file("VER_INFO", got, &err));
    CHECK(std::string(got.begin(), got.end()) == "PATCHED-VERSION-999");
    REQUIRE(pdipfs_arch.read_file("mods/new_car/info", got, &err));
    CHECK(std::string(got.begin(), got.end()) == "CAR5_CUSTOM_DATA");
}

TEST_CASE("gt6vol_vfs: VirtualGTVol overlay mode and 100% pure loose-file mode") {
    TempDir tmp("gt6vol_vfs");
    fs::path base_dir = tmp.path / "base";
    fs::path base_vol = tmp.path / "GT.VOL";
    fs::path loose_dir = tmp.path / "loose";

    write_text(base_dir / "VER_INFO", "BASE_VER_001");
    std::vector<uint8_t> untouched(5000, 0x5Au);
    for (size_t i = 0; i < untouched.size(); ++i) untouched[i] ^= static_cast<uint8_t>(i);
    write_bytes(base_dir / "car/0001/info", untouched);

    gt6vol::PackOptions opts;
    opts.serial = 500;
    std::string err;
    REQUIRE(gt6vol::VolArchive::build_vol_from_dir(base_dir, base_vol, opts, &err));

    // Loose overlay modifies VER_INFO and adds a new file, leaving car/0001/info untouched.
    write_text(loose_dir / "VER_INFO", "LIVE_LOOSE_OVERRIDE_VALUE_12345");
    write_text(loose_dir / "shader/custom.fx", "float4 main() { return 1; }");

    // Helper: read entire synthesized virtual GT.VOL via gt6vol_vfs_pread (in odd chunk sizes!)
    // into a temp file and verify it opens cleanly with VolArchive!
    auto verify_virtual_vol = [&](const fs::path& dumped_vol) {
        uint64_t vsz = gt6vol_vfs_size();
        REQUIRE(vsz >= 0x1000u);
        std::vector<uint8_t> whole(static_cast<size_t>(vsz));
        uint64_t off = 0;
        const size_t chunk = 1337; // intentionally unaligned chunk size
        while (off < vsz) {
            size_t want = static_cast<size_t>(std::min<uint64_t>(chunk, vsz - off));
            int64_t got = gt6vol_vfs_pread(off, whole.data() + off, want);
            REQUIRE(got == static_cast<int64_t>(want));
            off += static_cast<uint64_t>(got);
        }
        // Past EOF returns 0.
        uint8_t dummy = 0;
        CHECK(gt6vol_vfs_pread(vsz, &dummy, 1) == 0);
        write_bytes(dumped_vol, whole);
    };

    // --- Mode 1: Loose overlay on top of real GT.VOL ---
    set_env_var("PS3_VOL_LOOSE_ROOT", loose_dir.string().c_str());
    set_env_var("PS3_VOL_PURE_LOOSE", nullptr);
    REQUIRE(gt6vol_vfs_init(base_vol.string().c_str()) == 1);
    CHECK(gt6vol_vfs_active() == 1);
    CHECK(gt6vol_vfs_matches_path("/dev_bdvd/PS3_GAME/USRDIR/GT.VOL") == 1);
    CHECK(gt6vol_vfs_matches_path("/dev_bdvd/PS3_GAME/USRDIR/gt.vol") == 1);
    CHECK(gt6vol_vfs_matches_path("/dev_hdd0/game/BCAS25018/USRDIR/other.dat") == 0);

    fs::path overlay_dump = tmp.path / "virtual_overlay.VOL";
    verify_virtual_vol(overlay_dump);
    gt6vol_vfs_shutdown();
    CHECK(gt6vol_vfs_active() == 0);

    gt6vol::VolArchive overlay_arch;
    REQUIRE(gt6vol::VolArchive::open(overlay_dump, overlay_arch, gt6vol::kKeysetGT6, &err));
    std::vector<uint8_t> data;
    REQUIRE(overlay_arch.read_file("VER_INFO", data, &err));
    CHECK(std::string(data.begin(), data.end()) == "LIVE_LOOSE_OVERRIDE_VALUE_12345");
    REQUIRE(overlay_arch.read_file("shader/custom.fx", data, &err));
    CHECK(std::string(data.begin(), data.end()) == "float4 main() { return 1; }");
    REQUIRE(overlay_arch.read_file("car/0001/info", data, &err));
    CHECK(data == untouched);

    // --- Mode 2: 100% Pure loose-file mode (no real GT.VOL at all!) ---
    set_env_var("PS3_VOL_LOOSE_ROOT", loose_dir.string().c_str());
    set_env_var("PS3_VOL_PURE_LOOSE", "1");
    REQUIRE(gt6vol_vfs_init(nullptr) == 1);

    fs::path pure_dump = tmp.path / "virtual_pure.VOL";
    verify_virtual_vol(pure_dump);
    gt6vol_vfs_shutdown();
    set_env_var("PS3_VOL_LOOSE_ROOT", nullptr);
    set_env_var("PS3_VOL_PURE_LOOSE", nullptr);

    gt6vol::VolArchive pure_arch;
    REQUIRE(gt6vol::VolArchive::open(pure_dump, pure_arch, gt6vol::kKeysetGT6, &err));
    CHECK(pure_arch.toc().files().size() == 2);
    REQUIRE(pure_arch.read_file("VER_INFO", data, &err));
    CHECK(std::string(data.begin(), data.end()) == "LIVE_LOOSE_OVERRIDE_VALUE_12345");
    REQUIRE(pure_arch.read_file("shader/custom.fx", data, &err));
    CHECK(std::string(data.begin(), data.end()) == "float4 main() { return 1; }");

    // --- Mode 3: Unified GT.VOL + PDIPFS overlay (matches real GT6 installed play folder) ---
    fs::path pdipfs_base = tmp.path / "PDIPFS";
    fs::path empty_mods = tmp.path / "empty_mods";
    fs::create_directories(empty_mods);
    REQUIRE(gt6vol::VolArchive::pack_pdipfs(base_vol, empty_mods, pdipfs_base, opts, &err));

    set_env_var("PS3_VOL_LOOSE_ROOT", loose_dir.string().c_str());
    set_env_var("PS3_VOL_PURE_LOOSE", nullptr);
    REQUIRE(gt6vol_vfs_init_ex(base_vol.string().c_str(), pdipfs_base.string().c_str()) == 1);

    CHECK(gt6vol_vfs_match_open("/dev_bdvd/PS3_GAME/USRDIR/GT.VOL") == 0);
    CHECK(gt6vol_vfs_match_open("/dev_hdd0/game/BCAS25018/USRDIR/PDIPFS/K/4D") == 1);
    CHECK(gt6vol_vfs_match_open("/dev_hdd0/game/BCAS25018/USRDIR/PDIPFS/K/E9") == 2);
    CHECK(gt6vol_vfs_match_open("/dev_hdd0/game/BCAS25018/USRDIR/PDIPFS_bdmark/K/E9") == -2);

    // Read virtual PDIPFS header & TOC through handle 1 & 2, verify VER_INFO resolves to loose handle!
    std::array<uint8_t, gt6vol::kVolHeaderSize> vh_raw{};
    REQUIRE(gt6vol_vfs_handle_pread(1, 0, vh_raw.data(), vh_raw.size()) == static_cast<int64_t>(vh_raw.size()));
    gt6vol::VolHeader vhdr;
    REQUIRE(gt6vol::VolHeader::parse_encrypted(vh_raw.data(), gt6vol::kKeysetGT6, vhdr, &err));

    std::vector<uint8_t> vtoc_enc(static_cast<size_t>(gt6vol_vfs_handle_size(2)));
    REQUIRE(gt6vol_vfs_handle_pread(2, 0, vtoc_enc.data(), vtoc_enc.size()) == static_cast<int64_t>(vtoc_enc.size()));
    gt6vol::StreamCipher tc(gt6vol::kKeysetGT6, vhdr.toc_entry_index);
    tc.apply_inplace(vtoc_enc.data(), vtoc_enc.size(), 0);
    std::vector<uint8_t> vtoc_plain;
    REQUIRE(gt6vol::ps2zip_decompress(vtoc_enc.data(), vtoc_enc.size(), vtoc_plain, &err));
    auto ver_fi = gt6vol::Toc::btree_lookup(vtoc_plain.data(), vtoc_plain.size(), "VER_INFO");
    REQUIRE(ver_fi.has_value());

    std::string ver_rel = gt6vol::pdipfs_entry_to_path(ver_fi->entry_index);
    std::string ver_pdipfs_path = "/dev_hdd0/game/BCAS25018/USRDIR/PDIPFS/" + ver_rel;
    std::string ver_bdmark_path = "/dev_hdd0/game/BCAS25018/USRDIR/PDIPFS_bdmark/" + ver_rel;
    int vh_ver = gt6vol_vfs_match_open(ver_pdipfs_path.c_str());
    REQUIRE(vh_ver >= 100);
    CHECK(gt6vol_vfs_match_open(ver_bdmark_path.c_str()) == -2);

    std::vector<uint8_t> ver_enc(static_cast<size_t>(gt6vol_vfs_handle_size(vh_ver)));
    REQUIRE(gt6vol_vfs_handle_pread(vh_ver, 0, ver_enc.data(), ver_enc.size()) == static_cast<int64_t>(ver_enc.size()));
    gt6vol::StreamCipher vc(gt6vol::kKeysetGT6, ver_fi->entry_index);
    vc.apply_inplace(ver_enc.data(), ver_enc.size(), 0);
    CHECK(std::string(ver_enc.begin(), ver_enc.end()) == "LIVE_LOOSE_OVERRIDE_VALUE_12345");

    gt6vol_vfs_shutdown();
    set_env_var("PS3_VOL_LOOSE_ROOT", nullptr);
}
