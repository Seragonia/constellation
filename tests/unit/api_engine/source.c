/* Host sources and sinks bound to a statement's parameters over the real engine: the bind rules, the statement's
 * lifetime with a bound source or sink and no run, and the refusals. The callbacks are not called until COPY reads
 * them. */
#include "engine_test.h"

static const char source_text[] = "COPY P FROM $people {key: 'id', header: true}";
static const char sink_text[] = "RETURN $out AS o";

static int reads, writes, finishes;

static cn_status source_read(void *ctx, uint8_t *dst, uint32_t cap, uint32_t *n)
{
    (void)ctx, (void)dst, (void)cap;
    reads++;
    *n = 0;
    return CN_OK;
}

static cn_status sink_write(void *ctx, const uint8_t *src, uint32_t n)
{
    (void)ctx, (void)src, (void)n;
    writes++;
    return CN_OK;
}

static cn_status sink_finish(void *ctx, uint32_t commit)
{
    (void)ctx, (void)commit;
    finishes++;
    return CN_OK;
}

/* A source bound to a COPY parameter, rebound, and the statement closed without a run: no callback is called, nothing
 * is left open, and the database closes. */
CN_TEST(u_api_bind_source_lifetime)
{
    char path[MAX_PATH];
    cn_db database;
    cn_conn conn;
    cn_stmt stmt;
    uint32_t count = 0;
    char name[16];
    uint64_t name_len = 0;
    uint32_t name_out = 0;
    cn_source first = {.struct_size = sizeof first, .read = source_read, .ctx = nullptr};
    cn_source second = {.struct_size = sizeof second, .read = source_read, .ctx = &reads};
    reads = 0;
    scratch_path(path, sizeof path, "src_bind_source_life");
    CN_CHECK(db_open_at(path, &database) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(cn_prepare(conn, CN_LANG_OPENCYPHER, source_text, strlen(source_text), 0, &stmt, nullptr) == CN_OK);
    CN_CHECK(cn_stmt_param_count(stmt, &count) == CN_OK && count == 1);
    CN_CHECK(cn_stmt_param_name(stmt, 0, 0, name, sizeof name, &name_out, &name_len) == CN_OK);
    CN_CHECK(name_len == 6 && memcmp(name, "people", 6) == 0);
    CN_CHECK(cn_bind_source(stmt, "people", 6, &first) == CN_OK);
    CN_CHECK(cn_bind_source(stmt, "people", 6, &second) == CN_OK);
    CN_CHECK(cn_stmt_close(stmt) == CN_OK);
    CN_CHECK(reads == 0);
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK);
    CN_CHECK(DeleteFileA(path));
}

/* A sink bound to a parameter and the statement closed without a run: no callback is called and the database closes
 * with nothing open. No statement consumes a sink yet, so this covers the bind and its lifetime only. */
CN_TEST(u_api_bind_sink_lifetime)
{
    char path[MAX_PATH];
    cn_db database;
    cn_conn conn;
    cn_stmt stmt;
    cn_sink sink = {.struct_size = sizeof sink, .write = sink_write, .finish = sink_finish, .ctx = nullptr};
    writes = 0;
    finishes = 0;
    scratch_path(path, sizeof path, "src_bind_sink_life");
    CN_CHECK(db_open_at(path, &database) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(cn_prepare(conn, CN_LANG_OPENCYPHER, sink_text, strlen(sink_text), 0, &stmt, nullptr) == CN_OK);
    CN_CHECK(cn_bind_sink(stmt, "out", 3, &sink) == CN_OK);
    CN_CHECK(cn_bind_sink(stmt, "nope", 4, &sink) == CN_ERR_ARGUMENT);
    CN_CHECK(cn_stmt_close(stmt) == CN_OK);
    CN_CHECK(writes == 0 && finishes == 0);
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK);
    CN_CHECK(DeleteFileA(path));
}

/* The refusals of both binds: a null or closed handle, a null source, sink or callback, a null or empty name, a name
 * the statement does not have, and a closed statement. A later value bind on a host-bound name is accepted. */
CN_TEST(u_api_bind_misuse)
{
    char path[MAX_PATH];
    cn_db database;
    cn_conn conn;
    cn_stmt stmt, closed;
    cn_source source = {.struct_size = sizeof source, .read = source_read, .ctx = nullptr};
    cn_source no_read = {.struct_size = sizeof no_read, .read = nullptr, .ctx = nullptr};
    cn_sink sink = {.struct_size = sizeof sink, .write = sink_write, .finish = sink_finish, .ctx = nullptr};
    cn_sink no_finish = {.struct_size = sizeof no_finish, .write = sink_write, .finish = nullptr, .ctx = nullptr};
    cn_value value = {.type = CN_TYPE_INT64, .u.i64 = 5};
    cn_stmt null_stmt = {0};
    scratch_path(path, sizeof path, "src_bind_misuse");
    CN_CHECK(db_open_at(path, &database) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(cn_prepare(conn, CN_LANG_OPENCYPHER, source_text, strlen(source_text), 0, &stmt, nullptr) == CN_OK);
    CN_CHECK(cn_prepare(conn, CN_LANG_OPENCYPHER, sink_text, strlen(sink_text), 0, &closed, nullptr) == CN_OK);
    CN_CHECK(cn_stmt_close(closed) == CN_OK);

    CN_CHECK(cn_bind_source(null_stmt, "people", 6, &source) == CN_ERR_HANDLE_CLOSED);
    CN_CHECK(cn_bind_sink(null_stmt, "out", 3, &sink) == CN_ERR_HANDLE_CLOSED);
    CN_CHECK(cn_bind_source(closed, "people", 6, &source) == CN_ERR_HANDLE_CLOSED);
    CN_CHECK(cn_bind_sink(closed, "out", 3, &sink) == CN_ERR_HANDLE_CLOSED);
    CN_CHECK(cn_bind_source(stmt, "people", 6, nullptr) == CN_ERR_ARGUMENT);
    CN_CHECK(cn_bind_source(stmt, "people", 6, &no_read) == CN_ERR_ARGUMENT);
    CN_CHECK(cn_bind_sink(stmt, "people", 6, nullptr) == CN_ERR_ARGUMENT);
    CN_CHECK(cn_bind_sink(stmt, "people", 6, &no_finish) == CN_ERR_ARGUMENT);
    CN_CHECK(cn_bind_source(stmt, nullptr, 6, &source) == CN_ERR_ARGUMENT);
    CN_CHECK(cn_bind_source(stmt, "people", 0, &source) == CN_ERR_ARGUMENT);
    CN_CHECK(cn_bind_source(stmt, "nope", 4, &source) == CN_ERR_ARGUMENT);

    CN_CHECK(cn_bind_source(stmt, "people", 6, &source) == CN_OK);
    CN_CHECK(cn_bind_value(stmt, "people", 6, &value) == CN_OK);
    CN_CHECK(cn_stmt_close(stmt) == CN_OK);
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK);
    CN_CHECK(DeleteFileA(path));
}

/* The struct_size of the callbacks is checked as cn_open checks its options: below 4 is an argument error, a nonzero
 * byte past the fields this build knows is a misuse, and a shorter struct leaves the fields it lacks unset. */
CN_TEST(u_api_bind_struct_size)
{
    char path[MAX_PATH];
    cn_db database;
    cn_conn conn;
    cn_stmt stmt, sink_stmt;
    struct {
        cn_source source;
        uint64_t tail;
    } longer = {.source = {.struct_size = sizeof(cn_source) + 8, .read = source_read}, .tail = 1};
    cn_source tiny = {.struct_size = 3, .read = source_read};
    cn_source no_ctx = {.struct_size = 16, .read = source_read};
    cn_source no_read = {.struct_size = 8, .read = source_read};
    struct {
        cn_sink sink;
        uint64_t tail;
    } sink_longer = {.sink = {.struct_size = sizeof(cn_sink) + 8, .write = sink_write, .finish = sink_finish},
                     .tail = 1};
    cn_sink sink_tiny = {.struct_size = 3, .write = sink_write, .finish = sink_finish};
    cn_sink sink_cut = {.struct_size = 16, .write = sink_write, .finish = sink_finish};
    cn_sink sink_ok = {.struct_size = 24, .write = sink_write, .finish = sink_finish};
    cn_sink sink_short = {.struct_size = 16, .write = sink_write};
    scratch_path(path, sizeof path, "src_bind_struct");
    CN_CHECK(db_open_at(path, &database) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(cn_prepare(conn, CN_LANG_OPENCYPHER, source_text, strlen(source_text), 0, &stmt, nullptr) == CN_OK);
    CN_CHECK(cn_prepare(conn, CN_LANG_OPENCYPHER, sink_text, strlen(sink_text), 0, &sink_stmt, nullptr) == CN_OK);

    CN_CHECK(cn_bind_source(stmt, "people", 6, &tiny) == CN_ERR_ARGUMENT);
    CN_CHECK(cn_bind_source(stmt, "people", 6, &no_read) == CN_ERR_ARGUMENT);
    CN_CHECK(cn_bind_source(stmt, "people", 6, &longer.source) == CN_ERR_MISUSE);
    longer.tail = 0;
    CN_CHECK(cn_bind_source(stmt, "people", 6, &longer.source) == CN_OK);
    CN_CHECK(cn_bind_source(stmt, "people", 6, &no_ctx) == CN_OK);

    CN_CHECK(cn_bind_sink(sink_stmt, "out", 3, &sink_tiny) == CN_ERR_ARGUMENT);
    CN_CHECK(cn_bind_sink(sink_stmt, "out", 3, &sink_short) == CN_ERR_ARGUMENT);
    CN_CHECK(cn_bind_sink(sink_stmt, "out", 3, &sink_cut) == CN_ERR_ARGUMENT);
    CN_CHECK(cn_bind_sink(sink_stmt, "out", 3, &sink_ok) == CN_OK);
    CN_CHECK(cn_bind_sink(sink_stmt, "out", 3, &sink_longer.sink) == CN_ERR_MISUSE);
    sink_longer.tail = 0;
    CN_CHECK(cn_bind_sink(sink_stmt, "out", 3, &sink_longer.sink) == CN_OK);

    CN_CHECK(cn_stmt_close(stmt) == CN_OK && cn_stmt_close(sink_stmt) == CN_OK);
    CN_CHECK(reads == 0);
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK);
    CN_CHECK(DeleteFileA(path));
}
