/* Commit outcomes across copies and reopens, sequences after a crash, and the views of durable pins, on os_sim. */
#include "ck_test.h"

/* The token that a commit of txn would carry. */
static void ck_token(const struct ck_test *tst, const struct txn *txn, uint8_t token[32])
{
    memcpy(token, tst->ckp->root.prologue.db_id, 16);
    base_wcursor wcur = {token + 16, token + 32};
    bool wrote = base_wr_u64le(&wcur, txn_id(txn)) && base_wr_u64le(&wcur, txn_nonce(txn));
    CN_ASSERT(wrote);
}

/* Host thread: copies the closed file at from to a new file at to. */
static bool ck_copy(const char *from, const char *dest)
{
    os_file *src = nullptr, *dst = nullptr;
    uint64_t size = 0;
    static uint8_t chunk[MEM_SLAB_BYTES];
    bool ok = os_file_open(from, OS_READ, &src, nullptr) == CN_OK &&
              os_file_open(dest, OS_READ | OS_WRITE | OS_CREATE_NEW, &dst, nullptr) == CN_OK &&
              os_file_size(src, &size) == CN_OK;
    for (uint64_t at = 0; ok && at < size; at += sizeof chunk) {
        uint32_t done = 0;
        ok = os_file_read_at(src, at, chunk, sizeof chunk, &done) == CN_OK && done > 0 &&
             os_file_write_at(dst, at, chunk, done) == CN_OK;
    }
    ok = ok && os_file_sync(dst) == CN_OK;
    if (src != nullptr) os_file_close(src);
    if (dst != nullptr) os_file_close(dst);
    return ok;
}

CN_TEST(u_outcome_token_copies)
{
    struct ck_test *tst = &ck_test;
    CN_CHECK(ck_start(tst, 70, "C:\\ck.db") && ck_create(tst));
    ck_detach(tst);
    CN_CHECK(ck_copy("C:\\ck.db", "C:\\ck2.db"));
    struct cn_commit_info first, second;
    CN_CHECK(ck_recover(tst, 0) == CN_OK);
    struct txn *txn = ck_txn_put(tst, 1, 20);
    CN_CHECK(txn != nullptr && ck_commit(tst, txn, &first) == CN_OK);
    snprintf(tst->path, CN_TEST_PATH, "%s", "C:\\ck2.db");
    CN_CHECK(ck_recover(tst, 0) == CN_OK);
    txn = ck_txn_put(tst, 2, 20);
    CN_CHECK(txn != nullptr && ck_commit(tst, txn, &second) == CN_OK);
    // One txn_id in both copies, each with its own nonce: neither file holds the other's commit.
    CN_CHECK(memcmp(first.token, second.token, 24) == 0 && memcmp(first.token, second.token, 32) != 0);
    CN_CHECK(ck_outcome(tst, first.token, nullptr) == CN_OUTCOME_NOT_COMMITTED);
    CN_CHECK(ck_outcome(tst, second.token, nullptr) == CN_OUTCOME_COMMITTED);
    snprintf(tst->path, CN_TEST_PATH, "%s", "C:\\ck.db");
    CN_CHECK(ck_recover(tst, 0) == CN_OK);
    CN_CHECK(ck_outcome(tst, second.token, nullptr) == CN_OUTCOME_NOT_COMMITTED);
    CN_CHECK(ck_outcome(tst, first.token, nullptr) == CN_OUTCOME_COMMITTED);
    ck_stop(tst);
}

CN_TEST(u_outcome_retention)
{
    struct ck_test *tst = &ck_test;
    CN_CHECK(ck_start(tst, 71, "C:\\ck.db") && ck_create(tst) && ck_recover(tst, 0) == CN_OK);
    struct cn_commit_info done;
    struct txn *txn = ck_txn_put(tst, 1, 20);
    CN_CHECK(txn != nullptr && ck_commit(tst, txn, &done) == CN_OK && ck_checkpoint(tst, CKPT_REASON_LOG) == CN_OK);
    // An id lost with its transaction is issued again after the reopen. The lost token is not committed in this file.
    struct txn *lost = ck_txn_put(tst, 2, 20);
    uint8_t lost_token[32];
    CN_CHECK(lost != nullptr);
    ck_token(tst, lost, lost_token);
    txn_rollback(lost);
    CN_CHECK(ck_recover(tst, 0) == CN_OK);
    struct cn_commit_info again;
    txn = ck_txn_put(tst, 3, 20);
    CN_CHECK(txn != nullptr && ck_commit(tst, txn, &again) == CN_OK && memcmp(again.token, lost_token, 24) == 0);
    CN_CHECK(ck_outcome(tst, lost_token, nullptr) == CN_OUTCOME_NOT_COMMITTED);
    CN_CHECK(ck_outcome(tst, done.token, nullptr) == CN_OUTCOME_COMMITTED);
    // The sweep raised the floor past a removed row: a lookup below the floor is expired, and a row that is still there
    // answers.
    uint64_t done_id = 0;
    base_cursor rcur = {done.token + 16, done.token + 24};
    CN_CHECK(base_rd_u64le(&rcur, &done_id) && ckpt_outcome_floor_raise(tst->ckp, done_id) == CN_OK);
    uint8_t gone[32];
    memcpy(gone, done.token, 32);
    gone[31] ^= 1;
    CN_CHECK(ck_outcome(tst, gone, nullptr) == CN_OUTCOME_EXPIRED);
    CN_CHECK(ck_outcome(tst, done.token, nullptr) == CN_OUTCOME_COMMITTED);
    // A checkpoint keeps the floor at or below the oldest active transaction.
    struct txn *open = ck_txn_put(tst, 10, 20);
    CN_CHECK(open != nullptr);
    const uint64_t open_id = txn_id(open);
    CN_CHECK(ckpt_outcome_floor_raise(tst->ckp, open_id + 5) == CN_OK);
    CN_CHECK(ck_checkpoint(tst, CKPT_REASON_LOG) == CN_OK && tst->ckp->root.outcome_floor_txn == open_id);
    // Its commit halts as unknown. After the unclean reopen its token is never expired while the hold stands.
    os_sim_fail_nth(OS_SIM_CALL_SYNC, os_sim_calls(OS_SIM_CALL_SYNC) + 1, OS_SIM_FAIL, CN_ERR_IO, false);
    struct cn_commit_info unknown;
    CN_CHECK(ck_commit(tst, open, &unknown) == CN_COMMIT_UNKNOWN);
    CN_CHECK(ck_recover(tst, 0) == CN_OK && tst->ckp->root.floor_hold_csn != 0);
    uint64_t floor = tst->ckp->root.outcome_floor_txn;
    CN_CHECK(floor == open_id);
    for (uint32_t round = 0; round < 2; round++) {
        uint32_t outcome = ck_outcome(tst, unknown.token, nullptr);
        CN_CHECK(outcome == CN_OUTCOME_COMMITTED || outcome == CN_OUTCOME_NOT_COMMITTED);
        CN_CHECK(ckpt_outcome_floor_raise(tst->ckp, done_id + 100) == CN_ERR_BUSY);
        txn = ck_txn_put(tst, 20 + round, 20);
        CN_CHECK(txn != nullptr && ck_commit(tst, txn, nullptr) == CN_OK);
        CN_CHECK(ck_checkpoint(tst, CKPT_REASON_LOG) == CN_OK && tst->ckp->root.outcome_floor_txn == floor);
    }
    // 2^20 commits later the hold ends. Here the hold is moved to the csn of the next checkpoint instead.
    tst->ckp->root.floor_hold_csn = tst->ckp->root.ckpt_csn + 1;
    txn = ck_txn_put(tst, 30, 20);
    CN_CHECK(txn != nullptr && ck_commit(tst, txn, nullptr) == CN_OK && ck_checkpoint(tst, CKPT_REASON_LOG) == CN_OK);
    CN_CHECK(tst->ckp->root.floor_hold_csn == 0 && ckpt_outcome_floor_raise(tst->ckp, done_id + 100) == CN_OK);
    ck_stop(tst);
}

struct ck_versions {
    struct ckpt *ckp;
    bt_tree *tree;
    uint64_t node;
    uint32_t count;
    uint32_t first_len;
    cn_status status;
};

/* Worker: the versions of node's value in tree, and the length of the newest. */
static void versions_body(void *arg, uint32_t, int *)
{
    struct ck_versions *ask = arg;
    struct store_key key = {0};
    store_key_ids(&key, FMT_KS_NPROP, (const uint64_t[]){1, 5, ask->node}, 3);
    const cn_slice logical = store_key_slice(&key);
    bt_cursor cur;
    ask->count = 0;
    ask->status = bt_seek(&cur, ask->ckp->deps.buf, ask->ckp->sm, ask->tree, logical, BT_GE);
    while (ask->status == CN_OK) {
        cn_slice got_key, got_val;
        bool lob = false;
        ask->status = bt_entry(&cur, &got_key, &got_val, &lob);
        if (ask->status != CN_OK || got_key.len < logical.len || memcmp(got_key.ptr, logical.ptr, logical.len) != 0)
            break;
        if (ask->count++ == 0) ask->first_len = (uint32_t)got_val.len;
        ask->status = bt_next(&cur);
    }
    bt_cursor_close(&cur);
    if (ask->status == CN_EOF) ask->status = CN_OK;
}

CN_TEST(u_ckpt_pin_reopen_view)
{
    struct ck_test *tst = &ck_test;
    CN_CHECK(ck_start(tst, 72, "C:\\ck.db") && ck_create(tst) && ck_recover(tst, 0) == CN_OK);
    struct txn *txn = ck_txn_store(tst, 1, 1, 900);
    CN_CHECK(txn != nullptr && ckpt_pin_add(tst->ckp, 77, txn) == CN_OK && ck_commit(tst, txn, nullptr) == CN_OK);
    txn = ck_txn_store(tst, 1, 1, 800);
    CN_CHECK(txn != nullptr && ck_commit(tst, txn, nullptr) == CN_OK);
    // Recovery recreates the frozen view of the pin, which still reads the version that the pin's commit wrote.
    CN_CHECK(ck_recover(tst, 0) == CN_OK && tst->info.txns == 1);
    uint64_t csn = 0;
    struct view *view = ckpt_pin_view(tst->ckp, 77, &csn);
    CN_CHECK(view != nullptr && view->frozen && csn == tst->ckp->root.pins[0].csn);
    uint64_t none = 1;
    CN_CHECK(ckpt_pin_view(tst->ckp, 78, &none) == nullptr && none == 0);
    struct txn *reader = nullptr;
    struct sch_wait_desc wait = {0};
    CN_CHECK(txn_begin_view_task(ckpt_txn_mgr(tst->ckp), view, csn, nullptr, &wait, &reader) == CN_OK);
    CN_CHECK(txn_view(reader) == view && txn_snapshot(reader) == csn);
    struct ck_versions pinned = {.ckp = tst->ckp, .tree = view->delta, .node = 1};
    struct ck_versions live = {.ckp = tst->ckp, .node = 1};
    txn_rollback(reader);
    struct txn *now = nullptr;
    CN_CHECK(txn_begin(ckpt_txn_mgr(tst->ckp), TXN_READ_ONLY, nullptr, 0, &now) == CN_OK);
    live.tree = txn_view(now)->delta;
    CN_CHECK(buf_test_run(&tst->base, 1, versions_body, &pinned) && pinned.status == CN_OK);
    CN_CHECK(buf_test_run(&tst->base, 1, versions_body, &live) && live.status == CN_OK);
    txn_rollback(now);
    CN_CHECK(pinned.count == 1 && live.count == 2 && pinned.first_len > live.first_len);
    ck_stop(tst);
}

struct ck_node {
    struct ck_test *tst;
    struct txn *txn;
    uint64_t node;
    bool remove;
    cn_status status;
};

/* Worker: one statement that creates a node of graph 1, or deletes node. */
static void node_body(void *arg, uint32_t, int *)
{
    struct ck_node *job = arg;
    struct ck_test *tst = job->tst;
    struct base_error error = {0};
    mem_account account = 0;
    uint32_t stmt = 0;
    job->status = mem_account_open(tst->base.runtime, 2, 4, &account);
    if (job->status != CN_OK) return;
    const struct run_ctx ctx = {
        .runtime = tst->base.runtime, .account = account, .temp = tst->temp, .pool = tst->base.pool, .error = &error};
    struct store_wstate wst = {0};
    struct sch_wait_desc wait = {0};
    job->status = txn_stmt_begin(job->txn, true, &stmt);
    if (job->status == CN_OK) job->status = store_stmt_open(job->txn, &ctx);
    if (job->status == CN_OK)
        job->status = job->remove ? store_node_delete(job->txn, &wst, &wait, 1, job->node, false)
                                  : store_node_create(job->txn, &wst, &wait, 1, 0, &job->node);
    job->status = txn_stmt_end(job->txn, job->status);
    mem_account_close(tst->base.runtime, account);
}

static cn_status ck_node(struct ck_test *tst, struct txn *txn, bool remove, uint64_t *node)
{
    struct ck_node job = {.tst = tst, .txn = txn, .node = *node, .remove = remove};
    if (!buf_test_run(&tst->base, 1, node_body, &job)) return CN_ERR_INTERNAL;
    *node = job.node;
    return job.status;
}

static void seq_body(void *arg, uint32_t, int *failed)
{
    uint64_t *first = arg;
    CN_CHECK(ckpt_seq_take(ck_test.ckp, FMT_SEQ_NODE, 77, 1, nullptr, first) == CN_OK);
}

CN_TEST(u_seq_no_reuse)
{
    struct ck_test *tst = &ck_test;
    CN_CHECK(ck_start(tst, 73, "C:\\ck.db") && ck_create(tst) && ck_recover(tst, 0) == CN_OK);
    struct txn *taker = nullptr;
    uint64_t captured = 0, other = 0, other_after = 0, node = 0;
    CN_CHECK(txn_begin(ckpt_txn_mgr(tst->ckp), 0, nullptr, 0, &taker) == CN_OK);
    CN_CHECK(ck_node(tst, taker, false, &captured) == CN_OK && buf_test_run(&tst->base, 1, seq_body, &other));
    // The checkpoint captures the versions of the uncommitted node, then the process dies with the transaction open.
    CN_CHECK(ck_checkpoint(tst, CKPT_REASON_LOG) == CN_OK);
    os_sim_crash(OS_SIM_CRASH_KEEP, 0);
    txn_rollback(taker);
    CN_CHECK(ck_temp_reopen(tst) && ck_recover(tst, 0) == CN_OK);
    struct txn *txn = nullptr;
    CN_CHECK(txn_begin(ckpt_txn_mgr(tst->ckp), 0, nullptr, 0, &txn) == CN_OK);
    CN_CHECK(ck_node(tst, txn, false, &node) == CN_OK && ck_commit(tst, txn, nullptr) == CN_OK);
    // A value issued again never conflicts with the captured versions, which stay invisible.
    CN_CHECK(txn_begin(ckpt_txn_mgr(tst->ckp), 0, nullptr, 0, &txn) == CN_OK);
    uint64_t gone = captured;
    cn_status deleted = ck_node(tst, txn, true, &gone);
    CN_CHECK(node == captured ? deleted == CN_OK : deleted == CN_ERR_ENTITY_NOT_FOUND);
    txn_rollback(txn);
    // Graph 77's sequence moved on its own.
    CN_CHECK(buf_test_run(&tst->base, 1, seq_body, &other_after) && other_after > other);
    ck_stop(tst);
}
