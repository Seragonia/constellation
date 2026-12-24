/* Queries and projections: the clauses of each single query in order, UNION between them, and WITH and RETURN with
 * their grouping, DISTINCT, ORDER BY, SKIP, LIMIT and WHERE. */
#include "cy_bind.h"

#include <string.h>

/* The query frame: its states, and what the single query in progress has done. */
enum : uint8_t { Q_ENTER = 0, Q_NEXT, Q_CLAUSE };
enum : uint32_t {
    Q_RETURNED = 1,
    Q_UPDATED = 2,
    Q_UNION = 4,
    Q_UNION_ALL = 8,
    Q_ENDABLE = 16,
    Q_FINISHED = 32,
    Q_EXCEPT = 64,
    Q_INTERSECT = 128,
    Q_CONJUNCTION = Q_EXCEPT | Q_INTERSECT
};

/* Projection frame states, in order. */
enum : uint8_t { P_ENTER = 0, P_ITEM, P_SORT, P_SKIP, P_LIMIT, P_BUILT, P_WHERE, P_WHERE_KEPT };

static cn_status composition(struct cy_bind *bind, uint64_t pos, const char *message)
{
    return cy_fail(bind, CN_ERR_SEMANTIC, CY_DETAIL_INVALID_CLAUSE_COMPOSITION, pos, message);
}

static uint8_t clause_frame(uint16_t keyword)
{
    switch (keyword) {
    case CY_KW_MATCH: return CY_F_MATCH;
    case CY_KW_WITH:
    case CY_KW_RETURN: return CY_F_PROJECTION;
    case CY_KW_UNWIND: return CY_F_UNWIND;
    case CY_KW_CREATE: return CY_F_CREATE;
    case CY_KW_MERGE: return CY_F_MERGE;
    case CY_KW_SET: return CY_F_SET;
    case CY_KW_REMOVE: return CY_F_REMOVE;
    case CY_KW_DELETE: return CY_F_DELETE;
    case CY_KW_CALL: return CY_F_CALL;
    case CY_KW_FOREACH: return CY_F_FOREACH;
    case CY_KW_COPY: return CY_F_COPY;
    default: return CY_F_LOAD;
    }
}

static int name_compare(struct cy_bind *bind, plan_ref lhs, plan_ref rhs)
{
    int order = 0;
    return bind_name_compare(bind->binder, lhs, rhs, &order) == CN_OK ? order : 0;
}

static cn_status columns(struct cy_bind *bind, uint32_t first, uint32_t count, plan_ref *items)
{
    for (uint32_t i = 0; i < count; i++) {
        plan_ref column = 0;
        CN_TRY(cy_column(bind, first + i, &column));
        CN_TRY(cy_append(bind, items, column));
    }
    return CN_OK;
}

/* Queries */

/* The end of one single query: it must RETURN unless it may end otherwise. Its plan and names wait for UNION. */
static cn_status branch_end(struct cy_bind *bind, struct cy_bind_frame *frame)
{
    plan_ref plan = 0;
    bool ends = (frame->flags & CY_QF_NO_RETURN) ||
                ((frame->flags & CY_QF_UNIT_OK) && (frame->extra & (Q_UPDATED | Q_ENDABLE)));
    if (!(frame->extra & Q_RETURNED) && !ends)
        return composition(bind, frame->node.offset + frame->node.len, "a query ends with RETURN unless it updates");
    CN_TRY(cy_place(bind));
    CN_TRY(cy_source(bind, &plan));
    CN_TRY(cy_append(bind, &frame->keep[0], plan));
    CN_TRY(cy_append(bind, &frame->keep[1], frame->out));
    frame->out = 0;
    frame->extra &= ~(uint32_t)Q_RETURNED;
    return CN_OK;
}

/* The names of each branch must be those of the first. *maps gets, for each branch, the list of its columns in the name
 * order of the first. */
cn_status cy_union_maps(struct cy_bind *bind, plan_ref branch_names, uint64_t n_branches, uint64_t pos, plan_ref *maps)
{
    plan_ref first_names = 0;
    uint64_t n_names = 0;
    CN_TRY(cy_get(bind, branch_names, 0, &first_names));
    CN_TRY(plan_list_count(bind->arena, first_names, &n_names));
    for (uint64_t branch = 0; branch < n_branches; branch++) {
        plan_ref names = 0, map = 0;
        uint64_t count = 0;
        CN_TRY(cy_get(bind, branch_names, branch, &names));
        CN_TRY(plan_list_count(bind->arena, names, &count));
        if (count != n_names)
            return cy_fail(bind, CN_ERR_SEMANTIC, CY_DETAIL_DIFFERENT_COLUMNS_IN_UNION, pos,
                           "all parts of a UNION return the same columns");
        for (uint64_t j = 0; j < n_names; j++) {
            plan_ref want = 0;
            uint64_t at = 0;
            CN_TRY(cy_get(bind, first_names, j, &want));
            for (; at < count; at++) {
                plan_ref have = 0;
                CN_TRY(cy_get(bind, names, at, &have));
                if (cy_name_equal(bind, want, have)) break;
            }
            if (at == count)
                return cy_fail(bind, CN_ERR_SEMANTIC, CY_DETAIL_DIFFERENT_COLUMNS_IN_UNION, pos,
                               "all parts of a UNION return the same columns");
            CN_TRY(cy_append(bind, &map, at));
        }
        CN_TRY(cy_append(bind, maps, map));
    }
    return CN_OK;
}

/* The Union maps the output columns to those of each branch by name. */
static cn_status union_plan(struct cy_bind *bind, const struct cy_bind_frame *frame, uint64_t n_branches, plan_ref *out)
{
    plan_ref union_node = 0, branch = 0;
    struct plan_set_op record = {0};
    CN_TRY(cy_union_maps(bind, frame->keep[1], n_branches, frame->node.offset, &record.columns));
    CN_TRY(cy_get(bind, frame->keep[0], 0, &branch));
    CN_TRY(cy_node(bind, PLAN_OP_UNION, branch, &record, sizeof record, &union_node));
    for (uint64_t branch_at = 1; branch_at < n_branches; branch_at++) {
        CN_TRY(cy_get(bind, frame->keep[0], branch_at, &branch));
        CN_TRY(plan_node_child_add(bind->arena, union_node, branch));
    }
    if (!(frame->extra & Q_UNION_ALL)) CN_TRY(cy_node_set(bind, union_node, PLAN_NODE_DISTINCT, 0, 0, 0));
    *out = union_node;
    return CN_OK;
}

/* The finished query: one branch, or the Union of several, under a Result at the top. */
static cn_status query_finish(struct cy_bind *bind, struct cy_bind_frame *frame)
{
    plan_ref plan = 0, names = 0;
    uint64_t n_branches = 0, n_names = 0;
    CN_TRY(branch_end(bind, frame));
    CN_TRY(plan_list_count(bind->arena, frame->keep[0], &n_branches));
    CN_TRY(cy_get(bind, frame->keep[1], 0, &names));
    CN_TRY(plan_list_count(bind->arena, names, &n_names));
    if (n_branches > 1 && (frame->extra & Q_CONJUNCTION))
        CN_TRY(cy_gql_conjunction(bind, frame->keep[0], frame->keep[1], (frame->extra & Q_INTERSECT) != 0,
                                  (frame->extra & Q_UNION_ALL) != 0, frame->node.offset, &plan));
    else if (n_branches > 1)
        CN_TRY(union_plan(bind, frame, n_branches, &plan));
    else
        CN_TRY(cy_get(bind, frame->keep[0], 0, &plan));
    if (frame->flags & CY_QF_TOP) {
        struct plan_result result = {.names = names};
        for (uint64_t i = 0; i < n_names; i++) CN_TRY(cy_append(bind, &result.columns, i));
        CN_TRY(cy_node(bind, PLAN_OP_RESULT, plan, &result, sizeof result, &plan));
    }
    CN_TRY(bind_scope_pop(bind->binder));
    bind->value = (struct cy_val){
        .expr = plan, .aux = names, .col = (uint32_t)n_names, .flags = (frame->extra & Q_UPDATED) ? 1u : 0u};
    return cy_done(bind);
}

static cn_status query_union(struct cy_bind *bind, struct cy_bind_frame *frame, const struct lang_ast *node)
{
    uint32_t kind = (node->flags & CY_FLAG_ALL) ? Q_UNION_ALL : Q_UNION;
    if ((frame->extra & (Q_UNION | Q_UNION_ALL)) & ~kind)
        return composition(bind, node->offset, "UNION and UNION ALL cannot be mixed");
    /* GQL's EXCEPT and INTERSECT: every two consecutive branches are joined by the same kind of conjunction. */
    uint32_t conjunction = node->op == CY_GQL_EXCEPT ? Q_EXCEPT : node->op == CY_GQL_INTERSECT ? Q_INTERSECT : 0;
    if ((frame->extra & (Q_UNION | Q_UNION_ALL)) && (frame->extra & Q_CONJUNCTION) != conjunction)
        return composition(bind, node->offset, "one composite query takes one kind of conjunction");
    frame->extra |= kind | conjunction;
    CN_TRY(branch_end(bind, frame));
    CN_TRY(cy_ctx_restore(bind, frame->keep[2]));
    CN_TRY(bind_scope_pop(bind->binder));
    return bind_scope_push(bind->binder);
}

cn_status cy_query_step(struct cy_bind *bind)
{
    struct cy_bind_frame *frame = &bind->top;
    if (frame->state == Q_ENTER) {
        CN_TRY(bind_scope_push(bind->binder));
        CN_TRY(cy_ctx_save(bind, &frame->keep[2]));
        frame->state = Q_NEXT;
        return CN_OK;
    }
    if (frame->state == Q_CLAUSE && bind->value.aux != 0) {
        frame->out = bind->value.aux;
        frame->extra |= Q_RETURNED;
    }
    frame->state = Q_NEXT;
    if (frame->index >= frame->count) return query_finish(bind, frame);
    plan_ref child = 0;
    struct lang_ast node;
    CN_TRY(cy_child(bind, &frame->node, frame->index++, &child));
    CN_TRY(cy_ast(bind, child, &node));
    if (node.kind == CY_AST_UNION) return query_union(bind, frame, &node);
    if (node.kind == CY_AST_SCHEMA)
        return composition(bind, node.offset, "an index or constraint command is a query of its own");
    if (frame->extra & Q_RETURNED) return composition(bind, node.offset, "RETURN can only be the last clause");
    if (frame->extra & Q_FINISHED) return composition(bind, node.offset, "FINISH can only be the last statement");
    if (node.kind == CY_AST_CLAUSE && node.op == CY_GQL_FINISH) {
        frame->extra |= Q_FINISHED | Q_ENDABLE;
        return CN_OK;
    }
    uint8_t kind = clause_frame(node.op);
    bool update = kind == CY_F_CREATE || kind == CY_F_MERGE || kind == CY_F_SET || kind == CY_F_REMOVE ||
                  kind == CY_F_DELETE || kind == CY_F_FOREACH || kind == CY_F_COPY;
    if (update && (frame->flags & CY_QF_READ_ONLY))
        return composition(bind, node.offset, "a subquery used as an expression cannot update the graph");
    if (update) frame->extra |= Q_UPDATED;
    if (kind == CY_F_CALL) frame->extra |= Q_ENDABLE;
    bind->value = (struct cy_val){0};
    frame->state = Q_CLAUSE;
    uint16_t flags = frame->flags | (frame->count == 1 ? CY_QF_ALONE : 0);
    return cy_push(bind, kind, child, flags);
}

/* Projections */

/* The variables of the current part, sorted by name, as the items of *. */
static cn_status star_items(struct cy_bind *bind, struct cy_proj *proj)
{
    uint64_t count = 0;
    plan_ref last = 0;
    CN_TRY(plan_list_count(bind->arena, bind->ctx.vars, &count));
    for (uint64_t rank = 0; rank < count; rank++) {
        plan_ref best = 0, best_name = 0;
        for (uint64_t i = 0; i < count; i++) {
            plan_ref ref = 0;
            struct cy_var var;
            CN_TRY(cy_get(bind, bind->ctx.vars, i, &ref));
            CN_TRY(cy_read(bind, ref, &var, sizeof var));
            if (last != 0 && name_compare(bind, var.name, last) <= 0) continue;
            if (best == 0 || name_compare(bind, var.name, best_name) < 0) {
                best = ref;
                best_name = var.name;
            }
        }
        if (best == 0) break;
        last = best_name;
        CN_TRY(cy_append(bind, &proj->items, 0));
        CN_TRY(cy_append(bind, &proj->star, best));
        CN_TRY(cy_append(bind, &proj->named, 0));
        CN_TRY(cy_append(bind, &proj->names, best_name));
    }
    return CN_OK;
}

/* An item's name: its alias, or its text without the trailing blanks. */
static cn_status item_name(struct cy_bind *bind, const struct lang_ast *item, plan_ref alias, plan_ref *name)
{
    struct lang_ast node;
    if (alias != 0) {
        CN_TRY(cy_ast(bind, alias, &node));
        return cy_name(bind, &node, 0, name);
    }
    // The trailing blanks are found from the end, one piece at a time, so the item can be of any length.
    uint64_t len = item->len;
    for (bool blank = true; blank && len > 0;) {
        uint8_t piece[256];
        const uint32_t want = len < sizeof piece ? (uint32_t)len : (uint32_t)sizeof piece;
        uint32_t got = 0;
        CN_TRY(lang_scan_read(bind->parser->scanner, item->offset + len - want, piece, want, &got));
        if (got != want) return CN_ERR_INTERNAL;
        for (uint32_t i = want; blank && i > 0; i--) {
            const uint8_t c = piece[i - 1];
            blank = c == ' ' || c == '\t' || c == '\n' || c == '\r';
            if (blank) len--;
        }
    }
    return cy_name_src(bind, item->offset, len, name);
}

static cn_status proj_part(struct cy_bind *bind, struct cy_proj *proj, plan_ref ref, bool *star)
{
    struct lang_ast node;
    CN_TRY(cy_ast(bind, ref, &node));
    if (node.kind == CY_AST_SORT_ITEM) return cy_append(bind, &proj->sorts, ref);
    if (node.kind == CY_AST_CLAUSE) {
        plan_ref expr = 0;
        CN_TRY(cy_child(bind, &node, 0, &expr));
        if (node.op == CY_KW_LIMIT)
            proj->limit = expr;
        else if (node.op == CY_KW_WHERE)
            proj->where = expr;
        else
            proj->skip = expr;
        return CN_OK;
    }
    if (node.op == CY_P_STAR) {
        *star = true;
        return star_items(bind, proj);
    }
    plan_ref expr = 0, alias = 0, name = 0;
    struct lang_ast expr_ast;
    CN_TRY(cy_child(bind, &node, 0, &expr));
    CN_TRY(cy_child(bind, &node, 1, &alias));
    CN_TRY(cy_ast(bind, expr, &expr_ast));
    if (proj->is_with && alias == 0 && expr_ast.kind != LANG_AST_VARIABLE && proj->no_alias == 0)
        proj->no_alias = node.offset + 1;
    CN_TRY(item_name(bind, &node, alias, &name));
    CN_TRY(cy_append(bind, &proj->items, expr));
    CN_TRY(cy_append(bind, &proj->star, 0));
    CN_TRY(cy_append(bind, &proj->named, node.flags & CY_FLAG_GQL_GROUP));
    return cy_append(bind, &proj->names, name);
}

/* Grouping keys are the items that GROUP BY names, without one those that do not have aggregates; a variable, or a
 * property of one, is a simple key. */
static cn_status proj_classify(struct cy_bind *bind, const struct lang_ast *clause, struct cy_proj *proj)
{
    const bool grouped = (clause->flags & CY_FLAG_GQL_GROUP) != 0;
    for (uint64_t i = 0; i < proj->n_items; i++) {
        plan_ref expr = 0;
        uint64_t named = 0;
        struct lang_ast node, subject;
        bool aggregate = false;
        CN_TRY(cy_get(bind, proj->items, i, &expr));
        CN_TRY(cy_has_aggregate(bind, expr, &aggregate));
        CN_TRY(cy_get(bind, proj->named, i, &named));
        if (grouped && (expr == 0 || (aggregate && named != 0)))
            return cy_fail(bind, CN_ERR_SEMANTIC, CY_DETAIL_INVALID_AGGREGATION, clause->offset,
                           "GROUP BY takes neither * nor an item with an aggregate");
        const bool key = grouped ? named != 0 : !aggregate;
        CN_TRY(cy_ast(bind, expr, &node));
        subject = (struct lang_ast){0};
        if (node.kind == LANG_AST_PROPERTY) {
            plan_ref first = 0;
            CN_TRY(cy_child(bind, &node, 0, &first));
            CN_TRY(cy_ast(bind, first, &subject));
        }
        bool simple = expr == 0 || node.kind == LANG_AST_VARIABLE || subject.kind == LANG_AST_VARIABLE;
        uint64_t kind = 0;
        if (key) kind = CY_ITEM_KEY | (simple ? CY_ITEM_SIMPLE : 0) | ((uint64_t)proj->n_keys++ << 8);
        if (!key) CN_TRY(cy_count_subqueries(bind, expr, true, &proj->n_extra));
        proj->aggregating |= aggregate || grouped ? 1 : 0;
        CN_TRY(cy_append(bind, &proj->kinds, kind));
    }
    proj->n_keys += proj->n_extra;
    return CN_OK;
}

static cn_status proj_open(struct cy_bind *bind, struct cy_bind_frame *frame)
{
    struct cy_proj proj = {.base = bind->ctx.base,
                           .part = ++bind->next_id,
                           .is_with = frame->node.op == CY_KW_WITH,
                           .distinct = (frame->node.flags & CY_FLAG_DISTINCT) != 0};
    bool star = false;
    for (uint64_t i = 0; i < frame->count; i++) {
        plan_ref child = 0;
        CN_TRY(cy_child(bind, &frame->node, i, &child));
        CN_TRY(proj_part(bind, &proj, child, &star));
    }
    CN_TRY(plan_list_count(bind->arena, proj.names, &proj.n_items));
    if (star && proj.n_items == 0 && !proj.is_with)
        return cy_fail(bind, CN_ERR_SEMANTIC, CY_DETAIL_NO_VARIABLES_IN_SCOPE, frame->node.offset,
                       "* needs a variable in scope");
    bool repeat = false;
    CN_TRY(bind_names_repeat(bind->binder, proj.names, proj.n_items, &repeat));
    if (repeat)
        return cy_fail(bind, CN_ERR_SEMANTIC, CY_DETAIL_COLUMN_NAME_CONFLICT, frame->node.offset,
                       "two columns have the same name");
    CN_TRY(proj_classify(bind, &frame->node, &proj));
    if (proj.aggregating && (frame->node.flags & CY_FLAG_GQL_NO_AGG))
        return cy_fail(bind, CN_ERR_SEMANTIC, CY_DETAIL_INVALID_AGGREGATION, frame->node.offset,
                       "FILTER and LET take no aggregate");
    CN_TRY(cy_new(bind, &proj, sizeof proj, &frame->out));
    bind->ctx.proj = frame->out;
    frame->index = 0;
    return CN_OK;
}

/* Whether the projection keeps its input columns until ORDER BY and the WHERE of WITH are done, so that both still see
 * the earlier variables. */
static bool keeps_input(struct cy_bind *bind, const struct cy_proj *proj)
{
    uint64_t n_sorts = 0;
    if (proj->aggregating || proj->distinct) return false;
    if (plan_list_count(bind->arena, proj->sorts, &n_sorts) != CN_OK) return false;
    return n_sorts > 0 || (proj->is_with && proj->where != 0);
}

static bool order_mode(const struct cy_proj *proj)
{
    return proj->aggregating || proj->distinct;
}

static cn_status order_scope(struct cy_bind *bind, const struct cy_proj *proj)
{
    CN_TRY(bind_scope_push(bind->binder));
    for (uint64_t i = 0; i < proj->n_items; i++) {
        plan_ref name = 0;
        uint64_t tags = 0;
        CN_TRY(cy_get(bind, proj->names, i, &name));
        CN_TRY(cy_get(bind, proj->types, i, &tags));
        uint32_t col = (order_mode(proj) ? proj->base : proj->n_old) + (uint32_t)i;
        struct cy_var var = {.type = {(uint32_t)tags, 0}, .col = col, .part = proj->part, .ctx_id = bind->ctx.id};
        var.kind = cy_kind_of(var.type);
        CN_TRY(cy_declare_name(bind, name, &var, 0));
    }
    return CN_OK;
}

/* SKIP and LIMIT accept a non-negative integer constant. */
static cn_status const_check(struct cy_bind *bind, plan_ref expr)
{
    struct lang_ast node, operand;
    CN_TRY(cy_ast(bind, expr, &node));
    if (node.kind == LANG_AST_LITERAL && (node.token >> 16) == LANG_TOK_FLOAT)
        return cy_fail(bind, CN_ERR_SEMANTIC, CY_DETAIL_INVALID_ARGUMENT_TYPE, node.offset,
                       "SKIP and LIMIT take an integer");
    if (node.kind != LANG_AST_UNARY || node.op != CY_P_MINUS) return CN_OK;
    plan_ref child = 0;
    CN_TRY(cy_child(bind, &node, 0, &child));
    CN_TRY(cy_ast(bind, child, &operand));
    if (operand.kind == LANG_AST_LITERAL && (operand.token >> 16) == LANG_TOK_FLOAT)
        return cy_fail(bind, CN_ERR_SEMANTIC, CY_DETAIL_INVALID_ARGUMENT_TYPE, node.offset,
                       "SKIP and LIMIT take an integer");
    if (operand.kind == LANG_AST_LITERAL && (operand.token >> 16) == LANG_TOK_INTEGER)
        return cy_fail(bind, CN_ERR_SEMANTIC, CY_DETAIL_NEGATIVE_INTEGER_ARGUMENT, node.offset,
                       "SKIP and LIMIT take a non-negative integer");
    return CN_OK;
}

/* The plan of the projection: grouping or projecting, DISTINCT, Sort, then Limit. */
static cn_status proj_build(struct cy_bind *bind, const struct cy_bind_frame *frame, const struct cy_proj *proj)
{
    plan_ref items = 0, source = 0;
    uint64_t n_hidden = 0, n_sorts = 0;
    uint32_t base = proj->base, n_items = (uint32_t)proj->n_items;
    CN_TRY(plan_list_count(bind->arena, proj->hidden, &n_hidden));
    CN_TRY(plan_list_count(bind->arena, proj->keys, &n_sorts));
    CN_TRY(columns(bind, 0, base, &items));
    if (proj->aggregating) {
        struct plan_aggregate group = {.functions = proj->aggs};
        CN_TRY(columns(bind, 0, base, &group.keys));
        for (uint64_t i = 0; i < proj->n_items; i++) {
            uint64_t kind = 0;
            plan_ref expr = 0;
            CN_TRY(cy_get(bind, proj->kinds, i, &kind));
            CN_TRY(cy_get(bind, proj->exprs, i, &expr));
            if (kind & CY_ITEM_KEY) CN_TRY(cy_append(bind, &group.keys, expr));
            if (kind & CY_ITEM_KEY) CN_TRY(cy_column(bind, base + (uint32_t)(kind >> 8), &expr));
            CN_TRY(cy_append(bind, &items, expr));
        }
        // A comprehension that runs subqueries inline takes one key for all of them. A null key groups nothing.
        uint64_t used = 0;
        CN_TRY(plan_list_count(bind->arena, proj->extra_keys, &used));
        for (uint64_t extra = 0; extra < proj->n_extra; extra++) {
            uint64_t key = 0;
            if (extra < used) {
                CN_TRY(cy_get(bind, proj->extra_keys, extra, &key));
            } else {
                val_ref null = {.tag = FMT_TAG_NULL};
                plan_ref constant = 0;
                CN_TRY(cy_const(bind, 0, &null, &constant));
                key = constant;
            }
            CN_TRY(cy_append(bind, &group.keys, key));
        }
        for (uint64_t hidden = 0; hidden < n_hidden; hidden++) {
            uint64_t agg = 0;
            plan_ref column = 0;
            CN_TRY(cy_get(bind, proj->hidden, hidden, &agg));
            CN_TRY(cy_column(bind, base + proj->n_keys + (uint32_t)agg, &column));
            CN_TRY(cy_append(bind, &items, column));
        }
        CN_TRY(cy_source(bind, &source));
        if (base > 0 && proj->n_keys == 0) {
            /* Without a grouping key, every outer row gets one row, even over no input, where an Aggregate keyed on the
             * columns of the outer row would give none. So a keyless Aggregate runs under an Apply that puts those
             * columns in front. */
            struct plan_aggregate alone = {.functions = proj->aggs};
            plan_ref outer = 0, inner = 0;
            CN_TRY(cy_node(bind, PLAN_OP_AGGREGATE, source, &alone, sizeof alone, &inner));
            CN_TRY(cy_argument(bind, &outer));
            CN_TRY(cy_apply(bind, outer, inner, base, PLAN_JOIN_INNER, PLAN_COL_NONE, &bind->ctx.plan));
        } else {
            CN_TRY(cy_node(bind, PLAN_OP_AGGREGATE, source, &group, sizeof group, &bind->ctx.plan));
        }
        CN_TRY(cy_project(bind, items, false, base + n_items + (uint32_t)n_hidden));
    } else if (keeps_input(bind, proj)) {
        CN_TRY(cy_project(bind, proj->exprs, true, proj->n_old + n_items));
    } else {
        for (uint64_t i = 0; i < proj->n_items; i++) {
            plan_ref expr = 0;
            CN_TRY(cy_get(bind, proj->exprs, i, &expr));
            CN_TRY(cy_append(bind, &items, expr));
        }
        CN_TRY(cy_project(bind, items, false, base + n_items));
    }
    if (proj->distinct) {
        struct plan_distinct distinct = {0};
        if (n_hidden > 0) CN_TRY(columns(bind, 0, base + n_items, &distinct.keys));
        CN_TRY(cy_node(bind, PLAN_OP_DISTINCT, bind->ctx.plan, &distinct, sizeof distinct, &bind->ctx.plan));
    }
    if (n_sorts > 0) {
        struct plan_sort sort = {.keys = proj->keys};
        // Subqueries in ORDER BY run on the projected rows, after the item columns. The drop removes their columns.
        CN_TRY(cy_place(bind));
        CN_TRY(cy_node(bind, PLAN_OP_SORT, bind->ctx.plan, &sort, sizeof sort, &bind->ctx.plan));
    }
    if (frame->keep[0] != 0 || frame->keep[1] != 0) {
        struct plan_limit limit = {.skip = frame->keep[0], .limit = frame->keep[1]};
        CN_TRY(cy_node(bind, PLAN_OP_LIMIT, bind->ctx.plan, &limit, sizeof limit, &bind->ctx.plan));
    }
    return CN_OK;
}

/* Only the outer columns (WITH) and the items remain. */
static cn_status proj_drop(struct cy_bind *bind, const struct cy_proj *proj)
{
    plan_ref items = 0;
    uint32_t base = proj->base, n_items = (uint32_t)proj->n_items;
    uint32_t first = keeps_input(bind, proj) ? (uint32_t)proj->n_old : base;
    uint32_t keep = proj->is_with ? base : 0;
    if (first == keep && bind->ctx.n_cols == keep + n_items) return CN_OK;
    CN_TRY(columns(bind, 0, keep, &items));
    CN_TRY(columns(bind, first, n_items, &items));
    return cy_project(bind, items, false, keep + n_items);
}

/* After WITH, only its items are variables, in a new part. */
static cn_status proj_new_part(struct cy_bind *bind, const struct cy_proj *proj)
{
    CN_TRY(bind_scope_pop(bind->binder));
    CN_TRY(bind_scope_push(bind->binder));
    bind->ctx.vars = 0;
    bind->ctx.part = proj->part;
    for (uint64_t i = 0; i < proj->n_items; i++) {
        plan_ref name = 0;
        uint64_t tags = 0;
        CN_TRY(cy_get(bind, proj->names, i, &name));
        CN_TRY(cy_get(bind, proj->types, i, &tags));
        struct cy_var var = {
            .type = {(uint32_t)tags, 0}, .col = proj->base + (uint32_t)i, .part = proj->part, .ctx_id = bind->ctx.id};
        var.kind = cy_kind_of(var.type);
        CN_TRY(cy_declare_name(bind, name, &var, 0));
    }
    return CN_OK;
}

/* Binds what the state asks for next. A * variable needs no frame. */
static cn_status proj_items(struct cy_bind *bind, struct cy_bind_frame *frame, struct cy_proj *proj, bool *pushed)
{
    *pushed = false;
    for (; frame->index < proj->n_items; frame->index++) {
        plan_ref expr = 0, var_ref = 0;
        uint64_t kind = 0;
        CN_TRY(cy_get(bind, proj->star, frame->index, &var_ref));
        if (var_ref == 0) {
            CN_TRY(cy_get(bind, proj->items, frame->index, &expr));
            CN_TRY(cy_get(bind, proj->kinds, frame->index, &kind));
            bind->ctx.mode = (kind & CY_ITEM_KEY) ? CY_MODE_NORMAL : CY_MODE_AGG_ITEM;
            *pushed = true;
            return cy_push_expr(bind, expr, 0);
        }
        struct cy_var var;
        CN_TRY(cy_read(bind, var_ref, &var, sizeof var));
        CN_TRY(cy_var_expr(bind, &var, &expr));
        CN_TRY(cy_append(bind, &proj->exprs, expr));
        CN_TRY(cy_append(bind, &proj->types, var.type.tags));
    }
    bind->ctx.mode = CY_MODE_NORMAL;
    CN_TRY(cy_place(bind));
    proj->n_old = bind->ctx.n_cols;
    return CN_OK;
}

static cn_status proj_sorts(struct cy_bind *bind, const struct cy_bind_frame *frame, const struct cy_proj *proj,
                            bool *pushed)
{
    uint64_t n_sorts = 0;
    *pushed = false;
    CN_TRY(plan_list_count(bind->arena, proj->sorts, &n_sorts));
    if (n_sorts == 0) return CN_OK;
    if (frame->index == 0) CN_TRY(order_scope(bind, proj));
    if (frame->index < n_sorts) {
        plan_ref sort = 0, expr = 0;
        struct lang_ast node;
        bool aggregate = false;
        CN_TRY(cy_get(bind, proj->sorts, frame->index, &sort));
        CN_TRY(cy_ast(bind, sort, &node));
        CN_TRY(cy_child(bind, &node, 0, &expr));
        CN_TRY(cy_has_aggregate(bind, expr, &aggregate));
        bind->ctx.mode = order_mode(proj) ? CY_MODE_ORDER : CY_MODE_NORMAL;
        bind->ctx.sort_agg = aggregate ? 1 : 0;
        *pushed = true;
        return cy_push_expr(bind, expr, 0);
    }
    bind->ctx.mode = CY_MODE_NORMAL;
    bind->ctx.sort_agg = 0;
    return bind_scope_pop(bind->binder);
}

/* Takes the value that the last state asked for. */
static cn_status proj_absorb(struct cy_bind *bind, struct cy_bind_frame *frame, struct cy_proj *proj)
{
    struct cy_val got = bind->value;
    switch (frame->state) {
    case P_ITEM:
        CN_TRY(cy_append(bind, &proj->exprs, got.expr));
        CN_TRY(cy_append(bind, &proj->types, got.type.tags));
        frame->index++;
        return CN_OK;
    case P_SORT: {
        plan_ref sort = 0, key = 0;
        struct lang_ast node;
        CN_TRY(cy_get(bind, proj->sorts, frame->index, &sort));
        CN_TRY(cy_ast(bind, sort, &node));
        struct plan_sort_key record = {.expr = got.expr, .descending = node.op == CY_KW_DESC ? 1 : 0};
        CN_TRY(cy_new(bind, &record, sizeof record, &key));
        CN_TRY(cy_append(bind, &proj->keys, key));
        frame->index++;
        return CN_OK;
    }
    case P_SKIP: frame->keep[0] = got.expr; return CN_OK;
    default: frame->keep[1] = got.expr; return CN_OK;
    }
}

/* SKIP or LIMIT, when written: pushes its expression in constant mode. */
static cn_status proj_const(struct cy_bind *bind, plan_ref expr, bool *pushed)
{
    *pushed = expr != 0;
    if (expr == 0) return CN_OK;
    CN_TRY(const_check(bind, expr));
    bind->ctx.mode = CY_MODE_CONST;
    return cy_push_expr(bind, expr, 0);
}

static cn_status proj_where(struct cy_bind *bind, struct cy_bind_frame *frame, const struct cy_proj *proj,
                            uint8_t state)
{
    frame->state = state;
    bind->ctx.mode = state == P_WHERE_KEPT && order_mode(proj) ? CY_MODE_ORDER : CY_MODE_NORMAL;
    if (bind->ctx.mode == CY_MODE_ORDER) bind->ctx.proj = frame->out;
    return cy_push_expr(bind, proj->where, CY_EF_PREDICATE);
}

static cn_status proj_finish(struct cy_bind *bind, struct cy_bind_frame *frame, const struct cy_proj *proj)
{
    bind->ctx.mode = CY_MODE_NORMAL;
    bind->ctx.proj = 0;
    if (proj->no_alias != 0)
        return cy_fail(bind, CN_ERR_SEMANTIC, CY_DETAIL_NO_EXPRESSION_ALIAS, proj->no_alias - 1,
                       "an expression in WITH needs an alias");
    uint64_t n_sorts = 0;
    CN_TRY(plan_list_count(bind->arena, proj->sorts, &n_sorts));
    if (proj->is_with && proj->n_items == 0 && proj->base == 0 && !proj->distinct && n_sorts == 0 &&
        frame->keep[0] == 0 && frame->keep[1] == 0) {
        // WITH * over anonymous elements only: the rows go on unchanged, with no variable in scope.
        CN_TRY(proj_new_part(bind, proj));
        bind->value = (struct cy_val){0};
        if (proj->where == 0) return cy_done(bind);
        return proj_where(bind, frame, proj, P_WHERE);
    }
    CN_TRY(proj_build(bind, frame, proj));
    if (proj->is_with && proj->where != 0 && (keeps_input(bind, proj) || (proj->distinct && !proj->aggregating))) {
        CN_TRY(order_scope(bind, proj));
        return proj_where(bind, frame, proj, P_WHERE_KEPT);
    }
    CN_TRY(proj_drop(bind, proj));
    if (!proj->is_with) {
        bind->value = (struct cy_val){.aux = proj->names, .col = (uint32_t)proj->n_items};
        return cy_done(bind);
    }
    CN_TRY(proj_new_part(bind, proj));
    bind->value = (struct cy_val){0};
    if (proj->where == 0) return cy_done(bind);
    return proj_where(bind, frame, proj, P_WHERE);
}

/* The WHERE of WITH filters after LIMIT. The input columns that were kept are dropped once it is bound. */
static cn_status proj_filter(struct cy_bind *bind, const struct cy_bind_frame *frame)
{
    struct cy_proj proj;
    struct lang_ast where;
    struct cy_val got = bind->value;
    CN_TRY(cy_read(bind, frame->out, &proj, sizeof proj));
    CN_TRY(cy_ast(bind, proj.where, &where));
    CN_TRY(cy_check_predicate(bind, &got, where.offset));
    CN_TRY(cy_filter(bind, got.expr));
    bind->value = (struct cy_val){0};
    bind->ctx.mode = CY_MODE_NORMAL;
    bind->ctx.proj = 0;
    if (frame->state == P_WHERE_KEPT) {
        CN_TRY(bind_scope_pop(bind->binder));
        CN_TRY(proj_drop(bind, &proj));
        CN_TRY(proj_new_part(bind, &proj));
    }
    return cy_done(bind);
}

cn_status cy_projection_step(struct cy_bind *bind)
{
    struct cy_bind_frame *frame = &bind->top;
    struct cy_proj proj;
    bool pushed = false;
    if (frame->state >= P_WHERE) return proj_filter(bind, frame);
    bool entering = frame->state == P_ENTER;
    if (entering) {
        CN_TRY(proj_open(bind, frame));
        frame->state = P_ITEM;
    }
    plan_ref proj_ref = frame->out; // frame turns into the child's once a child is pushed
    CN_TRY(cy_read(bind, proj_ref, &proj, sizeof proj));
    if (!entering) {
        CN_TRY(proj_absorb(bind, frame, &proj));
        if (frame->state == P_SKIP)
            frame->state = P_LIMIT;
        else if (frame->state == P_LIMIT)
            frame->state = P_BUILT;
    }
    if (frame->state == P_ITEM) {
        CN_TRY(proj_items(bind, frame, &proj, &pushed));
        if (!pushed) {
            frame->state = P_SORT;
            frame->index = 0;
        }
    }
    if (!pushed && frame->state == P_SORT) {
        CN_TRY(proj_sorts(bind, frame, &proj, &pushed));
        if (!pushed) frame->state = P_SKIP;
    }
    if (!pushed && frame->state == P_SKIP) {
        CN_TRY(proj_const(bind, proj.skip, &pushed));
        if (!pushed) frame->state = P_LIMIT;
    }
    if (!pushed && frame->state == P_LIMIT) CN_TRY(proj_const(bind, proj.limit, &pushed));
    CN_TRY(cy_write(bind, proj_ref, &proj, sizeof proj));
    if (pushed) return CN_OK;
    return proj_finish(bind, frame, &proj);
}
