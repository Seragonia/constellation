#include "exec_internal.h"

#include <string.h>

/* Gremlin by() modulators over the items of one value: order(local), path().by() and format(). The lowering passes each
 * by() as a selector: a property key, "" for the item itself, or "~id", "~label", "~key", "~value", "~keys" or
 * "~values" for a token. For order(local) it also passes an order: "asc", "desc" or "shuffle". */

enum : uint32_t { LANG_GREMLIN = 4 };

static bool word_is(const val_ref *value, const char *word)
{
    size_t len = strlen(word);
    return value->tag == FMT_TAG_STRING && value->u.s.len == len && memcmp(value->u.s.ptr, word, len) == 0;
}

static cn_status call_entry(struct exec_ctx *ctx, const char *name, const val_ref *args, uint32_t n, val_ref *out)
{
    const struct func_entry *entry = nullptr;
    CN_TRY(exec_func_find(ctx->funcs, LANG_GREMLIN, (cn_slice){(const uint8_t *)name, strlen(name)}, n, &entry));
    return ((exec_func_fn *)(uintptr_t)entry->impl)(ctx, args, n, out);
}

/* A value that stays valid while the evaluation runs: an inline item of a large list lives in the reader's window. */
static cn_status item_keep(struct exec_ctx *ctx, const val_ref *item, bool borrowed, val_ref *out)
{
    if (borrowed || item->tag == FMT_TAG_LOB_REF) {
        *out = *item;
        return CN_OK;
    }
    struct fn_enc_sink enc = {{fn_enc_write}, 0, {0}};
    CN_TRY(val_encode(item, &enc.base));
    uint8_t *bytes = nullptr;
    CN_TRY(exec_func_bytes(ctx, enc.len, &bytes));
    memcpy(bytes, enc.bytes, enc.len);
    base_cursor cur = {bytes, bytes + enc.len};
    return val_decode(&cur, out) ? CN_OK : CN_ERR_INTERNAL;
}

/* The key or the value of a single-entry map. A token key sorts by its name, as TinkerPop's T.id and T.label do. */
cn_status fn_entry_part(struct exec_ctx *ctx, const val_ref *entry, bool keys, bool token, val_ref *out)
{
    struct fn_iter iter = {0};
    val_ref key, value;
    CN_TRY(fn_iter_open(&iter, ctx, entry));
    cn_status status = fn_iter_next(&iter, &key, &value);
    if (status == CN_OK && !keys) {
        status = item_keep(ctx, &value, false, out);
    } else if (status == CN_OK && token && (word_is(&key, "~id") || word_is(&key, "~label"))) {
        const char *name = word_is(&key, "~id") ? "id" : "label";
        *out = (val_ref){.tag = FMT_TAG_STRING, .u.s = {.ptr = (const uint8_t *)name, .len = strlen(name)}};
    } else if (status == CN_OK) {
        status = item_keep(ctx, &key, false, out);
    }
    if (!keys || status != CN_OK) fn_item_drop(ctx, &key);
    if (keys || status != CN_OK) fn_item_drop(ctx, &value);
    fn_iter_close(&iter);
    return status == CN_EOF ? CN_OK : status;
}

/* What by(key) gives on an item, as TinkerPop's ValueTraversal: a map gives null for a key it lacks, and an element
 * nothing (unbound) for a property it lacks; a property stored as null is a value. */
cn_status fn_item_prop(struct exec_ctx *ctx, const val_ref *item, const val_ref *selector, val_ref *out)
{
    const uint8_t tag = fn_tag(item);
    const bool element = tag == FMT_TAG_NODE || tag == FMT_TAG_RELATIONSHIP;
    *out = (val_ref){.tag = fn_is_null(item) || tag == FMT_TAG_MAP ? FMT_TAG_NULL : FMT_TAG_UNBOUND};
    if (!element && tag != FMT_TAG_MAP) return CN_OK;
    val_ref found = {.tag = FMT_TAG_NULL};
    if (element) {
        const val_ref call[2] = {*item, *selector};
        CN_TRY(call_entry(ctx, "values", call, 2, &found));
    } else {
        found = *item;
    }
    // A map's entry or a property list's first value; the entries of a large map are read in its own window.
    struct fn_iter iter = {0};
    val_ref key, value;
    cn_status status = fn_iter_open(&iter, ctx, &found);
    bool large = found.tag == FMT_TAG_LOB_REF;
    while (status == CN_OK && (status = fn_iter_next(&iter, &key, &value)) == CN_OK) {
        int8_t ord = 0;
        uint8_t rel = 0;
        bool hit = element;
        if (!element) {
            status = val_compare(&key, selector, VAL_CMP_GREMLIN, ctx->vals, &ord, &rel);
            hit = status == CN_OK && ord == 0;
            fn_item_drop(ctx, &key);
        }
        if (hit) {
            status = item_keep(ctx, &value, !large, out);
            break;
        }
        fn_item_drop(ctx, &value);
    }
    fn_iter_close(&iter);
    if (element) fn_item_drop(ctx, &found);
    return status == CN_EOF ? CN_OK : status;
}

/* The value selector selects from the item; unbound if the item has none. */
static cn_status item_key(struct exec_ctx *ctx, const val_ref *item, const val_ref *selector, val_ref *out)
{
    *out = (val_ref){.tag = fn_is_null(item) ? FMT_TAG_NULL : FMT_TAG_UNBOUND};
    uint8_t tag = fn_tag(item);
    bool element = tag == FMT_TAG_NODE || tag == FMT_TAG_RELATIONSHIP;
    if (word_is(selector, "")) {
        *out = *item;
        return CN_OK;
    }
    if (word_is(selector, "~id")) return element ? call_entry(ctx, "id", item, 1, out) : CN_OK;
    if (word_is(selector, "~label")) return element ? call_entry(ctx, "label", item, 1, out) : CN_OK;
    if (word_is(selector, "~key")) return tag == FMT_TAG_PROPERTY ? call_entry(ctx, "key", item, 1, out) : CN_OK;
    if (word_is(selector, "~value")) return tag == FMT_TAG_PROPERTY ? call_entry(ctx, "value", item, 1, out) : CN_OK;
    if (tag == FMT_TAG_MAP || tag == FMT_TAG_VALUE_MAP) {
        if (word_is(selector, "~keys")) return fn_entry_part(ctx, item, true, true, out);
        if (word_is(selector, "~values")) return fn_entry_part(ctx, item, false, true, out);
    }
    return fn_item_prop(ctx, item, selector, out);
}

static cn_status order_sequence(struct exec_ctx *ctx, const val_ref *source, const val_ref *args, uint32_t n,
                                val_ref *out);

/* A map is stored in canonical key order. Steps that consume entries need the iteration order preserved separately. */
static cn_status fn_order_entries(struct exec_ctx *ctx, const val_ref *args, uint32_t n, val_ref *out)
{
    uint8_t tag = fn_tag(&args[0]);
    if (tag == FMT_TAG_MAP || tag == FMT_TAG_VALUE_MAP) {
        val_ref entries;
        CN_TRY(call_entry(ctx, "unfold", args, 1, &entries));
        return order_sequence(ctx, &entries, args, n, out);
    }
    if (tag == FMT_TAG_LIST || tag == FMT_TAG_SET) return order_sequence(ctx, &args[0], args, n, out);
    *out = args[0];
    return CN_OK;
}

static cn_status fn_order_local(struct exec_ctx *ctx, const val_ref *args, uint32_t n, val_ref *out)
{
    if (fn_tag(&args[0]) == FMT_TAG_MAP || fn_tag(&args[0]) == FMT_TAG_VALUE_MAP) {
        *out = args[0];
        return CN_OK;
    }
    return fn_order_entries(ctx, args, n, out);
}

static cn_status order_sequence(struct exec_ctx *ctx, const val_ref *source, const val_ref *args, uint32_t n,
                                val_ref *out)
{
    const uint32_t k = (n - 1) / 2;
    struct fn_iter iter = {0};
    val_ref unused, item;
    CN_TRY(fn_iter_open(&iter, ctx, source));
    const uint64_t count = iter.count;
    const uint64_t want = count * (1 + k) * sizeof(val_ref) + alignof(val_ref);
    uint8_t *raw = nullptr;
    cn_status status = exec_func_bytes(ctx, want > UINT32_MAX ? UINT32_MAX : (uint32_t)want, &raw);
    if (status != CN_OK) {
        fn_iter_close(&iter);
        return status;
    }
    val_ref *items =
        (val_ref *)(void *)(raw + (alignof(val_ref) - (uintptr_t)raw % alignof(val_ref)) % alignof(val_ref));
    val_ref *keys = items + count;
    const bool borrowed = source->tag != FMT_TAG_LOB_REF;
    uint64_t filled = 0;
    while (status == CN_OK && filled < count && (status = fn_iter_next(&iter, &unused, &item)) == CN_OK) {
        status = item_keep(ctx, &item, borrowed, &items[filled]);
        // An item whose by() key is missing is left out, just as TinkerPop's order(local) drops it.
        bool absent = false;
        for (uint32_t j = 0; status == CN_OK && j < k; j++) {
            val_ref *key = &keys[filled * k + j];
            if (word_is(&args[2 + 2 * j], "shuffle"))
                *key = (val_ref){.tag = FMT_TAG_INTEGER, .u.i = (int64_t)(fn_rand_u64(ctx) >> 1)};
            else
                status = item_key(ctx, &items[filled], &args[1 + 2 * j], key);
            absent = absent || (status == CN_OK && key->tag == FMT_TAG_UNBOUND);
        }
        if (status == CN_OK && absent) {
            if (!borrowed) fn_item_drop(ctx, &items[filled]);
            for (uint32_t j = 0; j < k; j++)
                if (!word_is(&args[1 + 2 * j], "")) fn_item_drop(ctx, &keys[filled * k + j]);
        } else if (status == CN_OK) {
            filled++;
        }
    }
    fn_iter_close(&iter);
    if (status == CN_EOF) status = CN_OK;
    // Insertion sort: it is stable, and the keys are already in memory.
    for (uint64_t i = 1; status == CN_OK && i < filled; i++)
        for (uint64_t at = i; status == CN_OK && at > 0; at--) {
            int8_t ord = 0;
            for (uint32_t j = 0; status == CN_OK && j < k && ord == 0; j++) {
                uint8_t rel = 0;
                status =
                    val_compare(&keys[(at - 1) * k + j], &keys[at * k + j], VAL_CMP_GREMLIN, ctx->vals, &ord, &rel);
                if (word_is(&args[2 + 2 * j], "desc")) ord = (int8_t)-ord;
            }
            if (status != CN_OK || ord <= 0) break;
            const val_ref swap = items[at];
            items[at] = items[at - 1];
            items[at - 1] = swap;
            for (uint32_t j = 0; j < k; j++) {
                const val_ref key = keys[at * k + j];
                keys[at * k + j] = keys[(at - 1) * k + j];
                keys[(at - 1) * k + j] = key;
            }
        }
    struct fn_out result;
    fn_out_init(&result, ctx, FMT_TAG_LIST);
    for (uint64_t i = 0; status == CN_OK && i < filled; i++) status = fn_out_item(&result, &items[i]);
    for (uint64_t i = 0; i < filled; i++) {
        if (!borrowed) fn_item_drop(ctx, &items[i]);
        for (uint32_t j = 0; j < k; j++)
            if (!word_is(&args[1 + 2 * j], "")) fn_item_drop(ctx, &keys[i * k + j]); // "" is the item itself
    }
    if (status == CN_OK) return fn_out_end(&result, out);
    fn_out_close(&result);
    return status;
}

/* path:by(path, selector, ...): passes each item through the selectors in turn. The result is null when an item has no
 * such value; the lowering filters it out, as TinkerPop drops a traverser whose by() yields nothing. */
static cn_status project_path(struct exec_ctx *ctx, const val_ref *args, uint32_t n, bool tree, val_ref *out)
{
    struct fn_iter iter = {0};
    val_ref unused, item;
    CN_TRY(fn_iter_open(&iter, ctx, &args[0]));
    struct fn_out result;
    fn_out_init(&result, ctx, FMT_TAG_LIST);
    cn_status status = CN_OK;
    bool missing = false;
    for (uint64_t i = 0; !missing && status == CN_OK && (status = fn_iter_next(&iter, &unused, &item)) == CN_OK; i++) {
        val_ref key;
        const val_ref *selector = &args[1 + i % (n - 1)];
        status = item_key(ctx, &item, selector, &key);
        missing = status == CN_OK && key.tag == FMT_TAG_UNBOUND;
        if (status == CN_OK && !missing) status = fn_out_item(&result, &key);
        if (tree) missing = false;
        if (status == CN_OK && !word_is(selector, "")) fn_item_drop(ctx, &key);
        fn_item_drop(ctx, &item);
    }
    fn_iter_close(&iter);
    if (status == CN_EOF) status = CN_OK;
    if (status != CN_OK || missing) {
        fn_out_close(&result);
        *out = (val_ref){.tag = FMT_TAG_NULL};
        return status;
    }
    return fn_out_end(&result, out);
}

static cn_status fn_path_by(struct exec_ctx *ctx, const val_ref *args, uint32_t n, val_ref *out)
{
    return project_path(ctx, args, n, false, out);
}

static cn_status fn_tree_by(struct exec_ctx *ctx, const val_ref *args, uint32_t n, val_ref *out)
{
    return project_path(ctx, args, n, true, out);
}

struct out_sink {
    struct val_sink base;
    struct fn_out *out;
};

static cn_status out_write(struct val_sink *sink, const uint8_t *bytes, uint32_t n)
{
    return fn_out_add(((struct out_sink *)(void *)sink)->out, bytes, n);
}

/* Writes a value's text to out: a string as it is, a scalar as val_text prints it. */
static cn_status text_into(struct exec_ctx *ctx, struct fn_out *out, const val_ref *value)
{
    if (fn_tag(value) == FMT_TAG_STRING) {
        struct fn_text text;
        CN_TRY(fn_text_open(&text, ctx, value));
        return fn_text_copy(out, &text, 0, text.len);
    }
    struct out_sink sink = {{out_write}, out};
    cn_status status = val_text(value, VAL_TEXT_PLAIN, &sink.base);
    return status == CN_ERR_TYPE ? fn_type_error(ctx) : status;
}

/* The value called name: the element's property or the map's key, otherwise the value of the step label. */
static cn_status format_var(struct exec_ctx *ctx, const val_ref *current, const val_ref *labels, const val_ref *name,
                            val_ref *out)
{
    CN_TRY(item_key(ctx, current, name, out));
    if (!fn_is_null(out) || fn_tag(labels) != FMT_TAG_MAP) return CN_OK;
    return item_key(ctx, labels, name, out);
}

/* format(current, text, labels, by...): %{name} is resolved by format_var, and each %{_} takes the next by() value. The
 * result is null, which the lowering filters out, when a name has no value. */
static cn_status fn_format(struct exec_ctx *ctx, const val_ref *args, uint32_t n, val_ref *out)
{
    struct fn_text text;
    CN_TRY(fn_text_open(&text, ctx, &args[1]));
    struct fn_out result;
    fn_out_init(&result, ctx, FMT_TAG_STRING);
    cn_status status = CN_OK;
    bool missing = false;
    uint64_t copied = 0, nth = 0;
    for (uint64_t at = 0; status == CN_OK && !missing && at + 1 < text.len; at++) {
        uint8_t head[2];
        status = fn_text_at(&text, at, head, 2);
        if (status != CN_OK || head[0] != '%' || head[1] != '{') continue;
        uint64_t end = at + 2;
        uint8_t byte = 0;
        while (status == CN_OK && end < text.len && (status = fn_text_at(&text, end, &byte, 1)) == CN_OK && byte != '}')
            end++;
        if (status != CN_OK || end >= text.len) break;
        val_ref name, value = {.tag = FMT_TAG_NULL};
        status = fn_text_piece(ctx, &text, at + 2, end, &name);
        if (status == CN_OK && word_is(&name, "_")) {
            if (n > 3) value = args[3 + nth++ % (n - 3)];
        } else if (status == CN_OK) {
            status = format_var(ctx, &args[0], &args[2], &name, &value);
        }
        missing = status == CN_OK && fn_is_null(&value);
        if (status == CN_OK && !missing) status = fn_text_copy(&result, &text, copied, at);
        if (status == CN_OK && !missing) status = text_into(ctx, &result, &value);
        copied = end + 1;
        at = end;
    }
    if (status == CN_OK && !missing) status = fn_text_copy(&result, &text, copied, text.len);
    if (status != CN_OK || missing) {
        fn_out_close(&result);
        *out = (val_ref){.tag = FMT_TAG_NULL};
        return status;
    }
    return fn_out_end(&result, out);
}

#define ROW(fname, fn, low, arg0, result, bits)                                                                        \
    {.name = (fname),                                                                                                  \
     .impl = (const void *)(uintptr_t)(fn),                                                                            \
     .name_len = sizeof(fname) - 1,                                                                                    \
     .langs = 1u << LANG_GREMLIN,                                                                                      \
     .arg_types = {(arg0)},                                                                                            \
     .result_types = (result) | 1u << FMT_TAG_NULL,                                                                    \
     .argc_min = (low),                                                                                                \
     .argc_max = UINT16_MAX,                                                                                           \
     .kind = FUNC_SCALAR,                                                                                              \
     .error_rule = FUNC_ERR_ON_ARGUMENT,                                                                               \
     .flags = (bits)}

static const struct func_entry rows[] = {
    ROW("order:local", fn_order_local, 1, PLAN_TYPE_ANY_TAGS, PLAN_TYPE_ANY_TAGS, FUNC_NULL_IN_NULL_OUT),
    ROW("order:entries", fn_order_entries, 1, PLAN_TYPE_ANY_TAGS, PLAN_TYPE_ANY_TAGS, FUNC_NULL_IN_NULL_OUT),
    ROW("format", fn_format, 3, PLAN_TYPE_ANY_TAGS, 1u << FMT_TAG_STRING, FUNC_DETERMINISTIC),
    ROW("path:by", fn_path_by, 2, 1u << FMT_TAG_LIST | 1u << FMT_TAG_PATH, 1u << FMT_TAG_LIST,
        FUNC_DETERMINISTIC | FUNC_NULL_IN_NULL_OUT),
    ROW("tree:by", fn_tree_by, 2, 1u << FMT_TAG_LIST, 1u << FMT_TAG_LIST, FUNC_DETERMINISTIC | FUNC_NULL_IN_NULL_OUT),
};

const struct func_entry *exec_fn_gby_rows(uint32_t *n)
{
    *n = sizeof rows / sizeof rows[0];
    return rows;
}
