/* Large values through cn_lob and value readers, and the argument checks of the element calls, over real files. */
#include "engine_test.h"

#include <stdlib.h>

enum : uint32_t { LOB_STORED = 3u << 20, LOB_LITERAL = 2u << 20, LOB_PIECE_MAX = 262147 };

/* Letters with a period longer than any piece, so an offset error shows as a content error. */
static void fill_letters(uint8_t *dst, uint64_t n)
{
    for (uint64_t i = 0; i < n; i++) dst[i] = (uint8_t)('a' + (i ^ (i >> 9)) % 26);
}

static void fill_bytes(uint8_t *dst, uint64_t n)
{
    for (uint64_t i = 0; i < n; i++) dst[i] = (uint8_t)((i * 2654435761ull) >> 13);
}

/* Reads the whole lob in pieces of odd sizes, comparing each with want, then reads at its end. */
static bool read_pieces(cn_lob lob, const uint8_t *want, uint64_t size)
{
    static const uint32_t pieces[] = {1, 7, 4093, 65537, 3, 100003, LOB_PIECE_MAX, 2};
    uint8_t *buf = malloc(LOB_PIECE_MAX);
    bool ok = buf != nullptr;
    uint64_t off = 0;
    for (uint32_t i = 0; ok && off < size; i++) {
        uint32_t cap = pieces[i % (sizeof pieces / sizeof pieces[0])];
        uint64_t left = size - off;
        uint32_t expect = left < cap ? (uint32_t)left : cap;
        uint32_t n = 0;
        ok = cn_lob_read(lob, off, buf, cap, &n, nullptr) == CN_OK && n == expect && memcmp(buf, want + off, n) == 0;
        off += n;
    }
    if (ok) {
        uint32_t n = 1;
        ok = cn_lob_read(lob, size, buf, 10, &n, nullptr) == CN_OK && n == 0;
    }
    free(buf);
    return ok && off == size;
}

/* A string or bytes parameter of any length, through the value writer. */
static cn_status bind_bytes(cn_stmt stmt, const char *name, uint32_t type, const uint8_t *bytes, uint64_t len)
{
    cn_value_writer writer;
    cn_value value = {0};
    value.type = type;
    value.u.bytes.ptr = bytes;
    value.u.bytes.len = len;
    cn_status status = cn_bind_value_begin(stmt, name, strlen(name), &writer);
    if (status != CN_OK) return status;
    status = cn_value_writer_scalar(writer, &value);
    if (status == CN_OK) return cn_value_writer_end(writer);
    cn_value_writer_close(writer);
    return status;
}

static cn_status prepare(cn_conn conn, const char *text, uint64_t len, cn_stmt *out)
{
    return cn_prepare(conn, CN_LANG_OPENCYPHER, text, len, 0, out, nullptr);
}

/* Calls execute statement and close result. */
static cn_status run_stmt(cn_stmt stmt)
{
    cn_result result;
    cn_batch batch;
    cn_status status = cn_execute(stmt, &result, nullptr);
    if (status != CN_OK) return status;
    while ((status = cn_result_next(result, &batch, nullptr)) == CN_OK) cn_batch_release(batch);
    if (status == CN_EOF) status = CN_OK;
    if (cn_result_close(result) != CN_OK && status == CN_OK) status = CN_ERR_INTERNAL;
    return status;
}

/* The first batch of a prepared statement, left open for the caller to read and release. */
static cn_status first_batch(cn_stmt stmt, cn_result *result, cn_batch *batch)
{
    cn_status status = cn_execute(stmt, result, nullptr);
    if (status == CN_OK) status = cn_result_next(*result, batch, nullptr);
    return status;
}

CN_TEST(u_lob_stored_pieces)
{
    char path[CN_TEST_PATH];
    cn_db database;
    cn_conn conn;
    cn_stmt stmt;
    cn_result result;
    cn_batch batch;
    cn_value value;
    cn_lob lob;
    uint64_t size = 0;
    uint32_t rows = 0;
    static const char create[] = "CREATE (:Big {s: $s, b: $b})";
    static const char match[] = "MATCH (n:Big) RETURN n.s AS s, n.b AS b";
    uint8_t *letters = malloc(LOB_STORED);
    uint8_t *bytes = malloc(LOB_STORED);
    CN_CHECK(letters != nullptr && bytes != nullptr);
    fill_letters(letters, LOB_STORED);
    fill_bytes(bytes, LOB_STORED);
    scratch_path(path, sizeof path, "lob_stored");
    CN_CHECK(db_open_at(path, &database) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(prepare(conn, create, sizeof create - 1, &stmt) == CN_OK);
    CN_CHECK(bind_bytes(stmt, "s", CN_TYPE_STRING, letters, LOB_STORED) == CN_OK);
    CN_CHECK(bind_bytes(stmt, "b", CN_TYPE_BYTES, bytes, LOB_STORED) == CN_OK);
    CN_CHECK(run_stmt(stmt) == CN_OK);
    CN_CHECK(cn_stmt_close(stmt) == CN_OK);

    CN_CHECK(prepare(conn, match, sizeof match - 1, &stmt) == CN_OK);
    CN_CHECK(first_batch(stmt, &result, &batch) == CN_OK);
    CN_CHECK(cn_batch_rows(batch, &rows) == CN_OK && rows == 1);
    CN_CHECK(cn_batch_value(batch, 0, 0, &value) == CN_OK && value.flags == CN_VALUE_LARGE);
    CN_CHECK(cn_lob_open(batch, 0, 0, &lob, nullptr) == CN_OK);
    CN_CHECK(cn_lob_size(lob, &size) == CN_OK && size == LOB_STORED);
    CN_CHECK(read_pieces(lob, letters, LOB_STORED));
    CN_CHECK(cn_lob_close(lob) == CN_OK);
    CN_CHECK(cn_batch_value(batch, 1, 0, &value) == CN_OK && value.flags == CN_VALUE_LARGE);
    CN_CHECK(cn_lob_open(batch, 1, 0, &lob, nullptr) == CN_OK);
    CN_CHECK(cn_lob_size(lob, &size) == CN_OK && size == LOB_STORED);
    CN_CHECK(read_pieces(lob, bytes, LOB_STORED));
    CN_CHECK(cn_lob_close(lob) == CN_OK);
    CN_CHECK(cn_batch_release(batch) == CN_OK);
    CN_CHECK(cn_result_next(result, &batch, nullptr) == CN_EOF);
    CN_CHECK(cn_result_close(result) == CN_OK);
    CN_CHECK(cn_stmt_close(stmt) == CN_OK);
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(path));
    free(letters);
    free(bytes);
}

CN_TEST(u_lob_literal_reverse)
{
    char path[CN_TEST_PATH];
    cn_db database;
    cn_conn conn;
    cn_stmt stmt;
    cn_result result;
    cn_batch batch;
    cn_value value;
    cn_lob lob;
    uint64_t size = 0;
    static const char head[] = "RETURN reverse('";
    static const char tail[] = "') AS s";
    const uint64_t body = LOB_LITERAL;
    const uint64_t text_len = (sizeof head - 1) + body + (sizeof tail - 1);
    char *text = malloc(text_len);
    uint8_t *letters = malloc(body);
    uint8_t *expect = malloc(body);
    CN_CHECK(text != nullptr && letters != nullptr && expect != nullptr);
    memcpy(text, head, sizeof head - 1);
    fill_letters(letters, body);
    memcpy(text + sizeof head - 1, letters, body);
    memcpy(text + sizeof head - 1 + body, tail, sizeof tail - 1);
    for (uint64_t i = 0; i < body; i++) expect[i] = letters[body - 1 - i];
    scratch_path(path, sizeof path, "lob_literal");
    CN_CHECK(db_open_at(path, &database) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(prepare(conn, text, text_len, &stmt) == CN_OK);
    CN_CHECK(first_batch(stmt, &result, &batch) == CN_OK);
    CN_CHECK(cn_batch_value(batch, 0, 0, &value) == CN_OK && value.flags == CN_VALUE_LARGE);
    CN_CHECK(cn_lob_open(batch, 0, 0, &lob, nullptr) == CN_OK);
    CN_CHECK(cn_lob_size(lob, &size) == CN_OK && size == body);
    CN_CHECK(read_pieces(lob, expect, body));
    CN_CHECK(cn_lob_close(lob) == CN_OK);
    CN_CHECK(cn_batch_release(batch) == CN_OK);
    CN_CHECK(cn_result_next(result, &batch, nullptr) == CN_EOF);
    CN_CHECK(cn_result_close(result) == CN_OK);
    CN_CHECK(cn_stmt_close(stmt) == CN_OK);
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(path));
    free(text);
    free(letters);
    free(expect);
}

CN_TEST(u_lob_template_text)
{
    char path[CN_TEST_PATH];
    cn_db database;
    cn_conn conn;
    cn_stmt stmt;
    cn_result result;
    cn_batch batch;
    cn_value value;
    cn_lob lob;
    uint64_t size = 0;
    static const char head[] = "RETURN '";
    static const char tail[] = "' AS s";
    static const char name[] = "lob_tmpl";
    const uint64_t body = LOB_LITERAL;
    const uint64_t text_len = (sizeof head - 1) + body + (sizeof tail - 1);
    char *text = malloc(text_len);
    uint8_t *letters = malloc(body);
    CN_CHECK(text != nullptr && letters != nullptr);
    memcpy(text, head, sizeof head - 1);
    fill_letters(letters, body);
    memcpy(text + sizeof head - 1, letters, body);
    memcpy(text + sizeof head - 1 + body, tail, sizeof tail - 1);
    scratch_path(path, sizeof path, "lob_template");
    CN_CHECK(db_open_at(path, &database) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(cn_template_add(database, name, sizeof name - 1, CN_LANG_OPENCYPHER, text, text_len, nullptr) == CN_OK);
    CN_CHECK(cn_template_prepare(conn, name, sizeof name - 1, &stmt, nullptr) == CN_OK);
    CN_CHECK(first_batch(stmt, &result, &batch) == CN_OK);
    CN_CHECK(cn_batch_value(batch, 0, 0, &value) == CN_OK && value.flags == CN_VALUE_LARGE);
    CN_CHECK(cn_lob_open(batch, 0, 0, &lob, nullptr) == CN_OK);
    CN_CHECK(cn_lob_size(lob, &size) == CN_OK && size == body);
    CN_CHECK(read_pieces(lob, letters, body));
    CN_CHECK(cn_lob_close(lob) == CN_OK);
    CN_CHECK(cn_batch_release(batch) == CN_OK);
    CN_CHECK(cn_result_next(result, &batch, nullptr) == CN_EOF);
    CN_CHECK(cn_result_close(result) == CN_OK);
    CN_CHECK(cn_stmt_close(stmt) == CN_OK);
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(path));
    free(text);
    free(letters);
}

CN_TEST(u_lob_small_and_args)
{
    char path[CN_TEST_PATH];
    cn_db database;
    cn_conn conn;
    cn_stmt stmt;
    cn_result result;
    cn_batch batch;
    cn_lob lob = {0};
    cn_value value;
    uint64_t size = 0;
    uint32_t n = 0;
    uint8_t buf[8] = {0};
    static const char text[] = "RETURN 'abc' AS s, 1 AS i";
    scratch_path(path, sizeof path, "lob_small");
    CN_CHECK(db_open_at(path, &database) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(prepare(conn, text, sizeof text - 1, &stmt) == CN_OK);
    CN_CHECK(first_batch(stmt, &result, &batch) == CN_OK);
    CN_CHECK(cn_lob_open(batch, 0, 0, &lob, nullptr) == CN_OK);
    CN_CHECK(cn_lob_size(lob, &size) == CN_OK && size == 3);
    CN_CHECK(cn_lob_read(lob, 1, buf, 8, &n, nullptr) == CN_OK && n == 2 && memcmp(buf, "bc", 2) == 0);
    CN_CHECK(cn_lob_read(lob, 3, buf, 8, &n, nullptr) == CN_OK && n == 0);
    CN_CHECK(cn_lob_read(lob, 4, buf, 8, &n, nullptr) == CN_ERR_ARGUMENT && n == 0);
    CN_CHECK(cn_lob_read(lob, 0, nullptr, 8, &n, nullptr) == CN_ERR_ARGUMENT);
    CN_CHECK(cn_lob_read(lob, 0, buf, 8, nullptr, nullptr) == CN_ERR_ARGUMENT);
    CN_CHECK(cn_lob_size(lob, nullptr) == CN_ERR_ARGUMENT);
    CN_CHECK(cn_lob_close(lob) == CN_OK);
    CN_CHECK(cn_lob_close(lob) == CN_OK);
    CN_CHECK(cn_lob_size(lob, &size) == CN_ERR_HANDLE_CLOSED);

    lob = (cn_lob){0};
    CN_CHECK(cn_lob_open(batch, 1, 0, &lob, nullptr) == CN_ERR_TYPE && lob.v == 0);
    CN_CHECK(cn_lob_open(batch, 0, 1, &lob, nullptr) == CN_ERR_ARGUMENT && lob.v == 0);
    CN_CHECK(cn_lob_open(batch, 7, 0, &lob, nullptr) == CN_ERR_ARGUMENT && lob.v == 0);
    CN_CHECK(cn_lob_open(batch, 0, 0, nullptr, nullptr) == CN_ERR_ARGUMENT);
    CN_CHECK(cn_lob_open((cn_batch){0}, 0, 0, &lob, nullptr) == CN_ERR_HANDLE_CLOSED && lob.v == 0);
    CN_CHECK(cn_lob_close((cn_lob){0}) == CN_ERR_HANDLE_CLOSED);
    CN_CHECK(cn_lob_size((cn_lob){0}, &size) == CN_ERR_HANDLE_CLOSED);
    CN_CHECK(cn_lob_read((cn_lob){0}, 0, buf, 8, &n, nullptr) == CN_ERR_HANDLE_CLOSED);
    CN_CHECK(cn_value_reader_lob((cn_value_reader){0}, &lob) == CN_ERR_HANDLE_CLOSED);

    CN_CHECK(cn_batch_value(batch, 0, 0, &value) == CN_OK && value.type == CN_TYPE_STRING);
    CN_CHECK(cn_batch_release(batch) == CN_OK);
    CN_CHECK(cn_result_next(result, &batch, nullptr) == CN_EOF);
    CN_CHECK(cn_result_close(result) == CN_OK);
    CN_CHECK(cn_stmt_close(stmt) == CN_OK);
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(path));
}

CN_TEST(u_lob_outlives_statement)
{
    char path[CN_TEST_PATH];
    cn_db database;
    cn_conn conn;
    cn_stmt stmt;
    cn_result result;
    cn_batch batch;
    cn_lob lob;
    cn_lob later = {0};
    uint64_t size = 0;
    uint32_t n = 0;
    uint8_t buf[16] = {0};
    static const char text[] = "RETURN 'hello world' AS s";
    scratch_path(path, sizeof path, "lob_outlive");
    CN_CHECK(db_open_at(path, &database) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(prepare(conn, text, sizeof text - 1, &stmt) == CN_OK);
    CN_CHECK(first_batch(stmt, &result, &batch) == CN_OK);
    CN_CHECK(cn_lob_open(batch, 0, 0, &lob, nullptr) == CN_OK);
    CN_CHECK(cn_result_close(result) == CN_OK);
    CN_CHECK(cn_stmt_close(stmt) == CN_OK);
    CN_CHECK(cn_lob_read(lob, 0, buf, 5, &n, nullptr) == CN_OK && n == 5 && memcmp(buf, "hello", 5) == 0);
    CN_CHECK(cn_batch_release(batch) == CN_OK);
    CN_CHECK(cn_lob_size(lob, &size) == CN_OK && size == 11);
    CN_CHECK(cn_lob_read(lob, 6, buf, 16, &n, nullptr) == CN_OK && n == 5 && memcmp(buf, "world", 5) == 0);
    CN_CHECK(cn_lob_open(batch, 0, 0, &later, nullptr) == CN_ERR_HANDLE_CLOSED && later.v == 0);
    CN_CHECK(cn_lob_close(lob) == CN_OK);
    CN_CHECK(cn_lob_close(lob) == CN_OK);
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(path));
}

CN_TEST(u_lob_value_reader)
{
    char path[CN_TEST_PATH];
    cn_db database;
    cn_conn conn;
    cn_stmt stmt;
    cn_result result;
    cn_batch batch;
    cn_value_reader reader;
    cn_value_event event = 0;
    cn_value scalar;
    cn_lob lob = {0};
    uint64_t size = 0;
    uint8_t *letters = malloc(LOB_LITERAL);
    uint8_t *text = malloc(LOB_LITERAL + 64);
    CN_CHECK(letters != nullptr && text != nullptr);
    fill_letters(letters, LOB_LITERAL);
    memcpy(text, "RETURN '", 8);
    memcpy(text + 8, letters, LOB_LITERAL);
    memcpy(text + 8 + LOB_LITERAL, "' AS s", 6);
    scratch_path(path, sizeof path, "lob_reader");
    CN_CHECK(db_open_at(path, &database) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(prepare(conn, (const char *)text, 8 + LOB_LITERAL + 6, &stmt) == CN_OK);
    CN_CHECK(first_batch(stmt, &result, &batch) == CN_OK);
    CN_CHECK(cn_value_reader_open(batch, 0, 0, &reader, nullptr) == CN_OK);
    CN_CHECK(cn_value_reader_lob(reader, &lob) == CN_ERR_MISUSE && lob.v == 0);
    CN_CHECK(cn_value_reader_next(reader, &event, &scalar, nullptr) == CN_OK && event == CN_VE_LARGE_SCALAR);
    CN_CHECK(cn_value_reader_lob(reader, nullptr) == CN_ERR_ARGUMENT);
    CN_CHECK(cn_value_reader_lob(reader, &lob) == CN_OK);
    CN_CHECK(cn_lob_size(lob, &size) == CN_OK && size == LOB_LITERAL);
    CN_CHECK(read_pieces(lob, letters, LOB_LITERAL));
    cn_error error;
    uint32_t n = 0;
    CN_CHECK(cn_lob_read(lob, LOB_LITERAL + 1, letters, 1, &n, &error) == CN_ERR_ARGUMENT);
    CN_CHECK(strstr(cn_error_message(&error), "past the end") != nullptr);
    CN_CHECK(cn_lob_close(lob) == CN_OK);
    CN_CHECK(cn_value_reader_next(reader, &event, &scalar, nullptr) == CN_OK && event == CN_VE_END);
    CN_CHECK(cn_value_reader_lob(reader, &lob) == CN_ERR_MISUSE && lob.v == 0);
    CN_CHECK(cn_value_reader_close(reader) == CN_OK);
    CN_CHECK(cn_batch_release(batch) == CN_OK);
    CN_CHECK(cn_result_next(result, &batch, nullptr) == CN_EOF);
    CN_CHECK(cn_result_close(result) == CN_OK);
    CN_CHECK(cn_stmt_close(stmt) == CN_OK);
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(path));
    free(letters);
    free(text);
}

enum : uint32_t { LOB_PARAM = 2u << 20 };

/* Byte i is the (i % 16)-th hex digit, so an offset error shows as a content error. */
static void fill_hex(uint8_t *dst, uint64_t n)
{
    for (uint64_t i = 0; i < n; i++) dst[i] = (uint8_t)"0123456789abcdef"[i % 16];
}

/* Executes the statement, then checks its one value: a string or bytes of size bytes equal to want, read in pieces. */
static bool run_expect(cn_stmt stmt, uint8_t type, const uint8_t *want, uint64_t size)
{
    cn_result result = {0};
    cn_batch batch = {0};
    cn_value value = {0};
    cn_lob lob = {0};
    uint64_t len = 0;
    bool ok = cn_execute(stmt, &result, nullptr) == CN_OK && cn_result_next(result, &batch, nullptr) == CN_OK;
    if (ok) ok = cn_batch_value(batch, 0, 0, &value) == CN_OK && value.type == type;
    if (ok) ok = cn_lob_open(batch, 0, 0, &lob, nullptr) == CN_OK && cn_lob_size(lob, &len) == CN_OK && len == size;
    if (ok) ok = read_pieces(lob, want, size);
    if (lob.v != 0) ok = cn_lob_close(lob) == CN_OK && ok;
    if (ok) ok = cn_batch_release(batch) == CN_OK;
    if (ok) ok = cn_result_next(result, &batch, nullptr) == CN_EOF;
    if (result.v != 0) ok = cn_result_close(result) == CN_OK && ok;
    return ok;
}

CN_TEST(u_api_engine_param_large_value)
{
    char path[CN_TEST_PATH];
    cn_db database;
    cn_conn conn;
    cn_stmt stmt;
    cn_value value = {0};
    static const char text[] = "RETURN $p AS v";
    static const uint8_t abc[] = "abc";
    uint8_t *big = malloc(LOB_PARAM);
    CN_CHECK(big != nullptr);
    fill_hex(big, LOB_PARAM);
    scratch_path(path, sizeof path, "param_large_value");
    CN_CHECK(db_open_at(path, &database) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(prepare(conn, text, sizeof text - 1, &stmt) == CN_OK);
    value.type = CN_TYPE_STRING;
    value.u.bytes.ptr = big;
    value.u.bytes.len = LOB_PARAM;
    CN_CHECK(cn_bind_value(stmt, "p", 1, &value) == CN_OK);
    CN_CHECK(run_expect(stmt, CN_TYPE_STRING, big, LOB_PARAM));
    CN_CHECK(run_expect(stmt, CN_TYPE_STRING, big, LOB_PARAM));
    value.u.bytes.ptr = abc;
    value.u.bytes.len = sizeof abc - 1;
    CN_CHECK(cn_bind_value(stmt, "p", 1, &value) == CN_OK);
    CN_CHECK(run_expect(stmt, CN_TYPE_STRING, abc, sizeof abc - 1));
    value.type = CN_TYPE_BYTES;
    value.u.bytes.ptr = big;
    value.u.bytes.len = LOB_PARAM;
    CN_CHECK(cn_bind_value(stmt, "p", 1, &value) == CN_OK);
    CN_CHECK(run_expect(stmt, CN_TYPE_BYTES, big, LOB_PARAM));
    CN_CHECK(run_expect(stmt, CN_TYPE_BYTES, big, LOB_PARAM));
    CN_CHECK(cn_stmt_close(stmt) == CN_OK);
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(path));
    free(big);
}

CN_TEST(u_api_engine_param_large_writer)
{
    char path[CN_TEST_PATH];
    cn_db database;
    cn_conn conn;
    cn_stmt stmt;
    static const char text[] = "RETURN $p AS v";
    uint8_t *big = malloc(LOB_PARAM);
    CN_CHECK(big != nullptr);
    fill_hex(big, LOB_PARAM);
    scratch_path(path, sizeof path, "param_large_writer");
    CN_CHECK(db_open_at(path, &database) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(prepare(conn, text, sizeof text - 1, &stmt) == CN_OK);
    CN_CHECK(bind_bytes(stmt, "p", CN_TYPE_STRING, big, LOB_PARAM) == CN_OK);
    CN_CHECK(run_expect(stmt, CN_TYPE_STRING, big, LOB_PARAM));
    CN_CHECK(run_expect(stmt, CN_TYPE_STRING, big, LOB_PARAM));
    CN_CHECK(cn_stmt_close(stmt) == CN_OK);
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(path));
    free(big);
}

CN_TEST(u_lob_element_args)
{
    char path[CN_TEST_PATH];
    cn_db database;
    cn_conn conn;
    cn_stmt stmt;
    cn_result result;
    cn_batch batch;
    cn_value value;
    cn_value_reader reader = {0};
    static const char text[] = "RETURN 1 AS i";
    scratch_path(path, sizeof path, "lob_element");
    CN_CHECK(db_open_at(path, &database) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(prepare(conn, text, sizeof text - 1, &stmt) == CN_OK);
    CN_CHECK(first_batch(stmt, &result, &batch) == CN_OK);
    CN_CHECK(cn_batch_value(batch, 0, 0, &value) == CN_OK && value.type == CN_TYPE_INT64);
    CN_CHECK(cn_element_open(batch, &value, CN_PART_LABELS, nullptr, 0, &reader, nullptr) == CN_ERR_TYPE);
    CN_CHECK(reader.v == 0);
    CN_CHECK(cn_element_open(batch, nullptr, CN_PART_LABELS, nullptr, 0, &reader, nullptr) == CN_ERR_ARGUMENT);
    CN_CHECK(cn_element_open(batch, &value, CN_PART_LABELS, nullptr, 0, nullptr, nullptr) == CN_ERR_ARGUMENT);
    CN_CHECK(cn_batch_release(batch) == CN_OK);
    CN_CHECK(cn_result_next(result, &batch, nullptr) == CN_EOF);
    CN_CHECK(cn_result_close(result) == CN_OK);
    CN_CHECK(cn_stmt_close(stmt) == CN_OK);
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(path));
}

/* A batch that outlives its result still reads the large parameter it was made from after the parameter is rebound; a
 * rebind once the batch is gone gives the old value back. */
CN_TEST(u_api_engine_rebind_under_batch)
{
    char path[CN_TEST_PATH];
    cn_db database;
    cn_conn conn;
    cn_stmt stmt;
    cn_result result;
    cn_batch batch;
    cn_lob lob;
    static const char text[] = "RETURN $p AS v";
    uint8_t *big = malloc(LOB_PARAM), *other = malloc(LOB_PARAM);
    CN_CHECK(big != nullptr && other != nullptr);
    fill_letters(big, LOB_PARAM);
    memset(other, 'z', LOB_PARAM);
    scratch_path(path, sizeof path, "rebind_under_batch");
    CN_CHECK(db_open_at(path, &database) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(prepare(conn, text, sizeof text - 1, &stmt) == CN_OK);
    CN_CHECK(bind_bytes(stmt, "p", CN_TYPE_STRING, big, LOB_PARAM) == CN_OK);
    CN_CHECK(first_batch(stmt, &result, &batch) == CN_OK);
    CN_CHECK(cn_result_close(result) == CN_OK);
    for (uint32_t i = 0; i < 3; i++) CN_CHECK(bind_bytes(stmt, "p", CN_TYPE_STRING, other, LOB_PARAM) == CN_OK);
    CN_CHECK(cn_lob_open(batch, 0, 0, &lob, nullptr) == CN_OK);
    CN_CHECK(read_pieces(lob, big, LOB_PARAM));
    CN_CHECK(cn_lob_close(lob) == CN_OK && cn_batch_release(batch) == CN_OK);
    CN_CHECK(bind_bytes(stmt, "p", CN_TYPE_STRING, big, LOB_PARAM) == CN_OK);
    CN_CHECK(run_expect(stmt, CN_TYPE_STRING, big, LOB_PARAM));
    CN_CHECK(cn_stmt_close(stmt) == CN_OK);
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(path));
    free(big);
    free(other);
}

cn_status api_stmt_temp_extents(cn_stmt handle, uint64_t *out); /* api's test hook */
enum : uint32_t { LOB_REBIND = 100000 };

/* A parameter that is rebound again and again keeps at most one temp value: its old value goes at the rebind, and a
 * small value after a large one gives the large one back. */
CN_TEST(u_api_engine_rebind_large)
{
    char path[CN_TEST_PATH];
    cn_db database;
    cn_conn conn;
    cn_stmt stmt, probe;
    cn_value value = {0};
    static const char text[] = "RETURN $p AS v";
    static const uint8_t abc[] = "abc";
    uint8_t *big = malloc(LOB_REBIND);
    uint64_t base = 0, steady = 0, extents = 0;
    CN_CHECK(big != nullptr);
    fill_hex(big, LOB_REBIND);
    scratch_path(path, sizeof path, "rebind_large");
    CN_CHECK(db_open_at(path, &database) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(prepare(conn, text, sizeof text - 1, &probe) == CN_OK);
    CN_CHECK(api_stmt_temp_extents(probe, &base) == CN_OK);
    CN_CHECK(prepare(conn, text, sizeof text - 1, &stmt) == CN_OK);
    for (uint32_t i = 0; i < 50; i++) {
        CN_CHECK(bind_bytes(stmt, "p", CN_TYPE_STRING, big, LOB_REBIND) == CN_OK);
        CN_CHECK(api_stmt_temp_extents(stmt, &extents) == CN_OK);
        if (i == 1) steady = extents;
        CN_CHECK(i < 1 || extents == steady);
        if (i % 10 == 0) CN_CHECK(run_expect(stmt, CN_TYPE_STRING, big, LOB_REBIND));
    }
    value.type = CN_TYPE_STRING;
    value.u.bytes.ptr = abc;
    value.u.bytes.len = sizeof abc - 1;
    CN_CHECK(cn_bind_value(stmt, "p", 1, &value) == CN_OK);
    CN_CHECK(api_stmt_temp_extents(stmt, &extents) == CN_OK && extents < steady);
    CN_CHECK(run_expect(stmt, CN_TYPE_STRING, abc, sizeof abc - 1));
    CN_CHECK(bind_bytes(stmt, "p", CN_TYPE_STRING, big, LOB_REBIND) == CN_OK);
    CN_CHECK(cn_stmt_close(stmt) == CN_OK);
    CN_CHECK(api_stmt_temp_extents(probe, &extents) == CN_OK && extents == base);
    CN_CHECK(cn_stmt_close(probe) == CN_OK);
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(path));
    free(big);
}
