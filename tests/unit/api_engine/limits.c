/* Query text nested deep in every language: parentheses, chained NOT and minus, nested lists and nested subqueries.
 * Each statement prepares and runs, or fails with a public status and a message, in bounded time and with every
 * handle closed; and a long pattern and a deep list run within seconds. */
#include "engine_test.h"

#include <stdlib.h>

// The optimized build runs the spec depths within their times; -O0 runs a tenth of them and checks the outcome only.
#ifdef __OPTIMIZE__
enum : uint32_t { SCALE = 1 };
#else
enum : uint32_t { SCALE = 10 };
#endif
enum : uint32_t { DEEP = 100000 / SCALE, SUBQUERIES = 10000 / SCALE, LISTS = 10000 / SCALE, HOPS = 1000 / SCALE };
enum : uint32_t { SECOND = 1000, SLOW = 10000 };

/* A buffer of head, then middle repeated n times, then inner, then tail repeated n times, then foot. */
static char *nested(const char *head, const char *middle, const char *inner, const char *tail, const char *foot,
                    uint32_t n)
{
    size_t m = strlen(middle), t = strlen(tail), h = strlen(head), i = strlen(inner), f = strlen(foot);
    char *text = malloc(h + (m + t) * (size_t)n + i + f + 1);
    if (text == nullptr) return nullptr;
    char *at = text;
    memcpy(at, head, h);
    at += h;
    for (uint32_t k = 0; k < n; k++, at += m) memcpy(at, middle, m);
    memcpy(at, inner, i);
    at += i;
    for (uint32_t k = 0; k < n; k++, at += t) memcpy(at, tail, t);
    memcpy(at, foot, f + 1);
    return text;
}

/* Prepares and runs text to its end in lang: ok, or an error with a message; *ms is the time taken. */
static cn_status run_text(cn_conn conn, uint32_t lang, const char *text, ULONGLONG *ms)
{
    cn_stmt stmt = {0};
    cn_result result;
    cn_batch batch;
    cn_error error = {0};
    const ULONGLONG start = GetTickCount64();
    cn_status status = cn_prepare(conn, lang, text, strlen(text), 0, &stmt, &error);
    if (status == CN_OK) status = cn_execute(stmt, &result, &error);
    if (status == CN_OK) {
        while ((status = cn_result_next(result, &batch, &error)) == CN_OK) cn_batch_release(batch);
        if (status == CN_EOF) status = CN_OK;
        if (cn_result_close(result) != CN_OK && status == CN_OK) status = CN_ERR_INTERNAL;
    }
    if (stmt.v != 0 && cn_stmt_close(stmt) != CN_OK && status == CN_OK) status = CN_ERR_INTERNAL;
    *ms = GetTickCount64() - start;
    if (status != CN_OK && cn_error_message(&error)[0] == '\0') return CN_ERR_INTERNAL;
    return status;
}

static bool exec_lang(cn_conn conn, uint32_t lang, const char *text)
{
    ULONGLONG ms = 0;
    return run_text(conn, lang, text, &ms) == CN_OK;
}

static bool deep_case(cn_conn conn, uint32_t lang, char *text, ULONGLONG bound)
{
    ULONGLONG ms = 0;
    if (text == nullptr) return false;
    cn_status status = run_text(conn, lang, text, &ms);
    bool ok = status != CN_ERR_INTERNAL && (SCALE > 1 || ms < bound);
    if (!ok) printf("  lang %u, %.40s...: status %u in %llu ms\n", lang, text, status, (unsigned long long)ms);
    free(text);
    return ok;
}

/* 100,000 nested parentheses, NOT, minus and lists, and 10,000 nested subqueries, in each language. */
CN_TEST(u_api_deep_text)
{
    char path[MAX_PATH];
    cn_db database;
    cn_conn conn;
    scratch_path(path, sizeof path, "deep_text");
    CN_CHECK(db_open_at(path, &database) == CN_OK && cn_connect(database, &conn, nullptr) == CN_OK);
    static const struct {
        uint32_t lang;
        const char *head, *middle, *inner, *tail, *foot;
        uint32_t n;
        ULONGLONG ms;
    } cases[] = {
        {CN_LANG_OPENCYPHER, "RETURN ", "(", "1", ")", " AS x", DEEP, SECOND},
        {CN_LANG_OPENCYPHER, "RETURN ", "NOT ", "true", "", " AS x", DEEP, SECOND},
        {CN_LANG_OPENCYPHER, "RETURN ", "- ", "1", "", " AS x", DEEP, SECOND},
        {CN_LANG_OPENCYPHER, "EXPLAIN RETURN ", "[", "1", "]", " AS x", DEEP, SECOND},
        {CN_LANG_OPENCYPHER, "", "CALL { ", "RETURN 1 AS x", " } RETURN x", "", SUBQUERIES, SLOW},
        {CN_LANG_GQL, "RETURN ", "(", "1", ")", " AS x", DEEP, SECOND},
        {CN_LANG_GQL, "RETURN ", "NOT ", "true", "", " AS x", DEEP, SECOND},
        {CN_LANG_GQL, "RETURN ", "- ", "1", "", " AS x", DEEP, SECOND},
        {CN_LANG_GQL, "RETURN size(", "[", "1", "]", ") AS x", LISTS, 2 * SECOND},
        {CN_LANG_GQL, "", "CALL { ", "RETURN 1 AS x", " } RETURN x", "", SUBQUERIES, SLOW},
        {CN_LANG_SPARQL, "SELECT (", "(", "1", ")", " AS ?x) {}", DEEP, SLOW},
        {CN_LANG_SPARQL, "SELECT (", "!", "true", "", " AS ?x) {}", DEEP, SECOND},
        {CN_LANG_SPARQL, "SELECT (", "- ", "1", "", " AS ?x) {}", DEEP, SECOND},
        {CN_LANG_SPARQL, "SELECT * WHERE ", "{ ", "?s ?p ?o", " }", "", DEEP, SLOW},
        {CN_LANG_SPARQL, "SELECT * WHERE { ", "{ SELECT * WHERE { ", "?s ?p ?o", " } }", " }", SUBQUERIES, 2 * SECOND},
        {CN_LANG_GRAPHQL, "{ person(where: {age: ", "[", "1", "]", "}) { name } }", DEEP, SECOND},
        {CN_LANG_GRAPHQL, "{ person(where: ", "{AND: [", "{age: 1}", "]}", ") { name } }", DEEP, SECOND},
        {CN_LANG_GRAPHQL, "{ ", "person { ", "name", " }", " }", SUBQUERIES, SECOND},
        {CN_LANG_GREMLIN, "g.inject(", "[", "1", "]", ")", LISTS, 2 * SECOND},
        {CN_LANG_GREMLIN, "g.V()", ".not(__", ".identity()", ")", "", SUBQUERIES, 2 * SECOND},
    };
    CN_CHECK(exec_lang(conn, CN_LANG_GRAPHQL, "type Person @node(label: \"Person\") { id: ID! @id name: String age: Int }"));
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++)
        CN_CHECK(deep_case(conn, cases[i].lang,
                           nested(cases[i].head, cases[i].middle, cases[i].inner, cases[i].tail, cases[i].foot,
                                  cases[i].n),
                           cases[i].ms));
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK);
    CN_CHECK(DeleteFileA(path));
}

/* A 1,000-hop pattern plans and runs in time linear in its length; the forms that were fine stay fine. */
CN_TEST(u_api_engine_deep_statements)
{
    char path[MAX_PATH];
    cn_db database;
    cn_conn conn;
    scratch_path(path, sizeof path, "deep_statements");
    CN_CHECK(db_open_at(path, &database) == CN_OK && cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(deep_case(conn, CN_LANG_OPENCYPHER, nested("MATCH (a)", "-[]->()", "", "", " RETURN count(*)", HOPS),
                       2 * SECOND));
    CN_CHECK(deep_case(conn, CN_LANG_OPENCYPHER, nested("CREATE (a)", "-[:R]->()", "", "", "", HOPS),
                       2 * SECOND));
    CN_CHECK(deep_case(conn, CN_LANG_OPENCYPHER, nested("RETURN size(", "[", "1", "]", ") AS x", LISTS),
                       2 * SECOND));
    CN_CHECK(deep_case(conn, CN_LANG_OPENCYPHER, nested("", "RETURN 1 AS x UNION ", "RETURN 1 AS x", "", "", 2000),
                       2 * SECOND));
    CN_CHECK(deep_case(conn, CN_LANG_OPENCYPHER, nested("", "WITH 1 AS x ", "RETURN x", "", "", 4000),
                       2 * SECOND));
    CN_CHECK(deep_case(conn, CN_LANG_OPENCYPHER, nested("RETURN ", "true AND ", "true", "", " AS x", 200),
                       2 * SECOND));
    CN_CHECK(deep_case(conn, CN_LANG_OPENCYPHER, nested("RETURN ", "CASE WHEN true THEN ", "1", " END", " AS x", 3000),
                       2 * SECOND));
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK);
    CN_CHECK(DeleteFileA(path));
}
