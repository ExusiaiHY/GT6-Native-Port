/*
 * ps3recomp - border textures and wide swizzled texels (rsx_texture_layout)
 *
 *   cc -I include -I libs/video -o /tmp/t libs/video/tests/test_texture_border.c \
 *      libs/video/rsx_texture_layout.c && /tmp/t
 *
 * A texture whose SET_TEXTURE_FORMAT bit 3 is clear (BORDER_TEXTURE) stores a
 * ring of border texels: a swizzled one at next_pow2(w + 8) x next_pow2(h + 8)
 * with the image at (4, 4), a linear one with one texel more each side. A
 * swizzled texel wider than 4 bytes is stored as 32-bit words, each swizzled as
 * a texel of an image that many times as wide. Behaviour reference: RPCS3
 * Emu/RSX/Common/TextureUtils.cpp (read only, nothing copied). The expected
 * positions here come from a bit-by-bit Morton interleave written out in this
 * file, not from rsx_swizzle_offset.
 */
#include "rsx_texture_layout.h"

#include <stdio.h>
#include <string.h>

static int g_fail = 0;

#define CHECK_EQ(got, want)                                                \
    do { unsigned long long _g = (unsigned long long)(got),                \
                            _w = (unsigned long long)(want);               \
         if (_g != _w) { printf("FAIL %s:%d  %s = %llu, want %llu\n",      \
                                __FILE__, __LINE__, #got, _g, _w);         \
                         g_fail++; } } while (0)

#define FMT_A8R8G8B8 0x85u
#define FMT_DXT1     0x86u
#define FMT_W16      0x9Au   /* W16_Z16_Y16_X16_FLOAT */
#define LN           0x20u

/* Morton index of (x, y) in a 2^lw x 2^lh image: x bit, y bit, ... while both
 * have bits, then the rest of the longer axis. */
static unsigned morton(unsigned x, unsigned y, unsigned lw, unsigned lh)
{
    unsigned off = 0, bit = 0, i;
    for (i = 0; i < lw || i < lh; i++) {
        if (i < lw && i < lh) {
            off |= ((x >> i) & 1u) << bit++;
            off |= ((y >> i) & 1u) << bit++;
        } else if (i < lw) {
            off |= ((x >> i) & 1u) << bit++;
        } else {
            off |= ((y >> i) & 1u) << bit++;
        }
    }
    return off;
}

static void put_be16(unsigned char* p, unsigned v) { p[0] = (unsigned char)(v >> 8); p[1] = (unsigned char)v; }
static unsigned get_le16(const unsigned char* p) { return (unsigned)p[0] | ((unsigned)p[1] << 8); }

static void test_layout_sizes(void)
{
    rsx_tex_layout tl;
    /* GT6's ambient cube: 8x8 FP16, swizzled, border texels. */
    rsx_texture_layout(FMT_W16 | RSX_TEX_LAYOUT_BORDER, 8, 8, &tl);
    CHECK_EQ(tl.border, 4);
    CHECK_EQ(tl.src_w, 16);
    CHECK_EQ(tl.src_h, 16);
    CHECK_EQ(tl.swizzled, 1);
    CHECK_EQ(tl.rows, 8);
    CHECK_EQ(tl.face_bytes, 16 * 16 * 8);
    CHECK_EQ(rsx_texture_cube_face_stride(FMT_W16 | RSX_TEX_LAYOUT_BORDER, 8, 8, 1, 0) * 6u, 0x3000);
    /* Without the flag, as before. */
    rsx_texture_layout(FMT_W16, 8, 8, &tl);
    CHECK_EQ(tl.border, 0);
    CHECK_EQ(tl.face_bytes, 8 * 8 * 8);
    CHECK_EQ(rsx_texture_cube_face_stride(FMT_W16, 8, 8, 1, 0) * 6u, 0xC00);
    /* A non-power-of-two image with a border is still swizzled (padded to
     * powers of two): 6x3 -> 16x16. */
    rsx_texture_layout(FMT_A8R8G8B8 | RSX_TEX_LAYOUT_BORDER, 6, 3, &tl);
    CHECK_EQ(tl.swizzled, 1);
    CHECK_EQ(tl.src_w, 16);
    CHECK_EQ(tl.src_h, 16);
    /* Linear: one texel each side, rows at the pitch. */
    rsx_texture_layout_pitched(FMT_A8R8G8B8 | LN | RSX_TEX_LAYOUT_BORDER, 4, 4, 64, &tl);
    CHECK_EQ(tl.border, 1);
    CHECK_EQ(tl.row_bytes, 64);
    CHECK_EQ(tl.face_bytes, 64 * 6);
    rsx_texture_layout(FMT_A8R8G8B8 | LN | RSX_TEX_LAYOUT_BORDER, 4, 4, &tl);
    CHECK_EQ(tl.row_bytes, 6 * 4);
    /* Compressed formats have no border. */
    rsx_texture_layout(FMT_DXT1 | RSX_TEX_LAYOUT_BORDER, 8, 8, &tl);
    CHECK_EQ(tl.border, 0);
    CHECK_EQ(tl.face_bytes, 2 * 2 * 8);
    /* Every level of a chain is padded: 8x8 and 4x4 levels both 16x16. */
    rsx_tex_level lv[RSX_MAX_TEXTURE_LEVELS];
    unsigned n = rsx_texture_mip_chain(FMT_W16 | RSX_TEX_LAYOUT_BORDER, 8, 8, 2, 0, lv);
    CHECK_EQ(n, 2);
    CHECK_EQ(lv[1].offset, 2048);
    CHECK_EQ(lv[1].tl.face_bytes, 2048);
}

/* An 8x8 FP16 face with a border: texel (x, y) of the image holds halves
 * (x, y, 7, 9) as raw bits; its two 32-bit words sit at the Morton index of
 * ((x + 4) * 2 + j, y + 4) in a 32 x 16 grid of words. The ring and the
 * padding hold 0xFFFF (a NaN): none of it may reach the image. */
static void test_decode_border_fp16(void)
{
    static unsigned char src[16 * 16 * 8];
    memset(src, 0xFF, sizeof src);
    for (unsigned y = 0; y < 8; y++)
        for (unsigned x = 0; x < 8; x++)
            for (unsigned j = 0; j < 2; j++) {
                unsigned char* w = src + morton((x + 4) * 2 + j, y + 4, 5, 4) * 4u;
                put_be16(w, j ? 7u : x);
                put_be16(w + 2, j ? 9u : y);
            }
    rsx_tex_layout tl;
    rsx_texture_layout(FMT_W16 | RSX_TEX_LAYOUT_BORDER, 8, 8, &tl);
    unsigned char dst[8 * 8 * 8];
    memset(dst, 0, sizeof dst);
    rsx_texture_decode(dst, tl.dst_row_bytes, src, 8, 8, &tl, 0);
    int bad = 0;
    for (unsigned y = 0; y < 8; y++)
        for (unsigned x = 0; x < 8; x++) {
            const unsigned char* t = dst + (y * 8 + x) * 8;
            if (get_le16(t) != x || get_le16(t + 2) != y || get_le16(t + 4) != 7 ||
                get_le16(t + 6) != 9) bad++;
        }
    CHECK_EQ(bad, 0);
}

/* No border, 2x2 FP16: words are swizzled in a 4 x 2 grid, so texel (1, 0)
 * is words 4 and 5 and texel (0, 1) words 2 and 3. */
static void test_decode_wide_swizzle(void)
{
    unsigned char src[2 * 2 * 8];
    for (unsigned i = 0; i < 8; i++) {   /* word i: halves (i, 100 + i) */
        put_be16(src + i * 4, i);
        put_be16(src + i * 4 + 2, 100 + i);
    }
    rsx_tex_layout tl;
    rsx_texture_layout(FMT_W16, 2, 2, &tl);
    unsigned char dst[2 * 2 * 8];
    rsx_texture_decode(dst, tl.dst_row_bytes, src, 2, 2, &tl, 0);
    const unsigned want_first_word[4] = { 0, 4, 2, 6 };   /* (0,0) (1,0) (0,1) (1,1) */
    for (unsigned t = 0; t < 4; t++) {
        CHECK_EQ(get_le16(dst + t * 8), want_first_word[t]);
        CHECK_EQ(get_le16(dst + t * 8 + 4), want_first_word[t] + 1);
    }
}

/* Linear A8R8G8B8 with a border: the image starts one row and one texel in. */
static void test_decode_linear_border(void)
{
    unsigned char src[6 * 64];
    memset(src, 0xEE, sizeof src);
    for (unsigned y = 0; y < 4; y++)
        for (unsigned x = 0; x < 4; x++) {
            unsigned char* p = src + (y + 1) * 64 + (x + 1) * 4;
            p[0] = 0xFF; p[1] = (unsigned char)x; p[2] = (unsigned char)y; p[3] = 0x55;   /* A,R,G,B */
        }
    rsx_tex_layout tl;
    rsx_texture_layout_pitched(FMT_A8R8G8B8 | LN | RSX_TEX_LAYOUT_BORDER, 4, 4, 64, &tl);
    unsigned char dst[4 * 4 * 4];
    rsx_texture_decode(dst, tl.dst_row_bytes, src, 4, 4, &tl, 0);
    int bad = 0;
    for (unsigned y = 0; y < 4; y++)
        for (unsigned x = 0; x < 4; x++) {
            const unsigned char* t = dst + (y * 4 + x) * 4;   /* R,G,B,A */
            if (t[0] != x || t[1] != y || t[2] != 0x55 || t[3] != 0xFF) bad++;
        }
    CHECK_EQ(bad, 0);
}

/* A swizzled A8R8G8B8 border texture: texel (x, y) at Morton (x + 4, y + 4)
 * of a 16x16 image. */
static void test_decode_argb_border(void)
{
    static unsigned char src[16 * 16 * 4];
    memset(src, 0xEE, sizeof src);
    for (unsigned y = 0; y < 8; y++)
        for (unsigned x = 0; x < 8; x++) {
            unsigned char* p = src + morton(x + 4, y + 4, 4, 4) * 4u;
            p[0] = 0xFF; p[1] = (unsigned char)x; p[2] = (unsigned char)y; p[3] = 0x33;
        }
    rsx_tex_layout tl;
    rsx_texture_layout(FMT_A8R8G8B8 | RSX_TEX_LAYOUT_BORDER, 8, 8, &tl);
    unsigned char dst[8 * 8 * 4];
    rsx_texture_decode(dst, tl.dst_row_bytes, src, 8, 8, &tl, 0);
    int bad = 0;
    for (unsigned y = 0; y < 8; y++)
        for (unsigned x = 0; x < 8; x++) {
            const unsigned char* t = dst + (y * 8 + x) * 4;
            if (t[0] != x || t[1] != y || t[2] != 0x33 || t[3] != 0xFF) bad++;
        }
    CHECK_EQ(bad, 0);
}

/* Without the flag a 4-byte swizzled texture decodes as it always did. */
static void test_decode_argb_plain(void)
{
    unsigned char src[4 * 4 * 4];
    for (unsigned y = 0; y < 4; y++)
        for (unsigned x = 0; x < 4; x++) {
            unsigned char* p = src + morton(x, y, 2, 2) * 4u;
            p[0] = 0xFF; p[1] = (unsigned char)x; p[2] = (unsigned char)y; p[3] = 0x11;
        }
    rsx_tex_layout tl;
    rsx_texture_layout(FMT_A8R8G8B8, 4, 4, &tl);
    unsigned char dst[4 * 4 * 4];
    rsx_texture_decode(dst, tl.dst_row_bytes, src, 4, 4, &tl, 0);
    int bad = 0;
    for (unsigned y = 0; y < 4; y++)
        for (unsigned x = 0; x < 4; x++) {
            const unsigned char* t = dst + (y * 4 + x) * 4;
            if (t[0] != x || t[1] != y || t[2] != 0x11 || t[3] != 0xFF) bad++;
        }
    CHECK_EQ(bad, 0);
}

/* Wide texels in a non-square image: a 4x2 FP16 image is a grid of 8x2 words
 * (word (x * 2 + j, y)), not a transpose of the texel order. */
static void test_decode_wide_nonsquare(void)
{
    unsigned char src[4 * 2 * 8];
    for (unsigned i = 0; i < 16; i++) { put_be16(src + i * 4, i); put_be16(src + i * 4 + 2, 200 + i); }
    rsx_tex_layout tl;
    rsx_texture_layout(FMT_W16, 4, 2, &tl);
    unsigned char dst[4 * 2 * 8];
    rsx_texture_decode(dst, tl.dst_row_bytes, src, 4, 2, &tl, 0);
    int bad = 0;
    for (unsigned y = 0; y < 2; y++)
        for (unsigned x = 0; x < 4; x++)
            for (unsigned j = 0; j < 2; j++)
                if (get_le16(dst + (y * 4 + x) * 8 + j * 4) != morton(x * 2 + j, y, 3, 1)) bad++;
    CHECK_EQ(bad, 0);
}

/* W32_Z32_Y32_X32_FLOAT (16 bytes, four words): a 2x2 image is a grid of 8x2
 * words, texel (x, y)'s word j at word (x * 4 + j, y). Each 32-bit component
 * comes out little-endian. */
#define FMT_W32 0x9Bu
static unsigned get_le32(const unsigned char* p) { return (unsigned)p[0] | ((unsigned)p[1] << 8) | ((unsigned)p[2] << 16) | ((unsigned)p[3] << 24); }
static void test_decode_fp32_swizzle(void)
{
    unsigned char src[2 * 2 * 16];
    for (unsigned i = 0; i < 16; i++) {   /* word i holds i, big-endian */
        src[i * 4] = 0; src[i * 4 + 1] = 0; src[i * 4 + 2] = 0; src[i * 4 + 3] = (unsigned char)i;
    }
    rsx_tex_layout tl;
    rsx_texture_layout(FMT_W32, 2, 2, &tl);
    unsigned char dst[2 * 2 * 16];
    rsx_texture_decode(dst, tl.dst_row_bytes, src, 2, 2, &tl, 0);
    int bad = 0;
    for (unsigned y = 0; y < 2; y++)
        for (unsigned x = 0; x < 2; x++)
            for (unsigned j = 0; j < 4; j++)
                if (get_le32(dst + (y * 2 + x) * 16 + j * 4) != morton(x * 4 + j, y, 3, 1)) bad++;
    CHECK_EQ(bad, 0);
}

/* Level 1 of a swizzled FP16 border chain: a 4x4 image in its own 16x16 face
 * at offset 2048, at (4, 4). */
static void test_decode_border_mip1(void)
{
    static unsigned char src[2 * 16 * 16 * 8];
    memset(src, 0xFF, sizeof src);
    unsigned char* l1 = src + 2048;
    for (unsigned y = 0; y < 4; y++)
        for (unsigned x = 0; x < 4; x++)
            for (unsigned j = 0; j < 2; j++) {
                unsigned char* w = l1 + morton((x + 4) * 2 + j, y + 4, 5, 4) * 4u;
                put_be16(w, j ? 3u : x); put_be16(w + 2, j ? 5u : y);
            }
    rsx_tex_level lv[RSX_MAX_TEXTURE_LEVELS];
    CHECK_EQ(rsx_texture_mip_chain(FMT_W16 | RSX_TEX_LAYOUT_BORDER, 8, 8, 2, 0, lv), 2);
    unsigned char dst[4 * 4 * 8];
    rsx_texture_decode(dst, lv[1].tl.dst_row_bytes, src + lv[1].offset, 4, 4, &lv[1].tl, 0);
    int bad = 0;
    for (unsigned y = 0; y < 4; y++)
        for (unsigned x = 0; x < 4; x++) {
            const unsigned char* t = dst + (y * 4 + x) * 8;
            if (get_le16(t) != x || get_le16(t + 2) != y || get_le16(t + 4) != 3 || get_le16(t + 6) != 5) bad++;
        }
    CHECK_EQ(bad, 0);
}

/* A linear border chain keeps the pitch at every level, h + 2 rows each, and a
 * cube's faces are not 128-byte aligned: 8x8 A8R8G8B8 at pitch 44 is
 * 44 * 10 + 44 * 6 = 704 bytes a face. Level 1's image starts a row and a
 * texel in. */
static void test_linear_border_chain(void)
{
    rsx_tex_level lv[RSX_MAX_TEXTURE_LEVELS];
    const unsigned fmt = FMT_A8R8G8B8 | LN | RSX_TEX_LAYOUT_BORDER;
    CHECK_EQ(rsx_texture_mip_chain(fmt, 8, 8, 2, 44, lv), 2);
    CHECK_EQ(lv[1].offset, 440);
    CHECK_EQ(lv[1].tl.row_bytes, 44);
    CHECK_EQ(lv[1].tl.face_bytes, 44 * 6);
    CHECK_EQ(rsx_texture_cube_face_stride(fmt, 8, 8, 2, 44), 704);
    /* Without the border the old rules stand: level 1 packed, faces aligned. */
    CHECK_EQ(rsx_texture_cube_face_stride(FMT_A8R8G8B8 | LN, 8, 8, 2, 44), (352 + 64 + 127) & ~127u);
    static unsigned char src[704];
    memset(src, 0xEE, sizeof src);
    for (unsigned y = 0; y < 4; y++)
        for (unsigned x = 0; x < 4; x++) {
            unsigned char* p = src + 440 + (y + 1) * 44 + (x + 1) * 4;
            p[0] = 0xFF; p[1] = (unsigned char)x; p[2] = (unsigned char)y; p[3] = 0x77;
        }
    unsigned char dst[4 * 4 * 4];
    rsx_texture_decode(dst, lv[1].tl.dst_row_bytes, src + lv[1].offset, 4, 4, &lv[1].tl, 0);
    int bad = 0;
    for (unsigned y = 0; y < 4; y++)
        for (unsigned x = 0; x < 4; x++) {
            const unsigned char* t = dst + (y * 4 + x) * 4;
            if (t[0] != x || t[1] != y || t[2] != 0x77 || t[3] != 0xFF) bad++;
        }
    CHECK_EQ(bad, 0);
}

int main(void)
{
    test_layout_sizes();
    test_decode_border_fp16();
    test_decode_wide_swizzle();
    test_decode_linear_border();
    test_decode_argb_border();
    test_decode_argb_plain();
    test_decode_wide_nonsquare();
    test_decode_fp32_swizzle();
    test_decode_border_mip1();
    test_linear_border_chain();
    if (g_fail) { printf("%d check(s) failed\n", g_fail); return 1; }
    printf("test_texture_border: all checks passed\n");
    return 0;
}
