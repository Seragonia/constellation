/* The working copy of the logical plan and the logical-to-logical rewrites over it, in the table order of
 * 14-optimizer.md, each over the whole plan in every pass. A rewrite changes nodes in place: the parent's child list
 * keeps naming the same node, and new parameter records replace shared ones. */
#include "opt_internal.h"

#include <math.h>
#include <string.h>

/* The catalog's indexes, read once per compile. A Seek names an index or a uniqueness or key constraint, which keeps
 * KS_KEY entries too, by its catalog id. Full-text and vector indexes are kept apart: the writes that change them name
 * them for exec. */
static cn_status opt_index_add(struct opt_state *state, plan_ref *list, const struct cat_index *decl, bool unique)
{
    struct opt_index index = {.id = decl->id,
                              .key_index = decl->key_index,
                              .label = decl->label,
                              .n_props = decl->n_props,
                              .element = decl->element,
                              .unique = unique};
    plan_ref ref = 0;
    memcpy(index.props, decl->props, sizeof index.props);
    CN_TRY(plan_arena_new(state->arena, &index, sizeof index, &ref));
    return plan_list_append(state->arena, list, ref);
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
        struct cat_index decl;
        bool unique = false;
        if (entry.kind == CAT_INDEX || entry.kind == CAT_FT_INDEX || entry.kind == CAT_VEC_INDEX) {
            CN_TRY(store_cat_index_decode(&entry, &decl));
            if (decl.index_kind != CAT_INDEX_VALUE) {
                CN_TRY(opt_index_add(state, &state->maintained, &decl, false));
                continue;
            }
        } else if (entry.kind == CAT_CONSTRAINT) {
            struct cat_constraint rule;
            CN_TRY(store_cat_constraint_decode(&entry, &rule));
            unique = rule.kind == CAT_CONSTRAINT_UNIQUE || rule.kind == CAT_CONSTRAINT_NODE_KEY;
            if (!unique) continue;
            decl = (struct cat_index){.id = rule.id,
                                      .label = rule.label,
                                      .key_index = rule.key_index,
                                      .element = rule.element,
                                      .n_props = rule.n_props};
            memcpy(decl.props, rule.props, sizeof decl.props);
        } else {
            continue;
        }
        if (decl.key_index != 0) CN_TRY(opt_index_add(state, &state->indexes, &decl, unique));
    }
    return CN_OK;
}

/* A node with the fields of src and both effect sets, but no children and no physical record. */
static cn_status opt_twin(struct opt_state *state, const struct plan_node *src, plan_ref *out)
{
    struct plan_node twin = *src;
    twin.children = 0;
    twin.child_count = 0;
    twin.physical = 0;
    twin.reads = (struct plan_effects){0};
    twin.writes = (struct plan_effects){0};
    CN_TRY(plan_arena_new(state->arena, &twin, sizeof twin, out));
    return opt_effects_copy(state->arena, src, *out);
}

static bool opt_index_has(const struct opt_index *index, uint64_t prop)
{
    for (uint32_t slot = 0; slot < index->n_props; slot++)
        if (index->props[slot] == prop) return true;
    return false;
}

/* Whether a write of written can change the contents of a full-text or vector index. */
static bool opt_maintains(const struct plan_effect *written, const struct opt_index *index)
{
    bool wild = written->id == PLAN_ID_ANY;
    switch (written->kind) {
    case PLAN_EFFECT_PROP_KEY: return wild || opt_index_has(index, written->id);
    case PLAN_EFFECT_LABEL: return index->element == CAT_ELEM_NODE && (wild || written->id == index->label);
    case PLAN_EFFECT_NODE_EXISTENCE: return index->element == CAT_ELEM_NODE;
    case PLAN_EFFECT_REL_EXISTENCE: return index->element == CAT_ELEM_REL;
    case PLAN_EFFECT_ANY: return true;
    default: return false;
    }
}

/* lang declares a property write as (PROP_KEY, k), while a Seek reads (INDEX, id). The write therefore also names every
 * index on k, so that the Eager pass sees the two meet. exec registers the full-text and vector indexes that a write
 * names, so each one that the write can change is named once by its id: (INDEX, ANY) names none to register. */
static cn_status opt_index_writes(struct opt_state *state, const struct plan_node *node, plan_ref copy)
{
    uint64_t n = 0;
    const plan_ref lists[2] = {state->indexes, state->maintained};
    CN_TRY(plan_effect_count(state->arena, &node->writes, &n));
    for (uint64_t at = 0; at < n; at++) {
        struct plan_effect written;
        CN_TRY(plan_effect_at(state->arena, &node->writes, at, &written));
        if (written.kind == PLAN_EFFECT_PROP_KEY && written.id == PLAN_ID_ANY)
            CN_TRY(plan_effect_add(state->arena, copy, true, PLAN_EFFECT_INDEX, PLAN_ID_ANY));
    }
    for (uint32_t which = 0; which < 2; which++) {
        uint64_t n_indexes = 0;
        CN_TRY(plan_list_count(state->arena, lists[which], &n_indexes));
        for (uint64_t slot = 0; slot < n_indexes; slot++) {
            plan_ref ref = 0;
            struct opt_index index;
            bool changes = false;
            CN_TRY(plan_list_get(state->arena, lists[which], slot, &ref));
            CN_TRY(plan_arena_read(state->arena, ref, &index, sizeof index));
            for (uint64_t at = 0; at < n && !changes; at++) {
                struct plan_effect written;
                CN_TRY(plan_effect_at(state->arena, &node->writes, at, &written));
                changes = which == 1 ? opt_maintains(&written, &index)
                                     : written.kind == PLAN_EFFECT_PROP_KEY && opt_index_has(&index, written.id);
            }
            if (changes) CN_TRY(plan_effect_add(state->arena, copy, true, PLAN_EFFECT_INDEX, index.id));
        }
    }
    return CN_OK;
}

/* An operator of this kind over child, with params and columns. */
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

/* Whether no two input rows of the Aggregate share a group. This holds when a key is the column that an Unwind of
 * range() adds over an Argument without columns. That Argument gives one row at the top, or one per outer row in an
 * Apply, where the id of the outer row leads the keys. */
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
    CN_TRY(plan_arena_read(state->arena, unwind.params, &params, sizeof params));
    CN_TRY(plan_arena_read(state->arena, params.list, &list, sizeof list));
    if (list.kind != PLAN_EXPR_CALL || list.arg > UINT32_MAX) return CN_OK;
    const struct func_entry *entry = exec_func_get(state->funcs, (uint32_t)list.arg);
    if (entry == nullptr || entry->kind != FUNC_SCALAR || entry->name_len != 5 || memcmp(entry->name, "range", 5) != 0)
        return CN_OK;
    CN_TRY(plan_list_count(state->arena, keys, &n_keys));
    for (uint64_t k = 0; k < n_keys && !*single; k++) {
        plan_ref ref = 0;
        struct plan_expr key;
        CN_TRY(plan_list_get(state->arena, keys, k, &ref));
        CN_TRY(plan_arena_read(state->arena, ref, &key, sizeof key));
        *single = key.kind == PLAN_EXPR_COLUMN && key.arg == params.out_col;
    }
    return CN_OK;
}

/* An Aggregate reads the rows of each group together, and the values of a DISTINCT or ordered item in order
 * (10-operators.md). Its input therefore goes through an AggFanout and a combining Sort on every column before STATE.
 * An Aggregate with no key and no such item, or whose groups are one row each, streams over its input. */
static cn_status opt_agg_input(struct opt_state *state, const struct plan_node *agg, plan_ref *input)
{
    struct plan_aggregate params;
    struct plan_sort sort = {.combine = agg->params};
    uint64_t n_keys = 0, n_items = 0;
    plan_ref columns = 0;
    CN_TRY(plan_arena_read(state->arena, agg->params, &params, sizeof params));
    CN_TRY(plan_list_count(state->arena, params.keys, &n_keys));
    CN_TRY(plan_list_count(state->arena, params.functions, &n_items));
    bool ordered = false;
    for (uint64_t at = 0; at < n_items; at++) {
        plan_ref ref = 0;
        struct plan_agg_item item;
        CN_TRY(plan_list_get(state->arena, params.functions, at, &ref));
        CN_TRY(plan_arena_read(state->arena, ref, &item, sizeof item));
        ordered = ordered || item.distinct != 0;
    }
    if (n_keys == 0 && !ordered) return CN_OK;
    bool single = false;
    if (!ordered) CN_TRY(opt_groups_single(state, params.keys, *input, &single));
    if (single) return CN_OK;
    for (uint64_t col = 0; col < n_keys + PLAN_FANOUT_COLUMNS; col++) {
        plan_ref ref = 0;
        if (col < n_keys + PLAN_FANOUT_STATE) {
            struct plan_sort_key key = {0};
            /* VALUE is a list when there are several arguments, and a SPARQL sort key cannot hold a list. It orders
             * rows only for a DISTINCT or ORDER BY item, so otherwise its key slot repeats ORDINAL, which is a key
             * already. */
            uint64_t key_col = col == n_keys + PLAN_FANOUT_VALUE && !ordered ? n_keys + PLAN_FANOUT_ORDINAL : col;
            CN_TRY(opt_expr_make(state->arena, PLAN_EXPR_COLUMN, 0, key_col, nullptr, 0, &key.expr));
            CN_TRY(plan_arena_new(state->arena, &key, sizeof key, &ref));
            CN_TRY(plan_list_append(state->arena, &sort.keys, ref));
        }
        if (agg->columns == 0) continue; /* a plan without columns keeps none */
        if (col < n_keys) {
            CN_TRY(plan_list_get(state->arena, agg->columns, col, &ref));
        } else {
            const struct plan_column value = {.type = {.tags = PLAN_TYPE_ANY_TAGS, .flags = PLAN_TYPE_NULLABLE},
                                              .group = (uint32_t)n_keys,
                                              .kind = PLAN_COL_VALUE};
            CN_TRY(plan_arena_new(state->arena, &value, sizeof value, &ref));
        }
        CN_TRY(plan_list_append(state->arena, &columns, ref));
    }
    plan_ref sort_ref = 0;
    CN_TRY(plan_arena_new(state->arena, &sort, sizeof sort, &sort_ref));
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
    return plan_arena_write(state->arena, rec_ref, &rec, sizeof rec);
}

/* Whether the plan writes, found once. Rewrites move operators but never add or drop a write, so the answer holds for
 * every rule of every pass. Walking the whole plan for each node would be quadratic. */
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

/* Replaces the node at ref with contents, taking its effects again from the listed sources. */
static cn_status opt_replace(struct opt_state *state, plan_ref ref, struct plan_node contents,
                             const struct plan_node *const *effects, uint32_t n_effects)
{
    contents.reads = (struct plan_effects){0};
    contents.writes = (struct plan_effects){0};
    contents.physical = 0;
    CN_TRY(plan_arena_write(state->arena, ref, &contents, sizeof contents));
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
    CN_TRY(plan_arena_read(aliases->arena, ref, &item, sizeof item));
    *out = item.arg;
    return CN_OK;
}

/* A named path adds path([start, relationships, end]) above the search. Keep a test of the original columns in the
 * search's segment, so that its start can be filtered before the walk. */
static cn_status opt_project_filter(struct opt_state *state, plan_ref ref, const struct plan_node *node,
                                    plan_ref child_ref, const struct plan_node *child)
{
    if (state->funcs == nullptr || child->child_count != 1 || opt_writes(child)) return CN_OK;
    struct plan_node below;
    plan_ref item = 0;
    CN_TRY(opt_child_node(state, child, 0, &item, &below));
    struct plan_project project;
    uint64_t n = 0;
    CN_TRY(plan_arena_read(state->arena, child->params, &project, sizeof project));
    CN_TRY(plan_list_count(state->arena, project.items, &n));
    bool aliases_only = n > 0;
    for (uint64_t i = 0; i < n && aliases_only; i++) {
        struct plan_expr expr;
        CN_TRY(plan_list_get(state->arena, project.items, i, &item));
        CN_TRY(plan_arena_read(state->arena, item, &expr, sizeof expr));
        aliases_only = expr.kind == PLAN_EXPR_COLUMN;
    }
    if (aliases_only) {
        struct aliases aliases = {.arena = state->arena, .items = project.items};
        if (project.keep_input) CN_TRY(plan_list_count(state->arena, below.columns, &aliases.kept));
        const struct opt_col_map map = {.map = original_column, .ctx = &aliases};
        struct plan_filter test;
        struct plan_node moved = *node;
        CN_TRY(plan_arena_read(state->arena, node->params, &test, sizeof test));
        if (test.predicate == 0) return CN_OK;
        CN_TRY(opt_expr_copy(state->arena, test.predicate, &map, &test.predicate));
        CN_TRY(plan_arena_new(state->arena, &test, sizeof test, &moved.params));
        return opt_below_project(state, ref, &moved, child_ref, *child, &below);
    }
    if (below.op != PLAN_OP_PATH_SEARCH) return CN_OK;
    if (!project.keep_input || n != 1) return CN_OK;
    struct plan_expr call, list;
    CN_TRY(plan_list_get(state->arena, project.items, 0, &item));
    CN_TRY(plan_arena_read(state->arena, item, &call, sizeof call));
    if (call.kind != PLAN_EXPR_CALL || call.child_count != 1 || call.arg > UINT32_MAX) return CN_OK;
    const struct func_entry *entry = exec_func_get(state->funcs, (uint32_t)call.arg);
    if (entry == nullptr || entry->kind != FUNC_SCALAR || !(entry->result_types & (1u << FMT_TAG_PATH)) ||
        entry->name_len != 4 || memcmp(entry->name, "path", 4) != 0)
        return CN_OK;
    CN_TRY(plan_list_get(state->arena, call.children, 0, &item));
    CN_TRY(plan_arena_read(state->arena, item, &list, sizeof list));
    if (list.kind != PLAN_EXPR_LIST || list.child_count != 3) return CN_OK;
    struct plan_path_search search;
    plan_ref rel = 0;
    CN_TRY(plan_arena_read(state->arena, below.params, &search, sizeof search));
    CN_TRY(plan_list_count(state->arena, search.bindings, &n));
    if (n != 1) return CN_OK;
    CN_TRY(plan_list_get(state->arena, search.bindings, 0, &rel));
    const uint64_t cols[] = {search.from_col, rel, search.to_col};
    for (uint32_t i = 0; i < 3; i++) {
        struct plan_expr expr;
        CN_TRY(plan_list_get(state->arena, list.children, i, &item));
        CN_TRY(plan_arena_read(state->arena, item, &expr, sizeof expr));
        if (expr.kind != PLAN_EXPR_COLUMN || expr.arg != cols[i]) return CN_OK;
    }
    struct plan_filter filter;
    plan_ref reads = 0;
    uint8_t flags = 0;
    CN_TRY(plan_arena_read(state->arena, node->params, &filter, sizeof filter));
    if (filter.predicate == 0) return CN_OK;
    CN_TRY(opt_expr_scan(state, filter.predicate, &reads, &flags));
    if (flags != 0) return CN_OK;
    CN_TRY(plan_list_count(state->arena, reads, &n));
    for (uint64_t i = 0; i < n; i++) {
        plan_ref col = 0;
        CN_TRY(plan_list_get(state->arena, reads, i, &col));
        if (col > rel && col > search.to_col) return CN_OK;
    }
    return opt_below_project(state, ref, node, child_ref, *child, &below);
}

/* Conjuncts of a Filter just above a Scan which read only the scanned element, cannot fail and are deterministic are
 * evaluated by the Scan, on exactly those rows that the Filter saw: the others see fewer rows. id(n) = value stays, for
 * opt_seek_id. */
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
    CN_TRY(plan_arena_read(state->arena, scan.params, &params, sizeof params));
    CN_TRY(plan_arena_read(state->arena, node->params, &filter, sizeof filter));
    if (params.element == PLAN_ELEMENT_QUAD || filter.predicate == 0) return CN_OK;
    plan_ref items = 0, taken = params.predicate, kept = 0;
    uint64_t n = 0;
    CN_TRY(opt_conjuncts(state, filter.predicate, &items));
    CN_TRY(plan_list_count(state->arena, items, &n));
    for (uint64_t index = 0; index < n; index++) {
        plan_ref item = 0, cols = 0, col = params.out_col, value = 0;
        uint8_t flags = 0;
        uint64_t n_cols = 0, id_col = 0;
        bool by_id = false, each = false;
        CN_TRY(plan_list_get(state->arena, items, index, &item));
        CN_TRY(opt_cond_scan(state, item, &cols, &flags));
        CN_TRY(plan_list_count(state->arena, cols, &n_cols));
        if (n_cols == 1) CN_TRY(plan_list_get(state->arena, cols, 0, &col));
        if (state->cmp_mode <= VAL_CMP_GREMLIN) CN_TRY(opt_id_eq(state, item, &id_col, &value, &each, &by_id));
        const bool moves = flags == 0 && n_cols <= 1 && col == params.out_col && !by_id;
        CN_TRY(opt_and(state, moves ? taken : kept, item, moves ? &taken : &kept));
    }
    if (taken == params.predicate) return CN_OK;
    params.predicate = taken;
    struct plan_node merged = scan;
    merged.columns = node->columns;
    CN_TRY(plan_arena_new(state->arena, &params, sizeof params, &merged.params));
    const struct plan_node *sources[2] = {node, &scan};
    if (kept == 0) return opt_replace(state, ref, merged, sources, 2);
    CN_TRY(opt_replace(state, scan_ref, merged, sources, 2));
    struct plan_node rest = *node;
    filter.predicate = kept;
    CN_TRY(plan_arena_new(state->arena, &filter, sizeof filter, &rest.params));
    return opt_replace(state, ref, rest, sources, 1);
}

/* Limit over Project: the Limit moves below when nothing under the Project writes. Limit over Sort, without ties or
 * skip: TopK. */
static cn_status opt_limit(struct opt_state *state, plan_ref ref, const struct plan_node *node)
{
    if (node->op != PLAN_OP_LIMIT || node->child_count != 1) return CN_OK;
    plan_ref child_ref = 0;
    struct plan_node child;
    struct plan_limit limit;
    CN_TRY(opt_child_node(state, node, 0, &child_ref, &child));
    CN_TRY(plan_arena_read(state->arena, node->params, &limit, sizeof limit));
    if (child.op == PLAN_OP_PROJECT && child.child_count == 1) {
        plan_ref below_ref = 0;
        struct plan_node below;
        bool writes = false;
        CN_TRY(opt_child_node(state, &child, 0, &below_ref, &below));
        CN_TRY(opt_subtree_find(state->arena, below_ref, opt_writes, &writes));
        if (writes) return CN_OK;
        return opt_below_project(state, ref, node, child_ref, child, &below);
    }
    if (child.op != PLAN_OP_SORT || (child.flags & PLAN_NODE_SORT_LIMIT) || limit.skip != 0 || limit.limit == 0)
        return CN_OK;
    struct plan_sort sort;
    CN_TRY(plan_arena_read(state->arena, child.params, &sort, sizeof sort));
    sort.limit = limit.limit;
    struct plan_node top = child;
    top.op = PLAN_OP_TOP_K;
    top.flags = (uint8_t)(child.flags | PLAN_NODE_SORT_LIMIT);
    top.columns = node->columns;
    CN_TRY(plan_arena_new(state->arena, &sort, sizeof sort, &top.params));
    const struct plan_node *sources[2] = {&child, node};
    return opt_replace(state, ref, top, sources, 2);
}

/* What a conjunct asks of a property of the element in a column: to equal a value or an item of a list, to be at or
 * past one end of a range, to start with a string. */
enum : uint8_t { OPT_ASK_NONE, OPT_ASK_EQ, OPT_ASK_EACH, OPT_ASK_LOW, OPT_ASK_HIGH, OPT_ASK_PREFIX, OPT_ASKS };
struct opt_ask {
    plan_ref item; /* the conjunct */
    plan_ref value;
    uint64_t key;
    uint8_t kind;
    bool row_bound; /* the value reads a column */
    uint8_t pad[6];
};

static bool opt_row_value(const struct plan_expr *expr)
{
    return expr->kind == PLAN_EXPR_CONST || expr->kind == PLAN_EXPR_PARAM;
}

/* Whether a Seek may take expr as a key: it reads only columns of the Seek's input, never the sought one, and draws no
 * value. Only a Seek of an index takes one that can fail. */
static cn_status opt_key_value(struct opt_state *state, plan_ref ref, uint32_t out_col, uint8_t allowed,
                               bool *row_bound, bool *ok)
{
    plan_ref cols = 0;
    uint8_t flags = 0;
    uint64_t n = 0;
    CN_TRY(opt_expr_scan(state, ref, &cols, &flags));
    CN_TRY(plan_list_count(state->arena, cols, &n));
    *ok = (flags & ~allowed) == 0;
    *row_bound = *row_bound || n > 0;
    for (uint64_t at = 0; at < n && *ok; at++) {
        plan_ref col = 0;
        CN_TRY(plan_list_get(state->arena, cols, at, &col));
        *ok = col != out_col;
    }
    return CN_OK;
}

/* Whether expr is a list a Seek can compute once per row: a constant, a parameter, or a list of keys. */
static cn_status opt_list_value(struct opt_state *state, const struct plan_expr *expr, uint32_t out_col,
                                uint8_t allowed, bool *row_bound, bool *ok)
{
    *ok = opt_row_value(expr) || expr->kind == PLAN_EXPR_LIST;
    for (uint32_t i = 0; *ok && expr->kind == PLAN_EXPR_LIST && i < expr->child_count; i++) {
        plan_ref item = 0;
        CN_TRY(plan_list_get(state->arena, expr->children, i, &item));
        CN_TRY(opt_key_value(state, item, out_col, allowed, row_bound, ok));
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

/* Whether ref reads a property of the element in col, and its key. */
static cn_status opt_prop_of(struct opt_state *state, const struct plan_expr *prop, uint32_t col, uint64_t *key,
                             bool *match)
{
    struct plan_expr element;
    plan_ref ref = 0;
    *match = false;
    if (prop->kind != PLAN_EXPR_PROP || prop->child_count != 1) return CN_OK;
    CN_TRY(plan_list_get(state->arena, prop->children, 0, &ref));
    CN_TRY(plan_arena_read(state->arena, ref, &element, sizeof element));
    if (element.kind != PLAN_EXPR_COLUMN || element.arg != col) return CN_OK;
    CN_TRY(opt_id_of(state, prop, key));
    *match = *key != PLAN_ID_ANY;
    return CN_OK;
}

/* Either side of a comparison may hold the property. A range is asked only where the mode compares the values of one
 * type group in the order of their Cypher keys. */
static cn_status opt_ask_match(struct opt_state *state, plan_ref ref, uint32_t out_col, struct opt_ask *ask)
{
    struct plan_expr expr, side[2];
    plan_ref sides[2] = {0};
    *ask = (struct opt_ask){.item = ref};
    CN_TRY(plan_arena_read(state->arena, ref, &expr, sizeof expr));
    const bool prefix = opt_starts_with(state, &expr), each = expr.kind == PLAN_EXPR_IN;
    const bool compares = expr.kind == PLAN_EXPR_COMPARE && expr.op != PLAN_CMP_NE;
    if ((!prefix && !each && !compares) || expr.child_count != 2) return CN_OK;
    const bool ordered = state->cmp_mode <= VAL_CMP_CYPHER || state->cmp_mode == VAL_CMP_GREMLIN;
    if (!ordered && !each && expr.op != PLAN_CMP_EQ) return CN_OK;
    for (uint32_t i = 0; i < 2; i++) {
        CN_TRY(plan_list_get(state->arena, expr.children, i, &sides[i]));
        CN_TRY(plan_arena_read(state->arena, sides[i], &side[i], sizeof side[i]));
    }
    for (uint32_t at = 0; at < (compares ? 2u : 1u); at++) {
        bool match = false;
        CN_TRY(opt_prop_of(state, &side[at], out_col, &ask->key, &match));
        ask->row_bound = false;
        if (match && each)
            CN_TRY(opt_list_value(state, &side[1 - at], out_col, OPT_EXPR_MAY_FAIL, &ask->row_bound, &match));
        else if (match)
            CN_TRY(opt_key_value(state, sides[1 - at], out_col, OPT_EXPR_MAY_FAIL, &ask->row_bound, &match));
        if (!match) continue;
        const bool below = expr.op == PLAN_CMP_LT || expr.op == PLAN_CMP_LE;
        ask->value = sides[1 - at];
        ask->kind = prefix                   ? OPT_ASK_PREFIX
                    : each                   ? OPT_ASK_EACH
                    : expr.op == PLAN_CMP_EQ ? OPT_ASK_EQ
                    : below == (at == 0)     ? OPT_ASK_HIGH
                                             : OPT_ASK_LOW;
        return CN_OK;
    }
    return CN_OK;
}

static cn_status opt_access_take(struct opt_state *state, struct opt_access *access, const struct opt_ask *ask)
{
    access->row_bound = access->row_bound || ask->row_bound;
    CN_TRY(plan_list_append(state->arena, &access->seek.keys, ask->value));
    return plan_list_append(state->arena, &access->used, ask->item);
}

/* The index of the label or type that answers the most of the conjuncts: equality on every property of an index first,
 * a unique one before the others, then an item of a list, two ends of a range, a prefix, one end. */
static cn_status opt_access_find(struct opt_state *state, plan_ref conjuncts, uint32_t out_col, uint8_t element,
                                 uint64_t label, struct opt_access *out, bool *found)
{
    uint64_t n = 0, n_asks = 0, n_indexes = 0;
    plan_ref asks = 0;
    uint32_t best = 0;
    CN_TRY(plan_list_count(state->arena, state->indexes, &n_indexes));
    CN_TRY(plan_list_count(state->arena, conjuncts, &n));
    for (uint64_t at = 0; at < n && n_indexes > 0; at++) {
        plan_ref item = 0, ref = 0;
        struct opt_ask ask;
        CN_TRY(plan_list_get(state->arena, conjuncts, at, &item));
        CN_TRY(opt_ask_match(state, item, out_col, &ask));
        if (ask.kind == OPT_ASK_NONE) continue;
        CN_TRY(plan_arena_new(state->arena, &ask, sizeof ask, &ref));
        CN_TRY(plan_list_append(state->arena, &asks, ref));
        n_asks++;
    }
    for (uint64_t slot = 0; slot < n_indexes && n_asks > 0; slot++) {
        struct opt_access access = {.seek = {.keyspace = FMT_KS_KEY}};
        struct opt_ask equal[CAT_PROPS_MAX] = {0}, first[OPT_ASKS] = {0};
        uint32_t n_equal = 0, score = 0;
        plan_ref ref = 0;
        CN_TRY(plan_list_get(state->arena, state->indexes, slot, &ref));
        CN_TRY(plan_arena_read(state->arena, ref, &access.index, sizeof access.index));
        const struct opt_index *index = &access.index;
        if (index->element != element || index->label != label) continue;
        for (uint64_t at = 0; at < n_asks; at++) {
            struct opt_ask ask;
            CN_TRY(plan_list_get(state->arena, asks, at, &ref));
            CN_TRY(plan_arena_read(state->arena, ref, &ask, sizeof ask));
            for (uint32_t prop = 0; prop < index->n_props; prop++) {
                if (index->props[prop] != ask.key) continue;
                if (ask.kind == OPT_ASK_EQ && equal[prop].kind == OPT_ASK_NONE) {
                    equal[prop] = ask;
                    n_equal++;
                } else if (index->n_props == 1 && first[ask.kind].kind == OPT_ASK_NONE) {
                    first[ask.kind] = ask;
                }
            }
        }
        const bool low = first[OPT_ASK_LOW].kind != 0, high = first[OPT_ASK_HIGH].kind != 0;
        if (n_equal == index->n_props)
            score = 4u + n_equal + (index->unique ? CAT_PROPS_MAX : 0);
        else if (first[OPT_ASK_EACH].kind != 0)
            score = 4;
        else if (low && high)
            score = 3;
        else if (first[OPT_ASK_PREFIX].kind != 0)
            score = 2;
        else if (low || high)
            score = 1;
        if (score <= best) continue;
        best = score;
        access.seek.index = index->id;
        if (score > 4) {
            for (uint32_t prop = 0; prop < index->n_props; prop++)
                CN_TRY(opt_access_take(state, &access, &equal[prop]));
        } else if (score == 4) {
            access.flags = PLAN_NODE_SEEK_EACH;
            CN_TRY(opt_access_take(state, &access, &first[OPT_ASK_EACH]));
        } else if (score == 2) {
            access.seek.bounds = PLAN_SEEK_PREFIX;
            CN_TRY(opt_access_take(state, &access, &first[OPT_ASK_PREFIX]));
        } else {
            access.seek.bounds = (uint8_t)((low ? PLAN_SEEK_LOW : 0) | (high ? PLAN_SEEK_HIGH : 0));
            if (low) CN_TRY(opt_access_take(state, &access, &first[OPT_ASK_LOW]));
            if (high) CN_TRY(opt_access_take(state, &access, &first[OPT_ASK_HIGH]));
        }
        *out = access;
    }
    *found = best > 0;
    return CN_OK;
}

/* Elements an access gives for one input row, of rows with the label or type: at most one for a unique key,
 * 1/sqrt(rows) of them for an item of a list, otherwise what the conjuncts select. */
static cn_status opt_access_matches(struct opt_state *state, struct opt_access *access, double rows)
{
    uint64_t n = 0;
    uint8_t stats = 0;
    if (access->flags & PLAN_NODE_SEEK_EACH) {
        access->matches = opt_mul(rows, 1 / sqrt(opt_max(rows, 1)));
        return CN_OK;
    }
    access->matches = rows;
    CN_TRY(plan_list_count(state->arena, access->used, &n));
    for (uint64_t at = 0; at < n; at++) {
        plan_ref item = 0;
        double sel = 1;
        CN_TRY(plan_list_get(state->arena, access->used, at, &item));
        CN_TRY(opt_selectivity(state, item, rows, access->index.element, &stats, &sel));
        access->matches = opt_mul(access->matches, sel);
    }
    if (access->index.unique && access->seek.bounds == 0) access->matches = opt_min(access->matches, 1);
    return CN_OK;
}

/* A descent into the index costs the reading of this many rows in order besides its page. */
enum : uint32_t { OPT_DESCENT_ROWS = 16 };

/* Cost of an access for each input row: a descent, and for each match a read of the property for the Filter: lookups in
 * the key's range of KS_NPROP or KS_EPROP, clustered as seen by ANALYZE. */
static cn_status opt_access_cost(struct opt_state *state, const struct opt_access *access, struct plan_card inputs,
                                 struct opt_cand *out)
{
    const uint8_t element = access->index.element;
    const uint16_t keyspace = element == CAT_ELEM_REL ? FMT_KS_EPROP : FMT_KS_NPROP;
    const uint64_t key = access->index.props[0], subject[3] = {key, element, 0};
    int64_t values = 0;
    struct store_shape props = {0}, keys = {0};
    double cluster = 1;
    CN_TRY(store_stat_estimate(state->txn, state->graph, STAT_PROP_VALUES, subject, &values));
    CN_TRY(store_tree_shape(state->txn, keyspace, state->graph, 0, &props));
    CN_TRY(store_tree_shape(state->txn, FMT_KS_KEY, state->graph, access->index.key_index, &keys));
    CN_TRY(opt_cluster(state, keyspace, key, &cluster));
    const double per_page = props.entries > 0 ? (double)props.pages / (double)props.entries : 1;
    const double leaves = opt_mul(opt_max((double)values, 0), per_page), pages = opt_max((double)keys.pages, 1);
    const double matches = opt_mul(inputs.est, access->matches), most = opt_mul(inputs.upper, access->most);
    struct opt_work work = {.pages_random =
                                opt_add(opt_min(inputs.est, pages), opt_lookup_pages(matches, leaves, cluster)),
                            .qd_eff = OPT_QD_BATCH,
                            .rows = opt_add(matches, opt_mul(inputs.est, OPT_DESCENT_ROWS)),
                            .t_row_us = state->costs->t_row_stream_us};
    out->cost = opt_cost(state->costs, &work);
    work.pages_random = opt_add(opt_min(inputs.upper, pages), opt_lookup_pages(most, leaves, cluster));
    work.rows = opt_add(most, opt_mul(inputs.upper, OPT_DESCENT_ROWS));
    out->upper = opt_cost(state->costs, &work);
    return CN_OK;
}

/* A statement that writes takes the index for its input rows whatever the counts: they do not hold the elements that
 * the rows before made. */
cn_status opt_access_pick(struct opt_state *state, const struct plan_scan *scan, plan_ref conjuncts, uint32_t out_col,
                          const struct plan_card *inputs, struct opt_access *out, struct opt_cand *cost, bool *found)
{
    struct plan_expr labels;
    struct plan_scan whole = *scan;
    struct opt_est est;
    const struct plan_card one = {1, 1, 1};
    uint64_t label = PLAN_ID_ANY;
    *found = false;
    if (scan->labels == 0 || conjuncts == 0 || state->indexes == 0) return CN_OK;
    CN_TRY(plan_arena_read(state->arena, scan->labels, &labels, sizeof labels));
    if (labels.kind == PLAN_EXPR_LABEL) CN_TRY(opt_id_of(state, &labels, &label));
    if (label == PLAN_ID_ANY) return CN_OK;
    CN_TRY(opt_access_find(state, conjuncts, out_col, scan->element, label, out, found));
    if (!*found) return CN_OK;
    whole.predicate = 0;
    CN_TRY(opt_scan_est(state, &whole, &est));
    CN_TRY(opt_access_matches(state, out, est.card.est));
    const bool one_each = out->index.unique && out->seek.bounds == 0 && out->flags == 0;
    out->most = one_each ? 1 : est.card.upper;
    struct opt_cand cands[2] = {{.ordinal = PLAN_OP_SCAN}, {.ordinal = PLAN_OP_SEEK}};
    CN_TRY(opt_access_cost(state, out, inputs != nullptr ? *inputs : one, &cands[1]));
    struct opt_work work = {.bytes_seq = opt_mul(est.pages, FMT_PAGE_SIZE),
                            .rows = est.card.est,
                            .t_row_us = state->costs->t_row_stream_us};
    cands[0].cost = opt_cost(state->costs, &work);
    work.rows = est.card.upper;
    cands[0].upper = opt_cost(state->costs, &work);
    *cost = cands[1];
    if (inputs == nullptr) {
        *found = opt_pick(cands, 2) == 1;
        return CN_OK;
    }
    bool writes = false;
    CN_TRY(opt_root_writes(state, &writes));
    const struct opt_work join = {.rows = opt_add(inputs->est, est.card.est), .t_row_us = state->costs->t_row_sort_us};
    *found = writes || cands[1].cost <= opt_add(cands[0].cost, opt_cost(state->costs, &join));
    return CN_OK;
}

/* Whether ref is id(column), the id function of any language, or elementId(column), over one column. */
static cn_status opt_id_call(struct opt_state *state, plan_ref ref, uint64_t *col, bool *match)
{
    struct plan_expr call, arg;
    plan_ref arg_ref = 0;
    *match = false;
    CN_TRY(plan_arena_read(state->arena, ref, &call, sizeof call));
    if (call.kind != PLAN_EXPR_CALL || call.child_count != 1 || call.arg > UINT32_MAX || state->funcs == nullptr)
        return CN_OK;
    const struct func_entry *entry = exec_func_get(state->funcs, (uint32_t)call.arg);
    const bool id = entry != nullptr && entry->name_len == 2 && memcmp(entry->name, "id", 2) == 0;
    const bool element_id = entry != nullptr && entry->name_len == 9 && memcmp(entry->name, "elementId", 9) == 0;
    if ((!id && !element_id) || entry->kind != FUNC_SCALAR) return CN_OK;
    CN_TRY(plan_list_get(state->arena, call.children, 0, &arg_ref));
    CN_TRY(plan_arena_read(state->arena, arg_ref, &arg, sizeof arg));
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
    return plan_arena_read(state->arena, child, side, sizeof *side);
}

/* A conjunct id(column) = value, either way round, with a constant or a parameter. A Seek takes an integer or an
 * integral float as the id, and the node part of an element id string. A decimal constant is left to the scan. With
 * each set, id(column) IN list also matches, where the list is a constant, a parameter or a list of them, sought item
 * by item. */
cn_status opt_id_eq(struct opt_state *state, plan_ref ref, uint64_t *col, plan_ref *value, bool *each, bool *match)
{
    struct plan_expr expr, side;
    *match = false;
    CN_TRY(plan_arena_read(state->arena, ref, &expr, sizeof expr));
    const bool in = expr.kind == PLAN_EXPR_IN && each != nullptr;
    if ((!in && (expr.kind != PLAN_EXPR_COMPARE || expr.op != PLAN_CMP_EQ)) || expr.child_count != 2) return CN_OK;
    if (each != nullptr) *each = in;
    for (uint32_t slot = 0; slot < (in ? 1u : 2u) && !*match; slot++) {
        plan_ref call = 0;
        bool usable = false;
        CN_TRY(plan_list_get(state->arena, expr.children, slot, &call));
        CN_TRY(plan_list_get(state->arena, expr.children, 1 - slot, value));
        CN_TRY(plan_arena_read(state->arena, *value, &side, sizeof side));
        CN_TRY(opt_id_given(state, &side));
        bool row_bound = false;
        if (in) CN_TRY(opt_list_value(state, &side, PLAN_COL_NONE, 0, &row_bound, &usable));
        usable = usable && !row_bound;
        if (!in && !opt_row_value(&side)) continue;
        if (in && !usable) continue;
        if (!in && side.kind == PLAN_EXPR_CONST) {
            uint8_t tag = 0;
            if (side.aux == 0) continue;
            CN_TRY(plan_arena_read(state->arena, side.arg, &tag, 1));
            if (tag == FMT_TAG_DECIMAL) continue;
        }
        CN_TRY(opt_id_call(state, call, col, match));
    }
    return CN_OK;
}

struct opt_term {
    plan_ref expr;
    plan_ref next; /* the term evaluated after it */
};

/* Appends the conjuncts of pred, nested through ANDs, to out in the order AND evaluates them: one may guard the next.
 */
cn_status opt_conjuncts(struct opt_state *state, plan_ref pred, plan_ref *out)
{
    struct opt_term term = {.expr = pred};
    plan_ref rest = 0;
    CN_TRY(plan_arena_new(state->arena, &term, sizeof term, &rest));
    while (rest != 0) {
        struct plan_expr expr;
        CN_TRY(plan_arena_read(state->arena, rest, &term, sizeof term));
        CN_TRY(plan_arena_read(state->arena, term.expr, &expr, sizeof expr));
        rest = term.next;
        if (expr.kind != PLAN_EXPR_AND) {
            CN_TRY(plan_list_append(state->arena, out, term.expr));
            continue;
        }
        for (uint32_t child = expr.child_count; child > 0; child--) {
            term.next = rest;
            CN_TRY(plan_list_get(state->arena, expr.children, child - 1, &term.expr));
            CN_TRY(plan_arena_new(state->arena, &term, sizeof term, &rest));
        }
    }
    return CN_OK;
}

/* Puts source where the Scan at ref was, under a Filter with predicate if there is one: the Scan's own tests, which
 * cannot fail, still run before any Filter above. */
static cn_status opt_scan_source(struct opt_state *state, plan_ref ref, const struct plan_node *scan,
                                 struct plan_node source, plan_ref predicate, plan_ref *source_ref)
{
    const struct plan_filter own = {.predicate = predicate};
    struct plan_node filter = {.op = PLAN_OP_FILTER, .columns = source.columns, .child_count = 1};
    *source_ref = ref;
    if (predicate != 0) {
        CN_TRY(plan_node_new(state->arena, source.op, source_ref));
        CN_TRY(plan_arena_new(state->arena, &own, sizeof own, &filter.params));
        CN_TRY(plan_list_append(state->arena, &filter.children, *source_ref));
        CN_TRY(opt_replace(state, ref, filter, &scan, 1));
    }
    return opt_replace(state, *source_ref, source, &scan, 1);
}

/* Whether a Filter's conjunct on an input column may run below child. It may when child is a cross product or an
 * expansion, which gives the matches of each input row and raises no error of its own. */
static cn_status opt_passes_below(struct opt_state *state, const struct plan_node *child, bool *passes)
{
    *passes = false;
    if (child->child_count != 1 || opt_writes(child)) return CN_OK;
    if (child->op == PLAN_OP_EXPAND || child->op == PLAN_OP_EXPAND_INTO) {
        struct plan_expand params;
        CN_TRY(plan_arena_read(state->arena, child->params, &params, sizeof params));
        *passes = !(params.flags & PLAN_PARAM_OPTIONAL);
    } else if (child->op == PLAN_OP_SCAN) {
        struct plan_scan params;
        CN_TRY(plan_arena_read(state->arena, child->params, &params, sizeof params));
        *passes = params.element == PLAN_ELEMENT_NODE && params.dataset == 0;
    }
    return CN_OK;
}

/* A conjunct on an id(n) = value node of the Scan below becomes, for each input row (when it has a child), a Seek to
 * that node in KS_NODE. The Scan's labels and predicate are tested right above it. A conjunct on a node of
 * the input of the Scan or expansion below becomes a Filter under it. The next pass through meets the Filter. id(n) of
 * a node cannot fail, so it can run against rows that the operator above would have dropped. */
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
    CN_TRY(plan_arena_read(state->arena, node->params, &filter, sizeof filter));
    if (filter.predicate == 0 || opt_writes(&child)) return CN_OK;
    CN_TRY(opt_passes_below(state, &child, &passes));
    if (passes) {
        CN_TRY(opt_child_node(state, &child, 0, &input_ref, &input));
        CN_TRY(plan_list_count(state->arena, input.columns, &n_input));
    }
    if (child.op == PLAN_OP_SCAN) {
        CN_TRY(plan_arena_read(state->arena, child.params, &params, sizeof params));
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
        // An IN list is sought only on the node's own Scan, never pushed below.
        if (match && in && col != params.out_col) match = false;
        if (match && col < n_input) {
            plan_ref column = 0;
            struct plan_column bound;
            CN_TRY(plan_list_get(state->arena, input.columns, col, &column));
            CN_TRY(plan_arena_read(state->arena, column, &bound, sizeof bound));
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
    plan_ref own = 0;
    struct plan_node access = child;
    const struct plan_node *sources[2] = {&child, node};
    if (below != 0) {
        plan_ref lower_ref = 0;
        struct plan_node lower = {.op = PLAN_OP_FILTER, .columns = input.columns, .child_count = 1};
        struct plan_filter pushed = {.predicate = below};
        CN_TRY(plan_arena_new(state->arena, &pushed, sizeof pushed, &lower.params));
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
        CN_TRY(plan_arena_new(state->arena, &seek, sizeof seek, &access.params));
        if (params.labels != 0) {
            plan_ref subject = 0;
            CN_TRY(opt_expr_make(state->arena, PLAN_EXPR_COLUMN, 0, params.out_col, nullptr, 0, &subject));
            const plan_ref sides[2] = {subject, params.labels};
            CN_TRY(opt_expr_make(state->arena, PLAN_EXPR_HAS_LABELS, 0, 0, sides, 2, &own));
        }
        CN_TRY(opt_and(state, own, params.predicate, &own));
    }
    *done = true;
    if (kept == 0) { // every conjunct went below: the operator takes the Filter's place
        access.columns = node->columns;
        return opt_replace(state, ref, access, sources, 2);
    }
    plan_ref access_ref = 0;
    CN_TRY(opt_scan_source(state, child_ref, &child, access, own, &access_ref));
    struct plan_node rest = *node;
    const struct plan_filter residual = {.predicate = kept, .hint = filter.hint};
    CN_TRY(plan_arena_new(state->arena, &residual, sizeof residual, &rest.params));
    return opt_replace(state, ref, rest, sources + 1, 1);
}

/* Conjuncts on an indexed property of a Scan of one label or type become a Seek on the index's KS_KEY entries, chosen
 * against the scan by cost. A key match only finds candidates (languages.md N1: the mode's equality may differ from
 * key equality, a range holds its ends, and a key past 400 bytes is cut with a hash), so the original predicate stays
 * above as a Filter. The conjuncts are met in a Filter over the Scan or, after pushdown, in the Scan's own predicate.
 */
static cn_status opt_seek(struct opt_state *state, plan_ref ref, const struct plan_node *node)
{
    plan_ref scan_ref = ref, pred = 0, items = 0;
    struct plan_node scan = *node;
    struct plan_scan params;
    struct opt_access access;
    struct opt_cand cost;
    bool by_id = false, found = false;
    CN_TRY(opt_seek_id(state, ref, node, &by_id));
    if (by_id) return CN_OK;
    if (node->op == PLAN_OP_FILTER && node->child_count == 1) {
        struct plan_filter filter;
        CN_TRY(plan_arena_read(state->arena, node->params, &filter, sizeof filter));
        pred = filter.predicate;
        CN_TRY(opt_child_node(state, node, 0, &scan_ref, &scan));
    }
    if (scan.op != PLAN_OP_SCAN || scan.child_count != 0) return CN_OK;
    CN_TRY(plan_arena_read(state->arena, scan.params, &params, sizeof params));
    if (scan_ref == ref) pred = params.predicate;
    if (params.element == PLAN_ELEMENT_QUAD || pred == 0) return CN_OK;
    CN_TRY(opt_conjuncts(state, pred, &items));
    CN_TRY(opt_access_pick(state, &params, items, params.out_col, nullptr, &access, &cost, &found));
    if (!found) return CN_OK;
    access.seek.out_col = params.out_col;
    access.seek.graph = params.graph;
    struct plan_node seek_node = scan;
    seek_node.op = PLAN_OP_SEEK;
    seek_node.columns = node->columns;
    seek_node.flags = (uint8_t)(seek_node.flags | access.flags);
    CN_TRY(plan_arena_new(state->arena, &access.seek, sizeof access.seek, &seek_node.params));
    // The whole predicate stays above the Seek: the key only finds candidates.
    plan_ref seek_ref = 0;
    CN_TRY(opt_scan_source(state, scan_ref, &scan, seek_node, params.predicate, &seek_ref));
    return plan_effect_add(state->arena, seek_ref, false, PLAN_EFFECT_INDEX, access.index.id);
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
    CN_TRY(plan_arena_read(state->arena, node->params, &apply, sizeof apply));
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
    CN_TRY(plan_arena_read(state->arena, top.params, &project, sizeof project));
    CN_TRY(plan_list_count(state->arena, project.items, &n_items));
    if (project.keep_input != 0) return CN_OK;
    for (uint64_t at = 0; at < n_items; at++) {
        plan_ref item = 0;
        struct plan_expr expr;
        CN_TRY(plan_list_get(state->arena, project.items, at, &item));
        CN_TRY(plan_arena_read(state->arena, item, &expr, sizeof expr));
        if (expr.kind != PLAN_EXPR_COLUMN || expr.arg != width + at) return CN_OK;
    }
    CN_TRY(opt_child_node(state, &top, 0, &below_ref, &below));
    while (below.op == PLAN_OP_FILTER) {
        struct plan_filter filter;
        plan_ref cols = 0;
        uint8_t flags = 0;
        if (below.child_count != 1 || opt_writes(&below)) return CN_OK;
        CN_TRY(plan_arena_read(state->arena, below.params, &filter, sizeof filter));
        if (filter.predicate != 0 && where != 0) CN_TRY(opt_cond_scan(state, where, &cols, &flags));
        if (flags & OPT_EXPR_MAY_FAIL) return CN_OK;
        CN_TRY(opt_and(state, filter.predicate, where, &where));
        const plan_ref children = below.children;
        CN_TRY(plan_list_get(state->arena, children, 0, &below_ref));
        CN_TRY(opt_node_read(state->arena, below_ref, &below));
    }
    if (below.op != PLAN_OP_EXPAND || below.child_count != 1 || opt_writes(&below)) return CN_OK;
    CN_TRY(plan_arena_read(state->arena, below.params, &params, sizeof params));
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
    CN_TRY(plan_arena_new(state->arena, &params, sizeof params, &made.params));
    CN_TRY(plan_list_append(state->arena, &made.children, outer_ref));
    const struct plan_node *sources[2] = {node, &below};
    CN_TRY(opt_replace(state, ref, made, sources, 2));
    // The reads of the Project and of the Filters belong to the condition.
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
    CN_TRY(plan_arena_read(state->arena, ref, &expr, sizeof expr));
    if (expr.kind != PLAN_EXPR_COMPARE || expr.op != PLAN_CMP_EQ || expr.child_count != 2) return CN_OK;
    struct opt_ask ask;
    CN_TRY(opt_ask_match(state, ref, params->to_col, &ask));
    if (ask.kind == OPT_ASK_EQ && !ask.row_bound) {
        struct plan_expr value;
        CN_TRY(plan_arena_read(state->arena, ask.value, &value, sizeof value));
        if (value.kind != PLAN_EXPR_CONST || value.aux != 1 || (value.flags & PLAN_EXPR_CONST_LOB)) return CN_OK;
        uint8_t tag;
        CN_TRY(plan_arena_read(state->arena, value.arg, &tag, 1));
        if (tag != FMT_TAG_TRUE && tag != FMT_TAG_FALSE) return CN_OK;
        params->far_tag = tag;
        params->far_key = ask.key;
        return CN_OK;
    }
    uint64_t keys[2], cols[2];
    for (uint32_t i = 0; i < 2; i++) {
        struct plan_expr prop, col;
        plan_ref side = 0, owner = 0;
        CN_TRY(plan_list_get(state->arena, expr.children, i, &side));
        CN_TRY(plan_arena_read(state->arena, side, &prop, sizeof prop));
        if (prop.kind != PLAN_EXPR_PROP || prop.child_count != 1) return CN_OK;
        CN_TRY(plan_list_get(state->arena, prop.children, 0, &owner));
        CN_TRY(plan_arena_read(state->arena, owner, &col, sizeof col));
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

/* Finishing pass, after the ordering has made its Expands. A Filter's conjunct n:L on the node that an Expand below
 * binds, with only UniqueRels between them, becomes the far label of the Expand. A read-only statement answers it from
 * one scan of the label (10-operators.md). A label test of a node cannot fail and UniqueRels only drops rows, so the
 * test may run below it. A Filter left without a conjunct takes the contents of the node below it. */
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
        CN_TRY(plan_arena_read(state->arena, node->params, &params, sizeof params));
        if (!(params.flags & PLAN_PARAM_OPTIONAL) || !params.where || params.far_label) return CN_OK;
        filter.predicate = params.where;
        expand_ref = ref;
        expand = *node;
    } else {
        if (node->op != PLAN_OP_FILTER) return CN_OK;
        CN_TRY(plan_arena_read(state->arena, node->params, &filter, sizeof filter));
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
            CN_TRY(plan_arena_read(state->arena, expand.params, &multi, sizeof multi));
            if (multi.far_label) return CN_OK;
            params = (struct plan_expand){.to_col = multi.to_col};
        } else {
            if (expand.op != PLAN_OP_EXPAND) return CN_OK;
            CN_TRY(plan_arena_read(state->arena, expand.params, &params, sizeof params));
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
        CN_TRY(plan_arena_read(state->arena, item, &expr, sizeof expr));
        if (!params.far_label && label == 0 && expr.kind == PLAN_EXPR_HAS_LABELS && expr.child_count == 2) {
            CN_TRY(plan_list_get(state->arena, expr.children, 0, &subject_ref));
            CN_TRY(plan_list_get(state->arena, expr.children, 1, &label_ref));
            CN_TRY(plan_arena_read(state->arena, subject_ref, &subject, sizeof subject));
            CN_TRY(plan_arena_read(state->arena, label_ref, &wanted, sizeof wanted));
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
        CN_TRY(plan_arena_new(state->arena, &multi, sizeof multi, &params_ref));
    } else {
        CN_TRY(plan_arena_new(state->arena, &params, sizeof params, &params_ref));
    }
    if (optional) {
        CN_TRY(plan_node_pin(state->arena, ref, &pinned));
        pinned->params = params_ref;
        plan_node_unpin(state->arena, ref);
        return CN_OK;
    }
    if (kept != 0) {
        const struct plan_filter rest = {.predicate = kept};
        CN_TRY(plan_arena_new(state->arena, &rest, sizeof rest, &filter_ref));
    }
    CN_TRY(plan_node_pin(state->arena, expand_ref, &pinned));
    pinned->params = params_ref;
    expand = *pinned;
    plan_node_unpin(state->arena, expand_ref);
    CN_TRY(plan_node_pin(state->arena, ref, &pinned));
    plan_ref filtered = pinned->physical;
    if (kept != 0)
        pinned->params = filter_ref;
    else
        *pinned = below_ref == expand_ref ? expand : below;
    plan_ref merged = pinned->physical;
    plan_node_unpin(state->arena, ref);
    if (kept != 0 || filtered == 0 || merged == 0) return CN_OK;
    // The node that takes the Filter's place gives the Filter's rows, so it keeps the Filter's estimate.
    struct plan_physical physical, after;
    CN_TRY(plan_arena_read(state->arena, merged, &physical, sizeof physical));
    CN_TRY(plan_arena_read(state->arena, filtered, &after, sizeof after));
    physical.card = after.card;
    CN_TRY(plan_arena_new(state->arena, &physical, sizeof physical, &merged));
    CN_TRY(plan_node_pin(state->arena, ref, &pinned));
    pinned->physical = merged;
    plan_node_unpin(state->arena, ref);
    return CN_OK;
}

/* A read-only Expand with enough inputs can merge an ordered scan or reuse source ranges. For random access, wait until
 * the observed range work reaches one part in OPT_ADJ_SHARE of a scan. */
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
    CN_TRY(plan_arena_read(state->arena, child.physical, &below, sizeof below));
    if (!multi) CN_TRY(plan_arena_read(state->arena, node.params, &params, sizeof params));
    // Labels and cycle intersections can severely underestimate the input. Let observed seeks decide there.
    const uint32_t cost = !multi && params.far_tag ? 4 * OPT_ADJ_SEEKS : OPT_ADJ_SEEKS;
    if (node.op == PLAN_OP_EXPAND && !params.far_label && below.card.est * cost < (double)state->rels_all) return CN_OK;
    CN_TRY(opt_root_writes(state, &writes));
    if (writes) return CN_OK;
    uint64_t after = (uint64_t)state->rels_all / OPT_ADJ_SHARE;
    if (multi) {
        struct plan_multiway_expand ranges;
        CN_TRY(plan_arena_read(state->arena, node.params, &ranges, sizeof ranges));
        ranges.adj_min_rows = 1;
        CN_TRY(plan_arena_new(state->arena, &ranges, sizeof ranges, &params_ref));
    } else {
        if (params.flags & PLAN_PARAM_ADJACENCY) return CN_OK;
        params.flags |= PLAN_PARAM_ADJACENCY;
        params.adj_after = after * OPT_ADJ_SEEKS / cost;
        CN_TRY(plan_arena_new(state->arena, &params, sizeof params, &params_ref));
    }
    CN_TRY(plan_node_pin(state->arena, ref, &pinned));
    pinned->params = params_ref;
    plan_node_unpin(state->arena, ref);
    return CN_OK;
}

/* A Filter right above a HashJoin that has no predicate becomes the predicate of the join. It is the same test on the
 * same pairs, made on the open row before it is kept instead of on a row already copied out. parent is the entry of the
 * join's parent. The join takes the place of the Filter in the plan. */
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
    CN_TRY(plan_arena_read(state->arena, node.params, &filter, sizeof filter));
    CN_TRY(plan_arena_read(state->arena, join.params, &params, sizeof params));
    if (filter.predicate == 0 || filter.hint || params.predicate != 0) return CN_OK;
    params.predicate = filter.predicate;
    CN_TRY(plan_arena_new(state->arena, &params, sizeof params, &params_ref));
    join.params = params_ref;
    CN_TRY(plan_node_pin(state->arena, rec.node, &pinned));
    *pinned = join;
    plan_node_unpin(state->arena, rec.node);
    return CN_OK;
}

static cn_status opt_has(struct opt_state *state, plan_ref list, uint64_t value, bool *has)
{
    uint64_t n = 0;
    *has = false;
    CN_TRY(plan_list_count(state->arena, list, &n));
    for (uint64_t at = 0; at < n && !*has; at++) {
        plan_ref item = 0;
        CN_TRY(plan_list_get(state->arena, list, at, &item));
        *has = item == value;
    }
    return CN_OK;
}

static cn_status opt_item_get(struct opt_state *state, plan_ref items, uint64_t at, struct plan_expr *expr)
{
    plan_ref ref = 0;
    CN_TRY(plan_list_get(state->arena, items, at, &ref));
    return plan_arena_read(state->arena, ref, expr, sizeof *expr);
}

/* Expressions one operator computes, a column each from column first on, whose element columns one above can read too:
 * the items of a Project after its input's columns, or the keys of an Aggregate. */
struct opt_early {
    plan_ref items, columns; /* columns: those the elements are in, by the numbers the items use */
    plan_ref reads;          /* the columns something above reads for more than to pass them on */
    uint64_t first, n;
    bool keys;
};

/* Whether item at only reads a property of a node or relationship that is a column above as well; then the read in the
 * numbers of above. */
static cn_status opt_late_read(struct opt_state *state, const struct opt_early *early, uint64_t at, bool *late,
                               struct plan_expr *read)
{
    struct plan_expr element;
    struct plan_column column;
    plan_ref ref = 0, children = 0;
    uint64_t width = 0;
    bool taken = false;
    *late = false;
    CN_TRY(opt_item_get(state, early->items, at, read));
    if (read->kind != PLAN_EXPR_PROP || read->op != 0 || read->child_count != 1) return CN_OK;
    CN_TRY(opt_item_get(state, read->children, 0, &element));
    CN_TRY(opt_has(state, early->reads, early->first + at, &taken));
    if (element.kind != PLAN_EXPR_COLUMN || taken) return CN_OK;
    if (early->keys) {
        bool key = false;
        for (uint64_t other = 0; other < early->n && !key; other++) {
            struct plan_expr expr;
            CN_TRY(opt_item_get(state, early->items, other, &expr));
            key = expr.kind == PLAN_EXPR_COLUMN && expr.arg == element.arg;
            if (key) element.arg = other;
        }
        if (!key) return CN_OK;
    }
    CN_TRY(plan_list_count(state->arena, early->columns, &width));
    if (element.arg >= width) return CN_OK;
    CN_TRY(plan_list_get(state->arena, early->columns, element.arg, &ref));
    CN_TRY(plan_arena_read(state->arena, ref, &column, sizeof column));
    if (column.kind != PLAN_COL_NODE && column.kind != PLAN_COL_RELATIONSHIP) return CN_OK;
    CN_TRY(plan_arena_new(state->arena, &element, sizeof element, &ref));
    CN_TRY(plan_list_append(state->arena, &children, ref));
    read->children = children;
    *late = true;
    return CN_OK;
}

/* A Filter's chain down to a Scan, which reads its own properties late. */
static cn_status opt_scanned(struct opt_state *state, struct plan_node node, bool *scanned)
{
    plan_ref ref = 0;
    while (node.op == PLAN_OP_FILTER && node.child_count == 1) CN_TRY(opt_child_node(state, &node, 0, &ref, &node));
    *scanned = node.op == PLAN_OP_SCAN && node.child_count == 0;
    return CN_OK;
}

/* A Project on top of a TopK, or of a Limit over a Sort, over a Project: a property nothing in between reads is read
 * from its element for the rows that are left. On top of an Aggregate: a property of an element that is a key itself is
 * the same in the whole group, and is read once per group. In both the lower operator computes null in its place. A
 * statement that writes keeps its reads where they are. */
static cn_status opt_late(struct opt_state *state, plan_ref ref, const struct plan_node *node)
{
    struct plan_node child, source, top = *node;
    struct plan_project project, lower = {0};
    struct plan_aggregate agg = {0};
    struct opt_early early = {0};
    plan_ref source_ref = 0, items = 0, kept = 0, null = 0;
    uint64_t n = 0;
    bool writes = false, changed = false, limited = false;
    if (node->op != PLAN_OP_PROJECT || node->child_count != 1) return CN_OK;
    CN_TRY(plan_arena_read(state->arena, node->params, &project, sizeof project));
    CN_TRY(opt_child_node(state, node, 0, &source_ref, &source));
    if (project.keep_input) return CN_OK;
    if (source.op == PLAN_OP_LIMIT) {
        limited = true;
        CN_TRY(opt_child_node(state, &source, 0, &source_ref, &source));
    }
    if ((source.op == PLAN_OP_TOP_K || (limited && source.op == PLAN_OP_SORT)) &&
        !(source.flags & PLAN_NODE_SORT_COMBINE)) {
        struct plan_sort sort;
        bool scanned = false;
        uint8_t flags = 0;
        CN_TRY(plan_arena_read(state->arena, source.params, &sort, sizeof sort));
        CN_TRY(plan_list_count(state->arena, sort.keys, &n));
        for (uint64_t at = 0; at < n; at++) {
            struct plan_sort_key key;
            plan_ref key_ref = 0;
            CN_TRY(plan_list_get(state->arena, sort.keys, at, &key_ref));
            CN_TRY(plan_arena_read(state->arena, key_ref, &key, sizeof key));
            CN_TRY(opt_expr_scan(state, key.expr, &early.reads, &flags));
        }
        CN_TRY(opt_child_node(state, &source, 0, &source_ref, &source));
        if (source.op != PLAN_OP_PROJECT || source.child_count != 1) return CN_OK;
        CN_TRY(plan_arena_read(state->arena, source.params, &lower, sizeof lower));
        CN_TRY(opt_child_node(state, &source, 0, &kept, &child));
        CN_TRY(opt_scanned(state, child, &scanned));
        if (!lower.keep_input || scanned) return CN_OK;
        early.items = lower.items;
        early.columns = child.columns;
        CN_TRY(plan_list_count(state->arena, child.columns, &early.first));
    } else if (source.op == PLAN_OP_AGGREGATE && !limited) {
        CN_TRY(plan_arena_read(state->arena, source.params, &agg, sizeof agg));
        early.items = agg.keys;
        early.columns = source.columns;
        early.keys = true;
    } else {
        return CN_OK;
    }
    CN_TRY(plan_list_count(state->arena, early.items, &early.n));
    CN_TRY(opt_root_writes(state, &writes));
    if (writes || early.columns == 0 || early.n == 0) return CN_OK;
    CN_TRY(plan_list_count(state->arena, project.items, &n));
    for (uint64_t at = 0; at < n; at++) {
        plan_ref item = 0;
        struct plan_expr expr;
        uint8_t flags = 0;
        CN_TRY(plan_list_get(state->arena, project.items, at, &item));
        CN_TRY(plan_arena_read(state->arena, item, &expr, sizeof expr));
        if (expr.kind != PLAN_EXPR_COLUMN) CN_TRY(opt_expr_scan(state, item, &early.reads, &flags));
    }
    CN_TRY(opt_null_make(state, &null));
    for (uint64_t at = 0; at < n; at++) {
        plan_ref item = 0;
        struct plan_expr expr, read;
        bool late = false;
        CN_TRY(plan_list_get(state->arena, project.items, at, &item));
        CN_TRY(plan_arena_read(state->arena, item, &expr, sizeof expr));
        if (expr.kind == PLAN_EXPR_COLUMN && expr.arg >= early.first && expr.arg - early.first < early.n)
            CN_TRY(opt_late_read(state, &early, expr.arg - early.first, &late, &read));
        if (late) CN_TRY(plan_arena_new(state->arena, &read, sizeof read, &item));
        CN_TRY(plan_list_append(state->arena, &items, item));
    }
    kept = 0;
    for (uint64_t at = 0; at < early.n; at++) {
        plan_ref item = 0;
        struct plan_expr read;
        bool late = false;
        CN_TRY(plan_list_get(state->arena, early.items, at, &item));
        CN_TRY(opt_late_read(state, &early, at, &late, &read));
        CN_TRY(plan_list_append(state->arena, &kept, late ? null : item));
        changed = changed || late;
    }
    if (!changed) return CN_OK;
    project.items = items;
    CN_TRY(plan_arena_new(state->arena, &project, sizeof project, &top.params));
    const struct plan_node *readers[] = {node, &source}, *same[] = {&source};
    CN_TRY(opt_replace(state, ref, top, readers, 2));
    if (!early.keys) {
        lower.items = kept;
        CN_TRY(plan_arena_new(state->arena, &lower, sizeof lower, &source.params));
        return opt_replace(state, source_ref, source, same, 1);
    }
    agg.keys = kept;
    CN_TRY(plan_arena_new(state->arena, &agg, sizeof agg, &source.params));
    CN_TRY(opt_child_node(state, &source, 0, &kept, &child));
    if (child.op == PLAN_OP_SORT && (child.flags & PLAN_NODE_SORT_COMBINE)) {
        struct plan_sort sort;
        struct plan_node fanout;
        plan_ref fanout_ref = 0;
        const struct plan_node *of_sort[] = {&child}, *of_fanout[] = {&fanout};
        CN_TRY(plan_arena_read(state->arena, child.params, &sort, sizeof sort));
        CN_TRY(opt_child_node(state, &child, 0, &fanout_ref, &fanout));
        fanout.params = source.params;
        CN_TRY(opt_replace(state, fanout_ref, fanout, of_fanout, 1));
        sort.combine = source.params;
        CN_TRY(plan_arena_new(state->arena, &sort, sizeof sort, &child.params));
        CN_TRY(opt_replace(state, kept, child, of_sort, 1));
    }
    return opt_replace(state, source_ref, source, same, 1);
}

/* Whether the rows of a Project are all different: it returns the node of a Scan that nothing multiplied, or every key
 * of an Aggregate. A key that is a constant tells no rows apart. */
static cn_status opt_unique_rows(struct opt_state *state, const struct plan_project *project, struct plan_node below,
                                 bool *unique)
{
    plan_ref ref = 0, cols = 0;
    uint64_t n = 0;
    *unique = false;
    CN_TRY(plan_list_count(state->arena, project->items, &n));
    for (uint64_t at = 0; at < n; at++) {
        struct plan_expr expr;
        CN_TRY(opt_item_get(state, project->items, at, &expr));
        if (expr.kind == PLAN_EXPR_COLUMN) CN_TRY(plan_list_append(state->arena, &cols, expr.arg));
    }
    while (below.op == PLAN_OP_FILTER && below.child_count == 1) CN_TRY(opt_child_node(state, &below, 0, &ref, &below));
    if (below.op == PLAN_OP_SCAN && below.child_count == 0) {
        struct plan_scan scan;
        CN_TRY(plan_arena_read(state->arena, below.params, &scan, sizeof scan));
        return scan.element == PLAN_ELEMENT_NODE ? opt_has(state, cols, scan.out_col, unique) : CN_OK;
    }
    if (below.op != PLAN_OP_AGGREGATE || state->cmp_mode > VAL_CMP_CYPHER) return CN_OK;
    struct plan_aggregate agg;
    CN_TRY(plan_arena_read(state->arena, below.params, &agg, sizeof agg));
    CN_TRY(plan_list_count(state->arena, agg.keys, &n));
    *unique = true;
    for (uint64_t at = 0; at < n && *unique; at++) {
        struct plan_expr key;
        CN_TRY(opt_item_get(state, agg.keys, at, &key));
        if (key.kind != PLAN_EXPR_CONST) CN_TRY(opt_has(state, cols, at, unique));
    }
    return CN_OK;
}

/* The search that gives each end node once per start, with a shortest path, in place of all paths: where nothing reads
 * the path. A repeated relationship counted from 1 becomes a step into the loop, so that no length is tested. A search
 * in both directions keeps all its paths, unless it may take none: the start node is an end of it only by a cycle,
 * which no shortest walk shows. */
static cn_status opt_reach_ends(struct opt_state *state, plan_ref ref, const struct plan_node *node, plan_ref reads)
{
    struct plan_path_search search;
    struct plan_path_transition move;
    struct plan_node made = *node;
    plan_ref move_ref = 0;
    uint64_t n = 0;
    bool read = false, both = false, stays = false;
    CN_TRY(plan_arena_read(state->arena, node->params, &search, sizeof search));
    if (search.selector != PLAN_SELECT_ALL || search.predicate != 0 || search.min_hops > 1 || search.graph_expr != 0 ||
        search.dataset != 0)
        return CN_OK;
    if (search.path_col != PLAN_COL_NONE) CN_TRY(opt_has(state, reads, search.path_col, &read));
    CN_TRY(plan_list_count(state->arena, search.bindings, &n));
    for (uint64_t at = 0; at < n && !read; at++) {
        plan_ref col = 0;
        CN_TRY(plan_list_get(state->arena, search.bindings, at, &col));
        CN_TRY(opt_has(state, reads, (uint32_t)col, &read));
    }
    CN_TRY(plan_list_count(state->arena, search.transitions, &n));
    for (uint64_t at = 0; at < n; at++) {
        CN_TRY(plan_list_get(state->arena, search.transitions, at, &move_ref));
        CN_TRY(plan_arena_read(state->arena, move_ref, &move, sizeof move));
        both = both || move.direction == PLAN_DIR_BOTH;
    }
    CN_TRY(opt_has(state, search.accepting, 0, &stays));
    if (read || n == 0 || (both && (!stays || search.min_hops != 0))) return CN_OK;
    if (search.min_hops == 1) {
        if (n != 1 || move.from_state != 0 || move.to_state != 0) return CN_OK;
        const uint32_t loop = move.from_state + 1;
        search.transitions = search.accepting = 0;
        for (uint32_t at = 0; at < 2; at++) {
            move.to_state = loop;
            CN_TRY(plan_arena_new(state->arena, &move, sizeof move, &move_ref));
            CN_TRY(plan_list_append(state->arena, &search.transitions, move_ref));
            move.from_state = loop;
        }
        CN_TRY(plan_list_append(state->arena, &search.accepting, loop));
        search.min_hops = 0;
    }
    search.selector = PLAN_SELECT_ANY_SHORTEST;
    CN_TRY(plan_arena_new(state->arena, &search, sizeof search, &made.params));
    const struct plan_node *same[] = {node};
    return opt_replace(state, ref, made, same, 1);
}

/* A path predicate that reads the end of the path and the input row alone is one test per end. */
static cn_status opt_end_predicate(struct opt_state *state, plan_ref ref, const struct plan_node *node)
{
    struct plan_path_search search;
    struct plan_node made = *node;
    plan_ref reads = 0;
    uint64_t n = 0;
    uint8_t flags = 0;
    bool read = false;
    CN_TRY(plan_arena_read(state->arena, node->params, &search, sizeof search));
    if (search.predicate == 0 || search.end_predicate) return CN_OK;
    CN_TRY(opt_cond_scan(state, search.predicate, &reads, &flags));
    if (search.path_col != PLAN_COL_NONE) CN_TRY(opt_has(state, reads, search.path_col, &read));
    CN_TRY(plan_list_count(state->arena, search.bindings, &n));
    for (uint64_t at = 0; at < n && !read; at++) {
        plan_ref col = 0;
        CN_TRY(plan_list_get(state->arena, search.bindings, at, &col));
        CN_TRY(opt_has(state, reads, (uint32_t)col, &read));
    }
    if (read || flags != 0) return CN_OK;
    search.end_predicate = true;
    CN_TRY(plan_arena_new(state->arena, &search, sizeof search, &made.params));
    return opt_replace(state, ref, made, &node, 1);
}

/* An operator that gives the same however often a row comes: a Distinct of whole rows, or an Aggregate whose items are
 * all distinct. Rows that cannot repeat need no Distinct; a path search under it finds each end once. */
static cn_status opt_distinct(struct opt_state *state, plan_ref ref, const struct plan_node *node)
{
    struct plan_node child;
    plan_ref child_ref = 0, reads = 0;
    uint64_t n = 0;
    uint8_t flags = 0;
    if (node->child_count != 1) return CN_OK;
    if (node->op == PLAN_OP_DISTINCT) {
        struct plan_distinct distinct = {0};
        struct plan_project project;
        struct plan_node below;
        plan_ref below_ref = 0;
        bool unique = false;
        if (node->params != 0) CN_TRY(plan_arena_read(state->arena, node->params, &distinct, sizeof distinct));
        CN_TRY(opt_child_node(state, node, 0, &child_ref, &child));
        if (distinct.keys != 0 || child.op != PLAN_OP_PROJECT || child.child_count != 1) return CN_OK;
        CN_TRY(plan_arena_read(state->arena, child.params, &project, sizeof project));
        CN_TRY(opt_child_node(state, &child, 0, &below_ref, &below));
        if (project.keep_input) return CN_OK;
        CN_TRY(opt_unique_rows(state, &project, below, &unique));
        if (unique) {
            const struct plan_node *both[] = {node, &child};
            return opt_replace(state, ref, child, both, 2);
        }
        CN_TRY(plan_list_count(state->arena, project.items, &n));
        for (uint64_t at = 0; at < n; at++) {
            plan_ref item = 0;
            CN_TRY(plan_list_get(state->arena, project.items, at, &item));
            CN_TRY(opt_expr_scan(state, item, &reads, &flags));
        }
        child = below;
        child_ref = below_ref;
    } else if (node->op == PLAN_OP_AGG_FANOUT) {
        struct plan_aggregate agg;
        CN_TRY(plan_arena_read(state->arena, node->params, &agg, sizeof agg));
        for (uint32_t list = 0; list < 2; list++) {
            const plan_ref items = list == 0 ? agg.keys : agg.functions;
            CN_TRY(plan_list_count(state->arena, items, &n));
            for (uint64_t at = 0; at < n; at++) {
                struct plan_agg_item item;
                plan_ref item_ref = 0, args = 0;
                uint64_t n_args = 0;
                CN_TRY(plan_list_get(state->arena, items, at, &item_ref));
                if (list == 0) {
                    CN_TRY(opt_expr_scan(state, item_ref, &reads, &flags));
                    continue;
                }
                CN_TRY(plan_arena_read(state->arena, item_ref, &item, sizeof item));
                if (item.distinct == 0) return CN_OK;
                args = item.args;
                CN_TRY(plan_list_count(state->arena, args, &n_args));
                for (uint64_t arg = 0; arg < n_args; arg++) {
                    plan_ref arg_ref = 0;
                    CN_TRY(plan_list_get(state->arena, args, arg, &arg_ref));
                    CN_TRY(opt_expr_scan(state, arg_ref, &reads, &flags));
                }
            }
        }
        CN_TRY(opt_child_node(state, node, 0, &child_ref, &child));
    } else {
        return CN_OK;
    }
    while (child.op == PLAN_OP_FILTER && child.child_count == 1) {
        struct plan_filter filter;
        CN_TRY(plan_arena_read(state->arena, child.params, &filter, sizeof filter));
        if (filter.predicate != 0) CN_TRY(opt_expr_scan(state, filter.predicate, &reads, &flags));
        CN_TRY(opt_child_node(state, &child, 0, &child_ref, &child));
    }
    if (child.op != PLAN_OP_PATH_SEARCH || (flags & OPT_EXPR_VOLATILE)) return CN_OK;
    return opt_reach_ends(state, child_ref, &child, reads);
}

/* Whether the item counts the rows of an Expand that binds the columns to and rel. It may count every row, or one of
 * those columns, which a mandatory Expand always fills. */
static cn_status opt_item_counts(struct opt_state *state, const struct plan_agg_item *item, uint32_t to, uint32_t rel,
                                 bool *counts)
{
    uint64_t n_args = 0;
    const struct func_entry *entry = exec_func_get(state->funcs, item->func);
    *counts = false;
    if (entry == nullptr || item->distinct != 0) return CN_OK;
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
        CN_TRY(plan_arena_read(state->arena, arg, &expr, sizeof expr));
        if (expr.kind != PLAN_EXPR_COLUMN) return CN_OK;
        if (kind == EXEC_COUNTS_VALUES && expr.arg != to && expr.arg != rel) return CN_OK;
    }
    *counts = true;
    return CN_OK;
}

/* The other columns of a UniqueRels above an Expand, as the unique list of the Expand. *fits is set when the UniqueRels
 * lists the relationship of the Expand and, besides it, at most PLAN_EXPAND_UNIQUE_MAX input columns that each hold one
 * relationship or null. */
static cn_status opt_unique_list(struct opt_state *state, const struct plan_node *unique,
                                 const struct plan_node *expand, uint32_t rel_col, plan_ref *list, bool *fits)
{
    plan_ref input_ref = 0;
    struct plan_node input;
    struct plan_unique_rels params;
    uint64_t width = 0, n_cols = 0, kept = 0;
    bool has_rel = false;
    *fits = false;
    CN_TRY(plan_arena_read(state->arena, unique->params, &params, sizeof params));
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
        CN_TRY(plan_arena_read(state->arena, column_ref, &column, sizeof column));
        if (column.kind != PLAN_COL_RELATIONSHIP || column.type.tags != 1u << FMT_TAG_RELATIONSHIP) return CN_OK;
        CN_TRY(plan_list_append(state->arena, list, col));
    }
    *fits = has_rel;
    return CN_OK;
}

/* The items of the Aggregate as sums of column col, when each one counts the rows of a source that binds the columns to
 * and rel and never leaves them null; otherwise *fits is false. */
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
        CN_TRY(plan_arena_read(state->arena, item_ref, &item, sizeof item));
        CN_TRY(opt_item_counts(state, &item, to, rel, &counts));
        if (!counts) return CN_OK;
        const bool bound =
            optional && item.args && exec_agg_counts(exec_func_get(state->funcs, item.func)) == EXEC_COUNTS_VALUES;
        item.func = exec_func_id(state->funcs, sum);
        item.args = 0;
        CN_TRY(plan_list_append(state->arena, &item.args, bound ? matched : arg));
        CN_TRY(plan_arena_new(state->arena, &item, sizeof item, &item_ref));
        CN_TRY(plan_list_append(state->arena, items, item_ref));
    }
    *fits = n_items != 0;
    return CN_OK;
}

/* Puts a copy of source with params under the Aggregate at ref, whose items become items. The copy's columns are
 * columns followed by one integer column, the count. The copy is a node of its own and the Aggregate changes in one
 * write, so a pass that is cut short leaves the plan as it was. */
static cn_status opt_count_install(struct opt_state *state, plan_ref ref, struct plan_aggregate agg, plan_ref items,
                                   const struct plan_node *source, plan_ref params, plan_ref columns)
{
    plan_ref made = 0, column_ref = 0, children = 0, agg_ref = 0;
    struct plan_node *pinned = nullptr;
    const struct plan_column column = {.type = {.tags = 1u << FMT_TAG_INTEGER}, .kind = PLAN_COL_VALUE};
    CN_TRY(plan_arena_new(state->arena, &column, sizeof column, &column_ref));
    CN_TRY(plan_list_append(state->arena, &columns, column_ref));
    agg.functions = items;
    CN_TRY(plan_arena_new(state->arena, &agg, sizeof agg, &agg_ref));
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

/* A count over a node Scan of every node or of one label, in a statement that writes nothing: the Scan gives the number
 * that the store keeps for it (plan_scan.count). */
static cn_status opt_count_scan(struct opt_state *state, plan_ref ref, const struct plan_aggregate *agg,
                                const struct plan_node *scan)
{
    struct plan_scan params;
    plan_ref items = 0, params_ref = 0;
    bool fits = false, writes = false;
    if (scan->child_count != 0 || opt_writes(scan)) return CN_OK;
    CN_TRY(plan_arena_read(state->arena, scan->params, &params, sizeof params));
    if (params.element != PLAN_ELEMENT_NODE || params.count != 0 || params.predicate != 0 || params.props != 0 ||
        params.quad != 0 || params.dataset != 0)
        return CN_OK;
    if (params.labels != 0) {
        struct plan_expr label;
        CN_TRY(plan_arena_read(state->arena, params.labels, &label, sizeof label));
        if (label.kind != PLAN_EXPR_LABEL) return CN_OK;
    }
    CN_TRY(opt_root_writes(state, &writes));
    if (writes) return CN_OK;
    CN_TRY(opt_count_items(state, agg->functions, params.out_col, PLAN_COL_NONE, 0, false, &items, &fits));
    if (!fits) return CN_OK;
    params.count = 1;
    params.out_col = 0;
    CN_TRY(plan_arena_new(state->arena, &params, sizeof params, &params_ref));
    return opt_count_install(state, ref, *agg, items, scan, params_ref, 0);
}

/* A count of every row over an inner HashJoin. The join counts its pairs (plan_join.count) in a column after those of
 * the pair. It still makes the pairs that its key bytes and the fixed values of the predicate cannot decide. */
static cn_status opt_count_join(struct opt_state *state, plan_ref ref, const struct plan_aggregate *agg,
                                const struct plan_node *join)
{
    struct plan_join params;
    plan_ref items = 0, params_ref = 0, columns = 0;
    uint64_t width = 0;
    bool fits = false;
    if (join->join_kind != PLAN_JOIN_INNER || join->child_count != 2 || opt_writes(join)) return CN_OK;
    CN_TRY(plan_arena_read(state->arena, join->params, &params, sizeof params));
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
    CN_TRY(plan_arena_new(state->arena, &params, sizeof params, &params_ref));
    return opt_count_install(state, ref, *agg, items, join, params_ref, columns);
}

/* A Project whose items all just read a column only reorders or selects the columns of its child, so it keeps the
 * child's rows. In that case below becomes the child. */
static cn_status opt_pure_project(struct opt_state *state, struct plan_node *below, plan_ref *below_ref)
{
    struct plan_project params;
    uint64_t n_items = 0;
    bool pure = true;
    if (below->op != PLAN_OP_PROJECT || below->child_count != 1) return CN_OK;
    CN_TRY(plan_arena_read(state->arena, below->params, &params, sizeof params));
    CN_TRY(plan_list_count(state->arena, params.items, &n_items));
    for (uint64_t at = 0; pure && at < n_items; at++) {
        plan_ref item = 0;
        struct plan_expr expr;
        CN_TRY(plan_list_get(state->arena, params.items, at, &item));
        CN_TRY(plan_arena_read(state->arena, item, &expr, sizeof expr));
        pure = expr.kind == PLAN_EXPR_COLUMN;
    }
    if (pure) CN_TRY(opt_child_node(state, below, 0, below_ref, below));
    return CN_OK;
}

/* A scan emits each start once. For two equal directed types, only a self-loop can reuse the first relationship. Leave
 * all other uniqueness and midpoint tests in the row plan. */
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
    CN_TRY(plan_arena_read(state->arena, first.params, &edge, sizeof edge));
    if (!edge.types || edge.where || edge.graph != last->graph || edge.direction != last->direction ||
        edge.to_col != last->from_col || !(edge.flags & PLAN_PARAM_ADJACENCY) ||
        (edge.flags & (PLAN_PARAM_OPTIONAL | PLAN_PARAM_TO_BOUND | PLAN_PARAM_COUNT)))
        return CN_OK;
    CN_TRY(plan_list_count(state->arena, last->unique, &n));
    if (n != 1) return CN_OK;
    CN_TRY(plan_list_get(state->arena, last->unique, 0, &col));
    if (col != edge.rel_col) return CN_OK;
    CN_TRY(opt_child_node(state, &first, 0, &child, &scan));
    if (scan.op != PLAN_OP_SCAN || scan.child_count) return CN_OK;
    struct plan_scan input;
    CN_TRY(plan_arena_read(state->arena, scan.params, &input, sizeof input));
    if (input.element != PLAN_ELEMENT_NODE || input.count || input.out_col != edge.from_col ||
        input.graph != edge.graph || input.predicate || input.props)
        return CN_OK;
    struct plan_expr a, b;
    uint64_t left, right;
    CN_TRY(plan_arena_read(state->arena, edge.types, &a, sizeof a));
    CN_TRY(plan_arena_read(state->arena, last->types, &b, sizeof b));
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
            CN_TRY(plan_arena_read(state->arena, labels[i], &label, sizeof label));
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

/* Whether every key of the Aggregate reads only the row that the Expand below starts from, and every item is a count,
 * so that a row and its number of matches stand for its matches. width: of that row. */
static cn_status opt_counted_keys(struct opt_state *state, const struct plan_aggregate *agg,
                                  const struct plan_node *expand, uint64_t *width, bool *fits)
{
    struct plan_node input;
    struct plan_expand params;
    plan_ref ref = 0, cols = 0;
    uint64_t n = 0;
    uint8_t flags = 0;
    *fits = false;
    CN_TRY(plan_arena_read(state->arena, expand->params, &params, sizeof params));
    CN_TRY(opt_child_node(state, expand, 0, &ref, &input));
    CN_TRY(plan_list_count(state->arena, input.columns, width));
    if (*width == 0 || *width + 2 > EXEC_COLS_MAX || params.where != 0) return CN_OK;
    CN_TRY(plan_list_count(state->arena, agg->keys, &n));
    for (uint64_t at = 0; at < n; at++) {
        CN_TRY(plan_list_get(state->arena, agg->keys, at, &ref));
        CN_TRY(opt_expr_scan(state, ref, &cols, &flags));
    }
    if (flags & OPT_EXPR_VOLATILE) return CN_OK;
    CN_TRY(plan_list_count(state->arena, cols, &n));
    for (uint64_t at = 0; at < n; at++) {
        CN_TRY(plan_list_get(state->arena, cols, at, &ref));
        if (ref >= *width) return CN_OK;
    }
    CN_TRY(plan_list_count(state->arena, agg->functions, &n));
    for (uint64_t at = 0; at < n; at++) {
        struct plan_agg_item item;
        CN_TRY(plan_list_get(state->arena, agg->functions, at, &ref));
        CN_TRY(plan_arena_read(state->arena, ref, &item, sizeof item));
        if (exec_agg_counts(exec_func_get(state->funcs, item.func)) == 0) return CN_OK;
    }
    *fits = true;
    return CN_OK;
}

/* After the finishing pass (10-operators.md, Expand, Scan and HashJoin): An Aggregate whose items each count the rows
 * of the operator immediately below it, takes the count in place of the rows. Over an Expand, or over a UniqueRels
 * whose relationships are columns of an above one, the Expand under PLAN_PARAM_COUNT is an integer column, the items
 * are sums of that column, and the UniqueRels is the Expand's list of unique values. With keys, the Expand gives each
 * of its input rows with its count, and the HashAggregate over it sums them. */
cn_status opt_count_rows(struct opt_state *state, plan_ref ref)
{
    struct plan_node node, below, expand;
    struct plan_aggregate agg;
    struct plan_expand params;
    plan_ref below_ref = 0, expand_ref = 0, items = 0, params_ref = 0, columns = 0;
    uint64_t n_keys = 0, width = 0;
    bool fits = false;
    CN_TRY(opt_node_read(state->arena, ref, &node));
    if (state->funcs == nullptr || node.op != PLAN_OP_AGGREGATE || node.child_count != 1 || opt_writes(&node))
        return CN_OK;
    CN_TRY(plan_arena_read(state->arena, node.params, &agg, sizeof agg));
    CN_TRY(plan_list_count(state->arena, agg.keys, &n_keys));
    const bool keyed = n_keys != 0;
    CN_TRY(opt_child_node(state, &node, 0, &below_ref, &below));
    if (keyed) {
        // The HashAggregate below takes the counts; what it keeps of a sum of counts is what the Aggregate merges.
        if (below.op != PLAN_OP_HASH_AGG || below.child_count != 1 || opt_writes(&below)) return CN_OK;
        ref = below_ref;
        CN_TRY(plan_arena_read(state->arena, below.params, &agg, sizeof agg));
        CN_TRY(opt_child_node(state, &below, 0, &below_ref, &below));
        if (below.op != PLAN_OP_EXPAND) return CN_OK;
        CN_TRY(opt_counted_keys(state, &agg, &below, &width, &fits));
        if (!fits) return CN_OK;
    }
    // A Project that only reads columns preserves row counts but may renumber the columns of an Expand.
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
        CN_TRY(plan_arena_read(state->arena, expand.params, &project, sizeof project));
        CN_TRY(plan_list_count(state->arena, project.items, &n));
        if (n != 1) return CN_OK;
        CN_TRY(plan_list_get(state->arena, project.items, 0, &arg));
        CN_TRY(plan_arena_read(state->arena, arg, &expr, sizeof expr));
        if (expr.kind != PLAN_EXPR_COLUMN) return CN_OK;
        source_col = expr.arg;
        CN_TRY(opt_child_node(state, &expand, 0, &expand_ref, &expand));
    }
    if (below.op == PLAN_OP_UNIQUE_RELS) {
        if (below.child_count != 1 || opt_writes(&below)) return CN_OK;
        CN_TRY(opt_child_node(state, &below, 0, &expand_ref, &expand));
    }
    if (expand.op != PLAN_OP_EXPAND || expand.child_count != 1 || opt_writes(&expand)) return CN_OK;
    CN_TRY(plan_arena_read(state->arena, expand.params, &params, sizeof params));
    const bool optional = (params.flags & PLAN_PARAM_OPTIONAL) != 0;
    if ((params.flags & (PLAN_PARAM_TO_BOUND | PLAN_PARAM_COUNT)) || (params.where && !params.far_tag)) return CN_OK;
    if (optional || params.where || sources) {
        if (params.direction == PLAN_DIR_BOTH || below.op == PLAN_OP_UNIQUE_RELS ||
            !(params.flags & PLAN_PARAM_ADJACENCY))
            return CN_OK;
        if (sources) {
            struct plan_node scan;
            struct plan_scan input;
            plan_ref child = 0;
            if (optional || source_col != params.from_col) return CN_OK;
            CN_TRY(opt_child_node(state, &expand, 0, &child, &scan));
            if (scan.op != PLAN_OP_SCAN || scan.child_count || opt_writes(&scan)) return CN_OK;
            CN_TRY(plan_arena_read(state->arena, scan.params, &input, sizeof input));
            if (input.element != PLAN_ELEMENT_NODE || input.graph != params.graph || input.out_col != source_col ||
                input.count)
                return CN_OK;
            params.count_of = PLAN_COUNT_SOURCES;
        }
    }
    params.unique = 0;
    if (below.op == PLAN_OP_UNIQUE_RELS) {
        CN_TRY(opt_unique_list(state, &below, &expand, params.rel_col, &params.unique, &fits));
        if (!fits) return CN_OK;
    }
    CN_TRY(opt_count_items(state, agg.functions,
                           sources     ? 0
                           : projected ? PLAN_COL_NONE
                                       : params.to_col,
                           sources     ? 0
                           : projected ? PLAN_COL_NONE
                                       : params.rel_col,
                           width, optional, &items, &fits));
    if (!fits) return CN_OK;
    if (!keyed && !optional && !sources && !params.where && !params.unique && !params.far_label &&
        params.direction != PLAN_DIR_BOTH) {
        struct plan_node scan;
        plan_ref scan_ref = 0;
        CN_TRY(opt_child_node(state, &expand, 0, &scan_ref, &scan));
        if (scan.op == PLAN_OP_SCAN && !scan.child_count && !opt_writes(&scan)) {
            struct plan_scan input;
            CN_TRY(plan_arena_read(state->arena, scan.params, &input, sizeof input));
            bool simple = true, writes = false;
            if (params.types) {
                struct plan_expr type;
                CN_TRY(plan_arena_read(state->arena, params.types, &type, sizeof type));
                simple = type.kind == PLAN_EXPR_LABEL;
            }
            if (simple && input.element == PLAN_ELEMENT_NODE && input.graph == params.graph &&
                input.out_col == params.from_col && !input.labels && !input.predicate && !input.props && !input.count &&
                !input.dataset && !input.quad) {
                CN_TRY(opt_root_writes(state, &writes));
                if (!writes) {
                    const struct plan_scan edges = {.element = PLAN_ELEMENT_RELATIONSHIP,
                                                    .count = 1,
                                                    .graph = params.graph,
                                                    .labels = params.types};
                    CN_TRY(plan_arena_new(state->arena, &edges, sizeof edges, &params_ref));
                    return opt_count_install(state, ref, agg, items, &scan, params_ref, 0);
                }
            }
        }
    }
    if (keyed) {
        struct plan_node input;
        CN_TRY(opt_child_node(state, &expand, 0, &expand_ref, &input));
        CN_TRY(plan_list_copy(state->arena, input.columns, width, &columns));
        params.count_of = PLAN_COUNT_PER_ROW;
    } else {
        CN_TRY(opt_count_pair(state, &expand, &params));
    }
    params.flags |= PLAN_PARAM_COUNT;
    params.to_col = (uint32_t)width;
    params.rel_col = PLAN_COL_NONE;
    CN_TRY(plan_arena_new(state->arena, &params, sizeof params, &params_ref));
    if (optional) {
        const struct plan_column rows = {.type = {.tags = 1u << FMT_TAG_INTEGER}, .kind = PLAN_COL_VALUE};
        plan_ref column;
        CN_TRY(plan_arena_new(state->arena, &rows, sizeof rows, &column));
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
    case OPT_RULE_PUSHDOWN:
        return node.op == PLAN_OP_PATH_SEARCH ? opt_end_predicate(state, rec.node, &node)
                                              : opt_pushdown(state, rec.node, &node);
    case OPT_RULE_LIMIT: return opt_limit(state, rec.node, &node);
    case OPT_RULE_SEEK: return opt_seek(state, rec.node, &node);
    case OPT_RULE_OPTIONAL: return opt_optional(state, rec.node, &node);
    case OPT_RULE_LATE: return opt_late(state, rec.node, &node);
    case OPT_RULE_DISTINCT: return opt_distinct(state, rec.node, &node);
    default: return CN_OK;
    }
}
