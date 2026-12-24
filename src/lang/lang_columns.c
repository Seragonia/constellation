/* The output columns of every node of a lowered plan, derived from its children and its operator (12-plan.md). */
#include "exec.h"
#include "lang.h"
#include "val.h"

#include <string.h>

#define TAG(t) (1u << (t))
enum : uint32_t { ANY = PLAN_TYPE_ANY_TAGS, NODE = TAG(FMT_TAG_NODE), REL = TAG(FMT_TAG_RELATIONSHIP) };

/* The row being built: out holds its column references by position (0 means not filled yet) and n is its width. */
struct cols {
    struct plan_arena *arena;
    struct base_error *err;
    struct pc_array out;
    uint64_t n;
    uint64_t base;     /* the columns passed through; what the operator adds comes after and is one group */
    uint64_t shift;    /* Merge numbers its columns after the outer row, which its output leaves out */
    plan_ref same;     /* the list the row was started from, while nothing was added */
    plan_ref prefix;   /* the list holding the first base columns while out does not: most operators keep them */
    uint8_t flags;     /* of every new column's type */
    uint8_t pad_flags; /* of the inner columns of a LEFT row, which one without inner rows leaves unbound */
    bool quads;
};

/* A copy of the object at ref, or zeroes when there is no object, as for a node without a parameter record. */
static cn_status obj_get(struct plan_arena *arena, plan_ref ref, void *out, uint32_t bytes)
{
    memset(out, 0, bytes);
    return ref == 0 ? CN_OK : plan_arena_read(arena, ref, out, bytes);
}

static cn_status bad(struct cols *row, const char *message)
{
    return base_error_set(row->err, CN_ERR_INTERNAL, 0, message);
}

static cn_status col_new(struct cols *row, const struct plan_column *col, plan_ref *out)
{
    void *pinned = nullptr;
    CN_TRY(plan_arena_alloc(row->arena, sizeof *col, out));
    CN_TRY(plan_arena_pin(row->arena, *out, &pinned));
    memcpy(pinned, col, sizeof *col);
    plan_arena_unpin(row->arena, *out);
    return CN_OK;
}

static cn_status put(struct cols *row, uint64_t idx, const struct plan_column *col)
{
    if (idx >= EXEC_SCHEMA_COLS_MAX)
        return base_error_set(row->err, CN_ERR_UNSUPPORTED, 0, "more than 65,535 columns in one row");
    plan_ref ref = 0;
    const plan_ref none = 0;
    for (uint64_t i = 0; idx < row->base && row->prefix != 0 && i < row->base; i++) {
        CN_TRY(plan_list_get(row->arena, row->prefix, i, &ref));
        CN_TRY(pc_array_set(&row->out, i, &ref));
    }
    if (idx < row->base) row->prefix = 0;
    CN_TRY(col_new(row, col, &ref));
    for (; row->n < idx; row->n++) CN_TRY(pc_array_set(&row->out, row->n, &none));
    CN_TRY(pc_array_set(&row->out, idx, &ref));
    if (idx >= row->n) row->n = idx + 1;
    row->same = 0;
    return CN_OK;
}

/* A column that the operator adds at col. A column of its input is already bound and keeps its type. */
static cn_status add(struct cols *row, uint64_t col, uint8_t kind, uint32_t tags)
{
    if (col == PLAN_COL_NONE || col < row->shift + row->base) return CN_OK;
    struct plan_column made = {.type = {.tags = tags, .flags = row->flags}, .group = (uint32_t)row->base, .kind = kind};
    return put(row, col - row->shift, &made);
}

/* The column at ref repeated at idx, in group, under name when name is not 0. */
static cn_status copy(struct cols *row, uint64_t idx, plan_ref ref, uint32_t group, plan_ref name)
{
    struct plan_column col;
    CN_TRY(obj_get(row->arena, ref, &col, sizeof col));
    col.group = group;
    if (name != 0) col.name = name;
    return put(row, idx, &col);
}

/* Starts the row from the columns of list, which pass through. out takes them only when one is replaced, so an operator
 * that adds a column to a wide row copies the list a block at a time. */
static cn_status base_of(struct cols *row, plan_ref list)
{
    uint64_t count = 0;
    CN_TRY(plan_list_count(row->arena, list, &count));
    row->n = row->base = count;
    row->same = row->prefix = list;
    return CN_OK;
}

static cn_status child_cols(struct plan_arena *arena, const struct plan_node *node, uint64_t pos, plan_ref *out)
{
    plan_ref child = 0;
    struct plan_node child_node;
    CN_TRY(plan_list_get(arena, node->children, pos, &child));
    CN_TRY(obj_get(arena, child, &child_node, sizeof child_node));
    *out = child_node.columns;
    return CN_OK;
}

/* One column per expression of list, after the row so far. An expression that only reads an input column is that
 * column. */
static cn_status exprs_add(struct cols *row, plan_ref input, plan_ref list)
{
    uint64_t count = 0, n_in = 0, first = row->n;
    CN_TRY(plan_list_count(row->arena, list, &count));
    CN_TRY(plan_list_count(row->arena, input, &n_in));
    for (uint64_t i = 0; i < count; i++) {
        plan_ref ref = 0;
        struct plan_expr expr;
        CN_TRY(plan_list_get(row->arena, list, i, &ref));
        CN_TRY(obj_get(row->arena, ref, &expr, sizeof expr));
        if (expr.kind != PLAN_EXPR_COLUMN || expr.arg >= n_in) {
            CN_TRY(add(row, first + i, PLAN_COL_VALUE, ANY));
            continue;
        }
        CN_TRY(plan_list_get(row->arena, input, expr.arg, &ref));
        CN_TRY(copy(row, first + i, ref, (uint32_t)row->base, 0));
    }
    return CN_OK;
}

/* A value column at each column in a list of integers; mask drops PLAN_PATH_BIND_ONE. */
static cn_status ints_add(struct cols *row, plan_ref list, uint64_t mask)
{
    uint64_t count = 0;
    CN_TRY(plan_list_count(row->arena, list, &count));
    for (uint64_t i = 0; i < count; i++) {
        plan_ref col = 0;
        CN_TRY(plan_list_get(row->arena, list, i, &col));
        CN_TRY(add(row, col & mask, PLAN_COL_VALUE, ANY));
    }
    return CN_OK;
}

static cn_status element_add(struct cols *row, uint64_t col, uint8_t element)
{
    return element == PLAN_ELEMENT_NODE ? add(row, col, PLAN_COL_NODE, NODE)
                                        : add(row, col, PLAN_COL_RELATIONSHIP, REL);
}

static cn_status items_add(struct cols *row, plan_ref items)
{
    uint64_t count = 0;
    CN_TRY(plan_list_count(row->arena, items, &count));
    for (uint64_t i = 0; i < count; i++) {
        plan_ref ref = 0;
        struct plan_create_item item;
        CN_TRY(plan_list_get(row->arena, items, i, &ref));
        CN_TRY(obj_get(row->arena, ref, &item, sizeof item));
        CN_TRY(element_add(row, item.out_col, item.element));
    }
    return CN_OK;
}

static cn_status scan_add(struct cols *row, const struct plan_node *node)
{
    struct plan_scan params;
    CN_TRY(obj_get(row->arena, node->params, &params, sizeof params));
    if (params.element != PLAN_ELEMENT_QUAD) return element_add(row, params.out_col, params.element);
    for (uint32_t i = 0; i < 4 && params.out_col != PLAN_COL_NONE; i++) // s, p, o and the graph
        CN_TRY(add(row, (uint64_t)params.out_col + i, PLAN_COL_VALUE, ANY));
    return CN_OK;
}

static cn_status seek_add(struct cols *row, const struct plan_node *node)
{
    struct plan_seek params;
    CN_TRY(obj_get(row->arena, node->params, &params, sizeof params));
    bool nodes = params.keyspace == FMT_KS_NODE || params.keyspace == FMT_KS_LABEL;
    bool rels = params.keyspace == FMT_KS_OUT || params.keyspace == FMT_KS_IN || params.keyspace == FMT_KS_RTYPE;
    return add(row, params.out_col, nodes ? PLAN_COL_NODE : rels ? PLAN_COL_RELATIONSHIP : PLAN_COL_VALUE, ANY);
}

/* Over quads, the end is a term, and the path is a list of terms. */
static cn_status path_add(struct cols *row, const struct plan_node *node)
{
    struct plan_path_search params;
    CN_TRY(obj_get(row->arena, node->params, &params, sizeof params));
    CN_TRY(add(row, params.to_col, row->quads ? PLAN_COL_VALUE : PLAN_COL_NODE, row->quads ? ANY : NODE));
    CN_TRY(add(row, params.path_col, row->quads ? PLAN_COL_VALUE : PLAN_COL_PATH, ANY));
    return ints_add(row, params.bindings, PLAN_PATH_BIND_ONE - 1);
}

/* Join and Apply: left (outer) columns, then right (inner); of an Apply also none, or mark. */
static cn_status pair_cols(struct cols *row, const struct plan_node *node)
{
    if (node->join_kind == PLAN_JOIN_SEMI) return CN_OK;
    if (node->join_kind == PLAN_JOIN_MARK) {
        struct plan_apply params;
        CN_TRY(obj_get(row->arena, node->params, &params, sizeof params));
        return add(row, params.mark_col, PLAN_COL_VALUE, ANY);
    }
    plan_ref right = 0;
    uint64_t count = 0, n_left = row->n;
    CN_TRY(child_cols(row->arena, node, 1, &right));
    CN_TRY(plan_list_count(row->arena, right, &count));
    for (uint64_t i = 0; i < count; i++) {
        plan_ref ref = 0;
        struct plan_column col;
        CN_TRY(plan_list_get(row->arena, right, i, &ref));
        CN_TRY(obj_get(row->arena, ref, &col, sizeof col));
        col.group += (uint32_t)n_left;
        if (node->join_kind == PLAN_JOIN_LEFT) col.type.flags |= row->pad_flags;
        CN_TRY(put(row, n_left + i, &col));
    }
    return CN_OK;
}

/* A Union whose maps start at their keys: each child gives the columns it covers that no earlier child gave, read in
 * one pass over the maps; a column no child has is a value. */
static cn_status ranged_cols(struct cols *row, const struct plan_node *node, const struct plan_set_op *params)
{
    uint64_t width = 0;
    for (uint64_t branch = 0; branch < node->child_count; branch++) {
        plan_ref map = 0, start = 0, list = 0;
        uint64_t n_map = 0, n_child = 0;
        CN_TRY(plan_list_get(row->arena, params->columns, branch, &map));
        CN_TRY(plan_list_get(row->arena, params->keys, branch, &start));
        CN_TRY(plan_list_count(row->arena, map, &n_map));
        CN_TRY(child_cols(row->arena, node, branch, &list));
        CN_TRY(plan_list_count(row->arena, list, &n_child));
        if (start + n_map > width) width = start + n_map;
        for (uint64_t j = 0; j < n_map; j++) {
            plan_ref src = 0, ref = 0, held = 0;
            struct plan_column col;
            CN_TRY(plan_list_get(row->arena, map, j, &src));
            if (start + j < row->n) CN_TRY(pc_array_get(&row->out, start + j, &held));
            if (src == PLAN_COL_NONE || held != 0) continue;
            if (src >= n_child) return bad(row, "a set operator column past its input");
            CN_TRY(plan_list_get(row->arena, list, src, &ref));
            CN_TRY(obj_get(row->arena, ref, &col, sizeof col));
            col.type = (struct plan_type){.tags = ANY, .flags = row->flags};
            col.group = 0;
            CN_TRY(put(row, start + j, &col));
        }
    }
    for (uint64_t i = 0; i < width; i++) {
        plan_ref held = 0;
        struct plan_column col = {.type = {.tags = ANY, .flags = row->flags}, .kind = PLAN_COL_VALUE};
        if (i < row->n) CN_TRY(pc_array_get(&row->out, i, &held));
        if (held == 0) CN_TRY(put(row, i, &col));
    }
    return CN_OK;
}

/* Union, Intersect, Except: output column i is a column of each child, or of none, and the first child that has it
 * gives its kind and name. Without a map, the children's columns match by position. */
static cn_status set_op_cols(struct cols *row, const struct plan_node *node, plan_ref first)
{
    struct plan_set_op params;
    CN_TRY(obj_get(row->arena, node->params, &params, sizeof params));
    if (params.columns == 0) return base_of(row, first);
    if (node->op == PLAN_OP_UNION && params.keys != 0) return ranged_cols(row, node, &params);
    plan_ref map = 0;
    uint64_t width = 0;
    CN_TRY(plan_list_get(row->arena, params.columns, 0, &map));
    CN_TRY(plan_list_count(row->arena, map, &width));
    for (uint64_t i = 0; i < width; i++) {
        struct plan_column col = {.kind = PLAN_COL_VALUE};
        for (uint64_t branch = 0; branch < node->child_count; branch++) {
            plan_ref src = 0, list = 0, ref = 0;
            uint64_t n_child = 0;
            CN_TRY(plan_list_get(row->arena, params.columns, branch, &map));
            CN_TRY(plan_list_get(row->arena, map, i, &src));
            CN_TRY(child_cols(row->arena, node, branch, &list));
            CN_TRY(plan_list_count(row->arena, list, &n_child));
            if (src == PLAN_COL_NONE) continue;
            if (src >= n_child) return bad(row, "a set operator column past its input");
            CN_TRY(plan_list_get(row->arena, list, src, &ref));
            CN_TRY(obj_get(row->arena, ref, &col, sizeof col));
            break;
        }
        col.type = (struct plan_type){.tags = ANY, .flags = row->flags};
        col.group = 0;
        CN_TRY(put(row, i, &col));
    }
    return CN_OK;
}

/* Result: the selected input columns under their names. */
static cn_status result_cols(struct cols *row, const struct plan_node *node, plan_ref input)
{
    struct plan_result params;
    uint64_t count = 0, n_in = 0, n_names = 0;
    CN_TRY(obj_get(row->arena, node->params, &params, sizeof params));
    CN_TRY(plan_list_count(row->arena, params.columns, &count));
    CN_TRY(plan_list_count(row->arena, params.names, &n_names));
    CN_TRY(plan_list_count(row->arena, input, &n_in));
    for (uint64_t i = 0; i < count; i++) {
        plan_ref src = 0, name = 0, ref = 0;
        CN_TRY(plan_list_get(row->arena, params.columns, i, &src));
        if (i < n_names) CN_TRY(plan_list_get(row->arena, params.names, i, &name));
        if (src >= n_in) return bad(row, "a result column past its input");
        CN_TRY(plan_list_get(row->arena, input, src, &ref));
        CN_TRY(copy(row, i, ref, 0, name));
    }
    return CN_OK;
}

/* The columns of node over input, which are the columns of its first child; arg is the row that its Argument leaves
 * receive. */
static cn_status node_cols(struct cols *row, const struct plan_node *node, plan_ref input, plan_ref arg)
{
    uint64_t n_args = 0;
    CN_TRY(base_of(row, 0));
    row->shift = 0;
    switch ((enum plan_op)node->op) {
    case PLAN_OP_ARGUMENT:
        CN_TRY(plan_list_count(row->arena, arg, &n_args));
        for (uint64_t i = 0; i < n_args; i++) {
            plan_ref ref = 0;
            CN_TRY(plan_list_get(row->arena, arg, i, &ref));
            CN_TRY(copy(row, i, ref, 0, 0));
        }
        return CN_OK;
    case PLAN_OP_CATALOG: return CN_OK;
    case PLAN_OP_VALUES: {
        struct plan_values params;
        CN_TRY(obj_get(row->arena, node->params, &params, sizeof params));
        for (uint32_t i = 0; i < params.n_cols; i++) CN_TRY(add(row, i, PLAN_COL_VALUE, ANY));
        return CN_OK;
    }
    case PLAN_OP_CONSTRUCT_GRAPH: // s, p and o of each triple
        for (uint32_t i = 0; i < 3; i++) CN_TRY(add(row, i, PLAN_COL_VALUE, ANY));
        return CN_OK;
    case PLAN_OP_CONSTRUCT_TREE: return add(row, 0, PLAN_COL_VALUE, ANY);
    case PLAN_OP_EXPLAIN: return add(row, 0, PLAN_COL_VALUE, TAG(FMT_TAG_STRING));
    case PLAN_OP_PROJECT: {
        struct plan_project params;
        CN_TRY(obj_get(row->arena, node->params, &params, sizeof params));
        if (params.keep_input) CN_TRY(base_of(row, input));
        return exprs_add(row, input, params.items);
    }
    case PLAN_OP_AGGREGATE: {
        struct plan_aggregate params;
        uint64_t n_keys = 0, n_funcs = 0;
        CN_TRY(obj_get(row->arena, node->params, &params, sizeof params));
        CN_TRY(exprs_add(row, input, params.keys));
        CN_TRY(plan_list_count(row->arena, params.keys, &n_keys));
        CN_TRY(plan_list_count(row->arena, params.functions, &n_funcs));
        for (uint64_t i = 0; i < n_funcs; i++) CN_TRY(add(row, n_keys + i, PLAN_COL_VALUE, ANY));
        return CN_OK;
    }
    case PLAN_OP_UNION: return set_op_cols(row, node, input);
    case PLAN_OP_RESULT: return result_cols(row, node, input);
    case PLAN_OP_JOIN:
    case PLAN_OP_HASH_JOIN:
    case PLAN_OP_APPLY: CN_TRY(base_of(row, input)); return pair_cols(row, node);
    case PLAN_OP_SCAN: CN_TRY(base_of(row, input)); return scan_add(row, node);
    case PLAN_OP_SEEK: CN_TRY(base_of(row, input)); return seek_add(row, node);
    case PLAN_OP_PATH_SEARCH: CN_TRY(base_of(row, input)); return path_add(row, node);
    case PLAN_OP_PROCEDURE_CALL:
    case PLAN_OP_ANALYZE:
    case PLAN_OP_ALGORITHM: {
        struct plan_procedure_call params;
        CN_TRY(obj_get(row->arena, node->params, &params, sizeof params));
        CN_TRY(base_of(row, input));
        return ints_add(row, params.yields, UINT64_MAX);
    }
    case PLAN_OP_EXPAND: {
        struct plan_expand params;
        CN_TRY(obj_get(row->arena, node->params, &params, sizeof params));
        CN_TRY(base_of(row, input));
        CN_TRY(add(row, params.rel_col, PLAN_COL_RELATIONSHIP, REL));
        return add(row, params.to_col, PLAN_COL_NODE, NODE);
    }
    case PLAN_OP_UNWIND: {
        // The type the front end knows for the items of the list, which is a list or null.
        struct plan_unwind params;
        struct plan_expr list;
        struct plan_type item = {.tags = ANY};
        CN_TRY(obj_get(row->arena, node->params, &params, sizeof params));
        CN_TRY(obj_get(row->arena, params.list, &list, sizeof list));
        if ((list.type.tags & ~TAG(FMT_TAG_NULL)) == TAG(FMT_TAG_LIST) && list.type.element != 0)
            CN_TRY(obj_get(row->arena, list.type.element, &item, sizeof item));
        CN_TRY(base_of(row, input));
        return add(row, params.out_col, PLAN_COL_VALUE, item.tags == 0 ? ANY : item.tags);
    }
    case PLAN_OP_CREATE: {
        struct plan_writes params;
        CN_TRY(obj_get(row->arena, node->params, &params, sizeof params));
        CN_TRY(base_of(row, input));
        return items_add(row, params.items);
    }
    case PLAN_OP_MERGE: { // the match row, then what the pattern creates past it and the mark
        struct plan_merge params;
        CN_TRY(obj_get(row->arena, node->params, &params, sizeof params));
        CN_TRY(plan_list_count(row->arena, arg, &row->shift));
        CN_TRY(base_of(row, input));
        CN_TRY(items_add(row, params.pattern));
        return (params.flags & PLAN_MERGE_MARK) != 0 ? add(row, params.created_col, PLAN_COL_VALUE, ANY) : CN_OK;
    }
    case PLAN_OP_LOAD: // the document, after the input
        CN_TRY(base_of(row, input));
        return add(row, row->n, PLAN_COL_VALUE, ANY);
    case PLAN_OP_COPY_FROM: // rows_read to nodes_created, as integers
        for (uint64_t i = 0; i < 7; i++) CN_TRY(add(row, i, PLAN_COL_VALUE, TAG(FMT_TAG_INTEGER)));
        return CN_OK;
    case PLAN_OP_FILE_WRITE:
    case PLAN_OP_PARQUET_WRITE: return add(row, 0, PLAN_COL_VALUE, TAG(FMT_TAG_INTEGER)); // rows_written
    case PLAN_OP_PARQUET_TRANSPOSE:                                                       // group, column, row, value
        for (uint64_t i = 0; i < 3; i++) CN_TRY(add(row, i, PLAN_COL_VALUE, TAG(FMT_TAG_INTEGER)));
        return add(row, 3, PLAN_COL_VALUE, ANY);
    case PLAN_OP_FILTER:
    case PLAN_OP_LIMIT:
    case PLAN_OP_DISTINCT:
    case PLAN_OP_SORT:
    case PLAN_OP_TOP_K:
    case PLAN_OP_MINUS:
    case PLAN_OP_EAGER:
    case PLAN_OP_REPEAT:
    case PLAN_OP_SIDE_EFFECT:
    case PLAN_OP_BARRIER:
    case PLAN_OP_UNIQUE_RELS:
    case PLAN_OP_SET_PROPERTY:
    case PLAN_OP_SET_LABELS:
    case PLAN_OP_REMOVE_PROPERTY:
    case PLAN_OP_REMOVE_LABELS:
    case PLAN_OP_DELETE:
    case PLAN_OP_UPDATE_QUADS:
    case PLAN_OP_PROFILE: return base_of(row, input);
    case PLAN_OP_EXPAND_INTO:
    case PLAN_OP_MULTIWAY_EXPAND:
    case PLAN_OP_AGG_FANOUT:
    case PLAN_OP_HASH_AGG:
    case PLAN_OP_HASH_DISTINCT:
    case PLAN_OP_COUNT: break;
    }
    return bad(row, "an operator the optimizer makes, in a lowered plan");
}

static cn_status finish(struct cols *row, plan_ref node_ref)
{
    plan_ref list = row->same;
    uint64_t from = 0;
    if (row->same == 0 && row->prefix != 0) {
        CN_TRY(plan_list_copy(row->arena, row->prefix, row->base, &list));
        from = row->base;
    }
    for (uint64_t i = from; row->same == 0 && i < row->n; i++) {
        plan_ref ref = 0;
        CN_TRY(pc_array_get(&row->out, i, &ref));
        // A front end may give a column a number past columns that nothing fills, as when a sub-plan is placed where
        // the row is narrower than where it was bound. Those columns are in the row and stay null.
        const struct plan_column gap = {
            .type = {.tags = ANY, .flags = row->flags}, .group = (uint32_t)row->base, .kind = PLAN_COL_VALUE};
        if (ref == 0) CN_TRY(col_new(row, &gap, &ref));
        CN_TRY(plan_list_append(row->arena, &list, ref));
    }
    struct plan_node *pinned = nullptr;
    CN_TRY(plan_node_pin(row->arena, node_ref, &pinned));
    pinned->columns = list;
    plan_node_unpin(row->arena, node_ref);
    return CN_OK;
}

static cn_status push_list(struct plan_arena *arena, struct pc_stack *stack, plan_ref list)
{
    uint64_t count = 0;
    CN_TRY(plan_list_count(arena, list, &count));
    for (uint64_t i = 0; i < count; i++) {
        plan_ref ref = 0;
        CN_TRY(plan_list_get(arena, list, i, &ref));
        if (ref != 0) CN_TRY(pc_stack_push(stack, &ref));
    }
    return CN_OK;
}

/* The expressions of a holder that may run an inline SUBQUERY: Project items, a Filter's test, and PathSearch tests. */
static cn_status push_holder(struct plan_arena *arena, struct pc_stack *stack, const struct plan_node *node)
{
    if (node->op == PLAN_OP_PROJECT) {
        struct plan_project params;
        CN_TRY(obj_get(arena, node->params, &params, sizeof params));
        return push_list(arena, stack, params.items);
    }
    if (node->op == PLAN_OP_FILTER) {
        struct plan_filter params;
        CN_TRY(obj_get(arena, node->params, &params, sizeof params));
        return params.predicate != 0 ? pc_stack_push(stack, &params.predicate) : CN_OK;
    }
    struct plan_path_search params;
    uint64_t count = 0;
    CN_TRY(obj_get(arena, node->params, &params, sizeof params));
    if (params.predicate != 0) CN_TRY(pc_stack_push(stack, &params.predicate));
    CN_TRY(plan_list_count(arena, params.transitions, &count));
    for (uint64_t i = 0; i < count; i++) {
        plan_ref ref = 0;
        struct plan_path_transition move;
        CN_TRY(plan_list_get(arena, params.transitions, i, &ref));
        CN_TRY(obj_get(arena, ref, &move, sizeof move));
        if (move.predicate != 0) CN_TRY(pc_stack_push(stack, &move.predicate));
        if (move.row_predicate != 0) CN_TRY(pc_stack_push(stack, &move.row_predicate));
    }
    return CN_OK;
}

/* The SUBQUERY whose sub-plan is child pos of the holder; CN_ERR_NOT_FOUND when no expression of the holder runs it. */
static cn_status find_inline(struct plan_arena *arena, struct run_ctx *run, const struct plan_node *node, uint64_t pos,
                             struct plan_expr *out)
{
    struct pc_stack stack = {0};
    CN_TRY(pc_stack_open(&stack, run, sizeof(plan_ref)));
    cn_status status = push_holder(arena, &stack, node);
    while (status == CN_OK) {
        plan_ref ref = 0;
        status = pc_stack_pop(&stack, &ref);
        if (status == CN_OK) status = obj_get(arena, ref, out, sizeof *out);
        if (status != CN_OK || (out->kind == PLAN_EXPR_SUBQUERY && out->arg == pos)) break;
        status = push_list(arena, &stack, out->children);
    }
    pc_stack_close(&stack);
    return status == CN_EOF ? CN_ERR_NOT_FOUND : status;
}

/* The row that the Argument leaves below child pos receive: the arguments of an Apply, the input of a Repeat body, or,
 * for an inline sub-plan, the first input columns of its holder and then one value per child of its SUBQUERY. Any other
 * child sees what its parent's Argument sees. */
static cn_status child_arg(struct cols *row, struct run_ctx *run, const struct plan_node *node, uint64_t pos,
                           plan_ref *arg)
{
    bool holder = node->op == PLAN_OP_PROJECT || node->op == PLAN_OP_FILTER || node->op == PLAN_OP_PATH_SEARCH;
    if (pos == 0 || (node->op != PLAN_OP_APPLY && node->op != PLAN_OP_REPEAT && !holder)) return CN_OK;
    plan_ref input = 0, picks = 0;
    uint64_t n_in = 0, take = 0, extra = 0;
    CN_TRY(child_cols(row->arena, node, 0, &input));
    *arg = input;
    if (node->op == PLAN_OP_REPEAT) return CN_OK;
    CN_TRY(plan_list_count(row->arena, input, &n_in));
    if (node->op == PLAN_OP_APPLY) {
        struct plan_apply params;
        CN_TRY(obj_get(row->arena, node->params, &params, sizeof params));
        picks = params.arguments;
        CN_TRY(plan_list_count(row->arena, picks, &take));
    } else {
        struct plan_expr sub;
        cn_status status = find_inline(row->arena, run, node, pos, &sub);
        if (status == CN_ERR_NOT_FOUND) return bad(row, "an inline sub-plan no expression of its holder runs");
        CN_TRY(status);
        take = sub.aux;
        extra = sub.child_count;
    }
    *arg = 0;
    for (uint64_t i = 0; i < take + extra; i++) {
        plan_ref col = i, ref = 0;
        const struct plan_column value = {.type = {.tags = ANY, .flags = row->flags}, .kind = PLAN_COL_VALUE};
        if (i < take && picks != 0) CN_TRY(plan_list_get(row->arena, picks, i, &col));
        if (i < take && col >= n_in) return bad(row, "an Argument column past the row it comes from");
        if (i < take)
            CN_TRY(plan_list_get(row->arena, input, col, &ref));
        else
            CN_TRY(col_new(row, &value, &ref));
        CN_TRY(plan_list_append(row->arena, arg, ref));
    }
    return CN_OK;
}

/* A node on the walk: its next child to visit, and the row its Argument leaves receive. */
struct frame {
    plan_ref ref;
    plan_ref arg;
    uint64_t next;
};

/* Children come before their parents, on an explicit stack. A node that already has columns keeps them. */
static cn_status walk(struct cols *row, struct run_ctx *run, struct pc_stack *stack, plan_ref root)
{
    struct frame top = {.ref = root};
    CN_TRY(pc_stack_push(stack, &top));
    for (;;) {
        cn_status status = pc_stack_pop(stack, &top);
        if (status == CN_EOF) return CN_OK;
        CN_TRY(status);
        struct plan_node node;
        CN_TRY(obj_get(row->arena, top.ref, &node, sizeof node));
        if (top.next < node.child_count) {
            struct frame child = {.arg = top.arg};
            CN_TRY(plan_list_get(row->arena, node.children, top.next, &child.ref));
            CN_TRY(child_arg(row, run, &node, top.next, &child.arg));
            top.next++;
            CN_TRY(pc_stack_push(stack, &top));
            CN_TRY(pc_stack_push(stack, &child));
            continue;
        }
        if (node.columns != 0) continue;
        plan_ref input = 0;
        if (node.child_count > 0) CN_TRY(child_cols(row->arena, &node, 0, &input));
        CN_TRY(node_cols(row, &node, input, top.arg));
        CN_TRY(finish(row, top.ref));
    }
}

cn_status lang_columns(struct plan_arena *arena, struct run_ctx *run, plan_ref root)
{
    struct plan_sem sem;
    CN_TRY(plan_sem_get(arena, &sem));
    struct cols row = {.arena = arena,
                       .err = run->error,
                       .flags =
                           PLAN_TYPE_NULLABLE | (sem.missing == PLAN_MISSING_UNBOUND ? PLAN_TYPE_MAY_BE_UNBOUND : 0),
                       .pad_flags = sem.missing >= PLAN_MISSING_UNBOUND ? PLAN_TYPE_MAY_BE_UNBOUND : 0,
                       .quads = sem.cmp_mode == VAL_CMP_SPARQL_TERM || sem.cmp_mode == VAL_CMP_SPARQL_VALUE};
    struct pc_stack stack = {0};
    CN_TRY(pc_array_open(&row.out, run, sizeof(plan_ref), 0));
    cn_status status = pc_stack_open(&stack, run, sizeof(struct frame));
    if (status == CN_OK) status = walk(&row, run, &stack, root);
    pc_stack_close(&stack);
    pc_array_close(&row.out);
    return status;
}
