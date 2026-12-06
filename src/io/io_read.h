/* The format readers behind io_reader: one state in the handle and one window slab each, and the row errors and
 * rejects they share. A batch's column 0 holds each row's ordinal in its source; with the source's ordinal it is the
 * row's input sequence. */
#ifndef CN_IO_READ_H
#define CN_IO_READ_H

#include "exec.h"
#include "io_csv.h"
#include "pc.h"

struct io_read_csv {
    struct tmp_stream staged; /* a zstd source, decompressed whole */
    uint64_t src_pos;         /* next raw byte of the source */
    uint64_t src_end;         /* UINT64_MAX: up to the source's end */
    uint64_t dec_pos;         /* next byte of the decompressed source, before transcoding */
    uint64_t in_base;         /* offset of the input's first byte in the UTF-8 text */
    uint64_t record;          /* ordinal of the record at rec_off, comments not counted */
    uint64_t resume;          /* parked: in_base + rec_off */
    uint32_t in_len;
    uint32_t rec_off;
    uint32_t packed_off;
    uint32_t packed_len;
    uint32_t enc_off; /* decompressed bytes waiting for transcoding */
    uint32_t enc_len;
    uint32_t n_cols;
    uint32_t names_len;
    uint32_t sampled;
    struct io_csv_dialect dialect;
    uint8_t phase;
    uint8_t codec;
    bool bom_checked;
    bool header_left;
    bool has_names;
    bool raw_eof;
    bool dec_eof;
    bool in_eof;
    bool codec_open;
    bool window_full; /* a record fills the input: it goes through temp */
    bool restart;     /* parked inside the stage or the sample, which run again */
    bool cols_open;
    bool names_open;
    struct pc_array cols;
    struct pc_array names;
    uint8_t meta_saved[TMP_SAVED_BYTES];
};

/* A stream, or once parked its saved bytes. */
union pq_stream {
    struct tmp_stream live;
    uint8_t saved[TMP_SAVED_BYTES];
};

struct io_read_parquet {
    union pq_stream cells;  /* the decoded cells of the row group being zipped */
    union pq_stream nested; /* its nested records in document order */
    struct pc_array table;  /* one entry per leaf, then the nodes of nested columns */
    uint64_t n_groups;
    uint64_t group; /* the row group in cells, or the next to decode */
    uint64_t group_rows;
    uint64_t row;        /* next row of the group */
    uint64_t record;     /* ordinal of the group's first row */
    uint64_t nested_pos; /* the next nested record */
    uint32_t n_leaves;
    uint32_t n_nodes;
    uint64_t key_max; /* the longest sort key of a nested record */
    uint32_t n_cols;  /* a VARIANT's two leaves and a nested column's leaves make one */
    uint32_t sorts_opened;
    uint8_t phase;
    bool has_nested;
    bool parked;
    bool table_open;
    uint8_t meta_saved[TMP_SAVED_BYTES]; /* per row group its rows and column chunks */
};

struct io_reader_state {
    struct exec_ctx *ctx;
    const struct io_options *options;
    struct io_source *src;
    struct io_range range; /* end UINT64_MAX: the whole source */
    struct io_counts counts;
    mem_slab window;
    uint64_t batch_no;
    uint8_t format;
    union {
        struct io_read_csv csv;
        struct io_read_parquet parquet;
    } u;
};
static_assert(sizeof(struct io_reader_state) <= IO_HANDLE_BYTES);

/* An error of one row: "<source>:<row>:<column>: <reason> at byte <offset>: "<sample>"", position the offset. row and
 * column count from 1; column 0 leaves it out. */
cn_status io_row_error(struct io_reader_state *reader, cn_status code, uint64_t row, uint32_t column, uint64_t offset,
                       const char *reason, cn_slice sample);
/* A row that fails under IO_ON_ERROR_SKIP: to the reject sink as one CSV record (source, row, offset, reason, bytes),
 * counted; CN_ERR_IMPORT_LIMIT once the count passes reject_limit. Under IO_ON_ERROR_STOP, the row's error. */
cn_status io_row_reject(struct io_reader_state *reader, cn_status code, uint64_t row, uint32_t column, uint64_t offset,
                        const char *reason, cn_slice raw);

/* An error of the source as a whole: "source #<n>: <reason> at byte <offset>", position the offset. */
cn_status io_source_error(struct io_reader_state *reader, cn_status code, uint64_t offset, const char *reason);

/* A stream tmp_stream_save wrote, its extents back to temp; the bytes zeroed. Safe on zeroed bytes. */
void io_drop_saved(struct run_ctx *ctx, uint8_t saved[TMP_SAVED_BYTES]);

typedef cn_status io_piece_fn(void *ctx, cn_slice piece);
typedef cn_status io_pieces_fn(void *ctx, io_piece_fn *piece, void *piece_ctx);
/* A value too long to be inline into column col through a val_builder: pieces give a string's or bytes' content, or
 * a list's or map's items without its head. A large result is a temp large value the batch takes a reference to. */
cn_status io_set_long(struct io_reader_state *reader, struct exec_batch *batch, uint32_t col, uint8_t tag,
                      io_pieces_fn *pieces, void *ctx);
/* io_row_reject for a row whose bytes come in pieces; sample is the start of them, for the error. */
cn_status io_row_reject_pieces(struct io_reader_state *reader, cn_status code, uint64_t row, uint32_t column,
                               uint64_t offset, const char *reason, io_pieces_fn *raw, void *raw_ctx, cn_slice sample);

cn_status io_csv_open(struct io_reader_state *reader);
cn_status io_csv_next(struct io_reader_state *reader, struct exec_batch *out);
cn_status io_csv_schema(struct io_reader_state *reader, struct io_schema *out);
void io_csv_close(struct io_reader_state *reader);
/* Everything but the handle to temp, the window being given back after; unpark has the window again. */
cn_status io_csv_park(struct io_reader_state *reader);
cn_status io_csv_unpark(struct io_reader_state *reader);

/* code_point as UTF-8 into dst, 1 to 4 bytes; their count. */
uint32_t io_utf8_put(uint32_t code_point, uint8_t *dst);

/* N-Triples and N-Quads go through the CSV reader, each line a record of one field. A statement's columns after the
 * sequence are s, p, o, the object's datatype IRI and language tag (lower-cased), and g: an IRI is an IRI value, a
 * blank node its label as bytes, a literal its lexical form as a string, null where there is no such term. */
enum : uint32_t { IO_NT_COLS = 6, IO_NT_SCRATCH = FMT_INLINE_VALUE_MAX + 8 };
enum io_nt_kind : uint8_t { IO_NT_NONE, IO_NT_IRI, IO_NT_BLANK, IO_NT_LITERAL, IO_NT_LANG };

/* A line without its end, in memory or at off in a temp stream. */
struct io_nt_line {
    const uint8_t *mem;
    struct tmp_stream *stream;
    uint64_t off;
    uint64_t len;
    uint64_t buf_pos;
    uint32_t buf_len;
    cn_status status;
    uint8_t buf[256];
};

struct io_nt_term {
    uint64_t begin; /* the raw content: inside <> or quotes, after _: or @ */
    uint64_t end;
    uint64_t decoded; /* its length once unescaped */
    uint8_t kind;
};

struct io_nt_statement {
    struct io_nt_term terms[IO_NT_COLS];
    bool empty; /* a blank or comment line */
};

/* The statement on line. A line that is not one is CN_ERR_IMPORT_CORRUPT, RDF 1.2 syntax CN_ERR_UNSUPPORTED, both
 * with *column (1 to IO_NT_COLS, 0 for the line) and *reason; read errors pass through. */
cn_status io_nt_parse(struct io_nt_line *line, bool quads, struct io_nt_statement *out, uint32_t *column,
                      const char **reason);
/* The statement's terms into columns 1 to IO_NT_COLS of the row being built; scratch holds IO_NT_SCRATCH bytes. */
cn_status io_nt_set(struct io_reader_state *reader, struct exec_batch *batch, struct io_nt_line *line,
                    const struct io_nt_statement *statement, uint8_t *scratch);

cn_status io_parquet_open(struct io_reader_state *reader);
cn_status io_parquet_next(struct io_reader_state *reader, struct exec_batch *out);
cn_status io_parquet_schema(struct io_reader_state *reader, struct io_schema *out);
void io_parquet_close(struct io_reader_state *reader);
cn_status io_parquet_park(struct io_reader_state *reader);
cn_status io_parquet_unpark(struct io_reader_state *reader);

#endif
