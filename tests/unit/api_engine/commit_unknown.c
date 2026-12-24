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

/* How the node with k = 2 is committed: by cn_commit, by a GQL program's COMMIT, or as an autocommit statement. */
enum commit_form { BY_COMMIT, BY_GQL, BY_AUTOCOMMIT };

/* Commits one node with fault armed: the commit is CN_COMMIT_UNKNOWN with the token in the error and no rollback in
 * its message, and after a reopen its token resolves to outcome and the node is there exactly when it committed. */
static bool unknown_then(const char *path, enum os_fault fault, uint32_t outcome, enum commit_form form)
{
    cn_db database;
    cn_conn conn;
    cn_stmt stmt = {0};
    if (db_open_at(path, &database) != CN_OK) return false;
    bool ok = cn_connect(database, &conn, nullptr) == CN_OK && exec_text(conn, "CREATE (:N {k: 1})") == CN_OK;
    if (form == BY_COMMIT)
        ok = ok && cn_begin(conn, 0, nullptr) == CN_OK && exec_text(conn, "CREATE (:N {k: 2})") == CN_OK;
    const char *text = form == BY_GQL ? "INSERT (:N {k: 2}) COMMIT" : "CREATE (:N {k: 2})";
    if (form != BY_COMMIT)
        ok = ok && cn_prepare(conn, form == BY_GQL ? CN_LANG_GQL : CN_LANG_OPENCYPHER, text, strlen(text), 0, &stmt,
                              nullptr) == CN_OK;
    static cn_error error;
    cn_commit_info info = {.struct_size = sizeof info};
    cn_result result;
    uint8_t token[32] = {0};
    // Only a write into the log run, 8 MiB by default, is refused. A page write of the cleaner is not affected.
    atomic_store(&os_state.fault_write_from, (uint64_t)FMT_LOG_RUN_OFFSET);
    atomic_store(&os_state.fault_write_to, (uint64_t)FMT_LOG_RUN_OFFSET + (8ull << 20));
    atomic_fetch_or(&os_state.faults, (uint32_t)fault);
    cn_status status = !ok                 ? CN_ERR_INTERNAL
                       : form == BY_COMMIT ? cn_commit(conn, &info, &error)
                                           : cn_execute(stmt, &result, &error);
    atomic_fetch_and(&os_state.faults, ~(uint32_t)fault);
    ok = status == CN_COMMIT_UNKNOWN && cn_error_token(&error, token) == CN_OK &&
         cn_error_phase(&error) == CN_PHASE_COMMIT && strstr(cn_error_message(&error), "rolled back") == nullptr &&
         strstr(cn_error_message(&error), "cn_commit_outcome") != nullptr;
    if (form == BY_COMMIT) ok = ok && memcmp(token, info.token, sizeof token) == 0;
    if (form == BY_GQL) ok = ok && strcmp(cn_error_language_code(&error), "40003") == 0;
    if (stmt.v != 0) (void)cn_stmt_close(stmt);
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
    cn_test_remove(path);
    return ok;
}

/* A log write refused before any byte reached the file resolves as not committed. A sync that fails after the bytes
 * reached the OS resolves as committed. */
CN_TEST(f_api_commit_unknown)
{
    char path[CN_TEST_PATH];
    scratch_path(path, sizeof path, "commit_unknown_write");
    CN_CHECK(unknown_then(path, OS_FAULT_WRITE, CN_OUTCOME_NOT_COMMITTED, BY_COMMIT));
    scratch_path(path, sizeof path, "commit_unknown_sync");
    CN_CHECK(unknown_then(path, OS_FAULT_SYNC, CN_OUTCOME_COMMITTED, BY_COMMIT));
}

/* The same through a GQL program's COMMIT: GQLSTATUS 40003 and the token, never a rollback. */
CN_TEST(f_api_commit_unknown_gql)
{
    char path[CN_TEST_PATH];
    scratch_path(path, sizeof path, "commit_unknown_gql_write");
    CN_CHECK(unknown_then(path, OS_FAULT_WRITE, CN_OUTCOME_NOT_COMMITTED, BY_GQL));
    scratch_path(path, sizeof path, "commit_unknown_gql_sync");
    CN_CHECK(unknown_then(path, OS_FAULT_SYNC, CN_OUTCOME_COMMITTED, BY_GQL));
}

/* The same through an autocommit statement's cn_execute. */
CN_TEST(f_api_commit_unknown_autocommit)
{
    char path[CN_TEST_PATH];
    scratch_path(path, sizeof path, "commit_unknown_auto_write");
    CN_CHECK(unknown_then(path, OS_FAULT_WRITE, CN_OUTCOME_NOT_COMMITTED, BY_AUTOCOMMIT));
    scratch_path(path, sizeof path, "commit_unknown_auto_sync");
    CN_CHECK(unknown_then(path, OS_FAULT_SYNC, CN_OUTCOME_COMMITTED, BY_AUTOCOMMIT));
}
