#include "rsx_vertex_compact.h"
#include "rsx_commands.h"
#include "rsx_vertex_formats.h"

#include <limits.h>
#include <stdlib.h>
#include <string.h>
#if defined(__aarch64__) || defined(__ARM_NEON)
#include <arm_neon.h>
#endif

static inline float rsx_compact_be_f32(const u8* p)
{
    u32 w;
    memcpy(&w, p, 4);
#if defined(__GNUC__) || defined(__clang__)
    w = __builtin_bswap32(w);
#else
    w = ((u32)p[0] << 24) | ((u32)p[1] << 16) | ((u32)p[2] << 8) | (u32)p[3];
#endif
    float f;
    memcpy(&f, &w, sizeof(f));
    return f;
}

static inline float rsx_compact_be_f16(const u8* p)
{
    u16 h;
    memcpy(&h, p, 2);
#if defined(__GNUC__) || defined(__clang__)
    h = __builtin_bswap16(h);
#else
    h = (u16)((p[0] << 8) | p[1]);
#endif
    const u32 exp = (h >> 10) & 0x1Fu;
#if defined(__aarch64__) && defined(__ARM_FP16_FORMAT_IEEE)
    if (__builtin_expect(exp != 0u && exp != 31u, 1)) {
        __fp16 hf;
        memcpy(&hf, &h, 2);
        return (float)hf;
    }
#else
    if (__builtin_expect(exp != 0u && exp != 31u, 1)) {
        const u32 out = ((u32)(h >> 15) << 31) | ((exp + 112u) << 23) | ((u32)(h & 0x3FFu) << 13);
        float f;
        memcpy(&f, &out, sizeof(f));
        return f;
    }
#endif
    const u32 sign = (u32)(h >> 15) << 31;
    const u32 out = exp == 0u ? sign : (sign | 0x7F800000u | ((u32)(h & 0x3FFu) << 13));
    float f;
    memcpy(&f, &out, sizeof(f));
    return f;
}

static inline void rsx_compact_be_cmp32(const u8* source, float out[4])
{
#if defined(__aarch64__) || defined(__ARM_NEON)
    static const int32x4_t sh_l = { 21, 10, 0, 0 };
    static const int32x4_t sh_r = { -21, -21, -22, 0 };
    static const float32x4_t sc = { 1.0f / 1023.0f, 1.0f / 1023.0f, 1.0f / 511.0f, 1.0f };
    static const float32x4_t one_v = { 0.0f, 0.0f, 0.0f, 1.0f };
    const uint32x4_t w = vreinterpretq_u32_u8(vrev32q_u8(vreinterpretq_u8_u32(
        vld1q_dup_u32((const u32*)(const void*)source))));
    const int32x4_t vi = vshlq_s32(vreinterpretq_s32_u32(vshlq_u32(w, sh_l)), sh_r);
    const float32x4_t fv = vmulq_f32(vcvtq_f32_s32(vi), sc);
    vst1q_f32(out, vcopyq_laneq_f32(fv, 3, one_v, 3));
#else
    u32 word;
    memcpy(&word, source, 4);
#if defined(__GNUC__) || defined(__clang__)
    word = __builtin_bswap32(word);
#else
    word = ((u32)source[0] << 24) | ((u32)source[1] << 16) |
           ((u32)source[2] << 8) | (u32)source[3];
#endif
    /* Arithmetic sign-extension of 11/11/10-bit signed fields in 3 ops. */
    const s32 x = ((s32)(word << 21)) >> 21;
    const s32 y = ((s32)(word << 10)) >> 21;
    const s32 z = ((s32)word) >> 22;
    out[0] = (float)x * (1.0f / 1023.0f);
    out[1] = (float)y * (1.0f / 1023.0f);
    out[2] = (float)z * (1.0f / 511.0f);
    out[3] = 1.0f;
#endif
}

int rsx_vertex_decode_element(
    u32 type, u32 size, const u8* source, float out[4])
{
    if (!source || !out)
        return 0;
    out[0] = out[1] = out[2] = 0.0f;
    out[3] = 1.0f;
    for (u32 component = 0; component < size && component < 4;
         component++) {
        switch (type) {
        case RSX_VTX_TYPE_FLOAT:
            out[component] = rsx_compact_be_f32(source + component * 4);
            break;
        case RSX_VTX_TYPE_HALF:
            out[component] = rsx_compact_be_f16(source + component * 2);
            break;
        case RSX_VTX_TYPE_UNORM8:
            out[component] = (float)source[component] * (1.0f / 255.0f);
            break;
        case RSX_VTX_TYPE_UINT8:
            out[component] = (float)source[component];
            break;
        case RSX_VTX_TYPE_SNORM16: {
            const s16 value = (s16)(
                (source[component * 2] << 8) | source[component * 2 + 1]);
            out[component] = (float)value * (1.0f / 32767.0f);
            break;
        }
        case RSX_VTX_TYPE_SINT16: {
            const s16 value = (s16)(
                (source[component * 2] << 8) | source[component * 2 + 1]);
            out[component] = (float)value;
            break;
        }
        case RSX_VTX_TYPE_CMP32:
            rsx_compact_be_cmp32(source, out);
            return 1;
        default:
            return 0;
        }
    }
    return 1;
}

void rsx_vertex_layout_plan_init(
    rsx_vertex_layout_plan* plan, u32 input_mask)
{
    if (!plan)
        return;
    memset(plan, 0, sizeof(*plan));
    plan->mask = input_mask & 0xFFFFu;
    for (u32 attr = 0; attr < RSX_DSP_NUM_VERTEX_ATTR; attr++)
        plan->slot_by_attr[attr] = -1;
    for (u32 attr = 0; attr < RSX_DSP_NUM_VERTEX_ATTR; attr++) {
        if (!(plan->mask & (1u << attr)))
            continue;
        const u32 slot = plan->count++;
        plan->attrs[slot] = (u8)attr;
        plan->slot_by_attr[attr] = (s8)slot;
    }
    plan->stride = (u32)plan->count * 16u;
}

void rsx_vertex_fetch_plan_init(
    rsx_vertex_fetch_plan* plan, const rsx_dispatch* rsx,
    const rsx_vertex_layout_plan* layout,
    rsx_vertex_guest_ptr_fn guest_ptr, void* guest_user)
{
    if (!plan || !rsx || !layout)
        return;
    memset(plan, 0, sizeof(*plan));
    plan->layout = *layout;
    plan->base_offset = rsx_dsp_vertex_data_base_offset(rsx);
    plan->divider_mask = rsx_dsp_reg(rsx, 0x1FC0);
    plan->guest_ptr = guest_ptr;
    plan->guest_user = guest_user;
    for (u32 attr = 0; attr < RSX_DSP_NUM_VERTEX_ATTR; attr++) {
        rsx_vertex_fetch_attr* fetch = &plan->attr[attr];
        rsx_dsp_get_vertex_attr(rsx, attr, &fetch->desc);
        fetch->elem_size =
            rsx_vertex_attrib_size(fetch->desc.type, fetch->desc.size);
        fetch->stride =
            fetch->desc.stride ? fetch->desc.stride : fetch->elem_size;
        rsx_dsp_vertex_default(rsx, attr, fetch->default_value);
        if (attr == 3 &&
            fetch->default_value[0] == 0.0f &&
            fetch->default_value[1] == 0.0f &&
            fetch->default_value[2] == 0.0f &&
            fetch->default_value[3] == 1.0f) {
            fetch->default_value[0] = 1.0f;
            fetch->default_value[1] = 1.0f;
            fetch->default_value[2] = 1.0f;
        }
    }
}

u32 rsx_vertex_inline_layout(
    const rsx_dispatch* rsx, u32 offsets[RSX_DSP_NUM_VERTEX_ATTR])
{
    u32 packed = 0, declared = 0;
    for (u32 attr = 0; attr < RSX_DSP_NUM_VERTEX_ATTR; attr++) {
        rsx_dsp_vertex_attr desc;
        rsx_dsp_get_vertex_attr(rsx, attr, &desc);
        if (offsets)
            offsets[attr] = packed;
        if (!desc.type || !desc.size)
            continue;
        packed += rsx_vertex_attrib_size(desc.type, desc.size);
        if (desc.stride > declared)
            declared = desc.stride;
    }
    return declared ? declared : packed;
}

void rsx_vertex_fetch_plan_set_inline(
    rsx_vertex_fetch_plan* plan, const rsx_dispatch* rsx,
    const u8* data, u32 bytes)
{
    if (!plan)
        return;
    plan->inline_data = NULL;
    plan->inline_bytes = 0;
    if (!data || !bytes || !rsx)
        return;
    plan->inline_stride = rsx_vertex_inline_layout(rsx, plan->inline_off);
    plan->inline_data = data;
    plan->inline_bytes = bytes;
}

void rsx_vertex_fetch_plan_prepare(
    rsx_vertex_fetch_plan* plan, const rsx_vertex_ref* refs, u32 count)
{
    if (!plan)
        return;
    /* Ordinary per-vertex attributes (rsx_vertex_freq_plain) all span the same
     * elements: find them once for the draw instead of once per attribute.
     * The per-attribute walk was 2.2 ms of the RSX thread a frame in
     * inFAMOUS 2's New Marais. */
    int plain_known = 0;
    u32 plain_first = UINT_MAX, plain_last = 0;
    for (u32 slot = 0; slot < plan->layout.count; slot++) {
        const u32 attr = plan->layout.attrs[slot];
        rsx_vertex_fetch_attr* fetch = &plan->attr[attr];
        fetch->stable_base = NULL;
        fetch->stable_first = 0;
        fetch->stable_last = 0;
        if (!refs || !count ||
            !fetch->desc.type || !fetch->desc.size || !fetch->elem_size)
            continue;

        /* INLINE_ARRAY: the stream is already one contiguous, correctly
         * strided array per attribute, which is exactly what stable_base
         * describes -- so it needs no resolver and no bounds fallback, only
         * the right base. */
        if (plan->inline_data) {
            const u32 stride =
                plan->inline_stride ? plan->inline_stride : fetch->stride;
            const u32 off = plan->inline_off[attr];
            if (!stride || off + fetch->elem_size > stride)
                continue;
            const u32 verts = plan->inline_bytes / stride;
            if (!verts)
                continue;
            fetch->stride = stride;
            fetch->stable_base = plan->inline_data + off;
            fetch->stable_first = 0;
            fetch->stable_last = verts - 1;
            continue;
        }

        if (!plan->guest_ptr)
            continue;

        u32 first = UINT_MAX;
        u32 last = 0;
        if (rsx_vertex_freq_plain(fetch->desc.frequency,
                                  (plan->divider_mask >> attr) & 1u)) {
            if (!plain_known) {
                plain_known = 1;
                for (u32 i = 0; i < count; i++) {
                    const u32 element = rsx_vertex_element_index(
                        refs[i].vertex_id, refs[i].base_index, 0, 0);
                    if (element < plain_first) plain_first = element;
                    if (element > plain_last) plain_last = element;
                }
            }
            first = plain_first;
            last = plain_last;
        } else for (u32 i = 0; i < count; i++) {
            const u32 element = rsx_vertex_element_index(
                refs[i].vertex_id, refs[i].base_index,
                fetch->desc.frequency,
                (plan->divider_mask >> attr) & 1u);
            if (element < first) first = element;
            if (element > last) last = element;
        }

        const u64 prefix = rsx_dsp_resolve_vertex_offset(
            plan->base_offset, fetch->desc.offset);
        const u64 start = prefix + (u64)first * fetch->stride;
        const u64 end =
            prefix + (u64)last * fetch->stride + fetch->elem_size;
        if (start > UINT_MAX || end > 0x100000000ull || end <= start ||
            end - start > UINT_MAX)
            continue;

        const u8* base = plan->guest_ptr(
            plan->guest_user, fetch->desc.location, (u32)start,
            (u32)(end - start));
        if (!base)
            continue;
        fetch->stable_base = base;
        fetch->stable_first = first;
        fetch->stable_last = last;
    }
}

void rsx_vertex_fetch_plan_prepare_seq(
    rsx_vertex_fetch_plan* plan, u32 first_v, u32 count, u32 base_index)
{
    if (!plan)
        return;
    const u32 e0 = (first_v + base_index) & 0x000FFFFFu;
    const int plain_wrap = count && ((u64)e0 + (u64)(count - 1u) > 0x000FFFFFu);
    for (u32 slot = 0; slot < plan->layout.count; slot++) {
        const u32 attr = plan->layout.attrs[slot];
        rsx_vertex_fetch_attr* fetch = &plan->attr[attr];
        fetch->stable_base = NULL;
        fetch->stable_first = 0;
        fetch->stable_last = 0;
        if (!count || !fetch->desc.type || !fetch->desc.size || !fetch->elem_size)
            continue;
        if (plan->inline_data) {
            const u32 stride =
                plan->inline_stride ? plan->inline_stride : fetch->stride;
            const u32 off = plan->inline_off[attr];
            if (!stride || off + fetch->elem_size > stride) continue;
            const u32 verts = plan->inline_bytes / stride;
            if (!verts) continue;
            fetch->stride = stride;
            fetch->stable_base = plan->inline_data + off;
            fetch->stable_first = 0;
            fetch->stable_last = verts - 1;
            continue;
        }
        if (!plan->guest_ptr)
            continue;
        u32 first = UINT_MAX;
        u32 last = 0;
        const u32 modulo = (plan->divider_mask >> attr) & 1u;
        if (rsx_vertex_freq_plain(fetch->desc.frequency, modulo)) {
            if (!plain_wrap) {
                first = e0;
                last = e0 + count - 1u;
            } else {
                first = 0;
                last = 0x000FFFFFu;
            }
        } else {
            for (u32 i = 0; i < count; i++) {
                const u32 element = rsx_vertex_element_index(
                    first_v + i, base_index, fetch->desc.frequency, modulo);
                if (element < first) first = element;
                if (element > last) last = element;
            }
        }
        const u64 prefix = rsx_dsp_resolve_vertex_offset(
            plan->base_offset, fetch->desc.offset);
        const u64 start = prefix + (u64)first * fetch->stride;
        const u64 end =
            prefix + (u64)last * fetch->stride + fetch->elem_size;
        if (start > UINT_MAX || end > 0x100000000ull || end <= start ||
            end - start > UINT_MAX)
            continue;
        const u8* base = plan->guest_ptr(
            plan->guest_user, fetch->desc.location, (u32)start,
            (u32)(end - start));
        if (!base)
            continue;
        fetch->stable_base = base;
        fetch->stable_first = first;
        fetch->stable_last = last;
    }
}

/* One attribute of one vertex, exactly as rsx_vertex_fetch_one does it. */
static int rsx_vertex_fetch_attr_value(
    const rsx_vertex_fetch_plan* plan, u32 attr,
    const rsx_vertex_ref* ref, float* value)
{
    const rsx_vertex_fetch_attr* fetch = &plan->attr[attr];
    if (!fetch->desc.type || !fetch->desc.size) {
        memcpy(value, fetch->default_value, 16);
        return 1;
    }

    const u32 element = rsx_vertex_element_index(
        ref->vertex_id, ref->base_index, fetch->desc.frequency,
        (plan->divider_mask >> attr) & 1u);
    const u8* source = NULL;
    if (fetch->stable_base &&
        element >= fetch->stable_first && element <= fetch->stable_last) {
        source = fetch->stable_base +
            (u64)(element - fetch->stable_first) * fetch->stride;
    } else if (plan->inline_data) {
        /* An inline draw has no vertex array to fall back to: the array
         * offsets still hold whatever the last ordinary draw bound, and
         * reading them would feed this draw another mesh's vertices.
         * An attribute the stream does not supply gets its default,
         * which is what the hardware feeds. */
        source = NULL;
    } else if (plan->guest_ptr) {
        const u32 offset =
            rsx_dsp_resolve_vertex_offset(plan->base_offset,
                                          fetch->desc.offset) +
            element * fetch->stride;
        source = plan->guest_ptr(
            plan->guest_user, fetch->desc.location, offset,
            fetch->elem_size);
    }

    if (source && rsx_vertex_decode_element(
            fetch->desc.type, fetch->desc.size, source, value))
        return 1;
    if (attr == 0)
        return 0;
    memcpy(value, fetch->default_value, 16);
    return 1;
}

int rsx_vertex_fetch_one(
    const rsx_vertex_fetch_plan* plan, const rsx_vertex_ref* ref, u8* out)
{
    if (!plan || !ref || (!out && plan->layout.stride))
        return 0;
    for (u32 slot = 0; slot < plan->layout.count; slot++)
        if (!rsx_vertex_fetch_attr_value(plan, plan->layout.attrs[slot], ref,
                                   (float*)(out + slot * 16u)))
            return 0;
    return 1;
}

/* The stable-range loop for one attribute and one vertex type: `decode`
 * reads `src` into `v` (pre-set to 0,0,0,1) for components c < n. Elements
 * outside the stable range take the one-vertex path. */
#define RSX_FETCH_LOOP_BODY(elem_expr, decode_body)                             \
    for (u32 i = 0; i < count; i++) {                                           \
        float* v = (float*)(out_slot + (size_t)i * stride);                     \
        const u32 element = (elem_expr);                                        \
        if (__builtin_expect(element - first > span, 0)) {                      \
            if (!rsx_vertex_fetch_attr_value(plan, attr, &refs[i], v)) return 0; \
            continue;                                                           \
        }                                                                       \
        const u8* src = base + (u64)(element - first) * fstride;                \
        decode_body;                                                            \
    }

#define RSX_FETCH_LOOP(decode)                                                  \
    if (plain) {                                                                \
        RSX_FETCH_LOOP_BODY(                                                    \
            (refs[i].vertex_id + refs[i].base_index) & 0x000FFFFFu,             \
            v[0] = v[1] = v[2] = 0.0f; v[3] = 1.0f;                             \
            for (u32 c = 0; c < n; c++) { decode; })                            \
    } else {                                                                    \
        RSX_FETCH_LOOP_BODY(                                                    \
            rsx_vertex_element_index(refs[i].vertex_id, refs[i].base_index,     \
                                     fetch->desc.frequency, modulo),            \
            v[0] = v[1] = v[2] = 0.0f; v[3] = 1.0f;                             \
            for (u32 c = 0; c < n; c++) { decode; })                            \
    }

/* Sequential contiguous fast path for plain per-vertex attributes when
 * refs[i] = {v0 + i, b0} and all elements lie inside [first .. last]:
 * eliminates refs[i] loads, bounds branches, and index multiplies. */
#define RSX_FETCH_SEQ_LOOP(decode_body)                                         \
    do {                                                                        \
        const u8* src = base + (u64)(seq_first_elem - first) * fstride;         \
        u8* dst = out_slot;                                                     \
        for (u32 i = 0; i < count; i++, src += fstride, dst += stride) {        \
            float* v = (float*)dst;                                             \
            decode_body;                                                        \
        }                                                                       \
    } while (0)

/* Decode a guaranteed plain-stable sequential slice [0..count) starting at
 * element seq_first_elem into `out`. Pure read-only on `plan`, safe for parallel
 * GCD slices across disjoint vertex ranges. */
static void rsx_vertex_fetch_seq_plain_slice(
    const rsx_vertex_fetch_plan* plan, u32 seq_first_elem, u32 count, u8* out)
{
    const u32 stride = plan->layout.stride;
    for (u32 slot = 0; slot < plan->layout.count; slot++) {
        const u32 attr = plan->layout.attrs[slot];
        const rsx_vertex_fetch_attr* fetch = &plan->attr[attr];
        u8* const out_slot = out + slot * 16u;
        const u32 type = fetch->desc.type;
        if (!type || !fetch->desc.size) {
            const float* def = fetch->default_value;
            for (u32 i = 0; i < count; i++)
                memcpy(out_slot + (size_t)i * stride, def, 16);
            continue;
        }
        const u8* const base = fetch->stable_base;
        const u32 first = fetch->stable_first;
        const u32 fstride = fetch->stride;
        const u32 n = fetch->desc.size < 4 ? fetch->desc.size : 4;
        switch (type) {
        case RSX_VTX_TYPE_FLOAT:
            if (n == 3u) {
#if defined(__aarch64__) || defined(__ARM_NEON)
                RSX_FETCH_SEQ_LOOP(
                    u64 lo8; u32 hi4;
                    memcpy(&lo8, src, 8); memcpy(&hi4, src + 8, 4);
                    uint32x4_t q = vreinterpretq_u32_u8(vrev32q_u8(vreinterpretq_u8_u64(
                        vcombine_u64(vcreate_u64(lo8), vcreate_u64((u64)hi4)))));
                    q = vsetq_lane_u32(0x3F800000u, q, 3);
                    vst1q_u32((u32*)v, q););
#else
                RSX_FETCH_SEQ_LOOP(
                    v[0] = rsx_compact_be_f32(src + 0);
                    v[1] = rsx_compact_be_f32(src + 4);
                    v[2] = rsx_compact_be_f32(src + 8);
                    v[3] = 1.0f;);
#endif
            } else if (n == 2u) {
#if defined(__aarch64__) || defined(__ARM_NEON)
                const float32x2_t tail = { 0.0f, 1.0f };
                RSX_FETCH_SEQ_LOOP(
                    u64 raw8; memcpy(&raw8, src, 8);
                    const float32x2_t lo = vreinterpret_f32_u8(
                        vrev32_u8(vreinterpret_u8_u64(vcreate_u64(raw8))));
                    vst1q_f32(v, vcombine_f32(lo, tail)););
#else
                RSX_FETCH_SEQ_LOOP(
                    v[0] = rsx_compact_be_f32(src + 0);
                    v[1] = rsx_compact_be_f32(src + 4);
                    v[2] = 0.0f; v[3] = 1.0f;);
#endif
            } else if (n == 4u) {
#if defined(__aarch64__) || defined(__ARM_NEON)
                RSX_FETCH_SEQ_LOOP(
                    vst1q_u8((u8*)v, vrev32q_u8(vld1q_u8(src))););
#else
                RSX_FETCH_SEQ_LOOP(
                    v[0] = rsx_compact_be_f32(src + 0);
                    v[1] = rsx_compact_be_f32(src + 4);
                    v[2] = rsx_compact_be_f32(src + 8);
                    v[3] = rsx_compact_be_f32(src + 12););
#endif
            } else {
                RSX_FETCH_SEQ_LOOP(
                    v[0] = rsx_compact_be_f32(src + 0);
                    v[1] = 0.0f; v[2] = 0.0f; v[3] = 1.0f;);
            }
            break;
        case RSX_VTX_TYPE_HALF:
            if (n == 2u) {
#if defined(__aarch64__) && defined(__ARM_FP16_FORMAT_IEEE)
                const uint16x4_t exp_m = vdup_n_u16(0x7C00u);
                const uint16x4_t sgn_m = vdup_n_u16(0x8000u);
                const float32x2_t tail = { 0.0f, 1.0f };
                RSX_FETCH_SEQ_LOOP(
                    u32 raw4; memcpy(&raw4, src, 4);
                    const uint16x4_t h = vreinterpret_u16_u8(vrev16_u8(
                        vreinterpret_u8_u32(vdup_n_u32(raw4))));
                    const uint16x4_t hc = vbsl_u16(vtst_u16(h, exp_m), h, vand_u16(h, sgn_m));
                    const float32x4_t fv = vcvt_f32_f16(vreinterpret_f16_u16(hc));
                    vst1q_f32(v, vcombine_f32(vget_low_f32(fv), tail)););
#else
                RSX_FETCH_SEQ_LOOP(
                    v[0] = rsx_compact_be_f16(src + 0);
                    v[1] = rsx_compact_be_f16(src + 2);
                    v[2] = 0.0f; v[3] = 1.0f;);
#endif
            } else if (n == 4u) {
#if defined(__aarch64__) && defined(__ARM_FP16_FORMAT_IEEE)
                const uint16x4_t exp_m = vdup_n_u16(0x7C00u);
                const uint16x4_t sgn_m = vdup_n_u16(0x8000u);
                RSX_FETCH_SEQ_LOOP(
                    const uint16x4_t h = vreinterpret_u16_u8(vrev16_u8(vld1_u8(src)));
                    const uint16x4_t hc = vbsl_u16(vtst_u16(h, exp_m), h, vand_u16(h, sgn_m));
                    vst1q_f32(v, vcvt_f32_f16(vreinterpret_f16_u16(hc))););
#else
                RSX_FETCH_SEQ_LOOP(
                    v[0] = rsx_compact_be_f16(src + 0);
                    v[1] = rsx_compact_be_f16(src + 2);
                    v[2] = rsx_compact_be_f16(src + 4);
                    v[3] = rsx_compact_be_f16(src + 6););
#endif
            } else if (n == 3u) {
#if defined(__aarch64__) && defined(__ARM_FP16_FORMAT_IEEE)
                const uint16x4_t exp_m = vdup_n_u16(0x7C00u);
                const uint16x4_t sgn_m = vdup_n_u16(0x8000u);
                RSX_FETCH_SEQ_LOOP(
                    u32 lo4; u16 hi2; memcpy(&lo4, src, 4); memcpy(&hi2, src + 4, 2);
                    const u64 raw8 = (u64)lo4 | ((u64)hi2 << 32);
                    const uint16x4_t h = vreinterpret_u16_u8(vrev16_u8(
                        vreinterpret_u8_u64(vcreate_u64(raw8))));
                    const uint16x4_t hc = vbsl_u16(vtst_u16(h, exp_m), h, vand_u16(h, sgn_m));
                    vst1q_f32(v, vsetq_lane_f32(1.0f, vcvt_f32_f16(vreinterpret_f16_u16(hc)), 3)););
#else
                RSX_FETCH_SEQ_LOOP(
                    v[0] = rsx_compact_be_f16(src + 0);
                    v[1] = rsx_compact_be_f16(src + 2);
                    v[2] = rsx_compact_be_f16(src + 4);
                    v[3] = 1.0f;);
#endif
            } else {
                RSX_FETCH_SEQ_LOOP(
                    v[0] = rsx_compact_be_f16(src + 0);
                    v[1] = 0.0f; v[2] = 0.0f; v[3] = 1.0f;);
            }
            break;
        case RSX_VTX_TYPE_UNORM8:
            if (n == 4u) {
#if defined(__aarch64__) || defined(__ARM_NEON)
                RSX_FETCH_SEQ_LOOP(
                    u32 px; memcpy(&px, src, 4);
                    const uint8x8_t b8 = vreinterpret_u8_u32(vdup_n_u32(px));
                    const uint32x4_t u32v = vmovl_u16(vget_low_u16(vmovl_u8(b8)));
                    vst1q_f32(v, vmulq_n_f32(vcvtq_f32_u32(u32v), 1.0f / 255.0f)););
#else
                RSX_FETCH_SEQ_LOOP(
                    v[0] = (float)src[0] * (1.0f / 255.0f); v[1] = (float)src[1] * (1.0f / 255.0f);
                    v[2] = (float)src[2] * (1.0f / 255.0f); v[3] = (float)src[3] * (1.0f / 255.0f););
#endif
            } else {
                RSX_FETCH_SEQ_LOOP(
                    v[0] = v[1] = v[2] = 0.0f; v[3] = 1.0f;
                    for (u32 c = 0; c < n; c++) v[c] = (float)src[c] * (1.0f / 255.0f););
            }
            break;
        case RSX_VTX_TYPE_UINT8:
            RSX_FETCH_SEQ_LOOP(
                v[0] = v[1] = v[2] = 0.0f; v[3] = 1.0f;
                for (u32 c = 0; c < n; c++) v[c] = (float)src[c];);
            break;
        case RSX_VTX_TYPE_SNORM16:
            if (n == 2u) {
#if defined(__aarch64__) || defined(__ARM_NEON)
                const float32x2_t tail = { 0.0f, 1.0f };
                RSX_FETCH_SEQ_LOOP(
                    u32 raw4; memcpy(&raw4, src, 4);
                    const int16x4_t h4 = vreinterpret_s16_u8(vrev16_u8(
                        vreinterpret_u8_u32(vdup_n_u32(raw4))));
                    const float32x4_t fv = vmulq_n_f32(vcvtq_f32_s32(vmovl_s16(h4)), 1.0f / 32767.0f);
                    vst1q_f32(v, vcombine_f32(vget_low_f32(fv), tail)););
#else
                RSX_FETCH_SEQ_LOOP(
                    v[0] = (float)(s16)((src[0] << 8) | src[1]) * (1.0f / 32767.0f);
                    v[1] = (float)(s16)((src[2] << 8) | src[3]) * (1.0f / 32767.0f);
                    v[2] = 0.0f; v[3] = 1.0f;);
#endif
            } else if (n == 3u) {
#if defined(__aarch64__) || defined(__ARM_NEON)
                RSX_FETCH_SEQ_LOOP(
                    u32 lo4; u16 hi2; memcpy(&lo4, src, 4); memcpy(&hi2, src + 4, 2);
                    const u64 raw8 = (u64)lo4 | ((u64)hi2 << 32);
                    const int16x4_t h4 = vreinterpret_s16_u8(vrev16_u8(
                        vreinterpret_u8_u64(vcreate_u64(raw8))));
                    const float32x4_t fv = vmulq_n_f32(vcvtq_f32_s32(vmovl_s16(h4)), 1.0f / 32767.0f);
                    vst1q_f32(v, vsetq_lane_f32(1.0f, fv, 3)););
#else
                RSX_FETCH_SEQ_LOOP(
                    v[0] = (float)(s16)((src[0] << 8) | src[1]) * (1.0f / 32767.0f);
                    v[1] = (float)(s16)((src[2] << 8) | src[3]) * (1.0f / 32767.0f);
                    v[2] = (float)(s16)((src[4] << 8) | src[5]) * (1.0f / 32767.0f);
                    v[3] = 1.0f;);
#endif
            } else if (n == 4u) {
#if defined(__aarch64__) || defined(__ARM_NEON)
                RSX_FETCH_SEQ_LOOP(
                    const int16x4_t h4 = vreinterpret_s16_u8(vrev16_u8(vld1_u8(src)));
                    vst1q_f32(v, vmulq_n_f32(vcvtq_f32_s32(vmovl_s16(h4)), 1.0f / 32767.0f)););
#else
                RSX_FETCH_SEQ_LOOP(
                    v[0] = (float)(s16)((src[0] << 8) | src[1]) * (1.0f / 32767.0f);
                    v[1] = (float)(s16)((src[2] << 8) | src[3]) * (1.0f / 32767.0f);
                    v[2] = (float)(s16)((src[4] << 8) | src[5]) * (1.0f / 32767.0f);
                    v[3] = (float)(s16)((src[6] << 8) | src[7]) * (1.0f / 32767.0f););
#endif
            } else {
                RSX_FETCH_SEQ_LOOP(
                    v[0] = (float)(s16)((src[0] << 8) | src[1]) * (1.0f / 32767.0f);
                    v[1] = 0.0f; v[2] = 0.0f; v[3] = 1.0f;);
            }
            break;
        case RSX_VTX_TYPE_SINT16:
            RSX_FETCH_SEQ_LOOP(
                v[0] = v[1] = v[2] = 0.0f; v[3] = 1.0f;
                for (u32 c = 0; c < n; c++) v[c] = (float)(s16)((src[c * 2] << 8) | src[c * 2 + 1]););
            break;
        case RSX_VTX_TYPE_CMP32:
#if defined(__aarch64__) || defined(__ARM_NEON)
        {
            const int32x4_t sh_l = { 21, 10, 0, 0 };
            const int32x4_t sh_r = { -21, -21, -22, 0 };
            const float32x4_t sc = { 1.0f / 1023.0f, 1.0f / 1023.0f, 1.0f / 511.0f, 1.0f };
            const float32x4_t one_v = { 0.0f, 0.0f, 0.0f, 1.0f };
            const u8* src = base + (u64)(seq_first_elem - first) * fstride;
            u8* dst = out_slot;
            u32 i = 0;
            for (; i + 1u < count; i += 2u, src += fstride * 2u, dst += stride * 2u) {
                const uint32x4_t w0 = vreinterpretq_u32_u8(vrev32q_u8(vreinterpretq_u8_u32(
                    vld1q_dup_u32((const u32*)(const void*)src))));
                const uint32x4_t w1 = vreinterpretq_u32_u8(vrev32q_u8(vreinterpretq_u8_u32(
                    vld1q_dup_u32((const u32*)(const void*)(src + fstride)))));
                const int32x4_t vi0 = vshlq_s32(vreinterpretq_s32_u32(vshlq_u32(w0, sh_l)), sh_r);
                const int32x4_t vi1 = vshlq_s32(vreinterpretq_s32_u32(vshlq_u32(w1, sh_l)), sh_r);
                const float32x4_t fv0 = vmulq_f32(vcvtq_f32_s32(vi0), sc);
                const float32x4_t fv1 = vmulq_f32(vcvtq_f32_s32(vi1), sc);
                vst1q_f32((float*)dst, vcopyq_laneq_f32(fv0, 3, one_v, 3));
                vst1q_f32((float*)(dst + stride), vcopyq_laneq_f32(fv1, 3, one_v, 3));
            }
            if (i < count) {
                const uint32x4_t w0 = vreinterpretq_u32_u8(vrev32q_u8(vreinterpretq_u8_u32(
                    vld1q_dup_u32((const u32*)(const void*)src))));
                const int32x4_t vi0 = vshlq_s32(vreinterpretq_s32_u32(vshlq_u32(w0, sh_l)), sh_r);
                const float32x4_t fv0 = vmulq_f32(vcvtq_f32_s32(vi0), sc);
                vst1q_f32((float*)dst, vcopyq_laneq_f32(fv0, 3, one_v, 3));
            }
        }
#else
            RSX_FETCH_SEQ_LOOP(rsx_compact_be_cmp32(src, v););
#endif
            break;
        default:
            break;
        }
    }
}

/* Tile sequential plain fetches in 128-vertex L1D-resident blocks (~16-24 KB)
 * so every interleaved source cache line is read once and every output Metal
 * staging cache line is written back once instead of N_attrs times. */
static void rsx_vertex_fetch_seq_plain_tiled(
    const rsx_vertex_fetch_plan* plan, u32 seq_first_elem, u32 count, u8* out)
{
    const u32 stride = plan->layout.stride;
    const u32 tile = 128u;
    for (u32 off = 0; off < count; off += tile) {
        const u32 chunk = (count - off < tile) ? (count - off) : tile;
        rsx_vertex_fetch_seq_plain_slice(plan, seq_first_elem + off, chunk,
                                         out + (size_t)off * stride);
    }
}

static int rsx_vertex_plan_all_plain_stable(
    const rsx_vertex_fetch_plan* plan, u32 seq_first_elem, u32 count)
{
    if (!count || (u64)seq_first_elem + (u64)(count - 1u) > 0x000FFFFFu)
        return 0;
    for (u32 slot = 0; slot < plan->layout.count; slot++) {
        const u32 attr = plan->layout.attrs[slot];
        const rsx_vertex_fetch_attr* f = &plan->attr[attr];
        if (!f->desc.type || !f->desc.size) continue;
        if (!f->stable_base || f->desc.type < RSX_VTX_TYPE_SNORM16 ||
            f->desc.type > RSX_VTX_TYPE_UINT8)
            return 0;
        const u32 modulo = (plan->divider_mask >> attr) & 1u;
        if (!rsx_vertex_freq_plain(f->desc.frequency, modulo))
            return 0;
        if (seq_first_elem < f->stable_first ||
            (seq_first_elem - f->stable_first) + (count - 1u) > (f->stable_last - f->stable_first))
            return 0;
    }
    return 1;
}

int rsx_vertex_fetch_seq(
    const rsx_vertex_fetch_plan* plan, u32 first_v, u32 base_index, u32 count,
    u8* out)
{
    if (!plan || (!out && plan->layout.stride && count))
        return 0;
    if (!count || !plan->layout.count)
        return 1;
    const u32 e0 = (first_v + base_index) & 0x000FFFFFu;
    if (rsx_vertex_plan_all_plain_stable(plan, e0, count)) {
        /* Run inline on the walker thread: 5 spurs_pm + walker already saturate
         * the 6 P-cores on M5 Max, so GCD fan-out causes P-core preemption. */
        rsx_vertex_fetch_seq_plain_tiled(plan, e0, count, out);
        return 1;
    }
    const u32 stride = plan->layout.stride;
    for (u32 i = 0; i < count; i++) {
        rsx_vertex_ref ref = { first_v + i, base_index };
        if (!rsx_vertex_fetch_one(plan, &ref, out + (size_t)i * stride))
            return 0;
    }
    return 1;
}

int rsx_vertex_fetch_many(
    const rsx_vertex_fetch_plan* plan, const rsx_vertex_ref* refs, u32 count,
    u8* out)
{
    if (!plan || (!refs && count) || (!out && plan->layout.stride && count))
        return 0;
    const u32 stride = plan->layout.stride;
    int sequential = 0;
    u32 seq_first_elem = 0;
    if (count > 0 && plan->layout.count > 0) {
        const u32 b0 = refs[0].base_index;
        const u32 v0 = refs[0].vertex_id;
        const u32 e0 = (v0 + b0) & 0x000FFFFFu;
        if (refs[count - 1u].base_index == b0 &&
            refs[count - 1u].vertex_id == v0 + count - 1u &&
            (u64)e0 + (u64)(count - 1u) <= 0x000FFFFFu) {
            sequential = 1;
            for (u32 i = 1u; i + 1u < count; i++) {
                if (refs[i].vertex_id != v0 + i || refs[i].base_index != b0) {
                    sequential = 0;
                    break;
                }
            }
            seq_first_elem = e0;
        }
    }
    if (sequential && rsx_vertex_plan_all_plain_stable(plan, seq_first_elem, count)) {
        rsx_vertex_fetch_seq_plain_tiled(plan, seq_first_elem, count, out);
        return 1;
    }
    for (u32 slot = 0; slot < plan->layout.count; slot++) {
        const u32 attr = plan->layout.attrs[slot];
        const rsx_vertex_fetch_attr* fetch = &plan->attr[attr];
        const u8* base = fetch->stable_base;
        const u32 type = fetch->desc.type;
        u8* const out_slot = out + slot * 16u;
        if (!type || !fetch->desc.size) {
            const float* def = fetch->default_value;
            for (u32 i = 0; i < count; i++)
                memcpy(out_slot + (size_t)i * stride, def, 16);
            continue;
        }
        if (!base || type < RSX_VTX_TYPE_SNORM16 || type > RSX_VTX_TYPE_UINT8) {
            for (u32 i = 0; i < count; i++)
                if (!rsx_vertex_fetch_attr_value(plan, attr, &refs[i],
                        (float*)(out_slot + (size_t)i * stride)))
                    return 0;
            continue;
        }
        const u32 first = fetch->stable_first;
        const u32 span = fetch->stable_last - first;
        const u32 fstride = fetch->stride;
        const u32 modulo = (plan->divider_mask >> attr) & 1u;
        const int plain = rsx_vertex_freq_plain(fetch->desc.frequency, modulo);
        const int seq_ok = sequential && plain &&
                           seq_first_elem >= first &&
                           (seq_first_elem - first) + (count - 1u) <= span;
        const u32 n = fetch->desc.size < 4 ? fetch->desc.size : 4;
        switch (type) {
        case RSX_VTX_TYPE_FLOAT:
            if (seq_ok && n == 3u) {
#if defined(__aarch64__) || defined(__ARM_NEON)
                RSX_FETCH_SEQ_LOOP(
                    u64 lo8; u32 hi4;
                    memcpy(&lo8, src, 8); memcpy(&hi4, src + 8, 4);
                    uint32x4_t q = vreinterpretq_u32_u8(vrev32q_u8(vreinterpretq_u8_u64(
                        vcombine_u64(vcreate_u64(lo8), vcreate_u64((u64)hi4)))));
                    q = vsetq_lane_u32(0x3F800000u, q, 3);
                    vst1q_u32((u32*)v, q););
#else
                RSX_FETCH_SEQ_LOOP(
                    v[0] = rsx_compact_be_f32(src + 0);
                    v[1] = rsx_compact_be_f32(src + 4);
                    v[2] = rsx_compact_be_f32(src + 8);
                    v[3] = 1.0f;);
#endif
            } else if (seq_ok && n == 2u) {
#if defined(__aarch64__) || defined(__ARM_NEON)
                const float32x2_t tail = { 0.0f, 1.0f };
                RSX_FETCH_SEQ_LOOP(
                    u64 raw8; memcpy(&raw8, src, 8);
                    const float32x2_t lo = vreinterpret_f32_u8(
                        vrev32_u8(vreinterpret_u8_u64(vcreate_u64(raw8))));
                    vst1q_f32(v, vcombine_f32(lo, tail)););
#else
                RSX_FETCH_SEQ_LOOP(
                    v[0] = rsx_compact_be_f32(src + 0);
                    v[1] = rsx_compact_be_f32(src + 4);
                    v[2] = 0.0f; v[3] = 1.0f;);
#endif
            } else if (seq_ok && n == 4u) {
#if defined(__aarch64__) || defined(__ARM_NEON)
                RSX_FETCH_SEQ_LOOP(
                    vst1q_u8((u8*)v, vrev32q_u8(vld1q_u8(src))););
#else
                RSX_FETCH_SEQ_LOOP(
                    v[0] = rsx_compact_be_f32(src + 0);
                    v[1] = rsx_compact_be_f32(src + 4);
                    v[2] = rsx_compact_be_f32(src + 8);
                    v[3] = rsx_compact_be_f32(src + 12););
#endif
            } else if (plain && n == 3u) {
#if defined(__aarch64__) || defined(__ARM_NEON)
                RSX_FETCH_LOOP_BODY(
                    (refs[i].vertex_id + refs[i].base_index) & 0x000FFFFFu,
                    u64 lo8; u32 hi4;
                    memcpy(&lo8, src, 8); memcpy(&hi4, src + 8, 4);
                    uint32x4_t q = vreinterpretq_u32_u8(vrev32q_u8(vreinterpretq_u8_u64(
                        vcombine_u64(vcreate_u64(lo8), vcreate_u64((u64)hi4)))));
                    q = vsetq_lane_u32(0x3F800000u, q, 3);
                    vst1q_u32((u32*)v, q);)
#else
                RSX_FETCH_LOOP_BODY(
                    (refs[i].vertex_id + refs[i].base_index) & 0x000FFFFFu,
                    v[0] = rsx_compact_be_f32(src + 0);
                    v[1] = rsx_compact_be_f32(src + 4);
                    v[2] = rsx_compact_be_f32(src + 8);
                    v[3] = 1.0f;)
#endif
            } else if (plain && n == 2u) {
#if defined(__aarch64__) || defined(__ARM_NEON)
                const float32x2_t tail = { 0.0f, 1.0f };
                RSX_FETCH_LOOP_BODY(
                    (refs[i].vertex_id + refs[i].base_index) & 0x000FFFFFu,
                    u64 raw8; memcpy(&raw8, src, 8);
                    const float32x2_t lo = vreinterpret_f32_u8(
                        vrev32_u8(vreinterpret_u8_u64(vcreate_u64(raw8))));
                    vst1q_f32(v, vcombine_f32(lo, tail));)
#else
                RSX_FETCH_LOOP_BODY(
                    (refs[i].vertex_id + refs[i].base_index) & 0x000FFFFFu,
                    v[0] = rsx_compact_be_f32(src + 0);
                    v[1] = rsx_compact_be_f32(src + 4);
                    v[2] = 0.0f; v[3] = 1.0f;)
#endif
            } else if (plain && n == 4u) {
#if defined(__aarch64__) || defined(__ARM_NEON)
                RSX_FETCH_LOOP_BODY(
                    (refs[i].vertex_id + refs[i].base_index) & 0x000FFFFFu,
                    vst1q_u8((u8*)v, vrev32q_u8(vld1q_u8(src)));)
#else
                RSX_FETCH_LOOP_BODY(
                    (refs[i].vertex_id + refs[i].base_index) & 0x000FFFFFu,
                    v[0] = rsx_compact_be_f32(src + 0);
                    v[1] = rsx_compact_be_f32(src + 4);
                    v[2] = rsx_compact_be_f32(src + 8);
                    v[3] = rsx_compact_be_f32(src + 12);)
#endif
            } else {
                RSX_FETCH_LOOP(v[c] = rsx_compact_be_f32(src + c * 4))
            }
            break;
        case RSX_VTX_TYPE_HALF:
            if (seq_ok && n == 2u) {
#if defined(__aarch64__) && defined(__ARM_FP16_FORMAT_IEEE)
                const uint16x4_t exp_m = vdup_n_u16(0x7C00u);
                const uint16x4_t sgn_m = vdup_n_u16(0x8000u);
                const float32x2_t tail = { 0.0f, 1.0f };
                RSX_FETCH_SEQ_LOOP(
                    u32 raw4; memcpy(&raw4, src, 4);
                    const uint16x4_t h = vreinterpret_u16_u8(vrev16_u8(
                        vreinterpret_u8_u32(vdup_n_u32(raw4))));
                    const uint16x4_t hc = vbsl_u16(vtst_u16(h, exp_m), h, vand_u16(h, sgn_m));
                    const float32x4_t fv = vcvt_f32_f16(vreinterpret_f16_u16(hc));
                    vst1q_f32(v, vcombine_f32(vget_low_f32(fv), tail)););
#else
                RSX_FETCH_SEQ_LOOP(
                    v[0] = rsx_compact_be_f16(src + 0);
                    v[1] = rsx_compact_be_f16(src + 2);
                    v[2] = 0.0f; v[3] = 1.0f;);
#endif
            } else if (seq_ok && n == 4u) {
#if defined(__aarch64__) && defined(__ARM_FP16_FORMAT_IEEE)
                const uint16x4_t exp_m = vdup_n_u16(0x7C00u);
                const uint16x4_t sgn_m = vdup_n_u16(0x8000u);
                RSX_FETCH_SEQ_LOOP(
                    const uint16x4_t h = vreinterpret_u16_u8(vrev16_u8(vld1_u8(src)));
                    const uint16x4_t hc = vbsl_u16(vtst_u16(h, exp_m), h, vand_u16(h, sgn_m));
                    vst1q_f32(v, vcvt_f32_f16(vreinterpret_f16_u16(hc))););
#else
                RSX_FETCH_SEQ_LOOP(
                    v[0] = rsx_compact_be_f16(src + 0);
                    v[1] = rsx_compact_be_f16(src + 2);
                    v[2] = rsx_compact_be_f16(src + 4);
                    v[3] = rsx_compact_be_f16(src + 6););
#endif
            } else if (seq_ok && n == 3u) {
#if defined(__aarch64__) && defined(__ARM_FP16_FORMAT_IEEE)
                const uint16x4_t exp_m = vdup_n_u16(0x7C00u);
                const uint16x4_t sgn_m = vdup_n_u16(0x8000u);
                RSX_FETCH_SEQ_LOOP(
                    u32 lo4; u16 hi2; memcpy(&lo4, src, 4); memcpy(&hi2, src + 4, 2);
                    const u64 raw8 = (u64)lo4 | ((u64)hi2 << 32);
                    const uint16x4_t h = vreinterpret_u16_u8(vrev16_u8(
                        vreinterpret_u8_u64(vcreate_u64(raw8))));
                    const uint16x4_t hc = vbsl_u16(vtst_u16(h, exp_m), h, vand_u16(h, sgn_m));
                    vst1q_f32(v, vsetq_lane_f32(1.0f, vcvt_f32_f16(vreinterpret_f16_u16(hc)), 3)););
#else
                RSX_FETCH_SEQ_LOOP(
                    v[0] = rsx_compact_be_f16(src + 0);
                    v[1] = rsx_compact_be_f16(src + 2);
                    v[2] = rsx_compact_be_f16(src + 4);
                    v[3] = 1.0f;);
#endif
            } else if (plain && n == 2u) {
#if defined(__aarch64__) && defined(__ARM_FP16_FORMAT_IEEE)
                const uint16x4_t exp_m = vdup_n_u16(0x7C00u);
                const uint16x4_t sgn_m = vdup_n_u16(0x8000u);
                const float32x2_t tail = { 0.0f, 1.0f };
                RSX_FETCH_LOOP_BODY(
                    (refs[i].vertex_id + refs[i].base_index) & 0x000FFFFFu,
                    u32 raw4; memcpy(&raw4, src, 4);
                    const uint16x4_t h = vreinterpret_u16_u8(vrev16_u8(
                        vreinterpret_u8_u32(vdup_n_u32(raw4))));
                    const uint16x4_t hc = vbsl_u16(vtst_u16(h, exp_m), h, vand_u16(h, sgn_m));
                    const float32x4_t fv = vcvt_f32_f16(vreinterpret_f16_u16(hc));
                    vst1q_f32(v, vcombine_f32(vget_low_f32(fv), tail));)
#else
                RSX_FETCH_LOOP_BODY(
                    (refs[i].vertex_id + refs[i].base_index) & 0x000FFFFFu,
                    v[0] = rsx_compact_be_f16(src + 0);
                    v[1] = rsx_compact_be_f16(src + 2);
                    v[2] = 0.0f; v[3] = 1.0f;)
#endif
            } else if (plain && n == 4u) {
#if defined(__aarch64__) && defined(__ARM_FP16_FORMAT_IEEE)
                const uint16x4_t exp_m = vdup_n_u16(0x7C00u);
                const uint16x4_t sgn_m = vdup_n_u16(0x8000u);
                RSX_FETCH_LOOP_BODY(
                    (refs[i].vertex_id + refs[i].base_index) & 0x000FFFFFu,
                    const uint16x4_t h = vreinterpret_u16_u8(vrev16_u8(vld1_u8(src)));
                    const uint16x4_t hc = vbsl_u16(vtst_u16(h, exp_m), h, vand_u16(h, sgn_m));
                    vst1q_f32(v, vcvt_f32_f16(vreinterpret_f16_u16(hc)));)
#else
                RSX_FETCH_LOOP_BODY(
                    (refs[i].vertex_id + refs[i].base_index) & 0x000FFFFFu,
                    v[0] = rsx_compact_be_f16(src + 0);
                    v[1] = rsx_compact_be_f16(src + 2);
                    v[2] = rsx_compact_be_f16(src + 4);
                    v[3] = rsx_compact_be_f16(src + 6);)
#endif
            } else {
                RSX_FETCH_LOOP(v[c] = rsx_compact_be_f16(src + c * 2))
            }
            break;
        case RSX_VTX_TYPE_UNORM8:
            if (seq_ok && n == 4u) {
#if defined(__aarch64__) || defined(__ARM_NEON)
                RSX_FETCH_SEQ_LOOP(
                    u32 px; memcpy(&px, src, 4);
                    const uint8x8_t b8 = vreinterpret_u8_u32(vdup_n_u32(px));
                    const uint32x4_t u32v = vmovl_u16(vget_low_u16(vmovl_u8(b8)));
                    vst1q_f32(v, vmulq_n_f32(vcvtq_f32_u32(u32v), 1.0f / 255.0f)););
#else
                RSX_FETCH_SEQ_LOOP(
                    v[0] = (float)src[0] * (1.0f / 255.0f); v[1] = (float)src[1] * (1.0f / 255.0f);
                    v[2] = (float)src[2] * (1.0f / 255.0f); v[3] = (float)src[3] * (1.0f / 255.0f););
#endif
            } else if (plain && n == 4u) {
#if defined(__aarch64__) || defined(__ARM_NEON)
                RSX_FETCH_LOOP_BODY(
                    (refs[i].vertex_id + refs[i].base_index) & 0x000FFFFFu,
                    u32 px; memcpy(&px, src, 4);
                    const uint8x8_t b8 = vreinterpret_u8_u32(vdup_n_u32(px));
                    const uint32x4_t u32v = vmovl_u16(vget_low_u16(vmovl_u8(b8)));
                    vst1q_f32(v, vmulq_n_f32(vcvtq_f32_u32(u32v), 1.0f / 255.0f));)
#else
                RSX_FETCH_LOOP_BODY(
                    (refs[i].vertex_id + refs[i].base_index) & 0x000FFFFFu,
                    v[0] = (float)src[0] * (1.0f / 255.0f); v[1] = (float)src[1] * (1.0f / 255.0f);
                    v[2] = (float)src[2] * (1.0f / 255.0f); v[3] = (float)src[3] * (1.0f / 255.0f);)
#endif
            } else {
                RSX_FETCH_LOOP(v[c] = (float)src[c] * (1.0f / 255.0f))
            }
            break;
        case RSX_VTX_TYPE_UINT8:
            RSX_FETCH_LOOP(v[c] = (float)src[c])
            break;
        case RSX_VTX_TYPE_SNORM16:
            if (seq_ok && n == 2u) {
#if defined(__aarch64__) || defined(__ARM_NEON)
                const float32x2_t tail = { 0.0f, 1.0f };
                RSX_FETCH_SEQ_LOOP(
                    u32 raw4; memcpy(&raw4, src, 4);
                    const int16x4_t h4 = vreinterpret_s16_u8(vrev16_u8(
                        vreinterpret_u8_u32(vdup_n_u32(raw4))));
                    const float32x4_t fv = vmulq_n_f32(vcvtq_f32_s32(vmovl_s16(h4)), 1.0f / 32767.0f);
                    vst1q_f32(v, vcombine_f32(vget_low_f32(fv), tail)););
#else
                RSX_FETCH_SEQ_LOOP(
                    v[0] = (float)(s16)((src[0] << 8) | src[1]) * (1.0f / 32767.0f);
                    v[1] = (float)(s16)((src[2] << 8) | src[3]) * (1.0f / 32767.0f);
                    v[2] = 0.0f; v[3] = 1.0f;);
#endif
            } else if (seq_ok && n == 3u) {
#if defined(__aarch64__) || defined(__ARM_NEON)
                RSX_FETCH_SEQ_LOOP(
                    u32 lo4; u16 hi2; memcpy(&lo4, src, 4); memcpy(&hi2, src + 4, 2);
                    const u64 raw8 = (u64)lo4 | ((u64)hi2 << 32);
                    const int16x4_t h4 = vreinterpret_s16_u8(vrev16_u8(
                        vreinterpret_u8_u64(vcreate_u64(raw8))));
                    const float32x4_t fv = vmulq_n_f32(vcvtq_f32_s32(vmovl_s16(h4)), 1.0f / 32767.0f);
                    vst1q_f32(v, vsetq_lane_f32(1.0f, fv, 3)););
#else
                RSX_FETCH_SEQ_LOOP(
                    v[0] = (float)(s16)((src[0] << 8) | src[1]) * (1.0f / 32767.0f);
                    v[1] = (float)(s16)((src[2] << 8) | src[3]) * (1.0f / 32767.0f);
                    v[2] = (float)(s16)((src[4] << 8) | src[5]) * (1.0f / 32767.0f);
                    v[3] = 1.0f;);
#endif
            } else if (seq_ok && n == 4u) {
#if defined(__aarch64__) || defined(__ARM_NEON)
                RSX_FETCH_SEQ_LOOP(
                    const int16x4_t h4 = vreinterpret_s16_u8(vrev16_u8(vld1_u8(src)));
                    vst1q_f32(v, vmulq_n_f32(vcvtq_f32_s32(vmovl_s16(h4)), 1.0f / 32767.0f)););
#else
                RSX_FETCH_SEQ_LOOP(
                    v[0] = (float)(s16)((src[0] << 8) | src[1]) * (1.0f / 32767.0f);
                    v[1] = (float)(s16)((src[2] << 8) | src[3]) * (1.0f / 32767.0f);
                    v[2] = (float)(s16)((src[4] << 8) | src[5]) * (1.0f / 32767.0f);
                    v[3] = (float)(s16)((src[6] << 8) | src[7]) * (1.0f / 32767.0f););
#endif
            } else {
                RSX_FETCH_LOOP(v[c] = (float)(s16)((src[c * 2] << 8) | src[c * 2 + 1]) * (1.0f / 32767.0f))
            }
            break;
        case RSX_VTX_TYPE_SINT16:
            RSX_FETCH_LOOP(v[c] = (float)(s16)((src[c * 2] << 8) | src[c * 2 + 1]))
            break;
        case RSX_VTX_TYPE_CMP32:
            if (seq_ok) {
                RSX_FETCH_SEQ_LOOP(rsx_compact_be_cmp32(src, v););
            } else if (plain) {
                RSX_FETCH_LOOP_BODY(
                    (refs[i].vertex_id + refs[i].base_index) & 0x000FFFFFu,
                    rsx_compact_be_cmp32(src, v);)
            } else {
                RSX_FETCH_LOOP_BODY(
                    rsx_vertex_element_index(refs[i].vertex_id, refs[i].base_index,
                                             fetch->desc.frequency, modulo),
                    rsx_compact_be_cmp32(src, v);)
            }
            break;
        default:
            for (u32 i = 0; i < count; i++)
                if (!rsx_vertex_fetch_attr_value(plan, attr, &refs[i],
                        (float*)(out_slot + (size_t)i * stride)))
                    return 0;
            break;
        }
    }
    return 1;
}
#undef RSX_FETCH_SEQ_LOOP
#undef RSX_FETCH_LOOP
#undef RSX_FETCH_LOOP_BODY

static u64 rsx_vertex_remap_hash(u64 value)
{
    value ^= value >> 33;
    value *= 0xff51afd7ed558ccdull;
    value ^= value >> 33;
    value *= 0xc4ceb9fe1a85ec53ull;
    value ^= value >> 33;
    return value;
}

int rsx_vertex_remap_build(
    rsx_vertex_remap* remap, rsx_vertex_ref* refs, u32 count,
    u32* unique_count)
{
    if (!remap || (!refs && count) || !unique_count)
        return 0;
    *unique_count = count;
    if (!count)
        return 1;

    if (count > remap->occurrence_capacity) {
        u32* occurrences = (u32*)realloc(
            remap->occurrence_to_unique, (size_t)count * sizeof(u32));
        if (!occurrences)
            return 0;
        remap->occurrence_to_unique = occurrences;
        remap->occurrence_capacity = count;
    }

    if (count > UINT_MAX / 2u)
        return 0;

    /* Fast path: when all refs share one base_index and span <= 131072 vertex
     * IDs, index a compact 8-byte (generation, value) table directly by
     * (vertex_id - min_v) instead of 64-bit hashing and linear probing. */
    const u32 base0 = refs[0].base_index;
    u32 min_v = refs[0].vertex_id, max_v = min_v;
    int same_base = 1;
    u32 scan_i = 1u;
#if defined(__aarch64__) || defined(__ARM_NEON)
    if (count >= 8u && sizeof(rsx_vertex_ref) == 8u &&
        offsetof(rsx_vertex_ref, vertex_id) == 0u &&
        offsetof(rsx_vertex_ref, base_index) == 4u) {
        const uint32x4_t vb0 = vdupq_n_u32(base0);
        uint32x4_t vmin = vdupq_n_u32(min_v);
        uint32x4_t vmax = vdupq_n_u32(max_v);
        uint32x4_t vdiff = vdupq_n_u32(0u);
        u32 i = 0u;
        for (; i + 4u <= count; i += 4u) {
            const uint32x4x2_t pair = vld2q_u32((const u32*)(const void*)&refs[i]);
            vmin = vminq_u32(vmin, pair.val[0]);
            vmax = vmaxq_u32(vmax, pair.val[0]);
            vdiff = vorrq_u32(vdiff, veorq_u32(pair.val[1], vb0));
        }
        if (vmaxvq_u32(vdiff) != 0u) {
            same_base = 0;
            scan_i = count;
        } else {
            min_v = vminvq_u32(vmin);
            max_v = vmaxvq_u32(vmax);
            scan_i = i;
        }
    }
#endif
    for (u32 i = scan_i; i < count; i++) {
        if (refs[i].base_index != base0) { same_base = 0; break; }
        const u32 v = refs[i].vertex_id;
        if (v < min_v) min_v = v;
        if (v > max_v) max_v = v;
    }
    const u64 direct_span = same_base ? (u64)(max_v - min_v) + 1u : 0u;
    /* Branchless dense contiguous fast path: when indexed refs span a compact
     * dense vertex range (direct_span <= 0.8 * count and <= 65536), map each
     * occurrence directly to (vertex_id - min_v) and emit sequential refs
     * {min_v + k, base0}. Avoids branch-mispredicted deduplication AND unlocks
     * the sequential linear loop in rsx_vertex_fetch_many across all attributes
     * (including high-poly GT6 Premium car meshes with >16k vertices). */
    if (same_base && direct_span <= 65536u && direct_span * 5u <= (u64)count * 4u) {
        u32* out_map = remap->occurrence_to_unique;
        u32 i = 0u;
#if defined(__aarch64__) || defined(__ARM_NEON)
        if (sizeof(rsx_vertex_ref) == 8u && offsetof(rsx_vertex_ref, vertex_id) == 0u) {
            const uint32x4_t vmin = vdupq_n_u32(min_v);
            for (; i + 4u <= count; i += 4u) {
                const uint32x4x2_t pair = vld2q_u32((const u32*)(const void*)&refs[i]);
                vst1q_u32(&out_map[i], vsubq_u32(pair.val[0], vmin));
            }
        }
#endif
        for (; i < count; i++)
            out_map[i] = refs[i].vertex_id - min_v;
        const u32 span32 = (u32)direct_span;
        u32 k = 0u;
#if defined(__aarch64__) || defined(__ARM_NEON)
        if (sizeof(rsx_vertex_ref) == 8u && offsetof(rsx_vertex_ref, vertex_id) == 0u &&
            offsetof(rsx_vertex_ref, base_index) == 4u) {
            static const uint32_t k_iota[4] = { 0u, 1u, 2u, 3u };
            uint32x4_t vid = vaddq_u32(vdupq_n_u32(min_v), vld1q_u32(k_iota));
            const uint32x4_t vstep = vdupq_n_u32(4u);
            const uint32x4_t vbase = vdupq_n_u32(base0);
            for (; k + 4u <= span32; k += 4u) {
                const uint32x4x2_t outp = {{ vid, vbase }};
                vst2q_u32((u32*)(void*)&refs[k], outp);
                vid = vaddq_u32(vid, vstep);
            }
        }
#endif
        for (; k < span32; k++) {
            refs[k].vertex_id = min_v + k;
            refs[k].base_index = base0;
        }
        *unique_count = span32;
        return 1;
    }
    if (same_base && direct_span <= 131072u) {
        u32 cap = 16u;
        while (cap < (u32)direct_span) cap *= 2u;
        if (cap > remap->direct_capacity) {
            rsx_vertex_remap_direct* ds = (rsx_vertex_remap_direct*)realloc(
                remap->direct_slots, (size_t)cap * sizeof(*ds));
            if (!ds) return 0;
            remap->direct_slots = ds;
            remap->direct_capacity = cap;
            memset(remap->direct_slots, 0, (size_t)cap * sizeof(*ds));
            remap->direct_generation = 1u;
        } else {
            remap->direct_generation++;
            if (!remap->direct_generation) {
                memset(remap->direct_slots, 0,
                       (size_t)remap->direct_capacity * sizeof(*remap->direct_slots));
                remap->direct_generation = 1u;
            }
        }
        u32 unique = 0;
        const u32 gen = remap->direct_generation;
        rsx_vertex_remap_direct* dslots = remap->direct_slots;
        u32* out_map = remap->occurrence_to_unique;
        for (u32 occurrence = 0; occurrence < count; occurrence++) {
            const rsx_vertex_ref ref = refs[occurrence];
            rsx_vertex_remap_direct* slot = &dslots[ref.vertex_id - min_v];
            if (slot->generation != gen) {
                slot->generation = gen;
                slot->value = unique;
                refs[unique] = ref;
                out_map[occurrence] = unique;
                unique++;
            } else {
                out_map[occurrence] = slot->value;
            }
        }
        *unique_count = unique;
        return 1;
    }

    u32 slot_capacity = 16u;
    const u32 required_slots = count * 2u;
    while (slot_capacity < required_slots) {
        if (slot_capacity > UINT_MAX / 2u)
            return 0;
        slot_capacity *= 2u;
    }
    if (slot_capacity > remap->slot_capacity) {
        rsx_vertex_remap_slot* slots = (rsx_vertex_remap_slot*)realloc(
            remap->slots, (size_t)slot_capacity * sizeof(*slots));
        if (!slots)
            return 0;
        remap->slots = slots;
        remap->slot_capacity = slot_capacity;
        memset(remap->slots, 0,
               (size_t)remap->slot_capacity * sizeof(*remap->slots));
        remap->generation = 1u;
    } else {
        remap->generation++;
        if (!remap->generation) {
            memset(remap->slots, 0,
                   (size_t)remap->slot_capacity * sizeof(*remap->slots));
            remap->generation = 1u;
        }
    }

    u32 unique = 0;
    const u32 gen = remap->generation;

    const u32 mask = remap->slot_capacity - 1u;
    for (u32 occurrence = 0; occurrence < count; occurrence++) {
        const rsx_vertex_ref ref = refs[occurrence];
        const u64 key = ((u64)ref.base_index << 32) | ref.vertex_id;
        u32 slot_index = (u32)rsx_vertex_remap_hash(key) & mask;
        for (;;) {
            rsx_vertex_remap_slot* slot = &remap->slots[slot_index];
            if (slot->generation != gen) {
                slot->key = key;
                slot->value = unique;
                slot->generation = gen;
                refs[unique] = ref;
                remap->occurrence_to_unique[occurrence] = unique;
                unique++;
                break;
            }
            if (slot->key == key) {
                remap->occurrence_to_unique[occurrence] = slot->value;
                break;
            }
            slot_index = (slot_index + 1u) & mask;
        }
    }
    *unique_count = unique;
    return 1;
}

u32 rsx_vertex_remap_index(
    const rsx_vertex_remap* remap, u32 occurrence)
{
    return remap && occurrence < remap->occurrence_capacity
        ? remap->occurrence_to_unique[occurrence] : occurrence;
}

void rsx_vertex_remap_destroy(rsx_vertex_remap* remap)
{
    if (!remap)
        return;
    free(remap->occurrence_to_unique);
    free(remap->slots);
    free(remap->direct_slots);
    memset(remap, 0, sizeof(*remap));
}

int rsx_vertex_topology_plan(
    u32 primitive, int refs_remapped, int* indexed)
{
    if (!indexed)
        return 0;
    switch (primitive) {
    case RSX_PRIMITIVE_TRIANGLES:
        *indexed = refs_remapped != 0;
        return 1;
    case RSX_PRIMITIVE_TRIANGLE_STRIP:
    case RSX_PRIMITIVE_TRIANGLE_FAN:
    case RSX_PRIMITIVE_QUADS:
        *indexed = 1;
        return 1;
    default:
        *indexed = 0;
        return 0;
    }
}
