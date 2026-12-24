/* Value writers and statement options over the real engine: parameters streamed through cn_bind_value_begin and read
 * back by statements, the misuse and lifetime rules of the writer, and each cn_stmt_set_u64 option. */
#include "engine_test.h"

#include <string.h>

cn_status api_stmt_param_read(cn_stmt handle, const char *name, uint64_t name_len, uint64_t off, uint8_t *dst,
                              uint32_t cap, uint32_t *n, uint64_t *len); /* api's test hook */

enum : uint32_t { PIECE = 100000, STREAM_BYTES = 1100000, READ_PIECE = 65536 };

static char path[CN_TEST_PATH];
static uint8_t piece[PIECE];
static uint8_t read_back[READ_PIECE];

static uint8_t text_at(uint64_t i)
{
    return (uint8_t)('a' + i % 26);
}

static uint8_t bytes_at(uint64_t i)
{
    return (uint8_t)(i * 7 + 3);
}

static bool same_value(const cn_value *got, const cn_value *want)
{
    if (got->type != want->type) return false;
    switch (want->type) {
    case CN_TYPE_NULL: return true;
    case CN_TYPE_BOOL: return got->u.boolean == want->u.boolean;
    case CN_TYPE_INT64: return got->u.i64 == want->u.i64;
    case CN_TYPE_FLOAT64: return memcmp(&got->u.f64, &want->u.f64, sizeof want->u.f64) == 0;
    case CN_TYPE_STRING:
    case CN_TYPE_BYTES:
        return got->u.bytes.len == want->u.bytes.len &&
               (want->u.bytes.len == 0 || memcmp(got->u.bytes.ptr, want->u.bytes.ptr, want->u.bytes.len) == 0);
    case CN_TYPE_DATE: return got->u.temporal.days == want->u.temporal.days;
    case CN_TYPE_LOCAL_TIME: return got->u.temporal.nanos == want->u.temporal.nanos;
    case CN_TYPE_LOCAL_DATETIME:
        return got->u.temporal.days == want->u.temporal.days && got->u.temporal.nanos == want->u.temporal.nanos;
    case CN_TYPE_DURATION:
        return got->u.duration.months == want->u.duration.months && got->u.duration.days == want->u.duration.days &&
               got->u.duration.seconds == want->u.duration.seconds && got->u.duration.nanos == want->u.duration.nanos;
    case CN_TYPE_UUID: return memcmp(got->u.uuid, want->u.uuid, sizeof want->u.uuid) == 0;
    default: return false;
    }
}

/* The first cell of the statement "RETURN $p AS v" is want. */
static bool cell_matches(cn_stmt stmt, const cn_value *want)
{
    cn_result result;
    cn_batch batch;
    cn_value got;
    bool same = false;
    if (cn_execute(stmt, &result, nullptr) != CN_OK) return false;
    if (cn_result_next(result, &batch, nullptr) == CN_OK) {
        same = cn_batch_value(batch, 0, 0, &got) == CN_OK && same_value(&got, want);
        (void)cn_batch_release(batch);
    }
    return cn_result_close(result) == CN_OK && same;
}

/* Binds a value as the whole value of parameter name, with one scalar call. */
static cn_status bind_with(cn_stmt stmt, const char *name, const cn_value *value)
{
    cn_value_writer writer = {0};
    cn_status status = cn_bind_value_begin(stmt, name, strlen(name), &writer);
    if (status == CN_OK) status = cn_value_writer_scalar(writer, value);
    if (status == CN_OK)
        status = cn_value_writer_end(writer);
    else if (writer.v != 0)
        (void)cn_value_writer_close(writer);
    return status;
}

static void token(char *out, size_t *at, const char *text)
{
    size_t n = strlen(text);
    memcpy(out + *at, text, n);
    *at += n;
    out[*at] = 0;
}

/* The shape of the first cell, a list: [ ] for lists, { } for maps, K then a for each map key, and each scalar as a
 * token (1, 2, 3 for ints, t or f for bools). Any other event fails the read. */
static bool shape_of(cn_stmt stmt, char *out)
{
    cn_result result;
    cn_batch batch;
    cn_value cell;
    cn_value_reader reader;
    cn_value_event event = 0;
    cn_value scalar;
    size_t at = 0;
    bool ok = false;
    out[0] = 0;
    if (cn_execute(stmt, &result, nullptr) != CN_OK) return false;
    if (cn_result_next(result, &batch, nullptr) == CN_OK) {
        if (cn_batch_value(batch, 0, 0, &cell) == CN_OK &&
            cn_value_reader_open(batch, 0, 0, &reader, nullptr) == CN_OK) {
            ok = true;
            while (ok && cn_value_reader_next(reader, &event, &scalar, nullptr) == CN_OK && event != CN_VE_END) {
                if (event == CN_VE_LIST_BEGIN)
                    token(out, &at, "[");
                else if (event == CN_VE_LIST_END)
                    token(out, &at, "]");
                else if (event == CN_VE_MAP_BEGIN)
                    token(out, &at, "{");
                else if (event == CN_VE_MAP_END)
                    token(out, &at, "}");
                else if (event == CN_VE_MAP_KEY && scalar.type == CN_TYPE_STRING)
                    token(out, &at, scalar.u.bytes.len == 1 && scalar.u.bytes.ptr[0] == 'a' ? "Ka" : "Kx");
                else if (event == CN_VE_SCALAR && scalar.type == CN_TYPE_INT64 && scalar.u.i64 >= 1 &&
                         scalar.u.i64 <= 3)
                    token(out, &at, scalar.u.i64 == 1 ? "1" : scalar.u.i64 == 2 ? "2" : "3");
                else if (event == CN_VE_SCALAR && scalar.type == CN_TYPE_BOOL)
                    token(out, &at, scalar.u.boolean ? "t" : "f");
                else
                    ok = false;
            }
            ok = ok && event == CN_VE_END && cn_value_reader_close(reader) == CN_OK;
        }
        (void)cn_batch_release(batch);
    }
    return cn_result_close(result) == CN_OK && ok;
}

/* The number of rows that the statement returns, or -1 when it fails. */
static int64_t rows_of(cn_stmt stmt)
{
    cn_result result;
    cn_batch batch;
    uint32_t n = 0;
    int64_t rows = 0;
    if (cn_execute(stmt, &result, nullptr) != CN_OK) return -1;
    while (cn_result_next(result, &batch, nullptr) == CN_OK) {
        if (cn_batch_rows(batch, &n) == CN_OK) rows += n;
        (void)cn_batch_release(batch);
    }
    return cn_result_close(result) == CN_OK ? rows : -1;
}

CN_TEST(u_api_value_writer_scalars)
{
    cn_db database;
    cn_conn conn;
    cn_stmt stmt;
    static const uint8_t blob[3] = {0, 1, 255};
    static const uint8_t id[16] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
    cn_value uuid = {.type = CN_TYPE_UUID};
    memcpy(uuid.u.uuid, id, sizeof id);
    scratch_path(path, sizeof path, "w_scalars");
    CN_CHECK(db_open_at(path, &database) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(cn_prepare(conn, CN_LANG_OPENCYPHER, "RETURN $p AS v", 14, 0, &stmt, nullptr) == CN_OK);
    CN_CHECK(bind_with(stmt, "p", &(cn_value){.type = CN_TYPE_NULL}) == CN_OK);
    CN_CHECK(cell_matches(stmt, &(cn_value){.type = CN_TYPE_NULL}));
    CN_CHECK(bind_with(stmt, "p", &(cn_value){.type = CN_TYPE_BOOL, .u.boolean = 1}) == CN_OK);
    CN_CHECK(cell_matches(stmt, &(cn_value){.type = CN_TYPE_BOOL, .u.boolean = 1}));
    CN_CHECK(bind_with(stmt, "p", &(cn_value){.type = CN_TYPE_INT64, .u.i64 = INT64_MIN}) == CN_OK);
    CN_CHECK(cell_matches(stmt, &(cn_value){.type = CN_TYPE_INT64, .u.i64 = INT64_MIN}));
    CN_CHECK(bind_with(stmt, "p", &(cn_value){.type = CN_TYPE_FLOAT64, .u.f64 = -0.0}) == CN_OK);
    CN_CHECK(cell_matches(stmt, &(cn_value){.type = CN_TYPE_FLOAT64, .u.f64 = -0.0}));
    CN_CHECK(bind_with(stmt, "p",
                       &(cn_value){.type = CN_TYPE_STRING, .u.bytes = {(const uint8_t *)"h\xc3\xa9llo", 6}}) == CN_OK);
    CN_CHECK(cell_matches(stmt, &(cn_value){.type = CN_TYPE_STRING, .u.bytes = {(const uint8_t *)"h\xc3\xa9llo", 6}}));
    CN_CHECK(bind_with(stmt, "p", &(cn_value){.type = CN_TYPE_BYTES, .u.bytes = {blob, sizeof blob}}) == CN_OK);
    CN_CHECK(cell_matches(stmt, &(cn_value){.type = CN_TYPE_BYTES, .u.bytes = {blob, sizeof blob}}));
    CN_CHECK(bind_with(stmt, "p", &(cn_value){.type = CN_TYPE_DATE, .u.temporal.days = 20000}) == CN_OK);
    CN_CHECK(cell_matches(stmt, &(cn_value){.type = CN_TYPE_DATE, .u.temporal.days = 20000}));
    CN_CHECK(bind_with(stmt, "p", &(cn_value){.type = CN_TYPE_LOCAL_TIME, .u.temporal.nanos = 3600000000007}) == CN_OK);
    CN_CHECK(cell_matches(stmt, &(cn_value){.type = CN_TYPE_LOCAL_TIME, .u.temporal.nanos = 3600000000007}));
    CN_CHECK(bind_with(stmt, "p",
                       &(cn_value){.type = CN_TYPE_LOCAL_DATETIME,
                                   .u.temporal.days = 10,
                                   .u.temporal.nanos = 3600000000000}) == CN_OK);
    CN_CHECK(cell_matches(
        stmt, &(cn_value){.type = CN_TYPE_LOCAL_DATETIME, .u.temporal.days = 10, .u.temporal.nanos = 3600000000000}));
    CN_CHECK(bind_with(stmt, "p",
                       &(cn_value){.type = CN_TYPE_DURATION,
                                   .u.duration = {.months = 14, .days = 3, .seconds = 90, .nanos = 500}}) == CN_OK);
    CN_CHECK(cell_matches(stmt, &(cn_value){.type = CN_TYPE_DURATION,
                                            .u.duration = {.months = 14, .days = 3, .seconds = 90, .nanos = 500}}));
    CN_CHECK(bind_with(stmt, "p", &uuid) == CN_OK);
    CN_CHECK(cell_matches(stmt, &uuid));
    CN_CHECK(cn_stmt_close(stmt) == CN_OK);
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(path));
}

/* Many scalars in one call are the same calls one by one: a refused one leaves those before it written and the writer
 * ready for more. */
CN_TEST(u_api_value_writer_many)
{
    cn_db database;
    cn_conn conn;
    cn_stmt stmt;
    char shape[64];
    cn_value values[4] = {{.type = CN_TYPE_INT64, .u.i64 = 1},
                          {.type = CN_TYPE_BOOL, .u.boolean = 1},
                          {.type = CN_TYPE_NODE},
                          {.type = CN_TYPE_INT64, .u.i64 = 2}};
    scratch_path(path, sizeof path, "w_many");
    CN_CHECK(db_open_at(path, &database) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(cn_prepare(conn, CN_LANG_OPENCYPHER, "RETURN $p AS v", 14, 0, &stmt, nullptr) == CN_OK);
    cn_value_writer w = {0};
    CN_CHECK(cn_bind_value_begin(stmt, "p", 1, &w) == CN_OK);
    CN_CHECK(cn_value_writer_begin(w, CN_VE_LIST_BEGIN) == CN_OK);
    CN_CHECK(cn_value_writer_scalars(w, nullptr, 1) == CN_ERR_ARGUMENT &&
             cn_value_writer_scalars(w, nullptr, 0) == CN_OK);
    CN_CHECK(cn_value_writer_scalars(w, values, 4) == CN_ERR_UNSUPPORTED);
    CN_CHECK(cn_value_writer_scalars(w, values, 2) == CN_OK && cn_value_writer_scalar(w, &values[3]) == CN_OK);
    CN_CHECK(cn_value_writer_end(w) == CN_OK);
    CN_CHECK(shape_of(stmt, shape));
    CN_CHECK(strcmp(shape, "[1t1t2]") == 0);
    CN_CHECK(cn_bind_value_begin(stmt, "p", 1, &w) == CN_OK);
    CN_CHECK(cn_value_writer_scalars(w, values, 2) == CN_ERR_MISUSE);
    CN_CHECK(cn_value_writer_end(w) == CN_OK);
    CN_CHECK(cell_matches(stmt, &values[0]));
    CN_CHECK(cn_stmt_close(stmt) == CN_OK);
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(path));
}

CN_TEST(u_api_value_writer_nested)
{
    cn_db database;
    cn_conn conn;
    cn_stmt stmt;
    char shape[64];
    scratch_path(path, sizeof path, "w_nested");
    CN_CHECK(db_open_at(path, &database) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(cn_prepare(conn, CN_LANG_OPENCYPHER, "RETURN $p AS v", 14, 0, &stmt, nullptr) == CN_OK);
    cn_value_writer w = {0};
    CN_CHECK(cn_bind_value_begin(stmt, "p", 1, &w) == CN_OK);
    CN_CHECK(cn_value_writer_begin(w, CN_VE_LIST_BEGIN) == CN_OK);
    CN_CHECK(cn_value_writer_scalar(w, &(cn_value){.type = CN_TYPE_INT64, .u.i64 = 1}) == CN_OK);
    CN_CHECK(cn_value_writer_begin(w, CN_VE_LIST_BEGIN) == CN_OK);
    CN_CHECK(cn_value_writer_scalar(w, &(cn_value){.type = CN_TYPE_INT64, .u.i64 = 2}) == CN_OK);
    CN_CHECK(cn_value_writer_scalar(w, &(cn_value){.type = CN_TYPE_INT64, .u.i64 = 3}) == CN_OK);
    CN_CHECK(cn_value_writer_end(w) == CN_OK);
    CN_CHECK(cn_value_writer_begin(w, CN_VE_MAP_BEGIN) == CN_OK);
    CN_CHECK(cn_value_writer_begin(w, CN_VE_MAP_KEY) == CN_OK);
    CN_CHECK(cn_value_writer_bytes(w, "a", 1) == CN_OK);
    CN_CHECK(cn_value_writer_end(w) == CN_OK);
    CN_CHECK(cn_value_writer_scalar(w, &(cn_value){.type = CN_TYPE_INT64, .u.i64 = 1}) == CN_OK);
    CN_CHECK(cn_value_writer_begin(w, CN_VE_MAP_KEY) == CN_OK);
    CN_CHECK(cn_value_writer_bytes(w, "b", 1) == CN_OK);
    CN_CHECK(cn_value_writer_end(w) == CN_OK);
    CN_CHECK(cn_value_writer_begin(w, CN_VE_LIST_BEGIN) == CN_OK);
    CN_CHECK(cn_value_writer_scalar(w, &(cn_value){.type = CN_TYPE_BOOL, .u.boolean = 1}) == CN_OK);
    CN_CHECK(cn_value_writer_end(w) == CN_OK);
    CN_CHECK(cn_value_writer_end(w) == CN_OK);
    CN_CHECK(cn_value_writer_end(w) == CN_OK);
    CN_CHECK(cn_value_writer_close(w) == CN_OK);
    CN_CHECK(shape_of(stmt, shape));
    CN_CHECK(strcmp(shape, "[1[23]{Ka1Kx[t]}]") == 0);
    CN_CHECK(cn_stmt_close(stmt) == CN_OK);
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(path));
}

/* One string and one bytes value over 1 MiB, each written in pieces and read back in pieces equal to what was
 * written. */
CN_TEST(u_api_value_writer_stream)
{
    cn_db database;
    cn_conn conn;
    cn_stmt stmt;
    cn_value_writer w = {0};
    scratch_path(path, sizeof path, "w_stream");
    CN_CHECK(db_open_at(path, &database) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(cn_prepare(conn, CN_LANG_OPENCYPHER, "RETURN $s AS s, $b AS b", 23, 0, &stmt, nullptr) == CN_OK);
    CN_CHECK(cn_bind_value_begin(stmt, "s", 1, &w) == CN_OK);
    CN_CHECK(cn_value_writer_scalar(
                 w, &(cn_value){.type = CN_TYPE_STRING, .flags = CN_VALUE_LARGE, .u.bytes.len = STREAM_BYTES}) ==
             CN_OK);
    for (uint64_t at = 0; at < STREAM_BYTES; at += PIECE) {
        uint32_t n = STREAM_BYTES - at < PIECE ? (uint32_t)(STREAM_BYTES - at) : PIECE;
        for (uint32_t i = 0; i < n; i++) piece[i] = text_at(at + i);
        CN_CHECK(cn_value_writer_bytes(w, piece, n) == CN_OK);
    }
    CN_CHECK(cn_value_writer_end(w) == CN_OK);
    CN_CHECK(cn_bind_value_begin(stmt, "b", 1, &w) == CN_OK);
    CN_CHECK(cn_value_writer_scalar(
                 w, &(cn_value){.type = CN_TYPE_BYTES, .flags = CN_VALUE_LARGE, .u.bytes.len = STREAM_BYTES}) == CN_OK);
    for (uint64_t at = 0; at < STREAM_BYTES; at += PIECE) {
        uint32_t n = STREAM_BYTES - at < PIECE ? (uint32_t)(STREAM_BYTES - at) : PIECE;
        for (uint32_t i = 0; i < n; i++) piece[i] = bytes_at(at + i);
        CN_CHECK(cn_value_writer_bytes(w, piece, n) == CN_OK);
    }
    CN_CHECK(cn_value_writer_end(w) == CN_OK);
    for (uint32_t which = 0; which < 2; which++) {
        const char *name = which == 0 ? "s" : "b";
        uint64_t len = 0;
        for (uint64_t off = 0; off < STREAM_BYTES;) {
            uint32_t n = 0;
            CN_CHECK(api_stmt_param_read(stmt, name, 1, off, read_back, READ_PIECE, &n, &len) == CN_OK);
            CN_CHECK(len == STREAM_BYTES && n > 0);
            for (uint32_t i = 0; i < n; i++)
                CN_CHECK(read_back[i] == (which == 0 ? text_at(off + i) : bytes_at(off + i)));
            off += n;
        }
    }
    CN_CHECK(cn_stmt_close(stmt) == CN_OK);
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(path));
}

CN_TEST(u_api_value_writer_unfinished)
{
    cn_db database;
    cn_conn conn;
    cn_stmt stmt;
    cn_value_writer w = {0};
    scratch_path(path, sizeof path, "w_unfinished");
    CN_CHECK(db_open_at(path, &database) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(cn_prepare(conn, CN_LANG_OPENCYPHER, "RETURN $p AS v", 14, 0, &stmt, nullptr) == CN_OK);
    CN_CHECK(cn_bind_value(stmt, "p", 1, &(cn_value){.type = CN_TYPE_INT64, .u.i64 = 7}) == CN_OK);
    CN_CHECK(cn_bind_value_begin(stmt, "p", 1, &w) == CN_OK);
    CN_CHECK(cn_value_writer_begin(w, CN_VE_LIST_BEGIN) == CN_OK);
    CN_CHECK(cn_value_writer_scalar(w, &(cn_value){.type = CN_TYPE_INT64, .u.i64 = 1}) == CN_OK);
    CN_CHECK(cn_value_writer_close(w) == CN_OK);
    CN_CHECK(cell_matches(stmt, &(cn_value){.type = CN_TYPE_INT64, .u.i64 = 7}));
    CN_CHECK(cn_bind_value_begin(stmt, "p", 1, &w) == CN_OK);
    CN_CHECK(cn_value_writer_scalar(
                 w, &(cn_value){.type = CN_TYPE_STRING, .flags = CN_VALUE_LARGE, .u.bytes.len = STREAM_BYTES}) ==
             CN_OK);
    CN_CHECK(cn_value_writer_bytes(w, piece, PIECE) == CN_OK);
    CN_CHECK(cn_value_writer_close(w) == CN_OK);
    CN_CHECK(cell_matches(stmt, &(cn_value){.type = CN_TYPE_INT64, .u.i64 = 7}));
    CN_CHECK(cn_bind_value_begin(stmt, "p", 1, &w) == CN_OK);
    CN_CHECK(cn_value_writer_end(w) == CN_ERR_MISUSE);
    CN_CHECK(cn_value_writer_close(w) == CN_OK);
    CN_CHECK(cn_stmt_close(stmt) == CN_OK);
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(path));
}

/* Refusals: each one leaves the writer as it was, so the value still completes. */
CN_TEST(u_api_value_writer_misuse)
{
    cn_db database;
    cn_conn conn;
    cn_stmt stmt;
    cn_value_writer w = {0};
    scratch_path(path, sizeof path, "w_misuse");
    CN_CHECK(db_open_at(path, &database) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(cn_prepare(conn, CN_LANG_OPENCYPHER, "RETURN $p AS v", 14, 0, &stmt, nullptr) == CN_OK);
    CN_CHECK(cn_bind_value_begin(stmt, nullptr, 0, &w) == CN_ERR_ARGUMENT);
    CN_CHECK(cn_bind_value_begin(stmt, "p", 1, nullptr) == CN_ERR_ARGUMENT);
    CN_CHECK(cn_bind_value_begin(stmt, "nope", 4, &w) == CN_ERR_ARGUMENT && w.v == 0);
    CN_CHECK(cn_bind_value_begin(stmt, "p", 1, &w) == CN_OK);
    CN_CHECK(cn_value_writer_end(w) == CN_ERR_MISUSE);
    CN_CHECK(cn_value_writer_bytes(w, "x", 1) == CN_ERR_MISUSE);
    CN_CHECK(cn_value_writer_begin(w, CN_VE_PATH_BEGIN) == CN_ERR_ARGUMENT);
    CN_CHECK(cn_value_writer_scalar(w, nullptr) == CN_ERR_ARGUMENT);
    CN_CHECK(cn_value_writer_begin(w, CN_VE_MAP_BEGIN) == CN_OK);
    CN_CHECK(cn_value_writer_scalar(w, &(cn_value){.type = CN_TYPE_INT64, .u.i64 = 1}) == CN_ERR_MISUSE);
    CN_CHECK(cn_value_writer_begin(w, CN_VE_MAP_KEY) == CN_OK);
    CN_CHECK(cn_value_writer_bytes(w, "a", 1) == CN_OK);
    CN_CHECK(cn_value_writer_end(w) == CN_OK);
    CN_CHECK(cn_value_writer_end(w) == CN_ERR_ARGUMENT);
    CN_CHECK(cn_value_writer_close(w) == CN_OK);
    CN_CHECK(cn_bind_value_begin(stmt, "p", 1, &w) == CN_OK);
    CN_CHECK(cn_value_writer_begin(w, CN_VE_MAP_KEY) == CN_ERR_MISUSE);
    CN_CHECK(cn_value_writer_close(w) == CN_OK);
    CN_CHECK(cn_bind_value_begin(stmt, "p", 1, &w) == CN_OK);
    CN_CHECK(cn_value_writer_scalar(
                 w, &(cn_value){.type = CN_TYPE_STRING, .flags = CN_VALUE_LARGE, .u.bytes.len = 3}) == CN_OK);
    CN_CHECK(cn_value_writer_bytes(w, "abcd", 4) == CN_ERR_ARGUMENT);
    CN_CHECK(cn_value_writer_bytes(w, "abc", 3) == CN_OK);
    CN_CHECK(cn_value_writer_end(w) == CN_OK);
    CN_CHECK(cell_matches(stmt, &(cn_value){.type = CN_TYPE_STRING, .u.bytes = {(const uint8_t *)"abc", 3}}));
    CN_CHECK(cn_stmt_close(stmt) == CN_OK);
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(path));
}

/* One open writer per parameter; a second on the same parameter name is refused until the first closes. */
CN_TEST(u_api_value_writer_second)
{
    cn_db database;
    cn_conn conn;
    cn_stmt stmt;
    cn_value_writer first = {0}, second = {0}, other = {0};
    scratch_path(path, sizeof path, "w_second");
    CN_CHECK(db_open_at(path, &database) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(cn_prepare(conn, CN_LANG_OPENCYPHER, "RETURN $p AS v, $q AS w", 23, 0, &stmt, nullptr) == CN_OK);
    CN_CHECK(cn_bind_value_begin(stmt, "p", 1, &first) == CN_OK);
    CN_CHECK(cn_bind_value_begin(stmt, "p", 1, &second) == CN_ERR_MISUSE && second.v == 0);
    CN_CHECK(cn_bind_value_begin(stmt, "q", 1, &other) == CN_OK);
    CN_CHECK(cn_value_writer_close(other) == CN_OK);
    CN_CHECK(cn_value_writer_close(first) == CN_OK);
    CN_CHECK(cn_value_writer_close(first) == CN_OK);
    CN_CHECK(cn_bind_value_begin(stmt, "p", 1, &second) == CN_OK);
    CN_CHECK(cn_value_writer_scalar(second, &(cn_value){.type = CN_TYPE_INT64, .u.i64 = 5}) == CN_OK);
    CN_CHECK(cn_value_writer_end(second) == CN_OK);
    CN_CHECK(cn_bind_value_begin(stmt, "q", 1, &other) == CN_OK);
    CN_CHECK(cn_value_writer_close(other) == CN_OK);
    CN_CHECK(cn_stmt_close(stmt) == CN_OK);
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(path));
}

/* A writer of a finalized statement is refused. Closing it still works and leaves nothing open. */
CN_TEST(u_api_value_writer_finalized)
{
    cn_db database;
    cn_conn conn;
    cn_stmt stmt;
    cn_value_writer w = {0};
    scratch_path(path, sizeof path, "w_finalized");
    CN_CHECK(db_open_at(path, &database) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(cn_prepare(conn, CN_LANG_OPENCYPHER, "RETURN $p AS v", 14, 0, &stmt, nullptr) == CN_OK);
    CN_CHECK(cn_bind_value_begin(stmt, "p", 1, &w) == CN_OK);
    CN_CHECK(cn_value_writer_begin(w, CN_VE_LIST_BEGIN) == CN_OK);
    CN_CHECK(cn_stmt_close(stmt) == CN_OK);
    CN_CHECK(cn_value_writer_scalar(w, &(cn_value){.type = CN_TYPE_INT64, .u.i64 = 1}) == CN_ERR_HANDLE_CLOSED);
    CN_CHECK(cn_value_writer_bytes(w, "x", 1) == CN_ERR_HANDLE_CLOSED);
    CN_CHECK(cn_value_writer_end(w) == CN_ERR_HANDLE_CLOSED);
    CN_CHECK(cn_value_writer_close(w) == CN_OK);
    CN_CHECK(cn_value_writer_end(w) == CN_ERR_HANDLE_CLOSED);
    CN_CHECK(cn_value_writer_close((cn_value_writer){0}) == CN_ERR_HANDLE_CLOSED);
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(path));
}

/* Each option: the accepted values run, the refused ones give CN_ERR_ARGUMENT, the unsupported ones give
 * CN_ERR_UNSUPPORTED, and a closed statement is refused. */
CN_TEST(u_api_stmt_set_u64)
{
    cn_db database;
    cn_conn conn;
    cn_stmt stmt;
    scratch_path(path, sizeof path, "w_set_u64");
    CN_CHECK(db_open_at(path, &database) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(cn_prepare(conn, CN_LANG_OPENCYPHER, "UNWIND range(1, 5) AS x RETURN x", 32, 0, &stmt, nullptr) == CN_OK);
    CN_CHECK(cn_stmt_set_u64(stmt, CN_STMT_RESULT_CREDIT_BYTES, 65535) == CN_ERR_ARGUMENT);
    CN_CHECK(cn_stmt_set_u64(stmt, CN_STMT_RESULT_CREDIT_BYTES, 65536 * (CN_CREDIT_BATCHES_MAX + 1)) ==
             CN_ERR_ARGUMENT);
    CN_CHECK(cn_stmt_set_u64(stmt, CN_STMT_RESULT_CREDIT_BYTES, 65536 * 3 + 1) == CN_ERR_ARGUMENT);
    CN_CHECK(cn_stmt_set_u64(stmt, CN_STMT_RESULT_CREDIT_BYTES, 65536) == CN_OK);
    CN_CHECK(cn_stmt_set_u64(stmt, CN_STMT_PRIORITY, 9) == CN_ERR_ARGUMENT);
    CN_CHECK(cn_stmt_set_u64(stmt, CN_STMT_PRIORITY, 1001) == CN_ERR_ARGUMENT);
    CN_CHECK(cn_stmt_set_u64(stmt, CN_STMT_PRIORITY, 10) == CN_OK);
    CN_CHECK(cn_stmt_set_u64(stmt, CN_STMT_PRIORITY, 1000) == CN_OK);
    CN_CHECK(cn_stmt_set_u64(stmt, CN_STMT_TIMEOUT_MS, 60000) == CN_OK);
    CN_CHECK(cn_stmt_set_u64(stmt, CN_STMT_TIMEOUT_MS, UINT64_MAX) == CN_OK);
    CN_CHECK(cn_stmt_set_u64(stmt, CN_STMT_EXPLAIN_GRANT_BYTES, 1 << 20) == CN_ERR_ARGUMENT);
    CN_CHECK(cn_stmt_set_u64(stmt, CN_STMT_EXPLAIN_GRANT_BYTES, (2 << 20) + 1) == CN_ERR_ARGUMENT);
    CN_CHECK(cn_stmt_set_u64(stmt, CN_STMT_EXPLAIN_GRANT_BYTES, 2 << 20) == CN_OK);
    CN_CHECK(cn_stmt_set_u64(stmt, CN_STMT_EXPLAIN_GRANT_BYTES, 0) == CN_OK);
    CN_CHECK(cn_stmt_set_u64(stmt, 99, 1) == CN_ERR_ARGUMENT);
    CN_CHECK(cn_stmt_set_u64(stmt, CN_STMT_PRIORITY, 1000) == CN_OK);
    CN_CHECK(rows_of(stmt) == 5);
    CN_CHECK(cn_stmt_close(stmt) == CN_OK);
    CN_CHECK(cn_stmt_set_u64(stmt, CN_STMT_PRIORITY, 10) == CN_ERR_HANDLE_CLOSED);
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(path));
}

static uint32_t never_cancel(void *)
{
    return 0;
}

/* A run longer than CN_STMT_TIMEOUT_MS is cancelled, with or without a host poll. A bound that is not reached changes
 * nothing, and neither does 0. */
CN_TEST(u_api_stmt_timeout)
{
    static const char endless[] = "UNWIND range(1, 5000) AS a UNWIND range(1, 5000) AS b UNWIND range(1, 5000) AS c "
                                  "WITH a WHERE a < 0 RETURN count(*) AS n";
    cn_db database;
    cn_conn conn;
    cn_stmt stmt;
    cn_result result;
    cn_batch batch;
    static cn_error error;
    scratch_path(path, sizeof path, "w_timeout");
    CN_CHECK(db_open_at(path, &database) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(cn_prepare(conn, CN_LANG_OPENCYPHER, endless, sizeof endless - 1, 0, &stmt, nullptr) == CN_OK);
    CN_CHECK(cn_stmt_set_u64(stmt, CN_STMT_TIMEOUT_MS, 50) == CN_OK);
    for (uint32_t round = 0; round < 2; round++) {
        cn_status status = cn_execute(stmt, &result, &error);
        if (status == CN_OK) {
            status = cn_result_next(result, &batch, &error);
            if (status == CN_OK) cn_batch_release(batch);
            CN_CHECK(cn_result_close(result) == CN_OK);
        }
        CN_CHECK(status == CN_ERR_CANCELLED && strstr(cn_error_message(&error), "CN_STMT_TIMEOUT_MS") != nullptr);
        // The second round has a host poll that never cancels.
        CN_CHECK(cn_conn_set_interrupt(conn, 1000, never_cancel, nullptr) == CN_OK);
    }
    CN_CHECK(cn_stmt_close(stmt) == CN_OK);
    // One function call that builds a list without end is cancelled inside the build.
    static const char huge[] = "UNWIND range(1, 1000000000000) AS x WITH x WHERE x < 0 RETURN count(*) AS n";
    CN_CHECK(cn_prepare(conn, CN_LANG_OPENCYPHER, huge, sizeof huge - 1, 0, &stmt, nullptr) == CN_OK);
    CN_CHECK(cn_stmt_set_u64(stmt, CN_STMT_TIMEOUT_MS, 50) == CN_OK);
    cn_status huge_status = cn_execute(stmt, &result, &error);
    if (huge_status == CN_OK) {
        huge_status = cn_result_next(result, &batch, &error);
        if (huge_status == CN_OK) cn_batch_release(batch);
        CN_CHECK(cn_result_close(result) == CN_OK);
    }
    CN_CHECK(huge_status == CN_ERR_CANCELLED);
    CN_CHECK(cn_stmt_close(stmt) == CN_OK);
    CN_CHECK(cn_prepare(conn, CN_LANG_OPENCYPHER, "UNWIND range(1, 5) AS x RETURN x", 32, 0, &stmt, nullptr) == CN_OK);
    CN_CHECK(cn_stmt_set_u64(stmt, CN_STMT_TIMEOUT_MS, UINT64_MAX) == CN_OK);
    CN_CHECK(rows_of(stmt) == 5);
    CN_CHECK(cn_stmt_set_u64(stmt, CN_STMT_TIMEOUT_MS, 0) == CN_OK);
    CN_CHECK(rows_of(stmt) == 5);
    CN_CHECK(cn_stmt_close(stmt) == CN_OK);
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(path));
}
