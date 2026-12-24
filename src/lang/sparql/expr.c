/* Turns SPARQL expressions into plan expressions. Variables, aggregates and EXISTS stay marked until the expression is
 * placed over a plan (sparql_place), because a FILTER is written before the pattern it filters is complete. */
#include "lower.h"

#include "val.h"

#include <stdio.h>
#include <string.h>

/* An expression or term item's expression. */
static cn_status item_expr(struct sparql_lower *lower, const struct sparql_item *item, plan_ref *out)
{
    if (item->what == ITEM_EXPR) {
        *out = item->a;
        return CN_OK;
    }
    if (item->what == ITEM_TERM) return sparql_term_expr(lower, item->a, false, out);
    return CN_ERR_INTERNAL;
}

static cn_status binary(struct sparql_lower *lower, uint8_t kind, uint8_t oper, plan_ref left, plan_ref right,
                        plan_ref *out)
{
    CN_TRY(sparql_expr(lower, kind, oper, 0, 0, out));
    CN_TRY(sparql_expr_child(lower, *out, left));
    return sparql_expr_child(lower, *out, right);
}

static cn_status unary(struct sparql_lower *lower, uint8_t kind, uint8_t oper, plan_ref operand, plan_ref *out)
{
    CN_TRY(sparql_expr(lower, kind, oper, 0, 0, out));
    return sparql_expr_child(lower, *out, operand);
}

/* The only child that is not a token: a parenthesized or wrapped expression. */
static cn_status pass(struct sparql_lower *lower, uint64_t base, struct sparql_item *out)
{
    for (uint64_t i = base; i < lower->n_items; i++) {
        struct sparql_item item;
        CN_TRY(sparql_item_get(lower, i, &item));
        if (item.what == ITEM_TOKEN || item.what == ITEM_NONE) continue;
        *out = item;
        return CN_OK;
    }
    return CN_ERR_INTERNAL;
}

/* A chain of operands, joined by a single operator: one n-ary AND or OR. */
static cn_status chain(struct sparql_lower *lower, uint64_t base, uint8_t kind, struct sparql_item *out)
{
    plan_ref node = 0, first = 0;
    uint32_t operands = 0;
    for (uint64_t i = base; i < lower->n_items; i++) {
        struct sparql_item item;
        plan_ref expr = 0;
        CN_TRY(sparql_item_get(lower, i, &item));
        if (item.what == ITEM_TOKEN) continue;
        CN_TRY(item_expr(lower, &item, &expr));
        if (++operands == 1) {
            first = expr;
            continue;
        }
        if (node == 0) {
            CN_TRY(sparql_expr(lower, kind, 0, 0, 0, &node));
            CN_TRY(sparql_expr_child(lower, node, first));
        }
        CN_TRY(sparql_expr_child(lower, node, expr));
    }
    out->a = node != 0 ? node : first;
    return CN_OK;
}

static uint8_t compare_op(uint16_t token)
{
    switch (token) {
    case SPARQL_T_EQ: return PLAN_CMP_EQ;
    case SPARQL_T_NE: return PLAN_CMP_NE;
    case SPARQL_T_LT: return PLAN_CMP_LT;
    case SPARQL_T_LE: return PLAN_CMP_LE;
    case SPARQL_T_GT: return PLAN_CMP_GT;
    case SPARQL_T_GE: return PLAN_CMP_GE;
    default: return 0;
    }
}

/* NumericExpression ( op NumericExpression | NOT? IN ExpressionList )? */
static cn_status relational(struct sparql_lower *lower, uint64_t base, struct sparql_item *out)
{
    struct sparql_item left, oper, last;
    CN_TRY(sparql_item_get(lower, base, &left));
    CN_TRY(item_expr(lower, &left, &out->a));
    if (lower->n_items == base + 1) return CN_OK;
    CN_TRY(sparql_item_get(lower, base + 1, &oper));
    CN_TRY(sparql_item_get(lower, lower->n_items - 1, &last));
    if (oper.kind == SPARQL_T_IN || oper.kind == SPARQL_T_NOT) {
        plan_ref list = 0, in_expr = 0;
        uint64_t count = 0;
        CN_TRY(sparql_expr(lower, PLAN_EXPR_LIST, 0, 0, 0, &list));
        CN_TRY(sparql_list_count(lower, last.a, &count));
        for (uint64_t i = 0; i < count; i++) {
            plan_ref expr = 0;
            CN_TRY(sparql_list_get(lower, last.a, i, &expr));
            CN_TRY(sparql_expr_child(lower, list, expr));
        }
        CN_TRY(binary(lower, PLAN_EXPR_IN, 0, out->a, list, &in_expr));
        if (oper.kind == SPARQL_T_NOT) return unary(lower, PLAN_EXPR_NOT, 0, in_expr, &out->a);
        out->a = in_expr;
        return CN_OK;
    }
    plan_ref right = 0;
    CN_TRY(item_expr(lower, &last, &right));
    return binary(lower, PLAN_EXPR_COMPARE, compare_op(oper.kind), out->a, right, &out->a);
}

/* Left to right: '+' and '-' operands, '*' and '/' operands, and a signed number that starts a new term ("1 -2 * 3" is
 * 1 + (-2 * 3), as the grammar's AdditiveExpression reads it). */
static cn_status arithmetic(struct sparql_lower *lower, uint64_t base, struct sparql_item *out)
{
    struct sparql_item item;
    CN_TRY(sparql_item_get(lower, base, &item));
    CN_TRY(item_expr(lower, &item, &out->a));
    plan_ref term = 0;
    for (uint64_t i = base + 1; i < lower->n_items;) {
        CN_TRY(sparql_item_get(lower, i, &item));
        plan_ref operand = 0;
        if (item.what != ITEM_TOKEN) {
            if (term != 0) CN_TRY(binary(lower, PLAN_EXPR_ARITH, PLAN_ARITH_ADD, out->a, term, &out->a));
            CN_TRY(item_expr(lower, &item, &term));
            i++;
            continue;
        }
        struct sparql_item next;
        CN_TRY(sparql_item_get(lower, i + 1, &next));
        CN_TRY(item_expr(lower, &next, &operand));
        i += 2;
        uint8_t oper = item.kind == SPARQL_T_PLUS   ? PLAN_ARITH_ADD
                       : item.kind == SPARQL_T_DASH ? PLAN_ARITH_SUB
                       : item.kind == SPARQL_T_STAR ? PLAN_ARITH_MUL
                                                    : PLAN_ARITH_DIV;
        if (term != 0 && (oper == PLAN_ARITH_MUL || oper == PLAN_ARITH_DIV)) {
            CN_TRY(binary(lower, PLAN_EXPR_ARITH, oper, term, operand, &term));
            continue;
        }
        if (term != 0) CN_TRY(binary(lower, PLAN_EXPR_ARITH, PLAN_ARITH_ADD, out->a, term, &out->a));
        term = 0;
        CN_TRY(binary(lower, PLAN_EXPR_ARITH, oper, out->a, operand, &out->a));
    }
    if (term != 0) CN_TRY(binary(lower, PLAN_EXPR_ARITH, PLAN_ARITH_ADD, out->a, term, &out->a));
    return CN_OK;
}

static cn_status unary_expression(struct sparql_lower *lower, uint64_t base, struct sparql_item *out)
{
    struct sparql_item first, operand;
    CN_TRY(sparql_item_get(lower, base, &first));
    if (first.what != ITEM_TOKEN) return item_expr(lower, &first, &out->a);
    CN_TRY(sparql_item_get(lower, base + 1, &operand));
    CN_TRY(item_expr(lower, &operand, &out->a));
    if (first.kind == SPARQL_T_BANG) return unary(lower, PLAN_EXPR_NOT, 0, out->a, &out->a);
    if (first.kind == SPARQL_T_DASH) return unary(lower, PLAN_EXPR_ARITH, PLAN_ARITH_NEG, out->a, &out->a);
    return CN_OK;
}

/* The keyword of a built-in call as its registry name: in upper case, with URI and isURI replaced by their IRI
 * synonyms. */
static cn_status keyword_name(struct sparql_lower *lower, const struct sparql_item *token, uint32_t *len)
{
    const char *alias = token->kind == SPARQL_T_URI ? "IRI" : token->kind == SPARQL_T_ISURI ? "ISIRI" : nullptr;
    if (alias != nullptr) {
        *len = (uint32_t)strlen(alias);
        memcpy(lower->text, alias, *len);
        return CN_OK;
    }
    uint32_t n = 0;
    *len = (uint32_t)(token->c < 32 ? token->c : 32);
    CN_TRY(lang_scan_read(lower->parse->scanner, token->offset, lower->text, *len, &n));
    for (uint32_t i = 0; i < *len; i++)
        if (lower->text[i] >= 'a' && lower->text[i] <= 'z') lower->text[i] = (uint8_t)(lower->text[i] - 32);
    return CN_OK;
}

/* The arguments of a call: all expression children, and the elements of an expression list. */
static cn_status call_args(struct sparql_lower *lower, uint64_t base, plan_ref *args)
{
    *args = 0;
    for (uint64_t i = base; i < lower->n_items; i++) {
        struct sparql_item item;
        CN_TRY(sparql_item_get(lower, i, &item));
        if (item.what == ITEM_LIST) {
            uint64_t count = 0;
            CN_TRY(sparql_list_count(lower, item.a, &count));
            for (uint64_t j = 0; j < count; j++) {
                plan_ref expr = 0;
                CN_TRY(sparql_list_get(lower, item.a, j, &expr));
                CN_TRY(plan_list_append(lower->arena, args, expr));
            }
        } else if (item.what == ITEM_EXPR || item.what == ITEM_TERM) {
            plan_ref expr = 0;
            CN_TRY(item_expr(lower, &item, &expr));
            CN_TRY(plan_list_append(lower->arena, args, expr));
        }
    }
    return CN_OK;
}

static cn_status bnode_call(struct sparql_lower *lower, uint64_t pos, plan_ref args, plan_ref *out)
{
    uint64_t argc = 0;
    CN_TRY(sparql_list_count(lower, args, &argc));
    if (argc == 0) return sparql_call(lower, pos, "BNODE", 5, 0, out);
    // BNODE(string): a node marked for place(), which reads it from the per-solution columns of the pattern.
    CN_TRY(sparql_expr(lower, PLAN_EXPR_COLUMN, 0, 0, 0, out));
    struct plan_expr node;
    CN_TRY(sparql_expr_read(lower, *out, &node));
    node.flags |= EXPR_BNODE;
    node.children = args;
    node.child_count = 1;
    return sparql_expr_write(lower, *out, &node);
}

static cn_status builtin(struct sparql_lower *lower, uint64_t base, struct sparql_item *out)
{
    struct sparql_item name;
    plan_ref args = 0;
    uint32_t len = 0;
    CN_TRY(sparql_item_get(lower, base, &name));
    CN_TRY(call_args(lower, base + 1, &args));
    CN_TRY(keyword_name(lower, &name, &len));
    char text[40];
    memcpy(text, lower->text, len);
    // COALESCE() has no argument to take a value from. That is an error, so the result is unbound (17.4.1.3).
    if (args == 0 && name.kind == SPARQL_T_COALESCE) {
        val_ref value = {.tag = FMT_TAG_UNBOUND};
        return sparql_const(lower, &value, &out->a);
    }
    // IRI(x) and URI(x) resolve x against the BASE that the prologue declares, when there is one.
    if (lower->base != 0 && len == 3 && memcmp(text, "IRI", 3) == 0) {
        uint64_t argc = 0;
        CN_TRY(sparql_list_count(lower, args, &argc));
        if (argc == 1) {
            plan_ref base_expr = 0;
            CN_TRY(sparql_term_expr(lower, lower->base, false, &base_expr));
            CN_TRY(plan_list_append(lower->arena, &args, base_expr));
        }
    }
    if (name.kind == SPARQL_T_BNODE) return bnode_call(lower, name.offset, args, &out->a);
    return sparql_call(lower, name.offset, text, len, args, &out->a);
}

/* ArgList and ExpressionList: a list of expressions, with DISTINCT flagged. */
static cn_status expression_list(struct sparql_lower *lower, uint64_t base, struct sparql_item *out)
{
    out->what = ITEM_LIST;
    for (uint64_t i = base; i < lower->n_items; i++) {
        struct sparql_item item;
        CN_TRY(sparql_item_get(lower, i, &item));
        if (item.what == ITEM_TOKEN && item.kind == SPARQL_T_DISTINCT) out->flags |= ITEM_DISTINCT;
    }
    return call_args(lower, base, &out->a);
}

/* The pending column of an aggregate, which the query's grouping places. */
static cn_status pending_agg(struct sparql_lower *lower, const struct sparql_agg *agg, plan_ref *out)
{
    plan_ref record = 0;
    CN_TRY(sparql_rec_new(lower, agg, sizeof *agg, &record));
    CN_TRY(sparql_expr(lower, PLAN_EXPR_COLUMN, 0, record, 0, out));
    struct plan_expr node;
    CN_TRY(sparql_expr_read(lower, *out, &node));
    node.flags |= EXPR_AGG;
    return sparql_expr_write(lower, *out, &node);
}

/* Iri ArgList: a call by the IRI of the function. */
static cn_status iri_call(struct sparql_lower *lower, uint64_t base, struct sparql_item *out)
{
    struct sparql_item iri, args;
    struct sparql_term term;
    CN_TRY(sparql_item_get(lower, base, &iri));
    CN_TRY(sparql_item_get(lower, base + 1, &args));
    CN_TRY(sparql_rec_read(lower, iri.a, &term, sizeof term));
    out->what = ITEM_EXPR;
    bool aggregate = false;
    uint64_t argc = 0;
    CN_TRY(sparql_list_count(lower, args.a, &argc));
    if (!term.is_lob) CN_TRY(sparql_is_aggregate(lower, term.bytes, (uint32_t)term.len, argc, &aggregate));
    if (aggregate) {
        // A host aggregate: a pending column, as for COUNT or SUM.
        struct sparql_agg agg = {
            .col = SPARQL_COLS_NONE, .distinct = (args.flags & ITEM_DISTINCT) != 0, .args = args.a};
        struct plan_name name = {.len = term.len, .bytes = term.bytes};
        CN_TRY(sparql_rec_new(lower, &name, sizeof name, &agg.name));
        return pending_agg(lower, &agg, &out->a);
    }
    if (args.flags & ITEM_DISTINCT)
        return sparql_unsupported(lower, args.offset, "DISTINCT in a custom aggregate is not supported");
    if (!term.is_lob) return sparql_call_ref(lower, iri.offset, term.bytes, (uint32_t)term.len, args.a, &out->a);
    // No function has a name longer than one arena object, so bind_func_lookup finds none for a large name.
    struct sparql_term_text text;
    struct base_src src;
    uint8_t head[100];
    uint32_t n = 0;
    CN_TRY(sparql_term_src(lower, &term, &text, &src));
    CN_TRY(src.read_at(&src, 0, head, sizeof head, &n));
    return sparql_call(lower, iri.offset, (const char *)head, n, args.a, &out->a);
}

/* EXISTS GroupGraphPattern: a pending subquery over the pattern, kept as a record of its item. */
static cn_status exists(struct sparql_lower *lower, bool negated, struct sparql_item *out)
{
    struct sparql_item pattern;
    plan_ref record = 0;
    CN_TRY(sparql_item_get(lower, lower->n_items - 1, &pattern));
    // Filters wait for the outer row. With another EXISTS in them they do not: placing would nest a call per level.
    bool nested = false;
    CN_TRY(sparql_has_exists(lower, pattern.c, &nested));
    if (nested) CN_TRY(sparql_finish_group(lower, &pattern));
    CN_TRY(sparql_rec_new(lower, &pattern, sizeof pattern, &record));
    CN_TRY(sparql_expr(lower, PLAN_EXPR_SUBQUERY, PLAN_SUBQUERY_EXISTS, record, 0, &out->a));
    struct plan_expr node;
    CN_TRY(sparql_expr_read(lower, out->a, &node));
    node.flags |= EXPR_EXISTS;
    node.aux = lower->missing;
    lower->missing = lower->cur.missing;
    CN_TRY(sparql_expr_write(lower, out->a, &node));
    if (negated) return unary(lower, PLAN_EXPR_NOT, 0, out->a, &out->a);
    return CN_OK;
}

/* COUNT, SUM, MIN, MAX, AVG, SAMPLE and GROUP_CONCAT: a pending column that the query's grouping places. */
static cn_status aggregate(struct sparql_lower *lower, uint64_t base, struct sparql_item *out)
{
    struct sparql_item name, item;
    struct sparql_agg agg = {.col = SPARQL_COLS_NONE};
    uint32_t len = 0;
    CN_TRY(sparql_item_get(lower, base, &name));
    CN_TRY(keyword_name(lower, &name, &len));
    CN_TRY(sparql_name(lower, lower->text, len, &agg.name));
    for (uint64_t i = base + 1; i < lower->n_items; i++) {
        CN_TRY(sparql_item_get(lower, i, &item));
        if (item.what == ITEM_TOKEN) {
            agg.distinct |= item.kind == SPARQL_T_DISTINCT;
            continue;
        }
        plan_ref expr = 0;
        CN_TRY(item_expr(lower, &item, &expr));
        if (item.kind == SPARQL_P_STRING)
            agg.separator = expr;
        else
            CN_TRY(plan_list_append(lower->arena, &agg.args, expr));
    }
    return pending_agg(lower, &agg, &out->a);
}

cn_status sparql_expr_exit(struct sparql_lower *lower, uint16_t kind, uint64_t base, struct sparql_item *out)
{
    struct sparql_item first = {0};
    if (lower->n_items > base) CN_TRY(sparql_item_get(lower, base, &first));
    *out = (struct sparql_item){.what = ITEM_EXPR, .kind = kind, .offset = first.offset};
    switch (kind) {
    case SPARQL_P_EXPRESSION:
    case SPARQL_P_VALUELOGICAL:
    case SPARQL_P_NUMERICEXPRESSION:
    case SPARQL_P_BRACKETTEDEXPRESSION:
    case SPARQL_P_CONSTRAINT:
    case SPARQL_P_BUILTINCALL:
    case SPARQL_P_PRIMARYEXPRESSION: {
        struct sparql_item inner;
        CN_TRY(pass(lower, base, &inner));
        out->a = inner.a;
        if (inner.what == ITEM_TERM) CN_TRY(item_expr(lower, &inner, &out->a));
        return CN_OK;
    }
    case SPARQL_P_CONDITIONALOREXPRESSION: return chain(lower, base, PLAN_EXPR_OR, out);
    case SPARQL_P_CONDITIONALANDEXPRESSION: return chain(lower, base, PLAN_EXPR_AND, out);
    case SPARQL_P_RELATIONALEXPRESSION: return relational(lower, base, out);
    case SPARQL_P_ADDITIVEEXPRESSION:
    case SPARQL_P_MULTIPLICATIVEEXPRESSION: return arithmetic(lower, base, out);
    case SPARQL_P_UNARYEXPRESSION: return unary_expression(lower, base, out);
    case SPARQL_P_CALL0:
    case SPARQL_P_CALL1:
    case SPARQL_P_CALL2:
    case SPARQL_P_BNODECALL:
    case SPARQL_P_LISTCALL:
    case SPARQL_P_IFCALL:
    case SPARQL_P_BOUNDCALL:
    case SPARQL_P_REGEXCALL:
    case SPARQL_P_SUBSTRCALL:
    case SPARQL_P_REPLACECALL: return builtin(lower, base, out);
    case SPARQL_P_ARGLIST:
    case SPARQL_P_EXPRESSIONLIST: return expression_list(lower, base, out);
    case SPARQL_P_FUNCTIONCALL: return iri_call(lower, base, out);
    case SPARQL_P_IRIORFUNCTION:
        if (lower->n_items == base + 1) {
            *out = first;
            return CN_OK;
        }
        return iri_call(lower, base, out);
    case SPARQL_P_EXISTSCALL: return exists(lower, false, out);
    case SPARQL_P_NOTEXISTSCALL: return exists(lower, true, out);
    case SPARQL_P_AGGREGATE: return aggregate(lower, base, out);
    default: return CN_ERR_INTERNAL;
    }
}

cn_status sparql_column(struct sparql_lower *lower, plan_ref vars, plan_ref sym, uint32_t *out)
{
    uint64_t count = 0;
    *out = SPARQL_COLS_NONE;
    CN_TRY(sparql_list_count(lower, vars, &count));
    for (uint64_t i = 0; i < count; i++) {
        plan_ref column = 0;
        CN_TRY(sparql_list_get(lower, vars, i, &column));
        if ((column & ~SPARQL_MAYBE) == sym && sym != 0) {
            *out = (uint32_t)i;
            return CN_OK;
        }
    }
    return CN_OK;
}

static cn_status missing_add(struct sparql_lower *lower, plan_ref sym)
{
    uint32_t seen = SPARQL_COLS_NONE;
    CN_TRY(sparql_column(lower, lower->missing, sym, &seen));
    return seen == SPARQL_COLS_NONE ? plan_list_append(lower->arena, &lower->missing, sym) : CN_OK;
}

/* A variable that nothing binds: node becomes the unbound value. */
static cn_status unbound(struct sparql_lower *lower, struct plan_expr *node)
{
    CN_TRY(missing_add(lower, node->arg));
    val_ref value = {.tag = FMT_TAG_UNBOUND};
    plan_ref ref = 0;
    struct plan_expr child;
    CN_TRY(sparql_const(lower, &value, &ref));
    CN_TRY(sparql_expr_read(lower, ref, &child));
    *node = child;
    return CN_OK;
}

/* The variables that an EXISTS at pos read as unbound are wrong if the outer row, vars, has them. The others may be of
 * an EXISTS around it. */
static cn_status missing_check(struct sparql_lower *lower, plan_ref vars, plan_ref missing, uint64_t pos)
{
    uint64_t count = 0;
    CN_TRY(sparql_list_count(lower, missing, &count));
    for (uint64_t i = 0; i < count; i++) {
        plan_ref sym = 0;
        uint32_t col = SPARQL_COLS_NONE;
        CN_TRY(sparql_list_get(lower, missing, i, &sym));
        CN_TRY(sparql_column(lower, vars, sym, &col));
        if (col == SPARQL_COLS_NONE) {
            CN_TRY(missing_add(lower, sym));
            continue;
        }
        uint8_t name[64];
        uint32_t len = 0;
        char message[256];
        CN_TRY(sparql_sym_read(lower->syms, sym, 0, name, sizeof name, &len));
        (void)snprintf(message, sizeof message,
                       "?%.*s is bound outside this EXISTS: reading it in a BIND, in a nested group or in a filter "
                       "beside another EXISTS is not supported",
                       (int)len, (const char *)name);
        return sparql_unsupported(lower, pos, message);
    }
    return CN_OK;
}

/* EXISTS of the pattern: an Apply with inner side joining outer row (as Argument) to the subpattern, and mark column
 * true if join has row. The filters of the group read the joined row, so they see the outer variables too. */
static cn_status place_exists(struct sparql_lower *lower, struct sparql_item *pattern, const struct plan_expr *exists,
                              uint32_t *col)
{
    struct sparql_item inner, outer_row = *pattern;
    CN_TRY(sparql_rec_read(lower, exists->arg, &inner, sizeof inner));
    CN_TRY(missing_check(lower, pattern->b, exists->aux, inner.offset));
    // The join below matches only the columns of this outer row, not those of an EXISTS around it.
    for (uint32_t i = 0; i < inner.n; i++) {
        plan_ref sym = 0;
        uint32_t seen = SPARQL_COLS_NONE;
        CN_TRY(sparql_list_get(lower, inner.b, i, &sym));
        sym &= ~SPARQL_MAYBE;
        CN_TRY(sparql_column(lower, pattern->b, sym, &seen));
        if (sym != 0 && seen == SPARQL_COLS_NONE) CN_TRY(missing_add(lower, sym));
    }
    plan_ref filters = inner.c;
    inner.c = 0;
    struct plan_apply apply = {.mark_col = pattern->n};
    for (uint32_t i = 0; i < pattern->n; i++) CN_TRY(plan_list_append(lower->arena, &apply.arguments, i));
    CN_TRY(sparql_node(lower, PLAN_OP_ARGUMENT, 0, nullptr, 0, &outer_row.a));
    CN_TRY(sparql_join(lower, &outer_row, &inner, PLAN_JOIN_INNER, 0));
    if (filters != 0) {
        CN_TRY(sparql_expr_copy(lower, filters, &filters));
        CN_TRY(sparql_filter(lower, &outer_row, filters));
    }
    plan_ref node = 0;
    CN_TRY(sparql_node(lower, PLAN_OP_APPLY, pattern->a, &apply, sizeof apply, &node));
    CN_TRY(plan_node_child_add(lower->arena, node, outer_row.a));
    CN_TRY(sparql_node_flags(lower, node, 0, PLAN_JOIN_MARK));
    *col = pattern->n++;
    pattern->a = node;
    return plan_list_append(lower->arena, &pattern->b, 0);
}

static cn_status bnode_call_of(struct sparql_lower *lower, const char *name, plan_ref a, plan_ref b, plan_ref c,
                               plan_ref *out)
{
    plan_ref args = 0;
    const plan_ref all[3] = {a, b, c};
    for (uint32_t i = 0; i < 3 && all[i] != 0; i++) CN_TRY(plan_list_append(lower->arena, &args, all[i]));
    return sparql_call(lower, 0, name, (uint32_t)strlen(name), args, out);
}

/* The string of a BNODE(string) site: a column of the pattern or, with filter set, a copy of the argument itself. */
static cn_status bnode_text(struct sparql_lower *lower, plan_ref arg, uint32_t col, bool filter, plan_ref *out)
{
    if (filter) return sparql_expr_copy(lower, arg, out);
    return sparql_expr(lower, PLAN_EXPR_COLUMN, 0, col, 0, out);
}

/* The symbol of a column of a BNODE(string) site. kind is 's' for its string, 'f' for its fresh node, and 'g' for the
 * fresh node of a filter. */
static cn_status bnode_slot(struct sparql_lower *lower, char kind, uint32_t site, plan_ref *out)
{
    char name[16];
    const int n = snprintf(name, sizeof name, "%c%u", kind, site);
    return sparql_sym_get(lower->syms, SPARQL_SYM_BNODE, (const uint8_t *)name, (uint32_t)n, out);
}

/* BNODE(string) gives one node per distinct string in a solution. Each site therefore adds a fresh node column to the
 * pattern, and reads the node of the first earlier site whose string is the same term, or else its own. Outside a
 * filter, the strings of the sites are columns too, because sites in other expressions of the solution compare with
 * them. In the FILTER of an OPTIONAL, the node never leaves the expression: its fresh columns go on the right side,
 * which keeps the left columns where the join row has them, and the sites compare their arguments within the
 * expression. A string that is not a simple literal is an error. args holds the arguments of this expression's sites,
 * and base is the number of the first one. */
static cn_status bnode_site(struct sparql_lower *lower, struct sparql_item *left, struct sparql_item *right,
                            plan_ref ref, plan_ref args, uint32_t base, uint32_t site)
{
    const bool filter = right != nullptr;
    struct sparql_item *pattern = filter ? right : left;
    const char fresh_kind = filter ? 'g' : 'f';
    plan_ref arg = 0, fresh_key = 0, text_key = 0, fresh = 0;
    CN_TRY(sparql_list_get(lower, args, site - base, &arg));
    struct plan_project project = {.keep_input = 1};
    if (!filter) {
        CN_TRY(bnode_slot(lower, 's', site, &text_key));
        CN_TRY(plan_list_append(lower->arena, &project.items, arg));
        CN_TRY(plan_list_append(lower->arena, &pattern->b, text_key));
        pattern->n++;
    }
    CN_TRY(bnode_slot(lower, fresh_kind, site, &fresh_key));
    CN_TRY(sparql_call(lower, left->offset, "BNODE", 5, 0, &fresh));
    CN_TRY(plan_list_append(lower->arena, &project.items, fresh));
    CN_TRY(plan_list_append(lower->arena, &pattern->b, fresh_key));
    const uint32_t own = pattern->n++, text_col = own - 1, offset = filter ? left->n : 0;
    pattern->flags &= (uint8_t)~ITEM_UNIT;
    CN_TRY(sparql_node(lower, PLAN_OP_PROJECT, pattern->a, &project, sizeof project, &pattern->a));
    plan_ref value = 0, here = 0, again = 0, plain = 0, simple = 0, gone = 0;
    CN_TRY(sparql_expr(lower, PLAN_EXPR_COLUMN, 0, offset + own, 0, &value));
    const val_ref no = {.tag = FMT_TAG_FALSE}, unbound_value = {.tag = FMT_TAG_UNBOUND};
    // Goes from the last earlier site to the first, so that the first one with the same string wins.
    for (uint32_t earlier = site; earlier-- > (filter ? base : 0);) {
        plan_ref there = 0, same = 0, never = 0, test = 0, node_of = 0, key = 0;
        uint32_t there_col = SPARQL_COLS_NONE, node_col = SPARQL_COLS_NONE;
        CN_TRY(bnode_slot(lower, fresh_kind, earlier, &key));
        CN_TRY(sparql_column(lower, pattern->b, key, &node_col));
        if (filter) {
            CN_TRY(sparql_list_get(lower, args, earlier - base, &there));
            CN_TRY(sparql_expr_copy(lower, there, &there));
        } else {
            CN_TRY(bnode_slot(lower, 's', earlier, &key));
            CN_TRY(sparql_column(lower, pattern->b, key, &there_col));
            if (there_col == SPARQL_COLS_NONE) return CN_ERR_INTERNAL;
            CN_TRY(sparql_expr(lower, PLAN_EXPR_COLUMN, 0, there_col, 0, &there));
        }
        if (node_col == SPARQL_COLS_NONE) return CN_ERR_INTERNAL;
        CN_TRY(bnode_text(lower, arg, text_col, filter, &here));
        CN_TRY(bnode_call_of(lower, "SAMETERM", here, there, 0, &same));
        CN_TRY(sparql_const(lower, &no, &never));
        CN_TRY(bnode_call_of(lower, "COALESCE", same, never, 0, &test));
        CN_TRY(sparql_expr(lower, PLAN_EXPR_COLUMN, 0, offset + node_col, 0, &node_of));
        CN_TRY(bnode_call_of(lower, "IF", test, node_of, value, &value));
    }
    CN_TRY(bnode_text(lower, arg, text_col, filter, &here));
    CN_TRY(bnode_text(lower, arg, text_col, filter, &again));
    CN_TRY(bnode_call_of(lower, "STR", again, 0, 0, &plain));
    CN_TRY(bnode_call_of(lower, "SAMETERM", here, plain, 0, &simple));
    CN_TRY(sparql_const(lower, &unbound_value, &gone));
    CN_TRY(bnode_call_of(lower, "IF", simple, value, gone, &value));
    struct plan_expr node;
    CN_TRY(sparql_expr_read(lower, value, &node));
    return sparql_expr_write(lower, ref, &node);
}

static cn_status bnode_columns(struct sparql_lower *lower, struct sparql_item *left, struct sparql_item *right,
                               plan_ref nodes)
{
    uint64_t count = 0;
    CN_TRY(sparql_list_count(lower, nodes, &count));
    if (count == 0) return CN_OK;
    plan_ref keys = 0, sites = 0, args = 0;
    for (uint64_t i = 0; i < count; i++) {
        plan_ref ref = 0, arg = 0;
        struct plan_expr node;
        CN_TRY(sparql_list_get(lower, nodes, i, &ref));
        CN_TRY(sparql_expr_read(lower, ref, &node));
        if (node.child_count == 0) {
            CN_TRY(plan_list_append(lower->arena, &keys, node.arg));
            continue;
        }
        CN_TRY(plan_list_get(lower->arena, node.children, 0, &arg));
        CN_TRY(plan_list_append(lower->arena, &sites, ref));
        CN_TRY(plan_list_append(lower->arena, &args, arg));
    }
    if (keys != 0) {
        // The labels of a template: only in a CONSTRUCT, never in a filter.
        if (right != nullptr) return CN_ERR_INTERNAL;
        CN_TRY(sparql_bnode_columns(lower, left, keys));
        for (uint64_t i = 0; i < count; i++) {
            plan_ref ref = 0;
            struct plan_expr node;
            uint32_t col = SPARQL_COLS_NONE;
            CN_TRY(sparql_list_get(lower, nodes, i, &ref));
            CN_TRY(sparql_expr_read(lower, ref, &node));
            if (node.child_count != 0) continue;
            CN_TRY(sparql_column(lower, left->b, node.arg, &col));
            if (col == SPARQL_COLS_NONE) return CN_ERR_INTERNAL;
            node = (struct plan_expr){.kind = PLAN_EXPR_COLUMN, .arg = col, .type = node.type};
            CN_TRY(sparql_expr_write(lower, ref, &node));
        }
    }
    uint64_t n_sites = 0;
    CN_TRY(sparql_list_count(lower, sites, &n_sites));
    if (n_sites == 0) return CN_OK;
    // The sites placed earlier in this pattern; their fresh columns are already there.
    const struct sparql_item *pattern = right != nullptr ? right : left;
    uint32_t base = 0, col = 0;
    for (;; base++) {
        plan_ref key = 0;
        CN_TRY(bnode_slot(lower, right != nullptr ? 'g' : 'f', base, &key));
        CN_TRY(sparql_column(lower, pattern->b, key, &col));
        if (col == SPARQL_COLS_NONE) break;
    }
    for (uint32_t i = 0; i < n_sites; i++) {
        plan_ref ref = 0;
        CN_TRY(sparql_list_get(lower, sites, i, &ref));
        CN_TRY(bnode_site(lower, left, right, ref, args, base, base + i));
    }
    return CN_OK;
}

/* Rewrites the marked nodes of expr in place. With right set, variables come from the row of a join, with the left
 * columns first. EXISTS nodes are placed after the walk, because placing one lowers a join that also uses the scratch
 * stack. Blank node columns are added after the walk as well. */
static cn_status place(struct sparql_lower *lower, struct sparql_item *left, struct sparql_item *right, plan_ref expr,
                       plan_ref *out)
{
    *out = expr;
    plan_ref pending = 0, bnodes = 0;
    CN_TRY(pc_stack_push(&lower->scratch, &expr));
    plan_ref ref = 0;
    cn_status status = CN_OK;
    while (status == CN_OK && pc_stack_pop(&lower->scratch, &ref) == CN_OK) {
        struct plan_expr node;
        status = sparql_expr_read(lower, ref, &node);
        if (status != CN_OK) break;
        if (node.flags & EXPR_VAR) {
            uint32_t column = SPARQL_COLS_NONE, other = SPARQL_COLS_NONE;
            plan_ref sym = node.arg;
            status = sparql_column(lower, left->b, sym, &column);
            if (status == CN_OK && right != nullptr) status = sparql_column(lower, right->b, sym, &other);
            if (status != CN_OK) break;
            if (column != SPARQL_COLS_NONE && other != SPARQL_COLS_NONE) {
                // A shared variable may be unbound on either side of an unbound-compatible join.
                plan_ref args = 0, left_col = 0, right_col = 0, call = 0;
                status = sparql_expr(lower, PLAN_EXPR_COLUMN, 0, column, 0, &left_col);
                if (status == CN_OK) status = sparql_expr(lower, PLAN_EXPR_COLUMN, 0, left->n + other, 0, &right_col);
                if (status == CN_OK) status = plan_list_append(lower->arena, &args, left_col);
                if (status == CN_OK) status = plan_list_append(lower->arena, &args, right_col);
                if (status == CN_OK) status = sparql_call(lower, 0, "COALESCE", 8, args, &call);
                if (status == CN_OK) status = sparql_expr_read(lower, call, &node);
            } else if (column != SPARQL_COLS_NONE || other != SPARQL_COLS_NONE) {
                node.arg = column != SPARQL_COLS_NONE ? column : left->n + other;
                node.flags &= (uint16_t)~PLAN_EXPR_FLAGS_FRONTEND;
            } else {
                status = unbound(lower, &node);
            }
        } else if (node.flags & EXPR_AGG) {
            struct sparql_agg agg;
            status = sparql_rec_read(lower, node.arg, &agg, sizeof agg);
            if (status == CN_OK && agg.col == SPARQL_COLS_NONE) status = CN_ERR_INTERNAL;
            node.arg = agg.col;
            node.flags &= (uint16_t)~PLAN_EXPR_FLAGS_FRONTEND;
        } else if (node.flags & EXPR_EXISTS) {
            if (right != nullptr) {
                status = CN_ERR_INTERNAL; // such an OPTIONAL is lowered as an Apply (pattern.c)
                break;
            }
            status = plan_list_append(lower->arena, &pending, ref);
            continue;
        } else if (node.flags & EXPR_BNODE) {
            status = plan_list_append(lower->arena, &bnodes, ref);
            plan_ref child = 0;
            if (status == CN_OK && node.child_count == 1)
                status = plan_list_get(lower->arena, node.children, 0, &child);
            if (status == CN_OK && child != 0) status = pc_stack_push(&lower->scratch, &child);
            continue;
        } else {
            for (uint32_t i = 0; i < node.child_count && status == CN_OK; i++) {
                plan_ref child = 0;
                status = plan_list_get(lower->arena, node.children, i, &child);
                if (status == CN_OK) status = pc_stack_push(&lower->scratch, &child);
            }
        }
        if (status == CN_OK) status = sparql_expr_write(lower, ref, &node);
    }
    while (pc_stack_pop(&lower->scratch, &ref) == CN_OK) {
    }
    CN_TRY(status);
    CN_TRY(bnode_columns(lower, left, right, bnodes));
    uint64_t count = 0;
    CN_TRY(sparql_list_count(lower, pending, &count));
    for (uint64_t i = 0; i < count; i++) {
        struct plan_expr node;
        uint32_t col = 0;
        CN_TRY(sparql_list_get(lower, pending, i, &ref));
        CN_TRY(sparql_expr_read(lower, ref, &node));
        CN_TRY(place_exists(lower, left, &node, &col));
        node = (struct plan_expr){.kind = PLAN_EXPR_COLUMN, .arg = col, .type = node.type};
        CN_TRY(sparql_expr_write(lower, ref, &node));
    }
    return CN_OK;
}

cn_status sparql_place(struct sparql_lower *lower, struct sparql_item *pattern, plan_ref expr, plan_ref *out)
{
    return place(lower, pattern, nullptr, expr, out);
}

cn_status sparql_place_pair(struct sparql_lower *lower, const struct sparql_item *left, struct sparql_item *right,
                            plan_ref expr, plan_ref *out)
{
    struct sparql_item copy = *left;
    return place(lower, &copy, right, expr, out);
}

cn_status sparql_aggs_find(struct sparql_lower *lower, plan_ref expr, plan_ref *list)
{
    if (expr == 0) return CN_OK;
    CN_TRY(pc_stack_push(&lower->scratch, &expr));
    plan_ref ref = 0;
    cn_status status = CN_OK;
    while (status == CN_OK && pc_stack_pop(&lower->scratch, &ref) == CN_OK) {
        struct plan_expr node;
        status = sparql_expr_read(lower, ref, &node);
        if (status != CN_OK) break;
        if (node.flags & EXPR_AGG) {
            uint32_t seen = SPARQL_COLS_NONE;
            status = sparql_column(lower, *list, node.arg, &seen);
            if (status == CN_OK && seen == SPARQL_COLS_NONE) status = plan_list_append(lower->arena, list, node.arg);
            continue;
        }
        for (uint32_t i = 0; i < node.child_count && status == CN_OK && !(node.flags & EXPR_EXISTS); i++) {
            plan_ref child = 0;
            status = plan_list_get(lower->arena, node.children, i, &child);
            if (status == CN_OK) status = pc_stack_push(&lower->scratch, &child);
        }
    }
    while (pc_stack_pop(&lower->scratch, &ref) == CN_OK) {
    }
    return status;
}

cn_status sparql_has_exists(struct sparql_lower *lower, plan_ref expr, bool *out)
{
    *out = false;
    if (expr == 0) return CN_OK;
    CN_TRY(pc_stack_push(&lower->scratch, &expr));
    plan_ref ref = 0;
    cn_status status = CN_OK;
    while (status == CN_OK && !*out && pc_stack_pop(&lower->scratch, &ref) == CN_OK) {
        struct plan_expr node;
        status = sparql_expr_read(lower, ref, &node);
        if (status == CN_OK && (node.flags & EXPR_EXISTS)) *out = true;
        for (uint32_t i = 0; i < node.child_count && status == CN_OK && !*out; i++) {
            plan_ref child = 0;
            status = plan_list_get(lower->arena, node.children, i, &child);
            if (status == CN_OK) status = pc_stack_push(&lower->scratch, &child);
        }
    }
    while (pc_stack_pop(&lower->scratch, &ref) == CN_OK) {
    }
    return status;
}
