/* The CSV, TSV and edge-list reader: a prelude from the source's start for the header and the sampled types, then the
 * rows of its range, each checked whole before the row is published. */
#include "io_conv.h"
#include "io_json.h"
#include "io_read.h"

#include <math.h>
#include <stdio.h>

cn_status io_conv_base(const struct base_src *src, struct tmp_stream *pool)
{
    uint8_t buf[1024];
    for (uint64_t off = 0; off < src->len;) {
        uint32_t got = 0;
        CN_TRY(src->read_at(src, off, buf, sizeof buf, &got));
        if (got == 0) return CN_ERR_INTERNAL;
        CN_TRY(tmp_stream_append(pool, (cn_slice){buf, got}));
        off += got;
    }
    return CN_OK;
}

/* The window slab: the codec, column types and batch layout, header names, one unescaped value, compressed input,
 * decompressed input before transcoding, JSON Lines work, then the UTF-8 input. */
enum : uint32_t {
    CSV_COLS_MAX = EXEC_SCHEMA_COLS_MAX - 1, /* column 0 is the input sequence */
    WIN_CODEC = 0,
    WIN_TAGS = WIN_CODEC + IO_HANDLE_BYTES,
    WIN_NAME_END = WIN_TAGS + EXEC_COLS_MAX,
    WIN_DEFS = WIN_NAME_END + EXEC_COLS_MAX * 4,
    WIN_SCRATCH = WIN_DEFS + EXEC_COLS_MAX * 4,
    SCRATCH_BYTES = 1024,
    WIN_NAMES = WIN_SCRATCH + SCRATCH_BYTES,
    NAMES_BYTES = 8192,
    WIN_PACKED = WIN_NAMES + NAMES_BYTES,
    PACKED_BYTES = 8192,
    WIN_ENCODED = WIN_PACKED + PACKED_BYTES,
    ENCODED_BYTES = 4096,
    WIN_JSON = WIN_ENCODED + ENCODED_BYTES,
    JSON_BYTES = 1536,
    WIN_INPUT = WIN_JSON + JSON_BYTES,
    INPUT_BYTES = MEM_SLAB_BYTES - WIN_INPUT,
    META_BYTES = WIN_DEFS - WIN_TAGS,
};
static_assert(sizeof(struct io_codec) <= WIN_TAGS - WIN_CODEC && IO_JSON_SCRATCH <= SCRATCH_BYTES);
static_assert(sizeof(struct io_jsonl) <= JSON_BYTES && WIN_JSON % 8 == 0);

enum csv_phase : uint8_t { CSV_STAGE, CSV_SAMPLE, CSV_ROWS, CSV_END };
enum : uint8_t { TAG_SAMPLED = 0x80 }; /* a column whose type sampling decides */
enum : uint8_t { CSV_LONG = 0x10 };    /* stage the record for streaming or quote recovery */

static struct io_read_csv *csv_of(struct io_reader_state *reader)
{
    return &reader->u.csv;
}

static uint8_t *window_at(struct io_reader_state *reader, uint32_t offset)
{
    return (uint8_t *)reader->window.ptr + offset;
}

static bool is_ttl(const struct io_reader_state *reader)
{
    return reader->format == IO_FMT_TURTLE || reader->format == IO_FMT_TRIG;
}

/* A document read whole and staged as the text format it converts to: N-Quads, or JSON Lines. */
static bool is_doc(const struct io_reader_state *reader)
{
    return reader->format == IO_FMT_JSON || reader->format == IO_FMT_GRAPHML || reader->format == IO_FMT_RDFXML ||
           reader->format == IO_FMT_JSONLD;
}

/* N-Quads, or an RDF document read as the N-Quads it is staged into. */
static bool is_nquads(const struct io_reader_state *reader)
{
    return reader->format == IO_FMT_NQUADS || reader->format == IO_FMT_RDFXML || reader->format == IO_FMT_JSONLD;
}

static bool is_rdf(const struct io_reader_state *reader)
{
    return reader->format == IO_FMT_NTRIPLES || is_nquads(reader) || is_ttl(reader);
}

/* JSON Lines, or a JSON or GraphML document read as the JSON Lines it is staged into. */
static bool is_jsonl(const struct io_reader_state *reader)
{
    return reader->format == IO_FMT_JSONL || reader->format == IO_FMT_JSON || reader->format == IO_FMT_GRAPHML;
}

/* The text is read from the staged stream: a zstd source decompressed, or a document converted. */
static bool from_staged(const struct io_reader_state *reader)
{
    return reader->u.csv.codec == IO_CODEC_ZSTD || reader->u.csv.doc_staged;
}

/* The row number of the record at ordinal record, the same in the messages, the reject records and the batch's sequence:
 * the first data row is 1; a header record, when there is one, is row 0 and counts in no data row. An N-Triples or JSON
 * Lines row is its line. */
static uint64_t row_of(const struct io_reader_state *reader, uint64_t record)
{
    return reader->options->header && !is_rdf(reader) && !is_jsonl(reader) ? record : record + 1;
}

static struct io_codec *codec_of(struct io_reader_state *reader)
{
    return (struct io_codec *)window_at(reader, WIN_CODEC);
}

struct csv_col {
    uint32_t name_end;
    uint8_t tag;
};

static uint8_t *tags_of(struct io_reader_state *reader)
{
    return window_at(reader, WIN_TAGS);
}

static uint32_t *name_ends(struct io_reader_state *reader)
{
    return (uint32_t *)window_at(reader, WIN_NAME_END);
}

/* Columns past the window's EXEC_COLS_MAX are paged, their table opened by the first one set. */
static cn_status col_get(struct io_reader_state *reader, uint32_t col, struct csv_col *entry)
{
    struct io_read_csv *csv = csv_of(reader);
    if (col < EXEC_COLS_MAX) {
        *entry = (struct csv_col){.name_end = name_ends(reader)[col], .tag = tags_of(reader)[col]};
        return CN_OK;
    }
    *entry = (struct csv_col){0};
    return csv->cols_open ? pc_array_get(&csv->cols, col - EXEC_COLS_MAX, entry) : CN_OK;
}

static cn_status col_set(struct io_reader_state *reader, uint32_t col, const struct csv_col *entry)
{
    struct io_read_csv *csv = csv_of(reader);
    if (col < EXEC_COLS_MAX) {
        name_ends(reader)[col] = entry->name_end;
        tags_of(reader)[col] = entry->tag;
        return CN_OK;
    }
    if (!csv->cols_open) {
        CN_TRY(pc_array_open(&csv->cols, &reader->ctx->run, sizeof(struct csv_col), 0));
        csv->cols_open = true;
    }
    return pc_array_set(&csv->cols, col - EXEC_COLS_MAX, entry);
}

static cn_status tag_get(struct io_reader_state *reader, uint32_t col, uint8_t *tag)
{
    struct csv_col entry;
    CN_TRY(col_get(reader, col, &entry));
    *tag = entry.tag;
    return CN_OK;
}

static cn_status tag_set(struct io_reader_state *reader, uint32_t col, uint8_t tag)
{
    struct csv_col entry;
    CN_TRY(col_get(reader, col, &entry));
    entry.tag = tag;
    return col_set(reader, col, &entry);
}

static void meta_close(struct io_reader_state *reader)
{
    struct io_read_csv *csv = csv_of(reader);
    pc_array_close(&csv->cols);
    pc_array_close(&csv->names);
    csv->cols_open = false;
    csv->names_open = false;
}

static cn_status names_page(struct io_reader_state *reader)
{
    struct io_read_csv *csv = csv_of(reader);
    CN_TRY(pc_array_open(&csv->names, &reader->ctx->run, sizeof(uint8_t), 0));
    csv->names_open = true;
    return pc_array_write_run(&csv->names, 0, csv->names_len, window_at(reader, WIN_NAMES));
}

/* Turtle's state sits in the column area past its six columns, so a park keeps it with the column types. */
enum : uint32_t { WIN_TTL = WIN_NAME_END + 64 };
static_assert(WIN_TTL + sizeof(struct io_ttl_state) <= WIN_DEFS && WIN_TTL % 8 == 0);

struct io_ttl_state *io_csv_ttl(struct io_reader_state *reader)
{
    return (struct io_ttl_state *)window_at(reader, WIN_TTL);
}

struct pc_array *io_csv_work(struct io_reader_state *reader)
{
    return &csv_of(reader)->cols;
}

uint8_t *io_csv_scratch(struct io_reader_state *reader)
{
    return window_at(reader, WIN_SCRATCH);
}

uint64_t io_csv_names_len(const struct io_reader_state *reader)
{
    return reader->u.csv.names_len;
}

cn_status io_csv_names_add(struct io_reader_state *reader, const uint8_t *bytes, uint32_t len)
{
    struct io_read_csv *csv = csv_of(reader);
    if (len > UINT32_MAX - csv->names_len)
        return base_error_set(reader->ctx->run.error, CN_ERR_IMPORT_LIMIT, 0, "prefixes of 4 GB or more");
    if (!csv->names_open && csv->names_len + len > NAMES_BYTES) CN_TRY(names_page(reader));
    if (csv->names_open)
        CN_TRY(pc_array_write_run(&csv->names, csv->names_len, len, bytes));
    else if (len > 0)
        memcpy(window_at(reader, WIN_NAMES) + csv->names_len, bytes, len);
    csv->names_len += len;
    return CN_OK;
}

cn_status io_csv_names_read(struct io_reader_state *reader, uint64_t off, uint32_t len, uint8_t *dst)
{
    struct io_read_csv *csv = csv_of(reader);
    if (csv->names_open) return len == 0 ? CN_OK : pc_array_read_run(&csv->names, off, len, dst);
    memcpy(dst, window_at(reader, WIN_NAMES) + off, len);
    return CN_OK;
}

struct io_jsonl *io_csv_jsonl(struct io_reader_state *reader)
{
    return (struct io_jsonl *)window_at(reader, WIN_JSON);
}

uint32_t io_csv_n_cols(const struct io_reader_state *reader)
{
    return reader->u.csv.n_cols;
}

cn_status io_csv_col_tag(struct io_reader_state *reader, uint32_t col, uint8_t *tag)
{
    return tag_get(reader, col, tag);
}

cn_status io_csv_col_span(struct io_reader_state *reader, uint32_t col, uint64_t *begin, uint32_t *len)
{
    struct csv_col entry = {0};
    struct csv_col previous = {0};
    CN_TRY(col_get(reader, col, &entry));
    if (col > 0) CN_TRY(col_get(reader, col - 1, &previous));
    *begin = previous.name_end;
    *len = entry.name_end - previous.name_end;
    return CN_OK;
}

cn_status io_csv_col_push(struct io_reader_state *reader)
{
    struct io_read_csv *csv = csv_of(reader);
    const struct csv_col entry = {.name_end = csv->names_len};
    CN_TRY(col_set(reader, csv->n_cols, &entry));
    csv->n_cols++;
    csv->has_names = true;
    return CN_OK;
}

static uint64_t newlines(const uint8_t *bytes, uint32_t len)
{
    uint64_t n = 0;
    for (uint32_t i = 0; i < len; i++) n += bytes[i] == '\n';
    return n;
}

static cn_status tags_fill(struct io_reader_state *reader, uint32_t n, uint8_t tag)
{
    for (uint32_t i = 0; i < n; i++) CN_TRY(tag_set(reader, i, tag));
    return CN_OK;
}

static cn_status raw_read(struct io_reader_state *reader, uint8_t *dst, uint32_t cap, uint32_t *n)
{
    struct io_read_csv *csv = csv_of(reader);
    struct io_source *src = reader->src;
    cn_status status =
        src->read_at != nullptr ? src->read_at(src->ctx, csv->src_pos, dst, cap, n) : src->read(src->ctx, dst, cap, n);
    // No byte for a non-empty request is the end too, so a source that never says CN_EOF cannot spin the reader.
    if (status == CN_EOF || (status == CN_OK && *n == 0 && cap > 0)) {
        csv->raw_eof = true;
        *n = 0;
        return CN_OK;
    }
    CN_TRY(status);
    csv->src_pos += *n;
    reader->counts.bytes_read += *n;
    return CN_OK;
}

static cn_status raw_refill(struct io_reader_state *reader)
{
    struct io_read_csv *csv = csv_of(reader);
    if (csv->packed_len > 0 || csv->raw_eof) return CN_OK;
    csv->packed_off = 0;
    return raw_read(reader, window_at(reader, WIN_PACKED), PACKED_BYTES, &csv->packed_len);
}

/* Starts reading at decompressed offset begin, record ordinal record: a sample pass from 0, or the rows. */
static cn_status start_pass(struct io_reader_state *reader, uint64_t begin, uint64_t record)
{
    struct io_read_csv *csv = csv_of(reader);
    csv->src_pos = csv->dec_pos = csv->in_base = begin;
    // The sample always reads past the range, so every range of a file samples the same rows.
    csv->src_end = csv->phase == CSV_ROWS ? reader->range.end : UINT64_MAX;
    csv->record = record;
    csv->in_len = csv->rec_off = csv->packed_off = csv->packed_len = csv->enc_off = csv->enc_len = 0;
    csv->raw_eof = csv->dec_eof = csv->in_eof = csv->window_full = false;
    csv->bom_checked = begin != 0;
    csv->header_left = begin == 0 && reader->options->header && !is_rdf(reader) && !is_jsonl(reader);
    if (csv->codec != IO_CODEC_GZIP) return CN_OK;
    if (csv->codec_open) io_codec_close(codec_of(reader));
    csv->codec_open = false;
    if (csv->doc_staged) return CN_OK;
    CN_TRY(io_codec_open(codec_of(reader), &reader->ctx->run, IO_CODEC_GZIP, true, UINT64_MAX));
    csv->codec_open = true;
    return CN_OK;
}

/* A zstd source decompressed whole into temp, so the sample and the rows read it again without the codec. */
static cn_status stage(struct io_reader_state *reader)
{
    struct io_read_csv *csv = csv_of(reader);
    if (!csv->codec_open) {
        CN_TRY(io_codec_open_kept(codec_of(reader), &reader->ctx->run, IO_CODEC_ZSTD, UINT64_MAX));
        csv->codec_open = true;
    }
    for (bool done = false; !done;) {
        CN_TRY(raw_refill(reader));
        uint32_t used = 0;
        uint32_t produced = 0;
        cn_slice input = {window_at(reader, WIN_PACKED) + csv->packed_off, csv->packed_len};
        CN_TRY(io_codec_run(codec_of(reader), input, csv->raw_eof, window_at(reader, WIN_SCRATCH), 1024, &used,
                            &produced, &done));
        csv->packed_off += used;
        csv->packed_len -= used;
    }
    CN_TRY(io_codec_kept(codec_of(reader), &csv->staged));
    io_codec_close(codec_of(reader));
    csv->codec_open = false;
    return CN_OK;
}

/* The JSON document's conversion to JSON Lines: an array's elements, one per line, or the one object. */
struct json_doc {
    uint64_t depth;
    uint8_t top; /* 0 before the value, '[' or '{' */
    bool in_string;
    bool escape;
    bool element; /* the array element being written has a byte */
    bool comma;   /* the last byte at the array's own level was a comma */
    bool done;
};

/* One byte of the document: what goes to the lines into out, n bytes; a reason for a document that is not one value. */
static const char *json_doc_byte(struct json_doc *doc, uint8_t c, uint8_t *out, uint32_t *n)
{
    const bool ws = c == ' ' || c == '\t' || c == '\n' || c == '\r';
    // A line end inside a string stays a control character the line's check refuses, without ending the line.
    const uint8_t keep = c == '\n' || c == '\r' ? (doc->in_string ? 0x01 : ' ') : c;
    *n = 0;
    if (doc->done) return ws ? nullptr : "text after the JSON document";
    if (doc->in_string) {
        out[(*n)++] = keep;
        doc->in_string = doc->escape || c != '"';
        doc->escape = !doc->escape && c == '\\';
        return nullptr;
    }
    if (doc->top == 0) {
        if (ws) return nullptr;
        if (c != '[' && c != '{') return "a JSON document is an array or an object";
        doc->top = c;
        doc->depth = 1;
        if (c == '{') out[(*n)++] = c;
        return nullptr;
    }
    if (doc->top == '[' && doc->depth == 1) {
        if (ws) return nullptr;
        if (c == ',' || c == ']') {
            if (!doc->element && (c == ',' || doc->comma)) return "a value expected in the array";
            if (doc->element) out[(*n)++] = '\n';
            doc->element = false;
            doc->comma = c == ',';
            doc->done = c == ']';
            return nullptr;
        }
        doc->element = true;
    }
    out[(*n)++] = keep;
    doc->in_string = c == '"';
    if (c == '[' || c == '{') doc->depth++;
    // A close at the array's own level is the element's: its line's check refuses it.
    if ((c == ']' || c == '}') && (doc->depth > 1 || doc->top == '{')) doc->depth--;
    if (doc->top == '{' && doc->depth == 0) {
        out[(*n)++] = '\n';
        doc->done = true;
    }
    return nullptr;
}

static cn_status pull(struct io_reader_state *reader);

/* A document's bytes as the input gives them, for a converter. */
static cn_status stage_read(void *ctx, uint8_t *dst, uint32_t cap, uint32_t *got)
{
    struct io_reader_state *reader = ctx;
    struct io_read_csv *csv = csv_of(reader);
    *got = 0;
    while (csv->rec_off == csv->in_len) {
        if (csv->in_eof) return CN_OK;
        CN_TRY(pull(reader));
    }
    const uint32_t n = cap < csv->in_len - csv->rec_off ? cap : csv->in_len - csv->rec_off;
    memcpy(dst, window_at(reader, WIN_INPUT) + csv->rec_off, n);
    csv->rec_off += n;
    *got = n;
    return CN_OK;
}

/* The JSON document as JSON Lines, out through the scratch area. */
static cn_status json_convert(struct io_reader_state *reader, struct io_conv_in *in, struct tmp_stream *lines,
                              struct io_conv_error *err)
{
    struct json_doc doc = {0};
    uint8_t *out = window_at(reader, WIN_SCRATCH);
    uint8_t piece[512];
    uint32_t used = 0;
    uint64_t at = 0;
    for (;;) {
        uint32_t got = 0;
        CN_TRY(in->read(in->ctx, piece, sizeof piece, &got));
        if (got == 0) break;
        uint32_t i = at == 0 && got >= 3 && memcmp(piece, "\xEF\xBB\xBF", 3) == 0 ? 3 : 0;
        for (; i < got; i++) {
            uint32_t n = 0;
            err->reason = json_doc_byte(&doc, piece[i], out + used, &n);
            if (err->reason != nullptr) {
                err->offset = at + i;
                return CN_ERR_IMPORT_CORRUPT;
            }
            used += n;
            if (used + 2 > SCRATCH_BYTES) {
                CN_TRY(tmp_stream_append(lines, (cn_slice){out, used}));
                used = 0;
            }
        }
        at += got;
    }
    if (doc.top != 0 && !doc.done) {
        *err = (struct io_conv_error){at, "the JSON document ends inside a value"};
        return CN_ERR_IMPORT_CORRUPT;
    }
    return used > 0 ? tmp_stream_append(lines, (cn_slice){out, used}) : CN_OK;
}

/* The document converted whole into a new temp stream, which becomes the staged one. */
static cn_status doc_stage(struct io_reader_state *reader)
{
    struct io_read_csv *csv = csv_of(reader);
    const struct io_options *options = reader->options;
    struct run_ctx *run = &reader->ctx->run;
    struct tmp_stream lines;
    struct io_conv_in in = {.read = stage_read, .ctx = reader};
    struct io_conv_error err = {0};
    CN_TRY(start_pass(reader, 0, 0));
    CN_TRY(tmp_stream_create(run, TMP_REWINDABLE, &lines));
    cn_status status = reader->format == IO_FMT_JSON ? json_convert(reader, &in, &lines, &err)
                       : reader->format == IO_FMT_GRAPHML
                           ? io_conv_graphml(run, options, options->graphml_edges, &in, &lines, &err)
                       : reader->format == IO_FMT_RDFXML ? io_conv_rdfxml(run, options, &in, &lines, &err)
                                                         : io_conv_jsonld(run, options, &in, &lines, &err);
    if (status != CN_OK && err.reason != nullptr) status = io_source_error(reader, status, err.offset, err.reason);
    if (status == CN_OK) status = tmp_stream_seal(&lines);
    if (status != CN_OK) {
        tmp_stream_drop(&lines);
        return status;
    }
    tmp_stream_drop(&csv->staged);
    csv->staged = lines;
    csv->doc_staged = true;
    return CN_OK;
}

/* Decompressed source bytes, before transcoding: from the staged zstd file, the inflater or the source. */
static cn_status produce(struct io_reader_state *reader, uint8_t *dst, uint32_t cap, uint32_t *got)
{
    struct io_read_csv *csv = csv_of(reader);
    *got = 0;
    if (from_staged(reader)) {
        cn_status status = tmp_stream_read_at(&csv->staged, csv->dec_pos, dst, cap, got);
        if (status != CN_EOF) CN_TRY(status);
        csv->dec_eof = *got == 0;
    } else if (csv->codec == IO_CODEC_GZIP) {
        CN_TRY(raw_refill(reader));
        uint32_t used = 0;
        bool done = false;
        cn_slice packed = {window_at(reader, WIN_PACKED) + csv->packed_off, csv->packed_len};
        CN_TRY(io_codec_run(codec_of(reader), packed, csv->raw_eof, dst, cap, &used, got, &done));
        csv->packed_off += used;
        csv->packed_len -= used;
        csv->dec_eof = done;
    } else {
        uint64_t left = csv->src_end - csv->src_pos;
        if (left < cap) cap = (uint32_t)left;
        if (cap > 0) CN_TRY(raw_read(reader, dst, cap, got));
        csv->dec_eof = cap == 0 || csv->raw_eof;
    }
    csv->dec_pos += *got;
    return CN_OK;
}

uint32_t io_utf8_put(uint32_t code_point, uint8_t *dst)
{
    if (code_point < 0x80) {
        dst[0] = (uint8_t)code_point;
        return 1;
    }
    if (code_point < 0x800) {
        dst[0] = (uint8_t)(0xC0 | code_point >> 6);
        dst[1] = (uint8_t)(0x80 | (code_point & 0x3F));
        return 2;
    }
    if (code_point < 0x10000) {
        dst[0] = (uint8_t)(0xE0 | code_point >> 12);
        dst[1] = (uint8_t)(0x80 | (code_point >> 6 & 0x3F));
        dst[2] = (uint8_t)(0x80 | (code_point & 0x3F));
        return 3;
    }
    dst[0] = (uint8_t)(0xF0 | code_point >> 18);
    dst[1] = (uint8_t)(0x80 | (code_point >> 12 & 0x3F));
    dst[2] = (uint8_t)(0x80 | (code_point >> 6 & 0x3F));
    dst[3] = (uint8_t)(0x80 | (code_point & 0x3F));
    return 4;
}

/* One character of the encoded bytes: its code point and length, 0 when it is cut by the end of the bytes given;
 * false for an invalid character. */
static bool next_char(uint8_t encoding, const uint8_t *bytes, uint32_t n, uint32_t *code_point, uint32_t *len)
{
    *len = 0;
    if (encoding == IO_ENC_LATIN1 || encoding == IO_ENC_CP1252) {
        static const uint16_t cp1252[] = {
            0x20AC, 0,      0x201A, 0x0192, 0x201E, 0x2026, 0x2020, 0x2021,
            0x02C6, 0x2030, 0x0160, 0x2039, 0x0152, 0,      0x017D, 0,
            0,      0x2018, 0x2019, 0x201C, 0x201D, 0x2022, 0x2013, 0x2014,
            0x02DC, 0x2122, 0x0161, 0x203A, 0x0153, 0,      0x017E, 0x0178};
        *code_point = bytes[0];
        if (encoding == IO_ENC_CP1252 && bytes[0] >= 0x80 && bytes[0] < 0xA0) {
            *code_point = cp1252[bytes[0] - 0x80];
            if (!*code_point) return false;
        }
        *len = 1;
        return true;
    }
    if (n < 2) return true;
    bool little = encoding == IO_ENC_UTF16LE;
    uint32_t unit = little ? (uint32_t)bytes[0] | (uint32_t)bytes[1] << 8 : (uint32_t)bytes[0] << 8 | bytes[1];
    if (unit >= 0xDC00 && unit <= 0xDFFF) return false;
    if (unit < 0xD800 || unit > 0xDBFF) {
        *code_point = unit;
        *len = 2;
        return true;
    }
    if (n < 4) return true;
    uint32_t low = little ? (uint32_t)bytes[2] | (uint32_t)bytes[3] << 8 : (uint32_t)bytes[2] << 8 | bytes[3];
    if (low < 0xDC00 || low > 0xDFFF) return false;
    *code_point = 0x10000 + ((unit - 0xD800) << 10) + (low - 0xDC00);
    *len = 4;
    return true;
}

/* Encoded bytes to UTF-8 into dst, as far as cap and whole characters go. */
static cn_status transcode(struct io_reader_state *reader, uint8_t *dst, uint32_t cap, uint32_t *got)
{
    struct io_read_csv *csv = csv_of(reader);
    uint8_t *encoded = window_at(reader, WIN_ENCODED);
    if (csv->enc_off > 0) {
        memmove(encoded, encoded + csv->enc_off, csv->enc_len);
        csv->enc_off = 0;
    }
    if (csv->enc_len < 4 && !csv->dec_eof) {
        uint32_t more = 0;
        CN_TRY(produce(reader, encoded + csv->enc_len, ENCODED_BYTES - csv->enc_len, &more));
        csv->enc_len += more;
    }
    *got = 0;
    while (csv->enc_len > 0 && cap - *got >= 4) {
        uint32_t code_point = 0;
        uint32_t len = 0;
        const uint8_t *unit = encoded + csv->enc_off;
        uint64_t offset = csv->dec_pos - csv->enc_len;
        if (!next_char(reader->options->encoding, unit, csv->enc_len, &code_point, &len))
            return io_row_error(reader, CN_ERR_IMPORT_CORRUPT, row_of(reader, csv->record), 0, offset,
                                reader->options->encoding == IO_ENC_CP1252 ? "undefined Windows-1252 byte" : "unpaired UTF-16 surrogate",
                                (cn_slice){unit, csv->enc_len < 4 ? csv->enc_len : 4});
        if (len == 0) {
            if (!csv->dec_eof) break;
            return io_row_error(reader, CN_ERR_IMPORT_CORRUPT, row_of(reader, csv->record), 0, offset,
                                "source ends inside a UTF-16 character", (cn_slice){unit, csv->enc_len});
        }
        *got += io_utf8_put(code_point, dst + *got);
        csv->enc_off += len;
        csv->enc_len -= len;
    }
    return CN_OK;
}

/* More input after the record being found, which moves to the front first. */
static cn_status pull(struct io_reader_state *reader)
{
    struct io_read_csv *csv = csv_of(reader);
    uint8_t *input = window_at(reader, WIN_INPUT);
    if (csv->rec_off > 0) {
        memmove(input, input + csv->rec_off, csv->in_len - csv->rec_off);
        csv->in_base += csv->rec_off;
        csv->in_len -= csv->rec_off;
        csv->rec_off = 0;
    }
    uint32_t room = INPUT_BYTES - csv->in_len;
    if (room < 4) {
        csv->window_full = true;
        return CN_OK;
    }
    uint32_t got = 0;
    // A staged document was transcoded once, on its way in.
    if (reader->options->encoding == IO_ENC_UTF8 || csv->doc_staged)
        CN_TRY(produce(reader, input + csv->in_len, room, &got));
    else
        CN_TRY(transcode(reader, input + csv->in_len, room, &got));
    csv->in_len += got;
    csv->in_eof = csv->dec_eof && csv->enc_len == 0;
    return CN_OK;
}

/* The next record or comment at rec_off; CN_EOF at the end of the input. */
static cn_status next_record(struct io_reader_state *reader, uint8_t *found, uint32_t *len, const char **reason)
{
    struct io_read_csv *csv = csv_of(reader);
    for (;;) {
        const uint8_t *input = window_at(reader, WIN_INPUT);
        uint32_t avail = csv->in_len - csv->rec_off;
        if (!csv->bom_checked && (avail >= 3 || csv->in_eof)) {
            csv->bom_checked = true;
            if (avail >= 3 && memcmp(input + csv->rec_off, "\xEF\xBB\xBF", 3) == 0) csv->rec_off += 3;
            continue;
        }
        if (csv->bom_checked && avail > 0) {
            if (is_ttl(reader)) {
                struct io_ttl_scan scan = {0};
                *found = io_ttl_feed(&scan, input + csv->rec_off, avail, csv->in_eof, len);
            } else {
                *found = io_csv_find(&csv->dialect, input + csv->rec_off, avail, csv->in_eof, len, reason);
                if (*found == IO_CSV_BAD && !csv->header_left && reader->options->on_error == IO_ON_ERROR_SKIP)
                    *found = CSV_LONG;
            }
            if (*found != IO_CSV_MORE) return CN_OK;
        }
        if (avail == 0 && csv->in_eof) return CN_EOF;
        CN_TRY(pull(reader));
        if (csv->window_full) {
            *found = CSV_LONG;
            *len = 0;
            return CN_OK;
        }
    }
}

static bool is_blank(const struct io_reader_state *reader, const uint8_t *bytes, uint32_t len)
{
    // A one-column export writes a null as an empty record.
    if ((reader->format == IO_FMT_CSV || reader->format == IO_FMT_TSV) && io_csv_n_cols(reader) == 1) return false;
    for (uint32_t i = 0; i < len; i++)
        if (bytes[i] != '\n' && bytes[i] != '\r') return false;
    return true;
}

static bool parse_int(cn_slice text, int64_t *out, bool sampled)
{
    uint64_t i = text.len > 0 && (text.ptr[0] == '-' || text.ptr[0] == '+') ? 1 : 0;
    bool negative = i == 1 && text.ptr[0] == '-';
    if (i == text.len || (sampled && text.len - i > 1 && text.ptr[i] == '0')) return false;
    uint64_t magnitude = 0;
    uint64_t limit = negative ? (uint64_t)INT64_MAX + 1 : (uint64_t)INT64_MAX;
    for (; i < text.len; i++) {
        uint8_t digit = (uint8_t)(text.ptr[i] - '0');
        if (digit > 9 || magnitude > (limit - digit) / 10) return false;
        magnitude = magnitude * 10 + digit;
    }
    *out = negative ? (int64_t)(0 - magnitude) : (int64_t)magnitude;
    return true;
}

static bool parse_float(cn_slice text, double *out)
{
    struct base_src src = base_src_slice(&text);
    return val_float_parse(&src, out) == CN_OK;
}

static bool same_word(cn_slice text, const char *word)
{
    uint64_t len = strlen(word);
    if (text.len != len) return false;
    for (uint64_t i = 0; i < len; i++)
        if ((text.ptr[i] | 0x20) != (uint8_t)word[i]) return false;
    return true;
}

static bool parse_bool(cn_slice text, bool *out)
{
    *out = same_word(text, "true");
    return *out || same_word(text, "false");
}

/* A null has no bytes. Quoted empty strings retain their non-null pointer. */
static cn_status field_text(struct io_reader_state *reader, cn_slice raw, uint32_t decoded_len, bool quoted, cn_slice *out)
{
    const struct base_src *marker = &reader->options->null_text;
    if (!quoted && (raw.len == 0 || (raw.ptr != nullptr && raw.len == marker->len))) {
        bool same;
        CN_TRY(io_csv_match(marker, 0, raw, &same));
        if (same) {
            *out = (cn_slice){0};
            return CN_OK;
        }
    }
    *out = raw;
    if (quoted && decoded_len != raw.len && decoded_len <= FMT_INLINE_VALUE_MAX) {
        io_csv_unescape(&csv_of(reader)->dialect, raw, window_at(reader, WIN_SCRATCH));
        *out = (cn_slice){window_at(reader, WIN_SCRATCH), decoded_len};
    }
    return CN_OK;
}

/* The length of bytes without a UTF-8 sequence cut at its end. */
static uint32_t utf8_cut(const uint8_t *bytes, uint32_t len)
{
    for (uint32_t back = 1; back <= 3 && back <= len; back++) {
        uint8_t byte = bytes[len - back];
        if ((byte & 0xC0) == 0x80) continue;
        uint32_t need = byte >= 0xF0 ? 4 : byte >= 0xE0 ? 3 : byte >= 0xC0 ? 2 : 1;
        return need > back ? len - back : len;
    }
    return len;
}

/* A value above FMT_INLINE_VALUE_MAX, unescaped through the scratch area in pieces that end on characters. */
static cn_status long_value(struct io_reader_state *reader, cn_slice raw, bool quoted, io_piece_fn *piece, void *ctx)
{
    uint8_t *scratch = window_at(reader, WIN_SCRATCH);
    uint8_t escape = quoted ? csv_of(reader)->dialect.escape : 0;
    uint32_t len = 0;
    for (uint64_t i = 0; i < raw.len; i++) {
        uint8_t byte = raw.ptr[i];
        if (escape != 0 && byte == escape) byte = raw.ptr[++i];
        scratch[len++] = byte;
        if (len < SCRATCH_BYTES) continue;
        uint32_t cut = utf8_cut(scratch, len);
        CN_TRY(piece(ctx, (cn_slice){scratch, cut}));
        memmove(scratch, scratch + cut, len - cut);
        len -= cut;
    }
    return len > 0 ? piece(ctx, (cn_slice){scratch, len}) : CN_OK;
}

static cn_status utf8_piece(void *, cn_slice piece)
{
    return base_utf8_check(piece.ptr, piece.len) == piece.len ? CN_OK : CN_ERR_IMPORT_CORRUPT;
}

/* Where a long value is: raw bytes in the window, or decoded bytes of a staged long record. */
struct long_source {
    cn_slice raw;
    bool quoted;
    struct tmp_stream *stream;
    uint64_t off;
    uint64_t len;
};

/* Staged bytes through the scratch area in pieces that end on characters. */
static cn_status temp_pieces(struct io_reader_state *reader, struct tmp_stream *stream, uint64_t off, uint64_t len,
                             io_piece_fn *piece, void *ctx)
{
    uint8_t *scratch = window_at(reader, WIN_SCRATCH);
    uint32_t have = 0;
    for (uint64_t done = 0; done < len;) {
        uint32_t want = len - done < SCRATCH_BYTES - have ? (uint32_t)(len - done) : SCRATCH_BYTES - have;
        uint32_t got = 0;
        CN_TRY(tmp_stream_read_at(stream, off + done, scratch + have, want, &got));
        if (got == 0) return CN_ERR_CORRUPT_TEMP;
        done += got;
        have += got;
        uint32_t cut = done < len ? utf8_cut(scratch, have) : have;
        CN_TRY(piece(ctx, (cn_slice){scratch, cut}));
        memmove(scratch, scratch + cut, have - cut);
        have -= cut;
    }
    return CN_OK;
}

struct long_walk {
    struct io_reader_state *reader;
    const struct long_source *source;
};

// cppcheck-suppress constParameterCallback
static cn_status long_pieces(void *ctx, io_piece_fn *piece, void *piece_ctx)
{
    const struct long_walk *walk = ctx;
    const struct long_source *source = walk->source;
    if (source->stream != nullptr)
        return temp_pieces(walk->reader, source->stream, source->off, source->len, piece, piece_ctx);
    return long_value(walk->reader, source->raw, source->quoted, piece, piece_ctx);
}

/* A long string as a temp large value in the batch. */
static cn_status set_long(struct io_reader_state *reader, struct exec_batch *batch, uint32_t col,
                          const struct long_source *source)
{
    struct long_walk walk = {reader, source};
    return io_set_long(reader, batch, col, FMT_TAG_STRING, long_pieces, &walk);
}

const char *io_type_reason(uint8_t tag)
{
    switch (tag) {
    case FMT_TAG_STRING: return "not a string";
    case FMT_TAG_INTEGER: return "not an integer";
    case FMT_TAG_FLOAT: return "not a float";
    case FMT_TAG_DATE: return "not a date";
    case FMT_TAG_LOCAL_TIME:
    case FMT_TAG_TIME: return "not a time";
    case FMT_TAG_LOCAL_DATETIME:
    case FMT_TAG_DATETIME: return "not a datetime";
    case FMT_TAG_DURATION: return "not a duration";
    default: return "not a boolean";
    }
}

struct temporal_sink {
    struct val_sink base;
    uint8_t *bytes;
    uint32_t len, cap;
};

static cn_status temporal_write(struct val_sink *sink, const uint8_t *bytes, uint32_t n)
{
    struct temporal_sink *out = (struct temporal_sink *)sink;
    if (n > out->cap - out->len) return CN_ERR_INTERNAL;
    memcpy(out->bytes + out->len, bytes, n);
    out->len += n;
    return CN_OK;
}

/* A temporal field's value: its encoding read back, so the value carries its own tag and bytes. */
static cn_status temporal_field(uint8_t tag, cn_slice text, val_ref *out, const char **reason)
{
    uint8_t encoded[FMT_INLINE_VALUE_MAX];
    struct temporal_sink sink = {{temporal_write}, encoded, 0, sizeof(encoded)};
    uint8_t normalized[FMT_INLINE_VALUE_MAX];
    if ((tag == FMT_TAG_DATETIME || tag == FMT_TAG_LOCAL_DATETIME) && text.len <= sizeof normalized) {
        const uint8_t *space = memchr(text.ptr, ' ', text.len);
        if (space != nullptr) {
            memcpy(normalized, text.ptr, text.len);
            normalized[space - text.ptr] = 'T';
            text.ptr = normalized;
        }
    }
    cn_status status = val_temporal_parse(tag, text, &sink.base);
    if (status == CN_ERR_ARGUMENT) {
        *reason = io_type_reason(tag);
        return CN_ERR_IMPORT_CORRUPT;
    }
    CN_TRY(status);
    base_cursor cur = {encoded, encoded + sink.len};
    CN_ASSERT(val_decode(&cur, out));
    return CN_OK;
}

cn_status io_text_cast(uint8_t tag, cn_slice text, val_ref *out)
{
    const char *reason = nullptr;
    bool flag = false;
    switch (tag) {
    case FMT_TAG_STRING: *out = (val_ref){.tag = FMT_TAG_STRING, .u.s = text}; return CN_OK;
    case FMT_TAG_INTEGER:
        *out = (val_ref){.tag = FMT_TAG_INTEGER};
        return parse_int(text, &out->u.i, false) ? CN_OK : CN_ERR_IMPORT_CORRUPT;
    case FMT_TAG_FLOAT:
        *out = (val_ref){.tag = FMT_TAG_FLOAT};
        return parse_float(text, &out->u.f) ? CN_OK : CN_ERR_IMPORT_CORRUPT;
    case FMT_TAG_TRUE:
    case FMT_TAG_FALSE:
        if (!parse_bool(text, &flag)) return CN_ERR_IMPORT_CORRUPT;
        *out = (val_ref){.tag = flag ? FMT_TAG_TRUE : FMT_TAG_FALSE};
        return CN_OK;
    case FMT_TAG_DATE:
    case FMT_TAG_LOCAL_TIME:
    case FMT_TAG_TIME:
    case FMT_TAG_LOCAL_DATETIME:
    case FMT_TAG_DATETIME:
    case FMT_TAG_DURATION: return temporal_field(tag, text, out, &reason);
    default: return CN_ERR_IMPORT_CORRUPT;
    }
}

/* The value of a field in a column of type tag; reason set when it does not fit. A string above
 * FMT_INLINE_VALUE_MAX is checked here and written by set_long. */
static cn_status field_value(struct io_reader_state *reader, uint8_t tag, cn_slice raw, uint32_t decoded_len,
                             bool quoted, val_ref *out, const char **reason)
{
    cn_slice text;
    *out = (val_ref){.tag = FMT_TAG_NULL};
    CN_TRY(field_text(reader, raw, decoded_len, quoted, &text));
    if (text.ptr == nullptr) return CN_OK;
    bool flag = false;
    bool sampled = (tag & TAG_SAMPLED) != 0;
    tag &= (uint8_t)~TAG_SAMPLED;
    switch (tag) {
    case FMT_TAG_INTEGER:
        out->tag = FMT_TAG_INTEGER;
        if (parse_int(text, &out->u.i, sampled)) return CN_OK;
        *reason = io_type_reason(tag);
        return CN_ERR_IMPORT_CORRUPT;
    case FMT_TAG_FLOAT:
        out->tag = FMT_TAG_FLOAT;
        if (parse_float(text, &out->u.f)) return CN_OK;
        *reason = io_type_reason(tag);
        return CN_ERR_IMPORT_CORRUPT;
    case FMT_TAG_TRUE:
        if (parse_bool(text, &flag)) {
            out->tag = flag ? FMT_TAG_TRUE : FMT_TAG_FALSE;
            return CN_OK;
        }
        *reason = io_type_reason(tag);
        return CN_ERR_IMPORT_CORRUPT;
    case FMT_TAG_DATE:
    case FMT_TAG_LOCAL_TIME:
    case FMT_TAG_TIME:
    case FMT_TAG_LOCAL_DATETIME:
    case FMT_TAG_DATETIME:
    case FMT_TAG_DURATION: return temporal_field(tag, text, out, reason);
    default:
        if (decoded_len > FMT_INLINE_VALUE_MAX) {
            *out = (val_ref){.tag = FMT_TAG_STRING};
            if (long_value(reader, raw, quoted, utf8_piece, nullptr) == CN_OK) return CN_OK;
            *reason = "invalid UTF-8";
            return CN_ERR_IMPORT_CORRUPT;
        }
        if (base_utf8_check(text.ptr, text.len) != text.len) {
            *reason = "invalid UTF-8";
            return CN_ERR_IMPORT_CORRUPT;
        }
        *out = (val_ref){.tag = FMT_TAG_STRING, .u.s = text};
        return CN_OK;
    }
}

/* The narrowest type holding both: booleans, integers, floats, else strings. */
static uint8_t widen(uint8_t current, uint8_t kind)
{
    if (current == FMT_TAG_NULL || current == kind) return kind;
    bool numbers =
        (current == FMT_TAG_INTEGER || current == FMT_TAG_FLOAT) && (kind == FMT_TAG_INTEGER || kind == FMT_TAG_FLOAT);
    return numbers ? FMT_TAG_FLOAT : FMT_TAG_STRING;
}

struct field_walk {
    struct io_reader_state *reader;
    struct exec_batch *batch;
    const char *reason;
    cn_status code;
    uint32_t col;
};

static cn_status sample_value(struct io_reader_state *reader, uint32_t col, cn_slice raw, uint32_t decoded_len,
                              bool quoted)
{
    uint8_t tag = 0;
    cn_slice text;
    CN_TRY(tag_get(reader, col, &tag));
    uint8_t before = tag;
    if ((tag & TAG_SAMPLED) == 0) return CN_OK;
    CN_TRY(field_text(reader, raw, decoded_len, quoted, &text));
    if (text.len == 0 && !quoted) return CN_OK;
    if (decoded_len > FMT_INLINE_VALUE_MAX) {
        tag = TAG_SAMPLED | FMT_TAG_STRING;
    } else {
        int64_t integer = 0;
        double real = 0;
        bool flag = false;
        uint8_t kind = FMT_TAG_STRING;
        if (parse_bool(text, &flag)) kind = FMT_TAG_TRUE;
        else if (parse_int(text, &integer, true)) kind = FMT_TAG_INTEGER;
        else if (parse_float(text, &real) && (!isfinite(real) || memchr(text.ptr, '.', text.len) ||
                 memchr(text.ptr, 'E', text.len) || memchr(text.ptr, 'e', text.len)))
            kind = FMT_TAG_FLOAT;
        tag = TAG_SAMPLED | widen(tag & (uint8_t)~TAG_SAMPLED, kind);
    }
    return tag == before ? CN_OK : tag_set(reader, col, tag);
}

static cn_status sample_field(void *ctx, cn_slice raw, uint32_t decoded_len, bool quoted)
{
    struct field_walk *walk = ctx;
    return sample_value(walk->reader, walk->col++, raw, decoded_len, quoted);
}

static cn_status count_field(void *ctx, cn_slice, uint32_t, bool)
{
    ((struct field_walk *)ctx)->col++;
    return CN_OK;
}

static cn_status name_field(void *ctx, cn_slice raw, uint32_t decoded_len, bool quoted)
{
    struct field_walk *walk = ctx;
    struct io_reader_state *reader = walk->reader;
    struct io_read_csv *csv = csv_of(reader);
    if (walk->col >= CSV_COLS_MAX || decoded_len > NAMES_BYTES) {
        walk->reason = walk->col >= CSV_COLS_MAX ? "more than 65,534 columns" : "column name longer than 8192 bytes";
        return walk->code = CN_ERR_IMPORT_LIMIT;
    }
    if (!csv->names_open && csv->names_len + decoded_len > NAMES_BYTES) CN_TRY(names_page(reader));
    uint8_t *dst = window_at(reader, WIN_NAMES) + (csv->names_open ? 0 : csv->names_len);
    if (quoted)
        io_csv_unescape(&csv->dialect, raw, dst);
    else if (dst != raw.ptr)
        memcpy(dst, raw.ptr, raw.len);
    if (base_utf8_check(dst, decoded_len) != decoded_len) {
        walk->reason = "invalid UTF-8";
        return walk->code = CN_ERR_IMPORT_CORRUPT;
    }
    if (csv->names_open) CN_TRY(pc_array_write_run(&csv->names, csv->names_len, decoded_len, dst));
    csv->names_len += decoded_len;
    struct csv_col entry;
    CN_TRY(col_get(reader, walk->col, &entry));
    entry.name_end = csv->names_len;
    CN_TRY(col_set(reader, walk->col, &entry));
    walk->col++;
    return CN_OK;
}

/* A JSON Lines line of the sample: its new keys become columns. */
static cn_status jsonl_sample(struct io_reader_state *reader, struct io_nt_line *line, uint64_t start, cn_slice raw)
{
    struct io_read_csv *csv = csv_of(reader);
    bool sampled = false;
    uint64_t at = 0;
    const char *reason = nullptr;
    cn_status status = io_jsonl_sample(reader, line, &sampled, &at, &reason);
    if (status != CN_OK)
        return reason == nullptr ? status : io_row_error(reader, status, row_of(reader, csv->record), 0, start + at, reason, raw);
    csv->sampled += sampled ? 1 : 0;
    return CN_OK;
}

/* A line's text without its line end. */
static uint32_t line_text(const uint8_t *bytes, uint32_t len)
{
    while (len > 0 && (bytes[len - 1] == '\n' || bytes[len - 1] == '\r')) len--;
    return len;
}

/* The prelude's record: the header's names, the column count, or a sampled row. */
static cn_status sample_record(struct io_reader_state *reader, const uint8_t *bytes, uint32_t len)
{
    struct io_read_csv *csv = csv_of(reader);
    struct field_walk walk = {.reader = reader};
    if (is_jsonl(reader)) {
        struct io_nt_line line = {.mem = bytes, .len = line_text(bytes, len)};
        return jsonl_sample(reader, &line, csv->in_base + csv->rec_off, (cn_slice){bytes, len});
    }
    if (csv->header_left) {
        csv->header_left = false;
        if (reader->options->schema != nullptr) return CN_OK;
        cn_status status = io_csv_fields(&csv->dialect, bytes, len, name_field, &walk);
        if (status != CN_OK)
            return io_row_error(reader, status, row_of(reader, csv->record), walk.col + 1, csv->in_base + csv->rec_off, walk.reason,
                                (cn_slice){bytes, len});
        csv->has_names = true;
        csv->n_cols = walk.col;
        return tags_fill(reader, csv->n_cols, reader->options->all_text ? FMT_TAG_STRING : TAG_SAMPLED);
    }
    if (csv->n_cols == 0 && !csv->has_names) {
        CN_TRY(io_csv_fields(&csv->dialect, bytes, len, count_field, &walk));
        if (walk.col > CSV_COLS_MAX)
            return io_row_error(reader, CN_ERR_IMPORT_LIMIT, row_of(reader, csv->record), 0, csv->in_base + csv->rec_off,
                                "more than 65,534 columns", (cn_slice){bytes, len});
        csv->n_cols = walk.col;
        CN_TRY(tags_fill(reader, csv->n_cols, reader->options->all_text ? FMT_TAG_STRING : TAG_SAMPLED));
        walk.col = 0;
    }
    // A row of another width fails in the rows pass, with its row number.
    CN_TRY(io_csv_fields(&csv->dialect, bytes, len, count_field, &walk));
    if (walk.col != csv->n_cols) return CN_OK;
    walk.col = 0;
    csv->sampled++;
    return io_csv_fields(&csv->dialect, bytes, len, sample_field, &walk);
}

/* A record longer than the input area: its fields are decoded into a temp stream as it streams through, their
 * lengths kept where the batch layout was, then sampled, or checked and set as any record. */
struct long_record {
    struct io_reader_state *reader;
    struct tmp_stream fields;
    struct tmp_stream raw; /* the record's text, for a reject */
    struct pc_array lens;
    uint64_t start; /* its offset in the text */
    uint64_t lines; /* Turtle: the line ends it holds */
    uint32_t n_fields;
    const char *rejected;
    bool lens_open;
};

static uint32_t *long_lens(struct io_reader_state *reader)
{
    return (uint32_t *)window_at(reader, WIN_DEFS);
}

static cn_status long_len_set(struct long_record *rec, uint32_t index, uint32_t len)
{
    if (index < EXEC_COLS_MAX) {
        long_lens(rec->reader)[index] = len;
        return CN_OK;
    }
    if (!rec->lens_open) {
        CN_TRY(pc_array_open(&rec->lens, &rec->reader->ctx->run, sizeof(uint32_t), 0));
        rec->lens_open = true;
    }
    return pc_array_set(&rec->lens, index - EXEC_COLS_MAX, &len);
}

static cn_status long_len_get(struct long_record *rec, uint32_t index, uint32_t *len)
{
    if (index < EXEC_COLS_MAX) {
        *len = long_lens(rec->reader)[index];
        return CN_OK;
    }
    *len = 0;
    return rec->lens_open ? pc_array_get(&rec->lens, index - EXEC_COLS_MAX, len) : CN_OK;
}

static cn_status long_piece(void *ctx, cn_slice content)
{
    return tmp_stream_append(&((struct long_record *)ctx)->fields, content);
}

static cn_status long_end(void *ctx, uint32_t decoded_len, bool quoted)
{
    struct long_record *rec = ctx;
    CN_TRY(long_len_set(rec, rec->n_fields, decoded_len | (quoted ? IO_CSV_QUOTED_BIT : 0)));
    rec->n_fields++;
    return CN_OK;
}

/* A Turtle statement into rec->raw, sealed, as it streams through. */
static cn_status ttl_stage(struct io_reader_state *reader, struct long_record *rec, uint8_t *found)
{
    struct io_read_csv *csv = csv_of(reader);
    struct io_ttl_scan scan = {0};
    for (;;) {
        uint8_t *bytes = window_at(reader, WIN_INPUT) + csv->rec_off;
        uint32_t avail = csv->in_len - csv->rec_off;
        uint32_t used = 0;
        *found = io_ttl_feed(&scan, bytes, avail, csv->in_eof, &used);
        rec->lines += newlines(bytes, used);
        cn_status kept = tmp_stream_append(&rec->raw, (cn_slice){bytes, used});
        csv->rec_off += used;
        CN_TRY(kept);
        if (*found != IO_CSV_MORE) break;
        csv->window_full = false;
        CN_TRY(pull(reader));
        if (csv->in_len - csv->rec_off == avail - used && !csv->in_eof)
            return io_row_error(reader, CN_ERR_IMPORT_LIMIT, io_csv_ttl(reader)->line, 0, rec->start,
                                "a run of dots longer than the input area", (cn_slice){nullptr, 0});
    }
    csv->window_full = false;
    CN_TRY(tmp_stream_seal(&rec->fields));
    return tmp_stream_seal(&rec->raw);
}

/* Streams the record at rec_off into rec->fields, sealed; *found as io_csv_find gives it. */
static cn_status long_stage(struct io_reader_state *reader, struct long_record *rec, uint8_t *found)
{
    struct io_read_csv *csv = csv_of(reader);
    uint64_t start = csv->in_base + csv->rec_off;
    rec->start = start;
    struct io_csv_stream stream = {.recover = !csv->header_left && reader->options->on_error == IO_ON_ERROR_SKIP};
    const char *reason = nullptr;
    CN_TRY(tmp_stream_create(&reader->ctx->run, TMP_REWINDABLE, &rec->fields));
    CN_TRY(tmp_stream_create(&reader->ctx->run, TMP_REWINDABLE, &rec->raw));
    if (is_ttl(reader)) return ttl_stage(reader, rec, found);
    for (;;) {
        uint32_t used = 0;
        cn_status status = io_csv_stream_feed(&csv->dialect, &stream, window_at(reader, WIN_INPUT) + csv->rec_off,
                                              csv->in_len - csv->rec_off, csv->in_eof, long_piece, long_end, rec, &used,
                                              found, &reason);
        cn_status kept = tmp_stream_append(&rec->raw, (cn_slice){window_at(reader, WIN_INPUT) + csv->rec_off, used});
        csv->rec_off += used;
        CN_TRY(kept);
        if (status == CN_ERR_IMPORT_LIMIT)
            return io_row_error(reader, status, row_of(reader, csv->record), rec->n_fields + 1, start, "field of 2 GiB or more",
                                (cn_slice){nullptr, 0});
        CN_TRY(status);
        if (*found == IO_CSV_BAD)
            return io_row_error(reader, CN_ERR_IMPORT_CORRUPT, row_of(reader, csv->record), 0, csv->in_base + csv->rec_off, reason,
                                (cn_slice){nullptr, 0});
        if (*found != IO_CSV_MORE) break;
        csv->window_full = false;
        CN_TRY(pull(reader));
    }
    rec->rejected = stream.rejected;
    csv->window_full = false;
    CN_TRY(tmp_stream_seal(&rec->raw));
    return tmp_stream_seal(&rec->fields);
}

/* Field i's decoded bytes into the scratch area when short; *off moves past it. */
static cn_status long_field(struct long_record *rec, uint32_t index, uint64_t *off, cn_slice *text, bool *quoted)
{
    uint32_t stored = 0;
    CN_TRY(long_len_get(rec, index, &stored));
    uint32_t len = stored & ~IO_CSV_QUOTED_BIT;
    *quoted = (stored & IO_CSV_QUOTED_BIT) != 0;
    *text = (cn_slice){len <= FMT_INLINE_VALUE_MAX ? window_at(rec->reader, WIN_SCRATCH) : nullptr, len};
    if (len <= FMT_INLINE_VALUE_MAX) {
        for (uint32_t done = 0, got = 0; done < len; done += got) {
            CN_TRY(tmp_stream_read_at(&rec->fields, *off + done, window_at(rec->reader, WIN_SCRATCH) + done, len - done,
                                      &got));
            if (got == 0) return CN_ERR_CORRUPT_TEMP;
        }
    } else if (!*quoted && len == rec->reader->options->null_text.len) {
        bool same = true;
        for (uint32_t done = 0; same && done < len;) {
            uint32_t got = 0;
            uint8_t *buf = window_at(rec->reader, WIN_SCRATCH);
            CN_TRY(tmp_stream_read_at(&rec->fields, *off + done, buf,
                                      len - done < SCRATCH_BYTES ? len - done : SCRATCH_BYTES, &got));
            if (got == 0) return CN_ERR_CORRUPT_TEMP;
            CN_TRY(io_csv_match(&rec->reader->options->null_text, done, (cn_slice){buf, got}, &same));
            done += got;
        }
        if (same) text->len = 0;
    }
    *off += len;
    return CN_OK;
}

/* A header record past the input area: its names are copied out of the fields stream, one column at a time. */
static cn_status long_header(struct io_reader_state *reader, struct long_record *rec)
{
    struct io_read_csv *csv = csv_of(reader);
    if (rec->n_fields > CSV_COLS_MAX)
        return io_row_error(reader, CN_ERR_IMPORT_LIMIT, row_of(reader, csv->record), 0, csv->in_base, "more than 65,534 columns",
                            (cn_slice){nullptr, 0});
    if (!csv->names_open) CN_TRY(names_page(reader));
    uint8_t *dst = window_at(reader, WIN_NAMES);
    struct field_walk walk = {.reader = reader};
    uint64_t off = 0;
    for (uint32_t i = 0; i < rec->n_fields; i++) {
        uint32_t stored = 0;
        CN_TRY(long_len_get(rec, i, &stored));
        uint32_t len = stored & ~IO_CSV_QUOTED_BIT;
        if (len > NAMES_BYTES)
            return io_row_error(reader, CN_ERR_IMPORT_LIMIT, row_of(reader, csv->record), i + 1, csv->in_base,
                                "column name longer than 8192 bytes", (cn_slice){nullptr, 0});
        for (uint32_t done = 0, got = 0; done < len; done += got) {
            CN_TRY(tmp_stream_read_at(&rec->fields, off + done, dst + done, len - done, &got));
            if (got == 0) return CN_ERR_CORRUPT_TEMP;
        }
        off += len;
        cn_status status = name_field(&walk, (cn_slice){dst, len}, len, false);
        if (status != CN_OK)
            return io_row_error(reader, status, row_of(reader, csv->record), i + 1, rec->start, walk.reason,
                                (cn_slice){dst, len});
    }
    csv->n_cols = rec->n_fields;
    csv->has_names = true;
    return tags_fill(reader, csv->n_cols, reader->options->all_text ? FMT_TAG_STRING : TAG_SAMPLED);
}

static cn_status long_sample(struct io_reader_state *reader, struct long_record *rec)
{
    struct io_read_csv *csv = csv_of(reader);
    if (is_jsonl(reader)) {
        // A 0xFF byte split the line: not UTF-8, so the rows pass refuses it.
        if (rec->n_fields != 1) return CN_OK;
        uint32_t stored = 0;
        CN_TRY(long_len_get(rec, 0, &stored));
        struct io_nt_line line = {.stream = &rec->fields, .len = stored & ~IO_CSV_QUOTED_BIT};
        return jsonl_sample(reader, &line, rec->start, (cn_slice){nullptr, 0});
    }
    if (csv->header_left) return reader->options->schema != nullptr ? CN_OK : long_header(reader, rec);
    if (csv->n_cols == 0 && !csv->has_names) {
        if (rec->n_fields > CSV_COLS_MAX)
            return io_row_error(reader, CN_ERR_IMPORT_LIMIT, row_of(reader, csv->record), 0, csv->in_base,
                                "more than 65,534 columns", (cn_slice){nullptr, 0});
        csv->n_cols = rec->n_fields;
        CN_TRY(tags_fill(reader, csv->n_cols, reader->options->all_text ? FMT_TAG_STRING : TAG_SAMPLED));
    }
    if (rec->n_fields != csv->n_cols) return CN_OK;
    csv->sampled++;
    uint64_t off = 0;
    for (uint32_t i = 0; i < rec->n_fields; i++) {
        cn_slice text;
        bool quoted = false;
        CN_TRY(long_field(rec, i, &off, &text, &quoted));
        CN_TRY(sample_value(reader, i, text, (uint32_t)text.len, quoted));
    }
    return CN_OK;
}

/* The value of a long record's field, short ones as any field, long ones checked as UTF-8 text in pieces. */
static cn_status long_value_of(struct long_record *rec, uint32_t index, uint64_t *off, val_ref *value,
                               struct long_source *source, const char **reason)
{
    struct io_reader_state *reader = rec->reader;
    uint8_t tag = 0;
    CN_TRY(tag_get(reader, index, &tag));
    uint64_t start = *off;
    cn_slice text;
    bool quoted = false;
    CN_TRY(long_field(rec, index, off, &text, &quoted));
    *source = (struct long_source){.stream = &rec->fields, .off = start, .len = text.len};
    if (text.len <= FMT_INLINE_VALUE_MAX)
        return field_value(reader, tag, text, (uint32_t)text.len, quoted, value, reason);
    *value = (val_ref){.tag = FMT_TAG_STRING};
    if (tag != FMT_TAG_STRING) {
        *reason = io_type_reason(tag & (uint8_t)~TAG_SAMPLED);
        return CN_ERR_IMPORT_CORRUPT;
    }
    if (temp_pieces(reader, &rec->fields, start, text.len, utf8_piece, nullptr) == CN_OK) return CN_OK;
    *reason = "invalid UTF-8";
    return CN_ERR_IMPORT_CORRUPT;
}

struct raw_walk {
    struct io_reader_state *reader;
    struct tmp_stream *stream;
};

static cn_status raw_pieces(void *ctx, io_piece_fn *piece, void *piece_ctx)
{
    struct raw_walk *walk = ctx;
    return temp_pieces(walk->reader, walk->stream, 0, walk->stream->length, piece, piece_ctx);
}

/* A long record to the reject sink with its whole text, the error sampling its start. */
static cn_status long_reject(struct long_record *rec, cn_status code, uint64_t row, uint32_t column,
                             const char *reason)
{
    struct io_reader_state *reader = rec->reader;
    uint8_t sample[64];
    uint32_t got = 0;
    CN_TRY(tmp_stream_read_at(&rec->raw, 0, sample, sizeof(sample), &got));
    struct raw_walk walk = {reader, &rec->raw};
    return io_row_reject_pieces(reader, code, row, column, rec->start, reason, raw_pieces, &walk,
                                (cn_slice){sample, got});
}

/* An N-Triples or N-Quads line: its statement into out, a blank or comment line skipped. raw is the record in the
 * window, or rec the one staged in temp; CN_PENDING when the batch is full, as for a CSV row. */
static cn_status nt_row(struct io_reader_state *reader, struct exec_batch *out, struct io_nt_line *line, cn_slice raw,
                        struct long_record *rec)
{
    struct io_read_csv *csv = csv_of(reader);
    uint64_t row = row_of(reader, csv->record);
    uint64_t start = rec != nullptr ? rec->start : csv->in_base + csv->rec_off;
    struct io_nt_statement statement;
    uint32_t column = 0;
    const char *reason = nullptr;
    cn_status status = io_nt_parse(line, is_nquads(reader), &statement, &column, &reason);
    if (status == CN_ERR_UNSUPPORTED_RDF12) return io_row_error(reader, status, row, column, start, reason, raw);
    if (status != CN_OK) {
        if (reason == nullptr) return status;
        CN_TRY(rec != nullptr ? long_reject(rec, status, row, column, reason)
                              : io_row_reject(reader, status, row, column, start, reason, raw));
        reader->counts.rows_read++;
        return CN_OK;
    }
    if (statement.empty) return CN_OK;
    status = exec_batch_row_begin(out);
    if (status == CN_PENDING && rec != nullptr) return CN_ERR_INTERNAL; /* the batch was emptied first */
    CN_TRY(status);
    val_ref sequence = {.tag = FMT_TAG_INTEGER, .u.i = (int64_t)row};
    CN_TRY(exec_batch_cell_set(reader->ctx, out, 0, &sequence));
    CN_TRY(io_nt_set(reader, out, line, &statement, window_at(reader, WIN_SCRATCH)));
    status = exec_batch_row_end(reader->ctx, out);
    if (status == CN_PENDING && out->rows == 0)
        return io_row_error(reader, CN_ERR_IMPORT_LIMIT, row, 0, start, "row larger than a batch", raw);
    CN_TRY(status);
    reader->counts.rows_read++;
    reader->counts.rows_emitted++;
    return CN_OK;
}

/* A line past the input area: one field in temp, or more when a 0xFF byte, never in UTF-8, split it. */
static cn_status nt_long(struct io_reader_state *reader, struct long_record *rec, struct exec_batch *out)
{
    if (rec->n_fields != 1) {
        CN_TRY(long_reject(rec, CN_ERR_IMPORT_CORRUPT, row_of(reader, csv_of(reader)->record), 0, "invalid UTF-8"));
        reader->counts.rows_read++;
        return CN_OK;
    }
    uint32_t stored = 0;
    CN_TRY(long_len_get(rec, 0, &stored));
    struct io_nt_line line = {.stream = &rec->fields, .len = stored & ~IO_CSV_QUOTED_BIT};
    return nt_row(reader, out, &line, (cn_slice){nullptr, 0}, rec);
}

/* A JSON Lines line: its object into out, checked whole first; a blank line skipped. raw is the line in the window,
 * or rec the one staged in temp; CN_PENDING when the batch is full, as for a CSV row. */
static cn_status jsonl_row(struct io_reader_state *reader, struct exec_batch *out, struct io_nt_line *line, cn_slice raw,
                           struct long_record *rec)
{
    struct io_read_csv *csv = csv_of(reader);
    uint64_t row = row_of(reader, csv->record);
    uint64_t start = rec != nullptr ? rec->start : csv->in_base + csv->rec_off;
    uint32_t column = 0;
    uint64_t at = 0;
    const char *reason = nullptr;
    bool empty = false;
    cn_status status = io_jsonl_check(reader, line, &column, &at, &reason, &empty);
    if (status != CN_OK) {
        if (reason == nullptr) return status;
        CN_TRY(rec != nullptr ? long_reject(rec, status, row, column, reason)
                              : io_row_reject(reader, status, row, column, start + at, reason, raw));
        reader->counts.rows_read++;
        return CN_OK;
    }
    if (empty) return CN_OK;
    status = exec_batch_row_begin(out);
    if (status == CN_PENDING && rec != nullptr) return CN_ERR_INTERNAL; /* the batch was emptied first */
    CN_TRY(status);
    val_ref sequence = {.tag = FMT_TAG_INTEGER, .u.i = (int64_t)row};
    CN_TRY(exec_batch_cell_set(reader->ctx, out, 0, &sequence));
    CN_TRY(io_jsonl_set(reader, out, line));
    status = exec_batch_row_end(reader->ctx, out);
    if (status == CN_PENDING && out->rows == 0)
        return io_row_error(reader, CN_ERR_IMPORT_LIMIT, row, 0, start, "row larger than a batch", raw);
    CN_TRY(status);
    reader->counts.rows_read++;
    reader->counts.rows_emitted++;
    return CN_OK;
}

static cn_status jsonl_long(struct io_reader_state *reader, struct long_record *rec, struct exec_batch *out)
{
    if (rec->n_fields != 1) {
        CN_TRY(long_reject(rec, CN_ERR_IMPORT_CORRUPT, row_of(reader, csv_of(reader)->record), 0, "invalid UTF-8"));
        reader->counts.rows_read++;
        return CN_OK;
    }
    uint32_t stored = 0;
    CN_TRY(long_len_get(rec, 0, &stored));
    struct io_nt_line line = {.stream = &rec->fields, .len = stored & ~IO_CSV_QUOTED_BIT};
    return jsonl_row(reader, out, &line, (cn_slice){nullptr, 0}, rec);
}

/* A Turtle or TriG record, in the window or rec's staged one; CN_PENDING when the batch is full. */
static cn_status ttl_row(struct io_reader_state *reader, struct exec_batch *out, struct io_nt_line *line, cn_slice raw,
                         struct long_record *rec)
{
    struct io_read_csv *csv = csv_of(reader);
    uint64_t start = rec != nullptr ? rec->start : csv->in_base + csv->rec_off;
    uint64_t row = 0;
    const char *reason = nullptr;
    cn_status status = io_ttl_record(reader, out, line, start, &row, &reason);
    if (status == CN_OK || status == CN_PENDING || reason == nullptr) return status;
    if (status != CN_ERR_IMPORT_CORRUPT) return io_row_error(reader, status, row, 0, start, reason, raw);
    CN_TRY(rec != nullptr ? long_reject(rec, status, row, 0, reason)
                          : io_row_reject(reader, status, row, 0, start, reason, raw));
    reader->counts.rows_read++;
    return CN_OK;
}

/* A staged Turtle record: a full batch keeps it in temp for the next batch, the input having moved past it. */
static cn_status ttl_long(struct io_reader_state *reader, struct long_record *rec, struct exec_batch *out)
{
    struct io_ttl_state *st = io_csv_ttl(reader);
    struct io_nt_line line = {.stream = &rec->raw, .len = rec->raw.length};
    cn_status status = ttl_row(reader, out, &line, (cn_slice){nullptr, 0}, rec);
    if (status == CN_PENDING) {
        st->held_start = rec->start;
        st->held_lines = rec->lines;
        st->is_held = true;
        tmp_stream_save(&rec->raw, st->held);
        return status;
    }
    if (status == CN_OK) st->line += rec->lines;
    return status;
}

/* The held record first, before the input. */
static cn_status ttl_held(struct io_reader_state *reader, struct exec_batch *out)
{
    struct io_ttl_state *st = io_csv_ttl(reader);
    struct long_record rec = {.reader = reader, .start = st->held_start, .lines = st->held_lines};
    st->is_held = false;
    cn_status status = tmp_stream_load(&reader->ctx->run, st->held, &rec.raw);
    memset(st->held, 0, TMP_SAVED_BYTES);
    if (status == CN_OK) status = ttl_long(reader, &rec, out);
    tmp_stream_drop(&rec.raw);
    return status;
}

static cn_status long_row(struct io_reader_state *reader, struct long_record *rec, struct exec_batch *out)
{
    struct io_read_csv *csv = csv_of(reader);
    if (is_ttl(reader)) return ttl_long(reader, rec, out);
    if (is_rdf(reader)) return nt_long(reader, rec, out);
    if (is_jsonl(reader)) return jsonl_long(reader, rec, out);
    const char *reason = rec->n_fields > csv->n_cols   ? "more fields than columns"
                         : rec->n_fields < csv->n_cols ? "fewer fields than columns"
                                                       : nullptr;
    cn_status code = reason != nullptr ? CN_ERR_IMPORT_CORRUPT : CN_OK;
    uint32_t col = rec->n_fields < csv->n_cols ? rec->n_fields : csv->n_cols;
    uint64_t off = 0;
    val_ref value;
    struct long_source source;
    for (uint32_t i = 0; code == CN_OK && i < rec->n_fields; i++) {
        col = i;
        code = long_value_of(rec, i, &off, &value, &source, &reason);
    }
    if (code != CN_OK) {
        if (reason == nullptr) return code;
        CN_TRY(long_reject(rec, code, row_of(reader, csv->record), col + 1, reason));
        reader->counts.rows_read++;
        return CN_OK;
    }
    cn_status status = exec_batch_row_begin(out);
    if (status == CN_PENDING) return CN_ERR_INTERNAL; /* the batch was emptied first */
    CN_TRY(status);
    val_ref sequence = {.tag = FMT_TAG_INTEGER, .u.i = (int64_t)row_of(reader, csv->record)};
    CN_TRY(exec_batch_cell_set(reader->ctx, out, 0, &sequence));
    off = 0;
    for (uint32_t i = 0; i < rec->n_fields; i++) {
        CN_TRY(long_value_of(rec, i, &off, &value, &source, &reason));
        if (value.tag == FMT_TAG_STRING && source.len > FMT_INLINE_VALUE_MAX)
            CN_TRY(set_long(reader, out, i + 1, &source));
        else
            CN_TRY(exec_batch_cell_set(reader->ctx, out, i + 1, &value));
    }
    status = exec_batch_row_end(reader->ctx, out);
    if (status == CN_PENDING)
        return io_row_error(reader, CN_ERR_IMPORT_LIMIT, row_of(reader, csv->record), 0, rec->start, "row larger than a batch",
                            (cn_slice){nullptr, 0});
    CN_TRY(status);
    reader->counts.rows_read++;
    reader->counts.rows_emitted++;
    return CN_OK;
}

/* The record at rec_off, which fills the input area: sampled when out is null, else into out, which is empty. */
static cn_status long_record(struct io_reader_state *reader, struct exec_batch *out)
{
    struct io_read_csv *csv = csv_of(reader);
    struct long_record rec = {.reader = reader};
    uint8_t found = 0;
    cn_status status = long_stage(reader, &rec, &found);
    if (status == CN_OK && found == IO_CSV_RECORD) {
        if (rec.rejected) {
            if (out) status = long_reject(&rec, CN_ERR_IMPORT_CORRUPT, row_of(reader, csv->record), 0, rec.rejected);
        } else if (out == nullptr)
            status = long_sample(reader, &rec);
        else if (!csv->header_left)
            status = long_row(reader, &rec, out);
        csv->header_left = false;
        csv->record++;
    }
    tmp_stream_drop(&rec.fields);
    tmp_stream_drop(&rec.raw);
    pc_array_close(&rec.lens);
    return status;
}

static cn_status sample(struct io_reader_state *reader)
{
    struct io_read_csv *csv = csv_of(reader);
    while (csv->sampled < IO_SAMPLE_ROWS) {
        uint8_t found = 0;
        uint32_t len = 0;
        const char *reason = nullptr;
        cn_status status = next_record(reader, &found, &len, &reason);
        if (status == CN_EOF) break;
        CN_TRY(status);
        if (found == CSV_LONG) {
            CN_TRY(long_record(reader, nullptr));
            continue;
        }
        const uint8_t *bytes = window_at(reader, WIN_INPUT) + csv->rec_off;
        if (found == IO_CSV_BAD)
            return io_row_error(reader, CN_ERR_IMPORT_CORRUPT, row_of(reader, csv->record), 0, csv->in_base + csv->rec_off + len,
                                reason, (cn_slice){bytes, len});
        if (found == IO_CSV_RECORD && (csv->header_left || !is_blank(reader, bytes, len)))
            CN_TRY(sample_record(reader, bytes, len));
        csv->record += found == IO_CSV_RECORD ? 1 : 0;
        csv->rec_off += len;
    }
    // A column with only nulls in the sample is text.
    for (uint32_t i = 0; i < csv->n_cols; i++) {
        uint8_t tag = 0;
        CN_TRY(tag_get(reader, i, &tag));
        if ((tag & TAG_SAMPLED) == 0 || tag == (TAG_SAMPLED | FMT_TAG_INTEGER)) continue;
        tag &= (uint8_t)~TAG_SAMPLED;
        if (tag == FMT_TAG_NULL) tag = FMT_TAG_STRING;
        CN_TRY(tag_set(reader, i, tag));
    }
    return CN_OK;
}

static cn_status set_field(void *ctx, cn_slice raw, uint32_t decoded_len, bool quoted)
{
    struct field_walk *walk = ctx;
    struct io_reader_state *reader = walk->reader;
    if (walk->col >= csv_of(reader)->n_cols) {
        walk->reason = "more fields than columns";
        return walk->code = CN_ERR_IMPORT_CORRUPT;
    }
    uint8_t tag = 0;
    CN_TRY(tag_get(reader, walk->col, &tag));
    val_ref value;
    walk->code = field_value(reader, tag, raw, decoded_len, quoted, &value, &walk->reason);
    CN_TRY(walk->code);
    walk->col++;
    if (value.tag == FMT_TAG_STRING && decoded_len > FMT_INLINE_VALUE_MAX)
        return set_long(reader, walk->batch, walk->col, &(struct long_source){.raw = raw, .quoted = quoted});
    return exec_batch_cell_set(reader->ctx, walk->batch, walk->col, &value);
}

/* One data record into the batch: CN_PENDING when the batch is full, with the record left for the next batch. */
static cn_status add_row(struct io_reader_state *reader, struct exec_batch *out, const uint8_t *bytes, uint32_t len)
{
    struct io_read_csv *csv = csv_of(reader);
    if (is_ttl(reader)) {
        struct io_nt_line line = {.mem = bytes, .len = len};
        return ttl_row(reader, out, &line, (cn_slice){bytes, len}, nullptr);
    }
    if (is_rdf(reader) || is_jsonl(reader)) {
        struct io_nt_line line = {.mem = bytes, .len = line_text(bytes, len)};
        return is_jsonl(reader) ? jsonl_row(reader, out, &line, (cn_slice){bytes, len}, nullptr)
                                : nt_row(reader, out, &line, (cn_slice){bytes, len}, nullptr);
    }
    CN_TRY(exec_batch_row_begin(out));
    val_ref sequence = {.tag = FMT_TAG_INTEGER, .u.i = (int64_t)row_of(reader, csv->record)};
    CN_TRY(exec_batch_cell_set(reader->ctx, out, 0, &sequence));
    struct field_walk walk = {.reader = reader, .batch = out};
    cn_status status = io_csv_fields(&csv->dialect, bytes, len, set_field, &walk);
    if (status == CN_OK && walk.col < csv->n_cols) {
        walk.reason = "fewer fields than columns";
        status = walk.code = CN_ERR_IMPORT_CORRUPT;
    }
    if (status != CN_OK) {
        exec_batch_row_abort(reader->ctx, out);
        if (walk.reason == nullptr) return status;
        CN_TRY(io_row_reject(reader, walk.code, row_of(reader, csv->record), walk.col + 1, csv->in_base + csv->rec_off, walk.reason,
                             (cn_slice){bytes, len}));
        reader->counts.rows_read++;
        return CN_OK;
    }
    status = exec_batch_row_end(reader->ctx, out);
    if (status == CN_PENDING && out->rows == 0)
        return io_row_error(reader, CN_ERR_IMPORT_LIMIT, row_of(reader, csv->record), 0, csv->in_base + csv->rec_off,
                            "row larger than a batch", (cn_slice){bytes, len});
    CN_TRY(status);
    reader->counts.rows_read++;
    reader->counts.rows_emitted++;
    return CN_OK;
}

static bool declarable(uint8_t tag)
{
    switch (tag) {
    case FMT_TAG_STRING:
    case FMT_TAG_INTEGER:
    case FMT_TAG_FLOAT:
    case FMT_TAG_TRUE:
    case FMT_TAG_DATE:
    case FMT_TAG_LOCAL_TIME:
    case FMT_TAG_TIME:
    case FMT_TAG_LOCAL_DATETIME:
    case FMT_TAG_DATETIME:
    case FMT_TAG_DURATION: return true;
    default: return false;
    }
}

static cn_status declared_types(struct io_reader_state *reader)
{
    const struct io_schema *schema = reader->options->schema;
    struct io_read_csv *csv = csv_of(reader);
    if (schema->n_columns > CSV_COLS_MAX)
        return base_error_set(reader->ctx->run.error, CN_ERR_IMPORT_LIMIT, 0, "more than 65,534 columns");
    csv->n_cols = (uint32_t)schema->n_columns;
    for (uint32_t i = 0; i < csv->n_cols; i++) {
        struct io_column column;
        CN_TRY(schema->column(schema->ctx, i, &column));
        uint8_t tag = column.tag == FMT_TAG_FALSE ? FMT_TAG_TRUE : column.tag;
        // An undeclared JSON Lines column takes each value as its JSON type; its keys are looked up by name.
        if (tag == FMT_TAG_NULL)
            tag = is_jsonl(reader) ? 0 : reader->options->all_text ? FMT_TAG_STRING : TAG_SAMPLED;
        else if (!declarable(tag))
            return base_error_set(reader->ctx->run.error, CN_ERR_UNSUPPORTED, 0,
                                  "column type is not available for CSV in this build");
        if (is_jsonl(reader)) {
            if (column.name.len > NAMES_BYTES)
                return base_error_set(reader->ctx->run.error, CN_ERR_IMPORT_LIMIT, 0,
                                      "column name longer than 8192 bytes");
            CN_TRY(io_csv_names_add(reader, column.name.ptr, (uint32_t)column.name.len));
            CN_TRY(col_set(reader, i, &(struct csv_col){.name_end = csv->names_len, .tag = tag}));
            continue;
        }
        CN_TRY(tag_set(reader, i, tag));
    }
    return CN_OK;
}

static cn_status needs_sample(struct io_reader_state *reader, bool *out)
{
    const struct io_read_csv *csv = &reader->u.csv;
    // JSON Lines samples only for its column names.
    *out = is_jsonl(reader) ? reader->options->schema == nullptr : !is_rdf(reader);
    if (reader->options->schema == nullptr || is_rdf(reader) || is_jsonl(reader)) return CN_OK;
    for (uint32_t i = 0; i < csv->n_cols; i++) {
        uint8_t tag = 0;
        CN_TRY(tag_get(reader, i, &tag));
        if ((tag & TAG_SAMPLED) != 0) return CN_OK;
    }
    *out = false;
    return CN_OK;
}

cn_status io_csv_open(struct io_reader_state *reader)
{
    struct io_read_csv *csv = csv_of(reader);
    const struct io_options *options = reader->options;
    struct base_error *error = reader->ctx->run.error;
    if (is_rdf(reader)) {
        if (options->schema != nullptr)
            return base_error_set(error, CN_ERR_ARGUMENT, 0, "RDF formats take no column types");
        // One field per line: no quotes, and a delimiter that UTF-8 never holds.
        csv->dialect = (struct io_csv_dialect){.delimiter = 0xFF};
        csv->n_cols = IO_NT_COLS;
        CN_TRY(tags_fill(reader, IO_NT_COLS, FMT_TAG_NULL));
        if (is_ttl(reader)) {
            CN_TRY(pc_array_open(&csv->cols, &reader->ctx->run, 1, PC_HINT_GROW));
            csv->cols_open = true;
            CN_TRY(io_ttl_open(reader));
        }
    } else if (is_jsonl(reader)) {
        csv->dialect = (struct io_csv_dialect){.delimiter = 0xFF};
    } else {
        CN_TRY(io_csv_dialect_from(options, reader->format, &csv->dialect, error));
    }
    if (options->encoding > IO_ENC_CP1252) return base_error_set(error, CN_ERR_ARGUMENT, 0, "unknown text encoding");
    csv->codec = options->outer_codec;
    if (csv->codec != IO_CODEC_NONE && csv->codec != IO_CODEC_GZIP && csv->codec != IO_CODEC_ZSTD)
        return base_error_set(error, CN_ERR_ARGUMENT, 0, "a text file is compressed with gzip or zstd only");
    bool ranged = reader->range.begin != 0 || reader->range.end != UINT64_MAX;
    if (ranged && (csv->codec != IO_CODEC_NONE || reader->src->read_at == nullptr))
        return base_error_set(error, CN_ERR_ARGUMENT, 0, "a range needs an uncompressed seekable source");
    if (ranged && is_doc(reader))
        return base_error_set(error, CN_ERR_ARGUMENT, 0, "a document is read whole, not by range");
    if (options->schema != nullptr) CN_TRY(declared_types(reader));
    bool sampling = false;
    CN_TRY(needs_sample(reader, &sampling));
    // A zstd source and a document are staged in temp first, so the sample and the rows read them again.
    const bool staging = csv->codec == IO_CODEC_ZSTD || is_doc(reader);
    if (sampling && !staging && reader->src->read_at == nullptr)
        return base_error_set(error, CN_ERR_ARGUMENT, 0, "sampling a stream source needs it staged as seekable first");
    csv->phase = staging ? CSV_STAGE : sampling ? CSV_SAMPLE : CSV_ROWS;
    if (csv->phase == CSV_ROWS) return start_pass(reader, reader->range.begin, reader->range.first_record);
    return csv->phase == CSV_SAMPLE ? start_pass(reader, 0, 0) : CN_OK;
}

/* The stage and the sample, each once, before the first row. */
static cn_status prelude(struct io_reader_state *reader)
{
    struct io_read_csv *csv = csv_of(reader);
    if (csv->phase == CSV_STAGE) {
        if (csv->codec == IO_CODEC_ZSTD) CN_TRY(stage(reader));
        if (is_doc(reader)) CN_TRY(doc_stage(reader));
        bool sampling = false;
        CN_TRY(needs_sample(reader, &sampling));
        csv->phase = sampling ? CSV_SAMPLE : CSV_ROWS;
        CN_TRY(start_pass(reader, 0, 0));
    }
    if (csv->phase == CSV_SAMPLE) {
        CN_TRY(sample(reader));
        csv->phase = CSV_ROWS;
        CN_TRY(start_pass(reader, reader->range.begin, reader->range.first_record));
    }
    return CN_OK;
}

enum : uint32_t { CSV_CHUNK = 16, CSV_COLUMNS = 32 };

struct plain_rows {
    uint64_t *seq;
    struct exec_batch *out;
    struct io_reader_state *reader;
    uint32_t stride;
    bool integers;
    uint64_t *values[CSV_COLUMNS];
    const uint8_t *input;
    uint64_t first;
    uint32_t rows;
    uint32_t cols;
    uint8_t delimiter;
    bool bad[EXEC_BATCH_ROWS_MAX / CSV_CHUNK];
};

static void plain_chunk(void *state, uint32_t part)
{
    struct plain_rows *data = state;
    uint32_t row = part * data->stride;
    const uint8_t *at = data->input + data->seq[row];
    for (; row < data->rows && row < (part + 1) * data->stride; row++) {
        data->seq[row] = data->first + row;
        for (uint32_t i = 0; i < data->cols; i++) {
            const uint8_t *start = at;
            uint8_t sep = i + 1 == data->cols ? '\n' : data->delimiter;
            while (*at != data->delimiter && *at != '\n') at++;
            uint64_t len = (uint64_t)(at - start);
            if (sep == '\n' && len && at[-1] == '\r') len--;
            if (*at != sep || !len) goto bad;
            if (!data->integers && memchr(start, '\r', len)) goto bad;
            if (data->integers) {
                int64_t value;
                if (!parse_int((cn_slice){start, len}, &value, (tags_of(data->reader)[i] & TAG_SAMPLED) != 0)) goto bad;
                data->values[i][row] = (uint64_t)value;
            } else {
                if (len > FMT_INLINE_VALUE_MAX) goto bad;
                val_ref value;
                const char *reason = nullptr;
                uint8_t tag = tags_of(data->reader)[i];
                if (field_value(data->reader, tag, (cn_slice){start, len}, (uint32_t)len, false, &value,
                                &reason) != CN_OK) goto bad;
                struct exec_cell *cell = &exec_col_cells(data->out, i + 1)[row];
                cell->tag = value.tag;
                cell->heap_off = 0;
                if (value.tag == FMT_TAG_STRING) {
                    cell->heap_off = data->out->heap_start + (uint32_t)(start - data->input);
                    cell->u.len = len;
                } else {
                    memcpy(cell->u.raw, value.u.raw, sizeof cell->u.raw);
                }
            }
            at++;
        }
    }
    return;
bad:
    data->bad[part] = true;
}

/* A chunk ends at a newline. A quoted field, blank, null or bad row leaves the cursor for the general parser. */
static bool plain_rows(struct io_reader_state *reader, struct exec_batch *out, bool integers)
{
    struct io_read_csv *csv = csv_of(reader);
    if (!csv->bom_checked || csv->header_left || csv->dialect.comment || reader->options->null_text.len ||
        (csv->dialect.quote && csv->dialect.quote != '"') || csv->n_cols == 0 || csv->n_cols > CSV_COLUMNS) return false;
    struct plain_rows data = {.out = out, .reader = reader, .integers = integers,
                            .stride = integers ? 256 : CSV_CHUNK, .seq = exec_col_fixed(out, 0), .input = window_at(reader, WIN_INPUT) + csv->rec_off,
                            .first = row_of(reader, csv->record), .cols = csv->n_cols, .delimiter = csv->dialect.delimiter};
    uint32_t bytes = 0;
    uint32_t avail = csv->in_len - csv->rec_off;
    while (data.rows < out->capacity) {
        const uint8_t *end = memchr(data.input + bytes, '\n', avail - bytes);
        if (end == nullptr) break;
        if (!integers && (uint32_t)(end - data.input) + 1 > MEM_SLAB_BYTES - out->heap_start) break;
        data.seq[data.rows++] = bytes;
        bytes = (uint32_t)(end - data.input) + 1;
    }
    if (data.rows < data.stride) return false;
    if (!integers && csv->dialect.quote && memchr(data.input, csv->dialect.quote, bytes)) return false;
    for (uint32_t i = 0; integers && i < data.cols; i++) data.values[i] = exec_col_fixed(out, i + 1);
    uint32_t parts = (data.rows + data.stride - 1) / data.stride;
    sch_parallel(reader->ctx->sch, parts, plain_chunk, &data);
    for (uint32_t i = 0; i < parts; i++) if (data.bad[i]) return false;
    for (uint32_t i = 0; i <= data.cols; i++) {
        uint64_t *bits = exec_col_valid(out, i);
        memset(bits, 0xff, data.rows / 64 * sizeof(*bits));
        if (data.rows % 64) bits[data.rows / 64] = (1ull << (data.rows % 64)) - 1;
    }
    if (!integers) {
        memcpy((uint8_t *)out + out->heap_start, data.input, bytes);
        out->heap_used = bytes;
    }
    out->rows = (uint16_t)data.rows;
    csv->rec_off += bytes;
    csv->record += data.rows;
    reader->counts.rows_read += data.rows;
    reader->counts.rows_emitted += data.rows;
    return true;
}

static cn_status csv_next(struct io_reader_state *reader, struct exec_batch *out)
{
    struct io_read_csv *csv = csv_of(reader);
    CN_TRY(prelude(reader));
    if (csv->phase == CSV_END) return CN_EOF;
    struct exec_col_def *defs = (struct exec_col_def *)window_at(reader, WIN_DEFS);
    uint32_t n_defs = csv->n_cols + 1 > EXEC_COLS_MAX ? EXEC_COLS_MAX - 1 : csv->n_cols + 1;
    defs[0] = (struct exec_col_def){.kind = EXEC_COL_FIXED8, .flags = FMT_TAG_INTEGER << EXEC_COL_TAG_SHIFT};
    bool plain = (reader->format == IO_FMT_CSV || reader->format == IO_FMT_TSV) && csv->n_cols <= CSV_COLUMNS;
    bool integers = plain;
    for (uint32_t i = 1; integers && i < n_defs; i++)
        integers = (tags_of(reader)[i - 1] & (uint8_t)~TAG_SAMPLED) == FMT_TAG_INTEGER;
    for (uint32_t i = 1; i < n_defs; i++) {
        defs[i] = integers ? defs[0] : (struct exec_col_def){.kind = EXEC_COL_CELL};
        defs[i].group = (uint16_t)i;
    }
    CN_TRY(exec_batch_init(out, defs, csv->n_cols + 1, reader->range.first_record, reader->batch_no));
    cn_status held = is_ttl(reader) && io_csv_ttl(reader)->is_held ? ttl_held(reader, out) : CN_OK;
    if (held != CN_PENDING) CN_TRY(held);
    while (held != CN_PENDING) {
        uint8_t found = 0;
        uint32_t len = 0;
        const char *reason = nullptr;
        cn_status status = next_record(reader, &found, &len, &reason);
        if (status == CN_EOF) {
            if (is_ttl(reader) && io_csv_ttl(reader)->in_block)
                return io_source_error(reader, CN_ERR_IMPORT_CORRUPT, csv->in_base + csv->rec_off,
                                       "the source ends inside a graph");
            csv->phase = CSV_END;
            break;
        }
        CN_TRY(status);
        if (plain && !out->rows && plain_rows(reader, out, integers)) break;
        if (found == CSV_LONG) {
            // Its fields go through temp after the batch so far is out, so a full batch never cuts it.
            if (out->rows > 0) break;
            status = long_record(reader, out);
            if (status == CN_PENDING) break;
            CN_TRY(status);
            continue;
        }
        const uint8_t *bytes = window_at(reader, WIN_INPUT) + csv->rec_off;
        if (found == IO_CSV_BAD)
            return io_row_error(reader, CN_ERR_IMPORT_CORRUPT, row_of(reader, csv->record), 0, csv->in_base + csv->rec_off + len,
                                reason, (cn_slice){bytes, len});
        if (found == IO_CSV_RECORD && !csv->header_left && !is_blank(reader, bytes, len)) {
            status = add_row(reader, out, bytes, len);
            if (status == CN_PENDING) break;
            CN_TRY(status);
        }
        if (is_ttl(reader)) io_csv_ttl(reader)->line += newlines(bytes, len);
        if (found == IO_CSV_RECORD) {
            csv->header_left = false;
            csv->record++;
        }
        csv->rec_off += len;
    }
    if (out->rows == 0) return CN_EOF;
    reader->batch_no++;
    return CN_OK;
}

cn_status io_csv_next(struct io_reader_state *reader, struct exec_batch *out)
{
    if (!is_jsonl(reader)) return csv_next(reader, out);
    CN_TRY(io_jsonl_open(reader));
    cn_status status = csv_next(reader, out);
    io_jsonl_close(reader);
    return status;
}

static cn_status csv_column(void *ctx, uint64_t index, struct io_column *out)
{
    struct io_reader_state *reader = ctx;
    struct io_read_csv *csv = csv_of(reader);
    if (index >= csv->n_cols) return CN_ERR_ARGUMENT;
    const struct io_schema *declared = reader->options->schema;
    if (is_rdf(reader)) {
        static const char *const names[] = {"s", "p", "o", "datatype", "lang", "g"};
        *out = (struct io_column){.name = {(const uint8_t *)names[index], strlen(names[index])}};
    } else if (declared != nullptr) {
        CN_TRY(declared->column(declared->ctx, index, out));
    } else if (csv->has_names) {
        struct csv_col entry = {0};
        struct csv_col previous = {0};
        CN_TRY(col_get(reader, (uint32_t)index, &entry));
        if (index > 0) CN_TRY(col_get(reader, (uint32_t)index - 1, &previous));
        uint32_t begin = index > 0 ? previous.name_end : 0;
        uint32_t len = entry.name_end - begin;
        uint8_t *name = window_at(reader, WIN_NAMES);
        if (csv->names_open)
            CN_TRY(pc_array_read_run(&csv->names, begin, len, name));
        else
            name += begin;
        *out = (struct io_column){.name = {name, len}};
    } else {
        char *made = (char *)window_at(reader, WIN_NAMES);
        int n = snprintf(made, NAMES_BYTES, "column%llu", (unsigned long long)index + 1);
        *out = (struct io_column){.name = {(const uint8_t *)made, (uint64_t)n}};
    }
    CN_TRY(tag_get(reader, (uint32_t)index, &out->tag));
    out->tag &= (uint8_t)~TAG_SAMPLED;
    out->flags = 0;
    return CN_OK;
}

cn_status io_csv_schema(struct io_reader_state *reader, struct io_schema *out)
{
    if (csv_of(reader)->phase < CSV_ROWS)
        return base_error_set(reader->ctx->run.error, CN_ERR_ARGUMENT, 0, "the schema is known after the first batch");
    *out = (struct io_schema){.n_columns = csv_of(reader)->n_cols, .column = csv_column, .ctx = reader};
    return CN_OK;
}

/* A held Turtle record's stream, in the window or, while parked, in the saved column area. */
static void ttl_drop_held(struct io_reader_state *reader)
{
    struct io_read_csv *csv = csv_of(reader);
    if (reader->window.ptr != nullptr) {
        if (io_csv_ttl(reader)->is_held) io_drop_saved(&reader->ctx->run, io_csv_ttl(reader)->held);
        return;
    }
    struct tmp_stream meta;
    struct io_ttl_state st;
    bool any = false;
    for (uint32_t i = 0; i < TMP_SAVED_BYTES; i++) any |= csv->meta_saved[i] != 0;
    if (!any || tmp_stream_load(&reader->ctx->run, csv->meta_saved, &meta) != CN_OK) return;
    uint32_t done = 0, got = 0;
    while (done < sizeof st && tmp_stream_read_at(&meta, WIN_TTL - WIN_TAGS + done, (uint8_t *)&st + done,
                                                  (uint32_t)sizeof st - done, &got) == CN_OK && got > 0)
        done += got;
    if (done == sizeof st && st.is_held) io_drop_saved(&reader->ctx->run, st.held);
    tmp_stream_save(&meta, csv->meta_saved);
}

void io_csv_close(struct io_reader_state *reader)
{
    struct io_read_csv *csv = csv_of(reader);
    if (is_ttl(reader)) ttl_drop_held(reader);
    if (csv->codec_open) io_codec_close(codec_of(reader));
    csv->codec_open = false;
    tmp_stream_drop(&csv->staged);
    meta_close(reader);
    io_drop_saved(&reader->ctx->run, csv->meta_saved);
}

cn_status io_csv_park(struct io_reader_state *reader)
{
    struct io_read_csv *csv = csv_of(reader);
    // A stream cannot be read again from the resume point; a staged zstd source can.
    if (reader->src->read_at == nullptr && (!from_staged(reader) || csv->phase < CSV_ROWS))
        return base_error_set(reader->ctx->run.error, CN_ERR_ARGUMENT, 0,
                              "a stream source must be made seekable before it can be parked");
    if (csv->codec_open) io_codec_close(codec_of(reader));
    csv->codec_open = false;
    if (csv->phase < CSV_ROWS) {
        // Inside the prelude: it runs again from the source's start.
        meta_close(reader);
        tmp_stream_drop(&csv->staged);
        *csv = (struct io_read_csv){.restart = true};
        return CN_OK;
    }
    csv->resume = csv->in_base + csv->rec_off;
    struct tmp_stream meta;
    cn_status status = tmp_stream_create(&reader->ctx->run, TMP_REWINDABLE, &meta);
    if (status == CN_OK) status = tmp_stream_append(&meta, (cn_slice){window_at(reader, WIN_TAGS), META_BYTES});
    if (status == CN_OK && !csv->names_open)
        status = tmp_stream_append(&meta, (cn_slice){window_at(reader, WIN_NAMES), csv->names_len});
    if (status == CN_OK && from_staged(reader)) {
        uint8_t staged[TMP_SAVED_BYTES];
        tmp_stream_save(&csv->staged, staged);
        status = tmp_stream_append(&meta, (cn_slice){staged, TMP_SAVED_BYTES});
    }
    if (status == CN_OK) status = tmp_stream_seal(&meta);
    if (status != CN_OK) {
        tmp_stream_drop(&meta);
        return status;
    }
    tmp_stream_save(&meta, csv->meta_saved);
    if (csv->cols_open) CN_TRY(pc_array_park(&csv->cols));
    if (csv->names_open) CN_TRY(pc_array_park(&csv->names));
    return CN_OK;
}

/* Back at resume: directly when the input is the source's own bytes, else by reading the pass again up to it. */
static cn_status resume_rows(struct io_reader_state *reader)
{
    struct io_read_csv *csv = csv_of(reader);
    uint64_t target = csv->resume;
    uint64_t record = csv->record;
    bool header_left = csv->header_left;
    bool bom_checked = csv->bom_checked;
    bool direct = csv->doc_staged || (reader->options->encoding == IO_ENC_UTF8 && csv->codec != IO_CODEC_GZIP);
    CN_TRY(start_pass(reader, direct ? target : reader->range.begin, record));
    while (csv->in_base + csv->in_len < target) {
        if (csv->in_eof) return CN_ERR_INTERNAL;
        csv->rec_off = csv->in_len;
        CN_TRY(pull(reader));
    }
    csv->rec_off = (uint32_t)(target - csv->in_base);
    csv->record = record;
    csv->header_left = header_left;
    csv->bom_checked = bom_checked;
    return CN_OK;
}

static cn_status read_all(struct tmp_stream *stream, uint64_t off, uint8_t *dst, uint32_t len)
{
    for (uint32_t done = 0, got = 0; done < len; done += got)
        CN_TRY(tmp_stream_read_at(stream, off + done, dst + done, len - done, &got));
    return CN_OK;
}

cn_status io_csv_unpark(struct io_reader_state *reader)
{
    struct io_read_csv *csv = csv_of(reader);
    if (csv->restart) {
        csv->restart = false;
        return io_csv_open(reader);
    }
    struct tmp_stream meta;
    CN_TRY(tmp_stream_load(&reader->ctx->run, csv->meta_saved, &meta));
    memset(csv->meta_saved, 0, TMP_SAVED_BYTES);
    uint8_t staged[TMP_SAVED_BYTES] = {0};
    uint64_t off = META_BYTES;
    cn_status status = read_all(&meta, 0, window_at(reader, WIN_TAGS), META_BYTES);
    if (status == CN_OK && !csv->names_open) {
        status = read_all(&meta, off, window_at(reader, WIN_NAMES), csv->names_len);
        off += csv->names_len;
    }
    if (status == CN_OK && from_staged(reader)) status = read_all(&meta, off, staged, TMP_SAVED_BYTES);
    tmp_stream_drop(&meta);
    CN_TRY(status);
    if (from_staged(reader)) CN_TRY(tmp_stream_load(&reader->ctx->run, staged, &csv->staged));
    if (csv->phase != CSV_ROWS) return CN_OK;
    if (csv->cols_open) CN_TRY(pc_array_unpark(&csv->cols, 2));
    if (csv->names_open) CN_TRY(pc_array_unpark(&csv->names, 2));
    return resume_rows(reader);
}
