/* Value calls over the real engine: large values under a one-batch credit, batch lease, parameters that look like JSON,
 * value text, text binding, the credit cap, Arrow COPY refusals, a busy element read and an Arrow source bound once. */
#include "engine_test.h"

#include "cn_arrow_abi.h"
#include "constellation_arrow.h"

#include <errno.h>
#include <stdlib.h>

enum : uint32_t { PIECE = 65537 };

CN_TEST(u_api_snapshot_expiry)
{
    cn_db db;
    cn_conn reader, writer;
    cn_stmt stmt;
    cn_result result;
    cn_batch batch;
    const cn_open_options options = {.struct_size = sizeof options,
                                     .threads = 2,
                                     .memory_limit = 64ull << 20,
                                     .max_snapshot_age_ms = 1,
                                     .max_txn_age_ms = 1};
    const char query[] = "UNWIND range(1, 20000) AS i RETURN i";
    CN_CHECK(cn_open(nullptr, 0, &options, &db, nullptr) == CN_OK);
    CN_CHECK(cn_connect(db, &reader, nullptr) == CN_OK && cn_connect(db, &writer, nullptr) == CN_OK);
    CN_CHECK(cn_prepare(reader, CN_LANG_OPENCYPHER, query, sizeof query - 1, 0, &stmt, nullptr) == CN_OK);
    CN_CHECK(cn_execute(stmt, &result, nullptr) == CN_OK);
    CN_CHECK(exec_text(writer, "UNWIND range(1, 1000) AS i CREATE (:N {k: i})") == CN_OK);
    CN_CHECK(cn_result_next(result, &batch, nullptr) == CN_ERR_SNAPSHOT_EXPIRED && !batch.v);
    CN_CHECK(cn_result_close(result) == CN_OK);
    CN_CHECK(cn_begin(reader, CN_TXN_READ_ONLY, nullptr) == CN_OK);
    CN_CHECK(exec_text(writer, "MATCH (n:N) SET n.k = n.k + 1") == CN_OK);
    CN_CHECK(cn_execute(stmt, &result, nullptr) == CN_ERR_SNAPSHOT_EXPIRED && !result.v);
    CN_CHECK(cn_rollback(reader) == CN_OK);
    CN_CHECK(cn_begin(reader, 0, nullptr) == CN_OK);
    CN_CHECK(exec_text(writer, "MATCH (n:N) SET n.k = n.k + 1") == CN_OK);
    CN_CHECK(cn_execute(stmt, &result, nullptr) == CN_ERR_TXN_ABORTED && !result.v);
    CN_CHECK(cn_commit(reader, nullptr, nullptr) == CN_ERR_TXN_ABORTED);
    CN_CHECK(cn_begin(reader, 0, nullptr) == CN_OK && cn_rollback(reader) == CN_OK);
    CN_CHECK(cn_stmt_close(stmt) == CN_OK);
    CN_CHECK(cn_disconnect(reader) == CN_OK && cn_disconnect(writer) == CN_OK && cn_close(db) == CN_OK);
}

CN_TEST(u_api_call_errors)
{
    cn_db db;
    cn_conn conn;
    cn_stmt stmt;
    cn_result result;
    cn_batch batch;
    cn_value_reader reader;
    cn_value_event event;
    cn_summary summary = {.struct_size = sizeof summary};
    const int64_t *ints;
    const uint8_t *valid;
    uint32_t n;
    static const char query[] = "UNWIND range(1, 20000) AS i RETURN i + $p AS x";
    CN_CHECK(cn_open(nullptr, 0, nullptr, &db, nullptr) == CN_OK);
    CN_CHECK(cn_connect(db, &conn, nullptr) == CN_OK);
    CN_CHECK(cn_begin(conn, UINT32_MAX, nullptr) == CN_ERR_ARGUMENT);
    CN_CHECK(cn_prepare((cn_conn){0}, CN_LANG_OPENCYPHER, query, sizeof query - 1, 0, &stmt, nullptr) ==
             CN_ERR_HANDLE_CLOSED);
    CN_CHECK(cn_prepare(conn, CN_LANG_OPENCYPHER, nullptr, 1, 0, &stmt, nullptr) == CN_ERR_ARGUMENT);
    cn_error bind_error;
    CN_CHECK(cn_bind_text((cn_stmt){0}, "p", 1, CN_TYPE_INT64, "1", 1, &bind_error) == CN_ERR_HANDLE_CLOSED);
    CN_CHECK(strstr(cn_error_message(&bind_error), "statement handle") != nullptr);
    CN_CHECK(cn_commit(conn, &(cn_commit_info){.struct_size = 3}, nullptr) == CN_ERR_ARGUMENT);
    CN_CHECK(cn_prepare(conn, CN_LANG_OPENCYPHER, query, sizeof query - 1, 0, &stmt, nullptr) == CN_OK);
    CN_CHECK(cn_bind_arrow_source(stmt, "rows", 4, nullptr) == CN_ERR_ARGUMENT);
    CN_CHECK(cn_bind_arrow_source(stmt, "rows", 4, &(struct ArrowArrayStream){0}) == CN_ERR_ARGUMENT);
    CN_CHECK(cn_stmt_param_count(stmt, nullptr) == CN_ERR_ARGUMENT);
    CN_CHECK(cn_stmt_param_name(stmt, 1, 0, nullptr, 0, &n, nullptr) == CN_ERR_ARGUMENT);
    CN_CHECK(cn_stmt_param_name(stmt, 0, 2, nullptr, 0, &n, nullptr) == CN_ERR_ARGUMENT);
    CN_CHECK(cn_bind_value(stmt, "p", 1, &(cn_value){.type = CN_TYPE_NODE}) == CN_ERR_UNSUPPORTED);
    CN_CHECK(cn_bind_value(stmt, "p", 1, &(cn_value){.type = CN_TYPE_INT64}) == CN_OK);
    CN_CHECK(cn_execute(stmt, nullptr, nullptr) == CN_ERR_ARGUMENT);
    CN_CHECK(cn_execute(stmt, &result, nullptr) == CN_OK);
    CN_CHECK(cn_result_column_count(result, nullptr) == CN_ERR_ARGUMENT);
    CN_CHECK(cn_result_column(result, 1, nullptr, nullptr) == CN_ERR_ARGUMENT);
    CN_CHECK(cn_result_column_name(result, 0, 2, nullptr, 0, &n) == CN_ERR_ARGUMENT);
    CN_CHECK(cn_result_summary(result, nullptr) == CN_ERR_ARGUMENT);
    CN_CHECK(cn_result_summary(result, &summary) == CN_ERR_MISUSE);
    CN_CHECK(cn_result_next(result, nullptr, nullptr) == CN_ERR_ARGUMENT);
    CN_CHECK(cn_result_next(result, &batch, nullptr) == CN_OK);
    CN_CHECK(cn_batch_rows(batch, nullptr) == CN_ERR_ARGUMENT);
    CN_CHECK(cn_batch_column_int64(batch, 1, &ints, &valid) == CN_ERR_ARGUMENT);
    CN_CHECK(cn_batch_column_double(batch, 0, nullptr, &valid) == CN_ERR_ARGUMENT);
    CN_CHECK(cn_batch_column_bool(batch, 0, &valid, nullptr) == CN_ERR_ARGUMENT);
    CN_CHECK(cn_value_reader_open(batch, 1, 0, &reader, nullptr) == CN_ERR_ARGUMENT);
    CN_CHECK(cn_value_reader_open(batch, 0, 0, &reader, nullptr) == CN_OK);
    CN_CHECK(cn_value_reader_next(reader, nullptr, nullptr, nullptr) == CN_ERR_ARGUMENT);
    CN_CHECK(cn_value_reader_skip(reader) == CN_ERR_MISUSE);
    CN_CHECK(cn_value_reader_close(reader) == CN_OK);
    CN_CHECK(cn_value_reader_next(reader, &event, nullptr, nullptr) == CN_ERR_HANDLE_CLOSED);
    CN_CHECK(cn_value_reader_skip(reader) == CN_ERR_HANDLE_CLOSED);
    CN_CHECK(cn_value_reader_close(reader) == CN_OK);
    CN_CHECK(cn_batch_release(batch) == CN_OK && cn_batch_release(batch) == CN_OK);
    CN_CHECK(cn_batch_rows(batch, &n) == CN_ERR_HANDLE_CLOSED);
    CN_CHECK(cn_result_close(result) == CN_OK && cn_result_close(result) == CN_OK);
    CN_CHECK(cn_result_next(result, &batch, nullptr) == CN_ERR_HANDLE_CLOSED);
    CN_CHECK(cn_stmt_close(stmt) == CN_OK && cn_stmt_close(stmt) == CN_OK);
    CN_CHECK(cn_stmt_param_count(stmt, &n) == CN_ERR_HANDLE_CLOSED);
    CN_CHECK(cn_disconnect(conn) == CN_OK && cn_disconnect(conn) == CN_OK);
    CN_CHECK(cn_rollback(conn) == CN_ERR_HANDLE_CLOSED);
    CN_CHECK(cn_close(db) == CN_OK);
}

/* Fills n bytes with cycle repeated. */
static void fill_cycle(uint8_t *buf, uint64_t n, const char *cycle, uint64_t period)
{
    for (uint64_t i = 0; i < n; i++) buf[i] = (uint8_t)cycle[i % period];
}

/* The lob holds exactly the n bytes at want, read in pieces of cap bytes. */
static bool lob_equals(cn_lob lob, const uint8_t *want, uint64_t n, uint32_t cap)
{
    uint8_t *buf = malloc(cap);
    uint64_t size = 0;
    uint64_t off = 0;
    bool ok = buf != nullptr && cn_lob_size(lob, &size) == CN_OK && size == n;
    while (ok && off < size) {
        uint32_t got = 0;
        ok = cn_lob_read(lob, off, buf, cap, &got, nullptr) == CN_OK && got > 0 && memcmp(buf, want + off, got) == 0;
        off += got;
    }
    free(buf);
    return ok && off == n;
}

/* The value's text in style is the len bytes at want. */
static bool text_is(const cn_value *value, uint32_t style, const char *want, size_t len)
{
    char buf[1024];
    uint32_t n = 0;
    uint8_t done = 0;
    return cn_value_text(value, style, 0, buf, sizeof buf, &n, &done) == CN_OK && done == 1 && n == len &&
           memcmp(buf, want, len) == 0;
}

/* A type, the text bound as it, and the plain and JSON text the cell reads back. */
struct bound_text {
    uint32_t type;
    const char *text;
    const char *plain;
    const char *json;
};

static const struct bound_text BOUND[] = {
    {CN_TYPE_NULL, "", "null", "null"},
    {CN_TYPE_BOOL, "true", "true", "true"},
    {CN_TYPE_INT64, "-42", "-42", "-42"},
    {CN_TYPE_FLOAT64, "2.5", "2.5", "2.5"},
    {CN_TYPE_DECIMAL, "12.50", "12.50", "12.50"},
    {CN_TYPE_STRING, "a\"b\n", "a\"b\n", "\"a\\\"b\\n\""},
    {CN_TYPE_DATE, "2024-02-29", "2024-02-29", "\"2024-02-29\""},
    {CN_TYPE_LOCAL_TIME, "12:00:01.5", "12:00:01.5", "\"12:00:01.5\""},
    {CN_TYPE_TIME, "12:00:01+02:00", "12:00:01+02:00", "\"12:00:01+02:00\""},
    {CN_TYPE_LOCAL_DATETIME, "2024-01-02T03:04:05", "2024-01-02T03:04:05", "\"2024-01-02T03:04:05\""},
    {CN_TYPE_DATETIME, "2024-01-02T03:04:05+01:00", "2024-01-02T03:04:05+01:00", "\"2024-01-02T03:04:05+01:00\""},
    {CN_TYPE_DATETIME, "2024-01-02T03:04:05+01:00[Europe/Paris]", "2024-01-02T03:04:05+01:00[Europe/Paris]",
     "\"2024-01-02T03:04:05+01:00[Europe/Paris]\""},
    {CN_TYPE_DURATION, "P1Y2M3DT4H5M6.5S", "P1Y2M3DT4H5M6.5S", "\"P1Y2M3DT4H5M6.5S\""},
};

static const uint8_t BYTES_RAW[] = {0x0a, 0xff};
static const cn_value BYTES_VALUE = {.type = CN_TYPE_BYTES, .u.bytes = {BYTES_RAW, sizeof BYTES_RAW}};
static const cn_value UUID_VALUE = {.type = CN_TYPE_UUID,
                                    .u.uuid = {0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0a, 0x0b,
                                               0x0c, 0x0d, 0x0e, 0x0f}};
static const cn_value FAR_SMALL = {.type = CN_TYPE_DECIMAL,
                                   .u.decimal = {.digits = "1", .digits_len = 1, .scale = INT64_C(1) << 62}};
static const cn_value FAR_BIG = {
    .type = CN_TYPE_DECIMAL,
    .u.decimal = {.digits = "25", .digits_len = 2, .scale = -(INT64_C(1) << 62), .negative = 1}};

/* Binds $v from text as type, or from value when given, and checks the cell's plain and JSON text. */
static bool check_bound(cn_conn conn, uint32_t type, const char *text, const cn_value *value, const char *plain,
                        const char *json)
{
    static const char query[] = "RETURN $v AS v";
    cn_stmt stmt = {0};
    cn_result result = {0};
    cn_batch batch = {0};
    cn_value cell = {0};
    bool ok = cn_prepare(conn, CN_LANG_OPENCYPHER, query, strlen(query), 0, &stmt, nullptr) == CN_OK;
    if (ok && value != nullptr) ok = cn_bind_value(stmt, "v", 1, value) == CN_OK;
    if (ok && value == nullptr) ok = cn_bind_text(stmt, "v", 1, type, text, strlen(text), nullptr) == CN_OK;
    if (ok)
        ok = cn_execute(stmt, &result, nullptr) == CN_OK && cn_result_next(result, &batch, nullptr) == CN_OK &&
             cn_batch_value(batch, 0, 0, &cell) == CN_OK;
    ok = ok && text_is(&cell, CN_TEXT_PLAIN, plain, strlen(plain)) && text_is(&cell, CN_TEXT_JSON, json, strlen(json));
    if (!ok) printf("  bound value %s\n", plain);
    if (batch.v != 0) ok = cn_batch_release(batch) == CN_OK && ok;
    if (result.v != 0) ok = cn_result_close(result) == CN_OK && ok;
    if (stmt.v != 0) ok = cn_stmt_close(stmt) == CN_OK && ok;
    return ok;
}

/* A 3,000-digit decimal is a large value; its lob reads its text, and every offset is read in pieces of 1, 7 and 4096
 * bytes. */
enum { LARGE_DIGITS = 3000, LARGE_SCALE = 2 };

static bool large_decimal_text(cn_conn conn)
{
    static const char query[] = "RETURN $big AS big";
    static const uint32_t caps[] = {1, 7, 4096};
    char *digits = malloc(LARGE_DIGITS);
    char *want = malloc(LARGE_DIGITS + 1);
    cn_stmt stmt = {0};
    cn_result result = {0};
    cn_batch batch = {0};
    cn_value cell = {0};
    cn_lob lob = {0};
    uint64_t size = 0;
    bool ok = digits != nullptr && want != nullptr;
    for (uint32_t i = 0; ok && i < LARGE_DIGITS; i++) digits[i] = (char)('1' + i % 9);
    if (ok) {
        memcpy(want, digits, LARGE_DIGITS - LARGE_SCALE);
        want[LARGE_DIGITS - LARGE_SCALE] = '.';
        memcpy(want + LARGE_DIGITS - LARGE_SCALE + 1, digits + LARGE_DIGITS - LARGE_SCALE, LARGE_SCALE);
    }
    const cn_value param = {.type = CN_TYPE_DECIMAL,
                            .u.decimal = {.digits = digits, .digits_len = LARGE_DIGITS, .scale = LARGE_SCALE}};
    ok = ok && cn_prepare(conn, CN_LANG_OPENCYPHER, query, strlen(query), 0, &stmt, nullptr) == CN_OK;
    ok = ok && cn_bind_value(stmt, "big", 3, &param) == CN_OK;
    ok = ok && cn_execute(stmt, &result, nullptr) == CN_OK && cn_result_next(result, &batch, nullptr) == CN_OK;
    ok = ok && cn_batch_value(batch, 0, 0, &cell) == CN_OK && (cell.flags & CN_VALUE_LARGE) != 0;
    ok = ok && cn_lob_open(batch, 0, 0, &lob, nullptr) == CN_OK && cn_lob_size(lob, &size) == CN_OK &&
         size == LARGE_DIGITS + 1;
    for (uint32_t c = 0; ok && c < 3; c++) {
        static char piece[4096];
        for (uint64_t at = 0; ok && at < size; at++) {
            uint32_t n = 0;
            const uint32_t want_n = (uint32_t)(size - at < caps[c] ? size - at : caps[c]);
            ok = cn_lob_read(lob, at, piece, caps[c], &n, nullptr) == CN_OK && n == want_n &&
                 memcmp(piece, want + at, n) == 0;
        }
    }
    if (lob.v != 0) ok = cn_lob_close(lob) == CN_OK && ok;
    if (batch.v != 0) ok = cn_batch_release(batch) == CN_OK && ok;
    if (result.v != 0) ok = cn_result_close(result) == CN_OK && ok;
    if (stmt.v != 0) ok = cn_stmt_close(stmt) == CN_OK && ok;
    free(digits);
    free(want);
    return ok;
}

/* cn_bind_text as type refuses text with CN_ERR_ARGUMENT. */
static bool refused(cn_conn conn, uint32_t type, const char *text)
{
    static const char query[] = "RETURN $v AS v";
    cn_stmt stmt = {0};
    bool ok = cn_prepare(conn, CN_LANG_OPENCYPHER, query, strlen(query), 0, &stmt, nullptr) == CN_OK &&
              cn_bind_text(stmt, "v", 1, type, text, strlen(text), nullptr) == CN_ERR_ARGUMENT;
    if (!ok) printf("  accepted: %s\n", text);
    if (stmt.v != 0) ok = cn_stmt_close(stmt) == CN_OK && ok;
    return ok;
}

static const struct {
    uint32_t type;
    const char *text;
} REFUSED[] = {
    {CN_TYPE_INT64, "1.5"},
    {CN_TYPE_INT64, ""},
    {CN_TYPE_INT64, "9223372036854775808"},
    {CN_TYPE_BOOL, "yes"},
    {CN_TYPE_DATE, "2024-02"},
    {CN_TYPE_UUID, "not-a-uuid"},
    {CN_TYPE_UUID, "00010203-0405-0607-0809-0a0b0c0d0e0"},
    {CN_TYPE_UUID, "00010203-0405-0607-0809-0a0b0c0d0e0g"},
    {CN_TYPE_UUID, "00010203_0405-0607-0809-0a0b0c0d0e0f"},
    {CN_TYPE_LOCAL_TIME, "25:00:00"},
    {CN_TYPE_DURATION, "1Y"},
    {CN_TYPE_JSON, "[1,]"},
    {CN_TYPE_JSON, "{\"a\":1,\"a\":2}"},
    {CN_TYPE_JSON, "1"},
};

/* A JSON list or map nested depth deep around the integer 1. */
static void nest_json(char *out, size_t cap, uint32_t depth, bool map)
{
    size_t len = 0;
    for (uint32_t i = 0; i < depth; i++) len += (size_t)snprintf(out + len, cap - len, map ? "{\"k\":" : "[");
    len += (size_t)snprintf(out + len, cap - len, "1");
    for (uint32_t i = 0; i < depth; i++) len += (size_t)snprintf(out + len, cap - len, map ? "}" : "]");
}

/* RETURN $j then depth subscripts that reach the integer. */
static void subscript_query(char *out, size_t cap, uint32_t depth, bool map)
{
    size_t len = (size_t)snprintf(out, cap, "RETURN $j");
    for (uint32_t i = 0; i < depth; i++) len += (size_t)snprintf(out + len, cap - len, map ? ".k" : "[0]");
    snprintf(out + len, cap - len, " AS v");
}

/* The JSON bound to $j, read by query, is the int64 1. */
static bool json_reads_one(cn_conn conn, const char *json, const char *query)
{
    cn_stmt stmt = {0};
    cn_result result = {0};
    cn_batch batch = {0};
    cn_value cell = {0};
    bool ok = cn_prepare(conn, CN_LANG_OPENCYPHER, query, strlen(query), 0, &stmt, nullptr) == CN_OK &&
              cn_bind_text(stmt, "j", 1, CN_TYPE_JSON, json, strlen(json), nullptr) == CN_OK &&
              cn_execute(stmt, &result, nullptr) == CN_OK && cn_result_next(result, &batch, nullptr) == CN_OK &&
              cn_batch_value(batch, 0, 0, &cell) == CN_OK && cell.type == CN_TYPE_INT64 && cell.u.i64 == 1;
    if (!ok) printf("  json %s\n", json);
    if (batch.v != 0) ok = cn_batch_release(batch) == CN_OK && ok;
    if (result.v != 0) ok = cn_result_close(result) == CN_OK && ok;
    if (stmt.v != 0) ok = cn_stmt_close(stmt) == CN_OK && ok;
    return ok;
}

/* A scalar read from a batch binds back as a parameter and reads back with the same type and plain text. */
static bool bind_back(cn_conn conn, const cn_value *value)
{
    static const char query[] = "RETURN $v AS v";
    char want[1024];
    uint32_t n = 0;
    uint8_t done = 0;
    cn_stmt stmt = {0};
    cn_result result = {0};
    cn_batch batch = {0};
    cn_value cell = {0};
    bool ok = cn_value_text(value, CN_TEXT_PLAIN, 0, want, sizeof want, &n, &done) == CN_OK && done == 1;
    ok = ok && cn_prepare(conn, CN_LANG_OPENCYPHER, query, strlen(query), 0, &stmt, nullptr) == CN_OK &&
         cn_bind_value(stmt, "v", 1, value) == CN_OK && cn_execute(stmt, &result, nullptr) == CN_OK &&
         cn_result_next(result, &batch, nullptr) == CN_OK && cn_batch_value(batch, 0, 0, &cell) == CN_OK;
    ok = ok && cell.type == value->type && text_is(&cell, CN_TEXT_PLAIN, want, n);
    if (batch.v != 0) ok = cn_batch_release(batch) == CN_OK && ok;
    if (result.v != 0) ok = cn_result_close(result) == CN_OK && ok;
    if (stmt.v != 0) ok = cn_stmt_close(stmt) == CN_OK && ok;
    return ok;
}

/* The status of binding value to $v. */
static cn_status bind_value_status(cn_conn conn, const cn_value *value)
{
    static const char query[] = "RETURN $v AS v";
    cn_stmt stmt = {0};
    cn_status status = cn_prepare(conn, CN_LANG_OPENCYPHER, query, strlen(query), 0, &stmt, nullptr);
    if (status == CN_OK) status = cn_bind_value(stmt, "v", 1, value);
    if (stmt.v != 0) (void)cn_stmt_close(stmt);
    return status;
}

/* The int64 in the first column of the one row of text, or -1. */
static int64_t int_of(cn_conn conn, const char *text)
{
    cn_stmt stmt = {0};
    cn_result result = {0};
    cn_batch batch = {0};
    cn_value cell = {0};
    int64_t got = -1;
    bool ok = cn_prepare(conn, CN_LANG_OPENCYPHER, text, strlen(text), 0, &stmt, nullptr) == CN_OK &&
              cn_execute(stmt, &result, nullptr) == CN_OK && cn_result_next(result, &batch, nullptr) == CN_OK &&
              cn_batch_value(batch, 0, 0, &cell) == CN_OK && cell.type == CN_TYPE_INT64;
    if (ok) got = cell.u.i64;
    if (batch.v != 0) (void)cn_batch_release(batch);
    if (result.v != 0) (void)cn_result_close(result);
    if (stmt.v != 0) (void)cn_stmt_close(stmt);
    return got;
}

/* Executes stmt and reads its result to the end: the first failing status, CN_EOF counting as success. */
static cn_status run_statement(cn_stmt stmt)
{
    cn_result result = {0};
    cn_batch batch = {0};
    cn_status status = cn_execute(stmt, &result, nullptr);
    if (status != CN_OK) return status;
    while ((status = cn_result_next(result, &batch, nullptr)) == CN_OK) (void)cn_batch_release(batch);
    if (status == CN_EOF) status = CN_OK;
    (void)cn_result_close(result);
    return status;
}

/* One batch of a stream the test keeps: a schema and one array, handed to the statement and released with it. */
struct replay {
    struct ArrowSchema schema;
    struct ArrowArray array;
    bool given;
};

static int replay_schema(struct ArrowArrayStream *stream, struct ArrowSchema *out)
{
    struct replay *r = stream->private_data;
    if (r->schema.release == nullptr) return EINVAL;
    *out = r->schema;
    r->schema.release = nullptr;
    return 0;
}

static int replay_next(struct ArrowArrayStream *stream, struct ArrowArray *out)
{
    struct replay *r = stream->private_data;
    out->release = nullptr;
    if (r->given) return 0;
    *out = r->array;
    r->array.release = nullptr;
    r->given = true;
    return 0;
}

static const char *replay_error(struct ArrowArrayStream *stream)
{
    (void)stream;
    return "the producer failed";
}

static void replay_release(struct ArrowArrayStream *stream)
{
    struct replay *r = stream->private_data;
    if (r->schema.release != nullptr) r->schema.release(&r->schema);
    if (r->array.release != nullptr) r->array.release(&r->array);
    stream->release = nullptr;
}

static struct ArrowArrayStream replay_stream(struct replay *r)
{
    return (struct ArrowArrayStream){.get_schema = replay_schema,
                                     .get_next = replay_next,
                                     .get_last_error = replay_error,
                                     .release = replay_release,
                                     .private_data = r};
}

/* The schema and the first array of text's export, with name bound to param when given. */
static bool export_one(cn_conn conn, const char *text, const char *name, const cn_value *param, struct replay *out)
{
    cn_stmt stmt = {0};
    cn_result result = {0};
    struct ArrowArrayStream stream = {0};
    cn_arrow_options options = {.struct_size = sizeof options, .large_values = CN_ARROW_ERROR};
    *out = (struct replay){0};
    bool ok = cn_prepare(conn, CN_LANG_OPENCYPHER, text, strlen(text), 0, &stmt, nullptr) == CN_OK;
    if (ok && param != nullptr) ok = cn_bind_value(stmt, name, strlen(name), param) == CN_OK;
    ok = ok && cn_execute(stmt, &result, nullptr) == CN_OK;
    ok = ok && cn_result_arrow_stream(result, &options, &stream, nullptr) == CN_OK &&
         stream.get_schema(&stream, &out->schema) == 0 && stream.get_next(&stream, &out->array) == 0 &&
         out->array.release != nullptr;
    if (stream.release != nullptr) stream.release(&stream);
    if (result.v != 0) ok = cn_result_close(result) == CN_OK && ok;
    if (stmt.v != 0) ok = cn_stmt_close(stmt) == CN_OK && ok;
    return ok;
}

/* Binds the stream as $rows of the COPY text and reads the COPY to its end: its first failing status. */
static cn_status copy_status(cn_conn conn, const char *text, struct ArrowArrayStream *stream)
{
    cn_stmt stmt = {0};
    cn_status status = cn_prepare(conn, CN_LANG_OPENCYPHER, text, strlen(text), 0, &stmt, nullptr);
    if (status == CN_OK) status = cn_bind_arrow_source(stmt, "rows", 4, stream);
    if (status == CN_OK) status = run_statement(stmt);
    if (stmt.v != 0) (void)cn_stmt_close(stmt);
    return status;
}

/* A source that stops at its first read until the test lets it go, so a call runs on the connection meanwhile. */
struct gate {
    const char *text;
    uint32_t len;
    uint32_t pos;
    bool armed;
    HANDLE started;
    HANDLE go;
};

static cn_status gate_read(void *ctx, uint8_t *dst, uint32_t cap, uint32_t *n)
{
    struct gate *g = ctx;
    if (!g->armed) {
        g->armed = true;
        SetEvent(g->started);
        WaitForSingleObject(g->go, INFINITE);
    }
    uint32_t take = g->len - g->pos;
    if (take > cap) take = cap;
    memcpy(dst, g->text + g->pos, take);
    g->pos += take;
    *n = take;
    return CN_OK;
}

struct copy_job {
    cn_stmt stmt;
    cn_status status;
};

static DWORD WINAPI copy_job_run(void *arg)
{
    struct copy_job *job = arg;
    job->status = run_statement(job->stmt);
    return 0;
}

/* A stored 2 MiB string is 16 digits repeated; a wrong offset in any read is caught. */
enum : uint64_t { STORED_BYTES = 2ull << 20, NESTED_BYTES = 3ull << 20 };

/* A list holding a 3 MiB string, at a result credit of one batch. The size only has to pass one slab. */
CN_TEST(u_api_nested_lob_credit)
{
    static const char text[] = "RETURN [$s] AS l";
    char path[MAX_PATH];
    cn_db database;
    cn_conn conn;
    cn_stmt stmt;
    cn_result result;
    cn_batch batch;
    cn_value_reader reader;
    cn_value_event event = 0;
    cn_value scalar = {0};
    cn_lob lob = {0};
    uint8_t *big = malloc(NESTED_BYTES);
    CN_CHECK(big != nullptr);
    fill_cycle(big, NESTED_BYTES, "abcdefghijklmnopqrstuvw", 23);
    scratch_path(path, sizeof path, "nested_lob_credit");
    CN_CHECK(db_open_at(path, &database) == CN_OK && cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(cn_prepare(conn, CN_LANG_OPENCYPHER, text, strlen(text), 0, &stmt, nullptr) == CN_OK);
    const cn_value param = {.type = CN_TYPE_STRING, .u.bytes = {big, NESTED_BYTES}};
    CN_CHECK(cn_bind_value(stmt, "s", 1, &param) == CN_OK);
    CN_CHECK(cn_stmt_set_u64(stmt, CN_STMT_RESULT_CREDIT_BYTES, 65536) == CN_OK);
    CN_CHECK(cn_execute(stmt, &result, nullptr) == CN_OK && cn_result_next(result, &batch, nullptr) == CN_OK);
    CN_CHECK(cn_value_reader_open(batch, 0, 0, &reader, nullptr) == CN_OK);
    CN_CHECK(cn_value_reader_next(reader, &event, &scalar, nullptr) == CN_OK && event == CN_VE_LIST_BEGIN);
    CN_CHECK(cn_value_reader_next(reader, &event, &scalar, nullptr) == CN_OK && event == CN_VE_LARGE_SCALAR);
    CN_CHECK(scalar.type == CN_TYPE_STRING && (scalar.flags & CN_VALUE_LARGE) != 0);
    CN_CHECK(cn_value_reader_lob(reader, &lob) == CN_OK);
    CN_CHECK(lob_equals(lob, big, NESTED_BYTES, PIECE));
    CN_CHECK(cn_lob_close(lob) == CN_OK);
    CN_CHECK(cn_value_reader_next(reader, &event, &scalar, nullptr) == CN_OK && event == CN_VE_LIST_END);
    CN_CHECK(cn_value_reader_next(reader, &event, &scalar, nullptr) == CN_OK && event == CN_VE_END);
    CN_CHECK(cn_value_reader_close(reader) == CN_OK && cn_batch_release(batch) == CN_OK);
    CN_CHECK(cn_result_next(result, &batch, nullptr) == CN_EOF);
    CN_CHECK(cn_result_close(result) == CN_OK && cn_stmt_close(stmt) == CN_OK);
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database) && cn_close(database) == CN_OK);
    free(big);
    CN_CHECK(DeleteFileA(path));
}

/* A stored large string read through a batch that outlives its autocommit statement, and through a batch of a
 * read-write transaction after its commit. The element reads are in u_api_engine_element_view. */
CN_TEST(u_api_batch_lease)
{
    static const char store[] = "CREATE (:Big {s: reduce(acc = '0123456789abcdef', i IN range(1, 17) | acc + acc)})";
    static const char select_stored[] = "MATCH (b:Big) RETURN b.s AS s";
    char path[MAX_PATH];
    cn_db database;
    cn_conn conn;
    cn_stmt stmt;
    cn_result result;
    cn_batch batch;
    cn_lob lob = {0};
    uint8_t *want = malloc(STORED_BYTES);
    CN_CHECK(want != nullptr);
    fill_cycle(want, STORED_BYTES, "0123456789abcdef", 16);
    scratch_path(path, sizeof path, "batch_lease");
    CN_CHECK(db_open_at(path, &database) == CN_OK && cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(exec_text(conn, store) == CN_OK);

    CN_CHECK(cn_prepare(conn, CN_LANG_OPENCYPHER, select_stored, strlen(select_stored), 0, &stmt, nullptr) == CN_OK);
    CN_CHECK(cn_execute(stmt, &result, nullptr) == CN_OK && cn_result_next(result, &batch, nullptr) == CN_OK);
    CN_CHECK(cn_result_close(result) == CN_OK && cn_stmt_close(stmt) == CN_OK);
    CN_CHECK(cn_lob_open(batch, 0, 0, &lob, nullptr) == CN_OK);
    CN_CHECK(lob_equals(lob, want, STORED_BYTES, PIECE));
    CN_CHECK(cn_lob_close(lob) == CN_OK && cn_batch_release(batch) == CN_OK);

    CN_CHECK(cn_begin(conn, 0, nullptr) == CN_OK);
    CN_CHECK(cn_prepare(conn, CN_LANG_OPENCYPHER, select_stored, strlen(select_stored), 0, &stmt, nullptr) == CN_OK);
    CN_CHECK(cn_execute(stmt, &result, nullptr) == CN_OK && cn_result_next(result, &batch, nullptr) == CN_OK);
    CN_CHECK(cn_result_close(result) == CN_OK && cn_stmt_close(stmt) == CN_OK);
    CN_CHECK(cn_commit(conn, nullptr, nullptr) == CN_OK);
    CN_CHECK(cn_lob_open(batch, 0, 0, &lob, nullptr) == CN_OK);
    CN_CHECK(lob_equals(lob, want, STORED_BYTES, PIECE));
    CN_CHECK(cn_lob_close(lob) == CN_OK && cn_batch_release(batch) == CN_OK);

    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database) && cn_close(database) == CN_OK);
    free(want);
    CN_CHECK(DeleteFileA(path));
}

/* Strings that look like JSON, numbers or dates are bound as strings and come back as strings. */
CN_TEST(u_api_param_no_guess)
{
    static const char *const values[] = {"[1,2]", "{\"a\":1}", "42", "1e3", "2024-01-02"};
    static const char text[] = "RETURN $p0 AS p0, $p1 AS p1, $p2 AS p2, $p3 AS p3, $p4 AS p4";
    char path[MAX_PATH];
    cn_db database;
    cn_conn conn;
    cn_stmt stmt;
    cn_result result;
    cn_batch batch;
    scratch_path(path, sizeof path, "param_no_guess");
    CN_CHECK(db_open_at(path, &database) == CN_OK && cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(cn_prepare(conn, CN_LANG_OPENCYPHER, text, strlen(text), 0, &stmt, nullptr) == CN_OK);
    for (uint32_t i = 0; i < 5; i++) {
        char name[] = "p0";
        name[1] = (char)('0' + i);
        const cn_value param = {.type = CN_TYPE_STRING,
                                .u.bytes = {(const uint8_t *)values[i], strlen(values[i])}};
        CN_CHECK(cn_bind_value(stmt, name, 2, &param) == CN_OK);
    }
    CN_CHECK(cn_execute(stmt, &result, nullptr) == CN_OK && cn_result_next(result, &batch, nullptr) == CN_OK);
    for (uint32_t i = 0; i < 5; i++) {
        cn_value cell = {0};
        CN_CHECK(cn_batch_value(batch, i, 0, &cell) == CN_OK && cell.type == CN_TYPE_STRING);
        CN_CHECK(cell.u.bytes.len == strlen(values[i]) &&
                 memcmp(cell.u.bytes.ptr, values[i], strlen(values[i])) == 0);
    }
    CN_CHECK(cn_batch_release(batch) == CN_OK && cn_result_close(result) == CN_OK && cn_stmt_close(stmt) == CN_OK);
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database) && cn_close(database) == CN_OK);
    CN_CHECK(DeleteFileA(path));
}

/* The plain and JSON text of every scalar type, the decimals at scale ±2^62, and a 3,000-digit decimal read in pieces. */
CN_TEST(u_api_value_text)
{
    char path[MAX_PATH];
    cn_db database;
    cn_conn conn;
    scratch_path(path, sizeof path, "value_text");
    CN_CHECK(db_open_at(path, &database) == CN_OK && cn_connect(database, &conn, nullptr) == CN_OK);
    for (size_t i = 0; i < sizeof BOUND / sizeof BOUND[0]; i++)
        CN_CHECK(check_bound(conn, BOUND[i].type, BOUND[i].text, nullptr, BOUND[i].plain, BOUND[i].json));
    CN_CHECK(check_bound(conn, 0, nullptr, &BYTES_VALUE, "0aff", "\"0aff\""));
    CN_CHECK(check_bound(conn, CN_TYPE_UUID, "00010203-0405-0607-0809-0A0b0C0D0e0F", nullptr,
                         "00010203-0405-0607-0809-0a0b0c0d0e0f", "\"00010203-0405-0607-0809-0a0b0c0d0e0f\""));
    CN_CHECK(check_bound(conn, 0, nullptr, &UUID_VALUE, "00010203-0405-0607-0809-0a0b0c0d0e0f",
                         "\"00010203-0405-0607-0809-0a0b0c0d0e0f\""));
    CN_CHECK(check_bound(conn, 0, nullptr, &FAR_SMALL, "1E-4611686018427387904", "1E-4611686018427387904"));
    CN_CHECK(check_bound(conn, 0, nullptr, &FAR_BIG, "-2.5E+4611686018427387905", "-2.5E+4611686018427387905"));
    CN_CHECK(large_decimal_text(conn));
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database) && cn_close(database) == CN_OK);
    CN_CHECK(DeleteFileA(path));
}

/* Text binds as each type the API lists, JSON lists and maps nest five deep, refusals are CN_ERR_ARGUMENT, and every
 * scalar read from a query binds back as a parameter. */
CN_TEST(u_api_bind_text)
{
    enum { COLS = 17, TEXTS = 13 };
    static const cn_value *const VALUES[] = {&BYTES_VALUE, &UUID_VALUE, &FAR_SMALL, &FAR_BIG};
    static const cn_value leading_zero = {.type = CN_TYPE_DECIMAL,
                                          .u.decimal = {.digits = "012", .digits_len = 3, .scale = 0}};
    cn_value padded = {.type = CN_TYPE_DECIMAL, .u.decimal = {.digits = "12", .digits_len = 2, .scale = 0}};
    char path[MAX_PATH];
    cn_db database;
    cn_conn conn;
    cn_stmt stmt = {0};
    cn_result result;
    cn_batch batch;
    char query[1024] = "RETURN ";
    size_t len = strlen(query);
    padded.u.decimal.pad[0] = 1;
    scratch_path(path, sizeof path, "bind_text");
    CN_CHECK(db_open_at(path, &database) == CN_OK && cn_connect(database, &conn, nullptr) == CN_OK);
    for (size_t i = 0; i < sizeof REFUSED / sizeof REFUSED[0]; i++)
        CN_CHECK(refused(conn, REFUSED[i].type, REFUSED[i].text));
    for (uint32_t depth = 1; depth <= 5; depth++) {
        char json[64];
        char text[128];
        nest_json(json, sizeof json, depth, false);
        subscript_query(text, sizeof text, depth, false);
        CN_CHECK(json_reads_one(conn, json, text));
        nest_json(json, sizeof json, depth, true);
        subscript_query(text, sizeof text, depth, true);
        CN_CHECK(json_reads_one(conn, json, text));
    }

    for (uint32_t i = 0; i < COLS; i++)
        len += (size_t)snprintf(query + len, sizeof query - len, "%s$c%u AS c%u", i == 0 ? "" : ", ", i, i);
    CN_CHECK(cn_prepare(conn, CN_LANG_OPENCYPHER, query, len, 0, &stmt, nullptr) == CN_OK);
    for (uint32_t i = 0; i < TEXTS; i++) {
        char name[8];
        snprintf(name, sizeof name, "c%u", i);
        CN_CHECK(cn_bind_text(stmt, name, strlen(name), BOUND[i].type, BOUND[i].text, strlen(BOUND[i].text), nullptr) ==
                 CN_OK);
    }
    for (uint32_t i = TEXTS; i < COLS; i++) {
        char name[8];
        snprintf(name, sizeof name, "c%u", i);
        CN_CHECK(cn_bind_value(stmt, name, strlen(name), VALUES[i - TEXTS]) == CN_OK);
    }
    CN_CHECK(cn_execute(stmt, &result, nullptr) == CN_OK && cn_result_next(result, &batch, nullptr) == CN_OK);
    for (uint32_t i = 0; i < COLS; i++) {
        cn_value cell = {0};
        CN_CHECK(cn_batch_value(batch, i, 0, &cell) == CN_OK && bind_back(conn, &cell));
    }
    CN_CHECK(cn_batch_release(batch) == CN_OK && cn_result_close(result) == CN_OK && cn_stmt_close(stmt) == CN_OK);
    CN_CHECK(bind_value_status(conn, &leading_zero) == CN_ERR_ARGUMENT);
    CN_CHECK(bind_value_status(conn, &padded) == CN_ERR_ARGUMENT);
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database) && cn_close(database) == CN_OK);
    CN_CHECK(DeleteFileA(path));
}

/* Sixteen batches held at once, each with a value reader on a large string and the lob that reader opens, fit the
 * credit of sixteen batches. */
CN_TEST(u_api_credit_cap)
{
    static const char text[] = "UNWIND range(1, 40000) AS x RETURN x AS x, $s AS s";
    enum { HELD = 16, LARGE = 2000 };
    uint8_t big[LARGE];
    memset(big, 'q', sizeof big);
    const cn_value param = {.type = CN_TYPE_STRING, .u.bytes = {big, LARGE}};
    char path[MAX_PATH];
    cn_db database;
    cn_conn conn;
    cn_stmt stmt;
    cn_result result;
    cn_batch batches[HELD] = {0};
    cn_value_reader readers[HELD] = {0};
    cn_lob lobs[HELD] = {0};
    scratch_path(path, sizeof path, "credit_cap");
    CN_CHECK(db_open_at(path, &database) == CN_OK && cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(cn_prepare(conn, CN_LANG_OPENCYPHER, text, strlen(text), 0, &stmt, nullptr) == CN_OK);
    CN_CHECK(cn_bind_value(stmt, "s", 1, &param) == CN_OK);
    CN_CHECK(cn_stmt_set_u64(stmt, CN_STMT_RESULT_CREDIT_BYTES, CN_CREDIT_BATCHES_MAX * 65536ull) == CN_OK);
    CN_CHECK(cn_execute(stmt, &result, nullptr) == CN_OK);
    for (uint32_t i = 0; i < HELD; i++) {
        cn_value_event event = 0;
        cn_value scalar = {0};
        CN_CHECK(cn_result_next(result, &batches[i], nullptr) == CN_OK);
        CN_CHECK(cn_value_reader_open(batches[i], 1, 0, &readers[i], nullptr) == CN_OK);
        CN_CHECK(cn_value_reader_next(readers[i], &event, &scalar, nullptr) == CN_OK && event == CN_VE_LARGE_SCALAR);
        CN_CHECK(cn_value_reader_lob(readers[i], &lobs[i]) == CN_OK);
    }
    for (uint32_t i = 0; i < HELD; i++)
        CN_CHECK(cn_lob_close(lobs[i]) == CN_OK && cn_value_reader_close(readers[i]) == CN_OK &&
                 cn_batch_release(batches[i]) == CN_OK);
    CN_CHECK(cn_result_close(result) == CN_OK && cn_stmt_close(stmt) == CN_OK);
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database) && cn_close(database) == CN_OK);
    CN_CHECK(DeleteFileA(path));
}

/* COPY from an Arrow column holding an RDF blank node or literal fails with CN_ERR_TYPE_UNREPRESENTABLE, loads nothing
 * and takes the stream. */
CN_TEST(u_api_engine_copy_term_refused)
{
    static const char query[] = "RETURN 1 AS id, $t AS t";
    static const char copy[] = "COPY P FROM $rows {format: 'arrow_c', key: 'id'}";
    static const cn_value blank = {.type = CN_TYPE_RDF_TERM,
                                   .u.term = {.lexical = (const uint8_t *)"b1", .lexical_len = 2, .kind = CN_RDF_BLANK}};
    static const cn_value literal = {.type = CN_TYPE_RDF_TERM,
                                     .u.term = {.lexical = (const uint8_t *)"x",
                                                .lexical_len = 1,
                                                .datatype = (const uint8_t *)"http://t/y",
                                                .datatype_len = 10,
                                                .kind = CN_RDF_LITERAL}};
    const cn_value *terms[] = {&blank, &literal};
    char path[MAX_PATH];
    cn_db database;
    cn_conn conn;
    struct replay replay;
    scratch_path(path, sizeof path, "copy_term_refused");
    CN_CHECK(db_open_at(path, &database) == CN_OK && cn_connect(database, &conn, nullptr) == CN_OK);
    for (size_t i = 0; i < sizeof terms / sizeof terms[0]; i++) {
        CN_CHECK(export_one(conn, query, "t", terms[i], &replay));
        struct ArrowArrayStream stream = replay_stream(&replay);
        CN_CHECK(copy_status(conn, copy, &stream) == CN_ERR_TYPE_UNREPRESENTABLE);
        CN_CHECK(stream.release == nullptr);
    }
    CN_CHECK(int_of(conn, "MATCH (n) RETURN count(n)") == 0);
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database) && cn_close(database) == CN_OK);
    CN_CHECK(DeleteFileA(path));
}

/* A read of a batch of a read-write transaction, while a COPY runs on its connection, is CN_ERR_BUSY_CONNECTION. */
CN_TEST(u_api_engine_element_busy)
{
    static const char copy[] = "COPY Q FROM $people {key: 'id', header: true}";
    static const char select_nodes[] = "MATCH (n:E) RETURN n";
    static const char csv[] = "id\n1\n";
    char path[MAX_PATH];
    cn_db database;
    cn_conn conn;
    cn_stmt stmt = {0};
    cn_stmt copy_stmt = {0};
    cn_result result = {0};
    cn_batch batch = {0};
    cn_value node = {0};
    cn_value_reader reader = {0};
    struct gate gate = {.text = csv,
                        .len = sizeof csv - 1,
                        .started = CreateEventA(nullptr, FALSE, FALSE, nullptr),
                        .go = CreateEventA(nullptr, FALSE, FALSE, nullptr)};
    cn_source source = {.struct_size = sizeof source, .read = gate_read, .ctx = &gate};
    CN_CHECK(gate.started != nullptr && gate.go != nullptr);
    scratch_path(path, sizeof path, "element_busy");
    CN_CHECK(db_open_at(path, &database) == CN_OK && cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(exec_text(conn, "CREATE (:E {k: 1})") == CN_OK);
    CN_CHECK(cn_prepare(conn, CN_LANG_OPENCYPHER, copy, sizeof copy - 1, 0, &copy_stmt, nullptr) == CN_OK);
    CN_CHECK(cn_bind_source(copy_stmt, "people", 6, &source) == CN_OK);

    CN_CHECK(cn_begin(conn, 0, nullptr) == CN_OK);
    CN_CHECK(cn_prepare(conn, CN_LANG_OPENCYPHER, select_nodes, sizeof select_nodes - 1, 0, &stmt, nullptr) == CN_OK);
    CN_CHECK(cn_execute(stmt, &result, nullptr) == CN_OK && cn_result_next(result, &batch, nullptr) == CN_OK);
    CN_CHECK(cn_batch_value(batch, 0, 0, &node) == CN_OK && node.type == CN_TYPE_NODE);
    CN_CHECK(cn_result_close(result) == CN_OK && cn_stmt_close(stmt) == CN_OK);

    struct copy_job job = {.stmt = copy_stmt, .status = CN_OK};
    HANDLE thread = CreateThread(nullptr, 0, copy_job_run, &job, 0, nullptr);
    CN_CHECK(thread != nullptr);
    const bool started = WaitForSingleObject(gate.started, 30000) == WAIT_OBJECT_0;
    const bool busy = started && cn_element_open(batch, &node, CN_PART_LABELS, nullptr, 0, &reader, nullptr) ==
                                     CN_ERR_BUSY_CONNECTION;
    SetEvent(gate.go);
    const bool joined = WaitForSingleObject(thread, 30000) == WAIT_OBJECT_0;
    CloseHandle(thread);
    CN_CHECK(started && busy && joined && job.status == CN_OK);

    CN_CHECK(cn_element_open(batch, &node, CN_PART_LABELS, nullptr, 0, &reader, nullptr) == CN_OK);
    CN_CHECK(cn_value_reader_close(reader) == CN_OK && cn_batch_release(batch) == CN_OK);
    CN_CHECK(cn_commit(conn, nullptr, nullptr) == CN_OK);
    CN_CHECK(cn_stmt_close(copy_stmt) == CN_OK);
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database) && cn_close(database) == CN_OK);
    CloseHandle(gate.started);
    CloseHandle(gate.go);
    CN_CHECK(DeleteFileA(path));
}

/* An Arrow source bound once is read by one execution; a second execution without a new bind is CN_ERR_ARGUMENT. */
CN_TEST(u_api_engine_arrow_source_rebind)
{
    static const char query[] = "UNWIND range(1, 3) AS id RETURN id";
    static const char copy[] = "COPY A FROM $rows {format: 'arrow_c', key: 'id'}";
    char path[MAX_PATH];
    cn_db database;
    cn_conn conn;
    cn_stmt stmt;
    struct replay replay;
    scratch_path(path, sizeof path, "arrow_source_rebind");
    CN_CHECK(db_open_at(path, &database) == CN_OK && cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(export_one(conn, query, "", nullptr, &replay));
    struct ArrowArrayStream stream = replay_stream(&replay);
    CN_CHECK(cn_prepare(conn, CN_LANG_OPENCYPHER, copy, sizeof copy - 1, 0, &stmt, nullptr) == CN_OK);
    CN_CHECK(cn_bind_arrow_source(stmt, "rows", 4, &stream) == CN_OK && stream.release == nullptr);
    CN_CHECK(run_statement(stmt) == CN_OK);
    CN_CHECK(run_statement(stmt) == CN_ERR_ARGUMENT);
    CN_CHECK(cn_stmt_close(stmt) == CN_OK);
    CN_CHECK(int_of(conn, "MATCH (a:A) RETURN count(a)") == 3);
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database) && cn_close(database) == CN_OK);
    CN_CHECK(DeleteFileA(path));
}

/* A decimal text column whose cell passes an inline value is read whole by COPY. */
CN_TEST(u_api_engine_arrow_copy_long_decimal)
{
    enum { DIGITS = 3000 };
    static const char query[] = "RETURN 1 AS id, $d AS d";
    static const char copy[] = "COPY P FROM $rows {format: 'arrow_c', key: 'id'}";
    static char text[DIGITS + 2];
    static char digits[DIGITS];
    const cn_value small = {.type = CN_TYPE_DECIMAL, .u.decimal = {.digits = "5", .digits_len = 1}};
    char path[MAX_PATH];
    cn_db database;
    cn_conn conn;
    struct replay replay;
    for (uint32_t i = 0; i < DIGITS; i++) digits[i] = (char)('1' + i % 9);
    text[0] = '-';
    memcpy(text + 1, digits, DIGITS - 2);
    text[DIGITS - 1] = '.';
    memcpy(text + DIGITS, digits + DIGITS - 2, 2);
    const cn_value want = {.type = CN_TYPE_DECIMAL,
                           .u.decimal = {.digits = digits, .digits_len = DIGITS, .scale = 2, .negative = 1}};
    scratch_path(path, sizeof path, "arrow_copy_long_decimal");
    CN_CHECK(db_open_at(path, &database) == CN_OK && cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(export_one(conn, query, "d", &small, &replay));
    // The exported text of 5 is replaced by the long one, its offsets as wide as the column's format says.
    struct ArrowArray *column = replay.array.children[1];
    const bool wide = strcmp(replay.schema.children[1]->format, "U") == 0;
    CN_CHECK(wide || strcmp(replay.schema.children[1]->format, "u") == 0);
    static int64_t offsets64[2];
    static int32_t offsets32[2];
    offsets64[1] = offsets32[1] = (int32_t)sizeof text;
    column->buffers[1] = wide ? (const void *)offsets64 : (const void *)offsets32;
    column->buffers[2] = text;
    column->offset = 0;
    struct ArrowArrayStream stream = replay_stream(&replay);
    CN_CHECK(copy_status(conn, copy, &stream) == CN_OK && stream.release == nullptr);
    cn_stmt stmt;
    cn_result result;
    cn_batch batch;
    cn_value cell = {0};
    static const char check[] = "MATCH (p:P) RETURN p.d = $w";
    CN_CHECK(cn_prepare(conn, CN_LANG_OPENCYPHER, check, strlen(check), 0, &stmt, nullptr) == CN_OK);
    CN_CHECK(cn_bind_value(stmt, "w", 1, &want) == CN_OK);
    CN_CHECK(cn_execute(stmt, &result, nullptr) == CN_OK && cn_result_next(result, &batch, nullptr) == CN_OK);
    CN_CHECK(cn_batch_value(batch, 0, 0, &cell) == CN_OK && cell.type == CN_TYPE_BOOL && cell.u.boolean);
    CN_CHECK(cn_batch_release(batch) == CN_OK && cn_result_close(result) == CN_OK && cn_stmt_close(stmt) == CN_OK);
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database) && cn_close(database) == CN_OK);
    CN_CHECK(DeleteFileA(path));
}
