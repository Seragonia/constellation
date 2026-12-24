/* Commit tokens over the real engine: the token of a transaction, its outcome in every state and after a reopen, and
 * the refusals. Files live under out/api_scratch and are deleted. */
#include "engine_test.h"

/* The token of a write transaction, and its outcome while it runs, after commit and after a reopen. */
CN_TEST(u_api_admin_token)
{
    char path[CN_TEST_PATH];
    cn_db database;
    cn_conn conn;
    uint8_t token[32], again[32];
    uint32_t outcome = 0;
    uint64_t csn = 0;
    cn_commit_info info = {.struct_size = sizeof info};
    scratch_path(path, sizeof path, "admin_token");
    CN_CHECK(db_open_at(path, &database) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(cn_txn_token(conn, token) == CN_ERR_MISUSE);
    CN_CHECK(cn_begin(conn, 0, nullptr) == CN_OK);
    CN_CHECK(cn_txn_token(conn, token) == CN_ERR_MISUSE);
    CN_CHECK(exec_text(conn, "CREATE (:T {k: 1})") == CN_OK);
    CN_CHECK(cn_txn_token(conn, token) == CN_OK);
    CN_CHECK(exec_text(conn, "CREATE (:T {k: 2})") == CN_OK);
    CN_CHECK(cn_txn_token(conn, again) == CN_OK && memcmp(token, again, sizeof token) == 0);
    CN_CHECK(cn_commit_outcome(database, token, &outcome, &csn, nullptr) == CN_OK);
    CN_CHECK(outcome == CN_OUTCOME_IN_PROGRESS && csn == 0);
    CN_CHECK(cn_commit(conn, &info, nullptr) == CN_OK && info.csn != 0);
    CN_CHECK(memcmp(info.token, token, sizeof token) == 0);
    CN_CHECK(cn_commit_outcome(database, token, &outcome, &csn, nullptr) == CN_OK);
    CN_CHECK(outcome == CN_OUTCOME_COMMITTED && csn == info.csn);
    CN_CHECK(cn_txn_token(conn, again) == CN_ERR_MISUSE);
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK);

    CN_CHECK(db_open_at(path, &database) == CN_OK);
    CN_CHECK(cn_commit_outcome(database, token, &outcome, &csn, nullptr) == CN_OK);
    CN_CHECK(outcome == CN_OUTCOME_COMMITTED && csn == info.csn);
    CN_CHECK(cn_close(database) == CN_OK);
    CN_CHECK(cn_test_remove(path));
}

/* The outcome of a rolled-back token, of an unknown token, of a token with another nonce, and of a token of another
 * database. */
CN_TEST(u_api_admin_outcome)
{
    char first_path[CN_TEST_PATH], second_path[CN_TEST_PATH];
    cn_db first, second;
    cn_conn conn;
    uint8_t rolled[32], committed[32], forged[32], foreign[32];
    uint32_t outcome = 0;
    uint64_t csn = 0;
    cn_commit_info info = {.struct_size = sizeof info};
    scratch_path(first_path, sizeof first_path, "admin_outcome_a");
    scratch_path(second_path, sizeof second_path, "admin_outcome_b");
    CN_CHECK(db_open_at(first_path, &first) == CN_OK);
    CN_CHECK(cn_connect(first, &conn, nullptr) == CN_OK);

    CN_CHECK(cn_begin(conn, 0, nullptr) == CN_OK);
    CN_CHECK(exec_text(conn, "CREATE (:T {k: 1})") == CN_OK);
    CN_CHECK(cn_txn_token(conn, rolled) == CN_OK);
    CN_CHECK(cn_rollback(conn) == CN_OK);
    CN_CHECK(cn_commit_outcome(first, rolled, &outcome, &csn, nullptr) == CN_OK);
    CN_CHECK(outcome == CN_OUTCOME_NOT_COMMITTED && csn == 0);

    CN_CHECK(cn_begin(conn, 0, nullptr) == CN_OK);
    CN_CHECK(exec_text(conn, "CREATE (:T {k: 2})") == CN_OK);
    CN_CHECK(cn_txn_token(conn, committed) == CN_OK);
    CN_CHECK(cn_commit(conn, &info, nullptr) == CN_OK && info.csn != 0);

    memcpy(forged, committed, sizeof forged);
    forged[16] ^= 1;
    CN_CHECK(cn_commit_outcome(first, forged, &outcome, &csn, nullptr) == CN_OK);
    CN_CHECK(outcome == CN_OUTCOME_NOT_COMMITTED && csn == 0);

    memcpy(forged, committed, sizeof forged);
    forged[24] ^= 1;
    CN_CHECK(cn_commit_outcome(first, forged, &outcome, &csn, nullptr) == CN_OK);
    CN_CHECK(outcome == CN_OUTCOME_NOT_COMMITTED && csn == 0);

    CN_CHECK(cn_commit_outcome(first, committed, &outcome, &csn, nullptr) == CN_OK);
    CN_CHECK(outcome == CN_OUTCOME_COMMITTED && csn == info.csn);

    memcpy(foreign, committed, sizeof foreign);
    foreign[0] ^= 1;
    CN_CHECK(cn_commit_outcome(first, foreign, &outcome, &csn, nullptr) == CN_ERR_FOREIGN_TOKEN);

    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(first));
    CN_CHECK(cn_close(first) == CN_OK);
    CN_CHECK(db_open_at(second_path, &second) == CN_OK);
    CN_CHECK(cn_commit_outcome(second, committed, &outcome, &csn, nullptr) == CN_ERR_FOREIGN_TOKEN);
    CN_CHECK(cn_close(second) == CN_OK);
    CN_CHECK(cn_test_remove(first_path) && cn_test_remove(second_path));
}

/* The refusals of both calls: null and closed handles, null pointers, and a token with no transaction behind it. */
CN_TEST(u_api_admin_misuse)
{
    char path[CN_TEST_PATH];
    cn_db database, stale_db;
    cn_conn conn, stale_conn;
    uint8_t token[32];
    uint32_t outcome = 0;
    uint64_t csn = 0;
    scratch_path(path, sizeof path, "admin_misuse");
    CN_CHECK(db_open_at(path, &database) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(cn_txn_token((cn_conn){0}, token) == CN_ERR_HANDLE_CLOSED);
    CN_CHECK(cn_txn_token(conn, nullptr) == CN_ERR_ARGUMENT);
    CN_CHECK(cn_commit_outcome((cn_db){0}, token, &outcome, &csn, nullptr) == CN_ERR_HANDLE_CLOSED);
    CN_CHECK(cn_commit_outcome(database, nullptr, &outcome, &csn, nullptr) == CN_ERR_ARGUMENT);
    CN_CHECK(cn_commit_outcome(database, token, nullptr, &csn, nullptr) == CN_ERR_ARGUMENT);
    CN_CHECK(cn_commit_outcome(database, token, &outcome, nullptr, nullptr) == CN_ERR_ARGUMENT);

    CN_CHECK(cn_begin(conn, CN_TXN_READ_ONLY, nullptr) == CN_OK);
    CN_CHECK(cn_txn_token(conn, token) == CN_ERR_MISUSE);
    CN_CHECK(cn_rollback(conn) == CN_OK);

    stale_conn = conn;
    stale_db = database;
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_txn_token(stale_conn, token) == CN_ERR_HANDLE_CLOSED);
    CN_CHECK(cn_close(database) == CN_OK);
    CN_CHECK(cn_commit_outcome(stale_db, token, &outcome, &csn, nullptr) == CN_ERR_HANDLE_CLOSED);
    CN_CHECK(cn_test_remove(path));
}
