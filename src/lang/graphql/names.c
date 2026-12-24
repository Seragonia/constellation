/* GraphQL names and strings of any length: a name record holds its bytes inline up to the inline limit and in a temp
 * large value above it, and every read or compare goes through sources in pieces. */
#include "gql_internal.h"

#include "exec.h"
#include "fmt.h"
#include "fmt_cursor.h"
#include "val.h"

#include <string.h>

enum : uint32_t { PIECE = 256 };

struct gql_source gql_source_span(struct lang_scanner *scanner, struct gql_span span)
{
    if (span.len & GQL_SPAN_ARENA) {
        bool lob = (span.len & GQL_SPAN_LOB) != 0;
        return (struct gql_source){
            .len = span.len & ~GQL_SPAN_FLAGS, .bytes = span.offset, .is_lob = lob, .lob_in_arena = lob};
    }
    return (struct gql_source){.len = span.len, .scanner = scanner, .span = span};
}

struct gql_source gql_source_text(const char *text)
{
    return (struct gql_source){.len = strlen(text), .text = text};
}

cn_status gql_source_of(struct gql_names *names, plan_ref record, struct gql_source *out)
{
    struct plan_name name;
    CN_TRY(plan_arena_read(names->arena, record, &name, sizeof name));
    *out = (struct gql_source){.len = name.len, .bytes = name.bytes, .is_lob = name.is_lob != 0};
    if (out->is_lob) CN_TRY(plan_arena_read(names->arena, name.bytes, &out->loc, sizeof out->loc));
    return CN_OK;
}

cn_status gql_source_string(struct lang_scanner *scanner, struct gql_span token, struct gql_source *out)
{
    struct lang_token string = {.kind = LANG_TOK_STRING, .offset = token.offset, .len = token.len};
    uint64_t len = 0;
    CN_TRY(lang_token_text(scanner, &string, nullptr, 0, &len));
    *out = (struct gql_source){.len = len, .scanner = scanner, .span = token, .is_token = true};
    return CN_OK;
}

struct gql_source gql_source_join(const struct gql_source *src, const char *tail, bool lower_first)
{
    struct gql_source joined = *src;
    joined.tail = tail;
    joined.len = src->len + strlen(tail);
    joined.lower_first = lower_first;
    return joined;
}

struct gql_source gql_source_after(const char *head, const struct gql_source *src)
{
    struct gql_source joined = *src;
    joined.head = head;
    joined.len = src->len + strlen(head);
    return joined;
}

static uint8_t lower_ascii(uint8_t byte);
static cn_status read_base(struct gql_names *names, const struct gql_source *src, uint64_t off, uint8_t *dst,
                           uint32_t cap, uint32_t *n);

cn_status gql_source_read(struct gql_names *names, const struct gql_source *src, uint64_t off, uint8_t *dst,
                          uint32_t cap, uint32_t *n)
{
    uint64_t head = src->head == nullptr ? 0 : strlen(src->head), tail = src->tail == nullptr ? 0 : strlen(src->tail);
    uint64_t base = src->len - head - tail, left = src->len - off;
    uint32_t want = (uint32_t)(left < cap ? left : cap), got = 0;
    *n = 0;
    if (off < head) {
        got = (uint32_t)(head - off < want ? head - off : want);
        memcpy(dst, src->head + off, got);
    }
    if (got < want && off + got < head + base) {
        struct gql_source plain = *src;
        uint32_t part = 0;
        plain.len = base;
        CN_TRY(read_base(names, &plain, off + got - head, dst + got, want - got, &part));
        if (off + got == head && part > 0 && src->lower_first) dst[got] = lower_ascii(dst[got]);
        got += part;
    }
    if (got < want && src->tail != nullptr) memcpy(dst + got, src->tail + (off + got - head - base), want - got);
    *n = want;
    return CN_OK;
}

static cn_status read_base(struct gql_names *names, const struct gql_source *src, uint64_t off, uint8_t *dst,
                           uint32_t cap, uint32_t *n)
{
    uint64_t left = src->len - off;
    *n = (uint32_t)(left < cap ? left : cap);
    if (*n == 0) return CN_OK;
    if (src->text != nullptr) {
        memcpy(dst, src->text + off, *n);
        return CN_OK;
    }
    if (src->is_token) {
        struct lang_token string = {.kind = LANG_TOK_STRING, .offset = src->span.offset, .len = src->span.len};
        return lang_token_text_at(src->scanner, &string, off, dst, *n, n);
    }
    if (src->scanner != nullptr) {
        uint64_t whole = 0;
        return gql_span_text(src->scanner, (struct gql_span){src->span.offset + off, *n}, dst, *n, &whole);
    }
    if (src->items != nullptr) {
        uint32_t got = 0;
        for (uint32_t done = 0; done < *n; done += got) {
            CN_TRY(val_items_read(src->items, true, off + done, dst + done, *n - done, &got));
            if (got == 0) return CN_ERR_INTERNAL;
        }
        return CN_OK;
    }
    if (src->is_lob) {
        // The content starts with its LEB128 length.
        uint64_t head = base_leb128_size(src->len);
        lob_loc loc = src->loc;
        uint32_t got = 0;
        if (src->lob_in_arena) CN_TRY(plan_arena_read(names->arena, src->bytes, &loc, sizeof loc));
        for (uint32_t done = 0; done < *n; done += got) {
            cn_status status =
                lob_read(names->run->pool, nullptr, &loc, head + off + done, dst + done, *n - done, &got);
            if (status == CN_EOF || (status == CN_OK && got == 0)) return CN_ERR_CORRUPT_TEMP;
            CN_TRY(status);
        }
        return CN_OK;
    }
    void *ptr = nullptr;
    CN_TRY(plan_arena_pin(names->arena, src->bytes, &ptr));
    memcpy(dst, (const uint8_t *)ptr + off, *n);
    plan_arena_unpin(names->arena, src->bytes);
    return CN_OK;
}

/* A temp large value of the source's bytes, counted with the statement's other temp values. */
static cn_status source_to_lob(struct gql_names *names, const struct gql_source *src, uint8_t inner_tag, lob_loc *loc)
{
    if (src->is_lob && src->head == nullptr && src->tail == nullptr) {
        *loc = src->loc;
        return src->lob_in_arena ? plan_arena_read(names->arena, src->bytes, loc, sizeof *loc) : CN_OK;
    }
    struct lob_writer writer;
    struct lob_target target = {.ctx = names->run};
    uint8_t piece[PIECE];
    base_wcursor head = {piece, piece + sizeof piece};
    bool written = base_wr_leb128(&head, src->len);
    cn_status status = lob_write_begin(&writer, &target, inner_tag);
    if (status == CN_OK)
        status = written ? lob_write(&writer, (cn_slice){piece, (uint64_t)(head.p - piece)}) : CN_ERR_INTERNAL;
    for (uint64_t off = 0; status == CN_OK && off < src->len;) {
        uint32_t n = 0;
        status = gql_source_read(names, src, off, piece, sizeof piece, &n);
        if (status == CN_OK) status = lob_write(&writer, (cn_slice){piece, n});
        off += n;
    }
    if (status == CN_OK) status = lob_write_end(&writer, loc);
    if (status != CN_OK) {
        lob_write_abort(&writer);
        return status;
    }
    status = names->lobs != nullptr ? exec_lob_ref(names->lobs, loc) : CN_OK;
    if (status != CN_OK) lob_drop_temp(names->run, loc);
    return status;
}

cn_status gql_name_from(struct gql_names *names, const struct gql_source *src, uint8_t kind, plan_ref *out)
{
    struct plan_arena *arena = names->arena;
    struct plan_name name = {.len = src->len, .kind = kind};
    if (src->len > FMT_INLINE_VALUE_MAX) {
        // The record's bytes are then the arena copy of the large value's locator.
        lob_loc loc;
        CN_TRY(source_to_lob(names, src, FMT_TAG_STRING, &loc));
        name.is_lob = 1;
        CN_TRY(plan_arena_new(arena, &loc, sizeof loc, &name.bytes));
        return plan_arena_new(arena, &name, sizeof name, out);
    }
    uint8_t piece[PIECE];
    CN_TRY(plan_arena_alloc(arena, src->len == 0 ? 1 : (uint32_t)src->len, &name.bytes));
    for (uint64_t off = 0; off < src->len;) {
        uint32_t n = 0;
        void *ptr = nullptr;
        CN_TRY(gql_source_read(names, src, off, piece, sizeof piece, &n));
        CN_TRY(plan_arena_pin(arena, name.bytes, &ptr));
        memcpy((uint8_t *)ptr + off, piece, n);
        plan_arena_unpin(arena, name.bytes);
        off += n;
    }
    return plan_arena_new(arena, &name, sizeof name, out);
}

cn_status gql_name_span(struct gql_names *names, struct lang_scanner *scanner, struct gql_span span, uint8_t kind,
                        plan_ref *out)
{
    struct gql_source src = gql_source_span(scanner, span);
    return gql_name_from(names, &src, kind, out);
}

static uint8_t lower_ascii(uint8_t byte)
{
    return byte >= 'A' && byte <= 'Z' ? (uint8_t)(byte + ('a' - 'A')) : byte;
}

cn_status gql_names_match(struct gql_names *names, const struct gql_source *lhs, bool lhs_lower,
                          const struct gql_source *rhs, bool rhs_lower, const char *suffix, bool *equal)
{
    uint64_t extra = suffix == nullptr ? 0 : strlen(suffix);
    uint8_t left[PIECE], right[PIECE];
    *equal = lhs->len == rhs->len + extra;
    for (uint64_t off = 0; *equal && off < rhs->len;) {
        uint32_t n = 0, got = 0, cap = (uint32_t)(rhs->len - off < PIECE ? rhs->len - off : PIECE);
        CN_TRY(gql_source_read(names, lhs, off, left, cap, &n));
        CN_TRY(gql_source_read(names, rhs, off, right, sizeof right, &got));
        if (off == 0 && n > 0) {
            if (lhs_lower) left[0] = lower_ascii(left[0]);
            if (rhs_lower) right[0] = lower_ascii(right[0]);
        }
        *equal = n == got && memcmp(left, right, n) == 0;
        off += n;
    }
    if (*equal && extra != 0) {
        uint32_t n = 0;
        CN_TRY(gql_source_read(names, lhs, rhs->len, left, (uint32_t)extra, &n));
        *equal = n == extra && memcmp(left, suffix, extra) == 0;
    }
    return CN_OK;
}

cn_status gql_same(struct gql_names *names, const struct gql_source *lhs, const struct gql_source *rhs, bool *equal)
{
    return gql_names_match(names, lhs, false, rhs, false, nullptr, equal);
}

cn_status gql_record_is(struct gql_names *names, plan_ref record, const struct gql_source *src, bool *equal)
{
    struct gql_source own;
    CN_TRY(gql_source_of(names, record, &own));
    return gql_same(names, &own, src, equal);
}

cn_status gql_names_equal(struct gql_names *names, plan_ref lhs, plan_ref rhs, bool *equal)
{
    struct gql_source left, right;
    CN_TRY(gql_source_of(names, lhs, &left));
    CN_TRY(gql_source_of(names, rhs, &right));
    return gql_same(names, &left, &right, equal);
}

cn_status gql_source_is_name(struct gql_names *names, const struct gql_source *src, bool lower_first, bool *valid)
{
    uint8_t piece[PIECE];
    *valid = src->len != 0;
    for (uint64_t off = 0; *valid && off < src->len;) {
        uint32_t n = 0;
        CN_TRY(gql_source_read(names, src, off, piece, sizeof piece, &n));
        if (off == 0 && lower_first) piece[0] = lower_ascii(piece[0]);
        for (uint32_t i = 0; i < n && *valid; i++) {
            uint8_t byte = piece[i];
            bool letter = byte == '_' || (byte >= 'A' && byte <= 'Z') || (byte >= 'a' && byte <= 'z');
            *valid = letter || (off + i != 0 && byte >= '0' && byte <= '9');
        }
        off += n;
    }
    return CN_OK;
}

struct encode_sink {
    struct val_sink sink;
    uint8_t bytes[FMT_INLINE_VALUE_MAX + 16];
    uint32_t len;
};

static cn_status encode_write(struct val_sink *sink, const uint8_t *bytes, uint32_t n)
{
    struct encode_sink *out = (struct encode_sink *)sink;
    if (n > sizeof out->bytes - out->len) return CN_ERR_UNSUPPORTED;
    memcpy(out->bytes + out->len, bytes, n);
    out->len += n;
    return CN_OK;
}

static cn_status const_bytes(struct plan_arena *arena, const uint8_t *bytes, uint32_t len, uint8_t tag, plan_ref *out)
{
    plan_ref data = 0;
    CN_TRY(plan_arena_alloc(arena, len, &data));
    CN_TRY(plan_arena_write(arena, data, bytes, len));
    struct plan_expr expr = {.kind = PLAN_EXPR_CONST, .type = {.tags = 1u << tag}, .arg = data, .aux = len};
    return plan_arena_new(arena, &expr, sizeof expr, out);
}

cn_status gql_const_expr(struct plan_arena *arena, const val_ref *value, plan_ref *out)
{
    struct encode_sink sink = {.sink = {encode_write}};
    CN_TRY(val_encode(value, &sink.sink));
    return const_bytes(arena, sink.bytes, sink.len, value->tag, out);
}

cn_status gql_string_const(struct gql_names *names, const struct gql_source *src, plan_ref *out)
{
    if (src->len <= LANG_TEXT_INLINE_MAX) {
        uint8_t text[LANG_TEXT_INLINE_MAX];
        uint32_t n = 0;
        CN_TRY(gql_source_read(names, src, 0, text, sizeof text, &n));
        val_ref string = {.tag = FMT_TAG_STRING, .u.s = {text, n}};
        return gql_const_expr(names->arena, &string, out);
    }
    // A large constant: arg is the arena copy of a temp large value's locator.
    lob_loc loc;
    plan_ref loc_ref = 0;
    CN_TRY(source_to_lob(names, src, FMT_TAG_STRING, &loc));
    CN_TRY(plan_arena_new(names->arena, &loc, sizeof loc, &loc_ref));
    struct plan_expr expr = {.kind = PLAN_EXPR_CONST,
                             .flags = PLAN_EXPR_CONST_LOB,
                             .type = {.tags = 1u << FMT_TAG_STRING},
                             .arg = loc_ref,
                             .aux = src->len};
    return plan_arena_new(names->arena, &expr, sizeof expr, out);
}

/* The first bytes of a source for a message, with "..." when it is cut. */
static cn_status source_text(struct gql_names *names, const struct gql_source *src, char *out, size_t cap)
{
    uint32_t n = 0;
    CN_TRY(gql_source_read(names, src, 0, (uint8_t *)out, (uint32_t)(cap - 4), &n));
    if (n < src->len) {
        memcpy(out + n, "...", 3);
        n += 3;
    }
    out[n] = 0;
    return CN_OK;
}

cn_status gql_message(struct gql_names *names, char *out, size_t cap, const char *format,
                      const struct gql_source *first, const struct gql_source *second)
{
    const struct gql_source *sources[2] = {first, second};
    size_t used = 0;
    uint32_t next = 0;
    for (const char *at = format; *at != 0 && used + 1 < cap; at++) {
        if (at[0] == '%' && at[1] == 's' && next < 2) {
            char text[104] = {0};
            if (sources[next] != nullptr) CN_TRY(source_text(names, sources[next], text, sizeof text));
            next++;
            size_t len = strlen(text);
            len = len < cap - 1 - used ? len : cap - 1 - used;
            memcpy(out + used, text, len);
            used += len;
            at++;
            continue;
        }
        out[used++] = *at;
    }
    out[used] = 0;
    return CN_OK;
}

cn_status gql_fail(struct gql_names *names, cn_status code, uint8_t diag, uint64_t pos, const char *format,
                   const struct gql_source *first, const struct gql_source *second)
{
    char message[480];
    CN_TRY(gql_message(names, message, sizeof message, format, first, second));
    return gql_error(names->run, code, diag, pos, message);
}
