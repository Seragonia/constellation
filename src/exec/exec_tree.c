#include "exec_internal.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

enum : uint32_t {
    TREE_LEVELS = 30,
    TREE_KEY_MAX = 2,
    TREE_CHUNK = 128,
    TREE_COPY = 512,
};
enum : uint8_t { TREE_BUILD = 0, TREE_EMIT, TREE_DONE };
enum : uint8_t { ENTRY_END = 1 }; /* ends a scalar entry; the text never holds a raw control byte */

static const char msg_null[] = "Cannot return null for non-nullable field.";
static const char msg_float[] = "Cannot represent a non-finite float in JSON.";
static const char msg_value[] = "Cannot represent this value in JSON.";

struct tree_frame {
    plan_ref field;
    plan_ref fields;
    uint64_t n_fields, pos, items, members, index;
    val_ref key[TREE_KEY_MAX];
    uint8_t n_key, started, child_open, child_skip, failed;
    uint8_t list_open, list_failed; /* the open child list is ITEM_NON_NULL: its items wait in list */
    struct val_builder out;
    struct val_builder list;
    struct val_builder scalars;
    val_ref scalar_text;
    uint64_t scan_pos, scan_base, scan_len;
    uint32_t chunk_len, chunk_pos;
    uint8_t chunk[TREE_CHUNK];
    uint8_t text[FMT_INLINE_VALUE_MAX];
};

struct tree_page {
    struct tree_page *below, *above;
    mem_slab self;
    struct tree_frame frames[TREE_LEVELS];
};

struct tree_state {
    struct tree_page first;
    struct tree_page *top;
    struct val_builder errors, final;
    val_ref result;
    uint64_t n_errors;
    uint32_t depth;
    uint8_t phase, errors_open, final_open;
    uint8_t cell[FMT_INLINE_VALUE_MAX];
};
static_assert(sizeof(struct tree_state) <= MEM_SLAB_BYTES);

static struct tree_frame *top_frame(struct tree_state *st)
{
    return &st->top->frames[(st->depth - 1) % TREE_LEVELS];
}

static void frame_pop(struct exec_ctx *ctx, struct tree_state *st)
{
    if (--st->depth == 0 || st->depth % TREE_LEVELS != 0) return;
    struct tree_page *page = st->top;
    st->top = page->below;
    st->top->above = nullptr;
    mem_slab_put(ctx->run.runtime, ctx->run.account, page->self);
}

struct tree_priv {
    mem_slab state;
};

struct tree_sink {
    struct val_sink sink;
    struct val_builder *out;
};

static struct tree_state *tree_of(exec_op *oper)
{
    return ((struct tree_priv *)(void *)oper->priv)->state.ptr;
}

static cn_status put(struct val_builder *out, const uint8_t *bytes, uint64_t n)
{
    if (n == 0) return CN_OK;
    return val_builder_append(out, (cn_slice){bytes, n});
}

static cn_status put_char(struct val_builder *out, uint8_t c)
{
    return put(out, &c, 1);
}

static cn_status put_text(struct val_builder *out, const char *text)
{
    return put(out, (const uint8_t *)text, strlen(text));
}

static cn_status put_u64(struct val_builder *out, uint64_t value)
{
    char digits[24];
    int n = snprintf(digits, sizeof digits, "%llu", (unsigned long long)value);
    if (n < 0) return CN_ERR_INTERNAL;
    return put(out, (const uint8_t *)digits, (uint64_t)n);
}

static cn_status put_escaped(struct val_builder *out, const uint8_t *bytes, uint64_t n)
{
    static const char hex[] = "0123456789abcdef";
    uint64_t from = 0;
    for (uint64_t i = 0; i < n; i++) {
        uint8_t c = bytes[i];
        if (c >= 0x20 && c != '"' && c != '\\') continue;
        CN_TRY(put(out, bytes + from, i - from));
        from = i + 1;
        switch (c) {
        case '"': CN_TRY(put_text(out, "\\\"")); break;
        case '\\': CN_TRY(put_text(out, "\\\\")); break;
        case '\b': CN_TRY(put_text(out, "\\b")); break;
        case '\f': CN_TRY(put_text(out, "\\f")); break;
        case '\n': CN_TRY(put_text(out, "\\n")); break;
        case '\r': CN_TRY(put_text(out, "\\r")); break;
        case '\t': CN_TRY(put_text(out, "\\t")); break;
        default: {
            char esc[6] = {'\\', 'u', '0', '0', hex[c >> 4], hex[c & 15]};
            CN_TRY(put(out, (const uint8_t *)esc, sizeof esc));
        }
        }
    }
    return put(out, bytes + from, n - from);
}

static cn_status text_span(struct exec_ctx *ctx, const val_ref *text, uint64_t *skip, uint64_t *len)
{
    if (text->tag != FMT_TAG_LOB_REF) {
        *skip = 0;
        *len = text->u.s.len;
        return CN_OK;
    }
    const lob_loc *loc = (const lob_loc *)(const void *)text->u.raw;
    uint8_t head[10];
    uint32_t got = 0;
    CN_TRY(lob_read(ctx->run.pool, nullptr, loc, 0, head, sizeof head, &got));
    base_cursor cur = {head, head + got};
    if (!base_rd_leb128(&cur, len)) return CN_ERR_CORRUPT_TEMP;
    *skip = (uint64_t)(cur.p - head);
    return CN_OK;
}

static cn_status text_read(struct exec_ctx *ctx, const val_ref *text, uint64_t pos, uint8_t *dst, uint32_t cap,
                           uint32_t *got)
{
    if (text->tag != FMT_TAG_LOB_REF) {
        uint64_t left = text->u.s.len - pos;
        *got = left < cap ? (uint32_t)left : cap;
        memcpy(dst, text->u.s.ptr + pos, *got);
        return CN_OK;
    }
    return lob_read(ctx->run.pool, nullptr, (const lob_loc *)(const void *)text->u.raw, pos, dst, cap, got);
}

static cn_status put_content(struct exec_ctx *ctx, struct val_builder *out, const val_ref *text, bool escape)
{
    uint64_t skip = 0, len = 0;
    uint8_t chunk[TREE_COPY];
    CN_TRY(text_span(ctx, text, &skip, &len));
    for (uint64_t off = 0; off < len;) {
        uint32_t got = 0;
        CN_TRY(text_read(ctx, text, skip + off, chunk, sizeof chunk, &got));
        if (got == 0) return CN_ERR_CORRUPT_TEMP;
        CN_TRY(escape ? put_escaped(out, chunk, got) : put(out, chunk, got));
        off += got;
    }
    return CN_OK;
}

static cn_status put_json_string(struct exec_ctx *ctx, struct val_builder *out, const val_ref *text)
{
    CN_TRY(put_char(out, '"'));
    CN_TRY(put_content(ctx, out, text, true));
    return put_char(out, '"');
}

static cn_status put_name_string(struct exec_ctx *ctx, struct val_builder *out, plan_ref name)
{
    struct plan_name record;
    CN_TRY(exec_object_get(ctx, name, &record, sizeof record));
    CN_TRY(put_char(out, '"'));
    if (record.is_lob) {
        val_ref text = {.tag = FMT_TAG_LOB_REF};
        CN_TRY(exec_object_get(ctx, record.bytes, text.u.raw, sizeof(lob_loc)));
        CN_TRY(put_content(ctx, out, &text, true));
    } else if (record.len > 0) {
        uint8_t bytes[FMT_INLINE_VALUE_MAX];
        if (record.len > sizeof bytes) return CN_ERR_INTERNAL;
        CN_TRY(exec_object_get(ctx, record.bytes, bytes, (uint32_t)record.len));
        CN_TRY(put_escaped(out, bytes, record.len));
    }
    return put_char(out, '"');
}

static cn_status tree_sink_write(struct val_sink *sink, const uint8_t *bytes, uint32_t n)
{
    return val_builder_append(((struct tree_sink *)(void *)sink)->out, (cn_slice){bytes, n});
}

static bool json_holds(const val_ref *value)
{
    switch (value->tag) {
    case FMT_TAG_LIST:
    case FMT_TAG_SET:
    case FMT_TAG_MAP:
    case FMT_TAG_NODE:
    case FMT_TAG_RELATIONSHIP:
    case FMT_TAG_PATH:
    case FMT_TAG_VECTOR:
    case FMT_TAG_PROPERTY:
    case FMT_TAG_RDF_TRIPLE:
    case FMT_TAG_MERGE_SUM: return false;
    case FMT_TAG_LOB_REF: return fn_tag(value) == FMT_TAG_STRING;
    default: return true;
    }
}

static bool is_container(const val_ref *value)
{
    uint8_t tag = fn_tag(value);
    return tag == FMT_TAG_LIST || tag == FMT_TAG_SET || tag == FMT_TAG_MAP;
}

static cn_status json_push(struct fn_levels *levels, const val_ref *value, struct val_builder *out)
{
    CN_TRY(fn_levels_push(levels, value));
    return out == nullptr ? CN_OK : put_char(out, fn_tag(value) == FMT_TAG_MAP ? '{' : '[');
}

static cn_status put_value(struct exec_ctx *ctx, struct val_builder *out, const val_ref *value, bool as_id);

/* A list, set or map as JSON to any depth, or with out null only whether JSON holds every item. */
/* Writes a list or map as JSON, or, when out is null, only checks that JSON can hold it; *null_item tells whether an
 * item of the outer list is null. */
static cn_status put_container(struct exec_ctx *ctx, struct val_builder *out, const val_ref *value, bool *fits,
                               bool *null_item)
{
    struct fn_levels levels = {.ctx = ctx};
    struct fn_level *level = nullptr;
    *fits = true;
    *null_item = false;
    cn_status status = json_push(&levels, value, out);
    while (status == CN_OK && (level = fn_levels_top(&levels)) != nullptr) {
        val_ref key, item;
        status = fn_iter_next(&level->iter, &key, &item);
        if (status == CN_EOF) {
            uint8_t closer = level->iter.tag == FMT_TAG_MAP ? '}' : ']';
            fn_levels_pop(&levels);
            status = out == nullptr ? CN_OK : put_char(out, closer);
            continue;
        }
        if (status != CN_OK) break;
        if (out != nullptr) {
            if (level->begun) status = put_char(out, ',');
            if (status == CN_OK && key.tag != FMT_TAG_NULL) status = put_json_string(ctx, out, &key);
            if (status == CN_OK && key.tag != FMT_TAG_NULL) status = put_char(out, ':');
        }
        level->begun = true;
        if (status != CN_OK) break;
        if (levels.used == 1 && item.tag == FMT_TAG_NULL) *null_item = true;
        if (is_container(&item)) {
            status = json_push(&levels, &item, out);
        } else if (!json_holds(&item) || (item.tag == FMT_TAG_FLOAT && !isfinite(item.u.f))) {
            *fits = false;
            break;
        } else if (out != nullptr) {
            status = put_value(ctx, out, &item, false);
        }
    }
    while (fn_levels_top(&levels) != nullptr) fn_levels_pop(&levels);
    return status;
}

static cn_status put_value(struct exec_ctx *ctx, struct val_builder *out, const val_ref *value, bool as_id)
{
    bool fits = true, null_item = false;
    if (is_container(value)) return put_container(ctx, out, value, &fits, &null_item);
    if (value->tag == FMT_TAG_STRING || value->tag == FMT_TAG_LOB_REF) return put_json_string(ctx, out, value);
    struct tree_sink sink = {{tree_sink_write}, out};
    if (as_id && value->tag == FMT_TAG_INTEGER) {
        CN_TRY(put_char(out, '"'));
        CN_TRY(val_text(value, VAL_TEXT_JSON, &sink.sink));
        return put_char(out, '"');
    }
    return val_text(value, VAL_TEXT_JSON, &sink.sink);
}

static void text_release(struct exec_ctx *ctx, val_ref *text)
{
    if (text->tag == FMT_TAG_LOB_REF) lob_drop_temp(&ctx->run, (const lob_loc *)(const void *)text->u.raw);
    *text = (val_ref){0};
}

static void frame_release(struct exec_ctx *ctx, struct tree_frame *f)
{
    text_release(ctx, &f->scalar_text);
    val_builder_close(&f->scalars);
    val_builder_close(&f->out);
    if (f->list_open) val_builder_close(&f->list);
    f->list_open = 0;
}

static cn_status eval_expr(struct exec_ctx *ctx, plan_ref expr, const struct exec_batch *batch, uint32_t row,
                           val_ref *out)
{
    struct exec_expr program;
    CN_TRY(exec_expr_open(&program, ctx, expr));
    cn_status status = exec_expr_eval(&program, batch, row, out);
    exec_expr_close(&program);
    return status;
}

static cn_status field_at(struct exec_ctx *ctx, const struct tree_frame *f, uint64_t idx, plan_ref *ref,
                          struct plan_tree_field *fld)
{
    CN_TRY(plan_list_get(ctx->arena, f->fields, idx, ref));
    return exec_object_get(ctx, *ref, fld, sizeof *fld);
}

static bool is_object(const struct plan_tree_field *fld)
{
    return fld->item_key != 0;
}

static cn_status field_kept(struct exec_ctx *ctx, const struct plan_tree_field *fld, bool *kept)
{
    *kept = true;
    if (fld->condition == 0) return CN_OK;
    val_ref test = {0};
    CN_TRY(eval_expr(ctx, fld->condition, nullptr, 0, &test));
    *kept = test.tag == FMT_TAG_TRUE;
    return CN_OK;
}

static cn_status path_sep(struct val_builder *out, bool *first)
{
    if (!*first) CN_TRY(put_char(out, ','));
    *first = false;
    return CN_OK;
}

static cn_status error_add(struct exec_ctx *ctx, struct tree_state *st, const char *message, plan_ref name)
{
    if (!st->errors_open) {
        CN_TRY(val_builder_init(&st->errors, &ctx->run, FMT_TAG_STRING));
        st->errors_open = 1;
    }
    struct val_builder *out = &st->errors;
    if (st->n_errors > 0) CN_TRY(put_char(out, ','));
    CN_TRY(put_text(out, "{\"message\":\""));
    CN_TRY(put_text(out, message));
    CN_TRY(put_text(out, "\",\"path\":["));
    bool first = true;
    struct tree_page *page = &st->first;
    for (uint32_t i = 1; i < st->depth; i++) {
        if (i % TREE_LEVELS == 0) page = page->above;
        struct tree_frame *f = &page->frames[i % TREE_LEVELS];
        struct plan_tree_field item;
        CN_TRY(exec_object_get(ctx, f->field, &item, sizeof item));
        CN_TRY(path_sep(out, &first));
        CN_TRY(put_name_string(ctx, out, item.name));
        if ((item.flags & PLAN_TREE_FIELD_LIST) != 0) {
            CN_TRY(path_sep(out, &first));
            CN_TRY(put_u64(out, f->index));
        }
    }
    if (name != 0) {
        CN_TRY(path_sep(out, &first));
        CN_TRY(put_name_string(ctx, out, name));
    }
    CN_TRY(put_text(out, "]}"));
    st->n_errors++;
    return CN_OK;
}

static cn_status row_key(struct exec_ctx *ctx, struct tree_state *st, const struct plan_tree_field *fld,
                         const struct exec_batch *batch, uint32_t row, val_ref *key, uint8_t *n_key, bool *present)
{
    uint64_t n = 0;
    *present = false;
    *n_key = 0;
    CN_TRY(plan_list_count(ctx->arena, fld->item_key, &n));
    /* The mapping emits one element or ordinal, plus the relationship for parallel edges. */
    if (n == 0 || n > TREE_KEY_MAX) return CN_ERR_INTERNAL;
    for (uint64_t i = 0; i < n; i++) {
        plan_ref col = 0;
        val_ref value = {0};
        CN_TRY(plan_list_get(ctx->arena, fld->item_key, i, &col));
        CN_TRY(exec_cell_read(ctx, batch, (uint32_t)col, row, st->cell, &value));
        if (value.tag == FMT_TAG_NULL || value.tag == FMT_TAG_UNBOUND) return CN_OK;
        if (value.tag != FMT_TAG_NODE && value.tag != FMT_TAG_RELATIONSHIP && value.tag != FMT_TAG_INTEGER)
            return CN_ERR_INTERNAL;
        key[i] = value;
        *n_key = (uint8_t)(i + 1);
    }
    if ((fld->flags & PLAN_TREE_FIELD_PER_ROW) != 0) {
        val_ref own = {0};
        CN_TRY(eval_expr(ctx, fld->value, batch, row, &own));
        if (own.tag == FMT_TAG_UNBOUND) return CN_OK;
    }
    *present = true;
    return CN_OK;
}

static bool key_equal(const val_ref *a, const val_ref *b)
{
    if (a->tag != b->tag) return false;
    if (a->tag == FMT_TAG_INTEGER) return a->u.i == b->u.i;
    return memcmp(a->u.raw, b->u.raw, a->tag == FMT_TAG_NODE ? 16 : 40) == 0;
}

/* The number of open frames, from the root, whose items the row belongs to. Every frame is compared, because the
 * same item can follow itself under another parent. */
static cn_status owned_depth(struct exec_ctx *ctx, struct tree_state *st, const struct exec_batch *batch, uint32_t row,
                             uint32_t *depth)
{
    const struct tree_page *page = &st->first;
    for (*depth = 1; *depth < st->depth; ++*depth) {
        if (*depth % TREE_LEVELS == 0) page = page->above;
        const struct tree_frame *f = &page->frames[*depth % TREE_LEVELS];
        struct plan_tree_field fld;
        val_ref key[TREE_KEY_MAX] = {0};
        uint8_t n = 0;
        bool present = false;
        CN_TRY(exec_object_get(ctx, f->field, &fld, sizeof fld));
        CN_TRY(row_key(ctx, st, &fld, batch, row, key, &n, &present));
        if (!present || n != f->n_key) return CN_OK;
        for (uint8_t i = 0; i < n; i++)
            if (!key_equal(&key[i], &f->key[i])) return CN_OK;
    }
    return CN_OK;
}

static cn_status frame_open(struct exec_ctx *ctx, struct tree_state *st, plan_ref field, plan_ref fields,
                            const val_ref *key, uint8_t n_key, uint64_t index)
{
    uint64_t n_fields = 0;
    CN_TRY(plan_list_count(ctx->arena, fields, &n_fields));
    if (st->depth != 0 && st->depth % TREE_LEVELS == 0) {
        mem_slab slab;
        CN_TRY(mem_slab_get(ctx->run.runtime, ctx->run.account, &slab));
        struct tree_page *page = slab.ptr;
        page->self = slab;
        page->below = st->top;
        page->above = nullptr;
        st->top->above = page;
        st->top = page;
    }
    st->depth++;
    struct tree_frame *f = top_frame(st);
    memset(f, 0, sizeof *f);
    f->field = field;
    f->fields = fields;
    f->index = index;
    f->n_key = n_key;
    f->n_fields = n_fields;
    for (uint8_t i = 0; i < n_key; i++) f->key[i] = key[i];
    CN_TRY(val_builder_init(&f->out, &ctx->run, FMT_TAG_STRING));
    CN_TRY(val_builder_init(&f->scalars, &ctx->run, FMT_TAG_STRING));
    return put_char(&f->out, '{');
}

static cn_status scalar_entry(struct exec_ctx *ctx, struct tree_state *st, struct tree_frame *f,
                              const struct plan_tree_field *fld, const struct exec_batch *batch, uint32_t row)
{
    bool kept = false;
    val_ref value = {0};
    CN_TRY(field_kept(ctx, fld, &kept));
    if (!kept) return put_char(&f->scalars, ENTRY_END);
    CN_TRY(eval_expr(ctx, fld->value, batch, row, &value));
    if (value.tag == FMT_TAG_UNBOUND && (fld->flags & PLAN_TREE_FIELD_PER_ROW) != 0)
        return put_char(&f->scalars, ENTRY_END);
    bool non_null = (fld->flags & PLAN_TREE_FIELD_NON_NULL) != 0;
    bool missing = value.tag == FMT_TAG_NULL || value.tag == FMT_TAG_UNBOUND;
    const char *error = nullptr;
    if (missing) {
        if (non_null) error = msg_null;
    } else if (value.tag == FMT_TAG_FLOAT && !isfinite(value.u.f)) {
        error = msg_float;
    } else if (is_container(&value)) {
        // The value is checked whole first, so one that JSON cannot hold leaves no part written.
        bool fits = true, null_item = false;
        CN_TRY(put_container(ctx, nullptr, &value, &fits, &null_item));
        if (!fits) error = msg_value;
        if (fits && null_item && (fld->flags & PLAN_TREE_FIELD_ITEM_NON_NULL) != 0) error = msg_null;
    } else if (!json_holds(&value)) {
        error = msg_value;
    }
    if (error != nullptr) {
        CN_TRY(error_add(ctx, st, error, fld->name));
        if (non_null) f->failed = 1;
    }
    CN_TRY(put_char(&f->scalars, ','));
    CN_TRY(put_name_string(ctx, &f->scalars, fld->name));
    CN_TRY(put_char(&f->scalars, ':'));
    if (missing || error != nullptr)
        CN_TRY(put_text(&f->scalars, "null"));
    else
        CN_TRY(put_value(ctx, &f->scalars, &value, (fld->flags & PLAN_TREE_FIELD_ID) != 0));
    return put_char(&f->scalars, ENTRY_END);
}

/* A NULL_ON_UNBOUND list without items: null or [], as its value on the parent's row says. The entry waits among the
 * scalars until the field's turn, when no row of the parent may be left to read. */
static cn_status empty_entry(struct exec_ctx *ctx, struct tree_frame *f, const struct plan_tree_field *fld,
                             const struct exec_batch *batch, uint32_t row)
{
    bool kept = false;
    val_ref value = {0};
    CN_TRY(field_kept(ctx, fld, &kept));
    if (!kept) return put_char(&f->scalars, ENTRY_END);
    CN_TRY(eval_expr(ctx, fld->value, batch, row, &value));
    CN_TRY(put_char(&f->scalars, ','));
    CN_TRY(put_name_string(ctx, &f->scalars, fld->name));
    CN_TRY(put_text(&f->scalars, value.tag == FMT_TAG_UNBOUND ? ":null" : ":[]"));
    return put_char(&f->scalars, ENTRY_END);
}

static cn_status frame_start(struct exec_ctx *ctx, struct tree_state *st, const struct exec_batch *batch, uint32_t row)
{
    struct tree_frame *f = top_frame(st);
    f->started = 1;
    for (uint64_t i = 0; i < f->n_fields; i++) {
        plan_ref ref = 0;
        struct plan_tree_field fld;
        CN_TRY(field_at(ctx, f, i, &ref, &fld));
        if (!is_object(&fld))
            CN_TRY(scalar_entry(ctx, st, f, &fld, batch, row));
        else if ((fld.flags & PLAN_TREE_FIELD_NULL_ON_UNBOUND) != 0)
            CN_TRY(empty_entry(ctx, f, &fld, batch, row));
    }
    CN_TRY(val_builder_finish(&f->scalars, &f->scalar_text));
    val_builder_keep(&f->scalars, &f->scalar_text, f->text);
    return text_span(ctx, &f->scalar_text, &f->scan_base, &f->scan_len);
}

static cn_status scalar_chunk(struct exec_ctx *ctx, struct tree_frame *f)
{
    if (f->scan_pos == f->scan_len) return CN_EOF;
    uint64_t left = f->scan_len - f->scan_pos;
    uint32_t want = left < sizeof f->chunk ? (uint32_t)left : (uint32_t)sizeof f->chunk;
    CN_TRY(text_read(ctx, &f->scalar_text, f->scan_base + f->scan_pos, f->chunk, want, &f->chunk_len));
    if (f->chunk_len == 0) return CN_ERR_CORRUPT_TEMP;
    f->scan_pos += f->chunk_len;
    f->chunk_pos = 0;
    return CN_OK;
}

/* Takes the next entry of the scalars, and writes it when write is set. */
static cn_status entry_take(struct exec_ctx *ctx, struct tree_frame *f, bool write)
{
    bool first = true, content = false, drop = f->members == 0;
    for (;;) {
        if (f->chunk_pos == f->chunk_len) {
            cn_status status = scalar_chunk(ctx, f);
            if (status == CN_EOF) return CN_ERR_CORRUPT_TEMP;
            CN_TRY(status);
        }
        uint32_t from = f->chunk_pos, end = from;
        while (end < f->chunk_len && f->chunk[end] != ENTRY_END) end++;
        if (first && from < end) {
            first = false;
            content = true;
            if (drop) from++;
        }
        if (write && from < end) CN_TRY(put(&f->out, f->chunk + from, end - from));
        if (end < f->chunk_len) {
            f->chunk_pos = end + 1;
            break;
        }
        f->chunk_pos = f->chunk_len;
    }
    if (write && content) f->members++;
    return CN_OK;
}

/* Passes over the entry of a list that has items or that is left out. */
static cn_status entry_skip(struct exec_ctx *ctx, struct tree_frame *f, const struct plan_tree_field *fld)
{
    return (fld->flags & PLAN_TREE_FIELD_NULL_ON_UNBOUND) != 0 ? entry_take(ctx, f, false) : CN_OK;
}

static cn_status member_open(struct exec_ctx *ctx, struct tree_frame *f, const struct plan_tree_field *fld)
{
    if (f->members > 0) CN_TRY(put_char(&f->out, ','));
    f->members++;
    CN_TRY(put_name_string(ctx, &f->out, fld->name));
    CN_TRY(put_char(&f->out, ':'));
    if ((fld->flags & PLAN_TREE_FIELD_LIST) == 0) return CN_OK;
    if ((fld->flags & PLAN_TREE_FIELD_ITEM_NON_NULL) == 0) return put_char(&f->out, '[');
    // A failed item makes the whole list null, so the items wait until the list ends.
    CN_TRY(val_builder_init(&f->list, &ctx->run, FMT_TAG_STRING));
    f->list_open = 1;
    f->list_failed = 0;
    return put_char(&f->list, '[');
}

/* Ends the open child list. The list is null when an item failed under ITEM_NON_NULL, which also fails this frame when
 * the list is NON_NULL. */
static cn_status list_close(struct exec_ctx *ctx, struct tree_state *st, struct tree_frame *f,
                            const struct plan_tree_field *fld)
{
    if (!f->list_open) return put_char(&f->out, ']');
    if (f->list_failed) {
        if ((fld->flags & PLAN_TREE_FIELD_NON_NULL) != 0) f->failed = 1;
        val_builder_close(&f->list);
        f->list_open = 0;
        return put_text(&f->out, "null");
    }
    val_ref text = {0};
    cn_status status = put_char(&f->list, ']');
    if (status == CN_OK) status = val_builder_finish(&f->list, &text);
    if (status == CN_OK) {
        val_builder_keep(&f->list, &text, st->cell);
        status = put_content(ctx, &f->out, &text, false);
        text_release(ctx, &text);
    }
    val_builder_close(&f->list);
    f->list_open = 0;
    return status;
}

static cn_status member_empty(struct exec_ctx *ctx, struct tree_state *st, struct tree_frame *f,
                              const struct plan_tree_field *fld)
{
    if ((fld->flags & PLAN_TREE_FIELD_PER_ROW) != 0) return CN_OK;
    if ((fld->flags & PLAN_TREE_FIELD_NULL_ON_UNBOUND) != 0) return entry_take(ctx, f, true);
    bool list = (fld->flags & PLAN_TREE_FIELD_LIST) != 0;
    if (!list && (fld->flags & PLAN_TREE_FIELD_NON_NULL) != 0) {
        CN_TRY(error_add(ctx, st, msg_null, fld->name));
        f->failed = 1;
    }
    if (f->members > 0) CN_TRY(put_char(&f->out, ','));
    f->members++;
    CN_TRY(put_name_string(ctx, &f->out, fld->name));
    CN_TRY(put_char(&f->out, ':'));
    return put_text(&f->out, list ? "[]" : "null");
}

static cn_status frame_finish(struct exec_ctx *ctx, struct tree_state *st, struct tree_frame *f)
{
    if (f->child_open) {
        plan_ref ref = 0;
        struct plan_tree_field fld;
        CN_TRY(field_at(ctx, f, f->pos, &ref, &fld));
        if (!f->child_skip && (fld.flags & PLAN_TREE_FIELD_LIST) != 0) CN_TRY(list_close(ctx, st, f, &fld));
        f->child_open = 0;
        f->child_skip = 0;
        f->pos++;
    }
    while (f->pos < f->n_fields) {
        plan_ref ref = 0;
        struct plan_tree_field fld;
        CN_TRY(field_at(ctx, f, f->pos, &ref, &fld));
        if (!is_object(&fld)) {
            CN_TRY(entry_take(ctx, f, true));
        } else {
            bool kept = false;
            CN_TRY(field_kept(ctx, &fld, &kept));
            CN_TRY(kept ? member_empty(ctx, st, f, &fld) : entry_skip(ctx, f, &fld));
        }
        f->pos++;
    }
    return CN_OK;
}

static cn_status frame_close(struct exec_ctx *ctx, struct tree_state *st)
{
    struct tree_frame *f = top_frame(st);
    struct tree_frame *parent = f == st->top->frames ? &st->top->below->frames[TREE_LEVELS - 1] : f - 1;
    struct plan_tree_field fld;
    CN_TRY(exec_object_get(ctx, f->field, &fld, sizeof fld));
    bool list = (fld.flags & PLAN_TREE_FIELD_LIST) != 0;
    bool non_null = (fld.flags & PLAN_TREE_FIELD_NON_NULL) != 0;
    CN_TRY(frame_finish(ctx, st, f));
    CN_TRY(put_char(&f->out, '}'));
    struct val_builder *into = list && parent->list_open ? &parent->list : &parent->out;
    if (list && f->index > 0) CN_TRY(put_char(into, ','));
    if (f->failed) {
        if (non_null && !list) parent->failed = 1;
        if (list && parent->list_open) parent->list_failed = 1;
        CN_TRY(put_text(into, "null"));
    } else {
        val_ref text = {0};
        CN_TRY(val_builder_finish(&f->out, &text));
        val_builder_keep(&f->out, &text, st->cell);
        cn_status status = put_content(ctx, into, &text, false);
        text_release(ctx, &text);
        CN_TRY(status);
    }
    frame_release(ctx, f);
    frame_pop(ctx, st);
    return CN_OK;
}

static cn_status walk(struct exec_ctx *ctx, struct tree_state *st, const struct exec_batch *batch, uint32_t row)
{
    for (;;) {
        struct tree_frame *f = top_frame(st);
        if (!f->started) CN_TRY(frame_start(ctx, st, batch, row));
        if (f->pos == f->n_fields) return CN_OK;
        plan_ref ref = 0;
        struct plan_tree_field fld;
        CN_TRY(field_at(ctx, f, f->pos, &ref, &fld));
        if (!is_object(&fld)) {
            CN_TRY(entry_take(ctx, f, true));
            f->pos++;
            continue;
        }
        val_ref key[TREE_KEY_MAX] = {0};
        uint8_t n_key = 0;
        bool present = false;
        CN_TRY(row_key(ctx, st, &fld, batch, row, key, &n_key, &present));
        bool list = (fld.flags & PLAN_TREE_FIELD_LIST) != 0;
        if (f->child_open && f->child_skip) {
            if (present) return CN_OK;
            f->child_open = 0;
            f->child_skip = 0;
            f->pos++;
            continue;
        }
        if (f->child_open) {
            if (!present) {
                if (list) CN_TRY(list_close(ctx, st, f, &fld));
                f->child_open = 0;
                f->pos++;
                continue;
            }
        } else {
            bool kept = false;
            CN_TRY(field_kept(ctx, &fld, &kept));
            if (!kept || present) CN_TRY(entry_skip(ctx, f, &fld));
            if (!kept) {
                if (!present) {
                    f->pos++;
                    continue;
                }
                f->child_open = 1;
                f->child_skip = 1;
                return CN_OK;
            }
            if (!present) {
                CN_TRY(member_empty(ctx, st, f, &fld));
                f->pos++;
                continue;
            }
            CN_TRY(member_open(ctx, f, &fld));
            f->child_open = 1;
            f->items = 0;
        }
        if (!list && f->items > 0) return CN_ERR_INTERNAL;
        CN_TRY(frame_open(ctx, st, ref, fld.children, key, n_key, f->items));
        f->items++;
    }
}

static cn_status consume(struct exec_ctx *ctx, struct tree_state *st, const struct exec_batch *batch, uint32_t row)
{
    uint32_t depth = 0;
    CN_TRY(owned_depth(ctx, st, batch, row, &depth));
    while (st->depth > depth) CN_TRY(frame_close(ctx, st));
    return walk(ctx, st, batch, row);
}

static cn_status tree_build(struct exec_ctx *ctx, struct tree_state *st)
{
    while (st->depth > 1) CN_TRY(frame_close(ctx, st));
    struct tree_frame *root = &st->first.frames[0];
    CN_TRY(frame_finish(ctx, st, root));
    CN_TRY(put_char(&root->out, '}'));
    val_ref root_text = {0}, errors_text = {0};
    CN_TRY(val_builder_finish(&root->out, &root_text));
    val_builder_keep(&root->out, &root_text, root->text);
    if (st->n_errors > 0) {
        CN_TRY(val_builder_finish(&st->errors, &errors_text));
        val_builder_keep(&st->errors, &errors_text, st->cell);
    }
    CN_TRY(val_builder_init(&st->final, &ctx->run, FMT_TAG_STRING));
    st->final_open = 1;
    CN_TRY(put_text(&st->final, "{\"data\":"));
    if (root->failed)
        CN_TRY(put_text(&st->final, "null"));
    else
        CN_TRY(put_content(ctx, &st->final, &root_text, false));
    if (st->n_errors > 0) {
        CN_TRY(put_text(&st->final, ",\"errors\":["));
        CN_TRY(put_content(ctx, &st->final, &errors_text, false));
        CN_TRY(put_char(&st->final, ']'));
    }
    CN_TRY(put_char(&st->final, '}'));
    CN_TRY(val_builder_finish(&st->final, &st->result));
    val_builder_keep(&st->final, &st->result, st->cell);
    text_release(ctx, &root_text);
    text_release(ctx, &errors_text);
    frame_release(ctx, root);
    st->depth = 0;
    if (st->errors_open) val_builder_close(&st->errors);
    st->errors_open = 0;
    return CN_OK;
}

static cn_status tree_open(exec_op *oper, struct exec_ctx *ctx)
{
    struct plan_node node;
    struct plan_construct_tree params;
    CN_TRY(exec_node_get(ctx, oper->node, &node));
    CN_TRY(exec_object_get(ctx, node.params, &params, sizeof params));
    struct tree_priv *priv = (struct tree_priv *)(void *)oper->priv;
    CN_TRY(exec_op_slab(oper, &priv->state));
    struct tree_state *st = priv->state.ptr;
    memset(st, 0, sizeof *st);
    st->top = &st->first;
    return frame_open(ctx, st, 0, params.fields, nullptr, 0, 0);
}

static cn_status tree_push(exec_op *oper, struct exec_batch *input)
{
    struct exec_ctx *ctx = exec_op_ctx(oper);
    struct tree_state *st = tree_of(oper);
    for (uint32_t idx = 0; idx < exec_live_count(input); idx++) {
        uint32_t row = exec_live_row(input, idx);
        CN_TRY(exec_no_retry(consume(ctx, st, input, row))); // it writes as it reads
    }
    return CN_OK;
}

static cn_status tree_finish(exec_op *oper)
{
    struct exec_ctx *ctx = exec_op_ctx(oper);
    struct tree_state *st = tree_of(oper);
    if (st->phase == TREE_DONE) return CN_EOF;
    if (st->phase == TREE_BUILD) {
        if (!st->first.frames[0].started) return CN_ERR_INTERNAL;
        CN_TRY(exec_no_retry(tree_build(ctx, st)));
        st->phase = TREE_EMIT;
    }
    struct exec_batch *out = exec_out(oper);
    CN_TRY(exec_row_begin_or_emit(oper, out));
    cn_status status = exec_batch_cell_set(ctx, out, 0, &st->result);
    if (status != CN_OK) return exec_row_fail(oper, out, status);
    st->result = (val_ref){0};
    CN_TRY(exec_row_end_or_emit(oper, out));
    val_builder_close(&st->final);
    st->final_open = 0;
    st->phase = TREE_DONE;
    return CN_EOF;
}

static void tree_close(exec_op *oper)
{
    struct tree_priv *priv = (struct tree_priv *)(void *)oper->priv;
    struct tree_state *st = priv->state.ptr;
    if (st == nullptr) return;
    struct exec_ctx *ctx = exec_op_ctx(oper);
    while (st->depth != 0) {
        frame_release(ctx, top_frame(st));
        frame_pop(ctx, st);
    }
    if (st->errors_open) val_builder_close(&st->errors);
    if (st->final_open) val_builder_close(&st->final);
    if (st->phase == TREE_EMIT) text_release(ctx, &st->result);
    exec_op_slab_put(oper, priv->state);
    priv->state = (mem_slab){0};
}

const exec_vtab exec_tree_vtab = {tree_open, tree_push, tree_finish, exec_no_park, exec_no_park, tree_close};
