/* GQL's parts of the binder: its function names, and EXCEPT and INTERSECT. */
#include "cy_bind.h"

#include <string.h>

static const struct {
    const char *gql, *cypher;
} aliases[] = {
    {"cardinality", "size"},
    {"ceiling", "ceil"},
    {"char_length", "size"},
    {"character_length", "size"},
    {"collect_list", "collect"},
    {"element_id", "elementId"},
    {"ln", "log"},
    {"local_datetime", "localdatetime"},
    {"local_time", "localtime"},
    {"lower", "toLower"},
    {"path_length", "length"},
    {"stddev_pop", "stDevP"},
    {"stddev_samp", "stDev"},
    {"upper", "toUpper"},
    {"zoned_datetime", "datetime"},
    {"zoned_time", "time"},
};

const char *cy_gql_alias(const char *name, uint32_t len)
{
    for (size_t i = 0; i < sizeof aliases / sizeof aliases[0]; i++) {
        const char *gql = aliases[i].gql;
        if (strlen(gql) != len) continue;
        uint32_t at = 0;
        for (; at < len; at++) {
            char c = name[at];
            if (c >= 'A' && c <= 'Z') c |= 0x20;
            if (c != gql[at]) break;
        }
        if (at == len) return aliases[i].cypher;
    }
    return nullptr;
}

/* Columns first to first + count - 1 of the input, then extra, as a Project over input. */
static cn_status keep_columns(struct cy_bind *bind, plan_ref input, uint32_t first, uint32_t count, plan_ref extra,
                              plan_ref *out)
{
    struct plan_project record = {0};
    for (uint32_t col = first; col < first + count; col++) {
        plan_ref expr = 0;
        CN_TRY(cy_column(bind, col, &expr));
        CN_TRY(cy_append(bind, &record.items, expr));
    }
    if (extra != 0) CN_TRY(cy_append(bind, &record.items, extra));
    return cy_node(bind, PLAN_OP_PROJECT, input, &record, sizeof record, out);
}

/* Branch b's columns in the first branch's order, then n marks, 1 at b and 0 elsewhere. */
static cn_status tag_branch(struct cy_bind *bind, plan_ref plan, plan_ref map, uint64_t n_cols, uint64_t b, uint64_t n,
                            plan_ref *out)
{
    struct plan_project record = {0};
    for (uint64_t j = 0; j < n_cols; j++) {
        uint64_t col = 0;
        plan_ref expr = 0;
        CN_TRY(cy_get(bind, map, j, &col));
        CN_TRY(cy_column(bind, (uint32_t)col, &expr));
        CN_TRY(cy_append(bind, &record.items, expr));
    }
    for (uint64_t i = 0; i < n; i++) {
        plan_ref mark = 0;
        CN_TRY(cy_int(bind, i == b ? 1 : 0, &mark));
        CN_TRY(cy_append(bind, &record.items, mark));
    }
    return cy_node(bind, PLAN_OP_PROJECT, plan, &record, sizeof record, out);
}

static cn_status compare_col(struct cy_bind *bind, uint32_t col, uint8_t op, plan_ref *out)
{
    plan_ref lhs = 0, zero = 0;
    CN_TRY(cy_column(bind, col, &lhs));
    CN_TRY(cy_int(bind, 0, &zero));
    return cy_expr2(bind, PLAN_EXPR_COMPARE, op, lhs, zero, out);
}

/* EXCEPT and INTERSECT count each distinct row in every branch: a Union of the branches, each with a mark column per
 * branch, grouped on the row with the sum of each mark. DISTINCT keeps the rows the counts allow; ALL repeats each row
 * max(0, c0 - c1 - ...) times for EXCEPT and min(c0, c1, ...) for INTERSECT. */
cn_status cy_gql_conjunction(struct cy_bind *bind, plan_ref branches, plan_ref branch_names, bool intersect, bool all,
                             uint64_t pos, plan_ref *out)
{
    uint64_t n = 0, n_cols = 0;
    plan_ref maps = 0, names = 0, plan = 0;
    CN_TRY(plan_list_count(bind->arena, branches, &n));
    CN_TRY(cy_union_maps(bind, branch_names, n, pos, &maps));
    CN_TRY(cy_get(bind, branch_names, 0, &names));
    CN_TRY(plan_list_count(bind->arena, names, &n_cols));
    const uint32_t k = (uint32_t)n_cols, width = (uint32_t)(n_cols + n);

    struct plan_set_op union_record = {.by_name = PLAN_UNION_BY_POSITION};
    plan_ref tagged = 0;
    for (uint64_t b = 0; b < n; b++) {
        plan_ref branch = 0, map = 0, one = 0, identity = 0;
        CN_TRY(cy_get(bind, branches, b, &branch));
        CN_TRY(cy_get(bind, maps, b, &map));
        CN_TRY(tag_branch(bind, branch, map, n_cols, b, n, &one));
        CN_TRY(cy_append(bind, &tagged, one));
        for (uint32_t col = 0; col < width; col++) CN_TRY(cy_append(bind, &identity, col));
        CN_TRY(cy_append(bind, &union_record.columns, identity));
    }
    for (uint64_t b = 0; b < n; b++) {
        plan_ref one = 0;
        CN_TRY(cy_get(bind, tagged, b, &one));
        if (b == 0)
            CN_TRY(cy_node(bind, PLAN_OP_UNION, one, &union_record, sizeof union_record, &plan));
        else
            CN_TRY(plan_node_child_add(bind->arena, plan, one));
    }

    struct plan_aggregate group = {0};
    for (uint32_t col = 0; col < k; col++) {
        plan_ref key = 0;
        CN_TRY(cy_column(bind, col, &key));
        CN_TRY(cy_append(bind, &group.keys, key));
    }
    for (uint32_t i = 0; i < n; i++) {
        plan_ref args = 0, mark = 0, item = 0;
        CN_TRY(cy_column(bind, k + i, &mark));
        CN_TRY(cy_append(bind, &args, mark));
        CN_TRY(cy_agg_item(bind, pos, (const uint8_t *)"sum", 3, args, 1, false, &item));
        CN_TRY(cy_append(bind, &group.functions, item));
    }
    CN_TRY(cy_node(bind, PLAN_OP_AGGREGATE, plan, &group, sizeof group, &plan));

    if (!all) {
        struct plan_filter filter = {0};
        for (uint32_t i = 0; i < n; i++) {
            plan_ref test = 0;
            const uint8_t op = intersect || i == 0 ? PLAN_CMP_GT : PLAN_CMP_EQ;
            CN_TRY(compare_col(bind, k + i, op, &test));
            CN_TRY(cy_and(bind, filter.predicate, test, &filter.predicate));
        }
        CN_TRY(cy_node(bind, PLAN_OP_FILTER, plan, &filter, sizeof filter, &plan));
        return keep_columns(bind, plan, 0, k, 0, out);
    }

    // The repeat count goes in column width, then range(1, count) is unwound into column width + 1.
    plan_ref count = 0;
    CN_TRY(cy_column(bind, k, &count));
    for (uint32_t i = 1; i < n; i++) {
        plan_ref next = 0;
        CN_TRY(cy_column(bind, k + i, &next));
        if (!intersect) {
            CN_TRY(cy_expr2(bind, PLAN_EXPR_ARITH, PLAN_ARITH_SUB, count, next, &count));
            continue;
        }
        plan_ref less = 0, smaller = 0, again = 0, choice = 0;
        CN_TRY(cy_expr2(bind, PLAN_EXPR_COMPARE, PLAN_CMP_LT, next, count, &less));
        CN_TRY(cy_column(bind, k + i, &smaller));
        CN_TRY(cy_expr_new(bind, PLAN_EXPR_CASE, PLAN_CASE_SEARCHED, 0, 0, &choice));
        CN_TRY(cy_expr_add(bind, choice, less));
        CN_TRY(cy_expr_add(bind, choice, smaller));
        if (i == 1)
            CN_TRY(cy_column(bind, k, &again));
        else
            CN_TRY(cy_column(bind, width, &again));
        CN_TRY(cy_expr_add(bind, choice, again));
        // Each step's minimum is a column of its own, so no expression is shared between two trees.
        struct plan_project step = {.keep_input = 1};
        if (i > 1) {
            step.keep_input = 0;
            CN_TRY(keep_columns(bind, plan, 0, width, choice, &plan));
        } else {
            CN_TRY(cy_append(bind, &step.items, choice));
            CN_TRY(cy_node(bind, PLAN_OP_PROJECT, plan, &step, sizeof step, &plan));
        }
        CN_TRY(cy_column(bind, width, &count));
    }
    if (!intersect) CN_TRY(keep_columns(bind, plan, 0, width, count, &plan));
    plan_ref range_args[2] = {0}, range = 0;
    CN_TRY(cy_int(bind, 1, &range_args[0]));
    CN_TRY(cy_column(bind, width, &range_args[1]));
    CN_TRY(cy_call(bind, pos, "range", range_args, 2, true, &range));
    struct plan_unwind unwind = {.list = range, .out_col = width + 1};
    CN_TRY(cy_node(bind, PLAN_OP_UNWIND, plan, &unwind, sizeof unwind, &plan));
    return keep_columns(bind, plan, 0, k, 0, out);
}
