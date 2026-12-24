/* Handle ownership over the real engine: a handle closed under its parent, closed twice, closed from two threads,
 * cancelled during a batch and during a large sort, and an Arrow struct released before and after its stream. Each
 * case ends with no open handle, no result bytes and the statement bytes of the database and connection alone. */
#include "engine_test.h"

#include <stdatomic.h>
#ifdef _WIN32
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>
#endif

#include "cn_arrow_abi.h"
#include "constellation_arrow.h"

/* Once a call runs on the connection, cancels every 5 ms until stop: a cancel reaches only a call that runs. */
struct cancel_job {
    cn_conn conn;
    _Atomic bool stop;
    cn_status status;
};

struct closer {
    cn_result result;
    cn_stmt stmt;
    cn_status result_status, stmt_status;
};

/* The statement bytes of the open database and connection alone, to which every case returns. */
static uint64_t base_statement_bytes;

/* Every handle except the database and the connection is closed, no result bytes remain, and the statement bytes are
 * back to the base. */
static bool settled(cn_db database)
{
    uint32_t counts[CN_KINDS];
    if (cn_db_open_handles(database, counts, CN_KINDS) != CN_OK) return false;
    for (uint32_t kind = CN_KIND_STMT; kind < CN_KINDS; kind++)
        if (counts[kind] != 0) return false;
    struct cn_memory_stats stats = {.struct_size = sizeof stats};
    if (cn_memory_stats(database, &stats) != CN_OK) return false;
    return stats.result_bytes == 0 && stats.statement_bytes == base_statement_bytes;
}

static int cancel_later(void *ctx)
{
    struct cancel_job *job = ctx;
    struct cn_progress progress = {.struct_size = sizeof progress};
    while ((job->status = cn_progress(job->conn, &progress)) == CN_OK && progress.state == CN_PROGRESS_IDLE &&
           !atomic_load(&job->stop))
        cn_test_yield();
    while (job->status == CN_OK && !atomic_load(&job->stop)) {
        job->status = cn_cancel(job->conn);
        cn_test_sleep(5);
    }
    return 0;
}

static int close_pair(void *ctx)
{
    struct closer *c = ctx;
    c->result_status = cn_result_close(c->result);
    c->stmt_status = cn_stmt_close(c->stmt);
    return 0;
}

static bool arrow_first(cn_result result, struct ArrowArrayStream *stream, struct ArrowSchema *schema,
                        struct ArrowArray *array)
{
    cn_arrow_options options = {.struct_size = sizeof options, .large_values = CN_ARROW_ERROR};
    return cn_result_arrow_stream(result, &options, stream, nullptr) == CN_OK &&
           stream->get_schema(stream, schema) == 0 && stream->get_next(stream, array) == 0 && array->release != nullptr;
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

/* One database runs the cases in order, and each leaves it settled for the next. */
CN_TEST(x_api_ownership)
{
    char path[CN_TEST_PATH];
    scratch_path(path, sizeof path, "ownership");
    cn_db database;
    cn_conn conn;
    CN_CHECK(db_open_at(path, &database) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    struct cn_memory_stats base = {.struct_size = sizeof base};
    CN_CHECK(maint_ended(database) && cn_memory_stats(database, &base) == CN_OK);
    base_statement_bytes = base.statement_bytes;

    static const char wide[] = "UNWIND range(1, 5000) AS i RETURN i";
    static const char narrow[] = "UNWIND range(1, 5) AS i RETURN i";
    cn_stmt stmt;
    cn_result result;
    cn_batch batch;
    cn_batch later;

    // The statement closes under its live result and batch, and their later release and close succeed.
    CN_CHECK(cn_prepare(conn, CN_LANG_OPENCYPHER, wide, strlen(wide), 0, &stmt, nullptr) == CN_OK);
    CN_CHECK(cn_execute(stmt, &result, nullptr) == CN_OK);
    CN_CHECK(cn_result_next(result, &batch, nullptr) == CN_OK);
    CN_CHECK(cn_stmt_close(stmt) == CN_OK);
    cn_status released = cn_batch_release(batch);
    cn_status closed = cn_result_close(result);
    CN_CHECK(released == CN_OK && closed == CN_OK);
    CN_CHECK(settled(database));

    // Closing is idempotent: the second close of each handle also succeeds.
    CN_CHECK(cn_prepare(conn, CN_LANG_OPENCYPHER, narrow, strlen(narrow), 0, &stmt, nullptr) == CN_OK);
    CN_CHECK(cn_execute(stmt, &result, nullptr) == CN_OK);
    CN_CHECK(cn_result_next(result, &batch, nullptr) == CN_OK);
    CN_CHECK(cn_batch_release(batch) == CN_OK);
    CN_CHECK(cn_batch_release(batch) == CN_OK);
    CN_CHECK(cn_result_close(result) == CN_OK);
    CN_CHECK(cn_result_close(result) == CN_OK);
    CN_CHECK(cn_stmt_close(stmt) == CN_OK);
    CN_CHECK(cn_stmt_close(stmt) == CN_OK);
    CN_CHECK(settled(database));

    // Two threads close the same result and statement at once, 200 times: every close succeeds.
    for (uint32_t iteration = 0; iteration < 200; iteration++) {
        CN_CHECK(cn_prepare(conn, CN_LANG_OPENCYPHER, narrow, strlen(narrow), 0, &stmt, nullptr) == CN_OK);
        CN_CHECK(cn_execute(stmt, &result, nullptr) == CN_OK);
        struct closer pair[2] = {{.result = result, .stmt = stmt}, {.result = result, .stmt = stmt}};
        cn_test_thread *threads[2];
        threads[0] = cn_test_thread_start(close_pair, &pair[0]);
        threads[1] = cn_test_thread_start(close_pair, &pair[1]);
        for (uint32_t t = 0; t < 2; t++)
            if (threads[t] != nullptr) cn_test_thread_wait(threads[t], UINT32_MAX, nullptr);
        CN_CHECK(threads[0] != nullptr && threads[1] != nullptr);
        CN_CHECK(pair[0].result_status == CN_OK && pair[1].result_status == CN_OK);
        CN_CHECK(pair[0].stmt_status == CN_OK && pair[1].stmt_status == CN_OK);
        CN_CHECK(settled(database));
    }

    // A cancel from another thread while batches are read, with one held: the reading ends with CN_ERR_CANCELLED. 10^10
    // rows never end on their own, and a cancel reaches only a call that is running, so the next calls continue until
    // it lands.
    static const char cross[] = "UNWIND range(1, 100000) AS a UNWIND range(1, 100000) AS b RETURN a, b";
    CN_CHECK(cn_prepare(conn, CN_LANG_OPENCYPHER, cross, strlen(cross), 0, &stmt, nullptr) == CN_OK);
    CN_CHECK(cn_execute(stmt, &result, nullptr) == CN_OK);
    CN_CHECK(cn_result_next(result, &batch, nullptr) == CN_OK);
    struct cancel_job job = {.conn = conn};
    cn_test_thread *worker = cn_test_thread_start(cancel_later, &job);
    CN_CHECK(worker != nullptr);
    cn_status read = CN_OK;
    while (read == CN_OK) {
        read = cn_result_next(result, &later, nullptr);
        if (read == CN_OK) CN_CHECK(cn_batch_release(later) == CN_OK);
    }
    atomic_store(&job.stop, true);
    cn_test_thread_wait(worker, UINT32_MAX, nullptr);
    CN_CHECK(job.status == CN_OK);
    CN_CHECK(read == CN_ERR_CANCELLED);
    CN_CHECK(cn_batch_release(batch) == CN_OK);
    CN_CHECK(cn_result_close(result) == CN_OK);
    CN_CHECK(cn_stmt_close(stmt) == CN_OK);
    CN_CHECK(settled(database));

    // A cancel once the large sort runs ends it with CN_ERR_CANCELLED.
    static const char sort[] = "UNWIND range(1, 3000000) AS i RETURN i ORDER BY -i";
    CN_CHECK(cn_prepare(conn, CN_LANG_OPENCYPHER, sort, strlen(sort), 0, &stmt, nullptr) == CN_OK);
    struct cancel_job late = {.conn = conn};
    worker = cn_test_thread_start(cancel_later, &late);
    CN_CHECK(worker != nullptr);
    cn_status sorted = cn_execute(stmt, &result, nullptr);
    if (sorted == CN_OK) {
        sorted = cn_result_next(result, &later, nullptr);
        if (sorted == CN_OK) cn_batch_release(later);
        cn_result_close(result);
    }
    atomic_store(&late.stop, true);
    cn_test_thread_wait(worker, UINT32_MAX, nullptr);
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

    // The stream is released first, and the array and schema after it.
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
    cn_test_remove(path);
}

CN_TEST(u_api_close_releases_file)
{
    char path[CN_TEST_PATH];
    scratch_path(path, sizeof path, "release");
    cn_db db;
    cn_conn conn;
    cn_stmt stmt;
    cn_result result;
    cn_batch batch;
    cn_value value;
    CN_CHECK(db_open_at(path, &db) == CN_OK && cn_connect(db, &conn, nullptr) == CN_OK);
    CN_CHECK(cn_prepare(conn, CN_LANG_OPENCYPHER, "RETURN 1", 8, 0, &stmt, nullptr) == CN_OK);
    CN_CHECK(cn_execute(stmt, &result, nullptr) == CN_OK && cn_result_next(result, &batch, nullptr) == CN_OK);
    CN_CHECK(cn_close(db) == CN_OK);
    // Nothing of the engine holds the file: an exclusive open, on POSIX an exclusive lock, succeeds.
#ifdef _WIN32
    HANDLE file = CreateFileA(path, GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
    CN_CHECK(file != INVALID_HANDLE_VALUE && CloseHandle(file));
#else
    int file = open(path, O_RDWR | O_CLOEXEC);
    CN_CHECK(file >= 0);
    const bool locked = flock(file, LOCK_EX | LOCK_NB) == 0;
    CN_CHECK(close(file) == 0 && locked);
#endif
    CN_CHECK(cn_batch_value(batch, 0, 0, &value) == CN_ERR_HANDLE_CLOSED);
    CN_CHECK(cn_batch_release(batch) == CN_OK && cn_result_close(result) == CN_OK);
    CN_CHECK(cn_stmt_close(stmt) == CN_OK && cn_disconnect(conn) == CN_OK && cn_test_remove(path));
}
