/* Statements that wait for a memory grant: what they get once served, and how long they wait. */
#include "engine_test.h"

#include <stdatomic.h>

struct runner {
    cn_conn conn;
    cn_stmt stmt; /* prepared by the main thread, or zero: the thread prepares text */
    const char *text;
    cn_status status;
};

static int run_one(void *arg)
{
    struct runner *r = arg;
    if (r->stmt.v == 0) {
        r->status = exec_text(r->conn, r->text);
        return 0;
    }
    cn_result result;
    cn_batch batch;
    r->status = cn_execute(r->stmt, &result, nullptr);
    if (r->status != CN_OK) return 0;
    while ((r->status = cn_result_next(result, &batch, nullptr)) == CN_OK) cn_batch_release(batch);
    if (r->status == CN_EOF) r->status = CN_OK;
    if (cn_result_close(result) != CN_OK && r->status == CN_OK) r->status = CN_ERR_INTERNAL;
    return 0;
}

/* Waits until conn is in state; false when the thread ended first. */
static bool wait_state(cn_conn conn, uint32_t state, cn_test_thread *thread)
{
    struct cn_progress progress = {.struct_size = sizeof progress};
    while (cn_progress(conn, &progress) == CN_OK && progress.state != state)
        if (cn_test_thread_wait(thread, 1, nullptr)) return false;
    return true;
}

/* Waits until a statement queues for its grant; false when the thread ended first. */
static bool wait_queued(cn_db database, cn_test_thread *thread)
{
    struct cn_memory_stats stats = {.struct_size = sizeof stats};
    while (cn_memory_stats(database, &stats) == CN_OK && stats.admissions_waiting == 0)
        if (cn_test_thread_wait(thread, 1, nullptr)) return false;
    return true;
}

/* Near the smallest limit a long count holds the whole statement memory; a DETACH DELETE queued behind it is served
 * with the minimum grant once the count is cancelled, and that grant runs its scan stage below an Eager cut. */
CN_TEST(u_api_engine_min_grant_runs)
{
    char path[CN_TEST_PATH];
    cn_db database;
    struct runner count = {.text = "UNWIND range(1, 4000000000) AS i RETURN count(*)"};
    struct runner del = {0};
    static const char del_text[] = "MATCH (n:R) WHERE n.k >= 2 AND n.k < 5 DETACH DELETE n";
    scratch_path(path, sizeof path, "min_grant_runs");
    cn_open_options options = {.flags = CN_OPEN_ALLOW_UNVERIFIED_FS,
                               .struct_size = sizeof options,
                               .busy_timeout_ms = UINT32_MAX,
                               .memory_limit = api_minimum_memory(1),
                               .threads = 1};
    CN_CHECK(options.memory_limit != 0);
    // A few slabs above the smallest limit, which keeps room for one prepared statement only.
    options.memory_limit += 4 * 65536;
    CN_CHECK(cn_open(path, strlen(path), &options, &database, nullptr) == CN_OK);
    CN_CHECK(cn_connect(database, &count.conn, nullptr) == CN_OK && cn_connect(database, &del.conn, nullptr) == CN_OK);
    CN_CHECK(exec_text(del.conn, "UNWIND range(1, 10) AS i CREATE (:R {k: i})") == CN_OK);
    CN_CHECK(cn_prepare(del.conn, CN_LANG_OPENCYPHER, del_text, strlen(del_text), 0, &del.stmt, nullptr) == CN_OK);

    cn_test_thread *counting = cn_test_thread_start(run_one, &count);
    CN_CHECK(counting != nullptr);
    CN_CHECK(wait_state(count.conn, CN_PROGRESS_RUNNING, counting));
    cn_test_thread *deleting = cn_test_thread_start(run_one, &del);
    CN_CHECK(deleting != nullptr);
    CN_CHECK(wait_queued(database, deleting));
    CN_CHECK(cn_cancel(count.conn) == CN_OK);
    CN_CHECK(cn_test_thread_wait(counting, UINT32_MAX, nullptr));
    CN_CHECK(cn_test_thread_wait(deleting, UINT32_MAX, nullptr));
    CN_CHECK(count.status == CN_ERR_CANCELLED);
    CN_CHECK(del.status == CN_OK);
    CN_CHECK(query_i64(del.conn, "MATCH (n:R) RETURN count(n)") == 7);

    CN_CHECK(cn_stmt_close(del.stmt) == CN_OK && cn_disconnect(del.conn) == CN_OK &&
             cn_disconnect(count.conn) == CN_OK);
    CN_CHECK(all_closed(database) && cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(path));
}

/* One thread keeps results open and unread until the next statement cannot be served even though all of them are
 * parked: that statement ends with CN_ERR_BUSY instead of waiting for results only this thread could close; once
 * results close, the next statement runs. */
CN_TEST(u_api_engine_held_results_busy)
{
    enum : uint32_t { HELD_MAX = 256 };
    static const char text[] = "UNWIND range(1, 1000000) AS i RETURN i";
    char path[CN_TEST_PATH];
    cn_db database;
    cn_conn conn;
    static cn_stmt stmts[HELD_MAX];
    static cn_result results[HELD_MAX];
    cn_batch batch;
    cn_error error;
    scratch_path(path, sizeof path, "held_results_busy");
    cn_open_options options = {.flags = CN_OPEN_ALLOW_UNVERIFIED_FS,
                               .struct_size = sizeof options,
                               .busy_timeout_ms = 200,
                               .memory_limit = 64ull << 20,
                               .threads = 1};
    CN_CHECK(cn_open(path, strlen(path), &options, &database, nullptr) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    uint32_t held = 0;
    cn_status status = CN_OK;
    for (; held < HELD_MAX; held++) {
        status = cn_prepare(conn, CN_LANG_OPENCYPHER, text, strlen(text), 0, &stmts[held], &error);
        if (status != CN_OK) break;
        status = cn_execute(stmts[held], &results[held], &error);
        if (status != CN_OK) {
            CN_CHECK(cn_stmt_close(stmts[held]) == CN_OK);
            break;
        }
        CN_CHECK(cn_result_next(results[held], &batch, nullptr) == CN_OK && cn_batch_release(batch) == CN_OK);
    }
    CN_CHECK(held > 0 && held < HELD_MAX);
    CN_CHECK(status == CN_ERR_BUSY);
    CN_CHECK(strstr(cn_error_message(&error), "read or close their results") != nullptr);
    for (uint32_t i = 0; i <= held / 2; i++) CN_CHECK(cn_result_close(results[i]) == CN_OK);
    CN_CHECK(exec_text(conn, text) == CN_OK);
    for (uint32_t i = held / 2 + 1; i < held; i++) CN_CHECK(cn_result_close(results[i]) == CN_OK);
    for (uint32_t i = 0; i < held; i++) CN_CHECK(cn_stmt_close(stmts[i]) == CN_OK);
    CN_CHECK(cn_disconnect(conn) == CN_OK);
    CN_CHECK(all_closed(database) && cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(path));
}

/* A cursor over the integers 1 to CURSOR_ROWS, in order or, through a sort, from the last. */
enum : uint32_t { CURSOR_ROWS = 300000 };
struct cursor {
    cn_conn conn;
    cn_stmt stmt;
    cn_result result;
    uint32_t at;
    bool sorted;
};

static cn_status cursor_start(struct cursor *cur)
{
    static const char *const text[] = {"UNWIND range(1, 300000) AS i RETURN i",
                                       "UNWIND range(1, 300000) AS i RETURN i ORDER BY -i"};
    const char *const chosen = text[cur->sorted];
    cur->at = 0;
    cn_status status = cn_prepare(cur->conn, CN_LANG_OPENCYPHER, chosen, strlen(chosen), 0, &cur->stmt, nullptr);
    if (status != CN_OK) return status;
    status = cn_execute(cur->stmt, &cur->result, nullptr);
    if (status != CN_OK) (void)cn_stmt_close(cur->stmt);
    return status;
}

static bool cursor_open(struct cursor *cur)
{
    return cursor_start(cur) == CN_OK;
}

static cn_status cursor_next(struct cursor *cur, cn_batch *batch)
{
    uint32_t rows = 0;
    const cn_status status = cn_result_next(cur->result, batch, nullptr);
    if (status != CN_OK) return status;
    if (cn_batch_rows(*batch, &rows) != CN_OK) return CN_ERR_INTERNAL;
    for (uint32_t i = 0; i < rows; i++, cur->at++) {
        cn_value value;
        const int64_t want = cur->sorted ? CURSOR_ROWS - cur->at : cur->at + 1;
        if (cn_batch_value(*batch, 0, i, &value) != CN_OK || value.type != CN_TYPE_INT64 || value.u.i64 != want)
            return CN_ERR_INTERNAL;
    }
    return CN_OK;
}

static bool cursor_rest(struct cursor *cur)
{
    cn_batch batch;
    cn_status status;
    while ((status = cursor_next(cur, &batch)) == CN_OK) cn_batch_release(batch);
    return status == CN_EOF && cur->at == CURSOR_ROWS;
}

static bool cursor_close(const struct cursor *cur)
{
    return cn_result_close(cur->result) == CN_OK && cn_stmt_close(cur->stmt) == CN_OK;
}

/* One host thread opens a cursor, which leaves too little memory for a second grant, holds two batches, stops reading
 * and runs a second statement: with no busy timeout, only the parked cursor can serve it. Then the cursor goes on where
 * it was, or closes parked. */
CN_TEST(s_mem_idle_cursor)
{
    char path[CN_TEST_PATH];
    cn_db database;
    struct cursor cur = {0};
    cn_batch held[2];
    scratch_path(path, sizeof path, "idle_cursor");
    CN_CHECK(one_grant_open(path, 1, &database) == CN_OK && cn_connect(database, &cur.conn, nullptr) == CN_OK);
    for (uint32_t round = 0; round < 4; round++) {
        cur.sorted = (round & 1) != 0;
        CN_CHECK(cursor_open(&cur));
        CN_CHECK(cursor_next(&cur, &held[0]) == CN_OK && cursor_next(&cur, &held[1]) == CN_OK);
        CN_CHECK(query_i64(cur.conn, "UNWIND range(1, 1000) AS i RETURN sum(i)") == 500500);
        CN_CHECK(query_i64(cur.conn, "RETURN 7") == 7);
        CN_CHECK(cn_batch_release(held[0]) == CN_OK && cn_batch_release(held[1]) == CN_OK);
        if (round < 2) CN_CHECK(cursor_rest(&cur));
        CN_CHECK(cursor_close(&cur));
    }
    CN_CHECK(cn_disconnect(cur.conn) == CN_OK && all_closed(database) && cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(path));
}

/* At the smallest limit, with no busy timeout, one connection opens cursors until the parked ones hold the memory of
 * the next: that one ends with CN_ERR_BUSY, since only this connection could give the memory back, and every cursor
 * still gives all its rows. Batches the host holds keep more memory, until it releases them. */
CN_TEST(u_api_engine_own_cursors_busy)
{
    enum : uint32_t { CURSORS = 16 };
    char path[CN_TEST_PATH];
    cn_db database;
    cn_conn conn;
    scratch_path(path, sizeof path, "own_cursors_busy");
    cn_open_options options = {.flags = CN_OPEN_ALLOW_UNVERIFIED_FS,
                               .struct_size = sizeof options,
                               .busy_timeout_ms = UINT32_MAX,
                               .memory_limit = api_minimum_memory(1),
                               .threads = 1};
    CN_CHECK(cn_open(path, strlen(path), &options, &database, nullptr) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    for (uint32_t round = 0; round < 2; round++) {
        struct cursor cur[CURSORS] = {0};
        cn_batch batch[CURSORS];
        cn_status status = CN_OK;
        uint32_t held = 0;
        for (; held < CURSORS; held++) {
            cur[held].conn = conn;
            if ((status = cursor_start(&cur[held])) != CN_OK) break;
            CN_CHECK(cursor_next(&cur[held], &batch[held]) == CN_OK);
            if (round == 0) CN_CHECK(cn_batch_release(batch[held]) == CN_OK);
        }
        CN_CHECK(status == CN_ERR_BUSY && held < CURSORS && held >= (round == 0 ? 3 : 1));
        for (uint32_t i = 0; round == 1 && i < held; i++) CN_CHECK(cn_batch_release(batch[i]) == CN_OK);
        if (round == 1) CN_CHECK(query_i64(conn, "UNWIND range(1, 1000) AS i RETURN sum(i)") == 500500);
        for (uint32_t i = 0; i < held; i++) CN_CHECK(cursor_rest(&cur[i]) && cursor_close(&cur[i]));
    }
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database) && cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(path));
}

static int read_rest(void *arg)
{
    struct cursor *cur = arg;
    return cursor_rest(cur) ? 0 : 1;
}

/* Two open cursors, with memory for the grant of one, read to their ends on two threads: the one that has to wait to go
 * on is served once the other is parked or closed, and neither holds up the other for good. */
CN_TEST(u_api_engine_two_parked_cursors)
{
    char path[CN_TEST_PATH];
    cn_db database;
    static struct cursor first, second;
    cn_batch batch;
    int failed_rows = 1;
    scratch_path(path, sizeof path, "two_parked_cursors");
    CN_CHECK(one_grant_open(path, 2, &database) == CN_OK);
    CN_CHECK(cn_connect(database, &first.conn, nullptr) == CN_OK);
    CN_CHECK(cn_connect(database, &second.conn, nullptr) == CN_OK);
    CN_CHECK(cursor_open(&first) && cursor_next(&first, &batch) == CN_OK && cn_batch_release(batch) == CN_OK);
    CN_CHECK(cursor_open(&second) && cursor_next(&second, &batch) == CN_OK && cn_batch_release(batch) == CN_OK);
    cn_test_thread *thread = cn_test_thread_start(read_rest, &first);
    CN_CHECK(thread != nullptr);
    CN_CHECK(cursor_rest(&second) && cursor_close(&second));
    CN_CHECK(cn_test_thread_wait(thread, UINT32_MAX, &failed_rows) && failed_rows == 0 && cursor_close(&first));
    CN_CHECK(cn_disconnect(first.conn) == CN_OK && cn_disconnect(second.conn) == CN_OK);
    CN_CHECK(all_closed(database) && cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(path));
}

struct reading {
    struct cursor cur;
    bool ok;
    _Atomic bool ended;
};

static int read_cursors(void *arg)
{
    struct reading *r = arg;
    r->ok = true;
    for (uint32_t i = 0; r->ok && i < 8; i++) {
        r->cur.sorted = (i & 1) != 0;
        r->ok = cursor_open(&r->cur);
        cn_batch batch;
        for (uint32_t n = 0; r->ok && i % 4 >= 2 && n < 3; n++)
            r->ok = cursor_next(&r->cur, &batch) == CN_OK && cn_batch_release(batch) == CN_OK;
        if (r->ok && i % 4 < 2) r->ok = cursor_rest(&r->cur);
        r->ok = r->ok && cursor_close(&r->cur);
    }
    atomic_store(&r->ended, true);
    return 0;
}

/* A thread reads cursors to their end or closes them early while another runs statements that park them: each side ends
 * with its own answers. */
CN_TEST(u_api_engine_park_races)
{
    char path[CN_TEST_PATH];
    cn_db database;
    cn_conn conn;
    static struct reading reading;
    scratch_path(path, sizeof path, "park_races");
    CN_CHECK(one_grant_open(path, 2, &database) == CN_OK && cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(cn_connect(database, &reading.cur.conn, nullptr) == CN_OK);
    cn_test_thread *thread = cn_test_thread_start(read_cursors, &reading);
    CN_CHECK(thread != nullptr);
    while (!atomic_load(&reading.ended))
        CN_CHECK(query_i64(conn, "UNWIND range(1, 1000) AS i RETURN sum(i)") == 500500);
    CN_CHECK(cn_test_thread_wait(thread, UINT32_MAX, nullptr) && reading.ok);
    CN_CHECK(cn_disconnect(reading.cur.conn) == CN_OK && cn_disconnect(conn) == CN_OK);
    CN_CHECK(all_closed(database) && cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(path));
}

/* While a statement waits in the admission queue behind one that runs, another connection prepares a statement: the
 * prepare waits behind the queue rather than failing, and both run once the holder ends. */
CN_TEST(u_api_engine_prepare_behind_queue)
{
    char path[CN_TEST_PATH];
    cn_db database;
    static struct holder holder;
    struct runner queued = {.text = "RETURN 1"}, late = {.text = "RETURN 1"};
    scratch_path(path, sizeof path, "prepare_behind_queue");
    CN_CHECK(one_grant_open(path, 2, &database) == CN_OK);
    CN_CHECK(cn_connect(database, &queued.conn, nullptr) == CN_OK &&
             cn_connect(database, &late.conn, nullptr) == CN_OK);
    CN_CHECK(cn_prepare(queued.conn, CN_LANG_OPENCYPHER, queued.text, strlen(queued.text), 0, &queued.stmt, nullptr) ==
             CN_OK);
    CN_CHECK(holder_start(database, &holder));
    cn_test_thread *queueing = cn_test_thread_start(run_one, &queued);
    CN_CHECK(queueing != nullptr);
    CN_CHECK(wait_queued(database, queueing));
    cn_test_thread *preparing = cn_test_thread_start(run_one, &late);
    CN_CHECK(preparing != nullptr);
    CN_CHECK(wait_state(late.conn, CN_PROGRESS_COMPILING, preparing));
    CN_CHECK(holder_end(&holder));
    CN_CHECK(cn_test_thread_wait(queueing, UINT32_MAX, nullptr));
    CN_CHECK(cn_test_thread_wait(preparing, UINT32_MAX, nullptr));
    CN_CHECK(queued.status == CN_OK && late.status == CN_OK);
    CN_CHECK(cn_stmt_close(queued.stmt) == CN_OK);
    CN_CHECK(cn_disconnect(queued.conn) == CN_OK && cn_disconnect(late.conn) == CN_OK);
    CN_CHECK(all_closed(database) && cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(path));
}

/* A sort whose result stays open holds the statement memory; a statement prepared on another connection asks it to give
 * slabs back, as a run would, instead of failing at once. */
CN_TEST(u_api_engine_prepare_beside_sort)
{
    static const char sort[] = "UNWIND range(1, 3000000) AS i RETURN i ORDER BY -i";
    char path[CN_TEST_PATH];
    cn_db database;
    cn_conn sorting, other;
    cn_stmt stmt;
    cn_result result;
    cn_batch batch;
    scratch_path(path, sizeof path, "prepare_beside_sort");
    cn_open_options options = {.flags = CN_OPEN_ALLOW_UNVERIFIED_FS,
                               .struct_size = sizeof options,
                               .busy_timeout_ms = UINT32_MAX,
                               .memory_limit = 64ull << 20,
                               .threads = 4};
    CN_CHECK(cn_open(path, strlen(path), &options, &database, nullptr) == CN_OK);
    CN_CHECK(cn_connect(database, &sorting, nullptr) == CN_OK && cn_connect(database, &other, nullptr) == CN_OK);
    CN_CHECK(cn_prepare(sorting, CN_LANG_OPENCYPHER, sort, strlen(sort), 0, &stmt, nullptr) == CN_OK);
    CN_CHECK(cn_execute(stmt, &result, nullptr) == CN_OK);
    CN_CHECK(cn_result_next(result, &batch, nullptr) == CN_OK && cn_batch_release(batch) == CN_OK);
    CN_CHECK(query_i64(other, "RETURN 1") == 1);
    CN_CHECK(cn_result_close(result) == CN_OK && cn_stmt_close(stmt) == CN_OK);
    CN_CHECK(cn_disconnect(sorting) == CN_OK && cn_disconnect(other) == CN_OK);
    CN_CHECK(all_closed(database) && cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(path));
}
