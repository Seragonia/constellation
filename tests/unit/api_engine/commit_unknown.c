/* A commit whose log write or sync fails, over the real engine and a real file. */
#include "engine_test.h"

#include "fmt.h"
#include "os_internal.h"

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

/* Commits one node with fault armed: the commit is CN_COMMIT_UNKNOWN, and after a reopen its token resolves to
 * outcome and the node is there exactly when it committed. */
static bool unknown_then(const char *path, enum os_fault fault, uint32_t outcome)
{
    cn_db database;
    cn_conn conn;
    if (db_open_at(path, &database) != CN_OK) return false;
    bool ok = cn_connect(database, &conn, nullptr) == CN_OK && exec_text(conn, "CREATE (:N {k: 1})") == CN_OK &&
              cn_begin(conn, 0, nullptr) == CN_OK && exec_text(conn, "CREATE (:N {k: 2})") == CN_OK;
    static cn_error error;
    cn_commit_info info = {.struct_size = sizeof info};
    uint8_t token[32] = {0};
    // Only a write into the log run, 8 MiB by default, is refused: a cleaner's page write keeps its own course.
    atomic_store(&os_state.fault_write_from, (uint64_t)FMT_LOG_RUN_OFFSET);
    atomic_store(&os_state.fault_write_to, (uint64_t)FMT_LOG_RUN_OFFSET + (8ull << 20));
    atomic_fetch_or(&os_state.faults, (uint32_t)fault);
    ok = ok && cn_commit(conn, &info, &error) == CN_COMMIT_UNKNOWN && cn_error_token(&error, token) == CN_OK;
    atomic_fetch_and(&os_state.faults, ~(uint32_t)fault);
    ok = ok && memcmp(token, info.token, sizeof token) == 0;
    (void)cn_disconnect(conn);
    (void)cn_close(database);

    uint32_t got = 0;
    uint64_t csn = 0;
    if (!ok || db_open_at(path, &database) != CN_OK) return false;
    ok = cn_commit_outcome(database, token, &got, &csn, nullptr) == CN_OK && got == outcome &&
         (outcome == CN_OUTCOME_COMMITTED) == (csn != 0);
    ok = ok && cn_connect(database, &conn, nullptr) == CN_OK;
    ok = ok && count_of(conn, "MATCH (n:N) WHERE n.k = 1 RETURN count(n)") == 1;
    ok = ok && count_of(conn, "MATCH (n:N) WHERE n.k = 2 RETURN count(n)") == (outcome == CN_OUTCOME_COMMITTED);
    (void)cn_disconnect(conn);
    ok = cn_close(database) == CN_OK && ok;
    DeleteFileA(path);
    return ok;
}

/* A log write refused before any byte reached the file resolves as not committed; a sync failing after the bytes
 * reached the OS resolves as committed. */
CN_TEST(f_api_commit_unknown)
{
    char path[MAX_PATH];
    scratch_path(path, sizeof path, "commit_unknown_write");
    CN_CHECK(unknown_then(path, OS_FAULT_WRITE, CN_OUTCOME_NOT_COMMITTED));
    scratch_path(path, sizeof path, "commit_unknown_sync");
    CN_CHECK(unknown_then(path, OS_FAULT_SYNC, CN_OUTCOME_COMMITTED));
}
