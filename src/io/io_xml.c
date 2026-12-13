/* The XML 1.0 tokenizer (Fifth Edition) with Namespaces in XML 1.0, non-validating. The document is decoded one code
 * point at a time (CR and CRLF read as LF), and each read says which source it takes from: the document, or an
 * entity's replacement text on a frame stack. Declared names, values and namespace IRIs share one temp stream. The
 * event being built lives in a slab, or in a temp stream once it outgrows one. Open elements and namespace bindings
 * sit in paged stacks and arrays, so nesting has no limit. */
#include "io_xml.h"

#include <string.h>

enum : uint32_t {
    XML_TEXT_FLUSH = 32768 - 8, /* a text event is cut here; one more append adds at most 6 bytes */
    XML_CHUNK = 256,
    XML_BUCKETS = 1024, /* records 0 to XML_BUCKETS - 1 head the hash chains */
    XML_LOCAL_NAME = 24,
    XML_NS_LEN = 36,
};
static_assert(sizeof IO_XML_NS - 1 == XML_NS_LEN);

enum xml_mode : uint8_t { GET_CONTENT, GET_MARKUP, GET_LIT };
enum xml_enc : uint8_t { ENC_UTF8, ENC_ASCII, ENC_LATIN1, ENC_UTF16LE, ENC_UTF16BE };
enum xml_sink : uint8_t { SK_EV, SK_STORE, SK_NAME, SK_NONE };
enum xml_where : uint8_t { WH_EV, WH_STORE, WH_LOCAL, WH_STASH };
enum : uint32_t { STASH_PAGE = 256 };
enum xml_phase : uint8_t { PH_START, PH_PROLOG, PH_CONTENT, PH_EPILOG, PH_DONE };
enum xml_kind : uint8_t { XR_HEAD, XR_GE, XR_PE, XR_ATT, XR_BIND };
enum : uint8_t { XF_EXT = 1, XF_UNPARSED = 2, XF_CDATA = 4, XF_DEFAULT = 8, XF_ACTIVE = 16 };
enum : uint8_t { M_RECS = 1, M_ATTRS = 2, M_SCOPE = 4, M_FRAMES = 8, M_STORE = 16, M_STASH = 32, M_HEADS = 64 };

struct xml_span {
    uint64_t pos;
    uint64_t len;
    uint8_t where;
};

struct xml_name {
    struct xml_span span;
    uint64_t colon_at;
    uint32_t colons;
    bool bad_part; /* a name after its colon that does not start an NCName */
};

/* A declaration or binding in the chains: an entity, an attribute default, a namespace binding. */
struct xml_rec {
    uint64_t key_pos, key_len; /* in the store */
    uint64_t sub_pos, sub_len; /* XR_ATT: the attribute's name */
    uint64_t val_pos, val_len; /* the value, the default or the namespace IRI */
    uint32_t next;             /* the next record of the chain, 0 at its end */
    uint32_t prefix;           /* XR_ATT: the prefix's length, 0 when unprefixed */
    uint8_t kind, flags;
};

/* An entity being read: its replacement text in the store, read a chunk at a time into the frame buffer. */
struct xml_frame {
    uint64_t off, len, at, ref_off;
    uint32_t rec, depth;
    uint16_t buf_pos, buf_len;
    bool pe, pad_before, pad_after;
};

/* An open element: its qualified name in the stash, its namespace IRI, the records of its bindings, and the stash and
 * entity frame it was opened in. */
struct xml_scope {
    uint64_t name_pos, ns_pos, ns_len, stash_mark, frame_depth;
    uint32_t name_len, local_off, rec_mark;
    uint8_t ns_where;
};

/* An attribute of the start tag being read: its event spans, its name as written, its offset, and its link in the
 * duplicate check's table (next is an index plus one, 0 at the chain's end). */
struct xml_attr {
    struct io_xml_attr a;
    struct io_xml_span raw;
    uint64_t off;
    uint32_t next, hash;
};

/* The event being built: a slab, or a temp stream once it holds more than a slab. */
struct xml_buf {
    uint64_t total;
    mem_slab slab;
    bool spilled;
};

/* The large parts, kept in a slab of their own so the state itself stays under its handle's size: the line an event
 * hands out, the declared names and values, the event's spill stream, the stash of open elements' names and bindings
 * (a page per STASH_PAGE bytes, LIFO), and the duplicate check's table. */
struct xml_aux {
    struct io_nt_line text;
    struct tmp_stream store;
    struct tmp_stream ev_stream;
    struct pc_array stash;
    struct pc_array heads;
};

struct xml_state {
    struct run_ctx *ctx;
    struct io_conv_error *err;
    struct io_conv_in in;
    mem_slab aux_slab;
    struct xml_aux *aux;
    struct xml_buf ev;
    struct pc_array recs;
    struct pc_array attrs;
    struct xml_scope cur;
    struct pc_stack scope;
    struct pc_stack frames;
    struct xml_frame top;
    uint64_t stash_top;
    uint32_t heads_size;
    mem_slab win;
    mem_slab fbuf;
    uint8_t nm[XML_LOCAL_NAME];
    uint64_t entities_max, expansion_max, refs, produced;
    uint64_t win_base, bom_len;
    uint64_t lt_off, empty_off, text_off, pend_off1, pend_off2, peek_off, pb_off;
    uint64_t nm_store;
    uint32_t peek_cp, pb_cp;
    uint32_t win_len, win_pos;
    uint32_t n_frames, n_open, n_attrs, rec_top, depth_max, nm_len;
    cn_status failed;
    uint8_t phase, enc, pend, made;
    bool peek_valid, pb_valid, win_eof, detected16, has_ext, doctype_seen, pending_empty, lt_pending, cdata, nm_spill;
};
static_assert(sizeof(struct xml_state) <= sizeof(((struct io_xml *)0)->state));

static struct xml_state *st_of(struct io_xml *x)
{
    return (struct xml_state *)x->state;
}

static uint64_t doc_off(const struct xml_state *st)
{
    return st->win_base + st->win_pos;
}

static cn_status refuse(struct xml_state *st, cn_status code, uint64_t off, const char *reason)
{
    if (st->err != nullptr) {
        st->err->offset = off;
        st->err->reason = reason;
    }
    return code;
}

static cn_status fail(struct xml_state *st, uint64_t off, const char *reason)
{
    return refuse(st, CN_ERR_IMPORT_CORRUPT, off, reason);
}

/* Characters */

static bool is_space(uint32_t c)
{
    return c == 0x20 || c == 0x9 || c == 0xA || c == 0xD;
}

static bool is_name_start(uint32_t c)
{
    return c == ':' || (c >= 'A' && c <= 'Z') || c == '_' || (c >= 'a' && c <= 'z') || (c >= 0xC0 && c <= 0xD6) ||
           (c >= 0xD8 && c <= 0xF6) || (c >= 0xF8 && c <= 0x2FF) || (c >= 0x370 && c <= 0x37D) ||
           (c >= 0x37F && c <= 0x1FFF) || (c >= 0x200C && c <= 0x200D) || (c >= 0x2070 && c <= 0x218F) ||
           (c >= 0x2C00 && c <= 0x2FEF) || (c >= 0x3001 && c <= 0xD7FF) || (c >= 0xF900 && c <= 0xFDCF) ||
           (c >= 0xFDF0 && c <= 0xFFFD) || (c >= 0x10000 && c <= 0xEFFFF);
}

static bool is_name_char(uint32_t c)
{
    return is_name_start(c) || c == '-' || c == '.' || (c >= '0' && c <= '9') || c == 0xB7 ||
           (c >= 0x300 && c <= 0x36F) || (c >= 0x203F && c <= 0x2040);
}

static bool is_xml_char(uint32_t c)
{
    return c == 0x9 || c == 0xA || c == 0xD || (c >= 0x20 && c <= 0xD7FF) || (c >= 0xE000 && c <= 0xFFFD) ||
           (c >= 0x10000 && c <= 0x10FFFF);
}

static uint32_t utf8_len(uint32_t c)
{
    return c < 0x80 ? 1 : c < 0x800 ? 2 : c < 0x10000 ? 3 : 4;
}

static uint32_t chunk_of(uint64_t remaining)
{
    return (uint32_t)(remaining < XML_CHUNK ? remaining : XML_CHUNK);
}

/* The document's bytes: the window slab holds what the source gave and has not been read yet. */

static cn_status win_fill(struct xml_state *st, uint32_t want)
{
    if (st->win.ptr == nullptr) CN_TRY(mem_slab_get(st->ctx->runtime, st->ctx->account, &st->win));
    if (st->win_len - st->win_pos >= want || st->win_eof) return CN_OK;
    if (st->win_pos > 0) {
        uint32_t keep = st->win_len - st->win_pos;
        memmove(st->win.ptr, (uint8_t *)st->win.ptr + st->win_pos, keep);
        st->win_base += st->win_pos;
        st->win_len = keep;
        st->win_pos = 0;
    }
    while (!st->win_eof && st->win_len - st->win_pos < want) {
        uint32_t got = 0;
        cn_status status = st->in.read(st->in.ctx, (uint8_t *)st->win.ptr + st->win_len, MEM_SLAB_BYTES - st->win_len,
                                       &got);
        if (status != CN_OK && status != CN_EOF) return status;
        if (got == 0) st->win_eof = true;
        else st->win_len += got;
    }
    return CN_OK;
}

static cn_status doc_byte(struct xml_state *st, uint8_t *b)
{
    if (st->win_pos == st->win_len) {
        CN_TRY(win_fill(st, 1));
        if (st->win_pos == st->win_len) return CN_EOF;
    }
    *b = ((uint8_t *)st->win.ptr)[st->win_pos++];
    return CN_OK;
}

static cn_status doc_unit16(struct xml_state *st, uint32_t *unit)
{
    uint8_t a = 0, b = 0;
    cn_status s = doc_byte(st, &a);
    if (s != CN_OK) return s;
    s = doc_byte(st, &b);
    if (s == CN_EOF) return fail(st, doc_off(st) - 1, "a UTF-16 unit cut at the end");
    CN_TRY(s);
    *unit = st->enc == ENC_UTF16LE ? (((uint32_t)b << 8) | a) : (((uint32_t)a << 8) | b);
    return CN_OK;
}

static cn_status doc_raw(struct xml_state *st, uint32_t *cp, uint64_t *off)
{
    if (st->enc == ENC_UTF16LE || st->enc == ENC_UTF16BE) {
        uint64_t at = doc_off(st);
        uint32_t u = 0;
        CN_TRY(doc_unit16(st, &u));
        if (u >= 0xDC00 && u <= 0xDFFF) return fail(st, at, "a lone surrogate in UTF-16");
        if (u >= 0xD800 && u <= 0xDBFF) {
            uint32_t lo = 0;
            cn_status s = doc_unit16(st, &lo);
            if (s == CN_EOF) return fail(st, at, "a lone surrogate in UTF-16");
            CN_TRY(s);
            if (lo < 0xDC00 || lo > 0xDFFF) return fail(st, at, "a lone surrogate in UTF-16");
            u = 0x10000 + ((u - 0xD800) << 10) + (lo - 0xDC00);
        }
        if (!is_xml_char(u)) return fail(st, at, "a character not allowed in XML");
        *cp = u;
        *off = at;
        return CN_OK;
    }
    uint64_t at = doc_off(st);
    uint8_t b0 = 0;
    CN_TRY(doc_byte(st, &b0));
    uint32_t c = b0;
    if (st->enc == ENC_ASCII && b0 >= 0x80) return fail(st, at, "a byte above 0x7F in a US-ASCII document");
    if (st->enc == ENC_UTF8 && b0 >= 0x80) {
        uint32_t n = b0 >= 0xF0 && b0 <= 0xF4 ? 4u : b0 >= 0xE0 && b0 <= 0xEF ? 3u : b0 >= 0xC2 && b0 <= 0xDF ? 2u : 0u;
        if (n == 0) return fail(st, at, "invalid UTF-8");
        c = b0 & (0xFFu >> (n + 1));
        for (uint32_t i = 1; i < n; i++) {
            uint8_t b = 0;
            cn_status s = doc_byte(st, &b);
            if (s == CN_EOF) return fail(st, at, "invalid UTF-8");
            CN_TRY(s);
            if ((b & 0xC0) != 0x80) return fail(st, at, "invalid UTF-8");
            c = (c << 6) | (b & 0x3Fu);
        }
        static const uint32_t least[] = {0, 0, 0x80, 0x800, 0x10000};
        if (c < least[n] || c > 0x10FFFF || (c >= 0xD800 && c <= 0xDFFF)) return fail(st, at, "invalid UTF-8");
    }
    if (!is_xml_char(c)) return fail(st, at, "a character not allowed in XML");
    *cp = c;
    *off = at;
    return CN_OK;
}

/* The next document character, with CR and CRLF read as LF. CN_EOF at the document's end. */
static cn_status doc_cp(struct xml_state *st, uint32_t *cp, uint64_t *off)
{
    if (st->pb_valid) {
        st->pb_valid = false;
        *cp = st->pb_cp;
        *off = st->pb_off;
        return CN_OK;
    }
    CN_TRY(doc_raw(st, cp, off));
    if (*cp != 0xD) return CN_OK;
    *cp = 0xA;
    uint32_t c2 = 0;
    uint64_t o2 = 0;
    cn_status s = doc_raw(st, &c2, &o2);
    if (s == CN_EOF) return CN_OK;
    CN_TRY(s);
    if (c2 != 0xA) {
        st->pb_valid = true;
        st->pb_cp = c2;
        st->pb_off = o2;
    }
    return CN_OK;
}

/* Store and event buffer */

static cn_status stream_read(struct tmp_stream *stream, uint64_t pos, uint8_t *dst, uint32_t n)
{
    while (n > 0) {
        uint32_t got = 0;
        CN_TRY(tmp_stream_read_at(stream, pos, dst, n, &got));
        if (got == 0) return CN_ERR_CORRUPT_TEMP;
        pos += got;
        dst += got;
        n -= got;
    }
    return CN_OK;
}

static cn_status xml_store_put(struct xml_state *st, const uint8_t *p, uint32_t n)
{
    return tmp_stream_append(&st->aux->store, (cn_slice){p, n});
}

/* The stash holds the names and bindings of the open elements (and a spilled entity name while it is read). It is a
 * stack: a push writes at stash_top, and popping sets stash_top back, so its size follows the open nesting. */
static cn_status stash_put(struct xml_state *st, const uint8_t *p, uint32_t n)
{
    while (n > 0) {
        uint64_t page = st->stash_top / STASH_PAGE;
        uint32_t at = (uint32_t)(st->stash_top % STASH_PAGE);
        uint32_t k = STASH_PAGE - at < n ? STASH_PAGE - at : n;
        uint8_t buf[STASH_PAGE];
        if (at > 0) CN_TRY(pc_array_get(&st->aux->stash, page, buf));
        memcpy(buf + at, p, k);
        CN_TRY(pc_array_set(&st->aux->stash, page, buf));
        st->stash_top += k;
        p += k;
        n -= k;
    }
    return CN_OK;
}

static cn_status stash_read(struct xml_state *st, uint64_t pos, uint8_t *dst, uint32_t n)
{
    while (n > 0) {
        uint8_t buf[STASH_PAGE];
        uint32_t at = (uint32_t)(pos % STASH_PAGE);
        uint32_t k = STASH_PAGE - at < n ? STASH_PAGE - at : n;
        CN_TRY(pc_array_get(&st->aux->stash, pos / STASH_PAGE, buf));
        memcpy(dst, buf + at, k);
        pos += k;
        dst += k;
        n -= k;
    }
    return CN_OK;
}

/* The where of a record's key and value: a binding's spans are in the stash, the others' in the store. */
static uint8_t rec_where(uint8_t kind)
{
    return kind == XR_BIND ? WH_STASH : WH_STORE;
}

static cn_status ev_put(struct xml_state *st, const uint8_t *p, uint32_t n)
{
    if (n == 0) return CN_OK;
    if (!st->ev.spilled) {
        if (st->ev.total + n <= MEM_SLAB_BYTES) {
            if (st->ev.slab.ptr == nullptr) CN_TRY(mem_slab_get(st->ctx->runtime, st->ctx->account, &st->ev.slab));
            memcpy((uint8_t *)st->ev.slab.ptr + st->ev.total, p, n);
            st->ev.total += n;
            return CN_OK;
        }
        CN_TRY(tmp_stream_create(st->ctx, TMP_REWINDABLE, &st->aux->ev_stream));
        st->ev.spilled = true;
        if (st->ev.total > 0) CN_TRY(tmp_stream_append(&st->aux->ev_stream, (cn_slice){st->ev.slab.ptr, st->ev.total}));
    }
    CN_TRY(tmp_stream_append(&st->aux->ev_stream, (cn_slice){p, n}));
    st->ev.total += n;
    return CN_OK;
}

static void ev_reset(struct xml_state *st)
{
    if (st->ev.spilled) tmp_stream_drop(&st->aux->ev_stream);
    st->ev.spilled = false;
    st->ev.total = 0;
}

/* The bytes of a span, from off, into dst. */
static cn_status span_read(struct xml_state *st, struct xml_span s, uint64_t off, uint8_t *dst, uint32_t n)
{
    if (n == 0) return CN_OK;
    switch (s.where) {
    case WH_EV:
        if (!st->ev.spilled) {
            memcpy(dst, (uint8_t *)st->ev.slab.ptr + s.pos + off, n);
            return CN_OK;
        }
        return stream_read(&st->aux->ev_stream, s.pos + off, dst, n);
    case WH_STORE: return stream_read(&st->aux->store, s.pos + off, dst, n);
    case WH_STASH: return stash_read(st, s.pos + off, dst, n);
    default: memcpy(dst, st->nm + s.pos + off, n); return CN_OK;
    }
}

static cn_status span_eq(struct xml_state *st, struct xml_span a, struct xml_span b, bool *eq)
{
    *eq = a.len == b.len;
    uint8_t x[XML_CHUNK], y[XML_CHUNK];
    for (uint64_t done = 0; *eq && done < a.len;) {
        uint32_t n = chunk_of(a.len - done);
        CN_TRY(span_read(st, a, done, x, n));
        CN_TRY(span_read(st, b, done, y, n));
        *eq = memcmp(x, y, n) == 0;
        done += n;
    }
    return CN_OK;
}

/* Whether the span is the ASCII literal lit (at most 64 bytes). */
static cn_status span_is(struct xml_state *st, struct xml_span s, const char *lit, bool *is)
{
    uint64_t n = strlen(lit);
    *is = s.len == n;
    if (!*is) return CN_OK;
    uint8_t b[64];
    CN_TRY(span_read(st, s, 0, b, (uint32_t)n));
    *is = memcmp(b, lit, n) == 0;
    return CN_OK;
}

static cn_status hash_span(struct xml_state *st, struct xml_span s, uint32_t *h)
{
    uint8_t b[XML_CHUNK];
    uint32_t hash = 2166136261u;
    for (uint64_t done = 0; done < s.len;) {
        uint32_t n = chunk_of(s.len - done);
        CN_TRY(span_read(st, s, done, b, n));
        for (uint32_t i = 0; i < n; i++) hash = (hash ^ b[i]) * 16777619u;
        done += n;
    }
    *h = hash;
    return CN_OK;
}

static cn_status copy_to_ev(struct xml_state *st, struct xml_span src, uint64_t *at)
{
    *at = st->ev.total;
    uint8_t b[XML_CHUNK];
    for (uint64_t done = 0; done < src.len;) {
        uint32_t n = chunk_of(src.len - done);
        CN_TRY(span_read(st, src, done, b, n));
        CN_TRY(ev_put(st, b, n));
        done += n;
    }
    return CN_OK;
}

static cn_status copy_to_store(struct xml_state *st, struct xml_span src, uint64_t *at)
{
    *at = st->aux->store.length;
    uint8_t b[XML_CHUNK];
    for (uint64_t done = 0; done < src.len;) {
        uint32_t n = chunk_of(src.len - done);
        CN_TRY(span_read(st, src, done, b, n));
        CN_TRY(xml_store_put(st, b, n));
        done += n;
    }
    return CN_OK;
}

static cn_status copy_to_stash(struct xml_state *st, struct xml_span src, uint64_t *at)
{
    *at = st->stash_top;
    uint8_t b[XML_CHUNK];
    for (uint64_t done = 0; done < src.len;) {
        uint32_t n = chunk_of(src.len - done);
        CN_TRY(span_read(st, src, done, b, n));
        CN_TRY(stash_put(st, b, n));
        done += n;
    }
    return CN_OK;
}

static cn_status put_cp(struct xml_state *st, uint32_t cp)
{
    uint8_t b[4];
    uint32_t n = io_utf8_put(cp, b);
    return ev_put(st, b, n);
}

static cn_status store_cp(struct xml_state *st, uint32_t cp)
{
    uint8_t b[4];
    uint32_t n = io_utf8_put(cp, b);
    return xml_store_put(st, b, n);
}

/* The frame stack's top is in the state; the frames under it are in the paged stack. */

static cn_status rec_get(struct xml_state *st, uint32_t i, struct xml_rec *r)
{
    return pc_array_get(&st->recs, i, r);
}

static cn_status rec_set(struct xml_state *st, uint32_t i, const struct xml_rec *r)
{
    return pc_array_set(&st->recs, i, r);
}

/* Adds a record at the top of the records, and into its chain. */
static cn_status rec_add(struct xml_state *st, const struct xml_rec *r, uint32_t *idx)
{
    struct xml_rec rec = *r;
    uint32_t h = 0;
    CN_TRY(hash_span(st, (struct xml_span){rec.key_pos, rec.key_len, rec_where(rec.kind)}, &h));
    uint32_t b = h & (XML_BUCKETS - 1);
    struct xml_rec head;
    CN_TRY(rec_get(st, b, &head));
    rec.next = head.next;
    *idx = st->rec_top;
    CN_TRY(rec_set(st, *idx, &rec));
    head.next = *idx;
    CN_TRY(rec_set(st, b, &head));
    st->rec_top++;
    return CN_OK;
}

/* Takes record i out of its chain. */
static cn_status rec_unlink(struct xml_state *st, uint32_t i)
{
    struct xml_rec r;
    CN_TRY(rec_get(st, i, &r));
    uint32_t h = 0;
    CN_TRY(hash_span(st, (struct xml_span){r.key_pos, r.key_len, rec_where(r.kind)}, &h));
    uint32_t prev = h & (XML_BUCKETS - 1);
    for (;;) {
        struct xml_rec p;
        CN_TRY(rec_get(st, prev, &p));
        if (p.next == i) {
            p.next = r.next;
            return rec_set(st, prev, &p);
        }
        if (p.next == 0) return CN_ERR_INTERNAL;
        prev = p.next;
    }
}

/* The first record of the chain of key with kind (and sub, for attributes), if any. */
static cn_status find(struct xml_state *st, uint8_t kind, struct xml_span key, const struct xml_span *sub, uint32_t *idx,
                      bool *found)
{
    uint32_t h = 0;
    CN_TRY(hash_span(st, key, &h));
    struct xml_rec head;
    CN_TRY(rec_get(st, h & (XML_BUCKETS - 1), &head));
    *found = false;
    for (uint32_t i = head.next; i != 0 && !*found;) {
        struct xml_rec r;
        CN_TRY(rec_get(st, i, &r));
        bool eq = r.kind == kind;
        if (eq) CN_TRY(span_eq(st, key, (struct xml_span){r.key_pos, r.key_len, rec_where(r.kind)}, &eq));
        if (eq && sub != nullptr) CN_TRY(span_eq(st, *sub, (struct xml_span){r.sub_pos, r.sub_len, WH_STORE}, &eq));
        if (eq) {
            *idx = i;
            *found = true;
        } else {
            i = r.next;
        }
    }
    return CN_OK;
}

/* Input: the frame stack's top is in the state; a frame's bytes come from the store a chunk at a time. */

static cn_status push_frame(struct xml_state *st, const struct xml_frame *f)
{
    if (st->n_frames > 0) CN_TRY(pc_stack_push(&st->frames, &st->top));
    st->top = *f;
    st->n_frames++;
    return CN_OK;
}

static cn_status pop_frame(struct xml_state *st, bool check_depth)
{
    struct xml_frame *f = &st->top;
    if (check_depth && f->depth != st->n_open) return fail(st, f->ref_off, "an entity's markup is not balanced");
    if (check_depth && st->cdata) return fail(st, f->ref_off, "a CDATA section not ended in the entity where it started");
    struct xml_rec r;
    CN_TRY(rec_get(st, f->rec, &r));
    r.flags = (uint8_t)(r.flags & ~XF_ACTIVE);
    CN_TRY(rec_set(st, f->rec, &r));
    if (st->n_frames > 1) CN_TRY(pc_stack_pop(&st->frames, &st->top));
    st->n_frames--;
    return CN_OK;
}

static cn_status enter_entity(struct xml_state *st, uint32_t idx, bool pe, uint64_t ref)
{
    struct xml_rec r;
    CN_TRY(rec_get(st, idx, &r));
    if (r.flags & XF_ACTIVE) return fail(st, ref, "a recursive entity");
    if (st->n_frames >= st->depth_max)
        return refuse(st, CN_ERR_IMPORT_LIMIT, ref, "entity nesting deeper than xml_depth_max");
    if (st->refs >= st->entities_max)
        return refuse(st, CN_ERR_IMPORT_LIMIT, ref, "more entity references than xml_entities_max");
    if (r.val_len > st->expansion_max - st->produced)
        return refuse(st, CN_ERR_IMPORT_LIMIT, ref, "replacement text past xml_expansion_max");
    st->refs++;
    st->produced += r.val_len;
    if (st->fbuf.ptr == nullptr) CN_TRY(mem_slab_get(st->ctx->runtime, st->ctx->account, &st->fbuf));
    struct xml_frame f = {.off = r.val_pos,
                          .len = r.val_len,
                          .ref_off = ref,
                          .rec = idx,
                          .depth = st->n_open,
                          .pe = pe,
                          .pad_before = pe,
                          .pad_after = pe};
    CN_TRY(push_frame(st, &f));
    r.flags |= XF_ACTIVE;
    return rec_set(st, idx, &r);
}

static bool frame_avail(const struct xml_frame *f)
{
    return f->pad_before || f->buf_pos < f->buf_len || f->at < f->len || f->pad_after;
}

static cn_status frame_byte(struct xml_state *st, uint8_t *b)
{
    struct xml_frame *f = &st->top;
    uint8_t *buf = (uint8_t *)st->fbuf.ptr + (size_t)(st->n_frames - 1) * XML_CHUNK;
    if (f->buf_pos == f->buf_len) {
        uint32_t want = f->len - f->at < XML_CHUNK ? (uint32_t)(f->len - f->at) : XML_CHUNK;
        CN_TRY(stream_read(&st->aux->store, f->off + f->at, buf, want));
        f->at += want;
        f->buf_pos = 0;
        f->buf_len = (uint16_t)want;
    }
    *b = buf[f->buf_pos++];
    return CN_OK;
}

/* The next character of the top frame: a pad space for a parameter entity, then its UTF-8 text, then a pad. */
static cn_status frame_cp(struct xml_state *st, uint32_t *cp, uint64_t *off)
{
    struct xml_frame *f = &st->top;
    *off = f->ref_off;
    if (f->pad_before) {
        f->pad_before = false;
        *cp = ' ';
        return CN_OK;
    }
    if (f->buf_pos == f->buf_len && f->at == f->len) {
        f->pad_after = false;
        *cp = ' ';
        return CN_OK;
    }
    uint8_t b0 = 0;
    CN_TRY(frame_byte(st, &b0));
    if (b0 < 0x80) {
        *cp = b0;
        return CN_OK;
    }
    uint32_t n = b0 >= 0xF0 ? 4u : b0 >= 0xE0 ? 3u : 2u;
    uint32_t c = b0 & (0xFFu >> (n + 1));
    for (uint32_t i = 1; i < n; i++) {
        uint8_t b = 0;
        CN_TRY(frame_byte(st, &b));
        c = (c << 6) | (b & 0x3Fu);
    }
    *cp = c;
    return CN_OK;
}

static void unget(struct xml_state *st, uint32_t cp, uint64_t off)
{
    st->peek_valid = true;
    st->peek_cp = cp;
    st->peek_off = off;
}

/* The next character from the source the caller is in. GET_CONTENT takes the document or any frame and pops a
 * frame at its end; GET_LIT pops frames pushed past floor (the frames open when the literal began) and fails at
 * the end of a frame below them; GET_MARKUP fails at the end of any frame, markup never crosses one. CN_EOF at the
 * document's end. */
static cn_status get(struct xml_state *st, uint8_t mode, uint32_t floor, uint32_t *cp, uint64_t *off)
{
    if (st->peek_valid) {
        st->peek_valid = false;
        *cp = st->peek_cp;
        *off = st->peek_off;
        return CN_OK;
    }
    uint32_t fl = mode == GET_CONTENT ? 0 : floor;
    for (;;) {
        if (st->n_frames == 0) return doc_cp(st, cp, off);
        if (frame_avail(&st->top)) return frame_cp(st, cp, off);
        if (mode == GET_CONTENT || (mode == GET_LIT && st->n_frames > fl))
            CN_TRY(pop_frame(st, mode == GET_CONTENT));
        else
            return fail(st, st->top.ref_off, "markup cut by the end of an entity");
    }
}

static cn_status get_req(struct xml_state *st, uint32_t fl, uint32_t *cp, uint64_t *off, const char *why)
{
    cn_status s = get(st, GET_MARKUP, fl, cp, off);
    if (s == CN_EOF) return fail(st, doc_off(st), why);
    return s;
}

static cn_status expect(struct xml_state *st, uint32_t fl, uint32_t want, const char *why)
{
    uint32_t cp = 0;
    uint64_t off = 0;
    CN_TRY(get_req(st, fl, &cp, &off, why));
    if (cp != want) return fail(st, off, why);
    return CN_OK;
}

static cn_status expect_word(struct xml_state *st, uint32_t fl, const char *word, const char *why)
{
    for (const char *p = word; *p != '\0'; p++) CN_TRY(expect(st, fl, (uint32_t)(uint8_t)*p, why));
    return CN_OK;
}

static cn_status skip_space(struct xml_state *st, uint32_t fl, uint32_t *count)
{
    *count = 0;
    for (;;) {
        uint32_t cp = 0;
        uint64_t off = 0;
        cn_status s = get(st, GET_MARKUP, fl, &cp, &off);
        if (s == CN_EOF) return CN_OK;
        CN_TRY(s);
        if (!is_space(cp)) {
            unget(st, cp, off);
            return CN_OK;
        }
        (*count)++;
    }
}

static cn_status skip_space_req(struct xml_state *st, uint32_t fl, const char *why)
{
    uint32_t n = 0;
    CN_TRY(skip_space(st, fl, &n));
    if (n == 0) return fail(st, st->peek_valid ? st->peek_off : doc_off(st), why);
    return CN_OK;
}

/* The ASCII letters of a word, into buf up to cap; len counts all of them. */
static cn_status read_word(struct xml_state *st, uint32_t fl, char *buf, uint32_t cap, uint32_t *len)
{
    *len = 0;
    for (;;) {
        uint32_t cp = 0;
        uint64_t off = 0;
        cn_status s = get(st, GET_MARKUP, fl, &cp, &off);
        if (s == CN_EOF) return CN_OK;
        CN_TRY(s);
        if (!((cp >= 'A' && cp <= 'Z') || (cp >= 'a' && cp <= 'z'))) {
            unget(st, cp, off);
            return CN_OK;
        }
        if (*len < cap) buf[*len] = (char)cp;
        (*len)++;
    }
}

/* Names: sink says where the name's bytes go. */

static uint64_t sink_len(const struct xml_state *st, uint8_t sink)
{
    return sink == SK_EV ? st->ev.total : sink == SK_STORE ? st->aux->store.length : 0;
}

static cn_status sink_cp(struct xml_state *st, uint8_t sink, uint32_t cp)
{
    uint8_t b[4];
    uint32_t n = io_utf8_put(cp, b);
    switch (sink) {
    case SK_EV: return ev_put(st, b, n);
    case SK_STORE: return xml_store_put(st, b, n);
    case SK_NAME:
        if (!st->nm_spill) {
            if (st->nm_len + n <= XML_LOCAL_NAME) {
                memcpy(st->nm + st->nm_len, b, n);
                st->nm_len += n;
                return CN_OK;
            }
            st->nm_store = st->stash_top;
            CN_TRY(stash_put(st, st->nm, st->nm_len));
            st->nm_spill = true;
        }
        st->nm_len += n;
        return stash_put(st, b, n);
    default: return CN_OK;
    }
}

/* A Name (colons allowed) from the next characters. The name's first character must start one. */
static cn_status read_name(struct xml_state *st, uint8_t sink, uint32_t fl, struct xml_name *out)
{
    *out = (struct xml_name){0};
    st->nm_len = 0;
    st->nm_spill = false;
    uint64_t start = sink_len(st, sink);
    uint32_t cp = 0;
    uint64_t off = 0;
    CN_TRY(get_req(st, fl, &cp, &off, "a name expected"));
    if (!is_name_start(cp)) return fail(st, off, "a name expected");
    uint64_t len = 0;
    bool after_colon = false;
    bool first = true;
    for (;;) {
        if (!first) {
            cn_status s = get(st, GET_MARKUP, fl, &cp, &off);
            if (s == CN_EOF) break;
            CN_TRY(s);
            if (!is_name_char(cp)) {
                unget(st, cp, off);
                break;
            }
        }
        first = false;
        if (cp == ':') {
            if (out->colons == 0) out->colon_at = len;
            out->colons++;
            after_colon = true;
        } else if (after_colon) {
            if (!is_name_start(cp)) out->bad_part = true;
            after_colon = false;
        }
        CN_TRY(sink_cp(st, sink, cp));
        len += utf8_len(cp);
    }
    if (after_colon) out->bad_part = true;
    if (sink == SK_NAME)
        out->span = st->nm_spill ? (struct xml_span){st->nm_store, len, WH_STASH} : (struct xml_span){0, len, WH_LOCAL};
    else
        out->span = (struct xml_span){start, len, sink == SK_STORE ? WH_STORE : WH_EV};
    return CN_OK;
}

static cn_status qname_split(struct xml_state *st, const struct xml_name *n, uint64_t off, uint32_t *prefix,
                             uint32_t *local)
{
    *prefix = 0;
    *local = 0;
    if (n->colons == 0) return CN_OK;
    if (n->colons > 1 || n->colon_at == 0 || n->colon_at + 1 >= n->span.len)
        return fail(st, off, "a qualified name with a misplaced colon");
    if (n->bad_part) return fail(st, off, "a name part that does not start with a letter");
    *prefix = (uint32_t)n->colon_at;
    *local = (uint32_t)n->colon_at + 1;
    return CN_OK;
}

/* Namespace prefixes: "" is the default namespace, xml is bound to its own IRI (at the store's start). */
static cn_status resolve(struct xml_state *st, struct xml_span prefix, bool *found, struct xml_span *uri)
{
    *found = false;
    *uri = (struct xml_span){0, 0, WH_STORE};
    if (prefix.len > 0) {
        bool is = false;
        CN_TRY(span_is(st, prefix, "xml", &is));
        if (is) {
            *uri = (struct xml_span){0, XML_NS_LEN, WH_STORE};
            *found = true;
            return CN_OK;
        }
    }
    uint32_t idx = 0;
    CN_TRY(find(st, XR_BIND, prefix, nullptr, &idx, found));
    if (*found) {
        struct xml_rec r;
        CN_TRY(rec_get(st, idx, &r));
        *uri = (struct xml_span){r.val_pos, r.val_len, rec_where(XR_BIND)};
    }
    return CN_OK;
}

/* Whether the name is xmlns or starts with xmlns: (a namespace declaration). */
static cn_status is_xmlns_name(struct xml_state *st, struct xml_span s, bool *is)
{
    uint8_t b[6];
    uint32_t n = s.len < 6 ? (uint32_t)s.len : 6;
    CN_TRY(span_read(st, s, 0, b, n));
    *is = n >= 5 && memcmp(b, "xmlns", 5) == 0 && (n == 5 || b[5] == ':');
    return CN_OK;
}

/* Character references, after "&#". */
static cn_status charref(struct xml_state *st, uint64_t amp, uint32_t *value)
{
    uint32_t fl = st->n_frames;
    uint32_t base = 10, cp = 0;
    uint64_t off = 0;
    CN_TRY(get_req(st, fl, &cp, &off, "a bad character reference"));
    if (cp == 'x') {
        base = 16;
        CN_TRY(get_req(st, fl, &cp, &off, "a bad character reference"));
    }
    uint64_t v = 0;
    uint32_t digits = 0;
    bool big = false;
    while (cp != ';') {
        uint32_t d = 99;
        if (cp >= '0' && cp <= '9') d = cp - '0';
        else if (base == 16 && cp >= 'a' && cp <= 'f') d = cp - 'a' + 10;
        else if (base == 16 && cp >= 'A' && cp <= 'F') d = cp - 'A' + 10;
        if (d >= base) return fail(st, amp, "a bad character reference");
        if (!big) {
            v = v * base + d;
            if (v > 0x10FFFF) big = true;
        }
        digits++;
        CN_TRY(get_req(st, fl, &cp, &off, "a character reference without its ';'"));
    }
    if (digits == 0) return fail(st, amp, "a bad character reference");
    if (big || !is_xml_char((uint32_t)v)) return fail(st, amp, "a character reference to a character not allowed in XML");
    *value = (uint32_t)v;
    return CN_OK;
}

static cn_status ref_name(struct xml_state *st, uint64_t amp, uint32_t *ch);

/* A reference after '&': its character, or UINT32_MAX when an entity's frame was pushed instead. A long entity name
 * is spilled to the stash only while the reference is read. */
static cn_status ref_resolve(struct xml_state *st, uint64_t amp, uint32_t *ch)
{
    uint64_t mark = st->stash_top;
    cn_status s = ref_name(st, amp, ch);
    st->stash_top = mark;
    return s;
}

static cn_status ref_name(struct xml_state *st, uint64_t amp, uint32_t *ch)
{
    uint32_t fl = st->n_frames;
    uint32_t cp = 0;
    uint64_t off = 0;
    *ch = UINT32_MAX;
    CN_TRY(get_req(st, fl, &cp, &off, "a reference cut short"));
    if (cp == '#') return charref(st, amp, ch);
    unget(st, cp, off);
    struct xml_name nm;
    CN_TRY(read_name(st, SK_NAME, fl, &nm));
    CN_TRY(get_req(st, fl, &cp, &off, "an entity reference without its ';'"));
    if (cp != ';') return fail(st, off, "an entity reference without its ';'");
    static const struct {
        const char *name;
        uint32_t ch;
    } predef[] = {{"lt", '<'}, {"gt", '>'}, {"amp", '&'}, {"apos", '\''}, {"quot", '"'}};
    for (uint32_t i = 0; i < sizeof predef / sizeof predef[0]; i++) {
        bool is = false;
        CN_TRY(span_is(st, nm.span, predef[i].name, &is));
        if (is) {
            *ch = predef[i].ch;
            return CN_OK;
        }
    }
    bool found = false;
    uint32_t idx = 0;
    CN_TRY(find(st, XR_GE, nm.span, nullptr, &idx, &found));
    if (!found) {
        if (st->has_ext) return refuse(st, CN_ERR_UNSUPPORTED, amp, "an entity declared outside the document");
        return fail(st, amp, "an undeclared entity");
    }
    struct xml_rec r;
    CN_TRY(rec_get(st, idx, &r));
    if (r.flags & XF_UNPARSED) return fail(st, amp, "an unparsed entity referenced");
    if (r.flags & XF_EXT) return refuse(st, CN_ERR_UNSUPPORTED, amp, "an external entity");
    return enter_entity(st, idx, false, amp);
}

static cn_status put_out(struct xml_state *st, uint32_t cp, bool collapse, bool *started, bool *pending)
{
    if (collapse) {
        if (cp == 0x20) {
            if (*started) *pending = true;
            return CN_OK;
        }
        if (*pending) {
            CN_TRY(put_cp(st, 0x20));
            *pending = false;
        }
    }
    *started = true;
    return put_cp(st, cp);
}

/* An attribute value or a default after its opening quote, into the event buffer: references expanded, white space
 * read as a space, and for a non-CDATA type (collapse) runs of spaces read as one, none at the ends. */
static cn_status read_value(struct xml_state *st, uint32_t quote, bool collapse, struct xml_span *out)
{
    uint32_t fl = st->n_frames;
    uint64_t start = st->ev.total;
    bool started = false, pending = false;
    for (;;) {
        uint32_t cp = 0;
        uint64_t off = 0;
        cn_status s = get(st, GET_LIT, fl, &cp, &off);
        if (s == CN_EOF) return fail(st, doc_off(st), "an attribute value without its closing quote");
        CN_TRY(s);
        if (cp == quote && st->n_frames == fl) break;
        if (cp == '<') return fail(st, off, "'<' in an attribute value");
        if (cp == '&') {
            uint32_t ch = 0;
            CN_TRY(ref_resolve(st, off, &ch));
            if (ch == UINT32_MAX) continue;
            cp = ch;
        } else if (is_space(cp)) {
            cp = 0x20;
        }
        CN_TRY(put_out(st, cp, collapse, &started, &pending));
    }
    *out = (struct xml_span){start, st->ev.total - start, WH_EV};
    return CN_OK;
}

/* A quoted literal of ASCII into buf, up to cap; len counts all of it. */
static cn_status quoted(struct xml_state *st, uint32_t fl, char *buf, uint32_t cap, uint32_t *len, const char *why)
{
    uint32_t q = 0;
    uint64_t off = 0;
    CN_TRY(get_req(st, fl, &q, &off, why));
    if (q != '"' && q != '\'') return fail(st, off, why);
    *len = 0;
    for (;;) {
        uint32_t cp = 0;
        uint64_t o = 0;
        CN_TRY(get_req(st, fl, &cp, &o, why));
        if (cp == q) return CN_OK;
        if (cp >= 0x80) return fail(st, o, why);
        if (*len < cap) buf[*len] = (char)cp;
        (*len)++;
    }
}

static cn_status skip_literal(struct xml_state *st, uint32_t fl)
{
    uint32_t q = 0;
    uint64_t off = 0;
    CN_TRY(get_req(st, fl, &q, &off, "a literal expected"));
    if (q != '"' && q != '\'') return fail(st, off, "a literal expected");
    for (;;) {
        uint32_t cp = 0;
        uint64_t o = 0;
        CN_TRY(get_req(st, fl, &cp, &o, "a literal without its closing quote"));
        if (cp == q) return CN_OK;
    }
}

static cn_status skip_group(struct xml_state *st, uint32_t fl)
{
    for (;;) {
        uint32_t cp = 0;
        uint64_t off = 0;
        CN_TRY(get_req(st, fl, &cp, &off, "a declaration without its ')'"));
        if (cp == ')') return CN_OK;
    }
}

static cn_status skip_decl(struct xml_state *st, uint32_t fl)
{
    uint32_t q = 0;
    for (;;) {
        uint32_t cp = 0;
        uint64_t off = 0;
        CN_TRY(get_req(st, fl, &cp, &off, "a markup declaration without its '>'"));
        if (q != 0) {
            if (cp == q) q = 0;
            continue;
        }
        if (cp == '"' || cp == '\'') q = cp;
        else if (cp == '>') return CN_OK;
    }
}

/* The body of a comment after "<!--": "--" may not occur in it. */
static cn_status comment_body(struct xml_state *st, uint32_t fl)
{
    uint8_t dash = 0;
    uint64_t dash_off = 0;
    for (;;) {
        uint32_t cp = 0;
        uint64_t off = 0;
        CN_TRY(get_req(st, fl, &cp, &off, "a comment without its '-->'"));
        if (cp == '-') {
            if (dash == 0) {
                dash = 1;
                dash_off = off;
            } else if (dash == 1) {
                dash = 2;
            } else {
                return fail(st, dash_off, "'--' inside a comment");
            }
        } else if (dash == 2) {
            if (cp == '>') return CN_OK;
            return fail(st, dash_off, "'--' inside a comment");
        } else {
            dash = 0;
        }
    }
}

/* After "<!-" with its first '-' read: the second dash and the comment's body. */
static cn_status comment_tail(struct xml_state *st, uint32_t fl)
{
    CN_TRY(expect(st, fl, '-', "'<!-' is not a comment"));
    return comment_body(st, fl);
}

/* Character data: "]]>" may not occur in it; a pending ']' waits until the next character shows it is not "]]>". */
static cn_status text_put(struct xml_state *st, uint32_t cp, uint64_t off)
{
    if (st->ev.total == 0) st->text_off = off;
    return put_cp(st, cp);
}

static cn_status flush_pend(struct xml_state *st)
{
    while (st->pend > 0) {
        CN_TRY(text_put(st, ']', st->pend_off1));
        st->pend--;
    }
    return CN_OK;
}

static cn_status bracket(struct xml_state *st, uint64_t off)
{
    if (st->pend == 2) {
        CN_TRY(text_put(st, ']', st->pend_off1));
        st->pend_off1 = st->pend_off2;
        st->pend_off2 = off;
        return CN_OK;
    }
    if (st->pend == 0) st->pend_off1 = off;
    else st->pend_off2 = off;
    st->pend++;
    return CN_OK;
}

static cn_status emit_text(struct xml_state *st, struct io_xml_event *ev)
{
    ev->kind = IO_XML_TEXT;
    ev->offset = st->text_off;
    ev->text = (struct io_xml_span){0, st->ev.total};
    return CN_OK;
}

/* Elements */

static cn_status emit_end(struct xml_state *st, struct io_xml_event *ev, uint64_t off)
{
    struct xml_scope el = st->cur;
    for (uint32_t i = st->rec_top; i > el.rec_mark; i--) CN_TRY(rec_unlink(st, i - 1));
    st->rec_top = el.rec_mark;
    ev->ns = (struct io_xml_span){0, 0};
    if (el.ns_len > 0) {
        uint64_t at = 0;
        CN_TRY(copy_to_ev(st, (struct xml_span){el.ns_pos, el.ns_len, el.ns_where}, &at));
        ev->ns = (struct io_xml_span){at, el.ns_len};
    }
    uint64_t lat = 0;
    CN_TRY(copy_to_ev(st, (struct xml_span){el.name_pos + el.local_off, el.name_len - el.local_off, WH_STASH}, &lat));
    ev->local = (struct io_xml_span){lat, el.name_len - el.local_off};
    st->stash_top = el.stash_mark;
    st->n_open--;
    if (st->n_open > 0) CN_TRY(pc_stack_pop(&st->scope, &st->cur));
    ev->text = (struct io_xml_span){0, 0};
    ev->offset = off;
    ev->n_attrs = 0;
    ev->kind = IO_XML_END;
    if (st->n_open == 0) st->phase = PH_EPILOG;
    return CN_OK;
}

static cn_status end_tag(struct xml_state *st, struct io_xml_event *ev, uint64_t lt, uint32_t fl)
{
    struct xml_name q;
    CN_TRY(read_name(st, SK_EV, fl, &q));
    uint32_t n = 0;
    CN_TRY(skip_space(st, fl, &n));
    CN_TRY(expect(st, fl, '>', "an end tag without its '>'"));
    bool eq = false;
    CN_TRY(span_eq(st, q.span, (struct xml_span){st->cur.name_pos, st->cur.name_len, WH_STASH}, &eq));
    if (!eq) return fail(st, lt, "a mismatched end tag");
    if (st->n_frames != st->cur.frame_depth) return fail(st, lt, "an entity's markup is not balanced");
    return emit_end(st, ev, lt);
}

static cn_status add_default(struct xml_state *st, const struct xml_rec *r, uint64_t lt)
{
    struct xml_span sub = {r->sub_pos, r->sub_len, WH_STORE};
    bool xmlns = false;
    CN_TRY(is_xmlns_name(st, sub, &xmlns));
    if (xmlns) return CN_OK;
    for (uint32_t j = 0; j < st->n_attrs; j++) {
        struct xml_attr a;
        CN_TRY(pc_array_get(&st->attrs, j, &a));
        bool eq = false;
        CN_TRY(span_eq(st, sub, (struct xml_span){a.raw.pos, a.raw.len, WH_EV}, &eq));
        if (eq) return CN_OK;
    }
    struct xml_attr a;
    memset(&a, 0, sizeof a);
    uint64_t at = 0;
    CN_TRY(copy_to_ev(st, sub, &at));
    uint32_t loc = r->prefix > 0 ? r->prefix + 1 : 0;
    a.raw = (struct io_xml_span){at, sub.len};
    a.a.local = (struct io_xml_span){at + loc, sub.len - loc};
    if (r->prefix > 0) {
        bool found = false;
        struct xml_span uri;
        CN_TRY(resolve(st, (struct xml_span){at, r->prefix, WH_EV}, &found, &uri));
        if (!found) return fail(st, lt, "an unbound prefix");
        uint64_t uat = 0;
        CN_TRY(copy_to_ev(st, uri, &uat));
        a.a.ns = (struct io_xml_span){uat, uri.len};
    }
    uint64_t vat = 0;
    CN_TRY(copy_to_ev(st, (struct xml_span){r->val_pos, r->val_len, WH_STORE}, &vat));
    a.a.value = (struct io_xml_span){vat, r->val_len};
    a.off = lt;
    CN_TRY(pc_array_set(&st->attrs, st->n_attrs, &a));
    st->n_attrs++;
    return CN_OK;
}

/* An attribute of a start tag, after the space before it. A namespace declaration is a binding, not an attribute. */
static cn_status attribute(struct xml_state *st, uint32_t fl, const struct xml_scope *el)
{
    uint64_t aoff = st->peek_valid ? st->peek_off : doc_off(st);
    struct xml_name an;
    CN_TRY(read_name(st, SK_EV, fl, &an));
    uint32_t pfx = 0, loc = 0;
    CN_TRY(qname_split(st, &an, aoff, &pfx, &loc));
    uint64_t apos = an.span.pos, alen = an.span.len;
    uint32_t n = 0;
    CN_TRY(skip_space(st, fl, &n));
    CN_TRY(expect(st, fl, '=', "an attribute without '='"));
    CN_TRY(skip_space(st, fl, &n));
    uint32_t quote = 0;
    uint64_t qoff = 0;
    CN_TRY(get_req(st, fl, &quote, &qoff, "an attribute value without its quotes"));
    if (quote != '"' && quote != '\'') return fail(st, qoff, "an attribute value without its quotes");
    bool decl = false;
    CN_TRY(is_xmlns_name(st, an.span, &decl));
    if (decl) {
        struct xml_span val;
        CN_TRY(read_value(st, quote, false, &val));
        struct xml_span key = {0, 0, WH_EV};
        if (pfx > 0) {
            key = (struct xml_span){apos + loc, alen - loc, WH_EV};
            bool is = false;
            CN_TRY(span_is(st, key, "xmlns", &is));
            if (is) return fail(st, aoff, "the xmlns prefix cannot be declared");
            CN_TRY(span_is(st, key, "xml", &is));
            if (is) {
                bool bound = false;
                CN_TRY(span_is(st, val, IO_XML_NS, &bound));
                if (!bound) return fail(st, aoff, "the xml prefix bound to another name");
                return CN_OK;
            }
            if (val.len == 0) return fail(st, aoff, "a prefix bound to an empty name");
        }
        bool ns = false;
        CN_TRY(span_is(st, val, IO_XML_NS, &ns));
        if (ns) return fail(st, aoff, "the XML namespace bound to another prefix or as the default namespace");
        bool reserved = false;
        CN_TRY(span_is(st, val, "http://www.w3.org/2000/xmlns/", &reserved));
        if (reserved) return fail(st, aoff, "the xmlns namespace bound");
        for (uint32_t i = el->rec_mark; i < st->rec_top; i++) {
            struct xml_rec r;
            CN_TRY(rec_get(st, i, &r));
            if (r.kind != XR_BIND) continue;
            bool eq = false;
            CN_TRY(span_eq(st, key, (struct xml_span){r.key_pos, r.key_len, rec_where(r.kind)}, &eq));
            if (eq) return fail(st, aoff, "a duplicate namespace declaration");
        }
        uint64_t kpos = 0, vpos = 0;
        CN_TRY(copy_to_stash(st, key, &kpos));
        CN_TRY(copy_to_stash(st, val, &vpos));
        struct xml_rec r = {0};
        r.kind = XR_BIND;
        r.key_pos = kpos;
        r.key_len = key.len;
        r.val_pos = vpos;
        r.val_len = val.len;
        uint32_t idx = 0;
        return rec_add(st, &r, &idx);
    }
    bool collapse = false;
    struct xml_span ename = {el->name_pos, el->name_len, WH_STASH};
    struct xml_span sub = {apos, alen, WH_EV};
    uint32_t idx = 0;
    bool found = false;
    CN_TRY(find(st, XR_ATT, ename, &sub, &idx, &found));
    if (found) {
        struct xml_rec r;
        CN_TRY(rec_get(st, idx, &r));
        collapse = (r.flags & XF_CDATA) == 0;
    }
    struct xml_span val;
    CN_TRY(read_value(st, quote, collapse, &val));
    struct xml_attr a;
    memset(&a, 0, sizeof a);
    a.a.ns = pfx > 0 ? (struct io_xml_span){apos, pfx} : (struct io_xml_span){0, 0};
    a.a.local = (struct io_xml_span){apos + loc, alen - loc};
    a.a.value = (struct io_xml_span){val.pos, val.len};
    a.raw = (struct io_xml_span){apos, alen};
    a.off = aoff;
    CN_TRY(pc_array_set(&st->attrs, st->n_attrs, &a));
    st->n_attrs++;
    return CN_OK;
}

/* A namespace declaration the ATTLIST of the element gives, bound for it unless its own tag declares the prefix. */
static cn_status bind_default(struct xml_state *st, const struct xml_rec *r, uint64_t lt)
{
    struct xml_span sub = {r->sub_pos, r->sub_len, WH_STORE};
    struct xml_span key = sub.len > 6 ? (struct xml_span){sub.pos + 6, sub.len - 6, WH_STORE}
                                      : (struct xml_span){0, 0, WH_STORE};
    for (uint32_t i = st->cur.rec_mark; i < st->rec_top; i++) {
        struct xml_rec b;
        CN_TRY(rec_get(st, i, &b));
        if (b.kind != XR_BIND) continue;
        bool eq = false;
        CN_TRY(span_eq(st, key, (struct xml_span){b.key_pos, b.key_len, WH_STASH}, &eq));
        if (eq) return CN_OK;
    }
    if (key.len > 0 && r->val_len == 0) return fail(st, lt, "a prefix bound to an empty name");
    uint64_t kpos = 0, vpos = 0;
    CN_TRY(copy_to_stash(st, key, &kpos));
    CN_TRY(copy_to_stash(st, (struct xml_span){r->val_pos, r->val_len, WH_STORE}, &vpos));
    struct xml_rec b = {0};
    b.kind = XR_BIND;
    b.key_pos = kpos;
    b.key_len = key.len;
    b.val_pos = vpos;
    b.val_len = r->val_len;
    uint32_t idx = 0;
    return rec_add(st, &b, &idx);
}

/* The ATTLIST defaults of the element that declare namespaces: they bind before the element and its attributes are
 * resolved. */
static cn_status apply_ns_defaults(struct xml_state *st, uint64_t lt)
{
    struct xml_span ename = {st->cur.name_pos, st->cur.name_len, WH_STASH};
    uint32_t h = 0;
    CN_TRY(hash_span(st, ename, &h));
    struct xml_rec head;
    CN_TRY(rec_get(st, h & (XML_BUCKETS - 1), &head));
    for (uint32_t i = head.next; i != 0;) {
        struct xml_rec r;
        CN_TRY(rec_get(st, i, &r));
        uint32_t next = r.next;
        if (r.kind == XR_ATT && (r.flags & XF_DEFAULT)) {
            bool same = false, xmlns = false;
            CN_TRY(span_eq(st, ename, (struct xml_span){r.key_pos, r.key_len, WH_STORE}, &same));
            CN_TRY(is_xmlns_name(st, (struct xml_span){r.sub_pos, r.sub_len, WH_STORE}, &xmlns));
            if (same && xmlns) CN_TRY(bind_default(st, &r, lt));
        }
        i = next;
    }
    return CN_OK;
}

static cn_status same_expanded(struct xml_state *st, const struct xml_attr *a, const struct xml_attr *b, bool *same)
{
    bool ns = false, local = false;
    CN_TRY(span_eq(st, (struct xml_span){a->a.ns.pos, a->a.ns.len, WH_EV},
                   (struct xml_span){b->a.ns.pos, b->a.ns.len, WH_EV}, &ns));
    if (ns)
        CN_TRY(span_eq(st, (struct xml_span){a->a.local.pos, a->a.local.len, WH_EV},
                       (struct xml_span){b->a.local.pos, b->a.local.len, WH_EV}, &local));
    *same = ns && local;
    return CN_OK;
}

/* Two attributes of a tag with the same expanded name. The attributes are chained by a hash of their names in a table
 * that is cleared again before the tag's event, so a tag costs time in its attributes alone. */
static cn_status check_duplicates(struct xml_state *st)
{
    while (st->heads_size < 2 * st->n_attrs) st->heads_size = st->heads_size == 0 ? 16 : st->heads_size * 2;
    uint32_t mask = st->heads_size - 1;
    for (uint32_t i = 0; i < st->n_attrs; i++) {
        struct xml_attr a;
        CN_TRY(pc_array_get(&st->attrs, i, &a));
        uint32_t hn = 0, hl = 0;
        CN_TRY(hash_span(st, (struct xml_span){a.a.ns.pos, a.a.ns.len, WH_EV}, &hn));
        CN_TRY(hash_span(st, (struct xml_span){a.a.local.pos, a.a.local.len, WH_EV}, &hl));
        a.hash = hn * 31u ^ hl;
        uint32_t head = 0;
        CN_TRY(pc_array_get(&st->aux->heads, a.hash & mask, &head));
        for (uint32_t j = head; j != 0;) {
            struct xml_attr b;
            CN_TRY(pc_array_get(&st->attrs, j - 1, &b));
            if (b.hash == a.hash) {
                bool same = false;
                CN_TRY(same_expanded(st, &a, &b, &same));
                if (same) return fail(st, a.off, "a duplicate attribute");
            }
            j = b.next;
        }
        a.next = head;
        CN_TRY(pc_array_set(&st->attrs, i, &a));
        uint32_t self = i + 1;
        CN_TRY(pc_array_set(&st->aux->heads, a.hash & mask, &self));
    }
    for (uint32_t i = 0; i < st->n_attrs; i++) {
        struct xml_attr a;
        CN_TRY(pc_array_get(&st->attrs, i, &a));
        uint32_t zero = 0;
        CN_TRY(pc_array_set(&st->aux->heads, a.hash & mask, &zero));
    }
    return CN_OK;
}

/* A start tag after its '<': the element's event, its scope, its attributes and the defaults of its ATTLIST. */
static cn_status start_tag(struct xml_state *st, struct io_xml_event *ev, uint64_t lt, uint32_t fl)
{
    struct xml_name q;
    CN_TRY(read_name(st, SK_EV, fl, &q));
    uint32_t pfx = 0, loc = 0;
    CN_TRY(qname_split(st, &q, lt, &pfx, &loc));
    uint64_t name_pos = 0;
    uint64_t mark = st->stash_top;
    CN_TRY(copy_to_stash(st, q.span, &name_pos));
    st->n_attrs = 0;
    struct xml_scope el = {0};
    el.name_pos = name_pos;
    el.name_len = (uint32_t)q.span.len;
    el.local_off = loc;
    el.rec_mark = st->rec_top;
    el.stash_mark = mark;
    el.frame_depth = st->n_frames;
    if (st->n_open > 0) CN_TRY(pc_stack_push(&st->scope, &st->cur));
    st->cur = el;
    st->n_open++;
    bool empty = false;
    for (;;) {
        uint32_t sp = 0;
        CN_TRY(skip_space(st, fl, &sp));
        uint32_t cp = 0;
        uint64_t off = 0;
        CN_TRY(get_req(st, fl, &cp, &off, "a start tag cut short"));
        if (cp == '>') break;
        if (cp == '/') {
            CN_TRY(expect(st, fl, '>', "a '/' not followed by '>'"));
            empty = true;
            break;
        }
        if (sp == 0) return fail(st, off, "attributes not separated by spaces");
        if (!is_name_start(cp)) return fail(st, off, "a bad attribute name");
        unget(st, cp, off);
        CN_TRY(attribute(st, fl, &el));
    }
    CN_TRY(apply_ns_defaults(st, lt));
    /* Resolve the element and the prefixed attributes now that every binding of the tag is known. */
    struct xml_span uri = {0, 0, WH_STORE};
    bool found = false;
    CN_TRY(resolve(st, (struct xml_span){q.span.pos, pfx, WH_EV}, &found, &uri));
    if (pfx > 0 && !found) return fail(st, lt, "an unbound prefix");
    if (pfx == 0 && !found) uri = (struct xml_span){0, 0, WH_STORE};
    st->cur.ns_pos = uri.pos;
    st->cur.ns_len = uri.len;
    st->cur.ns_where = uri.where;
    for (uint32_t i = 0; i < st->n_attrs; i++) {
        struct xml_attr a;
        CN_TRY(pc_array_get(&st->attrs, i, &a));
        if (a.a.ns.len == 0) continue;
        bool f = false;
        struct xml_span u;
        CN_TRY(resolve(st, (struct xml_span){a.a.ns.pos, a.a.ns.len, WH_EV}, &f, &u));
        if (!f) return fail(st, a.off, "an unbound prefix");
        uint64_t at = 0;
        CN_TRY(copy_to_ev(st, u, &at));
        a.a.ns = (struct io_xml_span){at, u.len};
        CN_TRY(pc_array_set(&st->attrs, i, &a));
    }
    uint32_t h = 0;
    struct xml_span ename = {name_pos, el.name_len, WH_STASH};
    CN_TRY(hash_span(st, ename, &h));
    struct xml_rec head;
    CN_TRY(rec_get(st, h & (XML_BUCKETS - 1), &head));
    for (uint32_t i = head.next; i != 0;) {
        struct xml_rec r;
        CN_TRY(rec_get(st, i, &r));
        uint32_t next = r.next;
        if (r.kind == XR_ATT && (r.flags & XF_DEFAULT)) {
            bool same = false;
            CN_TRY(span_eq(st, ename, (struct xml_span){r.key_pos, r.key_len, WH_STORE}, &same));
            if (same) CN_TRY(add_default(st, &r, lt));
        }
        i = next;
    }
    CN_TRY(check_duplicates(st));
    uint64_t ns_at = 0;
    ev->ns = (struct io_xml_span){0, 0};
    if (uri.len > 0) {
        CN_TRY(copy_to_ev(st, uri, &ns_at));
        ev->ns = (struct io_xml_span){ns_at, uri.len};
    }
    ev->local = (struct io_xml_span){q.span.pos + loc, q.span.len - loc};
    ev->text = (struct io_xml_span){0, 0};
    ev->offset = lt;
    ev->n_attrs = st->n_attrs;
    ev->kind = IO_XML_START;
    if (empty) {
        st->pending_empty = true;
        st->empty_off = lt;
    }
    return CN_OK;
}

static cn_status pi(struct xml_state *st, uint64_t lt, uint32_t fl);

/* A markup after '<' inside an element; comments and PIs give no event, so they return CN_PENDING. */
static cn_status bang_content(struct xml_state *st, uint64_t lt, uint32_t fl)
{
    uint32_t cp = 0;
    uint64_t off = 0;
    CN_TRY(get_req(st, fl, &cp, &off, "a markup declaration cut short"));
    if (cp == '-') {
        CN_TRY(comment_tail(st, fl));
        return CN_PENDING;
    }
    if (cp == '[') {
        CN_TRY(expect_word(st, fl, "CDATA[", "'<![' is not a CDATA section"));
        st->cdata = true;
        return CN_PENDING;
    }
    return fail(st, lt, "a markup declaration inside an element");
}

static cn_status markup(struct xml_state *st, struct io_xml_event *ev, uint64_t lt)
{
    uint32_t fl = st->n_frames;
    uint32_t cp = 0;
    uint64_t off = 0;
    CN_TRY(get_req(st, fl, &cp, &off, "the document ends inside markup"));
    if (cp == '/') return end_tag(st, ev, lt, fl);
    if (cp == '?') {
        CN_TRY(pi(st, lt, fl));
        return CN_PENDING;
    }
    if (cp == '!') return bang_content(st, lt, fl);
    if (!is_name_start(cp)) return fail(st, lt, "'<' not followed by a name");
    unget(st, cp, off);
    return start_tag(st, ev, lt, fl);
}

static cn_status content_step(struct xml_state *st, struct io_xml_event *ev)
{
    if (st->lt_pending) {
        st->lt_pending = false;
        return markup(st, ev, st->lt_off);
    }
    for (;;) {
        if (st->ev.total >= XML_TEXT_FLUSH) return emit_text(st, ev);
        uint32_t cp = 0;
        uint64_t off = 0;
        cn_status s = get(st, GET_CONTENT, 0, &cp, &off);
        if (s == CN_EOF) {
            if (st->cdata) return fail(st, doc_off(st), "the document ends inside a CDATA section");
            CN_TRY(flush_pend(st));
            if (st->ev.total > 0) return emit_text(st, ev);
            return fail(st, doc_off(st), "the document ends inside an element");
        }
        CN_TRY(s);
        if (st->cdata) {
            if (cp == ']') {
                CN_TRY(bracket(st, off));
                continue;
            }
            if (cp == '>' && st->pend == 2) {
                st->pend = 0;
                st->cdata = false;
                continue;
            }
            CN_TRY(flush_pend(st));
            CN_TRY(text_put(st, cp, off));
            continue;
        }
        if (cp == ']') {
            CN_TRY(bracket(st, off));
            continue;
        }
        if (cp == '>' && st->pend == 2) return fail(st, st->pend_off1, "']]>' in character data");
        if (cp == '<') {
            CN_TRY(flush_pend(st));
            if (st->ev.total > 0) {
                st->lt_pending = true;
                st->lt_off = off;
                return emit_text(st, ev);
            }
            return markup(st, ev, off);
        }
        CN_TRY(flush_pend(st));
        if (cp == '&') {
            uint32_t ch = 0;
            CN_TRY(ref_resolve(st, off, &ch));
            if (ch != UINT32_MAX) CN_TRY(text_put(st, ch, off));
            continue;
        }
        CN_TRY(text_put(st, cp, off));
    }
}

/* Prolog, epilog and the XML declaration */

static cn_status declared_encoding(struct xml_state *st, const char *name, uint32_t len, uint64_t off)
{
    static const struct {
        const char *name;
        uint8_t enc;
    } known[] = {{"UTF-8", ENC_UTF8}, {"UTF-16", ENC_UTF16LE}, {"US-ASCII", ENC_ASCII}, {"ISO-8859-1", ENC_LATIN1}};
    for (uint32_t i = 0; i < sizeof known / sizeof known[0]; i++) {
        size_t n = strlen(known[i].name);
        if (len != n) continue;
        bool same = true;
        for (size_t k = 0; k < n && same; k++) {
            char a = name[k], b = known[i].name[k];
            if (a >= 'a' && a <= 'z') a = (char)(a - 32);
            same = a == b;
        }
        if (!same) continue;
        bool is16 = known[i].enc == ENC_UTF16LE;
        if (st->detected16 != is16)
            return fail(st, off, is16 ? "UTF-16 declared in an 8-bit document" : "an 8-bit encoding declared in a UTF-16 document");
        if (!is16) st->enc = known[i].enc;
        return CN_OK;
    }
    return refuse(st, CN_ERR_UNSUPPORTED, off, "an XML encoding other than UTF-8, UTF-16, US-ASCII or ISO-8859-1");
}

/* The XML declaration after "<?xml", at the document's start. */
static cn_status xmldecl(struct xml_state *st, uint32_t fl)
{
    CN_TRY(skip_space_req(st, fl, "a space expected in the XML declaration"));
    CN_TRY(expect_word(st, fl, "version", "a bad XML declaration"));
    uint32_t n = 0;
    CN_TRY(skip_space(st, fl, &n));
    CN_TRY(expect(st, fl, '=', "a bad XML declaration"));
    CN_TRY(skip_space(st, fl, &n));
    char v[8];
    uint32_t vl = 0;
    CN_TRY(quoted(st, fl, v, sizeof v, &vl, "a bad XML version"));
    if (vl != 3 || memcmp(v, "1.0", 3) != 0) return refuse(st, CN_ERR_UNSUPPORTED, doc_off(st), "an XML version other than 1.0");
    /* The pseudo-attributes follow version in the order encoding, standalone, each at most once. */
    uint32_t stage = 0;
    for (;;) {
        CN_TRY(skip_space(st, fl, &n));
        uint32_t cp = 0;
        uint64_t off = 0;
        CN_TRY(get_req(st, fl, &cp, &off, "a bad XML declaration"));
        if (cp == '?') return expect(st, fl, '>', "a bad XML declaration");
        unget(st, cp, off);
        if (n == 0) return fail(st, off, "a space expected in the XML declaration");
        char w[16];
        uint32_t wl = 0;
        CN_TRY(read_word(st, fl, w, sizeof w, &wl));
        CN_TRY(skip_space(st, fl, &n));
        CN_TRY(expect(st, fl, '=', "a bad XML declaration"));
        CN_TRY(skip_space(st, fl, &n));
        const char *order = "an XML declaration pseudo-attribute out of order or repeated";
        if (wl == 8 && memcmp(w, "encoding", 8) == 0) {
            if (stage >= 1) return fail(st, off, order);
            stage = 1;
            char e[64];
            uint32_t el = 0;
            CN_TRY(quoted(st, fl, e, sizeof e, &el, "a bad encoding name"));
            CN_TRY(declared_encoding(st, e, el < sizeof e ? el : (uint32_t)sizeof e, off));
        } else if (wl == 10 && memcmp(w, "standalone", 10) == 0) {
            if (stage >= 2) return fail(st, off, order);
            stage = 2;
            char s[4];
            uint32_t sl = 0;
            CN_TRY(quoted(st, fl, s, sizeof s, &sl, "a bad standalone value"));
            if (!((sl == 2 && memcmp(s, "no", 2) == 0) || (sl == 3 && memcmp(s, "yes", 3) == 0)))
                return fail(st, off, "a bad standalone value");
        } else {
            return fail(st, off, "a bad XML declaration");
        }
    }
}

/* A processing instruction after "<?". */
static cn_status pi_body(struct xml_state *st, uint64_t lt, uint32_t fl);

/* A processing instruction after "<?"; a spilled target is given back to the stash here. */
static cn_status pi(struct xml_state *st, uint64_t lt, uint32_t fl)
{
    uint64_t mark = st->stash_top;
    cn_status s = pi_body(st, lt, fl);
    st->stash_top = mark;
    return s;
}

static cn_status pi_body(struct xml_state *st, uint64_t lt, uint32_t fl)
{
    struct xml_name t;
    CN_TRY(read_name(st, SK_NAME, fl, &t));
    if (t.colons > 0) return fail(st, lt, "a colon in a processing instruction target");
    bool is_xml = false, exact = false;
    if (t.span.len == 3) {
        char b[3];
        CN_TRY(span_read(st, t.span, 0, (uint8_t *)b, 3));
        is_xml = (b[0] | 0x20) == 'x' && (b[1] | 0x20) == 'm' && (b[2] | 0x20) == 'l';
        exact = memcmp(b, "xml", 3) == 0;
    }
    if (is_xml) {
        if (exact && lt == st->bom_len && st->phase == PH_PROLOG) return xmldecl(st, fl);
        return fail(st, lt, "a processing instruction named xml");
    }
    uint32_t cp = 0;
    uint64_t off = 0;
    CN_TRY(get_req(st, fl, &cp, &off, "a processing instruction cut short"));
    if (cp == '?') return expect(st, fl, '>', "'?' inside a processing instruction");
    if (!is_space(cp)) return fail(st, off, "a processing instruction target not followed by a space");
    bool q = false;
    for (;;) {
        CN_TRY(get_req(st, fl, &cp, &off, "a processing instruction without its '?>'"));
        if (cp == '>' && q) return CN_OK;
        q = cp == '?';
    }
}

/* The DOCTYPE after "<!DOCTYPE"; its internal subset is read here, the external one is never opened. */
static cn_status subset(struct xml_state *st);

static cn_status doctype(struct xml_state *st, uint64_t lt, uint32_t fl)
{
    if (st->doctype_seen) return fail(st, lt, "a second DOCTYPE");
    st->doctype_seen = true;
    CN_TRY(skip_space_req(st, fl, "a space expected after DOCTYPE"));
    struct xml_name nm;
    CN_TRY(read_name(st, SK_NONE, fl, &nm));
    uint32_t n = 0;
    CN_TRY(skip_space(st, fl, &n));
    uint32_t cp = 0;
    uint64_t off = 0;
    CN_TRY(get_req(st, fl, &cp, &off, "a DOCTYPE cut short"));
    if (cp == 'S' || cp == 'P') {
        unget(st, cp, off);
        char w[8];
        uint32_t wl = 0;
        CN_TRY(read_word(st, fl, w, sizeof w, &wl));
        bool is_system = cp == 'S';
        if (!(is_system ? wl == 6 && memcmp(w, "SYSTEM", 6) == 0 : wl == 6 && memcmp(w, "PUBLIC", 6) == 0))
            return fail(st, off, "a bad external identifier");
        st->has_ext = true;
        CN_TRY(skip_space(st, fl, &n));
        if (!is_system) {
            CN_TRY(skip_literal(st, fl));
            CN_TRY(skip_space(st, fl, &n));
        }
        CN_TRY(skip_literal(st, fl));
        CN_TRY(skip_space(st, fl, &n));
        CN_TRY(get_req(st, fl, &cp, &off, "a DOCTYPE cut short"));
    }
    if (cp == '[') {
        CN_TRY(subset(st));
        CN_TRY(skip_space(st, fl, &n));
        CN_TRY(get_req(st, fl, &cp, &off, "a DOCTYPE cut short"));
    }
    if (cp != '>') return fail(st, off, "a DOCTYPE without its '>'");
    return CN_OK;
}

/* A parameter entity reference in the internal subset, after its '%'. */
static cn_status pe_reference(struct xml_state *st, uint64_t pct)
{
    uint32_t fl = st->n_frames;
    struct xml_name nm;
    CN_TRY(read_name(st, SK_NAME, fl, &nm));
    CN_TRY(expect(st, fl, ';', "a parameter entity reference without its ';'"));
    bool found = false;
    uint32_t idx = 0;
    CN_TRY(find(st, XR_PE, nm.span, nullptr, &idx, &found));
    if (!found) {
        if (st->has_ext) return refuse(st, CN_ERR_UNSUPPORTED, pct, "an entity declared outside the document");
        return fail(st, pct, "an undeclared parameter entity");
    }
    struct xml_rec r;
    CN_TRY(rec_get(st, idx, &r));
    if (r.flags & XF_EXT) return refuse(st, CN_ERR_UNSUPPORTED, pct, "an external entity");
    return enter_entity(st, idx, true, pct);
}

/* An entity value: its character references expanded, everything else kept as written. */
static cn_status entity_value(struct xml_state *st, uint32_t quote)
{
    uint32_t fl = st->n_frames;
    for (;;) {
        uint32_t cp = 0;
        uint64_t off = 0;
        CN_TRY(get_req(st, fl, &cp, &off, "an entity value without its closing quote"));
        if (cp == quote) return CN_OK;
        if (cp == '%') return fail(st, off, "'%' in an entity value");
        if (cp == '&') {
            uint32_t c2 = 0;
            uint64_t o2 = 0;
            CN_TRY(get_req(st, fl, &c2, &o2, "an entity value cut short"));
            if (c2 == '#') {
                uint32_t v = 0;
                CN_TRY(charref(st, off, &v));
                cp = v;
            } else {
                if (!is_name_start(c2)) return fail(st, off, "'&' in an entity value not starting a reference");
                /* A general entity reference is kept as written; it expands where the entity is used. */
                CN_TRY(store_cp(st, '&'));
                unget(st, c2, o2);
                struct xml_name ref;
                CN_TRY(read_name(st, SK_STORE, fl, &ref));
                CN_TRY(expect(st, fl, ';', "an entity reference without its ';'"));
                cp = ';';
            }
        }
        CN_TRY(store_cp(st, cp));
    }
}

static cn_status entity_decl(struct xml_state *st, uint32_t fl)
{
    CN_TRY(skip_space_req(st, fl, "a space expected in an entity declaration"));
    uint32_t cp = 0;
    uint64_t off = 0;
    CN_TRY(get_req(st, fl, &cp, &off, "an entity declaration cut short"));
    bool pe = cp == '%';
    if (pe) {
        CN_TRY(skip_space_req(st, fl, "a space expected in an entity declaration"));
    } else {
        unget(st, cp, off);
    }
    struct xml_name nm;
    CN_TRY(read_name(st, SK_STORE, fl, &nm));
    if (nm.colons > 0) return fail(st, doc_off(st), "a colon in an entity name");
    CN_TRY(skip_space_req(st, fl, "a space expected after the entity name"));
    CN_TRY(get_req(st, fl, &cp, &off, "an entity declaration cut short"));
    struct xml_rec r;
    memset(&r, 0, sizeof r);
    r.kind = pe ? XR_PE : XR_GE;
    r.key_pos = nm.span.pos;
    r.key_len = nm.span.len;
    uint32_t n = 0;
    if (cp == '"' || cp == '\'') {
        r.val_pos = st->aux->store.length;
        CN_TRY(entity_value(st, cp));
        r.val_len = st->aux->store.length - r.val_pos;
        CN_TRY(skip_space(st, fl, &n));
        CN_TRY(get_req(st, fl, &cp, &off, "an entity declaration without its '>'"));
    } else {
        unget(st, cp, off);
        char w[8];
        uint32_t wl = 0;
        CN_TRY(read_word(st, fl, w, sizeof w, &wl));
        if (wl == 6 && memcmp(w, "SYSTEM", 6) == 0) {
            CN_TRY(skip_space_req(st, fl, "a space expected in an entity declaration"));
            CN_TRY(skip_literal(st, fl));
        } else if (wl == 6 && memcmp(w, "PUBLIC", 6) == 0) {
            CN_TRY(skip_space_req(st, fl, "a space expected in an entity declaration"));
            CN_TRY(skip_literal(st, fl));
            CN_TRY(skip_space_req(st, fl, "a space expected in an entity declaration"));
            CN_TRY(skip_literal(st, fl));
        } else {
            return fail(st, off, "a bad entity declaration");
        }
        r.flags |= XF_EXT;
        CN_TRY(skip_space(st, fl, &n));
        CN_TRY(get_req(st, fl, &cp, &off, "an entity declaration without its '>'"));
        if (!pe && cp == 'N') {
            unget(st, cp, off);
            CN_TRY(read_word(st, fl, w, sizeof w, &wl));
            if (!(wl == 5 && memcmp(w, "NDATA", 5) == 0)) return fail(st, off, "a bad entity declaration");
            CN_TRY(skip_space_req(st, fl, "a space expected before NDATA's name"));
            struct xml_name notation;
            CN_TRY(read_name(st, SK_NONE, fl, &notation));
            if (notation.colons > 0) return fail(st, doc_off(st), "a colon in a notation name");
            r.flags |= XF_UNPARSED;
            CN_TRY(skip_space(st, fl, &n));
            CN_TRY(get_req(st, fl, &cp, &off, "an entity declaration without its '>'"));
        }
    }
    if (cp != '>') return fail(st, off, "an entity declaration without its '>'");
    bool found = false;
    uint32_t idx = 0;
    CN_TRY(find(st, r.kind, nm.span, nullptr, &idx, &found));
    if (found) return CN_OK;
    return rec_add(st, &r, &idx);
}

static cn_status attlist_decl(struct xml_state *st, uint32_t fl)
{
    CN_TRY(skip_space_req(st, fl, "a space expected in an ATTLIST declaration"));
    struct xml_name el;
    CN_TRY(read_name(st, SK_STORE, fl, &el));
    for (;;) {
        uint32_t n = 0;
        CN_TRY(skip_space(st, fl, &n));
        uint32_t cp = 0;
        uint64_t off = 0;
        CN_TRY(get_req(st, fl, &cp, &off, "an ATTLIST declaration cut short"));
        if (cp == '>') return CN_OK;
        if (n == 0) return fail(st, off, "a space expected before an attribute definition");
        unget(st, cp, off);
        struct xml_name an;
        CN_TRY(read_name(st, SK_STORE, fl, &an));
        CN_TRY(skip_space_req(st, fl, "a space expected before the attribute type"));
        bool cdata = false;
        CN_TRY(get_req(st, fl, &cp, &off, "an ATTLIST declaration cut short"));
        if (cp == '(') {
            CN_TRY(skip_group(st, fl));
        } else {
            unget(st, cp, off);
            char w[16];
            uint32_t wl = 0;
            CN_TRY(read_word(st, fl, w, sizeof w, &wl));
            static const char *const plain[] = {"ID", "IDREF", "IDREFS", "ENTITY", "ENTITIES", "NMTOKEN", "NMTOKENS"};
            bool known = false;
            if (wl == 5 && memcmp(w, "CDATA", 5) == 0) {
                cdata = true;
                known = true;
            }
            for (uint32_t i = 0; i < sizeof plain / sizeof plain[0] && !known; i++) {
                size_t len = strlen(plain[i]);
                known = wl == len && memcmp(w, plain[i], len) == 0;
            }
            if (!known && wl == 8 && memcmp(w, "NOTATION", 8) == 0) {
                CN_TRY(skip_space_req(st, fl, "a space expected after NOTATION"));
                CN_TRY(expect(st, fl, '(', "a NOTATION type without its '('"));
                CN_TRY(skip_group(st, fl));
                known = true;
            }
            if (!known) return fail(st, off, "a bad attribute type");
        }
        CN_TRY(skip_space_req(st, fl, "a space expected before the default"));
        CN_TRY(get_req(st, fl, &cp, &off, "an attribute default cut short"));
        bool has_default = false;
        uint32_t quote = 0;
        if (cp == '#') {
            char w[8];
            uint32_t wl = 0;
            CN_TRY(read_word(st, fl, w, sizeof w, &wl));
            if (wl == 5 && memcmp(w, "FIXED", 5) == 0) {
                CN_TRY(skip_space_req(st, fl, "a space expected after #FIXED"));
                CN_TRY(get_req(st, fl, &quote, &off, "an attribute default without its quotes"));
                has_default = true;
            } else if (!((wl == 8 && memcmp(w, "REQUIRED", 8) == 0) || (wl == 7 && memcmp(w, "IMPLIED", 7) == 0))) {
                return fail(st, off, "a bad attribute default");
            }
        } else if (cp == '"' || cp == '\'') {
            quote = cp;
            has_default = true;
        } else {
            return fail(st, off, "a bad attribute default");
        }
        uint64_t vpos = 0, vlen = 0;
        if (has_default) {
            if (quote != '"' && quote != '\'') return fail(st, off, "an attribute default without its quotes");
            ev_reset(st);
            struct xml_span val;
            CN_TRY(read_value(st, quote, !cdata, &val));
            CN_TRY(copy_to_store(st, val, &vpos));
            vlen = val.len;
            ev_reset(st);
        }
        bool found = false;
        uint32_t idx = 0;
        struct xml_span sub = {an.span.pos, an.span.len, WH_STORE};
        CN_TRY(find(st, XR_ATT, el.span, &sub, &idx, &found));
        if (found) continue;
        struct xml_rec r;
        memset(&r, 0, sizeof r);
        r.kind = XR_ATT;
        r.key_pos = el.span.pos;
        r.key_len = el.span.len;
        r.sub_pos = an.span.pos;
        r.sub_len = an.span.len;
        r.val_pos = vpos;
        r.val_len = vlen;
        r.flags = (uint8_t)((cdata ? XF_CDATA : 0) | (has_default ? XF_DEFAULT : 0));
        r.prefix = an.colons > 0 ? (uint32_t)an.colon_at : 0;
        CN_TRY(rec_add(st, &r, &idx));
    }
}

static cn_status decl(struct xml_state *st, uint64_t lt)
{
    uint32_t fl = st->n_frames;
    uint32_t cp = 0;
    uint64_t off = 0;
    CN_TRY(get_req(st, fl, &cp, &off, "a markup declaration cut short"));
    if (cp == '?') return pi(st, lt, fl);
    if (cp == '[') return fail(st, lt, "a conditional section in the internal subset");
    if (cp != '!') return fail(st, lt, "a bad markup declaration in the internal subset");
    CN_TRY(get_req(st, fl, &cp, &off, "a markup declaration cut short"));
    if (cp == '-') return comment_tail(st, fl);
    unget(st, cp, off);
    char w[16];
    uint32_t wl = 0;
    CN_TRY(read_word(st, fl, w, sizeof w, &wl));
    if (wl == 6 && memcmp(w, "ENTITY", 6) == 0) return entity_decl(st, fl);
    if (wl == 7 && memcmp(w, "ATTLIST", 7) == 0) return attlist_decl(st, fl);
    if ((wl == 7 && memcmp(w, "ELEMENT", 7) == 0) || (wl == 8 && memcmp(w, "NOTATION", 8) == 0))
        return skip_decl(st, fl);
    return fail(st, lt, "a bad markup declaration in the internal subset");
}

static cn_status subset(struct xml_state *st)
{
    for (;;) {
        uint32_t cp = 0;
        uint64_t off = 0;
        cn_status s = get(st, GET_CONTENT, 0, &cp, &off);
        if (s == CN_EOF) return fail(st, doc_off(st), "the document ends inside the DOCTYPE");
        CN_TRY(s);
        if (is_space(cp)) continue;
        if (cp == ']') {
            if (st->n_frames > 0) return fail(st, off, "a ']' from a parameter entity text closes no subset");
            return CN_OK;
        }
        if (cp == '%') {
            CN_TRY(pe_reference(st, off));
            continue;
        }
        if (cp == '<') {
            CN_TRY(decl(st, off));
            continue;
        }
        return fail(st, off, "a bad markup declaration in the internal subset");
    }
}

static cn_status detect(struct xml_state *st)
{
    CN_TRY(win_fill(st, 4));
    uint32_t avail = st->win_len - st->win_pos;
    const uint8_t *p = (const uint8_t *)st->win.ptr + st->win_pos;
    uint32_t skip = 0;
    st->enc = ENC_UTF8;
    st->detected16 = false;
    if (avail >= 3 && p[0] == 0xEF && p[1] == 0xBB && p[2] == 0xBF) {
        skip = 3;
    } else if (avail >= 2 && p[0] == 0xFE && p[1] == 0xFF) {
        st->enc = ENC_UTF16BE;
        st->detected16 = true;
        skip = 2;
    } else if (avail >= 2 && p[0] == 0xFF && p[1] == 0xFE) {
        st->enc = ENC_UTF16LE;
        st->detected16 = true;
        skip = 2;
    } else if (avail >= 4 && p[0] == 0 && p[1] == 0x3C && p[2] == 0 && p[3] == 0x3F) {
        st->enc = ENC_UTF16BE;
        st->detected16 = true;
    } else if (avail >= 4 && p[0] == 0x3C && p[1] == 0 && p[2] == 0x3F && p[3] == 0) {
        st->enc = ENC_UTF16LE;
        st->detected16 = true;
    }
    st->win_pos += skip;
    st->bom_len = skip;
    st->phase = PH_PROLOG;
    return CN_OK;
}

static cn_status prolog_step(struct xml_state *st, struct io_xml_event *ev)
{
    uint32_t cp = 0;
    uint64_t off = 0;
    cn_status s = get(st, GET_CONTENT, 0, &cp, &off);
    if (s == CN_EOF) return fail(st, doc_off(st), "the document has no root element");
    CN_TRY(s);
    if (is_space(cp)) return CN_PENDING;
    if (cp != '<') return fail(st, off, "text before the root element");
    uint64_t lt = off;
    uint32_t fl = st->n_frames;
    CN_TRY(get_req(st, fl, &cp, &off, "the document ends inside markup"));
    if (cp == '?') {
        CN_TRY(pi(st, lt, fl));
        return CN_PENDING;
    }
    if (cp == '!') {
        CN_TRY(get_req(st, fl, &cp, &off, "a markup declaration cut short"));
        if (cp == '-') {
            CN_TRY(comment_tail(st, fl));
            return CN_PENDING;
        }
        unget(st, cp, off);
        CN_TRY(expect_word(st, fl, "DOCTYPE", "a markup declaration before the root element"));
        CN_TRY(doctype(st, lt, fl));
        return CN_PENDING;
    }
    if (cp == '/') return fail(st, lt, "an end tag before the root element");
    if (!is_name_start(cp)) return fail(st, lt, "'<' not followed by a name");
    unget(st, cp, off);
    CN_TRY(start_tag(st, ev, lt, fl));
    st->phase = PH_CONTENT;
    return CN_OK;
}

static cn_status epilog_step(struct xml_state *st, struct io_xml_event *ev)
{
    uint32_t cp = 0;
    uint64_t off = 0;
    cn_status s = get(st, GET_CONTENT, 0, &cp, &off);
    if (s == CN_EOF) {
        st->phase = PH_DONE;
        ev->kind = IO_XML_DONE;
        ev->offset = doc_off(st);
        return CN_OK;
    }
    CN_TRY(s);
    if (is_space(cp)) return CN_PENDING;
    if (cp != '<') return fail(st, off, "text after the root element");
    uint64_t lt = off;
    uint32_t fl = 0;
    CN_TRY(get_req(st, fl, &cp, &off, "the document ends inside markup"));
    if (cp == '?') {
        CN_TRY(pi(st, lt, fl));
        return CN_PENDING;
    }
    if (cp == '!') {
        CN_TRY(get_req(st, fl, &cp, &off, "a markup declaration cut short"));
        if (cp == '-') {
            CN_TRY(comment_tail(st, fl));
            return CN_PENDING;
        }
        return fail(st, lt, "a markup declaration after the root element");
    }
    if (is_name_start(cp)) return fail(st, lt, "a second root element");
    return fail(st, lt, "'<' not followed by a name");
}

static cn_status finish_text(struct xml_state *st)
{
    if (st->ev.spilled) CN_TRY(tmp_stream_seal(&st->aux->ev_stream));
    st->aux->text = (struct io_nt_line){.mem = st->ev.spilled ? nullptr : (const uint8_t *)st->ev.slab.ptr,
                                        .stream = st->ev.spilled ? &st->aux->ev_stream : nullptr,
                                        .len = st->ev.total};
    return CN_OK;
}

static cn_status next_event(struct xml_state *st, struct io_xml_event *ev)
{
    if (st->pending_empty) {
        st->pending_empty = false;
        return emit_end(st, ev, st->empty_off);
    }
    for (;;) {
        cn_status s = CN_OK;
        switch (st->phase) {
        case PH_START: CN_TRY(detect(st)); continue;
        case PH_PROLOG: s = prolog_step(st, ev); break;
        case PH_CONTENT: s = content_step(st, ev); break;
        case PH_EPILOG: s = epilog_step(st, ev); break;
        default: return CN_EOF;
        }
        if (s != CN_PENDING) return s;
    }
}

cn_status io_xml_open(struct io_xml *x, struct run_ctx *ctx, const struct io_options *options, struct io_conv_in *in)
{
    struct xml_state *st = st_of(x);
    *st = (struct xml_state){0};
    st->ctx = ctx;
    st->in = *in;
    st->entities_max = options != nullptr && options->xml_entities_max != 0 ? options->xml_entities_max : IO_XML_ENTITIES_MAX;
    st->expansion_max = options != nullptr && options->xml_expansion_max != 0 ? options->xml_expansion_max : IO_XML_EXPANSION_MAX;
    st->depth_max = options != nullptr && options->xml_depth_max != 0 ? options->xml_depth_max : IO_XML_DEPTH_MAX;
    st->rec_top = XML_BUCKETS;
    st->phase = PH_START;
    cn_status s = mem_slab_get(ctx->runtime, ctx->account, &st->aux_slab);
    if (s == CN_OK) {
        st->aux = (struct xml_aux *)st->aux_slab.ptr;
        memset(st->aux, 0, sizeof *st->aux);
        s = pc_array_open(&st->recs, ctx, sizeof(struct xml_rec), 0);
    }
    if (s == CN_OK) {
        st->made |= M_RECS;
        s = pc_array_open(&st->attrs, ctx, sizeof(struct xml_attr), 0);
    }
    if (s == CN_OK) {
        st->made |= M_ATTRS;
        s = pc_stack_open(&st->scope, ctx, sizeof(struct xml_scope));
    }
    if (s == CN_OK) {
        st->made |= M_SCOPE;
        s = pc_stack_open(&st->frames, ctx, sizeof(struct xml_frame));
    }
    if (s == CN_OK) {
        st->made |= M_FRAMES;
        s = tmp_stream_create(ctx, TMP_REWINDABLE, &st->aux->store);
    }
    if (s == CN_OK) {
        st->made |= M_STASH;
        s = pc_array_open(&st->aux->stash, ctx, STASH_PAGE, 0);
    }
    if (s == CN_OK) {
        st->made |= M_HEADS;
        s = pc_array_open(&st->aux->heads, ctx, sizeof(uint32_t), 0);
    }
    if (s == CN_OK) {
        st->made |= M_STORE;
        s = xml_store_put(st, (const uint8_t *)IO_XML_NS, XML_NS_LEN);
    }
    if (s != CN_OK) io_xml_close(x);
    return s;
}

cn_status io_xml_next(struct io_xml *x, struct io_xml_event *ev, struct io_conv_error *err)
{
    struct xml_state *st = st_of(x);
    st->err = err;
    *ev = (struct io_xml_event){0};
    if (st->failed != CN_OK) return st->failed;
    if (st->phase == PH_DONE) return CN_EOF;
    ev_reset(st);
    cn_status s = next_event(st, ev);
    if (s == CN_OK) {
        s = finish_text(st);
        if (s != CN_OK) st->failed = s;
    } else if (s != CN_EOF) {
        st->failed = s;
    }
    return s;
}

cn_status io_xml_attr(struct io_xml *x, uint32_t i, struct io_xml_attr *out)
{
    struct xml_state *st = st_of(x);
    if (i >= st->n_attrs) return CN_ERR_ARGUMENT;
    struct xml_attr a;
    CN_TRY(pc_array_get(&st->attrs, i, &a));
    *out = a.a;
    return CN_OK;
}

struct io_nt_line *io_xml_text(struct io_xml *x)
{
    return &st_of(x)->aux->text;
}

void io_xml_close(struct io_xml *x)
{
    struct xml_state *st = st_of(x);
    if (st->made & M_STORE) tmp_stream_drop(&st->aux->store);
    if (st->made & M_FRAMES) pc_stack_close(&st->frames);
    if (st->made & M_SCOPE) pc_stack_close(&st->scope);
    if (st->made & M_ATTRS) pc_array_close(&st->attrs);
    if (st->made & M_RECS) pc_array_close(&st->recs);
    if (st->made & M_STASH) pc_array_close(&st->aux->stash);
    if (st->made & M_HEADS) pc_array_close(&st->aux->heads);
    if (st->ev.spilled) tmp_stream_drop(&st->aux->ev_stream);
    if (st->ev.slab.ptr != nullptr) mem_slab_put(st->ctx->runtime, st->ctx->account, st->ev.slab);
    if (st->win.ptr != nullptr) mem_slab_put(st->ctx->runtime, st->ctx->account, st->win);
    if (st->fbuf.ptr != nullptr) mem_slab_put(st->ctx->runtime, st->ctx->account, st->fbuf);
    if (st->aux_slab.ptr != nullptr) mem_slab_put(st->ctx->runtime, st->ctx->account, st->aux_slab);
    *st = (struct xml_state){0};
}
