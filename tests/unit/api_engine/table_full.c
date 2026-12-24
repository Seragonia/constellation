/* A full handle table: cn_execute and cn_result_next refuse with CN_ERR_BUSY before anything runs or leaves the result,
 * so the retry the error invites neither repeats a write nor skips rows. */
#include "engine_test.h"

enum : uint32_t { ALIASES_MAX = 1u << 20 };

/* A small memory limit gives a small handle table to fill, still with room for a few statements. */
static cn_status small_open(const char *path, cn_db *out)
{
    static uint64_t limit;
    if (limit == 0) limit = api_minimum_memory(2) > (32ull << 20) ? api_minimum_memory(2) : 32ull << 20;
    cn_open_options options = {
        .flags = CN_OPEN_ALLOW_UNVERIFIED_FS, .struct_size = sizeof options, .memory_limit = limit, .threads = 2};
    return cn_open(path, strlen(path), &options, out, nullptr);
}

/* Opens aliases of the open database at path until the table is full: their count, 0 on any other failure. */
static uint32_t fill_table(const char *path, cn_db *aliases)
{
    uint32_t n = 0;
    for (;;) {
        cn_status status = n == ALIASES_MAX ? CN_ERR_INTERNAL : small_open(path, &aliases[n]);
        if (status == CN_ERR_BUSY) return n;
        if (status != CN_OK) return 0;
        n++;
    }
}

static void close_aliases(cn_db *aliases, uint32_t n)
{
    for (uint32_t i = 0; i < n; i++) (void)cn_close(aliases[i]);
}

/* Executes stmt with the table full: CN_ERR_BUSY, retryable, and nothing written; then with one slot free (two when
 * the statement returns rows, for its batch) the retry writes. */
static bool busy_then_once(const char *path, cn_conn conn, cn_stmt stmt, bool rows, cn_db *aliases)
{
    cn_error error;
    cn_result result;
    uint32_t n = fill_table(path, aliases);
    bool ok = n > 2 && cn_execute(stmt, &result, &error) == CN_ERR_BUSY && cn_error_retryable(&error) == 1;
    close_aliases(aliases, n);
    ok = ok && query_i64(conn, "MATCH (r:Receipt) RETURN count(r)") == 1;
    n = ok ? fill_table(path, aliases) : 0;
    ok = n > 2;
    close_aliases(aliases, rows ? 2 : 1);
    ok = ok && cn_execute(stmt, &result, nullptr) == CN_OK;
    if (ok && rows) {
        cn_batch batch;
        cn_value value;
        ok = cn_result_next(result, &batch, nullptr) == CN_OK && cn_batch_value(batch, 0, 0, &value) == CN_OK &&
             value.type == CN_TYPE_INT64 && value.u.i64 == 2;
        if (ok) (void)cn_batch_release(batch);
    }
    if (ok) ok = cn_result_close(result) == CN_OK;
    if (n > 2) close_aliases(aliases + (rows ? 2 : 1), n - (rows ? 2 : 1));
    return ok;
}

/* A write refused for a full table wrote nothing, and its one retry writes once: the receipt count across a reopen
 * grows by exactly one, for a write without rows and one returning rows. */
CN_TEST(u_api_engine_execute_table_full)
{
    char path[CN_TEST_PATH];
    cn_db database;
    cn_conn conn;
    cn_stmt stmt;
    cn_db *aliases = malloc(sizeof *aliases * ALIASES_MAX);
    CN_CHECK(aliases != nullptr);
    static const char *const texts[] = {"CREATE (:Receipt)", "CREATE (r:Receipt {k: 2}) RETURN r.k AS k"};
    for (uint32_t i = 0; i < 2; i++) {
        scratch_path(path, sizeof path, "table_full_execute");
        CN_CHECK(small_open(path, &database) == CN_OK && cn_connect(database, &conn, nullptr) == CN_OK);
        CN_CHECK(exec_text(conn, "CREATE (:Receipt {k: 1})") == CN_OK);
        CN_CHECK(cn_prepare(conn, CN_LANG_OPENCYPHER, texts[i], strlen(texts[i]), 0, &stmt, nullptr) == CN_OK);
        CN_CHECK(busy_then_once(path, conn, stmt, i == 1, aliases));
        CN_CHECK(cn_stmt_close(stmt) == CN_OK && cn_disconnect(conn) == CN_OK);
        CN_CHECK(all_closed(database) && cn_close(database) == CN_OK);
        CN_CHECK(small_open(path, &database) == CN_OK && cn_connect(database, &conn, nullptr) == CN_OK);
        CN_CHECK(query_i64(conn, "MATCH (r:Receipt) RETURN count(r)") == 2);
        CN_CHECK(cn_disconnect(conn) == CN_OK && cn_close(database) == CN_OK);
        CN_CHECK(cn_test_remove(path));
    }
    free(aliases);
}

/* Reads every row of stmt's result, x from 1 to n; before batch busy_at the table is full and the fetch must be
 * CN_ERR_BUSY. True when the rows came in order, each once, then CN_EOF. */
static bool rows_in_order(const char *path, cn_stmt stmt, int64_t n, uint32_t busy_at, cn_db *aliases)
{
    cn_result result;
    if (cn_execute(stmt, &result, nullptr) != CN_OK) return false;
    int64_t next = 1;
    bool ok = true, refused = busy_at == UINT32_MAX;
    for (uint32_t index = 0; ok; index++) {
        cn_batch batch;
        if (index == busy_at) {
            cn_error error;
            uint32_t filled = fill_table(path, aliases);
            ok =
                filled != 0 && cn_result_next(result, &batch, &error) == CN_ERR_BUSY && cn_error_retryable(&error) == 1;
            close_aliases(aliases, filled);
            refused = true;
        }
        cn_status status = ok ? cn_result_next(result, &batch, nullptr) : CN_ERR_INTERNAL;
        if (status == CN_EOF) {
            ok = next == n + 1 && cn_result_next(result, &batch, nullptr) == CN_EOF;
            break;
        }
        const int64_t *data = nullptr;
        const uint8_t *valid = nullptr;
        uint32_t rows = 0;
        ok = status == CN_OK && cn_batch_rows(batch, &rows) == CN_OK &&
             cn_batch_column_int64(batch, 0, &data, &valid) == CN_OK;
        for (uint32_t row = 0; ok && row < rows; row++) ok = data[row] == next++;
        if (status == CN_OK) (void)cn_batch_release(batch);
    }
    return cn_result_close(result) == CN_OK && ok && refused;
}

/* A fetch refused for a full table, before the first batch and before a middle one, leaves its batch for the retry:
 * the rows match a run with free slots, in order, to the end. */
CN_TEST(u_api_engine_next_table_full)
{
    char path[CN_TEST_PATH];
    cn_db database;
    cn_conn conn;
    cn_stmt one, many;
    cn_db *aliases = malloc(sizeof *aliases * ALIASES_MAX);
    CN_CHECK(aliases != nullptr);
    scratch_path(path, sizeof path, "table_full_next");
    CN_CHECK(small_open(path, &database) == CN_OK && cn_connect(database, &conn, nullptr) == CN_OK);
    static const char one_text[] = "RETURN 1 AS x";
    static const char many_text[] = "UNWIND range(1, 200000) AS x RETURN x";
    CN_CHECK(cn_prepare(conn, CN_LANG_OPENCYPHER, one_text, strlen(one_text), 0, &one, nullptr) == CN_OK);
    CN_CHECK(cn_prepare(conn, CN_LANG_OPENCYPHER, many_text, strlen(many_text), 0, &many, nullptr) == CN_OK);
    CN_CHECK(rows_in_order(path, one, 1, UINT32_MAX, aliases));
    CN_CHECK(rows_in_order(path, one, 1, 0, aliases));
    CN_CHECK(rows_in_order(path, many, 200000, UINT32_MAX, aliases));
    CN_CHECK(rows_in_order(path, many, 200000, 0, aliases));
    CN_CHECK(rows_in_order(path, many, 200000, 3, aliases));
    CN_CHECK(cn_stmt_close(one) == CN_OK && cn_stmt_close(many) == CN_OK && cn_disconnect(conn) == CN_OK);
    CN_CHECK(all_closed(database) && cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(path));
    free(aliases);
}
