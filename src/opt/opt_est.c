/* Estimates: the exact counts recorded for the plan cache, label expressions, filter selectivity from histograms or the
 * defaults, and the rows, pages and spill of each operator from its inputs. */
#include "opt_internal.h"

#include <math.h>

/* An exact count at the snapshot, recorded for the plan cache's staleness check. A plan holds a label or type by
 * its name: one the dictionary has is counted by its id, and one it lacks counts 0 and is recorded with its name
 * record. */
cn_status opt_count(struct opt_state *state, uint8_t stat, uint64_t subject, plan_ref name, double *out)
{
    int64_t value = 0;
    if (name != 0) {
        bool resolves = false;
        CN_TRY(opt_name_resolves(state->arena, state->txn, name, &resolves, &subject));
        if (resolves && subject != PLAN_ID_ANY) name = 0;
    }
    if (name == 0) {
        const uint64_t key[3] = {subject, 0, 0};
        CN_TRY(store_stat_estimate(state->txn, state->graph, stat, key, &value));
        if (value < 0) value = 0; // a torn sum on a consistent store never happens; estimates stay sane anyway
    }
    struct plan_stat_record rec = {.stat = stat, .subject = subject, .value = (uint64_t)value, .name = name};
    plan_ref ref = 0;
    CN_TRY(plan_arena_new(state->arena, &rec, sizeof rec, &ref));
    CN_TRY(plan_list_append(state->arena, &state->recorded, ref));
    *out = (double)value;
    return CN_OK;
}

struct plan_card opt_card3(double est, double lower, double upper)
{
    upper = opt_clamp(upper);
    lower = opt_clamp(lower);
    if (lower > upper) lower = upper;
    est = opt_clamp(est);
    if (est < lower) est = lower;
    if (est > upper) est = upper;
    return (struct plan_card){est, lower, upper};
}

enum : uint32_t { OPT_LABEL_DEPTH = 16 };

/* The element count of a label or type expression: exact for one name, combined for AND, OR and NOT. all is the count
 * of every node (or relationship). The walk uses a fixed stack, and a deeper expression gets the full range. */
cn_status opt_label_card(struct opt_state *state, plan_ref root, uint8_t stat, double all, struct plan_card *out)
{
    struct frame {
        struct plan_expr expr;
        uint32_t next;
        struct plan_card acc;
    } stack[OPT_LABEL_DEPTH];
    uint32_t depth = 0;
    struct plan_card done = {all, all, all};
    plan_ref next = root;
    for (;;) {
        if (next != 0) {
            struct plan_expr expr;
            CN_TRY(plan_arena_read(state->arena, next, &expr, sizeof expr));
            bool inner = expr.kind == PLAN_EXPR_AND || expr.kind == PLAN_EXPR_OR || expr.kind == PLAN_EXPR_NOT;
            if (!inner) {
                if (expr.kind == PLAN_EXPR_LABEL) {
                    double n = 0;
                    CN_TRY(opt_count(state, stat, expr.arg, expr.arg == PLAN_ID_ANY ? expr.aux : 0, &n));
                    done = (struct plan_card){n, n, n};
                } else {
                    done = (struct plan_card){all, 0, all};
                }
                next = 0;
            } else if (depth == OPT_LABEL_DEPTH) {
                *out = opt_card3(all, 0, all);
                return CN_OK;
            } else {
                struct plan_card acc =
                    expr.kind == PLAN_EXPR_OR ? (struct plan_card){0, 0, 0} : (struct plan_card){all, all, all};
                stack[depth++] = (struct frame){.expr = expr, .acc = acc};
                next = 0;
                continue;
            }
        }
        if (depth == 0) break;
        struct frame *frame = &stack[depth - 1];
        if (frame->next > 0) {
            struct plan_card child = done, acc = frame->acc;
            if (frame->expr.kind == PLAN_EXPR_AND)
                frame->acc =
                    (struct plan_card){opt_mul(acc.est, child.est) / opt_max(all, 1),
                                       opt_max(0, acc.lower + child.lower - all), opt_min(acc.upper, child.upper)};
            else if (frame->expr.kind == PLAN_EXPR_OR)
                frame->acc =
                    (struct plan_card){opt_min(opt_add(acc.est, child.est), all), opt_max(acc.lower, child.lower),
                                       opt_min(opt_add(acc.upper, child.upper), all)};
            else
                frame->acc = (struct plan_card){opt_max(0, all - child.est), opt_max(0, all - child.upper),
                                                opt_max(0, all - child.lower)};
        }
        if (frame->next < frame->expr.child_count) {
            CN_TRY(plan_list_get(state->arena, frame->expr.children, frame->next++, &next));
            continue;
        }
        done = frame->acc;
        depth--;
    }
    *out = opt_card3(done.est, done.lower, done.upper);
    return CN_OK;
}

static cn_status opt_child(struct opt_state *state, const struct plan_expr *expr, uint32_t index, struct plan_expr *out,
                           plan_ref *ref)
{
    CN_TRY(plan_list_get(state->arena, expr->children, index, ref));
    return plan_arena_read(state->arena, *ref, out, sizeof *out);
}

static uint8_t opt_element_of(const struct plan_expr *operand)
{
    const uint32_t rel = 1u << FMT_TAG_RELATIONSHIP;
    return operand->type.tags == rel ? PLAN_ELEMENT_RELATIONSHIP : PLAN_ELEMENT_NODE;
}

/* One comparison of a property with a literal: from the histogram when ANALYZE wrote one. */
static cn_status opt_compare_sel(struct opt_state *state, const struct plan_expr *expr, double rows, bool *exact,
                                 double *sel)
{
    *sel = expr->op == PLAN_CMP_EQ ? 1 / sqrt(opt_max(rows, 1)) : 1.0 / 3;
    if (expr->child_count != 2) return CN_OK;
    struct plan_expr lhs, rhs, element;
    plan_ref lhs_ref = 0, rhs_ref = 0, element_ref = 0;
    CN_TRY(opt_child(state, expr, 0, &lhs, &lhs_ref));
    CN_TRY(opt_child(state, expr, 1, &rhs, &rhs_ref));
    uint8_t oper = expr->op;
    if (rhs.kind == PLAN_EXPR_PROP && lhs.kind == PLAN_EXPR_CONST) {
        struct plan_expr swap = lhs;
        lhs = rhs;
        rhs = swap;
        rhs_ref = lhs_ref;
        // a < x is x > a
        oper = oper == PLAN_CMP_LT   ? PLAN_CMP_GT
               : oper == PLAN_CMP_LE ? PLAN_CMP_GE
               : oper == PLAN_CMP_GT ? PLAN_CMP_LT
               : oper == PLAN_CMP_GE ? PLAN_CMP_LE
                                     : oper;
    }
    // A parameter keeps the defaults, so the plan never follows the first value it sees.
    if (lhs.kind != PLAN_EXPR_PROP || rhs.kind != PLAN_EXPR_CONST || lhs.arg == PLAN_ID_ANY || lhs.child_count != 1 ||
        oper == PLAN_CMP_NE)
        return CN_OK;
    CN_TRY(opt_child(state, &lhs, 0, &element, &element_ref));
    double hist = 0;
    bool found = false;
    CN_TRY(opt_hist_selectivity(state, lhs.arg, opt_element_of(&element), oper, rhs_ref, &found, &hist));
    if (found) {
        *sel = hist;
        *exact = true;
    }
    return CN_OK;
}

/* The fraction of rows that a predicate keeps: 1/sqrt(rows) for an equality, the property's value count for IS NULL,
 * histograms where ANALYZE wrote them, and 1/3 for everything else. Conjuncts are taken as independent. */
cn_status opt_selectivity(struct opt_state *state, plan_ref pred, double rows, uint8_t element, uint8_t *stats,
                          double *out)
{
    *out = 1;
    if (pred == 0) return CN_OK;
    struct plan_expr top;
    CN_TRY(plan_arena_read(state->arena, pred, &top, sizeof top));
    uint32_t n = top.kind == PLAN_EXPR_AND ? top.child_count : 1;
    double all = (double)(element == PLAN_ELEMENT_RELATIONSHIP ? state->rels_all : state->nodes_all);
    for (uint32_t index = 0; index < n; index++) {
        struct plan_expr expr = top;
        plan_ref ref = 0;
        if (top.kind == PLAN_EXPR_AND) CN_TRY(opt_child(state, &top, index, &expr, &ref));
        double sel = 1.0 / 3;
        bool exact = false, hist = false;
        if (expr.kind == PLAN_EXPR_COMPARE) {
            CN_TRY(opt_compare_sel(state, &expr, rows, &hist, &sel));
        } else if (expr.kind == PLAN_EXPR_IS_NULL && expr.child_count == 1) {
            struct plan_expr prop;
            CN_TRY(opt_child(state, &expr, 0, &prop, &ref));
            if (prop.kind == PLAN_EXPR_PROP && prop.arg != PLAN_ID_ANY && all > 0) {
                int64_t values = 0;
                const uint64_t key[3] = {prop.arg, element, 0};
                CN_TRY(store_stat_estimate(state->txn, state->graph, STAT_PROP_VALUES, key, &values));
                double with = opt_min(opt_max((double)values, 0) / all, 1);
                sel = expr.op == 1 ? with : 1 - with;
                exact = true;
            }
        }
        *stats |= hist ? PLAN_STATS_HIST : exact ? PLAN_STATS_EXACT : PLAN_STATS_DEFAULT;
        *out = opt_mul(*out, sel);
    }
    return CN_OK;
}

cn_status opt_scan_est(struct opt_state *state, const struct plan_scan *params, struct opt_est *out)
{
    double nodes = (double)state->nodes_all, rels = (double)state->rels_all;
    struct store_shape shape = {0};
    uint16_t keyspace = FMT_KS_NODE;
    *out = (struct opt_est){.stats = PLAN_STATS_EXACT};
    if (params->element == PLAN_ELEMENT_RELATIONSHIP) {
        keyspace = FMT_KS_RTYPE;
        if (params->labels != 0)
            CN_TRY(opt_label_card(state, params->labels, STAT_RELS, rels, &out->card));
        else
            out->card = opt_card3(rels, rels, rels);
    } else if (params->element == PLAN_ELEMENT_QUAD) {
        double quads = 0;
        keyspace = 0;
        CN_TRY(opt_count(state, STAT_QUADS, 0, 0, &quads));
        out->card = opt_card3(quads, 0, quads);
    } else if (params->labels != 0) {
        keyspace = FMT_KS_LABEL;
        CN_TRY(opt_label_card(state, params->labels, STAT_NODES, nodes, &out->card));
    } else {
        out->card = opt_card3(nodes, nodes, nodes);
    }
    if (keyspace != 0) CN_TRY(store_tree_shape(state->txn, keyspace, state->graph, 0, &shape));
    if (shape.entries > 0) out->pages = opt_mul(out->card.est, (double)shape.pages / (double)shape.entries);
    double sel = 1;
    uint8_t element = params->element == PLAN_ELEMENT_RELATIONSHIP ? PLAN_ELEMENT_RELATIONSHIP : PLAN_ELEMENT_NODE;
    CN_TRY(opt_selectivity(state, params->predicate, out->card.est, element, &out->stats, &sel));
    out->card = opt_card3(opt_mul(out->card.est, sel), params->predicate ? 0 : out->card.lower, out->card.upper);
    return CN_OK;
}

double opt_mean_degree(const struct opt_state *state, const struct plan_card *typed, uint8_t direction)
{
    double both = direction == PLAN_DIR_BOTH ? 2 : 1;
    return opt_mul(both, typed->est / opt_max((double)state->nodes_all, 1));
}

cn_status opt_path_card(struct opt_state *state, const struct plan_path_search *params, struct plan_card input,
                        struct plan_card *out)
{
    uint64_t n = 0;
    bool hops = false;
    CN_TRY(plan_list_count(state->arena, params->transitions, &n));
    for (uint64_t at = 0; at < n && !hops; at++) {
        plan_ref ref = 0;
        struct plan_path_transition move;
        CN_TRY(plan_list_get(state->arena, params->transitions, at, &ref));
        CN_TRY(plan_arena_read(state->arena, ref, &move, sizeof move));
        hops = move.direction != 0;
    }
    // Moves without a relationship stay on the start node, so the row count expects no hop.
    double degree = hops ? opt_max((double)state->rels_all / opt_max((double)state->nodes_all, 1), 1) : 1;
    *out = opt_card3(opt_mul(input.est, degree), 0, OPT_CLAMP_MAX);
    return CN_OK;
}

cn_status opt_expand_est(struct opt_state *state, const struct plan_expand *params, struct plan_card input,
                         struct opt_est *out)
{
    double rels = (double)state->rels_all;
    struct plan_card typed = {rels, rels, rels};
    if (params->types != 0) CN_TRY(opt_label_card(state, params->types, STAT_RELS, rels, &typed));
    double mean = opt_mean_degree(state, &typed, params->direction);
    double max_degree = opt_mul(params->direction == PLAN_DIR_BOTH ? 2 : 1, typed.upper);
    *out = (struct opt_est){.stats = PLAN_STATS_EXACT | PLAN_STATS_DEFAULT};
    out->pages = input.est;
    if (params->flags & PLAN_PARAM_TO_BOUND)
        out->card = opt_card3(opt_mul(input.est, opt_min(mean, 1)), 0, opt_mul(input.upper, max_degree));
    else
        out->card = opt_card3(opt_mul(input.est, mean), 0, opt_mul(input.upper, max_degree));
    if (params->where != 0) {
        double share = 1;
        CN_TRY(opt_selectivity(state, params->where, (double)state->nodes_all, PLAN_ELEMENT_NODE, &out->stats, &share));
        out->card.est = opt_mul(out->card.est, share);
    }
    if (params->flags & PLAN_PARAM_OPTIONAL)
        out->card = opt_card3(opt_max(out->card.est, input.est), input.lower, opt_max(out->card.upper, input.upper));
    return CN_OK;
}

struct plan_card opt_join_card(uint8_t kind, bool keyed, struct plan_card left, struct plan_card right)
{
    double inner =
        keyed ? opt_mul(left.est, right.est) / opt_max(opt_max(left.est, right.est), 1) : opt_mul(left.est, right.est);
    double upper = opt_mul(left.upper, right.upper);
    switch (kind) {
    case PLAN_JOIN_LEFT: return opt_card3(opt_max(inner, left.est), left.lower, opt_add(upper, left.upper));
    case PLAN_JOIN_SEMI: return opt_card3(left.est / 2, 0, left.upper);
    case PLAN_JOIN_MARK: return left;
    default: return opt_card3(inner, 0, upper);
    }
}

cn_status opt_seek_rows(struct opt_state *state, const struct plan_seek *params, double *all, double *matches)
{
    uint64_t n = 0;
    struct opt_index index = {.n_props = 1};
    *all = (double)state->nodes_all;
    CN_TRY(plan_list_count(state->arena, state->indexes, &n));
    for (uint64_t at = 0; at < n; at++) {
        plan_ref ref = 0;
        struct opt_index one;
        CN_TRY(plan_list_get(state->arena, state->indexes, at, &ref));
        CN_TRY(plan_arena_read(state->arena, ref, &one, sizeof one));
        if (one.id != params->index) continue;
        index = one;
        CN_TRY(opt_count(state, one.element == CAT_ELEM_REL ? STAT_RELS : STAT_NODES, one.label, 0, all));
        break;
    }
    *matches = params->bounds != 0 ? *all / 3 : *all;
    for (uint32_t at = 0; at < index.n_props && params->bounds == 0; at++) *matches /= sqrt(opt_max(*all, 1));
    if (index.unique && params->bounds == 0) *matches = opt_min(*matches, 1);
    return CN_OK;
}

cn_status opt_estimate(struct opt_state *state, const struct plan_node *node, const struct plan_card *inputs,
                       struct plan_card sum, struct opt_est *out)
{
    struct plan_card one = {1, 1, 1}, input = node->child_count > 0 ? inputs[0] : one;
    *out = (struct opt_est){.card = input};
    switch (node->op) {
    case PLAN_OP_SCAN: {
        struct plan_scan params;
        CN_TRY(plan_arena_read(state->arena, node->params, &params, sizeof params));
        CN_TRY(opt_scan_est(state, &params, out));
        // A Scan with an input runs once per input row.
        if (node->child_count > 0)
            out->card = opt_card3(opt_mul(out->card.est, input.est), 0, opt_mul(out->card.upper, input.upper));
        return CN_OK;
    }
    case PLAN_OP_EXPAND:
    case PLAN_OP_EXPAND_INTO: {
        struct plan_expand params;
        CN_TRY(plan_arena_read(state->arena, node->params, &params, sizeof params));
        return opt_expand_est(state, &params, input, out);
    }
    case PLAN_OP_PATH_SEARCH: {
        struct plan_path_search params;
        CN_TRY(plan_arena_read(state->arena, node->params, &params, sizeof params));
        out->stats = PLAN_STATS_DEFAULT;
        return opt_path_card(state, &params, input, &out->card);
    }
    case PLAN_OP_FILTER: {
        struct plan_filter params;
        double sel = 1;
        CN_TRY(plan_arena_read(state->arena, node->params, &params, sizeof params));
        CN_TRY(opt_selectivity(state, params.predicate, input.est, PLAN_ELEMENT_NODE, &out->stats, &sel));
        out->card = opt_card3(opt_mul(input.est, sel), 0, input.upper);
        return CN_OK;
    }
    case PLAN_OP_VALUES: {
        struct plan_values params;
        CN_TRY(plan_arena_read(state->arena, node->params, &params, sizeof params));
        out->card = opt_card3(params.n_rows, params.n_rows, params.n_rows);
        return CN_OK;
    }
    case PLAN_OP_SEEK: {
        // Equality on a key: 1/sqrt(rows) of the indexed elements per property and input row, a third of them for a
        // range. At most all elements of the indexed label or type.
        struct plan_seek params;
        double all = 0, matches = 0;
        CN_TRY(plan_arena_read(state->arena, node->params, &params, sizeof params));
        CN_TRY(opt_seek_rows(state, &params, &all, &matches));
        out->card = opt_card3(opt_mul(input.est, matches), 0, opt_mul(input.upper, all));
        // A node id names at most one node.
        if (params.index == 0 && params.keyspace == FMT_KS_NODE) out->card = opt_card3(input.est, 0, input.upper);
        out->pages = opt_add(input.est, out->card.est);
        out->stats = PLAN_STATS_EXACT | PLAN_STATS_DEFAULT;
        return CN_OK;
    }
    case PLAN_OP_UNWIND:
    case PLAN_OP_PROCEDURE_CALL:
    case PLAN_OP_LOAD:
    case PLAN_OP_REPEAT:
        out->card = opt_card3(input.est, 0, OPT_CLAMP_MAX);
        out->stats = PLAN_STATS_DEFAULT;
        return CN_OK;
    case PLAN_OP_LIMIT:
    case PLAN_OP_TOP_K:
    case PLAN_OP_UNIQUE_RELS: out->card = opt_card3(input.est, 0, input.upper); return CN_OK;
    case PLAN_OP_DISTINCT: out->card = opt_card3(input.est, input.lower >= 1 ? 1 : 0, input.upper); return CN_OK;
    case PLAN_OP_AGGREGATE: {
        struct plan_aggregate params;
        uint64_t keys = 0;
        CN_TRY(plan_arena_read(state->arena, node->params, &params, sizeof params));
        CN_TRY(plan_list_count(state->arena, params.keys, &keys));
        out->card = keys == 0 ? one : opt_card3(input.est, input.lower >= 1 ? 1 : 0, input.upper);
        return CN_OK;
    }
    case PLAN_OP_JOIN: {
        struct plan_join params;
        CN_TRY(plan_arena_read(state->arena, node->params, &params, sizeof params));
        out->card = opt_join_card(node->join_kind, params.left_keys != 0, inputs[0], inputs[1]);
        return CN_OK;
    }
    case PLAN_OP_APPLY: // the inner side's estimate is per outer row: its Argument counts one row
        out->card = opt_join_card(node->join_kind, false, inputs[0], inputs[1]);
        return CN_OK;
    case PLAN_OP_UNION: out->card = opt_card3(sum.est, sum.lower, sum.upper); return CN_OK;
    case PLAN_OP_MINUS: out->card = opt_card3(input.est, 0, input.upper); return CN_OK;
    default: return CN_OK;
    }
}

static uint64_t opt_col_end(uint32_t col)
{
    return col == PLAN_COL_NONE ? 0 : (uint64_t)col + 1;
}

cn_status opt_width(struct opt_state *state, const struct plan_node *node, const uint64_t *child_widths, uint64_t *out)
{
    uint64_t cols = 0;
    CN_TRY(plan_list_count(state->arena, node->columns, &cols));
    uint64_t input = node->child_count > 0 ? child_widths[0] : 0;
    *out = cols > 0 ? cols : input;
    if (cols > 0) return CN_OK;
    switch (node->op) {
    case PLAN_OP_SCAN: {
        struct plan_scan params;
        CN_TRY(plan_arena_read(state->arena, node->params, &params, sizeof params));
        uint64_t end = opt_col_end(params.out_col);
        *out = input > end ? input : end;
        return CN_OK;
    }
    case PLAN_OP_SEEK: {
        struct plan_seek params;
        CN_TRY(plan_arena_read(state->arena, node->params, &params, sizeof params));
        uint64_t end = opt_col_end(params.out_col);
        *out = input > end ? input : end;
        return CN_OK;
    }
    case PLAN_OP_EXPAND:
    case PLAN_OP_EXPAND_INTO: {
        struct plan_expand params;
        CN_TRY(plan_arena_read(state->arena, node->params, &params, sizeof params));
        uint64_t end = opt_col_end(params.rel_col);
        if (!(params.flags & PLAN_PARAM_TO_BOUND) && opt_col_end(params.to_col) > end) end = opt_col_end(params.to_col);
        *out = input > end ? input : end;
        return CN_OK;
    }
    case PLAN_OP_PATH_SEARCH: {
        struct plan_path_search params;
        CN_TRY(plan_arena_read(state->arena, node->params, &params, sizeof params));
        uint64_t end = opt_col_end(params.path_col), n = 0;
        if (opt_col_end(params.to_col) > end) end = opt_col_end(params.to_col);
        CN_TRY(plan_list_count(state->arena, params.bindings, &n));
        for (uint64_t at = 0; at < n; at++) {
            plan_ref entry = 0;
            CN_TRY(plan_list_get(state->arena, params.bindings, at, &entry));
            if (opt_col_end((uint32_t)entry) > end) end = opt_col_end((uint32_t)entry);
        }
        *out = input > end ? input : end;
        return CN_OK;
    }
    case PLAN_OP_JOIN: *out = child_widths[0] + child_widths[1]; return CN_OK;
    default: return CN_OK;
    }
}

cn_status opt_physical_set(struct opt_state *state, plan_ref node, const struct opt_est *est, uint64_t width)
{
    struct plan_node *pinned = nullptr;
    CN_TRY(plan_node_pin(state->arena, node, &pinned));
    uint16_t kind = pinned->op;
    plan_ref existing = pinned->physical;
    plan_node_unpin(state->arena, node);
    struct plan_physical physical = {0};
    if (existing != 0) CN_TRY(plan_arena_read(state->arena, existing, &physical, sizeof physical));
    physical.card = est->card;
    physical.pages = est->pages;
    physical.stats_used = est->stats;
    double passes = 0;
    opt_spill(kind, est->card.est, width, &physical.temp_bytes, &passes);
    if (existing != 0) return plan_arena_write(state->arena, existing, &physical, sizeof physical);
    plan_ref ref = 0;
    CN_TRY(plan_arena_new(state->arena, &physical, sizeof physical, &ref));
    CN_TRY(plan_node_pin(state->arena, node, &pinned));
    pinned->physical = ref;
    plan_node_unpin(state->arena, node);
    return CN_OK;
}
