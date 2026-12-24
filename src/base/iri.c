/* RFC 3986 5.2 reference resolution. The result is ranges of its sources, so nothing is copied and no length is
 * capped. */
#include "base.h"

/* A source read byte by byte through a window. */
struct window {
    const struct base_src *src;
    uint64_t at;
    uint32_t n;
    uint8_t bytes[256];
};

/* The byte at i (or -1 past the end). */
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

/* The first position in [i, end) holding one of stops, or end. */
static cn_status scan_to(struct window *win, uint64_t i, uint64_t end, const char *stops, uint64_t *out)
{
    for (int c = 0; i < end; i++) {
        CN_TRY(byte_at(win, i, &c));
        if (c > 0 && strchr(stops, c) != nullptr) break;
    }
    *out = i;
    return CN_OK;
}

/* scheme ends before scheme_end (0 when none), the authority before path, the path up to query, the query up to
 * fragment (each the length when absent). */
struct iri_parts {
    uint64_t scheme_end, path, query, fragment;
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
    i = parts->path = parts->scheme_end;
    CN_TRY(byte_at(win, i, &c));
    CN_TRY(byte_at(win, i + 1, &next));
    if (c == '/' && next == '/') {
        parts->has_auth = true;
        CN_TRY(scan_to(win, i + 2, len, "/?#", &i));
        parts->path = i;
    }
    CN_TRY(scan_to(win, i, len, "?#", &parts->query));
    CN_TRY(scan_to(win, parts->query, len, "#", &parts->fragment));
    CN_TRY(byte_at(win, parts->query, &c));
    if (c != '?') parts->query = parts->fragment;
    return CN_OK;
}

/* The path that remove_dot_segments reads: one range, or the two of a merge (5.2.3), seen as one run of bytes. */
struct path_part {
    uint8_t from;
    uint64_t start, len;
};

struct resolve {
    struct window wins[3];
    const struct base_iri_stack *stack;
    struct path_part parts[2];
    uint32_t n_parts;
    uint64_t depth; /* pieces pushed */
    uint64_t len;
};

static cn_status put(struct resolve *res, uint8_t from, uint64_t start, uint64_t end, bool segment)
{
    if (start == end) return CN_OK;
    struct base_iri_piece piece = {.start = start, .end = end, .from = from, .segment = segment};
    CN_TRY(res->stack->push(res->stack->ctx, &piece));
    res->depth++;
    res->len += end - start;
    return CN_OK;
}

static cn_status path_byte(struct resolve *res, uint64_t at, int *out)
{
    for (uint32_t i = 0; i < res->n_parts; i++) {
        const struct path_part *part = &res->parts[i];
        if (at < part->len) return byte_at(&res->wins[part->from], part->start + at, out);
        at -= part->len;
    }
    *out = -1;
    return CN_OK;
}

/* Puts path bytes [start, end) as pieces of their parts, the first marked as a segment's. */
static cn_status put_path(struct resolve *res, uint64_t start, uint64_t end)
{
    bool segment = true;
    uint64_t base = 0;
    for (uint32_t i = 0; i < res->n_parts && start < end; i++) {
        const struct path_part *part = &res->parts[i];
        if (start < base + part->len) {
            uint64_t upto = end < base + part->len ? end : base + part->len;
            CN_TRY(put(res, part->from, part->start + start - base, part->start + upto - base, segment));
            segment = false;
            start = upto;
        }
        base += part->len;
    }
    return CN_OK;
}

/* Drops the newest segment's pieces, down to floor. */
static cn_status drop_segment(struct resolve *res, uint64_t floor)
{
    while (res->depth > floor) {
        struct base_iri_piece piece;
        CN_TRY(res->stack->pop(res->stack->ctx, &piece));
        res->depth--;
        res->len -= piece.end - piece.start;
        if (piece.segment) break;
    }
    return CN_OK;
}

/* 5.2.4 over the path parts: each kept segment is pushed as it comes, so removing the last one pops it. */
static cn_status remove_dots(struct resolve *res)
{
    const uint64_t floor = res->depth;
    uint64_t end = 0;
    for (uint32_t i = 0; i < res->n_parts; i++) end += res->parts[i].len;
    for (uint64_t at = 0; at < end;) {
        const uint64_t rest = end - at;
        int c[4] = {-1, -1, -1, -1};
        for (uint32_t k = 0; k < 4 && k < rest; k++) CN_TRY(path_byte(res, at + k, &c[k]));
        const bool dot2 = c[0] == '.' && c[1] == '.', slash_dot = c[0] == '/' && c[1] == '.';
        if (rest >= 3 && dot2 && c[2] == '/') {
            at += 3;
        } else if ((rest >= 2 && c[0] == '.' && c[1] == '/') || (rest >= 3 && slash_dot && c[2] == '/')) {
            at += 2;
        } else if (rest == 2 && slash_dot) {
            CN_TRY(put_path(res, at, at + 1));
            at = end;
        } else if ((rest >= 4 && slash_dot && c[2] == '.' && c[3] == '/') || (rest == 3 && slash_dot && c[2] == '.')) {
            CN_TRY(drop_segment(res, floor));
            if (rest == 3) CN_TRY(put_path(res, at, at + 1));
            at = rest == 3 ? end : at + 3;
        } else if ((rest == 1 && c[0] == '.') || (rest == 2 && dot2)) {
            at = end;
        } else {
            uint64_t next = at + 1;
            for (int b = 0; next < end; next++) {
                CN_TRY(path_byte(res, next, &b));
                if (b == '/') break;
            }
            CN_TRY(put_path(res, at, next));
            at = next;
        }
    }
    return CN_OK;
}

static cn_status own_path(struct resolve *res, uint64_t start, uint64_t end)
{
    res->parts[0] = (struct path_part){BASE_IRI_REF, start, end - start};
    res->n_parts = 1;
    return remove_dots(res);
}

cn_status base_iri_absolute(const struct base_src *ref, bool *absolute)
{
    struct window win = {.src = ref};
    struct iri_parts parts;
    CN_TRY(iri_split(&win, &parts));
    *absolute = parts.scheme_end != 0;
    return CN_OK;
}

cn_status base_iri_resolve(const struct base_src *ref, const struct base_src *base, const struct base_iri_stack *stack,
                           uint64_t *len)
{
    static const uint8_t slash_byte[] = "/";
    const cn_slice slash_bytes = {slash_byte, 1};
    const struct base_src slash = base_src_slice(&slash_bytes);
    struct resolve res = {.stack = stack};
    res.wins[BASE_IRI_REF].src = ref;
    res.wins[BASE_IRI_BASE].src = base;
    res.wins[BASE_IRI_SLASH].src = &slash;
    struct iri_parts rp, bp;
    CN_TRY(iri_split(&res.wins[BASE_IRI_REF], &rp));
    const uint64_t ref_len = ref->len;
    if (rp.scheme_end != 0 || rp.has_auth) {
        if (rp.scheme_end == 0) {
            CN_TRY(iri_split(&res.wins[BASE_IRI_BASE], &bp));
            CN_TRY(put(&res, BASE_IRI_BASE, 0, bp.scheme_end, false));
        }
        CN_TRY(put(&res, BASE_IRI_REF, 0, rp.path, false));
        CN_TRY(own_path(&res, rp.path, rp.query));
    } else {
        CN_TRY(iri_split(&res.wins[BASE_IRI_BASE], &bp));
        CN_TRY(put(&res, BASE_IRI_BASE, 0, bp.path, false));
        int first = 0;
        CN_TRY(byte_at(&res.wins[BASE_IRI_REF], rp.path, &first));
        if (rp.path == rp.query) {
            CN_TRY(put(&res, BASE_IRI_BASE, bp.path, bp.query, false));
            if (rp.query == rp.fragment) CN_TRY(put(&res, BASE_IRI_BASE, bp.query, bp.fragment, false));
        } else if (first == '/') {
            CN_TRY(own_path(&res, rp.path, rp.query));
        } else {
            // Merge: the base path up to its last '/', or "/" when the base has an authority and no path.
            uint64_t slash_end = bp.path;
            for (uint64_t at = bp.path; at < bp.query; slash_end = ++at) {
                CN_TRY(scan_to(&res.wins[BASE_IRI_BASE], at, bp.query, "/", &at));
                if (at == bp.query) break;
            }
            if (bp.has_auth && bp.path == bp.query)
                res.parts[0] = (struct path_part){BASE_IRI_SLASH, 0, 1};
            else
                res.parts[0] = (struct path_part){BASE_IRI_BASE, bp.path, slash_end - bp.path};
            res.parts[1] = (struct path_part){BASE_IRI_REF, rp.path, rp.query - rp.path};
            res.n_parts = 2;
            CN_TRY(remove_dots(&res));
        }
    }
    CN_TRY(put(&res, BASE_IRI_REF, rp.query, ref_len, false));
    *len = res.len;
    return CN_OK;
}
