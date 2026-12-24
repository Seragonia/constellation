/* c_gql_grammar_cov: the accepted program of every production compiles, and its rejected one fails with 42000 or 0A000.
 * c_gql_samples: every program of the openGQL samples compiles, or is refused by a feature id with 0A000. u_gql_shapes:
 * the plan of each GQL statement that has no counterpart among the openCypher plans. u_gql_refusals: each refused
 * feature fails with 0A000 and names its feature id. x_gql_features: one accepted and one rejected program per
 * supported feature id. */
#include "cn_test.h"
#include "exec.h"
#include "gq_internal.h"
#include "plan_test.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Compiles text as GQL with no transaction (the default graph). *root is the plan on success. */
static cn_status compile(struct plan_test *test, const struct exec_funcs *funcs, const char *text, size_t len,
                         plan_ref *root)
{
    static struct lang_compile comp; // holds the scanner and parser, larger than a test frame may be
    struct exec_ctx ctx = {.run = test->base.ctx, .arena = &test->arena, .funcs = funcs};
    cn_slice bytes = {(const uint8_t *)text, len};
    struct base_src src = base_src_slice(&bytes);
    test->base.error = (struct base_error){0};
    cn_status status = exec_lobs_open(&ctx.lobs, &test->base.ctx);
    if (status == CN_OK) status = lang_compile_open(&comp, &ctx, CN_LANG_GQL, &src, nullptr);
    bool done = false;
    while (status == CN_OK && !done) {
        status = lang_compile_step(&comp, &done);
        plan_arena_unpin_all(&test->arena);
    }
    *root = status == CN_OK ? lang_compile_result(&comp) : 0;
    lang_compile_close(&comp);
    if (ctx.lobs != nullptr) exec_lobs_close(ctx.lobs);
    return status;
}

static const char *code_of(const struct plan_test *test)
{
    return test->base.error.language_code;
}

static bool accepted(struct plan_test *test, const struct exec_funcs *funcs, const char *text)
{
    plan_ref root = 0;
    cn_status status = compile(test, funcs, text, strlen(text), &root);
    if (status == CN_OK) return true;
    printf("  accept %s: %u %s %s\n", text, status, code_of(test), test->base.error.message);
    return false;
}

/* Whether text fails, with 42000 for a statement that does not compile or 0A000 for a refused feature. */
static bool rejected(struct plan_test *test, const struct exec_funcs *funcs, const char *text)
{
    plan_ref root = 0;
    cn_status status = compile(test, funcs, text, strlen(text), &root);
    bool coded = strcmp(code_of(test), "42000") == 0 || strcmp(code_of(test), "0A000") == 0;
    if (status != CN_OK && coded) return true;
    printf("  reject %s: %u %s\n", text, status, code_of(test));
    return false;
}

static bool refused(struct plan_test *test, const struct exec_funcs *funcs, const char *text, const char *feature)
{
    plan_ref root = 0;
    cn_status status = compile(test, funcs, text, strlen(text), &root);
    if (status == CN_ERR_UNSUPPORTED && strcmp(code_of(test), "0A000") == 0 &&
        strstr(test->base.error.message, feature) != nullptr)
        return true;
    printf("  refuse %s: %u %s %s\n", text, status, code_of(test), test->base.error.message);
    return false;
}

static bool shape(struct plan_test *test, const struct exec_funcs *funcs, const char *text, const char *want)
{
    plan_ref root = 0;
    cn_status status = compile(test, funcs, text, strlen(text), &root);
    if (status != CN_OK) {
        printf("  %s: %u %s\n", text, status, test->base.error.message);
        return false;
    }
    if (plan_test_shape_is(test, root, want)) return true;
    printf("  for %s\n", text);
    return false;
}

typedef void body_fn(struct plan_test *test, const struct exec_funcs *funcs, int *failed);

struct run {
    struct plan_test test;
    body_fn *body;
};

static void run_body(void *arg, uint32_t, int *failed)
{
    struct run *run = arg;
    struct exec_funcs *funcs = nullptr;
    if (exec_funcs_open(&funcs, run->test.base.ctx.runtime, run->test.base.ctx.account) != CN_OK) {
        *failed = 1;
        return;
    }
    run->body(&run->test, funcs, failed);
    exec_funcs_close(funcs);
}

static bool run_on_worker(body_fn *body)
{
    static struct run run;
    run.body = body;
    if (plan_test_start(&run.test, 0) != CN_OK) return false;
    bool ok = buf_test_run(&run.test.base.base, 1, run_body, &run);
    ok = plan_test_close(&run.test) && ok;
    plan_test_stop(&run.test);
    return ok;
}

static void grammar_body(struct plan_test *test, const struct exec_funcs *funcs, int *failed)
{
    for (uint32_t i = 0; i < GQ_PRODUCTION_COUNT; i++) {
        const struct lang_production *row = &gq_grammar[i];
        if (!accepted(test, funcs, row->accepted) || !rejected(test, funcs, row->rejected)) {
            printf("  production %s\n", row->name);
            *failed = 1;
        }
    }
}

CN_TEST(c_gql_grammar_cov)
{
    CN_CHECK(run_on_worker(grammar_body));
}

/* The programs of a sample file, which are separated by blank lines. */
static void sample_programs(struct plan_test *test, const struct exec_funcs *funcs, const char *path, char *text,
                            uint32_t *programs, int *failed)
{
    char *start = text;
    while (*start != '\0') {
        char *end = strstr(start, "\n\n");
        char *next = end == nullptr ? start + strlen(start) : end + 2;
        size_t len = end == nullptr ? strlen(start) : (size_t)(end - start);
        while (len > 0 && (start[len - 1] == '\n' || start[len - 1] == '\r')) len--;
        if (len > 0) {
            plan_ref root = 0;
            cn_status status = compile(test, funcs, start, len, &root);
            bool ok = status == CN_OK || (status == CN_ERR_UNSUPPORTED && strcmp(code_of(test), "0A000") == 0);
            if (!ok) {
                printf("  %s: %.*s: %u %s\n", path, (int)len, start, status, test->base.error.message);
                *failed = 1;
            }
            (*programs)++;
        }
        start = next;
        while (*start == '\n' || *start == '\r') start++;
    }
}

static void samples_body(struct plan_test *test, const struct exec_funcs *funcs, int *failed)
{
    static const char *const files[] = {
        "create_closed_graph_from_graph_type_(double_colon).gql",
        "create_closed_graph_from_graph_type_(lexical).gql",
        "create_closed_graph_from_nested_graph_type_(double_colon).gql",
        "create_graph.gql",
        "create_schema.gql",
        "insert_statement.gql",
        "match_and_insert_example.gql",
        "match_with_exists_predicate_(match_block_statement_in_braces).gql",
        "match_with_exists_predicate_(match_block_statement_in_parentheses).gql",
        "match_with_exists_predicate_(nested_match_statement).gql",
        "session_set_graph_to_current_graph.gql",
        "session_set_graph_to_current_property_graph.gql",
        "session_set_property_as_value.gql",
        "session_set_time_zone.gql",
    };
    static char text[8192];
    uint32_t programs = 0;
    for (size_t i = 0; i < sizeof files / sizeof files[0]; i++) {
        char path[512];
        snprintf(path, sizeof path, "%s/%s", CN_GQL_SAMPLES, files[i]);
        FILE *file = fopen(path, "rb");
        if (file == nullptr) {
            printf("  missing %s\n", path);
            *failed = 1;
            continue;
        }
        size_t n = fread(text, 1, sizeof text - 1, file);
        fclose(file);
        size_t kept = 0;
        for (size_t at = 0; at < n; at++) // the samples end their lines with CR LF
            if (text[at] != '\r') text[kept++] = text[at];
        text[kept] = '\0';
        sample_programs(test, funcs, files[i], text, &programs, failed);
    }
    if (programs != 21) {
        printf("  %u sample programs, not 21\n", programs);
        *failed = 1;
    }
}

CN_TEST(c_gql_samples)
{
    CN_CHECK(run_on_worker(samples_body));
}

static void shapes_body(struct plan_test *test, const struct exec_funcs *funcs, int *failed)
{
    static const struct {
        const char *text, *want;
    } shapes[] = {
        // The catalog statements: each Catalog is above the one before it, under a Result with no row.
        {"CREATE GRAPH g ANY DROP GRAPH IF EXISTS h", "0Result 1Catalog 2Catalog"},
        // Session and transaction commands alone: no row.
        {"SESSION SET GRAPH CURRENT_GRAPH", "0Values"},
        {"START TRANSACTION READ ONLY", "0Values"},
        // EXCEPT DISTINCT: both branches are marked and counted per row, and only the rows of the first are kept.
        {"FOR x IN [1, 2] RETURN x EXCEPT FOR x IN [2] RETURN x",
         "0Result 1Project 2Filter 3Aggregate 4Union 5Project 6Project 7Unwind 8Argument 5Project 6Project 7Unwind "
         "8Argument"},
        // INTERSECT ALL: as many copies as the side with fewer has.
        {"FOR x IN [1, 1] RETURN x INTERSECT ALL FOR x IN [1] RETURN x",
         "0Result 1Project 2Unwind 3Project 4Aggregate 5Union 6Project 7Project 8Unwind 9Argument 6Project 7Project "
         "8Unwind 9Argument"},
        // REPEATABLE ELEMENTS keeps no relationship uniqueness.
        {"MATCH REPEATABLE ELEMENTS (a)-[r]->(b)-[s]->(c) RETURN c", "0Result 1Project 2Expand 3Expand 4Scan"},
        {"MATCH (a)-[r]->(b)-[s]->(c) RETURN c", "0Result 1Project 2UniqueRels 3Expand 4Expand 5Scan"},
        // FILTER and LET are a Filter and a Project. FINISH returns no row.
        {"FOR x IN [1, 2] FILTER x > 1 LET y = x + 1 RETURN y",
         "0Result 1Project 2Project 3Project 4Filter 5Project 6Unwind 7Argument"},
        {"MATCH (n) FINISH", "0Result 1Scan"},
    };
    for (size_t i = 0; i < sizeof shapes / sizeof shapes[0]; i++)
        if (!shape(test, funcs, shapes[i].text, shapes[i].want)) *failed = 1;
}

CN_TEST(u_gql_shapes)
{
    CN_CHECK(run_on_worker(shapes_body));
}

static void refusals_body(struct plan_test *test, const struct exec_funcs *funcs, int *failed)
{
    static const struct {
        const char *text, *feature;
    } refusals[] = {
        {"RETURN 1 AS x OTHERWISE RETURN 2 AS x", "GQ02"},
        {"FOR x IN [1] WITH ORDINALITY i RETURN x", "GQ11"},
        {"FOR x IN [1] WITH OFFSET i RETURN x", "GQ24"},
        {"MATCH (a)~[e]~(b) RETURN e", "GH02"},
        {"CREATE SCHEMA /s", "GC01"},
        {"CREATE GRAPH g ::t", "GG02"},
        {"CREATE GRAPH g { (:A) }", "GG03"},
        {"CREATE GRAPH g ANY AS COPY OF h", "GG05"},
        {"SESSION SET TIME ZONE 'utc'", "GS15"},
        {"SESSION SET VALUE $p = 1", "GS03"},
    };
    for (size_t i = 0; i < sizeof refusals / sizeof refusals[0]; i++)
        if (!refused(test, funcs, refusals[i].text, refusals[i].feature)) *failed = 1;
    // A statement that doesn't compile is 42000.
    if (!rejected(test, funcs, "MATCH (n RETURN n") || strcmp(code_of(test), "42000") != 0) *failed = 1;
}

CN_TEST(u_gql_refusals)
{
    CN_CHECK(run_on_worker(refusals_body));
}

/* Forms of the standard's grammar: doubled quotes, \U with six digits, words that are not reserved here, and statements
 * that it does not allow. */
static void forms_body(struct plan_test *test, const struct exec_funcs *funcs, int *failed)
{
    static const char *const accepts[] = {
        "RETURN 'it''s' AS s",
        "RETURN \"say \"\"hi\"\"\" AS s",
        "RETURN '\\U01F600AB' AS s",
        "RETURN 1 = 1 IS TRUE AS b",
        "RETURN NOT 1 = 2 IS TRUE AS b",
        "RETURN true OR false AND false AS b",
        "RETURN 5-3 AS n",
        "RETURN 'a' || 'b' || 'c' AS s",
        "MATCH (edge) RETURN edge",
        "MATCH DIFFERENT EDGES (a)-[e]->(b) RETURN e",
    };
    static const char *const rejects[] = {
        "RETURN 0X1F AS n", "RETURN '\\U1F600' AS s", "MATCH (n)", "MATCH (TEMP n) RETURN n", "RETURN NO BINDINGS",
    };
    for (size_t i = 0; i < sizeof accepts / sizeof accepts[0]; i++)
        if (!accepted(test, funcs, accepts[i])) *failed = 1;
    for (size_t i = 0; i < sizeof rejects / sizeof rejects[0]; i++)
        if (!rejected(test, funcs, rejects[i])) *failed = 1;
    if (!refused(test, funcs, "CREATE GRAPH TYPE t AS { }", "GG02")) *failed = 1;
    if (!refused(test, funcs, "USE /a/b MATCH (n) RETURN n", "GC01")) *failed = 1;
}

CN_TEST(u_gql_forms)
{
    CN_CHECK(run_on_worker(forms_body));
}

static void features_body(struct plan_test *test, const struct exec_funcs *funcs, int *failed)
{
    static const struct {
        const char *id, *accept, *reject;
    } features[] = {
        {"GB02", "RETURN 1 AS x -- a comment", "RETURN 1 AS x - - a comment"},
        {"GB03", "RETURN 1 AS x // a comment", "RETURN 1 AS x / / a comment"},
        {"GC04", "CREATE GRAPH g ANY", "CREATE GRAPH ANY"},
        {"GD01", "INSERT (:A)-[:R]->(:B)", "INSERT (:A)-[:R]-(:B)"},
        {"GD02", "MATCH (n) SET n:L REMOVE n:M", "MATCH (n) SET n:"},
        {"GG01", "CREATE GRAPH g ANY PROPERTY GRAPH", "CREATE GRAPH g ANY PROPERTY"},
        {"GG04", "CREATE GRAPH g LIKE h", "CREATE GRAPH g LIKE"},
        {"G002", "MATCH DIFFERENT EDGES (a)-[e]->(b) RETURN e", "MATCH DIFFERENT (a)-[e]->(b) RETURN e"},
        {"G003", "MATCH REPEATABLE ELEMENTS (a)-[e]->(b) RETURN e", "MATCH REPEATABLE ELEMENT (a) BINDING RETURN a"},
        {"G004", "MATCH p = (a)-[]->(b) RETURN p", "MATCH p = RETURN p"},
        {"G010", "MATCH ANY WALK (a)-[]->{1,2}(b) RETURN b", "MATCH WALK WALK (a)-[]->{1,2}(b) RETURN b"},
        {"G011", "MATCH TRAIL (a)-[]->+(b) RETURN b", "MATCH TRAIL TRAIL (a)-[]->+(b) RETURN b"},
        {"G012", "MATCH SIMPLE (a)-[]->+(b) RETURN b", "MATCH SIMPLE TRAIL (a)-[]->+(b) RETURN b"},
        {"G013", "MATCH ACYCLIC (a)-[]->+(b) RETURN b", "MATCH ACYCLIC SIMPLE (a)-[]->+(b) RETURN b"},
        {"G014", "MATCH TRAIL PATH (a)-[]->+(b) RETURN b", "MATCH PATH PATH (a)-[]->+(b) RETURN b"},
        {"G015", "MATCH ALL (a)-[]->+(b) RETURN b", "MATCH ALL ALL (a)-[]->+(b) RETURN b"},
        {"G016", "MATCH ANY (a)-[]->+(b) RETURN b", "MATCH ANY ANY (a)-[]->+(b) RETURN b"},
        {"G017", "MATCH ALL SHORTEST (a)-[]->+(b) RETURN b", "MATCH ALL SHORTEST SHORTEST (a)-[]->+(b) RETURN b"},
        {"G018", "MATCH ANY SHORTEST (a)-[]->+(b) RETURN b", "MATCH ANY SHORTEST 2 (a)-[]->+(b) RETURN b"},
        {"G019", "MATCH SHORTEST 2 (a)-[]->+(b) RETURN b", "MATCH SHORTEST -2 (a)-[]->+(b) RETURN b"},
        {"G020", "MATCH SHORTEST 2 GROUPS (a)-[]->+(b) RETURN b", "MATCH SHORTEST GROUPS 2 (a)-[]->+(b) RETURN b"},
        {"G035", "MATCH (a) ((x)-[]->(y)){1,3} (b) RETURN b", "MATCH (a) ((x)-[]->(y)){3,1} (b) RETURN b"},
        {"G036", "MATCH (a)-[]->{2}(b) RETURN b", "MATCH (a)-[]->{}(b) RETURN b"},
        {"G037", "MATCH (a)-[]->?(b) RETURN b", "MATCH (a)-[]->? ?(b) RETURN b"},
        {"G043", "MATCH (a)<-[e]->(b) RETURN e", "MATCH (a)<-[e](b) RETURN e"},
        {"G044", "MATCH (a)->(b)<-(c)-(d) RETURN d", "MATCH (a)->->(b) RETURN b"},
        {"G074", "MATCH (n:%) RETURN n", "MATCH (n:%%) RETURN n"},
        {"GQ01", "USE CURRENT_GRAPH MATCH (n) RETURN n", "USE MATCH (n) RETURN n"},
        {"GQ03", "RETURN 1 AS x UNION RETURN 2 AS x", "RETURN 1 AS x UNION"},
        {"GQ04", "RETURN 1 AS x EXCEPT RETURN 2 AS x", "RETURN 1 AS x EXCEPT RETURN 2 AS x UNION RETURN 3 AS x"},
        {"GQ05", "RETURN 1 AS x EXCEPT ALL RETURN 2 AS x", "RETURN 1 AS x EXCEPT ALL ALL RETURN 2 AS x"},
        {"GQ06", "RETURN 1 AS x INTERSECT RETURN 2 AS x", "RETURN 1 AS x INTERSECT RETURN 2 AS y"},
        {"GQ07", "RETURN 1 AS x INTERSECT ALL RETURN 2 AS x", "RETURN 1 AS x INTERSECT DISTINCT ALL RETURN 2 AS x"},
        {"GQ08", "MATCH (n) FILTER n.x > 1 RETURN n", "MATCH (n) FILTER count(*) > 1 RETURN n"},
        {"GQ09", "LET x = 1 RETURN x", "LET x = count(*) RETURN x"},
        {"GQ10", "FOR x IN [1, 2] RETURN x", "FOR x IN RETURN x"},
        {"GQ12", "FOR x IN [1, 2] RETURN x OFFSET 1", "FOR x IN [1, 2] RETURN x OFFSET"},
        {"GQ13", "FOR x IN [1, 2] RETURN x LIMIT 1", "FOR x IN [1, 2] RETURN x LIMIT"},
        {"GQ15", "FOR x IN [1, 2] RETURN x, count(*) AS c GROUP BY x", "FOR x IN [1] RETURN x GROUP BY"},
        {"GQ15", "MATCH (n) RETURN n, n.a AS a, 1 AS o, count(*) AS c GROUP BY n",
         "MATCH (n) RETURN n.a AS a, n.b AS b, count(*) AS c GROUP BY a"},
        {"GQ15", "RETURN count(*) AS c, 1 AS o GROUP BY ()", "FOR x IN [1] RETURN x GROUP BY ()"},
        {"GQ15", "FOR x IN [1] RETURN x GROUP BY x", "FOR x IN [1] RETURN x, count(*) AS c GROUP BY c"},
        {"GQ20", "RETURN 1 AS x NEXT RETURN x + 1 AS y", "RETURN 1 AS x NEXT NEXT RETURN x"},
        {"GT01", "START TRANSACTION MATCH (n) RETURN n COMMIT", "START TRANSACTION COMMIT ROLLBACK"},
        {"GT02", "START TRANSACTION READ WRITE", "START TRANSACTION READ"},
        {"GS16", "SESSION RESET ALL CHARACTERISTICS", "SESSION RESET ALL"},
        {"GE07", "RETURN true XOR false AS x", "RETURN true XOR AS x"},
        {"GF12", "RETURN cardinality([1, 2]) AS n", "RETURN cardinality() AS n"},
        {"GF13", "RETURN char_length('ab') AS n, path_length(null) AS p, stddev_samp(1) AS s",
         "RETURN char_length() AS n"},
        {"GL01", "RETURN 0x1F AS n", "RETURN 0xG AS n"},
        {"GL01", "RETURN 0x1F AS n", "RETURN 0X1F AS n"},
        {"GL02", "RETURN 0o17 AS n", "RETURN 0o8 AS n"},
        {"GL02", "RETURN 0o17 AS n", "RETURN 0O17 AS n"},
    };
    for (size_t i = 0; i < sizeof features / sizeof features[0]; i++) {
        if (!accepted(test, funcs, features[i].accept) || !rejected(test, funcs, features[i].reject)) {
            printf("  feature %s\n", features[i].id);
            *failed = 1;
        }
    }
}

CN_TEST(x_gql_features)
{
    CN_CHECK(run_on_worker(features_body));
}
