#include "exec_internal.h"
#include "store_rebuild.h"

/* One write of a row, made from the operator's parameters at open; a row runs its steps in order. */
enum : uint8_t { W_NODE = 1, W_REL, W_PROP, W_LABEL_ADD, W_LABEL_DEL, W_DELETE, W_PROPS };
struct wstep {
    uint8_t kind;
    uint8_t detach;
    uint8_t replace; /* PROPS: SET n = value; otherwise n += value */
    uint8_t cardinality;
    uint32_t col; /* NODE, REL: the output column (or PLAN_COL_NONE); PROP, LABEL: the target column */
    uint32_t from_col;
    uint32_t to_col;
    uint32_t n_labels;
    uint32_t n_props;
    bool independent;
    uint64_t key;      /* PROP: the key; LABEL: the label; REL: the type */
    plan_ref labels;   /* NODE: a list of label ids */
    plan_ref keys;     /* NODE, REL: a list of key ids, one per compiled value */
    plan_ref values;   /* compiled: NODE, REL the property values; PROP the value (0: remove); DELETE the target;
                        * PROPS the map or element whose properties it writes */
    plan_ref key_expr; /* PROP: the compiled expression naming the key per row, with key PLAN_ID_ANY */
};

/* The scratch slab: the contents of each of the row's first MADE_SLAB steps, the paged array used to store it in the
 * steps after them, the first label ids that have been written (a paged array stores the ones after LABELS_SLAB), and
 * then a chunk of properties: the ids that a SET n = value removes, or the key-value pairs that a SET copies from
 * another element. The value being written is at its end. */
struct made {
    uint32_t col;
    uint32_t pad;
    val_ref v;
};
struct made_more {
    struct pc_array more;
    uint64_t open;
};
enum : uint32_t {
    MADE_SLAB = 500,
    MORE_AT = MADE_SLAB * sizeof(struct made),
    LABELS_AT = MORE_AT + sizeof(struct made_more),
    LABELS_SLAB = 112,
};
struct held {
    val_ref value;
    uint8_t bytes[FMT_INLINE_VALUE_MAX];
};
enum : uint32_t {
    PROPS_AT = LABELS_AT + LABELS_SLAB * sizeof(uint64_t),
    HELD_AT = MEM_SLAB_BYTES - sizeof(struct held),
    PROPS_CHUNK = (HELD_AT - PROPS_AT) / sizeof(uint64_t) - 1,
};
static_assert(PROPS_AT + 2 * FMT_INLINE_VALUE_MAX <= HELD_AT && HELD_AT % alignof(struct held) == 0);
/* The phase of a whole-map write. Below PH_SET it removes the target's properties (0 collects a chunk of ids, k removes
 * the k-th). From PH_SET on, it counts the entries written so far, with PH_KEY set once the key id of the current entry
 * is in key_id. */
enum : uint32_t { PH_SET = 1u << 31, PH_KEY = 1u << 30, PH_COUNT = PH_KEY - 1 };

/* Names unknown at compile time, by kind (label, relationship type, property key). The first row interns them,
 * NAME_CHUNK at a time, through the scratch slab. Until then, a step names one as NAME_REF | kind << 32 | its index. */
enum : uint32_t { NAME_KINDS = 3, NAME_CHUNK = 60 };
enum : uint64_t { NAME_REF = 1ull << 63 };
static_assert(NAME_CHUNK * (sizeof(val_ref) + sizeof(uint64_t) + FMT_INLINE_VALUE_MAX) <= MEM_SLAB_BYTES);

enum : uint8_t { TARGET_COLLECT = 1, TARGET_REPLAY, TARGET_STREAM };

struct write_state {
    struct store_wstate ws; /* the current change, zeroed before each */
    plan_ref steps;
    uint64_t graph;
    uint64_t set_id; /* the label set interned for the current step, kept across a wait */
    uint64_t key_id; /* the property key a row names, kept across a wait */
    uint64_t parent_key, ordinal;
    bool gremlin, selected, check_properties, held;
    uint32_t assigned;
    plan_ref names[NAME_KINDS];
    plan_ref name_ids[NAME_KINDS];
    uint32_t n_names[NAME_KINDS];
    uint32_t resolving; /* the kind being interned, NAME_KINDS when done */
    uint32_t resolved;  /* the names of that kind done */
    mem_slab scratch;
    mem_slab deleted; /* a batch of (graph, node) bound for the statement's deleted-node list */
    mem_slab arg;     /* Merge: its outer row, the Argument's one row */
    mem_slab comb;    /* Merge: the row its writes read, the outer row then the match row */
    uint32_t n_steps;
    uint32_t pos;
    uint32_t installed, detached;
    bool prepared;
    uint8_t collect;
    uint32_t step;
    uint32_t phase;
    uint32_t first, end; /* the steps of the current row */
    uint32_t on_match;   /* Merge: create and ON CREATE steps before it, ON MATCH steps from it */
    uint32_t n_args;     /* Merge: the outer row's columns, before the match row's in comb */
    uint32_t created_col;
    uint8_t emitting; /* the row's writes are done and its output row is pending */
    uint8_t saved;    /* the resolved names are in the statement's compile cache */
    uint8_t built;    /* the current row's step range (and Merge's comb row) is set */
    uint8_t merge, null_error, matched, created, keep_null;
};

/* What open and the name interning give, kept per node so a reopen (per outer row) does neither again. */
struct write_plan {
    plan_ref steps;
    uint64_t graph;
    plan_ref names[NAME_KINDS];
    plan_ref name_ids[NAME_KINDS];
    uint32_t n_names[NAME_KINDS];
    uint32_t resolving;
    uint32_t n_steps;
    uint32_t on_match;
    uint32_t created_col;
    uint8_t merge, null_error;
};

static void plan_take(struct write_state *state, const struct write_plan *plan)
{
    state->steps = plan->steps;
    state->graph = plan->graph;
    memcpy(state->names, plan->names, sizeof state->names);
    memcpy(state->name_ids, plan->name_ids, sizeof state->name_ids);
    memcpy(state->n_names, plan->n_names, sizeof state->n_names);
    state->resolving = plan->resolving;
    state->n_steps = plan->n_steps;
    state->on_match = plan->on_match;
    state->created_col = plan->created_col;
    state->merge = plan->merge;
    state->null_error = plan->null_error;
}

static cn_status plan_save(struct exec_ctx *ctx, plan_ref node, const struct write_state *state)
{
    struct write_plan plan = {.steps = state->steps,
                              .graph = state->graph,
                              .resolving = state->resolving,
                              .n_steps = state->n_steps,
                              .on_match = state->on_match,
                              .created_col = state->created_col,
                              .merge = state->merge,
                              .null_error = state->null_error};
    memcpy(plan.names, state->names, sizeof plan.names);
    memcpy(plan.name_ids, state->name_ids, sizeof plan.name_ids);
    memcpy(plan.n_names, state->n_names, sizeof plan.n_names);
    return exec_compiled_save(ctx, node, &plan, sizeof plan);
}
static_assert(sizeof(struct write_state) <= sizeof(((exec_op *)nullptr)->priv));

static struct write_state *wstate_of(exec_op *oper)
{
    return (struct write_state *)(void *)oper->priv;
}

static struct made_more *made_more(const struct write_state *state)
{
    return (struct made_more *)(void *)((uint8_t *)state->scratch.ptr + MORE_AT);
}

static cn_status made_get(const struct write_state *state, uint32_t idx, struct made *out)
{
    if (idx >= MADE_SLAB) return pc_array_get(&made_more(state)->more, idx - MADE_SLAB, out);
    *out = ((const struct made *)state->scratch.ptr)[idx];
    return CN_OK;
}

static cn_status made_set(struct exec_ctx *ctx, struct write_state *state, uint32_t idx, const struct made *made)
{
    struct made_more *paged = made_more(state);
    if (idx < MADE_SLAB) {
        ((struct made *)state->scratch.ptr)[idx] = *made;
        return CN_OK;
    }
    if (!paged->open) CN_TRY(pc_array_open(&paged->more, &ctx->run, sizeof *made, PC_HINT_GROW));
    paged->open = 1;
    return pc_array_set(&paged->more, idx - MADE_SLAB, made);
}

/* Opening: parameters to steps. */

static cn_status step_add(struct exec_ctx *ctx, struct write_state *state, const struct wstep *step_def)
{
    plan_ref ref = 0;
    void *pinned = nullptr;
    CN_TRY(plan_arena_alloc(ctx->arena, sizeof *step_def, &ref));
    CN_TRY(plan_arena_pin(ctx->arena, ref, &pinned));
    memcpy(pinned, step_def, sizeof *step_def);
    plan_arena_unpin(ctx->arena, ref);
    CN_TRY(plan_list_append(ctx->arena, &state->steps, ref));
    state->n_steps++;
    return CN_OK;
}

static cn_status expr_get(struct exec_ctx *ctx, plan_ref ref, struct plan_expr *node_expr)
{
    return exec_object_get(ctx, ref, node_expr, sizeof *node_expr);
}

/* The stand-in id of a name record of kind; binders never intern, so a new name reaches exec this way. */
static cn_status name_add(struct exec_ctx *ctx, struct write_state *state, plan_ref record, uint8_t kind, uint64_t *id)
{
    if (record == 0 || kind < FMT_NAME_LABEL || kind >= FMT_NAME_LABEL + NAME_KINDS) return CN_ERR_INTERNAL;
    uint32_t slot = kind - FMT_NAME_LABEL;
    CN_TRY(plan_list_append(ctx->arena, &state->names[slot], record));
    *id = NAME_REF | (uint64_t)slot << 32 | state->n_names[slot]++;
    return CN_OK;
}

static cn_status id_of(struct exec_ctx *ctx, const struct write_state *state, uint64_t raw, uint64_t *id)
{
    *id = raw;
    if (raw == PLAN_ID_ANY || (raw & NAME_REF) == 0) return CN_OK;
    return plan_list_get(ctx->arena, state->name_ids[((raw & ~NAME_REF) >> 32) % NAME_KINDS], raw & UINT32_MAX, id);
}

/* Turns a list of LABEL expressions of kind into a list of ids. */
static cn_status label_ids(struct exec_ctx *ctx, struct write_state *state, plan_ref exprs, uint8_t kind, plan_ref *ids,
                           uint32_t *n)
{
    uint64_t count = 0;
    CN_TRY(plan_list_count(ctx->arena, exprs, &count));
    for (uint64_t i = 0; i < count; i++) {
        plan_ref ref = 0;
        struct plan_expr node_expr;
        CN_TRY(plan_list_get(ctx->arena, exprs, i, &ref));
        CN_TRY(expr_get(ctx, ref, &node_expr));
        if (node_expr.kind != PLAN_EXPR_LABEL) return CN_ERR_INTERNAL;
        uint64_t id = node_expr.arg;
        if (id == PLAN_ID_ANY) CN_TRY(name_add(ctx, state, node_expr.aux, kind, &id));
        CN_TRY(plan_list_append(ctx->arena, ids, id));
    }
    *n = (uint32_t)count;
    return CN_OK;
}

/* Splits a MAP of PROP children (key id in arg, value in the only child) into keys and compiled values; any other
 * expression goes to *whole, which a step of its own writes. */
static cn_status map_props(struct exec_ctx *ctx, struct write_state *state, plan_ref map, struct wstep *step_def,
                           plan_ref *whole)
{
    if (map == 0) return CN_OK;
    struct plan_expr node_expr;
    CN_TRY(expr_get(ctx, map, &node_expr));
    if (node_expr.kind != PLAN_EXPR_MAP) {
        *whole = map;
        return CN_OK;
    }
    plan_ref values = 0;
    for (uint32_t i = 0; i < node_expr.child_count; i++) {
        plan_ref ref = 0;
        plan_ref value = 0;
        struct plan_expr item;
        CN_TRY(plan_list_get(ctx->arena, node_expr.children, i, &ref));
        CN_TRY(expr_get(ctx, ref, &item));
        if (item.kind != PLAN_EXPR_PROP || item.child_count != 1) return CN_ERR_INTERNAL;
        uint64_t key = item.arg;
        if (key == PLAN_ID_ANY) CN_TRY(name_add(ctx, state, item.aux, FMT_NAME_PROPERTY, &key));
        CN_TRY(plan_list_get(ctx->arena, item.children, 0, &value));
        CN_TRY(plan_list_append(ctx->arena, &step_def->keys, key));
        CN_TRY(plan_list_append(ctx->arena, &values, value));
    }
    return exec_exprs_open(ctx, values, &step_def->values, &step_def->n_props);
}

static cn_status one_value(struct exec_ctx *ctx, plan_ref expr, plan_ref *compiled)
{
    plan_ref list = 0;
    uint32_t n = 0;
    *compiled = 0;
    if (expr == 0) return CN_OK;
    CN_TRY(plan_list_append(ctx->arena, &list, expr));
    return exec_exprs_open(ctx, list, compiled, &n);
}

static cn_status open_create(struct exec_ctx *ctx, struct write_state *state, plan_ref items)
{
    uint64_t count = 0;
    CN_TRY(plan_list_count(ctx->arena, items, &count));
    for (uint64_t i = 0; i < count; i++) {
        plan_ref ref = 0;
        struct plan_create_item item;
        CN_TRY(plan_list_get(ctx->arena, items, i, &ref));
        CN_TRY(exec_object_get(ctx, ref, &item, sizeof item));
        struct wstep step_def = {.col = item.out_col};
        if (item.element == PLAN_ELEMENT_NODE) {
            step_def.kind = W_NODE;
            CN_TRY(label_ids(ctx, state, item.labels, FMT_NAME_LABEL, &step_def.labels, &step_def.n_labels));
        } else if (item.element == PLAN_ELEMENT_RELATIONSHIP) {
            plan_ref type = 0, first = 0;
            uint32_t n = 0;
            struct plan_expr type_expr = {0};
            CN_TRY(plan_list_get(ctx->arena, item.labels, 0, &first));
            CN_TRY(expr_get(ctx, first, &type_expr));
            if (type_expr.kind != PLAN_EXPR_LABEL) { // a type named per row, as Gremlin's mergeE() takes it
                step_def.key = PLAN_ID_ANY;
                CN_TRY(one_value(ctx, first, &step_def.key_expr));
            } else {
                CN_TRY(label_ids(ctx, state, item.labels, FMT_NAME_RTYPE, &type, &n));
                if (n != 1) return CN_ERR_INTERNAL;
                CN_TRY(plan_list_get(ctx->arena, type, 0, &step_def.key));
            }
            if (item.direction == PLAN_DIR_BOTH) return CN_ERR_INTERNAL;
            bool input = item.direction == PLAN_DIR_IN;
            step_def.kind = W_REL;
            step_def.from_col = input ? item.to_col : item.from_col;
            step_def.to_col = input ? item.from_col : item.to_col;
        } else {
            return CN_ERR_INTERNAL;
        }
        plan_ref whole = 0;
        CN_TRY(map_props(ctx, state, item.properties, &step_def, &whole));
        CN_TRY(step_add(ctx, state, &step_def));
        if (whole == 0) continue;
        struct wstep props = {.kind = W_PROPS, .col = item.out_col};
        CN_TRY(one_value(ctx, whole, &props.values));
        CN_TRY(step_add(ctx, state, &props));
    }
    return CN_OK;
}

/* Only expressions that read this row's target or constants may be evaluated before the previous row is installed. */
static cn_status independent_value(struct exec_ctx *ctx, plan_ref ref, uint32_t col, bool *ok)
{
    struct plan_expr root;
    CN_TRY(expr_get(ctx, ref, &root));

    bool arith = root.kind == PLAN_EXPR_ARITH;
    for (uint32_t i = 0; i < (arith ? root.child_count : 1); i++) {
        plan_ref at = ref;
        if (arith) CN_TRY(plan_list_get(ctx->arena, root.children, i, &at));
        struct plan_expr part;
        CN_TRY(expr_get(ctx, at, &part));
        if (part.kind == PLAN_EXPR_CONST || part.kind == PLAN_EXPR_COLUMN) continue;
        if (part.kind != PLAN_EXPR_PROP || part.child_count != 1) return CN_OK;
        CN_TRY(plan_list_get(ctx->arena, part.children, 0, &at));
        CN_TRY(expr_get(ctx, at, &part));
        if (part.kind != PLAN_EXPR_COLUMN || part.arg != col) return CN_OK;
    }
    *ok = true;
    return CN_OK;
}

static cn_status open_items(struct exec_ctx *ctx, struct write_state *state, plan_ref items, uint16_t kind)
{
    uint64_t count = 0;
    CN_TRY(plan_list_count(ctx->arena, items, &count));
    for (uint64_t i = 0; i < count; i++) {
        plan_ref ref = 0;
        struct plan_write_item item;
        CN_TRY(plan_list_get(ctx->arena, items, i, &ref));
        CN_TRY(exec_object_get(ctx, ref, &item, sizeof item));
        struct wstep step_def = {.col = item.target_col, .key = item.key, .cardinality = item.cardinality};
        if (item.op == PLAN_WRITE_PROPERTY) {
            step_def.kind = W_PROP;
            if (item.key == PLAN_ID_ANY && item.key_expr != 0)
                CN_TRY(one_value(ctx, item.key_expr, &step_def.key_expr));
            else if (item.key == PLAN_ID_ANY)
                CN_TRY(name_add(ctx, state, item.name, FMT_NAME_PROPERTY, &step_def.key));
            if (kind != PLAN_OP_REMOVE_PROPERTY) CN_TRY(one_value(ctx, item.value, &step_def.values));
            if (count == 1 && step_def.values && !step_def.key_expr && !state->gremlin)
                CN_TRY(independent_value(ctx, item.value, step_def.col, &step_def.independent));
        } else if (item.op == PLAN_WRITE_LABEL) {
            if (item.key == PLAN_ID_ANY && item.key_expr != 0)
                CN_TRY(one_value(ctx, item.key_expr, &step_def.key_expr));
            else if (item.key == PLAN_ID_ANY)
                CN_TRY(name_add(ctx, state, item.name, FMT_NAME_LABEL, &step_def.key));
            step_def.kind = kind == PLAN_OP_REMOVE_LABELS ? W_LABEL_DEL : W_LABEL_ADD;
        } else if (item.op == PLAN_WRITE_PROPS_REPLACE || item.op == PLAN_WRITE_PROPS_MERGE) {
            step_def.kind = W_PROPS;
            step_def.replace = item.op == PLAN_WRITE_PROPS_REPLACE;
            CN_TRY(one_value(ctx, item.value, &step_def.values));
        } else {
            return CN_ERR_INTERNAL;
        }
        CN_TRY(step_add(ctx, state, &step_def));
    }
    return CN_OK;
}

static cn_status open_delete(struct exec_ctx *ctx, struct write_state *state, plan_ref targets, bool detach)
{
    uint64_t count = 0;
    CN_TRY(plan_list_count(ctx->arena, targets, &count));
    for (uint64_t i = 0; i < count; i++) {
        plan_ref expr = 0;
        struct wstep step_def = {.kind = W_DELETE, .detach = detach, .col = PLAN_COL_NONE};
        CN_TRY(plan_list_get(ctx->arena, targets, i, &expr));
        struct plan_expr target;
        CN_TRY(expr_get(ctx, expr, &target));
        if (detach && count == 1 && target.kind == PLAN_EXPR_COLUMN && target.arg < PLAN_COL_NONE)
            step_def.col = (uint32_t)target.arg;
        CN_TRY(one_value(ctx, expr, &step_def.values));
        CN_TRY(step_add(ctx, state, &step_def));
    }
    return CN_OK;
}

/* The steps of Merge: the creates of the pattern, ON CREATE, and then ON MATCH from on_match. */
static cn_status open_merge(struct exec_ctx *ctx, struct write_state *state, const struct plan_node *node)
{
    struct plan_merge params;
    CN_TRY(exec_object_get(ctx, node->params, &params, sizeof params));
    state->graph = params.graph;
    state->merge = 1;
    state->null_error = node->null_target == PLAN_NULL_ERROR;
    state->created_col = (params.flags & PLAN_MERGE_MARK) ? params.created_col : PLAN_COL_NONE;
    CN_TRY(open_create(ctx, state, params.pattern));
    CN_TRY(open_items(ctx, state, params.on_create, PLAN_OP_MERGE));
    state->on_match = state->n_steps;
    return open_items(ctx, state, params.on_match, PLAN_OP_MERGE);
}

/* The outer row of Merge and the batch that its writes read. The Argument has not read its spool yet when the stage
 * opens, and exec_spool_first leaves the reader of the spool where it is. Sequence order needs one outer row per inner
 * run. */
static cn_status merge_slabs(exec_op *oper, struct write_state *state)
{
    struct exec_ctx *ctx = exec_op_ctx(oper);
    struct plan_node node;
    uint64_t n_out = 0;
    CN_TRY(exec_node_get(ctx, oper->node, &node));
    CN_TRY(plan_list_count(ctx->arena, node.columns, &n_out));
    struct exec_spool *spool = exec_op_arg(oper);
    if (spool != nullptr) {
        CN_TRY(exec_op_slab(oper, &state->arg));
        struct exec_batch *arg = state->arg.ptr;
        cn_status status = exec_spool_first(spool, arg);
        if (status != CN_OK) return status == CN_EOF ? CN_ERR_INTERNAL : status;
        if (exec_live_count(arg) != 1)
            return base_error_set(ctx->run.error, CN_ERR_INTERNAL, 0, "Merge needs one outer row per run");
        state->n_args = arg->n_cols;
    }
    if (n_out > EXEC_SCHEMA_COLS_MAX - state->n_args)
        return base_error_set(ctx->run.error, CN_ERR_UNSUPPORTED, 0, "more than 65,535 columns in one row");
    uint32_t n_cols = state->n_args + (uint32_t)n_out;
    struct exec_col_def defs[EXEC_COLS_MAX];
    uint32_t direct = n_cols > EXEC_COLS_MAX ? EXEC_COLS_MAX - 1 : n_cols;
    for (uint32_t col = 0; col < direct; col++) defs[col] = (struct exec_col_def){EXEC_COL_CELL, 0, (uint16_t)col};
    mem_slab comb;
    CN_TRY(exec_op_slab(oper, &comb));
    cn_status status = exec_batch_init(comb.ptr, defs, n_cols, 0, 0);
    if (status != CN_OK) {
        exec_op_slab_put(oper, comb);
        return status;
    }
    state->comb = comb;
    return CN_OK;
}

static cn_status write_slabs(exec_op *oper, struct write_state *state)
{
    CN_TRY(exec_op_slab(oper, &state->scratch));
    *made_more(state) = (struct made_more){0};
    return state->merge ? merge_slabs(oper, state) : CN_OK;
}

static cn_status write_open(exec_op *oper, struct exec_ctx *ctx)
{
    struct write_state *state = wstate_of(oper);
    struct plan_node node;
    if (ctx->txn == nullptr) return CN_ERR_INTERNAL;
    struct plan_sem sem;
    CN_TRY(plan_sem_get(ctx->arena, &sem));
    state->keep_null = sem.cmp_mode == VAL_CMP_GREMLIN && !sem.drop_null_properties;
    state->gremlin = sem.cmp_mode == VAL_CMP_GREMLIN;
    state->check_properties = sem.cmp_mode == VAL_CMP_CYPHER && sem.result_kind == PLAN_RESULT_BAG;
    struct write_plan plan;
    bool found = false;
    CN_TRY(exec_compiled_load(ctx, oper->node, &plan, sizeof plan, &found));
    if (found) {
        plan_take(state, &plan);
        state->saved = state->resolving == NAME_KINDS;
        return write_slabs(oper, state);
    }
    CN_TRY(exec_node_get(ctx, oper->node, &node));
    if (node.op == PLAN_OP_MERGE) {
        CN_TRY(open_merge(ctx, state, &node));
    } else if (node.op == PLAN_OP_DELETE) {
        struct plan_delete params;
        CN_TRY(exec_object_get(ctx, node.params, &params, sizeof params));
        state->graph = params.graph;
        CN_TRY(open_delete(ctx, state, params.targets, params.detach != 0));
    } else {
        struct plan_writes params;
        CN_TRY(exec_object_get(ctx, node.params, &params, sizeof params));
        state->graph = params.graph;
        CN_TRY(node.op == PLAN_OP_CREATE ? open_create(ctx, state, params.items)
                                         : open_items(ctx, state, params.items, node.op));
    }
    CN_TRY(plan_save(ctx, oper->node, state));
    return write_slabs(oper, state);
}

/* Running. */

/* Interns the names that the steps refer to by stand-in ids, one chunk of one kind per call. The chunk holds the
 * values, their ids, and then the bytes. */
static cn_status names_resolve(exec_op *oper, struct write_state *state)
{
    struct exec_ctx *ctx = exec_op_ctx(oper);
    val_ref *vals = state->scratch.ptr;
    uint64_t *ids = (uint64_t *)(void *)(vals + NAME_CHUNK);
    for (; state->resolving < NAME_KINDS; state->resolving++, state->resolved = 0)
        while (state->resolved < state->n_names[state->resolving]) {
            uint32_t slot = state->resolving;
            uint8_t *bytes = (uint8_t *)(ids + NAME_CHUNK);
            uint32_t n = 0;
            for (; n < NAME_CHUNK && state->resolved + n < state->n_names[slot]; n++) {
                plan_ref ref = 0;
                struct plan_name name;
                CN_TRY(plan_list_get(ctx->arena, state->names[slot], state->resolved + n, &ref));
                CN_TRY(exec_object_get(ctx, ref, &name, sizeof name));
                if (name.is_lob) {
                    vals[n] = (val_ref){.tag = FMT_TAG_LOB_REF};
                    CN_TRY(exec_object_get(ctx, name.bytes, vals[n].u.raw, sizeof(lob_loc)));
                    continue;
                }
                if (name.len > FMT_INLINE_VALUE_MAX) return CN_ERR_INTERNAL;
                if (name.len > 0) CN_TRY(exec_object_get(ctx, name.bytes, bytes, (uint32_t)name.len));
                vals[n] = (val_ref){.tag = FMT_TAG_STRING, .u.s = {bytes, name.len}};
                bytes += name.len;
            }
            CN_TRY(store_intern_n(ctx->txn, &state->ws, ctx->wait, FMT_KS_NAMES, (uint8_t)(FMT_NAME_LABEL + slot), 0, 0,
                                  vals, n, ids));
            memset(&state->ws, 0, sizeof state->ws);
            ctx->names_added++;
            for (uint32_t i = 0; i < n; i++) CN_TRY(plan_list_append(ctx->arena, &state->name_ids[slot], ids[i]));
            state->resolved += n;
        }
    if (state->saved) return CN_OK;
    state->saved = 1;
    return plan_save(ctx, oper->node, state);
}

/* The id of the name (of kind a) that a row's install step gives; this is a property key, a label or a relationship
 * type: a string, interned when new. */
static cn_status row_key(exec_op *oper, struct write_state *state, const struct wstep *step_def,
                         const struct exec_batch *batch, uint32_t row, uint8_t kind)
{
    struct exec_ctx *ctx = exec_op_ctx(oper);
    val_ref key;
    CN_TRY(exec_exprs_eval(ctx, step_def->key_expr, 0, batch, row, &key));
    const lob_loc *loc = (const lob_loc *)(const void *)key.u.raw;
    if (key.tag != FMT_TAG_STRING && (key.tag != FMT_TAG_LOB_REF || loc->lob.inner_tag != FMT_TAG_STRING))
        return exec_error(ctx, CN_ERR_TYPE, EXEC_DETAIL_OPERAND_TYPE, nullptr, 0);
    CN_TRY(store_intern_n(ctx->txn, &state->ws, ctx->wait, FMT_KS_NAMES, kind, 0, 0, &key, 1, &state->key_id));
    ctx->names_added++;
    return CN_OK;
}

/* A cell of the row: an input column, or what an earlier step of the row made. */
/* Elements and ids only: buf holds what a large overflow body gives. */
static cn_status cell(struct exec_ctx *ctx, struct write_state *state, const struct exec_batch *batch, uint32_t row,
                      uint32_t col, val_ref *value)
{
    *value = (val_ref){.tag = FMT_TAG_NULL};
    for (uint32_t i = state->first; i < state->step; i++) {
        struct made made;
        CN_TRY(made_get(state, i, &made));
        if (made.col == col) {
            *value = made.v;
            return CN_OK;
        }
    }
    if (col < batch->n_cols) {
        uint8_t buf[FMT_INLINE_VALUE_MAX];
        CN_TRY(exec_cell_read(ctx, batch, col, row, buf, value));
        if (exec_tag_body(value->tag) == EXEC_BODY_BYTES) value->u.s = (cn_slice){nullptr, 0}; /* never an element */
    }
    return CN_OK;
}

static cn_status other_graph(struct exec_ctx *ctx)
{
    return exec_error(ctx, CN_ERR_ARGUMENT, EXEC_DETAIL_ARG_VALUE, nullptr, 0);
}

/* The owner given by a node or relationship value; false for a null, which the caller skips. */
static cn_status owner_of(struct exec_ctx *ctx, const struct write_state *state, const val_ref *src_value,
                          bool nodes_only, struct store_owner *owner_o, bool *present)
{
    *present = false;
    if (src_value->tag == FMT_TAG_NULL || src_value->tag == FMT_TAG_UNBOUND) return CN_OK;
    if (src_value->tag != FMT_TAG_NODE && (nodes_only || src_value->tag != FMT_TAG_RELATIONSHIP))
        return exec_error(ctx, CN_ERR_TYPE, EXEC_DETAIL_OPERAND_TYPE, nullptr, 0);
    *owner_o = (struct store_owner){
        .kind = src_value->tag, .graph = exec_u64_at(src_value->u.raw, 0), .node = exec_u64_at(src_value->u.raw, 1)};
    if (src_value->tag == FMT_TAG_RELATIONSHIP) {
        owner_o->type = exec_u64_at(src_value->u.raw, 2);
        owner_o->dst = exec_u64_at(src_value->u.raw, 3);
        owner_o->rel_id = exec_u64_at(src_value->u.raw, 4);
    }
    if (owner_o->graph != state->graph) return other_graph(ctx);
    *present = true;
    return CN_OK;
}

/* The label ids of the node being written, in the scratch slab and, past LABELS_SLAB, in more; there may be any number
 * of them. Everything except ids and run starts zeroed; call labels_close after use. */
struct label_list {
    uint64_t *ids;
    struct run_ctx *run;
    uint64_t n;
    struct pc_array more;
    bool paged;
};

static struct label_list labels_of(struct exec_ctx *ctx, const struct write_state *state)
{
    return (struct label_list){.ids = (uint64_t *)(void *)((uint8_t *)state->scratch.ptr + LABELS_AT),
                               .run = &ctx->run};
}

static void labels_close(struct label_list *labels)
{
    if (labels->paged) pc_array_close(&labels->more);
    labels->paged = false;
}

static cn_status label_at(void *ctx, uint64_t idx, uint64_t *id)
{
    struct label_list *labels = ctx;
    if (idx >= LABELS_SLAB) return pc_array_get(&labels->more, idx - LABELS_SLAB, id);
    *id = labels->ids[idx];
    return CN_OK;
}

static cn_status label_put(struct label_list *labels, uint64_t idx, uint64_t id)
{
    if (idx < LABELS_SLAB) {
        labels->ids[idx] = id;
        return CN_OK;
    }
    if (!labels->paged) {
        CN_TRY(pc_array_open(&labels->more, labels->run, sizeof(uint64_t), PC_HINT_GROW));
        labels->paged = true;
    }
    return pc_array_set(&labels->more, idx - LABELS_SLAB, &id);
}

static cn_status label_seen(void *ctx, uint64_t label)
{
    struct label_list *labels = ctx;
    return label_put(labels, labels->n++, label);
}

/* Moves the id at root down the heap [0, end) to its place. */
static cn_status label_sift(struct label_list *labels, uint64_t root, uint64_t end)
{
    uint64_t top = 0;
    CN_TRY(label_at(labels, root, &top));
    for (uint64_t child = 0; (child = 2 * root + 1) < end; root = child) {
        uint64_t big = 0, right = 0;
        CN_TRY(label_at(labels, child, &big));
        if (child + 1 < end) CN_TRY(label_at(labels, child + 1, &right));
        if (right > big) {
            big = right;
            child++;
        }
        if (big <= top) break;
        CN_TRY(label_put(labels, root, big));
    }
    return label_put(labels, root, top);
}

/* Sorts the ids in ascending order and keeps each one once, as a set is stored. It is a heap sort, which needs access
 * to the ids only by position. */
static cn_status labels_sort(struct label_list *labels)
{
    for (uint64_t root = labels->n / 2; root-- > 0;) CN_TRY(label_sift(labels, root, labels->n));
    for (uint64_t end = labels->n; end-- > 1;) {
        uint64_t first = 0, last = 0;
        CN_TRY(label_at(labels, 0, &first));
        CN_TRY(label_at(labels, end, &last));
        CN_TRY(label_put(labels, end, first));
        CN_TRY(label_put(labels, 0, last));
        CN_TRY(label_sift(labels, 0, end));
    }
    uint64_t kept = 0, before = 0;
    for (uint64_t i = 0; i < labels->n; i++) {
        uint64_t id = 0;
        CN_TRY(label_at(labels, i, &id));
        if (i != 0 && id == before) continue;
        CN_TRY(label_put(labels, kept++, id));
        before = id;
    }
    labels->n = kept;
    return CN_OK;
}

/* The label set id of the sorted labels; 0 for none. */
static cn_status label_set(exec_op *oper, struct write_state *state, struct label_list *labels)
{
    struct exec_ctx *ctx = exec_op_ctx(oper);
    state->set_id = 0;
    CN_TRY(labels_sort(labels));
    if (labels->n == 0) return CN_OK;
    return store_intern_set_each(ctx->txn, &state->ws, ctx->wait, FMT_NAME_LABEL_SET, labels->n, label_at, labels,
                                 &state->set_id);
}

/* The labels of the node with the step's label added or removed; CN_EOF when this changes nothing. */
static cn_status labels_changed(struct exec_ctx *ctx, const struct wstep *step_def, const struct store_owner *owner,
                                uint64_t label, struct label_list *labels)
{
    CN_TRY(store_element_labels(ctx->txn, owner, label_seen, labels));
    uint64_t pos = 0, id = 0;
    for (; pos < labels->n; pos++) {
        CN_TRY(label_at(labels, pos, &id));
        if (id == label) break;
    }
    const bool has = pos < labels->n;
    if (has == (step_def->kind == W_LABEL_ADD)) return CN_EOF;
    if (!has) return label_seen(labels, label);
    CN_TRY(label_at(labels, --labels->n, &id));
    return label_put(labels, pos, id);
}

/* The label work of a SET or REMOVE of one label: phase first interns the new set, and the next phase writes it. A
 * label that the row names is in key_id. */
static cn_status label_step(exec_op *oper, struct write_state *state, const struct wstep *step_def,
                            const struct store_owner *owner, uint32_t first)
{
    struct exec_ctx *ctx = exec_op_ctx(oper);
    uint64_t label = state->key_id;
    if (step_def->key_expr == 0) CN_TRY(id_of(ctx, state, step_def->key, &label));
    if (state->phase == first) {
        struct label_list labels = labels_of(ctx, state);
        cn_status status = labels_changed(ctx, step_def, owner, label, &labels);
        if (status == CN_OK) status = label_set(oper, state, &labels);
        labels_close(&labels);
        CN_TRY(status);
        memset(&state->ws, 0, sizeof state->ws);
        state->phase = first + 1;
    }
    return store_node_set_labels(ctx->txn, &state->ws, ctx->wait, state->graph, owner->node, state->set_id);
}

static bool scalar_property(uint8_t tag)
{
    return tag != FMT_TAG_MAP && tag != FMT_TAG_NODE && tag != FMT_TAG_RELATIONSHIP && tag != FMT_TAG_PATH &&
           tag != FMT_TAG_LIST && tag != FMT_TAG_SET && tag != FMT_TAG_VALUE_MAP && tag != FMT_TAG_OBJECT_PATH &&
           tag != FMT_TAG_PROPERTY;
}

struct property_copy {
    struct fn_out list;
    val_ref value;
};

static void property_release(struct exec_ctx *ctx, struct property_copy *copy)
{
    if (copy->value.tag == FMT_TAG_LOB_REF) exec_lob_unref(ctx->lobs, (const lob_loc *)(const void *)copy->value.u.raw);
    copy->value.tag = FMT_TAG_NULL;
}

static cn_status property_value(struct exec_ctx *ctx, val_ref *value, struct property_copy *copy)
{
    uint8_t tag = fn_tag(value);
    if (scalar_property(tag)) return CN_OK;
    if (tag != FMT_TAG_LIST) return exec_error(ctx, CN_ERR_TYPE, EXEC_DETAIL_PROPERTY_TYPE, nullptr, 0);
    struct fn_iter iter;
    val_ref key, item;
    CN_TRY(fn_iter_open(&iter, ctx, value));
    uint32_t types = 0;
    const uint32_t numbers = (1u << FMT_TAG_INTEGER) | (1u << FMT_TAG_FLOAT);
    cn_status status;
    while ((status = fn_iter_next(&iter, &key, &item)) == CN_OK) {
        tag = fn_tag(&item);
        if (item.tag == FMT_TAG_LOB_REF) exec_lob_unref(ctx->lobs, (const lob_loc *)(const void *)item.u.raw);
        if (tag == FMT_TAG_FALSE) tag = FMT_TAG_TRUE;
        types |= 1u << tag;
        if (!scalar_property(tag) || fn_is_null(&item) || ((types & (types - 1)) && types != numbers)) {
            status = exec_error(ctx, CN_ERR_TYPE, EXEC_DETAIL_PROPERTY_TYPE, nullptr, 0);
            break;
        }
    }
    fn_iter_close(&iter);
    if (status != CN_EOF) return status;
    if (types != numbers) return CN_OK;
    struct fn_out *list = &copy->list;
    CN_TRY(fn_iter_open(&iter, ctx, value));
    fn_out_init(list, ctx, FMT_TAG_LIST);
    while ((status = fn_iter_next(&iter, &key, &item)) == CN_OK) {
        if (item.tag == FMT_TAG_INTEGER) item = (val_ref){.tag = FMT_TAG_FLOAT, .u.f = (double)item.u.i};
        status = fn_out_item(list, &item);
        if (status != CN_OK) break;
    }
    fn_iter_close(&iter);
    if (status == CN_EOF) {
        CN_TRY(fn_out_keep(list, value));
        copy->value = *value;
        return CN_OK;
    }
    fn_out_close(list);
    return status;
}

static cn_status property_write(struct exec_ctx *ctx, struct write_state *state, const struct store_owner *owner,
                                uint64_t key, const val_ref *value, bool set)
{
    struct property_copy copy = {0};
    val_ref stored;
    if (state->check_properties && value) {
        stored = *value;
        CN_TRY(property_value(ctx, &stored, &copy));
        value = &stored;
    }
    cn_status status = set ? store_prop_set(ctx->txn, &state->ws, ctx->wait, owner, key, value)
                           : store_prop_put(ctx->txn, &state->ws, ctx->wait, owner, key, value);
    property_release(ctx, &copy);
    return status;
}

/* Value i of a step, evaluated once: a write that waited is called again with the same value, and by then the
 * expression could read what the write has done so far. */
static cn_status step_value(struct exec_ctx *ctx, struct write_state *state, plan_ref values, uint32_t i,
                            const struct exec_batch *batch, uint32_t row, val_ref *out)
{
    struct held *held = (struct held *)(void *)((uint8_t *)state->scratch.ptr + HELD_AT);
    if (!state->held) {
        CN_TRY(exec_exprs_eval(ctx, values, i, batch, row, &held->value));
        if (exec_tag_body(held->value.tag) == EXEC_BODY_BYTES) {
            if (held->value.u.s.len > sizeof held->bytes) return CN_ERR_INTERNAL;
            if (held->value.u.s.len) memcpy(held->bytes, held->value.u.s.ptr, held->value.u.s.len);
        }
        state->held = true;
    }
    *out = held->value;
    if (exec_tag_body(out->tag) == EXEC_BODY_BYTES) out->u.s.ptr = held->bytes;
    return CN_OK;
}

/* The properties of a new element, phase first onwards. */
static cn_status props_step(exec_op *oper, struct write_state *state, const struct wstep *step_def,
                            const struct exec_batch *batch, uint32_t row, const struct store_owner *owner,
                            uint32_t first)
{
    struct exec_ctx *ctx = exec_op_ctx(oper);
    for (; state->phase - first < step_def->n_props; state->phase++) {
        uint32_t prop_i = state->phase - first;
        plan_ref key = 0;
        val_ref src_value;
        CN_TRY(plan_list_get(ctx->arena, step_def->keys, prop_i, &key));
        CN_TRY(id_of(ctx, state, key, &key));
        CN_TRY(step_value(ctx, state, step_def->values, prop_i, batch, row, &src_value));
        bool null = src_value.tag == FMT_TAG_NULL || src_value.tag == FMT_TAG_UNBOUND;
        if (null && state->merge && state->null_error)
            return exec_error(ctx, CN_ERR_SEMANTIC, EXEC_DETAIL_MERGE_NULL, nullptr, 0);
        if (!null || (state->keep_null && src_value.tag == FMT_TAG_NULL))
            CN_TRY(property_write(ctx, state, owner, key, &src_value, false));
        state->held = false;
        memset(&state->ws, 0, sizeof state->ws);
    }
    return CN_OK;
}

static cn_status node_step(exec_op *oper, struct write_state *state, const struct wstep *step_def,
                           const struct exec_batch *batch, uint32_t row)
{
    struct exec_ctx *ctx = exec_op_ctx(oper);
    struct made made;
    CN_TRY(made_get(state, state->step, &made));
    if (state->phase == 0) {
        struct label_list labels = labels_of(ctx, state);
        cn_status status = CN_OK;
        for (uint32_t i = 0; status == CN_OK && i < step_def->n_labels; i++) {
            uint64_t id = 0;
            status = plan_list_get(ctx->arena, step_def->labels, i, &id);
            if (status == CN_OK) status = id_of(ctx, state, id, &id);
            if (status == CN_OK) status = label_seen(&labels, id);
        }
        if (status == CN_OK) status = label_set(oper, state, &labels);
        labels_close(&labels);
        CN_TRY(status);
        memset(&state->ws, 0, sizeof state->ws);
        state->phase = 1;
    }
    if (state->phase == 1) {
        uint64_t node = 0;
        CN_TRY(store_node_create(ctx->txn, &state->ws, ctx->wait, state->graph, state->set_id, &node));
        memset(&state->ws, 0, sizeof state->ws);
        made = (struct made){.col = step_def->col,
                             .v = exec_element(FMT_TAG_NODE, (const uint64_t[]){state->graph, node}, 2)};
        CN_TRY(made_set(ctx, state, state->step, &made));
        state->phase = 2;
    }
    const struct store_owner owner = {
        .kind = FMT_TAG_NODE, .graph = state->graph, .node = exec_u64_at(made.v.u.raw, 1)};
    return props_step(oper, state, step_def, batch, row, &owner, 2);
}

static cn_status endpoint(struct exec_ctx *ctx, struct write_state *state, const struct exec_batch *batch, uint32_t row,
                          uint32_t col, uint64_t *node)
{
    val_ref value;
    CN_TRY(cell(ctx, state, batch, row, col, &value));
    if (value.tag == FMT_TAG_NULL || value.tag == FMT_TAG_UNBOUND)
        return exec_error(ctx, CN_ERR_ARGUMENT, EXEC_DETAIL_NO_VALUE, nullptr, 0);
    if (value.tag == FMT_TAG_INTEGER) {
        *node = (uint64_t)value.u.i; // the ID of a vertex, as a side effect or a value gives it
        return CN_OK;
    }
    if (value.tag != FMT_TAG_NODE) {
        // The text of the message is the one for the vertex ends of mergeE(), in the names table.
        static const char name[] = "mergeE:vertex";
        cn_slice outer = ctx->func;
        ctx->func = (cn_slice){(const uint8_t *)name, sizeof name - 1};
        cn_status status = exec_error(ctx, CN_ERR_ARGUMENT, EXEC_DETAIL_ARG_VALUE, nullptr, 0);
        ctx->func = outer;
        return status;
    }
    if (exec_u64_at(value.u.raw, 0) != state->graph) return other_graph(ctx);
    *node = exec_u64_at(value.u.raw, 1);
    return CN_OK;
}

static cn_status rel_step(exec_op *oper, struct write_state *state, const struct wstep *step_def,
                          const struct exec_batch *batch, uint32_t row)
{
    struct exec_ctx *ctx = exec_op_ctx(oper);
    struct made made;
    CN_TRY(made_get(state, state->step, &made));
    const uint32_t create = step_def->key_expr != 0 ? 1 : 0; // a type the row names is interned first
    if (create == 1 && state->phase == 0) {
        CN_TRY(row_key(oper, state, step_def, batch, row, FMT_NAME_RTYPE));
        memset(&state->ws, 0, sizeof state->ws);
        state->phase = 1;
    }
    if (state->phase == create) {
        uint64_t src = 0;
        uint64_t dst = 0;
        uint64_t rel = 0;
        uint64_t type = state->key_id;
        if (create == 0) CN_TRY(id_of(ctx, state, step_def->key, &type));
        CN_TRY(endpoint(ctx, state, batch, row, step_def->from_col, &src));
        CN_TRY(endpoint(ctx, state, batch, row, step_def->to_col, &dst));
        CN_TRY(store_rel_create(ctx->txn, &state->ws, ctx->wait, state->graph, src, type, dst, &rel));
        memset(&state->ws, 0, sizeof state->ws);
        made = (struct made){
            .col = step_def->col,
            .v = exec_element(FMT_TAG_RELATIONSHIP, (const uint64_t[]){state->graph, src, type, dst, rel}, 5)};
        CN_TRY(made_set(ctx, state, state->step, &made));
        state->phase = create + 1;
    }
    struct store_owner owner;
    bool present = false;
    CN_TRY(owner_of(ctx, state, &made.v, false, &owner, &present));
    return props_step(oper, state, step_def, batch, row, &owner, create + 1);
}

static cn_status clear_extra(struct exec_ctx *ctx, struct write_state *state, const struct store_owner *owner,
                             uint64_t key, uint64_t ordinal, bool all)
{
    struct store_pmeta row = {.prop = key, .ordinal = ordinal};
    cn_status status;
    while ((status = store_pmeta_next(ctx->txn, owner, &row)) == CN_OK) {
        if (row.prop != key || (!all && row.ordinal != ordinal)) break;
        CN_TRY(store_pmeta_del(ctx->txn, &state->ws, ctx->wait, owner, key, row.ordinal, row.meta));
        memset(&state->ws, 0, sizeof state->ws);
    }
    return status == CN_EOF ? CN_OK : status;
}

static cn_status same_value(struct exec_ctx *ctx, struct store_pmeta *row, const val_ref *value, bool *same)
{
    val_ref old;
    CN_TRY(store_row_value(ctx->txn, (cn_slice){row->bytes, row->len}, row->lob, &old));
    int8_t equal = 0;
    CN_TRY(val_equal(&old, value, VAL_CMP_GREMLIN, ctx->vals, &equal));
    *same = equal == 1;
    return CN_OK;
}

static cn_status choose_ordinal(struct exec_ctx *ctx, struct write_state *state, const struct store_owner *owner,
                                uint64_t key, uint8_t card, const val_ref *value, bool *existing)
{
    state->parent_key = key;
    state->ordinal = 0;
    if (card == PLAN_PROP_SINGLE) return clear_extra(ctx, state, owner, key, 0, true);
    struct store_pmeta row = {.prop = key};
    bool found = false;
    CN_TRY(store_element_prop(ctx->txn, owner, key, row.bytes, &row.len, &row.lob, &found));
    if (found && card == PLAN_PROP_SET) {
        CN_TRY(same_value(ctx, &row, value, existing));
        if (*existing) return CN_OK;
    }
    uint64_t last = 0;
    cn_status status;
    while ((status = store_pmeta_next(ctx->txn, owner, &row)) == CN_OK && row.prop == key) {
        if (row.meta != 0) continue;
        last = row.ordinal;
        if (card == PLAN_PROP_SET) {
            CN_TRY(same_value(ctx, &row, value, existing));
            if (*existing) {
                state->ordinal = last;
                return CN_OK;
            }
        }
    }
    if (status != CN_EOF) CN_TRY(status);
    if (last == UINT64_MAX) return CN_ERR_ID_SPACE;
    if (found || last) state->ordinal = last + 1;
    return CN_OK;
}

static cn_status vertex_put(struct exec_ctx *ctx, struct write_state *state, const struct store_owner *owner,
                            uint64_t key, uint8_t card, const val_ref *value)
{
    if (card == PLAN_PROP_META) {
        if (!state->parent_key) return CN_OK;
        if (!value)
            return store_pmeta_del(ctx->txn, &state->ws, ctx->wait, owner, state->parent_key, state->ordinal, key);
        return store_pmeta_put(ctx->txn, &state->ws, ctx->wait, owner, state->parent_key, state->ordinal, key, value);
    }
    if (!value && card != PLAN_PROP_SINGLE) {
        state->parent_key = 0;
        return CN_OK;
    }
    if (!state->selected) {
        bool existing = false;
        CN_TRY(choose_ordinal(ctx, state, owner, key, card, value, &existing));
        if (existing) return CN_OK;
        state->selected = true;
    }
    if (!state->ordinal) return store_prop_put(ctx->txn, &state->ws, ctx->wait, owner, key, value);
    return store_pmeta_put(ctx->txn, &state->ws, ctx->wait, owner, key, state->ordinal, 0, value);
}

static cn_status delete_property(struct exec_ctx *ctx, struct write_state *state, const val_ref *prop)
{
    const uint8_t *body = prop->u.s.ptr;
    bool meta = body[0] == FMT_TAG_PROPERTY;
    if (meta) body++;
    const uint32_t owner_len = body[0] == FMT_TAG_RELATIONSHIP ? 40 : 16;
    val_ref element = {.tag = body[0]};
    memcpy(element.u.raw, body + 1, owner_len);
    struct store_owner owner;
    bool present = false;
    CN_TRY(owner_of(ctx, state, &element, false, &owner, &present));
    if (!present) return CN_OK;
    uint64_t key = exec_u64_at(body + 1 + owner_len, 0), ordinal = exec_u64_at(body + 1 + owner_len, 1);
    if (meta) return store_pmeta_del(ctx->txn, &state->ws, ctx->wait, &owner, key, ordinal, exec_u64_at(body + 33, 0));
    if (owner.kind == FMT_TAG_NODE) CN_TRY(clear_extra(ctx, state, &owner, key, ordinal, false));
    if (ordinal) return CN_OK;
    return store_prop_put(ctx->txn, &state->ws, ctx->wait, &owner, key, nullptr);
}

static cn_status detach_chunk(struct exec_ctx *ctx, struct write_state *state, struct exec_batch *batch, uint32_t col)
{
    struct store_detach *group = state->scratch.ptr;
    static_assert(sizeof *group <= MORE_AT);
    uint32_t n = exec_live_count(batch) - state->pos;
    if (n > STORE_DETACH_NODES) n = STORE_DETACH_NODES;
    for (uint32_t i = 0; i < n; i++) {
        val_ref target;
        exec_cell_get(batch, col, exec_live_row(batch, state->pos + i), &target);
        if (target.tag != FMT_TAG_NODE || exec_u64_at(target.u.raw, 0) != state->graph) return CN_OK;
        uint64_t node = exec_u64_at(target.u.raw, 1);
        uint32_t j = i;
        while (j && group->nodes[j - 1] > node) {
            group->nodes[j] = group->nodes[j - 1];
            j--;
        }
        group->nodes[j] = node;
    }
    if (n > 1) {
        CN_TRY(store_detach_edges(ctx->txn, &state->ws, ctx->wait, state->graph, group, n));
        if (group->complete) {
            state->installed = state->pos + n;
            CN_TRY(made_set(ctx, state, 0, &(struct made){.col = PLAN_COL_NONE}));
        }
    }
    memset(&state->ws, 0, sizeof state->ws);
    state->detached = state->pos + n;
    return CN_OK;
}

static cn_status delete_step(exec_op *oper, struct write_state *state, const struct wstep *step_def,
                             const struct exec_batch *batch, uint32_t row)
{
    struct exec_ctx *ctx = exec_op_ctx(oper);
    val_ref value;
    struct store_owner owner;
    bool present = false;
    CN_TRY(exec_exprs_eval(ctx, step_def->values, 0, batch, row, &value));
    if (value.tag == FMT_TAG_PROPERTY) return delete_property(ctx, state, &value);
    CN_TRY(owner_of(ctx, state, &value, false, &owner, &present));
    if (!present) return CN_OK;
    cn_status status = owner.kind == FMT_TAG_NODE ? store_node_delete(ctx->txn, &state->ws, ctx->wait, state->graph,
                                                                      owner.node, step_def->detach != 0)
                                                  : store_rel_delete(ctx->txn, &state->ws, ctx->wait, state->graph,
                                                                     owner.node, owner.type, owner.dst, owner.rel_id);
    /* An element deleted earlier in the statement is already gone. */
    if (status == CN_ERR_ENTITY_NOT_FOUND) return CN_OK;
    CN_TRY(status);
    if (owner.kind != FMT_TAG_NODE || step_def->detach) return CN_OK;
    /* Its relationships may still be deleted later in the statement; the end of the statement checks this
     * (D-DELETE-CHECK). */
    if (state->deleted.ptr == nullptr) {
        enum : uint8_t { INT_FLAGS = FMT_TAG_INTEGER << EXEC_COL_TAG_SHIFT };
        static const struct exec_col_def defs[] = {{.kind = EXEC_COL_FIXED8, .flags = INT_FLAGS},
                                                   {.kind = EXEC_COL_FIXED8, .flags = INT_FLAGS}};
        CN_TRY(exec_op_slab(oper, &state->deleted));
        CN_TRY(exec_batch_init(state->deleted.ptr, defs, 2, 0, 0));
    }
    struct exec_batch *ids = state->deleted.ptr;
    if (ids->rows == ids->capacity) {
        CN_TRY(exec_deleted_add(oper, ids));
        exec_batch_clear(ids);
    }
    const val_ref graph = {.tag = FMT_TAG_INTEGER, .u.i = (int64_t)state->graph};
    const val_ref node = {.tag = FMT_TAG_INTEGER, .u.i = (int64_t)owner.node};
    CN_TRY(exec_batch_row_begin(ids));
    status = exec_batch_cell_set(ctx, ids, 0, &graph);
    if (status == CN_OK) status = exec_batch_cell_set(ctx, ids, 1, &node);
    if (status != CN_OK) {
        exec_batch_row_abort(ctx, ids);
        return status;
    }
    return exec_batch_row_end(ctx, ids);
}

/* Whole-map writes: SET n = value and n += value, where value is a map, a node or a relationship. */

/* One store change of a whole-map write; the next one starts from a clean state. */
static cn_status prop_put(exec_op *oper, struct write_state *state, const struct store_owner *owner, uint64_t key,
                          const val_ref *value)
{
    struct exec_ctx *ctx = exec_op_ctx(oper);
    if (value != nullptr && value->tag == FMT_TAG_NULL && !state->keep_null) value = nullptr;
    CN_TRY(property_write(ctx, state, owner, key, value, false));
    memset(&state->ws, 0, sizeof state->ws);
    return CN_OK;
}

struct id_chunk {
    uint64_t *ids;
    uint32_t n;
};

static cn_status id_seen(void *arg, uint64_t prop, cn_slice, bool)
{
    struct id_chunk *chunk = arg;
    if (chunk->n == PROPS_CHUNK) return CN_EOF;
    chunk->ids[chunk->n++] = prop;
    return CN_OK;
}

/* Removes the target's properties one chunk of ids at a time; the size of the chunk comes first in the scratch. */
static cn_status props_clear(exec_op *oper, struct write_state *state, const struct store_owner *owner)
{
    struct exec_ctx *ctx = exec_op_ctx(oper);
    uint64_t *count = (uint64_t *)(void *)((uint8_t *)state->scratch.ptr + PROPS_AT);
    for (;;) {
        if (state->phase == 0) {
            struct id_chunk chunk = {count + 1, 0};
            cn_status status = store_element_props(ctx->txn, owner, id_seen, &chunk);
            if (status != CN_OK && status != CN_EOF) return status;
            if (chunk.n == 0) break;
            *count = chunk.n;
            state->phase = 1;
        }
        for (; state->phase <= *count; state->phase++)
            CN_TRY(prop_put(oper, state, owner, count[state->phase], nullptr));
        state->phase = 0;
    }
    state->phase = PH_SET;
    return CN_OK;
}

/* Writes the entries of a map, from the one at phase on: each key is interned, then its value is set. */
static cn_status props_from_map(exec_op *oper, struct write_state *state, const struct store_owner *owner,
                                const val_ref *map, uint8_t cardinality)
{
    struct exec_ctx *ctx = exec_op_ctx(oper);
    struct fn_iter iter;
    CN_TRY(fn_iter_open(&iter, ctx, map));
    val_ref key, value;
    cn_status status = CN_OK;
    for (uint32_t i = 0; (status = fn_iter_next(&iter, &key, &value)) == CN_OK; i++) {
        if (i < (state->phase & PH_COUNT)) continue;
        if ((state->phase & PH_KEY) == 0) {
            status = store_intern_n(ctx->txn, &state->ws, ctx->wait, FMT_KS_NAMES, FMT_NAME_PROPERTY, 0, 0, &key, 1,
                                    &state->key_id);
            if (status != CN_OK) break;
            memset(&state->ws, 0, sizeof state->ws);
            ctx->names_added++;
            state->phase |= PH_KEY;
        }
        if (value.tag == FMT_TAG_UNBOUND) value = val_null();
        if (state->gremlin && owner->kind == FMT_TAG_NODE && state->key_id != FMT_PROP_USERID) {
            bool remove = value.tag == FMT_TAG_NULL && !state->keep_null;
            status = vertex_put(ctx, state, owner, state->key_id, cardinality, remove ? nullptr : &value);
            if (status == CN_OK) {
                state->selected = false;
                memset(&state->ws, 0, sizeof state->ws);
            }
        } else {
            status = prop_put(oper, state, owner, state->key_id, &value);
        }
        if (status != CN_OK) break;
        state->phase = (state->phase & ~PH_KEY) + 1;
    }
    fn_iter_close(&iter);
    return status == CN_EOF ? CN_OK : status;
}

/* A chunk of another element's properties from the one at skip on, values copied into the scratch from its end. */
struct pair_chunk {
    struct exec_ctx *ctx;
    uint8_t *scratch;
    uint32_t skip, seen, n;
    uint32_t low, high; /* the pairs end at low, the copied bytes start at high */
};
struct prop_pair {
    uint64_t key;
    val_ref value;
};

static cn_status pair_seen(void *arg, uint64_t prop, cn_slice value_enc, bool is_lob)
{
    struct pair_chunk *chunk = arg;
    if (chunk->seen++ < chunk->skip) return CN_OK;
    uint32_t need = (uint32_t)sizeof(struct prop_pair) + (is_lob ? 0 : (uint32_t)value_enc.len);
    if (need > chunk->high - chunk->low) return CN_EOF;
    struct prop_pair *pair = (struct prop_pair *)(void *)(chunk->scratch + chunk->low);
    pair->key = prop;
    if (!is_lob) {
        chunk->high -= (uint32_t)value_enc.len;
        memcpy(chunk->scratch + chunk->high, value_enc.ptr, value_enc.len);
        value_enc.ptr = chunk->scratch + chunk->high;
    }
    CN_TRY(store_row_value(chunk->ctx->txn, value_enc, is_lob, &pair->value));
    chunk->low += (uint32_t)sizeof(struct prop_pair);
    chunk->n++;
    return CN_OK;
}

/* Copies the properties of another element, from the one at phase on, a chunk at a time. */
static cn_status props_from_element(exec_op *oper, struct write_state *state, const struct store_owner *owner,
                                    const struct store_owner *source)
{
    struct exec_ctx *ctx = exec_op_ctx(oper);
    uint8_t *scratch = state->scratch.ptr;
    for (;;) {
        uint32_t first = state->phase & PH_COUNT;
        struct pair_chunk chunk = {ctx, scratch, first, 0, 0, PROPS_AT, HELD_AT};
        cn_status status = store_element_props(ctx->txn, source, pair_seen, &chunk);
        if (status == CN_ERR_ENTITY_NOT_FOUND)
            return exec_error(ctx, CN_ERR_ENTITY_NOT_FOUND, EXEC_DETAIL_DELETED_ENTITY, nullptr, 0);
        if (status != CN_OK && status != CN_EOF) return status;
        const struct prop_pair *pairs = (const struct prop_pair *)(const void *)(scratch + PROPS_AT);
        for (uint32_t i = 0; i < chunk.n; i++, state->phase++)
            CN_TRY(prop_put(oper, state, owner, pairs[i].key, &pairs[i].value));
        if (status == CN_OK) return CN_OK;
    }
}

static bool same_element(const struct store_owner *left, const struct store_owner *right)
{
    return left->kind == right->kind && left->node == right->node && left->type == right->type &&
           left->dst == right->dst && left->rel_id == right->rel_id;
}

static cn_status props_step_all(exec_op *oper, struct write_state *state, const struct wstep *step_def,
                                const struct exec_batch *batch, uint32_t row, const struct store_owner *owner)
{
    struct exec_ctx *ctx = exec_op_ctx(oper);
    val_ref value;
    struct store_owner source;
    bool element = false;
    CN_TRY(step_value(ctx, state, step_def->values, 0, batch, row, &value));
    if (value.tag == FMT_TAG_NODE || value.tag == FMT_TAG_RELATIONSHIP) {
        CN_TRY(owner_of(ctx, state, &value, false, &source, &element));
        if (same_element(&source, owner)) return CN_OK; /* SET n = n and n += n change nothing */
    } else if (fn_tag(&value) != FMT_TAG_MAP && value.tag != FMT_TAG_NULL && value.tag != FMT_TAG_UNBOUND) {
        return exec_error(ctx, CN_ERR_TYPE, EXEC_DETAIL_OPERAND_TYPE, nullptr, 0);
    }
    if (state->phase < PH_SET && step_def->replace) CN_TRY(props_clear(oper, state, owner));
    state->phase |= PH_SET;
    if (element) return props_from_element(oper, state, owner, &source);
    return fn_tag(&value) == FMT_TAG_MAP ? props_from_map(oper, state, owner, &value, step_def->cardinality) : CN_OK;
}

static cn_status step_run(exec_op *oper, struct write_state *state, const struct exec_batch *batch, uint32_t row)
{
    struct exec_ctx *ctx = exec_op_ctx(oper);
    plan_ref ref = 0;
    struct wstep step_def;
    CN_TRY(plan_list_get(ctx->arena, state->steps, state->step, &ref));
    CN_TRY(exec_object_get(ctx, ref, &step_def, sizeof step_def));
    if (state->phase == 0) CN_TRY(made_set(ctx, state, state->step, &(struct made){.col = PLAN_COL_NONE}));
    switch (step_def.kind) {
    case W_NODE: return node_step(oper, state, &step_def, batch, row);
    case W_REL: return rel_step(oper, state, &step_def, batch, row);
    case W_DELETE: return delete_step(oper, state, &step_def, batch, row);
    default: break;
    }
    val_ref target;
    struct store_owner owner;
    bool present = false;
    CN_TRY(cell(ctx, state, batch, row, step_def.col, &target));
    CN_TRY(owner_of(ctx, state, &target, step_def.kind != W_PROP && step_def.kind != W_PROPS, &owner, &present));
    if (!present) {
        struct plan_node node;
        CN_TRY(exec_node_get(ctx, oper->node, &node));
        return node.null_target == PLAN_NULL_ERROR ? exec_error(ctx, CN_ERR_TYPE, EXEC_DETAIL_NO_VALUE, nullptr, 0)
                                                   : CN_OK;
    }
    if (step_def.kind == W_PROPS) return props_step_all(oper, state, &step_def, batch, row, &owner);
    if (step_def.kind != W_PROP) {
        if (step_def.key_expr != 0 && state->phase == 0) {
            CN_TRY(row_key(oper, state, &step_def, batch, row, FMT_NAME_LABEL));
            memset(&state->ws, 0, sizeof state->ws);
            state->phase = 1;
        }
        cn_status status = label_step(oper, state, &step_def, &owner, step_def.key_expr != 0 ? 1 : 0);
        return status == CN_EOF ? CN_OK : status;
    }
    uint64_t key = 0;
    if (step_def.key_expr != 0 && state->phase == 0) {
        CN_TRY(row_key(oper, state, &step_def, batch, row, FMT_NAME_PROPERTY));
        memset(&state->ws, 0, sizeof state->ws);
        state->phase = 1;
    }
    if (step_def.key_expr != 0)
        key = state->key_id;
    else
        CN_TRY(id_of(ctx, state, step_def.key, &key));
    val_ref value = {.tag = FMT_TAG_NULL};
    if (step_def.values != 0) CN_TRY(step_value(ctx, state, step_def.values, 0, batch, row, &value));
    if (state->gremlin && owner.kind == FMT_TAG_NODE &&
        (key != FMT_PROP_USERID || step_def.cardinality == PLAN_PROP_META)) {
        bool remove = value.tag == FMT_TAG_UNBOUND || (value.tag == FMT_TAG_NULL && !state->keep_null);
        return vertex_put(ctx, state, &owner, key, step_def.cardinality, remove ? nullptr : &value);
    }
    if (state->keep_null && step_def.values != 0 && value.tag == FMT_TAG_NULL)
        return store_prop_put(ctx->txn, &state->ws, ctx->wait, &owner, key, &value);
    if (value.tag == FMT_TAG_UNBOUND) value.tag = FMT_TAG_NULL;
    return property_write(ctx, state, &owner, key, &value, true);
}

/* The input row, followed by what Create made. */
static cn_status create_cells(struct exec_ctx *ctx, struct write_state *state, const struct exec_batch *batch,
                              uint32_t row, struct exec_batch *out)
{
    CN_TRY(exec_copy_cells(ctx, batch, row, out, 0));
    for (uint32_t i = 0; i < state->n_steps; i++) {
        struct made made;
        CN_TRY(made_get(state, i, &made));
        if (made.col == PLAN_COL_NONE || made.col < batch->n_cols) continue;
        if (made.col >= out->n_cols) return CN_ERR_INTERNAL;
        CN_TRY(exec_batch_cell_set(ctx, out, made.col, &made.v));
    }
    return CN_OK;
}

/* Merge's output: the columns of comb after those of the outer row, with what the row created and the created mark. */
static cn_status merge_cells(struct exec_ctx *ctx, struct write_state *state, struct exec_batch *out)
{
    const struct exec_batch *comb = state->comb.ptr;
    for (uint32_t col = 0; col < out->n_cols; col++) {
        uint32_t src_col = state->n_args + col;
        val_ref value = {.tag = FMT_TAG_NULL};
        bool made = false;
        for (uint32_t i = state->first; i < state->end && !made; i++) {
            struct made step_made;
            CN_TRY(made_get(state, i, &step_made));
            made = step_made.col == src_col;
            if (made) value = step_made.v;
        }
        if (src_col == state->created_col) {
            value.tag = state->created ? FMT_TAG_TRUE : FMT_TAG_FALSE;
        } else if (!made && src_col < comb->n_cols) {
            uint8_t buf[FMT_INLINE_VALUE_MAX];
            CN_TRY(exec_cell_read(ctx, comb, src_col, 0, buf, &value));
            CN_TRY(exec_batch_cell_set(ctx, out, col, &value));
            continue;
        }
        CN_TRY(exec_batch_cell_set(ctx, out, col, &value));
    }
    return CN_OK;
}

/* Runs the row's steps from first to end, then makes its output row; CN_WAIT and CN_PENDING keep the place in the
 * state. */
static cn_status row_write(exec_op *oper, struct write_state *self, const struct exec_batch *batch, uint32_t row)
{
    struct exec_ctx *ctx = exec_op_ctx(oper);
    struct exec_batch *out = exec_out(oper);
    CN_TRY(names_resolve(oper, self));
    for (; !self->emitting && self->step < self->end; self->step++) {
        CN_TRY(step_run(oper, self, batch, row));
        self->selected = self->held = false;
        memset(&self->ws, 0, sizeof self->ws);
        self->phase = 0;
    }
    if (self->collect == TARGET_REPLAY) {
        self->built = 0;
        return CN_OK;
    }
    self->emitting = 1;
    CN_TRY(exec_row_begin_or_emit(oper, out));
    cn_status status;
    if (oper->kind == PLAN_OP_DELETE && out->n_cols == 1 && batch->n_cols > 1) {
        // The extra predicate columns belong only to the scan.
        val_ref node;
        exec_cell_get(batch, 0, row, &node);
        status = exec_batch_cell_set(ctx, out, 0, &node);
    } else {
        status = self->merge ? merge_cells(ctx, self, out) : create_cells(ctx, self, batch, row, out);
    }
    if (status != CN_OK) return exec_row_fail(oper, out, status);
    CN_TRY(exec_row_end_or_emit(oper, out));
    self->emitting = 0;
    self->built = 0;
    return CN_OK;
}

/* Merge's row in comb: the outer row, then the match row if there is one; steps first to end run on it. */
static cn_status merge_build(exec_op *oper, struct write_state *state, const struct exec_batch *match, uint32_t row,
                             uint32_t first, uint32_t end)
{
    struct exec_ctx *ctx = exec_op_ctx(oper);
    struct exec_batch *comb = state->comb.ptr;
    exec_batch_unref(ctx->lobs, comb);
    exec_batch_clear(comb);
    if (match != nullptr && match->n_cols > comb->n_cols - state->n_args) return CN_ERR_INTERNAL;
    CN_TRY(exec_batch_row_begin(comb));
    struct exec_batch *arg = state->arg.ptr;
    cn_status status = arg != nullptr ? exec_copy_cells(ctx, arg, exec_live_row(arg, 0), comb, 0) : CN_OK;
    if (status == CN_OK && match != nullptr) status = exec_copy_cells(ctx, match, row, comb, state->n_args);
    if (status == CN_OK) status = exec_batch_row_end(ctx, comb);
    if (status != CN_OK) {
        exec_batch_row_abort(ctx, comb);
        return status == CN_PENDING ? CN_ERR_INTERNAL : status;
    }
    state->first = state->step = first;
    state->end = end;
    state->built = 1;
    return CN_OK;
}

static cn_status update_chunk(exec_op *oper, struct write_state *state, struct exec_batch *batch)
{
    struct exec_ctx *ctx = exec_op_ctx(oper);
    uint32_t n = exec_live_count(batch) - state->pos;
    if (n > STORE_UPDATE_ROWS) n = STORE_UPDATE_ROWS;
    if (n < 2 || state->n_steps != 1 || state->merge) return CN_OK;
    struct wstep step;
    plan_ref ref;
    CN_TRY(plan_list_get(ctx->arena, state->steps, 0, &ref));
    CN_TRY(exec_object_get(ctx, ref, &step, sizeof step));
    if (step.col >= exec_batch_direct(batch)) return CN_OK;
    if (step.kind == W_DELETE) return detach_chunk(ctx, state, batch, step.col);
    if (!step.independent) return CN_OK;
    CN_TRY(names_resolve(oper, state));
    uint64_t prop;
    CN_TRY(id_of(ctx, state, step.key, &prop));
    struct exec_update change = {0};
    CN_TRY(exec_update_open(ctx, step.values, step.col, prop, &change));
    struct store_update *updates = state->scratch.ptr;
    static_assert(STORE_UPDATE_ROWS * sizeof(*updates) <= MORE_AT);
    if (!state->prepared) {
        for (uint32_t i = 0; i < n; i++) {
            uint32_t row = exec_live_row(batch, state->pos + i);
            val_ref target;
            exec_cell_get(batch, step.col, row, &target);
            if (target.tag != FMT_TAG_NODE || exec_u64_at(target.u.raw, 0) != state->graph) return CN_OK;
            uint64_t node = exec_u64_at(target.u.raw, 1);
            uint32_t j = i;
            while (j && updates[j - 1].node > node) {
                updates[j] = updates[j - 1];
                j--;
            }
            if (j && updates[j - 1].node == node) return CN_OK;
            updates[j].node = node;
            if (change.enabled) continue;
            CN_TRY(exec_exprs_eval(ctx, step.values, 0, batch, row, &updates[j].value));
            if (updates[j].value.tag != FMT_TAG_INTEGER && updates[j].value.tag != FMT_TAG_FLOAT) return CN_OK;
        }
        state->prepared = true;
    }
    cn_status status = store_prop_updates(ctx->txn, &state->ws, ctx->wait, state->graph, prop, updates, n,
                                          change.enabled ? exec_update_apply : nullptr, &change);
    if (status != CN_EOF) CN_TRY(status);
    state->prepared = false;
    memset(&state->ws, 0, sizeof state->ws);
    if (status == CN_OK) {
        state->installed = state->pos + n;
        CN_TRY(made_set(ctx, state, 0, &(struct made){.col = PLAN_COL_NONE}));
    }
    return CN_OK;
}

/* Runs the writes of each input row in order, then outputs the row with what Create made. For Merge, each match row
 * runs ON MATCH. */
static cn_status write_rows(exec_op *oper, struct exec_batch *batch)
{
    struct write_state *self = wstate_of(oper);
    for (; self->pos < exec_live_count(batch); self->pos++) {
        uint32_t row = exec_live_row(batch, self->pos);
        if (!self->built && self->merge) {
            CN_TRY(merge_build(oper, self, batch, row, self->on_match, self->n_steps));
            self->matched = 1;
        } else if (!self->built) {
            self->first = self->step = self->assigned;
            self->end = self->n_steps;
            if (self->pos == self->installed || self->pos == self->detached) CN_TRY(update_chunk(oper, self, batch));
            if (self->pos < self->installed) self->step = self->end;
            self->built = 1;
        }
        CN_TRY(self->merge ? row_write(oper, self, self->comb.ptr, 0) : row_write(oper, self, batch, row));
    }
    self->pos = self->installed = self->detached = 0;
    return CN_OK;
}

struct targets {
    uint32_t count, limit, next;
    uint8_t bits[HELD_AT - PROPS_AT - 12];
};

static struct targets *targets_of(struct write_state *state)
{
    return (void *)((uint8_t *)state->scratch.ptr + PROPS_AT);
}

// The terminal result discards all columns, so its input batch is reused to replay a sparse selection.
static cn_status replay(exec_op *oper)
{
    struct write_state *state = wstate_of(oper);
    struct targets *ids = targets_of(state);
    struct exec_batch *batch = exec_out(oper);
    while (ids->next < ids->limit || batch->rows) {
        if (!batch->rows) {
            while (ids->next < ids->limit && batch->rows < batch->capacity) {
                uint32_t id = ids->next++;
                if (!(ids->bits[id / 8] & (1u << (id % 8)))) continue;
                val_ref node = exec_element(FMT_TAG_NODE, (uint64_t[]){state->graph, id}, 2);
                CN_TRY(exec_row_append(exec_op_ctx(oper), batch, &node, 1));
            }
        }
        CN_TRY(write_rows(oper, batch));
        exec_batch_clear(batch);
    }
    state->collect = TARGET_STREAM;
    return CN_OK;
}

static cn_status selection_open(exec_op *oper, struct write_state *state, const struct exec_batch *batch)
{
    struct exec_ctx *ctx = exec_op_ctx(oper);
    if (state->merge || !state->n_steps || state->gremlin || state->keep_null || exec_out(oper)->n_cols != 1 ||
        exec_live_count(batch) < 2)
        return CN_OK;
    bool eligible;
    CN_TRY(exec_node_write_only(oper, &eligible));
    if (!eligible) return CN_OK;
    for (uint32_t i = 0; i < state->n_steps; i++) {
        struct wstep step;
        plan_ref ref;
        CN_TRY(plan_list_get(ctx->arena, state->steps, i, &ref));
        CN_TRY(exec_object_get(ctx, ref, &step, sizeof step));
        if (step.col) return CN_OK;
        if (oper->kind == PLAN_OP_DELETE) {
            if (state->n_steps != 1 || step.kind != W_DELETE || !step.detach) return CN_OK;
        } else {
            if (step.kind != W_PROP || step.key_expr || !step.values) return CN_OK;
            CN_TRY(exec_row_local(ctx, step.values, &eligible));
            if (!eligible) return CN_OK;
        }
    }
    CN_TRY(names_resolve(oper, state));
    memset(targets_of(state), 0, sizeof(struct targets));
    state->collect = TARGET_COLLECT;
    return CN_OK;
}

static cn_status write_push(exec_op *oper, struct exec_batch *batch)
{
    struct write_state *state = wstate_of(oper);
    if (!state->collect) {
        CN_TRY(selection_open(oper, state, batch));
        if (!state->collect) state->collect = TARGET_STREAM;
    }
    if (state->collect == TARGET_COLLECT) {
        struct targets *ids = targets_of(state);
        for (uint32_t i = 0; i < exec_live_count(batch); i++) {
            val_ref node;
            exec_cell_get(batch, 0, exec_live_row(batch, i), &node);
            uint64_t id = exec_u64_at(node.u.raw, 1);
            if (node.tag != FMT_TAG_NODE || exec_u64_at(node.u.raw, 0) != state->graph || id >= 8 * sizeof ids->bits ||
                (ids->bits[id / 8] & (1u << (id % 8)))) {
                state->collect = TARGET_REPLAY;
                ids->count = i;
                break;
            }
            ids->bits[id / 8] |= (uint8_t)(1u << (id % 8));
            if (id >= ids->limit) ids->limit = (uint32_t)id + 1;
            ids->count++;
        }
        if (state->collect == TARGET_COLLECT) return CN_OK;
    }
    if (state->collect == TARGET_REPLAY) {
        CN_TRY(replay(oper));
        state->pos = targets_of(state)->count;
    }
    return write_rows(oper, batch);
}

struct assignment {
    struct property_copy copy;
    exec_op *oper;
    plan_ref values;
};

static cn_status assign_value(void *arg, struct store_update *row, uint32_t n)
{
    CN_ASSERT(n == 1);
    struct assignment *a = arg;
    struct exec_ctx *ctx = exec_op_ctx(a->oper);
    property_release(ctx, &a->copy);
    struct exec_batch *batch = exec_out(a->oper);
    val_ref node = exec_element(FMT_TAG_NODE, (uint64_t[]){wstate_of(a->oper)->graph, row->node}, 2);
    CN_TRY(exec_row_append(ctx, batch, &node, 1));
    cn_status status = exec_exprs_eval(ctx, a->values, 0, batch, 0, &row->value);
    exec_batch_clear(batch);
    CN_TRY(status);
    return wstate_of(a->oper)->check_properties ? property_value(ctx, &row->value, &a->copy) : CN_OK;
}

static cn_status selection_finish(exec_op *oper, struct write_state *state)
{
    while (state->collect == TARGET_COLLECT && state->assigned < state->n_steps) {
        struct exec_ctx *ctx = exec_op_ctx(oper);
        struct exec_update change = {0};
        struct assignment a = {.oper = oper};
        uint32_t item = 0;
        if (oper->kind != PLAN_OP_DELETE) {
            struct wstep step;
            plan_ref ref;
            CN_TRY(plan_list_get(ctx->arena, state->steps, state->assigned, &ref));
            CN_TRY(exec_object_get(ctx, ref, &step, sizeof step));
            CN_TRY(id_of(ctx, state, step.key, &state->key_id));
            if (state->n_steps == 1) CN_TRY(exec_update_open(ctx, step.values, 0, state->key_id, &change));
            if (!change.enabled) {
                item = state->assigned + 1;
                a.values = step.values;
            }
        }
        struct targets *ids = targets_of(state);
        cn_status status =
            store_rebuild(ctx->txn, ctx->wait, state->graph, state->key_id, ids->bits, ids->limit, ids->count,
                          item             ? assign_value
                          : change.enabled ? exec_update_apply
                                           : nullptr,
                          item ? (void *)&a : (void *)&change, item);
        property_release(ctx, &a.copy);
        if (status == CN_EOF)
            state->collect = TARGET_REPLAY;
        else {
            CN_TRY(status);
            state->assigned++;
        }
    }
    return state->collect == TARGET_REPLAY ? replay(oper) : CN_OK;
}

/* Merge without a match row creates its pattern and runs ON CREATE. */
static cn_status write_finish(exec_op *oper)
{
    struct write_state *state = wstate_of(oper);
    CN_TRY(selection_finish(oper, state));
    if (state->merge && !state->matched) {
        if (!state->built) {
            CN_TRY(merge_build(oper, state, nullptr, 0, 0, state->on_match));
            state->created = 1;
        }
        CN_TRY(row_write(oper, state, state->comb.ptr, 0));
        state->matched = 1;
    }
    const struct exec_batch *ids = state->deleted.ptr;
    if (ids != nullptr && ids->rows > 0) {
        CN_TRY(exec_deleted_add(oper, ids));
        exec_batch_clear(state->deleted.ptr);
    }
    return CN_EOF;
}

cn_status exec_write_save(exec_op *oper)
{
    struct write_state *state = wstate_of(oper);
    if (state->scratch.ptr != nullptr && !made_more(state)->open) CN_TRY(exec_save_slab(oper, &state->scratch));
    return exec_save_slab(oper, &state->deleted);
}

static void write_close(exec_op *oper)
{
    struct write_state *state = wstate_of(oper);
    if (state->comb.ptr != nullptr) {
        exec_batch_unref(exec_op_ctx(oper)->lobs, state->comb.ptr);
        exec_op_slab_put(oper, state->comb);
    }
    if (state->scratch.ptr != nullptr && made_more(state)->open) pc_array_close(&made_more(state)->more);
    mem_slab *slabs[] = {&state->scratch, &state->deleted, &state->arg};
    for (size_t i = 0; i < sizeof slabs / sizeof slabs[0]; i++)
        if (slabs[i]->ptr != nullptr) exec_op_slab_put(oper, *slabs[i]);
    state->scratch = state->deleted = state->arg = state->comb = (mem_slab){0};
}

const exec_vtab exec_write_vtab = {write_open, write_push, write_finish, exec_no_park, exec_no_park, write_close};
