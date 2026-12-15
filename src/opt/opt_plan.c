/* The compile task in turns: exact counts and the catalog's keys, a working copy of the logical tree, the rewrite
 * passes over it, then the build from the leaves up, each node with its estimate, its bounds and the counts they came
 * from, read segments reordered on the way, and last the Eager pass and the early-stop hints of the physical tree. */
#include "opt_internal.h"

#include <string.h>

static struct opt_state *opt_st(struct opt *opt)
{
    return (struct opt_state *)opt->state;
}

cn_status opt_rec_get(struct opt_state *state, uint64_t index, plan_ref *ref, struct opt_rec *rec)
{
    CN_TRY(plan_list_get(state->arena, state->entries, index, ref));
    return opt_read(state->arena, *ref, rec, sizeof *rec);
}

cn_status opt_walk_start(struct opt_state *state, plan_ref root)
{
    const struct opt_rec rec = {.node = root, .parent = UINT64_MAX};
    plan_ref ref = 0;
    state->entries = 0;
    CN_TRY(opt_new(state->arena, &rec, sizeof rec, &ref));
    CN_TRY(plan_list_append(state->arena, &state->entries, ref));
    state->n_entries = 1;
    state->cursor = 0;
    state->child_next = 0;
    return CN_OK;
}

/* Discovers the children of entry cursor, resuming at child_next, until the walk is done or the budget is spent. */
cn_status opt_walk_step(struct opt_state *state, uint32_t *budget, bool *done)
{
    *done = false;
    while (*budget > 0) {
        if (state->cursor == state->n_entries) {
            *done = true;
            return CN_OK;
        }
        plan_ref rec_ref = 0;
        struct opt_rec rec;
        struct plan_node node;
        CN_TRY(opt_rec_get(state, state->cursor, &rec_ref, &rec));
        CN_TRY(opt_node_read(state->arena, rec.node, &node));
        if (state->child_next == 0) state->child_first = state->n_entries;
        (*budget)--;
        while (state->child_next < node.child_count) {
            if (*budget == 0) return CN_OK;
            plan_ref child = 0, child_rec = 0;
            CN_TRY(plan_list_get(state->arena, node.children, state->child_next, &child));
            const struct opt_rec fresh = {.node = child, .parent = state->cursor};
            CN_TRY(opt_new(state->arena, &fresh, sizeof fresh, &child_rec));
            CN_TRY(plan_list_append(state->arena, &state->entries, child_rec));
            state->n_entries++;
            state->child_next++;
            (*budget)--;
        }
        rec.first_child = state->child_first;
        rec.child_count = node.child_count;
        CN_TRY(opt_write(state->arena, rec_ref, &rec, sizeof rec));
        state->child_next = 0;
        state->cursor++;
    }
    return CN_OK;
}

static bool opt_needs_one_row_chunks(const struct plan_node *node)
{
    switch (node->op) {
    case PLAN_OP_JOIN:
    case PLAN_OP_TOP_K:
    case PLAN_OP_LIMIT:
    case PLAN_OP_ALGORITHM:
    case PLAN_OP_APPLY: return true;
    default: return false;
    }
}

/* An Argument's width: the arguments of the Apply whose inner side holds it; a lone Argument has none. */
static cn_status opt_argument_width(struct opt_state *state, const struct opt_rec *rec, uint64_t index, uint64_t *out)
{
    *out = 0;
    struct opt_rec pos = *rec;
    while (pos.parent != UINT64_MAX) {
        plan_ref ref = 0;
        struct opt_rec parent;
        struct plan_node node;
        CN_TRY(opt_rec_get(state, pos.parent, &ref, &parent));
        CN_TRY(opt_node_read(state->arena, parent.node, &node));
        if (node.op == PLAN_OP_APPLY && index == parent.first_child + 1) {
            struct plan_apply params = {0};
            if (node.params != 0) CN_TRY(opt_read(state->arena, node.params, &params, sizeof params));
            return plan_list_count(state->arena, params.arguments, out);
        }
        index = pos.parent;
        pos = parent;
    }
    return CN_OK;
}

/* A Filter over a Seek rechecks the equality the Seek found: its rows are those of the Scan the pair replaced, the
 * predicate's share of the label's elements, not that share of the Seek's rows. */
static cn_status opt_recheck_est(struct opt_state *state, const struct plan_node *node, const struct opt_rec *rec,
                                 struct opt_est *est)
{
    plan_ref ref = 0;
    struct opt_rec child;
    struct plan_node seek;
    struct plan_seek params;
    struct plan_filter filter;
    CN_TRY(opt_rec_get(state, rec->first_child, &ref, &child));
    CN_TRY(opt_node_read(state->arena, child.node, &seek));
    if (seek.op != PLAN_OP_SEEK || seek.child_count != 0) return CN_OK;
    CN_TRY(opt_read(state->arena, seek.params, &params, sizeof params));
    if (params.index == 0) return CN_OK; // a Seek by id is exact
    CN_TRY(opt_read(state->arena, node->params, &filter, sizeof filter));
    double all = 0, sel = 1;
    uint8_t stats = PLAN_STATS_EXACT;
    CN_TRY(opt_seek_rows(state, &params, &all));
    CN_TRY(opt_selectivity(state, filter.predicate, all, PLAN_ELEMENT_NODE, &stats, &sel));
    est->card = opt_card3(opt_mul(all, sel), 0, child.card.upper);
    est->stats = stats;
    return CN_OK;
}

/* One entry, children already built: its estimate, width and physical record, in place. */
static cn_status opt_build_one(struct opt_state *state, uint64_t index)
{
    plan_ref rec_ref = 0;
    struct opt_rec rec;
    struct plan_node node;
    CN_TRY(opt_rec_get(state, index, &rec_ref, &rec));
    CN_TRY(opt_node_read(state->arena, rec.node, &node));
    struct plan_card inputs[2] = {0}, sum = {0};
    uint64_t widths[2] = {0};
    for (uint32_t slot = 0; slot < rec.child_count; slot++) {
        plan_ref ref = 0;
        struct opt_rec child;
        CN_TRY(opt_rec_get(state, rec.first_child + slot, &ref, &child));
        if (slot < 2) {
            inputs[slot] = child.card;
            widths[slot] = child.width;
        }
        sum = (struct plan_card){opt_add(sum.est, child.card.est), opt_add(sum.lower, child.card.lower),
                                 opt_add(sum.upper, child.card.upper)};
    }
    uint8_t flags = node.flags;
    uint16_t kind = node.op;
    if (node.op == PLAN_OP_EXPAND) {
        struct plan_expand params;
        CN_TRY(opt_read(state->arena, node.params, &params, sizeof params));
        if (params.flags & PLAN_PARAM_TO_BOUND) kind = PLAN_OP_EXPAND_INTO;
    }
    if (node.op == PLAN_OP_APPLY && node.child_count == 2 && !(flags & PLAN_NODE_ONE_ROW_PER_CHUNK)) {
        plan_ref inner = 0;
        bool found = false;
        CN_TRY(plan_list_get(state->arena, node.children, 1, &inner));
        CN_TRY(opt_subtree_find(state->arena, inner, opt_needs_one_row_chunks, &found));
        if (found) flags |= PLAN_NODE_ONE_ROW_PER_CHUNK;
    }
    struct opt_est est = {0};
    CN_TRY(opt_estimate(state, &node, inputs, sum, &est));
    if (node.op == PLAN_OP_FILTER && rec.child_count == 1) CN_TRY(opt_recheck_est(state, &node, &rec, &est));
    CN_TRY(opt_width(state, &node, widths, &rec.width));
    if (node.op == PLAN_OP_ARGUMENT && rec.width == 0) CN_TRY(opt_argument_width(state, &rec, index, &rec.width));
    struct plan_node *pinned = nullptr;
    CN_TRY(plan_node_pin(state->arena, rec.node, &pinned));
    pinned->op = kind;
    pinned->flags = flags;
    plan_node_unpin(state->arena, rec.node);
    CN_TRY(opt_physical_set(state, rec.node, &est, rec.width));
    rec.card = est.card;
    return opt_write(state->arena, rec_ref, &rec, sizeof rec);
}

/* The integer value of a constant expression; false for anything else. */
cn_status opt_const_int(struct opt_state *state, plan_ref ref, int64_t *out, bool *found)
{
    *found = false;
    if (ref == 0) return CN_OK;
    struct plan_expr expr;
    CN_TRY(opt_read(state->arena, ref, &expr, sizeof expr));
    if (expr.kind != PLAN_EXPR_CONST || expr.aux == 0 || expr.aux > FMT_INLINE_VALUE_MAX) return CN_OK;
    void *bytes = nullptr;
    CN_TRY(plan_arena_pin(state->arena, expr.arg, &bytes));
    base_cursor input = {bytes, (const uint8_t *)bytes + expr.aux};
    val_ref value;
    if (val_decode(&input, &value) && value.tag == FMT_TAG_INTEGER && value.u.i >= 0) {
        *out = value.u.i;
        *found = true;
    }
    plan_arena_unpin(state->arena, expr.arg);
    return CN_OK;
}

static bool opt_stops_early_stop(const struct plan_node *node)
{
    const struct exec_op_decl *decl = exec_op_decl_get(node->op);
    bool sorts = node->op == PLAN_OP_JOIN || node->op == PLAN_OP_AGGREGATE || node->op == PLAN_OP_DISTINCT;
    return node->op == PLAN_OP_EAGER || opt_writes(node) || sorts || decl == nullptr ||
           (decl->flags & (EXEC_OP_BLOCKING | EXEC_OP_WRITES));
}

/* Below a Limit, the streaming chain gets the early-stop hint, down to the first Eager, write or blocking operator;
 * with a constant limit its pages are the share of its rows the Limit takes. */
static cn_status opt_early_stop(struct opt_state *state, const struct plan_node *limit)
{
    struct plan_limit params;
    CN_TRY(opt_read(state->arena, limit->params, &params, sizeof params));
    plan_ref ref = 0;
    struct plan_node node;
    CN_TRY(plan_list_get(state->arena, limit->children, 0, &ref));
    CN_TRY(opt_node_read(state->arena, ref, &node));
    int64_t count = 0, skip = 0;
    bool counted = false, skipped = params.skip == 0;
    CN_TRY(opt_const_int(state, params.limit, &count, &counted));
    if (params.skip != 0) CN_TRY(opt_const_int(state, params.skip, &skip, &skipped));
    double share = 1;
    if (counted && skipped && node.physical != 0) {
        struct plan_physical physical;
        CN_TRY(opt_read(state->arena, node.physical, &physical, sizeof physical));
        share = opt_min(1, opt_add((double)count, (double)skip) / opt_max(physical.card.est, 1));
    }
    while (!opt_stops_early_stop(&node)) {
        struct plan_node *pinned = nullptr;
        CN_TRY(plan_node_pin(state->arena, ref, &pinned));
        pinned->flags |= PLAN_NODE_EARLY_STOP;
        plan_node_unpin(state->arena, ref);
        if (node.physical != 0) {
            struct plan_physical physical;
            CN_TRY(opt_read(state->arena, node.physical, &physical, sizeof physical));
            physical.pages = opt_mul(physical.pages, share);
            CN_TRY(opt_write(state->arena, node.physical, &physical, sizeof physical));
        }
        // An Apply streams its outer side; any other operator with more than one input ends the chain.
        if (node.child_count == 0 || (node.child_count > 1 && node.op != PLAN_OP_APPLY)) break;
        CN_TRY(plan_list_get(state->arena, node.children, 0, &ref));
        CN_TRY(opt_node_read(state->arena, ref, &node));
    }
    return CN_OK;
}

/* Whether the entry lies in the inner side of an Apply, whose rows must come in outer-row order. */
static cn_status opt_in_apply(struct opt_state *state, uint64_t index, bool *inside)
{
    *inside = false;
    for (;;) {
        plan_ref ref = 0;
        struct opt_rec rec, parent;
        struct plan_node node;
        CN_TRY(opt_rec_get(state, index, &ref, &rec));
        if (rec.parent == UINT64_MAX) return CN_OK;
        CN_TRY(opt_rec_get(state, rec.parent, &ref, &parent));
        CN_TRY(opt_node_read(state->arena, parent.node, &node));
        if (node.op == PLAN_OP_APPLY && index != parent.first_child) {
            *inside = true;
            return CN_OK;
        }
        index = rec.parent;
    }
}

/* Whether every item of the aggregate keeps a fixed state (exec_agg_fixed) or chooses one of its values
 * (exec_agg_chooses, DISTINCT or not), and takes few arguments, and its keys are few: what a HashAggregate holds in one
 * record. */
static cn_status opt_hash_items(struct opt_state *state, plan_ref agg, bool *fits)
{
    struct plan_aggregate params;
    uint64_t n_keys = 0, n_items = 0;
    uint32_t fixed_len = 0, n_chosen = 0;
    CN_TRY(opt_read(state->arena, agg, &params, sizeof params));
    CN_TRY(plan_list_count(state->arena, params.keys, &n_keys));
    CN_TRY(plan_list_count(state->arena, params.functions, &n_items));
    *fits = n_keys >= 1 && n_keys <= OPT_HASH_KEYS_MAX;
    for (uint64_t at = 0; at < n_items && *fits; at++) {
        plan_ref ref = 0;
        struct plan_agg_item item;
        uint64_t n_args = 0;
        CN_TRY(plan_list_get(state->arena, params.functions, at, &ref));
        CN_TRY(opt_read(state->arena, ref, &item, sizeof item));
        CN_TRY(plan_list_count(state->arena, item.args, &n_args));
        const struct func_entry *entry = exec_func_get(state->funcs, item.func);
        *fits = entry != nullptr && entry->impl != nullptr &&
                (entry->kind == FUNC_AGGREGATE || entry->kind == FUNC_AGGREGATE_COLLECTING) && item.order_by == 0 &&
                n_args <= OPT_HASH_ARGS_MAX;
        if (!*fits) break;
        if (exec_agg_chooses(entry->impl))
            *fits = ++n_chosen <= EXEC_AGG_CHOSEN_MAX;
        else
            *fits = item.distinct == 0 && exec_agg_fixed(entry->impl, &fixed_len);
    }
    return CN_OK;
}

/* A global count of distinct values needs only the argument. Retain the count for nulls and empty inputs. */
static cn_status opt_count_distinct(struct opt_state *state, plan_ref agg, plan_ref sort, plan_ref fanout,
                                    const struct plan_node *node)
{
    struct plan_aggregate params;
    struct plan_agg_item item;
    struct plan_node *pinned = nullptr;
    plan_ref ref = 0, columns = 0;
    uint64_t n = 0;
    if (node->columns == 0 || (state->cmp_mode != 0 && state->cmp_mode != VAL_CMP_CYPHER)) return CN_OK;
    CN_TRY(opt_read(state->arena, node->params, &params, sizeof params));
    if (params.keys != 0) return CN_OK;
    CN_TRY(plan_list_count(state->arena, params.functions, &n));
    if (n != 1) return CN_OK;
    CN_TRY(plan_list_get(state->arena, params.functions, 0, &ref));
    CN_TRY(opt_read(state->arena, ref, &item, sizeof item));
    if (!item.distinct || item.order_by != 0 || item.filter != 0 || item.error_rule != 0) return CN_OK;
    const struct func_entry *entry = exec_func_get(state->funcs, item.func);
    if (entry == nullptr || exec_agg_counts(entry) != EXEC_COUNTS_VALUES) return CN_OK;
    CN_TRY(plan_list_count(state->arena, item.args, &n));
    if (n != 1) return CN_OK;
    CN_TRY(plan_list_get(state->arena, node->columns, PLAN_FANOUT_VALUE, &ref));
    CN_TRY(plan_list_append(state->arena, &columns, ref));
    const struct plan_project project = {.items = item.args};
    CN_TRY(opt_new(state->arena, &project, sizeof project, &ref));
    CN_TRY(plan_node_pin(state->arena, fanout, &pinned));
    pinned->op = PLAN_OP_PROJECT;
    pinned->params = ref;
    pinned->columns = columns;
    plan_node_unpin(state->arena, fanout);
    CN_TRY(plan_node_pin(state->arena, sort, &pinned));
    pinned->op = PLAN_OP_HASH_DISTINCT;
    pinned->flags &= ~PLAN_NODE_SORT_COMBINE;
    pinned->params = 0;
    pinned->columns = columns;
    plan_node_unpin(state->arena, sort);
    item.args = 0;
    item.distinct = 0;
    params.functions = 0;
    CN_TRY(opt_expr_make(state->arena, PLAN_EXPR_COLUMN, 0, 0, nullptr, 0, &ref));
    CN_TRY(plan_list_append(state->arena, &item.args, ref));
    CN_TRY(opt_new(state->arena, &item, sizeof item, &ref));
    CN_TRY(plan_list_append(state->arena, &params.functions, ref));
    CN_TRY(opt_new(state->arena, &params, sizeof params, &ref));
    CN_TRY(plan_node_pin(state->arena, agg, &pinned));
    pinned->params = ref;
    plan_node_unpin(state->arena, agg);
    return CN_OK;
}

/* Grouping by hashing where the group order is free: an Aggregate over a combining Sort over an AggFanout whose
 * items all keep fixed states becomes the Aggregate over one HashAggregate, and a Distinct on its whole row a
 * HashDistinct. Inside an Apply the sort-based operators stay: they lead with the outer-row id and keep its order. */
static cn_status opt_hash_group(struct opt_state *state, uint64_t index, const struct plan_node *node, plan_ref ref)
{
    bool inside = false, fits = false;
    plan_ref sort_ref = 0, fanout_ref = 0;
    struct plan_node sort, fanout, *pinned = nullptr;
    uint64_t width = 0;
    if (state->funcs == nullptr || node->child_count != 1) return CN_OK;
    if (node->op != PLAN_OP_DISTINCT && node->op != PLAN_OP_AGGREGATE) return CN_OK;
    CN_TRY(opt_in_apply(state, index, &inside));
    if (inside) return CN_OK;
    if (node->op == PLAN_OP_DISTINCT) {
        struct plan_distinct params = {0};
        if (node->params != 0) CN_TRY(opt_read(state->arena, node->params, &params, sizeof params));
        CN_TRY(plan_list_count(state->arena, node->columns, &width));
        if (params.keys != 0 || width == 0 || width > OPT_HASH_KEYS_MAX) return CN_OK;
        CN_TRY(plan_node_pin(state->arena, ref, &pinned));
        pinned->op = PLAN_OP_HASH_DISTINCT;
        plan_node_unpin(state->arena, ref);
        return CN_OK;
    }
    CN_TRY(plan_list_get(state->arena, node->children, 0, &sort_ref));
    CN_TRY(opt_node_read(state->arena, sort_ref, &sort));
    if (sort.op != PLAN_OP_SORT || !(sort.flags & PLAN_NODE_SORT_COMBINE) || sort.child_count != 1) return CN_OK;
    CN_TRY(plan_list_get(state->arena, sort.children, 0, &fanout_ref));
    CN_TRY(opt_node_read(state->arena, fanout_ref, &fanout));
    if (fanout.op != PLAN_OP_AGG_FANOUT || fanout.child_count != 1) return CN_OK;
    CN_TRY(opt_hash_items(state, fanout.params, &fits));
    if (!fits) return opt_count_distinct(state, ref, sort_ref, fanout_ref, &fanout);
    // The AggFanout's own node becomes the operator, so the column remaps that reach it from its input still do.
    CN_TRY(plan_node_pin(state->arena, fanout_ref, &pinned));
    pinned->op = PLAN_OP_HASH_AGG;
    plan_node_unpin(state->arena, fanout_ref);
    CN_TRY(plan_node_pin(state->arena, ref, &pinned));
    pinned->children = sort.children;
    plan_node_unpin(state->arena, ref);
    return CN_OK;
}

/* An inner, left, semi or anti Join on keys becomes a HashJoin where its rows may come in any order and its sides can
 * run right side first: outside an Apply, with keys that are never unbound, nothing written below it, and a pair row
 * the batch holds without an overflow column. */
static cn_status opt_hash_join(struct opt_state *state, uint64_t index, const struct plan_node *node, plan_ref ref,
                               bool *hashed)
{
    struct plan_join params;
    struct plan_node *pinned = nullptr;
    bool inside = false, writes = false;
    uint64_t width = 0, pair = 0;
    *hashed = false;
    const uint8_t kind = node->join_kind;
    if (node->child_count != 2 ||
        (kind != PLAN_JOIN_INNER && kind != PLAN_JOIN_LEFT && kind != PLAN_JOIN_SEMI && kind != PLAN_JOIN_ANTI))
        return CN_OK;
    CN_TRY(opt_read(state->arena, node->params, &params, sizeof params));
    if (params.left_keys == 0 || params.missing_rule == PLAN_UNBOUND_COMPATIBLE) return CN_OK;
    CN_TRY(plan_list_count(state->arena, node->columns, &width));
    if (width == 0) return CN_OK;
    for (uint32_t side = 0; side < 2; side++) {
        plan_ref child = 0;
        struct plan_node input;
        uint64_t side_width = 0;
        CN_TRY(plan_list_get(state->arena, node->children, side, &child));
        CN_TRY(opt_node_read(state->arena, child, &input));
        CN_TRY(plan_list_count(state->arena, input.columns, &side_width));
        if (side_width == 0) return CN_OK;
        pair += side_width;
    }
    // An inner join keeps room for the count column a later rewrite may add.
    if (pair + (kind == PLAN_JOIN_INNER) >= EXEC_COLS_MAX) return CN_OK;
    CN_TRY(opt_in_apply(state, index, &inside));
    if (inside) return CN_OK;
    CN_TRY(opt_subtree_find(state->arena, ref, opt_writes, &writes));
    if (writes) return CN_OK;
    CN_TRY(plan_node_pin(state->arena, ref, &pinned));
    pinned->op = PLAN_OP_HASH_JOIN;
    plan_node_unpin(state->arena, ref);
    *hashed = true;
    return CN_OK;
}

/* After the second Eager pass: records for the Eagers it inserted, and the early-stop hints. */
static cn_status opt_finish_one(struct opt_state *state, uint64_t index)
{
    plan_ref rec_ref = 0;
    struct opt_rec rec;
    struct plan_node node;
    CN_TRY(opt_rec_get(state, index, &rec_ref, &rec));
    CN_TRY(opt_node_read(state->arena, rec.node, &node));
    if (node.physical == 0 && node.child_count > 0) {
        plan_ref child_ref = 0;
        struct plan_node child;
        struct plan_physical below;
        CN_TRY(plan_list_get(state->arena, node.children, 0, &child_ref));
        CN_TRY(opt_node_read(state->arena, child_ref, &child));
        CN_TRY(opt_read(state->arena, child.physical, &below, sizeof below));
        uint64_t width = 0;
        CN_TRY(plan_list_count(state->arena, child.columns, &width));
        // An Eager is a temp stream written and read once: the rows of its input.
        const struct opt_est est = {.card = below.card, .stats = below.stats_used};
        CN_TRY(opt_physical_set(state, rec.node, &est, width));
    }
    if (node.op == PLAN_OP_LIMIT && node.child_count == 1) CN_TRY(opt_early_stop(state, &node));
    bool hashed = false;
    if (node.op == PLAN_OP_JOIN && !(state->flags & OPT_REWRITES_OFF))
        CN_TRY(opt_hash_join(state, index, &node, rec.node, &hashed));
    if (node.op == PLAN_OP_JOIN && !hashed) CN_TRY(opt_join_sorts(state, index));
    if (hashed) CN_TRY(opt_join_filter(state, rec.parent, rec.node));
    if (state->flags & OPT_REWRITES_OFF) return CN_OK;
    CN_TRY(opt_hash_group(state, index, &node, rec.node));
    CN_TRY(opt_far_label(state, rec.node, &node));
    CN_TRY(opt_adjacency(state, rec.node));
    if (node.op == PLAN_OP_APPLY) CN_TRY(opt_outer_row_tag(state, rec.node));
    if (node.op == PLAN_OP_PROJECT) CN_TRY(opt_cols_order(state, index));
    if (node.op == PLAN_OP_SCAN) CN_TRY(opt_scan_props(state, index));
    return CN_OK;
}

/* After every entry is finished, so a label test or a join's Filter has reached its operator: the rewrites that read
 * the finished shape below an entry. */
static cn_status opt_count_one(struct opt_state *state, uint64_t index)
{
    plan_ref rec_ref = 0;
    struct opt_rec rec;
    struct plan_node node;
    bool inside = false;
    if (state->flags & OPT_REWRITES_OFF) return CN_OK;
    CN_TRY(opt_rec_get(state, index, &rec_ref, &rec));
    CN_TRY(opt_node_read(state->arena, rec.node, &node));
    // A lower label filter may have become the expansion in the finishing pass.
    if (node.op == PLAN_OP_FILTER) return opt_far_label(state, rec.node, &node);
    if (node.op != PLAN_OP_AGGREGATE) return CN_OK;
    // Inside an Apply every row carries its outer row's id, which a count in place of rows would drop.
    CN_TRY(opt_in_apply(state, index, &inside));
    return inside ? CN_OK : opt_count_rows(state, rec.node);
}

static cn_status opt_place(struct opt_state *state)
{
    struct plan_node root;
    struct plan_physical physical;
    CN_TRY(opt_node_read(state->arena, state->root, &root));
    CN_TRY(opt_read(state->arena, root.physical, &physical, sizeof physical));
    physical.recorded = state->recorded;
    CN_TRY(opt_write(state->arena, root.physical, &physical, sizeof physical));
    // A physical read set the logical node did not declare (a Seek's index) gets its barrier here.
    return plan_place_eager(state->arena, state->root);
}

static cn_status opt_turn(struct opt_state *state)
{
    uint32_t budget = OPT_TURN_ITEMS;
    bool done = false;
    while (budget > 0 && state->phase != OPT_PHASE_DONE) {
        switch (state->phase) {
        case OPT_PHASE_COUNTS: {
            double nodes = 0, rels = 0;
            struct plan_sem sem;
            CN_TRY(opt_count(state, STAT_NODES, 0, 0, &nodes));
            CN_TRY(opt_count(state, STAT_RELS, 0, 0, &rels));
            CN_TRY(plan_sem_get(state->arena, &sem));
            state->nodes_all = (int64_t)nodes;
            state->rels_all = (int64_t)rels;
            state->cmp_mode = sem.cmp_mode;
            budget--;
            // With rewrites off no access path but the logical one is chosen: the catalog is not read.
            if (!(state->flags & OPT_REWRITES_OFF)) {
                store_constraints_open(state->txn, state->graph, &state->cat);
                state->phase = OPT_PHASE_CATALOG;
            } else {
                CN_TRY(opt_walk_start(state, state->logical_root));
                state->phase = OPT_PHASE_COPY_WALK;
            }
            break;
        }
        case OPT_PHASE_CATALOG:
            CN_TRY(opt_catalog_step(state, &budget, &done));
            if (!done) break;
            CN_TRY(opt_walk_start(state, state->logical_root));
            state->phase = OPT_PHASE_COPY_WALK;
            break;
        case OPT_PHASE_COPY_WALK:
        case OPT_PHASE_PASS_WALK:
        case OPT_PHASE_BUILD_WALK:
        case OPT_PHASE_EAGER_WALK:
            CN_TRY(opt_walk_step(state, &budget, &done));
            if (!done) break;
            state->phase++;
            state->cursor = state->phase == OPT_PHASE_PASS || state->phase == OPT_PHASE_EAGER ? 0 : state->n_entries;
            state->rule = 0;
            state->counted = 0;
            break;
        case OPT_PHASE_COPY: {
            if (state->cursor > 0) {
                CN_TRY(opt_copy_one(state, state->cursor - 1));
                state->cursor--;
                budget--;
                break;
            }
            plan_ref ref = 0;
            struct opt_rec rec;
            CN_TRY(opt_rec_get(state, 0, &ref, &rec));
            state->root = rec.copy;
            state->pass = 0;
            state->changed = false;
            CN_TRY(opt_walk_start(state, state->root));
            state->phase = (state->flags & OPT_REWRITES_OFF) ? OPT_PHASE_BUILD_WALK : OPT_PHASE_PASS_WALK;
            break;
        }
        case OPT_PHASE_PASS:
            if (state->cursor < state->n_entries) {
                CN_TRY(opt_rewrite_one(state, state->rule, state->cursor));
                state->cursor++;
                budget--;
                break;
            }
            state->cursor = 0;
            if (++state->rule < OPT_RULES) break;
            // A fixed number of passes at most: the plan after the last is the result even if one more would change it.
            state->pass++;
            CN_TRY(opt_walk_start(state, state->root));
            state->phase = state->changed && state->pass < OPT_PASS_MAX ? OPT_PHASE_PASS_WALK : OPT_PHASE_BUILD_WALK;
            state->changed = false;
            break;
        case OPT_PHASE_BUILD: {
            if (state->cursor == 0) {
                CN_TRY(opt_place(state));
                CN_TRY(opt_walk_start(state, state->root));
                state->phase = OPT_PHASE_EAGER_WALK;
                budget--;
                break;
            }
            uint64_t index = state->cursor - 1;
            bool started = false;
            CN_TRY(opt_build_one(state, index));
            CN_TRY(opt_order_start(state, index, &started));
            state->cursor--;
            budget--;
            if (started) state->phase = OPT_PHASE_ORDER;
            break;
        }
        case OPT_PHASE_ORDER:
            CN_TRY(opt_order_step(state, &budget, &done));
            if (done) state->phase = OPT_PHASE_BUILD;
            break;
        case OPT_PHASE_EAGER:
            if (state->n_commit > 0) {
                CN_TRY(opt_cols_commit_step(state));
                budget--;
                break;
            }
            if (state->cursor < state->n_entries) {
                CN_TRY(opt_finish_one(state, state->cursor));
                state->cursor++;
                budget--;
                break;
            }
            if (state->counted < state->n_entries) {
                // Apply the remaining endpoint filters before their parent counts inspect the finished input.
                CN_TRY(opt_count_one(state, state->n_entries - 1 - state->counted));
                state->counted++;
                budget--;
                break;
            }
            struct base_error local = {0};
            // The statement's error object carries what the final check refused.
            CN_TRY(plan_validate(state->arena, state->root, state->run->error != nullptr ? state->run->error : &local));
            state->result = state->root;
            state->phase = OPT_PHASE_DONE;
            break;
        default: CN_ASSERT(false); return CN_ERR_INTERNAL;
        }
    }
    return CN_OK;
}

cn_status opt_open(struct opt *opt, struct plan_arena *arena, plan_ref logical_root, const struct opt_env *env)
{
    *opt = (struct opt){0};
    struct opt_state *state = opt_st(opt);
    *state = (struct opt_state){.arena = arena,
                                .txn = env->txn,
                                .run = env->run,
                                .costs = env->costs,
                                .graph = env->graph,
                                .flags = env->flags,
                                .logical_root = logical_root,
                                .funcs = env->funcs};
    return CN_OK;
}

cn_status opt_step(struct opt *opt, bool *done)
{
    struct opt_state *state = opt_st(opt);
    *done = false;
    CN_ASSERT(state->arena != nullptr);
    cn_status status = CN_OK;
    if (state->phase != OPT_PHASE_DONE) {
        status = opt_turn(state);
        plan_arena_unpin_all(state->arena);
        // Progress lives in references only: the step resumes where it stopped once frames come back.
        if (status == CN_ERR_NO_FRAME) status = CN_OK;
    }
    *done = status == CN_OK && state->phase == OPT_PHASE_DONE;
    return status;
}

plan_ref opt_result(const struct opt *opt)
{
    const struct opt_state *state = (const struct opt_state *)opt->state;
    return state->phase == OPT_PHASE_DONE ? state->result : 0;
}

void opt_close(struct opt *opt)
{
    *opt = (struct opt){0};
}
