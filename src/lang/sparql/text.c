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

/* The resolved IRI as pieces of its sources (base_iri_resolve), in records linked newest first while it is built. */
struct piece {
    struct base_iri_piece at;
    plan_ref link; /* the previous piece while building, the next one once in order */
};

struct resolve {
    struct sparql_lower *lower;
    const struct base_src *srcs[3];
    plan_ref top;
};

static cn_status piece_push(void *ctx, const struct base_iri_piece *at)
{
    struct resolve *res = ctx;
    const struct piece piece = {.at = *at, .link = res->top};
    return sparql_rec_new(res->lower, &piece, sizeof piece, &res->top);
}

static cn_status piece_pop(void *ctx, struct base_iri_piece *at)
{
    struct resolve *res = ctx;
    struct piece piece;
    if (res->top == 0) return CN_ERR_INTERNAL;
    CN_TRY(sparql_rec_read(res->lower, res->top, &piece, sizeof piece));
    res->top = piece.link;
    *at = piece.at;
    return CN_OK;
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
        const uint64_t len = piece.at.end - piece.at.start;
        if (off < pieces->cur_at + len) {
            const struct base_src *from = pieces->res->srcs[piece.at.from];
            const uint64_t skip = off - pieces->cur_at;
            const uint32_t want = len - skip < cap ? (uint32_t)(len - skip) : cap;
            return from->read_at(from, piece.at.start + skip, dst, want, n);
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
    struct resolve res = {.lower = lower,
                          .srcs = {[BASE_IRI_REF] = ref, [BASE_IRI_BASE] = base, [BASE_IRI_SLASH] = &slash}};
    const struct base_iri_stack stack = {piece_push, piece_pop, &res};
    uint64_t len = 0;
    CN_TRY(base_iri_resolve(ref, base, &stack, &len));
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
    const struct base_src resolved = {.len = len, .read_at = pieces_read, .ctx = &pieces};
    return sparql_text_term(lower, TERM_IRI, pos, &resolved, out);
}
