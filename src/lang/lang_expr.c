/* The expression loop: precedence climbing over a language's operator table with its stacks in the arena, so nesting
 * has no depth limit and a turn can end anywhere. */
#include "lang.h"

enum : uint8_t { EXPR_OPERAND = 1, EXPR_OPERATOR };
enum : uint8_t { OPK_PREFIX = 1, OPK_INFIX, OPK_GROUP, OPK_FRAME };

struct expr_operand {
    plan_ref ast;
    uint8_t chain_prec; /* the precedence of the chain this node is still open for, 0 for none */
    uint8_t pad[7];
};

struct expr_op {
    plan_ref node; /* OPK_FRAME: the node that takes the next item */
    uint64_t offset; /* OPK_FRAME: the parser's groups count outside the frame */
    uint16_t token;
    uint8_t kind;
    uint8_t prec;
    uint8_t right;
    uint8_t chain;
    uint8_t pad[2];
};

void lang_parser_open(struct lang_parser *parser, struct lang_scanner *scan, struct plan_arena *arena)
{
    memset(parser, 0, sizeof *parser);
    parser->scanner = scan;
    parser->arena = arena;
}

void lang_parser_close(struct lang_parser *parser)
{
    if (parser->stacks_open) {
        pc_stack_close(&parser->operands);
        pc_stack_close(&parser->ops);
    }
    parser->stacks_open = 0;
    parser->state = 0;
}

cn_status lang_parser_peek(struct lang_parser *parser, const struct lang_token **out)
{
    if (!parser->primed) {
        CN_TRY(lang_scan_next(parser->scanner, &parser->look));
        parser->primed = true;
    }
    *out = &parser->look;
    return CN_OK;
}

cn_status lang_parser_advance(struct lang_parser *parser)
{
    const struct lang_token *token = nullptr;
    CN_TRY(lang_parser_peek(parser, &token));
    parser->primed = false;
    return CN_OK;
}

cn_status lang_parser_error(struct lang_parser *parser, const char *message)
{
    const struct lang_token *token = nullptr;
    CN_TRY(lang_parser_peek(parser, &token));
    struct base_error *error = parser->scanner->ctx->error;
    uint64_t raw = token->offset;
    CN_TRY(lang_scan_raw_pos(parser->scanner, token->offset, &raw));
    (void)base_error_set(error, CN_ERR_SYNTAX, LANG_DETAIL_UNEXPECTED_SYNTAX, message);
    if (error != nullptr) {
        error->position = raw;
        error->phase = CN_PHASE_COMPILE;
        // The token is the offending name: its first 65 bytes are what the diagnostics keep.
        uint8_t text[BASE_DIAG_NAME_BYTES + 1];
        uint32_t n = 0;
        if (token->kind == LANG_TOK_END || lang_token_text_at(parser->scanner, token, 0, text, sizeof text, &n) != CN_OK)
            n = 0;
        base_error_set_diag(error, CN_DIAG_SYNTAX, (cn_slice){text, n});
        if (n <= BASE_DIAG_NAME_BYTES) lang_suggest_keywords(error, parser->scanner->table, text, n);
    }
    return CN_ERR_SYNTAX;
}

cn_status lang_ast_new(struct lang_parser *parser, uint16_t kind, uint16_t oper, const struct lang_token *token,
                       plan_ref *out)
{
    plan_ref ref = 0;
    struct lang_ast *ast = nullptr;
    CN_TRY(plan_arena_alloc(parser->arena, sizeof *ast, &ref));
    CN_TRY(plan_arena_pin(parser->arena, ref, (void **)&ast));
    ast->kind = kind;
    ast->op = oper;
    if (token != nullptr) {
        ast->offset = token->offset;
        ast->len = token->len;
        ast->token = (uint64_t)token->kind << 16 | token->flags;
    }
    plan_arena_unpin(parser->arena, ref);
    *out = ref;
    return CN_OK;
}

cn_status lang_ast_child_add(struct lang_parser *parser, plan_ref node, plan_ref child)
{
    struct lang_ast *ast = nullptr;
    CN_TRY(plan_arena_pin(parser->arena, node, (void **)&ast));
    plan_ref children = ast->children;
    plan_arena_unpin(parser->arena, node);
    // The list may take new pages, so the head is written back after the append, not through a held pin.
    CN_TRY(plan_list_append(parser->arena, &children, child));
    CN_TRY(plan_arena_pin(parser->arena, node, (void **)&ast));
    ast->children = children;
    plan_arena_unpin(parser->arena, node);
    return CN_OK;
}

static cn_status push_operand(struct lang_parser *parser, plan_ref ast, uint8_t chain_prec)
{
    struct expr_operand operand = {.ast = ast, .chain_prec = chain_prec};
    return pc_stack_push(&parser->operands, &operand);
}

static cn_status pop_operand(struct lang_parser *parser, struct expr_operand *out)
{
    cn_status status = pc_stack_pop(&parser->operands, out);
    CN_ASSERT(status != CN_EOF);
    return status;
}

/* The top operator entry without removing it; *have false on an empty stack. */
static cn_status top_op(struct lang_parser *parser, struct expr_op *out, bool *have)
{
    cn_status status = pc_stack_pop(&parser->ops, out);
    *have = status == CN_OK;
    if (status == CN_EOF) return CN_OK;
    CN_TRY(status);
    return pc_stack_push(&parser->ops, out);
}

static const struct lang_op *find_op(const struct lang_optable *ops, uint16_t token, uint8_t arity_mask)
{
    for (uint32_t i = 0; i < ops->count; i++)
        if (ops->ops[i].token == token && (arity_mask & (1u << ops->ops[i].arity)) != 0) return &ops->ops[i];
    return nullptr;
}

/* Applies the top operator entry, which must be a prefix or infix one. */
static cn_status reduce_one(struct lang_parser *parser, const struct expr_op *oper)
{
    struct expr_operand right = {0}, left = {0};
    CN_TRY(pop_operand(parser, &right));
    struct lang_token token = {.kind = oper->token, .offset = oper->offset};
    plan_ref node = 0;
    if (oper->kind == OPK_PREFIX) {
        CN_TRY(lang_ast_new(parser, LANG_AST_UNARY, oper->token, &token, &node));
        CN_TRY(lang_ast_child_add(parser, node, right.ast));
        return push_operand(parser, node, 0);
    }
    CN_TRY(pop_operand(parser, &left));
    if (!oper->chain) {
        CN_TRY(lang_ast_new(parser, LANG_AST_BINARY, oper->token, &token, &node));
        CN_TRY(lang_ast_child_add(parser, node, left.ast));
        CN_TRY(lang_ast_child_add(parser, node, right.ast));
        return push_operand(parser, node, 0);
    }
    plan_ref operator_node = 0;
    CN_TRY(lang_ast_new(parser, LANG_AST_OPERATOR, oper->token, &token, &operator_node));
    node = left.ast;
    if (left.chain_prec != oper->prec) {
        CN_TRY(lang_ast_new(parser, LANG_AST_CHAIN, oper->token, &token, &node));
        CN_TRY(lang_ast_child_add(parser, node, left.ast));
    }
    CN_TRY(lang_ast_child_add(parser, node, operator_node));
    CN_TRY(lang_ast_child_add(parser, node, right.ast));
    return push_operand(parser, node, oper->prec);
}

/* Reduces operators that bind tighter than an incoming operator of precedence prec (all of them for prec 0) down to
 * the nearest group or frame. */
static cn_status reduce_until(struct lang_parser *parser, uint8_t prec, bool right_assoc, bool all)
{
    for (;;) {
        struct expr_op top;
        bool have = false;
        CN_TRY(top_op(parser, &top, &have));
        if (!have || top.kind == OPK_GROUP || top.kind == OPK_FRAME) return CN_OK;
        if (!all && !(top.prec > prec || (top.prec == prec && !right_assoc))) return CN_OK;
        CN_TRY(pc_stack_pop(&parser->ops, &top));
        CN_TRY(reduce_one(parser, &top));
    }
}

cn_status lang_expr_reduce_above(struct lang_parser *parser, uint8_t prec, plan_ref *operand)
{
    struct expr_operand top = {0};
    CN_TRY(reduce_until(parser, prec, true, false));
    CN_TRY(pop_operand(parser, &top));
    *operand = top.ast;
    return push_operand(parser, top.ast, top.chain_prec);
}

static cn_status leaf(struct lang_parser *parser, uint16_t kind, const struct lang_token *token)
{
    plan_ref node = 0;
    CN_TRY(lang_ast_new(parser, kind, 0, token, &node));
    CN_TRY(push_operand(parser, node, 0));
    parser->state = EXPR_OPERATOR;
    return lang_parser_advance(parser);
}

/* Runs one hook with the reentry guard set. */
#define EXPR_HOOK(p, call)                                                                                             \
    do {                                                                                                               \
        (p)->pad = 1;                                                                                                  \
        cn_status hook_status_ = (call);                                                                               \
        (p)->pad = 0;                                                                                                  \
        CN_TRY(hook_status_);                                                                                          \
    } while (0)

static cn_status operand_step(struct lang_parser *parser, const struct lang_optable *ops,
                              const struct lang_expr_hooks *hooks)
{
    if (hooks != nullptr && hooks->operand != nullptr) {
        struct lang_expr_action act = {0};
        EXPR_HOOK(parser, hooks->operand(parser, hooks->ctx, &act));
        if (act.step == LANG_EXPR_LEAF) {
            parser->state = EXPR_OPERATOR;
            return push_operand(parser, act.ast, 0);
        }
        if (act.step == LANG_EXPR_OPEN) {
            struct expr_op frame = {.node = act.ast, .offset = parser->groups, .kind = OPK_FRAME};
            parser->groups = 0;
            return pc_stack_push(&parser->ops, &frame);
        }
    }
    const struct lang_token *token = nullptr;
    CN_TRY(lang_parser_peek(parser, &token));
    const struct lang_op *prefix = find_op(ops, token->kind, 1u << 1);
    if (prefix != nullptr) {
        struct expr_op item = {
            .offset = token->offset, .token = token->kind, .kind = OPK_PREFIX, .prec = prefix->precedence, .right = 1};
        CN_TRY(pc_stack_push(&parser->ops, &item));
        return lang_parser_advance(parser);
    }
    switch (token->kind) {
    case LANG_TOK_INTEGER:
    case LANG_TOK_FLOAT:
    case LANG_TOK_STRING: return leaf(parser, LANG_AST_LITERAL, token);
    case LANG_TOK_PARAMETER: return leaf(parser, LANG_AST_PARAMETER, token);
    case LANG_TOK_NAME:
    case LANG_TOK_QUOTED_NAME:
    case LANG_TOK_VARIABLE: return leaf(parser, LANG_AST_VARIABLE, token);
    default: break;
    }
    if (token->kind >= LANG_TOK_KEYWORD && (token->flags & LANG_TOKF_RESERVED) == 0)
        return leaf(parser, LANG_AST_VARIABLE, token);
    for (uint32_t i = 0; i < parser->scanner->table->punct_count; i++) {
        const struct lang_punct *punct = &parser->scanner->table->puncts[i];
        if (punct->kind == token->kind && strcmp(punct->text, "(") == 0 && token->paren != LANG_PAREN_PATTERN) {
            struct expr_op group = {.offset = token->offset, .token = token->kind, .kind = OPK_GROUP};
            CN_TRY(pc_stack_push(&parser->ops, &group));
            parser->groups++;
            return lang_parser_advance(parser);
        }
    }
    return lang_parser_error(parser, "expected an expression");
}

static bool is_close_paren(const struct lang_parser *parser, uint16_t kind)
{
    for (uint32_t i = 0; i < parser->scanner->table->punct_count; i++) {
        const struct lang_punct *punct = &parser->scanner->table->puncts[i];
        if (punct->kind == kind && strcmp(punct->text, ")") == 0) return true;
    }
    return false;
}

/* At an operator position: a postfix form, an operator, or the end of an item. *done when the whole expression ends. */
static cn_status operator_step(struct lang_parser *parser, const struct lang_optable *ops,
                               const struct lang_expr_hooks *hooks, plan_ref *result, bool *done)
{
    bool separator = false;
    if (hooks != nullptr && hooks->postfix != nullptr) {
        struct expr_operand top = {0};
        CN_TRY(pop_operand(parser, &top));
        CN_TRY(push_operand(parser, top.ast, top.chain_prec));
        struct lang_expr_action act = {0};
        EXPR_HOOK(parser, hooks->postfix(parser, hooks->ctx, top.ast, &act));
        if (act.step == LANG_EXPR_SEPARATOR) {
            struct expr_op op;
            bool have = false;
            CN_TRY(top_op(parser, &op, &have));
            separator = have && op.kind == OPK_FRAME;
        } else if (act.step != LANG_EXPR_NONE) {
            CN_TRY(pop_operand(parser, &top));
            if (act.step == LANG_EXPR_LEAF) return push_operand(parser, act.ast, 0);
            struct expr_op frame = {.node = act.ast, .offset = parser->groups, .kind = OPK_FRAME};
            parser->groups = 0;
            parser->state = EXPR_OPERAND;
            return pc_stack_push(&parser->ops, &frame);
        }
    }
    const struct lang_token *token = nullptr;
    CN_TRY(lang_parser_peek(parser, &token));
    const struct lang_op *oper = separator ? nullptr : find_op(ops, token->kind, 1u << 2 | 1u << 3);
    if (oper != nullptr) {
        CN_TRY(reduce_until(parser, oper->precedence, oper->right_assoc != 0, false));
        struct expr_op item = {.offset = token->offset,
                               .token = token->kind,
                               .kind = OPK_INFIX,
                               .prec = oper->precedence,
                               .right = oper->right_assoc,
                               .chain = oper->chain};
        if (oper->arity == 3) {
            struct expr_operand operand = {0};
            plan_ref node = 0;
            CN_TRY(pop_operand(parser, &operand));
            CN_TRY(lang_ast_new(parser, LANG_AST_UNARY, token->kind, token, &node));
            CN_TRY(lang_ast_child_add(parser, node, operand.ast));
            struct lang_ast *ast = nullptr;
            CN_TRY(plan_arena_pin(parser->arena, node, (void **)&ast));
            ast->flags = LANG_AST_POSTFIX;
            plan_arena_unpin(parser->arena, node);
            CN_TRY(push_operand(parser, node, 0));
            return lang_parser_advance(parser);
        }
        CN_TRY(pc_stack_push(&parser->ops, &item));
        parser->state = EXPR_OPERAND;
        return lang_parser_advance(parser);
    }
    // Nothing continues the item: close it against the nearest group, frame or the bottom.
    CN_TRY(reduce_until(parser, 0, false, true));
    struct expr_op top;
    bool have = false;
    CN_TRY(top_op(parser, &top, &have));
    struct expr_operand item = {0};
    if (!have) {
        CN_TRY(pop_operand(parser, &item));
        *result = item.ast;
        *done = true;
        return CN_OK;
    }
    if (top.kind == OPK_GROUP) {
        if (!is_close_paren(parser, token->kind)) return lang_parser_error(parser, "expected )");
        CN_TRY(pc_stack_pop(&parser->ops, &top));
        parser->groups--;
        CN_TRY(pop_operand(parser, &item));
        CN_TRY(push_operand(parser, item.ast, 0));
        return lang_parser_advance(parser);
    }
    CN_TRY(pop_operand(parser, &item));
    CN_TRY(lang_ast_child_add(parser, top.node, item.ast));
    struct lang_expr_action act = {0};
    if (hooks == nullptr || hooks->item == nullptr) return lang_parser_error(parser, "unexpected token");
    EXPR_HOOK(parser, hooks->item(parser, hooks->ctx, top.node, &act));
    if (act.step == LANG_EXPR_NONE) return lang_parser_error(parser, "unexpected token");
    CN_TRY(pc_stack_pop(&parser->ops, &top));
    if (act.step == LANG_EXPR_OPEN) {
        top.node = act.ast;
        parser->state = EXPR_OPERAND;
        return pc_stack_push(&parser->ops, &top);
    }
    parser->groups = top.offset;
    return push_operand(parser, act.ast, 0);
}

cn_status lang_expr_parse(struct lang_parser *parser, const struct lang_optable *ops,
                          const struct lang_expr_hooks *hooks, plan_ref *ast_out)
{
    CN_ASSERT(parser->pad == 0); // a hook called the loop again
    if (!parser->stacks_open) {
        CN_TRY(pc_stack_open(&parser->operands, parser->scanner->ctx, sizeof(struct expr_operand)));
        cn_status status = pc_stack_open(&parser->ops, parser->scanner->ctx, sizeof(struct expr_op));
        if (status != CN_OK) {
            pc_stack_close(&parser->operands);
            return status;
        }
        parser->stacks_open = 1;
    }
    if (parser->state == 0) parser->state = EXPR_OPERAND;
    for (;;) {
        if (parser->budget != 0) {
            parser->budget--;
            if (parser->budget == 0) return LANG_YIELD;
        }
        bool done = false;
        if (parser->state == EXPR_OPERAND) {
            CN_TRY(operand_step(parser, ops, hooks));
            continue;
        }
        CN_TRY(operator_step(parser, ops, hooks, ast_out, &done));
        if (done) {
            parser->state = 0;
            return CN_OK;
        }
    }
}
