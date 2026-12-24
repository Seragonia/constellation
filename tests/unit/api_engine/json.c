/* cn_bind_text with CN_TYPE_JSON, and long strings bound as text. */
#include <stdlib.h>

#include "engine_test.h"

/* The int64 cells of the one row that text returns with parameter j bound from json, or the first failing status. */
static cn_status json_row(cn_conn conn, const char *text, const char *json, size_t json_len, int64_t *cells, uint32_t n)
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

/* The text of an array of n objects with one member. */
static char *json_objects(size_t n, size_t *len)
{
    char *text = malloc(n * 8 + 2);
    if (text == nullptr) return nullptr;
    *len = 0;
    text[(*len)++] = '[';
    for (size_t i = 0; i < n; i++) {
        memcpy(text + *len, "{\"k\":1},", 8);
        *len += 8;
    }
    text[*len - 1] = ']';
    return text;
}

/* Members in any order hold lists of lists of objects, empty objects and scalars; an array of 1,500,000 objects binds
 * at a 32 MiB limit, because a written object's members are not kept; text that is no JSON inside a nested object is
 * refused. */
CN_TEST(u_api_engine_bind_json_nested)
{
    char path[CN_TEST_PATH];
    cn_db database;
    cn_conn conn;
    int64_t cells[8];
    cn_open_options options = {.struct_size = sizeof options,
                               .threads = 1,
                               .memory_limit = 32ull << 20,
                               .flags = CN_OPEN_CREATE | CN_OPEN_ALLOW_UNVERIFIED_FS};
    scratch_path(path, sizeof path, "bind_json_nested");
    CN_CHECK(cn_open(path, strlen(path), &options, &database, nullptr) == CN_OK &&
             cn_connect(database, &conn, nullptr) == CN_OK);
    const char *doc =
        "{\"z\": [[{\"b\": 1, \"a\": {\"d\": [], \"c\": {}}}, 2, {}], [], {\"y\": [{\"q\": 3}, {\"p\": 4}]}], "
        "\"m\": {\"n\": {\"o\": 5}}, \"a\": 6}";
    CN_CHECK(
        json_row(conn,
                 "RETURN $j.z[0][0].b AS a, size(keys($j.z[0][0].a)) AS b, $j.z[0][1] AS c, size(keys($j.z[0][2])) AS "
                 "d, $j.z[2].y[0].q AS e, $j.z[2].y[1].p AS f, $j.m.n.o AS g, $j.a AS h",
                 doc, strlen(doc), cells, 8) == CN_OK);
    CN_CHECK(cells[0] == 1 && cells[1] == 2 && cells[2] == 2 && cells[3] == 0 && cells[4] == 3 && cells[5] == 4 &&
             cells[6] == 5 && cells[7] == 6);

    enum : size_t { ITEMS = 1500000 };
    size_t len = 0;
    char *big = json_objects(ITEMS, &len);
    CN_CHECK(big != nullptr);
    CN_CHECK(json_row(conn, "RETURN size($j) AS n", big, len, cells, 1) == CN_OK && cells[0] == ITEMS);
    free(big);

    const char *bad[] = {"{\"a\": {\"b\": 1 2}}",
                         "{\"a\": {\"b\": }}",
                         "{\"a\": {\"b\": 1,}}",
                         "{\"a\": {\"b\": [1 {}]}}",
                         "{\"a\": {\"b\": 1, \"b\": 2}}",
                         "{\"a\": [{\"b\": [1}]]}",
                         "{,}",
                         "{\"a\": {} {}}",
                         "{\"a\": [:]}"};
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++)
        CN_CHECK(json_row(conn, "RETURN size($j) AS n", bad[i], strlen(bad[i]), cells, 1) == CN_ERR_ARGUMENT);
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database) && cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(path) != 0);
}

struct stopper {
    cn_conn conn;
    uint32_t calls;
    bool cancels; /* cn_cancel from another thread, else the poll's answer */
    cn_test_thread *thread;
};

static int cancel_run(void *arg)
{
    return cn_cancel(((struct stopper *)arg)->conn) == CN_OK;
}

static uint32_t stop_poll(void *ctx)
{
    struct stopper *stop = ctx;
    if (stop->calls++ == 0 && stop->cancels) stop->thread = cn_test_thread_start(cancel_run, stop);
    return !stop->cancels;
}

static int64_t bound_size(cn_stmt stmt)
{
    cn_result result;
    cn_batch batch;
    cn_value value;
    int64_t size = -1;
    if (cn_execute(stmt, &result, nullptr) != CN_OK) return -1;
    if (cn_result_next(result, &batch, nullptr) == CN_OK) {
        if (cn_batch_value(batch, 0, 0, &value) == CN_OK && value.type == CN_TYPE_INT64) size = value.u.i64;
        (void)cn_batch_release(batch);
    }
    (void)cn_result_close(result);
    return size;
}

/* A JSON bind ends with CN_ERR_CANCELLED on the connection's poll, on a cn_cancel sent while it runs, and past the
 * statement's timeout, both in an array of objects and in one object that is still being listed. The parameter keeps
 * the value it had, no temp bytes stay, and the next bind works. A cn_cancel sent before the bind does nothing. */
CN_TEST(u_api_engine_bind_json_cancel)
{
    char path[CN_TEST_PATH];
    cn_db database;
    cn_conn conn;
    cn_stmt stmt;
    static cn_error error;
    const char *text = "RETURN size($j) AS n";
    scratch_path(path, sizeof path, "bind_json_cancel");
    CN_CHECK(db_open_at(path, &database) == CN_OK && cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(cn_prepare(conn, CN_LANG_OPENCYPHER, text, strlen(text), 0, &stmt, nullptr) == CN_OK);
    CN_CHECK(cn_cancel(conn) == CN_OK);
    CN_CHECK(cn_bind_text(stmt, "j", 1, CN_TYPE_JSON, "[1, 2, 3]", 9, nullptr) == CN_OK && bound_size(stmt) == 3);

    enum : size_t { ITEMS = 1500000 };
    size_t len = 0;
    char *array = json_objects(ITEMS, &len);
    char *object = malloc(len + 6);
    CN_CHECK(array != nullptr && object != nullptr);
    memcpy(object, "{\"a\":", 5);
    memcpy(object + 5, array, len);
    object[len + 5] = '}';
    const struct cn_memory_stats none = {.struct_size = sizeof none};
    struct cn_memory_stats before = none, after = none;
    for (uint32_t round = 0; round < 6; round++) {
        struct stopper stop = {.conn = conn, .cancels = round % 3 == 1};
        const bool timeout = round % 3 == 2;
        CN_CHECK(cn_conn_set_interrupt(conn, 1, timeout ? nullptr : stop_poll, &stop) == CN_OK);
        CN_CHECK(cn_stmt_set_u64(stmt, CN_STMT_TIMEOUT_MS, timeout ? 1 : 0) == CN_OK);
        CN_CHECK(cn_memory_stats(database, &before) == CN_OK);
        const cn_status status = round < 3 ? cn_bind_text(stmt, "j", 1, CN_TYPE_JSON, array, len, &error)
                                           : cn_bind_text(stmt, "j", 1, CN_TYPE_JSON, object, len + 6, &error);
        CN_CHECK(status == CN_ERR_CANCELLED && strstr(cn_error_message(&error), "cancelled") != nullptr);
        CN_CHECK(timeout || stop.calls > 0);
        int sent = 0;
        CN_CHECK(!stop.cancels || (stop.thread != nullptr && cn_test_thread_wait(stop.thread, 10000, &sent) && sent));
        CN_CHECK(cn_memory_stats(database, &after) == CN_OK && after.temp_bytes == before.temp_bytes);
        CN_CHECK(cn_conn_set_interrupt(conn, 0, nullptr, nullptr) == CN_OK);
        CN_CHECK(cn_stmt_set_u64(stmt, CN_STMT_TIMEOUT_MS, 0) == CN_OK && bound_size(stmt) == 3);
    }
    free(array);
    free(object);
    CN_CHECK(cn_bind_text(stmt, "j", 1, CN_TYPE_JSON, "[1, 2]", 6, nullptr) == CN_OK && bound_size(stmt) == 2);
    CN_CHECK(cn_stmt_close(stmt) == CN_OK && cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(path) != 0);
}

/* Objects come back keyed by their decoded keys, whatever order they were written in, with numbers as int64, decimal or
 * float64 and escapes decoded. A 1,000-level nesting, a 20,000-item array and a 100,000-byte escaped string bind.
 * Malformed text, a scalar and a repeated key are refused. A 5,000-byte string binds as CN_TYPE_STRING text. */
CN_TEST(u_api_engine_bind_json)
{
    char path[CN_TEST_PATH];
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
    // The members' list outgrows the statement's first grant.
    len = 0;
    for (size_t i = 0; i < ITEMS; i++)
        len += (size_t)snprintf(big + len, 32, "%s\"k%zu\":%zu", i == 0 ? "{" : ",", i, i);
    big[len++] = '}';
    CN_CHECK(json_row(conn, "RETURN size(keys($j)) AS n, $j.k19999 AS last", big, len, cells, 2) == CN_OK &&
             cells[0] == ITEMS && cells[1] == ITEMS - 1);
    len = 0;
    memcpy(big, "{\"s\": \"", 7);
    len = 7;
    for (size_t i = 0; i < TEXT; i++) memcpy(big + len, "\\u0041", 6), len += 6;
    memcpy(big + len, "\"}", 2);
    len += 2;
    CN_CHECK(json_row(conn, "RETURN size($j.s) AS n, substring($j.s, 99999) = 'A' AS a", big, len, cells, 2) == CN_OK &&
             cells[0] == TEXT && cells[1] == 1);

    const char *bad[] = {"{\"a\": 1, \"a\": 2}", "[1] x", "1",    "[1,]", "{\"a\" 1}", "[\"\\x\"]", "[01]",
                         "[\"\\ud800\"]",        "",      "[1, 2"};
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++)
        CN_CHECK(json_row(conn, "RETURN size($j) AS n", bad[i], strlen(bad[i]), cells, 1) == CN_ERR_ARGUMENT);

    // Long string text takes streamed bind.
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
    CN_CHECK(cn_test_remove(path) != 0);
}
