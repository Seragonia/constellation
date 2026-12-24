/* Restricted connections, and the single open result of a statement, over the real engine. */
#include "engine_test.h"

/* The integer in the first cell of the one row of a statement, or -1 when it fails. */
static int64_t count_of(cn_conn conn, const char *text)
{
    cn_stmt stmt;
    cn_result result;
    cn_batch batch;
    cn_value value;
    int64_t got = -1;
    if (cn_prepare(conn, CN_LANG_OPENCYPHER, text, strlen(text), 0, &stmt, nullptr) != CN_OK) return -1;
    if (cn_execute(stmt, &result, nullptr) == CN_OK) {
        if (cn_result_next(result, &batch, nullptr) == CN_OK) {
            if (cn_batch_value(batch, 0, 0, &value) == CN_OK && value.type == CN_TYPE_INT64) got = value.u.i64;
            cn_batch_release(batch);
        }
        cn_result_close(result);
    }
    cn_stmt_close(stmt);
    return got;
}

static cn_status run_flagged(cn_conn conn, const char *text, uint32_t flags)
{
    cn_stmt stmt;
    cn_result result;
    cn_status status = cn_prepare(conn, CN_LANG_OPENCYPHER, text, strlen(text), flags, &stmt, nullptr);
    if (status != CN_OK) return status;
    status = cn_execute(stmt, &result, nullptr);
    if (status == CN_OK) cn_result_close(result);
    cn_stmt_close(stmt);
    return status;
}

/* A read-only connection refuses writes, a read-write cn_begin, PROFILE of a write and a COPY from a readable file,
 * each with CN_ERR_NOT_ALLOWED and no change. templates-only refuses cn_prepare and runs a template with a typed
 * parameter. No call lifts a restriction. Restricting a connection whose open transaction wrote is CN_ERR_MISUSE. */
CN_TEST(u_api_restrict)
{
    char path[CN_TEST_PATH], csv[CN_TEST_PATH], text[CN_TEST_PATH + 96];
    cn_db database;
    cn_conn conn, other;
    cn_stmt stmt;
    scratch_path(path, sizeof path, "restrict");
    snprintf(csv, sizeof csv, "%s/restrict_%lu.csv", CN_SCRATCH_DIR, cn_test_pid());
    FILE *file = fopen(csv, "wb");
    CN_CHECK(file != nullptr && fputs("id\n7\n8\n", file) >= 0 && fclose(file) == 0);
    cn_open_options options = {.flags = CN_OPEN_ALLOW_UNVERIFIED_FS,
                               .struct_size = sizeof options,
                               .busy_timeout_ms = UINT32_MAX,
                               .memory_limit = 256ull << 20,
                               .threads = 2,
                               .file_access = CN_FS_ALL};
    CN_CHECK(cn_open(path, strlen(path), &options, &database, nullptr) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK && cn_connect(database, &other, nullptr) == CN_OK);
    CN_CHECK(exec_text(conn, "CREATE (:T {k: 1})") == CN_OK);
    CN_CHECK(cn_template_add(database, "by_k", 4, CN_LANG_OPENCYPHER, "MATCH (n:T) WHERE n.k = $k RETURN count(n)",
                             strlen("MATCH (n:T) WHERE n.k = $k RETURN count(n)"), nullptr) == CN_OK);

    CN_CHECK(cn_conn_restrict(conn, CN_CONN_READ_ONLY) == CN_OK);
    CN_CHECK(exec_text(conn, "CREATE (:T {k: 2})") == CN_ERR_NOT_ALLOWED);
    CN_CHECK(run_flagged(conn, "CREATE (:T {k: 3})", CN_PROFILE) == CN_ERR_NOT_ALLOWED);
    snprintf(text, sizeof text, "COPY T FROM '%s' {key: 'id', header: true}", csv);
    CN_CHECK(exec_text(conn, text) == CN_ERR_NOT_ALLOWED);
    CN_CHECK(cn_begin(conn, 0, nullptr) == CN_ERR_NOT_ALLOWED);
    CN_CHECK(cn_begin(conn, CN_TXN_READ_ONLY, nullptr) == CN_OK && cn_rollback(conn) == CN_OK);
    CN_CHECK(count_of(conn, "MATCH (n:T) RETURN count(n)") == 1);
    CN_CHECK(count_of(other, "MATCH (n:T) RETURN count(n)") == 1);

    CN_CHECK(cn_conn_restrict(conn, 0) == CN_ERR_ARGUMENT);
    CN_CHECK(cn_conn_restrict(conn, CN_CONN_TEMPLATES_ONLY) == CN_OK);
    CN_CHECK(cn_prepare(conn, CN_LANG_OPENCYPHER, "RETURN 1", 8, 0, &stmt, nullptr) == CN_ERR_NOT_ALLOWED);
    CN_CHECK(cn_template_prepare(conn, "by_k", 4, &stmt, nullptr) == CN_OK);
    CN_CHECK(cn_bind_text(stmt, "k", 1, CN_TYPE_INT64, "1", 1, nullptr) == CN_OK);
    cn_result result;
    cn_batch batch;
    cn_value value;
    CN_CHECK(cn_execute(stmt, &result, nullptr) == CN_OK && cn_result_next(result, &batch, nullptr) == CN_OK);
    CN_CHECK(cn_batch_value(batch, 0, 0, &value) == CN_OK && value.type == CN_TYPE_INT64 && value.u.i64 == 1);
    CN_CHECK(cn_batch_release(batch) == CN_OK && cn_result_close(result) == CN_OK && cn_stmt_close(stmt) == CN_OK);
    CN_CHECK(cn_conn_restrict(conn, CN_CONN_READ_ONLY) == CN_OK);
    CN_CHECK(cn_prepare(conn, CN_LANG_OPENCYPHER, "RETURN 1", 8, 0, &stmt, nullptr) == CN_ERR_NOT_ALLOWED);

    CN_CHECK(cn_begin(other, 0, nullptr) == CN_OK && exec_text(other, "CREATE (:T {k: 4})") == CN_OK);
    CN_CHECK(cn_conn_restrict(other, CN_CONN_READ_ONLY) == CN_ERR_MISUSE);
    CN_CHECK(cn_rollback(other) == CN_OK);
    CN_CHECK(count_of(other, "MATCH (n:T) RETURN count(n)") == 1);
    CN_CHECK(cn_disconnect(conn) == CN_OK && cn_disconnect(other) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK && cn_test_remove(path) != 0 && cn_test_remove(csv) != 0);
}

/* A second cn_execute while the statement's result is open is CN_ERR_MISUSE. A bind made at that point changes only the
 * next execution. */
CN_TEST(u_api_one_result)
{
    char path[CN_TEST_PATH];
    cn_db database;
    cn_conn conn;
    cn_stmt stmt;
    cn_result result, second;
    cn_batch batch;
    cn_value value;
    scratch_path(path, sizeof path, "one_result");
    CN_CHECK(db_open_at(path, &database) == CN_OK && cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(cn_prepare(conn, CN_LANG_OPENCYPHER, "UNWIND range(1, 3) AS i RETURN i * $m", 37, 0, &stmt, nullptr) ==
             CN_OK);
    CN_CHECK(cn_bind_text(stmt, "m", 1, CN_TYPE_INT64, "10", 2, nullptr) == CN_OK);
    CN_CHECK(cn_execute(stmt, &result, nullptr) == CN_OK);
    CN_CHECK(cn_execute(stmt, &second, nullptr) == CN_ERR_MISUSE && second.v == 0);
    CN_CHECK(cn_bind_text(stmt, "m", 1, CN_TYPE_INT64, "100", 3, nullptr) == CN_OK);
    CN_CHECK(cn_result_next(result, &batch, nullptr) == CN_OK);
    CN_CHECK(cn_batch_value(batch, 0, 2, &value) == CN_OK && value.u.i64 == 30);
    CN_CHECK(cn_batch_release(batch) == CN_OK && cn_result_close(result) == CN_OK);
    CN_CHECK(cn_execute(stmt, &result, nullptr) == CN_OK && cn_result_next(result, &batch, nullptr) == CN_OK);
    CN_CHECK(cn_batch_value(batch, 0, 2, &value) == CN_OK && value.u.i64 == 300);
    CN_CHECK(cn_batch_release(batch) == CN_OK && cn_result_close(result) == CN_OK && cn_stmt_close(stmt) == CN_OK);
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database) && cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(path) != 0);
}
