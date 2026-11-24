/* The seekable file: docs/FILE.md.
 *
 * Copyright (c) 2026 Peter Hebert. MIT license: see LICENSE.
 *
 * A header, then records of chunk_samples samples each (the last may be
 * shorter), each one a whole record that decodes alone, then a table of
 * where each record ends and a footer that says how many there are. The
 * writer only appends, so a recording can be written as it arrives; the
 * reader only reads at offsets, so a file can be mapped or read in pieces.
 *
 * A file is untrusted input, read under the rules records are: every field
 * of the header and the footer is checked, with its CRC, before anything is
 * sized from it; counts are bounded by the file's own size before they are
 * multiplied; the whole table is read once at open, its CRC checked and
 * each entry held to the ones beside it; and each record is held again to
 * the table and to its expected sample count when it is decoded.
 */
#include "lsc_internal.h"

#define ALIGN 16
#define FILE_VERSION 1
/* The smallest record a chunk can be: a coded record is longer than its
 * 24-byte header, and a raw one of a sample is 26 bytes. */
#define MIN_RECORD (LSC_HEADER_BYTES + 1)
#define TABLE_ENTRY 8
#define TABLE_PIECE 64          /* entries read at a time when checking the table */
#define NO_CHUNK UINT32_MAX

enum { OPEN, FINISHED, FAILED };

struct lsc_writer {
    lsc_write_fn write;
    void *ctx;
    lsc_options codec;
    int kind, state;
    uint32_t chunk, max_chunks, chunks, fill, fallbacks;
    uint64_t offset, samples;
    int16_t *pcm;               /* the chunk being filled */
    uint8_t *rec;               /* lsc_encode_bound(chunk) */
    void *scratch;
    size_t scratch_size;
    uint8_t *table;             /* TABLE_ENTRY bytes a chunk, as written */
};

struct lsc_reader {
    lsc_read_fn read;
    void *ctx;
    lsc_file_info info;
    uint32_t rate_hz;           /* what each record's rate code must say */
    uint64_t file_size, table_at;
    uint8_t *rec;
    size_t rec_cap;
    int16_t *pcm;
    uint32_t cached, cached_n;  /* the record in pcm, and its samples */
};

static size_t align_up(size_t v) { return (v + (ALIGN - 1)) & ~(size_t)(ALIGN - 1); }
static uint8_t *aligned(void *mem) { return (uint8_t *)mem + (ALIGN - (uintptr_t)mem % ALIGN) % ALIGN; }
static uint32_t crc(const uint8_t *p, size_t n) { return lsc_crc_bytes(LSC_CRC_INIT, p, n) ^ LSC_CRC_INIT; }

/* What a record of this file says its rate is: the file's, where the record
 * format has a code for it, else unspecified. */
static uint32_t record_rate(uint32_t hz) { return lsc_rate_code(hz) > 0 ? hz : 0; }

/* ----------------------------------------------------------------- writer */

typedef struct {
    size_t pcm, rec, scratch, table, total;
} writer_layout;

static int writer_layout_of(const lsc_writer_config *cfg, uint32_t chunk, writer_layout *l) {
    size_t rec = lsc_encode_bound(chunk), scratch = lsc_encode_scratch_size(chunk, cfg->codec.level);
    uint64_t table = (uint64_t)TABLE_ENTRY * cfg->max_chunks;
    if (!rec || !scratch || table > SIZE_MAX / 2) return 0;
    l->pcm = align_up(sizeof(struct lsc_writer));
    l->rec = align_up(l->pcm + 2 * (size_t)chunk);
    l->scratch = align_up(l->rec + rec);
    l->table = align_up(l->scratch + scratch);
    if ((size_t)table > SIZE_MAX - l->table - ALIGN) return 0;
    l->total = l->table + (size_t)table + ALIGN;
    return 1;
}

static int config_ok(const lsc_writer_config *cfg, uint32_t *chunk) {
    if (!cfg || cfg->sample_rate == 0 || (cfg->kind != LSC_KIND_S16 && cfg->kind != LSC_KIND_F32) ||
        cfg->codec.level < LSC_DEFAULT || cfg->codec.level > LSC_MAX)
        return 0;
    *chunk = cfg->chunk_samples ? cfg->chunk_samples : LSC_FILE_DEFAULT_CHUNK;
    return *chunk <= LSC_FILE_MAX_CHUNK;
}

size_t lsc_writer_size(const lsc_writer_config *cfg) {
    uint32_t chunk;
    writer_layout l;
    return config_ok(cfg, &chunk) && writer_layout_of(cfg, chunk, &l) ? l.total : 0;
}

static int emit(lsc_writer *w, const void *p, size_t n) {
    if (w->write(w->ctx, p, n) != 0) {
        w->state = FAILED;
        return LSC_ERR_IO;
    }
    w->offset += n;
    return LSC_OK;
}

int lsc_writer_init(lsc_writer **out, void *mem, size_t size, const lsc_writer_config *cfg, lsc_write_fn write,
                    void *ctx) {
    uint32_t chunk;
    writer_layout l;
    if (!out || !mem || !write || !config_ok(cfg, &chunk) || !writer_layout_of(cfg, chunk, &l)) return LSC_ERR_ARG;
    if (size < l.total) return LSC_ERR_SPACE;
    uint8_t *base = aligned(mem);
    lsc_writer *w = (lsc_writer *)(void *)base;
    memset(w, 0, sizeof *w);
    w->write = write;
    w->ctx = ctx;
    w->codec = cfg->codec;
    w->codec.sample_rate = record_rate(cfg->sample_rate);
    w->kind = cfg->kind;
    w->chunk = chunk;
    w->max_chunks = cfg->max_chunks;
    w->pcm = (int16_t *)(void *)(base + l.pcm);
    w->rec = base + l.rec;
    w->scratch = base + l.scratch;
    w->scratch_size = lsc_encode_scratch_size(chunk, cfg->codec.level);
    w->table = base + l.table;

    uint8_t h[LSC_FILE_HEADER_BYTES] = {0};
    memcpy(h, LSC_FILE_MAGIC, 4);
    h[8] = FILE_VERSION;
    h[9] = (uint8_t)cfg->kind;
    lsc_wr32(h + 12, cfg->sample_rate);
    lsc_wr32(h + 16, chunk);
    lsc_wr32(h + 4, crc(h + 8, sizeof h - 8));
    *out = w;
    return emit(w, h, sizeof h);
}

static int flush_chunk(lsc_writer *w) {
    if (w->chunks == w->max_chunks) {
        w->state = FAILED;
        return LSC_ERR_FULL;
    }
    lsc_result res;
    int st = lsc_encode(w->pcm, w->fill, &w->codec, w->scratch, w->scratch_size, w->rec,
                        lsc_encode_bound(w->chunk), &res);
    if (st != LSC_OK) {
        w->state = FAILED;
        return st;
    }
    if (res.fallback) w->fallbacks++;
    if ((st = emit(w, w->rec, res.len)) != LSC_OK) return st;
    lsc_wr64(w->table + (size_t)TABLE_ENTRY * w->chunks, w->offset);
    w->chunks++;
    w->samples += w->fill;
    w->fill = 0;
    return LSC_OK;
}

/* An f32 sample as the 16-bit k it is exactly k / 32768 of, the value a
 * decoder gives for a 16-bit sample. Anything else - a fraction, -0.0, a
 * value out of range, a NaN - is not, and is refused: the file keeps 16
 * bits, so it could not give that float back. Comparing the float rebuilt
 * from k bit for bit settles every case at once. */
static int exact_s16(float v, int16_t *out) {
    float s = v * 32768.0f;
    if (!(s >= -32768.0f && s <= 32767.0f)) return 0;
    int32_t k = (int32_t)s;
    float back = (float)k / 32768.0f;
    uint32_t a, b;
    memcpy(&a, &v, 4);
    memcpy(&b, &back, 4);
    if (a != b) return 0;
    *out = (int16_t)k;
    return 1;
}

static int push(lsc_writer *w, const int16_t *x16, const float *x32, size_t n) {
    if (!w) return LSC_ERR_ARG;
    if (w->state != OPEN) return LSC_ERR_STATE;
    if (n && !x16 && !x32) return LSC_ERR_ARG;
    if (x16 ? w->kind != LSC_KIND_S16 : w->kind != LSC_KIND_F32) return LSC_ERR_ARG;
    while (n) {
        size_t take = w->chunk - w->fill;
        if (take > n) take = n;
        if (x16) {
            memcpy(w->pcm + w->fill, x16, take * sizeof *x16);
            x16 += take;
        } else {
            for (size_t i = 0; i < take; i++)
                if (!exact_s16(x32[i], &w->pcm[w->fill + i])) {
                    w->state = FAILED;
                    return LSC_ERR_INEXACT;
                }
            x32 += take;
        }
        w->fill += (uint32_t)take;
        n -= take;
        if (w->fill == w->chunk) {
            int st = flush_chunk(w);
            if (st != LSC_OK) return st;
        }
    }
    return LSC_OK;
}

int lsc_writer_push_s16(lsc_writer *w, const int16_t *x, size_t n) {
    static const int16_t none = 0;
    return push(w, x ? x : n ? NULL : &none, NULL, n);
}

int lsc_writer_push_f32(lsc_writer *w, const float *x, size_t n) {
    static const float none = 0;
    if (w && w->state == OPEN && w->kind != LSC_KIND_F32) return LSC_ERR_ARG;
    return push(w, NULL, x ? x : n ? NULL : &none, n);
}

int lsc_writer_finish(lsc_writer *w) {
    if (!w) return LSC_ERR_ARG;
    if (w->state != OPEN) return LSC_ERR_STATE;
    int st;
    if (w->fill && (st = flush_chunk(w)) != LSC_OK) return st;
    size_t table = (size_t)TABLE_ENTRY * w->chunks;
    uint8_t f[LSC_FILE_FOOTER_BYTES];
    lsc_wr64(f, w->samples);
    lsc_wr32(f + 8, w->chunks);
    lsc_wr32(f + 12, crc(w->table, table));
    lsc_wr32(f + 16, crc(f, 16));
    memcpy(f + 20, LSC_FILE_MAGIC, 4);
    if ((st = emit(w, w->table, table)) != LSC_OK || (st = emit(w, f, sizeof f)) != LSC_OK) return st;
    w->state = FINISHED;
    return LSC_OK;
}

uint32_t lsc_writer_fallbacks(const lsc_writer *w) { return w ? w->fallbacks : 0; }

/* ----------------------------------------------------------------- reader */

static int fetch(lsc_read_fn read, void *ctx, uint64_t off, void *buf, size_t n) {
    return read(ctx, off, buf, n) == 0 ? LSC_OK : LSC_ERR_IO;
}

static size_t reader_size_of(uint32_t chunk) {
    return align_up(sizeof(struct lsc_reader)) + align_up(lsc_encode_bound(chunk)) + 2 * (size_t)chunk + ALIGN;
}

/* The header and the footer, each checked whole; the table's place from
 * them. Nothing is sized from a field until it has been checked. */
static int probe(lsc_read_fn read, void *ctx, uint64_t size, lsc_file_info *info, uint64_t *table_at,
                 uint32_t *table_crc) {
    uint8_t h[LSC_FILE_HEADER_BYTES], f[LSC_FILE_FOOTER_BYTES];
    int st;
    if (!read || !info) return LSC_ERR_ARG;
    if (size < LSC_FILE_HEADER_BYTES + LSC_FILE_FOOTER_BYTES) return LSC_ERR_FILE;
    if ((st = fetch(read, ctx, 0, h, sizeof h)) != LSC_OK) return st;
    if ((st = fetch(read, ctx, size - sizeof f, f, sizeof f)) != LSC_OK) return st;

    if (memcmp(h, LSC_FILE_MAGIC, 4) != 0 || crc(h + 8, sizeof h - 8) != lsc_rd32(h + 4)) return LSC_ERR_FILE;
    uint32_t rate = lsc_rd32(h + 12), chunk = lsc_rd32(h + 16);
    if (h[8] != FILE_VERSION || h[9] > LSC_KIND_F32 || lsc_rd16(h + 10) != 0 || lsc_rd32(h + 20) != 0 ||
        rate == 0 || chunk == 0 || chunk > LSC_FILE_MAX_CHUNK)
        return LSC_ERR_FILE;

    if (memcmp(f + 20, LSC_FILE_MAGIC, 4) != 0 || crc(f, 16) != lsc_rd32(f + 16)) return LSC_ERR_FILE;
    uint64_t samples = lsc_rd64(f);
    uint32_t chunks = lsc_rd32(f + 8);
    /* Each record takes at least MIN_RECORD bytes and its entry 8, so the
     * file's size bounds the count before anything is multiplied by it. */
    uint64_t body = size - LSC_FILE_HEADER_BYTES - LSC_FILE_FOOTER_BYTES;
    if (chunks > body / (MIN_RECORD + TABLE_ENTRY)) return LSC_ERR_FILE;
    if (chunks == 0 ? samples != 0
                    : samples <= (uint64_t)(chunks - 1) * chunk || samples > (uint64_t)chunks * chunk)
        return LSC_ERR_FILE;

    info->sample_rate = rate;
    info->chunk_samples = chunk;
    info->chunks = chunks;
    info->kind = h[9];
    info->samples = samples;
    *table_at = size - LSC_FILE_FOOTER_BYTES - (uint64_t)TABLE_ENTRY * chunks;
    *table_crc = lsc_rd32(f + 12);
    return LSC_OK;
}

int lsc_file_probe(lsc_read_fn read, void *ctx, uint64_t file_size, lsc_file_info *info, size_t *reader_size) {
    uint64_t table_at;
    uint32_t table_crc;
    int st = probe(read, ctx, file_size, info, &table_at, &table_crc);
    if (st == LSC_OK && reader_size) *reader_size = reader_size_of(info->chunk_samples);
    return st;
}

/* Record i's extent, [*start, *end), held to the table's rules: after the
 * header, before the table, at least MIN_RECORD and at most a raw record. */
static int extent_ok(const lsc_reader *r, uint64_t start, uint64_t end) {
    return start >= LSC_FILE_HEADER_BYTES && end <= r->table_at && end > start && end - start >= MIN_RECORD &&
           end - start <= r->rec_cap;
}

int lsc_reader_open(lsc_reader **out, void *mem, size_t size, lsc_read_fn read, void *ctx, uint64_t file_size) {
    lsc_file_info info;
    uint64_t table_at;
    uint32_t table_crc;
    if (!out || !mem) return LSC_ERR_ARG;
    int st = probe(read, ctx, file_size, &info, &table_at, &table_crc);
    if (st != LSC_OK) return st;
    if (size < reader_size_of(info.chunk_samples)) return LSC_ERR_SPACE;

    uint8_t *base = aligned(mem);
    lsc_reader *r = (lsc_reader *)(void *)base;
    memset(r, 0, sizeof *r);
    r->read = read;
    r->ctx = ctx;
    r->info = info;
    r->rate_hz = record_rate(info.sample_rate);
    r->file_size = file_size;
    r->table_at = table_at;
    r->rec_cap = lsc_encode_bound(info.chunk_samples);
    r->rec = base + align_up(sizeof *r);
    r->pcm = (int16_t *)(void *)(r->rec + align_up(r->rec_cap));
    r->cached = NO_CHUNK;

    /* The table once, whole, a piece at a time: its CRC, and each end after
     * the one before by a record's length, the last where the table starts. */
    uint8_t piece[TABLE_PIECE * TABLE_ENTRY];
    uint32_t c = LSC_CRC_INIT;
    uint64_t prev = LSC_FILE_HEADER_BYTES;
    for (uint32_t i = 0; i < info.chunks;) {
        uint32_t take = info.chunks - i < TABLE_PIECE ? info.chunks - i : TABLE_PIECE;
        if ((st = fetch(read, ctx, table_at + (uint64_t)TABLE_ENTRY * i, piece, (size_t)take * TABLE_ENTRY)) != LSC_OK)
            return st;
        c = lsc_crc_bytes(c, piece, (size_t)take * TABLE_ENTRY);
        for (uint32_t j = 0; j < take; j++) {
            uint64_t end = lsc_rd64(piece + (size_t)TABLE_ENTRY * j);
            if (!extent_ok(r, prev, end)) return LSC_ERR_FILE;
            prev = end;
        }
        i += take;
    }
    if ((c ^ LSC_CRC_INIT) != table_crc || prev != table_at) return LSC_ERR_FILE;
    *out = r;
    return LSC_OK;
}

void lsc_reader_info(const lsc_reader *r, lsc_file_info *info) {
    if (r && info) *info = r->info;
}

/* Decode record i into r->pcm, unless it is there already. */
static int load(lsc_reader *r, uint32_t i) {
    if (r->cached == i) return LSC_OK;
    r->cached = NO_CHUNK;
    uint8_t e[2 * TABLE_ENTRY];
    uint64_t start, end;
    int st;
    if (i == 0) {
        if ((st = fetch(r->read, r->ctx, r->table_at, e, TABLE_ENTRY)) != LSC_OK) return st;
        start = LSC_FILE_HEADER_BYTES;
        end = lsc_rd64(e);
    } else {
        if ((st = fetch(r->read, r->ctx, r->table_at + (uint64_t)TABLE_ENTRY * (i - 1), e, sizeof e)) != LSC_OK)
            return st;
        start = lsc_rd64(e);
        end = lsc_rd64(e + TABLE_ENTRY);
    }
    /* Checked at open; checked again, since the file is read again. */
    if (!extent_ok(r, start, end)) return LSC_ERR_FILE;
    size_t len = (size_t)(end - start);
    if ((st = fetch(r->read, r->ctx, start, r->rec, len)) != LSC_OK) return st;
    /* The record must be the one the file says is here: its sample count
     * and its rate, checked before it is decoded. */
    uint64_t before = (uint64_t)i * r->info.chunk_samples, left = r->info.samples - before;
    uint32_t expect = left < r->info.chunk_samples ? (uint32_t)left : r->info.chunk_samples;
    lsc_info info;
    if ((st = lsc_inspect(r->rec, len, &info)) != LSC_OK) return st;
    if (info.samples != expect || info.sample_rate != r->rate_hz) return LSC_ERR_FILE;
    if ((st = lsc_decode(r->rec, len, r->pcm, expect, NULL)) != LSC_OK) return st;
    r->cached = i;
    r->cached_n = expect;
    return LSC_OK;
}

static int read_range(lsc_reader *r, uint64_t first, size_t n, int16_t *o16, float *o32) {
    if (!r || (n && !o16 && !o32)) return LSC_ERR_ARG;
    if (first > r->info.samples || n > r->info.samples - first) return LSC_ERR_RANGE;
    while (n) {
        uint32_t i = (uint32_t)(first / r->info.chunk_samples), at = (uint32_t)(first % r->info.chunk_samples);
        int st = load(r, i);
        if (st != LSC_OK) return st;
        size_t take = r->cached_n - at;
        if (take > n) take = n;
        if (o16) {
            memcpy(o16, r->pcm + at, take * sizeof *o16);
            o16 += take;
        } else {
            for (size_t j = 0; j < take; j++) o32[j] = (float)r->pcm[at + j] / 32768.0f;
            o32 += take;
        }
        first += take;
        n -= take;
    }
    return LSC_OK;
}

int lsc_reader_read_s16(lsc_reader *r, uint64_t first, size_t n, int16_t *out) {
    return read_range(r, first, n, out, NULL);
}

int lsc_reader_read_f32(lsc_reader *r, uint64_t first, size_t n, float *out) {
    return read_range(r, first, n, NULL, out);
}
