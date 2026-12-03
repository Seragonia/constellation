/* GraphQL parser: one automaton step per token over the open node at the top of the tree, no recursion and no depth
 * limit. A step reads the top node, then either moves its phase locally or commits one change: a new child linked
 * under it, written last, so an arena failure before that write leaves the document as it was. */
#include "gql_internal.h"

const struct lang_keyword gql_keywords[GQL_KEYWORD_COUNT] = {
    {"directive", GQL_K_DIRECTIVE, 0, 0},
    {"enum", GQL_K_ENUM, 0, 0},
    {"extend", GQL_K_EXTEND, 0, 0},
    {"false", GQL_K_FALSE, 0, 0},
    {"fragment", GQL_K_FRAGMENT, 0, 0},
    {"implements", GQL_K_IMPLEMENTS, 0, 0},
    {"input", GQL_K_INPUT, 0, 0},
    {"interface", GQL_K_INTERFACE, 0, 0},
    {"mutation", GQL_K_MUTATION, 0, 0},
    {"null", GQL_K_NULL, 0, 0},
    {"on", GQL_K_ON, 0, 0},
    {"query", GQL_K_QUERY, 0, 0},
    {"repeatable", GQL_K_REPEATABLE, 0, 0},
    {"scalar", GQL_K_SCALAR, 0, 0},
    {"schema", GQL_K_SCHEMA, 0, 0},
    {"subscription", GQL_K_SUBSCRIPTION, 0, 0},
    {"true", GQL_K_TRUE, 0, 0},
    {"type", GQL_K_TYPE, 0, 0},
    {"union", GQL_K_UNION, 0, 0},
};

const struct lang_punct gql_puncts[GQL_PUNCT_COUNT] = {
    {"...", GQL_P_SPREAD}, {"!", GQL_P_BANG},   {"$", GQL_P_DOLLAR}, {"&", GQL_P_AMP},    {"(", GQL_P_LPAREN},
    {")", GQL_P_RPAREN},   {":", GQL_P_COLON},  {"=", GQL_P_EQUALS}, {"@", GQL_P_AT},     {"[", GQL_P_LBRACKET},
    {"]", GQL_P_RBRACKET}, {"{", GQL_P_LBRACE}, {"|", GQL_P_PIPE},   {"}", GQL_P_RBRACE}, {"-", GQL_P_MINUS},
};

const struct lang_scan_table gql_scan_table = GQL_SCAN_TABLE;

cn_status gql_node_get(struct plan_arena *arena, plan_ref ref, struct gql_node *out)
{
    void *bytes = nullptr;
    CN_TRY(plan_arena_pin(arena, ref, &bytes));
    memcpy(out, bytes, sizeof *out);
    plan_arena_unpin(arena, ref);
    return CN_OK;
}

cn_status gql_node_put(struct plan_arena *arena, plan_ref ref, const struct gql_node *node)
{
    void *bytes = nullptr;
    CN_TRY(plan_arena_pin(arena, ref, &bytes));
    memcpy(bytes, node, sizeof *node);
    plan_arena_unpin(arena, ref);
    return CN_OK;
}

cn_status gql_error(struct run_ctx *ctx, cn_status code, uint8_t diag, uint64_t pos, const char *message)
{
    (void)base_error_set(ctx->error, code, 0, message);
    if (ctx->error != nullptr) {
        ctx->error->position = pos;
        ctx->error->phase = CN_PHASE_COMPILE;
        base_error_set_diag(ctx->error, diag, (cn_slice){nullptr, 0});
    }
    return code;
}

cn_status gql_span_text(struct lang_scanner *scanner, struct gql_span span, uint8_t *dst, uint32_t cap, uint64_t *len)
{
    if (span.len & GQL_SPAN_ARENA) {
        void *bytes = nullptr;
        *len = span.len & ~GQL_SPAN_FLAGS;
        if (*len == 0 || cap == 0) return CN_OK;
        if (span.len & GQL_SPAN_LOB) {
            lob_loc loc;
            uint32_t got = 0, want = (uint32_t)(*len < cap ? *len : cap);
            CN_TRY(gql_rec_get(scanner->arena, span.offset, &loc, sizeof loc));
            for (uint32_t done = 0; done < want; done += got) {
                uint64_t pos = base_leb128_size(*len) + done;
                cn_status status = lob_read(scanner->ctx->pool, nullptr, &loc, pos, dst + done, want - done, &got);
                if (status == CN_EOF || (status == CN_OK && got == 0)) return CN_ERR_CORRUPT_TEMP;
                CN_TRY(status);
            }
            return CN_OK;
        }
        CN_TRY(plan_arena_pin(scanner->arena, span.offset, &bytes));
        memcpy(dst, bytes, *len < cap ? *len : cap);
        plan_arena_unpin(scanner->arena, span.offset);
        return CN_OK;
    }
    struct lang_token token = {.kind = LANG_TOK_NAME, .offset = span.offset, .len = span.len};
    return lang_token_text(scanner, &token, dst, cap, len);
}

cn_status gql_span_is(struct lang_scanner *scanner, struct gql_span span, const char *text, bool *equal)
{
    uint8_t bytes[32];
    size_t want = strlen(text);
    uint64_t len = 0;
    *equal = false;
    if ((span.len & ~GQL_SPAN_FLAGS) != want || want > sizeof bytes) return CN_OK;
    CN_TRY(gql_span_text(scanner, span, bytes, sizeof bytes, &len));
    *equal = len == want && memcmp(bytes, text, want) == 0;
    return CN_OK;
}

static bool is_name(const struct lang_token *token)
{
    return token->kind == LANG_TOK_NAME || token->kind >= LANG_TOK_KEYWORD;
}

static bool describable(uint8_t kind)
{
    return kind == GQL_OPERATION || kind == GQL_FRAGMENT_DEFINITION || kind == GQL_VARIABLE_DEFINITION ||
           (kind >= GQL_SCHEMA && kind != GQL_ROOT_OPERATION && kind != GQL_DIRECTIVE_LOCATION);
}

enum : uint8_t { ADD_PUSH = 1, ADD_NAME = 2, ADD_EAT = 4 };

static cn_status fail(struct gql_parser *parser, const char *message)
{
    return lang_parser_error(parser->syntax, message);
}

static cn_status eat(struct gql_parser *parser)
{
    return lang_parser_advance(parser->syntax);
}

static cn_status commit(struct gql_parser *parser, const struct gql_node *top)
{
    return gql_node_put(parser->arena, parser->top, top);
}

static cn_status commit_eat(struct gql_parser *parser, struct gql_node *top, uint8_t phase)
{
    top->phase = phase;
    CN_TRY(commit(parser, top));
    return eat(parser);
}

/* A child of kind under top: its name is the lookahead with ADD_NAME, it becomes the top with ADD_PUSH, and the
 * lookahead is consumed with ADD_EAT. top's own changes are written with the link. */
static cn_status add(struct gql_parser *parser, struct gql_node *top, const struct lang_token *look, uint8_t kind,
                     uint8_t flags, uint8_t how)
{
    if (parser->has_desc && (!describable(kind) || (flags & GQL_F_EXTENSION) != 0))
        return fail(parser, "a description must be followed by a definition that takes one");
    struct gql_node child = {.kind = kind, .flags = flags, .offset = look->offset, .parent = parser->top};
    child.is_const = top->is_const || top->kind >= GQL_SCHEMA || top->kind == GQL_VARIABLE_DEFINITION;
    if (flags & GQL_F_EXTENSION) child.offset = parser->extend_at;
    if (how & ADD_NAME) child.name = (struct gql_span){look->offset, look->len};
    if (parser->has_desc) {
        child.aux = parser->desc;
        child.flags |= GQL_F_DESCRIBED;
        child.offset = parser->desc.offset;
    }
    plan_ref ref = 0;
    CN_TRY(plan_arena_alloc(parser->arena, sizeof child, &ref));
    CN_TRY(gql_node_put(parser->arena, ref, &child));
    if (top->last != 0) {
        struct gql_node last;
        CN_TRY(gql_node_get(parser->arena, top->last, &last));
        last.next = ref;
        CN_TRY(gql_node_put(parser->arena, top->last, &last));
    } else {
        top->first = ref;
    }
    top->last = ref;
    top->child_count++;
    CN_TRY(commit(parser, top));
    parser->has_desc = false;
    if (how & ADD_PUSH) parser->top = ref;
    return (how & ADD_EAT) ? eat(parser) : CN_OK;
}

static cn_status pop(struct gql_parser *parser, const struct gql_node *top, bool consume)
{
    if ((top->flags & GQL_F_EXTENSION) != 0 && top->child_count == 0)
        return gql_error(parser->syntax->scanner->ctx, CN_ERR_SYNTAX, CN_DIAG_SYNTAX, top->offset,
                         "the extension adds nothing");
    parser->top = top->parent;
    return consume ? eat(parser) : CN_OK;
}

/* Opens a bracketed list of at least one item. */
static cn_status list_open(struct gql_parser *parser, struct gql_node *top, uint8_t phase)
{
    top->mark = (uint32_t)top->child_count;
    return commit_eat(parser, top, phase);
}

/* The closer of a bracketed list: refused with nothing since the opener, or with a description waiting. */
static cn_status list_close_check(struct gql_parser *parser, const struct gql_node *top, const char *what)
{
    if (parser->has_desc) return fail(parser, "a description must be followed by a definition");
    if ((uint32_t)top->child_count == top->mark) return fail(parser, what);
    return CN_OK;
}

static cn_status take_desc(struct gql_parser *parser, const struct lang_token *look)
{
    if (parser->has_desc) return fail(parser, "expected a definition after the description");
    parser->desc = (struct gql_span){look->offset, look->len};
    parser->has_desc = true;
    return eat(parser);
}

/* A type: a list type is pushed; a named type is pushed too, for its '!'. */
static cn_status start_type(struct gql_parser *parser, struct gql_node *top, const struct lang_token *look,
                            uint8_t after)
{
    top->phase = after;
    if (look->kind == GQL_P_LBRACKET) return add(parser, top, look, GQL_LIST_TYPE, 0, ADD_PUSH | ADD_EAT);
    if (is_name(look)) return add(parser, top, look, GQL_NAMED_TYPE, 0, ADD_PUSH | ADD_NAME | ADD_EAT);
    return fail(parser, "expected a type");
}

static cn_status start_value(struct gql_parser *parser, struct gql_node *top, const struct lang_token *look,
                             uint8_t after)
{
    if (look->kind == GQL_P_MINUS && parser->minus == 0) {
        parser->minus = look->offset + 1;
        return eat(parser);
    }
    struct lang_token token = *look;
    if (parser->minus != 0) {
        if ((look->kind != LANG_TOK_INTEGER && look->kind != LANG_TOK_FLOAT) || look->offset != parser->minus)
            return fail(parser, "expected a number right after '-'");
        token.offset = parser->minus - 1;
        token.len++;
        parser->minus = 0;
    }
    top->phase = after;
    switch (token.kind) {
    case GQL_P_DOLLAR:
        if (top->is_const || top->kind >= GQL_SCHEMA || top->kind == GQL_VARIABLE_DEFINITION)
            return fail(parser, "a variable cannot appear in a constant value");
        return add(parser, top, &token, GQL_VARIABLE, 0, ADD_PUSH | ADD_EAT);
    case LANG_TOK_INTEGER: return add(parser, top, &token, GQL_INT, 0, ADD_NAME | ADD_EAT);
    case LANG_TOK_FLOAT: return add(parser, top, &token, GQL_FLOAT, 0, ADD_NAME | ADD_EAT);
    case LANG_TOK_STRING: return add(parser, top, &token, GQL_STRING, 0, ADD_NAME | ADD_EAT);
    case GQL_K_TRUE: return add(parser, top, &token, GQL_BOOLEAN, GQL_F_TRUE, ADD_NAME | ADD_EAT);
    case GQL_K_FALSE: return add(parser, top, &token, GQL_BOOLEAN, 0, ADD_NAME | ADD_EAT);
    case GQL_K_NULL: return add(parser, top, &token, GQL_NULL, 0, ADD_NAME | ADD_EAT);
    case GQL_P_LBRACKET: return add(parser, top, &token, GQL_LIST, 0, ADD_PUSH | ADD_EAT);
    case GQL_P_LBRACE: return add(parser, top, &token, GQL_OBJECT, 0, ADD_PUSH | ADD_EAT);
    default:
        if (is_name(&token)) return add(parser, top, &token, GQL_ENUM, 0, ADD_NAME | ADD_EAT);
        return fail(parser, "expected a value");
    }
}

static uint8_t operation_type(uint16_t kind)
{
    return kind == GQL_K_QUERY          ? GQL_OP_QUERY
           : kind == GQL_K_MUTATION     ? GQL_OP_MUTATION
           : kind == GQL_K_SUBSCRIPTION ? GQL_OP_SUBSCRIPTION
                                        : 0;
}

static uint8_t type_system_kind(uint16_t kind)
{
    switch (kind) {
    case GQL_K_SCHEMA: return GQL_SCHEMA;
    case GQL_K_SCALAR: return GQL_SCALAR_TYPE;
    case GQL_K_TYPE: return GQL_OBJECT_TYPE;
    case GQL_K_INTERFACE: return GQL_INTERFACE_TYPE;
    case GQL_K_UNION: return GQL_UNION_TYPE;
    case GQL_K_ENUM: return GQL_ENUM_TYPE;
    case GQL_K_INPUT: return GQL_INPUT_TYPE;
    case GQL_K_DIRECTIVE: return GQL_DIRECTIVE_DEFINITION;
    default: return 0;
    }
}

static cn_status step_document(struct gql_parser *parser, struct gql_node *top, const struct lang_token *look,
                               bool *done)
{
    if (look->kind == LANG_TOK_END) {
        if (parser->has_desc || parser->extend) return fail(parser, "expected a definition");
        if (top->child_count == 0) return fail(parser, "the document has no definition");
        *done = true;
        return CN_OK;
    }
    if (look->kind == LANG_TOK_STRING && !parser->extend) return take_desc(parser, look);
    if (look->kind == GQL_P_LBRACE && !parser->extend && !parser->has_desc)
        return add(parser, top, look, GQL_OPERATION, GQL_OP_QUERY | GQL_F_SHORTHAND, ADD_PUSH);
    uint8_t op_type = operation_type(look->kind);
    if (op_type != 0 && !parser->extend) return add(parser, top, look, GQL_OPERATION, op_type, ADD_PUSH | ADD_EAT);
    if (look->kind == GQL_K_FRAGMENT && !parser->extend)
        return add(parser, top, look, GQL_FRAGMENT_DEFINITION, 0, ADD_PUSH | ADD_EAT);
    if (look->kind == GQL_K_EXTEND && !parser->extend && !parser->has_desc) {
        parser->extend = true;
        parser->extend_at = look->offset;
        return eat(parser);
    }
    uint8_t kind = type_system_kind(look->kind);
    if (kind != 0 && !(parser->extend && kind == GQL_DIRECTIVE_DEFINITION)) {
        uint8_t flags = parser->extend ? GQL_F_EXTENSION : 0;
        CN_TRY(add(parser, top, look, kind, flags, ADD_PUSH | ADD_EAT));
        parser->extend = false;
        return CN_OK;
    }
    return fail(parser, parser->extend ? "expected a type system definition to extend" : "expected a definition");
}

/* Phases shared by operations: 1 name, 2 variables, 10 inside them, 3 directives, 4 selection set, 5 done. */
static cn_status step_operation(struct gql_parser *parser, struct gql_node *top, const struct lang_token *look)
{
    if (top->phase == 0) top->phase = (top->flags & GQL_F_SHORTHAND) ? 4 : 1;
    switch (top->phase) {
    case 1:
        if (is_name(look)) {
            top->name = (struct gql_span){look->offset, look->len};
            return commit_eat(parser, top, 2);
        }
        [[fallthrough]];
    case 2:
        if (look->kind == GQL_P_LPAREN) return list_open(parser, top, 10);
        [[fallthrough]];
    case 3:
        if (look->kind == GQL_P_AT) {
            top->phase = 3;
            return add(parser, top, look, GQL_DIRECTIVE, 0, ADD_PUSH | ADD_EAT);
        }
        [[fallthrough]];
    case 4:
        if (look->kind != GQL_P_LBRACE) return fail(parser, "expected '{'");
        top->phase = 5;
        return add(parser, top, look, GQL_SELECTION_SET, 0, ADD_PUSH | ADD_EAT);
    case 10:
        if (look->kind == GQL_P_RPAREN) {
            CN_TRY(list_close_check(parser, top, "expected a variable definition"));
            return commit_eat(parser, top, 3);
        }
        if (look->kind == LANG_TOK_STRING) return take_desc(parser, look);
        if (look->kind == GQL_P_DOLLAR) return add(parser, top, look, GQL_VARIABLE_DEFINITION, 0, ADD_PUSH | ADD_EAT);
        return fail(parser, "expected a variable definition or ')'");
    default: return pop(parser, top, false);
    }
}

/* Directives at the end of a node, then pop. */
static cn_status directives_then_pop(struct gql_parser *parser, struct gql_node *top, const struct lang_token *look)
{
    if (look->kind == GQL_P_AT) return add(parser, top, look, GQL_DIRECTIVE, 0, ADD_PUSH | ADD_EAT);
    return pop(parser, top, false);
}

/* 0 name, 1 ':', 2 type, 3 '=' or directives, 4 default value, 5 directives. */
static cn_status step_variable_definition(struct gql_parser *parser, struct gql_node *top,
                                          const struct lang_token *look)
{
    switch (top->phase) {
    case 0:
        if (!is_name(look)) return fail(parser, "expected a variable name");
        top->name = (struct gql_span){look->offset, look->len};
        return commit_eat(parser, top, 1);
    case 1:
        if (look->kind != GQL_P_COLON) return fail(parser, "expected ':'");
        return commit_eat(parser, top, 2);
    case 2: return start_type(parser, top, look, 3);
    case 3:
        if (look->kind == GQL_P_EQUALS) return commit_eat(parser, top, 4);
        top->phase = 5;
        return directives_then_pop(parser, top, look);
    case 4: return start_value(parser, top, look, 5);
    default: return directives_then_pop(parser, top, look);
    }
}

static cn_status step_selection_set(struct gql_parser *parser, struct gql_node *top, const struct lang_token *look)
{
    if (top->phase == 1) {
        top->phase = 0;
        if (is_name(look) && look->kind != GQL_K_ON)
            return add(parser, top, look, GQL_FRAGMENT_SPREAD, 0, ADD_PUSH | ADD_NAME | ADD_EAT);
        if (look->kind == GQL_K_ON || look->kind == GQL_P_AT || look->kind == GQL_P_LBRACE)
            return add(parser, top, look, GQL_INLINE_FRAGMENT, 0, ADD_PUSH);
        return fail(parser, "expected a fragment name, 'on', '@' or '{'");
    }
    if (look->kind == GQL_P_RBRACE) {
        if (top->child_count == 0) return fail(parser, "expected a selection");
        return pop(parser, top, true);
    }
    if (is_name(look)) return add(parser, top, look, GQL_FIELD, 0, ADD_PUSH | ADD_NAME | ADD_EAT);
    if (look->kind == GQL_P_SPREAD) return commit_eat(parser, top, 1);
    return fail(parser, "expected a selection or '}'");
}

/* 0 alias ':' or arguments, 1 name after the alias, 2 arguments, 10 inside them, 3 directives or selection set,
 * 4 done. */
static cn_status step_field(struct gql_parser *parser, struct gql_node *top, const struct lang_token *look)
{
    switch (top->phase) {
    case 0:
        if (look->kind == GQL_P_COLON) {
            top->aux = top->name;
            return commit_eat(parser, top, 1);
        }
        top->phase = 2;
        break;
    case 1:
        if (!is_name(look)) return fail(parser, "expected a field name");
        top->name = (struct gql_span){look->offset, look->len};
        return commit_eat(parser, top, 2);
    case 10:
        if (look->kind == GQL_P_RPAREN) {
            CN_TRY(list_close_check(parser, top, "expected an argument"));
            return commit_eat(parser, top, 3);
        }
        if (is_name(look)) return add(parser, top, look, GQL_ARGUMENT, 0, ADD_PUSH | ADD_NAME | ADD_EAT);
        return fail(parser, "expected an argument name or ')'");
    case 4: return pop(parser, top, false);
    default: break;
    }
    if (top->phase == 2) {
        if (look->kind == GQL_P_LPAREN) return list_open(parser, top, 10);
        top->phase = 3;
    }
    if (look->kind == GQL_P_AT) return add(parser, top, look, GQL_DIRECTIVE, 0, ADD_PUSH | ADD_EAT);
    if (look->kind == GQL_P_LBRACE) {
        top->phase = 4;
        return add(parser, top, look, GQL_SELECTION_SET, 0, ADD_PUSH | ADD_EAT);
    }
    return pop(parser, top, false);
}

static cn_status step_argument(struct gql_parser *parser, struct gql_node *top, const struct lang_token *look)
{
    if (top->phase == 0) {
        if (look->kind != GQL_P_COLON) return fail(parser, "expected ':'");
        return commit_eat(parser, top, 1);
    }
    if (top->phase == 1) return start_value(parser, top, look, 2);
    return pop(parser, top, false);
}

static cn_status step_directive(struct gql_parser *parser, struct gql_node *top, const struct lang_token *look)
{
    switch (top->phase) {
    case 0:
        if (!is_name(look)) return fail(parser, "expected a directive name");
        top->name = (struct gql_span){look->offset, look->len};
        return commit_eat(parser, top, 1);
    case 1:
        if (look->kind == GQL_P_LPAREN) return list_open(parser, top, 10);
        return pop(parser, top, false);
    default:
        if (look->kind == GQL_P_RPAREN) {
            CN_TRY(list_close_check(parser, top, "expected an argument"));
            return pop(parser, top, true);
        }
        if (is_name(look)) return add(parser, top, look, GQL_ARGUMENT, 0, ADD_PUSH | ADD_NAME | ADD_EAT);
        return fail(parser, "expected an argument name or ')'");
    }
}

/* Inline fragments and fragment definitions: 5 name, 6 'on', 0 optional 'on', 1 type condition, 2 directives or
 * selection set, 3 done. */
static cn_status step_fragment(struct gql_parser *parser, struct gql_node *top, const struct lang_token *look)
{
    if (top->kind == GQL_FRAGMENT_DEFINITION && top->phase == 0) top->phase = 5;
    switch (top->phase) {
    case 5:
        if (!is_name(look) || look->kind == GQL_K_ON) return fail(parser, "expected a fragment name");
        top->name = (struct gql_span){look->offset, look->len};
        return commit_eat(parser, top, 6);
    case 6:
        if (look->kind != GQL_K_ON) return fail(parser, "expected 'on'");
        return commit_eat(parser, top, 1);
    case 0:
        if (look->kind == GQL_K_ON) return commit_eat(parser, top, 1);
        top->phase = 2;
        break;
    case 1:
        if (!is_name(look)) return fail(parser, "expected a type name");
        top->phase = 2;
        return add(parser, top, look, GQL_NAMED_TYPE, 0, ADD_NAME | ADD_EAT);
    case 3: return pop(parser, top, false);
    default: break;
    }
    if (look->kind == GQL_P_AT) return add(parser, top, look, GQL_DIRECTIVE, 0, ADD_PUSH | ADD_EAT);
    if (look->kind != GQL_P_LBRACE) return fail(parser, "expected '{'");
    top->phase = 3;
    return add(parser, top, look, GQL_SELECTION_SET, 0, ADD_PUSH | ADD_EAT);
}

static cn_status step_value(struct gql_parser *parser, struct gql_node *top, const struct lang_token *look)
{
    switch (top->kind) {
    case GQL_VARIABLE:
        if (!is_name(look)) return fail(parser, "expected a variable name");
        top->name = (struct gql_span){look->offset, look->len};
        CN_TRY(commit(parser, top));
        return pop(parser, top, true);
    case GQL_LIST:
        if (look->kind == GQL_P_RBRACKET && parser->minus == 0) return pop(parser, top, true);
        return start_value(parser, top, look, 0);
    case GQL_OBJECT:
        if (look->kind == GQL_P_RBRACE) return pop(parser, top, true);
        if (is_name(look)) return add(parser, top, look, GQL_OBJECT_FIELD, 0, ADD_PUSH | ADD_NAME | ADD_EAT);
        return fail(parser, "expected an object field name or '}'");
    default: /* GQL_OBJECT_FIELD */
        if (top->phase == 0) {
            if (look->kind != GQL_P_COLON) return fail(parser, "expected ':'");
            return commit_eat(parser, top, 1);
        }
        if (top->phase == 1) return start_value(parser, top, look, 2);
        return pop(parser, top, false);
    }
}

static cn_status step_type(struct gql_parser *parser, struct gql_node *top, const struct lang_token *look)
{
    if (top->kind == GQL_LIST_TYPE && top->phase == 0) return start_type(parser, top, look, 1);
    if (top->kind == GQL_LIST_TYPE && top->phase == 1) {
        if (look->kind != GQL_P_RBRACKET) return fail(parser, "expected ']'");
        return commit_eat(parser, top, 2);
    }
    if (look->kind == GQL_P_BANG) {
        top->flags |= GQL_F_NON_NULL;
        CN_TRY(commit(parser, top));
        return pop(parser, top, true);
    }
    return pop(parser, top, false);
}

/* A type definition's name, then the phase that follows it. */
static cn_status take_type_name(struct gql_parser *parser, struct gql_node *top, const struct lang_token *look)
{
    if (!is_name(look)) return fail(parser, "expected a type name");
    top->name = (struct gql_span){look->offset, look->len};
    return commit_eat(parser, top, 1);
}

static cn_status step_schema(struct gql_parser *parser, struct gql_node *top, const struct lang_token *look)
{
    if (top->kind == GQL_ROOT_OPERATION) {
        if (top->phase == 0) {
            if (look->kind != GQL_P_COLON) return fail(parser, "expected ':'");
            return commit_eat(parser, top, 1);
        }
        if (!is_name(look)) return fail(parser, "expected a type name");
        CN_TRY(add(parser, top, look, GQL_NAMED_TYPE, 0, ADD_NAME | ADD_EAT));
        return pop(parser, top, false);
    }
    if (top->phase == 0) {
        if (look->kind == GQL_P_AT) return add(parser, top, look, GQL_DIRECTIVE, 0, ADD_PUSH | ADD_EAT);
        if (look->kind == GQL_P_LBRACE) return list_open(parser, top, 10);
        if ((top->flags & GQL_F_EXTENSION) != 0) return pop(parser, top, false);
        return fail(parser, "expected '{'");
    }
    if (look->kind == GQL_P_RBRACE) {
        CN_TRY(list_close_check(parser, top, "expected a root operation type"));
        return pop(parser, top, true);
    }
    uint8_t op_type = operation_type(look->kind);
    if (op_type != 0) return add(parser, top, look, GQL_ROOT_OPERATION, op_type, ADD_PUSH | ADD_EAT);
    return fail(parser, "expected 'query', 'mutation' or 'subscription'");
}

/* Bracketed member lists of type definitions: phase 10 until the closer. */
static cn_status step_members(struct gql_parser *parser, struct gql_node *top, const struct lang_token *look,
                              uint16_t closer, uint8_t kind, uint8_t after)
{
    if (look->kind == closer) {
        CN_TRY(list_close_check(parser, top, "expected a definition"));
        if (after == 0) return pop(parser, top, true);
        return commit_eat(parser, top, after);
    }
    if (look->kind == LANG_TOK_STRING) return take_desc(parser, look);
    if (!is_name(look)) return fail(parser, "expected a definition");
    if (kind == GQL_ENUM_VALUE && (look->kind == GQL_K_TRUE || look->kind == GQL_K_FALSE || look->kind == GQL_K_NULL))
        return fail(parser, "an enum value cannot be true, false or null");
    return add(parser, top, look, kind, 0, ADD_PUSH | ADD_NAME | ADD_EAT);
}

/* Object and interface types: 0 name, 1 implements, 2 first interface, 22 interface after '&', 3 more, 4 directives
 * and fields, 10 fields. */
static cn_status step_object_type(struct gql_parser *parser, struct gql_node *top, const struct lang_token *look)
{
    switch (top->phase) {
    case 0: return take_type_name(parser, top, look);
    case 1:
        if (look->kind == GQL_K_IMPLEMENTS) return commit_eat(parser, top, 2);
        top->phase = 4;
        break;
    case 2:
        if (look->kind == GQL_P_AMP) return commit_eat(parser, top, 22);
        [[fallthrough]];
    case 22:
        if (!is_name(look)) return fail(parser, "expected an interface name");
        top->phase = 3;
        return add(parser, top, look, GQL_NAMED_TYPE, 0, ADD_NAME | ADD_EAT);
    case 3:
        if (look->kind == GQL_P_AMP) return commit_eat(parser, top, 22);
        top->phase = 4;
        break;
    case 10: return step_members(parser, top, look, GQL_P_RBRACE, GQL_FIELD_DEFINITION, 0);
    default: break;
    }
    if (look->kind == GQL_P_AT) return add(parser, top, look, GQL_DIRECTIVE, 0, ADD_PUSH | ADD_EAT);
    if (look->kind == GQL_P_LBRACE) return list_open(parser, top, 10);
    return pop(parser, top, false);
}

/* 0 arguments, 10 inside them, 1 ':', 2 type, 3 directives. */
static cn_status step_field_definition(struct gql_parser *parser, struct gql_node *top, const struct lang_token *look)
{
    switch (top->phase) {
    case 0:
        if (look->kind == GQL_P_LPAREN) return list_open(parser, top, 10);
        [[fallthrough]];
    case 1:
        if (look->kind != GQL_P_COLON) return fail(parser, "expected ':'");
        return commit_eat(parser, top, 2);
    case 10: return step_members(parser, top, look, GQL_P_RPAREN, GQL_INPUT_VALUE, 1);
    case 2: return start_type(parser, top, look, 3);
    default: return directives_then_pop(parser, top, look);
    }
}

/* 0 ':', 1 type, 2 '=' or directives, 3 default value, 4 directives. */
static cn_status step_input_value(struct gql_parser *parser, struct gql_node *top, const struct lang_token *look)
{
    switch (top->phase) {
    case 0:
        if (look->kind != GQL_P_COLON) return fail(parser, "expected ':'");
        return commit_eat(parser, top, 1);
    case 1: return start_type(parser, top, look, 2);
    case 2:
        if (look->kind == GQL_P_EQUALS) return commit_eat(parser, top, 3);
        top->phase = 4;
        return directives_then_pop(parser, top, look);
    case 3: return start_value(parser, top, look, 4);
    default: return directives_then_pop(parser, top, look);
    }
}

/* Scalar, union, enum and input types: 0 name, 1 directives then '=' or '{', 2 first member, 23 member after '|',
 * 3 more members, 10 inside braces. */
static cn_status step_simple_type(struct gql_parser *parser, struct gql_node *top, const struct lang_token *look)
{
    switch (top->phase) {
    case 0: return take_type_name(parser, top, look);
    case 1:
        if (look->kind == GQL_P_AT) return add(parser, top, look, GQL_DIRECTIVE, 0, ADD_PUSH | ADD_EAT);
        if (top->kind == GQL_UNION_TYPE && look->kind == GQL_P_EQUALS) return commit_eat(parser, top, 2);
        if ((top->kind == GQL_ENUM_TYPE || top->kind == GQL_INPUT_TYPE) && look->kind == GQL_P_LBRACE)
            return list_open(parser, top, 10);
        return pop(parser, top, false);
    case 2:
        if (look->kind == GQL_P_PIPE) return commit_eat(parser, top, 23);
        [[fallthrough]];
    case 23:
        if (!is_name(look)) return fail(parser, "expected a member type name");
        top->phase = 3;
        return add(parser, top, look, GQL_NAMED_TYPE, 0, ADD_NAME | ADD_EAT);
    case 3:
        if (look->kind == GQL_P_PIPE) return commit_eat(parser, top, 23);
        return pop(parser, top, false);
    default:
        return step_members(parser, top, look, GQL_P_RBRACE,
                            top->kind == GQL_ENUM_TYPE ? GQL_ENUM_VALUE : GQL_INPUT_VALUE, 0);
    }
}

static const char *const directive_locations[] = {
    "QUERY",
    "MUTATION",
    "SUBSCRIPTION",
    "FIELD",
    "FRAGMENT_DEFINITION",
    "FRAGMENT_SPREAD",
    "INLINE_FRAGMENT",
    "VARIABLE_DEFINITION",
    "SCHEMA",
    "SCALAR",
    "OBJECT",
    "FIELD_DEFINITION",
    "ARGUMENT_DEFINITION",
    "INTERFACE",
    "UNION",
    "ENUM",
    "ENUM_VALUE",
    "INPUT_OBJECT",
    "INPUT_FIELD_DEFINITION",
};

static cn_status is_location(struct gql_parser *parser, const struct lang_token *look, bool *found)
{
    *found = false;
    if (!is_name(look)) return CN_OK;
    struct gql_span span = {look->offset, look->len};
    for (size_t i = 0; i < sizeof directive_locations / sizeof directive_locations[0] && !*found; i++)
        CN_TRY(gql_span_is(parser->syntax->scanner, span, directive_locations[i], found));
    return CN_OK;
}

/* 0 '@', 1 name, 2 arguments, 10 inside them, 3 repeatable, 4 'on', 5 optional '|', 6 location, 7 more. */
static cn_status step_directive_definition(struct gql_parser *parser, struct gql_node *top,
                                           const struct lang_token *look)
{
    switch (top->phase) {
    case 0:
        if (look->kind != GQL_P_AT) return fail(parser, "expected '@'");
        return commit_eat(parser, top, 1);
    case 1:
        if (!is_name(look)) return fail(parser, "expected a directive name");
        top->name = (struct gql_span){look->offset, look->len};
        return commit_eat(parser, top, 2);
    case 2:
        if (look->kind == GQL_P_LPAREN) return list_open(parser, top, 10);
        [[fallthrough]];
    case 3:
        if (look->kind == GQL_K_REPEATABLE && (top->flags & GQL_F_REPEATABLE) == 0) {
            top->flags |= GQL_F_REPEATABLE;
            return commit_eat(parser, top, 4);
        }
        [[fallthrough]];
    case 4:
        if (look->kind != GQL_K_ON) return fail(parser, "expected 'on'");
        return commit_eat(parser, top, 5);
    case 10: return step_members(parser, top, look, GQL_P_RPAREN, GQL_INPUT_VALUE, 3);
    case 5:
        if (look->kind == GQL_P_PIPE) return commit_eat(parser, top, 6);
        [[fallthrough]];
    case 6: {
        bool found = false;
        CN_TRY(is_location(parser, look, &found));
        if (!found) return fail(parser, "expected a directive location");
        top->phase = 7;
        return add(parser, top, look, GQL_DIRECTIVE_LOCATION, 0, ADD_NAME | ADD_EAT);
    }
    default:
        if (look->kind == GQL_P_PIPE) return commit_eat(parser, top, 6);
        return pop(parser, top, false);
    }
}

static cn_status step(struct gql_parser *parser, struct gql_node *top, const struct lang_token *look, bool *done)
{
    switch (top->kind) {
    case GQL_DOCUMENT: return step_document(parser, top, look, done);
    case GQL_OPERATION: return step_operation(parser, top, look);
    case GQL_VARIABLE_DEFINITION: return step_variable_definition(parser, top, look);
    case GQL_SELECTION_SET: return step_selection_set(parser, top, look);
    case GQL_FIELD: return step_field(parser, top, look);
    case GQL_ARGUMENT: return step_argument(parser, top, look);
    case GQL_FRAGMENT_SPREAD: return directives_then_pop(parser, top, look);
    case GQL_INLINE_FRAGMENT:
    case GQL_FRAGMENT_DEFINITION: return step_fragment(parser, top, look);
    case GQL_DIRECTIVE: return step_directive(parser, top, look);
    case GQL_NAMED_TYPE:
    case GQL_LIST_TYPE: return step_type(parser, top, look);
    case GQL_VARIABLE:
    case GQL_LIST:
    case GQL_OBJECT:
    case GQL_OBJECT_FIELD: return step_value(parser, top, look);
    case GQL_SCHEMA:
    case GQL_ROOT_OPERATION: return step_schema(parser, top, look);
    case GQL_OBJECT_TYPE:
    case GQL_INTERFACE_TYPE: return step_object_type(parser, top, look);
    case GQL_FIELD_DEFINITION: return step_field_definition(parser, top, look);
    case GQL_INPUT_VALUE: return step_input_value(parser, top, look);
    case GQL_ENUM_VALUE: return directives_then_pop(parser, top, look);
    case GQL_DIRECTIVE_DEFINITION: return step_directive_definition(parser, top, look);
    default: return step_simple_type(parser, top, look);
    }
}

cn_status gql_parse_open(struct gql_parser *parser, struct lang_parser *syntax, struct plan_arena *arena)
{
    *parser = (struct gql_parser){.syntax = syntax, .arena = arena};
    struct gql_node doc = {.kind = GQL_DOCUMENT};
    CN_TRY(plan_arena_alloc(arena, sizeof doc, &parser->doc));
    CN_TRY(gql_node_put(arena, parser->doc, &doc));
    parser->top = parser->doc;
    return CN_OK;
}

cn_status gql_parse_turn(struct gql_parser *parser, uint32_t max_tokens, bool *done)
{
    *done = false;
    for (uint32_t i = 0; i < max_tokens; i++) {
        const struct lang_token *look = nullptr;
        CN_TRY(lang_parser_peek(parser->syntax, &look));
        // A blank line only ends a statement in the CLI.
        if (look->kind == LANG_TOK_BLANK_LINE) {
            CN_TRY(eat(parser));
            continue;
        }
        struct gql_node top;
        CN_TRY(gql_node_get(parser->arena, parser->top, &top));
        CN_TRY(step(parser, &top, look, done));
        if (*done) return CN_OK;
    }
    return LANG_YIELD;
}
