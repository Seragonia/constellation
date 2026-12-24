/* Gremlin values and predicates as plan expressions: literals, collections, parameters, enum tokens, nested traversals
 * as SUBQUERY values, and P and TextP predicates. Collections and predicate chains use an arena stack. */
#include "lower_internal.h"

#include "fmt.h"
#include "val.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

/* Counts, then copies, the bytes of one encoded constant. */
struct copy_sink {
    struct val_sink sink;
    uint8_t *bytes; /* null while counting */
    uint32_t len;
};

static cn_status copy_write(struct val_sink *sink, const uint8_t *bytes, uint32_t n)
{
    struct copy_sink *copy = (struct copy_sink *)sink;
    if (n > PLAN_OBJECT_MAX - copy->len) return CN_ERR_UNSUPPORTED;
    if (copy->bytes != nullptr) memcpy(copy->bytes + copy->len, bytes, n);
    copy->len += n;
    return CN_OK;
}

cn_status gr_const(struct lower_ctx *ctx, uint64_t pos, const val_ref *value, plan_ref *out)
{
    struct plan_arena *arena = ctx->arena;
    struct copy_sink sink = {{copy_write}, nullptr, 0};
    cn_status encoded = val_encode(value, &sink.sink);
    if (encoded != CN_OK)
        return gremlin_error(ctx->parser, encoded, GREMLIN_DETAIL_ARGUMENTS, CN_DIAG_OTHER, pos,
                             "invalid inline constant");
    uint32_t len = sink.len;
    plan_ref ref = 0;
    CN_TRY(plan_arena_alloc(arena, len == 0 ? 1 : len, &ref));
    struct copy_sink copy = {{copy_write}, nullptr, 0};
    CN_TRY(plan_arena_pin(arena, ref, (void **)&copy.bytes));
    cn_status status = val_encode(value, &copy.sink);
    plan_arena_unpin(arena, ref);
    CN_TRY(status);
    return gr_expr(arena, PLAN_EXPR_CONST, 0, ref, len, out);
}

cn_status gr_int(struct lower_ctx *ctx, int64_t number, plan_ref *out)
{
    val_ref value = {.tag = FMT_TAG_INTEGER, .u.i = number};
    return gr_const(ctx, 0, &value, out);
}

cn_status gr_bool(struct lower_ctx *ctx, bool yes, plan_ref *out)
{
    val_ref value = {.tag = yes ? FMT_TAG_TRUE : FMT_TAG_FALSE};
    return gr_const(ctx, 0, &value, out);
}

cn_status gr_cstring(struct lower_ctx *ctx, const char *text, plan_ref *out)
{
    val_ref value = {.tag = FMT_TAG_STRING, .u.s = {(const uint8_t *)text, strlen(text)}};
    return gr_const(ctx, 0, &value, out);
}

/* The token from which a literal node was made, without its sign. */
static struct lang_token literal_token(const struct lang_ast *ast)
{
    struct lang_token token = {
        .kind = (uint16_t)(ast->token >> 16), .flags = (uint16_t)ast->token, .offset = ast->offset, .len = ast->len};
    if (ast->flags & GREMLIN_LITERAL_SIGNED) {
        token.offset++;
        token.len--;
    }
    return token;
}

static cn_status refuse_at(struct lower_ctx *ctx, uint64_t pos, const char *message)
{
    return gremlin_error(ctx->parser, CN_ERR_UNSUPPORTED, GREMLIN_DETAIL_NOT_SUPPORTED, CN_DIAG_UNSUPPORTED, pos,
                         message);
}

/* A string literal above LANG_TEXT_INLINE_MAX: a temp large value that the statement holds and the constant reads. */
static cn_status large_string(struct lower_ctx *ctx, uint64_t pos, const struct lang_token *token, uint64_t len,
                              plan_ref *out)
{
    if (ctx->binder == nullptr || ctx->binder->lobs == nullptr)
        return refuse_at(ctx, pos, "a string literal of this length needs a statement to hold it");
    struct lang_token_source text = {.scanner = ctx->parser->scanner, .token = *token};
    struct base_src src;
    CN_TRY(lang_token_src(&text, &src));
    lob_loc loc;
    CN_TRY(lang_name_lob(ctx->binder->lobs, ctx->binder->ctx, &src, &loc));
    plan_ref held = 0;
    struct plan_expr expr;
    CN_TRY(plan_arena_alloc(ctx->arena, sizeof loc, &held));
    CN_TRY(plan_arena_write(ctx->arena, held, &loc, sizeof loc));
    CN_TRY(gr_expr(ctx->arena, PLAN_EXPR_CONST, 0, held, len, out));
    CN_TRY(plan_arena_read(ctx->arena, *out, &expr, sizeof expr));
    expr.flags = PLAN_EXPR_CONST_LOB;
    return plan_arena_write(ctx->arena, *out, &expr, sizeof expr);
}

/* A BigInteger or BigDecimal literal, which is a decimal as the Gremlin section of the spec says; a hex or octal
 * BigInteger is first read as an integer. */
static cn_status big_literal(struct lower_ctx *ctx, const struct lang_ast *ast, const struct lang_token *token,
                             bool negative, plan_ref *out)
{
    char small[24];
    cn_slice digits = {0};
    struct lang_digits text;
    struct base_src src;
    if (token->flags & (LANG_NUM_HEX | LANG_NUM_OCTAL)) {
        int64_t number = 0;
        CN_TRY(bind_integer(ctx->parser->scanner, token, negative, &number));
        digits = (cn_slice){(const uint8_t *)small, (size_t)snprintf(small, sizeof small, "%lld", (long long)number)};
        src = base_src_slice(&digits);
    } else {
        CN_TRY(bind_digits(ctx->parser->scanner, token, negative, &text, &src));
    }
    uint8_t bytes[FMT_INLINE_VALUE_MAX];
    uint32_t n = 0;
    lob_loc loc;
    struct binder *binder = ctx->binder;
    cn_status status =
        lang_decimal_bytes(binder ? binder->lobs : nullptr, binder ? binder->ctx : nullptr, &src, bytes, &n, &loc);
    if (status == CN_ERR_ARGUMENT)
        return gremlin_error(ctx->parser, status, GREMLIN_DETAIL_ARGUMENTS, CN_DIAG_OTHER, ast->offset,
                             "this BigDecimal is outside the range of a decimal");
    CN_TRY(status);
    plan_ref ref = 0;
    if (n) {
        CN_TRY(plan_arena_new(ctx->arena, bytes, n, &ref));
        return gr_expr(ctx->arena, PLAN_EXPR_CONST, 0, ref, n, out);
    }
    CN_TRY(plan_arena_new(ctx->arena, &loc, sizeof loc, &ref));
    struct plan_expr expr = {.kind = PLAN_EXPR_CONST,
                             .arg = ref,
                             .aux = loc.lob.len,
                             .flags = PLAN_EXPR_CONST_LOB,
                             .type = {.tags = PLAN_TYPE_ANY_TAGS, .flags = PLAN_TYPE_NULLABLE}};
    return plan_arena_new(ctx->arena, &expr, sizeof expr, out);
}

/* A number or string literal. */
cn_status gr_literal(struct lower_ctx *ctx, const struct lang_ast *ast, plan_ref *out)
{
    struct plan_arena *arena = ctx->arena;
    bool negative = (ast->flags & GREMLIN_LITERAL_NEGATIVE) != 0;
    struct lang_token token = literal_token(ast);
    val_ref value = {.tag = FMT_TAG_NULL};
    if (token.kind == GREMLIN_KW_INFINITY) {
        value = (val_ref){.tag = FMT_TAG_FLOAT, .u.f = negative ? -INFINITY : INFINITY};
        return gr_const(ctx, ast->offset, &value, out);
    }
    if (token.kind == LANG_TOK_STRING) {
        uint64_t len = 0;
        CN_TRY(lang_token_text(ctx->parser->scanner, &token, nullptr, 0, &len));
        if (len > LANG_TEXT_INLINE_MAX) return large_string(ctx, ast->offset, &token, len, out);
        plan_ref text = 0;
        uint8_t *bytes = nullptr;
        CN_TRY(plan_arena_alloc(arena, len == 0 ? 1 : (uint32_t)len, &text));
        CN_TRY(plan_arena_pin(arena, text, (void **)&bytes));
        cn_status status = lang_token_text(ctx->parser->scanner, &token, bytes, (uint32_t)len, &len);
        value = (val_ref){.tag = FMT_TAG_STRING, .u.s = {bytes, len}};
        if (status == CN_OK) status = gr_const(ctx, ast->offset, &value, out);
        plan_arena_unpin(arena, text);
        return status;
    }
    uint32_t n = 0;
    uint8_t suffix = 0;
    if (token.flags & LANG_NUM_SUFFIX)
        CN_TRY(lang_scan_read(ctx->parser->scanner, token.offset + token.len - 1, &suffix, 1, &n));
    if (suffix == 'n' || suffix == 'N' || suffix == 'm' || suffix == 'M')
        return big_literal(ctx, ast, &token, negative, out);
    if (token.kind == LANG_TOK_INTEGER) {
        int64_t number = 0;
        CN_TRY(bind_integer(ctx->parser->scanner, &token, negative, &number));
        return gr_int(ctx, number, out);
    }
    struct lang_digits text;
    struct base_src src;
    CN_TRY(bind_digits(ctx->parser->scanner, &token, negative, &text, &src));
    value.tag = FMT_TAG_FLOAT;
    CN_TRY(val_float_parse(&src, &value.u.f));
    return gr_const(ctx, ast->offset, &value, out);
}

/* The source text of a call's name as a string constant: the member of an enum token. */
static cn_status word_expr(struct lower_ctx *ctx, const struct lang_ast *ast, plan_ref *out)
{
    char text[65];
    CN_TRY(gremlin_text(ctx->parser, ast->offset, ast->len, text, sizeof text));
    char *paren = strchr(text, '(');
    if (paren != nullptr) *paren = '\0';
    return gr_cstring(ctx, text, out);
}

/* A parameter: its index, in order of first use. */
cn_status gr_param_index(struct lower_ctx *ctx, const struct lang_ast *ast, uint64_t *index, plan_ref *name)
{
    CN_TRY(gr_raw_name(ctx, ast->offset, ast->len, 0, name));
    if (ctx->binder != nullptr)
        return bind_name_index_find(ctx->binder, &ctx->state->param_index, &ctx->state->params, *name, index);
    uint64_t count = 0;
    CN_TRY(plan_list_count(ctx->arena, ctx->state->params, &count));
    *index = count;
    for (uint64_t i = 0; i < count; i++) {
        plan_ref known = 0;
        CN_TRY(plan_list_get(ctx->arena, ctx->state->params, i, &known));
        if (gr_name_equal(ctx, known, *name)) {
            *index = i;
            return CN_OK;
        }
    }
    return plan_list_append(ctx->arena, &ctx->state->params, *name);
}

static cn_status param_expr(struct lower_ctx *ctx, const struct lang_ast *ast, plan_ref *out)
{
    plan_ref name = 0;
    uint64_t index = 0;
    CN_TRY(gr_param_index(ctx, ast, &index, &name));
    return gr_expr(ctx->arena, PLAN_EXPR_PARAM, 0, index, name, out);
}

cn_status gr_id_list(struct step_ctx *step, plan_ref ref, struct lower_subs *subs, plan_ref *out)
{
    struct lower_ctx *ctx = step->ctx;
    *out = 0;
    struct lang_ast ast;
    CN_TRY(gremlin_ast_get(ctx->arena, ref, &ast));
    if (ast.kind == GREMLIN_AST_LIST || ast.kind == GREMLIN_AST_SET) return gr_value(step, ref, 0, subs, out);
    plan_ref receiver = 0;
    if (ast.kind == GREMLIN_AST_CALL && ast.children != 0)
        CN_TRY(plan_list_get(ctx->arena, ast.children, 0, &receiver));
    if (ast.kind != GREMLIN_AST_CALL || ast.op != 0 || receiver != 0 || (ast.flags & GREMLIN_CALL_PARENS) != 0)
        return CN_OK;
    if (ctx->state->param == nullptr) return CN_OK;
    uint64_t index = 0;
    plan_ref name = 0;
    CN_TRY(gr_param_index(ctx, &ast, &index, &name));
    val_ref value;
    CN_TRY(ctx->state->param(ctx->state->param_ctx, (uint32_t)index, &value));
    ctx->state->value_keyed = 1;
    if (value.tag != FMT_TAG_LIST) return CN_OK;
    return gr_expr(ctx->arena, PLAN_EXPR_PARAM, 0, index, name, out);
}

/* A map key's name record: a string, or a T or Direction token as ~id, ~label, ~key, ~value, ~out, ~in. */
cn_status gr_map_key(struct lower_ctx *ctx, plan_ref key, plan_ref *name)
{
    struct lang_ast ast;
    CN_TRY(gremlin_ast_get(ctx->arena, key, &ast));
    bool paren = ast.kind == GREMLIN_AST_PAREN;
    if (paren) {
        CN_TRY(plan_list_get(ctx->arena, ast.children, 0, &key));
        CN_TRY(gremlin_ast_get(ctx->arena, key, &ast));
    }
    bool is_string = false;
    CN_TRY(gr_string_name(ctx, key, FMT_NAME_PROPERTY, &is_string, name));
    if (is_string) return CN_OK;
    plan_ref receiver = 0;
    if (ast.kind == GREMLIN_AST_CALL) CN_TRY(plan_list_get(ctx->arena, ast.children, 0, &receiver));
    /* Groovy reads [name: 1] as the string "name"; only (id), in parentheses, is the T token. */
    bool naked = !paren && ast.kind == GREMLIN_AST_CALL && (ast.flags & GREMLIN_CALL_PARENS) == 0 && receiver == 0;
    if (naked) return gr_raw_name(ctx, ast.offset, ast.len, FMT_NAME_PROPERTY, name);
    uint16_t member = 0;
    CN_TRY(gr_enum(ctx->arena, key, GREMLIN_ENUM_T, &member));
    if (member == 0) CN_TRY(gr_enum(ctx->arena, key, GREMLIN_ENUM_DIRECTION, &member));
    if (member == 0) {
        *name = 0;
        return CN_OK;
    }
    char word[24];
    CN_TRY(gremlin_text(ctx->parser, ast.offset, ast.len, word, sizeof word));
    const char *dot = strrchr(word, '.');
    const char *member_text = dot != nullptr ? dot + 1 : word;
    char tilde[24] = "~";
    for (uint32_t i = 0; member_text[i] != '\0' && i + 2 < sizeof tilde; i++)
        tilde[i + 1] = (char)(member_text[i] | 0x20);
    return gr_name(ctx, (const uint8_t *)tilde, (uint32_t)strlen(tilde), 0, name);
}

/* One pending item of a collection: its tree node, and the expression to which it is appended. */
struct value_work {
    plan_ref below;
    plan_ref node;
    plan_ref parent;
    plan_ref key;      /* for a map entry: the key's name record */
    plan_ref key_node; /* a key expression when the key is not a name */
};

/* A leaf value, or the empty container of a collection whose items are queued. */
static cn_status value_one(struct step_ctx *step, plan_ref ref, uint32_t role, uint32_t start, struct lower_subs *subs,
                           plan_ref *out, plan_ref *queue)
{
    struct lower_ctx *ctx = step->ctx;
    struct plan_arena *arena = ctx->arena;
    struct lang_ast ast;
    CN_TRY(gremlin_ast_get(arena, ref, &ast));
    for (;;) {
        // single(v), list(v) and set(v), a cardinality around its value.
        bool wrapped = ast.kind == GREMLIN_AST_CALL && (ast.flags & GREMLIN_CALL_PARENS) &&
                       (ast.op == GREMLIN_KW_SINGLE || ast.op == GREMLIN_KW_LIST || ast.op == GREMLIN_KW_SET);
        if (!wrapped && ast.kind != GREMLIN_AST_PAREN) break;
        if (wrapped)
            CN_TRY(gr_arg(arena, &ast, 0, &ref));
        else
            CN_TRY(plan_list_get(arena, ast.children, 0, &ref));
        CN_TRY(gremlin_ast_get(arena, ref, &ast));
    }
    *out = 0;
    switch (ast.kind) {
    case LANG_AST_LITERAL: return gr_literal(ctx, &ast, out);
    case GREMLIN_AST_MAP_EMPTY: return gr_expr(arena, PLAN_EXPR_MAP, 0, 0, 0, out);
    case GREMLIN_AST_LIST:
    case GREMLIN_AST_SET: {
        uint64_t count = 0;
        if (ast.children != 0) CN_TRY(plan_list_count(arena, ast.children, &count));
        bool map = false;
        if (count > 0) {
            plan_ref first = 0;
            struct lang_ast first_ast;
            CN_TRY(plan_list_get(arena, ast.children, 0, &first));
            CN_TRY(gremlin_ast_get(arena, first, &first_ast));
            map = first_ast.kind == GREMLIN_AST_ENTRY;
        }
        plan_ref items = 0;
        CN_TRY(gr_expr(arena, map ? PLAN_EXPR_MAP : PLAN_EXPR_LIST, 0, 0, 0, &items));
        *out = items;
        // A set literal is its items, once each, as a set.
        if (ast.kind == GREMLIN_AST_SET && !map) CN_TRY(gr_call_expr(ctx, &ast, "dedup:local", &items, 1, out));
        // The last item is queued first, so items are appended in order.
        for (uint64_t i = count; i > 0; i--) {
            struct value_work work = {.below = *queue, .parent = items};
            CN_TRY(plan_list_get(arena, ast.children, i - 1, &work.node));
            if (map) {
                struct lang_ast entry;
                plan_ref key = 0;
                CN_TRY(gremlin_ast_get(arena, work.node, &entry));
                if (entry.kind != GREMLIN_AST_ENTRY)
                    return refuse_at(ctx, entry.offset, "a map mixes entries and values");
                CN_TRY(plan_list_get(arena, entry.children, 0, &key));
                CN_TRY(plan_list_get(arena, entry.children, 1, &work.node));
                CN_TRY(gr_map_key(ctx, key, &work.key));
                if (!work.key) work.key_node = key;
            }
            CN_TRY(plan_arena_new(arena, &work, sizeof work, queue));
        }
        return CN_OK;
    }
    case GREMLIN_AST_CALL: break;
    default: return CN_ERR_INTERNAL;
    }
    switch (ast.op) {
    case GREMLIN_KW_TRUE: return gr_bool(ctx, true, out);
    case GREMLIN_KW_FALSE: return gr_bool(ctx, false, out);
    case GREMLIN_KW_NULL: {
        val_ref null_value = {.tag = FMT_TAG_NULL};
        return gr_const(ctx, ast.offset, &null_value, out);
    }
    case GREMLIN_KW_NAN: {
        val_ref nan_value = {.tag = FMT_TAG_FLOAT, .u.f = NAN};
        return gr_const(ctx, ast.offset, &nan_value, out);
    }
    case GREMLIN_KW_INFINITY: {
        val_ref inf_value = {.tag = FMT_TAG_FLOAT, .u.f = INFINITY};
        return gr_const(ctx, ast.offset, &inf_value, out);
    }
    default: break;
    }
    if (gr_is_traversal(arena, ref)) {
        plan_ref plan = 0;
        struct lower_request request = gr_request_of(ref, role, HAND_SUB);
        request.start_col = start;        // PLAN_COL_NONE: from the current traverser
        request.extra_cols = subs->count; // the earlier sub-plans' columns, placed before this one's Apply
        CN_TRY(gr_child(step, &request, &plan));
        if (step->planning) {
            subs->count++;
            return gr_expr(arena, PLAN_EXPR_CONST, 0, 0, 0, out);
        }
        return gr_sub(arena, subs, plan, PLAN_SUBQUERY_VALUE, out);
    }
    plan_ref receiver = 0;
    if (ast.children != 0) CN_TRY(plan_list_get(arena, ast.children, 0, &receiver));
    if (ast.op == 0 && receiver == 0 && (ast.flags & GREMLIN_CALL_PARENS) == 0) return param_expr(ctx, &ast, out);
    if (ast.flags & GREMLIN_CALL_PARENS) {
        uint64_t args = 0;
        CN_TRY(gr_args(arena, &ast, &args));
        // datetime('...'), UUID('...') and enum members that take a value: a registry conversion of the text.
        bool datetime = ast.op == GREMLIN_KW_DATETIME || ast.op == GREMLIN_KW_DATETIMEC;
        if ((datetime || ast.op == GREMLIN_KW_UUID) && args <= 1) {
            plan_ref text = 0;
            if (args == 1) {
                plan_ref arg = 0;
                struct lang_ast text_ast;
                CN_TRY(gr_arg(arena, &ast, 0, &arg));
                CN_TRY(gremlin_ast_get(arena, arg, &text_ast));
                if (text_ast.kind != LANG_AST_LITERAL) return gr_unsupported(ctx, &ast);
                CN_TRY(gr_literal(ctx, &text_ast, &text));
            } else {
                val_ref null_value = {.tag = FMT_TAG_NULL};
                CN_TRY(gr_const(ctx, ast.offset, &null_value, &text));
            }
            return gr_call_expr(ctx, &ast, ast.op == GREMLIN_KW_UUID ? "uuid" : "datetime", &text, 1, out);
        }
        return gr_unsupported(ctx, &ast);
    }
    return word_expr(ctx, &ast, out);
}

cn_status gr_value(struct step_ctx *step, plan_ref ref, uint32_t role, struct lower_subs *subs, plan_ref *out)
{
    return gr_value_from(step, ref, role, PLAN_COL_NONE, subs, out);
}

cn_status gr_value_from(struct step_ctx *step, plan_ref ref, uint32_t role, uint32_t start, struct lower_subs *subs,
                        plan_ref *out)
{
    struct plan_arena *arena = step->ctx->arena;
    plan_ref queue = 0;
    CN_TRY(value_one(step, ref, role, start, subs, out, &queue));
    while (queue != 0) {
        struct value_work work;
        CN_TRY(plan_arena_read(arena, queue, &work, sizeof work));
        queue = work.below;
        plan_ref item = 0;
        CN_TRY(value_one(step, work.node, role, start, subs, &item, &queue));
        if (work.key || work.key_node) {
            plan_ref entry = 0;
            CN_TRY(gr_expr(arena, PLAN_EXPR_PROP, work.key_node ? PLAN_PROP_PAIR : 0, PLAN_ID_ANY, work.key, &entry));
            if (work.key_node) {
                plan_ref key = 0;
                CN_TRY(value_one(step, work.key_node, role, start, subs, &key, &queue));
                CN_TRY(gr_expr_child(arena, entry, key));
            }
            CN_TRY(gr_expr_child(arena, entry, item));
            item = entry;
        }
        CN_TRY(gr_expr_child(arena, work.parent, item));
    }
    return CN_OK;
}

/* Predicates */

static uint8_t compare_op(uint16_t keyword)
{
    switch (keyword) {
    case GREMLIN_KW_EQ: return PLAN_CMP_EQ;
    case GREMLIN_KW_NEQ: return PLAN_CMP_NE;
    case GREMLIN_KW_LT: return PLAN_CMP_LT;
    case GREMLIN_KW_LTE: return PLAN_CMP_LE;
    case GREMLIN_KW_GT: return PLAN_CMP_GT;
    case GREMLIN_KW_GTE: return PLAN_CMP_GE;
    default: return 0;
    }
}

/* A predicate's argument: a value or, under where(), the value of the step label or side effect that it names. */
static cn_status pred_value(struct step_ctx *step, plan_ref arg, struct lower_subs *subs, plan_ref *out,
                            bool *collection)
{
    *collection = false;
    if (step->pred_arg != nullptr) return step->pred_arg(step, arg, subs, out, collection);
    CN_TRY(gr_value(step, arg, 0, subs, out));
    return step->id_values ? gr_id_given(step, out) : CN_OK;
}

cn_status gr_id_given(struct step_ctx *step, plan_ref *value)
{
    const plan_ref arg = *value;
    return gr_call_expr(step->ctx, &step->call, "id:given", &arg, 1, value);
}

/* within() and without(): one list or collection argument, or the arguments as the list. */
static cn_status member_list(struct step_ctx *step, const struct lang_ast *call, struct lower_subs *subs, plan_ref *out)
{
    struct plan_arena *arena = step->ctx->arena;
    uint64_t args = 0;
    CN_TRY(gr_args(arena, call, &args));
    if (args == 1 && step->pred_arg == nullptr) {
        plan_ref arg = 0;
        struct lang_ast ast;
        CN_TRY(gr_arg(arena, call, 0, &arg));
        CN_TRY(gremlin_ast_get(arena, arg, &ast));
        bool list = ast.kind == GREMLIN_AST_LIST || ast.kind == GREMLIN_AST_SET ||
                    (ast.kind == GREMLIN_AST_CALL && ast.op == 0 && (ast.flags & GREMLIN_CALL_PARENS) == 0);
        if (list) CN_TRY(gr_value(step, arg, 0, subs, out));
        if (list) return step->id_values ? gr_id_given(step, out) : CN_OK;
    }
    CN_TRY(gr_expr(arena, PLAN_EXPR_LIST, 0, 0, 0, out));
    for (uint64_t i = 0; i < args; i++) {
        plan_ref arg = 0, item = 0;
        bool collection = false;
        CN_TRY(gr_arg(arena, call, i, &arg));
        CN_TRY(pred_value(step, arg, subs, &item, &collection));
        if (collection && args == 1) {
            *out = item;
            return CN_OK;
        }
        CN_TRY(gr_expr_child(arena, *out, item));
    }
    return CN_OK;
}

static const char *const declared_gtypes[] = {"BYTE", "SHORT", "INT", "LONG", "GRAPH", "SET", "TREE"};
static_assert(sizeof declared_gtypes / sizeof declared_gtypes[0] == DECLARED_TREE);

uint8_t gr_declared_gtype(uint16_t gtype)
{
    switch (gtype) {
    case GREMLIN_KW_BYTE:
    case GREMLIN_KW_BYTEU: return DECLARED_BYTE;
    case GREMLIN_KW_SHORT:
    case GREMLIN_KW_SHORTU: return DECLARED_SHORT;
    case GREMLIN_KW_INT:
    case GREMLIN_KW_INTU: return DECLARED_INT;
    case GREMLIN_KW_LONG:
    case GREMLIN_KW_LONGU: return DECLARED_LONG;
    default: return 0;
    }
}

static const char *text_predicate(uint16_t keyword)
{
    switch (keyword) {
    case GREMLIN_KW_CONTAINING: return "containing";
    case GREMLIN_KW_NOTCONTAINING: return "notContaining";
    case GREMLIN_KW_STARTINGWITH: return "startingWith";
    case GREMLIN_KW_NOTSTARTINGWITH: return "notStartingWith";
    case GREMLIN_KW_ENDINGWITH: return "endingWith";
    case GREMLIN_KW_NOTENDINGWITH: return "notEndingWith";
    case GREMLIN_KW_REGEX: return "regex";
    case GREMLIN_KW_NOTREGEX: return "notRegex";
    case GREMLIN_KW_TYPEOF: return "typeOf";
    default: return nullptr;
    }
}

/* A pending predicate: the chain at node, applied to value and appended to parent (or stored at the root). */
struct pred_work {
    plan_ref below;
    plan_ref node;
    plan_ref parent;
};

/* One base predicate name(args) over value. *nested is a predicate argument that is still to be lowered (not(p)). */
static cn_status base_predicate(struct step_ctx *step, plan_ref value, const struct lang_ast *call,
                                struct lower_subs *subs, plan_ref *out, plan_ref *nested)
{
    struct lower_ctx *ctx = step->ctx;
    struct plan_arena *arena = ctx->arena;
    uint64_t args = 0;
    CN_TRY(gr_args(arena, call, &args));
    *nested = 0;
    uint8_t cmp = compare_op(call->op);
    plan_ref first = 0, second = 0, low = 0, high = 0, left = 0, right = 0;
    bool collection = false;
    if (args > 0) CN_TRY(gr_arg(arena, call, 0, &first));
    if (args > 1) CN_TRY(gr_arg(arena, call, 1, &second));
    if (cmp != 0 && args == 1) {
        CN_TRY(pred_value(step, first, subs, &low, &collection));
        return gr_expr2(arena, PLAN_EXPR_COMPARE, cmp, value, low, out);
    }
    switch (call->op) {
    case GREMLIN_KW_WITHIN:
    case GREMLIN_KW_WITHOUT: {
        plan_ref list = 0, member = 0;
        CN_TRY(member_list(step, call, subs, &list));
        CN_TRY(gr_expr2(arena, PLAN_EXPR_IN, 0, value, list, &member));
        if (call->op == GREMLIN_KW_WITHIN) {
            *out = member;
            return CN_OK;
        }
        return gr_expr2(arena, PLAN_EXPR_NOT, 0, member, 0, out);
    }
    case GREMLIN_KW_BETWEEN:
    case GREMLIN_KW_INSIDE:
    case GREMLIN_KW_OUTSIDE:
        if (args != 2) break;
        CN_TRY(pred_value(step, first, subs, &low, &collection));
        CN_TRY(pred_value(step, second, subs, &high, &collection));
        if (call->op == GREMLIN_KW_OUTSIDE) {
            CN_TRY(gr_expr2(arena, PLAN_EXPR_COMPARE, PLAN_CMP_LT, value, low, &left));
            CN_TRY(gr_expr2(arena, PLAN_EXPR_COMPARE, PLAN_CMP_GT, value, high, &right));
            return gr_expr2(arena, PLAN_EXPR_OR, 0, left, right, out);
        }
        CN_TRY(gr_expr2(arena, PLAN_EXPR_COMPARE, call->op == GREMLIN_KW_BETWEEN ? PLAN_CMP_GE : PLAN_CMP_GT, value,
                        low, &left));
        CN_TRY(gr_expr2(arena, PLAN_EXPR_COMPARE, PLAN_CMP_LT, value, high, &right));
        return gr_expr2(arena, PLAN_EXPR_AND, 0, left, right, out);
    case GREMLIN_KW_NOT:
        if (args != 1) break;
        CN_TRY(gr_expr(arena, PLAN_EXPR_NOT, 0, 0, 0, out));
        *nested = first;
        return CN_OK;
    default: {
        const char *name = text_predicate(call->op);
        if (name == nullptr || args != 1) break;
        CN_TRY(pred_value(step, first, subs, &low, &collection));
        plan_ref call_args[3] = {value, low, 0};
        const struct lower_row *row = &step->frame->row;
        struct plan_expr expr;
        CN_TRY(plan_arena_read(arena, value, &expr, sizeof expr));
        bool declared = call->op == GREMLIN_KW_TYPEOF && row->gtype != 0 && row->cur_col == row->gtype_col &&
                        expr.kind == PLAN_EXPR_COLUMN && expr.arg == row->gtype_col;
        if (declared) CN_TRY(gr_cstring(ctx, declared_gtypes[row->gtype - 1], &call_args[2]));
        return gr_call_expr(ctx, call, name, call_args, declared ? 3 : 2, out);
    }
    }
    return gr_refuse(ctx, CN_ERR_UNSUPPORTED, call, "%s() is not a predicate here");
}

/* One predicate chain: [P. | TextP.] name(args), then .and(p), .or(p), .negate(); nested predicates are queued. */
static cn_status predicate_chain(struct step_ctx *step, plan_ref value, plan_ref last, struct lower_subs *subs,
                                 plan_ref *out, plan_ref *queue)
{
    struct plan_arena *arena = step->ctx->arena;
    plan_ref list = 0;
    uint64_t from = 0, end = 0;
    CN_TRY(gr_chain(arena, last, &list, &from, &end));
    uint64_t i = 0;
    struct lang_ast call;
    plan_ref ref = 0;
    CN_TRY(plan_list_get(arena, list, 0, &ref));
    CN_TRY(gremlin_ast_get(arena, ref, &call));
    if (call.op == GREMLIN_KW_P || call.op == GREMLIN_KW_TEXTP) {
        i = 1;
        CN_TRY(plan_list_get(arena, list, 1, &ref));
        CN_TRY(gremlin_ast_get(arena, ref, &call));
    }
    if ((call.flags & GREMLIN_CALL_PARENS) == 0) {
        // A bare value is equality.
        plan_ref constant = 0;
        bool collection = false;
        CN_TRY(pred_value(step, ref, subs, &constant, &collection));
        return gr_expr2(arena, PLAN_EXPR_COMPARE, PLAN_CMP_EQ, value, constant, out);
    }
    plan_ref nested = 0, mine = 0;
    CN_TRY(base_predicate(step, value, &call, subs, out, &nested));
    if (nested != 0) {
        struct pred_work work = {.below = mine, .node = nested, .parent = *out};
        CN_TRY(plan_arena_new(arena, &work, sizeof work, &mine));
    }
    for (i++; i < end; i++) {
        CN_TRY(plan_list_get(arena, list, i, &ref));
        CN_TRY(gremlin_ast_get(arena, ref, &call));
        if (call.op == GREMLIN_KW_NEGATE) {
            CN_TRY(gr_expr2(arena, PLAN_EXPR_NOT, 0, *out, 0, out));
            continue;
        }
        if (call.op != GREMLIN_KW_AND && call.op != GREMLIN_KW_OR) return CN_ERR_INTERNAL;
        CN_TRY(gr_expr2(arena, call.op == GREMLIN_KW_AND ? PLAN_EXPR_AND : PLAN_EXPR_OR, 0, *out, 0, out));
        struct pred_work work = {.below = mine, .parent = *out};
        CN_TRY(gr_arg(arena, &call, 0, &work.node));
        CN_TRY(plan_arena_new(arena, &work, sizeof work, &mine));
    }
    // Put onto the queue in reverse, so that the chain's predicates are lowered left to right and where() gives their
    // labels the by() modulators in that order.
    while (mine != 0) {
        struct pred_work work;
        CN_TRY(plan_arena_read(arena, mine, &work, sizeof work));
        plan_ref next = work.below;
        work.below = *queue;
        CN_TRY(plan_arena_write(arena, mine, &work, sizeof work));
        *queue = mine;
        mine = next;
    }
    return CN_OK;
}

cn_status gr_predicate(struct step_ctx *step, plan_ref value, plan_ref pred, struct lower_subs *subs, plan_ref *out)
{
    struct plan_arena *arena = step->ctx->arena;
    plan_ref queue = 0;
    CN_TRY(predicate_chain(step, value, pred, subs, out, &queue));
    while (queue != 0) {
        struct pred_work work;
        CN_TRY(plan_arena_read(arena, queue, &work, sizeof work));
        queue = work.below;
        plan_ref item = 0;
        CN_TRY(predicate_chain(step, value, work.node, subs, &item, &queue));
        CN_TRY(gr_expr_child(arena, work.parent, item));
    }
    return CN_OK;
}
