/* Gremlin parser: turns queries, method chains, arguments and literals into lang_ast nodes, in a loop over an arena
 * stack of open containers, so nesting depth costs arena pages and never C stack. */
#include "gremlin_internal.h"

static cn_status frame_get(struct plan_arena *arena, plan_ref ref, struct gremlin_frame *out)
{
    void *ptr = nullptr;
    CN_TRY(plan_arena_pin(arena, ref, &ptr));
    *out = *(struct gremlin_frame *)ptr;
    plan_arena_unpin(arena, ref);
    return CN_OK;
}

static cn_status frame_push(struct lang_parser *parser, struct gremlin_state *state, plan_ref node, uint16_t kind)
{
    plan_ref ref = 0;
    CN_TRY(plan_arena_alloc(parser->arena, sizeof(struct gremlin_frame), &ref));
    void *ptr = nullptr;
    CN_TRY(plan_arena_pin(parser->arena, ref, &ptr));
    *(struct gremlin_frame *)ptr = (struct gremlin_frame){.node = node, .below = state->frames, .kind = kind};
    plan_arena_unpin(parser->arena, ref);
    state->frames = ref;
    return CN_OK;
}

/* Appends child to the node of the top frame and counts it. */
static cn_status frame_add(struct lang_parser *parser, struct gremlin_state *state, plan_ref child)
{
    struct gremlin_frame frame;
    CN_TRY(frame_get(parser->arena, state->frames, &frame));
    CN_TRY(lang_ast_child_add(parser, frame.node, child));
    void *ptr = nullptr;
    CN_TRY(plan_arena_pin(parser->arena, state->frames, &ptr));
    ((struct gremlin_frame *)ptr)->items++;
    plan_arena_unpin(parser->arena, state->frames);
    return CN_OK;
}

static bool is_name(uint16_t kind)
{
    return kind == LANG_TOK_NAME || kind > LANG_TOK_KEYWORD;
}

static uint16_t closer_of(uint16_t kind)
{
    switch (kind) {
    case GREMLIN_AST_CALL: return GREMLIN_TOK_RPAREN;
    case GREMLIN_AST_LIST: return GREMLIN_TOK_RBRACK;
    case GREMLIN_AST_SET: return GREMLIN_TOK_RBRACE;
    case GREMLIN_AST_PAREN: return GREMLIN_TOK_RPAREN;
    default: return 0;
    }
}

/* A term starts at the lookahead: a container opens, or a literal or name becomes pending. */
static cn_status parse_term(struct lang_parser *parser, struct gremlin_state *state)
{
    const struct lang_token *token = nullptr;
    CN_TRY(lang_parser_peek(parser, &token));
    struct gremlin_frame frame;
    CN_TRY(frame_get(parser->arena, state->frames, &frame));
    if (frame.items == 0 && token->kind == closer_of(frame.kind) && frame.kind != GREMLIN_AST_PAREN) {
        CN_TRY(lang_parser_advance(parser));
        state->pending = frame.node;
        state->frames = frame.below;
        state->mode = frame.kind == GREMLIN_AST_CALL ? GREMLIN_MODE_AFTER_CALL : GREMLIN_MODE_AFTER;
        return CN_OK;
    }
    if (frame.items == 0 && frame.kind == GREMLIN_AST_LIST && token->kind == GREMLIN_TOK_COLON) {
        // [:] is the empty map.
        CN_TRY(lang_parser_advance(parser));
        CN_TRY(lang_parser_peek(parser, &token));
        if (token->kind != GREMLIN_TOK_RBRACK) return lang_parser_error(parser, "expected ']' after '[:'");
        CN_TRY(lang_parser_advance(parser));
        struct lang_ast node;
        CN_TRY(gremlin_ast_get(parser->arena, frame.node, &node));
        node.kind = GREMLIN_AST_MAP_EMPTY;
        CN_TRY(gremlin_ast_put(parser->arena, frame.node, &node));
        state->pending = frame.node;
        state->frames = frame.below;
        state->mode = GREMLIN_MODE_AFTER;
        return CN_OK;
    }
    plan_ref node = 0;
    switch (token->kind) {
    case GREMLIN_TOK_LBRACK:
    case GREMLIN_TOK_LBRACE:
    case GREMLIN_TOK_LPAREN: {
        uint16_t kind = token->kind == GREMLIN_TOK_LBRACK   ? GREMLIN_AST_LIST
                        : token->kind == GREMLIN_TOK_LBRACE ? GREMLIN_AST_SET
                                                            : GREMLIN_AST_PAREN;
        CN_TRY(lang_ast_new(parser, kind, 0, token, &node));
        CN_TRY(lang_parser_advance(parser));
        return frame_push(parser, state, node, kind);
    }
    case GREMLIN_TOK_MINUS:
    case GREMLIN_TOK_PLUS: {
        // The sign belongs to the literal token in Gremlin.g4, so nothing may separate them.
        struct lang_token sign = *token;
        CN_TRY(lang_parser_advance(parser));
        CN_TRY(lang_parser_peek(parser, &token));
        bool number =
            token->kind == LANG_TOK_INTEGER || token->kind == LANG_TOK_FLOAT || token->kind == GREMLIN_KW_INFINITY;
        if (!number || token->offset != sign.offset + 1)
            return lang_parser_error(parser, "expected a number after the sign");
        CN_TRY(lang_ast_new(parser, LANG_AST_LITERAL, sign.kind, token, &node));
        struct lang_ast lit;
        CN_TRY(gremlin_ast_get(parser->arena, node, &lit));
        lit.flags |= GREMLIN_LITERAL_SIGNED | (sign.kind == GREMLIN_TOK_MINUS ? GREMLIN_LITERAL_NEGATIVE : 0);
        lit.len += lit.offset - sign.offset;
        lit.offset = sign.offset;
        CN_TRY(gremlin_ast_put(parser->arena, node, &lit));
        CN_TRY(lang_parser_advance(parser));
        state->pending = node;
        state->mode = GREMLIN_MODE_AFTER_LITERAL;
        return CN_OK;
    }
    case LANG_TOK_INTEGER:
    case LANG_TOK_FLOAT:
    case LANG_TOK_STRING:
        CN_TRY(lang_ast_new(parser, LANG_AST_LITERAL, 0, token, &node));
        CN_TRY(lang_parser_advance(parser));
        state->pending = node;
        state->mode = GREMLIN_MODE_AFTER_LITERAL;
        return CN_OK;
    default: {
        if (!is_name(token->kind)) return lang_parser_error(parser, "unexpected token");
        uint32_t flags = 0;
        if (token->kind == GREMLIN_KW_NEW) {
            CN_TRY(lang_parser_advance(parser));
            CN_TRY(lang_parser_peek(parser, &token));
            if (token->kind != LANG_TOK_NAME)
                return lang_parser_error(parser, "expected a strategy class name after 'new'");
            flags = GREMLIN_CALL_NEW;
        }
        CN_TRY(lang_ast_new(parser, GREMLIN_AST_CALL, token->kind == LANG_TOK_NAME ? 0 : token->kind, token, &node));
        if (flags != 0) {
            struct lang_ast call;
            CN_TRY(gremlin_ast_get(parser->arena, node, &call));
            call.flags |= flags;
            CN_TRY(gremlin_ast_put(parser->arena, node, &call));
        }
        CN_TRY(lang_ast_child_add(parser, node, 0));
        CN_TRY(lang_parser_advance(parser));
        state->pending = node;
        state->mode = GREMLIN_MODE_AFTER_NAME;
        return CN_OK;
    }
    }
}

/* low .. high: two integers or two strings. */
static cn_status parse_range(struct lang_parser *parser, struct gremlin_state *state)
{
    const struct lang_token *token = nullptr;
    CN_TRY(lang_parser_peek(parser, &token));
    state->mode = GREMLIN_MODE_AFTER;
    if (token->kind != GREMLIN_TOK_RANGE) return CN_OK;
    struct lang_token range = *token;
    struct lang_ast low;
    CN_TRY(gremlin_ast_get(parser->arena, state->pending, &low));
    uint16_t low_kind = (uint16_t)(low.token >> 16);
    CN_TRY(lang_parser_advance(parser));
    CN_TRY(lang_parser_peek(parser, &token));
    bool integers = low_kind == LANG_TOK_INTEGER && token->kind == LANG_TOK_INTEGER;
    bool strings = low_kind == LANG_TOK_STRING && token->kind == LANG_TOK_STRING;
    if (!integers && !strings) return lang_parser_error(parser, "a range joins two integers or two strings");
    plan_ref node = 0, high = 0;
    CN_TRY(lang_ast_new(parser, GREMLIN_AST_RANGE, 0, &range, &node));
    CN_TRY(lang_ast_new(parser, LANG_AST_LITERAL, 0, token, &high));
    CN_TRY(lang_ast_child_add(parser, node, state->pending));
    CN_TRY(lang_ast_child_add(parser, node, high));
    CN_TRY(lang_parser_advance(parser));
    state->pending = node;
    return CN_OK;
}

/* After a method name: its argument list, or the call is done. */
static cn_status parse_after_name(struct lang_parser *parser, struct gremlin_state *state)
{
    const struct lang_token *token = nullptr;
    CN_TRY(lang_parser_peek(parser, &token));
    if (token->kind != GREMLIN_TOK_LPAREN) {
        state->mode = GREMLIN_MODE_AFTER_CALL;
        return CN_OK;
    }
    CN_TRY(lang_parser_advance(parser));
    struct lang_ast call;
    CN_TRY(gremlin_ast_get(parser->arena, state->pending, &call));
    call.flags |= GREMLIN_CALL_PARENS;
    CN_TRY(gremlin_ast_put(parser->arena, state->pending, &call));
    CN_TRY(frame_push(parser, state, state->pending, GREMLIN_AST_CALL));
    state->mode = GREMLIN_MODE_TERM;
    return CN_OK;
}

/* After a finished call, a dot continues the chain with the call as receiver. */
static cn_status parse_after_call(struct lang_parser *parser, struct gremlin_state *state)
{
    const struct lang_token *token = nullptr;
    CN_TRY(lang_parser_peek(parser, &token));
    if (token->kind != GREMLIN_TOK_DOT) {
        state->mode = GREMLIN_MODE_AFTER;
        return CN_OK;
    }
    CN_TRY(lang_parser_advance(parser));
    CN_TRY(lang_parser_peek(parser, &token));
    if (!is_name(token->kind)) return lang_parser_error(parser, "expected a method name after '.'");
    plan_ref node = 0;
    CN_TRY(lang_ast_new(parser, GREMLIN_AST_CALL, token->kind == LANG_TOK_NAME ? 0 : token->kind, token, &node));
    CN_TRY(lang_ast_child_add(parser, node, state->pending));
    CN_TRY(lang_parser_advance(parser));
    state->pending = node;
    state->mode = GREMLIN_MODE_AFTER_NAME;
    return CN_OK;
}

/* A finished term goes into the innermost open container, which then wants a separator or its closer. */
static cn_status parse_after(struct lang_parser *parser, struct gremlin_state *state, bool *done)
{
    struct gremlin_frame frame;
    CN_TRY(frame_get(parser->arena, state->frames, &frame));
    const struct lang_token *token = nullptr;
    CN_TRY(lang_parser_peek(parser, &token));
    bool entries = frame.kind == GREMLIN_AST_CALL || frame.kind == GREMLIN_AST_LIST;
    if (entries && token->kind == GREMLIN_TOK_COLON) {
        plan_ref entry = 0;
        CN_TRY(lang_ast_new(parser, GREMLIN_AST_ENTRY, 0, token, &entry));
        CN_TRY(lang_ast_child_add(parser, entry, state->pending));
        CN_TRY(lang_parser_advance(parser));
        state->mode = GREMLIN_MODE_TERM;
        return frame_push(parser, state, entry, GREMLIN_AST_ENTRY);
    }
    if (frame.kind == GREMLIN_AST_ENTRY) {
        CN_TRY(lang_ast_child_add(parser, frame.node, state->pending));
        state->pending = frame.node;
        state->frames = frame.below;
        return CN_OK;
    }
    CN_TRY(frame_add(parser, state, state->pending));
    if (frame.kind == GREMLIN_AST_QUERIES) {
        if (token->kind == GREMLIN_TOK_SEMI) {
            CN_TRY(lang_parser_advance(parser));
            CN_TRY(lang_parser_peek(parser, &token));
        }
        *done = token->kind == LANG_TOK_END;
        state->mode = GREMLIN_MODE_TERM;
        return CN_OK;
    }
    uint16_t closer = closer_of(frame.kind);
    if (token->kind == GREMLIN_TOK_COMMA && frame.kind != GREMLIN_AST_PAREN) {
        CN_TRY(lang_parser_advance(parser));
        state->mode = GREMLIN_MODE_TERM;
        return CN_OK;
    }
    if (token->kind != closer)
        return lang_parser_error(parser, frame.kind == GREMLIN_AST_PAREN ? "expected ')'" : "expected ','");
    CN_TRY(lang_parser_advance(parser));
    state->pending = frame.node;
    state->frames = frame.below;
    state->mode = frame.kind == GREMLIN_AST_CALL ? GREMLIN_MODE_AFTER_CALL : GREMLIN_MODE_AFTER;
    return CN_OK;
}

cn_status gremlin_parse(struct lang_parser *parser, struct gremlin_state *state)
{
    if (state->tree == 0) {
        const struct lang_token *token = nullptr;
        CN_TRY(lang_parser_peek(parser, &token));
        if (token->kind == LANG_TOK_END)
            return lang_parser_error(parser, "a Gremlin statement holds at least one query");
        CN_TRY(lang_ast_new(parser, GREMLIN_AST_QUERIES, 0, token, &state->tree));
        CN_TRY(frame_push(parser, state, state->tree, GREMLIN_AST_QUERIES));
    }
    bool done = false;
    while (!done) {
        if (state->budget == 0) return LANG_YIELD;
        state->budget--;
        switch (state->mode) {
        case GREMLIN_MODE_TERM: CN_TRY(parse_term(parser, state)); break;
        case GREMLIN_MODE_AFTER_LITERAL: CN_TRY(parse_range(parser, state)); break;
        case GREMLIN_MODE_AFTER_NAME: CN_TRY(parse_after_name(parser, state)); break;
        case GREMLIN_MODE_AFTER_CALL: CN_TRY(parse_after_call(parser, state)); break;
        default: CN_TRY(parse_after(parser, state, &done)); break;
        }
    }
    state->frames = 0;
    return CN_OK;
}
