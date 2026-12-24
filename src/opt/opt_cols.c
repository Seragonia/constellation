/* Column remaps of a physical plan. One table names the column fields of each operator's record (12-plan.md), so a
 * remap that moves the input and output columns of a node rewrites them all. The first such remap is the outer-row id
 * of an Apply's inner sub-plan. */
#include "exec.h"
#include "opt_internal.h"

#include <stddef.h>
#include <string.h>

/* How a field holds columns. */
enum : uint8_t {
    OC_IN = 1,    /* u32 input column, PLAN_COL_NONE kept */
    OC_OUT,       /* u32 output column */
    OC_TO,        /* u32 target: an input column when the flag byte at aux has PLAN_PARAM_TO_BOUND, else output */
    OC_IN_EXPR,   /* expression over the input row */
    OC_OUT_EXPR,  /* expression over the output row */
    OC_MOVE_EXPR, /* over the input row and a move's own elements (PLAN_PATH_COL_*) */
    OC_IN_EXPRS,  /* list of expressions over the input row */
    OC_IN_INTS,   /* list of input columns */
    OC_OUT_INTS,  /* list of output columns */
    OC_BINDINGS,  /* list of output columns, each with its PLAN_PATH_BIND_* flags kept */
    OC_RECORDS    /* list of records of kind aux */
};

enum : uint8_t {
    OCR_NONE,
    OCR_FILTER,
    OCR_PROJECT,
    OCR_UNWIND,
    OCR_SORT,
    OCR_SORT_KEY,
    OCR_DISTINCT,
    OCR_AGGREGATE,
    OCR_AGG_ITEM,
    OCR_SCAN,
    OCR_SEEK,
    OCR_EXPAND,
    OCR_MULTIWAY,
    OCR_PATH,
    OCR_MOVE,
    OCR_UNIQUE_RELS,
    OCR_CALL,
    OCR_CREATE,
    OCR_CREATE_ITEM,
    OCR_WRITES,
    OCR_WRITE_ITEM,
    OCR_DELETE,
    OCR_RESULT,
    OCR_TREE,
    OCR_TREE_FIELD,
    OCR_KINDS
};

struct oc_field {
    uint8_t form;
    uint8_t offset;
    uint8_t aux;
};
struct oc_record {
    uint16_t size;
    uint8_t n;
    struct oc_field fields[9];
};

#define OC_F(form, type, field, aux) {form, (uint8_t)offsetof(struct type, field), aux}

/* Every column field of the records that the remap knows. The ends of a create item and the target of a write item
 * read the row that the operator builds. The input part of that row is at the same positions, so they take the
 * output map. */
static const struct oc_record oc_records[OCR_KINDS] = {
    [OCR_FILTER] = {sizeof(struct plan_filter), 1, {OC_F(OC_IN_EXPR, plan_filter, predicate, 0)}},
    [OCR_PROJECT] = {sizeof(struct plan_project), 1, {OC_F(OC_IN_EXPRS, plan_project, items, 0)}},
    [OCR_UNWIND] = {sizeof(struct plan_unwind),
                    2,
                    {OC_F(OC_IN_EXPR, plan_unwind, list, 0), OC_F(OC_OUT, plan_unwind, out_col, 0)}},
    [OCR_SORT] = {sizeof(struct plan_sort), 1, {OC_F(OC_RECORDS, plan_sort, keys, OCR_SORT_KEY)}},
    [OCR_SORT_KEY] = {sizeof(struct plan_sort_key), 1, {OC_F(OC_IN_EXPR, plan_sort_key, expr, 0)}},
    [OCR_DISTINCT] = {sizeof(struct plan_distinct), 1, {OC_F(OC_IN_EXPRS, plan_distinct, keys, 0)}},
    [OCR_AGGREGATE] = {sizeof(struct plan_aggregate),
                       2,
                       {OC_F(OC_IN_EXPRS, plan_aggregate, keys, 0),
                        OC_F(OC_RECORDS, plan_aggregate, functions, OCR_AGG_ITEM)}},
    [OCR_AGG_ITEM] = {sizeof(struct plan_agg_item), 1, {OC_F(OC_IN_EXPRS, plan_agg_item, args, 0)}},
    [OCR_SCAN] = {sizeof(struct plan_scan),
                  2,
                  {OC_F(OC_OUT, plan_scan, out_col, 0), OC_F(OC_OUT_EXPR, plan_scan, predicate, 0)}},
    [OCR_SEEK] = {sizeof(struct plan_seek),
                  2,
                  {OC_F(OC_IN_EXPRS, plan_seek, keys, 0), OC_F(OC_OUT, plan_seek, out_col, 0)}},
    [OCR_EXPAND] = {sizeof(struct plan_expand),
                    4,
                    {OC_F(OC_IN, plan_expand, from_col, 0),
                     OC_F(OC_TO, plan_expand, to_col, (uint8_t)offsetof(struct plan_expand, flags)),
                     OC_F(OC_OUT, plan_expand, rel_col, 0), OC_F(OC_OUT_EXPR, plan_expand, where, 0)}},
    [OCR_MULTIWAY] = {sizeof(struct plan_multiway_expand),
                      2,
                      {OC_F(OC_OUT, plan_multiway_expand, to_col, 0),
                       OC_F(OC_RECORDS, plan_multiway_expand, ranges, OCR_EXPAND)}},
    [OCR_PATH] = {sizeof(struct plan_path_search),
                  8,
                  {OC_F(OC_IN, plan_path_search, from_col, 0),
                   OC_F(OC_TO, plan_path_search, to_col, (uint8_t)offsetof(struct plan_path_search, flags)),
                   OC_F(OC_OUT, plan_path_search, path_col, 0), OC_F(OC_BINDINGS, plan_path_search, bindings, 0),
                   OC_F(OC_IN_INTS, plan_path_search, bound_rels, 0),
                   OC_F(OC_RECORDS, plan_path_search, transitions, OCR_MOVE),
                   OC_F(OC_OUT_EXPR, plan_path_search, predicate, 0),
                   OC_F(OC_IN_EXPR, plan_path_search, graph_expr, 0)}},
    [OCR_MOVE] = {sizeof(struct plan_path_transition), 1, {OC_F(OC_MOVE_EXPR, plan_path_transition, row_predicate, 0)}},
    [OCR_UNIQUE_RELS] = {sizeof(struct plan_unique_rels), 1, {OC_F(OC_IN_INTS, plan_unique_rels, columns, 0)}},
    [OCR_CALL] = {sizeof(struct plan_procedure_call),
                  2,
                  {OC_F(OC_IN_EXPRS, plan_procedure_call, args, 0), OC_F(OC_OUT_INTS, plan_procedure_call, yields, 0)}},
    [OCR_CREATE] = {sizeof(struct plan_writes), 1, {OC_F(OC_RECORDS, plan_writes, items, OCR_CREATE_ITEM)}},
    [OCR_CREATE_ITEM] = {sizeof(struct plan_create_item),
                         4,
                         {OC_F(OC_OUT, plan_create_item, out_col, 0), OC_F(OC_OUT, plan_create_item, from_col, 0),
                          OC_F(OC_OUT, plan_create_item, to_col, 0),
                          OC_F(OC_IN_EXPR, plan_create_item, properties, 0)}},
    [OCR_WRITES] = {sizeof(struct plan_writes), 1, {OC_F(OC_RECORDS, plan_writes, items, OCR_WRITE_ITEM)}},
    [OCR_WRITE_ITEM] = {sizeof(struct plan_write_item),
                        3,
                        {OC_F(OC_OUT, plan_write_item, target_col, 0), OC_F(OC_IN_EXPR, plan_write_item, value, 0),
                         OC_F(OC_IN_EXPR, plan_write_item, key_expr, 0)}},
    [OCR_DELETE] = {sizeof(struct plan_delete), 1, {OC_F(OC_IN_EXPRS, plan_delete, targets, 0)}},
    [OCR_RESULT] = {sizeof(struct plan_result),
                    2,
                    {OC_F(OC_IN_INTS, plan_result, columns, 0), OC_F(OC_IN_INTS, plan_result, bulk, 0)}},
    [OCR_TREE] = {sizeof(struct plan_construct_tree),
                  1,
                  {OC_F(OC_RECORDS, plan_construct_tree, fields, OCR_TREE_FIELD)}},
    [OCR_TREE_FIELD] = {sizeof(struct plan_tree_field),
                        4,
                        {OC_F(OC_IN_EXPR, plan_tree_field, value, 0),
                         OC_F(OC_RECORDS, plan_tree_field, children, OCR_TREE_FIELD),
                         OC_F(OC_IN_EXPR, plan_tree_field, condition, 0),
                         OC_F(OC_IN_INTS, plan_tree_field, item_key, 0)}},
};

/* The record kind of a node's parameters; false for an operator that the remap does not know. */
static bool oc_kind(uint16_t oper, uint8_t *kind)
{
    switch (oper) {
    case PLAN_OP_ARGUMENT:
    case PLAN_OP_LIMIT:
    case PLAN_OP_EAGER:
    case PLAN_OP_ANALYZE: *kind = OCR_NONE; return true;
    case PLAN_OP_FILTER: *kind = OCR_FILTER; return true;
    case PLAN_OP_PROJECT: *kind = OCR_PROJECT; return true;
    case PLAN_OP_UNWIND: *kind = OCR_UNWIND; return true;
    case PLAN_OP_SORT:
    case PLAN_OP_TOP_K: *kind = OCR_SORT; return true;
    case PLAN_OP_DISTINCT:
    case PLAN_OP_HASH_DISTINCT: *kind = OCR_DISTINCT; return true;
    case PLAN_OP_AGGREGATE:
    case PLAN_OP_AGG_FANOUT:
    case PLAN_OP_HASH_AGG: *kind = OCR_AGGREGATE; return true;
    case PLAN_OP_SCAN: *kind = OCR_SCAN; return true;
    case PLAN_OP_SEEK: *kind = OCR_SEEK; return true;
    case PLAN_OP_EXPAND:
    case PLAN_OP_EXPAND_INTO: *kind = OCR_EXPAND; return true;
    case PLAN_OP_MULTIWAY_EXPAND: *kind = OCR_MULTIWAY; return true;
    case PLAN_OP_PATH_SEARCH: *kind = OCR_PATH; return true;
    case PLAN_OP_UNIQUE_RELS: *kind = OCR_UNIQUE_RELS; return true;
    case PLAN_OP_PROCEDURE_CALL:
    case PLAN_OP_ALGORITHM: *kind = OCR_CALL; return true;
    case PLAN_OP_CREATE: *kind = OCR_CREATE; return true;
    case PLAN_OP_SET_PROPERTY:
    case PLAN_OP_SET_LABELS:
    case PLAN_OP_REMOVE_PROPERTY:
    case PLAN_OP_REMOVE_LABELS: *kind = OCR_WRITES; return true;
    case PLAN_OP_DELETE: *kind = OCR_DELETE; return true;
    case PLAN_OP_RESULT: *kind = OCR_RESULT; return true;
    case PLAN_OP_CONSTRUCT_TREE: *kind = OCR_TREE; return true;
    default: return false;
    }
}

struct oc_maps {
    const struct opt_col_map *input;
    const struct opt_col_map *output;
    bool into; /* an ExpandInto: its target is always bound */
};

static cn_status oc_col(const struct opt_col_map *map, uint32_t *col)
{
    if (*col == PLAN_COL_NONE) return CN_OK;
    uint64_t moved = 0;
    CN_TRY(map->map(map->ctx, *col, &moved));
    *col = (uint32_t)moved;
    return CN_OK;
}

static cn_status oc_move_col(void *ctx, uint64_t col, uint64_t *out)
{
    const struct opt_col_map *base = ctx;
    *out = col;
    return col >= PLAN_PATH_COL_REL ? CN_OK : base->map(base->ctx, col, out); // a move's own element stays
}

static cn_status oc_ints(struct opt_state *state, const struct opt_col_map *map, bool one, plan_ref *list)
{
    plan_ref out = 0;
    uint64_t n = 0;
    CN_TRY(plan_list_count(state->arena, *list, &n));
    for (uint64_t at = 0; at < n; at++) {
        plan_ref entry = 0;
        CN_TRY(plan_list_get(state->arena, *list, at, &entry));
        uint32_t col = (uint32_t)entry;
        CN_TRY(oc_col(map, &col));
        CN_TRY(plan_list_append(state->arena, &out, col | (one ? entry & ~(uint64_t)UINT32_MAX : 0)));
    }
    *list = out;
    return CN_OK;
}

static cn_status oc_exprs(struct opt_state *state, const struct opt_col_map *map, plan_ref *list)
{
    plan_ref out = 0;
    uint64_t n = 0;
    CN_TRY(plan_list_count(state->arena, *list, &n));
    for (uint64_t at = 0; at < n; at++) {
        plan_ref expr = 0;
        CN_TRY(plan_list_get(state->arena, *list, at, &expr));
        if (expr != 0) CN_TRY(opt_expr_copy(state->arena, expr, map, &expr));
        CN_TRY(plan_list_append(state->arena, &out, expr));
    }
    *list = out;
    return CN_OK;
}

/* Copies the records of a list nested in a record. The lists of a nested record go to the next level down. */
typedef cn_status oc_level(struct opt_state *state, const struct oc_maps *maps, uint8_t kind, plan_ref *list);

/* A copy of the record at *ref with every column field moved, and with its record lists copied through nested. The
 * source is left as it is. */
static cn_status oc_record(struct opt_state *state, const struct oc_maps *maps, uint8_t kind, plan_ref *ref,
                           oc_level *nested)
{
    const struct oc_record *rec = &oc_records[kind];
    if (*ref == 0 || kind == OCR_NONE) return CN_OK;
    alignas(8) uint8_t bytes[256];
    static_assert(sizeof(struct plan_path_search) <= sizeof bytes);
    CN_TRY(plan_arena_read(state->arena, *ref, bytes, rec->size));
    const struct opt_col_map move = {oc_move_col, (void *)maps->input, nullptr};
    for (uint8_t at = 0; at < rec->n; at++) {
        const struct oc_field *field = &rec->fields[at];
        void *slot = bytes + field->offset;
        uint32_t col = 0;
        plan_ref value = 0;
        switch (field->form) {
        case OC_IN:
        case OC_OUT:
        case OC_TO: {
            memcpy(&col, slot, sizeof col);
            bool bound = field->form == OC_IN ||
                         (field->form == OC_TO && (maps->into || (bytes[field->aux] & PLAN_PARAM_TO_BOUND)));
            CN_TRY(oc_col(bound ? maps->input : maps->output, &col));
            memcpy(slot, &col, sizeof col);
            continue;
        }
        default: break;
        }
        memcpy(&value, slot, sizeof value);
        if (value == 0) continue;
        switch (field->form) {
        case OC_IN_EXPR: CN_TRY(opt_expr_copy(state->arena, value, maps->input, &value)); break;
        case OC_OUT_EXPR: CN_TRY(opt_expr_copy(state->arena, value, maps->output, &value)); break;
        case OC_MOVE_EXPR: CN_TRY(opt_expr_copy(state->arena, value, &move, &value)); break;
        case OC_IN_EXPRS: CN_TRY(oc_exprs(state, maps->input, &value)); break;
        case OC_IN_INTS: CN_TRY(oc_ints(state, maps->input, false, &value)); break;
        case OC_OUT_INTS: CN_TRY(oc_ints(state, maps->output, false, &value)); break;
        case OC_BINDINGS: CN_TRY(oc_ints(state, maps->output, true, &value)); break;
        default:
            CN_ASSERT(nested != nullptr);
            CN_TRY(nested(state, maps, field->aux, &value));
            break;
        }
        memcpy(slot, &value, sizeof value);
    }
    return plan_arena_new(state->arena, bytes, rec->size, ref);
}

static cn_status oc_list(struct opt_state *state, const struct oc_maps *maps, uint8_t kind, plan_ref *list,
                         oc_level *nested)
{
    plan_ref out = 0;
    uint64_t n = 0;
    CN_TRY(plan_list_count(state->arena, *list, &n));
    for (uint64_t at = 0; at < n; at++) {
        plan_ref item = 0;
        CN_TRY(plan_list_get(state->arena, *list, at, &item));
        CN_TRY(oc_record(state, maps, kind, &item, nested));
        CN_TRY(plan_list_append(state->arena, &out, item));
    }
    *list = out;
    return CN_OK;
}

/* Records nest at most two deep: the items of an Aggregate hold sort keys. */
static cn_status oc_leaves(struct opt_state *state, const struct oc_maps *maps, uint8_t kind, plan_ref *list)
{
    return oc_list(state, maps, kind, list, nullptr);
}

static cn_status oc_items(struct opt_state *state, const struct oc_maps *maps, uint8_t kind, plan_ref *list)
{
    return oc_list(state, maps, kind, list, oc_leaves);
}

/* The field lists of a ConstructTree nest as deep as its object fields, so each level copies the next one down. */
static cn_status oc_tree_level(struct opt_state *state, const struct oc_maps *maps, uint8_t kind, plan_ref *list)
{
    return oc_list(state, maps, kind, list, oc_tree_level);
}

/* The node's parameters with every input column passed through input and every output
 * column through output, as a new record; known is false for an operator the remap does not cover, params then the
 * node's own. */
static cn_status opt_cols_params(struct opt_state *state, const struct plan_node *node, const struct opt_col_map *input,
                                 const struct opt_col_map *output, plan_ref *params, bool *known)
{
    uint8_t kind = OCR_NONE;
    *params = node->params;
    *known = oc_kind(node->op, &kind);
    if (!*known) return CN_OK;
    const struct oc_maps maps = {input, output, node->op == PLAN_OP_EXPAND_INTO};
    return oc_record(state, &maps, kind, params, node->op == PLAN_OP_CONSTRUCT_TREE ? oc_tree_level : oc_items);
}

/* The writes that the remap collects for a step and applies one at a time, so that a step that runs out of frames can
 * resume. */
struct oc_commit {
    plan_ref node;
    plan_ref params;
    plan_ref columns;
};

static cn_status oc_commit_add(struct opt_state *state, plan_ref node, plan_ref params, plan_ref columns)
{
    const struct oc_commit commit = {node, params, columns};
    plan_ref ref = 0;
    CN_TRY(plan_arena_new(state->arena, &commit, sizeof commit, &ref));
    CN_TRY(plan_list_append(state->arena, &state->commit, ref));
    state->n_commit++;
    return CN_OK;
}

cn_status opt_cols_commit_step(struct opt_state *state)
{
    plan_ref ref = 0;
    struct oc_commit commit;
    CN_TRY(plan_list_get(state->arena, state->commit, state->committed, &ref));
    CN_TRY(plan_arena_read(state->arena, ref, &commit, sizeof commit));
    struct plan_node *pinned = nullptr;
    CN_TRY(plan_node_pin(state->arena, commit.node, &pinned));
    pinned->params = commit.params;
    pinned->columns = commit.columns;
    plan_node_unpin(state->arena, commit.node);
    if (++state->committed == state->n_commit) {
        state->commit = 0;
        state->n_commit = 0;
        state->committed = 0;
    }
    return CN_OK;
}

/* The outer-row id. */

static cn_status oc_after_id(void *, uint64_t col, uint64_t *out)
{
    *out = col + 1;
    return CN_OK;
}

static cn_status oc_column(struct opt_state *state, uint64_t col, plan_ref *out)
{
    return opt_expr_make(state->arena, PLAN_EXPR_COLUMN, 0, col, nullptr, 0, out);
}

/* A new list: item first, followed by the items of list. */
static cn_status oc_prepend(struct opt_state *state, plan_ref item, plan_ref list, plan_ref *out)
{
    uint64_t n = 0;
    *out = 0;
    CN_TRY(plan_list_append(state->arena, out, item));
    CN_TRY(plan_list_count(state->arena, list, &n));
    for (uint64_t at = 0; at < n; at++) {
        plan_ref entry = 0;
        CN_TRY(plan_list_get(state->arena, list, at, &entry));
        CN_TRY(plan_list_append(state->arena, out, entry));
    }
    return CN_OK;
}

/* Whether an operator inside a tagged inner sub-plan can carry the id at column 0: it must have one input (none for the
 * Argument) and a record that the remap knows. An operator that resets per outer row, a second input, an inline
 * sub-plan or a Merge leaves the sub-plan untagged, with one outer row per chunk. */
static bool oc_carries(const struct plan_node *node)
{
    uint8_t kind = 0;
    if (!oc_kind(node->op, &kind) || node->columns == 0 || node->op == PLAN_OP_RESULT) return false;
    if (node->op == PLAN_OP_LIMIT || node->op == PLAN_OP_TOP_K || node->op == PLAN_OP_ALGORITHM) return false;
    return node->op == PLAN_OP_ARGUMENT ? node->child_count == 0 : node->child_count == 1;
}

/* Puts the id as the leading key of a Sort, Distinct or Aggregate record, or as the first item of a Project that
 * rebuilds its row. A combining Sort and the Aggregate over it take the record below them, whose keys already start
 * with the id because of the AggFanout. */
static cn_status oc_lead(struct opt_state *state, const struct plan_node *node, const struct plan_node *below,
                         plan_ref below_params, plan_ref *params)
{
    plan_ref column = 0;
    switch (node->op) {
    case PLAN_OP_PROJECT: {
        struct plan_project project;
        CN_TRY(plan_arena_read(state->arena, *params, &project, sizeof project));
        if (project.keep_input) return CN_OK;
        CN_TRY(oc_column(state, 0, &column));
        CN_TRY(oc_prepend(state, column, project.items, &project.items));
        return plan_arena_new(state->arena, &project, sizeof project, params);
    }
    case PLAN_OP_SORT: {
        struct plan_sort sort;
        struct plan_sort_key key = {0};
        plan_ref key_ref = 0;
        CN_TRY(plan_arena_read(state->arena, *params, &sort, sizeof sort));
        CN_TRY(oc_column(state, 0, &key.expr));
        CN_TRY(plan_arena_new(state->arena, &key, sizeof key, &key_ref));
        CN_TRY(oc_prepend(state, key_ref, sort.keys, &sort.keys));
        if (node->flags & PLAN_NODE_SORT_COMBINE) sort.combine = below_params;
        return plan_arena_new(state->arena, &sort, sizeof sort, params);
    }
    case PLAN_OP_DISTINCT: {
        struct plan_distinct distinct;
        CN_TRY(plan_arena_read(state->arena, *params, &distinct, sizeof distinct));
        if (distinct.keys == 0) { // the whole row, spelled out once the id leads it
            uint64_t n = 0;
            CN_TRY(plan_list_count(state->arena, node->columns, &n));
            for (uint64_t col = 1; col <= n; col++) {
                CN_TRY(oc_column(state, col, &column));
                CN_TRY(plan_list_append(state->arena, &distinct.keys, column));
            }
        }
        CN_TRY(oc_column(state, 0, &column));
        CN_TRY(oc_prepend(state, column, distinct.keys, &distinct.keys));
        return plan_arena_new(state->arena, &distinct, sizeof distinct, params);
    }
    case PLAN_OP_AGGREGATE:
    case PLAN_OP_AGG_FANOUT: {
        if (node->op == PLAN_OP_AGGREGATE && below->op == PLAN_OP_SORT && (below->flags & PLAN_NODE_SORT_COMBINE)) {
            struct plan_sort sort;
            CN_TRY(plan_arena_read(state->arena, below_params, &sort, sizeof sort));
            *params = sort.combine;
            return CN_OK;
        }
        struct plan_aggregate agg;
        CN_TRY(plan_arena_read(state->arena, *params, &agg, sizeof agg));
        CN_TRY(oc_column(state, 0, &column));
        CN_TRY(oc_prepend(state, column, agg.keys, &agg.keys));
        return plan_arena_new(state->arena, &agg, sizeof agg, params);
    }
    default: return CN_OK;
    }
}

cn_status opt_outer_row_tag(struct opt_state *state, plan_ref apply)
{
    struct plan_node node, below = {0};
    CN_TRY(opt_node_read(state->arena, apply, &node));
    if (node.op != PLAN_OP_APPLY || node.child_count != 2 || (node.flags & PLAN_NODE_ONE_ROW_PER_CHUNK)) return CN_OK;
    plan_ref chain = 0, ref = 0;
    uint64_t n = 0;
    CN_TRY(plan_list_get(state->arena, node.children, 1, &ref));
    for (;;) {
        CN_TRY(opt_node_read(state->arena, ref, &node));
        if (!oc_carries(&node)) return CN_OK;
        CN_TRY(plan_list_append(state->arena, &chain, ref));
        n++;
        if (node.op == PLAN_OP_ARGUMENT) break;
        CN_TRY(plan_list_get(state->arena, node.children, 0, &ref));
    }
    // From the Argument upward: the fields of each node move past the id, its record may start with the id, and its
    // columns start with it.
    const struct opt_col_map shift = {oc_after_id, nullptr, nullptr};
    const struct plan_column column = {.type = {.tags = 1u << FMT_TAG_INTEGER}, .kind = PLAN_COL_OUTER_ROW};
    plan_ref id = 0, below_params = 0;
    CN_TRY(plan_arena_new(state->arena, &column, sizeof column, &id));
    for (uint64_t at = n; at > 0; at--) {
        plan_ref params = 0, columns = 0;
        bool known = false;
        CN_TRY(plan_list_get(state->arena, chain, at - 1, &ref));
        CN_TRY(opt_node_read(state->arena, ref, &node));
        CN_TRY(opt_cols_params(state, &node, &shift, &shift, &params, &known));
        CN_TRY(oc_lead(state, &node, &below, below_params, &params));
        CN_TRY(oc_prepend(state, id, node.columns, &columns));
        CN_TRY(oc_commit_add(state, ref, params, columns));
        below = node;
        below_params = params;
    }
    return CN_OK;
}

/* Most referenced columns first. */

enum : uint32_t { OC_CHUNK = 500 };

/* n integers in the arena, all zero, in chunks of OC_CHUNK. */
static cn_status oc_vec_new(struct opt_state *state, uint64_t n, plan_ref *vec)
{
    *vec = 0;
    for (uint64_t at = 0; at < n; at += OC_CHUNK) {
        plan_ref chunk = 0;
        CN_TRY(plan_arena_alloc(state->arena, OC_CHUNK * sizeof(uint64_t), &chunk));
        CN_TRY(plan_list_append(state->arena, vec, chunk));
    }
    return CN_OK;
}

static cn_status oc_vec_at(struct opt_state *state, plan_ref vec, uint64_t index, plan_ref *slot)
{
    CN_TRY(plan_list_get(state->arena, vec, index / OC_CHUNK, slot));
    *slot += index % OC_CHUNK * sizeof(uint64_t);
    return CN_OK;
}

static cn_status oc_vec_get(struct opt_state *state, plan_ref vec, uint64_t index, uint64_t *out)
{
    plan_ref slot = 0;
    CN_TRY(oc_vec_at(state, vec, index, &slot));
    return plan_arena_read(state->arena, slot, out, sizeof *out);
}

static cn_status oc_vec_set(struct opt_state *state, plan_ref vec, uint64_t index, uint64_t value)
{
    plan_ref slot = 0;
    CN_TRY(oc_vec_at(state, vec, index, &slot));
    return plan_arena_write(state->arena, slot, &value, sizeof value);
}

/* The columns below width that are read through vec: either counted, or moved to their new position. */
struct oc_moved {
    struct opt_state *state;
    plan_ref vec;
    uint64_t width;
    bool count;
    uint8_t pad[7];
};

static cn_status oc_moved_col(void *ctx, uint64_t col, uint64_t *out)
{
    const struct oc_moved *moved = ctx;
    *out = col;
    if (col >= moved->width) return CN_OK;
    if (!moved->count) return oc_vec_get(moved->state, moved->vec, col, out);
    uint64_t n = 0;
    CN_TRY(oc_vec_get(moved->state, moved->vec, col, &n));
    return oc_vec_set(moved->state, moved->vec, col, n + 1);
}

static cn_status oc_same(void *, uint64_t col, uint64_t *out)
{
    *out = col;
    return CN_OK;
}

/* How a node above a reordered Project takes the order. False when it cannot. stop is set when its own columns keep
 * their order (a Project that rebuilds its row, an Aggregate, the Result). Every other node has one input and passes it
 * through at the same positions. */
static cn_status oc_takes(struct opt_state *state, const struct plan_node *node, bool *takes, bool *stop)
{
    uint8_t kind = 0;
    *stop = false;
    *takes = node->child_count == 1 && oc_kind(node->op, &kind) && node->op != PLAN_OP_ARGUMENT;
    if (!*takes) return CN_OK;
    switch (node->op) {
    case PLAN_OP_PROJECT: {
        struct plan_project project;
        CN_TRY(plan_arena_read(state->arena, node->params, &project, sizeof project));
        *stop = !project.keep_input;
        return CN_OK;
    }
    case PLAN_OP_AGGREGATE:
    case PLAN_OP_AGG_FANOUT:
    case PLAN_OP_HASH_AGG:
    case PLAN_OP_RESULT: *stop = true; return CN_OK;
    case PLAN_OP_SORT:
    case PLAN_OP_TOP_K: *takes = !(node->flags & PLAN_NODE_SORT_COMBINE); return CN_OK;
    default: return CN_OK;
    }
}

/* The new list of a node's columns: the first width in order (which gives old positions), and the rest as they are. */
static cn_status oc_columns(struct opt_state *state, plan_ref columns, plan_ref order, uint64_t width, plan_ref *out)
{
    uint64_t n = 0;
    *out = 0;
    CN_TRY(plan_list_count(state->arena, columns, &n));
    for (uint64_t at = 0; at < n; at++) {
        uint64_t from = at;
        plan_ref col = 0;
        if (at < width) CN_TRY(plan_list_get(state->arena, order, at, &from));
        CN_TRY(plan_list_get(state->arena, columns, from, &col));
        CN_TRY(plan_list_append(state->arena, out, col));
    }
    return CN_OK;
}

struct oc_prefix {
    uint64_t width;
    bool read;
};

static cn_status oc_suffix(void *ctx, uint64_t col, uint64_t *out)
{
    struct oc_prefix *prefix = ctx;
    if (col < prefix->width) prefix->read = true;
    *out = col < prefix->width ? col : col - prefix->width;
    return CN_OK;
}

/* An appending Project under ORDER BY often carries its input only for expressions in the sort or the final projection.
 * Drop that prefix when neither reads it. */
static cn_status oc_sort_input(struct opt_state *state, const struct opt_rec *rec, struct plan_project project,
                               plan_ref columns, uint64_t width)
{
    if (rec->parent == UINT64_MAX) return CN_OK;
    struct opt_rec mid, top;
    struct plan_node sort, above;
    plan_ref ref = 0, child = 0;
    CN_TRY(opt_rec_get(state, rec->parent, &ref, &mid));
    CN_TRY(opt_node_read(state->arena, mid.node, &sort));
    if ((sort.op != PLAN_OP_SORT && sort.op != PLAN_OP_TOP_K) || sort.child_count != 1 ||
        sort.flags & (PLAN_NODE_SORT_COMBINE | PLAN_NODE_SORT_UNIQUE) || mid.parent == UINT64_MAX)
        return CN_OK;
    CN_TRY(plan_list_get(state->arena, sort.children, 0, &child));
    if (child != rec->node) return CN_OK;
    CN_TRY(opt_rec_get(state, mid.parent, &ref, &top));
    CN_TRY(opt_node_read(state->arena, top.node, &above));
    if (above.op != PLAN_OP_PROJECT || above.child_count != 1) return CN_OK;
    CN_TRY(plan_list_get(state->arena, above.children, 0, &child));
    struct plan_project last;
    CN_TRY(plan_arena_read(state->arena, above.params, &last, sizeof last));
    if (child != mid.node || last.keep_input) return CN_OK;
    uint64_t n = 0;
    CN_TRY(plan_list_count(state->arena, project.items, &n));
    if (!n || n >= width) return CN_OK;
    struct oc_prefix prefix = {.width = width - n};
    const struct opt_col_map map = {oc_suffix, &prefix, nullptr}, same = {oc_same, nullptr, nullptr};
    plan_ref order = 0, output = 0, suffix = 0;
    bool known = false;
    CN_TRY(opt_cols_params(state, &sort, &map, &map, &order, &known));
    if (!known || prefix.read) return CN_OK;
    CN_TRY(opt_cols_params(state, &above, &map, &same, &output, &known));
    if (!known || prefix.read) return CN_OK;
    for (uint64_t i = prefix.width; i < width; i++) {
        CN_TRY(plan_list_get(state->arena, columns, i, &ref));
        CN_TRY(plan_list_append(state->arena, &suffix, ref));
    }
    project.keep_input = 0;
    CN_TRY(plan_arena_new(state->arena, &project, sizeof project, &ref));
    CN_TRY(oc_commit_add(state, rec->node, ref, suffix));
    CN_TRY(oc_commit_add(state, mid.node, order, suffix));
    return oc_commit_add(state, top.node, output, above.columns);
}

/* Applies to a wide Project, when its row or a row above it passes the physical columns. It puts first, in order, the
 * columns that the operators above it read most, and they read them at their new positions. Those operators run up to
 * the first one that rebuilds its row. An outer-row id stays first. */
cn_status opt_cols_order(struct opt_state *state, uint64_t index)
{
    plan_ref ref = 0, node_ref = 0;
    struct opt_rec rec;
    struct plan_node node;
    struct plan_project project;
    CN_TRY(opt_rec_get(state, index, &ref, &rec));
    CN_TRY(opt_node_read(state->arena, rec.node, &node));
    if (node.op != PLAN_OP_PROJECT || node.child_count != 1 || node.columns == 0) return CN_OK;
    CN_TRY(plan_arena_read(state->arena, node.params, &project, sizeof project));
    uint64_t width = 0, widest = 0, n = 0;
    CN_TRY(plan_list_count(state->arena, node.columns, &width));
    if (project.keep_input) return oc_sort_input(state, &rec, project, node.columns, width);
    if (width < 2) return CN_OK;
    plan_ref chain = 0, project_ref = rec.node;
    node_ref = rec.node;
    for (bool stop = false; !stop;) {
        plan_ref child = 0, parent_ref = 0;
        struct opt_rec parent;
        struct plan_node above;
        bool takes = false;
        uint64_t cols = 0;
        if (rec.parent == UINT64_MAX) return CN_OK;
        CN_TRY(opt_rec_get(state, rec.parent, &parent_ref, &parent));
        CN_TRY(opt_node_read(state->arena, parent.node, &above));
        CN_TRY(plan_list_get(state->arena, above.children, 0, &child));
        CN_TRY(oc_takes(state, &above, &takes, &stop));
        if (child != node_ref || !takes || above.columns == 0) return CN_OK;
        CN_TRY(plan_list_count(state->arena, above.columns, &cols));
        widest = cols > widest ? cols : widest;
        CN_TRY(plan_list_append(state->arena, &chain, parent.node));
        n++;
        node_ref = parent.node;
        rec = parent;
    }
    if (width > widest) widest = width;
    if (widest <= EXEC_COLS_MAX) return CN_OK; // every column physical
    // The references to each column from every operator above, up to the one that rebuilds its row.
    plan_ref counts = 0, order = 0, perm = 0, scratch = 0;
    CN_TRY(oc_vec_new(state, width, &counts));
    struct oc_moved moved = {state, counts, width, true, {0}};
    const struct opt_col_map counted = {oc_moved_col, &moved, nullptr}, same = {oc_same, nullptr, nullptr};
    for (uint64_t at = 0; at < n; at++) {
        struct plan_node above;
        bool known = false, takes = false, stop = false;
        CN_TRY(plan_list_get(state->arena, chain, at, &ref));
        CN_TRY(opt_node_read(state->arena, ref, &above));
        CN_TRY(oc_takes(state, &above, &takes, &stop));
        CN_TRY(opt_cols_params(state, &above, &counted, stop ? &same : &counted, &scratch, &known));
    }
    // By count, highest first, with ties in column order. An outer-row id keeps column 0.
    plan_ref first_ref = 0;
    struct plan_column first;
    CN_TRY(plan_list_get(state->arena, node.columns, 0, &first_ref));
    CN_TRY(plan_arena_read(state->arena, first_ref, &first, sizeof first));
    uint64_t start = first.kind == PLAN_COL_OUTER_ROW ? 1 : 0, placed = start, below = UINT64_MAX;
    if (start == 1) CN_TRY(plan_list_append(state->arena, &order, 0));
    while (placed < width) {
        uint64_t top = 0;
        bool found = false;
        for (uint64_t col = start; col < width; col++) {
            uint64_t count = 0;
            CN_TRY(oc_vec_get(state, counts, col, &count));
            if (count < below && (!found || count > top)) {
                top = count;
                found = true;
            }
        }
        for (uint64_t col = start; col < width; col++) {
            uint64_t count = 0;
            CN_TRY(oc_vec_get(state, counts, col, &count));
            if (count != top) continue;
            CN_TRY(plan_list_append(state->arena, &order, col));
            placed++;
        }
        below = top;
    }
    bool same_order = true;
    CN_TRY(oc_vec_new(state, width, &perm));
    for (uint64_t at = 0; at < width; at++) {
        uint64_t from = 0;
        CN_TRY(plan_list_get(state->arena, order, at, &from));
        CN_TRY(oc_vec_set(state, perm, from, at));
        same_order = same_order && from == at;
    }
    if (same_order) return CN_OK;
    // The items and columns of the Project in the new order, then every operator above, which reads them there.
    plan_ref items = 0, columns = 0;
    for (uint64_t at = 0; at < width; at++) {
        uint64_t from = 0;
        plan_ref item = 0;
        CN_TRY(plan_list_get(state->arena, order, at, &from));
        CN_TRY(plan_list_get(state->arena, project.items, from, &item));
        CN_TRY(plan_list_append(state->arena, &items, item));
    }
    project.items = items;
    CN_TRY(plan_arena_new(state->arena, &project, sizeof project, &scratch));
    CN_TRY(oc_columns(state, node.columns, order, width, &columns));
    CN_TRY(oc_commit_add(state, project_ref, scratch, columns));
    moved = (struct oc_moved){state, perm, width, false, {0}};
    const struct opt_col_map to_new = {oc_moved_col, &moved, nullptr};
    for (uint64_t at = 0; at < n; at++) {
        struct plan_node above;
        bool known = false, takes = false, stop = false;
        CN_TRY(plan_list_get(state->arena, chain, at, &ref));
        CN_TRY(opt_node_read(state->arena, ref, &above));
        CN_TRY(oc_takes(state, &above, &takes, &stop));
        CN_TRY(opt_cols_params(state, &above, &to_new, stop ? &same : &to_new, &scratch, &known));
        columns = above.columns;
        if (!stop) CN_TRY(oc_columns(state, above.columns, order, width, &columns));
        CN_TRY(oc_commit_add(state, ref, scratch, columns));
    }
    return CN_OK;
}

/* Properties a Scan reads beside its elements. */

struct oc_props {
    struct opt_state *state;
    uint64_t element; /* the Scan's element column */
    uint64_t width;   /* the Scan's columns before the property columns */
    plan_ref keys;    /* list of property key ids */
    uint32_t n;
    bool collect; /* the first walk notes the keys; the second turns their reads into columns */
    uint16_t unused;
};

/* The key that a PROP of the Scan's element reads. False for another subject, and for a name that the database does not
 * hold yet, which keeps its read at run time. */
static cn_status oc_prop_key(const struct oc_props *props, const struct plan_expr *prop, bool *element, uint64_t *key)
{
    struct plan_arena *arena = props->state->arena;
    struct plan_expr subject;
    plan_ref child = 0;
    *element = false;
    if (prop->child_count != 1) return CN_OK;
    CN_TRY(plan_list_get(arena, prop->children, 0, &child));
    CN_TRY(plan_arena_read(arena, child, &subject, sizeof subject));
    if (subject.kind != PLAN_EXPR_COLUMN || subject.arg != props->element) return CN_OK;
    *key = prop->arg;
    if (*key == PLAN_ID_ANY && prop->aux != 0)
        CN_TRY(opt_name_resolves(arena, props->state->txn, prop->aux, element, key));
    // A name stored as a large value resolves with no id, so its read also stays at run time.
    *element = *key != PLAN_ID_ANY;
    return CN_OK;
}

static cn_status oc_prop(void *ctx, const struct plan_expr *prop, bool *hit, uint64_t *col)
{
    struct oc_props *props = ctx;
    bool element = false;
    uint64_t key = 0;
    uint32_t at = 0;
    *hit = false;
    CN_TRY(oc_prop_key(props, prop, &element, &key));
    if (!element) return CN_OK;
    for (plan_ref got = 0; at < props->n; at++) {
        CN_TRY(plan_list_get(props->state->arena, props->keys, at, &got));
        if (got == key) break;
    }
    if (props->collect) {
        if (at == props->n && props->width + props->n < 1 + EXEC_SCAN_PROPS_MAX) {
            CN_TRY(plan_list_append(props->state->arena, &props->keys, key));
            props->n++;
        }
        return CN_OK;
    }
    *hit = at < props->n;
    if (*hit) {
        *col = props->width + at;
        if (at + 1 < props->unused) props->unused = (uint16_t)(at + 1);
    }
    return CN_OK;
}

static cn_status oc_prop_col(void *ctx, uint64_t col, uint64_t *out)
{
    struct oc_props *props = ctx;
    if (col == props->element) props->unused = 0;
    *out = col < props->width ? col : col + props->n;
    return CN_OK;
}

/* How an operator above the Scan takes its columns. through: it passes its input through at the same positions and
 * reads only its own row (a write, an Eager or a second input ends the chain). stop: it rebuilds its row. */
static cn_status oc_prop_reader(struct opt_state *state, const struct plan_node *node, bool *through, bool *stop)
{
    *through = node->child_count == 1 && !opt_writes(node);
    *stop = false;
    switch (node->op) {
    case PLAN_OP_EXPAND: {
        struct plan_expand expand;
        CN_TRY(plan_arena_read(state->arena, node->params, &expand, sizeof expand));
        *through = *through && (expand.flags & PLAN_PARAM_OPTIONAL) && expand.unique == 0;
        return CN_OK;
    }
    case PLAN_OP_FILTER:
    case PLAN_OP_LIMIT: return CN_OK;
    case PLAN_OP_SORT:
    case PLAN_OP_TOP_K: *through = *through && !(node->flags & PLAN_NODE_SORT_COMBINE); return CN_OK;
    case PLAN_OP_PROJECT: {
        struct plan_project project;
        CN_TRY(plan_arena_read(state->arena, node->params, &project, sizeof project));
        *stop = !project.keep_input;
        return CN_OK;
    }
    case PLAN_OP_AGGREGATE:
    case PLAN_OP_AGG_FANOUT:
    case PLAN_OP_HASH_AGG:
    case PLAN_OP_RESULT: *stop = true; return CN_OK;
    default: *through = false; return CN_OK;
    }
}

/* The node's columns, with n property columns inserted at width. */
static cn_status oc_prop_columns(struct opt_state *state, plan_ref columns, uint64_t width, plan_ref added, uint32_t n,
                                 plan_ref *out)
{
    uint64_t count = 0;
    *out = 0;
    CN_TRY(plan_list_count(state->arena, columns, &count));
    for (uint64_t at = 0; at <= count; at++) {
        plan_ref col = 0;
        for (uint32_t i = 0; at == width && i < n; i++) CN_TRY(plan_list_append(state->arena, out, added));
        if (at == count) break;
        CN_TRY(plan_list_get(state->arena, columns, at, &col));
        CN_TRY(plan_list_append(state->arena, out, col));
    }
    return CN_OK;
}

/* The Scan's own record: its keys, their read effects, a slab that lists the cursors, and two slabs per cursor (its
 * state and block, and those of the store iterator). */
static cn_status oc_scan_take(struct opt_state *state, plan_ref scan, const struct plan_node *node,
                              const struct oc_props *props, const plan_ref *params_ref)
{
    struct plan_scan params;
    struct plan_physical physical;
    CN_TRY(plan_arena_read(state->arena, *params_ref, &params, sizeof params));
    params.props = props->keys;
    for (uint32_t i = 0; i < props->n; i++) {
        plan_ref key = 0;
        CN_TRY(plan_list_get(state->arena, props->keys, i, &key));
        CN_TRY(plan_effect_add(state->arena, scan, false, PLAN_EFFECT_PROP_KEY, key));
    }
    CN_TRY(plan_arena_write(state->arena, *params_ref, &params, sizeof params));
    CN_TRY(plan_arena_read(state->arena, node->physical, &physical, sizeof physical));
    uint32_t base = physical.min_slabs != 0 ? physical.min_slabs : exec_op_decl_get(PLAN_OP_SCAN)->min_slabs;
    physical.min_slabs = (uint16_t)(base + 1 + 2 * props->n);
    return plan_arena_write(state->arena, node->physical, &physical, sizeof physical);
}

/* Bounds from conjuncts of Filter's predicate that compare property column with a constant, a parameter, or a call that
 * no row changes. */
static cn_status oc_prop_bounds(struct opt_state *state, plan_ref predicate, const struct oc_props *props,
                                plan_ref *bounds, uint16_t *early)
{
    plan_ref items = 0;
    uint64_t n = 0, matched = 0;
    CN_TRY(opt_conjuncts(state, predicate, &items));
    CN_TRY(plan_list_count(state->arena, items, &n));
    for (uint64_t i = 0; i < n; i++) {
        struct plan_expr cmp, side[2];
        plan_ref ref = 0, sides[2] = {0};
        CN_TRY(plan_list_get(state->arena, items, i, &ref));
        CN_TRY(plan_arena_read(state->arena, ref, &cmp, sizeof cmp));
        const bool prefix = opt_starts_with(state, &cmp);
        if (!prefix && (cmp.kind != PLAN_EXPR_COMPARE || cmp.child_count != 2 || cmp.op == PLAN_CMP_NE)) continue;
        for (uint32_t k = 0; k < 2; k++) {
            CN_TRY(plan_list_get(state->arena, cmp.children, k, &sides[k]));
            CN_TRY(plan_arena_read(state->arena, sides[k], &side[k], sizeof side[k]));
        }
        const bool flip = side[0].kind != PLAN_EXPR_COLUMN;
        const struct plan_expr *col = &side[flip], *value = &side[!flip];
        bool fixed = value->kind == PLAN_EXPR_CONST || value->kind == PLAN_EXPR_PARAM;
        if (col->kind != PLAN_EXPR_COLUMN || col->arg < props->width || col->arg >= props->width + props->n) continue;
        if (value->kind == PLAN_EXPR_CALL && state->funcs != nullptr)
            CN_TRY(exec_call_fixed(state->arena, state->funcs, value, &fixed));
        if (!fixed) continue;
        // x > v read from the right is v < x.
        static const uint8_t flipped[] = {[PLAN_CMP_EQ] = PLAN_CMP_EQ,
                                          [PLAN_CMP_LT] = PLAN_CMP_GT,
                                          [PLAN_CMP_LE] = PLAN_CMP_GE,
                                          [PLAN_CMP_GT] = PLAN_CMP_LT,
                                          [PLAN_CMP_GE] = PLAN_CMP_LE};
        if (prefix && flip) continue;
        if (prefix) cmp.op = 0;
        if (cmp.op > PLAN_CMP_GE) continue;
        const struct plan_scan_bound bound = {
            .prop = (uint32_t)(col->arg - props->width), .op = flip ? flipped[cmp.op] : cmp.op, .value = sides[!flip]};
        plan_ref object = 0;
        CN_TRY(plan_arena_new(state->arena, &bound, sizeof bound, &object));
        CN_TRY(plan_list_append(state->arena, bounds, object));
        matched++;
    }
    if (early && matched == n && n <= UINT16_MAX) *early = (uint16_t)n;
    return CN_OK;
}

cn_status opt_scan_props(struct opt_state *state, uint64_t index)
{
    plan_ref scan_ref = 0;
    struct opt_rec rec;
    struct plan_node node;
    struct plan_scan params;
    CN_TRY(opt_rec_get(state, index, &scan_ref, &rec));
    scan_ref = rec.node;
    CN_TRY(opt_node_read(state->arena, scan_ref, &node));
    if (node.op != PLAN_OP_SCAN || node.child_count != 0 || node.columns == 0 || node.physical == 0) return CN_OK;
    CN_TRY(plan_arena_read(state->arena, node.params, &params, sizeof params));
    uint64_t width = 0;
    CN_TRY(plan_list_count(state->arena, node.columns, &width));
    if (params.element != PLAN_ELEMENT_NODE || params.props != 0 || params.out_col + 1 != width) return CN_OK;
    // The chain from the Scan up to the first operator that rebuilds its row; without one the Scan keeps its row.
    plan_ref chain = 0, below = scan_ref;
    bool eager = false;
    uint64_t n = 1;
    CN_TRY(plan_list_append(state->arena, &chain, scan_ref));
    for (bool stop = false; !stop; n++) {
        plan_ref parent_ref = 0, child = 0;
        struct opt_rec parent;
        struct plan_node above;
        bool through = false;
        if (rec.parent == UINT64_MAX) return CN_OK;
        CN_TRY(opt_rec_get(state, rec.parent, &parent_ref, &parent));
        CN_TRY(opt_node_read(state->arena, parent.node, &above));
        CN_TRY(oc_prop_reader(state, &above, &through, &stop));
        // The Eager boundary can carry the predicate's extra columns up to a single DETACH.
        if (n == 1 && width == 1 && params.predicate && above.op == PLAN_OP_EAGER) {
            through = eager = true;
        } else if (eager && above.op != PLAN_OP_DELETE)
            return CN_OK;
        if ((n == 1 || eager) && width == 1 && params.predicate && above.op == PLAN_OP_DELETE) {
            struct plan_delete del;
            uint64_t targets;
            CN_TRY(plan_arena_read(state->arena, above.params, &del, sizeof del));
            CN_TRY(plan_list_count(state->arena, del.targets, &targets));
            if (del.detach && targets == 1) {
                plan_ref ref;
                struct plan_expr target;
                CN_TRY(plan_list_get(state->arena, del.targets, 0, &ref));
                CN_TRY(plan_arena_read(state->arena, ref, &target, sizeof target));
                through = stop = target.kind == PLAN_EXPR_COLUMN && target.arg == 0;
            }
        }
        if (!through || above.columns == 0) return CN_OK;
        CN_TRY(plan_list_get(state->arena, above.children, 0, &child));
        if (child != below) return CN_OK;
        CN_TRY(plan_list_append(state->arena, &chain, parent.node));
        below = parent.node;
        rec = parent;
    }
    struct oc_props props = {.state = state, .element = params.out_col, .width = width, .collect = true};
    const struct opt_col_map moved = {oc_prop_col, &props, oc_prop}, same = {oc_same, nullptr, nullptr};
    plan_ref scan_params = 0, bounds = 0;
    bool filters = true;
    uint64_t filtered = 0;
    for (uint32_t pass = 0; pass < 2; pass++) {
        for (uint64_t at = 0; at < n; at++) {
            plan_ref ref = 0, params_ref = 0, columns = 0;
            bool known = false;
            CN_TRY(plan_list_get(state->arena, chain, at, &ref));
            CN_TRY(opt_node_read(state->arena, ref, &node));
            bool last = at + 1 == n;
            CN_TRY(opt_cols_params(state, &node, &moved, last ? &same : &moved, &params_ref, &known));
            if (pass == 0) continue;
            columns = node.columns;
            if (!last) {
                plan_ref first = 0, added = 0;
                struct plan_column element;
                CN_TRY(plan_list_get(state->arena, node.columns, params.out_col, &first));
                CN_TRY(plan_arena_read(state->arena, first, &element, sizeof element));
                const struct plan_column column = {.type = {.tags = PLAN_TYPE_ANY_TAGS, .flags = PLAN_TYPE_NULLABLE},
                                                   .group = element.group,
                                                   .kind = PLAN_COL_VALUE};
                CN_TRY(plan_arena_new(state->arena, &column, sizeof column, &added));
                CN_TRY(oc_prop_columns(state, node.columns, width, added, props.n, &columns));
            }
            if (at == 0) {
                struct plan_scan taken;
                CN_TRY(oc_scan_take(state, ref, &node, &props, &params_ref));
                CN_TRY(plan_arena_read(state->arena, params_ref, &taken, sizeof taken));
                if (taken.predicate != 0) {
                    CN_TRY(oc_prop_bounds(state, taken.predicate, &props, &bounds, &taken.early_bounds));
                    CN_TRY(plan_arena_write(state->arena, params_ref, &taken, sizeof taken));
                }
                scan_params = params_ref;
                props.unused = (uint16_t)(1 + props.n);
            }
            // The Scan's own predicate and the Filters above it: nothing between reads reads a value of a leaf that's
            // passed over, and all rows for which such a value is read are dropped there. The value reads null, so AND
            // goes on past the test: no other term may fail.
            filters = filters && at == 1 + filtered && node.op == PLAN_OP_FILTER;
            if (filters) {
                struct plan_filter filter;
                plan_ref cols = 0;
                uint8_t flags = 0;
                CN_TRY(plan_arena_read(state->arena, params_ref, &filter, sizeof filter));
                CN_TRY(opt_cond_scan(state, filter.predicate, &cols, &flags));
                if (!(flags & OPT_EXPR_MAY_FAIL))
                    CN_TRY(oc_prop_bounds(state, filter.predicate, &props, &bounds, nullptr));
                filtered++;
            }
            CN_TRY(oc_commit_add(state, ref, params_ref, columns));
        }
        if (pass == 1) {
            struct plan_scan taken;
            CN_TRY(plan_arena_read(state->arena, scan_params, &taken, sizeof taken));
            taken.prop_bounds = bounds;
            if (n == 2 && (node.op == PLAN_OP_AGGREGATE || node.op == PLAN_OP_HASH_AGG ||
                           node.op == PLAN_OP_AGG_FANOUT || node.op == PLAN_OP_PROJECT))
                taken.unused = props.unused;
            CN_TRY(plan_arena_write(state->arena, scan_params, &taken, sizeof taken));
        }
        if (props.n == 0) return CN_OK;
        props.collect = false;
    }
    return CN_OK;
}
