/* The text of IRI and string terms, of any length: sources over tokens, terms and pieces of them, terms made from a
 * source (in the arena up to LANG_TEXT_INLINE_MAX bytes, else a temp large value), and IRIs resolved against BASE (RFC
 * 3986 5.2) piece by piece. */
#include "lower.h"

#include "bt.h"
#include "exec.h"

#include <string.h>

static cn_status lob_text_read(const struct base_src *src, uint64_t off, uint8_t *dst, uint32_t cap, uint32_t *n)
{
    const struct sparql_lob_text *text = src->ctx;
    *n = src->len - off < cap ? (uint32_t)(src->len - off) : cap;
    for (uint32_t got = 0; got < *n;) {
        uint32_t part = 0;
        CN_TRY(lob_read(text->ctx->pool, nullptr, &text->loc, text->skip + off + got, dst + got, *n - got, &part));
        if (part == 0) return CN_ERR_CORRUPT_TEMP;
        got += part;
    }
    return CN_OK;
}

struct base_src sparql_lob_src(struct sparql_lob_text *text, uint64_t skip, uint64_t len)
{
    text->skip = skip;
    return (struct base_src){.len = len, .read_at = lob_text_read, .ctx = text};
}

static cn_status arena_text_read(const struct base_src *src, uint64_t off, uint8_t *dst, uint32_t cap, uint32_t *n)
{
    const struct sparql_term_text *text = src->ctx;
    *n = src->len - off < cap ? (uint32_t)(src->len - off) : cap;
    if (*n == 0) return CN_OK;
    uint8_t *bytes = nullptr;
    CN_TRY(plan_arena_pin(text->lower->arena, text->bytes, (void **)&bytes));
    memcpy(dst, bytes + off, *n);
    plan_arena_unpin(text->lower->arena, text->bytes);
    return CN_OK;
}

cn_status sparql_term_src(struct sparql_lower *lower, const struct sparql_term *term, struct sparql_term_text *text,
                          struct base_src *out)
{
    *text = (struct sparql_term_text){.lower = lower, .bytes = term->bytes};
    if (!term->is_lob) {
        *out = (struct base_src){.len = term->len, .read_at = arena_text_read, .ctx = text};
        return CN_OK;
    }
    text->lob.ctx = lower->parse->ctx;
    CN_TRY(sparql_rec_read(lower, term->bytes, &text->lob.loc, sizeof text->lob.loc));
    *out = sparql_lob_src(&text->lob, base_leb128_size(term->len), term->len);
    return CN_OK;
}

static cn_status token_text_read(const struct base_src *src, uint64_t off, uint8_t *dst, uint32_t cap, uint32_t *n)
{
    const struct sparql_token_text *text = src->ctx;
    return lang_token_text_at(text->scanner, &text->token, off, dst, cap, n);
}

cn_status sparql_token_src(struct sparql_lower *lower, const struct sparql_item *token, struct sparql_token_text *text,
                           struct base_src *out)
{
    *text = (struct sparql_token_text){
        .scanner = lower->parse->scanner,
        .token = {.kind = token->kind, .flags = (uint16_t)token->n, .offset = token->offset, .len = token->c}};
    uint64_t len = 0;
    CN_TRY(lang_token_text(text->scanner, &text->token, nullptr, 0, &len));
    *out = (struct base_src){.len = len, .read_at = token_text_read, .ctx = text};
    return CN_OK;
}

/* Reads from the part that holds off, up to its end. */
static cn_status cat_read(const struct base_src *src, uint64_t off, uint8_t *dst, uint32_t cap, uint32_t *n)
{
    const struct sparql_cat *cat = src->ctx;
    *n = 0;
    for (uint32_t i = 0; i < cat->n; i++) {
        const struct sparql_range *part = &cat->parts[i];
        if (off >= part->len) {
            off -= part->len;
            continue;
        }
        uint32_t want = part->len - off < cap ? (uint32_t)(part->len - off) : cap;
        return part->src->read_at(part->src, part->from + off, dst, want, n);
    }
    return CN_OK;
}

struct base_src sparql_cat_src(struct sparql_cat *cat)
{
    uint64_t len = 0;
    for (uint32_t i = 0; i < cat->n; i++) len += cat->parts[i].len;
    return (struct base_src){.len = len, .read_at = cat_read, .ctx = cat};
}

/* The bytes of a prefixed name's local part, each '\' escape replaced by the byte it escapes; read in order. */
static cn_status local_read(const struct base_src *src, uint64_t off, uint8_t *dst, uint32_t cap, uint32_t *n)
{
    struct sparql_local *local = src->ctx;
    if (off < local->out) *local = (struct sparql_local){.scanner = local->scanner, .pos = local->pos, .len = local->len};
    *n = 0;
    while (*n < cap && local->raw < local->len) {
        uint8_t piece[256];
        uint32_t got = 0, i = 0;
        uint32_t want = local->len - local->raw < sizeof piece ? (uint32_t)(local->len - local->raw) : sizeof piece;
        CN_TRY(lang_scan_read(local->scanner, local->pos + local->raw, piece, want, &got));
        if (got == 0) return CN_ERR_IO;
        for (; i < got && *n < cap; i++) {
            if (!local->escaped && piece[i] == '\\') {
                local->escaped = true;
                continue;
            }
            local->escaped = false;
            if (local->out++ >= off) dst[(*n)++] = piece[i];
        }
        local->raw += i;
    }
    return CN_OK;
}

cn_status sparql_local_src(struct sparql_local *local, struct base_src *out)
{
    uint64_t escapes = 0;
    bool escaped = false;
    for (uint64_t at = 0; at < local->len;) {
        uint8_t piece[256];
        uint32_t got = 0;
        uint32_t want = local->len - at < sizeof piece ? (uint32_t)(local->len - at) : sizeof piece;
        CN_TRY(lang_scan_read(local->scanner, local->pos + at, piece, want, &got));
        if (got == 0) return CN_ERR_IO;
        for (uint32_t i = 0; i < got; i++) {
            if (!escaped && piece[i] == '\\') escapes++;
            escaped = !escaped && piece[i] == '\\';
        }
        at += got;
    }
    *out = (struct base_src){.len = local->len - escapes, .read_at = local_read, .ctx = local};
    return CN_OK;
}

static cn_status case_read(const struct base_src *src, uint64_t off, uint8_t *dst, uint32_t cap, uint32_t *n)
{
    const struct base_src *inner = src->ctx;
    CN_TRY(inner->read_at(inner, off, dst, cap, n));
    for (uint32_t i = 0; i < *n; i++)
        if (dst[i] >= 'A' && dst[i] <= 'Z') dst[i] = (uint8_t)(dst[i] + ('a' - 'A'));
    return CN_OK;
}

struct base_src sparql_case_src(const struct base_src *inner)
{
    return (struct base_src){.len = inner->len, .read_at = case_read, .ctx = (void *)inner};
}

cn_status sparql_lob_const(struct sparql_lower *lower, plan_ref held, uint64_t len, plan_ref *out)
{
    CN_TRY(sparql_expr(lower, PLAN_EXPR_CONST, 0, held, len, out));
    struct plan_expr node;
    CN_TRY(sparql_expr_read(lower, *out, &node));
    node.flags = PLAN_EXPR_CONST_LOB;
    return sparql_expr_write(lower, *out, &node);
}

cn_status sparql_text_term(struct sparql_lower *lower, uint8_t kind, uint64_t pos, const struct base_src *src,
                           plan_ref *out)
{
    struct sparql_term term = {.kind = kind, .len = src->len};
    const uint8_t tag = kind == TERM_IRI ? FMT_TAG_IRI : FMT_TAG_STRING;
    if (src->len > LANG_TEXT_INLINE_MAX) {
        if (lower->lobs == nullptr)
            return sparql_unsupported(lower, pos, "an IRI or string of this length needs a statement to hold it");
        lob_loc loc;
        CN_TRY(lang_text_lob(lower->lobs, lower->parse->ctx, tag, src, &loc));
        term.is_lob = 1;
        CN_TRY(sparql_rec_new(lower, &loc, sizeof loc, &term.bytes));
        CN_TRY(sparql_lob_const(lower, term.bytes, src->len, &term.expr));
        return sparql_rec_new(lower, &term, sizeof term, out);
    }
    const uint32_t len = (uint32_t)src->len;
    CN_TRY(plan_arena_alloc(lower->arena, len == 0 ? 1 : len, &term.bytes));
    uint8_t *bytes = nullptr;
    CN_TRY(plan_arena_pin(lower->arena, term.bytes, (void **)&bytes));
    cn_status status = CN_OK;
    for (uint32_t off = 0; status == CN_OK && off < len;) {
        uint32_t got = 0;
        status = src->read_at(src, off, bytes + off, len - off, &got);
        if (status == CN_OK && got == 0) status = CN_ERR_INTERNAL;
        off += got;
    }
    val_ref value = {.tag = tag, .u.s = {bytes, len}};
    if (status == CN_OK) status = sparql_const(lower, &value, &term.expr);
    plan_arena_unpin(lower->arena, term.bytes);
    CN_TRY(status);
    return sparql_rec_new(lower, &term, sizeof term, out);
}

cn_status sparql_text_equal(struct sparql_lower *lower, const struct sparql_term *lhs, const struct sparql_term *rhs,
                            bool *equal)
{
    *equal = lhs->len == rhs->len;
    struct sparql_term_text texts[2];
    struct base_src srcs[2];
    CN_TRY(sparql_term_src(lower, lhs, &texts[0], &srcs[0]));
    CN_TRY(sparql_term_src(lower, rhs, &texts[1], &srcs[1]));
    for (uint64_t off = 0; *equal && off < lhs->len;) {
        uint8_t left[256], right[256];
        uint32_t n = 0, m = 0;
        CN_TRY(srcs[0].read_at(&srcs[0], off, left, sizeof left, &n));
        CN_TRY(srcs[1].read_at(&srcs[1], off, right, n, &m));
        if (n == 0 || m != n) return CN_ERR_INTERNAL;
        *equal = memcmp(left, right, n) == 0;
        off += n;
    }
    return CN_OK;
}

/* A source read byte by byte through a window, for the scans of IRI resolution. */
struct window {
    const struct base_src *src;
    uint64_t at;
    uint32_t n;
    uint8_t bytes[256];
};

/* The byte at i, or -1 past the end. */
static cn_status byte_at(struct window *win, uint64_t i, int *out)
{
    *out = -1;
    if (i >= win->src->len) return CN_OK;
    if (i < win->at || i - win->at >= win->n) {
        win->at = i;
        CN_TRY(win->src->read_at(win->src, i, win->bytes, sizeof win->bytes, &win->n));
        if (win->n == 0) return CN_ERR_INTERNAL;
    }
    *out = win->bytes[i - win->at];
    return CN_OK;
}

/* The first position in [i, end) that holds one of stops, or end. */
static cn_status scan_to(struct window *win, uint64_t i, uint64_t end, const char *stops, uint64_t *out)
{
    for (int c = 0; i < end; i++) {
        CN_TRY(byte_at(win, i, &c));
        if (strchr(stops, c) != nullptr) break;
    }
    *out = i;
    return CN_OK;
}

/* The parts of a reference: scheme ends before scheme_end (0 when none), authority in [auth, path), the path up to
 * query, the query up to fragment (each the length when absent). */
struct iri_parts {
    uint64_t scheme_end, auth, path, query, fragment;
    bool has_auth;
};

static cn_status iri_split(struct window *win, struct iri_parts *parts)
{
    const uint64_t len = win->src->len;
    uint64_t i = 0;
    int c = 0, next = 0;
    *parts = (struct iri_parts){.query = len, .fragment = len};
    CN_TRY(scan_to(win, 0, len, ":/?#", &i));
    CN_TRY(byte_at(win, i, &c));
    parts->scheme_end = i > 0 && c == ':' ? i + 1 : 0;
    i = parts->auth = parts->path = parts->scheme_end;
    CN_TRY(byte_at(win, i, &c));
    CN_TRY(byte_at(win, i + 1, &next));
    if (c == '/' && next == '/') {
        parts->has_auth = true;
        parts->auth = i + 2;
        CN_TRY(scan_to(win, i + 2, len, "/?#", &i));
        parts->path = i;
    }
    CN_TRY(scan_to(win, i, len, "?#", &parts->query));
    CN_TRY(scan_to(win, parts->query, len, "#", &parts->fragment));
    CN_TRY(byte_at(win, parts->query, &c));
    if (c != '?') parts->query = parts->fragment;
    return CN_OK;
}

/* The resolved IRI as pieces of its sources, newest first while it is built. */
enum : uint8_t { FROM_REF, FROM_BASE, FROM_SLASH, FROM_MERGED, FROM_N };
struct piece {
    uint8_t from;
    uint8_t pad[7];
    uint64_t start, end;
    plan_ref link; /* the previous piece while building, the next one once in order */
};

struct resolve {
    struct sparql_lower *lower;
    struct window wins[FROM_N];
    struct sparql_cat merged;
    struct base_src merged_src;
    plan_ref top;
    uint64_t len;
};

static cn_status put(struct resolve *res, uint8_t from, uint64_t start, uint64_t end)
{
    if (start == end) return CN_OK;
    struct piece piece = {.from = from, .start = start, .end = end, .link = res->top};
    res->len += end - start;
    return sparql_rec_new(res->lower, &piece, sizeof piece, &res->top);
}

/* RFC 3986 5.2.4 over [start, end) of a source: each kept segment is a range of it, so removing the last segment
 * drops the newest piece, down to floor. */
static cn_status remove_dots(struct resolve *res, uint8_t from, uint64_t start, uint64_t end)
{
    struct window *win = &res->wins[from];
    const plan_ref floor = res->top;
    for (uint64_t at = start; at < end;) {
        const uint64_t rest = end - at;
        int c[4] = {-1, -1, -1, -1};
        for (uint32_t k = 0; k < 4 && k < rest; k++) CN_TRY(byte_at(win, at + k, &c[k]));
        const bool dot2 = c[0] == '.' && c[1] == '.', slash_dot = c[0] == '/' && c[1] == '.';
        if (rest >= 3 && dot2 && c[2] == '/') {
            at += 3;
        } else if ((rest >= 2 && c[0] == '.' && c[1] == '/') || (rest >= 3 && slash_dot && c[2] == '/')) {
            at += 2;
        } else if (rest == 2 && slash_dot) {
            CN_TRY(put(res, from, at, at + 1));
            at = end;
        } else if ((rest >= 4 && slash_dot && c[2] == '.' && c[3] == '/') || (rest == 3 && slash_dot && c[2] == '.')) {
            if (res->top != floor) {
                struct piece last;
                CN_TRY(sparql_rec_read(res->lower, res->top, &last, sizeof last));
                res->len -= last.end - last.start;
                res->top = last.link;
            }
            if (rest == 3) CN_TRY(put(res, from, at, at + 1));
            at = rest == 3 ? end : at + 3;
        } else if ((rest == 1 && c[0] == '.') || (rest == 2 && dot2)) {
            at = end;
        } else {
            uint64_t next = 0;
            CN_TRY(scan_to(win, at + 1, end, "/", &next));
            CN_TRY(put(res, from, at, next));
            at = next;
        }
    }
    return CN_OK;
}

/* RFC 3986 5.2.2: the pieces of ref resolved against base. */
static cn_status resolve_pieces(struct resolve *res)
{
    struct iri_parts ref, base;
    CN_TRY(iri_split(&res->wins[FROM_REF], &ref));
    CN_TRY(iri_split(&res->wins[FROM_BASE], &base));
    const uint64_t ref_len = res->wins[FROM_REF].src->len;
    if (ref.scheme_end != 0) {
        CN_TRY(put(res, FROM_REF, 0, ref.path));
        CN_TRY(remove_dots(res, FROM_REF, ref.path, ref.query));
        return put(res, FROM_REF, ref.query, ref_len);
    }
    CN_TRY(put(res, FROM_BASE, 0, base.scheme_end));
    int first = 0;
    CN_TRY(byte_at(&res->wins[FROM_REF], ref.path, &first));
    if (ref.has_auth) {
        CN_TRY(put(res, FROM_REF, 0, ref.path));
        CN_TRY(remove_dots(res, FROM_REF, ref.path, ref.query));
        return put(res, FROM_REF, ref.query, ref_len);
    }
    CN_TRY(put(res, FROM_BASE, base.scheme_end, base.path));
    if (ref.path == ref.query) {
        CN_TRY(put(res, FROM_BASE, base.path, base.query));
        if (ref.query == ref.fragment) CN_TRY(put(res, FROM_BASE, base.query, base.fragment));
    } else if (first == '/') {
        CN_TRY(remove_dots(res, FROM_REF, ref.path, ref.query));
    } else {
        // Merge: the base path up to its last '/', or "/" when the base has an authority and no path.
        uint64_t slash = base.path;
        for (uint64_t at = base.path; at < base.query; slash = ++at) {
            CN_TRY(scan_to(&res->wins[FROM_BASE], at, base.query, "/", &at));
            if (at == base.query) break;
        }
        struct sparql_cat *merged = &res->merged;
        if (base.has_auth && base.path == base.query)
            merged->parts[0] = (struct sparql_range){res->wins[FROM_SLASH].src, 0, 1};
        else
            merged->parts[0] = (struct sparql_range){res->wins[FROM_BASE].src, base.path, slash - base.path};
        merged->parts[1] = (struct sparql_range){res->wins[FROM_REF].src, ref.path, ref.query - ref.path};
        merged->n = 2;
        res->merged_src = sparql_cat_src(merged);
        CN_TRY(remove_dots(res, FROM_MERGED, 0, res->merged_src.len));
    }
    return put(res, FROM_REF, ref.query, ref_len);
}

/* The pieces in order, read as one source. */
struct pieces {
    struct resolve *res;
    plan_ref first, cur;
    uint64_t cur_at; /* the offset of cur's first byte */
};

static cn_status pieces_read(const struct base_src *src, uint64_t off, uint8_t *dst, uint32_t cap, uint32_t *n)
{
    struct pieces *pieces = src->ctx;
    struct piece piece;
    *n = 0;
    if (off < pieces->cur_at || pieces->cur == 0) {
        pieces->cur = pieces->first;
        pieces->cur_at = 0;
    }
    while (pieces->cur != 0) {
        CN_TRY(sparql_rec_read(pieces->res->lower, pieces->cur, &piece, sizeof piece));
        const uint64_t len = piece.end - piece.start;
        if (off < pieces->cur_at + len) {
            const struct base_src *from = pieces->res->wins[piece.from].src;
            const uint64_t skip = off - pieces->cur_at;
            const uint32_t want = len - skip < cap ? (uint32_t)(len - skip) : cap;
            return from->read_at(from, piece.start + skip, dst, want, n);
        }
        pieces->cur_at += len;
        pieces->cur = piece.link;
    }
    return CN_OK;
}

cn_status sparql_iri_resolve(struct sparql_lower *lower, uint64_t pos, const struct base_src *base,
                             const struct base_src *ref, plan_ref *out)
{
    static const cn_slice slash_bytes = {(const uint8_t *)"/", 1};
    const struct base_src slash = base_src_slice(&slash_bytes);
    struct resolve res = {.lower = lower};
    const struct base_src *srcs[FROM_N] = {ref, base, &slash, &res.merged_src};
    for (uint32_t i = 0; i < FROM_N; i++) res.wins[i].src = srcs[i];
    CN_TRY(resolve_pieces(&res));
    // In order: each piece's link becomes the next one.
    plan_ref next = 0;
    for (plan_ref at = res.top; at != 0;) {
        struct piece piece;
        CN_TRY(sparql_rec_read(lower, at, &piece, sizeof piece));
        const plan_ref prev = piece.link;
        piece.link = next;
        CN_TRY(sparql_rec_write(lower, at, &piece, sizeof piece));
        next = at;
        at = prev;
    }
    struct pieces pieces = {.res = &res, .first = next};
    const struct base_src resolved = {.len = res.len, .read_at = pieces_read, .ctx = &pieces};
    return sparql_text_term(lower, TERM_IRI, pos, &resolved, out);
}
