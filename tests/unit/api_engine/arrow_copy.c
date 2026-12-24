/* COPY from a stream bound with cn_bind_arrow_source on the real engine. The export's arrays of every type, read back
 * after the COPY, equal what was exported. Also a producer that fails, a type for which the engine has no form, and an
 * array that breaks its schema. */
#include "engine_test.h"

#include "cn_arrow_abi.h"
#include "constellation_arrow.h"

#include <errno.h>

enum { REPLAY_MAX = 4 };

/* The names of the parameters that a query of these tests binds, in order. */
static const char *const names[] = {"d", "far", "wide"};

/* A stream that hands out one schema and up to REPLAY_MAX arrays that it owns, then the end, or the error at
 * fail_at. */
struct replay {
    struct ArrowSchema schema;
    struct ArrowArray arrays[REPLAY_MAX];
    uint32_t n, next, fail_at;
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
    if (r->next == r->fail_at) return EIO;
    if (r->next == r->n) {
        out->release = nullptr;
        return 0;
    }
    *out = r->arrays[r->next];
    r->arrays[r->next++].release = nullptr;
    return 0;
}

static const char *replay_error(struct ArrowArrayStream *)
{
    return "the producer lost its file";
}

static void replay_release(struct ArrowArrayStream *stream)
{
    struct replay *r = stream->private_data;
    if (r->schema.release != nullptr) r->schema.release(&r->schema);
    for (uint32_t i = 0; i < r->n; i++)
        if (r->arrays[i].release != nullptr) r->arrays[i].release(&r->arrays[i]);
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

/* The query's schema and arrays, taken from its export. The statement and result are closed afterwards. */
static bool exported(cn_conn conn, const char *text, const cn_value *params, uint32_t n_params, struct replay *out)
{
    cn_stmt stmt;
    cn_result result;
    struct ArrowArrayStream stream = {0};
    cn_arrow_options options = {.struct_size = sizeof options, .large_values = CN_ARROW_ERROR};
    *out = (struct replay){.fail_at = UINT32_MAX};
    if (cn_prepare(conn, CN_LANG_OPENCYPHER, text, strlen(text), 0, &stmt, nullptr) != CN_OK) return false;
    bool ok = true;
    for (uint32_t i = 0; i < n_params; i++)
        ok = ok && cn_bind_value(stmt, names[i], strlen(names[i]), &params[i]) == CN_OK;
    ok = ok && cn_execute(stmt, &result, nullptr) == CN_OK;
    if (!ok) return cn_stmt_close(stmt) == CN_OK && false;
    ok = cn_result_arrow_stream(result, &options, &stream, nullptr) == CN_OK &&
         stream.get_schema(&stream, &out->schema) == 0;
    while (ok && out->n < REPLAY_MAX) {
        struct ArrowArray array;
        ok = stream.get_next(&stream, &array) == 0;
        if (!ok || array.release == nullptr) break;
        out->arrays[out->n++] = array;
    }
    if (stream.release != nullptr) stream.release(&stream);
    return cn_result_close(result) == CN_OK && cn_stmt_close(stmt) == CN_OK && ok;
}

/* COPY P FROM $rows {format: 'arrow_c', key: 'id'} of the stream: its status and message. cells gets the number of rows
 * read and of nodes loaded. */
static cn_status copy_arrow(cn_conn conn, struct ArrowArrayStream *stream, int64_t cells[2], cn_error *error)
{
    static const char text[] = "COPY P FROM $rows {format: 'arrow_c', key: 'id'}";
    cn_stmt stmt;
    cn_result result;
    cn_batch batch;
    cn_status status = cn_prepare(conn, CN_LANG_OPENCYPHER, text, strlen(text), 0, &stmt, error);
    if (status != CN_OK) return status;
    status = cn_bind_arrow_source(stmt, "rows", 4, stream);
    if (status == CN_OK) status = cn_execute(stmt, &result, error);
    if (status == CN_OK) {
        status = cn_result_next(result, &batch, error);
        for (uint32_t i = 0; status == CN_OK && i < 2; i++) {
            cn_value value;
            status = cn_batch_value(batch, i, 0, &value);
            if (status == CN_OK) cells[i] = value.u.i64;
        }
        if (status == CN_OK) cn_batch_release(batch);
        (void)cn_result_close(result);
    }
    (void)cn_stmt_close(stmt);
    return status;
}

/* The one row of a query whose columns are booleans. True when each is true, otherwise the first false one is
 * printed. */
static bool all_true(cn_conn conn, const char *text, const cn_value *params, uint32_t n_params)
{
    cn_stmt stmt;
    cn_result result;
    cn_batch batch;
    cn_error error;
    if (cn_prepare(conn, CN_LANG_OPENCYPHER, text, strlen(text), 0, &stmt, &error) != CN_OK) {
        printf("  check: %s\n", cn_error_message(&error));
        return false;
    }
    bool ok = true;
    for (uint32_t i = 0; i < n_params; i++)
        ok = ok && cn_bind_value(stmt, names[i], strlen(names[i]), &params[i]) == CN_OK;
    if (ok && (cn_execute(stmt, &result, &error) != CN_OK || cn_result_next(result, &batch, &error) != CN_OK)) {
        printf("  check: %s\n", cn_error_message(&error));
        return cn_stmt_close(stmt) == CN_OK && false;
    }
    uint32_t cols = 0;
    ok = ok && cn_result_column_count(result, &cols) == CN_OK;
    for (uint32_t i = 0; ok && i < cols; i++) {
        cn_value value;
        ok = cn_batch_value(batch, i, 0, &value) == CN_OK && value.type == CN_TYPE_BOOL && value.u.boolean;
        if (!ok) printf("  check: column %u is not true\n", i);
    }
    cn_batch_release(batch);
    return cn_result_close(result) == CN_OK && cn_stmt_close(stmt) == CN_OK && ok;
}

CN_TEST(u_api_engine_arrow_copy_types)
{
    static const char text[] =
        "RETURN 1 AS id, 2.5 AS f, true AS b, 'été' AS s, date('2024-02-29') AS d, localtime('12:00:01') AS lt, "
        "localdatetime('2024-01-02T03:04:05') AS ldt, duration({months: 14, days: -3, seconds: 7, nanoseconds: 500}) "
        "AS du, [1, 2, 3] AS l, {b: 1, a: 'x'} AS m, null AS n, [1, 'two', null] AS mixed, $d AS dec, $far AS far, "
        "$wide AS wide, time('12:00:01+02:00') AS t, datetime('2024-01-02T03:04:05+01:00') AS dt";
    static const char check[] =
        "MATCH (p:P) RETURN p.f = 2.5, p.b, p.s = 'été', p.d = date('2024-02-29'), p.lt = localtime('12:00:01'), "
        "p.ldt = localdatetime('2024-01-02T03:04:05'), "
        "p.du = duration({months: 14, days: -3, seconds: 7, nanoseconds: 500}), p.l = [1, 2, 3], "
        "p.m = {a: 'x', b: 1}, p.n IS NULL, size(p.mixed) = 3, p.mixed[0] = 1, p.mixed[1] = 'two', p.mixed[2] IS NULL, "
        "p.dec = $d, p.far = $far, p.wide = $wide, "
        "p.t = time('12:00:01+02:00'), p.dt = datetime('2024-01-02T03:04:05+01:00')";
    const cn_value params[] = {
        {.type = CN_TYPE_DECIMAL, .u.decimal = {.digits = "12345", .digits_len = 5, .scale = 2, .negative = 1}},
        {.type = CN_TYPE_DATE, .u.temporal.days = 10000000000ll},
        {.type = CN_TYPE_LOCAL_DATETIME, .u.temporal = {.days = 1000000, .nanos = 1500000000ll}},
    };
    char path[CN_TEST_PATH];
    cn_db database;
    cn_conn conn;
    cn_error error;
    struct replay replay;
    int64_t cells[2] = {0};
    scratch_path(path, sizeof path, "arrow_copy_types");
    CN_CHECK(db_open_at(path, &database) == CN_OK && cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(exported(conn, text, params, 3, &replay) && replay.n == 1);
    struct ArrowArrayStream stream = replay_stream(&replay);
    const cn_status status = copy_arrow(conn, &stream, cells, &error);
    if (status != CN_OK) printf("  copy: %d %s\n", status, cn_error_message(&error));
    CN_CHECK(status == CN_OK && cells[0] == 1 && cells[1] == 1 && stream.release == nullptr);
    CN_CHECK(all_true(conn, check, params, 3));
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database) && cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(path));
}

static void array_forget(struct ArrowArray *array)
{
    array->release = nullptr;
}

static void schema_forget(struct ArrowSchema *schema)
{
    schema->release = nullptr;
}

/* Empty texts without a data buffer, next to a time, whose struct is read after them; the smallest timestamp; then a
 * map of 100,000 entries, whose order outgrows the first grant. */
CN_TEST(u_api_engine_arrow_copy_buffers)
{
    enum : uint32_t { ENTRIES = 100000, KEY = 7 };
    char path[CN_TEST_PATH];
    cn_db database;
    cn_conn conn;
    cn_error error;
    struct replay replay;
    int64_t cells[2] = {0};
    scratch_path(path, sizeof path, "arrow_copy_buffers");
    CN_CHECK(db_open_at(path, &database) == CN_OK && cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(exported(conn, "RETURN 1 AS id, '' AS s, time('12:00:01+02:00') AS t", nullptr, 0, &replay) &&
             replay.n == 1);
    replay.arrays[0].children[1]->buffers[2] = nullptr;
    struct ArrowArrayStream stream = replay_stream(&replay);
    CN_CHECK(copy_arrow(conn, &stream, cells, &error) == CN_OK && cells[1] == 1);
    CN_CHECK(all_true(conn, "MATCH (p:P {id: 1}) RETURN p.s = '', p.t = time('12:00:01+02:00')", nullptr, 0));

    CN_CHECK(exported(conn, "RETURN 3 AS id, localdatetime('2024-01-02T03:04:05') AS at", nullptr, 0, &replay) &&
             replay.n == 1);
    const struct ArrowArray *at = replay.arrays[0].children[1];
    ((int64_t *)(uintptr_t)at->buffers[1])[at->offset] = INT64_MIN;
    stream = replay_stream(&replay);
    CN_CHECK(copy_arrow(conn, &stream, cells, &error) == CN_OK && cells[1] == 1);
    CN_CHECK(
        all_true(conn, "MATCH (p:P {id: 3}) RETURN p.at = localdatetime('1677-09-21T00:12:43.145224192')", nullptr, 0));

    static char keys[ENTRIES * KEY + 1];
    static int32_t offsets[ENTRIES + 1];
    static int64_t values[ENTRIES];
    for (uint32_t i = 0; i < ENTRIES; i++) {
        // The keys come in falling order.
        snprintf(keys + (size_t)i * KEY, KEY + 1, "k%06u", ENTRIES - 1 - i);
        offsets[i + 1] = (int32_t)((i + 1) * KEY);
        values[i] = ENTRIES - 1 - i;
    }
    static const int64_t id = 2;
    static const int32_t whole[] = {0, ENTRIES};
    const void *id_buffers[] = {nullptr, &id}, *map_buffers[] = {nullptr, whole}, *none[] = {nullptr};
    const void *key_buffers[] = {nullptr, offsets, keys}, *value_buffers[] = {nullptr, values};
    struct ArrowSchema key_schema = {.format = "u", .name = "key", .release = schema_forget};
    struct ArrowSchema value_schema = {.format = "l", .name = "value", .release = schema_forget};
    struct ArrowSchema *entry_schemas[] = {&key_schema, &value_schema};
    struct ArrowSchema entries_schema = {
        .format = "+s", .name = "entries", .n_children = 2, .children = entry_schemas, .release = schema_forget};
    struct ArrowSchema *map_schemas[] = {&entries_schema};
    struct ArrowSchema id_schema = {.format = "l", .name = "id", .release = schema_forget};
    struct ArrowSchema map_schema = {
        .format = "+m", .name = "m", .n_children = 1, .children = map_schemas, .release = schema_forget};
    struct ArrowSchema *columns[] = {&id_schema, &map_schema};
    struct ArrowArray key_array = {.length = ENTRIES, .n_buffers = 3, .buffers = key_buffers, .release = array_forget};
    struct ArrowArray value_array = {
        .length = ENTRIES, .n_buffers = 2, .buffers = value_buffers, .release = array_forget};
    struct ArrowArray *entry_arrays[] = {&key_array, &value_array};
    struct ArrowArray entries = {.length = ENTRIES,
                                 .n_buffers = 1,
                                 .n_children = 2,
                                 .buffers = none,
                                 .children = entry_arrays,
                                 .release = array_forget};
    struct ArrowArray *map_arrays[] = {&entries};
    struct ArrowArray id_array = {.length = 1, .n_buffers = 2, .buffers = id_buffers, .release = array_forget};
    struct ArrowArray map_array = {.length = 1,
                                   .n_buffers = 2,
                                   .n_children = 1,
                                   .buffers = map_buffers,
                                   .children = map_arrays,
                                   .release = array_forget};
    struct ArrowArray *column_arrays[] = {&id_array, &map_array};
    replay = (struct replay){.n = 1, .fail_at = UINT32_MAX};
    replay.schema = (struct ArrowSchema){
        .format = "+s", .name = "", .n_children = 2, .children = columns, .release = schema_forget};
    replay.arrays[0] = (struct ArrowArray){.length = 1,
                                           .n_buffers = 1,
                                           .n_children = 2,
                                           .buffers = none,
                                           .children = column_arrays,
                                           .release = array_forget};
    stream = replay_stream(&replay);
    const cn_status status = copy_arrow(conn, &stream, cells, &error);
    if (status != CN_OK) printf("  copy: %d %s\n", status, cn_error_message(&error));
    CN_CHECK(status == CN_OK && cells[1] == 1);
    CN_CHECK(all_true(conn, "MATCH (p:P {id: 2}) RETURN size(keys(p.m)) = 100000, p.m.k000000 = 0, p.m.k099999 = 99999",
                      nullptr, 0));
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database) && cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(path));
}

/* fixed_size_binary(16) with Arrow's own extension name arrow.uuid, and not the engine's, loads as a uuid. */
CN_TEST(u_api_engine_arrow_copy_uuid)
{
    static const char key[] = "ARROW:extension:name", name[] = "arrow.uuid";
    char metadata[4 + 4 + sizeof key - 1 + 4 + sizeof name - 1];
    const int32_t parts[] = {1, (int32_t)sizeof key - 1, (int32_t)sizeof name - 1};
    memcpy(metadata, &parts[0], 4);
    memcpy(metadata + 4, &parts[1], 4);
    memcpy(metadata + 8, key, sizeof key - 1);
    memcpy(metadata + 8 + sizeof key - 1, &parts[2], 4);
    memcpy(metadata + 12 + sizeof key - 1, name, sizeof name - 1);
    const cn_value params[] = {
        {.type = CN_TYPE_UUID, .u.uuid = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16}}};
    char path[CN_TEST_PATH];
    cn_db database;
    cn_conn conn;
    cn_error error;
    struct replay replay;
    int64_t cells[2] = {0};
    scratch_path(path, sizeof path, "arrow_copy_uuid");
    CN_CHECK(db_open_at(path, &database) == CN_OK && cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(exported(conn, "RETURN 1 AS id, $d AS u", params, 1, &replay) && replay.n == 1);
    CN_CHECK(strcmp(replay.schema.children[1]->format, "w:16") == 0);
    replay.schema.children[1]->metadata = metadata;
    struct ArrowArrayStream stream = replay_stream(&replay);
    const cn_status status = copy_arrow(conn, &stream, cells, &error);
    if (status != CN_OK) printf("  copy: %d %s\n", status, cn_error_message(&error));
    CN_CHECK(status == CN_OK && cells[1] == 1);
    cn_stmt stmt;
    cn_result result;
    cn_batch batch;
    cn_value value = {0};
    static const char check[] = "MATCH (p:P) RETURN p.u";
    CN_CHECK(cn_prepare(conn, CN_LANG_OPENCYPHER, check, strlen(check), 0, &stmt, nullptr) == CN_OK);
    CN_CHECK(cn_execute(stmt, &result, nullptr) == CN_OK && cn_result_next(result, &batch, nullptr) == CN_OK);
    CN_CHECK(cn_batch_value(batch, 0, 0, &value) == CN_OK && value.type == CN_TYPE_UUID &&
             memcmp(value.u.uuid, params[0].u.uuid, 16) == 0);
    CN_CHECK(cn_batch_release(batch) == CN_OK && cn_result_close(result) == CN_OK && cn_stmt_close(stmt) == CN_OK);
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database) && cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(path));
}

/* A producer whose schema or next batch fails, a column of an Arrow type for which the engine has no form, and an array
 * shorter than its rows. Each one fails the COPY with its message, loads nothing and releases the stream. */
CN_TEST(u_api_engine_arrow_copy_failures)
{
    static const char text[] = "UNWIND range(1, 3) AS id RETURN id, toString(id) AS s";
    static const char count[] = "MATCH (p:P) RETURN count(p) = 0";
    char path[CN_TEST_PATH];
    cn_db database;
    cn_conn conn;
    cn_error error;
    struct replay replay;
    int64_t cells[2] = {0};
    scratch_path(path, sizeof path, "arrow_copy_failures");
    CN_CHECK(db_open_at(path, &database) == CN_OK && cn_connect(database, &conn, nullptr) == CN_OK);

    replay = (struct replay){0};
    struct ArrowArrayStream stream = replay_stream(&replay);
    CN_CHECK(copy_arrow(conn, &stream, cells, &error) == CN_ERR_IO && stream.release == nullptr);
    CN_CHECK(strstr(cn_error_message(&error), "the producer lost its file") != nullptr);
    CN_CHECK(all_true(conn, count, nullptr, 0));

    struct replay second;
    CN_CHECK(exported(conn, text, nullptr, 0, &replay) && replay.n == 1);
    CN_CHECK(exported(conn, "RETURN 4 AS id, '4' AS s", nullptr, 0, &second) && second.n == 1);
    second.schema.release(&second.schema);
    replay.arrays[replay.n++] = second.arrays[0];
    replay.fail_at = 2;
    stream = replay_stream(&replay);
    CN_CHECK(copy_arrow(conn, &stream, cells, &error) == CN_ERR_IO && stream.release == nullptr);
    CN_CHECK(replay.next == 2);
    CN_CHECK(strstr(cn_error_message(&error), "the producer lost its file") != nullptr);
    CN_CHECK(all_true(conn, count, nullptr, 0));

    CN_CHECK(exported(conn, text, nullptr, 0, &replay) && replay.n == 1);
    replay.schema.children[1]->format = "+r"; /* run-end encoded without its two children */
    stream = replay_stream(&replay);
    CN_CHECK(copy_arrow(conn, &stream, cells, &error) == CN_ERR_ARROW_SCHEMA && stream.release == nullptr);
    CN_CHECK(strstr(cn_error_message(&error), "column 2") != nullptr);
    CN_CHECK(all_true(conn, count, nullptr, 0));

    CN_CHECK(exported(conn, text, nullptr, 0, &replay) && replay.n == 1);
    replay.arrays[0].children[1]->length = 2;
    stream = replay_stream(&replay);
    CN_CHECK(copy_arrow(conn, &stream, cells, &error) == CN_ERR_IMPORT_CORRUPT && stream.release == nullptr);
    CN_CHECK(strstr(cn_error_message(&error), "column 2 is shorter than its rows") != nullptr);
    CN_CHECK(all_true(conn, count, nullptr, 0));

    for (int64_t nulls = -1; nulls <= 1; nulls += 2) {
        CN_CHECK(exported(conn, "RETURN 1 AS id, {a:1} AS m", nullptr, 0, &replay) && replay.n == 1);
        CN_CHECK(strcmp(replay.schema.children[1]->format, "+m") == 0);
        struct ArrowArray *entries = replay.arrays[0].children[1]->children[0];
        const uint8_t validity = 0;
        entries->buffers[0] = &validity;
        entries->null_count = nulls;
        stream = replay_stream(&replay);
        CN_CHECK(copy_arrow(conn, &stream, cells, &error) == CN_ERR_IMPORT_CORRUPT && stream.release == nullptr);
        CN_CHECK(strstr(cn_error_message(&error), "a map with a null entry") != nullptr);
        CN_CHECK(all_true(conn, count, nullptr, 0));
    }

    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database) && cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(path));
}

/* The query head, then the integer 1 inside n lists, then tail. */
static const char *nested(const char *head, uint32_t n, const char *tail)
{
    static char text[640];
    char open[301], close[301];
    memset(open, '[', n);
    memset(close, ']', n);
    snprintf(text, sizeof text, "%s%.*s1%.*s%s", head, (int)n, open, (int)n, close, tail);
    return text;
}

CN_TEST(u_api_engine_arrow_copy_depth)
{
    enum : uint32_t { LISTS_MAX = 255 };
    char path[CN_TEST_PATH];
    cn_db database;
    cn_conn conn;
    cn_error error;
    struct replay replay;
    int64_t cells[2] = {0};
    scratch_path(path, sizeof path, "arrow_copy_depth");
    CN_CHECK(db_open_at(path, &database) == CN_OK && cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(exported(conn, nested("RETURN 1 AS id, ", LISTS_MAX, " AS v"), nullptr, 0, &replay) && replay.n == 1);
    struct ArrowArrayStream stream = replay_stream(&replay);
    CN_CHECK(copy_arrow(conn, &stream, cells, &error) == CN_OK && cells[1] == 1);
    CN_CHECK(all_true(conn, nested("MATCH (p:P) RETURN p.v = ", LISTS_MAX, ""), nullptr, 0));
    CN_CHECK(!exported(conn, nested("RETURN 1 AS id, ", LISTS_MAX + 1, " AS v"), nullptr, 0, &replay));
    replay_release(&(struct ArrowArrayStream){.private_data = &replay});

    // A schema that is its own child has no end.
    struct ArrowSchema list = {.format = "+l", .name = "v", .n_children = 1}, *self = &list;
    list.children = &self;
    CN_CHECK(exported(conn, "RETURN 2 AS id, [1] AS v", nullptr, 0, &replay) && replay.n == 1);
    replay.schema.children[1]->children = &self;
    stream = replay_stream(&replay);
    CN_CHECK(copy_arrow(conn, &stream, cells, &error) == CN_ERR_ARROW_SCHEMA && stream.release == nullptr);
    CN_CHECK(strstr(cn_error_message(&error), "nests too deeply") != nullptr);
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database) && cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(path));
}
