/* How much of its stack a worker has used after statements of every language and kind of operator, and after statements
 * and values nested deeper than the stack is long. */
#include "engine_test.h"

#include "api_internal.h"

enum : uint32_t {
    STACK_LIMIT = MEM_STACK_BYTES / 4 * 3,
    // A frame has 4,096 bytes at most and ends with a return address, so this many zero bytes lie below the last one.
    UNTOUCHED = 16384,
};

/* The bytes from this turn's frame down to the last one that is not zero: a worker's stack starts as zero pages, and a
 * runtime with one worker runs every turn on the same one. */
[[clang::no_sanitize("address")]] static enum sch_turn_result measure_turn(void *state, struct sch_wait_desc *,
                                                                           cn_status *status)
{
    uint32_t *used = state;
    const uint64_t local = 0;
    const uintptr_t top = (uintptr_t)&local;
    *used = 0;
    for (uint32_t at = 0; at < STACK_LIMIT + UNTOUCHED && at - *used < UNTOUCHED; at += sizeof(uint64_t))
        if (*(const volatile uint64_t *)(top - at) != 0) *used = at;
    *status = CN_OK;
    return SCH_DONE;
}

static uint32_t stack_used(void)
{
    struct api_runtime *runtime = nullptr;
    uint32_t used = 0;
    if (api_enter(&runtime) != CN_OK) return STACK_LIMIT;
    const cn_status status = api_task_run(runtime->sch, measure_turn, &used);
    api_leave();
    return status == CN_OK ? used : STACK_LIMIT;
}

static bool runs(cn_conn conn, uint32_t lang, const char *text)
{
    cn_stmt stmt;
    cn_result result;
    cn_batch batch;
    cn_error error;
    cn_status status = cn_prepare(conn, lang, text, strlen(text), 0, &stmt, &error);
    if (status == CN_OK) {
        status = cn_execute(stmt, &result, &error);
        if (status == CN_OK) {
            while ((status = cn_result_next(result, &batch, &error)) == CN_OK) cn_batch_release(batch);
            cn_result_close(result);
        }
        cn_stmt_close(stmt);
    }
    if (status != CN_EOF) printf("  %s: %s\n", text, cn_error_message(&error));
    return status == CN_EOF;
}

CN_TEST(u_api_stack_high_water)
{
    static const struct {
        uint32_t lang;
        const char *text;
    } statements[] = {
        {CN_LANG_OPENCYPHER, "UNWIND range(1, 1000) AS i CREATE (:N {i: i, k: i % 100, s: 'name ' + toString(i), "
                             "l: [i, i + 1], v: vector([toFloat(i), 1.0, 2.0])})"},
        {CN_LANG_OPENCYPHER, "CREATE INDEX FOR (n:N) ON (n.i)"},
        {CN_LANG_OPENCYPHER, "CREATE FULLTEXT INDEX names FOR (n:N) ON EACH [n.s]"},
        {CN_LANG_OPENCYPHER, "MATCH (a:N), (b:N {i: a.i + 1}) CREATE (a)-[:R {w: a.i * 0.5}]->(b)"},
        {CN_LANG_OPENCYPHER, "MATCH (n:N) RETURN n.s, n.l, properties(n) ORDER BY n.s DESC, n.k"},
        {CN_LANG_OPENCYPHER, "MATCH (n:N) RETURN n.k, count(DISTINCT n.s), collect(n.s), avg(n.i), stDev(n.i)"},
        {CN_LANG_OPENCYPHER, "MATCH (a:N) MATCH (b:N) WHERE a.i = b.k AND a.s < b.s RETURN DISTINCT a.s, b.l"},
        {CN_LANG_OPENCYPHER, "MATCH p = (a:N {i: 1})-[:R*1..12]->(b) RETURN p, [x IN nodes(p) WHERE x.i > 2 | x.s]"},
        {CN_LANG_OPENCYPHER, "MATCH p = shortestPath((a:N {i: 1})-[:R*]->(b:N {i: 20})) RETURN length(p)"},
        {CN_LANG_OPENCYPHER, "MATCH (n:N) WHERE EXISTS { MATCH (n)-->(m) WHERE m.k = 7 } OR n.s =~ '.*9{2,}' "
                             "RETURN count(*), max(reduce(t = 0, x IN range(1, 9) | t + x * n.i))"},
        {CN_LANG_OPENCYPHER, "UNWIND range(1, 300) AS i MERGE (n:N {i: i * 100}) ON CREATE SET n.k = -1 "
                             "ON MATCH SET n.s = reverse(n.s), n.l = null"},
        {CN_LANG_OPENCYPHER, "UNWIND range(1, 9) AS i RETURN date('2024-01-31') + duration({months: i}), "
                             "datetime('2024-03-31T02:30:00[Europe/Paris]'), split(toString(i * 1.5), '.')"},
        {CN_LANG_OPENCYPHER, "CALL algo.pagerank() YIELD node RETURN count(node)"},
        {CN_LANG_OPENCYPHER, "CALL algo.wcc() YIELD node RETURN count(node)"},
        {CN_LANG_OPENCYPHER, "MATCH (n:N) WHERE n.i % 3 = 0 DETACH DELETE n"},
        {CN_LANG_GQL, "MATCH ANY SHORTEST (a:N {i: 4})-[r:R]->{1,3}(b:N) RETURN b.s AS s ORDER BY s LIMIT 5"},
        {CN_LANG_GQL, "FOR x IN [3, 1, 3] RETURN x, COUNT(*) AS c GROUP BY x"},
        {CN_LANG_GREMLIN, "g.V().hasLabel('N').repeat(out('R')).times(2).path().by('s').limit(50)"},
        {CN_LANG_GREMLIN, "g.V().hasLabel('N').group().by('k').by(values('i').fold())"},
        {CN_LANG_GREMLIN, "g.V().has('i', 5).union(out(), in()).values('s').order().dedup()"},
        {CN_LANG_SPARQL, "INSERT DATA { <e:1> <e:p> <e:2> . <e:2> <e:p> <e:3> . <e:3> <e:q> 1.50, 'x'@en }"},
        {CN_LANG_SPARQL, "SELECT ?s (GROUP_CONCAT(STR(?o)) AS ?c) { ?s <e:p>*/<e:q> ?o FILTER EXISTS { ?s <e:p> ?t } } "
                         "GROUP BY ?s ORDER BY ?s"},
        {CN_LANG_SPARQL, "CONSTRUCT { ?s <e:r> ?o } WHERE { ?s ?p ?o OPTIONAL { ?o <e:q> ?v } FILTER(!BOUND(?v)) }"},
        {CN_LANG_GRAPHQL, "type N @node(label: \"N\") { s: String i: Int k: Int }"},
        {CN_LANG_GRAPHQL, "{ n(where: {k: {eq: 7}}) { s i } }"},
    };
    char path[CN_TEST_PATH];
    cn_db database;
    cn_conn conn;
    scratch_path(path, sizeof path, "stack");
    cn_open_options options = {
        .struct_size = sizeof options, .flags = CN_OPEN_ALLOW_UNVERIFIED_FS, .memory_limit = 64ull << 20, .threads = 1};
    CN_CHECK(cn_open(path, strlen(path), &options, &database, nullptr) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    const uint32_t opened = stack_used();
    for (uint32_t i = 0; i < sizeof statements / sizeof *statements; i++)
        CN_CHECK(runs(conn, statements[i].lang, statements[i].text));
    const uint32_t used = stack_used();
    printf("  stack used: %u bytes after the open, %u after the statements\n", opened, used);
    CN_CHECK(opened > 0 && used > opened && used < STACK_LIMIT);
    CN_CHECK(cn_disconnect(conn) == CN_OK);
    CN_CHECK(cn_close(database) == CN_OK);
}

/* The leaf within so many times open and close. The caller frees it. */
static char *nested(const char *head, const char *open, const char *leaf, const char *close, const char *tail,
                    uint32_t times)
{
    const size_t open_len = strlen(open), close_len = strlen(close);
    char *text = malloc(strlen(head) + strlen(leaf) + strlen(tail) + times * (open_len + close_len) + 1);
    if (text == nullptr) return nullptr;
    char *at = text + sprintf(text, "%s", head);
    for (uint32_t i = 0; i < times; i++, at += open_len) memcpy(at, open, open_len);
    at += sprintf(at, "%s", leaf);
    for (uint32_t i = 0; i < times; i++, at += close_len) memcpy(at, close, close_len);
    memcpy(at, tail, strlen(tail) + 1);
    return text;
}

/* A statement nested FEW times runs, and one nested DEEP times compiles. */
CN_TEST(u_api_stack_deep_statements)
{
    enum : uint32_t { DEEP = 5000, FEW = 20 };
    static const struct {
        uint32_t lang;
        const char *head, *open, *leaf, *close, *tail;
    } shapes[] = {
        {CN_LANG_OPENCYPHER, "RETURN size(", "[", "1", "]", ") AS a"},
        {CN_LANG_OPENCYPHER, "RETURN ", "CASE WHEN true THEN ", "1", " END", " AS a"},
        {CN_LANG_GQL, "RETURN size(", "[", "1", "]", ") AS a"},
        {CN_LANG_GREMLIN, "g.inject(1).union(", "__.identity().union(", "__.identity()", ")", ")"},
        {CN_LANG_GREMLIN, "g.inject(1).union(", "__.identity().union(", "__.fold()", ")", ")"},
        {CN_LANG_GREMLIN, "g.inject(1).choose(", "__.identity().choose(", "__.identity()", ")", ")"},
        {CN_LANG_GREMLIN, "g.inject(1).where(", "__.identity().where(", "__.identity()", ")", ")"},
        {CN_LANG_GREMLIN, "g.inject(1).sideEffect(", "__.identity().sideEffect(", "__.identity()", ")", ")"},
        {CN_LANG_GREMLIN, "g.inject(1).repeat(", "__.identity().repeat(", "__.identity()", ").times(1)", ").times(1)"},
        {CN_LANG_GREMLIN, "g.inject(1).union(__.identity()", ".aggregate('x')", "", "", ")"},
        {CN_LANG_GREMLIN, "g.addV('p').property('a', ", "single(", "1", ")", ")"},
        {CN_LANG_GREMLIN, "g.inject(", "['a':", "1", "]", ")"},
        {CN_LANG_SPARQL, "SELECT * ", "{ BIND(1 AS ?a) OPTIONAL ", "{}", "}", ""},
        {CN_LANG_SPARQL, "SELECT * ", "{ {} UNION ", "{}", "}", ""},
        {CN_LANG_SPARQL, "SELECT * {", " FILTER EXISTS {", "", "}", "}"},
        {CN_LANG_SPARQL, "SELECT * { ?s ", "(", "<e:p>", ")*", " ?o }"},
        {CN_LANG_GRAPHQL, "mutation { createP(input: {j: ", "{a: ", "1", "}", "}) { n } }"},
        {CN_LANG_GRAPHQL, "mutation { createP(input: {j: ", "[", "1", "]", "}) { n } }"},
        {CN_LANG_GRAPHQL, "{ p(where: ", "{and: ", "{n: {eq: 1}}", "}", ") { n } }"},
        {CN_LANG_GRAPHQL, "query($j: J = ", "{a: ", "1", "}", ") { p(where: {j: {eq: $j}}) { n } }"},
    };
    char path[CN_TEST_PATH];
    cn_db database;
    cn_conn conn;
    cn_error error;
    scratch_path(path, sizeof path, "stack_statements");
    cn_open_options options = {.struct_size = sizeof options,
                               .flags = CN_OPEN_ALLOW_UNVERIFIED_FS,
                               .memory_limit = 256ull << 20,
                               .threads = 1};
    CN_CHECK(cn_open(path, strlen(path), &options, &database, nullptr) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(runs(conn, CN_LANG_GRAPHQL, "scalar J type P @node(label: \"P\") { n: Int j: J }"));
    for (uint32_t i = 0; i < sizeof shapes / sizeof *shapes; i++) {
        cn_stmt stmt;
        char *text = nested(shapes[i].head, shapes[i].open, shapes[i].leaf, shapes[i].close, shapes[i].tail, FEW);
        CN_CHECK(text != nullptr && runs(conn, shapes[i].lang, text));
        free(text);
        text = nested(shapes[i].head, shapes[i].open, shapes[i].leaf, shapes[i].close, shapes[i].tail, DEEP);
        CN_CHECK(text != nullptr);
        const cn_status status = cn_prepare(conn, shapes[i].lang, text, strlen(text), 0, &stmt, &error);
        free(text);
        if (status != CN_OK) printf("  %s%s: %s\n", shapes[i].head, shapes[i].open, cn_error_message(&error));
        CN_CHECK(status == CN_OK && cn_stmt_close(stmt) == CN_OK);
    }
    const uint32_t used = stack_used();
    printf("  stack used: %u bytes\n", used);
    CN_CHECK(used > 0 && used < STACK_LIMIT);
    CN_CHECK(cn_disconnect(conn) == CN_OK);
    CN_CHECK(cn_close(database) == CN_OK);
}

/* Values nested deeper than the grant holds readers for end with a clear error, the others as their text. */
CN_TEST(u_api_stack_deep_values)
{
    static const struct {
        uint32_t lang;
        const char *head, *open, *leaf, *close, *tail;
    } shapes[] = {
        {CN_LANG_GREMLIN, "g.inject(", "[", "1", "]", ").asString().count()"},
        {CN_LANG_GREMLIN, "g.inject(", "['a':", "1", "]", ").asString().count()"},
        {CN_LANG_GRAPHQL, "mutation { createP(input: {j: ", "[", "1", "]", "}) { j } }"},
        {CN_LANG_GRAPHQL, "mutation { createP(input: {j: ", "{a: ", "1", "}", "}) { j } }"},
    };
    static const struct {
        uint32_t times;
        bool fits;
    } depths[] = {{1, true}, {200, true}, {2000, false}};
    char path[CN_TEST_PATH];
    cn_db database;
    cn_conn conn;
    cn_stmt stmt;
    cn_result result;
    cn_batch batch;
    cn_error error;
    scratch_path(path, sizeof path, "stack_values");
    cn_open_options options = {.struct_size = sizeof options,
                               .flags = CN_OPEN_ALLOW_UNVERIFIED_FS,
                               .memory_limit = 512ull << 20,
                               .threads = 1};
    CN_CHECK(cn_open(path, strlen(path), &options, &database, nullptr) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(runs(conn, CN_LANG_GRAPHQL, "scalar J type P @node(label: \"P\") { n: Int j: J }"));
    for (uint32_t i = 0; i < sizeof shapes / sizeof *shapes; i++) {
        for (uint32_t d = 0; d < sizeof depths / sizeof *depths; d++) {
            char *text = nested(shapes[i].head, shapes[i].open, shapes[i].leaf, shapes[i].close, shapes[i].tail,
                                depths[d].times);
            CN_CHECK(text != nullptr);
            CN_CHECK(cn_prepare(conn, shapes[i].lang, text, strlen(text), 0, &stmt, &error) == CN_OK);
            cn_status status = cn_execute(stmt, &result, &error);
            if (status == CN_OK) {
                status = cn_result_next(result, &batch, &error);
                if (status == CN_OK) CN_CHECK(cn_batch_release(batch) == CN_OK);
                CN_CHECK(cn_result_close(result) == CN_OK);
            }
            if (status != (depths[d].fits ? CN_OK : CN_ERR_MEMORY_LIMIT))
                printf("  %s%s %u deep: %u %s\n", shapes[i].head, shapes[i].open, depths[d].times, status,
                       status == CN_OK ? "" : cn_error_message(&error));
            CN_CHECK(status == (depths[d].fits ? CN_OK : CN_ERR_MEMORY_LIMIT));
            CN_CHECK(cn_stmt_close(stmt) == CN_OK);
            free(text);
        }
    }
    const uint32_t used = stack_used();
    printf("  stack used: %u bytes\n", used);
    CN_CHECK(used > 0 && used < STACK_LIMIT);
    CN_CHECK(cn_disconnect(conn) == CN_OK);
    CN_CHECK(cn_close(database) == CN_OK);
}
