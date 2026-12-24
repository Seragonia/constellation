/* openCypher parser. The whole statement is one lang_expr_parse call: clauses, patterns and every form whose parts are
 * not plain expressions are frames of a state machine that the expression hooks drive. A frame that needs an
 * expression hands the loop a fresh slot node (OPEN) and resumes in the item hook with the slot's one child, so no
 * function here calls the expression loop and nothing recurses. */
#include "opencypher_internal.h"

#include <stdio.h>
#include <string.h>

enum : uint8_t {
    F_QUERY = 1,
    F_PATTERN,
    F_PATH,
    F_ELEM,
    F_LIST,
    F_MAP,
    F_CASE,
    F_CALL,
    F_INDEX,
    F_MAPPROJ,
    F_SUBQ,
    F_PATPRED,
    F_QUANT,
    F_REDUCE
};
enum : uint16_t {
    FF_ROOTED = 1, /* pushed by a hook: its end is the hook's LEAF */
    FF_SINGLE = 2, /* F_PATTERN: one path (MERGE, predicates, comprehensions) */
    FF_GROUP = 4,  /* F_PATH: ends at ')' (a parenthesized path or shortestPath's argument) */
    FF_REL = 8,    /* F_ELEM: a relationship */
    FF_STAR = 16,  /* F_QUERY projection: '*' may start the items */
    FF_PATTERN_COMPREHENSION = 32,
    FF_PAREN = 64,     /* F_SUBQ: GQL's EXISTS ( ... ), closed by ')' */
    FF_TRIM = 128,     /* F_CALL: trim, which may take [side] [chars] FROM before its string */
    FF_NORMALIZE = 256 /* F_CALL: normalize, whose second argument is a form word */
};
/* F_PATH pad bit: a GQL edge written without brackets, whose end is either '-' alone or '->' after '<-'. */
enum : uint16_t { PAD_ABBREVIATED = 256 };
/* What a frame step decided: run the top frame again, parse an expression, or end the frame. */
enum : uint8_t { V_AGAIN = 1, V_EXPR, V_DONE };

struct cy {
    struct lang_parser *p;
    struct cy_state *st;
};

/* Tokens and nodes */

static cn_status peek(struct cy *cyp, const struct lang_token **tok)
{
    return lang_parser_peek(cyp->p, tok);
}

static cn_status look_kind(struct cy *cyp, uint16_t *kind)
{
    const struct lang_token *tok = nullptr;
    CN_TRY(peek(cyp, &tok));
    *kind = tok->kind;
    return CN_OK;
}

static cn_status accept(struct cy *cyp, uint16_t kind, bool *taken)
{
    uint16_t next = 0;
    CN_TRY(look_kind(cyp, &next));
    *taken = next == kind;
    return *taken ? lang_parser_advance(cyp->p) : CN_OK;
}

static cn_status expect(struct cy *cyp, uint16_t kind, const char *what)
{
    bool taken = false;
    CN_TRY(accept(cyp, kind, &taken));
    return taken ? CN_OK : lang_parser_error(cyp->p, what);
}

/* A part of a label, type, key or procedure name: any name or keyword, including reserved ones. */
static bool is_schema_name(const struct lang_token *tok)
{
    return tok->kind == LANG_TOK_NAME || tok->kind == LANG_TOK_QUOTED_NAME || tok->kind >= LANG_TOK_KEYWORD;
}

/* A variable: name or non-reserved keyword. */
static bool is_symbol(const struct lang_token *tok)
{
    return tok->kind == LANG_TOK_NAME || tok->kind == LANG_TOK_QUOTED_NAME ||
           (tok->kind >= LANG_TOK_KEYWORD && !(tok->flags & LANG_TOKF_RESERVED));
}

/* Whether tok is the unquoted name word, in any case. Used for the function-like forms that are not keywords. */
static bool is_word(struct cy *cyp, const struct lang_token *tok, const char *word)
{
    return tok->kind == LANG_TOK_NAME && tok->len == strlen(word) && lang_token_is(cyp->p->scanner, tok, word);
}

/* A GQL form that the engine does not offer, refused by name at the lookahead token. */
static cn_status refuse(struct cy *cyp, const char *message)
{
    const cn_status status = lang_parser_error(cyp->p, message);
    if (status != CN_ERR_SYNTAX) return status;
    struct base_error *error = cyp->p->scanner->ctx->error;
    if (error != nullptr) {
        error->code = CN_ERR_UNSUPPORTED;
        error->diag_kind = CN_DIAG_UNSUPPORTED;
    }
    return CN_ERR_UNSUPPORTED;
}

/* The GQL path mode word at tok: its PLAN_PATH_* value, or 0 for any other token. */
static uint8_t path_mode_word(struct cy *cyp, const struct lang_token *tok)
{
    return is_word(cyp, tok, "WALK")      ? PLAN_PATH_WALK
           : is_word(cyp, tok, "TRAIL")   ? PLAN_PATH_TRAIL
           : is_word(cyp, tok, "SIMPLE")  ? PLAN_PATH_SIMPLE
           : is_word(cyp, tok, "ACYCLIC") ? PLAN_PATH_ACYCLIC
                                          : 0;
}

static cn_status new_node(struct cy *cyp, uint16_t kind, uint16_t oper, plan_ref *out)
{
    const struct lang_token *tok = nullptr;
    CN_TRY(peek(cyp, &tok));
    return lang_ast_new(cyp->p, kind, oper, tok, out);
}

/* A node to consume the lookahead token. */
static cn_status take_node(struct cy *cyp, uint16_t kind, uint16_t oper, plan_ref *out)
{
    CN_TRY(new_node(cyp, kind, oper, out));
    return lang_parser_advance(cyp->p);
}

static cn_status take_name(struct cy *cyp, uint16_t kind, bool variable, const char *what, plan_ref *out)
{
    const struct lang_token *tok = nullptr;
    CN_TRY(peek(cyp, &tok));
    if (!(variable ? is_symbol(tok) : is_schema_name(tok))) return lang_parser_error(cyp->p, what);
    return take_node(cyp, kind, 0, out);
}

static cn_status add(struct cy *cyp, plan_ref node, plan_ref child)
{
    return lang_ast_child_add(cyp->p, node, child);
}

static cn_status add_zeros(struct cy *cyp, plan_ref node, int count)
{
    for (int i = 0; i < count; i++) CN_TRY(add(cyp, node, 0));
    return CN_OK;
}

static cn_status ast_read(struct cy *cyp, plan_ref ref, struct lang_ast *out)
{
    struct lang_ast *ast = nullptr;
    CN_TRY(plan_arena_pin(cyp->p->arena, ref, (void **)&ast));
    *out = *ast;
    plan_arena_unpin(cyp->p->arena, ref);
    return CN_OK;
}

static cn_status ast_write(struct cy *cyp, plan_ref ref, const struct lang_ast *value)
{
    struct lang_ast *ast = nullptr;
    CN_TRY(plan_arena_pin(cyp->p->arena, ref, (void **)&ast));
    *ast = *value;
    plan_arena_unpin(cyp->p->arena, ref);
    return CN_OK;
}

static cn_status set_flags(struct cy *cyp, plan_ref ref, uint32_t flags)
{
    struct lang_ast node;
    CN_TRY(ast_read(cyp, ref, &node));
    node.flags |= flags;
    return ast_write(cyp, ref, &node);
}

static cn_status set_kind(struct cy *cyp, plan_ref ref, uint16_t kind, uint16_t oper)
{
    struct lang_ast node;
    CN_TRY(ast_read(cyp, ref, &node));
    node.kind = kind;
    node.op = oper;
    return ast_write(cyp, ref, &node);
}

static cn_status child_at(struct cy *cyp, plan_ref parent, uint64_t index, plan_ref *out)
{
    struct lang_ast node;
    CN_TRY(ast_read(cyp, parent, &node));
    return plan_list_get(cyp->p->arena, node.children, index, out);
}

static cn_status last_child(struct cy *cyp, plan_ref parent, plan_ref *out)
{
    struct lang_ast node;
    uint64_t count = 0;
    CN_TRY(ast_read(cyp, parent, &node));
    CN_TRY(plan_list_count(cyp->p->arena, node.children, &count));
    return plan_list_get(cyp->p->arena, node.children, count - 1, out);
}

/* Frames */

static cn_status push(struct cy *cyp, uint8_t kind, uint16_t flags, plan_ref node)
{
    plan_ref saved = 0;
    struct cy_frame *slot = nullptr;
    CN_TRY(plan_arena_alloc(cyp->p->arena, sizeof *slot, &saved));
    CN_TRY(plan_arena_pin(cyp->p->arena, saved, (void **)&slot));
    *slot = cyp->st->top;
    plan_arena_unpin(cyp->p->arena, saved);
    cyp->st->top = (struct cy_frame){.kind = kind, .flags = flags, .node = node, .saved = saved};
    return CN_OK;
}

static cn_status pop(struct cy *cyp)
{
    plan_ref saved = cyp->st->top.saved;
    const struct cy_frame *slot = nullptr;
    CN_TRY(plan_arena_pin(cyp->p->arena, saved, (void **)&slot));
    cyp->st->top = *slot;
    plan_arena_unpin(cyp->p->arena, saved);
    return CN_OK;
}

static cn_status push_query(struct cy *cyp, uint16_t flags, uint16_t term)
{
    plan_ref node = 0;
    CN_TRY(new_node(cyp, CY_AST_QUERY, 0, &node));
    CN_TRY(push(cyp, F_QUERY, flags, node));
    cyp->st->top.term = term;
    return CN_OK;
}

static cn_status push_pattern(struct cy *cyp, uint16_t flags)
{
    plan_ref node = 0;
    CN_TRY(new_node(cyp, CY_AST_PATTERN, 0, &node));
    return push(cyp, F_PATTERN, flags, node);
}

/* Label expressions over names, '%' and parentheses: '|' binds less tightly than '&', and ':' less tightly than '!'.
 * They are parsed with two stacks in the arena. */

struct cy_lstack {
    plan_ref value;
    plan_ref below;
    uint16_t op;
    uint8_t pad[6];
};

static cn_status lstack_push(struct cy *cyp, plan_ref *head, plan_ref value, uint16_t oper)
{
    plan_ref entry = 0;
    struct cy_lstack *slot = nullptr;
    CN_TRY(plan_arena_alloc(cyp->p->arena, sizeof *slot, &entry));
    CN_TRY(plan_arena_pin(cyp->p->arena, entry, (void **)&slot));
    *slot = (struct cy_lstack){.value = value, .below = *head, .op = oper};
    plan_arena_unpin(cyp->p->arena, entry);
    *head = entry;
    return CN_OK;
}

static cn_status lstack_top(struct cy *cyp, plan_ref head, struct cy_lstack *out)
{
    const struct cy_lstack *slot = nullptr;
    CN_TRY(plan_arena_pin(cyp->p->arena, head, (void **)&slot));
    *out = *slot;
    plan_arena_unpin(cyp->p->arena, head);
    return CN_OK;
}

static cn_status lstack_pop(struct cy *cyp, plan_ref *head, struct cy_lstack *out)
{
    CN_TRY(lstack_top(cyp, *head, out));
    *head = out->below;
    return CN_OK;
}

static uint8_t label_prec(uint16_t oper)
{
    return oper == CY_AST_LABEL_OR ? 1 : oper == CY_AST_LABEL_AND ? 2 : oper == CY_AST_LABEL_NOT ? 3 : 0;
}

/* Applies the top label operator to its operands. */
static cn_status label_reduce(struct cy *cyp, plan_ref *ops, plan_ref *vals)
{
    struct cy_lstack top, rhs, lhs;
    CN_TRY(lstack_pop(cyp, ops, &top));
    if (*vals == 0) return lang_parser_error(cyp->p, "expected a label");
    CN_TRY(lstack_pop(cyp, vals, &rhs));
    if (top.op != CY_AST_LABEL_NOT) {
        if (*vals == 0) return lang_parser_error(cyp->p, "expected a label");
        CN_TRY(lstack_pop(cyp, vals, &lhs));
        CN_TRY(add(cyp, top.value, lhs.value));
    }
    CN_TRY(add(cyp, top.value, rhs.value));
    return lstack_push(cyp, vals, top.value, 0);
}

/* A label operand: a name or '%'. '!' and '(' are pushed, and another operand follows. *done is set when an operand was
 * read. */
static cn_status label_operand(struct cy *cyp, plan_ref *ops, plan_ref *vals, uint64_t *open, bool *done)
{
    const struct lang_token *tok = nullptr;
    plan_ref node = 0;
    *done = false;
    CN_TRY(peek(cyp, &tok));
    if (tok->kind == CY_P_BANG) {
        CN_TRY(take_node(cyp, CY_AST_LABEL_NOT, 0, &node));
        return lstack_push(cyp, ops, node, CY_AST_LABEL_NOT);
    }
    if (tok->kind == CY_P_LPAREN) {
        (*open)++;
        CN_TRY(lang_parser_advance(cyp->p));
        return lstack_push(cyp, ops, 0, CY_P_LPAREN);
    }
    if (tok->kind != CY_P_PERCENT && !is_schema_name(tok)) return lang_parser_error(cyp->p, "expected a label");
    *done = true;
    CN_TRY(take_node(cyp, tok->kind == CY_P_PERCENT ? CY_AST_LABEL_ANY : CY_AST_LABEL, 0, &node));
    return lstack_push(cyp, vals, node, 0);
}

/* The states of a list frame. */
enum : uint8_t { L_FIRST = 0, L_ITEM_DONE, L_WHERE_DONE, L_PROJ_DONE, L_PATTERN_DONE };

/* Whether '|' ends the expression here instead of continuing it: in the WHERE of a comprehension, outside parentheses,
 * it is the comprehension's bar. */
static bool bar_ends(const struct cy *cyp)
{
    const struct cy_frame *frame = &cyp->st->top;
    return cyp->p->groups == 0 && frame->kind == F_LIST && frame->state == L_WHERE_DONE;
}

/* Parses a label expression after its first ':' or IS. Relationship types accept the legacy '|:'. In an expression, '|'
 * may end it; see bar_ends. */
static cn_status label_expr(struct cy *cyp, bool in_expression, plan_ref *out)
{
    plan_ref ops = 0, vals = 0;
    uint64_t open = 0;
    bool operand = false;
    const bool bar_may_end = in_expression && bar_ends(cyp);
    for (;;) {
        if (!operand) {
            CN_TRY(label_operand(cyp, &ops, &vals, &open, &operand));
            continue;
        }
        const struct lang_token *tok = nullptr;
        struct cy_lstack top;
        CN_TRY(peek(cyp, &tok));
        if (tok->kind == CY_P_RPAREN && open > 0) {
            CN_TRY(lang_parser_advance(cyp->p));
            open--;
            for (;;) {
                CN_TRY(lstack_top(cyp, ops, &top));
                if (top.op == CY_P_LPAREN) break;
                CN_TRY(label_reduce(cyp, &ops, &vals));
            }
            CN_TRY(lstack_pop(cyp, &ops, &top));
            continue;
        }
        uint16_t oper = tok->kind == CY_P_BAR && (!bar_may_end || open > 0) ? CY_AST_LABEL_OR
                        : tok->kind == CY_P_AMP || tok->kind == CY_P_COLON  ? CY_AST_LABEL_AND
                                                                            : 0;
        if (oper == 0) break;
        plan_ref node = 0;
        bool legacy_colon = false;
        CN_TRY(take_node(cyp, oper, 0, &node));
        if (oper == CY_AST_LABEL_OR) CN_TRY(accept(cyp, CY_P_COLON, &legacy_colon));
        while (ops != 0) {
            CN_TRY(lstack_top(cyp, ops, &top));
            if (top.op == CY_P_LPAREN || label_prec(top.op) < label_prec(oper)) break;
            CN_TRY(label_reduce(cyp, &ops, &vals));
        }
        CN_TRY(lstack_push(cyp, &ops, node, oper));
        operand = false;
    }
    if (open > 0) return lang_parser_error(cyp->p, "expected ')' in the label expression");
    while (ops != 0) CN_TRY(label_reduce(cyp, &ops, &vals));
    struct cy_lstack result;
    CN_TRY(lstack_pop(cyp, &vals, &result));
    *out = result.value;
    return CN_OK;
}

/* The quantifier of a group or relationship, as a range node: {m,n}, {n}, + or *, and GQL's ? (at most once). 0 when
 * none follows. */
static cn_status quantifier(struct cy *cyp, plan_ref *out)
{
    const struct lang_token *tok = nullptr;
    *out = 0;
    CN_TRY(peek(cyp, &tok));
    uint16_t kind = tok->kind;
    bool question = cyp->st->gql && kind == CY_P_QUESTION;
    if (kind != CY_P_LBRACE && kind != CY_P_PLUS && kind != CY_P_STAR && !question) return CN_OK;
    CN_TRY(take_node(cyp, CY_AST_RANGE, kind, out));
    if (kind != CY_P_LBRACE) return add_zeros(cyp, *out, 2);
    plan_ref lower = 0, upper = 0;
    bool comma = false;
    CN_TRY(peek(cyp, &tok));
    if (tok->kind == LANG_TOK_INTEGER) CN_TRY(take_node(cyp, LANG_AST_LITERAL, 0, &lower));
    CN_TRY(accept(cyp, CY_P_COMMA, &comma));
    CN_TRY(peek(cyp, &tok));
    if (comma && tok->kind == LANG_TOK_INTEGER) CN_TRY(take_node(cyp, LANG_AST_LITERAL, 0, &upper));
    if (!comma && lower == 0) return lang_parser_error(cyp->p, "expected a count or a ',' in the quantifier");
    if (!comma) upper = lower;
    CN_TRY(add(cyp, *out, lower));
    CN_TRY(add(cyp, *out, upper));
    if (comma) CN_TRY(set_flags(cyp, *out, CY_RANGE_DOTS));
    return expect(cyp, CY_P_RBRACE, "expected '}' after the quantifier");
}

/* A length with a sign or without its '*'. The TCK names this error separately from other syntax errors. */
static cn_status bad_length(struct cy *cyp)
{
    cn_status status = lang_parser_error(cyp->p, "a relationship length is * [min] [.. [max]] with unsigned bounds");
    struct base_error *error = cyp->p->scanner->ctx->error;
    if (error != nullptr)
        (void)snprintf(error->language_code, sizeof error->language_code, "SyntaxError.InvalidRelationshipPattern");
    return status;
}

/* The variable length of a relationship: * [min] [.. [max]]. */
static cn_status var_length(struct cy *cyp, plan_ref *out)
{
    const struct lang_token *tok = nullptr;
    plan_ref lower = 0, upper = 0;
    bool dots = false;
    CN_TRY(take_node(cyp, CY_AST_RANGE, CY_P_STAR, out));
    CN_TRY(peek(cyp, &tok));
    if (tok->kind == LANG_TOK_INTEGER) CN_TRY(take_node(cyp, LANG_AST_LITERAL, 0, &lower));
    CN_TRY(accept(cyp, CY_P_RANGE, &dots));
    CN_TRY(peek(cyp, &tok));
    if (dots && tok->kind == LANG_TOK_INTEGER) CN_TRY(take_node(cyp, LANG_AST_LITERAL, 0, &upper));
    CN_TRY(peek(cyp, &tok));
    if (tok->kind == CY_P_MINUS) return bad_length(cyp);
    if (!dots) upper = lower;
    CN_TRY(add(cyp, *out, lower));
    CN_TRY(add(cyp, *out, upper));
    return set_flags(cyp, *out, CY_RANGE_STAR | (dots ? CY_RANGE_DOTS : 0));
}

/* Queries. Each step consumes tokens, pushes or pops frames, and says what comes next. */

enum : uint8_t {
    Q_START = 0,
    Q_NEXT,
    Q_MATCH_WHERE,
    Q_WHERE_DONE,
    Q_PATTERN_DONE,
    Q_MERGE_ACTIONS,
    Q_PROJ_ITEM,
    Q_PROJ_ITEM_DONE,
    Q_ORDER_DONE,
    Q_PART_DONE,
    Q_UNWIND_DONE,
    Q_SET_DONE,
    Q_SET_VALUE_DONE,
    Q_LIST_DONE,
    Q_SUBQUERY_DONE,
    Q_PROC_ARG_DONE,
    Q_PROC_TAIL,
    Q_FOREACH_LIST,
    Q_LOAD_URL,
    Q_COPY_ITEM,
    Q_COPY_SOURCE,
    Q_COPY_MAP,
    Q_COPY_ITEM_END,
    Q_COPY_OPTIONS,
    Q_COPY_QUERY,
    Q_COPY_TARGET,
    Q_COPY_TO_MAP,
    Q_SCHEMA_OPTIONS,
    Q_GQL_FOR,
    Q_GQL_FILTER,
    Q_GQL_LET
};

/* A part of a clause (WHERE, SKIP, LIMIT): a clause node with the keyword of the part, under the current clause. */
static cn_status clause_part(struct cy *cyp, uint16_t keyword, plan_ref value)
{
    plan_ref part = 0;
    CN_TRY(lang_ast_new(cyp->p, CY_AST_CLAUSE, keyword, nullptr, &part));
    CN_TRY(add(cyp, part, value));
    return add(cyp, cyp->st->top.cur, part);
}

/* Starts a clause at the lookahead keyword and consumes that keyword. */
static cn_status start_clause(struct cy *cyp, uint16_t keyword, uint32_t flags)
{
    struct cy_frame *frame = &cyp->st->top;
    CN_TRY(take_node(cyp, CY_AST_CLAUSE, keyword, &frame->cur));
    if (flags != 0) CN_TRY(set_flags(cyp, frame->cur, flags));
    return add(cyp, frame->node, frame->cur);
}

/* The ALL quantifier of a projection or an aggregate. When '(' follows, ALL is the all() function instead, and the
 * token is kept for the operand hook, because the parser looks one token ahead. */
static cn_status skip_all(struct cy *cyp)
{
    const struct lang_token *tok = nullptr;
    CN_TRY(peek(cyp, &tok));
    if (tok->kind != CY_KW_ALL) return CN_OK;
    struct lang_token all = *tok;
    CN_TRY(lang_parser_advance(cyp->p));
    CN_TRY(peek(cyp, &tok));
    if (tok->kind == CY_P_LPAREN) {
        cyp->st->pending = all;
        cyp->st->has_pending = true;
    }
    return CN_OK;
}

/* Asks for a projection item and remembers where its text starts. */
static cn_status want_item(struct cy *cyp, uint8_t *verdict)
{
    const struct lang_token *tok = nullptr;
    CN_TRY(peek(cyp, &tok));
    cyp->st->top.mark = cyp->st->has_pending ? cyp->st->pending.offset : tok->offset;
    cyp->st->top.state = Q_PROJ_ITEM_DONE;
    *verdict = V_EXPR;
    return CN_OK;
}

/* A procedure call after CALL: a dotted name, then arguments in parentheses, or none. */
static cn_status procedure_head(struct cy *cyp, uint8_t *verdict)
{
    struct cy_frame *frame = &cyp->st->top;
    plan_ref proc = 0, name = 0;
    bool dot = false, paren = false, close = false;
    CN_TRY(new_node(cyp, CY_AST_PROCEDURE, 0, &proc));
    CN_TRY(take_name(cyp, LANG_AST_NAME, false, "expected a procedure name", &name));
    for (;;) {
        const struct lang_token *tok = nullptr;
        struct lang_ast node;
        CN_TRY(accept(cyp, CY_P_DOT, &dot));
        if (!dot) break;
        CN_TRY(peek(cyp, &tok));
        if (!is_schema_name(tok)) return lang_parser_error(cyp->p, "expected a procedure name");
        CN_TRY(ast_read(cyp, name, &node));
        node.len = tok->offset + tok->len - node.offset;
        CN_TRY(ast_write(cyp, name, &node));
        CN_TRY(lang_parser_advance(cyp->p));
    }
    CN_TRY(add(cyp, proc, name));
    CN_TRY(add(cyp, frame->cur, proc));
    frame->cur = proc;
    CN_TRY(accept(cyp, CY_P_LPAREN, &paren));
    if (paren)
        CN_TRY(accept(cyp, CY_P_RPAREN, &close));
    else
        CN_TRY(set_flags(cyp, proc, CY_FLAG_IMPLICIT_ARGS));
    frame->state = paren && !close ? Q_PROC_ARG_DONE : Q_PROC_TAIL;
    *verdict = paren && !close ? V_EXPR : V_AGAIN;
    return CN_OK;
}

/* YIELD * or YIELD field [AS variable], ... */
static cn_status yield_items(struct cy *cyp)
{
    const struct cy_frame *frame = &cyp->st->top;
    bool more = false;
    CN_TRY(accept(cyp, CY_P_STAR, &more));
    if (more) return set_flags(cyp, frame->cur, CY_FLAG_STAR);
    do {
        plan_ref item = 0, field = 0, alias = 0;
        bool has_alias = false;
        CN_TRY(new_node(cyp, CY_AST_ITEM, 0, &item));
        CN_TRY(take_name(cyp, LANG_AST_NAME, false, "expected a YIELD field", &field));
        CN_TRY(accept(cyp, CY_KW_AS, &has_alias));
        if (has_alias) CN_TRY(take_name(cyp, LANG_AST_VARIABLE, true, "expected a variable after AS", &alias));
        CN_TRY(add(cyp, item, field));
        CN_TRY(add(cyp, item, alias));
        CN_TRY(add(cyp, frame->cur, item));
        CN_TRY(accept(cyp, CY_P_COMMA, &more));
    } while (more);
    return CN_OK;
}

/* Whether the source text of [a, a + n) is equal to that of [b, b + m). */
static cn_status same_text(struct cy *cyp, uint64_t a, uint64_t n, uint64_t b, uint64_t m, bool *same)
{
    uint8_t x[128], y[128];
    *same = n == m;
    for (uint64_t off = 0; *same && off < n;) {
        const uint32_t want = n - off < sizeof x ? (uint32_t)(n - off) : (uint32_t)sizeof x;
        uint32_t got_x = 0, got_y = 0;
        CN_TRY(lang_scan_read(cyp->p->scanner, a + off, x, want, &got_x));
        CN_TRY(lang_scan_read(cyp->p->scanner, b + off, y, want, &got_y));
        if (got_x != want || got_y != want) return CN_ERR_INTERNAL;
        *same = memcmp(x, y, want) == 0;
        off += want;
    }
    return CN_OK;
}

/* GQL's RETURN ... GROUP BY at GROUP. Each name must be the item it's a return of (its alias, or the variable it is).
 * GROUP BY () is the empty grouping set. */
static cn_status group_by(struct cy *cyp)
{
    const struct cy_frame *frame = &cyp->st->top;
    struct lang_ast clause;
    uint64_t count = 0;
    bool more = false;
    CN_TRY(lang_parser_advance(cyp->p));
    CN_TRY(expect(cyp, CY_KW_BY, "expected BY after GROUP"));
    CN_TRY(set_flags(cyp, frame->cur, CY_FLAG_GQL_GROUP));
    CN_TRY(accept(cyp, CY_P_LPAREN, &more));
    if (more) return expect(cyp, CY_P_RPAREN, "expected ')' after GROUP BY (");
    CN_TRY(ast_read(cyp, frame->cur, &clause));
    CN_TRY(plan_list_count(cyp->p->arena, clause.children, &count));
    do {
        const struct lang_token *tok = nullptr;
        bool found = false;
        CN_TRY(peek(cyp, &tok));
        if (!is_symbol(tok)) return lang_parser_error(cyp->p, "expected a return item's name in GROUP BY");
        for (uint64_t i = 0; i < count && !found; i++) {
            plan_ref item_ref = 0, name_ref = 0;
            struct lang_ast item, name;
            CN_TRY(plan_list_get(cyp->p->arena, clause.children, i, &item_ref));
            CN_TRY(ast_read(cyp, item_ref, &item));
            if (item.kind != CY_AST_ITEM || item.op == CY_P_STAR) continue;
            CN_TRY(child_at(cyp, item_ref, 1, &name_ref));
            if (name_ref == 0) CN_TRY(child_at(cyp, item_ref, 0, &name_ref));
            CN_TRY(ast_read(cyp, name_ref, &name));
            if (name.kind == LANG_AST_VARIABLE)
                CN_TRY(same_text(cyp, name.offset, name.len, tok->offset, tok->len, &found));
            if (found) CN_TRY(set_flags(cyp, item_ref, CY_FLAG_GQL_GROUP));
        }
        if (!found) return lang_parser_error(cyp->p, "GROUP BY names a return item");
        CN_TRY(lang_parser_advance(cyp->p));
        CN_TRY(accept(cyp, CY_P_COMMA, &more));
    } while (more);
    return CN_OK;
}

/* What follows the projection items: ORDER BY, SKIP or OFFSET, LIMIT, WHERE for WITH, and GQL's GROUP BY for RETURN. */
static cn_status projection_tail(struct cy *cyp, uint8_t *verdict)
{
    struct cy_frame *frame = &cyp->st->top;
    const struct lang_token *tok = nullptr;
    uint16_t next = 0;
    struct lang_ast clause;
    CN_TRY(peek(cyp, &tok));
    CN_TRY(ast_read(cyp, frame->cur, &clause));
    if (cyp->st->gql && clause.op == CY_KW_RETURN && is_word(cyp, tok, "GROUP")) CN_TRY(group_by(cyp));
    CN_TRY(look_kind(cyp, &next));
    frame->state = Q_NEXT;
    if (next == CY_KW_ORDER) {
        CN_TRY(lang_parser_advance(cyp->p));
        CN_TRY(expect(cyp, CY_KW_BY, "expected BY after ORDER"));
        frame->state = Q_ORDER_DONE;
        *verdict = V_EXPR;
    } else if (next == CY_KW_SKIP || next == CY_KW_OFFSET || next == CY_KW_LIMIT ||
               (next == CY_KW_WHERE && clause.op == CY_KW_WITH && !(clause.flags & CY_FLAG_GQL_STAR))) {
        CN_TRY(lang_parser_advance(cyp->p));
        frame->pad = next == CY_KW_OFFSET ? CY_KW_SKIP : next;
        frame->state = Q_PART_DONE;
        *verdict = V_EXPR;
    }
    return CN_OK;
}

/* The element of an index or constraint: (v:Label) or ()-[v:TYPE]-(), with either arrow allowed. Adds the variable and
 * the label or type. */
static cn_status schema_element(struct cy *cyp, plan_ref schema)
{
    plan_ref var = 0, label = 0;
    bool taken = false;
    CN_TRY(expect(cyp, CY_P_LPAREN, "expected '(' after FOR"));
    CN_TRY(accept(cyp, CY_P_RPAREN, &taken));
    if (taken) {
        CN_TRY(set_flags(cyp, schema, CY_SCHEMA_REL));
        CN_TRY(accept(cyp, CY_P_LT, &taken));
        CN_TRY(expect(cyp, CY_P_MINUS, "expected '-['"));
        CN_TRY(expect(cyp, CY_P_LBRACKET, "expected '-['"));
    }
    CN_TRY(take_name(cyp, LANG_AST_VARIABLE, true, "expected a variable", &var));
    CN_TRY(expect(cyp, CY_P_COLON, "expected ':' and a label or type"));
    CN_TRY(take_name(cyp, LANG_AST_NAME, false, "expected a label or type", &label));
    CN_TRY(add(cyp, schema, var));
    CN_TRY(add(cyp, schema, label));
    struct lang_ast node;
    CN_TRY(ast_read(cyp, schema, &node));
    if (!(node.flags & CY_SCHEMA_REL)) return expect(cyp, CY_P_RPAREN, "expected ')'");
    CN_TRY(expect(cyp, CY_P_RBRACKET, "expected ']-'"));
    CN_TRY(expect(cyp, CY_P_MINUS, "expected ']-'"));
    CN_TRY(accept(cyp, CY_P_GT, &taken));
    CN_TRY(expect(cyp, CY_P_LPAREN, "expected '()'"));
    return expect(cyp, CY_P_RPAREN, "expected '()'");
}

/* v.p, or v.p, w.q ... up to close (')' or ']') when it is given: the variable and key of each property. */
static cn_status schema_props(struct cy *cyp, plan_ref schema, uint16_t close)
{
    const bool parenthesized = close != 0;
    bool more = true;
    while (more) {
        plan_ref var = 0, key = 0;
        CN_TRY(take_name(cyp, LANG_AST_VARIABLE, true, "expected a property as v.key", &var));
        CN_TRY(expect(cyp, CY_P_DOT, "expected a property as v.key"));
        CN_TRY(take_name(cyp, LANG_AST_NAME, false, "expected a property key", &key));
        CN_TRY(add(cyp, schema, var));
        CN_TRY(add(cyp, schema, key));
        more = false;
        if (parenthesized) CN_TRY(accept(cyp, CY_P_COMMA, &more));
    }
    if (!parenthesized) return CN_OK;
    return expect(cyp, close, close == CY_P_RPAREN ? "expected ')'" : "expected ']'");
}

/* IS UNIQUE, IS NODE KEY, IS RELATIONSHIP KEY, IS KEY or IS NOT NULL. */
static cn_status schema_rule(struct cy *cyp, plan_ref schema)
{
    const struct lang_token *tok = nullptr;
    bool taken = false;
    CN_TRY(accept(cyp, CY_KW_IS_NOT_NULL, &taken));
    if (taken) return set_flags(cyp, schema, CY_SCHEMA_NOT_NULL);
    CN_TRY(expect(cyp, CY_KW_IS, "expected IS UNIQUE, IS KEY or IS NOT NULL"));
    CN_TRY(accept(cyp, CY_KW_UNIQUE, &taken));
    if (taken) return set_flags(cyp, schema, CY_SCHEMA_UNIQUE);
    CN_TRY(peek(cyp, &tok));
    if (is_word(cyp, tok, "NODE") || is_word(cyp, tok, "RELATIONSHIP")) {
        CN_TRY(lang_parser_advance(cyp->p));
        CN_TRY(peek(cyp, &tok));
    }
    if (!is_word(cyp, tok, "KEY")) return lang_parser_error(cyp->p, "expected IS UNIQUE, IS KEY or IS NOT NULL");
    CN_TRY(lang_parser_advance(cyp->p));
    return set_flags(cyp, schema, CY_SCHEMA_KEY);
}

/* CREATE INDEX [name] [IF NOT EXISTS] FOR element ON (v.p, ...), CREATE FULLTEXT INDEX ... ON EACH [v.p, ...]
 * [OPTIONS map], CREATE VECTOR INDEX ... ON v.p [OPTIONS map], CREATE CONSTRAINT [name] [IF NOT EXISTS] FOR element
 * REQUIRE props rule, DROP INDEX name [IF EXISTS], DROP CONSTRAINT name [IF EXISTS], after CREATE or DROP and, for
 * the full-text and vector forms, after FULLTEXT or VECTOR (search the CY_SCHEMA_ flag). */
static cn_status schema_command(struct cy *cyp, bool create, bool index, uint32_t search, uint8_t *verdict)
{
    struct cy_frame *frame = &cyp->st->top;
    const uint16_t op = create ? (index ? PLAN_CATALOG_CREATE_INDEX : PLAN_CATALOG_CREATE_CONSTRAINT)
                               : (index ? PLAN_CATALOG_DROP_INDEX : PLAN_CATALOG_DROP_CONSTRAINT);
    const struct lang_token *tok = nullptr;
    plan_ref name = 0;
    bool taken = false, if_seen = false;
    CN_TRY(set_kind(cyp, frame->cur, CY_AST_SCHEMA, op));
    if (search != 0) CN_TRY(set_flags(cyp, frame->cur, search));
    CN_TRY(lang_parser_advance(cyp->p));
    CN_TRY(peek(cyp, &tok));
    if (tok->kind != CY_KW_FOR) {
        const struct lang_token first = *tok;
        CN_TRY(take_name(cyp, LANG_AST_NAME, false, "expected a name", &name));
        CN_TRY(peek(cyp, &tok));
        // IF NOT EXISTS without a name before it: IF was not the name.
        if_seen = create && tok->kind == CY_KW_NOT && is_word(cyp, &first, "IF");
        if (if_seen) name = 0;
    }
    if (!if_seen && is_word(cyp, tok, "IF")) {
        CN_TRY(lang_parser_advance(cyp->p));
        if_seen = true;
    }
    if (if_seen) {
        if (create) CN_TRY(expect(cyp, CY_KW_NOT, "expected IF NOT EXISTS"));
        CN_TRY(expect(cyp, CY_KW_EXISTS, create ? "expected IF NOT EXISTS" : "expected IF EXISTS"));
        CN_TRY(set_flags(cyp, frame->cur, CY_SCHEMA_IF));
    }
    CN_TRY(add(cyp, frame->cur, name));
    frame->state = Q_NEXT;
    if (!create) return name != 0 ? CN_OK : lang_parser_error(cyp->p, "expected the name to drop");
    CN_TRY(expect(cyp, CY_KW_FOR, "expected FOR"));
    CN_TRY(schema_element(cyp, frame->cur));
    if (!index) {
        CN_TRY(expect(cyp, CY_KW_REQUIRE, "expected REQUIRE"));
        CN_TRY(accept(cyp, CY_P_LPAREN, &taken));
        CN_TRY(schema_props(cyp, frame->cur, taken ? CY_P_RPAREN : 0));
        return schema_rule(cyp, frame->cur);
    }
    CN_TRY(expect(cyp, CY_KW_ON, "expected ON"));
    if (search == CY_SCHEMA_FULLTEXT) {
        CN_TRY(peek(cyp, &tok));
        if (!is_word(cyp, tok, "EACH")) return lang_parser_error(cyp->p, "expected EACH after ON");
        CN_TRY(lang_parser_advance(cyp->p));
        CN_TRY(expect(cyp, CY_P_LBRACKET, "expected '[' after EACH"));
        CN_TRY(schema_props(cyp, frame->cur, CY_P_RBRACKET));
    } else if (search == CY_SCHEMA_VECTOR) {
        CN_TRY(accept(cyp, CY_P_LPAREN, &taken));
        CN_TRY(schema_props(cyp, frame->cur, taken ? CY_P_RPAREN : 0));
    } else {
        CN_TRY(expect(cyp, CY_P_LPAREN, "expected '(' after ON"));
        return schema_props(cyp, frame->cur, CY_P_RPAREN);
    }
    CN_TRY(accept(cyp, CY_KW_OPTIONS, &taken));
    if (!taken) return CN_OK;
    CN_TRY(set_flags(cyp, frame->cur, CY_SCHEMA_OPTIONS));
    frame->state = Q_SCHEMA_OPTIONS;
    *verdict = V_EXPR;
    return CN_OK;
}

/* After CREATE or DROP, INDEX or CONSTRAINT starts a schema command. After CREATE, so do FULLTEXT INDEX and VECTOR
 * INDEX. */
static cn_status schema_start(struct cy *cyp, bool create, bool *started, uint8_t *verdict)
{
    const struct lang_token *tok = nullptr;
    CN_TRY(peek(cyp, &tok));
    const uint32_t search = !create                         ? 0
                            : is_word(cyp, tok, "FULLTEXT") ? CY_SCHEMA_FULLTEXT
                            : is_word(cyp, tok, "VECTOR")   ? CY_SCHEMA_VECTOR
                                                            : 0;
    if (search != 0) {
        CN_TRY(lang_parser_advance(cyp->p));
        CN_TRY(peek(cyp, &tok));
        if (!is_word(cyp, tok, "INDEX")) return lang_parser_error(cyp->p, "expected INDEX");
    }
    const bool index = is_word(cyp, tok, "INDEX");
    *started = index || tok->kind == CY_KW_CONSTRAINT;
    return *started ? schema_command(cyp, create, index, search, verdict) : CN_OK;
}

/* GQL statements */

/* A WITH * clause at the lookahead token, which it leaves in place: the tree of FILTER, LET, and the ORDER BY, OFFSET
 * and LIMIT statements. */
static cn_status star_with(struct cy *cyp, uint32_t flags)
{
    struct cy_frame *frame = &cyp->st->top;
    plan_ref star = 0;
    CN_TRY(new_node(cyp, CY_AST_CLAUSE, CY_KW_WITH, &frame->cur));
    CN_TRY(set_flags(cyp, frame->cur, flags));
    CN_TRY(add(cyp, frame->node, frame->cur));
    CN_TRY(new_node(cyp, CY_AST_ITEM, CY_P_STAR, &star));
    return add(cyp, frame->cur, star);
}

/* One LET definition, x = value, as WITH *, value AS x. The variable waits in mark for the value. */
static cn_status let_definition(struct cy *cyp, uint8_t *verdict)
{
    struct cy_frame *frame = &cyp->st->top;
    plan_ref var = 0;
    CN_TRY(star_with(cyp, CY_FLAG_GQL_NO_AGG));
    CN_TRY(take_name(cyp, LANG_AST_VARIABLE, true, "expected a variable in LET", &var));
    CN_TRY(expect(cyp, CY_P_EQ, "expected '=' after the LET variable"));
    frame->mark = var;
    frame->state = Q_GQL_LET;
    *verdict = V_EXPR;
    return CN_OK;
}

static cn_status let_value(struct cy *cyp, plan_ref got, uint8_t *verdict)
{
    struct cy_frame *frame = &cyp->st->top;
    plan_ref item = 0;
    bool more = false;
    CN_TRY(lang_ast_new(cyp->p, CY_AST_ITEM, 0, nullptr, &item));
    CN_TRY(add(cyp, item, got));
    CN_TRY(add(cyp, item, frame->mark));
    CN_TRY(add(cyp, frame->cur, item));
    CN_TRY(accept(cyp, CY_P_COMMA, &more));
    frame->state = Q_NEXT;
    return more ? let_definition(cyp, verdict) : CN_OK;
}

/* s NEXT [YIELD a [AS b], ...] s2: the RETURN that ends s passes its columns on as a WITH, and YIELD keeps some of
 * them. A composite s runs as CALL { s }. */
static cn_status next_statement(struct cy *cyp)
{
    struct cy_frame *frame = &cyp->st->top;
    struct lang_ast query, clause;
    uint64_t count = 0;
    bool composite = false, more = false;
    plan_ref last = 0, with = 0;
    if (frame->state == Q_START) return lang_parser_error(cyp->p, "expected a statement before NEXT");
    CN_TRY(ast_read(cyp, frame->node, &query));
    CN_TRY(plan_list_count(cyp->p->arena, query.children, &count));
    for (uint64_t i = 0; i < count && !composite; i++) {
        CN_TRY(child_at(cyp, frame->node, i, &last));
        CN_TRY(ast_read(cyp, last, &clause));
        composite = clause.kind == CY_AST_UNION;
    }
    if (composite) {
        plan_ref call = 0, outer = 0;
        CN_TRY(new_node(cyp, CY_AST_CLAUSE, CY_KW_CALL, &call));
        CN_TRY(add(cyp, call, frame->node));
        CN_TRY(new_node(cyp, CY_AST_QUERY, 0, &outer));
        CN_TRY(add(cyp, outer, call));
        frame->node = outer;
    } else if (clause.kind == CY_AST_CLAUSE && clause.op == CY_KW_RETURN) {
        CN_TRY(set_kind(cyp, last, CY_AST_CLAUSE, CY_KW_WITH));
    }
    CN_TRY(lang_parser_advance(cyp->p));
    frame->state = Q_START;
    CN_TRY(accept(cyp, CY_KW_YIELD, &more));
    if (!more) return CN_OK;
    CN_TRY(new_node(cyp, CY_AST_CLAUSE, CY_KW_WITH, &with));
    CN_TRY(add(cyp, frame->node, with));
    frame->cur = with;
    do {
        plan_ref item = 0, var = 0, alias = 0;
        bool as = false;
        CN_TRY(new_node(cyp, CY_AST_ITEM, 0, &item));
        CN_TRY(take_name(cyp, LANG_AST_VARIABLE, true, "expected a variable after YIELD", &var));
        CN_TRY(accept(cyp, CY_KW_AS, &as));
        if (as) CN_TRY(take_name(cyp, LANG_AST_VARIABLE, true, "expected a variable after AS", &alias));
        CN_TRY(add(cyp, item, var));
        CN_TRY(add(cyp, item, alias));
        CN_TRY(add(cyp, with, item));
        CN_TRY(accept(cyp, CY_P_COMMA, &more));
    } while (more);
    frame->state = Q_NEXT;
    return CN_OK;
}

/* GQL's match mode after MATCH: REPEATABLE ELEMENT [BINDINGS] or ELEMENTS, or DIFFERENT EDGE [BINDINGS] or EDGES
 * (RELATIONSHIP for EDGE), which is the default. */
static cn_status match_mode(struct cy *cyp)
{
    const struct lang_token *tok = nullptr;
    CN_TRY(peek(cyp, &tok));
    const bool repeatable = is_word(cyp, tok, "REPEATABLE");
    if (!repeatable && !is_word(cyp, tok, "DIFFERENT")) return CN_OK;
    CN_TRY(lang_parser_advance(cyp->p));
    CN_TRY(peek(cyp, &tok));
    const bool plural =
        repeatable ? is_word(cyp, tok, "ELEMENTS") : is_word(cyp, tok, "EDGES") || is_word(cyp, tok, "RELATIONSHIPS");
    const bool single =
        repeatable ? is_word(cyp, tok, "ELEMENT") : is_word(cyp, tok, "EDGE") || is_word(cyp, tok, "RELATIONSHIP");
    if (!plural && !single)
        return lang_parser_error(cyp->p,
                                 repeatable ? "expected ELEMENTS after REPEATABLE" : "expected EDGES after DIFFERENT");
    CN_TRY(lang_parser_advance(cyp->p));
    CN_TRY(peek(cyp, &tok));
    if (single && is_word(cyp, tok, "BINDINGS")) CN_TRY(lang_parser_advance(cyp->p));
    return repeatable ? set_flags(cyp, cyp->st->top.cur, CY_FLAG_REPEATABLE) : CN_OK;
}

/* The GQL statements, and the openCypher clauses that GQL does not have. When *handled is false, the token is left to
 * query_clause. */
static cn_status gql_clause(struct cy *cyp, uint16_t next, uint8_t *verdict, bool *handled)
{
    struct cy_frame *frame = &cyp->st->top;
    const struct lang_token *tok = nullptr;
    plan_ref node = 0;
    bool taken = false;
    *handled = true;
    switch (next) {
    case CY_KW_WITH:
    case CY_KW_UNWIND:
    case CY_KW_MERGE:
    case CY_KW_CREATE:
    case CY_KW_FOREACH:
    case CY_KW_LOAD:
    case CY_KW_COPY:
    case CY_KW_DROP:
    case CY_KW_MANDATORY: return lang_parser_error(cyp->p, "this openCypher clause is not GQL");
    case CY_KW_FOR:
        CN_TRY(start_clause(cyp, CY_KW_UNWIND, 0));
        CN_TRY(take_name(cyp, LANG_AST_VARIABLE, true, "expected a variable after FOR", &node));
        CN_TRY(expect(cyp, CY_KW_IN, "expected IN"));
        frame->mark = node;
        frame->state = Q_GQL_FOR;
        *verdict = V_EXPR;
        return CN_OK;
    case CY_KW_ORDER:
    case CY_KW_SKIP:
    case CY_KW_OFFSET:
    case CY_KW_LIMIT: CN_TRY(star_with(cyp, CY_FLAG_GQL_STAR)); return projection_tail(cyp, verdict);
    default: break;
    }
    CN_TRY(peek(cyp, &tok));
    const uint16_t conjunction = next == CY_KW_UNION              ? 0
                                 : is_word(cyp, tok, "EXCEPT")    ? CY_GQL_EXCEPT
                                 : is_word(cyp, tok, "INTERSECT") ? CY_GQL_INTERSECT
                                 : is_word(cyp, tok, "OTHERWISE") ? CY_GQL_OTHERWISE
                                                                  : UINT16_MAX;
    if (conjunction != UINT16_MAX) {
        if (frame->state == Q_START) return lang_parser_error(cyp->p, "expected a statement before the conjunction");
        if (conjunction == CY_GQL_OTHERWISE) return refuse(cyp, "OTHERWISE (GQ02) is not supported");
        CN_TRY(take_node(cyp, CY_AST_UNION, conjunction, &node));
        CN_TRY(accept(cyp, CY_KW_ALL, &taken));
        if (taken) CN_TRY(set_flags(cyp, node, CY_FLAG_ALL));
        if (!taken) CN_TRY(accept(cyp, CY_KW_DISTINCT, &taken));
        CN_TRY(add(cyp, frame->node, node));
        frame->state = Q_START;
        return CN_OK;
    }
    if (is_word(cyp, tok, "INSERT")) {
        CN_TRY(start_clause(cyp, CY_KW_CREATE, 0));
        frame->state = Q_PATTERN_DONE;
        return push_pattern(cyp, 0);
    }
    if (is_word(cyp, tok, "NODETACH")) {
        CN_TRY(start_clause(cyp, CY_KW_DELETE, 0));
        CN_TRY(expect(cyp, CY_KW_DELETE, "expected DELETE after NODETACH"));
        frame->state = Q_LIST_DONE;
        *verdict = V_EXPR;
        return CN_OK;
    }
    if (is_word(cyp, tok, "FILTER")) {
        CN_TRY(star_with(cyp, CY_FLAG_GQL_NO_AGG));
        CN_TRY(lang_parser_advance(cyp->p));
        CN_TRY(accept(cyp, CY_KW_WHERE, &taken));
        frame->state = Q_GQL_FILTER;
        *verdict = V_EXPR;
        return CN_OK;
    }
    if (is_word(cyp, tok, "LET")) {
        CN_TRY(lang_parser_advance(cyp->p));
        return let_definition(cyp, verdict);
    }
    if (is_word(cyp, tok, "NEXT")) return next_statement(cyp);
    if (is_word(cyp, tok, "FINISH")) {
        CN_TRY(take_node(cyp, CY_AST_CLAUSE, CY_GQL_FINISH, &node));
        CN_TRY(add(cyp, frame->node, node));
        frame->state = Q_NEXT;
        return CN_OK;
    }
    *handled = false;
    return CN_OK;
}

static cn_status copy_graph(struct cy *cyp, plan_ref word, uint8_t *verdict);

/* After CALL: a procedure or a subquery. Before its '{', a subquery may have a scope of (), (*) or (a, b): a LIST node
 * of the variables, with op '*' for all, which is the clause's first child. */
static cn_status call_head(struct cy *cyp, uint8_t *verdict)
{
    struct cy_frame *frame = &cyp->st->top;
    const struct lang_token *tok = nullptr;
    bool taken = false;
    CN_TRY(peek(cyp, &tok));
    if (tok->kind == CY_P_LPAREN) {
        plan_ref scope = 0, var = 0;
        CN_TRY(lang_parser_advance(cyp->p));
        CN_TRY(peek(cyp, &tok));
        const bool star = tok->kind == CY_P_STAR;
        CN_TRY(new_node(cyp, LANG_AST_LIST, star ? CY_P_STAR : 0, &scope));
        if (star) CN_TRY(lang_parser_advance(cyp->p));
        for (taken = !star && tok->kind != CY_P_RPAREN; taken;) {
            CN_TRY(take_name(cyp, LANG_AST_VARIABLE, true, "expected a variable in the subquery's scope", &var));
            CN_TRY(add(cyp, scope, var));
            CN_TRY(accept(cyp, CY_P_COMMA, &taken));
        }
        CN_TRY(expect(cyp, CY_P_RPAREN, "expected ')' after the subquery's scope"));
        CN_TRY(add(cyp, frame->cur, scope));
        CN_TRY(expect(cyp, CY_P_LBRACE, "expected '{' after the subquery's scope"));
        taken = true;
    } else {
        CN_TRY(accept(cyp, CY_P_LBRACE, &taken));
    }
    if (!taken) {
        struct lang_ast clause;
        CN_TRY(ast_read(cyp, frame->cur, &clause));
        if (clause.flags & CY_FLAG_OPTIONAL)
            return lang_parser_error(cyp->p, "expected '{' or '(' after OPTIONAL CALL");
        return procedure_head(cyp, verdict);
    }
    frame->state = Q_SUBQUERY_DONE;
    return push_query(cyp, 0, CY_P_RBRACE);
}

/* After a subquery's '}': IN TRANSACTIONS asks for a commit between batches of rows, which a statement does not do. */
static cn_status subquery_done(struct cy *cyp, plan_ref query)
{
    struct cy_frame *frame = &cyp->st->top;
    const struct lang_token *tok = nullptr;
    frame->state = Q_NEXT;
    CN_TRY(add(cyp, frame->cur, query));
    CN_TRY(peek(cyp, &tok));
    if (tok->kind != CY_KW_IN) return CN_OK;
    CN_TRY(lang_parser_advance(cyp->p));
    CN_TRY(peek(cyp, &tok));
    if (!is_word(cyp, tok, "TRANSACTIONS")) return lang_parser_error(cyp->p, "expected TRANSACTIONS after IN");
    return refuse(cyp, "CALL { } IN TRANSACTIONS is not supported: a statement commits once, at its end");
}

static cn_status query_clause(struct cy *cyp, uint8_t *verdict)
{
    struct cy_frame *frame = &cyp->st->top;
    const struct lang_token *tok = nullptr;
    uint16_t next = 0;
    bool taken = false;
    CN_TRY(look_kind(cyp, &next));
    if (cyp->st->gql) {
        CN_TRY(gql_clause(cyp, next, verdict, &taken));
        if (taken) return CN_OK;
    }
    switch (next) {
    case CY_KW_OPTIONAL:
    case CY_KW_MANDATORY: {
        uint32_t flag = next == CY_KW_OPTIONAL ? CY_FLAG_OPTIONAL : CY_FLAG_MANDATORY;
        CN_TRY(lang_parser_advance(cyp->p));
        CN_TRY(look_kind(cyp, &next));
        if (next == CY_KW_CALL && flag == CY_FLAG_OPTIONAL) {
            CN_TRY(start_clause(cyp, next, flag));
            return call_head(cyp, verdict);
        }
        if (next != CY_KW_MATCH)
            return lang_parser_error(cyp->p, flag == CY_FLAG_OPTIONAL ? "expected MATCH or CALL" : "expected MATCH");
        CN_TRY(start_clause(cyp, CY_KW_MATCH, flag));
        if (cyp->st->gql) CN_TRY(match_mode(cyp));
        frame->state = Q_MATCH_WHERE;
        return push_pattern(cyp, 0);
    }
    case CY_KW_MATCH:
        CN_TRY(start_clause(cyp, next, 0));
        if (cyp->st->gql) CN_TRY(match_mode(cyp));
        frame->state = Q_MATCH_WHERE;
        return push_pattern(cyp, 0);
    case CY_KW_CREATE:
        CN_TRY(start_clause(cyp, next, 0));
        CN_TRY(schema_start(cyp, true, &taken, verdict));
        if (taken) return CN_OK;
        frame->state = Q_PATTERN_DONE;
        return push_pattern(cyp, 0);
    case CY_KW_MERGE:
        CN_TRY(start_clause(cyp, next, 0));
        frame->state = Q_MERGE_ACTIONS;
        return push_pattern(cyp, FF_SINGLE);
    case CY_KW_WITH:
    case CY_KW_RETURN:
        CN_TRY(start_clause(cyp, next, 0));
        CN_TRY(accept(cyp, CY_KW_DISTINCT, &taken));
        if (taken)
            CN_TRY(set_flags(cyp, frame->cur, CY_FLAG_DISTINCT));
        else
            CN_TRY(skip_all(cyp));
        frame->flags |= FF_STAR;
        frame->state = Q_PROJ_ITEM;
        return CN_OK;
    case CY_KW_UNWIND:
    case CY_KW_SET:
    case CY_KW_REMOVE:
    case CY_KW_DELETE:
        CN_TRY(start_clause(cyp, next, 0));
        frame->state = next == CY_KW_UNWIND ? Q_UNWIND_DONE : next == CY_KW_SET ? Q_SET_DONE : Q_LIST_DONE;
        *verdict = V_EXPR;
        return CN_OK;
    case CY_KW_DETACH:
        CN_TRY(start_clause(cyp, CY_KW_DELETE, CY_FLAG_DETACH));
        CN_TRY(expect(cyp, CY_KW_DELETE, "expected DELETE after DETACH"));
        frame->state = Q_LIST_DONE;
        *verdict = V_EXPR;
        return CN_OK;
    case CY_KW_CALL: CN_TRY(start_clause(cyp, next, 0)); return call_head(cyp, verdict);
    case CY_KW_FOREACH: {
        plan_ref var = 0;
        CN_TRY(start_clause(cyp, next, 0));
        CN_TRY(expect(cyp, CY_P_LPAREN, "expected '(' after FOREACH"));
        CN_TRY(take_name(cyp, LANG_AST_VARIABLE, true, "expected a variable", &var));
        CN_TRY(add(cyp, frame->cur, var));
        CN_TRY(expect(cyp, CY_KW_IN, "expected IN"));
        frame->state = Q_FOREACH_LIST;
        *verdict = V_EXPR;
        return CN_OK;
    }
    case CY_KW_DROP:
        CN_TRY(start_clause(cyp, next, 0));
        CN_TRY(schema_start(cyp, false, &taken, verdict));
        return taken ? CN_OK : lang_parser_error(cyp->p, "expected INDEX or CONSTRAINT after DROP");
    case CY_KW_COPY: {
        CN_TRY(start_clause(cyp, next, 0));
        CN_TRY(accept(cyp, CY_P_LPAREN, &taken));
        if (taken) {
            frame->state = Q_COPY_QUERY;
            return push_query(cyp, 0, CY_P_RPAREN);
        }
        CN_TRY(peek(cyp, &tok));
        if (is_word(cyp, tok, "GRAPH")) {
            plan_ref word = 0;
            CN_TRY(take_node(cyp, LANG_AST_NAME, 0, &word));
            return copy_graph(cyp, word, verdict);
        }
        frame->state = Q_COPY_ITEM;
        return CN_OK;
    }
    case CY_KW_LOAD:
        CN_TRY(start_clause(cyp, next, 0));
        CN_TRY(expect(cyp, CY_KW_CSV, "expected CSV after LOAD"));
        CN_TRY(accept(cyp, CY_KW_WITH, &taken));
        if (taken) {
            CN_TRY(expect(cyp, CY_KW_HEADERS, "expected HEADERS"));
            CN_TRY(set_flags(cyp, frame->cur, CY_FLAG_HEADERS));
        }
        CN_TRY(expect(cyp, CY_KW_FROM, "expected FROM"));
        frame->state = Q_LOAD_URL;
        *verdict = V_EXPR;
        return CN_OK;
    case CY_KW_UNION: {
        plan_ref union_node = 0;
        if (frame->state == Q_START) return lang_parser_error(cyp->p, "expected a clause before UNION");
        CN_TRY(take_node(cyp, CY_AST_UNION, 0, &union_node));
        CN_TRY(accept(cyp, CY_KW_ALL, &taken));
        if (taken) CN_TRY(set_flags(cyp, union_node, CY_FLAG_ALL));
        if (!taken) CN_TRY(accept(cyp, CY_KW_DISTINCT, &taken));
        CN_TRY(add(cyp, frame->node, union_node));
        frame->state = Q_START;
        return CN_OK;
    }
    default: break;
    }
    // A GQL statement ends where COMMIT, ROLLBACK or SESSION CLOSE follows. The GQL front end reads those words.
    CN_TRY(peek(cyp, &tok));
    const bool txn_end =
        cyp->st->gql && (is_word(cyp, tok, "COMMIT") || is_word(cyp, tok, "ROLLBACK") || is_word(cyp, tok, "SESSION"));
    bool end = next == frame->term || (frame->term == LANG_TOK_END && (next == CY_P_SEMICOLON || txn_end));
    if (!end || frame->state == Q_START) return lang_parser_error(cyp->p, "expected a clause");
    *verdict = V_DONE;
    return next == LANG_TOK_END || next == CY_P_SEMICOLON || txn_end ? CN_OK : lang_parser_advance(cyp->p);
}

/* After a SET item: another item after ',', else the next clause or the next ON action of a MERGE. */
static cn_status set_next(struct cy *cyp, uint8_t *verdict)
{
    struct cy_frame *frame = &cyp->st->top;
    struct lang_ast clause;
    bool taken = false;
    CN_TRY(accept(cyp, CY_P_COMMA, &taken));
    *verdict = taken ? V_EXPR : V_AGAIN;
    frame->state = Q_SET_DONE;
    if (taken) return CN_OK;
    CN_TRY(ast_read(cyp, frame->cur, &clause));
    frame->state = clause.op == CY_KW_ON ? Q_MERGE_ACTIONS : Q_NEXT;
    cyp->st->delivered = 0;
    return clause.op == CY_KW_ON ? last_child(cyp, frame->node, &frame->cur) : CN_OK;
}

/* Parse the value as a fresh expression, so that comparisons and boolean operators bind inside it. */
static cn_status set_item(struct cy *cyp, plan_ref got, uint8_t *verdict)
{
    struct cy_frame *frame = &cyp->st->top;
    uint16_t op = 0;
    CN_TRY(look_kind(cyp, &op));
    if (op == CY_P_EQ || op == CY_P_PLUS_EQ) {
        plan_ref item = 0;
        CN_TRY(take_node(cyp, CY_AST_SET_ITEM, op, &item));
        CN_TRY(add(cyp, item, got));
        CN_TRY(add(cyp, frame->cur, item));
        frame->state = Q_SET_VALUE_DONE;
        *verdict = V_EXPR;
        return CN_OK;
    }
    CN_TRY(add(cyp, frame->cur, got));
    return set_next(cyp, verdict);
}

/* MERGE after its pattern or after an ON action: ON CREATE SET or ON MATCH SET opens an ON clause under MERGE, whose
 * items are parsed as SET items. */
static cn_status merge_actions(struct cy *cyp, plan_ref got, uint8_t *verdict)
{
    struct cy_frame *frame = &cyp->st->top;
    plan_ref part = 0;
    uint16_t next = 0;
    bool taken = false;
    if (got != 0) CN_TRY(add(cyp, frame->cur, got));
    CN_TRY(accept(cyp, CY_KW_ON, &taken));
    frame->state = Q_NEXT;
    if (!taken) return CN_OK;
    CN_TRY(look_kind(cyp, &next));
    if (next != CY_KW_CREATE && next != CY_KW_MATCH)
        return lang_parser_error(cyp->p, "expected CREATE or MATCH after ON");
    CN_TRY(lang_parser_advance(cyp->p));
    CN_TRY(expect(cyp, CY_KW_SET, "expected SET"));
    CN_TRY(lang_ast_new(cyp->p, CY_AST_CLAUSE, CY_KW_ON, nullptr, &part));
    if (next == CY_KW_CREATE) CN_TRY(set_flags(cyp, part, CY_FLAG_ON_CREATE));
    CN_TRY(last_child(cyp, frame->node, &frame->cur));
    CN_TRY(add(cyp, frame->cur, part));
    frame->cur = part;
    frame->state = Q_SET_DONE;
    *verdict = V_EXPR;
    return CN_OK;
}

/* WITH and RETURN: '*', followed by items with optional aliases, followed by ORDER BY, SKIP, LIMIT and WHERE. */
static cn_status projection_step(struct cy *cyp, plan_ref got, uint8_t *verdict)
{
    struct cy_frame *frame = &cyp->st->top;
    const struct lang_token *tok = nullptr;
    uint16_t next = 0;
    bool taken = false;
    switch (frame->state) {
    case Q_PROJ_ITEM:
        CN_TRY(look_kind(cyp, &next));
        if ((frame->flags & FF_STAR) && next == CY_P_STAR) {
            plan_ref star = 0;
            CN_TRY(take_node(cyp, CY_AST_ITEM, CY_P_STAR, &star));
            CN_TRY(add(cyp, frame->cur, star));
            CN_TRY(accept(cyp, CY_P_COMMA, &taken));
            frame->flags &= (uint16_t)~FF_STAR;
            if (!taken) return projection_tail(cyp, verdict);
        }
        frame->flags &= (uint16_t)~FF_STAR;
        return want_item(cyp, verdict);
    case Q_PROJ_ITEM_DONE: {
        plan_ref item = 0, alias = 0;
        CN_TRY(peek(cyp, &tok));
        /* The text of the item runs until the next token; the binder strips the space before it. */
        struct lang_ast span = {.kind = CY_AST_ITEM, .offset = frame->mark, .len = tok->offset - frame->mark};
        CN_TRY(lang_ast_new(cyp->p, CY_AST_ITEM, 0, nullptr, &item));
        CN_TRY(ast_write(cyp, item, &span));
        CN_TRY(add(cyp, item, got));
        CN_TRY(accept(cyp, CY_KW_AS, &taken));
        if (taken) CN_TRY(take_name(cyp, LANG_AST_VARIABLE, true, "expected a variable after AS", &alias));
        CN_TRY(add(cyp, item, alias));
        CN_TRY(add(cyp, frame->cur, item));
        CN_TRY(accept(cyp, CY_P_COMMA, &taken));
        return taken ? want_item(cyp, verdict) : projection_tail(cyp, verdict);
    }
    case Q_ORDER_DONE: {
        plan_ref sort = 0;
        CN_TRY(lang_ast_new(cyp->p, CY_AST_SORT_ITEM, 0, nullptr, &sort));
        CN_TRY(add(cyp, sort, got));
        CN_TRY(look_kind(cyp, &next));
        if (next == CY_KW_ASC || next == CY_KW_ASCENDING || next == CY_KW_DESC || next == CY_KW_DESCENDING) {
            CN_TRY(lang_parser_advance(cyp->p));
            if (next == CY_KW_DESC || next == CY_KW_DESCENDING)
                CN_TRY(set_kind(cyp, sort, CY_AST_SORT_ITEM, CY_KW_DESC));
        }
        CN_TRY(add(cyp, frame->cur, sort));
        CN_TRY(accept(cyp, CY_P_COMMA, &taken));
        if (taken) {
            *verdict = V_EXPR;
            return CN_OK;
        }
        return projection_tail(cyp, verdict);
    }
    default: /* Q_PART_DONE */ CN_TRY(clause_part(cyp, frame->pad, got)); return projection_tail(cyp, verdict);
    }
}

/* CALL procedure: its arguments, followed by YIELD and WHERE. */
static cn_status procedure_step(struct cy *cyp, plan_ref got, uint8_t *verdict)
{
    struct cy_frame *frame = &cyp->st->top;
    bool taken = false;
    if (frame->state == Q_PROC_ARG_DONE) {
        CN_TRY(add(cyp, frame->cur, got));
        CN_TRY(accept(cyp, CY_P_COMMA, &taken));
        if (taken) {
            *verdict = V_EXPR;
            return CN_OK;
        }
        CN_TRY(expect(cyp, CY_P_RPAREN, "expected ')' after the procedure arguments"));
    }
    frame->state = Q_NEXT;
    CN_TRY(accept(cyp, CY_KW_YIELD, &taken));
    if (!taken) return CN_OK;
    CN_TRY(yield_items(cyp));
    CN_TRY(accept(cyp, CY_KW_WHERE, &taken));
    frame->state = taken ? Q_WHERE_DONE : Q_NEXT;
    *verdict = taken ? V_EXPR : V_AGAIN;
    return CN_OK;
}

/* UNWIND list AS x, and LOAD CSV ... FROM url AS x [FIELDTERMINATOR string]. */
static cn_status alias_step(struct cy *cyp, plan_ref got)
{
    struct cy_frame *frame = &cyp->st->top;
    plan_ref alias = 0, separator = 0;
    uint16_t next = 0;
    bool taken = false;
    CN_TRY(add(cyp, frame->cur, got));
    CN_TRY(expect(cyp, CY_KW_AS, "expected AS"));
    CN_TRY(take_name(cyp, LANG_AST_VARIABLE, true, "expected a variable after AS", &alias));
    CN_TRY(add(cyp, frame->cur, alias));
    bool load = frame->state == Q_LOAD_URL;
    frame->state = Q_NEXT;
    if (!load) return CN_OK;
    CN_TRY(accept(cyp, CY_KW_FIELDTERMINATOR, &taken));
    if (taken) {
        CN_TRY(look_kind(cyp, &next));
        if (next != LANG_TOK_STRING) return lang_parser_error(cyp->p, "expected a string after FIELDTERMINATOR");
        CN_TRY(take_node(cyp, LANG_AST_LITERAL, 0, &separator));
    }
    return add(cyp, frame->cur, separator);
}

/* An item of COPY: its names as a list, then FROM and the source expression. first is its first name when the parser
 * has already taken it, else 0. */
static cn_status copy_item(struct cy *cyp, plan_ref first, uint8_t *verdict)
{
    struct cy_frame *frame = &cyp->st->top;
    plan_ref item = 0, names = 0, name = first;
    bool taken = false;
    CN_TRY(new_node(cyp, CY_AST_COPY_ITEM, 0, &item));
    CN_TRY(add(cyp, frame->cur, item));
    CN_TRY(new_node(cyp, LANG_AST_LIST, 0, &names));
    CN_TRY(add(cyp, item, names));
    do {
        if (name == 0) CN_TRY(take_name(cyp, LANG_AST_NAME, false, "expected a name in COPY", &name));
        CN_TRY(add(cyp, names, name));
        name = 0;
        CN_TRY(accept(cyp, CY_P_COLON, &taken));
    } while (taken);
    CN_TRY(expect(cyp, CY_KW_FROM, "expected FROM after the names in COPY"));
    frame->state = Q_COPY_SOURCE;
    *verdict = V_EXPR;
    return CN_OK;
}

/* The source of the last item. Its map follows when there is a brace; otherwise the item's third child is 0. */
static cn_status copy_source(struct cy *cyp, plan_ref got, uint8_t *verdict)
{
    struct cy_frame *frame = &cyp->st->top;
    plan_ref item = 0;
    uint16_t next = 0;
    CN_TRY(last_child(cyp, frame->cur, &item));
    CN_TRY(add(cyp, item, got));
    CN_TRY(look_kind(cyp, &next));
    if (next == CY_P_LBRACE) {
        frame->state = Q_COPY_MAP;
        *verdict = V_EXPR;
        return CN_OK;
    }
    CN_TRY(add(cyp, item, 0));
    frame->state = Q_COPY_ITEM_END;
    return CN_OK;
}

/* After an item: another item after ',', OPTIONS, or the next clause. */
static cn_status copy_next(struct cy *cyp, uint8_t *verdict)
{
    struct cy_frame *frame = &cyp->st->top;
    bool taken = false;
    CN_TRY(accept(cyp, CY_P_COMMA, &taken));
    if (taken) {
        frame->state = Q_COPY_ITEM;
        return CN_OK;
    }
    CN_TRY(accept(cyp, CY_KW_OPTIONS, &taken));
    frame->state = taken ? Q_COPY_OPTIONS : Q_NEXT;
    *verdict = taken ? V_EXPR : V_AGAIN;
    return CN_OK;
}

/* COPY GRAPH [name] TO target [map]: the graph's name or 0, then the target, then the map or 0. When FROM or a colon
 * follows it, GRAPH is the label of an item instead. */
static cn_status copy_graph(struct cy *cyp, plan_ref word, uint8_t *verdict)
{
    struct cy_frame *frame = &cyp->st->top;
    const struct lang_token *tok = nullptr;
    uint16_t next = 0;
    plan_ref name = 0;
    CN_TRY(look_kind(cyp, &next));
    if (next == CY_KW_FROM || next == CY_P_COLON) return copy_item(cyp, word, verdict);
    CN_TRY(set_flags(cyp, frame->cur, CY_FLAG_COPY_GRAPH));
    CN_TRY(peek(cyp, &tok));
    if (!is_word(cyp, tok, "TO")) CN_TRY(take_name(cyp, LANG_AST_NAME, false, "expected a graph name or TO", &name));
    CN_TRY(add(cyp, frame->cur, name));
    CN_TRY(peek(cyp, &tok));
    if (!is_word(cyp, tok, "TO")) return lang_parser_error(cyp->p, "expected TO after COPY GRAPH");
    CN_TRY(lang_parser_advance(cyp->p));
    frame->state = Q_COPY_TARGET;
    *verdict = V_EXPR;
    return CN_OK;
}

/* COPY (query) TO target [map]: TO and the target expression follow the query. The third child is the map, or 0. */
static cn_status copy_to(struct cy *cyp, plan_ref got, uint8_t *verdict)
{
    struct cy_frame *frame = &cyp->st->top;
    const struct lang_token *tok = nullptr;
    CN_TRY(add(cyp, frame->cur, got));
    CN_TRY(peek(cyp, &tok));
    if (!is_word(cyp, tok, "TO")) return lang_parser_error(cyp->p, "expected TO after the query in COPY");
    CN_TRY(lang_parser_advance(cyp->p));
    frame->state = Q_COPY_TARGET;
    *verdict = V_EXPR;
    return CN_OK;
}

static cn_status query_step(struct cy *cyp, uint8_t *verdict)
{
    struct cy_frame *frame = &cyp->st->top;
    plan_ref got = cyp->st->delivered;
    bool taken = false;
    *verdict = V_AGAIN;
    switch (frame->state) {
    case Q_START:
    case Q_NEXT: return query_clause(cyp, verdict);
    case Q_MATCH_WHERE:
        CN_TRY(add(cyp, frame->cur, got));
        CN_TRY(accept(cyp, CY_KW_WHERE, &taken));
        frame->state = taken ? Q_WHERE_DONE : Q_NEXT;
        *verdict = taken ? V_EXPR : V_AGAIN;
        return CN_OK;
    case Q_WHERE_DONE: frame->state = Q_NEXT; return clause_part(cyp, CY_KW_WHERE, got);
    case Q_PATTERN_DONE:
    case Q_SUBQUERY_DONE: return subquery_done(cyp, got);
    case Q_MERGE_ACTIONS: return merge_actions(cyp, got, verdict);
    case Q_PROJ_ITEM:
    case Q_PROJ_ITEM_DONE:
    case Q_ORDER_DONE:
    case Q_PART_DONE: return projection_step(cyp, got, verdict);
    case Q_UNWIND_DONE:
    case Q_LOAD_URL: return alias_step(cyp, got);
    case Q_COPY_ITEM: return copy_item(cyp, 0, verdict);
    case Q_COPY_SOURCE: return copy_source(cyp, got, verdict);
    case Q_COPY_MAP: {
        plan_ref item = 0;
        CN_TRY(last_child(cyp, frame->cur, &item));
        CN_TRY(add(cyp, item, got));
        frame->state = Q_COPY_ITEM_END;
        return CN_OK;
    }
    case Q_COPY_ITEM_END: return copy_next(cyp, verdict);
    case Q_COPY_OPTIONS: frame->state = Q_NEXT; return clause_part(cyp, CY_KW_OPTIONS, got);
    case Q_COPY_QUERY: return copy_to(cyp, got, verdict);
    case Q_COPY_TARGET: {
        uint16_t next = 0;
        CN_TRY(add(cyp, frame->cur, got));
        CN_TRY(look_kind(cyp, &next));
        if (next == CY_P_LBRACE) {
            frame->state = Q_COPY_TO_MAP;
            *verdict = V_EXPR;
            return CN_OK;
        }
        frame->state = Q_NEXT;
        return add(cyp, frame->cur, 0);
    }
    case Q_COPY_TO_MAP:
    case Q_SCHEMA_OPTIONS: frame->state = Q_NEXT; return add(cyp, frame->cur, got);
    case Q_SET_DONE: return set_item(cyp, got, verdict);
    case Q_SET_VALUE_DONE: {
        plan_ref item = 0;
        CN_TRY(last_child(cyp, frame->cur, &item));
        CN_TRY(add(cyp, item, got));
        return set_next(cyp, verdict);
    }
    case Q_LIST_DONE:
        CN_TRY(add(cyp, frame->cur, got));
        CN_TRY(accept(cyp, CY_P_COMMA, &taken));
        *verdict = taken ? V_EXPR : V_AGAIN;
        if (!taken) frame->state = Q_NEXT;
        return CN_OK;
    case Q_PROC_ARG_DONE:
    case Q_PROC_TAIL: return procedure_step(cyp, got, verdict);
    case Q_FOREACH_LIST:
        CN_TRY(add(cyp, frame->cur, got));
        CN_TRY(expect(cyp, CY_P_BAR, "expected '|' in FOREACH"));
        frame->state = Q_SUBQUERY_DONE;
        return push_query(cyp, 0, CY_P_RPAREN);
    case Q_GQL_FOR: {
        uint16_t next = 0;
        CN_TRY(add(cyp, frame->cur, got));
        CN_TRY(add(cyp, frame->cur, frame->mark));
        frame->state = Q_NEXT;
        CN_TRY(look_kind(cyp, &next));
        return next == CY_KW_WITH
                   ? refuse(cyp, "FOR ... WITH ORDINALITY (GQ11) and WITH OFFSET (GQ24) are not supported")
                   : CN_OK;
    }
    case Q_GQL_FILTER: frame->state = Q_NEXT; return clause_part(cyp, CY_KW_WHERE, got);
    case Q_GQL_LET: return let_value(cyp, got, verdict);
    default: return lang_parser_error(cyp->p, "internal parser state");
    }
}

/* Patterns */

enum : uint8_t { P_START = 0, P_PATH_DONE };
enum : uint8_t { H_ELEMENT = 0, H_AFTER_NODE, H_AFTER_REL, H_GROUP_DONE, H_WHERE_DONE };
enum : uint8_t { E_START = 0, E_PROPS_DONE, E_WHERE_DONE };

/* A selector clause: its op is ANY, ALL or SHORTEST, its flags are CY_SEL_*, and its child is the count or 0. */
static cn_status selector_node(struct cy *cyp, uint16_t keyword, uint32_t flags, plan_ref count, plan_ref *out)
{
    CN_TRY(lang_ast_new(cyp->p, CY_AST_CLAUSE, keyword, nullptr, out));
    CN_TRY(set_flags(cyp, *out, flags));
    return add(cyp, *out, count);
}

/* ANY [SHORTEST] [k], ALL [SHORTEST] or SHORTEST k [GROUP(S)], each with an optional PATH or PATHS. Adds 0 when there
 * is none. */
static cn_status path_selector(struct cy *cyp, plan_ref path)
{
    const struct lang_token *tok = nullptr;
    CN_TRY(peek(cyp, &tok));
    uint16_t keyword = tok->kind;
    if (keyword != CY_KW_ANY && keyword != CY_KW_ALL && keyword != CY_KW_SHORTEST) return add(cyp, path, 0);
    plan_ref sel = 0, count = 0;
    uint32_t flags = 0;
    bool shortest = keyword == CY_KW_SHORTEST, word = false;
    CN_TRY(lang_parser_advance(cyp->p));
    if (!shortest) CN_TRY(accept(cyp, CY_KW_SHORTEST, &shortest));
    CN_TRY(peek(cyp, &tok));
    if (tok->kind == LANG_TOK_INTEGER && keyword != CY_KW_ALL) CN_TRY(take_node(cyp, LANG_AST_LITERAL, 0, &count));
    if (keyword == CY_KW_SHORTEST && count == 0) return lang_parser_error(cyp->p, "expected a count after SHORTEST");
    CN_TRY(peek(cyp, &tok));
    if (keyword == CY_KW_SHORTEST && (is_word(cyp, tok, "GROUP") || is_word(cyp, tok, "GROUPS"))) {
        CN_TRY(lang_parser_advance(cyp->p));
        flags |= CY_SEL_GROUP;
    }
    CN_TRY(accept(cyp, CY_KW_PATH, &word));
    if (!word) CN_TRY(accept(cyp, CY_KW_PATHS, &word));
    CN_TRY(selector_node(cyp, keyword, flags | (shortest ? CY_SEL_SHORTEST : 0), count, &sel));
    return add(cyp, path, sel);
}

/* GQL's path prefix: a selector, a path mode or both, then PATH or PATHS. SHORTEST [k] ... GROUP(S) may also have GROUP
 * after those words. Adds 0 when there is no prefix. The mode is stored on the selector node, under ALL when no
 * selector is written. */
static cn_status gql_path_prefix(struct cy *cyp, plan_ref path)
{
    const struct lang_token *tok = nullptr;
    plan_ref sel = 0, count = 0;
    uint32_t flags = 0;
    bool shortest = false, word = false;
    CN_TRY(peek(cyp, &tok));
    const uint16_t keyword = tok->kind == CY_KW_ANY || tok->kind == CY_KW_SHORTEST ? tok->kind : CY_KW_ALL;
    const bool selector = tok->kind == CY_KW_ANY || tok->kind == CY_KW_ALL || tok->kind == CY_KW_SHORTEST;
    if (selector) {
        shortest = keyword == CY_KW_SHORTEST;
        CN_TRY(lang_parser_advance(cyp->p));
        if (!shortest) CN_TRY(accept(cyp, CY_KW_SHORTEST, &shortest));
        CN_TRY(peek(cyp, &tok));
        // A count may follow ANY and SHORTEST, but never ALL or ANY SHORTEST.
        if (tok->kind == LANG_TOK_INTEGER && (keyword == CY_KW_SHORTEST || (keyword == CY_KW_ANY && !shortest)))
            CN_TRY(take_node(cyp, LANG_AST_LITERAL, 0, &count));
    }
    CN_TRY(peek(cyp, &tok));
    const uint8_t mode = path_mode_word(cyp, tok);
    if (!selector && mode == 0) return add(cyp, path, 0);
    if (mode != 0) CN_TRY(lang_parser_advance(cyp->p));
    CN_TRY(accept(cyp, CY_KW_PATH, &word));
    if (!word) CN_TRY(accept(cyp, CY_KW_PATHS, &word));
    CN_TRY(peek(cyp, &tok));
    if (keyword == CY_KW_SHORTEST && (is_word(cyp, tok, "GROUP") || is_word(cyp, tok, "GROUPS"))) {
        CN_TRY(lang_parser_advance(cyp->p));
        flags |= CY_SEL_GROUP;
    }
    if (keyword == CY_KW_SHORTEST && count == 0 && !(flags & CY_SEL_GROUP))
        return lang_parser_error(cyp->p, "expected a count after SHORTEST");
    flags |= (uint32_t)mode << CY_SEL_MODE_SHIFT;
    CN_TRY(selector_node(cyp, keyword, flags | (shortest ? CY_SEL_SHORTEST : 0), count, &sel));
    return add(cyp, path, sel);
}

static bool is_shortest_function(struct cy *cyp, const struct lang_token *tok)
{
    return is_word(cyp, tok, "shortestPath") || is_word(cyp, tok, "allShortestPaths");
}

/* shortestPath( or allShortestPaths( at the lookahead: consumes both tokens and adds the selector to path. */
static cn_status shortest_function(struct cy *cyp, plan_ref path)
{
    const struct lang_token *tok = nullptr;
    plan_ref sel = 0;
    CN_TRY(peek(cyp, &tok));
    uint16_t keyword = is_word(cyp, tok, "shortestPath") ? CY_KW_ANY : CY_KW_ALL;
    CN_TRY(lang_parser_advance(cyp->p));
    CN_TRY(expect(cyp, CY_P_LPAREN, "expected '(' after the shortest path function"));
    CN_TRY(selector_node(cyp, keyword, CY_SEL_SHORTEST | CY_SEL_FUNCTION, 0, &sel));
    return add(cyp, path, sel);
}

static cn_status pattern_step(struct cy *cyp, uint8_t *verdict)
{
    struct cy_frame *frame = &cyp->st->top;
    bool taken = false;
    *verdict = V_AGAIN;
    if (frame->state == P_PATH_DONE) {
        CN_TRY(add(cyp, frame->node, cyp->st->delivered));
        if (!(frame->flags & FF_SINGLE)) CN_TRY(accept(cyp, CY_P_COMMA, &taken));
        if (!taken) {
            *verdict = V_DONE;
            return CN_OK;
        }
    }
    frame->state = P_PATH_DONE;
    plan_ref path = 0, var = 0;
    const struct lang_token *tok = nullptr;
    CN_TRY(new_node(cyp, CY_AST_PATH, 0, &path));
    CN_TRY(peek(cyp, &tok));
    if (!is_shortest_function(cyp, tok) && is_symbol(tok) && tok->kind != CY_KW_ANY && tok->kind != CY_KW_SHORTEST &&
        !(cyp->st->gql && path_mode_word(cyp, tok) != 0)) {
        CN_TRY(take_node(cyp, LANG_AST_VARIABLE, 0, &var));
        CN_TRY(expect(cyp, CY_P_EQ, "expected '=' after the path variable"));
    }
    CN_TRY(add(cyp, path, var));
    CN_TRY(peek(cyp, &tok));
    if (is_shortest_function(cyp, tok)) {
        CN_TRY(shortest_function(cyp, path));
        return push(cyp, F_PATH, FF_GROUP, path);
    }
    CN_TRY(cyp->st->gql ? gql_path_prefix(cyp, path) : path_selector(cyp, path));
    return push(cyp, F_PATH, 0, path);
}

static cn_status push_elem(struct cy *cyp, uint16_t kind, const struct lang_token *start, uint16_t flags)
{
    plan_ref elem = 0;
    CN_TRY(lang_ast_new(cyp->p, kind, 0, start, &elem));
    return push(cyp, F_ELEM, flags, elem);
}

/* Ends a path at a token that continues no element. A group closes with ')'. */
static cn_status path_end(struct cy *cyp, uint8_t *verdict)
{
    if (cyp->st->top.flags & FF_GROUP) CN_TRY(expect(cyp, CY_P_RPAREN, "expected ')' to close the path"));
    *verdict = V_DONE;
    return CN_OK;
}

/* After a node or a group: a relationship, the WHERE of a group, or the end of the path. */
static cn_status path_continue(struct cy *cyp, bool after_group, uint8_t *verdict)
{
    struct cy_frame *frame = &cyp->st->top;
    const struct lang_token *tok = nullptr;
    bool taken = false;
    CN_TRY(peek(cyp, &tok));
    if (cyp->st->gql && tok->kind == CY_P_TILDE)
        return refuse(cyp, "undirected edge patterns (GH02) are not supported");
    if (tok->kind == CY_P_LT || tok->kind == CY_P_MINUS) {
        struct lang_token start = *tok;
        bool left = tok->kind == CY_P_LT;
        CN_TRY(lang_parser_advance(cyp->p));
        CN_TRY(peek(cyp, &tok));
        if (left && cyp->st->gql && tok->kind == CY_P_TILDE)
            return refuse(cyp, "undirected edge patterns (GH02) are not supported");
        if (left) CN_TRY(expect(cyp, CY_P_MINUS, "expected '-' after '<'"));
        CN_TRY(accept(cyp, CY_P_LBRACKET, &taken));
        // GQL writes an edge without brackets as a single dash: '-', '->', '<-' or '<->'.
        frame->pad = (uint16_t)((left ? CY_DIR_LEFT : 0) | (cyp->st->gql && !taken ? PAD_ABBREVIATED : 0));
        frame->state = H_AFTER_REL;
        if (taken) return push_elem(cyp, CY_AST_REL, &start, FF_REL);
        CN_TRY(lang_ast_new(cyp->p, CY_AST_REL, 0, &start, &cyp->st->delivered));
        return add_zeros(cyp, cyp->st->delivered, 5);
    }
    if (tok->kind == CY_P_LPAREN) { // juxtaposed with a parenthesized path: no relationship between, the same node
        plan_ref none = 0;
        CN_TRY(lang_ast_new(cyp->p, CY_AST_REL, CY_DIR_NONE, tok, &none));
        CN_TRY(add_zeros(cyp, none, 5));
        frame->pad = after_group ? 0 : CY_DIR_NONE;
        frame->state = H_ELEMENT;
        return add(cyp, frame->node, none);
    }
    if (frame->flags & FF_GROUP) CN_TRY(accept(cyp, CY_KW_WHERE, &taken));
    if (!taken) return path_end(cyp, verdict);
    frame->state = H_WHERE_DONE;
    *verdict = V_EXPR;
    return CN_OK;
}

/* At '(': a node, or a parenthesized path, which is a group with an optional quantifier in the place of a node. */
static cn_status path_element(struct cy *cyp)
{
    struct cy_frame *frame = &cyp->st->top;
    const struct lang_token *tok = nullptr;
    plan_ref group = 0, path = 0;
    CN_TRY(peek(cyp, &tok));
    if (tok->kind != CY_P_LPAREN) return lang_parser_error(cyp->p, "expected '(' to start a node pattern");
    struct lang_token open = *tok;
    bool after_node = frame->pad == CY_DIR_NONE;
    frame->pad = 0;
    CN_TRY(lang_parser_advance(cyp->p));
    CN_TRY(peek(cyp, &tok));
    if (tok->kind != CY_P_LPAREN && after_node)
        return lang_parser_error(cyp->p, "expected '-' or '<' between two node patterns");
    if (tok->kind != CY_P_LPAREN) {
        frame->state = H_AFTER_NODE;
        return push_elem(cyp, CY_AST_NODE, &open, 0);
    }
    CN_TRY(lang_ast_new(cyp->p, CY_AST_QUANTIFIED, 0, &open, &group));
    CN_TRY(lang_ast_new(cyp->p, CY_AST_PATH, 0, &open, &path));
    CN_TRY(add_zeros(cyp, path, 2));
    CN_TRY(add(cyp, group, path));
    CN_TRY(add(cyp, frame->node, group));
    frame->cur = group;
    frame->state = H_GROUP_DONE;
    return push(cyp, F_PATH, FF_GROUP, path);
}

static cn_status path_step(struct cy *cyp, uint8_t *verdict)
{
    struct cy_frame *frame = &cyp->st->top;
    plan_ref got = cyp->st->delivered, range = 0;
    *verdict = V_AGAIN;
    switch (frame->state) {
    case H_ELEMENT: return path_element(cyp);
    case H_AFTER_NODE: CN_TRY(add(cyp, frame->node, got)); return path_continue(cyp, false, verdict);
    case H_GROUP_DONE:
        CN_TRY(quantifier(cyp, &range));
        CN_TRY(add(cyp, frame->cur, range));
        return path_continue(cyp, true, verdict);
    case H_WHERE_DONE: {
        plan_ref part = 0;
        CN_TRY(lang_ast_new(cyp->p, CY_AST_CLAUSE, CY_KW_WHERE, nullptr, &part));
        CN_TRY(add(cyp, part, got));
        CN_TRY(add(cyp, frame->node, part));
        return path_end(cyp, verdict);
    }
    case H_AFTER_REL: {
        bool right = false;
        const bool abbreviated = frame->pad & PAD_ABBREVIATED;
        if (!abbreviated) CN_TRY(expect(cyp, CY_P_MINUS, "expected '-' to close the relationship pattern"));
        CN_TRY(accept(cyp, CY_P_GT, &right));
        const uint16_t direction = (uint16_t)((frame->pad & ~PAD_ABBREVIATED) | (right ? CY_DIR_RIGHT : 0));
        CN_TRY(set_kind(cyp, got, CY_AST_REL, direction));
        CN_TRY(quantifier(cyp, &range));
        if (range != 0) {
            plan_ref group = 0;
            CN_TRY(lang_ast_new(cyp->p, CY_AST_QUANTIFIED, 0, nullptr, &group));
            CN_TRY(add(cyp, group, got));
            CN_TRY(add(cyp, group, range));
            got = group;
        }
        frame->state = H_ELEMENT;
        return add(cyp, frame->node, got);
    }
    default: return lang_parser_error(cyp->p, "internal parser state");
    }
}

/* The interior of a node or relationship after '(' or '[': variable, labels or types, length, properties, WHERE. */
static cn_status elem_step(struct cy *cyp, uint8_t *verdict)
{
    struct cy_frame *frame = &cyp->st->top;
    bool rel = frame->flags & FF_REL;
    const struct lang_token *tok = nullptr;
    bool taken = false;
    *verdict = V_AGAIN;
    switch (frame->state) {
    case E_START: {
        plan_ref var = 0, labels = 0;
        CN_TRY(peek(cyp, &tok));
        if (is_symbol(tok)) CN_TRY(take_node(cyp, LANG_AST_VARIABLE, 0, &var));
        CN_TRY(accept(cyp, CY_P_COLON, &taken));
        if (!taken) CN_TRY(accept(cyp, CY_KW_IS, &taken));
        if (taken) CN_TRY(label_expr(cyp, false, &labels));
        CN_TRY(peek(cyp, &tok));
        frame->cur = 0;
        if (rel && tok->kind == CY_P_RANGE) return bad_length(cyp);
        if (rel && tok->kind == CY_P_STAR) CN_TRY(var_length(cyp, &frame->cur));
        CN_TRY(add(cyp, frame->node, var));
        CN_TRY(add(cyp, frame->node, labels));
        CN_TRY(peek(cyp, &tok));
        frame->state = E_PROPS_DONE;
        cyp->st->delivered = 0;
        if (tok->kind == CY_P_LBRACE || tok->kind == LANG_TOK_PARAMETER) *verdict = V_EXPR;
        return CN_OK;
    }
    case E_PROPS_DONE:
        if (cyp->st->delivered != 0) {
            // The properties are a map or a parameter, not an expression that starts with one ({a: 1}:A, $p.x).
            struct lang_ast props;
            CN_TRY(ast_read(cyp, cyp->st->delivered, &props));
            if (props.kind != LANG_AST_MAP && props.kind != LANG_AST_PARAMETER)
                return lang_parser_error(cyp->p, "the properties of a pattern are a map or a parameter");
        }
        CN_TRY(add(cyp, frame->node, cyp->st->delivered));
        CN_TRY(accept(cyp, CY_KW_WHERE, &taken));
        frame->state = E_WHERE_DONE;
        cyp->st->delivered = 0;
        *verdict = taken ? V_EXPR : V_AGAIN;
        return CN_OK;
    case E_WHERE_DONE:
        CN_TRY(add(cyp, frame->node, cyp->st->delivered));
        if (rel) CN_TRY(add(cyp, frame->node, frame->cur));
        CN_TRY(expect(cyp, rel ? CY_P_RBRACKET : CY_P_RPAREN, rel ? "expected ']'" : "expected ')'"));
        *verdict = V_DONE;
        return CN_OK;
    default: return lang_parser_error(cyp->p, "internal parser state");
    }
}

/* Expression frames */

/* The first item of [ ... ] decides: `x IN list` before WHERE, '|' or ']' makes a list comprehension, and `p = pattern`
 * before WHERE or '|' makes a pattern comprehension with a path variable. */
static cn_status list_first(struct cy *cyp, plan_ref item, bool *comprehension)
{
    struct cy_frame *frame = &cyp->st->top;
    struct lang_ast expr, lhs_ast, rhs_ast;
    plan_ref lhs = 0, rhs = 0;
    uint64_t count = 0;
    uint16_t next = 0;
    *comprehension = false;
    CN_TRY(ast_read(cyp, item, &expr));
    bool is_in = expr.kind == LANG_AST_BINARY && expr.op == CY_KW_IN;
    bool is_eq = expr.kind == LANG_AST_CHAIN && expr.op == CY_P_EQ;
    if (!is_in && !is_eq) return CN_OK;
    CN_TRY(plan_list_count(cyp->p->arena, expr.children, &count));
    if (is_eq && count != 3) return CN_OK;
    CN_TRY(plan_list_get(cyp->p->arena, expr.children, 0, &lhs));
    CN_TRY(plan_list_get(cyp->p->arena, expr.children, is_in ? 1 : 2, &rhs));
    CN_TRY(ast_read(cyp, lhs, &lhs_ast));
    CN_TRY(ast_read(cyp, rhs, &rhs_ast));
    CN_TRY(look_kind(cyp, &next));
    if (lhs_ast.kind != LANG_AST_VARIABLE ||
        (next != CY_KW_WHERE && next != CY_P_BAR && (is_eq || next != CY_P_RBRACKET)))
        return CN_OK;
    if (is_eq) {
        if (rhs_ast.kind != CY_AST_SUBQUERY || rhs_ast.op != 0) return CN_OK;
        CN_TRY(child_at(cyp, rhs, 0, &rhs));
        CN_TRY(set_kind(cyp, frame->node, CY_AST_PATTERN_COMPREHENSION, 0));
        frame->flags |= FF_PATTERN_COMPREHENSION;
    } else {
        CN_TRY(set_kind(cyp, frame->node, CY_AST_LIST_COMPREHENSION, 0));
    }
    CN_TRY(add(cyp, frame->node, lhs));
    CN_TRY(add(cyp, frame->node, rhs));
    *comprehension = true;
    return CN_OK;
}

/* The tail of a comprehension: [WHERE predicate] ['|' projection] ']', with 0 for each absent part. */
static cn_status comprehension_tail(struct cy *cyp, uint8_t *verdict)
{
    struct cy_frame *frame = &cyp->st->top;
    bool taken = false;
    if (frame->state == L_ITEM_DONE) {
        CN_TRY(accept(cyp, CY_KW_WHERE, &taken));
        frame->state = L_WHERE_DONE;
        if (taken) {
            *verdict = V_EXPR;
            return CN_OK;
        }
        CN_TRY(add(cyp, frame->node, 0));
    }
    if (frame->state == L_WHERE_DONE) {
        CN_TRY(accept(cyp, CY_P_BAR, &taken));
        frame->state = L_PROJ_DONE;
        if (taken) {
            *verdict = V_EXPR;
            return CN_OK;
        }
        if (frame->flags & FF_PATTERN_COMPREHENSION)
            return lang_parser_error(cyp->p, "expected '|' in the comprehension");
        CN_TRY(add(cyp, frame->node, 0));
    }
    CN_TRY(expect(cyp, CY_P_RBRACKET, "expected ']'"));
    *verdict = V_DONE;
    return CN_OK;
}

static cn_status list_step(struct cy *cyp, uint8_t *verdict)
{
    struct cy_frame *frame = &cyp->st->top;
    plan_ref got = cyp->st->delivered;
    bool taken = false;
    *verdict = V_AGAIN;
    switch (frame->state) {
    case L_FIRST: {
        bool comprehension = false;
        CN_TRY(list_first(cyp, got, &comprehension));
        frame->state = L_ITEM_DONE;
        if (comprehension) return comprehension_tail(cyp, verdict);
        CN_TRY(add(cyp, frame->node, got));
        break;
    }
    case L_ITEM_DONE: CN_TRY(add(cyp, frame->node, got)); break;
    case L_WHERE_DONE:
    case L_PROJ_DONE: CN_TRY(add(cyp, frame->node, got)); return comprehension_tail(cyp, verdict);
    case L_PATTERN_DONE:
        CN_TRY(add(cyp, frame->node, got));
        frame->state = L_ITEM_DONE;
        return comprehension_tail(cyp, verdict);
    default: return lang_parser_error(cyp->p, "internal parser state");
    }
    CN_TRY(accept(cyp, CY_P_COMMA, &taken));
    if (taken) {
        *verdict = V_EXPR;
        return CN_OK;
    }
    CN_TRY(expect(cyp, CY_P_RBRACKET, "expected ',' or ']' in the list"));
    *verdict = V_DONE;
    return CN_OK;
}

/* Where a map key is expected, a malformed number is just an unexpected token, and the TCK names it so. */
static cn_status map_key_error(struct cy *cyp, cn_status status)
{
    struct base_error *error = cyp->p->scanner->ctx->error;
    if (status == CN_ERR_SYNTAX && error != nullptr && error->detail == LANG_DETAIL_INVALID_NUMBER_LITERAL)
        (void)snprintf(error->language_code, sizeof error->language_code, "SyntaxError.UnexpectedSyntax");
    return status;
}

/* { key: value, ... }: the keys are read here and the values arrive as expressions. */
static cn_status map_step(struct cy *cyp, uint8_t *verdict)
{
    struct cy_frame *frame = &cyp->st->top;
    plan_ref key = 0;
    bool taken = false;
    if (frame->state == 1) {
        CN_TRY(add(cyp, frame->node, cyp->st->delivered));
        CN_TRY(accept(cyp, CY_P_COMMA, &taken));
        if (!taken) {
            CN_TRY(expect(cyp, CY_P_RBRACE, "expected ',' or '}' in the map"));
            *verdict = V_DONE;
            return CN_OK;
        }
    }
    CN_TRY(map_key_error(cyp, take_name(cyp, LANG_AST_NAME, false, "expected a map key", &key)));
    CN_TRY(add(cyp, frame->node, key));
    CN_TRY(expect(cyp, CY_P_COLON, "expected ':' after the map key"));
    frame->state = 1;
    *verdict = V_EXPR;
    return CN_OK;
}

/* CASE [subject] (WHEN value[, value] THEN result)+ [ELSE result] END; each WHEN is a clause node of its values,
 * followed by its result. */
enum : uint8_t { C_START = 0, C_SUBJECT, C_WHEN, C_THEN, C_ELSE };
static cn_status case_step(struct cy *cyp, uint8_t *verdict)
{
    struct cy_frame *frame = &cyp->st->top;
    plan_ref got = cyp->st->delivered;
    bool taken = false;
    uint16_t next = 0;
    *verdict = V_EXPR;
    switch (frame->state) {
    case C_START:
        CN_TRY(look_kind(cyp, &next));
        if (next != CY_KW_WHEN) {
            frame->state = C_SUBJECT;
            return CN_OK;
        }
        CN_TRY(add(cyp, frame->node, 0));
        break;
    case C_SUBJECT:
    case C_THEN: CN_TRY(add(cyp, frame->node, got)); break;
    case C_WHEN:
        CN_TRY(add(cyp, frame->cur, got));
        CN_TRY(accept(cyp, CY_P_COMMA, &taken));
        if (taken) return CN_OK;
        CN_TRY(expect(cyp, CY_KW_THEN, "expected THEN"));
        frame->state = C_THEN;
        return CN_OK;
    case C_ELSE:
        CN_TRY(add(cyp, frame->node, got));
        CN_TRY(expect(cyp, CY_KW_END, "expected END"));
        *verdict = V_DONE;
        return CN_OK;
    default: return lang_parser_error(cyp->p, "internal parser state");
    }
    bool first = frame->state != C_THEN;
    CN_TRY(look_kind(cyp, &next));
    if (next == CY_KW_WHEN) {
        CN_TRY(take_node(cyp, CY_AST_CLAUSE, CY_KW_WHEN, &frame->cur));
        CN_TRY(add(cyp, frame->node, frame->cur));
        frame->state = C_WHEN;
        return CN_OK;
    }
    if (first) return lang_parser_error(cyp->p, "expected WHEN");
    CN_TRY(accept(cyp, CY_KW_ELSE, &taken));
    if (taken) {
        frame->state = C_ELSE;
        return CN_OK;
    }
    CN_TRY(add(cyp, frame->node, 0));
    CN_TRY(expect(cyp, CY_KW_END, "expected WHEN, ELSE or END"));
    *verdict = V_DONE;
    return CN_OK;
}

/* The op of the call: the function that this form of trim or normalize stands for. */
static cn_status call_op(struct cy *cyp, uint16_t op)
{
    struct lang_ast call;
    CN_TRY(ast_read(cyp, cyp->st->top.node, &call));
    call.op = op;
    return ast_write(cyp, cyp->st->top.node, &call);
}

/* trim([BOTH | LEADING | TRAILING] [chars] FROM s): the op of the call is the side. mark holds chars until s arrives,
 * because s goes first in the arguments. States 2 to 4 are after the side, after FROM and after chars. */
static cn_status trim_step(struct cy *cyp, uint8_t *verdict, bool *handled)
{
    struct cy_frame *frame = &cyp->st->top;
    const struct lang_token *tok = nullptr;
    bool taken = false;
    *verdict = V_EXPR;
    *handled = true;
    switch (frame->state) {
    case 0:
        CN_TRY(peek(cyp, &tok));
        const uint16_t side = is_word(cyp, tok, "BOTH")       ? CY_CALL_BTRIM
                              : is_word(cyp, tok, "LEADING")  ? CY_CALL_LTRIM
                              : is_word(cyp, tok, "TRAILING") ? CY_CALL_RTRIM
                                                              : 0;
        *handled = side != 0;
        if (side == 0) return CN_OK;
        CN_TRY(lang_parser_advance(cyp->p));
        CN_TRY(call_op(cyp, side));
        CN_TRY(accept(cyp, CY_KW_FROM, &taken));
        frame->state = taken ? 3 : 4;
        return CN_OK;
    case 1:
        CN_TRY(accept(cyp, CY_KW_FROM, &taken));
        *handled = taken;
        if (!taken) return CN_OK;
        CN_TRY(call_op(cyp, CY_CALL_BTRIM));
        frame->mark = cyp->st->delivered;
        frame->state = 3;
        return CN_OK;
    case 4:
        frame->mark = cyp->st->delivered;
        CN_TRY(expect(cyp, CY_KW_FROM, "expected FROM in trim"));
        frame->state = 3;
        return CN_OK;
    default:
        CN_TRY(add(cyp, frame->node, cyp->st->delivered));
        if (frame->mark != 0) CN_TRY(add(cyp, frame->node, frame->mark));
        CN_TRY(expect(cyp, CY_P_RPAREN, "expected ')' to close trim"));
        *verdict = V_DONE;
        return CN_OK;
    }
}

/* normalize(s, NFC | NFD | NFKC | NFKD): the form is a word, not an expression, and it sets the op of the call. */
static cn_status normal_form(struct cy *cyp)
{
    static const char *const forms[] = {"NFC", "NFD", "NFKC", "NFKD"};
    const struct lang_token *tok = nullptr;
    CN_TRY(peek(cyp, &tok));
    for (uint16_t i = 0; i < 4; i++) {
        if (!is_word(cyp, tok, forms[i])) continue;
        CN_TRY(lang_parser_advance(cyp->p));
        CN_TRY(call_op(cyp, (uint16_t)(CY_CALL_NFC + i)));
        return expect(cyp, CY_P_RPAREN, "expected ')' after the normal form");
    }
    return lang_parser_error(cyp->p, "expected NFC, NFD, NFKC or NFKD");
}

/* Function arguments after '(': [DISTINCT] expressions separated by ',', or '*' for count(*). */
static cn_status call_step(struct cy *cyp, uint8_t *verdict)
{
    struct cy_frame *frame = &cyp->st->top;
    bool taken = false;
    uint16_t next = 0;
    *verdict = V_EXPR;
    if (frame->flags & FF_TRIM) {
        bool handled = false;
        CN_TRY(trim_step(cyp, verdict, &handled));
        if (handled) return CN_OK;
    }
    if (frame->state == 1 && (frame->flags & FF_NORMALIZE)) {
        CN_TRY(add(cyp, frame->node, cyp->st->delivered));
        CN_TRY(accept(cyp, CY_P_COMMA, &taken));
        if (taken)
            CN_TRY(normal_form(cyp));
        else
            CN_TRY(expect(cyp, CY_P_RPAREN, "expected ',' or ')' after the argument"));
        *verdict = V_DONE;
        return CN_OK;
    }
    if (frame->state == 1) {
        CN_TRY(add(cyp, frame->node, cyp->st->delivered));
        CN_TRY(accept(cyp, CY_P_COMMA, &taken));
        if (taken) return CN_OK;
    } else {
        frame->state = 1;
        CN_TRY(accept(cyp, CY_KW_DISTINCT, &taken));
        if (taken)
            CN_TRY(set_flags(cyp, frame->node, CY_FLAG_DISTINCT));
        else
            CN_TRY(skip_all(cyp));
        CN_TRY(look_kind(cyp, &next));
        if (next == CY_P_STAR && !taken) {
            plan_ref star = 0;
            CN_TRY(take_node(cyp, CY_AST_COUNT_STAR, 0, &star));
            CN_TRY(add(cyp, frame->node, star));
        } else if (next != CY_P_RPAREN) {
            return CN_OK;
        }
    }
    CN_TRY(expect(cyp, CY_P_RPAREN, "expected ',' or ')' after the argument"));
    *verdict = V_DONE;
    return CN_OK;
}

/* list[i], list[a..b], list[..b], list[a..]; the absent bounds of a slice are 0. */
enum : uint8_t { I_START = 0, I_INDEX, I_TO_DONE };
static cn_status index_step(struct cy *cyp, uint8_t *verdict)
{
    struct cy_frame *frame = &cyp->st->top;
    bool dots = false;
    uint16_t next = 0;
    *verdict = V_EXPR;
    switch (frame->state) {
    case I_START:
        CN_TRY(accept(cyp, CY_P_RANGE, &dots));
        if (!dots) {
            frame->state = I_INDEX;
            return CN_OK;
        }
        CN_TRY(add(cyp, frame->node, 0));
        break;
    case I_INDEX:
        CN_TRY(add(cyp, frame->node, cyp->st->delivered));
        CN_TRY(accept(cyp, CY_P_RANGE, &dots));
        if (dots) break;
        CN_TRY(expect(cyp, CY_P_RBRACKET, "expected ']'"));
        *verdict = V_DONE;
        return CN_OK;
    default:
        CN_TRY(add(cyp, frame->node, cyp->st->delivered));
        CN_TRY(expect(cyp, CY_P_RBRACKET, "expected ']'"));
        *verdict = V_DONE;
        return CN_OK;
    }
    CN_TRY(set_kind(cyp, frame->node, LANG_AST_SLICE, 0));
    frame->state = I_TO_DONE;
    CN_TRY(look_kind(cyp, &next));
    if (next != CY_P_RBRACKET) return CN_OK;
    cyp->st->delivered = 0;
    *verdict = V_AGAIN;
    return CN_OK;
}

/* One selector of a map projection: .key, .*, a variable, or key: whose value comes next (*verdict is V_EXPR). */
static cn_status mapproj_selector(struct cy *cyp, uint8_t *verdict)
{
    struct cy_frame *frame = &cyp->st->top;
    const struct lang_token *tok = nullptr;
    plan_ref sel = 0, key = 0;
    bool taken = false;
    CN_TRY(peek(cyp, &tok));
    if (tok->kind == CY_P_DOT) {
        CN_TRY(take_node(cyp, CY_AST_MAP_SELECTOR, CY_P_DOT, &sel));
        CN_TRY(accept(cyp, CY_P_STAR, &taken));
        if (taken)
            CN_TRY(set_kind(cyp, sel, CY_AST_MAP_SELECTOR, CY_P_STAR));
        else
            CN_TRY(take_name(cyp, LANG_AST_NAME, false, "expected a property key", &key));
        CN_TRY(add(cyp, sel, key));
        return add(cyp, frame->node, sel);
    }
    CN_TRY(take_name(cyp, LANG_AST_NAME, false, "expected a map projection item", &key));
    CN_TRY(accept(cyp, CY_P_COLON, &taken));
    CN_TRY(lang_ast_new(cyp->p, CY_AST_MAP_SELECTOR, taken ? CY_P_COLON : 0, nullptr, &sel));
    CN_TRY(add(cyp, sel, key));
    CN_TRY(add(cyp, frame->node, sel));
    if (taken) {
        frame->cur = sel;
        frame->state = 1;
        *verdict = V_EXPR;
    }
    return CN_OK;
}

/* subject { selector, ... } */
static cn_status mapproj_step(struct cy *cyp, uint8_t *verdict)
{
    struct cy_frame *frame = &cyp->st->top;
    bool more = true;
    uint16_t next = 0;
    *verdict = V_AGAIN;
    if (frame->state == 1) {
        CN_TRY(add(cyp, frame->cur, cyp->st->delivered));
        CN_TRY(accept(cyp, CY_P_COMMA, &more));
    } else {
        CN_TRY(look_kind(cyp, &next));
        more = next != CY_P_RBRACE;
    }
    frame->state = 2;
    while (more && *verdict == V_AGAIN) {
        CN_TRY(mapproj_selector(cyp, verdict));
        if (*verdict == V_AGAIN) CN_TRY(accept(cyp, CY_P_COMMA, &more));
    }
    if (*verdict == V_EXPR) return CN_OK;
    CN_TRY(expect(cyp, CY_P_RBRACE, "expected '}' to close the map projection"));
    *verdict = V_DONE;
    return CN_OK;
}

/* EXISTS { ... }, COUNT { ... }, COLLECT { ... }: a query, or a pattern with an optional WHERE. */
enum : uint8_t { S_START = 0, S_PATTERN_DONE, S_WHERE_DONE, S_QUERY_DONE };
static cn_status subq_step(struct cy *cyp, uint8_t *verdict)
{
    struct cy_frame *frame = &cyp->st->top;
    const struct lang_token *tok = nullptr;
    bool taken = false;
    *verdict = V_AGAIN;
    switch (frame->state) {
    case S_START: {
        CN_TRY(peek(cyp, &tok));
        bool pattern = tok->kind == CY_P_LPAREN || tok->kind == LANG_TOK_NAME || tok->kind == LANG_TOK_QUOTED_NAME ||
                       tok->kind == CY_KW_ANY || tok->kind == CY_KW_SHORTEST;
        frame->state = pattern ? S_PATTERN_DONE : S_QUERY_DONE;
        return pattern ? push_pattern(cyp, 0)
                       : push_query(cyp, 0, (frame->flags & FF_PAREN) ? CY_P_RPAREN : CY_P_RBRACE);
    }
    case S_PATTERN_DONE:
        CN_TRY(add(cyp, frame->node, cyp->st->delivered));
        CN_TRY(accept(cyp, CY_KW_WHERE, &taken));
        frame->state = S_WHERE_DONE;
        cyp->st->delivered = 0;
        *verdict = taken ? V_EXPR : V_AGAIN;
        return CN_OK;
    case S_WHERE_DONE:
        CN_TRY(add(cyp, frame->node, cyp->st->delivered));
        if (frame->flags & FF_PAREN) {
            CN_TRY(expect(cyp, CY_P_RPAREN, "expected ')' to close EXISTS"));
            *verdict = V_DONE;
            return CN_OK;
        }
        CN_TRY(expect(cyp, CY_P_RBRACE, "expected '}' to close the subquery"));
        *verdict = V_DONE;
        return CN_OK;
    case S_QUERY_DONE:
        CN_TRY(add(cyp, frame->node, cyp->st->delivered));
        *verdict = V_DONE;
        return CN_OK;
    default: return lang_parser_error(cyp->p, "internal parser state");
    }
}

/* A pattern used as an expression: a SUBQUERY node with op 0 and the pattern as its child. */
static cn_status patpred_step(struct cy *cyp, uint8_t *verdict)
{
    struct cy_frame *frame = &cyp->st->top;
    if (frame->state == 0) {
        frame->state = 1;
        *verdict = V_AGAIN;
        return push_pattern(cyp, FF_SINGLE);
    }
    CN_TRY(add(cyp, frame->node, cyp->st->delivered));
    *verdict = V_DONE;
    return CN_OK;
}

/* all(x IN list WHERE predicate), any, none, single: the first item is `x IN list`. */
static cn_status quant_step(struct cy *cyp, uint8_t *verdict)
{
    struct cy_frame *frame = &cyp->st->top;
    plan_ref got = cyp->st->delivered;
    if (frame->state == 0) {
        struct lang_ast expr;
        plan_ref var = 0, list = 0;
        bool where = false;
        CN_TRY(ast_read(cyp, got, &expr));
        if (expr.kind != LANG_AST_BINARY || expr.op != CY_KW_IN)
            return lang_parser_error(cyp->p, "expected 'variable IN list'");
        CN_TRY(plan_list_get(cyp->p->arena, expr.children, 0, &var));
        CN_TRY(plan_list_get(cyp->p->arena, expr.children, 1, &list));
        CN_TRY(add(cyp, frame->node, var));
        CN_TRY(add(cyp, frame->node, list));
        CN_TRY(accept(cyp, CY_KW_WHERE, &where));
        frame->state = 1;
        if (where) {
            *verdict = V_EXPR;
            return CN_OK;
        }
        got = 0;
    }
    CN_TRY(add(cyp, frame->node, got));
    CN_TRY(expect(cyp, CY_P_RPAREN, "expected ')'"));
    *verdict = V_DONE;
    return CN_OK;
}

/* reduce(accumulator = initial, x IN list | expression). */
static cn_status reduce_step(struct cy *cyp, uint8_t *verdict)
{
    struct cy_frame *frame = &cyp->st->top;
    plan_ref got = cyp->st->delivered, lhs = 0, rhs = 0;
    struct lang_ast expr;
    uint64_t count = 0;
    *verdict = V_EXPR;
    if (frame->state == 2) {
        CN_TRY(add(cyp, frame->node, got));
        CN_TRY(expect(cyp, CY_P_RPAREN, "expected ')'"));
        *verdict = V_DONE;
        return CN_OK;
    }
    bool first = frame->state == 0;
    CN_TRY(ast_read(cyp, got, &expr));
    CN_TRY(plan_list_count(cyp->p->arena, expr.children, &count));
    bool shaped = first ? expr.kind == LANG_AST_CHAIN && expr.op == CY_P_EQ && count == 3
                        : expr.kind == LANG_AST_BINARY && expr.op == CY_KW_IN;
    if (!shaped)
        return lang_parser_error(cyp->p, first ? "expected 'accumulator = initial'" : "expected 'variable IN list'");
    CN_TRY(plan_list_get(cyp->p->arena, expr.children, 0, &lhs));
    CN_TRY(plan_list_get(cyp->p->arena, expr.children, first ? 2 : 1, &rhs));
    CN_TRY(add(cyp, frame->node, lhs));
    CN_TRY(add(cyp, frame->node, rhs));
    CN_TRY(expect(cyp, first ? CY_P_COMMA : CY_P_BAR, first ? "expected ','" : "expected '|'"));
    frame->state++;
    return CN_OK;
}

static cn_status frame_step(struct cy *cyp, uint8_t *verdict)
{
    switch (cyp->st->top.kind) {
    case F_QUERY: return query_step(cyp, verdict);
    case F_PATTERN: return pattern_step(cyp, verdict);
    case F_PATH: return path_step(cyp, verdict);
    case F_ELEM: return elem_step(cyp, verdict);
    case F_LIST: return list_step(cyp, verdict);
    case F_MAP: return map_step(cyp, verdict);
    case F_CASE: return case_step(cyp, verdict);
    case F_CALL: return call_step(cyp, verdict);
    case F_INDEX: return index_step(cyp, verdict);
    case F_MAPPROJ: return mapproj_step(cyp, verdict);
    case F_SUBQ: return subq_step(cyp, verdict);
    case F_PATPRED: return patpred_step(cyp, verdict);
    case F_QUANT: return quant_step(cyp, verdict);
    case F_REDUCE: return reduce_step(cyp, verdict);
    default: return lang_parser_error(cyp->p, "internal parser state");
    }
}

/* Hands the loop a fresh slot whose one item the item hook takes. */
static cn_status open_slot(struct cy *cyp, struct lang_expr_action *out)
{
    out->step = LANG_EXPR_OPEN;
    return lang_ast_new(cyp->p, CY_AST_CLAUSE, 0, nullptr, &out->ast);
}

/* Runs frames until one of them needs an expression or the frame that a hook pushed ends. */
static cn_status run(struct cy *cyp, struct lang_expr_action *out)
{
    for (;;) {
        uint8_t verdict = V_AGAIN;
        CN_TRY(frame_step(cyp, &verdict));
        if (verdict == V_EXPR) return open_slot(cyp, out);
        if (verdict != V_DONE) continue;
        plan_ref result = cyp->st->top.node;
        bool rooted = cyp->st->top.flags & FF_ROOTED;
        CN_TRY(pop(cyp));
        cyp->st->delivered = result;
        if (rooted) {
            out->step = LANG_EXPR_LEAF;
            out->ast = result;
            return CN_OK;
        }
    }
}

/* Pushes a frame on node with a hook as its root, then either runs it or asks for its first expression at once. */
static cn_status start(struct cy *cyp, uint8_t kind, plan_ref node, bool expression_first, struct lang_expr_action *out)
{
    CN_TRY(push(cyp, kind, FF_ROOTED, node));
    return expression_first ? open_slot(cyp, out) : run(cyp, out);
}

/* Hooks */

/* After COUNT, EXISTS, COLLECT or a quantifier keyword: a subquery before '{', a call or quantifier before '(', else a
 * variable when the keyword is not reserved. */
static cn_status keyword_form(struct cy *cyp, const struct lang_token *keyword, struct lang_expr_action *out)
{
    const struct lang_token *tok = nullptr;
    plan_ref node = 0;
    bool is_quantifier = keyword->kind == CY_KW_ALL || keyword->kind == CY_KW_ANY || keyword->kind == CY_KW_NONE ||
                         keyword->kind == CY_KW_SINGLE;
    CN_TRY(peek(cyp, &tok));
    if (tok->kind == CY_P_LBRACE && !is_quantifier) {
        CN_TRY(lang_parser_advance(cyp->p));
        CN_TRY(lang_ast_new(cyp->p, CY_AST_SUBQUERY, keyword->kind, keyword, &node));
        return start(cyp, F_SUBQ, node, false, out);
    }
    if (cyp->st->gql && keyword->kind == CY_KW_EXISTS && tok->kind == CY_P_LPAREN) { // EXISTS (MATCH ...) or (pattern)
        CN_TRY(lang_parser_advance(cyp->p));
        CN_TRY(lang_ast_new(cyp->p, CY_AST_SUBQUERY, keyword->kind, keyword, &node));
        CN_TRY(push(cyp, F_SUBQ, FF_ROOTED | FF_PAREN, node));
        return run(cyp, out);
    }
    if (tok->kind == CY_P_LPAREN) {
        CN_TRY(lang_parser_advance(cyp->p));
        uint16_t kind = is_quantifier ? (uint16_t)CY_AST_QUANTIFIER : (uint16_t)LANG_AST_CALL;
        CN_TRY(lang_ast_new(cyp->p, kind, is_quantifier ? keyword->kind : 0, keyword, &node));
        return start(cyp, is_quantifier ? F_QUANT : F_CALL, node, is_quantifier, out);
    }
    if (keyword->flags & LANG_TOKF_RESERVED) return lang_parser_error(cyp->p, "expected '(' or '{'");
    out->step = LANG_EXPR_LEAF;
    return lang_ast_new(cyp->p, LANG_AST_VARIABLE, 0, keyword, &out->ast);
}

/* reduce( and shortestPath( in an expression. Any other name is left to the loop. */
static cn_status name_form(struct cy *cyp, struct lang_expr_action *out)
{
    const struct lang_token *tok = nullptr;
    plan_ref node = 0, path = 0;
    CN_TRY(peek(cyp, &tok));
    struct lang_token name = *tok;
    if (cyp->st->gql && (is_word(cyp, tok, "DATE") || is_word(cyp, tok, "TIME") || is_word(cyp, tok, "TIMESTAMP") ||
                         is_word(cyp, tok, "DATETIME") || is_word(cyp, tok, "DURATION"))) {
        // GQL's DATE 'text' and the other temporal literals: a call, on the text, of the function with that name.
        plan_ref text = 0;
        CN_TRY(lang_parser_advance(cyp->p));
        CN_TRY(peek(cyp, &tok));
        out->step = LANG_EXPR_LEAF;
        if (tok->kind != LANG_TOK_STRING) return lang_ast_new(cyp->p, LANG_AST_VARIABLE, 0, &name, &out->ast);
        CN_TRY(lang_ast_new(cyp->p, LANG_AST_CALL, 0, &name, &out->ast));
        CN_TRY(take_node(cyp, LANG_AST_LITERAL, 0, &text));
        return add(cyp, out->ast, text);
    }
    if (is_shortest_function(cyp, tok)) {
        CN_TRY(lang_ast_new(cyp->p, CY_AST_SUBQUERY, 0, &name, &node));
        CN_TRY(push(cyp, F_PATPRED, FF_ROOTED, node));
        cyp->st->top.state = 1;
        CN_TRY(push_pattern(cyp, FF_SINGLE));
        cyp->st->top.state = P_PATH_DONE;
        CN_TRY(lang_ast_new(cyp->p, CY_AST_PATH, 0, &name, &path));
        CN_TRY(add(cyp, path, 0));
        CN_TRY(shortest_function(cyp, path));
        CN_TRY(push(cyp, F_PATH, FF_GROUP, path));
        return run(cyp, out);
    }
    if (!is_word(cyp, tok, "reduce")) return CN_OK;
    CN_TRY(lang_parser_advance(cyp->p));
    CN_TRY(peek(cyp, &tok));
    if (tok->kind != CY_P_LPAREN) {
        out->step = LANG_EXPR_LEAF;
        return lang_ast_new(cyp->p, LANG_AST_VARIABLE, 0, &name, &out->ast);
    }
    CN_TRY(lang_parser_advance(cyp->p));
    CN_TRY(lang_ast_new(cyp->p, CY_AST_REDUCE, 0, &name, &node));
    return start(cyp, F_REDUCE, node, true, out);
}

/* '[': an empty list, a pattern comprehension, or a list whose first item decides whether it is a comprehension. */
static cn_status list_form(struct cy *cyp, struct lang_expr_action *out)
{
    const struct lang_token *tok = nullptr;
    plan_ref node = 0;
    CN_TRY(take_node(cyp, LANG_AST_LIST, 0, &node));
    CN_TRY(peek(cyp, &tok));
    if (tok->kind == CY_P_RBRACKET) {
        out->step = LANG_EXPR_LEAF;
        out->ast = node;
        return lang_parser_advance(cyp->p);
    }
    if (tok->kind != CY_P_LPAREN || tok->paren != LANG_PAREN_PATTERN) return start(cyp, F_LIST, node, true, out);
    CN_TRY(set_kind(cyp, node, CY_AST_PATTERN_COMPREHENSION, 0));
    CN_TRY(add(cyp, node, 0));
    CN_TRY(push(cyp, F_LIST, FF_ROOTED | FF_PATTERN_COMPREHENSION, node));
    cyp->st->top.state = L_PATTERN_DONE;
    CN_TRY(push_pattern(cyp, FF_SINGLE));
    return run(cyp, out);
}

static cn_status hook_operand(struct lang_parser *parser, void *ctx, struct lang_expr_action *out)
{
    struct cy context = {parser, ctx};
    struct cy *cyp = &context;
    if (!cyp->st->started) {
        cyp->st->started = true;
        CN_TRY(push_query(cyp, FF_ROOTED, LANG_TOK_END));
        return run(cyp, out);
    }
    if (cyp->st->has_pending) {
        struct lang_token all = cyp->st->pending;
        cyp->st->has_pending = false;
        return keyword_form(cyp, &all, out);
    }
    const struct lang_token *tok = nullptr;
    plan_ref node = 0;
    CN_TRY(peek(cyp, &tok));
    struct lang_token first = *tok;
    switch (first.kind) {
    case CY_KW_TRUE:
    case CY_KW_FALSE:
    case CY_KW_NULL: out->step = LANG_EXPR_LEAF; return take_node(cyp, LANG_AST_LITERAL, first.kind, &out->ast);
    case CY_P_LBRACKET: return list_form(cyp, out);
    case CY_P_LBRACE:
        CN_TRY(take_node(cyp, LANG_AST_MAP, 0, &node));
        CN_TRY(map_key_error(cyp, peek(cyp, &tok)));
        if (tok->kind != CY_P_RBRACE) return start(cyp, F_MAP, node, false, out);
        out->step = LANG_EXPR_LEAF;
        out->ast = node;
        return lang_parser_advance(parser);
    case CY_KW_CASE: CN_TRY(take_node(cyp, CY_AST_CASE, 0, &node)); return start(cyp, F_CASE, node, false, out);
    case CY_P_LPAREN:
        if (first.paren != LANG_PAREN_PATTERN) return CN_OK;
        CN_TRY(lang_ast_new(parser, CY_AST_SUBQUERY, 0, &first, &node));
        return start(cyp, F_PATPRED, node, false, out);
    case CY_KW_EXISTS:
    case CY_KW_COUNT:
    case CY_KW_COLLECT:
    case CY_KW_ALL:
    case CY_KW_ANY:
    case CY_KW_NONE:
    case CY_KW_SINGLE: CN_TRY(lang_parser_advance(parser)); return keyword_form(cyp, &first, out);
    case LANG_TOK_NAME: return name_form(cyp, out);
    default: return CN_OK;
    }
}

/* The callee text of name( or ns.name(: from the first token of the operand's innermost subject to its last key. */
static cn_status callee_span(struct cy *cyp, plan_ref operand, struct lang_ast *call)
{
    struct lang_ast expr;
    plan_ref key = 0;
    CN_TRY(ast_read(cyp, operand, &expr));
    uint64_t end = expr.offset + expr.len;
    if (expr.kind == LANG_AST_PROPERTY) {
        struct lang_ast key_ast;
        CN_TRY(plan_list_get(cyp->p->arena, expr.children, 1, &key));
        CN_TRY(ast_read(cyp, key, &key_ast));
        end = key_ast.offset + key_ast.len;
    }
    while (expr.kind == LANG_AST_PROPERTY) {
        CN_TRY(plan_list_get(cyp->p->arena, expr.children, 0, &operand));
        CN_TRY(ast_read(cyp, operand, &expr));
    }
    if (expr.kind != LANG_AST_VARIABLE) return lang_parser_error(cyp->p, "expected a function name");
    call->offset = expr.offset;
    call->len = end - expr.offset;
    return CN_OK;
}

static bool is_text(struct cy *cyp, const struct lang_token *tok, const char *word)
{
    return lang_token_is(cyp->p->scanner, tok, word);
}

/* Takes the word when it is next. */
static cn_status accept_text(struct cy *cyp, const char *word, bool *taken)
{
    const struct lang_token *tok = nullptr;
    CN_TRY(peek(cyp, &tok));
    *taken = is_text(cyp, tok, word);
    return *taken ? lang_parser_advance(cyp->p) : CN_OK;
}

static cn_status expect_text(struct cy *cyp, const char *word, const char *what)
{
    bool taken = false;
    CN_TRY(accept_text(cyp, word, &taken));
    return taken ? CN_OK : lang_parser_error(cyp->p, what);
}

/* TIME|TIMESTAMP: WITH TIME ZONE => zoned, WITHOUT TIME ZONE => local. */
static cn_status zone_words(struct cy *cyp, uint8_t zoned, uint8_t local, uint8_t *code)
{
    bool with = false;
    CN_TRY(accept(cyp, CY_KW_WITH, &with));
    if (!with) CN_TRY(expect_text(cyp, "WITHOUT", "expected WITH TIME ZONE or WITHOUT TIME ZONE"));
    CN_TRY(expect_text(cyp, "TIME", "expected TIME ZONE"));
    CN_TRY(expect_text(cyp, "ZONE", "expected ZONE"));
    *code = with ? zoned : local;
    return CN_OK;
}

/* One type name: the code letter that fn_type_is reads, with 'L' for LIST< and '<' for ANY<. */
static cn_status type_name(struct cy *cyp, uint8_t *code)
{
    static const struct {
        const char *word;
        uint8_t code;
    } words[] = {
        {"BOOL", 'B'},    {"BOOLEAN", 'B'},  {"STRING", 'S'}, {"VARCHAR", 'S'},      {"INT", 'I'},
        {"INTEGER", 'I'}, {"INT64", 'I'},    {"FLOAT", 'F'},  {"FLOAT64", 'F'},      {"DECIMAL", 'd'},
        {"DATE", 'D'},    {"DURATION", 'U'}, {"POINT", 'P'},  {"NODE", 'n'},         {"VERTEX", 'n'},
        {"MAP", 'M'},     {"EDGE", 'r'},     {"PATH", 'p'},   {"RELATIONSHIP", 'r'}, {"NULL", 'N'},
        {"NOTHING", 'X'}, {"BYTES", 'Y'},    {"VECTOR", 'v'}, {"LIST", 'L'},         {"ARRAY", 'L'},
    };
    const struct lang_token *tok = nullptr;
    bool taken = false;
    CN_TRY(peek(cyp, &tok));
    for (size_t i = 0; i < sizeof words / sizeof words[0]; i++) {
        if (!is_text(cyp, tok, words[i].word)) continue;
        *code = words[i].code;
        CN_TRY(lang_parser_advance(cyp->p));
        return *code == 'L' ? expect(cyp, CY_P_LT, "expected '<' after LIST") : CN_OK;
    }
    if (is_text(cyp, tok, "ANY")) {
        CN_TRY(lang_parser_advance(cyp->p));
        CN_TRY(accept(cyp, CY_P_LT, &taken));
        *code = taken ? '<' : 'A';
        if (taken) return CN_OK;
        CN_TRY(peek(cyp, &tok));
        if (is_text(cyp, tok, "NODE") || is_text(cyp, tok, "VERTEX")) *code = 'n';
        if (is_text(cyp, tok, "RELATIONSHIP") || is_text(cyp, tok, "EDGE")) *code = 'r';
        if (is_text(cyp, tok, "MAP")) *code = 'M';
        if (is_text(cyp, tok, "PROPERTY")) *code = 'V';
        if (*code != 'A' || is_text(cyp, tok, "VALUE")) CN_TRY(lang_parser_advance(cyp->p));
        return *code == 'V' ? expect_text(cyp, "VALUE", "expected VALUE after PROPERTY") : CN_OK;
    }
    if (is_text(cyp, tok, "PROPERTY")) {
        CN_TRY(lang_parser_advance(cyp->p));
        *code = 'V';
        return expect_text(cyp, "VALUE", "expected VALUE after PROPERTY");
    }
    if (is_text(cyp, tok, "SIGNED")) {
        CN_TRY(lang_parser_advance(cyp->p));
        *code = 'I';
        return expect_text(cyp, "INTEGER", "expected INTEGER after SIGNED");
    }
    const bool local = is_text(cyp, tok, "LOCAL");
    if (local || is_text(cyp, tok, "ZONED")) {
        CN_TRY(lang_parser_advance(cyp->p));
        CN_TRY(accept_text(cyp, "TIME", &taken));
        if (taken) {
            *code = local ? 't' : 'T';
            return CN_OK;
        }
        *code = local ? 'l' : 'Z';
        return expect_text(cyp, "DATETIME", "expected TIME or DATETIME");
    }
    if (is_text(cyp, tok, "TIME")) {
        CN_TRY(lang_parser_advance(cyp->p));
        return zone_words(cyp, 'T', 't', code);
    }
    if (is_text(cyp, tok, "TIMESTAMP")) {
        CN_TRY(lang_parser_advance(cyp->p));
        return zone_words(cyp, 'Z', 'l', code);
    }
    return lang_parser_error(cyp->p, "expected a type");
}

static cn_status code_add(struct cy *cyp, plan_ref *codes, uint8_t code)
{
    return plan_list_append(cyp->p->arena, codes, code);
}

/* NOT NULL applies to the members written from first on: to their own flags, not to those inside a list's element
 * type. */
static cn_status not_null_from(struct cy *cyp, plan_ref codes, uint64_t first)
{
    uint64_t count = 0, lists = 0;
    CN_TRY(plan_list_count(cyp->p->arena, codes, &count));
    for (uint64_t at = first; at < count; at += 2) {
        plan_ref code = 0;
        CN_TRY(plan_list_get(cyp->p->arena, codes, at, &code));
        if (code == 'L') lists++;
        if (code == ';') lists--;
        if (lists == 0) CN_TRY(plan_list_set(cyp->p->arena, codes, at + 1, '1'));
    }
    return CN_OK;
}

/* A type after IS ::, IS TYPED or ::, as the codes that fn_type_is reads. A union is 'O', its members, then ';'. A
 * member is a code letter and its flag, which is '1' for NOT NULL. A list is 'L', the union of its elements, then its
 * flag. ANY<...> puts its members in the union around it. A stack holds the open '<', each with its kind and the place
 * where its member starts. */
static cn_status type_codes(struct cy *cyp, plan_ref *codes)
{
    plan_ref opens = 0;
    uint64_t depth = 0, count = 0;
    *codes = 0;
    CN_TRY(code_add(cyp, codes, 'O'));
    for (;;) {
        uint8_t code = 0;
        CN_TRY(plan_list_count(cyp->p->arena, *codes, &count));
        CN_TRY(type_name(cyp, &code));
        if (code == 'L' || code == '<') {
            if (code == 'L') {
                CN_TRY(code_add(cyp, codes, 'L'));
                CN_TRY(code_add(cyp, codes, 'O'));
            }
            const plan_ref open = (plan_ref)count << 8 | code;
            uint64_t held = 0;
            CN_TRY(plan_list_count(cyp->p->arena, opens, &held));
            if (depth < held)
                CN_TRY(plan_list_set(cyp->p->arena, opens, depth, open));
            else
                CN_TRY(plan_list_append(cyp->p->arena, &opens, open));
            depth++;
            continue;
        }
        CN_TRY(code_add(cyp, codes, code));
        CN_TRY(code_add(cyp, codes, '0'));
        uint64_t member = count;
        for (;;) {
            bool taken = false;
            CN_TRY(accept(cyp, CY_KW_NOT, &taken));
            if (taken) {
                CN_TRY(expect(cyp, CY_KW_NULL, "expected NULL after NOT"));
                CN_TRY(not_null_from(cyp, *codes, member));
            }
            const struct lang_token *tok = nullptr;
            CN_TRY(peek(cyp, &tok));
            if (tok->kind == CY_P_BAR && !bar_ends(cyp)) {
                CN_TRY(lang_parser_advance(cyp->p));
                break;
            }
            if (tok->kind != CY_P_GT || depth == 0) {
                if (depth > 0) return lang_parser_error(cyp->p, "expected '>' in the type");
                return code_add(cyp, codes, ';');
            }
            CN_TRY(lang_parser_advance(cyp->p));
            plan_ref open = 0;
            CN_TRY(plan_list_get(cyp->p->arena, opens, --depth, &open));
            member = open >> 8;
            if ((open & 0xFF) == 'L') {
                CN_TRY(code_add(cyp, codes, ';'));
                CN_TRY(code_add(cyp, codes, '0'));
            }
        }
    }
}

/* The rest of x IS [NOT] :: T, once the words before the type have been read. The test binds below + and -, as IS NULL
 * does. */
static cn_status type_test(struct cy *cyp, const struct lang_token *is, plan_ref operand, bool negated,
                           struct lang_expr_action *out)
{
    plan_ref codes = 0;
    struct lang_ast node;
    CN_TRY(lang_expr_reduce_above(cyp->p, CY_PREC_PREDICATE, &operand));
    CN_TRY(type_codes(cyp, &codes));
    CN_TRY(lang_ast_new(cyp->p, CY_AST_TYPE_TEST, negated ? CY_KW_NOT : 0, is, &out->ast));
    CN_TRY(add(cyp, out->ast, operand));
    CN_TRY(ast_read(cyp, out->ast, &node));
    node.token = codes;
    CN_TRY(ast_write(cyp, out->ast, &node));
    out->step = LANG_EXPR_LEAF;
    return CN_OK;
}

/* GQL's x IS [NOT] TRUE, FALSE or UNKNOWN, x IS [NOT] LABELED labels, and x IS labels (SET and REMOVE). A truth test is
 * CASE x WHEN v THEN true ELSE false END, with its two results swapped under NOT. UNKNOWN is IS [NOT] NULL. */
static cn_status gql_is(struct cy *cyp, const struct lang_token *is_tok, plan_ref operand, bool negated,
                        struct lang_expr_action *out)
{
    const struct lang_token *tok = nullptr;
    plan_ref node = 0, labels = 0;
    const struct lang_token is = *is_tok;
    CN_TRY(peek(cyp, &tok));
    out->step = LANG_EXPR_LEAF;
    // A truth test applies to a whole comparison: 1 = 1 IS TRUE is (1 = 1) IS TRUE. NOT still binds looser.
    if (is_word(cyp, tok, "UNKNOWN") || tok->kind == CY_KW_TRUE || tok->kind == CY_KW_FALSE)
        CN_TRY(lang_expr_reduce_above(cyp->p, CY_PREC_NOT, &operand));
    if (is_word(cyp, tok, "UNKNOWN")) {
        CN_TRY(take_node(cyp, LANG_AST_UNARY, negated ? CY_KW_IS_NOT_NULL : CY_KW_IS_NULL, &out->ast));
        CN_TRY(set_flags(cyp, out->ast, LANG_AST_POSTFIX));
        return add(cyp, out->ast, operand);
    }
    if (tok->kind == CY_KW_TRUE || tok->kind == CY_KW_FALSE) {
        plan_ref clause = 0, when = 0, then = 0, otherwise = 0;
        const struct lang_token value = *tok;
        CN_TRY(lang_ast_new(cyp->p, CY_AST_CASE, 0, &is, &out->ast));
        CN_TRY(lang_ast_new(cyp->p, CY_AST_CLAUSE, CY_KW_WHEN, &value, &clause));
        CN_TRY(take_node(cyp, LANG_AST_LITERAL, value.kind, &when));
        CN_TRY(add(cyp, clause, when));
        CN_TRY(lang_ast_new(cyp->p, LANG_AST_LITERAL, negated ? CY_KW_FALSE : CY_KW_TRUE, &value, &then));
        CN_TRY(lang_ast_new(cyp->p, LANG_AST_LITERAL, negated ? CY_KW_TRUE : CY_KW_FALSE, &value, &otherwise));
        CN_TRY(add(cyp, out->ast, operand));
        CN_TRY(add(cyp, out->ast, clause));
        CN_TRY(add(cyp, out->ast, then));
        return add(cyp, out->ast, otherwise);
    }
    const bool labeled = is_word(cyp, tok, "LABELED");
    if (is_word(cyp, tok, "DIRECTED") || is_word(cyp, tok, "SOURCE") || is_word(cyp, tok, "DESTINATION") ||
        is_word(cyp, tok, "NORMALIZED"))
        return refuse(cyp, "the IS DIRECTED, SOURCE OF, DESTINATION OF and NORMALIZED predicates are not supported");
    if (negated && !labeled) return lang_parser_error(cyp->p, "expected TRUE, FALSE, UNKNOWN or LABELED after IS NOT");
    if (labeled) CN_TRY(lang_parser_advance(cyp->p));
    CN_TRY(label_expr(cyp, true, &labels));
    CN_TRY(lang_ast_new(cyp->p, CY_AST_LABEL_TEST, 0, &is, &node));
    CN_TRY(add(cyp, node, operand));
    CN_TRY(add(cyp, node, labels));
    if (!negated) {
        out->ast = node;
        return CN_OK;
    }
    CN_TRY(lang_ast_new(cyp->p, LANG_AST_UNARY, CY_KW_NOT, &is, &out->ast));
    return add(cyp, out->ast, node);
}

/* trim and normalize, recognized by the callee's text, take argument forms of their own. */
static cn_status form_flags(struct cy *cyp, const struct lang_ast *call)
{
    uint8_t text[9] = {0};
    uint32_t n = 0;
    if (call->len != 4 && call->len != 9) return CN_OK;
    CN_TRY(lang_scan_read(cyp->p->scanner, call->offset, text, (uint32_t)call->len, &n));
    for (uint32_t i = 0; i < n; i++) text[i] |= 0x20;
    if (n == 4 && memcmp(text, "trim", 4) == 0) cyp->st->top.flags |= FF_TRIM;
    if (n == 9 && memcmp(text, "normalize", 9) == 0) cyp->st->top.flags |= FF_NORMALIZE;
    return CN_OK;
}

static cn_status hook_postfix(struct lang_parser *parser, void *ctx, plan_ref operand, struct lang_expr_action *out)
{
    struct cy context = {parser, ctx};
    struct cy *cyp = &context;
    const struct lang_token *tok = nullptr;
    struct lang_ast expr;
    plan_ref node = 0, key = 0;
    CN_TRY(peek(cyp, &tok));
    struct lang_token first = *tok;
    if (first.kind == CY_KW_IS) {
        bool negated = false;
        CN_TRY(lang_parser_advance(parser));
        CN_TRY(accept(cyp, CY_KW_NOT, &negated));
        CN_TRY(peek(cyp, &tok));
        if (is_word(cyp, tok, "TYPED")) {
            CN_TRY(lang_parser_advance(parser));
            return type_test(cyp, &first, operand, negated, out);
        }
        if (tok->kind == CY_P_COLON) {
            CN_TRY(lang_parser_advance(parser));
            CN_TRY(expect(cyp, CY_P_COLON, "expected '::'"));
            return type_test(cyp, &first, operand, negated, out);
        }
        if (cyp->st->gql) return gql_is(cyp, &first, operand, negated, out);
        return lang_parser_error(parser, "expected :: or TYPED after IS");
    }
    struct cy_frame *frame = &cyp->st->top;
    if (frame->kind == F_QUERY && frame->state == Q_SET_DONE) {
        if (first.kind == CY_P_RPAREN) frame->mark = operand;
        if (first.kind == CY_P_EQ) out->step = LANG_EXPR_SEPARATOR;
        if (operand == frame->mark && (first.kind == CY_P_EQ || first.kind == CY_P_PLUS_EQ || first.kind == CY_P_COLON))
            return lang_parser_error(parser, "a SET target cannot be parenthesized");
    }
    switch (first.kind) {
    case CY_P_DOT:
        CN_TRY(lang_parser_advance(parser));
        CN_TRY(take_name(cyp, LANG_AST_NAME, false, "expected a property key after '.'", &key));
        CN_TRY(lang_ast_new(parser, LANG_AST_PROPERTY, 0, &first, &node));
        CN_TRY(add(cyp, node, operand));
        CN_TRY(add(cyp, node, key));
        out->step = LANG_EXPR_LEAF;
        out->ast = node;
        return CN_OK;
    case CY_P_COLON:
        CN_TRY(lang_parser_advance(parser));
        CN_TRY(peek(cyp, &tok));
        if (tok->kind == CY_P_COLON) {
            CN_TRY(lang_parser_advance(parser));
            return type_test(cyp, &first, operand, false, out);
        }
        CN_TRY(label_expr(cyp, true, &key));
        CN_TRY(lang_ast_new(parser, CY_AST_LABEL_TEST, 0, &first, &node));
        CN_TRY(add(cyp, node, operand));
        CN_TRY(add(cyp, node, key));
        out->step = LANG_EXPR_LEAF;
        out->ast = node;
        return CN_OK;
    case CY_P_LBRACKET:
        CN_TRY(take_node(cyp, LANG_AST_INDEX, 0, &node));
        CN_TRY(add(cyp, node, operand));
        return start(cyp, F_INDEX, node, false, out);
    case CY_P_LPAREN:
    case CY_P_LBRACE:
        CN_TRY(ast_read(cyp, operand, &expr));
        if (expr.kind != LANG_AST_VARIABLE && !(first.kind == CY_P_LPAREN && expr.kind == LANG_AST_PROPERTY))
            return CN_OK;
        CN_TRY(lang_parser_advance(parser));
        if (first.kind == CY_P_LBRACE) {
            CN_TRY(lang_ast_new(parser, CY_AST_MAP_PROJECTION, 0, &first, &node));
            CN_TRY(add(cyp, node, operand));
            return start(cyp, F_MAPPROJ, node, false, out);
        }
        CN_TRY(lang_ast_new(parser, LANG_AST_CALL, 0, &first, &node));
        CN_TRY(ast_read(cyp, node, &expr));
        CN_TRY(callee_span(cyp, operand, &expr));
        CN_TRY(ast_write(cyp, node, &expr));
        CN_TRY(push(cyp, F_CALL, FF_ROOTED, node));
        CN_TRY(form_flags(cyp, &expr));
        return run(cyp, out);
    default: return CN_OK;
    }
}

static cn_status hook_item(struct lang_parser *parser, void *ctx, plan_ref node, struct lang_expr_action *out)
{
    struct cy context = {parser, ctx};
    CN_TRY(child_at(&context, node, 0, &context.st->delivered));
    return run(&context, out);
}

cn_status cy_parse_step(struct lang_parser *parser, struct cy_state *state, plan_ref *ast, bool *done)
{
    static const struct lang_optable optable = CY_OPTABLE;
    struct lang_expr_hooks hooks = {.ctx = state, .operand = hook_operand, .postfix = hook_postfix, .item = hook_item};
    struct cy context = {parser, state};
    bool semicolon = false;
    *done = false;
    CN_TRY(lang_expr_parse(parser, &optable, &hooks, ast));
    CN_TRY(accept(&context, CY_P_SEMICOLON, &semicolon));
    // GQL's front end reads what follows: COMMIT or ROLLBACK, then the end.
    if (!state->gql) CN_TRY(expect(&context, LANG_TOK_END, "expected the end of the statement"));
    *done = true;
    return CN_OK;
}
