/* Expressions: each syntax node is a frame that asks for its children one at a time and builds its plan expression
 * from what they deliver, with the value types the compile-time checks need. Aggregates, projection names and
 * subqueries follow the plan context's mode. */
#include "cy_bind.h"

#include "bt.h"

#include <stdio.h>
#include <string.h>

enum : uint32_t { CALLEE_MAX = 256 };

/* Expression frame states. */
enum : uint8_t { X_ENTER = 0, X_CHILD, X_NEXT, X_SUBPLAN };

/* Call frame flags beside CY_EF_PREDICATE. */
enum : uint16_t { X_AGGREGATE = 0x100, X_EXISTS = 0x200 };

/* Built-in functions that the binder checks or treats separately: aggregates, rand(), argument kinds and result
 * types. */
struct known_func {
    const char *name;
    uint8_t aggregate;
    uint8_t nondet;
    uint8_t pad[2];
    uint32_t arg0; /* the tags the first argument may have; 0 for any */
    uint32_t result;
    uint32_t elem;
};

#define LIST_T   CY_BIT(FMT_TAG_LIST)
#define MAP_T    CY_BIT(FMT_TAG_MAP)
#define INT_T    CY_BIT(FMT_TAG_INTEGER)
#define FLOAT_T  CY_BIT(FMT_TAG_FLOAT)
#define STRING_T CY_BIT(FMT_TAG_STRING)
#define NODE_T   CY_BIT(FMT_TAG_NODE)
#define REL_T    CY_BIT(FMT_TAG_RELATIONSHIP)
#define PATH_T   CY_BIT(FMT_TAG_PATH)

static const struct known_func known_funcs[] = {
    {"avg", 1, 0, {0}, 0, CY_ANY, 0},
    {"collect", 1, 0, {0}, 0, LIST_T, 0},
    {"count", 1, 0, {0}, 0, INT_T, 0},
    {"endnode", 0, 0, {0}, REL_T | CY_NULL, NODE_T | CY_NULL, 0},
    {"id", 0, 0, {0}, CY_ENTITY | CY_NULL, INT_T | CY_NULL, 0},
    {"keys", 0, 0, {0}, MAP_T | CY_ENTITY | CY_NULL, LIST_T | CY_NULL, STRING_T},
    {"labels", 0, 0, {0}, NODE_T | CY_NULL, LIST_T | CY_NULL, STRING_T},
    {"length", 0, 0, {0}, PATH_T | STRING_T | LIST_T | CY_NULL, INT_T | CY_NULL, 0},
    {"max", 1, 0, {0}, 0, CY_ANY, 0},
    {"min", 1, 0, {0}, 0, CY_ANY, 0},
    {"nodes", 0, 0, {0}, PATH_T | CY_NULL, LIST_T | CY_NULL, NODE_T},
    {"percentile_cont", 1, 0, {0}, 0, FLOAT_T | CY_NULL, 0},
    {"percentile_disc", 1, 0, {0}, 0, CY_ANY, 0},
    {"percentilecont", 1, 0, {0}, 0, FLOAT_T | CY_NULL, 0},
    {"percentiledisc", 1, 0, {0}, 0, CY_ANY, 0},
    {"properties", 0, 0, {0}, MAP_T | CY_ENTITY | CY_NULL, MAP_T | CY_NULL, 0},
    {"rand", 0, 1, {0}, 0, FLOAT_T, 0},
    {"range", 0, 0, {0}, 0, LIST_T | CY_NULL, INT_T},
    {"relationships", 0, 0, {0}, PATH_T | CY_NULL, LIST_T | CY_NULL, REL_T},
    {"size", 0, 0, {0}, LIST_T | STRING_T | CY_NULL, INT_T | CY_NULL, 0},
    {"startnode", 0, 0, {0}, REL_T | CY_NULL, NODE_T | CY_NULL, 0},
    {"stdev", 1, 0, {0}, 0, FLOAT_T, 0},
    {"stdevp", 1, 0, {0}, 0, FLOAT_T, 0},
    {"sum", 1, 0, {0}, 0, CY_ANY, 0},
    {"tostring", 0, 0, {0}, 0, STRING_T | CY_NULL, 0},
    {"type", 0, 0, {0}, REL_T | CY_NULL, STRING_T | CY_NULL, 0},
};

static const struct known_func *known_find(const char *lower)
{
    for (size_t i = 0; i < sizeof known_funcs / sizeof known_funcs[0]; i++)
        if (strcmp(known_funcs[i].name, lower) == 0) return &known_funcs[i];
    return nullptr;
}

bool cy_type_known(struct cy_type type)
{
    return type.tags != CY_ANY && type.tags != 0;
}

static struct cy_type type_of(uint32_t tags, uint32_t elem)
{
    return (struct cy_type){tags, elem};
}

/* Delivering */

static cn_status deliver(struct cy_bind *bind, plan_ref expr, struct cy_type type, uint32_t flags)
{
    if (expr != 0 && cy_type_known(type)) {
        struct plan_expr record;
        CN_TRY(cy_read(bind, expr, &record, sizeof record));
        record.type.tags = type.tags;
        // The item type of a list, which UNWIND gives to its column.
        const struct plan_type element = {.tags = type.elem};
        if (cy_type_known((struct cy_type){type.elem, 0}))
            CN_TRY(cy_new(bind, &element, sizeof element, &record.type.element));
        CN_TRY(cy_write(bind, expr, &record, sizeof record));
    }
    bind->value = (struct cy_val){.expr = expr, .type = type, .flags = flags};
    return cy_done(bind);
}

static cn_status fail_type(struct cy_bind *bind, uint64_t pos, const char *message)
{
    return cy_fail(bind, CN_ERR_SEMANTIC, CY_DETAIL_INVALID_ARGUMENT_TYPE, pos, message);
}

/* Whether a known type can never be one of allowed. */
static bool type_excludes(struct cy_type type, uint32_t allowed)
{
    return cy_type_known(type) && (type.tags & allowed) == 0;
}

static uint32_t merge_flags(uint32_t acc, uint32_t child)
{
    uint32_t keep = acc & child & CY_V_CONST;
    return keep | ((acc | child) & (CY_V_AGG | CY_V_NONDET));
}

/* Leaves */

/* The token a literal was made from. */
static struct lang_token literal_token(const struct lang_ast *node)
{
    return (struct lang_token){.kind = (uint16_t)(node->token >> 16),
                               .flags = (uint16_t)node->token,
                               .offset = node->offset,
                               .len = node->len};
}

/* A string near or past the inline limit. val builds it, so a large one becomes a temp large value that the statement
 * counts and that is freed with it. */
static cn_status large_string(struct cy_bind *bind, const struct lang_ast *node, uint64_t len, plan_ref *out)
{
    struct lang_token token = literal_token(node);
    if (bind->lobs == nullptr)
        return cy_fail(bind, CN_ERR_UNSUPPORTED, CY_DETAIL_NOT_SUPPORTED, node->offset,
                       "a string of this length needs a statement to hold it");
    struct val_builder builder = {0};
    uint8_t piece[1024];
    cn_status status = val_builder_init(&builder, bind->run, FMT_TAG_STRING);
    for (uint64_t off = 0; status == CN_OK && off < len;) {
        uint32_t got = 0;
        status = lang_token_text_at(bind->parser->scanner, &token, off, piece, sizeof piece, &got);
        if (status == CN_OK && got == 0) status = CN_ERR_IO;
        if (status == CN_OK) status = val_builder_append(&builder, (cn_slice){piece, got});
        off += got;
    }
    if (status != CN_OK) {
        val_builder_close(&builder);
        return status;
    }
    return cy_const_built(bind, node->offset, &builder, len, out);
}

static cn_status string_const(struct cy_bind *bind, const struct lang_ast *node, plan_ref *out)
{
    struct lang_token token = literal_token(node);
    uint64_t len = 0;
    CN_TRY(lang_token_text(bind->parser->scanner, &token, nullptr, 0, &len));
    if (len > LANG_TEXT_INLINE_MAX) return large_string(bind, node, len, out);
    plan_ref text = 0;
    uint8_t *bytes = nullptr;
    CN_TRY(plan_arena_alloc(bind->arena, len == 0 ? 1 : (uint32_t)len, &text));
    CN_TRY(plan_arena_pin(bind->arena, text, (void **)&bytes));
    cn_status status = lang_token_text(bind->parser->scanner, &token, bytes, (uint32_t)len, &len);
    val_ref value = {.tag = FMT_TAG_STRING, .u.s = {bytes, len}};
    if (status == CN_OK) status = cy_const(bind, node->offset, &value, out);
    plan_arena_unpin(bind->arena, text);
    return status;
}

/* A float literal, read without its underscores and suffix, and after a '-' when negative. */
static cn_status float_const(struct cy_bind *bind, const struct lang_ast *node, bool negative, plan_ref *out)
{
    struct lang_token token = literal_token(node);
    struct lang_digits text;
    struct base_src src;
    CN_TRY(bind_digits(bind->parser->scanner, &token, negative, &text, &src));
    val_ref value = {.tag = FMT_TAG_FLOAT};
    cn_status status = val_float_parse(&src, &value.u.f);
    if (status == CN_ERR_ARGUMENT)
        return cy_fail(bind, CN_ERR_SYNTAX, LANG_DETAIL_FLOATING_POINT_OVERFLOW, node->offset,
                       "floating point literal out of range");
    CN_TRY(status);
    return cy_const(bind, node->offset, &value, out);
}

static cn_status literal(struct cy_bind *bind, const struct lang_ast *node, bool negative)
{
    plan_ref out = 0;
    val_ref value = {.tag = FMT_TAG_NULL};
    struct lang_token token = literal_token(node);
    uint32_t tags = 0;
    if (node->op == CY_KW_TRUE || node->op == CY_KW_FALSE || node->op == CY_KW_NULL) {
        value.tag = node->op == CY_KW_TRUE ? FMT_TAG_TRUE : node->op == CY_KW_FALSE ? FMT_TAG_FALSE : FMT_TAG_NULL;
        tags = node->op == CY_KW_NULL ? CY_NULL : CY_BOOL;
        CN_TRY(cy_const(bind, node->offset, &value, &out));
    } else if (token.kind == LANG_TOK_STRING) {
        tags = STRING_T;
        CN_TRY(string_const(bind, node, &out));
    } else if (token.kind == LANG_TOK_INTEGER) {
        tags = INT_T;
        CN_TRY(bind_integer(bind->parser->scanner, &token, negative, &value.u.i));
        value.tag = FMT_TAG_INTEGER;
        CN_TRY(cy_const(bind, node->offset, &value, &out));
    } else {
        tags = FLOAT_T;
        CN_TRY(float_const(bind, node, negative, &out));
    }
    return deliver(bind, out, type_of(tags, 0), CY_V_CONST);
}

/* A parameter: its index in order of first appearance. */
static cn_status parameter(struct cy_bind *bind, const struct lang_ast *node)
{
    plan_ref name = 0, out = 0;
    uint64_t index = 0;
    CN_TRY(cy_name(bind, node, 0, &name));
    CN_TRY(bind_name_index_find(bind->binder, &bind->param_index, &bind->params, name, &index));
    CN_TRY(cy_expr_new(bind, PLAN_EXPR_PARAM, 0, index, name, &out));
    return deliver(bind, out, type_of(CY_ANY, 0), CY_V_CONST);
}

static cn_status variable(struct cy_bind *bind, const struct lang_ast *node)
{
    struct cy_var var;
    bool found = false;
    plan_ref out = 0;
    if (bind->ctx.mode == CY_MODE_CONST)
        return cy_fail(bind, CN_ERR_SEMANTIC, CY_DETAIL_NON_CONSTANT_EXPRESSION, node->offset,
                       "SKIP and LIMIT take a constant expression");
    CN_TRY(cy_lookup(bind, node, &var, &found));
    if (!found) return cy_undefined(bind, node);
    bool local = (var.flags & CY_VAR_LOCAL) != 0;
    bool own_part = !local && var.part == bind->ctx.part;
    if (bind->ctx.mode == CY_MODE_AGG_ITEM && bind->ctx.in_agg == 0 && own_part)
        return cy_fail(bind, CN_ERR_SEMANTIC, CY_DETAIL_AMBIGUOUS_AGGREGATION, node->offset,
                       "an expression beside an aggregate uses a variable that is not a grouping key");
    if (bind->ctx.mode == CY_MODE_ORDER && own_part)
        return cy_fail(bind, CN_ERR_SEMANTIC, LANG_DETAIL_UNDEFINED_VARIABLE, node->offset,
                       "after DISTINCT or an aggregation, ORDER BY sees only the projected variables");
    if (local && var.ctx_id != bind->ctx.id) return CN_ERR_INTERNAL; // an inline subquery imports the locals it reads
    CN_TRY(cy_var_expr(bind, &var, &out));
    return deliver(bind, out, var.type, 0);
}

/* Projection names: in an item that aggregates, a grouping key stands for its column; in ORDER BY after DISTINCT or an
 * aggregation, any item does. */
static cn_status match_item(struct cy_bind *bind, const struct cy_bind_frame *frame, bool *matched)
{
    struct cy_proj proj;
    *matched = false;
    uint8_t mode = bind->ctx.mode;
    if (bind->ctx.proj == 0 || bind->ctx.in_agg != 0 || bind->ctx.locals != 0 ||
        (mode != CY_MODE_AGG_ITEM && mode != CY_MODE_ORDER))
        return CN_OK;
    CN_TRY(cy_read(bind, bind->ctx.proj, &proj, sizeof proj));
    for (uint64_t i = 0; i < proj.n_items; i++) {
        uint64_t item = 0, kind = 0;
        struct lang_ast node;
        bool equal = false;
        CN_TRY(cy_get(bind, proj.items, i, &item));
        CN_TRY(cy_get(bind, proj.kinds, i, &kind));
        if (mode == CY_MODE_AGG_ITEM && !(kind & CY_ITEM_KEY)) continue;
        CN_TRY(cy_ast(bind, item, &node));
        if (node.kind != frame->node.kind || node.op != frame->node.op) continue;
        CN_TRY(cy_ast_equal(bind, item, frame->ref, &equal));
        if (!equal) continue;
        bool simple = (kind & CY_ITEM_SIMPLE) != 0, key = (kind & CY_ITEM_KEY) != 0;
        if (key && !simple && (mode == CY_MODE_AGG_ITEM || bind->ctx.sort_agg))
            return cy_fail(bind, CN_ERR_SEMANTIC, CY_DETAIL_AMBIGUOUS_AGGREGATION, frame->node.offset,
                           "an aggregate is combined with a grouping key that is not a variable or a property");
        uint32_t col = mode == CY_MODE_AGG_ITEM ? proj.base + (uint32_t)(kind >> 8) : proj.base + (uint32_t)i;
        plan_ref out = 0;
        CN_TRY(cy_column(bind, col, &out));
        *matched = true;
        return deliver(bind, out, type_of(CY_ANY, 0), 0);
    }
    return CN_OK;
}

/* Operators */

static uint8_t cmp_op(uint16_t token)
{
    switch (token) {
    case CY_P_EQ: return PLAN_CMP_EQ;
    case CY_P_NE: return PLAN_CMP_NE;
    case CY_P_LT: return PLAN_CMP_LT;
    case CY_P_LE: return PLAN_CMP_LE;
    case CY_P_GT: return PLAN_CMP_GT;
    default: return PLAN_CMP_GE;
    }
}

static uint8_t arith_op(uint16_t token)
{
    switch (token) {
    case CY_P_PLUS: return PLAN_ARITH_ADD;
    case CY_P_MINUS: return PLAN_ARITH_SUB;
    case CY_P_STAR: return PLAN_ARITH_MUL;
    case CY_P_SLASH: return PLAN_ARITH_DIV;
    case CY_P_PERCENT: return PLAN_ARITH_MOD;
    case CY_P_CARET: return PLAN_ARITH_POW;
    default: return 0;
    }
}

/* The checks on an arithmetic operand: + also takes strings and lists. */
static bool arith_bad(uint8_t oper, struct cy_type type)
{
    uint32_t allowed = CY_NUMBER | CY_NULL | CY_TEMPORAL;
    if (oper == PLAN_ARITH_ADD) allowed |= STRING_T | LIST_T;
    return type_excludes(type, allowed);
}

static struct cy_type arith_type(uint8_t oper, struct cy_type lhs, struct cy_type rhs)
{
    uint32_t both = lhs.tags | rhs.tags;
    if (!cy_type_known(lhs) || !cy_type_known(rhs)) return type_of(CY_ANY, 0);
    if ((both & ~(INT_T | CY_NULL)) == 0 && oper != PLAN_ARITH_POW) return type_of(both, 0);
    if ((both & ~(CY_NUMBER | CY_NULL)) == 0)
        return type_of(oper == PLAN_ARITH_POW ? FLOAT_T | (both & CY_NULL) : both, 0);
    return type_of(CY_ANY, 0);
}

static cn_status unary_enter(struct cy_bind *bind, struct cy_bind_frame *frame)
{
    plan_ref child = 0;
    struct lang_ast node;
    CN_TRY(cy_child(bind, &frame->node, 0, &child));
    CN_TRY(cy_ast(bind, child, &node));
    uint16_t kind = (uint16_t)(node.token >> 16);
    if (frame->node.op == CY_P_MINUS && node.kind == LANG_AST_LITERAL && node.op == 0 &&
        (kind == LANG_TOK_INTEGER || kind == LANG_TOK_FLOAT))
        return literal(bind, &node, true);
    frame->state = X_CHILD;
    return cy_push_expr(bind, child, frame->node.op == CY_KW_NOT ? frame->flags & CY_EF_PREDICATE : 0);
}

static cn_status unary_done(struct cy_bind *bind, struct cy_bind_frame *frame)
{
    struct cy_val got = bind->value;
    plan_ref out = 0;
    uint16_t oper = frame->node.op;
    uint64_t pos = frame->node.offset;
    if (oper == CY_KW_NOT) {
        if (type_excludes(got.type, CY_BOOL | CY_NULL)) return fail_type(bind, pos, "NOT takes a boolean");
        CN_TRY(cy_expr2(bind, PLAN_EXPR_NOT, 0, got.expr, 0, &out));
        return deliver(bind, out, type_of(CY_BOOL | CY_NULL, 0), merge_flags(got.flags, got.flags));
    }
    if (oper == CY_KW_IS_NULL || oper == CY_KW_IS_NOT_NULL) {
        CN_TRY(cy_expr2(bind, PLAN_EXPR_IS_NULL, oper == CY_KW_IS_NOT_NULL ? 1 : 0, got.expr, 0, &out));
        return deliver(bind, out, type_of(CY_BOOL, 0), merge_flags(got.flags, got.flags));
    }
    if (arith_bad(PLAN_ARITH_NEG, got.type)) return fail_type(bind, pos, "a sign takes a number");
    if (oper == CY_P_PLUS) return deliver(bind, got.expr, got.type, got.flags);
    CN_TRY(cy_expr2(bind, PLAN_EXPR_ARITH, PLAN_ARITH_NEG, got.expr, 0, &out));
    return deliver(bind, out, got.type, merge_flags(got.flags, got.flags));
}

/* STARTS WITH, ENDS WITH, CONTAINS and =~ have no plan expression kind, so they are registry calls. */
static const char *predicate_func(uint16_t oper)
{
    switch (oper) {
    case CY_KW_STARTS_WITH: return "starts_with";
    case CY_KW_ENDS_WITH: return "ends_with";
    case CY_KW_CONTAINS: return "contains";
    case CY_P_REGEX: return "regex_match";
    default: return nullptr;
    }
}

static cn_status binary_done(struct cy_bind *bind, struct cy_bind_frame *frame, struct cy_val rhs)
{
    struct cy_type lhs_type = frame->type;
    plan_ref lhs = frame->keep[0], out = 0;
    uint16_t oper = frame->node.op;
    uint64_t pos = frame->node.offset;
    uint32_t flags = merge_flags(frame->vflags, rhs.flags);
    if (oper == CY_KW_AND || oper == CY_KW_OR || oper == CY_KW_XOR) {
        if (type_excludes(lhs_type, CY_BOOL | CY_NULL) || type_excludes(rhs.type, CY_BOOL | CY_NULL))
            return fail_type(bind, pos, "AND, OR and XOR take booleans");
        uint8_t kind = oper == CY_KW_AND ? PLAN_EXPR_AND : oper == CY_KW_OR ? PLAN_EXPR_OR : PLAN_EXPR_XOR;
        CN_TRY(cy_expr2(bind, kind, 0, lhs, rhs.expr, &out));
        return deliver(bind, out, type_of(CY_BOOL | CY_NULL, 0), flags);
    }
    if (oper == CY_KW_IN) {
        if (type_excludes(rhs.type, LIST_T | CY_NULL)) return fail_type(bind, pos, "IN takes a list");
        CN_TRY(cy_expr2(bind, PLAN_EXPR_IN, 0, lhs, rhs.expr, &out));
        return deliver(bind, out, type_of(CY_BOOL | CY_NULL, 0), flags);
    }
    const char *name = predicate_func(oper);
    if (name != nullptr) {
        plan_ref args[2] = {lhs, rhs.expr};
        CN_TRY(cy_call(bind, pos, name, args, 2, &out));
        return deliver(bind, out, type_of(CY_BOOL | CY_NULL, 0), flags & ~CY_V_CONST);
    }
    uint8_t arith = arith_op(oper);
    bool appends = arith == PLAN_ARITH_ADD && (!type_excludes(lhs_type, LIST_T) || !type_excludes(rhs.type, LIST_T));
    if (!appends && (arith_bad(arith, lhs_type) || arith_bad(arith, rhs.type)))
        return fail_type(bind, pos, "this arithmetic operator does not take these values");
    CN_TRY(cy_expr2(bind, PLAN_EXPR_ARITH, arith, lhs, rhs.expr, &out));
    return deliver(bind, out, arith_type(arith, lhs_type, rhs.type), flags);
}

/* a < b <= c: each pair is compared, the middle operands are shared, and the comparisons are joined with AND. */
static cn_status chain_operand(struct cy_bind *bind, struct cy_bind_frame *frame, struct cy_val got)
{
    if (frame->index > 0) {
        plan_ref operator_ref = 0, cmp = 0;
        struct lang_ast oper;
        CN_TRY(cy_child(bind, &frame->node, frame->index - 1, &operator_ref));
        CN_TRY(cy_ast(bind, operator_ref, &oper));
        CN_TRY(cy_expr2(bind, PLAN_EXPR_COMPARE, cmp_op(oper.op), frame->keep[0], got.expr, &cmp));
        CN_TRY(cy_and(bind, frame->out, cmp, &frame->out));
    }
    frame->keep[0] = got.expr;
    return CN_OK;
}

/* Calls */

/* The text of the callee, up to cap bytes, in lower case when lower is set. */
static cn_status callee(struct cy_bind *bind, const struct lang_ast *call, char *text, uint32_t cap, bool lower,
                        uint32_t *len)
{
    static const char *const forms[] = {"ltrim",         "rtrim",          "btrim",         "normalize",
                                        "normalize:nfd", "normalize:nfkc", "normalize:nfkd"};
    uint32_t n = 0;
    uint64_t want = call->len < cap - 1 ? call->len : cap - 1;
    CN_TRY(lang_scan_read(bind->parser->scanner, call->offset, (uint8_t *)text, (uint32_t)want, &n));
    text[n] = 0;
    const char *alias = bind->gql ? cy_gql_alias(text, n) : nullptr;
    if (call->op >= CY_CALL_LTRIM && call->op <= CY_CALL_NFKD) alias = forms[call->op - CY_CALL_LTRIM];
    if (alias != nullptr && strlen(alias) < cap) {
        n = (uint32_t)strlen(alias);
        memcpy(text, alias, n + 1);
    }
    for (uint32_t i = 0; lower && i < n; i++)
        if (text[i] >= 'A' && text[i] <= 'Z') text[i] = (char)(text[i] + 32);
    *len = n;
    return CN_OK;
}

/* Where an aggregate may be used: in an item of a projection, or in ORDER BY after a projection that aggregates. */
static cn_status agg_allowed(struct cy_bind *bind, uint64_t pos)
{
    struct cy_proj proj = {0};
    if (bind->ctx.proj != 0) CN_TRY(cy_read(bind, bind->ctx.proj, &proj, sizeof proj));
    if (bind->ctx.in_agg != 0)
        return cy_fail(bind, CN_ERR_SEMANTIC, CY_DETAIL_NESTED_AGGREGATION, pos, "an aggregate inside an aggregate");
    bool here = bind->ctx.mode == CY_MODE_AGG_ITEM || (bind->ctx.mode == CY_MODE_ORDER && proj.aggregating);
    if (!here || bind->ctx.locals != 0)
        return cy_fail(bind, CN_ERR_SEMANTIC, CY_DETAIL_INVALID_AGGREGATION, pos, "an aggregate is not allowed here");
    return CN_OK;
}

/* Whether the call is an aggregate: a built-in one, found by its lower-case name, or else a registered one with its
 * name and number of arguments (a host aggregate). */
static cn_status call_aggregates(struct cy_bind *bind, const struct lang_ast *call, const struct known_func *known,
                                 bool *out)
{
    *out = known != nullptr && known->aggregate;
    if (known != nullptr || bind->binder->funcs == nullptr) return CN_OK;
    char name[CALLEE_MAX];
    uint32_t len = 0;
    uint64_t argc = 0;
    plan_ref copy = 0;
    CN_TRY(callee(bind, call, name, sizeof name, false, &len));
    CN_TRY(cy_count(bind, call, &argc));
    CN_TRY(plan_arena_alloc(bind->arena, len == 0 ? 1 : len, &copy));
    CN_TRY(cy_write(bind, copy, name, len));
    const struct lang_name key = {.len = len, .u.inline_bytes = copy};
    const struct func_entry *entry = nullptr;
    uint32_t id = 0;
    const cn_status status = bind_func_lookup(bind->binder, CN_LANG_OPENCYPHER, &key, (uint32_t)argc, &entry, &id);
    if (status == CN_ERR_NOT_FOUND) return CN_OK;
    CN_TRY(status);
    *out = entry->kind == FUNC_AGGREGATE || entry->kind == FUNC_AGGREGATE_COLLECTING;
    return CN_OK;
}

static cn_status call_enter(struct cy_bind *bind, struct cy_bind_frame *frame)
{
    char name[CALLEE_MAX];
    uint32_t len = 0;
    plan_ref first = 0;
    struct lang_ast arg;
    CN_TRY(callee(bind, &frame->node, name, sizeof name, true, &len));
    const struct known_func *known = known_find(name);
    CN_TRY(cy_child(bind, &frame->node, 0, &first));
    CN_TRY(cy_ast(bind, first, &arg));
    bool star = arg.kind == CY_AST_COUNT_STAR;
    frame->extra = known != nullptr ? (uint32_t)(known - known_funcs) + 1 : 0;
    frame->vflags = CY_V_CONST;
    frame->type = type_of(CY_ANY, 0);
    bool aggregate = false;
    CN_TRY(call_aggregates(bind, &frame->node, known, &aggregate));
    if (aggregate) {
        CN_TRY(agg_allowed(bind, frame->node.offset));
        bind->ctx.in_agg++;
        frame->flags |= X_AGGREGATE;
    }
    if (strcmp(name, "exists") == 0) frame->flags |= X_EXISTS;
    frame->keep[0] = 0;
    frame->state = X_NEXT;
    frame->index = star ? (uint32_t)frame->count : 0;
    return CN_OK;
}

/* The registry entry for the name of the call, or a recorded miss. */
static cn_status func_id(struct cy_bind *bind, const struct lang_ast *call, uint32_t argc, uint32_t *id)
{
    char name[CALLEE_MAX];
    uint32_t len = 0;
    const struct func_entry *entry = nullptr;
    *id = UINT32_MAX;
    CN_TRY(callee(bind, call, name, sizeof name, false, &len));
    if (bind->binder->funcs != nullptr) {
        plan_ref copy = 0;
        CN_TRY(plan_arena_alloc(bind->arena, len == 0 ? 1 : len, &copy));
        CN_TRY(cy_write(bind, copy, name, len));
        struct lang_name key = {.len = len, .u.inline_bytes = copy};
        cn_status status = bind_func_lookup(bind->binder, CN_LANG_OPENCYPHER, &key, argc, &entry, id);
        if (status != CN_ERR_NOT_FOUND) return status;
    }
    char message[CALLEE_MAX + 64];
    (void)snprintf(message, sizeof message, "unknown function %s with %u arguments", name, argc);
    return cy_miss_function(bind, call->offset, message, (const uint8_t *)name, len);
}

/* The column of an aggregate. In an item, it comes after the grouping keys in the output of the Aggregate. In ORDER BY,
 * it is a hidden column after the items, unless an item already is this aggregate. */
static cn_status agg_done(struct cy_bind *bind, struct cy_bind_frame *frame, uint32_t argc)
{
    struct cy_proj proj;
    plan_ref item = 0, out = 0;
    uint64_t pos = frame->node.offset;
    bind->ctx.in_agg--;
    if (frame->vflags & CY_V_NONDET)
        return cy_fail(bind, CN_ERR_SEMANTIC, CY_DETAIL_NON_CONSTANT_EXPRESSION, pos,
                       "an aggregate of a non-deterministic expression");
    char name[CALLEE_MAX];
    uint32_t len = 0;
    CN_TRY(callee(bind, &frame->node, name, sizeof name, false, &len));
    CN_TRY(cy_agg_item(bind, pos, (const uint8_t *)name, len, frame->keep[0], argc,
                       (frame->node.flags & CY_FLAG_DISTINCT) != 0, &item));
    CN_TRY(cy_read(bind, bind->ctx.proj, &proj, sizeof proj));
    uint64_t n_aggs = 0, n_hidden = 0;
    CN_TRY(plan_list_count(bind->arena, proj.aggs, &n_aggs));
    CN_TRY(cy_append(bind, &proj.aggs, item));
    uint32_t col = proj.base + proj.n_keys + (uint32_t)n_aggs;
    if (bind->ctx.mode == CY_MODE_ORDER) {
        CN_TRY(plan_list_count(bind->arena, proj.hidden, &n_hidden));
        CN_TRY(cy_append(bind, &proj.hidden, n_aggs));
        col = proj.base + (uint32_t)proj.n_items + (uint32_t)n_hidden;
    }
    CN_TRY(cy_write(bind, bind->ctx.proj, &proj, sizeof proj));
    CN_TRY(cy_column(bind, col, &out));
    const uint32_t result = frame->extra != 0 ? known_funcs[frame->extra - 1].result : CY_ANY;
    return deliver(bind, out, type_of(result, 0), CY_V_AGG);
}

static cn_status call_done(struct cy_bind *bind, struct cy_bind_frame *frame)
{
    uint64_t argc = 0;
    plan_ref out = 0;
    CN_TRY(plan_list_count(bind->arena, frame->keep[0], &argc));
    const struct known_func *known = frame->extra != 0 ? &known_funcs[frame->extra - 1] : nullptr;
    if (frame->flags & X_AGGREGATE) return agg_done(bind, frame, (uint32_t)argc);
    if ((frame->flags & X_EXISTS) && argc == 1) {
        if (frame->keep[1] & CY_V_PATTERN) return deliver(bind, frame->out, type_of(CY_BOOL, 0), 0);
        plan_ref arg = 0;
        CN_TRY(cy_get(bind, frame->keep[0], 0, &arg));
        CN_TRY(cy_expr2(bind, PLAN_EXPR_IS_NULL, 1, arg, 0, &out));
        return deliver(bind, out, type_of(CY_BOOL, 0), frame->vflags);
    }
    uint32_t id = 0;
    CN_TRY(func_id(bind, &frame->node, (uint32_t)argc, &id));
    CN_TRY(cy_expr_new(bind, PLAN_EXPR_CALL, 0, id, 0, &out));
    for (uint64_t i = 0; i < argc; i++) {
        plan_ref arg = 0;
        CN_TRY(cy_get(bind, frame->keep[0], i, &arg));
        CN_TRY(cy_expr_add(bind, out, arg));
    }
    uint32_t flags = frame->vflags;
    if (known != nullptr && known->nondet) flags = (flags & ~CY_V_CONST) | CY_V_NONDET;
    struct cy_type type = known != nullptr ? type_of(known->result, known->elem) : type_of(CY_ANY, 0);
    bind->ctx.reads = 1;
    return deliver(bind, out, type, flags);
}

static cn_status call_arg(struct cy_bind *bind, struct cy_bind_frame *frame, struct cy_val got)
{
    const struct known_func *known = frame->extra != 0 ? &known_funcs[frame->extra - 1] : nullptr;
    if (frame->index == 0 && known != nullptr && known->arg0 != 0 && type_excludes(got.type, known->arg0))
        return fail_type(bind, frame->node.offset, "the function does not take an argument of this type");
    if (frame->index == 0) {
        frame->out = got.expr;
        frame->keep[1] = got.flags;
    }
    frame->vflags = merge_flags(frame->vflags, got.flags);
    return cy_append(bind, &frame->keep[0], got.expr);
}

/* Lists, maps, label tests, CASE */

static cn_status map_value(struct cy_bind *bind, struct cy_bind_frame *frame, struct cy_val got)
{
    plan_ref key = 0, name = 0, entry = 0;
    struct lang_ast key_ast;
    CN_TRY(cy_child(bind, &frame->node, frame->index - 1, &key));
    CN_TRY(cy_ast(bind, key, &key_ast));
    CN_TRY(cy_name(bind, &key_ast, FMT_NAME_PROPERTY, &name));
    CN_TRY(cy_expr_new(bind, PLAN_EXPR_PROP, 0, PLAN_ID_ANY, name, &entry));
    CN_TRY(cy_expr_add(bind, entry, got.expr));
    return cy_expr_add(bind, frame->out, entry);
}

/* CASE: the subject, then the values of each WHEN and its THEN, then ELSE, flattened into (syntax, role) lists so that
 * one loop lowers them in order. Each value of a WHEN is paired with the THEN that follows. */
enum : uint64_t { ROLE_SUBJECT = 1, ROLE_WHEN, ROLE_THEN, ROLE_ELSE };

static cn_status case_enter(struct cy_bind *bind, struct cy_bind_frame *frame)
{
    plan_ref subject = 0, last = 0;
    CN_TRY(cy_child(bind, &frame->node, 0, &subject));
    CN_TRY(cy_child(bind, &frame->node, frame->count - 1, &last));
    CN_TRY(cy_expr_new(bind, PLAN_EXPR_CASE, subject != 0 ? PLAN_CASE_SIMPLE : PLAN_CASE_SEARCHED, 0, 0, &frame->out));
    frame->keep[0] = frame->keep[1] = frame->keep[2] = 0;
    if (subject != 0) {
        CN_TRY(cy_append(bind, &frame->keep[0], subject));
        CN_TRY(cy_append(bind, &frame->keep[1], ROLE_SUBJECT));
    }
    for (uint64_t i = 1; i + 1 < frame->count; i += 2) {
        plan_ref when = 0, then = 0;
        struct lang_ast when_ast;
        uint64_t n_values = 0;
        CN_TRY(cy_child(bind, &frame->node, i, &when));
        CN_TRY(cy_child(bind, &frame->node, i + 1, &then));
        CN_TRY(cy_ast(bind, when, &when_ast));
        CN_TRY(cy_count(bind, &when_ast, &n_values));
        for (uint64_t j = 0; j < n_values; j++) {
            plan_ref value = 0;
            CN_TRY(cy_child(bind, &when_ast, j, &value));
            CN_TRY(cy_append(bind, &frame->keep[0], value));
            CN_TRY(cy_append(bind, &frame->keep[1], ROLE_WHEN));
        }
        CN_TRY(cy_append(bind, &frame->keep[0], then));
        CN_TRY(cy_append(bind, &frame->keep[1], ROLE_THEN));
    }
    if (last != 0) {
        CN_TRY(cy_append(bind, &frame->keep[0], last));
        CN_TRY(cy_append(bind, &frame->keep[1], ROLE_ELSE));
    }
    CN_TRY(plan_list_count(bind->arena, frame->keep[0], &frame->count));
    frame->type = type_of(last != 0 ? 0 : CY_NULL, 0);
    frame->vflags = CY_V_CONST;
    frame->index = 0;
    frame->state = X_NEXT;
    return CN_OK;
}

static cn_status case_value(struct cy_bind *bind, struct cy_bind_frame *frame, struct cy_val got)
{
    uint64_t role = 0;
    CN_TRY(cy_get(bind, frame->keep[1], frame->index, &role));
    frame->vflags = merge_flags(frame->vflags, got.flags);
    if (role == ROLE_WHEN) return cy_append(bind, &frame->keep[2], got.expr);
    if (role == ROLE_SUBJECT) return cy_expr_add(bind, frame->out, got.expr);
    frame->type.tags =
        cy_type_known(got.type) && frame->type.tags != CY_ANY ? frame->type.tags | got.type.tags : CY_ANY;
    if (role == ROLE_ELSE) return cy_expr_add(bind, frame->out, got.expr);
    uint64_t n_when = 0;
    CN_TRY(plan_list_count(bind->arena, frame->keep[2], &n_when));
    for (uint64_t i = 0; i < n_when; i++) {
        plan_ref when = 0;
        CN_TRY(cy_get(bind, frame->keep[2], i, &when));
        CN_TRY(cy_expr_add(bind, frame->out, when));
        CN_TRY(cy_expr_add(bind, frame->out, got.expr));
    }
    frame->keep[2] = 0;
    return CN_OK;
}

/* Generic loop: expressions and children in order. */
static bool child_is_expr(const struct cy_bind_frame *frame, uint64_t index)
{
    switch (frame->node.kind) {
    case LANG_AST_MAP: return index % 2 == 1;
    case LANG_AST_CHAIN: return index % 2 == 0;
    case LANG_AST_PROPERTY:
    case CY_AST_LABEL_TEST: return index == 0;
    default: return true;
    }
}

static cn_status absorb(struct cy_bind *bind, struct cy_bind_frame *frame, struct cy_val got)
{
    switch (frame->node.kind) {
    case LANG_AST_CALL: return call_arg(bind, frame, got);
    case LANG_AST_MAP: frame->vflags = merge_flags(frame->vflags, got.flags); return map_value(bind, frame, got);
    case LANG_AST_CHAIN: frame->vflags = merge_flags(frame->vflags, got.flags); return chain_operand(bind, frame, got);
    case CY_AST_CASE: return case_value(bind, frame, got);
    case LANG_AST_LIST:
        frame->vflags = merge_flags(frame->vflags, got.flags);
        // An item of unknown type makes the item type unknown, even when that type reads as no tags.
        frame->type.elem =
            (frame->index == 0 ? 0 : frame->type.elem) | (cy_type_known(got.type) ? got.type.tags : CY_ANY);
        return cy_expr_add(bind, frame->out, got.expr);
    default:
        frame->vflags = merge_flags(frame->vflags, got.flags);
        if (frame->index == 0) {
            frame->keep[0] = got.expr;
            frame->type = got.type;
        }
        return frame->out != 0 ? cy_expr_add(bind, frame->out, got.expr) : CN_OK;
    }
}

static cn_status property_done(struct cy_bind *bind, struct cy_bind_frame *frame)
{
    plan_ref key = 0, name = 0, out = 0;
    struct lang_ast key_ast;
    struct cy_type subject = frame->type;
    uint64_t pos = frame->node.offset;
    if (type_excludes(subject, MAP_T | CY_ENTITY | CY_NULL | CY_TEMPORAL)) {
        if (subject.tags & PATH_T) return fail_type(bind, pos, "a path has no properties");
        return cy_fail(bind, CN_ERR_TYPE, CY_DETAIL_PROPERTY_ON_VALUE, pos, "this value has no properties");
    }
    CN_TRY(cy_child(bind, &frame->node, 1, &key));
    CN_TRY(cy_ast(bind, key, &key_ast));
    CN_TRY(cy_name(bind, &key_ast, FMT_NAME_PROPERTY, &name));
    CN_TRY(cy_prop(bind, frame->keep[0], name, &out));
    return deliver(bind, out, type_of(CY_ANY, 0), frame->vflags);
}

static cn_status label_test_done(struct cy_bind *bind, struct cy_bind_frame *frame)
{
    plan_ref labels = 0, expr = 0, out = 0;
    CN_TRY(cy_child(bind, &frame->node, 1, &labels));
    bool rel = (frame->type.tags & ~CY_NULL) == REL_T;
    CN_TRY(cy_labels(bind, labels, rel ? FMT_NAME_RTYPE : FMT_NAME_LABEL, &expr));
    CN_TRY(cy_expr2(bind, PLAN_EXPR_HAS_LABELS, 0, frame->keep[0], expr, &out));
    bind->ctx.reads = 1;
    return deliver(bind, out, type_of(CY_BOOL | CY_NULL, 0), frame->vflags & ~CY_V_CONST);
}

/* x IS [NOT] :: T: a registry call on the value and on the codes of the type, given as a string constant. */
static cn_status type_test_done(struct cy_bind *bind, struct cy_bind_frame *frame)
{
    struct val_builder builder = {0};
    plan_ref codes = 0, out = 0;
    uint64_t count = 0;
    uint8_t piece[256];
    uint32_t used = 0;
    CN_TRY(plan_list_count(bind->arena, (plan_ref)frame->node.token, &count));
    cn_status status = val_builder_init(&builder, bind->run, FMT_TAG_STRING);
    for (uint64_t i = 0; status == CN_OK && i < count; i++) {
        plan_ref code = 0;
        status = cy_get(bind, (plan_ref)frame->node.token, i, &code);
        piece[used++] = (uint8_t)code;
        if (status == CN_OK && (used == sizeof piece || i + 1 == count)) {
            status = val_builder_append(&builder, (cn_slice){piece, used});
            used = 0;
        }
    }
    if (status != CN_OK) {
        val_builder_close(&builder);
        return status;
    }
    CN_TRY(cy_const_built(bind, frame->node.offset, &builder, count, &codes));
    plan_ref args[2] = {frame->keep[0], codes};
    CN_TRY(cy_call(bind, frame->node.offset, "type:is", args, 2, &out));
    if (frame->node.op == CY_KW_NOT) CN_TRY(cy_expr2(bind, PLAN_EXPR_NOT, 0, out, 0, &out));
    return deliver(bind, out, type_of(CY_BOOL, 0), frame->vflags);
}

/* Builds the node once all its expression children have arrived. */
static cn_status finish(struct cy_bind *bind, struct cy_bind_frame *frame)
{
    switch (frame->node.kind) {
    case CY_AST_TYPE_TEST: return type_test_done(bind, frame);
    case LANG_AST_LIST: return deliver(bind, frame->out, type_of(LIST_T, frame->type.elem), frame->vflags);
    case LANG_AST_MAP: return deliver(bind, frame->out, type_of(MAP_T, 0), frame->vflags);
    case LANG_AST_CHAIN: return deliver(bind, frame->out, type_of(CY_BOOL | CY_NULL, 0), frame->vflags);
    case LANG_AST_CALL: return call_done(bind, frame);
    case LANG_AST_PROPERTY: return property_done(bind, frame);
    case CY_AST_LABEL_TEST: return label_test_done(bind, frame);
    case CY_AST_CASE: return deliver(bind, frame->out, frame->type, frame->vflags);
    case LANG_AST_INDEX:
    case LANG_AST_SLICE: {
        bind->ctx.reads = 1;
        uint32_t elem = frame->type.elem;
        struct cy_type type = frame->node.kind == LANG_AST_SLICE ? frame->type : type_of(elem ? elem : CY_ANY, 0);
        return deliver(bind, frame->out, type, frame->vflags);
    }
    default: return cy_fail(bind, CN_ERR_INTERNAL, 0, frame->node.offset, "unexpected expression node");
    }
}

/* Requests the next expression child or finishes. */
static cn_status next_child(struct cy_bind *bind, struct cy_bind_frame *frame)
{
    while (frame->index < frame->count && !child_is_expr(frame, frame->index)) frame->index++;
    if (frame->index >= frame->count) return finish(bind, frame);
    plan_ref child = 0;
    if (frame->node.kind == CY_AST_CASE)
        CN_TRY(cy_get(bind, frame->keep[0], frame->index, &child));
    else
        CN_TRY(cy_child(bind, &frame->node, frame->index, &child));
    uint16_t flags =
        frame->node.kind == LANG_AST_CALL && frame->index == 0 && (frame->flags & X_EXISTS) ? CY_EF_PREDICATE : 0;
    frame->state = X_CHILD;
    if (frame->node.kind == CY_AST_CASE) {
        uint64_t role = 0;
        struct plan_expr expr;
        CN_TRY(cy_get(bind, frame->keep[1], frame->index, &role));
        CN_TRY(cy_read(bind, frame->out, &expr, sizeof expr));
        if (role == ROLE_WHEN && expr.op == PLAN_CASE_SEARCHED) flags = CY_EF_PREDICATE;
    }
    return cy_push_expr(bind, child, flags);
}

static cn_status generic_enter(struct cy_bind *bind, struct cy_bind_frame *frame)
{
    uint8_t kind = 0;
    switch (frame->node.kind) {
    case LANG_AST_LIST: kind = PLAN_EXPR_LIST; break;
    case LANG_AST_MAP: kind = PLAN_EXPR_MAP; break;
    case LANG_AST_INDEX: kind = PLAN_EXPR_INDEX; break;
    case LANG_AST_SLICE: kind = PLAN_EXPR_SLICE; break;
    default: break;
    }
    frame->out = 0;
    if (kind != 0) CN_TRY(cy_expr_new(bind, kind, 0, 0, 0, &frame->out));
    frame->vflags = CY_V_CONST;
    frame->type = type_of(CY_ANY, 0);
    frame->index = 0;
    frame->state = X_NEXT;
    return CN_OK;
}

/* Binary nodes: AND, OR and XOR pass on the predicate position, and the first operand waits in keep[0]. */
static cn_status binary_step(struct cy_bind *bind, struct cy_bind_frame *frame)
{
    uint16_t oper = frame->node.op;
    uint16_t flags = (oper == CY_KW_AND || oper == CY_KW_OR || oper == CY_KW_XOR) ? frame->flags & CY_EF_PREDICATE : 0;
    plan_ref child = 0;
    if (frame->state == X_ENTER) {
        frame->state = X_CHILD;
        CN_TRY(cy_child(bind, &frame->node, 0, &child));
        return cy_push_expr(bind, child, flags);
    }
    if (frame->index == 0) {
        frame->keep[0] = bind->value.expr;
        frame->type = bind->value.type;
        frame->vflags = bind->value.flags;
        frame->index = 1;
        CN_TRY(cy_child(bind, &frame->node, 1, &child));
        return cy_push_expr(bind, child, flags);
    }
    return binary_done(bind, frame, bind->value);
}

/* The extra field of a subquery frame: what the watch it sets checks once the body is bound, and whether the subquery
 * runs inline. */
enum : uint32_t {
    SUB_PLAIN = 0,
    SUB_BESIDE_AGG,
    SUB_AFTER_GROUPING,
    SUB_WATCH = 3,
    SUB_INLINE = 4,
    SUB_PATH = 8,
    SUB_PATHS = 16
};

/* The comprehension variables of this context that are read under root, as (name, cy_var) pairs in bind->imports. */
static cn_status imports_of(struct cy_bind *bind, plan_ref root)
{
    struct pc_stack todo;
    uint32_t watching = bind->watch.hi;
    bind->imports = 0;
    bind->watch.hi = 0; // a lookup here is not a read
    CN_TRY(pc_stack_open(&todo, bind->run, sizeof root));
    cn_status status = pc_stack_push(&todo, &root);
    plan_ref ref = 0;
    while (status == CN_OK && (status = pc_stack_pop(&todo, &ref)) == CN_OK) {
        struct lang_ast node;
        struct cy_var var = {0};
        uint64_t count = 0;
        bool found = false, seen = false;
        status = cy_ast(bind, ref, &node);
        if (status == CN_OK && node.kind == LANG_AST_VARIABLE) status = cy_lookup(bind, &node, &var, &found);
        // In a search's tests, the row ends before the search, so the variable of a later search also comes in as a
        // value.
        found = found && var.ctx_id == bind->ctx.id &&
                ((var.flags & CY_VAR_LOCAL) || (bind->ctx.search_tests && var.col >= bind->ctx.n_cols));
        uint64_t n_imports = 0;
        if (status == CN_OK && found) status = plan_list_count(bind->arena, bind->imports, &n_imports);
        for (uint64_t i = 1; status == CN_OK && found && i < n_imports && !seen; i += 2) {
            uint64_t have = 0;
            struct cy_var other = {0};
            status = cy_get(bind, bind->imports, i, &have);
            if (status == CN_OK) status = cy_read(bind, have, &other, sizeof other);
            seen = status == CN_OK && other.col == var.col && other.flags == var.flags;
        }
        if (status == CN_OK && found && !seen) {
            plan_ref name = 0, record = 0;
            status = cy_name(bind, &node, 0, &name);
            if (status == CN_OK) status = cy_new(bind, &var, sizeof var, &record);
            if (status == CN_OK) status = cy_append(bind, &bind->imports, name);
            if (status == CN_OK) status = cy_append(bind, &bind->imports, record);
        }
        if (status == CN_OK) status = cy_count(bind, &node, &count);
        for (uint64_t i = 0; status == CN_OK && i < count; i++) {
            plan_ref child = 0;
            status = plan_list_get(bind->arena, node.children, i, &child);
            if (status == CN_OK && child != 0) status = pc_stack_push(&todo, &child);
        }
    }
    pc_stack_close(&todo);
    bind->watch.hi = watching;
    return status == CN_EOF ? CN_OK : status;
}

/* Beside an aggregate, a subquery runs before the grouping, as one more key, so it may read only the grouping keys of
 * its part. In ORDER BY after DISTINCT or an aggregation, it runs after the projection, which keeps no other variable.
 * A subquery that reads a comprehension variable, or that is in the test of a path search, runs inline at each
 * evaluation, with those variables as Argument columns. */
/* The selector keyword of shortestPath(...) or allShortestPaths(...), whose pattern is a single path with a selector; 0
 * for any other pattern. */
static cn_status shortest_keyword(struct cy_bind *bind, const struct lang_ast *node, uint16_t *keyword)
{
    plan_ref ref = 0;
    struct lang_ast ast;
    *keyword = 0;
    CN_TRY(cy_child(bind, node, 0, &ref));
    CN_TRY(cy_ast(bind, ref, &ast));
    CN_TRY(cy_child(bind, &ast, 0, &ref));
    CN_TRY(cy_ast(bind, ref, &ast));
    if (ast.kind != CY_AST_PATH) return CN_OK;
    CN_TRY(cy_child(bind, &ast, 1, &ref));
    CN_TRY(cy_ast(bind, ref, &ast));
    *keyword = ref != 0 ? ast.op : 0;
    return CN_OK;
}

static cn_status subquery_enter(struct cy_bind *bind, struct cy_bind_frame *frame)
{
    uint64_t pos = frame->node.offset;
    uint16_t shortest = 0;
    if (frame->node.kind == CY_AST_SUBQUERY && frame->node.op == 0 && !(frame->flags & CY_EF_PREDICATE)) {
        CN_TRY(shortest_keyword(bind, &frame->node, &shortest));
        if (shortest == 0)
            return cy_fail(bind, CN_ERR_SYNTAX, CY_DETAIL_UNEXPECTED_SYNTAX, pos, "a pattern is not a value here");
    }
    frame->extra = bind->ctx.mode == CY_MODE_AGG_ITEM && bind->ctx.in_agg == 0 ? SUB_BESIDE_AGG
                   : bind->ctx.mode == CY_MODE_ORDER                           ? SUB_AFTER_GROUPING
                                                                               : SUB_PLAIN;
    bind->imports = 0;
    if (bind->ctx.locals != 0) CN_TRY(imports_of(bind, frame->ref));
    frame->keep[1] = bind->imports;
    if (bind->imports != 0 || bind->ctx.search_tests) frame->extra |= SUB_INLINE;
    if (shortest != 0) frame->extra |= shortest == CY_KW_ALL ? SUB_PATHS : SUB_PATH; // the paths, collected
    if (frame->extra & SUB_WATCH) CN_TRY(cy_watch_begin(bind, 0, UINT32_MAX, &frame->keep[0]));
    frame->state = X_SUBPLAN;
    return cy_push(bind, CY_F_SUBPLAN, frame->ref, shortest != 0 ? CY_PF_VALUE : 0);
}

/* Whether col holds a grouping key that is a variable. */
static cn_status key_variable(struct cy_bind *bind, const struct cy_proj *proj, uint32_t col, bool *found)
{
    *found = false;
    for (uint64_t i = 0; i < proj->n_items && !*found; i++) {
        uint64_t kind = 0;
        plan_ref item = 0, star = 0;
        struct cy_var var = {0};
        struct lang_ast node;
        bool bound = false;
        CN_TRY(cy_get(bind, proj->kinds, i, &kind));
        CN_TRY(cy_get(bind, proj->items, i, &item));
        CN_TRY(cy_get(bind, proj->star, i, &star));
        if (!(kind & CY_ITEM_KEY)) continue;
        if (star != 0) {
            CN_TRY(cy_read(bind, star, &var, sizeof var));
            bound = true;
        } else {
            CN_TRY(cy_ast(bind, item, &node));
            if (node.kind == LANG_AST_VARIABLE) CN_TRY(cy_lookup(bind, &node, &var, &bound));
        }
        *found = bound && !(var.flags & CY_VAR_LOCAL) && var.col == col;
    }
    return CN_OK;
}

/* Beside an aggregate, a subquery may read only those grouping keys that are variables. */
static cn_status keys_only(struct cy_bind *bind, uint64_t pos, plan_ref hits)
{
    struct cy_proj proj;
    uint64_t count = 0;
    CN_TRY(cy_read(bind, bind->ctx.proj, &proj, sizeof proj));
    CN_TRY(plan_list_count(bind->arena, hits, &count));
    for (uint64_t i = 0; i < count; i++) {
        uint64_t hit = 0;
        bool key = false;
        CN_TRY(cy_get(bind, hits, i, &hit));
        CN_TRY(key_variable(bind, &proj, (uint32_t)hit, &key));
        if (!key)
            return cy_fail(bind, CN_ERR_SEMANTIC, CY_DETAIL_AMBIGUOUS_AGGREGATION, pos,
                           "a subquery beside an aggregate uses a variable that is not a grouping key");
    }
    return CN_OK;
}

cn_status cy_extra_key(struct cy_bind *bind, plan_ref *out)
{
    struct cy_proj proj;
    uint64_t used = 0;
    CN_TRY(cy_read(bind, bind->ctx.proj, &proj, sizeof proj));
    CN_TRY(plan_list_count(bind->arena, proj.extra_keys, &used));
    if (used >= proj.n_extra) return CN_ERR_INTERNAL; // proj_classify counted every subquery beside an aggregate
    CN_TRY(cy_append(bind, &proj.extra_keys, *out));
    CN_TRY(cy_write(bind, bind->ctx.proj, &proj, sizeof proj));
    return cy_column(bind, proj.base + proj.n_keys - proj.n_extra + (uint32_t)used, out);
}

/* The values of the comprehension variables that an inline subquery imports, in the order of its Argument columns. */
static cn_status import_values(struct cy_bind *bind, plan_ref imports, plan_ref *values)
{
    uint64_t count = 0;
    *values = 0;
    CN_TRY(plan_list_count(bind->arena, imports, &count));
    for (uint64_t i = 1; i < count; i += 2) {
        uint64_t record = 0;
        struct cy_var var;
        plan_ref value = 0;
        CN_TRY(cy_get(bind, imports, i, &record));
        CN_TRY(cy_read(bind, record, &var, sizeof var));
        CN_TRY(cy_var_expr(bind, &var, &value));
        CN_TRY(cy_append(bind, values, value));
    }
    return CN_OK;
}

static cn_status subquery_done(struct cy_bind *bind, const struct cy_bind_frame *frame)
{
    struct cy_val got = bind->value;
    plan_ref out = 0, hits = 0;
    uint8_t oper = (uint8_t)got.col;
    uint32_t watch = frame->extra & SUB_WATCH;
    if (watch != SUB_PLAIN) CN_TRY(cy_watch_end(bind, frame->keep[0], &hits));
    if (watch == SUB_AFTER_GROUPING && hits != 0)
        return cy_fail(bind, CN_ERR_SEMANTIC, LANG_DETAIL_UNDEFINED_VARIABLE, frame->node.offset,
                       "after DISTINCT or an aggregation, ORDER BY sees only the projected variables");
    if (watch == SUB_BESIDE_AGG) CN_TRY(keys_only(bind, frame->node.offset, hits));
    if (frame->extra & SUB_INLINE) {
        plan_ref values = 0;
        CN_TRY(import_values(bind, frame->keep[1], &values));
        CN_TRY(cy_inline_add(bind, got.expr, oper, values, &out));
    } else {
        CN_TRY(cy_sub_add(bind, got.expr, oper, &out));
        if (watch == SUB_BESIDE_AGG) CN_TRY(cy_extra_key(bind, &out));
    }
    if (frame->extra & SUB_PATHS) return deliver(bind, out, type_of(LIST_T, PATH_T), 0);
    if (frame->extra & SUB_PATH) { // shortestPath: the one path, or null
        plan_ref list = out;
        CN_TRY(cy_call(bind, frame->node.offset, "head", &list, 1, &out));
        return deliver(bind, out, type_of(PATH_T | CY_NULL, 0), 0);
    }
    uint32_t tags = oper == PLAN_SUBQUERY_EXISTS ? CY_BOOL : oper == PLAN_SUBQUERY_COUNT ? INT_T : LIST_T;
    return deliver(bind, out, type_of(tags, 0), oper == PLAN_SUBQUERY_EXISTS && got.flags ? CY_V_PATTERN : 0);
}

cn_status cy_expr_step(struct cy_bind *bind)
{
    struct cy_bind_frame *frame = &bind->top;
    uint16_t kind = frame->node.kind;
    if (frame->ref == 0) return deliver(bind, 0, type_of(CY_ANY, 0), CY_V_CONST);
    if (frame->state == X_ENTER) {
        bool matched = false;
        CN_TRY(match_item(bind, frame, &matched));
        if (matched) return CN_OK;
    }
    switch (kind) {
    case LANG_AST_LITERAL: return literal(bind, &frame->node, false);
    case LANG_AST_PARAMETER: return parameter(bind, &frame->node);
    case LANG_AST_VARIABLE: return variable(bind, &frame->node);
    case LANG_AST_UNARY: return frame->state == X_ENTER ? unary_enter(bind, frame) : unary_done(bind, frame);
    case LANG_AST_BINARY: return binary_step(bind, frame);
    case CY_AST_SUBQUERY:
    case CY_AST_PATTERN_COMPREHENSION:
        return frame->state == X_ENTER ? subquery_enter(bind, frame) : subquery_done(bind, frame);
    case CY_AST_LIST_COMPREHENSION:
    case CY_AST_QUANTIFIER:
    case CY_AST_REDUCE:
    case CY_AST_MAP_PROJECTION: return cy_scoped_step(bind);
    default: break;
    }
    if (frame->state == X_ENTER) {
        if (kind == LANG_AST_CALL) return call_enter(bind, frame);
        if (kind == CY_AST_CASE) return case_enter(bind, frame);
        return generic_enter(bind, frame);
    }
    if (frame->state == X_CHILD) {
        CN_TRY(absorb(bind, frame, bind->value));
        frame->index++;
    }
    return next_child(bind, frame);
}

cn_status cy_check_predicate(struct cy_bind *bind, const struct cy_val *got, uint64_t pos)
{
    if (type_excludes(got->type, CY_BOOL | CY_NULL)) return fail_type(bind, pos, "a predicate must be a boolean");
    return CN_OK;
}

/* Walks expr outside the queries and patterns nested in it. It counts those and finds aggregate calls, skipping their
 * arguments when asked. */
static cn_status expr_walk(struct cy_bind *bind, plan_ref expr, bool skip_aggregates, bool *aggregate,
                           uint32_t *subqueries)
{
    struct pc_stack todo;
    if (expr == 0) return CN_OK;
    CN_TRY(pc_stack_open(&todo, bind->run, sizeof expr));
    cn_status status = pc_stack_push(&todo, &expr);
    plan_ref ref = 0;
    while (status == CN_OK && (status = pc_stack_pop(&todo, &ref)) == CN_OK) {
        struct lang_ast node;
        uint64_t count = 0;
        status = cy_ast(bind, ref, &node);
        if (status == CN_OK && (node.kind == CY_AST_SUBQUERY || node.kind == CY_AST_PATTERN_COMPREHENSION)) {
            ++*subqueries;
            continue;
        }
        if (status == CN_OK && node.kind == LANG_AST_CALL) {
            char name[CALLEE_MAX];
            uint32_t len = 0;
            status = callee(bind, &node, name, sizeof name, true, &len);
            bool found = false;
            if (status == CN_OK) status = call_aggregates(bind, &node, known_find(name), &found);
            if (found) {
                *aggregate = true;
                if (skip_aggregates) continue;
            }
        }
        if (status == CN_OK) status = cy_count(bind, &node, &count);
        for (uint64_t i = 0; status == CN_OK && i < count; i++) {
            plan_ref child = 0;
            status = plan_list_get(bind->arena, node.children, i, &child);
            if (status == CN_OK && child != 0) status = pc_stack_push(&todo, &child);
        }
    }
    pc_stack_close(&todo);
    return status == CN_EOF ? CN_OK : status;
}

cn_status cy_has_aggregate(struct cy_bind *bind, plan_ref expr, bool *found)
{
    uint32_t subqueries = 0;
    *found = false;
    return expr_walk(bind, expr, true, found, &subqueries);
}

cn_status cy_count_subqueries(struct cy_bind *bind, plan_ref root, bool outside_aggregates, uint32_t *count)
{
    bool aggregate = false;
    return expr_walk(bind, root, outside_aggregates, &aggregate, count);
}

/* Registry helpers used across files. */

cn_status cy_call(struct cy_bind *bind, uint64_t pos, const char *name, const plan_ref *args, uint32_t argc,
                  plan_ref *out)
{
    uint32_t id = UINT32_MAX;
    const struct func_entry *entry = nullptr;
    cn_status status = CN_ERR_NOT_FOUND;
    if (bind->binder->funcs != nullptr) {
        size_t len = strlen(name);
        plan_ref bytes = 0;
        CN_TRY(plan_arena_alloc(bind->arena, (uint32_t)len, &bytes));
        CN_TRY(cy_write(bind, bytes, name, (uint32_t)len));
        struct lang_name key = {.len = len, .u.inline_bytes = bytes};
        status = bind_func_lookup(bind->binder, CN_LANG_OPENCYPHER, &key, argc, &entry, &id);
        if (status != CN_OK && status != CN_ERR_NOT_FOUND) return status;
    }
    if (status == CN_ERR_NOT_FOUND) {
        char message[192];
        (void)snprintf(message, sizeof message,
                       "openCypher needs the registry function %s with %u arguments, which is not registered yet", name,
                       argc);
        CN_TRY(cy_miss(bind, CN_ERR_UNSUPPORTED, CY_DETAIL_NOT_SUPPORTED, pos, message));
    }
    CN_TRY(cy_expr_new(bind, PLAN_EXPR_CALL, 0, id, 0, out));
    for (uint32_t i = 0; i < argc; i++) CN_TRY(cy_expr_add(bind, *out, args[i]));
    return CN_OK;
}

cn_status cy_agg_item(struct cy_bind *bind, uint64_t pos, const uint8_t *name, uint32_t len, plan_ref args,
                      uint32_t argc, bool distinct, plan_ref *out)
{
    struct plan_agg_item item = {.func = UINT32_MAX, .distinct = distinct ? 1 : 0, .args = args};
    const struct func_entry *entry = nullptr;
    cn_status status = CN_ERR_NOT_FOUND;
    if (bind->binder->funcs != nullptr) {
        plan_ref copy = 0;
        CN_TRY(plan_arena_alloc(bind->arena, len == 0 ? 1 : len, &copy));
        CN_TRY(cy_write(bind, copy, name, len));
        struct lang_name key = {.len = len, .u.inline_bytes = copy};
        status = bind_func_lookup(bind->binder, CN_LANG_OPENCYPHER, &key, argc, &entry, &item.func);
        if (status != CN_OK && status != CN_ERR_NOT_FOUND) return status;
    }
    if (status == CN_ERR_NOT_FOUND) {
        char message[CALLEE_MAX + 64];
        (void)snprintf(message, sizeof message, "unknown function %.*s with %u arguments", (int)len, (const char *)name,
                       argc);
        CN_TRY(cy_miss_function(bind, pos, message, name, len));
    }
    return cy_new(bind, &item, sizeof item, out);
}
