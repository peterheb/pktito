/* What the record's encoder and decoder and the file share. Not part of the
 * API: only the library's sources and its tests include it.
 *
 * Copyright (c) 2026 Peter Hebert. MIT license: see LICENSE.
 */
#ifndef LSC_INTERNAL_H
#define LSC_INTERNAL_H

#include "lsc.h"

#include <stdint.h>
#include <string.h>

#define LSC_VERSION 1
#define LSC_FORMAT_S16 0x11         /* mono, signed 16-bit */
#define LSC_MODE_RAW 0
#define LSC_MODE_CODED 1
#define LSC_ORDER_MAX 32            /* taps an LPC block may have, and h's length */
#define LSC_TYPE_CONST 62
#define LSC_TYPE_VERBATIM 63

static inline uint32_t lsc_rd16(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8; }
static inline uint32_t lsc_rd32(const uint8_t *p) { return lsc_rd16(p) | lsc_rd16(p + 2) << 16; }
static inline uint64_t lsc_rd64(const uint8_t *p) { return lsc_rd32(p) | (uint64_t)lsc_rd32(p + 4) << 32; }
static inline void lsc_wr16(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static inline void lsc_wr32(uint8_t *p, uint32_t v) { lsc_wr16(p, v); lsc_wr16(p + 2, v >> 16); }
static inline void lsc_wr64(uint8_t *p, uint64_t v) { lsc_wr32(p, (uint32_t)v); lsc_wr32(p + 4, (uint32_t)(v >> 32)); }

/* A 16-bit two's complement value from its bits, by arithmetic: converting
 * an out-of-range unsigned to a signed type is implementation-defined. */
static inline int32_t lsc_s16(uint32_t u) {
    u &= 0xFFFFu;
    return (int32_t)u - (int32_t)((u & 0x8000u) << 1);
}

/* floor(log2(v)) for v >= 1. */
static inline int lsc_ilog2(uint32_t v) {
#if defined(__GNUC__) || defined(__clang__)
    return 31 - __builtin_clz(v);
#else
    int r = 0;
    while (v >>= 1) r++;
    return r;
#endif
}

/* The Rice parameter for a state: k = floor(log2(max(1, state >> 3))). */
static inline int lsc_rice_k(uint32_t state) {
    uint32_t mean = state >> 3;
    return lsc_ilog2(mean ? mean : 1);
}

/* CRC-32C (Castagnoli, reflected 0x82F63B78). Start from LSC_CRC_INIT, feed
 * bytes, and finish by XOR with LSC_CRC_INIT. */
#define LSC_CRC_INIT 0xFFFFFFFFu
uint32_t lsc_crc_bytes(uint32_t crc, const uint8_t *p, size_t n);
/* The samples as their little-endian bytes. */
uint32_t lsc_crc_pcm(uint32_t crc, const int16_t *x, size_t n);

/* Sample-rate code <-> Hz: -1 for a rate with no code. */
int lsc_rate_code(uint32_t hz);
uint32_t lsc_rate_hz(int code);

#endif
