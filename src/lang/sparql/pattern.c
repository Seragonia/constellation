/* Turns SPARQL graph patterns into plans (18.2.2): quad scans joined on unbound-compatible keys, OPTIONAL as a left
 * join with the filters of the group on the merged row, UNION padded with unbound columns, MINUS, BIND, VALUES, and
 * property paths. In paths, sequences and alternatives are joins and unions, and '*', '+' and '?' are a reachability
 * search over the position automaton of the path. Columns are named by the symbols in the list of a pattern. */
#include "lower.h"

#include <string.h>

/* The symbol of column i of the pattern, with its maybe-unbound bit kept. */
static cn_status column_sym(struct sparql_lower *lower, const struct sparql_item *item, uint32_t index, plan_ref *out)
{
    return sparql_list_get(lower, item->b, index, out);
}

static cn_status col_expr(struct sparql_lower *lower, uint32_t col, plan_ref *out)
{
    return sparql_expr(lower, PLAN_EXPR_COLUMN, 0, col, 0, out);
}

static cn_status two_args(struct sparql_lower *lower, plan_ref first, plan_ref second, plan_ref *args)
{
    *args = 0;
    CN_TRY(plan_list_append(lower->arena, args, first));
    return plan_list_append(lower->arena, args, second);
}

cn_status sparql_unit(struct sparql_lower *lower, struct sparql_item *out)
{
    struct plan_values values = {.n_rows = 1};
    CN_TRY(plan_list_append(lower->arena, &values.rows, 0));
    *out = (struct sparql_item){.what = ITEM_PATTERN, .flags = ITEM_UNIT};
    return sparql_node(lower, PLAN_OP_VALUES, 0, &values, sizeof values, &out->a);
}

/* A join, then one Project that merges each shared variable into one column and drops the hidden columns. */
cn_status sparql_join(struct sparql_lower *lower, struct sparql_item *left, const struct sparql_item *right,
                      uint8_t join_kind, plan_ref predicate)
{
    if ((left->flags & ITEM_UNIT) && join_kind == PLAN_JOIN_INNER && predicate == 0) {
        plan_ref filter = left->c;
        *left = *right;
        left->c = filter;
        return CN_OK;
    }
    if (join_kind == PLAN_JOIN_INNER) left->flags |= right->flags & ITEM_READS;
    struct plan_join join = {.predicate = predicate, .missing_rule = PLAN_UNBOUND_COMPATIBLE};
    struct plan_project merge = {0};
    plan_ref vars = 0;
    for (uint32_t i = 0; i < left->n; i++) {
        plan_ref sym = 0, item = 0;
        uint32_t j = SPARQL_COLS_NONE;
        CN_TRY(column_sym(lower, left, i, &sym));
        if ((sym & ~SPARQL_MAYBE) == 0) continue;
        CN_TRY(sparql_column(lower, right->b, sym & ~SPARQL_MAYBE, &j));
        CN_TRY(col_expr(lower, i, &item));
        if (j != SPARQL_COLS_NONE) {
            plan_ref other = 0, key_left = 0, key_right = 0;
            CN_TRY(column_sym(lower, right, j, &other));
            // A left join pads a left row that no right row matches, so its right side may be unbound too.
            if (join_kind == PLAN_JOIN_LEFT) other |= SPARQL_MAYBE;
            CN_TRY(col_expr(lower, i, &key_left));
            CN_TRY(col_expr(lower, left->n + j, &key_right));
            CN_TRY(plan_list_append(lower->arena, &join.left_keys, key_left));
            CN_TRY(plan_list_append(lower->arena, &join.right_keys, key_right));
            // A merged column is its bound side. Only two maybe-unbound sides need the choice at run time.
            if ((sym & SPARQL_MAYBE) && !(other & SPARQL_MAYBE)) CN_TRY(col_expr(lower, left->n + j, &item));
            if ((sym & SPARQL_MAYBE) && (other & SPARQL_MAYBE)) {
                plan_ref args = 0, merged = 0;
                CN_TRY(col_expr(lower, left->n + j, &merged));
                CN_TRY(two_args(lower, item, merged, &args));
                CN_TRY(sparql_call(lower, left->offset, "COALESCE", 8, args, &item));
            }
            sym = (sym & other & SPARQL_MAYBE) | (sym & ~SPARQL_MAYBE);
        }
        CN_TRY(plan_list_append(lower->arena, &merge.items, item));
        CN_TRY(plan_list_append(lower->arena, &vars, sym));
    }
    for (uint32_t j = 0; j < right->n; j++) {
        plan_ref sym = 0, item = 0;
        uint32_t i = SPARQL_COLS_NONE;
        CN_TRY(column_sym(lower, right, j, &sym));
        if ((sym & ~SPARQL_MAYBE) == 0) continue;
        CN_TRY(sparql_column(lower, left->b, sym & ~SPARQL_MAYBE, &i));
        if (i != SPARQL_COLS_NONE) continue;
        if (join_kind == PLAN_JOIN_LEFT) sym |= SPARQL_MAYBE;
        CN_TRY(col_expr(lower, left->n + j, &item));
        CN_TRY(plan_list_append(lower->arena, &merge.items, item));
        CN_TRY(plan_list_append(lower->arena, &vars, sym));
    }
    plan_ref node = 0;
    CN_TRY(sparql_node(lower, PLAN_OP_JOIN, left->a, &join, sizeof join, &node));
    CN_TRY(plan_node_child_add(lower->arena, node, right->a));
    CN_TRY(sparql_node_flags(lower, node, 0, join_kind));
    CN_TRY(sparql_node(lower, PLAN_OP_PROJECT, node, &merge, sizeof merge, &left->a));
    uint64_t n = 0;
    CN_TRY(sparql_list_count(lower, vars, &n));
    left->b = vars;
    left->n = (uint32_t)n;
    left->flags &= (uint8_t)~ITEM_UNIT;
    return CN_OK;
}

static cn_status and_into(struct sparql_lower *lower, plan_ref *conj, plan_ref expr)
{
    if (*conj == 0) {
        *conj = expr;
        return CN_OK;
    }
    plan_ref both = 0;
    CN_TRY(sparql_expr(lower, PLAN_EXPR_AND, 0, 0, 0, &both));
    CN_TRY(sparql_expr_child(lower, both, *conj));
    CN_TRY(sparql_expr_child(lower, both, expr));
    *conj = both;
    return CN_OK;
}

cn_status sparql_filter(struct sparql_lower *lower, struct sparql_item *pattern, plan_ref expr)
{
    struct plan_filter filter = {0};
    CN_TRY(sparql_place(lower, pattern, expr, &filter.predicate));
    return sparql_node(lower, PLAN_OP_FILTER, pattern->a, &filter, sizeof filter, &pattern->a);
}

cn_status sparql_finish_group(struct sparql_lower *lower, struct sparql_item *pattern)
{
    if (pattern->c == 0) return CN_OK;
    plan_ref filters = pattern->c;
    pattern->c = 0;
    pattern->flags &= (uint8_t)~ITEM_UNIT;
    return sparql_filter(lower, pattern, filters);
}

cn_status sparql_extend(struct sparql_lower *lower, struct sparql_item *pattern, plan_ref sym, plan_ref expr)
{
    struct plan_project project = {.keep_input = 1};
    plan_ref placed = 0;
    CN_TRY(sparql_place(lower, pattern, expr, &placed));
    CN_TRY(plan_list_append(lower->arena, &project.items, placed));
    CN_TRY(sparql_node(lower, PLAN_OP_PROJECT, pattern->a, &project, sizeof project, &pattern->a));
    CN_TRY(plan_list_append(lower->arena, &pattern->b, sym == 0 ? 0 : sym | SPARQL_MAYBE));
    pattern->n++;
    pattern->flags &= (uint8_t)~ITEM_UNIT;
    return CN_OK;
}

static cn_status unbound_expr(struct sparql_lower *lower, plan_ref *out)
{
    val_ref value = {.tag = FMT_TAG_UNBOUND};
    return sparql_const(lower, &value, out);
}

cn_status sparql_bnode_columns(struct sparql_lower *lower, struct sparql_item *pattern, plan_ref keys)
{
    struct plan_project project = {.keep_input = 1};
    uint64_t count = 0;
    CN_TRY(sparql_list_count(lower, keys, &count));
    for (uint64_t i = 0; i < count; i++) {
        plan_ref key = 0, call = 0;
        uint32_t col = SPARQL_COLS_NONE;
        CN_TRY(sparql_list_get(lower, keys, i, &key));
        CN_TRY(sparql_column(lower, pattern->b, key, &col));
        if (col != SPARQL_COLS_NONE) continue;
        CN_TRY(sparql_call(lower, pattern->offset, "BNODE", 5, 0, &call));
        CN_TRY(plan_list_append(lower->arena, &project.items, call));
        CN_TRY(plan_list_append(lower->arena, &pattern->b, key));
        pattern->n++;
        pattern->flags &= (uint8_t)~ITEM_UNIT;
    }
    if (project.items == 0) return CN_OK;
    return sparql_node(lower, PLAN_OP_PROJECT, pattern->a, &project, sizeof project, &pattern->a);
}

cn_status sparql_project(struct sparql_lower *lower, struct sparql_item *pattern, plan_ref syms)
{
    struct plan_project project = {0};
    plan_ref vars = 0;
    uint64_t count = 0;
    CN_TRY(sparql_list_count(lower, syms, &count));
    for (uint64_t i = 0; i < count; i++) {
        plan_ref sym = 0, item = 0;
        uint32_t found = SPARQL_COLS_NONE;
        CN_TRY(sparql_list_get(lower, syms, i, &sym));
        sym &= ~SPARQL_MAYBE;
        CN_TRY(sparql_column(lower, pattern->b, sym, &found));
        if (found == SPARQL_COLS_NONE) {
            CN_TRY(unbound_expr(lower, &item));
            sym |= SPARQL_MAYBE;
        } else {
            plan_ref had = 0;
            CN_TRY(column_sym(lower, pattern, found, &had));
            sym |= had & SPARQL_MAYBE;
            CN_TRY(col_expr(lower, found, &item));
        }
        CN_TRY(plan_list_append(lower->arena, &project.items, item));
        CN_TRY(plan_list_append(lower->arena, &vars, sym));
    }
    CN_TRY(sparql_node(lower, PLAN_OP_PROJECT, pattern->a, &project, sizeof project, &pattern->a));
    pattern->b = vars;
    pattern->n = (uint32_t)count;
    pattern->flags &= (uint8_t)~ITEM_UNIT;
    return CN_OK;
}

/* The Union of n patterns of the item stack from base: one column for each variable of any branch, padded with
 * unbound. */
cn_status sparql_union(struct sparql_lower *lower, uint64_t base, uint64_t n, struct sparql_item *out)
{
    plan_ref vars = 0;
    uint64_t width = 0;
    for (uint64_t idx = 0; idx < n; idx++) {
        struct sparql_item branch;
        CN_TRY(sparql_item_get(lower, base + idx, &branch));
        for (uint32_t i = 0; i < branch.n; i++) {
            plan_ref sym = 0;
            uint32_t found = SPARQL_COLS_NONE;
            CN_TRY(column_sym(lower, &branch, i, &sym));
            if ((sym & ~SPARQL_MAYBE) == 0) continue;
            CN_TRY(sparql_column(lower, vars, sym & ~SPARQL_MAYBE, &found));
            if (found == SPARQL_COLS_NONE) {
                CN_TRY(plan_list_append(lower->arena, &vars, sym & ~SPARQL_MAYBE));
                width++;
            }
        }
    }
    struct plan_set_op set = {0};
    plan_ref node = 0, flagged = 0;
    CN_TRY(plan_node_new(lower->arena, PLAN_OP_UNION, &node));
    for (uint64_t col = 0; col < width; col++) {
        plan_ref sym = 0;
        bool maybe = false;
        CN_TRY(sparql_list_get(lower, vars, col, &sym));
        for (uint64_t idx = 0; idx < n; idx++) {
            struct sparql_item branch;
            uint32_t found = SPARQL_COLS_NONE;
            plan_ref had = 0;
            CN_TRY(sparql_item_get(lower, base + idx, &branch));
            CN_TRY(sparql_column(lower, branch.b, sym, &found));
            if (found != SPARQL_COLS_NONE) CN_TRY(column_sym(lower, &branch, found, &had));
            maybe = maybe || found == SPARQL_COLS_NONE || (had & SPARQL_MAYBE);
        }
        CN_TRY(plan_list_append(lower->arena, &flagged, sym | (maybe ? SPARQL_MAYBE : 0)));
    }
    for (uint64_t idx = 0; idx < n; idx++) {
        struct sparql_item branch;
        plan_ref map = 0;
        CN_TRY(sparql_item_get(lower, base + idx, &branch));
        CN_TRY(sparql_finish_group(lower, &branch));
        for (uint64_t col = 0; col < width; col++) {
            plan_ref sym = 0;
            uint32_t found = SPARQL_COLS_NONE;
            CN_TRY(sparql_list_get(lower, vars, col, &sym));
            CN_TRY(sparql_column(lower, branch.b, sym, &found));
            CN_TRY(plan_list_append(lower->arena, &map, found == SPARQL_COLS_NONE ? PLAN_COL_NONE : found));
        }
        CN_TRY(plan_list_append(lower->arena, &set.columns, map));
        CN_TRY(plan_node_child_add(lower->arena, node, branch.a));
    }
    plan_ref params = 0;
    CN_TRY(sparql_rec_new(lower, &set, sizeof set, &params));
    struct plan_node *pinned = nullptr;
    CN_TRY(plan_node_pin(lower->arena, node, &pinned));
    pinned->params = params;
    plan_node_unpin(lower->arena, node);
    *out = (struct sparql_item){.what = ITEM_PATTERN, .a = node, .b = flagged, .n = (uint32_t)width};
    return CN_OK;
}

/* MINUS: the left rows for which no compatible right row shares a bound variable. */
static cn_status minus(struct sparql_lower *lower, struct sparql_item *left, struct sparql_item *right)
{
    CN_TRY(sparql_finish_group(lower, right));
    struct plan_set_op set = {0};
    plan_ref left_map = 0, right_map = 0;
    uint32_t graph_col = SPARQL_COLS_NONE;
    for (uint32_t i = 0; i < left->n; i++) {
        plan_ref sym_ref = 0;
        struct sparql_sym sym;
        uint32_t j = SPARQL_COLS_NONE;
        CN_TRY(column_sym(lower, left, i, &sym_ref));
        sym_ref &= ~SPARQL_MAYBE;
        CN_TRY(sparql_column(lower, right->b, sym_ref, &j));
        CN_TRY(plan_list_append(lower->arena, &left_map, i));
        CN_TRY(plan_list_append(lower->arena, &right_map, j == SPARQL_COLS_NONE ? PLAN_COL_NONE : j));
        if (j == SPARQL_COLS_NONE) continue;
        CN_TRY(sparql_rec_read(lower, sym_ref, &sym, sizeof sym));
        // The only hidden symbol that both sides can have is the graph of GRAPH ?g.
        if (sym.space == SPARQL_SYM_VAR)
            CN_TRY(plan_list_append(lower->arena, &set.keys, i));
        else
            graph_col = i;
    }
    if (set.keys != 0 && graph_col != SPARQL_COLS_NONE) {
        CN_TRY(plan_list_append(lower->arena, &set.keys, graph_col));
        set.graph_key = 1;
    }
    CN_TRY(plan_list_append(lower->arena, &set.columns, left_map));
    CN_TRY(plan_list_append(lower->arena, &set.columns, right_map));
    plan_ref node = 0;
    CN_TRY(sparql_node(lower, PLAN_OP_MINUS, left->a, &set, sizeof set, &node));
    CN_TRY(plan_node_child_add(lower->arena, node, right->a));
    left->a = node;
    left->flags &= (uint8_t)~ITEM_UNIT;
    return CN_OK;
}

/* The graph that a pattern reads: (quad graph expression, dataset list, symbol of the graph column). */
struct graph_ctx {
    plan_ref g, dataset, sym;
};

static cn_status graph_of(struct sparql_lower *lower, plan_ref graph, struct graph_ctx *out)
{
    *out = (struct graph_ctx){.dataset = lower->from};
    if (graph == 0) {
        // USING replaces WITH for the WHERE pattern (Update 3.1.3).
        if (lower->with != 0 && lower->from == 0 && lower->from_named == 0)
            return sparql_term_expr(lower, lower->with, false, &out->g);
        return CN_OK;
    }
    struct sparql_term term;
    CN_TRY(sparql_rec_read(lower, graph, &term, sizeof term));
    out->dataset = lower->from_named;
    if (term.kind == TERM_IRI) return sparql_expr_copy(lower, term.expr, &out->g);
    out->sym = term.sym;
    return sparql_expr(lower, PLAN_EXPR_WILDCARD, 0, 0, 0, &out->g);
}

/* The quad position of a term: a constant, or 0 when the term's symbol names the column. */
static cn_status position(struct sparql_lower *lower, plan_ref term_ref, plan_ref *expr, plan_ref *sym)
{
    struct sparql_term term;
    CN_TRY(sparql_rec_read(lower, term_ref, &term, sizeof term));
    *expr = *sym = 0;
    if (term.kind == TERM_VAR || term.kind == TERM_LABEL) {
        *sym = term.sym;
        return CN_OK;
    }
    return sparql_term_expr(lower, term_ref, false, expr);
}

/* Keeps the rows whose columns a and b hold the same term, and hides b. */
static cn_status same_term(struct sparql_lower *lower, struct sparql_item *pattern, uint32_t col_a, uint32_t col_b,
                           plan_ref b_expr)
{
    plan_ref left = 0, right = b_expr, args = 0;
    struct plan_filter filter = {0};
    CN_TRY(col_expr(lower, col_a, &left));
    if (right == 0) CN_TRY(col_expr(lower, col_b, &right));
    CN_TRY(two_args(lower, left, right, &args));
    CN_TRY(sparql_call(lower, pattern->offset, "SAMETERM", 8, args, &filter.predicate));
    CN_TRY(sparql_node(lower, PLAN_OP_FILTER, pattern->a, &filter, sizeof filter, &pattern->a));
    if (col_b == SPARQL_COLS_NONE) return CN_OK;
    // Rebuild the symbols with column b hidden.
    plan_ref vars = 0;
    for (uint32_t i = 0; i < pattern->n; i++) {
        plan_ref sym = 0;
        CN_TRY(column_sym(lower, pattern, i, &sym));
        CN_TRY(plan_list_append(lower->arena, &vars, i == col_b ? 0 : sym));
    }
    pattern->b = vars;
    return CN_OK;
}

/* Hides the later columns of a symbol that an earlier column already names, and keeps the rows where they hold the same
 * term. */
static cn_status dedupe(struct sparql_lower *lower, struct sparql_item *pattern)
{
    for (uint32_t i = 1; i < pattern->n; i++)
        for (uint32_t j = 0; j < i; j++) {
            plan_ref sym_a = 0, sym_b = 0;
            CN_TRY(column_sym(lower, pattern, j, &sym_a));
            CN_TRY(column_sym(lower, pattern, i, &sym_b));
            if (sym_b != 0 && sym_a == sym_b) CN_TRY(same_term(lower, pattern, j, i, 0));
        }
    return CN_OK;
}

/* One quad pattern: a Scan whose four columns are s, p, o and the graph. */
cn_status sparql_scan(struct sparql_lower *lower, plan_ref subject, plan_ref predicate, plan_ref object, plan_ref graph,
                      uint64_t pos, struct sparql_item *out)
{
    struct plan_quad quad = {0};
    struct graph_ctx ctx;
    plan_ref syms[4] = {0};
    if (subject != 0) {
        CN_TRY(position(lower, subject, &quad.s, &syms[0]));
        CN_TRY(position(lower, predicate, &quad.p, &syms[1]));
        CN_TRY(position(lower, object, &quad.o, &syms[2]));
    }
    CN_TRY(graph_of(lower, graph, &ctx));
    quad.g = ctx.g;
    syms[3] = ctx.sym;
    struct plan_scan record = {
        .element = PLAN_ELEMENT_QUAD, .graph = lower->graph, .dataset = ctx.dataset, .graph_names = subject == 0};
    CN_TRY(sparql_rec_new(lower, &quad, sizeof quad, &record.quad));
    *out = (struct sparql_item){.what = ITEM_PATTERN, .offset = pos, .n = 4};
    CN_TRY(sparql_node(lower, PLAN_OP_SCAN, 0, &record, sizeof record, &out->a));
    CN_TRY(plan_effect_add(lower->arena, out->a, false, PLAN_EFFECT_GRAPH, PLAN_ID_ANY));
    for (uint32_t i = 0; i < 4; i++) CN_TRY(plan_list_append(lower->arena, &out->b, syms[i]));
    return dedupe(lower, out);
}

/* Path records. */
static cn_status path_new(struct sparql_lower *lower, uint8_t oper, plan_ref child, plan_ref list, plan_ref *out)
{
    struct sparql_path path = {.op = oper, .a = child, .list = list};
    return sparql_rec_new(lower, &path, sizeof path, out);
}

/* One position of the automaton: the predicates it takes and its direction. */
struct position {
    plan_ref types;
    uint8_t direction;
    uint8_t pad[7];
};

/* What a subpath adds to the automaton: whether it matches the empty path, its first and last positions, and the
 * positions and follow pairs it created, in [pos_lo, pos_hi) and [fol_lo, fol_hi). */
struct glushkov {
    uint8_t nullable;
    uint8_t pad[7];
    plan_ref first, last;
    uint64_t pos_lo, pos_hi, fol_lo, fol_hi;
};

struct automaton {
    struct pc_array positions; /* 1-based state numbers: index i is state i + 1 */
    struct pc_array follows;   /* pairs of states */
    uint64_t n_positions, n_follows;
};

static cn_status list_union(struct sparql_lower *lower, plan_ref first, plan_ref second, plan_ref *out)
{
    *out = 0;
    plan_ref lists[2] = {first, second};
    for (uint32_t idx = 0; idx < 2; idx++) {
        uint64_t count = 0;
        CN_TRY(sparql_list_count(lower, lists[idx], &count));
        for (uint64_t i = 0; i < count; i++) {
            plan_ref value = 0;
            CN_TRY(sparql_list_get(lower, lists[idx], i, &value));
            CN_TRY(plan_list_append(lower->arena, out, value));
        }
    }
    return CN_OK;
}

/* Adds every pair (x, y) with x in from and y in to. */
static cn_status follow_all(struct sparql_lower *lower, struct automaton *autom, plan_ref from, plan_ref target)
{
    uint64_t n_from = 0, n_to = 0;
    CN_TRY(sparql_list_count(lower, from, &n_from));
    CN_TRY(sparql_list_count(lower, target, &n_to));
    for (uint64_t i = 0; i < n_from; i++)
        for (uint64_t j = 0; j < n_to; j++) {
            uint64_t pair[2];
            CN_TRY(sparql_list_get(lower, from, i, &pair[0]));
            CN_TRY(sparql_list_get(lower, target, j, &pair[1]));
            CN_TRY(pc_array_set(&autom->follows, autom->n_follows++, pair));
        }
    return CN_OK;
}

/* The types of the negated set for one direction: NOT over the list of its member IRIs. *any says whether it has
 * members. */
static cn_status neg_types(struct sparql_lower *lower, plan_ref list, bool inverse, plan_ref *out, bool *any)
{
    plan_ref iris = 0;
    uint64_t count = 0;
    *any = false;
    CN_TRY(sparql_list_count(lower, list, &count));
    CN_TRY(sparql_expr(lower, PLAN_EXPR_LIST, 0, 0, 0, &iris));
    for (uint64_t i = 0; i < count; i++) {
        plan_ref member = 0, expr = 0;
        struct sparql_path path;
        CN_TRY(sparql_list_get(lower, list, i, &member));
        CN_TRY(sparql_rec_read(lower, member, &path, sizeof path));
        if ((path.op == PATH_INV) != inverse) continue;
        *any = true;
        if (path.op == PATH_INV) CN_TRY(sparql_rec_read(lower, path.a, &path, sizeof path));
        CN_TRY(sparql_term_expr(lower, path.a, false, &expr));
        CN_TRY(sparql_expr_child(lower, iris, expr));
    }
    CN_TRY(sparql_expr(lower, PLAN_EXPR_NOT, 0, 0, 0, out));
    return sparql_expr_child(lower, *out, iris);
}

static cn_status position_new(struct sparql_lower *lower, struct automaton *autom, plan_ref types, uint8_t direction,
                              plan_ref *first)
{
    struct position spot = {.types = types, .direction = direction};
    CN_TRY(pc_array_set(&autom->positions, autom->n_positions++, &spot));
    return plan_list_append(lower->arena, first, autom->n_positions);
}

/* A leaf: a predicate, or a negated set (up to two positions, forward and inverse). */
static cn_status glushkov_leaf(struct sparql_lower *lower, struct automaton *autom, const struct sparql_path *path,
                               struct glushkov *glu)
{
    *glu = (struct glushkov){.pos_lo = autom->n_positions, .fol_lo = autom->n_follows};
    if (path->op == PATH_TERM) {
        plan_ref types = 0;
        CN_TRY(sparql_term_expr(lower, path->a, false, &types));
        CN_TRY(position_new(lower, autom, types, PLAN_DIR_OUT, &glu->first));
    } else {
        plan_ref forward = 0, inverse = 0;
        bool has_forward = false, has_inverse = false;
        CN_TRY(neg_types(lower, path->list, false, &forward, &has_forward));
        CN_TRY(neg_types(lower, path->list, true, &inverse, &has_inverse));
        if (has_forward || !has_inverse) CN_TRY(position_new(lower, autom, forward, PLAN_DIR_OUT, &glu->first));
        if (has_inverse) CN_TRY(position_new(lower, autom, inverse, PLAN_DIR_IN, &glu->first));
    }
    glu->last = glu->first;
    glu->pos_hi = autom->n_positions;
    glu->fol_hi = autom->n_follows;
    return CN_OK;
}

/* ^p: directions are flipped, follow pairs are reversed, and first and last are swapped. */
static cn_status glushkov_invert(struct automaton *autom, struct glushkov *glu)
{
    for (uint64_t i = glu->pos_lo; i < glu->pos_hi; i++) {
        struct position spot;
        CN_TRY(pc_array_get(&autom->positions, i, &spot));
        spot.direction = spot.direction == PLAN_DIR_OUT ? PLAN_DIR_IN : PLAN_DIR_OUT;
        CN_TRY(pc_array_set(&autom->positions, i, &spot));
    }
    for (uint64_t i = glu->fol_lo; i < glu->fol_hi; i++) {
        uint64_t pair[2], swapped[2];
        CN_TRY(pc_array_get(&autom->follows, i, pair));
        swapped[0] = pair[1];
        swapped[1] = pair[0];
        CN_TRY(pc_array_set(&autom->follows, i, swapped));
    }
    plan_ref first = glu->first;
    glu->first = glu->last;
    glu->last = first;
    return CN_OK;
}

/* a then b, where a comes earlier in the post-order. */
static cn_status glushkov_seq(struct sparql_lower *lower, struct automaton *autom, struct glushkov *lhs,
                              const struct glushkov *rhs)
{
    CN_TRY(follow_all(lower, autom, lhs->last, rhs->first));
    plan_ref first = lhs->first, last = rhs->last;
    if (lhs->nullable) CN_TRY(list_union(lower, lhs->first, rhs->first, &first));
    if (rhs->nullable) CN_TRY(list_union(lower, rhs->last, lhs->last, &last));
    lhs->first = first;
    lhs->last = last;
    lhs->nullable = lhs->nullable && rhs->nullable;
    lhs->pos_hi = rhs->pos_hi;
    lhs->fol_hi = autom->n_follows;
    return CN_OK;
}

static cn_status glushkov_alt(struct sparql_lower *lower, const struct automaton *autom, struct glushkov *lhs,
                              const struct glushkov *rhs)
{
    CN_TRY(list_union(lower, lhs->first, rhs->first, &lhs->first));
    CN_TRY(list_union(lower, lhs->last, rhs->last, &lhs->last));
    lhs->nullable = lhs->nullable || rhs->nullable;
    lhs->pos_hi = rhs->pos_hi;
    lhs->fol_hi = autom->n_follows;
    return CN_OK;
}

/* The position automaton of a path, built by a post-order walk with an explicit stack. A frame is visited before its
 * children (stage 0) and then combines their results (stage 1). */
struct glu_frame {
    plan_ref path;
    uint64_t stage, children;
};

static cn_status glushkov_build(struct sparql_lower *lower, struct automaton *autom, plan_ref root,
                                struct glushkov *out)
{
    struct pc_stack frames, results;
    CN_TRY(pc_stack_open(&frames, lower->parse->ctx, sizeof(struct glu_frame)));
    cn_status status = pc_stack_open(&results, lower->parse->ctx, sizeof(struct glushkov));
    if (status != CN_OK) {
        pc_stack_close(&frames);
        return status;
    }
    struct glu_frame frame = {.path = root};
    status = pc_stack_push(&frames, &frame);
    while (status == CN_OK && pc_stack_pop(&frames, &frame) == CN_OK) {
        struct sparql_path path;
        status = sparql_rec_read(lower, frame.path, &path, sizeof path);
        if (status != CN_OK) break;
        struct glushkov glu;
        if (path.op == PATH_TERM || path.op == PATH_NEG) {
            status = glushkov_leaf(lower, autom, &path, &glu);
            if (status == CN_OK) status = pc_stack_push(&results, &glu);
            continue;
        }
        if (frame.stage == 0) {
            frame.stage = 1;
            uint64_t n = 1;
            if (path.op == PATH_SEQ || path.op == PATH_ALT) status = sparql_list_count(lower, path.list, &n);
            frame.children = n;
            if (status == CN_OK) status = pc_stack_push(&frames, &frame);
            for (uint64_t i = n; i > 0 && status == CN_OK; i--) {
                struct glu_frame child = {0};
                if (path.op == PATH_SEQ || path.op == PATH_ALT)
                    status = sparql_list_get(lower, path.list, i - 1, &child.path);
                else
                    child.path = path.a;
                if (status == CN_OK) status = pc_stack_push(&frames, &child);
            }
            continue;
        }
        // The results of the children are on the stack with the last child on top, so they are folded from the right.
        status = pc_stack_pop(&results, &glu);
        for (uint64_t i = 1; i < frame.children && status == CN_OK; i++) {
            struct glushkov before;
            status = pc_stack_pop(&results, &before);
            if (status == CN_OK)
                status = path.op == PATH_SEQ ? glushkov_seq(lower, autom, &before, &glu)
                                             : glushkov_alt(lower, autom, &before, &glu);
            glu = before;
        }
        if (status == CN_OK && path.op == PATH_INV) status = glushkov_invert(autom, &glu);
        if (status == CN_OK && path.op == PATH_MOD) {
            if (path.mod != '?') status = follow_all(lower, autom, glu.last, glu.first);
            if (path.mod != '+') glu.nullable = 1;
            glu.fol_hi = autom->n_follows;
        }
        if (status == CN_OK) status = pc_stack_push(&results, &glu);
    }
    if (status == CN_OK) status = pc_stack_pop(&results, out);
    pc_stack_close(&frames);
    pc_stack_close(&results);
    return status;
}

static cn_status transition(struct sparql_lower *lower, struct automaton *autom, uint64_t from, uint64_t target,
                            plan_ref *list)
{
    struct position spot;
    CN_TRY(pc_array_get(&autom->positions, target - 1, &spot));
    plan_ref types = 0;
    CN_TRY(sparql_expr_copy(lower, spot.types, &types));
    struct plan_path_transition step = {
        .from_state = (uint32_t)from, .to_state = (uint32_t)target, .direction = spot.direction, .types = types};
    plan_ref ref = 0;
    CN_TRY(sparql_rec_new(lower, &step, sizeof step, &ref));
    return plan_list_append(lower->arena, list, ref);
}

/* Every node of graph (0: the active graph), whether subject or object, once each. by_graph adds the graph column after
 * the node, for GRAPH ?g. */
static cn_status graph_nodes(struct sparql_lower *lower, plan_ref graph, bool by_graph, uint64_t pos,
                             struct sparql_item *out)
{
    static const uint32_t node_cols[2] = {0, 2};
    struct plan_set_op set = {0};
    struct sparql_item scans[2];
    for (uint32_t i = 0; i < 2; i++) {
        plan_ref subject = 0, predicate = 0, object = 0, columns = 0;
        CN_TRY(sparql_hidden_term(lower, &subject));
        CN_TRY(sparql_hidden_term(lower, &predicate));
        CN_TRY(sparql_hidden_term(lower, &object));
        CN_TRY(sparql_scan(lower, subject, predicate, object, graph, pos, &scans[i]));
        CN_TRY(plan_list_append(lower->arena, &columns, node_cols[i]));
        if (by_graph) CN_TRY(plan_list_append(lower->arena, &columns, 3));
        CN_TRY(plan_list_append(lower->arena, &set.columns, columns));
    }
    *out = (struct sparql_item){.what = ITEM_PATTERN, .offset = pos, .n = by_graph ? 2 : 1};
    CN_TRY(sparql_node(lower, PLAN_OP_UNION, scans[0].a, &set, sizeof set, &out->a));
    CN_TRY(plan_node_child_add(lower->arena, out->a, scans[1].a));
    CN_TRY(sparql_node_flags(lower, out->a, PLAN_NODE_DISTINCT, 0));
    CN_TRY(plan_list_append(lower->arena, &out->b, 0));
    if (!by_graph) return CN_OK;
    plan_ref g_sym = 0;
    CN_TRY(column_sym(lower, &scans[0], 3, &g_sym));
    return plan_list_append(lower->arena, &out->b, g_sym);
}

/* (subject, g) for each graph g of graph. A constant subject reaches itself in every graph, even where it is not a
 * node. */
static cn_status subject_graphs(struct sparql_lower *lower, plan_ref graph, plan_ref s_expr, uint64_t pos,
                                struct sparql_item *out)
{
    plan_ref g_col = 0, g_sym = 0;
    CN_TRY(sparql_scan(lower, 0, 0, 0, graph, pos, out));
    CN_TRY(column_sym(lower, out, 3, &g_sym));
    struct plan_project pair = {0};
    struct plan_distinct distinct = {0};
    if (s_expr != 0) CN_TRY(plan_list_append(lower->arena, &pair.items, s_expr));
    CN_TRY(col_expr(lower, 3, &g_col));
    CN_TRY(plan_list_append(lower->arena, &pair.items, g_col));
    CN_TRY(sparql_node(lower, PLAN_OP_PROJECT, out->a, &pair, sizeof pair, &out->a));
    CN_TRY(sparql_node(lower, PLAN_OP_DISTINCT, out->a, &distinct, sizeof distinct, &out->a));
    out->b = 0;
    out->n = s_expr != 0 ? 2 : 1;
    if (s_expr != 0) CN_TRY(plan_list_append(lower->arena, &out->b, 0));
    return plan_list_append(lower->arena, &out->b, g_sym);
}

/* The hidden symbol of the graph that a group in GRAPH ?g reads, 0 for any other group. */
static cn_status graph_sym(struct sparql_lower *lower, plan_ref *sym)
{
    struct sparql_term term;
    *sym = 0;
    if (lower->cur.graph == 0) return CN_OK;
    CN_TRY(sparql_rec_read(lower, lower->cur.graph, &term, sizeof term));
    if (term.kind != TERM_IRI) *sym = term.sym;
    return CN_OK;
}

/* GRAPH ?g evaluates its group once per graph (18.6): the rows of a pattern that did not read a graph are in each. */
static cn_status graph_bind(struct sparql_lower *lower, struct sparql_item *pattern)
{
    plan_ref sym = 0;
    uint32_t col = SPARQL_COLS_NONE;
    CN_TRY(graph_sym(lower, &sym));
    if (sym == 0) return CN_OK;
    CN_TRY(sparql_column(lower, pattern->b, sym, &col));
    if (col != SPARQL_COLS_NONE) return CN_OK;
    struct sparql_item graphs;
    CN_TRY(subject_graphs(lower, lower->cur.graph, 0, pattern->offset, &graphs));
    return sparql_join(lower, pattern, &graphs, PLAN_JOIN_INNER, 0);
}

cn_status sparql_graph_enter(struct sparql_lower *lower, struct sparql_item *pattern)
{
    plan_ref sym = 0;
    CN_TRY(graph_sym(lower, &sym));
    if (sym == 0) return CN_OK;
    struct sparql_item row = {.what = ITEM_PATTERN, .offset = pattern->offset, .n = 1};
    CN_TRY(sparql_node(lower, PLAN_OP_ARGUMENT, 0, nullptr, 0, &row.a));
    CN_TRY(plan_list_append(lower->arena, &row.b, sym));
    CN_TRY(sparql_join(lower, &row, pattern, PLAN_JOIN_INNER, 0));
    *pattern = row;
    return CN_OK;
}

cn_status sparql_graph_again(struct sparql_lower *lower, struct sparql_item *pattern)
{
    plan_ref sym = 0, node = 0, row = 0;
    CN_TRY(graph_sym(lower, &sym));
    if (sym == 0) return CN_OK;
    const struct plan_join join = {0};
    CN_TRY(sparql_node(lower, PLAN_OP_ARGUMENT, 0, nullptr, 0, &row));
    CN_TRY(sparql_node(lower, PLAN_OP_JOIN, pattern->a, &join, sizeof join, &node));
    CN_TRY(plan_node_child_add(lower->arena, node, row));
    CN_TRY(sparql_node_flags(lower, node, 0, PLAN_JOIN_INNER));
    CN_TRY(plan_list_append(lower->arena, &pattern->b, sym));
    pattern->a = node;
    pattern->n++;
    return CN_OK;
}

cn_status sparql_graph_leave(struct sparql_lower *lower, struct sparql_item *pattern)
{
    plan_ref sym = 0, node = 0, vars = 0;
    CN_TRY(graph_sym(lower, &sym));
    if (sym == 0) return CN_OK;
    struct sparql_item graphs;
    struct plan_apply apply = {.mark_col = PLAN_COL_NONE};
    CN_TRY(subject_graphs(lower, lower->cur.graph, 0, pattern->offset, &graphs));
    CN_TRY(plan_list_append(lower->arena, &apply.arguments, 0));
    CN_TRY(sparql_node(lower, PLAN_OP_APPLY, graphs.a, &apply, sizeof apply, &node));
    CN_TRY(plan_node_child_add(lower->arena, node, pattern->a));
    CN_TRY(sparql_node_flags(lower, node, 0, PLAN_JOIN_INNER));
    CN_TRY(list_union(lower, graphs.b, pattern->b, &vars));
    pattern->a = node;
    pattern->b = vars;
    pattern->n++;
    return CN_OK;
}

/* The start rows of a closure and the graph that its walk keeps to: the subject's constant, else every node of the
 * graph. Under GRAPH ?g, or a graph that FROM NAMED limits, each row also holds its graph in column 1, and the walk
 * stays in it. A constant subject is paired with every graph, because it reaches itself in each. */
static cn_status closure_start(struct sparql_lower *lower, plan_ref graph, plan_ref s_expr, uint64_t pos,
                               struct plan_path_search *search, struct sparql_item *out)
{
    struct graph_ctx ctx;
    CN_TRY(graph_of(lower, graph, &ctx));
    bool by_graph = ctx.sym != 0 || (graph != 0 && ctx.dataset != 0);
    if (s_expr == 0) {
        CN_TRY(graph_nodes(lower, graph, by_graph, pos, out));
    } else if (by_graph) {
        CN_TRY(subject_graphs(lower, graph, s_expr, pos, out));
    } else {
        struct plan_values values = {.n_rows = 1, .n_cols = 1};
        plan_ref row = 0;
        CN_TRY(plan_list_append(lower->arena, &row, s_expr));
        CN_TRY(plan_list_append(lower->arena, &values.rows, row));
        *out = (struct sparql_item){.what = ITEM_PATTERN, .n = 1, .offset = pos};
        CN_TRY(sparql_node(lower, PLAN_OP_VALUES, 0, &values, sizeof values, &out->a));
        CN_TRY(plan_list_append(lower->arena, &out->b, 0));
    }
    if (by_graph) {
        search->to_col = 2;
        return col_expr(lower, 1, &search->graph_expr);
    }
    search->graph_expr = ctx.g;
    search->dataset = ctx.g == 0 ? ctx.dataset : 0;
    return CN_OK;
}

/* s path o for a path with '*', '+' or '?': the pairs that the automaton reaches, as a set. */
static cn_status path_search(struct sparql_lower *lower, plan_ref path, plan_ref subject, plan_ref object,
                             plan_ref graph, uint64_t pos, struct sparql_item *out)
{
    // With a variable subject and a constant object, the walk goes back from the object, which reaches itself in zero
    // steps even when no triple holds it (18.4 ZeroLengthPath).
    struct sparql_term ends[2];
    CN_TRY(sparql_rec_read(lower, subject, &ends[0], sizeof ends[0]));
    CN_TRY(sparql_rec_read(lower, object, &ends[1], sizeof ends[1]));
    bool var_subject = ends[0].kind == TERM_VAR || ends[0].kind == TERM_LABEL;
    if (var_subject && ends[1].kind != TERM_VAR && ends[1].kind != TERM_LABEL) {
        plan_ref inverse = 0;
        CN_TRY(path_new(lower, PATH_INV, path, 0, &inverse));
        return path_search(lower, inverse, object, subject, graph, pos, out);
    }
    struct automaton autom = {0};
    CN_TRY(pc_array_open(&autom.positions, lower->parse->ctx, sizeof(struct position), 0));
    cn_status status = pc_array_open(&autom.follows, lower->parse->ctx, 2 * sizeof(uint64_t), 0);
    bool follows_open = status == CN_OK;
    struct glushkov glu = {0};
    struct plan_path_search search = {.from_col = 0,
                                      .to_col = 1,
                                      .path_col = PLAN_COL_NONE,
                                      .mode = PLAN_PATH_WALK,
                                      .selector = PLAN_SELECT_REACHABLE,
                                      .graph = lower->graph};
    if (status == CN_OK) status = glushkov_build(lower, &autom, path, &glu);
    uint64_t count = 0;
    if (status == CN_OK) status = sparql_list_count(lower, glu.first, &count);
    for (uint64_t i = 0; i < count && status == CN_OK; i++) {
        uint64_t target = 0;
        status = sparql_list_get(lower, glu.first, i, &target);
        if (status == CN_OK) status = transition(lower, &autom, 0, target, &search.transitions);
    }
    for (uint64_t i = 0; i < autom.n_follows && status == CN_OK; i++) {
        uint64_t pair[2];
        status = pc_array_get(&autom.follows, i, pair);
        if (status == CN_OK) status = transition(lower, &autom, pair[0], pair[1], &search.transitions);
    }
    if (status == CN_OK) status = list_union(lower, glu.last, 0, &search.accepting);
    if (status == CN_OK && glu.nullable) status = plan_list_append(lower->arena, &search.accepting, 0);
    pc_array_close(&autom.positions);
    if (follows_open) pc_array_close(&autom.follows);
    CN_TRY(status);
    plan_ref s_expr = 0, s_sym = 0, o_expr = 0, o_sym = 0, g_sym = 0;
    CN_TRY(position(lower, subject, &s_expr, &s_sym));
    CN_TRY(position(lower, object, &o_expr, &o_sym));
    CN_TRY(closure_start(lower, graph, s_expr, pos, &search, out));
    if (search.to_col == 2) CN_TRY(column_sym(lower, out, 1, &g_sym));
    CN_TRY(sparql_node(lower, PLAN_OP_PATH_SEARCH, out->a, &search, sizeof search, &out->a));
    CN_TRY(plan_effect_add(lower->arena, out->a, false, PLAN_EFFECT_GRAPH, PLAN_ID_ANY));
    plan_ref vars = 0;
    CN_TRY(plan_list_append(lower->arena, &vars, s_sym));
    if (search.to_col == 2) CN_TRY(plan_list_append(lower->arena, &vars, g_sym));
    CN_TRY(plan_list_append(lower->arena, &vars, o_sym));
    out->b = vars;
    out->n = search.to_col + 1;
    if (o_expr != 0) CN_TRY(same_term(lower, out, search.to_col, SPARQL_COLS_NONE, o_expr));
    return dedupe(lower, out);
}

/* !(a|^b): the forward triples whose predicate is none of the forward members, and the reversed ones for the inverse
 * members. With no members at all, every forward triple. */
static cn_status negated_scan(struct sparql_lower *lower, const struct sparql_path *path, plan_ref subject,
                              plan_ref object, plan_ref graph, uint64_t pos, struct sparql_item *out)
{
    uint64_t base = lower->n_items, n = 0;
    plan_ref unused = 0;
    bool has_forward = false, has_inverse = false;
    CN_TRY(neg_types(lower, path->list, false, &unused, &has_forward));
    CN_TRY(neg_types(lower, path->list, true, &unused, &has_inverse));
    for (uint32_t inverse = 0; inverse < 2; inverse++) {
        plan_ref not_in = 0, predicate = 0;
        bool any = false;
        if (inverse ? !has_inverse : !has_forward && has_inverse) continue;
        CN_TRY(neg_types(lower, path->list, inverse != 0, &not_in, &any));
        struct sparql_item part;
        CN_TRY(sparql_hidden_term(lower, &predicate));
        CN_TRY(
            sparql_scan(lower, inverse ? object : subject, predicate, inverse ? subject : object, graph, pos, &part));
        // NOT (predicate IN members): rewrites the list of the NOT into an IN over column 1.
        struct plan_expr node;
        plan_ref list = 0, pred = 0, in_list = 0;
        CN_TRY(sparql_expr_read(lower, not_in, &node));
        CN_TRY(plan_list_get(lower->arena, node.children, 0, &list));
        CN_TRY(col_expr(lower, 1, &pred));
        CN_TRY(sparql_expr(lower, PLAN_EXPR_IN, 0, 0, 0, &in_list));
        CN_TRY(sparql_expr_child(lower, in_list, pred));
        CN_TRY(sparql_expr_child(lower, in_list, list));
        node.children = 0;
        node.child_count = 0;
        CN_TRY(sparql_expr_write(lower, not_in, &node));
        CN_TRY(sparql_expr_child(lower, not_in, in_list));
        struct plan_filter filter = {.predicate = not_in};
        CN_TRY(sparql_node(lower, PLAN_OP_FILTER, part.a, &filter, sizeof filter, &part.a));
        CN_TRY(sparql_item_push(lower, &part));
        n++;
    }
    if (n == 1)
        CN_TRY(sparql_item_get(lower, base, out));
    else
        CN_TRY(sparql_union(lower, base, n, out));
    lower->n_items = base;
    return CN_OK;
}

/* One step of the path expansion: path from s to o, whose result is pushed on the item stack. */
struct path_task {
    plan_ref path, s, o;
    uint64_t base; /* stage 1: the item stack height its children's results start at */
    uint8_t stage, op;
    uint8_t pad[6];
};

/* s path o, with an explicit stack. A sequence joins its steps through hidden joints, and an alternative is a union of
 * its branches (bags, as 18.2.2.4 says). Only repetitions use a search. */
static cn_status path_pattern(struct sparql_lower *lower, plan_ref root, plan_ref subject, plan_ref object,
                              plan_ref graph, uint64_t pos, struct sparql_item *out)
{
    struct pc_stack tasks;
    CN_TRY(pc_stack_open(&tasks, lower->parse->ctx, sizeof(struct path_task)));
    uint64_t base = lower->n_items;
    struct path_task task = {.path = root, .s = subject, .o = object};
    cn_status status = pc_stack_push(&tasks, &task);
    while (status == CN_OK && pc_stack_pop(&tasks, &task) == CN_OK) {
        struct sparql_path path;
        status = sparql_rec_read(lower, task.path, &path, sizeof path);
        if (status != CN_OK) break;
        struct sparql_item result;
        if (task.stage == 1) {
            uint64_t n = lower->n_items - task.base;
            if (task.op == PATH_ALT) {
                status = sparql_union(lower, task.base, n, &result);
            } else {
                status = sparql_item_get(lower, task.base, &result);
                for (uint64_t i = 1; i < n && status == CN_OK; i++) {
                    struct sparql_item next;
                    status = sparql_item_get(lower, task.base + i, &next);
                    if (status == CN_OK) status = sparql_join(lower, &result, &next, PLAN_JOIN_INNER, 0);
                }
            }
            lower->n_items = task.base;
            if (status == CN_OK) status = sparql_item_push(lower, &result);
            continue;
        }
        switch (path.op) {
        case PATH_TERM: status = sparql_scan(lower, task.s, path.a, task.o, graph, pos, &result); break;
        case PATH_MOD: status = path_search(lower, task.path, task.s, task.o, graph, pos, &result); break;
        case PATH_NEG: status = negated_scan(lower, &path, task.s, task.o, graph, pos, &result); break;
        case PATH_INV: {
            struct path_task swapped = {.path = path.a, .s = task.o, .o = task.s};
            status = pc_stack_push(&tasks, &swapped);
            continue;
        }
        default: {
            uint64_t n = 0;
            status = sparql_list_count(lower, path.list, &n);
            struct path_task combine = {.path = task.path, .base = lower->n_items, .stage = 1, .op = path.op};
            if (status == CN_OK) status = pc_stack_push(&tasks, &combine);
            // Children run in order, so they are pushed last first. The joints of a sequence are fresh hidden nodes.
            plan_ref joint_after = task.o;
            for (uint64_t i = n; i > 0 && status == CN_OK; i--) {
                struct path_task child = {.s = task.s, .o = task.o};
                status = sparql_list_get(lower, path.list, i - 1, &child.path);
                if (status == CN_OK && path.op == PATH_SEQ) {
                    child.o = joint_after;
                    if (i > 1) status = sparql_hidden_term(lower, &child.s);
                    joint_after = child.s;
                }
                if (status == CN_OK) status = pc_stack_push(&tasks, &child);
            }
            continue;
        }
        }
        if (status == CN_OK) status = sparql_item_push(lower, &result);
    }
    pc_stack_close(&tasks);
    CN_TRY(status);
    CN_TRY(sparql_item_get(lower, base, out));
    lower->n_items = base;
    return CN_OK;
}

cn_status sparql_bgp(struct sparql_lower *lower, plan_ref triples, plan_ref graph, struct sparql_item *out)
{
    CN_TRY(sparql_unit(lower, out));
    uint64_t count = 0;
    CN_TRY(sparql_list_count(lower, triples, &count));
    for (uint64_t i = 0; i < count; i++) {
        plan_ref ref = 0;
        struct sparql_triple triple;
        struct sparql_path path;
        struct sparql_item one;
        CN_TRY(sparql_list_get(lower, triples, i, &ref));
        CN_TRY(sparql_rec_read(lower, ref, &triple, sizeof triple));
        CN_TRY(sparql_rec_read(lower, triple.path, &path, sizeof path));
        plan_ref quad_graph = triple.g != 0 ? triple.g : graph;
        if (path.op == PATH_TERM)
            CN_TRY(sparql_scan(lower, triple.s, path.a, triple.o, quad_graph, out->offset, &one));
        else
            CN_TRY(path_pattern(lower, triple.path, triple.s, triple.o, quad_graph, out->offset, &one));
        // A path from or to a constant may be of no length.
        plan_ref expr = 0, from = 0, to = 0;
        CN_TRY(position(lower, triple.s, &expr, &from));
        CN_TRY(position(lower, triple.o, &expr, &to));
        if (path.op == PATH_TERM || (from != 0 && to != 0)) one.flags |= ITEM_READS;
        CN_TRY(sparql_join(lower, out, &one, PLAN_JOIN_INNER, 0));
    }
    return CN_OK;
}

/* The triples of term items: (subject, path, object) for each pair, and the triples that nested terms bring. */
static cn_status add_extra(struct sparql_lower *lower, plan_ref term_ref, plan_ref *triples)
{
    struct sparql_term term;
    CN_TRY(sparql_rec_read(lower, term_ref, &term, sizeof term));
    plan_ref joined = 0;
    CN_TRY(list_union(lower, *triples, term.extra, &joined));
    *triples = joined;
    return CN_OK;
}

static cn_status triple_add(struct sparql_lower *lower, plan_ref *triples, plan_ref subject, plan_ref path,
                            plan_ref object)
{
    struct sparql_triple triple = {.s = subject, .path = path, .o = object};
    plan_ref ref = 0;
    CN_TRY(sparql_rec_new(lower, &triple, sizeof triple, &ref));
    return plan_list_append(lower->arena, triples, ref);
}

/* A pair of a property list: the path of the verb and one object term. */
struct pair {
    plan_ref path, object;
};

static cn_status term_path(struct sparql_lower *lower, const struct sparql_item *verb, plan_ref *out)
{
    if (verb->what == ITEM_PATH) {
        *out = verb->a;
        return CN_OK;
    }
    return path_new(lower, PATH_TERM, verb->a, 0, out);
}

static cn_status rdf_type_term(struct sparql_lower *lower, plan_ref *out)
{
    return sparql_iri_term(lower, (const uint8_t *)sparql_rdf_type, (uint32_t)strlen(sparql_rdf_type), out);
}

/* (Verb ObjectList) separated by ';': pairs. */
static cn_status property_list(struct sparql_lower *lower, uint64_t base, struct sparql_item *out)
{
    *out = (struct sparql_item){.what = ITEM_LIST};
    plan_ref path = 0;
    for (uint64_t i = base; i < lower->n_items; i++) {
        struct sparql_item item;
        CN_TRY(sparql_item_get(lower, i, &item));
        if (item.what == ITEM_TOKEN) continue;
        if (item.what != ITEM_LIST) {
            CN_TRY(term_path(lower, &item, &path));
            continue;
        }
        uint64_t count = 0;
        CN_TRY(sparql_list_count(lower, item.a, &count));
        for (uint64_t j = 0; j < count; j++) {
            struct pair pair = {.path = path};
            plan_ref ref = 0;
            CN_TRY(sparql_list_get(lower, item.a, j, &pair.object));
            CN_TRY(sparql_rec_new(lower, &pair, sizeof pair, &ref));
            CN_TRY(plan_list_append(lower->arena, &out->a, ref));
            out->n++;
        }
    }
    return CN_OK;
}

/* The triples of a subject and its pairs. */
static cn_status subject_triples(struct sparql_lower *lower, plan_ref subject, plan_ref pairs, plan_ref *triples)
{
    CN_TRY(add_extra(lower, subject, triples));
    uint64_t count = 0;
    CN_TRY(sparql_list_count(lower, pairs, &count));
    for (uint64_t i = 0; i < count; i++) {
        plan_ref ref = 0;
        struct pair pair;
        CN_TRY(sparql_list_get(lower, pairs, i, &ref));
        CN_TRY(sparql_rec_read(lower, ref, &pair, sizeof pair));
        CN_TRY(triple_add(lower, triples, subject, pair.path, pair.object));
        CN_TRY(add_extra(lower, pair.object, triples));
    }
    return CN_OK;
}

/* A term with extra triples: [ pairs ] or a collection. */
static cn_status node_term(struct sparql_lower *lower, plan_ref triples, plan_ref node, plan_ref *out)
{
    struct sparql_term term;
    CN_TRY(sparql_rec_read(lower, node, &term, sizeof term));
    term.extra = triples;
    return sparql_rec_new(lower, &term, sizeof term, out);
}

/* ( a b c ): cells with rdf:first and rdf:rest, where the last rest is rdf:nil. */
static cn_status collection(struct sparql_lower *lower, uint64_t base, plan_ref *out)
{
    plan_ref triples = 0, first_path = 0, rest_path = 0, first = 0, rest = 0, nil = 0, head = 0, prev = 0;
    CN_TRY(sparql_iri_term(lower, (const uint8_t *)sparql_rdf_first, (uint32_t)strlen(sparql_rdf_first), &first));
    CN_TRY(sparql_iri_term(lower, (const uint8_t *)sparql_rdf_rest, (uint32_t)strlen(sparql_rdf_rest), &rest));
    CN_TRY(sparql_iri_term(lower, (const uint8_t *)sparql_rdf_nil, (uint32_t)strlen(sparql_rdf_nil), &nil));
    CN_TRY(path_new(lower, PATH_TERM, first, 0, &first_path));
    CN_TRY(path_new(lower, PATH_TERM, rest, 0, &rest_path));
    for (uint64_t i = base; i < lower->n_items; i++) {
        struct sparql_item item;
        CN_TRY(sparql_item_get(lower, i, &item));
        if (item.what != ITEM_TERM) continue;
        plan_ref cell = 0;
        CN_TRY(sparql_hidden_term(lower, &cell));
        if (head == 0)
            head = cell;
        else
            CN_TRY(triple_add(lower, &triples, prev, rest_path, cell));
        CN_TRY(triple_add(lower, &triples, cell, first_path, item.a));
        CN_TRY(add_extra(lower, item.a, &triples));
        prev = cell;
    }
    CN_TRY(triple_add(lower, &triples, prev, rest_path, nil));
    return node_term(lower, triples, head, out);
}

/* Concatenates the triples lists of the children. */
static cn_status triples_concat(struct sparql_lower *lower, uint64_t base, plan_ref graph, struct sparql_item *out)
{
    *out = (struct sparql_item){.what = ITEM_TRIPLES};
    for (uint64_t i = base; i < lower->n_items; i++) {
        struct sparql_item item;
        CN_TRY(sparql_item_get(lower, i, &item));
        if (item.what != ITEM_TRIPLES) continue;
        if (out->offset == 0) out->offset = item.offset;
        uint64_t count = 0;
        CN_TRY(sparql_list_count(lower, item.a, &count));
        for (uint64_t j = 0; j < count; j++) {
            plan_ref ref = 0;
            CN_TRY(sparql_list_get(lower, item.a, j, &ref));
            if (graph != 0) {
                struct sparql_triple triple;
                CN_TRY(sparql_rec_read(lower, ref, &triple, sizeof triple));
                triple.g = graph;
                CN_TRY(sparql_rec_new(lower, &triple, sizeof triple, &ref));
            }
            CN_TRY(plan_list_append(lower->arena, &out->a, ref));
        }
    }
    return CN_OK;
}

/* VALUES: rows of constants, with UNDEF for an unbound cell. One variable takes one value per row; otherwise a row is
 * parenthesized, or NIL when there are no variables. */
static cn_status values(struct sparql_lower *lower, uint64_t base, struct sparql_item *out)
{
    struct plan_values record = {0};
    plan_ref vars = 0, row = 0;
    bool header = true, one_var = lower->cur.kind == SPARQL_P_INLINEDATAONEVAR, undef = false;
    *out = (struct sparql_item){.what = ITEM_PATTERN};
    for (uint64_t i = base; i < lower->n_items; i++) {
        struct sparql_item item;
        CN_TRY(sparql_item_get(lower, i, &item));
        if (header) {
            if (item.what == ITEM_TERM) {
                struct sparql_term term;
                CN_TRY(sparql_rec_read(lower, item.a, &term, sizeof term));
                CN_TRY(plan_list_append(lower->arena, &vars, term.sym));
                record.n_cols++;
            }
            header = !(item.what == ITEM_TOKEN && item.kind == SPARQL_T_LBRACE);
            continue;
        }
        bool row_end = (item.what == ITEM_TOKEN && (item.kind == SPARQL_T_RPAREN || item.kind == SPARQL_T_NIL));
        if (item.what == ITEM_TERM) {
            plan_ref expr = 0;
            CN_TRY(sparql_term_expr(lower, item.a, false, &expr));
            undef = undef || (item.flags & ITEM_SILENT);
            CN_TRY(plan_list_append(lower->arena, &row, expr));
            row_end = one_var;
        }
        if (row_end) {
            CN_TRY(plan_list_append(lower->arena, &record.rows, row));
            record.n_rows++;
            row = 0;
        }
    }
    CN_TRY(sparql_node(lower, PLAN_OP_VALUES, 0, &record, sizeof record, &out->a));
    for (uint32_t i = 0; i < record.n_cols; i++) {
        plan_ref sym = 0;
        CN_TRY(sparql_list_get(lower, vars, i, &sym));
        CN_TRY(plan_list_append(lower->arena, &out->b, sym | (undef ? SPARQL_MAYBE : 0)));
    }
    out->n = record.n_cols;
    return CN_OK;
}

/* The output of optional_apply: a variable the left side binds for sure comes from it, any other from the inner
 * row, which is all unbound when the right side had no match, falling back to the left column when the left side
 * may have bound it. */
static cn_status optional_columns(struct sparql_lower *lower, struct sparql_item *left, const struct sparql_item *inner,
                                  plan_ref apply)
{
    struct plan_project merge = {0};
    plan_ref vars = 0;
    uint32_t n = 0;
    for (uint32_t k = 0; k < inner->n; k++) {
        plan_ref sym = 0, outer_sym = 0, item = 0;
        uint32_t j = SPARQL_COLS_NONE;
        CN_TRY(column_sym(lower, inner, k, &sym));
        if ((sym & ~SPARQL_MAYBE) == 0) continue;
        CN_TRY(sparql_column(lower, left->b, sym & ~SPARQL_MAYBE, &j));
        if (j != SPARQL_COLS_NONE) CN_TRY(column_sym(lower, left, j, &outer_sym));
        if (j != SPARQL_COLS_NONE && !(outer_sym & SPARQL_MAYBE)) {
            CN_TRY(col_expr(lower, j, &item));
            sym = outer_sym;
        } else {
            CN_TRY(col_expr(lower, left->n + k, &item));
            if (j != SPARQL_COLS_NONE) {
                plan_ref args = 0, outer = 0;
                CN_TRY(col_expr(lower, j, &outer));
                CN_TRY(two_args(lower, item, outer, &args));
                CN_TRY(sparql_call(lower, left->offset, "COALESCE", 8, args, &item));
            }
            sym |= SPARQL_MAYBE;
        }
        CN_TRY(plan_list_append(lower->arena, &merge.items, item));
        CN_TRY(plan_list_append(lower->arena, &vars, sym));
        n++;
    }
    CN_TRY(sparql_node(lower, PLAN_OP_PROJECT, apply, &merge, sizeof merge, &left->a));
    left->b = vars;
    left->n = n;
    left->flags &= ITEM_READS;
    return CN_OK;
}

/* OPTIONAL { P FILTER (... EXISTS ...) }: EXISTS needs the merged row as a pattern to join with, so the right side runs
 * once per left row, as Apply(LEFT) over Filter(Join(Argument, P)). */
static cn_status optional_apply(struct sparql_lower *lower, struct sparql_item *left, struct sparql_item right)
{
    struct sparql_item inner = *left;
    plan_ref condition = right.c;
    right.c = 0;
    inner.flags = 0;
    inner.c = 0;
    struct plan_apply apply = {.mark_col = PLAN_COL_NONE};
    for (uint32_t i = 0; i < left->n; i++) CN_TRY(plan_list_append(lower->arena, &apply.arguments, i));
    CN_TRY(sparql_node(lower, PLAN_OP_ARGUMENT, 0, nullptr, 0, &inner.a));
    CN_TRY(sparql_join(lower, &inner, &right, PLAN_JOIN_INNER, 0));
    struct plan_filter filter = {0};
    CN_TRY(sparql_place(lower, &inner, condition, &filter.predicate));
    CN_TRY(sparql_node(lower, PLAN_OP_FILTER, inner.a, &filter, sizeof filter, &inner.a));
    plan_ref node = 0;
    CN_TRY(sparql_node(lower, PLAN_OP_APPLY, left->a, &apply, sizeof apply, &node));
    CN_TRY(plan_node_child_add(lower->arena, node, inner.a));
    CN_TRY(sparql_node_flags(lower, node, 0, PLAN_JOIN_LEFT));
    return optional_columns(lower, left, &inner, node);
}

/* GroupGraphPatternSub (18.2.2.6): the triples blocks and the other patterns are joined in order, OPTIONAL is a left
 * join, MINUS applies, BIND extends what came before, and FILTERs are kept for the whole group. */
static cn_status group(struct sparql_lower *lower, uint64_t base, struct sparql_item *out)
{
    bool exists = false;
    CN_TRY(sparql_unit(lower, out));
    for (uint64_t i = base; i < lower->n_items; i++) {
        struct sparql_item item;
        CN_TRY(sparql_item_get(lower, i, &item));
        if (item.what == ITEM_TOKEN) continue;
        if (out->offset == 0) out->offset = item.offset;
        switch (item.kind) {
        case SPARQL_P_TRIPLESBLOCK: {
            struct sparql_item bgp;
            CN_TRY(sparql_bgp(lower, item.a, lower->cur.graph, &bgp));
            CN_TRY(sparql_join(lower, out, &bgp, PLAN_JOIN_INNER, 0));
            break;
        }
        case SPARQL_P_FILTER: CN_TRY(and_into(lower, &out->c, item.a)); break;
        case SPARQL_P_BIND:
            CN_TRY(sparql_has_exists(lower, item.a, &exists));
            if (exists) CN_TRY(graph_bind(lower, out));
            CN_TRY(sparql_extend(lower, out, item.b, item.a));
            break;
        case SPARQL_P_OPTIONALGRAPHPATTERN: {
            plan_ref predicate = 0, filters = out->c;
            CN_TRY(graph_bind(lower, out));
            CN_TRY(sparql_has_exists(lower, item.c, &exists));
            if (exists) {
                CN_TRY(optional_apply(lower, out, item));
                out->c = filters;
                break;
            }
            if (item.c != 0) CN_TRY(sparql_place_pair(lower, out, &item, item.c, &predicate));
            item.c = 0;
            CN_TRY(sparql_join(lower, out, &item, PLAN_JOIN_LEFT, predicate));
            out->c = filters;
            break;
        }
        case SPARQL_P_MINUSGRAPHPATTERN:
            CN_TRY(graph_bind(lower, out));
            CN_TRY(minus(lower, out, &item));
            break;
        default:
            CN_TRY(sparql_finish_group(lower, &item));
            CN_TRY(sparql_join(lower, out, &item, PLAN_JOIN_INNER, 0));
            break;
        }
    }
    CN_TRY(sparql_has_exists(lower, out->c, &exists));
    return exists ? graph_bind(lower, out) : CN_OK;
}

static cn_status union_group(struct sparql_lower *lower, uint64_t base, struct sparql_item *out)
{
    uint64_t n = 0, start = lower->n_items;
    uint8_t reads = ITEM_READS;
    for (uint64_t i = base; i < start; i++) {
        struct sparql_item item;
        CN_TRY(sparql_item_get(lower, i, &item));
        if (item.what != ITEM_PATTERN) continue;
        CN_TRY(sparql_finish_group(lower, &item));
        CN_TRY(sparql_item_push(lower, &item));
        reads &= item.flags;
        n++;
    }
    for (uint64_t i = 0; i < n && n > 1; i++) {
        struct sparql_item item;
        CN_TRY(sparql_item_get(lower, start + i, &item));
        CN_TRY(graph_bind(lower, &item));
        CN_TRY(pc_array_set(&lower->items, start + i, &item));
    }
    if (n == 1) {
        CN_TRY(sparql_item_get(lower, start, out));
    } else {
        CN_TRY(sparql_union(lower, start, n, out));
        out->flags |= reads;
    }
    lower->n_items = start;
    return CN_OK;
}

/* The one item that is not a token, with its kind kept or replaced. */
static cn_status pass(struct sparql_lower *lower, uint64_t base, uint16_t kind, struct sparql_item *out)
{
    for (uint64_t i = base; i < lower->n_items; i++) {
        CN_TRY(sparql_item_get(lower, i, out));
        if (out->what != ITEM_TOKEN && out->what != ITEM_NONE) {
            if (kind != 0) out->kind = kind;
            return CN_OK;
        }
    }
    *out = (struct sparql_item){0};
    return CN_OK;
}

static cn_status token_term(struct sparql_lower *lower, const struct sparql_item *token, struct sparql_item *out)
{
    *out = (struct sparql_item){.what = ITEM_TERM, .offset = token->offset};
    if (token->kind == SPARQL_T_A) return rdf_type_term(lower, &out->a);
    if (token->kind == SPARQL_T_NIL)
        return sparql_iri_term(lower, (const uint8_t *)sparql_rdf_nil, (uint32_t)strlen(sparql_rdf_nil), &out->a);
    // UNDEF: unbound constant, flagged for VALUES columns.
    val_ref value = {.tag = FMT_TAG_UNBOUND};
    struct sparql_term term = {.kind = TERM_CONST};
    out->flags = ITEM_SILENT;
    CN_TRY(sparql_const(lower, &value, &term.expr));
    return sparql_rec_new(lower, &term, sizeof term, &out->a);
}

/* The exit of a path production. */
static cn_status path_exit(struct sparql_lower *lower, uint16_t kind, uint64_t base, struct sparql_item first,
                           struct sparql_item last, struct sparql_item *out)
{
    switch (kind) {
    case SPARQL_P_VERBPATH:
    case SPARQL_P_PATH: return pass(lower, base, 0, out);
    case SPARQL_P_PATHALTERNATIVE:
    case SPARQL_P_PATHSEQUENCE:
    case SPARQL_P_PATHNEGATEDPROPERTYSET: {
        plan_ref list = 0;
        uint64_t n = 0;
        for (uint64_t i = base; i < lower->n_items; i++) {
            struct sparql_item item;
            CN_TRY(sparql_item_get(lower, i, &item));
            if (item.what != ITEM_PATH) continue;
            CN_TRY(plan_list_append(lower->arena, &list, item.a));
            n++;
        }
        *out = (struct sparql_item){.what = ITEM_PATH, .offset = first.offset};
        if (kind != SPARQL_P_PATHNEGATEDPROPERTYSET && n == 1) return sparql_list_get(lower, list, 0, &out->a);
        uint8_t oper = kind == SPARQL_P_PATHALTERNATIVE ? PATH_ALT
                       : kind == SPARQL_P_PATHSEQUENCE  ? PATH_SEQ
                                                        : PATH_NEG;
        return path_new(lower, oper, 0, list, &out->a);
    }
    case SPARQL_P_PATHELT:
        *out = first;
        if (lower->n_items == base + 1) return CN_OK;
        CN_TRY(path_new(lower, PATH_MOD, first.a, 0, &out->a));
        {
            struct sparql_path path;
            CN_TRY(sparql_rec_read(lower, out->a, &path, sizeof path));
            path.mod = last.kind == SPARQL_T_STAR ? '*' : last.kind == SPARQL_T_PLUS ? '+' : '?';
            return sparql_rec_write(lower, out->a, &path, sizeof path);
        }
    case SPARQL_P_PATHMOD: *out = first; return CN_OK;
    case SPARQL_P_PATHELTORINVERSE:
    case SPARQL_P_PATHONEINPROPERTYSET: {
        bool inverse = first.what == ITEM_TOKEN && first.kind == SPARQL_T_HAT;
        struct sparql_item operand = last;
        *out = (struct sparql_item){.what = ITEM_PATH, .offset = first.offset};
        if (operand.what == ITEM_TOKEN) CN_TRY(token_term(lower, &last, &operand));
        if (operand.what == ITEM_TERM) CN_TRY(path_new(lower, PATH_TERM, operand.a, 0, &operand.a));
        if (!inverse) {
            out->a = operand.a;
            return CN_OK;
        }
        return path_new(lower, PATH_INV, operand.a, 0, &out->a);
    }
    case SPARQL_P_PATHPRIMARY: {
        *out = (struct sparql_item){.what = ITEM_PATH, .offset = first.offset};
        if (first.what == ITEM_TERM) return path_new(lower, PATH_TERM, first.a, 0, &out->a);
        if (first.kind == SPARQL_T_A) {
            struct sparql_item type;
            CN_TRY(token_term(lower, &first, &type));
            return path_new(lower, PATH_TERM, type.a, 0, &out->a);
        }
        return pass(lower, base, 0, out);
    }
    default: return CN_ERR_INTERNAL;
    }
}

/* The exit of a term, property list or triples production. Any other kind belongs to a path. */
static cn_status triples_exit(struct sparql_lower *lower, uint16_t kind, uint64_t base, struct sparql_item first,
                              struct sparql_item last, struct sparql_item *out)
{
    switch (kind) {
    case SPARQL_P_VARORTERM:
    case SPARQL_P_VARORIRI:
    case SPARQL_P_GRAPHNODE:
    case SPARQL_P_GRAPHNODEPATH:
    case SPARQL_P_OBJECT:
    case SPARQL_P_OBJECTPATH:
    case SPARQL_P_TRIPLESNODE:
    case SPARQL_P_TRIPLESNODEPATH:
    case SPARQL_P_GRAPHTERM:
    case SPARQL_P_VERB:
    case SPARQL_P_VERBSIMPLE:
    case SPARQL_P_DATABLOCKVALUE:
        if (first.what == ITEM_TOKEN) return token_term(lower, &first, out);
        return pass(lower, base, 0, out);
    case SPARQL_P_OBJECTLIST:
    case SPARQL_P_OBJECTLISTPATH:
        *out = (struct sparql_item){.what = ITEM_LIST, .offset = first.offset};
        for (uint64_t i = base; i < lower->n_items; i++) {
            struct sparql_item item;
            CN_TRY(sparql_item_get(lower, i, &item));
            if (item.what == ITEM_TERM) CN_TRY(plan_list_append(lower->arena, &out->a, item.a));
        }
        return CN_OK;
    case SPARQL_P_PROPERTYLIST:
    case SPARQL_P_PROPERTYLISTPATH:
        // Its one child, PropertyListNotEmpty, has already made the pairs.
        *out = lower->n_items > base ? first : (struct sparql_item){.what = ITEM_LIST};
        return CN_OK;
    case SPARQL_P_PROPERTYLISTNOTEMPTY:
    case SPARQL_P_PROPERTYLISTPATHNOTEMPTY: return property_list(lower, base, out);
    case SPARQL_P_TRIPLESSAMESUBJECT:
    case SPARQL_P_TRIPLESSAMESUBJECTPATH: {
        *out = (struct sparql_item){.what = ITEM_TRIPLES, .offset = first.offset};
        return subject_triples(lower, first.a, last.what == ITEM_LIST ? last.a : 0, &out->a);
    }
    case SPARQL_P_BLANKNODEPROPERTYLIST:
    case SPARQL_P_BLANKNODEPROPERTYLISTPATH: {
        struct sparql_item pairs;
        plan_ref node = 0, triples = 0;
        CN_TRY(sparql_item_get(lower, base + 1, &pairs));
        CN_TRY(sparql_hidden_term(lower, &node));
        CN_TRY(subject_triples(lower, node, pairs.a, &triples));
        *out = (struct sparql_item){.what = ITEM_TERM, .offset = first.offset};
        return node_term(lower, triples, node, &out->a);
    }
    case SPARQL_P_COLLECTION:
    case SPARQL_P_COLLECTIONPATH:
        *out = (struct sparql_item){.what = ITEM_TERM, .offset = first.offset};
        return collection(lower, base, &out->a);
    case SPARQL_P_TRIPLESBLOCK:
    case SPARQL_P_TRIPLESTEMPLATE:
    case SPARQL_P_CONSTRUCTTRIPLES:
    case SPARQL_P_QUADS:
    case SPARQL_P_QUADPATTERN:
    case SPARQL_P_QUADDATA:
    case SPARQL_P_CONSTRUCTTEMPLATE:
        CN_TRY(triples_concat(lower, base, 0, out));
        out->kind = kind;
        return CN_OK;
    case SPARQL_P_QUADSNOTTRIPLES: {
        struct sparql_item graph;
        CN_TRY(sparql_item_get(lower, base + 1, &graph));
        CN_TRY(triples_concat(lower, base, graph.a, out));
        out->kind = kind;
        return CN_OK;
    }
    default: return path_exit(lower, kind, base, first, last, out);
    }
}

/* GRAPH ?g following its group: the hidden graph column is ?g, or the group is joined with all graph names as ?g when
 * it kept no quad's graph, or a group that binds ?g itself keeps rows where both agree or its own ?g is unbound. */
static cn_status graph_var(struct sparql_lower *lower, struct sparql_item name, struct sparql_item *out)
{
    struct sparql_term var, hidden;
    CN_TRY(sparql_rec_read(lower, name.a, &var, sizeof var));
    CN_TRY(sparql_rec_read(lower, name.b, &hidden, sizeof hidden));
    uint32_t col = SPARQL_COLS_NONE, own = SPARQL_COLS_NONE;
    CN_TRY(sparql_column(lower, out->b, hidden.sym, &col));
    if (col == SPARQL_COLS_NONE) {
        struct sparql_item graphs;
        CN_TRY(subject_graphs(lower, name.b, 0, name.offset, &graphs));
        graphs.b = 0;
        CN_TRY(plan_list_append(lower->arena, &graphs.b, var.sym));
        return sparql_join(lower, out, &graphs, PLAN_JOIN_INNER, 0);
    }
    CN_TRY(sparql_column(lower, out->b, var.sym, &own));
    if (own != SPARQL_COLS_NONE) {
        plan_ref mine = 0, theirs = 0, args = 0, either = 0;
        CN_TRY(col_expr(lower, own, &mine));
        CN_TRY(col_expr(lower, col, &theirs));
        CN_TRY(two_args(lower, mine, theirs, &args));
        CN_TRY(sparql_call(lower, name.offset, "COALESCE", 8, args, &either));
        CN_TRY(same_term(lower, out, col, SPARQL_COLS_NONE, either));
    }
    plan_ref vars = 0;
    for (uint32_t i = 0; i < out->n; i++) {
        plan_ref sym = 0;
        CN_TRY(column_sym(lower, out, i, &sym));
        CN_TRY(plan_list_append(lower->arena, &vars, i == col ? (sym & SPARQL_MAYBE) | var.sym : i == own ? 0 : sym));
    }
    out->b = vars;
    return CN_OK;
}

cn_status sparql_pattern_exit(struct sparql_lower *lower, uint16_t kind, uint64_t base, struct sparql_item *out)
{
    struct sparql_item first = {0}, last = {0};
    if (lower->n_items > base) {
        CN_TRY(sparql_item_get(lower, base, &first));
        CN_TRY(sparql_item_get(lower, lower->n_items - 1, &last));
    }
    switch (kind) {
    case SPARQL_P_GROUPGRAPHPATTERNSUB: return group(lower, base, out);
    case SPARQL_P_GROUPGRAPHPATTERN:
    case SPARQL_P_GRAPHPATTERNNOTTRIPLES:
    case SPARQL_P_INLINEDATA:
    case SPARQL_P_DATABLOCK: return pass(lower, base, kind == SPARQL_P_GRAPHPATTERNNOTTRIPLES ? 0 : kind, out);
    case SPARQL_P_OPTIONALGRAPHPATTERN:
    case SPARQL_P_MINUSGRAPHPATTERN: return pass(lower, base, kind, out);
    case SPARQL_P_GRAPHGRAPHPATTERN: {
        struct sparql_item name;
        CN_TRY(sparql_item_get(lower, base + 1, &name));
        CN_TRY(pass(lower, base + 2, kind, out));
        const bool reads = (out->flags & ITEM_READS) != 0;
        out->flags &= (uint8_t)~ITEM_READS; // of its own graph, not of one around it
        if (name.b != 0) {
            CN_TRY(sparql_finish_group(lower, out));
            return graph_var(lower, name, out);
        }
        // A row that matched no quad of the graph still has the graph in the dataset.
        if (!reads) {
            struct sparql_item graphs;
            CN_TRY(subject_graphs(lower, name.a, 0, name.offset, &graphs));
            CN_TRY(sparql_join(lower, out, &graphs, PLAN_JOIN_INNER, 0));
        }
        return sparql_finish_group(lower, out);
    }
    case SPARQL_P_GROUPORUNIONGRAPHPATTERN:
        CN_TRY(union_group(lower, base, out));
        out->kind = kind;
        return CN_OK;
    case SPARQL_P_SERVICEGRAPHPATTERN: {
        struct sparql_item second;
        CN_TRY(sparql_item_get(lower, base + 1, &second));
        if (second.kind != SPARQL_T_SILENT)
            return sparql_fail(lower, CN_ERR_UNSUPPORTED, 0, first.offset, "network access is disabled");
        // SERVICE SILENT is one empty solution, because the remote failure that it hides is the only possible outcome
        // here.
        CN_TRY(sparql_unit(lower, out));
        out->flags = 0;
        out->kind = kind;
        return CN_OK;
    }
    case SPARQL_P_FILTER: {
        *out = last;
        out->what = ITEM_EXPR;
        out->kind = kind;
        return CN_OK;
    }
    case SPARQL_P_BIND: {
        struct sparql_item expr, var;
        struct sparql_term term;
        CN_TRY(sparql_item_get(lower, base + 2, &expr));
        CN_TRY(sparql_item_get(lower, base + 4, &var));
        CN_TRY(sparql_rec_read(lower, var.a, &term, sizeof term));
        *out =
            (struct sparql_item){.what = ITEM_EXPR, .kind = kind, .offset = first.offset, .a = expr.a, .b = term.sym};
        return CN_OK;
    }
    case SPARQL_P_INLINEDATAONEVAR:
    case SPARQL_P_INLINEDATAFULL:
        CN_TRY(values(lower, base, out));
        out->kind = kind;
        out->offset = first.offset;
        return CN_OK;
    default: return triples_exit(lower, kind, base, first, last, out);
    }
}
