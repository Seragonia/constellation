/* SPARQL query forms, solution modifiers and update operations (18.2.4, 18.2.5 and Update 3), and the walk that drives
 * the lowering. The walk makes one item per syntax node, once the children of the node are done. */
#include "lower.h"

#include <string.h>

static cn_status item_at(struct sparql_lower *lower, uint64_t index, struct sparql_item *out)
{
    return sparql_item_get(lower, index, out);
}

static cn_status select_item(struct sparql_lower *lower, plan_ref sym, plan_ref expr, plan_ref *list)
{
    struct sparql_select_item item = {.sym = sym, .expr = expr};
    plan_ref ref = 0;
    CN_TRY(sparql_rec_new(lower, &item, sizeof item, &ref));
    return plan_list_append(lower->arena, list, ref);
}

static cn_status term_sym(struct sparql_lower *lower, const struct sparql_item *item, plan_ref *out)
{
    struct sparql_term term;
    CN_TRY(sparql_rec_read(lower, item->a, &term, sizeof term));
    *out = term.sym;
    return CN_OK;
}

static cn_status expr_of(struct sparql_lower *lower, const struct sparql_item *item, plan_ref *out)
{
    if (item->what == ITEM_TERM) return sparql_term_expr(lower, item->a, false, out);
    *out = item->a;
    return CN_OK;
}

/* The value of an INTEGER token.  LIMIT and OFFSET beyond int64 are rejected. */
static cn_status integer_value(struct sparql_lower *lower, const struct sparql_item *token, int64_t *out)
{
    uint8_t digits[24];
    uint32_t n = 0;
    if (token->c > 19) return sparql_unsupported(lower, token->offset, "LIMIT and OFFSET above 2^63 - 1");
    CN_TRY(lang_scan_read(lower->parse->scanner, token->offset, digits, (uint32_t)token->c, &n));
    uint64_t value = 0;
    for (uint32_t i = 0; i < n; i++)
        if (ckd_mul(&value, value, 10) || ckd_add(&value, value, (uint64_t)(digits[i] - '0')) || value > INT64_MAX)
            return sparql_unsupported(lower, token->offset, "LIMIT and OFFSET above 2^63 - 1");
    *out = (int64_t)value;
    return CN_OK;
}

static cn_status modifier(struct sparql_lower *lower, uint64_t base, struct sparql_item *out)
{
    struct sparql_modifier mods = {.limit = -1, .offset = -1};
    for (uint64_t i = base; i < lower->n_items; i++) {
        struct sparql_item item;
        CN_TRY(item_at(lower, i, &item));
        if (item.kind == SPARQL_P_GROUPCLAUSE) mods.group = item.a;
        if (item.kind == SPARQL_P_HAVINGCLAUSE) mods.having = item.a;
        if (item.kind == SPARQL_P_ORDERCLAUSE) mods.order = item.a;
        if (item.kind == SPARQL_P_LIMITOFFSETCLAUSES) {
            mods.limit = (int64_t)item.a - 1;
            mods.offset = (int64_t)item.b - 1;
        }
    }
    *out = (struct sparql_item){.what = ITEM_LIST, .kind = SPARQL_P_SOLUTIONMODIFIER};
    return sparql_rec_new(lower, &mods, sizeof mods, &out->a);
}

/* The expressions of the children as a list. ORDER BY conditions become select items whose sym is 1 when descending. */
static cn_status expr_list(struct sparql_lower *lower, uint64_t base, bool order, struct sparql_item *out)
{
    *out = (struct sparql_item){.what = ITEM_LIST};
    for (uint64_t i = base; i < lower->n_items; i++) {
        struct sparql_item item;
        plan_ref expr = 0;
        CN_TRY(item_at(lower, i, &item));
        if (item.what == ITEM_TOKEN) continue;
        if (item.what == ITEM_LIST) {
            CN_TRY(plan_list_append(lower->arena, &out->a, item.a));
            continue;
        }
        CN_TRY(expr_of(lower, &item, &expr));
        if (order)
            CN_TRY(select_item(lower, (item.flags & ITEM_DESC) ? 1 : 0, expr, &out->a));
        else
            CN_TRY(plan_list_append(lower->arena, &out->a, expr));
    }
    return CN_OK;
}

static cn_status query_record(struct sparql_lower *lower, uint64_t base, uint16_t form, struct sparql_item *out)
{
    struct sparql_query qrec = {.form = form, .where = {.what = ITEM_NONE}};
    for (uint64_t i = base; i < lower->n_items; i++) {
        struct sparql_item item;
        CN_TRY(item_at(lower, i, &item));
        switch (item.what) {
        case ITEM_PATTERN:
            if (item.kind != SPARQL_P_VALUESCLAUSE) qrec.where = item;
            break;
        case ITEM_LIST:
            if (item.kind == SPARQL_P_SOLUTIONMODIFIER) {
                qrec.modifier = item.a;
            } else {
                qrec.select = item.a;
                qrec.flags = item.flags;
            }
            break;
        case ITEM_TRIPLES: qrec.templ = item.a; break;
        case ITEM_TERM: CN_TRY(plan_list_append(lower->arena, &qrec.select, item.a)); break;
        case ITEM_TOKEN:
            if (item.kind == SPARQL_T_STAR) qrec.flags |= ITEM_STAR;
            break;
        default: break;
        }
    }
    // CONSTRUCT WHERE { triples }: the template is the pattern.
    if (form == SPARQL_P_CONSTRUCTQUERY && qrec.where.what == ITEM_NONE && qrec.templ != 0)
        CN_TRY(sparql_bgp(lower, qrec.templ, 0, &qrec.where));
    if (qrec.where.what == ITEM_NONE) CN_TRY(sparql_unit(lower, &qrec.where));
    *out = (struct sparql_item){.what = ITEM_QUERY, .kind = form};
    return sparql_rec_new(lower, &qrec, sizeof qrec, &out->a);
}

/* A registry id for an aggregate. */
static cn_status agg_func(struct sparql_lower *lower, uint64_t pos, plan_ref name_ref, uint32_t argc, uint32_t *id)
{
    struct plan_name name;
    CN_TRY(sparql_rec_read(lower, name_ref, &name, sizeof name));
    plan_ref args = 0, call = 0;
    for (uint32_t i = 0; i < argc; i++) CN_TRY(plan_list_append(lower->arena, &args, 0));
    CN_TRY(sparql_call_ref(lower, pos, name.bytes, (uint32_t)name.len, args, &call));
    struct plan_expr node;
    CN_TRY(sparql_expr_read(lower, call, &node));
    *id = (uint32_t)node.arg;
    return CN_OK;
}

static cn_status int_const(struct sparql_lower *lower, int64_t number, plan_ref *out)
{
    val_ref value = {.tag = FMT_TAG_INTEGER, .u.i = number};
    return sparql_const(lower, &value, out);
}

/* The variables that SELECT * names: those in scope, in column order, without blank nodes and hidden joints. */
static cn_status visible_vars(struct sparql_lower *lower, const struct sparql_item *pattern, plan_ref *out)
{
    *out = 0;
    for (uint32_t i = 0; i < pattern->n; i++) {
        plan_ref sym_ref = 0;
        struct sparql_sym sym;
        CN_TRY(sparql_list_get(lower, pattern->b, i, &sym_ref));
        sym_ref &= ~SPARQL_MAYBE;
        if (sym_ref == 0) continue;
        CN_TRY(sparql_rec_read(lower, sym_ref, &sym, sizeof sym));
        if (sym.space == SPARQL_SYM_VAR) CN_TRY(plan_list_append(lower->arena, out, sym_ref));
    }
    return CN_OK;
}

/* COUNT(DISTINCT *) counts the distinct keys of the solution's variables. */
static cn_status solution_arg(struct sparql_lower *lower, const struct sparql_item *pattern, plan_ref *args)
{
    plan_ref vars = 0, columns = 0, key = 0;
    uint64_t count = 0;
    CN_TRY(visible_vars(lower, pattern, &vars));
    CN_TRY(sparql_list_count(lower, vars, &count));
    for (uint64_t i = 0; i < count; i++) {
        plan_ref sym = 0, arg = 0;
        uint32_t col = 0;
        CN_TRY(sparql_list_get(lower, vars, i, &sym));
        CN_TRY(sparql_column(lower, pattern->b, sym, &col));
        CN_TRY(sparql_expr(lower, PLAN_EXPR_COLUMN, 0, col, 0, &arg));
        CN_TRY(plan_list_append(lower->arena, &columns, arg));
    }
    CN_TRY(sparql_call(lower, pattern->offset, "SOLUTION KEY", 12, columns, &key));
    return plan_list_append(lower->arena, args, key);
}

/* GROUP BY and aggregates (18.2.4.1): one Aggregate with the group keys as its row, then a column for each
 * aggregate. A column without a variable has a hidden name, so a join keeps it in its place. */
static cn_status grouping(struct sparql_lower *lower, struct sparql_item *pattern, const struct sparql_modifier *mods,
                          plan_ref aggs)
{
    struct plan_aggregate record = {0};
    plan_ref vars = 0;
    uint64_t n_keys = 0, n_aggs = 0;
    CN_TRY(sparql_list_count(lower, mods->group, &n_keys));
    CN_TRY(sparql_list_count(lower, aggs, &n_aggs));
    for (uint64_t i = 0; i < n_keys; i++) {
        plan_ref ref = 0, placed = 0, name = 0;
        struct sparql_select_item key;
        CN_TRY(sparql_list_get(lower, mods->group, i, &ref));
        CN_TRY(sparql_rec_read(lower, ref, &key, sizeof key));
        CN_TRY(sparql_place(lower, pattern, key.expr, &placed));
        CN_TRY(plan_list_append(lower->arena, &record.keys, placed));
        if (key.sym == 0)
            CN_TRY(sparql_hidden_term(lower, &name));
        else
            name = key.sym;
        CN_TRY(plan_list_append(lower->arena, &vars, name | SPARQL_MAYBE));
    }
    for (uint64_t i = 0; i < n_aggs; i++) {
        plan_ref ref = 0, item_ref = 0, name = 0;
        struct sparql_agg agg;
        CN_TRY(sparql_list_get(lower, aggs, i, &ref));
        CN_TRY(sparql_rec_read(lower, ref, &agg, sizeof agg));
        struct plan_agg_item item = {.distinct = agg.distinct};
        uint64_t argc = 0;
        CN_TRY(sparql_list_count(lower, agg.args, &argc));
        for (uint64_t arg_index = 0; arg_index < argc; arg_index++) {
            plan_ref arg = 0, placed = 0;
            CN_TRY(sparql_list_get(lower, agg.args, arg_index, &arg));
            CN_TRY(sparql_place(lower, pattern, arg, &placed));
            CN_TRY(plan_list_append(lower->arena, &item.args, placed));
        }
        if (argc == 0 && agg.distinct) CN_TRY(solution_arg(lower, pattern, &item.args));
        if (agg.separator != 0) CN_TRY(plan_list_append(lower->arena, &item.args, agg.separator));
        CN_TRY(agg_func(lower, pattern->offset, agg.name, (uint32_t)argc + (agg.separator != 0), &item.func));
        CN_TRY(sparql_rec_new(lower, &item, sizeof item, &item_ref));
        CN_TRY(plan_list_append(lower->arena, &record.functions, item_ref));
        agg.col = (uint32_t)(n_keys + i);
        CN_TRY(sparql_rec_write(lower, ref, &agg, sizeof agg));
        CN_TRY(sparql_hidden_term(lower, &name));
        CN_TRY(plan_list_append(lower->arena, &vars, name | SPARQL_MAYBE));
    }
    CN_TRY(sparql_node(lower, PLAN_OP_AGGREGATE, pattern->a, &record, sizeof record, &pattern->a));
    pattern->b = vars;
    pattern->n = (uint32_t)(n_keys + n_aggs);
    return CN_OK;
}

/* ORDER BY, then LIMIT and OFFSET. The caller does the projection between them. */
static cn_status order_by(struct sparql_lower *lower, struct sparql_item *pattern, const struct sparql_modifier *mods)
{
    if (mods->order == 0) return CN_OK;
    struct plan_sort sort = {0};
    uint64_t count = 0;
    CN_TRY(sparql_list_count(lower, mods->order, &count));
    for (uint64_t i = 0; i < count; i++) {
        plan_ref ref = 0, key_ref = 0;
        struct sparql_select_item cond;
        CN_TRY(sparql_list_get(lower, mods->order, i, &ref));
        CN_TRY(sparql_rec_read(lower, ref, &cond, sizeof cond));
        struct plan_sort_key key = {.descending = cond.sym == 1};
        CN_TRY(sparql_place(lower, pattern, cond.expr, &key.expr));
        CN_TRY(sparql_rec_new(lower, &key, sizeof key, &key_ref));
        CN_TRY(plan_list_append(lower->arena, &sort.keys, key_ref));
    }
    return sparql_node(lower, PLAN_OP_SORT, pattern->a, &sort, sizeof sort, &pattern->a);
}

/* Whether ORDER BY reads nothing but selected variables. */
static cn_status order_selected(struct sparql_lower *lower, const struct sparql_modifier *mods, plan_ref projected,
                                bool *out)
{
    uint64_t count = 0;
    cn_status status = CN_OK;
    plan_ref ref = 0;
    *out = true;
    CN_TRY(sparql_list_count(lower, mods->order, &count));
    for (uint64_t i = 0; i < count && status == CN_OK; i++) {
        struct sparql_select_item cond;
        CN_TRY(sparql_list_get(lower, mods->order, i, &ref));
        CN_TRY(sparql_rec_read(lower, ref, &cond, sizeof cond));
        CN_TRY(pc_stack_push(&lower->scratch, &cond.expr));
        while (status == CN_OK && pc_stack_pop(&lower->scratch, &ref) == CN_OK) {
            struct plan_expr node;
            uint32_t col = SPARQL_COLS_NONE;
            status = sparql_expr_read(lower, ref, &node);
            if (status != CN_OK) break;
            if (node.flags & EXPR_VAR) status = sparql_column(lower, projected, node.arg, &col);
            if ((node.flags & (EXPR_VAR | EXPR_AGG | EXPR_EXISTS)) && col == SPARQL_COLS_NONE) *out = false;
            if (node.flags & (EXPR_VAR | EXPR_AGG | EXPR_EXISTS | EXPR_BNODE)) continue;
            for (uint32_t child = 0; child < node.child_count && status == CN_OK; child++) {
                status = plan_list_get(lower->arena, node.children, child, &ref);
                if (status == CN_OK) status = pc_stack_push(&lower->scratch, &ref);
            }
        }
    }
    while (pc_stack_pop(&lower->scratch, &ref) == CN_OK) {
    }
    return status;
}

/* DISTINCT over solutions ordered by what is not selected: each row takes the place of its first solution. */
static cn_status distinct_ordered(struct sparql_lower *lower, struct sparql_item *pattern,
                                  const struct sparql_modifier *mods, plan_ref projected)
{
    struct plan_sort sort = {0};
    struct plan_distinct distinct = {0};
    uint64_t count = 0;
    CN_TRY(sparql_list_count(lower, mods->order, &count));
    for (uint64_t i = 0; i < count; i++) {
        plan_ref ref = 0;
        struct sparql_select_item cond;
        CN_TRY(sparql_list_get(lower, mods->order, i, &ref));
        CN_TRY(sparql_rec_read(lower, ref, &cond, sizeof cond));
        struct plan_sort_key key = {.descending = cond.sym == 1};
        CN_TRY(sparql_extend(lower, pattern, 0, cond.expr));
        CN_TRY(sparql_expr(lower, PLAN_EXPR_COLUMN, 0, pattern->n - 1, 0, &key.expr));
        CN_TRY(sparql_rec_new(lower, &key, sizeof key, &ref));
        CN_TRY(plan_list_append(lower->arena, &sort.keys, ref));
    }
    CN_TRY(sparql_list_count(lower, projected, &count));
    for (uint64_t i = 0; i < count; i++) {
        const val_ref unbound = {.tag = FMT_TAG_UNBOUND};
        plan_ref sym = 0, key = 0;
        uint32_t col = SPARQL_COLS_NONE;
        CN_TRY(sparql_list_get(lower, projected, i, &sym));
        CN_TRY(sparql_column(lower, pattern->b, sym, &col));
        CN_TRY(col == SPARQL_COLS_NONE ? sparql_const(lower, &unbound, &key)
                                       : sparql_expr(lower, PLAN_EXPR_COLUMN, 0, col, 0, &key));
        CN_TRY(plan_list_append(lower->arena, &distinct.keys, key));
    }
    CN_TRY(sparql_node(lower, PLAN_OP_SORT, pattern->a, &sort, sizeof sort, &pattern->a));
    CN_TRY(sparql_node(lower, PLAN_OP_DISTINCT, pattern->a, &distinct, sizeof distinct, &pattern->a));
    CN_TRY(sparql_node(lower, PLAN_OP_SORT, pattern->a, &sort, sizeof sort, &pattern->a));
    return sparql_project(lower, pattern, projected);
}

static cn_status slice(struct sparql_lower *lower, struct sparql_item *pattern, const struct sparql_modifier *mods)
{
    if (mods->limit < 0 && mods->offset < 0) return CN_OK;
    struct plan_limit limit = {0};
    if (mods->limit >= 0) CN_TRY(int_const(lower, mods->limit, &limit.limit));
    if (mods->offset >= 0) CN_TRY(int_const(lower, mods->offset, &limit.skip));
    return sparql_node(lower, PLAN_OP_LIMIT, pattern->a, &limit, sizeof limit, &pattern->a);
}

/* GROUP BY, the aggregates of the query (select: the items of a SELECT) and HAVING, for every query form. */
static cn_status group_solutions(struct sparql_lower *lower, plan_ref select, const struct sparql_modifier *mods,
                                 struct sparql_item *pattern)
{
    plan_ref aggs = 0;
    uint64_t count = 0;
    CN_TRY(sparql_list_count(lower, select, &count));
    for (uint64_t i = 0; i < count; i++) {
        plan_ref ref = 0;
        struct sparql_select_item item;
        CN_TRY(sparql_list_get(lower, select, i, &ref));
        CN_TRY(sparql_rec_read(lower, ref, &item, sizeof item));
        CN_TRY(sparql_aggs_find(lower, item.expr, &aggs));
    }
    uint64_t n = 0;
    CN_TRY(sparql_list_count(lower, mods->having, &n));
    for (uint64_t i = 0; i < n; i++) {
        plan_ref expr = 0;
        CN_TRY(sparql_list_get(lower, mods->having, i, &expr));
        CN_TRY(sparql_aggs_find(lower, expr, &aggs));
    }
    CN_TRY(sparql_list_count(lower, mods->order, &n));
    for (uint64_t i = 0; i < n; i++) {
        plan_ref ref = 0;
        struct sparql_select_item cond;
        CN_TRY(sparql_list_get(lower, mods->order, i, &ref));
        CN_TRY(sparql_rec_read(lower, ref, &cond, sizeof cond));
        CN_TRY(sparql_aggs_find(lower, cond.expr, &aggs));
    }
    if (mods->group == 0 && mods->having == 0 && aggs == 0) return CN_OK;
    CN_TRY(grouping(lower, pattern, mods, aggs));
    CN_TRY(sparql_graph_again(lower, pattern));
    CN_TRY(sparql_list_count(lower, mods->having, &n));
    for (uint64_t i = 0; i < n; i++) {
        plan_ref expr = 0;
        CN_TRY(sparql_list_get(lower, mods->having, i, &expr));
        CN_TRY(sparql_filter(lower, pattern, expr));
    }
    return CN_OK;
}

static cn_status select_form(struct sparql_lower *lower, const struct sparql_query *qrec,
                             const struct sparql_modifier *mods, struct sparql_item *pattern)
{
    plan_ref projected = 0;
    uint64_t count = 0;
    CN_TRY(sparql_list_count(lower, qrec->select, &count));
    if (qrec->flags & ITEM_STAR) CN_TRY(visible_vars(lower, pattern, &projected));
    for (uint64_t i = 0; i < count; i++) {
        plan_ref ref = 0;
        struct sparql_select_item item;
        CN_TRY(sparql_list_get(lower, qrec->select, i, &ref));
        CN_TRY(sparql_rec_read(lower, ref, &item, sizeof item));
        if (item.expr != 0) CN_TRY(sparql_extend(lower, pattern, item.sym, item.expr));
        CN_TRY(plan_list_append(lower->arena, &projected, item.sym));
    }
    if (!(qrec->flags & ITEM_DISTINCT)) {
        CN_TRY(order_by(lower, pattern, mods));
        CN_TRY(sparql_project(lower, pattern, projected));
        return slice(lower, pattern, mods);
    }
    bool selected = true;
    CN_TRY(order_selected(lower, mods, projected, &selected));
    if (!selected) {
        CN_TRY(distinct_ordered(lower, pattern, mods, projected));
        return slice(lower, pattern, mods);
    }
    // Distinct returns its rows in its own order, so the ORDER BY sorts the distinct rows, as in openCypher.
    struct plan_distinct distinct = {0};
    CN_TRY(sparql_project(lower, pattern, projected));
    CN_TRY(sparql_node(lower, PLAN_OP_DISTINCT, pattern->a, &distinct, sizeof distinct, &pattern->a));
    CN_TRY(order_by(lower, pattern, mods));
    return slice(lower, pattern, mods);
}

/* The subject, predicate, object and graph (0 for none) of a template's triple i. */
static cn_status template_terms(struct sparql_lower *lower, plan_ref triples, uint64_t i, plan_ref terms[4])
{
    plan_ref ref = 0;
    struct sparql_triple triple;
    struct sparql_path path;
    CN_TRY(sparql_list_get(lower, triples, i, &ref));
    CN_TRY(sparql_rec_read(lower, ref, &triple, sizeof triple));
    CN_TRY(sparql_rec_read(lower, triple.path, &path, sizeof path));
    terms[0] = triple.s;
    terms[1] = path.a;
    terms[2] = triple.o;
    terms[3] = triple.g != 0 ? triple.g : lower->with;
    return CN_OK;
}

static cn_status template_labels(struct sparql_lower *lower, plan_ref triples, plan_ref *keys)
{
    uint64_t count = 0;
    CN_TRY(sparql_list_count(lower, triples, &count));
    for (uint64_t i = 0; i < count; i++) {
        plan_ref terms[4];
        CN_TRY(template_terms(lower, triples, i, terms));
        for (uint32_t slot = 0; slot < 4; slot++) {
            struct sparql_term term;
            plan_ref key = 0;
            if (terms[slot] == 0) continue;
            CN_TRY(sparql_rec_read(lower, terms[slot], &term, sizeof term));
            if (term.kind != TERM_LABEL) continue;
            CN_TRY(sparql_template_key(lower, term.sym, &key));
            CN_TRY(plan_list_append(lower->arena, keys, key));
        }
    }
    return CN_OK;
}

/* The quads of a template, placed over the solutions. Variables become columns, and each blank node label becomes a
 * column of fresh nodes, one per solution, added below the operator of the template. */
static cn_status template_quads(struct sparql_lower *lower, struct sparql_item *pattern, plan_ref triples,
                                plan_ref *out)
{
    uint64_t count = 0;
    plan_ref labels = 0;
    *out = 0;
    CN_TRY(template_labels(lower, triples, &labels));
    CN_TRY(sparql_bnode_columns(lower, pattern, labels));
    CN_TRY(sparql_list_count(lower, triples, &count));
    for (uint64_t i = 0; i < count; i++) {
        plan_ref quad_ref = 0, terms[4], exprs[4] = {0};
        CN_TRY(template_terms(lower, triples, i, terms));
        for (uint32_t slot = 0; slot < 4; slot++) {
            if (terms[slot] == 0) continue;
            plan_ref expr = 0;
            CN_TRY(sparql_term_expr(lower, terms[slot], true, &expr));
            CN_TRY(sparql_place(lower, pattern, expr, &exprs[slot]));
        }
        struct plan_quad quad = {.s = exprs[0], .p = exprs[1], .o = exprs[2], .g = exprs[3]};
        CN_TRY(sparql_rec_new(lower, &quad, sizeof quad, &quad_ref));
        CN_TRY(plan_list_append(lower->arena, out, quad_ref));
    }
    return CN_OK;
}

static cn_status construct_graph(struct sparql_lower *lower, struct sparql_item *pattern, plan_ref triples)
{
    struct plan_update_quads record = {.graph = lower->graph};
    CN_TRY(template_quads(lower, pattern, triples, &record.insert_template));
    CN_TRY(sparql_node(lower, PLAN_OP_CONSTRUCT_GRAPH, pattern->a, &record, sizeof record, &pattern->a));
    lower->result_kind = PLAN_RESULT_SET;
    return CN_OK;
}

/* A hidden variable: a column that no query text names, kept as a variable when a template copies it. */
static cn_status hidden_var(struct sparql_lower *lower, plan_ref *out)
{
    struct sparql_term term;
    CN_TRY(sparql_hidden_term(lower, out));
    CN_TRY(sparql_rec_read(lower, *out, &term, sizeof term));
    term.kind = TERM_VAR;
    return sparql_rec_write(lower, *out, &term, sizeof term);
}

/* DESCRIBE (16.4): the concise bounded description of each resource, which is its triples and those of every blank node
 * reachable from it through blank nodes. */
static cn_status describe(struct sparql_lower *lower, const struct sparql_query *qrec, struct sparql_item *pattern)
{
    plan_ref resource = 0, resources = qrec->select;
    struct sparql_term term_rec;
    CN_TRY(sparql_hidden_term(lower, &resource));
    CN_TRY(sparql_rec_read(lower, resource, &term_rec, sizeof term_rec));
    if (qrec->flags & ITEM_STAR) {
        plan_ref vars = 0;
        uint64_t n = 0;
        resources = 0;
        CN_TRY(visible_vars(lower, pattern, &vars));
        CN_TRY(sparql_list_count(lower, vars, &n));
        for (uint64_t i = 0; i < n; i++) {
            struct sparql_term term = {.kind = TERM_VAR};
            plan_ref ref = 0;
            CN_TRY(sparql_list_get(lower, vars, i, &term.sym));
            CN_TRY(sparql_rec_new(lower, &term, sizeof term, &ref));
            CN_TRY(plan_list_append(lower->arena, &resources, ref));
        }
    }
    uint64_t n = 0, base = lower->n_items;
    CN_TRY(sparql_list_count(lower, resources, &n));
    if (n == 0) return construct_graph(lower, pattern, 0); // no resource: the empty description
    for (uint64_t i = 0; i < n; i++) {
        plan_ref term = 0, expr = 0, syms = 0;
        struct sparql_item one = *pattern;
        CN_TRY(sparql_list_get(lower, resources, i, &term));
        CN_TRY(sparql_term_expr(lower, term, false, &expr));
        CN_TRY(sparql_extend(lower, &one, term_rec.sym, expr));
        CN_TRY(plan_list_append(lower->arena, &syms, term_rec.sym));
        CN_TRY(sparql_project(lower, &one, syms));
        CN_TRY(sparql_item_push(lower, &one));
    }
    struct sparql_item all;
    if (n == 1)
        CN_TRY(sparql_item_get(lower, base, &all));
    else
        CN_TRY(sparql_union(lower, base, n, &all));
    lower->n_items = base;
    struct plan_distinct distinct = {0};
    CN_TRY(sparql_node(lower, PLAN_OP_DISTINCT, all.a, &distinct, sizeof distinct, &all.a));
    // Reachable through blank nodes: state 1 means "at a blank node", and the start itself is accepted.
    struct plan_path_search search = {.from_col = 0,
                                      .to_col = 1,
                                      .path_col = PLAN_COL_NONE,
                                      .mode = PLAN_PATH_WALK,
                                      .selector = PLAN_SELECT_REACHABLE,
                                      .graph = lower->graph};
    for (uint32_t from = 0; from < 2; from++) {
        plan_ref target = 0, args = 0, ref = 0;
        struct plan_path_transition step = {.from_state = from, .to_state = 1, .direction = PLAN_DIR_OUT};
        CN_TRY(sparql_expr(lower, PLAN_EXPR_COLUMN, 0, 1, 0, &target));
        CN_TRY(plan_list_append(lower->arena, &args, target));
        CN_TRY(sparql_call(lower, pattern->offset, "ISBLANK", 7, args, &step.predicate));
        CN_TRY(sparql_rec_new(lower, &step, sizeof step, &ref));
        CN_TRY(plan_list_append(lower->arena, &search.transitions, ref));
        CN_TRY(plan_list_append(lower->arena, &search.accepting, from));
    }
    plan_ref node = 0, subject = 0, predicate = 0, object = 0, path = 0, triples = 0;
    CN_TRY(hidden_var(lower, &node));
    CN_TRY(sparql_rec_read(lower, node, &term_rec, sizeof term_rec));
    CN_TRY(sparql_node(lower, PLAN_OP_PATH_SEARCH, all.a, &search, sizeof search, &all.a));
    CN_TRY(plan_effect_add(lower->arena, all.a, false, PLAN_EFFECT_GRAPH, PLAN_ID_ANY));
    all.b = 0;
    CN_TRY(plan_list_append(lower->arena, &all.b, 0));
    CN_TRY(plan_list_append(lower->arena, &all.b, term_rec.sym));
    all.n = 2;
    subject = node;
    CN_TRY(hidden_var(lower, &predicate));
    CN_TRY(hidden_var(lower, &object));
    struct sparql_item quads;
    CN_TRY(sparql_scan(lower, subject, predicate, object, 0, pattern->offset, &quads));
    CN_TRY(sparql_join(lower, &all, &quads, PLAN_JOIN_INNER, 0));
    struct sparql_path simple = {.op = PATH_TERM, .a = predicate};
    struct sparql_triple triple = {.s = subject, .o = object};
    CN_TRY(sparql_rec_new(lower, &simple, sizeof simple, &path));
    triple.path = path;
    CN_TRY(sparql_rec_new(lower, &triple, sizeof triple, &path));
    CN_TRY(plan_list_append(lower->arena, &triples, path));
    *pattern = all;
    return construct_graph(lower, pattern, triples);
}

static cn_status result(struct sparql_lower *lower, struct sparql_item *pattern, bool columns)
{
    struct plan_result record = {.empty_rows = columns};
    for (uint32_t i = 0; columns && i < pattern->n; i++) {
        plan_ref sym_ref = 0, name = 0;
        CN_TRY(sparql_list_get(lower, pattern->b, i, &sym_ref));
        sym_ref &= ~SPARQL_MAYBE;
        if (sym_ref == 0) {
            CN_TRY(sparql_name(lower, (const uint8_t *)"boolean", 7, &name));
        } else {
            struct sparql_sym sym;
            CN_TRY(sparql_rec_read(lower, sym_ref, &sym, sizeof sym));
            struct sparql_sym_text text = {lower->syms, sym_ref};
            struct base_src src = sparql_sym_src(&text, sym.len);
            CN_TRY(sparql_name_src(lower, &src, &name));
        }
        CN_TRY(plan_list_append(lower->arena, &record.columns, i));
        CN_TRY(plan_list_append(lower->arena, &record.names, name));
    }
    return sparql_node(lower, PLAN_OP_RESULT, pattern->a, &record, sizeof record, &pattern->a);
}

/* CONSTRUCT and DESCRIBE return the triples of their ConstructGraph: subject, predicate and object. */
static cn_status triples_result(struct sparql_lower *lower, struct sparql_item *pattern)
{
    static const char *const names[3] = {"subject", "predicate", "object"};
    struct plan_result record = {0};
    for (uint32_t i = 0; i < 3; i++) {
        plan_ref name = 0;
        CN_TRY(plan_list_append(lower->arena, &record.columns, i));
        CN_TRY(sparql_name(lower, (const uint8_t *)names[i], (uint32_t)strlen(names[i]), &name));
        CN_TRY(plan_list_append(lower->arena, &record.names, name));
    }
    return sparql_node(lower, PLAN_OP_RESULT, pattern->a, &record, sizeof record, &pattern->a);
}

/* A query form on its pattern; the trailing VALUES are joined after the grouping (18.2.4.3). */
static cn_status finish_query(struct sparql_lower *lower, plan_ref query, const struct sparql_item *values, bool top,
                              struct sparql_item *out)
{
    struct sparql_query qrec;
    struct sparql_modifier mods = {.limit = -1, .offset = -1};
    CN_TRY(sparql_rec_read(lower, query, &qrec, sizeof qrec));
    if (qrec.modifier != 0) CN_TRY(sparql_rec_read(lower, qrec.modifier, &mods, sizeof mods));
    *out = qrec.where;
    CN_TRY(sparql_finish_group(lower, out));
    const bool selects = qrec.form == SPARQL_P_SELECTQUERY || qrec.form == SPARQL_P_SUBSELECT;
    if (!top) CN_TRY(sparql_graph_enter(lower, out));
    CN_TRY(group_solutions(lower, selects ? qrec.select : 0, &mods, out));
    if (values != nullptr) CN_TRY(sparql_join(lower, out, values, PLAN_JOIN_INNER, 0));
    switch (qrec.form) {
    case SPARQL_P_SELECTQUERY:
    case SPARQL_P_SUBSELECT:
        CN_TRY(select_form(lower, &qrec, &mods, out));
        return top ? result(lower, out, true) : sparql_graph_leave(lower, out);
    case SPARQL_P_ASKQUERY: {
        // One solution at most, counted by an ungrouped COUNT(*), so an empty match still yields one row.
        struct plan_limit one = {0};
        struct plan_project project = {0};
        struct sparql_modifier none = {.limit = -1, .offset = -1};
        struct sparql_agg count = {.col = SPARQL_COLS_NONE};
        plan_ref aggs = 0, count_ref = 0, count_expr = 0, zero = 0, cmp = 0, placed = 0;
        CN_TRY(slice(lower, out, &mods));
        CN_TRY(int_const(lower, 1, &one.limit));
        CN_TRY(sparql_node(lower, PLAN_OP_LIMIT, out->a, &one, sizeof one, &out->a));
        CN_TRY(sparql_name(lower, (const uint8_t *)"COUNT", 5, &count.name));
        CN_TRY(sparql_rec_new(lower, &count, sizeof count, &count_ref));
        CN_TRY(plan_list_append(lower->arena, &aggs, count_ref));
        CN_TRY(grouping(lower, out, &none, aggs));
        CN_TRY(sparql_expr(lower, PLAN_EXPR_COLUMN, 0, count_ref, 0, &count_expr));
        struct plan_expr count_node;
        CN_TRY(sparql_expr_read(lower, count_expr, &count_node));
        count_node.flags |= EXPR_AGG;
        CN_TRY(sparql_expr_write(lower, count_expr, &count_node));
        CN_TRY(int_const(lower, 0, &zero));
        CN_TRY(sparql_expr(lower, PLAN_EXPR_COMPARE, PLAN_CMP_GT, 0, 0, &cmp));
        CN_TRY(sparql_expr_child(lower, cmp, count_expr));
        CN_TRY(sparql_expr_child(lower, cmp, zero));
        CN_TRY(sparql_place(lower, out, cmp, &placed));
        CN_TRY(plan_list_append(lower->arena, &project.items, placed));
        CN_TRY(sparql_node(lower, PLAN_OP_PROJECT, out->a, &project, sizeof project, &out->a));
        out->b = 0;
        out->n = 1;
        CN_TRY(plan_list_append(lower->arena, &out->b, 0));
        return result(lower, out, true);
    }
    case SPARQL_P_CONSTRUCTQUERY:
        CN_TRY(order_by(lower, out, &mods));
        CN_TRY(slice(lower, out, &mods));
        CN_TRY(construct_graph(lower, out, qrec.templ));
        return triples_result(lower, out);
    default:
        CN_TRY(order_by(lower, out, &mods));
        CN_TRY(slice(lower, out, &mods));
        CN_TRY(describe(lower, &qrec, out));
        return triples_result(lower, out);
    }
}

/* Update operations. */
static cn_status ops_one(struct sparql_lower *lower, plan_ref plan, struct sparql_item *out)
{
    *out = (struct sparql_item){.what = ITEM_OPS};
    return plan_list_append(lower->arena, &out->a, plan);
}

static cn_status update_quads(struct sparql_lower *lower, struct sparql_item *pattern, plan_ref del, plan_ref ins,
                              plan_ref *out)
{
    struct plan_update_quads record = {.graph = lower->graph};
    if (del != 0) CN_TRY(template_quads(lower, pattern, del, &record.delete_template));
    if (ins != 0) CN_TRY(template_quads(lower, pattern, ins, &record.insert_template));
    CN_TRY(sparql_node(lower, PLAN_OP_UPDATE_QUADS, pattern->a, &record, sizeof record, out));
    return plan_effect_add(lower->arena, *out, true, PLAN_EFFECT_GRAPH, PLAN_ID_ANY);
}

static cn_status bool_const(struct sparql_lower *lower, bool truth, plan_ref *out)
{
    val_ref value = {.tag = truth ? FMT_TAG_TRUE : FMT_TAG_FALSE};
    return sparql_const(lower, &value, out);
}

/* A graph target: an IRI, or DEFAULT, NAMED or ALL as a string. */
static cn_status target_expr(struct sparql_lower *lower, const struct sparql_item *item, plan_ref *out)
{
    if (item->what == ITEM_TERM) return sparql_term_expr(lower, item->a, false, out);
    const char *word = item->n == SPARQL_T_NAMED ? "NAMED" : item->n == SPARQL_T_ALL ? "ALL" : "DEFAULT";
    val_ref value = {.tag = FMT_TAG_STRING, .u.s = {(const uint8_t *)word, strlen(word)}};
    return sparql_const(lower, &value, out);
}

static cn_status catalog(struct sparql_lower *lower, uint16_t oper, const struct sparql_item *target, bool silent,
                         plan_ref *out)
{
    struct plan_catalog record = {.op = oper};
    plan_ref expr = 0, flag = 0;
    CN_TRY(target_expr(lower, target, &expr));
    CN_TRY(bool_const(lower, silent, &flag));
    CN_TRY(plan_list_append(lower->arena, &record.args, expr));
    CN_TRY(plan_list_append(lower->arena, &record.args, flag));
    CN_TRY(sparql_node(lower, PLAN_OP_CATALOG, 0, &record, sizeof record, out));
    // A graph name is a term that only the store resolves, so the graph is not known here.
    bool writes = oper != PLAN_CATALOG_CHECK_GRAPH;
    CN_TRY(plan_effect_add(lower->arena, *out, writes, PLAN_EFFECT_CATALOG, PLAN_ID_ANY));
    return plan_effect_add(lower->arena, *out, writes, PLAN_EFFECT_GRAPH, PLAN_ID_ANY);
}

/* An entry of a MAP option, whose key is a name that the store does not know at compile time. */
static cn_status option(struct sparql_lower *lower, plan_ref map, const char *key, plan_ref value)
{
    plan_ref name = 0, prop = 0;
    CN_TRY(sparql_name(lower, (const uint8_t *)key, (uint32_t)strlen(key), &name));
    CN_TRY(sparql_expr(lower, PLAN_EXPR_PROP, 0, PLAN_ID_ANY, name, &prop));
    CN_TRY(sparql_expr_child(lower, prop, value));
    return sparql_expr_child(lower, map, prop);
}

/* The COPY format of a LOAD document, from the extension of its file IRI. It is 0 for SILENT when the IRI names no file
 * in a format that COPY reads, because that load fails. */
static cn_status load_format(struct sparql_lower *lower, const struct sparql_item *iri, bool silent, plan_ref *out)
{
    static const char *const formats[][2] = {{".nt", "ntriples"}, {".nq", "nquads"},  {".ttl", "turtle"},
                                             {".trig", "trig"},   {".rdf", "rdfxml"}, {".jsonld", "jsonld"}};
    struct sparql_term term;
    struct sparql_term_text text;
    struct base_src src;
    uint8_t head[5], tail[7];
    uint32_t got = 0, head_got = 0;
    *out = 0;
    CN_TRY(sparql_rec_read(lower, iri->a, &term, sizeof term));
    CN_TRY(sparql_term_src(lower, &term, &text, &src));
    const uint32_t n = src.len < sizeof tail ? (uint32_t)src.len : (uint32_t)sizeof tail;
    CN_TRY(src.read_at(&src, 0, head, n < sizeof head ? n : sizeof head, &head_got));
    bool file = head_got == 5;
    for (uint32_t k = 0; file && k < 5; k++) file = (head[k] | 0x20) == (uint8_t)"file:"[k];
    if (!file) {
        if (silent) return CN_OK;
        return sparql_fail(lower, CN_ERR_SEMANTIC, 0, iri->offset, "LOAD reads a file: IRI; nothing is fetched");
    }
    CN_TRY(src.read_at(&src, src.len - n, tail, n, &got));
    for (size_t i = 0; i < sizeof formats / sizeof formats[0]; i++) {
        const size_t len = strlen(formats[i][0]);
        bool same = got >= len;
        for (size_t k = 0; same && k < len; k++) same = (tail[got - len + k] | 0x20) == (uint8_t)formats[i][0][k];
        if (!same) continue;
        val_ref value = {.tag = FMT_TAG_STRING, .u.s = {(const uint8_t *)formats[i][1], strlen(formats[i][1])}};
        return sparql_const(lower, &value, out);
    }
    if (silent) return CN_OK;
    return sparql_unsupported(lower, iri->offset, "LOAD expects .nt, .nq, .ttl, .trig, .rdf or .jsonld");
}

/* LOAD as a COPY of one RDF item named _. INTO names the graph of its triples, and SILENT accepts a document that
 * cannot be read. */
static cn_status load(struct sparql_lower *lower, uint64_t base, bool silent, struct sparql_item *out)
{
    struct plan_copy_from record = {0};
    struct plan_copy_item copy = {0};
    plan_ref flag = 0, name = 0, format = 0, item = 0;
    CN_TRY(sparql_expr(lower, PLAN_EXPR_MAP, 0, 0, 0, &copy.options));
    CN_TRY(sparql_expr(lower, PLAN_EXPR_MAP, 0, 0, 0, &record.options));
    for (uint64_t i = base; i < lower->n_items; i++) {
        struct sparql_item term;
        CN_TRY(item_at(lower, i, &term));
        if (term.what != ITEM_TERM) continue;
        if (copy.source == 0) {
            CN_TRY(sparql_term_expr(lower, term.a, false, &copy.source));
            CN_TRY(load_format(lower, &term, silent, &format));
            // Under SILENT, a load that cannot read its IRI does nothing.
            if (format == 0) {
                *out = (struct sparql_item){.what = ITEM_OPS};
                return CN_OK;
            }
            CN_TRY(option(lower, copy.options, "format", format));
            // Relative IRIs are resolved against the IRI of the document itself.
            plan_ref document = 0;
            CN_TRY(sparql_term_expr(lower, term.a, false, &document));
            CN_TRY(option(lower, copy.options, "base_iri", document));
            continue;
        }
        plan_ref graph = 0;
        CN_TRY(sparql_term_expr(lower, term.a, false, &graph));
        CN_TRY(option(lower, copy.options, "rdf_graph", graph));
    }
    CN_TRY(sparql_name(lower, (const uint8_t *)"_", 1, &name));
    CN_TRY(plan_list_append(lower->arena, &copy.names, name));
    CN_TRY(sparql_rec_new(lower, &copy, sizeof copy, &item));
    CN_TRY(plan_list_append(lower->arena, &record.items, item));
    CN_TRY(bool_const(lower, silent, &flag));
    CN_TRY(option(lower, record.options, "silent", flag));
    plan_ref node = 0;
    CN_TRY(sparql_node(lower, PLAN_OP_COPY_FROM, 0, &record, sizeof record, &node));
    CN_TRY(plan_effect_add(lower->arena, node, true, PLAN_EFFECT_GRAPH, PLAN_ID_ANY));
    CN_TRY(plan_effect_add(lower->arena, node, true, PLAN_EFFECT_CATALOG, PLAN_ID_ANY));
    CN_TRY(plan_effect_add(lower->arena, node, false, PLAN_EFFECT_FILE, PLAN_ID_ANY));
    return ops_one(lower, node, out);
}

/* ADD, COPY and MOVE (Update 3.2.3 to 3.2.5) as their equivalent operations. A transfer to the same graph does
 * nothing. */
static cn_status graph_transfer(struct sparql_lower *lower, uint16_t kind, uint64_t base, bool silent,
                                struct sparql_item *out)
{
    struct sparql_item ends[2] = {{0}, {0}};
    uint32_t n = 0;
    for (uint64_t i = base; i < lower->n_items && n < 2; i++) {
        struct sparql_item item;
        CN_TRY(item_at(lower, i, &item));
        if (item.kind == SPARQL_P_GRAPHORDEFAULT) ends[n++] = item;
    }
    *out = (struct sparql_item){.what = ITEM_OPS};
    plan_ref src = ends[0].what == ITEM_TERM ? ends[0].a : 0, dst = ends[1].what == ITEM_TERM ? ends[1].a : 0;
    bool same = src == 0 && dst == 0;
    if (src != 0 && dst != 0) {
        struct sparql_term src_term, dst_term;
        CN_TRY(sparql_rec_read(lower, src, &src_term, sizeof src_term));
        CN_TRY(sparql_rec_read(lower, dst, &dst_term, sizeof dst_term));
        CN_TRY(sparql_text_equal(lower, &src_term, &dst_term, &same));
    }
    if (same) {
        struct sparql_item unit;
        CN_TRY(sparql_unit(lower, &unit));
        return plan_list_append(lower->arena, &out->a, unit.a);
    }
    plan_ref plan = 0;
    if (src != 0) {
        // A missing source fails the request unless SILENT is given. The check writes nothing.
        CN_TRY(catalog(lower, PLAN_CATALOG_CHECK_GRAPH, &ends[0], silent, &plan));
        CN_TRY(plan_list_append(lower->arena, &out->a, plan));
    }
    if (kind != SPARQL_P_ADD) {
        CN_TRY(catalog(lower, PLAN_CATALOG_DROP_GRAPH, &ends[1], true, &plan));
        CN_TRY(plan_list_append(lower->arena, &out->a, plan));
    }
    plan_ref subject = 0, predicate = 0, object = 0, path = 0, triples = 0, triple_ref = 0;
    CN_TRY(hidden_var(lower, &subject));
    CN_TRY(hidden_var(lower, &predicate));
    CN_TRY(hidden_var(lower, &object));
    struct sparql_item rows;
    CN_TRY(sparql_scan(lower, subject, predicate, object, src, ends[0].offset, &rows));
    struct sparql_path simple = {.op = PATH_TERM, .a = predicate};
    CN_TRY(sparql_rec_new(lower, &simple, sizeof simple, &path));
    struct sparql_triple triple = {.s = subject, .path = path, .o = object, .g = dst};
    CN_TRY(sparql_rec_new(lower, &triple, sizeof triple, &triple_ref));
    CN_TRY(plan_list_append(lower->arena, &triples, triple_ref));
    CN_TRY(update_quads(lower, &rows, 0, triples, &plan));
    CN_TRY(plan_list_append(lower->arena, &out->a, plan));
    if (kind == SPARQL_P_MOVE) {
        CN_TRY(catalog(lower, PLAN_CATALOG_DROP_GRAPH, &ends[0], true, &plan));
        CN_TRY(plan_list_append(lower->arena, &out->a, plan));
    }
    return CN_OK;
}

/* INSERT DATA, DELETE DATA, DELETE WHERE, and DELETE/INSERT ... WHERE with or without WITH. */
static cn_status modify(struct sparql_lower *lower, uint16_t kind, uint64_t base, struct sparql_item *out)
{
    struct sparql_item where = {.what = ITEM_NONE};
    plan_ref del = 0, ins = 0, quads = 0;
    bool data = false, delete_where = false;
    for (uint64_t i = base; i < lower->n_items; i++) {
        struct sparql_item item;
        CN_TRY(item_at(lower, i, &item));
        if (item.what == ITEM_TOKEN) {
            data = data || item.kind == SPARQL_T_DATA;
            delete_where = delete_where || (kind == SPARQL_P_DELETEOP && item.kind == SPARQL_T_WHERE && i == base + 1);
        }
        if (item.what == ITEM_PATTERN) where = item;
        if (item.what != ITEM_TRIPLES) continue;
        if (item.kind == SPARQL_P_DELETECLAUSE)
            del = item.a;
        else if (item.kind == SPARQL_P_INSERTCLAUSE)
            ins = item.a;
        else
            quads = item.a;
    }
    if (quads != 0 && kind == SPARQL_P_DELETEOP) del = quads;
    if (quads != 0 && kind == SPARQL_P_INSERTOP) ins = quads;
    if (delete_where) CN_TRY(sparql_bgp(lower, quads, 0, &where));
    if (data || where.what == ITEM_NONE) CN_TRY(sparql_unit(lower, &where));
    CN_TRY(sparql_finish_group(lower, &where));
    plan_ref plan = 0;
    CN_TRY(update_quads(lower, &where, del, ins, &plan));
    return ops_one(lower, plan, out);
}

static cn_status concat_ops(struct sparql_lower *lower, uint64_t base, struct sparql_item *out)
{
    *out = (struct sparql_item){.what = ITEM_OPS};
    for (uint64_t i = base; i < lower->n_items; i++) {
        struct sparql_item item;
        uint64_t n = 0;
        CN_TRY(item_at(lower, i, &item));
        if (item.what != ITEM_OPS) continue;
        CN_TRY(sparql_list_count(lower, item.a, &n));
        for (uint64_t j = 0; j < n; j++) {
            plan_ref plan = 0;
            CN_TRY(sparql_list_get(lower, item.a, j, &plan));
            CN_TRY(plan_list_append(lower->arena, &out->a, plan));
        }
    }
    return CN_OK;
}

/* The root of the request: the Result of a query, or the operations of an update as branches of one ordered Union
 * (N10). */
static cn_status request(struct sparql_lower *lower, uint64_t base)
{
    struct sparql_item query = {0}, values = {0}, ops = {0};
    for (uint64_t i = base; i < lower->n_items; i++) {
        struct sparql_item item;
        CN_TRY(item_at(lower, i, &item));
        if (item.what == ITEM_QUERY) query = item;
        if (item.what == ITEM_PATTERN) values = item;
        if (item.what == ITEM_OPS) ops = item;
    }
    struct sparql_item pattern;
    if (query.what == ITEM_QUERY) {
        CN_TRY(finish_query(lower, query.a, values.what == ITEM_PATTERN ? &values : nullptr, true, &pattern));
        lower->root = pattern.a;
        return CN_OK;
    }
    uint64_t n = 0;
    CN_TRY(sparql_list_count(lower, ops.a, &n));
    if (n == 0) {
        CN_TRY(sparql_unit(lower, &pattern));
    } else if (n == 1) {
        CN_TRY(sparql_list_get(lower, ops.a, 0, &pattern.a));
    } else {
        struct plan_set_op set = {0};
        CN_TRY(plan_node_new(lower->arena, PLAN_OP_UNION, &pattern.a));
        for (uint64_t i = 0; i < n; i++) {
            plan_ref plan = 0;
            CN_TRY(sparql_list_get(lower, ops.a, i, &plan));
            CN_TRY(plan_list_append(lower->arena, &set.columns, 0));
            CN_TRY(plan_node_child_add(lower->arena, pattern.a, plan));
        }
        plan_ref params = 0;
        CN_TRY(sparql_rec_new(lower, &set, sizeof set, &params));
        struct plan_node *node = nullptr;
        CN_TRY(plan_node_pin(lower->arena, pattern.a, &node));
        node->params = params;
        node->flags |= PLAN_NODE_ORDERED_BRANCHES;
        plan_node_unpin(lower->arena, pattern.a);
    }
    CN_TRY(result(lower, &pattern, false));
    lower->root = pattern.a;
    return CN_OK;
}

static bool has_token(struct sparql_lower *lower, uint64_t base, uint16_t kind)
{
    for (uint64_t i = base; i < lower->n_items; i++) {
        struct sparql_item item;
        if (item_at(lower, i, &item) != CN_OK) return false;
        if (item.what == ITEM_TOKEN && item.kind == kind) return true;
    }
    return false;
}

static cn_status add_dataset(struct sparql_lower *lower, uint64_t base)
{
    struct sparql_item iri;
    plan_ref expr = 0;
    CN_TRY(item_at(lower, lower->n_items - 1, &iri));
    CN_TRY(sparql_term_expr(lower, iri.a, false, &expr));
    bool named = has_token(lower, base, SPARQL_T_NAMED);
    // A dataset clause replaces the store's dataset: the side no clause names is empty (13.2).
    plan_ref *other = named ? &lower->from : &lower->from_named;
    if (*other == 0) CN_TRY(plan_list_new(lower->arena, other));
    return plan_list_append(lower->arena, named ? &lower->from_named : &lower->from, expr);
}

/* The exit of an update production; out already holds its kind and offset. */
static cn_status update_exit(struct sparql_lower *lower, uint16_t kind, uint64_t base, struct sparql_item last,
                             struct sparql_item *out)
{
    bool silent = has_token(lower, base, SPARQL_T_SILENT);
    switch (kind) {
    case SPARQL_P_REQUEST: return request(lower, base);
    case SPARQL_P_UPDATE:
    case SPARQL_P_UPDATETAIL: return concat_ops(lower, base, out);
    case SPARQL_P_LOAD: return load(lower, base, silent, out);
    case SPARQL_P_CLEAR:
    case SPARQL_P_DROP:
    case SPARQL_P_CREATE: {
        uint16_t oper = kind == SPARQL_P_CLEAR  ? PLAN_CATALOG_CLEAR_GRAPH
                        : kind == SPARQL_P_DROP ? PLAN_CATALOG_DROP_GRAPH
                                                : PLAN_CATALOG_CREATE_GRAPH;
        plan_ref plan = 0;
        CN_TRY(catalog(lower, oper, &last, silent, &plan));
        return ops_one(lower, plan, out);
    }
    case SPARQL_P_ADD:
    case SPARQL_P_MOVE:
    case SPARQL_P_COPY: return graph_transfer(lower, kind, base, silent, out);
    case SPARQL_P_DELETEOP:
    case SPARQL_P_INSERTOP:
    case SPARQL_P_WITHMODIFY: return modify(lower, kind, base, out);
    case SPARQL_P_DELETECLAUSE:
    case SPARQL_P_INSERTCLAUSE:
        *out = last;
        out->kind = kind;
        return CN_OK;
    case SPARQL_P_GRAPHORDEFAULT:
    case SPARQL_P_GRAPHREFALL:
        *out = last;
        out->n = last.what == ITEM_TOKEN ? last.kind : 0;
        out->kind = kind;
        return CN_OK;
    default: return CN_ERR_INTERNAL;
    }
}

static cn_status sparql_query_exit(struct sparql_lower *lower, uint16_t kind, uint64_t base, struct sparql_item *out)
{
    struct sparql_item first = {0}, last = {0};
    if (lower->n_items > base) {
        CN_TRY(item_at(lower, base, &first));
        CN_TRY(item_at(lower, lower->n_items - 1, &last));
    }
    *out = (struct sparql_item){.kind = kind, .offset = first.offset};
    switch (kind) {
    case SPARQL_P_PROLOGUE: return CN_OK;
    case SPARQL_P_SELECTITEM: {
        out->what = ITEM_EXPR;
        if (lower->n_items - base == 1) return term_sym(lower, &first, &out->b);
        struct sparql_item expr, var;
        CN_TRY(item_at(lower, base + 1, &expr));
        CN_TRY(item_at(lower, base + 3, &var));
        CN_TRY(expr_of(lower, &expr, &out->a));
        return term_sym(lower, &var, &out->b);
    }
    case SPARQL_P_SELECTCLAUSE:
        out->what = ITEM_LIST;
        for (uint64_t i = base; i < lower->n_items; i++) {
            struct sparql_item item;
            CN_TRY(item_at(lower, i, &item));
            if (item.what == ITEM_TOKEN) {
                if (item.kind == SPARQL_T_DISTINCT) out->flags |= ITEM_DISTINCT;
                if (item.kind == SPARQL_T_REDUCED) out->flags |= ITEM_REDUCED;
                if (item.kind == SPARQL_T_STAR) out->flags |= ITEM_STAR;
                continue;
            }
            CN_TRY(select_item(lower, item.b, item.a, &out->a));
        }
        return CN_OK;
    case SPARQL_P_DATASETCLAUSE:
    case SPARQL_P_USINGCLAUSE: return add_dataset(lower, base);
    case SPARQL_P_WHERECLAUSE:
    case SPARQL_P_VALUESCLAUSE:
    case SPARQL_P_QUERYFORM:
    case SPARQL_P_UPDATE1:
    case SPARQL_P_GRAPHREF:
        if (last.what != ITEM_TOKEN) *out = last;
        out->kind = kind;
        return CN_OK;
    case SPARQL_P_GROUPCONDITION:
    case SPARQL_P_ORDERCONDITION: {
        out->what = ITEM_EXPR;
        for (uint64_t i = base; i < lower->n_items; i++) {
            struct sparql_item item;
            CN_TRY(item_at(lower, i, &item));
            if (item.what == ITEM_TOKEN) {
                if (item.kind == SPARQL_T_DESC) out->flags |= ITEM_DESC;
                continue;
            }
            if (out->a == 0) CN_TRY(expr_of(lower, &item, &out->a));
            if (item.what == ITEM_TERM) CN_TRY(term_sym(lower, &item, &out->b));
        }
        return CN_OK;
    }
    case SPARQL_P_GROUPCLAUSE:
        CN_TRY(expr_list(lower, base, false, out));
        out->a = 0;
        for (uint64_t i = base; i < lower->n_items; i++) {
            struct sparql_item item;
            CN_TRY(item_at(lower, i, &item));
            if (item.what == ITEM_EXPR) CN_TRY(select_item(lower, item.b, item.a, &out->a));
        }
        out->kind = kind;
        return CN_OK;
    case SPARQL_P_HAVINGCLAUSE:
    case SPARQL_P_ORDERCLAUSE:
        CN_TRY(expr_list(lower, base, kind == SPARQL_P_ORDERCLAUSE, out));
        out->kind = kind;
        return CN_OK;
    case SPARQL_P_LIMITCLAUSE:
    case SPARQL_P_OFFSETCLAUSE: {
        int64_t value = 0;
        CN_TRY(integer_value(lower, &last, &value));
        out->what = ITEM_EXPR;
        out->c = (plan_ref)value;
        return CN_OK;
    }
    case SPARQL_P_LIMITOFFSETCLAUSES:
        out->what = ITEM_EXPR;
        for (uint64_t i = base; i < lower->n_items; i++) {
            struct sparql_item item;
            CN_TRY(item_at(lower, i, &item));
            if (item.kind == SPARQL_P_LIMITCLAUSE) out->a = item.c + 1;
            if (item.kind == SPARQL_P_OFFSETCLAUSE) out->b = item.c + 1;
        }
        return CN_OK;
    case SPARQL_P_SOLUTIONMODIFIER: return modifier(lower, base, out);
    case SPARQL_P_SELECTQUERY:
    case SPARQL_P_CONSTRUCTQUERY:
    case SPARQL_P_DESCRIBEQUERY:
    case SPARQL_P_ASKQUERY: return query_record(lower, base, kind, out);
    case SPARQL_P_SUBSELECT: {
        struct sparql_item query, values = {0};
        CN_TRY(query_record(lower, base, kind, &query));
        if (last.kind == SPARQL_P_VALUESCLAUSE) values = last;
        CN_TRY(finish_query(lower, query.a, values.what == ITEM_PATTERN ? &values : nullptr, false, out));
        out->flags &= (uint8_t)~ITEM_READS; // an aggregate of no rows is a row
        return CN_OK;
    }
    default: return update_exit(lower, kind, base, last, out);
    }
}

/* The walk. */
static cn_status ast_read(struct sparql_lower *lower, plan_ref ref, struct lang_ast *out)
{
    struct lang_ast *ast = nullptr;
    CN_TRY(plan_arena_pin(lower->arena, ref, (void **)&ast));
    *out = *ast;
    plan_arena_unpin(lower->arena, ref);
    return CN_OK;
}

static cn_status frame_open(struct sparql_lower *lower, plan_ref ref, const struct lang_ast *ast, plan_ref graph,
                            struct sparql_lower_frame *out)
{
    *out = (struct sparql_lower_frame){
        .node = ref, .children = ast->children, .base = lower->n_items, .graph = graph, .kind = ast->kind};
    return plan_list_count(lower->arena, ast->children, &out->count);
}

static bool is_term_kind(uint16_t kind)
{
    switch (kind) {
    case SPARQL_P_IRI:
    case SPARQL_P_STRING:
    case SPARQL_P_RDFLITERAL:
    case SPARQL_P_NUMERICLITERAL:
    case SPARQL_P_SIGNEDNUMBER:
    case SPARQL_P_BOOLEANLITERAL:
    case SPARQL_P_BLANKNODE:
    case SPARQL_P_VAR:
    case SPARQL_P_BASEDECL:
    case SPARQL_P_PREFIXDECL: return true;
    default: return false;
    }
}

static bool is_expr_kind(uint16_t kind)
{
    switch (kind) {
    case SPARQL_P_EXPRESSION:
    case SPARQL_P_VALUELOGICAL:
    case SPARQL_P_NUMERICEXPRESSION:
    case SPARQL_P_BRACKETTEDEXPRESSION:
    case SPARQL_P_CONSTRAINT:
    case SPARQL_P_BUILTINCALL:
    case SPARQL_P_PRIMARYEXPRESSION:
    case SPARQL_P_CONDITIONALOREXPRESSION:
    case SPARQL_P_CONDITIONALANDEXPRESSION:
    case SPARQL_P_RELATIONALEXPRESSION:
    case SPARQL_P_ADDITIVEEXPRESSION:
    case SPARQL_P_MULTIPLICATIVEEXPRESSION:
    case SPARQL_P_UNARYEXPRESSION:
    case SPARQL_P_CALL0:
    case SPARQL_P_CALL1:
    case SPARQL_P_CALL2:
    case SPARQL_P_BNODECALL:
    case SPARQL_P_LISTCALL:
    case SPARQL_P_IFCALL:
    case SPARQL_P_BOUNDCALL:
    case SPARQL_P_REGEXCALL:
    case SPARQL_P_SUBSTRCALL:
    case SPARQL_P_REPLACECALL:
    case SPARQL_P_ARGLIST:
    case SPARQL_P_EXPRESSIONLIST:
    case SPARQL_P_FUNCTIONCALL:
    case SPARQL_P_IRIORFUNCTION:
    case SPARQL_P_EXISTSCALL:
    case SPARQL_P_NOTEXISTSCALL:
    case SPARQL_P_AGGREGATE: return true;
    default: return false;
    }
}

static bool is_query_kind(uint16_t kind)
{
    switch (kind) {
    case SPARQL_P_REQUEST:
    case SPARQL_P_PROLOGUE:
    case SPARQL_P_QUERYFORM:
    case SPARQL_P_SELECTQUERY:
    case SPARQL_P_SUBSELECT:
    case SPARQL_P_SELECTCLAUSE:
    case SPARQL_P_SELECTITEM:
    case SPARQL_P_CONSTRUCTQUERY:
    case SPARQL_P_DESCRIBEQUERY:
    case SPARQL_P_ASKQUERY:
    case SPARQL_P_DATASETCLAUSE:
    case SPARQL_P_WHERECLAUSE:
    case SPARQL_P_SOLUTIONMODIFIER:
    case SPARQL_P_GROUPCLAUSE:
    case SPARQL_P_GROUPCONDITION:
    case SPARQL_P_HAVINGCLAUSE:
    case SPARQL_P_ORDERCLAUSE:
    case SPARQL_P_ORDERCONDITION:
    case SPARQL_P_LIMITOFFSETCLAUSES:
    case SPARQL_P_LIMITCLAUSE:
    case SPARQL_P_OFFSETCLAUSE:
    case SPARQL_P_VALUESCLAUSE:
    case SPARQL_P_UPDATETAIL:
    case SPARQL_P_UPDATE:
    case SPARQL_P_UPDATE1:
    case SPARQL_P_LOAD:
    case SPARQL_P_CLEAR:
    case SPARQL_P_DROP:
    case SPARQL_P_CREATE:
    case SPARQL_P_ADD:
    case SPARQL_P_MOVE:
    case SPARQL_P_COPY:
    case SPARQL_P_DELETEOP:
    case SPARQL_P_INSERTOP:
    case SPARQL_P_WITHMODIFY:
    case SPARQL_P_DELETECLAUSE:
    case SPARQL_P_INSERTCLAUSE:
    case SPARQL_P_USINGCLAUSE:
    case SPARQL_P_GRAPHORDEFAULT:
    case SPARQL_P_GRAPHREF:
    case SPARQL_P_GRAPHREFALL: return true;
    default: return false;
    }
}

/* A finished node: the items of its children become its own. */
/* TriplesBlock, TriplesTemplate and ConstructTriples nest one level per '.', and Update one per ';'. Combining at every
 * level would copy the lists of all later items once per level, so only the outermost level combines. */
static bool splices(const struct sparql_lower_frame *parent, uint16_t kind)
{
    switch (kind) {
    case SPARQL_P_TRIPLESBLOCK:
    case SPARQL_P_TRIPLESTEMPLATE:
    case SPARQL_P_CONSTRUCTTRIPLES: return parent->kind == kind;
    case SPARQL_P_UPDATE: return parent->kind == SPARQL_P_UPDATETAIL;
    case SPARQL_P_UPDATETAIL: return parent->splice;
    default: return false;
    }
}

static cn_status leave(struct sparql_lower *lower)
{
    const struct sparql_lower_frame *frame = &lower->cur;
    struct sparql_item out = {0};
    if (frame->splice) return CN_OK;
    if (is_term_kind(frame->kind))
        CN_TRY(sparql_term_exit(lower, frame->kind, frame->base, &out));
    else if (is_expr_kind(frame->kind))
        CN_TRY(sparql_expr_exit(lower, frame->kind, frame->base, &out));
    else if (is_query_kind(frame->kind))
        CN_TRY(sparql_query_exit(lower, frame->kind, frame->base, &out));
    else
        CN_TRY(sparql_pattern_exit(lower, frame->kind, frame->base, &out));
    lower->n_items = frame->base;
    return sparql_item_push(lower, &out);
}

static cn_status sparql_start(struct sparql_lower *lower)
{
    CN_TRY(pc_stack_open(&lower->frames, lower->parse->ctx, sizeof(struct sparql_lower_frame)));
    lower->frames_open = true;
    CN_TRY(pc_stack_open(&lower->scratch, lower->parse->ctx, sizeof(plan_ref)));
    lower->scratch_open = true;
    CN_TRY(pc_array_open(&lower->items, lower->parse->ctx, sizeof(struct sparql_item), 64));
    lower->items_open = true;
    lower->started = true;
    struct lang_ast root;
    CN_TRY(ast_read(lower, lower->parse->root, &root));
    return frame_open(lower, lower->parse->root, &root, 0, &lower->cur);
}

void sparql_lower_open(struct sparql_lower *lower, struct sparql_parse *parse, struct sparql_syms *syms,
                       struct binder *binder, struct exec_lobs *lobs, uint64_t graph)
{
    *lower = (struct sparql_lower){.parse = parse,
                                   .syms = syms,
                                   .binder = binder,
                                   .lobs = lobs,
                                   .arena = parse->arena,
                                   .graph = graph,
                                   .result_kind = PLAN_RESULT_BAG};
}

void sparql_lower_close(struct sparql_lower *lower)
{
    if (lower->frames_open) pc_stack_close(&lower->frames);
    if (lower->scratch_open) pc_stack_close(&lower->scratch);
    if (lower->items_open) pc_array_close(&lower->items);
    lower->frames_open = lower->scratch_open = lower->items_open = false;
}

cn_status sparql_lower_step(struct sparql_lower *lower)
{
    if (!lower->started) CN_TRY(sparql_start(lower));
    for (uint32_t nodes = 0;; nodes++) {
        if (nodes == SPARQL_TURN_NODES) return LANG_YIELD;
        struct sparql_lower_frame *frame = &lower->cur;
        if (frame->next == frame->count) {
            uint16_t kind = frame->kind;
            CN_TRY(leave(lower));
            cn_status status = pc_stack_pop(&lower->frames, frame);
            if (status == CN_EOF) return CN_OK;
            CN_TRY(status);
            // WITH's IRI is the default graph for the update's templates and pattern (Update 3.1.3).
            if (frame->kind == SPARQL_P_WITHMODIFY && kind == SPARQL_P_IRI && lower->with == 0) {
                struct sparql_item iri;
                CN_TRY(sparql_item_get(lower, lower->n_items - 1, &iri));
                lower->with = iri.a;
            }
            continue;
        }
        plan_ref ref = 0;
        struct lang_ast ast;
        CN_TRY(plan_list_get(lower->arena, frame->children, frame->next++, &ref));
        CN_TRY(ast_read(lower, ref, &ast));
        if (ast.kind == LANG_AST_LITERAL) {
            struct sparql_item token = {.what = ITEM_TOKEN,
                                        .kind = (uint16_t)(ast.token >> 16),
                                        .n = (uint32_t)(ast.token & 0xFFFF),
                                        .offset = ast.offset,
                                        .c = ast.len};
            CN_TRY(sparql_item_push(lower, &token));
            continue;
        }
        plan_ref graph = frame->graph;
        if (frame->kind == SPARQL_P_GRAPHGRAPHPATTERN && ast.kind == SPARQL_P_GROUPGRAPHPATTERN) {
            struct sparql_item name;
            struct sparql_term term;
            CN_TRY(sparql_item_get(lower, frame->base + 1, &name));
            CN_TRY(sparql_rec_read(lower, name.a, &term, sizeof term));
            graph = name.a;
            // The group reads its graph into a hidden column. ?g is bound only once the group is joined with the graph
            // names (18.6), so the group itself never sees it.
            if (term.kind != TERM_IRI) {
                CN_TRY(sparql_hidden_term(lower, &name.b));
                graph = name.b;
            }
            CN_TRY(pc_array_set(&lower->items, frame->base + 1, &name));
        }
        if (ast.kind == SPARQL_P_UPDATE1) lower->from = lower->from_named = lower->with = 0;
        struct sparql_lower_frame child;
        CN_TRY(frame_open(lower, ref, &ast, graph, &child));
        child.splice = splices(frame, ast.kind);
        if (ast.kind == SPARQL_P_EXISTSCALL || ast.kind == SPARQL_P_NOTEXISTSCALL) {
            child.missing = lower->missing;
            lower->missing = 0;
        }
        CN_TRY(pc_stack_push(&lower->frames, frame));
        lower->cur = child;
    }
}
