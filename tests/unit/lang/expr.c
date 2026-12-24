/* The expression loop: precedence, chains, hooks, turn yields, and nesting with no depth limit. */
#include "lang_test.h"

enum : uint16_t { AST_LIST = LANG_AST_FRONTEND };

static cn_status hook_operand(struct lang_parser *parser, void *, struct lang_expr_action *out)
{
    const struct lang_token *token = nullptr;
    CN_TRY(lang_parser_peek(parser, &token));
    if (token->kind != T_LBRACKET) return CN_OK;
    struct lang_token open = *token;
    CN_TRY(lang_parser_advance(parser));
    CN_TRY(lang_ast_new(parser, AST_LIST, 0, &open, &out->ast));
    CN_TRY(lang_parser_peek(parser, &token));
    if (token->kind == T_RBRACKET) {
        out->step = LANG_EXPR_LEAF;
        return lang_parser_advance(parser);
    }
    out->step = LANG_EXPR_OPEN;
    return CN_OK;
}

static cn_status hook_postfix(struct lang_parser *parser, void *, plan_ref operand, struct lang_expr_action *out)
{
    const struct lang_token *token = nullptr;
    CN_TRY(lang_parser_peek(parser, &token));
    if (token->kind != T_DOT) return CN_OK;
    CN_TRY(lang_parser_advance(parser));
    CN_TRY(lang_parser_peek(parser, &token));
    if (token->kind != LANG_TOK_NAME) return lang_parser_error(parser, "expected a key");
    plan_ref key = 0;
    CN_TRY(lang_ast_new(parser, LANG_AST_NAME, 0, token, &key));
    CN_TRY(lang_ast_new(parser, LANG_AST_PROPERTY, 0, token, &out->ast));
    CN_TRY(lang_ast_child_add(parser, out->ast, operand));
    CN_TRY(lang_ast_child_add(parser, out->ast, key));
    out->step = LANG_EXPR_LEAF;
    return lang_parser_advance(parser);
}

static cn_status hook_item(struct lang_parser *parser, void *, plan_ref node, struct lang_expr_action *out)
{
    const struct lang_token *token = nullptr;
    CN_TRY(lang_parser_peek(parser, &token));
    out->ast = node;
    if (token->kind == T_COMMA)
        out->step = LANG_EXPR_OPEN;
    else if (token->kind == T_RBRACKET)
        out->step = LANG_EXPR_LEAF;
    else
        return CN_OK;
    return lang_parser_advance(parser);
}

static const struct lang_expr_hooks hooks = {nullptr, hook_operand, hook_postfix, hook_item};

/* Parses text with budget steps per turn (0: one turn), then prints the tree and the token at which the loop
 * stopped. */
static void parse_print(struct lang_test *test, const struct base_src *src, uint32_t budget, struct lang_test_text *out,
                        uint64_t *turns)
{
    struct lang_scan_table table = lang_test_table(LANG_TEST_CYPHER_FLAGS, LANG_IDENT_XID);
    struct lang_scanner *scan = &test->scanner;
    struct lang_parser *parser = &test->parser;
    lang_scan_open(scan, &test->base.ctx, &test->arena, src, &table);
    lang_parser_open(parser, scan, &test->arena);
    plan_ref ast = 0;
    cn_status status = LANG_YIELD;
    *turns = 0;
    while (status == LANG_YIELD) {
        parser->budget = budget;
        status = lang_expr_parse(parser, &lang_test_ops, &hooks, &ast);
        (*turns)++;
    }
    out->len = 0;
    out->text[0] = 0;
    if (status != CN_OK) {
        snprintf(out->text, sizeof out->text, "!%u@%llu", test->base.error.detail,
                 (unsigned long long)test->base.error.position);
        out->len = strlen(out->text);
    } else if (lang_test_render(test, ast, out) == CN_OK) {
        const struct lang_token *next = nullptr;
        if (lang_parser_peek(parser, &next) == CN_OK && next->kind != LANG_TOK_END) {
            char tail[32];
            snprintf(tail, sizeof tail, " |%u", next->kind);
            lang_test_puts(out, tail);
        }
    }
    lang_parser_close(parser);
    lang_scan_close(scan);
}

static bool parse_is(struct lang_test *test, const char *text, const char *want)
{
    cn_slice slice = {(const uint8_t *)text, strlen(text)};
    struct base_src src = base_src_slice(&slice);
    struct lang_test_text *out = &test->out[0], *yielded = &test->out[1];
    uint64_t turns = 0, yield_turns = 0;
    parse_print(test, &src, 0, out, &turns);
    // The same text parsed one step per turn gives the same tree.
    parse_print(test, &src, 2, yielded, &yield_turns);
    bool ok = strcmp(out->text, want) == 0 && strcmp(yielded->text, want) == 0 && turns == 1;
    if (!ok) printf("  text:  %s\n  got:   %s\n  turns: %s\n  want:  %s\n", text, out->text, yielded->text, want);
    return ok;
}

static void loop_body(void *arg, uint32_t, int *failed)
{
    struct lang_test *test = arg;
    CN_CHECK(parse_is(test, "a OR b OR c AND d", "[a OR b OR [c AND d]]"));
    CN_CHECK(parse_is(test, "1 + 2 * 3 - 4", "((1 + (2 * 3)) - 4)"));
    CN_CHECK(parse_is(test, "2 ^ 3 ^ 4", "((2 ^ 3) ^ 4)"));
    CN_CHECK(parse_is(test, "-a ^ 2", "((- a) ^ 2)"));
    CN_CHECK(parse_is(test, "NOT a = b", "(NOT [a = b])"));
    CN_CHECK(parse_is(test, "a < b <= c", "[a < b <= c]"));
    CN_CHECK(parse_is(test, "(a < b) < c", "[[a < b] < c]"));
    CN_CHECK(parse_is(test, "x IS NULL AND y IS NOT NULL", "[(x IS NULL) AND (y IS NOT NULL)]"));
    CN_CHECK(parse_is(test, "a + b IS NULL", "((a + b) IS NULL)"));
    CN_CHECK(parse_is(test, "a STARTS WITH 'x'", "(a STARTS WITH 'x')"));
    CN_CHECK(parse_is(test, "[1, a.b + 2, [ ], [[x]]]", "{1,((a,b) + 2),{},{{x}}}"));
    CN_CHECK(parse_is(test, "$p * 2.5", "($p * 2.5)"));
    // The loop stops before a token that continues nothing, and does not consume it.
    CN_CHECK(parse_is(test, "a b", "a |2"));
    CN_CHECK(parse_is(test, "a + 1 ]", "(a + 1) |40"));
    CN_CHECK(parse_is(test, "1 +", "!2@3"));
    CN_CHECK(parse_is(test, "(1", "!2@2"));
    CN_CHECK(parse_is(test, "[1 2]", "!2@3"));
    CN_CHECK(parse_is(test, "match", "match"));
    CN_CHECK(parse_is(test, "AND", "!2@0"));
}

CN_TEST(u_lang_expr_loop)
{
    static struct lang_test test;
    CN_CHECK(lang_test_start(&test) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, loop_body, &test));
    CN_CHECK(lang_test_stop(&test));
}

static uint8_t nest_gen(uint64_t off, uint64_t depth)
{
    return off < depth ? '(' : off == depth ? '1' : ')';
}

static uint8_t or_gen(uint64_t off, uint64_t)
{
    return (uint8_t)"a OR "[off % 5];
}

static uint8_t list_gen(uint64_t off, uint64_t depth)
{
    return off < depth ? '[' : ']';
}

static void deep_body(void *arg, uint32_t, int *failed)
{
    struct lang_test *test = arg;
    struct lang_test_text *out = &test->out[0];
    uint64_t turns = 0, n = 100000;
    struct lang_test_gen nest = {nest_gen, n};
    struct base_src src = lang_test_gen_src(&nest, 2 * n + 1);
    parse_print(test, &src, 4096, out, &turns);
    CN_CHECK(strcmp(out->text, "1") == 0 && turns > 1);
    // A 100,000-term OR chain is one node.
    struct lang_scan_table table = lang_test_table(LANG_TEST_CYPHER_FLAGS, LANG_IDENT_XID);
    struct lang_test_gen chain = {or_gen, 0};
    src = lang_test_gen_src(&chain, 5 * n - 4);
    struct lang_scanner *scan = &test->scanner;
    struct lang_parser *parser = &test->parser;
    lang_scan_open(scan, &test->base.ctx, &test->arena, &src, &table);
    lang_parser_open(parser, scan, &test->arena);
    plan_ref ast = 0;
    CN_CHECK(lang_expr_parse(parser, &lang_test_ops, &hooks, &ast) == CN_OK);
    struct lang_ast *node = nullptr;
    uint64_t children = 0;
    CN_CHECK(plan_arena_pin(&test->arena, ast, (void **)&node) == CN_OK && node->kind == LANG_AST_CHAIN);
    plan_ref list = node->children;
    plan_arena_unpin(&test->arena, ast);
    CN_CHECK(plan_list_count(&test->arena, list, &children) == CN_OK && children == 2 * n - 1);
    lang_parser_close(parser);
    lang_scan_close(scan);
    // 100,000 nested lists through the hooks.
    struct lang_test_gen lists = {list_gen, n};
    src = lang_test_gen_src(&lists, 2 * n);
    lang_scan_open(scan, &test->base.ctx, &test->arena, &src, &table);
    lang_parser_open(parser, scan, &test->arena);
    CN_CHECK(lang_expr_parse(parser, &lang_test_ops, &hooks, &ast) == CN_OK);
    lang_parser_close(parser);
    lang_scan_close(scan);
}

CN_TEST(u_lang_expr_depth)
{
    static struct lang_test test;
    CN_CHECK(lang_test_start(&test) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, deep_body, &test));
    CN_CHECK(lang_test_stop(&test));
}
