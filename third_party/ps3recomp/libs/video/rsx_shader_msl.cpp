/*
 * ps3recomp - HLSL -> SPIR-V -> MSL, through glslang and spirv-cross,
 * plus zero-dependency pre-translated MSL cache & single-file MSLP pack loader
 * (for iOS/iPadOS zero-stutter shading without requiring on-device glslang).
 */
#include "rsx_shader_msl.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <algorithm>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#ifdef __APPLE__
  #include <TargetConditionals.h>
#endif

#if defined(PS3RECOMP_HAVE_ZLIB) || defined(__APPLE__)
  #include <zlib.h>
  #define RSX_MSL_HAVE_ZLIB 1
#else
  #define RSX_MSL_HAVE_ZLIB 0
#endif

#if defined(PS3RECOMP_HAVE_MSL_TRANSLATION)
  #include <glslang/Public/ShaderLang.h>
  #include <glslang/Public/ResourceLimits.h>
  #include <glslang/SPIRV/GlslangToSpv.h>
  #include <spirv_cross_c.h>
#endif

namespace {

void put_log(char* log, u32 log_size, const char* what, const char* detail)
{
    if (!log || log_size == 0) return;
    snprintf(log, log_size, "%s%s%s", what ? what : "",
             (what && detail && *detail) ? ": " : "", detail ? detail : "");
}

/* PS3RECOMP_MSL_FAST=1: keep spirv-cross's fast:: math. */
bool msl_keep_fast()
{
    static std::once_flag once;
    static bool keep_fast = false;
    std::call_once(once, []() { keep_fast = getenv("PS3RECOMP_MSL_FAST") != nullptr; });
    return keep_fast;
}

/* PS3RECOMP_MSL_INVARIANT=0: omit [[invariant]] on vertex position. */
bool msl_invariant()
{
    static std::once_flag once;
    static bool on = true;
    std::call_once(once, []() {
        const char* e = getenv("PS3RECOMP_MSL_INVARIANT");
        on = !(e && *e && atoi(e) == 0);
    });
    return on;
}

#if defined(PS3RECOMP_HAVE_MSL_TRANSLATION)

bool glslang_ready()
{
    static std::once_flag once;
    static bool ok = false;
    std::call_once(once, []() {
        ok = glslang::InitializeProcess();
    });
    return ok;
}

bool hlsl_to_spirv(const char* hlsl, EShLanguage lang, std::vector<unsigned int>& spirv,
                   char* log, u32 log_size)
{
    const EShMessages msgs = (EShMessages)(EShMsgSpvRules | EShMsgVulkanRules | EShMsgReadHlsl);

    glslang::TShader shader(lang);
    const char* strings[1] = { hlsl };
    shader.setStrings(strings, 1);
    shader.setEnvInput(glslang::EShSourceHlsl, lang, glslang::EShClientVulkan, 100);
    shader.setEnvClient(glslang::EShClientVulkan, glslang::EShTargetVulkan_1_1);
    shader.setEnvTarget(glslang::EShTargetSpv, glslang::EShTargetSpv_1_3);
    shader.setPreamble("#define RSX_FRAGCOORD_W_IS_RCP 1\n");
    shader.setEntryPoint("main");
    shader.setAutoMapBindings(true);
    shader.setAutoMapLocations(true);
    if (!shader.parse(GetDefaultResources(), 100, false, msgs)) {
        put_log(log, log_size, "HLSL parse", shader.getInfoLog());
        return false;
    }

    glslang::TProgram program;
    program.addShader(&shader);
    if (!program.link(msgs)) {
        put_log(log, log_size, "HLSL link", program.getInfoLog());
        return false;
    }
    if (!program.mapIO()) {
        put_log(log, log_size, "HLSL io map", program.getInfoLog());
        return false;
    }

    spv::SpvBuildLogger logger;
    glslang::SpvOptions opts;
    opts.disableOptimizer = false;
    glslang::GlslangToSpv(*program.getIntermediate(lang), spirv, &logger, &opts);
    if (spirv.empty()) {
        put_log(log, log_size, "SPIR-V generation", logger.getAllMessages().c_str());
        return false;
    }
    return true;
}

bool spirv_to_msl(const std::vector<unsigned int>& spirv, bool vertex, char* out, u32 out_size,
                  char* log, u32 log_size)
{
    spvc_context ctx = nullptr;
    if (spvc_context_create(&ctx) != SPVC_SUCCESS || !ctx) {
        put_log(log, log_size, "spvc_context_create failed", nullptr);
        return false;
    }
    bool ok = false;
    spvc_parsed_ir ir = nullptr;
    spvc_compiler comp = nullptr;
    spvc_compiler_options opt = nullptr;
    const char* msl = nullptr;

    if (spvc_context_parse_spirv(ctx, (const SpvId*)spirv.data(), spirv.size(), &ir) != SPVC_SUCCESS) {
        put_log(log, log_size, "SPIR-V parse", spvc_context_get_last_error_string(ctx));
        goto done;
    }
    if (spvc_context_create_compiler(ctx, SPVC_BACKEND_MSL, ir,
                                     SPVC_CAPTURE_MODE_TAKE_OWNERSHIP, &comp) != SPVC_SUCCESS) {
        put_log(log, log_size, "MSL compiler", spvc_context_get_last_error_string(ctx));
        goto done;
    }
    if (spvc_compiler_create_compiler_options(comp, &opt) != SPVC_SUCCESS) {
        put_log(log, log_size, "MSL options", spvc_context_get_last_error_string(ctx));
        goto done;
    }
#if defined(__APPLE__) && TARGET_OS_IPHONE
    spvc_compiler_options_set_uint(opt, SPVC_COMPILER_OPTION_MSL_VERSION, 20400u);
    spvc_compiler_options_set_uint(opt, SPVC_COMPILER_OPTION_MSL_PLATFORM, SPVC_MSL_PLATFORM_IOS);
#else
    spvc_compiler_options_set_uint(opt, SPVC_COMPILER_OPTION_MSL_VERSION, 20100u);
    spvc_compiler_options_set_uint(opt, SPVC_COMPILER_OPTION_MSL_PLATFORM, SPVC_MSL_PLATFORM_MACOS);
#endif
    spvc_compiler_options_set_bool(opt, SPVC_COMPILER_OPTION_MSL_ENABLE_DECORATION_BINDING, SPVC_TRUE);
    if (spvc_compiler_install_compiler_options(comp, opt) != SPVC_SUCCESS) {
        put_log(log, log_size, "MSL options install", spvc_context_get_last_error_string(ctx));
        goto done;
    }
    if (spvc_compiler_compile(comp, &msl) != SPVC_SUCCESS || !msl) {
        put_log(log, log_size, "MSL emit", spvc_context_get_last_error_string(ctx));
        goto done;
    }
    {
        std::string text(msl);
        if (!msl_keep_fast())
            for (size_t at = 0; (at = text.find("fast::", at)) != std::string::npos; at += 9)
                text.replace(at, 6, "precise::");
        if (vertex && msl_invariant()) {
            const size_t at = text.find("[[position]]");
            if (at != std::string::npos) text.replace(at, 12, "[[position, invariant]]");
        }
        if (text.size() + 1 > out_size) {
            put_log(log, log_size, "MSL output buffer too small", nullptr);
            goto done;
        }
        memcpy(out, text.c_str(), text.size() + 1);
    }
    ok = true;
done:
    spvc_context_destroy(ctx);
    return ok;
}

bool translate(const char* hlsl, int stage, std::string& msl, char* log, u32 log_size)
{
    if (!glslang_ready()) {
        put_log(log, log_size, "glslang::InitializeProcess failed", nullptr);
        return false;
    }
    const EShLanguage lang = (stage == RSX_SHADER_STAGE_VERTEX) ? EShLangVertex : EShLangFragment;
    std::vector<unsigned int> spirv;
    if (!hlsl_to_spirv(hlsl, lang, spirv, log, log_size)) return false;
    std::vector<char> out(512u * 1024u);
    if (!spirv_to_msl(spirv, stage == RSX_SHADER_STAGE_VERTEX, out.data(), (u32)out.size(), log, log_size)) return false;
    msl = out.data();
    return true;
}

#endif /* PS3RECOMP_HAVE_MSL_TRANSLATION */

/* ---- on-disk RMSL cache + single-file MSLP shader pack ------------------- */

const u32 kCacheFormat = 1;
const u32 kCacheMagic  = 0x4C534D52u;   /* "RMSL" */
const char kTranslatorBuild[24] = "rsx_shader_msl_abi_v1";
const int kHeaderWords = 16;

/* Compact single-file shader pack ("MSLP" v1):
 *   Header (16 bytes): magic "MSLP" (u32 LE), version=1 (u32 LE), count (u32 LE), flags (u32 LE)
 *   Index  (count * 28 bytes, sorted by hash):
 *     u64 key_hash, u64 data_offset, u32 comp_size, u32 key_size, u32 msl_size
 *   Data:
 *     zlib-compressed (key_bytes + msl_bytes) per entry (or raw if comp_size == 0). */
const u32 kPackMagic   = 0x504C534Du;   /* "MSLP" */
const u32 kPackVersion = 1u;

#pragma pack(push, 1)
struct PackHeader {
    uint32_t magic;
    uint32_t version;
    uint32_t count;
    uint32_t flags;
};
struct PackEntry {
    uint64_t hash;
    uint64_t offset;
    uint32_t comp_size;
    uint32_t key_size;
    uint32_t msl_size;
};
#pragma pack(pop)

uint64_t fnv1a_64(const std::string& key)
{
    uint64_t h = 0xcbf29ce484222325ull;
    for (unsigned char ch : key) { h ^= ch; h *= 0x100000001b3ull; }
    return h;
}

struct MslPack {
    bool loaded = false;
    std::string path;
    std::vector<PackEntry> index;
    std::vector<uint8_t> blob; /* kept in RAM (~10-15 MB for 10k shaders) for lock-free O(log N) lookup */

    bool open(const std::string& p)
    {
        loaded = false;
        index.clear();
        blob.clear();
        path = p;
        if (p.empty()) return false;
        FILE* f = fopen(p.c_str(), "rb");
        if (!f) return false;
        fseek(f, 0, SEEK_END);
        const long sz = ftell(f);
        fseek(f, 0, SEEK_SET);
        if (sz < (long)sizeof(PackHeader)) { fclose(f); return false; }
        PackHeader hdr{};
        if (fread(&hdr, sizeof hdr, 1, f) != 1 || hdr.magic != kPackMagic || hdr.version != kPackVersion) {
            fclose(f);
            return false;
        }
        const uint64_t idx_bytes = (uint64_t)hdr.count * sizeof(PackEntry);
        if (sizeof(PackHeader) + idx_bytes > (uint64_t)sz) { fclose(f); return false; }
        index.resize(hdr.count);
        if (hdr.count > 0 && fread(index.data(), sizeof(PackEntry), hdr.count, f) != hdr.count) {
            index.clear();
            fclose(f);
            return false;
        }
        const size_t data_bytes = (size_t)sz - (size_t)(sizeof(PackHeader) + idx_bytes);
        blob.resize(data_bytes);
        if (data_bytes > 0 && fread(blob.data(), 1, data_bytes, f) != data_bytes) {
            index.clear();
            blob.clear();
            fclose(f);
            return false;
        }
        fclose(f);
        loaded = true;
        fprintf(stderr, "[rsx-msl-pack] loaded %s (%u pre-translated shaders, %.2f MiB)\n",
                p.c_str(), hdr.count, (double)sz / (1024.0 * 1024.0));
        return true;
    }

    bool lookup(uint64_t h, const std::string& key, std::string& out_msl) const
    {
        if (!loaded || index.empty()) return false;
        const size_t data_base = sizeof(PackHeader) + index.size() * sizeof(PackEntry);
        auto it = std::lower_bound(index.begin(), index.end(), h,
                                   [](const PackEntry& e, uint64_t v) { return e.hash < v; });
        for (; it != index.end() && it->hash == h; ++it) {
            if (it->key_size != key.size() || it->msl_size == 0 || it->msl_size > (16u << 20)) continue;
            if (it->offset < data_base) continue;
            const size_t rel = (size_t)(it->offset - data_base);
            const size_t total_raw = (size_t)it->key_size + (size_t)it->msl_size;
            if (it->comp_size == 0) {
                if (rel + total_raw > blob.size()) continue;
                if (memcmp(blob.data() + rel, key.data(), key.size()) != 0) continue;
                out_msl.assign(reinterpret_cast<const char*>(blob.data() + rel + it->key_size), it->msl_size);
                return true;
            }
#if RSX_MSL_HAVE_ZLIB
            if (rel + it->comp_size > blob.size()) continue;
            std::vector<uint8_t> dec(total_raw);
            uLongf dst_len = (uLongf)total_raw;
            if (uncompress(dec.data(), &dst_len, blob.data() + rel, (uLong)it->comp_size) != Z_OK ||
                dst_len != total_raw) {
                continue;
            }
            if (memcmp(dec.data(), key.data(), key.size()) != 0) continue;
            out_msl.assign(reinterpret_cast<const char*>(dec.data() + it->key_size), it->msl_size);
            return true;
#endif
        }
        return false;
    }
};

struct Cache {
    std::mutex lock;
    std::unordered_map<std::string, std::string> map;
    std::string dir;
    bool dir_read = false;
    MslPack pack;
    bool pack_read = false;
    RsxMslCacheStats stats = {};
};

Cache& cache()
{
    static Cache c;
    return c;
}

void ensure_sources_locked(Cache& c)
{
    if (!c.dir_read) {
        const char* e = getenv("PS3RECOMP_MSL_CACHE");
        c.dir = (e && *e) ? e : "";
        c.dir_read = true;
    }
    if (!c.pack_read) {
        const char* p = getenv("PS3RECOMP_MSL_PACK");
        if (p && *p) c.pack.open(p);
        c.pack_read = true;
    }
}

std::string cache_key(const char* hlsl, int stage)
{
    std::string key(1, (char)('0' + stage));
    key += msl_keep_fast() ? 'f' : 'p';
    key += msl_invariant() ? 'i' : 'n';
    key += hlsl;
    return key;
}

std::string cache_path(const std::string& dir, uint64_t h)
{
    char name[40];
    snprintf(name, sizeof name, "/%016llx.msl", (unsigned long long)h);
    return dir + name;
}

#if defined(PS3RECOMP_HAVE_MSL_TRANSLATION)
void cache_header(u32 hdr[kHeaderWords], const std::string& key, size_t msl_bytes)
{
    const glslang::Version v = glslang::GetVersion();
    unsigned sx_major = 0, sx_minor = 0, sx_patch = 0;
    spvc_get_version(&sx_major, &sx_minor, &sx_patch);
    hdr[0] = kCacheMagic; hdr[1] = kCacheFormat;
    hdr[2] = (u32)v.major; hdr[3] = (u32)v.minor; hdr[4] = (u32)v.patch;
    hdr[5] = sx_major; hdr[6] = sx_minor; hdr[7] = sx_patch;
    memcpy(&hdr[8], kTranslatorBuild, sizeof kTranslatorBuild);
    hdr[14] = (u32)key.size(); hdr[15] = (u32)msl_bytes;
}
#endif

bool cache_load(const std::string& path, const std::string& key, std::string& msl)
{
    FILE* f = fopen(path.c_str(), "rb");
    if (!f) return false;
    u32 hdr[kHeaderWords];
    bool ok = fread(hdr, sizeof hdr, 1, f) == 1 &&
              hdr[0] == kCacheMagic && hdr[1] == kCacheFormat &&
              memcmp(&hdr[8], kTranslatorBuild, sizeof kTranslatorBuild) == 0 &&
              hdr[14] == (u32)key.size() &&
              hdr[15] != 0 && hdr[15] <= (16u << 20);
#if defined(PS3RECOMP_HAVE_MSL_TRANSLATION)
    if (ok) {
        u32 want[kHeaderWords];
        cache_header(want, key, 0);
        ok = memcmp(&hdr[2], &want[2], 6 * sizeof(u32)) == 0;
    }
#endif
    if (ok) {
        std::string stored(key.size(), '\0');
        ok = fread(&stored[0], 1, stored.size(), f) == stored.size() && stored == key;
    }
    if (ok) {
        msl.assign(hdr[15], '\0');
        ok = fread(&msl[0], 1, msl.size(), f) == msl.size();
    }
    fclose(f);
    if (!ok) msl.clear();
    return ok;
}

#if defined(PS3RECOMP_HAVE_MSL_TRANSLATION)
void cache_store(const std::string& path, const std::string& key, const std::string& msl)
{
    char suffix[48];
    snprintf(suffix, sizeof suffix, ".%zx.tmp", std::hash<std::thread::id>{}(std::this_thread::get_id()));
    const std::string tmp = path + suffix;
    FILE* f = fopen(tmp.c_str(), "wb");
    if (!f) return;
    u32 hdr[kHeaderWords];
    cache_header(hdr, key, msl.size());
    bool ok = fwrite(hdr, sizeof hdr, 1, f) == 1 &&
              fwrite(key.data(), 1, key.size(), f) == key.size() &&
              fwrite(msl.data(), 1, msl.size(), f) == msl.size();
    ok = (fclose(f) == 0) && ok;
#ifdef _WIN32
    if (ok) remove(path.c_str());
#endif
    if (!ok || rename(tmp.c_str(), path.c_str()) != 0) remove(tmp.c_str());
}
#endif

} // namespace

extern "C" int rsx_hlsl_to_msl_available(void)
{
#if defined(PS3RECOMP_HAVE_MSL_TRANSLATION)
    return 1;
#else
    Cache& c = cache();
    std::lock_guard<std::mutex> guard(c.lock);
    ensure_sources_locked(c);
    return (c.pack.loaded || !c.dir.empty()) ? 1 : 0;
#endif
}

extern "C" int rsx_hlsl_to_msl(const char* hlsl, int stage,
                               char* out, u32 out_size,
                               char* log, u32 log_size)
{
    if (log && log_size) log[0] = '\0';
    if (!hlsl || !out || out_size == 0) {
        put_log(log, log_size, "bad arguments", nullptr);
        return -1;
    }
    out[0] = '\0';
    if (stage != RSX_SHADER_STAGE_VERTEX && stage != RSX_SHADER_STAGE_FRAGMENT) {
        put_log(log, log_size, "unknown shader stage", nullptr);
        return -1;
    }

    Cache& c = cache();
    const std::string key = cache_key(hlsl, stage);
    const uint64_t h = fnv1a_64(key);
    std::string dir;
    const MslPack* pack_ptr = nullptr;
    std::string msl;
    bool hit = false;
    {
        std::lock_guard<std::mutex> guard(c.lock);
        ensure_sources_locked(c);
        auto it = c.map.find(key);
        if (it != c.map.end()) {
            c.stats.memory_hits++;
            msl = it->second;
            hit = true;
        } else {
            dir = c.dir;
            if (c.pack.loaded) pack_ptr = &c.pack;
        }
    }
    if (!hit) {
        bool disk_hit = (pack_ptr && pack_ptr->lookup(h, key, msl));
        if (!disk_hit && !dir.empty()) {
            disk_hit = cache_load(cache_path(dir, h), key, msl);
        }
        if (!disk_hit) {
#if defined(PS3RECOMP_HAVE_MSL_TRANSLATION)
            if (!translate(hlsl, stage, msl, log, log_size)) return -1;
            if (!dir.empty()) cache_store(cache_path(dir, h), key, msl);
#else
            put_log(log, log_size, "MSL shader miss (not in PS3RECOMP_MSL_PACK / PS3RECOMP_MSL_CACHE)", nullptr);
            return -1;
#endif
        }
        std::lock_guard<std::mutex> guard(c.lock);
        if (disk_hit) c.stats.disk_hits++;
        else          c.stats.translations++;
        auto res = c.map.emplace(key, msl);
        if (!res.second) msl = res.first->second;
    }
    if (msl.size() + 1 > out_size) {
        put_log(log, log_size, "MSL output buffer too small", nullptr);
        return -1;
    }
    memcpy(out, msl.c_str(), msl.size() + 1);
    return 0;
}

extern "C" void rsx_hlsl_to_msl_cache_stats(RsxMslCacheStats* out)
{
    Cache& c = cache();
    std::lock_guard<std::mutex> guard(c.lock);
    if (out) *out = c.stats;
}

extern "C" void rsx_hlsl_to_msl_cache_reset(void)
{
    Cache& c = cache();
    std::lock_guard<std::mutex> guard(c.lock);
    c.map.clear();
    c.dir_read = false;
    c.pack_read = false;
    c.pack.loaded = false;
    c.pack.index.clear();
    c.pack.blob.clear();
    c.stats = {};
}
