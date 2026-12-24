/* CSV and TSV rows; the RDF formats: N-Triples, N-Quads, Turtle and TriG statements, RDF/XML descriptions and expanded
 * JSON-LD node objects; and whole graphs as GraphML or CSV pairs. A CSV string is always quoted, so an empty string and
 * null differ; the import reads the file back exactly when it is given the column types. An RDF value that is not a
 * term is written as the typed literal that the import turns back into it. */
#include <stdio.h>
#include <string.h>

#include "io_read.h"
#include "io_write.h"
#include "store.h"
#include "tmp.h"

#define XSD "http://www.w3.org/2001/XMLSchema#"

#define RDF_NS "http://www.w3.org/1999/02/22-rdf-syntax-ns#"

enum text_mode : uint8_t {
    TEXT_RAW,
    TEXT_CSV_QUOTED,
    TEXT_TSV,
    TEXT_CSV_MATCH,
    TEXT_NT_STRING,
    TEXT_NT_IRI,
    TEXT_XML,
    TEXT_JSON,
    TEXT_HEX
};

struct text_sink {
    struct val_sink base;
    struct io_write_state *w;
    uint64_t n;
    uint8_t mode;
    bool different;
    bool bad;        /* a byte that has no place in an unquoted TSV field, an IRI or XML */
    uint8_t prev[2]; /* XML: the last two bytes, to find U+FFFE and U+FFFF */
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
    const char *esc = byte == '"'    ? "\\\""
                      : byte == '\\' ? "\\\\"
                      : byte == '\n' ? "\\n"
                      : byte == '\r' ? "\\r"
                                     : nullptr;
    return esc != nullptr ? put_cstr(w, esc) : put_byte(w, byte);
}

static cn_status xml_byte(struct text_sink *sink, uint8_t byte)
{
    static const char *const refs[] = {['&'] = "&amp;", ['<'] = "&lt;", ['>'] = "&gt;", ['"'] = "&quot;",
                                       [9] = "&#9;",    [10] = "&#10;", [13] = "&#13;"};
    // XML 1.0 has no other control character, and neither U+FFFE nor U+FFFF (EF BF BE, EF BF BF).
    sink->bad |= (byte < 0x20 && refs[byte] == nullptr) ||
                 ((byte == 0xBE || byte == 0xBF) && sink->prev[0] == 0xEF && sink->prev[1] == 0xBF);
    sink->prev[0] = sink->prev[1];
    sink->prev[1] = byte;
    if (byte < sizeof refs / sizeof refs[0] && refs[byte] != nullptr) return put_cstr(sink->w, refs[byte]);
    return put_byte(sink->w, byte);
}

static cn_status json_byte(struct io_write_state *w, uint8_t byte)
{
    static const char hex[] = "0123456789abcdef";
    if (byte == '"' || byte == '\\') {
        const uint8_t pair[2] = {'\\', byte};
        return io_write_put(w, pair, 2);
    }
    if (byte >= 0x20) return put_byte(w, byte);
    const uint8_t code[6] = {'\\', 'u', '0', '0', (uint8_t)hex[byte >> 4], (uint8_t)hex[byte & 15]};
    return io_write_put(w, code, sizeof code);
}

static cn_status text_write(struct val_sink *base, const uint8_t *bytes, uint32_t n)
{
    struct text_sink *sink = (struct text_sink *)(void *)base;
    struct io_write_state *w = sink->w;
    sink->n += n;
    switch (sink->mode) {
    case TEXT_XML:
        for (uint32_t i = 0; i < n; i++) CN_TRY(xml_byte(sink, bytes[i]));
        return CN_OK;
    case TEXT_JSON:
        for (uint32_t i = 0; i < n; i++) CN_TRY(json_byte(w, bytes[i]));
        return CN_OK;
    case TEXT_RAW: return io_write_put(w, bytes, n);
    case TEXT_HEX:
        for (uint32_t i = 0; i < n; i++) {
            static const char hex[] = "0123456789abcdef";
            const uint8_t pair[2] = {(uint8_t)hex[bytes[i] >> 4], (uint8_t)hex[bytes[i] & 15]};
            CN_TRY(io_write_put(w, pair, 2));
        }
        return CN_OK;
    case TEXT_CSV_MATCH:
    case TEXT_TSV:
        if (!sink->different) {
            bool same;
            CN_TRY(io_csv_match(&w->null_text, sink->n - n, (cn_slice){bytes, n}, &same));
            sink->different = !same;
        }
        for (uint32_t i = 0; i < n; i++)
            sink->bad |= bytes[i] == w->dialect.delimiter || bytes[i] == '\n' || bytes[i] == '\r' ||
                         (w->dialect.quote != 0 && bytes[i] == w->dialect.quote);
        return sink->mode == TEXT_CSV_MATCH ? CN_OK : io_write_put(w, bytes, n);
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

/* Gives the bytes of a string, an IRI or their large form to sink. */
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

/* The text of a number, a boolean or a temporal value, which fits in text. */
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

/* CSV */

/* A field written through sink between field_open and field_close: quoted when the dialect has a quote, else
 * unquoted, and then refused when the import would not read it back. */
static cn_status field_open(struct io_write_state *w, struct text_sink *sink)
{
    *sink = (struct text_sink){.base.write = text_write, .w = w, .mode = w->dialect.quote ? TEXT_CSV_QUOTED : TEXT_TSV};
    return w->dialect.quote ? put_byte(w, w->dialect.quote) : CN_OK;
}

static cn_status field_close(struct io_write_state *w, const struct text_sink *sink)
{
    if (w->dialect.quote) return put_byte(w, w->dialect.quote);
    if (sink->bad) return io_write_lossy(w, "holds the delimiter or a line break, which an unquoted field cannot hold");
    if (sink->n == 0 || (sink->n == w->null_text.len && !sink->different))
        return io_write_lossy(w, "holds a value that reads back as null");
    return CN_OK;
}

static cn_status csv_string(struct io_write_state *w, const val_ref *v)
{
    struct text_sink sink;
    CN_TRY(field_open(w, &sink));
    CN_TRY(text_bytes(w, v, &sink));
    return field_close(w, &sink);
}

static cn_status csv_null(struct io_write_state *w, bool validate)
{
    uint8_t buf[1024];
    for (uint64_t off = 0; off < w->null_text.len;) {
        uint32_t got = 0;
        CN_TRY(w->null_text.read_at(&w->null_text, off, buf, sizeof buf, &got));
        if (got == 0) return CN_ERR_INTERNAL;
        if (validate) {
            for (uint32_t i = 0; i < got; i++) {
                uint8_t c = buf[i];
                if (c == w->dialect.delimiter || c == '\r' || c == '\n' ||
                    (c && (c == w->dialect.quote || c == w->dialect.escape)))
                    return base_error_set(w->ctx->run.error, CN_ERR_ARGUMENT, 0, "invalid CSV null_text");
            }
        } else {
            CN_TRY(io_write_put(w, buf, got));
        }
        off += got;
    }
    return CN_OK;
}

static cn_status csv_value(struct io_write_state *w, const val_ref *v)
{
    switch (v->tag) {
    case FMT_TAG_NULL:
    case FMT_TAG_UNBOUND: return csv_null(w, false);
    case FMT_TAG_TRUE:
    case FMT_TAG_FALSE:
    case FMT_TAG_INTEGER:
    case FMT_TAG_FLOAT:
    case FMT_TAG_DATE:
    case FMT_TAG_LOCAL_TIME:
    case FMT_TAG_TIME:
    case FMT_TAG_LOCAL_DATETIME:
    case FMT_TAG_DATETIME:
    case FMT_TAG_DURATION: {
        // Bare unless its text holds the delimiter, a quote or a line break, or reads back as null.
        struct capture text = {.base.write = capture_write};
        CN_TRY(val_text(v, VAL_TEXT_PLAIN, &text.base));
        struct text_sink check = {.base.write = text_write, .w = w, .mode = TEXT_CSV_MATCH};
        CN_TRY(text_write(&check.base, text.text, text.len));
        if (!check.bad && (check.different || check.n != w->null_text.len)) return io_write_put(w, text.text, text.len);
        struct text_sink sink;
        CN_TRY(field_open(w, &sink));
        CN_TRY(text_write(&sink.base, text.text, text.len));
        return field_close(w, &sink);
    }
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

/* RDF terms. A term is read into its parts once, then each format writes them: an IRI, a blank node label, or a
 * literal's lexical form with its language or datatype. Every part is a source read in pieces, so a term of any length
 * can be written. */

enum rdf_kind : uint8_t { RDF_IRI = 1, RDF_BLANK, RDF_STRING, RDF_LITERAL, RDF_NATIVE };

/* The encoding of a large RDF literal, read where it lies. */
struct lob_src {
    struct buf_pool *pool;
    lob_loc loc;
};

struct rdf_term {
    struct base_src text; /* the IRI, the label, the string or the lexical form, in [from, to) */
    uint64_t from, to;
    uint64_t lang_at, lang_to; /* RDF_LITERAL: its language tag in text, empty when it has none */
    val_ref value;             /* RDF_NATIVE: the value; a decimal's text is written from it */
    val_ref datatype;          /* RDF_LITERAL without a language: its datatype IRI */
    const char *xsd;           /* RDF_NATIVE: its XSD datatype's local name */
    struct val_reader reader;
    struct lob_src lob;
    struct capture native;
    uint8_t dt_buf[FMT_INLINE_VALUE_MAX + 1];
    uint8_t kind;
};

static cn_status lob_src_read(const struct base_src *src, uint64_t off, uint8_t *dst, uint32_t cap, uint32_t *n)
{
    const struct lob_src *lob = src->ctx;
    const uint64_t left = src->len - off;
    *n = 0;
    if (left == 0) return CN_OK;
    return lob_read(lob->pool, nullptr, &lob->loc, off, dst, left < cap ? (uint32_t)left : cap, n);
}

/* Bytes [from, to) of src through sink. */
static cn_status src_put(const struct base_src *src, uint64_t from, uint64_t to, struct val_sink *sink)
{
    uint8_t piece[2048];
    while (from < to) {
        uint32_t got = 0;
        CN_TRY(src->read_at(src, from, piece, to - from < sizeof piece ? (uint32_t)(to - from) : sizeof piece, &got));
        if (got == 0) return CN_ERR_CORRUPT_TEMP;
        CN_TRY(sink->write(sink, piece, got));
        from += got;
    }
    return CN_OK;
}

/* Writes bytes [from, to) of src in a mode; *bad is set when a byte has no place there. */
static cn_status src_text(struct io_write_state *w, const struct base_src *src, uint64_t from, uint64_t to,
                          uint8_t mode, bool *bad)
{
    struct text_sink sink = {.base.write = text_write, .w = w, .mode = mode};
    CN_TRY(src_put(src, from, to, &sink.base));
    if (bad != nullptr) *bad = sink.bad;
    return CN_OK;
}

static cn_status src_read(const struct base_src *src, uint64_t off, uint8_t *dst, uint32_t n)
{
    for (uint32_t done = 0; done < n;) {
        uint32_t got = 0;
        CN_TRY(src->read_at(src, off + done, dst + done, n - done, &got));
        if (got == 0) return CN_ERR_CORRUPT_TEMP;
        done += got;
    }
    return CN_OK;
}

/* A literal: its lexical form, datatype id, language tag and direction, read in place in its encoding. */
static cn_status literal_read(struct io_write_state *w, const val_ref *v, struct rdf_term *t)
{
    if (v->tag == FMT_TAG_LOB_REF) {
        memcpy(&t->lob.loc, v->u.raw, sizeof t->lob.loc);
        t->lob.pool = w->ctx->run.pool;
        t->text = (struct base_src){t->lob.loc.lob.len, lob_src_read, &t->lob};
    } else {
        t->text = base_src_slice(&v->u.s);
    }
    const uint64_t len = t->text.len;
    uint8_t head[18];
    uint64_t lex_len = 0, lang_len = 0, datatype = 0;
    CN_TRY(src_read(&t->text, 0, head, len < 10 ? (uint32_t)len : 10));
    base_cursor cur = {head, head + (len < 10 ? len : 10)};
    if (!base_rd_leb128(&cur, &lex_len) || lex_len > len) return CN_ERR_CORRUPT_TEMP;
    t->from = (uint64_t)(cur.p - head);
    t->to = t->from + lex_len;
    const uint64_t tail = len - t->to;
    if (tail < 10) return CN_ERR_CORRUPT_TEMP;
    CN_TRY(src_read(&t->text, t->to, head, tail < sizeof head ? (uint32_t)tail : sizeof head));
    cur = (base_cursor){head, head + (tail < sizeof head ? tail : sizeof head)};
    if (!base_rd_u64le(&cur, &datatype) || !base_rd_leb128(&cur, &lang_len)) return CN_ERR_CORRUPT_TEMP;
    t->lang_at = t->to + (uint64_t)(cur.p - head);
    t->lang_to = t->lang_at + lang_len;
    if (t->lang_to + 1 != len) return CN_ERR_CORRUPT_TEMP;
    uint8_t direction = 0;
    CN_TRY(src_read(&t->text, t->lang_to, &direction, 1));
    if (direction != FMT_DIR_NONE) return io_write_lossy(w, "holds a literal with a base direction");
    if (lang_len > 0) return CN_OK;
    if (w->ctx->txn == nullptr) return CN_ERR_INTERNAL;
    return store_term_value(w->ctx->txn, 0, datatype, t->dt_buf, &t->datatype);
}

/* Rewrites a duration's text in which every part is signed: when all parts are negative it takes one leading sign, and
 * mixed signs have no XSD form. */
static bool duration_xsd(struct capture *c)
{
    uint32_t numbers = 0, negative = 0, out = 0;
    for (uint32_t i = 0; i < c->len; i++) {
        bool starts = (c->text[i] >= '0' && c->text[i] <= '9') &&
                      (i == 0 || c->text[i - 1] < '0' || c->text[i - 1] > '9') && (i == 0 || c->text[i - 1] != '.');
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

/* A native value, as the typed literal that the import reads back as that value. */
static cn_status native_read(struct io_write_state *w, const val_ref *v, struct rdf_term *t)
{
    t->value = *v;
    switch (v->tag) {
    case FMT_TAG_INTEGER: t->xsd = "integer"; break;
    case FMT_TAG_FLOAT: t->xsd = "double"; break;
    case FMT_TAG_TRUE:
    case FMT_TAG_FALSE: t->xsd = "boolean"; break;
    case FMT_TAG_DATE: t->xsd = "date"; break;
    case FMT_TAG_LOCAL_TIME:
    case FMT_TAG_TIME: t->xsd = "time"; break;
    case FMT_TAG_LOCAL_DATETIME:
    case FMT_TAG_DATETIME: t->xsd = "dateTime"; break;
    case FMT_TAG_DURATION: t->xsd = "duration"; break;
    case FMT_TAG_DECIMAL: t->xsd = "decimal"; return CN_OK;
    default: return io_write_lossy(w, "holds a value that is not an RDF term");
    }
    struct capture *c = &t->native;
    *c = (struct capture){.base.write = capture_write};
    CN_TRY(val_text(v, VAL_TEXT_PLAIN, &c->base));
    if (v->tag == FMT_TAG_FLOAT && c->len >= 8 && memcmp(c->text + c->len - 8, "Infinity", 8) == 0)
        memcpy(c->text + c->len - 8, "INF", 3), c->len -= 5;
    if (memchr(c->text, '[', c->len) != nullptr || (c->len > 0 && c->text[0] == '+'))
        return io_write_lossy(w, "holds a temporal value XSD cannot hold");
    if (v->tag == FMT_TAG_DURATION && !duration_xsd(c))
        return io_write_lossy(w, "holds a duration whose parts have different signs");
    const cn_slice text = {c->text, c->len};
    t->text = base_src_slice(&text);
    t->to = c->len;
    return CN_OK;
}

/* One term: subject (0), predicate (1), object (2) or graph (3). The term must stay where it is while it is written,
 * since its sources point into it. */
static cn_status term_read(struct io_write_state *w, const val_ref *v, uint32_t place, struct rdf_term *t)
{
    const uint8_t tag = inner_tag(v);
    t->from = t->to = t->lang_at = t->lang_to = 0;
    if (tag == FMT_TAG_IRI || (tag == FMT_TAG_STRING && place == 2)) {
        t->kind = tag == FMT_TAG_IRI ? RDF_IRI : RDF_STRING;
        CN_TRY(val_src_open(&t->text, &t->reader, v, &w->ctx->run));
        t->to = t->text.len;
        return CN_OK;
    }
    if (tag == FMT_TAG_BLANK_NODE && place != 1) {
        t->kind = RDF_BLANK;
        t->native = (struct capture){.base.write = capture_write};
        CN_TRY(val_text(v, VAL_TEXT_PLAIN, &t->native.base));
        const cn_slice text = {t->native.text, t->native.len};
        t->text = base_src_slice(&text);
        t->to = t->native.len;
        return CN_OK;
    }
    if (place == 2 && tag == FMT_TAG_RDF_LITERAL) {
        t->kind = RDF_LITERAL;
        return literal_read(w, v, t);
    }
    if (place == 2 && v->tag != FMT_TAG_LOB_REF && v->tag != FMT_TAG_NULL && v->tag != FMT_TAG_UNBOUND) {
        t->kind = RDF_NATIVE;
        return native_read(w, v, t);
    }
    return io_write_lossy(w, place == 1   ? "holds a predicate that is not an IRI"
                             : place == 2 ? "holds an object that is not an RDF term"
                             : place == 3 ? "holds a graph that is not an IRI or a blank node"
                                          : "holds a subject that is not an IRI or a blank node");
}

/* The lexical form in a mode: that of a decimal comes from its value, and any other from its source. */
static cn_status lexical_put(struct io_write_state *w, const struct rdf_term *t, uint8_t mode)
{
    if (t->kind == RDF_NATIVE && t->value.tag == FMT_TAG_DECIMAL) {
        struct text_sink sink = {.base.write = text_write, .w = w, .mode = mode};
        return val_dec_text(&t->value, &sink.base);
    }
    bool bad = false;
    CN_TRY(src_text(w, &t->text, t->from, t->to, mode, &bad));
    return bad ? io_write_lossy(w, "holds text with a character XML cannot hold") : CN_OK;
}

static bool has_lang(const struct rdf_term *t)
{
    return t->kind == RDF_LITERAL && t->lang_to > t->lang_at;
}

/* The datatype IRI of a literal or native value, in a mode. */
static cn_status datatype_put(struct io_write_state *w, struct rdf_term *t, uint8_t mode)
{
    if (t->kind == RDF_NATIVE) {
        CN_TRY(put_cstr(w, XSD));
        return put_cstr(w, t->xsd);
    }
    struct val_reader reader;
    struct base_src src;
    bool bad = false;
    CN_TRY(val_src_open(&src, &reader, &t->datatype, &w->ctx->run));
    CN_TRY(src_text(w, &src, 0, src.len, mode, &bad));
    return bad ? io_write_lossy(w, "holds a datatype IRI the format cannot hold") : CN_OK;
}

/* N-Triples, N-Quads, Turtle and TriG */

static cn_status nt_write(struct io_write_state *w, struct rdf_term *t)
{
    bool bad = false;
    switch (t->kind) {
    case RDF_IRI:
        CN_TRY(put_byte(w, '<'));
        CN_TRY(src_text(w, &t->text, t->from, t->to, TEXT_NT_IRI, &bad));
        if (bad) return io_write_lossy(w, "holds an IRI with a character N-Triples cannot hold");
        return put_byte(w, '>');
    case RDF_BLANK: return src_text(w, &t->text, t->from, t->to, TEXT_RAW, nullptr);
    default: break;
    }
    CN_TRY(put_byte(w, '"'));
    CN_TRY(lexical_put(w, t, TEXT_NT_STRING));
    CN_TRY(put_byte(w, '"'));
    if (t->kind == RDF_STRING) return CN_OK;
    if (has_lang(t)) {
        CN_TRY(put_byte(w, '@'));
        return src_text(w, &t->text, t->lang_at, t->lang_to, TEXT_RAW, nullptr);
    }
    CN_TRY(put_cstr(w, "^^<"));
    CN_TRY(datatype_put(w, t, TEXT_NT_IRI));
    return put_byte(w, '>');
}

typedef cn_status term_fn(struct io_write_state *w, struct rdf_term *t, void *arg);

/* Reads the term in column col of the row and gives it to write; only one term at a time, because a term is large. */
static cn_status term_put(struct io_write_state *w, const struct exec_batch *batch, uint32_t row, uint32_t col,
                          term_fn *write, void *arg)
{
    uint8_t buf[FMT_INLINE_VALUE_MAX];
    struct rdf_term t;
    val_ref v;
    w->col = col;
    CN_TRY(exec_cell_read(w->ctx, batch, col, row, buf, &v));
    CN_TRY(term_read(w, &v, col, &t));
    return write(w, &t, arg);
}

/* Whether the row's statement is in a named graph, which a triple format cannot hold. */
static cn_status row_named(struct io_write_state *w, const struct exec_batch *batch, uint32_t row, bool *named)
{
    uint8_t buf[FMT_INLINE_VALUE_MAX];
    val_ref v;
    *named = false;
    if (w->n_cols < 4) return CN_OK;
    w->col = 3;
    CN_TRY(exec_cell_read(w->ctx, batch, 3, row, buf, &v));
    if (v.tag == FMT_TAG_NULL || v.tag == FMT_TAG_UNBOUND) return CN_OK;
    if (w->format != IO_FMT_NQUADS && w->format != IO_FMT_TRIG && w->format != IO_FMT_JSONLD)
        return io_write_lossy(w, "holds a named graph, which a triple format cannot hold");
    *named = true;
    return CN_OK;
}

static cn_status nt_term(struct io_write_state *w, struct rdf_term *t, void *arg)
{
    if (arg != nullptr) CN_TRY(put_byte(w, ' '));
    return nt_write(w, t);
}

/* Writes a statement; TriG puts one that is in a named graph in a block of its own. */
static cn_status nt_row(struct io_write_state *w, const struct exec_batch *batch, uint32_t row)
{
    bool named = false;
    CN_TRY(row_named(w, batch, row, &named));
    const bool block = named && w->format == IO_FMT_TRIG;
    if (block) {
        CN_TRY(term_put(w, batch, row, 3, nt_term, nullptr));
        CN_TRY(put_cstr(w, " { "));
    }
    for (uint32_t col = 0; col < 3; col++) CN_TRY(term_put(w, batch, row, col, nt_term, col > 0 ? w : nullptr));
    if (named && !block) CN_TRY(term_put(w, batch, row, 3, nt_term, w));
    return put_cstr(w, block ? " . }\n" : " .\n");
}

/* RDF/XML: one rdf:Description per statement; its predicate is an element named by the IRI's namespace and local
 * name. */

/* Finds where an IRI's local name starts: the first name start character after the last character that is not a name
 * character (XML 1.0 NCName), decoded across pieces. */
struct name_scan {
    struct val_sink base;
    uint64_t pos;
    uint64_t local; /* UINT64_MAX until the current run holds a name start */
    uint8_t seq[4];
    uint8_t have, need;
};

static cn_status name_scan_write(struct val_sink *base, const uint8_t *bytes, uint32_t n)
{
    struct name_scan *s = (struct name_scan *)(void *)base;
    for (uint32_t i = 0; i < n; i++, s->pos++) {
        const uint8_t b = bytes[i];
        if (s->have == 0) s->need = b < 0x80 ? 1 : b >= 0xF0 ? 4 : b >= 0xE0 ? 3 : 2;
        s->seq[s->have++] = b;
        if (s->have < s->need) continue;
        uint32_t c = 0;
        (void)base_utf8_next(s->seq, s->have, &c);
        const uint64_t at = s->pos + 1 - s->have;
        s->have = 0;
        if (!io_pn_chars(c) && c != '.')
            s->local = UINT64_MAX;
        else if (s->local == UINT64_MAX && io_pn_u(c))
            s->local = at;
    }
    return CN_OK;
}

static cn_status xml_attr(struct io_write_state *w, const char *name, const struct base_src *src, uint64_t from,
                          uint64_t to)
{
    bool bad = false;
    CN_TRY(put_byte(w, ' '));
    CN_TRY(put_cstr(w, name));
    CN_TRY(put_cstr(w, "=\""));
    CN_TRY(src_text(w, src, from, to, TEXT_XML, &bad));
    if (bad) return io_write_lossy(w, "holds an IRI with a character XML cannot hold");
    return put_byte(w, '"');
}

/* A subject or object node: rdf:about or rdf:resource for an IRI, rdf:nodeID for a blank node (its label without the
 * _:). */
static cn_status xml_node(struct io_write_state *w, const struct rdf_term *t, const char *iri_attr)
{
    if (t->kind == RDF_BLANK) return xml_attr(w, "rdf:nodeID", &t->text, 2, t->to);
    return xml_attr(w, iri_attr, &t->text, 0, t->to);
}

static cn_status xml_subject(struct io_write_state *w, struct rdf_term *t, void *)
{
    CN_TRY(put_cstr(w, "<rdf:Description"));
    CN_TRY(xml_node(w, t, "rdf:about"));
    return put_byte(w, '>');
}

/* Whether the predicate, whose local name starts at local, is one of the rdf: names that RDF/XML keeps for its syntax.
 * rdf:li would read back as rdf:_1. */
static cn_status xml_reserved(const struct rdf_term *t, uint64_t local, bool *reserved)
{
    static const char *const names[] = {"RDF",       "ID",          "about", "nodeID", "resource",  "datatype",
                                        "parseType", "Description", "li",    "bagID",  "aboutEach", "aboutEachPrefix"};
    uint8_t iri[sizeof RDF_NS + 16];
    *reserved = false;
    if (local != sizeof RDF_NS - 1 || t->to > sizeof iri) return CN_OK;
    CN_TRY(src_read(&t->text, 0, iri, (uint32_t)t->to));
    if (memcmp(iri, RDF_NS, sizeof RDF_NS - 1) != 0) return CN_OK;
    for (uint32_t i = 0; i < sizeof names / sizeof names[0]; i++)
        *reserved |= strlen(names[i]) == t->to - local && memcmp(iri + local, names[i], t->to - local) == 0;
    return CN_OK;
}

/* The predicate's element: its start tag, with the namespace declared, when open is set, otherwise its end tag. */
static cn_status xml_predicate(struct io_write_state *w, struct rdf_term *t, void *open)
{
    struct name_scan scan = {.base.write = name_scan_write, .local = UINT64_MAX};
    CN_TRY(src_put(&t->text, 0, t->to, &scan.base));
    if (scan.local == UINT64_MAX || scan.local == 0)
        return io_write_lossy(w, "holds a predicate whose IRI does not end in an XML name");
    bool reserved = false;
    CN_TRY(xml_reserved(t, scan.local, &reserved));
    if (reserved) return io_write_lossy(w, "holds a predicate that RDF/XML keeps for its own syntax");
    CN_TRY(put_cstr(w, open != nullptr ? "<p:" : "</p:"));
    CN_TRY(src_text(w, &t->text, scan.local, t->to, TEXT_RAW, nullptr));
    if (open == nullptr) return put_byte(w, '>');
    return xml_attr(w, "xmlns:p", &t->text, 0, scan.local);
}

/* Writes the object, which ends the predicate's start tag; *empty is set when that tag closes itself. */
static cn_status xml_object(struct io_write_state *w, struct rdf_term *o, void *empty)
{
    *(bool *)empty = o->kind == RDF_IRI || o->kind == RDF_BLANK;
    if (*(bool *)empty) {
        CN_TRY(xml_node(w, o, "rdf:resource"));
        return put_cstr(w, "/>");
    }
    if (has_lang(o)) {
        CN_TRY(xml_attr(w, "xml:lang", &o->text, o->lang_at, o->lang_to));
    } else if (o->kind != RDF_STRING) {
        CN_TRY(put_cstr(w, " rdf:datatype=\""));
        CN_TRY(datatype_put(w, o, TEXT_XML));
        CN_TRY(put_byte(w, '"'));
    }
    CN_TRY(put_byte(w, '>'));
    return lexical_put(w, o, TEXT_XML);
}

static cn_status xml_row(struct io_write_state *w, const struct exec_batch *batch, uint32_t row)
{
    bool named = false, empty = false;
    CN_TRY(row_named(w, batch, row, &named));
    CN_TRY(term_put(w, batch, row, 0, xml_subject, nullptr));
    CN_TRY(term_put(w, batch, row, 1, xml_predicate, w));
    CN_TRY(term_put(w, batch, row, 2, xml_object, &empty));
    if (!empty) CN_TRY(term_put(w, batch, row, 1, xml_predicate, nullptr));
    return put_cstr(w, "</rdf:Description>\n");
}

cn_status io_write_json_bytes(struct io_write_state *w, const uint8_t *bytes, uint32_t n)
{
    for (uint32_t i = 0; i < n; i++) CN_TRY(json_byte(w, bytes[i]));
    return CN_OK;
}

cn_status io_write_json_string(struct io_write_state *w, const val_ref *v)
{
    struct text_sink sink = {.base.write = text_write, .w = w, .mode = TEXT_JSON};
    CN_TRY(put_byte(w, '"'));
    CN_TRY(text_bytes(w, v, &sink));
    return put_byte(w, '"');
}

/* JSON-LD: an array of expanded node objects, one per statement, inside a graph object when its graph is named. */

static cn_status json_string(struct io_write_state *w, const struct base_src *src, uint64_t from, uint64_t to)
{
    CN_TRY(put_byte(w, '"'));
    CN_TRY(src_text(w, src, from, to, TEXT_JSON, nullptr));
    return put_byte(w, '"');
}

/* The start of a node object with its @id: an IRI, or a blank node's _:b label. */
static cn_status json_id(struct io_write_state *w, struct rdf_term *t, void *)
{
    CN_TRY(put_cstr(w, "{\"@id\":"));
    return json_string(w, &t->text, t->from, t->to);
}

static cn_status json_key(struct io_write_state *w, struct rdf_term *t, void *)
{
    CN_TRY(put_byte(w, ','));
    CN_TRY(json_string(w, &t->text, t->from, t->to));
    return put_cstr(w, ":[");
}

static cn_status json_object(struct io_write_state *w, struct rdf_term *o, void *)
{
    if (o->kind == RDF_IRI || o->kind == RDF_BLANK) {
        CN_TRY(json_id(w, o, nullptr));
        return put_byte(w, '}');
    }
    CN_TRY(put_cstr(w, "{\"@value\":\""));
    CN_TRY(lexical_put(w, o, TEXT_JSON));
    CN_TRY(put_byte(w, '"'));
    if (has_lang(o)) {
        CN_TRY(put_cstr(w, ",\"@language\":"));
        CN_TRY(json_string(w, &o->text, o->lang_at, o->lang_to));
    } else if (o->kind != RDF_STRING) {
        CN_TRY(put_cstr(w, ",\"@type\":\""));
        CN_TRY(datatype_put(w, o, TEXT_JSON));
        CN_TRY(put_byte(w, '"'));
    }
    return put_byte(w, '}');
}

static cn_status jsonld_row(struct io_write_state *w, const struct exec_batch *batch, uint32_t row)
{
    bool named = false;
    CN_TRY(row_named(w, batch, row, &named));
    if (w->rows > 0) CN_TRY(put_cstr(w, ",\n"));
    if (named) {
        CN_TRY(term_put(w, batch, row, 3, json_id, nullptr));
        CN_TRY(put_cstr(w, ",\"@graph\":["));
    }
    CN_TRY(term_put(w, batch, row, 0, json_id, nullptr));
    CN_TRY(term_put(w, batch, row, 1, json_key, nullptr));
    CN_TRY(term_put(w, batch, row, 2, json_object, nullptr));
    CN_TRY(put_cstr(w, "]}"));
    return named ? put_cstr(w, "]}") : CN_OK;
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

/* Whole graphs, in the rows plan_file_write describes for graph 1: GraphML, or a CSV pair (a nodes file, then a
 * relationships file). Each run of key rows gives one property key, whose values must share one type: GraphML
 * declares it, its id the key's bytes in hex, so a data element needs no lookup; CSV keeps it in a temp stream of
 * header names, each a u32 length and its bytes. A CSV row walks its properties, sorted by key as the header is, along
 * the header. Labels are joined by ';', as Neo4j's import reads them. */

enum : uint32_t { GRAPH_NAME_MAX = 16384 };
enum graph_phase : uint8_t { PHASE_KEYS, PHASE_NODES, PHASE_RELS };

struct io_graph_write {
    struct val_items items;
    struct tmp_stream names;
    uint64_t names_len;
    uint64_t rel_names_at; /* where the relationships' keys start in names */
    uint32_t prev_len;
    uint8_t prev_domain; /* 1 nodes, 2 relationships; 0 before the first key */
    uint8_t prev_class;
    bool has_class;
    bool names_open;
    uint8_t phase;
    uint8_t prev[GRAPH_NAME_MAX]; /* the key of the run being read */
    uint8_t name[GRAPH_NAME_MAX]; /* a key row's key, or a header name read back */
    uint8_t key[GRAPH_NAME_MAX];  /* a row's property key */
};
static_assert(sizeof(struct io_graph_write) <= MEM_SLAB_BYTES);

/* Column names that the export writes itself, so no property may take them. */
static const char *const graph_reserved[] = {":ID", ":LABEL", ":START_ID", ":END_ID", ":TYPE"};

static cn_status graph_key_error(struct io_write_state *w, const uint8_t *name, uint32_t len, const char *why)
{
    char message[200];
    (void)snprintf(message, sizeof message, "property '%.*s' %s", len < 64 ? (int)len : 64, (const char *)name, why);
    return base_error_set(w->ctx->run.error, CN_ERR_EXPORT_LOSSY, 0, message);
}

/* A string cell's bytes, up to GRAPH_NAME_MAX. */
static cn_status graph_name_take(struct io_write_state *w, const val_ref *v, uint8_t *dst, uint32_t *len)
{
    if (inner_tag(v) != FMT_TAG_STRING) return CN_ERR_INTERNAL;
    if (v->tag == FMT_TAG_STRING) {
        *len = (uint32_t)v->u.s.len;
        if (*len > 0) memcpy(dst, v->u.s.ptr, *len);
        return CN_OK;
    }
    struct val_reader reader;
    uint8_t extra = 0;
    CN_TRY(val_reader_open(&reader, v, &w->ctx->run));
    for (uint32_t off = 0;;) {
        uint32_t got = 0;
        const bool full = off == GRAPH_NAME_MAX;
        const cn_status status =
            val_reader_read(&reader, full ? &extra : dst + off, full ? 1 : GRAPH_NAME_MAX - off, &got);
        if (status == CN_EOF || (status == CN_OK && got == 0)) {
            *len = off;
            return CN_OK;
        }
        CN_TRY(status);
        if (full)
            return base_error_set(w->ctx->run.error, CN_ERR_IMPORT_LIMIT, 0,
                                  "COPY GRAPH takes property keys of up to 16 KiB");
        off += got;
    }
}

static uint8_t graph_class(const val_ref *v)
{
    const uint8_t tag = inner_tag(v);
    return tag == FMT_TAG_FALSE ? FMT_TAG_TRUE : tag;
}

static const char *graphml_type(uint8_t cls)
{
    switch (cls) {
    case FMT_TAG_TRUE: return "boolean";
    case FMT_TAG_INTEGER: return "long";
    case FMT_TAG_FLOAT: return "double";
    case FMT_TAG_STRING: return "string";
    default: return nullptr;
    }
}

/* The run's key, once its rows are read: declared in GraphML, kept for the CSV header. */
static cn_status graph_key_end(struct io_write_state *w)
{
    struct io_graph_write *g = w->graph;
    if (g->prev_domain == 0) return CN_OK;
    for (size_t i = 0; i < sizeof graph_reserved / sizeof graph_reserved[0]; i++)
        if (g->prev_len == strlen(graph_reserved[i]) && memcmp(g->prev, graph_reserved[i], g->prev_len) == 0)
            return graph_key_error(w, g->prev, g->prev_len, "has a name the export gives a column of its own");
    const bool node = g->prev_domain == 1;
    if (w->format == IO_FMT_GRAPHML) {
        struct text_sink sink = {.base.write = text_write, .w = w, .mode = TEXT_HEX};
        CN_TRY(put_cstr(w, node ? "<key id=\"n" : "<key id=\"e"));
        CN_TRY(text_write(&sink.base, g->prev, g->prev_len));
        CN_TRY(put_cstr(w, node ? "\" for=\"node\" attr.name=\"" : "\" for=\"edge\" attr.name=\""));
        sink.mode = TEXT_XML;
        CN_TRY(text_write(&sink.base, g->prev, g->prev_len));
        if (sink.bad) return graph_key_error(w, g->prev, g->prev_len, "has a character XML cannot hold");
        CN_TRY(put_cstr(w, "\" attr.type=\""));
        CN_TRY(put_cstr(w, graphml_type(g->prev_class)));
        return put_cstr(w, "\"/>\n");
    }
    if (!node && g->rel_names_at == UINT64_MAX) g->rel_names_at = g->names_len;
    const uint32_t len = g->prev_len;
    CN_TRY(tmp_stream_append(&g->names, (cn_slice){(const uint8_t *)&len, sizeof len}));
    if (len > 0) CN_TRY(tmp_stream_append(&g->names, (cn_slice){g->prev, len}));
    g->names_len += sizeof len + len;
    return CN_OK;
}

/* A key row (0, domain, key, null, null, value): a new key ends the run before it. A value whose type differs from that
 * of the run's first value fails, because one column holds one type. */
static cn_status graph_key_row(struct io_write_state *w, const struct exec_batch *batch, uint32_t row)
{
    struct io_graph_write *g = w->graph;
    uint8_t buf[FMT_INLINE_VALUE_MAX];
    val_ref v;
    uint32_t len = 0;
    CN_TRY(exec_cell_read(w->ctx, batch, 1, row, buf, &v));
    const uint8_t domain = v.tag == FMT_TAG_INTEGER && v.u.i == 2 ? 2 : 1;
    CN_TRY(exec_cell_read(w->ctx, batch, 2, row, buf, &v));
    CN_TRY(graph_name_take(w, &v, g->name, &len));
    if (domain != g->prev_domain || len != g->prev_len || (len > 0 && memcmp(g->name, g->prev, len) != 0)) {
        CN_TRY(graph_key_end(w));
        if (len > 0) memcpy(g->prev, g->name, len);
        g->prev_len = len;
        g->prev_domain = domain;
        g->has_class = false;
    }
    CN_TRY(exec_cell_read(w->ctx, batch, 5, row, buf, &v));
    const uint8_t cls = graph_class(&v);
    if (g->has_class)
        return cls == g->prev_class ? CN_OK
                                    : graph_key_error(w, g->prev, g->prev_len,
                                                      "holds values of two types, which one column cannot hold");
    const bool fits = w->format == IO_FMT_GRAPHML
                          ? graphml_type(cls) != nullptr
                          : cls == FMT_TAG_STRING || ((io_write_text_tags(IO_FMT_CSV) >> cls) & 1u);
    if (!fits || cls == FMT_TAG_UNBOUND)
        return graph_key_error(w, g->prev, g->prev_len,
                               w->format == IO_FMT_GRAPHML ? "holds a value GraphML cannot hold"
                                                           : "holds a value CSV cannot hold");
    g->prev_class = cls;
    g->has_class = true;
    return CN_OK;
}

static cn_status names_read(struct io_graph_write *g, uint64_t at, uint8_t *dst, uint32_t n)
{
    for (uint32_t off = 0; off < n;) {
        uint32_t got = 0;
        CN_TRY(tmp_stream_read_at(&g->names, at + off, dst + off, n - off, &got));
        if (got == 0) return CN_ERR_CORRUPT_TEMP;
        off += got;
    }
    return CN_OK;
}

/* Reads the header name at *at into name; *at moves past it. */
static cn_status graph_name_at(struct io_graph_write *g, uint64_t *at, uint32_t *len)
{
    CN_TRY(names_read(g, *at, (uint8_t *)len, sizeof *len));
    if (*len > GRAPH_NAME_MAX) return CN_ERR_CORRUPT_TEMP;
    CN_TRY(names_read(g, *at + sizeof *len, g->name, *len));
    *at += sizeof *len + *len;
    return CN_OK;
}

static cn_status graph_csv_header(struct io_write_state *w, const char *const *fixed, uint32_t n_fixed, uint64_t from,
                                  uint64_t to)
{
    struct io_graph_write *g = w->graph;
    if (!w->header) return CN_OK;
    for (uint32_t i = 0; i < n_fixed; i++) {
        const val_ref name = {.tag = FMT_TAG_STRING, .u.s = {(const uint8_t *)fixed[i], strlen(fixed[i])}};
        if (i > 0) CN_TRY(put_byte(w, w->dialect.delimiter));
        CN_TRY(csv_string(w, &name));
    }
    for (uint64_t at = from; at < to;) {
        uint32_t len = 0;
        CN_TRY(graph_name_at(g, &at, &len));
        const val_ref name = {.tag = FMT_TAG_STRING, .u.s = {g->name, len}};
        CN_TRY(put_byte(w, w->dialect.delimiter));
        CN_TRY(csv_string(w, &name));
    }
    return put_byte(w, '\n');
}

/* The rows come in phases: keys, nodes, relationships. Leaving the keys ends the last run and starts the nodes; the
 * relationships of a CSV pair go to the second sink under a header of their own. */
static cn_status graph_phase(struct io_write_state *w, uint8_t phase)
{
    static const char *const node_columns[] = {":ID", ":LABEL"};
    static const char *const rel_columns[] = {":START_ID", ":END_ID", ":TYPE"};
    struct io_graph_write *g = w->graph;
    if (phase < g->phase) return base_error_set(w->ctx->run.error, CN_ERR_INTERNAL, 0, "graph rows out of order");
    if (g->phase == PHASE_KEYS && phase > PHASE_KEYS) {
        CN_TRY(graph_key_end(w));
        g->phase = PHASE_NODES;
        if (w->format == IO_FMT_GRAPHML) return put_cstr(w, "<graph id=\"G\" edgedefault=\"directed\">\n");
        CN_TRY(tmp_stream_seal(&g->names));
        if (g->rel_names_at == UINT64_MAX) g->rel_names_at = g->names_len;
        CN_TRY(graph_csv_header(w, node_columns, 2, 0, g->rel_names_at));
    }
    if (g->phase == PHASE_NODES && phase == PHASE_RELS) {
        g->phase = PHASE_RELS;
        if (w->format == IO_FMT_CSV_PAIR) {
            CN_TRY(io_write_switch(w));
            CN_TRY(graph_csv_header(w, rel_columns, 3, g->rel_names_at, g->names_len));
        }
    }
    return CN_OK;
}

/* Gives the last key or value of the items, a string, to sink: whole when it is short, otherwise in pieces; a ';' in it
 * sets *semicolon. */
static cn_status graph_item(struct io_write_state *w, bool key, const val_ref *item, struct text_sink *sink,
                            bool *semicolon)
{
    if (item->u.s.ptr != nullptr || item->u.s.len == 0) {
        if (semicolon != nullptr && item->u.s.len > 0)
            *semicolon |= memchr(item->u.s.ptr, ';', item->u.s.len) != nullptr;
        return text_write(&sink->base, item->u.s.ptr, (uint32_t)item->u.s.len);
    }
    uint8_t piece[2048];
    for (uint64_t off = 0; off < item->u.s.len;) {
        uint32_t got = 0;
        CN_TRY(val_items_read(&w->graph->items, key, off, piece, sizeof piece, &got));
        if (got == 0) return CN_ERR_INTERNAL;
        if (semicolon != nullptr) *semicolon |= memchr(piece, ';', got) != nullptr;
        CN_TRY(text_write(&sink->base, piece, got));
        off += got;
    }
    return CN_OK;
}

/* The node's labels joined by ';': a GraphML data element, or a CSV field, null when it has none. */
static cn_status graph_labels(struct io_write_state *w, const val_ref *list)
{
    const bool xml = w->format == IO_FMT_GRAPHML;
    struct text_sink sink = {.base.write = text_write, .w = w, .mode = TEXT_XML};
    bool semicolon = false, any = false;
    CN_TRY(val_items_open(&w->graph->items, list, w->ctx->run.pool));
    for (;;) {
        val_ref key, label;
        const cn_status status = val_items_next(&w->graph->items, &key, &label);
        if (status == CN_EOF) break;
        CN_TRY(status);
        if (any) CN_TRY(text_write(&sink.base, (const uint8_t *)";", 1));
        if (!any) CN_TRY(xml ? put_cstr(w, "<data key=\"labels\">") : field_open(w, &sink));
        any = true;
        CN_TRY(graph_item(w, false, &label, &sink, &semicolon));
    }
    if (semicolon) return io_write_lossy(w, "holds a label with ';', which separates labels");
    if (!any) return xml ? CN_OK : csv_null(w, false);
    if (!xml) return field_close(w, &sink);
    if (sink.bad) return io_write_lossy(w, "holds a label with a character XML cannot hold");
    return put_cstr(w, "</data>");
}

/* Writes a property's value: the text of a GraphML data element, or a CSV field. */
static cn_status graph_value(struct io_write_state *w, const val_ref *value)
{
    const bool xml = w->format == IO_FMT_GRAPHML;
    if (value->tag == FMT_TAG_STRING && (xml || value->u.s.ptr == nullptr)) {
        struct text_sink sink = {.base.write = text_write, .w = w, .mode = TEXT_XML};
        if (!xml) CN_TRY(field_open(w, &sink));
        CN_TRY(graph_item(w, false, value, &sink, nullptr));
        if (!xml) return field_close(w, &sink);
        return sink.bad ? io_write_lossy(w, "holds a string with a character XML cannot hold") : CN_OK;
    }
    if (!xml) return csv_value(w, value);
    if (value->tag == FMT_TAG_TRUE || value->tag == FMT_TAG_FALSE)
        return put_cstr(w, value->tag == FMT_TAG_TRUE ? "true" : "false");
    return raw_text(w, value);
}

static cn_status graph_props_xml(struct io_write_state *w, const val_ref *map, bool node)
{
    CN_TRY(val_items_open(&w->graph->items, map, w->ctx->run.pool));
    for (;;) {
        val_ref key, value;
        const cn_status status = val_items_next(&w->graph->items, &key, &value);
        if (status == CN_EOF) return CN_OK;
        CN_TRY(status);
        struct text_sink hex = {.base.write = text_write, .w = w, .mode = TEXT_HEX};
        CN_TRY(put_cstr(w, node ? "<data key=\"n" : "<data key=\"e"));
        CN_TRY(graph_item(w, true, &key, &hex, nullptr));
        CN_TRY(put_cstr(w, "\">"));
        CN_TRY(graph_value(w, &value));
        CN_TRY(put_cstr(w, "</data>"));
    }
}

/* The next property, with the bytes of its key in key; *have is false after the last. */
static cn_status graph_entry(struct io_write_state *w, val_ref *key, val_ref *value, uint32_t *key_len, bool *have)
{
    struct io_graph_write *g = w->graph;
    const cn_status status = val_items_next(&g->items, key, value);
    *have = status == CN_OK;
    if (status == CN_EOF) return CN_OK;
    CN_TRY(status);
    if (key->u.s.len > GRAPH_NAME_MAX) return CN_ERR_INTERNAL;
    *key_len = (uint32_t)key->u.s.len;
    if (key->u.s.ptr != nullptr) {
        if (*key_len > 0) memcpy(g->key, key->u.s.ptr, *key_len);
        return CN_OK;
    }
    for (uint32_t off = 0; off < *key_len;) {
        uint32_t got = 0;
        CN_TRY(val_items_read(&g->items, true, off, g->key + off, *key_len - off, &got));
        if (got == 0) return CN_ERR_INTERNAL;
        off += got;
    }
    return CN_OK;
}

/* Writes one field for each header name in [from, to): the property of that key, or else null. */
static cn_status graph_props_csv(struct io_write_state *w, const val_ref *map, uint64_t from, uint64_t to)
{
    struct io_graph_write *g = w->graph;
    val_ref key = {0}, value = {0};
    uint32_t key_len = 0;
    bool have = false;
    CN_TRY(val_items_open(&g->items, map, w->ctx->run.pool));
    CN_TRY(graph_entry(w, &key, &value, &key_len, &have));
    for (uint64_t at = from; at < to;) {
        uint32_t len = 0;
        CN_TRY(graph_name_at(g, &at, &len));
        CN_TRY(put_byte(w, w->dialect.delimiter));
        if (!have || len != key_len || (len > 0 && memcmp(g->name, g->key, len) != 0)) {
            CN_TRY(csv_null(w, false));
            continue;
        }
        CN_TRY(graph_value(w, &value));
        CN_TRY(graph_entry(w, &key, &value, &key_len, &have));
    }
    return have ? base_error_set(w->ctx->run.error, CN_ERR_INTERNAL, 0, "a property key missing from the header")
                : CN_OK;
}

/* (1, id, labels, null, null, properties) */
static cn_status graph_node(struct io_write_state *w, const struct exec_batch *batch, uint32_t row)
{
    const bool xml = w->format == IO_FMT_GRAPHML;
    uint8_t buf[FMT_INLINE_VALUE_MAX];
    val_ref v;
    w->col = 1;
    CN_TRY(exec_cell_read(w->ctx, batch, 1, row, buf, &v));
    if (xml) {
        CN_TRY(put_cstr(w, "<node id=\"n"));
        CN_TRY(raw_text(w, &v));
        CN_TRY(put_cstr(w, "\">"));
    } else {
        CN_TRY(csv_value(w, &v));
        CN_TRY(put_byte(w, w->dialect.delimiter));
    }
    w->col = 2;
    CN_TRY(exec_cell_read(w->ctx, batch, 2, row, buf, &v));
    CN_TRY(graph_labels(w, &v));
    w->col = 5;
    CN_TRY(exec_cell_read(w->ctx, batch, 5, row, buf, &v));
    if (xml) {
        CN_TRY(graph_props_xml(w, &v, true));
        return put_cstr(w, "</node>\n");
    }
    CN_TRY(graph_props_csv(w, &v, 0, w->graph->rel_names_at));
    return put_byte(w, '\n');
}

/* (2, id, type, start id, end id, properties) */
static cn_status graph_rel(struct io_write_state *w, const struct exec_batch *batch, uint32_t row)
{
    // GraphML: the id, then the ends, as XML attributes; CSV: the ends as the first fields.
    static const uint32_t xml_cols[] = {1, 3, 4};
    static const char *const xml_parts[] = {"<edge id=\"e", "\" source=\"n", "\" target=\"n"};
    const bool xml = w->format == IO_FMT_GRAPHML;
    uint8_t buf[FMT_INLINE_VALUE_MAX];
    val_ref v;
    for (uint32_t i = xml ? 0 : 1; i < 3; i++) {
        w->col = xml_cols[i];
        CN_TRY(exec_cell_read(w->ctx, batch, xml_cols[i], row, buf, &v));
        if (xml) CN_TRY(put_cstr(w, xml_parts[i]));
        CN_TRY(xml ? raw_text(w, &v) : csv_value(w, &v));
        if (!xml) CN_TRY(put_byte(w, w->dialect.delimiter));
    }
    w->col = 2;
    CN_TRY(exec_cell_read(w->ctx, batch, 2, row, buf, &v));
    if (xml) {
        struct text_sink sink = {.base.write = text_write, .w = w, .mode = TEXT_XML};
        CN_TRY(put_cstr(w, "\"><data key=\"type\">"));
        CN_TRY(text_bytes(w, &v, &sink));
        if (sink.bad) return io_write_lossy(w, "holds a type with a character XML cannot hold");
        CN_TRY(put_cstr(w, "</data>"));
    } else {
        CN_TRY(csv_value(w, &v));
    }
    w->col = 5;
    CN_TRY(exec_cell_read(w->ctx, batch, 5, row, buf, &v));
    if (xml) {
        CN_TRY(graph_props_xml(w, &v, false));
        return put_cstr(w, "</edge>\n");
    }
    CN_TRY(graph_props_csv(w, &v, w->graph->rel_names_at, w->graph->names_len));
    return put_byte(w, '\n');
}

static cn_status graph_row(struct io_write_state *w, const struct exec_batch *batch, uint32_t row)
{
    uint8_t buf[FMT_INLINE_VALUE_MAX];
    val_ref v;
    CN_TRY(exec_cell_read(w->ctx, batch, 0, row, buf, &v));
    const uint8_t phase = v.tag == FMT_TAG_INTEGER && v.u.i >= 0 && v.u.i <= 2 ? (uint8_t)v.u.i : PHASE_KEYS;
    CN_TRY(graph_phase(w, phase));
    if (phase == PHASE_KEYS) return graph_key_row(w, batch, row);
    w->rows++;
    return phase == PHASE_NODES ? graph_node(w, batch, row) : graph_rel(w, batch, row);
}

cn_status io_write_graph_open(struct io_write_state *w)
{
    struct exec_ctx *ctx = w->ctx;
    CN_TRY(mem_slab_get(ctx->run.runtime, ctx->run.account, &w->graph_slab));
    w->graph = w->graph_slab.ptr;
    struct io_graph_write *g = w->graph;
    g->names_len = 0;
    g->rel_names_at = UINT64_MAX;
    g->prev_len = 0;
    g->prev_domain = 0;
    g->has_class = false;
    g->phase = PHASE_KEYS;
    g->names_open = false;
    if (w->format == IO_FMT_GRAPHML)
        return put_cstr(w, "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
                           "<graphml xmlns=\"http://graphml.graphdrawing.org/xmlns\">\n"
                           "<key id=\"labels\" for=\"node\" attr.name=\":LABEL\" attr.type=\"string\"/>\n"
                           "<key id=\"type\" for=\"edge\" attr.name=\":TYPE\" attr.type=\"string\"/>\n");
    CN_TRY(tmp_stream_create(&ctx->run, TMP_REWINDABLE, &g->names));
    g->names_open = true;
    return CN_OK;
}

void io_write_graph_close(struct io_write_state *w)
{
    struct run_ctx *run = &w->ctx->run;
    if (w->graph != nullptr && w->graph->names_open) tmp_stream_drop(&w->graph->names);
    if (w->graph_slab.ptr != nullptr) mem_slab_put(run->runtime, run->account, w->graph_slab);
    w->graph = nullptr;
    w->graph_slab = (mem_slab){0};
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
    if (w->format == IO_FMT_CSV || w->format == IO_FMT_TSV || w->format == IO_FMT_CSV_PAIR) CN_TRY(csv_null(w, true));
    switch (w->format) {
    case IO_FMT_CSV:
    case IO_FMT_TSV: return w->header ? csv_header(w) : CN_OK;
    case IO_FMT_GRAPHML:
    case IO_FMT_CSV_PAIR: return io_write_graph_open(w);
    case IO_FMT_RDFXML:
        return put_cstr(w, "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<rdf:RDF xmlns:rdf=\"" RDF_NS "\">\n");
    case IO_FMT_JSONLD: return put_cstr(w, "[\n");
    default: return CN_OK;
    }
}

cn_status io_write_text_row(struct io_write_state *w, const struct exec_batch *batch, uint32_t row)
{
    switch (w->format) {
    case IO_FMT_CSV:
    case IO_FMT_TSV: return csv_row(w, batch, row);
    case IO_FMT_RDFXML: return xml_row(w, batch, row);
    case IO_FMT_JSONLD: return jsonld_row(w, batch, row);
    case IO_FMT_GRAPHML:
    case IO_FMT_CSV_PAIR: return graph_row(w, batch, row);
    default: return nt_row(w, batch, row);
    }
}

cn_status io_write_text_finish(struct io_write_state *w)
{
    if (w->format == IO_FMT_GRAPHML || w->format == IO_FMT_CSV_PAIR) CN_TRY(graph_phase(w, PHASE_RELS));
    if (w->format == IO_FMT_GRAPHML) return put_cstr(w, "</graph>\n</graphml>\n");
    if (w->format == IO_FMT_RDFXML) return put_cstr(w, "</rdf:RDF>\n");
    if (w->format == IO_FMT_JSONLD) return put_cstr(w, w->rows > 0 ? "\n]\n" : "]\n");
    return CN_OK;
}
