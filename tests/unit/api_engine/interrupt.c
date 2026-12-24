/* The interrupt poll of a connection over the real engine. */
#include "engine_test.h"

#include "api_internal.h"
#include "ckpt.h"

struct poll_state {
    uint64_t host;       /* the thread that calls the API */
    uint32_t calls;      /* polls seen */
    uint32_t answer;     /* what the poll returns */
    bool foreign_thread; /* a poll ran on another thread */
};

static uint32_t poll_fn(void *ctx)
{
    struct poll_state *state = ctx;
    if (cn_test_thread_self() != state->host) state->foreign_thread = true;
    state->calls++;
    return state->answer;
}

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

/* A poll that answers nonzero cancels a running statement with CN_ERR_CANCELLED and its transaction's writes go;
 * the same poll during a commit that needs no wait gives the commit's real outcome; every poll runs on the host
 * thread. */
CN_TEST(u_api_interrupt)
{
    char path[CN_TEST_PATH];
    scratch_path(path, sizeof path, "interrupt");
    cn_db database;
    cn_conn conn;
    CN_CHECK(db_open_at(path, &database) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    struct poll_state state = {.host = cn_test_thread_self()};
    CN_CHECK(cn_conn_set_interrupt(conn, 10, poll_fn, &state) == CN_OK);

    // A long statement runs until the poll answers.
    const char *spin = "UNWIND range(1, 100000) AS a UNWIND range(1, 100000) AS b WITH a WHERE a < 0 RETURN count(*)";
    state.answer = 1;
    cn_stmt stmt;
    cn_result result;
    cn_batch batch;
    CN_CHECK(cn_prepare(conn, CN_LANG_OPENCYPHER, spin, strlen(spin), 0, &stmt, nullptr) == CN_OK);
    cn_status status = cn_execute(stmt, &result, nullptr);
    if (status == CN_OK) {
        status = cn_result_next(result, &batch, nullptr);
        cn_result_close(result);
    }
    CN_CHECK(status == CN_ERR_CANCELLED && state.calls > 0);
    CN_CHECK(cn_stmt_close(stmt) == CN_OK);

    // A write is cancelled inside an explicit transaction, and the transaction is rolled back.
    state.answer = 0;
    CN_CHECK(cn_begin(conn, 0, nullptr) == CN_OK);
    CN_CHECK(exec_text(conn, "CREATE (:Kept)") == CN_OK);
    state.answer = 1;
    CN_CHECK(exec_text(conn, "UNWIND range(1, 100000) AS a UNWIND range(1, 100000) AS b CREATE (:Lost)") ==
             CN_ERR_CANCELLED);
    cn_rollback(conn);
    state.answer = 0;
    CN_CHECK(count_of(conn, "MATCH (n) RETURN count(n)") == 0);

    // A commit that waits for nothing returns its outcome, whatever the poll says.
    CN_CHECK(cn_begin(conn, 0, nullptr) == CN_OK);
    CN_CHECK(exec_text(conn, "CREATE (:Kept)") == CN_OK);
    state.answer = 1;
    cn_commit_info info = {.struct_size = sizeof info};
    CN_CHECK(cn_commit(conn, &info, nullptr) == CN_OK && info.csn != 0);
    state.answer = 0;
    CN_CHECK(count_of(conn, "MATCH (n:Kept) RETURN count(n)") == 1);
    CN_CHECK(!state.foreign_thread);

    CN_CHECK(cn_disconnect(conn) == CN_OK && cn_close(database) == CN_OK);
    cn_test_remove(path);
}

#ifdef CKPT_TEST_HOLD
/* While checkpoints are held, commits fill the log until one waits in P1 for log room. The poll cancels it and its
 * transaction is rolled back. Once checkpoints run again, the next commit succeeds. */
CN_TEST(u_api_interrupt_p1)
{
    char path[CN_TEST_PATH], text[1024];
    scratch_path(path, sizeof path, "interrupt_p1");
    cn_db database;
    cn_conn conn;
    struct ckpt *ckp = nullptr;
    const cn_open_options options = {.flags = CN_OPEN_ALLOW_UNVERIFIED_FS,
                                     .struct_size = sizeof options,
                                     .busy_timeout_ms = UINT32_MAX,
                                     .memory_limit = 256ull << 20,
                                     .threads = 2,
                                     .log_bytes = 1ull << 20};
    CN_CHECK(cn_open(path, strlen(path), &options, &database, nullptr) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK && api_db_ckpt(database, &ckp) == CN_OK);
    struct poll_state state = {.host = cn_test_thread_self()};
    CN_CHECK(cn_conn_set_interrupt(conn, 10, poll_fn, &state) == CN_OK);
    ckpt_test_hold(ckp, true);
    cn_status committed = CN_OK;
    uint32_t k = 0;
    for (; k < 1000 && committed == CN_OK; k++) {
        state.answer = 0;
        CN_CHECK(cn_begin(conn, 0, nullptr) == CN_OK);
        snprintf(text, sizeof text, "UNWIND range(1, 100) AS i CREATE (:N {k: %u, s: toString(i) + '%0900d'})", k, 0);
        CN_CHECK(exec_text(conn, text) == CN_OK);
        state.answer = 1;
        committed = cn_commit(conn, nullptr, nullptr);
    }
    state.answer = 0;
    ckpt_test_hold(ckp, false);
    CN_CHECK(committed == CN_ERR_CANCELLED);
    snprintf(text, sizeof text, "MATCH (n:N {k: %u}) RETURN count(n)", k - 1);
    CN_CHECK(count_of(conn, text) == 0);
    CN_CHECK(exec_text(conn, "CREATE (:After)") == CN_OK && count_of(conn, "MATCH (n:After) RETURN count(n)") == 1);
    CN_CHECK(!state.foreign_thread);
    CN_CHECK(cn_disconnect(conn) == CN_OK && cn_close(database) == CN_OK);
    cn_test_remove(path);
}
#endif
