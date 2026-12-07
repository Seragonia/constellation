/* cn_bind_text with CN_TYPE_JSON, and long strings bound as text. */
#include <stdlib.h>

#include "engine_test.h"

/* The int64 cells of the one row text returns with parameter j bound from json, or the first failing status. */
static cn_status json_row(cn_conn conn, const char *text, const char *json, size_t json_len, int64_t *cells,
                          uint32_t n)
{
    cn_stmt stmt;
    cn_result result;
    cn_batch batch;
    cn_status status = cn_prepare(conn, CN_LANG_OPENCYPHER, text, strlen(text), 0, &stmt, nullptr);
    if (status != CN_OK) return status;
    status = cn_bind_text(stmt, "j", 1, CN_TYPE_JSON, json, json_len, nullptr);
    if (status == CN_OK) status = cn_execute(stmt, &result, nullptr);
    if (status == CN_OK) {
        status = cn_result_next(result, &batch, nullptr);
        for (uint32_t i = 0; i < n && status == CN_OK; i++) {
            cn_value value;
            status = cn_batch_value(batch, i, 0, &value);
            cells[i] = value.type == CN_TYPE_INT64 ? value.u.i64 : value.type == CN_TYPE_BOOL ? value.u.boolean : -1;
        }
        if (status == CN_OK) status = cn_batch_release(batch);
        (void)cn_result_close(result);
    }
    (void)cn_stmt_close(stmt);
    return status;
}

/* Objects come back keyed by their decoded keys in any order written, numbers as int64, decimal or float64, escapes
 * decoded; a 1,000-level nesting, a 20,000-item array and a 100,000-byte escaped string bind; malformed text, a
 * scalar and a repeated key are refused. A 5,000-byte string binds as CN_TYPE_STRING text. */
CN_TEST(u_api_engine_bind_json)
{
    char path[MAX_PATH];
    cn_db database;
    cn_conn conn;
    int64_t cells[8];
    scratch_path(path, sizeof path, "bind_json");
    CN_CHECK(db_open_at(path, &database) == CN_OK && cn_connect(database, &conn, nullptr) == CN_OK);

    const char *doc = " {\"b\": [1, 2.5, \"x\\u00e9\\ud83d\\ude00\\n\", true, null, {\"z\": 1, \"a\": 2}], "
                      "\"a\": 12345678901234567890123, \"\": -7} ";
    CN_CHECK(json_row(conn,
                      "RETURN $j.b[0] AS a, $j.b[1] = 2.5 AS b, size($j.b[2]) AS c, $j.b[2] = 'x\\u00e9\\U0001F600\\n' "
                      "AS d, $j.b[3] AS e, $j.b[4] IS NULL AS f, $j.b[5].a + $j.b[5].z AS g, $j[''] AS h",
                      doc, strlen(doc), cells, 8) == CN_OK);
    CN_CHECK(cells[0] == 1 && cells[1] == 1 && cells[2] == 4 && cells[3] == 1 && cells[4] == 1 && cells[5] == 1 &&
             cells[6] == 3 && cells[7] == -7);
    CN_CHECK(json_row(conn, "RETURN keys($j) = ['', 'a', 'b'] AS k, toString($j.a) = '12345678901234567890123' AS d",
                      doc, strlen(doc), cells, 2) == CN_OK &&
             cells[0] == 1 && cells[1] == 1);

    enum : size_t { DEPTH = 1000, ITEMS = 20000, TEXT = 100000 };
    char *big = malloc(TEXT * 6 + 64);
    CN_CHECK(big != nullptr);
    for (size_t i = 0; i < DEPTH; i++) big[i] = '[', big[DEPTH + i] = ']';
    CN_CHECK(json_row(conn, "RETURN size($j) AS n", big, 2 * DEPTH, cells, 1) == CN_OK && cells[0] == 1);
    size_t len = 0;
    big[len++] = '[';
    for (size_t i = 0; i < ITEMS; i++) len += (size_t)snprintf(big + len, 16, i == 0 ? "%zu" : ",%zu", i);
    big[len++] = ']';
    CN_CHECK(json_row(conn, "RETURN size($j) AS n, $j[19999] AS last", big, len, cells, 2) == CN_OK &&
             cells[0] == ITEMS && cells[1] == ITEMS - 1);
    len = 0;
    memcpy(big, "{\"s\": \"", 7);
    len = 7;
    for (size_t i = 0; i < TEXT; i++) memcpy(big + len, "\\u0041", 6), len += 6;
    memcpy(big + len, "\"}", 2);
    len += 2;
    CN_CHECK(json_row(conn, "RETURN size($j.s) AS n, substring($j.s, 99999) = 'A' AS a", big, len, cells, 2) ==
                 CN_OK &&
             cells[0] == TEXT && cells[1] == 1);

    const char *bad[] = {"{\"a\": 1, \"a\": 2}", "[1] x", "1", "[1,]", "{\"a\" 1}", "[\"\\x\"]", "[01]", "[\"\\ud800\"]",
                         "", "[1, 2"};
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++)
        CN_CHECK(json_row(conn, "RETURN size($j) AS n", bad[i], strlen(bad[i]), cells, 1) == CN_ERR_ARGUMENT);

    // A long string as text takes the streamed bind.
    cn_stmt stmt;
    cn_result result;
    cn_batch batch;
    cn_value value;
    memset(big, 'q', 5000);
    const char *size_of = "RETURN size($s) AS n";
    CN_CHECK(cn_prepare(conn, CN_LANG_OPENCYPHER, size_of, strlen(size_of), 0, &stmt, nullptr) == CN_OK);
    CN_CHECK(cn_bind_text(stmt, "s", 1, CN_TYPE_STRING, big, 5000, nullptr) == CN_OK);
    CN_CHECK(cn_execute(stmt, &result, nullptr) == CN_OK && cn_result_next(result, &batch, nullptr) == CN_OK);
    CN_CHECK(cn_batch_value(batch, 0, 0, &value) == CN_OK && value.u.i64 == 5000);
    CN_CHECK(cn_batch_release(batch) == CN_OK && cn_result_close(result) == CN_OK && cn_stmt_close(stmt) == CN_OK);
    free(big);

    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database) && cn_close(database) == CN_OK);
    CN_CHECK(DeleteFileA(path) != 0);
}
