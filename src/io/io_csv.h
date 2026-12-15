/* CSV and TSV records. One scan finds where a record ends from its first byte, with the quote state; a second scan of
 * the same bytes, once the whole record is in memory, gives its fields. */
#ifndef CN_IO_CSV_H
#define CN_IO_CSV_H

#include "io_internal.h"

cn_status io_csv_match(const struct base_src *marker, uint64_t off, cn_slice bytes, bool *same);

/* ASCII bytes of the options; 0 is none. escape equal to quote is the doubled quote. */
struct io_csv_dialect {
    uint8_t delimiter;
    uint8_t quote;
    uint8_t escape;
    uint8_t comment;
};

enum io_csv_found : uint8_t {
    IO_CSV_RECORD,  /* a record of *len bytes, its line end included */
    IO_CSV_COMMENT, /* a comment line of *len bytes, to skip */
    IO_CSV_MORE,    /* the record goes past the bytes given */
    IO_CSV_BAD,     /* malformed at bytes + *len, reason in *reason */
};

/* A field: its raw bytes, inside the quotes when quoted, of decoded_len bytes once unescaped. quoted tells "" from an
 * empty unquoted field. */
typedef cn_status io_csv_field_fn(void *ctx, cn_slice content, uint32_t decoded_len, bool quoted);

/* CSV options as a dialect; CN_ERR_ARGUMENT for a code point above ASCII or two roles on one byte. */
cn_status io_csv_dialect_from(const struct io_options *options, uint8_t format, struct io_csv_dialect *out,
                              struct base_error *err);

/* The record starting at bytes[0]; at_end: no byte follows these. */
uint8_t io_csv_find(const struct io_csv_dialect *dialect, const uint8_t *bytes, uint32_t n, bool at_end, uint32_t *len,
                    const char **reason);

/* The fields of a whole record found by io_csv_find, one call each; the record is never written. */
cn_status io_csv_fields(const struct io_csv_dialect *dialect, const uint8_t *bytes, uint32_t len,
                        io_csv_field_fn *field, void *ctx);

/* A quoted field's raw bytes unescaped into dst, which holds the decoded_len io_csv_fields gave. */
void io_csv_unescape(const struct io_csv_dialect *dialect, cn_slice raw, uint8_t *dst);

enum : uint32_t { IO_CSV_QUOTED_BIT = 1u << 31 };

/* One record fed in pieces, for a record longer than any buffer: its fields' content comes out unescaped, in runs. */
struct io_csv_stream {
    uint32_t decoded; /* of the open field */
    uint8_t state;
    bool started;
    bool comment;
    bool quoted;
    bool recover;
    const char *rejected;
};
typedef cn_status io_csv_piece_fn(void *ctx, cn_slice content);
typedef cn_status io_csv_end_fn(void *ctx, uint32_t decoded_len, bool quoted);

/* Takes bytes[0, *used) of the record and sets *found as io_csv_find does; IO_CSV_MORE asks for the bytes after
 * *used, which may leave a CR the next call needs again with its follower. Callback errors stop it. */
cn_status io_csv_stream_feed(const struct io_csv_dialect *dialect, struct io_csv_stream *stream, const uint8_t *bytes,
                             uint32_t n, bool at_end, io_csv_piece_fn *piece, io_csv_end_fn *end, void *ctx,
                             uint32_t *used, uint8_t *found, const char **reason);

#endif
