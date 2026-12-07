/* Handle ownership over the real engine: a handle closed under its parent, closed twice, closed from two threads,
 * cancelled during a batch and during a large sort, and an Arrow struct released before and after its stream. Each
 * case ends with no open handle and no result or statement bytes. */
#include "engine_test.h"

#include <stdatomic.h>

#include "cn_arrow_abi.h"
#include "constellation_arrow.h"

/* With repeat, cancels every 5 ms until stop: a cancel reaches only a call that runs. */
struct cancel_job {
    cn_conn conn;
    uint32_t delay_ms;
    bool repeat;
    _Atomic bool stop;
    cn_status status;
};

struct closer {
    cn_result result;
    cn_stmt stmt;
    cn_status result_status, stmt_status;
};

/* Every handle except the database and the connection is closed, and no result or statement bytes remain. */
static bool settled(cn_db database)
{
    uint32_t counts[CN_KINDS];
    if (cn_db_open_handles(database, counts, CN_KINDS) != CN_OK) return false;
    for (uint32_t kind = CN_KIND_STMT; kind < CN_KINDS; kind++)
        if (counts[kind] != 0) return false;
    struct cn_memory_stats stats = {.struct_size = sizeof stats};
    if (cn_memory_stats(database, &stats) != CN_OK) return false;
    return stats.result_bytes == 0 && stats.statement_bytes == 0;
}

static DWORD WINAPI cancel_later(LPVOID ctx)
{
    struct cancel_job *job = ctx;
    if (job->delay_ms != 0) Sleep(job->delay_ms);
    do {
        job->status = cn_cancel(job->conn);
        if (job->repeat) Sleep(5);
    } while (job->repeat && !atomic_load(&job->stop) && job->status == CN_OK);
    return 0;
}

static DWORD WINAPI close_pair(LPVOID ctx)
{
    struct closer *c = ctx;
    c->result_status = cn_result_close(c->result);
    c->stmt_status = cn_stmt_close(c->stmt);
    return 0;
}

/* Of two closes of one handle, exactly one succeeds and the other reports a closed handle. */
static bool one_ok(cn_status a, cn_status b)
{
    bool a_ok = a == CN_OK, b_ok = b == CN_OK;
    return a_ok != b_ok && (a_ok || a == CN_ERR_HANDLE_CLOSED) && (b_ok || b == CN_ERR_HANDLE_CLOSED);
}

static bool arrow_first(cn_result result, struct ArrowArrayStream *stream, struct ArrowSchema *schema,
                        struct ArrowArray *array)
{
    cn_arrow_options options = {.struct_size = sizeof options, .large_values = CN_ARROW_ERROR};
    return cn_result_arrow_stream(result, &options, stream, nullptr) == CN_OK &&
           stream->get_schema(stream, schema) == 0 && stream->get_next(stream, array) == 0 &&
           array->release != nullptr;
}

static void release_array(struct ArrowArray *array)
{
    if (array->release != nullptr) array->release(array);
}

static void release_schema(struct ArrowSchema *schema)
{
    if (schema->release != nullptr) schema->release(schema);
}

static void release_stream(struct ArrowArrayStream *stream)
{
    if (stream->release != nullptr) stream->release(stream);
}

/* One database runs the cases in order, each leaving it settled for the next. */
CN_TEST(x_api_ownership)
{
    char path[MAX_PATH];
    scratch_path(path, sizeof path, "ownership");
    cn_db database;
    cn_conn conn;
    CN_CHECK(db_open_at(path, &database) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);

    static const char wide[] = "UNWIND range(1, 5000) AS i RETURN i";
    static const char narrow[] = "UNWIND range(1, 5) AS i RETURN i";
    cn_stmt stmt;
    cn_result result;
    cn_batch batch;
    cn_batch later;

    // The statement closes under its live result and batch; the later calls report success or a closed handle.
    CN_CHECK(cn_prepare(conn, CN_LANG_OPENCYPHER, wide, strlen(wide), 0, &stmt, nullptr) == CN_OK);
    CN_CHECK(cn_execute(stmt, &result, nullptr) == CN_OK);
    CN_CHECK(cn_result_next(result, &batch, nullptr) == CN_OK);
    CN_CHECK(cn_stmt_close(stmt) == CN_OK);
    cn_status released = cn_batch_release(batch);
    cn_status closed = cn_result_close(result);
    CN_CHECK(released == CN_OK || released == CN_ERR_HANDLE_CLOSED);
    CN_CHECK(closed == CN_OK || closed == CN_ERR_HANDLE_CLOSED);
    CN_CHECK(settled(database));

    // The second close of each handle reports a closed handle.
    CN_CHECK(cn_prepare(conn, CN_LANG_OPENCYPHER, narrow, strlen(narrow), 0, &stmt, nullptr) == CN_OK);
    CN_CHECK(cn_execute(stmt, &result, nullptr) == CN_OK);
    CN_CHECK(cn_result_next(result, &batch, nullptr) == CN_OK);
    CN_CHECK(cn_batch_release(batch) == CN_OK);
    CN_CHECK(cn_batch_release(batch) == CN_ERR_HANDLE_CLOSED);
    CN_CHECK(cn_result_close(result) == CN_OK);
    CN_CHECK(cn_result_close(result) == CN_ERR_HANDLE_CLOSED);
    CN_CHECK(cn_stmt_close(stmt) == CN_OK);
    CN_CHECK(cn_stmt_close(stmt) == CN_ERR_HANDLE_CLOSED);
    CN_CHECK(settled(database));

    // Two threads close the same result and statement at once, 200 times: one close of each pair succeeds.
    for (uint32_t iteration = 0; iteration < 200; iteration++) {
        CN_CHECK(cn_prepare(conn, CN_LANG_OPENCYPHER, narrow, strlen(narrow), 0, &stmt, nullptr) == CN_OK);
        CN_CHECK(cn_execute(stmt, &result, nullptr) == CN_OK);
        struct closer pair[2] = {{.result = result, .stmt = stmt}, {.result = result, .stmt = stmt}};
        HANDLE threads[2];
        threads[0] = CreateThread(nullptr, 0, close_pair, &pair[0], 0, nullptr);
        threads[1] = CreateThread(nullptr, 0, close_pair, &pair[1], 0, nullptr);
        for (uint32_t t = 0; t < 2; t++) {
            if (threads[t] == nullptr) continue;
            WaitForSingleObject(threads[t], INFINITE);
            CloseHandle(threads[t]);
        }
        CN_CHECK(threads[0] != nullptr && threads[1] != nullptr);
        CN_CHECK(one_ok(pair[0].result_status, pair[1].result_status));
        CN_CHECK(one_ok(pair[0].stmt_status, pair[1].stmt_status));
        CN_CHECK(settled(database));
    }

    // A cancel from another thread while batches are read, one held: the reading ends with CN_ERR_CANCELLED. 10^10
    // rows never end on their own, and a cancel reaches only a call that runs, so the next calls keep going until it
    // lands.
    static const char cross[] = "UNWIND range(1, 100000) AS a UNWIND range(1, 100000) AS b RETURN a, b";
    CN_CHECK(cn_prepare(conn, CN_LANG_OPENCYPHER, cross, strlen(cross), 0, &stmt, nullptr) == CN_OK);
    CN_CHECK(cn_execute(stmt, &result, nullptr) == CN_OK);
    CN_CHECK(cn_result_next(result, &batch, nullptr) == CN_OK);
    struct cancel_job job = {.conn = conn, .delay_ms = 100u, .repeat = true};
    HANDLE worker = CreateThread(nullptr, 0, cancel_later, &job, 0, nullptr);
    CN_CHECK(worker != nullptr);
    cn_status read = CN_OK;
    while (read == CN_OK) {
        read = cn_result_next(result, &later, nullptr);
        if (read == CN_OK) CN_CHECK(cn_batch_release(later) == CN_OK);
    }
    atomic_store(&job.stop, true);
    WaitForSingleObject(worker, INFINITE);
    CloseHandle(worker);
    CN_CHECK(job.status == CN_OK);
    CN_CHECK(read == CN_ERR_CANCELLED);
    CN_CHECK(cn_batch_release(batch) == CN_OK);
    CN_CHECK(cn_result_close(result) == CN_OK);
    CN_CHECK(cn_stmt_close(stmt) == CN_OK);
    CN_CHECK(settled(database));

    // A cancel about 200 ms in lands on the large sort, which ends with CN_ERR_CANCELLED.
    static const char sort[] = "UNWIND range(1, 3000000) AS i RETURN i ORDER BY -i";
    CN_CHECK(cn_prepare(conn, CN_LANG_OPENCYPHER, sort, strlen(sort), 0, &stmt, nullptr) == CN_OK);
    struct cancel_job late = {.conn = conn, .delay_ms = 200u, .repeat = true};
    worker = CreateThread(nullptr, 0, cancel_later, &late, 0, nullptr);
    CN_CHECK(worker != nullptr);
    cn_status sorted = cn_execute(stmt, &result, nullptr);
    if (sorted == CN_OK) {
        sorted = cn_result_next(result, &later, nullptr);
        if (sorted == CN_OK) cn_batch_release(later);
        cn_result_close(result);
    }
    atomic_store(&late.stop, true);
    WaitForSingleObject(worker, INFINITE);
    CloseHandle(worker);
    CN_CHECK(late.status == CN_OK);
    CN_CHECK(sorted == CN_ERR_CANCELLED);
    CN_CHECK(cn_stmt_close(stmt) == CN_OK);
    CN_CHECK(settled(database));

    // The Arrow array and schema are released before the stream, which is released before the result closes.
    static const char rows[] = "UNWIND range(1, 3000) AS i RETURN i";
    struct ArrowArrayStream stream = {0};
    struct ArrowSchema schema = {0};
    struct ArrowArray array = {0};
    CN_CHECK(cn_prepare(conn, CN_LANG_OPENCYPHER, rows, strlen(rows), 0, &stmt, nullptr) == CN_OK);
    CN_CHECK(cn_execute(stmt, &result, nullptr) == CN_OK);
    CN_CHECK(arrow_first(result, &stream, &schema, &array));
    release_array(&array);
    release_schema(&schema);
    release_stream(&stream);
    CN_CHECK(cn_result_close(result) == CN_OK);
    CN_CHECK(cn_stmt_close(stmt) == CN_OK);
    CN_CHECK(settled(database));

    // The stream is released first; the array and schema are released after it.
    stream = (struct ArrowArrayStream){0};
    schema = (struct ArrowSchema){0};
    array = (struct ArrowArray){0};
    CN_CHECK(cn_prepare(conn, CN_LANG_OPENCYPHER, rows, strlen(rows), 0, &stmt, nullptr) == CN_OK);
    CN_CHECK(cn_execute(stmt, &result, nullptr) == CN_OK);
    CN_CHECK(arrow_first(result, &stream, &schema, &array));
    release_stream(&stream);
    release_array(&array);
    release_schema(&schema);
    CN_CHECK(cn_result_close(result) == CN_OK);
    CN_CHECK(cn_stmt_close(stmt) == CN_OK);
    CN_CHECK(settled(database));

    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database) && cn_close(database) == CN_OK);
    DeleteFileA(path);
}
