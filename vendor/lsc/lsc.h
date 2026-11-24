/* lsc - a lossless codec for short mono 16-bit speech, and a seekable file
 * of it for long recordings.
 *
 * Copyright (c) 2026 Peter Hebert. MIT license: see LICENSE.
 *
 * A record is one clip, self-contained: a 24-byte header and the samples,
 * coded with a per-block linear predictor and an adaptive Rice code, or
 * stored raw when coding would not make them smaller. docs/RECORD.md is its
 * wire format. A file (docs/FILE.md) is a header, records of a fixed number
 * of samples each, and a table of where each one ends, so a reader can
 * decode any stretch of samples by reading only the records it covers.
 *
 * Every function is re-entrant: nothing here keeps state between calls, and
 * the library never allocates. The caller hands in every buffer, sized by
 * the functions that say how much each needs. Two threads may use the
 * library at once as long as they do not share an output buffer, a scratch
 * buffer, a writer or a reader.
 *
 * Decoding is integer arithmetic only, so every machine gives the same
 * samples from the same bytes. Encoding uses doubles to choose a predictor;
 * what it chooses can differ by machine, but every record it writes decodes
 * to its input, and by default it checks that before it returns.
 */
#ifndef LSC_H
#define LSC_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* The record's first four bytes, "r" for record; a file's are LSC_FILE_MAGIC.
 * This is the one place each is spelled. */
#define LSC_MAGIC "LSCr"
#define LSC_HEADER_BYTES 24

/* The most samples one record holds: its length is a 32-bit field and a raw
 * record is 24 + 2N bytes. */
#define LSC_MAX_SAMPLES 2147483635u

enum lsc_status {
    LSC_OK = 0,
    LSC_ERR_ARG = -1,       /* a null pointer, or an option out of range */
    LSC_ERR_SPACE = -2,     /* a caller's buffer is smaller than it must be */
    LSC_ERR_HEADER = -3,    /* magic, version, sample format, rate or mode undefined */
    LSC_ERR_LENGTH = -4,    /* record_len, sample count and buffer disagree */
    LSC_ERR_CRC = -5,       /* the record's CRC */
    LSC_ERR_STREAM = -6,    /* a coded payload this format does not define */
    LSC_ERR_PCM_CRC = -7,   /* the decoded samples' CRC */
    LSC_ERR_IO = -8,        /* a read or write callback failed */
    LSC_ERR_FILE = -9,      /* a file's header, footer or table is not valid */
    LSC_ERR_INEXACT = -10,  /* an f32 sample is not exactly k / 32768 */
    LSC_ERR_FULL = -11,     /* a writer's table has no room for another record */
    LSC_ERR_STATE = -12,    /* a writer used after it failed or finished */
    LSC_ERR_RANGE = -13     /* samples asked for past the end of a file */
};

/* A short English description of a status, for a log. */
const char *lsc_strerror(int status);

/* ---------------------------------------------------------------- records */

/* How hard the encoder looks. On 137 clips of 4 s speech on an M4 Pro
 * (README, "Measurements"), DEFAULT's records are 0.1% larger than MAX's
 * on full-band speech and 0.2% on telephone band, in a sixth of the time;
 * FAST's 1.2% and 1.9%, in a twentieth. */
enum lsc_level {
    LSC_DEFAULT = 0,        /* blocks of 256 to 4096 samples, a few orders costed */
    LSC_FAST = 1,           /* blocks of 1024, a few orders costed, 14-bit taps */
    LSC_MAX = 2             /* blocks of 256 to 4096, every order and tap width */
};

/* All zero is the default: LSC_DEFAULT, rate unspecified, verify on. */
typedef struct {
    int level;              /* enum lsc_level */
    uint32_t sample_rate;   /* Hz: 0 (unspecified), 8000, 11025, 12000, 16000,
                               22050, 24000, 32000, 44100 or 48000 */
    int no_verify;          /* nonzero skips decoding the record to check it */
} lsc_options;

/* What a record's header says. */
typedef struct {
    uint32_t samples;       /* N */
    uint32_t sample_rate;   /* Hz, 0 if unspecified */
    uint32_t record_len;    /* bytes */
    int coded;              /* 1 coded, 0 raw */
} lsc_info;

/* What lsc_encode wrote. */
typedef struct {
    size_t len;             /* the record's bytes */
    int coded;              /* 1 coded, 0 raw */
    int fallback;           /* nonzero: coding went wrong and the record is raw
                               (1 the plan and the bits disagreed, 2 the check
                               decode did not give the input back). The record
                               is still correct; a caller should log this. */
} lsc_result;

/* The most bytes a record of n samples takes, 24 + 2n; 0 if n is over
 * LSC_MAX_SAMPLES or the size does not fit a size_t. */
size_t lsc_encode_bound(uint32_t n);

/* The scratch lsc_encode needs for n samples at a level; 0 if n is over
 * LSC_MAX_SAMPLES, the level is not one, or the size does not fit. */
size_t lsc_encode_scratch_size(uint32_t n, int level);

/* Encode n samples into out, which holds at least lsc_encode_bound(n)
 * bytes. opt may be NULL for the defaults. scratch is lsc_encode_scratch_size
 * bytes, any alignment. On LSC_OK, res says what was written. */
int lsc_encode(const int16_t *pcm, uint32_t n, const lsc_options *opt,
               void *scratch, size_t scratch_size, uint8_t *out, size_t cap,
               lsc_result *res);

/* Check a record's header against its length, len being the whole record:
 * magic, version, format, rate, mode, and record_len, N and len agreeing.
 * It reads only the 24-byte header and checks no CRC, so a reader can learn
 * N before it allocates for the samples. */
int lsc_inspect(const uint8_t *rec, size_t len, lsc_info *info);

/* Decode a whole record into out, which holds cap samples. Checks the
 * record's CRC before decoding and the samples' CRC after; anything the
 * format does not define is an error. On an error out's contents are
 * undefined. info may be NULL. */
int lsc_decode(const uint8_t *rec, size_t len, int16_t *out, size_t cap,
               lsc_info *info);

/* ------------------------------------------------------------------ files */

#define LSC_FILE_MAGIC "LSC1"
#define LSC_FILE_HEADER_BYTES 24
#define LSC_FILE_FOOTER_BYTES 24
#define LSC_FILE_MAX_CHUNK 1048576u     /* samples in a record, at most */
#define LSC_FILE_DEFAULT_CHUNK 64000u   /* 4 s at 16 kHz: README, "Chunk length" */

/* What the samples were when they were written. Either kind reads back as
 * either: s16 as itself, f32 as k / 32768. */
enum lsc_kind {
    LSC_KIND_S16 = 0,       /* 16-bit samples */
    LSC_KIND_F32 = 1        /* f32 samples, each exactly k / 32768 for a 16-bit k */
};

/* Append len bytes to the file; return 0 when all were written. */
typedef int (*lsc_write_fn)(void *ctx, const void *buf, size_t len);
/* Read len bytes at offset; return 0 when all were read. */
typedef int (*lsc_read_fn)(void *ctx, uint64_t offset, void *buf, size_t len);

typedef struct {
    uint32_t sample_rate;   /* Hz, nonzero */
    uint32_t chunk_samples; /* samples a record; 0 for LSC_FILE_DEFAULT_CHUNK */
    uint32_t max_chunks;    /* records the table has room for */
    int kind;               /* enum lsc_kind */
    lsc_options codec;      /* level and verify; its sample_rate is ignored */
} lsc_writer_config;

typedef struct {
    uint32_t sample_rate;
    uint32_t chunk_samples;
    uint32_t chunks;
    int kind;
    uint64_t samples;
} lsc_file_info;

typedef struct lsc_writer lsc_writer;
typedef struct lsc_reader lsc_reader;

/* The memory a writer needs for cfg; 0 if cfg is not valid. */
size_t lsc_writer_size(const lsc_writer_config *cfg);

/* Start a file in mem (lsc_writer_size bytes, any alignment): writes its
 * header through write. Samples are pushed as they arrive, and finish writes
 * the last record, the table and the footer. After any error the writer
 * refuses further calls; the bytes written so far are not a valid file. */
int lsc_writer_init(lsc_writer **w, void *mem, size_t size,
                    const lsc_writer_config *cfg, lsc_write_fn write, void *ctx);
int lsc_writer_push_s16(lsc_writer *w, const int16_t *x, size_t n);
int lsc_writer_push_f32(lsc_writer *w, const float *x, size_t n);
int lsc_writer_finish(lsc_writer *w);

/* Records the writer has written raw because coding them went wrong
 * (lsc_result's fallback). Zero in every run measured; for a log. */
uint32_t lsc_writer_fallbacks(const lsc_writer *w);

/* Read a file's header and footer (not its table) and say what it holds and
 * how much memory a reader for it needs. */
int lsc_file_probe(lsc_read_fn read, void *ctx, uint64_t file_size,
                   lsc_file_info *info, size_t *reader_size);

/* Open a file in mem (lsc_file_probe's reader_size, any alignment): checks
 * the header, the footer and every entry of the table, with their CRCs. */
int lsc_reader_open(lsc_reader **r, void *mem, size_t size, lsc_read_fn read,
                    void *ctx, uint64_t file_size);
void lsc_reader_info(const lsc_reader *r, lsc_file_info *info);

/* Decode samples [first, first + n) into out, reading only the records they
 * fall in. A reader keeps the last record it decoded, so reading on from
 * where the last read stopped decodes each record once. */
int lsc_reader_read_s16(lsc_reader *r, uint64_t first, size_t n, int16_t *out);
int lsc_reader_read_f32(lsc_reader *r, uint64_t first, size_t n, float *out);

#ifdef __cplusplus
}
#endif

#endif
