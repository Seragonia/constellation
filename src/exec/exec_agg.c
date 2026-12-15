#include "exec_internal.h"
#include "pc.h"
#include "sort.h"

/* Aggregate over input ordered on the group key: one state per aggregate, emitted when the key changes and at the end.
 * The previous row's key values and the arguments of DISTINCT aggregates sit in a one-row batch, so a group change
 * and a repeated distinct argument are both a comparison with the row before. */

enum : uint32_t { CHUNK = 512 };
enum : uint8_t { AT_KEYS, AT_STEP, AT_REMEMBER };
enum : uint8_t { FIN_LAST, FIN_DONE };

/* One aggregate's run-time record, an arena object. */
struct agg_item {
    const struct exec_agg_vtab *vt;
    const struct func_entry *entry; /* the registry entry vt came from: ctx->entry around its calls */
    plan_ref args; /* compiled argument expressions */
    struct exec_expr filter;
    uint32_t n_args;
    uint32_t n_value; /* the arguments a fanout row's VALUE holds; the constants after them are evaluated again */
    uint32_t state_off; /* bytes into the state slab, or chunks into the paged states */
    uint32_t prev_col;  /* the first column of its arguments in the previous row, for DISTINCT */
    uint32_t fixed_off; /* bytes into a fanout row's STATE; UINT32_MAX for a collecting item */
    uint32_t n_order;
    plan_ref order; /* compiled order_by expressions */
    plan_ref order_specs;
    uint8_t distinct;
    uint8_t has_filter;
    uint8_t empty_result;
};

struct agg_priv {
    mem_slab states;       /* the states, while they fit one slab */
    mem_slab prev;         /* the previous row: key values, then distinct arguments */
    mem_slab args;         /* argument values of aggregates of more than one argument */
    struct pc_array paged; /* states past one slab, CHUNK bytes per element */
    uint8_t image[TMP_SAVED_BYTES];
    plan_ref keys;
    plan_ref items;
    uint64_t rows;
    uint64_t fixed_done; /* bit i: item i was stepped over the whole batch by step_fixed */
    uint32_t n_keys, n_items, n_prev, states_bytes, pos, item;
    uint32_t cache_off; /* the cache's offset in the states slab, when cached */
    uint8_t mode, at, same, is_paged, paged_open, parked, has_image, args_slab, opened, live, fanout, cached;
};
static_assert(sizeof(struct agg_priv) <= sizeof(((exec_op *)nullptr)->priv));

static struct agg_priv *priv_of(exec_op *oper)
{
    return (struct agg_priv *)(void *)oper->priv;
}

/* Each plan object a row reads, copied once into the states slab past the states: a row then pins no arena page. Items
 * with more arguments than it holds read the rest from the arena. */
enum : uint32_t { AGG_ARGS_CACHED = 2 };
struct agg_cached {
    struct agg_item item;
    struct exec_expr arg[AGG_ARGS_CACHED];
    uint32_t arg_col[AGG_ARGS_CACHED];
};

static const struct exec_expr *cached_keys(const struct agg_priv *agg)
{
    return (const struct exec_expr *)(const void *)((const uint8_t *)agg->states.ptr + agg->cache_off);
}

static const struct agg_cached *cached_item(const struct agg_priv *agg, uint32_t idx)
{
    return (const struct agg_cached *)(const void *)(cached_keys(agg) + agg->n_keys) + idx;
}

static cn_status item_get(struct exec_ctx *ctx, const struct agg_priv *agg, uint32_t idx, struct agg_item *out)
{
    if (agg->cached) {
        *out = cached_item(agg, idx)->item;
        return CN_OK;
    }
    plan_ref ref = 0;
    CN_TRY(plan_list_get(ctx->arena, agg->items, idx, &ref));
    return exec_object_get(ctx, ref, out, sizeof *out);
}

/* Key i of row, from its cached program when there is one. */
static cn_status key_eval(struct exec_ctx *ctx, const struct agg_priv *agg, uint32_t i, const struct exec_batch *batch,
                          uint32_t row, val_ref *out)
{
    if (!agg->cached) return exec_exprs_eval(ctx, agg->keys, i, batch, row, out);
    struct exec_expr program = cached_keys(agg)[i];
    return exec_expr_eval(&program, batch, row, out);
}

/* Whether a cache of n_keys programs and n_items items fits one slab from off on. */
static bool cache_fits(uint32_t off, uint32_t n_keys, uint32_t n_items)
{
    const uint64_t need =
        off + (uint64_t)n_keys * sizeof(struct exec_expr) + (uint64_t)n_items * sizeof(struct agg_cached);
    return need <= MEM_SLAB_BYTES;
}

/* The keys' programs, then each item with its argument programs, copied into dst, a slab that cache_fits. */
static cn_status cache_fill(struct exec_ctx *ctx, plan_ref keys, uint32_t n_keys, plan_ref items, uint32_t n_items,
                            uint8_t *dst)
{
    struct exec_expr *progs = (struct exec_expr *)(void *)dst;
    for (uint32_t i = 0; i < n_keys; i++) {
        plan_ref ref = 0;
        CN_TRY(plan_list_get(ctx->arena, keys, i, &ref));
        CN_TRY(exec_object_get(ctx, ref, &progs[i], sizeof progs[i]));
    }
    struct agg_cached *cached = (struct agg_cached *)(void *)(progs + n_keys);
    for (uint32_t i = 0; i < n_items; i++) {
        plan_ref ref = 0;
        CN_TRY(plan_list_get(ctx->arena, items, i, &ref));
        CN_TRY(exec_object_get(ctx, ref, &cached[i].item, sizeof cached[i].item));
        for (uint32_t a = 0; a < cached[i].item.n_args && a < AGG_ARGS_CACHED; a++) {
            plan_ref arg = 0;
            CN_TRY(plan_list_get(ctx->arena, cached[i].item.args, a, &arg));
            CN_TRY(exec_object_get(ctx, arg, &cached[i].arg[a], sizeof cached[i].arg[a]));
            CN_TRY(exec_expr_column(&cached[i].arg[a], &cached[i].arg_col[a]));
        }
    }
    return CN_OK;
}

/* Fills the cache when the states leave room for it in their slab; the paged states keep the arena reads. */
static cn_status cache_build(struct exec_ctx *ctx, struct agg_priv *agg)
{
    agg->cached = 0;
    agg->cache_off = (agg->states_bytes + 7u) & ~7u;
    if (agg->is_paged || !cache_fits(agg->cache_off, agg->n_keys, agg->n_items)) return CN_OK;
    CN_TRY(
        cache_fill(ctx, agg->keys, agg->n_keys, agg->items, agg->n_items, (uint8_t *)agg->states.ptr + agg->cache_off));
    agg->cached = 1;
    return CN_OK;
}

static cn_status state_load(struct agg_priv *agg, const struct agg_item *item, uint8_t **state)
{
    if (!agg->is_paged) {
        *state = (uint8_t *)agg->states.ptr + item->state_off;
        return CN_OK;
    }
    uint8_t *buf = agg->states.ptr;
    for (uint32_t i = 0; i * CHUNK < item->vt->state_bytes; i++)
        CN_TRY(pc_array_get(&agg->paged, (uint64_t)item->state_off + i, buf + (size_t)i * CHUNK));
    *state = buf;
    return CN_OK;
}

static cn_status state_store(struct agg_priv *agg, const struct agg_item *item, const uint8_t *buf)
{
    if (!agg->is_paged) return CN_OK;
    for (uint32_t i = 0; i * CHUNK < item->vt->state_bytes; i++)
        CN_TRY(pc_array_set(&agg->paged, (uint64_t)item->state_off + i, buf + (size_t)i * CHUNK));
    return CN_OK;
}

static cn_status states_init(exec_op *oper)
{
    struct agg_priv *agg = priv_of(oper);
    struct exec_ctx *ctx = exec_op_ctx(oper);
    for (uint32_t i = 0; i < agg->n_items; i++) {
        struct agg_item item;
        uint8_t *state = nullptr;
        CN_TRY(item_get(ctx, agg, i, &item));
        CN_TRY(state_load(agg, &item, &state));
        ctx->entry = item.entry;
        item.vt->init(ctx, state);
        CN_TRY(state_store(agg, &item, state));
        agg->live = 1;
    }
    return CN_OK;
}

/* Releases what the states of items [from, end) own; a state that cannot be read keeps it until the statement ends. */
static void states_close(exec_op *oper, uint32_t from, uint32_t end)
{
    struct agg_priv *agg = priv_of(oper);
    struct exec_ctx *ctx = exec_op_ctx(oper);
    for (uint32_t i = from; i < end; i++) {
        struct agg_item item;
        uint8_t *state = nullptr;
        if (item_get(ctx, agg, i, &item) != CN_OK || item.vt->close == nullptr) continue;
        ctx->entry = item.entry;
        if (state_load(agg, &item, &state) == CN_OK) item.vt->close(ctx, state);
    }
    if (from == 0) agg->live = 0;
}

cn_status exec_agg_empty(struct exec_ctx *ctx, uint8_t empty_result, const struct exec_agg_vtab *vtab, val_ref *out)
{
    static const uint8_t tags[] = {[PLAN_EMPTY_NULL] = FMT_TAG_NULL,        [PLAN_EMPTY_INT_ZERO] = FMT_TAG_INTEGER,
                                   [PLAN_EMPTY_FLOAT_ZERO] = FMT_TAG_FLOAT, [PLAN_EMPTY_STRING] = FMT_TAG_STRING,
                                   [PLAN_EMPTY_LIST] = FMT_TAG_LIST,        [PLAN_EMPTY_UNBOUND] = FMT_TAG_UNBOUND};
    *out = (val_ref){.tag = FMT_TAG_NULL};
    if (empty_result == PLAN_EMPTY_FUNCTION) return vtab->empty != nullptr ? vtab->empty(ctx, out) : CN_OK;
    if (empty_result >= sizeof tags) return CN_ERR_INTERNAL;
    out->tag = tags[empty_result]; /* a zero body is 0, 0.0 and ""; a list's is its item count and byte length */
    static const uint8_t no_items[2] = {0, 0};
    if (empty_result == PLAN_EMPTY_LIST) out->u.s = (cn_slice){no_items, sizeof no_items};
    return CN_OK;
}

/* One plan_agg_item compiled. A fixed item (no DISTINCT, no ORDER BY, a merge) keeps fixed_off for its slice of a
 * fanout row's STATE, which *fixed_len grows by; every other item is collecting. */
static cn_status item_compile(struct exec_ctx *ctx, plan_ref spec_ref, struct agg_item *item, uint32_t *fixed_len)
{
    struct plan_agg_item spec;
    *item = (struct agg_item){0};
    CN_TRY(exec_object_get(ctx, spec_ref, &spec, sizeof spec));
    const struct func_entry *entry = exec_func_get(ctx->funcs, spec.func);
    if (entry == nullptr || entry->impl == nullptr ||
        (entry->kind != FUNC_AGGREGATE && entry->kind != FUNC_AGGREGATE_COLLECTING))
        return base_error_set(ctx->run.error, CN_ERR_INTERNAL, 0, "aggregate is not a registered aggregate");
    item->vt = entry->impl;
    item->entry = entry;
    if (item->vt->state_bytes > SORT_COMBINE_MAX) return CN_ERR_INTERNAL;
    CN_TRY(exec_exprs_open(ctx, spec.args, &item->args, &item->n_args));
    // A constant after the first argument, such as GROUP_CONCAT's separator, stays out of VALUE, so the value a
    // DISTINCT item's rows are sorted and compared on is the first argument's alone.
    for (item->n_value = item->n_args; item->n_value > 1; item->n_value--) {
        plan_ref ref = 0;
        struct plan_expr arg;
        CN_TRY(plan_list_get(ctx->arena, spec.args, item->n_value - 1, &ref));
        CN_TRY(exec_object_get(ctx, ref, &arg, sizeof arg));
        if (arg.kind != PLAN_EXPR_CONST) break;
    }
    if (spec.filter != 0) {
        CN_TRY(exec_expr_open(&item->filter, ctx, spec.filter));
        item->has_filter = 1;
    }
    plan_ref exprs = 0;
    uint64_t n_order = 0;
    CN_TRY(plan_list_count(ctx->arena, spec.order_by, &n_order));
    for (uint64_t i = 0; i < n_order; i++) {
        plan_ref ref = 0;
        struct plan_sort_key key;
        CN_TRY(plan_list_get(ctx->arena, spec.order_by, i, &ref));
        CN_TRY(exec_object_get(ctx, ref, &key, sizeof key));
        CN_TRY(plan_list_append(ctx->arena, &exprs, key.expr));
    }
    CN_TRY(exec_exprs_open(ctx, exprs, &item->order, &item->n_order));
    item->order_specs = spec.order_by;
    item->distinct = spec.distinct;
    item->empty_result = spec.empty_result;
    item->fixed_off = UINT32_MAX;
    uint32_t before = *fixed_len;
    if (!spec.distinct && n_order == 0 && exec_agg_fixed(item->vt, fixed_len)) item->fixed_off = before;
    return CN_OK;
}

/* An item past the combining bound is collected instead, which needs no merge. */
bool exec_agg_fixed(const struct exec_agg_vtab *vtab, uint32_t *fixed_len)
{
    if (vtab->merge == nullptr || vtab->state_bytes > EXEC_FANOUT_STATE_MAX - *fixed_len) return false;
    *fixed_len += vtab->state_bytes;
    return true;
}

static cn_status object_new(struct exec_ctx *ctx, const void *bytes, uint32_t n, plan_ref *list)
{
    plan_ref object = 0;
    void *pinned = nullptr;
    CN_TRY(plan_arena_alloc(ctx->arena, n, &object));
    CN_TRY(plan_arena_pin(ctx->arena, object, &pinned));
    memcpy(pinned, bytes, n);
    plan_arena_unpin(ctx->arena, object);
    return plan_list_append(ctx->arena, list, object);
}

/* The group keys of a fanout row: its first k columns. */
static cn_status column_keys(struct exec_ctx *ctx, plan_ref node, uint32_t n_keys, plan_ref *keys)
{
    plan_ref exprs = 0;
    uint64_t cached[2];
    /* the node's second 8-byte word names this list, its first the node's items */
    CN_TRY(exec_compiled_get(ctx, node + 8, cached));
    if (cached[0] != 0) {
        *keys = cached[0];
        return CN_OK;
    }
    for (uint32_t i = 0; i < n_keys; i++) {
        struct plan_expr col = {.kind = PLAN_EXPR_COLUMN, .arg = i};
        CN_TRY(object_new(ctx, &col, sizeof col, &exprs));
    }
    uint32_t n = 0;
    CN_TRY(exec_exprs_open(ctx, exprs, keys, &n));
    return exec_compiled_put(ctx, node + 8, *keys, n);
}

/* Whether node's child is a combining Sort or a HashAggregate, whose rows have the AggFanout layout. */
static cn_status reads_fanout(struct exec_ctx *ctx, const struct plan_node *node, bool *fanout)
{
    plan_ref child = 0;
    struct plan_node below;
    *fanout = false;
    if (node->child_count == 0) return CN_OK;
    CN_TRY(plan_list_get(ctx->arena, node->children, 0, &child));
    CN_TRY(exec_node_get(ctx, child, &below));
    *fanout = below.op == PLAN_OP_HASH_AGG ||
              ((below.op == PLAN_OP_SORT || below.op == PLAN_OP_TOP_K) && (below.flags & PLAN_NODE_SORT_COMBINE) != 0);
    return CN_OK;
}

static cn_status agg_open(exec_op *oper, struct exec_ctx *ctx)
{
    struct agg_priv *agg = priv_of(oper);
    struct plan_node node;
    struct plan_aggregate params;
    struct plan_sem sem;
    CN_TRY(exec_node_get(ctx, oper->node, &node));
    CN_TRY(exec_object_get(ctx, node.params, &params, sizeof params));
    CN_TRY(plan_sem_get(ctx->arena, &sem));
    agg->mode = exec_group_mode(sem.cmp_mode != 0 ? sem.cmp_mode : VAL_CMP_CYPHER);
    bool fanout = false;
    CN_TRY(reads_fanout(ctx, &node, &fanout));
    agg->fanout = fanout;
    CN_TRY(exec_exprs_open(ctx, params.keys, &agg->keys, &agg->n_keys));
    if (fanout) CN_TRY(column_keys(ctx, oper->node, agg->n_keys, &agg->keys));
    uint64_t n_items = 0;
    CN_TRY(plan_list_count(ctx->arena, params.functions, &n_items));
    if (n_items > UINT32_MAX) return CN_ERR_INTERNAL;
    agg->n_items = (uint32_t)n_items;
    agg->n_prev = agg->n_keys + (fanout ? 2 : 0); /* fanout: then the row's ordinal and value */
    uint32_t chunks = 0;
    uint32_t fixed_len = 0;
    bool any_args = fanout;
    uint64_t cached[2];
    CN_TRY(exec_compiled_get(ctx, oper->node, cached));
    if (cached[0] != 0) agg->items = cached[0];
    for (uint32_t i = 0; i < agg->n_items; i++) {
        plan_ref ref = 0;
        struct agg_item item;
        if (cached[0] != 0) {
            CN_TRY(plan_list_get(ctx->arena, agg->items, i, &ref));
            CN_TRY(exec_object_get(ctx, ref, &item, sizeof item));
        } else {
            CN_TRY(plan_list_get(ctx->arena, params.functions, i, &ref));
            CN_TRY(item_compile(ctx, ref, &item, &fixed_len));
        }
        if (item.distinct && !fanout) {
            item.prev_col = agg->n_prev;
            agg->n_prev += item.n_args;
        }
        any_args = any_args || item.n_args > 0;
        item.state_off = agg->states_bytes;
        agg->states_bytes += (item.vt->state_bytes + 7u) & ~7u;
        chunks += (item.vt->state_bytes + CHUNK - 1) / CHUNK;
        if (cached[0] == 0) CN_TRY(object_new(ctx, &item, sizeof item, &agg->items));
    }
    if (cached[0] == 0) CN_TRY(exec_compiled_put(ctx, oper->node, agg->items, agg->n_items));
    if (agg->states_bytes > MEM_SLAB_BYTES) {
        /* Too many states for one slab: each moves through a chunked paged array, one at a time. */
        CN_TRY(pc_array_open(&agg->paged, &ctx->run, CHUNK, chunks));
        agg->paged_open = 1;
        agg->is_paged = 1;
        uint32_t next = 0;
        for (uint32_t i = 0; i < agg->n_items; i++) {
            plan_ref ref = 0;
            struct agg_item *pinned = nullptr;
            CN_TRY(plan_list_get(ctx->arena, agg->items, i, &ref));
            CN_TRY(plan_arena_pin(ctx->arena, ref, (void **)&pinned));
            pinned->state_off = next;
            next += (pinned->vt->state_bytes + CHUNK - 1) / CHUNK;
            plan_arena_unpin(ctx->arena, ref);
        }
    }
    CN_TRY(exec_op_slab(oper, &agg->states)); /* paged: the one state being worked on */
    agg->opened = 1;
    if (agg->n_prev > 0) {
        CN_TRY(exec_op_slab(oper, &agg->prev));
        struct exec_col_def defs[EXEC_COLS_MAX];
        if (agg->n_prev > EXEC_SCHEMA_COLS_MAX)
            return base_error_set(ctx->run.error, CN_ERR_UNSUPPORTED, 0, "more than 65,535 columns in one row");
        for (uint32_t i = 0; i < agg->n_prev && i < EXEC_COLS_MAX; i++)
            defs[i] = (struct exec_col_def){EXEC_COL_CELL, 0, (uint16_t)i};
        CN_TRY(exec_batch_init(agg->prev.ptr, defs, agg->n_prev, 0, 0));
    }
    if (any_args) {
        CN_TRY(exec_op_slab(oper, &agg->args));
        agg->args_slab = 1;
    }
    CN_TRY(cache_build(ctx, agg));
    return states_init(oper);
}

/* Whether the row's key values equal the previous row's, in the key order of the plan's mode. */
static cn_status same_group(exec_op *oper, const struct exec_batch *batch, uint32_t row, bool *same)
{
    struct agg_priv *agg = priv_of(oper);
    struct exec_ctx *ctx = exec_op_ctx(oper);
    *same = true;
    for (uint32_t i = 0; i < agg->n_keys && *same; i++) {
        val_ref cur;
        val_ref old;
        int8_t ord = 0;
        uint8_t rel = 0;
        uint8_t buf[FMT_INLINE_VALUE_MAX];
        CN_TRY(key_eval(ctx, agg, i, batch, row, &cur));
        CN_TRY(exec_cell_read(ctx, agg->prev.ptr, i, 0, buf, &old));
        exec_mode_value(agg->mode, &cur);
        exec_mode_value(agg->mode, &old);
        CN_TRY(val_compare(&cur, &old, agg->mode, ctx->vals, &ord, &rel));
        *same = ord == 0;
    }
    return CN_OK;
}

/* A counted temp large value a function handed over goes once its cell holds its own reference. */
static void handed_drop(struct exec_ctx *ctx, const val_ref *value)
{
    if (value->tag == FMT_TAG_LOB_REF && exec_lob_is_temp(&ctx->run, value))
        exec_lob_unref(ctx->lobs, (const lob_loc *)(const void *)value->u.raw);
}

/* The group's row: its key values from the previous row, then each aggregate's result, or its empty value. */
static cn_status group_row(exec_op *oper, bool empty)
{
    struct agg_priv *agg = priv_of(oper);
    struct exec_ctx *ctx = exec_op_ctx(oper);
    struct exec_batch *out = exec_out(oper);
    // Finalizing a collection consumes its state. Make room before a row could have to be retried.
    if (out->heap_used && MEM_SLAB_BYTES - exec_batch_bytes(out) < (uint64_t)out->n_cols * FMT_INLINE_VALUE_MAX &&
        !exec_batch_room(out))
        return exec_emit(oper);
    CN_TRY(exec_row_begin_or_emit(oper, out));
    cn_status status = CN_OK;
    for (uint32_t i = 0; i < agg->n_keys && status == CN_OK; i++) {
        val_ref value;
        uint8_t buf[FMT_INLINE_VALUE_MAX];
        status = exec_cell_read(ctx, agg->prev.ptr, i, 0, buf, &value);
        if (status == CN_OK) status = exec_batch_cell_set(ctx, out, i, &value);
    }
    for (uint32_t i = 0; i < agg->n_items && status == CN_OK; i++) {
        struct agg_item item;
        uint8_t *state = nullptr;
        val_ref value = {.tag = FMT_TAG_NULL};
        status = item_get(ctx, agg, i, &item);
        ctx->entry = item.entry;
        if (status == CN_OK && empty) status = exec_agg_empty(ctx, item.empty_result, item.vt, &value);
        if (status == CN_OK && !empty) status = state_load(agg, &item, &state);
        ctx->entry = item.entry;
        if (status == CN_OK && !empty) status = item.vt->finalize(ctx, state, &value);
        if (status != CN_OK) break;
        status = exec_batch_cell_set(ctx, out, agg->n_keys + i, &value);
        handed_drop(ctx, &value);
    }
    if (status != CN_OK) return exec_row_fail(oper, out, status);
    return exec_row_end_or_emit(oper, out);
}

/* The arguments of an aggregate, copied out of the expression scratch into area (val_refs, then their bytes) so each
 * outlives the next evaluation; one that does not fit goes to a temp large value of ours. */
static cn_status args_copy(struct exec_ctx *ctx, const struct agg_item *item, const struct agg_cached *cached,
                           const struct exec_batch *batch, uint32_t row, uint8_t *area, uint32_t area_bytes)
{
    if (item->n_args == 0) return CN_OK;
    val_ref *values = (val_ref *)(void *)area;
    if ((uint64_t)item->n_args * sizeof *values > area_bytes / 2)
        return base_error_set(ctx->run.error, CN_ERR_UNSUPPORTED, 0, "aggregate with too many arguments");
    uint8_t *bytes = area + area_bytes / 2;
    uint32_t room = area_bytes - area_bytes / 2;
    uint32_t used = 0;
    for (uint32_t i = 0; i < item->n_args; i++) {
        if (cached != nullptr && i < AGG_ARGS_CACHED) {
            const uint32_t col = cached->arg_col[i];
            if (batch != nullptr && col < exec_batch_direct(batch) && room - used >= FMT_INLINE_VALUE_MAX) {
                CN_TRY(exec_cell_read(ctx, batch, col, row, bytes + used, &values[i]));
            } else {
                struct exec_expr program = cached->arg[i];
                CN_TRY(exec_expr_eval(&program, batch, row, &values[i]));
            }
        } else {
            CN_TRY(exec_exprs_eval(ctx, item->args, i, batch, row, &values[i]));
        }
        values[i].pad[0] = 0;
        if (exec_tag_body(values[i].tag) != EXEC_BODY_BYTES) continue;
        if (values[i].u.s.len > room - used) {
            CN_TRY(exec_lob_spill(ctx, &values[i], &values[i]));
            values[i].pad[0] = 1; /* ours to drop after the step */
            continue;
        }
        // A cell read straight from the batch may already lie here.
        if (values[i].u.s.ptr != bytes + used) memmove(bytes + used, values[i].u.s.ptr, values[i].u.s.len);
        values[i].u.s.ptr = bytes + used;
        used += (uint32_t)values[i].u.s.len;
    }
    return CN_OK;
}

static void args_release(struct exec_ctx *ctx, const val_ref *values, uint32_t n)
{
    for (uint32_t i = 0; i < n; i++)
        if (values[i].pad[0] == 1) handed_drop(ctx, &values[i]);
}

/* A DISTINCT aggregate's arguments equal the previous row's: input is ordered on them inside the group. */
static cn_status repeated(exec_op *oper, const struct agg_item *item, const val_ref *values, bool *same)
{
    struct agg_priv *agg = priv_of(oper);
    struct exec_ctx *ctx = exec_op_ctx(oper);
    *same = true;
    for (uint32_t i = 0; i < item->n_args && *same; i++) {
        val_ref old;
        int8_t ord = 0;
        uint8_t rel = 0;
        uint8_t buf[FMT_INLINE_VALUE_MAX];
        CN_TRY(exec_cell_read(ctx, agg->prev.ptr, item->prev_col + i, 0, buf, &old));
        val_ref now = values[i];
        exec_mode_value(agg->mode, &now);
        exec_mode_value(agg->mode, &old);
        CN_TRY(val_compare(&now, &old, agg->mode, ctx->vals, &ord, &rel));
        *same = ord == 0;
    }
    return CN_OK;
}

static cn_status step_item(exec_op *oper, const struct exec_batch *batch, uint32_t row)
{
    struct agg_priv *agg = priv_of(oper);
    struct exec_ctx *ctx = exec_op_ctx(oper);
    struct agg_item item;
    CN_TRY(item_get(ctx, agg, agg->item, &item));
    if (item.has_filter) {
        int8_t tri = 0;
        CN_TRY(exec_expr_test(&item.filter, batch, row, &tri));
        if (tri != 1) return CN_OK;
    }
    const struct agg_cached *cached = agg->cached ? cached_item(agg, agg->item) : nullptr;
    CN_TRY(args_copy(ctx, &item, cached, batch, row, agg->args.ptr, MEM_SLAB_BYTES));
    const val_ref *values = agg->args.ptr;
    bool skip = false;
    cn_status status = item.distinct && agg->same && agg->rows > 0 ? repeated(oper, &item, values, &skip) : CN_OK;
    uint8_t *state = nullptr;
    if (status == CN_OK && !skip) status = state_load(agg, &item, &state);
    ctx->entry = item.entry;
    if (status == CN_OK && !skip) status = item.vt->step(ctx, state, values, item.n_args);
    if (status == CN_OK && !skip) status = state_store(agg, &item, state);
    args_release(ctx, values, item.n_args);
    return status;
}

cn_status exec_value_bytes(struct exec_ctx *ctx, const val_ref *value, uint8_t *dst, uint32_t cap, uint32_t *len)
{
    *len = 0;
    if (value->tag != FMT_TAG_LOB_REF) {
        if (exec_tag_body(value->tag) != EXEC_BODY_BYTES || value->u.s.len > cap) return CN_ERR_INTERNAL;
        memcpy(dst, value->u.s.ptr, value->u.s.len);
        *len = (uint32_t)value->u.s.len;
        return CN_OK;
    }
    struct val_reader reader;
    CN_TRY(val_reader_open(&reader, value, &ctx->run));
    for (;;) {
        uint32_t got = 0;
        if (*len == cap) {
            uint8_t extra = 0;
            cn_status status = val_reader_read(&reader, &extra, 1, &got);
            return status == CN_EOF ? CN_OK : status == CN_OK ? CN_ERR_INTERNAL : status;
        }
        cn_status status = val_reader_read(&reader, dst + *len, cap - *len, &got);
        if (status == CN_EOF) return CN_OK;
        CN_TRY(status);
        *len += got;
    }
}

/* The arguments of a list held as a temp large value, read item by item: a short one copied beside the values, a long
 * one a temp large value of ours that args_release drops after the step. */
static cn_status fanout_large_args(exec_op *oper, const struct agg_item *item, const val_ref *value)
{
    struct agg_priv *agg = priv_of(oper);
    struct exec_ctx *ctx = exec_op_ctx(oper);
    val_ref *values = agg->args.ptr;
    uint8_t *bytes = (uint8_t *)agg->args.ptr + MEM_SLAB_BYTES / 2;
    uint32_t used = 0, n = 0;
    struct fn_iter iter;
    CN_TRY(fn_iter_open(&iter, ctx, value));
    cn_status status = iter.count == item->n_value ? CN_OK : CN_ERR_CORRUPT_TEMP;
    for (; status == CN_OK && n < item->n_value; n++) {
        val_ref key;
        status = fn_iter_next(&iter, &key, &values[n]);
        if (status != CN_OK) break;
        values[n].pad[0] = values[n].tag == FMT_TAG_LOB_REF;
        if (values[n].tag == FMT_TAG_LOB_REF || exec_tag_body(values[n].tag) != EXEC_BODY_BYTES) continue;
        if (values[n].u.s.len > MEM_SLAB_BYTES / 2 - used) {
            status = CN_ERR_INTERNAL;
            break;
        }
        memcpy(bytes + used, values[n].u.s.ptr, values[n].u.s.len);
        values[n].u.s.ptr = bytes + used;
        used += (uint32_t)values[n].u.s.len;
    }
    fn_iter_close(&iter);
    if (status == CN_EOF) status = CN_ERR_CORRUPT_TEMP;
    if (status != CN_OK) {
        args_release(ctx, values, n);
        return base_error_set(ctx->run.error, status, 0, "fanout value");
    }
    return CN_OK;
}

/* The constant arguments past VALUE's, evaluated with no row; their bytes go between the values and the list's. */
static cn_status fanout_consts(struct exec_ctx *ctx, const struct agg_item *item, val_ref *values)
{
    uint8_t *bytes = (uint8_t *)(values + item->n_args);
    const uint32_t room = MEM_SLAB_BYTES / 2 - item->n_args * (uint32_t)sizeof *values;
    uint32_t used = 0;
    for (uint32_t i = item->n_value; i < item->n_args; i++) {
        CN_TRY(exec_exprs_eval(ctx, item->args, i, nullptr, 0, &values[i]));
        values[i].pad[0] = 0;
        if (exec_tag_body(values[i].tag) != EXEC_BODY_BYTES) continue;
        if (values[i].u.s.len > room - used)
            return base_error_set(ctx->run.error, CN_ERR_UNSUPPORTED, 0, "aggregate argument too long");
        memmove(bytes + used, values[i].u.s.ptr, values[i].u.s.len);
        values[i].u.s.ptr = bytes + used;
        used += (uint32_t)values[i].u.s.len;
    }
    return CN_OK;
}

/* A fanout row's arguments: none, its value, or the items of its value's list; then the constants. */
static cn_status fanout_args(exec_op *oper, const struct agg_item *item, const val_ref *value)
{
    struct agg_priv *agg = priv_of(oper);
    struct exec_ctx *ctx = exec_op_ctx(oper);
    val_ref *values = agg->args.ptr;
    if (item->n_value <= 1) {
        values[0] = *value;
        values[0].pad[0] = 0;
        return fanout_consts(ctx, item, values);
    }
    uint8_t *bytes = (uint8_t *)agg->args.ptr + MEM_SLAB_BYTES / 2;
    uint32_t len = 0;
    struct fmt_value_head head;
    if (value->tag == FMT_TAG_LOB_REF) {
        CN_TRY(fanout_large_args(oper, item, value));
        return fanout_consts(ctx, item, values);
    }
    if (value->tag != FMT_TAG_LIST) return CN_ERR_INTERNAL;
    bytes[0] = FMT_TAG_LIST;
    CN_TRY(exec_value_bytes(ctx, value, bytes + 1, MEM_SLAB_BYTES / 2 - 1, &len));
    base_cursor cur = {bytes, bytes + 1 + len};
    if (!fmt_value_head_decode(&cur, &head) || head.tag != FMT_TAG_LIST || head.count != item->n_value ||
        head.byte_len != (uint64_t)(cur.end - cur.p))
        return base_error_set(ctx->run.error, CN_ERR_CORRUPT_TEMP, 0, "fanout value");
    for (uint32_t i = 0; i < item->n_value; i++) {
        if (!val_decode(&cur, &values[i]))
            return base_error_set(ctx->run.error, CN_ERR_CORRUPT_TEMP, 0, "fanout value");
        values[i].pad[0] = 0;
    }
    if (cur.p != cur.end) return base_error_set(ctx->run.error, CN_ERR_CORRUPT_TEMP, 0, "fanout value");
    return fanout_consts(ctx, item, values);
}

/* A HashAggregate's row has, after the fixed states, one value per choosing item: each is stepped once, and the
 * reference the row handed over goes. */
static cn_status step_chosen(exec_op *oper, const uint8_t *from, const uint8_t *end)
{
    struct agg_priv *agg = priv_of(oper);
    struct exec_ctx *ctx = exec_op_ctx(oper);
    base_cursor cur = {from, end};
    for (uint32_t i = 0; i < agg->n_items; i++) {
        struct agg_item item;
        uint8_t *state = nullptr;
        val_ref value;
        CN_TRY(item_get(ctx, agg, i, &item));
        if (item.fixed_off != UINT32_MAX) continue;
        if (!exec_value_read(&cur, &value))
            return base_error_set(ctx->run.error, CN_ERR_CORRUPT_TEMP, 0, "fanout state");
        cn_status status = state_load(agg, &item, &state);
        ctx->entry = item.entry;
        if (status == CN_OK) status = item.vt->step(ctx, state, &value, 1);
        if (status == CN_OK) status = state_store(agg, &item, state);
        handed_drop(ctx, &value);
        CN_TRY(status);
    }
    return cur.p == cur.end ? CN_OK : base_error_set(ctx->run.error, CN_ERR_CORRUPT_TEMP, 0, "fanout state");
}

/* One fanout row: the fixed items' partial states merged, or one collecting item stepped once. */
static cn_status step_fanout(exec_op *oper, const struct exec_batch *batch, uint32_t row)
{
    struct agg_priv *agg = priv_of(oper);
    struct exec_ctx *ctx = exec_op_ctx(oper);
    val_ref ordinal;
    val_ref value;
    uint8_t buf[2][FMT_INLINE_VALUE_MAX];
    CN_TRY(exec_cell_read(ctx, batch, agg->n_keys + PLAN_FANOUT_ORDINAL, row, buf[0], &ordinal));
    CN_TRY(exec_cell_read(ctx, batch, agg->n_keys + PLAN_FANOUT_VALUE, row, buf[1], &value));
    if (ordinal.tag != FMT_TAG_INTEGER || ordinal.u.i < 0 || (uint64_t)ordinal.u.i > agg->n_items)
        return CN_ERR_INTERNAL;
    if ((uint64_t)ordinal.u.i == agg->n_items) {
        val_ref packed;
        uint8_t *bytes = (uint8_t *)agg->args.ptr + MEM_SLAB_BYTES / 2;
        uint32_t len = 0;
        CN_TRY(exec_cell_read(ctx, batch, agg->n_keys + PLAN_FANOUT_STATE, row, buf[0], &packed));
        CN_TRY(exec_value_bytes(ctx, &packed, bytes, MEM_SLAB_BYTES / 2, &len));
        uint32_t fixed_end = 0;
        for (uint32_t i = 0; i < agg->n_items; i++) {
            struct agg_item item;
            uint8_t *state = nullptr;
            CN_TRY(item_get(ctx, agg, i, &item));
            if (item.fixed_off == UINT32_MAX) continue;
            uint32_t end = item.fixed_off + item.vt->state_bytes;
            if (end > len) {
                memset(bytes + len, 0, end - len);
                len = end;
            }
            memcpy(agg->args.ptr, bytes + item.fixed_off, item.vt->state_bytes); /* aligned for merge */
            CN_TRY(state_load(agg, &item, &state));
            ctx->entry = item.entry;
            CN_TRY(item.vt->merge(ctx, state, agg->args.ptr));
            CN_TRY(state_store(agg, &item, state));
            fixed_end = end;
        }
        return len > fixed_end ? step_chosen(oper, bytes + fixed_end, bytes + len) : CN_OK;
    }
    struct agg_item item;
    CN_TRY(item_get(ctx, agg, (uint32_t)ordinal.u.i, &item));
    if (item.distinct && agg->same && agg->rows > 0) {
        val_ref old_ordinal;
        val_ref old_value;
        int8_t ord = 0;
        uint8_t rel = 0;
        uint8_t old_buf[FMT_INLINE_VALUE_MAX];
        CN_TRY(exec_cell_read(ctx, agg->prev.ptr, agg->n_keys, 0, old_buf, &old_ordinal));
        CN_TRY(exec_cell_read(ctx, agg->prev.ptr, agg->n_keys + 1, 0, old_buf, &old_value));
        if (old_ordinal.u.i == ordinal.u.i) {
            val_ref now = value;
            exec_mode_value(agg->mode, &now);
            exec_mode_value(agg->mode, &old_value);
            CN_TRY(val_compare(&now, &old_value, agg->mode, ctx->vals, &ord, &rel));
            if (ord == 0) return CN_OK;
        }
    }
    CN_TRY(fanout_args(oper, &item, &value));
    uint8_t *state = nullptr;
    cn_status status = state_load(agg, &item, &state);
    ctx->entry = item.entry;
    if (status == CN_OK) status = item.vt->step(ctx, state, agg->args.ptr, item.n_args);
    if (status == CN_OK) status = state_store(agg, &item, state);
    args_release(ctx, agg->args.ptr, item.n_args);
    return status;
}

/* The previous row becomes this one: its key values and every distinct aggregate's arguments. */
static cn_status remember(exec_op *oper, const struct exec_batch *batch, uint32_t row)
{
    struct agg_priv *agg = priv_of(oper);
    struct exec_ctx *ctx = exec_op_ctx(oper);
    if (agg->n_prev == 0) return CN_OK;
    struct exec_batch *prev = agg->prev.ptr;
    exec_batch_unref(ctx->lobs, prev);
    exec_batch_clear(prev);
    CN_TRY(exec_batch_row_begin(prev));
    cn_status status = CN_OK;
    for (uint32_t i = 0; i < agg->n_keys && status == CN_OK; i++) {
        val_ref value;
        status = key_eval(ctx, agg, i, batch, row, &value);
        if (status == CN_OK) status = exec_batch_cell_set(ctx, prev, i, &value);
    }
    for (uint32_t i = 0; agg->fanout && i < 2 && status == CN_OK; i++) {
        val_ref value;
        uint8_t buf[FMT_INLINE_VALUE_MAX];
        status = exec_cell_read(ctx, batch, agg->n_keys + (i == 0 ? PLAN_FANOUT_ORDINAL : PLAN_FANOUT_VALUE), row, buf,
                                &value);
        if (status == CN_OK) status = exec_batch_cell_set(ctx, prev, agg->n_keys + i, &value);
    }
    for (uint32_t i = 0; !agg->fanout && i < agg->n_items && status == CN_OK; i++) {
        struct agg_item item;
        status = item_get(ctx, agg, i, &item);
        for (uint32_t arg = 0; status == CN_OK && item.distinct && arg < item.n_args; arg++) {
            val_ref value;
            status = exec_exprs_eval(ctx, item.args, arg, batch, row, &value);
            if (status == CN_OK) status = exec_batch_cell_set(ctx, prev, item.prev_col + arg, &value);
        }
    }
    if (status != CN_OK) {
        exec_batch_row_abort(ctx, prev);
        return status;
    }
    /* One row of at most EXEC_ROW_BYTES_MAX always fits an empty batch. */
    return exec_batch_row_end(ctx, prev) == CN_OK ? CN_OK : CN_ERR_INTERNAL;
}

enum : uint32_t { FIXED_ITEMS = 64 };

/* Every row of the batch is live and has a value in the column. */
static bool column_full(struct exec_batch *batch, uint32_t col)
{
    if (batch->has_sel || !batch->rows) return false;
    const uint64_t *valid = exec_col_valid(batch, col);
    for (uint32_t i = 0; i < batch->rows; i += 64) {
        uint32_t left = batch->rows - i;
        uint64_t mask = left >= 64 ? UINT64_MAX : (1ull << left) - 1;
        if ((valid[i / 64] & mask) != mask) return false;
    }
    return true;
}

static bool reduce_batch(struct agg_priv *agg, struct exec_batch *batch)
{
    if (agg->is_paged || batch->has_sel || !batch->rows || agg->n_items < 2 || agg->n_items > REDUCE_MAX)
        return false;
    uint8_t *states[REDUCE_MAX + 1] = {0};
    uint32_t col = UINT32_MAX;
    for (uint32_t i = 0; i < agg->n_items; i++) {
        const struct agg_cached *cached = cached_item(agg, i);
        const struct agg_item *item = &cached->item;
        enum exec_reduction k = exec_reduction_of(item->vt);
        if (!k || states[k] || item->distinct || item->has_filter || item->n_order) return false;
        if (item->n_args == 1) {
            if (col != UINT32_MAX && col != cached->arg_col[0]) return false;
            col = cached->arg_col[0];
            if (col >= exec_batch_direct(batch)) return false;
        } else if (item->n_args || k != REDUCE_COUNT) return false;
        states[k] = (uint8_t *)agg->states.ptr + item->state_off;
    }
    if ((!states[REDUCE_SUM] && !states[REDUCE_AVG]) || exec_col_kind_of(batch, col) != EXEC_COL_FIXED8) return false;
    uint8_t flags = exec_col_flags_of(batch, col);
    if (flags != FMT_TAG_INTEGER << EXEC_COL_TAG_SHIFT && flags != FMT_TAG_FLOAT << EXEC_COL_TAG_SHIFT) return false;
    return column_full(batch, col) &&
           exec_reduce_dense(states, exec_col_fixed(batch, col), batch->rows, flags >> EXEC_COL_TAG_SHIFT);
}

/* A keyless aggregate steps each item whose step_fixed takes the batch's plain fixed-width argument over the whole
 * batch at once and marks it done; the row loop then skips it. Items with DISTINCT, FILTER or ORDER BY never take it.
 */
static cn_status fixed_batch(exec_op *oper, struct exec_batch *batch)
{
    struct agg_priv *agg = priv_of(oper);
    struct exec_ctx *ctx = exec_op_ctx(oper);
    agg->fixed_done = 0;
    if (!agg->cached || agg->fanout || agg->n_keys != 0) return CN_OK;
    if (reduce_batch(agg, batch)) {
        agg->fixed_done = (1ull << agg->n_items) - 1;
        return CN_OK;
    }
    for (uint32_t i = 0; i < agg->n_items && i < FIXED_ITEMS; i++) {
        const struct agg_cached *cached = cached_item(agg, i);
        const struct agg_item *item = &cached->item;
        if (item->vt->step_fixed == nullptr || item->distinct || item->has_filter || item->n_order != 0 ||
            item->n_args > 1)
            continue;
        const uint64_t *values = nullptr;
        const uint64_t *valid = nullptr;
        uint8_t tag = 0;
        if (item->n_args == 1) {
            const uint32_t col = cached->arg_col[0];
            if (col >= exec_batch_direct(batch) || exec_col_kind_of(batch, col) != EXEC_COL_FIXED8) continue;
            tag = (uint8_t)(exec_col_flags_of(batch, col) >> EXEC_COL_TAG_SHIFT);
            if (tag != FMT_TAG_INTEGER && tag != FMT_TAG_FLOAT) continue;
            if (exec_col_flags_of(batch, col) != (uint8_t)(tag << EXEC_COL_TAG_SHIFT)) continue;
            values = exec_col_fixed(batch, col);
            valid = exec_col_valid(batch, col);
        }
        uint8_t *state = nullptr;
        CN_TRY(state_load(agg, item, &state));
        const uint16_t *rows = batch->has_sel ? exec_batch_sel(batch) : nullptr;
        ctx->entry = item->entry;
        const enum exec_reduction kind = exec_reduction_of(item->vt);
        uint8_t *states[REDUCE_MAX + 1] = {0};
        if (kind != REDUCE_NONE) states[kind] = state;
        const bool dense = (kind == REDUCE_SUM || kind == REDUCE_AVG) && values != nullptr &&
                           column_full(batch, cached->arg_col[0]) &&
                           exec_reduce_dense(states, values, batch->rows, tag);
        if (!dense && !item->vt->step_fixed(state, values, valid, rows, exec_live_count(batch), tag)) continue;
        CN_TRY(state_store(agg, item, state));
        agg->fixed_done |= UINT64_C(1) << i;
    }
    return CN_OK;
}

static cn_status agg_push(exec_op *oper, struct exec_batch *batch)
{
    struct agg_priv *agg = priv_of(oper);
    if (agg->pos == 0 && agg->at == AT_KEYS) {
        CN_TRY(fixed_batch(oper, batch));
        if (agg->fixed_done && (uint32_t)__builtin_popcountll(agg->fixed_done) == agg->n_items) {
            agg->rows += exec_live_count(batch);
            agg->fixed_done = 0;
            return CN_OK;
        }
    }
    for (; agg->pos < exec_live_count(batch); agg->pos++) {
        uint32_t row = exec_live_row(batch, agg->pos);
        if (agg->at == AT_KEYS) {
            bool same = true;
            if (agg->rows > 0) CN_TRY(same_group(oper, batch, row, &same));
            if (!same) {
                CN_TRY(group_row(oper, false));
                states_close(oper, 0, agg->n_items);
                CN_TRY(states_init(oper));
            }
            agg->same = same;
            agg->at = AT_STEP;
            agg->item = 0;
        }
        if (agg->fanout && agg->at == AT_STEP) CN_TRY(step_fanout(oper, batch, row));
        for (; !agg->fanout && agg->at == AT_STEP && agg->item < agg->n_items; agg->item++) {
            if (agg->item < FIXED_ITEMS && ((agg->fixed_done >> agg->item) & 1)) continue;
            CN_TRY(step_item(oper, batch, row));
        }
        agg->at = AT_REMEMBER;
        CN_TRY(remember(oper, batch, row));
        agg->rows++;
        agg->at = AT_KEYS;
    }
    agg->pos = 0;
    agg->fixed_done = 0;
    return CN_OK;
}

bool exec_counts_rows(exec_op *oper)
{
    if (oper->kind != PLAN_OP_AGGREGATE) return false;
    struct agg_priv *agg = priv_of(oper);
    if (!agg->cached || agg->is_paged || agg->fanout || agg->n_keys || !agg->n_items) return false;
    for (uint32_t i = 0; i < agg->n_items; i++) {
        const struct agg_item *item = &cached_item(agg, i)->item;
        if (exec_reduction_of(item->vt) != REDUCE_COUNT || item->n_args || item->distinct || item->has_filter)
            return false;
    }
    return true;
}

void exec_count_add(exec_op *oper, uint64_t rows)
{
    struct agg_priv *agg = priv_of(oper);
    for (uint32_t i = 0; i < agg->n_items; i++)
        *(uint64_t *)(void *)((uint8_t *)agg->states.ptr + cached_item(agg, i)->item.state_off) += rows;
    agg->rows += rows;
}

/* The last group's row; with no input row, the empty-aggregate row when there is no group key. */
static cn_status agg_finish(exec_op *oper)
{
    const struct agg_priv *agg = priv_of(oper);
    if (oper->phase == FIN_DONE) return CN_EOF;
    if (agg->rows > 0 || agg->n_keys == 0) CN_TRY(group_row(oper, agg->rows == 0));
    states_close(oper, 0, agg->n_items);
    oper->phase = FIN_DONE;
    return CN_EOF;
}

static cn_status image_write(struct tmp_stream *image, const void *bytes, uint32_t n)
{
    return tmp_stream_append(image, (cn_slice){bytes, n});
}

static cn_status image_read(struct tmp_reader *reader, void *dst, uint32_t n)
{
    for (uint32_t done = 0; done < n;) {
        uint32_t got = 0;
        cn_status status = tmp_stream_read(reader, (uint8_t *)dst + done, n - done, &got);
        if (status == CN_EOF) return CN_ERR_CORRUPT_TEMP;
        CN_TRY(status);
        done += got;
    }
    return CN_OK;
}

static void slab_drop(exec_op *oper, mem_slab *slab)
{
    if (slab->ptr == nullptr) return;
    exec_op_slab_put(oper, *slab);
    *slab = (mem_slab){0};
}

/* Each state to the image: through its own park when it has one, else its bytes; paged plain states stay paged. */
static cn_status states_park(exec_op *oper, struct tmp_stream *image, uint32_t *done)
{
    struct agg_priv *agg = priv_of(oper);
    struct exec_ctx *ctx = exec_op_ctx(oper);
    for (*done = 0; *done < agg->n_items; (*done)++) {
        struct agg_item item;
        uint8_t *state = nullptr;
        CN_TRY(item_get(ctx, agg, *done, &item));
        if (item.vt->park == nullptr && agg->is_paged) continue;
        CN_TRY(state_load(agg, &item, &state));
        ctx->entry = item.entry;
        CN_TRY(item.vt->park != nullptr ? item.vt->park(ctx, state, image)
                                        : image_write(image, state, item.vt->state_bytes));
    }
    return CN_OK;
}

static cn_status states_unpark(exec_op *oper, struct tmp_reader *reader, uint32_t *done)
{
    struct agg_priv *agg = priv_of(oper);
    struct exec_ctx *ctx = exec_op_ctx(oper);
    for (*done = 0; *done < agg->n_items; (*done)++) {
        struct agg_item item;
        uint8_t *state = nullptr;
        CN_TRY(item_get(ctx, agg, *done, &item));
        if (item.vt->unpark == nullptr && agg->is_paged) continue;
        state = agg->is_paged ? agg->states.ptr : (uint8_t *)agg->states.ptr + item.state_off;
        ctx->entry = item.entry;
        CN_TRY(item.vt->unpark != nullptr ? item.vt->unpark(ctx, state, reader)
                                          : image_read(reader, state, item.vt->state_bytes));
        CN_TRY(state_store(agg, &item, state));
    }
    return CN_OK;
}

/* Parked, the states and the previous row live in one forward stream; the row's references stay counted. A failed
 * park or unpark loses the states: the statement fails, and only what no image holds is closed. */
static cn_status agg_park(exec_op *oper)
{
    struct agg_priv *agg = priv_of(oper);
    struct exec_ctx *ctx = exec_op_ctx(oper);
    if (agg->parked || !agg->opened) return CN_OK;
    struct tmp_stream image;
    uint32_t done = 0;
    CN_TRY(tmp_stream_create(&ctx->run, TMP_FORWARD, &image));
    cn_status status = agg->live ? states_park(oper, &image, &done) : CN_OK;
    if (status == CN_OK && agg->n_prev > 0)
        status = image_write(&image, agg->prev.ptr, exec_batch_bytes(agg->prev.ptr));
    if (status == CN_OK) status = tmp_stream_seal(&image);
    if (status == CN_OK && agg->paged_open) status = pc_array_park(&agg->paged);
    if (status != CN_OK) {
        tmp_stream_drop(&image);
        if (agg->live) states_close(oper, done, agg->n_items);
        agg->live = 0;
        return status;
    }
    tmp_stream_save(&image, agg->image);
    agg->has_image = 1;
    agg->cached = 0;
    slab_drop(oper, &agg->states);
    slab_drop(oper, &agg->prev);
    slab_drop(oper, &agg->args);
    agg->parked = 1;
    return CN_OK;
}

static cn_status agg_unpark(exec_op *oper)
{
    struct agg_priv *agg = priv_of(oper);
    struct exec_ctx *ctx = exec_op_ctx(oper);
    if (!agg->parked) return CN_OK;
    if (agg->states.ptr == nullptr) CN_TRY(exec_op_slab(oper, &agg->states));
    if (agg->n_prev > 0 && agg->prev.ptr == nullptr) CN_TRY(exec_op_slab(oper, &agg->prev));
    if (agg->args_slab && agg->args.ptr == nullptr) CN_TRY(exec_op_slab(oper, &agg->args));
    if (agg->paged_open) CN_TRY(pc_array_unpark(&agg->paged, 1));
    struct tmp_stream image;
    struct tmp_reader reader;
    CN_TRY(tmp_stream_load(&ctx->run, agg->image, &image));
    cn_status status = tmp_reader_open(&image, &reader);
    if (status != CN_OK) {
        tmp_stream_save(&image, agg->image);
        return status;
    }
    uint32_t done = 0;
    if (agg->live) status = states_unpark(oper, &reader, &done);
    if (status == CN_OK && agg->n_prev > 0) {
        status = image_read(&reader, agg->prev.ptr, EXEC_BATCH_HDR_BYTES);
        uint32_t len = exec_batch_bytes(agg->prev.ptr);
        if (status == CN_OK && (len < EXEC_BATCH_HDR_BYTES || len > MEM_SLAB_BYTES)) status = CN_ERR_CORRUPT_TEMP;
        if (status == CN_OK)
            status = image_read(&reader, (uint8_t *)agg->prev.ptr + EXEC_BATCH_HDR_BYTES, len - EXEC_BATCH_HDR_BYTES);
        if (status == CN_OK) status = exec_batch_check(agg->prev.ptr, len, ctx->run.error);
        if (status != CN_OK) exec_batch_clear(agg->prev.ptr); /* its bytes are not a batch this run made */
    }
    tmp_reader_close(&reader);
    /* A forward stream read part way cannot be saved again, so it goes either way. */
    tmp_stream_drop(&image);
    agg->has_image = 0;
    agg->parked = 0;
    if (status == CN_OK) status = cache_build(ctx, agg);
    if (status != CN_OK && agg->live) {
        states_close(oper, 0, done);
        agg->live = 0;
    }
    return status;
}

static void agg_close(exec_op *oper)
{
    struct agg_priv *agg = priv_of(oper);
    struct exec_ctx *ctx = exec_op_ctx(oper);
    if (agg->has_image) {
        struct tmp_stream image;
        if (tmp_stream_load(&ctx->run, agg->image, &image) == CN_OK) tmp_stream_drop(&image);
        agg->has_image = 0;
    } else if (agg->live && agg->states.ptr != nullptr) {
        states_close(oper, 0, agg->n_items);
    }
    if (agg->prev.ptr != nullptr) exec_batch_unref(ctx->lobs, agg->prev.ptr);
    agg->cached = 0;
    slab_drop(oper, &agg->states);
    slab_drop(oper, &agg->prev);
    slab_drop(oper, &agg->args);
    if (agg->paged_open) pc_array_close(&agg->paged);
    agg->paged_open = 0;
}

/* The fixed items of a plan_aggregate in functions order, for a combining Sort. */
cn_status exec_agg_layout(struct exec_ctx *ctx, plan_ref agg, plan_ref *items, uint32_t *n_items)
{
    struct plan_aggregate params;
    uint64_t count = 0;
    uint32_t fixed_len = 0;
    *items = 0;
    *n_items = 0;
    uint64_t cached[2];
    CN_TRY(exec_compiled_get(ctx, agg, cached));
    if (cached[0] != 0) {
        *items = cached[0];
        *n_items = (uint32_t)cached[1];
        return CN_OK;
    }
    CN_TRY(exec_object_get(ctx, agg, &params, sizeof params));
    CN_TRY(plan_list_count(ctx->arena, params.functions, &count));
    for (uint64_t i = 0; i < count; i++) {
        plan_ref ref = 0;
        struct agg_item item;
        CN_TRY(plan_list_get(ctx->arena, params.functions, i, &ref));
        CN_TRY(item_compile(ctx, ref, &item, &fixed_len));
        if (item.fixed_off == UINT32_MAX) continue;
        CN_TRY(object_new(ctx, &item, sizeof item, items));
        (*n_items)++;
    }
    /* a combining Sort with no fixed item keeps an empty list, which is not cached */
    return exec_compiled_put(ctx, agg, *items, *n_items);
}

/* Merges next's fixed states into acc's; both are packed, so each moves through aligned scratch. */
cn_status exec_agg_merge(struct exec_ctx *ctx, plan_ref items, uint32_t n_items, uint8_t *acc, const uint8_t *next)
{
    uint8_t *scratch = sch_worker_scratch(ctx->sch, SCH_SCRATCH_EXPRESSION).ptr;
    for (uint32_t i = 0; i < n_items; i++) {
        plan_ref ref = 0;
        struct agg_item item;
        CN_TRY(plan_list_get(ctx->arena, items, i, &ref));
        CN_TRY(exec_object_get(ctx, ref, &item, sizeof item));
        memcpy(scratch, acc + item.fixed_off, item.vt->state_bytes);
        memcpy(scratch + SORT_COMBINE_MAX, next + item.fixed_off, item.vt->state_bytes);
        ctx->entry = item.entry;
        CN_TRY(item.vt->merge(ctx, scratch, scratch + SORT_COMBINE_MAX));
        memcpy(acc + item.fixed_off, scratch, item.vt->state_bytes);
    }
    return CN_OK;
}

/* Without grouping, all live rows of a batch contribute to the same fixed states. */
enum : uint32_t {
    FAN_PACKED = 0,
    FAN_ALIGNED = SORT_COMBINE_MAX,
    FAN_KEY = 2 * SORT_COMBINE_MAX,
    FAN_HEAD = 32, /* room for a list's head before its items */
    FAN_ARGS = FAN_KEY + FAN_HEAD + EXEC_KEY_WINDOW,
    FAN_ARGS_BYTES = MEM_SLAB_BYTES - FAN_ARGS,
};

struct fanout_priv {
    mem_slab buf;
    plan_ref keys;
    plan_ref items;
    uint64_t seq;
    uint32_t n_keys, n_items, fixed_len, pos, next;
    uint8_t mode;
};
static_assert(sizeof(struct fanout_priv) <= sizeof(((exec_op *)nullptr)->priv));

/* The items of a plan_aggregate's functions, compiled once per node and kept by the statement's compile cache:
 * items is their list, fixed_len the packed state bytes of the fixed ones. */
static cn_status agg_items_open(exec_op *oper, struct exec_ctx *ctx, plan_ref functions, plan_ref *items,
                                uint32_t *n_items, uint32_t *fixed_len)
{
    uint64_t count = 0;
    CN_TRY(plan_list_count(ctx->arena, functions, &count));
    if (count > UINT32_MAX) return CN_ERR_INTERNAL;
    *n_items = (uint32_t)count;
    uint64_t cached[2];
    CN_TRY(exec_compiled_get(ctx, oper->node, cached));
    if (cached[0] != 0) {
        *items = cached[0];
        *fixed_len = (uint32_t)cached[1];
        return CN_OK;
    }
    *items = 0;
    *fixed_len = 0;
    for (uint32_t i = 0; i < *n_items; i++) {
        plan_ref ref = 0;
        struct agg_item item;
        CN_TRY(plan_list_get(ctx->arena, functions, i, &ref));
        CN_TRY(item_compile(ctx, ref, &item, fixed_len));
        CN_TRY(object_new(ctx, &item, sizeof item, items));
    }
    if (*items != 0) CN_TRY(exec_compiled_put(ctx, oper->node, *items, *fixed_len));
    return CN_OK;
}

static cn_status fanout_open(exec_op *oper, struct exec_ctx *ctx)
{
    struct fanout_priv *fan = (struct fanout_priv *)(void *)oper->priv;
    struct plan_node node;
    struct plan_aggregate params;
    struct plan_sem sem;
    CN_TRY(exec_node_get(ctx, oper->node, &node));
    CN_TRY(exec_object_get(ctx, node.params, &params, sizeof params));
    CN_TRY(plan_sem_get(ctx->arena, &sem));
    fan->mode = sem.cmp_mode != 0 ? sem.cmp_mode : VAL_CMP_CYPHER;
    CN_TRY(exec_exprs_open(ctx, params.keys, &fan->keys, &fan->n_keys));
    CN_TRY(agg_items_open(oper, ctx, params.functions, &fan->items, &fan->n_items, &fan->fixed_len));
    return exec_op_slab(oper, &fan->buf);
}

struct order_sink {
    struct val_sink base;
    uint8_t *buf;
    uint32_t len;
    struct fn_hash *hash;
    struct fn_out *order;
    bool invert;
};

static cn_status order_write(struct val_sink *sink, const uint8_t *bytes, uint32_t n)
{
    struct order_sink *key = (struct order_sink *)sink;
    if (key->order) {
        if (!key->invert) return fn_out_add(key->order, bytes, n);
        for (uint32_t i = 0; i < n;) {
            uint8_t part[512];
            uint32_t size = n - i < sizeof part ? n - i : sizeof part;
            for (uint32_t j = 0; j < size; j++) part[j] = (uint8_t)~bytes[i++];
            CN_TRY(fn_out_add(key->order, part, size));
        }
        return CN_OK;
    }
    if (key->len <= EXEC_KEY_WINDOW) {
        uint32_t room = EXEC_KEY_WINDOW - key->len;
        if (n <= room) {
            memcpy(key->buf + key->len, bytes, n);
            key->len += n;
            return CN_OK;
        }
        if (!key->hash) return CN_ERR_UNSUPPORTED;
        memcpy(key->buf + key->len, bytes, room);
        fn_hash_init(key->hash, FN_MD5);
        fn_hash_add(key->hash, key->buf, EXEC_KEY_WINDOW);
        key->len = EXEC_KEY_WINDOW + 16;
        bytes += room;
        n -= room;
    }
    fn_hash_add(key->hash, bytes, n);
    return CN_OK;
}

/* A value set in a cell, through a temp large value of ours when its body passes the inline bound. */
cn_status exec_cell_put(struct exec_ctx *ctx, struct exec_batch *out, uint32_t col, const val_ref *value)
{
    if (exec_tag_body(value->tag) != EXEC_BODY_BYTES || value->u.s.len <= FMT_INLINE_VALUE_MAX)
        return exec_batch_cell_set(ctx, out, col, value);
    val_ref stored;
    CN_TRY(exec_lob_spill(ctx, value, &stored));
    cn_status status = exec_batch_cell_set(ctx, out, col, &stored);
    handed_drop(ctx, &stored);
    return status;
}

/* The item's ORDER BY values as one sort key, a descending key's bytes inverted. An item with neither ORDER BY nor
 * DISTINCT takes the input row's sequence number as its key, so its group's values stay in input order. */
static cn_status order_key(exec_op *oper, const struct agg_item *item, const struct exec_batch *batch, uint32_t row,
                           val_ref *out)
{
    struct fanout_priv *fan = (struct fanout_priv *)(void *)oper->priv;
    struct exec_ctx *ctx = exec_op_ctx(oper);
    struct fn_out *order = (struct fn_out *)(void *)((uint8_t *)fan->buf.ptr + FAN_KEY);
    if (item->n_order) fn_out_init(order, ctx, FMT_TAG_BYTES);
    struct order_sink sink = {.base = {order_write}, .order = order};
    for (uint32_t i = 0; i < item->n_order; i++) {
        plan_ref ref = 0;
        struct plan_sort_key spec;
        val_ref value;
        cn_status status = plan_list_get(ctx->arena, item->order_specs, i, &ref);
        if (status == CN_OK) status = exec_object_get(ctx, ref, &spec, sizeof spec);
        if (status == CN_OK) status = exec_exprs_eval(ctx, item->order, i, batch, row, &value);
        if (status == CN_OK) {
            exec_mode_value(fan->mode, &value);
            sink.invert = spec.descending;
            status = val_key(&value, fan->mode, ctx->run.pool, &sink.base);
        }
        if (status != CN_OK) {
            fn_out_close(order);
            return status;
        }
    }
    if (item->n_order) return fn_out_keep(order, out);
    uint8_t *buf = (uint8_t *)fan->buf.ptr + FAN_KEY;
    if (!item->distinct)
        for (uint32_t byte = 0; byte < 8; byte++) buf[byte] = (uint8_t)(fan->seq >> (56 - 8 * byte));
    *out = (val_ref){.tag = FMT_TAG_BYTES, .u.s = {buf, item->distinct ? 0 : 8}};
    return CN_OK;
}

/* The list of a fanout_value that holds a large argument or passes the key room: the n arguments encoded so far, then
 * value and the ones after it, built as a temp large value handed to the caller. */
static cn_status fanout_large_value(exec_op *oper, const struct agg_item *item, const struct exec_batch *batch,
                                    uint32_t row, const uint8_t *done, uint32_t done_len, uint32_t n, val_ref value,
                                    val_ref *out)
{
    struct exec_ctx *ctx = exec_op_ctx(oper);
    struct fn_out list;
    fn_out_init(&list, ctx, FMT_TAG_LIST);
    cn_status status = fn_out_add(&list, done, done_len);
    list.count = n;
    for (uint32_t i = n; status == CN_OK && i < item->n_value; i++) {
        if (i > n) status = exec_exprs_eval(ctx, item->args, i, batch, row, &value);
        if (status == CN_OK) status = fn_out_item(&list, &value);
    }
    if (status != CN_OK) {
        fn_out_close(&list);
        return status;
    }
    // Past the inline bound by construction, so the result never points into list.
    CN_TRY(fn_out_end(&list, out));
    return out->tag == FMT_TAG_LOB_REF ? CN_OK : CN_ERR_INTERNAL;
}

/* VALUE: the one argument, or a list of several, built in the order key's room once ORDER is in the row; *handed
 * when the list is a temp large value whose reference the caller drops once the cell holds its own. */
static cn_status fanout_value(exec_op *oper, const struct agg_item *item, const struct exec_batch *batch, uint32_t row,
                              val_ref *out, bool *handed)
{
    const struct fanout_priv *fan = (const struct fanout_priv *)(const void *)oper->priv;
    struct exec_ctx *ctx = exec_op_ctx(oper);
    *out = (val_ref){.tag = FMT_TAG_NULL};
    *handed = false;
    if (item->n_value == 1) return exec_exprs_eval(ctx, item->args, 0, batch, row, out);
    if (item->n_value == 0) return CN_OK;
    struct order_sink sink = {.base = {order_write}, .buf = (uint8_t *)fan->buf.ptr + FAN_KEY + FAN_HEAD};
    for (uint32_t i = 0; i < item->n_value; i++) {
        val_ref value;
        CN_TRY(exec_exprs_eval(ctx, item->args, i, batch, row, &value));
        const uint32_t before = sink.len;
        cn_status status = value.tag == FMT_TAG_LOB_REF ? CN_ERR_UNSUPPORTED : val_encode(&value, &sink.base);
        if (status == CN_ERR_UNSUPPORTED) {
            *handed = true;
            return fanout_large_value(oper, item, batch, row, sink.buf, before, i, value, out);
        }
        CN_TRY(status);
    }
    uint8_t head[FAN_HEAD];
    base_wcursor cur = {head, head + sizeof head};
    if (!fmt_value_head_encode(
            &(struct fmt_value_head){.count = item->n_value, .byte_len = sink.len, .tag = FMT_TAG_LIST}, &cur))
        return CN_ERR_INTERNAL;
    uint32_t head_len = (uint32_t)(cur.p - head) - 1; /* the body starts after the tag */
    memcpy(sink.buf - head_len, head + 1, head_len);
    *out = (val_ref){.tag = FMT_TAG_LIST, .u.s = {sink.buf - head_len, head_len + sink.len}};
    return CN_OK;
}

static cn_status fanout_keys(exec_op *oper, const struct exec_batch *batch, uint32_t row, struct exec_batch *out)
{
    struct fanout_priv *fan = (struct fanout_priv *)(void *)oper->priv;
    struct exec_ctx *ctx = exec_op_ctx(oper);
    for (uint32_t i = 0; i < fan->n_keys; i++) {
        val_ref value;
        CN_TRY(exec_exprs_eval(ctx, fan->keys, i, batch, row, &value));
        CN_TRY(exec_batch_cell_set(ctx, out, i, &value));
    }
    return CN_OK;
}

static cn_status collect_row(exec_op *oper, const struct agg_item *item, const struct exec_batch *batch, uint32_t row,
                             struct exec_batch *out)
{
    const struct fanout_priv *fan = (const struct fanout_priv *)(const void *)oper->priv;
    struct exec_ctx *ctx = exec_op_ctx(oper);
    uint32_t base_col = fan->n_keys;
    val_ref value;
    CN_TRY(fanout_keys(oper, batch, row, out));
    value = (val_ref){.tag = FMT_TAG_INTEGER, .u.i = fan->next};
    CN_TRY(exec_batch_cell_set(ctx, out, base_col + PLAN_FANOUT_ORDINAL, &value));
    CN_TRY(order_key(oper, item, batch, row, &value));
    cn_status put = exec_cell_put(ctx, out, base_col + PLAN_FANOUT_ORDER, &value);
    handed_drop(ctx, &value);
    CN_TRY(put);
    bool handed = false;
    CN_TRY(fanout_value(oper, item, batch, row, &value, &handed));
    cn_status status = exec_cell_put(ctx, out, base_col + PLAN_FANOUT_VALUE, &value);
    if (handed) handed_drop(ctx, &value);
    CN_TRY(status);
    value = (val_ref){.tag = FMT_TAG_INTEGER, .u.i = (int64_t)fan->seq};
    CN_TRY(exec_batch_cell_set(ctx, out, base_col + PLAN_FANOUT_IDENTITY, &value));
    value = (val_ref){.tag = FMT_TAG_NULL};
    return exec_batch_cell_set(ctx, out, base_col + PLAN_FANOUT_STATE, &value);
}

/* Without grouping, all fixed items in a batch share one state row. */
static cn_status fixed_row(exec_op *oper, const struct exec_batch *batch, uint32_t row, struct exec_batch *out)
{
    struct fanout_priv *fan = (struct fanout_priv *)(void *)oper->priv;
    struct exec_ctx *ctx = exec_op_ctx(oper);
    uint8_t *buf = fan->buf.ptr;
    for (uint32_t i = 0; i < fan->n_items; i++) {
        plan_ref ref = 0;
        struct agg_item item;
        CN_TRY(plan_list_get(ctx->arena, fan->items, i, &ref));
        CN_TRY(exec_object_get(ctx, ref, &item, sizeof item));
        if (item.fixed_off == UINT32_MAX) continue;
        uint8_t *state = buf + FAN_ALIGNED;
        ctx->entry = item.entry;
        if (fan->n_keys || !fan->pos) item.vt->init(ctx, state);
        else memcpy(state, buf + FAN_PACKED + item.fixed_off, item.vt->state_bytes);
        int8_t tri = 1;
        if (item.has_filter) CN_TRY(exec_expr_test(&item.filter, batch, row, &tri));
        if (tri == 1) {
            CN_TRY(args_copy(ctx, &item, nullptr, batch, row, buf + FAN_ARGS, FAN_ARGS_BYTES));
            ctx->entry = item.entry;
            cn_status status = item.vt->step(ctx, state, (const val_ref *)(void *)(buf + FAN_ARGS), item.n_args);
            args_release(ctx, (const val_ref *)(void *)(buf + FAN_ARGS), item.n_args);
            CN_TRY(status);
        }
        memcpy(buf + FAN_PACKED + item.fixed_off, state, item.vt->state_bytes);
    }
    if (!out) return CN_OK;
    uint32_t base_col = fan->n_keys;
    CN_TRY(fanout_keys(oper, batch, row, out));
    val_ref value = {.tag = FMT_TAG_INTEGER, .u.i = fan->n_items};
    CN_TRY(exec_batch_cell_set(ctx, out, base_col + PLAN_FANOUT_ORDINAL, &value));
    value = (val_ref){.tag = FMT_TAG_BYTES};
    CN_TRY(exec_batch_cell_set(ctx, out, base_col + PLAN_FANOUT_ORDER, &value));
    value = (val_ref){.tag = FMT_TAG_NULL};
    CN_TRY(exec_batch_cell_set(ctx, out, base_col + PLAN_FANOUT_VALUE, &value));
    value = (val_ref){.tag = FMT_TAG_INTEGER, .u.i = 0};
    CN_TRY(exec_batch_cell_set(ctx, out, base_col + PLAN_FANOUT_IDENTITY, &value));
    value = (val_ref){.tag = FMT_TAG_BYTES, .u.s = {buf + FAN_PACKED, fan->fixed_len}};
    return exec_cell_put(ctx, out, base_col + PLAN_FANOUT_STATE, &value);
}

static cn_status fanout_push(exec_op *oper, struct exec_batch *batch)
{
    struct fanout_priv *fan = (struct fanout_priv *)(void *)oper->priv;
    struct exec_ctx *ctx = exec_op_ctx(oper);
    struct exec_batch *out = exec_out(oper);
    for (; fan->pos < exec_live_count(batch); fan->pos++) {
        uint32_t row = exec_live_row(batch, fan->pos);
        for (; fan->next <= fan->n_items; fan->next++) {
            bool fixed = fan->next == fan->n_items;
            struct agg_item item = {0};
            if (!fixed) {
                plan_ref ref = 0;
                CN_TRY(plan_list_get(ctx->arena, fan->items, fan->next, &ref));
                CN_TRY(exec_object_get(ctx, ref, &item, sizeof item));
                if (item.fixed_off != UINT32_MAX) continue;
                int8_t tri = 1;
                if (item.has_filter) CN_TRY(exec_expr_test(&item.filter, batch, row, &tri));
                if (tri != 1) continue;
            } else if (!fan->n_keys && fan->pos + 1 < exec_live_count(batch)) {
                CN_TRY(fixed_row(oper, batch, row, nullptr));
                continue;
            }
            CN_TRY(exec_row_begin_or_emit(oper, out));
            cn_status status = fixed ? fixed_row(oper, batch, row, out) : collect_row(oper, &item, batch, row, out);
            if (status != CN_OK) return exec_row_fail(oper, out, status);
            CN_TRY(exec_row_end_or_emit(oper, out));
        }
        fan->next = 0;
        fan->seq++;
    }
    fan->pos = 0;
    return CN_OK;
}

static void fanout_close(exec_op *oper)
{
    struct fanout_priv *fan = (struct fanout_priv *)(void *)oper->priv;
    if (fan->buf.ptr != nullptr) exec_op_slab_put(oper, fan->buf);
    fan->buf = (mem_slab){0};
}

/* HashAggregate and HashDistinct: one record per key in an exec_hg table. A record's body holds each item's state at a
 * 16-byte boundary, then the key's values as exec_value_write writes them; the record counts the temp large values
 * among those, and a choosing item's state (exec_agg_chooses) counts its own. */
enum : uint32_t {
    HGROUP_KEYS_MAX = 16,
    HGROUP_ITEM_ARGS_MAX = 8,
    HGROUP_KEY = 0,
    HGROUP_VALS = EXEC_KEY_WINDOW + 16,
    HGROUP_VALS_BYTES = HGROUP_KEYS_MAX * 1040, /* one value's bytes: its tag and length, then FMT_INLINE_VALUE_MAX */
    HGROUP_ARGS = HGROUP_VALS + HGROUP_VALS_BYTES,
    HGROUP_ARGS_BYTES = MEM_SLAB_BYTES - HGROUP_ARGS,
};
static_assert(HGROUP_ARGS_BYTES >= SORT_COMBINE_MAX);
static_assert(1040 >= FMT_INLINE_VALUE_MAX + 16);
static_assert(HGROUP_ARGS_BYTES >= EXEC_FANOUT_STATE_MAX + EXEC_AGG_CHOSEN_MAX * 1040); /* the packed states */
static_assert(MEM_SLAB_BYTES / 2 >= EXEC_FANOUT_STATE_MAX + EXEC_AGG_CHOSEN_MAX * 1040); /* the Aggregate's copy */
static_assert(EXEC_HG_MIN_SLABS + 2 == 9); /* the group's slabs, and buf and cache: the decl of both operators */

struct hgroup_priv {
    struct exec_hg *hg;
    struct exec_radix *run;
    bool grouped;
    mem_slab
        buf; /* the key bytes, the values, then the argument scratch, which holds the packed states at the output */
    mem_slab cache; /* struct exec_expr per key, then struct agg_cached per item, when they fit */
    plan_ref keys;
    plan_ref items;
    uint32_t key_col[HGROUP_KEYS_MAX]; /* the input column each key reads, UINT32_MAX for an expression */
    uint32_t n_keys, n_items, fixed_len, states_len, pos;
    uint8_t mode;
    bool distinct, cached, finishing, keys_plain;
};
static_assert(sizeof(struct hgroup_priv) <= sizeof(((exec_op *)nullptr)->priv));

static struct hgroup_priv *hgroup_of(exec_op *oper)
{
    return (struct hgroup_priv *)(void *)oper->priv;
}

/* The offset after a state of bytes at off: each state starts on 16 bytes. */
static uint32_t state_next(uint32_t off, uint32_t bytes)
{
    return (off + bytes + 15u) & ~15u;
}

static const struct agg_cached *hgroup_cached(const struct hgroup_priv *grp, uint32_t idx)
{
    const struct exec_expr *progs = (const struct exec_expr *)(const void *)grp->cache.ptr;
    return (const struct agg_cached *)(const void *)(progs + grp->n_keys) + idx;
}

static cn_status hgroup_item(struct exec_ctx *ctx, const struct hgroup_priv *grp, uint32_t idx, struct agg_item *out)
{
    if (grp->cached) {
        *out = hgroup_cached(grp, idx)->item;
        return CN_OK;
    }
    plan_ref ref = 0;
    CN_TRY(plan_list_get(ctx->arena, grp->items, idx, &ref));
    return exec_object_get(ctx, ref, out, sizeof *out);
}

/* Key i of the row: its input cell when it is a plain column, its cached program, the compiled expression, or for
 * DISTINCT the input cell. */
static cn_status hgroup_key(struct exec_ctx *ctx, const struct hgroup_priv *grp, uint32_t i,
                            const struct exec_batch *batch, uint32_t row, uint8_t *small, val_ref *out)
{
    if (grp->distinct) return exec_cell_read(ctx, batch, i, row, small, out);
    if (!grp->cached) return exec_exprs_eval(ctx, grp->keys, i, batch, row, out);
    if (grp->key_col[i] < exec_batch_direct(batch)) return exec_cell_read(ctx, batch, grp->key_col[i], row, small, out);
    struct exec_expr program = ((const struct exec_expr *)(const void *)grp->cache.ptr)[i];
    return exec_expr_eval(&program, batch, row, out);
}

/* One more reference (add) or one given back on each temp large value among the record's key values. */
static cn_status hgroup_refs(struct exec_ctx *ctx, const struct hgroup_priv *grp, struct exec_hg_rec *rec, bool add)
{
    uint8_t *body = exec_hg_body(rec);
    base_cursor cur = {body + grp->states_len, body + rec->body_len};
    for (uint32_t i = 0; i < grp->n_keys; i++) {
        val_ref value;
        if (!exec_value_read(&cur, &value)) return CN_ERR_CORRUPT_TEMP;
        if (value.tag != FMT_TAG_LOB_REF || !exec_lob_is_temp(&ctx->run, &value)) continue;
        if (add)
            CN_TRY(exec_lob_ref(ctx->lobs, (const lob_loc *)(const void *)value.u.raw));
        else
            exec_lob_unref(ctx->lobs, (const lob_loc *)(const void *)value.u.raw);
    }
    return CN_OK;
}

/* A choosing item's state folded into acc: one step with the value it gives, then its own reference goes. */
static cn_status hgroup_choose(struct exec_ctx *ctx, const struct agg_item *item, uint8_t *acc, uint8_t *next)
{
    val_ref value;
    ctx->entry = item->entry;
    cn_status status = item->vt->finalize(ctx, next, &value);
    if (status == CN_OK) status = item->vt->step(ctx, acc, &value, 1);
    if (status == CN_OK) handed_drop(ctx, &value);
    item->vt->close(ctx, next);
    return status;
}

/* Merges next into acc, each item's state in place; the key values stay with acc, next's references go. */
static cn_status hgroup_merge(void *merge_ctx, struct exec_hg_rec *acc, const struct exec_hg_rec *next)
{
    exec_op *oper = merge_ctx;
    const struct hgroup_priv *grp = hgroup_of(oper);
    struct exec_ctx *ctx = exec_op_ctx(oper);
    struct exec_hg_rec *from = (struct exec_hg_rec *)(void *)next;
    uint8_t *acc_body = exec_hg_body(acc);
    uint8_t *next_body = exec_hg_body(from);
    uint32_t off = 0;
    for (uint32_t i = 0; i < grp->n_items; i++) {
        struct agg_item item;
        CN_TRY(hgroup_item(ctx, grp, i, &item));
        ctx->entry = item.entry;
        if (item.fixed_off == UINT32_MAX)
            CN_TRY(hgroup_choose(ctx, &item, acc_body + off, next_body + off));
        else
            CN_TRY(item.vt->merge(ctx, acc_body + off, next_body + off));
        off = state_next(off, item.vt->state_bytes);
    }
    return hgroup_refs(ctx, grp, from, false);
}

/* A new record for the key in buf: its states initialized, its values copied and counted. */
static cn_status hgroup_insert(exec_op *oper, uint64_t hash, uint32_t key_len, uint32_t vals_len,
                               struct exec_hg_rec **rec)
{
    struct hgroup_priv *grp = hgroup_of(oper);
    struct exec_ctx *ctx = exec_op_ctx(oper);
    uint8_t *buf = grp->buf.ptr;
    CN_TRY(exec_hg_insert(grp->hg, hash, buf + HGROUP_KEY, key_len, grp->states_len + vals_len, rec));
    uint8_t *body = exec_hg_body(*rec);
    uint32_t off = 0;
    for (uint32_t i = 0; i < grp->n_items; i++) {
        struct agg_item item;
        CN_TRY(hgroup_item(ctx, grp, i, &item));
        ctx->entry = item.entry;
        item.vt->init(ctx, body + off);
        off = state_next(off, item.vt->state_bytes);
    }
    memcpy(body + grp->states_len, buf + HGROUP_VALS, vals_len);
    return hgroup_refs(ctx, grp, *rec, true);
}

/* Whether item i steps the row from its argument column through step_fixed; false when the function cannot say, and the
 * row then goes through args_copy and step. The item has no argument or one fixed-width column of this batch. */
static bool hgroup_step_fixed(const struct hgroup_priv *grp, uint32_t i, const struct agg_item *item,
                              struct exec_batch *batch, uint32_t row, uint8_t *state)
{
    const uint64_t *values = nullptr;
    const uint64_t *valid = nullptr;
    uint8_t tag = 0;
    if (item->n_args == 1) {
        const uint32_t col = hgroup_cached(grp, i)->arg_col[0];
        values = exec_col_fixed(batch, col);
        valid = exec_col_valid(batch, col);
        tag = (uint8_t)(exec_col_flags_of(batch, col) >> EXEC_COL_TAG_SHIFT);
    }
    const uint16_t one = (uint16_t)row;
    return item->vt->step_fixed(state, values, valid, &one, 1, tag);
}

/* The row steps each fixed item's state in the record: the filter, the arguments, then step. An item of fixed_items
 * steps the row from its column first. */
static cn_status hgroup_step(exec_op *oper, struct exec_batch *batch, uint32_t row, struct exec_hg_rec *rec,
                             uint64_t fixed_items)
{
    struct hgroup_priv *grp = hgroup_of(oper);
    struct exec_ctx *ctx = exec_op_ctx(oper);
    uint8_t *body = exec_hg_body(rec);
    uint8_t *args = (uint8_t *)grp->buf.ptr + HGROUP_ARGS;
    uint32_t off = 0;
    for (uint32_t i = 0; i < grp->n_items; i++) {
        struct agg_item item;
        CN_TRY(hgroup_item(ctx, grp, i, &item));
        uint8_t *state = body + off;
        off = state_next(off, item.vt->state_bytes);
        ctx->entry = item.entry;
        if (i < FIXED_ITEMS && ((fixed_items >> i) & 1) != 0 && hgroup_step_fixed(grp, i, &item, batch, row, state))
            continue;
        int8_t tri = 1;
        if (item.has_filter) CN_TRY(exec_expr_test(&item.filter, batch, row, &tri));
        if (tri != 1) continue;
        const struct agg_cached *cached = grp->cached ? hgroup_cached(grp, i) : nullptr;
        CN_TRY(args_copy(ctx, &item, cached, batch, row, args, HGROUP_ARGS_BYTES));
        const val_ref *values = (const val_ref *)(const void *)args;
        ctx->entry = item.entry;
        cn_status status = item.vt->step(ctx, state, values, item.n_args);
        args_release(ctx, values, item.n_args);
        CN_TRY(status);
    }
    return CN_OK;
}

/* The key bytes of the row, built when build_key, and its values written to the values area when write_vals. A value
 * is written as it is read: an expression's value borrows the scratch until its next evaluation. */
static cn_status hgroup_keys(exec_op *oper, const struct exec_batch *batch, uint32_t row, const val_ref *direct,
                             bool build_key, bool write_vals, uint32_t *key_len, uint32_t *vals_len)
{
    struct hgroup_priv *grp = hgroup_of(oper);
    struct exec_ctx *ctx = exec_op_ctx(oper);
    uint8_t *buf = grp->buf.ptr;
    base_wcursor vals = {buf + HGROUP_VALS, buf + HGROUP_VALS + HGROUP_VALS_BYTES};
    struct fn_hash hash;
    struct order_sink sink = {.base = {order_write}, .buf = buf + HGROUP_KEY, .hash = &hash};
    for (uint32_t i = 0; i < grp->n_keys; i++) {
        uint8_t small[FMT_INLINE_VALUE_MAX];
        val_ref value;
        if (direct) value = direct[i];
        else CN_TRY(hgroup_key(ctx, grp, i, batch, row, small, &value));
        if (write_vals && !exec_value_write(&vals, &value)) return CN_ERR_INTERNAL;
        if (!build_key) continue;
        val_ref keyed = value;
        exec_mode_value(grp->mode, &keyed);
        CN_TRY(val_key(&keyed, grp->mode, ctx->run.pool, &sink.base));
    }
    if (build_key) {
        *key_len = sink.len;
        if (sink.len > EXEC_KEY_WINDOW) (void)fn_hash_end(&hash, sink.buf + EXEC_KEY_WINDOW);
    }
    *vals_len = (uint32_t)(vals.p - (buf + HGROUP_VALS));
    return CN_OK;
}

/* The record already owns the full values, including the references to spilled bodies. */
static cn_status hgroup_equal(void *arg, struct exec_hg_rec *rec, cn_slice values, bool *same)
{
    exec_op *oper = arg;
    struct hgroup_priv *grp = hgroup_of(oper);
    struct exec_ctx *ctx = exec_op_ctx(oper);
    uint8_t *body = exec_hg_body(rec);
    base_cursor a = {body + grp->states_len, body + rec->body_len}, b = {values.ptr, values.ptr + values.len};
    *same = true;
    for (uint32_t i = 0; i < grp->n_keys && *same; i++) {
        val_ref x, y;
        int8_t ord;
        uint8_t rel;
        if (!exec_value_read(&a, &x) || !exec_value_read(&b, &y)) return CN_ERR_CORRUPT_TEMP;
        exec_mode_value(grp->mode, &x);
        exec_mode_value(grp->mode, &y);
        CN_TRY(val_compare(&x, &y, grp->mode, ctx->vals, &ord, &rel));
        *same = ord == 0;
    }
    return CN_OK;
}

/* One input row: its key bytes and its record found or made. With plain keys the values are written only
 * for a new record, the keys being read again then. */
static cn_status hgroup_lookup(exec_op *oper, struct exec_batch *batch, uint32_t row, const val_ref *direct,
                               struct exec_hg_rec **out)
{
    struct hgroup_priv *grp = hgroup_of(oper);
    uint8_t *buf = grp->buf.ptr;
    uint32_t key_len = 0;
    uint32_t vals_len = 0;
    CN_TRY(hgroup_keys(oper, batch, row, direct, true, !grp->keys_plain, &key_len, &vals_len));
    const uint64_t hash = exec_hg_hash(buf + HGROUP_KEY, key_len);
    struct exec_hg_rec *rec = nullptr;
    if (grp->keys_plain && key_len > EXEC_KEY_WINDOW)
        CN_TRY(hgroup_keys(oper, batch, row, direct, false, true, &key_len, &vals_len));
    CN_TRY(exec_hg_find(grp->hg, hash, buf + HGROUP_KEY, key_len, (cn_slice){buf + HGROUP_VALS, vals_len}, &rec));
    if (rec == nullptr) {
        if (grp->keys_plain && key_len <= EXEC_KEY_WINDOW)
            CN_TRY(hgroup_keys(oper, batch, row, direct, false, true, &key_len, &vals_len));
        CN_TRY(hgroup_insert(oper, hash, key_len, vals_len, &rec));
    }
    *out = rec;
    return CN_OK;
}

/* The items hgroup_step takes from the batch's columns: no filter, a step_fixed, and no argument or one argument that
 * is a plain fixed-width column of this batch. */
static uint64_t hgroup_fixed_items(const struct hgroup_priv *grp, const struct exec_batch *batch)
{
    uint64_t bits = 0;
    if (!grp->cached) return bits;
    for (uint32_t i = 0; i < grp->n_items && i < FIXED_ITEMS; i++) {
        const struct agg_cached *cached = hgroup_cached(grp, i);
        const struct agg_item *item = &cached->item;
        if (item->vt->step_fixed == nullptr || item->distinct || item->has_filter || item->n_order != 0 ||
            item->n_args > 1)
            continue;
        if (item->n_args == 1) {
            const uint32_t col = cached->arg_col[0];
            if (col >= exec_batch_direct(batch) || exec_col_kind_of(batch, col) != EXEC_COL_FIXED8) continue;
            const uint8_t flags = exec_col_flags_of(batch, col);
            if (flags != (uint8_t)(FMT_TAG_INTEGER << EXEC_COL_TAG_SHIFT) &&
                flags != (uint8_t)(FMT_TAG_FLOAT << EXEC_COL_TAG_SHIFT))
                continue;
        }
        bits |= UINT64_C(1) << i;
    }
    return bits;
}

/* Cache exact short string keys between blocks. Only a spill can recycle a record during input. */
static cn_status span_record(exec_op *oper, struct exec_group_slot **cache, uint64_t text, uint64_t number,
                             uint32_t str, struct exec_hg_rec **rec)
{
    uint64_t key = text | (number << 56) | ((uint64_t)str << 7);
    uint64_t hash = (key ^ (key >> 32)) * 0xA0761D6478BD642Full;
    struct exec_group_slot *table = cache[cache[1] ? hash >> 63 : 0];
    struct exec_group_slot *slot = nullptr;
    for (uint32_t i = 0; i < 12; i++) {
        slot = &table[((hash >> 52) + i) % EXEC_GROUP_SLOTS];
        if (!slot->rec) break;
        if (slot->key == key) {
            *rec = slot->rec;
            return CN_OK;
        }
    }
    val_ref keys[2];
    keys[str] = (val_ref){.tag = FMT_TAG_STRING, .u.s = {(const uint8_t *)&text + 1, text & 255}};
    keys[1 - str] = (val_ref){.tag = FMT_TAG_INTEGER, .u.i = (int64_t)number};
    struct hgroup_priv *grp = hgroup_of(oper);
    if (exec_hg_spills(grp->hg)) return hgroup_lookup(oper, nullptr, 0, keys, rec);
    CN_TRY(hgroup_lookup(oper, nullptr, 0, keys, rec));
    if (exec_hg_spills(grp->hg)) {
        memset(cache[0], 0, EXEC_GROUP_SLOTS * sizeof **cache);
        if (cache[1]) memset(cache[1], 0, EXEC_GROUP_SLOTS * sizeof **cache);
    } else *slot = (struct exec_group_slot){key, *rec};
    return CN_OK;
}

/* Length and bytes fit in a word. Overlap the two loads to stay within the encoded value. */
static uint64_t short_text(cn_slice body)
{
    if (body.len >= 4) {
        uint32_t first, last;
        memcpy(&first, body.ptr, 4);
        memcpy(&last, body.ptr + body.len - 4, 4);
        return first | (uint64_t)last << ((body.len - 4) * 8);
    }
    return body.ptr[0] | (body.len > 1 ? (uint64_t)body.ptr[1] << 8 : 0) |
           (body.len > 2 ? (uint64_t)body.ptr[2] << 16 : 0);
}

/* Raw strings have no reusable dictionary codes. Keep the table's exact order by sorting (hash, arrival).
 * A different type, embedded zero, refused slab or hash collision sends the run to the normal table. */
static cn_status distinct_raw(exec_op *oper, const struct exec_span *span, uint32_t n, bool *taken)
{
    struct hgroup_priv *grp = hgroup_of(oper);
    bool fits = false;
    CN_TRY(exec_radix_room(oper, &grp->run, n, &fits));
    if (!fits) return CN_OK;
    struct exec_radix *run = grp->run;
    for (uint32_t i = 0; i < n; i++) {
        const struct fmt_value_ref value = exec_span_value(span, i);
        const cn_slice body = value.body;
        if (value.tag != FMT_TAG_STRING || !body.len || body.len > 8 || body.ptr[0] + 1u != body.len ||
            memchr(body.ptr + 1, 0, (size_t)body.len - 1)) return CN_OK;
        // The text is its own sort key: equal texts end up side by side without a hash.
        struct exec_pair *p = exec_pair_at(run, run->rows + i);
        p->second = short_text(body);
        p->first = p->second & exec_hg_test_mask;
    }
    run->rows += n;
    *taken = true;
    return CN_OK;
}

static cn_status distinct_flush(exec_op *oper)
{
    struct hgroup_priv *grp = hgroup_of(oper);
    struct exec_radix *run = grp->run;
    for (uint32_t i = 0; i < run->rows; i++) {
        uint64_t *text = &exec_pair_at(run, i)->second;
        val_ref value = {.tag = FMT_TAG_STRING, .u.s = {(const uint8_t *)text + 1, *text & 255}};
        struct exec_hg_rec *rec;
        CN_TRY(hgroup_lookup(oper, nullptr, 0, &value, &rec));
    }
    exec_radix_close(oper, &grp->run);
    return CN_OK;
}

cn_status exec_group_span(exec_op *oper, const struct exec_span *cols, uint32_t n_cols, uint32_t n,
                          struct exec_group_slot **cache, bool *taken)
{
    struct hgroup_priv *grp = hgroup_of(oper);
    if (!grp->keys_plain || grp->n_keys > 2 || grp->mode != VAL_CMP_CYPHER || exec_hg_spills(grp->hg)) return CN_OK;
    uint32_t str = UINT32_MAX;
    const struct exec_span *strings = nullptr, *ints = nullptr;
    for (uint32_t i = 0; i < grp->n_keys; i++) {
        uint32_t col = grp->distinct ? i : grp->key_col[i];
        if (col >= n_cols || !cols[col].numbers) return CN_OK;
        if (cols[col].values->tag == FMT_TAG_INTEGER) ints = &cols[col];
        else if ((!cols[col].numbers->tag || cols[col].numbers->tag == FMT_TAG_STRING) && !strings) {
            strings = &cols[col];
            str = i;
        } else return CN_OK;
    }
    if (!strings) return CN_OK;
    if (grp->run || (!grp->grouped && grp->distinct && grp->n_keys == 1 && !strings->values->scalar &&
                     exec_col_kind_of(exec_out(oper), 0) == EXEC_COL_CELL && !exec_col_flags_of(exec_out(oper), 0)))
        return distinct_raw(oper, strings, n, taken);
    grp->grouped = true;
    uint32_t count_off = UINT32_MAX, avg_off = UINT32_MAX, off = 0;
    for (uint32_t i = 0; i < grp->n_items; i++) {
        const struct agg_cached *entry = hgroup_cached(grp, i);
        const struct agg_item *item = &entry->item;
        if (item->has_filter || item->distinct || item->n_order) return CN_OK;
        enum exec_reduction kind = exec_reduction_of(item->vt);
        if (kind == REDUCE_COUNT && !item->n_args && count_off == UINT32_MAX) count_off = off;
        else if (kind == REDUCE_AVG && item->n_args == 1 && !ints) {
            uint32_t col = entry->arg_col[0];
            if (col >= n_cols || !cols[col].numbers || cols[col].values->tag != FMT_TAG_INTEGER) return CN_OK;
            ints = &cols[col];
            avg_off = off;
        } else return CN_OK;
        off = state_next(off, item->vt->state_bytes);
    }
    const struct fmt_value_ref *values = strings->values;
    const bool packed = strings->numbers->tag != 0;
    uint64_t numbers[FMT_BLOCK_ROWS_MAX];
    if (packed) fmt_numbers_read(strings->numbers, strings->at, n, numbers);
    uint64_t text[FMT_BLOCK_ROWS_MAX + 1] = {0};
    uint8_t used[FMT_BLOCK_ROWS_MAX];
    uint8_t codes[FMT_BLOCK_ROWS_MAX];
    uint32_t size = 0;
    const uint32_t key_max = grp->n_keys == 2 ? 7u : 8u;
    // A packed block's dictionary holds each entry once, in first-use order: its codes run 1 to n_dict.
    const uint32_t n_dict = packed ? strings->numbers->n_dict : 0;
    if (n_dict > FMT_BLOCK_ROWS_MAX) return CN_OK;
    for (uint32_t code = 1; code <= n_dict; code++) {
        const cn_slice body = fmt_entry_at(strings->numbers, code).body;
        if (body.len < 2 || body.len > key_max || body.ptr[0] != body.len - 1) return CN_OK;
        text[code] = short_text(body);
        used[size++] = (uint8_t)code;
    }
    if (packed && grp->n_keys == 1 && !ints && count_off == UINT32_MAX) {
        // Keys alone: each entry the span's rows use, once.
        uint64_t seen[FMT_MASK_WORDS + 1] = {0};
        for (uint32_t i = 0; i < n; i++) {
            if (!numbers[i] || numbers[i] > n_dict) return CN_OK;
            seen[numbers[i] / 64] |= 1ull << numbers[i] % 64;
        }
        for (uint32_t w = 0; w <= FMT_MASK_WORDS; w++)
            for (uint64_t bits = seen[w]; bits; bits &= bits - 1) {
                struct exec_hg_rec *rec;
                CN_TRY(span_record(oper, cache, text[64 * w + (uint32_t)__builtin_ctzll(bits)], 0, str, &rec));
            }
        *taken = true;
        return CN_OK;
    }
    for (uint32_t i = 0; i < n; i++) {
        const uint64_t code = packed ? numbers[i] : values[0].scalar ? values[i].scalar : i + 1;
        if ((!packed && values[i].tag != FMT_TAG_STRING) || !code || code > (packed ? n_dict : FMT_BLOCK_ROWS_MAX))
            return CN_OK;
        codes[i] = (uint8_t)code;
        if (packed || text[code]) continue;
        const cn_slice body = values[i].body;
        if (body.len < 2 || body.len > key_max || body.ptr[0] != body.len - 1) return CN_OK;
        text[code] = short_text(body);
        used[size++] = (uint8_t)code;
    }
    if (ints && !exec_span_numbers(ints, n, numbers)) return CN_OK;
    if (grp->n_keys == 2) {
        for (uint32_t i = 0; i < n; i++)
            if (numbers[i] > UINT8_MAX) return CN_OK;
        for (uint32_t i = 0; i < n; i++) {
            struct exec_hg_rec *rec;
            CN_TRY(span_record(oper, cache, text[codes[i]], numbers[i], str, &rec));
            if (count_off != UINT32_MAX) (*(uint64_t *)(void *)(exec_hg_body(rec) + count_off))++;
        }
    } else {
        struct bin { __int128 sum; uint32_t count; };
        struct bin *bins = (struct bin *)((uint8_t *)grp->buf.ptr + HGROUP_ARGS);
        static_assert((FMT_BLOCK_ROWS_MAX + 1) * sizeof(struct bin) <= HGROUP_ARGS_BYTES);
        for (uint32_t i = 0; i < size; i++) bins[used[i]] = (struct bin){0};
        for (uint32_t i = 0; i < n; i++) {
            struct bin *bin = &bins[codes[i]];
            bin->count++;
            if (ints) bin->sum += (int64_t)numbers[i];
        }
        for (uint32_t i = 0; i < size; i++) {
            uint32_t code = used[i];
            if (!bins[code].count) continue; // an entry of rows the span leaves out
            struct exec_hg_rec *rec;
            CN_TRY(span_record(oper, cache, text[code], 0, str, &rec));
            uint8_t *body = exec_hg_body(rec);
            if (count_off != UINT32_MAX) *(uint64_t *)(void *)(body + count_off) += bins[code].count;
            if (avg_off != UINT32_MAX && !exec_sum_ints(body + avg_off, bins[code].sum, bins[code].count))
                return fn_type_error(exec_op_ctx(oper));
        }
    }
    *taken = true;
    return CN_OK;
}

static cn_status hgroup_push(exec_op *oper, struct exec_batch *batch)
{
    struct hgroup_priv *grp = hgroup_of(oper);
    if (grp->run) CN_TRY(distinct_flush(oper));
    const uint64_t fixed_items = hgroup_fixed_items(grp, batch);
    const uint32_t col = grp->distinct ? 0 : grp->keys_plain ? grp->key_col[0] : UINT32_MAX;
    const struct exec_cell *cells = grp->n_keys == 1 && exec_col_kind_of(batch, col) == EXEC_COL_CELL
                                        ? exec_col_cells(batch, col) : nullptr;
    // A heap offset identifies one string in this batch. A spill recycles all record pointers.
    struct exec_hg_rec *records[128] = {0};
    uint64_t codes[128];
    if (exec_hg_spills(grp->hg)) cells = nullptr;
    for (; grp->pos < exec_live_count(batch); grp->pos++) {
        uint32_t row = exec_live_row(batch, grp->pos);
        struct exec_hg_rec *rec = nullptr;
        if (cells && cells[row].tag == FMT_TAG_STRING && cells[row].u.len) {
            uint64_t code = ((uint64_t)cells[row].heap_off << 32) | cells[row].u.len;
            uint32_t slot = (cells[row].heap_off * 2654435761u) >> 25;
            if (records[slot] && codes[slot] == code) {
                rec = records[slot];
            } else {
                CN_TRY(hgroup_lookup(oper, batch, row, nullptr, &rec));
                if (exec_hg_spills(grp->hg)) cells = nullptr;
                records[slot] = rec;
                codes[slot] = code;
            }
        } else {
            CN_TRY(hgroup_lookup(oper, batch, row, nullptr, &rec));
            if (cells && exec_hg_spills(grp->hg)) cells = nullptr;
        }
        if (grp->n_items) CN_TRY(hgroup_step(oper, batch, row, rec, fixed_items));
    }
    grp->pos = 0;
    return CN_OK;
}

/* The AggFanout columns of a group's row: the keys are already out; the packed states come from the record's states,
 * followed by each choosing item's value, whose reference passes to the Aggregate that reads the row. */
static cn_status hgroup_fanout(exec_op *oper, struct exec_batch *out, uint8_t *body)
{
    struct hgroup_priv *grp = hgroup_of(oper);
    struct exec_ctx *ctx = exec_op_ctx(oper);
    uint8_t *packed = (uint8_t *)grp->buf.ptr + HGROUP_ARGS;
    base_wcursor chosen = {packed + grp->fixed_len, packed + HGROUP_ARGS_BYTES};
    uint32_t off = 0;
    for (uint32_t i = 0; i < grp->n_items; i++) {
        struct agg_item item;
        CN_TRY(hgroup_item(ctx, grp, i, &item));
        if (item.fixed_off != UINT32_MAX) {
            memcpy(packed + item.fixed_off, body + off, item.vt->state_bytes);
        } else {
            val_ref value;
            ctx->entry = item.entry;
            CN_TRY(item.vt->finalize(ctx, body + off, &value));
            item.vt->close(ctx, body + off); /* the row carries the count finalize handed over */
            if (!exec_value_write(&chosen, &value)) return CN_ERR_INTERNAL;
        }
        off = state_next(off, item.vt->state_bytes);
    }
    const uint32_t base_col = grp->n_keys;
    val_ref value = {.tag = FMT_TAG_INTEGER, .u.i = grp->n_items};
    CN_TRY(exec_batch_cell_set(ctx, out, base_col + PLAN_FANOUT_ORDINAL, &value));
    value = (val_ref){.tag = FMT_TAG_BYTES};
    CN_TRY(exec_batch_cell_set(ctx, out, base_col + PLAN_FANOUT_ORDER, &value));
    value = (val_ref){.tag = FMT_TAG_NULL};
    CN_TRY(exec_batch_cell_set(ctx, out, base_col + PLAN_FANOUT_VALUE, &value));
    value = (val_ref){.tag = FMT_TAG_INTEGER, .u.i = 0};
    CN_TRY(exec_batch_cell_set(ctx, out, base_col + PLAN_FANOUT_IDENTITY, &value));
    // An unused decimal accumulator would otherwise take a separate temp large value per group.
    uint32_t bytes = (uint32_t)(chosen.p - packed);
    if (bytes == grp->fixed_len && bytes > FMT_INLINE_VALUE_MAX)
        while (bytes && packed[bytes - 1] == 0) bytes--;
    value = (val_ref){.tag = FMT_TAG_BYTES, .u.s = {packed, bytes}};
    return exec_cell_put(ctx, out, base_col + PLAN_FANOUT_STATE, &value);
}

/* The choosing items' states of a record whose row was not given keep no reference. */
static void hgroup_unchoose(struct exec_ctx *ctx, const struct hgroup_priv *grp, uint8_t *body)
{
    uint32_t off = 0;
    for (uint32_t i = 0; i < grp->n_items; i++) {
        struct agg_item item;
        if (hgroup_item(ctx, grp, i, &item) != CN_OK) return;
        ctx->entry = item.entry;
        if (item.fixed_off == UINT32_MAX) item.vt->close(ctx, body + off);
        off = state_next(off, item.vt->state_bytes);
    }
}

/* One output row of a record: its key values, then for HASH_AGG the AggFanout columns; the record's references go
 * after the cells took their own. */
static cn_status hgroup_out(exec_op *oper, struct exec_batch *out, struct exec_hg_rec *rec)
{
    struct hgroup_priv *grp = hgroup_of(oper);
    struct exec_ctx *ctx = exec_op_ctx(oper);
    uint8_t *body = exec_hg_body(rec);
    base_cursor cur = {body + grp->states_len, body + rec->body_len};
    CN_TRY(exec_batch_row_begin(out));
    cn_status status = CN_OK;
    for (uint32_t i = 0; status == CN_OK && i < grp->n_keys; i++) {
        val_ref value;
        if (exec_value_read(&cur, &value))
            status = exec_batch_cell_set(ctx, out, i, &value);
        else
            status = CN_ERR_CORRUPT_TEMP;
    }
    if (status == CN_OK && !grp->distinct) status = hgroup_fanout(oper, out, body);
    if (status == CN_OK)
        status = exec_batch_row_end(ctx, out);
    else
        exec_batch_row_abort(ctx, out);
    if (status != CN_OK) hgroup_unchoose(ctx, grp, body);
    cn_status released = hgroup_refs(ctx, grp, rec, false);
    return status != CN_OK ? status : released;
}

static cn_status distinct_output(exec_op *oper, struct exec_radix *run, struct exec_batch *out)
{
    struct exec_cell *cells = exec_col_cells(out, 0);
    while (run->pos < run->rows && out->rows < out->capacity) {
        uint32_t i = run->pos++;
        uint64_t text = exec_pair_at(run, i)->second;
        if (i && text == exec_pair_at(run, i - 1)->second) continue;
        uint32_t len = (uint32_t)(text & 255), pos = out->heap_start + out->heap_used;
        memcpy((uint8_t *)out + pos, (uint8_t *)&text + 1, len);
        cells[out->rows++] = (struct exec_cell){.tag = FMT_TAG_STRING, .heap_off = pos, .u.len = len};
        out->heap_used += len;
    }
    exec_rows_valid(out, 0, 0, out->rows);
    return run->pos == run->rows ? CN_EOF : exec_emit(oper);
}

static cn_status hgroup_finish(exec_op *oper)
{
    struct hgroup_priv *grp = hgroup_of(oper);
    struct exec_batch *out = exec_out(oper);
    if (oper->phase == FIN_DONE) return CN_EOF;
    if (!grp->finishing) {
        if (grp->run) {
            CN_TRY(exec_radix_sort(oper, grp->run));
            for (uint32_t i = 1; i < grp->run->rows; i++) {
                struct exec_pair *a = exec_pair_at(grp->run, i - 1), *b = exec_pair_at(grp->run, i);
                if (a->first == b->first && a->second != b->second) {
                    CN_TRY(distinct_flush(oper));
                    break;
                }
            }
        }
        CN_TRY(exec_hg_finish(grp->hg));
        grp->finishing = true;
    }
    if (grp->run) return distinct_output(oper, grp->run, out);
    for (;;) {
        if (!exec_batch_room(out)) return exec_emit(oper);
        struct exec_hg_rec *rec = nullptr;
        cn_status status = exec_hg_next(grp->hg, &rec);
        if (status == CN_EOF) {
            oper->phase = FIN_DONE;
            return CN_EOF;
        }
        CN_TRY(status);
        CN_TRY(hgroup_out(oper, out, rec));
    }
}

static cn_status hgroup_park(exec_op *oper)
{
    const struct hgroup_priv *grp = hgroup_of(oper);
    return grp->finishing ? exec_hg_park(grp->hg) : CN_OK;
}

static cn_status hgroup_open(exec_op *oper, struct exec_ctx *ctx)
{
    struct hgroup_priv *grp = hgroup_of(oper);
    struct plan_node node;
    struct plan_aggregate params = {0};
    struct plan_sem sem;
    uint64_t n_keys = 0;
    CN_TRY(exec_node_get(ctx, oper->node, &node));
    grp->distinct = node.op == PLAN_OP_HASH_DISTINCT;
    grp->cached = false;
    grp->keys_plain = false;
    grp->finishing = false;
    grp->pos = 0;
    grp->keys = 0;
    grp->items = 0;
    grp->n_items = 0;
    grp->fixed_len = 0;
    grp->states_len = 0;
    CN_TRY(plan_sem_get(ctx->arena, &sem));
    grp->mode = exec_group_mode(sem.cmp_mode != 0 ? sem.cmp_mode : VAL_CMP_CYPHER);
    if (grp->distinct) {
        grp->keys_plain = true;
        CN_TRY(plan_list_count(ctx->arena, node.columns, &n_keys));
    } else {
        CN_TRY(exec_object_get(ctx, node.params, &params, sizeof params));
        CN_TRY(exec_exprs_open(ctx, params.keys, &grp->keys, &grp->n_keys));
        n_keys = grp->n_keys;
        CN_TRY(agg_items_open(oper, ctx, params.functions, &grp->items, &grp->n_items, &grp->fixed_len));
    }
    if (n_keys == 0 || n_keys > HGROUP_KEYS_MAX) return CN_ERR_INTERNAL;
    grp->n_keys = (uint32_t)n_keys;
    uint32_t n_chosen = 0;
    for (uint32_t i = 0; i < grp->n_items; i++) {
        struct agg_item item;
        CN_TRY(hgroup_item(ctx, grp, i, &item));
        const bool chosen = item.fixed_off == UINT32_MAX && exec_agg_chooses(item.vt) && item.n_order == 0;
        n_chosen += chosen;
        if ((item.fixed_off == UINT32_MAX && !chosen) || item.n_args > HGROUP_ITEM_ARGS_MAX ||
            n_chosen > EXEC_AGG_CHOSEN_MAX)
            return CN_ERR_INTERNAL;
        grp->states_len = state_next(grp->states_len, item.vt->state_bytes);
    }
    CN_TRY(exec_op_slab(oper, &grp->buf));
    if (!grp->distinct) {
        CN_TRY(exec_op_slab(oper, &grp->cache));
        if (cache_fits(0, grp->n_keys, grp->n_items)) {
            CN_TRY(cache_fill(ctx, grp->keys, grp->n_keys, grp->items, grp->n_items, grp->cache.ptr));
            grp->cached = true;
            struct exec_expr *progs = (struct exec_expr *)(void *)grp->cache.ptr;
            grp->keys_plain = true;
            for (uint32_t i = 0; i < grp->n_keys; i++) {
                CN_TRY(exec_expr_column(&progs[i], &grp->key_col[i]));
                grp->keys_plain = grp->keys_plain && grp->key_col[i] != UINT32_MAX;
            }
        }
    }
    return exec_hg_open(
        &grp->hg, &ctx->run,
        &(struct exec_hg_spec){
            .min_slabs = EXEC_HG_MIN_SLABS, .extra_slabs = oper->slabs_extra, .state_bytes = grp->states_len,
            .merge = hgroup_merge, .equal = hgroup_equal, .ctx = oper});
}

bool exec_partial_ok(exec_op *oper)
{
    struct exec_ctx *ctx = exec_op_ctx(oper);
    bool global = oper->kind == PLAN_OP_AGGREGATE;
    struct agg_priv *agg = global ? priv_of(oper) : nullptr;
    struct hgroup_priv *grp = global ? nullptr : hgroup_of(oper);
    if (global && (agg->is_paged || agg->n_keys || agg->fanout)) return false;
    uint32_t n = global ? agg->n_items : grp->n_items;
    for (uint32_t i = 0; i < n; i++) {
        struct agg_item item;
        if ((global ? item_get(ctx, agg, i, &item) : hgroup_item(ctx, grp, i, &item)) != CN_OK) return false;
        if (item.distinct || item.n_order || (!exec_reduction_of(item.vt) && item.entry != exec_agg_row_sum()))
            return false;
    }
    return true;
}

cn_status exec_partial_merge(exec_op *dest, exec_op *src)
{
    struct exec_ctx *ctx = exec_op_ctx(dest);
    if (dest->kind == PLAN_OP_AGGREGATE) {
        struct agg_priv *a = priv_of(dest), *b = priv_of(src);
        if (!b->rows) return CN_OK;
        for (uint32_t i = 0; i < a->n_items; i++) {
            struct agg_item item;
            CN_TRY(item_get(ctx, a, i, &item));
            uint8_t *acc = (uint8_t *)a->states.ptr + item.state_off;
            uint8_t *next = (uint8_t *)b->states.ptr + item.state_off;
            ctx->entry = item.entry;
            if (exec_agg_chooses(item.vt)) CN_TRY(hgroup_choose(ctx, &item, acc, next));
            else CN_TRY(item.vt->merge(ctx, acc, next));
        }
        a->rows += b->rows;
        return CN_OK;
    }
    struct hgroup_priv *a = hgroup_of(dest), *b = hgroup_of(src);
    if (a->run && b->run) {
        for (uint32_t i = 0; i < b->run->rows;) {
            uint32_t n = EXEC_PAIRS - a->run->rows % EXEC_PAIRS;
            if (n > EXEC_PAIRS - i % EXEC_PAIRS) n = EXEC_PAIRS - i % EXEC_PAIRS;
            if (n > b->run->rows - i) n = b->run->rows - i;
            bool fits = false;
            CN_TRY(exec_radix_room(dest, &a->run, n, &fits));
            if (!fits) return CN_ERR_NO_GRANT;
            memcpy(exec_pair_at(a->run, a->run->rows), exec_pair_at(b->run, i), n * sizeof(struct exec_pair));
            a->run->rows += n;
            i += n;
        }
        return CN_OK;
    }
    if (a->run) CN_TRY(distinct_flush(dest));
    if (b->run) CN_TRY(distinct_flush(src));
    CN_TRY(exec_hg_finish(b->hg));
    for (;;) {
        struct exec_hg_rec *rec, *acc;
        cn_status status = exec_hg_next(b->hg, &rec);
        if (status == CN_EOF) return CN_OK;
        CN_TRY(status);
        if (sch_cancelled(ctx->owner)) return CN_ERR_CANCELLED;
        CN_TRY(exec_hg_find(a->hg, rec->hash, exec_hg_key(rec), rec->key_len,
                            (cn_slice){exec_hg_body(rec) + b->states_len, rec->body_len - b->states_len}, &acc));
        if (acc) {
            CN_TRY(hgroup_merge(dest, acc, rec));
        } else {
            CN_TRY(exec_hg_insert(a->hg, rec->hash, exec_hg_key(rec), rec->key_len, rec->body_len, &acc));
            memcpy(exec_hg_body(acc), exec_hg_body(rec), rec->body_len);
        }
    }
}

static void hgroup_close(exec_op *oper)
{
    struct hgroup_priv *grp = hgroup_of(oper);
    exec_radix_close(oper, &grp->run);
    exec_hg_close(grp->hg);
    grp->hg = nullptr;
    if (grp->buf.ptr != nullptr) exec_op_slab_put(oper, grp->buf);
    grp->buf = (mem_slab){0};
    if (grp->cache.ptr != nullptr) exec_op_slab_put(oper, grp->cache);
    grp->cache = (mem_slab){0};
}

const exec_vtab exec_hgroup_vtab = {hgroup_open,  hgroup_push,    hgroup_finish, hgroup_park,
                                    exec_no_park, exec_no_shrink, hgroup_close};

const exec_vtab exec_fanout_vtab = {fanout_open,  fanout_push,    nullptr,     exec_no_park,
                                    exec_no_park, exec_no_shrink, fanout_close};

const exec_vtab exec_aggregate_vtab = {agg_open, agg_push, agg_finish, agg_park, agg_unpark, exec_no_shrink, agg_close};
