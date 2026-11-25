/* The fast build's encoder: src/lsc_encode.c's records, byte for byte (src/fast/fast.h).
 *
 * Copyright (c) 2026 Peter Hebert. MIT license: see LICENSE.
 *
 * The format fixes only what a decoder reads, so everything here is choice.
 * The record is cut into blocks, and each block gets the cheapest of: a
 * constant, verbatim samples, the residual of no predictor, or of a linear
 * predictor fitted to the block by least squares. Every choice is costed in
 * exact bits from the Rice state the block will start in, so the plan's size
 * is the record's size; then the plan is written out, and by default decoded
 * again and compared before the record is handed back.
 *
 * Doubles are used for the fit only. Whatever the fit gives, the taps are
 * integers in the record and the decoder's arithmetic is exact, so a machine
 * that fits differently writes a different record of the same samples.
 */
#include "fast.h"

#include <math.h>

#if defined(__ARM_NEON) || defined(__ARM_NEON__)
#include <arm_neon.h>
#endif

#if defined(__ARM_NEON) && defined(__aarch64__) && \
    (!defined(__BYTE_ORDER__) || __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__)
#define LSC_NEON64_LE 1
#else
#define LSC_NEON64_LE 0
#endif

#define BLOCK_MAX 4096          /* the longest block written, size code 6 */
#define ALIGN 16
#define RICE_TILE 512           /* 8 * 512 * 2 = 8 KB inside E->zbuf (16 KB) */

static const int orders[] = {1, 2, 3, 4, 5, 6, 8, 10, 12, 14, 16, 20, 24, 28, 32};
#define N_ORDERS ((int)(sizeof orders / sizeof orders[0]))

typedef struct {
    uint32_t start, n;          /* first sample and length */
    uint8_t size_code, type, width, shift;
    int16_t c[LSC_ORDER_MAX];   /* taps: at most 16 bits */
} block;

typedef struct {
    const int16_t *x;           /* x[-32 .. N-1]: x[i < 0] is x[0] */
    const uint16_t *zx;         /* x[0 .. N-1] pre-folded for order-0 pricing */
    uint16_t *zbuf;             /* 8192 uint16_t slots (16 KB) for candidate z */
    int level;
} encoder;

/* Branchless two's-complement ZigZag fold: r >= 0 ? 2r : -2r - 1. */
static inline uint32_t fold(int32_t r) {
    uint32_t u = (uint32_t)r;
    return (u << 1) ^ (0u - (u >> 31));
}

static void fold_samples(const int16_t *x, uint32_t n, uint16_t *zx) {
    uint32_t i = 0;
#if LSC_NEON64_LE
    for (; i + 16 <= n; i += 16) {
        int16x8_t v0 = vld1q_s16(x + i), v1 = vld1q_s16(x + i + 8);
        uint16x8_t z0 = veorq_u16(vshlq_n_u16(vreinterpretq_u16_s16(v0), 1),
                                  vreinterpretq_u16_s16(vshrq_n_s16(v0, 15)));
        uint16x8_t z1 = veorq_u16(vshlq_n_u16(vreinterpretq_u16_s16(v1), 1),
                                  vreinterpretq_u16_s16(vshrq_n_s16(v1, 15)));
        vst1q_u16(zx + i, z0);
        vst1q_u16(zx + i + 8, z1);
    }
#endif
    for (; i < n; i++) zx[i] = (uint16_t)fold(x[i]);
}

/* ------------------------------------------------------------- pricing */

static size_t rice_bits(const uint16_t *z, uint32_t n, uint32_t *state) {
    uint32_t st = *state;
    size_t bits = n;
    for (uint32_t i = 0; i < n; i++) {
        uint32_t zi = z[i];
        int k = fast_rice_k(st);
        uint32_t q = zi >> k;
        bits += q < 16u ? q + (uint32_t)k : 31u;
        st = (st + zi) - (st >> 3);
    }
    *state = st;
    return bits;
}

#if LSC_NEON64_LE
static void rice_bits_x2_scalar(const uint16_t *z0, const uint16_t *z1, uint32_t n,
                                uint32_t *st0_io, uint32_t *st1_io,
                                size_t *b0_io, size_t *b1_io) {
    uint32_t st0 = *st0_io, st1 = *st1_io;
    size_t b0 = *b0_io + n, b1 = *b1_io + n;
    for (uint32_t i = 0; i < n; i++) {
        uint32_t v0 = z0[i], v1 = z1[i];
        int k0 = fast_rice_k(st0), k1 = fast_rice_k(st1);
        uint32_t q0 = v0 >> k0, q1 = v1 >> k1;
        b0 += q0 < 16u ? q0 + (uint32_t)k0 : 31u;
        b1 += q1 < 16u ? q1 + (uint32_t)k1 : 31u;
        st0 = (st0 + v0) - (st0 >> 3);
        st1 = (st1 + v1) - (st1 >> 3);
    }
    *st0_io = st0; *st1_io = st1;
    *b0_io = b0; *b1_io = b1;
}
/* Schedule (vst + vz) and (vst >> 3) before (vst | 8) so vst's old value is
 * dead when orr #8 runs, avoiding extra register-copy mov.16b instructions. */
#define RICE_STEP_VEC4(vst, vbits, vz, c8, c28, c16, c31)                           \
    do {                                                                            \
        uint32x4_t vz_ = (vz);                                                      \
        uint32x4_t vs_sum_ = vaddq_u32((vst), vz_);                                 \
        uint32x4_t vs_dec_ = vshrq_n_u32((vst), 3);                                 \
        uint32x4_t vk_ = vsubq_u32((c28), vclzq_u32(vorrq_u32((vst), (c8))));       \
        (vst) = vsubq_u32(vs_sum_, vs_dec_);                                        \
        uint32x4_t vq_ = vshlq_u32(vz_, vnegq_s32(vreinterpretq_s32_u32(vk_)));     \
        (vbits) = vaddq_u32((vbits), vbslq_u32(vcltq_u32(vq_, (c16)),               \
                                               vaddq_u32(vq_, vk_), (c31)));        \
    } while (0)

/* 16-bit 4x8 transpose before widening to 32-bit: 16 instructions & 4 live
 * registers instead of 32 instructions & 8 live registers. */
#define RICE_OCTET_X4(vst, vbits, z0, z1, z2, z3, c8, c28, c16, c31)                \
    do {                                                                            \
        uint16x8_t e01_ = vtrn1q_u16((z0), (z1)), o01_ = vtrn2q_u16((z0), (z1));    \
        uint16x8_t e23_ = vtrn1q_u16((z2), (z3)), o23_ = vtrn2q_u16((z2), (z3));    \
        uint16x8_t s04_ = vreinterpretq_u16_u32(vtrn1q_u32(vreinterpretq_u32_u16(e01_), vreinterpretq_u32_u16(e23_))); \
        uint16x8_t s26_ = vreinterpretq_u16_u32(vtrn2q_u32(vreinterpretq_u32_u16(e01_), vreinterpretq_u32_u16(e23_))); \
        uint16x8_t s15_ = vreinterpretq_u16_u32(vtrn1q_u32(vreinterpretq_u32_u16(o01_), vreinterpretq_u32_u16(o23_))); \
        uint16x8_t s37_ = vreinterpretq_u16_u32(vtrn2q_u32(vreinterpretq_u32_u16(o01_), vreinterpretq_u32_u16(o23_))); \
        RICE_STEP_VEC4(vst, vbits, vmovl_u16(vget_low_u16(s04_)), c8, c28, c16, c31); \
        RICE_STEP_VEC4(vst, vbits, vmovl_u16(vget_low_u16(s15_)), c8, c28, c16, c31); \
        RICE_STEP_VEC4(vst, vbits, vmovl_u16(vget_low_u16(s26_)), c8, c28, c16, c31); \
        RICE_STEP_VEC4(vst, vbits, vmovl_u16(vget_low_u16(s37_)), c8, c28, c16, c31); \
        RICE_STEP_VEC4(vst, vbits, vmovl_high_u16(s04_), c8, c28, c16, c31);          \
        RICE_STEP_VEC4(vst, vbits, vmovl_high_u16(s15_), c8, c28, c16, c31);          \
        RICE_STEP_VEC4(vst, vbits, vmovl_high_u16(s26_), c8, c28, c16, c31);          \
        RICE_STEP_VEC4(vst, vbits, vmovl_high_u16(s37_), c8, c28, c16, c31);          \
    } while (0)

static void rice_bits_x4_step(const uint16_t *z0, const uint16_t *z1, const uint16_t *z2, const uint16_t *z3,
                              uint32_t n, uint32x4_t *vst_io, uint32x4_t *vbits_io) {
    uint32x4_t vst = *vst_io, vbits = vaddq_u32(*vbits_io, vdupq_n_u32(n));
    const uint32x4_t c8 = vdupq_n_u32(8), c28 = vdupq_n_u32(28), c16 = vdupq_n_u32(16), c31 = vdupq_n_u32(31);
    uint32_t i = 0;
    for (; i + 8 <= n; i += 8) {
        RICE_OCTET_X4(vst, vbits, vld1q_u16(z0 + i), vld1q_u16(z1 + i),
                      vld1q_u16(z2 + i), vld1q_u16(z3 + i), c8, c28, c16, c31);
    }
    for (; i < n; i++) {
        uint32_t tmp[4] = {z0[i], z1[i], z2[i], z3[i]};
        RICE_STEP_VEC4(vst, vbits, vld1q_u32(tmp), c8, c28, c16, c31);
    }
    *vst_io = vst;
    *vbits_io = vbits;
}

static void rice_bits_x8_step(const uint16_t *const z[8], uint32_t n, uint32x4_t *vsta_io, uint32x4_t *vstb_io,
                              uint32x4_t *vba_io, uint32x4_t *vbb_io) {
    uint32x4_t vsta = *vsta_io, vstb = *vstb_io;
    uint32x4_t vba = vaddq_u32(*vba_io, vdupq_n_u32(n)), vbb = vaddq_u32(*vbb_io, vdupq_n_u32(n));
    const uint32x4_t c8 = vdupq_n_u32(8), c28 = vdupq_n_u32(28), c16 = vdupq_n_u32(16), c31 = vdupq_n_u32(31);
    uint32_t i = 0;
    for (; i + 8 <= n; i += 8) {
        uint16x8_t za0 = vld1q_u16(z[0] + i), za1 = vld1q_u16(z[1] + i);
        uint16x8_t za2 = vld1q_u16(z[2] + i), za3 = vld1q_u16(z[3] + i);
        uint16x8_t zb0 = vld1q_u16(z[4] + i), zb1 = vld1q_u16(z[5] + i);
        uint16x8_t zb2 = vld1q_u16(z[6] + i), zb3 = vld1q_u16(z[7] + i);
        uint16x8_t ea01 = vtrn1q_u16(za0, za1), oa01 = vtrn2q_u16(za0, za1);
        uint16x8_t ea23 = vtrn1q_u16(za2, za3), oa23 = vtrn2q_u16(za2, za3);
        uint16x8_t eb01 = vtrn1q_u16(zb0, zb1), ob01 = vtrn2q_u16(zb0, zb1);
        uint16x8_t eb23 = vtrn1q_u16(zb2, zb3), ob23 = vtrn2q_u16(zb2, zb3);
        uint16x8_t sa04 = vreinterpretq_u16_u32(vtrn1q_u32(vreinterpretq_u32_u16(ea01), vreinterpretq_u32_u16(ea23)));
        uint16x8_t sa26 = vreinterpretq_u16_u32(vtrn2q_u32(vreinterpretq_u32_u16(ea01), vreinterpretq_u32_u16(ea23)));
        uint16x8_t sa15 = vreinterpretq_u16_u32(vtrn1q_u32(vreinterpretq_u32_u16(oa01), vreinterpretq_u32_u16(oa23)));
        uint16x8_t sa37 = vreinterpretq_u16_u32(vtrn2q_u32(vreinterpretq_u32_u16(oa01), vreinterpretq_u32_u16(oa23)));
        uint16x8_t sb04 = vreinterpretq_u16_u32(vtrn1q_u32(vreinterpretq_u32_u16(eb01), vreinterpretq_u32_u16(eb23)));
        uint16x8_t sb26 = vreinterpretq_u16_u32(vtrn2q_u32(vreinterpretq_u32_u16(eb01), vreinterpretq_u32_u16(eb23)));
        uint16x8_t sb15 = vreinterpretq_u16_u32(vtrn1q_u32(vreinterpretq_u32_u16(ob01), vreinterpretq_u32_u16(ob23)));
        uint16x8_t sb37 = vreinterpretq_u16_u32(vtrn2q_u32(vreinterpretq_u32_u16(ob01), vreinterpretq_u32_u16(ob23)));
        RICE_STEP_VEC4(vsta, vba, vmovl_u16(vget_low_u16(sa04)), c8, c28, c16, c31);
        RICE_STEP_VEC4(vstb, vbb, vmovl_u16(vget_low_u16(sb04)), c8, c28, c16, c31);
        RICE_STEP_VEC4(vsta, vba, vmovl_u16(vget_low_u16(sa15)), c8, c28, c16, c31);
        RICE_STEP_VEC4(vstb, vbb, vmovl_u16(vget_low_u16(sb15)), c8, c28, c16, c31);
        RICE_STEP_VEC4(vsta, vba, vmovl_u16(vget_low_u16(sa26)), c8, c28, c16, c31);
        RICE_STEP_VEC4(vstb, vbb, vmovl_u16(vget_low_u16(sb26)), c8, c28, c16, c31);
        RICE_STEP_VEC4(vsta, vba, vmovl_u16(vget_low_u16(sa37)), c8, c28, c16, c31);
        RICE_STEP_VEC4(vstb, vbb, vmovl_u16(vget_low_u16(sb37)), c8, c28, c16, c31);
        RICE_STEP_VEC4(vsta, vba, vmovl_high_u16(sa04), c8, c28, c16, c31);
        RICE_STEP_VEC4(vstb, vbb, vmovl_high_u16(sb04), c8, c28, c16, c31);
        RICE_STEP_VEC4(vsta, vba, vmovl_high_u16(sa15), c8, c28, c16, c31);
        RICE_STEP_VEC4(vstb, vbb, vmovl_high_u16(sb15), c8, c28, c16, c31);
        RICE_STEP_VEC4(vsta, vba, vmovl_high_u16(sa26), c8, c28, c16, c31);
        RICE_STEP_VEC4(vstb, vbb, vmovl_high_u16(sb26), c8, c28, c16, c31);
        RICE_STEP_VEC4(vsta, vba, vmovl_high_u16(sa37), c8, c28, c16, c31);
        RICE_STEP_VEC4(vstb, vbb, vmovl_high_u16(sb37), c8, c28, c16, c31);
    }
    for (; i < n; i++) {
        uint32_t ta[4] = {z[0][i], z[1][i], z[2][i], z[3][i]};
        uint32_t tb[4] = {z[4][i], z[5][i], z[6][i], z[7][i]};
        RICE_STEP_VEC4(vsta, vba, vld1q_u32(ta), c8, c28, c16, c31);
        RICE_STEP_VEC4(vstb, vbb, vld1q_u32(tb), c8, c28, c16, c31);
    }
    *vsta_io = vsta; *vstb_io = vstb;
    *vba_io = vba; *vbb_io = vbb;
}
#endif

static void residual_fold(const int16_t *x_at_s, const block *b, uint32_t off, uint32_t len,
                          uint32_t l1_norm, uint16_t *z_out) {
    const int16_t *xs = x_at_s + off;
    int m = b->type, sh = b->shift;
    int64_t round = sh ? (int64_t)1 << (sh - 1) : 0;
    uint32_t i = 0;

#if LSC_NEON64_LE
    if (l1_norm <= 65534u) {
        int32x4_t vr = vdupq_n_s32((int32_t)round);
        int32x4_t vsh = vdupq_n_s32(-sh);
        for (; i + 16 <= len; i += 16) {
            int32x4_t a0 = vr, a1 = vr, a2 = vr, a3 = vr;
            int t = 0;
            for (; t + 4 <= m; t += 4) {
                int16x4_t ct = vld1_s16(b->c + t);
                int16x8_t h00 = vld1q_s16(xs + (int64_t)i - 1 - t), h10 = vld1q_s16(xs + (int64_t)i + 7 - t);
                int16x8_t h01 = vld1q_s16(xs + (int64_t)i - 2 - t), h11 = vld1q_s16(xs + (int64_t)i + 6 - t);
                int16x8_t h02 = vld1q_s16(xs + (int64_t)i - 3 - t), h12 = vld1q_s16(xs + (int64_t)i + 5 - t);
                int16x8_t h03 = vld1q_s16(xs + (int64_t)i - 4 - t), h13 = vld1q_s16(xs + (int64_t)i + 4 - t);
                a0 = vmlal_lane_s16(a0, vget_low_s16(h00), ct, 0);
                a1 = vmlal_high_lane_s16(a1, h00, ct, 0);
                a2 = vmlal_lane_s16(a2, vget_low_s16(h10), ct, 0);
                a3 = vmlal_high_lane_s16(a3, h10, ct, 0);
                a0 = vmlal_lane_s16(a0, vget_low_s16(h01), ct, 1);
                a1 = vmlal_high_lane_s16(a1, h01, ct, 1);
                a2 = vmlal_lane_s16(a2, vget_low_s16(h11), ct, 1);
                a3 = vmlal_high_lane_s16(a3, h11, ct, 1);
                a0 = vmlal_lane_s16(a0, vget_low_s16(h02), ct, 2);
                a1 = vmlal_high_lane_s16(a1, h02, ct, 2);
                a2 = vmlal_lane_s16(a2, vget_low_s16(h12), ct, 2);
                a3 = vmlal_high_lane_s16(a3, h12, ct, 2);
                a0 = vmlal_lane_s16(a0, vget_low_s16(h03), ct, 3);
                a1 = vmlal_high_lane_s16(a1, h03, ct, 3);
                a2 = vmlal_lane_s16(a2, vget_low_s16(h13), ct, 3);
                a3 = vmlal_high_lane_s16(a3, h13, ct, 3);
            }
            for (; t < m; t++) {
                int16x8_t cv = vdupq_n_s16(b->c[t]);
                int16x8_t h0 = vld1q_s16(xs + (int64_t)i - 1 - t), h1 = vld1q_s16(xs + (int64_t)i + 7 - t);
                a0 = vmlal_s16(a0, vget_low_s16(h0), vget_low_s16(cv));
                a1 = vmlal_high_s16(a1, h0, cv);
                a2 = vmlal_s16(a2, vget_low_s16(h1), vget_low_s16(cv));
                a3 = vmlal_high_s16(a3, h1, cv);
            }
            uint16x8_t p0 = vcombine_u16(vmovn_u32(vreinterpretq_u32_s32(vshlq_s32(a0, vsh))),
                                         vmovn_u32(vreinterpretq_u32_s32(vshlq_s32(a1, vsh))));
            uint16x8_t p1 = vcombine_u16(vmovn_u32(vreinterpretq_u32_s32(vshlq_s32(a2, vsh))),
                                         vmovn_u32(vreinterpretq_u32_s32(vshlq_s32(a3, vsh))));
            uint16x8_t x0 = vreinterpretq_u16_s16(vld1q_s16(xs + i));
            uint16x8_t x1 = vreinterpretq_u16_s16(vld1q_s16(xs + i + 8));
            int16x8_t r0 = vreinterpretq_s16_u16(vsubq_u16(x0, p0));
            int16x8_t r1 = vreinterpretq_s16_u16(vsubq_u16(x1, p1));
            vst1q_u16(z_out + i, veorq_u16(vshlq_n_u16(vreinterpretq_u16_s16(r0), 1),
                                           vreinterpretq_u16_s16(vshrq_n_s16(r0, 15))));
            vst1q_u16(z_out + i + 8, veorq_u16(vshlq_n_u16(vreinterpretq_u16_s16(r1), 1),
                                               vreinterpretq_u16_s16(vshrq_n_s16(r1, 15))));
        }
    } else {
        int64x2_t vr64 = vdupq_n_s64(round), vsh64 = vdupq_n_s64(-sh);
        for (; i + 8 <= len; i += 8) {
            int64x2_t a0 = vr64, a1 = vr64, a2 = vr64, a3 = vr64;
            int t = 0;
            for (; t + 2 <= m; t += 2) {
                int16x8_t c0 = vdupq_n_s16(b->c[t]), c1 = vdupq_n_s16(b->c[t + 1]);
                int16x8_t h0 = vld1q_s16(xs + (int64_t)i - 1 - t), h1 = vld1q_s16(xs + (int64_t)i - 2 - t);
                int32x4_t p_lo = vmlal_s16(vmull_s16(vget_low_s16(h0), vget_low_s16(c0)), vget_low_s16(h1), vget_low_s16(c1));
                int32x4_t p_hi = vmlal_high_s16(vmull_high_s16(h0, c0), h1, c1);
                a0 = vaddw_s32(a0, vget_low_s32(p_lo));
                a1 = vaddw_high_s32(a1, p_lo);
                a2 = vaddw_s32(a2, vget_low_s32(p_hi));
                a3 = vaddw_high_s32(a3, p_hi);
            }
            for (; t < m; t++) {
                int16x8_t c0 = vdupq_n_s16(b->c[t]), h0 = vld1q_s16(xs + (int64_t)i - 1 - t);
                int32x4_t p_lo = vmull_s16(vget_low_s16(h0), vget_low_s16(c0)), p_hi = vmull_high_s16(h0, c0);
                a0 = vaddw_s32(a0, vget_low_s32(p_lo));
                a1 = vaddw_high_s32(a1, p_lo);
                a2 = vaddw_s32(a2, vget_low_s32(p_hi));
                a3 = vaddw_high_s32(a3, p_hi);
            }
            uint32x4_t pl = vcombine_u32(vmovn_u64(vreinterpretq_u64_s64(vshlq_s64(a0, vsh64))),
                                         vmovn_u64(vreinterpretq_u64_s64(vshlq_s64(a1, vsh64))));
            uint32x4_t ph = vcombine_u32(vmovn_u64(vreinterpretq_u64_s64(vshlq_s64(a2, vsh64))),
                                         vmovn_u64(vreinterpretq_u64_s64(vshlq_s64(a3, vsh64))));
            uint16x8_t p0 = vcombine_u16(vmovn_u32(pl), vmovn_u32(ph));
            uint16x8_t x0 = vreinterpretq_u16_s16(vld1q_s16(xs + i));
            int16x8_t r0 = vreinterpretq_s16_u16(vsubq_u16(x0, p0));
            vst1q_u16(z_out + i, veorq_u16(vshlq_n_u16(vreinterpretq_u16_s16(r0), 1),
                                           vreinterpretq_u16_s16(vshrq_n_s16(r0, 15))));
        }
    }
#else
    if (l1_norm <= 65534u) {
        int32_t r32 = (int32_t)round;
        for (; i + 4 <= len; i += 4) {
            int32_t a0 = r32, a1 = r32, a2 = r32, a3 = r32;
            const int16_t *h = xs + (int64_t)i - 1;
            for (int t = 0; t < m; t++) {
                int32_t ct = b->c[t];
                a0 += ct * h[-t];
                a1 += ct * h[1 - t];
                a2 += ct * h[2 - t];
                a3 += ct * h[3 - t];
            }
            z_out[i]     = (uint16_t)fold(fast_s16((uint32_t)(int32_t)xs[i]     - (uint32_t)fast_floor_shift(a0, sh)));
            z_out[i + 1] = (uint16_t)fold(fast_s16((uint32_t)(int32_t)xs[i + 1] - (uint32_t)fast_floor_shift(a1, sh)));
            z_out[i + 2] = (uint16_t)fold(fast_s16((uint32_t)(int32_t)xs[i + 2] - (uint32_t)fast_floor_shift(a2, sh)));
            z_out[i + 3] = (uint16_t)fold(fast_s16((uint32_t)(int32_t)xs[i + 3] - (uint32_t)fast_floor_shift(a3, sh)));
        }
    }
#endif

    for (; i < len; i++) {
        const int16_t *h = xs + (int64_t)i - 1;
        int64_t acc = round;
        for (int t = 0; t < m; t++) acc += (int64_t)b->c[t] * h[-t];
        uint32_t p = (uint32_t)fast_floor_shift(acc, sh);
        z_out[i] = (uint16_t)fold(fast_s16((uint32_t)(int32_t)h[1] - p));
    }
}

/* ---------------------------------------------------------------- fitting */

typedef struct {
    double LT[LSC_ORDER_MAX + 1][36];
    double y[LSC_ORDER_MAX + 1];
    double err[LSC_ORDER_MAX + 1];
    int orders;
} fit;

static void cov_row0(const int16_t *x, uint32_t s, uint32_t n, int maxo, int64_t *phi0) {
    const int16_t *xs = x + s;
    int j = 0;
#if LSC_NEON64_LE
    for (; j + 3 <= maxo; j += 4) {
        int64x2_t s0 = vdupq_n_s64(0), s1 = vdupq_n_s64(0), s2 = vdupq_n_s64(0), s3 = vdupq_n_s64(0);
        uint32_t t = 0;
        for (; t + 8 <= n; t += 8) {
            int16x8_t xt = vld1q_s16(xs + t);
            int16x8_t y0 = vld1q_s16(xs + (int64_t)t - j);
            int16x8_t y1 = vld1q_s16(xs + (int64_t)t - j - 1);
            int16x8_t y2 = vld1q_s16(xs + (int64_t)t - j - 2);
            int16x8_t y3 = vld1q_s16(xs + (int64_t)t - j - 3);
            s0 = vpadalq_s32(s0, vmull_s16(vget_low_s16(xt), vget_low_s16(y0)));
            s0 = vpadalq_s32(s0, vmull_high_s16(xt, y0));
            s1 = vpadalq_s32(s1, vmull_s16(vget_low_s16(xt), vget_low_s16(y1)));
            s1 = vpadalq_s32(s1, vmull_high_s16(xt, y1));
            s2 = vpadalq_s32(s2, vmull_s16(vget_low_s16(xt), vget_low_s16(y2)));
            s2 = vpadalq_s32(s2, vmull_high_s16(xt, y2));
            s3 = vpadalq_s32(s3, vmull_s16(vget_low_s16(xt), vget_low_s16(y3)));
            s3 = vpadalq_s32(s3, vmull_high_s16(xt, y3));
        }
        int64_t r0 = vaddvq_s64(s0), r1 = vaddvq_s64(s1), r2 = vaddvq_s64(s2), r3 = vaddvq_s64(s3);
        for (; t < n; t++) {
            int32_t v = xs[t];
            r0 += v * (int32_t)xs[(int64_t)t - j];
            r1 += v * (int32_t)xs[(int64_t)t - j - 1];
            r2 += v * (int32_t)xs[(int64_t)t - j - 2];
            r3 += v * (int32_t)xs[(int64_t)t - j - 3];
        }
        phi0[j] = r0; phi0[j + 1] = r1; phi0[j + 2] = r2; phi0[j + 3] = r3;
    }
#endif
    for (; j <= maxo; j++) {
        int64_t sum = 0;
        for (uint32_t t = 0; t < n; t++) sum += (int32_t)xs[t] * (int32_t)xs[(int64_t)t - j];
        phi0[j] = sum;
    }
}

/* In-place Cholesky + fused forward solve y[j]: overwrites upper-triangular
 * phi directly inside f->LT (32-byte row stride) and unrolls row updates by 8
 * doubles to saturate all 4 FP64 NEON pipes while preserving exact IEEE-754
 * evaluation order under -ffp-contract=off. */
static void lpc_fit(const encoder *E, uint32_t s, uint32_t n, int maxo, const int64_t *pre_phi0, fit *f) {
    const int16_t *x = E->x;
    int64_t row[LSC_ORDER_MAX + 1];
    double phi0[LSC_ORDER_MAX + 1];
    double (*LT)[36] = f->LT, *y = f->y;

    if (pre_phi0) {
        for (int j = 0; j <= maxo; j++) row[j] = pre_phi0[j];
    } else {
        cov_row0(x, s, n, maxo, row);
    }
    for (int j = 0; j <= maxo; j++) phi0[j] = (double)row[j];
    for (int i = 1; i <= maxo; i++) {
        for (int j = maxo; j >= i; j--) {
            row[j] = row[j - 1] + (int32_t)x[(int64_t)s - i] * (int32_t)x[(int64_t)s - j] -
                     (int32_t)x[(int64_t)s + n - i] * (int32_t)x[(int64_t)s + n - j];
            LT[i][j] = (double)row[j];
        }
    }

    f->orders = 0;
    if (phi0[0] <= 0) return;
    double ridge = phi0[0] * 1e-9 + 1e-3, min_d = phi0[0] * 1e-12, err = phi0[0];
    int ok = maxo;
    for (int j = 1; j <= maxo; j++) {
        double d = LT[j][j] + ridge, vj = phi0[j];
        for (int k = 1; k < j; k++) {
            double ljk = LT[k][j];
            d -= ljk * ljk;
            vj -= ljk * y[k];
        }
        if (d <= min_d) {
            ok = j - 1;
            break;
        }
        double ljj = sqrt(d);
        LT[j][j] = ljj;
        double yj = vj / ljj;
        y[j] = yj;
        err -= yj * yj;
        f->err[j] = err;

        int i = j + 1;
#if LSC_NEON64_LE
        float64x2_t vljj = vdupq_n_f64(ljj);
        for (; i + 7 <= maxo; i += 8) {
            float64x2_t v01 = vld1q_f64(&LT[j][i]),     v23 = vld1q_f64(&LT[j][i + 2]);
            float64x2_t v45 = vld1q_f64(&LT[j][i + 4]), v67 = vld1q_f64(&LT[j][i + 6]);
            for (int k = 1; k < j; k++) {
                float64x2_t vljk = vdupq_n_f64(LT[k][j]);
                const double *lk = &LT[k][i];
                v01 = vsubq_f64(v01, vmulq_f64(vld1q_f64(lk),     vljk));
                v23 = vsubq_f64(v23, vmulq_f64(vld1q_f64(lk + 2), vljk));
                v45 = vsubq_f64(v45, vmulq_f64(vld1q_f64(lk + 4), vljk));
                v67 = vsubq_f64(v67, vmulq_f64(vld1q_f64(lk + 6), vljk));
            }
            vst1q_f64(&LT[j][i],     vdivq_f64(v01, vljj));
            vst1q_f64(&LT[j][i + 2], vdivq_f64(v23, vljj));
            vst1q_f64(&LT[j][i + 4], vdivq_f64(v45, vljj));
            vst1q_f64(&LT[j][i + 6], vdivq_f64(v67, vljj));
        }
        for (; i + 3 <= maxo; i += 4) {
            float64x2_t v01 = vld1q_f64(&LT[j][i]), v23 = vld1q_f64(&LT[j][i + 2]);
            for (int k = 1; k < j; k++) {
                float64x2_t vljk = vdupq_n_f64(LT[k][j]);
                v01 = vsubq_f64(v01, vmulq_f64(vld1q_f64(&LT[k][i]),     vljk));
                v23 = vsubq_f64(v23, vmulq_f64(vld1q_f64(&LT[k][i + 2]), vljk));
            }
            vst1q_f64(&LT[j][i],     vdivq_f64(v01, vljj));
            vst1q_f64(&LT[j][i + 2], vdivq_f64(v23, vljj));
        }
#endif
        for (; i <= maxo; i++) {
            double v = LT[j][i];
            for (int k = 1; k < j; k++) v -= LT[k][i] * LT[k][j];
            LT[j][i] = v / ljj;
        }
    }
    f->orders = ok;
}

static void solve(const fit *f, int m, double *a) {
    for (int i = m; i >= 1; i--) {
        double v = f->y[i];
        const double *lt_row = f->LT[i];
        for (int k = i + 1; k <= m; k++) v -= lt_row[k] * a[k];
        a[i] = v / lt_row[i];
    }
}

static int quantize(const double *a, int m, int w, block *b, uint32_t *l1_out) {
    int bits = 12 + 2 * w, lim = (1 << (bits - 1)) - 1, sh = 15;
    double mx = 1e-12;
    for (int i = 1; i <= m; i++)
        if (fabs(a[i]) > mx) mx = fabs(a[i]);
    while (sh > 0 && mx * (double)(1 << sh) > (double)lim) sh--;
    if (mx * (double)(1 << sh) > (double)lim) return 0;
    b->type = (uint8_t)m;
    b->width = (uint8_t)w;
    b->shift = (uint8_t)sh;
    uint32_t l1 = 0;
    for (int i = 1; i <= m; i++) {
        long q = lrint(a[i] * (double)(1 << sh));
        int16_t cv = (int16_t)(q > lim ? lim : q < -lim ? -lim : q);
        b->c[i - 1] = cv;
        l1 += (uint32_t)(cv < 0 ? -cv : cv);
    }
    *l1_out = l1;
    return 1;
}

/* --------------------------------------------------------------- planning */

typedef struct {
    size_t bits;
    uint32_t state;
    block b;
} choice;

static int is_const_block(const int16_t *xs, uint32_t n) {
    int16_t v0 = xs[0];
    uint32_t i = 1;
#if LSC_NEON64_LE
    int16x8_t vv = vdupq_n_s16(v0);
    for (; i + 16 <= n; i += 16) {
        uint16x8_t c0 = vceqq_s16(vld1q_s16(xs + i), vv);
        uint16x8_t c1 = vceqq_s16(vld1q_s16(xs + i + 8), vv);
        if (vminvq_u16(vandq_u16(c0, c1)) != 0xFFFFu) return 0;
    }
#endif
    for (; i < n; i++)
        if (xs[i] != v0) return 0;
    return 1;
}

/* Exact peak |x[j]| over [xs - 32, xs + n) in [0, 32768] using unsigned two's
 * complement magnitude so -32768 maps to 32768 without UB. */
static uint32_t block_peak_x(const int16_t *xs, uint32_t n) {
    const int16_t *p = xs - LSC_ORDER_MAX;
    uint32_t total = n + LSC_ORDER_MAX, i = 0, mx = 0;
#if LSC_NEON64_LE
    uint16x8_t vmax0 = vdupq_n_u16(0), vmax1 = vdupq_n_u16(0);
    for (; i + 16 <= total; i += 16) {
        int16x8_t v0 = vld1q_s16(p + i), v1 = vld1q_s16(p + i + 8);
        uint16x8_t s0 = vreinterpretq_u16_s16(vshrq_n_s16(v0, 15));
        uint16x8_t s1 = vreinterpretq_u16_s16(vshrq_n_s16(v1, 15));
        uint16x8_t a0 = vsubq_u16(veorq_u16(vreinterpretq_u16_s16(v0), s0), s0);
        uint16x8_t a1 = vsubq_u16(veorq_u16(vreinterpretq_u16_s16(v1), s1), s1);
        vmax0 = vmaxq_u16(vmax0, a0);
        vmax1 = vmaxq_u16(vmax1, a1);
    }
    mx = vmaxvq_u16(vmaxq_u16(vmax0, vmax1));
#endif
    for (; i < total; i++) {
        int32_t v = p[i];
        uint32_t av = (uint32_t)(v < 0 ? -v : v);
        if (av > mx) mx = av;
    }
    return mx;
}

/* Exact minimum extra Rice bits above 1 bit/sample over >= 64 samples starting
 * from state st (k = fast_rice_k(st), st >= 8 << k), even if all 64+ future
 * residuals are zero: sum_{t=0..63} k(s_t) under s_{t+1} = s_t - (s_t >> 3). */
static const uint16_t min_decay_64[16] = {
    0, 1, 8, 19, 37, 58, 84, 117, 155, 196, 243, 295, 353, 415, 478, 541
};

static inline size_t min_rem_bits(uint32_t rem, uint32_t st) {
    return (size_t)rem + (rem >= 64u ? min_decay_64[fast_rice_k(st)] : 0u);
}

static inline size_t cand_limit_of(size_t best_bits, int best_seq, size_t limit, int seq) {
    return best_bits < limit ? best_bits + (size_t)(seq < best_seq) : limit;
}

static inline void consider_cand(choice *best, int *best_seq, size_t bits, uint32_t st,
                                 const block *b, int seq) {
    if (bits < best->bits || (bits == best->bits && seq < *best_seq)) {
        best->bits = bits;
        best->state = st;
        best->b = *b;
        *best_seq = seq;
    }
}

#if LSC_NEON64_LE
typedef struct {
    block b;
    uint32_t l1;
    size_t base_bits;
    int is_order0;
    int seq;
} cand_spec;

static void eval_batch_x4(const encoder *E, uint32_t s, uint32_t n, uint32_t st_init,
                          const cand_spec *specs, int k_cnt, size_t limit,
                          choice *best, int *best_seq) {
    uint32x4_t vst = vdupq_n_u32(st_init);
    uint16_t *zb[4] = {
        E->zbuf + 0 * RICE_TILE, E->zbuf + 1 * RICE_TILE,
        E->zbuf + 2 * RICE_TILE, E->zbuf + 3 * RICE_TILE,
    };
    uint32_t base32[4] = {0, 0, 0, 0};
    for (int c = 0; c < k_cnt; c++) base32[c] = (uint32_t)specs[c].base_bits;
    uint32x4_t vbits = vld1q_u32(base32);

    for (uint32_t off = 0; off < n; off += RICE_TILE) {
        uint32_t len = n - off < RICE_TILE ? n - off : RICE_TILE;
        const uint16_t *zp[4];
        for (int c = 0; c < k_cnt; c++) {
            if (specs[c].is_order0) zp[c] = E->zx + s + off;
            else {
                residual_fold(E->x + s, &specs[c].b, off, len, specs[c].l1, zb[c]);
                zp[c] = zb[c];
            }
        }
        for (int c = k_cnt; c < 4; c++) zp[c] = zp[0];
        rice_bits_x4_step(zp[0], zp[1], zp[2], zp[3], len, &vst, &vbits);

        uint32_t rem = n - (off + len);
        if (rem > 0) {
            uint32_t cur[4];
            vst1q_u32(cur, vbits);
            int any_alive = 0;
            for (int c = 0; c < k_cnt; c++)
                if ((size_t)cur[c] + rem < cand_limit_of(best->bits, *best_seq, limit, specs[c].seq))
                    any_alive = 1;
            if (!any_alive) return;
        }
    }

    uint32_t tot[4], fin_st[4];
    vst1q_u32(tot, vbits);
    vst1q_u32(fin_st, vst);
    for (int c = 0; c < k_cnt; c++)
        consider_cand(best, best_seq, (size_t)tot[c], fin_st[c], &specs[c].b, specs[c].seq);
}

static void eval_batch_x8(const encoder *E, uint32_t s, uint32_t n, uint32_t st_init,
                          const cand_spec *specs, int k_cnt, size_t limit,
                          choice *best, int *best_seq) {
    if (k_cnt <= 4) {
        eval_batch_x4(E, s, n, st_init, specs, k_cnt, limit, best, best_seq);
        return;
    }
    uint32x4_t vsta = vdupq_n_u32(st_init), vstb = vdupq_n_u32(st_init);
    uint32_t ba[4] = {0}, bb[4] = {0};
    for (int c = 0; c < 4; c++) ba[c] = (uint32_t)specs[c].base_bits;
    for (int c = 4; c < k_cnt; c++) bb[c - 4] = (uint32_t)specs[c].base_bits;
    uint32x4_t vba = vld1q_u32(ba), vbb = vld1q_u32(bb);

    for (uint32_t off = 0; off < n; off += RICE_TILE) {
        uint32_t len = n - off < RICE_TILE ? n - off : RICE_TILE;
        const uint16_t *zp[8];
        for (int c = 0; c < k_cnt; c++) {
            if (specs[c].is_order0) zp[c] = E->zx + s + off;
            else {
                uint16_t *dst = E->zbuf + (size_t)c * RICE_TILE;
                residual_fold(E->x + s, &specs[c].b, off, len, specs[c].l1, dst);
                zp[c] = dst;
            }
        }
        for (int c = k_cnt; c < 8; c++) zp[c] = zp[0];
        rice_bits_x8_step(zp, len, &vsta, &vstb, &vba, &vbb);

        uint32_t rem = n - (off + len);
        if (rem > 0) {
            uint32_t ca[4], cb[4];
            vst1q_u32(ca, vba); vst1q_u32(cb, vbb);
            int any_alive = 0;
            for (int c = 0; c < k_cnt; c++) {
                uint32_t cur_b = c < 4 ? ca[c] : cb[c - 4];
                if ((size_t)cur_b + rem < cand_limit_of(best->bits, *best_seq, limit, specs[c].seq))
                    any_alive = 1;
            }
            if (!any_alive) return;
        }
    }

    uint32_t ta[4], tb[4], sa[4], sb[4];
    vst1q_u32(ta, vba); vst1q_u32(tb, vbb);
    vst1q_u32(sa, vsta); vst1q_u32(sb, vstb);
    for (int c = 0; c < 4; c++)
        consider_cand(best, best_seq, (size_t)ta[c], sa[c], &specs[c].b, specs[c].seq);
    for (int c = 4; c < k_cnt; c++)
        consider_cand(best, best_seq, (size_t)tb[c - 4], sb[c - 4], &specs[c].b, specs[c].seq);
}

/* Fused register-pipelined 1..4 candidate evaluator starting from sample offset
 * i0 (with per-lane initial Rice state st_arr and accumulated bits in base_bits),
 * allowing eval_fused_x8 to compact down when <= 4 lanes remain alive. */
static void eval_fused_x4_from(const encoder *E, uint32_t s, uint32_t i0, uint32_t n, uint32_t peak_x,
                               const uint32_t st_arr[4], const cand_spec *specs, int k_cnt, size_t limit,
                               choice *best, int *best_seq) {
    uint32_t len_rem = n - i0;
    if (k_cnt == 1) {
        uint32_t eff_l1 = ((uint64_t)specs[0].l1 * peak_x + 16384ULL <= 2147483647ULL) ? 0u : specs[0].l1;
        const uint16_t *zp = specs[0].is_order0 ? (E->zx + s + i0) : E->zbuf;
        if (!specs[0].is_order0) residual_fold(E->x + s, &specs[0].b, i0, len_rem, eff_l1, E->zbuf);
        uint32_t st = st_arr[0];
        size_t tot = specs[0].base_bits + rice_bits(zp, len_rem, &st);
        consider_cand(best, best_seq, tot, st, &specs[0].b, specs[0].seq);
        return;
    }
    if (k_cnt == 2) {
        uint32_t l0 = ((uint64_t)specs[0].l1 * peak_x + 16384ULL <= 2147483647ULL) ? 0u : specs[0].l1;
        uint32_t l1 = ((uint64_t)specs[1].l1 * peak_x + 16384ULL <= 2147483647ULL) ? 0u : specs[1].l1;
        const uint16_t *z0 = specs[0].is_order0 ? (E->zx + s + i0) : E->zbuf;
        const uint16_t *z1 = specs[1].is_order0 ? (E->zx + s + i0) : (E->zbuf + BLOCK_MAX);
        if (!specs[0].is_order0) residual_fold(E->x + s, &specs[0].b, i0, len_rem, l0, E->zbuf);
        if (!specs[1].is_order0) residual_fold(E->x + s, &specs[1].b, i0, len_rem, l1, E->zbuf + BLOCK_MAX);
        uint32_t st0 = st_arr[0], st1 = st_arr[1];
        size_t b0 = specs[0].base_bits, b1 = specs[1].base_bits;
        rice_bits_x2_scalar(z0, z1, len_rem, &st0, &st1, &b0, &b1);
        consider_cand(best, best_seq, b0, st0, &specs[0].b, specs[0].seq);
        consider_cand(best, best_seq, b1, st1, &specs[1].b, specs[1].seq);
        return;
    }

    int all_fast = 1, max_m = 0;
    for (int c = 0; c < k_cnt; c++) {
        if (!specs[c].is_order0 && (uint64_t)specs[c].l1 * peak_x + 16384ULL > 2147483647ULL) all_fast = 0;
        if (!specs[c].is_order0 && specs[c].b.type > max_m) max_m = specs[c].b.type;
    }
    if (!all_fast) {
        eval_batch_x4(E, s, n, st_arr[0], specs, k_cnt, limit, best, best_seq);
        return;
    }

    int16_t cp_t[LSC_ORDER_MAX][4];
    int32_t rnd[4], neg_sh[4], is_o0[4];
    uint32_t base32[4] = {0, 0, 0, 0};
    memset(cp_t, 0, sizeof cp_t);
    for (int c = 0; c < 4; c++) {
        int idx = c < k_cnt ? c : 0;
        base32[c] = (uint32_t)specs[idx].base_bits;
        is_o0[c] = specs[idx].is_order0;
        int sh = specs[idx].b.shift;
        rnd[c] = sh ? (1 << (sh - 1)) : 0;
        neg_sh[c] = -sh;
        if (!is_o0[c]) {
            for (int t = 0; t < specs[idx].b.type; t++) cp_t[t][c] = specs[idx].b.c[t];
        }
    }

    const int16_t *xs = E->x + s;
    const uint16_t *zxs = E->zx + s;
    uint32x4_t vst = vld1q_u32(st_arr), vbits = vld1q_u32(base32);
    const uint32x4_t c8 = vdupq_n_u32(8), c28 = vdupq_n_u32(28), c16 = vdupq_n_u32(16), c31 = vdupq_n_u32(31);
    int32x4_t vr0 = vdupq_n_s32(rnd[0]), vr1 = vdupq_n_s32(rnd[1]), vr2 = vdupq_n_s32(rnd[2]), vr3 = vdupq_n_s32(rnd[3]);
    int32x4_t vs0 = vdupq_n_s32(neg_sh[0]), vs1 = vdupq_n_s32(neg_sh[1]), vs2 = vdupq_n_s32(neg_sh[2]), vs3 = vdupq_n_s32(neg_sh[3]);

    const int can_prune = (best->bits < 16 + 16 * (size_t)n) || (limit < 16 + 16 * (size_t)n);
    uint32_t i = i0;
    for (; i + 8 <= n; i += 8) {
        if (can_prune && (i & 63u) == 0 && i > i0) {
            uint32_t cur[4], fin_s[4];
            vst1q_u32(cur, vbits);
            vst1q_u32(fin_s, vst);
            uint32_t rem = n - i;
            int alive_idx[4], na = 0;
            for (int c = 0; c < k_cnt; c++)
                if ((size_t)cur[c] + min_rem_bits(rem, fin_s[c]) <
                    cand_limit_of(best->bits, *best_seq, limit, specs[c].seq))
                    alive_idx[na++] = c;
            if (na == 0) return;
            if (na <= 2 && rem >= 64) {
                cand_spec sub[4];
                uint32_t sub_st[4] = {0};
                for (int j = 0; j < na; j++) {
                    int c = alive_idx[j];
                    sub[j] = specs[c];
                    sub[j].base_bits = cur[c];
                    sub_st[j] = fin_s[c];
                }
                eval_fused_x4_from(E, s, i, n, peak_x, sub_st, sub, na, limit, best, best_seq);
                return;
            }
        }
        int32x4_t a0l = vr0, a0h = vr0, a1l = vr1, a1h = vr1, a2l = vr2, a2h = vr2, a3l = vr3, a3h = vr3;
        int t = 0;
        for (; t + 2 <= max_m; t += 2) {
            int16x8_t h0 = vld1q_s16(xs + (int64_t)i - 1 - t), h1 = vld1q_s16(xs + (int64_t)i - 2 - t);
            int16x4_t h0l = vget_low_s16(h0), h1l = vget_low_s16(h1);
            int16x4_t ct0 = vld1_s16(cp_t[t]), ct1 = vld1_s16(cp_t[t + 1]);
            a0l = vmlal_lane_s16(a0l, h0l, ct0, 0); a0h = vmlal_high_lane_s16(a0h, h0, ct0, 0);
            a1l = vmlal_lane_s16(a1l, h0l, ct0, 1); a1h = vmlal_high_lane_s16(a1h, h0, ct0, 1);
            a2l = vmlal_lane_s16(a2l, h0l, ct0, 2); a2h = vmlal_high_lane_s16(a2h, h0, ct0, 2);
            a3l = vmlal_lane_s16(a3l, h0l, ct0, 3); a3h = vmlal_high_lane_s16(a3h, h0, ct0, 3);
            a0l = vmlal_lane_s16(a0l, h1l, ct1, 0); a0h = vmlal_high_lane_s16(a0h, h1, ct1, 0);
            a1l = vmlal_lane_s16(a1l, h1l, ct1, 1); a1h = vmlal_high_lane_s16(a1h, h1, ct1, 1);
            a2l = vmlal_lane_s16(a2l, h1l, ct1, 2); a2h = vmlal_high_lane_s16(a2h, h1, ct1, 2);
            a3l = vmlal_lane_s16(a3l, h1l, ct1, 3); a3h = vmlal_high_lane_s16(a3h, h1, ct1, 3);
        }
        for (; t < max_m; t++) {
            int16x8_t h = vld1q_s16(xs + (int64_t)i - 1 - t);
            int16x4_t hl = vget_low_s16(h), ct = vld1_s16(cp_t[t]);
            a0l = vmlal_lane_s16(a0l, hl, ct, 0); a0h = vmlal_high_lane_s16(a0h, h, ct, 0);
            a1l = vmlal_lane_s16(a1l, hl, ct, 1); a1h = vmlal_high_lane_s16(a1h, h, ct, 1);
            a2l = vmlal_lane_s16(a2l, hl, ct, 2); a2h = vmlal_high_lane_s16(a2h, h, ct, 2);
            a3l = vmlal_lane_s16(a3l, hl, ct, 3); a3h = vmlal_high_lane_s16(a3h, h, ct, 3);
        }
        uint16x8_t xvec = vreinterpretq_u16_s16(vld1q_s16(xs + i));
        uint16x8_t z0, z1, z2, z3;
#define FINISH_Z4(zv, idx, al, ah, vsh)                                                        \
        if (is_o0[idx]) {                                                                      \
            zv = vld1q_u16(zxs + i);                                                           \
        } else {                                                                               \
            uint16x8_t pv = vcombine_u16(vmovn_u32(vreinterpretq_u32_s32(vshlq_s32(al, vsh))), \
                                         vmovn_u32(vreinterpretq_u32_s32(vshlq_s32(ah, vsh))));\
            int16x8_t rv = vreinterpretq_s16_u16(vsubq_u16(xvec, pv));                         \
            zv = veorq_u16(vshlq_n_u16(vreinterpretq_u16_s16(rv), 1),                          \
                           vreinterpretq_u16_s16(vshrq_n_s16(rv, 15)));                        \
        }
        FINISH_Z4(z0, 0, a0l, a0h, vs0)
        FINISH_Z4(z1, 1, a1l, a1h, vs1)
        FINISH_Z4(z2, 2, a2l, a2h, vs2)
        FINISH_Z4(z3, 3, a3l, a3h, vs3)
#undef FINISH_Z4
        vbits = vaddq_u32(vbits, vdupq_n_u32(8));
        RICE_OCTET_X4(vst, vbits, z0, z1, z2, z3, c8, c28, c16, c31);
    }
    if (i < n) {
        uint32_t rem = n - i;
        const uint16_t *zp[4];
        for (int c = 0; c < k_cnt; c++) {
            if (specs[c].is_order0) zp[c] = zxs + i;
            else {
                residual_fold(xs, &specs[c].b, i, rem, 0u, E->zbuf + (size_t)c * 16);
                zp[c] = E->zbuf + (size_t)c * 16;
            }
        }
        for (int c = k_cnt; c < 4; c++) zp[c] = zp[0];
        rice_bits_x4_step(zp[0], zp[1], zp[2], zp[3], rem, &vst, &vbits);
    }

    uint32_t tot[4], fin_st[4];
    vst1q_u32(tot, vbits);
    vst1q_u32(fin_st, vst);
    for (int c = 0; c < k_cnt; c++)
        consider_cand(best, best_seq, (size_t)tot[c], fin_st[c], &specs[c].b, specs[c].seq);
}

static inline void eval_fused_x4(const encoder *E, uint32_t s, uint32_t n, uint32_t peak_x, uint32_t st_init,
                                 const cand_spec *specs, int k_cnt, size_t limit, choice *best, int *best_seq) {
    uint32_t st_arr[4] = {st_init, st_init, st_init, st_init};
    eval_fused_x4_from(E, s, 0, n, peak_x, st_arr, specs, k_cnt, limit, best, best_seq);
}

static void eval_fused_x8(const encoder *E, uint32_t s, uint32_t n, uint32_t peak_x, uint32_t st_init,
                          const cand_spec *in_specs, int k_cnt, size_t limit, choice *best, int *best_seq) {
    if (k_cnt <= 4) {
        eval_fused_x4(E, s, n, peak_x, st_init, in_specs, k_cnt, limit, best, best_seq);
        return;
    }
    /* Sort candidates by ascending order m so lanes 0..3 finish at max_m_lo
     * and taps max_m_lo..max_m_hi only execute on lanes 4..7. */
    cand_spec specs[8];
    for (int c = 0; c < k_cnt; c++) specs[c] = in_specs[c];
    for (int c = 1; c < k_cnt; c++) {
        cand_spec key = specs[c];
        int j = c - 1;
        while (j >= 0 && specs[j].b.type > key.b.type) {
            specs[j + 1] = specs[j];
            j--;
        }
        specs[j + 1] = key;
    }
    int max_m_lo = specs[3].b.type, max_m_hi = specs[k_cnt - 1].b.type;

    int16_t cp_t[LSC_ORDER_MAX][8];
    int32_t rnd[8], neg_sh[8];
    uint32_t ba[4] = {0}, bb[4] = {0};
    memset(cp_t, 0, sizeof cp_t);
    for (int c = 0; c < 8; c++) {
        int idx = c < k_cnt ? c : 0;
        if (c < 4) ba[c] = (uint32_t)specs[idx].base_bits;
        else bb[c - 4] = (uint32_t)specs[idx].base_bits;
        int sh = specs[idx].b.shift;
        rnd[c] = sh ? (1 << (sh - 1)) : 0;
        neg_sh[c] = -sh;
        if (c < k_cnt) {
            for (int t = 0; t < specs[c].b.type; t++) cp_t[t][c] = specs[c].b.c[t];
        }
    }

    const int16_t *xs = E->x + s;
    uint32x4_t vsta = vdupq_n_u32(st_init), vstb = vdupq_n_u32(st_init);
    uint32x4_t vba = vld1q_u32(ba), vbb = vld1q_u32(bb);
    const uint32x4_t c8 = vdupq_n_u32(8), c28 = vdupq_n_u32(28), c16 = vdupq_n_u32(16), c31 = vdupq_n_u32(31);

    uint32_t i = 0;
    for (; i + 8 <= n; i += 8) {
        if ((i & 63u) == 0 && i > 0) {
            uint32_t ca[4], cb[4], sa[4], sb[4];
            vst1q_u32(ca, vba); vst1q_u32(cb, vbb);
            vst1q_u32(sa, vsta); vst1q_u32(sb, vstb);
            uint32_t rem = n - i;
            int alive_idx[8], na = 0;
            for (int c = 0; c < k_cnt; c++) {
                uint32_t cur_b = c < 4 ? ca[c] : cb[c - 4];
                uint32_t cur_s = c < 4 ? sa[c] : sb[c - 4];
                if ((size_t)cur_b + min_rem_bits(rem, cur_s) <
                    cand_limit_of(best->bits, *best_seq, limit, specs[c].seq))
                    alive_idx[na++] = c;
            }
            if (na == 0) return;
            if (na <= 4 && rem >= 64) {
                cand_spec sub[4];
                uint32_t sub_st[4] = {0};
                for (int j = 0; j < na; j++) {
                    int c = alive_idx[j];
                    sub[j] = specs[c];
                    sub[j].base_bits = c < 4 ? ca[c] : cb[c - 4];
                    sub_st[j] = c < 4 ? sa[c] : sb[c - 4];
                }
                for (int j = na; j < 4; j++) { sub[j] = sub[0]; sub_st[j] = sub_st[0]; }
                eval_fused_x4_from(E, s, i, n, peak_x, sub_st, sub, na, limit, best, best_seq);
                return;
            }
        }
        int32x4_t a0l = vdupq_n_s32(rnd[0]), a0h = a0l;
        int32x4_t a1l = vdupq_n_s32(rnd[1]), a1h = a1l;
        int32x4_t a2l = vdupq_n_s32(rnd[2]), a2h = a2l;
        int32x4_t a3l = vdupq_n_s32(rnd[3]), a3h = a3l;
        int32x4_t a4l = vdupq_n_s32(rnd[4]), a4h = a4l;
        int32x4_t a5l = vdupq_n_s32(rnd[5]), a5h = a5l;
        int32x4_t a6l = vdupq_n_s32(rnd[6]), a6h = a6l;
        int32x4_t a7l = vdupq_n_s32(rnd[7]), a7h = a7l;

        int t = 0;
        for (; t + 2 <= max_m_lo; t += 2) {
            int16x8_t h0 = vld1q_s16(xs + (int64_t)i - 1 - t), ct0 = vld1q_s16(cp_t[t]);
            int16x8_t h1 = vld1q_s16(xs + (int64_t)i - 2 - t), ct1 = vld1q_s16(cp_t[t + 1]);
            int16x4_t h0l = vget_low_s16(h0), c0l = vget_low_s16(ct0), c0h = vget_high_s16(ct0);
            int16x4_t h1l = vget_low_s16(h1), c1l = vget_low_s16(ct1), c1h = vget_high_s16(ct1);
            a0l = vmlal_lane_s16(a0l, h0l, c0l, 0); a0h = vmlal_high_lane_s16(a0h, h0, c0l, 0);
            a1l = vmlal_lane_s16(a1l, h0l, c0l, 1); a1h = vmlal_high_lane_s16(a1h, h0, c0l, 1);
            a2l = vmlal_lane_s16(a2l, h0l, c0l, 2); a2h = vmlal_high_lane_s16(a2h, h0, c0l, 2);
            a3l = vmlal_lane_s16(a3l, h0l, c0l, 3); a3h = vmlal_high_lane_s16(a3h, h0, c0l, 3);
            a4l = vmlal_lane_s16(a4l, h0l, c0h, 0); a4h = vmlal_high_lane_s16(a4h, h0, c0h, 0);
            a5l = vmlal_lane_s16(a5l, h0l, c0h, 1); a5h = vmlal_high_lane_s16(a5h, h0, c0h, 1);
            a6l = vmlal_lane_s16(a6l, h0l, c0h, 2); a6h = vmlal_high_lane_s16(a6h, h0, c0h, 2);
            a7l = vmlal_lane_s16(a7l, h0l, c0h, 3); a7h = vmlal_high_lane_s16(a7h, h0, c0h, 3);
            a0l = vmlal_lane_s16(a0l, h1l, c1l, 0); a0h = vmlal_high_lane_s16(a0h, h1, c1l, 0);
            a1l = vmlal_lane_s16(a1l, h1l, c1l, 1); a1h = vmlal_high_lane_s16(a1h, h1, c1l, 1);
            a2l = vmlal_lane_s16(a2l, h1l, c1l, 2); a2h = vmlal_high_lane_s16(a2h, h1, c1l, 2);
            a3l = vmlal_lane_s16(a3l, h1l, c1l, 3); a3h = vmlal_high_lane_s16(a3h, h1, c1l, 3);
            a4l = vmlal_lane_s16(a4l, h1l, c1h, 0); a4h = vmlal_high_lane_s16(a4h, h1, c1h, 0);
            a5l = vmlal_lane_s16(a5l, h1l, c1h, 1); a5h = vmlal_high_lane_s16(a5h, h1, c1h, 1);
            a6l = vmlal_lane_s16(a6l, h1l, c1h, 2); a6h = vmlal_high_lane_s16(a6h, h1, c1h, 2);
            a7l = vmlal_lane_s16(a7l, h1l, c1h, 3); a7h = vmlal_high_lane_s16(a7h, h1, c1h, 3);
        }
        for (; t < max_m_lo; t++) {
            int16x8_t h = vld1q_s16(xs + (int64_t)i - 1 - t), ct = vld1q_s16(cp_t[t]);
            int16x4_t hl = vget_low_s16(h), ctl = vget_low_s16(ct), cth = vget_high_s16(ct);
            a0l = vmlal_lane_s16(a0l, hl, ctl, 0); a0h = vmlal_high_lane_s16(a0h, h, ctl, 0);
            a1l = vmlal_lane_s16(a1l, hl, ctl, 1); a1h = vmlal_high_lane_s16(a1h, h, ctl, 1);
            a2l = vmlal_lane_s16(a2l, hl, ctl, 2); a2h = vmlal_high_lane_s16(a2h, h, ctl, 2);
            a3l = vmlal_lane_s16(a3l, hl, ctl, 3); a3h = vmlal_high_lane_s16(a3h, h, ctl, 3);
            a4l = vmlal_lane_s16(a4l, hl, cth, 0); a4h = vmlal_high_lane_s16(a4h, h, cth, 0);
            a5l = vmlal_lane_s16(a5l, hl, cth, 1); a5h = vmlal_high_lane_s16(a5h, h, cth, 1);
            a6l = vmlal_lane_s16(a6l, hl, cth, 2); a6h = vmlal_high_lane_s16(a6h, h, cth, 2);
            a7l = vmlal_lane_s16(a7l, hl, cth, 3); a7h = vmlal_high_lane_s16(a7h, h, cth, 3);
        }
        for (; t + 2 <= max_m_hi; t += 2) {
            int16x8_t h0 = vld1q_s16(xs + (int64_t)i - 1 - t), h1 = vld1q_s16(xs + (int64_t)i - 2 - t);
            int16x4_t h0l = vget_low_s16(h0), c0h = vld1_s16(&cp_t[t][4]);
            int16x4_t h1l = vget_low_s16(h1), c1h = vld1_s16(&cp_t[t + 1][4]);
            a4l = vmlal_lane_s16(a4l, h0l, c0h, 0); a4h = vmlal_high_lane_s16(a4h, h0, c0h, 0);
            a5l = vmlal_lane_s16(a5l, h0l, c0h, 1); a5h = vmlal_high_lane_s16(a5h, h0, c0h, 1);
            a6l = vmlal_lane_s16(a6l, h0l, c0h, 2); a6h = vmlal_high_lane_s16(a6h, h0, c0h, 2);
            a7l = vmlal_lane_s16(a7l, h0l, c0h, 3); a7h = vmlal_high_lane_s16(a7h, h0, c0h, 3);
            a4l = vmlal_lane_s16(a4l, h1l, c1h, 0); a4h = vmlal_high_lane_s16(a4h, h1, c1h, 0);
            a5l = vmlal_lane_s16(a5l, h1l, c1h, 1); a5h = vmlal_high_lane_s16(a5h, h1, c1h, 1);
            a6l = vmlal_lane_s16(a6l, h1l, c1h, 2); a6h = vmlal_high_lane_s16(a6h, h1, c1h, 2);
            a7l = vmlal_lane_s16(a7l, h1l, c1h, 3); a7h = vmlal_high_lane_s16(a7h, h1, c1h, 3);
        }
        for (; t < max_m_hi; t++) {
            int16x8_t h = vld1q_s16(xs + (int64_t)i - 1 - t);
            int16x4_t hl = vget_low_s16(h), cth = vld1_s16(&cp_t[t][4]);
            a4l = vmlal_lane_s16(a4l, hl, cth, 0); a4h = vmlal_high_lane_s16(a4h, h, cth, 0);
            a5l = vmlal_lane_s16(a5l, hl, cth, 1); a5h = vmlal_high_lane_s16(a5h, h, cth, 1);
            a6l = vmlal_lane_s16(a6l, hl, cth, 2); a6h = vmlal_high_lane_s16(a6h, h, cth, 2);
            a7l = vmlal_lane_s16(a7l, hl, cth, 3); a7h = vmlal_high_lane_s16(a7h, h, cth, 3);
        }

        uint16x8_t xvec = vreinterpretq_u16_s16(vld1q_s16(xs + i));
        uint16x8_t z0, z1, z2, z3, z4, z5, z6, z7;
#define FINISH_Z8(zv, idx, al, ah)                                                             \
        do {                                                                                   \
            int32x4_t vsh_ = vdupq_n_s32(neg_sh[idx]);                                         \
            uint16x8_t pv_ = vcombine_u16(vmovn_u32(vreinterpretq_u32_s32(vshlq_s32(al, vsh_))),\
                                          vmovn_u32(vreinterpretq_u32_s32(vshlq_s32(ah, vsh_))));\
            int16x8_t rv_ = vreinterpretq_s16_u16(vsubq_u16(xvec, pv_));                       \
            zv = veorq_u16(vshlq_n_u16(vreinterpretq_u16_s16(rv_), 1),                         \
                           vreinterpretq_u16_s16(vshrq_n_s16(rv_, 15)));                       \
        } while (0)
        FINISH_Z8(z0, 0, a0l, a0h); FINISH_Z8(z1, 1, a1l, a1h);
        FINISH_Z8(z2, 2, a2l, a2h); FINISH_Z8(z3, 3, a3l, a3h);
        FINISH_Z8(z4, 4, a4l, a4h); FINISH_Z8(z5, 5, a5l, a5h);
        FINISH_Z8(z6, 6, a6l, a6h); FINISH_Z8(z7, 7, a7l, a7h);
#undef FINISH_Z8

        vba = vaddq_u32(vba, vdupq_n_u32(8));
        vbb = vaddq_u32(vbb, vdupq_n_u32(8));
        {
            uint16x8_t ea01 = vtrn1q_u16(z0, z1), oa01 = vtrn2q_u16(z0, z1);
            uint16x8_t ea23 = vtrn1q_u16(z2, z3), oa23 = vtrn2q_u16(z2, z3);
            uint16x8_t eb01 = vtrn1q_u16(z4, z5), ob01 = vtrn2q_u16(z4, z5);
            uint16x8_t eb23 = vtrn1q_u16(z6, z7), ob23 = vtrn2q_u16(z6, z7);
            uint16x8_t sa04 = vreinterpretq_u16_u32(vtrn1q_u32(vreinterpretq_u32_u16(ea01), vreinterpretq_u32_u16(ea23)));
            uint16x8_t sa26 = vreinterpretq_u16_u32(vtrn2q_u32(vreinterpretq_u32_u16(ea01), vreinterpretq_u32_u16(ea23)));
            uint16x8_t sa15 = vreinterpretq_u16_u32(vtrn1q_u32(vreinterpretq_u32_u16(oa01), vreinterpretq_u32_u16(oa23)));
            uint16x8_t sa37 = vreinterpretq_u16_u32(vtrn2q_u32(vreinterpretq_u32_u16(oa01), vreinterpretq_u32_u16(oa23)));
            uint16x8_t sb04 = vreinterpretq_u16_u32(vtrn1q_u32(vreinterpretq_u32_u16(eb01), vreinterpretq_u32_u16(eb23)));
            uint16x8_t sb26 = vreinterpretq_u16_u32(vtrn2q_u32(vreinterpretq_u32_u16(eb01), vreinterpretq_u32_u16(eb23)));
            uint16x8_t sb15 = vreinterpretq_u16_u32(vtrn1q_u32(vreinterpretq_u32_u16(ob01), vreinterpretq_u32_u16(ob23)));
            uint16x8_t sb37 = vreinterpretq_u16_u32(vtrn2q_u32(vreinterpretq_u32_u16(ob01), vreinterpretq_u32_u16(ob23)));
            RICE_STEP_VEC4(vsta, vba, vmovl_u16(vget_low_u16(sa04)), c8, c28, c16, c31);
            RICE_STEP_VEC4(vstb, vbb, vmovl_u16(vget_low_u16(sb04)), c8, c28, c16, c31);
            RICE_STEP_VEC4(vsta, vba, vmovl_u16(vget_low_u16(sa15)), c8, c28, c16, c31);
            RICE_STEP_VEC4(vstb, vbb, vmovl_u16(vget_low_u16(sb15)), c8, c28, c16, c31);
            RICE_STEP_VEC4(vsta, vba, vmovl_u16(vget_low_u16(sa26)), c8, c28, c16, c31);
            RICE_STEP_VEC4(vstb, vbb, vmovl_u16(vget_low_u16(sb26)), c8, c28, c16, c31);
            RICE_STEP_VEC4(vsta, vba, vmovl_u16(vget_low_u16(sa37)), c8, c28, c16, c31);
            RICE_STEP_VEC4(vstb, vbb, vmovl_u16(vget_low_u16(sb37)), c8, c28, c16, c31);
            RICE_STEP_VEC4(vsta, vba, vmovl_high_u16(sa04), c8, c28, c16, c31);
            RICE_STEP_VEC4(vstb, vbb, vmovl_high_u16(sb04), c8, c28, c16, c31);
            RICE_STEP_VEC4(vsta, vba, vmovl_high_u16(sa15), c8, c28, c16, c31);
            RICE_STEP_VEC4(vstb, vbb, vmovl_high_u16(sb15), c8, c28, c16, c31);
            RICE_STEP_VEC4(vsta, vba, vmovl_high_u16(sa26), c8, c28, c16, c31);
            RICE_STEP_VEC4(vstb, vbb, vmovl_high_u16(sb26), c8, c28, c16, c31);
            RICE_STEP_VEC4(vsta, vba, vmovl_high_u16(sa37), c8, c28, c16, c31);
            RICE_STEP_VEC4(vstb, vbb, vmovl_high_u16(sb37), c8, c28, c16, c31);
        }
    }
    if (i < n) {
        uint32_t rem = n - i;
        const uint16_t *zp[8];
        for (int c = 0; c < k_cnt; c++) {
            uint16_t *dst = E->zbuf + (size_t)c * 16;
            residual_fold(xs, &specs[c].b, i, rem, 0u, dst);
            zp[c] = dst;
        }
        for (int c = k_cnt; c < 8; c++) zp[c] = zp[0];
        rice_bits_x8_step(zp, rem, &vsta, &vstb, &vba, &vbb);
    }

    uint32_t ta[4], tb[4], sa[4], sb[4];
    vst1q_u32(ta, vba); vst1q_u32(tb, vbb);
    vst1q_u32(sa, vsta); vst1q_u32(sb, vstb);
    for (int c = 0; c < 4; c++)
        consider_cand(best, best_seq, (size_t)ta[c], sa[c], &specs[c].b, specs[c].seq);
    for (int c = 4; c < k_cnt; c++)
        consider_cand(best, best_seq, (size_t)tb[c - 4], sb[c - 4], &specs[c].b, specs[c].seq);
}
#undef RICE_OCTET_X4
#undef RICE_STEP_VEC4
#else
static void try_lpc_scalar(const encoder *E, const double *a, int m, int w, block cand, uint32_t peak_x,
                           size_t limit, uint32_t st, int seq, choice *best, int *best_seq,
                           block *prev_b, int *have_prev) {
    uint32_t l1 = 0;
    size_t side = (size_t)m * (size_t)(12 + 2 * w);
    if (16 + side + cand.n >= cand_limit_of(best->bits, *best_seq, limit, seq)) return;
    if (!quantize(a, m, w, &cand, &l1)) return;
    if (*have_prev && cand.shift == prev_b->shift &&
        memcmp(cand.c, prev_b->c, (size_t)m * sizeof(int16_t)) == 0)
        return;
    *prev_b = cand;
    *have_prev = 1;
    uint32_t eff_l1 = ((uint64_t)l1 * peak_x + 16384ULL <= 2147483647ULL) ? 0u : l1;
    residual_fold(E->x + cand.start, &cand, 0, cand.n, eff_l1, E->zbuf);
    size_t bits = 16 + side + rice_bits(E->zbuf, cand.n, &st);
    consider_cand(best, best_seq, bits, st, &cand, seq);
}
#endif

static size_t plan_block(const encoder *E, uint32_t s, uint32_t n, int size_code, int known_const,
                         const int64_t *pre_phi0, size_t limit, uint32_t *st, block *out) {
    const int16_t *x = E->x;
    block cand = {s, n, (uint8_t)size_code, 0, 0, 0, {0}};
    if (known_const > 0 || (known_const < 0 && is_const_block(x + s, n))) {
        cand.type = LSC_TYPE_CONST;
        *out = cand;
        return 32;
    }
    choice best = {16 + 16 * (size_t)n, *st, cand};
    best.b.type = LSC_TYPE_VERBATIM;
    size_t min_body = min_rem_bits(n, *st);
    if (16 + min_body >= limit) {
        *out = best.b;
        return best.bits;
    }

    fit f;
    int maxo = n / 2 < LSC_ORDER_MAX ? (int)n / 2 : LSC_ORDER_MAX;
    f.orders = 0;
    if (maxo >= 1) lpc_fit(E, s, n, maxo, pre_phi0, &f);
    int top = 0;
    while (top < N_ORDERS && orders[top] <= f.orders) top++;
    double a_buf[LSC_ORDER_MAX + 1];
    uint32_t peak_x = block_peak_x(x + s, n);
    int best_seq = 1000;

#if LSC_NEON64_LE
    if (E->level == LSC_MAX && top > 0) {
        /* Sort LPC orders by MDL estimate so the near-optimal order runs first
         * with order-0 in one 4-lane pass, tightening best.bits immediately so
         * inferior batches prune together while canonical seq preserves exact ties. */
        double gbits[N_ORDERS];
        int ord_idx[N_ORDERS];
        for (int oi = 0; oi < top; oi++) {
            double v = f.err[orders[oi]] / (double)n;
            gbits[oi] = 14.0 * orders[oi] + 0.5 * (double)n * log2(v > 1.0 ? v : 1.0);
            ord_idx[oi] = oi;
        }
        for (int i = 1; i < top; i++) {
            int key_i = ord_idx[i];
            double key_g = gbits[key_i];
            int j = i - 1;
            while (j >= 0 && gbits[ord_idx[j]] > key_g) {
                ord_idx[j + 1] = ord_idx[j];
                j--;
            }
            ord_idx[j + 1] = key_i;
        }
        /* Keep top 3 MDL orders first to find the global optimum immediately,
         * then group remaining orders by ascending tap count m so low-order
         * batches never pay high-order tap loops. */
        for (int i = 4; i < top; i++) {
            int key_i = ord_idx[i];
            int j = i - 1;
            while (j >= 3 && ord_idx[j] > key_i) {
                ord_idx[j + 1] = ord_idx[j];
                j--;
            }
            ord_idx[j + 1] = key_i;
        }

        cand_spec wide_b[45];
        int nwide = 0;
        {
            cand_spec first_b[4];
            int nf = 0, oi0 = ord_idx[0], m0 = orders[oi0];
            first_b[nf++] = (cand_spec){cand, 0u, 16, 1, 0};
            solve(&f, m0, a_buf);
            block prev_b = {0};
            int have_prev = 0;
            for (int w = 0; w <= 2; w++) {
                int seq = 1 + 3 * oi0 + w;
                size_t base_bits = 16 + (size_t)m0 * (size_t)(12 + 2 * w);
                if (base_bits + n >= cand_limit_of(best.bits, best_seq, limit, seq)) continue;
                block cb = cand;
                uint32_t l1 = 0;
                if (!quantize(a_buf, m0, w, &cb, &l1)) continue;
                if (have_prev && cb.shift == prev_b.shift &&
                    memcmp(cb.c, prev_b.c, (size_t)m0 * sizeof(int16_t)) == 0)
                    continue;
                prev_b = cb;
                have_prev = 1;
                if ((uint64_t)l1 * peak_x + 16384ULL <= 2147483647ULL)
                    first_b[nf++] = (cand_spec){cb, 0u, base_bits, 0, seq};
                else
                    wide_b[nwide++] = (cand_spec){cb, l1, base_bits, 0, seq};
            }
            eval_fused_x4(E, s, n, peak_x, *st, first_b, nf, limit, &best, &best_seq);
        }

        cand_spec fast_b[8];
        int nfast = 0;
        for (int rank = 1; rank < top; rank++) {
            int oi = ord_idx[rank], m = orders[oi];
            if (16 + (size_t)m * 12u + min_body >= cand_limit_of(best.bits, best_seq, limit, 1 + 3 * oi))
                continue;
            solve(&f, m, a_buf);
            block prev_b = {0};
            int have_prev = 0;
            for (int w = 0; w <= 2; w++) {
                int seq = 1 + 3 * oi + w;
                size_t base_bits = 16 + (size_t)m * (size_t)(12 + 2 * w);
                if (base_bits + min_body >= cand_limit_of(best.bits, best_seq, limit, seq)) continue;
                block cb = cand;
                uint32_t l1 = 0;
                if (!quantize(a_buf, m, w, &cb, &l1)) continue;
                if (have_prev && cb.shift == prev_b.shift &&
                    memcmp(cb.c, prev_b.c, (size_t)m * sizeof(int16_t)) == 0)
                    continue;
                prev_b = cb;
                have_prev = 1;
                if ((uint64_t)l1 * peak_x + 16384ULL <= 2147483647ULL) {
                    fast_b[nfast++] = (cand_spec){cb, 0u, base_bits, 0, seq};
                    if (nfast == 8) {
                        eval_fused_x8(E, s, n, peak_x, *st, fast_b, 8, limit, &best, &best_seq);
                        nfast = 0;
                    }
                } else {
                    wide_b[nwide++] = (cand_spec){cb, l1, base_bits, 0, seq};
                }
            }
        }
        if (nfast > 0) eval_fused_x8(E, s, n, peak_x, *st, fast_b, nfast, limit, &best, &best_seq);

        cand_spec wb_run[8];
        int nwr = 0;
        for (int wi = 0; wi < nwide; wi++) {
            if (wide_b[wi].base_bits + n >= cand_limit_of(best.bits, best_seq, limit, wide_b[wi].seq))
                continue;
            wb_run[nwr++] = wide_b[wi];
            if (nwr == 8) {
                eval_batch_x8(E, s, n, *st, wb_run, 8, limit, &best, &best_seq);
                nwr = 0;
            }
        }
        if (nwr > 0) eval_batch_x8(E, s, n, *st, wb_run, nwr, limit, &best, &best_seq);
    } else if (top > 0) {
        int guess = 0;
        double guess_bits = HUGE_VAL;
        for (int oi = 0; oi < top; oi++) {
            double v = f.err[orders[oi]] / (double)n;
            double bits = 14.0 * orders[oi] + 0.5 * (double)n * log2(v > 1.0 ? v : 1.0);
            if (bits < guess_bits) {
                guess_bits = bits;
                guess = oi;
            }
        }
        cand_spec batch[4];
        int nb = 0, seq = 0;
        batch[nb++] = (cand_spec){cand, 0, 16, 1, seq++};
        int mg = orders[guess];
        solve(&f, mg, a_buf);
        block prev_b = {0};
        int have_prev = 0;
        for (int w = 0; w <= 2; w++, seq++) {
            size_t base_bits = 16 + (size_t)mg * (size_t)(12 + 2 * w);
            if (base_bits + n >= best.bits) continue;
            block cb = cand;
            uint32_t l1 = 0;
            if (!quantize(a_buf, mg, w, &cb, &l1)) continue;
            if (have_prev && cb.shift == prev_b.shift &&
                memcmp(cb.c, prev_b.c, (size_t)mg * sizeof(int16_t)) == 0)
                continue;
            prev_b = cb;
            have_prev = 1;
            batch[nb++] = (cand_spec){cb, l1, base_bits, 0, seq};
        }
        /* Step 1 bounds against best.bits (not limit) because Step 2 picks w
         * from Step 1's winner even when Step 1 itself exceeds limit. */
        eval_fused_x4(E, s, n, peak_x, *st, batch, nb, best.bits, &best, &best_seq);

        int w = best.b.type >= 1 && best.b.type <= LSC_ORDER_MAX ? best.b.width : 1;
        nb = 0;
        for (int oi = guess - 1; oi <= guess + 1; oi += 2, seq++) {
            if (oi >= 0 && oi < top) {
                int m = orders[oi];
                size_t base_bits = 16 + (size_t)m * (size_t)(12 + 2 * w);
                if (base_bits + min_body >= cand_limit_of(best.bits, best_seq, limit, seq)) continue;
                solve(&f, m, a_buf);
                block cb = cand;
                uint32_t l1 = 0;
                if (quantize(a_buf, m, w, &cb, &l1))
                    batch[nb++] = (cand_spec){cb, l1, base_bits, 0, seq};
            }
        }
        if (nb > 0) eval_fused_x4(E, s, n, peak_x, *st, batch, nb, limit, &best, &best_seq);
    } else {
        uint32_t st0 = *st;
        size_t b0 = 16 + rice_bits(E->zx + s, n, &st0);
        consider_cand(&best, &best_seq, b0, st0, &cand, 0);
    }
#else
    {
        uint32_t st0 = *st;
        size_t b0 = 16 + rice_bits(E->zx + s, n, &st0);
        consider_cand(&best, &best_seq, b0, st0, &cand, 0);
    }
    if (E->level == LSC_MAX && top > 0) {
        for (int oi = 0; oi < top; oi++) {
            int m = orders[oi];
            if (16 + (size_t)m * 12u + n >= cand_limit_of(best.bits, best_seq, limit, 1 + 3 * oi)) continue;
            solve(&f, m, a_buf);
            block prev_b = {0};
            int have_prev = 0;
            for (int w = 0; w <= 2; w++)
                try_lpc_scalar(E, a_buf, m, w, cand, peak_x, limit, *st, 1 + 3 * oi + w,
                               &best, &best_seq, &prev_b, &have_prev);
        }
    } else if (top > 0) {
        int guess = 0;
        double guess_bits = HUGE_VAL;
        for (int oi = 0; oi < top; oi++) {
            double v = f.err[orders[oi]] / (double)n;
            double bits = 14.0 * orders[oi] + 0.5 * (double)n * log2(v > 1.0 ? v : 1.0);
            if (bits < guess_bits) {
                guess_bits = bits;
                guess = oi;
            }
        }
        solve(&f, orders[guess], a_buf);
        block prev_b = {0};
        int have_prev = 0, seq = 1;
        for (int w = 0; w <= 2; w++, seq++)
            try_lpc_scalar(E, a_buf, orders[guess], w, cand, peak_x, best.bits, *st, seq,
                           &best, &best_seq, &prev_b, &have_prev);
        int w = best.b.type >= 1 && best.b.type <= LSC_ORDER_MAX ? best.b.width : 1;
        for (int oi = guess - 1; oi <= guess + 1; oi += 2, seq++) {
            if (oi >= 0 && oi < top) {
                solve(&f, orders[oi], a_buf);
                int hp = 0;
                try_lpc_scalar(E, a_buf, orders[oi], w, cand, peak_x, limit, *st, seq,
                               &best, &best_seq, &prev_b, &hp);
            }
        }
    }
#endif

    *st = best.state;
    *out = best.b;
    return best.bits;
}

static inline uint32_t popcnt16(uint32_t v) {
#if defined(__GNUC__) || defined(__clang__)
    return (uint32_t)__builtin_popcount(v & 0xFFFFu);
#else
    uint32_t c = 0;
    v &= 0xFFFFu;
    while (v) { v &= v - 1u; c++; }
    return c;
#endif
}

static size_t plan_span_rec(const encoder *E, uint32_t span_s, uint32_t s, uint32_t n, int size_code,
                            uint32_t const_mask, const int64_t pref_phi0[17][LSC_ORDER_MAX + 1],
                            size_t limit, uint32_t *st, block *out, uint32_t *count) {
    int64_t sub_phi0[LSC_ORDER_MAX + 1];
    const int64_t *p_phi = NULL;
    int known_const = -1;
    uint32_t l0 = 0, n_leaves = 0;
    if (pref_phi0) {
        l0 = (s - span_s) >> 8;
        uint32_t l1 = (s + n - span_s) >> 8;
        n_leaves = l1 - l0;
        uint32_t all_m = (1u << n_leaves) - 1u;
        if (((const_mask >> l0) & all_m) == all_m) {
            int same = 1;
            int16_t v0 = E->x[s];
            for (uint32_t l = l0 + 1; l < l1; l++)
                if (E->x[span_s + (l << 8)] != v0) { same = 0; break; }
            known_const = same;
        } else {
            known_const = 0;
        }
        for (int j = 0; j <= LSC_ORDER_MAX; j++) sub_phi0[j] = pref_phi0[l1][j] - pref_phi0[l0][j];
        p_phi = sub_phi0;
    }

    uint32_t st_whole = *st;
    block whole;
    size_t bits = plan_block(E, s, n, size_code, known_const, p_phi, limit, &st_whole, &whole);
    if (bits > 64 && E->level != LSC_FAST && size_code > 2 && n == 64u << size_code) {
        size_t split_lim = bits < limit ? bits : limit;
        size_t min_l = 32, min_r = 32;
        if (pref_phi0) {
            uint32_t half_l = n_leaves >> 1, hm = (1u << half_l) - 1u;
            uint32_t nc_l = half_l - popcnt16((const_mask >> l0) & hm);
            uint32_t nc_r = half_l - popcnt16((const_mask >> (l0 + half_l)) & hm);
            min_l = nc_l == 0 ? 32u : 16u + 256u * (size_t)nc_l;
            min_r = nc_r == 0 ? 32u : 16u + 256u * (size_t)nc_r;
        }
        if (min_l + min_r < split_lim) {
            uint32_t st_half = *st, n1, n2;
            size_t b1 = plan_span_rec(E, span_s, s, n / 2, size_code - 1, const_mask, pref_phi0,
                                      split_lim - min_r, &st_half, out, &n1);
            size_t min_r_st = min_r > 32u ? min_r + min_decay_64[fast_rice_k(st_half)] : min_r;
            if (b1 + min_r_st < split_lim) {
                size_t b2 = plan_span_rec(E, span_s, s + n / 2, n / 2, size_code - 1, const_mask, pref_phi0,
                                          split_lim - b1, &st_half, out + n1, &n2);
                if (b1 + b2 < bits) {
                    *count = n1 + n2;
                    *st = st_half;
                    return b1 + b2;
                }
            }
        }
    }
    out[0] = whole;
    *count = 1;
    *st = st_whole;
    return bits;
}

static size_t plan_span(const encoder *E, uint32_t s, uint32_t n, int size_code, uint32_t *st,
                        block *out, uint32_t *count) {
    if (E->level != LSC_FAST && size_code > 2 && n == 64u << size_code) {
        int64_t pref[17][LSC_ORDER_MAX + 1];
        memset(pref[0], 0, sizeof pref[0]);
        uint32_t leaves = n >> 8, const_mask = 0;
        for (uint32_t l = 0; l < leaves; l++) {
            uint32_t ls = s + (l << 8);
            if (is_const_block(E->x + ls, 256)) const_mask |= 1u << l;
            int64_t leaf[LSC_ORDER_MAX + 1];
            cov_row0(E->x, ls, 256, LSC_ORDER_MAX, leaf);
            for (int j = 0; j <= LSC_ORDER_MAX; j++) pref[l + 1][j] = pref[l][j] + leaf[j];
        }
        uint32_t all_m = (1u << leaves) - 1u;
        if (const_mask == all_m) {
            int same = 1;
            int16_t v0 = E->x[s];
            for (uint32_t l = 1; l < leaves; l++)
                if (E->x[s + (l << 8)] != v0) { same = 0; break; }
            if (same) {
                block whole = {s, n, (uint8_t)size_code, LSC_TYPE_CONST, 0, 0, {0}};
                out[0] = whole;
                *count = 1;
                return 32;
            }
        }
        /* the cast adds const, which C before C23 will not do by itself
         * for a pointer to an array */
        return plan_span_rec(E, s, s, n, size_code, const_mask, (const int64_t (*)[LSC_ORDER_MAX + 1])pref,
                             SIZE_MAX, st, out, count);
    }
    return plan_span_rec(E, s, s, n, size_code, 0, NULL, SIZE_MAX, st, out, count);
}

/* --------------------------------------------------------------- writing */

typedef struct {
    uint8_t *p;
    size_t pos, cap;
    uint64_t acc;
    int nbits;
    int over;
} bitwriter;

static inline void flush_byte_loop(bitwriter *w) {
    while (w->nbits >= 8) {
        if (w->pos < w->cap) w->p[w->pos++] = (uint8_t)w->acc;
        else w->over = 1;
        w->acc >>= 8;
        w->nbits -= 8;
    }
}

static inline void putbits(bitwriter *w, uint32_t v, int n) {
    w->acc |= (uint64_t)v << w->nbits;
    w->nbits += n;
    if (w->nbits >= 32) {
        if (__builtin_expect(w->pos + 4 <= w->cap, 1)) {
            lsc_wr32(w->p + w->pos, (uint32_t)w->acc);
            w->pos += 4;
            w->acc >>= 32;
            w->nbits -= 32;
        } else {
            flush_byte_loop(w);
        }
    }
}

static void put_residuals(bitwriter *w, const uint16_t *z, uint32_t n, uint32_t *state) {
    uint32_t st = *state;
    uint8_t *p = w->p;
    size_t pos = w->pos, cap = w->cap;
    uint64_t acc = w->acc;
    int nbits = w->nbits, over = w->over;

    /* Normalize nbits into 0..7 so every iteration's nbits + clen <= 39 < 64
     * and can flush branchlessly via an overlapping 64-bit store. */
    while (nbits >= 8 && pos < cap) {
        p[pos++] = (uint8_t)acc;
        acc >>= 8;
        nbits -= 8;
    }

    uint32_t i = 0;
    for (; i < n && pos + 8 <= cap; i++) {
        uint32_t zi = z[i];
        int k = fast_rice_k(st);
        uint32_t q = zi >> k;
        uint32_t code;
        int clen;
        if (__builtin_expect(q < 16u, 1)) {
            uint32_t rem = zi ^ (q << k);
            code = ((rem << 1) | 1u) << q;
            clen = (int)q + 1 + k;
        } else {
            code = zi << 16;
            clen = 32;
        }
        acc |= (uint64_t)code << nbits;
        nbits += clen;
        lsc_wr64(p + pos, acc);
        int bytes = nbits >> 3;
        pos += (size_t)bytes;
        acc >>= (bytes << 3);
        nbits &= 7;
        st = (st + zi) - (st >> 3);
    }

    w->pos = pos;
    w->acc = acc;
    w->nbits = nbits;
    w->over = over;

    for (; i < n; i++) {
        uint32_t zi = z[i];
        int k = fast_rice_k(st);
        uint32_t q = zi >> k;
        if (q < 16u) {
            uint32_t rem = zi ^ (q << k);
            putbits(w, ((rem << 1) | 1u) << q, (int)q + 1 + k);
        } else {
            putbits(w, zi << 16, 32);
        }
        st = (st + zi) - (st >> 3);
    }
    *state = st;
}

static void put_block(bitwriter *w, const encoder *E, const block *b, uint32_t *st) {
    putbits(w, (uint32_t)b->size_code | (uint32_t)b->type << 3 | (uint32_t)b->width << 9 |
                   (uint32_t)b->shift << 11, 16);
    if (b->type == LSC_TYPE_CONST) {
        putbits(w, (uint16_t)E->x[b->start], 16);
        return;
    }
    if (b->type == LSC_TYPE_VERBATIM) {
        uint32_t i = 0;
        for (; i + 2 <= b->n; i += 2) {
            uint32_t pair = (uint16_t)E->x[b->start + i] | ((uint32_t)(uint16_t)E->x[b->start + i + 1] << 16);
            putbits(w, pair, 32);
        }
        if (i < b->n) putbits(w, (uint16_t)E->x[b->start + i], 16);
        return;
    }
    int bits = 12 + 2 * b->width;
    uint32_t l1 = 0;
    for (int t = 0; t < b->type; t++) {
        int16_t cv = b->c[t];
        l1 += (uint32_t)(cv < 0 ? -cv : cv);
        putbits(w, (uint32_t)(uint16_t)cv & ((1u << bits) - 1u), bits);
    }
    if (b->type == 0) {
        put_residuals(w, E->zx + b->start, b->n, st);
    } else {
        uint32_t peak_x = block_peak_x(E->x + b->start, b->n);
        uint32_t eff_l1 = ((uint64_t)l1 * peak_x + 16384ULL <= 2147483647ULL) ? 0u : l1;
        residual_fold(E->x + b->start, b, 0, b->n, eff_l1, E->zbuf);
        put_residuals(w, E->zbuf, b->n, st);
    }
}

/* --------------------------------------------------------------- the API */

typedef struct {
    size_t x, e, plan, check, total;
} layout;

static size_t align_up(size_t v) { return (v + (ALIGN - 1)) & ~(size_t)(ALIGN - 1); }

static int scratch_layout(uint32_t n, layout *l) {
    uint64_t x = 2 * ((uint64_t)n + LSC_ORDER_MAX), e = 4 * (uint64_t)BLOCK_MAX;
    uint64_t plan = sizeof(block) * ((uint64_t)n / 64 + 8), check = 2 * (uint64_t)n;
    uint64_t total = x + e + plan + check + 4 * ALIGN;
    if (total > SIZE_MAX) return 0;
    l->x = 0;
    l->e = align_up(l->x + (size_t)x);
    l->plan = align_up(l->e + (size_t)e);
    l->check = align_up(l->plan + (size_t)plan);
    l->total = l->check + (size_t)check + ALIGN;
    return 1;
}

size_t lsc_encode_bound(uint32_t n) {
    if (n > LSC_MAX_SAMPLES) return 0;
    uint64_t b = LSC_HEADER_BYTES + 2 * (uint64_t)n;
    return b > SIZE_MAX ? 0 : (size_t)b;
}

size_t lsc_encode_scratch_size(uint32_t n, int level) {
    layout l;
    if (n > LSC_MAX_SAMPLES || level < LSC_DEFAULT || level > LSC_MAX || !scratch_layout(n, &l)) return 0;
    return l.total;
}

static void write_raw(const int16_t *pcm, uint32_t n, uint8_t *out) {
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
    if (n) memcpy(out + LSC_HEADER_BYTES, pcm, 2 * (size_t)n);
#else
    for (uint32_t i = 0; i < n; i++) lsc_wr16(out + LSC_HEADER_BYTES + 2 * (size_t)i, (uint16_t)pcm[i]);
#endif
}

static void write_header(uint8_t *out, int rate_code, int mode, uint32_t len, uint32_t n, uint32_t pcm_crc) {
    memcpy(out, LSC_MAGIC, 4);
    out[8] = LSC_VERSION;
    out[9] = LSC_FORMAT_S16;
    out[10] = (uint8_t)rate_code;
    out[11] = (uint8_t)mode;
    lsc_wr32(out + 12, len);
    lsc_wr32(out + 16, n);
    lsc_wr32(out + 20, pcm_crc);
    lsc_wr32(out + 4, lsc_crc_bytes(LSC_CRC_INIT, out + 8, len - 8) ^ LSC_CRC_INIT);
}

static size_t encode_coded(const encoder *E, uint32_t n, block *plan, uint8_t *out) {
    const int16_t *x = E->x;
    uint32_t nd = n - 1 < 32 ? n - 1 : 32;
    uint64_t sum = 0;
    for (uint32_t i = 0; i < nd; i++) sum += fold(fast_s16((uint32_t)(int32_t)x[i + 1] - (uint32_t)(int32_t)x[i]));
    int seed = lsc_ilog2((uint32_t)(sum / nd) | 1u);
    if (seed > 15) seed = 15;

    uint32_t st = 8u << seed, nb = 0;
    size_t bits = 4 + 16;
    int top = E->level == LSC_FAST ? 4 : 6;
    for (uint32_t s = 1; s < n;) {
        uint32_t rem = n - s, count;
        int sc = top;
        while (sc > 2 && 64u << sc > rem) sc--;
        uint32_t len = 64u << sc <= rem ? 64u << sc : rem;
        if (len < 64u << sc)
            for (sc = 0; 64u << sc < len; sc++) {}
        bits += plan_span(E, s, len, sc, &st, plan + nb, &count);
        nb += count;
        s += len;
    }
    uint64_t coded = LSC_HEADER_BYTES + (bits + 7) / 8;
    if (coded >= LSC_HEADER_BYTES + 2 * (uint64_t)n) return 0;

    bitwriter w = {out + LSC_HEADER_BYTES, 0, (size_t)coded - LSC_HEADER_BYTES, 0, 0, 0};
    st = 8u << seed;
    putbits(&w, (uint32_t)seed, 4);
    putbits(&w, (uint16_t)x[0], 16);
    for (uint32_t i = 0; i < nb; i++) put_block(&w, E, &plan[i], &st);
    if (w.nbits & 7) putbits(&w, 0, 8 - (w.nbits & 7));
    flush_byte_loop(&w);
    if (w.over || w.pos != w.cap) return (size_t)-1;
    return (size_t)coded;
}

int lsc_encode(const int16_t *pcm, uint32_t n, const lsc_options *opt, void *scratch, size_t scratch_size,
               uint8_t *out, size_t cap, lsc_result *res) {
    static const lsc_options defaults = {LSC_DEFAULT, 0, 0};
    if (!opt) opt = &defaults;
    int rate_code = lsc_rate_code(opt->sample_rate);
    if ((n && !pcm) || !out || !res || rate_code < 0 || opt->level < LSC_DEFAULT || opt->level > LSC_MAX ||
        n > LSC_MAX_SAMPLES)
        return LSC_ERR_ARG;
    layout l;
    if (!scratch_layout(n, &l)) return LSC_ERR_ARG;
    if (cap < lsc_encode_bound(n)) return LSC_ERR_SPACE;
    if (n >= 2 && (!scratch || scratch_size < l.total)) return scratch ? LSC_ERR_SPACE : LSC_ERR_ARG;

    uint32_t pcm_crc = lsc_crc_pcm(LSC_CRC_INIT, pcm, n) ^ LSC_CRC_INIT;
    res->fallback = 0;
    size_t len = 0;
    if (n >= 2) {
        uint8_t *base = (uint8_t *)scratch + (ALIGN - (uintptr_t)scratch % ALIGN) % ALIGN;
        int16_t *xpad = (int16_t *)(void *)(base + l.x);
        for (int i = 0; i < LSC_ORDER_MAX; i++) xpad[i] = pcm[0];
        memcpy(xpad + LSC_ORDER_MAX, pcm, (size_t)n * sizeof *pcm);
        uint16_t *zx = (uint16_t *)(void *)(base + l.check);
        fold_samples(pcm, n, zx);
        encoder E = {xpad + LSC_ORDER_MAX, zx, (uint16_t *)(void *)(base + l.e), opt->level};
        len = encode_coded(&E, n, (block *)(void *)(base + l.plan), out);
#ifdef LSC_TEST_HOOK
        size_t LSC_TEST_HOOK(uint8_t *rec, size_t len);
        if (len && len != (size_t)-1) len = LSC_TEST_HOOK(out, len);
#endif
        if (len == (size_t)-1) {
            res->fallback = 1;
            len = 0;
        }
        if (len) {
            write_header(out, rate_code, LSC_MODE_CODED, (uint32_t)len, n, pcm_crc);
            if (!opt->no_verify) {
                int16_t *check = (int16_t *)(void *)(base + l.check);
                if (lsc_decode(out, len, check, n, NULL) != LSC_OK || memcmp(check, pcm, (size_t)n * 2) != 0) {
                    res->fallback = 2;
                    len = 0;
                }
            }
        }
    }
    res->coded = len != 0;
    if (!len) {
        len = (size_t)lsc_encode_bound(n);
        write_raw(pcm, n, out);
        write_header(out, rate_code, LSC_MODE_RAW, (uint32_t)len, n, pcm_crc);
    }
    res->len = len;
    return LSC_OK;
}
