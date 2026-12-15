/* The working copy of the logical plan and the logical-to-logical rewrites over it, in the table order of
 * 14-optimizer.md, each over the whole plan per pass. A rewrite changes nodes in place: the parent's child list keeps
 * naming the same node, and new parameter records replace shared ones. */
#include "opt_internal.h"

#include <math.h>
#include <string.h>

/* The catalog's value indexes of one property, read once per compile. A Seek names its index by catalog id, so a
 * uniqueness constraint's own KS_KEY entries are not offered. Full-text and vector indexes are kept apart, one entry
 * per property: the writes that change them name them for exec. */
static cn_status opt_maintained_add(struct opt_state *state, const struct cat_index *decl)
{
    for (uint32_t slot = 0; slot < decl->n_props; slot++) {
        struct opt_index index = {
            .id = decl->id, .label = decl->label, .prop = decl->props[slot], .element = decl->element};
        plan_ref ref = 0;
        CN_TRY(opt_new(state->arena, &index, sizeof index, &ref));
        CN_TRY(plan_list_append(state->arena, &state->maintained, ref));
    }
    return CN_OK;
}

cn_status opt_catalog_step(struct opt_state *state, uint32_t *budget, bool *done)
{
    *done = false;
    while (*budget > 0) {
        struct cat_entry entry;
        cn_status status = store_constraints_next(state->txn, &state->cat, &entry);
        if (status == CN_EOF) {
            *done = true;
            return CN_OK;
        }
        CN_TRY(status);
        (*budget)--;
        struct opt_index index;
        if (entry.kind == CAT_INDEX || entry.kind == CAT_FT_INDEX || entry.kind == CAT_VEC_INDEX) {
            struct cat_index decl;
            CN_TRY(store_cat_index_decode(&entry, &decl));
            if (decl.index_kind != CAT_INDEX_VALUE) {
                CN_TRY(opt_maintained_add(state, &decl));
                continue;
            }
            if (decl.n_props != 1 || decl.key_index == 0) continue;
            index =
                (struct opt_index){.id = decl.id, .label = decl.label, .prop = decl.props[0], .element = decl.element};
        } else if (entry.kind == CAT_CONSTRAINT) {
            // A uniqueness or key constraint keeps KS_KEY entries too; a Seek names the constraint's id.
            struct cat_constraint decl;
            CN_TRY(store_cat_constraint_decode(&entry, &decl));
            bool keyed = decl.kind == CAT_CONSTRAINT_UNIQUE || decl.kind == CAT_CONSTRAINT_NODE_KEY;
            if (!keyed || decl.n_props != 1 || decl.key_index == 0) continue;
            index =
                (struct opt_index){.id = decl.id, .label = decl.label, .prop = decl.props[0], .element = decl.element};
        } else {
            continue;
        }
        plan_ref ref = 0;
        CN_TRY(opt_new(state->arena, &index, sizeof index, &ref));
        CN_TRY(plan_list_append(state->arena, &state->indexes, ref));
    }
    return CN_OK;
}

/* A node with src's fields and both effect sets, no children and no physical record. */
static cn_status opt_twin(struct opt_state *state, const struct plan_node *src, plan_ref *out)
{
    struct plan_node twin = *src;
    twin.children = 0;
    twin.child_count = 0;
    twin.physical = 0;
    twin.reads = (struct plan_effects){0};
    twin.writes = (struct plan_effects){0};
    CN_TRY(opt_new(state->arena, &twin, sizeof twin, out));
    return opt_effects_copy(state->arena, src, *out);
}

/* Whether a write of written can change what a full-text or vector index holds for one of its properties. */
static bool opt_maintains(const struct plan_effect *written, const struct opt_index *index)
{
    bool wild = written->id == PLAN_ID_ANY;
    switch (written->kind) {
    case PLAN_EFFECT_PROP_KEY: return wild || written->id == index->prop;
    case PLAN_EFFECT_LABEL: return index->element == CAT_ELEM_NODE && (wild || written->id == index->label);
    case PLAN_EFFECT_NODE_EXISTENCE: return index->element == CAT_ELEM_NODE;
    case PLAN_EFFECT_REL_EXISTENCE: return index->element == CAT_ELEM_REL;
    case PLAN_EFFECT_ANY: return true;
    default: return false;
    }
}

/* lang declares a property write as (PROP_KEY, k); a Seek reads (INDEX, id), so the write also names every index on k
 * for the Eager pass to see the two meet. exec registers the full-text and vector indexes a write names, so each one
 * the write can change is named by its id, once: (INDEX, ANY) names none to register. */
static cn_status opt_index_writes(struct opt_state *state, const struct plan_node *node, plan_ref copy)
{
    uint64_t n = 0, n_indexes = 0, n_maintained = 0, named = PLAN_ID_ANY;
    CN_TRY(plan_effect_count(state->arena, &node->writes, &n));
    CN_TRY(plan_list_count(state->arena, state->indexes, &n_indexes));
    CN_TRY(plan_list_count(state->arena, state->maintained, &n_maintained));
    for (uint64_t at_write = 0; at_write < n; at_write++) {
        struct plan_effect written;
        CN_TRY(plan_effect_at(state->arena, &node->writes, at_write, &written));
        if (written.kind != PLAN_EFFECT_PROP_KEY) continue;
        if (written.id == PLAN_ID_ANY) {
            CN_TRY(plan_effect_add(state->arena, copy, true, PLAN_EFFECT_INDEX, PLAN_ID_ANY));
            continue;
        }
        for (uint64_t slot = 0; slot < n_indexes; slot++) {
            plan_ref ref = 0;
            struct opt_index covering;
            CN_TRY(plan_list_get(state->arena, state->indexes, slot, &ref));
            CN_TRY(opt_read(state->arena, ref, &covering, sizeof covering));
            if (covering.prop == written.id)
                CN_TRY(plan_effect_add(state->arena, copy, true, PLAN_EFFECT_INDEX, covering.id));
        }
    }
    for (uint64_t slot = 0; slot < n_maintained; slot++) {
        plan_ref ref = 0;
        struct opt_index index;
        bool changes = false;
        CN_TRY(plan_list_get(state->arena, state->maintained, slot, &ref));
        CN_TRY(opt_read(state->arena, ref, &index, sizeof index));
        if (index.id == named) continue; /* an index's properties are listed together */
        for (uint64_t at_write = 0; at_write < n && !changes; at_write++) {
            struct plan_effect written;
            CN_TRY(plan_effect_at(state->arena, &node->writes, at_write, &written));
            changes = opt_maintains(&written, &index);
        }
        if (!changes) continue;
        CN_TRY(plan_effect_add(state->arena, copy, true, PLAN_EFFECT_INDEX, index.id));
        named = index.id;
    }
    return CN_OK;
}

/* The operator kind over child, with params and columns. */
static cn_status opt_over(struct opt_state *state, uint16_t kind, uint8_t flags, plan_ref params, plan_ref columns,
                          plan_ref *child)
{
    plan_ref made = 0;
    struct plan_node *pinned = nullptr;
    CN_TRY(plan_node_new(state->arena, kind, &made));
    CN_TRY(plan_node_pin(state->arena, made, &pinned));
    pinned->params = params;
    pinned->columns = columns;
    pinned->flags = flags;
    plan_node_unpin(state->arena, made);
    CN_TRY(plan_node_child_add(state->arena, made, *child));
    *child = made;
    return CN_OK;
}

/* Whether no two input rows of the Aggregate share a group: a key is the column that an Unwind of range() adds over
 * an Argument without columns, one row at the top or one per outer row in an Apply, whose id leads the keys there. */
static cn_status opt_groups_single(struct opt_state *state, plan_ref keys, plan_ref input, bool *single)
{
    struct plan_node unwind, below;
    struct plan_unwind params;
    struct plan_expr list;
    plan_ref below_ref = 0;
    uint64_t n_keys = 0, below_cols = 0;
    *single = false;
    CN_TRY(opt_node_read(state->arena, input, &unwind));
    if (unwind.op != PLAN_OP_UNWIND || unwind.child_count != 1 || state->funcs == nullptr) return CN_OK;
    CN_TRY(plan_list_get(state->arena, unwind.children, 0, &below_ref));
    CN_TRY(opt_node_read(state->arena, below_ref, &below));
    CN_TRY(plan_list_count(state->arena, below.columns, &below_cols));
    if (below.op != PLAN_OP_ARGUMENT || below_cols != 0) return CN_OK;
    CN_TRY(opt_read(state->arena, unwind.params, &params, sizeof params));
    CN_TRY(opt_read(state->arena, params.list, &list, sizeof list));
    if (list.kind != PLAN_EXPR_CALL || list.arg > UINT32_MAX) return CN_OK;
    const struct func_entry *entry = exec_func_get(state->funcs, (uint32_t)list.arg);
    if (entry == nullptr || entry->kind != FUNC_SCALAR || entry->name_len != 5 || memcmp(entry->name, "range", 5) != 0)
        return CN_OK;
    CN_TRY(plan_list_count(state->arena, keys, &n_keys));
    for (uint64_t k = 0; k < n_keys && !*single; k++) {
        plan_ref ref = 0;
        struct plan_expr key;
        CN_TRY(plan_list_get(state->arena, keys, k, &ref));
        CN_TRY(opt_read(state->arena, ref, &key, sizeof key));
        *single = key.kind == PLAN_EXPR_COLUMN && key.arg == params.out_col;
    }
    return CN_OK;
}

/* An Aggregate reads each group's rows together, and the values of a DISTINCT or ordered item in order
 * (10-operators.md): its input goes through an AggFanout and a combining Sort on every column before STATE. One with
 * no key and no such item, or whose groups are one row each, streams over its input. */
static cn_status opt_agg_input(struct opt_state *state, const struct plan_node *agg, plan_ref *input)
{
    struct plan_aggregate params;
    struct plan_sort sort = {.combine = agg->params};
    uint64_t n_keys = 0, n_items = 0;
    plan_ref columns = 0;
    CN_TRY(opt_read(state->arena, agg->params, &params, sizeof params));
    CN_TRY(plan_list_count(state->arena, params.keys, &n_keys));
    CN_TRY(plan_list_count(state->arena, params.functions, &n_items));
    bool ordered = false;
    for (uint64_t at = 0; at < n_items; at++) {
        plan_ref ref = 0;
        struct plan_agg_item item;
        CN_TRY(plan_list_get(state->arena, params.functions, at, &ref));
        CN_TRY(opt_read(state->arena, ref, &item, sizeof item));
        ordered = ordered || item.distinct != 0 || item.order_by != 0;
    }
    if (n_keys == 0 && !ordered) return CN_OK;
    bool single = false;
    if (!ordered) CN_TRY(opt_groups_single(state, params.keys, *input, &single));
    if (single) return CN_OK;
    for (uint64_t col = 0; col < n_keys + PLAN_FANOUT_COLUMNS; col++) {
        plan_ref ref = 0;
        if (col < n_keys + PLAN_FANOUT_STATE) {
            struct plan_sort_key key = {0};
            /* VALUE is a list for several arguments, which a SPARQL sort key cannot hold. It orders rows only for a
             * DISTINCT or ORDER BY item, so otherwise its key slot repeats ORDINAL, which is a key already. */
            uint64_t key_col = col == n_keys + PLAN_FANOUT_VALUE && !ordered ? n_keys + PLAN_FANOUT_ORDINAL : col;
            CN_TRY(opt_expr_make(state->arena, PLAN_EXPR_COLUMN, 0, key_col, nullptr, 0, &key.expr));
            CN_TRY(opt_new(state->arena, &key, sizeof key, &ref));
            CN_TRY(plan_list_append(state->arena, &sort.keys, ref));
        }
        if (agg->columns == 0) continue; /* a plan without columns keeps none */
        if (col < n_keys) {
            CN_TRY(plan_list_get(state->arena, agg->columns, col, &ref));
        } else {
            const struct plan_column value = {.type = {.tags = PLAN_TYPE_ANY_TAGS, .flags = PLAN_TYPE_NULLABLE},
                                              .group = (uint32_t)n_keys,
                                              .kind = PLAN_COL_VALUE};
            CN_TRY(opt_new(state->arena, &value, sizeof value, &ref));
        }
        CN_TRY(plan_list_append(state->arena, &columns, ref));
    }
    plan_ref sort_ref = 0;
    CN_TRY(opt_new(state->arena, &sort, sizeof sort, &sort_ref));
    CN_TRY(opt_over(state, PLAN_OP_AGG_FANOUT, 0, agg->params, columns, input));
    return opt_over(state, PLAN_OP_SORT, PLAN_NODE_SORT_COMBINE, sort_ref, columns, input);
}

cn_status opt_copy_one(struct opt_state *state, uint64_t index)
{
    plan_ref rec_ref = 0;
    struct opt_rec rec;
    struct plan_node node;
    CN_TRY(opt_rec_get(state, index, &rec_ref, &rec));
    CN_TRY(opt_node_read(state->arena, rec.node, &node));
    CN_TRY(opt_twin(state, &node, &rec.copy));
    CN_TRY(opt_index_writes(state, &node, rec.copy));
    for (uint32_t slot = 0; slot < rec.child_count; slot++) {
        plan_ref ref = 0;
        struct opt_rec child;
        CN_TRY(opt_rec_get(state, rec.first_child + slot, &ref, &child));
        if (node.op == PLAN_OP_AGGREGATE) CN_TRY(opt_agg_input(state, &node, &child.copy));
        CN_TRY(plan_node_child_add(state->arena, rec.copy, child.copy));
    }
    return opt_write(state->arena, rec_ref, &rec, sizeof rec);
}

/* Whether the plan writes, found once: rewrites move operators but never add or drop a write, so the answer holds
 * for every rule of every pass, which a walk of the whole plan per node would make quadratic. */
static cn_status opt_root_writes(struct opt_state *state, bool *writes)
{
    if (state->root_writes == 0) {
        CN_TRY(opt_subtree_find(state->arena, state->root, opt_writes, writes));
        state->root_writes = *writes ? OPT_WRITES_YES : OPT_WRITES_NO;
    }
    *writes = state->root_writes == OPT_WRITES_YES;
    return CN_OK;
}

static cn_status opt_child_node(struct opt_state *state, const struct plan_node *node, uint32_t slot, plan_ref *ref,
                                struct plan_node *out)
{
    CN_TRY(plan_list_get(state->arena, node->children, slot, ref));
    return opt_node_read(state->arena, *ref, out);
}

/* Replaces the node at ref by contents, with effects taken again from the listed sources. */
static cn_status opt_replace(struct opt_state *state, plan_ref ref, struct plan_node contents,
                             const struct plan_node *const *effects, uint32_t n_effects)
{
    contents.reads = (struct plan_effects){0};
    contents.writes = (struct plan_effects){0};
    contents.physical = 0;
    CN_TRY(opt_write(state->arena, ref, &contents, sizeof contents));
    for (uint32_t i = 0; i < n_effects; i++) CN_TRY(opt_effects_copy(state->arena, effects[i], ref));
    state->changed = true;
    return CN_OK;
}

static cn_status opt_and(struct opt_state *state, plan_ref lhs, plan_ref rhs, plan_ref *out)
{
    if (lhs == 0 || rhs == 0) {
        *out = lhs != 0 ? lhs : rhs;
        return CN_OK;
    }
    const plan_ref both[2] = {lhs, rhs};
    return opt_expr_make(state->arena, PLAN_EXPR_AND, 0, 0, both, 2, out);
}

static cn_status opt_below_project(struct opt_state *state, plan_ref ref, const struct plan_node *node,
                                   plan_ref child_ref, struct plan_node child, const struct plan_node *below)
{
    struct plan_node top = child, under = *node;
    top.children = node->children;
    under.children = child.children;
    under.columns = below->columns;
    const struct plan_node *top_effects[1] = {&child}, *under_effects[1] = {node};
    CN_TRY(opt_replace(state, ref, top, top_effects, 1));
    return opt_replace(state, child_ref, under, under_effects, 1);
}

struct aliases {
    struct plan_arena *arena;
    plan_ref items;
    uint64_t kept;
};

static cn_status original_column(void *ctx, uint64_t col, uint64_t *out)
{
    const struct aliases *aliases = ctx;
    *out = col;
    if (col < aliases->kept) return CN_OK;
    plan_ref ref = 0;
    struct plan_expr item;
    CN_TRY(plan_list_get(aliases->arena, aliases->items, col - aliases->kept, &ref));
    CN_TRY(opt_read(aliases->arena, ref, &item, sizeof item));
    *out = item.arg;
    return CN_OK;
}

/* A named path adds path([start, relationships, end]) above the search. Keep a test of the original columns
 * in the search's segment so its start can be filtered before the walk. */
static cn_status opt_project_filter(struct opt_state *state, plan_ref ref, const struct plan_node *node,
                                 plan_ref child_ref, const struct plan_node *child)
{
    if (state->funcs == nullptr || child->child_count != 1 || opt_writes(child)) return CN_OK;
    struct plan_node below;
    plan_ref item = 0;
    CN_TRY(opt_child_node(state, child, 0, &item, &below));
    struct plan_project project;
    uint64_t n = 0;
    CN_TRY(opt_read(state->arena, child->params, &project, sizeof project));
    CN_TRY(plan_list_count(state->arena, project.items, &n));
    bool aliases_only = n > 0;
    for (uint64_t i = 0; i < n && aliases_only; i++) {
        struct plan_expr expr;
        CN_TRY(plan_list_get(state->arena, project.items, i, &item));
        CN_TRY(opt_read(state->arena, item, &expr, sizeof expr));
        aliases_only = expr.kind == PLAN_EXPR_COLUMN;
    }
    if (aliases_only) {
        struct aliases aliases = {.arena = state->arena, .items = project.items};
        if (project.keep_input) CN_TRY(plan_list_count(state->arena, below.columns, &aliases.kept));
        const struct opt_col_map map = {.map = original_column, .ctx = &aliases};
        struct plan_filter test;
        struct plan_node moved = *node;
        CN_TRY(opt_read(state->arena, node->params, &test, sizeof test));
        if (test.predicate == 0) return CN_OK;
        CN_TRY(opt_expr_copy(state->arena, test.predicate, &map, &test.predicate));
        CN_TRY(opt_new(state->arena, &test, sizeof test, &moved.params));
        return opt_below_project(state, ref, &moved, child_ref, *child, &below);
    }
    if (below.op != PLAN_OP_PATH_SEARCH) return CN_OK;
    if (!project.keep_input || n != 1) return CN_OK;
    struct plan_expr call, list;
    CN_TRY(plan_list_get(state->arena, project.items, 0, &item));
    CN_TRY(opt_read(state->arena, item, &call, sizeof call));
    if (call.kind != PLAN_EXPR_CALL || call.child_count != 1 || call.arg > UINT32_MAX) return CN_OK;
    const struct func_entry *entry = exec_func_get(state->funcs, (uint32_t)call.arg);
    if (entry == nullptr || entry->kind != FUNC_SCALAR || !(entry->result_types & (1u << FMT_TAG_PATH)) ||
        entry->name_len != 4 || memcmp(entry->name, "path", 4) != 0)
        return CN_OK;
    CN_TRY(plan_list_get(state->arena, call.children, 0, &item));
    CN_TRY(opt_read(state->arena, item, &list, sizeof list));
    if (list.kind != PLAN_EXPR_LIST || list.child_count != 3) return CN_OK;
    struct plan_path_search search;
    plan_ref rel = 0;
    CN_TRY(opt_read(state->arena, below.params, &search, sizeof search));
    CN_TRY(plan_list_count(state->arena, search.bindings, &n));
    if (n != 1) return CN_OK;
    CN_TRY(plan_list_get(state->arena, search.bindings, 0, &rel));
    const uint64_t cols[] = {search.from_col, rel, search.to_col};
    for (uint32_t i = 0; i < 3; i++) {
        struct plan_expr expr;
        CN_TRY(plan_list_get(state->arena, list.children, i, &item));
        CN_TRY(opt_read(state->arena, item, &expr, sizeof expr));
        if (expr.kind != PLAN_EXPR_COLUMN || expr.arg != cols[i]) return CN_OK;
    }
    struct plan_filter filter;
    plan_ref reads = 0;
    uint8_t flags = 0;
    CN_TRY(opt_read(state->arena, node->params, &filter, sizeof filter));
    if (filter.predicate == 0) return CN_OK;
    CN_TRY(opt_expr_scan(state->arena, filter.predicate, &reads, &flags));
    if (flags != 0) return CN_OK;
    CN_TRY(plan_list_count(state->arena, reads, &n));
    for (uint64_t i = 0; i < n; i++) {
        plan_ref col = 0;
        CN_TRY(plan_list_get(state->arena, reads, i, &col));
        if (col > rel && col > search.to_col) return CN_OK;
    }
    return opt_below_project(state, ref, node, child_ref, *child, &below);
}

/* A Filter right above a node Scan moves into the Scan when it reads only the scanned element, cannot fail and is
 * deterministic: the scan then evaluates it on exactly the rows the Filter saw. */
static cn_status opt_pushdown(struct opt_state *state, plan_ref ref, const struct plan_node *node)
{
    if (node->op != PLAN_OP_FILTER || node->child_count != 1) return CN_OK;
    plan_ref scan_ref = 0;
    struct plan_node scan;
    struct plan_scan params;
    struct plan_filter filter;
    CN_TRY(opt_child_node(state, node, 0, &scan_ref, &scan));
    if (scan.op == PLAN_OP_PROJECT) return opt_project_filter(state, ref, node, scan_ref, &scan);
    if (scan.op != PLAN_OP_SCAN || scan.child_count != 0 || opt_writes(&scan)) return CN_OK;
    CN_TRY(opt_read(state->arena, scan.params, &params, sizeof params));
    CN_TRY(opt_read(state->arena, node->params, &filter, sizeof filter));
    if (params.element == PLAN_ELEMENT_QUAD || filter.predicate == 0) return CN_OK;
    plan_ref cols = 0;
    uint8_t flags = 0;
    CN_TRY(opt_pred_scan(state, filter.predicate, &cols, &flags));
    uint64_t n = 0;
    CN_TRY(plan_list_count(state->arena, cols, &n));
    for (uint64_t index = 0; index < n; index++) {
        plan_ref col = 0;
        CN_TRY(plan_list_get(state->arena, cols, index, &col));
        if (col != params.out_col) return CN_OK;
    }
    if (flags != 0) return CN_OK;
    CN_TRY(opt_and(state, params.predicate, filter.predicate, &params.predicate));
    struct plan_node merged = scan;
    merged.columns = node->columns;
    CN_TRY(opt_new(state->arena, &params, sizeof params, &merged.params));
    const struct plan_node *sources[2] = {node, &scan};
    return opt_replace(state, ref, merged, sources, 2);
}

/* Limit over Project: the Limit goes below when nothing under the Project writes. Limit over Sort without ties or
 * skip: TopK. */
static cn_status opt_limit(struct opt_state *state, plan_ref ref, const struct plan_node *node)
{
    if (node->op != PLAN_OP_LIMIT || node->child_count != 1) return CN_OK;
    plan_ref child_ref = 0;
    struct plan_node child;
    struct plan_limit limit;
    CN_TRY(opt_child_node(state, node, 0, &child_ref, &child));
    CN_TRY(opt_read(state->arena, node->params, &limit, sizeof limit));
    if (child.op == PLAN_OP_PROJECT && child.child_count == 1) {
        plan_ref below_ref = 0;
        struct plan_node below;
        bool writes = false, allowed = false;
        CN_TRY(opt_child_node(state, &child, 0, &below_ref, &below));
        CN_TRY(opt_subtree_find(state->arena, below_ref, opt_writes, &writes));
        CN_TRY(opt_limit_can_cross(state->arena, child_ref, writes, &allowed));
        if (!allowed) return CN_OK;
        return opt_below_project(state, ref, node, child_ref, child, &below);
    }
    if (child.op != PLAN_OP_SORT || (child.flags & PLAN_NODE_SORT_LIMIT) || limit.ties || limit.skip != 0 ||
        limit.limit == 0)
        return CN_OK;
    struct plan_sort sort;
    CN_TRY(opt_read(state->arena, child.params, &sort, sizeof sort));
    sort.limit = limit.limit;
    struct plan_node top = child;
    top.op = PLAN_OP_TOP_K;
    top.flags = (uint8_t)(child.flags | PLAN_NODE_SORT_LIMIT);
    top.columns = node->columns;
    CN_TRY(opt_new(state->arena, &sort, sizeof sort, &top.params));
    const struct plan_node *sources[2] = {&child, node};
    return opt_replace(state, ref, top, sources, 2);
}

/* The value an equality or IN compares a property of the scanned element with: a constant or a parameter, or for IN
 * also a list of them, sought item by item (each). */
struct opt_eq {
    plan_ref value;
    uint64_t key;
    bool each;
};

static bool opt_row_value(const struct plan_expr *expr)
{
    return expr->kind == PLAN_EXPR_CONST || expr->kind == PLAN_EXPR_PARAM;
}

/* Whether expr is a list a Seek computes once per row: a constant, a parameter, or a list of constants and
 * parameters. */
static cn_status opt_list_value(struct opt_state *state, const struct plan_expr *expr, bool *ok)
{
    *ok = opt_row_value(expr) || expr->kind == PLAN_EXPR_LIST;
    for (uint32_t i = 0; *ok && expr->kind == PLAN_EXPR_LIST && i < expr->child_count; i++) {
        plan_ref item = 0;
        struct plan_expr child;
        CN_TRY(plan_list_get(state->arena, expr->children, i, &item));
        CN_TRY(opt_read(state->arena, item, &child, sizeof child));
        *ok = opt_row_value(&child);
    }
    return CN_OK;
}

/* A label or key id; a plan that holds only the name finds it at the snapshot, as opt_count does, and PLAN_ID_ANY
 * when the dictionary lacks it. */
cn_status opt_id_of(struct opt_state *state, const struct plan_expr *expr, uint64_t *id)
{
    bool resolves = false;
    *id = expr->arg;
    if (expr->arg != PLAN_ID_ANY || expr->aux == 0) return CN_OK;
    return opt_name_resolves(state->arena, state->txn, expr->aux, &resolves, id);
}

static cn_status opt_eq_match(struct opt_state *state, plan_ref ref, uint32_t out_col, struct opt_eq *equality,
                              bool *match)
{
    struct plan_expr expr, lhs, rhs, element;
    *match = false;
    CN_TRY(opt_read(state->arena, ref, &expr, sizeof expr));
    const bool each = expr.kind == PLAN_EXPR_IN;
    if ((!each && (expr.kind != PLAN_EXPR_COMPARE || expr.op != PLAN_CMP_EQ)) || expr.child_count != 2) return CN_OK;
    plan_ref lhs_ref = 0, rhs_ref = 0, element_ref = 0;
    CN_TRY(plan_list_get(state->arena, expr.children, 0, &lhs_ref));
    CN_TRY(plan_list_get(state->arena, expr.children, 1, &rhs_ref));
    CN_TRY(opt_read(state->arena, lhs_ref, &lhs, sizeof lhs));
    CN_TRY(opt_read(state->arena, rhs_ref, &rhs, sizeof rhs));
    if (!each && rhs.kind == PLAN_EXPR_PROP) {
        struct plan_expr swap = lhs;
        lhs = rhs;
        rhs = swap;
        rhs_ref = lhs_ref;
    }
    bool usable = opt_row_value(&rhs);
    if (each) CN_TRY(opt_list_value(state, &rhs, &usable));
    if (lhs.kind != PLAN_EXPR_PROP || lhs.child_count != 1 || !usable) return CN_OK;
    CN_TRY(plan_list_get(state->arena, lhs.children, 0, &element_ref));
    CN_TRY(opt_read(state->arena, element_ref, &element, sizeof element));
    if (element.kind != PLAN_EXPR_COLUMN || element.arg != out_col) return CN_OK;
    CN_TRY(opt_id_of(state, &lhs, &equality->key));
    equality->value = rhs_ref;
    equality->each = each;
    *match = equality->key != PLAN_ID_ANY;
    return CN_OK;
}

static cn_status opt_index_find(struct opt_state *state, uint64_t label, uint64_t key, struct opt_index *out,
                                bool *found)
{
    uint64_t n = 0;
    *found = false;
    CN_TRY(plan_list_count(state->arena, state->indexes, &n));
    for (uint64_t index = 0; index < n && !*found; index++) {
        plan_ref ref = 0;
        CN_TRY(plan_list_get(state->arena, state->indexes, index, &ref));
        CN_TRY(opt_read(state->arena, ref, out, sizeof *out));
        *found = out->element == CAT_ELEM_NODE && out->label == label && out->prop == key;
    }
    return CN_OK;
}

/* Whether ref is id(column), the id function of any language, or elementId(column), over one column. */
static cn_status opt_id_call(struct opt_state *state, plan_ref ref, uint64_t *col, bool *match)
{
    struct plan_expr call, arg;
    plan_ref arg_ref = 0;
    *match = false;
    CN_TRY(opt_read(state->arena, ref, &call, sizeof call));
    if (call.kind != PLAN_EXPR_CALL || call.child_count != 1 || call.arg > UINT32_MAX || state->funcs == nullptr)
        return CN_OK;
    const struct func_entry *entry = exec_func_get(state->funcs, (uint32_t)call.arg);
    const bool id = entry != nullptr && entry->name_len == 2 && memcmp(entry->name, "id", 2) == 0;
    const bool element_id = entry != nullptr && entry->name_len == 9 && memcmp(entry->name, "elementId", 9) == 0;
    if ((!id && !element_id) || entry->kind != FUNC_SCALAR) return CN_OK;
    CN_TRY(plan_list_get(state->arena, call.children, 0, &arg_ref));
    CN_TRY(opt_read(state->arena, arg_ref, &arg, sizeof arg));
    *match = arg.kind == PLAN_EXPR_COLUMN;
    *col = arg.arg;
    return CN_OK;
}

/* Gremlin's id:given(value), which the Seek evaluates as its key, is sought as its argument would be. */
static cn_status opt_id_given(struct opt_state *state, struct plan_expr *side)
{
    if (side->kind != PLAN_EXPR_CALL || side->child_count != 1 || side->arg > UINT32_MAX || state->funcs == nullptr)
        return CN_OK;
    const struct func_entry *entry = exec_func_get(state->funcs, (uint32_t)side->arg);
    if (entry == nullptr || entry->name_len != 8 || memcmp(entry->name, "id:given", 8) != 0) return CN_OK;
    plan_ref child = 0;
    CN_TRY(plan_list_get(state->arena, side->children, 0, &child));
    return opt_read(state->arena, child, side, sizeof *side);
}

/* A conjunct id(column) = value, either way round, with a constant or a parameter: a Seek takes an integer or an
 * integral float as the id, and the node part of an element id string; a decimal constant is left to the scan. With
 * each set, id(column) IN list also matches, the list a constant, a parameter or a list of them, sought per item. */
cn_status opt_id_eq(struct opt_state *state, plan_ref ref, uint64_t *col, plan_ref *value, bool *each, bool *match)
{
    struct plan_expr expr, side;
    *match = false;
    CN_TRY(opt_read(state->arena, ref, &expr, sizeof expr));
    const bool in = expr.kind == PLAN_EXPR_IN && each != nullptr;
    if ((!in && (expr.kind != PLAN_EXPR_COMPARE || expr.op != PLAN_CMP_EQ)) || expr.child_count != 2) return CN_OK;
    if (each != nullptr) *each = in;
    for (uint32_t slot = 0; slot < (in ? 1u : 2u) && !*match; slot++) {
        plan_ref call = 0;
        bool usable = false;
        CN_TRY(plan_list_get(state->arena, expr.children, slot, &call));
        CN_TRY(plan_list_get(state->arena, expr.children, 1 - slot, value));
        CN_TRY(opt_read(state->arena, *value, &side, sizeof side));
        CN_TRY(opt_id_given(state, &side));
        if (in) CN_TRY(opt_list_value(state, &side, &usable));
        if (!in && !opt_row_value(&side)) continue;
        if (in && !usable) continue;
        if (!in && side.kind == PLAN_EXPR_CONST) {
            uint8_t tag = 0;
            if (side.aux == 0) continue;
            CN_TRY(opt_read(state->arena, side.arg, &tag, 1));
            if (tag == FMT_TAG_DECIMAL) continue;
        }
        CN_TRY(opt_id_call(state, call, col, match));
    }
    return CN_OK;
}

/* The conjuncts of pred, through nested ANDs, as a list. */
cn_status opt_conjuncts(struct opt_state *state, plan_ref pred, plan_ref *out)
{
    plan_ref queue = 0;
    uint64_t n = 1;
    *out = 0;
    CN_TRY(plan_list_append(state->arena, &queue, pred));
    for (uint64_t at = 0; at < n; at++) {
        plan_ref ref = 0;
        struct plan_expr expr;
        CN_TRY(plan_list_get(state->arena, queue, at, &ref));
        CN_TRY(opt_read(state->arena, ref, &expr, sizeof expr));
        if (expr.kind != PLAN_EXPR_AND) {
            CN_TRY(plan_list_append(state->arena, out, ref));
            continue;
        }
        for (uint32_t child = 0; child < expr.child_count; child++, n++) {
            CN_TRY(plan_list_get(state->arena, expr.children, child, &ref));
            CN_TRY(plan_list_append(state->arena, &queue, ref));
        }
    }
    return CN_OK;
}

/* Whether a Filter's conjunct on an input column may run below child: a cross product or an expansion gives each
 * input row's matches and raises no error of its own. */
static cn_status opt_passes_below(struct opt_state *state, const struct plan_node *child, bool *passes)
{
    *passes = false;
    if (child->child_count != 1 || opt_writes(child)) return CN_OK;
    if (child->op == PLAN_OP_EXPAND || child->op == PLAN_OP_EXPAND_INTO) {
        struct plan_expand params;
        CN_TRY(opt_read(state->arena, child->params, &params, sizeof params));
        *passes = !(params.flags & PLAN_PARAM_OPTIONAL);
    } else if (child->op == PLAN_OP_SCAN) {
        struct plan_scan params;
        CN_TRY(opt_read(state->arena, child->params, &params, sizeof params));
        *passes = params.element == PLAN_ELEMENT_NODE && params.dataset == 0;
    }
    return CN_OK;
}

/* A Filter's conjuncts id(n) = value: on the node of the Scan right below, the Scan becomes a Seek of that node in
 * KS_NODE, once per input row when it has a child, and the Filter stays with the Scan's labels and predicate; on a
 * node of the input of the Scan or expansion below, the conjunct goes to a Filter under it, where the next pass
 * meets it. id() of a node cannot fail, so it may run on rows the operator above would have dropped. */
static cn_status opt_seek_id(struct opt_state *state, plan_ref ref, const struct plan_node *node, bool *done)
{
    plan_ref child_ref = 0, input_ref = 0, items = 0, key = 0, kept = 0, below = 0;
    struct plan_node child, input = {0};
    struct plan_scan params = {.out_col = PLAN_COL_NONE};
    struct plan_filter filter;
    bool passes = false;
    uint64_t n = 0, n_input = 0;
    bool each = false;
    *done = false;
    if (node->op != PLAN_OP_FILTER || node->child_count != 1 || state->cmp_mode > VAL_CMP_GREMLIN) return CN_OK;
    CN_TRY(opt_child_node(state, node, 0, &child_ref, &child));
    CN_TRY(opt_read(state->arena, node->params, &filter, sizeof filter));
    if (filter.predicate == 0 || opt_writes(&child)) return CN_OK;
    CN_TRY(opt_passes_below(state, &child, &passes));
    if (passes) {
        CN_TRY(opt_child_node(state, &child, 0, &input_ref, &input));
        CN_TRY(plan_list_count(state->arena, input.columns, &n_input));
    }
    if (child.op == PLAN_OP_SCAN) {
        CN_TRY(opt_read(state->arena, child.params, &params, sizeof params));
        if (params.element != PLAN_ELEMENT_NODE || params.dataset != 0 || child.child_count > 1)
            params.out_col = PLAN_COL_NONE;
    }
    CN_TRY(opt_conjuncts(state, filter.predicate, &items));
    CN_TRY(plan_list_count(state->arena, items, &n));
    for (uint64_t at = 0; at < n; at++) {
        plan_ref item = 0, value = 0;
        uint64_t col = 0;
        bool match = false, in = false;
        CN_TRY(plan_list_get(state->arena, items, at, &item));
        CN_TRY(opt_id_eq(state, item, &col, &value, &in, &match));
        // An IN list is sought on the node's own Scan only, never pushed below.
        if (match && in && col != params.out_col) match = false;
        if (match && col < n_input) {
            plan_ref column = 0;
            struct plan_column bound;
            CN_TRY(plan_list_get(state->arena, input.columns, col, &column));
            CN_TRY(opt_read(state->arena, column, &bound, sizeof bound));
            if (bound.type.tags == 1u << FMT_TAG_NODE) {
                CN_TRY(opt_and(state, below, item, &below));
                continue;
            }
        }
        if (match && col == params.out_col && key == 0) {
            key = value;
            each = in;
        }
        CN_TRY(opt_and(state, kept, item, &kept));
    }
    if (key == 0 && below == 0) return CN_OK;
    struct plan_node access = child;
    const struct plan_node *sources[2] = {&child, node};
    if (below != 0) {
        plan_ref lower_ref = 0;
        struct plan_node lower = {.op = PLAN_OP_FILTER, .columns = input.columns, .child_count = 1};
        struct plan_filter pushed = {.predicate = below};
        CN_TRY(opt_new(state->arena, &pushed, sizeof pushed, &lower.params));
        CN_TRY(plan_list_append(state->arena, &lower.children, input_ref));
        CN_TRY(plan_node_new(state->arena, PLAN_OP_FILTER, &lower_ref));
        CN_TRY(opt_replace(state, lower_ref, lower, sources + 1, 1));
        access.children = 0;
        CN_TRY(plan_list_append(state->arena, &access.children, lower_ref));
    }
    if (key != 0) {
        struct plan_seek seek = {.keyspace = FMT_KS_NODE, .out_col = params.out_col, .graph = params.graph};
        CN_TRY(plan_list_append(state->arena, &seek.keys, key));
        access.op = PLAN_OP_SEEK;
        if (each) access.flags = (uint8_t)(access.flags | PLAN_NODE_SEEK_EACH);
        CN_TRY(opt_new(state->arena, &seek, sizeof seek, &access.params));
        CN_TRY(opt_and(state, kept, params.predicate, &kept));
        if (params.labels != 0) {
            plan_ref subject = 0, test = 0;
            CN_TRY(opt_expr_make(state->arena, PLAN_EXPR_COLUMN, 0, params.out_col, nullptr, 0, &subject));
            const plan_ref sides[2] = {subject, params.labels};
            CN_TRY(opt_expr_make(state->arena, PLAN_EXPR_HAS_LABELS, 0, 0, sides, 2, &test));
            CN_TRY(opt_and(state, kept, test, &kept));
        }
    }
    *done = true;
    if (kept == 0) { // every conjunct went below: the operator takes the Filter's place
        access.columns = node->columns;
        return opt_replace(state, ref, access, sources, 2);
    }
    CN_TRY(opt_replace(state, child_ref, access, sources, 1));
    struct plan_node rest = *node;
    struct plan_filter residual = {.predicate = kept};
    CN_TRY(opt_new(state->arena, &residual, sizeof residual, &rest.params));
    return opt_replace(state, ref, rest, sources + 1, 1);
}

/* Equality on an indexed property of a one-label node Scan becomes a Seek on the index's KS_KEY entries, chosen
 * against the scan by cost. A key match only finds candidates (languages.md N1: the mode's equality may differ from
 * key equality, and a key past 400 bytes is cut with a hash), so the original predicate stays above as a Filter. The
 * equality is met in a Filter over the Scan or, after pushdown, in the Scan's own predicate. */
static cn_status opt_seek(struct opt_state *state, plan_ref ref, const struct plan_node *node)
{
    plan_ref scan_ref = ref, pred = 0;
    struct plan_node scan = *node;
    struct plan_scan params;
    struct plan_expr labels, top;
    bool by_id = false;
    CN_TRY(opt_seek_id(state, ref, node, &by_id));
    if (by_id) return CN_OK;
    if (node->op == PLAN_OP_FILTER && node->child_count == 1) {
        struct plan_filter filter;
        CN_TRY(opt_read(state->arena, node->params, &filter, sizeof filter));
        pred = filter.predicate;
        CN_TRY(opt_child_node(state, node, 0, &scan_ref, &scan));
    }
    if (scan.op != PLAN_OP_SCAN || scan.child_count != 0) return CN_OK;
    CN_TRY(opt_read(state->arena, scan.params, &params, sizeof params));
    if (scan_ref == ref) {
        pred = params.predicate;
        params.predicate = 0;
    }
    if (params.element != PLAN_ELEMENT_NODE || params.labels == 0 || pred == 0) return CN_OK;
    CN_TRY(opt_read(state->arena, params.labels, &labels, sizeof labels));
    uint64_t label = PLAN_ID_ANY;
    if (labels.kind == PLAN_EXPR_LABEL) CN_TRY(opt_id_of(state, &labels, &label));
    if (label == PLAN_ID_ANY) return CN_OK;
    CN_TRY(opt_read(state->arena, pred, &top, sizeof top));
    struct opt_eq equality = {0};
    struct opt_index index;
    bool match = false, found = false;
    uint32_t n = top.kind == PLAN_EXPR_AND ? top.child_count : 1;
    for (uint32_t conjunct = 0; conjunct < n && !found; conjunct++) {
        plan_ref item = pred;
        if (top.kind == PLAN_EXPR_AND) CN_TRY(plan_list_get(state->arena, top.children, conjunct, &item));
        CN_TRY(opt_eq_match(state, item, params.out_col, &equality, &match));
        if (match) CN_TRY(opt_index_find(state, label, equality.key, &index, &found));
    }
    if (!found) return CN_OK;
    // Scan and filter against the index: every label element read in order, or one batched lookup per match.
    struct opt_est scan_est;
    CN_TRY(opt_scan_est(state, &params, &scan_est));
    // shortcut: an IN list is costed as one equality.
    double rows = scan_est.card.est, matches = opt_mul(rows, 1 / sqrt(opt_max(rows, 1)));
    struct opt_work scan_work = {
        .bytes_seq = opt_mul(scan_est.pages, FMT_PAGE_SIZE), .rows = rows, .t_row_us = state->costs->t_row_stream_us};
    // Each match reads its property for the Filter: lookups into the key's KS_NPROP range, as clustered as ANALYZE saw.
    int64_t values = 0;
    const uint64_t subject[3] = {equality.key, PLAN_ELEMENT_NODE, 0};
    CN_TRY(store_stat_read(state->txn, state->graph, STAT_PROP_VALUES, subject, &values));
    struct store_shape shape = {0};
    CN_TRY(store_tree_shape(state->txn, FMT_KS_NPROP, state->graph, 0, &shape));
    double per_page = shape.entries > 0 ? (double)shape.pages / (double)shape.entries : 1;
    double leaves = opt_mul(opt_max((double)values, 0), per_page), cluster = 1;
    CN_TRY(opt_cluster(state, FMT_KS_NPROP, equality.key, &cluster));
    struct opt_work seek_work = {.pages_random = opt_add(1, opt_lookup_pages(matches, leaves, cluster)),
                                 .qd_eff = OPT_QD_BATCH,
                                 .rows = matches,
                                 .t_row_us = state->costs->t_row_stream_us};
    struct opt_work seek_upper = seek_work;
    seek_upper.pages_random = opt_add(1, opt_lookup_pages(scan_est.card.upper, leaves, cluster));
    seek_upper.rows = scan_est.card.upper;
    struct opt_work scan_upper = scan_work;
    scan_upper.rows = scan_est.card.upper;
    const struct opt_cand cands[2] = {
        {opt_cost(state->costs, &scan_work), opt_cost(state->costs, &scan_upper), PLAN_OP_SCAN},
        {opt_cost(state->costs, &seek_work), opt_cost(state->costs, &seek_upper), PLAN_OP_SEEK}};
    if (opt_pick(cands, 2) != 1) return CN_OK;
    struct plan_seek seek = {
        .keyspace = FMT_KS_KEY, .out_col = params.out_col, .index = index.id, .graph = params.graph};
    CN_TRY(plan_list_append(state->arena, &seek.keys, equality.value));
    plan_ref residual = 0;
    CN_TRY(opt_and(state, pred, params.predicate, &residual));
    struct plan_node seek_node = scan;
    seek_node.op = PLAN_OP_SEEK;
    seek_node.columns = node->columns;
    if (equality.each) seek_node.flags = (uint8_t)(seek_node.flags | PLAN_NODE_SEEK_EACH);
    CN_TRY(opt_new(state->arena, &seek, sizeof seek, &seek_node.params));
    const struct plan_node *sources[2] = {&scan, node};
    // The whole predicate stays above the Seek: the key only finds candidates.
    plan_ref seek_ref = scan_ref;
    if (scan_ref == ref) CN_TRY(plan_node_new(state->arena, PLAN_OP_SEEK, &seek_ref));
    struct plan_node kept = {.op = PLAN_OP_FILTER, .columns = node->columns, .child_count = 1};
    struct plan_filter rest = {.predicate = residual};
    CN_TRY(opt_new(state->arena, &rest, sizeof rest, &kept.params));
    CN_TRY(plan_list_append(state->arena, &kept.children, seek_ref));
    CN_TRY(opt_replace(state, ref, kept, sources, scan_ref == ref ? 1 : 2));
    CN_TRY(opt_replace(state, seek_ref, seek_node, sources, 1));
    return plan_effect_add(state->arena, seek_ref, false, PLAN_EFFECT_INDEX, index.id);
}

/* OPTIONAL MATCH of one relationship from the outer row: a LEFT Apply over the outer rows whose inner side is a
 * Project of the added columns over Filters over one Expand of the Argument, the Argument passing the whole outer row,
 * is that Expand over the outer side, optional, with the Filters' predicates as its condition. The rows are the same:
 * the Apply's row is the outer columns then the added ones, which is the Expand's row, and a relationship that fails
 * the condition never counts as a match. The Filters ran bottom first and a Filter drops a row on null, where an AND
 * goes on to its next term: every predicate above the lowest must be unable to fail. */
static cn_status opt_optional(struct opt_state *state, plan_ref ref, const struct plan_node *node)
{
    if (node->op != PLAN_OP_APPLY || node->child_count != 2 || node->join_kind != PLAN_JOIN_LEFT ||
        node->null_target == PLAN_NULL_ERROR || node->params == 0 || opt_writes(node))
        return CN_OK;
    struct plan_sem sem;
    struct plan_apply apply;
    struct plan_project project;
    struct plan_expand params;
    struct plan_node outer, top, below, argument;
    plan_ref outer_ref = 0, top_ref = 0, below_ref = 0, argument_ref = 0, where = 0;
    uint64_t width = 0, n_args = 0, n_items = 0, n_cols = 0;
    CN_TRY(plan_sem_get(state->arena, &sem));
    if (sem.missing != PLAN_MISSING_NULL) return CN_OK;
    CN_TRY(opt_read(state->arena, node->params, &apply, sizeof apply));
    CN_TRY(opt_child_node(state, node, 0, &outer_ref, &outer));
    CN_TRY(opt_child_node(state, node, 1, &top_ref, &top));
    CN_TRY(plan_list_count(state->arena, outer.columns, &width));
    CN_TRY(plan_list_count(state->arena, apply.arguments, &n_args));
    if (top.op != PLAN_OP_PROJECT || top.child_count != 1 || opt_writes(&top) || n_args != width || width == 0)
        return CN_OK;
    for (uint64_t col = 0; col < n_args; col++) {
        plan_ref passed = 0;
        CN_TRY(plan_list_get(state->arena, apply.arguments, col, &passed));
        if (passed != col) return CN_OK;
    }
    CN_TRY(opt_read(state->arena, top.params, &project, sizeof project));
    CN_TRY(plan_list_count(state->arena, project.items, &n_items));
    if (project.keep_input != 0) return CN_OK;
    for (uint64_t at = 0; at < n_items; at++) {
        plan_ref item = 0;
        struct plan_expr expr;
        CN_TRY(plan_list_get(state->arena, project.items, at, &item));
        CN_TRY(opt_read(state->arena, item, &expr, sizeof expr));
        if (expr.kind != PLAN_EXPR_COLUMN || expr.arg != width + at) return CN_OK;
    }
    CN_TRY(opt_child_node(state, &top, 0, &below_ref, &below));
    while (below.op == PLAN_OP_FILTER) {
        struct plan_filter filter;
        plan_ref cols = 0;
        uint8_t flags = 0;
        if (below.child_count != 1 || opt_writes(&below)) return CN_OK;
        CN_TRY(opt_read(state->arena, below.params, &filter, sizeof filter));
        if (filter.predicate != 0 && where != 0) CN_TRY(opt_expr_scan(state->arena, where, &cols, &flags));
        if (flags & OPT_EXPR_MAY_FAIL) return CN_OK;
        CN_TRY(opt_and(state, filter.predicate, where, &where));
        const plan_ref children = below.children;
        CN_TRY(plan_list_get(state->arena, children, 0, &below_ref));
        CN_TRY(opt_node_read(state->arena, below_ref, &below));
    }
    if (below.op != PLAN_OP_EXPAND || below.child_count != 1 || opt_writes(&below)) return CN_OK;
    CN_TRY(opt_read(state->arena, below.params, &params, sizeof params));
    CN_TRY(opt_child_node(state, &below, 0, &argument_ref, &argument));
    CN_TRY(plan_list_count(state->arena, below.columns, &n_cols));
    if (argument.op != PLAN_OP_ARGUMENT || argument.child_count != 0 || (params.flags & PLAN_PARAM_OPTIONAL) ||
        params.where != 0 || n_cols != width + n_items)
        return CN_OK;
    params.flags |= PLAN_PARAM_OPTIONAL;
    params.where = where;
    struct plan_node made = below;
    made.columns = node->columns;
    made.children = 0;
    CN_TRY(opt_new(state->arena, &params, sizeof params, &made.params));
    CN_TRY(plan_list_append(state->arena, &made.children, outer_ref));
    const struct plan_node *sources[2] = {node, &below};
    CN_TRY(opt_replace(state, ref, made, sources, 2));
    // The Project's and the Filters' reads are the condition's.
    for (below_ref = top_ref;;) {
        CN_TRY(opt_node_read(state->arena, below_ref, &below));
        if (below.op == PLAN_OP_EXPAND) return CN_OK;
        CN_TRY(opt_effects_copy(state->arena, &below, ref));
        CN_TRY(plan_list_get(state->arena, below.children, 0, &below_ref));
    }
}

/* A boolean test on the neighbour, or equality of the same property on both endpoints. */
static cn_status endpoint_key(struct opt_state *state, plan_ref ref, struct plan_expand *params)
{
    struct plan_expr expr;
    CN_TRY(opt_read(state->arena, ref, &expr, sizeof expr));
    if (expr.kind != PLAN_EXPR_COMPARE || expr.op != PLAN_CMP_EQ || expr.child_count != 2) return CN_OK;
    struct opt_eq eq;
    bool match = false;
    CN_TRY(opt_eq_match(state, ref, params->to_col, &eq, &match));
    if (match) {
        struct plan_expr value;
        CN_TRY(opt_read(state->arena, eq.value, &value, sizeof value));
        if (value.kind != PLAN_EXPR_CONST || value.aux != 1 || (value.flags & PLAN_EXPR_CONST_LOB)) return CN_OK;
        uint8_t tag;
        CN_TRY(opt_read(state->arena, value.arg, &tag, 1));
        if (tag != FMT_TAG_TRUE && tag != FMT_TAG_FALSE) return CN_OK;
        params->far_tag = tag;
        params->far_key = eq.key;
        return CN_OK;
    }
    uint64_t keys[2], cols[2];
    for (uint32_t i = 0; i < 2; i++) {
        struct plan_expr prop, col;
        plan_ref side = 0, owner = 0;
        CN_TRY(plan_list_get(state->arena, expr.children, i, &side));
        CN_TRY(opt_read(state->arena, side, &prop, sizeof prop));
        if (prop.kind != PLAN_EXPR_PROP || prop.child_count != 1) return CN_OK;
        CN_TRY(plan_list_get(state->arena, prop.children, 0, &owner));
        CN_TRY(opt_read(state->arena, owner, &col, sizeof col));
        if (col.kind != PLAN_EXPR_COLUMN) return CN_OK;
        cols[i] = col.arg;
        CN_TRY(opt_id_of(state, &prop, &keys[i]));
    }
    if (keys[0] == keys[1] && keys[0] != PLAN_ID_ANY &&
        ((cols[0] == params->to_col && cols[1] == params->from_col) ||
         (cols[1] == params->to_col && cols[0] == params->from_col))) {
        params->far_key = keys[0];
        params->far_tag = FMT_TAG_STRING;
    }
    return CN_OK;
}

/* Finishing pass, after the ordering made its Expands: a Filter's conjunct n:L on the node an Expand below binds,
 * with only UniqueRels between, becomes the Expand's far label, which a read-only statement answers from one scan of
 * the label (10-operators.md). A label test of a node cannot fail and UniqueRels only drops rows, so the test may
 * run below it. A Filter left without a conjunct takes the contents of the node below it. */
cn_status opt_far_label(struct opt_state *state, plan_ref ref, const struct plan_node *node)
{
    plan_ref below_ref = 0, expand_ref = 0, items = 0, kept = 0, label = 0;
    struct plan_node below, expand, *pinned = nullptr;
    struct plan_filter filter;
    struct plan_expand params;
    struct plan_multiway_expand multi;
    uint64_t n = 0;
    if (node->child_count != 1 || opt_writes(node)) return CN_OK;
    bool optional = node->op == PLAN_OP_EXPAND;
    if (optional) {
        CN_TRY(opt_read(state->arena, node->params, &params, sizeof params));
        if (!(params.flags & PLAN_PARAM_OPTIONAL) || !params.where || params.far_label) return CN_OK;
        filter.predicate = params.where;
        expand_ref = ref;
        expand = *node;
    } else {
        if (node->op != PLAN_OP_FILTER) return CN_OK;
        CN_TRY(opt_read(state->arena, node->params, &filter, sizeof filter));
        if (filter.predicate == 0) return CN_OK;
        CN_TRY(opt_child_node(state, node, 0, &below_ref, &below));
        for (expand = below, expand_ref = below_ref; expand.op == PLAN_OP_UNIQUE_RELS;) {
            if (expand.child_count != 1 || opt_writes(&expand)) return CN_OK;
            const plan_ref children = expand.children;
            CN_TRY(plan_list_get(state->arena, children, 0, &expand_ref));
            CN_TRY(opt_node_read(state->arena, expand_ref, &expand));
        }
        if (expand.child_count != 1 || opt_writes(&expand)) return CN_OK;
        if (expand.op == PLAN_OP_MULTIWAY_EXPAND) {
            CN_TRY(opt_read(state->arena, expand.params, &multi, sizeof multi));
            if (multi.far_label) return CN_OK;
            params = (struct plan_expand){.to_col = multi.to_col};
        } else {
            if (expand.op != PLAN_OP_EXPAND) return CN_OK;
            CN_TRY(opt_read(state->arena, expand.params, &params, sizeof params));
        }
        if ((params.flags & PLAN_PARAM_OPTIONAL) || params.where) return CN_OK;
    }
    if ((params.flags & PLAN_PARAM_TO_BOUND) || params.to_col == PLAN_COL_NONE) return CN_OK;
    CN_TRY(opt_conjuncts(state, filter.predicate, &items));
    CN_TRY(plan_list_count(state->arena, items, &n));
    for (uint64_t at = 0; at < n; at++) {
        plan_ref item = 0, subject_ref = 0, label_ref = 0;
        struct plan_expr expr, subject = {0}, wanted = {0};
        CN_TRY(plan_list_get(state->arena, items, at, &item));
        CN_TRY(opt_read(state->arena, item, &expr, sizeof expr));
        if (!params.far_label && label == 0 && expr.kind == PLAN_EXPR_HAS_LABELS && expr.child_count == 2) {
            CN_TRY(plan_list_get(state->arena, expr.children, 0, &subject_ref));
            CN_TRY(plan_list_get(state->arena, expr.children, 1, &label_ref));
            CN_TRY(opt_read(state->arena, subject_ref, &subject, sizeof subject));
            CN_TRY(opt_read(state->arena, label_ref, &wanted, sizeof wanted));
            if (subject.kind == PLAN_EXPR_COLUMN && subject.arg == params.to_col && wanted.kind == PLAN_EXPR_LABEL) {
                label = label_ref;
                continue;
            }
        }
        CN_TRY(opt_and(state, kept, item, &kept));
    }
    if (!label && !kept) return CN_OK;
    bool writes = false;
    CN_TRY(opt_root_writes(state, &writes));
    if (expand.op == PLAN_OP_MULTIWAY_EXPAND && (writes || !label)) return CN_OK;
    if (expand.op == PLAN_OP_EXPAND && !writes && kept) {
        struct plan_sem sem;
        CN_TRY(plan_sem_get(state->arena, &sem));
        if (!sem.cmp_mode || sem.cmp_mode == VAL_CMP_CYPHER) CN_TRY(endpoint_key(state, kept, &params));
    }
    if (!params.far_tag && (optional || !label)) return CN_OK;
    if (label) params.far_label = label;
    if (!writes && params.far_label) params.flags |= PLAN_PARAM_FAR_CACHE;
    if (params.far_tag) {
        params.where = kept;
        kept = 0;
    }
    plan_ref params_ref = 0, filter_ref = 0;
    if (expand.op == PLAN_OP_MULTIWAY_EXPAND) {
        multi.far_label = label;
        CN_TRY(opt_new(state->arena, &multi, sizeof multi, &params_ref));
    } else {
        CN_TRY(opt_new(state->arena, &params, sizeof params, &params_ref));
    }
    if (optional) {
        CN_TRY(plan_node_pin(state->arena, ref, &pinned));
        pinned->params = params_ref;
        plan_node_unpin(state->arena, ref);
        return CN_OK;
    }
    if (kept != 0) {
        const struct plan_filter rest = {.predicate = kept};
        CN_TRY(opt_new(state->arena, &rest, sizeof rest, &filter_ref));
    }
    CN_TRY(plan_node_pin(state->arena, expand_ref, &pinned));
    pinned->params = params_ref;
    expand = *pinned;
    plan_node_unpin(state->arena, expand_ref);
    CN_TRY(plan_node_pin(state->arena, ref, &pinned));
    if (kept != 0)
        pinned->params = filter_ref;
    else
        *pinned = below_ref == expand_ref ? expand : below;
    plan_node_unpin(state->arena, ref);
    return CN_OK;
}

/* A read-only Expand with enough inputs can merge an ordered scan or reuse source ranges.
 * For random access, wait for observed range work to reach one part in OPT_ADJ_SHARE of a scan. */
enum : uint32_t { OPT_ADJ_SEEKS = 16, OPT_ADJ_SHARE = 16 };
cn_status opt_adjacency(struct opt_state *state, plan_ref ref)
{
    plan_ref child_ref = 0, params_ref = 0;
    struct plan_node node, child, *pinned = nullptr;
    struct plan_expand params;
    struct plan_physical below;
    bool writes = false;
    CN_TRY(opt_node_read(state->arena, ref, &node));
    bool multi = node.op == PLAN_OP_MULTIWAY_EXPAND;
    if ((!multi && node.op != PLAN_OP_EXPAND && node.op != PLAN_OP_EXPAND_INTO) || node.child_count != 1) return CN_OK;
    CN_TRY(opt_child_node(state, &node, 0, &child_ref, &child));
    if (child.physical == 0) return CN_OK;
    CN_TRY(opt_read(state->arena, child.physical, &below, sizeof below));
    if (!multi) CN_TRY(opt_read(state->arena, node.params, &params, sizeof params));
    // Labels and cycle intersections can severely underestimate the input. Let observed seeks decide there.
    const uint32_t cost = !multi && params.far_tag ? 4 * OPT_ADJ_SEEKS : OPT_ADJ_SEEKS;
    if (node.op == PLAN_OP_EXPAND && !params.far_label && below.card.est * cost < (double)state->rels_all) return CN_OK;
    CN_TRY(opt_root_writes(state, &writes));
    if (writes) return CN_OK;
    uint64_t after = (uint64_t)state->rels_all / OPT_ADJ_SHARE;
    if (multi) {
        struct plan_multiway_expand ranges;
        CN_TRY(opt_read(state->arena, node.params, &ranges, sizeof ranges));
        ranges.adj_min_rows = 1;
        CN_TRY(opt_new(state->arena, &ranges, sizeof ranges, &params_ref));
    } else {
        if (params.flags & PLAN_PARAM_ADJACENCY) return CN_OK;
        params.flags |= PLAN_PARAM_ADJACENCY;
        params.adj_after = after * OPT_ADJ_SEEKS / cost;
        CN_TRY(opt_new(state->arena, &params, sizeof params, &params_ref));
    }
    CN_TRY(plan_node_pin(state->arena, ref, &pinned));
    pinned->params = params_ref;
    plan_node_unpin(state->arena, ref);
    return CN_OK;
}

/* A Filter right above a HashJoin without a predicate becomes the join's predicate: the same test on the same pairs,
 * made on the open row before it is kept instead of on a row already copied out. parent is the join's parent entry;
 * the join takes the Filter's place in the plan. */
cn_status opt_join_filter(struct opt_state *state, uint64_t parent, plan_ref join_ref)
{
    plan_ref rec_ref = 0, params_ref = 0;
    struct opt_rec rec;
    struct plan_node node, join, *pinned = nullptr;
    struct plan_filter filter;
    struct plan_join params;
    if (parent == UINT64_MAX) return CN_OK;
    CN_TRY(opt_rec_get(state, parent, &rec_ref, &rec));
    CN_TRY(opt_node_read(state->arena, rec.node, &node));
    CN_TRY(opt_node_read(state->arena, join_ref, &join));
    if (node.op != PLAN_OP_FILTER || node.child_count != 1 || opt_writes(&node) || opt_writes(&join)) return CN_OK;
    if (join.op != PLAN_OP_HASH_JOIN || join.join_kind != PLAN_JOIN_INNER) return CN_OK;
    CN_TRY(opt_read(state->arena, node.params, &filter, sizeof filter));
    CN_TRY(opt_read(state->arena, join.params, &params, sizeof params));
    if (filter.predicate == 0 || params.predicate != 0) return CN_OK;
    params.predicate = filter.predicate;
    CN_TRY(opt_new(state->arena, &params, sizeof params, &params_ref));
    join.params = params_ref;
    CN_TRY(plan_node_pin(state->arena, rec.node, &pinned));
    *pinned = join;
    plan_node_unpin(state->arena, rec.node);
    return CN_OK;
}

/* Whether the item counts the rows of an Expand that binds the columns to and rel: a count of every row, or of one of
 * those columns, which a mandatory Expand always fills. */
static cn_status opt_item_counts(struct opt_state *state, const struct plan_agg_item *item, uint32_t to, uint32_t rel,
                                 bool *counts)
{
    uint64_t n_args = 0;
    const struct func_entry *entry = exec_func_get(state->funcs, item->func);
    *counts = false;
    if (entry == nullptr || item->distinct != 0 || item->order_by != 0 || item->filter != 0) return CN_OK;
    const uint8_t kind = exec_agg_counts(entry);
    CN_TRY(plan_list_count(state->arena, item->args, &n_args));
    if (!kind && n_args == 1 && exec_agg_integer_sum(entry)) {
        plan_ref arg;
        bool found;
        int64_t value;
        CN_TRY(plan_list_get(state->arena, item->args, 0, &arg));
        CN_TRY(opt_const_int(state, arg, &value, &found));
        *counts = found && value == 1;
        return CN_OK;
    }
    if (kind == 0 || n_args > 1) return CN_OK;
    if (n_args == 1) {
        plan_ref arg = 0;
        struct plan_expr expr;
        CN_TRY(plan_list_get(state->arena, item->args, 0, &arg));
        CN_TRY(opt_read(state->arena, arg, &expr, sizeof expr));
        if (expr.kind != PLAN_EXPR_COLUMN) return CN_OK;
        if (kind == EXEC_COUNTS_VALUES && expr.arg != to && expr.arg != rel) return CN_OK;
    }
    *counts = true;
    return CN_OK;
}

/* The other columns of a UniqueRels above an Expand, as the Expand's unique list: *fits when the UniqueRels lists the
 * Expand's relationship and, besides it, at most PLAN_EXPAND_UNIQUE_MAX input columns that each hold one relationship
 * or null. */
static cn_status opt_unique_list(struct opt_state *state, const struct plan_node *unique,
                                 const struct plan_node *expand, uint32_t rel_col, plan_ref *list, bool *fits)
{
    plan_ref input_ref = 0;
    struct plan_node input;
    struct plan_unique_rels params;
    uint64_t width = 0, n_cols = 0, kept = 0;
    bool has_rel = false;
    *fits = false;
    CN_TRY(opt_read(state->arena, unique->params, &params, sizeof params));
    CN_TRY(opt_child_node(state, expand, 0, &input_ref, &input));
    CN_TRY(plan_list_count(state->arena, input.columns, &width));
    CN_TRY(plan_list_count(state->arena, params.columns, &n_cols));
    for (uint64_t at = 0; at < n_cols; at++) {
        uint64_t col = 0;
        plan_ref column_ref = 0;
        struct plan_column column;
        CN_TRY(plan_list_get(state->arena, params.columns, at, &col));
        if (col == rel_col) {
            has_rel = true;
            continue;
        }
        if (col >= width || ++kept > PLAN_EXPAND_UNIQUE_MAX) return CN_OK;
        CN_TRY(plan_list_get(state->arena, input.columns, col, &column_ref));
        CN_TRY(opt_read(state->arena, column_ref, &column, sizeof column));
        if (column.kind != PLAN_COL_RELATIONSHIP || column.type.tags != 1u << FMT_TAG_RELATIONSHIP) return CN_OK;
        CN_TRY(plan_list_append(state->arena, list, col));
    }
    *fits = has_rel;
    return CN_OK;
}

/* The Aggregate's items as sums of column col, when each counts the rows of a source that binds the columns to and
 * rel and never leaves them null; *fits false otherwise. */
static cn_status opt_count_items(struct opt_state *state, plan_ref functions, uint32_t to, uint32_t rel, uint64_t col,
                                 bool optional, plan_ref *items, bool *fits)
{
    plan_ref arg = 0, matched = 0;
    uint64_t n_items = 0;
    const struct func_entry *sum = exec_agg_row_sum();
    *fits = false;
    CN_TRY(plan_list_count(state->arena, functions, &n_items));
    CN_TRY(opt_expr_make(state->arena, PLAN_EXPR_COLUMN, 0, col, nullptr, 0, &arg));
    if (optional) CN_TRY(opt_expr_make(state->arena, PLAN_EXPR_COLUMN, 0, col + 1, nullptr, 0, &matched));
    for (uint64_t at = 0; at < n_items; at++) {
        plan_ref item_ref = 0;
        struct plan_agg_item item;
        bool counts = false;
        CN_TRY(plan_list_get(state->arena, functions, at, &item_ref));
        CN_TRY(opt_read(state->arena, item_ref, &item, sizeof item));
        CN_TRY(opt_item_counts(state, &item, to, rel, &counts));
        if (!counts) return CN_OK;
        const bool bound = optional && item.args &&
                           exec_agg_counts(exec_func_get(state->funcs, item.func)) == EXEC_COUNTS_VALUES;
        item.func = exec_func_id(state->funcs, sum);
        item.args = 0;
        CN_TRY(plan_list_append(state->arena, &item.args, bound ? matched : arg));
        CN_TRY(opt_new(state->arena, &item, sizeof item, &item_ref));
        CN_TRY(plan_list_append(state->arena, items, item_ref));
    }
    *fits = n_items != 0;
    return CN_OK;
}

/* Puts a copy of source with params under the Aggregate at ref, whose items become items; the copy's columns are
 * columns and then one integer column, the count. The copy is a node of its own and the Aggregate changes in one
 * write, so a pass cut short leaves the plan as it was. */
static cn_status opt_count_install(struct opt_state *state, plan_ref ref, struct plan_aggregate agg, plan_ref items,
                                   const struct plan_node *source, plan_ref params, plan_ref columns)
{
    plan_ref made = 0, column_ref = 0, children = 0, agg_ref = 0;
    struct plan_node *pinned = nullptr;
    const struct plan_column column = {.type = {.tags = 1u << FMT_TAG_INTEGER}, .kind = PLAN_COL_VALUE};
    CN_TRY(opt_new(state->arena, &column, sizeof column, &column_ref));
    CN_TRY(plan_list_append(state->arena, &columns, column_ref));
    agg.functions = items;
    CN_TRY(opt_new(state->arena, &agg, sizeof agg, &agg_ref));
    CN_TRY(plan_node_new(state->arena, source->op, &made));
    CN_TRY(plan_node_pin(state->arena, made, &pinned));
    *pinned = *source;
    pinned->params = params;
    pinned->columns = columns;
    plan_node_unpin(state->arena, made);
    CN_TRY(plan_list_append(state->arena, &children, made));
    CN_TRY(plan_node_pin(state->arena, ref, &pinned));
    pinned->params = agg_ref;
    pinned->children = children;
    plan_node_unpin(state->arena, ref);
    return CN_OK;
}

/* A count over a node Scan of every node or of one label, in a statement that writes nothing: the Scan gives the
 * number the store keeps for it (plan_scan.count). */
static cn_status opt_count_scan(struct opt_state *state, plan_ref ref, const struct plan_aggregate *agg,
                                const struct plan_node *scan)
{
    struct plan_scan params;
    plan_ref items = 0, params_ref = 0;
    bool fits = false, writes = false;
    if (scan->child_count != 0 || opt_writes(scan)) return CN_OK;
    CN_TRY(opt_read(state->arena, scan->params, &params, sizeof params));
    if (params.element != PLAN_ELEMENT_NODE || params.count != 0 || params.predicate != 0 || params.props != 0 ||
        params.quad != 0 || params.dataset != 0)
        return CN_OK;
    if (params.labels != 0) {
        struct plan_expr label;
        CN_TRY(opt_read(state->arena, params.labels, &label, sizeof label));
        if (label.kind != PLAN_EXPR_LABEL) return CN_OK;
    }
    CN_TRY(opt_root_writes(state, &writes));
    if (writes) return CN_OK;
    CN_TRY(opt_count_items(state, agg->functions, params.out_col, PLAN_COL_NONE, 0, false, &items, &fits));
    if (!fits) return CN_OK;
    params.count = 1;
    params.out_col = 0;
    CN_TRY(opt_new(state->arena, &params, sizeof params, &params_ref));
    return opt_count_install(state, ref, *agg, items, scan, params_ref, 0);
}

/* A count of every row over an inner HashJoin: the join counts its pairs (plan_join.count) in a column after the
 * pair's, and still makes the pairs that its key bytes and the predicate's fixed values cannot decide. */
static cn_status opt_count_join(struct opt_state *state, plan_ref ref, const struct plan_aggregate *agg,
                                const struct plan_node *join)
{
    struct plan_join params;
    plan_ref items = 0, params_ref = 0, columns = 0;
    uint64_t width = 0;
    bool fits = false;
    if (join->join_kind != PLAN_JOIN_INNER || join->child_count != 2 || opt_writes(join)) return CN_OK;
    CN_TRY(opt_read(state->arena, join->params, &params, sizeof params));
    CN_TRY(plan_list_count(state->arena, join->columns, &width));
    if (params.count != 0 || width + 1 >= EXEC_COLS_MAX) return CN_OK;
    CN_TRY(opt_count_items(state, agg->functions, PLAN_COL_NONE, PLAN_COL_NONE, width, false, &items, &fits));
    if (!fits) return CN_OK;
    for (uint64_t at = 0; at < width; at++) {
        plan_ref column = 0;
        CN_TRY(plan_list_get(state->arena, join->columns, at, &column));
        CN_TRY(plan_list_append(state->arena, &columns, column));
    }
    params.count = 1;
    CN_TRY(opt_new(state->arena, &params, sizeof params, &params_ref));
    return opt_count_install(state, ref, *agg, items, join, params_ref, columns);
}

/* A Project whose items all read a column only reorders or selects its child's columns, so it keeps the child's rows:
 * below becomes the child when that is the case. */
static cn_status opt_pure_project(struct opt_state *state, struct plan_node *below, plan_ref *below_ref)
{
    struct plan_project params;
    uint64_t n_items = 0;
    bool pure = true;
    if (below->op != PLAN_OP_PROJECT || below->child_count != 1) return CN_OK;
    CN_TRY(opt_read(state->arena, below->params, &params, sizeof params));
    CN_TRY(plan_list_count(state->arena, params.items, &n_items));
    for (uint64_t at = 0; pure && at < n_items; at++) {
        plan_ref item = 0;
        struct plan_expr expr;
        CN_TRY(plan_list_get(state->arena, params.items, at, &item));
        CN_TRY(opt_read(state->arena, item, &expr, sizeof expr));
        pure = expr.kind == PLAN_EXPR_COLUMN;
    }
    if (pure) CN_TRY(opt_child_node(state, below, 0, below_ref, below));
    return CN_OK;
}

/* A scan emits each start once. For two equal directed types only a self-loop can reuse
 * the first relationship. Leave all other uniqueness and midpoint tests in the row plan. */
static cn_status opt_count_pair(struct opt_state *state, struct plan_node *expand, struct plan_expand *last)
{
    if (!last->unique || !last->types || last->direction == PLAN_DIR_BOTH || !(last->flags & PLAN_PARAM_ADJACENCY))
        return CN_OK;
    struct plan_node first, scan;
    struct plan_expand edge;
    plan_ref child = 0, col = 0;
    uint64_t n = 0;
    CN_TRY(opt_child_node(state, expand, 0, &child, &first));
    if (first.op != PLAN_OP_EXPAND || first.child_count != 1) return CN_OK;
    CN_TRY(opt_read(state->arena, first.params, &edge, sizeof edge));
    if (!edge.types || edge.where || edge.graph != last->graph || edge.direction != last->direction ||
        edge.to_col != last->from_col || !(edge.flags & PLAN_PARAM_ADJACENCY) ||
        (edge.flags & (PLAN_PARAM_OPTIONAL | PLAN_PARAM_TO_BOUND | PLAN_PARAM_COUNT))) return CN_OK;
    CN_TRY(plan_list_count(state->arena, last->unique, &n));
    if (n != 1) return CN_OK;
    CN_TRY(plan_list_get(state->arena, last->unique, 0, &col));
    if (col != edge.rel_col) return CN_OK;
    CN_TRY(opt_child_node(state, &first, 0, &child, &scan));
    if (scan.op != PLAN_OP_SCAN || scan.child_count) return CN_OK;
    struct plan_scan input;
    CN_TRY(opt_read(state->arena, scan.params, &input, sizeof input));
    if (input.element != PLAN_ELEMENT_NODE || input.count || input.out_col != edge.from_col ||
        input.graph != edge.graph || input.predicate || input.props) return CN_OK;
    struct plan_expr a, b;
    uint64_t left, right;
    CN_TRY(opt_read(state->arena, edge.types, &a, sizeof a));
    CN_TRY(opt_read(state->arena, last->types, &b, sizeof b));
    if (a.kind != PLAN_EXPR_LABEL || b.kind != PLAN_EXPR_LABEL) return CN_OK;
    CN_TRY(opt_id_of(state, &a, &left));
    CN_TRY(opt_id_of(state, &b, &right));
    if (left == PLAN_ID_ANY || left != right) return CN_OK;
    if (edge.far_label) {
        if (!input.labels || !last->far_label) return CN_OK;
        const plan_ref labels[] = {input.labels, edge.far_label, last->far_label};
        uint64_t id = 0;
        for (uint32_t i = 0; i < 3; i++) {
            struct plan_expr label;
            uint64_t current;
            CN_TRY(opt_read(state->arena, labels[i], &label, sizeof label));
            if (label.kind != PLAN_EXPR_LABEL) return CN_OK;
            CN_TRY(opt_id_of(state, &label, &current));
            if (current == PLAN_ID_ANY || (i && current != id)) return CN_OK;
            id = current;
        }
        last->flags |= PLAN_PARAM_PAIR_SAME_LABEL;
    }
    expand->children = first.children;
    last->from_col = edge.from_col;
    last->flags |= PLAN_PARAM_COUNT_PAIR;
    last->unique = 0;
    return CN_OK;
}

/* After the finishing pass (10-operators.md, Expand, Scan and HashJoin): an Aggregate without keys whose items all
 * count the rows of the operator right below it takes the count in place of the rows. Over an Expand, or over a
 * UniqueRels of relationship columns above one, the Expand under PLAN_PARAM_COUNT gives one integer column, the items
 * become sums of it, and the UniqueRels becomes the Expand's unique list. */
cn_status opt_count_rows(struct opt_state *state, plan_ref ref)
{
    struct plan_node node, below, expand;
    struct plan_aggregate agg;
    struct plan_expand params;
    plan_ref below_ref = 0, expand_ref = 0, items = 0, params_ref = 0;
    uint64_t n_keys = 0;
    bool fits = false;
    CN_TRY(opt_node_read(state->arena, ref, &node));
    if (state->funcs == nullptr || node.op != PLAN_OP_AGGREGATE || node.child_count != 1 || opt_writes(&node))
        return CN_OK;
    CN_TRY(opt_read(state->arena, node.params, &agg, sizeof agg));
    CN_TRY(plan_list_count(state->arena, agg.keys, &n_keys));
    if (n_keys != 0) return CN_OK;
    CN_TRY(opt_child_node(state, &node, 0, &below_ref, &below));
    // A column-only Project preserves row counts but may renumber an Expand's columns.
    struct plan_node under = below;
    plan_ref under_ref = below_ref;
    CN_TRY(opt_pure_project(state, &under, &under_ref));
    if (under.op == PLAN_OP_SCAN) return opt_count_scan(state, ref, &agg, &under);
    if (under.op == PLAN_OP_HASH_JOIN) return opt_count_join(state, ref, &agg, &under);
    const bool projected = below.op == PLAN_OP_PROJECT && under.op == PLAN_OP_EXPAND;
    expand = projected ? under : below;
    expand_ref = projected ? under_ref : below_ref;
    const bool sources = below.op == PLAN_OP_HASH_DISTINCT;
    uint64_t source_col = 0;
    if (sources) {
        struct plan_project project;
        struct plan_expr expr;
        uint64_t n = 0;
        plan_ref arg = 0;
        if (below.child_count != 1 || below.params || opt_writes(&below)) return CN_OK;
        CN_TRY(opt_child_node(state, &below, 0, &expand_ref, &expand));
        if (expand.op != PLAN_OP_PROJECT || expand.child_count != 1 || opt_writes(&expand)) return CN_OK;
        CN_TRY(opt_read(state->arena, expand.params, &project, sizeof project));
        CN_TRY(plan_list_count(state->arena, project.items, &n));
        if (n != 1) return CN_OK;
        CN_TRY(plan_list_get(state->arena, project.items, 0, &arg));
        CN_TRY(opt_read(state->arena, arg, &expr, sizeof expr));
        if (expr.kind != PLAN_EXPR_COLUMN) return CN_OK;
        source_col = expr.arg;
        CN_TRY(opt_child_node(state, &expand, 0, &expand_ref, &expand));
    }
    if (below.op == PLAN_OP_UNIQUE_RELS) {
        if (below.child_count != 1 || opt_writes(&below)) return CN_OK;
        CN_TRY(opt_child_node(state, &below, 0, &expand_ref, &expand));
    }
    if (expand.op != PLAN_OP_EXPAND || expand.child_count != 1 || opt_writes(&expand)) return CN_OK;
    CN_TRY(opt_read(state->arena, expand.params, &params, sizeof params));
    const bool optional = (params.flags & PLAN_PARAM_OPTIONAL) != 0;
    if ((params.flags & (PLAN_PARAM_TO_BOUND | PLAN_PARAM_COUNT)) || (params.where && !params.far_tag))
        return CN_OK;
    if (optional || params.where || sources) {
        if (params.direction == PLAN_DIR_BOTH || below.op == PLAN_OP_UNIQUE_RELS ||
            !(params.flags & PLAN_PARAM_ADJACENCY)) return CN_OK;
        if (sources) {
            struct plan_node scan;
            struct plan_scan input;
            plan_ref child = 0;
            if (optional || source_col != params.from_col) return CN_OK;
            CN_TRY(opt_child_node(state, &expand, 0, &child, &scan));
            if (scan.op != PLAN_OP_SCAN || scan.child_count || opt_writes(&scan)) return CN_OK;
            CN_TRY(opt_read(state->arena, scan.params, &input, sizeof input));
            if (input.element != PLAN_ELEMENT_NODE || input.graph != params.graph ||
                input.out_col != source_col || input.count) return CN_OK;
            params.count_sources = 1;
        }
    }
    params.unique = 0;
    if (below.op == PLAN_OP_UNIQUE_RELS) {
        CN_TRY(opt_unique_list(state, &below, &expand, params.rel_col, &params.unique, &fits));
        if (!fits) return CN_OK;
    }
    CN_TRY(opt_count_items(state, agg.functions, sources ? 0 : projected ? PLAN_COL_NONE : params.to_col,
                           sources ? 0 : projected ? PLAN_COL_NONE : params.rel_col,
                           0, optional, &items, &fits));
    if (!fits) return CN_OK;
    if (!optional && !sources && !params.where && !params.unique && !params.far_label && params.direction != PLAN_DIR_BOTH) {
        struct plan_node scan;
        plan_ref scan_ref = 0;
        CN_TRY(opt_child_node(state, &expand, 0, &scan_ref, &scan));
        if (scan.op == PLAN_OP_SCAN && !scan.child_count && !opt_writes(&scan)) {
            struct plan_scan input;
            CN_TRY(opt_read(state->arena, scan.params, &input, sizeof input));
            bool simple = true, writes = false;
            if (params.types) {
                struct plan_expr type;
                CN_TRY(opt_read(state->arena, params.types, &type, sizeof type));
                simple = type.kind == PLAN_EXPR_LABEL;
            }
            if (simple && input.element == PLAN_ELEMENT_NODE && input.graph == params.graph &&
                input.out_col == params.from_col && !input.labels && !input.predicate && !input.props &&
                !input.count && !input.dataset && !input.quad) {
                CN_TRY(opt_root_writes(state, &writes));
                if (!writes) {
                    const struct plan_scan edges = {.element = PLAN_ELEMENT_RELATIONSHIP, .count = 1,
                                                    .graph = params.graph, .labels = params.types};
                    CN_TRY(opt_new(state->arena, &edges, sizeof edges, &params_ref));
                    return opt_count_install(state, ref, agg, items, &scan, params_ref, 0);
                }
            }
        }
    }
    CN_TRY(opt_count_pair(state, &expand, &params));
    params.flags |= PLAN_PARAM_COUNT;
    params.to_col = 0;
    params.rel_col = PLAN_COL_NONE;
    CN_TRY(opt_new(state->arena, &params, sizeof params, &params_ref));
    plan_ref columns = 0;
    if (optional) {
        const struct plan_column rows = {.type = {.tags = 1u << FMT_TAG_INTEGER}, .kind = PLAN_COL_VALUE};
        plan_ref column;
        CN_TRY(opt_new(state->arena, &rows, sizeof rows, &column));
        CN_TRY(plan_list_append(state->arena, &columns, column));
    }
    return opt_count_install(state, ref, agg, items, &expand, params_ref, columns);
}

cn_status opt_rewrite_one(struct opt_state *state, uint8_t rule, uint64_t index)
{
    plan_ref rec_ref = 0;
    struct opt_rec rec;
    struct plan_node node;
    CN_TRY(opt_rec_get(state, index, &rec_ref, &rec));
    CN_TRY(opt_node_read(state->arena, rec.node, &node));
    switch (rule) {
    case OPT_RULE_PUSHDOWN: return opt_pushdown(state, rec.node, &node);
    case OPT_RULE_LIMIT: return opt_limit(state, rec.node, &node);
    case OPT_RULE_SEEK: return opt_seek(state, rec.node, &node);
    case OPT_RULE_OPTIONAL: return opt_optional(state, rec.node, &node);
    default: return CN_OK;
    }
}
