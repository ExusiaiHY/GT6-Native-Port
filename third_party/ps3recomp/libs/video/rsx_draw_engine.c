/*
 * ps3recomp - platform-neutral RSX draw engine (see rsx_draw_engine.h)
 *
 * The orchestration carried across from libs/video/rsx_live_draw.c, the
 * NV4097 -> D3D12 engine a title has shipped on. Line numbers in the comments
 * below are that file's, so the two can be read side by side; the file itself
 * is vendored and stays exactly as it is.
 *
 * What is deliberately left out, because it is not renderer behaviour a title
 * needs: the shader disk cache, movie mode and its compositor, the a010
 * probe, and every YZ_PERF_PROFILE block.
 */
#include "rsx_draw_engine.h"

#include "rsx_fp_decompiler.h"
#include "rsx_primitives.h"
#include "rsx_restart_cuts.h"
#include "rsx_vertex_formats.h"
#include "rsx_vp_decompiler.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#if defined(__ARM_NEON) || defined(__aarch64__)
#include <arm_neon.h>
#endif
#if defined(__aarch64__) && defined(__ARM_FEATURE_CRC32)
#include <arm_acle.h>
#endif
#include "ps3emu/log_first.h"

/* Guest memory and the RSX offset resolvers, declared the way every backend
 * that reads guest data declares them (rsx_vertex_fetch.h). */
extern u8* vm_base;
u32 cellGcmResolveLocated(int local, u32 offset);
/* cellGcmSys.c: the display buffers registered before the engine came up. */
void cellGcm_replay_display_buffers_to_engine(void);
/* Non-zero only when the offset's page is in the IO table, so a caller can
 * tell IO-mapped main memory from "assume VRAM". */
u32 cellGcmResolveIO(u32 offset);
/* The guest VM's OOB guard: the size a host backed, or 0 for "the whole 32-bit
 * space is backed and no check is needed" (runtime/memory/vm.h). */
extern u32 ppu_vm_size;

/* ------------------------------------------------------------------------- */

#define ENG_MAX_SURFACES   64
#define ENG_MAX_ZDEPTHS    64
#define ENG_MAX_TEXTURES   RSX_DRAW_ENGINE_TEXTURE_CACHE
#define ENG_MAX_VTEXTURES  64
/* Gran Turismo 6 builds about 4,100 pipelines by its player page and more in
 * its drive (D93); at 8192 (and the Metal backend's 4096) every later program
 * was dropped. The index stores slot + 1 in a u16 (up to 65535) and is kept
 * at twice the table, so with a u16 index of 65536 entries 32768 is the
 * largest table (batch 6 review M-6). */
#define ENG_MAX_PIPELINES  32768
#define ENG_PIPELINE_INDEX 65536u        /* open-addressed key index, 2x the table */
#define ENG_VP_MEMO        64
#define ENG_MAX_BATCHES    4096
#define ENG_VERT_STRIDE    (RSX_DSP_NUM_VERTEX_ATTR * 16u)
#define ENG_INVALID        0xFFFFFFFFu
/* Guest textures larger than this are a misdecoded register, not an image;
 * rsx_live_draw.c rejects the same 4096 bound (2033). */
#define ENG_MAX_TEX_DIM    4096u
/* A surface declaration beyond this is a guest pointer read as clip
 * dimensions. rsx_live_draw.c's surface-guard (2625) preserves the existing
 * target rather than destroying a live one. */
#define ENG_MAX_SURFACE_DIM 8192u

#define ENG_VP_CB_BYTES    ((RSX_DSP_NUM_CONSTANTS + 2) * 16u)
#define ENG_FP_MAX_BYTES   0x10000u

#define M_ALPHA_TEST_ENABLE   0x0304
#define M_ALPHA_FUNC          0x0308
#define M_AA_CONTROL          0x1D7C
#define M_ALPHA_REF           0x030C
#define M_BLEND_ENABLE        0x0310
#define M_BLEND_SFACTOR       0x0314
#define M_BLEND_DFACTOR       0x0318
#define M_BLEND_COLOR         0x031C
#define M_BLEND_EQUATION      0x0320
#define M_BLEND_COLOR2        0x037C
#define M_COLOR_MASK          0x0324
#define M_STENCIL_TEST_ENABLE 0x0328
#define M_STENCIL_MASK        0x032C
#define M_STENCIL_FUNC        0x0330
#define M_STENCIL_FUNC_REF    0x0334
#define M_STENCIL_FUNC_MASK   0x0338
#define M_STENCIL_OP_FAIL     0x033C
#define M_STENCIL_OP_ZFAIL    0x0340
#define M_STENCIL_OP_ZPASS    0x0344
#define M_TWO_SIDED_STENCIL   0x0348
#define M_BACK_STENCIL_MASK   0x034C
#define M_BACK_STENCIL_FUNC   0x0350
#define M_BACK_STENCIL_OP_FAIL  0x035C
#define M_BACK_STENCIL_OP_ZFAIL 0x0360
#define M_BACK_STENCIL_OP_ZPASS 0x0364
#define M_DEPTH_BOUNDS_ENABLE 0x0380
#define M_DEPTH_BOUNDS_MIN    0x0384
#define M_DEPTH_BOUNDS_MAX    0x0388
#define M_SCISSOR_HORIZONTAL  0x08C0
#define M_SCISSOR_VERTICAL    0x08C4
#define M_DEPTH_FUNC          0x0A6C
#define M_DEPTH_WRITE         0x0A70
#define M_DEPTH_TEST_ENABLE   0x0A74
#define M_ZSTENCIL_CLEAR      0x1D8C
#define M_POLY_OFFSET_POINT   0x0A60
#define M_POLY_OFFSET_LINE    0x0A64
#define M_POLY_OFFSET_FILL    0x0A68
#define M_POLY_OFFSET_FACTOR  0x0A78
#define M_POLY_OFFSET_BIAS    0x0A7C

/* ---- module state -------------------------------------------------------- */

typedef struct {
    u32 location, offset;
    u32 w, h;
    u32 pitch;              /* guest bytes per row, from SET_SURFACE_PITCH */
    u32 aa_grid;            /* samples per pixel, aa_sx | aa_sy << 8          */
    rsx_be_format fmt;
    u32 handle;
    u32 feedback;          /* last immutable own-target copy, engine-owned */
    u32 feedback_rect;     /* last top-left rectangle copy (eng_color_feedback_subrect) */
    u32 border_cube;       /* cached GPU snapshot of a linear border cube inside this surface */
    u32 border_cube_off, border_cube_w, border_cube_mips, border_cube_fmt;
    u64 border_cube_serial;
    u64 color_serial;       /* g.write_serial of the last colour write, or 0 */
    u64 flushed_serial;     /* color_serial at last GPU submit_and_wait      */
    u32 write_frame;        /* g.frames of that write                        */
    int guest_dirty;        /* rendered since guest memory last got a copy   */
    u32 last_use;           /* g.frames when last bound, sampled or presented */
    u64 guest_row_tag[4];   /* per-row sampled guest words (ENG_TAG_GRID=4)  */
    int guest_tagged;       /* guest_row_tag holds a sample                  */
    u64 b_serial;           /* color_serial when a border read last stored   */
    u32 b_lo, b_hi;         /* the whole rows [b_lo, b_hi) stored then       */
    u32 put_seen;           /* its display buffer's SPU PUT count then       */
    u32 gbpp;               /* guest bytes per pixel of its colour format    */
    /* What this surface's own draws and clears covered since its first write
     * this frame, [x0, x1) x [y0, y1) in its pixels (empty when x1 <= x0); a
     * surface overlapping it takes that rectangle (eng_take_overlaps). */
    u32 own_frame, own_x0, own_y0, own_x1, own_y1;
} eng_surface;

typedef struct {
    u32 location, offset;
    u32 w, h;
    u32 handle;
    u32 snapshot;          /* sampleable copy, or 0                        */
    u32 snap_w, snap_h;    /* the region that copy holds                    */
    int cleared;
    int had_write;
    int snapshot_valid;
    u64 depth_serial;      /* g.write_serial of the last depth write or clear */
    int guest_dirty;       /* written since guest memory last got a copy     */
    u32 zfmt, pitch;       /* SURFACE_FORMAT depth field and zeta pitch then */
    u32 used_w, used_h;    /* the clip that write went through              */
    u32 conv;              /* depth_as_color of the depth at conv_serial, or 0 */
    u32 conv_w, conv_h, conv_fmt;
    u64 conv_serial;
    u32 last_use;          /* g.frames when last bound or sampled             */
    u32 ext_w, ext_h;      /* the largest clip it was bound with: past it,
                            * nothing was drawn or cleared (eng_clear_rect) */

} eng_zdepth;

typedef struct {
    u32 location, offset, format, width, height, pitch, remap, cubemap;
    u32 handle;
    u64 content_hash;
    u64 sparse_hash;            /* eng_texture_sparse_hash, the per-frame check */
    u32 last_full_frame;        /* g.frames of the last full content hash */
    u32 last_hash_frame;
    u64 last_use_serial;
    u32 depth;                  /* slices of a 3D texture, else 1 */
    u32 levels;                 /* SET_TEXTURE_FORMAT mipmap count it was built with */
    int rewritten;              /* guest bytes rewritten by the engine itself */

} eng_texture;

typedef struct {
    u64 key;
    u32 handle;
    u8 fixed;
    u16 tex_used;           /* units the pixel program samples */
    u64 fp_hash;            /* eng_fp_debug_hash of the guest fragment program */
} eng_pipeline;

typedef struct { u32 first, count; } eng_batch;

/* A vertex program's identity hash, remembered with the exact bytes it was
 * computed from: the transform program changes only on upload, but every
 * draw re-derives the pipeline key from it. */
typedef struct {
    const u8* uc;
    u32 bytes;
    int branch_bits_used;
    u32 input_mask;
    u32 vtex_used;
    u64 seed, hash;
    u8 copy[RSX_DSP_VP_INSTR * 16u];
} eng_vp_memo;

typedef struct {
    u32 location, offset, pitch, width, height;
    int valid;
} eng_display_buffer;

static struct {
    const rsx_draw_backend* be;
    int ready;
    int default_on;
    u32 width, height;

    rsx_dispatch rsx;
    rsx_dsp_texture decoded_textures[RSX_DSP_NUM_TEXTURES];
    u32 decoded_textures_valid;

    eng_surface surfaces[ENG_MAX_SURFACES];
    u64 own_dirty_mask;     /* bit i set when surfaces[i] has untaken own-draws this frame */
    u32 own_dirty_frame;
    u64 overlap_copies;     /* copies between overlapping surfaces taken */
    u64 reads_mips;         /* mipmapped copies of a surface's levels (m)  */
    u32 n_surfaces;
    eng_zdepth zdepths[ENG_MAX_ZDEPTHS];
    u32 n_zdepths;
    eng_texture textures[ENG_MAX_TEXTURES];
    u32 n_textures;
    eng_pipeline pipelines[ENG_MAX_PIPELINES];
    u32 n_pipelines;
    u16 pipeline_index[ENG_PIPELINE_INDEX];   /* pipelines[] slot + 1, 0 = empty */
    eng_vp_memo vp_memo[ENG_VP_MEMO];
    u32 vp_memo_next;
    /* Fast O(1) memo of the currently active vertex program (valid while
     * rsx.vp_ucode_gen and VP_START_FROM_ID have not changed). */
    int vp_active_valid;
    u32 vp_active_gen;
    u32 vp_active_start;
    u32 vp_active_instrs;
    u32 vp_active_input_mask;
    u32 vp_active_vtex_used;
    int vp_active_branch_used;
    u64 vp_active_hash;
    /* Generation counter for VP constants already copied into g.vp_cb. */
    int vp_cb_valid;
    u32 vp_cb_const_gen;
    u64 vp_cb_gen;
    float vp_cb_last_xf[8];
    /* Generation counter bumped by RSX DMA writes to VRAM/guest memory. */
    u32 vram_write_gen;
    u64 geo_cache_bytes;
    eng_display_buffer display_buffers[8];

    u32 frames;
    u64 texture_use_serial;
    u32 guest_draws;
    u32 last_guest_draws;
    u32 frame_draws, frame_clears;            /* issued since the last present */
    u32 last_frame_draws, last_frame_clears;  /* ... in the frame presented last */
    u32 last_present_surface;
    int color_target_set;   /* the title has selected a colour target itself */
    u32 last_rect_w, last_rect_h;   /* the last present_rect's size (0: none) */
    u32 last_flip_buffer;
    /* Reads of part of another colour surface (D87), counted for the run's
     * log (eng_surface_reads_log): s top-left copies; i copies of a
     * rectangle inside a surface; and the i reads left to guest memory
     * because the surface was not drawn recently (stale), guest memory
     * already holds what it drew (in_step), or the copy failed. */
    u64 reads_s, reads_i, reads_i_stale, reads_i_in_step, reads_i_failed;
    u64 reads_cube;         /* cube maps made of six colour surfaces (C)  */
    u64 reads_b, reads_b_stored, reads_b_bytes, reads_b_clean, reads_b_refused, reads_b_plain; /* border textures (B/G, D115, D116) */
    u64 reads_db, reads_db_taken; /* S/s/i reads of a display buffer; with guest writes taken */
    u64 stores_db, stores_db_taken; /* stores of a display buffer to guest memory; ditto */
    u64 surfaces_shared;    /* surfaces made beside another format's (D94) */
    u64 siblings_stale;     /* reads that passed over an older same-format sibling (D95) */
    u64 write_serial;       /* orders colour and depth writes to one address */

    /* staging: decoded texture levels, the constant blocks, the index list */
    u8* tex_staging;
    u32 tex_staging_cap;
    u8* vp_cb;
    u8* fp_cb;
    u32 fp_cb_cap;
    u32* indices;
    u32 index_cap;

    rsx_fp_constant_block fp_constants;
} g;

/* The decompilers' HLSL. The VP decompiler builds bodies up to 192 KB. */
static char s_vs_hlsl[256 * 1024];
static char s_ps_hlsl[256 * 1024];

/* The draw accumulator: one BEGIN_END group's batches, references and cuts. */
static struct {
    eng_batch arr[ENG_MAX_BATCHES];
    u32 n_arr;
    eng_batch idx[ENG_MAX_BATCHES];
    u32 n_idx;
    u32 n_packets;

    rsx_vertex_ref* refs;
    u32 n_refs, cap_refs, n_source_refs;
    int refs_remapped;
    rsx_vertex_remap ref_remap;

    u32* cuts;
    u32 n_cuts, cap_cuts;

    u8* verts;
    u64 verts_cap;
    u32 n_verts;

    /* Canonical ATTR0..15 float4 snapshots for register-based vertices.
     * Bounded separately from compact GPU staging; never fetch stale arrays. */
    float (*immediate)[RSX_DSP_NUM_VERTEX_ATTR][4];
    u32 n_immediate, cap_immediate;

    rsx_vertex_layout_plan layout;
    rsx_vertex_fetch_plan fetch_plan;
    int fetch_ok;

    /* INLINE_ARRAY stream for this group, when the vertices came down the
     * FIFO rather than from a vertex array. */
    const u8* inl;
    u32 inl_bytes;
    u32 inline_dropped_at_begin;
} dc;

/* ---- guest memory -------------------------------------------------------- */

/* rsx_dsp_* locations are RSX_LOCATION_LOCAL = 0 / _MAIN = 1;
 * cellGcmResolveLocated's argument is the opposite sense (1 = local), and
 * getting that backwards resolves every VRAM object through the IO table. */
static rsx_vertex_guest_ptr_fn s_guest_reader;
static void* s_guest_user;

void rsx_draw_engine_set_guest_memory(rsx_vertex_guest_ptr_fn reader, void* user)
{
    s_guest_reader = reader;
    s_guest_user = user;
}

static const u8* eng_guest_ptr(void* user, u32 location, u32 offset,
                               u32 min_bytes)
{
    (void)user;
    if (!min_bytes || min_bytes > (256u << 20)) return NULL;
    /* Only RSX local and main memory are guest memory; the private targets of
     * depth-only passes (ENG_LOCATION_NO_COLOUR) and anything else are not. */
    if (location != RSX_LOCATION_LOCAL && location != RSX_LOCATION_MAIN) return NULL;
    if (s_guest_reader) return s_guest_reader(s_guest_user, location, offset, min_bytes);
    if (!vm_base) return NULL;
    const u32 ea = cellGcmResolveLocated(location == RSX_LOCATION_LOCAL, offset);
    if (!ea) return NULL;
    if (ppu_vm_size && (u64)ea + min_bytes > ppu_vm_size) return NULL;
    return vm_base + ea;
}

static u64 eng_fnv1a(const void* data, u32 n, u64 hash)
{
    const u8* p = (const u8*)data;
    for (u32 i = 0; i < n; i++) { hash ^= p[i]; hash *= 1099511628211ull; }
    return hash;
}

/* Fast 64-bit content digest using ARMv8 hardware CRC32C when available
 * (two interleaved 32-bit CRC streams -> 64 bits at ~25 GB/s). Used only for
 * in-memory mutation detection (textures, FP cache), never persisted. */
static u64 eng_fast_hash64(const u8* src, u32 n)
{
#if defined(__aarch64__) && defined(__ARM_FEATURE_CRC32)
    u32 c0 = 0x811C9DC5u, c1 = 0x9E3779B9u;
    u32 i = 0;
    for (; i + 16u <= n; i += 16u) {
        u64 w0, w1;
        memcpy(&w0, src + i, 8);
        memcpy(&w1, src + i + 8, 8);
        c0 = __crc32cd(c0, w0);
        c1 = __crc32cd(c1, w1);
    }
    if (i + 8u <= n) {
        u64 w0;
        memcpy(&w0, src + i, 8);
        c0 = __crc32cd(c0, w0);
        i += 8u;
    }
    for (; i < n; i++) c1 = __crc32cb(c1, src[i]);
    return ((u64)c0 << 32) | (u64)c1;
#else
    u64 hash = 1469598103934665603ull;
    u32 i = 0;
    for (; i + 8u <= n; i += 8u) {
        u64 word;
        memcpy(&word, src + i, 8);
        hash = (hash ^ word) * 1099511628211ull;
    }
    for (; i < n; i++) hash = (hash ^ src[i]) * 1099511628211ull;
    return hash;
#endif
}

/* Scan VP microcode for TXL (vec_op == 0x19) to find which vertex texture
 * units [0..3] the program actually samples. Stale vertex texture binds on
 * unused units must not multiply pipeline variants. */
static u32 eng_vp_vtex_units(const u8* uc, u32 bytes)
{
    u32 mask = 0;
    if (!uc) return 0;
    for (u32 off = 0; off + 16u <= bytes; off += 16u) {
        u32 d1, d2, d3;
        memcpy(&d1, uc + off + 4, 4);
        memcpy(&d2, uc + off + 8, 4);
        memcpy(&d3, uc + off + 12, 4);
        const u32 vec_op = (d1 >> 22) & 0x1Fu;
        if (vec_op == 0x19u) {
            const u32 unit = (d2 >> 8) & 3u;
            mask |= 1u << unit;
        }
        if (d3 & 1u) break;
    }
    return mask;
}

/* eng_fnv1a(uc, bytes, seed) and branch-bit usage for a vertex program, reused
 * while the bytes are unchanged. */
static u64 eng_vp_hash(const u8* uc, u32 bytes, u64 seed, int* out_branch_used,
                       u32* out_input_mask, u32* out_vtex_used)
{
    if (bytes > sizeof g.vp_memo[0].copy) {
        if (out_branch_used) *out_branch_used = rsx_vp_uses_branch_bits(uc, bytes);
        if (out_vtex_used)   *out_vtex_used   = eng_vp_vtex_units(uc, bytes);
        if (out_input_mask) {
            rsx_vp_input_analysis analysis = { 0xFFFFu, 0 };
            u32 mask = 0xFFFFu;
            if (rsx_vp_analyze_inputs(uc, bytes, &analysis) == (int)(bytes / 16u) &&
                analysis.exact && analysis.input_mask)
                mask = analysis.input_mask;
            *out_input_mask = mask;
        }
        return eng_fnv1a(uc, bytes, seed);
    }
    for (u32 i = 0; i < ENG_VP_MEMO; i++) {
        eng_vp_memo* m = &g.vp_memo[i];
        if (m->uc == uc && m->bytes == bytes && m->seed == seed &&
            !memcmp(m->copy, uc, bytes)) {
            if (out_branch_used) *out_branch_used = m->branch_bits_used;
            if (out_input_mask) *out_input_mask = m->input_mask;
            if (out_vtex_used)  *out_vtex_used  = m->vtex_used;
            return m->hash;
        }
    }
    eng_vp_memo* m = &g.vp_memo[g.vp_memo_next++ % ENG_VP_MEMO];
    m->uc = uc;
    m->bytes = bytes;
    m->seed = seed;
    memcpy(m->copy, uc, bytes);
    m->branch_bits_used = rsx_vp_uses_branch_bits(uc, bytes);
    m->vtex_used        = eng_vp_vtex_units(uc, bytes);
    {
        rsx_vp_input_analysis analysis = { 0xFFFFu, 0 };
        u32 mask = 0xFFFFu;
        if (rsx_vp_analyze_inputs(uc, bytes, &analysis) == (int)(bytes / 16u) &&
            analysis.exact && analysis.input_mask)
            mask = analysis.input_mask;
        m->input_mask = mask;
    }
    m->hash = eng_fnv1a(uc, bytes, seed);
    if (out_branch_used) *out_branch_used = m->branch_bits_used;
    if (out_input_mask) *out_input_mask = m->input_mask;
    if (out_vtex_used)  *out_vtex_used  = m->vtex_used;
    return m->hash;
}

static void eng_vp_active_refresh(void)
{
    const u32 start = rsx_dsp_vp_start(&g.rsx);
    if (g.vp_active_valid && g.vp_active_gen == g.rsx.vp_ucode_gen &&
        g.vp_active_start == start)
        return;
    g.vp_active_valid = 1;
    g.vp_active_gen = g.rsx.vp_ucode_gen;
    g.vp_active_start = start;
    g.vp_active_instrs = 0;
    g.vp_active_input_mask = 0xFFFFu;
    g.vp_active_vtex_used = 0;
    g.vp_active_branch_used = 0;
    g.vp_active_hash = 1469598103934665603ull;
    if (start < RSX_DSP_VP_INSTR) {
        const u8* vp_uc = (const u8*)(g.rsx.vp + start * 4);
        const u32 instrs = rsx_vp_program_size_instrs(
            vp_uc, (RSX_DSP_VP_INSTR - start) * 16u);
        g.vp_active_instrs = instrs;
        if (instrs) {
            g.vp_active_hash = eng_vp_hash(vp_uc, instrs * 16u,
                                           1469598103934665603ull,
                                           &g.vp_active_branch_used,
                                           &g.vp_active_input_mask,
                                           &g.vp_active_vtex_used);
        }
    }
}

static u32 eng_pipeline_slot(u64 key)
{
    return (u32)((key ^ (key >> 29)) * 0x9E3779B97F4A7C15ull >> 40) & (ENG_PIPELINE_INDEX - 1u);
}

/* ---- render state -------------------------------------------------------- */

void rsx_draw_engine_decode_render_state(const rsx_dispatch* rsx,
                                         rsx_be_render_state* rs)
{
    memset(rs, 0, sizeof(*rs));
    rs->alpha_test_enable = rsx_dsp_reg(rsx, M_ALPHA_TEST_ENABLE) & 1;
    rs->alpha_func   = rsx_dsp_reg(rsx, M_ALPHA_FUNC);
    rs->alpha_ref_raw = rsx_dsp_reg(rsx, M_ALPHA_REF);
    rsx_dsp_surface sf;
    rsx_dsp_get_surface(rsx, &sf);
    rs->alpha_ref_format = sf.color_format;
    rs->rt_fp16 = sf.color_format == RSX_SURFACE_FMT_F_W16Z16Y16X16;
    rs->blend_enable = rsx_dsp_reg(rsx, M_BLEND_ENABLE) & 1;
    const u32 sfac = rsx_dsp_reg(rsx, M_BLEND_SFACTOR);
    const u32 dfac = rsx_dsp_reg(rsx, M_BLEND_DFACTOR);
    const u32 eq   = rsx_dsp_reg(rsx, M_BLEND_EQUATION);
    rs->sf_rgb = sfac & 0xFFFF; rs->sf_a = sfac >> 16;
    rs->df_rgb = dfac & 0xFFFF; rs->df_a = dfac >> 16;
    rs->eq_rgb = eq & 0xFFFF;   rs->eq_a = eq >> 16;
    rs->depth_test  = rsx_dsp_reg(rsx, M_DEPTH_TEST_ENABLE) & 1;
    rs->depth_write = rsx_dsp_reg(rsx, M_DEPTH_WRITE) & 1;
    rs->depth_func  = rsx_dsp_reg(rsx, M_DEPTH_FUNC);
    rs->cull_enable = rsx_dsp_reg(rsx, 0x183C) & 1;
    rs->cull_face   = rsx_dsp_reg(rsx, 0x1830);
    rs->front_face  = rsx_dsp_reg(rsx, 0x1834);
    /* The RAW register: a game-written 0 is a real "write no colour channel"
     * (a depth-prime pass), and rsx_dispatch_init seeds the nv40 reset value
     * so never-written reads as all-on. */
    rs->color_mask  = rsx_dsp_reg(rsx, M_COLOR_MASK);
    rs->color_mask_mrt = rsx_dsp_reg(rsx, 0x0370) & 0xFFF0u;
    rs->blend_mrt      = rsx_dsp_reg(rsx, 0x036C) & 0xEu;
    rs->stencil_enable    = rsx_dsp_reg(rsx, M_STENCIL_TEST_ENABLE) & 1;
    rs->stencil_two_sided = rsx_dsp_reg(rsx, M_TWO_SIDED_STENCIL) & 1;
    rs->s_func       = rsx_dsp_reg(rsx, M_STENCIL_FUNC);
    rs->s_func_mask  = rsx_dsp_reg(rsx, M_STENCIL_FUNC_MASK) & 0xFF;
    rs->s_write_mask = rsx_dsp_reg(rsx, M_STENCIL_MASK) & 0xFF;
    rs->s_fail       = rsx_dsp_reg(rsx, M_STENCIL_OP_FAIL);
    rs->s_zfail      = rsx_dsp_reg(rsx, M_STENCIL_OP_ZFAIL);
    rs->s_zpass      = rsx_dsp_reg(rsx, M_STENCIL_OP_ZPASS);
    rs->bs_func      = rsx_dsp_reg(rsx, M_BACK_STENCIL_FUNC);
    rs->bs_fail      = rsx_dsp_reg(rsx, M_BACK_STENCIL_OP_FAIL);
    rs->bs_zfail     = rsx_dsp_reg(rsx, M_BACK_STENCIL_OP_ZFAIL);
    rs->bs_zpass     = rsx_dsp_reg(rsx, M_BACK_STENCIL_OP_ZPASS);
    rs->depth_bounds_test = rsx_dsp_reg(rsx, M_DEPTH_BOUNDS_ENABLE) & 1;
    rs->alpha_to_coverage = (rsx_dsp_reg(rsx, M_AA_CONTROL) >> 4) & 1;
    /* Alpha to one is applied with antialiasing off too (bit 0 clear), as
     * alpha to coverage is (D88, D92): GT6 sets 0xFFFF0110 on single-sample
     * targets and the alpha it writes is its colour scale. That the RSX does
     * so with bit 0 clear is not verified; PS3RECOMP_ENG_ALPHA_TO_ONE=0 turns
     * it off for an A/B (batch 6 review I-1). */
    static int a2one = -1;
    if (a2one < 0) {
        const char* e = getenv("PS3RECOMP_ENG_ALPHA_TO_ONE");
        a2one = !(e && *e && atoi(e) == 0);
        /* The run's log says when the A/B is in force (batch 7 review M-1). */
        if (!a2one) fprintf(stderr, "[rsx engine] alpha to one off (PS3RECOMP_ENG_ALPHA_TO_ONE=0)\n");
    }
    rs->alpha_to_one      = a2one ? (rsx_dsp_reg(rsx, M_AA_CONTROL) >> 8) & 1 : 0;
}

u64 rsx_draw_engine_hash_render_state(const rsx_be_render_state* rs, u64 hash)
{
    /* Canonicalize dead/inactive state fields so irrelevant register leftovers
     * (e.g. previous pass's blend factors when blend_enable==0, or stencil ops
     * when stencil_enable==0) do not spawn duplicate pipelines and PSO compiles. */
    const u32 at_en = rs->alpha_test_enable ? 1u : 0u;
    const u32 at_fn = at_en ? rs->alpha_func : 0u;
    const u32 bl_en = rs->blend_enable ? 1u : 0u;
    const u32 bl_mrt = rs->blend_mrt;
    const int any_bl = (bl_en || bl_mrt);
    const u32 sf_rgb = any_bl ? rs->sf_rgb : 0u;
    const u32 df_rgb = any_bl ? rs->df_rgb : 0u;
    const u32 sf_a   = any_bl ? rs->sf_a   : 0u;
    const u32 df_a   = any_bl ? rs->df_a   : 0u;
    const u32 eq_rgb = any_bl ? rs->eq_rgb : 0u;
    const u32 eq_a   = any_bl ? rs->eq_a   : 0u;
    const u32 dt_en  = rs->depth_test ? 1u : 0u;
    const u32 dt_wr  = dt_en ? (rs->depth_write ? 1u : 0u) : 0u;
    const u32 dt_fn  = dt_en ? rs->depth_func : 0u;
    const u32 cu_en  = rs->cull_enable ? 1u : 0u;
    const u32 cu_fc  = cu_en ? rs->cull_face : 0u;
    const u32 cmask  = ((rs->color_mask & 0xFF000000u) ? 0x01000000u : 0u) |
                       ((rs->color_mask & 0x00FF0000u) ? 0x00010000u : 0u) |
                       ((rs->color_mask & 0x0000FF00u) ? 0x00000100u : 0u) |
                       ((rs->color_mask & 0x000000FFu) ? 0x00000001u : 0u);
    const u32 st_en  = rs->stencil_enable ? 1u : 0u;
    const u32 st_2s  = st_en ? (rs->stencil_two_sided ? 1u : 0u) : 0u;
    const u32 s_fn   = st_en ? rs->s_func       : 0u;
    const u32 s_fm   = st_en ? rs->s_func_mask  : 0u;
    const u32 s_wm   = st_en ? rs->s_write_mask : 0u;
    const u32 s_fl   = st_en ? rs->s_fail       : 0u;
    const u32 s_zf   = st_en ? rs->s_zfail      : 0u;
    const u32 s_zp   = st_en ? rs->s_zpass      : 0u;
    const u32 bs_fn  = st_2s ? rs->bs_func      : 0u;
    const u32 bs_fl  = st_2s ? rs->bs_fail      : 0u;
    const u32 bs_zf  = st_2s ? rs->bs_zfail     : 0u;
    const u32 bs_zp  = st_2s ? rs->bs_zpass     : 0u;
#if defined(__aarch64__) && defined(__ARM_FEATURE_CRC32)
    /* Hardware CRC32C across canonical render-state fields (alpha_ref excluded). */
    u32 c0 = (u32)(hash >> 32) ^ 0x9E3779B9u;
    u32 c1 = (u32)hash ^ 0x85EBCA6Bu;
    c0 = __crc32cw(c0, at_en);                 c1 = __crc32cw(c1, at_fn);
    c0 = __crc32cw(c0, bl_en);                 c1 = __crc32cw(c1, sf_rgb);
    c0 = __crc32cw(c0, df_rgb);                c1 = __crc32cw(c1, sf_a);
    c0 = __crc32cw(c0, df_a);                  c1 = __crc32cw(c1, eq_rgb);
    c0 = __crc32cw(c0, eq_a);                  c1 = __crc32cw(c1, dt_en);
    c0 = __crc32cw(c0, dt_wr);                 c1 = __crc32cw(c1, dt_fn);
    c0 = __crc32cw(c0, cu_en);                 c1 = __crc32cw(c1, cu_fc);
    c0 = __crc32cw(c0, rs->front_face);        c1 = __crc32cw(c1, cmask);
    c0 = __crc32cw(c0, rs->color_mask_mrt);    c1 = __crc32cw(c1, bl_mrt);
    c0 = __crc32cw(c0, rs->rt_fp16);           c1 = __crc32cw(c1, st_en);
    c0 = __crc32cw(c0, st_2s);                 c1 = __crc32cw(c1, s_fn);
    c0 = __crc32cw(c0, s_fm);                  c1 = __crc32cw(c1, s_wm);
    c0 = __crc32cw(c0, s_fl);                  c1 = __crc32cw(c1, s_zf);
    c0 = __crc32cw(c0, s_zp);                  c1 = __crc32cw(c1, bs_fn);
    c0 = __crc32cw(c0, bs_fl);                 c1 = __crc32cw(c1, bs_zf);
    c0 = __crc32cw(c0, bs_zp);                 c1 = __crc32cw(c1, rs->depth_bounds_test);
    c0 = __crc32cw(c0, rs->alpha_to_coverage); c1 = __crc32cw(c1, rs->alpha_to_one);
    c0 = __crc32cw(c0, c1);
    c1 = __crc32cw(c1, c0);
    return ((u64)c0 << 32) | (u64)c1;
#else
#define ENG_HASH_U32(val) do { u32 _t = (val); hash = eng_fnv1a(&_t, sizeof(_t), hash); } while (0)
    ENG_HASH_U32(at_en);  ENG_HASH_U32(at_fn);
    ENG_HASH_U32(bl_en);  ENG_HASH_U32(sf_rgb); ENG_HASH_U32(df_rgb);
    ENG_HASH_U32(sf_a);   ENG_HASH_U32(df_a);   ENG_HASH_U32(eq_rgb); ENG_HASH_U32(eq_a);
    ENG_HASH_U32(dt_en);  ENG_HASH_U32(dt_wr);  ENG_HASH_U32(dt_fn);
    ENG_HASH_U32(cu_en);  ENG_HASH_U32(cu_fc);  ENG_HASH_U32(rs->front_face);
    ENG_HASH_U32(cmask);  ENG_HASH_U32(rs->color_mask_mrt); ENG_HASH_U32(bl_mrt);
    ENG_HASH_U32(rs->rt_fp16);
    ENG_HASH_U32(st_en);  ENG_HASH_U32(st_2s);
    ENG_HASH_U32(s_fn);   ENG_HASH_U32(s_fm);   ENG_HASH_U32(s_wm);
    ENG_HASH_U32(s_fl);   ENG_HASH_U32(s_zf);   ENG_HASH_U32(s_zp);
    ENG_HASH_U32(bs_fn);  ENG_HASH_U32(bs_fl);  ENG_HASH_U32(bs_zf);  ENG_HASH_U32(bs_zp);
    ENG_HASH_U32(rs->depth_bounds_test);
    ENG_HASH_U32(rs->alpha_to_coverage);
    ENG_HASH_U32(rs->alpha_to_one);
#undef ENG_HASH_U32
    return hash;
#endif
}

/* ---- topology expansion -------------------------------------------------- */

/* Every expansion is bounded by the restart cuts, so a strip that the guest
 * broke with the sentinel index gets no connecting triangle across the break.
 * Missing that decode is what upstream's aa7fb63 records as "the exploded
 * spiky mesh that occluded the scene". */
u32 rsx_draw_engine_topology_index_count(u32 primitive, u32 source_refs,
                                         const u32* cuts, u32 cut_count)
{
    const u32 segments = cut_count + 1;
    switch (primitive) {
    case RSX_PRIMITIVE_TRIANGLES:
        return source_refs - source_refs % 3u;
    case RSX_PRIMITIVE_TRIANGLE_STRIP:
    case RSX_PRIMITIVE_TRIANGLE_FAN:
    case RSX_PRIMITIVE_POLYGON: {
        u32 total = 0;
        for (u32 s = 0; s < segments; s++) {
            u32 begin, count;
            rsx_restart_segment_bounds(cuts, cut_count, source_refs, s,
                                       &begin, &count);
            (void)begin;
            if (count >= 3) total += (count - 2) * 3;
        }
        return total;
    }
    case RSX_PRIMITIVE_QUAD_STRIP: {
        /* Two vertices per quad after the first pair, so a segment of n
         * carries (n - 2) / 2 quads and an odd trailing vertex is dropped. */
        u32 total = 0;
        for (u32 s = 0; s < segments; s++) {
            u32 begin, count;
            rsx_restart_segment_bounds(cuts, cut_count, source_refs, s,
                                       &begin, &count);
            (void)begin;
            if (count >= 4) total += ((count - 2u) / 2u) * 6u;
        }
        return total;
    }
    case RSX_PRIMITIVE_QUADS:
        return (source_refs / 4u) * 6u;
    default:
        return 0;
    }
}

static u32 eng_topology_vertex(const u32* occurrence_to_unique, u32 occurrence)
{
    return occurrence_to_unique ? occurrence_to_unique[occurrence] : occurrence;
}

void rsx_draw_engine_write_topology_indices(u32 primitive, u32 source_refs,
                                            const u32* cuts, u32 cut_count,
                                            const u32* occurrence_to_unique,
                                            u32* indices)
{
    u32 write = 0;
    const u32 segments = cut_count + 1;
    switch (primitive) {
    case RSX_PRIMITIVE_TRIANGLES: {
        const u32 count = source_refs - source_refs % 3u;
        for (u32 o = 0; o < count; o++)
            indices[write++] = eng_topology_vertex(occurrence_to_unique, o);
        break;
    }
    case RSX_PRIMITIVE_TRIANGLE_STRIP:
        for (u32 s = 0; s < segments; s++) {
            u32 begin, count;
            rsx_restart_segment_bounds(cuts, cut_count, source_refs, s,
                                       &begin, &count);
            if (count < 3) continue;
            /* Odd triangles swap their first two vertices, so the whole strip
             * keeps one winding. */
            for (u32 i = 0; i + 2 < count; i++) {
                indices[write++] = eng_topology_vertex(
                    occurrence_to_unique, begin + i + (i & 1u));
                indices[write++] = eng_topology_vertex(
                    occurrence_to_unique, begin + i + 1u - (i & 1u));
                indices[write++] = eng_topology_vertex(
                    occurrence_to_unique, begin + i + 2u);
            }
        }
        break;
    /* A polygon is a convex fan around its own first vertex, which is what
     * both of this tree's other renderers make of one. */
    case RSX_PRIMITIVE_TRIANGLE_FAN:
    case RSX_PRIMITIVE_POLYGON:
        for (u32 s = 0; s < segments; s++) {
            u32 begin, count;
            rsx_restart_segment_bounds(cuts, cut_count, source_refs, s,
                                       &begin, &count);
            if (count < 3) continue;
            for (u32 i = 1; i + 1 < count; i++) {
                indices[write++] = eng_topology_vertex(occurrence_to_unique, begin);
                indices[write++] = eng_topology_vertex(occurrence_to_unique, begin + i);
                indices[write++] = eng_topology_vertex(occurrence_to_unique, begin + i + 1u);
            }
        }
        break;
    case RSX_PRIMITIVE_QUAD_STRIP:
        for (u32 s = 0; s < segments; s++) {
            u32 begin, count;
            rsx_restart_segment_bounds(cuts, cut_count, source_refs, s,
                                       &begin, &count);
            if (count < 4) continue;
            /* Every quad is split along the diagonal between the two pairs,
             * so each one keeps the strip's winding without alternating the
             * way a triangle strip has to; a cut simply starts the pairing
             * again from the segment's own first vertex. This is the
             * expansion the vtable path's emit_vertices performs. */
            for (u32 q = 0; q + 3 < count; q += 2) {
                indices[write++] = eng_topology_vertex(occurrence_to_unique, begin + q);
                indices[write++] = eng_topology_vertex(occurrence_to_unique, begin + q + 1u);
                indices[write++] = eng_topology_vertex(occurrence_to_unique, begin + q + 2u);
                indices[write++] = eng_topology_vertex(occurrence_to_unique, begin + q + 1u);
                indices[write++] = eng_topology_vertex(occurrence_to_unique, begin + q + 3u);
                indices[write++] = eng_topology_vertex(occurrence_to_unique, begin + q + 2u);
            }
        }
        break;
    case RSX_PRIMITIVE_QUADS:
        for (u32 q = 0; q < source_refs / 4u; q++) {
            const u32 base = q * 4u;
            indices[write++] = eng_topology_vertex(occurrence_to_unique, base);
            indices[write++] = eng_topology_vertex(occurrence_to_unique, base + 1u);
            indices[write++] = eng_topology_vertex(occurrence_to_unique, base + 2u);
            indices[write++] = eng_topology_vertex(occurrence_to_unique, base + 2u);
            indices[write++] = eng_topology_vertex(occurrence_to_unique, base + 3u);
            indices[write++] = eng_topology_vertex(occurrence_to_unique, base);
        }
        break;
    default:
        break;
    }
}

/* Does this primitive become an indexed triangle list, and is the index buffer
 * needed at all? rsx_vertex_topology_plan answers that for the reference
 * engine, whose own expansion stops at quads. Quad strips and polygons are
 * this engine's, so their two cases are decided here rather than in the
 * shared helper, which the vendored rsx_live_draw.c also calls. */
static int eng_topology_rebuild(u32 primitive, int refs_remapped, int* indexed)
{
    if (primitive == RSX_PRIMITIVE_QUAD_STRIP ||
        primitive == RSX_PRIMITIVE_POLYGON) {
        (void)refs_remapped;
        *indexed = 1;
        return 1;
    }
    return rsx_vertex_topology_plan(primitive, refs_remapped, indexed);
}

/* ---- surfaces ------------------------------------------------------------ */

static rsx_be_format eng_surface_format(u32 color_format)
{
    switch (color_format & 0x1Fu) {
    case RSX_SURFACE_FMT_F_W16Z16Y16X16: return RSX_BE_FMT_R16G16B16A16F;
    case 0x0C: return RSX_BE_FMT_R32G32B32A32F;
    case 0x0D: return RSX_BE_FMT_R32F;
    default:   return RSX_BE_FMT_R8G8B8A8;
    }
}

/* Decode the guest's own bytes behind a colour surface into host R,G,B,A rows
 * so a freshly created target starts with what the title CPU-initialised it
 * to. Returns the staging pointer, or NULL when the bytes are unreadable or
 * the format is not one the decoder handles. */
static const void* eng_surface_seed(u32 location, u32 offset, u32 w, u32 h,
                                    rsx_be_format fmt, u32* out_row_bytes)
{
    *out_row_bytes = 0;
    if (fmt != RSX_BE_FMT_R8G8B8A8) return NULL;
    /* Only a surface in IO-mapped MAIN memory is seeded. RSX local memory is
     * reserved and not backed by this tree's guest VM -- runtime/memory/vm.h
     * maps the whole space PROT_NONE and commits main memory and the stacks,
     * leaving a runner to commit what its own title needs -- so reading a VRAM
     * surface's backing would fault long before it could help. Both halves are
     * checked: the DMA context says which space the offset is in, and the IO
     * table says the page is really mapped. */
    if (location != RSX_LOCATION_MAIN ||
        (!s_guest_reader && !cellGcmResolveIO(offset))) return NULL;
    rsx_tex_layout tl;
    /* A8R8G8B8 with the LN bit: a surface is linear, never swizzled. */
    rsx_texture_layout(0x85u | 0x20u, w, h, &tl);
    if (!tl.face_bytes || !tl.dst_row_bytes) return NULL;
    const u8* src = eng_guest_ptr(NULL, location, offset, tl.face_bytes);
    if (!src) return NULL;
    const u32 bytes = tl.dst_row_bytes * tl.rows;
    if (g.tex_staging_cap < bytes) {
        u8* n = (u8*)realloc(g.tex_staging, bytes);
        if (!n) return NULL;
        g.tex_staging = n;
        g.tex_staging_cap = bytes;
    }
    rsx_texture_decode(g.tex_staging, tl.dst_row_bytes, src, w, h, &tl,
                       rsx_texture_argb_is_rgba());
    *out_row_bytes = tl.dst_row_bytes;
    return g.tex_staging;
}

/* The surface and zeta tables keep every target a title has rendered to, and
 * nothing used to take an entry out. A title that runs through enough scenes
 * fills both 64-entry tables, and a target created after that got no slot: a
 * shadow map was rendered nowhere and read back as zeros from guest memory, so
 * every shadow it casts was lost. A full table now gives up the entry used
 * longest ago, if that was before the previous frame; anything this frame or
 * the last one used stays, and with nothing older the table is too small for
 * the frame and the caller gets no slot, as before. What an evicted target
 * held and guest memory never got is gone, as it is for any address the
 * engine never saw. Returns the slot, or ENG_INVALID. */
#define ENG_EVICT_MIN_AGE 2u
static u32 eng_oldest_slot(const char* what, const u32* last_use, size_t stride, u32 n, u32 keep)
{
    u32 best = ENG_INVALID, best_use = 0;
    for (u32 i = 0; i < n; i++) {
        const u32 use = *(const u32*)((const u8*)last_use + i * stride);
        if (i == keep || g.frames - use < ENG_EVICT_MIN_AGE) continue;
        if (best == ENG_INVALID || use < best_use) { best = i; best_use = use; }
    }
    static u32 evict_logs = 0, full_logs = 0;
    if (best != ENG_INVALID ? PS3_LOG_FIRST(evict_logs, 4) : PS3_LOG_FIRST(full_logs, 8))
        fprintf(stderr, "[rsx engine] %s table full: %s\n", what,
                best == ENG_INVALID ? "every entry was used this frame or the last, none evicted"
                                    : "evicting the least recently used");
    return best;
}

/* The colour target for this (location, offset), created or reallocated when
 * the size or format moved. Returns a slot index, or ENG_INVALID.
 * rsx_live_draw.c's surface_get (2605-2690).
 *
 * A smaller clip on the same rows is the same memory, not a new surface: with
 * the same format and pitch, RSX draws into the top-left of what is already
 * there. God of War: Ascension renders its scene into a 1280x720 target, then
 * runs a 640x360 pass at the same address and pitch and copies the full
 * 1280x720 out for its SPU anti-aliasing; recreating the target at 640x360
 * lost the scene and left that quarter of the frame black.
 *
 * Only on the same sample grid, though: an antialiased target is stored at
 * sample resolution, so the same memory declared without antialiasing is a
 * different layout, and drawing it into the larger target would squeeze the
 * frame into its left part.
 *
 * One surface per format at an address, not one per address (D94): a target
 * bound at an address in another format gets a surface of its own beside the
 * one already there, which keeps what it holds. Gran Turismo 6's post chain
 * draws its scratch 0x022C0000 (pitch 8192) as RGBA8 and as FP16 by turns in
 * one pass, and reads each format's tiles back in that format; replacing the
 * surface at each switch lost the other format's tiles, and with the new
 * surface's write serial at 0 a read went to the shadow copy's depth at that
 * address instead (pass-dump source g): white-outs and torn tiles in the
 * driven frames. A read takes the surface of its own format, else the one written
 * last (eng_surface_for_texture); a transfer or a flip takes the one written
 * last. What one format's draws overwrite in another's memory is not seen by
 * a read in the other format (BACKLOG). */
/* The location of the private colour targets of depth-only passes
 * (eng_current_target_set): not RSX_LOCATION_LOCAL or _MAIN, so no texture,
 * transfer, flip or guest-memory store ever matches one. */
#define ENG_LOCATION_NO_COLOUR 0x4E4Fu

/* PS3RECOMP_ENG_WATCH=<lo>-<hi> (RSX offsets, hex; diagnosis, D95): log the
 * colour and depth targets bound over that range and the textures read from
 * it, each with what the engine holds there, up to 64 distinct lines. The
 * question it answers: is memory no host code writes a render target's? */
static int eng_watch_hit(u32 offset, u64 bytes)
{
    static int on = -1; static u32 lo, hi;
    if (on < 0) {
        const char* e = getenv("PS3RECOMP_ENG_WATCH");
        char* end = NULL;
        on = 0;
        if (e) { lo = (u32)strtoul(e, &end, 16);
                 if (end && *end == '-') { hi = (u32)strtoul(end + 1, NULL, 16); on = hi > lo; } }
    }
    return on && (u64)offset < hi && (u64)offset + bytes > lo;
}
static int eng_watch_new(u32 a, u32 b, u32 c, u32 d)
{
    static u32 seen[64][4]; static u32 n;
    for (u32 i = 0; i < n; i++)
        if (seen[i][0] == a && seen[i][1] == b && seen[i][2] == c && seen[i][3] == d) return 0;
    if (n >= 64) return 0;
    seen[n][0] = a; seen[n][1] = b; seen[n][2] = c; seen[n][3] = d; n++;
    return 1;
}

/* ---- GPU snapshot caches (cube, mips, sub-rect, region) ------------------
 * Sampling a colour surface as a 6-face cube, mip chain, top-left sub-rect, or
 * interior region previously allocated a fresh MTLTexture and emitted blit
 * commands on EVERY draw call, breaking the Metal render pass 100-300x/frame.
 * Caching snapshots by (source handle(s), color_serial(s), geometry) keeps one
 * copy per surface write and preserves the active render pass across draws. */
#define ENG_SNAP_CUBE_CAP   16u
#define ENG_SNAP_MIPS_CAP   16u
#define ENG_SNAP_RECT_CAP   32u
#define ENG_SNAP_REGION_CAP 32u

typedef struct {
    u32 faces[6];
    u64 serials[6];
    u32 w, h;
    u32 handle;
} eng_snap_cube;

typedef struct {
    u32 src_handle;
    u64 serial;
    u32 levels;
    u32 rects[RSX_MAX_TEXTURE_LEVELS][4];
    u32 handle;
} eng_snap_mips;

typedef struct {
    u32 src_handle;
    u64 serial;
    u32 w, h;
    u32 handle;
} eng_snap_rect;

typedef struct {
    u32 src_handle;
    u64 serial;
    u32 x, y, w, h;
    u32 handle;
} eng_snap_region;

static eng_snap_cube   s_snap_cube[ENG_SNAP_CUBE_CAP];
static u32             s_snap_cube_next;
static eng_snap_mips   s_snap_mips[ENG_SNAP_MIPS_CAP];
static u32             s_snap_mips_next;
static eng_snap_rect   s_snap_rect[ENG_SNAP_RECT_CAP];
static u32             s_snap_rect_next;
static eng_snap_region s_snap_region[ENG_SNAP_REGION_CAP];
static u32             s_snap_region_next;

static void eng_snap_invalidate_handle(u32 surf_h)
{
    if (!surf_h || !g.be || !g.be->texture_release) return;
    for (u32 i = 0; i < ENG_SNAP_CUBE_CAP; i++) {
        if (!s_snap_cube[i].handle) continue;
        for (u32 f = 0; f < 6; f++) {
            if (s_snap_cube[i].faces[f] == surf_h) {
                g.be->texture_release(g.be->user, s_snap_cube[i].handle);
                memset(&s_snap_cube[i], 0, sizeof s_snap_cube[i]);
                break;
            }
        }
    }
    for (u32 i = 0; i < ENG_SNAP_MIPS_CAP; i++) {
        if (s_snap_mips[i].handle && s_snap_mips[i].src_handle == surf_h) {
            g.be->texture_release(g.be->user, s_snap_mips[i].handle);
            memset(&s_snap_mips[i], 0, sizeof s_snap_mips[i]);
        }
    }
    for (u32 i = 0; i < ENG_SNAP_RECT_CAP; i++) {
        if (s_snap_rect[i].handle && s_snap_rect[i].src_handle == surf_h) {
            g.be->texture_release(g.be->user, s_snap_rect[i].handle);
            memset(&s_snap_rect[i], 0, sizeof s_snap_rect[i]);
        }
    }
    for (u32 i = 0; i < ENG_SNAP_REGION_CAP; i++) {
        if (s_snap_region[i].handle && s_snap_region[i].src_handle == surf_h) {
            g.be->texture_release(g.be->user, s_snap_region[i].handle);
            memset(&s_snap_region[i], 0, sizeof s_snap_region[i]);
        }
    }
}

static void eng_snap_clear_all(void)
{
    if (g.be && g.be->texture_release) {
        for (u32 i = 0; i < ENG_SNAP_CUBE_CAP; i++)
            if (s_snap_cube[i].handle) g.be->texture_release(g.be->user, s_snap_cube[i].handle);
        for (u32 i = 0; i < ENG_SNAP_MIPS_CAP; i++)
            if (s_snap_mips[i].handle) g.be->texture_release(g.be->user, s_snap_mips[i].handle);
        for (u32 i = 0; i < ENG_SNAP_RECT_CAP; i++)
            if (s_snap_rect[i].handle) g.be->texture_release(g.be->user, s_snap_rect[i].handle);
        for (u32 i = 0; i < ENG_SNAP_REGION_CAP; i++)
            if (s_snap_region[i].handle) g.be->texture_release(g.be->user, s_snap_region[i].handle);
    }
    memset(s_snap_cube, 0, sizeof s_snap_cube);     s_snap_cube_next = 0;
    memset(s_snap_mips, 0, sizeof s_snap_mips);     s_snap_mips_next = 0;
    memset(s_snap_rect, 0, sizeof s_snap_rect);     s_snap_rect_next = 0;
    memset(s_snap_region, 0, sizeof s_snap_region); s_snap_region_next = 0;
}

static u32 eng_snap_cube_get(const u32 handles[6], const u64 serials[6],
                             u32 w, u32 h, u32 full_w, u32 full_h)
{
    for (u32 i = 0; i < ENG_SNAP_CUBE_CAP; i++) {
        eng_snap_cube* e = &s_snap_cube[i];
        if (!e->handle || e->w != w || e->h != h) continue;
        if (memcmp(e->faces, handles, sizeof e->faces) == 0 &&
            memcmp(e->serials, serials, sizeof e->serials) == 0)
            return e->handle;
    }
    const u32 copy = g.be->color_snapshot_cube(g.be->user, handles, w, h, full_w, full_h);
    if (!copy) return 0;
    u32 idx = ENG_SNAP_CUBE_CAP;
    for (u32 i = 0; i < ENG_SNAP_CUBE_CAP; i++)
        if (!s_snap_cube[i].handle ||
            (memcmp(s_snap_cube[i].faces, handles, sizeof s_snap_cube[i].faces) == 0 &&
             s_snap_cube[i].w == w && s_snap_cube[i].h == h)) { idx = i; break; }
    if (idx == ENG_SNAP_CUBE_CAP) idx = s_snap_cube_next++ % ENG_SNAP_CUBE_CAP;
    if (s_snap_cube[idx].handle) g.be->texture_release(g.be->user, s_snap_cube[idx].handle);
    memcpy(s_snap_cube[idx].faces, handles, sizeof s_snap_cube[idx].faces);
    memcpy(s_snap_cube[idx].serials, serials, sizeof s_snap_cube[idx].serials);
    s_snap_cube[idx].w = w; s_snap_cube[idx].h = h;
    s_snap_cube[idx].handle = copy;
    return copy;
}

static u32 eng_snap_mips_get(const eng_surface* ss, u32 levels,
                             const u32 (*rects)[4])
{
    const size_t rbytes = (size_t)levels * 4u * sizeof(u32);
    for (u32 i = 0; i < ENG_SNAP_MIPS_CAP; i++) {
        eng_snap_mips* e = &s_snap_mips[i];
        if (e->handle && e->src_handle == ss->handle && e->serial == ss->color_serial &&
            e->levels == levels && memcmp(e->rects, rects, rbytes) == 0)
            return e->handle;
    }
    const u32 copy = g.be->color_snapshot_mips(g.be->user, ss->handle, levels, rects, ss->w, ss->h);
    if (!copy) return 0;
    u32 idx = ENG_SNAP_MIPS_CAP;
    for (u32 i = 0; i < ENG_SNAP_MIPS_CAP; i++)
        if (!s_snap_mips[i].handle ||
            (s_snap_mips[i].src_handle == ss->handle && s_snap_mips[i].levels == levels &&
             memcmp(s_snap_mips[i].rects, rects, rbytes) == 0)) { idx = i; break; }
    if (idx == ENG_SNAP_MIPS_CAP) idx = s_snap_mips_next++ % ENG_SNAP_MIPS_CAP;
    if (s_snap_mips[idx].handle) g.be->texture_release(g.be->user, s_snap_mips[idx].handle);
    s_snap_mips[idx].src_handle = ss->handle;
    s_snap_mips[idx].serial = ss->color_serial;
    s_snap_mips[idx].levels = levels;
    memcpy(s_snap_mips[idx].rects, rects, rbytes);
    s_snap_mips[idx].handle = copy;
    return copy;
}

static u32 eng_snap_rect_get(const eng_surface* ss, u32 w, u32 h)
{
    for (u32 i = 0; i < ENG_SNAP_RECT_CAP; i++) {
        eng_snap_rect* e = &s_snap_rect[i];
        if (e->handle && e->src_handle == ss->handle && e->serial == ss->color_serial &&
            e->w == w && e->h == h)
            return e->handle;
    }
    const u32 copy = g.be->color_snapshot_rect(g.be->user, ss->handle, w, h, ss->w, ss->h);
    if (!copy) return 0;
    u32 idx = ENG_SNAP_RECT_CAP;
    for (u32 i = 0; i < ENG_SNAP_RECT_CAP; i++)
        if (!s_snap_rect[i].handle ||
            (s_snap_rect[i].src_handle == ss->handle && s_snap_rect[i].w == w && s_snap_rect[i].h == h))
            { idx = i; break; }
    if (idx == ENG_SNAP_RECT_CAP) idx = s_snap_rect_next++ % ENG_SNAP_RECT_CAP;
    if (s_snap_rect[idx].handle) g.be->texture_release(g.be->user, s_snap_rect[idx].handle);
    s_snap_rect[idx].src_handle = ss->handle;
    s_snap_rect[idx].serial = ss->color_serial;
    s_snap_rect[idx].w = w; s_snap_rect[idx].h = h;
    s_snap_rect[idx].handle = copy;
    return copy;
}

static u32 eng_snap_region_get(const eng_surface* cs, u32 rx, u32 ry, u32 w, u32 h)
{
    for (u32 i = 0; i < ENG_SNAP_REGION_CAP; i++) {
        eng_snap_region* e = &s_snap_region[i];
        if (e->handle && e->src_handle == cs->handle && e->serial == cs->color_serial &&
            e->x == rx && e->y == ry && e->w == w && e->h == h)
            return e->handle;
    }
    const u32 copy = g.be->color_snapshot_region(g.be->user, cs->handle, rx, ry, w, h, cs->w, cs->h);
    if (!copy) return 0;
    u32 idx = ENG_SNAP_REGION_CAP;
    for (u32 i = 0; i < ENG_SNAP_REGION_CAP; i++)
        if (!s_snap_region[i].handle ||
            (s_snap_region[i].src_handle == cs->handle &&
             s_snap_region[i].x == rx && s_snap_region[i].y == ry &&
             s_snap_region[i].w == w && s_snap_region[i].h == h)) { idx = i; break; }
    if (idx == ENG_SNAP_REGION_CAP) idx = s_snap_region_next++ % ENG_SNAP_REGION_CAP;
    if (s_snap_region[idx].handle) g.be->texture_release(g.be->user, s_snap_region[idx].handle);
    s_snap_region[idx].src_handle = cs->handle;
    s_snap_region[idx].serial = cs->color_serial;
    s_snap_region[idx].x = rx; s_snap_region[idx].y = ry;
    s_snap_region[idx].w = w; s_snap_region[idx].h = h;
    s_snap_region[idx].handle = copy;
    return copy;
}

static u32 eng_surface_get(u32 location, u32 offset, u32 want_w, u32 want_h,
                          rsx_be_format want_fmt, u32 pitch, u32 aa_grid)
{
    if (!want_w) want_w = g.width;
    if (!want_h) want_h = g.height;
    if (eng_watch_hit(offset, (u64)(pitch ? pitch : want_w * 4u) * want_h) &&
        eng_watch_new(1u, offset, (u32)want_fmt, (want_w << 16) | want_h))
        fprintf(stderr, "[rsx engine] watch: colour target %u:0x%08X %ux%u fmt %d pitch %u aa 0x%X at frame %u\n",
                location, offset, want_w, want_h, (int)want_fmt, pitch, aa_grid, g.frames);

    u32 slot = ENG_MAX_SURFACES;
    int other_format = 0;
    for (u32 i = 0; i < g.n_surfaces; i++)
        if (g.surfaces[i].location == location && g.surfaces[i].offset == offset) {
            const eng_surface* s = &g.surfaces[i];
            /* Another format's surface at this address stays as it is (D94). */
            if (s->fmt != want_fmt) { if (s->handle) other_format = 1; continue; }
            if (((s->w == want_w && s->h == want_h) ||
                 (pitch && s->pitch == pitch && s->aa_grid == aa_grid &&
                  s->w >= want_w && s->h >= want_h))) {
                g.surfaces[i].last_use = g.frames;
                return i;
            }
            slot = i;
            break;
        }

    /* Never destroy a usable render target because one malformed command
     * decoded a guest pointer as clip dimensions. */
    if (want_w > ENG_MAX_SURFACE_DIM || want_h > ENG_MAX_SURFACE_DIM) {
        static u32 logs = 0;
        if (PS3_LOG_FIRST(logs, 8))
            fprintf(stderr, "[rsx engine] rejected implausible surface 0x%X %ux%u;"
                            " keeping the %s target\n", offset, want_w, want_h,
                    slot < ENG_MAX_SURFACES ? "existing" : "absent");
        return slot < ENG_MAX_SURFACES ? slot : ENG_INVALID;
    }
    int evicted = 0;
    const int beside = other_format && slot == ENG_MAX_SURFACES;
    if (slot == ENG_MAX_SURFACES) {
        if (g.n_surfaces < ENG_MAX_SURFACES) {
            slot = g.n_surfaces;
        } else {
            slot = eng_oldest_slot("surface", &g.surfaces[0].last_use, sizeof(eng_surface),
                                   g.n_surfaces, g.last_present_surface);
            if (slot == ENG_INVALID) return ENG_INVALID;
            evicted = 1;
        }
    }

    u32 seed_row = 0;
    const void* seed = eng_surface_seed(location, offset, want_w, want_h,
                                        want_fmt, &seed_row);
    const u32 handle = g.be->color_target_create(g.be->user, want_fmt,
                                                 want_w, want_h, seed, seed_row);
    if (!handle)
        return (!evicted && slot < g.n_surfaces && g.surfaces[slot].handle) ? slot : ENG_INVALID;

    eng_surface* s = &g.surfaces[slot];
    if (s->feedback) { g.be->texture_release(g.be->user, s->feedback); s->feedback = 0; }
    if (s->feedback_rect) { g.be->texture_release(g.be->user, s->feedback_rect); s->feedback_rect = 0; }
    if (s->border_cube) { g.be->texture_release(g.be->user, s->border_cube); s->border_cube = 0; s->border_cube_serial = 0; }
    if (s->handle) { eng_snap_invalidate_handle(s->handle); g.be->color_target_release(g.be->user, s->handle); }
    s->location = location; s->offset = offset;
    s->w = want_w; s->h = want_h; s->fmt = want_fmt; s->aa_grid = aa_grid;
    s->handle = handle;
    s->color_serial = 0;
    s->flushed_serial = 0;
    s->guest_dirty = 0;
    s->guest_tagged = 0;
    s->last_use = g.frames;
    if (slot == g.n_surfaces) g.n_surfaces++;
    if (beside) {
        g.surfaces_shared++;
        static u32 logs = 0;
        if (PS3_LOG_FIRST(logs, 8))
            fprintf(stderr, "[rsx engine] surface %u:0x%08X %ux%u fmt %d made beside another"
                            " format's surface at that address (D94)\n",
                    location, offset, want_w, want_h, (int)want_fmt);
    }
    { static u32 logs = 0; if (PS3_LOG_FIRST(logs, 16))
        fprintf(stderr, "[rsx engine] surface %u:0x%08X %ux%u fmt %d%s\n",
                location, offset, want_w, want_h, (int)want_fmt,
                seed ? " (seeded from guest memory)" : ""); }
    return slot;
}

/* The colour targets SET_SURFACE_COLOR_TARGET names, as slots into
 * g.surfaces, with A first. One for an ordinary draw; an MRT set adds B, C
 * and D, each created at target A's size and format, which is the rule the
 * vtable path's target_for binds by. Resolution stops at the first member
 * that cannot be created, as that path stops at the first gap. Returns how
 * many were resolved, or 0. */
static void eng_scissor_rect(const rsx_dsp_surface* sf, u32 w, u32 h, u32 out[4]);

/* Guest bytes per pixel of a SET_SURFACE_FORMAT colour format (0 for none). */
static u32 eng_color_format_bpp(u32 color_format)
{
    static const u8 bpp[32] = { 0, 2, 2, 2, 4, 4, 0, 0, 4, 1, 2, 8, 16, 4, 4, 4, 4 };
    return bpp[color_format & 0x1Fu];
}

/* Overlapping colour surfaces are one memory on the RSX. The engine keeps a
 * host target per (location, offset, format), so a target whose rows lie
 * inside another's (or cross them) never saw the other's draws. Before a
 * surface is bound as a target or sampled, it takes, by an ordered GPU copy,
 * what each newer surface of the same location, format, pitch and sample
 * grid drew this frame where the two overlap (behaviour follows RPCS3's
 * surface store, which inherits overlapping newer surfaces' contents).
 * Gran Turismo 6 draws faces 1-5 of a 258-wide cube into targets inside a
 * 258x3174 target, then draws that target's mip chain and samples it as the
 * cube; without this, faces 1-5 were black, and the car paint, which divides
 * the reflection by its alpha, went black wherever it reflected them.
 *
 * Limits (BACKLOG): only the rectangle a surface drew since its first write
 * this frame, and only until another surface has taken it; a surface that
 * drew there earlier than the taker's own later draws would be copied over
 * them (the serials are per surface, not per pixel). */
static void eng_take_overlaps(u32 slot)
{
    if (!g.be || !g.be->color_target_copy || slot >= g.n_surfaces) return;
    u64 mask = g.own_dirty_mask & ~(1ull << slot);
    if (!mask) return;
    eng_surface* d = &g.surfaces[slot];
    const u32 bpp = d->gbpp;
    if (!d->handle || !d->pitch || !bpp || d->location == ENG_LOCATION_NO_COLOUR) return;
    const u32 p = d->pitch, row_px = p / bpp;
    if (d->w > row_px) return;
    u32 src[ENG_MAX_SURFACES], n = 0;
    while (mask) {
        const u32 i = (u32)__builtin_ctzll(mask);
        mask &= mask - 1;
        if (i >= g.n_surfaces) { g.own_dirty_mask &= ~(1ull << i); continue; }
        const eng_surface* s = &g.surfaces[i];
        if (g.frames - s->own_frame > 120u || s->own_x1 <= s->own_x0 || s->own_y1 <= s->own_y0) {
            g.own_dirty_mask &= ~(1ull << i);
            continue;
        }
        if (!s->handle || s->location != d->location || s->fmt != d->fmt ||
            s->pitch != p || s->gbpp != bpp || s->aa_grid != d->aa_grid ||
            s->color_serial <= d->color_serial || s->w > row_px)
            continue;
        u32 k = n++;                              /* oldest first */
        while (k && g.surfaces[src[k - 1]].color_serial > s->color_serial) { src[k] = src[k - 1]; k--; }
        src[k] = i;
    }
    int took = 0;
    for (u32 j = 0; j < n; j++) {
        eng_surface* s = &g.surfaces[src[j]];
        /* Both in pixels from the lower of the two bases, rows `p` bytes apart; the
         * bases need not be row-aligned to each other's first column. */
        const u32 base = s->offset < d->offset ? s->offset : d->offset;
        const u32 so = s->offset - base, dof = d->offset - base;
        if ((so % p) % bpp || (dof % p) % bpp) continue;
        const u64 sx0 = (so % p) / bpp, sy0 = so / p, dx0 = (dof % p) / bpp, dy0 = dof / p;
        if (sx0 + s->w > row_px || dx0 + d->w > row_px) continue;   /* rows that wrap */
        const u64 ax0 = sx0 + s->own_x0, ax1 = sx0 + s->own_x1;
        const u64 ay0 = sy0 + s->own_y0, ay1 = sy0 + s->own_y1;
        const u64 ix0 = ax0 > dx0 ? ax0 : dx0, ix1 = ax1 < dx0 + d->w ? ax1 : dx0 + d->w;
        const u64 iy0 = ay0 > dy0 ? ay0 : dy0, iy1 = ay1 < dy0 + d->h ? ay1 : dy0 + d->h;
        if (ix1 <= ix0 || iy1 <= iy0) continue;
        if (g.be->color_target_copy(g.be->user, d->handle, (u32)(ix0 - dx0), (u32)(iy0 - dy0),
                                    s->handle, (u32)(ix0 - sx0), (u32)(iy0 - sy0),
                                    (u32)(ix1 - ix0), (u32)(iy1 - iy0), d->w, d->h, s->w, s->h)) {
            took = 1;
            g.overlap_copies++;
            s->own_x1 = s->own_x0;                /* taken: not again */
            g.own_dirty_mask &= ~(1ull << src[j]);
        }
    }
    if (took) {
        d->color_serial = ++g.write_serial;
        d->write_frame = g.frames;
        d->guest_dirty = 1;
    }
}

/* Record that a draw, clear or blit wrote rectangle (x, y, w, h) into `slot`
 * (consumed by eng_take_overlaps). */
static void eng_surface_own_rect(u32 slot, u32 x, u32 y, u32 w, u32 h)
{
    if (!w || !h || slot >= g.n_surfaces) return;
    eng_surface* s = &g.surfaces[slot];
    g.own_dirty_frame = g.frames;
    g.own_dirty_mask |= (1ull << slot);
    if (s->own_frame != g.frames || s->own_x1 <= s->own_x0 || s->own_y1 <= s->own_y0) {
        s->own_frame = g.frames;
        s->own_x0 = x; s->own_y0 = y; s->own_x1 = x + w; s->own_y1 = y + h;
        return;
    }
    if (x < s->own_x0) s->own_x0 = x;
    if (y < s->own_y0) s->own_y0 = y;
    if (x + w > s->own_x1) s->own_x1 = x + w;
    if (y + h > s->own_y1) s->own_y1 = y + h;
}

/* Record that a draw or clear of this surface covered the guest scissor
 * inside its clip (eng_take_overlaps). */
static void eng_surface_own(u32 slot, const rsx_dsp_surface* sf)
{
    eng_surface* s = &g.surfaces[slot];
    const u32 cw = sf->clip_w && sf->clip_w < s->w ? sf->clip_w : s->w;
    const u32 ch = sf->clip_h && sf->clip_h < s->h ? sf->clip_h : s->h;
    u32 r[4];
    eng_scissor_rect(sf, cw, ch, r);
    eng_surface_own_rect(slot, r[0], r[1], r[2], r[3]);
}

static int eng_take_guest_writes(u32 slot);
static void eng_take_guest_writes_for_store(u32 slot);
static void eng_retag(u32 slot);

static u32 eng_current_target_set(u32 slots[RSX_BE_MAX_COLOR_TARGETS])
{
    rsx_dsp_surface sf;
    rsx_dsp_get_surface(&g.rsx, &sf);
    /* SET_SURFACE_COLOR_TARGET 2 selects B alone; every other value starts at
     * A, and the MRT selectors add B, C and D on top of it. */
    const u32 sel = (sf.color_target == CELL_GCM_SURFACE_TARGET_1) ? 1u : 0u;
    const rsx_be_format fmt = eng_surface_format(sf.color_format);
    const u32 aa_grid = sf.aa_sx | (sf.aa_sy << 8);
    /* SET_SURFACE_COLOR_TARGET NONE: a depth-only pass writes no colour, and
     * whatever its colour registers still hold names no target. The host
     * pass still needs a colour attachment, so it gets a private one, keyed
     * by the zeta in a location no guest address uses: binding the stale
     * registers instead replaced the real target at that address. Gran
     * Turismo 6's shadow pass leaves colour offset 0, pitch 64, at 1024x1024
     * while display buffer 0 is at offset 0, so every frame the display
     * buffer was released and remade, and its flip was refused.
     * NONE is also the register's reset value, which a harness or a title
     * that never sets the selector leaves in place and draws through as A;
     * so it means "no colour" only once the title has selected a target
     * itself (g.color_target_set). */
    if (sf.color_target != CELL_GCM_SURFACE_TARGET_NONE) g.color_target_set = 1;
    if (sf.color_target == CELL_GCM_SURFACE_TARGET_NONE && g.color_target_set) {
        const u32 none = eng_surface_get(ENG_LOCATION_NO_COLOUR, sf.zeta_offset, sf.clip_w,
                                         sf.clip_h, fmt, 0u, aa_grid);
        if (none == ENG_INVALID) return 0;
        /* No guest rows: a reused slot must not keep an evicted surface's pitch. */
        g.surfaces[none].pitch = 0;
        slots[0] = none;
        return 1;
    }
    const u32 first = eng_surface_get(sf.color_location[sel], sf.color_offset[sel],
                                      sf.clip_w, sf.clip_h, fmt, sf.color_pitch[sel], aa_grid);
    if (first == ENG_INVALID) return 0;
    g.surfaces[first].pitch = sf.color_pitch[sel];
    g.surfaces[first].gbpp = eng_color_format_bpp(sf.color_format);
    eng_take_guest_writes(first);
    eng_take_overlaps(first);
    /* A target bound with pitch 0 (the register's reset value: nothing has
     * set it yet) cannot be told apart from another layout at the same
     * address; say when, so it can be traced (batch 13 review M-3). */
    if (!sf.color_pitch[sel]) { static u32 logs = 0; if (PS3_LOG_FIRST(logs, 4))
        fprintf(stderr, "[rsx engine] target %u:0x%08X %ux%u bound with pitch 0"
                        " (format 0x%X, target %u, draw %u)\n",
                sf.color_location[sel], sf.color_offset[sel], sf.clip_w, sf.clip_h,
                sf.color_format, sf.color_target, g.guest_draws); }
    slots[0] = first;
    u32 n = 1;

    static const u32 mrt_from[3] = {
        CELL_GCM_SURFACE_TARGET_MRT1, CELL_GCM_SURFACE_TARGET_MRT2,
        CELL_GCM_SURFACE_TARGET_MRT3
    };
    for (u32 i = 0; i < 3; i++) {
        if (sf.color_target < mrt_from[i]) break;
        /* At A's size, which may be larger than the clip (see above): the
         * framebuffer takes A's extent, and every attachment must cover it. */
        const u32 slot = eng_surface_get(sf.color_location[i + 1],
                                         sf.color_offset[i + 1],
                                         g.surfaces[first].w, g.surfaces[first].h, fmt,
                                         sf.color_pitch[i + 1], aa_grid);
        if (slot == ENG_INVALID) break;
        g.surfaces[slot].pitch = sf.color_pitch[i + 1];
        g.surfaces[slot].gbpp = eng_color_format_bpp(sf.color_format);
        eng_take_guest_writes(slot);
        eng_take_overlaps(slot);
        /* A set naming one buffer twice would attach the same target twice,
         * which no host API allows. */
        int seen = 0;
        for (u32 k = 0; k < n; k++) if (slots[k] == slot) seen = 1;
        if (seen) break;
        slots[n++] = slot;
    }
    return n;
}

/* ---- coherence with guest memory around 2D transfers ------------------- */

/* Bytes per pixel of a surface a 2D transfer can touch: A8R8G8B8, and the
 * FP16 RGBA target an HDR pass renders into (Twisted Metal copies its bloom
 * out of one for the SPU post-FX). 0 for any other format. */
static u32 eng_transfer_bpp(rsx_be_format fmt)
{
    switch (fmt) {
    case RSX_BE_FMT_R8G8B8A8:      return 4u;
    case RSX_BE_FMT_R16G16B16A16F: return 8u;
    default:                       return 0u;
    }
}

/* The colour surface at exactly (location, offset) that a texture of format
 * `tex_format` reads (D94): of several there (one per format), the one whose
 * format the texture reads as is (A8R8G8B8 an RGBA8 surface, W16Z16Y16X16
 * FP16 an FP16 one, and so on), written last; with none of those, the one
 * written last. *newest gets the latest colour write at the address over all
 * of them, which a depth target there must be newer than to be read instead.
 * ENG_INVALID when no colour surface is there. */
#define ENG_SIBLING_RECENT_FRAMES 1u
static u32 eng_surface_for_texture(u32 location, u32 offset, u32 tex_format, u64* newest)
{
    rsx_be_format want = RSX_BE_FMT_NONE;
    switch (tex_format & 0x9fu) {
    case 0x85u: want = RSX_BE_FMT_R8G8B8A8; break;
    case 0x9au: want = RSX_BE_FMT_R16G16B16A16F; break;
    case 0x9bu: want = RSX_BE_FMT_R32G32B32A32F; break;
    case 0x9cu: want = RSX_BE_FMT_R32F; break;
    default: break;
    }
    u32 same = ENG_INVALID, any = ENG_INVALID;
    *newest = 0;
    for (u32 i = 0; i < g.n_surfaces; i++) {
        const eng_surface* s = &g.surfaces[i];
        if (!s->handle || s->location != location || s->offset != offset) continue;
        if (s->color_serial > *newest) *newest = s->color_serial;
        if (any == ENG_INVALID || s->color_serial > g.surfaces[any].color_serial) any = i;
        if (s->fmt == want &&
            (same == ENG_INVALID || s->color_serial > g.surfaces[same].color_serial)) same = i;
    }
    /* A sibling of the texture's own format wins only while it is about as
     * recent as the newest write at the address: written in the same frame
     * as it or the one before (ENG_SIBLING_RECENT_FRAMES). An older one holds
     * a picture the address has since been drawn over in the other format,
     * and the RSX would read those newer bytes; the newest surface is the
     * nearer reading of them (the exact one, a typeless copy, is BACKLOG). */
    if (same != ENG_INVALID && any != same &&
        g.surfaces[any].write_frame - g.surfaces[same].write_frame > ENG_SIBLING_RECENT_FRAMES) {
        g.siblings_stale++;
        static int n = 0;
        if (n < 8) { n++;
            fprintf(stderr, "[rsx engine] texture %u:0x%08X fmt 0x%02X: same-format surface last written"
                            " at frame %u, newer one at %u; taking the newer\n", location, offset,
                    tex_format, g.surfaces[same].write_frame, g.surfaces[any].write_frame); }
        return any;
    }
    return same != ENG_INVALID ? same : any;
}

/* The surface holding guest bytes [offset, offset + pitch * h), with the byte
 * position of `offset` inside its row (*xb) and its row (*y). Only a surface
 * laid out with the transfer's own pitch qualifies: another pitch puts the
 * rows elsewhere. The CLOSEST base at or below the address wins: surfaces'
 * guest ranges overlap, and an FP16 target right after an RGBA8 one must not
 * resolve into the RGBA8 one's rows (rsx_live_draw.c's resolve takes the same
 * rule, and its comment records copying out of a stale surface at 0x0 before
 * it did). */
static u32 eng_surface_at(u32 location, u32 offset, u32 pitch, u32* xb, u32* y,
                          rsx_be_format prefer)
{
    u32 best = ENG_INVALID;
    for (u32 i = 0; i < g.n_surfaces; i++) {
        const eng_surface* s = &g.surfaces[i];
        if (!s->handle || s->location != location || offset < s->offset) continue;
        const u32 bpp = eng_transfer_bpp(s->fmt);
        if (!bpp || s->pitch != pitch) continue;
        const u32 d = offset - s->offset;
        if (d / pitch >= s->h || d % pitch >= s->w * bpp) continue;
        /* Of two at one base (one per format, D94), the one of the format
         * the caller can use (`prefer`: a guest write is pushed into an RGBA8
         * surface only, D95), else the one written last. */
        if (best != ENG_INVALID) {
            const eng_surface* b = &g.surfaces[best];
            if (b->offset > s->offset) continue;
            if (b->offset == s->offset) {
                const int bp = prefer != RSX_BE_FMT_NONE && b->fmt == prefer;
                const int sp = prefer != RSX_BE_FMT_NONE && s->fmt == prefer;
                if (bp && !sp) continue;
                if (bp == sp && b->color_serial > s->color_serial) continue;
            }
        }
        best = i;
        *xb = d % pitch;
        *y = d / pitch;
    }
    return best;
}

static u8* s_coherence_rows;
static u32 s_coherence_cap;

/* RSX_ENGINE_COHERENCE_LOG=<n>: log the first n transfers the engine syncs,
 * with how many non-zero pixels moved -- the question when a composite comes
 * out black is whether the GPU surface had anything in it. */
static int eng_coherence_log(void)
{
    static int left = -1;
    if (left < 0) { const char* e = getenv("RSX_ENGINE_COHERENCE_LOG"); left = e ? atoi(e) : 0; }
    return left > 0 ? left-- : 0;
}

/* Pixels of `bpp` bytes whose colour (the first three quarters: R,G,B) is
 * not all zero. */
static u32 eng_nonzero_pixels(const u8* rows, u32 n, u32 bpp)
{
    u32 k = 0;
    for (u32 i = 0; i < n; i++, rows += bpp) {
        u8 any = 0;
        for (u32 b = 0; b < bpp * 3u / 4u; b++) any |= rows[b];
        k += any != 0;
    }
    return k;
}

static u8* eng_coherence_buffer(u32 bytes)
{
    if (s_coherence_cap < bytes) {
        u8* n = (u8*)realloc(s_coherence_rows, bytes);
        if (!n) return NULL;
        s_coherence_rows = n;
        s_coherence_cap = bytes;
    }
    return s_coherence_rows;
}

/* One row of 32-bit pixels between the backend's R,G,B,A and the guest's
 * A8R8G8B8 bytes (or straight through with TEX_RGBA). Copied a byte at a
 * time, with the TEX_RGBA test inside the loop, these two conversions were
 * about a quarter of the FIFO thread's time while Twisted Metal booted; at
 * the -O2 the runtime builds with, GCC vectorises neither form. Each pixel is
 * one 32-bit rotate instead: bytes s0..s3 load as s0 | s1<<8 | s2<<16 | s3<<24
 * on a little-endian host (ps3emu/endian.h), so rotating left by 8 gives
 * s3,s0,s1,s2 (to the guest) and right by 8 gives s1,s2,s3,s0 (from it). */
static void eng_row_convert(u8* dst, const u8* src, u32 w, int rgba, int to_guest)
{
    if (rgba) { memcpy(dst, src, (size_t)w * 4u); return; }
    u32 c = 0;
#if defined(__ARM_NEON) || defined(__aarch64__)
    static const uint8_t k_to_guest[16]   = { 3, 0, 1, 2,  7, 4, 5, 6,  11, 8, 9, 10,  15, 12, 13, 14 };
    static const uint8_t k_from_guest[16] = { 1, 2, 3, 0,  5, 6, 7, 4,  9, 10, 11, 8,  13, 14, 15, 12 };
    const uint8x16_t tbl = vld1q_u8(to_guest ? k_to_guest : k_from_guest);
    for (; c + 16u <= w; c += 16u) {
        const u8* s = src + (size_t)c * 4u;
        u8* d = dst + (size_t)c * 4u;
        const uint8x16_t p0 = vld1q_u8(s + 0);
        const uint8x16_t p1 = vld1q_u8(s + 16);
        const uint8x16_t p2 = vld1q_u8(s + 32);
        const uint8x16_t p3 = vld1q_u8(s + 48);
        vst1q_u8(d + 0,  vqtbl1q_u8(p0, tbl));
        vst1q_u8(d + 16, vqtbl1q_u8(p1, tbl));
        vst1q_u8(d + 32, vqtbl1q_u8(p2, tbl));
        vst1q_u8(d + 48, vqtbl1q_u8(p3, tbl));
    }
    for (; c + 4u <= w; c += 4u) {
        const uint8x16_t px = vld1q_u8(src + (size_t)c * 4u);
        vst1q_u8(dst + (size_t)c * 4u, vqtbl1q_u8(px, tbl));
    }
#endif
    for (; c < w; c++) {
        u32 v;
        memcpy(&v, src + (size_t)c * 4u, 4);
        v = to_guest ? (v << 8) | (v >> 24) : (v >> 8) | (v << 24);
        memcpy(dst + (size_t)c * 4u, &v, 4);
    }
}

static u32 eng_guest_read_slot(u32 slot, u32 location, u32 offset, u32 pitch, u32 w, u32 h);

void rsx_draw_engine_guest_read(u32 location, u32 offset, u32 pitch, u32 w, u32 h)
{
    if (!g.ready || !g.be->readback || !pitch || !w || !h) return;
    u32 xb = 0, y = 0;
    const u32 slot = eng_surface_at(location, offset, pitch, &xb, &y, RSX_BE_FMT_NONE);
    if (slot == ENG_INVALID) {
        if (eng_coherence_log())
            fprintf(stderr, "[rsx engine] guest_read %u:0x%08X %ux%u: no surface\n",
                    location, offset, w, h);
        return;
    }
    eng_guest_read_slot(slot, location, offset, pitch, w, h);
}

/* Zero-double-copy Unified Memory readback: convert a live GPU colour surface
 * directly from Metal's MTLResourceStorageModeShared staging buffer into the
 * final guest destination (e.g. MAIN RAM for SPU post-processing), skipping
 * the intermediate write into guest VRAM + subsequent memmove in nv3089_blit. */
int rsx_draw_engine_guest_read_direct(u32 location, u32 offset, u32 pitch,
                                      u32 w, u32 h, u8* dst_base, u32 dst_pitch)
{
    if (!g.ready || !dst_base || !pitch || !dst_pitch || !w || !h || eng_coherence_log())
        return 0;
    u32 xb = 0, y = 0;
    const u32 slot = eng_surface_at(location, offset, pitch, &xb, &y, RSX_BE_FMT_NONE);
    if (slot == ENG_INVALID) return 0;
    {
        const eng_surface* c = &g.surfaces[slot];
        if (!c->handle || c->location != location || offset < c->offset || c->pitch != pitch)
            return 0;
        const u32 bpp0 = eng_transfer_bpp(c->fmt);
        if (bpp0 != 4u && bpp0 != 8u) return 0;
        const u32 d = offset - c->offset;
        if (d / pitch >= c->h || d % pitch >= c->w * bpp0) return 0;
    }
    eng_take_overlaps(slot);
    eng_take_guest_writes_for_store(slot);
    const eng_surface* s = &g.surfaces[slot];
    const u32 bpp = eng_transfer_bpp(s->fmt);
    if (bpp != 4u && bpp != 8u) return 0;
    const u32 d = offset - s->offset;
    xb = d % pitch;
    y = d / pitch;
    const u32 x = xb / bpp, skip = xb % bpp;
    if (skip != 0u) return 0;
    const u32 bytes = w * 4u;
    if (xb + bytes > s->w * bpp || y + h > s->h) return 0;
    const u32 n = (bytes + bpp - 1u) / bpp;
    u32 mapped_pitch = 0;
    const u8* mapped = NULL;
    if (s->flushed_serial != s->color_serial) {
        if (!g.be->readback_after_flush_map) return 0;
        mapped = g.be->readback_after_flush_map(g.be->user, s->handle, s->color_serial,
                                                x, y, n, h, &mapped_pitch);
        if (mapped) {
            for (u32 i = 0; i < g.n_surfaces; i++)
                g.surfaces[i].flushed_serial = g.surfaces[i].color_serial;
        }
    } else if (g.be->readback_map) {
        mapped = g.be->readback_map(g.be->user, s->handle, s->color_serial,
                                    x, y, n, h, &mapped_pitch);
    }
    if (!mapped) return 0;
    const int rgba = rsx_texture_argb_is_rgba();
    for (u32 r = 0; r < h; r++) {
        u8* dst = dst_base + (size_t)r * dst_pitch;
        const u8* src = mapped + (size_t)r * mapped_pitch;
        if (bpp == 8u) {
            u32 b = 0;
#if defined(__ARM_NEON) || defined(__aarch64__)
            for (; b + 16u <= bytes; b += 16u)
                vst1q_u8(dst + b, vrev16q_u8(vld1q_u8(src + b)));
#endif
            for (; b + 2u <= bytes; b += 2u) {
                dst[b]     = src[b + 1];
                dst[b + 1] = src[b];
            }
        } else {
            eng_row_convert(dst, src, w, rgba, 1);
        }
    }
    return 1;
}

/* Store w 32-bit pixels a row, h rows of guest memory at `offset` (pitch
 * `pitch`) from surface `slot`, which must hold that address at that pitch.
 * Returns the bytes stored: 0 when the surface's format has no transfer layout
 * (only RGBA8 and FP16 have one), the address is outside it or the readback
 * cannot run. */
static u32 eng_guest_read_slot(u32 slot, u32 location, u32 offset, u32 pitch, u32 w, u32 h)
{
    if (!g.ready || !g.be->readback || !pitch || !w || !h || slot == ENG_INVALID) return 0;
    {
        const eng_surface* c = &g.surfaces[slot];
        if (!c->handle || c->location != location || offset < c->offset || c->pitch != pitch ||
            !eng_transfer_bpp(c->fmt)) return 0;
        const u32 d = offset - c->offset;
        if (d / pitch >= c->h || d % pitch >= c->w * eng_transfer_bpp(c->fmt)) return 0;
    }
    const u32 xb = (offset - g.surfaces[slot].offset) % pitch;
    const u32 y = (offset - g.surfaces[slot].offset) / pitch;
    /* A display buffer's surface first takes what an SPU wrote into its memory (D98): the
     * store below writes the surface over guest memory, so without the take it would put the
     * surface's older pixels over the SPU's picture. */
    eng_take_overlaps(slot);
    eng_take_guest_writes_for_store(slot);
    const eng_surface* s = &g.surfaces[slot];
    const u32 bpp = eng_transfer_bpp(s->fmt);
    /* The transfer counts 32-bit pixels, so w * 4 bytes per row; an FP16
     * surface pixel is two of them. Read back every surface pixel those bytes
     * touch, then store exactly the bytes. */
    u32 bytes = w * 4u;
    if (xb + bytes > s->w * bpp) bytes = s->w * bpp - xb;
    if (y + h > s->h) h = s->h - y;
    const u32 x = xb / bpp, skip = xb % bpp;
    const u32 n = (skip + bytes + bpp - 1u) / bpp;
    const int rgba = rsx_texture_argb_is_rgba();
    /* Zero-copy cached readback fast path: read directly from the GPU-detiled
     * shared staging buffer and convert straight into guest memory in one pass,
     * and hit the cached (handle, color_serial) surface on repeat strips/tiles. */
    if (!eng_coherence_log() && skip == 0u && (bpp == 4u || bpp == 8u)) {
        u32 mapped_pitch = 0;
        const u8* mapped = NULL;
        if (s->flushed_serial != s->color_serial) {
            if (g.be->readback_after_flush_map) {
                mapped = g.be->readback_after_flush_map(g.be->user, s->handle, s->color_serial,
                                                        x, y, n, h, &mapped_pitch);
                if (mapped) {
                    for (u32 i = 0; i < g.n_surfaces; i++)
                        g.surfaces[i].flushed_serial = g.surfaces[i].color_serial;
                }
            }
        } else if (g.be->readback_map) {
            mapped = g.be->readback_map(g.be->user, s->handle, s->color_serial,
                                        x, y, n, h, &mapped_pitch);
        }
        if (mapped) {
            u32 stored = 0;
            for (u32 r = 0; r < h; r++) {
                u8* dst = (u8*)eng_guest_ptr(NULL, location, offset + r * pitch, bytes);
                if (!dst) break;
                const u8* src = mapped + (size_t)r * mapped_pitch;
                if (bpp == 8u) {
                    u32 b = 0;
#if defined(__ARM_NEON) || defined(__aarch64__)
                    for (; b + 16u <= bytes; b += 16u)
                        vst1q_u8(dst + b, vrev16q_u8(vld1q_u8(src + b)));
#endif
                    for (; b + 2u <= bytes; b += 2u) {
                        dst[b]     = src[b + 1];
                        dst[b + 1] = src[b];
                    }
                } else {
                    eng_row_convert(dst, src, w, rgba, 1);
                }
                stored += bytes;
            }
            eng_retag(slot);
            return stored;
        }
    }
    u8* rows = eng_coherence_buffer(n * bpp * h);
    if (!rows) return 0;
    if (s->flushed_serial != s->color_serial) {
        if (g.be->readback_after_flush) {
            g.be->readback_after_flush(g.be->user, s->handle, x, y, n, h, rows, n * bpp);
            for (u32 i = 0; i < g.n_surfaces; i++)
                g.surfaces[i].flushed_serial = g.surfaces[i].color_serial;
        } else {
            g.be->submit_and_wait(g.be->user, RSX_BE_FLUSH_GUEST_REFERENCE);
            for (u32 i = 0; i < g.n_surfaces; i++)
                g.surfaces[i].flushed_serial = g.surfaces[i].color_serial;
            g.be->readback(g.be->user, s->handle, x, y, n, h, rows, n * bpp);
        }
    } else {
        g.be->readback(g.be->user, s->handle, x, y, n, h, rows, n * bpp);
    }
    if (eng_coherence_log())
        fprintf(stderr, "[rsx engine] guest_read %u:0x%08X %ux%u <- surface 0x%08X (%u bpp) at %u,%u:"
                        " %u non-zero pixels\n", location, offset, w, h, s->offset, bpp, x, y,
                eng_nonzero_pixels(rows, n * h, bpp));
    u32 stored = 0;
    for (u32 r = 0; r < h; r++) {
        u8* dst = (u8*)eng_guest_ptr(NULL, location, offset + r * pitch, bytes);
        if (!dst) break;
        u8* src = rows + (size_t)r * n * bpp;
        if (bpp == 8u) {
            /* R,G,B,A halves, each stored big-endian: the layout
             * rsx_texture_decode reads W16_Z16_Y16_X16_FLOAT from. */
            u32 nb = n * 8u;
            u32 b = 0;
#if defined(__ARM_NEON) || defined(__aarch64__)
            for (; b + 16u <= nb; b += 16u)
                vst1q_u8(src + b, vrev16q_u8(vld1q_u8(src + b)));
#endif
            for (; b + 2u <= nb; b += 2u) {
                const u8 t = src[b]; src[b] = src[b + 1]; src[b + 1] = t;
            }
        } else if (!rgba) {
            eng_row_convert(src, src, n, 0, 1);   /* in place: one pixel per load/store */
        }
        memcpy(dst, src + skip, bytes);
        stored += bytes;
    }
    eng_retag(slot);
    return stored;
}

/* Push guest bytes [offset, +pitch * h), w pixels a row, into surface `slot`
 * at pixel (x, y). */
static void eng_guest_wrote_slot(u32 slot, u32 location, u32 offset, u32 pitch,
                                 u32 x, u32 y, u32 w, u32 h);

void rsx_draw_engine_guest_wrote(u32 location, u32 offset, u32 pitch, u32 w, u32 h)
{
    if (!g.ready || !g.be->color_target_write || !pitch || !w || !h) return;
    u32 x = 0, y = 0;
    const u32 slot = eng_surface_at(location, offset, pitch, &x, &y, RSX_BE_FMT_R8G8B8A8);
    /* color_target_write takes R,G,B,A bytes: an A8R8G8B8 surface only. */
    if (slot == ENG_INVALID || g.surfaces[slot].fmt != RSX_BE_FMT_R8G8B8A8) {
        if (eng_coherence_log())
            fprintf(stderr, "[rsx engine] guest_wrote %u:0x%08X %ux%u: no A8R8G8B8 surface\n",
                    location, offset, w, h);
        return;
    }
    eng_guest_wrote_slot(slot, location, offset, pitch, x / 4u, y, w, h);
    /* The surface now holds what guest memory holds: the next bind must not
     * take the buffer again over the draws made after this push (D85). */
    eng_retag(slot);
}

void rsx_draw_engine_on_unmap_io(u32 io, u32 size)
{
    if (!g.ready || !size) return;
    const u64 lo = (u64)io;
    const u64 hi = lo + (u64)size;
    for (u32 i = 0; i < g.n_surfaces; i++) {
        eng_surface* s = &g.surfaces[i];
        if (!s->handle || s->location != RSX_LOCATION_MAIN) continue;
        const u64 slo = (u64)s->offset;
        const u64 sspan = (s->pitch && s->h) ? (u64)s->pitch * s->h : 4096ull;
        const u64 shi = slo + sspan;
        if (shi <= lo || slo >= hi) continue;
        if (s->guest_dirty && s->color_serial && s->pitch && s->w && s->h) {
            rsx_draw_engine_guest_read(RSX_LOCATION_MAIN, s->offset, s->pitch, s->w, s->h);
        }
        s->color_serial = 0;
        s->flushed_serial = 0;
        s->guest_dirty = 0;
        s->guest_tagged = 0;
        s->own_x1 = s->own_x0;
        g.own_dirty_mask &= ~(1ull << i);
    }
    for (u32 i = 0; i < g.n_textures; i++) {
        eng_texture* tx = &g.textures[i];
        if (!tx->handle || tx->location != RSX_LOCATION_MAIN) continue;
        const u64 tlo = (u64)tx->offset;
        if (tlo >= lo && tlo < hi) {
            tx->last_hash_frame = 0;
            tx->content_hash = 0;
            tx->sparse_hash = 0;
        }
    }
    g.vram_write_gen++;
}

int rsx_draw_engine_blit(u32 src_loc, u32 src_off, u32 src_pitch,
                         u32 u0_12_4, u32 v0_12_4, u32 ds_dx, u32 dt_dy,
                         u32 dst_loc, u32 dst_off, u32 dst_pitch,
                         u32 out_x, u32 out_y, u32 out_w, u32 out_h,
                         u32 cx0, u32 cy0, u32 cx1, u32 cy1, int linear_filter)
{
    if (!g.ready || !src_pitch || !dst_pitch || !out_w || !out_h) return 0;
    /* Blits targeting RSX MAIN RAM (e.g. car thumbnail PNG captures, SPU MLAA)
     * must land in guest RAM so CPU/PPU/SPU readers immediately see them. */
    if (dst_loc == RSX_LOCATION_MAIN) return 0;
    /* Clip destination rectangle to [cx0..cx1) x [cy0..cy1). */
    const u32 dx0 = out_x > cx0 ? out_x : cx0;
    const u32 dy0 = out_y > cy0 ? out_y : cy0;
    const u32 dx1 = ((u64)out_x + out_w < cx1) ? (out_x + out_w) : cx1;
    const u32 dy1 = ((u64)out_y + out_h < cy1) ? (out_y + out_h) : cy1;
    if (dx1 <= dx0 || dy1 <= dy0) return 0;
    const u32 dw = dx1 - dx0, dh = dy1 - dy0;

    /* Find live GPU colour surfaces covering src and dst (R8G8B8A8, same pitch). */
    u32 sxb = 0, sy_off = 0, dxb = 0, dy_off = 0;
    const u32 sslot = eng_surface_at(src_loc, src_off, src_pitch, &sxb, &sy_off, RSX_BE_FMT_R8G8B8A8);
    if (sslot == ENG_INVALID) return 0;
    const u32 dslot = eng_surface_at(dst_loc, dst_off, dst_pitch, &dxb, &dy_off, RSX_BE_FMT_R8G8B8A8);
    if (dslot == ENG_INVALID) return 0;
    eng_surface* s = &g.surfaces[sslot];
    eng_surface* d = &g.surfaces[dslot];
    if (!s->handle || !d->handle || !s->color_serial ||
        s->fmt != RSX_BE_FMT_R8G8B8A8 || d->fmt != RSX_BE_FMT_R8G8B8A8 ||
        (sxb & 3u) || (dxb & 3u) || s->aa_grid > 0x101u || d->aa_grid > 0x101u)
        return 0;

    const u32 dpx = (dxb >> 2) + dx0, dpy = dy_off + dy0;
    if (dpx + dw > d->w || dpy + dh > d->h) return 0;

    /* Source UV box in surface `s` guest pixel coordinates. */
    const double step_x = (double)ds_dx / 1048576.0;
    const double step_y = (double)dt_dy / 1048576.0;
    if (step_x <= 0.0 || step_y <= 0.0) return 0;
    const double sx_origin = (double)(sxb >> 2) + (double)u0_12_4 / 16.0 + (double)(dx0 - out_x) * step_x;
    const double sy_origin = (double)sy_off     + (double)v0_12_4 / 16.0 + (double)(dy0 - out_y) * step_y;
    const double sx_f = sx_origin + 0.5 - 0.5 * step_x;
    const double sy_f = sy_origin + 0.5 - 0.5 * step_y;
    const double sw_f = (double)dw * step_x;
    const double sh_f = (double)dh * step_y;
    if (sx_f < -1.0 || sy_f < -1.0 || sx_f + sw_f > (double)s->w + 1.0 ||
        sy_f + sh_f > (double)s->h + 1.0)
        return 0;

    eng_take_overlaps(sslot);
    eng_take_guest_writes_for_store(sslot);
    int ok = 0;
    /* Unscaled 1:1 cross-surface integer-aligned copy: use fast blit encoder. */
    if (sslot != dslot && ds_dx == 0x100000u && dt_dy == 0x100000u &&
        (u0_12_4 & 15u) == 0 && (v0_12_4 & 15u) == 0 && g.be->color_target_copy) {
        const u32 spx = (sxb >> 2) + (u0_12_4 >> 4) + (dx0 - out_x);
        const u32 spy = sy_off + (v0_12_4 >> 4) + (dy0 - out_y);
        if (spx + dw <= s->w && spy + dh <= s->h) {
            ok = g.be->color_target_copy(g.be->user, d->handle, dpx, dpy,
                                         s->handle, spx, spy, dw, dh,
                                         d->w, d->h, s->w, s->h);
        }
    }
    if (!ok && g.be->color_target_blit) {
        ok = g.be->color_target_blit(g.be->user, d->handle, dpx, dpy, dw, dh,
                                     s->handle, (float)sx_f, (float)sy_f, (float)sw_f, (float)sh_f,
                                     d->w, d->h, s->w, s->h, linear_filter);
    }
    if (!ok) return 0;
    d->color_serial = ++g.write_serial;
    d->write_frame = g.frames;
    d->flushed_serial = ~(u64)0;
    d->guest_dirty = 1;
    eng_surface_own_rect(dslot, dpx, dpy, dw, dh);
    eng_retag(dslot);
    return 1;
}

static void eng_guest_wrote_slot(u32 slot, u32 location, u32 offset, u32 pitch,
                                 u32 x, u32 y, u32 w, u32 h)
{
    const eng_surface* s = &g.surfaces[slot];
    if (x + w > s->w) w = s->w - x;
    if (y + h > s->h) h = s->h - y;
    const int rgba = rsx_texture_argb_is_rgba();
    const u64 span_bytes = h > 0 ? (u64)(h - 1u) * pitch + (u64)w * 4u : 0ull;
    const u8* span_src = (span_bytes > 0 && span_bytes <= 0xFFFFFFFFull)
        ? eng_guest_ptr(NULL, location, offset, (u32)span_bytes) : NULL;
    /* Zero-copy direct-to-staging upload: convert guest ARGB->RGBA directly
     * into the Metal staging buffer instead of staging twice through heap. */
    if (g.be->color_target_write_begin && g.be->color_target_write_commit &&
        !eng_coherence_log()) {
        u32 stride = 0;
        u8* dst = g.be->color_target_write_begin(g.be->user, s->handle, x, y, w, h, &stride);
        if (dst) {
            if (span_src) {
                for (u32 r = 0; r < h; r++)
                    eng_row_convert(dst + (size_t)r * stride, span_src + (size_t)r * pitch, w, rgba, 0);
            } else {
                for (u32 r = 0; r < h; r++) {
                    const u8* src = eng_guest_ptr(NULL, location, offset + r * pitch, w * 4u);
                    if (!src) return;
                    eng_row_convert(dst + (size_t)r * stride, src, w, rgba, 0);
                }
            }
            g.be->color_target_write_commit(g.be->user, s->handle, x, y, w, h, stride);
            g.surfaces[slot].color_serial = ++g.write_serial;
            g.surfaces[slot].flushed_serial = ~(u64)0;
            return;
        }
    }
    u8* rows = eng_coherence_buffer(w * 4u * h);
    if (!rows) return;
    if (span_src) {
        for (u32 r = 0; r < h; r++)
            eng_row_convert(rows + (size_t)r * w * 4u, span_src + (size_t)r * pitch, w, rgba, 0);
    } else {
        for (u32 r = 0; r < h; r++) {
            const u8* src = eng_guest_ptr(NULL, location, offset + r * pitch, w * 4u);
            if (!src) return;
            eng_row_convert(rows + (size_t)r * w * 4u, src, w, rgba, 0);
        }
    }
    if (eng_coherence_log())
        fprintf(stderr, "[rsx engine] guest_wrote %u:0x%08X %ux%u -> surface 0x%08X at %u,%u:"
                        " %u non-zero pixels\n", location, offset, w, h, s->offset, x, y,
                eng_nonzero_pixels(rows, w * h, 4u));
    g.be->color_target_write(g.be->user, s->handle, x, y, w, h, rows, w * 4u);
    /* Bump color_serial so cached GPU snapshots (cube/mips/rect/region) of this
     * surface invalidate, and mark flushed_serial invalid so any later readback
     * flushes the async GPU blit first. */
    g.surfaces[slot].color_serial = ++g.write_serial;
    g.surfaces[slot].flushed_serial = ~(u64)0;
}

/* ---- guest writes into a display buffer (D85) ---------------------------- */

/* A title can write the picture into its display buffer outside the RSX's
 * draws, with the CPU or by SPU DMA, and then have the RSX draw over it:
 * Gran Turismo 6 draws the HUD of each drive frame into the display buffer
 * without a clear, over a picture that no draw or transfer of the frame puts
 * there. Those writes change guest memory only, and the host surface showed
 * the HUD over black. As RPCS3 does (behaviour only), the engine samples a few
 * words of the guest memory behind a display buffer's surface, and when they
 * have changed since the engine last knew them (its own stores to guest memory
 * resample them), takes the buffer's rectangle from guest memory into the
 * surface before the surface is next drawn into or presented. Only registered
 * display buffers, and only their width x height: other surfaces' memory is
 * shared with zeta stores through guest memory (D71) and larger clips. */
#define ENG_TAG_GRID 4u

/* SPU PUTs into each registered display buffer's memory, counted (cellGcmSys
 * reports every SPU PUT through g_gcm_spu_put_observer). The sampled words
 * cannot see a write of the same bytes again: Gran Turismo 6's SPU puts the
 * same paused picture into its display buffer every frame while the RSX draws
 * the tutorial box and its dimming over it, so with the words unchanged the
 * surface was never reloaded, the dimming piled up frame on frame and the
 * picture under the box went black. On RSX the PUT replaces the memory the
 * RSX drew into, whatever bytes it carries, so a PUT since the engine last
 * knew the memory is a change too. Written by SPU threads, read here. */
static struct { u32 ea_lo, ea_hi, pitch; } s_db_range[8];
static u32 s_db_ea_min = 0xFFFFFFFFu;
static u32 s_db_ea_max = 0u;
static u32 s_db_puts[8];
static u32 s_db_puts_ack[8];
static u64 s_db_dirty_mask[8];      /* 64 bits x 32 rows = 2048 rows dirty from SPU PUTs */
static u64 s_db_last_put_ns[8];     /* host time of the last PUT into each */
static int s_db_log_enabled = -1;

static u64 eng_now_ns(void)
{
    struct timespec ts;
    timespec_get(&ts, TIME_UTC);
    return (u64)ts.tv_sec * 1000000000ull + (u64)ts.tv_nsec;
}

/* PS3RECOMP_ENG_DB_LOG=<n>: the first n display-buffer takes and presents,
 * one stderr line each, with the buffer's PUT count, the PUTs since that
 * buffer's previous present and how long ago its last PUT landed: whether a
 * take or a present falls while an SPU is still putting a picture (D115). */
static int eng_db_log(void)
{
    static int left = -1;
    if (left < 0) {
        const char* e = getenv("PS3RECOMP_ENG_DB_LOG");
        left = e ? atoi(e) : 0;
        __atomic_store_n(&s_db_log_enabled, left > 0 ? 1 : 0, __ATOMIC_RELAXED);
    }
    return left > 0 ? left-- : 0;
}

extern void (*g_gcm_spu_put_observer)(u32 ea, u32 size);

static void eng_note_spu_put(u32 ea, u32 size)
{
    const u32 dmin = __atomic_load_n(&s_db_ea_min, __ATOMIC_RELAXED);
    const u32 dmax = __atomic_load_n(&s_db_ea_max, __ATOMIC_RELAXED);
    if (ea >= dmax || ea + size <= dmin) return;
    const int db_log = __atomic_load_n(&s_db_log_enabled, __ATOMIC_RELAXED) > 0;
    for (u32 i = 0; i < 8; i++) {
        const u32 lo = __atomic_load_n(&s_db_range[i].ea_lo, __ATOMIC_RELAXED);
        const u32 hi = __atomic_load_n(&s_db_range[i].ea_hi, __ATOMIC_RELAXED);
        if (hi > lo && ea < hi && ea + size > lo)
        {
            if (__builtin_expect(db_log, 0))
                __atomic_store_n(&s_db_last_put_ns[i], eng_now_ns(), __ATOMIC_RELAXED);
            const u32 pitch = __atomic_load_n(&s_db_range[i].pitch, __ATOMIC_RELAXED);
            u64 bits = ~0ull;
            if (pitch) {
                const u32 cl_lo = ea > lo ? ea : lo;
                const u32 cl_hi = (ea + size < hi ? ea + size : hi);
                const u32 r0 = (cl_lo - lo) / pitch;
                const u32 r1 = (cl_hi > cl_lo ? (cl_hi - lo - 1u) / pitch : r0);
                u32 b0 = r0 >> 5, b1 = r1 >> 5;
                if (b0 > 63u) b0 = 63u;
                if (b1 > 63u) b1 = 63u;
                bits = (b1 - b0 >= 63u) ? ~0ull : (((1ull << (b1 - b0 + 1u)) - 1ull) << b0);
            }
            /* Avoid cross-SPU cache-line ping-pong on 2,000+ tile PUTs/frame:
             * only execute atomic RMWs when a new 32-row band becomes dirty or
             * when the display buffer has not yet been flagged dirty since last take. */
            if ((__atomic_load_n(&s_db_dirty_mask[i], __ATOMIC_RELAXED) & bits) != bits)
                __atomic_fetch_or(&s_db_dirty_mask[i], bits, __ATOMIC_RELEASE);
            if (__builtin_expect(db_log, 0) ||
                __atomic_load_n(&s_db_puts[i], __ATOMIC_RELAXED) ==
                __atomic_load_n(&s_db_puts_ack[i], __ATOMIC_RELAXED)) {
                __atomic_add_fetch(&s_db_puts[i], 1u, __ATOMIC_RELEASE);
            }
        }
    }
}

static u32 eng_db_puts(const eng_display_buffer* d)
{
    return __atomic_load_n(&s_db_puts[d - g.display_buffers], __ATOMIC_ACQUIRE);
}

static const eng_display_buffer* eng_display_buffer_at(const eng_surface* s)
{
    for (u32 i = 0; i < 8; i++) {
        const eng_display_buffer* d = &g.display_buffers[i];
        if (d->valid && d->location == s->location && d->offset == s->offset &&
            d->pitch == s->pitch)
            return d;
    }
    return NULL;
}

/* Per-row sample: ENG_TAG_GRID 8-byte words on each of ENG_TAG_GRID rows,
 * returning each row's hash and y coordinate so SPU dirty bands can verify
 * that no untouched band was modified by the CPU. */
static int eng_guest_row_tags(const eng_surface* s, u32 w, u32 h,
                              u64 tags[ENG_TAG_GRID], u32 ys[ENG_TAG_GRID])
{
    for (u32 j = 0; j < ENG_TAG_GRID; j++) {
        const u32 y = ((2u * j + 1u) * h) / (2u * ENG_TAG_GRID);
        ys[j] = y;
        u64 t = 0xcbf29ce484222325ull;
        for (u32 i = 0; i < ENG_TAG_GRID; i++) {
            const u32 x = ((2u * i + 1u) * w) / (2u * ENG_TAG_GRID) & ~1u;
            const u8* p = eng_guest_ptr(NULL, s->location, s->offset + y * s->pitch + x * 4u, 8u);
            if (!p) return 0;
            u64 v;
            memcpy(&v, p, 8);
            t = (t ^ v) * 0x100000001b3ull;
        }
        tags[j] = t;
    }
    return 1;
}

static void eng_retag(u32 slot)
{
    eng_surface* s = &g.surfaces[slot];
    if (!s->guest_tagged) return;
    const eng_display_buffer* d = eng_display_buffer_at(s);
    if (!d) return;
    const u32 w = s->w < d->width ? s->w : d->width, h = s->h < d->height ? s->h : d->height;
    const u32 bi = (u32)(d - g.display_buffers);
    s->put_seen = eng_db_puts(d);
    __atomic_store_n(&s_db_puts_ack[bi], s->put_seen, __ATOMIC_RELEASE);
    (void)__atomic_exchange_n(&s_db_dirty_mask[bi], 0ull, __ATOMIC_ACQ_REL);
    u32 ys[ENG_TAG_GRID];
    if (!eng_guest_row_tags(s, w, h, s->guest_row_tag, ys)) s->guest_tagged = 0;
}

/* Returns 1 when the display buffer's guest memory had changed and was taken. */
static int eng_take_guest_writes(u32 slot)
{
    if (!g.ready || !g.be->color_target_write) return 0;
    eng_surface* s = &g.surfaces[slot];
    if (!s->handle || !s->pitch || s->fmt != RSX_BE_FMT_R8G8B8A8 || s->aa_grid > 0x101u) return 0;
    const eng_display_buffer* d = eng_display_buffer_at(s);
    if (!d) return 0;
    const u32 w = s->w < d->width ? s->w : d->width, h = s->h < d->height ? s->h : d->height;
    if (!w || !h || s->pitch < w * 4u) return 0;
    const u32 bi = (u32)(d - g.display_buffers);
    u64 tags[ENG_TAG_GRID];
    u32 ys[ENG_TAG_GRID];
    const u32 puts = eng_db_puts(d);
    const int mask_dirty = (__atomic_load_n(&s_db_dirty_mask[bi], __ATOMIC_ACQUIRE) != 0ull);
    if (!eng_guest_row_tags(s, w, h, tags, ys)) return 0;
    const int puts_changed = (puts != s->put_seen) || mask_dirty;
    int any_tag_changed = 0;
    for (u32 j = 0; j < ENG_TAG_GRID; j++)
        if (tags[j] != s->guest_row_tag[j]) { any_tag_changed = 1; break; }
    const int changed = s->guest_tagged && (any_tag_changed || puts_changed);
    u64 dirty_mask = 0ull;
    __atomic_store_n(&s_db_puts_ack[bi], puts, __ATOMIC_RELEASE);
    if (changed && puts_changed)
        dirty_mask = __atomic_exchange_n(&s_db_dirty_mask[bi], 0ull, __ATOMIC_ACQ_REL);
    else if (!s->guest_tagged)
        (void)__atomic_exchange_n(&s_db_dirty_mask[bi], 0ull, __ATOMIC_ACQ_REL);
    int outside_changed = 0;
    if (changed && dirty_mask != 0ull) {
        for (u32 j = 0; j < ENG_TAG_GRID; j++) {
            const u32 b = (ys[j] >> 5) < 64u ? (ys[j] >> 5) : 63u;
            if (!(dirty_mask & (1ull << b)) && tags[j] != s->guest_row_tag[j]) {
                outside_changed = 1;
                break;
            }
        }
    }
    for (u32 j = 0; j < ENG_TAG_GRID; j++) s->guest_row_tag[j] = tags[j];
    s->put_seen = puts;
    s->guest_tagged = 1;
    if (!changed) return 0;
    if (eng_db_log()) {
        const u64 last = __atomic_load_n(&s_db_last_put_ns[bi], __ATOMIC_RELAXED);
        fprintf(stderr, "[db] take frame %u buffer %u puts %u last-put %lld us ago mask=0x%llX\n",
                g.frames, bi, puts, last ? (long long)((eng_now_ns() - last) / 1000u) : -1ll,
                (unsigned long long)dirty_mask);
    }
    { static u32 logs = 0; if (PS3_LOG_FIRST(logs, 8))
        fprintf(stderr, "[rsx engine] guest memory of display buffer 0x%08X changed outside"
                        " the engine: %ux%u taken into its surface\n", s->offset, w, h); }
    /* When only tracked SPU PUT strips modified the display buffer, upload just
     * the contiguous dirty 32-row bands instead of re-uploading all 720 rows. */
    if (dirty_mask != 0ull && !outside_changed && h <= 2048u) {
        u32 b = 0;
        while (b < 64u) {
            if (!(dirty_mask & (1ull << b))) { b++; continue; }
            const u32 b0 = b;
            while (b < 64u && (dirty_mask & (1ull << b))) b++;
            const u32 y0 = b0 << 5;
            u32 y1 = b << 5;
            if (y0 >= h) break;
            if (y1 > h) y1 = h;
            eng_guest_wrote_slot(slot, s->location, s->offset + y0 * s->pitch, s->pitch,
                                 0, y0, w, y1 - y0);
        }
    } else {
        eng_guest_wrote_slot(slot, s->location, s->offset, s->pitch, 0, 0, w, h);
    }
    return 1;
}

/* A display buffer read as a texture (S, s or i), or stored to guest memory for a copy,
 * takes its guest writes first, as
 * binding it as a target and presenting it do (D85; BACKLOG 1) (b), D98): an SPU's picture
 * written into its memory since the last bind is otherwise not in the surface the read
 * copies. PS3RECOMP_ENG_DB_READ_TAKE=0 turns it off (A/B). */
static int eng_db_read_take_on(void)
{
    static int cached = -1;
    if (cached < 0) {
        const char* e = getenv("PS3RECOMP_ENG_DB_READ_TAKE");
        cached = !(e && e[0] == '0');
    }
    return cached;
}

static void eng_take_guest_writes_for_read(u32 slot)
{
    if (!eng_display_buffer_at(&g.surfaces[slot])) return;
    g.reads_db++;
    if (eng_db_read_take_on() && eng_take_guest_writes(slot)) g.reads_db_taken++;
}

/* The same before the engine stores a display buffer's surface to guest memory (a copy
 * engine's or the CPU's read of it, rsx_draw_engine_guest_read). */
static void eng_take_guest_writes_for_store(u32 slot)
{
    if (!eng_display_buffer_at(&g.surfaces[slot])) return;
    g.stores_db++;
    if (eng_db_read_take_on() && eng_take_guest_writes(slot)) g.stores_db_taken++;
}

static u32 eng_current_surface(void)
{
    u32 slots[RSX_BE_MAX_COLOR_TARGETS];
    return eng_current_target_set(slots) ? slots[0] : ENG_INVALID;
}

/* ---- per-zeta depth ------------------------------------------------------ */

/* One depth target per guest zeta address. Sharing a single resource across a
 * title's shadow, scene and post passes cross-contaminates later depth tests;
 * upstream's ef3271b records that as "the black player-character mass". */
static void eng_zdepth_extend(eng_zdepth* z, u32 rt_w, u32 rt_h)
{
    if (!rt_w) rt_w = g.width;
    if (!rt_h) rt_h = g.height;
    if (rt_w > z->ext_w) z->ext_w = rt_w < z->w ? rt_w : z->w;
    if (rt_h > z->ext_h) z->ext_h = rt_h < z->h ? rt_h : z->h;
}

static u32 eng_zdepth_get(u32 location, u32 offset, u32 rt_w, u32 rt_h)
{
    if (eng_watch_hit(offset, (u64)rt_w * rt_h * 4u) && eng_watch_new(2u, offset, rt_w, rt_h))
        fprintf(stderr, "[rsx engine] watch: depth target %u:0x%08X %ux%u at frame %u\n",
                location, offset, rt_w, rt_h, g.frames);
    /* The attachment must cover the whole canvas: an early pass declaring a
     * smaller clip than the live viewport otherwise gets a target the host
     * API rejects when a later, larger pass binds it. */
    u32 want_w = rt_w > g.width ? rt_w : g.width;
    u32 want_h = rt_h > g.height ? rt_h : g.height;
    if (want_w > ENG_MAX_SURFACE_DIM || want_h > ENG_MAX_SURFACE_DIM)
        return ENG_INVALID;

    u32 slot = ENG_MAX_ZDEPTHS;
    for (u32 i = 0; i < g.n_zdepths; i++) {
        eng_zdepth* z = &g.zdepths[i];
        if (z->location == location && z->offset == offset) {
            if (z->w >= want_w && z->h >= want_h) {
                z->last_use = g.frames;
                eng_zdepth_extend(z, rt_w, rt_h);
                return i;
            }
            slot = i;
            if (want_w < z->w) want_w = z->w;
            if (want_h < z->h) want_h = z->h;
            break;
        }
    }
    int evicted = 0;
    if (slot == ENG_MAX_ZDEPTHS) {
        if (g.n_zdepths < ENG_MAX_ZDEPTHS) {
            slot = g.n_zdepths;
        } else {
            slot = eng_oldest_slot("zeta", &g.zdepths[0].last_use, sizeof(eng_zdepth),
                                   g.n_zdepths, ENG_INVALID);
            if (slot == ENG_INVALID) return ENG_INVALID;
            evicted = 1;
        }
    }

    const u32 handle = g.be->depth_target_create(g.be->user, want_w, want_h);
    if (!handle)
        return (!evicted && slot < g.n_zdepths && g.zdepths[slot].handle) ? slot : ENG_INVALID;

    eng_zdepth* z = &g.zdepths[slot];
    /* The old size's snapshot goes with it: it can never be valid again. */
    if (z->snapshot && g.be->texture_release) g.be->texture_release(g.be->user, z->snapshot);
    if (z->handle) g.be->depth_target_release(g.be->user, z->handle);
    if (z->conv) g.be->texture_release(g.be->user, z->conv);
    if (z->snapshot) g.be->texture_release(g.be->user, z->snapshot);
    z->conv = 0;
    z->location = location; z->offset = offset;
    z->w = want_w; z->h = want_h;
    z->handle = handle;
    z->snapshot = 0;
    z->cleared = 0;
    z->had_write = 0;
    z->snapshot_valid = 0;
    z->depth_serial = 0;
    z->guest_dirty = 0;
    z->last_use = g.frames;
    z->ext_w = z->ext_h = 0;
    eng_zdepth_extend(z, rt_w, rt_h);

    if (slot == g.n_zdepths) g.n_zdepths++;
    return slot;
}

/* A depth target read back as a texture, but only once the pass has executed
 * a depth-WRITING draw: a write-enable bit alone does not prove the pass
 * produced a usable depth map, and a clear-only zeta falls through to guest
 * memory instead (rsx_live_draw.c:6016-6018, 6265-6269). */
static u32 eng_zdepth_snapshot(u32 slot, u32 tex_w, u32 tex_h)
{
    eng_zdepth* z = &g.zdepths[slot];
    if (!z->handle || !z->had_write) return 0;
    /* The texture covers the top-left tex_w x tex_h of the zeta. The host
     * depth target is at least canvas-sized (eng_zdepth_get), so a 128x160
     * shadow map lives in the corner of a 1280x720 image; resolving all of it
     * stretched the texture's normalized coordinates over the whole canvas
     * and the lookups landed outside the map. The snapshot is the region the
     * texture names, copied 1:1 from the top-left (as the Vulkan backend's
     * copy already does). */
    const u32 w = (tex_w && tex_w < z->w) ? tex_w : z->w;
    const u32 h = (tex_h && tex_h < z->h) ? tex_h : z->h;
    if (z->snapshot_valid && z->snapshot && z->snap_w == w && z->snap_h == h)
        return z->snapshot;
    if (!g.be->depth_snapshot) return 0;
    const u32 tex = g.be->depth_snapshot(g.be->user, z->handle, w, h);
    if (!tex) return 0;
    /* The stale copy goes. A depth clear invalidates the snapshot and the
     * next read takes a new one, so a shadow map cleared and read every frame
     * used to leak one backend texture a frame per depth target, until the
     * backend's object table filled and new textures came back as 0. The
     * Metal backend keeps a released object until no recorded draw can still
     * name it; the Vulkan one hands back the same handle, refilled. */
    if (z->snapshot && z->snapshot != tex && g.be->texture_release)
        g.be->texture_release(g.be->user, z->snapshot);
    z->snapshot = tex;
    z->snap_w = w;
    z->snap_h = h;
    z->snapshot_valid = 1;
    return tex;
}

/* PS3RECOMP_ENG_DEPTH_VIA_GUEST=1 (read at engine init): a depth target read
 * as A8R8G8B8 or DEPTH16 goes through guest memory even when the backend can
 * convert it itself (eng_zdepth_as_color). */
static int s_depth_via_guest;

/* A Z24S8 depth target read as a linear A8R8G8B8 texture of its own pitch:
 * a deferred renderer rebuilding depth from the bytes. Storing it into guest
 * memory for that (eng_zdepth_to_guest) waits for the GPU, converts on the CPU
 * and decodes and uploads the texture again, every time the depth changed:
 * at several reads a frame that is most of the FIFO thread. The backend
 * converts it on the GPU instead, in command order, into the texels the
 * decode would give, and the unit samples a view of that with its own
 * crossbar. Guest memory is left as it was (guest_dirty stays set for any
 * other reader). That holds for the zeta still bound too: a title may read
 * its depth with depth writes off and the zeta left in place, and the
 * conversion, in command order, takes the depth as the draws so far left it,
 * which is what the store reads back.
 * A Z16 depth target read as a linear DEPTH16 texture of its own pitch, a
 * shadow map, takes the same way: without it every read of a freshly
 * rendered shadow map is a wait for the GPU plus a decode and an upload of
 * up to 2 MB. Returns the view, or 0 for the store through guest memory. */
static u32 eng_zdepth_as_color(u32 slot, const rsx_dsp_texture* t)
{
    eng_zdepth* z = &g.zdepths[slot];
    const u32 base_fmt = t->format & RSX_TEX_FMT_BASE_MASK & ~(u32)RSX_TEX_FMT_UNNORM;
    const int z16 = z->zfmt == 1u;      /* SURFACE_FORMAT Z16 */
    const int bytes = base_fmt == RSX_TEX_FMT_A8R8G8B8 && !z16 && !rsx_texture_argb_is_rgba();
    /* X16 (0x94) reads a Z16 depth buffer with the exact same 16-bit big-endian
     * R16Unorm bits as DEPTH16 (0x92); surface_view applies X16's crossbar. */
    const int d16 = (base_fmt == RSX_TEX_FMT_DEPTH16 || base_fmt == 0x94u) && z16;
    if (s_depth_via_guest || !g.be->depth_as_color || !g.be->surface_view ||
        !z->handle || !(bytes || d16) || !(t->format & RSX_TEX_FMT_LINEAR) ||
        t->cubemap || t->dimension == 3 || t->mipmaps > 1)
        return 0;
    const u32 used_w = z->used_w < z->w ? z->used_w : z->w;
    const u32 used_h = z->used_h < z->h ? z->used_h : z->h;
    if (!t->width || !t->height || t->width > used_w || t->height > used_h ||
        t->pitch != z->pitch)
        return 0;
    const u32 conv_fmt = d16 ? RSX_TEX_FMT_DEPTH16 : base_fmt;
    if (!z->conv || z->conv_serial != z->depth_serial || z->conv_fmt != conv_fmt ||
        z->conv_w != t->width || z->conv_h != t->height) {
        const u32 tex = g.be->depth_as_color(g.be->user, z->handle, t->width, t->height,
                                             conv_fmt);
        if (!tex) return 0;
        if (z->conv) g.be->texture_release(g.be->user, z->conv);
        z->conv = tex;
        z->conv_w = t->width; z->conv_h = t->height; z->conv_fmt = conv_fmt;
        z->conv_serial = z->depth_serial;
    }
    return g.be->surface_view(g.be->user, z->conv, t->remap & 0xFFFFu, t->format);
}

/* ---- textures ------------------------------------------------------------ */

static rsx_be_format eng_texfmt(rsx_texfmt f)
{
    switch (f) {
    case RSX_TEXFMT_R8:              return RSX_BE_FMT_R8;
    case RSX_TEXFMT_R8G8:            return RSX_BE_FMT_R8G8;
    case RSX_TEXFMT_R8G8B8A8:        return RSX_BE_FMT_R8G8B8A8;
    case RSX_TEXFMT_BC1:             return RSX_BE_FMT_BC1;
    case RSX_TEXFMT_BC2:             return RSX_BE_FMT_BC2;
    case RSX_TEXFMT_BC3:             return RSX_BE_FMT_BC3;
    case RSX_TEXFMT_R16:             return RSX_BE_FMT_R16;
    case RSX_TEXFMT_R16G16:          return RSX_BE_FMT_R16G16;
    case RSX_TEXFMT_R16G16F:         return RSX_BE_FMT_R16G16F;
    case RSX_TEXFMT_R16G16B16A16F:   return RSX_BE_FMT_R16G16B16A16F;
    case RSX_TEXFMT_R32F:            return RSX_BE_FMT_R32F;
    case RSX_TEXFMT_R32G32B32A32F:   return RSX_BE_FMT_R32G32B32A32F;
    default:                         return RSX_BE_FMT_R8;
    }
}

/* How many guest bytes a texture occupies: the whole mip chain, times six for
 * a cube map. That is what the content hash has to cover, or a title
 * animating one face or one lower level keeps its stale upload. */
static u32 eng_texture_span(u32 fmt, u32 w, u32 h, u32 levels, u32 pitch, int cube)
{
    if (cube) return rsx_texture_cube_face_stride(fmt, w, h, levels, pitch) * 6u;
    rsx_tex_level lv[RSX_MAX_TEXTURE_LEVELS];
    const u32 n = rsx_texture_mip_chain(fmt, w, h, levels, pitch, lv);
    if (!n) return 0;
    return lv[n - 1].offset + lv[n - 1].tl.face_bytes;
}

/* A 3D texture: each level is `depth` slices (halving with the level), one
 * face_bytes each -- consecutive for a linear image, one Morton block for a
 * swizzled one. */
static u32 eng_texture_span_3d(u32 fmt, u32 w, u32 h, u32 depth, u32 levels, u32 pitch)
{
    rsx_tex_level lv[RSX_MAX_TEXTURE_LEVELS];
    const u32 n = rsx_texture_mip_chain(fmt, w, h, levels, pitch, lv);
    if (!n) return 0;
    u32 total = 0, d = depth ? depth : 1u;
    for (u32 m = 0; m < n; m++) { total += lv[m].tl.face_bytes * d; if (d > 1) d >>= 1; }
    return total;
}

/* Slice z of a swizzled 3D level, de-interleaved into row-major rows of
 * w * bpp bytes, so the 2D decode can convert it as a linear image. */
static void eng_deswizzle_3d_slice(u8* dst, const u8* src, u32 w, u32 h, u32 d, u32 z, u32 bpp)
{
    u32 lw = 0, lh = 0, ld = 0;
    while ((1u << lw) < w) lw++;
    while ((1u << lh) < h) lh++;
    while ((1u << ld) < d) ld++;
    for (u32 y = 0; y < h; y++)
        for (u32 x = 0; x < w; x++)
            memcpy(dst + ((size_t)y * w + x) * bpp,
                   src + (size_t)rsx_swizzle_offset_3d(x, y, z, lw, lh, ld) * bpp, bpp);
}

/* One hash per cached texture per presented frame. Word-at-a-time FNV over
 * the whole span is deliberately cheap: this is a mutation detector, not a
 * content id (rsx_live_draw.c:2002-2026). */
static u64 eng_texture_content_hash(u32 location, u32 offset, u32 span,
                                    int* readable)
{
    const u8* src = span ? eng_guest_ptr(NULL, location, offset, span) : NULL;
    if (!src) { *readable = 0; return 0; }
    *readable = 1;
    return eng_fast_hash64(src, span);
}

/* The cheap per-frame change check: 64 bytes out of every 2 KB, plus the
 * last 64. A rewrite of the whole texture (a video frame, a UI redraw, a
 * streamed replacement) changes it at once; a small write between the
 * sampled blocks is left to the full hash, which every texture still gets
 * every ENG_TEXHASH_FULL_EVERY frames. */
#define ENG_TEXHASH_STRIDE      8192u
#define ENG_TEXHASH_FULL_EVERY  32u         /* a power of two */
#define ENG_TEXHASH_SMALL       4096u       /* at or below: full every frame */
static u64 eng_texture_sparse_hash(u32 location, u32 offset, u32 span,
                                   int* readable)
{
    const u8* src = span ? eng_guest_ptr(NULL, location, offset, span) : NULL;
    if (!src) { *readable = 0; return 0; }
#if defined(__aarch64__) && defined(__ARM_FEATURE_CRC32)
    u32 c0 = 0x811C9DC5u, c1 = 0x9E3779B9u;
    for (u32 i = 0; i + 64u <= span; i += ENG_TEXHASH_STRIDE) {
        const u8* p = src + i;
        for (u32 k = 0; k < 64u; k += 16u) {
            u64 w0, w1;
            memcpy(&w0, p + k, 8);
            memcpy(&w1, p + k + 8, 8);
            c0 = __crc32cd(c0, w0);
            c1 = __crc32cd(c1, w1);
        }
    }
    const u32 tail = span > 64u ? span - 64u : 0u;
    const u64 th = eng_fast_hash64(src + tail, span - tail);
    c0 = __crc32cd(c0, th);
    *readable = 1;
    return ((u64)c0 << 32) | (u64)c1;
#else
    u64 hash = 1469598103934665603ull;
    for (u32 i = 0; i + 64 <= span; i += ENG_TEXHASH_STRIDE)
        for (u32 k = 0; k < 64; k += 8) {
            u64 word;
            memcpy(&word, src + i + k, sizeof(word));
            hash = (hash ^ word) * 1099511628211ull;
        }
    for (u32 i = span > 64 ? span - 64 : 0; i < span; i++)
        hash = (hash ^ src[i]) * 1099511628211ull;
    *readable = 1;
    return hash;
#endif
}

/* Whether a cached texture gets the full hash at this use: always when it
 * is small or under PS3RECOMP_ENG_TEXHASH_FULL=1 (the old behaviour, read
 * at engine init), otherwise once ENG_TEXHASH_FULL_EVERY frames have passed
 * since its last one. New entries start staggered by slot, so the full
 * hashes of a scene's textures spread over the frames instead of landing on
 * the same one. */
static int s_texhash_full_always;
static int eng_texture_full_rehash(u32 span, u32 last_full_frame)
{
    return s_texhash_full_always || span <= ENG_TEXHASH_SMALL ||
           (u32)(g.frames - last_full_frame) >= ENG_TEXHASH_FULL_EVERY;
}

static int eng_staging_reserve(u32 bytes)
{
    if (g.tex_staging_cap >= bytes) return 1;
    u8* n = (u8*)realloc(g.tex_staging, bytes);
    if (!n) return 0;
    g.tex_staging = n;
    g.tex_staging_cap = bytes;
    return 1;
}

/* Decode a guest texture out of guest memory and hand every face and level to
 * the backend. Returns the backend handle, or 0. `into`, when nonzero, is an
 * existing 2D texture of exactly this key to rewrite instead of creating one
 * (rsx_draw_backend.texture_upload_ordered). */
static u32 eng_texture_upload(u32 location, u32 offset, u32 fmt, u32 w, u32 h,
                              u32 levels, u32 pitch, int cube, u32 remap, u32 depth,
                              u32 into)
{
    rsx_tex_level lv[RSX_MAX_TEXTURE_LEVELS];
    const u32 nlv = rsx_texture_mip_chain(fmt, w, h, levels, pitch, lv);
    if (!nlv || !lv[0].tl.face_bytes) return 0;
    /* A volume: every slice of every level decoded and uploaded on its own.
     * inFAMOUS 2's occlusion volumes read an 8x8x8 cone LUT; uploaded as its
     * first slice and sampled in 2D it darkened whole boxes round every prop. */
    if (!into && depth > 1 && !cube && g.be->texture_create_3d && g.be->texture_upload_3d &&
        !lv[0].tl.compressed && lv[0].tl.bytes_per_texel) {
        const u32 span = eng_texture_span_3d(fmt, w, h, depth, levels, pitch);
        const u8* src = eng_guest_ptr(NULL, location, offset, span);
        if (!src) return 0;
        const u32 handle = g.be->texture_create_3d(g.be->user, eng_texfmt(lv[0].tl.fmt),
                                                   w, h, depth, nlv, remap, fmt);
        if (!handle) return 0;
        const u8* level_src = src;
        u32 d = depth;
        for (u32 m = 0; m < nlv; m++) {
            const rsx_tex_layout* tl = &lv[m].tl;
            const u32 lin_bytes = tl->swizzled ? tl->row_bytes * tl->rows : 0u;
            if (!eng_staging_reserve(tl->dst_row_bytes * tl->rows + lin_bytes)) {
                g.be->texture_release(g.be->user, handle);
                return 0;
            }
            for (u32 z = 0; z < d; z++) {
                if (tl->swizzled) {
                    u8* lin = g.tex_staging + tl->dst_row_bytes * tl->rows;
                    eng_deswizzle_3d_slice(lin, level_src, lv[m].w, lv[m].h, d, z, tl->bytes_per_texel);
                    rsx_tex_layout ltl = *tl; ltl.swizzled = 0;
                    rsx_texture_decode(g.tex_staging, tl->dst_row_bytes, lin, lv[m].w, lv[m].h,
                                       &ltl, rsx_texture_argb_is_rgba());
                } else {
                    rsx_texture_decode(g.tex_staging, tl->dst_row_bytes,
                                       level_src + (size_t)z * tl->face_bytes, lv[m].w, lv[m].h,
                                       tl, rsx_texture_argb_is_rgba());
                }
                g.be->texture_upload_3d(g.be->user, handle, z, m, lv[m].w, lv[m].h,
                                        g.tex_staging, tl->dst_row_bytes);
            }
            level_src += (size_t)tl->face_bytes * d;
            if (d > 1) d >>= 1;
        }
        return handle;
    }
    const u32 faces = cube ? 6u : 1u;
    const u32 face_stride = cube
        ? rsx_texture_cube_face_stride(fmt, w, h, levels, pitch) : 0u;
    const u32 span = eng_texture_span(fmt, w, h, levels, pitch, cube);
    const u8* src = eng_guest_ptr(NULL, location, offset, span);
    if (!src) return 0;

    const u32 handle = into ? into
        : g.be->texture_create(g.be->user, eng_texfmt(lv[0].tl.fmt), w, h, nlv, faces, remap, fmt);
    if (!handle) return 0;

    for (u32 f = 0; f < faces; f++) {
        const u8* face = src + (size_t)f * face_stride;
        for (u32 m = 0; m < nlv; m++) {
            const rsx_tex_layout* tl = &lv[m].tl;
            if (!eng_staging_reserve(tl->dst_row_bytes * tl->rows)) {
                if (!into) g.be->texture_release(g.be->user, handle);
                return 0;
            }
            rsx_texture_decode(g.tex_staging, tl->dst_row_bytes,
                               face + lv[m].offset, lv[m].w, lv[m].h, tl,
                               rsx_texture_argb_is_rgba());
            g.be->texture_upload(g.be->user, handle, f, m, lv[m].w, lv[m].h,
                                 g.tex_staging, tl->dst_row_bytes, tl->rows);
        }
    }
    return handle;
}

/* The cache slot for a texture unit's bytes, keyed on where they are and what
 * the registers say they are. An already-cached entry is re-hashed at most
 * once per presented frame and re-decoded when the guest changed it, which is
 * what makes an animated UI or a video texture update at all. A miss with the
 * cache full evicts the least recently used entry rather than returning
 * nothing: returning white "made the recovered orphanage render as flat
 * green/black geometry" (rsx_live_draw.c:2326-2334). */
static u32 eng_texture_slot(u32 location, u32 offset, u32 fmt, u32 w, u32 h,
                            u32 levels, u32 pitch, int cube, u32 remap, u32 depth)
{
    if (!w || !h || w > ENG_MAX_TEX_DIM || h > ENG_MAX_TEX_DIM) return 0;
    if (!depth) depth = 1;
    const u32 span = depth > 1 ? eng_texture_span_3d(fmt, w, h, depth, levels, pitch)
                               : eng_texture_span(fmt, w, h, levels, pitch, cube);
    if (!span) return 0;

    /* A scene binds the same few hundred textures every frame, and a linear
     * scan of the whole cache per bind averaged several hundred entries.
     * Remember where each key was last found; a remembered slot is used only
     * if its entry still matches, otherwise the scan runs as before. Keys are
     * unique in the cache, so the result is the same either way. */
    static u16 s_slot_memo[4096];
    const u32 memo = (offset >> 4 ^ offset >> 16 ^ fmt * 0x9E37u ^ w * 31u ^ h ^
                      location << 11) & 4095u;
#define ENG_TEXTURE_KEY_MATCHES(e) ((e)->location == location && (e)->offset == offset && \
        (e)->format == fmt && (e)->width == w && (e)->height == h && \
        (e)->pitch == pitch && (e)->remap == remap && \
        (e)->cubemap == (u32)(cube != 0) && (e)->depth == depth)
    eng_texture* hit = NULL;
    if (s_slot_memo[memo] < g.n_textures && ENG_TEXTURE_KEY_MATCHES(&g.textures[s_slot_memo[memo]])) {
        hit = &g.textures[s_slot_memo[memo]];
    } else {
        for (u32 i = 0; i < g.n_textures; i++)
            if (ENG_TEXTURE_KEY_MATCHES(&g.textures[i])) {
                hit = &g.textures[i];
                s_slot_memo[memo] = (u16)i;
                break;
            }
    }
#undef ENG_TEXTURE_KEY_MATCHES
    if (hit) {
        eng_texture* e = hit;
        if (e->handle && e->last_hash_frame != g.frames) {
            /* Every cached texture used to be hashed in full every frame;
             * in a big scene that is hundreds of MB a second for the few
             * that change. Now the sparse check every frame, and the full
             * hash when it differs, when this entry's turn has come, for a
             * small texture, or after a write the engine saw. */
            int readable = 0;
            u64 hash = e->content_hash;
            const u64 sparse = eng_texture_sparse_hash(location, offset, span,
                                                       &readable);
            /* The engine just stored a surface or depth target over these
             * bytes: they are new, so upload without hashing them all. The
             * stored hash becomes unknown and the next ordinary check
             * re-uploads once rather than miss a change. */
            if (e->rewritten && readable) {
                hash = ~e->content_hash;
                e->rewritten = 0;
            } else if (readable && (sparse != e->sparse_hash ||
                             eng_texture_full_rehash(span, e->last_full_frame))) {
                hash = eng_texture_content_hash(location, offset, span, &readable);
                e->last_full_frame = g.frames;
            }
            if (readable) e->sparse_hash = sparse;
            e->last_hash_frame = g.frames;
            if (readable && hash != e->content_hash) {
                /* In place when the backend orders the upload after the draws
                 * that sampled the old bytes; a volume keeps create-and-swap,
                 * and so does a different mip count (the key does not hold it,
                 * and the levels to upload would not all exist). */
                const u32 into = (g.be->texture_upload_ordered && depth <= 1 &&
                                  e->levels == levels) ? e->handle : 0u;
                const u32 fresh = eng_texture_upload(location, offset, fmt, w, h,
                                                     levels, pitch, cube, remap, depth, into);
                if (fresh && !into) {
                    g.be->texture_release(g.be->user, e->handle);
                    e->handle = fresh;
                    e->levels = levels;
                }
                if (fresh) e->content_hash = hash;
            }
        }
        e->last_use_serial = ++g.texture_use_serial;
        return e->handle;
    }

    u32 index;
    u32 evicted = 0;
    if (g.n_textures < ENG_MAX_TEXTURES) {
        index = g.n_textures++;
    } else {
        index = 0;
        for (u32 i = 1; i < g.n_textures; i++)
            if (g.textures[i].last_use_serial < g.textures[index].last_use_serial)
                index = i;
        evicted = g.textures[index].handle;
    }

    eng_texture e;
    memset(&e, 0, sizeof(e));
    e.location = location; e.offset = offset; e.format = fmt;
    e.width = w; e.height = h; e.pitch = pitch;
    e.remap = remap; e.cubemap = (u32)(cube != 0); e.depth = depth; e.levels = levels;
    e.last_hash_frame = g.frames;
    e.last_full_frame = g.frames - (index & (ENG_TEXHASH_FULL_EVERY - 1u));
    e.last_use_serial = ++g.texture_use_serial;
    { int readable = 0;
      e.content_hash = eng_texture_content_hash(location, offset, span, &readable);
      e.sparse_hash = eng_texture_sparse_hash(location, offset, span, &readable); }
    e.handle = eng_texture_upload(location, offset, fmt, w, h, levels, pitch,
                                  cube, remap, depth, 0u);
    if (e.handle && evicted) g.be->texture_release(g.be->user, evicted);
    if (e.handle || !evicted) g.textures[index] = e;
    return e.handle;
}

/* ---- surfaces read through guest memory --------------------------------- */

/* A texture may name a surface's bytes in a format the surface was not
 * rendered in: a deferred renderer reads its D24S8 depth buffer as A8R8G8B8
 * to rebuild positions, samples its Z16 shadow map as DEPTH16, and reads back
 * as X32_FLOAT a float it packed into an RGBA8 target. On RSX that is only
 * memory. Here the surface is stored into guest memory in its own layout --
 * the bytes RSX would have left there -- and the texture is then decoded from
 * guest memory like any other, so every format the decoder knows reads them
 * the way RSX would. A surface is stored at most once per write to it. */

/* Re-hash, on their next use rather than next frame, the cached textures that
 * start inside [offset, offset + bytes): their bytes changed within this one. */
static void eng_textures_touch(u32 location, u32 offset, u32 bytes)
{
    for (u32 i = 0; i < g.n_textures; i++) {
        eng_texture* e = &g.textures[i];
        if (e->location == location && e->offset >= offset && e->offset - offset < bytes) {
            e->last_hash_frame = g.frames - 1u;
            e->last_full_frame = g.frames - ENG_TEXHASH_FULL_EVERY;   /* hash it all */
            e->rewritten = 1;
        }
    }
}

/* Formats that read an RGBA8 surface's 32-bit pixels as something else: the
 * host image cannot be sampled as them, the guest bytes can. */
static int eng_format_reinterprets_rgba8(u32 base_fmt)
{
    switch (base_fmt) {
    case RSX_TEX_FMT_DEPTH24_D8:
    case 0x91u:     /* DEPTH24_D8_FLOAT */
    case 0x92u:     /* DEPTH16          */
    case 0x93u:     /* DEPTH16_FLOAT    */
    case 0x95u:     /* Y16_X16          */
    case 0x9Cu:     /* X32_FLOAT        */
    case 0x9Fu:     /* Y16_X16_FLOAT    */
        return 1;
    default:
        return 0;
    }
}

/* Store a colour surface into guest memory, A,R,G,B per pixel at its own
 * pitch. Returns 0 when it cannot, and the caller samples as before. */
static int eng_surface_to_guest(u32 slot)
{
    eng_surface* s = &g.surfaces[slot];
    if (!s->guest_dirty) return 1;
    if (s->fmt != RSX_BE_FMT_R8G8B8A8 || s->pitch < s->w * 4u || !g.be->readback)
        return 0;
    rsx_draw_engine_guest_read(s->location, s->offset, s->pitch, s->w, s->h);
    s->guest_dirty = 0;
    eng_textures_touch(s->location, s->offset, s->pitch * s->h);
    return 1;
}

static float* s_depth_rows;
static u32 s_depth_cap;

/* One row of depth values, clamped to [0, 1] (NaN to 0), quantized and stored
 * big-endian: Z16 as 16 bits, Z24S8 as 24 bits of depth and a zero stencil
 * byte. The format test is hoisted out of the pixel loops and the clamps are
 * selects, so both loops vectorize; a large depth target can be read back
 * several times a frame. */
static void eng_depth_row_to_guest(u8* dst, const float* src, u32 w, u32 bpp)
{
    if (bpp == 2u) {
        for (u32 c = 0; c < w; c++) {
            float d = src[c];
            d = d > 0.0f ? d : 0.0f;
            d = d < 1.0f ? d : 1.0f;
            /* Exactly round(d * 0xFFFF), as depth_as_color takes it: in
             * float the product rounds first and a value within 0.002 of a
             * half could go the other way. */
            const u32 v = (u32)((double)d * 65535.0 + 0.5);
            dst[2u * c] = (u8)(v >> 8); dst[2u * c + 1u] = (u8)v;
        }
        return;
    }
    for (u32 c = 0; c < w; c++) {
        float d = src[c];
        d = d > 0.0f ? d : 0.0f;
        d = d < 1.0f ? d : 1.0f;
        /* Float32 rounding at this magnitude can turn depth 1 into
         * 0x1000000. Quantize in double before storing the 24-bit value. */
        const u32 v = (u32)((double)d * 16777215.0 + 0.5);
        dst[4u * c] = (u8)(v >> 16); dst[4u * c + 1u] = (u8)(v >> 8);
        dst[4u * c + 2u] = (u8)v; dst[4u * c + 3u] = 0;
    }
}

/* Store a depth target into guest memory as its zeta format lays it out:
 * Z16 as one big-endian 16-bit value, Z24S8 as a big-endian word with the
 * depth in the top 24 bits. The stencil byte is written as 0: the host depth
 * target keeps no stencil to copy. Returns 0 when it cannot. */
static int eng_zdepth_to_guest(u32 slot)
{
    eng_zdepth* z = &g.zdepths[slot];
    if (!z->guest_dirty) return 1;
    if (!g.be->depth_readback || !z->handle) return 0;
    const u32 bpp = (z->zfmt == 1u) ? 2u : 4u;      /* SURFACE_FORMAT Z16 = 1 */
    const u32 w = z->used_w < z->w ? z->used_w : z->w;
    const u32 h = z->used_h < z->h ? z->used_h : z->h;
    if (!w || !h || z->pitch < w * bpp) return 0;
    if (s_depth_cap < w * h) {
        float* n = (float*)realloc(s_depth_rows, (size_t)w * h * sizeof(float));
        if (!n) return 0;
        s_depth_rows = n;
        s_depth_cap = w * h;
    }
    g.be->submit_and_wait(g.be->user, RSX_BE_FLUSH_GUEST_REFERENCE);
    if (g.be->depth_readback(g.be->user, z->handle, 0, 0, w, h, s_depth_rows,
                             w * (u32)sizeof(float)) != 0)
        return 0;
    for (u32 r = 0; r < h; r++) {
        u8* dst = (u8*)eng_guest_ptr(NULL, z->location, z->offset + r * z->pitch, w * bpp);
        if (!dst) return 0;
        eng_depth_row_to_guest(dst, s_depth_rows + (size_t)r * w, w, bpp);
    }
    z->guest_dirty = 0;
    eng_textures_touch(z->location, z->offset, z->pitch * h);
    if (eng_coherence_log())
        fprintf(stderr, "[rsx engine] depth 0x%08X (%s, pitch %u) %ux%u stored to guest memory\n",
                z->offset, bpp == 2u ? "Z16" : "Z24S8", z->pitch, w, h);
    return 1;
}

/* Whether a draw can change the zeta's stencil byte: the test is on, some
 * plane is writable and an operation of a face it can rasterise is not KEEP
 * (GL's 0x1E00, as SET_STENCIL_OP_* take it). On the RSX the stencil is the
 * low byte of each Z24S8 word, so such a draw writes the zeta's memory as a
 * depth write does, and a later read of that memory as a texture sees it
 * (D71: GT6's vector font writes glyph coverage to the stencil with colour
 * and depth writes off, then reads the zeta as A8R8G8B8). */
static int eng_stencil_writes(const rsx_be_render_state* rs)
{
    if (!rs->stencil_enable) return 0;
    const u32 keep = 0x1E00u;
    if ((rs->s_write_mask & 0xFFu) &&
        (rs->s_fail != keep || rs->s_zfail != keep || rs->s_zpass != keep)) return 1;
    /* Two-sided: back faces use their own ops and write mask
     * (SET_BACK_STENCIL_MASK), which may write when the front's cannot. */
    return rs->stencil_two_sided && (rsx_dsp_reg(&g.rsx, M_BACK_STENCIL_MASK) & 0xFFu) &&
           (rs->bs_fail != keep || rs->bs_zfail != keep || rs->bs_zpass != keep);
}

/* A depth write or clear through the current zeta, recorded with what the
 * guest-memory copy needs to lay it out. */
static void eng_zdepth_wrote(u32 slot, const rsx_dsp_surface* sf)
{
    eng_zdepth* z = &g.zdepths[slot];
    z->depth_serial = ++g.write_serial;
    z->guest_dirty = 1;
    z->zfmt = sf->depth_format;
    z->pitch = sf->zeta_pitch;
    z->used_w = sf->clip_w ? sf->clip_w : g.width;
    z->used_h = sf->clip_h ? sf->clip_h : g.height;
}

static void eng_surfaces_wrote(const u32* targets, u32 n_targets)
{
    const u64 serial = ++g.write_serial;
    for (u32 i = 0; i < n_targets; i++) {
        g.surfaces[targets[i]].color_serial = serial;
        g.surfaces[targets[i]].write_frame = g.frames;
        g.surfaces[targets[i]].guest_dirty = 1;
    }
}

/* SET_TEXTURE_FILTER's min field is [18:16] (1 NEAREST, 2 LINEAR, then 3..6,
 * the four combinations of a nearest/linear minification with a
 * nearest/linear mip filter) and mag [26:24]; SET_TEXTURE_CONTROL0 carries
 * max LOD at [18:7] and min LOD at [30:19], both 4.8 fixed point. RSX's LOD
 * bias, SET_TEXTURE_FILTER [12:0], is not applied: the reference engine
 * leaves it at zero too. */
/* SET_TEXTURE_BORDER_COLOR as rsx_be_sampler_desc.border. The colour is
 * ARGB; a depth texture compares against its low 24 bits as depth. inFAMOUS
 * 2's sun shadow maps (DEPTH24_D8, wrap BORDER, a depth compare) set
 * 0x00FFFFFF, depth 1.0, so a lookup outside the map compares against the far
 * plane; read as transparent black it compared against 0 instead and flipped
 * the shadow term for everything the map does not cover.
 * PS3RECOMP_ENG_BORDER=0: always transparent black, the old behaviour. */
static u8 eng_border_class(u32 format, u32 border)
{
    static int on = -1;
    if (on < 0) { const char* e = getenv("PS3RECOMP_ENG_BORDER"); on = e ? atoi(e) : 1; }
    if (!on) return 0u;
    const u32 base = format & 0x9Fu;               /* without the LN/UN bits */
    if (base >= 0x90u && base <= 0x93u)            /* DEPTH24_D8(_FLOAT), DEPTH16(_FLOAT) */
        return (border & 0x00FFFFFFu) == 0x00FFFFFFu ? 2u : 0u;   /* 1.0 -> white, 0 -> black */
    if (border == 0x00000000u) return 0u;
    if (border == 0xFF000000u) return 1u;
    if (border == 0xFFFFFFFFu) return 2u;
    return 3u;                                     /* not expressible: edge clamp */
}

static void eng_decode_sampler(u32 filter, u32 wrap, u32 control0,
                               rsx_be_sampler_desc* out)
{
    const u32 minf = (filter >> 16) & 7u;
    const u32 magf = (filter >> 24) & 7u;
    out->min_linear  = (u8)(minf == 2 || minf == 4 || minf == 6);
    out->mag_linear  = (u8)(magf == 2);
    out->mip_present = (u8)(minf >= 3);
    out->mip_linear  = (u8)(minf == 5 || minf == 6);
    out->wrap_s = (u8)(wrap & 0xFu);
    out->wrap_t = (u8)((wrap >> 8) & 0xFu);
    out->wrap_r = (u8)((wrap >> 16) & 0xFu);
    out->min_lod = (float)((control0 >> 19) & 0xFFFu) / 256.0f;
    out->max_lod = out->mip_present ? (float)((control0 >> 7) & 0xFFFu) / 256.0f
                                    : 0.0f;
    if (out->max_lod < out->min_lod) out->max_lod = out->min_lod;
}

/* A texture descriptor depends only on its eight-word register block and
 * SIZE1 word (#762). Keep this pure decode across draws; guest content,
 * aliases, uploads and bindings are still checked on every use. */
static void eng_texture_decode_invalidate(u32 method, u32 arg)
{
    u32 unit;
    if (method >= 0x1A00u && method < 0x1C00u)
        unit = (method - 0x1A00u) >> 5;
    else if (method >= 0x1840u && method < 0x1880u)
        unit = (method - 0x1840u) >> 2;
    else
        return;
    if (rsx_dsp_reg(&g.rsx, method) != arg)
        g.decoded_textures_valid &= ~(1u << unit);
}

static void eng_get_texture(u32 unit, rsx_dsp_texture* out)
{
    if (!(g.decoded_textures_valid & (1u << unit))) {
        rsx_dsp_get_texture(&g.rsx, unit, &g.decoded_textures[unit]);
        g.decoded_textures_valid |= 1u << unit;
    }
    *out = g.decoded_textures[unit];
}

/* ---- pipelines ----------------------------------------------------------- */

static u32 eng_vtex_mask(void)
{
    u32 mask = 0;
    for (u32 u = 0; u < RSX_DSP_NUM_VERTEX_TEXTURES; u++) {
        rsx_dsp_vertex_texture vt;
        rsx_dsp_get_vertex_texture(&g.rsx, u, &vt);
        if (vt.enabled && vt.width && vt.height) mask |= 1u << u;
    }
    return mask;
}

/* Units addressed in texels (RSX_TEX_FMT_UNNORM), with each one's size in
 * dim. No host sampling mode is unnormalised for these, so the fragment
 * program divides the coordinates instead, and the divisor makes the sizes
 * pipeline identity (rsx_live_draw.c keys them the same way). */
static u32 eng_unnorm_units(u32 dim[RSX_DSP_NUM_TEXTURES][3])
{
    u32 mask = 0;
    for (u32 u = 0; u < RSX_DSP_NUM_TEXTURES; u++) {
        rsx_dsp_texture t;
        eng_get_texture(u, &t);
        dim[u][0] = dim[u][1] = dim[u][2] = 0;
        if (!t.enabled || !(t.format & RSX_TEX_FMT_UNNORM) || !t.width || !t.height)
            continue;
        mask |= 1u << u;
        dim[u][0] = t.width;
        dim[u][1] = t.height;
        dim[u][2] = t.depth;
    }
    return mask;
}

/* Units bound to a 3D texture (SET_TEXTURE_FORMAT dimension 3 with a
 * depth), declared Texture3D and sampled with three coordinates. Only when
 * the backend can create one: otherwise the first slice stays a 2D texture
 * and the program samples it in 2D, as before. */
static u32 eng_volume_mask(void)
{
    if (!g.be->texture_create_3d || !g.be->texture_upload_3d) return 0;
    u32 mask = 0;
    for (u32 u = 0; u < RSX_DSP_NUM_TEXTURES; u++) {
        rsx_dsp_texture t;
        eng_get_texture(u, &t);
        if (t.enabled && !t.cubemap && t.dimension == 3 && t.depth > 1 && t.width && t.height)
            mask |= 1u << u;
    }
    return mask;
}

static u32 eng_cube_mask(void)
{
    u32 mask = 0;
    for (u32 u = 0; u < RSX_DSP_NUM_TEXTURES; u++) {
        rsx_dsp_texture t;
        eng_get_texture(u, &t);
        /* A cube face is square by construction, so a non-square image
         * cannot be one; the fragment program is compiled against this mask
         * and a texturecube slot filled with a 2D texture is a validation
         * failure, not a wrong pixel. */
        if (t.enabled && t.cubemap && t.width && t.width == t.height)
            mask |= 1u << u;
    }
    return mask;
}

/* 2-way associative fragment program analysis cache: avoids 5 full microcode
 * scans per draw (texture_units, gamma_units, expand_units, collect_constants,
 * structural_hash) when the program's exact bytes up to FP_END have not changed
 * (verified once per draw via ARMv8 hardware CRC32 in ~15 ns). */
#define ENG_FP_META_SETS 512u
#define ENG_FP_META_WAYS 2u
#define ENG_FP_META_CAP  (ENG_FP_META_SETS * ENG_FP_META_WAYS)
typedef struct {
    const u8* uc;
    u32 actual_bytes;
    u64 raw_hash;
    u64 struct_hash;
    u32 sampled_units;
    u32 gamma_eligible;
    u32 expand_eligible;
    u32 const_count;
    int const_ok;
    u32 last_use;
    u32 const_values[64][4]; /* inline cache for programs with <= 64 constants */
} eng_fp_meta_entry;

static eng_fp_meta_entry s_fp_meta[ENG_FP_META_CAP];

static u32 eng_fp_program_bytes(const u8* ucode, u32 max_bytes);
static eng_fp_meta_entry* eng_fp_meta_get(const u8* fp_uc, u32 fp_size);

/* Resolve active guest VP & FP ONCE per draw (with cached FP metadata) so
 * layout + pipeline lookup never re-hash the same fragment program 3 times. */
static int eng_guest_programs(const u8** out_vp, u32* out_vp_instrs,
                              const u8** out_fp, u32* out_fp_size,
                              eng_fp_meta_entry** out_fp_meta)
{
    eng_vp_active_refresh();
    const u32 vp_instrs = g.vp_active_instrs;
    const u8* vp_uc = vp_instrs ? (const u8*)(g.rsx.vp + g.vp_active_start * 4) : NULL;

    const u8* fp_uc = NULL;
    u32 fp_size = 0;
    eng_fp_meta_entry* fp_meta = NULL;
    if (rsx_dsp_reg(&g.rsx, 0x08E4)) {
        u32 fp_loc = 0;
        const u32 fp_off = rsx_dsp_fragment_program(&g.rsx, &fp_loc);
        fp_uc = eng_guest_ptr(NULL, fp_loc, fp_off, 16);
        if (fp_uc) {
            const u32 set = (u32)(((uintptr_t)fp_uc >> 4) ^ ((uintptr_t)fp_uc >> 12)) & (ENG_FP_META_SETS - 1u);
            eng_fp_meta_entry* base = &s_fp_meta[set * ENG_FP_META_WAYS];
            for (u32 w = 0; w < ENG_FP_META_WAYS; w++) {
                if (base[w].uc == fp_uc && base[w].actual_bytes &&
                    eng_guest_ptr(NULL, fp_loc, fp_off, base[w].actual_bytes) == fp_uc &&
                    eng_fast_hash64(fp_uc, base[w].actual_bytes) == base[w].raw_hash) {
                    fp_size = base[w].actual_bytes;
                    fp_meta = &base[w];
                    fp_meta->last_use = g.frames;
                    break;
                }
            }
            if (!fp_meta) {
                fp_size = rsx_fp_program_size(fp_uc, ENG_FP_MAX_BYTES);
                if (fp_size) fp_uc = eng_guest_ptr(NULL, fp_loc, fp_off, fp_size);
                if (!fp_uc) fp_size = 0;
                else fp_meta = eng_fp_meta_get(fp_uc, fp_size);
            }
        }
    }

    if (out_vp) *out_vp = vp_uc;
    if (out_vp_instrs) *out_vp_instrs = vp_instrs;
    if (out_fp) *out_fp = fp_uc;
    if (out_fp_size) *out_fp_size = fp_size;
    if (out_fp_meta) *out_fp_meta = fp_meta;
    return vp_instrs && fp_size;
}

/* The layout the active vertex program actually reads. An uncertain analysis
 * falls back to all sixteen registers (rsx_live_draw.c:3625-3643). */
static void eng_vertex_layout(rsx_vertex_layout_plan* layout, int fixed)
{
    const u32 mask = fixed ? 0xFFFFu : g.vp_active_input_mask;
    rsx_vertex_layout_plan_init(layout, mask);
}

/* What a draw runs before a title has loaded programs of its own.
 *
 * The reference engine has no fallback and drops such a draw, because a title
 * always has both programs resident by the time it draws anything. A general
 * toolkit does not get to assume that: the host harness's fixed-function modes
 * are exactly this case, and so is the first frame of a title that clears and
 * flips before its first SET_TRANSFORM_PROGRAM. It is written in the same HLSL
 * shape the decompilers emit -- ATTRn inputs, the COLOR0/TEXCOORD varyings, the
 * VPConst block and the viewport epilogue -- so it goes through the one
 * pipeline_create the backend already implements rather than needing a second
 * entry point for a built-in shader.
 *
 * Vertex constant rows 0..3 are the transform when the guest programmed them
 * and identity when it did not: an all-zero matrix would collapse every vertex
 * onto the origin. */
static const char* const kEngFixedVS =
"struct VSInput {\n"
"    float4 a0:ATTR0;  float4 a1:ATTR1;  float4 a2:ATTR2;  float4 a3:ATTR3;\n"
"    float4 a4:ATTR4;  float4 a5:ATTR5;  float4 a6:ATTR6;  float4 a7:ATTR7;\n"
"    float4 a8:ATTR8;  float4 a9:ATTR9;  float4 a10:ATTR10; float4 a11:ATTR11;\n"
"    float4 a12:ATTR12; float4 a13:ATTR13; float4 a14:ATTR14; float4 a15:ATTR15;\n"
"};\n"
"struct VSOutput {\n"
"    float4 pos:SV_Position; float4 col0:COLOR0; float4 col1:COLOR1;\n"
"    float4 fog:FOG;\n"
"    float4 t0:TEXCOORD0; float4 t1:TEXCOORD1; float4 t2:TEXCOORD2; float4 t3:TEXCOORD3;\n"
"    float4 t4:TEXCOORD4; float4 t5:TEXCOORD5; float4 t6:TEXCOORD6; float4 t7:TEXCOORD7;\n"
"    float4 t8:TEXCOORD8; float4 t9:TEXCOORD9;\n"
"};\n"
"cbuffer VPConst : register(b0) {\n"
"    float4 vp_c[512];\n"
"    float4 vp_posscale;\n"
"    float4 vp_posoffset;\n"
"};\n"
"VSOutput main(VSInput input) {\n"
"    float4 _p = float4(dot(vp_c[0], input.a0), dot(vp_c[1], input.a0),\n"
"                       dot(vp_c[2], input.a0), dot(vp_c[3], input.a0));\n"
"    float _m = dot(abs(vp_c[0]), 1.0) + dot(abs(vp_c[1]), 1.0)\n"
"             + dot(abs(vp_c[2]), 1.0) + dot(abs(vp_c[3]), 1.0);\n"
"    if (_m == 0.0) _p = input.a0;\n"
"    VSOutput Out;\n"
"    Out.pos = float4(_p.xyz * vp_posscale.xyz + _p.w * vp_posoffset.xyz, _p.w);\n"
"    Out.col0 = input.a3; Out.col1 = float4(0,0,0,1); Out.fog = (float4)0;\n"
"    Out.t0 = input.a8; Out.t1 = (float4)0; Out.t2 = (float4)0; Out.t3 = (float4)0;\n"
"    Out.t4 = (float4)0; Out.t5 = (float4)0; Out.t6 = (float4)0; Out.t7 = (float4)0;\n"
"    Out.t8 = (float4)0; Out.t9 = (float4)0;\n"
"    return Out;\n"
"}\n";

static const char* const kEngFixedPS =
"struct PSInput {\n"
"    float4 position : SV_POSITION; float4 col0 : COLOR0; float4 col1 : COLOR1;\n"
"    float4 fog : FOG;\n"
"    float4 tc0:TEXCOORD0; float4 tc1:TEXCOORD1; float4 tc2:TEXCOORD2; float4 tc3:TEXCOORD3;\n"
"    float4 tc4:TEXCOORD4; float4 tc5:TEXCOORD5; float4 tc6:TEXCOORD6; float4 tc7:TEXCOORD7;\n"
"};\n"
"float4 main(PSInput input) : SV_TARGET { return input.col0; }\n";

/* The texture units a translated pixel program samples. Every sampling call
 * the decompiler emits names its unit's sampler, rsx_samp[N], whatever the
 * texture's own spelling (rsx_tex[N] or, with a cube unit, rsx_texN); the
 * declaration's rsx_samp[16] is out of range and so not counted. */
static u32 eng_sampled_units(const char* ps)
{
    u32 mask = 0;
    for (const char* q = ps; (q = strstr(q, "rsx_samp[")) != NULL; q += 9) {
        const unsigned long u = strtoul(q + 9, NULL, 10);
        if (u < RSX_BE_MAX_TEXTURES) mask |= 1u << u;
    }
    return mask;
}

/* The pipeline for this draw, built once per distinct key. A negative result
 * is cached too (handle 0), so a program pair that will not translate is not
 * retried on every draw of every frame. `out_tex_used` gets the units the
 * pixel program samples: all of them for the built-in pair, which keeps
 * every enabled unit bound as before. */
/* Up to 16 comma-separated hex hashes from an environment variable. */
static u32 eng_parse_hash_list(const char* name, u64 out[16])
{
    const char* e = getenv(name);
    u32 n = 0;
    while (e && *e && n < 16) {
        char* end;
        const u64 v = strtoull(e, &end, 16);
        if (end == e) break;
        if (v) out[n++] = v;
        if (*end != ',') break;
        e = end + 1;
    }
    return n;
}

/* The per-draw fragment-program debug knobs; nonzero drops the draw.
 *
 * RSX_ENGINE_SKIP_FP=<hex>[,<hex>...] drops every draw through those
 * fragment programs: which pass paints a wrong smear, halo or black band is
 * found by removing passes one at a time.
 *
 * RSX_ENGINE_REGDUMP_FP=<hex>[,<hex>...] prints the non-zero words of the
 * whole RSX register file at the first draw through each of those programs,
 * so the state of a broken pass can be diffed register by register against a
 * working one -- which state it sets that the engine does not honour. */
static int eng_debug_fp(u64 fp_hash, u32 pipeline)
{
    static int init;
    static u64 skip[16], dump[16];
    static u32 n_skip, n_dump, dumped;
    if (!init) {
        init = 1;
        n_skip = eng_parse_hash_list("RSX_ENGINE_SKIP_FP", skip);
        n_dump = eng_parse_hash_list("RSX_ENGINE_REGDUMP_FP", dump);
    }
    for (u32 i = 0; i < n_dump; i++) {
        if (dump[i] != fp_hash || (dumped & (1u << i))) continue;
        dumped |= 1u << i;
        fprintf(stderr, "[rsx regdump] fp %016llx pipe %u frame %u begin\n",
                (unsigned long long)fp_hash, pipeline, g.frames);
        for (u32 r = 0; r < RSX_DSP_NUM_REGS; r++)
            if (g.rsx.regs[r])
                fprintf(stderr, "[rsx regdump] 0x%04X = 0x%08X\n", r * 4u, g.rsx.regs[r]);
        fprintf(stderr, "[rsx regdump] fp %016llx end\n", (unsigned long long)fp_hash);
    }
    for (u32 i = 0; i < n_skip; i++)
        if (skip[i] == fp_hash) return 1;
    return 0;
}

/* User clip planes. NV4097_SET_USER_CLIP_PLANE_CONTROL (0x1478) holds one
 * 4-bit op per plane (bits 0..23, planes 0..5): 0 disabled, 1 ENABLE_LT, 2
 * ENABLE_GE. The vertex program writes the six distances into o[5].yzw and
 * o[6].yzw (o[5].x is fog, o[6].x the point size). As RPCS3 does
 * (fill_user_clip_data + the VP reg_table): GE keeps d >= 0 (factor +1), LT
 * keeps d <= 0 (factor -1), a disabled plane never clips. A planar
 * reflection clips its mirrored scene at the mirror plane this way; ignored,
 * everything behind the plane was drawn into the reflection.
 * Returns the op per plane, two bits each (0 = no plane enabled), the form
 * rsx_vp_apply_user_clip takes. PS3RECOMP_ENG_USER_CLIP=0 ignores the
 * register (the old behaviour). */
static u32 eng_user_clip_key(void)
{
    static int on = -1;
    if (on < 0) { const char* e = getenv("PS3RECOMP_ENG_USER_CLIP"); on = e ? atoi(e) : 1; }
    if (!on) return 0;
    const u32 ctl = rsx_dsp_reg(&g.rsx, 0x1478u);
    u32 key = 0;
    for (u32 p = 0; p < 6; p++) {
        const u32 op = (ctl >> (p * 4u)) & 0xFu;
        if (op == 1u || op == 2u) key |= op << (p * 2u);
    }
    return key;
}

/* A guest fragment program's name for the debug knobs: its structural hash
 * (inline constants excluded) seeded with the FNV offset basis, the value
 * RSX_FP_DEBUG matches in the decompiler. Unlike a backend pipeline handle it
 * does not depend on the order programs are first drawn in, so a program
 * found in one run is named the same in the next. 0 for the built-in one. */
static u64 eng_fp_debug_hash(const u8* fp_uc, u32 fp_size)
{
    return fp_uc && fp_size
        ? rsx_fp_structural_hash(fp_uc, fp_size, 1469598103934665603ull) : 0;
}

static u32 eng_fp_program_bytes(const u8* ucode, u32 max_bytes)
{
    u32 off = 0;
    while (off + 16u <= max_bytes) {
        const u32 w0 = rsx_fp_read_word(ucode + off + 0);
        const u32 w1 = rsx_fp_read_word(ucode + off + 4);
        const u32 w2 = rsx_fp_read_word(ucode + off + 8);
        const u32 w3 = rsx_fp_read_word(ucode + off + 12);
        off += 16u;
        if ((w1 & 3u) == 2u || (w2 & 3u) == 2u || (w3 & 3u) == 2u) {
            if (off + 16u <= max_bytes) off += 16u;
        }
        if (w0 & 1u) return off;
    }
    return 0u;
}

static eng_fp_meta_entry* eng_fp_meta_get(const u8* fp_uc, u32 fp_size)
{
    if (!fp_uc || fp_size < 16u) return NULL;
    const u32 set = (u32)(((uintptr_t)fp_uc >> 4) ^ ((uintptr_t)fp_uc >> 12)) & (ENG_FP_META_SETS - 1u);
    eng_fp_meta_entry* base = &s_fp_meta[set * ENG_FP_META_WAYS];
    eng_fp_meta_entry* e = NULL;
    for (u32 w = 0; w < ENG_FP_META_WAYS; w++) {
        if (base[w].uc == fp_uc) {
            if (base[w].actual_bytes && base[w].actual_bytes <= fp_size &&
                eng_fast_hash64(fp_uc, base[w].actual_bytes) == base[w].raw_hash) {
                base[w].last_use = g.frames;
                return &base[w];
            }
            e = &base[w];
            break;
        }
    }
    if (!e) {
        if (!base[0].actual_bytes) e = &base[0];
        else if (!base[1].actual_bytes) e = &base[1];
        else e = (base[0].last_use <= base[1].last_use) ? &base[0] : &base[1];
    }
    const u32 ab = eng_fp_program_bytes(fp_uc, fp_size);
    if (!ab) return NULL;
    static const u8 k_all_ones[RSX_DSP_NUM_TEXTURES] = {
        1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1
    };
    memset(e, 0, sizeof *e);
    e->uc = fp_uc;
    e->actual_bytes = ab;
    e->raw_hash = eng_fast_hash64(fp_uc, ab);
    e->struct_hash = rsx_fp_structural_hash(fp_uc, ab, 1469598103934665603ull);
    e->sampled_units = rsx_fp_texture_units(fp_uc, ab);
    e->gamma_eligible = rsx_fp_texture_gamma_units(fp_uc, ab, k_all_ones);
    e->expand_eligible = rsx_fp_texture_expand_units(fp_uc, ab, k_all_ones);
    e->last_use = g.frames;
    g.fp_constants.count = 0;
    const int nc = rsx_fp_collect_constants(fp_uc, ab, &g.fp_constants);
    e->const_ok = nc >= 0;
    e->const_count = nc >= 0 ? (u32)nc : 0u;
    if (e->const_ok && e->const_count <= 64u && e->const_count > 0u)
        memcpy(e->const_values, g.fp_constants.values, (size_t)e->const_count * 16u);
    return e;
}

static u32 eng_pipeline_get(const rsx_vertex_layout_plan* layout,
                            const rsx_be_render_state* rs,
                            rsx_be_format rt_fmt, u32 rt_count,
                            int fixed, const u8* vp_uc, u32 vp_instrs,
                            const u8* fp_uc, u32 fp_size,
                            eng_fp_meta_entry* fp_meta,
                            int* out_fixed, u32* out_tex_used, u64* out_fp_hash)
{
    *out_fixed = 1;
    *out_tex_used = 0;
    *out_fp_hash = 0;

    const u32 fp_ctrl  = rsx_dsp_shader_control(&g.rsx);
    const u32 srgb_output = !fixed && rsx_fp_srgb_output_enabled(
        rsx_dsp_reg(&g.rsx, 0x1FECu), fp_ctrl,
        rsx_dsp_reg(&g.rsx, 0x0208u) & 0x1Fu);
    if (fixed) fp_meta = NULL;
    else if (!fp_meta) fp_meta = eng_fp_meta_get(fp_uc, fp_size);
    const u32 sampled_units = fixed ? 0 : (fp_meta ? fp_meta->sampled_units : rsx_fp_texture_units(fp_uc, fp_size));
    /* Mask cube/volume/vtex masks by units the active FP/VP actually samples:
     * stale cubemap/3D/vtex bindings left on unused RSX texture units must not
     * create duplicate shader translations or Metal PSOs (~70% reduction). */
    const u32 cube_mask = eng_cube_mask() & (fixed ? 0xFFFFu : sampled_units);
    const u32 vol_mask  = eng_volume_mask() & (fixed ? 0xFFFFu : sampled_units);
    const u32 vtex_mask = eng_vtex_mask() & (fixed ? 0xFu : g.vp_active_vtex_used);
    /* BRB/CLB outcomes are baked into the program: the branch bits are
     * identity only for a program that tests them. */
    int vp_branch_bits_used = 0;
    u64 vp_key_after = 1469598103934665603ull;
    if (!fixed) {
        vp_key_after = g.vp_active_hash;
        vp_branch_bits_used = g.vp_active_branch_used;
    }
    const u32 vp_branch_bits = vp_branch_bits_used ? rsx_dsp_reg(&g.rsx, 0x1FF8u) : 0;
    const u32 ucp = fixed ? 0 : eng_user_clip_key();

    rsx_fp_shadow_desc shadow[RSX_DSP_NUM_TEXTURES] = {{0}};
    u32 shadow_mask = 0;
    for (u32 u = 0; u < RSX_DSP_NUM_TEXTURES; u++) {
        if (!(sampled_units & (1u << u))) continue;
        rsx_dsp_texture t;
        eng_get_texture(u, &t);
        rsx_fp_shadow_desc_from_texture(&shadow[u], t.format, t.dimension,
            t.cubemap, t.mipmaps, t.filter, t.wrap, t.control0);
        if (shadow[u].enabled) shadow_mask |= 1u << u;
    }
    u8 gamma_masks[RSX_DSP_NUM_TEXTURES] = {0};
    u32 gamma_nz = 0;
    const u32 gamma_check = fp_meta ? fp_meta->gamma_eligible : 0xFFFFu;
    if (!fixed && gamma_check) for (u32 u = 0; u < RSX_DSP_NUM_TEXTURES; ++u) {
        if (!(gamma_check & (1u << u))) continue;
        rsx_dsp_texture t; eng_get_texture(u, &t);
        if (t.enabled) {
            gamma_masks[u] = rsx_texture_gamma_mask(t.format, t.remap, t.filter, t.wrap);
            if (gamma_masks[u]) gamma_nz |= 1u << u;
        }
    }
    const u32 gamma_units = fixed ? 0 : (fp_meta ? gamma_nz : rsx_fp_texture_gamma_units(fp_uc, fp_size, gamma_masks));
    if (!fp_meta) {
        for (u32 u = 0; u < RSX_DSP_NUM_TEXTURES; ++u)
            if (!(gamma_units & (1u << u))) gamma_masks[u] = 0;
    }
    /* Texture sign expansion: SET_TEXTURE_ADDRESS's UNSIGNED_REMAP_BIASED
     * asks that every fetch come back re-centred to -1..1. Same rule as
     * gamma: only units the program samples count. */
    u8 expand_masks[RSX_DSP_NUM_TEXTURES] = {0};
    u32 expand_nz = 0;
    const u32 expand_check = fp_meta ? fp_meta->expand_eligible : 0xFFFFu;
    if (!fixed && expand_check) for (u32 u = 0; u < RSX_DSP_NUM_TEXTURES; ++u) {
        if (!(expand_check & (1u << u))) continue;
        rsx_dsp_texture t; eng_get_texture(u, &t);
        if (t.enabled) {
            expand_masks[u] = rsx_texture_expand_mask(t.format, t.remap, t.filter, t.wrap);
            if (expand_masks[u]) expand_nz |= 1u << u;
        }
    }
    const u32 expand_units = fixed ? 0 : (fp_meta ? expand_nz : rsx_fp_texture_expand_units(fp_uc, fp_size, expand_masks));
    if (!fp_meta) {
        for (u32 u = 0; u < RSX_DSP_NUM_TEXTURES; ++u)
            if (!(expand_units & (1u << u))) expand_masks[u] = 0;
    }

    u32 unnorm_dim[RSX_DSP_NUM_TEXTURES][3];
    /* Shadow helpers normalize against the bound resource themselves. Only
     * sampled ordinary UN units need baked dimensions or cache identity. */
    const u32 unnorm_mask = eng_unnorm_units(unnorm_dim) &
        (fixed ? 0xFFFFu : sampled_units) & ~shadow_mask;
    for (u32 u = 0; u < RSX_DSP_NUM_TEXTURES; u++)
        if (!(unnorm_mask & (1u << u)))
            unnorm_dim[u][0] = unnorm_dim[u][1] = unnorm_dim[u][2] = 0;

    g.fp_constants.count = 0;
    if (!fixed) {
        if (fp_meta) {
            if (!fp_meta->const_ok) return 0;
            if (fp_meta->const_count <= 64u) {
                g.fp_constants.count = fp_meta->const_count;
                if (fp_meta->const_count)
                    memcpy(g.fp_constants.values, fp_meta->const_values,
                           (size_t)fp_meta->const_count * 16u);
            } else if (rsx_fp_collect_constants(fp_uc, fp_meta->actual_bytes, &g.fp_constants) < 0) {
                return 0;
            }
        } else if (rsx_fp_collect_constants(fp_uc, fp_size, &g.fp_constants) < 0) {
            return 0;
        }
    }

    /* An antialiased target is held at its sample grid; WPOS must still count
     * pixels (rsx_fp_apply_wpos_grid). */
    rsx_dsp_surface sf;
    rsx_dsp_get_surface(&g.rsx, &sf);
    const u32 wpos_grid[2] = { sf.aa_sx ? sf.aa_sx : 1u, sf.aa_sy ? sf.aa_sy : 1u };
    const int wpos_scaled = !fixed && (wpos_grid[0] > 1u || wpos_grid[1] > 1u);

    /* Identity: the vertex program's own bytes, the fragment program's
     * STRUCTURE (its inline constants are hoisted into the buffered block, so
     * a constant change must not be a new pipeline), the export-width bit of
     * SHADER_CONTROL, the cube and vertex-texture masks, the input layout,
     * and the structural render state. */
    u64 key = 1469598103934665603ull;
    if (fixed) {
        static const u32 fixed_tag = 0x4E464958u;   /* "XIFN" */
        key = eng_fnv1a(&fixed_tag, sizeof fixed_tag, key);
    } else {
        key = vp_key_after;
        if (vp_branch_bits_used) key = eng_fnv1a(&vp_branch_bits, sizeof vp_branch_bits, key);
        if (fp_meta) {
            if (!fp_meta->struct_hash) return 0;
            key = eng_fnv1a(&fp_meta->struct_hash, sizeof fp_meta->struct_hash, key);
        } else {
            const u64 fsh = rsx_fp_structural_hash(fp_uc, fp_size, 1469598103934665603ull);
            if (!fsh) return 0;
            key = eng_fnv1a(&fsh, sizeof fsh, key);
        }
        const u32 fp_ctrl_key = fp_ctrl & 0x4Eu; /* colour width and fragment depth export */
        key = eng_fnv1a(&fp_ctrl_key, sizeof fp_ctrl_key, key);
        if (srgb_output) key = eng_fnv1a(&srgb_output, sizeof srgb_output, key);
        if (gamma_units) key = eng_fnv1a(gamma_masks, sizeof gamma_masks, key);
        if (expand_units) key = eng_fnv1a(expand_masks, sizeof expand_masks, key);
        key = eng_fnv1a(&cube_mask, sizeof cube_mask, key);
        if (vol_mask) key = eng_fnv1a(&vol_mask, sizeof vol_mask, key);
        if (shadow_mask) {
            key = eng_fnv1a(&shadow_mask, sizeof shadow_mask, key);
            key = eng_fnv1a(shadow, sizeof shadow, key);
        }
        key = eng_fnv1a(&vtex_mask, sizeof vtex_mask, key);
        if (ucp) key = eng_fnv1a(&ucp, sizeof ucp, key);
        key = eng_fnv1a(&unnorm_mask, sizeof unnorm_mask, key);
        if (unnorm_mask) key = eng_fnv1a(unnorm_dim, sizeof unnorm_dim, key);
        if (wpos_scaled) key = eng_fnv1a(wpos_grid, sizeof wpos_grid, key);
    }
    key = eng_fnv1a(&layout->mask, sizeof layout->mask, key);
    key = eng_fnv1a(&layout->stride, sizeof layout->stride, key);
    key = eng_fnv1a(&rt_fmt, sizeof rt_fmt, key);
    /* How many colour attachments the pass will have is pipeline identity:
     * a host API matches the two against each other. */
    key = eng_fnv1a(&rt_count, sizeof rt_count, key);
    key = rsx_draw_engine_hash_render_state(rs, key);

    u32 slot = eng_pipeline_slot(key);
    for (; g.pipeline_index[slot]; slot = (slot + 1u) & (ENG_PIPELINE_INDEX - 1u)) {
        const eng_pipeline* p = &g.pipelines[g.pipeline_index[slot] - 1u];
        if (p->key == key) {
            *out_fixed = p->fixed;
            *out_tex_used = p->tex_used;
            *out_fp_hash = p->fp_hash;
            return p->handle;
        }
    }
    if (g.n_pipelines >= ENG_MAX_PIPELINES) {
        static u32 logs = 0;
        if (PS3_LOG_FIRST(logs, 1))
            fprintf(stderr, "[rsx engine] pipeline table full (%u): new programs are dropped\n",
                    (u32)ENG_MAX_PIPELINES);
        return 0;
    }

    u32 handle = 0;
    int vi = 1, fi = 1;
    u32 nconst = 0;
    if (fixed) {
        snprintf(s_vs_hlsl, sizeof s_vs_hlsl, "%s", kEngFixedVS);
        snprintf(s_ps_hlsl, sizeof s_ps_hlsl, "%s", kEngFixedPS);
    } else {
        rsx_vp_set_branch_bits(vp_branch_bits);
        vi = rsx_vp_decompile_compact_ex(vp_uc, vp_instrs * 16u, vtex_mask,
                                         layout->mask, s_vs_hlsl,
                                         sizeof s_vs_hlsl);
        if (vi > 0 && ucp && rsx_vp_apply_user_clip(s_vs_hlsl, sizeof s_vs_hlsl, ucp) < 0) {
            vi = -1;
            static u32 said;
            if (PS3_LOG_FIRST(said, 8))
                fprintf(stderr, "[rsx engine] user clip planes 0x%06X: vertex program text not in the"
                                " decompiler's form, draw skipped\n", rsx_dsp_reg(&g.rsx, 0x1478u));
        }
        fi = rsx_fp_decompile_buffered_shadow_color_expand_vol_ex(fp_uc, fp_size, fp_ctrl, cube_mask, vol_mask,
                shadow_mask ? shadow : NULL, gamma_masks, expand_units ? expand_masks : NULL,
                s_ps_hlsl, sizeof s_ps_hlsl, &nconst);
        if (fi > 0 && nconst != g.fp_constants.count) fi = -1;
        if (fi > 0 && wpos_scaled &&
            rsx_fp_apply_wpos_grid(s_ps_hlsl, sizeof s_ps_hlsl, wpos_grid[0], wpos_grid[1]) < 0)
            fi = -1;
        if (fi > 0 && rsx_fp_apply_unnorm_scale(s_ps_hlsl, sizeof s_ps_hlsl, unnorm_mask,
                                                (const u32 (*)[3])unnorm_dim, cube_mask,
                                                vol_mask) < 0)
            fi = -1;
        if (fi > 0 && srgb_output &&
            rsx_fp_apply_srgb_output(s_ps_hlsl, sizeof s_ps_hlsl) < 0)
            fi = -1;
        if (fi > 0 && rs->alpha_test_enable &&
            rsx_fp_apply_alpha_test_buffered(s_ps_hlsl, sizeof s_ps_hlsl,
                                             rs->alpha_func) < 0)
            fi = -1;
        /* Alpha to coverage: every engine target holds one sample per host
         * pixel (an antialiased one at its sample grid), so the coverage is
         * made in the program (rsx_fp_apply_alpha_to_coverage). */
        if (fi > 0 && rs->alpha_to_coverage &&
            rsx_fp_apply_alpha_to_coverage(s_ps_hlsl, sizeof s_ps_hlsl) < 0) {
            static u32 logs = 0;
            if (PS3_LOG_FIRST(logs, 8))
                fprintf(stderr, "[rsx engine] alpha to coverage: program text not in the"
                                " decompiler's form, draw dropped\n");
            fi = -1;
        }
        /* Alpha to one (bit 8, D92): the alpha the coverage step read is then
         * written as 1 in every colour output, as the host APIs' alpha-to-one
         * state does after the coverage (GL's SAMPLE_ALPHA_TO_ONE, Metal's
         * alphaToOneEnabled); those take effect on multisample targets only,
         * and this applies it on single-sample ones too (decode above). */
        if (fi > 0 && rs->alpha_to_one &&
            rsx_fp_apply_alpha_to_one(s_ps_hlsl, sizeof s_ps_hlsl) < 0) {
            static u32 logs = 0;
            if (PS3_LOG_FIRST(logs, 8))
                fprintf(stderr, "[rsx engine] alpha to one: program text not in the"
                                " decompiler's form, draw dropped\n");
            fi = -1;
        }
    }
    if (vi > 0 && fi > 0)
        handle = g.be->pipeline_create(g.be->user, s_vs_hlsl, s_ps_hlsl, rs,
                                       layout, layout->stride, rt_fmt, rt_count);
    const u64 fp_hash = fixed ? 0 : eng_fp_debug_hash(fp_uc, fp_size);
    /* RSX_ENGINE_SHADER_DUMP=<existing dir>: each new pipeline's two programs
     * as <dir>/pipe<handle>.vs.hlsl and .ps.hlsl, the handle being the one
     * RSX_ENGINE_PASS_DUMP's index names, and a guest fragment program's own
     * ucode as .fp.bin with its address and debug hash (the value
     * RSX_FP_DEBUG, RSX_ENGINE_SKIP_FP and RSX_ENGINE_REGDUMP_FP take) in
     * .fp.txt. A failed pipeline is pipe0. */
    {
        const char* dir = getenv("RSX_ENGINE_SHADER_DUMP");
        if (dir && *dir) {
            char path[1024];
            FILE* f;
            snprintf(path, sizeof path, "%s/pipe%u.vs.hlsl", dir, handle);
            if ((f = fopen(path, "w"))) { fputs(s_vs_hlsl, f); fclose(f); }
            snprintf(path, sizeof path, "%s/pipe%u.ps.hlsl", dir, handle);
            if ((f = fopen(path, "w"))) { fputs(s_ps_hlsl, f); fclose(f); }
            if (!fixed && fp_uc && fp_size) {
                u32 fp_loc = 0;
                const u32 fp_off = rsx_dsp_fragment_program(&g.rsx, &fp_loc);
                snprintf(path, sizeof path, "%s/pipe%u.fp.bin", dir, handle);
                if ((f = fopen(path, "wb"))) { fwrite(fp_uc, 1, fp_size, f); fclose(f); }
                snprintf(path, sizeof path, "%s/pipe%u.fp.txt", dir, handle);
                if ((f = fopen(path, "w"))) {
                    fprintf(f, "location %u offset 0x%08X size %u ctrl 0x%08X\n"
                               "fp %016llx\n",
                            fp_loc, fp_off, fp_size, fp_ctrl,
                            (unsigned long long)fp_hash);
                    fclose(f);
                }
            }
        }
    }
    /* The first 32 pipelines, and (D93) the first 64 that fail on their own
     * count, so a failure late in a run is not hidden by the cap. */
    { static u32 logs = 0, fail_logs = 0;
      if (handle ? PS3_LOG_FIRST(logs, 32) : PS3_LOG_FIRST(fail_logs, 64))
        fprintf(stderr, "[rsx engine] pipeline %016llx: %s vp %d, fp %d,"
                        " %u constants, fp %016llx -> %s\n",
                (unsigned long long)key, fixed ? "built-in" : "guest",
                vi, fi, nconst, (unsigned long long)fp_hash,
                handle ? "ok" : "FAILED (draw dropped)"); }

    g.pipelines[g.n_pipelines].key = key;
    g.pipelines[g.n_pipelines].fp_hash = fp_hash;
    g.pipelines[g.n_pipelines].handle = handle;
    g.pipelines[g.n_pipelines].fixed = (u8)fixed;
    g.pipelines[g.n_pipelines].tex_used =
        (u16)(fixed ? 0xFFFFu : eng_sampled_units(s_ps_hlsl));
    *out_tex_used = g.pipelines[g.n_pipelines].tex_used;
    *out_fp_hash = fp_hash;
    g.pipeline_index[slot] = (u16)(g.n_pipelines + 1u);
    g.n_pipelines++;
    *out_fixed = fixed;
    return handle;
}

/* ---- draw accumulation --------------------------------------------------- */

static void dc_reset(void)
{
    dc.n_arr = dc.n_idx = dc.n_packets = 0;
    dc.n_refs = dc.n_source_refs = dc.n_verts = dc.n_cuts = 0;
    dc.refs_remapped = 0;
    dc.fetch_ok = 1;
    dc.inl = NULL;
    dc.inl_bytes = 0;
    dc.n_immediate = 0;
}

static int dc_push_ref(u32 vertex_id, u32 base_index)
{
    if (dc.n_refs >= dc.cap_refs) {
        const u32 next = dc.cap_refs ? dc.cap_refs * 2u : 4096u;
        rsx_vertex_ref* r = (rsx_vertex_ref*)realloc(dc.refs,
                                                     (size_t)next * sizeof(*r));
        if (!r) return 0;
        dc.refs = r;
        dc.cap_refs = next;
    }
    dc.refs[dc.n_refs].vertex_id = vertex_id;
    dc.refs[dc.n_refs].base_index = base_index;
    dc.n_refs++;
    return 1;
}

/* Room for `more` references past dc.n_refs, grown as dc_push_ref grows. */
static int dc_reserve_refs(u32 more)
{
    const u64 want = (u64)dc.n_refs + more;
    if (want <= dc.cap_refs) return 1;
    if (want > 0xFFFFFFFFull) return 0;
    u64 next = dc.cap_refs ? dc.cap_refs : 4096u;
    while (next < want) next *= 2u;
    if (next > 0xFFFFFFFFull) next = want;
    rsx_vertex_ref* r = (rsx_vertex_ref*)realloc(dc.refs, (size_t)next * sizeof(*r));
    if (!r) return 0;
    dc.refs = r;
    dc.cap_refs = (u32)next;
    return 1;
}

/* A run of big-endian indices appended as references in one pass: the
 * capacity is reserved up front and the loop works on locals, which the
 * per-index dc_push_ref (reloading dc after every store) could not. A
 * restart sentinel still cuts the strip where it stands. */
static int dc_push_index_run(const u8* run, u32 count, int is_u32, u32 base_index,
                             int restart_en, u32 restart_val)
{
    if (!dc_reserve_refs(count)) return 0;
    rsx_vertex_ref* out = dc.refs;
    u32 n = dc.n_refs;
    if (is_u32) {
        for (u32 i = 0; i < count; i++) {
            const u8* p = run + (size_t)i * 4u;
            const u32 index = ((u32)p[0] << 24) | ((u32)p[1] << 16) | ((u32)p[2] << 8) | p[3];
            if (restart_en && index == restart_val) {
                dc.n_refs = n;
                if (!rsx_restart_cut_push(&dc.cuts, &dc.n_cuts, &dc.cap_cuts, n)) return 0;
                continue;
            }
            out[n].vertex_id = index; out[n].base_index = base_index; n++;
        }
    } else if (!restart_en) {
        for (u32 i = 0; i < count; i++) {
            out[n + i].vertex_id = (u32)((run[2u * i] << 8) | run[2u * i + 1u]);
            out[n + i].base_index = base_index;
        }
        n += count;
    } else {
        for (u32 i = 0; i < count; i++) {
            const u32 index = (u32)((run[2u * i] << 8) | run[2u * i + 1u]);
            if (index == restart_val) {
                dc.n_refs = n;
                if (!rsx_restart_cut_push(&dc.cuts, &dc.n_cuts, &dc.cap_cuts, n)) return 0;
                continue;
            }
            out[n].vertex_id = index; out[n].base_index = base_index; n++;
        }
    }
    dc.n_refs = n;
    return 1;
}

static int dc_reserve_verts(u64 bytes)
{
    if (bytes <= dc.verts_cap) return 1;
    u64 next = dc.verts_cap ? dc.verts_cap : (1u << 20);
    while (next < bytes) next *= 2u;
    u8* v = (u8*)realloc(dc.verts, (size_t)next);
    if (!v) return 0;
    dc.verts = v;
    dc.verts_cap = next;
    return 1;
}

static int dc_reserve_indices(u32 count)
{
    if (count <= g.index_cap) return 1;
    u32 next = g.index_cap ? g.index_cap : 4096u;
    while (next < count) next *= 2u;
    u32* p = (u32*)realloc(g.indices, (size_t)next * sizeof(u32));
    if (!p) return 0;
    g.indices = p;
    g.index_cap = next;
    return 1;
}

/* The first fetch failures, with what was being read (D93): the index array,
 * or each enabled vertex attribute's raw SET_VERTEX_DATA_ARRAY_OFFSET (0x1680)
 * and FORMAT (0x1740) and whether the plan found its memory. */
static void dc_fetch_fail_note(const char* what, u32 loc, u32 offset, u32 first, u32 count)
{
    static u32 logs = 0;
    if (!PS3_LOG_FIRST(logs, 12)) return;
    fprintf(stderr, "[rsx engine] draw dropped, %s: loc %u offset 0x%08X first %u count %u |",
            what, loc, offset, first, count);
    for (u32 a = 0; a < 16 && !loc && !offset; a++) {
        const u32 fmt = rsx_dsp_reg(&g.rsx, 0x1740 + a * 4u);
        if (!((fmt >> 4) & 0xFu)) continue;   /* size 0: disabled */
        fprintf(stderr, " a%u off %08X fmt %08X%s", a, rsx_dsp_reg(&g.rsx, 0x1680 + a * 4u), fmt,
                dc.fetch_plan.attr[a].stable_base ? "" : " nobase");
    }
    fprintf(stderr, "\n");
}

typedef struct {
    const u8* run;
    u32 count;
    u32 min_v;
    u32 base_index;
    u32 span;
} dc_fast_u16_info;

static int dc_prepare_fast_u16_triangles(const rsx_vertex_layout_plan* layout,
                                         dc_fast_u16_info* out)
{
    if (dc.n_immediate || dc.n_arr || dc.n_idx != 1u || dc.inl_bytes) return 0;
    const u32 count = dc.idx[0].count;
    if (count < 3u) return 0;
    rsx_dsp_index_array ia;
    rsx_dsp_get_index_array(&g.rsx, &ia);
    if (ia.is_u32) return 0;
    const u32 ia_loc = ia.location ? RSX_LOCATION_MAIN : RSX_LOCATION_LOCAL;
    const u64 start = (u64)ia.offset + (u64)dc.idx[0].first * 2ull;
    const u64 bytes = (u64)count * 2ull;
    if (start > 0xFFFFFFFFull || bytes > 0xFFFFFFFFull || start + bytes > 0x100000000ull)
        return 0;
    const u8* run = eng_guest_ptr(NULL, ia_loc, (u32)start, (u32)bytes);
    if (!run) return 0;

    const int restart_en = rsx_dsp_restart_index_enabled(&g.rsx, 0);
    const u32 restart_val = restart_en ? (rsx_dsp_restart_index(&g.rsx) & 0xFFFFu) : 0x10000u;
    u32 min_v = 0xFFFFu, max_v = 0u;
    u32 i = 0;
#if defined(__aarch64__) || defined(__ARM_NEON)
    if (count >= 8u) {
        uint16x8_t vmin = vdupq_n_u16(0xFFFFu);
        uint16x8_t vmax = vdupq_n_u16(0u);
        if (!restart_en) {
            for (; i + 8u <= count; i += 8u) {
                const uint16x8_t v = vreinterpretq_u16_u8(vrev16q_u8(vld1q_u8(run + (size_t)i * 2u)));
                vmin = vminq_u16(vmin, v);
                vmax = vmaxq_u16(vmax, v);
            }
        } else {
            const uint16x8_t vrst = vdupq_n_u16((u16)restart_val);
            uint16x8_t any_rst = vdupq_n_u16(0u);
            for (; i + 8u <= count; i += 8u) {
                const uint16x8_t v = vreinterpretq_u16_u8(vrev16q_u8(vld1q_u8(run + (size_t)i * 2u)));
                any_rst = vorrq_u16(any_rst, vceqq_u16(v, vrst));
                vmin = vminq_u16(vmin, v);
                vmax = vmaxq_u16(vmax, v);
            }
            if (vmaxvq_u16(any_rst) != 0u) return 0;
        }
        min_v = vminvq_u16(vmin);
        max_v = vmaxvq_u16(vmax);
    }
#endif
    for (; i < count; i++) {
        const u32 idx = (u32)((run[2u * i] << 8) | run[2u * i + 1u]);
        if (restart_en && idx == restart_val) return 0;
        if (idx < min_v) min_v = idx;
        if (idx > max_v) max_v = idx;
    }
    const u32 span = (max_v - min_v) + 1u;
    const u32 base_index = rsx_dsp_vertex_data_base_index(&g.rsx);
    const u32 e0 = (min_v + base_index) & 0x000FFFFFu;
    if (span > 65536u || (u64)span * 5ull > (u64)count * 4ull ||
        (u64)e0 + (u64)(span - 1u) > 0x000FFFFFu)
        return 0;

    dc.layout = *layout;
    rsx_vertex_fetch_plan_init(&dc.fetch_plan, &g.rsx, layout, eng_guest_ptr, NULL);
    rsx_vertex_fetch_plan_set_inline(&dc.fetch_plan, &g.rsx, NULL, 0);
    rsx_vertex_fetch_plan_prepare_seq(&dc.fetch_plan, min_v, span, base_index);
    if (layout->slot_by_attr[0] >= 0) {
        const rsx_vertex_fetch_attr* a0 = &dc.fetch_plan.attr[0];
        if (a0->desc.type && a0->desc.size && !a0->stable_base) return 0;
    }
    dc.n_source_refs = count;
    dc.n_refs = span;
    dc.n_verts = span;
    dc.refs_remapped = 1;
    out->run = run;
    out->count = count;
    out->min_v = min_v;
    out->base_index = base_index;
    out->span = span;
    return 1;
}

static void dc_write_fast_u16_indices(const u8* run, u32 n_draw, u32 min_v, u32* dst)
{
    u32 i = 0;
#if defined(__aarch64__) || defined(__ARM_NEON)
    const uint16x8_t vmin = vdupq_n_u16((u16)min_v);
    for (; i + 8u <= n_draw; i += 8u) {
        const uint16x8_t v = vreinterpretq_u16_u8(vrev16q_u8(vld1q_u8(run + (size_t)i * 2u)));
        const uint16x8_t d = vsubq_u16(v, vmin);
        vst1q_u32(dst + i,      vmovl_u16(vget_low_u16(d)));
        vst1q_u32(dst + i + 4u, vmovl_u16(vget_high_u16(d)));
    }
#endif
    for (; i < n_draw; i++) {
        const u32 idx = (u32)((run[2u * i] << 8) | run[2u * i + 1u]);
        dst[i] = idx - min_v;
    }
}

/* Turn this group's batches into a reference list, recording a CUT rather
 * than fetching a phantom vertex wherever the restart sentinel appears, then
 * collapse repeated references and prepare the fetch plan. When defer_decode
 * is non-zero and ATTR0 is stable (or disabled), vertex decoding is deferred
 * so sink_end can decode straight into backend staging memory. */
static void dc_fetch_ex(const rsx_vertex_layout_plan* layout, int allow_remap,
                        int* out_deferred)
{
    if (out_deferred) *out_deferred = 0;
    if (dc.n_immediate) {
        dc.n_source_refs = dc.n_immediate;
        if (!dc_reserve_verts((u64)dc.n_immediate * layout->stride)) {
            dc.fetch_ok = 0;
            return;
        }
        for (u32 v = 0; v < dc.n_immediate; v++)
            for (u32 slot = 0; slot < layout->count; slot++)
                memcpy(dc.verts + (u64)v * layout->stride + slot * 16u,
                       dc.immediate[v][layout->attrs[slot]], 16u);
        dc.n_verts = dc.n_immediate;
        return;
    }
    for (u32 b = 0; b < dc.n_arr && dc.fetch_ok; b++)
        for (u32 i = 0; i < dc.arr[b].count && dc.fetch_ok; i++)
            if (!dc_push_ref(dc.arr[b].first + i, 0)) dc.fetch_ok = 0;

    if (dc.n_idx && dc.fetch_ok) {
        const u32 base_index = rsx_dsp_vertex_data_base_index(&g.rsx);
        rsx_dsp_index_array ia;
        rsx_dsp_get_index_array(&g.rsx, &ia);
        const u32 esz = ia.is_u32 ? 4u : 2u;
        const int restart_en = rsx_dsp_restart_index_enabled(&g.rsx, ia.is_u32);
        const u32 restart_val = rsx_dsp_restart_index(&g.rsx);
        /* The index array's location field is a DMA selector, not the
         * rsx_dsp location enum: 0 selects local memory. */
        const u32 ia_loc = ia.location ? RSX_LOCATION_MAIN : RSX_LOCATION_LOCAL;

        for (u32 b = 0; b < dc.n_idx && dc.fetch_ok; b++) {
            const u32 first = dc.idx[b].first, count = dc.idx[b].count;
            const u64 start = (u64)ia.offset + (u64)first * esz;
            const u64 bytes = (u64)count * esz;
            const u8* run = NULL;
            if (count && start <= 0xFFFFFFFFull && bytes <= 0xFFFFFFFFull &&
                start + bytes <= 0x100000000ull)
                run = eng_guest_ptr(NULL, ia_loc, (u32)start, (u32)bytes);
            if (run) {
                if (!dc_push_index_run(run, count, ia.is_u32, base_index, restart_en, restart_val))
                    dc.fetch_ok = 0;
                continue;
            }
            /* Not mapped as one run: read index by index, which usually
             * succeeds (an index array across a mapping boundary); only an
             * index that cannot be read drops the draw, and only that is
             * noted (batch 6 review M-2). */
            for (u32 i = 0; i < count && dc.fetch_ok; i++) {
                const u8* p = run ? run + (size_t)i * esz
                    : eng_guest_ptr(NULL, ia_loc, ia.offset + (first + i) * esz, esz);
                if (!p) {
                    dc_fetch_fail_note("index not mapped", ia_loc, ia.offset, first + i, count - i);
                    dc.fetch_ok = 0;
                    break;
                }
                const u32 index = ia.is_u32
                    ? (((u32)p[0] << 24) | ((u32)p[1] << 16) | ((u32)p[2] << 8) | p[3])
                    : (u32)((p[0] << 8) | p[1]);
                if (restart_en && index == restart_val) {
                    if (!rsx_restart_cut_push(&dc.cuts, &dc.n_cuts, &dc.cap_cuts,
                                              dc.n_refs))
                        dc.fetch_ok = 0;
                    continue;
                }
                if (!dc_push_ref(index, base_index)) dc.fetch_ok = 0;
            }
        }
    }
    if (!dc.fetch_ok) return;

    dc.n_source_refs = dc.n_refs;
    /* Only a topology this engine rebuilds through an index buffer may share
     * repeated references. A line strip or a point list is drawn in the order
     * it arrived, so collapsing duplicates would reorder it. */
    if (allow_remap && dc.n_refs > 1) {
        u32 unique = dc.n_refs;
        if (rsx_vertex_remap_build(&dc.ref_remap, dc.refs, dc.n_refs, &unique)) {
            dc.refs_remapped = unique < dc.n_refs;
            dc.n_refs = unique;
        }
    }

    dc.layout = *layout;
    rsx_vertex_fetch_plan_init(&dc.fetch_plan, &g.rsx, layout, eng_guest_ptr, NULL);
    rsx_vertex_fetch_plan_set_inline(&dc.fetch_plan, &g.rsx, dc.inl, dc.inl_bytes);
    rsx_vertex_fetch_plan_prepare(&dc.fetch_plan, dc.refs, dc.n_refs);
    if (out_deferred && layout->stride && dc.n_refs) {
        int a0_ok = 1;
        if (layout->slot_by_attr[0] >= 0) {
            const rsx_vertex_fetch_attr* a0 = &dc.fetch_plan.attr[0];
            if (a0->desc.type && a0->desc.size && !a0->stable_base) a0_ok = 0;
        }
        if (a0_ok) {
            dc.n_verts = dc.n_refs;
            *out_deferred = 1;
            return;
        }
    }
    if (!dc_reserve_verts((u64)dc.n_refs * layout->stride)) {
        dc.fetch_ok = 0;
        return;
    }
    if (!rsx_vertex_fetch_many(&dc.fetch_plan, dc.refs, dc.n_refs,
                               layout->stride ? dc.verts : NULL)) {
        dc_fetch_fail_note("vertex fetch", 0, 0, 0, dc.n_refs);
        dc.fetch_ok = 0;
        return;
    }
    dc.n_verts = dc.n_refs;
}

/* ---- sink ---------------------------------------------------------------- */

static void sink_begin(void* user, const rsx_dispatch* r, u32 prim)
{
    (void)user; (void)prim;
    dc_reset();
    dc.inline_dropped_at_begin = r->inline_dropped;
}

/* A malformed/unbounded group must not render a truncated primitive. */
#define ENG_MAX_IMMEDIATE_VERTICES 4096u
static void sink_immediate_vertex(void* user, const rsx_dispatch* r)
{
    (void)user;
    dc.n_packets++;
    if (!dc.fetch_ok) return;
    if (dc.n_immediate == ENG_MAX_IMMEDIATE_VERTICES) {
        dc.fetch_ok = 0;
        return;
    }
    if (dc.n_immediate == dc.cap_immediate) {
        const u32 next = dc.cap_immediate ? dc.cap_immediate * 2u : 64u;
        void* p = realloc(dc.immediate, (size_t)next * sizeof(*dc.immediate));
        if (!p) { dc.fetch_ok = 0; return; }
        dc.immediate = p;
        dc.cap_immediate = next;
    }
    for (u32 attr = 0; attr < RSX_DSP_NUM_VERTEX_ATTR; attr++) {
        float* value = dc.immediate[dc.n_immediate][attr];
        rsx_dsp_vertex_default(r, attr, value);
        /* The legacy default getter treats all-zero words as unwritten.
         * Direct and folded constants may explicitly set W/alpha to zero. */
        const u32 base = (0x1C00u + attr * 16u) >> 2;
        if (r->seen[base] || r->seen[base + 1] ||
            r->seen[base + 2] || r->seen[base + 3])
            memcpy(value, &r->regs[base], 16u);
    }
    dc.n_immediate++;
}

static void sink_draw_arrays(void* user, const rsx_dispatch* r, u32 first, u32 count)
{
    (void)user; (void)r;
    dc.n_packets++;
    if (!count) return;
    if (dc.n_arr > 0) {
        eng_batch* prev = &dc.arr[dc.n_arr - 1];
        if ((u64)prev->first + (u64)prev->count == (u64)first &&
            (u64)prev->count + (u64)count <= 0xFFFFFFFFull) {
            prev->count += count;
            return;
        }
    }
    if (dc.n_arr >= ENG_MAX_BATCHES) return;
    dc.arr[dc.n_arr].first = first;
    dc.arr[dc.n_arr].count = count;
    dc.n_arr++;
}

/* INLINE_ARRAY delivers one finished stream rather than a (first, count)
 * range; queue it as an ordinary consecutive batch and let the fetch plan
 * read the vertices out of it (rsx_vertex_fetch_plan_set_inline). */
static void sink_inline_array(void* user, const rsx_dispatch* r,
                              const u8* data, u32 bytes)
{
    (void)user;
    /* Record source presence even when its declaration or length is invalid,
     * so mixed immediate/inline groups cannot draw a partial prefix. */
    dc.inl = data;
    dc.inl_bytes = bytes;
    const u32 stride = rsx_vertex_inline_layout(r, NULL);
    if (!stride || bytes < stride) return;
    dc.n_packets++;
    if (dc.n_arr >= ENG_MAX_BATCHES) return;
    dc.arr[dc.n_arr].first = 0;
    dc.arr[dc.n_arr].count = bytes / stride;
    dc.n_arr++;
}

static void sink_draw_index(void* user, const rsx_dispatch* r, u32 first, u32 count)
{
    (void)user; (void)r;
    dc.n_packets++;
    if (!count) return;
    if (dc.n_idx > 0) {
        eng_batch* prev = &dc.idx[dc.n_idx - 1];
        if ((u64)prev->first + (u64)prev->count == (u64)first &&
            (u64)prev->count + (u64)count <= 0xFFFFFFFFull) {
            prev->count += count;
            return;
        }
    }
    if (dc.n_idx >= ENG_MAX_BATCHES) return;
    dc.idx[dc.n_idx].first = first;
    dc.idx[dc.n_idx].count = count;
    dc.n_idx++;
}

/* Which texture units this draw binds, and from where: a unit naming a
 * registered colour surface samples that live target rather than guest
 * memory (every post-process, shadow and reflection in a PS3 title is a
 * render-to-texture read back through a texture unit), a unit naming a
 * tracked zeta in DEPTH24_D8 samples its snapshot, and everything else is a
 * guest upload (rsx_live_draw.c:5986-6062). */
/* A direct copy is valid only for the entire matching physical sample
 * layout. Reinterpreted, swizzled, mipmapped and subrectangle aliases need a
 * different conversion and must not silently sample stale guest bytes. */
static int eng_color_feedback_compatible(const eng_surface* s,
                                          const rsx_dsp_texture* t,
                                          const rsx_dsp_surface* sf)
{
    const u32 base = t->format & 0x9fu;
    u32 bpp = 0, color = 0;
    switch (s->fmt) {
    case RSX_BE_FMT_R8G8B8A8:        if (base == 0x85u) { bpp = 4; color = 8; } break;
    case RSX_BE_FMT_R16G16B16A16F:   if (base == 0x9au) { bpp = 8; color = 11; } break;
    case RSX_BE_FMT_R32G32B32A32F:   if (base == 0x9bu) { bpp = 16; color = 12; } break;
    case RSX_BE_FMT_R32F:            if (base == 0x9cu) { bpp = 4; color = 13; } break;
    default: break;
    }
    if (!bpp || sf->color_format != color || sf->raster_type != 1 ||
        !(t->format & 0x20u) || t->dimension != 2 ||
        t->cubemap || t->mipmaps > 1 || t->depth > 1 ||
        t->width != s->w || t->height != s->h) return 0;
    const u64 row = (u64)s->w * bpp;
    const u64 sp = s->pitch ? s->pitch : row;
    const u64 tp = t->pitch ? t->pitch : row;
    return row && sp >= row && tp == sp;
}

/* A texture at a non-antialiased target's own address, with the same pitch
 * and a compatible format, that is smaller than the target: its texel (x, y)
 * is the target's pixel (x, y), so it reads the target's top-left w x h.
 * Gran Turismo 6 samples 362x22 and 234x71 rectangles of the 2048x2176 target
 * it is drawing into (and 1216x684 of its 1440x1080 display buffer). On an
 * antialiased target a texel is not a sample, so that stays rejected. */
static int eng_color_feedback_subrect(const eng_surface* s, const rsx_dsp_texture* t,
                                      const rsx_dsp_surface* sf)
{
    if (sf->aa_sx > 1 || sf->aa_sy > 1) return 0;
    if (!t->width || !t->height || t->width > s->w || t->height > s->h ||
        (t->width == s->w && t->height == s->h)) return 0;
    /* The layout is checked over the rectangle read, not the whole tracked
     * surface: a target is tracked at the largest extent any pass gave it, so
     * a 2048-wide RGBA8 surface at pitch 8192 later rendered as FP16 (1024
     * pixels a row at that pitch) is still 2048 wide here. Its texel (x, y)
     * is pixel (x, y) wherever the rectangle's rows fit the pitch, which is
     * what eng_color_feedback_compatible checks for a rectangle-sized view. */
    eng_surface rect = *s;
    rect.w = t->width; rect.h = t->height;
    return eng_color_feedback_compatible(&rect, t, sf);
}

/* The same test for a surface that is not a target of the draw: the
 * surface's own format and antialiasing stand in for the pass's. */
static int eng_sampled_subrect(const eng_surface* s, const rsx_dsp_texture* t)
{
    rsx_dsp_surface sf;
    memset(&sf, 0, sizeof sf);
    switch (s->fmt) {
    case RSX_BE_FMT_R8G8B8A8:      sf.color_format = 8;  break;
    case RSX_BE_FMT_R16G16B16A16F: sf.color_format = 11; break;
    case RSX_BE_FMT_R32G32B32A32F: sf.color_format = 12; break;
    case RSX_BE_FMT_R32F:          sf.color_format = 13; break;
    default: return 0;
    }
    sf.raster_type = 1;
    sf.aa_sx = s->aa_grid & 0xFFu;
    sf.aa_sy = s->aa_grid >> 8;
    return eng_color_feedback_subrect(s, t, &sf);
}

/* A linear mipmapped 2D texture at a colour surface's own address, at its
 * pitch and in a format it reads as is: where each level lies in the
 * surface. Every level of a linear texture is at the pitch register's pitch
 * (behaviour follows RPCS3's padded-row layout), so level k starts
 * sum(h_j, j < k) rows down, at column 0, max(w >> k, 1) x max(h >> k, 1).
 * Gran Turismo 6 renders its showroom floor's reflection into 512x256 of a
 * 512x512 target (pitch 2048) and its blurred levels below it (256x128 at row
 * 256, 128x64 at row 384, ...), then samples it as a 512x256 texture with ten
 * levels. Bound as the whole surface (S), normalised coordinates spread the
 * texture over all 512 rows, and the floor read the black right of each level
 * in a staircase. Fills rects[], returns the level count, or 0. */
static u32 eng_sampled_mips(const eng_surface* s, const rsx_dsp_texture* t,
                            u32 rects[RSX_MAX_TEXTURE_LEVELS][4])
{
    if (t->mipmaps <= 1 || t->offset != s->offset || !t->pitch || s->pitch != t->pitch)
        return 0;
    rsx_dsp_texture one = *t;
    one.mipmaps = 1;
    if (t->width > s->w || t->height > s->h) return 0;
    /* Level 0 must be a rectangle the surface holds at this format and pitch. */
    eng_surface probe = *s;
    probe.w = t->width; probe.h = t->height;
    rsx_dsp_surface sf;
    memset(&sf, 0, sizeof sf);
    switch (s->fmt) {
    case RSX_BE_FMT_R8G8B8A8:      sf.color_format = 8;  break;
    case RSX_BE_FMT_R16G16B16A16F: sf.color_format = 11; break;
    case RSX_BE_FMT_R32G32B32A32F: sf.color_format = 12; break;
    case RSX_BE_FMT_R32F:          sf.color_format = 13; break;
    default: return 0;
    }
    sf.raster_type = 1;
    if ((s->aa_grid & 0xFFu) > 1 || (s->aa_grid >> 8) > 1) return 0;
    if (!eng_color_feedback_compatible(&probe, &one, &sf)) return 0;
    u32 n = t->mipmaps < RSX_MAX_TEXTURE_LEVELS ? t->mipmaps : RSX_MAX_TEXTURE_LEVELS;
    u32 w = t->width, h = t->height, y = 0, k = 0;
    for (; k < n; k++) {
        if (y + h > s->h || w > s->w) return 0;
        rects[k][0] = 0; rects[k][1] = y; rects[k][2] = w; rects[k][3] = h;
        y += h;
        if (w == 1 && h == 1) { k++; break; }
        w = w > 1 ? w >> 1 : 1;
        h = h > 1 ? h >> 1 : 1;
    }
    return k;
}

/* The colour surface whose memory holds linear texture `t` at an offset past
 * its start, at the surface's pitch, in a format the texture reads as is, with
 * the texture's rows inside the surface: the slot, with the rectangle's
 * origin in pixels, or -1. The innermost (highest-addressed) surface wins. */
static int eng_surface_containing(const rsx_dsp_texture* t, u32* x, u32* y)
{
    if (!t->pitch || !(t->format & 0x20u) || t->dimension != 2 || t->cubemap ||
        t->mipmaps > 1 || t->depth > 1 || !t->width || !t->height) return -1;
    const u32 base = t->format & 0x9fu;
    int best = -1;
    for (u32 i = 0; i < g.n_surfaces; i++) {
        const eng_surface* s = &g.surfaces[i];
        if (!s->handle || s->location != t->location || t->offset <= s->offset ||
            s->pitch != t->pitch || s->aa_grid > 0x101u) continue;
        u32 bpp = 0;
        switch (s->fmt) {
        case RSX_BE_FMT_R8G8B8A8:        if (base == 0x85u) bpp = 4; break;
        case RSX_BE_FMT_R16G16B16A16F:   if (base == 0x9au) bpp = 8; break;
        case RSX_BE_FMT_R32G32B32A32F:   if (base == 0x9bu) bpp = 16; break;
        case RSX_BE_FMT_R32F:            if (base == 0x9cu) bpp = 4; break;
        default: break;
        }
        if (!bpp) continue;
        const u32 d = t->offset - s->offset, row = d / s->pitch, col = d % s->pitch;
        if (col % bpp || col + t->width * bpp > s->pitch || col / bpp + t->width > s->w ||
            row + t->height > s->h) continue;
        if (best >= 0 && (g.surfaces[best].offset > s->offset ||
                          (g.surfaces[best].offset == s->offset &&
                           g.surfaces[best].color_serial > s->color_serial))) continue;
        best = (int)i;
        *x = col / bpp;
        *y = row;
    }
    return best;
}

/* The six colour surfaces holding the faces of linear cube map `t`, one level,
 * at its pitch, each at least the texture's size and all of one size and a
 * format the texture reads as is: their slots in face order, 1; or 0. The
 * faces follow each other at rsx_texture_cube_face_stride. Gran Turismo 6
 * renders a 32x32 FP16 environment cube into six targets 0x4000 apart
 * (0x04AC0000...) and samples it in the drive's scene pass. */
static int eng_sampled_cube_faces(const rsx_dsp_texture* t, u32 slots[6])
{
    if (!t->cubemap || t->dimension != 2 || t->mipmaps > 1 || !(t->format & 0x20u) ||
        !t->width || t->width != t->height || !t->pitch) return 0;
    const u32 base = t->format & 0x9fu;
    const u32 stride = rsx_texture_cube_face_stride(t->format, t->width, t->height, 1u, t->pitch);
    if (!stride) return 0;
    for (u32 f = 0; f < 6; f++) {
        const u32 at = t->offset + f * stride;
        u32 found = ENG_INVALID;
        for (u32 i = 0; i < g.n_surfaces && found == ENG_INVALID; i++) {
            const eng_surface* s = &g.surfaces[i];
            if (!s->handle || s->location != t->location || s->offset != at ||
                s->pitch != t->pitch || s->aa_grid > 0x101u ||
                s->w < t->width || s->h < t->height) continue;
            int ok = 0;
            switch (s->fmt) {
            case RSX_BE_FMT_R8G8B8A8:      ok = base == 0x85u; break;
            case RSX_BE_FMT_R16G16B16A16F: ok = base == 0x9au; break;
            case RSX_BE_FMT_R32G32B32A32F: ok = base == 0x9bu; break;
            case RSX_BE_FMT_R32F:          ok = base == 0x9cu; break;
            default: break;
            }
            if (ok) found = i;
        }
        if (found == ENG_INVALID) return 0;
        if (f && (g.surfaces[found].w != g.surfaces[slots[0]].w ||
                  g.surfaces[found].h != g.surfaces[slots[0]].h ||
                  g.surfaces[found].fmt != g.surfaces[slots[0]].fmt)) return 0;
        slots[f] = found;
    }
    return 1;
}

static void pd_drop(const char* why);

/* How many frames after its last draw a colour surface still answers a read
 * of a rectangle inside it (eng_surface_containing): covers multi-frame
 * reflection cube and static showroom/track-side board update cadences. */
#define ENG_REGION_RECENT_FRAMES 120u

static u32 eng_color_feedback_failure(u32 unit, const eng_surface* s,
                                       const rsx_dsp_texture* t)
{
    static u32 logs;
    rsx_dsp_surface sf;
    rsx_dsp_get_surface(&g.rsx, &sf);
    {
        char why[256];
        snprintf(why, sizeof why, "colour feedback, unit %u: target %ux%u fmt%u pitch%u, "
                 "texture 0x%08X %ux%u fmt%02X pitch%u", unit, s->w, s->h, (u32)s->fmt, s->pitch,
                 t->offset, t->width, t->height, t->format, t->pitch);
        pd_drop(why);
    }
    if (PS3_LOG_FIRST(logs, 8))
        fprintf(stderr, "[rsx engine] rejected colour feedback unit %u: "
                "target %ux%u fmt%u pitch%u, texture %ux%u fmt%02X pitch%u "
                "dim%u levels%u cube%u color%u raster%u\n", unit, s->w, s->h, (u32)s->fmt,
                s->pitch, t->width, t->height, t->format, t->pitch,
                t->dimension, t->mipmaps, t->cubemap, sf.color_format, sf.raster_type);
    return ENG_INVALID;
}

/* Where sink_bind_textures took each unit's texture from, for the pass dump's
 * draws.txt: z a depth snapshot of a zeta read as depth, c a zeta's bytes
 * converted on the GPU (eng_zdepth_as_color), g a zeta stored to guest memory
 * and uploaded, r a copy of the current target's top-left rectangle, f a copy
 * of the whole current target, R a colour surface stored to guest memory and
 * reinterpreted, S a colour surface sampled directly, s a copy of a smaller
 * texture's top-left rectangle of another colour surface, i a copy of the
 * rectangle of a colour surface that holds the texture's address past its
 * start, C a cube map copied from six colour surfaces (0064), m a mipmapped
 * copy of a linear texture's levels inside a surface (0090), Z a depth
 * snapshot found by address alone, G guest memory. */
/* Tiny cached 1x1 constant textures for RSX CONTROL1 crossbars that output only
 * constant ZERO/ONE on all four channels (none reads from memory). */
typedef struct {
    u32 rem16;
    u8  cube;
    u8  is3d;
    u32 handle;
} eng_const_tex;
#define ENG_MAX_CONST_TEX 32u
static eng_const_tex s_const_tex[ENG_MAX_CONST_TEX];
static u32 s_const_tex_count;

static u32 eng_const_texture_slot(u32 rem16, int cube, int is3d)
{
    const u8 cb = (u8)(cube != 0);
    const u8 d3 = (u8)(is3d != 0 && !cb);
    for (u32 i = 0; i < s_const_tex_count; i++)
        if (s_const_tex[i].rem16 == rem16 && s_const_tex[i].cube == cb &&
            s_const_tex[i].is3d == d3)
            return s_const_tex[i].handle;
    if (s_const_tex_count >= ENG_MAX_CONST_TEX || !g.be) return 0;
    /* CONTROL1 channel order (LSB first): i=0 A, i=1 R, i=2 G, i=3 B. */
    const u8 px[4] = {
        (((rem16 >> 10) & 3u) == 1u) ? 0xFFu : 0x00u, /* R */
        (((rem16 >> 12) & 3u) == 1u) ? 0xFFu : 0x00u, /* G */
        (((rem16 >> 14) & 3u) == 1u) ? 0xFFu : 0x00u, /* B */
        (((rem16 >>  8) & 3u) == 1u) ? 0xFFu : 0x00u, /* A */
    };
    u32 handle = 0;
    if (d3) {
        if (!g.be->texture_create_3d || !g.be->texture_upload_3d) return 0;
        handle = g.be->texture_create_3d(g.be->user, RSX_BE_FMT_R8G8B8A8,
                                         1u, 1u, 1u, 1u, 0xAAE4u, RSX_TEX_FMT_A8R8G8B8);
        if (handle)
            g.be->texture_upload_3d(g.be->user, handle, 0u, 0u, 1u, 1u, px, 4u);
    } else {
        if (!g.be->texture_create || !g.be->texture_upload) return 0;
        const u32 faces = cb ? 6u : 1u;
        handle = g.be->texture_create(g.be->user, RSX_BE_FMT_R8G8B8A8,
                                      1u, 1u, 1u, faces, 0xAAE4u, RSX_TEX_FMT_A8R8G8B8);
        if (handle) {
            for (u32 f = 0; f < faces; f++)
                g.be->texture_upload(g.be->user, handle, f, 0u, 1u, 1u, px, 4u, 1u);
        }
    }
    if (!handle) return 0;
    s_const_tex[s_const_tex_count].rem16  = rem16;
    s_const_tex[s_const_tex_count].cube   = cb;
    s_const_tex[s_const_tex_count].is3d   = d3;
    s_const_tex[s_const_tex_count].handle = handle;
    s_const_tex_count++;
    return handle;
}

static char s_bind_src[RSX_BE_MAX_TEXTURES];
static u32 sink_bind_textures(const u32* target_slots, u32 n_targets,
                              u32 current_zslot, u32 tex_used,
                              u32 textures[RSX_BE_MAX_TEXTURES],
                              rsx_be_sampler_desc samplers[RSX_BE_MAX_TEXTURES])
{
    u32 mask = 0;
    u32 feedback[RSX_BE_MAX_COLOR_TARGETS] = {0};
    u32 rem_tex = tex_used & ((1u << RSX_BE_MAX_TEXTURES) - 1u);
    while (rem_tex) {
        const u32 u = (u32)__builtin_ctz(rem_tex);
        rem_tex &= rem_tex - 1u;
        rsx_dsp_texture t;
        eng_get_texture(u, &t);
        if (!t.enabled) continue;
        mask |= 1u << u;
        eng_decode_sampler(t.filter, t.wrap, t.control0, &samplers[u]);
        samplers[u].border = eng_border_class(t.format, t.border_color);

        /* Constant-remap textures (CONTROL1 bits [15:8]: every channel outputs
         * constant 0=ZERO or 1=ONE, none uses 2=REMAP) read no memory at all.
         * Never alias them against a live render target at offset 0 (which
         * dropped GT6's mirror ground draws every 4th frame on buffer 0 and
         * triggered hundreds of thousands of false display-buffer takes). */
        const u32 rem16 = t.remap & 0xFFFFu;
        if (rem16 != 0u && (((rem16 >> 8) & 0xAAu) == 0u)) {
            const u32 ctex = eng_const_texture_slot(rem16, (int)t.cubemap,
                                                    (t.dimension == 3 && !t.cubemap) ? 1 : 0);
            if (ctex) {
                textures[u] = ctex;
                s_bind_src[u] = 'K';
                continue;
            }
        }

        int sampled = -1, own = 0, surface_at = -1;
        /* DXT data is never a render target's output: no surface colour
         * format is block-compressed, so whatever a compressed texture names
         * came from memory. Matching it against a target at the same offset
         * found the current colour target and dropped the draw as an
         * incompatible feedback read (a 16x16 DXT1 texture over a 1280x720
         * target in Resistance: Fall of Man). Neither colour nor depth
         * surfaces are looked up for it. */
        const u32 base_fmt = t.format & RSX_TEX_FMT_BASE_MASK & ~(u32)RSX_TEX_FMT_UNNORM;
        const int compressed = base_fmt == RSX_TEX_FMT_DXT1 ||
                               base_fmt == RSX_TEX_FMT_DXT23 ||
                               base_fmt == RSX_TEX_FMT_DXT45;
        if (eng_watch_hit(t.offset, (u64)(t.pitch ? t.pitch : t.width * 4u) * t.height) &&
            eng_watch_new(3u, t.offset, t.format, (t.width << 16) | t.height)) {
            u32 cover = 0, zcover = 0;
            for (u32 i = 0; i < g.n_surfaces; i++)
                if (g.surfaces[i].handle && g.surfaces[i].location == t.location &&
                    t.offset >= g.surfaces[i].offset &&
                    t.offset < g.surfaces[i].offset + (g.surfaces[i].pitch ? g.surfaces[i].pitch : g.surfaces[i].w * 4u) * g.surfaces[i].h)
                    cover++;
            for (u32 i = 0; i < g.n_zdepths; i++)
                if (g.zdepths[i].location == t.location && t.offset >= g.zdepths[i].offset &&
                    t.offset < g.zdepths[i].offset + g.zdepths[i].w * 4u * g.zdepths[i].h) zcover++;
            const u8* gp = eng_guest_ptr(NULL, t.location, t.offset, 64u);
            u32 nz = 0; for (u32 k = 0; gp && k < 64u; k++) nz += gp[k] != 0;
            fprintf(stderr, "[rsx engine] watch: texture %u:0x%08X fmt 0x%02X %ux%u pitch %u mips %u at frame %u:"
                            " %u colour surface(s), %u depth target(s) cover it; first 64 guest bytes %u non-zero\n",
                    t.location, t.offset, t.format, t.width, t.height, t.pitch, t.mipmaps, g.frames,
                    cover, zcover, nz);
        }
        /* Of the colour surfaces at the address (one per format, D94), the
         * one this texture's format reads. A 1x1 swizzled (pitch=0) placeholder
         * texture never genuinely samples a multi-pixel linear render target
         * (e.g. display buffer 0 at offset 0). */
        u64 colour_serial = 0;
        u32 at = compressed ? ENG_INVALID
                            : eng_surface_for_texture(t.location, t.offset, t.format,
                                                      &colour_serial);
        if (at != ENG_INVALID && t.width == 1u && t.height == 1u &&
            !(t.format & 0x20u) && t.pitch == 0u &&
            g.surfaces[at].pitch > 0u && (g.surfaces[at].w > 1u || g.surfaces[at].h > 1u)) {
            at = ENG_INVALID;
            colour_serial = 0;
        }
        if (at != ENG_INVALID) {
            surface_at = (int)at;
            g.surfaces[at].last_use = g.frames;
            eng_take_overlaps(at);
            /* A current attachment requires an ordered immutable copy; it
             * cannot be sampled directly while the host pass writes it. */
            for (u32 k = 0; k < n_targets; k++) if (target_slots[k] == at) own = 1;
            if (!own) sampled = (int)at;
        }
        /* The depth at this address, when it was written after any colour
         * there: a depth-only pass names its zeta as a colour target too. */
        int zsrc = -1;
        for (u32 i = 0; i < g.n_zdepths && !compressed; i++) {
            const eng_zdepth* z = &g.zdepths[i];
            if (z->location != t.location || z->offset != t.offset || !z->depth_serial)
                continue;
            if (surface_at < 0 || z->depth_serial > colour_serial) {
                zsrc = (int)i;
                g.zdepths[i].last_use = g.frames;
            }
            break;
        }
        if (zsrc >= 0) {
            /* DEPTH24_D8 keeps the backend's own immutable snapshot even when
             * the same zeta is bound as the current depth attachment (e.g.
             * soft particles / depth-aware post-FX with depth writes off). */
            if (base_fmt == RSX_TEX_FMT_DEPTH24_D8) {
                const u32 snap = eng_zdepth_snapshot((u32)zsrc, t.width, t.height);
                if (snap) { textures[u] = snap; s_bind_src[u] = 'z'; continue; }
            }
            const u32 conv = eng_zdepth_as_color((u32)zsrc, &t);
            if (conv) { textures[u] = conv; s_bind_src[u] = 'c'; continue; }
            {
                static u32 zfb_logs = 0;
                const eng_zdepth* dz = &g.zdepths[zsrc];
                if (dz->guest_dirty && PS3_LOG_FIRST(zfb_logs, 8))
                    fprintf(stderr, "[rsx engine] depth_to_guest fallback: fmt=0x%02X base=0x%02X"
                                    " zfmt=%u %ux%u (used %ux%u) pitch=%u/%u mips=%u cube=%u dim=%u same_z=%d\n",
                            t.format, base_fmt, dz->zfmt, t.width, t.height, dz->used_w, dz->used_h,
                            t.pitch, dz->pitch, t.mipmaps, t.cubemap, t.dimension,
                            current_zslot == (u32)zsrc);
            }
            if (eng_zdepth_to_guest((u32)zsrc)) {
                textures[u] = eng_texture_slot(t.location, t.offset, t.format,
                                               t.width, t.height, t.mipmaps, t.pitch,
                                               (int)t.cubemap, t.remap & 0xFFFFu,
                                       (t.dimension == 3 && !t.cubemap) ? t.depth : 1u);
                s_bind_src[u] = 'g';
                continue;
            }
        }
        /* A border texture (FORMAT bit 3 clear) keeps its image one or four
         * texels in from its address (RSX_TEX_LAYOUT_BORDER), and a cube's
         * faces at the padded stride; the colour surface paths below read a
         * surface from its top-left and gather cube faces at the plain stride.
         * So, after the depth paths above (a depth texture keeps its own,
         * D115), it is decoded from guest memory with the border layout. A
         * linear one at or inside a colour surface drawn this frame or the
         * last and not yet stored first has that surface's rows under the
         * texture stored to guest memory (B); an older surface, or one that
         * was stored since, leaves guest memory as the source (G), as the
         * region read (i) does (D114, D115). */
        if (t.border_texels && !compressed && !(t.dimension == 3 && !t.cubemap)) {
            const u32 layout_fmt = t.format | RSX_TEX_LAYOUT_BORDER;
            int src = sampled;
            u32 rx = 0, ry = 0;
            if (src < 0 && !own) { src = eng_surface_containing(&t, &rx, &ry); }
            if (src >= 0) eng_take_overlaps((u32)src);
            g.reads_b++;
            if (src < 0) g.reads_b_plain++;
            /* Zero-stall GPU fast path: a single-level 2D linear border texture
             * inside a recent GPU colour surface starts one texel in from
             * (rx, ry), i.e. (rx + 1, ry + 1). Copy that sub-rectangle on the
             * GPU instead of stalling the pipeline for a CPU readback. */
            if (src >= 0 && (t.format & 0x20u) && !t.cubemap && t.dimension == 2 &&
                t.mipmaps <= 1 && t.depth <= 1 && g.be->color_snapshot_region) {
                eng_surface* bs = &g.surfaces[src];
                const u32 base = t.format & 0x9Fu;
                u32 fbpp = 0;
                switch (bs->fmt) {
                case RSX_BE_FMT_R8G8B8A8:      if (base == 0x85u) fbpp = 4; break;
                case RSX_BE_FMT_R16G16B16A16F: if (base == 0x9Au) fbpp = 8; break;
                case RSX_BE_FMT_R32G32B32A32F: if (base == 0x9Bu) fbpp = 16; break;
                case RSX_BE_FMT_R32F:          if (base == 0x9Cu) fbpp = 4; break;
                default: break;
                }
                if (bs->handle && fbpp && bs->pitch && bs->pitch == t.pitch &&
                    bs->pitch >= (t.width + 2u) * fbpp && bs->aa_grid <= 0x101u &&
                    bs->color_serial && g.frames - bs->write_frame <= ENG_REGION_RECENT_FRAMES &&
                    bs->guest_dirty &&
                    rx + 1u + t.width <= bs->w && ry + 1u + t.height <= bs->h) {
                    eng_take_guest_writes_for_read((u32)src);
                    const u32 copy = eng_snap_region_get(bs, rx + 1u, ry + 1u, t.width, t.height);
                    if (copy) {
                        g.reads_i++;
                        const u32 view = g.be->surface_view
                            ? g.be->surface_view(g.be->user, copy, t.remap & 0xFFFFu, t.format) : 0;
                        textures[u] = view ? view : copy;
                        s_bind_src[u] = 'i';
                        continue;
                    }
                }
            }
            /* Zero-stall GPU fast path for linear border cube maps (e.g. GT6's
             * 9-level 256x256 reflection cube rendered into one 258x3174 colour
             * surface): copy all 6*mips sub-rectangles on the GPU and cache per
             * color_serial, avoiding 3.3 MB GPU->CPU readback + CPU decode + re-upload. */
            if (src >= 0 && (t.format & 0x20u) && t.cubemap && t.dimension == 2 &&
                t.width && t.width == t.height && g.be->color_snapshot_cube_mips) {
                eng_surface* bs = &g.surfaces[src];
                const u32 base = t.format & 0x9Fu;
                u32 fbpp = 0;
                switch (bs->fmt) {
                case RSX_BE_FMT_R8G8B8A8:      if (base == 0x85u) fbpp = 4; break;
                case RSX_BE_FMT_R16G16B16A16F: if (base == 0x9Au) fbpp = 8; break;
                case RSX_BE_FMT_R32G32B32A32F: if (base == 0x9Bu) fbpp = 16; break;
                case RSX_BE_FMT_R32F:          if (base == 0x9Cu) fbpp = 4; break;
                default: break;
                }
                if (bs->handle && fbpp && bs->pitch && bs->pitch == t.pitch &&
                    bs->aa_grid <= 0x101u && bs->color_serial &&
                    g.frames - bs->write_frame <= ENG_REGION_RECENT_FRAMES && bs->guest_dirty) {
                    rsx_tex_level lv[RSX_MAX_TEXTURE_LEVELS];
                    const u32 n_mips = rsx_texture_mip_chain(layout_fmt, t.width, t.height,
                                                             t.mipmaps, t.pitch, lv);
                    if (n_mips >= 1u && n_mips <= RSX_MAX_TEXTURE_LEVELS) {
                        u32 copy = 0;
                        if (bs->border_cube && bs->border_cube_serial == bs->color_serial &&
                            bs->border_cube_off == t.offset && bs->border_cube_w == t.width &&
                            bs->border_cube_mips == n_mips && bs->border_cube_fmt == base) {
                            copy = bs->border_cube;
                        } else {
                            const u32 face_stride = rsx_texture_cube_face_stride(
                                layout_fmt, t.width, t.height, n_mips, t.pitch);
                            u32 rects[6u * RSX_MAX_TEXTURE_LEVELS][4];
                            int ok = face_stride > 0 && t.offset >= bs->offset;
                            const u32 rel0 = ok ? (t.offset - bs->offset) : 0u;
                            for (u32 f = 0; ok && f < 6u; f++) {
                                for (u32 m = 0; m < n_mips; m++) {
                                    if (lv[m].tl.row_bytes != bs->pitch || lv[m].tl.border != 1u) {
                                        ok = 0; break;
                                    }
                                    const u32 off = rel0 + f * face_stride + lv[m].offset;
                                    const u32 col = off % bs->pitch;
                                    if (col % fbpp != 0u) { ok = 0; break; }
                                    const u32 sx = col / fbpp + 1u;
                                    const u32 sy = off / bs->pitch + 1u;
                                    if (sx + lv[m].w > bs->w || sy + lv[m].h > bs->h) {
                                        ok = 0; break;
                                    }
                                    rects[f * n_mips + m][0] = sx;
                                    rects[f * n_mips + m][1] = sy;
                                    rects[f * n_mips + m][2] = lv[m].w;
                                    rects[f * n_mips + m][3] = lv[m].h;
                                }
                            }
                            if (ok) {
                                eng_take_guest_writes_for_read((u32)src);
                                copy = g.be->color_snapshot_cube_mips(
                                    g.be->user, bs->handle, n_mips,
                                    (const u32 (*)[4])rects, bs->w, bs->h);
                                if (copy) {
                                    if (bs->border_cube)
                                        g.be->texture_release(g.be->user, bs->border_cube);
                                    bs->border_cube = copy;
                                    bs->border_cube_serial = bs->color_serial;
                                    bs->border_cube_off = t.offset;
                                    bs->border_cube_w = t.width;
                                    bs->border_cube_mips = n_mips;
                                    bs->border_cube_fmt = base;
                                }
                            }
                        }
                        if (copy) {
                            g.reads_cube++;
                            const u32 view = g.be->surface_view
                                ? g.be->surface_view(g.be->user, copy, t.remap & 0xFFFFu, t.format) : 0;
                            textures[u] = view ? view : copy;
                            s_bind_src[u] = 'C';
                            continue;
                        }
                    }
                }
            }
            if (src >= 0) {
                eng_surface* bs = &g.surfaces[src];
                const u32 pitch = bs->pitch;
                const u32 span = eng_texture_span(layout_fmt, t.width, t.height, t.mipmaps, t.pitch,
                                                  (int)t.cubemap);
                /* Whole surface rows: the store copies every row from its start
                 * and the record is a row range, so a texture beside or between
                 * earlier ones is never taken as stored (D117). */
                const u32 lo = t.offset - bs->offset;
                const u32 bpp = eng_transfer_bpp(bs->fmt);
                const u32 row_lo = pitch ? lo / pitch : 0;
                u32 row_hi = pitch ? (lo + span + pitch - 1u) / pitch : 0;
                if (row_hi > bs->h) row_hi = bs->h;
                if (!bs->color_serial || g.frames - bs->write_frame > ENG_REGION_RECENT_FRAMES ||
                    !bs->guest_dirty || !pitch || !span || !bpp || lo % pitch >= bs->w * bpp ||
                    row_lo >= row_hi) {
                    g.reads_b_refused++;
                    src = -1;
                } else if (bs->b_serial == bs->color_serial && row_lo >= bs->b_lo && row_hi <= bs->b_hi) {
                    /* These rows were stored since the surface was last drawn: guest
                     * memory already holds them (D116, D117). */
                    g.reads_b_clean++;
                } else {
                    const u32 rows = row_hi - row_lo;
                    const u32 row_off = bs->offset + row_lo * pitch;
                    {
                        static u32 bfb_logs = 0;
                        if (PS3_LOG_FIRST(bfb_logs, 8))
                            fprintf(stderr, "[rsx engine] border_to_guest fallback: fmt=0x%02X %ux%u"
                                            " mips=%u cube=%u dim=%u tpitch=%u | surf %ux%u fmt=%d spitch=%u aa=0x%X rows=%u\n",
                                    t.format, t.width, t.height, t.mipmaps, t.cubemap, t.dimension, t.pitch,
                                    bs->w, bs->h, (int)bs->fmt, bs->pitch, bs->aa_grid, rows);
                    }
                    const u32 bytes = eng_guest_read_slot((u32)src, t.location, row_off, pitch,
                                                          pitch / 4u, rows);
                    if (!bytes) {
                        g.reads_b_refused++;   /* no transfer layout (R32F, FP32) */
                        src = -1;
                    } else {
                        eng_textures_touch(t.location, row_off, rows * pitch);
                        /* One row range per redraw: a store that overlaps or touches the
                         * recorded rows extends them (the union is then exactly the
                         * rows stored); any other replaces them, so the worst case is
                         * a second store, never a missed one (D117). */
                        if (bs->b_serial == bs->color_serial && row_lo <= bs->b_hi && row_hi >= bs->b_lo) {
                            if (row_lo < bs->b_lo) bs->b_lo = row_lo;
                            if (row_hi > bs->b_hi) bs->b_hi = row_hi;
                        } else { bs->b_lo = row_lo; bs->b_hi = row_hi; }
                        bs->b_serial = bs->color_serial;
                        g.reads_b_stored++;
                        g.reads_b_bytes += bytes;
                    }
                }
            }
            textures[u] = eng_texture_slot(t.location, t.offset, layout_fmt,
                                           t.width, t.height, t.mipmaps, t.pitch,
                                           (int)t.cubemap, t.remap & 0xFFFFu, 1u);
            s_bind_src[u] = src >= 0 ? 'B' : 'G';
            continue;
        }
        s_bind_src[u] = '?';
        if (own && zsrc < 0 && g.be->color_snapshot) {
            eng_surface* s = &g.surfaces[surface_at];
            rsx_dsp_surface sf;
            rsx_dsp_get_surface(&g.rsx, &sf);
            u32 k = 0;
            while (k < n_targets && target_slots[k] != (u32)surface_at) k++;
            if (k == n_targets) return eng_color_feedback_failure(u, s, &t);
            if (!eng_color_feedback_compatible(s, &t, &sf)) {
                /* A smaller rectangle at the target's address: its own copy,
                 * this draw only (the engine owns it, as s->feedback). */
                if (!g.be->color_snapshot_rect || !eng_color_feedback_subrect(s, &t, &sf))
                    return eng_color_feedback_failure(u, s, &t);
                const u32 copy = g.be->color_snapshot_rect(g.be->user, s->handle,
                                                           t.width, t.height, s->w, s->h);
                if (!copy) return eng_color_feedback_failure(u, s, &t);
                if (s->feedback_rect) g.be->texture_release(g.be->user, s->feedback_rect);
                s->feedback_rect = copy;
                textures[u] = g.be->surface_view
                    ? g.be->surface_view(g.be->user, copy, t.remap & 0xffffu, t.format)
                    : ((t.remap & 0xffffu) == 0xaae4u ? copy : 0);
                if (!textures[u]) return eng_color_feedback_failure(u, s, &t);
                s_bind_src[u] = 'r';
                continue;
            }
            if (!feedback[k]) {
                const u32 copy = g.be->color_snapshot(g.be->user, s->handle);
                if (!copy) return eng_color_feedback_failure(u, s, &t);
                if (s->feedback) g.be->texture_release(g.be->user, s->feedback);
                s->feedback = feedback[k] = copy;
            }
            if (g.be->surface_view) {
                textures[u] = g.be->surface_view(g.be->user, feedback[k],
                                               t.remap & 0xffffu, t.format);
                if (!textures[u]) return eng_color_feedback_failure(u, s, &t);
            } else if ((t.remap & 0xffffu) == 0xaae4u) {
                textures[u] = feedback[k];
            } else {
                return eng_color_feedback_failure(u, s, &t);
            }
            s_bind_src[u] = 'f';
            continue;
        }
        if (sampled >= 0 && zsrc < 0 &&
            g.surfaces[sampled].fmt == RSX_BE_FMT_R8G8B8A8 &&
            eng_format_reinterprets_rgba8(base_fmt) &&
            eng_surface_to_guest((u32)sampled)) {
            textures[u] = eng_texture_slot(t.location, t.offset, t.format,
                                           t.width, t.height, t.mipmaps, t.pitch,
                                           (int)t.cubemap, t.remap & 0xFFFFu,
                                       (t.dimension == 3 && !t.cubemap) ? t.depth : 1u);
            s_bind_src[u] = 'R';
            continue;
        }
        /* A cube map at a colour surface: a 2D surface in a cube slot samples
         * nothing defined (on Metal a validation failure), so either the six
         * faces become one cube copy (C) or the cube is a guest upload. */
        if (sampled >= 0 && t.cubemap) {
            u32 faces[6], handles[6];
            u64 serials[6];
            if (g.be->color_snapshot_cube && eng_sampled_cube_faces(&t, faces)) {
                for (u32 f = 0; f < 6; f++) {
                    eng_take_overlaps(faces[f]);
                    handles[f] = g.surfaces[faces[f]].handle;
                    serials[f] = g.surfaces[faces[f]].color_serial;
                }
                eng_surface* f0 = &g.surfaces[faces[0]];
                const u32 copy = eng_snap_cube_get(handles, serials, t.width, t.height, f0->w, f0->h);
                if (copy) {
                    g.reads_cube++;
                    const u32 view = g.be->surface_view
                        ? g.be->surface_view(g.be->user, copy, t.remap & 0xFFFFu, t.format) : 0;
                    textures[u] = view ? view : copy;
                    s_bind_src[u] = 'C';
                    continue;
                }
            }
            sampled = -1;
        }
        if (sampled >= 0) {
            /* A texture smaller than the surface at its address reads the
             * surface's top-left w x h, not the whole surface: bound whole,
             * normalised coordinates spread the texture over every pixel the
             * surface was ever given. Gran Turismo 6's page composites the
             * left 465x536 of its 2048x2176 scratch, and drew it into a
             * 154x94 box (0.455 x 0.246 of the panel, the scratch's drawn
             * 932x536 over 2048x2176). It gets its own top-left copy, as a
             * smaller read of the current target does (s). */
            eng_take_overlaps((u32)sampled);
            eng_take_guest_writes_for_read((u32)sampled);
            eng_surface* ss = &g.surfaces[sampled];
            u32 src = ss->handle;
            char letter = 'S';
            u32 mip_rects[RSX_MAX_TEXTURE_LEVELS][4];
            u32 mips = 0;
            if (g.be->color_snapshot_mips && (mips = eng_sampled_mips(ss, &t, mip_rects)) > 0) {
                const u32 copy = eng_snap_mips_get(ss, mips, (const u32 (*)[4])mip_rects);
                if (copy) {
                    g.reads_mips++;
                    src = copy;
                    letter = 'm';
                }
            }
            if (letter == 'S' && g.be->color_snapshot_rect && eng_sampled_subrect(ss, &t)) {
                const u32 copy = eng_snap_rect_get(ss, t.width, t.height);
                if (copy) {
                    g.reads_s++;
                    src = copy;
                    letter = 's';
                }
            }
            const u32 view = g.be->surface_view
                ? g.be->surface_view(g.be->user, src, t.remap & 0xFFFFu, t.format)
                : 0;
            textures[u] = view ? view : src;
            s_bind_src[u] = letter;
            continue;
        }
        if (base_fmt == RSX_TEX_FMT_DEPTH24_D8) {
            for (u32 i = 0; i < g.n_zdepths; i++)
                if (g.zdepths[i].location == t.location &&
                    g.zdepths[i].offset == t.offset && current_zslot != i) {
                    g.zdepths[i].last_use = g.frames;
                    const u32 snap = eng_zdepth_snapshot(i, t.width, t.height);
                    if (snap) textures[u] = snap;
                    break;
                }
            if (textures[u]) { s_bind_src[u] = 'Z'; continue; }
        }
        /* A linear texture whose address lies inside a colour surface, at the
         * surface's pitch and a compatible format: that rectangle of the
         * surface, not guest memory the engine never wrote. Gran Turismo 6
         * reads the second 576x324 tile of its FP16 scratch (0x022C0000,
         * pitch 8192) as a texture at 0x02548000, row 324 of it; from guest
         * memory that was stale bytes, saturated patches in the drive. */
        if (surface_at < 0 && zsrc < 0 && !compressed && g.be->color_snapshot_region) {
            u32 rx = 0, ry = 0;
            const int in = eng_surface_containing(&t, &rx, &ry);
            if (in >= 0) eng_take_overlaps((u32)in);
            eng_surface* cs = in >= 0 ? &g.surfaces[in] : NULL;
            /* Only while the surface is what the memory holds: drawn in this
             * frame or the last (a surface tracked long ago still claims its
             * largest extent, which the CPU or an SPU may have reused since),
             * and not yet stored to guest memory (once stored, guest memory
             * holds the same pixels or a newer write, so it is the source). */
            if (cs && (!cs->color_serial || g.frames - cs->write_frame > ENG_REGION_RECENT_FRAMES)) {
                g.reads_i_stale++;
                cs = NULL;
            } else if (cs && !cs->guest_dirty) {
                g.reads_i_in_step++;
                cs = NULL;
            }
            if (cs) {
                eng_take_guest_writes_for_read((u32)in);
                const u32 copy = eng_snap_region_get(cs, rx, ry, t.width, t.height);
                if (!copy) g.reads_i_failed++;
                if (copy) {
                    g.reads_i++;
                    const u32 view = g.be->surface_view
                        ? g.be->surface_view(g.be->user, copy, t.remap & 0xFFFFu, t.format) : 0;
                    textures[u] = view ? view : copy;
                    s_bind_src[u] = 'i';
                    continue;
                }
            }
        }
        /* A border texture (FORMAT bit 3 clear) is stored with a ring of
         * border texels round each face and level (RSX_TEX_LAYOUT_BORDER);
         * compressed ones have none. Gran Turismo 6's 8x8 FP16 ambient cube,
         * read as a plain 8x8, took its faces from the padding and the stale
         * local store an SPU job left there: huge or NaN halves, the car and
         * road in saturated colour blocks. Volumes keep the plain layout. */
        const int is_volume = t.dimension == 3 && !t.cubemap;
        const u32 layout_fmt = t.format |
            ((t.border_texels && !compressed && !is_volume) ? RSX_TEX_LAYOUT_BORDER : 0u);
        textures[u] = eng_texture_slot(t.location, t.offset, layout_fmt,
                                       t.width, t.height, t.mipmaps, t.pitch,
                                       (int)t.cubemap, t.remap & 0xFFFFu,
                                       is_volume ? t.depth : 1u);
        s_bind_src[u] = 'G';
    }
    return mask;
}

static u32 sink_bind_vertex_textures(
    u32 vtex_mask, u32 textures[RSX_BE_MAX_VERTEX_TEXTURES],
    rsx_be_sampler_desc samplers[RSX_BE_MAX_VERTEX_TEXTURES])
{
    u32 bound = 0;
    for (u32 u = 0; u < RSX_BE_MAX_VERTEX_TEXTURES; u++) {
        if (!((vtex_mask >> u) & 1u)) continue;
        rsx_dsp_vertex_texture vt;
        rsx_dsp_get_vertex_texture(&g.rsx, u, &vt);
        eng_decode_sampler(vt.filter, vt.wrap, vt.control0, &samplers[u]);
        samplers[u].border = eng_border_class(vt.format, vt.border_color);
        /* A vertex unit has no crossbar, so its remap is the identity. */
        textures[u] = eng_texture_slot(vt.location, vt.offset, vt.format,
                                       vt.width, vt.height, vt.mipmaps,
                                       vt.pitch, 0, 0xAAE4u, 1u);
        if (textures[u]) bound |= 1u << u;
    }
    return bound;
}

/* ---- per-pass capture (diagnostic) --------------------------------------- */

/* RSX_ENGINE_PASS_DUMP=<existing dir>: capture the draws pass by pass, from
 * the first draw RSX_ENGINE_PASS_DUMP_AFTER seconds after the engine's first
 * one or, without that, from the frame after the first presented frame of at
 * least RSX_ENGINE_PASS_DUMP_MINDRAWS guest draws (default 1).
 *
 * A pass is a run of draws and clears into one target set and zeta. When the
 * set changes, each colour target of the pass that ended is read back to
 * <dir>/passNNN_tK.ppm, its zeta to <dir>/passNNN_z.pgm (stretched from its
 * smallest to its largest value), and <dir>/passes.txt gets one line: the
 * targets, the zeta and its depth range, the draw and clear counts, each
 * clear's scissor, and the first draw's state and textures. Each texture
 * names the colour surface (S) and the depth target (Z) at its address with
 * the serial of their last write -- the newer one is what was sampled -- or G
 * for guest memory. Each presented surface goes to <dir>/presentNNN.ppm,
 * named after the pass count, and the capture runs on across presents until
 * RSX_ENGINE_PASS_DUMP_MAX passes (default 64). RSX_ENGINE_PASS_DUMP_DRAWS=1
 * also writes one line per draw to <dir>/draws.txt: its scissor, pipeline,
 * colour mask, blend, depth state and the textures it samples, each with
 * where its binding came from (s_bind_src), plus a line for each draw the
 * engine drops; RSX_ENGINE_PASS_DUMP_STEPS=<pass> writes one pass draw by
 * draw (pd_note).
 *
 * The question it answers is which pass of a multi-pass frame first comes out
 * wrong. */
static struct {
    int state;              /* 0 unread, 1 waiting, 2 capturing, 3 done/off */
    const char* dir;
    u32 min_draws;
    u32 after_s;
    u32 max_passes;
    time_t start;
    FILE* index;
    FILE* draws_log;        /* RSX_ENGINE_PASS_DUMP_DRAWS: one line a draw */
    u32 pass;
    int open;
    u32 n_targets, targets[RSX_BE_MAX_COLOR_TARGETS], zslot;
    u32 draws, clears;
    char first[2048];
} s_pd;

static int pd_open_index(void)
{
    char path[1024];
    snprintf(path, sizeof path, "%s/passes.txt", s_pd.dir);
    s_pd.index = fopen(path, "w");
    if (!s_pd.index) { s_pd.state = 3; return 0; }
    if (getenv("RSX_ENGINE_PASS_DUMP_DRAWS")) {
        snprintf(path, sizeof path, "%s/draws.txt", s_pd.dir);
        s_pd.draws_log = fopen(path, "w");
    }
    s_pd.state = 2;
    s_pd.open = 0;
    return 1;
}

static int pd_capturing(void)
{
    if (s_pd.state == 0) {
        s_pd.dir = getenv("RSX_ENGINE_PASS_DUMP");
        const char* m = getenv("RSX_ENGINE_PASS_DUMP_MINDRAWS");
        s_pd.min_draws = m ? (u32)strtoul(m, NULL, 0) : 1u;
        const char* a = getenv("RSX_ENGINE_PASS_DUMP_AFTER");
        s_pd.after_s = a ? (u32)strtoul(a, NULL, 0) : 0u;
        const char* x = getenv("RSX_ENGINE_PASS_DUMP_MAX");
        s_pd.max_passes = x ? (u32)strtoul(x, NULL, 0) : 64u;
        s_pd.start = time(NULL);
        s_pd.state = (s_pd.dir && *s_pd.dir) ? 1 : 3;
    }
    if (s_pd.state == 1 && s_pd.after_s &&
        difftime(time(NULL), s_pd.start) >= (double)s_pd.after_s && pd_open_index())
        fprintf(s_pd.index, "from a draw of frame %u, %u s in\n", g.frames, s_pd.after_s);
    return s_pd.state == 2;
}

static float pd_half(u16 h)
{
    const u32 e = (h >> 10) & 0x1Fu, m = h & 0x3FFu;
    float v;
    if (e == 0)       v = (float)m / 16777216.0f;              /* m * 2^-24 */
    else if (e == 31) v = m ? 0.0f : 65504.0f;
    else {
        v = (1.0f + (float)m / 1024.0f);
        for (u32 i = e; i > 15; i--) v *= 2.0f;
        for (u32 i = e; i < 15; i++) v *= 0.5f;
    }
    return (h & 0x8000u) ? -v : v;
}

static u8 pd_unit(float v)
{
    if (!(v > 0.0f)) return 0;
    if (v >= 1.0f) return 255;
    return (u8)(v * 255.0f + 0.5f);
}

/* One colour surface to a binary PPM, alpha dropped, floats clamped to [0,1]. */
static void pd_write_surface(u32 slot, const char* path)
{
    const eng_surface* s = &g.surfaces[slot];
    u32 bpp;
    switch (s->fmt) {
    case RSX_BE_FMT_R8G8B8A8:      bpp = 4;  break;
    case RSX_BE_FMT_R16G16B16A16F: bpp = 8;  break;
    case RSX_BE_FMT_R32G32B32A32F: bpp = 16; break;
    case RSX_BE_FMT_R32F:          bpp = 4;  break;
    default: return;
    }
    if (!s->handle || !s->w || !s->h || !g.be->readback) return;
    u8* raw = (u8*)malloc((size_t)s->w * s->h * bpp);
    u8* rgb = (u8*)malloc((size_t)s->w * s->h * 3u);
    FILE* f = (raw && rgb) ? fopen(path, "wb") : NULL;
    if (f) {
        memset(raw, 0, (size_t)s->w * s->h * bpp);
        g.be->submit_and_wait(g.be->user, RSX_BE_FLUSH_GUEST_REFERENCE);
        g.be->readback(g.be->user, s->handle, 0, 0, s->w, s->h, raw, s->w * bpp);
        for (size_t i = 0; i < (size_t)s->w * s->h; i++) {
            const u8* p = raw + i * bpp;
            u8* o = rgb + i * 3u;
            if (s->fmt == RSX_BE_FMT_R8G8B8A8) {
                o[0] = p[0]; o[1] = p[1]; o[2] = p[2];
            } else if (s->fmt == RSX_BE_FMT_R16G16B16A16F) {
                for (u32 c = 0; c < 3; c++) {
                    u16 h; memcpy(&h, p + c * 2u, 2);
                    o[c] = pd_unit(pd_half(h));
                }
            } else if (s->fmt == RSX_BE_FMT_R32G32B32A32F) {
                for (u32 c = 0; c < 3; c++) {
                    float v; memcpy(&v, p + c * 4u, 4);
                    o[c] = pd_unit(v);
                }
            } else {
                float v; memcpy(&v, p, 4);
                o[0] = o[1] = o[2] = pd_unit(v);
            }
        }
        fprintf(f, "P6\n%u %u\n255\n", s->w, s->h);
        fwrite(rgb, 1, (size_t)s->w * s->h * 3u, f);
        fclose(f);
    }
    free(raw);
    free(rgb);
}

/* A depth target to a greyscale PPM, stretched from its smallest to its
 * largest value so a shallow range still shows; the range goes to the index. */
static void pd_write_depth(u32 zslot, const char* path, float* lo_out, float* hi_out)
{
    const eng_zdepth* z = &g.zdepths[zslot];
    *lo_out = *hi_out = -1.0f;
    if (!g.be->depth_readback || !z->handle) return;
    const u32 w = z->used_w && z->used_w < z->w ? z->used_w : z->w;
    const u32 h = z->used_h && z->used_h < z->h ? z->used_h : z->h;
    float* d = (float*)malloc((size_t)w * h * sizeof(float));
    u8* px = (u8*)malloc((size_t)w * h);
    FILE* f = (d && px) ? fopen(path, "wb") : NULL;
    if (f) {
        g.be->submit_and_wait(g.be->user, RSX_BE_FLUSH_GUEST_REFERENCE);
        if (g.be->depth_readback(g.be->user, z->handle, 0, 0, w, h, d, w * 4u) == 0) {
            float lo = 1.0f, hi = 0.0f;
            for (size_t i = 0; i < (size_t)w * h; i++) {
                if (d[i] < lo) lo = d[i];
                if (d[i] > hi) hi = d[i];
            }
            const float span = hi > lo ? hi - lo : 1.0f;
            for (size_t i = 0; i < (size_t)w * h; i++)
                px[i] = (u8)((d[i] - lo) / span * 255.0f);
            fprintf(f, "P5\n%u %u\n255\n", w, h);
            fwrite(px, 1, (size_t)w * h, f);
            *lo_out = lo; *hi_out = hi;
        }
        fclose(f);
    }
    free(d);
    free(px);
}

static void pd_close_pass(void)
{
    if (!s_pd.open) return;
    char path[1024];
    fprintf(s_pd.index, "pass %03u: draws %u clears %u |", s_pd.pass, s_pd.draws,
            s_pd.clears);
    for (u32 k = 0; k < s_pd.n_targets; k++) {
        const eng_surface* s = &g.surfaces[s_pd.targets[k]];
        fprintf(s_pd.index, " %c 0x%08X fmt %d %ux%u p%u", 'A' + (int)k, s->offset,
                (int)s->fmt, s->w, s->h, s->pitch);
        snprintf(path, sizeof path, "%s/pass%03u_t%u.ppm", s_pd.dir, s_pd.pass, k);
        pd_write_surface(s_pd.targets[k], path);
    }
    if (s_pd.zslot != ENG_INVALID) {
        float lo, hi;
        snprintf(path, sizeof path, "%s/pass%03u_z.pgm", s_pd.dir, s_pd.pass);
        pd_write_depth(s_pd.zslot, path, &lo, &hi);
        const eng_zdepth* z = &g.zdepths[s_pd.zslot];
        fprintf(s_pd.index, " | zeta 0x%08X p%u depth %.9g..%.9g (%ux%u, written %ux%u)",
                z->offset, z->pitch, lo, hi, z->w, z->h, z->used_w, z->used_h);
    }
    fprintf(s_pd.index, " |%s\n", s_pd.first);
    fflush(s_pd.index);
    s_pd.pass++;
    s_pd.open = 0;
    if (s_pd.pass >= s_pd.max_passes) {
        fprintf(s_pd.index, "stopped after %u passes\n", s_pd.pass);
        fclose(s_pd.index);
        s_pd.index = NULL;
        if (s_pd.draws_log) { fclose(s_pd.draws_log); s_pd.draws_log = NULL; }
        s_pd.state = 3;
        fprintf(stderr, "[rsx engine] pass dump: %u passes written to %s\n",
                s_pd.pass, s_pd.dir);
    }
}

/* PS3RECOMP_ENG_POLY_OFFSET=0: draw without the guest's polygon offset (the
 * behaviour before it was honoured). */
static int eng_poly_offset_on(void)
{
    static int on = -1;
    if (on < 0) {
        const char* e = getenv("PS3RECOMP_ENG_POLY_OFFSET");
        on = !(e && *e && atoi(e) == 0);
    }
    return on;
}

static void eng_scissor_rect(const rsx_dsp_surface* sf, u32 w, u32 h, u32 out[4]);

/* A draw (or, with rs NULL, a clear) into this target set: close the pass
 * when the set changed, and describe the first draw of a new one. */
static void pd_note(const u32* targets, u32 n_targets, u32 zslot,
                    const rsx_be_render_state* rs, u32 pipeline, u32 tex_mask)
{
    if (!pd_capturing()) return;
    int same = s_pd.open && s_pd.n_targets == n_targets && s_pd.zslot == zslot;
    for (u32 k = 0; same && k < n_targets; k++) same = s_pd.targets[k] == targets[k];
    if (!same) {
        pd_close_pass();
        s_pd.open = 1;
        s_pd.n_targets = n_targets;
        memcpy(s_pd.targets, targets, n_targets * sizeof(u32));
        s_pd.zslot = zslot;
        s_pd.draws = s_pd.clears = 0;
        s_pd.first[0] = 0;
    }
    if (!rs) {
        s_pd.clears++;
        const u32 h = rsx_dsp_reg(&g.rsx, M_SCISSOR_HORIZONTAL);
        const u32 v = rsx_dsp_reg(&g.rsx, M_SCISSOR_VERTICAL);
        const size_t n = strlen(s_pd.first);
        snprintf(s_pd.first + n, sizeof s_pd.first - n,
                 " [clear after %u draws, scissor %u,%u %ux%u, colour %08X mask %08X]",
                 s_pd.draws, h & 0xFFFFu, v & 0xFFFFu, h >> 16, v >> 16,
                 rsx_dsp_reg(&g.rsx, 0x1D90), rsx_dsp_reg(&g.rsx, 0x1D94));
        return;
    }
    /* RSX_ENGINE_PASS_DUMP_STEPS=<pass>: that pass's first target before each of
     * its draws, as <dir>/step<pass>_<draw>.ppm, so the draw that changes a
     * region is the one whose next step differs there. */
    {
        static int steps = -2;
        if (steps == -2) {
            const char* e = getenv("RSX_ENGINE_PASS_DUMP_STEPS");
            steps = (e && *e) ? atoi(e) : -1;
        }
        if (steps >= 0 && (int)s_pd.pass == steps && n_targets) {
            char path[1024];
            snprintf(path, sizeof path, "%s/step%03u_%03u.ppm", s_pd.dir, s_pd.pass, s_pd.draws);
            pd_write_surface(targets[0], path);
        }
    }
    if (s_pd.draws_log) {
        u32 sc[4];
        rsx_dsp_surface dsf;
        rsx_dsp_get_surface(&g.rsx, &dsf);
        eng_scissor_rect(&dsf, g.surfaces[targets[0]].w, g.surfaces[targets[0]].h, sc);
        fprintf(s_pd.draws_log, "scissor %u,%u %ux%u ", sc[0], sc[1], sc[2], sc[3]);
        /* The viewport, the surface clip and the raw SET_WINDOW_OFFSET (0x02B8),
         * which together place a draw in its target. */
        rsx_dsp_viewport dvp;
        rsx_dsp_get_viewport(&g.rsx, &dvp);
        fprintf(s_pd.draws_log, "vp %u,%u %ux%u scale %g,%g translate %g,%g clip %u,%u %ux%u "
                "winoff %08X ", dvp.x, dvp.y, dvp.w, dvp.h, dvp.scale[0], dvp.scale[1],
                dvp.translate[0], dvp.translate[1], dsf.clip_x, dsf.clip_y, dsf.clip_w,
                dsf.clip_h, rsx_dsp_reg(&g.rsx, 0x02B8));
        fprintf(s_pd.draws_log, "pass %03u draw %u: pipe %u cmask %08X blend %u %X/%X"
                " dt %u dw %u df %X cull %u %X/%X uclip %X prim %u nidx %u narr %u nvert %u nref %u ncut %u at %u st %u %X/%X/%X wm %02X a2c %u aa %08X |",
                s_pd.pass, s_pd.draws,
                pipeline, rs->color_mask, rs->blend_enable, rs->sf_rgb, rs->df_rgb,
                rs->depth_test, rs->depth_write, rs->depth_func,
                rs->cull_enable, rs->cull_face, rs->front_face, eng_user_clip_key(),
                g.rsx.current_primitive, dc.n_idx, dc.n_arr, dc.n_verts, dc.n_source_refs, dc.n_cuts,
                rs->alpha_test_enable, rs->stencil_enable,
                rs->s_fail, rs->s_zfail, rs->s_zpass, rs->s_write_mask, rs->alpha_to_coverage,
                rsx_dsp_reg(&g.rsx, M_AA_CONTROL));
        if (rsx_dsp_reg(&g.rsx, M_POLY_OFFSET_FILL) & 1u) {
            const u32 f = rsx_dsp_reg(&g.rsx, M_POLY_OFFSET_FACTOR);
            const u32 b = rsx_dsp_reg(&g.rsx, M_POLY_OFFSET_BIAS);
            float ff, fb;
            memcpy(&ff, &f, sizeof ff);
            memcpy(&fb, &b, sizeof fb);
            fprintf(s_pd.draws_log, " po %g/%g", ff, fb);
        }
        for (u32 u = 0; u < RSX_BE_MAX_TEXTURES; u++) {
            if (!(tex_mask & (1u << u))) continue;
            rsx_dsp_texture t;
            eng_get_texture(u, &t);
            fprintf(s_pd.draws_log, " t%u %u:0x%08X f%02X %ux%u p%u r%04X%s %c", u, t.location,
                    t.offset, t.format & 0xFFu, t.width, t.height, t.pitch, t.remap & 0xFFFFu,
                    t.border_texels ? " brd" : "", s_bind_src[u]);
            /* A guest upload: how many of its bytes in memory are non-zero (an
             * all-zero texture is one nothing has written yet). */
            if (s_bind_src[u] == 'G') {
                const u32 base = t.format & RSX_TEX_FMT_BASE_MASK & ~(u32)RSX_TEX_FMT_UNNORM;
                const u32 bw = (t.width + 3u) / 4u, bh = (t.height + 3u) / 4u;
                u64 bytes = base == RSX_TEX_FMT_DXT1 ? (u64)bw * bh * 8u
                          : (base == RSX_TEX_FMT_DXT23 || base == RSX_TEX_FMT_DXT45) ? (u64)bw * bh * 16u
                          : (u64)(t.pitch ? t.pitch : t.width * 4u) * t.height;
                if (bytes > (16u << 20)) bytes = 16u << 20;
                const u8* mem = eng_guest_ptr(NULL, t.location, t.offset, (u32)bytes);
                u64 nz = 0;
                for (u64 i = 0; mem && i < bytes; i++) nz += mem[i] != 0;
                if (mem) fprintf(s_pd.draws_log, " nz %llu/%llu", (unsigned long long)nz,
                                 (unsigned long long)bytes);
                else fprintf(s_pd.draws_log, " unmapped");
            }
        }
        /* RSX_ENGINE_PASS_DUMP_VERTS=1: each vertex attribute array's raw
         * SET_VERTEX_DATA_ARRAY_FORMAT and OFFSET with its first 16 bytes, the
         * constant value of attributes no array feeds, and the immediate
         * vertex count: what a draw's vertex inputs are made of. */
        { static int verts = -1;
          if (verts < 0) { const char* e = getenv("RSX_ENGINE_PASS_DUMP_VERTS"); verts = e && *e == '1'; }
          if (verts) {
              fprintf(s_pd.draws_log, " | imm %u", dc.n_immediate);
              /* The first immediate vertices' attributes 0-3, and which
               * vertex-data methods have written attribute 3 so far. */
              for (u32 v = 0; v < dc.n_immediate && v < 4u; v++)
                  for (u32 a = 0; a < 4; a++)
                      fprintf(s_pd.draws_log, " v%u.a%u(%g %g %g %g)", v, a, dc.immediate[v][a][0],
                              dc.immediate[v][a][1], dc.immediate[v][a][2], dc.immediate[v][a][3]);
              { static const struct { u32 m; const char* n; } km[] = {
                    {0x1C30u, "4F"}, {0x194Cu, "4UB"}, {0x1E4Cu, "1F"}, {0x1898u, "2F"},
                    {0x1530u, "3F"}, {0x190Cu, "2S"}, {0x1998u, "4S"}, {0x0A98u, "S4S"} };
                fprintf(s_pd.draws_log, " a3-methods");
                for (u32 k = 0; k < sizeof km / sizeof km[0]; k++)
                    if (g.rsx.seen[km[k].m >> 2]) fprintf(s_pd.draws_log, " %s:%u", km[k].n, g.rsx.seen[km[k].m >> 2]); }
              /* The fragment program's own constants as this draw binds them. */
              fprintf(s_pd.draws_log, " fpc %u:", g.fp_constants.count);
              for (u32 c = 0; c < g.fp_constants.count && c < 32u; c++) {
                  float fv[4]; memcpy(fv, g.fp_constants.values[c], 16u);
                  fprintf(s_pd.draws_log, " c%u(%g %g %g %g)", c, fv[0], fv[1], fv[2], fv[3]);
              }
              for (u32 a = 0; a < 16; a++) {
                  const u32 fmt = rsx_dsp_reg(&g.rsx, 0x1740 + a * 4u);
                  if ((fmt >> 4) & 0xFu) {
                      const u32 off = rsx_dsp_reg(&g.rsx, 0x1680 + a * 4u);
                      const u8* p = eng_guest_ptr(NULL, (off >> 31) ? RSX_LOCATION_MAIN : RSX_LOCATION_LOCAL,
                                                  off & 0x7FFFFFFFu, 16u);
                      fprintf(s_pd.draws_log, " a%u fmt %08X off %08X", a, fmt, off);
                      if (p) { fprintf(s_pd.draws_log, " ="); for (u32 b = 0; b < 16; b++) fprintf(s_pd.draws_log, "%02X", p[b]); }
                  } else if (a < 8) {
                      float v[4];
                      rsx_dsp_vertex_default(&g.rsx, a, v);
                      fprintf(s_pd.draws_log, " c%u (%g %g %g %g)", a, v[0], v[1], v[2], v[3]);
                  }
              }
          } }
        fprintf(s_pd.draws_log, "\n");
    }
    if (s_pd.draws++) return;

    rsx_dsp_surface sf;
    rsx_dsp_viewport vp;
    rsx_dsp_get_surface(&g.rsx, &sf);
    rsx_dsp_get_viewport(&g.rsx, &vp);
    size_t at = strlen(s_pd.first);
    at += (size_t)snprintf(s_pd.first + at, sizeof s_pd.first - at,
        " rt_sel %u cfmt %u zfmt %u clip %ux%u | pipe %u dt %u dw %u df %u cmask %08X"
        " blend %u %X/%X stencil %u vpz %g+%g |",
        sf.color_target, sf.color_format, sf.depth_format, sf.clip_w, sf.clip_h,
        pipeline, rs->depth_test, rs->depth_write, rs->depth_func, rs->color_mask,
        rs->blend_enable, rs->sf_rgb, rs->df_rgb, rs->stencil_enable,
        vp.scale[2], vp.translate[2]);
    for (u32 u = 0; u < RSX_BE_MAX_TEXTURES && at < sizeof s_pd.first; u++) {
        if (!(tex_mask & (1u << u))) continue;
        rsx_dsp_texture t;
        eng_get_texture(u, &t);
        /* S<n> a colour surface, Z<n> a depth target, each with the serial
         * of its last write: the newer one is what the binding sampled. */
        char src[48] = "G";
        size_t sl = 0;
        u64 newest = 0;
        const u32 si = eng_surface_for_texture(t.location, t.offset, t.format, &newest);
        if (si != ENG_INVALID)
            sl = (size_t)snprintf(src, sizeof src, "S%u@%llu", si,
                                  (unsigned long long)g.surfaces[si].color_serial);
        for (u32 i = 0; i < g.n_zdepths; i++)
            if (g.zdepths[i].location == t.location && g.zdepths[i].offset == t.offset) {
                snprintf(src + sl, sizeof src - sl, "%sZ%u@%llu", sl ? "," : "", i,
                         (unsigned long long)g.zdepths[i].depth_serial);
                break;
            }
        at += (size_t)snprintf(s_pd.first + at, sizeof s_pd.first - at,
            " t%u %u:0x%08X f%02X %ux%u p%u%s r%04X zf%u %s", u, t.location, t.offset,
            t.format & 0xFFu, t.width, t.height, t.pitch, t.cubemap ? " cube" : "",
            t.remap & 0xFFFFu, t.wrap >> 28, src);
    }
}

/* A draw the engine drops (a texture it cannot bind): one line in draws.txt,
 * after the last draw it noted, which may be of the pass before. */
static void pd_drop(const char* why)
{
    if (!pd_capturing() || !s_pd.draws_log) return;
    fprintf(s_pd.draws_log, "pass %03u after draw %u: DROPPED %s\n", s_pd.pass, s_pd.draws, why);
}

/* Called on every present: arm on the first frame heavy enough when no delay
 * was asked for, and while capturing, close the pass in progress and write
 * the presented surface. */
static void pd_present(u32 presented)
{
    if (s_pd.state == 0) pd_capturing();
    if (s_pd.state == 1 && !s_pd.after_s && g.guest_draws >= s_pd.min_draws) {
        if (pd_open_index())
            fprintf(s_pd.index, "frame %u (after a frame of %u guest draws)\n",
                    g.frames + 1, g.guest_draws);
        return;
    }
    if (s_pd.state == 2) {
        char path[1024];
        pd_close_pass();
        if (s_pd.state != 2) return;               /* that pass was the last */
        snprintf(path, sizeof path, "%s/present%03u.ppm", s_pd.dir, s_pd.pass);
        pd_write_surface(presented, path);
        fprintf(s_pd.index, "present%03u: surface %u 0x%08X, %u guest draws\n",
                s_pd.pass, presented, g.surfaces[presented].offset, g.guest_draws);
        fflush(s_pd.index);
    }
}

/* The guest scissor intersected with a w x h target, as out[x, y, w, h] in
 * the target's sample grid. The nv40 reset is a full 4096x4096 window and a
 * never-written register reads 0 here, which the w == 0 test treats as no
 * scissor, so only a real game scissor narrows anything
 * (rsx_live_draw.c:6180-6197). */
static void eng_scissor_rect(const rsx_dsp_surface* sf, u32 w, u32 h, u32 out[4])
{
    u32 sx = 0, sy = 0, sw = w, sh = h;
    const u32 hr = rsx_dsp_reg(&g.rsx, M_SCISSOR_HORIZONTAL);
    const u32 vr = rsx_dsp_reg(&g.rsx, M_SCISSOR_VERTICAL);
    /* The scissor is in pixels: scale it to the sample grid. */
    const u32 gx = (hr & 0xFFFFu) * sf->aa_sx, gw = (hr >> 16) * sf->aa_sx;
    const u32 gy = (vr & 0xFFFFu) * sf->aa_sy, gh = (vr >> 16) * sf->aa_sy;
    if (gw > 0 && gh > 0) {
        u32 right = sx + sw, bottom = sy + sh;
        if (gx > sx) sx = gx;
        if (gy > sy) sy = gy;
        if (gx + gw < right)  right = gx + gw;
        if (gy + gh < bottom) bottom = gy + gh;
        sw = right > sx ? right - sx : 0;
        sh = bottom > sy ? bottom - sy : 0;
    }
    out[0] = sx; out[1] = sy; out[2] = sw; out[3] = sh;
}

/* What a CLEAR_SURFACE may write in a w x h target: the surface clip from
 * the origin, then the scissor, as for a draw. Returns 0 when nothing is
 * left, 1 for the whole target, 2 for part of it (out[] the rectangle).
 *
 * Resistance: Fall of Man's co-op split screen renders both views into one
 * 2x1 antialiased 1280x720 scene target: the scissor on the left half (0,0
 * 640x720), a colour and depth clear and player 1's view, then the scissor
 * on the right half (640,0 640x720), a clear and player 2's view. Cleared
 * whole, the second clear wiped player 1's view, and only the HUD, drawn
 * later into the display buffer, was left on that side. */
static int eng_clear_rect(const rsx_dsp_surface* sf, u32 w, u32 h, u32 out[4])
{
    const u32 cw = sf->clip_w && sf->clip_w < w ? sf->clip_w : w;
    const u32 ch = sf->clip_h && sf->clip_h < h ? sf->clip_h : h;
    eng_scissor_rect(sf, cw, ch, out);
    if (!out[2] || !out[3]) return 0;
    /* Only a scissor narrower than the clip makes a clear partial. A clip
     * smaller than the target alone (a 1280x720 composite pass clearing the
     * 2560x720 zeta of a 2x1 antialiased scene, every frame) stays a whole
     * clear as before: as a partial one it cost every frame a pass of its
     * own, and Resistance's campaign fell from ~30 fps to ~1. */
    const int whole = out[0] == 0 && out[1] == 0 && out[2] >= cw && out[3] >= ch;
    if (whole) { out[0] = out[1] = 0; out[2] = w; out[3] = h; return 1; }
    /* PS3RECOMP_ENG_RECT_CLEAR=0: every clear whole, as before. */
    static int on = -1;
    if (on < 0) { const char* e = getenv("PS3RECOMP_ENG_RECT_CLEAR"); on = !(e && *e && atoi(e) == 0); }
    if (!on) { out[0] = out[1] = 0; out[2] = w; out[3] = h; return 1; }
    return 2;
}

static void eng_log_rect_clear(const char* what, const u32 rc[4], u32 w, u32 h)
{
    static u32 logs = 0;
    if (PS3_LOG_FIRST(logs, 8))
        fprintf(stderr, "[rsx engine] %s clear limited to %u,%u %ux%u of a %ux%u target\n",
                what, rc[0], rc[1], rc[2], rc[3], w, h);
}

/* Guest draws the engine drops before they reach the backend, by reason
 * (D93): the running totals go out with the surface-read totals every
 * ENG_SURFACE_READS_EVERY presents, and each drop is a line in the pass
 * dump's draws.txt. Before, only a texture that could not be bound was
 * visible; a draw that failed its vertex fetch or whose program did not
 * translate vanished, though draw_stats still counted it. */
enum { ENG_DROP_FETCH, ENG_DROP_MIXED, ENG_DROP_TOPOLOGY, ENG_DROP_EMPTY,
       ENG_DROP_TARGET, ENG_DROP_PIPELINE, ENG_DROP_TEXTURE, ENG_DROP_MEMORY, ENG_DROP_N };
static const char* const s_drop_name[ENG_DROP_N] = {
    "fetch", "mixed", "topology", "empty", "target", "pipeline", "texture", "memory" };
static unsigned long long s_drops[ENG_DROP_N];

static void eng_drop(u32 why)
{
    s_drops[why]++;
    if (why != ENG_DROP_TEXTURE) pd_drop(s_drop_name[why]);
}

void rsx_draw_engine_drop_counts(unsigned long long out[RSX_ENGINE_DROP_REASONS])
{
    for (u32 i = 0; i < RSX_ENGINE_DROP_REASONS && i < ENG_DROP_N; i++) out[i] = s_drops[i];
}

void rsx_draw_engine_get_telemetry(rsx_engine_telemetry* out)
{
    if (!out) return;
    memset(out, 0, sizeof *out);
    out->n_surfaces = g.n_surfaces;
    out->n_textures = g.n_textures;
    out->n_pipelines = g.n_pipelines;
    out->last_frame_draws = g.last_frame_draws;
    out->last_frame_clears = g.last_frame_clears;
    u64 dropped = 0;
    for (u32 i = 0; i < ENG_DROP_N; i++) dropped += s_drops[i];
    out->draws_dropped_total = dropped;
    out->overlap_copies = g.overlap_copies;
    out->reads_b = g.reads_b;
    out->reads_b_refused = g.reads_b_refused;
    out->reads_cube = g.reads_cube;
}

/* ---- Static Draw Geometry Cache ------------------------------------------
 * Static VRAM/main-memory meshes (track, cars, scenery) are drawn identically
 * frame after frame (often multiple times per frame across shadow/reflection/
 * main passes). Caching the decoded compact vertex + index buffers in a
 * persistent backend MTLBuffer bypasses index scanning, rsx_vertex_remap_build,
 * rsx_vertex_fetch_many, topology index expansion, and per-draw staging memcpy.
 *
 * Correctness:
 *  - A draw is promoted to a persistent GPU buffer only after 2 consecutive
 *    sightings with identical descriptor key AND content hash (dynamic SPU/UI
 *    buffers that mutate every frame are never promoted).
 *  - On every new frame (or after an RSX DMA write), the cached entry re-hashes
 *    8 evenly-spaced 16-byte slices of the index buffer and every active vertex
 *    stream using ARMv8 hardware CRC32 (~15 ns total); any mismatch immediately
 *    invalidates and falls back to a fresh decode. */
#define ENG_GEO_CACHE_SETS  1024u
#define ENG_GEO_CACHE_WAYS  2u
#define ENG_GEO_CACHE_CAP   (ENG_GEO_CACHE_SETS * ENG_GEO_CACHE_WAYS)
#define ENG_GEO_CACHE_BUDGET (192ull << 20)

typedef struct {
    u32 prim;
    u32 rebuild;
    u32 layout_mask;
    u32 base_offset;
    u32 divider_mask;
    u32 is_idx;
    u32 ia_loc, ia_off, ia_is_u32;
    u32 base_index, restart_en, restart_val;
    u32 n_batches;
    u32 n_attrs;
    u32 def_mask;
    eng_batch batches[4];
    u32 attr_loc[RSX_DSP_NUM_VERTEX_ATTR];
    u32 attr_off[RSX_DSP_NUM_VERTEX_ATTR];
    u32 attr_fmt[RSX_DSP_NUM_VERTEX_ATTR];
    u32 attr_def[RSX_DSP_NUM_VERTEX_ATTR][4];
} eng_geo_key;

typedef struct {
    u32 loc, off, bytes;
} eng_geo_stream;

typedef struct {
    int valid;
    u64 key_hash;
    eng_geo_key key;
    u64 content_hash;
    u32 geo_handle;
    u32 n_verts;
    u32 n_draw;
    u32 indexed;
    u32 total_bytes;
    u32 last_use;
    u32 checked_frame;
    u32 checked_vram_gen;
    u32 n_vstreams;
    eng_geo_stream vstreams[RSX_DSP_NUM_VERTEX_ATTR];
} eng_geo_entry;

static eng_geo_entry s_geo_cache[ENG_GEO_CACHE_CAP];

static int eng_geo_cache_enabled(void)
{
    static int on = -1;
    if (on < 0) {
        const char* e = getenv("PS3RECOMP_ENG_GEO_CACHE");
        on = !(e && *e && e[0] == '0');
    }
    return on && g.be && g.be->geo_create && g.be->draw_geo;
}

static void eng_geo_entry_release(eng_geo_entry* e)
{
    if (e->geo_handle) {
        if (g.be && g.be->geo_release) g.be->geo_release(g.be->user, e->geo_handle);
        if (g.geo_cache_bytes >= e->total_bytes) g.geo_cache_bytes -= e->total_bytes;
        else g.geo_cache_bytes = 0;
        e->geo_handle = 0;
        e->total_bytes = 0;
    }
    e->valid = 0;
}

static void eng_geo_cache_clear_all(void)
{
    for (u32 i = 0; i < ENG_GEO_CACHE_CAP; i++)
        eng_geo_entry_release(&s_geo_cache[i]);
    memset(s_geo_cache, 0, sizeof s_geo_cache);
    g.geo_cache_bytes = 0;
}

static void eng_geo_cache_evict_budget(u32 need_bytes)
{
    while (g.geo_cache_bytes + need_bytes > ENG_GEO_CACHE_BUDGET) {
        u32 oldest = ENG_INVALID;
        u32 best_age = 0xFFFFFFFFu;
        for (u32 i = 0; i < ENG_GEO_CACHE_CAP; i++) {
            if (s_geo_cache[i].geo_handle && s_geo_cache[i].last_use < best_age) {
                best_age = s_geo_cache[i].last_use;
                oldest = i;
            }
        }
        if (oldest == ENG_INVALID) break;
        eng_geo_entry_release(&s_geo_cache[oldest]);
    }
}

static inline u64 eng_geo_mix_chunk(u64 acc, const u8* p, u32 bytes)
{
    u64 h;
    if (bytes <= 128u) {
        h = eng_fast_hash64(p, bytes);
    } else {
#if defined(__aarch64__) && defined(__ARM_FEATURE_CRC32)
        u32 c0 = (u32)(acc >> 32) ^ bytes, c1 = (u32)acc ^ 0x9E3779B9u;
        const u32 span = bytes - 16u;
        for (u32 k = 0; k < 8u; k++) {
            const u32 off = (u32)(((u64)span * k) / 7u);
            u64 w0, w1;
            memcpy(&w0, p + off, 8);
            memcpy(&w1, p + off + 8, 8);
            c0 = __crc32cd(c0, w0);
            c1 = __crc32cd(c1, w1);
        }
        return ((u64)c0 << 32) | (u64)c1;
#else
        h = 1469598103934665603ull ^ bytes;
        const u32 span = bytes - 16u;
        for (u32 k = 0; k < 8u; k++) {
            const u32 off = (u32)(((u64)span * k) / 7u);
            u64 w0, w1;
            memcpy(&w0, p + off, 8);
            memcpy(&w1, p + off + 8, 8);
            h = (h ^ w0) * 1099511628211ull;
            h = (h ^ w1) * 1099511628211ull;
        }
#endif
    }
    return (acc ^ h ^ bytes) * 1099511628211ull;
}

static int eng_geo_key_eq(const eng_geo_key* a, const eng_geo_key* b)
{
    if (a->prim != b->prim || a->rebuild != b->rebuild ||
        a->layout_mask != b->layout_mask || a->base_offset != b->base_offset ||
        a->divider_mask != b->divider_mask || a->is_idx != b->is_idx ||
        a->n_batches != b->n_batches || a->n_attrs != b->n_attrs ||
        a->def_mask != b->def_mask)
        return 0;
    if (a->is_idx && (a->ia_loc != b->ia_loc || a->ia_off != b->ia_off ||
        a->ia_is_u32 != b->ia_is_u32 || a->base_index != b->base_index ||
        a->restart_en != b->restart_en || a->restart_val != b->restart_val))
        return 0;
    for (u32 i = 0; i < a->n_batches; i++)
        if (a->batches[i].first != b->batches[i].first ||
            a->batches[i].count != b->batches[i].count) return 0;
    for (u32 s = 0; s < a->n_attrs; s++)
        if (a->attr_loc[s] != b->attr_loc[s] || a->attr_off[s] != b->attr_off[s] ||
            a->attr_fmt[s] != b->attr_fmt[s]) return 0;
    u32 dm = a->def_mask;
    while (dm) {
        const u32 s = (u32)__builtin_ctz(dm);
        dm &= dm - 1u;
        if (memcmp(a->attr_def[s], b->attr_def[s], 16) != 0) return 0;
    }
    return 1;
}

static int eng_geo_build_key(u32 prim, int rebuild, const rsx_vertex_layout_plan* layout,
                             eng_geo_key* k, u64* out_hash)
{
    if (dc.n_immediate || dc.inl_bytes) return 0;
    const int is_idx = (dc.n_idx >= 1u && dc.n_idx <= 4u && !dc.n_arr);
    const int is_arr = (!dc.n_idx && dc.n_arr == 1u);
    if (!is_idx && !is_arr) return 0;
    u32 total = 0;
    if (is_idx) {
        for (u32 b = 0; b < dc.n_idx; b++) total += dc.idx[b].count;
    } else {
        total = dc.arr[0].count;
    }
    if (total < 18u || total > 262144u) return 0;

    k->prim = prim;
    k->rebuild = (u32)(rebuild != 0);
    k->layout_mask = layout->mask;
    k->base_offset = rsx_dsp_vertex_data_base_offset(&g.rsx);
    k->divider_mask = rsx_dsp_reg(&g.rsx, 0x1FC0);
    k->is_idx = (u32)is_idx;
    k->n_attrs = layout->count;
    k->def_mask = 0u;
    if (is_idx) {
        rsx_dsp_index_array ia;
        rsx_dsp_get_index_array(&g.rsx, &ia);
        k->ia_loc = ia.location ? RSX_LOCATION_MAIN : RSX_LOCATION_LOCAL;
        k->ia_off = ia.offset;
        k->ia_is_u32 = ia.is_u32;
        k->base_index = rsx_dsp_vertex_data_base_index(&g.rsx);
        k->restart_en = (u32)rsx_dsp_restart_index_enabled(&g.rsx, ia.is_u32);
        k->restart_val = k->restart_en ? rsx_dsp_restart_index(&g.rsx) : 0u;
        k->n_batches = dc.n_idx;
        for (u32 b = 0; b < dc.n_idx; b++) k->batches[b] = dc.idx[b];
    } else {
        k->ia_loc = k->ia_off = k->ia_is_u32 = 0u;
        k->base_index = k->restart_en = k->restart_val = 0u;
        k->n_batches = 1u;
        k->batches[0] = dc.arr[0];
    }
#if defined(__aarch64__) && defined(__ARM_FEATURE_CRC32)
    u32 c0 = 0x9E3779B9u, c1 = 0x85EBCA6Bu;
    c0 = __crc32cw(c0, k->prim);         c1 = __crc32cw(c1, k->rebuild);
    c0 = __crc32cw(c0, k->layout_mask);  c1 = __crc32cw(c1, k->base_offset);
    c0 = __crc32cw(c0, k->divider_mask); c1 = __crc32cw(c1, k->is_idx);
    c0 = __crc32cw(c0, k->n_batches);    c1 = __crc32cw(c1, k->n_attrs);
    if (is_idx) {
        c0 = __crc32cw(c0, k->ia_loc);     c1 = __crc32cw(c1, k->ia_off);
        c0 = __crc32cw(c0, k->ia_is_u32);  c1 = __crc32cw(c1, k->base_index);
        c0 = __crc32cw(c0, k->restart_en); c1 = __crc32cw(c1, k->restart_val);
    }
    for (u32 b = 0; b < k->n_batches; b++) {
        c0 = __crc32cw(c0, k->batches[b].first);
        c1 = __crc32cw(c1, k->batches[b].count);
    }
    for (u32 s = 0; s < layout->count; s++) {
        const u32 attr = layout->attrs[s];
        rsx_dsp_vertex_attr va;
        rsx_dsp_get_vertex_attr(&g.rsx, attr, &va);
        k->attr_loc[s] = va.location;
        k->attr_off[s] = va.offset;
        const u32 fmt = (va.type & 0xFu) | ((va.size & 0xFu) << 4) |
                        ((va.stride & 0xFFu) << 8) | ((va.frequency & 0xFFFFu) << 16);
        k->attr_fmt[s] = fmt;
        c0 = __crc32cw(c0, va.location ^ fmt);
        c1 = __crc32cw(c1, va.offset);
        if (!va.type || !va.size) {
            float def[4];
            rsx_dsp_vertex_default(&g.rsx, attr, def);
            memcpy(k->attr_def[s], def, 16);
            k->def_mask |= 1u << s;
            c0 = __crc32cw(c0, k->attr_def[s][0]); c1 = __crc32cw(c1, k->attr_def[s][1]);
            c0 = __crc32cw(c0, k->attr_def[s][2]); c1 = __crc32cw(c1, k->attr_def[s][3]);
        }
    }
    c0 = __crc32cw(c0, k->def_mask);
    c0 = __crc32cw(c0, c1);
    c1 = __crc32cw(c1, c0);
    *out_hash = ((u64)c0 << 32) | (u64)c1;
#else
    for (u32 s = 0; s < layout->count; s++) {
        const u32 attr = layout->attrs[s];
        rsx_dsp_vertex_attr va;
        rsx_dsp_get_vertex_attr(&g.rsx, attr, &va);
        k->attr_loc[s] = va.location;
        k->attr_off[s] = va.offset;
        k->attr_fmt[s] = (va.type & 0xFu) | ((va.size & 0xFu) << 4) |
                         ((va.stride & 0xFFu) << 8) | ((va.frequency & 0xFFFFu) << 16);
        if (!va.type || !va.size) {
            float def[4];
            rsx_dsp_vertex_default(&g.rsx, attr, def);
            memcpy(k->attr_def[s], def, 16);
            k->def_mask |= 1u << s;
        }
    }
    u64 h = eng_fast_hash64((const u8*)k, (u32)offsetof(eng_geo_key, batches));
    h ^= eng_fast_hash64((const u8*)k->batches, k->n_batches * (u32)sizeof(eng_batch));
    h = (h ^ eng_fast_hash64((const u8*)k->attr_loc, k->n_attrs * 4u)) * 1099511628211ull;
    h = (h ^ eng_fast_hash64((const u8*)k->attr_off, k->n_attrs * 4u)) * 1099511628211ull;
    h = (h ^ eng_fast_hash64((const u8*)k->attr_fmt, k->n_attrs * 4u)) * 1099511628211ull;
    *out_hash = h;
#endif
    return 1;
}

static int eng_geo_extract_streams(const rsx_vertex_layout_plan* layout,
                                   eng_geo_stream out[RSX_DSP_NUM_VERTEX_ATTR],
                                   u32* out_count)
{
    u32 n = 0;
    for (u32 s = 0; s < layout->count; s++) {
        const u32 attr = layout->attrs[s];
        const rsx_vertex_fetch_attr* f = &dc.fetch_plan.attr[attr];
        if (!f->desc.type || !f->desc.size) continue;
        if (!f->stable_base) return 0;
        const u32 base_addr = rsx_dsp_resolve_vertex_offset(dc.fetch_plan.base_offset, f->desc.offset);
        const u64 start = (u64)base_addr + (u64)f->stable_first * f->stride;
        const u64 bytes = (u64)(f->stable_last - f->stable_first) * f->stride + f->elem_size;
        if (!bytes || start > 0xFFFFFFFFull || bytes > 0xFFFFFFFFull || start + bytes > 0x100000000ull)
            return 0;
        out[n].loc = f->desc.location;
        out[n].off = (u32)start;
        out[n].bytes = (u32)bytes;
        n++;
    }
    *out_count = n;
    return 1;
}

static int eng_geo_content_hash(const eng_geo_key* k, const eng_geo_stream* streams,
                                u32 n_streams, u64* out_hash)
{
    u64 acc = 0xCBF29CE484222325ull;
    if (k->is_idx) {
        const u32 esz = k->ia_is_u32 ? 4u : 2u;
        for (u32 b = 0; b < k->n_batches; b++) {
            const u64 start = (u64)k->ia_off + (u64)k->batches[b].first * esz;
            const u64 bytes = (u64)k->batches[b].count * esz;
            if (!bytes || start > 0xFFFFFFFFull || bytes > 0xFFFFFFFFull || start + bytes > 0x100000000ull)
                return 0;
            const u8* p = eng_guest_ptr(NULL, k->ia_loc, (u32)start, (u32)bytes);
            if (!p) return 0;
            acc = eng_geo_mix_chunk(acc, p, (u32)bytes);
        }
    }
    for (u32 i = 0; i < n_streams; i++) {
        const u8* p = eng_guest_ptr(NULL, streams[i].loc, streams[i].off, streams[i].bytes);
        if (!p) return 0;
        acc = eng_geo_mix_chunk(acc, p, streams[i].bytes);
    }
    *out_hash = acc;
    return 1;
}

static void sink_end(void* user, const rsx_dispatch* r)
{
    (void)user; (void)r;
    if (g.ready && dc.n_packets) g.frame_draws++;
    if (!g.ready || !dc.n_packets) return;
    if (!dc.fetch_ok) { eng_drop(ENG_DROP_FETCH); return; }
    /* Mixed geometry sources have no defined concatenation here. Reject the
     * whole group instead of drawing partial/misordered geometry. */
    if (dc.n_immediate && (dc.n_arr || dc.n_idx || dc.inl_bytes ||
                          r->inline_dropped != dc.inline_dropped_at_begin)) {
        eng_drop(ENG_DROP_MIXED);
        return;
    }

    const u32 prim = g.rsx.current_primitive;
    /* Everything that becomes triangles -- lists, strips, fans, quads, quad
     * strips and polygons -- is REBUILT into one triangle list through an
     * index buffer. A host strip topology cannot express a restart cut, which
     * is the whole reason the reference engine rebuilds them, and rebuilding
     * is also what lets repeated references share an uploaded vertex. Points
     * and lines pass through as the guest issued them, and anything left that
     * would need an expansion this engine does not have is dropped rather
     * than drawn as something else. */
    rsx_topology topology = RSX_TOPOLOGY_TRIANGLES;
    int scratch = 0;
    const int rebuild = eng_topology_rebuild(prim, 0, &scratch) != 0;
    if (!rebuild) {
        if (rsx_primitive_needs_expansion(prim)) { eng_drop(ENG_DROP_TOPOLOGY); return; }
        topology = rsx_primitive_topology(prim);
        if (topology == RSX_TOPOLOGY_UNSUPPORTED) { eng_drop(ENG_DROP_TOPOLOGY); return; }
    }

    const u8* vp_uc = NULL;
    const u8* fp_uc = NULL;
    u32 vp_instrs = 0, fp_size = 0;
    eng_fp_meta_entry* fp_meta = NULL;
    const int fixed_prog = !eng_guest_programs(&vp_uc, &vp_instrs, &fp_uc, &fp_size, &fp_meta);

    rsx_vertex_layout_plan layout;
    eng_vertex_layout(&layout, fixed_prog);

    /* Static Geometry Cache lookup: skip index scan, vertex remap, vertex
     * fetch, topology expansion, and staging memcpy when a proven-static mesh
     * is already cached in a persistent GPU buffer and its content matches. */
    eng_geo_key geo_key;
    u64 geo_key_hash = 0;
    int geo_eligible = 0;
    eng_geo_entry* geo_slot = NULL;
    u32 geo_hit_handle = 0;
    u32 geo_hit_nverts = 0;
    int indexed = 0;
    u32 n_draw = 0;

    if (eng_geo_cache_enabled() && layout.stride &&
        eng_geo_build_key(prim, rebuild, &layout, &geo_key, &geo_key_hash)) {
        geo_eligible = 1;
        const u32 set = (u32)(geo_key_hash ^ (geo_key_hash >> 32)) & (ENG_GEO_CACHE_SETS - 1u);
        eng_geo_entry* base = &s_geo_cache[set * ENG_GEO_CACHE_WAYS];
        for (u32 w = 0; w < ENG_GEO_CACHE_WAYS; w++) {
            if (base[w].valid && base[w].key_hash == geo_key_hash &&
                eng_geo_key_eq(&base[w].key, &geo_key)) {
                geo_slot = &base[w];
                break;
            }
        }
        if (geo_slot && geo_slot->geo_handle) {
            int ok = 1;
            int uses_main = (geo_key.is_idx && geo_key.ia_loc == RSX_LOCATION_MAIN);
            for (u32 s = 0; !uses_main && s < geo_slot->n_vstreams; s++)
                if (geo_slot->vstreams[s].loc == RSX_LOCATION_MAIN) uses_main = 1;
            if (uses_main ||
                geo_slot->checked_frame != g.frames ||
                geo_slot->checked_vram_gen != g.vram_write_gen) {
                u64 chash = 0;
                if (!eng_geo_content_hash(&geo_key, geo_slot->vstreams, geo_slot->n_vstreams, &chash) ||
                    chash != geo_slot->content_hash) {
                    ok = 0;
                } else {
                    geo_slot->checked_frame = g.frames;
                    geo_slot->checked_vram_gen = g.vram_write_gen;
                }
            }
            if (ok) {
                geo_hit_handle = geo_slot->geo_handle;
                geo_hit_nverts = geo_slot->n_verts;
                n_draw = geo_slot->n_draw;
                indexed = (int)geo_slot->indexed;
                geo_slot->last_use = g.frames;
            } else {
                eng_geo_entry_release(geo_slot);
            }
        }
    }

    int fast_u16 = 0;
    int deferred_fetch = 0;
    dc_fast_u16_info fast_u16_info;
    const int can_stage_direct = (g.be->draw_stage_begin != NULL && g.be->draw_stage_commit != NULL);

    if (!geo_hit_handle) {
        if (rebuild && prim == RSX_PRIMITIVE_TRIANGLES && layout.stride &&
            dc_prepare_fast_u16_triangles(&layout, &fast_u16_info)) {
            fast_u16 = 1;
            indexed = 1;
            n_draw = fast_u16_info.count - (fast_u16_info.count % 3u);
            if (!n_draw) { eng_drop(ENG_DROP_EMPTY); return; }
        } else {
            dc_fetch_ex(&layout, rebuild, can_stage_direct ? &deferred_fetch : NULL);
            if (!dc.fetch_ok) { eng_drop(ENG_DROP_FETCH); return; }
            if (!dc.n_verts) { eng_drop(ENG_DROP_EMPTY); return; }

            n_draw = dc.n_source_refs;
            if (rebuild) {
                if (!eng_topology_rebuild(prim, dc.refs_remapped, &indexed)) {
                    eng_drop(ENG_DROP_TOPOLOGY);
                    return;
                }
                n_draw = indexed
                    ? rsx_draw_engine_topology_index_count(prim, dc.n_source_refs,
                                                           dc.cuts, dc.n_cuts)
                    : dc.n_source_refs - dc.n_source_refs % 3u;
            }
            if (!n_draw) { eng_drop(ENG_DROP_EMPTY); return; }
        }
    }

    rsx_be_render_state rs;
    rsx_draw_engine_decode_render_state(&g.rsx, &rs);

    u32 targets[RSX_BE_MAX_COLOR_TARGETS];
    const u32 n_targets = eng_current_target_set(targets);
    if (!n_targets) { eng_drop(ENG_DROP_TARGET); return; }
    const u32 target = targets[0];

    rsx_dsp_surface sf;
    rsx_dsp_viewport vp;
    rsx_dsp_get_surface(&g.rsx, &sf);
    rsx_dsp_get_viewport(&g.rsx, &vp);
    const u32 zslot = eng_zdepth_get(sf.zeta_location, sf.zeta_offset,
                                     sf.clip_w, sf.clip_h);

    /* A guest program pair that will not translate has no fallback: the draw
     * is dropped, as the reference engine drops it. Substituting the built-in
     * program would draw the geometry in the wrong colours, which is harder to
     * see than a missing object and hides the translation failure. */
    int pipeline_is_fixed = 1;
    u32 tex_used = 0;
    u64 fp_hash = 0;
    const u32 pipeline = eng_pipeline_get(&layout, &rs,
                                          eng_surface_format(sf.color_format),
                                          n_targets, fixed_prog, vp_uc, vp_instrs,
                                          fp_uc, fp_size, fp_meta,
                                          &pipeline_is_fixed, &tex_used,
                                          &fp_hash);
    if (!pipeline) { eng_drop(ENG_DROP_PIPELINE); return; }
    if (fp_hash && eng_debug_fp(fp_hash, pipeline)) return;

    /* Textures before any pipeline or target binding: a cache refresh can
     * replace a resource, and the backend is free to submit while doing it.
     * Backend bind_textures / bind_vertex_textures only read slots whose bit
     * is set in tex_mask / vtex_mask, so skip per-draw full-array zeroing. */
    u32 textures[RSX_BE_MAX_TEXTURES];
    rsx_be_sampler_desc samplers[RSX_BE_MAX_TEXTURES];
    u32 vtextures[RSX_BE_MAX_VERTEX_TEXTURES];
    rsx_be_sampler_desc vsamplers[RSX_BE_MAX_VERTEX_TEXTURES];
    const u32 tex_mask = tex_used ? sink_bind_textures(targets, n_targets, zslot, tex_used,
                                                       textures, samplers) : 0u;
    if (tex_mask == ENG_INVALID) { eng_drop(ENG_DROP_TEXTURE); return; }
    const u32 vmask_in = eng_vtex_mask();
    const u32 vtex_mask = vmask_in ? sink_bind_vertex_textures(vmask_in, vtextures,
                                                               vsamplers) : 0u;

    if (indexed && !geo_hit_handle && !fast_u16 && !deferred_fetch) {
        if (!dc_reserve_indices(n_draw)) { eng_drop(ENG_DROP_MEMORY); return; }
        rsx_draw_engine_write_topology_indices(
            prim, dc.n_source_refs, dc.cuts, dc.n_cuts,
            dc.refs_remapped ? dc.ref_remap.occurrence_to_unique : NULL,
            g.indices);
    }

    /* The transform constant block, then the viewport epilogue the vertex
     * program's tail multiplies by: RSX window coordinates mapped into the
     * host's clip space (rsx_live_draw.c:6143-6156). */
    const float W = sf.clip_w ? (float)sf.clip_w : (float)g.width;
    const float H = sf.clip_h ? (float)sf.clip_h : (float)g.height;
    /* The guest viewport is in pixels; an antialiased surface's clip is in
     * samples (aa_sx x aa_sy per pixel), so map NDC over the pixel extent. */
    const float Wv = W / (float)sf.aa_sx;
    const float Hv = H / (float)sf.aa_sy;
    float xf[8] = { 1, 1, 1, 0, 0, 0, 0, 0 };
    if (vp.scale[0] != 0.0f || vp.translate[0] != 0.0f) {
        xf[0] = vp.scale[0] / (Wv * 0.5f);
        xf[1] = -(vp.scale[1] / (Hv * 0.5f));
        xf[2] = vp.scale[2];
        xf[4] = (vp.translate[0] - Wv * 0.5f) / (Wv * 0.5f);
        xf[5] = -((vp.translate[1] - Hv * 0.5f) / (Hv * 0.5f));
        xf[6] = vp.translate[2];
    }
    int vp_cb_changed = 0;
    if (!g.vp_cb_valid || g.vp_cb_const_gen != g.rsx.vp_const_gen) {
        memcpy(g.vp_cb, g.rsx.constants, RSX_DSP_NUM_CONSTANTS * 16u);
        g.vp_cb_valid = 1;
        g.vp_cb_const_gen = g.rsx.vp_const_gen;
        vp_cb_changed = 1;
    }
    if (vp_cb_changed || !g.vp_cb_gen || memcmp(g.vp_cb_last_xf, xf, sizeof xf) != 0) {
        memcpy(g.vp_cb + RSX_DSP_NUM_CONSTANTS * 16u, xf, sizeof xf);
        memcpy(g.vp_cb_last_xf, xf, sizeof xf);
        g.vp_cb_gen++;
    }

    /* The buffered fragment constants, then fp_alpha: the layout
     * rsx_fp_decompile_buffered_ex compiled the shader against. */
    const u32 nslots = g.fp_constants.count ? g.fp_constants.count : 1u;
    const u32 fp_bytes = (nslots + 1u) * 16u;
    if (g.fp_cb_cap < fp_bytes) {
        u8* n = (u8*)realloc(g.fp_cb, fp_bytes);
        if (!n) { eng_drop(ENG_DROP_MEMORY); return; }
        g.fp_cb = n;
        g.fp_cb_cap = fp_bytes;
    }
    memset(g.fp_cb, 0, fp_bytes);
    if (g.fp_constants.count)
        memcpy(g.fp_cb, g.fp_constants.values, g.fp_constants.count * 16u);
    { float* alpha = (float*)(g.fp_cb + nslots * 16u);
      alpha[0] = rsx_fp_alpha_ref(rs.alpha_ref_raw, rs.alpha_ref_format);
      /* Window convention for WPOS (rsx_fp_decompiler.c, _rsx_wpos): SET_SHADER_WINDOW
       * height in bits 0-11, origin (1 = BOTTOM) in 12-15, pixel centers (1 = INTEGER)
       * in 16-19. */
      const u32 win = rsx_dsp_reg(&g.rsx, 0x1D88);
      alpha[1] = ((win >> 12) & 0xFu) ? (float)(win & 0xFFFu) : 0.0f;
      alpha[2] = ((win >> 16) & 0xFu) ? -0.5f : 0.0f;
      alpha[3] = 0.0f; }

    pd_note(targets, n_targets, zslot, &rs, pipeline, tex_mask);

    /* The depth attachment is cleared the first time it is bound, so a title
     * that never clears its shadow zeta still tests against something. */
    const u32 depth_handle = (zslot != ENG_INVALID) ? g.zdepths[zslot].handle : 0;
    if (zslot != ENG_INVALID && !g.zdepths[zslot].cleared) {
        g.be->clear_depth_stencil(g.be->user, depth_handle,
                                  RSX_BE_CLEAR_DEPTH | RSX_BE_CLEAR_STENCIL,
                                  1.0f, 0);
        g.zdepths[zslot].cleared = 1;
        g.zdepths[zslot].had_write = 0;
    }

    u32 handles[RSX_BE_MAX_COLOR_TARGETS];
    for (u32 i = 0; i < n_targets; i++) handles[i] = g.surfaces[targets[i]].handle;
    g.be->bind_targets(g.be->user, handles, n_targets, depth_handle);
    g.be->bind_pipeline(g.be->user, pipeline);
    if (g.be->bind_vs_constants_gen)
        g.be->bind_vs_constants_gen(g.be->user, g.vp_cb, ENG_VP_CB_BYTES, g.vp_cb_gen);
    else
        g.be->bind_vs_constants(g.be->user, g.vp_cb, ENG_VP_CB_BYTES);
    g.be->bind_ps_constants(g.be->user, g.fp_cb, fp_bytes);
    g.be->bind_textures(g.be->user, textures, samplers, tex_mask);
    g.be->bind_vertex_textures(g.be->user, vtextures, vsamplers, vtex_mask);
    g.be->set_viewport(g.be->user, 0.0f, 0.0f, W, H);

    {
        u32 sc[4];
        eng_scissor_rect(&sf, g.surfaces[target].w, g.surfaces[target].h, sc);
        g.be->set_scissor(g.be->user, sc[0], sc[1], sc[2], sc[3]);
    }
    /* Dynamic, and deliberately outside the pipeline key. */
    g.be->set_stencil_ref(g.be->user,
                          rsx_dsp_reg(&g.rsx, M_STENCIL_FUNC_REF) & 0xFFu);
    /* The bounds too: a deferred renderer moves them between its light and
     * sky passes without changing anything else. Raw floats, as written. */
    if (g.be->set_depth_bounds) {
        const u32 lo = rsx_dsp_reg(&g.rsx, M_DEPTH_BOUNDS_MIN);
        const u32 hi = rsx_dsp_reg(&g.rsx, M_DEPTH_BOUNDS_MAX);
        float fmin, fmax;
        memcpy(&fmin, &lo, sizeof fmin);
        memcpy(&fmax, &hi, sizeof fmax);
        g.be->set_depth_bounds(g.be->user, fmin, fmax);
    }

    /* Polygon offset: dynamic state, like the stencil reference. The
     * enable that applies is the one for what the primitive rasterises as. */
    if (g.be->set_depth_bias) {
        float slope = 0.0f, units = 0.0f;
        const u32 en = topology == RSX_TOPOLOGY_POINTS ? M_POLY_OFFSET_POINT
                     : (topology == RSX_TOPOLOGY_LINES || topology == RSX_TOPOLOGY_LINE_STRIP)
                       ? M_POLY_OFFSET_LINE : M_POLY_OFFSET_FILL;
        if (eng_poly_offset_on() && (rsx_dsp_reg(&g.rsx, en) & 1u)) {
            const u32 f = rsx_dsp_reg(&g.rsx, M_POLY_OFFSET_FACTOR);
            const u32 b = rsx_dsp_reg(&g.rsx, M_POLY_OFFSET_BIAS);
            memcpy(&slope, &f, sizeof slope);
            memcpy(&units, &b, sizeof units);
            if (slope != slope) slope = 0.0f;   /* NaN */
            if (units != units) units = 0.0f;
        }
        g.be->set_depth_bias(g.be->user, slope, units,
                             /* SURFACE_FORMAT depth: 1 Z16, 2 Z24S8 */
                             sf.depth_format == 1u ? 16u : 24u);
    }

    /* Constant blend color (NV4097_SET_BLEND_COLOR 0x031C / 0x037C) for
     * GL_CONSTANT_COLOR / GL_CONSTANT_ALPHA blend factors (0x8001..0x8004). */
    if (g.be->set_blend_color) {
        const u32 bc = rsx_dsp_reg(&g.rsx, M_BLEND_COLOR);
        float br, bg, bb, ba;
        if (sf.color_format == RSX_SURFACE_FMT_F_W16Z16Y16X16) {
            const u32 bc2 = rsx_dsp_reg(&g.rsx, M_BLEND_COLOR2);
            br = rsx_fp_alpha_ref(bc & 0xFFFFu, 14u);
            bg = rsx_fp_alpha_ref(bc >> 16, 14u);
            bb = rsx_fp_alpha_ref(bc2 & 0xFFFFu, 14u);
            ba = rsx_fp_alpha_ref(bc2 >> 16, 14u);
        } else {
            br = (float)((bc >> 16) & 0xFFu) / 255.0f;
            bg = (float)((bc >>  8) & 0xFFu) / 255.0f;
            bb = (float)( bc        & 0xFFu) / 255.0f;
            ba = (float)((bc >> 24) & 0xFFu) / 255.0f;
        }
        g.be->set_blend_color(g.be->user, br, bg, bb, ba);
    }

    if (geo_hit_handle) {
        g.be->draw_geo(g.be->user, topology, geo_hit_handle, geo_hit_nverts,
                       layout.stride, indexed ? n_draw : 0);
    } else {
        const u32 uploaded = indexed ? dc.n_verts : n_draw;
        const u32 vb_bytes = uploaded * layout.stride;
        const u32 ib_bytes = indexed ? n_draw * 4u : 0u;
        u8* stage_vb = NULL;
        u32* stage_ib = NULL;
        u32 stage_vb_off = 0, stage_ib_off = 0;
        int direct_staged = 0;
        const void* src_vb = dc.verts;
        const u32* src_ib = indexed ? g.indices : NULL;

        if (fast_u16 || deferred_fetch) {
            if (can_stage_direct && vb_bytes &&
                g.be->draw_stage_begin(g.be->user, vb_bytes, ib_bytes,
                                       &stage_vb, &stage_ib,
                                       &stage_vb_off, &stage_ib_off)) {
                direct_staged = 1;
                src_vb = stage_vb;
                src_ib = indexed ? stage_ib : NULL;
            } else {
                if (!dc_reserve_verts(vb_bytes)) { eng_drop(ENG_DROP_MEMORY); return; }
                if (indexed && !dc_reserve_indices(n_draw)) { eng_drop(ENG_DROP_MEMORY); return; }
                stage_vb = dc.verts;
                stage_ib = indexed ? g.indices : NULL;
                src_vb = dc.verts;
                src_ib = indexed ? g.indices : NULL;
            }
            if (fast_u16) {
                if (!rsx_vertex_fetch_seq(&dc.fetch_plan, fast_u16_info.min_v,
                                          fast_u16_info.base_index, fast_u16_info.span,
                                          stage_vb)) {
                    dc_fetch_fail_note("vertex fetch seq", 0, 0, 0, fast_u16_info.span);
                    eng_drop(ENG_DROP_FETCH);
                    return;
                }
                dc_write_fast_u16_indices(fast_u16_info.run, n_draw,
                                          fast_u16_info.min_v, stage_ib);
            } else {
                if (!rsx_vertex_fetch_many(&dc.fetch_plan, dc.refs, uploaded,
                                           layout.stride ? stage_vb : NULL)) {
                    dc_fetch_fail_note("vertex fetch", 0, 0, 0, uploaded);
                    eng_drop(ENG_DROP_FETCH);
                    return;
                }
                if (indexed) {
                    rsx_draw_engine_write_topology_indices(
                        prim, dc.n_source_refs, dc.cuts, dc.n_cuts,
                        dc.refs_remapped ? dc.ref_remap.occurrence_to_unique : NULL,
                        stage_ib);
                }
            }
        }

        u32 promoted_handle = 0;
        if (geo_eligible && uploaded && layout.stride) {
            eng_geo_stream streams[RSX_DSP_NUM_VERTEX_ATTR];
            u32 n_streams = 0;
            u64 chash = 0;
            if (eng_geo_extract_streams(&layout, streams, &n_streams) &&
                eng_geo_content_hash(&geo_key, streams, n_streams, &chash)) {
                if (geo_slot && geo_slot->valid && !geo_slot->geo_handle &&
                    geo_slot->content_hash == chash &&
                    geo_slot->n_verts == uploaded && geo_slot->n_draw == n_draw &&
                    geo_slot->indexed == (u32)indexed) {
                    /* Second consecutive matching sighting -> promote to persistent GPU buffer! */
                    const u32 total_bytes = ((vb_bytes + 255u) & ~255u) + ib_bytes;
                    if (total_bytes <= (32u << 20)) {
                        eng_geo_cache_evict_budget(total_bytes);
                        promoted_handle = g.be->geo_create(
                            g.be->user, src_vb, vb_bytes,
                            indexed ? src_ib : NULL, ib_bytes);
                        if (promoted_handle) {
                            geo_slot->geo_handle = promoted_handle;
                            geo_slot->total_bytes = total_bytes;
                            geo_slot->last_use = g.frames;
                            geo_slot->checked_frame = g.frames;
                            geo_slot->checked_vram_gen = g.vram_write_gen;
                            g.geo_cache_bytes += total_bytes;
                        }
                    }
                } else {
                    /* First sighting or mutated content: record metadata for stability check. */
                    if (!geo_slot) {
                        const u32 set = (u32)(geo_key_hash ^ (geo_key_hash >> 32)) & (ENG_GEO_CACHE_SETS - 1u);
                        eng_geo_entry* base = &s_geo_cache[set * ENG_GEO_CACHE_WAYS];
                        if (!base[0].valid) geo_slot = &base[0];
                        else if (!base[1].valid) geo_slot = &base[1];
                        else geo_slot = (base[0].last_use <= base[1].last_use) ? &base[0] : &base[1];
                        eng_geo_entry_release(geo_slot);
                    }
                    geo_slot->valid = 1;
                    geo_slot->key_hash = geo_key_hash;
                    geo_slot->key = geo_key;
                    geo_slot->content_hash = chash;
                    geo_slot->geo_handle = 0;
                    geo_slot->n_verts = uploaded;
                    geo_slot->n_draw = n_draw;
                    geo_slot->indexed = (u32)indexed;
                    geo_slot->total_bytes = 0;
                    geo_slot->last_use = g.frames;
                    geo_slot->checked_frame = g.frames;
                    geo_slot->checked_vram_gen = g.vram_write_gen;
                    geo_slot->n_vstreams = n_streams;
                    if (n_streams)
                        memcpy(geo_slot->vstreams, streams, n_streams * sizeof(eng_geo_stream));
                }
            }
        }
        if (promoted_handle) {
            g.be->draw_geo(g.be->user, topology, promoted_handle, uploaded,
                           layout.stride, indexed ? n_draw : 0);
        } else if (direct_staged) {
            g.be->draw_stage_commit(g.be->user, topology, stage_vb_off, uploaded,
                                    layout.stride, indexed ? stage_ib_off : 0u,
                                    indexed ? n_draw : 0u);
        } else {
            g.be->draw(g.be->user, topology, src_vb, uploaded, layout.stride,
                       indexed ? src_ib : NULL, indexed ? n_draw : 0);
        }
    }
    /* Counted only when the draw ran the guest's OWN programs, which is what
     * the test hook means: a draw through the built-in pair is a draw, not
     * evidence that the decompile-translate-compile path worked. */
    if (!pipeline_is_fixed) g.guest_draws++;

    if (rs.color_mask) {
        eng_surfaces_wrote(targets, n_targets);
        for (u32 i = 0; i < n_targets; i++) eng_surface_own(targets[i], &sf);
    }
    if (zslot != ENG_INVALID && rs.depth_test && rs.depth_write) {
        g.zdepths[zslot].had_write = 1;
        g.zdepths[zslot].snapshot_valid = 0;
        eng_zdepth_wrote(zslot, &sf);
    } else if (zslot != ENG_INVALID && sf.depth_format != 1u && eng_stencil_writes(&rs)) {
        /* Stencil only: the depth values are unchanged (had_write, the
         * depth snapshot's input, stays), the zeta's memory is not. */
        eng_zdepth_wrote(zslot, &sf);
    }
}

static void sink_clear(void* user, const rsx_dispatch* r, u32 mask)
{
    (void)user; (void)r;
    if (!g.ready) return;
    g.frame_clears++;
    u32 targets[RSX_BE_MAX_COLOR_TARGETS];
    const u32 n_targets = eng_current_target_set(targets);
    if (!n_targets) return;
    if (pd_capturing()) {
        rsx_dsp_surface zs;
        rsx_dsp_get_surface(&g.rsx, &zs);
        pd_note(targets, n_targets,
                eng_zdepth_get(zs.zeta_location, zs.zeta_offset, zs.clip_w, zs.clip_h),
                NULL, 0, 0);
    }

    rsx_dsp_surface sf;
    rsx_dsp_get_surface(&g.rsx, &sf);
    if (mask & (RSX_CLEAR_COLOR_R | RSX_CLEAR_COLOR_G |
                RSX_CLEAR_COLOR_B | RSX_CLEAR_COLOR_A)) {
        const u32 c = rsx_dsp_clear_color(&g.rsx);
        const float rgba[4] = {
            (float)((c >> 16) & 0xFF) / 255.0f,
            (float)((c >>  8) & 0xFF) / 255.0f,
            (float)( c        & 0xFF) / 255.0f,
            (float)((c >> 24) & 0xFF) / 255.0f,
        };
        /* Every target the set names, not only A: a deferred pass clears its
         * whole G-buffer in one CLEAR_SURFACE, and B, C and D would otherwise
         * keep whatever the last frame left in them. Each only where the
         * clip and the scissor let the clear through (eng_clear_rect). */
        int wrote = 0;
        for (u32 i = 0; i < n_targets; i++) {
            const eng_surface* s = &g.surfaces[targets[i]];
            u32 rc[4];
            const int part = eng_clear_rect(&sf, s->w, s->h, rc);
            if (!part) continue;
            if (part == 2 && g.be->clear_color_rect) {
                eng_log_rect_clear("colour", rc, s->w, s->h);
                g.be->clear_color_rect(g.be->user, s->handle, rgba,
                                       rc[0], rc[1], rc[2], rc[3]);
            } else
                g.be->clear_color(g.be->user, s->handle, rgba);
            wrote = 1;
        }
        if (wrote) {
            eng_surfaces_wrote(targets, n_targets);
            for (u32 i = 0; i < n_targets; i++) eng_surface_own(targets[i], &sf);
        }
    }
    if (mask & (RSX_CLEAR_DEPTH | RSX_CLEAR_STENCIL)) {
        const u32 zslot = eng_zdepth_get(sf.zeta_location, sf.zeta_offset,
                                         sf.clip_w, sf.clip_h);
        if (zslot == ENG_INVALID) return;
        /* A depth target is at least the canvas (eng_zdepth_get), so a
         * shadow map's clip is smaller than it all the same; a clear that
         * covers everything the zeta was ever bound with is a whole clear,
         * which the backend folds into the next pass. */
        const eng_zdepth* z = &g.zdepths[zslot];
        u32 rc[4];
        const int part = eng_clear_rect(&sf, z->w, z->h, rc);
        if (!part) return;
        const int partial = part == 2 && g.be->clear_depth_stencil_rect &&
                            !(rc[0] == 0 && rc[1] == 0 &&
                              rc[2] >= z->ext_w && rc[3] >= z->ext_h);
        u32 flags = 0;
        if (mask & RSX_CLEAR_DEPTH)   flags |= RSX_BE_CLEAR_DEPTH;
        if (mask & RSX_CLEAR_STENCIL) flags |= RSX_BE_CLEAR_STENCIL;
        /* ZSTENCIL_CLEAR_VALUE is laid out as the zeta is: depth24 << 8 |
         * stencil8 for Z24S8, a bare depth16 for Z16 (SURFACE_FORMAT depth
         * field 1). Read as Z24S8, a Z16 surface's 0xFFFF -- its far plane --
         * would clear it to 255/16777215, nearly the near plane, and every
         * LESS or LEQUAL draw into it would then fail. The nv40 reset
         * 0xFFFFFF00 seeded by rsx_dispatch_init clears to 1.0 / 0, and the
         * FIFO walker writes it again at every flip, as the RSX does. A 0 is
         * the near plane: a title that sets 0 and never writes the register
         * again gets the far plane back from the next flip, not from here. */
        const u32 zs = rsx_dsp_reg(&g.rsx, M_ZSTENCIL_CLEAR);
        const int z16 = sf.depth_format == 1u;
        const float depth = z16 ? (float)(zs & 0xFFFFu) / 65535.0f
                                : (float)(zs >> 8) / 16777215.0f;
        const u32 handle = g.zdepths[zslot].handle;
        if (partial) {
            eng_log_rect_clear("depth", rc, z->w, z->h);
            /* The rest of a target nothing initialised yet starts as the
             * first bind would leave it (sink_end). */
            if (!g.zdepths[zslot].cleared)
                g.be->clear_depth_stencil(g.be->user, handle,
                                          RSX_BE_CLEAR_DEPTH | RSX_BE_CLEAR_STENCIL,
                                          1.0f, 0);
            g.be->clear_depth_stencil_rect(g.be->user, handle, flags, depth,
                                           z16 ? 0 : (u8)(zs & 0xFFu),
                                           rc[0], rc[1], rc[2], rc[3]);
        } else {
            g.be->clear_depth_stencil(g.be->user, handle, flags,
                                      depth, z16 ? 0 : (u8)(zs & 0xFFu));
        }
        g.zdepths[zslot].cleared = 1;
        if (mask & RSX_CLEAR_DEPTH) {
            /* A clear invalidates the older published depth image; the next
             * texture consumer resolves the newly written pass exactly once.
             * Past a partial clear the rest still holds what was drawn. */
            if (!partial) g.zdepths[zslot].had_write = 0;
            g.zdepths[zslot].snapshot_valid = 0;
            eng_zdepth_wrote(zslot, &sf);
        } else if (!z16) {
            /* A stencil-only clear rewrites the low byte of every Z24S8 word
             * it covers (D71). */
            eng_zdepth_wrote(zslot, &sf);
        }
    }
}

/* Resolve a flip's buffer id to a REGISTERED surface rather than whatever is
 * currently bound: the live target at that instant is often an offscreen
 * shadow or post-process surface, and copying it presents black despite the
 * scene's draws having executed (rsx_live_draw.c:7557-7570). */
static u32 eng_present_surface(u32 buffer_id, int* pitch_mismatch)
{
    *pitch_mismatch = 0;
    if (buffer_id < 8 && g.display_buffers[buffer_id].valid) {
        const eng_display_buffer* d = &g.display_buffers[buffer_id];
        /* The video out reads the buffer's memory with the buffer's pitch, so
         * a surface laid out with that pitch is the picture; among several at
         * the address, the one written last. Any surface there otherwise. */
        u32 best = ENG_INVALID, any = ENG_INVALID;
        for (u32 i = 0; i < g.n_surfaces; i++) {
            const eng_surface* s = &g.surfaces[i];
            if (!s->handle || s->location != d->location || s->offset != d->offset) continue;
            if (any == ENG_INVALID || s->color_serial > g.surfaces[any].color_serial) any = i;
            /* Pitch 0: never set (above); a surface of exactly the buffer's
             * size is taken as laid out like it. */
            const int same_layout = s->pitch == d->pitch ||
                (!s->pitch && s->w == d->width && s->h == d->height);
            if (same_layout &&
                (best == ENG_INVALID || s->color_serial > g.surfaces[best].color_serial))
                best = i;
        }
        if (best != ENG_INVALID) return best;
        if (any != ENG_INVALID) {
            static u32 logs = 0;
            if (PS3_LOG_FIRST(logs, 8))
                fprintf(stderr, "[rsx engine] flip of buffer %u (0x%08X, pitch %u): the surface"
                                " there has pitch %u (%ux%u); not the picture the video"
                                " out would scan, so the last image stays\n",
                        buffer_id, d->offset, d->pitch, g.surfaces[any].pitch,
                        g.surfaces[any].w, g.surfaces[any].h);
            *pitch_mismatch = 1;
            return any;
        }
    }
    return eng_current_surface();
}

/* The running totals of reads of part of another colour surface (D87), one
 * stderr line every ENG_SURFACE_READS_EVERY presents, uncapped; the harness
 * reports the last one (boot_game.py, surface_reads). */
#define ENG_SURFACE_READS_EVERY 600u
static void eng_surface_reads_log(void)
{
    fprintf(stderr, "[rsx engine] surface reads after %u frames: s %llu i %llu,"
                    " i to guest memory: stale %llu in_step %llu failed %llu, cube %llu,"
                    " display buffer %llu taken %llu, stores %llu taken %llu,"
                    " border %llu stored %llu bytes %llu clean %llu refused %llu plain %llu\n",
            g.frames, (unsigned long long)g.reads_s, (unsigned long long)g.reads_i,
            (unsigned long long)g.reads_i_stale, (unsigned long long)g.reads_i_in_step,
            (unsigned long long)g.reads_i_failed, (unsigned long long)g.reads_cube,
            (unsigned long long)g.reads_db, (unsigned long long)g.reads_db_taken,
            (unsigned long long)g.stores_db, (unsigned long long)g.stores_db_taken,
            (unsigned long long)g.reads_b, (unsigned long long)g.reads_b_stored,
            (unsigned long long)g.reads_b_bytes, (unsigned long long)g.reads_b_clean,
            (unsigned long long)g.reads_b_refused, (unsigned long long)g.reads_b_plain);
    fprintf(stderr, "[rsx engine] overlapping surfaces after %u frames: copies %llu\n",
            g.frames, (unsigned long long)g.overlap_copies);
    fprintf(stderr, "[rsx engine] mipmapped surface reads after %u frames: %llu\n",
            g.frames, (unsigned long long)g.reads_mips);
    fprintf(stderr, "[rsx engine] draws dropped after %u frames: fetch %llu mixed %llu"
                    " topology %llu empty %llu target %llu pipeline %llu texture %llu,"
                    " pipelines %u, memory %llu, shared surfaces %llu, stale siblings %llu\n",
            g.frames, s_drops[ENG_DROP_FETCH], s_drops[ENG_DROP_MIXED],
            s_drops[ENG_DROP_TOPOLOGY], s_drops[ENG_DROP_EMPTY], s_drops[ENG_DROP_TARGET],
            s_drops[ENG_DROP_PIPELINE], s_drops[ENG_DROP_TEXTURE], g.n_pipelines,
            s_drops[ENG_DROP_MEMORY], (unsigned long long)g.surfaces_shared,
            (unsigned long long)g.siblings_stale);
}

static void eng_present(u32 buffer_id)
{
    if (!g.ready) return;
    int pitch_mismatch = 0;
    const u32 target = eng_present_surface(buffer_id, &pitch_mismatch);
    if (target == ENG_INVALID) return;
    const int took = eng_take_guest_writes(target);
    g.surfaces[target].last_use = g.frames;
    { const eng_display_buffer* pd = eng_display_buffer_at(&g.surfaces[target]);
      if (pd && eng_db_log()) {
          static u32 s_at_present[8];
          const u32 bi = (u32)(pd - g.display_buffers);
          const u32 puts = eng_db_puts(pd);
          const u64 last = __atomic_load_n(&s_db_last_put_ns[bi], __ATOMIC_RELAXED);
          fprintf(stderr, "[db] present frame %u buffer %u puts %u (+%u) last-put %lld us ago%s\n",
                  g.frames, bi, puts, puts - s_at_present[bi],
                  last ? (long long)((eng_now_ns() - last) / 1000u) : -1ll, took ? " took" : "");
          s_at_present[bi] = puts;
      } }
    if (getenv("PS3RECOMP_METAL_FRAME_DUMP") && g.frames % 120 == 0) {
        u32 current = eng_current_surface();
        fprintf(stderr, "[rsx capture] frame=%u buffer=%u selected=%u current=%u draws=%u surfaces=%u\n",
                g.frames, buffer_id, target, current, g.guest_draws, g.n_surfaces);
        for (u32 i = 0; i < g.n_surfaces; ++i)
            fprintf(stderr, "[rsx capture] surface %u loc=%u offset=%08X size=%ux%u handle=%u\n",
                    i, g.surfaces[i].location, g.surfaces[i].offset,
                    g.surfaces[i].w, g.surfaces[i].h, g.surfaces[i].handle);
    }
    pd_present(target);
    g.last_present_surface = target;
    g.last_frame_draws  = g.frame_draws;
    g.last_frame_clears = g.frame_clears;
    g.frame_draws = g.frame_clears = 0;
    /* The display buffer is width x height at the surface's top left; a
     * larger target at its address (a 1440x1080 pass over a 1280x720 buffer)
     * shows only that rectangle (cellGcmSetDisplayBuffer). */
    const eng_display_buffer* d = buffer_id < 8 && g.display_buffers[buffer_id].valid
                                ? &g.display_buffers[buffer_id] : NULL;
    const eng_surface* ps = &g.surfaces[target];
    /* An antialiased surface is stored at sample resolution. */
    const u32 ax = (ps->aa_grid & 0xFFu) ? (ps->aa_grid & 0xFFu) : 1u;
    const u32 ay = (ps->aa_grid >> 8) ? (ps->aa_grid >> 8) : 1u;
    const u32 dw = d ? d->width * ax : 0, dh = d ? d->height * ay : 0;
    if (pitch_mismatch && d && g.be->present_rect && g.last_rect_w == dw && g.last_rect_h == dh) {
        /* Only a surface of another pitch is at the buffer's address (as GT6's
         * buffer 0 had a 1024x1024 surface over it, which was this engine's own
         * binding of a depth-only pass's stale colour registers, not a GT6
         * target; 0058, D84): the video out would scan that
         * memory at the buffer's pitch, which is not this surface's top-left.
         * Present the last good image of this size again instead (surface 0:
         * the backend's last rectangle), so no crop of it is shown. */
        g.be->present_rect(g.be->user, 0, dw, dh);
    } else if (d && g.be->present_rect && ps->location == d->location && ps->offset == d->offset &&
        (dw < ps->w || dh < ps->h)) {
        g.last_rect_w = dw < ps->w ? dw : ps->w;
        g.last_rect_h = dh < ps->h ? dh : ps->h;
        g.be->present_rect(g.be->user, ps->handle, g.last_rect_w, g.last_rect_h);
    } else {
        g.be->present(g.be->user, ps->handle);
    }
    g.frames++;
    if (g.frames % ENG_SURFACE_READS_EVERY == 0) eng_surface_reads_log();
    g.last_guest_draws = g.guest_draws;
    g.guest_draws = 0;
}

static void sink_flip(void* user, const rsx_dispatch* r, u32 arg)
{
    (void)user; (void)r;
    g.last_flip_buffer = arg & 7u;
    eng_present(g.last_flip_buffer);
}

/* ---- public API ---------------------------------------------------------- */

void rsx_draw_engine_set_backend(const rsx_draw_backend* backend)
{
    g.be = backend;
}

void rsx_draw_engine_set_default(int on)
{
    g.default_on = on;
}

int rsx_draw_engine_enabled(void)
{
    static int cached = -1;
    static int env_seen = 0;
    static int env_on = 0;
    if (!env_seen) {
        const char* e = getenv("PS3RECOMP_RSX_ENGINE");
        env_seen = 1;
        if (e && *e) env_on = (strcmp(e, "dispatch") == 0) ? 1 : -1;
    }
    /* The environment is authoritative in both directions; without it the
     * backend's own default decides. Cached after the first backend has
     * registered, so the FIFO walker pays one compare. */
    const int on = env_on > 0 ? 1 : (env_on < 0 ? 0 : g.default_on);
    if (!g.be) return 0;
    if (cached < 0) cached = on;
    return cached;
}

int rsx_draw_engine_init(u32 width, u32 height)
{
    if (!g.be) return -1;
    g.width  = width  ? width  : 1280;
    g.height = height ? height : 720;
    { const char* e = getenv("PS3RECOMP_ENG_TEXHASH_FULL");
      s_texhash_full_always = e && *e && strcmp(e, "0") != 0; }
    { const char* e = getenv("PS3RECOMP_ENG_DEPTH_VIA_GUEST");
      s_depth_via_guest = e && *e && strcmp(e, "0") != 0; }
    g.vp_cb = (u8*)calloc(1, ENG_VP_CB_BYTES);
    if (!g.vp_cb) return -1;
    if (g.be->init && g.be->init(g.be->user, g.width, g.height) != 0) {
        free(g.vp_cb); g.vp_cb = NULL;
        return -1;
    }
    rsx_dispatch_sink sink;
    memset(&sink, 0, sizeof sink);
    sink.clear            = sink_clear;
    sink.begin            = sink_begin;
    sink.end              = sink_end;
    sink.draw_arrays      = sink_draw_arrays;
    sink.draw_index_array = sink_draw_index;
    sink.inline_array     = sink_inline_array;
    sink.immediate_vertex = sink_immediate_vertex;
    sink.flip             = sink_flip;
    rsx_dispatch_init(&g.rsx, &sink);
    g.decoded_textures_valid = 0;
    /* A fresh engine counts from nothing: no ranges, no PUTs (D113). */
    memset(s_db_range, 0, sizeof s_db_range);
    __atomic_store_n(&s_db_ea_min, 0xFFFFFFFFu, __ATOMIC_RELAXED);
    __atomic_store_n(&s_db_ea_max, 0u, __ATOMIC_RELAXED);
    memset(s_db_puts, 0, sizeof s_db_puts);
    memset(s_db_puts_ack, 0, sizeof s_db_puts_ack);
    memset(s_db_dirty_mask, 0, sizeof s_db_dirty_mask);
    g_gcm_spu_put_observer = eng_note_spu_put;
    g.ready = 1;
    /* Display buffers the title registered before the backend came up. */
    cellGcm_replay_display_buffers_to_engine();
    fprintf(stderr, "[rsx engine] register-file draw engine up (%ux%u)\n",
            g.width, g.height);
    return 0;
}

void rsx_draw_engine_shutdown(void)
{
    if (!g.be) return;
    /* Stop counting SPU PUTs for an engine that is going away (D113). */
    if (g_gcm_spu_put_observer == eng_note_spu_put) g_gcm_spu_put_observer = 0;
    memset(s_db_range, 0, sizeof s_db_range);
    __atomic_store_n(&s_db_ea_min, 0xFFFFFFFFu, __ATOMIC_RELAXED);
    __atomic_store_n(&s_db_ea_max, 0u, __ATOMIC_RELAXED);
    if (g.ready && g.be->submit_and_wait)
        g.be->submit_and_wait(g.be->user, RSX_BE_FLUSH_SHUTDOWN);
    for (u32 i = 0; i < s_const_tex_count; i++)
        if (s_const_tex[i].handle) g.be->texture_release(g.be->user, s_const_tex[i].handle);
    s_const_tex_count = 0;
    for (u32 i = 0; i < g.n_textures; i++)
        if (g.textures[i].handle) g.be->texture_release(g.be->user, g.textures[i].handle);
    for (u32 i = 0; i < g.n_pipelines; i++)
        if (g.pipelines[i].handle) g.be->pipeline_release(g.be->user, g.pipelines[i].handle);
    eng_snap_clear_all();
    eng_geo_cache_clear_all();
    memset(s_fp_meta, 0, sizeof s_fp_meta);
    for (u32 i = 0; i < g.n_surfaces; i++) {
        if (g.surfaces[i].feedback) g.be->texture_release(g.be->user, g.surfaces[i].feedback);
        if (g.surfaces[i].feedback_rect) g.be->texture_release(g.be->user, g.surfaces[i].feedback_rect);
        if (g.surfaces[i].border_cube) g.be->texture_release(g.be->user, g.surfaces[i].border_cube);
        if (g.surfaces[i].handle) g.be->color_target_release(g.be->user, g.surfaces[i].handle);
    }
    for (u32 i = 0; i < g.n_zdepths; i++) {
        if (g.zdepths[i].conv) g.be->texture_release(g.be->user, g.zdepths[i].conv);
        if (g.zdepths[i].handle) g.be->depth_target_release(g.be->user, g.zdepths[i].handle);
    }
    if (g.ready && g.be->shutdown) g.be->shutdown(g.be->user);

    rsx_draw_engine_set_guest_memory(NULL, NULL);
    free(dc.refs); free(dc.cuts); free(dc.verts); free(dc.immediate);
    rsx_vertex_remap_destroy(&dc.ref_remap);
    memset(&dc, 0, sizeof dc);
    free(g.tex_staging); free(g.vp_cb); free(g.fp_cb); free(g.indices);
    const rsx_draw_backend* be = g.be;
    memset(&g, 0, sizeof g);
    g.be = be;
}

void rsx_draw_engine_method(u32 method, u32 arg)
{
    if (!g.ready) return;
    /* The subchannel is a binding slot, not an engine selector, and a title
     * whose SPU-built command lists bind NV4097 elsewhere would otherwise
     * store its state in the wrong register bank.  Standard NV4097 methods
     * (< 0x2000) strip the subchannel with & 0x1FFC.  Driver methods
     * (0xE9xx, 0xEBxx) encode the subchannel bits as part of the address;
     * preserve them with the wider mask. */
    u32 m = (method >= 0xE000u) ? (method & 0xFFFCu) : (method & 0x1FFCu);
    eng_texture_decode_invalidate(m, arg);
    rsx_dispatch_method(&g.rsx, m, arg);
}

int rsx_draw_engine_vp_run(u32 method, const u8* src, u32 count)
{
    if (!g.ready || !count || !src) return 0;
    static int clog = -1;
    if (clog < 0) clog = getenv("RSX_CONST_LOG") ? 1 : 0;
    if (clog) return 0;
    const u32 end = method + count * 4u;
    /* Transform program microcode burst: 0x0B80 .. 0x0BFC (32 words). */
    if (method >= 0x0B80u && end <= 0x0B80u + 32u * 4u) {
        u32* load = &g.rsx.regs[0x1E9Cu >> 2];
        u32 changed = 0;
        u32 i = 0;
#if defined(__ARM_NEON) || defined(__aarch64__)
        if (((method - 0x0B80u) & 0xFu) == 0u && count >= 4u) {
            uint32x4_t any_diff = vdupq_n_u32(0);
            for (; i + 4u <= count; i += 4u) {
                const u32 pos = *load * 4u;
                if (pos + 4u <= RSX_DSP_VP_WORDS) {
                    const uint32x4_t v = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(src + (size_t)i * 4u)));
                    const uint32x4_t old = vld1q_u32(&g.rsx.vp[pos]);
                    any_diff = vorrq_u32(any_diff, veorq_u32(v, old));
                    vst1q_u32(&g.rsx.vp[pos], v);
                }
                (*load)++;
            }
            if (vmaxvq_u32(any_diff)) changed = 1;
        }
#endif
        for (; i < count; i++) {
            u32 raw;
            memcpy(&raw, src + (size_t)i * 4u, 4);
            const u32 v = __builtin_bswap32(raw);
            const u32 lane = ((method + i * 4u - 0x0B80u) >> 2) & 3u;
            const u32 pos = *load * 4u + lane;
            if (pos < RSX_DSP_VP_WORDS && g.rsx.vp[pos] != v) {
                g.rsx.vp[pos] = v;
                changed = 1;
            }
            if (lane == 3u) (*load)++;
        }
        if (changed) g.rsx.vp_ucode_gen++;
        return 1;
    }
    /* Transform constant upload burst: optional 0x1EFC load slot + 0x1F00..0x1F7C. */
    if (method >= 0x1EFCu && end <= 0x1F00u + 32u * 4u) {
        u32 i = 0;
        if (method == 0x1EFCu) {
            u32 raw;
            memcpy(&raw, src, 4);
            g.rsx.regs[0x1EFCu >> 2] = __builtin_bswap32(raw);
            i = 1u;
        } else if (method < 0x1F00u) {
            return 0;
        }
        const u32 base_slot = g.rsx.regs[0x1EFCu >> 2];
        u32 changed = 0;
#if defined(__ARM_NEON) || defined(__aarch64__)
        u32 start_word = (method + i * 4u - 0x1F00u) >> 2;
        if ((start_word & 3u) == 0u && i + 4u <= count) {
            uint32x4_t any_diff = vdupq_n_u32(0);
            for (; i + 4u <= count; i += 4u, start_word += 4u) {
                const u32 slot = base_slot + (start_word >> 2);
                if (slot < RSX_DSP_NUM_CONSTANTS) {
                    const uint32x4_t v = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(src + (size_t)i * 4u)));
                    const uint32x4_t old = vld1q_u32(g.rsx.constants[slot]);
                    any_diff = vorrq_u32(any_diff, veorq_u32(v, old));
                    vst1q_u32(g.rsx.constants[slot], v);
                }
            }
            if (vmaxvq_u32(any_diff)) changed = 1;
        }
#endif
        for (; i < count; i++) {
            const u32 word = (method + i * 4u - 0x1F00u) >> 2;
            const u32 slot = base_slot + (word >> 2);
            if (slot < RSX_DSP_NUM_CONSTANTS) {
                u32 raw;
                memcpy(&raw, src + (size_t)i * 4u, 4);
                const u32 v = __builtin_bswap32(raw);
                if (g.rsx.constants[slot][word & 3u] != v) {
                    g.rsx.constants[slot][word & 3u] = v;
                    changed = 1;
                }
            }
        }
        if (changed) g.rsx.vp_const_gen++;
        return 1;
    }
    return 0;
}

void rsx_draw_engine_note_vram_write(void)
{
    g.vram_write_gen++;
}

void rsx_draw_engine_set_display_buffer(u32 buffer_id, u32 location, u32 offset,
                                        u32 pitch, u32 width, u32 height)
{
    if (buffer_id >= 8) return;
    eng_display_buffer* d = &g.display_buffers[buffer_id];
    d->location = location;
    d->offset = offset;
    d->pitch = pitch;
    d->width = width;
    d->height = height;
    d->valid = width && height;
    /* The guest range SPU PUTs are counted against (eng_note_spu_put). */
    const u32 ea = d->valid ? cellGcmResolveLocated(location == RSX_LOCATION_LOCAL, offset) : 0u;
    const u32 hi = ea ? ea + pitch * height : 0u;
    __atomic_store_n(&s_db_range[buffer_id].pitch, pitch, __ATOMIC_RELAXED);
    __atomic_store_n(&s_db_range[buffer_id].ea_lo, ea, __ATOMIC_RELAXED);
    __atomic_store_n(&s_db_range[buffer_id].ea_hi, hi, __ATOMIC_RELAXED);
    u32 dmin = 0xFFFFFFFFu, dmax = 0u;
    for (u32 i = 0; i < 8; i++) {
        const u32 lo_i = s_db_range[i].ea_lo, hi_i = s_db_range[i].ea_hi;
        if (hi_i > lo_i) {
            if (lo_i < dmin) dmin = lo_i;
            if (hi_i > dmax) dmax = hi_i;
        }
    }
    __atomic_store_n(&s_db_ea_min, dmin, __ATOMIC_RELEASE);
    __atomic_store_n(&s_db_ea_max, dmax, __ATOMIC_RELEASE);
}

void rsx_draw_engine_flush(void)
{
    if (g.ready && g.be->submit_and_wait)
        g.be->submit_and_wait(g.be->user, RSX_BE_FLUSH_GUEST_REFERENCE);
}

void rsx_draw_engine_present(void)
{
    /* A host that drives the flip itself gets whichever buffer the guest's
     * own last flip named, and display buffer 0 before there has been one:
     * a runner that both consumes 0xE944 and calls here would otherwise
     * re-present a double-buffered title's OTHER scanout. Presenting twice is
     * harmless either way -- the engine never clears the surface, so a second
     * present just blits the same image again. */
    eng_present(g.last_flip_buffer);
}

void rsx_draw_engine_present_buffer(u32 buffer_id)
{
    g.last_flip_buffer = buffer_id & 7u;
    eng_present(g.last_flip_buffer);
}

void rsx_draw_engine_note_flip(u32 buffer_id)
{
    g.last_flip_buffer = buffer_id & 7u;
}

void rsx_draw_engine_frame_counts(u32* draws, u32* clears)
{
    if (draws)  *draws  = g.last_frame_draws;
    if (clears) *clears = g.last_frame_clears;
}

u32 rsx_draw_engine_guest_draws(void)
{
    return g.last_guest_draws;
}

u32 rsx_draw_engine_readback_center(void)
{
    if (!g.ready || !g.be->readback) return 0;
    const u32 slot = g.last_present_surface;
    if (slot >= g.n_surfaces) return 0;
    const eng_surface* s = &g.surfaces[slot];
    if (!s->handle || s->fmt != RSX_BE_FMT_R8G8B8A8 || !s->w || !s->h) return 0;
    u8 px[4] = { 0, 0, 0, 0 };
    g.be->readback(g.be->user, s->handle, s->w / 2u, s->h / 2u, 1, 1, px, 4);
    /* Decoded rows are R,G,B,A; the guest's own clear colour is A8R8G8B8, and
     * a host comparing the two wants them in the same order. */
    return ((u32)px[3] << 24) | ((u32)px[0] << 16) |
           ((u32)px[1] << 8)  |  (u32)px[2];
}
