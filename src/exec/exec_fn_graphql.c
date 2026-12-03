#include "exec_internal.h"

/* GraphQL's paging calls. A cursor is the base64 of a list of an item's sort key values, the element id last, as the
 * list's body (count, byte length, items); graphql_after keeps the rows that sort strictly after it, by the keys the
 * Sort operator builds, so the two never disagree. */

enum : uint32_t {
    GQ = 1u << 6, /* CN_LANG_GRAPHQL */
    WINDOW = 192, /* a multiple of 3 and of 4 */
};

static const char alphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

/* Base64 of bytes in pieces, into a string result. */
struct b64_out {
    struct fn_out *out;
    uint8_t pending[3];
    uint32_t n_pending;
};

static cn_status b64_group(struct b64_out *b64, const uint8_t *group, uint32_t n)
{
    uint32_t bits = (uint32_t)group[0] << 16 | (n > 1 ? (uint32_t)group[1] << 8 : 0) | (n > 2 ? group[2] : 0);
    uint8_t text[4];
    for (uint32_t i = 0; i < 4; i++) text[i] = i <= n ? (uint8_t)alphabet[bits >> (18 - 6 * i) & 63] : '=';
    return fn_out_add(b64->out, text, sizeof text);
}

static cn_status b64_add(struct b64_out *b64, const uint8_t *bytes, uint64_t n)
{
    for (uint64_t i = 0; i < n; i++) {
        b64->pending[b64->n_pending++] = bytes[i];
        if (b64->n_pending == 3) {
            CN_TRY(b64_group(b64, b64->pending, 3));
            b64->n_pending = 0;
        }
    }
    return CN_OK;
}

static cn_status b64_finish(struct b64_out *b64)
{
    return b64->n_pending == 0 ? CN_OK : b64_group(b64, b64->pending, b64->n_pending);
}

/* The bytes of a list's body after its tag, inline or in its temp large value. */
static cn_status body_encode(struct exec_ctx *ctx, const val_ref *list, struct b64_out *b64)
{
    if (list->tag != FMT_TAG_LOB_REF) return b64_add(b64, list->u.s.ptr, list->u.s.len);
    const lob_loc *loc = (const lob_loc *)(const void *)list->u.raw;
    uint8_t window[WINDOW];
    for (uint64_t off = 0; off < loc->lob.len;) {
        uint32_t got = 0;
        CN_TRY(lob_read(ctx->run.pool, nullptr, loc, off, window, sizeof window, &got));
        if (got == 0) return CN_ERR_CORRUPT_TEMP;
        CN_TRY(b64_add(b64, window, got));
        off += got;
    }
    return CN_OK;
}

static cn_status fn_graphql_cursor(struct exec_ctx *ctx, const val_ref *args, uint32_t n, val_ref *out)
{
    struct fn_out list, text;
    val_ref built = {.tag = FMT_TAG_NULL};
    fn_out_init(&list, ctx, FMT_TAG_LIST);
    cn_status status = CN_OK;
    for (uint32_t i = 0; i < n && status == CN_OK; i++) status = fn_out_item(&list, &args[i]);
    if (status != CN_OK) {
        fn_out_close(&list);
        return status;
    }
    CN_TRY(fn_out_end(&list, &built));
    fn_out_init(&text, ctx, FMT_TAG_STRING);
    struct b64_out b64 = {.out = &text};
    status = body_encode(ctx, &built, &b64);
    if (status == CN_OK) status = b64_finish(&b64);
    if (built.tag == FMT_TAG_LOB_REF) exec_lob_unref(ctx->lobs, (const lob_loc *)(const void *)built.u.raw);
    if (status == CN_OK) return fn_out_end(&text, out);
    fn_out_close(&text);
    return status;
}

/* Decoded cursor bytes: the count and byte length lead, then the items go into a list result. */
struct cursor_in {
    struct fn_out *list;
    uint64_t heads[2], body;
    uint32_t n_heads, shift;
};

static cn_status cursor_byte(struct cursor_in *cursor, uint8_t byte)
{
    if (cursor->n_heads == 2) {
        cursor->body++;
        return fn_out_add(cursor->list, &byte, 1);
    }
    if (cursor->shift > 63) return CN_ERR_ARGUMENT;
    cursor->heads[cursor->n_heads] |= (uint64_t)(byte & 0x7F) << cursor->shift;
    cursor->shift += 7;
    if (byte & 0x80) return CN_OK;
    cursor->n_heads++;
    cursor->shift = 0;
    return CN_OK;
}

static int b64_value(uint8_t chr)
{
    const char *found = chr == 0 ? nullptr : strchr(alphabet, chr);
    return found == nullptr ? -1 : (int)(found - alphabet);
}

/* The cursor text decoded into a list; CN_ERR_ARGUMENT for text no cursor call writes. */
static cn_status cursor_decode(struct exec_ctx *ctx, const struct fn_text *text, val_ref *list)
{
    struct fn_out out;
    struct cursor_in cursor = {.list = &out};
    uint8_t window[WINDOW];
    cn_status status = text->len % 4 == 0 ? CN_OK : CN_ERR_ARGUMENT;
    fn_out_init(&out, ctx, FMT_TAG_LIST);
    for (uint64_t off = 0; status == CN_OK && off < text->len; off += sizeof window) {
        uint32_t take = text->len - off < sizeof window ? (uint32_t)(text->len - off) : (uint32_t)sizeof window;
        status = fn_text_at(text, off, window, take);
        for (uint32_t pos = 0; status == CN_OK && pos < take; pos += 4) {
            bool last = off + pos + 4 == text->len;
            uint32_t pads = last ? (window[pos + 3] == '=') + (window[pos + 2] == '=') : 0;
            uint32_t bits = 0;
            for (uint32_t i = 0; i < 4 && status == CN_OK; i++) {
                int digit = i >= 4 - pads ? 0 : b64_value(window[pos + i]);
                if (digit < 0) status = CN_ERR_ARGUMENT;
                bits = bits << 6 | (uint32_t)(digit < 0 ? 0 : digit);
            }
            for (uint32_t i = 0; i < 3 - pads && status == CN_OK; i++)
                status = cursor_byte(&cursor, (uint8_t)(bits >> (16 - 8 * i)));
        }
    }
    if (status == CN_OK && (cursor.n_heads < 2 || cursor.heads[1] != cursor.body)) status = CN_ERR_ARGUMENT;
    out.count = cursor.heads[0];
    if (status == CN_OK) return fn_out_end(&out, list);
    fn_out_close(&out);
    return status;
}

/* A sort key into a fixed buffer; past it the key is longer than any sorter takes. */
struct key_buf {
    struct val_sink base;
    uint8_t *bytes;
    uint32_t len, cap;
};

static cn_status key_buf_write(struct val_sink *sink, const uint8_t *bytes, uint32_t n)
{
    struct key_buf *key = (struct key_buf *)(void *)sink;
    if (n > key->cap - key->len) return CN_ERR_UNSUPPORTED;
    memcpy(key->bytes + key->len, bytes, n);
    key->len += n;
    return CN_OK;
}

/* The order of left against right as the Sort operator would put them under mode, descending included. */
static cn_status key_order(struct exec_ctx *ctx, uint8_t *room, uint8_t mode, const val_ref *left, const val_ref *right,
                           bool descending, int *ord)
{
    struct key_buf keys[2] = {{{key_buf_write}, room, 0, EXEC_KEY_WINDOW},
                              {{key_buf_write}, room + EXEC_KEY_WINDOW, 0, EXEC_KEY_WINDOW}};
    cn_status status = val_key(left, mode, ctx->run.pool, &keys[0].base);
    if (status == CN_OK) status = val_key(right, mode, ctx->run.pool, &keys[1].base);
    if (status == CN_ERR_UNSUPPORTED)
        return base_error_set(ctx->run.error, CN_ERR_UNSUPPORTED, 0, "sort key longer than 32,000 bytes");
    CN_TRY(status);
    uint32_t common = keys[0].len < keys[1].len ? keys[0].len : keys[1].len;
    *ord = common > 0 ? memcmp(keys[0].bytes, keys[1].bytes, common) : 0;
    if (*ord == 0) *ord = keys[0].len < keys[1].len ? -1 : keys[0].len > keys[1].len;
    if (descending) *ord = -*ord;
    return CN_OK;
}

static_assert(2 * EXEC_KEY_WINDOW <= MEM_SLAB_BYTES);

/* graphql_after(cursor, key, descending, ...): whether the row's keys sort strictly after the cursor's. */
static cn_status fn_graphql_after(struct exec_ctx *ctx, const val_ref *args, uint32_t n, val_ref *out)
{
    struct fn_text text;
    val_ref cursor;
    if (fn_is_null(&args[0])) {
        *out = (val_ref){.tag = FMT_TAG_NULL};
        return CN_OK;
    }
    if (fn_tag(&args[0]) != FMT_TAG_STRING || n % 2 == 0) return fn_type_error(ctx);
    CN_TRY(fn_text_open(&text, ctx, &args[0]));
    cn_status status = cursor_decode(ctx, &text, &cursor);
    if (status == CN_ERR_ARGUMENT) return fn_value_error(ctx);
    CN_TRY(status);
    struct plan_sem sem;
    struct fn_iter iter = {0};
    val_ref key, item;
    mem_slab room = {0};
    int ord = 0;
    status = plan_sem_get(ctx->arena, &sem);
    if (status == CN_OK) status = mem_slab_get(ctx->run.runtime, ctx->run.account, &room);
    bool have_room = status == CN_OK;
    if (status == CN_OK) status = fn_iter_open(&iter, ctx, &cursor);
    if (status == CN_OK && iter.count != (n - 1) / 2) status = fn_value_error(ctx);
    for (uint32_t i = 1; status == CN_OK && ord == 0 && i < n; i += 2) {
        item.tag = FMT_TAG_NULL;
        status = fn_iter_next(&iter, &key, &item);
        if (status == CN_ERR_INTERNAL || status == CN_ERR_CORRUPT_TEMP || status == CN_EOF)
            status = fn_value_error(ctx); /* items no cursor call writes */
        if (status == CN_OK)
            status = key_order(ctx, room.ptr, sem.cmp_mode != 0 ? sem.cmp_mode : VAL_CMP_CYPHER, &args[i], &item,
                               args[i + 1].tag == FMT_TAG_TRUE, &ord);
        if (item.tag == FMT_TAG_LOB_REF) /* a long item read out of a large cursor */
            exec_lob_unref(ctx->lobs, (const lob_loc *)(const void *)item.u.raw);
    }
    if (have_room) {
        fn_iter_close(&iter);
        mem_slab_put(ctx->run.runtime, ctx->run.account, room);
    }
    if (cursor.tag == FMT_TAG_LOB_REF) exec_lob_unref(ctx->lobs, (const lob_loc *)(const void *)cursor.u.raw);
    *out = (val_ref){.tag = ord > 0 ? FMT_TAG_TRUE : FMT_TAG_FALSE};
    return status;
}

#define ROW(fname, fn, low, high, result)                                                                              \
    {.name = (fname),                                                                                                  \
     .impl = (const void *)(uintptr_t)(fn), /* NOLINT(performance-no-int-to-ptr): a function pointer by contract */    \
     .name_len = sizeof(fname) - 1,                                                                                    \
     .langs = GQ,                                                                                                      \
     .arg_types = {PLAN_TYPE_ANY_TAGS},                                                                                \
     .result_types = (result),                                                                                         \
     .argc_min = (low),                                                                                                \
     .argc_max = (high),                                                                                               \
     .kind = FUNC_SCALAR,                                                                                              \
     .error_rule = FUNC_ERR_ON_ARGUMENT,                                                                               \
     .flags = FUNC_DETERMINISTIC | FUNC_FOLDABLE}

static const struct func_entry rows[] = {
    ROW("graphql_cursor", fn_graphql_cursor, 1, UINT16_MAX, 1u << FMT_TAG_STRING),
    ROW("graphql_after", fn_graphql_after, 3, UINT16_MAX,
        1u << FMT_TAG_TRUE | 1u << FMT_TAG_FALSE | 1u << FMT_TAG_NULL),
};

const struct func_entry *exec_fn_graphql_rows(uint32_t *n)
{
    *n = sizeof rows / sizeof rows[0];
    return rows;
}
