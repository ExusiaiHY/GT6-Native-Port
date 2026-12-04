#!/usr/bin/env python3
"""ARM64 NEON register-hoisting + direct-LS + FPCR-batching optimizer for hot pure SPU leaves.

Usage:
  optimize_spu_leaves_arm64.py <spu_recomp_root> [--check | --restore]

Why this is a massive win on Apple Silicon (ARM64):
  1. Lifted SPU code stores every instruction result into `ctx->gpr[r]` (a `u128` union with
     `uint8_t _u8[16]`), which gives Clang char ("may alias anything") TBAA. Every `ctx->gpr[r]`
     and every `ctx->ls` / `g_spu_ls_rdiag` / `g_spu_ls_wdiag` reloads from memory on every op.
  2. Hoisting `ctx->gpr[r]` into local `u128 gpr_r` variables keeps live SPU registers in ARM64's
     32 NEON vector registers (v0..v31) across the entire loop body, flushing only written registers
     back to `ctx->gpr[r]` before `SPU_RET` / `SPU_DIRECT`.
  3. Testing `spu__nv_rz() && g_spu_ls_rdiag == 0 && g_spu_ls_wdiag == 0` ONCE at function entry
     replaces per-op TLS/FPCR checks and LS diagnostic gates with direct `spu__rz_*` and
     `__restrict__` NEON `vld1q_u8`/`vrev32q_u8` local-store accesses.
  4. For the double-precision FFT butterfly loops (`missed_c1e79dad1a299848` 0x53FC and 0x58E8),
     batches up to 16 steps of the loop-independent double-precision twiddle recurrence under ONE
     `msr fpcr` pair instead of 6 serializing pipeline flushes per butterfly iteration (48x fewer).

The original lifted body stays intact as the fallback path, and `--restore` cleanly removes all
generated blocks.
"""
from __future__ import annotations

import argparse
import hashlib
from pathlib import Path
import re
import sys

TARGETS: dict[str, list[str]] = {
    "jobmod_bd9e275ac1a1_e0030": ["00006700", "00006E88", "00006AB8"],
    "missed_c1e79dad1a299848": ["00000A08", "0000525C", "000053FC", "00005798", "000058E8"],
    "missed_fe031af67ed048de": ["00003720"],
    "missed_5da195169669a5ff": [
        "0000650C", "00008908", "00004000", "00005000", "00002D90",
        "00003840", "00005B40", "00002300",
    ],
    "jobmod_368fe4d00366_e0030": ["00005E44", "00006564"],
    "jobmod_948ebd57ef0c_e0030": ["0000514C", "00006440", "0000A810", "00005818"],
    "jobmod_a756d4cfb7d3_e0030": ["00007380", "000086B8"],
    "jobmod_f6e9d0d0bc3d_e0030": ["00025CB0", "0001DF80"],
    "missed_fdffaac1bcd5352e": ["00007720", "000075B8"],
    "missed_459acbd11f8bafbe": ["00000998", "000010F4"],
    "missed_cb9bd0241bb0de67": ["00004718", "00004C78", "00001A2C", "000044C4", "00004E50"],
    "jobmod_d6e8063b8329_e0030": [
        "00013E80", "00014538", "0000BE30", "0000DC04", "0000C428",
        "00011E08", "00008EF0", "00012900", "0000C8B8",
    ],
    "jobmod_4c796d3e842c_e0030": ["00004BD8", "00005348"],
    "jobmod_6c9f29e44b42_e0030": ["00007730", "00004F68", "00005178", "00004E40"],
}

# Verified bounded-range graphics/audio math leaves where 1-instruction native ARM64 NEON
# under FPCR.RZFZ matches SPU math without per-op vminv/branch range guards.
# (Never put jobmod_d6e8063b8329_e0030:0000DC04 here; it relies on SPU exp=255 semantics.)
FAST_FLOAT_LEAVES: set[tuple[str, str]] = {
    ("jobmod_bd9e275ac1a1_e0030", "00006E88"),
    ("jobmod_bd9e275ac1a1_e0030", "00006700"),
    ("jobmod_368fe4d00366_e0030", "00006564"),
    ("jobmod_368fe4d00366_e0030", "00005E44"),
    ("jobmod_6c9f29e44b42_e0030", "00007730"),
    ("jobmod_948ebd57ef0c_e0030", "0000514C"),
    ("jobmod_d6e8063b8329_e0030", "00013E80"),
    ("jobmod_d6e8063b8329_e0030", "00014538"),
    ("jobmod_d6e8063b8329_e0030", "00011E08"),
    ("jobmod_d6e8063b8329_e0030", "0000BE30"),
    ("jobmod_d6e8063b8329_e0030", "0000C428"),
    # Pure finite-range audio DSP leaves (no frest/fi/fcgt/fceq) on spurs_jc_0:
    ("missed_cb9bd0241bb0de67", "00004718"),
    ("missed_cb9bd0241bb0de67", "00001A2C"),
    ("missed_cb9bd0241bb0de67", "00004C78"),
    ("missed_cb9bd0241bb0de67", "00004E50"),
    ("missed_fe031af67ed048de", "00003720"),
    ("missed_459acbd11f8bafbe", "00000998"),
}

# Native BSS fill (0x4124) verified across all 51 WWS job modules.
FILL_4124_SHA256 = "f0410c25d474e62925c541d38dc261eccf0b4a4424ae96336b599d31c66c7085"
FILL_BEGIN = "/* GT6_NATIVE_FILL_4124_BEGIN */\n"
FILL_END   = "/* GT6_NATIVE_FILL_4124_END */\n"
FILL_FB    = "    /* GT6_NATIVE_FILL_4124_FALLBACK */\n"
FILL_CODE  = r"""    if (__builtin_expect(g_spu_ls_wdiag == 0, 1)) {
        const uint32_t _r3 = ctx->gpr[3]._u32[0], _r4 = ctx->gpr[4]._u32[0], _off = ctx->gpr[126]._u32[0];
        if (_r3 <= 0xFFFFFFEFu) {
            uint32_t _n = 1u;
            int _ok = 1;
            if (_r4 > _r3 + 16u) {
                const uint64_t _want = ((uint64_t)_r4 - _r3 + 15u) / 16u;
                if (_want > 16384u || (uint64_t)_r3 + 16u * _want > 0xFFFFFFFFull) _ok = 0;
                else _n = (uint32_t)_want;
            }
            const uint32_t _a0 = (_r3 + _off) & SPU_LS_MASK & ~15u;
            if (_ok && _a0 + 16u * _n <= SPU_LS_SIZE) {
                uint8_t* const _p = ctx->ls + _a0;
                const u128 _v = ctx->gpr[5];
                if (!(_v._u32[0] | _v._u32[1] | _v._u32[2] | _v._u32[3])) {
                    memset(_p, 0, 16u * (size_t)_n);
                } else {
                    uint8_t _pat[16];
                    for (int _k = 0; _k < 4; ++_k) {
                        const uint32_t _w = _v._u32[_k];
                        _pat[4 * _k] = (uint8_t)(_w >> 24); _pat[4 * _k + 1] = (uint8_t)(_w >> 16);
                        _pat[4 * _k + 2] = (uint8_t)(_w >> 8); _pat[4 * _k + 3] = (uint8_t)_w;
                    }
                    for (uint32_t _i = 0; _i < _n; ++_i) memcpy(_p + 16u * _i, _pat, 16);
                }
                for (int _k = 0; _k < 4; ++_k) {
                    const uint32_t _nr3 = ctx->gpr[3]._u32[_k] + 16u * _n;
                    ctx->gpr[3]._u32[_k] = _nr3;
                    ctx->gpr[6]._u32[_k] = ctx->gpr[4]._u32[_k] > _nr3 ? 0xFFFFFFFFu : 0u;
                }
                { SPU_DIRECT(ctx, 0x407C, @_spu_func_0000407C); }
            }
        }
    }
"""

FORBIDDEN = (
    "spu_rdch", "spu_wrch", "spu_rchcnt", "spu_drain_call", "spu_indirect_branch",
    "g_spu_trampoline_fn", "spu_stop", "host_depth", "SPU_DRAIN", "spu_img_restore",
    "int_enable", "SPU_INDIRECT", "SPU_CALL", "spu_fscrrd", "spu_fscrwr",
)

FLOAT_MAP = {
    "fa":   "spu__rz_fa({}, 0)",
    "fs":   "spu__rz_fa({}, 0x80000000u)",
    "fm":   "spu__rz_fm({})",
    "fma":  "spu__rz_fma({}, 0, 0)",
    "fms":  "spu__rz_fma({}, 0, 0x80000000u)",
    "fnms": "spu__rz_fma({}, 0x80000000u, 0)",
    "cuflt": "spu__rz_cuflt({})",
    "csflt": "spu__rz_csflt({})",
    "cfltu": "spu__rz_cfltu({})",
    "cflts": "spu__rz_cflts({})",
}
FLOAT_RE = re.compile(r"\bspu_(" + "|".join(FLOAT_MAP) + r")\(([^()]*)\)")
SHUFB_RE = re.compile(r"\bspu_shufb\((gpr_\d+),\s*(gpr_\d+),\s*gpr_(\d+)\)")
NOOP_COPY_RE = re.compile(r"\bspu_(?:rotqbii|ai)\((gpr_\d+),\s*0\)")

PRELUDE_BEGIN = "/* GT6_ARM64_LEAVES_PRELUDE_BEGIN */\n"
PRELUDE_END   = "/* GT6_ARM64_LEAVES_PRELUDE_END */\n"
PRELUDE = PRELUDE_BEGIN + r"""#if defined(__aarch64__) && defined(__ARM_NEON) && !defined(SPU_SCALAR_HELPERS)
static inline __attribute__((unused)) u128 spu__leaf_ls_rd(const uint8_t* __restrict__ ls, uint32_t lsa)
{
    u128 v;
    vst1q_u8(v._u8, vrev32q_u8(vld1q_u8(ls + (lsa & (SPU_LS_MASK & ~0xFu)))));
    return v;
}
static inline __attribute__((unused)) void spu__leaf_ls_wr(uint8_t* __restrict__ ls, uint32_t lsa, u128 v)
{
    vst1q_u8(ls + (lsa & (SPU_LS_MASK & ~0xFu)), vrev32q_u8(vld1q_u8(v._u8)));
}
#endif
""" + PRELUDE_END


def begin_mark(addr: str) -> str:
    return f"/* GT6_ARM64_LEAF_{addr}_BEGIN */\n"


def end_mark(addr: str) -> str:
    return f"/* GT6_ARM64_LEAF_{addr}_END */\n"


def fb_mark(addr: str) -> str:
    return f"    /* GT6_ARM64_LEAF_{addr}_FALLBACK */\n"


def rewrite_fft_525c(init: str, flush: str) -> str:
    """Bit-exact FPCR-batched fast path for missed_c1e79dad1a299848_spu_func_0000525C."""
    return init + """        uint8_t* __restrict__ const _ls = ctx->ls;
        const uint64_t _fpcr_saved = spu__fpcr_now();
        for (;;) {
            const uint32_t _rem = gpr_24._u32[0];
            const uint32_t _chunk = (_rem > 0u && _rem <= 16u) ? _rem : ((_rem > 16u) ? 16u : 1u);
            u128 _tw[16];
            spu__fpcr_put(0);
            __asm__ volatile("" : "+m"(gpr_19), "+m"(gpr_28), "+m"(gpr_26), "+m"(gpr_25));
            for (uint32_t _k = 0; _k < _chunk; _k++) {
                _tw[_k] = spu_frds_h_(gpr_19);
                gpr_48 = spu_rotqbyi(gpr_19, 8);
                gpr_19 = spu_dfma_h_(gpr_19, gpr_28, gpr_19);
                gpr_42 = spu_xor(gpr_48, gpr_25);
                gpr_19 = spu_dfma_h_(gpr_26, gpr_42, gpr_19);
            }
            __asm__ volatile("" : "+m"(gpr_19), "+m"(_tw));
            spu__fpcr_put(_fpcr_saved);
            for (uint32_t _k = 0; _k < _chunk; _k++) {
                gpr_58 = _tw[_k];
                gpr_24 = spu_ai(gpr_24, -1);
                gpr_52 = spu__leaf_ls_rd(_ls, gpr_17._u32[0] + 0x20);
                gpr_50 = spu__leaf_ls_rd(_ls, gpr_17._u32[0] + 0x30);
                gpr_53 = spu__leaf_ls_rd(_ls, gpr_18._u32[0] + 0x20);
                gpr_51 = spu__leaf_ls_rd(_ls, gpr_18._u32[0] + 0x30);
                gpr_56 = spu__leaf_ls_rd(_ls, gpr_17._u32[0] + 0x0);
                gpr_54 = spu__leaf_ls_rd(_ls, gpr_17._u32[0] + 0x10);
                gpr_17 = spu_ai(gpr_17, 64);
                gpr_57 = spu__leaf_ls_rd(_ls, gpr_18._u32[0] + 0x0);
                gpr_55 = spu__leaf_ls_rd(_ls, gpr_18._u32[0] + 0x10);
                gpr_33 = spu__rz_fa(gpr_52, gpr_53, 0);
                gpr_49 = spu_rotqbyi(gpr_58, 8);
                gpr_36 = spu__rz_fa(gpr_50, gpr_51, 0);
                gpr_35 = spu_shufb(gpr_58, gpr_58, gpr_27);
                gpr_45 = spu__rz_fa(gpr_52, gpr_53, 0x80000000u);
                gpr_43 = spu_shufb(gpr_49, gpr_49, gpr_27);
                gpr_40 = spu__rz_fa(gpr_56, gpr_57, 0x80000000u);
                gpr_38 = spu__rz_fa(gpr_54, gpr_55, 0x80000000u);
                gpr_47 = spu__rz_fa(gpr_56, gpr_57, 0);
                gpr_41 = spu__rz_fm(gpr_33, gpr_43);
                gpr_39 = spu__rz_fm(gpr_36, gpr_43);
                gpr_46 = spu__rz_fa(gpr_54, gpr_55, 0);
                gpr_34 = spu__rz_fm(gpr_40, gpr_43);
                gpr_37 = spu__rz_fm(gpr_38, gpr_43);
                gpr_44 = spu__rz_fa(gpr_50, gpr_51, 0x80000000u);
                spu__leaf_ls_wr(_ls, gpr_22._u32[0] + 0x0, gpr_47);
                gpr_32 = spu__rz_fma(gpr_40, gpr_35, gpr_41, 0, 0x80000000u);
                gpr_31 = spu__rz_fma(gpr_38, gpr_35, gpr_39, 0, 0x80000000u);
                spu__leaf_ls_wr(_ls, gpr_22._u32[0] + 0x10, gpr_46);
                gpr_29 = spu__rz_fma(gpr_33, gpr_35, gpr_34, 0, 0);
                spu__leaf_ls_wr(_ls, gpr_21._u32[0] + 0x0, gpr_45);
                gpr_30 = spu__rz_fma(gpr_36, gpr_35, gpr_37, 0, 0);
                gpr_18 = spu_ai(gpr_18, -64);
                spu__leaf_ls_wr(_ls, gpr_21._u32[0] + 0x10, gpr_44);
                gpr_22 = spu_ai(gpr_22, 32);
                spu__leaf_ls_wr(_ls, gpr_20._u32[0] + 0x0, gpr_32);
                gpr_21 = spu_ai(gpr_21, 32);
                spu__leaf_ls_wr(_ls, gpr_20._u32[0] + 0x10, gpr_31);
                gpr_20 = spu_ai(gpr_20, 32);
                spu__leaf_ls_wr(_ls, gpr_23._u32[0] + 0x0, gpr_29);
                spu__leaf_ls_wr(_ls, gpr_23._u32[0] + 0x10, gpr_30);
                gpr_23 = spu_ai(gpr_23, 32);
            }
            if (gpr_24._u32[0] == 0) break;
        }
        gpr_27 = spu_clgti(gpr_84, 2);
        if (gpr_27._u32[0] == 0) { """ + flush + """ SPU_DIRECT(ctx, 0x54F8, missed_c1e79dad1a299848_spu_func_000054F8); }
        gpr_80 = spu_ori(gpr_84, 0);
        gpr_86 = spu_fsmbi(0x8080);
        gpr_83 = spu_il(2);
        gpr_90 = spu__leaf_ls_rd(_ls, 0x7230);
        gpr_86 = spu_andbi(gpr_86, -64);
        """ + flush + """ SPU_DIRECT(ctx, 0x5344, missed_c1e79dad1a299848_spu_func_00005344);
"""


def rewrite_fft_5798(init: str, flush: str) -> str:
    """Bit-exact FPCR-batched fast path for missed_c1e79dad1a299848_spu_func_00005798."""
    return init + """        uint8_t* __restrict__ const _ls = ctx->ls;
        const uint64_t _fpcr_saved = spu__fpcr_now();
        for (;;) {
            const uint32_t _rem = gpr_16._u32[0];
            const uint32_t _chunk = (_rem > 0u && _rem <= 16u) ? _rem : ((_rem > 16u) ? 16u : 1u);
            u128 _tw[16];
            spu__fpcr_put(0);
            __asm__ volatile("" : "+m"(gpr_13), "+m"(gpr_21), "+m"(gpr_18), "+m"(gpr_17));
            for (uint32_t _k = 0; _k < _chunk; _k++) {
                _tw[_k] = spu_frds_h_(gpr_13);
                gpr_39 = spu_rotqbyi(gpr_13, 8);
                gpr_13 = spu_dfma_h_(gpr_13, gpr_21, gpr_13);
                gpr_37 = spu_xor(gpr_39, gpr_17);
                gpr_13 = spu_dfma_h_(gpr_18, gpr_37, gpr_13);
            }
            __asm__ volatile("" : "+m"(gpr_13), "+m"(_tw));
            spu__fpcr_put(_fpcr_saved);
            for (uint32_t _k = 0; _k < _chunk; _k++) {
                gpr_40 = _tw[_k];
                gpr_16 = spu_ai(gpr_16, -1);
                gpr_43 = spu__leaf_ls_rd(_ls, gpr_15._u32[0] + 0x0);
                gpr_41 = spu__leaf_ls_rd(_ls, gpr_15._u32[0] + 0x10);
                gpr_15 = spu_ai(gpr_15, 32);
                gpr_44 = spu__leaf_ls_rd(_ls, gpr_14._u32[0] + 0x0);
                gpr_42 = spu__leaf_ls_rd(_ls, gpr_14._u32[0] + 0x10);
                gpr_14 = spu_ai(gpr_14, 32);
                gpr_34 = spu_rotqbyi(gpr_40, 8);
                gpr_38 = spu_shufb(gpr_40, gpr_40, gpr_20);
                gpr_29 = spu__rz_fa(gpr_43, gpr_44, 0x80000000u);
                gpr_31 = spu__rz_fa(gpr_41, gpr_42, 0x80000000u);
                spu__leaf_ls_wr(_ls, gpr_12._u32[0] + 0x20, gpr_19);
                gpr_36 = spu__rz_fa(gpr_43, gpr_44, 0);
                gpr_30 = spu_shufb(gpr_34, gpr_34, gpr_20);
                gpr_35 = spu__rz_fa(gpr_41, gpr_42, 0);
                spu__leaf_ls_wr(_ls, gpr_12._u32[0] + 0x30, gpr_19);
                gpr_32 = spu__rz_fm(gpr_29, gpr_38);
                gpr_33 = spu__rz_fm(gpr_31, gpr_38);
                gpr_28 = spu__rz_fm(gpr_31, gpr_30);
                spu__leaf_ls_wr(_ls, gpr_12._u32[0] + 0x0, gpr_36);
                gpr_27 = spu__rz_fm(gpr_29, gpr_30);
                spu__leaf_ls_wr(_ls, gpr_12._u32[0] + 0x10, gpr_35);
                gpr_12 = spu_ai(gpr_12, 64);
                spu__leaf_ls_wr(_ls, gpr_11._u32[0] + 0x0, gpr_32);
                spu__leaf_ls_wr(_ls, gpr_11._u32[0] + 0x10, gpr_33);
                spu__leaf_ls_wr(_ls, gpr_11._u32[0] + 0x30, gpr_28);
                spu__leaf_ls_wr(_ls, gpr_11._u32[0] + 0x20, gpr_27);
                gpr_11 = spu_ai(gpr_11, 64);
            }
            if (gpr_16._u32[0] == 0) break;
        }
        """ + flush + """ SPU_DIRECT(ctx, 0x5830, missed_c1e79dad1a299848_spu_func_00005830);
"""


def rewrite_fft_53fc(init: str, flush: str) -> str:
    """Bit-exact FPCR-batched fast path for missed_c1e79dad1a299848_spu_func_000053FC."""
    return init + """        uint8_t* __restrict__ const _ls = ctx->ls;
        const uint64_t _fpcr_saved = spu__fpcr_now();
        for (;;) {
            const uint32_t _rem = gpr_22._u32[0];
            const uint32_t _chunk = (_rem > 0u && _rem <= 16u) ? _rem : ((_rem > 16u) ? 16u : 1u);
            u128 _tw[16];
            spu__fpcr_put(0);
            __asm__ volatile("" : "+m"(gpr_21), "+m"(gpr_24), "+m"(gpr_26), "+m"(gpr_23));
            for (uint32_t _k = 0; _k < _chunk; _k++) {
                _tw[_k] = spu_frds_h_(gpr_21);
                gpr_35 = spu_rotqbyi(gpr_21, 8);
                gpr_21 = spu_dfma_h_(gpr_21, gpr_24, gpr_21);
                gpr_10 = spu_xor(gpr_35, gpr_23);
                gpr_21 = spu_dfma_h_(gpr_26, gpr_10, gpr_21);
            }
            __asm__ volatile("" : "+m"(gpr_21), "+m"(_tw));
            spu__fpcr_put(_fpcr_saved);
            for (uint32_t _k = 0; _k < _chunk; _k++) {
                gpr_42 = _tw[_k];
                gpr_22 = spu_ai(gpr_22, -1);
                gpr_38 = spu__leaf_ls_rd(_ls, gpr_19._u32[0] + 0x0);
                gpr_37 = spu__leaf_ls_rd(_ls, gpr_19._u32[0] + 0x10);
                gpr_15 = spu__leaf_ls_rd(_ls, gpr_17._u32[0] + 0x0);
                gpr_16 = spu__leaf_ls_rd(_ls, gpr_17._u32[0] + 0x10);
                gpr_40 = spu__leaf_ls_rd(_ls, gpr_20._u32[0] + 0x0);
                gpr_39 = spu__leaf_ls_rd(_ls, gpr_20._u32[0] + 0x10);
                gpr_41 = spu__leaf_ls_rd(_ls, gpr_18._u32[0] + 0x0);
                gpr_14 = spu__leaf_ls_rd(_ls, gpr_18._u32[0] + 0x10);
                gpr_76 = spu__rz_fa(gpr_38, gpr_15, 0x80000000u);
                gpr_36 = spu_rotqbyi(gpr_42, 8);
                gpr_79 = spu__rz_fa(gpr_37, gpr_16, 0x80000000u);
                gpr_78 = spu_shufb(gpr_42, gpr_42, gpr_25);
                gpr_12 = spu__rz_fa(gpr_38, gpr_15, 0);
                gpr_2  = spu_shufb(gpr_36, gpr_36, gpr_25);
                gpr_9  = spu__rz_fa(gpr_40, gpr_41, 0x80000000u);
                gpr_8  = spu__rz_fa(gpr_39, gpr_14, 0x80000000u);
                gpr_4  = spu__rz_fa(gpr_40, gpr_41, 0);
                gpr_7  = spu__rz_fm(gpr_76, gpr_2);
                gpr_5  = spu__rz_fm(gpr_79, gpr_2);
                gpr_13 = spu__rz_fa(gpr_39, gpr_14, 0);
                gpr_77 = spu__rz_fm(gpr_9, gpr_2);
                gpr_6  = spu__rz_fm(gpr_8, gpr_2);
                gpr_11 = spu__rz_fa(gpr_37, gpr_16, 0);
                spu__leaf_ls_wr(_ls, gpr_20._u32[0] + 0x0, gpr_4);
                gpr_75 = spu__rz_fma(gpr_9, gpr_78, gpr_7, 0, 0x80000000u);
                gpr_74 = spu__rz_fma(gpr_8, gpr_78, gpr_5, 0, 0x80000000u);
                spu__leaf_ls_wr(_ls, gpr_20._u32[0] + 0x10, gpr_13);
                gpr_72 = spu__rz_fma(gpr_76, gpr_78, gpr_77, 0, 0);
                spu__leaf_ls_wr(_ls, gpr_19._u32[0] + 0x0, gpr_12);
                gpr_73 = spu__rz_fma(gpr_79, gpr_78, gpr_6, 0, 0);
                gpr_20 = spu_ai(gpr_20, 32);
                spu__leaf_ls_wr(_ls, gpr_19._u32[0] + 0x10, gpr_11);
                gpr_19 = spu_ai(gpr_19, 32);
                spu__leaf_ls_wr(_ls, gpr_18._u32[0] + 0x0, gpr_75);
                spu__leaf_ls_wr(_ls, gpr_18._u32[0] + 0x10, gpr_74);
                gpr_18 = spu_ai(gpr_18, 32);
                spu__leaf_ls_wr(_ls, gpr_17._u32[0] + 0x0, gpr_72);
                spu__leaf_ls_wr(_ls, gpr_17._u32[0] + 0x10, gpr_73);
                gpr_17 = spu_ai(gpr_17, 32);
            }
            if (gpr_22._u32[0] == 0) break;
        }
        """ + flush + """ SPU_DIRECT(ctx, 0x54C0, missed_c1e79dad1a299848_spu_func_000054C0);
"""


def rewrite_fft_58e8(init: str, flush: str) -> str:
    """Bit-exact FPCR-batched fast path for missed_c1e79dad1a299848_spu_func_000058E8."""
    return init + """        uint8_t* __restrict__ const _ls = ctx->ls;
        const uint64_t _fpcr_saved = spu__fpcr_now();
        for (;;) {
            const uint32_t _rem = gpr_20._u32[0];
            const uint32_t _chunk = (_rem > 0u && _rem <= 16u) ? _rem : ((_rem > 16u) ? 16u : 1u);
            u128 _tw[16];
            spu__fpcr_put(0);
            __asm__ volatile("" : "+m"(gpr_19), "+m"(gpr_22), "+m"(gpr_24), "+m"(gpr_21));
            for (uint32_t _k = 0; _k < _chunk; _k++) {
                _tw[_k] = spu_frds_h_(gpr_19);
                gpr_78 = spu_rotqbyi(gpr_19, 8);
                gpr_19 = spu_dfma_h_(gpr_19, gpr_22, gpr_19);
                gpr_72 = spu_xor(gpr_78, gpr_21);
                gpr_19 = spu_dfma_h_(gpr_24, gpr_72, gpr_19);
            }
            __asm__ volatile("" : "+m"(gpr_19), "+m"(_tw));
            spu__fpcr_put(_fpcr_saved);
            for (uint32_t _k = 0; _k < _chunk; _k++) {
                gpr_2  = _tw[_k];
                gpr_20 = spu_ai(gpr_20, -1);
                gpr_5  = spu__leaf_ls_rd(_ls, gpr_18._u32[0] + 0x0);
                gpr_6  = spu__leaf_ls_rd(_ls, gpr_18._u32[0] + 0x10);
                gpr_7  = spu__leaf_ls_rd(_ls, gpr_18._u32[0] + 0x20);
                gpr_8  = spu__leaf_ls_rd(_ls, gpr_18._u32[0] + 0x30);
                gpr_12 = spu__leaf_ls_rd(_ls, gpr_17._u32[0] + 0x0);
                gpr_11 = spu__leaf_ls_rd(_ls, gpr_17._u32[0] + 0x10);
                gpr_10 = spu__leaf_ls_rd(_ls, gpr_17._u32[0] + 0x20);
                gpr_9  = spu__leaf_ls_rd(_ls, gpr_17._u32[0] + 0x30);
                gpr_79 = spu_rotqbyi(gpr_2, 8);
                gpr_66 = spu__rz_fa(gpr_5, gpr_12, 0x80000000u);
                gpr_65 = spu_shufb(gpr_2, gpr_2, gpr_23);
                gpr_63 = spu__rz_fa(gpr_6, gpr_11, 0x80000000u);
                gpr_68 = spu__rz_fa(gpr_7, gpr_10, 0x80000000u);
                gpr_73 = spu_shufb(gpr_79, gpr_79, gpr_23);
                gpr_70 = spu__rz_fa(gpr_8, gpr_9, 0x80000000u);
                gpr_69 = spu__rz_fm(gpr_66, gpr_73);
                gpr_71 = spu__rz_fm(gpr_63, gpr_73);
                gpr_67 = spu__rz_fm(gpr_68, gpr_73);
                gpr_64 = spu__rz_fm(gpr_70, gpr_73);
                gpr_77 = spu__rz_fa(gpr_5, gpr_12, 0);
                gpr_76 = spu__rz_fa(gpr_6, gpr_11, 0);
                gpr_75 = spu__rz_fa(gpr_7, gpr_10, 0);
                gpr_74 = spu__rz_fa(gpr_8, gpr_9, 0);
                gpr_62 = spu__rz_fma(gpr_70, gpr_65, gpr_71, 0, 0);
                gpr_61 = spu__rz_fma(gpr_68, gpr_65, gpr_69, 0, 0);
                gpr_60 = spu__rz_fma(gpr_66, gpr_65, gpr_67, 0, 0x80000000u);
                spu__leaf_ls_wr(_ls, gpr_18._u32[0] + 0x0, gpr_77);
                gpr_59 = spu__rz_fma(gpr_63, gpr_65, gpr_64, 0, 0x80000000u);
                spu__leaf_ls_wr(_ls, gpr_18._u32[0] + 0x10, gpr_76);
                spu__leaf_ls_wr(_ls, gpr_18._u32[0] + 0x20, gpr_75);
                spu__leaf_ls_wr(_ls, gpr_18._u32[0] + 0x30, gpr_74);
                gpr_18 = spu_ai(gpr_18, 64);
                spu__leaf_ls_wr(_ls, gpr_17._u32[0] + 0x30, gpr_62);
                spu__leaf_ls_wr(_ls, gpr_17._u32[0] + 0x20, gpr_61);
                spu__leaf_ls_wr(_ls, gpr_17._u32[0] + 0x0, gpr_60);
                spu__leaf_ls_wr(_ls, gpr_17._u32[0] + 0x10, gpr_59);
                gpr_17 = spu_ai(gpr_17, 64);
            }
            if (gpr_20._u32[0] == 0) break;
        }
        """ + flush + """ SPU_DIRECT(ctx, 0x59B0, missed_c1e79dad1a299848_spu_func_000059B0);
"""


def rewrite_d6e8_14538() -> str:
    """Zero-spill native ARM64 NEON fast path for jobmod_d6e8063b8329_e0030_spu_func_00014538
    (Edge Geometry 4x4 vertex transform + frustum clip-code packing).
    Keeps scalar pointers/counters in GPRs, uses lane-dup + fcmgt.4s, and holds
    only 16 live NEON registers across the loop backedge (0 stack spills vs 92)."""
    return r"""        if (__builtin_expect(
                ctx->gpr[8]._u32[0] >= 1u &&
                (ctx->gpr[13]._u32[0] == 0x00010203u && ctx->gpr[13]._u32[1] == 0x00010203u &&
                 ctx->gpr[13]._u32[2] == 0x00010203u && ctx->gpr[13]._u32[3] == 0x00010203u) &&
                (ctx->gpr[12]._u32[0] == 0x04050607u && ctx->gpr[12]._u32[1] == 0x04050607u &&
                 ctx->gpr[12]._u32[2] == 0x04050607u && ctx->gpr[12]._u32[3] == 0x04050607u) &&
                (ctx->gpr[10]._u32[0] == 0x08090A0Bu && ctx->gpr[10]._u32[1] == 0x08090A0Bu &&
                 ctx->gpr[10]._u32[2] == 0x08090A0Bu && ctx->gpr[10]._u32[3] == 0x08090A0Bu) &&
                (ctx->gpr[20]._u32[0] == 0x0C0D0E0Fu && ctx->gpr[20]._u32[1] == 0x0C0D0E0Fu &&
                 ctx->gpr[20]._u32[2] == 0x0C0D0E0Fu && ctx->gpr[20]._u32[3] == 0x0C0D0E0Fu) &&
                (ctx->gpr[19]._u32[0] == 0x80000000u && ctx->gpr[19]._u32[1] == 0x80000000u &&
                 ctx->gpr[19]._u32[2] == 0x80000000u && ctx->gpr[19]._u32[3] == 0x80000000u) &&
                vmaxvq_u8(vorrq_u8(vorrq_u8(spu__shufb_spec(ctx->gpr[9]),
                                            spu__shufb_spec(ctx->gpr[14])),
                                   spu__shufb_spec(ctx->gpr[18]))) == 0, 1)) {
            uint8_t* __restrict__ const _ls = ctx->ls;
            const float32x4_t m0 = vld1q_f32(ctx->gpr[11]._f32);
            const float32x4_t m1 = vld1q_f32(ctx->gpr[16]._f32);
            const float32x4_t m2 = vld1q_f32(ctx->gpr[17]._f32);
            const float32x4_t m3 = vld1q_f32(ctx->gpr[15]._f32);
            const float32x4_t v7 = vld1q_f32(ctx->gpr[7]._f32);
            const uint8x16_t  s9 = spu__shufb_idx(ctx->gpr[9]);
            const uint8x16_t s14 = spu__shufb_idx(ctx->gpr[14]);
            const uint8x16_t s18 = spu__shufb_idx(ctx->gpr[18]);
            const uint16x8_t gbh_w = { 64, 128, 16, 32, 4, 8, 1, 2 };
            const uint16x8_t one16 = vdupq_n_u16(1);

            float32x4_t v28 = vld1q_f32(ctx->gpr[28]._f32);
            float32x4_t v29 = vld1q_f32(ctx->gpr[29]._f32);
            uint8x16_t  v31 = vld1q_u8(ctx->gpr[31]._u8);
            float32x4_t v32 = vld1q_f32(ctx->gpr[32]._f32);
            float32x4_t v27 = vld1q_f32(ctx->gpr[27]._f32);
            uint16x8_t  v36 = vld1q_u16(ctx->gpr[36]._u16);
            float32x4_t v37 = vld1q_f32(ctx->gpr[37]._f32);

            const uint32_t cnt0 = ctx->gpr[8]._u32[0];
            uint32_t cnt = cnt0;
            uint32_t p_out = ctx->gpr[3]._u32[0];
            uint32_t p_in = ctx->gpr[30]._u32[0];
            const uint32_t step_in = ctx->gpr[5]._u32[0];

            for (;;) {
                const uint16_t gb = vaddvq_u16(vmulq_u16(vandq_u16(v36, one16), gbh_w));
                const uint32x4_t v38 = vsetq_lane_u32((uint32_t)gb, vdupq_n_u32(0), 0);
                const float32x4_t v26 = vreinterpretq_f32_u8(vrev32q_u8(vld1q_u8(_ls + (p_in & (SPU_LS_MASK & ~0xFu)))));
                const uint32_t p_wr = (p_out - 16u) & (SPU_LS_MASK & ~0xFu);
                const uint32_t p_rd = p_out & (SPU_LS_MASK & ~0xFu);
                p_out += 16u;
                const float32x4_t v35 = vdupq_laneq_f32(v28, 3);
                const float32x4_t v25 = vfmaq_f32(v37, m1, v32);
                const uint8x16x2_t t31_38 = {{ v31, vreinterpretq_u8_u32(v38) }};
                const uint8x16_t v33 = vqtbl2q_u8(t31_38, s14);
                const float32x4_t v34 = vnegq_f32(v35);
                v31 = vrev32q_u8(vld1q_u8(_ls + p_rd));
                const uint32x4_t v24 = vcgtq_f32(v28, v35);
                const float32x4_t v23 = vdupq_laneq_f32(v26, 0);
                const uint32x4_t v22 = vcgtq_f32(v34, v28);
                const uint8x16x2_t t29_33 = {{ vreinterpretq_u8_f32(v29), v33 }};
                const uint8x16_t v21 = vqtbl2q_u8(t29_33, s18);
                v29 = vmulq_f32(v28, v7);
                v32 = vdupq_laneq_f32(v26, 1);
                v28 = vfmaq_f32(v25, m2, v27);
                const uint8x16x2_t t24_22 = {{ vreinterpretq_u8_u32(v24), vreinterpretq_u8_u32(v22) }};
                v36 = vreinterpretq_u16_u8(vqtbl2q_u8(t24_22, s9));
                v27 = vdupq_laneq_f32(v26, 2);
                v37 = vfmaq_f32(m3, m0, v23);
                vst1q_u8(_ls + p_wr, vrev32q_u8(v21));
                p_in += step_in;
                if (--cnt == 0u) {
                    for (int k = 0; k < 4; k++) {
                        ctx->gpr[3]._u32[k]  += cnt0 * 16u;
                        ctx->gpr[2]._u32[k]   = ctx->gpr[3]._u32[k] - 16u;
                        ctx->gpr[8]._u32[k]  -= cnt0;
                        ctx->gpr[30]._u32[k] += cnt0 * ctx->gpr[5]._u32[k];
                    }
                    vst1q_u8(ctx->gpr[21]._u8, v21);
                    vst1q_u32(ctx->gpr[22]._u32, v22);
                    vst1q_f32(ctx->gpr[23]._f32, v23);
                    vst1q_u32(ctx->gpr[24]._u32, v24);
                    vst1q_f32(ctx->gpr[25]._f32, v25);
                    vst1q_f32(ctx->gpr[26]._f32, v26);
                    vst1q_f32(ctx->gpr[27]._f32, v27);
                    vst1q_f32(ctx->gpr[28]._f32, v28);
                    vst1q_f32(ctx->gpr[29]._f32, v29);
                    vst1q_u8(ctx->gpr[31]._u8, v31);
                    vst1q_f32(ctx->gpr[32]._f32, v32);
                    vst1q_u8(ctx->gpr[33]._u8, v33);
                    vst1q_f32(ctx->gpr[34]._f32, v34);
                    vst1q_f32(ctx->gpr[35]._f32, v35);
                    vst1q_u16(ctx->gpr[36]._u16, v36);
                    vst1q_f32(ctx->gpr[37]._f32, v37);
                    vst1q_u32(ctx->gpr[38]._u32, v38);
                    SPU_RET(ctx);
                }
            }
        }
"""


def build_fast_path(mod: str, addr: str, inner: str) -> str:
    has_direct_call = "spu_drain_call(" in inner
    call_allowed = {"spu_drain_call", "host_depth", "spu_img_restore"}
    for tok in FORBIDDEN:
        if tok in inner and not (has_direct_call and tok in call_allowed):
            raise ValueError(f"{mod}:{addr} contains forbidden token {tok}")
    other_ctx = set(re.findall(r"ctx->([a-zA-Z0-9_]+)", inner)) - {"gpr"}
    if has_direct_call:
        other_ctx -= {"image_id", "host_depth"}
    if other_ctx:
        raise ValueError(f"{mod}:{addr} accesses non-gpr ctx fields: {other_ctx}")
    if "SPU_RET(ctx);" not in inner and "SPU_DIRECT(ctx," not in inner:
        raise ValueError(f"{mod}:{addr} has no SPU_RET/SPU_DIRECT exit")

    regs = sorted({int(x) for x in re.findall(r"ctx->gpr\[(\d+)\]", inner)})
    writes = sorted({int(x) for x in re.findall(r"ctx->gpr\[(\d+)\]\s*=(?!=)", inner)})
    init = "".join(f"        u128 gpr_{r} = ctx->gpr[{r}];\n" for r in regs)
    flush = " ".join(f"ctx->gpr[{r}] = gpr_{r};" for r in writes)
    reload_all = " ".join(f"gpr_{r} = ctx->gpr[{r}];" for r in regs)

    if mod == "missed_c1e79dad1a299848" and addr == "0000525C":
        return rewrite_fft_525c(init, flush)
    if mod == "missed_c1e79dad1a299848" and addr == "000053FC":
        return rewrite_fft_53fc(init, flush)
    if mod == "missed_c1e79dad1a299848" and addr == "00005798":
        return rewrite_fft_5798(init, flush)
    if mod == "missed_c1e79dad1a299848" and addr == "000058E8":
        return rewrite_fft_58e8(init, flush)
    if mod == "jobmod_d6e8063b8329_e0030" and addr == "00014538":
        return rewrite_d6e8_14538()

    if has_direct_call:
        # Flush written hoisted regs before any spu_drain_call line and reload all
        # hoisted regs immediately afterwards so calls see exact architectural state.
        out_lns: list[str] = []
        for ln in inner.splitlines(keepends=True):
            if "spu_drain_call(" in ln:
                out_lns.append(f"        {{ {flush} }}\n")
                out_lns.append(ln)
                out_lns.append(f"        {{ {reload_all} }}\n")
            else:
                out_lns.append(re.sub(r"ctx->gpr\[(\d+)\]", r"gpr_\1", ln))
        fast = "".join(out_lns)
    else:
        fast = re.sub(r"ctx->gpr\[(\d+)\]", r"gpr_\1", inner)
    fast = re.sub(r"\bloc_([0-9A-F]+)\b", r"arm64_rz_loc_\1", fast)
    # Fuse 00013E78's 1-instruction preheader into 00013E80's hot loop so
    # all 78 hoisted gpr_* registers stay live across triangle iterations
    # instead of spilling/reloading 2.2 KB via ctx->gpr[] every iteration!
    if mod == "jobmod_d6e8063b8329_e0030" and addr == "00013E80":
        old_tail = "{ SPU_DIRECT(ctx, 0x13E78, jobmod_d6e8063b8329_e0030_spu_func_00013E78); }"
        if old_tail not in fast:
            raise ValueError(f"{mod}:{addr}: expected 00013E78 backedge missing")
        fast = "\narm64_rz_loc_00013E80:\n" + fast.replace(
            old_tail,
            "{ gpr_52 = spu_shufb(gpr_33, gpr_49, gpr_14); goto arm64_rz_loc_00013E80; }",
        )
    uses_ls = "spu_ls_read128(ctx," in fast or "spu_ls_write128(ctx," in fast
    fast = fast.replace("spu_ls_read128(ctx,", "spu__leaf_ls_rd(_ls,")
    fast = fast.replace("spu_ls_write128(ctx,", "spu__leaf_ls_wr(_ls,")
    fast = NOOP_COPY_RE.sub(r"\1", fast)

    expected_fops = len(re.findall(r"\bspu_(?:" + "|".join(FLOAT_MAP) + r")\(", inner))
    if (mod, addr) in FAST_FLOAT_LEAVES:
        fast_fmap = {
            "fa":    "spu__fast_fa({})",
            "fs":    "spu__fast_fs({})",
            "fm":    "spu__fast_fm({})",
            "fma":   "spu__fast_fma({})",
            "fms":   "spu__fast_fms({})",
            "fnms":  "spu__fast_fnms({})",
            "cuflt": "spu__rz_cuflt({})",
            "csflt": "spu__rz_csflt({})",
            "cfltu": "spu__rz_cfltu({})",
            "cflts": "spu__rz_cflts({})",
        }
        fast, count_fops = FLOAT_RE.subn(lambda m: fast_fmap[m[1]].format(m[2]), fast)
        fast = re.sub(r"\bspu_fcgt\(", "spu__fast_fcgt(", fast)
        fast = re.sub(r"\bspu_frest\(", "spu__fast_frest(", fast)
        fast = re.sub(r"\bspu_fi\(", "spu__fast_fi(", fast)
    else:
        fast, count_fops = FLOAT_RE.subn(lambda m: FLOAT_MAP[m[1]].format(m[2]), fast)
        # In exact leaves, propagate frest/fi taint through Newton-Raphson
        # reciprocal chains (fm, fma/fms/fnms, fa/fs, and data-movement ops)
        # and route tainted float ops through inline branchless bit-exact
        # wide4 / frest_safe helpers (eliminates cold spu__fma_fix / spu__fm_fix /
        # spu__fa_fix traps on 0-lane vectors while staying 100% bit-exact).
        if "spu_frest(" in fast or "spu_fi(" in fast:
            frest_taint: set[str] = set()
            tainted_lines: list[str] = []
            _PROP_OPS = (
                "spu_shufb(", "spu_selb(", "spu_ori(", "spu_rotqby", "spu_shlqby",
                "spu_xor(", "spu_and(", "spu_or(", "spu_andc(", "spu_rotqbi",
            )
            for ln in fast.splitlines(keepends=True):
                if ":\n" in ln or ln.strip().endswith(":") or "spu_drain_call(" in ln:
                    frest_taint.clear()
                    tainted_lines.append(ln)
                    continue
                m_lhs = re.match(r"^\s*(gpr_\d+)\s*=(.*)", ln)
                if not m_lhs:
                    tainted_lines.append(ln)
                    continue
                dst, rhs = m_lhs.group(1), m_lhs.group(2)
                rhs_regs = set(re.findall(r"\bgpr_\d+\b", rhs))
                in_tainted = bool(rhs_regs & frest_taint)
                out_tainted = False
                if "spu_frest(" in rhs or "spu_fi(" in rhs:
                    out_tainted = True
                elif in_tainted:
                    if "spu__rz_fm(" in rhs:
                        ln = ln.replace("spu__rz_fm(", "spu__rz_fm_frest_safe(", 1)
                        out_tainted = True
                    elif "spu__rz_fma(" in rhs:
                        ln = ln.replace("spu__rz_fma(", "spu__rz_fma_wide4(", 1)
                        out_tainted = True
                    elif "spu__rz_fa(" in rhs:
                        ln = ln.replace("spu__rz_fa(", "spu__rz_fa_wide4(", 1)
                        out_tainted = True
                    elif any(op in rhs for op in _PROP_OPS) or re.match(r"^\s*gpr_\d+\s*;\s*$", rhs):
                        out_tainted = True
                if out_tainted:
                    frest_taint.add(dst)
                else:
                    frest_taint.discard(dst)
                tainted_lines.append(ln)
            fast = "".join(tainted_lines)
    if count_fops != expected_fops:
        raise ValueError(f"{mod}:{addr}: float rewrite mismatch {count_fops} != {expected_fops}")

    # Precompute NEON (idx, spec) for loop-invariant shufb control registers
    # (never written before any goto or any of its shufb uses, and no calls).
    has_loop = "goto arm64_rz_loc_" in fast
    shuf_min = 1 if has_loop else 2
    last_goto = 0
    for gm in re.finditer(r"\bgoto\s+\w+\s*;", fast):
        if gm.end() > last_goto:
            last_goto = gm.end()
    first_write: dict[int, int] = {}
    for wm in re.finditer(r"\bgpr_(\d+)\s*=", fast):
        rnum = int(wm.group(1))
        if rnum not in first_write:
            first_write[rnum] = wm.start()
    shuf_counts: dict[int, int] = {}
    shuf_last_use: dict[int, int] = {}
    for m in SHUFB_RE.finditer(fast):
        rc = int(m.group(3))
        shuf_counts[rc] = shuf_counts.get(rc, 0) + 1
        if m.end() > shuf_last_use.get(rc, 0):
            shuf_last_use[rc] = m.end()
    hot_shuf = set() if has_direct_call else {
        rc for rc, cnt in shuf_counts.items()
        if cnt >= shuf_min and first_write.get(rc, len(fast) + 1) > max(last_goto, shuf_last_use[rc])
    }
    inv_shuf2: set[int] = set()
    inv_shuf1: set[int] = set()
    for m in SHUFB_RE.finditer(fast):
        ra, rb, rc = m.group(1), m.group(2), int(m.group(3))
        if rc in hot_shuf:
            if ra == rb:
                inv_shuf1.add(rc)
            else:
                inv_shuf2.add(rc)
    inv_all = sorted(inv_shuf1 | inv_shuf2)
    prep_block = ""
    prep_idx_only = ""
    fast_nospec = ""
    if inv_all:
        def _shuf_sub(m: re.Match[str]) -> str:
            ra, rb, rc = m.group(1), m.group(2), int(m.group(3))
            if rc in hot_shuf:
                if ra == rb:
                    return f"spu__shufb1_pre2({ra}, _sidx1_{rc}, _sspec_{rc})"
                return f"spu__shufb_pre2({ra}, {rb}, _sidx2_{rc}, _sspec_{rc})"
            return m.group(0)
        fast = SHUFB_RE.sub(_shuf_sub, fast)
        preps_spec = [
            f"        const uint8x16_t _sspec_{rc} = spu__shufb_spec(gpr_{rc});\n"
            for rc in inv_all
        ]
        preps_idx = []
        for rc in sorted(inv_shuf2):
            preps_idx.append(f"        const uint8x16_t _sidx2_{rc} = spu__shufb_idx(gpr_{rc});\n")
        for rc in sorted(inv_shuf1):
            preps_idx.append(f"        const uint8x16_t _sidx1_{rc} = spu__shufb_idx1(gpr_{rc});\n")
        prep_idx_only = "".join(preps_idx)
        prep_block = "".join(preps_spec) + prep_idx_only

    # Straight-line local-reuse pass: within a single basic block, when a
    # dynamically computed mask gpr_rc is reused >= 2 times before being
    # overwritten, precompute _lspec/_lidx once right before its first use.
    fast_lines = fast.splitlines(keepends=True)
    n_lines = len(fast_lines)
    bb_break = [
        (":\n" in ln or ln.strip().endswith(":") or "goto " in ln or
         "if (" in ln or "SPU_RET(" in ln or "SPU_DIRECT(" in ln or
         "spu_drain_call(" in ln or "ctx->gpr[" in ln)
        for ln in fast_lines
    ]
    lhs_reg: list[int | None] = []
    for ln in fast_lines:
        lm = re.match(r"^\s*gpr_(\d+)\s*=", ln)
        lhs_reg.append(int(lm.group(1)) if lm else None)
    insert_before: dict[int, list[str]] = {}
    local_uid = 0
    i_ln = 0
    while i_ln < n_lines:
        if bb_break[i_ln]:
            i_ln += 1
            continue
        bb_start = i_ln
        while i_ln < n_lines and not bb_break[i_ln]:
            i_ln += 1
        bb_end = i_ln
        used_rcs: list[int] = []
        for k in range(bb_start, bb_end):
            for sm in SHUFB_RE.finditer(fast_lines[k]):
                rc = int(sm.group(3))
                if rc not in used_rcs:
                    used_rcs.append(rc)
        for rc in used_rcs:
            span_uses: list[tuple[int, str, str]] = []
            def _flush_span() -> None:
                nonlocal local_uid
                if len(span_uses) >= 2:
                    uid = local_uid
                    local_uid += 1
                    first_k = span_uses[0][0]
                    need1 = any(ra == rb for _, ra, rb in span_uses)
                    need2 = any(ra != rb for _, ra, rb in span_uses)
                    decls = [f"        const uint8x16_t _lspec_{uid} = spu__shufb_spec(gpr_{rc});\n"]
                    if need2:
                        decls.append(f"        const uint8x16_t _lidx2_{uid} = spu__shufb_idx(gpr_{rc});\n")
                    if need1:
                        decls.append(f"        const uint8x16_t _lidx1_{uid} = spu__shufb_idx1(gpr_{rc});\n")
                    insert_before.setdefault(first_k, []).extend(decls)
                    def _lsub(m: re.Match[str], _uid: int = uid, _rc: int = rc) -> str:
                        if int(m.group(3)) != _rc:
                            return m.group(0)
                        if m.group(1) == m.group(2):
                            return f"spu__shufb1_pre2({m.group(1)}, _lidx1_{_uid}, _lspec_{_uid})"
                        return f"spu__shufb_pre2({m.group(1)}, {m.group(2)}, _lidx2_{_uid}, _lspec_{_uid})"
                    for k_u in sorted({k for k, _, _ in span_uses}):
                        fast_lines[k_u] = SHUFB_RE.sub(_lsub, fast_lines[k_u])
                span_uses.clear()
            for k in range(bb_start, bb_end):
                for sm in SHUFB_RE.finditer(fast_lines[k]):
                    if int(sm.group(3)) == rc:
                        span_uses.append((k, sm.group(1), sm.group(2)))
                if lhs_reg[k] == rc:
                    _flush_span()
            _flush_span()
    if insert_before:
        out_lines: list[str] = []
        for k, ln in enumerate(fast_lines):
            if k in insert_before:
                out_lines.extend(insert_before[k])
            out_lines.append(ln)
        fast = "".join(out_lines)

    # Zero-spec fast specialization when >= 4 loop-invariant shuffle masks are
    # hoisted: checking once before the loop whether all _sspec_* vectors are 0
    # lets the hot loop drop all _sspec_* live registers (freeing up to 10+
    # ARM64 NEON registers and cutting stack spills) and use 1-op tbl shufb.
    if len(inv_all) >= 4:
        ns_body = fast
        for rc in inv_all:
            ns_body = re.sub(
                rf"spu__shufb_pre2\(([^,]+),\s*([^,]+),\s*_sidx2_{rc},\s*_sspec_{rc}\)",
                rf"spu__shufb_fast(\1, \2, _sidx2_{rc})",
                ns_body,
            )
            ns_body = re.sub(
                rf"spu__shufb1_pre2\(([^,]+),\s*_sidx1_{rc},\s*_sspec_{rc}\)",
                rf"spu__shufb1_fast(\1, _sidx1_{rc})",
                ns_body,
            )
        ns_body = ns_body.replace("arm64_rz_loc_", "arm64_rz_ns_loc_")
        or_expr = f"spu__shufb_spec(gpr_{inv_all[0]})"
        for rc in inv_all[1:]:
            or_expr = f"vorrq_u8({or_expr}, spu__shufb_spec(gpr_{rc}))"
        spec_check = (
            prep_idx_only
            + f"        if (__builtin_expect(vmaxvq_u8({or_expr}) == 0, 1)) {{\n"
            + ns_body
            + "        }\n"
            + "".join(
                f"        const uint8x16_t _sspec_{rc} = spu__shufb_spec(gpr_{rc});\n"
                for rc in inv_all
            )
        )
        body_combined = spec_check + fast
    else:
        body_combined = prep_block + fast

    ways_out = body_combined.count("SPU_RET(ctx);") + body_combined.count("SPU_DIRECT(ctx,")
    if flush:
        body_combined = body_combined.replace("SPU_RET(ctx);", flush + " SPU_RET(ctx);")
        body_combined = body_combined.replace("SPU_DIRECT(ctx,", flush + " SPU_DIRECT(ctx,")
    if body_combined.count("SPU_RET(ctx);") + body_combined.count("SPU_DIRECT(ctx,") != ways_out:
        raise ValueError(f"{mod}:{addr}: exit count changed")

    ls_decl = "        uint8_t* __restrict__ const _ls = ctx->ls;\n" if uses_ls else ""
    return ls_decl + init + body_combined


def wrap_function(mod: str, addr: str, body: str) -> str:
    start = body.index("{") + 1
    inner = body[start:body.rfind("}")]
    fast = build_fast_path(mod, addr, inner)
    tail = body[start:]
    return (
        begin_mark(addr)
        + body[:start]
        + "\n#if defined(__aarch64__) && defined(__ARM_NEON) && !defined(SPU_SCALAR_HELPERS)\n"
        + "    if (__builtin_expect(spu__nv_rz() && g_spu_ls_rdiag == 0 && g_spu_ls_wdiag == 0, 1)) {\n"
        + fast
        + "    }\n#endif\n"
        + fb_mark(addr)
        + tail
        + end_mark(addr)
    )


def process_module(spu_root: Path, mod: str, addrs: list[str], mode: str) -> int:
    path = spu_root / mod / "spu_recomp.c"
    if not path.is_file():
        raise FileNotFoundError(path)
    orig = path.read_text(encoding="utf-8")
    text = orig

    # Strip prelude if present
    if PRELUDE_BEGIN in text:
        a = text.index(PRELUDE_BEGIN)
        b = text.index(PRELUDE_END, a) + len(PRELUDE_END)
        text = text[:a] + text[b:]

    changed = 0
    for addr in addrs:
        bm, em, fm = begin_mark(addr), end_mark(addr), fb_mark(addr)
        sig = f"void {mod}_spu_func_{addr}(spu_context* ctx) {{"
        if bm in text:
            s = text.index(bm)
            e = text.index(em, s) + len(em)
            cur = text[s:e]
            raw_body = sig + cur[cur.index(fm) + len(fm):-len(em)]
        else:
            s = text.index(sig)
            e = text.index("\n}\n", s) + 3
            raw_body = text[s:e]

        new_chunk = raw_body if mode == "restore" else wrap_function(mod, addr, raw_body)
        if text[s:e] != new_chunk:
            changed += 1
        text = text[:s] + new_chunk + text[e:]

    if mode != "restore":
        first = min(text.index(begin_mark(a)) for a in addrs)
        text = text[:first] + PRELUDE + text[first:]

    if mode == "check":
        ok = (text == orig)
        print(f"  {mod}: {'OK' if ok else 'NEEDS UPDATE'} ({len(addrs)} leaves)")
        return 0 if ok else 1
    if text != orig:
        path.write_text(text, encoding="utf-8")
        print(f"  {mod}: updated ({len(addrs)} leaves, {mode})")
    else:
        print(f"  {mod}: already up to date ({len(addrs)} leaves, {mode})")
    return 0


def process_fill_4124(spu_root: Path, mode: str) -> int:
    ok_all = 0
    applied = 0
    for path in sorted(spu_root.glob("jobmod_*/spu_recomp.c")):
        mod = path.parent.name
        orig = path.read_text(encoding="utf-8")
        text = orig
        sig = f"void {mod}_spu_func_00004124(spu_context* ctx) {{"
        if sig not in text:
            continue
        if FILL_BEGIN in text:
            s = text.index(FILL_BEGIN)
            e = text.index(FILL_END, s) + len(FILL_END)
            cur = text[s:e]
            raw_body = sig + cur[cur.index(FILL_FB) + len(FILL_FB):-len(FILL_END)]
        else:
            s = text.index(sig)
            e = text.index("\n}\n", s) + 3
            raw_body = text[s:e]
        inner = raw_body[len(sig) + 1:]
        if hashlib.sha256(inner.replace(mod, "@").encode()).hexdigest() != FILL_4124_SHA256:
            continue
        if mode == "restore":
            new_chunk = raw_body
        else:
            new_chunk = (
                FILL_BEGIN + sig + "\n" + FILL_CODE.replace("@", mod) + FILL_FB
                + raw_body[len(sig):] + FILL_END
            )
        text = text[:s] + new_chunk + text[e:]
        if mode == "check":
            if text != orig:
                ok_all = 1
        elif text != orig:
            path.write_text(text, encoding="utf-8")
            applied += 1
    if mode == "check":
        print(f"  fill_4124 (all 51 jobmods): {'OK' if ok_all == 0 else 'NEEDS UPDATE'}")
    else:
        print(f"  fill_4124 (all 51 jobmods): {mode} updated {applied} file(s)")
    return ok_all


# Native de-pipelined ARM64 NEON kernels for GT6's SPU post-processing module
# (jobmod_bd9e275ac1a1_e0030):
#   - 00006390 (+000064C0 +00006700): 5-tap directional MLAA/AA filter (UDOT + raw BE, 0 spills)
#   - 00006D00 (+00006E88): HDR glare bilinear composite + 256-entry exact rational-weight LUT
BD9E_MOD        = "jobmod_bd9e275ac1a1_e0030"
BD9E_6390_BEGIN = "/* GT6_NATIVE_BD9E_6390_BEGIN */\n"
BD9E_6390_END   = "/* GT6_NATIVE_BD9E_6390_END */\n"
BD9E_6390_FB    = "    /* GT6_NATIVE_BD9E_6390_FALLBACK */\n"
BD9E_6D00_BEGIN = "/* GT6_NATIVE_BD9E_6D00_BEGIN */\n"
BD9E_6D00_END   = "/* GT6_NATIVE_BD9E_6D00_END */\n"
BD9E_6D00_FB    = "    /* GT6_NATIVE_BD9E_6D00_FALLBACK */\n"

BD9E_6390_HELPERS = r"""#if defined(__aarch64__) && defined(__ARM_NEON) && !defined(SPU_SCALAR_HELPERS)
static inline uint32x4_t gt6_bd9e_rd_raw(const uint8_t* __restrict__ ls, uint32_t addr) {
    return vreinterpretq_u32_u8(vld1q_u8(ls + (addr & (SPU_LS_MASK & ~0xFu))));
}
static inline void gt6_bd9e_wr_raw(uint8_t* __restrict__ ls, uint32_t addr, uint32x4_t v) {
    vst1q_u8(ls + (addr & (SPU_LS_MASK & ~0xFu)), vreinterpretq_u8_u32(v));
}
static inline uint32x4_t gt6_bd9e_rd_be32(const uint8_t* __restrict__ ls, uint32_t addr) {
    return vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(ls + (addr & (SPU_LS_MASK & ~0xFu)))));
}
static inline void gt6_bd9e_wr_be32(uint8_t* __restrict__ ls, uint32_t addr, uint32x4_t v) {
    vst1q_u8(ls + (addr & (SPU_LS_MASK & ~0xFu)), vrev32q_u8(vreinterpretq_u8_u32(v)));
}
static inline uint32x4_t gt6_bd9e_luma_raw(uint32x4_t px_raw, uint8x16_t w_argb) {
#if defined(__ARM_FEATURE_DOTPROD)
    return vdotq_u32(vdupq_n_u32(0), vreinterpretq_u8_u32(px_raw), w_argb);
#else
    (void)w_argb;
    const uint32x4_t mff = vdupq_n_u32(0xFFu);
    const uint32x4_t r = vandq_u32(vshrq_n_u32(px_raw, 8), mff);
    const uint32x4_t g = vandq_u32(vshrq_n_u32(px_raw, 16), mff);
    const uint32x4_t b = vshrq_n_u32(px_raw, 24);
    return vaddq_u32(vaddq_u32(r, b), vshlq_n_u32(g, 1));
#endif
}
static inline uint32x4_t gt6_bd9e_sumb_luma_raw(uint32x4_t a_raw, uint32x4_t b_raw, uint8x16_t w_argb) {
    return vsliq_n_u32(gt6_bd9e_luma_raw(a_raw, w_argb), gt6_bd9e_luma_raw(b_raw, w_argb), 16);
}
static inline uint32x4_t gt6_bd9e_clamp63(uint32x4_t x, uint16x8_t lim) {
    return vreinterpretq_u32_u16(vminq_u16(vreinterpretq_u16_u32(x), lim));
}
static inline uint16x8_t gt6_bd9e_box4(uint32x4_t prev, uint32x4_t cur) {
    const uint16x8_t c  = vreinterpretq_u16_u32(cur);
    const uint16x8_t e1 = vreinterpretq_u16_u32(vextq_u32(prev, cur, 1));
    const uint16x8_t e2 = vreinterpretq_u16_u32(vextq_u32(prev, cur, 2));
    const uint16x8_t e3 = vreinterpretq_u16_u32(vextq_u32(prev, cur, 3));
    return vaddq_u16(vaddq_u16(c, e1), vaddq_u16(e2, e3));
}
static inline float32x4_t gt6_bd9e_up_r_raw(uint32x4_t px, uint32x4_t c3f80, uint32x4_t mff00) {
    return vreinterpretq_f32_u32(vbslq_u32(mff00, px, c3f80));
}
static inline float32x4_t gt6_bd9e_up_g_raw(uint32x4_t px, uint32x4_t c3f80, uint32x4_t mff00) {
    return vreinterpretq_f32_u32(vbslq_u32(mff00, vshrq_n_u32(px, 8), c3f80));
}
static inline float32x4_t gt6_bd9e_up_b_raw(uint32x4_t px, uint32x4_t c3f80, uint32x4_t mff00) {
    return vreinterpretq_f32_u32(vbslq_u32(mff00, vshrq_n_u32(px, 16), c3f80));
}
static inline float32x4_t gt6_bd9e_rcp(float32x4_t x) {
    const uint32x4_t z = vceqzq_f32(x);
    const float32x4_t e = vrecpeq_f32(x);
    const uint32x4_t r = vreinterpretq_u32_f32(vmulq_f32(e, vrecpsq_f32(x, e)));
    return vreinterpretq_f32_u32(vbslq_u32(z, vdupq_n_u32(0x7B800000u), r));
}
static inline float32x4_t gt6_bd9e_clamp01(float32x4_t xf) {
    /* Inputs in 00006390 are strictly normal finite floats (< 2^127, never exp=255):
     * fcvtzu #32 saturates <0 -> 0 and >=1.0 -> 0xFFFFFFFF, matching SPU cfltu+cuflt exactly. */
    return vcvtq_n_f32_u32(vcvtq_n_u32_f32(xf, 32), 32);
}
static inline uint32x4_t gt6_bd9e_rotqbii2(uint32x4_t x) {
    return vorrq_u32(vshlq_n_u32(x, 2), vshrq_n_u32(vextq_u32(x, x, 1), 30));
}
static inline uint32x4_t gt6_bd9e_rotqbyi2(uint32x4_t x) {
    return vorrq_u32(vshlq_n_u32(x, 16), vshrq_n_u32(vextq_u32(x, x, 1), 16));
}
static const uint32_t s_gt6_bd9e_6d00_lut[256] = {
    0x41CCF255u, 0x41469C40u, 0x4111B44Eu, 0x40F17E04u, 0x40D38F8Bu, 0x40BF259Du, 0x40B01133u, 0x40A44FE3u,
    0x409ACA68u, 0x4092DB2Fu, 0x408C193Eu, 0x40863E74u, 0x408119F0u, 0x407910D9u, 0x4070DF64u, 0x40697794u,
    0x4062BA62u, 0x405C8F39u, 0x4056E24Du, 0x4051A379u, 0x404CC569u, 0x40483CFDu, 0x404400CDu, 0x404008E2u,
    0x403C4E60u, 0x4038CB62u, 0x40357AC3u, 0x40325809u, 0x402F5F3Eu, 0x402C8CECu, 0x4029DDF8u, 0x40274FA3u,
    0x4024DF77u, 0x40228B3Fu, 0x402050FCu, 0x401E2EE1u, 0x401C234Fu, 0x401A2CCAu, 0x401849F8u, 0x4016799Fu,
    0x4014BA9Au, 0x40130BE7u, 0x40116C8Cu, 0x400FDBACu, 0x400E5878u, 0x400CE230u, 0x400B7820u, 0x400A19A5u,
    0x4008C628u, 0x40077D19u, 0x40063DF3u, 0x4005083Au, 0x4003DB7Du, 0x4002B74Du, 0x40019B47u, 0x4000870Au,
    0x3FFEF47Fu, 0x3FFCE921u, 0x3FFAEB62u, 0x3FF8FAA7u, 0x3FF7166Bu, 0x3FF53E28u, 0x3FF3715Eu, 0x3FF1AF9Cu,
    0x3FEFF870u, 0x3FEE4B70u, 0x3FECA838u, 0x3FEB0E6Du, 0x3FE97DAFu, 0x3FE7F5B0u, 0x3FE67617u, 0x3FE4FE9Bu,
    0x3FE38EF3u, 0x3FE226D9u, 0x3FE0C607u, 0x3FDF6C44u, 0x3FDE194Fu, 0x3FDCCCEEu, 0x3FDB86E8u, 0x3FDA470Du,
    0x3FD90D2Bu, 0x3FD7D90Bu, 0x3FD6AA85u, 0x3FD5816Bu, 0x3FD45D91u, 0x3FD33ED2u, 0x3FD22502u, 0x3FD11000u,
    0x3FCFFFAAu, 0x3FCEF3D5u, 0x3FCDEC66u, 0x3FCCE940u, 0x3FCBEA3Du, 0x3FCAEF44u, 0x3FC9F83Au, 0x3FC904FFu,
    0x3FC8157Eu, 0x3FC7299Bu, 0x3FC6413Eu, 0x3FC55C50u, 0x3FC47AB9u, 0x3FC39C64u, 0x3FC2C13Eu, 0x3FC1E92Eu,
    0x3FC11427u, 0x3FC0420Eu, 0x3FBF72D8u, 0x3FBEA670u, 0x3FBDDCC3u, 0x3FBD15C3u, 0x3FBC5162u, 0x3FBB8F8Cu,
    0x3FBAD034u, 0x3FBA134Bu, 0x3FB958C4u, 0x3FB8A090u, 0x3FB7EAA3u, 0x3FB736F0u, 0x3FB6856Au, 0x3FB5D604u,
    0x3FB528B6u, 0x3FB47D72u, 0x3FB3D42Bu, 0x3FB32CDAu, 0x3FB28775u, 0x3FB1E3EDu, 0x3FB1423Du, 0x3FB0A259u,
    0x3FB00438u, 0x3FAF67D4u, 0x3FAECD1Fu, 0x3FAE3415u, 0x3FAD9CADu, 0x3FAD06DCu, 0x3FAC729Du, 0x3FABDFE8u,
    0x3FAB4EB4u, 0x3FAABEFDu, 0x3FAA30BAu, 0x3FA9A3E4u, 0x3FA91873u, 0x3FA88E64u, 0x3FA805AEu, 0x3FA77E4Bu,
    0x3FA6F836u, 0x3FA67369u, 0x3FA5EFDEu, 0x3FA56D8Fu, 0x3FA4EC77u, 0x3FA46C90u, 0x3FA3EDD7u, 0x3FA37045u,
    0x3FA2F3D5u, 0x3FA27883u, 0x3FA1FE4Au, 0x3FA18526u, 0x3FA10D12u, 0x3FA09607u, 0x3FA02006u, 0x3F9FAB07u,
    0x3F9F3706u, 0x3F9EC402u, 0x3F9E51F4u, 0x3F9DE0D9u, 0x3F9D70AEu, 0x3F9D016Eu, 0x3F9C9318u, 0x3F9C25A5u,
    0x3F9BB914u, 0x3F9B4D60u, 0x3F9AE288u, 0x3F9A7887u, 0x3F9A0F5Bu, 0x3F99A700u, 0x3F993F73u, 0x3F98D8B3u,
    0x3F9872B8u, 0x3F980D86u, 0x3F97A913u, 0x3F974562u, 0x3F96E26Fu, 0x3F968037u, 0x3F961EB7u, 0x3F95BDEDu,
    0x3F955DD5u, 0x3F94FE6Eu, 0x3F949FB6u, 0x3F9441AAu, 0x3F93E449u, 0x3F938790u, 0x3F932B7Bu, 0x3F92D00Au,
    0x3F92753Au, 0x3F921B0Au, 0x3F91C176u, 0x3F91687Eu, 0x3F91101Fu, 0x3F90B856u, 0x3F906123u, 0x3F900A85u,
    0x3F8FB478u, 0x3F8F5EFBu, 0x3F8F0A0Du, 0x3F8EB5AAu, 0x3F8E61D1u, 0x3F8E0E84u, 0x3F8DBBBCu, 0x3F8D697Bu,
    0x3F8D17BEu, 0x3F8CC685u, 0x3F8C75CCu, 0x3F8C2593u, 0x3F8BD5D9u, 0x3F8B869Au, 0x3F8B37D7u, 0x3F8AE98Fu,
    0x3F8A9BBFu, 0x3F8A4E68u, 0x3F8A0185u, 0x3F89B517u, 0x3F89691Cu, 0x3F891D93u, 0x3F88D27Cu, 0x3F8887D6u,
    0x3F883D9Bu, 0x3F87F3CFu, 0x3F87AA6Fu, 0x3F876179u, 0x3F8718EFu, 0x3F86D0CCu, 0x3F868912u, 0x3F8641BEu,
    0x3F85FACDu, 0x3F85B443u, 0x3F856E1Cu, 0x3F852857u, 0x3F84E2F3u, 0x3F849DEFu, 0x3F84594Bu, 0x3F841506u,
    0x3F83D11Fu, 0x3F838D92u, 0x3F834A63u, 0x3F83078Eu, 0x3F82C513u, 0x3F8282F0u, 0x3F824126u, 0x3F81FFB3u,
    0x3F81BE96u, 0x3F817DD0u, 0x3F813D5Eu, 0x3F80FD41u, 0x3F80BD76u, 0x3F807DFDu, 0x3F803ED6u, 0x3F800001u
};
#endif
"""

BD9E_6390_CODE = r"""#if defined(__aarch64__) && defined(__ARM_NEON) && !defined(SPU_SCALAR_HELPERS)
    if (__builtin_expect(spu__nv_rz() && g_spu_ls_rdiag == 0 && g_spu_ls_wdiag == 0 &&
                         ctx->gpr[4]._u32[0] >= 2u, 1)) {
        uint8_t* __restrict__ const ls = ctx->ls;
        const uint32_t p_out0 = ctx->gpr[3]._u32[0] & (SPU_LS_MASK & ~0xFu);
        const uint32_t count  = ctx->gpr[4]._u32[0];
        const uint32_t p5_0   = ctx->gpr[5]._u32[0] & (SPU_LS_MASK & ~0xFu);
        const uint32_t p6_0   = ctx->gpr[6]._u32[0] & (SPU_LS_MASK & ~0xFu);
        const uint32_t p7_0   = ctx->gpr[7]._u32[0] & (SPU_LS_MASK & ~0xFu);
        const uint32_t p8_0   = ctx->gpr[8]._u32[0] & (SPU_LS_MASK & ~0xFu);
        const uint32_t p9_0   = ctx->gpr[9]._u32[0] & (SPU_LS_MASK & ~0xFu);
        const uint32_t p10_0  = ctx->gpr[10]._u32[0] & (SPU_LS_MASK & ~0xFu);
        const uint32_t p11_0  = ctx->gpr[11]._u32[0] & (SPU_LS_MASK & ~0xFu);
        const uint32_t p12_0  = ctx->gpr[12]._u32[0] & (SPU_LS_MASK & ~0xFu);

        const uint8x16_t w_argb = { 0,1,2,1, 0,1,2,1, 0,1,2,1, 0,1,2,1 };
        const uint16x8_t lim63  = vreinterpretq_u16_u32(vdupq_n_u32(0xFFFF003Fu));
        const uint32x4_t c3f80  = vdupq_n_u32(0x3F800000u);
        const uint32x4_t mff00  = vdupq_n_u32(0x0000FF00u);
        const uint32x4_t mffff  = vdupq_n_u32(0x0000FFFFu);
        const uint32x4_t alpha_be = vdupq_n_u32(0x000000FFu);
        const float32x4_t c_1   = vdupq_n_f32(1.0f);
        const float32x4_t c_3   = vdupq_n_f32(3.0f);
        const float32x4_t c_m01 = vreinterpretq_f32_u32(vdupq_n_u32(0xBDCCCCCDu));
        const float32x4_t c_23  = vreinterpretq_f32_u32(vdupq_n_u32(0x3F2AAAABu));

        const uint32x4_t r6_0    = gt6_bd9e_rd_raw(ls, p6_0);
        uint32x4_t       r7_prev = gt6_bd9e_rd_raw(ls, p7_0 - 16u);
        uint32x4_t       r7_cur  = gt6_bd9e_rd_raw(ls, p7_0);
        const uint32x4_t r8_0    = gt6_bd9e_rd_raw(ls, p8_0);
        const uint32x4_t vavg_0  = vreinterpretq_u32_u8(vrhaddq_u8(vreinterpretq_u8_u32(r6_0), vreinterpretq_u8_u32(r8_0)));
        const uint32x4_t vdiff_0 = vreinterpretq_u32_u8(vabdq_u8(vreinterpretq_u8_u32(vavg_0), vreinterpretq_u8_u32(r7_cur)));
        const uint32x4_t v0      = gt6_bd9e_clamp63(vsliq_n_u32(gt6_bd9e_luma_raw(vdiff_0, w_argb),
                                                                gt6_bd9e_luma_raw(r7_cur, w_argb), 16), lim63);

        const uint32x4_t r6_1    = gt6_bd9e_rd_raw(ls, p6_0 + 16u);
        uint32x4_t       r7_nxt  = gt6_bd9e_rd_raw(ls, p7_0 + 16u);
        const uint32x4_t r8_1    = gt6_bd9e_rd_raw(ls, p8_0 + 16u);
        const uint32x4_t vavg_1  = vreinterpretq_u32_u8(vrhaddq_u8(vreinterpretq_u8_u32(r6_1), vreinterpretq_u8_u32(r8_1)));
        const uint32x4_t vdiff_1 = vreinterpretq_u32_u8(vabdq_u8(vreinterpretq_u8_u32(vavg_1), vreinterpretq_u8_u32(r7_nxt)));
        uint32x4_t       v_prev  = gt6_bd9e_clamp63(vsliq_n_u32(gt6_bd9e_luma_raw(vdiff_1, w_argb),
                                                                gt6_bd9e_luma_raw(r7_nxt, w_argb), 16), lim63);

        uint16x8_t h0 = vdupq_n_u16(0);
        uint16x8_t h1 = vdupq_n_u16(0);
        uint16x8_t h2 = gt6_bd9e_box4(vdupq_n_u32(0), v0);
        uint16x8_t h3 = gt6_bd9e_box4(v0, v_prev);
        uint16x8_t acc_h = vaddq_u16(h2, h3);

        uint32x4_t r10_prev = gt6_bd9e_rd_raw(ls, p10_0 - 16u);
        uint32x4_t r10_cur  = gt6_bd9e_rd_raw(ls, p10_0);

        const uint32_t span0 = count * 16u;
        const uint32_t span1 = (count + 1u) * 16u;
        const uint32_t span2 = (count + 2u) * 16u;
        const int linear_ok = (count <= 16380u &&
            p_out0 + span0 <= SPU_LS_SIZE && p5_0 + span0 <= SPU_LS_SIZE &&
            p9_0 + span0 <= SPU_LS_SIZE && p11_0 + span0 <= SPU_LS_SIZE &&
            p12_0 + span0 <= SPU_LS_SIZE && p6_0 + span2 <= SPU_LS_SIZE &&
            p8_0 + span2 <= SPU_LS_SIZE && p7_0 >= 16u && p7_0 + span2 <= SPU_LS_SIZE &&
            p10_0 >= 16u && p10_0 + span1 <= SPU_LS_SIZE);

        if (__builtin_expect(linear_ok, 1)) {
            uint8_t*       __restrict__ q_out = ls + p_out0;
            const uint8_t* __restrict__ q5    = ls + p5_0;
            const uint8_t* __restrict__ q6    = ls + p6_0;
            const uint8_t* __restrict__ q7_2  = ls + p7_0 + 32u;
            const uint8_t* __restrict__ q8    = ls + p8_0;
            const uint8_t* __restrict__ q9    = ls + p9_0;
            const uint8_t* __restrict__ q10_1 = ls + p10_0 + 16u;
            uint8_t*       __restrict__ q11   = ls + p11_0;
            uint8_t*       __restrict__ q12   = ls + p12_0;

            for (uint32_t k = 0; k < count; k++) {
                const uint32_t off = k * 16u;
                const uint32x4_t r10_nxt = vreinterpretq_u32_u8(vld1q_u8(q10_1 + off));
                const uint32x4_t r10_l   = vextq_u32(r10_prev, r10_cur, 3);
                const uint32x4_t r10_r   = vextq_u32(r10_cur, r10_nxt, 1);
                const uint8x16_t r10_avg = vrhaddq_u8(vreinterpretq_u8_u32(r10_l), vreinterpretq_u8_u32(r10_r));
                const uint32x4_t r10_dif = vreinterpretq_u32_u8(vabdq_u8(r10_avg, vreinterpretq_u8_u32(r10_cur)));
                const uint32x4_t eh      = gt6_bd9e_clamp63(gt6_bd9e_sumb_luma_raw(r10_dif, r10_cur, w_argb), lim63);
                const uint16x8_t old_r11 = vreinterpretq_u16_u8(vrev32q_u8(vld1q_u8(q11 + off)));
                const uint16x8_t old_r12 = vreinterpretq_u16_u8(vrev32q_u8(vld1q_u8(q12 + off)));
                const uint32x4_t sum_v   = vreinterpretq_u32_u16(vaddq_u16(vsubq_u16(old_r12, old_r11), vreinterpretq_u16_u32(eh)));
                vst1q_u8(q11 + off, vrev32q_u8(vreinterpretq_u8_u32(eh)));
                vst1q_u8(q12 + off, vrev32q_u8(vreinterpretq_u8_u32(sum_v)));
                r10_prev = r10_cur;
                r10_cur  = r10_nxt;

                /* Reload r6_cur/r8_cur from L1D (warmed 2 iters ago) to keep loop-carried
                 * vector pressure at 11 NEON regs -> zero stack spills on ARM64! */
                const uint32x4_t r6_cur   = vreinterpretq_u32_u8(vld1q_u8(q6 + off));
                const uint32x4_t r8_cur   = vreinterpretq_u32_u8(vld1q_u8(q8 + off));
                const uint32x4_t vavg_cur = vreinterpretq_u32_u8(vrhaddq_u8(vreinterpretq_u8_u32(r6_cur), vreinterpretq_u8_u32(r8_cur)));
                const uint32x4_t vdiff_cur = vreinterpretq_u32_u8(vabdq_u8(vreinterpretq_u8_u32(vavg_cur), vreinterpretq_u8_u32(r7_cur)));
                const uint32x4_t luma_c   = gt6_bd9e_luma_raw(r7_cur, w_argb);

                const uint32x4_t sum_h   = vreinterpretq_u32_u16(acc_h);
                const uint32x4_t cond_hv = vcgtq_u32(vandq_u32(sum_v, mffff), vandq_u32(sum_h, mffff));

                const uint32x4_t r7_l1   = vextq_u32(r7_prev, r7_cur, 3);
                const uint32x4_t r7_r1   = vextq_u32(r7_cur, r7_nxt, 1);
                const uint32x4_t p_a     = vbslq_u32(cond_hv, r7_r1, r8_cur);
                const uint32x4_t p_b     = vbslq_u32(cond_hv, r7_l1, r6_cur);
                const uint32x4_t sum_sel = vbslq_u32(cond_hv, sum_v, sum_h);

                const uint32x4_t luma_ab6 = vshlq_n_u32(gt6_bd9e_sumb_luma_raw(p_a, p_b, w_argb), 6);
                const uint32x4_t luma_c6  = vshlq_n_u32(vsliq_n_u32(luma_c, luma_c, 16), 6);
                const uint32x4_t d_ab     = vreinterpretq_u32_u8(vabdq_u8(vreinterpretq_u8_u32(luma_ab6),
                                                                          vreinterpretq_u8_u32(luma_c6)));
                const uint32x4_t d_ab_sw  = gt6_bd9e_rotqbyi2(d_ab);
                const uint32x4_t pick_b   = vcgtq_u32(d_ab, d_ab_sw);
                const uint32x4_t p_dir    = vbslq_u32(pick_b, p_b, p_a);
                const uint32x4_t d_max    = vbslq_u32(pick_b, d_ab, d_ab_sw);
                const uint32x4_t d_avg    = vreinterpretq_u32_u8(vabdq_u8(vreinterpretq_u8_u32(gt6_bd9e_rotqbii2(sum_sel)),
                                                                          vreinterpretq_u8_u32(luma_c6)));
                const float32x4_t t1      = gt6_bd9e_clamp01(vmulq_f32(gt6_bd9e_rcp(vcvtq_n_f32_u32(d_max, 32)),
                                                                       vcvtq_n_f32_u32(d_avg, 32)));

                const uint32x4_t h_avg  = vreinterpretq_u32_u8(vrhaddq_u8(vreinterpretq_u8_u32(r7_l1), vreinterpretq_u8_u32(r7_r1)));
                const uint32x4_t h_diff = vreinterpretq_u32_u8(vabdq_u8(vreinterpretq_u8_u32(h_avg), vreinterpretq_u8_u32(r7_cur)));
                const uint32x4_t vh_lum = gt6_bd9e_sumb_luma_raw(vdiff_cur, h_diff, w_argb);
                const uint32x4_t vh_sw  = gt6_bd9e_rotqbyi2(vh_lum);
                const uint32x4_t use_h  = vcgtq_u32(vh_sw, vh_lum);

                const uint32x4_t r5_cur = vreinterpretq_u32_u8(vld1q_u8(q5 + off));
                const uint32x4_t r9_cur = vreinterpretq_u32_u8(vld1q_u8(q9 + off));
                const uint32x4_t r7_l2  = vextq_u32(r7_prev, r7_cur, 2);
                const uint32x4_t r7_r2  = vextq_u32(r7_cur, r7_nxt, 2);
                const uint32x4_t c1     = vbslq_u32(use_h, h_avg, vavg_cur);
                const uint32x4_t c2a    = vbslq_u32(use_h, r7_l2, r5_cur);
                const uint32x4_t c2b    = vbslq_u32(use_h, r7_r2, r9_cur);
                const uint32x4_t p_blur = vreinterpretq_u32_u8(
                    vrhaddq_u8(vreinterpretq_u8_u32(c1),
                               vrhaddq_u8(vreinterpretq_u8_u32(c2a), vreinterpretq_u8_u32(c2b))));

                const uint32x4_t vh_sel = vbslq_u32(use_h, vh_sw, vh_lum);
                const float32x4_t w_num = vfmaq_f32(c_m01, vcvtq_n_f32_u32(vh_sel, 26), c_3);
                const float32x4_t w_den = vcvtq_n_f32_u32(gt6_bd9e_luma_raw(p_blur, w_argb), 10);
                const float32x4_t t2    = vmulq_f32(gt6_bd9e_clamp01(vmulq_f32(w_num, gt6_bd9e_rcp(w_den))), c_23);

                const float32x4_t t3 = gt6_bd9e_clamp01(vsubq_f32(vcvtq_n_f32_u32(vandq_u32(sum_sel, mffff), 9), c_1));
                /* Algebraic 2-weight blend: b2 + (b1-b2)*t3 == c + (p_dir-c)*(t1*t3) + (p_blur-c)*(t2*(1-t3)) */
                const float32x4_t w1 = vmulq_f32(t1, t3);
                const float32x4_t w2 = vmulq_f32(t2, vsubq_f32(c_1, t3));

                const float32x4_t cR = gt6_bd9e_up_r_raw(r7_cur, c3f80, mff00);
                const uint32x4_t  oR = vreinterpretq_u32_f32(vfmaq_f32(
                    vfmaq_f32(cR, vsubq_f32(gt6_bd9e_up_r_raw(p_dir,  c3f80, mff00), cR), w1),
                    vsubq_f32(gt6_bd9e_up_r_raw(p_blur, c3f80, mff00), cR), w2));

                const float32x4_t cG = gt6_bd9e_up_g_raw(r7_cur, c3f80, mff00);
                const uint32x4_t  oG = vreinterpretq_u32_f32(vfmaq_f32(
                    vfmaq_f32(cG, vsubq_f32(gt6_bd9e_up_g_raw(p_dir,  c3f80, mff00), cG), w1),
                    vsubq_f32(gt6_bd9e_up_g_raw(p_blur, c3f80, mff00), cG), w2));

                const float32x4_t cB = gt6_bd9e_up_b_raw(r7_cur, c3f80, mff00);
                const uint32x4_t  oB = vreinterpretq_u32_f32(vfmaq_f32(
                    vfmaq_f32(cB, vsubq_f32(gt6_bd9e_up_b_raw(p_dir,  c3f80, mff00), cB), w1),
                    vsubq_f32(gt6_bd9e_up_b_raw(p_blur, c3f80, mff00), cB), w2));

                const uint32x4_t out_raw = vorrq_u32(alpha_be,
                                           vorrq_u32(vandq_u32(oR, mff00),
                                           vorrq_u32(vshlq_n_u32(vandq_u32(oG, mff00), 8),
                                                     vshlq_n_u32(vandq_u32(oB, mff00), 16))));
                vst1q_u8(q_out + off, vreinterpretq_u8_u32(out_raw));

                r7_prev = r7_cur; r7_cur = r7_nxt;

                const uint32x4_t r6_2   = vreinterpretq_u32_u8(vld1q_u8(q6 + off + 32u));
                r7_nxt                  = vreinterpretq_u32_u8(vld1q_u8(q7_2 + off));
                const uint32x4_t r8_2   = vreinterpretq_u32_u8(vld1q_u8(q8 + off + 32u));
                const uint32x4_t vavg2  = vreinterpretq_u32_u8(vrhaddq_u8(vreinterpretq_u8_u32(r6_2), vreinterpretq_u8_u32(r8_2)));
                const uint32x4_t vdiff2 = vreinterpretq_u32_u8(vabdq_u8(vreinterpretq_u8_u32(vavg2), vreinterpretq_u8_u32(r7_nxt)));
                const uint32x4_t vk1    = gt6_bd9e_clamp63(vsliq_n_u32(gt6_bd9e_luma_raw(vdiff2, w_argb),
                                                                       gt6_bd9e_luma_raw(r7_nxt, w_argb), 16), lim63);
                const uint16x8_t sk1    = gt6_bd9e_box4(v_prev, vk1);
                acc_h = vaddq_u16(vsubq_u16(acc_h, h0), sk1);
                h0 = h1; h1 = h2; h2 = h3; h3 = sk1;
                v_prev = vk1;
            }
            SPU_RET(ctx);
        }

        uint32x4_t r6_cur = r6_0, r8_cur = r8_0, vavg_cur = vavg_0, vdiff_cur = vdiff_0;
        uint32x4_t r6_nxt = r6_1, r8_nxt = r8_1, vavg_nxt = vavg_1, vdiff_nxt = vdiff_1;
        uint32x4_t luma_c = gt6_bd9e_luma_raw(r7_cur, w_argb);
        uint32x4_t luma_nxt = gt6_bd9e_luma_raw(r7_nxt, w_argb);

        for (uint32_t k = 0; k < count; k++) {
            const uint32_t off = k * 16u;
            const uint32x4_t r10_nxt = gt6_bd9e_rd_raw(ls, p10_0 + off + 16u);
            const uint32x4_t r10_l   = vextq_u32(r10_prev, r10_cur, 3);
            const uint32x4_t r10_r   = vextq_u32(r10_cur, r10_nxt, 1);
            const uint8x16_t r10_avg = vrhaddq_u8(vreinterpretq_u8_u32(r10_l), vreinterpretq_u8_u32(r10_r));
            const uint32x4_t r10_dif = vreinterpretq_u32_u8(vabdq_u8(r10_avg, vreinterpretq_u8_u32(r10_cur)));
            const uint32x4_t eh      = gt6_bd9e_clamp63(gt6_bd9e_sumb_luma_raw(r10_dif, r10_cur, w_argb), lim63);
            const uint16x8_t old_r11 = vreinterpretq_u16_u32(gt6_bd9e_rd_be32(ls, p11_0 + off));
            const uint16x8_t old_r12 = vreinterpretq_u16_u32(gt6_bd9e_rd_be32(ls, p12_0 + off));
            const uint32x4_t sum_v   = vreinterpretq_u32_u16(vaddq_u16(vsubq_u16(old_r12, old_r11), vreinterpretq_u16_u32(eh)));
            gt6_bd9e_wr_be32(ls, p11_0 + off, eh);
            gt6_bd9e_wr_be32(ls, p12_0 + off, sum_v);
            r10_prev = r10_cur;
            r10_cur  = r10_nxt;

            const uint32x4_t sum_h   = vreinterpretq_u32_u16(acc_h);
            const uint32x4_t cond_hv = vcgtq_u32(vandq_u32(sum_v, mffff), vandq_u32(sum_h, mffff));

            const uint32x4_t r7_l1   = vextq_u32(r7_prev, r7_cur, 3);
            const uint32x4_t r7_r1   = vextq_u32(r7_cur, r7_nxt, 1);
            const uint32x4_t p_a     = vbslq_u32(cond_hv, r7_r1, r8_cur);
            const uint32x4_t p_b     = vbslq_u32(cond_hv, r7_l1, r6_cur);
            const uint32x4_t sum_sel = vbslq_u32(cond_hv, sum_v, sum_h);

            const uint32x4_t luma_ab6 = vshlq_n_u32(gt6_bd9e_sumb_luma_raw(p_a, p_b, w_argb), 6);
            const uint32x4_t luma_c6  = vshlq_n_u32(vsliq_n_u32(luma_c, luma_c, 16), 6);
            const uint32x4_t d_ab     = vreinterpretq_u32_u8(vabdq_u8(vreinterpretq_u8_u32(luma_ab6),
                                                                      vreinterpretq_u8_u32(luma_c6)));
            const uint32x4_t d_ab_sw  = gt6_bd9e_rotqbyi2(d_ab);
            const uint32x4_t pick_b   = vcgtq_u32(d_ab, d_ab_sw);
            const uint32x4_t p_dir    = vbslq_u32(pick_b, p_b, p_a);
            const uint32x4_t d_max    = vbslq_u32(pick_b, d_ab, d_ab_sw);
            const uint32x4_t d_avg    = vreinterpretq_u32_u8(vabdq_u8(vreinterpretq_u8_u32(gt6_bd9e_rotqbii2(sum_sel)),
                                                                      vreinterpretq_u8_u32(luma_c6)));
            const float32x4_t t1      = gt6_bd9e_clamp01(vmulq_f32(gt6_bd9e_rcp(vcvtq_n_f32_u32(d_max, 32)),
                                                                   vcvtq_n_f32_u32(d_avg, 32)));

            const uint32x4_t h_avg  = vreinterpretq_u32_u8(vrhaddq_u8(vreinterpretq_u8_u32(r7_l1), vreinterpretq_u8_u32(r7_r1)));
            const uint32x4_t h_diff = vreinterpretq_u32_u8(vabdq_u8(vreinterpretq_u8_u32(h_avg), vreinterpretq_u8_u32(r7_cur)));
            const uint32x4_t vh_lum = gt6_bd9e_sumb_luma_raw(vdiff_cur, h_diff, w_argb);
            const uint32x4_t vh_sw  = gt6_bd9e_rotqbyi2(vh_lum);
            const uint32x4_t use_h  = vcgtq_u32(vh_sw, vh_lum);

            const uint32x4_t r5_cur = gt6_bd9e_rd_raw(ls, p5_0 + off);
            const uint32x4_t r9_cur = gt6_bd9e_rd_raw(ls, p9_0 + off);
            const uint32x4_t r7_l2  = vextq_u32(r7_prev, r7_cur, 2);
            const uint32x4_t r7_r2  = vextq_u32(r7_cur, r7_nxt, 2);
            const uint32x4_t c1     = vbslq_u32(use_h, h_avg, vavg_cur);
            const uint32x4_t c2a    = vbslq_u32(use_h, r7_l2, r5_cur);
            const uint32x4_t c2b    = vbslq_u32(use_h, r7_r2, r9_cur);
            const uint32x4_t p_blur = vreinterpretq_u32_u8(
                vrhaddq_u8(vreinterpretq_u8_u32(c1),
                           vrhaddq_u8(vreinterpretq_u8_u32(c2a), vreinterpretq_u8_u32(c2b))));

            const uint32x4_t vh_sel = vbslq_u32(use_h, vh_sw, vh_lum);
            const float32x4_t w_num = vfmaq_f32(c_m01, vcvtq_n_f32_u32(vh_sel, 26), c_3);
            const float32x4_t w_den = vcvtq_n_f32_u32(gt6_bd9e_luma_raw(p_blur, w_argb), 10);
            const float32x4_t t2    = vmulq_f32(gt6_bd9e_clamp01(vmulq_f32(w_num, gt6_bd9e_rcp(w_den))), c_23);

            const float32x4_t t3 = gt6_bd9e_clamp01(vsubq_f32(vcvtq_n_f32_u32(vandq_u32(sum_sel, mffff), 9), c_1));

            const float32x4_t cR  = gt6_bd9e_up_r_raw(r7_cur, c3f80, mff00);
            const float32x4_t b1R = vfmaq_f32(cR, vsubq_f32(gt6_bd9e_up_r_raw(p_dir,  c3f80, mff00), cR), t1);
            const float32x4_t b2R = vfmaq_f32(cR, vsubq_f32(gt6_bd9e_up_r_raw(p_blur, c3f80, mff00), cR), t2);
            const uint32x4_t  oR  = vreinterpretq_u32_f32(vfmaq_f32(b2R, vsubq_f32(b1R, b2R), t3));

            const float32x4_t cG  = gt6_bd9e_up_g_raw(r7_cur, c3f80, mff00);
            const float32x4_t b1G = vfmaq_f32(cG, vsubq_f32(gt6_bd9e_up_g_raw(p_dir,  c3f80, mff00), cG), t1);
            const float32x4_t b2G = vfmaq_f32(cG, vsubq_f32(gt6_bd9e_up_g_raw(p_blur, c3f80, mff00), cG), t2);
            const uint32x4_t  oG  = vreinterpretq_u32_f32(vfmaq_f32(b2G, vsubq_f32(b1G, b2G), t3));

            const float32x4_t cB  = gt6_bd9e_up_b_raw(r7_cur, c3f80, mff00);
            const float32x4_t b1B = vfmaq_f32(cB, vsubq_f32(gt6_bd9e_up_b_raw(p_dir,  c3f80, mff00), cB), t1);
            const float32x4_t b2B = vfmaq_f32(cB, vsubq_f32(gt6_bd9e_up_b_raw(p_blur, c3f80, mff00), cB), t2);
            const uint32x4_t  oB  = vreinterpretq_u32_f32(vfmaq_f32(b2B, vsubq_f32(b1B, b2B), t3));

            const uint32x4_t out_raw = vorrq_u32(alpha_be,
                                       vorrq_u32(vandq_u32(oR, mff00),
                                       vorrq_u32(vshlq_n_u32(vandq_u32(oG, mff00), 8),
                                                 vshlq_n_u32(vandq_u32(oB, mff00), 16))));
            gt6_bd9e_wr_raw(ls, p_out0 + off, out_raw);

            r6_cur = r6_nxt; r7_prev = r7_cur; r7_cur = r7_nxt; r8_cur = r8_nxt;
            vavg_cur = vavg_nxt; vdiff_cur = vdiff_nxt; luma_c = luma_nxt;

            r6_nxt = gt6_bd9e_rd_raw(ls, p6_0 + off + 32u);
            r7_nxt = gt6_bd9e_rd_raw(ls, p7_0 + off + 32u);
            r8_nxt = gt6_bd9e_rd_raw(ls, p8_0 + off + 32u);
            vavg_nxt  = vreinterpretq_u32_u8(vrhaddq_u8(vreinterpretq_u8_u32(r6_nxt), vreinterpretq_u8_u32(r8_nxt)));
            vdiff_nxt = vreinterpretq_u32_u8(vabdq_u8(vreinterpretq_u8_u32(vavg_nxt), vreinterpretq_u8_u32(r7_nxt)));
            luma_nxt  = gt6_bd9e_luma_raw(r7_nxt, w_argb);
            const uint32x4_t vk1 = gt6_bd9e_clamp63(vsliq_n_u32(gt6_bd9e_luma_raw(vdiff_nxt, w_argb), luma_nxt, 16), lim63);
            const uint16x8_t sk1 = gt6_bd9e_box4(v_prev, vk1);
            acc_h = vaddq_u16(vsubq_u16(acc_h, h0), sk1);
            h0 = h1; h1 = h2; h2 = h3; h3 = sk1;
            v_prev = vk1;
        }
        SPU_RET(ctx);
    }
#endif
"""

BD9E_6D00_CODE = r"""#if defined(__aarch64__) && defined(__ARM_NEON) && !defined(SPU_SCALAR_HELPERS)
    if (__builtin_expect(spu__nv_rz() && g_spu_ls_rdiag == 0 && g_spu_ls_wdiag == 0 &&
                         ctx->gpr[4]._u32[0] >= 1u, 1)) {
        uint8_t* __restrict__ const ls = ctx->ls;
        uint32_t p_io = ctx->gpr[3]._u32[0] & (SPU_LS_MASK & ~0xFu);
        uint32_t count = ctx->gpr[4]._u32[0];
        const uint32_t r5 = ctx->gpr[5]._u32[0];
        const uint32_t r35 = r5 + 16u;
        const uint32_t r6 = ctx->gpr[6]._u32[0];
        const uint32_t r40 = r6 + 16u;

        const float32x4_t y_in = vld1q_f32(ctx->gpr[9]._f32);
        const float32x4_t c128 = vdupq_n_f32(128.0f);
        const float32x4_t c129 = vdupq_n_f32(129.0f);
        const float32x4_t v36  = vmulq_f32(y_in, c128);
        const float32x4_t v23  = vmulq_f32(y_in, c129);
        const float32x4_t v29  = vsubq_f32(c128, v36);
        const float32x4_t v30  = vsubq_f32(c129, v23);
        const float32x4_t neg_v29 = vnegq_f32(v29);
        const float32x4_t neg_v36 = vnegq_f32(v36);
        const float32x4_t neg_c34 = vnegq_f32(vreinterpretq_f32_u32(vdupq_n_u32(0x3F800001u)));
        const uint32x4_t c3f80 = vdupq_n_u32(0x3F800000u);
        const uint32x4_t mff00 = vdupq_n_u32(0x0000FF00u);
        const uint32x4_t m00ff = vdupq_n_u32(0x000000FFu);
        const uint8x16_t m60   = vdupq_n_u8(0x60u);
        const uint8x16_t idx_11 = { 0, 1, 2, 3,  0, 1, 255, 3,  0, 1, 255, 2,  0, 1, 255, 1 };
        const uint8x16_t idx_12 = { 15,255,255,255,  5, 6,255,255,  9,10,255,255,  13,14,255,255 };
        const uint8x16_t idx_13 = { 1, 1, 1, 1,  5, 5, 5, 5,  9, 9, 9, 9,  13,13,13,13 };
        const uint32x4_t v_step = vld1q_u32(ctx->gpr[8]._u32);
        uint32x4_t coord = vld1q_u32(ctx->gpr[7]._u32);
        const int pio_linear = (count <= 16384u && p_io + count * 16u <= SPU_LS_SIZE);

        /* 2x unrolled linear loop saturates Apple Silicon's 4 wide NEON pipes and
         * overlaps the coord -> umov -> ldr -> vqtbl2 dependency chains. */
        if (__builtin_expect(pio_linear, 1)) {
            uint8_t* __restrict__ p_px = ls + p_io;
            while (count >= 2u) {
                const uint32x4_t c0 = vaddq_u32(vreinterpretq_u32_u8(vqtbl1q_u8(vreinterpretq_u8_u32(coord), idx_11)), v_step);
                const uint32x4_t c1 = vaddq_u32(vreinterpretq_u32_u8(vqtbl1q_u8(vreinterpretq_u8_u32(c0), idx_11)), v_step);
                coord = c1;
                const uint8x16_t cb0 = vreinterpretq_u8_u32(c0);
                const uint8x16_t cb1 = vreinterpretq_u8_u32(c1);
                const uint32_t idx0 = (((uint32_t)vgetq_lane_u8(cb0, 7) << 8) | (uint32_t)vgetq_lane_u8(cb0, 11)) << 4;
                const uint32_t idx1 = (((uint32_t)vgetq_lane_u8(cb1, 7) << 8) | (uint32_t)vgetq_lane_u8(cb1, 11)) << 4;

                const uint8x16x2_t row0a = {{ vld1q_u8(ls + ((r5  + idx0) & (SPU_LS_MASK & ~0xFu))),
                                              vld1q_u8(ls + ((r35 + idx0) & (SPU_LS_MASK & ~0xFu))) }};
                const uint8x16x2_t row1a = {{ vld1q_u8(ls + ((r6  + idx0) & (SPU_LS_MASK & ~0xFu))),
                                              vld1q_u8(ls + ((r40 + idx0) & (SPU_LS_MASK & ~0xFu))) }};
                const uint32x4_t r67a  = vshlq_n_u32(vreinterpretq_u32_u8(vqtbl1q_u8(cb0, idx_12)), 2);
                const uint32x4_t r68a  = vreinterpretq_u32_u8(vqtbl1q_u8(vreinterpretq_u8_u32(r67a), idx_13));
                const uint32x4_t r63a  = vorrq_u32(vshlq_n_u32(r68a, 2), vshrq_n_u32(vextq_u32(r68a, vdupq_n_u32(0), 1), 30));
                const uint8x16_t sh0a  = vbicq_u8(vreinterpretq_u8_u32(vaddq_u32(vdupq_n_u32(0x00010203u), r63a)), m60);
                const uint8x16_t sh1a  = vbicq_u8(vreinterpretq_u8_u32(vaddq_u32(vdupq_n_u32(0x04050607u), r63a)), m60);
                const uint32x4_t s00a  = vreinterpretq_u32_u8(vqtbl2q_u8(row0a, sh0a));
                const uint32x4_t s01a  = vreinterpretq_u32_u8(vqtbl2q_u8(row0a, sh1a));
                const uint32x4_t s10a  = vreinterpretq_u32_u8(vqtbl2q_u8(row1a, sh0a));
                const uint32x4_t s11a  = vreinterpretq_u32_u8(vqtbl2q_u8(row1a, sh1a));
                const float32x4_t fxa  = vreinterpretq_f32_u32(vbslq_u32(mff00, vshlq_n_u32(r67a, 8), c3f80));
                const float32x4_t w00a = vfmsq_f32(v30, fxa, v29);
                const float32x4_t w01a = vfmaq_f32(neg_v29, fxa, v29);
                const float32x4_t w10a = vfmsq_f32(v23, fxa, v36);
                const float32x4_t w11a = vfmaq_f32(neg_v36, fxa, v36);
                const uint32x4_t pxa   = vreinterpretq_u32_u8(vld1q_u8(p_px));
                const float32x4_t wa   = vreinterpretq_f32_u32((uint32x4_t){
                    s_gt6_bd9e_6d00_lut[p_px[0]], s_gt6_bd9e_6d00_lut[p_px[4]],
                    s_gt6_bd9e_6d00_lut[p_px[8]], s_gt6_bd9e_6d00_lut[p_px[12]]
                });
                const float32x4_t base_a = vsubq_f32(neg_c34, wa);
                const float32x4_t oGa = vfmaq_f32(vfmaq_f32(vfmaq_f32(vfmaq_f32(vfmaq_f32(base_a,
                    w00a, vreinterpretq_f32_u32(vbslq_u32(mff00, s00a, c3f80))),
                    w01a, vreinterpretq_f32_u32(vbslq_u32(mff00, s01a, c3f80))),
                    w10a, vreinterpretq_f32_u32(vbslq_u32(mff00, s10a, c3f80))),
                    w11a, vreinterpretq_f32_u32(vbslq_u32(mff00, s11a, c3f80))),
                    vreinterpretq_f32_u32(vbslq_u32(mff00, vshrq_n_u32(pxa, 8), c3f80)), wa);
                const float32x4_t oRa = vfmaq_f32(vfmaq_f32(vfmaq_f32(vfmaq_f32(vfmaq_f32(base_a,
                    w00a, vreinterpretq_f32_u32(vbslq_u32(mff00, vshrq_n_u32(s00a, 8), c3f80))),
                    w01a, vreinterpretq_f32_u32(vbslq_u32(mff00, vshrq_n_u32(s01a, 8), c3f80))),
                    w10a, vreinterpretq_f32_u32(vbslq_u32(mff00, vshrq_n_u32(s10a, 8), c3f80))),
                    w11a, vreinterpretq_f32_u32(vbslq_u32(mff00, vshrq_n_u32(s11a, 8), c3f80))),
                    vreinterpretq_f32_u32(vbslq_u32(mff00, pxa, c3f80)), wa);
                const float32x4_t oBa = vfmaq_f32(vfmaq_f32(vfmaq_f32(vfmaq_f32(vfmaq_f32(base_a,
                    w00a, vreinterpretq_f32_u32(vbslq_u32(mff00, vshlq_n_u32(s00a, 8), c3f80))),
                    w01a, vreinterpretq_f32_u32(vbslq_u32(mff00, vshlq_n_u32(s01a, 8), c3f80))),
                    w10a, vreinterpretq_f32_u32(vbslq_u32(mff00, vshlq_n_u32(s10a, 8), c3f80))),
                    w11a, vreinterpretq_f32_u32(vbslq_u32(mff00, vshlq_n_u32(s11a, 8), c3f80))),
                    vreinterpretq_f32_u32(vbslq_u32(mff00, vshrq_n_u32(pxa, 16), c3f80)), wa);
                const uint32x4_t qGa = vcvtq_n_u32_f32(vmulq_n_f32(oGa, 128.0f), 32);
                const uint32x4_t qRa = vcvtq_n_u32_f32(vmulq_n_f32(oRa, 128.0f), 32);
                const uint32x4_t qBa = vcvtq_n_u32_f32(vmulq_n_f32(oBa, 128.0f), 32);
                vst1q_u8(p_px, vreinterpretq_u8_u32(vbicq_u32(vsriq_n_u32(vsriq_n_u32(qBa, qGa, 8), qRa, 16), m00ff)));

                const uint8x16x2_t row0b = {{ vld1q_u8(ls + ((r5  + idx1) & (SPU_LS_MASK & ~0xFu))),
                                              vld1q_u8(ls + ((r35 + idx1) & (SPU_LS_MASK & ~0xFu))) }};
                const uint8x16x2_t row1b = {{ vld1q_u8(ls + ((r6  + idx1) & (SPU_LS_MASK & ~0xFu))),
                                              vld1q_u8(ls + ((r40 + idx1) & (SPU_LS_MASK & ~0xFu))) }};
                const uint32x4_t r67b  = vshlq_n_u32(vreinterpretq_u32_u8(vqtbl1q_u8(cb1, idx_12)), 2);
                const uint32x4_t r68b  = vreinterpretq_u32_u8(vqtbl1q_u8(vreinterpretq_u8_u32(r67b), idx_13));
                const uint32x4_t r63b  = vorrq_u32(vshlq_n_u32(r68b, 2), vshrq_n_u32(vextq_u32(r68b, vdupq_n_u32(0), 1), 30));
                const uint8x16_t sh0b  = vbicq_u8(vreinterpretq_u8_u32(vaddq_u32(vdupq_n_u32(0x00010203u), r63b)), m60);
                const uint8x16_t sh1b  = vbicq_u8(vreinterpretq_u8_u32(vaddq_u32(vdupq_n_u32(0x04050607u), r63b)), m60);
                const uint32x4_t s00b  = vreinterpretq_u32_u8(vqtbl2q_u8(row0b, sh0b));
                const uint32x4_t s01b  = vreinterpretq_u32_u8(vqtbl2q_u8(row0b, sh1b));
                const uint32x4_t s10b  = vreinterpretq_u32_u8(vqtbl2q_u8(row1b, sh0b));
                const uint32x4_t s11b  = vreinterpretq_u32_u8(vqtbl2q_u8(row1b, sh1b));
                const float32x4_t fxb  = vreinterpretq_f32_u32(vbslq_u32(mff00, vshlq_n_u32(r67b, 8), c3f80));
                const float32x4_t w00b = vfmsq_f32(v30, fxb, v29);
                const float32x4_t w01b = vfmaq_f32(neg_v29, fxb, v29);
                const float32x4_t w10b = vfmsq_f32(v23, fxb, v36);
                const float32x4_t w11b = vfmaq_f32(neg_v36, fxb, v36);
                const uint32x4_t pxb   = vreinterpretq_u32_u8(vld1q_u8(p_px + 16u));
                const float32x4_t wb   = vreinterpretq_f32_u32((uint32x4_t){
                    s_gt6_bd9e_6d00_lut[p_px[16]], s_gt6_bd9e_6d00_lut[p_px[20]],
                    s_gt6_bd9e_6d00_lut[p_px[24]], s_gt6_bd9e_6d00_lut[p_px[28]]
                });
                const float32x4_t base_b = vsubq_f32(neg_c34, wb);
                const float32x4_t oGb = vfmaq_f32(vfmaq_f32(vfmaq_f32(vfmaq_f32(vfmaq_f32(base_b,
                    w00b, vreinterpretq_f32_u32(vbslq_u32(mff00, s00b, c3f80))),
                    w01b, vreinterpretq_f32_u32(vbslq_u32(mff00, s01b, c3f80))),
                    w10b, vreinterpretq_f32_u32(vbslq_u32(mff00, s10b, c3f80))),
                    w11b, vreinterpretq_f32_u32(vbslq_u32(mff00, s11b, c3f80))),
                    vreinterpretq_f32_u32(vbslq_u32(mff00, vshrq_n_u32(pxb, 8), c3f80)), wb);
                const float32x4_t oRb = vfmaq_f32(vfmaq_f32(vfmaq_f32(vfmaq_f32(vfmaq_f32(base_b,
                    w00b, vreinterpretq_f32_u32(vbslq_u32(mff00, vshrq_n_u32(s00b, 8), c3f80))),
                    w01b, vreinterpretq_f32_u32(vbslq_u32(mff00, vshrq_n_u32(s01b, 8), c3f80))),
                    w10b, vreinterpretq_f32_u32(vbslq_u32(mff00, vshrq_n_u32(s10b, 8), c3f80))),
                    w11b, vreinterpretq_f32_u32(vbslq_u32(mff00, vshrq_n_u32(s11b, 8), c3f80))),
                    vreinterpretq_f32_u32(vbslq_u32(mff00, pxb, c3f80)), wb);
                const float32x4_t oBb = vfmaq_f32(vfmaq_f32(vfmaq_f32(vfmaq_f32(vfmaq_f32(base_b,
                    w00b, vreinterpretq_f32_u32(vbslq_u32(mff00, vshlq_n_u32(s00b, 8), c3f80))),
                    w01b, vreinterpretq_f32_u32(vbslq_u32(mff00, vshlq_n_u32(s01b, 8), c3f80))),
                    w10b, vreinterpretq_f32_u32(vbslq_u32(mff00, vshlq_n_u32(s10b, 8), c3f80))),
                    w11b, vreinterpretq_f32_u32(vbslq_u32(mff00, vshlq_n_u32(s11b, 8), c3f80))),
                    vreinterpretq_f32_u32(vbslq_u32(mff00, vshrq_n_u32(pxb, 16), c3f80)), wb);
                const uint32x4_t qGb = vcvtq_n_u32_f32(vmulq_n_f32(oGb, 128.0f), 32);
                const uint32x4_t qRb = vcvtq_n_u32_f32(vmulq_n_f32(oRb, 128.0f), 32);
                const uint32x4_t qBb = vcvtq_n_u32_f32(vmulq_n_f32(oBb, 128.0f), 32);
                vst1q_u8(p_px + 16u, vreinterpretq_u8_u32(vbicq_u32(vsriq_n_u32(vsriq_n_u32(qBb, qGb, 8), qRb, 16), m00ff)));
                p_px += 32u;
                p_io += 32u;
                count -= 2u;
            }
            if (count == 0u) { SPU_RET(ctx); }
        }

        do {
            coord = vaddq_u32(vreinterpretq_u32_u8(vqtbl1q_u8(vreinterpretq_u8_u32(coord), idx_11)), v_step);
            const uint8x16_t cb = vreinterpretq_u8_u32(coord);
            const uint32_t idx = (((uint32_t)vgetq_lane_u8(cb, 7) << 8) | (uint32_t)vgetq_lane_u8(cb, 11)) << 4;

            const uint32x4_t r67 = vshlq_n_u32(vreinterpretq_u32_u8(vqtbl1q_u8(cb, idx_12)), 2);
            const uint32x4_t r68_w = vreinterpretq_u32_u8(vqtbl1q_u8(vreinterpretq_u8_u32(r67), idx_13));
            const uint32x4_t r63_w = vorrq_u32(vshlq_n_u32(r68_w, 2), vshrq_n_u32(vextq_u32(r68_w, vdupq_n_u32(0), 1), 30));
            const uint8x16_t sh0 = vbicq_u8(vreinterpretq_u8_u32(vaddq_u32(vdupq_n_u32(0x00010203u), r63_w)), m60);
            const uint8x16_t sh1 = vbicq_u8(vreinterpretq_u8_u32(vaddq_u32(vdupq_n_u32(0x04050607u), r63_w)), m60);

            const uint8x16x2_t row0 = {{
                vld1q_u8(ls + ((r5  + idx) & (SPU_LS_MASK & ~0xFu))),
                vld1q_u8(ls + ((r35 + idx) & (SPU_LS_MASK & ~0xFu)))
            }};
            const uint8x16x2_t row1 = {{
                vld1q_u8(ls + ((r6  + idx) & (SPU_LS_MASK & ~0xFu))),
                vld1q_u8(ls + ((r40 + idx) & (SPU_LS_MASK & ~0xFu)))
            }};
            const uint32x4_t s00 = vreinterpretq_u32_u8(vqtbl2q_u8(row0, sh0));
            const uint32x4_t s01 = vreinterpretq_u32_u8(vqtbl2q_u8(row0, sh1));
            const uint32x4_t s10 = vreinterpretq_u32_u8(vqtbl2q_u8(row1, sh0));
            const uint32x4_t s11 = vreinterpretq_u32_u8(vqtbl2q_u8(row1, sh1));

            const float32x4_t fx  = vreinterpretq_f32_u32(vbslq_u32(mff00, vshlq_n_u32(r67, 8), c3f80));
            const float32x4_t w00 = vfmsq_f32(v30, fx, v29);
            const float32x4_t w01 = vfmaq_f32(neg_v29, fx, v29);
            const float32x4_t w10 = vfmsq_f32(v23, fx, v36);
            const float32x4_t w11 = vfmaq_f32(neg_v36, fx, v36);

            uint8_t* const p_px = ls + (pio_linear ? p_io : (p_io & (SPU_LS_MASK & ~0xFu)));
            const uint32x4_t px_raw = vreinterpretq_u32_u8(vld1q_u8(p_px));
            const float32x4_t w = vreinterpretq_f32_u32((uint32x4_t){
                s_gt6_bd9e_6d00_lut[p_px[0]], s_gt6_bd9e_6d00_lut[p_px[4]],
                s_gt6_bd9e_6d00_lut[p_px[8]], s_gt6_bd9e_6d00_lut[p_px[12]]
            });
            const float32x4_t base_acc = vsubq_f32(neg_c34, w);

            const float32x4_t oG = vfmaq_f32(vfmaq_f32(vfmaq_f32(vfmaq_f32(vfmaq_f32(base_acc,
                w00, vreinterpretq_f32_u32(vbslq_u32(mff00, s00, c3f80))),
                w01, vreinterpretq_f32_u32(vbslq_u32(mff00, s01, c3f80))),
                w10, vreinterpretq_f32_u32(vbslq_u32(mff00, s10, c3f80))),
                w11, vreinterpretq_f32_u32(vbslq_u32(mff00, s11, c3f80))),
                vreinterpretq_f32_u32(vbslq_u32(mff00, vshrq_n_u32(px_raw, 8), c3f80)), w);

            const float32x4_t oR = vfmaq_f32(vfmaq_f32(vfmaq_f32(vfmaq_f32(vfmaq_f32(base_acc,
                w00, vreinterpretq_f32_u32(vbslq_u32(mff00, vshrq_n_u32(s00, 8), c3f80))),
                w01, vreinterpretq_f32_u32(vbslq_u32(mff00, vshrq_n_u32(s01, 8), c3f80))),
                w10, vreinterpretq_f32_u32(vbslq_u32(mff00, vshrq_n_u32(s10, 8), c3f80))),
                w11, vreinterpretq_f32_u32(vbslq_u32(mff00, vshrq_n_u32(s11, 8), c3f80))),
                vreinterpretq_f32_u32(vbslq_u32(mff00, px_raw, c3f80)), w);

            const float32x4_t oB = vfmaq_f32(vfmaq_f32(vfmaq_f32(vfmaq_f32(vfmaq_f32(base_acc,
                w00, vreinterpretq_f32_u32(vbslq_u32(mff00, vshlq_n_u32(s00, 8), c3f80))),
                w01, vreinterpretq_f32_u32(vbslq_u32(mff00, vshlq_n_u32(s01, 8), c3f80))),
                w10, vreinterpretq_f32_u32(vbslq_u32(mff00, vshlq_n_u32(s10, 8), c3f80))),
                w11, vreinterpretq_f32_u32(vbslq_u32(mff00, vshlq_n_u32(s11, 8), c3f80))),
                vreinterpretq_f32_u32(vbslq_u32(mff00, vshrq_n_u32(px_raw, 16), c3f80)), w);

            const uint32x4_t qG = vcvtq_n_u32_f32(vmulq_n_f32(oG, 128.0f), 32);
            const uint32x4_t qR = vcvtq_n_u32_f32(vmulq_n_f32(oR, 128.0f), 32);
            const uint32x4_t qB = vcvtq_n_u32_f32(vmulq_n_f32(oB, 128.0f), 32);
            const uint32x4_t bg   = vsriq_n_u32(qB, qG, 8);
            const uint32x4_t bgr  = vsriq_n_u32(bg, qR, 16);
            const uint32x4_t out_raw = vbicq_u32(bgr, m00ff);
            vst1q_u8(p_px, vreinterpretq_u8_u32(out_raw));
            p_io += 16u;
        } while (--count != 0);
        SPU_RET(ctx);
    }
#endif
"""


def process_bd9e_kernels(spu_root: Path, mode: str) -> int:
    path = spu_root / BD9E_MOD / "spu_recomp.c"
    if not path.exists():
        return 0
    orig = path.read_text(encoding="utf-8")
    text = orig
    specs = [
        ("00006390", BD9E_6390_BEGIN, BD9E_6390_END, BD9E_6390_FB, BD9E_6390_HELPERS, BD9E_6390_CODE),
        ("00006D00", BD9E_6D00_BEGIN, BD9E_6D00_END, BD9E_6D00_FB, "", BD9E_6D00_CODE),
    ]
    for addr, bm, em, fm, helpers, code in specs:
        sig = f"void {BD9E_MOD}_spu_func_{addr}(spu_context* ctx) {{"
        if sig not in text:
            continue
        if bm in text:
            s = text.index(bm)
            e = text.index(em, s) + len(em)
            cur = text[s:e]
            raw_body = sig + cur[cur.index(fm) + len(fm):-len(em)]
        else:
            s = text.index(sig)
            e = text.index("\n}\n", s) + 3
            raw_body = text[s:e]
        if mode == "restore":
            new_chunk = raw_body
        else:
            new_chunk = bm + helpers + sig + "\n" + code + fm + raw_body[len(sig):] + em
        text = text[:s] + new_chunk + text[e:]
    if mode == "check":
        ok = (text == orig)
        print(f"  bd9e_neon_kernels ({BD9E_MOD}): {'OK' if ok else 'NEEDS UPDATE'}")
        return 0 if ok else 1
    if text != orig:
        path.write_text(text, encoding="utf-8")
        print(f"  bd9e_neon_kernels ({BD9E_MOD}): updated ({mode})")
    else:
        print(f"  bd9e_neon_kernels ({BD9E_MOD}): already up to date ({mode})")
    return 0


BIDBIE_TAG = "/* GT6_FAST_BIDBIE */"
ATOMIC_LD32_BEGIN = "/* GT6_FUSED_ATOMIC_LD32_BEGIN */\n"
ATOMIC_LD32_END   = "/* GT6_FUSED_ATOMIC_LD32_END */\n"
ATOMIC_LD32_FB    = "    /* GT6_FUSED_ATOMIC_LD32_FALLBACK */\n"
ATOMIC_LD32_CODE  = r"""    if (__builtin_expect(g_spu_direct > 0 && ctx->steps && !ctx->irq_saved, 1)) {
        ctx->int_enable = 0;
        ctx->gpr[7] = spu_il(128);
        ctx->gpr[2] = spu_il(208);
        ctx->gpr[5] = spu_andi(ctx->gpr[3], -128);
        spu_wrch(ctx, MFC_LSA, ctx->gpr[7]);
        ctx->gpr[4] = spu_andi(ctx->gpr[3], 124);
        spu_wrch(ctx, MFC_EAL, ctx->gpr[5]);
        spu_wrch(ctx, MFC_Cmd, ctx->gpr[2]);
        (void)spu_rdch(ctx, MFC_RdAtomicStat);
        ctx->gpr[3] = spu_rotqby(spu_ls_read128(ctx, ctx->gpr[4]._u32[0] + 0x80), ctx->gpr[4]);
        ctx->gpr[2] = spu_ai(spu_link(0x7194), 8);
        ctx->int_enable = 1;
        if (__builtin_expect((ctx->event_status & ctx->event_mask) != 0, 0)) {
            ctx->pc = 0x719Cu;
            g_spu_trampoline_fn = spu_indirect_branch;
            return;
        }
        SPU_RET(ctx);
    }
"""


def process_bid_bie_and_atomics(spu_root: Path, mode: str) -> int:
    pat_fn = re.compile(
        r"void (\w+)_spu_func_([0-9A-F]{8})\(spu_context\* ctx\) \{\n(.*?)\n\}\n",
        re.S,
    )
    pat_raw_ie = re.compile(
        r"^(\s*)ctx->int_enable = ([01]); ctx->pc = ctx->gpr\[(\d+)\]\._u32\[0\]; "
        r"g_spu_trampoline_fn = spu_indirect_branch; return;\s*$"
    )
    pat_wrapped_ie = re.compile(
        r"^\s*/\* GT6_FAST_BIDBIE \*/.*?\n(\s*ctx->int_enable = [01]; .*?return;)\s*$",
        re.S,
    )
    ok_all = 0
    applied_files = 0
    total_stubs = 0
    for path in sorted(spu_root.glob("jobmod_*/spu_recomp.c")):
        mod = path.parent.name
        orig = path.read_text(encoding="utf-8")
        text = orig

        # 1) Restore/apply fused cellAtomicLoad32 in jobmod_368fe4d00366_e0030:00007158
        if mod == "jobmod_368fe4d00366_e0030":
            sig = f"void {mod}_spu_func_00007158(spu_context* ctx) {{"
            if ATOMIC_LD32_BEGIN in text:
                s = text.index(ATOMIC_LD32_BEGIN)
                e = text.index(ATOMIC_LD32_END, s) + len(ATOMIC_LD32_END)
                cur = text[s:e]
                raw_body = sig + cur[cur.index(ATOMIC_LD32_FB) + len(ATOMIC_LD32_FB):-len(ATOMIC_LD32_END)]
            else:
                s = text.index(sig)
                e = text.index("\n}\n", s) + 3
                raw_body = text[s:e]
            if mode == "restore":
                new_chunk = raw_body
            else:
                new_chunk = (
                    ATOMIC_LD32_BEGIN + sig + "\n" + ATOMIC_LD32_CODE + ATOMIC_LD32_FB
                    + raw_body[len(sig):] + ATOMIC_LD32_END
                )
            text = text[:s] + new_chunk + text[e:]

        # 2) Direct-tailcall fast path for all 1-instruction bid/bie trampoline stubs
        existing_addrs = set(re.findall(rf"void {re.escape(mod)}_spu_func_([0-9A-F]{{8}})\(", text))
        def _repl(m: re.Match[str]) -> str:
            nonlocal total_stubs
            fn_mod, addr, body = m.group(1), m.group(2), m.group(3)
            if fn_mod != mod:
                return m.group(0)
            mw = pat_wrapped_ie.match(body)
            raw_line = mw.group(1) if mw else body
            mi = pat_raw_ie.match(raw_line)
            if not mi:
                return m.group(0)
            indent, ie_str, reg = mi.group(1), mi.group(2), mi.group(3)
            if mode == "restore":
                return f"void {mod}_spu_func_{addr}(spu_context* ctx) {{\n{raw_line}\n}}\n"
            nxt = f"{int(addr, 16) + 4:08X}"
            if nxt not in existing_addrs:
                return m.group(0)
            total_stubs += 1
            nxt_hex = f"0x{int(addr, 16) + 4:X}"
            if ie_str == "0":
                guard = f"(ctx->gpr[{reg}]._u32[0] & SPU_LS_MASK) == {nxt_hex}u"
            else:
                guard = (
                    f"(ctx->gpr[{reg}]._u32[0] & SPU_LS_MASK) == {nxt_hex}u && "
                    f"(ctx->event_status & ctx->event_mask) == 0 && !ctx->irq_saved"
                )
            fast_line = (
                f"{indent}{BIDBIE_TAG} if (__builtin_expect({guard}, 1)) "
                f"{{ ctx->int_enable = {ie_str}; SPU_DIRECT(ctx, {nxt_hex}, {mod}_spu_func_{nxt}); }}"
            )
            return f"void {mod}_spu_func_{addr}(spu_context* ctx) {{\n{fast_line}\n{raw_line}\n}}\n"

        text = pat_fn.sub(_repl, text)
        if mode == "check":
            if text != orig:
                ok_all = 1
        elif text != orig:
            path.write_text(text, encoding="utf-8")
            applied_files += 1
    if mode == "check":
        print(f"  bid/bie + atomic_ld32 (all 51 jobmods): {'OK' if ok_all == 0 else 'NEEDS UPDATE'}")
    else:
        print(f"  bid/bie + atomic_ld32 (all 51 jobmods): {mode} updated {applied_files} file(s), {total_stubs} stubs")
    return ok_all


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("spu_root", type=Path)
    ap.add_argument("--check", action="store_true")
    ap.add_argument("--restore", action="store_true")
    args = ap.parse_args()
    mode = "check" if args.check else ("restore" if args.restore else "apply")
    rc = 0
    for mod, addrs in TARGETS.items():
        rc |= process_module(args.spu_root, mod, addrs, mode)
    rc |= process_fill_4124(args.spu_root, mode)
    rc |= process_bd9e_kernels(args.spu_root, mode)
    rc |= process_bid_bie_and_atomics(args.spu_root, mode)
    return rc


if __name__ == "__main__":
    sys.exit(main())
