/* Pairs of writes in two open transactions: those of the conflict table never both commit, others do, and either one
 * goes through once the other has rolled back. */
#include "oracle.h"

struct side {
    uint32_t lang;
    const char *text;
};

struct pair {
    const char *setup[3]; /* in lang, 0 for openCypher */
    struct side sides[2];
    bool conflicts;
    uint32_t lang;
};

enum : uint32_t { CY = CN_LANG_OPENCYPHER, SP = CN_LANG_SPARQL, GQ = CN_LANG_GQL };

static const struct pair pairs[] = {
    {{"CREATE (:A {k: 1, p: 1})"}, {{CY, "MATCH (n:A) SET n.p = 2"}, {CY, "MATCH (n:A) DELETE n"}}, true, 0},
    {{"CREATE (:A {k: 1})"}, {{CY, "MATCH (n:A) SET n.p = 2"}, {CY, "MATCH (n:A) DELETE n"}}, true, 0},
    {{"CREATE (:A {k: 1})"}, {{CY, "MATCH (n:A) SET n:B"}, {CY, "MATCH (n:A) DELETE n"}}, true, 0},
    {{"CREATE (:A {k: 1}), (:A {k: 2})"},
     {{CY, "MATCH (a:A {k: 1}), (b:A {k: 2}) CREATE (a)-[:R]->(b)"}, {CY, "MATCH (n:A {k: 2}) DELETE n"}},
     true,
     0},
    {{"CREATE (:A {k: 1}), (:A {k: 2})"},
     {{CY, "MATCH (a:A {k: 1}), (b:A {k: 2}) CREATE (a)-[:R]->(b)"}, {CY, "MATCH (n:A {k: 1}) DETACH DELETE n"}},
     true,
     0},
    {{"CREATE (:A {k: 1})-[:R {p: 1}]->(:A {k: 2})"},
     {{CY, "MATCH ()-[r:R]->() SET r.p = 2"}, {CY, "MATCH ()-[r:R]->() DELETE r"}},
     true,
     0},
    {{"CREATE (:A {k: 1})"}, {{CY, "MATCH (n:A) SET n.p = 1"}, {CY, "MATCH (n:A) SET n.q = 1"}}, true, 0},
    {{"CREATE INDEX FOR (n:L) ON (n.t)", "CREATE (:A {t: 'one'})"},
     {{CY, "MATCH (n:A) SET n.t = 'two'"}, {CY, "MATCH (n:A) SET n:L"}},
     true,
     0},
    {{"CREATE INDEX FOR (n:L) ON (n.t)", "CREATE (:A:L {t: 'one'})"},
     {{CY, "MATCH (n:A) SET n.t = 'two'"}, {CY, "MATCH (n:A) REMOVE n:L"}},
     true,
     0},
    {{"CREATE FULLTEXT INDEX words FOR (n:L) ON EACH [n.t]", "CREATE (:A {t: 'one'})"},
     {{CY, "MATCH (n:A) SET n.t = 'two'"}, {CY, "MATCH (n:A) SET n:L"}},
     true,
     0},
    {{"CREATE CONSTRAINT FOR (n:U) REQUIRE n.k IS UNIQUE"},
     {{CY, "CREATE (:U {k: 1, by: 1})"}, {CY, "CREATE (:U {k: 1, by: 2})"}},
     true,
     0},
    {{"CREATE CONSTRAINT FOR (n:U) REQUIRE n.k IS UNIQUE", "CREATE (:U {k: 1})"},
     {{CY, "MATCH (n:U {k: 1}) SET n.k = 2"}, {CY, "CREATE (:U {k: 2})"}},
     true,
     0},
    {{"INSERT DATA { GRAPH <e:g> { <e:a> <e:p> 1 } }"},
     {{SP, "INSERT DATA { GRAPH <e:g> { <e:b> <e:p> 2 } }"}, {SP, "DROP GRAPH <e:g>"}},
     true,
     SP},
    {{nullptr}, // no graph to drop
     {{SP, "INSERT DATA { GRAPH <e:g> { <e:a> <e:p> 1 } }"}, {SP, "DROP SILENT GRAPH <e:g>"}},
     false,
     0},
    {{"CREATE GRAPH g ANY", "USE g INSERT (:P {k: 1})"},
     {{GQ, "USE g INSERT (:P {k: 2})"}, {GQ, "DROP GRAPH g"}},
     true,
     GQ},
    {{"CREATE (:A {k: 1, p: 1, q: 1})"}, {{CY, "MATCH (n:A) SET n.p = 2"}, {CY, "MATCH (n:A) SET n.q = 2"}}, false, 0},
    {{"CREATE (:A {k: 1}), (:A {k: 2}), (:A {k: 3})"},
     {{CY, "MATCH (a:A {k: 1}), (b:A {k: 2}) CREATE (a)-[:R]->(b)"},
      {CY, "MATCH (a:A {k: 1}), (b:A {k: 3}) CREATE (a)-[:R]->(b)"}},
     false,
     0},
    {{"CREATE CONSTRAINT FOR (n:U) REQUIRE n.k IS UNIQUE"},
     {{CY, "CREATE (:U {k: 1})"}, {CY, "CREATE (:U {k: 2})"}},
     false,
     0},
    {{nullptr},
     {{SP, "INSERT DATA { GRAPH <e:g> { <e:a> <e:p> 1 } }"}, {SP, "INSERT DATA { GRAPH <e:h> { <e:b> <e:p> 2 } }"}},
     false,
     0},
};

/* Both at once, the second after the first commits, the second after the first rolls back. */
enum turn : uint8_t { TURN_TOGETHER, TURN_AFTER_COMMIT, TURN_AFTER_ROLLBACK, TURNS };

static cn_status side_run(cn_conn conn, struct side side)
{
    cn_stmt stmt;
    cn_result result;
    cn_batch batch;
    CN_TRY(cn_prepare(conn, side.lang, side.text, strlen(side.text), 0, &stmt, nullptr));
    cn_status status = cn_execute(stmt, &result, nullptr);
    if (status == CN_OK) {
        while ((status = cn_result_next(result, &batch, nullptr)) == CN_OK) cn_batch_release(batch);
        if (status == CN_EOF) status = CN_OK;
        cn_result_close(result);
    }
    cn_stmt_close(stmt);
    return status;
}

static bool whole(cn_conn conn)
{
    cn_result result;
    cn_batch batch;
    if (cn_check(conn, CN_CHECK_FULL, &result, nullptr) != CN_OK) return false;
    const cn_status status = cn_result_next(result, &batch, nullptr);
    if (status == CN_OK) cn_batch_release(batch);
    return cn_result_close(result) == CN_OK && status == CN_EOF;
}

/* The status of the second side, its commit included. */
static bool pair_run(const struct pair *pair, bool swapped, enum turn turn, cn_status *second)
{
    cn_db db;
    cn_conn conns[2];
    bool good = db_open_at(":memory:", &db) == CN_OK && cn_connect(db, &conns[0], nullptr) == CN_OK &&
                cn_connect(db, &conns[1], nullptr) == CN_OK;
    for (uint32_t i = 0; good && i < 3 && pair->setup[i] != nullptr; i++)
        good = side_run(conns[0], (struct side){pair->lang == 0 ? CY : pair->lang, pair->setup[i]}) == CN_OK;
    good = good && cn_begin(conns[0], 0, nullptr) == CN_OK && cn_begin(conns[1], 0, nullptr) == CN_OK;
    // Both have read, so both snapshots are from before either write.
    good = good && query_i64(conns[0], "MATCH (n) RETURN count(n)") == query_i64(conns[1], "MATCH (n) RETURN count(n)");
    good = good && side_run(conns[0], pair->sides[swapped]) == CN_OK;
    if (good && turn == TURN_AFTER_COMMIT) good = cn_commit(conns[0], nullptr, nullptr) == CN_OK;
    if (good && turn == TURN_AFTER_ROLLBACK) good = cn_rollback(conns[0]) == CN_OK;
    if (!good) return false;
    *second = side_run(conns[1], pair->sides[!swapped]);
    if (turn == TURN_TOGETHER) good = cn_commit(conns[0], nullptr, nullptr) == CN_OK;
    if (*second == CN_OK)
        *second = cn_commit(conns[1], nullptr, nullptr);
    else
        good = cn_rollback(conns[1]) == CN_OK && good;
    good = good && whole(conns[0]);
    return cn_disconnect(conns[0]) == CN_OK && cn_disconnect(conns[1]) == CN_OK && cn_close(db) == CN_OK && good;
}

CN_TEST(x_txn_pairs)
{
    static const char *const turns[] = {"together", "after its commit", "after its rollback"};
    for (uint32_t i = 0; i < sizeof pairs / sizeof *pairs * 2 * TURNS; i++) {
        const struct pair *pair = &pairs[i / (2 * TURNS)];
        const bool swapped = i % 2 != 0;
        const enum turn turn = (enum turn)(i / 2 % TURNS);
        const cn_status want = pair->conflicts && turn != TURN_AFTER_ROLLBACK ? CN_ERR_CONFLICT : CN_OK;
        cn_status second = CN_OK;
        const bool ran = pair_run(pair, swapped, turn, &second);
        if (!ran || second != want)
            printf("  %s\n  then %s, %s: status %u, want %u\n", pair->sides[swapped].text, pair->sides[!swapped].text,
                   turns[turn], second, want);
        CN_CHECK(ran && second == want);
    }
}

/* A transaction that has read a graph reads the same after a load has replaced it, and cannot write to it. */
CN_TEST(u_txn_graph_instance)
{
    char path[CN_TEST_PATH], csv[CN_TEST_PATH], text[CN_TEST_PATH + 64];
    cn_db db;
    cn_conn reader, loader;
    scratch_path(path, sizeof path, "instance");
    snprintf(csv, sizeof csv, "%s/instance_%lu.csv", CN_SCRATCH_DIR, cn_test_pid());
    FILE *file = fopen(csv, "wb");
    CN_CHECK(file != nullptr && fputs("id\n1\n2\n3\n", file) >= 0 && fclose(file) == 0);
    cn_open_options options = {.struct_size = sizeof options,
                               .flags = CN_OPEN_ALLOW_UNVERIFIED_FS,
                               .memory_limit = 256ull << 20,
                               .threads = 2,
                               .file_access = CN_FS_ALL};
    CN_CHECK(cn_open(path, strlen(path), &options, &db, nullptr) == CN_OK);
    CN_CHECK(cn_connect(db, &reader, nullptr) == CN_OK && cn_connect(db, &loader, nullptr) == CN_OK);
    snprintf(text, sizeof text, "COPY T FROM '%s' {key: 'id', header: true}", csv);
    CN_CHECK(cn_begin(reader, 0, nullptr) == CN_OK && query_i64(reader, "MATCH (n:T) RETURN count(n)") == 0);
    CN_CHECK(exec_text(loader, text) == CN_OK && query_i64(loader, "MATCH (n:T) RETURN count(n)") == 3);
    CN_CHECK(query_i64(reader, "MATCH (n:T) RETURN count(n)") == 0);
    CN_CHECK(query_i64(reader, "MATCH (n) RETURN count(n)") == 0);
    CN_CHECK(exec_text(reader, "CREATE (:T {id: 9})") == CN_ERR_CONFLICT && cn_rollback(reader) == CN_OK);
    CN_CHECK(query_i64(reader, "MATCH (n:T) RETURN count(n)") == 3);
    CN_CHECK(cn_disconnect(reader) == CN_OK && cn_disconnect(loader) == CN_OK && cn_close(db) == CN_OK);
    cn_test_remove(path);
    cn_test_remove(csv);
}
