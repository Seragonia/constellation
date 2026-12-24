/* Host sources and sinks over the real engine: which thread runs each callback, and a load from several bound
 * sources. */
#include "engine_test.h"

#include "cn_arrow_abi.h"
#include "constellation_arrow.h"

#include <errno.h>

/* Bytes served in pieces of at most piece bytes, a failure once pos reaches fail_at, and the threads on which it was
 * called. */
struct text_source {
    const char *text;
    uint32_t len, pos, piece, calls, fail_at;
    uint64_t host;
    bool foreign;
};

static cn_status text_read(void *ctx, uint8_t *dst, uint32_t cap, uint32_t *n)
{
    struct text_source *src = ctx;
    src->calls++;
    if (cn_test_thread_self() != src->host) src->foreign = true;
    if (src->fail_at != 0 && src->pos >= src->fail_at) return CN_ERR_IO;
    uint32_t left = src->len - src->pos, take = left < src->piece ? left : src->piece;
    if (take > cap) take = cap;
    memcpy(dst, src->text + src->pos, take);
    src->pos += take;
    *n = take;
    return CN_OK;
}

/* A sink that counts its bytes and calls, and notes a call on a thread other than host. */
struct thread_sink {
    uint64_t bytes;
    uint32_t calls, finishes;
    uint64_t host;
    bool foreign;
};

static cn_status thread_sink_write(void *ctx, const uint8_t *src, uint32_t n)
{
    struct thread_sink *sink = ctx;
    (void)src;
    sink->calls++;
    sink->bytes += n;
    if (cn_test_thread_self() != sink->host) sink->foreign = true;
    return CN_OK;
}

static cn_status thread_sink_finish(void *ctx, uint32_t commit)
{
    struct thread_sink *sink = ctx;
    sink->finishes += commit == 1;
    if (cn_test_thread_self() != sink->host) sink->foreign = true;
    return CN_OK;
}

/* An Arrow stream of one schema and one array taken from an export. It records the threads of its callbacks. */
struct replay {
    struct ArrowSchema schema;
    struct ArrowArray array;
    bool given;
    uint32_t calls;
    uint64_t host;
    bool foreign;
};

static void replay_seen(struct replay *r)
{
    r->calls++;
    if (cn_test_thread_self() != r->host) r->foreign = true;
}

static int replay_schema(struct ArrowArrayStream *stream, struct ArrowSchema *out)
{
    struct replay *r = stream->private_data;
    replay_seen(r);
    if (r->schema.release == nullptr) return EINVAL;
    *out = r->schema;
    r->schema.release = nullptr;
    return 0;
}

static int replay_next(struct ArrowArrayStream *stream, struct ArrowArray *out)
{
    struct replay *r = stream->private_data;
    replay_seen(r);
    out->release = nullptr;
    if (r->given) return 0;
    *out = r->array;
    r->array.release = nullptr;
    r->given = true;
    return 0;
}

static const char *replay_error(struct ArrowArrayStream *stream)
{
    replay_seen(stream->private_data);
    return "none";
}

static void replay_release(struct ArrowArrayStream *stream)
{
    struct replay *r = stream->private_data;
    replay_seen(r);
    if (r->schema.release != nullptr) r->schema.release(&r->schema);
    if (r->array.release != nullptr) r->array.release(&r->array);
    stream->release = nullptr;
}

/* Export of text: schema and first array. */
static bool exported(cn_conn conn, const char *text, struct replay *out)
{
    cn_stmt stmt;
    cn_result result;
    struct ArrowArrayStream stream = {0};
    cn_arrow_options options = {.struct_size = sizeof options, .large_values = CN_ARROW_ERROR};
    *out = (struct replay){.host = cn_test_thread_self()};
    if (cn_prepare(conn, CN_LANG_OPENCYPHER, text, strlen(text), 0, &stmt, nullptr) != CN_OK) return false;
    bool ok = cn_execute(stmt, &result, nullptr) == CN_OK;
    if (!ok) return cn_stmt_close(stmt) == CN_OK && false;
    ok = cn_result_arrow_stream(result, &options, &stream, nullptr) == CN_OK &&
         stream.get_schema(&stream, &out->schema) == 0 && stream.get_next(&stream, &out->array) == 0 &&
         out->array.release != nullptr;
    if (stream.release != nullptr) stream.release(&stream);
    return cn_result_close(result) == CN_OK && cn_stmt_close(stmt) == CN_OK && ok;
}

/* The one integer in the one row of a statement. */
static int64_t count_of(cn_conn conn, const char *text)
{
    cn_stmt stmt;
    cn_result result;
    cn_batch batch;
    cn_value value;
    int64_t got = -1;
    if (cn_prepare(conn, CN_LANG_OPENCYPHER, text, strlen(text), 0, &stmt, nullptr) != CN_OK) return -1;
    if (cn_execute(stmt, &result, nullptr) == CN_OK) {
        if (cn_result_next(result, &batch, nullptr) == CN_OK) {
            if (cn_batch_value(batch, 0, 0, &value) == CN_OK && value.type == CN_TYPE_INT64) got = value.u.i64;
            cn_batch_release(batch);
        }
        cn_result_close(result);
    }
    cn_stmt_close(stmt);
    return got;
}

/* Runs a prepared COPY to its end. Returns the status of the first call that failed. */
static cn_status run_copy(cn_stmt stmt)
{
    cn_result result;
    cn_batch batch;
    cn_status status = cn_execute(stmt, &result, nullptr);
    if (status != CN_OK) return status;
    while ((status = cn_result_next(result, &batch, nullptr)) == CN_OK) cn_batch_release(batch);
    (void)cn_result_close(result);
    return status == CN_EOF ? CN_OK : status;
}

/* An Arrow source stream, a bound source and a bound sink each see every callback on the thread that called
 * cn_execute. */
CN_TEST(u_api_provider_thread)
{
    char path[CN_TEST_PATH];
    scratch_path(path, sizeof path, "provider_thread");
    cn_db database;
    cn_conn conn;
    CN_CHECK(db_open_at(path, &database) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);

    static struct replay replay;
    CN_CHECK(exported(conn, "UNWIND range(1, 5) AS id RETURN id", &replay));
    struct ArrowArrayStream stream = {.get_schema = replay_schema,
                                      .get_next = replay_next,
                                      .get_last_error = replay_error,
                                      .release = replay_release,
                                      .private_data = &replay};
    static const char arrow_text[] = "COPY A FROM $rows {format: 'arrow_c', key: 'id'}";
    cn_stmt stmt;
    CN_CHECK(cn_prepare(conn, CN_LANG_OPENCYPHER, arrow_text, strlen(arrow_text), 0, &stmt, nullptr) == CN_OK);
    CN_CHECK(cn_bind_arrow_source(stmt, "rows", 4, &stream) == CN_OK);
    CN_CHECK(run_copy(stmt) == CN_OK && cn_stmt_close(stmt) == CN_OK);
    CN_CHECK(count_of(conn, "MATCH (a:A) RETURN count(a)") == 5);
    CN_CHECK(replay.calls >= 3 && !replay.foreign);

    static const char people[] = "id\n1\n2\n3\n";
    struct text_source nodes = {.text = people, .len = sizeof people - 1, .piece = 3, .host = cn_test_thread_self()};
    cn_source source = {.struct_size = sizeof source, .read = text_read, .ctx = &nodes};
    static const char text[] = "COPY B FROM $people {key: 'id', header: true}";
    CN_CHECK(cn_prepare(conn, CN_LANG_OPENCYPHER, text, strlen(text), 0, &stmt, nullptr) == CN_OK);
    CN_CHECK(cn_bind_source(stmt, "people", 6, &source) == CN_OK);
    CN_CHECK(run_copy(stmt) == CN_OK && cn_stmt_close(stmt) == CN_OK);
    CN_CHECK(count_of(conn, "MATCH (b:B) RETURN count(b)") == 3);
    CN_CHECK(nodes.calls > 3 && !nodes.foreign);

    // 200,000 rows are some megabytes of CSV: the sink takes them in several slabs.
    struct thread_sink out = {.host = cn_test_thread_self()};
    cn_sink sink = {.struct_size = sizeof sink, .write = thread_sink_write, .finish = thread_sink_finish, .ctx = &out};
    static const char export_text[] = "COPY (UNWIND range(1, 200000) AS i RETURN i, 'row' + toString(i) AS s) TO $out";
    CN_CHECK(cn_prepare(conn, CN_LANG_OPENCYPHER, export_text, strlen(export_text), 0, &stmt, nullptr) == CN_OK);
    CN_CHECK(cn_bind_sink(stmt, "out", 3, &sink) == CN_OK);
    CN_CHECK(run_copy(stmt) == CN_OK && cn_stmt_close(stmt) == CN_OK);
    CN_CHECK(out.calls > 3 && out.bytes > 2000000 && out.finishes == 1 && !out.foreign);

    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database) && cn_close(database) == CN_OK);
    cn_test_remove(path);
}

/* Two node sources and one relationship source load from host callbacks, all on the calling thread. A failing source
 * fails the load and leaves the graph empty. */
CN_TEST(u_api_bind_source)
{
    static const char people[] = "id,name\n1,Ann\n2,Bob\n";
    static const char cities[] = "id,name\n10,Oslo\n20,Rome\n30,Lima\n";
    static const char lives[] = "src,dst\n1,10\n2,30\n";
    static const char text[] = "COPY Person FROM $people {key: 'id', header: true}, "
                               "City FROM $cities {key: 'id', header: true}, "
                               "LIVES_IN FROM [$lives] {from: 'src', to: 'dst', from_label: 'Person', "
                               "to_label: 'City', header: true}";
    const uint64_t host = cn_test_thread_self();
    struct text_source sources[3] = {
        {.text = people, .len = sizeof people - 1, .piece = 4, .host = host},
        {.text = cities, .len = sizeof cities - 1, .piece = 5, .host = host},
        {.text = lives, .len = sizeof lives - 1, .piece = 6, .host = host},
    };
    static const char *const names[3] = {"people", "cities", "lives"};
    char path[CN_TEST_PATH];
    scratch_path(path, sizeof path, "bind_source");
    cn_db database;
    cn_conn conn;
    cn_stmt stmt;
    CN_CHECK(db_open_at(path, &database) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(cn_prepare(conn, CN_LANG_OPENCYPHER, text, strlen(text), 0, &stmt, nullptr) == CN_OK);
    cn_source bound[3];
    for (uint32_t i = 0; i < 3; i++) {
        bound[i] = (cn_source){.struct_size = sizeof bound[i], .read = text_read, .ctx = &sources[i]};
        CN_CHECK(cn_bind_source(stmt, names[i], strlen(names[i]), &bound[i]) == CN_OK);
    }
    CN_CHECK(run_copy(stmt) == CN_OK && cn_stmt_close(stmt) == CN_OK);
    for (uint32_t i = 0; i < 3; i++) CN_CHECK(sources[i].pos == sources[i].len && !sources[i].foreign);
    CN_CHECK(count_of(conn, "MATCH (p:Person) RETURN count(p)") == 2);
    CN_CHECK(count_of(conn, "MATCH (c:City) RETURN count(c)") == 3);
    CN_CHECK(count_of(conn, "MATCH (:Person {name: 'Bob'})-[:LIVES_IN]->(c:City) RETURN c.id") == 30);
    CN_CHECK(cn_disconnect(conn) == CN_OK && cn_close(database) == CN_OK);
    cn_test_remove(path);

    // The second node source fails midway: the COPY fails with its status and loads nothing.
    scratch_path(path, sizeof path, "bind_source_fail");
    CN_CHECK(db_open_at(path, &database) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(cn_prepare(conn, CN_LANG_OPENCYPHER, text, strlen(text), 0, &stmt, nullptr) == CN_OK);
    for (uint32_t i = 0; i < 3; i++) {
        sources[i].pos = sources[i].calls = 0;
        sources[i].fail_at = i == 1 ? 12 : 0;
        CN_CHECK(cn_bind_source(stmt, names[i], strlen(names[i]), &bound[i]) == CN_OK);
    }
    CN_CHECK(run_copy(stmt) == CN_ERR_IO && cn_stmt_close(stmt) == CN_OK);
    for (uint32_t i = 0; i < 3; i++) CN_CHECK(!sources[i].foreign);
    CN_CHECK(count_of(conn, "MATCH (n) RETURN count(n)") == 0);
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database) && cn_close(database) == CN_OK);
    cn_test_remove(path);
}
