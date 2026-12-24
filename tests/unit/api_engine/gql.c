/* GQL through cn_prepare: the graphs of the catalog, USE and the session graph, the transaction commands of a program
 * and the GQLSTATUS of its errors. */
#include "engine_test.h"

static uint32_t last_rows; // rows of the last program gql_run ran

/* Runs a GQL program to its end. *first gets the int64 of its first cell (-1 for none) and code gets the GQLSTATUS of
 * its error. Returns the status of the first call that failed. */
static cn_status gql_run(cn_conn conn, cn_stmt *kept, const char *text, int64_t *first, char *code)
{
    cn_stmt stmt = {0};
    cn_result result;
    cn_batch batch;
    cn_error error;
    *first = -1;
    code[0] = '\0';
    last_rows = 0;
    cn_status status =
        kept != nullptr && kept->v != 0 ? CN_OK : cn_prepare(conn, CN_LANG_GQL, text, strlen(text), 0, &stmt, &error);
    if (kept != nullptr && kept->v != 0) stmt = *kept;
    if (status == CN_OK) status = cn_execute(stmt, &result, &error);
    if (status == CN_OK) {
        bool head = true;
        while ((status = cn_result_next(result, &batch, nullptr)) == CN_OK) {
            cn_value cell;
            uint32_t rows = 0;
            if (cn_batch_rows(batch, &rows) == CN_OK) last_rows += rows;
            if (head && cn_batch_value(batch, 0, 0, &cell) == CN_OK && cell.type == CN_TYPE_INT64) *first = cell.u.i64;
            head = false;
            cn_batch_release(batch);
        }
        if (status == CN_EOF) status = CN_OK;
        if (cn_result_close(result) != CN_OK && status == CN_OK) status = CN_ERR_INTERNAL;
    } else {
        snprintf(code, 6, "%s", cn_error_language_code(&error));
    }
    if (kept != nullptr)
        *kept = stmt;
    else if (stmt.v != 0 && cn_stmt_close(stmt) != CN_OK && status == CN_OK)
        status = CN_ERR_INTERNAL;
    return status;
}

static bool gives(cn_conn conn, const char *text, int64_t want)
{
    int64_t got = 0;
    char code[6];
    return gql_run(conn, nullptr, text, &got, code) == CN_OK && got == want;
}

static bool fails(cn_conn conn, const char *text, cn_status want, const char *want_code)
{
    int64_t got = 0;
    char code[6];
    cn_status status = gql_run(conn, nullptr, text, &got, code);
    if (status != want || strcmp(code, want_code) != 0) printf("  %s: %d %s\n", text, (int)status, code);
    return status == want && strcmp(code, want_code) == 0;
}

/* A graph made with CREATE GRAPH holds its own nodes. USE and SESSION SET GRAPH read it, and the default graph keeps
 * its own nodes. A prepared statement follows the session graph. */
CN_TEST(u_api_engine_gql_graphs)
{
    char path[CN_TEST_PATH];
    cn_db database;
    cn_conn conn;
    scratch_path(path, sizeof path, "gql_graphs");
    CN_CHECK(db_open_at(path, &database) == CN_OK && cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(gives(conn, "RETURN ABS(DURATION('-P1D')).days AS d", 1));
    CN_CHECK(gives(conn, "FOR x IN [2, 2, 2] RETURN x GROUP BY x", 2) && last_rows == 1);
    CN_CHECK(gives(conn, "FOR x IN [1, 1, 2] RETURN x GROUP BY x", 1) && last_rows == 2);
    CN_CHECK(gives(conn, "FOR x IN [3, 4] RETURN 7 AS n GROUP BY ()", 7) && last_rows == 1);
    CN_CHECK(gives(conn, "FOR x IN [3, 3] RETURN x + 1 AS y, x GROUP BY x", 4) && last_rows == 1);
    CN_CHECK(fails(conn, "FOR x IN [1, 1] LET y = x RETURN x, y, count(*) AS c GROUP BY x", CN_ERR_SEMANTIC, "42000"));
    CN_CHECK(gives(conn, "INSERT (:P {k: 1}), (:P {k: 2})", -1));
    CN_CHECK(gives(conn, "CREATE GRAPH g ANY", -1) && last_rows == 0);
    CN_CHECK(fails(conn, "CREATE GRAPH g ANY", CN_ERR_SEMANTIC, "42000"));
    CN_CHECK(gives(conn, "CREATE GRAPH IF NOT EXISTS g ANY", -1));
    CN_CHECK(gives(conn, "USE g INSERT (:P {k: 3})", -1));
    CN_CHECK(gives(conn, "USE g MATCH (n:P) RETURN count(*) AS c", 1));
    CN_CHECK(gives(conn, "MATCH (n:P) RETURN count(*) AS c", 2));
    cn_stmt kept = {0};
    int64_t got = 0;
    char code[6];
    CN_CHECK(gql_run(conn, &kept, "MATCH (n:P) RETURN count(*) AS c", &got, code) == CN_OK && got == 2);
    CN_CHECK(gives(conn, "SESSION SET GRAPH g", -1) && last_rows == 0);
    CN_CHECK(gives(conn, "MATCH (n:P) RETURN count(*) AS c", 1));
    CN_CHECK(gql_run(conn, &kept, nullptr, &got, code) == CN_OK && got == 1);
    CN_CHECK(gives(conn, "USE HOME_GRAPH MATCH (n:P) RETURN count(*) AS c", 2));
    CN_CHECK(gives(conn, "SESSION RESET", -1));
    CN_CHECK(gql_run(conn, &kept, nullptr, &got, code) == CN_OK && got == 2);
    CN_CHECK(cn_stmt_close(kept) == CN_OK);
    CN_CHECK(gives(conn, "CREATE GRAPH h LIKE g", -1));
    static char name[40001], query[40100];
    memset(name, 'x', sizeof name - 1);
    snprintf(query, sizeof query, "CREATE GRAPH %s ANY", name);
    CN_CHECK(gives(conn, query, -1));
    snprintf(query, sizeof query, "USE %s INSERT (:Tall)", name);
    CN_CHECK(gives(conn, query, -1));
    snprintf(query, sizeof query, "SESSION SET GRAPH %s", name);
    CN_CHECK(gives(conn, query, -1));
    CN_CHECK(gives(conn, "MATCH (n:Tall) RETURN count(*) AS c", 1));
    CN_CHECK(gives(conn, "SESSION RESET", -1));
    CN_CHECK(gives(conn, "MATCH (n:Tall) RETURN count(*) AS c", 0));
    CN_CHECK(gives(conn, "USE h MATCH (n) RETURN count(*) AS c", 0));
    CN_CHECK(gives(conn, "DROP GRAPH g DROP GRAPH h", -1));
    CN_CHECK(fails(conn, "USE g MATCH (n) RETURN n", CN_ERR_ENTITY_NOT_FOUND, "42000"));
    CN_CHECK(fails(conn, "DROP GRAPH g", CN_ERR_ENTITY_NOT_FOUND, "42000"));
    CN_CHECK(gives(conn, "DROP GRAPH IF EXISTS g", -1));
    CN_CHECK(fails(conn, "CREATE GRAPH g :: { (:A) }", CN_ERR_UNSUPPORTED, "0A000"));
    CN_CHECK(fails(conn, "MATCH (n RETURN n", CN_ERR_SYNTAX, "42000"));
    CN_CHECK(fails(conn, "FOR x IN [0] RETURN 1 / x AS y", CN_ERR_ARGUMENT, "22012"));
    cn_stmt stmt;
    CN_CHECK(cn_prepare(conn, 3, "RETURN 1", 8, 0, &stmt, nullptr) == CN_ERR_ARGUMENT);
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database) && cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(path) != 0);
}

/* START TRANSACTION opens a transaction on the connection, and COMMIT and ROLLBACK end it. A COMMIT with none open ends
 * the one that its program began. */
CN_TEST(u_api_engine_gql_transactions)
{
    char path[CN_TEST_PATH];
    cn_db database;
    cn_conn conn;
    scratch_path(path, sizeof path, "gql_transactions");
    CN_CHECK(db_open_at(path, &database) == CN_OK && cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(gives(conn, "START TRANSACTION INSERT (:P) ROLLBACK", -1));
    CN_CHECK(gives(conn, "MATCH (n:P) RETURN count(*) AS c", 0));
    CN_CHECK(gives(conn, "INSERT (:P) COMMIT", -1));
    CN_CHECK(gives(conn, "START TRANSACTION", -1));
    CN_CHECK(fails(conn, "START TRANSACTION", CN_ERR_MISUSE, "25G01"));
    CN_CHECK(gives(conn, "INSERT (:P)", -1));
    CN_CHECK(gives(conn, "MATCH (n:P) RETURN count(*) AS c COMMIT", 2));
    CN_CHECK(cn_commit(conn, nullptr, nullptr) == CN_ERR_MISUSE);
    CN_CHECK(gives(conn, "START TRANSACTION INSERT (:P)", -1));
    CN_CHECK(gives(conn, "ROLLBACK", -1));
    CN_CHECK(gives(conn, "MATCH (n:P) RETURN count(*) AS c", 2));
    CN_CHECK(fails(conn, "START TRANSACTION READ ONLY INSERT (:P)", CN_ERR_NOT_ALLOWED, "25G03"));
    CN_CHECK(cn_commit(conn, nullptr, nullptr) == CN_ERR_MISUSE);
    CN_CHECK(gives(conn, "START TRANSACTION INSERT (:P) SESSION CLOSE", -1));
    CN_CHECK(gives(conn, "MATCH (n:P) RETURN count(*) AS c", 2));
    CN_CHECK(gives(conn, "MATCH (n:P) RETURN n COMMIT", -1));
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database) && cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(path) != 0);
}
