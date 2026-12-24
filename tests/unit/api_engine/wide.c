/* A statement with 10,000 parameters and 10,000 result columns. */
#include "engine_test.h"

enum { WIDE_N = 10000 };

static char wide_text[WIDE_N * 20];

static bool cell_int(cn_batch batch, uint32_t col, int64_t want)
{
    cn_value v;
    return cn_batch_value(batch, col, 0, &v) == CN_OK && v.type == CN_TYPE_INT64 && v.u.i64 == want;
}

/* Every parameter is named and bound, and every column is named and read, including those in the overflow column of a
 * wide row. A short string there reads back whole while the batch is held. */
CN_TEST(u_api_engine_wide_statement)
{
    char path[CN_TEST_PATH];
    cn_db database;
    cn_conn conn;
    cn_stmt stmt;
    cn_result result;
    cn_batch batch;
    scratch_path(path, sizeof path, "wide_statement");
    CN_CHECK(db_open_at(path, &database) == CN_OK && cn_connect(database, &conn, nullptr) == CN_OK);
    size_t len = (size_t)snprintf(wide_text, sizeof wide_text, "RETURN ");
    for (uint32_t i = 0; i < WIDE_N; i++)
        len += (size_t)snprintf(wide_text + len, sizeof wide_text - len, "%s$p%u AS c%u", i == 0 ? "" : ", ", i, i);
    CN_CHECK(cn_prepare(conn, CN_LANG_OPENCYPHER, wide_text, len, 0, &stmt, nullptr) == CN_OK);
    uint32_t n = 0;
    CN_CHECK(cn_stmt_param_count(stmt, &n) == CN_OK && n == WIDE_N);
    char name[16];
    uint64_t name_len = 0;
    CN_CHECK(cn_stmt_param_name(stmt, WIDE_N - 1, 0, name, sizeof name, &n, &name_len) == CN_OK && n == 5 &&
             memcmp(name, "p9999", 5) == 0);
    char text[600];
    memset(text, 'x', sizeof text);
    for (uint32_t i = 0; i < WIDE_N; i++) {
        int k = snprintf(name, sizeof name, "p%u", i);
        cn_value v = {.type = CN_TYPE_INT64, .u.i64 = i};
        if (i == WIDE_N - 2) v = (cn_value){.type = CN_TYPE_STRING, .u.bytes = {(const uint8_t *)text, sizeof text}};
        CN_CHECK(cn_bind_value(stmt, name, (uint64_t)k, &v) == CN_OK);
    }
    CN_CHECK(cn_execute(stmt, &result, nullptr) == CN_OK);
    CN_CHECK(cn_result_column_count(result, &n) == CN_OK && n == WIDE_N);
    CN_CHECK(cn_result_column_name(result, WIDE_N - 1, 0, name, sizeof name, &n) == CN_OK && n == 5 &&
             memcmp(name, "c9999", 5) == 0);
    CN_CHECK(cn_result_next(result, &batch, nullptr) == CN_OK);
    CN_CHECK(cell_int(batch, 0, 0) && cell_int(batch, 510, 510) && cell_int(batch, 511, 511) &&
             cell_int(batch, 4000, 4000) && cell_int(batch, WIDE_N - 1, WIDE_N - 1));
    cn_value s;
    CN_CHECK(cn_batch_value(batch, WIDE_N - 2, 0, &s) == CN_OK && s.type == CN_TYPE_STRING);
    CN_CHECK(cell_int(batch, WIDE_N - 3, WIDE_N - 3));
    CN_CHECK(s.u.bytes.len == sizeof text && memcmp(s.u.bytes.ptr, text, sizeof text) == 0);
    CN_CHECK(cn_batch_value(batch, WIDE_N, 0, &s) == CN_ERR_ARGUMENT);
    CN_CHECK(cn_batch_release(batch) == CN_OK && cn_result_close(result) == CN_OK && cn_stmt_close(stmt) == CN_OK);
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database) && cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(path) != 0);
}
