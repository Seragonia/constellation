/* Expressions that bind their own variables (list comprehensions, quantifiers, reduce) and map projections. Each
 * variable is a LOCAL at the nesting depth of its construct, in a binder scope of its own. */
#include "cy_bind.h"

enum : uint8_t { S_ENTER = 0, S_INIT, S_LIST, S_WHERE, S_BODY, S_SELECTOR };

static cn_status deliver(struct cy_bind *bind, plan_ref expr, struct cy_type type, uint32_t flags)
{
    bind->value = (struct cy_val){.expr = expr, .type = type, .flags = flags};
    return cy_done(bind);
}

/* The outermost comprehension holding inline subqueries waits for its Project, beside an aggregate as a grouping key.
 */
static cn_status hoist(struct cy_bind *bind, plan_ref *out)
{
    bool hoisted = false;
    CN_TRY(cy_inline_hoist(bind, out, &hoisted));
    if (hoisted && bind->ctx.mode == CY_MODE_AGG_ITEM && bind->ctx.in_agg == 0) CN_TRY(cy_extra_key(bind, out));
    return CN_OK;
}

static uint32_t merged(uint32_t acc, uint32_t child)
{
    return (acc & child & CY_V_CONST) | ((acc | child) & (CY_V_AGG | CY_V_NONDET));
}

static cn_status push_child(struct cy_bind *bind, struct cy_bind_frame *frame, uint64_t index, uint8_t state,
                            uint16_t flags)
{
    plan_ref child = 0;
    CN_TRY(cy_child(bind, &frame->node, index, &child));
    frame->state = state;
    return cy_push_expr(bind, child, flags);
}

/* Opens the scope of the construct and declares its variable (and reduce's accumulator) at the next depth. */
static cn_status open_locals(struct cy_bind *bind, struct cy_bind_frame *frame, uint64_t var_index, uint32_t elem)
{
    plan_ref var_ref = 0;
    struct lang_ast var_ast;
    CN_TRY(bind_scope_push(bind->binder));
    uint32_t depth = bind->ctx.locals++;
    if (frame->node.kind == CY_AST_REDUCE) {
        plan_ref acc_ref = 0;
        struct lang_ast acc_ast;
        CN_TRY(cy_child(bind, &frame->node, 0, &acc_ref));
        CN_TRY(cy_ast(bind, acc_ref, &acc_ast));
        struct cy_var acc = {.type = {CY_ANY, 0},
                             .col = depth,
                             .ctx_id = bind->ctx.id,
                             .kind = BIND_KIND_VALUE,
                             .flags = CY_VAR_LOCAL | CY_VAR_ACCUMULATOR};
        plan_ref name = 0;
        CN_TRY(cy_name(bind, &acc_ast, 0, &name));
        CN_TRY(cy_declare_name(bind, name, &acc, acc_ast.offset));
    }
    CN_TRY(cy_child(bind, &frame->node, var_index, &var_ref));
    CN_TRY(cy_ast(bind, var_ref, &var_ast));
    struct cy_var var = {.type = {elem != 0 ? elem : CY_ANY, 0},
                         .col = depth,
                         .ctx_id = bind->ctx.id,
                         .kind = BIND_KIND_VALUE,
                         .flags = CY_VAR_LOCAL};
    plan_ref name = 0;
    CN_TRY(cy_name(bind, &var_ast, 0, &name));
    return cy_declare_name(bind, name, &var, var_ast.offset);
}

static cn_status close_locals(struct cy_bind *bind)
{
    bind->ctx.locals--;
    return bind_scope_pop(bind->binder);
}

static uint8_t quantifier_op(uint16_t keyword)
{
    switch (keyword) {
    case CY_KW_ALL: return PLAN_QUANT_ALL;
    case CY_KW_ANY: return PLAN_QUANT_ANY;
    case CY_KW_NONE: return PLAN_QUANT_NONE;
    default: return PLAN_QUANT_SINGLE;
    }
}

/* [x IN list WHERE p | e], all(x IN list WHERE p): the list, then the filter and the mapping inside the scope. */
static cn_status comprehension_step(struct cy_bind *bind, struct cy_bind_frame *frame)
{
    struct cy_val got = bind->value;
    bool quantifier = frame->node.kind == CY_AST_QUANTIFIER;
    plan_ref out = 0;
    switch (frame->state) {
    case S_ENTER: frame->vflags = CY_V_CONST; return push_child(bind, frame, 1, S_LIST, 0);
    case S_LIST:
        if (cy_type_known(got.type) && !(got.type.tags & (CY_BIT(FMT_TAG_LIST) | CY_NULL)))
            return cy_fail(bind, CN_ERR_SEMANTIC, CY_DETAIL_INVALID_ARGUMENT_TYPE, frame->node.offset,
                           "IN takes a list");
        frame->keep[0] = got.expr;
        frame->vflags = merged(frame->vflags, got.flags);
        CN_TRY(open_locals(bind, frame, 0, got.type.elem));
        return push_child(bind, frame, 2, S_WHERE, CY_EF_PREDICATE);
    case S_WHERE:
        frame->keep[1] = got.expr;
        frame->vflags = merged(frame->vflags, got.flags);
        if (quantifier) break;
        return push_child(bind, frame, 3, S_BODY, 0);
    default:
        frame->keep[2] = got.expr;
        frame->vflags = merged(frame->vflags, got.flags);
        frame->type = got.type;
        break;
    }
    CN_TRY(close_locals(bind));
    if (quantifier) {
        CN_TRY(
            cy_expr2(bind, PLAN_EXPR_QUANTIFIER, quantifier_op(frame->node.op), frame->keep[0], frame->keep[1], &out));
        CN_TRY(hoist(bind, &out));
        return deliver(bind, out, (struct cy_type){CY_BOOL | CY_NULL, 0}, frame->vflags);
    }
    CN_TRY(cy_expr_new(bind, PLAN_EXPR_COMPREHENSION, PLAN_COMPREHEND_LIST, 0, 0, &out));
    for (uint32_t i = 0; i < 3; i++) CN_TRY(cy_expr_add(bind, out, frame->keep[i]));
    uint32_t elem = frame->keep[2] != 0 && cy_type_known(frame->type) ? frame->type.tags : 0;
    CN_TRY(hoist(bind, &out));
    return deliver(bind, out, (struct cy_type){CY_BIT(FMT_TAG_LIST), elem}, frame->vflags);
}

/* reduce(acc = init, x IN list | e) */
static cn_status reduce_step(struct cy_bind *bind, struct cy_bind_frame *frame)
{
    struct cy_val got = bind->value;
    plan_ref out = 0;
    switch (frame->state) {
    case S_ENTER: frame->vflags = CY_V_CONST; return push_child(bind, frame, 1, S_INIT, 0);
    case S_INIT:
        frame->keep[0] = got.expr;
        frame->vflags = merged(frame->vflags, got.flags);
        return push_child(bind, frame, 3, S_LIST, 0);
    case S_LIST:
        frame->keep[1] = got.expr;
        frame->vflags = merged(frame->vflags, got.flags);
        CN_TRY(open_locals(bind, frame, 2, got.type.elem));
        return push_child(bind, frame, 4, S_BODY, 0);
    default: break;
    }
    frame->vflags = merged(frame->vflags, got.flags);
    CN_TRY(close_locals(bind));
    CN_TRY(cy_expr_new(bind, PLAN_EXPR_COMPREHENSION, PLAN_COMPREHEND_REDUCE, 0, 0, &out));
    CN_TRY(cy_expr_add(bind, out, frame->keep[0]));
    CN_TRY(cy_expr_add(bind, out, frame->keep[1]));
    CN_TRY(cy_expr_add(bind, out, 0));
    CN_TRY(cy_expr_add(bind, out, got.expr));
    CN_TRY(hoist(bind, &out));
    return deliver(bind, out, (struct cy_type){CY_ANY, 0}, frame->vflags);
}

/* One map entry of key's name and value. */
static cn_status map_entry(struct cy_bind *bind, plan_ref map, const struct lang_ast *key, plan_ref value)
{
    plan_ref name = 0, entry = 0;
    CN_TRY(cy_name(bind, key, FMT_NAME_PROPERTY, &name));
    CN_TRY(cy_expr_new(bind, PLAN_EXPR_PROP, 0, PLAN_ID_ANY, name, &entry));
    CN_TRY(cy_expr_add(bind, entry, value));
    return cy_expr_add(bind, map, entry);
}

/* A selector that needs no expression frame: .key, .* or a variable. */
static cn_status selector_direct(struct cy_bind *bind, struct cy_bind_frame *frame, const struct lang_ast *sel)
{
    plan_ref key_ref = 0, value = 0, name = 0;
    struct lang_ast key;
    CN_TRY(cy_child(bind, sel, 0, &key_ref));
    CN_TRY(cy_ast(bind, key_ref, &key));
    if (sel->op == CY_P_STAR) {
        frame->extra = 1;
        return CN_OK;
    }
    if (sel->op == CY_P_DOT) {
        CN_TRY(cy_name(bind, &key, FMT_NAME_PROPERTY, &name));
        CN_TRY(cy_prop(bind, frame->keep[0], name, &value));
        return map_entry(bind, frame->out, &key, value);
    }
    struct cy_var var;
    bool found = false;
    CN_TRY(cy_lookup(bind, &key, &var, &found));
    if (!found)
        return cy_fail(bind, CN_ERR_SEMANTIC, LANG_DETAIL_UNDEFINED_VARIABLE, key.offset, "variable not defined");
    CN_TRY(cy_var_expr(bind, &var, &value));
    return map_entry(bind, frame->out, &key, value);
}

/* subject { .key, key: value, variable, .* }: a map of the entries, null when the subject is; with .* the subject's
 * properties come first, through a registry call. */
static cn_status projection_step(struct cy_bind *bind, struct cy_bind_frame *frame)
{
    struct cy_val got = bind->value;
    if (frame->state == S_ENTER) {
        CN_TRY(cy_expr_new(bind, PLAN_EXPR_MAP, 0, 0, 0, &frame->out));
        frame->extra = 0;
        return push_child(bind, frame, 0, S_LIST, 0);
    }
    if (frame->state == S_LIST) {
        uint32_t allowed = CY_BIT(FMT_TAG_MAP) | CY_ENTITY | CY_NULL;
        if (cy_type_known(got.type) && !(got.type.tags & allowed))
            return cy_fail(bind, CN_ERR_SEMANTIC, CY_DETAIL_INVALID_ARGUMENT_TYPE, frame->node.offset,
                           "a map projection takes a map, a node or a relationship");
        frame->keep[0] = got.expr;
        frame->index = 1;
    } else {
        plan_ref sel_ref = 0, key_ref = 0;
        struct lang_ast sel, key;
        CN_TRY(cy_child(bind, &frame->node, frame->index, &sel_ref));
        CN_TRY(cy_ast(bind, sel_ref, &sel));
        CN_TRY(cy_child(bind, &sel, 0, &key_ref));
        CN_TRY(cy_ast(bind, key_ref, &key));
        CN_TRY(map_entry(bind, frame->out, &key, got.expr));
        frame->index++;
    }
    for (; frame->index < frame->count; frame->index++) {
        plan_ref sel_ref = 0;
        struct lang_ast sel;
        CN_TRY(cy_child(bind, &frame->node, frame->index, &sel_ref));
        CN_TRY(cy_ast(bind, sel_ref, &sel));
        if (sel.op == CY_P_COLON) {
            plan_ref value = 0;
            CN_TRY(cy_child(bind, &sel, 1, &value));
            frame->state = S_SELECTOR;
            return cy_push_expr(bind, value, 0);
        }
        CN_TRY(selector_direct(bind, frame, &sel));
    }
    plan_ref result = frame->out, test = 0, null_value = 0, out = 0;
    if (frame->extra) {
        plan_ref args[2] = {frame->keep[0], frame->out};
        CN_TRY(cy_call(bind, frame->node.offset, "map_project_all", args, 2, true, &result));
    }
    val_ref null_val = {.tag = FMT_TAG_NULL};
    CN_TRY(cy_expr2(bind, PLAN_EXPR_IS_NULL, 0, frame->keep[0], 0, &test));
    CN_TRY(cy_const(bind, frame->node.offset, &null_val, &null_value));
    CN_TRY(cy_expr_new(bind, PLAN_EXPR_CASE, PLAN_CASE_SEARCHED, 0, 0, &out));
    CN_TRY(cy_expr_add(bind, out, test));
    CN_TRY(cy_expr_add(bind, out, null_value));
    CN_TRY(cy_expr_add(bind, out, result));
    return deliver(bind, out, (struct cy_type){CY_BIT(FMT_TAG_MAP) | CY_NULL, 0}, 0);
}

cn_status cy_scoped_step(struct cy_bind *bind)
{
    struct cy_bind_frame *frame = &bind->top;
    switch (frame->node.kind) {
    case CY_AST_REDUCE: return reduce_step(bind, frame);
    case CY_AST_MAP_PROJECTION: return projection_step(bind, frame);
    default: return comprehension_step(bind, frame);
    }
}
