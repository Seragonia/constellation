/* Turtle and TriG (W3C RDF 1.1): a record is checked whole, applying its directives, then its triples go into the
 * batch. A record cut by a full batch is parsed again and its triples already sent are skipped; the blank nodes it
 * makes are named from its offset and their order, so they come out the same. */
#include "io_read.h"

#include <stdio.h>

/* ---- Records ---- */

enum : uint8_t { SC_TOP, SC_COMMENT, SC_IRI, SC_STRING, SC_LONG, SC_WORD };

static bool is_space(int b)
{
    return b == ' ' || b == '\t' || b == '\n' || b == '\r';
}

/* Whether a byte ends a name, a number or a keyword. */
static bool ends_word(int b)
{
    return b < 0 || is_space(b) || (b != 0 && strchr("<\"'()[]{},;#^", b) != nullptr);
}

uint8_t io_ttl_feed(struct io_ttl_scan *scan, const uint8_t *bytes, uint32_t n, bool at_end, uint32_t *used)
{
    uint32_t i = 0;
    while (i < n) {
        uint8_t b = bytes[i];
        switch (scan->state) {
        case SC_COMMENT:
            if (b == '\n' || b == '\r') scan->state = SC_TOP;
            i++;
            continue;
        case SC_IRI:
            // A space never is in an IRI: the IRI is broken, and the parser says so.
            if (b == '>' || is_space(b)) scan->state = SC_TOP;
            i++;
            continue;
        case SC_STRING:
        case SC_LONG:
            if (scan->escape) {
                scan->escape = false;
            } else if (b == '\\') {
                scan->escape = true;
                scan->quotes = 0;
            } else if (b == scan->quote) {
                if (scan->state == SC_STRING || ++scan->quotes == 3) scan->state = SC_TOP;
            } else {
                scan->quotes = 0;
                if (scan->state == SC_STRING && (b == '\n' || b == '\r')) scan->state = SC_TOP;
            }
            i++;
            continue;
        case SC_WORD:
            if (scan->word_start && b == '.' && !(i + 1 < n && bytes[i + 1] >= '0' && bytes[i + 1] <= '9')) {
                // A word starts with '.' only when it is a number; otherwise the '.' ends the statement.
                if (i + 1 == n && !at_end) {
                    *used = i;
                    return IO_CSV_MORE;
                }
                scan->state = SC_TOP;
                if (scan->depth == 0) {
                    *used = i + 1;
                    return IO_CSV_RECORD;
                }
                i++;
                continue;
            }
            scan->word_start = false;
            if (scan->escape) {
                scan->escape = false;
                i++;
            } else if (b == '\\') {
                scan->escape = true;
                i++;
            } else if (ends_word(b)) {
                scan->state = SC_TOP;
            } else if (b != '.') {
                i++;
            } else {
                // Dots end the statement unless a name or number goes on after them.
                uint32_t j = i;
                while (j < n && bytes[j] == '.') j++;
                if (j == n && !at_end) {
                    *used = i;
                    return IO_CSV_MORE;
                }
                if (j < n && !ends_word(bytes[j])) {
                    i = j;
                } else if (scan->depth == 0) {
                    *used = i + 1;
                    return IO_CSV_RECORD;
                } else {
                    i = j;
                    scan->state = SC_TOP;
                }
            }
            continue;
        default: break;
        }
        if (is_space(b)) {
            i++;
            continue;
        }
        if (b == '#') {
            scan->state = SC_COMMENT;
            i++;
            continue;
        }
        scan->content = true;
        if (b == '<') {
            scan->state = SC_IRI;
            i++;
        } else if (b == '"' || b == '\'') {
            if (n - i < 3 && !at_end) {
                *used = i;
                return IO_CSV_MORE;
            }
            bool triple = n - i >= 3 && bytes[i + 1] == b && bytes[i + 2] == b;
            bool empty = !triple && n - i >= 2 && bytes[i + 1] == b;
            scan->quote = b;
            scan->quotes = 0;
            scan->state = triple ? SC_LONG : empty ? SC_TOP : SC_STRING;
            i += triple ? 3 : empty ? 2 : 1;
        } else if (b == '[' || b == '(') {
            scan->depth++;
            i++;
        } else if (b == ']' || b == ')') {
            if (scan->depth > 0) scan->depth--;
            i++;
        } else if ((b == '{' || b == '}') && scan->depth == 0) {
            *used = i + 1;
            return IO_CSV_RECORD;
        } else if (ends_word(b)) {
            i++;
        } else {
            scan->state = SC_WORD;
            scan->word_start = true;
        }
    }
    *used = n;
    if (!at_end) return IO_CSV_MORE;
    return scan->content ? IO_CSV_RECORD : IO_CSV_COMMENT;
}

/* ---- Terms ---- */

enum : uint8_t { TK_NONE, TK_SPAN, TK_PNAME, TK_WORK, TK_NAMES, TK_CONST, TK_GEN };
enum : uint8_t { C_TYPE, C_FIRST, C_REST, C_NIL, C_INTEGER, C_DECIMAL, C_DOUBLE, C_BOOLEAN, C_TRUE, C_FALSE };

#define RDF_NS "http://www.w3.org/1999/02/22-rdf-syntax-ns#"
#define XSD_NS "http://www.w3.org/2001/XMLSchema#"
static const char *const consts[] = {RDF_NS "type",    RDF_NS "first",   RDF_NS "rest",   RDF_NS "nil",
                                     XSD_NS "integer", XSD_NS "decimal", XSD_NS "double", XSD_NS "boolean",
                                     "true",           "false"};

/* A term of a triple: bytes of the record, a prefixed name, bytes of the work array or of the names area, a constant,
 * or a blank node that the record makes. */
struct ttl_term {
    uint64_t begin, end; /* the span, a prefixed name's local part, a range of work or names; TK_GEN: its number */
    uint64_t len;        /* the value's length */
    uint64_t names_off;  /* TK_PNAME: the prefix's IRI in the names area */
    uint64_t names_len;
    uint8_t kind;
    uint8_t sub; /* TK_SPAN: its io_nt_kind; TK_CONST: which */
    uint8_t tag;
};

struct ttl {
    struct io_reader_state *reader;
    struct io_ttl_state *st;
    struct io_nt_cursor cur;
    struct exec_batch *out; /* null in the check pass */
    uint64_t start;         /* the record's offset in the text */
    uint64_t emitted;
    uint64_t made; /* blank nodes made */
    uint64_t top;  /* of the work array */
    bool trig;
    bool closes; /* the record ends a TriG graph */
};

static cn_status fail(struct ttl *t, const char *reason)
{
    t->cur.reason = reason;
    return CN_ERR_IMPORT_CORRUPT;
}

static int at(struct ttl *t, uint64_t pos)
{
    return io_nt_at(t->cur.line, pos);
}

static int peek(struct ttl *t)
{
    return at(t, t->cur.pos);
}

static void skip_space(struct ttl *t)
{
    for (;;) {
        int b = peek(t);
        if (is_space(b)) {
            t->cur.pos++;
        } else if (b == '#') {
            while (b >= 0 && b != '\n' && b != '\r') b = at(t, ++t->cur.pos);
        } else {
            return;
        }
    }
}

static struct ttl_term constant(uint8_t which)
{
    uint8_t tag = which >= C_TRUE ? FMT_TAG_STRING : FMT_TAG_IRI;
    return (struct ttl_term){.kind = TK_CONST, .sub = which, .tag = tag, .len = strlen(consts[which])};
}

static uint32_t made_label(const struct ttl *t, uint64_t number, char *buf)
{
    // 0xFF never occurs in UTF-8, so no label in the text has this form.
    return (uint32_t)snprintf(buf, 48, "\xFF%llu.%llu", (unsigned long long)t->start, (unsigned long long)number);
}

static struct ttl_term made_node(struct ttl *t)
{
    char buf[48];
    uint64_t number = t->made++;
    return (struct ttl_term){.kind = TK_GEN, .begin = number, .tag = FMT_TAG_BYTES, .len = made_label(t, number, buf)};
}

/* Copies work array bytes [off, off + len) to or from a buffer. */
static cn_status work_write(struct ttl *t, uint64_t off, const void *src, uint64_t len)
{
    return len == 0 ? CN_OK : pc_array_write_run(io_csv_work(t->reader), off, len, src);
}

static cn_status work_read(struct ttl *t, uint64_t off, void *dst, uint64_t len)
{
    return len == 0 ? CN_OK : pc_array_read_run(io_csv_work(t->reader), off, len, dst);
}

static cn_status work_push(void *ctx, cn_slice bytes)
{
    struct ttl *t = ctx;
    CN_TRY(work_write(t, t->top, bytes.ptr, bytes.len));
    t->top += bytes.len;
    return CN_OK;
}

/* A term's value in pieces. */
struct term_walk {
    struct ttl *t;
    const struct ttl_term *term;
};

static cn_status range_pieces(struct ttl *t, bool names, uint64_t off, uint64_t len, uint8_t *buf, uint32_t cap,
                              io_piece_fn *piece, void *ctx)
{
    for (uint64_t done = 0; done < len;) {
        uint32_t n = len - done < cap ? (uint32_t)(len - done) : cap;
        CN_TRY(names ? io_csv_names_read(t->reader, off + done, n, buf) : work_read(t, off + done, buf, n));
        CN_TRY(piece(ctx, (cn_slice){buf, n}));
        done += n;
    }
    return CN_OK;
}

static cn_status term_pieces(void *ctx, io_piece_fn *piece, void *piece_ctx)
{
    const struct term_walk *walk = ctx;
    struct ttl *t = walk->t;
    const struct ttl_term *term = walk->term;
    uint8_t buf[512];
    switch (term->kind) {
    case TK_SPAN: {
        struct io_nt_term span = {.begin = term->begin, .end = term->end, .decoded = term->len, .kind = term->sub};
        return io_nt_decode(t->cur.line, &span, buf, sizeof buf, piece, piece_ctx);
    }
    case TK_PNAME: {
        CN_TRY(range_pieces(t, true, term->names_off, term->names_len, buf, sizeof buf, piece, piece_ctx));
        uint32_t have = 0;
        for (uint64_t pos = term->begin; pos < term->end;) {
            int b = at(t, pos);
            if (b == '\\') b = at(t, ++pos);
            if (b < 0) return t->cur.line->status != CN_OK ? t->cur.line->status : CN_ERR_INTERNAL;
            buf[have++] = (uint8_t)b;
            pos++;
            if (have == sizeof buf) {
                CN_TRY(piece(piece_ctx, (cn_slice){buf, have}));
                have = 0;
            }
        }
        return have > 0 ? piece(piece_ctx, (cn_slice){buf, have}) : CN_OK;
    }
    case TK_WORK:
    case TK_NAMES:
        return range_pieces(t, term->kind == TK_NAMES, term->begin, term->end - term->begin, buf, sizeof buf, piece,
                            piece_ctx);
    case TK_CONST: return piece(piece_ctx, (cn_slice){(const uint8_t *)consts[term->sub], term->len});
    case TK_GEN: {
        char label[48];
        uint32_t n = made_label(t, term->begin, label);
        return piece(piece_ctx, (cn_slice){(const uint8_t *)label, n});
    }
    default: return CN_OK;
    }
}

struct scratch_fill {
    uint8_t *bytes;
    uint32_t len;
};

static cn_status scratch_piece(void *ctx, cn_slice piece)
{
    struct scratch_fill *fill = ctx;
    if (piece.len > IO_NT_SCRATCH - fill->len) return CN_ERR_INTERNAL;
    memcpy(fill->bytes + fill->len, piece.ptr, piece.len);
    fill->len += (uint32_t)piece.len;
    return CN_OK;
}

static cn_status term_set(struct ttl *t, uint32_t col, const struct ttl_term *term)
{
    struct io_reader_state *reader = t->reader;
    struct term_walk walk = {t, term};
    if (term->kind == TK_NONE) return exec_batch_cell_set(reader->ctx, t->out, col, &(val_ref){.tag = FMT_TAG_NULL});
    if (term->len > FMT_INLINE_VALUE_MAX) return io_set_long(reader, t->out, col, term->tag, term_pieces, &walk);
    struct scratch_fill fill = {io_csv_scratch(reader), 0};
    CN_TRY(term_pieces(&walk, scratch_piece, &fill));
    val_ref value = {.tag = term->tag, .u.s = {fill.bytes, fill.len}};
    return exec_batch_cell_set(reader->ctx, t->out, col, &value);
}

struct object {
    struct ttl_term term, datatype, lang;
};

/* One triple: only counted in the check pass and in the skipped part of a record, otherwise a row of the batch. */
static cn_status emit(struct ttl *t, const struct ttl_term *s, const struct ttl_term *p, const struct object *o)
{
    if (t->out == nullptr || t->emitted < t->st->skip) {
        t->emitted++;
        return CN_OK;
    }
    struct io_reader_state *reader = t->reader;
    CN_TRY(exec_batch_row_begin(t->out));
    val_ref sequence = {.tag = FMT_TAG_INTEGER, .u.i = (int64_t)(t->st->triples + t->emitted + 1)};
    CN_TRY(exec_batch_cell_set(reader->ctx, t->out, 0, &sequence));
    struct ttl_term graph = {
        .kind = TK_WORK, .end = t->st->graph_len, .len = t->st->graph_len, .tag = t->st->graph_tag};
    if (t->st->graph_tag == FMT_TAG_NULL) graph.kind = TK_NONE;
    const struct ttl_term *terms[IO_NT_COLS] = {s, p, &o->term, &o->datatype, &o->lang, &graph};
    for (uint32_t i = 0; i < IO_NT_COLS; i++) CN_TRY(term_set(t, i + 1, terms[i]));
    cn_status status = exec_batch_row_end(reader->ctx, t->out);
    if (status == CN_PENDING && t->out->rows == 0) {
        t->cur.reason = "row larger than a batch";
        return CN_ERR_IMPORT_LIMIT;
    }
    CN_TRY(status);
    t->emitted++;
    reader->counts.rows_read++;
    reader->counts.rows_emitted++;
    return CN_OK;
}

/* ---- IRIs ---- */

struct range_src {
    struct ttl *t;
    uint64_t off;
    bool names;
};

static cn_status range_read(const struct base_src *src, uint64_t off, uint8_t *dst, uint32_t cap, uint32_t *n)
{
    const struct range_src *range = src->ctx;
    *n = src->len - off < cap ? (uint32_t)(src->len - off) : cap;
    if (range->names) return io_csv_names_read(range->t->reader, range->off + off, *n, dst);
    return work_read(range->t, range->off + off, dst, *n);
}

static cn_status piece_push(void *ctx, const struct base_iri_piece *piece)
{
    struct ttl *t = ctx;
    CN_TRY(work_write(t, t->top, piece, sizeof *piece));
    t->top += sizeof *piece;
    return CN_OK;
}

static cn_status piece_pop(void *ctx, struct base_iri_piece *piece)
{
    struct ttl *t = ctx;
    t->top -= sizeof *piece;
    return work_read(t, t->top, piece, sizeof *piece);
}

/* Resolves the relative IRI ref against the base, into the work array. */
static cn_status resolve(struct ttl *t, const struct io_nt_term *ref, struct ttl_term *out)
{
    if (!t->st->has_base) return fail(t, "relative IRI with no base IRI");
    uint8_t buf[512];
    uint64_t ref_off = t->top;
    CN_TRY(io_nt_decode(t->cur.line, ref, buf, sizeof buf, work_push, t));
    struct range_src ref_range = {t, ref_off, false}, base_range = {t, t->st->base_off, true};
    const struct base_src ref_src = {t->top - ref_off, range_read, &ref_range};
    const struct base_src base_src = t->st->base_off == UINT64_MAX
                                         ? t->reader->options->base_iri
                                         : (struct base_src){t->st->base_len, range_read, &base_range};
    const struct base_iri_stack stack = {piece_push, piece_pop, t};
    uint64_t pieces_off = t->top;
    uint64_t len = 0;
    CN_TRY(base_iri_resolve(&ref_src, &base_src, &stack, &len));
    uint64_t pieces_end = t->top;
    for (uint64_t off = pieces_off; off < pieces_end; off += sizeof(struct base_iri_piece)) {
        struct base_iri_piece piece;
        CN_TRY(work_read(t, off, &piece, sizeof piece));
        uint64_t n = piece.end - piece.start;
        if (piece.from == BASE_IRI_SLASH) {
            CN_TRY(work_push(t, (cn_slice){(const uint8_t *)"/", 1}));
            continue;
        }
        for (uint64_t done = 0; done < n;) {
            uint32_t chunk = n - done < sizeof buf ? (uint32_t)(n - done) : (uint32_t)sizeof buf;
            const struct base_src *src = piece.from == BASE_IRI_BASE ? &base_src : &ref_src;
            CN_TRY(src->read_at(src, piece.start + done, buf, chunk, &chunk));
            if (chunk == 0) return CN_ERR_INTERNAL;
            CN_TRY(work_push(t, (cn_slice){buf, chunk}));
            done += chunk;
        }
    }
    *out = (struct ttl_term){.kind = TK_WORK, .begin = pieces_end, .end = t->top, .len = len, .tag = FMT_TAG_IRI};
    return CN_OK;
}

static cn_status iri_ref(struct ttl *t, struct ttl_term *out)
{
    if (at(t, t->cur.pos + 1) == '<') {
        t->cur.reason = "RDF 1.2 triple terms are not available";
        return CN_ERR_UNSUPPORTED_RDF12;
    }
    struct io_nt_term term;
    bool absolute = false;
    CN_TRY(io_nt_iri(&t->cur, &term, &absolute));
    if (!absolute) return resolve(t, &term, out);
    *out = (struct ttl_term){.kind = TK_SPAN,
                             .begin = term.begin,
                             .end = term.end,
                             .len = term.decoded,
                             .sub = IO_NT_IRI,
                             .tag = FMT_TAG_IRI};
    return CN_OK;
}

/* PN_PREFIX up to its ':' at cur->pos, which stays there; false when there is none. */
static bool prefix_name(struct ttl *t, uint64_t *end)
{
    uint64_t pos = t->cur.pos;
    uint32_t cp = 0, len = 0;
    if (peek(t) != ':') {
        if (!io_nt_char(t->cur.line, pos, &cp, &len) || !io_pn_u(cp) || cp == '_') return false;
        pos += len;
        uint64_t last = pos;
        while (io_nt_char(t->cur.line, pos, &cp, &len) && (io_pn_chars(cp) || cp == '.')) {
            pos += len;
            if (cp != '.') last = pos;
        }
        pos = last;
        if (at(t, pos) != ':') return false;
    }
    *end = pos;
    return true;
}

enum : uint32_t { ENTRY_BASE = UINT32_MAX };

/* The entries of the prefix table: a name's length (ENTRY_BASE for a base IRI), its IRI's length, the name, the IRI. */
static cn_status prefix_find(struct ttl *t, uint64_t name_at, uint64_t name_len, uint64_t *iri_off, uint64_t *iri_len)
{
    uint64_t end = io_csv_names_len(t->reader);
    bool found = false;
    for (uint64_t off = 0; off < end;) {
        uint32_t head[2];
        CN_TRY(io_csv_names_read(t->reader, off, sizeof head, (uint8_t *)head));
        uint64_t name = head[0] == ENTRY_BASE ? 0 : head[0];
        if (head[0] == name_len) {
            bool same = true;
            uint8_t byte = 0;
            for (uint64_t i = 0; same && i < name_len; i++) {
                CN_TRY(io_csv_names_read(t->reader, off + sizeof head + i, 1, &byte));
                same = at(t, name_at + i) == byte;
            }
            if (same) {
                found = true;
                *iri_off = off + sizeof head + name_len;
                *iri_len = head[1];
            }
        }
        off += sizeof head + name + head[1];
    }
    return found ? CN_OK : fail(t, "prefix not declared");
}

/* A prefixed name at cur->pos. */
static cn_status pname(struct ttl *t, struct ttl_term *out)
{
    uint64_t colon = 0;
    if (!prefix_name(t, &colon)) return fail(t, "expected an IRI, a prefixed name or a blank node");
    struct ttl_term term = {.kind = TK_PNAME, .tag = FMT_TAG_IRI};
    CN_TRY(prefix_find(t, t->cur.pos, colon - t->cur.pos, &term.names_off, &term.names_len));
    uint64_t pos = colon + 1;
    term.begin = pos;
    uint64_t last = pos, decoded = 0, last_decoded = 0;
    for (bool first = true;; first = false) {
        int b = at(t, pos);
        uint32_t cp = 0, len = 0;
        if (b == '%') {
            if (base_hex_digit(at(t, pos + 1)) < 0 || base_hex_digit(at(t, pos + 2)) < 0)
                return fail(t, "bad % escape in a prefixed name");
            pos += 3;
            decoded += 3;
        } else if (b == '\\') {
            int escaped = at(t, pos + 1);
            if (escaped <= 0 || strchr("_~.-!$&'()*+,;=/?#@%", escaped) == nullptr)
                return fail(t, "bad escape in a prefixed name");
            pos += 2;
            decoded += 1;
        } else if (io_nt_char(t->cur.line, pos, &cp, &len) && (io_pn_chars(cp) || cp == ':' || (!first && cp == '.'))) {
            if (first && !(io_pn_u(cp) || cp == ':' || (cp >= '0' && cp <= '9'))) break;
            pos += len;
            decoded += len;
            if (cp == '.') continue;
        } else {
            break;
        }
        last = pos;
        last_decoded = decoded;
    }
    term.end = last;
    term.len = term.names_len + last_decoded;
    t->cur.pos = last;
    *out = term;
    return CN_OK;
}

/* An IRI written either way. */
static cn_status iri(struct ttl *t, struct ttl_term *out)
{
    return peek(t) == '<' ? iri_ref(t, out) : pname(t, out);
}

/* ---- Literals ---- */

/* A quoted string at cur->pos, in one of the four forms. */
static cn_status string(struct ttl *t, struct ttl_term *out)
{
    int quote = peek(t);
    uint64_t pos = t->cur.pos + 1;
    bool long_form = at(t, pos) == quote && at(t, pos + 1) == quote;
    if (long_form) pos += 2;
    *out = (struct ttl_term){.kind = TK_SPAN, .sub = IO_NT_LITERAL, .tag = FMT_TAG_STRING, .begin = pos};
    for (;;) {
        int b = at(t, pos);
        if (b < 0 || (!long_form && (b == '\n' || b == '\r'))) return fail(t, "literal not closed");
        if (b == quote && (!long_form || (at(t, pos + 1) == quote && at(t, pos + 2) == quote))) break;
        uint32_t cp = 0, len = 0;
        if (!io_nt_unit(t->cur.line, IO_NT_LITERAL, pos, &cp, &len))
            return fail(t, b == '\\' ? "bad escape in a literal" : "invalid UTF-8");
        out->len += cp < 0x80 ? 1 : cp < 0x800 ? 2 : cp < 0x10000 ? 3 : 4;
        pos += len;
    }
    out->end = pos;
    t->cur.pos = pos + (long_form ? 3 : 1);
    return CN_OK;
}

static cn_status literal(struct ttl *t, struct object *o)
{
    CN_TRY(string(t, &o->term));
    if (peek(t) == '@') {
        struct io_nt_term lang;
        CN_TRY(io_nt_lang(&t->cur, &lang));
        o->lang = (struct ttl_term){.kind = TK_SPAN,
                                    .sub = IO_NT_LANG,
                                    .tag = FMT_TAG_STRING,
                                    .begin = lang.begin,
                                    .end = lang.end,
                                    .len = lang.decoded};
    } else if (peek(t) == '^') {
        if (at(t, t->cur.pos + 1) != '^') return fail(t, "bad datatype");
        t->cur.pos += 2;
        CN_TRY(iri(t, &o->datatype));
    }
    return CN_OK;
}

static uint64_t digits(struct ttl *t, uint64_t pos)
{
    while (at(t, pos) >= '0' && at(t, pos) <= '9') pos++;
    return pos;
}

/* An integer, decimal or double at cur->pos, kept as written; false when there is none. */
static bool number(struct ttl *t, struct object *o)
{
    uint64_t begin = t->cur.pos, pos = begin;
    if (at(t, pos) == '+' || at(t, pos) == '-') pos++;
    uint64_t whole = digits(t, pos);
    bool has_whole = whole > pos, has_frac = false, has_exp = false;
    pos = whole;
    if (at(t, pos) == '.') {
        // "1." is the integer 1 and the statement's end, unless an exponent follows: "1.e5" is a double.
        uint64_t frac = digits(t, pos + 1);
        has_frac = frac > pos + 1;
        if (has_frac || (has_whole && (at(t, pos + 1) | 0x20) == 'e')) pos = frac;
    }
    if (!has_whole && !has_frac) return false;
    if ((at(t, pos) | 0x20) == 'e') {
        uint64_t exp = pos + 1;
        if (at(t, exp) == '+' || at(t, exp) == '-') exp++;
        uint64_t end = digits(t, exp);
        has_exp = end > exp;
        if (has_exp) pos = end;
    }
    if (!has_exp && !has_frac) pos = whole;
    o->term = (struct ttl_term){
        .kind = TK_SPAN, .sub = IO_NT_LITERAL, .tag = FMT_TAG_STRING, .begin = begin, .end = pos, .len = pos - begin};
    o->datatype = constant(has_exp ? C_DOUBLE : has_frac ? C_DECIMAL : C_INTEGER);
    t->cur.pos = pos;
    return true;
}

/* the keyword word at cur->pos, consisting only of letters and not the beginning of a prefixed name, its length (0 if
 * none); */
static uint64_t keyword(struct ttl *t, const char *word)
{
    uint64_t n = strlen(word);
    for (uint64_t i = 0; i < n; i++)
        if ((at(t, t->cur.pos + i) | 0x20) != word[i]) return 0;
    int next = at(t, t->cur.pos + n);
    uint32_t cp = 0, len = 0;
    if (next == ':' || (io_nt_char(t->cur.line, t->cur.pos + n, &cp, &len) && io_pn_chars(cp))) return 0;
    if (next == '.' && io_nt_char(t->cur.line, t->cur.pos + n + 1, &cp, &len) && io_pn_chars(cp)) return 0;
    return n;
}

/* A keyword that must be written in this case. */
static bool exact(struct ttl *t, const char *word)
{
    uint64_t n = keyword(t, word);
    for (uint64_t i = 0; i < n; i++)
        if (at(t, t->cur.pos + i) != word[i]) return false;
    if (n > 0) t->cur.pos += n;
    return n > 0;
}

/* The letters of an '@' keyword, which a ':' may follow. */
static bool at_word(struct ttl *t, const char *word)
{
    uint64_t n = strlen(word);
    for (uint64_t i = 0; i < n; i++)
        if (at(t, t->cur.pos + i) != word[i]) return false;
    int next = at(t, t->cur.pos + n);
    if ((next | 0x20) >= 'a' && (next | 0x20) <= 'z') return false;
    t->cur.pos += n;
    return true;
}

/* ---- Statements ---- */

enum : uint8_t { FK_STMT, FK_PROPS, FK_LIST };
enum : uint8_t { PH_VERB, PH_OBJECT, PH_AFTER, PH_ITEM, PH_DONE };

/* One level of nesting: a statement, a [ property list ] or a ( collection ). The levels below the current one are in
 * the work array, each before the terms parsed inside it. */
struct frame {
    struct ttl_term subject; /* FK_LIST: the list node the next item goes on */
    struct ttl_term predicate;
    uint64_t below; /* where the level below is kept */
    uint64_t mark;  /* the work top before the predicate */
    uint8_t kind, phase;
    bool may_end; /* the predicate list can end here */
    bool items;
};

static cn_status push(struct ttl *t, struct frame *f, struct frame next)
{
    next.below = t->top;
    CN_TRY(work_write(t, t->top, f, sizeof *f));
    t->top += sizeof *f;
    *f = next;
    return CN_OK;
}

static cn_status pop(struct ttl *t, struct frame *f)
{
    uint64_t below = f->below;
    CN_TRY(work_read(t, below, f, sizeof *f));
    t->top = below;
    return CN_OK;
}

/* A node that opens a level: [ ... ] or ( ... ). Its value is known before what is inside, and *open says which of the
 * two it is. */
static cn_status nested(struct ttl *t, struct ttl_term *node, uint8_t *open)
{
    int b = peek(t);
    t->cur.pos++;
    skip_space(t);
    *open = 0;
    if (b == '[' && peek(t) == ']') {
        t->cur.pos++;
        *node = made_node(t);
    } else if (b == '[') {
        *node = made_node(t);
        *open = FK_PROPS + 1;
    } else if (peek(t) == ')') {
        t->cur.pos++;
        *node = constant(C_NIL);
    } else {
        *node = made_node(t);
        *open = FK_LIST + 1;
    }
    return CN_OK;
}

static struct frame level(uint8_t open, struct ttl_term node)
{
    return (struct frame){
        .kind = (uint8_t)(open - 1), .subject = node, .phase = open - 1 == FK_LIST ? PH_ITEM : PH_VERB};
}

static cn_status blank(struct ttl *t, struct ttl_term *out)
{
    struct io_nt_term label;
    CN_TRY(io_nt_blank(&t->cur, &label));
    *out = (struct ttl_term){.kind = TK_SPAN,
                             .sub = IO_NT_BLANK,
                             .tag = FMT_TAG_BYTES,
                             .begin = label.begin,
                             .end = label.end,
                             .len = label.decoded};
    return CN_OK;
}

/* An object or a collection item: a simple term, or a node whose level *open asks to enter. */
static cn_status object(struct ttl *t, struct object *o, uint8_t *open)
{
    *o = (struct object){0};
    *open = 0;
    int b = peek(t);
    if (b == '[' || b == '(') return nested(t, &o->term, open);
    if (b == '"' || b == '\'') return literal(t, o);
    if (b == '_' && at(t, t->cur.pos + 1) == ':') return blank(t, &o->term);
    if (number(t, o)) return CN_OK;
    for (uint8_t which = C_TRUE; which <= C_FALSE; which++)
        if (exact(t, consts[which])) {
            o->term = constant(which);
            o->datatype = constant(C_BOOLEAN);
            return CN_OK;
        }
    return iri(t, &o->term);
}

static cn_status subject(struct ttl *t, struct ttl_term *out, uint8_t *open)
{
    int b = peek(t);
    *open = 0;
    if (b == '[' || b == '(') return nested(t, out, open);
    if (b == '_' && at(t, t->cur.pos + 1) == ':') return blank(t, out);
    if (b == '"' || b == '\'' || (b >= '0' && b <= '9')) return fail(t, "a literal cannot be a subject");
    return iri(t, out);
}

static cn_status verb(struct ttl *t, struct ttl_term *out)
{
    if (peek(t) == 'a' && keyword(t, "a") == 1) {
        t->cur.pos++;
        *out = constant(C_TYPE);
        return CN_OK;
    }
    if (peek(t) == '_' || peek(t) == '[') return fail(t, "a blank node cannot be a predicate");
    return iri(t, out);
}

/* A term that every triple of a level repeats is copied to the work array when the record is in temp: reading it there
 * again for each triple would move the record's read window back and forth. */
static cn_status pin(struct ttl *t, struct ttl_term *term)
{
    if (t->cur.line->mem != nullptr || (term->kind != TK_SPAN && term->kind != TK_PNAME)) return CN_OK;
    uint64_t off = t->top;
    struct term_walk walk = {t, term};
    CN_TRY(term_pieces(&walk, work_push, t));
    *term = (struct ttl_term){.kind = TK_WORK, .begin = off, .end = t->top, .len = term->len, .tag = term->tag};
    return CN_OK;
}

/* Where a full batch cut a statement: the step that made the cut runs again from here and skips the triples already
 * sent, so a long statement is parsed once across its batches. */
struct cut {
    struct frame f;
    uint64_t pos, made, emitted, top;
};
static_assert(sizeof(struct cut) <= IO_TTL_CUT_BYTES);

static cn_status cut_at(struct ttl *t, const struct cut *cut, cn_status status)
{
    if (status == CN_PENDING) {
        memcpy(t->st->cut, cut, sizeof *cut);
        t->st->has_cut = true;
    }
    return status;
}

/* The predicate lists from level f, and every level they open, to the end of the statement's triples. */
static cn_status triples(struct ttl *t, struct frame f)
{
    const struct ttl_term rest = constant(C_REST);
    for (;;) {
        const struct cut cut = {f, t->cur.pos, t->made, t->emitted, t->top};
        skip_space(t);
        int b = peek(t);
        if (f.phase == PH_VERB) {
            if (f.kind == FK_PROPS && f.may_end && b == ']') {
                t->cur.pos++;
                CN_TRY(pop(t, &f));
                continue;
            }
            if (f.kind == FK_STMT && f.may_end && (b < 0 || b == '.' || b == '}')) return CN_OK;
            f.mark = t->top;
            CN_TRY(verb(t, &f.predicate));
            CN_TRY(pin(t, &f.predicate));
            f.phase = PH_OBJECT;
        } else if (f.phase == PH_OBJECT || f.phase == PH_ITEM) {
            if (f.phase == PH_ITEM && b == ')') {
                t->cur.pos++;
                if (f.items) {
                    struct object nil = {.term = constant(C_NIL)};
                    CN_TRY(cut_at(t, &cut, emit(t, &f.subject, &rest, &nil)));
                }
                CN_TRY(pop(t, &f));
                continue;
            }
            uint64_t mark = t->top;
            struct ttl_term predicate = f.predicate;
            if (f.phase == PH_ITEM) {
                if (f.items) {
                    struct object next = {.term = made_node(t)};
                    CN_TRY(cut_at(t, &cut, emit(t, &f.subject, &rest, &next)));
                    f.subject = next.term;
                }
                predicate = constant(C_FIRST);
                f.items = true;
            } else {
                f.phase = PH_AFTER;
            }
            struct object o;
            uint8_t inner = 0;
            if (b < 0) return fail(t, "statement not ended");
            CN_TRY(object(t, &o, &inner));
            CN_TRY(cut_at(t, &cut, emit(t, &f.subject, &predicate, &o)));
            t->top = mark;
            if (inner != 0) CN_TRY(push(t, &f, level(inner, o.term)));
        } else {
            if (b == ',') {
                t->cur.pos++;
                f.phase = PH_OBJECT;
                continue;
            }
            if (b == ';') {
                while (peek(t) == ';') {
                    t->cur.pos++;
                    skip_space(t);
                }
                t->top = f.mark;
                f.phase = PH_VERB;
                f.may_end = true;
                continue;
            }
            if (f.kind == FK_STMT) return CN_OK;
            if (b != ']') return fail(t, "']' expected");
            t->cur.pos++;
            CN_TRY(pop(t, &f));
        }
    }
}

/* ---- Directives and graphs ---- */

static cn_status names_piece(void *ctx, cn_slice piece)
{
    return io_csv_names_add(ctx, piece.ptr, (uint32_t)piece.len);
}

/* Adds a prefix (or, with name_len ENTRY_BASE, the base) whose IRI is the term. */
static cn_status table_add(struct ttl *t, uint64_t name_at, uint32_t name_len, const struct ttl_term *iri_term)
{
    if (iri_term->len > UINT32_MAX) return fail(t, "IRI of 4 GB or more");
    uint32_t head[2] = {name_len, (uint32_t)iri_term->len};
    CN_TRY(io_csv_names_add(t->reader, (const uint8_t *)head, sizeof head));
    uint32_t name = name_len == ENTRY_BASE ? 0 : name_len;
    for (uint32_t i = 0; i < name; i++) {
        uint8_t byte = (uint8_t)at(t, name_at + i);
        CN_TRY(io_csv_names_add(t->reader, &byte, 1));
    }
    uint64_t iri_off = io_csv_names_len(t->reader);
    struct term_walk walk = {t, iri_term};
    CN_TRY(term_pieces(&walk, names_piece, t->reader));
    if (name_len == ENTRY_BASE) {
        t->st->base_off = iri_off;
        t->st->base_len = iri_term->len;
        t->st->has_base = true;
    }
    return CN_OK;
}

static cn_status prefix_directive(struct ttl *t)
{
    skip_space(t);
    uint64_t colon = 0;
    if (!prefix_name(t, &colon)) return fail(t, "prefix name expected");
    uint64_t name_at = t->cur.pos;
    t->cur.pos = colon + 1;
    skip_space(t);
    if (peek(t) != '<') return fail(t, "IRI expected");
    uint64_t mark = t->top;
    struct ttl_term value;
    CN_TRY(iri_ref(t, &value));
    if (t->out == nullptr) CN_TRY(table_add(t, name_at, (uint32_t)(colon - name_at), &value));
    t->top = mark;
    return CN_OK;
}

static cn_status base_directive(struct ttl *t)
{
    skip_space(t);
    if (peek(t) != '<') return fail(t, "IRI expected");
    uint64_t mark = t->top;
    struct ttl_term value;
    CN_TRY(iri_ref(t, &value));
    if (t->out == nullptr) CN_TRY(table_add(t, 0, ENTRY_BASE, &value));
    t->top = mark;
    return CN_OK;
}

static cn_status label_piece(void *ctx, cn_slice piece)
{
    struct ttl *t = ctx;
    CN_TRY(work_write(t, t->st->graph_len, piece.ptr, piece.len));
    t->st->graph_len += piece.len;
    return CN_OK;
}

/* A TriG graph opens: its label goes to the start of the work array, before the parse of any record. */
static cn_status graph_open(struct ttl *t, const struct ttl_term *label)
{
    struct io_ttl_state *st = t->st;
    if (st->in_block) return fail(t, "a graph inside a graph");
    st->in_block = true;
    st->graph_len = 0;
    st->graph_tag = label != nullptr ? label->tag : FMT_TAG_NULL;
    if (label == nullptr) return CN_OK;
    if (label->kind == TK_CONST) return fail(t, "a collection cannot name a graph");
    struct term_walk walk = {t, label};
    return term_pieces(&walk, label_piece, t);
}

static cn_status record_end(struct ttl *t)
{
    skip_space(t);
    return peek(t) < 0 ? CN_OK : fail(t, "text after the statement");
}

static cn_status statement_end(struct ttl *t);

/* One record: SPARQL-style directives, then a directive, a statement, or the opening or end of a TriG graph. */
static cn_status record(struct ttl *t)
{
    struct io_ttl_state *st = t->st;
    if (t->out != nullptr && st->has_cut) {
        struct cut cut;
        memcpy(&cut, st->cut, sizeof cut);
        st->has_cut = false;
        t->cur.pos = cut.pos;
        t->made = cut.made;
        t->emitted = cut.emitted;
        t->top = cut.top;
        CN_TRY(triples(t, cut.f));
        return statement_end(t);
    }
    for (;;) {
        skip_space(t);
        if (peek(t) == '@') {
            if (st->in_block) return fail(t, "a directive inside a graph");
            t->cur.pos++;
            if (at_word(t, "prefix"))
                CN_TRY(prefix_directive(t));
            else if (at_word(t, "base"))
                CN_TRY(base_directive(t));
            else
                return fail(t, "unknown directive");
            skip_space(t);
            if (peek(t) != '.') return fail(t, "no '.' at the end of the directive");
            t->cur.pos++;
            return record_end(t);
        }
        uint64_t n = keyword(t, "prefix");
        bool prefix = n > 0;
        if (n == 0) n = keyword(t, "base");
        if (n == 0) break;
        if (st->in_block) return fail(t, "a directive inside a graph");
        t->cur.pos += n;
        CN_TRY(prefix ? prefix_directive(t) : base_directive(t));
    }
    int b = peek(t);
    if (b < 0) return CN_OK;
    if (b == '{' || b == '}' || (t->trig && keyword(t, "graph") > 0)) {
        if (!t->trig) return fail(t, "a graph in Turtle");
        if (b == '}') {
            if (!st->in_block) return fail(t, "'}' outside a graph");
            t->cur.pos++;
            t->closes = true;
            return record_end(t);
        }
        struct ttl_term label;
        bool named = b != '{';
        if (named) {
            t->cur.pos += 5;
            skip_space(t);
            uint8_t open = 0;
            CN_TRY(subject(t, &label, &open));
            if (open != 0) return fail(t, "a graph is named by an IRI or a blank node");
            skip_space(t);
            if (peek(t) != '{') return fail(t, "'{' expected after the graph name");
        }
        t->cur.pos++;
        CN_TRY(graph_open(t, named ? &label : nullptr));
        return record_end(t);
    }
    struct ttl_term subj;
    uint8_t open = 0;
    CN_TRY(subject(t, &subj, &open));
    CN_TRY(pin(t, &subj));
    skip_space(t);
    if (t->trig && open == 0 && peek(t) == '{') {
        t->cur.pos++;
        CN_TRY(graph_open(t, &subj));
        return record_end(t);
    }
    struct frame f = {.kind = FK_STMT, .subject = subj, .phase = PH_VERB, .may_end = open == FK_PROPS + 1};
    if (open != 0) CN_TRY(push(t, &f, level(open, subj)));
    CN_TRY(triples(t, f));
    return statement_end(t);
}

static cn_status statement_end(struct ttl *t)
{
    skip_space(t);
    if (peek(t) == '.') {
        t->cur.pos++;
    } else if (t->trig && t->st->in_block && peek(t) == '}') {
        t->cur.pos++;
        t->closes = true;
    } else {
        return fail(t, "no '.' at the end of the statement");
    }
    return record_end(t);
}

cn_status io_ttl_open(struct io_reader_state *reader)
{
    struct io_ttl_state *st = io_csv_ttl(reader);
    *st = (struct io_ttl_state){.line = 1, .graph_tag = FMT_TAG_NULL};
    const struct base_src *base = &reader->options->base_iri;
    if (base->len == 0) return CN_OK;
    uint8_t buf[512];
    for (uint64_t off = 0; off < base->len;) {
        uint32_t got = 0;
        CN_TRY(base->read_at(base, off, buf, sizeof buf, &got));
        if (got == 0) return CN_ERR_INTERNAL;
        for (uint32_t i = 0; i < got; i++) {
            if (buf[i] == ':' && off + i > 0) {
                st->base_off = UINT64_MAX;
                st->has_base = true;
                return CN_OK;
            }
            if (buf[i] == ':' || buf[i] == '/' || buf[i] == '?' || buf[i] == '#') goto invalid;
        }
        off += got;
    }
invalid:
    return base_error_set(reader->ctx->run.error, CN_ERR_ARGUMENT, 0, "base_iri is not an absolute IRI");
}

static cn_status finish(struct io_ttl_state *st, bool closes)
{
    st->skip = 0;
    st->checked = false;
    st->has_cut = false;
    if (closes) {
        st->in_block = false;
        st->graph_len = 0;
        st->graph_tag = FMT_TAG_NULL;
    }
    return CN_OK;
}

cn_status io_ttl_record(struct io_reader_state *reader, struct exec_batch *out, struct io_nt_line *line, uint64_t start,
                        uint64_t *row, const char **reason)
{
    struct io_ttl_state *st = io_csv_ttl(reader);
    struct ttl t = {.reader = reader,
                    .st = st,
                    .cur = {.line = line},
                    .start = start,
                    .top = st->graph_len,
                    .trig = reader->format == IO_FMT_TRIG};
    cn_status status = CN_OK;
    if (!st->checked) {
        status = record(&t);
        if (status == CN_OK && t.emitted == 0) return finish(st, t.closes);
        st->checked = status == CN_OK;
    }
    if (status == CN_OK) {
        t = (struct ttl){.reader = reader,
                         .st = st,
                         .cur = {.line = line},
                         .out = out,
                         .start = start,
                         .top = st->graph_len,
                         .trig = t.trig};
        status = record(&t);
        if (status == CN_PENDING) st->skip = t.emitted;
        if (status == CN_PENDING) return status;
        if (status == CN_OK) {
            st->triples += t.emitted;
            return finish(st, t.closes);
        }
    }
    if (line->status != CN_OK) return line->status;
    *reason = t.cur.reason;
    *row = st->line;
    for (uint64_t pos = 0; pos < t.cur.pos && pos < line->len; pos++) *row += io_nt_at(line, pos) == '\n' ? 1 : 0;
    finish(st, false);
    return status;
}
