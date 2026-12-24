/* The GraphQL parser: grammar coverage, tree shapes, turns, depth and the document checks. */
#include "graphql_test.h"

static void grammar_cov_body(void *arg, uint32_t, int *failed)
{
    struct plan_test *test = arg;
    static struct gql_test gql;
    for (uint32_t i = 0; i < GQL_GRAMMAR_COUNT; i++) {
        const struct lang_production *row = &gql_grammar[i];
        CN_CHECK(row->name != nullptr && row->ebnf != nullptr && row->accepted != nullptr && row->rejected != nullptr);
        cn_status status = gql_test_parse(&gql, test, row->accepted);
        gql_test_end(&gql);
        if (status != CN_OK) {
            printf("  %s accepted: status %u %s: %s\n", row->name, status, test->base.error.message, row->accepted);
            *failed = 1;
        }
        status = gql_test_parse(&gql, test, row->rejected);
        gql_test_end(&gql);
        if (status != CN_ERR_SYNTAX) {
            printf("  %s rejected: status %u: %s\n", row->name, status, row->rejected);
            *failed = 1;
        }
    }
}

CN_TEST(c_graphql_grammar_cov)
{
    struct plan_test test;
    CN_CHECK(plan_test_start(&test, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, grammar_cov_body, &test));
    CN_CHECK(plan_test_close(&test));
    plan_test_stop(&test);
}

struct shape_case {
    const char *text;
    const char *tree;
};

static const struct shape_case shape_cases[] = {
    {"{ a }", "Operation(SelectionSet(Field:a))"},
    {"query Q($v: [Int!]! = [1, -2], $w: S) @d { x: a(p: $v, q: {r: [true null RED -1.5e3]}) { ... on T { b } ...F } }",
     "Operation:Q(VariableDefinition:v(ListType!(NamedType:Int!) List(Int:1 Int:-2)) VariableDefinition:w(NamedType:S) "
     "Directive:d SelectionSet(Field:a[x](Argument:p(Variable:v) Argument:q(Object(ObjectField:r(List(Boolean:true "
     "Null:null Enum:RED Float:-1.5e3)))) SelectionSet(InlineFragment(NamedType:T SelectionSet(Field:b)) "
     "FragmentSpread:F))))"},
    {"fragment F on T @k { a }", "FragmentDefinition:F(NamedType:T Directive:k SelectionSet(Field:a))"},
    {"\"d\" type T implements I & J @k { \"e\" f(\"g\" a: Int = 1): [T] }",
     "ObjectType:T+desc(NamedType:I NamedType:J Directive:k FieldDefinition:f+desc(InputValue:a+desc(NamedType:Int "
     "Int:1) ListType(NamedType:T)))"},
    {"extend schema @d schema { query: Q } directive @r(a: Int) repeatable on FIELD | QUERY",
     "Schema+ext(Directive:d) Schema(RootOperation(NamedType:Q)) DirectiveDefinition:r(InputValue:a(NamedType:Int) "
     "Location:FIELD Location:QUERY)"},
    {"union U = A | B enum E { X Y } input In { a: Int } scalar L",
     "Union:U(NamedType:A NamedType:B) EnumType:E(EnumValue:X EnumValue:Y) Input:In(InputValue:a(NamedType:Int)) "
     "Scalar:L"},
    // Keywords are names wherever a name is expected.
    {"{ query: type(on: fragment) { null } }", "Operation(SelectionSet(Field:type[query](Argument:on(Enum:fragment) "
                                               "SelectionSet(Field:null))))"},
};

static void shapes_body(void *arg, uint32_t, int *failed)
{
    struct plan_test *test = arg;
    static char tree[4096];
    for (size_t i = 0; i < sizeof shape_cases / sizeof shape_cases[0]; i++) {
        static struct gql_test gql;
        cn_status status = gql_test_parse(&gql, test, shape_cases[i].text);
        bool ok = status == CN_OK && gql_test_tree(&gql, tree, sizeof tree);
        gql_test_end(&gql);
        if (!ok || strcmp(tree, shape_cases[i].tree) != 0) {
            printf("  case %zu status %u %s\n  got:  %s\n  want: %s\n", i, status, test->base.error.message, tree,
                   shape_cases[i].tree);
            *failed = 1;
        }
    }
}

CN_TEST(u_graphql_parse_shapes)
{
    struct plan_test test;
    CN_CHECK(plan_test_start(&test, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, shapes_body, &test));
    CN_CHECK(plan_test_close(&test));
    plan_test_stop(&test);
}

struct error_case {
    const char *text;
    uint64_t position;
    const char *message;
};

static const struct error_case error_cases[] = {
    {"{ a(x: - 1) }", 9, "expected a number right after '-'"},
    {"query($v: Int = $w) { a }", 16, "a variable cannot appear in a constant value"},
    {"{ a @k(x: 1) }\nextend type T", 15, "the extension adds nothing"},
    {"\"d\" extend type T { a: Int }", 4, "expected a definition"},
    {"\"d\" { a }", 4, "expected a definition"},
    {"type T { \"d\" }", 13, "a description must be followed by a definition"},
    {"{ a }}", 5, "expected a definition"},
    {"{ a(x: .5) }", 7, "unexpected character"},
    {"{ a(x: 01) }", 7, "invalid number literal"},
    {"{ a(x: 1.) }", 7, "invalid number literal"},
    {"{ a(x: \"\\'\") }", 8, "invalid escape sequence"},
};

static void errors_body(void *arg, uint32_t, int *failed)
{
    struct plan_test *test = arg;
    for (size_t i = 0; i < sizeof error_cases / sizeof error_cases[0]; i++) {
        static struct gql_test gql;
        cn_status status = gql_test_parse(&gql, test, error_cases[i].text);
        gql_test_end(&gql);
        const struct base_error *err = &test->base.error;
        if (status != CN_ERR_SYNTAX || err->position != error_cases[i].position ||
            strstr(err->message, error_cases[i].message) == nullptr || err->phase != CN_PHASE_COMPILE) {
            printf("  case %zu: status %u at %llu: %s\n", i, status, (unsigned long long)err->position, err->message);
            *failed = 1;
        }
    }
}

CN_TEST(u_graphql_parse_errors)
{
    struct plan_test test;
    CN_CHECK(plan_test_start(&test, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, errors_body, &test));
    CN_CHECK(plan_test_close(&test));
    plan_test_stop(&test);
}

/* A document cut into one-token turns gives the same tree, and 200,000 nested selection sets parse in linear turns with
 * no recursion. */
static void turns_body(void *arg, uint32_t, int *failed)
{
    struct plan_test *test = arg;
    static char whole[4096], cut[4096];
    static struct gql_test gql;
    const char *text = shape_cases[1].text;
    CN_CHECK(gql_test_parse(&gql, test, text) == CN_OK && gql_test_tree(&gql, whole, sizeof whole));
    gql_test_end(&gql);
    CN_CHECK(gql_test_parse_n(&gql, test, text, strlen(text), 1) == CN_OK && gql_test_tree(&gql, cut, sizeof cut));
    gql_test_end(&gql);
    CN_CHECK(strcmp(whole, cut) == 0 && gql.turns > 50);

    enum : uint32_t { DEPTH = 200000 };
    static char deep[DEPTH * 5 + 8];
    size_t len = 0;
    for (uint32_t i = 0; i < DEPTH; i++, len += 4)
        deep[len] = '{', deep[len + 1] = ' ', deep[len + 2] = 'a', deep[len + 3] = ' ';
    deep[len++] = '{';
    deep[len++] = 'b';
    memset(deep + len, '}', DEPTH + 1);
    len += DEPTH + 1;
    cn_status status = gql_test_parse_n(&gql, test, deep, len, 256);
    if (status != CN_OK)
        printf("  deep: status %u at %llu: %s\n", status, (unsigned long long)test->base.error.position,
               test->base.error.message);
    CN_CHECK(status == CN_OK);
    // Each level is roughly four parser steps (the turns grow with the text, not with the square of the text).
    CN_CHECK(gql.turns < DEPTH * 5 / 256 + 10);
    gql_test_end(&gql);
}

CN_TEST(u_graphql_parse_turns)
{
    struct plan_test test;
    CN_CHECK(plan_test_start(&test, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, turns_body, &test));
    CN_CHECK(plan_test_close(&test));
    plan_test_stop(&test);
}

static cn_status select_named(struct gql_test *gql, const char *name, plan_ref *operation)
{
    struct gql_names names = {.arena = &gql->test->arena, .run = &gql->test->base.ctx};
    const cn_slice bytes = {(const uint8_t *)name, strlen(name)};
    const struct base_src src = base_src_slice(&bytes);
    return gql_operation_select(&names, &gql->parser, &src, operation);
}

static void kinds_body(void *arg, uint32_t, int *failed)
{
    struct plan_test *test = arg;
    static struct gql_test gql;
    uint8_t kind = 0;
    plan_ref operation = 0;
    struct gql_node node;

    CN_CHECK(gql_test_parse(&gql, test, "type T { a: Int } scalar S") == CN_OK);
    CN_CHECK(gql_doc_classify(&gql.parser, &kind) == CN_OK && kind == GQL_DOC_TYPE_SYSTEM);
    gql_test_end(&gql);

    CN_CHECK(gql_test_parse(&gql, test, "type T { a: Int } { a }") == CN_OK);
    CN_CHECK(gql_doc_classify(&gql.parser, &kind) == CN_ERR_SEMANTIC && test->base.error.position == 18);
    gql_test_end(&gql);

    CN_CHECK(gql_test_parse(&gql, test, "query A { a } subscription S { b }") == CN_OK);
    CN_CHECK(gql_doc_classify(&gql.parser, &kind) == CN_ERR_UNSUPPORTED && test->base.error.position == 14);
    CN_CHECK(strstr(test->base.error.message, "subscriptions") != nullptr);
    gql_test_end(&gql);

    CN_CHECK(gql_test_parse(&gql, test, "query A { a } query AB { b } fragment F on T { c }") == CN_OK);
    CN_CHECK(gql_doc_classify(&gql.parser, &kind) == CN_OK && kind == GQL_DOC_EXECUTABLE);
    CN_CHECK(select_named(&gql, "AB", &operation) == CN_OK && operation != 0);
    CN_CHECK(gql_node_get(&test->arena, operation, &node) == CN_OK && node.name.offset == 20);
    CN_CHECK(select_named(&gql, "A", &operation) == CN_OK);
    CN_CHECK(gql_node_get(&test->arena, operation, &node) == CN_OK && node.name.offset == 6);
    CN_CHECK(select_named(&gql, "B", &operation) == CN_ERR_SEMANTIC && operation == 0);
    CN_CHECK(select_named(&gql, "", &operation) == CN_OK && operation == 0);
    gql_test_end(&gql);

    CN_CHECK(gql_test_parse(&gql, test, "{ a } fragment F on T { c }") == CN_OK);
    CN_CHECK(select_named(&gql, "", &operation) == CN_OK && operation != 0);
    gql_test_end(&gql);

    // Names are unique and an anonymous operation stands alone even if another operation is chosen.
    CN_CHECK(gql_test_parse(&gql, test, "query A { a } query A { b }") == CN_OK);
    CN_CHECK(select_named(&gql, "A", &operation) == CN_ERR_SEMANTIC);
    CN_CHECK(strstr(test->base.error.message, "There can be only one operation named \"A\".") != nullptr);
    gql_test_end(&gql);
    CN_CHECK(gql_test_parse(&gql, test, "{ a } query B { b }") == CN_OK);
    CN_CHECK(select_named(&gql, "B", &operation) == CN_ERR_SEMANTIC);
    CN_CHECK(strstr(test->base.error.message, "This anonymous operation must be the only defined operation.") !=
             nullptr);
    gql_test_end(&gql);
    CN_CHECK(gql_test_parse(&gql, test, "query { a } query { b }") == CN_OK);
    CN_CHECK(select_named(&gql, "", &operation) == CN_ERR_SEMANTIC);
    CN_CHECK(strstr(test->base.error.message, "anonymous operation must be the only") != nullptr);
    gql_test_end(&gql);
}

CN_TEST(u_graphql_document_kinds)
{
    struct plan_test test;
    CN_CHECK(plan_test_start(&test, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, kinds_body, &test));
    CN_CHECK(plan_test_close(&test));
    plan_test_stop(&test);
}
