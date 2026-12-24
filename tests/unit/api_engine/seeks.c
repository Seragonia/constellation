/* Statements an index can answer give the hand-written rows on a database that has the index and on one that does not,
 * and take the index where it is there. */
#include "engine_test.h"

enum : uint16_t { OP_SEEK = 4 };
enum : uint32_t { ROWS_TEXT = 4096 };
cn_status api_stmt_plan_has(cn_stmt handle, uint16_t op, bool *out);

struct pair {
    char path[2][CN_TEST_PATH];
    cn_db database[2];
    cn_conn conn[2]; /* the second one has the indexes */
};

/* The rows of a statement, cells apart by a space, each row closed by a semicolon. */
static cn_status rows_of(cn_conn conn, const char *text, char *out, bool *seeks)
{
    cn_stmt stmt;
    cn_result result;
    cn_batch batch;
    uint32_t len = 0, rows = 0, cols = 0;
    out[0] = 0;
    cn_status status = cn_prepare(conn, CN_LANG_OPENCYPHER, text, strlen(text), 0, &stmt, nullptr);
    if (status != CN_OK) return status;
    status = cn_execute(stmt, &result, nullptr);
    if (status == CN_OK) {
        status = cn_result_column_count(result, &cols);
        while (status == CN_OK && (status = cn_result_next(result, &batch, nullptr)) == CN_OK) {
            status = cn_batch_rows(batch, &rows);
            for (uint32_t row = 0; row < rows && status == CN_OK; row++)
                for (uint32_t col = 0; col < cols && len + 64 < ROWS_TEXT; col++) {
                    cn_value value = {0};
                    uint32_t n = 0;
                    uint8_t done = 0;
                    status = cn_batch_value(batch, col, row, &value);
                    if (status != CN_OK) break;
                    if (value.type == CN_TYPE_NULL)
                        out[len++] = '-';
                    else if (cn_value_text(&value, CN_TEXT_PLAIN, 0, out + len, 48, &n, &done) == CN_OK)
                        len += n;
                    out[len++] = col + 1 == cols ? ';' : ' ';
                    out[len] = 0;
                }
            cn_batch_release(batch);
        }
        if (status == CN_EOF) status = CN_OK;
        if (cn_result_close(result) != CN_OK && status == CN_OK) status = CN_ERR_INTERNAL;
    }
    if (status == CN_OK) status = api_stmt_plan_has(stmt, OP_SEEK, seeks);
    if (cn_stmt_close(stmt) != CN_OK && status == CN_OK) status = CN_ERR_INTERNAL;
    return status;
}

/* want is nullptr for a statement that must fail alike in both. ANY_PLAN: the constants alone may decide the plan. */
enum { SCAN_PLAN, SEEK_PLAN, ANY_PLAN };
static bool both_give(const struct pair *pair, const char *text, const char *want, int plan)
{
    static char got[2][ROWS_TEXT];
    bool seeks[2] = {false, false};
    cn_status status[2];
    bool ok = true;
    for (uint32_t i = 0; i < 2; i++) {
        status[i] = rows_of(pair->conn[i], text, got[i], &seeks[i]);
        ok = ok && (want == nullptr ? status[i] != CN_OK : status[i] == CN_OK && strcmp(got[i], want) == 0);
    }
    ok = ok && status[0] == status[1] && !seeks[0] &&
         (want == nullptr || plan == ANY_PLAN || seeks[1] == (plan == SEEK_PLAN));
    if (!ok)
        printf("  %s\n  want %s\n  scan %u %s\n  index %u %s, seek %d\n", text, want == nullptr ? "an error" : want,
               status[0], got[0], status[1], got[1], seeks[1]);
    return ok;
}

static bool index_gives(const struct pair *pair, const char *text, const char *want)
{
    static char got[ROWS_TEXT];
    bool seeks = false;
    const cn_status status = rows_of(pair->conn[1], text, got, &seeks);
    if (status == CN_OK && seeks && strcmp(got, want) == 0) return true;
    printf("  %s\n  want %s\n  index %u %s, seek %d\n", text, want, status, got, seeks);
    return false;
}

static bool pair_open(struct pair *pair, const char *name)
{
    static const char *const suffix[2] = {"scan", "index"};
    for (uint32_t i = 0; i < 2; i++) {
        char file[64];
        snprintf(file, sizeof file, "seeks_%s_%s", name, suffix[i]);
        scratch_path(pair->path[i], sizeof pair->path[i], file);
        if (db_open_at(pair->path[i], &pair->database[i]) != CN_OK) return false;
        if (cn_connect(pair->database[i], &pair->conn[i], nullptr) != CN_OK) return false;
    }
    return true;
}

static bool pair_close(struct pair *pair)
{
    bool ok = true;
    for (uint32_t i = 0; i < 2; i++) {
        ok = cn_disconnect(pair->conn[i]) == CN_OK && all_closed(pair->database[i]) && ok;
        ok = cn_close(pair->database[i]) == CN_OK && cn_test_remove(pair->path[i]) && ok;
    }
    return ok;
}

#define BOTH(text)        CN_CHECK(exec_text(pair.conn[0], text) == CN_OK && exec_text(pair.conn[1], text) == CN_OK)
#define SEEKS(text, want) CN_CHECK(both_give(&pair, text, want, SEEK_PLAN))
#define SCANS(text, want) CN_CHECK(both_give(&pair, text, want, SCAN_PLAN))
#define SAME(text, want)  CN_CHECK(both_give(&pair, text, want, ANY_PLAN))
#define FAILS(text)       CN_CHECK(both_give(&pair, text, nullptr, ANY_PLAN))
/* 450 times the letter a: the index cuts a key past 400 bytes. */
#define LONG "reduce(s = '', x IN range(1, 450) | s + 'a')"
#define MOST "9223372036854775807"

/* One value of each kind an index orders, under a label with enough other nodes that its scan costs more. */
static bool values_made(const struct pair *pair)
{
    static const char *const made[] = {
        "UNWIND range(1, 6000) AS i CREATE (:P {fill: i})",
        "CREATE (:P {i: 1, k: 1}), (:P {i: 2, k: 1.0}), (:P {i: 3, k: 2}), (:P {i: 4, k: '1'}), "
        "(:P {i: 5, k: 0.0 / 0.0}), (:P {i: 6}), (:P {i: 7, k: true}), (:P {i: 8, k: [1, 2]}), "
        "(:P {i: 9, k: date('2024-01-01')}), (:P {i: 10, k: 'abc'}), (:P {i: 11, k: 'abd'}), "
        "(:P {i: 15, k: -0.0}), (:P {i: 16, k: 'ab'}), (:O {i: 17, k: 1})",
        "WITH " LONG " AS t CREATE (:P {i: 12, k: t + 'x'}), (:P {i: 13, k: t + 'y'}), (:P {i: 14, k: t + t + t + t})",
    };
    for (uint32_t at = 0; at < sizeof made / sizeof *made; at++)
        for (uint32_t i = 0; i < 2; i++)
            if (exec_text(pair->conn[i], made[at]) != CN_OK) return false;
    return exec_text(pair->conn[1], "CREATE INDEX p_k FOR (n:P) ON (n.k)") == CN_OK;
}

CN_TEST(u_api_seeks_equal)
{
    struct pair pair;
    CN_CHECK(pair_open(&pair, "equal") && values_made(&pair));
    SEEKS("MATCH (n:P {k: 1}) RETURN n.i ORDER BY n.i", "1;2;");
    SEEKS("MATCH (n:P {k: 1.0}) RETURN n.i ORDER BY n.i", "1;2;");
    SEEKS("MATCH (n:P {k: 0}) RETURN n.i", "15;");
    SAME("MATCH (n:P) WHERE n.k = null RETURN n.i", "");
    SEEKS("MATCH (n:P) WHERE n.k IN [1, 1.0, 1, null, 'ab'] RETURN n.i ORDER BY n.i", "1;2;16;");
    SEEKS("UNWIND [1, 1.0, '1', null, 0.0 / 0.0, true, [1, 2], date('2024-01-01')] AS x MATCH (n:P {k: x}) "
          "RETURN n.i ORDER BY n.i",
          "1;1;2;2;4;7;8;9;");
    SEEKS("UNWIND [1, null, 99] AS x OPTIONAL MATCH (n:P {k: x}) RETURN x, n.i ORDER BY x, n.i", "1 1;1 2;99 -;- -;");
    SEEKS("UNWIND [1, 2] AS x MATCH (n:P) WHERE n.k IN [x, 2, x] RETURN x, n.i ORDER BY x, n.i", "1 1;1 2;1 3;2 3;");
    SEEKS("UNWIND [{id: 2}, {id: 1}, {}] AS row MATCH (n:P) WHERE row.id = n.k RETURN n.i ORDER BY n.i", "1;2;3;");
    SEEKS("WITH " LONG " AS t UNWIND [t + 'x', t + 'y', t + 'z', t] AS c MATCH (n:P {k: c}) RETURN n.i ORDER BY n.i",
          "12;13;");
    SEEKS("WITH " LONG " AS t WITH t + t + t + t AS t MATCH (n:P {k: t}) RETURN n.i", "14;");
    SEEKS("UNWIND [0, 1] AS x MATCH (n:P) WHERE n.k = x + 1 RETURN n.i ORDER BY n.i", "1;2;3;");
    SEEKS("MATCH (m:O) MATCH (n:P {k: m.k}) RETURN n.i ORDER BY n.i", "1;2;");
    SCANS("MATCH (n:P) WHERE n.k = n.k RETURN n.i ORDER BY n.i", "1;2;3;4;7;8;9;10;11;12;13;14;15;16;");
    CN_CHECK(pair_close(&pair));
}

CN_TEST(u_api_seeks_range)
{
    struct pair pair;
    CN_CHECK(pair_open(&pair, "range") && values_made(&pair));
    SEEKS("MATCH (n:P) WHERE n.k >= 1 RETURN n.i ORDER BY n.i", "1;2;3;");
    SEEKS("MATCH (n:P) WHERE n.k > 1 RETURN n.i", "3;");
    SEEKS("MATCH (n:P) WHERE n.k < 1 RETURN n.i", "15;");
    SEEKS("MATCH (n:P) WHERE 1.0 >= n.k RETURN n.i ORDER BY n.i", "1;2;15;");
    SEEKS("MATCH (n:P) WHERE n.k > 0 AND n.k < 2 RETURN n.i ORDER BY n.i", "1;2;");
    SEEKS("MATCH (n:P) WHERE n.k >= 1 AND n.k <= 'z' RETURN n.i", "");
    SAME("MATCH (n:P) WHERE n.k >= 2 AND n.k <= 1 RETURN n.i", "");
    SAME("MATCH (n:P) WHERE n.k > null RETURN n.i", "");
    SAME("MATCH (n:P) WHERE n.k >= 0.0 / 0.0 RETURN n.i", "");
    SEEKS("MATCH (n:P) WHERE n.k >= false RETURN n.i", "7;");
    SEEKS("MATCH (n:P) WHERE n.k > date('2023-12-31') RETURN n.i", "9;");
    SEEKS("MATCH (n:P) WHERE n.k >= [1] RETURN n.i", "8;");
    SEEKS("MATCH (n:P) WHERE n.k > 'ab' RETURN n.i ORDER BY n.i", "10;11;");
    SEEKS("MATCH (n:P) WHERE n.k STARTS WITH 'ab' RETURN n.i ORDER BY n.i", "10;11;16;");
    SEEKS("MATCH (n:P) WHERE n.k STARTS WITH '' RETURN n.i ORDER BY n.i", "4;10;11;12;13;14;16;");
    SAME("MATCH (n:P) WHERE n.k STARTS WITH null RETURN n.i", "");
    SEEKS("UNWIND [1, 2, 'abd', null] AS x MATCH (n:P) WHERE n.k >= x RETURN n.i ORDER BY n.i", "1;2;3;3;11;");
    SEEKS("UNWIND ['ab', 'abd', 1] AS x MATCH (n:P) WHERE n.k STARTS WITH x RETURN n.i ORDER BY n.i", "10;11;11;16;");
    SEEKS("WITH " LONG " + 'y' AS t MATCH (n:P) WHERE n.k >= t RETURN n.i ORDER BY n.i", "10;11;13;16;");
    SEEKS("WITH " LONG " + 'x' AS t MATCH (n:P) WHERE n.k < t RETURN n.i ORDER BY n.i", "4;14;");
    SEEKS("WITH " LONG " AS t MATCH (n:P) WHERE n.k STARTS WITH t RETURN n.i ORDER BY n.i", "12;13;14;");
    SEEKS("WITH " LONG " AS t UNWIND [1, 2] AS y WITH y, t + t + t + t AS t ORDER BY y MATCH (n:P) WHERE n.k >= t "
          "RETURN y, n.i, size(t) ORDER BY y, n.i",
          "1 10 1800;1 11 1800;1 12 1800;1 13 1800;1 14 1800;1 16 1800;"
          "2 10 1800;2 11 1800;2 12 1800;2 13 1800;2 14 1800;2 16 1800;");
    SEEKS("WITH " LONG " + 'x' AS t MATCH (n:P) WHERE n.k STARTS WITH t RETURN n.i", "12;");
    CN_CHECK(pair_close(&pair));
}

/* A key whose evaluation fails gives its error when an element is left to compare, one without the property too, and
 * none when there is no element. */
CN_TEST(u_api_seeks_failing_key)
{
    struct pair pair;
    CN_CHECK(pair_open(&pair, "failing_key") && values_made(&pair));
    FAILS("UNWIND [0, " MOST "] AS x MATCH (n:P {k: x + 1}) RETURN n.i");
    FAILS("UNWIND [" MOST "] AS x MATCH (n:P {k: x + 1}) WHERE n.k IS NULL RETURN n.i");
    // Without the index it is a Join's key, which a row without a pair computes too.
    CN_CHECK(
        index_gives(&pair, "UNWIND [" MOST ", " MOST "] AS x MATCH (n:P {k: x + 1}) WHERE n.i = 99 RETURN n.i", ""));
    CN_CHECK(index_gives(&pair,
                         "UNWIND [" MOST ", 0, " MOST ", 1] AS x MATCH (n:P {k: x + 1}) "
                         "WHERE n.i > 1 AND n.i < 4 AND (x < 5 OR n.i = 99) RETURN x, n.i",
                         "0 2;1 3;"));
    FAILS("UNWIND [" MOST "] AS x MATCH (n:P) WHERE n.k IN [x, x + 1] RETURN n.i");
    SEEKS("UNWIND [" MOST ", 1] AS x MATCH (n:P) WHERE n.k IN [x, x + 1] AND n.i = 99 RETURN n.i", "");
    SEEKS("UNWIND [0, 1] AS x MATCH (n:P) WHERE n.k IN [x, x + 1] RETURN x, n.i ORDER BY x, n.i",
          "0 1;0 2;0 15;1 1;1 2;1 3;");
    SEEKS("UNWIND [1, 0] AS x MATCH (n:P) WHERE n.k >= x + 1 RETURN n.i ORDER BY n.i", "1;2;3;3;");
    FAILS("UNWIND [" MOST "] AS x MATCH (n:P) WHERE n.k >= x + 1 RETURN n.i");
    SEEKS("UNWIND ['xab', 'xabc'] AS x MATCH (n:P) WHERE n.k STARTS WITH substring(x, 1) RETURN n.i ORDER BY n.i",
          "10;10;11;16;");
    FAILS("UNWIND [0] AS x MATCH (n:P) WHERE n.k STARTS WITH substring('ab', x - 1) RETURN n.i");
    SEEKS("UNWIND [1, 2, 1] AS x MERGE (n:P {k: 1000 + x}) ON CREATE SET n.i = x ON MATCH SET n.i = n.i + 10 "
          "RETURN count(*)",
          "3;");
    SEEKS("UNWIND [1, 2] AS x MATCH (n:P {k: 1000 + x}) RETURN n.i ORDER BY n.i", "2;11;");
    FAILS("UNWIND [1, " MOST "] AS x MERGE (n:P {k: 1000 + x})");
    SCANS("MATCH (n:P) WHERE n.k = toInteger(rand() * 0) + 1 RETURN n.i ORDER BY n.i", "1;2;");
    BOTH("UNWIND range(1, 40) AS i CREATE (:A {i: i})");
    BOTH("MATCH (a:A), (b:A) CREATE (a)-[:T {fill: 1}]->(b)");
    BOTH("MATCH (a:A) WHERE a.i < 3 CREATE (a)-[:T {k: a.i, w: a.i}]->(a)");
    CN_CHECK(exec_text(pair.conn[1], "CREATE INDEX t_k FOR ()-[r:T]-() ON (r.k)") == CN_OK);
    SEEKS("UNWIND [0, 1] AS x MATCH (a)-[r:T {k: x + 1}]->(b) RETURN r.w ORDER BY r.w", "1;2;");
    FAILS("UNWIND [" MOST "] AS x MATCH (a)-[r:T {k: x + 1}]->(b) RETURN r.w");
    FAILS("UNWIND [" MOST "] AS x MATCH (a)-[r:T {k: x + 1}]->(b) WHERE r.k IS NULL RETURN r.w");
    CN_CHECK(index_gives(&pair,
                         "UNWIND [" MOST ", 1] AS x MATCH (a)-[r:T {k: x + 1}]->(b) WHERE r.w < 7 AND x = 1 "
                         "RETURN r.w",
                         "2;"));
    CN_CHECK(pair_close(&pair));
}

/* Rows of one statement see what its earlier rows wrote, a transaction what its earlier statements did. */
CN_TEST(u_api_seeks_writes)
{
    struct pair pair;
    CN_CHECK(pair_open(&pair, "writes") && values_made(&pair));
    SEEKS("UNWIND [5, 5, 5.0, 6] AS x MERGE (n:P {k: x}) ON CREATE SET n.i = 100 ON MATCH SET n.i = n.i + 1 "
          "RETURN count(*)",
          "4;");
    SEEKS("MATCH (n:P) WHERE n.k >= 5 RETURN n.k, n.i ORDER BY n.k", "5 102;6 100;");
    FAILS("UNWIND [8, null] AS x MERGE (n:P {k: x})");
    SEEKS("MATCH (n:P {k: 8}) RETURN n.i", "");
    SEEKS("UNWIND [{a: 5, b: 6}, {a: 6, b: 5}, {a: 5, b: 6}, {a: 5, b: 5}] AS p MATCH (a:P {k: p.a}) "
          "MATCH (b:P {k: p.b}) MERGE (a)-[:R]->(b) RETURN count(*)",
          "4;");
    SEEKS("MATCH (a:P {k: 5})-[:R]->(b) RETURN b.k ORDER BY b.k", "5;6;");
    SEEKS("MATCH (a:P {k: 5})-[:R]-(b) RETURN b.k ORDER BY b.k", "5;6;6;");
    SEEKS("UNWIND [5, 6] AS x MATCH (a:P {k: x})-[:R]->(b:P {k: 5}) RETURN a.k ORDER BY a.k", "5;6;");
    SEEKS("UNWIND [7, 7] AS x CREATE (:P {k: x}) WITH x MATCH (m:P {k: x}) RETURN count(*)", "4;");
    SEEKS("UNWIND [1, 2] AS x MATCH (n:P {k: x}) SET n.k = x + 1 RETURN count(*)", "3;");
    SEEKS("MATCH (n:P) WHERE n.k >= 2 AND n.k <= 3 RETURN n.i ORDER BY n.i", "1;2;3;");
    for (uint32_t i = 0; i < 2; i++) CN_CHECK(cn_begin(pair.conn[i], 0, nullptr) == CN_OK);
    BOTH("CREATE (:P {i: 201, k: 40}), (:P {i: 202, k: 41}), (:P {i: 203, k: 42})");
    BOTH("MATCH (n:P) WHERE n.i = 202 SET n.k = 40");
    BOTH("MATCH (n:P) WHERE n.i = 203 REMOVE n.k");
    BOTH("MATCH (n:P) WHERE n.i = 201 REMOVE n:P");
    SEEKS("MATCH (n:P) WHERE n.k >= 40 RETURN n.i", "202;");
    SEEKS("UNWIND [40, 41, 42] AS x MATCH (n:P {k: x}) RETURN n.i", "202;");
    BOTH("MATCH (n:P) WHERE n.i = 202 DELETE n");
    SEEKS("UNWIND [40, 41, 42] AS x MATCH (n:P {k: x}) RETURN n.i", "");
    for (uint32_t i = 0; i < 2; i++) CN_CHECK(cn_rollback(pair.conn[i]) == CN_OK);
    SEEKS("UNWIND [40, 5] AS x MATCH (n:P {k: x}) RETURN n.i", "102;");
    CN_CHECK(exec_text(pair.conn[1], "CREATE INDEX few_k FOR (n:Few) ON (n.k)") == CN_OK);
    BOTH("CREATE (:Few {k: 0})"); // so few that a scan costs less, until the statement makes more
    SCANS("MATCH (n:Few {k: 0}) RETURN n.k", "0;");
    SEEKS("UNWIND [0, 1, 1] AS x MERGE (n:Few {k: x}) RETURN count(*)", "3;");
    SAME("MATCH (n:Few) RETURN n.k ORDER BY n.k", "0;1;");
    CN_CHECK(pair_close(&pair));
}

/* An index of two properties answers only equality on both; so does a uniqueness constraint. */
CN_TEST(u_api_seeks_tuple)
{
    struct pair pair;
    CN_CHECK(pair_open(&pair, "tuple"));
    BOTH("UNWIND range(1, 6000) AS i CREATE (:Q {fill: i}), (:K {a: i, b: 0, i: i})");
    BOTH("CREATE (:Q {i: 1, a: 1, b: 2}), (:Q {i: 2, a: 1.0, b: 2}), (:Q {i: 3, a: 1}), (:Q {i: 4, a: 2, b: 1}), "
         "(:Q {i: 5, a: '1', b: 2}), (:Q {i: 6, a: [1], b: 2})");
    BOTH("WITH " LONG " AS t CREATE (:Q {i: 7, a: t, b: 1}), (:Q {i: 8, a: t, b: 2})");
    CN_CHECK(exec_text(pair.conn[1], "CREATE INDEX q_ab FOR (n:Q) ON (n.a, n.b)") == CN_OK);
    CN_CHECK(exec_text(pair.conn[1], "CREATE CONSTRAINT k_ab FOR (n:K) REQUIRE (n.a, n.b) IS UNIQUE") == CN_OK);
    SEEKS("MATCH (n:Q {a: 1, b: 2}) RETURN n.i ORDER BY n.i", "1;2;");
    SEEKS("MATCH (n:Q {b: 2.0, a: 1}) RETURN n.i ORDER BY n.i", "1;2;");
    SCANS("MATCH (n:Q {a: 1}) RETURN n.i ORDER BY n.i", "1;2;3;");
    SCANS("MATCH (n:Q) WHERE n.a >= 1 AND n.a < 3 RETURN n.i ORDER BY n.i", "1;2;3;4;");
    SAME("MATCH (n:Q {a: 1, b: null}) RETURN n.i", "");
    SEEKS("WITH " LONG " AS t UNWIND [2, 1, 3] AS y MATCH (n:Q {a: t, b: y}) RETURN n.i ORDER BY n.i", "7;8;");
    SEEKS("UNWIND [{a: 1, b: 2}, {a: 2, b: 1}, {a: 1}] AS row MATCH (n:Q {a: row.a, b: row.b}) "
          "RETURN n.i ORDER BY n.i",
          "1;2;4;");
    SEEKS("MATCH (n:K {a: 17, b: 0}) RETURN n.i", "17;");
    SEEKS("UNWIND [17, 7000, 7000] AS x MERGE (n:K {a: x, b: 0}) ON CREATE SET n.i = -x RETURN n.i ORDER BY n.i",
          "-7000;-7000;17;");
    CN_CHECK(pair_close(&pair));
}

/* An index of relationships gives a pattern its relationship and both ends, in its direction. */
CN_TEST(u_api_seeks_rel)
{
    struct pair pair;
    CN_CHECK(pair_open(&pair, "rel"));
    BOTH("UNWIND range(1, 40) AS i CREATE (:A {i: i})");
    BOTH("UNWIND range(1, 6000) AS i CREATE (:B)"); // a pattern that starts at its nodes costs more
    BOTH("MATCH (a:A), (b:A) CREATE (a)-[:T {fill: 1}]->(b)");
    BOTH("MATCH (a:A {i: 1}), (b:A {i: 2}) CREATE (a)-[:T {k: 1, w: 1}]->(b), (b)-[:T {k: 1.0, w: 2}]->(a), "
         "(a)-[:T {k: 2, w: 3}]->(a), (a)-[:T {k: '1', w: 4}]->(b), (a)-[:U {k: 1, w: 5}]->(b), (a)-[:T {w: 6}]->(b)");
    CN_CHECK(exec_text(pair.conn[1], "CREATE INDEX t_k FOR ()-[r:T]-() ON (r.k)") == CN_OK);
    SEEKS("MATCH (a)-[r:T {k: 1}]->(b) RETURN a.i, r.w, b.i ORDER BY r.w", "1 1 2;2 2 1;");
    SEEKS("MATCH (a)<-[r:T {k: 1}]-(b) RETURN a.i, r.w, b.i ORDER BY r.w", "2 1 1;1 2 2;");
    SEEKS("MATCH (a)-[r:T {k: 2}]->(b) RETURN a.i, r.w, b.i", "1 3 1;");
    SAME("MATCH (a:A {i: 2})-[r:T]->(b) WHERE r.k >= 1 RETURN a.i, r.w, b.i", "2 2 1;");
    SEEKS("MATCH (a)-[r:T {k: 1}]->(b)-[s:T {k: 1}]->(c) RETURN r.w, s.w ORDER BY r.w", "1 2;2 1;");
    SEEKS("MATCH (a)-[r:T {k: 2}]->(b)-[s:T {k: 2}]->(c) RETURN r.w, s.w", "");
    SEEKS("UNWIND [1, 2, null, 3] AS x MATCH (a)-[r:T {k: x}]->(b) RETURN x, r.w ORDER BY r.w", "1 1;1 2;2 3;");
    SCANS("MATCH (a)-[r:T {k: 1}]-(b) RETURN a.i, r.w ORDER BY r.w, a.i", "1 1;2 1;1 2;2 2;");
    SCANS("MATCH (a)-[r:T {k: 2}]-(b) RETURN a.i, r.w", "1 3;");
    SCANS("MATCH (a)-[r:T {k: 2}]->(a) RETURN a.i, r.w", "1 3;");
    SCANS("MATCH (a)-[r:U {k: 1}]->(b) RETURN r.w", "5;");
    SCANS("MATCH (a)-[r:T|U {k: 1}]->(b) RETURN r.w ORDER BY r.w", "1;2;5;");
    for (uint32_t i = 0; i < 2; i++) CN_CHECK(cn_begin(pair.conn[i], 0, nullptr) == CN_OK);
    BOTH("MATCH ()-[r:T {w: 1}]->() SET r.k = 7");
    BOTH("MATCH ()-[r:T {w: 2}]->() DELETE r");
    SEEKS("UNWIND [1, 7] AS x MATCH (a)-[r:T {k: x}]->(b) RETURN x, r.w", "7 1;");
    for (uint32_t i = 0; i < 2; i++) CN_CHECK(cn_rollback(pair.conn[i]) == CN_OK);
    CN_CHECK(pair_close(&pair));
}

/* Counts by start node, over more starts than one batch holds. */
CN_TEST(u_api_grouped_counts)
{
    struct pair pair;
    CN_CHECK(pair_open(&pair, "grouped"));
    BOTH("UNWIND range(1, 5000) AS i CREATE (:Z {i: i})-[:W]->(:V {i: i})");
    BOTH("MATCH (z:Z), (v:V {i: 1}) WHERE z.i % 2 = 0 CREATE (z)-[:W]->(v)");
    SAME("MATCH (z:Z)-[:W]->(v) WITH z, count(*) AS c RETURN c, count(*) ORDER BY c", "1 2500;2 2500;");
    SAME("MATCH (z)-[:W]->(v) WITH z.i AS i, count(v) AS c RETURN c, count(*), sum(i) ORDER BY c",
         "1 2500 6250000;2 2500 6252500;");
    SAME("MATCH (v:V)<-[:W]-(z) WITH v, count(*) AS c RETURN c, count(*) ORDER BY c", "1 4999;2501 1;");
    SAME("MATCH (n)-[:W]-(m) WITH n, count(*) AS c RETURN c, count(*) ORDER BY c", "1 7499;2 2500;2501 1;");
    SAME("MATCH (n) OPTIONAL MATCH (n)-[r:W]->(m) WITH n, count(r) AS c RETURN c, count(*) ORDER BY c",
         "0 5000;1 2500;2 2500;");
    SAME("MATCH (z:Z)-[:W]->(v) WITH z, count(*) AS c ORDER BY c DESC, z.i LIMIT 2 RETURN z.i, c", "2 2;4 2;");
    CN_CHECK(pair_close(&pair));
}
