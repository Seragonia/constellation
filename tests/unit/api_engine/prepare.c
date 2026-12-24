/* Statements and template names added in pieces: a 3 MiB statement is run, and the position of a syntax error is
 * checked across every piece size. Also the documented refusals, the mixing of the two kinds of builder, and the abort
 * of an abandoned builder. Files live under out/api_scratch and are deleted. */
#include "engine_test.h"

#include <stdlib.h>

enum : uint64_t { PREPARE_TEXT = 3u << 20, PREPARE_NAME = 40000 };

/* Appends text in pieces whose sizes cycle, with the last one cut short. */
static cn_status append_odd(cn_stmt_builder builder, const char *text, uint64_t len)
{
    static const uint64_t sizes[] = {1, 7, 4099, 65537, 70001};
    for (uint64_t at = 0, k = 0; at < len; k++) {
        uint64_t n = len - at < sizes[k % 5] ? len - at : sizes[k % 5];
        cn_status status = cn_prepare_append(builder, text + at, n, nullptr);
        if (status != CN_OK) return status;
        at += n;
    }
    return CN_OK;
}

CN_TEST(u_api_prepare_pieces)
{
    static const char head[] = "RETURN '";
    static const char tail[] = "' AS s";
    const uint64_t total = PREPARE_TEXT;
    const uint64_t body = total - (sizeof head - 1) - (sizeof tail - 1);
    char path[CN_TEST_PATH];
    cn_db database;
    cn_conn conn;
    cn_stmt_builder builder;
    cn_stmt stmt;
    cn_result result;
    cn_batch batch;
    cn_value value;
    cn_lob lob;
    uint64_t size = 0;
    char *text = malloc(total);
    CN_CHECK(text != nullptr);
    memcpy(text, head, sizeof head - 1);
    memset(text + sizeof head - 1, 'x', body);
    memcpy(text + sizeof head - 1 + body, tail, sizeof tail - 1);
    scratch_path(path, sizeof path, "prepare_pieces");
    CN_CHECK(db_open_at(path, &database) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);

    CN_CHECK(cn_prepare_begin(conn, CN_LANG_OPENCYPHER, 0, &builder, nullptr) == CN_OK);
    CN_CHECK(append_odd(builder, text, total) == CN_OK);
    cn_stmt again;
    CN_CHECK(cn_prepare_end(builder, &stmt, nullptr) == CN_OK);
    CN_CHECK(cn_prepare_end(builder, &again, nullptr) == CN_ERR_HANDLE_CLOSED);
    CN_CHECK(cn_execute(stmt, &result, nullptr) == CN_OK);
    CN_CHECK(cn_result_next(result, &batch, nullptr) == CN_OK);
    CN_CHECK(cn_batch_value(batch, 0, 0, &value) == CN_OK && value.flags == CN_VALUE_LARGE);
    CN_CHECK(cn_lob_open(batch, 0, 0, &lob, nullptr) == CN_OK);
    CN_CHECK(cn_lob_size(lob, &size) == CN_OK && size == body);
    CN_CHECK(cn_lob_close(lob) == CN_OK);
    CN_CHECK(cn_batch_release(batch) == CN_OK);
    CN_CHECK(cn_result_next(result, &batch, nullptr) == CN_EOF);
    CN_CHECK(cn_result_close(result) == CN_OK);
    CN_CHECK(cn_stmt_close(stmt) == CN_OK);
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(path));
    free(text);
}

/* The syntax error of MATCH (n) RETRUN n is at byte 10, whatever the piece that holds it. */
CN_TEST(u_api_prepare_error_position)
{
    static const char text[] = "MATCH (n) RETRUN n";
    const uint64_t len = sizeof text - 1;
    char path[CN_TEST_PATH];
    cn_db database;
    cn_conn conn;
    scratch_path(path, sizeof path, "prepare_position");
    CN_CHECK(db_open_at(path, &database) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    for (uint64_t piece = 1; piece <= len; piece++) {
        cn_stmt_builder builder;
        cn_stmt stmt;
        cn_error error;
        CN_CHECK(cn_prepare_begin(conn, CN_LANG_OPENCYPHER, 0, &builder, nullptr) == CN_OK);
        for (uint64_t at = 0; at < len; at += piece) {
            uint64_t n = len - at < piece ? len - at : piece;
            CN_CHECK(cn_prepare_append(builder, text + at, n, nullptr) == CN_OK);
        }
        CN_CHECK(cn_prepare_end(builder, &stmt, &error) != CN_OK);
        CN_CHECK(cn_error_position(&error) == 10);
    }
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(path));
}

/* Each documented refusal leaves the other handles as they were. */
CN_TEST(u_api_prepare_refusals)
{
    char path[CN_TEST_PATH];
    cn_db database, none = {0};
    cn_conn conn, no_conn = {0};
    cn_stmt_builder builder, closed = {0}, other;
    cn_stmt stmt;
    scratch_path(path, sizeof path, "prepare_refusals");
    CN_CHECK(db_open_at(path, &database) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(cn_prepare_begin(conn, CN_LANG_OPENCYPHER, 0, nullptr, nullptr) == CN_ERR_ARGUMENT);
    CN_CHECK(cn_prepare_begin(conn, CN_LANG_OPENCYPHER, 0x80u, &builder, nullptr) == CN_ERR_ARGUMENT);
    CN_CHECK(cn_prepare_begin(no_conn, CN_LANG_OPENCYPHER, 0, &builder, nullptr) == CN_ERR_HANDLE_CLOSED);
    CN_CHECK(cn_prepare_begin(conn, CN_LANG_OPENCYPHER, 0, &builder, nullptr) == CN_OK);
    CN_CHECK(cn_prepare_append(builder, nullptr, 3, nullptr) == CN_ERR_ARGUMENT);
    CN_CHECK(cn_prepare_append(closed, "RETURN 1", 8, nullptr) == CN_ERR_HANDLE_CLOSED);
    CN_CHECK(cn_prepare_end(builder, nullptr, nullptr) == CN_ERR_ARGUMENT);
    CN_CHECK(cn_prepare_end(closed, &stmt, nullptr) == CN_ERR_HANDLE_CLOSED);
    CN_CHECK(cn_prepare_append(builder, "RETURN 1", 8, nullptr) == CN_OK);
    CN_CHECK(cn_prepare_end(builder, &stmt, nullptr) == CN_OK);
    CN_CHECK(cn_stmt_close(stmt) == CN_OK);

    // A restriction placed after a builder began is seen when the builder ends, and frees it.
    CN_CHECK(cn_prepare_begin(conn, CN_LANG_OPENCYPHER, 0, &builder, nullptr) == CN_OK);
    CN_CHECK(cn_prepare_append(builder, "RETURN 2", 8, nullptr) == CN_OK);
    CN_CHECK(cn_conn_restrict(conn, CN_CONN_TEMPLATES_ONLY) == CN_OK);
    CN_CHECK(cn_prepare_begin(conn, CN_LANG_OPENCYPHER, 0, &other, nullptr) == CN_ERR_NOT_ALLOWED);
    CN_CHECK(cn_prepare_end(builder, &stmt, nullptr) == CN_ERR_NOT_ALLOWED);
    CN_CHECK(cn_prepare_append(builder, "RETURN 2", 8, nullptr) == CN_ERR_HANDLE_CLOSED);

    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_prepare_begin(conn, CN_LANG_OPENCYPHER, 0, &builder, nullptr) == CN_ERR_HANDLE_CLOSED);
    CN_CHECK(cn_close(database) == CN_OK);
    CN_CHECK(cn_template_add_begin(none, "x", 1, CN_LANG_OPENCYPHER, &builder, nullptr) == CN_ERR_HANDLE_CLOSED);
    CN_CHECK(cn_test_remove(path));
}

/* A template builder and a statement builder refuse each other's ends and appends, and each then completes. */
CN_TEST(u_api_prepare_mixing)
{
    char path[CN_TEST_PATH];
    cn_db database;
    cn_conn conn;
    cn_stmt_builder tmpl, prep;
    cn_stmt stmt, from_template;
    cn_result result;
    cn_batch batch;
    cn_value value;
    scratch_path(path, sizeof path, "prepare_mixing");
    CN_CHECK(db_open_at(path, &database) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(cn_template_add_begin(database, "mix", 3, CN_LANG_OPENCYPHER, &tmpl, nullptr) == CN_OK);
    CN_CHECK(cn_prepare_begin(conn, CN_LANG_OPENCYPHER, 0, &prep, nullptr) == CN_OK);
    CN_CHECK(cn_prepare_end(tmpl, &stmt, nullptr) == CN_ERR_MISUSE);
    CN_CHECK(cn_template_add_end(prep, nullptr) == CN_ERR_MISUSE);
    CN_CHECK(cn_prepare_append(tmpl, "RETURN 1", 8, nullptr) == CN_ERR_MISUSE);
    CN_CHECK(cn_template_add_append(prep, "RETURN 1", 8, nullptr) == CN_ERR_MISUSE);
    CN_CHECK(cn_template_add_append(tmpl, "RETURN 1", 8, nullptr) == CN_OK);
    CN_CHECK(cn_prepare_append(prep, "RETURN 2", 8, nullptr) == CN_OK);
    CN_CHECK(cn_template_add_end(tmpl, nullptr) == CN_OK);
    CN_CHECK(cn_prepare_end(prep, &stmt, nullptr) == CN_OK);
    CN_CHECK(cn_template_prepare(conn, "mix", 3, &from_template, nullptr) == CN_OK);
    CN_CHECK(cn_execute(stmt, &result, nullptr) == CN_OK);
    CN_CHECK(cn_result_next(result, &batch, nullptr) == CN_OK);
    CN_CHECK(cn_batch_value(batch, 0, 0, &value) == CN_OK && value.u.i64 == 2);
    CN_CHECK(cn_batch_release(batch) == CN_OK);
    CN_CHECK(cn_result_next(result, &batch, nullptr) == CN_EOF);
    CN_CHECK(cn_result_close(result) == CN_OK);
    CN_CHECK(cn_stmt_close(stmt) == CN_OK);
    CN_CHECK(cn_stmt_close(from_template) == CN_OK);
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(path));
}

/* An abandoned builder holds its connection and database until it is aborted. The abort frees it, as the count shows,
 * and the database then closes with nothing left open. */
CN_TEST(u_api_prepare_abort)
{
    char path[CN_TEST_PATH];
    cn_db database;
    cn_conn conn;
    cn_stmt_builder builder, second;
    uint32_t counts[CN_KINDS];
    scratch_path(path, sizeof path, "prepare_abort");
    CN_CHECK(db_open_at(path, &database) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(cn_prepare_begin(conn, CN_LANG_OPENCYPHER, 0, &builder, nullptr) == CN_OK);
    CN_CHECK(cn_prepare_append(builder, "RETURN 1", 8, nullptr) == CN_OK);
    CN_CHECK(cn_template_add_begin(database, "abandoned", 9, CN_LANG_OPENCYPHER, &second, nullptr) == CN_OK);
    CN_CHECK(cn_db_open_handles(database, counts, CN_KINDS) == CN_OK);
    CN_CHECK(counts[CN_KIND_STMT_BUILDER] == 2);
    CN_CHECK(cn_disconnect(conn) == CN_OK);
    CN_CHECK(cn_close(database) == CN_OK);
    CN_CHECK(cn_stmt_builder_abort(builder) == CN_OK);
    CN_CHECK(cn_stmt_builder_abort(builder) == CN_OK);
    CN_CHECK(cn_stmt_builder_abort(second) == CN_OK);
    CN_CHECK(cn_test_remove(path));
}

/* A name of 40,000 bytes that was added in pieces is found by its whole name, and a second builder of it is refused. */
CN_TEST(u_api_prepare_long_name)
{
    char path[CN_TEST_PATH];
    char *name = malloc(PREPARE_NAME);
    cn_db database;
    cn_conn conn;
    cn_stmt_builder first, second;
    cn_stmt stmt;
    cn_result result;
    cn_batch batch;
    cn_value value;
    CN_CHECK(name != nullptr);
    memset(name, 'n', PREPARE_NAME);
    scratch_path(path, sizeof path, "prepare_long_name");
    CN_CHECK(db_open_at(path, &database) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(cn_template_add_begin(database, name, PREPARE_NAME, CN_LANG_OPENCYPHER, &first, nullptr) == CN_OK);
    CN_CHECK(cn_template_add_append(first, "RETURN 1", 8, nullptr) == CN_OK);
    CN_CHECK(cn_template_add_begin(database, name, PREPARE_NAME, CN_LANG_OPENCYPHER, &second, nullptr) == CN_OK);
    CN_CHECK(cn_template_add_append(second, "RETURN 2", 8, nullptr) == CN_OK);
    CN_CHECK(cn_template_add_end(first, nullptr) == CN_OK);
    CN_CHECK(cn_template_add_end(second, nullptr) == CN_ERR_ARGUMENT);
    CN_CHECK(cn_template_add_begin(database, name, PREPARE_NAME, CN_LANG_OPENCYPHER, &second, nullptr) ==
             CN_ERR_ARGUMENT);
    CN_CHECK(cn_template_prepare(conn, name, PREPARE_NAME, &stmt, nullptr) == CN_OK);
    CN_CHECK(cn_execute(stmt, &result, nullptr) == CN_OK);
    CN_CHECK(cn_result_next(result, &batch, nullptr) == CN_OK);
    CN_CHECK(cn_batch_value(batch, 0, 0, &value) == CN_OK && value.u.i64 == 1);
    CN_CHECK(cn_batch_release(batch) == CN_OK);
    CN_CHECK(cn_result_next(result, &batch, nullptr) == CN_EOF);
    CN_CHECK(cn_result_close(result) == CN_OK);
    CN_CHECK(cn_stmt_close(stmt) == CN_OK);
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(path));
    free(name);
}
