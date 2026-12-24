/* Host sources and sinks bound to a statement's parameters over the real engine: the bind rules, the lifetime of a
 * statement with a bound source or sink and no run, and the refusals. The callbacks are not called until COPY reads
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

/* A source is bound to a COPY parameter and rebound, and the statement is closed without a run. No callback is called,
 * nothing is left open, and the database closes. */
CN_TEST(u_api_bind_source_lifetime)
{
    char path[CN_TEST_PATH];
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
    CN_CHECK(cn_test_remove(path));
}

/* A sink is bound to a parameter and the statement is closed without a run. No callback is called, and the database
 * closes with nothing open. */
CN_TEST(u_api_bind_sink_lifetime)
{
    char path[CN_TEST_PATH];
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
    CN_CHECK(cn_test_remove(path));
}

/* The refusals of both binds: a null or closed handle, a null source, sink or callback, a null or empty name, a name
 * that the statement does not have, and a closed statement. A later value bind on a host-bound name is accepted. */
CN_TEST(u_api_bind_misuse)
{
    char path[CN_TEST_PATH];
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
    CN_CHECK(cn_test_remove(path));
}

/* The struct_size of the callbacks is checked as cn_open checks its options: below 4 is an argument error, a nonzero
 * byte past the fields this build knows is a misuse, and a shorter struct leaves the fields it lacks unset. */
CN_TEST(u_api_bind_struct_size)
{
    char path[CN_TEST_PATH];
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
    CN_CHECK(cn_test_remove(path));
}

/* Bytes served in pieces of at most piece bytes per call. *n is 0 at the end, and there is a failure at fail_at. */
struct text_source {
    const char *text;
    uint32_t len, pos, piece, calls, fail_at;
};

static cn_status text_read(void *ctx, uint8_t *dst, uint32_t cap, uint32_t *n)
{
    struct text_source *src = ctx;
    src->calls++;
    if (src->fail_at != 0 && src->pos >= src->fail_at) return CN_ERR_IO;
    uint32_t left = src->len - src->pos, take = left < src->piece ? left : src->piece;
    if (take > cap) take = cap;
    memcpy(dst, src->text + src->pos, take);
    src->pos += take;
    *n = take;
    return CN_OK;
}

/* A statement's one integer in column col. */
static bool row_int(cn_conn conn, const char *text, uint32_t col, int64_t *out)
{
    cn_stmt stmt;
    cn_result result;
    cn_batch batch;
    cn_value value;
    bool ok = cn_prepare(conn, CN_LANG_OPENCYPHER, text, strlen(text), 0, &stmt, nullptr) == CN_OK;
    ok = ok && cn_execute(stmt, &result, nullptr) == CN_OK;
    ok = ok && cn_result_next(result, &batch, nullptr) == CN_OK;
    ok = ok && cn_batch_value(batch, col, 0, &value) == CN_OK && value.type == CN_TYPE_INT64;
    if (ok) *out = value.u.i64;
    if (ok) cn_batch_release(batch);
    if (ok) cn_result_close(result);
    cn_stmt_close(stmt);
    return ok;
}

/* COPY from host sources (u_api_copy_host_source): nodes from one bound source and relationships from a list that holds
 * a bound source, both served 7 bytes per call, load as from files. A source bound to no COPY item is never read. A
 * source that fails midway fails the COPY with nothing loaded. */
CN_TEST(u_api_copy_host_source)
{
    static const char people[] = "id,name\n1,Ann\n2,Bob\n3,Cid\n";
    static const char knows[] = "src,dst,since\n1,2,2020\n2,3,2021\n";
    static const char text[] = "COPY Person FROM $people {key: 'id', header: true}, "
                               "KNOWS FROM [$knows] {from: 'src', to: 'dst', from_label: 'Person', "
                               "to_label: 'Person', header: true}";
    char path[CN_TEST_PATH];
    cn_db database;
    cn_conn conn;
    cn_stmt stmt;
    cn_result result;
    cn_batch batch;
    cn_value value;
    struct text_source nodes = {.text = people, .len = sizeof people - 1, .piece = 7};
    struct text_source rels = {.text = knows, .len = sizeof knows - 1, .piece = 7};
    cn_source node_source = {.struct_size = sizeof node_source, .read = text_read, .ctx = &nodes};
    cn_source rel_source = {.struct_size = sizeof rel_source, .read = text_read, .ctx = &rels};
    int64_t count = 0;
    scratch_path(path, sizeof path, "src_copy_host");
    CN_CHECK(db_open_at(path, &database) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(cn_prepare(conn, CN_LANG_OPENCYPHER, text, strlen(text), 0, &stmt, nullptr) == CN_OK);
    CN_CHECK(cn_bind_source(stmt, "people", 6, &node_source) == CN_OK);
    CN_CHECK(cn_bind_source(stmt, "knows", 5, &rel_source) == CN_OK);
    CN_CHECK(cn_execute(stmt, &result, nullptr) == CN_OK);
    CN_CHECK(cn_result_next(result, &batch, nullptr) == CN_OK);
    CN_CHECK(cn_batch_value(batch, 0, 0, &value) == CN_OK && value.type == CN_TYPE_INT64 && value.u.i64 == 5);
    CN_CHECK(cn_batch_value(batch, 1, 0, &value) == CN_OK && value.u.i64 == 3);
    CN_CHECK(cn_batch_value(batch, 2, 0, &value) == CN_OK && value.u.i64 == 2);
    cn_batch_release(batch);
    CN_CHECK(cn_result_next(result, &batch, nullptr) == CN_EOF);
    CN_CHECK(cn_result_close(result) == CN_OK && cn_stmt_close(stmt) == CN_OK);
    CN_CHECK(nodes.pos == nodes.len && nodes.calls > nodes.len / 7 && rels.pos == rels.len);
    CN_CHECK(row_int(conn, "MATCH (a:Person)-[r:KNOWS]->(b:Person) WHERE a.name = 'Ann' RETURN r.since", 0, &count));
    CN_CHECK(count == 2020);
    CN_CHECK(row_int(conn, "MATCH (n:Person) RETURN count(*)", 0, &count) && count == 3);
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(path));

    // A source that fails after its first 10 bytes fails the COPY, and the graph stays empty.
    scratch_path(path, sizeof path, "src_copy_host_fail");
    CN_CHECK(db_open_at(path, &database) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    nodes = (struct text_source){.text = people, .len = sizeof people - 1, .piece = 5, .fail_at = 10};
    CN_CHECK(cn_prepare(conn, CN_LANG_OPENCYPHER, source_text, strlen(source_text), 0, &stmt, nullptr) == CN_OK);
    CN_CHECK(cn_bind_source(stmt, "people", 6, &node_source) == CN_OK);
    cn_status status = cn_execute(stmt, &result, nullptr);
    if (status == CN_OK) {
        status = cn_result_next(result, &batch, nullptr);
        if (status == CN_OK) cn_batch_release(batch);
        cn_result_close(result);
    }
    CN_CHECK(status == CN_ERR_IO);
    CN_CHECK(cn_stmt_close(stmt) == CN_OK);
    CN_CHECK(row_int(conn, "MATCH (n) RETURN count(*)", 0, &count) && count == 0);
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(path));
}

struct busy_source {
    cn_stmt stmt;
    cn_status status;
    cn_error error;
};

static cn_status busy_read(void *ctx, uint8_t *dst, uint32_t cap, uint32_t *n)
{
    struct busy_source *busy = ctx;
    (void)dst, (void)cap;
    busy->status = cn_bind_text(busy->stmt, "x", 1, CN_TYPE_INT64, "1", 1, &busy->error);
    *n = 0;
    return CN_OK;
}

/* A bind from inside a call of its connection is refused as busy, not as a text of the wrong type. */
CN_TEST(u_api_bind_text_busy)
{
    char path[CN_TEST_PATH];
    cn_db database;
    cn_conn conn;
    cn_stmt stmt;
    cn_result result;
    static struct busy_source busy;
    cn_source source = {.struct_size = sizeof source, .read = busy_read, .ctx = &busy};
    scratch_path(path, sizeof path, "src_bind_busy");
    CN_CHECK(db_open_at(path, &database) == CN_OK && cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(cn_prepare(conn, CN_LANG_OPENCYPHER, "RETURN $x", 9, 0, &busy.stmt, nullptr) == CN_OK);
    CN_CHECK(cn_prepare(conn, CN_LANG_OPENCYPHER, source_text, strlen(source_text), 0, &stmt, nullptr) == CN_OK);
    CN_CHECK(cn_bind_source(stmt, "people", 6, &source) == CN_OK);
    if (cn_execute(stmt, &result, nullptr) == CN_OK) CN_CHECK(cn_result_close(result) == CN_OK);
    CN_CHECK(busy.status == CN_ERR_BUSY_CONNECTION);
    CN_CHECK(strstr(cn_error_message(&busy.error), "another call runs") != nullptr);
    CN_CHECK(cn_stmt_close(stmt) == CN_OK && cn_stmt_close(busy.stmt) == CN_OK);
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database) && cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(path));
}

/* A value bound over a host source takes its place: COPY reads the path and never calls the source. */
CN_TEST(u_api_copy_source_replaced)
{
    static const char people[] = "id,name\n1,Ann\n";
    char path[CN_TEST_PATH], csv[CN_TEST_PATH];
    cn_db database;
    cn_conn conn;
    cn_stmt stmt;
    cn_result result;
    cn_batch batch;
    struct text_source nodes = {.text = people, .len = sizeof people - 1, .piece = 7};
    cn_source source = {.struct_size = sizeof source, .read = text_read, .ctx = &nodes};
    int64_t count = 0;
    scratch_path(path, sizeof path, "src_replaced");
    scratch_path(csv, sizeof csv, "src_replaced_csv");
    FILE *file = fopen(csv, "wb");
    CN_CHECK(file != nullptr && fputs("id\n1\n2\n3\n", file) >= 0 && fclose(file) == 0);
    cn_value value = {.type = CN_TYPE_STRING, .u.bytes = {(const uint8_t *)csv, strlen(csv)}};
    cn_open_options options = {.flags = CN_OPEN_ALLOW_UNVERIFIED_FS,
                               .struct_size = sizeof options,
                               .memory_limit = 256ull << 20,
                               .threads = 2,
                               .file_access = CN_FS_GRANTED_ONLY};
    CN_CHECK(cn_open(path, strlen(path), &options, &database, nullptr) == CN_OK);
    CN_CHECK(cn_fs_grant(database, CN_SCRATCH_DIR, strlen(CN_SCRATCH_DIR), CN_FS_READ, nullptr) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    static const char text[] =
        "COPY P FROM $people {key: 'id', header: true, format: 'csv'} OPTIONS {duplicates: 'last'}";
    CN_CHECK(cn_prepare(conn, CN_LANG_OPENCYPHER, text, strlen(text), 0, &stmt, nullptr) == CN_OK);
    for (uint32_t i = 0; i < 2; i++) {
        CN_CHECK(cn_bind_source(stmt, "people", 6, &source) == CN_OK);
        if (i == 0) CN_CHECK(cn_bind_value(stmt, "people", 6, &value) == CN_OK);
        if (i == 1) CN_CHECK(cn_bind_text(stmt, "people", 6, CN_TYPE_STRING, csv, strlen(csv), nullptr) == CN_OK);
        CN_CHECK(cn_execute(stmt, &result, nullptr) == CN_OK && cn_result_next(result, &batch, nullptr) == CN_OK);
        CN_CHECK(cn_batch_release(batch) == CN_OK && cn_result_close(result) == CN_OK && nodes.calls == 0);
    }
    CN_CHECK(cn_stmt_close(stmt) == CN_OK);
    CN_CHECK(row_int(conn, "MATCH (n:P) RETURN count(*)", 0, &count) && count == 3);
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database) && cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(path) && cn_test_remove(csv));
}

CN_TEST(u_api_copy_reexecute)
{
    char path[CN_TEST_PATH], file[CN_TEST_PATH], text[512];
    cn_db database;
    cn_conn conn;
    cn_stmt stmt;
    scratch_path(path, sizeof path, "reexecute");
    snprintf(file, sizeof file, "%s/reexecute_%lu.csv", CN_SCRATCH_DIR, cn_test_pid());
    FILE *csv = fopen(file, "wb");
    CN_CHECK(csv && fputs("id\n1\n2\n", csv) >= 0 && fclose(csv) == 0);
    cn_open_options options = {.flags = CN_OPEN_ALLOW_UNVERIFIED_FS,
                               .struct_size = sizeof options,
                               .busy_timeout_ms = UINT32_MAX,
                               .memory_limit = 64ull << 20,
                               .threads = 2,
                               .file_access = CN_FS_GRANTED_ONLY};
    CN_CHECK(cn_open(path, strlen(path), &options, &database, nullptr) == CN_OK);
    CN_CHECK(cn_fs_grant(database, CN_SCRATCH_DIR, strlen(CN_SCRATCH_DIR), CN_FS_READ, nullptr) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    snprintf(text, sizeof text, "COPY P FROM '%s' {header: true} OPTIONS {bulk: false}", file);
    CN_CHECK(cn_prepare(conn, CN_LANG_OPENCYPHER, text, strlen(text), 0, &stmt, nullptr) == CN_OK);
    for (int i = 0; i < 3; i++) {
        cn_result result;
        cn_batch batch;
        cn_value value;
        uint32_t rows;
        CN_CHECK(cn_execute(stmt, &result, nullptr) == CN_OK && cn_result_next(result, &batch, nullptr) == CN_OK);
        CN_CHECK(cn_batch_rows(batch, &rows) == CN_OK && rows == 1);
        CN_CHECK(cn_batch_value(batch, 0, 0, &value) == CN_OK && value.type == CN_TYPE_INT64 && value.u.i64 == 2);
        cn_batch_release(batch);
        CN_CHECK(cn_result_next(result, &batch, nullptr) == CN_EOF && cn_result_close(result) == CN_OK);
    }
    CN_CHECK(cn_stmt_close(stmt) == CN_OK);
    int64_t count;
    CN_CHECK(row_int(conn, "MATCH (p:P) RETURN count(p)", 0, &count) && count == 6);
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database) && cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(path) && cn_test_remove(file));
}

/* Row-wise COPY (u_api_copy_rowwise): bulk: false writes the rows as ordinary versions into the empty graph, from a
 * host source. The nodes and relationships read back, and a second row-wise COPY appends and resolves ends against the
 * nodes already in the graph. */
CN_TEST(u_api_copy_rowwise)
{
    static const char people[] = "id,name\n1,Ann\n2,Bob\n3,Cid\n";
    static const char more[] = "id,name\n4,Dee\n";
    static const char knows[] = "src,dst,since\n1,2,2020\n3,4,2022\n";
    static const char nodes_text[] = "COPY Person FROM $people {key: 'id', header: true} OPTIONS {bulk: false}";
    static const char both_text[] = "COPY Person FROM $people {key: 'id', header: true}, "
                                    "KNOWS FROM $knows {from: 'src', to: 'dst', from_label: 'Person', "
                                    "to_label: 'Person', header: true} OPTIONS {bulk: false}";
    char path[CN_TEST_PATH];
    cn_db database;
    cn_conn conn;
    cn_stmt stmt;
    cn_result result;
    cn_batch batch;
    cn_value value;
    struct text_source nodes = {.text = people, .len = sizeof people - 1, .piece = 64};
    struct text_source rels = {.text = knows, .len = sizeof knows - 1, .piece = 64};
    cn_source node_source = {.struct_size = sizeof node_source, .read = text_read, .ctx = &nodes};
    cn_source rel_source = {.struct_size = sizeof rel_source, .read = text_read, .ctx = &rels};
    int64_t count = 0;
    scratch_path(path, sizeof path, "src_copy_rowwise");
    CN_CHECK(db_open_at(path, &database) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(cn_prepare(conn, CN_LANG_OPENCYPHER, nodes_text, strlen(nodes_text), 0, &stmt, nullptr) == CN_OK);
    CN_CHECK(cn_bind_source(stmt, "people", 6, &node_source) == CN_OK);
    CN_CHECK(cn_execute(stmt, &result, nullptr) == CN_OK && cn_result_next(result, &batch, nullptr) == CN_OK);
    CN_CHECK(cn_batch_value(batch, 1, 0, &value) == CN_OK && value.type == CN_TYPE_INT64 && value.u.i64 == 3);
    cn_batch_release(batch);
    CN_CHECK(cn_result_close(result) == CN_OK && cn_stmt_close(stmt) == CN_OK);
    CN_CHECK(row_int(conn, "MATCH (n:Person) RETURN count(*)", 0, &count) && count == 3);

    nodes = (struct text_source){.text = more, .len = sizeof more - 1, .piece = 64};
    CN_CHECK(cn_prepare(conn, CN_LANG_OPENCYPHER, both_text, strlen(both_text), 0, &stmt, nullptr) == CN_OK);
    CN_CHECK(cn_bind_source(stmt, "people", 6, &node_source) == CN_OK);
    CN_CHECK(cn_bind_source(stmt, "knows", 5, &rel_source) == CN_OK);
    CN_CHECK(cn_execute(stmt, &result, nullptr) == CN_OK && cn_result_next(result, &batch, nullptr) == CN_OK);
    CN_CHECK(cn_batch_value(batch, 2, 0, &value) == CN_OK && value.type == CN_TYPE_INT64 && value.u.i64 == 2);
    cn_batch_release(batch);
    CN_CHECK(cn_result_close(result) == CN_OK && cn_stmt_close(stmt) == CN_OK);
    CN_CHECK(row_int(conn, "MATCH (n:Person) RETURN count(*)", 0, &count) && count == 4);
    CN_CHECK(
        row_int(conn, "MATCH (:Person {name: 'Cid'})-[r:KNOWS]->(:Person {name: 'Dee'}) RETURN r.since", 0, &count) &&
        count == 2022);
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(path));
}

/* A COPY of nodes from $people and, when knows is not null, of relationships from $knows. Gives the cells of its first
 * row. */
static cn_status batch_copy(cn_conn conn, const char *text, const char *people, const char *knows, int64_t cells[7],
                            cn_error *error)
{
    struct text_source nodes = {.text = people, .len = (uint32_t)strlen(people), .piece = 4096};
    struct text_source rels = {.text = knows, .len = knows != nullptr ? (uint32_t)strlen(knows) : 0, .piece = 4096};
    cn_source node_source = {.struct_size = sizeof node_source, .read = text_read, .ctx = &nodes};
    cn_source rel_source = {.struct_size = sizeof rel_source, .read = text_read, .ctx = &rels};
    cn_stmt stmt;
    cn_result result;
    cn_batch batch;
    cn_status status = cn_prepare(conn, CN_LANG_OPENCYPHER, text, strlen(text), 0, &stmt, error);
    if (status != CN_OK) return status;
    status = cn_bind_source(stmt, "people", 6, &node_source);
    if (status == CN_OK && knows != nullptr) status = cn_bind_source(stmt, "knows", 5, &rel_source);
    if (status == CN_OK) status = cn_execute(stmt, &result, error);
    if (status == CN_OK) {
        status = cn_result_next(result, &batch, error);
        for (uint32_t i = 0; status == CN_OK && i < 7; i++) {
            cn_value value;
            status = cn_batch_value(batch, i, 0, &value);
            cells[i] = value.u.i64;
        }
        if (status == CN_OK) cn_batch_release(batch);
        (void)cn_result_close(result);
    }
    (void)cn_stmt_close(stmt);
    return status;
}

CN_TEST(u_api_packed_string_filter)
{
    char path[CN_TEST_PATH];
    cn_db database;
    cn_conn conn;
    cn_error error;
    int64_t cells[7], count;
    static char people[8192];
    size_t used = (size_t)snprintf(people, sizeof people, "id,name\n");
    for (int i = 0; i < 384; i++)
        used += (size_t)snprintf(people + used, sizeof people - used, "%d,%s\n", i, i % 3 ? "board" : "bound");
    scratch_path(path, sizeof path, "packed_string_filter");
    CN_CHECK(db_open_at(path, &database) == CN_OK && cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(batch_copy(conn, source_text, people, nullptr, cells, &error) == CN_OK && cells[0] == 384);
    CN_CHECK(row_int(conn, "MATCH (n:P) WHERE n.name = 'bound' RETURN count(*)", 0, &count) && count == 128);
    CN_CHECK(row_int(conn, "MATCH (n:P) WHERE n.name = 'bored' RETURN count(*)", 0, &count) && count == 0);
    CN_CHECK(row_int(conn, "MATCH (n:P) WHERE n.name STARTS WITH 'bo' RETURN count(*)", 0, &count) && count == 384);
    CN_CHECK(cn_disconnect(conn) == CN_OK && cn_close(database) == CN_OK && cn_test_remove(path));
}

/* A load of an empty graph replaces its instance: a node another transaction is writing there is never lost. */
CN_TEST(u_api_copy_meets_writer)
{
    static const char load[] = "COPY Person FROM $people {key: 'id', header: true}";
    char path[CN_TEST_PATH];
    cn_db database;
    cn_conn conn, other;
    cn_error error;
    int64_t cells[7] = {0}, count = 0;
    scratch_path(path, sizeof path, "src_copy_meets_writer");
    CN_CHECK(db_open_at(path, &database) == CN_OK && cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(cn_connect(database, &other, nullptr) == CN_OK);
    CN_CHECK(cn_begin(other, 0, nullptr) == CN_OK && exec_text(other, "CREATE (:Kept)") == CN_OK);
    CN_CHECK(batch_copy(conn, load, "id\n1\n2\n", nullptr, cells, &error) == CN_ERR_CONFLICT);
    CN_CHECK(cn_commit(other, nullptr, nullptr) == CN_OK);
    CN_CHECK(batch_copy(conn, load, "id\n1\n2\n", nullptr, cells, &error) == CN_OK);
    CN_CHECK(row_int(conn, "MATCH (n) RETURN count(*)", 0, &count) && count == 3);
    CN_CHECK(cn_disconnect(other) == CN_OK && cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK && cn_test_remove(path));
}

CN_TEST(u_api_copy_batch_rows)
{
    static const char nodes_text[] = "COPY Person FROM $people {key: 'id', header: true} OPTIONS {batch_rows: 700}";
    static const char both_text[] = "COPY Person FROM $people {key: 'id', header: true}, "
                                    "KNOWS FROM $knows {from: 'src', to: 'dst', from_label: 'Person', "
                                    "to_label: 'Person', header: true} OPTIONS {batch_rows: 3}";
    enum { N = 3000 };
    static char people[16 + N * 24];
    char path[CN_TEST_PATH];
    cn_db database;
    cn_conn conn;
    cn_error error;
    int64_t cells[7] = {0};
    int64_t count = 0;
    size_t used = (size_t)snprintf(people, sizeof people, "id,name\n");
    for (int i = 1; i <= N; i++) used += (size_t)snprintf(people + used, sizeof people - used, "%d,p%d\n", i, i);
    scratch_path(path, sizeof path, "src_copy_batch_rows");
    CN_CHECK(db_open_at(path, &database) == CN_OK && cn_connect(database, &conn, nullptr) == CN_OK);
    // Five batches, with the reader's own batches cut across them: every row is loaded once.
    CN_CHECK(batch_copy(conn, nodes_text, people, nullptr, cells, &error) == CN_OK);
    CN_CHECK(cells[0] == N && cells[1] == N);
    CN_CHECK(row_int(conn, "MATCH (n:Person) RETURN count(*)", 0, &count) && count == N);
    CN_CHECK(row_int(conn, "MATCH (n:Person) RETURN sum(n.id)", 0, &count) && count == (int64_t)N * (N + 1) / 2);

    // Nodes, then relationships, in batches of 3: one batch holds the last node and the first relationships.
    CN_CHECK(batch_copy(conn, both_text, "id,name\n3001,a\n3002,b\n3003,c\n3004,d\n",
                        "src,dst\n3004,1\n3001,3002\n3002,3003\n3003,3004\n3004,3001\n", cells, &error) == CN_OK);
    CN_CHECK(cells[0] == 9 && cells[1] == 4 && cells[2] == 5);
    CN_CHECK(row_int(conn, "MATCH (:Person)-[r:KNOWS]->(:Person) RETURN count(r)", 0, &count) && count == 5);

    // A failure keeps the batches before it. The seventh row repeats key 1.
    CN_CHECK(batch_copy(conn, "COPY Person FROM $people {key: 'id', header: true} OPTIONS {batch_rows: 2}",
                        "id\n5001\n5002\n5003\n5004\n5005\n5006\n1\n5008\n", nullptr, cells,
                        &error) == CN_ERR_CONSTRAINT);
    CN_CHECK(strstr(cn_error_message(&error), "6 rows were committed in 3 batches before this failure") != nullptr);
    CN_CHECK(row_int(conn, "MATCH (n:Person) WHERE n.id > 5000 RETURN count(*)", 0, &count) && count == 6);
    // A rejected row was not committed.
    CN_CHECK(batch_copy(conn,
                        "COPY Person FROM $people {key: 'id', header: true, on_error: 'skip'} OPTIONS {batch_rows: 2}",
                        "id,name\n6001,a\n6002\n6003,c\n6004,d\n1,e\n", nullptr, cells, &error) == CN_ERR_CONSTRAINT);
    CN_CHECK(strstr(cn_error_message(&error), "2 rows were committed in 1 batches before this failure") != nullptr);

    CN_CHECK(batch_copy(conn, "COPY Person FROM $people {key: 'id', header: true} OPTIONS {batch_rows: 2, bulk: true}",
                        "id\n7001\n", nullptr, cells, &error) == CN_ERR_ARGUMENT);
    CN_CHECK(batch_copy(conn, "COPY Person FROM $people {key: 'id', header: true} OPTIONS {batch_rows: 0}",
                        "id\n7001\n", nullptr, cells, &error) == CN_ERR_SEMANTIC);
    CN_CHECK(cn_begin(conn, 0, nullptr) == CN_OK);
    CN_CHECK(batch_copy(conn, nodes_text, "id\n7001\n", nullptr, cells, &error) == CN_ERR_NOT_ALLOWED);
    CN_CHECK(cn_rollback(conn) == CN_OK);
    CN_CHECK(row_int(conn, "MATCH (n:Person) WHERE n.id > 7000 RETURN count(*)", 0, &count) && count == 0);
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(path));
}

/* A list and a map above an inline value, as node and relationship properties, load from JSON Lines through the bulk
 * path and read back whole. */
CN_TEST(u_api_copy_large_list)
{
    enum { ITEMS = 200 };
    static char nodes_text[8192], rels_text[8192];
    static const char text[] = "COPY P FROM $nodes {key: 'id', format: 'jsonl'}, "
                               "R FROM [$rels] {from: 'a', to: 'b', from_label: 'P', to_label: 'P', format: 'jsonl'}";
    uint32_t at = (uint32_t)snprintf(nodes_text, sizeof nodes_text, "{\"id\": 1, \"l\": [");
    for (uint32_t i = 0; i < ITEMS; i++)
        at += (uint32_t)snprintf(nodes_text + at, sizeof nodes_text - at, "%s\"item-%05u\"", i ? ", " : "", i);
    at += (uint32_t)snprintf(nodes_text + at, sizeof nodes_text - at, "], \"m\": {");
    for (uint32_t i = 0; i < ITEMS / 2; i++)
        at +=
            (uint32_t)snprintf(nodes_text + at, sizeof nodes_text - at, "%s\"k%03u\": \"v%07u\"", i ? ", " : "", i, i);
    at += (uint32_t)snprintf(nodes_text + at, sizeof nodes_text - at, "}}\n{\"id\": 2}\n");
    uint32_t rel_at = (uint32_t)snprintf(rels_text, sizeof rels_text, "{\"a\": 1, \"b\": 2, \"l\": [");
    for (uint32_t i = 0; i < ITEMS; i++)
        rel_at += (uint32_t)snprintf(rels_text + rel_at, sizeof rels_text - rel_at, "%s%u", i ? ", " : "", 100000 + i);
    rel_at += (uint32_t)snprintf(rels_text + rel_at, sizeof rels_text - rel_at, "]}\n");
    char path[CN_TEST_PATH];
    cn_db database;
    cn_conn conn;
    cn_stmt stmt;
    cn_result result;
    cn_batch batch;
    struct text_source nodes = {.text = nodes_text, .len = at, .piece = 997};
    struct text_source rels = {.text = rels_text, .len = rel_at, .piece = 997};
    cn_source node_source = {.struct_size = sizeof node_source, .read = text_read, .ctx = &nodes};
    cn_source rel_source = {.struct_size = sizeof rel_source, .read = text_read, .ctx = &rels};
    int64_t count = 0;
    scratch_path(path, sizeof path, "src_copy_large_list");
    CN_CHECK(db_open_at(path, &database) == CN_OK && cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(cn_prepare(conn, CN_LANG_OPENCYPHER, text, strlen(text), 0, &stmt, nullptr) == CN_OK);
    CN_CHECK(cn_bind_source(stmt, "nodes", 5, &node_source) == CN_OK);
    CN_CHECK(cn_bind_source(stmt, "rels", 4, &rel_source) == CN_OK);
    CN_CHECK(cn_execute(stmt, &result, nullptr) == CN_OK && cn_result_next(result, &batch, nullptr) == CN_OK);
    CN_CHECK(cn_batch_release(batch) == CN_OK && cn_result_close(result) == CN_OK && cn_stmt_close(stmt) == CN_OK);
    CN_CHECK(row_int(conn, "MATCH (p:P {id: 1}) RETURN size(p.l)", 0, &count) && count == ITEMS);
    CN_CHECK(row_int(conn, "MATCH (p:P) WHERE p.l[199] = 'item-00199' AND p.m.k099 = 'v0000099' RETURN count(*)", 0,
                     &count) &&
             count == 1);
    CN_CHECK(row_int(conn, "MATCH (p:P {id: 1}) RETURN size(keys(p.m))", 0, &count) && count == ITEMS / 2);
    CN_CHECK(row_int(conn, "MATCH ()-[r:R]->() RETURN r.l[0] + r.l[199] + size(r.l)", 0, &count) &&
             count == 100000 + 100199 + ITEMS);
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database) && cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(path));
}
