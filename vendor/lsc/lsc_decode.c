/* The record's decoder: docs/RECORD.md read back into samples.
 *
 * Copyright (c) 2026 Peter Hebert. MIT license: see LICENSE.
 *
 * Integer arithmetic only, so a record gives the same samples on every
 * machine. The input is untrusted: the header is checked whole before the
 * payload is touched, the record's CRC before a bit is decoded, every field
 * against what the format defines as it is read, and the samples' CRC at
 * the end. Anything the format does not define is an error, so one set of
 * samples has one coded form per encoder choice and a damaged record is
 * never taken for another valid one.
 */
#include "lsc_internal.h"

/* --------------------------------------------------------------- CRC-32C */

/* A byte at a time: crc_table[b] is the CRC register after the byte b alone
 * (tests/test_record.c derives it again bit by bit). On an M4 Pro a 4 s
 * clip's 128,000 bytes take 0.27 ms, where a 16-entry table, a nibble at a
 * time, took 0.55 ms; decoding a clip, which takes both CRCs, went from 1.2
 * to 0.8 ms. Slicing-by-8 would roughly halve it again for 8 KB of tables. */
static const uint32_t crc_table[256] = {
    0x00000000u, 0xf26b8303u, 0xe13b70f7u, 0x1350f3f4u, 0xc79a971fu, 0x35f1141cu,
    0x26a1e7e8u, 0xd4ca64ebu, 0x8ad958cfu, 0x78b2dbccu, 0x6be22838u, 0x9989ab3bu,
    0x4d43cfd0u, 0xbf284cd3u, 0xac78bf27u, 0x5e133c24u, 0x105ec76fu, 0xe235446cu,
    0xf165b798u, 0x030e349bu, 0xd7c45070u, 0x25afd373u, 0x36ff2087u, 0xc494a384u,
    0x9a879fa0u, 0x68ec1ca3u, 0x7bbcef57u, 0x89d76c54u, 0x5d1d08bfu, 0xaf768bbcu,
    0xbc267848u, 0x4e4dfb4bu, 0x20bd8edeu, 0xd2d60dddu, 0xc186fe29u, 0x33ed7d2au,
    0xe72719c1u, 0x154c9ac2u, 0x061c6936u, 0xf477ea35u, 0xaa64d611u, 0x580f5512u,
    0x4b5fa6e6u, 0xb93425e5u, 0x6dfe410eu, 0x9f95c20du, 0x8cc531f9u, 0x7eaeb2fau,
    0x30e349b1u, 0xc288cab2u, 0xd1d83946u, 0x23b3ba45u, 0xf779deaeu, 0x05125dadu,
    0x1642ae59u, 0xe4292d5au, 0xba3a117eu, 0x4851927du, 0x5b016189u, 0xa96ae28au,
    0x7da08661u, 0x8fcb0562u, 0x9c9bf696u, 0x6ef07595u, 0x417b1dbcu, 0xb3109ebfu,
    0xa0406d4bu, 0x522bee48u, 0x86e18aa3u, 0x748a09a0u, 0x67dafa54u, 0x95b17957u,
    0xcba24573u, 0x39c9c670u, 0x2a993584u, 0xd8f2b687u, 0x0c38d26cu, 0xfe53516fu,
    0xed03a29bu, 0x1f682198u, 0x5125dad3u, 0xa34e59d0u, 0xb01eaa24u, 0x42752927u,
    0x96bf4dccu, 0x64d4cecfu, 0x77843d3bu, 0x85efbe38u, 0xdbfc821cu, 0x2997011fu,
    0x3ac7f2ebu, 0xc8ac71e8u, 0x1c661503u, 0xee0d9600u, 0xfd5d65f4u, 0x0f36e6f7u,
    0x61c69362u, 0x93ad1061u, 0x80fde395u, 0x72966096u, 0xa65c047du, 0x5437877eu,
    0x4767748au, 0xb50cf789u, 0xeb1fcbadu, 0x197448aeu, 0x0a24bb5au, 0xf84f3859u,
    0x2c855cb2u, 0xdeeedfb1u, 0xcdbe2c45u, 0x3fd5af46u, 0x7198540du, 0x83f3d70eu,
    0x90a324fau, 0x62c8a7f9u, 0xb602c312u, 0x44694011u, 0x5739b3e5u, 0xa55230e6u,
    0xfb410cc2u, 0x092a8fc1u, 0x1a7a7c35u, 0xe811ff36u, 0x3cdb9bddu, 0xceb018deu,
    0xdde0eb2au, 0x2f8b6829u, 0x82f63b78u, 0x709db87bu, 0x63cd4b8fu, 0x91a6c88cu,
    0x456cac67u, 0xb7072f64u, 0xa457dc90u, 0x563c5f93u, 0x082f63b7u, 0xfa44e0b4u,
    0xe9141340u, 0x1b7f9043u, 0xcfb5f4a8u, 0x3dde77abu, 0x2e8e845fu, 0xdce5075cu,
    0x92a8fc17u, 0x60c37f14u, 0x73938ce0u, 0x81f80fe3u, 0x55326b08u, 0xa759e80bu,
    0xb4091bffu, 0x466298fcu, 0x1871a4d8u, 0xea1a27dbu, 0xf94ad42fu, 0x0b21572cu,
    0xdfeb33c7u, 0x2d80b0c4u, 0x3ed04330u, 0xccbbc033u, 0xa24bb5a6u, 0x502036a5u,
    0x4370c551u, 0xb11b4652u, 0x65d122b9u, 0x97baa1bau, 0x84ea524eu, 0x7681d14du,
    0x2892ed69u, 0xdaf96e6au, 0xc9a99d9eu, 0x3bc21e9du, 0xef087a76u, 0x1d63f975u,
    0x0e330a81u, 0xfc588982u, 0xb21572c9u, 0x407ef1cau, 0x532e023eu, 0xa145813du,
    0x758fe5d6u, 0x87e466d5u, 0x94b49521u, 0x66df1622u, 0x38cc2a06u, 0xcaa7a905u,
    0xd9f75af1u, 0x2b9cd9f2u, 0xff56bd19u, 0x0d3d3e1au, 0x1e6dcdeeu, 0xec064eedu,
    0xc38d26c4u, 0x31e6a5c7u, 0x22b65633u, 0xd0ddd530u, 0x0417b1dbu, 0xf67c32d8u,
    0xe52cc12cu, 0x1747422fu, 0x49547e0bu, 0xbb3ffd08u, 0xa86f0efcu, 0x5a048dffu,
    0x8ecee914u, 0x7ca56a17u, 0x6ff599e3u, 0x9d9e1ae0u, 0xd3d3e1abu, 0x21b862a8u,
    0x32e8915cu, 0xc083125fu, 0x144976b4u, 0xe622f5b7u, 0xf5720643u, 0x07198540u,
    0x590ab964u, 0xab613a67u, 0xb831c993u, 0x4a5a4a90u, 0x9e902e7bu, 0x6cfbad78u,
    0x7fab5e8cu, 0x8dc0dd8fu, 0xe330a81au, 0x115b2b19u, 0x020bd8edu, 0xf0605beeu,
    0x24aa3f05u, 0xd6c1bc06u, 0xc5914ff2u, 0x37faccf1u, 0x69e9f0d5u, 0x9b8273d6u,
    0x88d28022u, 0x7ab90321u, 0xae7367cau, 0x5c18e4c9u, 0x4f48173du, 0xbd23943eu,
    0xf36e6f75u, 0x0105ec76u, 0x12551f82u, 0xe03e9c81u, 0x34f4f86au, 0xc69f7b69u,
    0xd5cf889du, 0x27a40b9eu, 0x79b737bau, 0x8bdcb4b9u, 0x988c474du, 0x6ae7c44eu,
    0xbe2da0a5u, 0x4c4623a6u, 0x5f16d052u, 0xad7d5351u,
};

static uint32_t crc_byte(uint32_t crc, uint32_t b) { return (crc >> 8) ^ crc_table[(crc ^ b) & 0xFFu]; }

uint32_t lsc_crc_bytes(uint32_t crc, const uint8_t *p, size_t n) {
    for (size_t i = 0; i < n; i++) crc = crc_byte(crc, p[i]);
    return crc;
}

uint32_t lsc_crc_pcm(uint32_t crc, const int16_t *x, size_t n) {
    for (size_t i = 0; i < n; i++) {
        uint32_t u = (uint16_t)x[i];
        crc = crc_byte(crc_byte(crc, u & 0xFFu), u >> 8);
    }
    return crc;
}

/* ----------------------------------------------------------- the header */

static const uint32_t rate_hz[] = {0, 8000, 11025, 12000, 16000, 22050, 24000, 32000, 44100, 48000};
#define RATE_CODES ((int)(sizeof rate_hz / sizeof rate_hz[0]))

int lsc_rate_code(uint32_t hz) {
    for (int c = 0; c < RATE_CODES; c++)
        if (rate_hz[c] == hz) return c;
    return -1;
}

uint32_t lsc_rate_hz(int code) { return code >= 0 && code < RATE_CODES ? rate_hz[code] : 0; }

const char *lsc_strerror(int status) {
    switch (status) {
    case LSC_OK: return "ok";
    case LSC_ERR_ARG: return "invalid argument";
    case LSC_ERR_SPACE: return "buffer too small";
    case LSC_ERR_HEADER: return "record header not defined by the format";
    case LSC_ERR_LENGTH: return "record length, sample count and buffer disagree";
    case LSC_ERR_CRC: return "record CRC mismatch";
    case LSC_ERR_STREAM: return "coded payload not defined by the format";
    case LSC_ERR_PCM_CRC: return "decoded samples' CRC mismatch";
    case LSC_ERR_IO: return "read or write failed";
    case LSC_ERR_FILE: return "file header, footer or table not valid";
    case LSC_ERR_INEXACT: return "f32 sample is not exactly a 16-bit value / 32768";
    case LSC_ERR_FULL: return "file table full";
    case LSC_ERR_STATE: return "writer already failed or finished";
    case LSC_ERR_RANGE: return "samples past the end of the file";
    default: return "unknown status";
    }
}

int lsc_inspect(const uint8_t *rec, size_t len, lsc_info *info) {
    if (!rec) return LSC_ERR_ARG;
    if (len < LSC_HEADER_BYTES) return LSC_ERR_LENGTH;
    if (memcmp(rec, LSC_MAGIC, 4) != 0 || rec[8] != LSC_VERSION || rec[9] != LSC_FORMAT_S16 ||
        rec[10] >= RATE_CODES || rec[11] > LSC_MODE_CODED)
        return LSC_ERR_HEADER;
    uint32_t record_len = lsc_rd32(rec + 12), n = lsc_rd32(rec + 16);
    /* In 64 bits, so that 2N cannot wrap: N is any 32-bit value here. */
    uint64_t raw_len = LSC_HEADER_BYTES + 2 * (uint64_t)n;
    if (record_len != len) return LSC_ERR_LENGTH;
    if (rec[11] == LSC_MODE_RAW ? record_len != raw_len
                                : n < 1 || record_len <= LSC_HEADER_BYTES || record_len >= raw_len)
        return LSC_ERR_LENGTH;
    if (info) {
        info->samples = n;
        info->sample_rate = rate_hz[rec[10]];
        info->record_len = record_len;
        info->coded = rec[11] == LSC_MODE_CODED;
    }
    return LSC_OK;
}

/* ---------------------------------------------------------- bit reading */

/* The payload is read least significant bit first through a 64-bit word:
 * acc holds nbits unread bits at its bottom and zeros above them, refilled a
 * byte at a time whenever a field might need more. Reading past the end
 * sets err and gives zeros; the caller checks err before trusting a value. */
typedef struct {
    const uint8_t *p, *end;
    uint64_t acc;
    int nbits;
    int err;
} bitreader;

static void refill(bitreader *b) {
    while (b->nbits <= 56 && b->p < b->end) {
        b->acc |= (uint64_t)*b->p++ << b->nbits;
        b->nbits += 8;
    }
}

static void skip(bitreader *b, int n) {
    b->acc >>= n;
    b->nbits -= n;
}

/* n bits, 1 to 32. */
static uint32_t getbits(bitreader *b, int n) {
    if (b->nbits < n) refill(b);
    if (b->nbits < n) {
        b->err = 1;
        return 0;
    }
    uint32_t v = (uint32_t)(b->acc & ((((uint64_t)1) << n) - 1));
    skip(b, n);
    return v;
}

/* Index of the lowest set bit of a nonzero v. */
static int lowest_one(uint32_t v) {
#if defined(__GNUC__) || defined(__clang__)
    return __builtin_ctz(v);
#else
    int i = 0;
    while (!(v & 1u)) v >>= 1, i++;
    return i;
#endif
}

/* One folded residual z under Rice parameter k, or -1 if the bits are not
 * one the format defines. The longest code is 32 bits: 16 zeros and a
 * 16-bit escape, or fewer zeros, the stop bit and k <= 15 bits. */
static int32_t get_residual(bitreader *b, int k) {
    if (b->nbits < 32) refill(b);
    uint32_t run = (uint32_t)b->acc & 0xFFFFu;
    if (run == 0) {
        /* 16 zeros: no stop bit, then z in 16 bits. An escape for a value the
         * unary code could carry is a second coding of it, so invalid. */
        if (b->nbits < 32) return -1;
        uint32_t z = (uint32_t)(b->acc >> 16) & 0xFFFFu;
        skip(b, 32);
        return (z >> k) < 16 ? -1 : (int32_t)z;
    }
    /* acc is zero above its nbits, so the one found is a bit that is there. */
    int q = lowest_one(run);
    if (b->nbits < q + 1 + k) return -1;
    uint32_t z = (uint32_t)q << k | ((uint32_t)(b->acc >> (q + 1)) & ((1u << k) - 1u));
    skip(b, q + 1 + k);
    return z > 65535u ? -1 : (int32_t)z;
}

/* ------------------------------------------------------------- decoding */

/* floor(acc / 2^sh) without shifting a negative value, whose result C leaves
 * to the implementation. */
static int64_t floor_shift(int64_t acc, int sh) {
    return acc >= 0 ? acc >> sh : -((-acc + (((int64_t)1 << sh) - 1)) >> sh);
}

/* The history h[t] is the sample t + 1 before i: out[i - 1 - t], or the first
 * sample for a position before the record (the format starts h as 32 copies
 * of it). Reading h from out spares shifting a 32-sample array each sample. */
static int64_t predict(const int32_t *c, int order, const int16_t *out, uint32_t i, int64_t first) {
    int64_t acc = 0;
    if (i >= (uint32_t)order) {
        const int16_t *h = out + i - 1;
        for (int t = 0; t < order; t++) acc += (int64_t)c[t] * h[-t];
    } else {
        for (int t = 0; t < order; t++)
            acc += (int64_t)c[t] * ((int64_t)i - 1 - t >= 0 ? out[i - 1 - t] : first);
    }
    return acc;
}

static int decode_coded(const uint8_t *payload, size_t len, uint32_t n, int16_t *out) {
    bitreader b = {payload, payload + len, 0, 0, 0};
    uint32_t state = 8u << getbits(&b, 4);
    int32_t first = lsc_s16(getbits(&b, 16));
    if (b.err) return LSC_ERR_STREAM;
    out[0] = (int16_t)first;
    uint32_t done = 1;
    while (done < n) {
        uint32_t hd = getbits(&b, 16);
        if (b.err) return LSC_ERR_STREAM;
        uint32_t size_code = hd & 7u, type = hd >> 3 & 63u, width = hd >> 9 & 3u, sh = hd >> 11 & 15u;
        if (hd >> 15 || width == 3) return LSC_ERR_STREAM;
        if (type > LSC_ORDER_MAX && type != LSC_TYPE_CONST && type != LSC_TYPE_VERBATIM)
            return LSC_ERR_STREAM;
        if ((type == 0 || type > LSC_ORDER_MAX) && (width || sh)) return LSC_ERR_STREAM;
        uint32_t len_b = 64u << size_code;
        if (len_b > n - done) len_b = n - done;
        uint32_t end = done + len_b;

        if (type == LSC_TYPE_CONST) {
            int16_t v = (int16_t)lsc_s16(getbits(&b, 16));
            if (b.err) return LSC_ERR_STREAM;
            while (done < end) out[done++] = v;
            continue;
        }
        if (type == LSC_TYPE_VERBATIM) {
            while (done < end) out[done++] = (int16_t)lsc_s16(getbits(&b, 16));
            if (b.err) return LSC_ERR_STREAM;
            continue;
        }
        int32_t c[LSC_ORDER_MAX];
        int w = 12 + 2 * (int)width;
        for (uint32_t t = 0; t < type; t++) {
            uint32_t u = getbits(&b, w);
            c[t] = (int32_t)u - (int32_t)((u & (1u << (w - 1))) << 1);
        }
        if (b.err) return LSC_ERR_STREAM;
        int64_t round = sh ? (int64_t)1 << (sh - 1) : 0;
        for (; done < end; done++) {
            int32_t z = get_residual(&b, lsc_rice_k(state));
            if (z < 0) return LSC_ERR_STREAM;
            state = state - (state >> 3) + (uint32_t)z;
            int64_t r = z & 1 ? -1 - (z >> 1) : z >> 1;
            int64_t p = floor_shift(round + predict(c, (int)type, out, done, first), (int)sh);
            /* p + r wraps mod 2^16: the residual was taken mod 2^16. Done in
             * unsigned arithmetic, where wrapping is defined. */
            out[done] = (int16_t)lsc_s16((uint32_t)((uint64_t)p + (uint64_t)r));
        }
    }
    /* Only zero bits to the next byte, and no byte after that. acc holds the
     * bits read but not used, and is zero above them. */
    if (b.p != b.end || b.nbits >= 8 || b.acc != 0) return LSC_ERR_STREAM;
    return LSC_OK;
}

int lsc_decode(const uint8_t *rec, size_t len, int16_t *out, size_t cap, lsc_info *info) {
    lsc_info hd;
    int st = lsc_inspect(rec, len, &hd);
    if (st != LSC_OK) return st;
    if (hd.samples > cap) return LSC_ERR_SPACE;
    if (hd.samples && !out) return LSC_ERR_ARG;
    if ((lsc_crc_bytes(LSC_CRC_INIT, rec + 8, len - 8) ^ LSC_CRC_INIT) != lsc_rd32(rec + 4))
        return LSC_ERR_CRC;
    const uint8_t *payload = rec + LSC_HEADER_BYTES;
    if (!hd.coded) {
        for (uint32_t i = 0; i < hd.samples; i++) out[i] = (int16_t)lsc_s16(lsc_rd16(payload + 2 * (size_t)i));
    } else {
        st = decode_coded(payload, len - LSC_HEADER_BYTES, hd.samples, out);
        if (st != LSC_OK) return st;
    }
    if ((lsc_crc_pcm(LSC_CRC_INIT, out, hd.samples) ^ LSC_CRC_INIT) != lsc_rd32(rec + 20))
        return LSC_ERR_PCM_CRC;
    if (info) *info = hd;
    return LSC_OK;
}
