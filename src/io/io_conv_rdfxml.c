/* RDF/XML as N-Quads (RDF 1.1 XML Syntax, grammar of section 7). The XML events are read forward once. A stack of frames
 * holds each open element's subject, predicate and state; IRIs and held whitespace live in one temp pool that the frames
 * refer to by offset. A literal streams to the output as it arrives. A reified literal is also kept in a second temp
 * stream, so that its reified statement can repeat it. */
#include <string.h>

#include "io_xml.h"
#include "mem.h"

#define RDF_NS "http://www.w3.org/1999/02/22-rdf-syntax-ns#"

enum : uint32_t { OUT_CAP = 8192, ESC_CAP = 1024, RX_BUF = 512 };
enum : uint8_t { FR_RDF = 1, FR_NODE, FR_PROP };
enum : uint8_t { ST_UNDECIDED = 1, ST_LITERAL, ST_XML, ST_RESOURCE, ST_EMPTY, ST_PARSE, ST_COLL };
enum : uint8_t { PT_NONE, PT_RESOURCE, PT_COLLECTION, PT_LITERAL };
enum : uint8_t { TM_IRI = 1, TM_BLANK };
enum : uint8_t {
    AT_IGNORE, AT_LANG, AT_BASE, AT_ID, AT_ABOUT, AT_NODEID, AT_TYPE, AT_RESOURCE, AT_DATATYPE, AT_PARSETYPE, AT_PROP
};
enum : uint8_t {
    RN_OTHER, RN_RDF, RN_ID, RN_ABOUT, RN_NODEID, RN_RESOURCE, RN_DATATYPE, RN_PARSETYPE, RN_TYPE, RN_DESCRIPTION,
    RN_LI, RN_OLD
};
enum : uint8_t {
    K_TYPE, K_STATEMENT, K_SUBJECT, K_PREDICATE, K_OBJECT, K_FIRST, K_REST, K_NIL, K_XMLLIT, K_LI, K_COUNT
};
enum : uint8_t { SK_OUT = 1, SK_LIT = 2, SK_POOL = 4 };
enum : uint8_t { ESC_NONE, ESC_LIT, ESC_TEXT, ESC_ATTR };

/* A byte range of the pool. */
struct rx_ref {
    uint64_t off, len;
};

/* An IRI (its pool range) or a blank node (its label number, written _:x<n>). */
struct rx_term {
    uint64_t at, len;
    uint8_t kind;
};

/* The base IRI and language in effect for an element. */
struct rx_scope {
    struct rx_ref base, lang;
    bool has_base, has_lang;
};

/* An open element. FR_NODE: subj is the node, li its rdf:li counter. FR_PROP: subj and pred make the triple, obj is its
 * object once known (or the first cell of a collection), tail the last cell of a collection. li counts the children of
 * a parseType Resource property and the cells of a collection. held is the pool offset of undecided whitespace. */
struct rx_frame {
    struct rx_scope sc;
    struct rx_term subj, obj, tail;
    struct rx_ref pred, dt, reif;
    uint64_t held, lit_at, li, xml_depth;
    uint8_t kind, state;
    bool has_dt, has_reif;
};

/* A default namespace of the literal's output, declared by an element of it. */
struct rx_xel {
    struct rx_ref def;
    bool has_def;
};

struct rx_entry {
    uint64_t off, len, value, hash;
};

/* A set of pool strings: open addressing over slots that hold entry index + 1. */
struct rx_set {
    struct pc_array slots, entries;
    uint64_t n, cap;
};

struct rx_state {
    struct run_ctx *ctx;
    const struct io_options *opt;
    struct tmp_stream *out;
    struct io_conv_error *err;
    struct io_xml xml;
    struct tmp_stream pool, lit;
    struct pc_stack frames, xstk;
    struct pc_array pieces;
    struct rx_set ids, nodes;
    struct rx_ref k[K_COUNT];
    struct rx_scope doc;
    uint64_t pool_len, lit_len, blanks, depth, xdepth, pieces_top;
    uint32_t olen;
    uint8_t obuf[OUT_CAP];
    uint8_t ebuf[ESC_CAP];
    uint8_t pbuf[RX_BUF];
    uint8_t kbuf[RX_BUF];
    bool xml_open;
};

struct rx_src {
    struct rx_state *st;
    struct rx_ref r;
};

static cn_status rx_fail(struct rx_state *st, uint64_t off, const char *reason)
{
    st->err->offset = off;
    st->err->reason = reason;
    return CN_ERR_IMPORT_CORRUPT;
}

static cn_status lit_put(struct rx_state *st, const uint8_t *b, uint64_t n);

/* ---- the output, a buffer over the caller's stream ---- */

static cn_status out_flush(struct rx_state *st)
{
    if (st->olen > 0) CN_TRY(tmp_stream_append(st->out, (cn_slice){st->obuf, st->olen}));
    st->olen = 0;
    return CN_OK;
}

static cn_status out_bytes(struct rx_state *st, const uint8_t *b, uint64_t n)
{
    while (n > 0) {
        if (st->olen == OUT_CAP) CN_TRY(out_flush(st));
        const uint32_t room = OUT_CAP - st->olen;
        const uint32_t take = (uint32_t)(n < room ? n : room);
        memcpy(st->obuf + st->olen, b, take);
        st->olen += take;
        b += take;
        n -= take;
    }
    return CN_OK;
}

static cn_status out_ch(struct rx_state *st, uint8_t c)
{
    return out_bytes(st, &c, 1);
}

static cn_status out_str(struct rx_state *st, const char *s)
{
    return out_bytes(st, (const uint8_t *)s, strlen(s));
}

static uint32_t dec_format(uint64_t v, uint8_t *buf)
{
    uint8_t tmp[24];
    uint32_t n = 0;
    do {
        tmp[n++] = (uint8_t)('0' + v % 10);
        v /= 10;
    } while (v != 0);
    for (uint32_t i = 0; i < n; i++) buf[i] = tmp[n - 1 - i];
    return n;
}

static cn_status out_u64(struct rx_state *st, uint64_t v)
{
    uint8_t buf[24];
    const uint32_t n = dec_format(v, buf);
    return out_bytes(st, buf, n);
}

static cn_status sink_bytes(struct rx_state *st, uint8_t sinks, const uint8_t *b, uint64_t n)
{
    if (sinks & SK_OUT) CN_TRY(out_bytes(st, b, n));
    if (sinks & SK_LIT) CN_TRY(lit_put(st, b, n));
    return CN_OK;
}

static cn_status sink_str(struct rx_state *st, uint8_t sinks, const char *s)
{
    return sink_bytes(st, sinks, (const uint8_t *)s, strlen(s));
}

static uint8_t keep_sinks(bool keep)
{
    return keep ? (uint8_t)(SK_OUT | SK_LIT) : (uint8_t)SK_OUT;
}

/* ---- the temp bytes: the pool of strings, and the literals kept for reification ---- */

static cn_status stream_get(struct tmp_stream *s, uint64_t off, uint8_t *dst, uint32_t n)
{
    while (n > 0) {
        uint32_t got = 0;
        CN_TRY(tmp_stream_read_at(s, off, dst, n, &got));
        if (got == 0) return CN_ERR_CORRUPT_TEMP;
        off += got;
        dst += got;
        n -= got;
    }
    return CN_OK;
}

static cn_status pool_put(struct rx_state *st, const uint8_t *b, uint64_t n)
{
    if (n > 0) CN_TRY(tmp_stream_append(&st->pool, (cn_slice){b, n}));
    st->pool_len += n;
    return CN_OK;
}

static cn_status lit_put(struct rx_state *st, const uint8_t *b, uint64_t n)
{
    if (n > 0) CN_TRY(tmp_stream_append(&st->lit, (cn_slice){b, n}));
    st->lit_len += n;
    return CN_OK;
}

/* n bytes of a temp stream from off, written to the sinks. */
static cn_status copy_out(struct rx_state *st, struct tmp_stream *s, uint64_t off, uint64_t len, uint8_t sinks)
{
    for (uint64_t done = 0; done < len;) {
        const uint32_t n = len - done < RX_BUF ? (uint32_t)(len - done) : RX_BUF;
        CN_TRY(stream_get(s, off + done, st->pbuf, n));
        CN_TRY(sink_bytes(st, sinks, st->pbuf, n));
        if (sinks & SK_POOL) CN_TRY(pool_put(st, st->pbuf, n));
        done += n;
    }
    return CN_OK;
}

static cn_status pool_copy(struct rx_state *st, struct rx_ref r)
{
    return copy_out(st, &st->pool, r.off, r.len, SK_POOL);
}

static cn_status pool_const(struct rx_state *st, const char *s, struct rx_ref *out)
{
    out->off = st->pool_len;
    out->len = strlen(s);
    return pool_put(st, (const uint8_t *)s, out->len);
}

/* ---- XML spans: bytes of the event's text ---- */

static cn_status span_read(struct rx_state *st, struct io_xml_span s, uint64_t off, uint8_t *dst, uint32_t n)
{
    struct io_nt_line *line = io_xml_text(&st->xml);
    for (uint32_t i = 0; i < n; i++) {
        const int b = io_nt_at(line, s.pos + off + i);
        if (b < 0) return line->status != CN_OK ? line->status : CN_ERR_INTERNAL;
        dst[i] = (uint8_t)b;
    }
    return CN_OK;
}

static cn_status span_pool(struct rx_state *st, struct io_xml_span s, struct rx_ref *out)
{
    out->off = st->pool_len;
    out->len = s.len;
    for (uint64_t done = 0; done < s.len;) {
        const uint32_t n = s.len - done < RX_BUF ? (uint32_t)(s.len - done) : RX_BUF;
        CN_TRY(span_read(st, s, done, st->pbuf, n));
        CN_TRY(pool_put(st, st->pbuf, n));
        done += n;
    }
    return CN_OK;
}

static bool span_is(struct rx_state *st, struct io_xml_span s, const char *lit)
{
    const uint64_t n = strlen(lit);
    if (s.len != n) return false;
    struct io_nt_line *line = io_xml_text(&st->xml);
    for (uint64_t i = 0; i < n; i++)
        if (io_nt_at(line, s.pos + i) != (unsigned char)lit[i]) return false;
    return true;
}

static cn_status span_is_ref(struct rx_state *st, struct io_xml_span s, struct rx_ref r, bool *same)
{
    *same = false;
    if (s.len != r.len) return CN_OK;
    struct io_nt_line *line = io_xml_text(&st->xml);
    for (uint64_t done = 0; done < r.len;) {
        const uint32_t n = r.len - done < RX_BUF ? (uint32_t)(r.len - done) : RX_BUF;
        CN_TRY(stream_get(&st->pool, r.off + done, st->kbuf, n));
        for (uint32_t i = 0; i < n; i++)
            if (io_nt_at(line, s.pos + done + i) != st->kbuf[i]) return CN_OK;
        done += n;
    }
    *same = true;
    return CN_OK;
}

static bool span_ws(struct rx_state *st, struct io_xml_span s)
{
    struct io_nt_line *line = io_xml_text(&st->xml);
    for (uint64_t i = 0; i < s.len; i++) {
        const int b = io_nt_at(line, s.pos + i);
        if (b != ' ' && b != '\t' && b != '\n' && b != '\r') return false;
    }
    return true;
}

static int span_cmp(struct rx_state *st, struct io_xml_span a, struct io_xml_span b)
{
    struct io_nt_line *line = io_xml_text(&st->xml);
    const uint64_t n = a.len < b.len ? a.len : b.len;
    for (uint64_t i = 0; i < n; i++) {
        const int x = io_nt_at(line, a.pos + i);
        const int y = io_nt_at(line, b.pos + i);
        if (x != y) return x < y ? -1 : 1;
    }
    return a.len < b.len ? -1 : a.len > b.len ? 1 : 0;
}

/* Attributes order by namespace, then local name. */
static int attr_cmp(struct rx_state *st, const struct io_xml_attr *a, const struct io_xml_attr *b)
{
    const int c = span_cmp(st, a->ns, b->ns);
    return c != 0 ? c : span_cmp(st, a->local, b->local);
}

/* ---- escaping: the literal of N-Triples, and the XML canonical form inside an XML literal ---- */

static const char *esc_for(uint8_t mode, uint8_t b)
{
    switch (mode) {
    case ESC_LIT:
        return b == '"' ? "\\\"" : b == '\\' ? "\\\\" : b == '\n' ? "\\n" : b == '\r' ? "\\r" : nullptr;
    case ESC_TEXT:
        return b == '&'    ? "&amp;"
               : b == '<'  ? "&lt;"
               : b == '>'  ? "&gt;"
               : b == '\r' ? "&#xD;"
               : b == '"'  ? "\\\""
               : b == '\\' ? "\\\\"
               : b == '\n' ? "\\n"
                           : nullptr;
    case ESC_ATTR:
        return b == '&'    ? "&amp;"
               : b == '<'  ? "&lt;"
               : b == '"'  ? "&quot;"
               : b == '\t' ? "&#x9;"
               : b == '\n' ? "&#xA;"
               : b == '\r' ? "&#xD;"
               : b == '\\' ? "\\\\"
                           : nullptr;
    default: return nullptr;
    }
}

static cn_status esc_flush(struct rx_state *st, uint8_t sinks, uint32_t n)
{
    if (n == 0) return CN_OK;
    CN_TRY(sink_bytes(st, sinks, st->ebuf, n));
    if (sinks & SK_POOL) CN_TRY(pool_put(st, st->ebuf, n));
    return CN_OK;
}

static cn_status esc_put(struct rx_state *st, uint8_t sinks, uint8_t mode, const uint8_t *b, uint32_t n)
{
    uint32_t len = 0;
    for (uint32_t i = 0; i < n; i++) {
        const char *e = esc_for(mode, b[i]);
        const uint32_t k = e != nullptr ? (uint32_t)strlen(e) : 1;
        if (len + k > ESC_CAP) {
            CN_TRY(esc_flush(st, sinks, len));
            len = 0;
        }
        if (e != nullptr)
            memcpy(st->ebuf + len, e, k);
        else
            st->ebuf[len] = b[i];
        len += k;
    }
    return esc_flush(st, sinks, len);
}

static cn_status esc_span(struct rx_state *st, uint8_t sinks, uint8_t mode, struct io_xml_span s)
{
    for (uint64_t done = 0; done < s.len;) {
        const uint32_t n = s.len - done < RX_BUF ? (uint32_t)(s.len - done) : RX_BUF;
        CN_TRY(span_read(st, s, done, st->pbuf, n));
        CN_TRY(esc_put(st, sinks, mode, st->pbuf, n));
        done += n;
    }
    return CN_OK;
}

/* ---- terms ---- */

static struct rx_term iri_term(struct rx_ref r)
{
    return (struct rx_term){.at = r.off, .len = r.len, .kind = TM_IRI};
}

static struct rx_term blank_term(uint64_t n)
{
    return (struct rx_term){.at = n, .kind = TM_BLANK};
}

static struct rx_term fresh_blank(struct rx_state *st)
{
    return blank_term(st->blanks++);
}

static bool iri_bad(uint8_t b)
{
    return b <= 0x20 || b == '<' || b == '>' || b == '"' || b == '{' || b == '}' || b == '|' || b == '^' || b == '`' ||
           b == '\\';
}

static uint8_t hex_digit(uint32_t v)
{
    return (uint8_t)(v < 10 ? '0' + v : 'a' + v - 10);
}

static cn_status iri_put(struct rx_state *st, const uint8_t *b, uint32_t n)
{
    uint32_t run = 0;
    for (uint32_t i = 0; i < n; i++) {
        if (!iri_bad(b[i])) continue;
        CN_TRY(out_bytes(st, b + run, i - run));
        const uint8_t esc[6] = {'\\', 'u', '0', '0', hex_digit((uint32_t)(b[i] >> 4)), hex_digit((uint32_t)(b[i] & 15))};
        CN_TRY(out_bytes(st, esc, 6));
        run = i + 1;
    }
    return out_bytes(st, b + run, n - run);
}

static cn_status put_iri(struct rx_state *st, struct rx_ref r)
{
    CN_TRY(out_ch(st, '<'));
    for (uint64_t done = 0; done < r.len;) {
        const uint32_t n = r.len - done < RX_BUF ? (uint32_t)(r.len - done) : RX_BUF;
        CN_TRY(stream_get(&st->pool, r.off + done, st->pbuf, n));
        CN_TRY(iri_put(st, st->pbuf, n));
        done += n;
    }
    return out_ch(st, '>');
}

static cn_status put_term(struct rx_state *st, struct rx_term t)
{
    if (t.kind == TM_BLANK) {
        CN_TRY(out_str(st, "_:x"));
        return out_u64(st, t.at);
    }
    return put_iri(st, (struct rx_ref){t.at, t.len});
}

static cn_status put_triple(struct rx_state *st, struct rx_term s, struct rx_ref p, struct rx_term o)
{
    CN_TRY(put_term(st, s));
    CN_TRY(out_ch(st, ' '));
    CN_TRY(put_iri(st, p));
    CN_TRY(out_ch(st, ' '));
    CN_TRY(put_term(st, o));
    return out_str(st, " .\n");
}

/* The ^^datatype or @language after a literal's closing quote. */
static cn_status put_suffix(struct rx_state *st, bool has_dt, struct rx_ref dt, const struct rx_scope *sc)
{
    if (has_dt) {
        CN_TRY(out_str(st, "^^"));
        return put_iri(st, dt);
    }
    if (sc->has_lang) {
        CN_TRY(out_ch(st, '@'));
        return copy_out(st, &st->pool, sc->lang.off, sc->lang.len, SK_OUT);
    }
    return CN_OK;
}

static cn_status put_attr_literal(struct rx_state *st, struct rx_term s, struct rx_ref p, struct io_xml_span v,
                                  const struct rx_scope *sc)
{
    CN_TRY(put_term(st, s));
    CN_TRY(out_ch(st, ' '));
    CN_TRY(put_iri(st, p));
    CN_TRY(out_str(st, " \""));
    CN_TRY(esc_span(st, SK_OUT, ESC_LIT, v));
    CN_TRY(out_ch(st, '"'));
    CN_TRY(put_suffix(st, false, (struct rx_ref){0, 0}, sc));
    return out_str(st, " .\n");
}

/* ---- IRIs in the pool ---- */

static cn_status is_absolute(struct rx_state *st, struct rx_ref r, bool *abs)
{
    *abs = false;
    for (uint64_t i = 0; i < r.len;) {
        const uint32_t n = r.len - i < RX_BUF ? (uint32_t)(r.len - i) : RX_BUF;
        CN_TRY(stream_get(&st->pool, r.off + i, st->kbuf, n));
        for (uint32_t j = 0; j < n; j++) {
            const uint8_t c = st->kbuf[j];
            const bool first = i + j == 0;
            const bool alpha = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
            if (c == ':' && !first) {
                *abs = true;
                return CN_OK;
            }
            if (first ? !alpha : !(alpha || (c >= '0' && c <= '9') || c == '+' || c == '-' || c == '.')) return CN_OK;
        }
        i += n;
    }
    return CN_OK;
}

static cn_status piece_push(void *ctx, const struct base_iri_piece *piece)
{
    struct rx_state *st = ctx;
    CN_TRY(pc_array_set(&st->pieces, st->pieces_top, piece));
    st->pieces_top++;
    return CN_OK;
}

static cn_status piece_pop(void *ctx, struct base_iri_piece *piece)
{
    struct rx_state *st = ctx;
    if (st->pieces_top == 0) return CN_ERR_INTERNAL;
    st->pieces_top--;
    return pc_array_get(&st->pieces, st->pieces_top, piece);
}

static cn_status src_read_at(const struct base_src *src, uint64_t off, uint8_t *dst, uint32_t cap, uint32_t *n)
{
    const struct rx_src *c = src->ctx;
    *n = src->len - off < cap ? (uint32_t)(src->len - off) : cap;
    return stream_get(&c->st->pool, c->r.off + off, dst, *n);
}

/* RFC 3986 5.2 resolution of in against base (empty when there is none), materialised at the end of the pool. */
static cn_status resolve_raw(struct rx_state *st, struct rx_ref in, struct rx_ref base, struct rx_ref *out)
{
    struct rx_src ref_src = {st, in}, base_src = {st, base};
    const struct base_src rs = {in.len, src_read_at, &ref_src};
    const struct base_src bs = {base.len, src_read_at, &base_src};
    const struct base_iri_stack stack = {piece_push, piece_pop, st};
    uint64_t len = 0;
    st->pieces_top = 0;
    CN_TRY(base_iri_resolve(&rs, &bs, &stack, &len));
    out->off = st->pool_len;
    for (uint64_t k = 0; k < st->pieces_top; k++) {
        struct base_iri_piece p;
        CN_TRY(pc_array_get(&st->pieces, k, &p));
        if (p.from == BASE_IRI_SLASH) {
            CN_TRY(pool_put(st, (const uint8_t *)"/", 1));
            continue;
        }
        const struct rx_ref src = p.from == BASE_IRI_BASE ? base : in;
        CN_TRY(copy_out(st, &st->pool, src.off + p.start, p.end - p.start, SK_POOL));
    }
    out->len = st->pool_len - out->off;
    return out->len == len ? CN_OK : CN_ERR_INTERNAL;
}

static cn_status resolve_iri(struct rx_state *st, uint64_t off, struct rx_ref in, const struct rx_scope *sc,
                             struct rx_ref *out)
{
    bool abs = false;
    CN_TRY(is_absolute(st, in, &abs));
    if (!sc->has_base && !abs) return rx_fail(st, off, "a relative IRI and no base IRI");
    CN_TRY(resolve_raw(st, in, sc->has_base ? sc->base : (struct rx_ref){0, 0}, out));
    CN_TRY(is_absolute(st, *out, &abs));
    return abs ? CN_OK : rx_fail(st, off, "a relative IRI and no base IRI");
}

/* A URI reference in an attribute, resolved against the element's base. */
static cn_status iri_value(struct rx_state *st, uint64_t off, struct io_xml_span v, const struct rx_scope *sc,
                           struct rx_ref *out)
{
    struct rx_ref r;
    CN_TRY(span_pool(st, v, &r));
    return resolve_iri(st, off, r, sc, out);
}

/* An element or attribute name: namespace then local name, which are absolute as they are. */
static cn_status name_iri(struct rx_state *st, uint64_t off, struct io_xml_span ns, struct io_xml_span local,
                          struct rx_ref *out)
{
    struct rx_ref part;
    out->off = st->pool_len;
    CN_TRY(span_pool(st, ns, &part));
    CN_TRY(span_pool(st, local, &part));
    out->len = st->pool_len - out->off;
    bool abs = false;
    CN_TRY(is_absolute(st, *out, &abs));
    return abs ? CN_OK : rx_fail(st, off, "an element or attribute name that is not an absolute IRI");
}

static cn_status li_iri(struct rx_state *st, uint64_t number, struct rx_ref *out)
{
    out->off = st->pool_len;
    CN_TRY(pool_copy(st, st->k[K_LI]));
    uint8_t digits[24];
    const uint32_t n = dec_format(number, digits);
    CN_TRY(pool_put(st, digits, n));
    out->len = st->pool_len - out->off;
    return CN_OK;
}

/* XML 1.0 NameStartChar, the ranges of the fifth edition. */
static bool name_start(uint32_t c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' || (c >= 0xC0 && c <= 0xD6) ||
           (c >= 0xD8 && c <= 0xF6) || (c >= 0xF8 && c <= 0x2FF) || (c >= 0x370 && c <= 0x37D) ||
           (c >= 0x37F && c <= 0x1FFF) || (c >= 0x200C && c <= 0x200D) || (c >= 0x2070 && c <= 0x218F) ||
           (c >= 0x2C00 && c <= 0x2FEF) || (c >= 0x3001 && c <= 0xD7FF) || (c >= 0xF900 && c <= 0xFDCF) ||
           (c >= 0xFDF0 && c <= 0xFFFD) || (c >= 0x10000 && c <= 0xEFFFF);
}

static bool name_char(uint32_t c)
{
    return name_start(c) || (c >= '0' && c <= '9') || c == '-' || c == '.' || c == 0xB7 || (c >= 0x300 && c <= 0x36F) ||
           (c >= 0x203F && c <= 0x2040);
}

/* The code point at offset at of the span, and its length in bytes; false when the bytes are not UTF-8. */
static bool span_code_point(struct io_nt_line *line, struct io_xml_span s, uint64_t at, uint32_t *cp, uint32_t *n)
{
    const int lead = io_nt_at(line, s.pos + at);
    if (lead < 0) return false;
    uint32_t len = 0;
    if (lead < 0x80) {
        len = 1;
    } else if ((lead & 0xE0) == 0xC0) {
        len = 2;
    } else if ((lead & 0xF0) == 0xE0) {
        len = 3;
    } else if ((lead & 0xF8) == 0xF0) {
        len = 4;
    } else {
        return false;
    }
    if (at + len > s.len) return false;
    uint32_t v = len == 1 ? (uint32_t)lead : (uint32_t)lead & (0xFFu >> (len + 1));
    for (uint32_t k = 1; k < len; k++) {
        const int b = io_nt_at(line, s.pos + at + k);
        if (b < 0x80 || b > 0xBF) return false;
        v = (v << 6) | ((uint32_t)b & 0x3F);
    }
    *cp = v;
    *n = len;
    return true;
}

/* An XML NCName: a name without a colon. */
static bool is_ncname(struct rx_state *st, struct io_xml_span s)
{
    if (s.len == 0) return false;
    struct io_nt_line *line = io_xml_text(&st->xml);
    for (uint64_t at = 0; at < s.len;) {
        uint32_t c = 0, n = 0;
        if (!span_code_point(line, s, at, &c, &n)) return false;
        if (c == ':' || (at == 0 ? !name_start(c) : !name_char(c))) return false;
        at += n;
    }
    return true;
}

/* ---- sets of pool strings, keyed by their bytes ---- */

static cn_status key_hash(struct rx_state *st, struct rx_ref key, uint64_t *h)
{
    uint64_t v = 1469598103934665603ull;
    for (uint64_t done = 0; done < key.len;) {
        const uint32_t n = key.len - done < RX_BUF ? (uint32_t)(key.len - done) : RX_BUF;
        CN_TRY(stream_get(&st->pool, key.off + done, st->kbuf, n));
        for (uint32_t i = 0; i < n; i++) {
            v ^= st->kbuf[i];
            v *= 1099511628211ull;
        }
        done += n;
    }
    *h = v;
    return CN_OK;
}

static cn_status ref_equal(struct rx_state *st, struct rx_ref a, struct rx_ref b, bool *same)
{
    *same = true;
    for (uint64_t done = 0; done < a.len;) {
        const uint32_t n = a.len - done < RX_BUF ? (uint32_t)(a.len - done) : RX_BUF;
        CN_TRY(stream_get(&st->pool, a.off + done, st->kbuf, n));
        CN_TRY(stream_get(&st->pool, b.off + done, st->pbuf, n));
        if (memcmp(st->kbuf, st->pbuf, n) != 0) {
            *same = false;
            return CN_OK;
        }
        done += n;
    }
    return CN_OK;
}

static cn_status set_grow(struct rx_state *st, struct rx_set *s)
{
    const uint64_t cap = s->cap == 0 ? 16 : s->cap * 2;
    pc_array_close(&s->slots);
    CN_TRY(pc_array_open(&s->slots, st->ctx, sizeof(uint64_t), 0));
    s->cap = cap;
    for (uint64_t i = 0; i < s->n; i++) {
        struct rx_entry e;
        CN_TRY(pc_array_get(&s->entries, i, &e));
        uint64_t idx = e.hash & (cap - 1);
        uint64_t slot = 0;
        CN_TRY(pc_array_get(&s->slots, idx, &slot));
        while (slot != 0) {
            idx = (idx + 1) & (cap - 1);
            CN_TRY(pc_array_get(&s->slots, idx, &slot));
        }
        const uint64_t mark = i + 1;
        CN_TRY(pc_array_set(&s->slots, idx, &mark));
    }
    return CN_OK;
}

/* The value of key's entry, or candidate for a key not in the set yet (then fresh). */
static cn_status set_add(struct rx_state *st, struct rx_set *s, struct rx_ref key, uint64_t candidate, uint64_t *value,
                         bool *fresh)
{
    uint64_t h = 0;
    CN_TRY(key_hash(st, key, &h));
    if ((s->n + 1) * 2 > s->cap) CN_TRY(set_grow(st, s));
    uint64_t idx = h & (s->cap - 1);
    for (;;) {
        uint64_t slot = 0;
        CN_TRY(pc_array_get(&s->slots, idx, &slot));
        if (slot == 0) break;
        struct rx_entry e;
        CN_TRY(pc_array_get(&s->entries, slot - 1, &e));
        if (e.hash == h && e.len == key.len) {
            bool same = false;
            CN_TRY(ref_equal(st, (struct rx_ref){e.off, e.len}, key, &same));
            if (same) {
                *value = e.value;
                *fresh = false;
                return CN_OK;
            }
        }
        idx = (idx + 1) & (s->cap - 1);
    }
    const struct rx_entry e = {key.off, key.len, candidate, h};
    CN_TRY(pc_array_set(&s->entries, s->n, &e));
    s->n++;
    const uint64_t mark = s->n;
    CN_TRY(pc_array_set(&s->slots, idx, &mark));
    *value = candidate;
    *fresh = true;
    return CN_OK;
}

/* rdf:ID: the statement or node IRI base#ID, each ID once under a base. */
static cn_status id_iri(struct rx_state *st, uint64_t off, struct io_xml_span v, const struct rx_scope *sc,
                        struct rx_ref *out)
{
    if (!is_ncname(st, v)) return rx_fail(st, off, "rdf:ID that is not an XML name");
    struct rx_ref hash = {st->pool_len, 0}, part;
    CN_TRY(pool_put(st, (const uint8_t *)"#", 1));
    CN_TRY(span_pool(st, v, &part));
    hash.len = st->pool_len - hash.off;
    struct rx_ref iri;
    CN_TRY(resolve_iri(st, off, hash, sc, &iri));
    uint64_t value = 0;
    bool fresh = false;
    CN_TRY(set_add(st, &st->ids, iri, 0, &value, &fresh));
    if (!fresh) return rx_fail(st, off, "the same rdf:ID twice under one base IRI");
    *out = iri;
    return CN_OK;
}

/* rdf:nodeID: one label per distinct value in the document. */
static cn_status nodeid_term(struct rx_state *st, uint64_t off, struct io_xml_span v, struct rx_term *out)
{
    if (!is_ncname(st, v)) return rx_fail(st, off, "rdf:nodeID that is not an XML name");
    struct rx_ref key;
    CN_TRY(span_pool(st, v, &key));
    uint64_t label = 0;
    bool fresh = false;
    CN_TRY(set_add(st, &st->nodes, key, st->blanks, &label, &fresh));
    if (fresh) st->blanks++;
    *out = blank_term(label);
    return CN_OK;
}

/* ---- the frames ---- */

static cn_status frame_peek(struct rx_state *st, struct rx_frame *f)
{
    if (st->depth == 0) return CN_ERR_INTERNAL;
    CN_TRY(pc_stack_pop(&st->frames, f));
    return pc_stack_push(&st->frames, f);
}

static cn_status frame_replace(struct rx_state *st, const struct rx_frame *f)
{
    struct rx_frame old;
    CN_TRY(pc_stack_pop(&st->frames, &old));
    return pc_stack_push(&st->frames, f);
}

static cn_status frame_push(struct rx_state *st, const struct rx_frame *f)
{
    CN_TRY(pc_stack_push(&st->frames, f));
    st->depth++;
    return CN_OK;
}

static cn_status frame_drop(struct rx_state *st)
{
    struct rx_frame old;
    CN_TRY(pc_stack_pop(&st->frames, &old));
    st->depth--;
    return CN_OK;
}

/* The subject of the property elements a frame holds. */
static struct rx_term children_subject(const struct rx_frame *f)
{
    return f->kind == FR_NODE ? f->subj : f->obj;
}

/* ---- literals and reified statements ---- */

/* The opening of a property's literal, from undecided whitespace or from the start of an XML literal. */
static cn_status literal_open(struct rx_state *st, struct rx_frame *f)
{
    const uint8_t sinks = keep_sinks(f->has_reif);
    CN_TRY(put_term(st, f->subj));
    CN_TRY(out_ch(st, ' '));
    CN_TRY(put_iri(st, f->pred));
    CN_TRY(out_str(st, " \""));
    f->lit_at = st->lit_len;
    if (f->state == ST_UNDECIDED) {
        CN_TRY(copy_out(st, &st->pool, f->held, st->pool_len - f->held, sinks));
        f->state = ST_LITERAL;
    }
    return CN_OK;
}

static cn_status literal_close(struct rx_state *st, struct rx_frame *f)
{
    CN_TRY(out_ch(st, '"'));
    CN_TRY(put_suffix(st, f->has_dt, f->dt, &f->sc));
    return out_str(st, " .\n");
}

/* The four statements of a reified triple, its object written from the kept literal when it is one. */
static cn_status reify(struct rx_state *st, const struct rx_frame *f)
{
    const struct rx_term s = iri_term(f->reif);
    CN_TRY(put_triple(st, s, st->k[K_TYPE], iri_term(st->k[K_STATEMENT])));
    CN_TRY(put_triple(st, s, st->k[K_SUBJECT], f->subj));
    CN_TRY(put_triple(st, s, st->k[K_PREDICATE], iri_term(f->pred)));
    if (f->state != ST_LITERAL && f->state != ST_XML) return put_triple(st, s, st->k[K_OBJECT], f->obj);
    CN_TRY(put_term(st, s));
    CN_TRY(out_ch(st, ' '));
    CN_TRY(put_iri(st, st->k[K_OBJECT]));
    CN_TRY(out_str(st, " \""));
    CN_TRY(copy_out(st, &st->lit, f->lit_at, st->lit_len - f->lit_at, SK_OUT));
    CN_TRY(out_ch(st, '"'));
    CN_TRY(put_suffix(st, f->has_dt, f->dt, &f->sc));
    return out_str(st, " .\n");
}

/* A property element's end: its literal closed, its collection closed, then its reification. */
static cn_status property_finish(struct rx_state *st, struct rx_frame *f)
{
    switch (f->state) {
    case ST_UNDECIDED:
        CN_TRY(literal_open(st, f));
        CN_TRY(literal_close(st, f));
        break;
    case ST_LITERAL:
    case ST_XML: CN_TRY(literal_close(st, f)); break;
    case ST_COLL:
        if (f->li == 0) {
            f->obj = iri_term(st->k[K_NIL]);
            CN_TRY(put_triple(st, f->subj, f->pred, f->obj));
        } else {
            CN_TRY(put_triple(st, f->tail, st->k[K_REST], iri_term(st->k[K_NIL])));
        }
        break;
    default: break;
    }
    return f->has_reif ? reify(st, f) : CN_OK;
}

/* ---- names and attributes ---- */

static uint8_t rdf_name(struct rx_state *st, struct io_xml_span ns, struct io_xml_span local)
{
    if (!span_is(st, ns, RDF_NS)) return RN_OTHER;
    static const struct {
        const char *name;
        uint8_t rn;
    } names[] = {
        {"RDF", RN_RDF},           {"ID", RN_ID},         {"about", RN_ABOUT},          {"nodeID", RN_NODEID},
        {"resource", RN_RESOURCE}, {"datatype", RN_DATATYPE}, {"parseType", RN_PARSETYPE}, {"type", RN_TYPE},
        {"Description", RN_DESCRIPTION}, {"li", RN_LI}, {"bagID", RN_OLD}, {"aboutEach", RN_OLD},
        {"aboutEachPrefix", RN_OLD},
    };
    for (uint32_t i = 0; i < sizeof names / sizeof names[0]; i++)
        if (span_is(st, local, names[i].name)) return names[i].rn;
    return RN_OTHER;
}

static bool forbidden_node(uint8_t rn)
{
    return rn == RN_RDF || rn == RN_ID || rn == RN_ABOUT || rn == RN_NODEID || rn == RN_RESOURCE || rn == RN_DATATYPE ||
           rn == RN_PARSETYPE || rn == RN_LI || rn == RN_OLD;
}

static bool forbidden_prop(uint8_t rn)
{
    return rn == RN_RDF || rn == RN_ID || rn == RN_ABOUT || rn == RN_NODEID || rn == RN_RESOURCE || rn == RN_DATATYPE ||
           rn == RN_PARSETYPE || rn == RN_DESCRIPTION || rn == RN_OLD;
}

/* What an attribute means on a node element (node true) or a property element. */
static cn_status attr_class(struct rx_state *st, const struct io_xml_event *ev, const struct io_xml_attr *a, bool node,
                            uint8_t *cls)
{
    if (a->ns.len == 0) {
        /* Names starting with xml are reserved and ignored; any other unqualified attribute is an error. */
        struct io_nt_line *line = io_xml_text(&st->xml);
        const bool reserved = a->local.len >= 3 && (io_nt_at(line, a->local.pos) | 0x20) == 'x' &&
                              (io_nt_at(line, a->local.pos + 1) | 0x20) == 'm' &&
                              (io_nt_at(line, a->local.pos + 2) | 0x20) == 'l';
        if (reserved) {
            *cls = AT_IGNORE;
            return CN_OK;
        }
        return rx_fail(st, ev->offset, "an attribute with no namespace");
    }
    if (span_is(st, a->ns, IO_XML_NS)) {
        *cls = span_is(st, a->local, "lang") ? AT_LANG : span_is(st, a->local, "base") ? AT_BASE : AT_IGNORE;
        return CN_OK;
    }
    const uint8_t rn = rdf_name(st, a->ns, a->local);
    switch (rn) {
    case RN_RDF:
    case RN_LI:
    case RN_DESCRIPTION:
    case RN_OLD: return rx_fail(st, ev->offset, "an rdf: name that is not allowed as an attribute");
    case RN_ID: *cls = AT_ID; return CN_OK;
    case RN_NODEID: *cls = AT_NODEID; return CN_OK;
    case RN_ABOUT:
        if (!node) return rx_fail(st, ev->offset, "rdf:about on a property element");
        *cls = AT_ABOUT;
        return CN_OK;
    case RN_RESOURCE:
    case RN_DATATYPE:
    case RN_PARSETYPE:
        if (node) return rx_fail(st, ev->offset, "an rdf: property attribute on a node element");
        *cls = rn == RN_RESOURCE ? AT_RESOURCE : rn == RN_DATATYPE ? AT_DATATYPE : AT_PARSETYPE;
        return CN_OK;
    case RN_TYPE: *cls = node ? AT_TYPE : AT_PROP; return CN_OK;
    default: *cls = AT_PROP; return CN_OK;
    }
}

static cn_status lang_set(struct rx_state *st, const struct io_xml_event *ev, struct io_xml_span v, struct rx_scope *sc)
{
    struct io_nt_line *line = io_xml_text(&st->xml);
    for (uint64_t i = 0; i < v.len; i++) {
        const int b = io_nt_at(line, v.pos + i);
        const bool ok = (b >= 'a' && b <= 'z') || (b >= 'A' && b <= 'Z') || (b >= '0' && b <= '9') || b == '-';
        if (!ok) return rx_fail(st, ev->offset, "an xml:lang value that is not a language tag");
    }
    CN_TRY(span_pool(st, v, &sc->lang));
    sc->has_lang = v.len > 0;
    return CN_OK;
}

static cn_status base_set(struct rx_state *st, const struct io_xml_event *ev, struct io_xml_span v, struct rx_scope *sc)
{
    struct rx_ref in;
    CN_TRY(span_pool(st, v, &in));
    struct rx_ref out;
    CN_TRY(resolve_iri(st, ev->offset, in, sc, &out));
    sc->base = out;
    sc->has_base = true;
    return CN_OK;
}

/* xml:lang and xml:base of an element, applied to its scope. */
static cn_status scope_attrs(struct rx_state *st, const struct io_xml_event *ev, struct rx_scope *sc, bool node)
{
    for (uint32_t i = 0; i < ev->n_attrs; i++) {
        struct io_xml_attr a;
        CN_TRY(io_xml_attr(&st->xml, i, &a));
        uint8_t cls = AT_IGNORE;
        CN_TRY(attr_class(st, ev, &a, node, &cls));
        if (cls == AT_LANG) CN_TRY(lang_set(st, ev, a.value, sc));
        if (cls == AT_BASE) CN_TRY(base_set(st, ev, a.value, sc));
    }
    return CN_OK;
}

static uint8_t parse_kind(struct rx_state *st, struct io_xml_span v)
{
    if (span_is(st, v, "Resource")) return PT_RESOURCE;
    if (span_is(st, v, "Collection")) return PT_COLLECTION;
    return PT_LITERAL;
}

/* The property attributes of one element, written as literals about subj. */
static cn_status props_on(struct rx_state *st, const struct io_xml_event *ev, struct rx_term subj,
                          const struct rx_scope *sc)
{
    for (uint32_t i = 0; i < ev->n_attrs; i++) {
        struct io_xml_attr a;
        CN_TRY(io_xml_attr(&st->xml, i, &a));
        uint8_t cls = AT_IGNORE;
        CN_TRY(attr_class(st, ev, &a, false, &cls));
        if (cls != AT_PROP) continue;
        struct rx_ref p;
        CN_TRY(name_iri(st, ev->offset, a.ns, a.local, &p));
        CN_TRY(put_attr_literal(st, subj, p, a.value, sc));
    }
    return CN_OK;
}

/* ---- elements ---- */

static cn_status rdf_root(struct rx_state *st, const struct io_xml_event *ev)
{
    struct rx_frame f = {0};
    f.kind = FR_RDF;
    f.sc = st->doc;
    CN_TRY(scope_attrs(st, ev, &f.sc, true));
    return frame_push(st, &f);
}

static cn_status node_element(struct rx_state *st, const struct io_xml_event *ev, struct rx_frame *parent)
{
    const uint8_t rn = rdf_name(st, ev->ns, ev->local);
    if (ev->ns.len == 0) return rx_fail(st, ev->offset, "an element with no namespace");
    if (forbidden_node(rn)) return rx_fail(st, ev->offset, "a name rdf:RDF does not allow as a node element");
    struct rx_scope sc = parent != nullptr ? parent->sc : st->doc;
    CN_TRY(scope_attrs(st, ev, &sc, true));

    uint32_t keys = 0;
    uint8_t key_cls = AT_IGNORE;
    struct io_xml_span key_v = {0, 0};
    for (uint32_t i = 0; i < ev->n_attrs; i++) {
        struct io_xml_attr a;
        CN_TRY(io_xml_attr(&st->xml, i, &a));
        uint8_t cls = AT_IGNORE;
        CN_TRY(attr_class(st, ev, &a, true, &cls));
        if (cls == AT_ID || cls == AT_ABOUT || cls == AT_NODEID) {
            keys++;
            key_cls = cls;
            key_v = a.value;
        }
    }
    if (keys > 1) return rx_fail(st, ev->offset, "rdf:ID, rdf:about and rdf:nodeID given together");

    struct rx_term subj;
    if (keys == 0) {
        subj = fresh_blank(st);
    } else if (key_cls == AT_NODEID) {
        CN_TRY(nodeid_term(st, ev->offset, key_v, &subj));
    } else if (key_cls == AT_ABOUT) {
        struct rx_ref r;
        CN_TRY(iri_value(st, ev->offset, key_v, &sc, &r));
        subj = iri_term(r);
    } else {
        struct rx_ref r;
        CN_TRY(id_iri(st, ev->offset, key_v, &sc, &r));
        subj = iri_term(r);
    }

    if (parent != nullptr && parent->kind == FR_PROP) {
        if (parent->state == ST_UNDECIDED) {
            if (parent->has_dt) return rx_fail(st, ev->offset, "rdf:datatype on a property with a node element");
            CN_TRY(put_triple(st, parent->subj, parent->pred, subj));
            parent->state = ST_RESOURCE;
            parent->obj = subj;
            CN_TRY(frame_replace(st, parent));
        } else if (parent->state == ST_COLL) {
            const struct rx_term cell = fresh_blank(st);
            if (parent->li == 0) {
                CN_TRY(put_triple(st, parent->subj, parent->pred, cell));
                parent->obj = cell;
            } else {
                CN_TRY(put_triple(st, parent->tail, st->k[K_REST], cell));
            }
            CN_TRY(put_triple(st, cell, st->k[K_FIRST], subj));
            parent->tail = cell;
            parent->li++;
            CN_TRY(frame_replace(st, parent));
        }
    }

    if (rn != RN_DESCRIPTION) {
        struct rx_ref type;
        CN_TRY(name_iri(st, ev->offset, ev->ns, ev->local, &type));
        CN_TRY(put_triple(st, subj, st->k[K_TYPE], iri_term(type)));
    }
    for (uint32_t i = 0; i < ev->n_attrs; i++) {
        struct io_xml_attr a;
        CN_TRY(io_xml_attr(&st->xml, i, &a));
        uint8_t cls = AT_IGNORE;
        CN_TRY(attr_class(st, ev, &a, true, &cls));
        if (cls == AT_PROP) {
            struct rx_ref p;
            CN_TRY(name_iri(st, ev->offset, a.ns, a.local, &p));
            CN_TRY(put_attr_literal(st, subj, p, a.value, &sc));
        } else if (cls == AT_TYPE) {
            struct rx_ref v;
            CN_TRY(iri_value(st, ev->offset, a.value, &sc, &v));
            CN_TRY(put_triple(st, subj, st->k[K_TYPE], iri_term(v)));
        }
    }

    struct rx_frame f = {0};
    f.kind = FR_NODE;
    f.sc = sc;
    f.subj = subj;
    f.li = 1;
    return frame_push(st, &f);
}

static cn_status property_element(struct rx_state *st, const struct io_xml_event *ev, struct rx_frame *parent)
{
    const uint8_t rn = rdf_name(st, ev->ns, ev->local);
    if (ev->ns.len == 0) return rx_fail(st, ev->offset, "an element with no namespace");
    if (forbidden_prop(rn)) return rx_fail(st, ev->offset, "a name rdf:RDF does not allow as a property element");
    const struct rx_term psubj = children_subject(parent);
    struct rx_frame f = {0};
    f.kind = FR_PROP;
    f.subj = psubj;
    f.sc = parent->sc;
    CN_TRY(scope_attrs(st, ev, &f.sc, false));
    if (rn == RN_LI) {
        CN_TRY(li_iri(st, parent->li, &f.pred));
        parent->li++;
    } else {
        CN_TRY(name_iri(st, ev->offset, ev->ns, ev->local, &f.pred));
    }

    uint8_t parse = PT_NONE;
    bool has_id = false, has_res = false, has_node = false, has_dt = false;
    struct io_xml_span id_v = {0, 0}, res_v = {0, 0}, node_v = {0, 0}, dt_v = {0, 0};
    uint32_t n_props = 0;
    for (uint32_t i = 0; i < ev->n_attrs; i++) {
        struct io_xml_attr a;
        CN_TRY(io_xml_attr(&st->xml, i, &a));
        uint8_t cls = AT_IGNORE;
        CN_TRY(attr_class(st, ev, &a, false, &cls));
        switch (cls) {
        case AT_ID: has_id = true; id_v = a.value; break;
        case AT_RESOURCE: has_res = true; res_v = a.value; break;
        case AT_NODEID: has_node = true; node_v = a.value; break;
        case AT_DATATYPE: has_dt = true; dt_v = a.value; break;
        case AT_PARSETYPE: parse = parse_kind(st, a.value); break;
        case AT_PROP: n_props++; break;
        default: break;
        }
    }
    if (parse != PT_NONE) {
        if (has_res || has_node || has_dt) return rx_fail(st, ev->offset, "rdf:parseType with rdf:resource, rdf:nodeID or rdf:datatype");
        if (n_props > 0) return rx_fail(st, ev->offset, "a property attribute with rdf:parseType");
    } else if ((has_res || has_node) && has_dt) {
        return rx_fail(st, ev->offset, "rdf:datatype with rdf:resource or rdf:nodeID");
    }
    if (has_res && has_node) return rx_fail(st, ev->offset, "rdf:resource and rdf:nodeID given together");

    if (has_id) {
        CN_TRY(id_iri(st, ev->offset, id_v, &f.sc, &f.reif));
        f.has_reif = true;
    }
    if (has_dt) {
        CN_TRY(iri_value(st, ev->offset, dt_v, &f.sc, &f.dt));
        f.has_dt = true;
    }

    if (parse == PT_RESOURCE) {
        const struct rx_term b = fresh_blank(st);
        CN_TRY(put_triple(st, psubj, f.pred, b));
        f.state = ST_PARSE;
        f.obj = b;
        f.li = 1;
    } else if (parse == PT_COLLECTION) {
        f.state = ST_COLL;
    } else if (parse == PT_LITERAL) {
        f.state = ST_XML;
        f.dt = st->k[K_XMLLIT];
        f.has_dt = true;
        CN_TRY(literal_open(st, &f));
    } else if (has_res || has_node) {
        struct rx_term obj;
        if (has_res) {
            struct rx_ref r;
            CN_TRY(iri_value(st, ev->offset, res_v, &f.sc, &r));
            obj = iri_term(r);
        } else {
            CN_TRY(nodeid_term(st, ev->offset, node_v, &obj));
        }
        f.state = ST_EMPTY;
        f.obj = obj;
        CN_TRY(put_triple(st, psubj, f.pred, obj));
        if (n_props > 0) CN_TRY(props_on(st, ev, obj, &f.sc));
    } else if (n_props > 0) {
        const struct rx_term b = fresh_blank(st);
        f.state = ST_EMPTY;
        f.obj = b;
        CN_TRY(put_triple(st, psubj, f.pred, b));
        CN_TRY(props_on(st, ev, b, &f.sc));
    } else {
        f.state = ST_UNDECIDED;
        f.held = st->pool_len;
    }

    CN_TRY(frame_replace(st, parent));
    return frame_push(st, &f);
}

/* An element inside an XML literal: its start tag in canonical form. */
static cn_status xel_top(struct rx_state *st, struct rx_xel *out)
{
    CN_TRY(pc_stack_pop(&st->xstk, out));
    return pc_stack_push(&st->xstk, out);
}

static cn_status xml_start(struct rx_state *st, const struct io_xml_event *ev, struct rx_frame *top)
{
    const uint8_t sinks = keep_sinks(top->has_reif);
    struct rx_xel cur = {0};
    if (st->xdepth > 0) CN_TRY(xel_top(st, &cur));
    struct rx_xel next = cur;
    CN_TRY(sink_str(st, sinks, "<"));
    CN_TRY(esc_span(st, sinks, ESC_NONE, ev->local));
    if (ev->ns.len > 0) {
        bool same = false;
        if (cur.has_def) CN_TRY(span_is_ref(st, ev->ns, cur.def, &same));
        if (!same) {
            CN_TRY(sink_str(st, sinks, " xmlns=\""));
            CN_TRY(esc_span(st, sinks, ESC_ATTR, ev->ns));
            CN_TRY(sink_str(st, sinks, "\""));
            CN_TRY(span_pool(st, ev->ns, &next.def));
            next.has_def = true;
        }
    } else if (cur.has_def) {
        CN_TRY(sink_str(st, sinks, " xmlns=\"\""));
        next.has_def = false;
    }

    bool have_prev = false;
    struct io_xml_attr prev = {0};
    for (uint32_t k = 0; k < ev->n_attrs; k++) {
        struct io_xml_attr best = {0};
        bool found = false;
        for (uint32_t i = 0; i < ev->n_attrs; i++) {
            struct io_xml_attr a;
            CN_TRY(io_xml_attr(&st->xml, i, &a));
            if (have_prev && attr_cmp(st, &a, &prev) <= 0) continue;
            if (!found || attr_cmp(st, &a, &best) < 0) {
                best = a;
                found = true;
            }
        }
        if (!found) break;
        CN_TRY(sink_str(st, sinks, " "));
        if (best.ns.len > 0) {
            if (!span_is(st, best.ns, IO_XML_NS)) {
                st->err->offset = ev->offset;
                st->err->reason = "a namespaced attribute inside rdf:parseType Literal, whose prefix is not known";
                return CN_ERR_UNSUPPORTED;
            }
            CN_TRY(sink_str(st, sinks, "xml:"));
        }
        CN_TRY(esc_span(st, sinks, ESC_NONE, best.local));
        CN_TRY(sink_str(st, sinks, "=\""));
        CN_TRY(esc_span(st, sinks, ESC_ATTR, best.value));
        CN_TRY(sink_str(st, sinks, "\""));
        prev = best;
        have_prev = true;
    }
    CN_TRY(sink_str(st, sinks, ">"));
    CN_TRY(pc_stack_push(&st->xstk, &next));
    st->xdepth++;
    top->xml_depth++;
    return frame_replace(st, top);
}

static cn_status xml_end(struct rx_state *st, const struct io_xml_event *ev, struct rx_frame *top)
{
    const uint8_t sinks = keep_sinks(top->has_reif);
    struct rx_xel done;
    CN_TRY(pc_stack_pop(&st->xstk, &done));
    st->xdepth--;
    CN_TRY(sink_str(st, sinks, "</"));
    CN_TRY(esc_span(st, sinks, ESC_NONE, ev->local));
    CN_TRY(sink_str(st, sinks, ">"));
    top->xml_depth--;
    return frame_replace(st, top);
}

static cn_status start_element(struct rx_state *st, const struct io_xml_event *ev)
{
    if (st->depth == 0) {
        if (rdf_name(st, ev->ns, ev->local) == RN_RDF) return rdf_root(st, ev);
        return node_element(st, ev, nullptr);
    }
    struct rx_frame top;
    CN_TRY(frame_peek(st, &top));
    if (top.kind == FR_RDF) {
        if (rdf_name(st, ev->ns, ev->local) == RN_RDF) return rx_fail(st, ev->offset, "rdf:RDF inside rdf:RDF");
        return node_element(st, ev, &top);
    }
    if (top.kind == FR_NODE) return property_element(st, ev, &top);
    switch (top.state) {
    case ST_XML: return xml_start(st, ev, &top);
    case ST_PARSE: return property_element(st, ev, &top);
    case ST_UNDECIDED:
    case ST_COLL: return node_element(st, ev, &top);
    case ST_LITERAL: return rx_fail(st, ev->offset, "an element inside a property with literal text");
    case ST_EMPTY: return rx_fail(st, ev->offset, "an element inside a property with rdf:resource or property attributes");
    default: return rx_fail(st, ev->offset, "a second node element inside a property");
    }
}

static cn_status end_element(struct rx_state *st, const struct io_xml_event *ev)
{
    struct rx_frame top;
    CN_TRY(frame_peek(st, &top));
    if (top.kind == FR_PROP && top.state == ST_XML && top.xml_depth > 0) return xml_end(st, ev, &top);
    CN_TRY(frame_drop(st));
    return top.kind == FR_PROP ? property_finish(st, &top) : CN_OK;
}

static cn_status text_event(struct rx_state *st, const struct io_xml_event *ev)
{
    struct rx_frame top;
    CN_TRY(frame_peek(st, &top));
    if (top.kind != FR_PROP) {
        return span_ws(st, ev->text) ? CN_OK : rx_fail(st, ev->offset, "text where only elements may be");
    }
    const uint8_t sinks = keep_sinks(top.has_reif);
    switch (top.state) {
    case ST_XML: return esc_span(st, sinks, ESC_TEXT, ev->text);
    case ST_LITERAL: return esc_span(st, sinks, ESC_LIT, ev->text);
    case ST_UNDECIDED:
        if (span_ws(st, ev->text)) return esc_span(st, SK_POOL, ESC_LIT, ev->text);
        CN_TRY(literal_open(st, &top));
        CN_TRY(frame_replace(st, &top));
        return esc_span(st, sinks, ESC_LIT, ev->text);
    default:
        return span_ws(st, ev->text) ? CN_OK : rx_fail(st, ev->offset, "text in a property element with no literal value");
    }
}

static cn_status run(struct rx_state *st)
{
    for (;;) {
        struct io_xml_event ev;
        CN_TRY(io_xml_next(&st->xml, &ev, st->err));
        switch (ev.kind) {
        case IO_XML_START: CN_TRY(start_element(st, &ev)); break;
        case IO_XML_END: CN_TRY(end_element(st, &ev)); break;
        case IO_XML_TEXT: CN_TRY(text_event(st, &ev)); break;
        case IO_XML_DONE: return CN_OK;
        default: return CN_ERR_INTERNAL;
        }
    }
}

static cn_status set_open(struct rx_state *st, struct rx_set *s)
{
    CN_TRY(pc_array_open(&s->entries, st->ctx, sizeof(struct rx_entry), 0));
    return CN_OK;
}

static cn_status rx_open(struct rx_state *st, const struct io_options *options, struct io_conv_in *in)
{
    struct run_ctx *ctx = st->ctx;
    CN_TRY(tmp_stream_create(ctx, TMP_REWINDABLE, &st->pool));
    CN_TRY(tmp_stream_create(ctx, TMP_REWINDABLE, &st->lit));
    CN_TRY(pc_stack_open(&st->frames, ctx, sizeof(struct rx_frame)));
    CN_TRY(pc_stack_open(&st->xstk, ctx, sizeof(struct rx_xel)));
    CN_TRY(pc_array_open(&st->pieces, ctx, sizeof(struct base_iri_piece), 0));
    CN_TRY(set_open(st, &st->ids));
    CN_TRY(set_open(st, &st->nodes));
    static const char *const names[K_COUNT] = {
        RDF_NS "type",      RDF_NS "Statement", RDF_NS "subject", RDF_NS "predicate", RDF_NS "object",
        RDF_NS "first",     RDF_NS "rest",      RDF_NS "nil",     RDF_NS "XMLLiteral", RDF_NS "_",
    };
    for (uint32_t i = 0; i < K_COUNT; i++) CN_TRY(pool_const(st, names[i], &st->k[i]));
    if (options != nullptr && options->base_iri.len > 0) {
        st->doc.base.off = st->pool_len;
        CN_TRY(io_conv_base(&options->base_iri, &st->pool));
        st->pool_len += options->base_iri.len;
        st->doc.base.len = options->base_iri.len;
        st->doc.has_base = true;
    }
    CN_TRY(io_xml_open(&st->xml, ctx, options, in));
    st->xml_open = true;
    return CN_OK;
}

static void rx_close(struct rx_state *st)
{
    if (st->xml_open) io_xml_close(&st->xml);
    pc_stack_close(&st->frames);
    pc_stack_close(&st->xstk);
    pc_array_close(&st->pieces);
    pc_array_close(&st->ids.slots);
    pc_array_close(&st->ids.entries);
    pc_array_close(&st->nodes.slots);
    pc_array_close(&st->nodes.entries);
    tmp_stream_drop(&st->pool);
    tmp_stream_drop(&st->lit);
}

cn_status io_conv_rdfxml(struct run_ctx *ctx, const struct io_options *options, struct io_conv_in *in,
                         struct tmp_stream *out, struct io_conv_error *err)
{
    mem_slab slab = {nullptr};
    CN_TRY(mem_slab_get(ctx->runtime, ctx->account, &slab));
    struct rx_state *st = slab.ptr;
    memset(st, 0, sizeof *st);
    st->ctx = ctx;
    st->opt = options;
    st->out = out;
    st->err = err;
    cn_status status = rx_open(st, options, in);
    if (status == CN_OK) status = run(st);
    if (status == CN_OK) status = out_flush(st);
    rx_close(st);
    mem_slab_put(ctx->runtime, ctx->account, slab);
    return status;
}
