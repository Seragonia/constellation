/* The format readers behind io_reader: each has one state in the handle and one window slab, and they share the row
 * errors and rejects. Column 0 of a batch holds each row's ordinal in its source; together with the source's ordinal,
 * it is the row's input sequence. */
#ifndef CN_IO_READ_H
#define CN_IO_READ_H

#include "exec.h"
#include "io_csv.h"
#include "pc.h"

struct io_read_csv {
    struct tmp_stream staged; /* a zstd source, decompressed whole, or a document converted */
    uint64_t src_pos;         /* next raw byte of the source */
    uint64_t dec_pos;         /* next byte of the decompressed source, before transcoding */
    uint64_t in_base;         /* offset of the input's first byte in the UTF-8 text */
    uint64_t record;          /* ordinal of the record at rec_off, comments not counted */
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
    uint8_t encoding; /* the option's, or the UTF-16 a byte order mark names */
    bool bom_checked;
    bool header_left;
    bool has_names;
    bool raw_eof;
    bool dec_eof;
    bool in_eof;
    bool codec_open;
    bool window_full; /* a record fills the input: it goes through temp */
    bool cols_open;
    bool names_open;
    bool doc_staged; /* a JSON, GraphML, RDF/XML or JSON-LD document, staged whole as JSON Lines or N-Quads */
    struct pc_array cols;
    struct pc_array names;
};

struct io_read_parquet {
    struct tmp_stream cells; /* the decoded cells of the row group being zipped */
    mem_slab ahead;          /* each leaf's next cells, in a share of the slab */
    uint32_t ahead_share;    /* bytes per leaf; 0 reads the stream directly */
    bool ahead_open;
    struct tmp_stream nested; /* its nested records in document order */
    struct pc_array table;    /* one entry per leaf, then the nodes of nested columns */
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
    bool table_open;
    uint8_t meta_saved[TMP_SAVED_BYTES]; /* per row group its rows and column chunks */
};

/* The arrow reader: pos is next record; buffer contains buf_len bytes of buf_off. An Arrow IPC source is read via its
 * arrow_c byte form, into stream at open. */
struct io_read_arrow {
    uint64_t pos;
    uint64_t record;
    uint64_t buf_off;
    uint32_t buf_len;
    uint32_t n_cols;
    bool ended;
    bool converted;   /* the source is the converted stream, read through over */
    bool stream_open; /* stream holds the converted bytes until close */
    struct tmp_stream stream;
    struct io_source over;
};

struct io_reader_state {
    struct exec_ctx *ctx;
    const struct io_options *options;
    struct io_source *src;
    struct io_counts counts;
    mem_slab window;
    uint64_t batch_no;
    uint8_t format;
    union {
        struct io_read_csv csv;
        struct io_read_parquet parquet;
        struct io_read_arrow arrow;
    } u;
};
static_assert(sizeof(struct io_reader_state) <= IO_HANDLE_BYTES);

/* sample escaped: printable ASCII as-is, '"' and '\' escaped, others as \xHH; cut at max bytes and closed by a NUL. */
uint32_t io_escape_sample(cn_slice sample, char *out, uint32_t max);
/* An error of one row: "<source>:<row>:<column>: <reason> at byte <offset>: "<sample>"", with the offset as its
 * position. row and column count from 1; a column of 0 is left out. */
cn_status io_row_error(struct io_reader_state *reader, cn_status code, uint64_t row, uint32_t column, uint64_t offset,
                       const char *reason, cn_slice sample);
/* A row that fails under IO_ON_ERROR_SKIP goes to the reject sink as one CSV record (source, row, offset, reason,
 * bytes) and is counted; CN_ERR_IMPORT_LIMIT once the count passes reject_limit. Under IO_ON_ERROR_STOP, gives the
 * row's error. */
cn_status io_row_reject(struct io_reader_state *reader, cn_status code, uint64_t row, uint32_t column, uint64_t offset,
                        const char *reason, cn_slice raw);

/* An error of the source as a whole: "source #<n>: <reason> at byte <offset>", with the offset as its position. */
cn_status io_source_error(struct io_reader_state *reader, cn_status code, uint64_t offset, const char *reason);

/* Gives the extents of a stream that tmp_stream_save wrote back to temp, and zeroes the bytes. Safe on zeroed bytes. */
void io_drop_saved(struct run_ctx *ctx, uint8_t saved[TMP_SAVED_BYTES]);

typedef cn_status io_piece_fn(void *ctx, cn_slice piece);
typedef cn_status io_pieces_fn(void *ctx, io_piece_fn *piece, void *piece_ctx);
/* Puts a value too long to be inline into column col through a val_builder; pieces gives the content of a string or
 * bytes, or the items of a list or map without its head. A large result is a temp large value to which the batch takes
 * a reference. */
cn_status io_set_long(struct io_reader_state *reader, struct exec_batch *batch, uint32_t col, uint8_t tag,
                      io_pieces_fn *pieces, void *ctx);
/* Puts a value into column col; the batch takes a reference to a temp large value (FMT_TAG_LOB_REF), which is dropped
 * on a failure. */
cn_status io_set_value(struct io_reader_state *reader, struct exec_batch *batch, uint32_t col, const val_ref *value);
/* io_row_reject for a row whose bytes come in pieces; sample is the start of them, for the error. */
cn_status io_row_reject_pieces(struct io_reader_state *reader, cn_status code, uint64_t row, uint32_t column,
                               uint64_t offset, const char *reason, io_pieces_fn *raw, void *raw_ctx, cn_slice sample);

cn_status io_csv_open(struct io_reader_state *reader);
cn_status io_csv_next(struct io_reader_state *reader, struct exec_batch *out);
cn_status io_csv_schema(struct io_reader_state *reader, struct io_schema *out);
cn_status io_csv_park(struct io_reader_state *reader);
cn_status io_csv_unpark(struct io_reader_state *reader);
void io_csv_close(struct io_reader_state *reader);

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

/* The statement on line. A line that is not a statement gives CN_ERR_IMPORT_CORRUPT, and RDF 1.2 syntax gives
 * CN_ERR_UNSUPPORTED_RDF12, both with *column (1 to IO_NT_COLS, 0 for the line) and *reason; read errors pass
 * through. */
cn_status io_nt_parse(struct io_nt_line *line, bool quads, struct io_nt_statement *out, uint32_t *column,
                      const char **reason);
/* Puts the statement's terms into columns 1 to IO_NT_COLS of the row being built; scratch holds IO_NT_SCRATCH bytes. */
cn_status io_nt_set(struct io_reader_state *reader, struct exec_batch *batch, struct io_nt_line *line,
                    const struct io_nt_statement *statement, uint8_t *scratch);

/* The term lexer that N-Triples and Turtle share. A lexer that fails sets reason and returns CN_ERR_IMPORT_CORRUPT, or
 * CN_ERR_UNSUPPORTED_RDF12 for RDF 1.2 syntax. */
struct io_nt_cursor {
    struct io_nt_line *line;
    uint64_t pos;
    const char *reason;
    uint32_t column;
};
int io_nt_at(struct io_nt_line *line, uint64_t pos);
bool io_nt_char(struct io_nt_line *line, uint64_t pos, uint32_t *cp, uint32_t *len);
/* A term's next character; an escape that its kind allows is decoded. */
bool io_nt_unit(struct io_nt_line *line, uint8_t kind, uint64_t pos, uint32_t *cp, uint32_t *len);
/* The IRI from the '<' at cur->pos; *absolute is set when it has a scheme. */
cn_status io_nt_iri(struct io_nt_cursor *cur, struct io_nt_term *term, bool *absolute);
/* Blank node label from "_:" at cur->pos. */
cn_status io_nt_blank(struct io_nt_cursor *cur, struct io_nt_term *term);
/* Language tag from '@' at cur->pos. */
cn_status io_nt_lang(struct io_nt_cursor *cur, struct io_nt_term *lang);
cn_status io_nt_decode(struct io_nt_line *line, const struct io_nt_term *term, uint8_t *buf, uint32_t cap,
                       io_piece_fn *piece, void *ctx);
static inline uint32_t io_utf8_len(uint32_t c)
{
    return c < 0x80 ? 1 : c < 0x800 ? 2 : c < 0x10000 ? 3 : 4;
}
/* PN_CHARS_U and PN_CHARS; the same ranges as XML 1.0's NameStartChar without ':', and NameChar without ':' and
 * '.'. */
static inline bool io_pn_u(uint32_t c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' || (c >= 0xC0 && c <= 0xD6) ||
           (c >= 0xD8 && c <= 0xF6) || (c >= 0xF8 && c <= 0x2FF) || (c >= 0x370 && c <= 0x37D) ||
           (c >= 0x37F && c <= 0x1FFF) || (c >= 0x200C && c <= 0x200D) || (c >= 0x2070 && c <= 0x218F) ||
           (c >= 0x2C00 && c <= 0x2FEF) || (c >= 0x3001 && c <= 0xD7FF) || (c >= 0xF900 && c <= 0xFDCF) ||
           (c >= 0xFDF0 && c <= 0xFFFD) || (c >= 0x10000 && c <= 0xEFFFF);
}
static inline bool io_pn_chars(uint32_t c)
{
    return io_pn_u(c) || c == '-' || (c >= '0' && c <= '9') || c == 0xB7 || (c >= 0x300 && c <= 0x36F) ||
           (c >= 0x203F && c <= 0x2040);
}

/* Turtle and TriG also go through the CSV reader, where a record is a statement: a directive, triples up to their '.',
 * the opening of a TriG graph up to its '{', or its '}' with the triples before it. The columns are those of N-Quads;
 * the sequence of a row is its triple's ordinal in the source. */
struct io_ttl_scan {
    uint32_t depth; /* of '[' and '(' */
    uint8_t state;
    uint8_t quotes; /* closing quotes seen in a long string */
    uint8_t quote;
    bool escape;
    bool content; /* more than spaces and comments */
    bool word_start;
};
/* Scans bytes[0, n) of a record from where scan stands. Returns IO_CSV_RECORD with the record's last bytes in *used,
 * IO_CSV_COMMENT for a tail of spaces and comments, or IO_CSV_MORE with the bytes taken in *used, which may stop short
 * of n so that the next call sees a byte again with what follows it. */
uint8_t io_ttl_feed(struct io_ttl_scan *scan, const uint8_t *bytes, uint32_t n, bool at_end, uint32_t *used);

/* The state of the reader in the Turtle and TriG window area in the columns. The prefix table is
 * the names area. The work array (the column table for the CSV) contains the TriG graph label, then the parse of the
 * record. */
enum : uint32_t { IO_TTL_CUT_BYTES = 192 };
struct io_ttl_state {
    uint64_t triples;  /* in the records before this one */
    uint64_t skip;     /* this record's triples already in a batch */
    uint64_t line;     /* where the record starts, from 1 */
    uint64_t base_off; /* the base IRI in the names area */
    uint64_t base_len;
    uint64_t graph_len;
    uint64_t held_start; /* a record past the input area that a full batch cut, kept in temp */
    uint64_t held_lines;
    uint8_t held[TMP_SAVED_BYTES];
    uint8_t cut[IO_TTL_CUT_BYTES]; /* where a full batch cut the record's parse */
    uint8_t graph_tag;             /* FMT_TAG_NULL: the default graph */
    bool has_base;
    bool checked; /* the record was checked whole and its directives applied */
    bool in_block;
    bool is_held;
    bool has_cut;
};
struct io_ttl_state *io_csv_ttl(struct io_reader_state *reader);
struct pc_array *io_csv_work(struct io_reader_state *reader);
uint8_t *io_csv_scratch(struct io_reader_state *reader);
cn_status io_csv_names_add(struct io_reader_state *reader, const uint8_t *bytes, uint32_t len);
cn_status io_csv_names_read(struct io_reader_state *reader, uint64_t off, uint32_t len, uint8_t *dst);
uint64_t io_csv_names_len(const struct io_reader_state *reader);

/* JSON Lines on the framing and columns of the CSV reader (io_read_jsonl.c). A column's name is its span of the
 * names. */
struct io_jsonl;
struct io_jsonl *io_csv_jsonl(struct io_reader_state *reader);
uint32_t io_csv_n_cols(const struct io_reader_state *reader);
cn_status io_csv_col_tag(struct io_reader_state *reader, uint32_t col, uint8_t *tag);
cn_status io_csv_col_span(struct io_reader_state *reader, uint32_t col, uint64_t *begin, uint32_t *len);
/* Adds a column of any type, named by the names added since the last column. */
cn_status io_csv_col_push(struct io_reader_state *reader);
/* The reason why a value does not fit a column of type tag. */
const char *io_type_reason(uint8_t tag);

/* The window's JSON work area, open for one call of io_csv_next; the name index is rebuilt from the columns. */
cn_status io_jsonl_open(struct io_reader_state *reader);
void io_jsonl_close(struct io_reader_state *reader);
/* The keys of an object line that are not columns yet become columns, in order; *sampled is set when the line is an
 * object. Other lines are left to the rows pass. A name that is too long gives CN_ERR_IMPORT_LIMIT with *reason, and
 * *at its byte. */
cn_status io_jsonl_sample(struct io_reader_state *reader, struct io_nt_line *line, bool *sampled, uint64_t *at,
                          const char **reason);
/* Checks the whole line. CN_ERR_IMPORT_CORRUPT with *reason, *column (from 1, 0 for the line) and *at (its byte) for a
 * line that is not one object of known keys whose values fit their columns; *empty is set for a blank line. */
cn_status io_jsonl_check(struct io_reader_state *reader, struct io_nt_line *line, uint32_t *column, uint64_t *at,
                         const char **reason, bool *empty);
/* Puts the cells of the checked line into the row begun in out. */
cn_status io_jsonl_set(struct io_reader_state *reader, struct exec_batch *out, struct io_nt_line *line);

cn_status io_ttl_open(struct io_reader_state *reader);
/* The record on line, which starts at start in the text: puts its triples into out after the skipped ones; CN_PENDING
 * when out fills. A record that is not well formed gives CN_ERR_IMPORT_CORRUPT, and RDF 1.2 syntax gives
 * CN_ERR_UNSUPPORTED_RDF12, with the record's line in *row and with *reason; read errors pass through. */
cn_status io_ttl_record(struct io_reader_state *reader, struct exec_batch *out, struct io_nt_line *line, uint64_t start,
                        uint64_t *row, const char **reason);

cn_status io_parquet_open(struct io_reader_state *reader);
cn_status io_parquet_next(struct io_reader_state *reader, struct exec_batch *out);
cn_status io_parquet_schema(struct io_reader_state *reader, struct io_schema *out);
void io_parquet_close(struct io_reader_state *reader);

cn_status io_arrow_open(struct io_reader_state *reader);
cn_status io_arrow_next(struct io_reader_state *reader, struct exec_batch *out);
cn_status io_arrow_schema(struct io_reader_state *reader, struct io_schema *out);
void io_arrow_close(struct io_reader_state *reader);

#endif
