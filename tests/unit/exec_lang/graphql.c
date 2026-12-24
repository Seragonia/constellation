/* u_exec_lang_graphql_*: GraphQL operations compiled by lang, planned by opt and run by exec over the store double. The
 * people graph is loaded by openCypher, and the schema is sent as a GraphQL SDL statement. */
#include "cn_test.h"
#include "exec_test.h"
#include "lang.h"
#include "opt.h"
#include "store_double.h"

enum : uint64_t { GRAPH = 1 };

struct statement {
    const char *text;
    const char *rows;
    cn_status status; /* the error the statement ends with */
};

static struct exec_test fixture;
static uint8_t fake_txn;
static const struct statement *statements;
static uint32_t n_statements;

static plan_ref last_plan; /* the physical plan of the last statement that reached exec, shown when it fails */

static cn_status plan_row(void *, const struct plan_explain_row *row)
{
    printf("  %*s%.*s\n", (int)(2 * row->depth), "", (int)row->op_name.len, (const char *)row->op_name.ptr);
    return CN_OK;
}

/* Compiles text in lang, plans it and runs it, with the rows as text in out. */
static cn_status query(cn_lang lang, const char *text, char *out, size_t cap)
{
    static struct lang_compile compile; // larger than a test frame may be
    cn_slice bytes = {(const uint8_t *)text, strlen(text)};
    struct base_src src = base_src_slice(&bytes);
    bool done = false;
    out[0] = 0;
    cn_status status = lang_compile_open(&compile, &fixture.ctx, lang, &src, nullptr);
    while (status == CN_OK && !done) {
        status = lang_compile_step(&compile, &done);
        plan_arena_unpin_all(&fixture.arena);
    }
    plan_ref logical = status == CN_OK ? lang_compile_result(&compile) : 0;
    lang_compile_close(&compile);
    CN_TRY(status);
    static const struct opt_costs costs = {100, 3221.225472, 2147.483648, 0.05, 0.2};
    struct opt opt = {0};
    struct opt_env env = {.txn = fixture.ctx.txn, .run = &fixture.ctx.run, .graph = GRAPH, .costs = &costs};
    status = opt_open(&opt, &fixture.arena, logical, &env);
    for (done = false; status == CN_OK && !done;) {
        status = opt_step(&opt, &done);
        plan_arena_unpin_all(&fixture.arena);
    }
    plan_ref physical = status == CN_OK ? opt_result(&opt) : 0;
    opt_close(&opt);
    CN_TRY(status);
    last_plan = physical;
    uint32_t batches = 0;
    return exec_test_rows(&fixture, physical, 40, out, cap, &batches);
}

/* Parameters and variables (in the order of their first appearance): 26, 'Ann', true, '100', null. */
static cn_status param_value(void *, uint32_t index, val_ref *out)
{
    if (index > 4) return CN_ERR_ARGUMENT;
    if (index == 0)
        *out = (val_ref){.tag = FMT_TAG_INTEGER, .u.i = 26};
    else if (index == 1)
        *out = (val_ref){.tag = FMT_TAG_STRING, .u.s = {(const uint8_t *)"Ann", 3}};
    else if (index == 2)
        *out = (val_ref){.tag = FMT_TAG_TRUE};
    else if (index == 3)
        *out = (val_ref){.tag = FMT_TAG_STRING, .u.s = {(const uint8_t *)"100", 3}};
    else
        *out = (val_ref){.tag = FMT_TAG_NULL};
    return CN_OK;
}

/* Ann 30 and Bob 25 are both P, Cid 35 is P and Q, and Dan is Q and has no age. Ann knows Bob (w 1), Bob knows Cid (w
 * 2), and Ann likes Cid. Nodes get ids from 100 and relationships from 500. */
static const char people[] = "CREATE (a:P {name: 'Ann', age: 30}), (b:P {name: 'Bob', age: 25}), "
                             "(c:P:Q {name: 'Cid', age: 35}), (d:Q {name: 'Dan'}), "
                             "(a)-[:K {w: 1}]->(b), (b)-[:K {w: 2}]->(c), (a)-[:L]->(c)";

/* The schema of the people graph: P, Q nodes; K, L relationships; id field is node id. No node is an R. */
static const char sdl[] = "interface N { name: String knows: [P] @relationship(type: \"K\") } union Any = P | Q | R "
                          "type P implements N @node(label: \"P\") { id: ID! @id name: String age: Int "
                          "knows: [P] @relationship(type: \"K\") likes: [Q] @relationship(type: \"L\") "
                          "kin: [N] @relationship(type: \"K\") near: [Any] @relationship(type: \"L\") } "
                          "type R implements N @node(label: \"R\") { name: String "
                          "knows: [P] @relationship(type: \"K\") } "
                          "type Q @node(label: \"Q\") { id: ID! @id name: String old: String @deprecated(reason: "
                          "\"use name\") } scalar Url @specifiedBy(url: \"https://u\")";

static void statements_body(void *, uint32_t, int *failed)
{
    static char got[1u << 12];
    sd_reset();
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    fixture.ctx.txn = (struct txn *)(void *)&fake_txn;
    fixture.ctx.param = param_value;
    CN_CHECK(query(CN_LANG_OPENCYPHER, people, got, sizeof got) == CN_OK && got[0] == 0);
    (void)query(CN_LANG_GRAPHQL, sdl, got, sizeof got);
    for (uint32_t i = 0; i < n_statements; i++) {
        fixture.base.error.message[0] = 0;
        last_plan = 0;
        cn_status status = query(CN_LANG_GRAPHQL, statements[i].text, got, sizeof got);
        if (status == statements[i].status && strcmp(got, statements[i].rows) == 0) continue;
        printf("  %s\n  status %u %s\n  rows %s\n  want %s\n", statements[i].text, status, fixture.base.error.message,
               got, statements[i].rows);
        if (last_plan != 0) (void)plan_explain(&fixture.arena, last_plan, 0, plan_row, nullptr);
        *failed = 1; // every statement reports
    }
    CN_CHECK(exec_test_close(&fixture));
}

static bool statements_run(const struct statement *list, uint32_t n)
{
    statements = list;
    n_statements = n;
    if (exec_test_start(&fixture, 0) != CN_OK) return false;
    bool ok = exec_test_run(&fixture, statements_body);
    exec_test_stop(&fixture);
    sd_reset();
    return ok;
}

#define S(text, rows) {text, rows, CN_OK}
#define RUN(list)     CN_CHECK(statements_run(list, sizeof list / sizeof list[0]))

CN_TEST(u_exec_lang_graphql_schema)
{
    static const struct statement list[] = {
        S(sdl, ""),
    };
    RUN(list);
}

CN_TEST(u_exec_lang_graphql_select)
{
    static const struct statement list[] = {
        S("{ p(orderBy: {name: ASC}) { name age } }", "{\"data\":{\"p\":[{\"name\":\"Ann\",\"age\":30},{\"name\":"
                                                      "\"Bob\",\"age\":25},{\"name\":\"Cid\",\"age\":35}]}};"),
        S("{ pById(id: \"100\") { name age } }", "{\"data\":{\"pById\":{\"name\":\"Ann\",\"age\":30}}};"),
        S("{ p(where: {name: {contains: \"o\"}}, orderBy: {name: ASC}) { name } }",
          "{\"data\":{\"p\":[{\"name\":\"Bob\"}]}};"),
        S("{ p(where: {name: {startsWith: \"C\"}}) { name } }", "{\"data\":{\"p\":[{\"name\":\"Cid\"}]}};"),
        S("{ p(where: {age: {gt: 26}}, orderBy: {age: DESC}) { name } }",
          "{\"data\":{\"p\":[{\"name\":\"Cid\"},{\"name\":\"Ann\"}]}};"),
        /* id is an ID, so it is written as a string. */
        S("{ q(where: {name: {eq: \"Dan\"}}) { id name } }", "{\"data\":{\"q\":[{\"id\":\"103\",\"name\":\"Dan\"}]}};"),
    };
    RUN(list);
}

CN_TEST(u_exec_lang_graphql_nested)
{
    static const struct statement list[] = {
        S("{ p(where: {name: {eq: \"Ann\"}}) { name knows { name } } }",
          "{\"data\":{\"p\":[{\"name\":\"Ann\",\"knows\":[{\"name\":\"Bob\"}]}]}};"),
        S("{ p(where: {name: {eq: \"Ann\"}}) { name likes { name } } }",
          "{\"data\":{\"p\":[{\"name\":\"Ann\",\"likes\":[{\"name\":\"Cid\"}]}]}};"),
    };
    RUN(list);
}

/* Ann knows Bob (25), Bob knows Cid (35), Cid nobody. Ann likes Cid, whose old is null. */
CN_TEST(u_exec_lang_graphql_filters)
{
    static const struct statement list[] = {
        S("{ p(where: {knows: {every: {}}}, orderBy: {name: ASC}) { name } }",
          "{\"data\":{\"p\":[{\"name\":\"Ann\"},{\"name\":\"Bob\"},{\"name\":\"Cid\"}]}};"),
        S("{ p(where: {knows: {every: {age: {gt: 30}}}}, orderBy: {name: ASC}) { name } }",
          "{\"data\":{\"p\":[{\"name\":\"Bob\"},{\"name\":\"Cid\"}]}};"),
        S("{ p(where: {likes: {every: {old: {eq: \"x\"}}}}, orderBy: {name: ASC}) { name } }",
          "{\"data\":{\"p\":[{\"name\":\"Bob\"},{\"name\":\"Cid\"}]}};"),
        S("{ p(where: {or: [{}, {name: {eq: \"Ann\"}}]}, orderBy: {name: ASC}) { name } }",
          "{\"data\":{\"p\":[{\"name\":\"Ann\"},{\"name\":\"Bob\"},{\"name\":\"Cid\"}]}};"),
        S("{ p(where: {not: {}}) { name } }", "{\"data\":{\"p\":[]}};"),
    };
    RUN(list);
}

/* A selection under a type condition is read on the nodes of that type only, and merged with the others of its key. */
CN_TEST(u_exec_lang_graphql_type_conditions)
{
    static const struct statement list[] = {
        S("{ p(where: {name: {eq: \"Ann\"}}) { kin { ... on P { name } name } } }",
          "{\"data\":{\"p\":[{\"kin\":[{\"name\":\"Bob\"}]}]}};"),
        S("{ p(where: {name: {eq: \"Ann\"}}) { kin { ... on P { knows { name } } knows { age } } } }",
          "{\"data\":{\"p\":[{\"kin\":[{\"knows\":[{\"name\":\"Cid\",\"age\":35}]}]}]}};"),
        S("{ p(where: {name: {eq: \"Ann\"}}) { kin { knows { name } ... on R { knows { age } } name } } }",
          "{\"data\":{\"p\":[{\"kin\":[{\"knows\":[{\"name\":\"Cid\"}],\"name\":\"Bob\"}]}]}};"),
        S("{ p(where: {name: {eq: \"Ann\"}}) { near { ... on R { ... on N { name } } } } }",
          "{\"data\":{\"p\":[{\"near\":[{}]}]}};"),
        S("{ p(where: {name: {eq: \"Ann\"}}) { near { ... on R { __typename } } } }",
          "{\"data\":{\"p\":[{\"near\":[{}]}]}};"),
        /* Cid is a P and a Q: the first member type is its type. */
        S("{ p(where: {name: {eq: \"Ann\"}}) { near { __typename ... on Q { name } ... on P { age } } } }",
          "{\"data\":{\"p\":[{\"near\":[{\"__typename\":\"P\",\"age\":35}]}]}};"),
    };
    RUN(list);
}

CN_TEST(u_exec_lang_graphql_pagination)
{
    static const struct statement list[] = {
        S("{ p(orderBy: {name: ASC}, first: 2, after: null) { name } }",
          "{\"data\":{\"p\":[{\"name\":\"Ann\"},{\"name\":\"Bob\"}]}};"),
        S("{ p(where: null, orderBy: {name: ASC}, first: null) { name } }",
          "{\"data\":{\"p\":[{\"name\":\"Ann\"},{\"name\":\"Bob\"},{\"name\":\"Cid\"}]}};"),
        S("{ p(orderBy: {name: ASC}, first: 2) { name } }",
          "{\"data\":{\"p\":[{\"name\":\"Ann\"},{\"name\":\"Bob\"}]}};"),
        S("{ p(orderBy: {name: ASC}, first: 0) { name } }", "{\"data\":{\"p\":[]}};"),
    };
    RUN(list);
}

CN_TEST(u_exec_lang_graphql_variables)
{
    static const struct statement list[] = {
        S("query($min: Int!, $who: String!) { p(where: {age: {gt: $min}, name: {ne: $who}}, orderBy: {name: ASC}) "
          "{ name } }",
          "{\"data\":{\"p\":[{\"name\":\"Cid\"}]}};"),
        S("query($min: Int!, $who: String!, $v: Boolean!, $id: ID!, $after: String) { pById(id: $id) { name age } "
          "p(where: {or: [{id: {in: [$id]}}, {age: {gt: $min}, name: {ne: $who}}]}, orderBy: {name: ASC}, "
          "after: $after) { name @include(if: $v) } }",
          "{\"data\":{\"pById\":{\"name\":\"Ann\",\"age\":30},\"p\":[{\"name\":\"Ann\"},{\"name\":\"Cid\"}]}};"),
    };
    RUN(list);
}

CN_TEST(u_exec_lang_graphql_directives)
{
    static const struct statement list[] = {
        S("{ p(where: {name: {eq: \"Ann\"}}) { name age @skip(if: true) } }",
          "{\"data\":{\"p\":[{\"name\":\"Ann\"}]}};"),
        S("query($min: Int!, $who: String!, $v: Boolean!) { p(where: {age: {gt: $min}, name: {ne: $who}}) "
          "{ name age @skip(if: $v) } }",
          "{\"data\":{\"p\":[{\"name\":\"Cid\"}]}};"),
        /* Both directives must keep a field. */
        S("{ p(where: {name: {eq: \"Ann\"}}) { name @skip(if: false) @include(if: false) age } }",
          "{\"data\":{\"p\":[{\"age\":30}]}};"),
    };
    RUN(list);
}

CN_TEST(u_exec_lang_graphql_fragments)
{
    static const struct statement list[] = {
        S("{ older: p(where: {age: {gt: 26}}, orderBy: {name: ASC}) { name } }",
          "{\"data\":{\"older\":[{\"name\":\"Ann\"},{\"name\":\"Cid\"}]}};"),
        S("query Q { p(where: {name: {eq: \"Bob\"}}) { ...F } } fragment F on P { name age }",
          "{\"data\":{\"p\":[{\"name\":\"Bob\",\"age\":25}]}};"),
    };
    RUN(list);
}

CN_TEST(u_exec_lang_graphql_introspection)
{
    static const struct statement list[] = {
        S("{ __type(name: \"P\") { name kind } }", "{\"data\":{\"__type\":{\"name\":\"P\",\"kind\":\"OBJECT\"}}};"),
        S("{ __schema { queryType { name } } }", "{\"data\":{\"__schema\":{\"queryType\":{\"name\":\"Query\"}}}};"),
        S("{ p(where: {name: {eq: \"Ann\"}}) { __typename } }", "{\"data\":{\"p\":[{\"__typename\":\"P\"}]}};"),
        S("{ __type(name: \"Nope\") { name } }", "{\"data\":{\"__type\":null}};"),
        S("{ __type(name: \"Q\") { fields { name } } }",
          "{\"data\":{\"__type\":{\"fields\":[{\"name\":\"id\"},{\"name\":\"name\"},{\"name\":\"_cursor\"}]}}};"),
        S("{ __type(name: \"Q\") { fields(includeDeprecated: true) { name isDeprecated deprecationReason } } }",
          "{\"data\":{\"__type\":{\"fields\":[{\"name\":\"id\",\"isDeprecated\":false,\"deprecationReason\":null},"
          "{\"name\":\"name\",\"isDeprecated\":false,\"deprecationReason\":null},{\"name\":\"old\","
          "\"isDeprecated\":true,\"deprecationReason\":\"use name\"},{\"name\":\"_cursor\",\"isDeprecated\":false,"
          "\"deprecationReason\":null}]}}};"),
        S("{ __type(name: \"Url\") { specifiedByURL } }",
          "{\"data\":{\"__type\":{\"specifiedByURL\":\"https://u\"}}};"),
    };
    RUN(list);
}

CN_TEST(u_exec_lang_graphql_mutation)
{
    static const struct statement list[] = {
        S("mutation { createP(input: {name: \"Eve\", age: 40}) { name } }",
          "{\"data\":{\"createP\":[{\"name\":\"Eve\"}]}};"),
    };
    RUN(list);
}
