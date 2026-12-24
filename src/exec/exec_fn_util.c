#include "exec_internal.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>

/* The shared parts of the builtin library: result values that grow past an inline value, item walks over inline and
 * large lists and maps, and the argument checks that every function makes. */

enum : uint32_t {
    /* Content longer than this goes to a val_builder: the head of an inline list or map (tag, count, byte length) takes
     * at most 5 bytes. */
    INLINE_ROOM = FMT_INLINE_VALUE_MAX - 5,
};

cn_status fn_type_error(struct exec_ctx *ctx)
{
    return exec_error(ctx, CN_ERR_TYPE, EXEC_DETAIL_ARG_TYPE, nullptr, 0);
}

cn_status fn_value_error(struct exec_ctx *ctx)
{
    return exec_error(ctx, CN_ERR_ARGUMENT, EXEC_DETAIL_ARG_VALUE, nullptr, 0);
}

bool fn_is_null(const val_ref *value)
{
    return value->tag == FMT_TAG_NULL || value->tag == FMT_TAG_UNBOUND;
}

uint8_t fn_tag(const val_ref *value)
{
    if (value->tag != FMT_TAG_LOB_REF) return value->tag;
    return ((const lob_loc *)(const void *)value->u.raw)->lob.inner_tag;
}

void fn_out_init(struct fn_out *out, struct exec_ctx *ctx, uint8_t tag)
{
    out->ctx = ctx;
    out->count = 0;
    out->len = 0;
    out->tag = tag;
    out->large = false;
    out->raw = out->refused = false;
    out->builder = (struct val_builder){0};
    out->lob = (struct lob_writer){0};
}

/* Values whose whole body is copied, including its type-specific head. */
static bool raw_body(uint8_t tag)
{
    return tag == FMT_TAG_PATH || tag == FMT_TAG_VECTOR || tag == FMT_TAG_RDF_LITERAL || tag == FMT_TAG_DECIMAL;
}

static cn_status out_done(struct fn_out *out, cn_status status)
{
    out->refused = out->refused || status == CN_ERR_NO_FRAME;
    return status;
}

static cn_status out_add(struct fn_out *out, const uint8_t *bytes, uint64_t n)
{
    if (out->refused) return CN_ERR_MEMORY_LIMIT;
    if (!out->large && n <= INLINE_ROOM - out->len) {
        if (n > 0) memcpy(out->buf + out->len, bytes, (size_t)n);
        out->len += (uint32_t)n;
        return CN_OK;
    }
    // A large value may be of any size (a range, a string doubled in a loop), so its build ends when the statement is
    // cancelled.
    const struct run_ctx *run = &out->ctx->run;
    if (run->cancel != nullptr && atomic_load(run->cancel) != 0) return CN_ERR_CANCELLED;
    bool path = raw_body(out->tag);
    if (!out->large) {
        out->large = true;
        if (path) {
            CN_TRY(lob_write_begin(&out->lob, &(struct lob_target){.ctx = &out->ctx->run}, out->tag));
            CN_TRY(lob_write(&out->lob, (cn_slice){out->buf, out->len}));
        } else {
            // val_builder does not accept a set. The body of a set is that of a list, so it is built as a list and
            // retagged at the end.
            uint8_t tag = out->tag == FMT_TAG_SET ? FMT_TAG_LIST : out->tag;
            CN_TRY(val_builder_init(&out->builder, &out->ctx->run, tag));
            CN_TRY(val_builder_append(&out->builder, (cn_slice){out->buf, out->len}));
        }
    }
    return path ? lob_write(&out->lob, (cn_slice){bytes, n}) : val_builder_append(&out->builder, (cn_slice){bytes, n});
}

cn_status fn_out_add(struct fn_out *out, const uint8_t *bytes, uint64_t n)
{
    out->raw = true;
    return out_done(out, out_add(out, bytes, n));
}

static cn_status out_sink_write(struct val_sink *sink, const uint8_t *bytes, uint32_t n)
{
    return out_add(*(struct fn_out **)(void *)(sink + 1), bytes, n);
}

/* The encoding of a large value is its tag, followed by the bytes of the temp or database large value. */
static cn_status lob_copy(struct fn_out *out, const val_ref *value)
{
    const lob_loc *loc = (const lob_loc *)(const void *)value->u.raw;
    uint8_t window[2048];
    CN_TRY(out_add(out, &loc->lob.inner_tag, 1));
    for (uint64_t off = 0; off < loc->lob.len;) {
        uint32_t got = 0;
        CN_TRY(lob_read(out->ctx->run.pool, nullptr, loc, off, window, sizeof window, &got));
        if (got == 0) return CN_ERR_CORRUPT_TEMP;
        CN_TRY(out_add(out, window, got));
        off += got;
    }
    return CN_OK;
}

cn_status fn_out_item(struct fn_out *out, const val_ref *value)
{
    out->count++;
    if (value->tag == FMT_TAG_LOB_REF) return out_done(out, lob_copy(out, value));
    struct {
        struct val_sink sink;
        struct fn_out *out;
    } sink = {{out_sink_write}, out};
    val_ref item = *value;
    if (item.tag == FMT_TAG_UNBOUND) item.tag = FMT_TAG_NULL;
    return out_done(out, val_encode(&item, &sink.sink));
}

static cn_status count_write(struct val_sink *sink, const uint8_t *, uint32_t n)
{
    *(uint64_t *)(void *)(sink + 1) += n;
    return CN_OK;
}

/* The length of the encoding that fn_out_item writes for value. */
static cn_status item_size(const val_ref *value, uint64_t *size)
{
    if (value->tag == FMT_TAG_LOB_REF) {
        *size = 1 + ((const lob_loc *)(const void *)value->u.raw)->lob.len;
        return CN_OK;
    }
    struct {
        struct val_sink sink;
        uint64_t n;
    } sink = {{count_write}, 0};
    val_ref item = *value;
    if (item.tag == FMT_TAG_UNBOUND) item.tag = FMT_TAG_NULL;
    CN_TRY(val_encode(&item, &sink.sink));
    *size = sink.n;
    return CN_OK;
}

static cn_status list_head(struct fn_out *out, uint64_t count, uint64_t len)
{
    uint8_t head[24];
    base_wcursor cur = {head, head + sizeof head};
    if (!fmt_value_head_encode(&(struct fmt_value_head){.count = count, .byte_len = len, .tag = FMT_TAG_LIST}, &cur))
        return CN_ERR_INTERNAL;
    return out_done(out, out_add(out, head, (uint64_t)(cur.p - head)));
}

cn_status fn_out_nested(struct fn_out *out, const val_ref *items, uint32_t n, uint64_t levels)
{
    // If it were built bottom up, each level would copy the one inside it. The sizes are therefore computed first, and
    // the bytes are then written from the outside in.
    uint64_t body = 0, size = 0;
    for (uint32_t i = 0; i < n; i++) {
        CN_TRY(item_size(&items[i], &size));
        body += size;
    }
    uint64_t whole = 1 + base_leb128_size(n) + base_leb128_size(body) + body;
    for (uint64_t k = 0; k < levels; k++) whole += 2 + base_leb128_size(whole);
    for (uint64_t k = 0; k < levels; k++) {
        // A level's body is the one x whose size x + 2 + its LEB128 size is the level's: that sum grows with x.
        uint64_t len = 0;
        for (uint32_t lead = 1; lead <= 10; lead++) {
            len = whole - 2 - lead;
            if (base_leb128_size(len) == lead) break;
        }
        CN_TRY(list_head(out, 1, len));
        whole = len;
    }
    CN_TRY(list_head(out, n, body));
    const uint64_t count = out->count;
    cn_status status = CN_OK;
    for (uint32_t i = 0; i < n && status == CN_OK; i++) status = fn_out_item(out, &items[i]);
    out->count = count + 1;
    return status;
}

cn_status fn_out_key(struct fn_out *out, const uint8_t *key, uint64_t n)
{
    CN_TRY(fn_out_leb(out, n));
    return fn_out_add(out, key, n);
}

void fn_out_close(struct fn_out *out)
{
    if (out->large && raw_body(out->tag))
        lob_write_abort(&out->lob);
    else if (out->large)
        val_builder_close(&out->builder);
    out->large = false;
}

static bool content_tag(uint8_t tag)
{
    return tag == FMT_TAG_STRING || tag == FMT_TAG_BYTES || tag == FMT_TAG_IRI;
}

/* keep: an inline result stays in out's buffer, for an aggregate state that outlives the expression area. */
static cn_status out_end(struct fn_out *out, val_ref *result, bool keep)
{
    struct exec_ctx *ctx = out->ctx;
    uint8_t *bytes = nullptr;
    if (out->refused) return CN_ERR_MEMORY_LIMIT;
    if (!out->large) {
        uint32_t head = 0;
        uint8_t head_bytes[24] = {0};
        if (!content_tag(out->tag) && !raw_body(out->tag)) {
            base_wcursor cur = {head_bytes, head_bytes + sizeof head_bytes};
            uint64_t count = out->count;
            if (out->tag == FMT_TAG_VALUE_MAP) {
                if (count % 2 != 0) return CN_ERR_ARGUMENT;
                count /= 2;
            }
            if (!base_wr_leb128(&cur, count) || !base_wr_leb128(&cur, out->len)) return CN_ERR_INTERNAL;
            head = (uint32_t)(cur.p - head_bytes);
        }
        if (keep) {
            bytes = out->buf;
            memmove(bytes + head, out->buf, out->len);
        } else {
            CN_TRY(exec_func_bytes(ctx, head + out->len, &bytes));
            if (out->len > 0) memcpy(bytes + head, out->buf, out->len);
        }
        if (head > 0) memcpy(bytes, head_bytes, head);
        *result = (val_ref){.tag = out->tag, .u.s = {bytes, head + out->len}};
        return CN_OK;
    }
    val_ref built = {.tag = FMT_TAG_LOB_REF};
    cn_status status = CN_OK;
    if (raw_body(out->tag)) {
        lob_loc loc = {0};
        status = lob_write_end(&out->lob, &loc);
        if (status != CN_OK) lob_write_abort(&out->lob);
        out->large = false;
        memcpy(built.u.raw, &loc, sizeof loc);
    } else {
        // Items made by an expression were checked when they were made; walking them again at each level of a nested
        // list would be quadratic.
        status = out->raw || out->builder.tag != FMT_TAG_LIST
                     ? val_builder_finish(&out->builder, &built)
                     : val_builder_finish_items(&out->builder, out->count, &built);
        if (status == CN_OK && out->tag == FMT_TAG_SET) {
            if (built.tag == FMT_TAG_LOB_REF)
                ((lob_loc *)(void *)built.u.raw)->lob.inner_tag = FMT_TAG_SET;
            else
                built.tag = FMT_TAG_SET;
        }
    }
    if (status == CN_OK && built.tag == FMT_TAG_LOB_REF) {
        status = exec_lob_ref(ctx->lobs, (const lob_loc *)(const void *)built.u.raw);
        if (status != CN_OK) lob_drop_temp(&ctx->run, (const lob_loc *)(const void *)built.u.raw);
        // A kept value belongs to a state that outlives the evaluation; any other value is for the evaluation to give
        // back.
        if (status == CN_OK && !keep && exec_expr_running(ctx))
            exec_lob_made(ctx->lobs, (const lob_loc *)(const void *)built.u.raw);
        *result = built;
    } else if (status == CN_OK) {
        bytes = out->buf;
        if (!keep) status = exec_func_bytes(ctx, (uint32_t)built.u.s.len, &bytes);
        if (status == CN_OK) {
            memcpy(bytes, built.u.s.ptr, built.u.s.len);
            *result = built;
            result->u.s.ptr = bytes;
        }
    }
    fn_out_close(out);
    return out_done(out, status);
}

/* Keep just the last output and the next smallest member, even for a spilled set. */
static cn_status set_order(struct fn_out *dest, val_ref source)
{
    struct exec_ctx *ctx = dest->ctx;
    val_ref saved[2] = {0};
    uint8_t bytes[2][FMT_INLINE_VALUE_MAX];
    cn_status status = CN_OK;
    unsigned next = 0;
    while (status == CN_OK) {
        struct fn_iter iter;
        status = fn_iter_open(&iter, ctx, &source);
        bool found = false;
        val_ref key, item;
        while (status == CN_OK && (status = fn_iter_next(&iter, &key, &item)) == CN_OK) {
            int8_t above = 1, below = -1;
            uint8_t rel;
            if (dest->count) status = val_compare(&item, &saved[1 - next], VAL_CMP_GREMLIN, ctx->vals, &above, &rel);
            if (status == CN_OK && above > 0 && found)
                status = val_compare(&item, &saved[next], VAL_CMP_GREMLIN, ctx->vals, &below, &rel);
            if (status == CN_OK && above > 0 && below < 0) {
                if (found && saved[next].tag == FMT_TAG_LOB_REF)
                    exec_lob_unref(ctx->lobs, (const lob_loc *)(const void *)saved[next].u.raw);
                saved[next] = item;
                if (exec_tag_body(item.tag) == EXEC_BODY_BYTES) {
                    if (item.u.s.len) memcpy(bytes[next], item.u.s.ptr, item.u.s.len);
                    saved[next].u.s.ptr = bytes[next];
                }
                found = true;
            } else if (item.tag == FMT_TAG_LOB_REF) {
                exec_lob_unref(ctx->lobs, (const lob_loc *)(const void *)item.u.raw);
            }
        }
        fn_iter_close(&iter);
        if (status == CN_EOF) status = CN_OK;
        if (!found || status != CN_OK) break;
        status = fn_out_item(dest, &saved[next]);
        next = 1 - next;
        if (saved[next].tag == FMT_TAG_LOB_REF)
            exec_lob_unref(ctx->lobs, (const lob_loc *)(const void *)saved[next].u.raw);
        saved[next].tag = FMT_TAG_NULL;
    }
    for (unsigned i = 0; i < 2; i++)
        if (saved[i].tag == FMT_TAG_LOB_REF) exec_lob_unref(ctx->lobs, (const lob_loc *)(const void *)saved[i].u.raw);
    return status;
}

/* Sorted input, such as a range or a subset of a set, needs only one pass. */
static cn_status set_sorted(struct exec_ctx *ctx, const val_ref *source, bool *ordered)
{
    struct fn_iter iter;
    CN_TRY(fn_iter_open(&iter, ctx, source));
    val_ref previous = {0}, key, item;
    bool have_previous = false;
    uint8_t bytes[FMT_INLINE_VALUE_MAX];
    cn_status status;
    while ((status = fn_iter_next(&iter, &key, &item)) == CN_OK) {
        if (item.tag == FMT_TAG_LOB_REF) {
            exec_lob_unref(ctx->lobs, (const lob_loc *)(const void *)item.u.raw);
            break;
        }
        if (have_previous) {
            int8_t ord = 0;
            uint8_t rel;
            status = val_compare(&previous, &item, VAL_CMP_GREMLIN, ctx->vals, &ord, &rel);
            if (status != CN_OK || ord >= 0) break;
        }
        previous = item;
        have_previous = true;
        if (exec_tag_body(item.tag) == EXEC_BODY_BYTES) {
            if (item.u.s.len) memcpy(bytes, item.u.s.ptr, item.u.s.len);
            previous.u.s.ptr = bytes;
        }
    }
    fn_iter_close(&iter);
    *ordered = status == CN_EOF;
    return *ordered ? CN_OK : status;
}

static cn_status set_end(struct fn_out *out, val_ref *result, bool keep)
{
    struct exec_ctx *ctx = out->ctx;
    struct fn_out sorted;
    val_ref source;
    CN_TRY(out_end(out, &source, true));
    if (source.tag == FMT_TAG_LOB_REF) {
        bool ordered = false;
        cn_status checked = set_sorted(ctx, &source, &ordered);
        const lob_loc *loc = (const lob_loc *)(const void *)source.u.raw;
        if (checked != CN_OK) {
            exec_lob_unref(ctx->lobs, loc);
            return checked;
        }
        if (ordered) {
            if (!keep && exec_expr_running(ctx)) exec_lob_made(ctx->lobs, loc);
            *result = source;
            return CN_OK;
        }
    }
    fn_out_init(&sorted, ctx, FMT_TAG_SET);
    cn_status status = set_order(&sorted, source);
    if (source.tag == FMT_TAG_LOB_REF) exec_lob_unref(ctx->lobs, (const lob_loc *)(const void *)source.u.raw);
    if (status != CN_OK) {
        fn_out_close(&sorted);
        return status;
    }
    CN_TRY(out_end(&sorted, result, keep));
    if (keep && result->tag == FMT_TAG_SET) {
        memcpy(out->buf, result->u.s.ptr, result->u.s.len);
        result->u.s.ptr = out->buf;
    }
    return CN_OK;
}

cn_status fn_out_end(struct fn_out *out, val_ref *result)
{
    if (out->tag == FMT_TAG_SET && out->count > 1) return set_end(out, result, false);
    return out_end(out, result, false);
}

cn_status fn_out_keep(struct fn_out *out, val_ref *result)
{
    if (out->tag == FMT_TAG_SET && out->count > 1) return set_end(out, result, true);
    return out_end(out, result, true);
}

cn_status fn_string(struct exec_ctx *ctx, const uint8_t *bytes, uint64_t n, val_ref *out)
{
    struct fn_out result;
    fn_out_init(&result, ctx, FMT_TAG_STRING);
    cn_status status = fn_out_add(&result, bytes, n);
    if (status == CN_OK) return fn_out_end(&result, out);
    fn_out_close(&result);
    return status;
}

/* Items */

cn_status fn_iter_open(struct fn_iter *iter, struct exec_ctx *ctx, const val_ref *value)
{
    *iter = (struct fn_iter){.ctx = ctx, .tag = fn_tag(value)};
    if (iter->tag != FMT_TAG_LIST && iter->tag != FMT_TAG_MAP && iter->tag != FMT_TAG_SET &&
        iter->tag != FMT_TAG_VALUE_MAP && iter->tag != FMT_TAG_OBJECT_PATH)
        return CN_ERR_TYPE;
    if (value->tag != FMT_TAG_LOB_REF) {
        base_cursor cur = {value->u.s.ptr, value->u.s.ptr + value->u.s.len};
        uint64_t byte_len = 0;
        if (!base_rd_leb128(&cur, &iter->count) || !base_rd_leb128(&cur, &byte_len) ||
            byte_len != base_cursor_remaining(&cur))
            return CN_ERR_INTERNAL;
        iter->cur = cur;
        return CN_OK;
    }
    CN_TRY(mem_slab_get(ctx->run.runtime, ctx->run.account, &iter->slab));
    iter->items = iter->slab.ptr;
    cn_status status = val_items_open(iter->items, value, ctx->run.pool);
    /* the content starts with the same count as an inline head */
    uint8_t head[10];
    uint32_t got = 0;
    if (status == CN_OK)
        status =
            lob_read(ctx->run.pool, nullptr, (const lob_loc *)(const void *)value->u.raw, 0, head, sizeof head, &got);
    base_cursor cur = {head, head + got};
    if (status == CN_OK && !base_rd_leb128(&cur, &iter->count)) status = CN_ERR_CORRUPT_TEMP;
    if (status != CN_OK) fn_iter_close(iter);
    return status;
}

/* A long key or value. When it fits an inline value, it is read whole into the room of the slab after the items state;
 * otherwise it is copied into a result of its own: the items after the head for a list or map, the content for a
 * string. */
static cn_status long_item(struct fn_iter *iter, bool key, val_ref *item)
{
    uint8_t *room = (uint8_t *)iter->slab.ptr + sizeof(struct val_items) + (key ? 0 : MEM_SLAB_BYTES / 4);
    uint64_t len = item->u.s.len, off = 0;
    uint32_t got = 0;
    if (len <= FMT_INLINE_VALUE_MAX) {
        CN_TRY(val_items_read(iter->items, key, 0, room, (uint32_t)len, &got));
        item->u.s.ptr = room;
        return CN_OK;
    }
    struct fn_out out;
    fn_out_init(&out, iter->ctx, item->tag);
    if (item->tag == FMT_TAG_LIST || item->tag == FMT_TAG_SET || item->tag == FMT_TAG_MAP ||
        item->tag == FMT_TAG_VALUE_MAP || item->tag == FMT_TAG_OBJECT_PATH) {
        uint64_t byte_len = 0;
        CN_TRY(val_items_read(iter->items, key, 0, room, 20, &got));
        base_cursor cur = {room, room + got};
        if (!base_rd_leb128(&cur, &out.count) || !base_rd_leb128(&cur, &byte_len)) return CN_ERR_CORRUPT_TEMP;
        off = (uint64_t)(cur.p - room);
    }
    cn_status status = CN_OK;
    while (status == CN_OK && off < len) {
        status = val_items_read(iter->items, key, off, room, MEM_SLAB_BYTES / 8, &got);
        if (status == CN_OK && got == 0) status = CN_ERR_CORRUPT_TEMP;
        if (status == CN_OK) status = fn_out_add(&out, room, got);
        off += got;
    }
    if (status == CN_OK) return out_end(&out, item, false);
    fn_out_close(&out);
    return status;
}

cn_status fn_iter_next(struct fn_iter *iter, val_ref *key, val_ref *value)
{
    *key = (val_ref){.tag = FMT_TAG_NULL};
    if (iter->items != nullptr) {
        CN_TRY(val_items_next(iter->items, key, value));
        if (exec_tag_body(key->tag) == EXEC_BODY_BYTES && key->u.s.ptr == nullptr) CN_TRY(long_item(iter, true, key));
        bool long_value = exec_tag_body(value->tag) == EXEC_BODY_BYTES && value->u.s.ptr == nullptr;
        if (long_value) CN_TRY(long_item(iter, false, value));
        return CN_OK;
    }
    if (iter->cur.p == iter->cur.end) return CN_EOF;
    if (iter->tag == FMT_TAG_VALUE_MAP && !val_decode(&iter->cur, key)) return CN_ERR_INTERNAL;
    if (iter->tag == FMT_TAG_MAP) {
        uint64_t len = 0;
        const uint8_t *bytes = nullptr;
        if (!base_rd_leb128(&iter->cur, &len) || !base_rd_bytes(&iter->cur, len, &bytes)) return CN_ERR_INTERNAL;
        *key = (val_ref){.tag = FMT_TAG_STRING, .u.s = {bytes, len}};
    }
    return val_decode(&iter->cur, value) ? CN_OK : CN_ERR_INTERNAL;
}

void fn_iter_close(struct fn_iter *iter)
{
    if (iter->items != nullptr) mem_slab_put(iter->ctx->run.runtime, iter->ctx->run.account, iter->slab);
    iter->items = nullptr;
}

struct fn_level_slab {
    mem_slab self;
    struct fn_level_slab *below;
    struct fn_level levels[];
};
enum : uint64_t { FN_LEVELS = (MEM_SLAB_BYTES - sizeof(struct fn_level_slab)) / sizeof(struct fn_level) };

cn_status fn_levels_push(struct fn_levels *levels, const val_ref *value)
{
    struct exec_ctx *ctx = levels->ctx;
    if (levels->slab == nullptr || levels->used == FN_LEVELS) {
        mem_slab slab;
        CN_TRY(mem_slab_get(ctx->run.runtime, ctx->run.account, &slab));
        struct fn_level_slab *next = slab.ptr;
        *next = (struct fn_level_slab){.self = slab, .below = levels->slab};
        levels->slab = next;
        levels->used = 0;
    }
    struct fn_level *level = &levels->slab->levels[levels->used];
    *level = (struct fn_level){0};
    levels->used++;
    return fn_iter_open(&level->iter, ctx, value);
}

struct fn_level *fn_levels_top(const struct fn_levels *levels)
{
    return levels->slab == nullptr ? nullptr : &levels->slab->levels[levels->used - 1];
}

void fn_levels_pop(struct fn_levels *levels)
{
    struct exec_ctx *ctx = levels->ctx;
    struct fn_level *level = fn_levels_top(levels);
    fn_item_drop(ctx, &level->key);
    fn_item_drop(ctx, &level->item);
    fn_iter_close(&level->iter);
    if (--levels->used != 0) return;
    struct fn_level_slab *below = levels->slab->below;
    mem_slab_put(ctx->run.runtime, ctx->run.account, levels->slab->self);
    levels->slab = below;
    levels->used = below == nullptr ? 0 : FN_LEVELS;
}

/* Text */

cn_status fn_text_open(struct fn_text *text, struct exec_ctx *ctx, const val_ref *value)
{
    *text = (struct fn_text){.ctx = ctx};
    if (value->tag != FMT_TAG_LOB_REF) {
        if (!content_tag(value->tag)) return CN_ERR_TYPE;
        text->bytes = value->u.s.ptr;
        text->len = value->u.s.len;
        return CN_OK;
    }
    memcpy(&text->loc, value->u.raw, sizeof text->loc);
    if (!content_tag(text->loc.lob.inner_tag)) return CN_ERR_TYPE;
    uint8_t head[10];
    uint32_t got = 0;
    uint32_t want = text->loc.lob.len < sizeof head ? (uint32_t)text->loc.lob.len : (uint32_t)sizeof head;
    CN_TRY(lob_read(ctx->run.pool, nullptr, &text->loc, 0, head, want, &got));
    base_cursor cur = {head, head + got};
    if (!base_rd_leb128(&cur, &text->len) || text->len != text->loc.lob.len - (uint64_t)(cur.p - head))
        return CN_ERR_CORRUPT_TEMP;
    text->head = (uint64_t)(cur.p - head);
    text->large = true;
    return CN_OK;
}

cn_status fn_text_at(const struct fn_text *text, uint64_t off, uint8_t *dst, uint32_t n)
{
    if (off > text->len || n > text->len - off) return CN_ERR_INTERNAL;
    if (!text->large) {
        if (n > 0) memcpy(dst, text->bytes + off, n);
        return CN_OK;
    }
    for (uint32_t done = 0; done < n;) {
        uint32_t got = 0;
        CN_TRY(lob_read(text->ctx->run.pool, nullptr, &text->loc, text->head + off + done, dst + done, n - done, &got));
        if (got == 0) return CN_ERR_CORRUPT_TEMP;
        done += got;
    }
    return CN_OK;
}

cn_status fn_text_copy(struct fn_out *out, const struct fn_text *text, uint64_t from, uint64_t upto)
{
    uint8_t window[2048];
    while (from < upto) {
        uint32_t n = upto - from < sizeof window ? (uint32_t)(upto - from) : (uint32_t)sizeof window;
        CN_TRY(fn_text_at(text, from, window, n));
        CN_TRY(fn_out_add(out, window, n));
        from += n;
    }
    return CN_OK;
}

void fn_cps_open(struct fn_cps *cps, const struct fn_text *text, uint64_t pos)
{
    cps->text = text;
    cps->pos = pos;
    cps->win_at = pos;
    cps->win_len = 0;
}

cn_status fn_cps_next(struct fn_cps *cps, uint32_t *code_point, uint32_t *len)
{
    const struct fn_text *text = cps->text;
    if (cps->pos == text->len) return CN_EOF;
    if (cps->pos - cps->win_at + 4 > cps->win_len && cps->win_at + cps->win_len < text->len) {
        uint64_t left = text->len - cps->pos;
        cps->win_at = cps->pos;
        cps->win_len = left < sizeof cps->window ? (uint32_t)left : (uint32_t)sizeof cps->window;
        CN_TRY(fn_text_at(text, cps->pos, cps->window, cps->win_len));
    }
    uint32_t idx = (uint32_t)(cps->pos - cps->win_at);
    *len = (uint32_t)base_utf8_next(cps->window + idx, cps->win_len - idx, code_point);
    if (*len == 0) return CN_ERR_INTERNAL;
    cps->pos += *len;
    return CN_OK;
}

/* Numbers */

bool fn_number(const val_ref *value, double *out)
{
    if (value->tag == FMT_TAG_INTEGER)
        *out = (double)value->u.i;
    else if (value->tag == FMT_TAG_FLOAT)
        *out = value->u.f;
    else
        return false;
    return true;
}

bool fn_number_of(struct exec_ctx *ctx, const val_ref *value, double *out)
{
    if (fn_number(value, out)) return true;
    return fn_tag(value) == FMT_TAG_DECIMAL && val_dec_double(ctx->run.pool, value, out) == CN_OK;
}

cn_status fn_enc_write(struct val_sink *sink, const uint8_t *bytes, uint32_t n)
{
    struct fn_enc_sink *enc = (struct fn_enc_sink *)(void *)sink;
    if (n > sizeof enc->bytes - enc->len) return CN_ERR_UNSUPPORTED;
    memcpy(enc->bytes + enc->len, bytes, n);
    enc->len += n;
    return CN_OK;
}

cn_status fn_enc_value(struct exec_ctx *ctx, const struct fn_enc_sink *enc, val_ref *out)
{
    uint8_t *bytes = nullptr;
    CN_TRY(exec_func_bytes(ctx, enc->len, &bytes));
    memcpy(bytes, enc->bytes, enc->len);
    base_cursor cur = {bytes, bytes + enc->len};
    return val_decode(&cur, out) ? CN_OK : CN_ERR_INTERNAL;
}

struct decimal_sink {
    struct val_sink base;
    struct fn_out result;
    bool started;
};

static cn_status decimal_write(struct val_sink *base, const uint8_t *bytes, uint32_t n)
{
    struct decimal_sink *sink = (struct decimal_sink *)(void *)base;
    if (!sink->started && n) {
        CN_ASSERT(*bytes == FMT_TAG_DECIMAL);
        bytes++;
        n--;
        sink->started = true;
    }
    return fn_out_add(&sink->result, bytes, n);
}

cn_status fn_decimal(struct exec_ctx *ctx, uint8_t op, const val_ref *left, const val_ref *right, int64_t scale,
                     uint8_t rounding, val_ref *out)
{
    struct decimal_sink sink = {.base = {decimal_write}};
    fn_out_init(&sink.result, ctx, FMT_TAG_DECIMAL);
    cn_status status = val_dec_eval(&ctx->run, op, left, right, scale, rounding, &sink.base);
    if (status == CN_OK) return fn_out_end(&sink.result, out);
    fn_out_close(&sink.result);
    return status;
}

val_ref fn_total_get(const struct fn_dec_total *total)
{
    val_ref value;
    base_cursor cur = {total->bytes, total->bytes + sizeof total->bytes};
    bool ok = exec_value_read(&cur, &value);
    CN_ASSERT(ok);
    return value;
}

void fn_total_close(struct exec_ctx *ctx, struct fn_dec_total *total)
{
    if (total->bytes[0] == FMT_TAG_LOB_REF) {
        val_ref old = fn_total_get(total);
        exec_lob_unref(ctx->lobs, (const lob_loc *)(const void *)old.u.raw);
    }
    total->bytes[0] = 0;
}

cn_status fn_total_calc(struct exec_ctx *ctx, struct fn_dec_total *total, uint8_t op, const val_ref *a,
                        const val_ref *b, int64_t scale)
{
    struct decimal_sink sink = {.base = {decimal_write}};
    fn_out_init(&sink.result, ctx, FMT_TAG_DECIMAL);
    cn_status status = val_dec_eval(&ctx->run, op, a, b, scale, VAL_ROUND_HALF_EVEN, &sink.base);
    if (status != CN_OK) {
        fn_out_close(&sink.result);
        return status;
    }
    val_ref value;
    CN_TRY(fn_out_keep(&sink.result, &value));
    fn_total_close(ctx, total);
    base_wcursor cur = {total->bytes, total->bytes + sizeof total->bytes};
    bool ok = exec_value_write(&cur, &value);
    CN_ASSERT(ok);
    return CN_OK;
}

cn_status fn_dec_status(struct exec_ctx *ctx, cn_status status)
{
    if (status == CN_ERR_UNSUPPORTED)
        return base_error_set(ctx->run.error, status, 0, "decimal conversion exceeds the inline buffer");
    return status;
}

cn_status fn_dec_strip(struct exec_ctx *ctx, const val_ref *quotient, struct fn_enc_sink *held, val_ref *out)
{
    *held = (struct fn_enc_sink){.base = {fn_enc_write}};
    *out = *quotient;
    if (quotient->tag == FMT_TAG_LOB_REF) return CN_OK;
    struct fn_enc_sink text = {{fn_enc_write}, 0, {0}};
    cn_status status = val_dec_text(quotient, &text.base);
    if (status == CN_ERR_UNSUPPORTED) return CN_OK;
    CN_TRY(status);
    uint32_t len = text.len;
    while (text.bytes[len - 1] == '0') len--;
    if (text.bytes[len - 1] == '.') len--;
    const cn_slice kept = {text.bytes, len};
    struct base_src src = base_src_slice(&kept);
    CN_TRY(fn_dec_status(ctx, val_dec_parse(&src, &held->base)));
    base_cursor cur = {held->bytes, held->bytes + held->len};
    return val_decode(&cur, out) ? CN_OK : CN_ERR_INTERNAL;
}

cn_status fn_dec_trunc(struct exec_ctx *ctx, const val_ref *value, val_ref *out)
{
    static const val_ref one = {.tag = FMT_TAG_INTEGER, .u.i = 1};
    struct fn_enc_sink enc = {{fn_enc_write}, 0, {0}};
    CN_TRY(fn_dec_status(ctx, val_dec_div(value, &one, 0, VAL_ROUND_DOWN, &enc.base)));
    return fn_enc_value(ctx, &enc, out);
}

cn_status fn_dec_int(struct exec_ctx *ctx, const val_ref *value, int64_t *whole, bool *fits)
{
    val_ref cut;
    CN_TRY(fn_dec_trunc(ctx, value, &cut));
    struct fn_enc_sink text = {{fn_enc_write}, 0, {0}};
    CN_TRY(fn_dec_status(ctx, val_dec_text(&cut, &text.base)));
    *fits = text.len < 21;
    if (!*fits) return CN_OK;
    text.bytes[text.len] = 0;
    char *end = nullptr;
    errno = 0;
    *whole = strtoll((const char *)text.bytes, &end, 10);
    *fits = errno == 0 && *end == 0;
    return CN_OK;
}

/* Writes a 128-bit two's-complement integer as decimal digits, with a sign when it is negative; text needs 41 bytes. */
uint32_t fn_int128_text(uint64_t lo, int64_t hi, char *text)
{
    uint64_t mag_hi = (uint64_t)hi, mag_lo = lo;
    bool negative = hi < 0;
    if (negative) {
        mag_lo = ~mag_lo + 1;
        mag_hi = ~mag_hi + (uint64_t)(mag_lo == 0);
    }
    uint32_t limb[4] = {(uint32_t)(mag_hi >> 32), (uint32_t)mag_hi, (uint32_t)(mag_lo >> 32), (uint32_t)mag_lo};
    char digits[40];
    uint32_t n = 0;
    do {
        uint64_t rem = 0;
        for (uint32_t i = 0; i < 4; i++) {
            uint64_t cur = (rem << 32) | limb[i];
            limb[i] = (uint32_t)(cur / 10);
            rem = cur % 10;
        }
        digits[n++] = (char)('0' + rem);
    } while (limb[0] | limb[1] | limb[2] | limb[3]);
    uint32_t at = 0;
    if (negative) text[at++] = '-';
    while (n > 0) text[at++] = digits[--n];
    text[at] = 0;
    return at;
}

void fn_item_drop(struct exec_ctx *ctx, const val_ref *item)
{
    if (item->tag == FMT_TAG_LOB_REF) exec_lob_unref(ctx->lobs, (const lob_loc *)(const void *)item->u.raw);
}

cn_status fn_out_leb(struct fn_out *out, uint64_t n)
{
    uint8_t head[10];
    base_wcursor cur = {head, head + sizeof head};
    if (!base_wr_leb128(&cur, n)) return CN_ERR_INTERNAL;
    return fn_out_add(out, head, (uint64_t)(cur.p - head));
}

/* An RDF literal with the lexical form lex and the language tag lang (empty for none). Its datatype is the id of the
 * IRI type in graph 0, which is interned when missing (CN_WAIT passes on). */
cn_status fn_literal_out(struct exec_ctx *ctx, const val_ref *type, const uint8_t *lex, uint64_t n, const uint8_t *lang,
                         uint64_t lang_n, val_ref *out)
{
    uint64_t id = 0;
    CN_TRY(exec_eval_term_id(ctx, 0, type, &id));
    uint8_t datatype[8];
    base_put_le64(datatype, id);
    struct fn_out result;
    fn_out_init(&result, ctx, FMT_TAG_RDF_LITERAL);
    cn_status status = fn_out_leb(&result, n);
    if (status == CN_OK && n > 0) status = fn_out_add(&result, lex, n);
    if (status == CN_OK) status = fn_out_add(&result, datatype, 8);
    if (status == CN_OK) status = fn_out_leb(&result, lang_n);
    if (status == CN_OK && lang_n > 0) status = fn_out_add(&result, lang, lang_n);
    if (status == CN_OK) status = fn_out_add(&result, (const uint8_t *)"", 1); /* the direction */
    if (status == CN_OK) return fn_out_end(&result, out);
    fn_out_close(&result);
    return status;
}

struct xsd_literal {
    val_ref type;
    cn_slice lex;
    val_ref *out;
};

static cn_status xsd_run(struct exec_ctx *ctx, void *arg)
{
    const struct xsd_literal *literal = arg;
    return fn_literal_out(ctx, &literal->type, literal->lex.ptr, literal->lex.len, nullptr, 0, literal->out);
}

/* An xsd literal of the local name, such as "integer", with lex; an aggregate's finalize calls it outside an
 * expression. */
cn_status fn_xsd_out(struct exec_ctx *ctx, const char *local, const uint8_t *lex, uint64_t n, val_ref *out)
{
    char name[96];
    int len = snprintf(name, sizeof name, "http://www.w3.org/2001/XMLSchema#%s", local);
    struct xsd_literal literal = {{.tag = FMT_TAG_IRI, .u.s = {(const uint8_t *)name, (uint64_t)len}}, {lex, n}, out};
    return exec_scratch_run(ctx, xsd_run, &literal);
}

/* Code points of a string. */
cn_status fn_cp_count(const struct fn_text *text, uint64_t *count)
{
    struct fn_cps cps;
    uint32_t code_point = 0, len = 0;
    cn_status status = CN_OK;
    fn_cps_open(&cps, text, 0);
    *count = 0;
    while ((status = fn_cps_next(&cps, &code_point, &len)) == CN_OK) (*count)++;
    return status == CN_EOF ? CN_OK : status;
}

/* The byte offset of code point n, or the end of the text. */
cn_status fn_cp_offset(const struct fn_text *text, uint64_t n, uint64_t *off)
{
    struct fn_cps cps;
    uint32_t code_point = 0, len = 0;
    cn_status status = CN_OK;
    fn_cps_open(&cps, text, 0);
    for (uint64_t i = 0; i < n && (status = fn_cps_next(&cps, &code_point, &len)) == CN_OK; i++) {
    }
    *off = cps.pos;
    return status == CN_EOF ? CN_OK : status;
}

/* Whether needle occurs in hay at off. */
cn_status fn_text_equal_at(const struct fn_text *hay, uint64_t off, const struct fn_text *needle, bool *equal)
{
    uint8_t left[128], right[128];
    *equal = off <= hay->len && needle->len <= hay->len - off;
    for (uint64_t done = 0; *equal && done < needle->len;) {
        uint32_t n = needle->len - done < sizeof left ? (uint32_t)(needle->len - done) : (uint32_t)sizeof left;
        CN_TRY(fn_text_at(hay, off + done, left, n));
        CN_TRY(fn_text_at(needle, done, right, n));
        *equal = memcmp(left, right, n) == 0;
        done += n;
    }
    return CN_OK;
}

/* The first offset at or after from at which needle occurs, or UINT64_MAX. */
cn_status fn_text_find(const struct fn_text *hay, const struct fn_text *needle, uint64_t from, uint64_t *pos)
{
    *pos = UINT64_MAX;
    if (needle->len == 0) {
        *pos = from <= hay->len ? from : UINT64_MAX;
        return CN_OK;
    }
    uint8_t first = 0, window[256];
    CN_TRY(fn_text_at(needle, 0, &first, 1));
    for (uint64_t start = from; start < hay->len && hay->len - start >= needle->len;) {
        uint64_t left = hay->len - start - needle->len + 1;
        uint32_t n = left < sizeof window ? (uint32_t)left : (uint32_t)sizeof window;
        CN_TRY(fn_text_at(hay, start, window, n));
        for (uint32_t i = 0; i < n; i++) {
            bool equal = false;
            if (window[i] != first) continue;
            CN_TRY(fn_text_equal_at(hay, start + i, needle, &equal));
            if (equal) {
                *pos = start + i;
                return CN_OK;
            }
        }
        start += n;
    }
    return CN_OK;
}

/* Writes text to out in upper or lower case, or only counts it in bytes when out is null. */
cn_status fn_case_copy(struct fn_out *out, const struct fn_text *text, bool upper, uint64_t *bytes)
{
    struct fn_cps cps;
    uint32_t code_point = 0, step = 0, mapped[3] = {0, 0, 0};
    uint8_t enc[4];
    cn_status status = CN_OK;
    *bytes = 0;
    fn_cps_open(&cps, text, 0);
    bool cased = false;
    while ((status = fn_cps_next(&cps, &code_point, &step)) == CN_OK) {
        size_t count = upper ? base_ucd_upper(code_point, mapped) : base_ucd_lower(code_point, mapped);
        if (!upper && code_point == 0x03A3 && cased) {
            struct fn_cps look = cps;
            uint32_t next = 0;
            do {
                status = fn_cps_next(&look, &next, &step);
            } while (status == CN_OK && base_ucd_is_case_ignorable(next));
            if (status != CN_EOF && status != CN_OK) return status;
            if (status == CN_EOF || !base_ucd_is_cased(next)) mapped[0] = 0x03C2;
        }
        if (!upper && !base_ucd_is_case_ignorable(code_point)) cased = base_ucd_is_cased(code_point);
        for (size_t i = 0; i < count; i++) {
            size_t len = base_utf8_put(mapped[i], enc);
            *bytes += len;
            if (out != nullptr) CN_TRY(fn_out_add(out, enc, len));
        }
    }
    return status == CN_EOF ? CN_OK : status;
}

bool fn_parse_integer(cn_slice text, int64_t *out)
{
    size_t pos = 0;
    bool negative = false;
    if (pos < text.len && (text.ptr[pos] == '-' || text.ptr[pos] == '+')) negative = text.ptr[pos++] == '-';
    if (pos == text.len) return false;
    int64_t value = 0;
    for (; pos < text.len; pos++) {
        if (text.ptr[pos] < '0' || text.ptr[pos] > '9') return false;
        int64_t digit = text.ptr[pos] - '0';
        if (ckd_mul(&value, value, 10) || ckd_add(&value, value, negative ? -digit : digit)) return false;
    }
    *out = value;
    return true;
}

bool fn_parse_float(cn_slice text, double *out)
{
    struct base_src src = base_src_slice(&text);
    return text.len > 0 && val_float_parse(&src, out) == CN_OK;
}

cn_status fn_text_piece(struct exec_ctx *ctx, const struct fn_text *text, uint64_t from, uint64_t upto, val_ref *out)
{
    struct fn_out result;
    fn_out_init(&result, ctx, FMT_TAG_STRING);
    cn_status status = fn_text_copy(&result, text, from, upto);
    if (status == CN_OK) return fn_out_end(&result, out);
    fn_out_close(&result);
    return status;
}
