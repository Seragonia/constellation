/* Gremlin lowering: a checked query into plan operators. A traverser is a row (lower_row); each step reads and
 * extends it. Nested traversals are frames on an arena stack, never C recursion: a step first asks for its nested
 * traversals, they are lowered as child frames, then the step builds its operators around their plans. */
#include "lower_internal.h"

#include "fmt.h"

#include <stdio.h>
#include <string.h>

cn_status gr_read(struct plan_arena *arena, plan_ref ref, void *out, uint32_t bytes)
{
    void *ptr = nullptr;
    CN_TRY(plan_arena_pin(arena, ref, &ptr));
    memcpy(out, ptr, bytes);
    plan_arena_unpin(arena, ref);
    return CN_OK;
}

cn_status gr_write(struct plan_arena *arena, plan_ref ref, const void *source, uint32_t bytes)
{
    void *ptr = nullptr;
    CN_TRY(plan_arena_pin(arena, ref, &ptr));
    memcpy(ptr, source, bytes);
    plan_arena_unpin(arena, ref);
    return CN_OK;
}

cn_status gr_new(struct plan_arena *arena, const void *record, uint32_t bytes, plan_ref *out)
{
    CN_TRY(plan_arena_alloc(arena, bytes, out));
    return gr_write(arena, *out, record, bytes);
}

cn_status gr_node(struct plan_arena *arena, uint16_t oper, plan_ref input, uint32_t bytes, const void *record,
                  plan_ref *out)
{
    CN_TRY(plan_node_new(arena, oper, out));
    if (input != 0) CN_TRY(plan_node_child_add(arena, *out, input));
    if (bytes == 0) return CN_OK;
    plan_ref params = 0;
    CN_TRY(gr_new(arena, record, bytes, &params));
    struct plan_node *pinned = nullptr;
    CN_TRY(plan_node_pin(arena, *out, &pinned));
    pinned->params = params;
    plan_node_unpin(arena, *out);
    return CN_OK;
}

cn_status gr_node_flags(struct plan_arena *arena, plan_ref node, uint8_t flags, uint8_t join_kind)
{
    struct plan_node *pinned = nullptr;
    CN_TRY(plan_node_pin(arena, node, &pinned));
    pinned->flags |= flags;
    if (join_kind != 0) pinned->join_kind = join_kind;
    plan_node_unpin(arena, node);
    return CN_OK;
}

cn_status gr_expr(struct plan_arena *arena, uint8_t kind, uint8_t oper, uint64_t arg, uint64_t aux, plan_ref *out)
{
    struct plan_expr expr = {.kind = kind,
                             .op = oper,
                             .arg = arg,
                             .aux = aux,
                             .type = {.tags = PLAN_TYPE_ANY_TAGS, .flags = PLAN_TYPE_NULLABLE}};
    return gr_new(arena, &expr, sizeof expr, out);
}

cn_status gr_expr_child(struct plan_arena *arena, plan_ref expr, plan_ref child)
{
    struct plan_expr *pinned = nullptr;
    CN_TRY(plan_arena_pin(arena, expr, (void **)&pinned));
    plan_ref children = pinned->children;
    plan_arena_unpin(arena, expr);
    CN_TRY(plan_list_append(arena, &children, child));
    CN_TRY(plan_arena_pin(arena, expr, (void **)&pinned));
    pinned->children = children;
    pinned->child_count++;
    plan_arena_unpin(arena, expr);
    return CN_OK;
}

cn_status gr_expr2(struct plan_arena *arena, uint8_t kind, uint8_t oper, plan_ref left, plan_ref right, plan_ref *out)
{
    CN_TRY(gr_expr(arena, kind, oper, 0, 0, out));
    if (left != 0) CN_TRY(gr_expr_child(arena, *out, left));
    if (right != 0) CN_TRY(gr_expr_child(arena, *out, right));
    return CN_OK;
}

cn_status gr_column(struct plan_arena *arena, uint32_t col, plan_ref *out)
{
    return gr_expr(arena, PLAN_EXPR_COLUMN, 0, col, 0, out);
}

cn_status gr_sub(struct plan_arena *arena, struct lower_subs *subs, plan_ref plan, uint8_t oper, plan_ref *out)
{
    CN_TRY(gr_expr(arena, PLAN_EXPR_SUBQUERY, oper, subs->count, 0, out));
    CN_TRY(plan_list_append(arena, &subs->plans, plan));
    CN_TRY(plan_list_append(arena, &subs->exprs, *out));
    subs->count++;
    return CN_OK;
}

cn_status gr_union(struct lower_ctx *ctx, plan_ref branches, uint32_t width, plan_ref *out)
{
    struct plan_arena *arena = ctx->arena;
    uint64_t count = 0;
    CN_TRY(plan_list_count(arena, branches, &count));
    CN_TRY(plan_node_new(arena, PLAN_OP_UNION, out));
    CN_TRY(gr_node_flags(arena, *out, PLAN_NODE_ORDERED_BRANCHES, 0));
    struct plan_set_op record = {.by_name = PLAN_UNION_BY_POSITION};
    for (uint64_t i = 0; i < count; i++) {
        plan_ref branch = 0, map = 0;
        CN_TRY(plan_list_get(arena, branches, i, &branch));
        CN_TRY(plan_node_child_add(arena, *out, branch));
        for (uint32_t col = 0; col < width; col++) CN_TRY(plan_list_append(arena, &map, col));
        CN_TRY(plan_list_append(arena, &record.columns, map));
    }
    plan_ref params = 0;
    CN_TRY(gr_new(arena, &record, sizeof record, &params));
    struct plan_node *pinned = nullptr;
    CN_TRY(plan_node_pin(arena, *out, &pinned));
    pinned->params = params;
    plan_node_unpin(arena, *out);
    return CN_OK;
}

/* The inner plan of one sub-plan: EXISTS as is, VALUE its first value or null, COUNT and COLLECT one aggregate. */
static cn_status sub_inner(struct lower_ctx *ctx, plan_ref plan, uint8_t oper, plan_ref *out)
{
    struct plan_arena *arena = ctx->arena;
    *out = plan;
    if (oper == PLAN_SUBQUERY_EXISTS) return CN_OK;
    plan_ref first = 0;
    CN_TRY(gr_column(arena, 0, &first));
    if (oper == PLAN_SUBQUERY_COUNT || oper == PLAN_SUBQUERY_COLLECT) {
        plan_ref item = 0;
        struct plan_aggregate record = {0};
        CN_TRY(gr_agg_item(ctx, ctx->call, oper == PLAN_SUBQUERY_COUNT ? "count" : "fold", &first, 1, &item));
        CN_TRY(plan_list_append(arena, &record.functions, item));
        return gr_node(arena, PLAN_OP_AGGREGATE, plan, sizeof record, &record, out);
    }
    // The first value, else one null row: an ordered Union of the sub-plan and a null, cut to one row.
    val_ref null_value = {.tag = FMT_TAG_NULL};
    plan_ref null_expr = 0, row = 0, values = 0, both = 0, branches = 0, one = 0;
    CN_TRY(gr_const(ctx, 0, &null_value, &null_expr));
    CN_TRY(plan_list_append(arena, &row, null_expr));
    struct plan_values none = {.n_rows = 1, .n_cols = 1};
    CN_TRY(plan_list_append(arena, &none.rows, row));
    CN_TRY(gr_node(arena, PLAN_OP_VALUES, 0, sizeof none, &none, &values));
    CN_TRY(plan_list_append(arena, &branches, plan));
    CN_TRY(plan_list_append(arena, &branches, values));
    CN_TRY(gr_union(ctx, branches, 1, &both));
    CN_TRY(gr_int(ctx, 1, &one));
    struct plan_limit limit = {.limit = one};
    return gr_node(arena, PLAN_OP_LIMIT, both, sizeof limit, &limit, out);
}

cn_status gr_place(struct lower_ctx *ctx, plan_ref *current, uint32_t *n_cols, struct lower_subs *subs)
{
    struct plan_arena *arena = ctx->arena;
    for (uint32_t i = 0; subs != nullptr && i < subs->count; i++) {
        plan_ref plan = 0, expr_ref = 0, inner = 0, apply = 0;
        CN_TRY(plan_list_get(arena, subs->plans, i, &plan));
        CN_TRY(plan_list_get(arena, subs->exprs, i, &expr_ref));
        struct plan_expr expr;
        CN_TRY(gr_read(arena, expr_ref, &expr, sizeof expr));
        CN_TRY(sub_inner(ctx, plan, expr.op, &inner));
        bool exists = expr.op == PLAN_SUBQUERY_EXISTS;
        struct plan_apply record = {.mark_col = exists ? *n_cols : PLAN_COL_NONE};
        for (uint32_t col = 0; col < *n_cols; col++) CN_TRY(plan_list_append(arena, &record.arguments, col));
        CN_TRY(gr_node(arena, PLAN_OP_APPLY, *current, sizeof record, &record, &apply));
        CN_TRY(plan_node_child_add(arena, apply, inner));
        CN_TRY(gr_node_flags(arena, apply, PLAN_NODE_ONE_ROW_PER_CHUNK, exists ? PLAN_JOIN_MARK : PLAN_JOIN_INNER));
        *current = apply;
        // The expression becomes the column the Apply adds.
        expr.kind = PLAN_EXPR_COLUMN;
        expr.op = 0;
        expr.arg = (*n_cols)++;
        CN_TRY(gr_write(arena, expr_ref, &expr, sizeof expr));
    }
    if (subs != nullptr) *subs = (struct lower_subs){0};
    return CN_OK;
}

cn_status gr_refuse(struct lower_ctx *ctx, cn_status code, const struct lang_ast *call, const char *format)
{
    char name[65], message[256];
    CN_TRY(gremlin_text(ctx->parser, call->offset, call->len, name, sizeof name));
    char *paren = strchr(name, '(');
    if (paren != nullptr) *paren = '\0';
    (void)snprintf(message, sizeof message, format, name);
    return gremlin_error(ctx->parser, code, GREMLIN_DETAIL_NOT_SUPPORTED,
                         code == CN_ERR_UNSUPPORTED ? CN_DIAG_UNSUPPORTED : CN_DIAG_NOT_ALLOWED, call->offset, message);
}

cn_status gr_unsupported(struct lower_ctx *ctx, const struct lang_ast *call)
{
    return gr_refuse(ctx, CN_ERR_UNSUPPORTED, call, "unsupported arguments or modulators for %s()");
}

cn_status gr_func_id(struct lower_ctx *ctx, const struct lang_ast *site, const char *name, uint32_t argc, uint32_t *id)
{
    if (ctx->binder != nullptr && ctx->binder->funcs != nullptr) {
        size_t len = strlen(name);
        plan_ref bytes = 0;
        CN_TRY(gr_new(ctx->arena, name, (uint32_t)len, &bytes));
        struct lang_name key = {.len = len, .u.inline_bytes = bytes};
        const struct func_entry *entry = nullptr;
        cn_status status = bind_func_lookup(ctx->binder, CN_LANG_GREMLIN, &key, argc, &entry, id);
        if (status != CN_ERR_NOT_FOUND) return status;
    }
    char message[192];
    (void)snprintf(message, sizeof message,
                   "the Gremlin step needs the registry function %s with %u arguments, which is not registered",
                   name, argc);
    return gremlin_error(ctx->parser, CN_ERR_UNSUPPORTED, GREMLIN_DETAIL_NOT_SUPPORTED, CN_DIAG_UNSUPPORTED,
                         site->offset, message);
}

cn_status gr_call_expr(struct lower_ctx *ctx, const struct lang_ast *site, const char *name, const plan_ref *args,
                       uint32_t argc, plan_ref *out)
{
    uint32_t id = 0;
    CN_TRY(gr_func_id(ctx, site, name, argc, &id));
    CN_TRY(gr_expr(ctx->arena, PLAN_EXPR_CALL, 0, id, 0, out));
    for (uint32_t i = 0; i < argc; i++) CN_TRY(gr_expr_child(ctx->arena, *out, args[i]));
    return CN_OK;
}

/* gr_call_expr over an arena list of arguments, for calls with any number of them. */
cn_status gr_call_list(struct lower_ctx *ctx, const struct lang_ast *site, const char *name, plan_ref args, plan_ref *out)
{
    uint64_t argc = 0;
    CN_TRY(plan_list_count(ctx->arena, args, &argc));
    if (argc > UINT16_MAX) return gr_unsupported(ctx, site);
    uint32_t id = 0;
    CN_TRY(gr_func_id(ctx, site, name, (uint32_t)argc, &id));
    CN_TRY(gr_expr(ctx->arena, PLAN_EXPR_CALL, 0, id, 0, out));
    for (uint64_t i = 0; i < argc; i++) {
        plan_ref arg = 0;
        CN_TRY(plan_list_get(ctx->arena, args, i, &arg));
        CN_TRY(gr_expr_child(ctx->arena, *out, arg));
    }
    return CN_OK;
}

cn_status gr_agg_item(struct lower_ctx *ctx, const struct lang_ast *site, const char *name, const plan_ref *args,
                      uint32_t argc, plan_ref *out)
{
    struct plan_agg_item item = {0};
    CN_TRY(gr_func_id(ctx, site, name, argc, &item.func));
    for (uint32_t i = 0; i < argc; i++) CN_TRY(plan_list_append(ctx->arena, &item.args, args[i]));
    return gr_new(ctx->arena, &item, sizeof item, out);
}

cn_status gr_arg(struct plan_arena *arena, const struct lang_ast *call, uint64_t index, plan_ref *out)
{
    return plan_list_get(arena, call->children, index + 1, out);
}

cn_status gr_args(struct plan_arena *arena, const struct lang_ast *call, uint64_t *out)
{
    *out = 0;
    if (call->children == 0) return CN_OK;
    CN_TRY(plan_list_count(arena, call->children, out));
    if (*out > 0) (*out)--;
    return CN_OK;
}

uint8_t gr_slot(const struct lang_ast *call, uint64_t index)
{
    uint32_t alt = call->flags >> GREMLIN_ALT_SHIFT;
    if (alt == 0) return 0;
    const struct gremlin_alt *form = &gremlin_alts[alt - 1];
    if (form->slot_count == 0) return 0;
    uint64_t slot = index < form->slot_count ? index : form->slot_count - 1u;
    return gremlin_slots[form->slot_start + slot] & GREMLIN_SLOT_KIND;
}

/* The chain list of a nested traversal, __ skipped. */
cn_status gr_chain(struct plan_arena *arena, plan_ref last, plan_ref *list, uint64_t *from, uint64_t *end)
{
    plan_ref reversed = 0;
    uint64_t n = 0;
    for (plan_ref ref = last; ref != 0; n++) {
        CN_TRY(plan_list_append(arena, &reversed, ref));
        struct lang_ast ast;
        CN_TRY(gremlin_ast_get(arena, ref, &ast));
        if (ast.kind != GREMLIN_AST_CALL || ast.children == 0) {
            n++;
            break;
        }
        CN_TRY(plan_list_get(arena, ast.children, 0, &ref));
    }
    *list = 0;
    for (uint64_t i = n; i > 0; i--) {
        plan_ref ref = 0;
        struct lang_ast call;
        CN_TRY(plan_list_get(arena, reversed, i - 1, &ref));
        CN_TRY(plan_list_append(arena, list, ref));
        CN_TRY(gremlin_ast_get(arena, ref, &call));
        if (call.kind != GREMLIN_AST_CALL || call.op != GREMLIN_KW_ADDE) continue;
        // addE(l).property(k, v).from(a).to(b): from() and to() modulate addE wherever they come among its property()
        // calls, so they move up to it.
        uint64_t run = i - 1;
        while (run > 0) {
            CN_TRY(plan_list_get(arena, reversed, run - 1, &ref));
            CN_TRY(gremlin_ast_get(arena, ref, &call));
            if (call.kind != GREMLIN_AST_CALL || (call.op != GREMLIN_KW_PROPERTY && call.op != GREMLIN_KW_FROM &&
                                                  call.op != GREMLIN_KW_TO))
                break;
            run--;
        }
        for (uint32_t pass = 0; pass < 2; pass++)
            for (uint64_t j = i - 1; j > run; j--) {
                CN_TRY(plan_list_get(arena, reversed, j - 1, &ref));
                CN_TRY(gremlin_ast_get(arena, ref, &call));
                if ((call.op == GREMLIN_KW_PROPERTY) == (pass == 1)) CN_TRY(plan_list_append(arena, list, ref));
            }
        i = run + 1;
    }
    plan_ref root = 0;
    struct lang_ast ast;
    CN_TRY(plan_list_get(arena, *list, 0, &root));
    CN_TRY(gremlin_ast_get(arena, root, &ast));
    *from = ast.op == GREMLIN_KW_ANON_TRAVERSAL_ROOT ? 1 : 0;
    *end = n;
    return CN_OK;
}

/* A nested traversal: a call chain whose root is __ or a step, not a constant word, enum or predicate. */
bool gr_is_traversal(struct plan_arena *arena, plan_ref ref)
{
    struct lang_ast ast;
    if (gremlin_ast_get(arena, ref, &ast) != CN_OK || ast.kind != GREMLIN_AST_CALL) return false;
    for (;;) {
        plan_ref receiver = 0;
        if (ast.children != 0 && plan_list_get(arena, ast.children, 0, &receiver) != CN_OK) return false;
        if (receiver == 0) break;
        if (gremlin_ast_get(arena, receiver, &ast) != CN_OK) return false;
    }
    if (ast.op == GREMLIN_KW_ANON_TRAVERSAL_ROOT) return true;
    return (ast.flags & GREMLIN_CALL_PARENS) && (gremlin_keyword_families(ast.op) & (1u << GREMLIN_FAMILY_STEP)) != 0 &&
           (gremlin_keyword_families(ast.op) & (1u << GREMLIN_FAMILY_PREDICATE)) == 0;
}

/* The member keyword of an enum argument of group: a bare word or Class.member. */
cn_status gr_enum(struct plan_arena *arena, plan_ref ref, uint8_t group, uint16_t *member)
{
    *member = 0;
    struct lang_ast ast;
    CN_TRY(gremlin_ast_get(arena, ref, &ast));
    // values('name') is the step, values alone the Column member.
    if (ast.kind != GREMLIN_AST_CALL || (ast.flags & GREMLIN_CALL_PARENS)) return CN_OK;
    uint16_t class_keyword = 0;
    plan_ref receiver = 0;
    if (ast.children != 0) CN_TRY(plan_list_get(arena, ast.children, 0, &receiver));
    if (receiver != 0) {
        struct lang_ast class_ast;
        CN_TRY(gremlin_ast_get(arena, receiver, &class_ast));
        class_keyword = class_ast.op;
    }
    for (uint32_t i = 0; i < GREMLIN_ENUMS_SIZE; i++)
        if (gremlin_enums[i].member == ast.op && gremlin_enums[i].group == group &&
            (gremlin_enums[i].class_keyword == class_keyword || class_keyword == 0)) {
            *member = ast.op;
            return CN_OK;
        }
    return CN_OK;
}

enum : uint32_t { GR_NAME_INLINE_MAX = 1000 };

/* A name's text read from a token or from the source, in pieces. */
struct gr_text {
    struct lang_scanner *scanner;
    struct lang_token token;
    bool raw;
};

static cn_status gr_text_read(const struct base_src *src, uint64_t off, uint8_t *dst, uint32_t cap, uint32_t *n)
{
    const struct gr_text *text = src->ctx;
    if (!text->raw) return lang_token_text_at(text->scanner, &text->token, off, dst, cap, n);
    const uint32_t want = src->len - off < cap ? (uint32_t)(src->len - off) : cap;
    return lang_scan_read(text->scanner, text->token.offset + off, dst, want, n);
}

/* A name record of the source's bytes: inline up to GR_NAME_INLINE_MAX, else a temp large value counted by the binder.
 */
cn_status gr_name_src(struct lower_ctx *ctx, const struct base_src *src, uint8_t kind, uint64_t pos, plan_ref *out)
{
    if (src->len <= GR_NAME_INLINE_MAX) {
        uint8_t text[GR_NAME_INLINE_MAX];
        for (uint64_t off = 0; off < src->len;) {
            uint32_t n = 0;
            CN_TRY(src->read_at(src, off, text + off, (uint32_t)(src->len - off), &n));
            if (n == 0) return CN_ERR_INTERNAL;
            off += n;
        }
        return gr_name(ctx, text, (uint32_t)src->len, kind, out);
    }
    if (ctx->binder == nullptr)
        return gremlin_error(ctx->parser, CN_ERR_UNSUPPORTED, GREMLIN_DETAIL_NOT_SUPPORTED, CN_DIAG_UNSUPPORTED, pos,
                             "a large name needs a statement binder");
    CN_TRY(bind_name_src(ctx->binder, src, out));
    struct plan_name name;
    CN_TRY(gr_read(ctx->arena, *out, &name, sizeof name));
    name.kind = kind;
    return gr_write(ctx->arena, *out, &name, sizeof name);
}

cn_status gr_raw_name(struct lower_ctx *ctx, uint64_t offset, uint64_t len, uint8_t kind, plan_ref *out)
{
    struct gr_text text = {.scanner = ctx->parser->scanner, .token = {.offset = offset, .len = len}, .raw = true};
    const struct base_src src = {.len = len, .read_at = gr_text_read, .ctx = &text};
    return gr_name_src(ctx, &src, kind, offset, out);
}

cn_status gr_string_name(struct lower_ctx *ctx, plan_ref ref, uint8_t kind, bool *is_string, plan_ref *out)
{
    struct lang_ast ast;
    CN_TRY(gremlin_ast_get(ctx->arena, ref, &ast));
    *is_string = ast.kind == LANG_AST_LITERAL && (uint16_t)(ast.token >> 16) == LANG_TOK_STRING;
    if (!*is_string) return CN_OK;
    struct gr_text text = {
        .scanner = ctx->parser->scanner,
        .token = {.kind = LANG_TOK_STRING, .flags = (uint16_t)ast.token, .offset = ast.offset, .len = ast.len}};
    uint64_t len = 0;
    CN_TRY(lang_token_text(text.scanner, &text.token, nullptr, 0, &len));
    const struct base_src src = {.len = len, .read_at = gr_text_read, .ctx = &text};
    return gr_name_src(ctx, &src, kind, ast.offset, out);
}

cn_status gr_integer(struct lower_ctx *ctx, plan_ref ref, int64_t *out, bool *is_integer)
{
    struct lang_ast ast;
    CN_TRY(gremlin_ast_get(ctx->arena, ref, &ast));
    *is_integer = ast.kind == LANG_AST_LITERAL && (uint16_t)(ast.token >> 16) == LANG_TOK_INTEGER;
    if (!*is_integer) return CN_OK;
    struct lang_token token = {
        .kind = LANG_TOK_INTEGER, .flags = (uint16_t)ast.token, .offset = ast.offset, .len = ast.len};
    if (ast.flags & GREMLIN_LITERAL_SIGNED) {
        token.offset++;
        token.len--;
    }
    return bind_integer(ctx->parser->scanner, &token, (ast.flags & GREMLIN_LITERAL_NEGATIVE) != 0, out);
}

cn_status gr_name(struct lower_ctx *ctx, const uint8_t *bytes, uint32_t len, uint8_t kind, plan_ref *out)
{
    plan_ref text = 0;
    CN_TRY(plan_arena_alloc(ctx->arena, len == 0 ? 1 : len, &text));
    if (len != 0) CN_TRY(gr_write(ctx->arena, text, bytes, len));
    struct plan_name name = {.len = len, .kind = kind, .bytes = text};
    return gr_new(ctx->arena, &name, sizeof name, out);
}

/* The name record of a string literal argument, or of a parameter's string value, which keys the plan on that value;
 * *out is 0 for null, a name no element has. Without values the compile waits for the execute's. */
cn_status gr_name_or_null(struct lower_ctx *ctx, plan_ref ref, uint8_t kind, plan_ref *out)
{
    bool is_string = false;
    CN_TRY(gr_string_name(ctx, ref, kind, &is_string, out));
    if (is_string) return CN_OK;
    struct lang_ast ast;
    CN_TRY(gremlin_ast_get(ctx->arena, ref, &ast));
    *out = 0;
    if (ast.kind == GREMLIN_AST_CALL && ast.op == GREMLIN_KW_NULL) return CN_OK;
    plan_ref receiver = 0;
    if (ast.kind == GREMLIN_AST_CALL && ast.children != 0) CN_TRY(plan_list_get(ctx->arena, ast.children, 0, &receiver));
    if (ast.kind != GREMLIN_AST_CALL || ast.op != 0 || receiver != 0 || (ast.flags & GREMLIN_CALL_PARENS) != 0)
        return gremlin_error(ctx->parser, CN_ERR_UNSUPPORTED, GREMLIN_DETAIL_NOT_SUPPORTED, CN_DIAG_UNSUPPORTED,
                             ast.offset, "a name computed by a traversal is not supported here");
    uint64_t index = 0;
    plan_ref param = 0;
    CN_TRY(gr_param_index(ctx, &ast, &index, &param));
    struct gremlin_state *state = ctx->state;
    if (state->param == nullptr) {
        // A prepare: the lowering goes on with the parameter's own text as the name, so every later parameter is
        // learnt, and the plan is dropped for the one made at the first execute.
        state->deferred = 1;
        return gr_raw_name(ctx, ast.offset, ast.len, kind, out);
    }
    val_ref value;
    CN_TRY(state->param(state->param_ctx, (uint32_t)index, &value));
    state->value_keyed = 1;
    if (value.tag == FMT_TAG_NULL) return CN_OK;
    struct val_reader reader;
    struct base_src src;
    cn_status status = value.tag == FMT_TAG_STRING || value.tag == FMT_TAG_LOB_REF
                           ? val_src_open(&src, &reader, &value, ctx->binder->ctx)
                           : CN_ERR_TYPE;
    if (status == CN_ERR_TYPE)
        return gremlin_error(ctx->parser, CN_ERR_TYPE, GREMLIN_DETAIL_ARGUMENTS, CN_DIAG_TYPE, ast.offset,
                             "a parameter that names a label or key holds a string");
    CN_TRY(status);
    return gr_name_src(ctx, &src, kind, ast.offset, out);
}

/* A name that must not be null: a string, or a parameter holding one. */
cn_status gr_name_of(struct lower_ctx *ctx, plan_ref ref, uint8_t kind, plan_ref *out)
{
    CN_TRY(gr_name_or_null(ctx, ref, kind, out));
    if (*out != 0) return CN_OK;
    struct lang_ast ast;
    CN_TRY(gremlin_ast_get(ctx->arena, ref, &ast));
    return gremlin_error(ctx->parser, CN_ERR_ARGUMENT, GREMLIN_DETAIL_ARGUMENTS, CN_DIAG_OTHER, ast.offset,
                         "a label, key or step label cannot be null");
}

bool gr_name_equal(struct lower_ctx *ctx, plan_ref a_name, plan_ref b_name)
{
    if (ctx->binder != nullptr) {
        bool equal = false;
        return bind_name_equal(ctx->binder, a_name, b_name, &equal) == CN_OK && equal;
    }
    struct plan_arena *arena = ctx->arena;
    struct plan_name lhs, rhs;
    if (gr_read(arena, a_name, &lhs, sizeof lhs) != CN_OK || gr_read(arena, b_name, &rhs, sizeof rhs) != CN_OK)
        return false;
    if (lhs.len != rhs.len) return false;
    if (lhs.len == 0) return true;
    void *lhs_bytes = nullptr, *rhs_bytes = nullptr;
    if (plan_arena_pin(arena, lhs.bytes, &lhs_bytes) != CN_OK) return false;
    bool equal = false;
    if (plan_arena_pin(arena, rhs.bytes, &rhs_bytes) == CN_OK) {
        equal = memcmp(lhs_bytes, rhs_bytes, lhs.len) == 0;
        plan_arena_unpin(arena, rhs.bytes);
    }
    plan_arena_unpin(arena, lhs.bytes);
    return equal;
}

/* The row */

cn_status gr_cur(struct lower_ctx *ctx, const struct lower_frame *frame, plan_ref *out)
{
    return gr_column(ctx->arena, frame->row.cur_col, out);
}

cn_status gr_set_current(struct lower_ctx *ctx, struct lower_frame *frame, uint32_t col, uint8_t kind)
{
    frame->row.cur_col = col;
    frame->row.cur_kind = kind;
    if (!frame->row.track_path) return CN_OK;
    struct lower_step_col step = {.below = frame->row.path_cols, .col = col};
    return gr_new(ctx->arena, &step, sizeof step, &frame->row.path_cols);
}

cn_status gr_project(struct lower_ctx *ctx, struct lower_frame *frame, plan_ref expr, struct lower_subs *subs,
                     uint8_t kind)
{
    CN_TRY(gr_place(ctx, &frame->current, &frame->row.n_cols, subs));
    struct plan_project record = {.keep_input = 1};
    CN_TRY(plan_list_append(ctx->arena, &record.items, expr));
    CN_TRY(gr_node(ctx->arena, PLAN_OP_PROJECT, frame->current, sizeof record, &record, &frame->current));
    return gr_set_current(ctx, frame, frame->row.n_cols++, kind);
}

cn_status gr_filter(struct lower_ctx *ctx, struct lower_frame *frame, plan_ref predicate, struct lower_subs *subs)
{
    CN_TRY(gr_place(ctx, &frame->current, &frame->row.n_cols, subs));
    struct plan_filter record = {.predicate = predicate};
    return gr_node(ctx->arena, PLAN_OP_FILTER, frame->current, sizeof record, &record, &frame->current);
}

cn_status gr_unwind(struct lower_ctx *ctx, struct lower_frame *frame, plan_ref list, struct lower_subs *subs)
{
    CN_TRY(gr_place(ctx, &frame->current, &frame->row.n_cols, subs));
    struct plan_unwind record = {.list = list, .out_col = frame->row.n_cols};
    CN_TRY(gr_node(ctx->arena, PLAN_OP_UNWIND, frame->current, sizeof record, &record, &frame->current));
    return gr_set_current(ctx, frame, frame->row.n_cols++, CUR_VALUE);
}

/* The path as a list: the path list column, then the path columns oldest first. */
cn_status gr_path_expr(struct lower_ctx *ctx, const struct lower_row *row, plan_ref *out)
{
    struct plan_arena *arena = ctx->arena;
    plan_ref reversed = 0, items = 0;
    uint64_t n = 0;
    for (plan_ref ref = row->path_cols; ref != 0; n++) {
        struct lower_step_col step;
        CN_TRY(gr_read(arena, ref, &step, sizeof step));
        CN_TRY(plan_list_append(arena, &reversed, step.col));
        ref = step.below;
    }
    CN_TRY(gr_expr(arena, PLAN_EXPR_LIST, 0, 0, 0, &items));
    for (uint64_t i = n; i > 0; i--) {
        plan_ref col = 0, column = 0;
        CN_TRY(plan_list_get(arena, reversed, i - 1, &col));
        CN_TRY(gr_column(arena, (uint32_t)col, &column));
        CN_TRY(gr_expr_child(arena, items, column));
    }
    if (row->path_col == PLAN_COL_NONE) {
        *out = items;
        return CN_OK;
    }
    plan_ref before = 0;
    CN_TRY(gr_column(arena, row->path_col, &before));
    if (n == 0) {
        *out = before;
        return CN_OK;
    }
    // list + list concatenates, as in openCypher.
    return gr_expr2(arena, PLAN_EXPR_ARITH, PLAN_ARITH_ADD, before, items, out);
}

cn_status gr_tag_find(struct lower_ctx *ctx, const struct lower_row *row, plan_ref name, uint32_t *col)
{
    *col = PLAN_COL_NONE;
    for (plan_ref ref = row->tags; ref != 0;) {
        struct lower_tag tag;
        CN_TRY(gr_read(ctx->arena, ref, &tag, sizeof tag));
        if (gr_name_equal(ctx, tag.name, name)) {
            *col = tag.col;
            return CN_OK;
        }
        ref = tag.below;
    }
    return CN_OK;
}

cn_status gr_tag_add(struct lower_ctx *ctx, struct lower_row *row, plan_ref name, uint32_t col, uint8_t kind)
{
    struct lower_tag tag = {.below = row->tags, .name = name, .col = col, .kind = kind};
    return gr_new(ctx->arena, &tag, sizeof tag, &row->tags);
}

/* The columns a branch hands back after its current value. */
static uint32_t branch_width(const struct lower_row *row)
{
    return 1u + (row->track_path ? 1u : 0u) + (row->sack_col != PLAN_COL_NONE ? 1u : 0u) +
           (row->loops_col != PLAN_COL_NONE ? 1u : 0u);
}

/* After an Apply or Repeat whose inner rows are [current, path?, sack?, loops?] from column base. */
static cn_status adopt_branch(struct lower_ctx *ctx, struct lower_row *row, uint32_t base, uint8_t kind)
{
    uint32_t col = base + 1;
    if (row->track_path) {
        row->path_col = col++;
        row->path_cols = 0;
    }
    if (row->sack_col != PLAN_COL_NONE) row->sack_col = col++;
    if (row->loops_col != PLAN_COL_NONE) row->loops_col = col;
    row->cur_col = base;
    row->cur_kind = kind;
    (void)ctx;
    return CN_OK;
}

/* The Apply of a branch-shaped inner plan over the frame's plan, per traverser. */
cn_status gr_apply(struct lower_ctx *ctx, struct lower_frame *frame, plan_ref inner, uint8_t join_kind)
{
    struct plan_apply record = {.mark_col = PLAN_COL_NONE};
    for (uint32_t col = 0; col < frame->row.n_cols; col++) CN_TRY(plan_list_append(ctx->arena, &record.arguments, col));
    plan_ref apply = 0;
    CN_TRY(gr_node(ctx->arena, PLAN_OP_APPLY, frame->current, sizeof record, &record, &apply));
    CN_TRY(plan_node_child_add(ctx->arena, apply, inner));
    CN_TRY(gr_node_flags(ctx->arena, apply, PLAN_NODE_ONE_ROW_PER_CHUNK, join_kind));
    frame->current = apply;
    if (join_kind == PLAN_JOIN_SEMI || join_kind == PLAN_JOIN_ANTI) return CN_OK;
    uint32_t base = frame->row.n_cols;
    frame->row.n_cols += branch_width(&frame->row);
    return adopt_branch(ctx, &frame->row, base, CUR_VALUE);
}

/* An Aggregate over the frame's plan: a reducing barrier, after which the row is its output alone. */
cn_status gr_aggregate(struct lower_ctx *ctx, struct lower_frame *frame, plan_ref keys, plan_ref items,
                       struct lower_subs *subs)
{
    CN_TRY(gr_place(ctx, &frame->current, &frame->row.n_cols, subs));
    struct plan_aggregate record = {.keys = keys, .functions = items};
    CN_TRY(gr_node(ctx->arena, PLAN_OP_AGGREGATE, frame->current, sizeof record, &record, &frame->current));
    uint64_t n_keys = 0, n_items = 0;
    CN_TRY(plan_list_count(ctx->arena, keys, &n_keys));
    CN_TRY(plan_list_count(ctx->arena, items, &n_items));
    struct lower_row row = {.n_cols = (uint32_t)(n_keys + n_items),
                            .path_col = PLAN_COL_NONE,
                            .sack_col = PLAN_COL_NONE,
                            .loops_col = PLAN_COL_NONE,
                            .track_path = frame->row.track_path};
    frame->row = row;
    frame->keep_lost = 1;
    if (n_keys + n_items == 0) {
        frame->row.cur_col = PLAN_COL_NONE;
        return CN_OK;
    }
    return gr_set_current(ctx, frame, (uint32_t)(n_keys + n_items) - 1u, CUR_VALUE);
}

/* A Project to exactly the given expressions; the row restarts with them. */
static cn_status project_only(struct lower_ctx *ctx, plan_ref *current, plan_ref items)
{
    struct plan_project record = {.items = items};
    return gr_node(ctx->arena, PLAN_OP_PROJECT, *current, sizeof record, &record, current);
}

/* Nested traversals */

struct lower_request gr_request_of(plan_ref arg, uint32_t role, uint8_t hand)
{
    return (struct lower_request){
        .arg = arg, .start_col = PLAN_COL_NONE, .end_eq_col = PLAN_COL_NONE, .role = role, .hand = hand};
}

cn_status gr_child(struct step_ctx *step, const struct lower_request *request, plan_ref *plan)
{
    struct plan_arena *arena = step->ctx->arena;
    *plan = 0;
    if (step->planning) {
        plan_ref ref = 0;
        CN_TRY(gr_new(arena, request, sizeof *request, &ref));
        return plan_list_append(arena, &step->frame->requests, ref);
    }
    uint64_t count = 0;
    CN_TRY(plan_list_count(arena, step->frame->done, &count));
    for (uint64_t i = 0; i < count; i++) {
        plan_ref ref = 0;
        struct lower_done done;
        CN_TRY(plan_list_get(arena, step->frame->done, i, &ref));
        CN_TRY(gr_read(arena, ref, &done, sizeof done));
        if (done.arg == request->arg && done.role == request->role) {
            *plan = done.plan;
            return CN_OK;
        }
    }
    return gremlin_error(step->ctx->parser, CN_ERR_INTERNAL, GREMLIN_DETAIL_NOT_SUPPORTED, CN_DIAG_OTHER,
                         step->call.offset, "a nested Gremlin traversal was not lowered");
}

/* The row a repeat() body and its until() and emit() traversals see: [current, path?, sack?, loops?, tags...]. */
static cn_status body_row(struct lower_ctx *ctx, const struct lower_row *outer, bool loops, struct lower_row *out,
                          plan_ref *items)
{
    struct plan_arena *arena = ctx->arena;
    *out = (struct lower_row){.path_col = PLAN_COL_NONE,
                              .sack_col = PLAN_COL_NONE,
                              .loops_col = PLAN_COL_NONE,
                              .cur_kind = outer->cur_kind,
                              .track_path = outer->track_path};
    *items = 0;
    plan_ref expr = 0;
    CN_TRY(gr_column(arena, outer->cur_col, &expr));
    CN_TRY(plan_list_append(arena, items, expr));
    uint32_t col = 1;
    if (outer->track_path) {
        CN_TRY(gr_path_expr(ctx, outer, &expr));
        CN_TRY(plan_list_append(arena, items, expr));
        out->path_col = col++;
    }
    if (outer->sack_col != PLAN_COL_NONE) {
        CN_TRY(gr_column(arena, outer->sack_col, &expr));
        CN_TRY(plan_list_append(arena, items, expr));
        out->sack_col = col++;
    }
    if (loops) {
        CN_TRY(gr_int(ctx, 0, &expr));
        CN_TRY(plan_list_append(arena, items, expr));
        out->loops_col = col++;
    }
    // Tags keep their order, oldest first, so shadowing stays as it was.
    plan_ref reversed = 0;
    uint64_t n = 0;
    for (plan_ref ref = outer->tags; ref != 0; n++) {
        struct lower_tag tag;
        CN_TRY(gr_read(arena, ref, &tag, sizeof tag));
        CN_TRY(plan_list_append(arena, &reversed, ref));
        ref = tag.below;
    }
    for (uint64_t i = n; i > 0; i--) {
        plan_ref ref = 0;
        struct lower_tag tag;
        CN_TRY(plan_list_get(arena, reversed, i - 1, &ref));
        CN_TRY(gr_read(arena, ref, &tag, sizeof tag));
        CN_TRY(gr_column(arena, tag.col, &expr));
        CN_TRY(plan_list_append(arena, items, expr));
        tag.below = out->tags;
        tag.col = col++;
        tag.carried = 0;
        if (tag.position) {
            CN_TRY(gr_column(arena, tag.position - 1, &expr));
            CN_TRY(plan_list_append(arena, items, expr));
            tag.position = ++col;
        }
        if (tag.history) {
            CN_TRY(gr_column(arena, tag.history - 1, &expr));
            CN_TRY(plan_list_append(arena, items, expr));
            tag.history = ++col;
        }
        CN_TRY(gr_new(arena, &tag, sizeof tag, &out->tags));
    }
    out->n_cols = col;
    out->cur_col = 0;
    return CN_OK;
}

/* repeat(): the Repeat's row shape, computed the same way when asking for the body and when building. Each label the
 * body binds is a column after the tags, null until a round binds it, so it outlives the round. With bulk the row
 * ends with the bulk column: the count the traverser came with, or 1. */
cn_status gr_repeat_row(struct lower_ctx *ctx, const struct lower_row *outer, bool bulk, plan_ref body_names,
                        struct lower_row *out, plan_ref *items)
{
    bool loops = (ctx->state->query_flags & GREMLIN_QUERY_LOOPS) != 0;
    CN_TRY(body_row(ctx, outer, loops, out, items));
    uint64_t names = 0;
    CN_TRY(plan_list_count(ctx->arena, body_names, &names));
    for (uint64_t i = 0; i < names; i++) {
        struct lower_tag tag = {.below = out->tags, .col = out->n_cols++, .kind = CUR_VALUE, .carried = 1};
        const val_ref null_value = {.tag = FMT_TAG_NULL};
        plan_ref start = 0;
        uint32_t bound = PLAN_COL_NONE;
        CN_TRY(plan_list_get(ctx->arena, body_names, i, &tag.name));
        CN_TRY(gr_tag_find(ctx, outer, tag.name, &bound));
        // A label bound before the repeat() keeps that binding until a round binds it.
        tag.absent = bound == PLAN_COL_NONE;
        if (tag.absent)
            CN_TRY(gr_const(ctx, 0, &null_value, &start));
        else
            CN_TRY(gr_column(ctx->arena, bound, &start));
        CN_TRY(plan_list_append(ctx->arena, items, start));
        if (ctx->state->tag_history) {
            plan_ref history = 0;
            CN_TRY(gr_expr(ctx->arena, PLAN_EXPR_LIST, 0, 0, 0, &history));
            CN_TRY(plan_list_append(ctx->arena, items, history));
            tag.history = ++out->n_cols;
        }
        CN_TRY(gr_new(ctx->arena, &tag, sizeof tag, &out->tags));
    }
    if (!bulk) return CN_OK;
    plan_ref count = 0;
    if (outer->bulk)
        CN_TRY(gr_column(ctx->arena, outer->bulk_col, &count));
    else
        CN_TRY(gr_int(ctx, 1, &count));
    out->bulk = 1;
    out->bulk_col = out->n_cols++;
    return plan_list_append(ctx->arena, items, count);
}

static cn_status frame_push(struct plan_arena *arena, plan_ref *top, const struct lower_frame *frame)
{
    plan_ref ref = 0;
    struct lower_frame copy = *frame;
    copy.below = *top;
    CN_TRY(gr_new(arena, &copy, sizeof copy, &ref));
    *top = ref;
    return CN_OK;
}

static uint32_t tag_count(struct plan_arena *arena, plan_ref tags)
{
    uint32_t n = 0;
    for (plan_ref ref = tags; ref != 0; n++) {
        struct lower_tag tag;
        if (gr_read(arena, ref, &tag, sizeof tag) != CN_OK) break;
        ref = tag.below;
    }
    return n;
}

cn_status gr_unroll(struct lower_ctx *ctx, plan_ref input, uint32_t n_cols, plan_ref *out)
{
    struct plan_arena *arena = ctx->arena;
    plan_ref list = 0, items = 0;
    *out = input;
    if (*out == 0) CN_TRY(plan_node_new(arena, PLAN_OP_ARGUMENT, out));
    CN_TRY(gr_column(arena, 0, &list));
    struct plan_unwind unwind = {.list = list, .out_col = 1};
    CN_TRY(gr_node(arena, PLAN_OP_UNWIND, *out, sizeof unwind, &unwind, out));
    for (uint32_t col = 0; col < n_cols; col++) {
        plan_ref row = 0, at = 0, item = 0;
        CN_TRY(gr_column(arena, 1, &row));
        CN_TRY(gr_int(ctx, col, &at));
        CN_TRY(gr_expr2(arena, PLAN_EXPR_INDEX, 0, row, at, &item));
        CN_TRY(plan_list_append(arena, &items, item));
    }
    struct plan_project record = {.items = items};
    return gr_node(arena, PLAN_OP_PROJECT, *out, sizeof record, &record, out);
}

cn_status gr_adopt_branch(struct lower_ctx *ctx, struct lower_row *row, uint32_t base, uint8_t kind)
{
    return adopt_branch(ctx, row, base, kind);
}

uint32_t gr_branch_width(const struct lower_row *row)
{
    return branch_width(row);
}

/* withStrategies(SubgraphStrategy) and (PartitionStrategy) filter a chain: a filter after each step that reads
 * elements, a property after each step that adds one. The filters are synthetic calls, so the traversals they
 * hold are not filtered again. */
cn_status gr_strategy_arg(struct lower_ctx *ctx, plan_ref strategy, const char *key, plan_ref *value)
{
    struct plan_arena *arena = ctx->arena;
    struct lang_ast call;
    uint64_t count = 0;
    *value = 0;
    CN_TRY(gremlin_ast_get(arena, strategy, &call));
    if (call.children == 0) return CN_OK;
    CN_TRY(plan_list_count(arena, call.children, &count));
    for (uint64_t i = 1; i < count; i++) {
        plan_ref entry_ref = 0, name_ref = 0;
        struct lang_ast entry, name;
        CN_TRY(plan_list_get(arena, call.children, i, &entry_ref));
        CN_TRY(gremlin_ast_get(arena, entry_ref, &entry));
        if (entry.kind != GREMLIN_AST_ENTRY) continue;
        CN_TRY(plan_list_get(arena, entry.children, 0, &name_ref));
        CN_TRY(gremlin_ast_get(arena, name_ref, &name));
        char text[32];
        CN_TRY(gremlin_text(ctx->parser, name.offset, name.len, text, sizeof text));
        if (strcmp(text, key) == 0) return plan_list_get(arena, entry.children, 1, value);
    }
    return CN_OK;
}

/* A synthetic call: op with receiver kids[0] and arguments kids[1..n). */
static cn_status synth_call(struct lower_ctx *ctx, const struct lang_ast *site, uint16_t op, const plan_ref *kids,
                            uint32_t n, plan_ref *out)
{
    struct lang_ast ast = {
        .kind = GREMLIN_AST_CALL, .op = op, .flags = GREMLIN_CALL_SYNTHETIC, .offset = site->offset, .len = site->len};
    for (uint32_t i = 0; i < n; i++) CN_TRY(plan_list_append(ctx->arena, &ast.children, kids[i]));
    return gr_new(ctx->arena, &ast, sizeof ast, out);
}

/* withStrategies(SubgraphStrategy) with checkAdjacentVertices: both ends of an edge pass the vertex filter. */
static cn_status ends_filter(struct lower_ctx *ctx, const struct lang_ast *site, plan_ref vertices, plan_ref *out)
{
    plan_ref sides[3] = {0, 0, 0};
    const uint16_t ends[2] = {GREMLIN_KW_INV, GREMLIN_KW_OUTV};
    CN_TRY(synth_call(ctx, site, GREMLIN_KW_ANON_TRAVERSAL_ROOT, nullptr, 0, &sides[0]));
    for (uint32_t side = 0; side < 2; side++) {
        plan_ref anon = 0, end_step = 0, kids[2] = {0, 0};
        CN_TRY(synth_call(ctx, site, GREMLIN_KW_ANON_TRAVERSAL_ROOT, nullptr, 0, &anon));
        CN_TRY(synth_call(ctx, site, ends[side], &anon, 1, &end_step));
        kids[0] = end_step;
        kids[1] = vertices;
        CN_TRY(synth_call(ctx, site, GREMLIN_KW_FILTER, kids, 2, &sides[side + 1]));
    }
    return synth_call(ctx, site, GREMLIN_KW_AND, sides, 3, out);
}

/* The edge filters after an edge step: the edge criterion, then (checkAdjacentVertices) its ends. */
static cn_status edge_filters(struct lower_ctx *ctx, const struct lang_ast *site, plan_ref edges, plan_ref vertices,
                              bool ends, plan_ref *out)
{
    plan_ref kids[2] = {0, 0}, test = 0;
    if (edges != 0) {
        kids[1] = edges;
        CN_TRY(synth_call(ctx, site, GREMLIN_KW_FILTER, kids, 2, &test));
        CN_TRY(plan_list_append(ctx->arena, out, test));
    }
    if (ends) {
        CN_TRY(ends_filter(ctx, site, vertices, &kids[1]));
        CN_TRY(synth_call(ctx, site, GREMLIN_KW_FILTER, kids, 2, &test));
        CN_TRY(plan_list_append(ctx->arena, out, test));
    }
    return CN_OK;
}

/* has(partitionKey, within(readPartitions)): the element is in a partition that is read. */
static cn_status partition_read(struct lower_ctx *ctx, const struct lang_ast *site, plan_ref key, plan_ref read,
                                plan_ref *out)
{
    struct plan_arena *arena = ctx->arena;
    struct lang_ast read_ast;
    CN_TRY(gremlin_ast_get(arena, read, &read_ast));
    struct lang_ast within = {.kind = GREMLIN_AST_CALL,
                              .op = GREMLIN_KW_WITHIN,
                              .flags = GREMLIN_CALL_SYNTHETIC | GREMLIN_CALL_PARENS,
                              .offset = site->offset,
                              .len = site->len};
    plan_ref zero = 0, within_ref = 0, kids[3] = {0, key, 0};
    CN_TRY(plan_list_append(arena, &within.children, zero));
    if (read_ast.kind != GREMLIN_AST_LIST) {
        CN_TRY(plan_list_append(arena, &within.children, read));
    } else if (read_ast.children != 0) {
        uint64_t count = 0;
        CN_TRY(plan_list_count(arena, read_ast.children, &count));
        for (uint64_t i = 0; i < count; i++) {
            plan_ref item = 0;
            CN_TRY(plan_list_get(arena, read_ast.children, i, &item));
            CN_TRY(plan_list_append(arena, &within.children, item));
        }
    }
    CN_TRY(gr_new(arena, &within, sizeof within, &within_ref));
    kids[2] = within_ref;
    return synth_call(ctx, site, GREMLIN_KW_HAS, kids, 3, out);
}

/* A copy of a call whose receiver is the given plan, so the call runs on that plan's rows. */
static cn_status rehome(struct lower_ctx *ctx, plan_ref ref, plan_ref receiver, plan_ref *out)
{
    struct plan_arena *arena = ctx->arena;
    struct lang_ast ast, copy;
    uint64_t count = 0;
    CN_TRY(gremlin_ast_get(arena, ref, &ast));
    copy = ast;
    copy.children = 0;
    CN_TRY(plan_list_append(arena, &copy.children, receiver));
    if (ast.children != 0) CN_TRY(plan_list_count(arena, ast.children, &count));
    for (uint64_t i = 1; i < count; i++) {
        plan_ref item = 0;
        CN_TRY(plan_list_get(arena, ast.children, i, &item));
        CN_TRY(plan_list_append(arena, &copy.children, item));
    }
    return gr_new(arena, &copy, sizeof copy, out);
}

/* The steps list[from, to) as one anonymous traversal from the traverser: the first step gets an anonymous root, each
 * later one the step before it. */
static cn_status anon_chain(struct lower_ctx *ctx, const struct lang_ast *site, plan_ref list, uint64_t from,
                            uint64_t to, plan_ref *out)
{
    plan_ref prev = 0;
    CN_TRY(synth_call(ctx, site, GREMLIN_KW_ANON_TRAVERSAL_ROOT, nullptr, 0, &prev));
    for (uint64_t i = from; i < to; i++) {
        plan_ref ref = 0;
        CN_TRY(plan_list_get(ctx->arena, list, i, &ref));
        CN_TRY(rehome(ctx, ref, prev, &prev));
    }
    *out = prev;
    return CN_OK;
}

/* and() or or() with no arguments, between two traversals. */
static cn_status connective_at(struct plan_arena *arena, plan_ref list, uint64_t i, bool *out)
{
    plan_ref ref = 0;
    struct lang_ast call;
    uint64_t args = 0;
    CN_TRY(plan_list_get(arena, list, i, &ref));
    CN_TRY(gremlin_ast_get(arena, ref, &call));
    CN_TRY(gr_args(arena, &call, &args));
    *out = (call.op == GREMLIN_KW_OR || call.op == GREMLIN_KW_AND) && args == 0;
    return CN_OK;
}

/* The steps that make traversers; an infix's left operand starts after the last of them. */
static bool makes_traversers(uint16_t op)
{
    return op == GREMLIN_KW_V || op == GREMLIN_KW_E || op == GREMLIN_KW_ADDV || op == GREMLIN_KW_ADDE ||
           op == GREMLIN_KW_INJECT;
}

/* The chain from index from on, where an and() or or() with no arguments is a filter over the steps before it, from
 * the traverser, and the steps after it up to the next such infix: a.and().b is and(a, b), a.and().b.or().c is
 * or(and(a, b), c). */
/* Whether the query's source is g.withoutStrategies(..., ConnectiveStrategy, ...): its and() and or() with no arguments
 * are then steps of their own, filters over no traversal. */
static cn_status connective_off(struct lower_ctx *ctx, bool *off)
{
    struct plan_arena *arena = ctx->arena;
    struct lang_ast ast;
    plan_ref ref = 0;
    *off = false;
    CN_TRY(gremlin_ast_get(arena, ctx->state->tree, &ast));
    CN_TRY(plan_list_get(arena, ast.children, 0, &ref));
    while (ref != 0 && !*off) {
        CN_TRY(gremlin_ast_get(arena, ref, &ast));
        if (ast.kind != GREMLIN_AST_CALL) break;
        uint64_t args = 0;
        if (ast.op == GREMLIN_KW_WITHOUTSTRATEGIES) CN_TRY(gr_args(arena, &ast, &args));
        for (uint64_t i = 0; i < args && !*off; i++) {
            plan_ref arg = 0;
            struct lang_ast name_ast;
            char name[32];
            CN_TRY(gr_arg(arena, &ast, i, &arg));
            CN_TRY(gremlin_ast_get(arena, arg, &name_ast));
            CN_TRY(gremlin_text(ctx->parser, name_ast.offset, name_ast.len, name, sizeof name));
            *off = strcmp(name, "ConnectiveStrategy") == 0;
        }
        ref = 0;
        if (ast.children != 0) CN_TRY(plan_list_get(arena, ast.children, 0, &ref));
    }
    return CN_OK;
}

cn_status gr_connective(struct lower_ctx *ctx, plan_ref *list, uint64_t from, uint64_t *end)
{
    struct plan_arena *arena = ctx->arena;
    plan_ref out = 0;
    uint64_t count = 0, base = from, n = *end;
    bool off = false;
    CN_TRY(connective_off(ctx, &off));
    if (off) return CN_OK;
    for (uint64_t i = 0; i < from; i++) {
        plan_ref ref = 0;
        CN_TRY(plan_list_get(arena, *list, i, &ref));
        CN_TRY(plan_list_append(arena, &out, ref));
        count++;
    }
    for (uint64_t i = from; i < n; i++) {
        plan_ref ref = 0;
        struct lang_ast call;
        bool infix = false;
        CN_TRY(plan_list_get(arena, *list, i, &ref));
        CN_TRY(gremlin_ast_get(arena, ref, &call));
        CN_TRY(connective_at(arena, *list, i, &infix));
        uint64_t next = i + 1;
        while (infix && next < n) {
            bool more = false;
            CN_TRY(connective_at(arena, *list, next, &more));
            if (more) break;
            next++;
        }
        if (!infix || count == base || next == i + 1) {
            CN_TRY(plan_list_append(arena, &out, ref));
            count++;
            if (makes_traversers(call.op)) base = count;
            continue;
        }
        plan_ref left = 0, right = 0, both = 0, kids[3] = {0, 0, 0}, kept = 0;
        CN_TRY(anon_chain(ctx, &call, out, base, count, &left));
        CN_TRY(anon_chain(ctx, &call, *list, i + 1, next, &right));
        for (uint64_t k = 0; k < base; k++) {
            plan_ref item = 0;
            CN_TRY(plan_list_get(arena, out, k, &item));
            CN_TRY(plan_list_append(arena, &kept, item));
        }
        kids[1] = left;
        kids[2] = right;
        CN_TRY(synth_call(ctx, &call, call.op, kids, 3, &both));
        out = kept;
        CN_TRY(plan_list_append(arena, &out, both));
        count = base + 1;
        i = next - 1;
    }
    *list = out;
    *end = count;
    return CN_OK;
}

/* The chain list from index from on, with the strategies' filters added. */
cn_status gr_expand(struct lower_ctx *ctx, plan_ref subgraph, plan_ref partition, plan_ref *list, uint64_t from,
                    uint64_t *end)
{
    struct plan_arena *arena = ctx->arena;
    plan_ref properties = 0, vertices = 0, edges = 0, check = 0, key = 0, write = 0, read = 0;
    if (subgraph != 0) {
        CN_TRY(gr_strategy_arg(ctx, subgraph, "vertexProperties", &properties));
        CN_TRY(gr_strategy_arg(ctx, subgraph, "vertices", &vertices));
        CN_TRY(gr_strategy_arg(ctx, subgraph, "edges", &edges));
        CN_TRY(gr_strategy_arg(ctx, subgraph, "checkAdjacentVertices", &check));
    }
    if (partition != 0) {
        CN_TRY(gr_strategy_arg(ctx, partition, "partitionKey", &key));
        CN_TRY(gr_strategy_arg(ctx, partition, "writePartition", &write));
        CN_TRY(gr_strategy_arg(ctx, partition, "readPartitions", &read));
    }
    bool adjacent = true;
    if (check != 0) {
        struct lang_ast value;
        CN_TRY(gremlin_ast_get(arena, check, &value));
        adjacent = value.op != GREMLIN_KW_FALSE;
    }
    bool ends = adjacent && vertices != 0;
    uint64_t n = *end;
    plan_ref out = 0;
    for (uint64_t i = 0; i < from; i++) {
        plan_ref ref = 0;
        CN_TRY(plan_list_get(arena, *list, i, &ref));
        CN_TRY(plan_list_append(arena, &out, ref));
    }
    bool on_edge = false;
    for (uint64_t i = from, stop = i; i < n; i = stop) {
        plan_ref ref = 0;
        struct lang_ast call;
        CN_TRY(plan_list_get(arena, *list, i, &ref));
        CN_TRY(gremlin_ast_get(arena, ref, &call));
        bool vertex_step = call.op == GREMLIN_KW_V || call.op == GREMLIN_KW_OUT || call.op == GREMLIN_KW_IN ||
                           call.op == GREMLIN_KW_BOTH || call.op == GREMLIN_KW_OUTV || call.op == GREMLIN_KW_INV ||
                           call.op == GREMLIN_KW_BOTHV || call.op == GREMLIN_KW_OTHERV;
        bool edge_step = call.op == GREMLIN_KW_E || call.op == GREMLIN_KW_OUTE || call.op == GREMLIN_KW_INE ||
                         call.op == GREMLIN_KW_BOTHE;
        bool add = call.op == GREMLIN_KW_ADDV || call.op == GREMLIN_KW_ADDE;
        stop = i + 1;
        if (vertex_step || edge_step || add) on_edge = edge_step || call.op == GREMLIN_KW_ADDE;
        if (properties && !on_edge && (call.op == GREMLIN_KW_VALUES || call.op == GREMLIN_KW_PROPERTIES)) {
            struct lang_ast props = call;
            props.op = GREMLIN_KW_PROPERTIES;
            plan_ref items = 0, kids[2] = {0, properties}, test = 0;
            CN_TRY(gr_new(arena, &props, sizeof props, &items));
            CN_TRY(plan_list_append(arena, &out, items));
            CN_TRY(synth_call(ctx, &call, GREMLIN_KW_FILTER, kids, 2, &test));
            CN_TRY(plan_list_append(arena, &out, test));
            if (call.op == GREMLIN_KW_VALUES) {
                plan_ref value = 0;
                CN_TRY(synth_call(ctx, &call, GREMLIN_KW_VALUE, kids, 1, &value));
                CN_TRY(plan_list_append(arena, &out, value));
            }
            continue;
        }
        if (add) stop = gr_step_end(arena, *list, i, n, call.op);
        if (!vertex_step && !edge_step && !add) {
            CN_TRY(plan_list_append(arena, &out, ref));
            continue;
        }
        bool rewrite = edges != 0 && (call.op == GREMLIN_KW_OUT || call.op == GREMLIN_KW_IN ||
                                       call.op == GREMLIN_KW_BOTH);
        if (rewrite) {
            // out(l) is outE(l) with the edge filters, then inV(): the filter sees the edge that is walked.
            struct lang_ast edge = call;
            bool out_step = call.op == GREMLIN_KW_OUT;
            bool in_step = call.op == GREMLIN_KW_IN;
            edge.op = out_step ? GREMLIN_KW_OUTE : in_step ? GREMLIN_KW_INE : GREMLIN_KW_BOTHE;
            edge.flags &= (1u << GREMLIN_ALT_SHIFT) - 1;
            plan_ref edge_ref = 0, end_step = 0, zero = 0;
            CN_TRY(gr_new(arena, &edge, sizeof edge, &edge_ref));
            CN_TRY(plan_list_append(arena, &out, edge_ref));
            CN_TRY(edge_filters(ctx, &call, edges, vertices, ends, &out));
            uint16_t end_op = out_step ? GREMLIN_KW_INV : in_step ? GREMLIN_KW_OUTV : GREMLIN_KW_OTHERV;
            CN_TRY(synth_call(ctx, &call, end_op, &zero, 1, &end_step));
            CN_TRY(plan_list_append(arena, &out, end_step));
        } else {
            for (uint64_t j = i; j < stop; j++) {
                plan_ref item = 0;
                CN_TRY(plan_list_get(arena, *list, j, &item));
                CN_TRY(plan_list_append(arena, &out, item));
            }
        }
        if (edge_step && !rewrite) CN_TRY(edge_filters(ctx, &call, edges, vertices, ends, &out));
        if (vertex_step && vertices != 0) {
            plan_ref kids[2] = {0, vertices}, test = 0;
            CN_TRY(synth_call(ctx, &call, GREMLIN_KW_FILTER, kids, 2, &test));
            CN_TRY(plan_list_append(arena, &out, test));
        }
        if (key != 0 && read != 0 && (vertex_step || edge_step)) {
            plan_ref test = 0;
            CN_TRY(partition_read(ctx, &call, key, read, &test));
            CN_TRY(plan_list_append(arena, &out, test));
        }
        if (add && key != 0 && write != 0) {
            plan_ref kids[3] = {0, key, write}, prop = 0;
            CN_TRY(synth_call(ctx, &call, GREMLIN_KW_PROPERTY, kids, 3, &prop));
            CN_TRY(plan_list_append(arena, &out, prop));
        }
    }
    *list = out;
    uint64_t count = 0;
    CN_TRY(plan_list_count(arena, out, &count));
    *end = count;
    return CN_OK;
}

/* A together branch's gate: the list row when some traverser passes the branch's prefix, else no row. Its branch runs
 * only through the gate, so a reducing step in a branch no traverser reaches emits no row (TinkerPop runs no such
 * option). */
static cn_status branch_gate(struct lower_ctx *ctx, uint32_t n_cols, plan_ref prefix, plan_ref *out)
{
    struct plan_arena *arena = ctx->arena;
    plan_ref probe = 0, arg = 0;
    CN_TRY(gr_unroll(ctx, 0, n_cols, &probe));
    struct plan_filter filter = {.predicate = prefix};
    CN_TRY(gr_node(arena, PLAN_OP_FILTER, probe, sizeof filter, &filter, &probe));
    CN_TRY(plan_node_new(arena, PLAN_OP_ARGUMENT, &arg));
    struct plan_apply record = {.mark_col = PLAN_COL_NONE};
    CN_TRY(plan_list_append(arena, &record.arguments, 0));
    CN_TRY(gr_node(arena, PLAN_OP_APPLY, arg, sizeof record, &record, out));
    CN_TRY(plan_node_child_add(arena, *out, probe));
    return gr_node_flags(arena, *out, PLAN_NODE_ONE_ROW_PER_CHUNK, PLAN_JOIN_SEMI);
}

/* The branch's rows only for the gate's row: the gate is the outer row of an Apply over the branch, and the list
 * column the Apply copies in is dropped again. */
static cn_status gate_wrap(struct lower_ctx *ctx, struct lower_frame *child, uint64_t width)
{
    struct plan_arena *arena = ctx->arena;
    struct plan_apply record = {.mark_col = PLAN_COL_NONE};
    CN_TRY(plan_list_append(arena, &record.arguments, 0));
    plan_ref apply = 0, items = 0;
    CN_TRY(gr_node(arena, PLAN_OP_APPLY, child->gate, sizeof record, &record, &apply));
    CN_TRY(plan_node_child_add(arena, apply, child->current));
    CN_TRY(gr_node_flags(arena, apply, PLAN_NODE_ONE_ROW_PER_CHUNK, PLAN_JOIN_INNER));
    for (uint64_t col = 1; col <= width; col++) {
        plan_ref column = 0;
        CN_TRY(gr_column(arena, (uint32_t)col, &column));
        CN_TRY(plan_list_append(arena, &items, column));
    }
    child->current = apply;
    return project_only(ctx, &child->current, items);
}

/* A child frame for one request, starting at an Argument that receives the row. */
static cn_status push_request(struct lower_ctx *ctx, plan_ref self, const struct lower_frame *parent,
                              const struct lower_request *request)
{
    struct plan_arena *arena = ctx->arena;
    struct lower_frame child = {.attach = self, .hand = request->hand, .end_eq_col = request->end_eq_col};
    CN_TRY(gr_chain(arena, request->arg, &child.list, &child.next, &child.end));
    child.end = request->trim < child.end - child.next ? child.end - request->trim : child.next;
    CN_TRY(gr_connective(ctx, &child.list, child.next, &child.end));
    child.next = request->skip < child.end - child.next ? child.next + request->skip : child.end;
    child.subgraph = request->plain ? 0 : parent->subgraph;
    child.partition = request->plain ? 0 : parent->partition;
    child.reserved = parent->reserved;
    if (child.subgraph != 0 || child.partition != 0)
        CN_TRY(gr_expand(ctx, child.subgraph, child.partition, &child.list, child.next, &child.end));
    child.effects = parent->effects;
    child.productive = parent->productive;
    child.hand_names = request->hand_names;
    child.sack_merge = parent->sack_merge;
    child.no_bulk = parent->no_bulk;
    if (request->hand == HAND_BODY || request->in_body) {
        plan_ref items = 0;
        CN_TRY(gr_repeat_row(ctx, &parent->row, request->bulk != 0, request->body_names, &child.row, &items));
        // until() and emit() test one traverser: its bulk column is there, and nothing in the test counts by it.
        if (request->hand != HAND_BODY) child.row.bulk = 0;
        child.hand_tags = tag_count(arena, child.row.tags);
        if (request->loop_name != 0 && child.row.loops_col != PLAN_COL_NONE)
            CN_TRY(gr_tag_add(ctx, &child.row, request->loop_name, child.row.loops_col, CUR_VALUE));
    } else {
        child.row = parent->row;
        child.row.bulk = 0; // a nested traversal runs for one traverser, whatever its bulk
    }
    child.row.n_cols += request->extra_cols;
    if (request->together) {
        if (request->prefix != 0) CN_TRY(branch_gate(ctx, child.row.n_cols, request->prefix, &child.gate));
        CN_TRY(gr_unroll(ctx, 0, child.row.n_cols, &child.current));
        child.keep_cols = child.row.n_cols;
    } else {
        CN_TRY(plan_node_new(arena, PLAN_OP_ARGUMENT, &child.current));
    }
    if (request->start_col != PLAN_COL_NONE) {
        uint8_t kind = CUR_VALUE;
        for (plan_ref ref = child.row.tags; ref != 0;) {
            struct lower_tag tag;
            CN_TRY(gr_read(arena, ref, &tag, sizeof tag));
            if (tag.col == request->start_col) {
                kind = tag.kind;
                break;
            }
            ref = tag.below;
        }
        CN_TRY(gr_set_current(ctx, &child, request->start_col, kind));
    }
    if (request->unwind) {
        plan_ref items = 0;
        CN_TRY(gr_cur(ctx, &child, &items));
        CN_TRY(gr_unwind(ctx, &child, items, nullptr));
    }
    if (request->start_expr != 0) CN_TRY(gr_project(ctx, &child, request->start_expr, nullptr, CUR_VALUE));
    if (request->prefix != 0) CN_TRY(gr_filter(ctx, &child, request->prefix, nullptr));
    return frame_push(arena, &ctx->state->work, &child);
}

/* Whether ref is one of the side-effect collections of chain. */
static cn_status effect_known(struct plan_arena *arena, plan_ref chain, plan_ref ref, bool *known)
{
    *known = false;
    for (plan_ref at = chain; at != 0 && !*known;) {
        struct lower_effect effect;
        CN_TRY(gr_read(arena, at, &effect, sizeof effect));
        *known = at == ref;
        at = effect.below;
    }
    return CN_OK;
}

/* The collections a finished child added on top of base, linked onto *effects oldest first, so a parent's cap sees
 * the side effects its repeat(), union() or choose() branches wrote. */
static cn_status adopt_effects(struct plan_arena *arena, plan_ref ref, plan_ref base, plan_ref *effects)
{
    bool known = false;
    if (ref == 0) return CN_OK;
    CN_TRY(effect_known(arena, base, ref, &known));
    if (known) return CN_OK;
    struct lower_effect effect;
    CN_TRY(gr_read(arena, ref, &effect, sizeof effect));
    CN_TRY(adopt_effects(arena, effect.below, base, effects));
    effect.below = *effects;
    return gr_new(arena, &effect, sizeof effect, effects);
}

/* Equal rows of width columns become one whose last column, the bulk, is the sum of theirs: each round of a repeat()
 * then runs once per distinct traverser. The sum is checked, and the rows come out in key order. */
static cn_status bulk_merge(struct lower_ctx *ctx, plan_ref *current, uint32_t width)
{
    struct plan_arena *arena = ctx->arena;
    struct plan_aggregate record = {0};
    plan_ref column = 0, item = 0;
    for (uint32_t col = 0; col + 1 < width; col++) {
        CN_TRY(gr_column(arena, col, &column));
        CN_TRY(plan_list_append(arena, &record.keys, column));
    }
    CN_TRY(gr_column(arena, width - 1, &column));
    CN_TRY(gr_agg_item(ctx, ctx->call, "bulk", &column, 1, &item));
    CN_TRY(plan_list_append(arena, &record.functions, item));
    return gr_node(arena, PLAN_OP_AGGREGATE, *current, sizeof record, &record, current);
}

/* A finished child frame: shaped as its request asked, then handed to its parent. */
static cn_status hand_back(struct lower_ctx *ctx, struct lower_frame *child)
{
    struct plan_arena *arena = ctx->arena;
    if (child->end_eq_col != PLAN_COL_NONE) {
        plan_ref cur = 0, other = 0, test = 0;
        CN_TRY(gr_cur(ctx, child, &cur));
        CN_TRY(gr_column(arena, child->end_eq_col, &other));
        CN_TRY(gr_expr2(arena, PLAN_EXPR_COMPARE, PLAN_CMP_EQ, cur, other, &test));
        CN_TRY(gr_filter(ctx, child, test, nullptr));
    }
    plan_ref items = 0, expr = 0;
    for (uint32_t col = 0; col < child->keep_cols; col++) {
        val_ref null_value = {.tag = FMT_TAG_NULL};
        if (child->keep_lost)
            CN_TRY(gr_const(ctx, 0, &null_value, &expr));
        else
            CN_TRY(gr_column(arena, col, &expr));
        CN_TRY(plan_list_append(arena, &items, expr));
    }
    CN_TRY(gr_cur(ctx, child, &expr));
    CN_TRY(plan_list_append(arena, &items, expr));
    if (child->hand != HAND_SUB) {
        const struct lower_row *row = &child->row;
        if (row->track_path) {
            CN_TRY(gr_path_expr(ctx, row, &expr));
            CN_TRY(plan_list_append(arena, &items, expr));
        }
        if (row->sack_col != PLAN_COL_NONE) {
            CN_TRY(gr_column(arena, row->sack_col, &expr));
            CN_TRY(plan_list_append(arena, &items, expr));
        }
        if (row->loops_col != PLAN_COL_NONE) {
            CN_TRY(gr_column(arena, row->loops_col, &expr));
            if (child->hand == HAND_BODY) {
                plan_ref one = 0;
                CN_TRY(gr_int(ctx, 1, &one));
                CN_TRY(gr_expr2(arena, PLAN_EXPR_ARITH, PLAN_ARITH_ADD, expr, one, &expr));
            }
            CN_TRY(plan_list_append(arena, &items, expr));
        }
    }
    if (child->hand == HAND_BODY) {
        // The body's oldest hand_tags tags are the Repeat row's own columns.
        uint32_t n = tag_count(arena, child->row.tags);
        plan_ref skip = child->row.tags;
        for (uint32_t i = child->hand_tags; i < n; i++) {
            struct lower_tag tag;
            CN_TRY(gr_read(arena, skip, &tag, sizeof tag));
            skip = tag.below;
        }
        plan_ref reversed = 0;
        uint32_t columns = child->hand_tags;
        for (plan_ref ref = skip; ref != 0;) {
            struct lower_tag tag;
            CN_TRY(gr_read(arena, ref, &tag, sizeof tag));
            // A label of the body takes this round's binding.
            if (tag.carried) CN_TRY(gr_tag_find(ctx, &child->row, tag.name, &tag.col));
            if (tag.history) {
                plan_ref history = 0;
                CN_TRY(gr_column(arena, tag.history - 1, &history));
                if (tag.carried) {
                    // This round may have bound the same label at several steps.
                    plan_ref values = 0, round = 0;
                    uint64_t count = 0;
                    for (plan_ref at = child->row.tags; at != skip;) {
                        struct lower_tag bound;
                        CN_TRY(gr_read(arena, at, &bound, sizeof bound));
                        if (gr_name_equal(ctx, tag.name, bound.name)) {
                            plan_ref value = 0;
                            CN_TRY(gr_column(arena, bound.col, &value));
                            CN_TRY(plan_list_append(arena, &values, value));
                            count++;
                        }
                        at = bound.below;
                    }
                    CN_TRY(gr_expr(arena, PLAN_EXPR_LIST, 0, 0, 0, &round));
                    while (count != 0) {
                        plan_ref value = 0;
                        CN_TRY(plan_list_get(arena, values, --count, &value));
                        CN_TRY(gr_expr_child(arena, round, value));
                    }
                    CN_TRY(gr_expr2(arena, PLAN_EXPR_ARITH, PLAN_ARITH_ADD, history, round, &history));
                }
                CN_TRY(plan_list_append(arena, &reversed, history));
                columns++;
            }
            if (tag.position) {
                CN_TRY(gr_column(arena, tag.position - 1, &expr));
                CN_TRY(plan_list_append(arena, &reversed, expr));
                columns++;
            }
            CN_TRY(gr_column(arena, tag.col, &expr));
            CN_TRY(plan_list_append(arena, &reversed, expr));
            ref = tag.below;
        }
        for (uint32_t i = columns; i > 0; i--) {
            CN_TRY(plan_list_get(arena, reversed, i - 1, &expr));
            CN_TRY(plan_list_append(arena, &items, expr));
        }
    }
    bool bulk = child->hand == HAND_BODY && child->row.bulk;
    if (bulk) {
        CN_TRY(gr_column(arena, child->row.bulk_col, &expr));
        CN_TRY(plan_list_append(arena, &items, expr));
    }
    uint64_t names = 0;
    CN_TRY(plan_list_count(arena, child->hand_names, &names));
    for (uint64_t i = 0; i < names; i++) {
        plan_ref name = 0;
        uint32_t col = PLAN_COL_NONE;
        CN_TRY(plan_list_get(arena, child->hand_names, i, &name));
        CN_TRY(gr_tag_find(ctx, &child->row, name, &col));
        val_ref null_value = {.tag = FMT_TAG_NULL};
        if (col == PLAN_COL_NONE)
            CN_TRY(gr_const(ctx, 0, &null_value, &expr));
        else
            CN_TRY(gr_column(arena, col, &expr));
        CN_TRY(plan_list_append(arena, &items, expr));
    }
    uint64_t width = 0;
    CN_TRY(plan_list_count(arena, items, &width));
    CN_TRY(project_only(ctx, &child->current, items));
    if (bulk) CN_TRY(bulk_merge(ctx, &child->current, (uint32_t)width));
    if (child->gate != 0) CN_TRY(gate_wrap(ctx, child, width));
    struct lower_frame parent;
    CN_TRY(gr_read(arena, child->attach, &parent, sizeof parent));
    plan_ref done_ref = 0, request_ref = 0;
    // Children finish in request order, so this child answers the first request not yet done.
    uint64_t done_count = 0;
    CN_TRY(plan_list_count(arena, parent.done, &done_count));
    CN_TRY(plan_list_get(arena, parent.requests, done_count, &request_ref));
    struct lower_request request;
    CN_TRY(gr_read(arena, request_ref, &request, sizeof request));
    struct lower_done done = {.arg = request.arg, .role = request.role, .plan = child->current};
    CN_TRY(gr_new(arena, &done, sizeof done, &done_ref));
    CN_TRY(plan_list_append(arena, &parent.done, done_ref));
    CN_TRY(adopt_effects(arena, child->effects, parent.effects, &parent.effects));
    if (child->hand == HAND_BODY) parent.body_kind = child->row.cur_kind;
    return gr_write(arena, child->attach, &parent, sizeof parent);
}

/* Sources */

/* The root frame: g's source methods noted, the spawn step next. */
static cn_status root_frame(struct lower_ctx *ctx, plan_ref query, struct lower_frame *frame, bool *empty)
{
    struct plan_arena *arena = ctx->arena;
    *frame = (struct lower_frame){.end_eq_col = PLAN_COL_NONE};
    frame->row = (struct lower_row){.path_col = PLAN_COL_NONE,
                                    .sack_col = PLAN_COL_NONE,
                                    .loops_col = PLAN_COL_NONE,
                                    .cur_col = PLAN_COL_NONE,
                                    .track_path = (ctx->state->query_flags & GREMLIN_QUERY_PATH) != 0};
    *empty = false;
    struct lang_ast ast;
    CN_TRY(gremlin_ast_get(arena, query, &ast));
    if (ast.kind == LANG_AST_LITERAL) {
        *empty = true;
        return CN_OK;
    }
    CN_TRY(gr_chain(arena, query, &frame->list, &frame->next, &frame->end));
    frame->next = 1;
    return gr_connective(ctx, &frame->list, frame->next, &frame->end);
}

/* After a step's building pass: the next round of the same step, or the call after its modulators. */
static cn_status step_done(struct lower_frame *frame, bool again)
{
    if (again) {
        frame->stage++;
        return CN_OK;
    }
    frame->stage = 0;
    frame->stage_tags = 0;
    frame->stage_row = 0;
    frame->next = frame->step_end;
    return CN_OK;
}

cn_status gremlin_lower(struct lang_parser *parser, struct binder *binder, struct plan_arena *arena,
                        struct gremlin_state *state)
{
    struct lower_ctx ctx = {.parser = parser, .arena = arena, .binder = binder, .state = state, .graph = state->graph};
    if (state->work == 0 && state->plan == 0) {
        struct lang_ast tree;
        CN_TRY(gremlin_ast_get(arena, state->tree, &tree));
        uint64_t count = 0;
        CN_TRY(plan_list_count(arena, tree.children, &count));
        for (uint64_t i = count; i > 0; i--) {
            plan_ref query = 0;
            struct lower_frame root;
            bool empty = false;
            CN_TRY(plan_list_get(arena, tree.children, i - 1, &query));
            CN_TRY(root_frame(&ctx, query, &root, &empty));
            if (!empty || i == count) CN_TRY(frame_push(arena, &state->work, &root));
        }
    }
    while (state->work != 0) {
        if (state->budget == 0) return LANG_YIELD;
        state->budget--;
        plan_ref self = state->work;
        struct lower_frame frame;
        CN_TRY(gr_read(arena, self, &frame, sizeof frame));
        struct step_ctx step = {.ctx = &ctx, .frame = &frame, .index = frame.next};
        ctx.call = &step.call;
        if (frame.next < frame.end) {
            CN_TRY(plan_list_get(arena, frame.list, frame.next, &step.call_ref));
            CN_TRY(gremlin_ast_get(arena, step.call_ref, &step.call));
        }
        if (frame.waiting) {
            CN_TRY(gr_step(&step));
            frame.waiting = 0;
            frame.requests = 0;
            frame.done = 0;
            CN_TRY(step_done(&frame, step.again));
            CN_TRY(gr_write(arena, self, &frame, sizeof frame));
            continue;
        }
        uint32_t alt = step.call.flags >> GREMLIN_ALT_SHIFT;
        bool terminal = frame.next < frame.end && alt != 0 && gremlin_alts[alt - 1].family == GREMLIN_FAMILY_TERMINAL;
        if (frame.next < frame.end && !terminal) {
            frame.step_end = gr_step_end(arena, frame.list, frame.next, frame.end, step.call.op);
            step.planning = true;
            CN_TRY(gr_step(&step));
            uint64_t requests = 0;
            CN_TRY(plan_list_count(arena, frame.requests, &requests));
            if (requests == 0) {
                step.planning = false;
                CN_TRY(gr_step(&step));
                CN_TRY(step_done(&frame, step.again));
                CN_TRY(gr_write(arena, self, &frame, sizeof frame));
                continue;
            }
            frame.waiting = 1;
            CN_TRY(gr_write(arena, self, &frame, sizeof frame));
            for (uint64_t i = requests; i > 0; i--) {
                plan_ref ref = 0;
                struct lower_request request;
                CN_TRY(plan_list_get(arena, frame.requests, i - 1, &ref));
                CN_TRY(gr_read(arena, ref, &request, sizeof request));
                CN_TRY(push_request(&ctx, self, &frame, &request));
            }
            continue;
        }
        if (frame.pre_until != 0 || frame.pre_emit != 0 || frame.pre_times != 0)
            return gremlin_error(parser, CN_ERR_SEMANTIC, GREMLIN_DETAIL_REPEAT_UNDEFINED, CN_DIAG_OTHER, 0,
                                 GREMLIN_MSG_REPEAT_UNDEFINED);
        state->work = frame.below;
        if (frame.attach != 0) {
            CN_TRY(hand_back(&ctx, &frame));
            continue;
        }
        bool iterate = false;
        if (terminal) {
            iterate = step.call.op == GREMLIN_KW_ITERATE;
            CN_TRY(gr_terminal(&ctx, &frame, &step.call));
        }
        if (frame.current == 0) {
            struct plan_values none = {0};
            CN_TRY(gr_node(arena, PLAN_OP_VALUES, 0, sizeof none, &none, &frame.current));
        }
        // A query list drains its traversals in order and returns only the final traversal's rows.
        if (state->work || state->branches) {
            plan_ref item = 0, bulk = 0;
            if (state->work || iterate || frame.row.cur_col == PLAN_COL_NONE) {
                struct plan_filter discard = {0};
                CN_TRY(gr_bool(&ctx, false, &discard.predicate));
                CN_TRY(gr_node(arena, PLAN_OP_FILTER, frame.current, sizeof discard, &discard, &frame.current));
                CN_TRY(gr_int(&ctx, 0, &item));
            } else {
                CN_TRY(gr_cur(&ctx, &frame, &item));
            }
            if (frame.row.bulk)
                CN_TRY(gr_column(arena, frame.row.bulk_col, &bulk));
            else
                CN_TRY(gr_int(&ctx, 1, &bulk));
            struct plan_project project = {0};
            CN_TRY(plan_list_append(arena, &project.items, item));
            CN_TRY(plan_list_append(arena, &project.items, bulk));
            CN_TRY(gr_node(arena, PLAN_OP_PROJECT, frame.current, sizeof project, &project, &frame.current));
            CN_TRY(plan_list_append(arena, &state->branches, frame.current));
            if (state->work) continue;
            CN_TRY(gr_union(&ctx, state->branches, 2, &frame.current));
            if (frame.row.cur_col != PLAN_COL_NONE) frame.row.cur_col = 0;
            frame.row.bulk_col = 1;
        }
        struct plan_result record = {0};
        if (!iterate && frame.current != 0 && frame.row.cur_col != PLAN_COL_NONE) {
            plan_ref name = 0;
            CN_TRY(gr_name(&ctx, (const uint8_t *)"result", 6, 0, &name));
            CN_TRY(plan_list_append(arena, &record.columns, frame.row.cur_col));
            CN_TRY(plan_list_append(arena, &record.names, name));
            if (frame.row.bulk) CN_TRY(plan_list_append(arena, &record.bulk, frame.row.bulk_col));
        }
        return gr_node(arena, PLAN_OP_RESULT, frame.current, sizeof record, &record, &state->plan);
    }
    return CN_OK;
}
