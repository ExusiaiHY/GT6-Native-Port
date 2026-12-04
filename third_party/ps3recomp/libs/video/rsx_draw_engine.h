/*
 * ps3recomp - platform-neutral RSX draw engine over the register file
 *
 * The vtable backends in rsx_commands.c are driven by rsx_state, a curated
 * dirty-flag struct that models no primitive restart, no vertex textures and
 * no two-sided stencil, and whose setters fire only at SET_BEGIN_END. The
 * register-file dispatcher in rsx_dispatch.c has all of it already, in
 * portable C, behind the rsx_dispatch_sink interface. This engine implements
 * that sink and drives a backend through the record-oriented interface below,
 * so a title's frame reaches the host API the way the hardware issued it.
 *
 * The engine logic is carried across from libs/video/rsx_live_draw.c, the
 * NV4097 -> D3D12 engine a title has actually shipped on. That file is
 * vendored and is NOT touched: what moves here is the orchestration, and the
 * comments name the reference line numbers so the two can be compared. The
 * mathematics is already shared and already portable -- rsx_vertex_compact.c,
 * rsx_restart_cuts.h, rsx_texture_layout.c, the two decompilers.
 *
 * The split between engine and backend is semantic, at the granularity the
 * engine thinks in, not a 1:1 wrapper over one host API's calls: resources by
 * what they are for, pipelines from the two HLSL strings plus render state
 * plus the vertex layout, and per-draw binding of what a draw names. Resource
 * state tracking, descriptor lifetime and command encoding belong entirely to
 * the backend, which is why nothing here mentions a barrier.
 *
 * Handles are small integers owned by the backend; 0 always means "none".
 */
#ifndef PS3RECOMP_RSX_DRAW_ENGINE_H
#define PS3RECOMP_RSX_DRAW_ENGINE_H

#include "rsx_dispatch.h"
#include "rsx_primitives.h"
#include "rsx_texture_layout.h"
#include "rsx_vertex_compact.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---- what the engine hands a backend ------------------------------------ */

/* Surface and texture formats the engine asks for. The texture side is
 * rsx_texfmt's classification, which rsx_texture_decode already produces host
 * rows for, so a backend maps one enum rather than two. */
typedef enum {
    RSX_BE_FMT_NONE = 0,
    RSX_BE_FMT_R8,
    RSX_BE_FMT_R8G8,
    RSX_BE_FMT_R8G8B8A8,      /* decoded colour: always R,G,B,A byte order */
    RSX_BE_FMT_BC1,
    RSX_BE_FMT_BC2,
    RSX_BE_FMT_BC3,
    RSX_BE_FMT_R16,
    RSX_BE_FMT_R16G16,
    RSX_BE_FMT_R16G16F,
    RSX_BE_FMT_R16G16B16A16F, /* SET_SURFACE_FORMAT 0xB, the HDR target    */
    RSX_BE_FMT_R32F,
    RSX_BE_FMT_R32G32B32A32F
} rsx_be_format;

/* One texture unit's sampler, decoded out of SET_TEXTURE_FILTER,
 * SET_TEXTURE_ADDRESS and SET_TEXTURE_CONTROL0 the way rsx_live_draw.c's
 * decode_sampler (1464-1487) reads them. The wrap fields stay as the guest's
 * own 1..8 codes because that is what both backends already translate. */
typedef struct rsx_be_sampler_desc {
    u8  min_linear, mag_linear, mip_linear, mip_present;
    u8  wrap_s, wrap_t, wrap_r;
    /* What the BORDER wrap returns outside 0..1, reduced to the colours
     * every backend can express: SET_TEXTURE_BORDER_COLOR read the way the
     * unit's format reads it (a depth format takes its depth from the low 24
     * bits). 0 transparent black (also the old behaviour), 1 opaque black,
     * 2 opaque white, 3 any other colour, which the backend clamps to the
     * edge texel instead -- nearer than black for the colours seen (a video
     * title's chroma planes border at 0x80, neutral). */
    u8  border;
    float min_lod, max_lod;
} rsx_be_sampler_desc;

/* The NV4097 render state a pipeline is built from: rsx_live_draw.c's
 * render_state_t (1312-1327) with the D3D12 enums left undecoded, since the
 * guest values are the portable form and each backend has its own table.
 * The stencil REFERENCE is deliberately absent -- it is set on the encoder,
 * not baked into the pipeline, and so is not part of the pipeline key. */
typedef struct rsx_be_render_state {
    u32 alpha_test_enable, alpha_func, alpha_ref_raw, alpha_ref_format;
    u32 blend_enable, sf_rgb, df_rgb, sf_a, df_a, eq_rgb, eq_a;
    u32 depth_test, depth_write, depth_func;
    u32 cull_enable, cull_face, front_face;
    u32 color_mask;
    /* Targets 1..3 of an MRT set: COLOR_MASK_MRT (0x0370), one nibble per
     * target at [4i..4i+3] = A,R,G,B, and BLEND_ENABLE_MRT (0x036C), bit i.
     * Target 0 keeps color_mask/blend_enable. Both reset to 0 (RPCS3). */
    u32 color_mask_mrt, blend_mrt;
    u32 rt_fp16;                    /* the target is an FP16 HDR surface */
    u32 stencil_enable, stencil_two_sided;
    u32 depth_bounds_test;          /* SET_DEPTH_BOUNDS_TEST_ENABLE */
    u32 s_func, s_func_mask, s_write_mask, s_fail, s_zfail, s_zpass;
    u32 bs_func, bs_fail, bs_zfail, bs_zpass;
    /* SET_ANTI_ALIASING_CONTROL (0x1D7C) bit 4: colour 0's alpha sets the
     * draw's sample coverage. Last, so a backend that builds the struct
     * itself and never sets it keeps the old behaviour. */
    u32 alpha_to_coverage;
    /* Bit 8: colour 0's alpha is written as 1 after the coverage (D92). */
    u32 alpha_to_one;
} rsx_be_render_state;

/* submit_and_wait reasons, for a backend that wants to log or count them. */
#define RSX_BE_FLUSH_VERTEX_RING     0
#define RSX_BE_FLUSH_GUEST_REFERENCE 1
#define RSX_BE_FLUSH_SHUTDOWN        2

/* clear_depth_stencil flags */
#define RSX_BE_CLEAR_DEPTH   0x1u
#define RSX_BE_CLEAR_STENCIL 0x2u

#define RSX_BE_MAX_TEXTURES        RSX_DSP_NUM_TEXTURES
#define RSX_BE_MAX_VERTEX_TEXTURES RSX_DSP_NUM_VERTEX_TEXTURES
/* Colour targets a draw can name: A alone, or an MRT set of A, B, C and D. */
#define RSX_BE_MAX_COLOR_TARGETS   4

/* How many distinct guest textures the engine keeps before it evicts the
 * least recently used one. Public so the eviction test can be exact about
 * where the boundary is rather than assuming a number. */
#define RSX_DRAW_ENGINE_TEXTURE_CACHE 2048

/* ---- the backend interface ---------------------------------------------- */

#define RSX_BE_HAS_COLOR_SNAPSHOT 1
typedef struct rsx_draw_backend {
    void* user;

    /* Lifecycle and submission. submit_and_wait is fully synchronous: the
     * engine recycles its staging the moment it returns, which is the same
     * contract as rsx_live_draw.c's ld_flush (1659-1736). */
    int  (*init)(void* user, u32 width, u32 height);
    void (*shutdown)(void* user);
    void (*submit_and_wait)(void* user, u32 reason);

    /* Textures. `remap` is the raw TEXTURE_CONTROL1 crossbar and `rsx_fmt`
     * the SET_TEXTURE_FORMAT byte it is decoded against, because the crossbar
     * is a property of the view rather than of the pixels. Levels arrive one
     * upload each, already decoded to host rows by rsx_texture_decode. */
    u32  (*texture_create)(void* user, rsx_be_format fmt, u32 w, u32 h,
                           u32 mips, u32 faces, u32 remap, u32 rsx_fmt);
    void (*texture_upload)(void* user, u32 texture, u32 face, u32 mip,
                           u32 w, u32 h, const void* src, u32 row_bytes,
                           u32 rows);
    void (*texture_release)(void* user, u32 texture);

    /* Colour targets. `seed` is the guest's own bytes for the surface,
     * decoded to R,G,B,A rows, or NULL when they could not be resolved: a
     * title CPU-initialises its render targets and then samples them before
     * anything draws into them, which is why the D3D12 backend's off_rt_get
     * seeds a new target the same way. */
    u32  (*color_target_create)(void* user, rsx_be_format fmt, u32 w, u32 h,
                                const void* seed, u32 seed_row_bytes);
    void (*color_target_release)(void* user, u32 surface);
    /* Optional. Write R,G,B,A rows into a rectangle of a colour target: pixels
     * the guest put there outside any draw, with a 2D transfer. NULL when the
     * backend cannot, and the engine then leaves the target as it is. */
    void (*color_target_write)(void* user, u32 surface, u32 x, u32 y, u32 w,
                               u32 h, const void* rows, u32 row_bytes);
    /* A texture handle for a colour target a texture unit names, wearing that
     * unit's TEXTURE_CONTROL1 crossbar. An uploaded texture bakes the crossbar
     * in when it is decoded, so only a surface bind needs this; 0 means the
     * backend has no view and the engine binds the target itself. */
    u32  (*surface_view)(void* user, u32 surface, u32 remap, u32 rsx_format);

    /* One depth target per guest zeta address. */
    u32  (*depth_target_create)(void* user, u32 w, u32 h);
    void (*depth_target_release)(void* user, u32 depth);
    /* Resolve a depth target into a sampleable texture and return it; 0 when
     * the backend cannot. The engine only asks after a depth-writing draw. */
    u32  (*depth_snapshot)(void* user, u32 depth, u32 w, u32 h);

    /* Pipelines, from the decompilers' HLSL plus the state that selects a
     * variant. This is the one call that hides D3DCompile against glslang
     * plus spirv-cross plus -newLibraryWithSource:, and the input layout with
     * it. 0 means the pair could not be built; the engine caches that.
     *
     * `rt_count` is how many colour attachments the pass will have, and every
     * one of them takes target A's blend and colour mask: a zero-initialised
     * secondary attachment writes nothing at all, which would leave a
     * deferred pass with only its first G-buffer plane. It is part of the
     * engine's pipeline key, because a host API matches a pipeline's
     * attachments against the pass it is encoded in. */
    u32  (*pipeline_create)(void* user, const char* vs_hlsl, const char* ps_hlsl,
                            const rsx_be_render_state* rs,
                            const rsx_vertex_layout_plan* layout,
                            u32 vertex_stride, rsx_be_format rt_fmt,
                            u32 rt_count);
    void (*pipeline_release)(void* user, u32 pipeline);

    /* Per-draw binding. The backend owns every ring the D3D12 engine used to
     * own itself, so the engine hands over CPU-side arrays and never mentions
     * a descriptor. */
    /* The colour targets this draw writes, and the depth attachment under
     * them. `count` is 1 for an ordinary draw and up to
     * RSX_BE_MAX_COLOR_TARGETS for an MRT set, whose members are all target
     * A's size and format -- the rule both render paths bind by, and the one
     * a host API enforces on a pass's attachments. */
    void (*bind_targets)(void* user, const u32* surfaces, u32 count, u32 depth);
    void (*bind_pipeline)(void* user, u32 pipeline);
    void (*bind_vs_constants)(void* user, const void* data, u32 bytes);
    void (*bind_ps_constants)(void* user, const void* data, u32 bytes);
    void (*bind_textures)(void* user, const u32* textures,
                          const rsx_be_sampler_desc* samplers, u32 mask);
    void (*bind_vertex_textures)(void* user, const u32* textures,
                                 const rsx_be_sampler_desc* samplers, u32 mask);
    void (*set_viewport)(void* user, float x, float y, float w, float h);
    void (*set_scissor)(void* user, u32 x, u32 y, u32 w, u32 h);
    void (*set_stencil_ref)(void* user, u32 ref);
    /* Optional: the depth bounds for the next draw, called before every
     * draw like the stencil reference. The test itself is pipeline state
     * (rsx_be_render_state.depth_bounds_test); a backend that leaves this
     * NULL draws as if the test were off. */
    void (*set_depth_bounds)(void* user, float min, float max);
    /* Optional. The NV4097 polygon offset for the next draw, called before
     * every draw like the stencil reference (SET_POLY_OFFSET_{POINT,LINE,
     * FILL}_ENABLE 0x0A60/0x0A64/0x0A68, SCALE_FACTOR 0x0A78, BIAS 0x0A7C).
     * glPolygonOffset's terms: `slope` multiplies the primitive's maximum
     * depth slope and `units` the smallest resolvable difference of a depth
     * buffer of `depth_bits` bits (16 for Z16, 24 for Z24S8), so a backend
     * whose depth format is another converts the units. Both are 0 when the
     * offset is off. Left NULL, every draw is drawn without it. */
    void (*set_depth_bias)(void* user, float slope, float units, u32 depth_bits);
    /* One draw. `indices` is NULL for a non-indexed one. Everything the
     * hardware has and the host does not -- quads, quad strips, fans,
     * polygons -- has already been expanded into a triangle list by the time
     * it gets here, so the topology is only ever one a host API has. */
    void (*draw)(void* user, rsx_topology topology, const void* vertices,
                 u32 vertex_count, u32 stride, const u32* indices,
                 u32 index_count);

    /* Clears, which are ordered against draws rather than folded into a pass:
     * a title draws the world, clears depth, and draws the weapon over it. */
    void (*clear_color)(void* user, u32 surface, const float rgba[4]);
    void (*clear_depth_stencil)(void* user, u32 depth, u32 flags,
                                float depth_value, u8 stencil);

    /* Present the named surface, and read a rectangle of one back. The rows
     * come back in the format the target was created with, so R,G,B,A for an
     * ordinary colour surface. */
    void (*present)(void* user, u32 surface);
    void (*readback)(void* user, u32 surface, u32 x, u32 y, u32 w, u32 h,
                     void* out, u32 out_pitch);

    /* Optional: read a rectangle of a depth target back as floats in [0, 1],
     * `out_pitch` bytes per row. Returns 0 on success. The engine uses it to
     * store a depth buffer into guest memory when a texture reads those bytes
     * in a format of its own (a D24S8 buffer as A8R8G8B8, a Z16 shadow map as
     * DEPTH16); left NULL, such a texture reads guest memory as it is. */
    int  (*depth_readback)(void* user, u32 depth, u32 x, u32 y, u32 w, u32 h,
                           float* out, u32 out_pitch);
    /* Optional same-target colour feedback. Return a fresh, immutable texture
     * of the target's full physical extent and storage format. Its GPU copy
     * must execute after all preceding writes and before the next draw. The
     * engine owns the returned handle and releases it with texture_release.
     * 0 rejects the consuming draw; NULL retains the legacy guest-upload route. */
    u32 (*color_snapshot)(void* user, u32 surface);
    /* Optional. As color_snapshot, but of the target's top-left w x h
     * (guest pixels of a target whose full guest extent is full_w x full_h):
     * a texture at the target's own address, with its pitch, that is
     * smaller than the target reads exactly that rectangle. 0 rejects the
     * consuming draw; NULL keeps rejecting such reads. */
    u32 (*color_snapshot_rect)(void* user, u32 surface, u32 w, u32 h, u32 full_w, u32 full_h);

    /* Optional. 3D textures (SET_TEXTURE_FORMAT dimension 3, CONTROL3 depth):
     * a volume of `depth` slices per level, each slice one upload of decoded
     * rows. A backend that leaves these NULL gets the first slice as a 2D
     * texture through texture_create/texture_upload, as before. */
    u32  (*texture_create_3d)(void* user, rsx_be_format fmt, u32 w, u32 h,
                              u32 depth, u32 mips, u32 remap, u32 rsx_fmt);
    void (*texture_upload_3d)(void* user, u32 texture, u32 z, u32 mip,
                              u32 w, u32 h, const void* src, u32 row_bytes);
    /* Nonzero when texture_upload is ordered after every draw already handed
     * to the backend, so rewriting a texture those draws sample is safe. The
     * engine then refreshes a changed 2D texture in place instead of creating
     * a new one and releasing the old (an allocation, a free and a wait for
     * the GPU each time). Zero keeps the create-and-swap. */
    int texture_upload_ordered;
    /* Optional. A depth target's top-left w x h read as a texture of base
     * format `rsx_fmt` reads the bytes the zeta holds: a fresh texture (a
     * colour target for surface_view) whose texel is what depth_readback,
     * stored as eng_zdepth_to_guest stores it and decoded, gives.
     *  - A8R8G8B8 (0x85) of a Z24S8 zeta: R8G8B8A8, R = depth bits 15..8,
     *    G = bits 7..0, B = 0 (the stencil byte), A = bits 23..16, with
     *    round(depth * 0xFFFFFF) taken exactly;
     *  - DEPTH16 (0x92) of a Z16 zeta: R16 unorm of round(depth * 0xFFFF).
     * Any other format: 0. Made in command order, like
     * depth_snapshot, so no wait, and from the depth the draws so far left,
     * which may be the target the current pass still attaches; the engine
     * owns the handle. 0 when the backend cannot; NULL keeps the store
     * through guest memory. */
    u32  (*depth_as_color)(void* user, u32 depth, u32 w, u32 h, u32 rsx_fmt);

    /* Optional, both or neither: clear_color and clear_depth_stencil limited
     * to the rectangle (x, y, w, h) of the target, in the engine's pixels
     * (the sample grid of an antialiased surface), w and h never 0. RSX
     * clears only what the scissor and the surface clip let through: a
     * split-screen title renders the left view, then clears and renders the
     * right one in the same target with the scissor on that half. The engine
     * calls these only for a clear whose scissor leaves part of the clip
     * alone; left NULL, such a clear covers the whole target, as before. */
    void (*clear_color_rect)(void* user, u32 surface, const float rgba[4],
                             u32 x, u32 y, u32 w, u32 h);
    void (*clear_depth_stencil_rect)(void* user, u32 depth, u32 flags,
                                     float depth_value, u8 stencil,
                                     u32 x, u32 y, u32 w, u32 h);

    /* Optional. Present only the top-left w x h of the surface (w, h no
     * larger than it): the display buffer the guest flipped
     * (cellGcmSetDisplayBuffer's width and height) when the engine surface at
     * its address is larger, as a 1280x720 buffer inside a 1440x1080 render
     * target of the same pitch. The video out scans that rectangle and
     * nothing else. NULL presents the whole surface, as before. Surface 0
     * presents the last rectangle again (same w x h), with the frame's draws
     * committed: the engine's "keep the last image" when the surface at the
     * buffer's address has another layout. */
    void (*present_rect)(void* user, u32 surface, u32 w, u32 h);

    /* Optional. As color_snapshot_rect, but of the w x h guest pixels at
     * (x, y): a texture whose address lies inside a colour surface, at its
     * pitch, reads that rectangle of it. NULL keeps such reads in guest
     * memory. Appended last so existing initialisers are unchanged. */
    u32 (*color_snapshot_region)(void* user, u32 surface, u32 x, u32 y, u32 w, u32 h,
                                 u32 full_w, u32 full_h);

    /* Optional. A cube texture whose six faces (+X, -X, +Y, -Y, +Z, -Z) are
     * copies of the top-left w x h of six colour surfaces of one size
     * (full_w x full_h) and format, copied in command order like
     * color_snapshot: a cube map the title rendered face by face. 0 when it
     * cannot; NULL leaves such a cube to guest memory. Appended last. */
    u32 (*color_snapshot_cube)(void* user, const u32 faces[6], u32 w, u32 h,
                               u32 full_w, u32 full_h);

    /* Optional. Copy the w x h guest pixels at (src_x, src_y) of colour target
     * src to (dst_x, dst_y) of colour target dst, in command order (after
     * every draw recorded before it, before every draw after it). Both are of
     * one format; dst_full_w x dst_full_h and src_full_w x src_full_h are the
     * targets' guest sizes, which the host may store scaled. Used when two
     * colour surfaces overlap in guest memory (one memory on the RSX): the one
     * bound or sampled takes what the newer one drew there. Returns 0 when it
     * cannot; NULL leaves overlapping surfaces apart, as before. Appended
     * last. */
    int (*color_target_copy)(void* user, u32 dst, u32 dst_x, u32 dst_y,
                             u32 src, u32 src_x, u32 src_y, u32 w, u32 h,
                             u32 dst_full_w, u32 dst_full_h,
                             u32 src_full_w, u32 src_full_h);

    /* Optional. A mipmapped 2D copy of colour target `surface` (full_w x
     * full_h guest pixels): level k is the rects[k] = {x, y, w, h} guest
     * rectangle of it, each level half the one before (at least 1), copied in
     * command order like color_snapshot. A linear mipmapped texture whose
     * levels lie inside a colour surface at its pitch. 0 when it cannot; NULL
     * leaves such a read to the surface itself, as before. Appended last. */
    u32 (*color_snapshot_mips)(void* user, u32 surface, u32 levels, const u32 (*rects)[4],
                               u32 full_w, u32 full_h);

    /* Optional. A mipmapped cube copy of colour target `surface` (full_w x
     * full_h guest pixels): face f (0..5), level k (0..levels-1) is the
     * rects[f * levels + k] = {x, y, w, h} guest rectangle of it, copied in
     * command order into one MTLTextureTypeCube. 0 when it cannot. Appended
     * last so existing initialisers are unchanged. */
    u32 (*color_snapshot_cube_mips)(void* user, u32 surface, u32 levels,
                                    const u32 (*rects)[4], u32 full_w, u32 full_h);

    /* Optional. GPU-to-GPU scaled (or same-surface) rectangle blit from colour
     * target `src` to colour target `dst` in command order, eliminating NV3089
     * readback stalls (e.g. GT6's 8-level mipmap downscale chains). 1 = recorded. */
    int (*color_target_blit)(void* user, u32 dst, u32 dx, u32 dy, u32 dw, u32 dh,
                             u32 src, float sx, float sy, float sw, float sh,
                             u32 dst_full_w, u32 dst_full_h,
                             u32 src_full_w, u32 src_full_h, int linear_filter);

    /* Optional. Flush any pending work and read back (x,y,w,h) from `surface`
     * in a single command buffer using a GPU blit-to-linear-buffer copy so CPU
     * detiling and a second GPU round-trip are both avoided. */
    void (*readback_after_flush)(void* user, u32 surface, u32 x, u32 y, u32 w, u32 h,
                                 void* out, u32 out_pitch);

    /* Optional. Persistent static geometry buffer (VB + optional IB) so static
     * meshes bypass per-frame vertex remap, vertex fetch, and staging memcpy. */
    u32  (*geo_create)(void* user, const void* vertices, u32 vb_bytes,
                       const u32* indices, u32 ib_bytes);
    void (*geo_release)(void* user, u32 geo);
    void (*draw_geo)(void* user, rsx_topology topology, u32 geo,
                     u32 vertex_count, u32 stride, u32 index_count);

    /* Optional. Zero-copy staging upload for eng_guest_wrote_slot: begin returns
     * a writable staging pointer with *out_stride bytes/row; commit records the blit. */
    u8*  (*color_target_write_begin)(void* user, u32 surface, u32 x, u32 y,
                                     u32 w, u32 h, u32* out_stride);
    void (*color_target_write_commit)(void* user, u32 surface, u32 x, u32 y,
                                      u32 w, u32 h, u32 stride);

    /* Optional. Same as bind_vs_constants, with a monotonic content generation so
     * the backend can reuse the prior staging offset when constants are unchanged. */
    void (*bind_vs_constants_gen)(void* user, const void* data, u32 bytes, u64 gen);

    /* Optional. Zero-copy cached readback pointers into GPU-detiled shared staging
     * keyed by (surface, color_serial): avoids intermediate copies and eliminates
     * duplicate GPU waits when NV3089 reads strips/tiles of the same surface. */
    const u8* (*readback_map)(void* user, u32 surface, u64 serial,
                              u32 x, u32 y, u32 w, u32 h, u32* out_pitch);
    const u8* (*readback_after_flush_map)(void* user, u32 surface, u64 serial,
                                          u32 x, u32 y, u32 w, u32 h, u32* out_pitch);

    /* Optional. Zero-copy direct-to-staging VB/IB draw: reserves vb_bytes and
     * ib_bytes in one staging call after target/constant/texture binds so vertex
     * decoding and topology index generation write straight into GPU-shared memory. */
    int  (*draw_stage_begin)(void* user, u32 vb_bytes, u32 ib_bytes,
                             u8** out_vb, u32** out_ib,
                             u32* out_vb_off, u32* out_ib_off);
    void (*draw_stage_commit)(void* user, rsx_topology topology,
                              u32 vb_off, u32 vertex_count, u32 stride,
                              u32 ib_off, u32 index_count);
    /* Optional. Dynamic constant blend color (NV4097_SET_BLEND_COLOR 0x031C /
     * 0x037C) for GL_CONSTANT_COLOR / GL_CONSTANT_ALPHA blend factors. */
    void (*set_blend_color)(void* user, float r, float g, float b, float a);
} rsx_draw_backend;

/* ---- the engine --------------------------------------------------------- */

/* Register the backend the engine drives. Passing NULL unregisters it. */
void rsx_draw_engine_set_backend(const rsx_draw_backend* backend);

/* Is the engine the path this run takes? True when PS3RECOMP_RSX_ENGINE names
 * "dispatch" (or the backend asked for it by default) and a backend has been
 * registered. Read once and cached, so it is cheap in the FIFO walker. */
int  rsx_draw_engine_enabled(void);

/* Called by a backend that wants the engine to be the default path with no
 * environment set. PS3RECOMP_RSX_ENGINE=vtable still turns it off. */
void rsx_draw_engine_set_default(int on);

/* A runner with its own RSX IO map supplies its address resolver before init.
 * NULL restores the toolkit's cellGcm mapping. */
void rsx_draw_engine_set_guest_memory(rsx_vertex_guest_ptr_fn reader, void* user);

int  rsx_draw_engine_init(u32 width, u32 height);
void rsx_draw_engine_shutdown(void);

/* One FIFO method, with its subchannel bits still on: the engine masks them
 * out itself, as rsx_live_draw_method (6902-6976) does, because a title whose
 * SPU-built command lists bind NV4097 to another subchannel would otherwise
 * write its state into the wrong register bank. */
void rsx_draw_engine_method(u32 method, u32 arg);
/* Fast batch handler for incrementing VP microcode / transform-constant runs.
 * Returns 1 if the entire run was consumed, 0 otherwise. */
int  rsx_draw_engine_vp_run(u32 method, const u8* src, u32 count);
/* Notify the draw engine that an RSX DMA copy wrote to guest/VRAM memory so
 * cached static geometry re-validates on next use. */
void rsx_draw_engine_note_vram_write(void);

/* cellGcmSetDisplayBuffer, so the flip can resolve a buffer id to a surface
 * the engine has actually rendered rather than to whatever is bound. */
void rsx_draw_engine_set_display_buffer(u32 buffer_id, u32 location, u32 offset,
                                        u32 pitch, u32 width, u32 height);

/* The guest's SET_REFERENCE sync point: submit and wait, so a title spinning
 * on its fence sees the GPU catch up. */
void rsx_draw_engine_flush(void);

/* Present whatever the frame has recorded, for a host that drives the flip
 * itself rather than through the FIFO's 0xE944. */
void rsx_draw_engine_present(void);
/* A runner retiring a queued flip names the buffer explicitly. */
void rsx_draw_engine_present_buffer(u32 buffer_id);
/* A flip the engine never sees as 0xE944 (a 0xFEAD driver word or the SetFlip
 * HLE, both handled by cellGcmSys): remember the buffer for the host's next
 * rsx_draw_engine_present() without presenting now. */
void rsx_draw_engine_note_flip(u32 buffer_id);

/* Guest memory and the surfaces the engine renders on the host GPU, kept
 * coherent around a 2D transfer (NV3089) that the FIFO walker performs on
 * guest memory. A title copies its rendered scene out to main memory for
 * post-processing, back into VRAM, and into its display buffer with such
 * transfers; on the engine those pixels exist only on the GPU.
 *
 * Before the transfer reads guest bytes, guest_read writes the pixels of any
 * engine surface in that rectangle back to guest memory. After it writes,
 * guest_wrote pushes the guest bytes into any engine surface the rectangle
 * falls in. `offset` is the rectangle's first byte, `pitch` the guest row
 * pitch, `w` and `h` in 32-bit pixels. Only 8-bit-per-channel surfaces laid
 * out with the same pitch take part; anything else is left alone. */
void rsx_draw_engine_guest_read(u32 location, u32 offset, u32 pitch, u32 w, u32 h);
int  rsx_draw_engine_guest_read_direct(u32 location, u32 offset, u32 pitch,
                                       u32 w, u32 h, u8* dst_base, u32 dst_pitch);
void rsx_draw_engine_guest_wrote(u32 location, u32 offset, u32 pitch, u32 w, u32 h);
/* Flush any dirty RSX_LOCATION_MAIN surface overlapping [io, io+size) back to
 * guest RAM and invalidate cached MAIN-memory surfaces/textures/geometry before
 * cellGcmUnmapIoAddress tears down the mapping. */
void rsx_draw_engine_on_unmap_io(u32 io, u32 size);
/* Try to execute a 32-bit linear NV3089 blit completely on the GPU when both
 * source and destination match live engine colour surfaces. Returns 1 if done. */
int rsx_draw_engine_blit(u32 src_loc, u32 src_off, u32 src_pitch,
                         u32 u0_12_4, u32 v0_12_4, u32 ds_dx, u32 dt_dy,
                         u32 dst_loc, u32 dst_off, u32 dst_pitch,
                         u32 out_x, u32 out_y, u32 out_w, u32 out_h,
                         u32 cx0, u32 cy0, u32 cx1, u32 cy1, int linear_filter);

/* Draw calls and clears the guest issued in the frame being presented, i.e.
 * since the engine's previous present (it presents once per guest flip).
 * Latched before the backend's present callback runs, so the backend can read
 * them there, and kept until the next present. A draw call is one BEGIN_END
 * group that held at least one draw command, counted whether or not the
 * engine could draw it; a clear is one CLEAR_SURFACE, whatever its mask. */
void rsx_draw_engine_frame_counts(u32* draws, u32* clears);

/* Guest draws dropped before the backend, by reason, since start (D93): vertex
 * fetch, mixed geometry sources, topology, nothing to draw, no target, a
 * pipeline that did not build, a texture that could not be bound, and (batch 6
 * review M-3) host memory for the draw's indices or constants not allocated. */
#define RSX_ENGINE_DROP_REASONS 8
void rsx_draw_engine_drop_counts(unsigned long long out[RSX_ENGINE_DROP_REASONS]);

typedef struct rsx_engine_telemetry {
    u32 n_surfaces;
    u32 n_textures;
    u32 n_pipelines;
    u32 last_frame_draws;
    u32 last_frame_clears;
    u64 draws_dropped_total;
    u64 overlap_copies;
    u64 reads_b;
    u64 reads_b_refused;
    u64 reads_cube;
} rsx_engine_telemetry;
void rsx_draw_engine_get_telemetry(rsx_engine_telemetry* out);

/* --- test hooks ---------------------------------------------------------- */

/* Draws that ran the guest's OWN programs in the last presented frame. A draw
 * through the built-in pair is not one of them. */
u32  rsx_draw_engine_guest_draws(void);

/* The centre pixel of the surface the last flip presented, as A8R8G8B8 --
 * the convention the RSX clear colour arrives in, so a host can compare the
 * two. Zero when nothing has been presented or the surface is not an
 * 8-bit-per-channel one. */
u32  rsx_draw_engine_readback_center(void);

/* ---- pieces the engine exposes for its own tests ------------------------ */
/*
 * These are the neutral parts the unit tests in libs/video/tests exercise
 * without a GPU: the surface set's keying, the texture cache's revalidation
 * and eviction, the pipeline key's stability, and restart-cut expansion.
 */

/* Decode the NV4097 render state out of the register file. */
void rsx_draw_engine_decode_render_state(const rsx_dispatch* rsx,
                                         rsx_be_render_state* out);

/* Fold the structural render state into a pipeline key. The alpha REFERENCE
 * and everything else that lives in a constant buffer are deliberately left
 * out, so a title changing constants per draw does not multiply pipelines --
 * rsx_live_draw.c's ld_hash_structural_render_state (3148-3187). */
u64  rsx_draw_engine_hash_render_state(const rsx_be_render_state* rs, u64 hash);

/* How many indices the topology expansion produces for `source_refs`
 * references cut at `cuts`, and the indices themselves. `indices` must have
 * room for the count. Triangle strips alternate winding per segment; a quad
 * strip pairs its vertices from each segment's own start, and a polygon is a
 * fan around each segment's own first vertex. */
u32  rsx_draw_engine_topology_index_count(u32 primitive, u32 source_refs,
                                          const u32* cuts, u32 cut_count);
void rsx_draw_engine_write_topology_indices(u32 primitive, u32 source_refs,
                                            const u32* cuts, u32 cut_count,
                                            const u32* occurrence_to_unique,
                                            u32* indices);

#ifdef __cplusplus
}
#endif
#endif /* PS3RECOMP_RSX_DRAW_ENGINE_H */
