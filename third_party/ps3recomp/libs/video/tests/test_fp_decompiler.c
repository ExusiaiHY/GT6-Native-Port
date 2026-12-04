/*
 * Standalone unit test for the RSX fragment-program decompiler.
 *
 * Build (no D3D12 dependency), from this directory:
 *   cc -std=c11 -Wall -Wextra -I../../../include \
 *       test_fp_decompiler.c ../rsx_fp_decompiler.c -o test_fp
 *
 * Exercises the decode path (word swap, source swizzle/type, opcode -> HLSL,
 * dest mask, inline constants) by hand-assembling tiny programs and checking
 * the generated HLSL contains the expected expressions, then the colour
 * export selection: which register file the fragment colour comes out of, and
 * how many SV_TARGETs a program that writes more than one export gets.
 */

#define _POSIX_C_SOURCE 200809L   /* setenv */
#include "../rsx_fp_decompiler.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_pass = 0, g_fail = 0;

/* Store host word H into guest bytes so that rsx_fp_read_word(p) == H.
 * rsx_fp_read_word does be32-load then 16-bit half-swap, so we invert: the
 * guest stores big-endian of swap16(H). */
static void put_word(u8* p, u32 h)
{
    u32 be = (h << 16) | (h >> 16);
    p[0] = (u8)(be >> 24); p[1] = (u8)(be >> 16);
    p[2] = (u8)(be >> 8);  p[3] = (u8)(be);
}

static void put_float(u8* p, float f)
{
    u32 h; memcpy(&h, &f, 4);
    put_word(p, h);
}

static void check(const char* test, const char* hlsl, const char* needle)
{
    if (strstr(hlsl, needle)) {
        printf("[PASS] %s -- found \"%s\"\n", test, needle);
        g_pass++;
    } else {
        printf("[FAIL] %s -- missing \"%s\"\nHLSL:\n%s\n", test, needle, hlsl);
        g_fail++;
    }
}

static void check_absent(const char* test, const char* hlsl, const char* needle)
{
    if (!strstr(hlsl, needle)) {
        printf("[PASS] %s -- no \"%s\"\n", test, needle);
        g_pass++;
    } else {
        printf("[FAIL] %s -- unexpected \"%s\"\nHLSL:\n%s\n", test, needle, hlsl);
        g_fail++;
    }
}

static void check_true(const char* test, int cond)
{
    if (cond) { printf("[PASS] %s\n", test); g_pass++; }
    else      { printf("[FAIL] %s\n", test); g_fail++; }
}

/* OPDEST/SRC bit helpers (mirror the decoder's macros). */
#define OPC(x)      ((u32)(x) << 24)
#define OUTMASK_ALL (0xFu << 9)
#define END         (1u << 0)
#define OUTREG(i)   ((u32)(i) << 1)
#define OUTHALF     (1u << 7)
#define INSRC(x)    ((u32)(x) << 13)
#define TEXU(x)     ((u32)(x) << 17)
#define SWZ_IDENT   ((0u<<9)|(1u<<11)|(2u<<13)|(3u<<15))
#define T_TEMP      0u
#define T_INPUT     1u
#define T_CONST     2u
#define REG(i)      ((u32)(i) << 2)
/* The execution condition, exec_if lt/eq/gt at [18:20] with its swizzle at
 * [21:28]. All three bits set is unconditional; an all-zero source word is
 * "never", which suppresses the write -- so every instruction below carries
 * this, as a real program's does. */
#define EXEC_ALWAYS ((7u << 18) | (0u << 21) | (1u << 23) | (2u << 25) | (3u << 27))

/* SHADER_CONTROL: 0x40 exports fp32 (colour from r0/r2/r3/r4), clear exports
 * fp16 (colour from h0/h4/h6/h8). */
#define CTRL_32BIT  0x40u
#define CTRL_16BIT  0x00u

int main(void)
{
    char hlsl[16384];

    /* RSX_FP_DEBUG=<hash>:<n>:<reg>: the named register, captured after the
     * program's n-th instruction, becomes colour target 0 with alpha 1 --
     * in that program only. The variable is read once, on the first
     * decompile, so this runs first. */
    {
        u8 prog[32];
        u32 mask_xy = (1u<<9)|(1u<<10);
        put_word(prog + 0, OPC(0x02) | mask_xy | OUTREG(1));          /* MUL r1.xy, r0, r0 */
        put_word(prog + 4, T_TEMP | REG(0) | SWZ_IDENT | EXEC_ALWAYS);
        put_word(prog + 8, T_TEMP | REG(0) | SWZ_IDENT);
        put_word(prog + 12, 0);
        put_word(prog + 16, OPC(0x01) | OUTMASK_ALL | INSRC(1) | END); /* MOV r0, COL0 */
        put_word(prog + 20, T_INPUT | SWZ_IDENT | EXEC_ALWAYS);
        put_word(prog + 24, 0);
        put_word(prog + 28, 0);
        char spec[64];
        snprintf(spec, sizeof spec, "%llx:1:r1.xyyy", (unsigned long long)
                 rsx_fp_structural_hash(prog, sizeof prog, 1469598103934665603ull));
        setenv("RSX_FP_DEBUG", spec, 1);
        rsx_fp_decompile(prog, sizeof(prog), CTRL_32BIT, hlsl, sizeof(hlsl));
        check("fp_debug_capture", hlsl,
              "r[1].xy = _v.xy; }\n"
              "    _rsx_dbg = (float4)((r[1]).xyyy);\n"
              "    { float4 _v = (float4)((saturate(input.col0)).xyzw);");
        check("fp_debug_export", hlsl, "_d.w = 1.0; r[0] = _d; h[0] = _d; }\n"
                                       "    float4 _o = r[0];");
        u8 other[16];
        memcpy(other, prog + 16, sizeof other);
        rsx_fp_decompile(other, sizeof(other), CTRL_32BIT, hlsl, sizeof(hlsl));
        check_absent("fp_debug_other_program", hlsl, "_rsx_dbg");
        unsetenv("RSX_FP_DEBUG");
    }

    /* Test 1: MOV r0, COL0  (write all, END). */
    {
        u8 prog[16];
        put_word(prog + 0, OPC(0x01) | OUTMASK_ALL | INSRC(1) | END); /* MOV, COL0 */
        put_word(prog + 4, T_INPUT | SWZ_IDENT | EXEC_ALWAYS);        /* src0 = INPUT */
        put_word(prog + 8, 0);
        put_word(prog + 12, 0);
        int n = rsx_fp_decompile(prog, sizeof(prog), CTRL_32BIT, hlsl, sizeof(hlsl));
        printf("-- test1 MOV: %d instr\n", n);
        check("mov_dest",   hlsl, "r[0].xyzw =");
        check("mov_input",  hlsl, "input.col0");
        check("mov_entry",  hlsl, "float4 main(PSInput input) : SV_TARGET {");
        check("mov_return", hlsl, "    float4 _o = r[0];\n"
                                  "    return (_o == _o) ? _o : (float4)0;\n}\n");
    }

    /* Test 2: MUL r1.xy, r0, r0  (partial write mask). */
    {
        u8 prog[16];
        u32 mask_xy = (1u<<9)|(1u<<10);
        put_word(prog + 0, OPC(0x02) | mask_xy | OUTREG(1) | END); /* MUL, dest r1 */
        put_word(prog + 4, T_TEMP | REG(0) | SWZ_IDENT | EXEC_ALWAYS);
        put_word(prog + 8, T_TEMP | REG(0) | SWZ_IDENT);
        put_word(prog + 12, 0);
        rsx_fp_decompile(prog, sizeof(prog), CTRL_32BIT, hlsl, sizeof(hlsl));
        check("mul_mask", hlsl, "r[1].xy =");
        check("mul_expr", hlsl, "(r[0]).xyzw) * ((r[0]).xyzw)");
    }

    /* Test 3: MAD r0, r0, CONST, r0 with inline constant + saturate. */
    {
        u8 prog[32];
        put_word(prog + 0, OPC(0x04) | OUTMASK_ALL | (1u<<31) | END); /* MAD + SAT */
        put_word(prog + 4, T_TEMP  | REG(0) | SWZ_IDENT | EXEC_ALWAYS);
        put_word(prog + 8, T_CONST | SWZ_IDENT);                      /* src1 CONST */
        put_word(prog + 12, T_TEMP | REG(0) | SWZ_IDENT);
        put_float(prog + 16, 0.5f);  /* inline constant float4 */
        put_float(prog + 20, 0.25f);
        put_float(prog + 24, 0.0f);
        put_float(prog + 28, 1.0f);
        int n = rsx_fp_decompile(prog, sizeof(prog), CTRL_32BIT, hlsl, sizeof(hlsl));
        printf("-- test3 MAD: %d instr\n", n);
        check("mad_sat",   hlsl, "saturate(");
        check("mad_const", hlsl, "float4(0.5,0.25,0,1)");

        /* ...and the buffered variant, which hoists that constant into b1. */
        u32 nk = 0;
        rsx_fp_decompile_buffered_ex(prog, sizeof(prog), CTRL_32BIT, 0,
                                     hlsl, sizeof(hlsl), &nk);
        check_true("mad_buffered_count", nk == 1);
        check("mad_buffered", hlsl, "fp_constants[0]");
    }

    /* Test 4: TEX r0, TC0 from texture unit 3. */
    {
        u8 prog[16];
        put_word(prog + 0, OPC(0x17) | OUTMASK_ALL | INSRC(4) | TEXU(3) | END); /* TEX */
        put_word(prog + 4, T_INPUT | SWZ_IDENT | EXEC_ALWAYS);
        put_word(prog + 8, 0);
        put_word(prog + 12, 0);
        rsx_fp_decompile(prog, sizeof(prog), CTRL_32BIT, hlsl, sizeof(hlsl));
        check("tex_sample", hlsl, "rsx_tex[3].Sample(rsx_samp[3]");
        check("tex_coord",  hlsl, "input.tc0");
    }

    /* TEXBEM / TXPBEM (0x33 / 0x34): the bump-environment transform of the
     * coordinate, x2d = src0.xyxy + src1.xxxx * src2.xzxz + src1.yyyy *
     * src2.ywyw, then an ordinary TEX / TXP with it (RPCS3's
     * FragmentProgramDecompiler, behaviour only). Gran Turismo 6's scene
     * shaders fetch through TEXBEM; unhandled, the fetch wrote nothing, and
     * with gamma on the unit the whole program was refused and its draws
     * dropped. TXD (0x19) is a gradient fetch, src1 and src2 being d/dx and
     * d/dy. */
    {
        u8 prog[16];
        put_word(prog + 0, OPC(0x33) | OUTMASK_ALL | INSRC(4) | TEXU(2) | END); /* TEXBEM r0, TC0, r1, r2 */
        put_word(prog + 4, T_INPUT | SWZ_IDENT | EXEC_ALWAYS);
        put_word(prog + 8, T_TEMP | REG(1) | SWZ_IDENT);
        put_word(prog + 12, T_TEMP | REG(2) | SWZ_IDENT);
        check_true("texbem_ok", rsx_fp_decompile(prog, sizeof prog, CTRL_32BIT, hlsl, sizeof hlsl) > 0);
        check("texbem_x2d", hlsl, "float4 _rsx_x2d1 = ((input.tc0).xyzw).xyxy + ((r[1]).xyzw).xxxx * "
                                  "((r[2]).xyzw).xzxz + ((r[1]).xyzw).yyyy * ((r[2]).xyzw).ywyw;");
        check("texbem_sample", hlsl, "rsx_tex[2].Sample(rsx_samp[2], (_rsx_x2d1).xy)");
        check_absent("texbem_not_todo", hlsl, "unhandled FP opcode");

        put_word(prog + 0, OPC(0x34) | OUTMASK_ALL | INSRC(4) | TEXU(2) | END); /* TXPBEM */
        rsx_fp_decompile(prog, sizeof prog, CTRL_32BIT, hlsl, sizeof hlsl);
        check("txpbem_sample", hlsl, "rsx_tex[2].Sample(rsx_samp[2], (_rsx_x2d1).xy / (_rsx_x2d1).w)");

        /* Gamma on the unit: the fetch is decoded, not refused. */
        u8 gamma[16] = {0}; gamma[2] = 0x7;
        u32 nk = 0;
        put_word(prog + 0, OPC(0x33) | OUTMASK_ALL | INSRC(4) | TEXU(2) | END);
        check_true("texbem_gamma_ok", rsx_fp_decompile_buffered_shadow_color_expand_ex(
            prog, sizeof prog, CTRL_32BIT, 0, NULL, gamma, NULL, hlsl, sizeof hlsl, &nk) > 0);
        check("texbem_gamma", hlsl, "_rsx_gamma_input(rsx_tex[2].Sample(rsx_samp[2], (_rsx_x2d1).xy), 7u)");

        /* A biased unit: the fetch is re-centred like a TEX. */
        u8 expand[16] = {0}; expand[2] = 0x7;
        rsx_fp_decompile_buffered_shadow_color_expand_ex(prog, sizeof prog, CTRL_32BIT, 0, NULL, NULL,
                                                         expand, hlsl, sizeof hlsl, &nk);
        check("texbem_expand", hlsl, "_rsx_expand_input(rsx_tex[2].Sample(rsx_samp[2], (_rsx_x2d1).xy), 7u, false)");
        /* ...and the program defines the helper it calls (D91): the unit scans
         * missed TEXBEM, TXPBEM and TXD, so a program whose only re-centred
         * or _bx2 fetch was one of them called an undeclared function, failed
         * to compile and had every draw dropped (14 programs a run in Gran
         * Turismo 6). */
        check_true("texbem_expand_units", rsx_fp_texture_expand_units(prog, sizeof prog, expand) == 4u);
        check("texbem_expand_helper", hlsl, "float4 _rsx_expand_input(float4 v, uint mask, bool bx2)");
        put_word(prog + 0, OPC(0x33) | OUTMASK_ALL | INSRC(4) | TEXU(2) | (1u << 21) | END); /* TEXBEM_bx2 */
        check_true("texbem_bx2_units", rsx_fp_texture_bx2_units(prog, sizeof prog) == 4u);
        rsx_fp_decompile(prog, sizeof prog, CTRL_32BIT, hlsl, sizeof hlsl);
        check("texbem_bx2_call",   hlsl, "_rsx_expand_input(rsx_tex[2].Sample(rsx_samp[2], (_rsx_x2d1).xy), 15u, true)");
        check("texbem_bx2_helper", hlsl, "float4 _rsx_expand_input(float4 v, uint mask, bool bx2)");
        put_word(prog + 0, OPC(0x34) | OUTMASK_ALL | INSRC(4) | TEXU(2) | (1u << 21) | END); /* TXPBEM_bx2 */
        check_true("txpbem_bx2_units", rsx_fp_texture_bx2_units(prog, sizeof prog) == 4u);
        put_word(prog + 0, OPC(0x19) | OUTMASK_ALL | INSRC(4) | TEXU(1) | (1u << 21) | END); /* TXD_bx2 */
        check_true("txd_bx2_units", rsx_fp_texture_bx2_units(prog, sizeof prog) == 2u);
        rsx_fp_decompile(prog, sizeof prog, CTRL_32BIT, hlsl, sizeof hlsl);
        check("txd_bx2_helper", hlsl, "float4 _rsx_expand_input(float4 v, uint mask, bool bx2)");
        u8 expand1[16] = {0}; expand1[1] = 0x3;
        put_word(prog + 0, OPC(0x19) | OUTMASK_ALL | INSRC(4) | TEXU(1) | END);
        check_true("txd_expand_units", rsx_fp_texture_expand_units(prog, sizeof prog, expand1) == 2u);

        put_word(prog + 0, OPC(0x19) | OUTMASK_ALL | INSRC(4) | TEXU(1) | END); /* TXD r0, TC0, r1, r2 */
        check_true("txd_ok", rsx_fp_decompile(prog, sizeof prog, CTRL_32BIT, hlsl, sizeof hlsl) > 0);
        check("txd_sample", hlsl, "rsx_tex[1].SampleGrad(rsx_samp[1], ((input.tc0).xyzw).xy, "
                                  "((r[1]).xyzw).xy, ((r[2]).xyzw).xy)");
    }

    /* Test 5: negate + abs on a source (MOV r0, -|r1|). */
    {
        u8 prog[16];
        put_word(prog + 0, OPC(0x01) | OUTMASK_ALL | END);
        put_word(prog + 4, T_TEMP | REG(1) | SWZ_IDENT | (1u<<17) | (1u<<29)
                           | EXEC_ALWAYS); /* neg+abs */
        put_word(prog + 8, 0);
        put_word(prog + 12, 0);
        rsx_fp_decompile(prog, sizeof(prog), CTRL_32BIT, hlsl, sizeof(hlsl));
        check("neg_abs", hlsl, "-(abs((r[1]).xyzw))");
    }

    /* Test 6: the export register file follows SHADER_CONTROL, not whichever
     * temp was written. A program writing h0 exports h0 with 16-bit exports
     * and r0 with 32-bit ones. */
    {
        u8 prog[16];
        put_word(prog + 0, OPC(0x01) | OUTMASK_ALL | INSRC(1) | OUTHALF | END);
        put_word(prog + 4, T_INPUT | SWZ_IDENT | EXEC_ALWAYS);
        put_word(prog + 8, 0);
        put_word(prog + 12, 0);
        rsx_fp_decompile(prog, sizeof(prog), CTRL_16BIT, hlsl, sizeof(hlsl));
        check("h0_16bit", hlsl, "float4 _o = h[0];");
        rsx_fp_decompile(prog, sizeof(prog), CTRL_32BIT, hlsl, sizeof(hlsl));
        check("h0_32bit", hlsl, "float4 _o = r[0];");
    }

    /* Test 7: MRT. The second colour export is r2 with 32-bit exports and h4
     * with 16-bit ones, so the same instruction is a second render target in
     * one mode and an ordinary temp write in the other. A deferred pass
     * writing both planes has to come out as a struct of SV_TARGETs; a
     * material shader accumulating into r2 while its colour goes to h0 must
     * not. */
    {
        u8 prog[32];
        put_word(prog +  0, OPC(0x01) | OUTMASK_ALL | INSRC(1) | OUTREG(0));
        put_word(prog +  4, T_INPUT | SWZ_IDENT | EXEC_ALWAYS);
        put_word(prog +  8, 0);
        put_word(prog + 12, 0);
        put_word(prog + 16, OPC(0x01) | OUTMASK_ALL | INSRC(2) | OUTREG(2) | END);
        put_word(prog + 20, T_INPUT | SWZ_IDENT | EXEC_ALWAYS);
        put_word(prog + 24, 0);
        put_word(prog + 28, 0);

        int n = rsx_fp_decompile(prog, sizeof(prog), CTRL_32BIT, hlsl, sizeof(hlsl));
        printf("-- test7 MRT: %d instr\n", n);
        check("mrt_struct",  hlsl, "struct PSOutput {\n"
                                   "    float4 t0 : SV_TARGET0;\n"
                                   "    float4 t1 : SV_TARGET1;\n"
                                   "};\n");
        check("mrt_entry",   hlsl, "PSOutput main(PSInput input) {");
        check("mrt_t0",      hlsl, "float4 _o0 = r[0];\n"
                                   "    _out.t0 = (_o0 == _o0) ? _o0 : (float4)0;");
        check("mrt_t1",      hlsl, "float4 _o1 = r[2];\n"
                                   "    _out.t1 = (_o1 == _o1) ? _o1 : (float4)0;");
        check("mrt_return",  hlsl, "    return _out;\n}\n");
        check_absent("mrt_no_target2", hlsl, "SV_TARGET2");

        /* ...and the alpha test still patches it, testing target 0's alpha. */
        check_true("mrt_alpha_patched",
                   rsx_fp_apply_alpha_test(hlsl, sizeof(hlsl), 0x204u, 0.5f) == 1);
        check("mrt_alpha_type", hlsl, "PSOutput _rsx_out = _out;");
        check("mrt_alpha_cmp",  hlsl, "if (!(_rsx_out.t0.a > _rsx_alpha_ref)) discard;");

        /* Alpha to coverage (0064): after the alpha test, target 0's alpha
         * against a 2x2 ordered threshold over the pixel position. */
        check_true("mrt_a2c_patched", rsx_fp_apply_alpha_to_coverage(hlsl, sizeof(hlsl)) == 1);
        check("mrt_a2c_type", hlsl, "PSOutput _rsx_a2c_out = _rsx_out;");
        check("mrt_a2c_pos",  hlsl, "const uint2 _rsx_a2c_p = uint2(input.position.xy);");
        check("mrt_a2c_cmp",  hlsl, "if (!(_rsx_a2c_out.t0.a > _rsx_a2c_t)) discard;");
        check("mrt_a2c_ret",  hlsl, "    return _rsx_a2c_out;\n}\n");
        check_true("a2c_no_position", rsx_fp_apply_alpha_to_coverage((char[]){"float4 main() : SV_TARGET {\n    return x;\n}\n"}, 64) == -1);
        /* The four thresholds and their pixel parity (batch 5 review M-3):
         * (even, even) 1/8, (even, odd) 7/8, (odd, even) 5/8, (odd, odd) 3/8. */
        check("mrt_a2c_odd_x",  hlsl, "(_rsx_a2c_p.x & 1u)\n"
                                      "            ? ((_rsx_a2c_p.y & 1u) ? 0.375 : 0.625)\n"
                                      "            : ((_rsx_a2c_p.y & 1u) ? 0.875 : 0.125);");
        /* Alpha to one (bit 8, D92): after the coverage test, every
         * target's alpha is written as 1 (batch 6 review M-5): this
         * program declares t0 and t1. */
        check_true("mrt_a2one_patched", rsx_fp_apply_alpha_to_one(hlsl, sizeof(hlsl)) == 1);
        check("mrt_a2one_type", hlsl, "PSOutput _rsx_a2one_out = _rsx_a2c_out;");
        check("mrt_a2one_set",  hlsl, "    _rsx_a2one_out.t0.a = 1.0;\n"
                                      "    _rsx_a2one_out.t1.a = 1.0;\n    return _rsx_a2one_out;\n}\n");
        check_true("mrt_a2one_no_t2", strstr(hlsl, "t2.a") == NULL);
        {
            char one[512] = "float4 main(PSInput input) : SV_TARGET {\n    float4 r0 = 0;\n    return r0 * 0.5;\n}\n";
            check_true("a2c_single_patched", rsx_fp_apply_alpha_to_coverage(one, sizeof one) == -1);
            char one2[2048] = "struct PSInput { float4 position : SV_POSITION; };\n"
                             "float4 main(PSInput input) : SV_TARGET {\n    float4 r0 = 0;\n    return r0 * 0.5;\n}\n";
            check_true("a2c_single_ok", rsx_fp_apply_alpha_to_coverage(one2, sizeof one2) == 1);
            check("a2c_single_type", one2, "float4 _rsx_a2c_out = r0 * 0.5;");
            check("a2c_single_cmp",  one2, "if (!(_rsx_a2c_out.a > _rsx_a2c_t)) discard;");
            check_true("a2one_single_ok", rsx_fp_apply_alpha_to_one(one2, sizeof one2) == 1);
            check("a2one_single", one2, "float4 _rsx_a2one_out = _rsx_a2c_out;\n"
                                        "    _rsx_a2one_out.a = 1.0;\n    return _rsx_a2one_out;\n}\n");
            check_true("a2one_too_small", rsx_fp_apply_alpha_to_one(one2, (u32)strlen(one2) + 8u) == -1);
        }

        /* The same program under 16-bit exports: r2 is a plain temp there, so
         * the colour is h0 alone and nothing about the output changes. */
        rsx_fp_decompile(prog, sizeof(prog), CTRL_16BIT, hlsl, sizeof(hlsl));
        check_absent("mrt_16bit_single", hlsl, "PSOutput");
        check("mrt_16bit_h0", hlsl, "float4 _o = h[0];");
    }

    /* Test 8: all four exports, and the highest written one decides how many
     * targets come out -- r3 alone still declares SV_TARGET0 through 2. */
    {
        u8 prog[16];
        put_word(prog + 0, OPC(0x01) | OUTMASK_ALL | INSRC(1) | OUTREG(3) | END);
        put_word(prog + 4, T_INPUT | SWZ_IDENT | EXEC_ALWAYS);
        put_word(prog + 8, 0);
        put_word(prog + 12, 0);
        rsx_fp_decompile(prog, sizeof(prog), CTRL_32BIT, hlsl, sizeof(hlsl));
        check("r3_target0", hlsl, "float4 t0 : SV_TARGET0;");
        check("r3_target2", hlsl, "float4 t2 : SV_TARGET2;");
        check("r3_reads",   hlsl, "float4 _o2 = r[3];");
        check_absent("r3_no_target3", hlsl, "SV_TARGET3");
    }

    /* Test 9: the structural hash separates programs that differ only in
     * which export register they write -- so a pipeline cache keyed on it
     * cannot hand an MRT program the single-target program's shader. It is
     * the instruction bytes that are hashed, and the destination register is
     * one of them; nothing had to be added for the MRT case. */
    {
        u8 single[16], mrt[16];
        put_word(single + 0, OPC(0x01) | OUTMASK_ALL | INSRC(1) | OUTREG(0) | END);
        put_word(single + 4, T_INPUT | SWZ_IDENT | EXEC_ALWAYS);
        put_word(single + 8, 0);
        put_word(single + 12, 0);
        memcpy(mrt, single, sizeof mrt);
        put_word(mrt + 0, OPC(0x01) | OUTMASK_ALL | INSRC(1) | OUTREG(2) | END);

        const u64 seed = 1469598103934665603ull;
        const u64 hs = rsx_fp_structural_hash(single, sizeof single, seed);
        const u64 hm = rsx_fp_structural_hash(mrt, sizeof mrt, seed);
        check_true("hash_nonzero", hs != 0 && hm != 0);
        check_true("hash_distinguishes_mrt", hs != hm);
        check_true("hash_stable",
                   hs == rsx_fp_structural_hash(single, sizeof single, seed));
    }

    /* Test 10: IFE with an else branch. The IFE's SRC1/SRC2 hold the else and
     * end addresses in words; each side must land in its own HLSL block, not
     * run one after the other (Crazy Taxi's uber shader drew the city black
     * that way). @0 IFE(cc0.x > 0) else=@32 end=@48; @16 MOV r0,COL0;
     * @32 MOV r0,COL1; @48 LIF r1,r0 END. */
    {
        u8 prog[64];
        const u32 exec_gt_x = (1u << 20);   /* exec_if gr, cond swizzle x */
        put_word(prog +  0, OPC(0x02));
        put_word(prog +  4, exec_gt_x);
        put_word(prog +  8, (1u << 31) | (32u >> 2));   /* branch, else */
        put_word(prog + 12, 48u >> 2);                  /* end */
        put_word(prog + 16, OPC(0x01) | OUTMASK_ALL | INSRC(1));
        put_word(prog + 20, T_INPUT | SWZ_IDENT | EXEC_ALWAYS);
        put_word(prog + 24, 0);
        put_word(prog + 28, 0);
        put_word(prog + 32, OPC(0x01) | OUTMASK_ALL | INSRC(2));
        put_word(prog + 36, T_INPUT | SWZ_IDENT | EXEC_ALWAYS);
        put_word(prog + 40, 0);
        put_word(prog + 44, 0);
        put_word(prog + 48, OPC(0x3C) | OUTMASK_ALL | OUTREG(1) | END);
        put_word(prog + 52, T_TEMP | REG(0) | SWZ_IDENT | EXEC_ALWAYS);
        put_word(prog + 56, 0);
        put_word(prog + 60, 0);
        rsx_fp_decompile(prog, sizeof(prog), CTRL_32BIT, hlsl, sizeof(hlsl));
        const char* ife  = strstr(hlsl, "    if (cc0.x > 0.0) {\n");
        const char* then = strstr(hlsl, "input.col0");
        const char* els  = strstr(hlsl, "    } else {\n");
        const char* alt  = strstr(hlsl, "input.col1");
        const char* lif  = strstr(hlsl, "float4(1.0, ");
        check_true("ife_order", ife && then && els && alt && lif &&
                                ife < then && then < els && els < alt && alt < lif);
        check_absent("ife_not_skipped", hlsl, "flow-control op skipped");
        check_absent("lif_handled", hlsl, "unhandled FP opcode");
    }

    /* A unit bound to a 3D texture (SET_TEXTURE_FORMAT dimension 3) is
     * declared Texture3D and sampled with three coordinates; TXP divides
     * them by w. inFAMOUS 2's occlusion volumes look up an 8x8x8 cone LUT. */
    {
        u8 prog[16];
        u32 nk = 0;
        put_word(prog + 0, OPC(0x17) | OUTMASK_ALL | INSRC(4) | TEXU(0) | END); /* TEX TC0 */
        put_word(prog + 4, T_INPUT | SWZ_IDENT | EXEC_ALWAYS);
        put_word(prog + 8, 0);
        put_word(prog + 12, 0);
        rsx_fp_decompile_buffered_shadow_color_expand_vol_ex(prog, sizeof prog, CTRL_32BIT, 0, 1u,
                                                             NULL, NULL, NULL, hlsl, sizeof hlsl, &nk);
        check("vol_decl",   hlsl, "Texture3D   rsx_tex0 : register(t0);");
        check("vol_sample", hlsl, "rsx_tex0.Sample(rsx_samp[0], ((input.tc0).xyzw).xyz)");
        put_word(prog + 0, OPC(0x18) | OUTMASK_ALL | INSRC(4) | TEXU(0) | END); /* TXP TC0 */
        rsx_fp_decompile_buffered_shadow_color_expand_vol_ex(prog, sizeof prog, CTRL_32BIT, 0, 1u,
                                                             NULL, NULL, NULL, hlsl, sizeof hlsl, &nk);
        check("vol_txp", hlsl, "rsx_tex0.Sample(rsx_samp[0], ((input.tc0).xyzw).xyz / ((input.tc0).xyzw).w)");
        /* No volume units: the array declaration and 2D sample as before. */
        put_word(prog + 0, OPC(0x17) | OUTMASK_ALL | INSRC(4) | TEXU(0) | END);
        rsx_fp_decompile_buffered_shadow_color_expand_vol_ex(prog, sizeof prog, CTRL_32BIT, 0, 0,
                                                             NULL, NULL, NULL, hlsl, sizeof hlsl, &nk);
        check("vol_none", hlsl, "rsx_tex[0].Sample(rsx_samp[0], ((input.tc0).xyzw).xy)");
    }

    /* A 4096-byte program fits the D3D12 caller's input bound, but its
     * predicated, CC-writing instructions expand beyond 32 KiB of HLSL.
     * Assemble it here instead of depending on a captured game shader. */
    {
        enum { INSTRUCTION_COUNT = 256 };
        u8 prog[INSTRUCTION_COUNT * 16];
        static char backend_hlsl[RSX_FP_HLSL_BUFFER_SIZE];
        for (int i = 0; i < INSTRUCTION_COUNT; i++) {
            u8* ins = prog + i * 16;
            u32 end = i == INSTRUCTION_COUNT - 1 ? END : 0u;
            u32 opcode = i == 0 ? OPC(0x01) : OPC(0x04);
            u32 condition = i == 0 ? EXEC_ALWAYS : (1u << 20);
            put_word(ins + 0, opcode | OUTMASK_ALL | INSRC(1) |
                             (1u << 8) | end); /* MOV/MAD r0, set CC0 */
            put_word(ins + 4, T_INPUT | SWZ_IDENT | condition);
            put_word(ins + 8, T_TEMP | REG(0) | SWZ_IDENT);
            put_word(ins + 12, T_TEMP | REG(1) | SWZ_IDENT);
        }
        int n = rsx_fp_decompile(prog, sizeof(prog), RSX_FP_CTRL_AUTO,
                                 backend_hlsl, sizeof(backend_hlsl));
        printf("-- source capacity: %d instr, %zu HLSL bytes\n",
               n, strlen(backend_hlsl));
        check_true("backend_source_capacity", n == INSTRUCTION_COUNT);
        check_true("source_exceeds_old_capacity", strlen(backend_hlsl) > 32768u);
        check("large_program_return", backend_hlsl, "return (_o == _o) ? _o");
    }

    /* A predicated write is a select, not a blend: MOV r0, COL0 executed
     * only where CC0 > 0 must keep r0 bit for bit in the other components.
     * lerp(r0, v, mask) is arithmetic, so an Inf/NaN in either operand
     * leaks into the components the condition leaves alone. */
    {
        u8 prog[16];
        put_word(prog + 0, OPC(0x01) | OUTMASK_ALL | INSRC(1) | END); /* MOV r0, COL0 */
        put_word(prog + 4, T_INPUT | SWZ_IDENT | (1u << 20) |          /* exec_if gt */
                           (0u << 21) | (1u << 23) | (2u << 25) | (3u << 27));
        put_word(prog + 8, 0);
        put_word(prog + 12, 0);
        rsx_fp_decompile(prog, sizeof(prog), CTRL_32BIT, hlsl, sizeof(hlsl));
        check("pred_select", hlsl,
              "r[0].xyzw = (_p.xyzw != 0.0) ? _v.xyzw : r[0].xyzw;");
        check_absent("pred_no_lerp", hlsl, "lerp(");
    }

    /* Depth export: SHADER_CONTROL bits 1-3 (0xE) make r1.z the fragment
     * depth. The program must declare SV_Depth and write r1.z, clamped,
     * even with a single colour target; without those bits it keeps the
     * single float4 return. */
    {
        u8 prog[32];
        put_word(prog + 0, OPC(0x01) | OUTMASK_ALL | OUTREG(1) | INSRC(4)); /* MOV r1, TC0 */
        put_word(prog + 4, T_INPUT | SWZ_IDENT | EXEC_ALWAYS);
        put_word(prog + 8, 0);
        put_word(prog + 12, 0);
        put_word(prog + 16, OPC(0x01) | OUTMASK_ALL | INSRC(1) | END);     /* MOV r0, COL0 */
        put_word(prog + 20, T_INPUT | SWZ_IDENT | EXEC_ALWAYS);
        put_word(prog + 24, 0);
        put_word(prog + 28, 0);
        rsx_fp_decompile(prog, sizeof(prog), CTRL_32BIT | 0xEu, hlsl, sizeof(hlsl));
        check("depth_export_semantic", hlsl, "    float depth : SV_Depth;\n");
        check("depth_export_entry",    hlsl, "PSOutput main(PSInput input) {");
        check("depth_export_colour",   hlsl, "_out.t0 = (_o0 == _o0) ? _o0 : (float4)0;");
        check("depth_export_value",    hlsl, "    float _d = r[1].z;\n"
                                             "    _out.depth = (_d == _d) ? saturate(_d) : 0.0;\n");
        rsx_fp_decompile(prog, sizeof(prog), CTRL_32BIT, hlsl, sizeof(hlsl));
        check_absent("no_depth_export_semantic", hlsl, "SV_Depth");
        check("no_depth_export_entry", hlsl, "float4 main(PSInput input) : SV_TARGET {");
    }

    /* Sign expansion: a TEX on a unit whose SET_TEXTURE_ADDRESS asks for the
     * biased unsigned remap returns the masked lanes re-centred, and with
     * EXP_TEX (OPDEST bit 21, the _bx2 modifier) as x*2-1 (RPCS3
     * _process_texel). inFAMOUS 2's deferred composite reads its normals
     * G-buffer that way; read unexpanded, normalize() ran on 0..1 encodings
     * and every normal leaned towards (1,1,1). */
    {
        u8 prog[16];
        u8 expand[16] = {0};
        u32 nk = 0;
        put_word(prog + 0, OPC(0x17) | OUTMASK_ALL | INSRC(4) | TEXU(0) | (1u << 21) | END); /* TEX TC0, EXP_TEX */
        put_word(prog + 4, T_INPUT | SWZ_IDENT | EXEC_ALWAYS);
        put_word(prog + 8, 0);
        put_word(prog + 12, 0);
        expand[0] = 0x7;   /* R, G, B lanes signed */
        check_true("expand_units", rsx_fp_texture_expand_units(prog, sizeof prog, expand) == 1u);
        rsx_fp_decompile_buffered_shadow_color_expand_ex(prog, sizeof prog, CTRL_32BIT, 0, NULL, NULL,
                                                         expand, hlsl, sizeof hlsl, &nk);
        check("expand_wrapped", hlsl, "_rsx_expand_input(rsx_tex[0].Sample(rsx_samp[0], ((input.tc0).xyzw).xy), 15u, true)");
        check("expand_helper",  hlsl, "float4 _rsx_expand_input(float4 v, uint mask, bool bx2)");
        check("expand_math",    hlsl, "v * 2.0 - 1.0");

        expand[0] = 0;     /* the unit is not biased: _bx2 still expands every lane */
        check_true("expand_units_none", rsx_fp_texture_expand_units(prog, sizeof prog, expand) == 0u);
        check_true("bx2_units", rsx_fp_texture_bx2_units(prog, sizeof prog) == 1u);
        rsx_fp_decompile_buffered_shadow_color_expand_ex(prog, sizeof prog, CTRL_32BIT, 0, NULL, NULL,
                                                         expand, hlsl, sizeof hlsl, &nk);
        check("expand_bx2_unbiased", hlsl, "_rsx_expand_input(rsx_tex[0].Sample(rsx_samp[0], ((input.tc0).xyzw).xy), 15u, true)");
        /* ...and the older entry point, with no masks, is byte-identical. */
        char plain[16384];
        rsx_fp_decompile_buffered_shadow_color_ex(prog, sizeof prog, CTRL_32BIT, 0, NULL, NULL,
                                                  plain, sizeof plain, &nk);
        check_true("expand_old_entry_identical", strcmp(plain, hlsl) == 0);

        /* Biased but no EXP_TEX bit: the fetch still re-centres (RPCS3 applies
         * the remap to every read; only the formula and gamma differ). */
        expand[0] = 0x7;
        put_word(prog + 0, OPC(0x17) | OUTMASK_ALL | INSRC(4) | TEXU(0) | END);
        check_true("expand_units_nobit", rsx_fp_texture_expand_units(prog, sizeof prog, expand) == 1u);
        rsx_fp_decompile_buffered_shadow_color_expand_ex(prog, sizeof prog, CTRL_32BIT, 0, NULL, NULL,
                                                         expand, hlsl, sizeof hlsl, &nk);
        check("expand_nobit_wrapped", hlsl, "_rsx_expand_input(rsx_tex[0].Sample(rsx_samp[0], ((input.tc0).xyzw).xy), 7u, false)");
        check("expand_nobit_math",    hlsl, "(floor(v * 255.0 + 0.5) - 128.0) / 127.0");

        /* Gamma lanes are decoded, not re-centred: gamma rgb + biased rgba
         * leaves the expansion with the alpha lane only, around the gamma. */
        u8 gamma[16] = {0}; gamma[0] = 0x7; expand[0] = 0xF;
        rsx_fp_decompile_buffered_shadow_color_expand_ex(prog, sizeof prog, CTRL_32BIT, 0, NULL, gamma,
                                                         expand, hlsl, sizeof hlsl, &nk);
        check("expand_after_gamma", hlsl,
              "_rsx_expand_input(_rsx_gamma_input(rsx_tex[0].Sample(rsx_samp[0], ((input.tc0).xyzw).xy), 7u), 8u, false)");
        /* Gamma on every biased lane: nothing left to expand. */
        gamma[0] = 0xF;
        rsx_fp_decompile_buffered_shadow_color_expand_ex(prog, sizeof prog, CTRL_32BIT, 0, NULL, gamma,
                                                         expand, hlsl, sizeof hlsl, &nk);
        check_absent("expand_all_gamma", hlsl, "_rsx_expand_input(rsx_tex");
        /* With EXP_TEX, gamma steps aside and every biased lane is x*2-1. */
        put_word(prog + 0, OPC(0x17) | OUTMASK_ALL | INSRC(4) | TEXU(0) | (1u << 21) | END);
        rsx_fp_decompile_buffered_shadow_color_expand_ex(prog, sizeof prog, CTRL_32BIT, 0, NULL, gamma,
                                                         expand, hlsl, sizeof hlsl, &nk);
        check("expand_bx2_over_gamma", hlsl, "_rsx_expand_input(rsx_tex[0].Sample(rsx_samp[0], ((input.tc0).xyzw).xy), 15u, true)");
        check_absent("expand_bx2_no_gamma", hlsl, "_rsx_gamma_input(");
        /* Bit 4 (16-bit channels) rides along in the mask argument. */
        expand[0] = 0x13;
        put_word(prog + 0, OPC(0x17) | OUTMASK_ALL | INSRC(4) | TEXU(0) | END);
        rsx_fp_decompile_buffered_shadow_color_expand_ex(prog, sizeof prog, CTRL_32BIT, 0, NULL, NULL,
                                                         expand, hlsl, sizeof hlsl, &nk);
        check("expand_16bit", hlsl, "_rsx_expand_input(rsx_tex[0].Sample(rsx_samp[0], ((input.tc0).xyzw).xy), 19u, false)");
    }

    /* SRC2 bit 31 (perspective_corr) on a texcoord read multiplies the input
     * by 1/w (RPCS3 FragmentProgramDecompiler: "Perspective correct flag
     * multiplies the result by 1/w"). inFAMOUS 2's water writes uv*w from the
     * vertex program and samples TC2 with the flag set; read raw, uv*w lands
     * far outside the screen copy and the river samples black. */
    {
        u8 prog[16];
        put_word(prog + 0, OPC(0x17) | OUTMASK_ALL | INSRC(6) | TEXU(0) | END); /* TEX TC2 */
        put_word(prog + 4, T_INPUT | SWZ_IDENT | EXEC_ALWAYS);
        put_word(prog + 8, 0);
        put_word(prog + 12, 1u << 31);
        rsx_fp_decompile(prog, sizeof(prog), CTRL_32BIT, hlsl, sizeof(hlsl));
        check("persp_tc_scaled", hlsl, "(input.tc2 * _rsx_inv_w(input.position))");
        check("persp_helper",    hlsl, "#define _rsx_inv_w(p)");

        put_word(prog + 12, 0);
        rsx_fp_decompile(prog, sizeof(prog), CTRL_32BIT, hlsl, sizeof(hlsl));
        check("persp_off_raw",    hlsl, "((input.tc2).xyzw).xy");
        check_absent("persp_off_no_helper", hlsl, "_rsx_inv_w");
    }

    /* WPOS on an antialiased target held at its sample grid: every sample
     * reads the centre of its pixel. A perspective-corrected texcoord keeps
     * reading w from the same SV_POSITION, which the rewrite leaves alone. */
    {
        u8 prog[32];
        put_word(prog + 0, OPC(0x01) | OUTMASK_ALL | INSRC(0));            /* MOV r0, WPOS */
        put_word(prog + 4, T_INPUT | SWZ_IDENT | EXEC_ALWAYS);
        put_word(prog + 8, 0);
        put_word(prog + 12, 0);
        put_word(prog + 16, OPC(0x17) | OUTMASK_ALL | OUTREG(1) | INSRC(6) | TEXU(0) | END);
        put_word(prog + 20, T_INPUT | SWZ_IDENT | EXEC_ALWAYS);              /* TEX r1, TC2 */
        put_word(prog + 24, 0);
        put_word(prog + 28, 1u << 31);
        u32 nk = 0;
        rsx_fp_decompile_buffered_ex(prog, sizeof prog, CTRL_32BIT, 0, hlsl, sizeof hlsl, &nk);
        char before[sizeof hlsl];
        memcpy(before, hlsl, sizeof hlsl);

        check_true("wpos_grid_1x1_noop", rsx_fp_apply_wpos_grid(hlsl, sizeof hlsl, 1, 1) == 0 &&
                                         !strcmp(before, hlsl));
        check_true("wpos_grid_short_buffer",
                   rsx_fp_apply_wpos_grid(hlsl, (u32)strlen(hlsl) + 8, 2, 1) == -1 &&
                   !strcmp(before, hlsl));
        check_true("wpos_grid_2x1", rsx_fp_apply_wpos_grid(hlsl, sizeof hlsl, 2, 1) == 1);
        check("wpos_grid_first_line", hlsl,
              "float4 main(PSInput input) : SV_TARGET {\n"
              "    input.position.xy = floor(input.position.xy / float2(2, 1)) + 0.5;\n");
        check("wpos_grid_inv_w_kept", hlsl, "_rsx_inv_w(input.position)");
        check_true("wpos_grid_once", rsx_fp_apply_wpos_grid(hlsl, sizeof hlsl, 2, 1) == -1);

        /* Two colour exports: the PSOutput entry point. */
        put_word(prog + 16, OPC(0x01) | OUTMASK_ALL | OUTREG(2) | INSRC(0) | END); /* MOV r2, WPOS */
        put_word(prog + 28, 0);
        rsx_fp_decompile_buffered_ex(prog, sizeof prog, CTRL_32BIT, 0, hlsl, sizeof hlsl, &nk);
        check_true("wpos_grid_mrt_2x2", rsx_fp_apply_wpos_grid(hlsl, sizeof hlsl, 2, 2) == 1);
        check("wpos_grid_mrt_line", hlsl,
              "PSOutput main(PSInput input) {\n"
              "    input.position.xy = floor(input.position.xy / float2(2, 2)) + 0.5;\n");

        /* No WPOS read: byte-identical. */
        put_word(prog + 0, OPC(0x01) | OUTMASK_ALL | INSRC(1) | END);      /* MOV r0, COL0 */
        rsx_fp_decompile_buffered_ex(prog, 16, CTRL_32BIT, 0, hlsl, sizeof hlsl, &nk);
        memcpy(before, hlsl, sizeof hlsl);
        check_true("wpos_grid_no_wpos_noop", rsx_fp_apply_wpos_grid(hlsl, sizeof hlsl, 2, 2) == 0 &&
                                             !strcmp(before, hlsl));
    }

    /* WPOS follows the SET_SHADER_WINDOW convention through fp_alpha.y/.z in a
     * buffered program; an unbuffered one has no fp_alpha and reads the host
     * position as before. A program that does not read WPOS gets no helper. */
    {
        u8 prog[16];
        u32 nk = 0;
        put_word(prog + 0, OPC(0x01) | OUTMASK_ALL | INSRC(0) | END); /* MOV r0, WPOS */
        put_word(prog + 4, T_INPUT | SWZ_IDENT | EXEC_ALWAYS);
        put_word(prog + 8, 0);
        put_word(prog + 12, 0);
        rsx_fp_decompile_buffered_ex(prog, sizeof prog, CTRL_32BIT, 0, hlsl, sizeof hlsl, &nk);
        check("wpos_buffered_read",   hlsl, "_rsx_wpos(input.position)");
        check("wpos_buffered_helper", hlsl,
              "#define _rsx_wpos(p) float4((p).x + fp_alpha.z, "
              "(fp_alpha.y != 0.0 ? fp_alpha.y - (p).y : (p).y) + fp_alpha.z, (p).z, (p).w)");
        rsx_fp_decompile(prog, sizeof prog, CTRL_32BIT, hlsl, sizeof hlsl);
        check("wpos_unbuffered_identity", hlsl, "#define _rsx_wpos(p) (p)\n");

        put_word(prog + 0, OPC(0x01) | OUTMASK_ALL | INSRC(1) | END); /* MOV r0, COL0 */
        rsx_fp_decompile_buffered_ex(prog, sizeof prog, CTRL_32BIT, 0, hlsl, sizeof hlsl, &nk);
        check_absent("wpos_no_read_no_helper", hlsl, "_rsx_wpos");

    }

    /* Register fields are 6 bits: r63 and h63 are real registers, and the
     * register files must hold them (they were 48 deep, and HLSL rejected
     * the program). MOV r63, COL0; MOV h62, r63; MOV r0, h62. */
    {
        u8 prog[48];
        put_word(prog + 0, OPC(0x01) | OUTMASK_ALL | OUTREG(63) | INSRC(1)); /* MOV r63, COL0 */
        put_word(prog + 4, T_INPUT | SWZ_IDENT | EXEC_ALWAYS);
        put_word(prog + 8, 0);
        put_word(prog + 12, 0);
        put_word(prog + 16, OPC(0x01) | OUTMASK_ALL | OUTREG(62) | OUTHALF); /* MOV h62, r63 */
        put_word(prog + 20, T_TEMP | REG(63) | SWZ_IDENT | EXEC_ALWAYS);
        put_word(prog + 24, 0);
        put_word(prog + 28, 0);
        put_word(prog + 32, OPC(0x01) | OUTMASK_ALL | OUTREG(0) | END);     /* MOV r0, h62 */
        put_word(prog + 36, T_TEMP | REG(62) | (1u << 7) | SWZ_IDENT | EXEC_ALWAYS);
        put_word(prog + 40, 0);
        put_word(prog + 44, 0);
        rsx_fp_decompile(prog, sizeof prog, CTRL_32BIT, hlsl, sizeof hlsl);
        check("regs_64_decl", hlsl, "float4 r[64]; float4 h[64];");
        check("regs_64_r63", hlsl, "r[63]");
        check("regs_64_h62", hlsl, "h[62]");
    }

    printf("\n===========================================\n");
    printf("Results: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
