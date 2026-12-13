#include "exec_internal.h"
#include "sort.h"

#include <string.h>

/* SideEffect and cap(): each SideEffect operator keeps its named collection, the values of its expression in row
 * order, in its own slab, linked from the statement's context; cap(name, kind) reads every collection of that name.
 * Gremlin's aggregate and store collect values ("list"); group and groupCount collect [key, value] pairs, which cap
 * reduces by key into a map ("group:<reducer>", "groupCount", and "group[]:<reducer>" when each value is the list of a
 * value traversal's results). */

enum : uint32_t { LANG_GREMLIN = 4 }; /* LANG_GREMLIN, as exec_fn_gremlin.c's bit */

/* A collection outlives its operator: a later stage, or the next call of a sub-plan, reads or adds to it. The statement
 * frees them all when it closes. */
struct exec_effect {
    struct exec_effect *next;
    mem_slab slab;
    plan_ref node;
    plan_ref name;
    uint8_t keep_null;
    /* The values so far: out while rows come, kept once cap read them; the next row copies kept into the other out. */
    struct fn_out outs[2];
    val_ref kept;
    uint8_t current;
    uint8_t open;
    uint8_t has_kept;
};
static_assert(sizeof(struct exec_effect) <= MEM_SLAB_BYTES);

struct effect_priv {
    struct exec_expr expr;
    struct exec_effect *effect;
    uint32_t pos;
    uint32_t appended; /* the rows of the batch whose value was taken */
    uint8_t passing;
    uint16_t kept;
};
static_assert(sizeof(struct effect_priv) <= sizeof(((exec_op *)nullptr)->priv));

static struct effect_priv *priv_of(exec_op *oper)
{
    return (struct effect_priv *)(void *)oper->priv;
}

static cn_status effect_open(exec_op *oper, struct exec_ctx *ctx)
{
    struct effect_priv *priv = priv_of(oper);
    struct plan_node node;
    struct plan_side_effect params;
    CN_TRY(exec_node_get(ctx, oper->node, &node));
    CN_TRY(exec_object_get(ctx, node.params, &params, sizeof params));
    for (struct exec_effect *effect = ctx->effects; effect != nullptr; effect = effect->next)
        if (effect->node == oper->node) priv->effect = effect;
    if (priv->effect == nullptr) {
        mem_slab slab;
        CN_TRY(mem_slab_get(ctx->run.runtime, ctx->run.account, &slab));
        struct exec_effect *effect = slab.ptr;
        *effect = (struct exec_effect){.next = ctx->effects,
                                       .slab = slab,
                                       .node = oper->node,
                                       .name = params.name,
                                       .keep_null = params.keep_null};
        ctx->effects = effect;
        priv->effect = effect;
    }
    return exec_expr_open(&priv->expr, ctx, params.expr);
}

static void item_drop(struct exec_ctx *ctx, const val_ref *item)
{
    if (item->tag == FMT_TAG_LOB_REF) exec_lob_unref(ctx->lobs, (const lob_loc *)(const void *)item->u.raw);
}

/* The collection's value now; it stays valid until the next row is added. */
static cn_status effect_read(struct exec_ctx *ctx, struct exec_effect *effect, val_ref *out)
{
    if (effect->open) {
        CN_TRY(fn_out_keep(&effect->outs[effect->current], &effect->kept));
        effect->open = 0;
        effect->has_kept = 1;
    }
    if (effect->has_kept) {
        *out = effect->kept;
        return CN_OK;
    }
    struct fn_out empty;
    fn_out_init(&empty, ctx, FMT_TAG_LIST);
    return fn_out_end(&empty, out);
}

static cn_status effect_add(struct exec_ctx *ctx, struct exec_effect *effect, const val_ref *value)
{
    // A by() that yields nothing for a traverser (a missing property) leaves the collection as it is, unless
    // ProductiveByStrategy keeps the null.
    if (value->tag == FMT_TAG_NULL && !effect->keep_null) return CN_OK;
    if (!effect->open) {
        // The next out starts with what cap read, so the collection keeps growing after a read.
        uint8_t next = effect->has_kept ? (uint8_t)(1 - effect->current) : effect->current;
        struct fn_out *out = &effect->outs[next];
        fn_out_init(out, ctx, FMT_TAG_LIST);
        if (effect->has_kept) {
            struct fn_iter iter = {0};
            val_ref key, item;
            cn_status status = fn_iter_open(&iter, ctx, &effect->kept);
            while (status == CN_OK && (status = fn_iter_next(&iter, &key, &item)) == CN_OK) {
                status = fn_out_item(out, &item);
                item_drop(ctx, &item);
            }
            fn_iter_close(&iter);
            if (status != CN_EOF) {
                fn_out_close(out);
                return status;
            }
            fn_out_close(&effect->outs[effect->current]);
            item_drop(ctx, &effect->kept);
            effect->has_kept = 0;
        }
        effect->current = next;
        effect->open = 1;
    }
    return fn_out_item(&effect->outs[effect->current], value);
}

/* Each row's value joins the collection, once; the rows pass on unchanged. */
static cn_status effect_push(exec_op *oper, struct exec_batch *batch)
{
    struct effect_priv *priv = priv_of(oper);
    struct exec_ctx *ctx = exec_op_ctx(oper);
    struct exec_effect *effect = priv->effect;
    struct exec_batch *out = exec_out(oper);
    if (priv->pos == 0 && priv->appended == 0) {
        priv->passing = exec_pass_ok(oper, batch);
        priv->kept = 0;
    }
    for (; priv->pos < exec_live_count(batch); priv->pos++) {
        uint32_t row = exec_live_row(batch, priv->pos);
        if (priv->appended == priv->pos) {
            val_ref value;
            CN_TRY(exec_expr_eval(&priv->expr, batch, row, &value));
            CN_TRY(effect_add(ctx, effect, &value));
            priv->appended++;
        }
        if (priv->passing) {
            exec_batch_sel(batch)[priv->kept++] = (uint16_t)row;
            continue;
        }
        CN_TRY(exec_row_begin_or_emit(oper, out));
        cn_status status = exec_copy_cells(ctx, batch, row, out, 0);
        if (status != CN_OK) return exec_row_fail(oper, out, status);
        CN_TRY(exec_row_end_or_emit(oper, out));
    }
    if (priv->passing && priv->kept > 0) {
        batch->n_sel = priv->kept;
        batch->has_sel = 1;
        exec_pass(oper);
    }
    priv->pos = 0;
    priv->appended = 0;
    return CN_OK;
}

static void effect_close(exec_op *oper)
{
    struct effect_priv *priv = priv_of(oper);
    if (priv->effect != nullptr) exec_expr_close(&priv->expr);
    priv->effect = nullptr;
}

void exec_effects_close(struct exec_ctx *ctx)
{
    while (ctx->effects != nullptr) {
        struct exec_effect *effect = ctx->effects;
        ctx->effects = effect->next;
        if (effect->open) fn_out_close(&effect->outs[effect->current]);
        if (effect->has_kept) {
            fn_out_close(&effect->outs[effect->current]);
            item_drop(ctx, &effect->kept);
        }
        mem_slab_put(ctx->run.runtime, ctx->run.account, effect->slab);
    }
}

const exec_vtab exec_side_effect_vtab = {effect_open,  effect_push,    nullptr,     exec_no_park,
                                         exec_no_park, exec_no_shrink, effect_close};

/* cap() */

/* Whether the plan name record is the string value text. */
static cn_status name_is(struct exec_ctx *ctx, plan_ref name_ref, const val_ref *text, bool *out)
{
    struct plan_name name;
    CN_TRY(exec_object_get(ctx, name_ref, &name, sizeof name));
    val_ref value = {.tag = FMT_TAG_STRING};
    void *pinned = nullptr;
    CN_TRY(plan_arena_pin(ctx->arena, name.bytes, &pinned));
    if (name.is_lob) {
        value.tag = FMT_TAG_LOB_REF;
        memcpy(value.u.raw, pinned, sizeof(lob_loc));
    } else {
        value.u.s = (cn_slice){pinned, name.len};
    }
    int8_t ord = 0;
    uint8_t rel = 0;
    cn_status status = val_compare(&value, text, VAL_CMP_CYPHER, ctx->vals, &ord, &rel);
    plan_arena_unpin(ctx->arena, name.bytes);
    *out = status == CN_OK && ord == 0;
    return status;
}

/* The key and value of a [key, value] pair; both borrow the pair. */
static cn_status pair_get(struct exec_ctx *ctx, const val_ref *pair, val_ref *key, val_ref *value)
{
    struct fn_iter iter = {0};
    val_ref unused;
    cn_status status = fn_iter_open(&iter, ctx, pair);
    if (status == CN_OK) status = fn_iter_next(&iter, &unused, key);
    if (status == CN_OK) status = fn_iter_next(&iter, &unused, value);
    fn_iter_close(&iter);
    return status == CN_EOF ? CN_ERR_INTERNAL : status;
}

static cn_status agg_of(struct exec_ctx *ctx, const char *name, uint32_t argc, const struct exec_agg_vtab **out)
{
    const struct func_entry *entry = nullptr;
    CN_TRY(exec_func_find(ctx->funcs, LANG_GREMLIN, (cn_slice){(const uint8_t *)name, strlen(name)}, argc, &entry));
    if (entry->kind != FUNC_AGGREGATE && entry->kind != FUNC_AGGREGATE_COLLECTING) return CN_ERR_INTERNAL;
    *out = entry->impl;
    return CN_OK;
}

/* exec_func_bytes gives bytes at any address: n of them where a state may lie. */
static cn_status state_bytes(struct exec_ctx *ctx, uint32_t n, uint8_t **out)
{
    const uintptr_t mask = alignof(max_align_t) - 1;
    CN_TRY(exec_func_bytes(ctx, n + (uint32_t)mask, out));
    *out += (0 - (uintptr_t)*out) & mask;
    return CN_OK;
}

/* One pair's value into the reduction, or each item of it when the values are lists. */
static cn_status reduce_step(struct exec_ctx *ctx, const struct exec_agg_vtab *reduce, uint8_t *state,
                             const val_ref *value, bool lists)
{
    if (!lists) return reduce->step(ctx, state, value, 1);
    struct fn_iter iter = {0};
    val_ref unused, item;
    cn_status status = fn_iter_open(&iter, ctx, value);
    while (status == CN_OK && (status = fn_iter_next(&iter, &unused, &item)) == CN_OK) {
        status = reduce->step(ctx, state, &item, 1);
        item_drop(ctx, &item);
    }
    fn_iter_close(&iter);
    return status == CN_EOF ? CN_OK : status;
}

/* The pairs' values reduced per key by reducer, as a map: a key's first pair starts a scan of the later ones. */
static cn_status group_map(struct exec_ctx *ctx, const val_ref *pairs, const char *reducer, bool lists, val_ref *out)
{
    const struct exec_agg_vtab *group = nullptr, *reduce = nullptr;
    CN_TRY(agg_of(ctx, "group", 2, &group));
    CN_TRY(agg_of(ctx, reducer, 1, &reduce));
    uint8_t *map_state = nullptr, *state = nullptr;
    CN_TRY(state_bytes(ctx, 2 * SORT_COMBINE_MAX, &map_state));
    state = map_state + SORT_COMBINE_MAX;
    group->init(ctx, map_state);
    struct fn_iter outer = {0};
    val_ref unused, pair;
    cn_status status = fn_iter_open(&outer, ctx, pairs);
    for (uint64_t i = 0; status == CN_OK && (status = fn_iter_next(&outer, &unused, &pair)) == CN_OK; i++) {
        val_ref key, value;
        status = pair_get(ctx, &pair, &key, &value);
        // Skip a key an earlier pair has.
        struct fn_iter inner = {0};
        val_ref other, other_key, other_value;
        bool seen = false;
        if (status == CN_OK) status = fn_iter_open(&inner, ctx, pairs);
        for (uint64_t j = 0; status == CN_OK && j < i && !seen; j++) {
            status = fn_iter_next(&inner, &unused, &other);
            if (status == CN_OK) status = pair_get(ctx, &other, &other_key, &other_value);
            int8_t ord = 0;
            uint8_t rel = 0;
            if (status == CN_OK) status = val_compare(&key, &other_key, VAL_CMP_GREMLIN, ctx->vals, &ord, &rel);
            seen = status == CN_OK && ord == 0;
            item_drop(ctx, &other);
        }
        fn_iter_close(&inner);
        if (status == CN_OK && !seen) {
            reduce->init(ctx, state);
            status = reduce_step(ctx, reduce, state, &value, lists);
            if (status == CN_OK) status = fn_iter_open(&inner, ctx, pairs);
            for (uint64_t j = 0; status == CN_OK && j <= i; j++) {
                status = fn_iter_next(&inner, &unused, &other);
                if (status == CN_OK) item_drop(ctx, &other);
            }
            while (status == CN_OK && (status = fn_iter_next(&inner, &unused, &other)) == CN_OK) {
                int8_t ord = 0;
                uint8_t rel = 0;
                status = pair_get(ctx, &other, &other_key, &other_value);
                if (status == CN_OK) status = val_compare(&key, &other_key, VAL_CMP_GREMLIN, ctx->vals, &ord, &rel);
                if (status == CN_OK && ord == 0) status = reduce_step(ctx, reduce, state, &other_value, lists);
                item_drop(ctx, &other);
            }
            fn_iter_close(&inner);
            if (status == CN_EOF) status = CN_OK;
            val_ref reduced = {.tag = FMT_TAG_NULL};
            if (status == CN_OK) status = reduce->finalize(ctx, state, &reduced);
            const val_ref entry[2] = {key, reduced};
            if (status == CN_OK) status = group->step(ctx, map_state, entry, 2);
            item_drop(ctx, &reduced); /* the map holds a copy */
            if (reduce->close != nullptr) reduce->close(ctx, state);
        }
        item_drop(ctx, &pair);
    }
    fn_iter_close(&outer);
    if (status == CN_EOF) status = group->finalize(ctx, map_state, out);
    if (group->close != nullptr) group->close(ctx, map_state);
    return status;
}

/* The relationships of a subgraph collection, each once, in the order first seen. */
static cn_status distinct_list(struct exec_ctx *ctx, const val_ref *values, val_ref *out)
{
    uint8_t *bytes = nullptr;
    CN_TRY(state_bytes(ctx, sizeof(struct fn_out), &bytes));
    struct fn_out *kept = (struct fn_out *)(void *)bytes;
    fn_out_init(kept, ctx, FMT_TAG_LIST);
    struct fn_iter outer = {0};
    val_ref unused, item;
    cn_status status = fn_iter_open(&outer, ctx, values);
    for (uint64_t i = 0; status == CN_OK && (status = fn_iter_next(&outer, &unused, &item)) == CN_OK; i++) {
        struct fn_iter inner = {0};
        val_ref other;
        bool seen = false;
        status = fn_iter_open(&inner, ctx, values);
        for (uint64_t j = 0; status == CN_OK && j < i && !seen; j++) {
            status = fn_iter_next(&inner, &unused, &other);
            int8_t ord = 0;
            uint8_t rel = 0;
            if (status == CN_OK) status = val_compare(&item, &other, VAL_CMP_CYPHER, ctx->vals, &ord, &rel);
            seen = status == CN_OK && ord == 0;
            item_drop(ctx, &other);
        }
        fn_iter_close(&inner);
        if (status == CN_OK && !seen) status = fn_out_item(kept, &item);
        item_drop(ctx, &item);
    }
    fn_iter_close(&outer);
    if (status == CN_EOF) return fn_out_end(kept, out);
    fn_out_close(kept);
    return status;
}

/* cap(name, kind): every collection named name, its values in order, or for a group kind the map of them. */
static cn_status fn_cap(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    if (args[1].tag != FMT_TAG_STRING) return CN_ERR_INTERNAL;
    cn_slice kind = args[1].u.s;
    struct exec_effect *found = nullptr;
    uint32_t n_found = 0;
    for (struct exec_effect *effect = ctx->effects; effect != nullptr; effect = effect->next) {
        bool same = false;
        CN_TRY(name_is(ctx, effect->name, &args[0], &same));
        if (!same) continue;
        found = effect;
        n_found++;
    }
    val_ref values = {.tag = FMT_TAG_NULL};
    if (n_found <= 1) {
        if (found != nullptr) CN_TRY(effect_read(ctx, found, &values));
        else CN_TRY(effect_read(ctx, &(struct exec_effect){0}, &values));
    } else {
        // Several steps fill one name: their values, the steps in plan order.
        uint8_t *bytes = nullptr;
        CN_TRY(state_bytes(ctx, sizeof(struct fn_out), &bytes));
        struct fn_out *all = (struct fn_out *)(void *)bytes;
        fn_out_init(all, ctx, FMT_TAG_LIST);
        cn_status status = CN_OK;
        for (struct exec_effect *effect = ctx->effects; effect != nullptr && status == CN_OK; effect = effect->next) {
            bool same = false;
            status = name_is(ctx, effect->name, &args[0], &same);
            if (status != CN_OK || !same) continue;
            val_ref part, unused, item;
            struct fn_iter iter = {0};
            status = effect_read(ctx, effect, &part);
            if (status == CN_OK) status = fn_iter_open(&iter, ctx, &part);
            while (status == CN_OK && (status = fn_iter_next(&iter, &unused, &item)) == CN_OK) {
                status = fn_out_item(all, &item);
                item_drop(ctx, &item);
            }
            fn_iter_close(&iter);
            if (status == CN_EOF) status = CN_OK;
        }
        if (status != CN_OK) {
            fn_out_close(all);
            return status;
        }
        CN_TRY(fn_out_end(all, &values));
    }
    if (kind.len == 4 && memcmp(kind.ptr, "list", 4) == 0) {
        // The collection keeps its own reference; the caller's evaluation counts the one it is given.
        if (n_found == 1 && values.tag == FMT_TAG_LOB_REF)
            CN_TRY(exec_lob_ref(ctx->lobs, (const lob_loc *)(const void *)values.u.raw));
        *out = values;
        return CN_OK;
    }
    if (kind.len == 10 && memcmp(kind.ptr, "groupCount", 10) == 0) return group_map(ctx, &values, "count", false, out);
    bool lists = kind.len > 8 && memcmp(kind.ptr, "group[]:", 8) == 0;
    if (lists || (kind.len > 6 && memcmp(kind.ptr, "group:", 6) == 0)) {
        const size_t skip = lists ? 8 : 6;
        char reducer[16];
        if (kind.len - skip >= sizeof reducer) return CN_ERR_INTERNAL;
        memcpy(reducer, kind.ptr + skip, kind.len - skip);
        reducer[kind.len - skip] = '\0';
        return group_map(ctx, &values, reducer, lists, out);
    }
    if (kind.len == 8 && memcmp(kind.ptr, "subgraph", 8) == 0) return distinct_list(ctx, &values, out);
    if (kind.len != 4 || memcmp(kind.ptr, "tree", 4) != 0) return CN_ERR_INTERNAL;
    const struct func_entry *tree = nullptr;
    CN_TRY(exec_func_find(ctx->funcs, LANG_GREMLIN, kind, 1, &tree));
    return ((exec_func_fn *)(uintptr_t)tree->impl)(ctx, &values, 1, out);
}

static const struct func_entry rows[] = {
    {.name = "cap",
     .impl = (const void *)(uintptr_t)fn_cap,
     .name_len = 3,
     .langs = 1u << LANG_GREMLIN,
     .arg_types = {1u << FMT_TAG_STRING},
     .result_types = 1u << FMT_TAG_LIST | 1u << FMT_TAG_MAP | 1u << FMT_TAG_VALUE_MAP,
     .argc_min = 2,
     .argc_max = 2,
     .kind = FUNC_SCALAR,
     .error_rule = FUNC_ERR_ON_ARGUMENT,
     .side_effect = FUNC_FX_READS},
};

const struct func_entry *exec_effect_rows(uint32_t *n)
{
    *n = sizeof rows / sizeof rows[0];
    return rows;
}
