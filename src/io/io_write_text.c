/* CSV and TSV rows, and N-Triples and N-Quads statements. A CSV string is always quoted, so an empty string and null
 * differ; the import reads the file back exactly when it is given the column types. An RDF value that is not a term
 * is written as the typed literal the import turns back into it. */
#include <string.h>

#include "io_write.h"
#include "store.h"

#define XSD "http://www.w3.org/2001/XMLSchema#"

enum text_mode : uint8_t { TEXT_RAW, TEXT_CSV_QUOTED, TEXT_TSV, TEXT_NT_STRING, TEXT_NT_IRI };

struct text_sink {
    struct val_sink base;
    struct io_write_state *w;
    uint64_t n;
    uint8_t mode;
    bool bad; /* a byte that has no place in an unquoted TSV field or in an IRI */
};

static cn_status put_cstr(struct io_write_state *w, const char *text)
{
    return io_write_put(w, (const uint8_t *)text, strlen(text));
}

static cn_status put_byte(struct io_write_state *w, uint8_t byte)
{
    return io_write_put(w, &byte, 1);
}

static cn_status nt_escape(struct io_write_state *w, uint8_t byte)
{
    const char *esc = byte == '"' ? "\\\"" : byte == '\\' ? "\\\\" : byte == '\n' ? "\\n" : byte == '\r' ? "\\r" : nullptr;
    return esc != nullptr ? put_cstr(w, esc) : put_byte(w, byte);
}

static cn_status text_write(struct val_sink *base, const uint8_t *bytes, uint32_t n)
{
    struct text_sink *sink = (struct text_sink *)(void *)base;
    struct io_write_state *w = sink->w;
    sink->n += n;
    switch (sink->mode) {
    case TEXT_RAW: return io_write_put(w, bytes, n);
    case TEXT_TSV:
        for (uint32_t i = 0; i < n; i++)
            sink->bad |= bytes[i] == w->dialect.delimiter || bytes[i] == '\n' || bytes[i] == '\r';
        return io_write_put(w, bytes, n);
    case TEXT_CSV_QUOTED:
        for (uint32_t i = 0; i < n; i++) {
            if (bytes[i] == w->dialect.quote || bytes[i] == w->dialect.escape) CN_TRY(put_byte(w, w->dialect.escape));
            CN_TRY(put_byte(w, bytes[i]));
        }
        return CN_OK;
    case TEXT_NT_IRI:
        // The import refuses these in an IRI, escaped or not.
        for (uint32_t i = 0; i < n; i++) sink->bad |= bytes[i] <= 0x20 || strchr("<>\"{}|^`\\", bytes[i]) != nullptr;
        return io_write_put(w, bytes, n);
    default:
        for (uint32_t i = 0; i < n; i++) CN_TRY(nt_escape(w, bytes[i]));
        return CN_OK;
    }
}

/* The bytes of a string, an IRI or their large form, through sink. */
static cn_status text_bytes(struct io_write_state *w, const val_ref *v, struct text_sink *sink)
{
    if (v->tag != FMT_TAG_LOB_REF) return text_write(&sink->base, v->u.s.ptr, (uint32_t)v->u.s.len);
    struct val_reader reader;
    CN_TRY(val_reader_open(&reader, v, &w->ctx->run));
    uint8_t piece[2048];
    for (;;) {
        uint32_t got = 0;
        cn_status status = val_reader_read(&reader, piece, sizeof piece, &got);
        if (status == CN_EOF || (status == CN_OK && got == 0)) return CN_OK;
        CN_TRY(status);
        CN_TRY(text_write(&sink->base, piece, got));
    }
}

static uint8_t inner_tag(const val_ref *v)
{
    if (v->tag != FMT_TAG_LOB_REF) return v->tag;
    lob_loc loc;
    memcpy(&loc, v->u.raw, sizeof loc);
    return loc.lob.inner_tag;
}

static cn_status raw_text(struct io_write_state *w, const val_ref *v)
{
    struct text_sink sink = {.base.write = text_write, .w = w, .mode = TEXT_RAW};
    return val_text(v, VAL_TEXT_PLAIN, &sink.base);
}

/* CSV */

static cn_status csv_string(struct io_write_state *w, const val_ref *v)
{
    if (w->dialect.quote == 0) {
        struct text_sink sink = {.base.write = text_write, .w = w, .mode = TEXT_TSV};
        CN_TRY(text_bytes(w, v, &sink));
        bool null_like = sink.n == 0 ? w->null_text.len == 0
                                     : sink.n == w->null_text.len && v->tag == FMT_TAG_STRING &&
                                           memcmp(v->u.s.ptr, w->null_text.ptr, sink.n) == 0;
        if (sink.bad) return io_write_lossy(w, "holds a tab or a line break, which an unquoted field cannot hold");
        if (null_like) return io_write_lossy(w, "holds a string that reads back as null");
        return CN_OK;
    }
    struct text_sink sink = {.base.write = text_write, .w = w, .mode = TEXT_CSV_QUOTED};
    CN_TRY(put_byte(w, w->dialect.quote));
    CN_TRY(text_bytes(w, v, &sink));
    return put_byte(w, w->dialect.quote);
}

static cn_status csv_value(struct io_write_state *w, const val_ref *v)
{
    switch (v->tag) {
    case FMT_TAG_NULL:
    case FMT_TAG_UNBOUND: return io_write_put(w, w->null_text.ptr, w->null_text.len);
    case FMT_TAG_TRUE: return put_cstr(w, "true");
    case FMT_TAG_FALSE: return put_cstr(w, "false");
    case FMT_TAG_INTEGER:
    case FMT_TAG_FLOAT:
    case FMT_TAG_DATE:
    case FMT_TAG_LOCAL_TIME:
    case FMT_TAG_TIME:
    case FMT_TAG_LOCAL_DATETIME:
    case FMT_TAG_DATETIME:
    case FMT_TAG_DURATION: return raw_text(w, v);
    case FMT_TAG_STRING: return csv_string(w, v);
    case FMT_TAG_LOB_REF:
        if (inner_tag(v) == FMT_TAG_STRING) return csv_string(w, v);
        break;
    default: break;
    }
    return io_write_lossy(w, "holds a value of a type CSV cannot hold");
}

static cn_status csv_header(struct io_write_state *w)
{
    for (uint32_t i = 0; i < w->n_cols; i++) {
        struct io_column column = {0};
        CN_TRY(w->schema->column(w->schema->ctx, i, &column));
        if (i > 0) CN_TRY(put_byte(w, w->dialect.delimiter));
        val_ref name = {.tag = FMT_TAG_STRING, .u.s = column.name};
        w->col = i;
        CN_TRY(csv_string(w, &name));
    }
    return put_byte(w, '\n');
}

/* N-Triples and N-Quads */

static cn_status nt_iri(struct io_write_state *w, const val_ref *v)
{
    struct text_sink sink = {.base.write = text_write, .w = w, .mode = TEXT_NT_IRI};
    CN_TRY(put_byte(w, '<'));
    CN_TRY(text_bytes(w, v, &sink));
    if (sink.bad) return io_write_lossy(w, "holds an IRI with a character N-Triples cannot hold");
    return put_byte(w, '>');
}

static cn_status nt_quoted(struct io_write_state *w, const val_ref *v)
{
    struct text_sink sink = {.base.write = text_write, .w = w, .mode = TEXT_NT_STRING};
    CN_TRY(put_byte(w, '"'));
    CN_TRY(text_bytes(w, v, &sink));
    return put_byte(w, '"');
}

/* An RDF literal: its lexical form, then its language tag or datatype IRI from graph 0's dictionary. */
static cn_status nt_literal(struct io_write_state *w, const val_ref *v)
{
    if (v->tag == FMT_TAG_LOB_REF) return io_write_lossy(w, "holds an RDF literal above 1,000 bytes");
    base_cursor cur = {v->u.s.ptr, v->u.s.ptr + v->u.s.len};
    uint64_t lex_len = 0, lang_len = 0, datatype = 0;
    if (!base_rd_leb128(&cur, &lex_len) || base_cursor_remaining(&cur) < lex_len) return CN_ERR_CORRUPT_TEMP;
    const val_ref lex = {.tag = FMT_TAG_STRING, .u.s = {cur.p, lex_len}};
    cur.p += lex_len;
    if (!base_rd_u64le(&cur, &datatype) || !base_rd_leb128(&cur, &lang_len) ||
        base_cursor_remaining(&cur) != lang_len + 1)
        return CN_ERR_CORRUPT_TEMP;
    if (cur.p[lang_len] != FMT_DIR_NONE) return io_write_lossy(w, "holds a literal with a base direction");
    CN_TRY(nt_quoted(w, &lex));
    if (lang_len > 0) {
        CN_TRY(put_byte(w, '@'));
        return io_write_put(w, cur.p, lang_len);
    }
    if (w->ctx->txn == nullptr) return CN_ERR_INTERNAL;
    uint8_t buf[FMT_INLINE_VALUE_MAX + 1];
    val_ref iri;
    CN_TRY(store_term_value(w->ctx->txn, 0, datatype, buf, &iri));
    CN_TRY(put_cstr(w, "^^"));
    return nt_iri(w, &iri);
}

struct capture {
    struct val_sink base;
    uint8_t text[96];
    uint32_t len;
};

static cn_status capture_write(struct val_sink *base, const uint8_t *bytes, uint32_t n)
{
    struct capture *c = (struct capture *)(void *)base;
    if (n > sizeof c->text - c->len) return CN_ERR_INTERNAL;
    memcpy(c->text + c->len, bytes, n);
    c->len += n;
    return CN_OK;
}

static cn_status typed_end(struct io_write_state *w, const char *type)
{
    CN_TRY(put_cstr(w, "\"^^<" XSD));
    CN_TRY(put_cstr(w, type));
    return put_byte(w, '>');
}

/* A duration's text with every part signed: all parts negative give one leading sign, mixed signs no XSD form. */
static bool duration_xsd(struct capture *c)
{
    uint32_t numbers = 0, negative = 0, out = 0;
    for (uint32_t i = 0; i < c->len; i++) {
        bool starts = (c->text[i] >= '0' && c->text[i] <= '9') && (i == 0 || c->text[i - 1] < '0' || c->text[i - 1] > '9') &&
                      (i == 0 || c->text[i - 1] != '.');
        if (starts) numbers++, negative += i > 0 && c->text[i - 1] == '-';
    }
    if (negative == 0) return true;
    if (negative != numbers) return false;
    for (uint32_t i = 0; i < c->len; i++)
        if (c->text[i] != '-') c->text[out++] = c->text[i];
    memmove(c->text + 1, c->text, out);
    c->text[0] = '-';
    c->len = out + 1;
    return true;
}

/* A native value as the typed literal the import reads back as that value. */
static cn_status nt_typed(struct io_write_state *w, const val_ref *v)
{
    const char *type = nullptr;
    switch (v->tag) {
    case FMT_TAG_INTEGER: type = "integer"; break;
    case FMT_TAG_FLOAT: type = "double"; break;
    case FMT_TAG_TRUE:
    case FMT_TAG_FALSE: type = "boolean"; break;
    case FMT_TAG_DATE: type = "date"; break;
    case FMT_TAG_LOCAL_TIME:
    case FMT_TAG_TIME: type = "time"; break;
    case FMT_TAG_LOCAL_DATETIME:
    case FMT_TAG_DATETIME: type = "dateTime"; break;
    case FMT_TAG_DURATION: type = "duration"; break;
    case FMT_TAG_DECIMAL: {
        struct text_sink sink = {.base.write = text_write, .w = w, .mode = TEXT_RAW};
        CN_TRY(put_byte(w, '"'));
        CN_TRY(val_dec_text(v, &sink.base));
        return typed_end(w, "decimal");
    }
    default: return io_write_lossy(w, "holds a value that is not an RDF term");
    }
    struct capture c = {.base.write = capture_write};
    CN_TRY(val_text(v, VAL_TEXT_PLAIN, &c.base));
    if (v->tag == FMT_TAG_FLOAT && c.len >= 8 && memcmp(c.text + c.len - 8, "Infinity", 8) == 0)
        memcpy(c.text + c.len - 8, "INF", 3), c.len -= 5;
    if (memchr(c.text, '[', c.len) != nullptr || (c.len > 0 && c.text[0] == '+'))
        return io_write_lossy(w, "holds a temporal value XSD cannot hold");
    if (v->tag == FMT_TAG_DURATION && !duration_xsd(&c))
        return io_write_lossy(w, "holds a duration whose parts have different signs");
    CN_TRY(put_byte(w, '"'));
    CN_TRY(io_write_put(w, c.text, c.len));
    return typed_end(w, type);
}

/* One term: subject (0), predicate (1), object (2) or graph (3). */
static cn_status nt_term(struct io_write_state *w, const val_ref *v, uint32_t place)
{
    uint8_t tag = inner_tag(v);
    if (tag == FMT_TAG_IRI) return nt_iri(w, v);
    if (tag == FMT_TAG_BLANK_NODE && place != 1) return raw_text(w, v);
    if (place == 2 && tag == FMT_TAG_RDF_LITERAL) return nt_literal(w, v);
    if (place == 2 && tag == FMT_TAG_STRING) return nt_quoted(w, v);
    if (place == 2 && v->tag != FMT_TAG_LOB_REF && v->tag != FMT_TAG_NULL && v->tag != FMT_TAG_UNBOUND)
        return nt_typed(w, v);
    return io_write_lossy(w, place == 1 ? "holds a predicate that is not an IRI"
                         : place == 2 ? "holds an object that is not an RDF term"
                                      : "holds a subject that is not an IRI or a blank node");
}

static cn_status nt_row(struct io_write_state *w, const struct exec_batch *batch, uint32_t row)
{
    for (uint32_t col = 0; col < w->n_cols; col++) {
        uint8_t buf[FMT_INLINE_VALUE_MAX];
        val_ref v;
        w->col = col;
        CN_TRY(exec_cell_read(w->ctx, batch, col, row, buf, &v));
        // The default graph is a statement without a graph term.
        if (col == 3 && (v.tag == FMT_TAG_NULL || v.tag == FMT_TAG_UNBOUND)) break;
        if (col == 3 && inner_tag(&v) != FMT_TAG_IRI && inner_tag(&v) != FMT_TAG_BLANK_NODE)
            return io_write_lossy(w, "holds a graph that is not an IRI or a blank node");
        if (col > 0) CN_TRY(put_byte(w, ' '));
        CN_TRY(nt_term(w, &v, col));
    }
    return put_cstr(w, " .\n");
}

static cn_status csv_row(struct io_write_state *w, const struct exec_batch *batch, uint32_t row)
{
    for (uint32_t col = 0; col < w->n_cols; col++) {
        uint8_t buf[FMT_INLINE_VALUE_MAX];
        val_ref v;
        w->col = col;
        if (col > 0) CN_TRY(put_byte(w, w->dialect.delimiter));
        CN_TRY(exec_cell_read(w->ctx, batch, col, row, buf, &v));
        CN_TRY(csv_value(w, &v));
    }
    return put_byte(w, '\n');
}

uint32_t io_write_text_tags(uint8_t format)
{
    const uint32_t temporal = 1u << FMT_TAG_DATE | 1u << FMT_TAG_LOCAL_TIME | 1u << FMT_TAG_TIME |
                              1u << FMT_TAG_LOCAL_DATETIME | 1u << FMT_TAG_DATETIME | 1u << FMT_TAG_DURATION;
    const uint32_t scalars = 1u << FMT_TAG_TRUE | 1u << FMT_TAG_FALSE | 1u << FMT_TAG_INTEGER | 1u << FMT_TAG_FLOAT |
                             1u << FMT_TAG_STRING | temporal | 1u << FMT_TAG_UNBOUND;
    if (format == IO_FMT_CSV || format == IO_FMT_TSV) return scalars;
    return scalars | 1u << FMT_TAG_DECIMAL | 1u << FMT_TAG_IRI | 1u << FMT_TAG_BLANK_NODE | 1u << FMT_TAG_RDF_LITERAL;
}

cn_status io_write_text_open(struct io_write_state *w)
{
    return (w->format == IO_FMT_CSV || w->format == IO_FMT_TSV) && w->header ? csv_header(w) : CN_OK;
}

cn_status io_write_text_row(struct io_write_state *w, const struct exec_batch *batch, uint32_t row)
{
    return w->format == IO_FMT_CSV || w->format == IO_FMT_TSV ? csv_row(w, batch, row) : nt_row(w, batch, row);
}
