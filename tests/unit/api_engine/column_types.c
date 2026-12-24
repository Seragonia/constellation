/* cn_result_column's declared type: the plan's type of the column, or CN_TYPE_ANY. */
#include "engine_test.h"

/* The declared type of each column of the statement's result, and the sum of the integers in its first column. */
static bool column_types(cn_conn conn, const char *text, uint32_t n, const uint32_t *want, int64_t want_sum)
{
    cn_stmt stmt;
    cn_result result;
    cn_batch batch;
    int64_t sum = 0;
    bool ok = cn_prepare(conn, CN_LANG_OPENCYPHER, text, strlen(text), 0, &stmt, nullptr) == CN_OK;
    if (ok && strstr(text, "$p") != nullptr) {
        const cn_value one = {.type = CN_TYPE_INT64, .u.i64 = 1};
        ok = cn_bind_value(stmt, "p", 1, &one) == CN_OK;
    }
    static cn_error error;
    cn_status run = ok ? cn_execute(stmt, &result, &error) : CN_ERR_ARGUMENT;
    if (run != CN_OK) {
        printf("  %s: status %d %s\n", text, (int)run, ok ? cn_error_message(&error) : "at prepare");
        return false;
    }
    for (uint32_t i = 0; ok && i < n; i++) {
        uint32_t type = UINT32_MAX;
        ok = cn_result_column(result, i, nullptr, &type) == CN_OK;
        if (ok && type != want[i]) {
            printf("  %s: column %u is type %u, want %u\n", text, i, type, want[i]);
            ok = false;
        }
    }
    for (cn_status status = CN_OK; ok;) {
        status = cn_result_next(result, &batch, nullptr);
        if (status == CN_EOF) break;
        ok = status == CN_OK;
        if (!ok) printf("  %s: next status %d\n", text, (int)status);
        uint32_t rows = 0;
        ok = ok && cn_batch_rows(batch, &rows) == CN_OK;
        for (uint32_t row = 0; ok && row < rows; row++) {
            cn_value value;
            ok = cn_batch_value(batch, 0, row, &value) == CN_OK;
            if (ok && value.type == CN_TYPE_INT64) sum += value.u.i64;
        }
        ok = cn_batch_release(batch) == CN_OK && ok;
    }
    if (ok && sum != want_sum) {
        printf("  %s: sum %lld, want %lld\n", text, (long long)sum, (long long)want_sum);
        ok = false;
    }
    return cn_result_close(result) == CN_OK && cn_stmt_close(stmt) == CN_OK && ok;
}

/* Items of one type give that type, leaving null aside. Mixed items, an unknown parameter and a computed list give
 * any. */
CN_TEST(u_api_engine_column_types)
{
    char path[CN_TEST_PATH];
    cn_db database;
    cn_conn conn;
    scratch_path(path, sizeof path, "column_types");
    CN_CHECK(db_open_at(path, &database) == CN_OK && cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(column_types(conn, "UNWIND range(1, 3) AS i RETURN i", 1, (uint32_t[]){CN_TYPE_INT64}, 6));
    CN_CHECK(column_types(conn, "UNWIND [4, null, 5] AS i RETURN i", 1, (uint32_t[]){CN_TYPE_INT64}, 9));
    CN_CHECK(column_types(conn, "UNWIND [true, false] AS b RETURN b", 1, (uint32_t[]){CN_TYPE_BOOL}, 0));
    CN_CHECK(column_types(conn, "UNWIND [1.5, 2.5] AS f RETURN f", 1, (uint32_t[]){CN_TYPE_FLOAT64}, 0));
    CN_CHECK(column_types(conn, "UNWIND ['a', 'b'] AS s RETURN s", 1, (uint32_t[]){CN_TYPE_STRING}, 0));
    CN_CHECK(column_types(conn, "UNWIND [7, 'a'] AS x RETURN x", 1, (uint32_t[]){CN_TYPE_ANY}, 7));
    CN_CHECK(column_types(conn, "UNWIND [$p, 2] AS x RETURN x", 1, (uint32_t[]){CN_TYPE_ANY}, 3));
    CN_CHECK(column_types(conn, "UNWIND [2 ^ 2, 3] AS x RETURN x", 1, (uint32_t[]){CN_TYPE_ANY}, 3));
    CN_CHECK(column_types(conn, "UNWIND [2 ^ 2] AS x RETURN x", 1, (uint32_t[]){CN_TYPE_FLOAT64}, 0));
    CN_CHECK(column_types(conn, "UNWIND range(1, 2) AS i UNWIND range(1, i) AS j RETURN j, i", 2,
                          (uint32_t[]){CN_TYPE_INT64, CN_TYPE_INT64}, 4));
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database) && cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(path));
}
