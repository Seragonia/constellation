/* The binder's machine and shared pieces: frames, errors with their TCK names, arena records, names, variables, plan
 * contexts, plan nodes and sub-plan placement. */
#include "cy_bind.h"

#include "store.h"
#include "val.h"

#include <stdio.h>
#include <string.h>

enum : uint32_t { NAME_INLINE_BYTES = 1000, CONST_BYTES_MAX = 4000 };

/* Errors */

static const char *detail_code(uint32_t detail)
{
    switch (detail) {
    case LANG_DETAIL_INVALID_UTF8: return "SyntaxError.InvalidUnicodeCharacter";
    case LANG_DETAIL_UNEXPECTED_SYNTAX: return "SyntaxError.UnexpectedSyntax";
    case LANG_DETAIL_INVALID_NUMBER_LITERAL: return "SyntaxError.InvalidNumberLiteral";
    case LANG_DETAIL_INVALID_UNICODE_LITERAL: return "SyntaxError.InvalidUnicodeLiteral";
    case LANG_DETAIL_INTEGER_OVERFLOW: return "SyntaxError.IntegerOverflow";
    case LANG_DETAIL_FLOATING_POINT_OVERFLOW: return "SyntaxError.FloatingPointOverflow";
    case LANG_DETAIL_UNDEFINED_VARIABLE: return "SyntaxError.UndefinedVariable";
    case LANG_DETAIL_VARIABLE_ALREADY_BOUND: return "SyntaxError.VariableAlreadyBound";
    case LANG_DETAIL_VARIABLE_TYPE_CONFLICT: return "SyntaxError.VariableTypeConflict";
    case CY_DETAIL_UNKNOWN_FUNCTION: return "SyntaxError.UnknownFunction";
    case CY_DETAIL_INVALID_AGGREGATION: return "SyntaxError.InvalidAggregation";
    case CY_DETAIL_AMBIGUOUS_AGGREGATION: return "SyntaxError.AmbiguousAggregationExpression";
    case CY_DETAIL_NESTED_AGGREGATION: return "SyntaxError.NestedAggregation";
    case CY_DETAIL_NO_EXPRESSION_ALIAS: return "SyntaxError.NoExpressionAlias";
    case CY_DETAIL_COLUMN_NAME_CONFLICT: return "SyntaxError.ColumnNameConflict";
    case CY_DETAIL_DIFFERENT_COLUMNS_IN_UNION: return "SyntaxError.DifferentColumnsInUnion";
    case CY_DETAIL_INVALID_CLAUSE_COMPOSITION: return "SyntaxError.InvalidClauseComposition";
    case CY_DETAIL_NO_VARIABLES_IN_SCOPE: return "SyntaxError.NoVariablesInScope";
    case CY_DETAIL_INVALID_PARAMETER_USE: return "SyntaxError.InvalidParameterUse";
    case CY_DETAIL_INVALID_DELETE: return "SyntaxError.InvalidDelete";
    case CY_DETAIL_NO_SINGLE_RELATIONSHIP_TYPE: return "SyntaxError.NoSingleRelationshipType";
    case CY_DETAIL_REQUIRES_DIRECTED_RELATIONSHIP: return "SyntaxError.RequiresDirectedRelationship";
    case CY_DETAIL_CREATING_VAR_LENGTH: return "SyntaxError.CreatingVarLength";
    case CY_DETAIL_INVALID_ARGUMENT_TYPE: return "SyntaxError.InvalidArgumentType";
    case CY_DETAIL_PROPERTY_ON_VALUE: return "TypeError.InvalidArgumentType";
    case CY_DETAIL_NEGATIVE_INTEGER_ARGUMENT: return "SyntaxError.NegativeIntegerArgument";
    case CY_DETAIL_NON_CONSTANT_EXPRESSION: return "SyntaxError.NonConstantExpression";
    case CY_DETAIL_RELATIONSHIP_UNIQUENESS: return "SyntaxError.RelationshipUniquenessViolation";
    case CY_DETAIL_PROCEDURE_NOT_FOUND: return "ProcedureError.ProcedureNotFound";
    case CY_DETAIL_INVALID_RELATIONSHIP_PATTERN: return "SyntaxError.InvalidRelationshipPattern";
    case CY_DETAIL_UNEXPECTED_SYNTAX: return "SyntaxError.UnexpectedSyntax";
    case CY_DETAIL_INVALID_NUMBER_OF_ARGUMENTS: return "SyntaxError.InvalidNumberOfArguments";
    case CY_DETAIL_INVALID_ARGUMENT_PASSING_MODE: return "SyntaxError.InvalidArgumentPassingMode";
    default: return "";
    }
}

/* The diagnostic kind of an error the binder raises. */
static uint8_t diag_kind(cn_status code, uint32_t detail)
{
    if (code == CN_ERR_UNSUPPORTED) return CN_DIAG_UNSUPPORTED;
    if (code == CN_ERR_TYPE || detail == CY_DETAIL_INVALID_ARGUMENT_TYPE) return CN_DIAG_TYPE;
    if (detail == CY_DETAIL_INVALID_NUMBER_OF_ARGUMENTS || detail == CY_DETAIL_INVALID_ARGUMENT_PASSING_MODE)
        return CN_DIAG_ARGUMENTS;
    if (detail == LANG_DETAIL_UNDEFINED_VARIABLE || detail == CY_DETAIL_PROCEDURE_NOT_FOUND) return CN_DIAG_UNKNOWN_NAME;
    return CN_DIAG_SYNTAX;
}

static void error_fill(struct base_error *err, cn_status code, uint32_t detail, uint64_t pos, const char *message)
{
    (void)base_error_set(err, code, detail, message);
    if (err == nullptr) return;
    err->position = pos;
    err->phase = CN_PHASE_COMPILE;
    (void)snprintf(err->language_code, sizeof err->language_code, "%s", detail_code(detail));
    base_error_set_diag(err, diag_kind(code, detail), (cn_slice){0});
}


cn_status cy_fail(struct cy_bind *bind, cn_status code, uint32_t detail, uint64_t pos, const char *message)
{
    error_fill(bind->run->error, code, detail, pos, message);
    return code;
}

cn_status cy_miss(struct cy_bind *bind, cn_status code, uint32_t detail, uint64_t pos, const char *message)
{
    if (!bind->missed) error_fill(&bind->miss, code, detail, pos, message);
    bind->missed = true;
    return CN_OK;
}

cn_status cy_miss_function(struct cy_bind *bind, uint64_t pos, const char *message, const uint8_t *name, uint32_t len)
{
    if (bind->missed) return CN_OK;
    CN_TRY(cy_miss(bind, CN_ERR_SEMANTIC, CY_DETAIL_UNKNOWN_FUNCTION, pos, message));
    base_error_set_diag(&bind->miss, CN_DIAG_UNKNOWN_NAME, (cn_slice){name, len});
    lang_suggest_functions(&bind->miss, bind->binder->funcs, CN_LANG_OPENCYPHER, name, len);
    return CN_OK;
}

cn_status cy_refuse(struct cy_bind *bind, uint64_t pos, const char *message)
{
    if (!bind->refused) error_fill(&bind->refusal, CN_ERR_UNSUPPORTED, CY_DETAIL_NOT_SUPPORTED, pos, message);
    bind->refused = true;
    return CN_OK;
}

/* The TCK name of an error the parser or the core raised with a core detail. */
cn_status cy_error_code(struct base_error *err, cn_status status)
{
    if (status == CN_OK || status == LANG_YIELD || err == nullptr || err->language_code[0] != 0) return status;
    (void)snprintf(err->language_code, sizeof err->language_code, "%s", detail_code(err->detail));
    return status;
}

/* Arena records */

cn_status cy_read(struct cy_bind *bind, plan_ref ref, void *out, uint32_t bytes)
{
    void *ptr = nullptr;
    CN_TRY(plan_arena_pin(bind->arena, ref, &ptr));
    memcpy(out, ptr, bytes);
    plan_arena_unpin(bind->arena, ref);
    return CN_OK;
}

cn_status cy_write(struct cy_bind *bind, plan_ref ref, const void *source, uint32_t bytes)
{
    void *ptr = nullptr;
    CN_TRY(plan_arena_pin(bind->arena, ref, &ptr));
    memcpy(ptr, source, bytes);
    plan_arena_unpin(bind->arena, ref);
    return CN_OK;
}

cn_status cy_new(struct cy_bind *bind, const void *record, uint32_t bytes, plan_ref *out)
{
    CN_TRY(plan_arena_alloc(bind->arena, bytes, out));
    return cy_write(bind, *out, record, bytes);
}

cn_status cy_ast(struct cy_bind *bind, plan_ref ref, struct lang_ast *out)
{
    if (ref == 0) {
        *out = (struct lang_ast){0};
        return CN_OK;
    }
    return cy_read(bind, ref, out, sizeof *out);
}

cn_status cy_child(struct cy_bind *bind, const struct lang_ast *node, uint64_t index, plan_ref *out)
{
    uint64_t count = 0;
    *out = 0;
    CN_TRY(plan_list_count(bind->arena, node->children, &count));
    if (index >= count) return CN_OK;
    return plan_list_get(bind->arena, node->children, index, out);
}

cn_status cy_count(struct cy_bind *bind, const struct lang_ast *node, uint64_t *out)
{
    return plan_list_count(bind->arena, node->children, out);
}

cn_status cy_get(struct cy_bind *bind, plan_ref list, uint64_t index, uint64_t *out)
{
    return plan_list_get(bind->arena, list, index, out);
}

cn_status cy_append(struct cy_bind *bind, plan_ref *list, uint64_t item)
{
    return plan_list_append(bind->arena, list, item);
}

/* Text and names */

static struct lang_token leaf_token(const struct lang_ast *node)
{
    return (struct lang_token){.kind = (uint16_t)(node->token >> 16),
                               .flags = (uint16_t)node->token,
                               .offset = node->offset,
                               .len = node->len};
}

/* The content of a name, variable, parameter or string leaf; a keyword used as a name reads as written. */
cn_status cy_text(struct cy_bind *bind, const struct lang_ast *node, uint8_t *dst, uint32_t cap, uint64_t *len)
{
    struct lang_token token = leaf_token(node);
    if (token.kind == LANG_TOK_NAME || token.kind == LANG_TOK_QUOTED_NAME || token.kind == LANG_TOK_STRING ||
        token.kind == LANG_TOK_PARAMETER)
        return lang_token_text(bind->parser->scanner, &token, dst, cap, len);
    uint32_t n = 0;
    *len = node->len;
    if (cap == 0) return CN_OK;
    return lang_scan_read(bind->parser->scanner, node->offset, dst, node->len < cap ? (uint32_t)node->len : cap, &n);
}

cn_status cy_name_bytes(struct cy_bind *bind, const uint8_t *bytes, uint64_t len, uint8_t kind, plan_ref *out)
{
    CN_TRY(bind_name_new(bind->binder, bytes, len, out));
    struct plan_name name;
    CN_TRY(cy_read(bind, *out, &name, sizeof name));
    name.kind = kind;
    return cy_write(bind, *out, &name, sizeof name);
}

/* The text of a leaf read in pieces: a token's content, or the source text of another node. */
struct cy_src {
    struct lang_scanner *scanner;
    struct lang_token token;
    bool raw;
};

static cn_status cy_src_read(const struct base_src *src, uint64_t off, uint8_t *dst, uint32_t cap, uint32_t *n)
{
    const struct cy_src *text = src->ctx;
    if (!text->raw) return lang_token_text_at(text->scanner, &text->token, off, dst, cap, n);
    const uint32_t want = src->len - off < cap ? (uint32_t)(src->len - off) : cap;
    return lang_scan_read(text->scanner, text->token.offset + off, dst, want, n);
}

cn_status cy_name_src(struct cy_bind *bind, uint64_t offset, uint64_t len, uint8_t kind, plan_ref *out)
{
    struct cy_src text = {.scanner = bind->parser->scanner, .token = {.offset = offset, .len = len}, .raw = true};
    const struct base_src src = {.len = len, .read_at = cy_src_read, .ctx = &text};
    CN_TRY(bind_name_src(bind->binder, &src, out));
    struct plan_name name;
    CN_TRY(cy_read(bind, *out, &name, sizeof name));
    name.kind = kind;
    return cy_write(bind, *out, &name, sizeof name);
}

/* A leaf's text as a source read in pieces: a token's decoded content, or the source text of another node. */
static cn_status cy_leaf_src(struct cy_bind *bind, const struct lang_ast *node, struct cy_src *text,
                             struct base_src *src)
{
    struct lang_token token = leaf_token(node);
    const bool decoded = token.kind == LANG_TOK_NAME || token.kind == LANG_TOK_QUOTED_NAME ||
                         token.kind == LANG_TOK_STRING || token.kind == LANG_TOK_PARAMETER;
    uint64_t len = node->len;
    if (decoded) CN_TRY(lang_token_text(bind->parser->scanner, &token, nullptr, 0, &len));
    *text = (struct cy_src){.scanner = bind->parser->scanner, .token = token, .raw = !decoded};
    *src = (struct base_src){.len = len, .read_at = cy_src_read, .ctx = text};
    return CN_OK;
}

cn_status cy_graph_resolve(struct cy_bind *bind, const struct lang_ast *name, uint64_t *graph)
{
    struct cy_src source;
    struct base_src src;
    CN_TRY(cy_leaf_src(bind, name, &source, &src));
    const cn_status status = bind->txn != nullptr ? store_graph_resolve(bind->txn, &src, graph) : CN_ERR_ENTITY_NOT_FOUND;
    if (status == CN_ERR_ENTITY_NOT_FOUND)
        return cy_fail(bind, CN_ERR_ENTITY_NOT_FOUND, 0, name->offset, "COPY GRAPH names a graph that does not exist");
    return status;
}

cn_status cy_name(struct cy_bind *bind, const struct lang_ast *node, uint8_t kind, plan_ref *out)
{
    uint8_t text[NAME_INLINE_BYTES];
    uint64_t len = 0;
    CN_TRY(cy_text(bind, node, text, sizeof text, &len));
    if (len <= sizeof text) return cy_name_bytes(bind, text, len, kind, out);
    // A longer name is read again in pieces into a temp large value.
    struct cy_src source;
    struct base_src src;
    CN_TRY(cy_leaf_src(bind, node, &source, &src));
    CN_TRY(bind_name_src(bind->binder, &src, out));
    struct plan_name name;
    CN_TRY(cy_read(bind, *out, &name, sizeof name));
    name.kind = kind;
    return cy_write(bind, *out, &name, sizeof name);
}

bool cy_name_equal(struct cy_bind *bind, plan_ref lhs, plan_ref rhs)
{
    bool equal = false;
    return bind_name_equal(bind->binder, lhs, rhs, &equal) == CN_OK && equal;
}

/* Whether a node's source text is word, ignoring ASCII case. */
bool cy_word_is(struct cy_bind *bind, const struct lang_ast *node, const char *word)
{
    size_t len = strlen(word);
    uint8_t text[64];
    uint32_t n = 0;
    if (node->len != len || len > sizeof text) return false;
    if (lang_scan_read(bind->parser->scanner, node->offset, text, (uint32_t)len, &n) != CN_OK || n != len) return false;
    for (size_t i = 0; i < len; i++) {
        uint8_t lhs = text[i], rhs = (uint8_t)word[i];
        if (lhs >= 'A' && lhs <= 'Z') lhs = (uint8_t)(lhs + 32);
        if (rhs >= 'A' && rhs <= 'Z') rhs = (uint8_t)(rhs + 32);
        if (lhs != rhs) return false;
    }
    return true;
}

/* Whether two leaves read the same; names and strings compare decoded. */
static cn_status leaf_equal(struct cy_bind *bind, const struct lang_ast *lhs, const struct lang_ast *rhs, bool *equal)
{
    uint8_t left[256], right[256];
    uint64_t left_len = 0, right_len = 0;
    CN_TRY(cy_text(bind, lhs, left, sizeof left, &left_len));
    CN_TRY(cy_text(bind, rhs, right, sizeof right, &right_len));
    *equal = left_len == right_len && memcmp(left, right, left_len < sizeof left ? left_len : sizeof left) == 0;
    if (*equal && left_len > sizeof left) {
        struct lang_token left_token = leaf_token(lhs), right_token = leaf_token(rhs);
        for (uint64_t off = 0; *equal && off < left_len; off += sizeof left) {
            uint32_t n_left = 0, n_right = 0;
            CN_TRY(lang_token_text_at(bind->parser->scanner, &left_token, off, left, sizeof left, &n_left));
            CN_TRY(lang_token_text_at(bind->parser->scanner, &right_token, off, right, sizeof right, &n_right));
            *equal = n_left == n_right && memcmp(left, right, n_left) == 0;
        }
    }
    return CN_OK;
}

/* Structural equality of two expressions, on an arena stack of node pairs. */
cn_status cy_ast_equal(struct cy_bind *bind, plan_ref lhs, plan_ref rhs, bool *equal)
{
    struct pc_stack pairs;
    plan_ref pair[2] = {lhs, rhs};
    *equal = true;
    CN_TRY(pc_stack_open(&pairs, bind->run, sizeof pair));
    cn_status status = pc_stack_push(&pairs, pair);
    while (status == CN_OK && *equal) {
        struct lang_ast left, right;
        uint64_t count = 0, other = 0;
        status = pc_stack_pop(&pairs, pair);
        if (status == CN_EOF) {
            status = CN_OK;
            break;
        }
        if (status == CN_OK) status = cy_ast(bind, pair[0], &left);
        if (status == CN_OK) status = cy_ast(bind, pair[1], &right);
        if (status == CN_OK) status = cy_count(bind, &left, &count);
        if (status == CN_OK) status = cy_count(bind, &right, &other);
        if (status != CN_OK) break;
        *equal = (pair[0] == 0) == (pair[1] == 0) && left.kind == right.kind && left.op == right.op &&
                 left.flags == right.flags && count == other && (left.token >> 16) == (right.token >> 16);
        if (*equal && pair[0] != 0 && (count == 0 || left.kind == LANG_AST_CALL))
            status = leaf_equal(bind, &left, &right, equal);
        for (uint64_t i = 0; status == CN_OK && *equal && i < count; i++) {
            status = plan_list_get(bind->arena, left.children, i, &pair[0]);
            if (status == CN_OK) status = plan_list_get(bind->arena, right.children, i, &pair[1]);
            if (status == CN_OK) status = pc_stack_push(&pairs, pair);
        }
    }
    pc_stack_close(&pairs);
    return status;
}

/* Variables */

static cn_status lang_name_of(struct cy_bind *bind, plan_ref record, struct lang_name *out)
{
    struct plan_name name;
    CN_TRY(cy_read(bind, record, &name, sizeof name));
    *out = (struct lang_name){.len = name.len, .is_lob = name.is_lob, .u.inline_bytes = name.bytes};
    if (name.is_lob) CN_TRY(cy_read(bind, name.bytes, &out->u.lob, sizeof out->u.lob));
    return CN_OK;
}

cn_status cy_lookup(struct cy_bind *bind, const struct lang_ast *variable, struct cy_var *var, bool *found)
{
    plan_ref record = 0;
    struct lang_name name;
    struct bind_sym sym;
    *found = false;
    CN_TRY(cy_name(bind, variable, 0, &record));
    CN_TRY(lang_name_of(bind, record, &name));
    CN_TRY(bind_resolve(bind->binder, &name, BIND_KIND_ANY, &sym));
    if (!sym.bound) return CN_OK;
    CN_TRY(cy_read(bind, sym.declared_at, var, sizeof *var));
    *found = true;
    if (bind->watch.hi != 0 && !(var->flags & CY_VAR_LOCAL) && bind->ctx.id != bind->watch.ctx)
        CN_TRY(cy_append(bind, &bind->watch.cols, var->col | (uint64_t)var->part << 32));
    return CN_OK;
}

cn_status cy_undefined(struct cy_bind *bind, const struct lang_ast *variable, const char *message)
{
    plan_ref record = 0;
    struct lang_name name;
    CN_TRY(cy_name(bind, variable, 0, &record));
    CN_TRY(lang_name_of(bind, record, &name));
    cn_status code = bind_error(bind->binder, CN_ERR_SEMANTIC, LANG_DETAIL_UNDEFINED_VARIABLE, CN_DIAG_UNKNOWN_NAME,
                                variable->offset, &name);
    struct base_error *err = bind->run->error;
    if (code != CN_ERR_SEMANTIC || err == nullptr) return code;
    (void)snprintf(err->message, sizeof err->message, "%s", message);
    (void)snprintf(err->language_code, sizeof err->language_code, "%s", detail_code(LANG_DETAIL_UNDEFINED_VARIABLE));
    return code;
}

cn_status cy_watch_begin(struct cy_bind *bind, uint32_t first, uint32_t past, plan_ref *saved)
{
    CN_TRY(cy_new(bind, &bind->watch, sizeof bind->watch, saved));
    bind->watch = (struct cy_watch){.ctx = bind->ctx.id, .part = bind->ctx.part, .lo = first, .hi = past};
    return CN_OK;
}

cn_status cy_watch_end(struct cy_bind *bind, plan_ref saved, plan_ref *hits)
{
    struct cy_watch done = bind->watch;
    uint64_t count = 0;
    *hits = 0;
    CN_TRY(cy_read(bind, saved, &bind->watch, sizeof bind->watch));
    CN_TRY(plan_list_count(bind->arena, done.cols, &count));
    for (uint64_t i = 0; i < count; i++) {
        uint64_t hit = 0;
        CN_TRY(cy_get(bind, done.cols, i, &hit));
        uint32_t col = (uint32_t)hit;
        if ((uint32_t)(hit >> 32) == done.part && col >= done.lo && col < done.hi) CN_TRY(cy_append(bind, hits, hit));
        if (bind->watch.hi != 0) CN_TRY(cy_append(bind, &bind->watch.cols, hit));
    }
    return CN_OK;
}

cn_status cy_declare_name(struct cy_bind *bind, plan_ref name, const struct cy_var *var, uint64_t pos)
{
    struct cy_var record = *var;
    struct bind_sym sym;
    plan_ref ref = 0;
    record.name = name;
    CN_TRY(cy_new(bind, &record, sizeof record, &ref));
    bind->binder->clause = ref;
    CN_TRY(bind_declare(bind->binder, name, BIND_KIND_VALUE, &sym));
    if (sym.declared_at != ref)
        return cy_fail(bind, CN_ERR_SEMANTIC, LANG_DETAIL_VARIABLE_ALREADY_BOUND, pos, "variable already bound");
    if (!(var->flags & CY_VAR_LOCAL)) CN_TRY(cy_append(bind, &bind->ctx.vars, ref));
    return CN_OK;
}

cn_status cy_declare(struct cy_bind *bind, const struct lang_ast *variable, uint8_t kind, struct cy_type type,
                     uint32_t col, struct cy_var *out)
{
    plan_ref name = 0;
    CN_TRY(cy_name(bind, variable, 0, &name));
    struct cy_var var = {.type = type, .col = col, .part = bind->ctx.part, .ctx_id = bind->ctx.id, .kind = kind};
    CN_TRY(cy_declare_name(bind, name, &var, variable->offset));
    var.name = name;
    if (out != nullptr) *out = var;
    return CN_OK;
}

cn_status cy_var_expr(struct cy_bind *bind, const struct cy_var *var, plan_ref *out)
{
    if (var->flags & CY_VAR_LOCAL)
        CN_TRY(cy_expr_new(bind, PLAN_EXPR_LOCAL, 0, var->col, (var->flags & CY_VAR_ACCUMULATOR) ? 1 : 0, out));
    else
        CN_TRY(cy_column(bind, var->col, out));
    struct plan_expr expr;
    CN_TRY(cy_read(bind, *out, &expr, sizeof expr));
    expr.type.tags = var->type.tags;
    return cy_write(bind, *out, &expr, sizeof expr);
}

uint8_t cy_kind_of(struct cy_type type)
{
    uint32_t tags = type.tags & ~CY_NULL;
    if (tags == CY_BIT(FMT_TAG_NODE)) return BIND_KIND_NODE;
    if (tags == CY_BIT(FMT_TAG_RELATIONSHIP)) return BIND_KIND_RELATIONSHIP;
    if (tags == CY_BIT(FMT_TAG_PATH)) return BIND_KIND_PATH;
    return BIND_KIND_VALUE;
}

struct cy_type cy_kind_type(uint8_t kind)
{
    switch (kind) {
    case BIND_KIND_NODE: return (struct cy_type){CY_BIT(FMT_TAG_NODE), 0};
    case BIND_KIND_RELATIONSHIP: return (struct cy_type){CY_BIT(FMT_TAG_RELATIONSHIP), 0};
    case BIND_KIND_PATH: return (struct cy_type){CY_BIT(FMT_TAG_PATH), 0};
    default: return (struct cy_type){CY_ANY, 0};
    }
}

/* Plan contexts */

cn_status cy_ctx_save(struct cy_bind *bind, plan_ref *saved)
{
    return cy_new(bind, &bind->ctx, sizeof bind->ctx, saved);
}

cn_status cy_ctx_restore(struct cy_bind *bind, plan_ref saved)
{
    return cy_read(bind, saved, &bind->ctx, sizeof bind->ctx);
}

cn_status cy_argument(struct cy_bind *bind, plan_ref *out)
{
    return plan_node_new(bind->arena, PLAN_OP_ARGUMENT, out);
}

/* A new level over the current row: an Argument of every column, which projections keep in front. The waiting
 * sub-plans each add a column before this one runs (cy_place), so its own columns start after theirs. */
cn_status cy_ctx_nested(struct cy_bind *bind)
{
    uint32_t n_cols = bind->ctx.n_cols + bind->ctx.n_subs;
    plan_ref argument = 0;
    CN_TRY(cy_argument(bind, &argument));
    bind->ctx = (struct cy_ctx){
        .plan = argument, .n_cols = n_cols, .base = n_cols, .part = ++bind->next_id, .id = bind->next_id};
    return CN_OK;
}

/* Plan nodes */

cn_status cy_effect(struct cy_bind *bind, plan_ref node, bool write, uint8_t kind)
{
    return plan_effect_add(bind->arena, node, write, kind, PLAN_ID_ANY);
}

cn_status cy_node(struct cy_bind *bind, uint16_t oper, plan_ref input, const void *record, uint32_t bytes,
                  plan_ref *out)
{
    CN_TRY(plan_node_new(bind->arena, oper, out));
    if (input != 0) CN_TRY(plan_node_child_add(bind->arena, *out, input));
    if (bytes != 0) {
        plan_ref params = 0;
        CN_TRY(cy_new(bind, record, bytes, &params));
        struct plan_node *pinned = nullptr;
        CN_TRY(plan_node_pin(bind->arena, *out, &pinned));
        pinned->params = params;
        plan_node_unpin(bind->arena, *out);
    }
    if (bind->ctx.reads) {
        bind->ctx.reads = 0;
        CN_TRY(cy_effect(bind, *out, false, PLAN_EFFECT_PROP_KEY));
        CN_TRY(cy_effect(bind, *out, false, PLAN_EFFECT_LABEL));
    }
    return CN_OK;
}

cn_status cy_node_set(struct cy_bind *bind, plan_ref node, uint8_t flags, uint8_t join_kind, uint8_t row_order,
                      uint8_t null_target)
{
    struct plan_node *pinned = nullptr;
    CN_TRY(plan_node_pin(bind->arena, node, &pinned));
    pinned->flags |= flags;
    if (join_kind != 0) pinned->join_kind = join_kind;
    if (row_order != 0) pinned->row_order = row_order;
    if (null_target != 0) pinned->null_target = null_target;
    plan_node_unpin(bind->arena, node);
    return CN_OK;
}

cn_status cy_source(struct cy_bind *bind, plan_ref *out)
{
    if (bind->ctx.plan == 0) CN_TRY(cy_argument(bind, &bind->ctx.plan));
    *out = bind->ctx.plan;
    return CN_OK;
}

cn_status cy_filter(struct cy_bind *bind, plan_ref predicate)
{
    plan_ref input = 0;
    CN_TRY(cy_place(bind));
    if (predicate == 0) return CN_OK;
    CN_TRY(cy_source(bind, &input));
    struct plan_filter record = {.predicate = predicate};
    return cy_node(bind, PLAN_OP_FILTER, input, &record, sizeof record, &bind->ctx.plan);
}

cn_status cy_project(struct cy_bind *bind, plan_ref items, bool keep_input, uint32_t n_cols)
{
    plan_ref input = 0;
    CN_TRY(cy_source(bind, &input));
    struct plan_project record = {.items = items, .keep_input = keep_input ? 1 : 0};
    CN_TRY(cy_node(bind, PLAN_OP_PROJECT, input, &record, sizeof record, &bind->ctx.plan));
    bind->ctx.n_cols = n_cols;
    return CN_OK;
}

cn_status cy_apply(struct cy_bind *bind, plan_ref outer, plan_ref inner, uint32_t n_args, uint8_t join_kind,
                   uint32_t mark_col, plan_ref *out)
{
    struct plan_apply record = {.mark_col = mark_col};
    for (uint32_t col = 0; col < n_args; col++) CN_TRY(cy_append(bind, &record.arguments, col));
    CN_TRY(cy_node(bind, PLAN_OP_APPLY, outer, &record, sizeof record, out));
    CN_TRY(plan_node_child_add(bind->arena, *out, inner));
    return cy_node_set(bind, *out, PLAN_NODE_ONE_ROW_PER_CHUNK, join_kind, 0, 0);
}

cn_status cy_sub_add(struct cy_bind *bind, plan_ref plan, uint8_t oper, plan_ref *expr)
{
    CN_TRY(cy_expr_new(bind, PLAN_EXPR_SUBQUERY, oper, bind->ctx.n_subs, 0, expr));
    CN_TRY(cy_append(bind, &bind->ctx.sub_plans, plan));
    CN_TRY(cy_append(bind, &bind->ctx.sub_exprs, *expr));
    bind->ctx.n_subs++;
    bind->ctx.reads = 1;
    return CN_OK;
}

cn_status cy_inline_add(struct cy_bind *bind, plan_ref plan, uint8_t oper, plan_ref locals, plan_ref *expr)
{
    uint64_t count = 0;
    CN_TRY(cy_expr_new(bind, PLAN_EXPR_SUBQUERY, oper, 0, bind->ctx.n_cols, expr));
    CN_TRY(plan_list_count(bind->arena, locals, &count));
    for (uint64_t i = 0; i < count; i++) {
        uint64_t local = 0;
        CN_TRY(cy_get(bind, locals, i, &local));
        CN_TRY(cy_expr_add(bind, *expr, local));
    }
    CN_TRY(cy_append(bind, &bind->ctx.inline_plans, plan));
    CN_TRY(cy_append(bind, &bind->ctx.inline_exprs, *expr));
    bind->ctx.reads = 1;
    return CN_OK;
}

/* A comprehension waiting for its Project, and the inline sub-plans that Project holds after its input. */
struct cy_hoist {
    plan_ref expr;
    plan_ref plans;
};
enum : uint8_t { CY_SUB_HOISTED = 0 }; // the op of a waiting comprehension's placeholder, next to plan_subquery

cn_status cy_inline_hoist(struct cy_bind *bind, plan_ref *expr, bool *hoisted)
{
    uint64_t count = 0;
    *hoisted = bind->ctx.locals == 0 && bind->ctx.inline_plans != 0;
    if (!*hoisted) return CN_OK;
    CN_TRY(plan_list_count(bind->arena, bind->ctx.inline_exprs, &count));
    for (uint64_t i = 0; i < count; i++) {
        uint64_t ref = 0;
        struct plan_expr sub;
        CN_TRY(cy_get(bind, bind->ctx.inline_exprs, i, &ref));
        CN_TRY(cy_read(bind, ref, &sub, sizeof sub));
        sub.arg = 1 + i;
        CN_TRY(cy_write(bind, ref, &sub, sizeof sub));
    }
    struct cy_hoist hoist = {.expr = *expr, .plans = bind->ctx.inline_plans};
    bind->ctx.inline_plans = bind->ctx.inline_exprs = 0;
    plan_ref record = 0;
    CN_TRY(cy_new(bind, &hoist, sizeof hoist, &record));
    return cy_sub_add(bind, record, CY_SUB_HOISTED, expr);
}

/* A waiting comprehension: a Project computes it after the row, holding its inline sub-plans. */
static cn_status place_hoisted(struct cy_bind *bind, plan_ref record)
{
    struct cy_hoist hoist;
    plan_ref items = 0;
    uint64_t count = 0;
    CN_TRY(cy_read(bind, record, &hoist, sizeof hoist));
    CN_TRY(cy_append(bind, &items, hoist.expr));
    CN_TRY(cy_project(bind, items, true, bind->ctx.n_cols + 1));
    CN_TRY(plan_list_count(bind->arena, hoist.plans, &count));
    for (uint64_t i = 0; i < count; i++) {
        uint64_t plan = 0;
        CN_TRY(cy_get(bind, hoist.plans, i, &plan));
        CN_TRY(plan_node_child_add(bind->arena, bind->ctx.plan, plan));
    }
    return CN_OK;
}

/* Each waiting sub-plan runs per row in an Apply: EXISTS as a mark column, the others as the one column their
 * Aggregate gives; the SUBQUERY expression becomes that column. A waiting comprehension gets its Project. */
cn_status cy_place(struct cy_bind *bind)
{
    for (uint32_t i = 0; i < bind->ctx.n_subs; i++) {
        plan_ref plan = 0, expr_ref = 0, outer = 0, apply = 0;
        struct plan_expr expr;
        CN_TRY(cy_get(bind, bind->ctx.sub_plans, i, &plan));
        CN_TRY(cy_get(bind, bind->ctx.sub_exprs, i, &expr_ref));
        CN_TRY(cy_read(bind, expr_ref, &expr, sizeof expr));
        uint32_t col = bind->ctx.n_cols;
        if (expr.op == CY_SUB_HOISTED) {
            CN_TRY(place_hoisted(bind, plan));
        } else {
            bool exists = expr.op == PLAN_SUBQUERY_EXISTS;
            CN_TRY(cy_source(bind, &outer));
            CN_TRY(cy_apply(bind, outer, plan, col, exists ? PLAN_JOIN_MARK : PLAN_JOIN_INNER,
                            exists ? col : PLAN_COL_NONE, &apply));
            bind->ctx.plan = apply;
            bind->ctx.n_cols++;
        }
        expr.kind = PLAN_EXPR_COLUMN;
        expr.op = 0;
        expr.arg = col;
        CN_TRY(cy_write(bind, expr_ref, &expr, sizeof expr));
    }
    bind->ctx.n_subs = 0;
    bind->ctx.sub_plans = 0;
    bind->ctx.sub_exprs = 0;
    return CN_OK;
}

/* Expressions */

cn_status cy_expr_new(struct cy_bind *bind, uint8_t kind, uint8_t oper, uint64_t arg, uint64_t aux, plan_ref *out)
{
    struct plan_expr expr = {.kind = kind,
                             .op = oper,
                             .arg = arg,
                             .aux = aux,
                             .type = {.tags = PLAN_TYPE_ANY_TAGS, .flags = PLAN_TYPE_NULLABLE}};
    return cy_new(bind, &expr, sizeof expr, out);
}

cn_status cy_expr_add(struct cy_bind *bind, plan_ref expr, plan_ref child)
{
    struct plan_expr *pinned = nullptr;
    CN_TRY(plan_arena_pin(bind->arena, expr, (void **)&pinned));
    plan_ref children = pinned->children;
    plan_arena_unpin(bind->arena, expr);
    CN_TRY(cy_append(bind, &children, child));
    CN_TRY(plan_arena_pin(bind->arena, expr, (void **)&pinned));
    pinned->children = children;
    pinned->child_count++;
    plan_arena_unpin(bind->arena, expr);
    return CN_OK;
}

cn_status cy_expr2(struct cy_bind *bind, uint8_t kind, uint8_t oper, plan_ref lhs, plan_ref rhs, plan_ref *out)
{
    CN_TRY(cy_expr_new(bind, kind, oper, 0, 0, out));
    CN_TRY(cy_expr_add(bind, *out, lhs));
    if (rhs != 0 || kind == PLAN_EXPR_SLICE) CN_TRY(cy_expr_add(bind, *out, rhs));
    return CN_OK;
}

cn_status cy_column(struct cy_bind *bind, uint32_t col, plan_ref *out)
{
    return cy_expr_new(bind, PLAN_EXPR_COLUMN, 0, col, 0, out);
}

/* Counts, then copies, the bytes of one encoded constant. */
struct copy_sink {
    struct val_sink sink;
    uint8_t *bytes; /* null while counting */
    uint32_t len;
};

static cn_status copy_write(struct val_sink *sink, const uint8_t *bytes, uint32_t n)
{
    struct copy_sink *copy = (struct copy_sink *)sink;
    if (n > CONST_BYTES_MAX - copy->len) return CN_ERR_UNSUPPORTED;
    if (copy->bytes != nullptr) memcpy(copy->bytes + copy->len, bytes, n);
    copy->len += n;
    return CN_OK;
}

cn_status cy_const(struct cy_bind *bind, uint64_t pos, const val_ref *value, plan_ref *out)
{
    struct copy_sink sink = {{copy_write}, nullptr, 0};
    if (val_encode(value, &sink.sink) != CN_OK)
        return cy_fail(bind, CN_ERR_UNSUPPORTED, CY_DETAIL_NOT_SUPPORTED, pos,
                       "constants above 4,000 bytes are not supported yet");
    plan_ref ref = 0;
    CN_TRY(plan_arena_alloc(bind->arena, sink.len == 0 ? 1 : sink.len, &ref));
    struct copy_sink copy = {{copy_write}, nullptr, 0};
    CN_TRY(plan_arena_pin(bind->arena, ref, (void **)&copy.bytes));
    cn_status status = val_encode(value, &copy.sink);
    plan_arena_unpin(bind->arena, ref);
    CN_TRY(status);
    return cy_expr_new(bind, PLAN_EXPR_CONST, 0, ref, sink.len, out);
}

cn_status cy_const_built(struct cy_bind *bind, uint64_t pos, struct val_builder *builder, uint64_t len, plan_ref *out)
{
    val_ref value;
    lob_loc loc;
    cn_status status = val_builder_finish(builder, &value);
    // Near the inline limit the encoded head can be short enough for the value to stay inline.
    bool inline_value = status == CN_OK && value.tag != FMT_TAG_LOB_REF;
    if (inline_value) status = cy_const(bind, pos, &value, out);
    val_builder_close(builder);
    if (status != CN_OK || inline_value) return status;
    memcpy(&loc, value.u.raw, sizeof loc);
    status = bind->lobs == nullptr ? CN_ERR_UNSUPPORTED : exec_lob_ref(bind->lobs, &loc);
    if (status != CN_OK) {
        lob_drop_temp(bind->run, &loc);
        return status == CN_ERR_UNSUPPORTED ? cy_fail(bind, status, CY_DETAIL_NOT_SUPPORTED, pos,
                                                      "a value of this length needs a statement to hold it")
                                            : status;
    }
    plan_ref held = 0;
    struct plan_expr expr;
    CN_TRY(cy_new(bind, &loc, sizeof loc, &held));
    CN_TRY(cy_expr_new(bind, PLAN_EXPR_CONST, 0, held, len, out));
    CN_TRY(cy_read(bind, *out, &expr, sizeof expr));
    expr.flags = PLAN_EXPR_CONST_LOB;
    return cy_write(bind, *out, &expr, sizeof expr);
}

cn_status cy_int(struct cy_bind *bind, int64_t number, plan_ref *out)
{
    val_ref value = {.tag = FMT_TAG_INTEGER, .u.i = number};
    return cy_const(bind, 0, &value, out);
}

cn_status cy_and(struct cy_bind *bind, plan_ref lhs, plan_ref rhs, plan_ref *out)
{
    if (lhs == 0 || rhs == 0) {
        *out = lhs != 0 ? lhs : rhs;
        return CN_OK;
    }
    return cy_expr2(bind, PLAN_EXPR_AND, 0, lhs, rhs, out);
}

cn_status cy_prop(struct cy_bind *bind, plan_ref subject, plan_ref key_name, plan_ref *out)
{
    CN_TRY(cy_expr_new(bind, PLAN_EXPR_PROP, 0, PLAN_ID_ANY, key_name, out));
    bind->ctx.reads = 1;
    return cy_expr_add(bind, *out, subject);
}

/* A label or type expression: | & ! % and names, walked in preorder on an arena stack; each expression joins its
 * parent when made, so the children keep their order. */
cn_status cy_labels(struct cy_bind *bind, plan_ref labels, uint8_t name_kind, plan_ref *out)
{
    struct pc_stack todo;
    plan_ref entry[2] = {labels, 0};
    *out = 0;
    if (labels == 0) return CN_OK;
    CN_TRY(pc_stack_open(&todo, bind->run, sizeof entry));
    cn_status status = pc_stack_push(&todo, entry);
    while (status == CN_OK && (status = pc_stack_pop(&todo, entry)) == CN_OK) {
        struct lang_ast node;
        plan_ref expr = 0, name = 0;
        uint64_t count = 0;
        status = cy_ast(bind, entry[0], &node);
        if (status != CN_OK) break;
        uint8_t kind = node.kind == CY_AST_LABEL_OR    ? PLAN_EXPR_OR
                       : node.kind == CY_AST_LABEL_AND ? PLAN_EXPR_AND
                       : node.kind == CY_AST_LABEL_NOT ? PLAN_EXPR_NOT
                       : node.kind == CY_AST_LABEL_ANY ? PLAN_EXPR_WILDCARD
                                                       : PLAN_EXPR_LABEL;
        if (kind == PLAN_EXPR_LABEL) status = cy_name(bind, &node, name_kind, &name);
        if (status == CN_OK)
            status = cy_expr_new(bind, kind, 0, kind == PLAN_EXPR_LABEL ? PLAN_ID_ANY : 0, name, &expr);
        if (status == CN_OK && entry[1] != 0) status = cy_expr_add(bind, entry[1], expr);
        if (*out == 0) *out = expr;
        if (status == CN_OK && kind != PLAN_EXPR_LABEL) status = cy_count(bind, &node, &count);
        for (uint64_t i = count; status == CN_OK && i > 0; i--) {
            plan_ref child[2] = {0, expr};
            status = plan_list_get(bind->arena, node.children, i - 1, &child[0]);
            if (status == CN_OK && child[0] != 0) status = pc_stack_push(&todo, child);
        }
    }
    pc_stack_close(&todo);
    return status == CN_EOF ? CN_OK : status;
}

/* The machine */

cn_status cy_push(struct cy_bind *bind, uint8_t kind, plan_ref ref, uint16_t flags)
{
    if (bind->has_top) {
        CN_TRY(pc_stack_push(&bind->frames, &bind->top));
        bind->depth++;
    }
    bind->top = (struct cy_bind_frame){.kind = kind, .flags = flags, .ref = ref};
    bind->has_top = true;
    if (ref == 0) return CN_OK;
    CN_TRY(cy_ast(bind, ref, &bind->top.node));
    return cy_count(bind, &bind->top.node, &bind->top.count);
}

cn_status cy_push_expr(struct cy_bind *bind, plan_ref ref, uint16_t flags)
{
    return cy_push(bind, CY_F_EXPR, ref, flags);
}

cn_status cy_done(struct cy_bind *bind)
{
    if (bind->depth == 0) {
        bind->has_top = false;
        return CN_OK;
    }
    CN_TRY(pc_stack_pop(&bind->frames, &bind->top));
    bind->depth--;
    return CN_OK;
}

static cn_status cy_schema_step(struct cy_bind *bind);

static cn_status frame_step(struct cy_bind *bind)
{
    switch (bind->top.kind) {
    case CY_F_EXPR: return cy_expr_step(bind);
    case CY_F_QUERY: return cy_query_step(bind);
    case CY_F_PROJECTION: return cy_projection_step(bind);
    case CY_F_MATCH: return cy_match_step(bind);
    case CY_F_PATTERN: return cy_pattern_step(bind);
    case CY_F_SUBPLAN: return cy_subplan_step(bind);
    case CY_F_SCHEMA: return cy_schema_step(bind);
    case CY_F_CREATE:
    case CY_F_MERGE:
    case CY_F_SET:
    case CY_F_REMOVE:
    case CY_F_DELETE: return cy_update_step(bind);
    default: return cy_clause_step(bind);
    }
}

/* The compile's parts move with the compile between turns, so each turn takes them again. */
static void bind_attach(struct lang_compile *compile, struct cy_bind *bind)
{
    bind->parser = lang_compile_parser(compile);
    bind->binder = lang_compile_binder(compile);
    bind->arena = lang_compile_arena(compile);
    bind->run = &compile->ctx->run;
    bind->lobs = compile->ctx->lobs;
    bind->txn = compile->ctx->txn;
}

static cn_status schema_arg(struct cy_bind *bind, plan_ref *args, const val_ref *value)
{
    plan_ref expr = 0;
    CN_TRY(cy_const(bind, 0, value, &expr));
    return cy_append(bind, args, expr);
}

/* A string constant appended to args: prefix (or nothing), then the text of each child of node at the indexes given,
 * joined by '_' and read in pieces, so a name of any length is held as a temp large value. */
static cn_status schema_name_arg(struct cy_bind *bind, const struct lang_ast *node, plan_ref *args, const char *prefix,
                                 const uint64_t *children, uint32_t n)
{
    struct val_builder builder = {0};
    uint64_t len = prefix != nullptr ? strlen(prefix) : 0;
    cn_status status = val_builder_init(&builder, bind->run, FMT_TAG_STRING);
    if (status == CN_OK && len != 0) status = val_builder_append(&builder, (cn_slice){(const uint8_t *)prefix, len});
    for (uint32_t i = 0; status == CN_OK && i < n; i++) {
        plan_ref ref = 0;
        struct lang_ast part;
        struct cy_src text;
        struct base_src src;
        status = cy_child(bind, node, children[i], &ref);
        if (status == CN_OK) status = cy_ast(bind, ref, &part);
        if (status == CN_OK) status = cy_leaf_src(bind, &part, &text, &src);
        if (status == CN_OK && len != 0) {
            status = val_builder_append(&builder, (cn_slice){(const uint8_t *)"_", 1});
            len++;
        }
        uint8_t piece[512];
        for (uint64_t off = 0; status == CN_OK && off < src.len;) {
            uint32_t got = 0;
            status = src.read_at(&src, off, piece, sizeof piece, &got);
            if (status == CN_OK && got == 0) status = CN_ERR_IO;
            if (status == CN_OK) status = val_builder_append(&builder, (cn_slice){piece, got});
            off += got;
        }
        len += src.len;
    }
    plan_ref expr = 0;
    if (status != CN_OK) {
        val_builder_close(&builder);
        return status;
    }
    CN_TRY(cy_const_built(bind, node->offset, &builder, len, &expr));
    return cy_append(bind, args, expr);
}

/* CREATE or DROP of an index or constraint: one Catalog node whose arguments are constants (plan.h), but for the
 * bound OPTIONS expression of a full-text or vector index. An unnamed object is named index_, fulltext_, vector_ or
 * constraint_, then its label or type and its keys, joined by '_'. */
static cn_status schema_plan(struct cy_bind *bind, const struct lang_ast *node, plan_ref options, plan_ref *out)
{
    if (node->op == PLAN_CATALOG_CREATE_PROPERTY_GRAPH || node->op == PLAN_CATALOG_DROP_PROPERTY_GRAPH) {
        // GQL's graphs: the name, then IF [NOT] EXISTS or OR REPLACE, then for a create the LIKE name or null.
        const uint64_t name_part[1] = {0}, like_part[1] = {1};
        plan_ref args = 0, like = 0;
        CN_TRY(schema_name_arg(bind, node, &args, nullptr, name_part, 1));
        const bool if_flag = (node->flags & CY_SCHEMA_IF) != 0;
        if (node->op == PLAN_CATALOG_DROP_PROPERTY_GRAPH) {
            CN_TRY(schema_arg(bind, &args, &(const val_ref){.tag = if_flag ? FMT_TAG_TRUE : FMT_TAG_FALSE}));
        } else {
            const int64_t how = (node->flags & CY_FLAG_GQL_REPLACE) ? PLAN_GRAPH_OR_REPLACE
                                : if_flag                            ? PLAN_GRAPH_IF_NOT_EXISTS
                                                                     : PLAN_GRAPH_NEW;
            CN_TRY(schema_arg(bind, &args, &(const val_ref){.tag = FMT_TAG_INTEGER, .u.i = how}));
            CN_TRY(cy_child(bind, node, 1, &like));
            if (like != 0)
                CN_TRY(schema_name_arg(bind, node, &args, nullptr, like_part, 1));
            else
                CN_TRY(schema_arg(bind, &args, &(const val_ref){.tag = FMT_TAG_NULL}));
        }
        const struct plan_catalog params = {.args = args, .op = node->op};
        CN_TRY(cy_node(bind, PLAN_OP_CATALOG, 0, &params, sizeof params, out));
        return cy_effect(bind, *out, true, PLAN_EFFECT_CATALOG);
    }
    const bool create = node->op == PLAN_CATALOG_CREATE_INDEX || node->op == PLAN_CATALOG_CREATE_CONSTRAINT;
    const bool index = node->op == PLAN_CATALOG_CREATE_INDEX || node->op == PLAN_CATALOG_DROP_INDEX;
    const bool fulltext = (node->flags & CY_SCHEMA_FULLTEXT) != 0, vector = (node->flags & CY_SCHEMA_VECTOR) != 0;
    const val_ref flag = {.tag = (node->flags & CY_SCHEMA_IF) ? FMT_TAG_TRUE : FMT_TAG_FALSE};
    uint64_t count = 0, parts[CAT_PROPS_MAX + 1] = {0};
    plan_ref args = 0, first = 0;
    CN_TRY(cy_count(bind, node, &count));
    CN_TRY(cy_child(bind, node, 0, &first));
    if (!create) {
        CN_TRY(schema_name_arg(bind, node, &args, nullptr, parts, first != 0 ? 1 : 0));
        CN_TRY(schema_arg(bind, &args, &flag));
    } else {
        const uint64_t n_props = (count - 3 - ((node->flags & CY_SCHEMA_OPTIONS) ? 1 : 0)) / 2;
        if (n_props > 8)
            return cy_fail(bind, CN_ERR_UNSUPPORTED, CY_DETAIL_NOT_SUPPORTED, node->offset,
                           "an index or constraint takes at most 8 properties");
        if (vector && n_props != 1)
            return cy_fail(bind, CN_ERR_SEMANTIC, CY_DETAIL_UNEXPECTED_SYNTAX, node->offset,
                           "a vector index takes one property");
        if ((node->flags & CY_SCHEMA_NOT_NULL) && n_props != 1)
            return cy_fail(bind, CN_ERR_SEMANTIC, CY_DETAIL_UNEXPECTED_SYNTAX, node->offset,
                           "IS NOT NULL takes one property");
        plan_ref var = 0;
        CN_TRY(cy_child(bind, node, 1, &var));
        for (uint64_t i = 0; i < n_props; i++) {
            plan_ref other = 0;
            bool same = false;
            CN_TRY(cy_child(bind, node, 3 + 2 * i, &other));
            CN_TRY(cy_ast_equal(bind, var, other, &same));
            if (!same)
                return cy_fail(bind, CN_ERR_SEMANTIC, CY_DETAIL_UNEXPECTED_SYNTAX, node->offset,
                               "each property must be of the variable FOR declares");
        }
        if (first != 0) {
            CN_TRY(schema_name_arg(bind, node, &args, nullptr, parts, 1));
        } else {
            parts[0] = 2;
            for (uint64_t i = 0; i < n_props; i++) parts[1 + i] = 4 + 2 * i;
            const char *prefix = fulltext ? "fulltext" : vector ? "vector" : index ? "index" : "constraint";
            CN_TRY(schema_name_arg(bind, node, &args, prefix, parts, (uint32_t)n_props + 1));
        }
        parts[0] = 2;
        CN_TRY(schema_name_arg(bind, node, &args, nullptr, parts, 1));
        const int64_t kind = fulltext                             ? PLAN_SCHEMA_FULLTEXT
                             : vector                             ? PLAN_SCHEMA_VECTOR
                             : index                              ? PLAN_SCHEMA_VALUE
                             : (node->flags & CY_SCHEMA_UNIQUE)   ? PLAN_SCHEMA_UNIQUE
                             : (node->flags & CY_SCHEMA_NOT_NULL) ? PLAN_SCHEMA_NOT_NULL
                                                                  : PLAN_SCHEMA_KEY;
        const val_ref kind_value = {.tag = FMT_TAG_INTEGER, .u.i = kind};
        const val_ref element = {.tag = FMT_TAG_INTEGER,
                                 .u.i = (node->flags & CY_SCHEMA_REL) ? PLAN_SCHEMA_REL : PLAN_SCHEMA_NODE};
        CN_TRY(schema_arg(bind, &args, &kind_value));
        CN_TRY(schema_arg(bind, &args, &element));
        CN_TRY(schema_arg(bind, &args, &flag));
        for (uint64_t i = 0; i < n_props; i++) {
            parts[0] = 4 + 2 * i;
            CN_TRY(schema_name_arg(bind, node, &args, nullptr, parts, 1));
        }
        if (options != 0) CN_TRY(cy_append(bind, &args, options));
        if (options == 0 && (fulltext || vector))
            CN_TRY(schema_arg(bind, &args, &(const val_ref){.tag = FMT_TAG_NULL}));
    }
    const struct plan_catalog params = {.args = args, .op = node->op};
    CN_TRY(cy_node(bind, PLAN_OP_CATALOG, 0, &params, sizeof params, out));
    return cy_effect(bind, *out, true, PLAN_EFFECT_CATALOG);
}

/* An index or constraint command is a query of its own: its plan is made here, with no query frame. */
static cn_status schema_query(struct cy_bind *bind, plan_ref root, bool *done)
{
    struct lang_ast query, node;
    uint64_t count = 0;
    plan_ref child = 0;
    *done = false;
    CN_TRY(cy_ast(bind, root, &query));
    CN_TRY(cy_count(bind, &query, &count));
    if (bind->gql && count > 0) {
        // GQL's catalog statements, one Catalog over the one before.
        plan_ref plan = 0;
        CN_TRY(cy_child(bind, &query, 0, &child));
        CN_TRY(cy_ast(bind, child, &node));
        if (node.kind != CY_AST_SCHEMA) return CN_OK;
        for (uint64_t i = 0; i < count; i++) {
            plan_ref one = 0;
            CN_TRY(cy_child(bind, &query, i, &child));
            CN_TRY(cy_ast(bind, child, &node));
            CN_TRY(schema_plan(bind, &node, 0, &one));
            if (plan != 0) CN_TRY(plan_node_child_add(bind->arena, one, plan));
            plan = one;
        }
        const struct plan_result none = {0}; // a catalog statement returns no row
        CN_TRY(cy_node(bind, PLAN_OP_RESULT, plan, &none, sizeof none, &plan));
        *done = true;
        bind->has_top = false;
        bind->value.expr = plan;
        return CN_OK;
    }
    if (count != 1) return CN_OK;
    CN_TRY(cy_child(bind, &query, 0, &child));
    CN_TRY(cy_ast(bind, child, &node));
    if (node.kind != CY_AST_SCHEMA) return CN_OK;
    *done = true;
    bind->has_top = false;
    if (!(node.flags & CY_SCHEMA_OPTIONS)) return schema_plan(bind, &node, 0, &bind->value.expr);
    // The OPTIONS expression binds in a frame of its own; cy_schema_step makes the plan after it.
    plan_ref options = 0;
    CN_TRY(cy_push(bind, CY_F_SCHEMA, child, 0));
    CN_TRY(cy_child(bind, &node, bind->top.count - 1, &options));
    return cy_push_expr(bind, options, 0);
}

static cn_status cy_schema_step(struct cy_bind *bind)
{
    const struct lang_ast node = bind->top.node;
    const plan_ref options = bind->value.expr;
    plan_ref plan = 0;
    CN_TRY(schema_plan(bind, &node, options, &plan));
    CN_TRY(cy_done(bind));
    bind->value = (struct cy_val){.expr = plan};
    return CN_OK;
}

cn_status cy_bind_open(struct lang_compile *compile, struct cy_bind *bind, plan_ref root)
{
    uint64_t graph = 0;
    CN_TRY(lang_bound_graph(compile, &graph));
    return cy_bind_open_on(compile, bind, root, graph);
}

cn_status cy_bind_open_on(struct lang_compile *compile, struct cy_bind *bind, plan_ref root, uint64_t graph)
{
    *bind = (struct cy_bind){.ctx = {.part = 1, .id = 1}, .next_id = 1, .graph = graph};
    bind->root = root;
    bind->gql = compile->frontend->lang == CN_LANG_GQL;
    bind_attach(compile, bind);
    CN_TRY(pc_stack_open(&bind->frames, bind->run, sizeof(struct cy_bind_frame)));
    bind->frames_open = true;
    bool done = false;
    CN_TRY(schema_query(bind, root, &done));
    return done ? CN_OK : cy_push(bind, CY_F_QUERY, root, CY_QF_TOP | CY_QF_UNIT_OK);
}

cn_status cy_bind_run(struct lang_compile *compile, struct cy_bind *bind, plan_ref *plan)
{
    cn_status status = CN_OK;
    *plan = 0;
    bind_attach(compile, bind);
    for (uint32_t steps = 0; status == CN_OK && bind->has_top; steps++) {
        if (steps == LANG_TURN_STEPS) return LANG_YIELD;
        status = frame_step(bind);
    }
    cy_bind_close(bind);
    plan_arena_unpin_all(bind->arena);
    if (status != CN_OK) return status;
    if (bind->missed || bind->refused) {
        const struct base_error *first = bind->missed ? &bind->miss : &bind->refusal;
        if (bind->run->error != nullptr) memcpy(bind->run->error, first, sizeof *first);
        return first->code;
    }
    *plan = bind->value.expr;
    return CN_OK;
}

void cy_bind_close(struct cy_bind *bind)
{
    if (bind->frames_open) pc_stack_close(&bind->frames);
    bind->frames_open = false;
    bind_name_index_close(&bind->param_index);
}
