/* The fast build's helpers: lsc_internal.h's, in the forms the fast encoder
 * and decoder's inner loops want, each the same value as the reference's.
 *
 * Copyright (c) 2026 Peter Hebert. MIT license: see LICENSE.
 *
 * src/lsc_encode.c and src/lsc_decode.c are the reference: written to be
 * read, and the definition of what this build must compute. The files here
 * replace them in the default build, and must give the same bytes: the same
 * record from the same samples and level, and the same status and samples
 * from any record, valid or not. tests/diff.c holds them to it (make
 * check-diff), and make check runs both builds' tests.
 */
#ifndef LSC_FAST_H
#define LSC_FAST_H

#include "lsc_internal.h"

/* lsc_s16: int16_t is exact-width two's complement (C11 7.20.1.1), so a
 * copy of the low 16 bits is the value, and folds to one sxth/movsx. */
static inline int32_t fast_s16(uint32_t u) {
    uint16_t t = (uint16_t)u;
    int16_t s;
    memcpy(&s, &t, sizeof s);
    return s;
}

/* lsc_rice_k: for state < 2^29 (it stays under 2^19 here), (state | 8) has
 * state >> 3's top bit three places up, with no shift or select. */
static inline int fast_rice_k(uint32_t state) {
#if defined(__GNUC__) || defined(__clang__)
    return 28 - __builtin_clz(state | 8u);
#else
    return lsc_ilog2((state >> 3) | 1u);
#endif
}

/* The two's complement bits of floor(acc / 2^sh), 0 <= sh < 64: one
 * arithmetic shift where the compiler's >> is one, otherwise by unsigned
 * arithmetic. */
static inline uint64_t fast_floor_shift(int64_t acc, int sh) {
#if (defined(__GNUC__) || defined(__clang__)) && ((-1 >> 1) == -1)
    return (uint64_t)(acc >> sh);
#else
    uint64_t u = (uint64_t)acc;
    uint64_t sign = 0ULL - (u >> 63);
    return ((u ^ sign) >> sh) ^ sign;
#endif
}

#endif
