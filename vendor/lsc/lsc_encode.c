/* The record's encoder: samples into docs/RECORD.md.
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
#include "lsc_internal.h"

#include <math.h>

#define BLOCK_MAX 4096          /* the longest block written, size code 6 */
#define ALIGN 16

/* The orders tried. Every order costs the same to fit (one factorisation
 * gives them all) but each costs a pass over the block to price; this set
 * is the prototype's (README, "History"), and the cheap search picks
 * from it. */
static const int orders[] = {1, 2, 3, 4, 5, 6, 8, 10, 12, 14, 16, 20, 24, 28, 32};
#define N_ORDERS ((int)(sizeof orders / sizeof orders[0]))

typedef struct {
    uint32_t start, n;          /* first sample and length */
    uint8_t size_code, type, width, shift;
    int16_t c[LSC_ORDER_MAX];   /* taps: at most 16 bits */
} block;

typedef struct {
    const int16_t *x;           /* x[-32 .. N-1]: x[i < 0] is x[0] */
    int32_t *e;                 /* a block's residuals, BLOCK_MAX of them */
    int level;
} encoder;

static uint32_t fold(int32_t r) { return r >= 0 ? 2u * (uint32_t)r : 2u * (uint32_t)(-r) - 1u; }

static int64_t floor_shift(int64_t acc, int sh) {
    return acc >= 0 ? acc >> sh : -((-acc + (((int64_t)1 << sh) - 1)) >> sh);
}

/* ------------------------------------------------------------- pricing */

/* The bits n residuals take from Rice state *state, which it advances. */
static size_t rice_bits(const int32_t *e, uint32_t n, uint32_t *state) {
    uint32_t st = *state;
    size_t bits = 0;
    for (uint32_t i = 0; i < n; i++) {
        uint32_t z = fold(e[i]);
        int k = lsc_rice_k(st);
        uint32_t q = z >> k;
        bits += q < 16 ? q + 1 + (uint32_t)k : 32;
        st = st - (st >> 3) + z;
    }
    *state = st;
    return bits;
}

/* A block's residuals, the decoder's prediction taken mod 2^16. */
static void residual(const encoder *E, const block *b, int32_t *e) {
    int64_t round = b->shift ? (int64_t)1 << (b->shift - 1) : 0;
    for (uint32_t i = 0; i < b->n; i++) {
        const int16_t *h = E->x + b->start + i - 1;
        int64_t acc = round;
        for (int t = 0; t < b->type; t++) acc += (int64_t)b->c[t] * h[-t];
        uint32_t p = (uint32_t)(uint64_t)floor_shift(acc, b->shift);
        e[i] = lsc_s16((uint32_t)(int32_t)h[1] - p);
    }
}

/* ---------------------------------------------------------------- fitting */

typedef struct {
    double L[LSC_ORDER_MAX + 1][LSC_ORDER_MAX + 1]; /* the covariance's Cholesky factor */
    double y[LSC_ORDER_MAX + 1];                    /* the forward solve */
    double a[LSC_ORDER_MAX + 1][LSC_ORDER_MAX + 1]; /* a[m][1..m]: order m's predictor */
    double err[LSC_ORDER_MAX + 1];                  /* order m's squared error, fitted */
    int orders;                                     /* orders 1..orders are fitted */
} fit;

/* Least squares over the block's own samples, predicting each from the 32
 * before it - the real ones, across the block's start (the covariance
 * method). One Cholesky factorisation of the covariance gives every order:
 * order m's predictor solves the leading m-by-m system, and its squared
 * error is phi00 less the first m terms of the forward solve's squares. A
 * ridge of 1e-9 phi00 + 1e-3 keeps a near-singular block solvable; an order
 * whose pivot falls under 1e-12 phi00 ends the fit (the prototype's). */
static void lpc_fit(const encoder *E, uint32_t s, uint32_t n, int maxo, fit *f) {
    const int16_t *x = E->x;
    int64_t phi_i[LSC_ORDER_MAX + 1][LSC_ORDER_MAX + 1];
    double phi[LSC_ORDER_MAX + 1][LSC_ORDER_MAX + 1];
    double (*L)[LSC_ORDER_MAX + 1] = f->L, *y = f->y;

    /* phi[i][j] = sum over the block of x[t-i] x[t-j], exact in 64 bits.
     * Only the first row is summed; the rest is that row slid one sample:
     * phi[i][j] = phi[i-1][j-1] + x[s-i] x[s-j] - x[s+n-i] x[s+n-j]. This
     * is the same integer as the sum, for 33 sums over the block in place
     * of 561. The records are byte for byte the same; on 50 clips on an M4
     * Pro, DEFAULT took 12 ms a clip in place of 21, MAX 70 in place of 76. */
    for (int j = 0; j <= maxo; j++) {
        int64_t sum = 0;
        for (uint32_t t = s; t < s + n; t++) sum += (int32_t)x[t] * (int32_t)x[(int64_t)t - j];
        phi_i[0][j] = sum;
    }
    for (int i = 1; i <= maxo; i++)
        for (int j = i; j <= maxo; j++)
            phi_i[i][j] = phi_i[i - 1][j - 1] + (int32_t)x[(int64_t)s - i] * (int32_t)x[(int64_t)s - j] -
                          (int32_t)x[(int64_t)s + n - i] * (int32_t)x[(int64_t)s + n - j];
    for (int i = 0; i <= maxo; i++)
        for (int j = i; j <= maxo; j++) phi[i][j] = phi[j][i] = (double)phi_i[i][j];

    f->orders = 0;
    if (phi[0][0] <= 0) return;
    double ridge = phi[0][0] * 1e-9 + 1e-3;
    int ok = maxo;
    for (int j = 1; j <= maxo; j++) {
        double d = phi[j][j] + ridge;
        for (int k = 1; k < j; k++) d -= L[j][k] * L[j][k];
        if (d <= phi[0][0] * 1e-12) {
            ok = j - 1;
            break;
        }
        L[j][j] = sqrt(d);
        for (int i = j + 1; i <= maxo; i++) {
            double v = phi[i][j];
            for (int k = 1; k < j; k++) v -= L[i][k] * L[j][k];
            L[i][j] = v / L[j][j];
        }
    }
    double err = phi[0][0];
    for (int i = 1; i <= ok; i++) {
        double v = phi[i][0];
        for (int k = 1; k < i; k++) v -= L[i][k] * y[k];
        y[i] = v / L[i][i];
        err -= y[i] * y[i];
        f->err[i] = err;
    }
    f->orders = ok;
}

/* Order m's predictor, a[m][1..m], by back substitution through the factor:
 * done only for the orders a level prices. */
static const double *solve(fit *f, int m) {
    for (int i = m; i >= 1; i--) {
        double v = f->y[i];
        for (int k = i + 1; k <= m; k++) v -= f->L[k][i] * f->a[m][k];
        f->a[m][i] = v / f->L[i][i];
    }
    return f->a[m];
}

/* Order m's taps at width code w (12 + 2w bits), at the largest shift up to
 * 15 that keeps every tap in range. 0 if none does. */
static int quantize(const double *a, int m, int w, block *b) {
    int bits = 12 + 2 * w, lim = (1 << (bits - 1)) - 1, sh = 15;
    double mx = 1e-12;
    for (int i = 1; i <= m; i++)
        if (fabs(a[i]) > mx) mx = fabs(a[i]);
    while (sh > 0 && mx * (double)(1 << sh) > (double)lim) sh--;
    if (mx * (double)(1 << sh) > (double)lim) return 0;
    b->type = (uint8_t)m;
    b->width = (uint8_t)w;
    b->shift = (uint8_t)sh;
    for (int i = 1; i <= m; i++) {
        long q = lrint(a[i] * (double)(1 << sh));
        b->c[i - 1] = (int16_t)(q > lim ? lim : q < -lim ? -lim : q);
    }
    return 1;
}

/* --------------------------------------------------------------- planning */

typedef struct {
    size_t bits;
    uint32_t state;             /* the Rice state after the block */
    block b;
} choice;

/* Price candidate b (its residuals in E->e) from state st, keeping it in
 * *best if it is cheaper. */
static void consider(const encoder *E, const block *b, size_t side, uint32_t st, choice *best) {
    size_t bits = 16 + side + rice_bits(E->e, b->n, &st);
    if (bits < best->bits) {
        best->bits = bits;
        best->state = st;
        best->b = *b;
    }
}

static void try_lpc(const encoder *E, const double *a, int m, int w, block cand, uint32_t st, choice *best) {
    if (!quantize(a, m, w, &cand)) return;
    residual(E, &cand, E->e);
    consider(E, &cand, (size_t)m * (size_t)(12 + 2 * w), st, best);
}

/* The cheapest single block for samples [s, s + n), from Rice state *st,
 * which it advances. Returns its bits. */
static size_t plan_block(const encoder *E, uint32_t s, uint32_t n, int size_code, uint32_t *st,
                         block *out) {
    const int16_t *x = E->x;
    block cand = {s, n, (uint8_t)size_code, 0, 0, 0, {0}};
    uint32_t i;
    for (i = 1; i < n && x[s + i] == x[s]; i++) {}
    if (i == n) {
        cand.type = LSC_TYPE_CONST;
        *out = cand;
        return 32;
    }
    choice best = {16 + 16 * (size_t)n, *st, cand};
    best.b.type = LSC_TYPE_VERBATIM;

    for (i = 0; i < n; i++) E->e[i] = x[s + i];
    consider(E, &cand, 0, *st, &best);

    fit f;
    int maxo = n / 2 < LSC_ORDER_MAX ? (int)n / 2 : LSC_ORDER_MAX;
    f.orders = 0;
    if (maxo >= 1) lpc_fit(E, s, n, maxo, &f);
    int top = 0;
    while (top < N_ORDERS && orders[top] <= f.orders) top++;

    if (E->level == LSC_MAX) {
        for (int oi = 0; oi < top; oi++) {
            const double *a = solve(&f, orders[oi]);
            for (int w = 0; w <= 2; w++) try_lpc(E, a, orders[oi], w, cand, *st, &best);
        }
    } else if (top > 0) {
        /* Rank the orders by the fit's own error, as bits: a Laplacian
         * residual of variance v takes about log2(sqrt(v)) bits a sample
         * plus a constant, and 14-bit taps 14 bits each. Price the order
         * ranked first at each tap width, then the orders either side of
         * it in the list at the width that won: five passes over the block
         * in place of MAX's 45. Pricing the first order at 14 bits only
         * and the winner at the others did as well on full-band speech but
         * was 0.2% larger on telephone band; pricing all three orders at
         * every width, nine passes, saved 0.03% (README, "The search"). */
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
        const double *a = solve(&f, orders[guess]);
        for (int w = 0; w <= 2; w++) try_lpc(E, a, orders[guess], w, cand, *st, &best);
        int w = best.b.type >= 1 && best.b.type <= LSC_ORDER_MAX ? best.b.width : 1;
        for (int oi = guess - 1; oi <= guess + 1; oi += 2)
            if (oi >= 0 && oi < top) try_lpc(E, solve(&f, orders[oi]), orders[oi], w, cand, *st, &best);
    }
    *st = best.state;
    *out = best.b;
    return best.bits;
}

/* The cheapest way to code [s, s + n) as one block or, where the level
 * switches block sizes and n is a whole block of 512 or more, as the best
 * coding of each half. The halves are planned straight into out, which has
 * room for every 256-sample block of the span. */
static size_t plan_span(const encoder *E, uint32_t s, uint32_t n, int size_code, uint32_t *st,
                        block *out, uint32_t *count) {
    uint32_t st_whole = *st;
    block whole;
    size_t bits = plan_block(E, s, n, size_code, &st_whole, &whole);
    if (E->level != LSC_FAST && size_code > 2 && n == 64u << size_code) {
        uint32_t st_half = *st, n1, n2;
        size_t b1 = plan_span(E, s, n / 2, size_code - 1, &st_half, out, &n1);
        size_t b2 = plan_span(E, s + n / 2, n / 2, size_code - 1, &st_half, out + n1, &n2);
        if (b1 + b2 < bits) {
            *count = n1 + n2;
            *st = st_half;
            return b1 + b2;
        }
    }
    out[0] = whole;
    *count = 1;
    *st = st_whole;
    return bits;
}

/* --------------------------------------------------------------- writing */

/* Least significant bit first through a 64-bit word, flushed a byte at a
 * time. Writing past cap sets over and drops the byte. */
typedef struct {
    uint8_t *p;
    size_t pos, cap;
    uint64_t acc;
    int nbits;
    int over;
} bitwriter;

/* n bits of v, n <= 32, v < 2^n. */
static void putbits(bitwriter *w, uint32_t v, int n) {
    w->acc |= (uint64_t)v << w->nbits;
    w->nbits += n;
    while (w->nbits >= 8) {
        if (w->pos < w->cap) w->p[w->pos++] = (uint8_t)w->acc;
        else w->over = 1;
        w->acc >>= 8;
        w->nbits -= 8;
    }
}

static void put_residuals(bitwriter *w, const int32_t *e, uint32_t n, uint32_t *state) {
    uint32_t st = *state;
    for (uint32_t i = 0; i < n; i++) {
        uint32_t z = fold(e[i]);
        int k = lsc_rice_k(st);
        uint32_t q = z >> k;
        if (q < 16) /* q zeros, a one, the low k bits: at most 31 bits */
            putbits(w, 1u << q | (z & ((1u << k) - 1u)) << (q + 1), (int)q + 1 + k);
        else /* 16 zeros and z */
            putbits(w, z << 16, 32);
        st = st - (st >> 3) + z;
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
        for (uint32_t i = 0; i < b->n; i++) putbits(w, (uint16_t)E->x[b->start + i], 16);
        return;
    }
    int bits = 12 + 2 * b->width;
    for (int t = 0; t < b->type; t++) putbits(w, (uint32_t)(uint16_t)b->c[t] & ((1u << bits) - 1u), bits);
    if (b->type == 0)
        for (uint32_t i = 0; i < b->n; i++) E->e[i] = E->x[b->start + i];
    else
        residual(E, b, E->e);
    put_residuals(w, E->e, b->n, st);
}

/* --------------------------------------------------------------- the API */

/* The scratch's parts, in order, each aligned. */
typedef struct {
    size_t x, e, plan, check, total;
} layout;

static size_t align_up(size_t v) { return (v + (ALIGN - 1)) & ~(size_t)(ALIGN - 1); }

static int scratch_layout(uint32_t n, layout *l) {
    /* In 64 bits, then held to size_t: every part is a few bytes a sample. */
    uint64_t x = 2 * ((uint64_t)n + LSC_ORDER_MAX), e = 4 * (uint64_t)BLOCK_MAX;
    uint64_t plan = sizeof(block) * ((uint64_t)n / 64 + 8), check = 2 * (uint64_t)n;
    uint64_t total = x + e + plan + check + 4 * ALIGN;
    if (total > SIZE_MAX) return 0;
    l->x = 0;
    l->e = align_up(l->x + (size_t)x);
    l->plan = align_up(l->e + (size_t)e);
    l->check = align_up(l->plan + (size_t)plan);
    l->total = l->check + (size_t)check + ALIGN; /* ALIGN: the caller's pointer may be unaligned */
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
    for (uint32_t i = 0; i < n; i++) lsc_wr16(out + LSC_HEADER_BYTES + 2 * (size_t)i, (uint16_t)pcm[i]);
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

/* Plan and write the coded payload into out + 24. Returns the record's
 * length, 0 if coding is not smaller than raw, or (size_t)-1 if the bits
 * written are not the bits planned. */
static size_t encode_coded(const encoder *E, uint32_t n, block *plan, uint8_t *out) {
    const int16_t *x = E->x;
    /* The Rice state starts near the mean folded first difference of the
     * first 32 samples, the prototype's rule. */
    uint32_t nd = n - 1 < 32 ? n - 1 : 32;
    uint64_t sum = 0;
    for (uint32_t i = 0; i < nd; i++) sum += fold(lsc_s16((uint32_t)(int32_t)x[i + 1] - (uint32_t)(int32_t)x[i]));
    int seed = lsc_ilog2((uint32_t)(sum / nd) | 1u);
    if (seed > 15) seed = 15;

    uint32_t st = 8u << seed, nb = 0;
    size_t bits = 4 + 16;
    int top = E->level == LSC_FAST ? 4 : 6; /* 1024 or 4096 samples */
    for (uint32_t s = 1; s < n;) {
        /* The largest block that fits; past the last whole 256, one short
         * block of the smallest size code that holds what is left. */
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
    if (w.nbits) putbits(&w, 0, 8 - w.nbits);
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
        encoder E = {xpad + LSC_ORDER_MAX, (int32_t *)(void *)(base + l.e), opt->level};
        len = encode_coded(&E, n, (block *)(void *)(base + l.plan), out);
#ifdef LSC_TEST_HOOK
        /* Tests only: lets a test damage the payload or fake a mismatch, to
         * reach the two fallbacks below. */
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
