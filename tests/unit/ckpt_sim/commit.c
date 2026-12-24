/* Both commit paths, the checkpoint, outcomes, pins and the halt, on os_sim. */
#include "ck_test.h"

struct ck_resolve {
    struct txn *txn;
    uint64_t graph;
    uint64_t catalog_id;
    cn_status status;
};

static void resolve_body(void *arg, uint32_t, int *)
{
    struct ck_resolve *ask = arg;
    ask->status = store_graph_default(ask->txn, &ask->graph, &ask->catalog_id);
}

CN_TEST(u_ckpt_create_default_graph)
{
    struct ck_test *tst = &ck_test;
    CN_CHECK(ck_start(tst, 20, "C:\\ck.db") && ck_create(tst) && ck_recover(tst, 0) == CN_OK);
    // Committed on the checkpoint path at creation: in the image, with nothing in the log.
    CN_CHECK(tst->info.txns == 0 && tst->ckp->root.ckpt_csn == 1 && tst->ckp->root.generation == 2);
    struct ck_resolve ask = {0};
    CN_CHECK(txn_begin(ckpt_txn_mgr(tst->ckp), TXN_READ_ONLY, nullptr, 0, &ask.txn) == CN_OK);
    CN_CHECK(buf_test_run(&tst->base, 1, resolve_body, &ask) && ask.status == CN_OK && ask.graph == 1);
    txn_rollback(ask.txn);
    ck_stop(tst);
}

struct single_commit {
    struct ck_commit_run run;
    struct sch_owner *owner;
    uint32_t turns;
};

static enum sch_turn_result single_turn(void *state, struct sch_wait_desc *wait, cn_status *status)
{
    struct single_commit *one = state;
    one->turns++;
    *status = ckpt_commit_owned(one->run.ckp, one->run.txn, wait, one->run.info, one->owner);
    return *status == CN_WAIT ? SCH_WAIT : SCH_DONE;
}

CN_TEST(u_ckpt_commit_log_path)
{
    struct ck_test *tst = &ck_test;
    CN_CHECK(ck_start(tst, 21, "C:\\ck.db") && ck_create(tst) && ck_recover(tst, 0) == CN_OK);
    // The created file holds one commit, that of the default graph.
    CN_CHECK(tst->ckp->root.ckpt_csn == 1);
    struct cn_commit_info info[3];
    for (uint64_t key = 0; key < 3; key++) {
        struct txn *txn = ck_txn_put(tst, key, 20);
        CN_CHECK(txn != nullptr);
        struct single_commit one = {.run = {tst->ckp, txn, &info[key]}};
        CN_CHECK(sch_owner_open(tst->base.sch, SCH_TICKETS_DEFAULT, nullptr, &one.owner) == CN_OK);
        struct sch_request request = {.turn = single_turn, .state = &one, .owner = one.owner};
        CN_CHECK(sch_request_run(tst->base.sch, &request, 0, nullptr, nullptr) == CN_OK);
        sch_owner_close(tst->base.sch, one.owner);
        txn_end(txn);
        CN_CHECK(info[key].csn == key + 2 && one.turns == 1);
        CN_CHECK(info[key].struct_size == sizeof info[key] && info[key].log_bytes > 0);
    }
    uint64_t csn = 0;
    CN_CHECK(ck_outcome(tst, info[1].token, &csn) == CN_OUTCOME_COMMITTED && csn == 3);
    // Crash, commit back from log, three come:
    CN_CHECK(ck_recover(tst, 0) == CN_OK && tst->info.batches >= 1 && tst->info.txns == 3);
    CN_CHECK(ck_outcome(tst, info[2].token, &csn) == CN_OUTCOME_COMMITTED && csn == 4);
    ck_stop(tst);
}

CN_TEST(u_ckpt_commit_during_freeze)
{
    struct ck_test *tst = &ck_test;
    CN_CHECK(ck_start(tst, 29, "C:\\ck.db") && ck_create(tst) && ck_recover(tst, 0) == CN_OK);
    struct ck_many one = {.ckp = tst->ckp, .txn = ck_txn_put(tst, 1, 20)};
    CN_CHECK(one.txn != nullptr);
    struct sch_owner *owner = nullptr;
    struct sch_task *task = nullptr;
    CN_CHECK(sch_owner_open(tst->base.sch, SCH_TICKETS_DEFAULT, nullptr, &owner) == CN_OK);
    os_sim_schedule(nullptr, 0);
    CN_CHECK(sch_task_spawn(tst->base.sch, owner, SCH_CLASS_STATEMENT, many_turn, &one, &task) == CN_OK);

    // Run the worker until it blocks while a drain holds the freeze gate.
    sch_gate_freeze(&tst->ckp->gate);
    const uint8_t next = 1;
    os_sim_schedule(&next, 1);
    (void)os_now_monotonic_ns();
    bool waiting = one.status == CN_WAIT && tst->ckp->gate.open_edits == 0;
    sch_gate_release(&tst->ckp->gate);
    sch_owner_close(tst->base.sch, owner);
    CN_CHECK(one.status == CN_OK);
    CN_CHECK(waiting && one.info.csn == 2);
    txn_end(one.txn);
    CN_CHECK(ck_recover(tst, 0) == CN_OK && tst->info.txns == 1);
    CN_CHECK(ck_outcome(tst, one.info.token, nullptr) == CN_OUTCOME_COMMITTED);
    ck_stop(tst);
}

CN_TEST(u_ckpt_checkpoint_and_close)
{
    struct ck_test *tst = &ck_test;
    CN_CHECK(ck_start(tst, 22, "C:\\ck.db") && ck_create(tst) && ck_recover(tst, 0) == CN_OK);
    struct cn_commit_info first, second;
    struct txn *txn = ck_txn_put(tst, 1, 20);
    CN_CHECK(txn != nullptr && ck_commit(tst, txn, &first) == CN_OK);
    uint64_t generation = tst->ckp->root.generation, log_epoch = tst->ckp->root.log_epoch;
    CN_CHECK(ck_checkpoint(tst, CKPT_REASON_LOG) == CN_OK);
    CN_CHECK(tst->ckp->root.generation == generation + 1 && tst->ckp->root.log_epoch == log_epoch + 1);
    CN_CHECK(tst->ckp->root.ckpt_csn == 2 && tst->ckp->log.next_block == 0);
    txn = ck_txn_put(tst, 2, 20);
    CN_CHECK(txn != nullptr && ck_commit(tst, txn, &second) == CN_OK && second.csn == 3);
    // A crash after the checkpoint: only the later commit is in the log, and both are committed.
    CN_CHECK(ck_recover(tst, 0) == CN_OK && tst->info.txns == 1);
    CN_CHECK(ck_outcome(tst, first.token, nullptr) == CN_OUTCOME_COMMITTED);
    CN_CHECK(ck_outcome(tst, second.token, nullptr) == CN_OUTCOME_COMMITTED);
    // A commit in the log, then the clean close: nothing to replay.
    txn = ck_txn_put(tst, 3, 20);
    struct cn_commit_info third;
    CN_CHECK(txn != nullptr && ck_commit(tst, txn, &third) == CN_OK && tst->ckp->log.next_block > 0);
    CN_CHECK(ckpt_close_clean(tst->ckp) == CN_OK);
    CN_CHECK(ck_recover(tst, 0) == CN_OK && tst->info.batches == 0 && tst->info.txns == 0);
    CN_CHECK(ck_outcome(tst, second.token, nullptr) == CN_OUTCOME_COMMITTED);
    CN_CHECK(ck_outcome(tst, third.token, nullptr) == CN_OUTCOME_COMMITTED);
    ck_stop(tst);
}

static void intern_body(void *arg, uint32_t, int *failed)
{
    struct ck_test *tst = arg;
    struct base_error error = {0};
    mem_account account = 0;
    struct txn *txn = nullptr;
    uint32_t stmt = 0;
    CN_CHECK(mem_account_open(tst->base.runtime, 2, 4, &account) == CN_OK);
    const struct run_ctx ctx = {
        .runtime = tst->base.runtime, .account = account, .temp = tst->temp, .pool = tst->base.pool, .error = &error};
    struct store_wstate wst = {0};
    struct sch_wait_desc wait = {0};
    const val_ref name = {.tag = FMT_TAG_STRING, .u.s = {(const uint8_t *)"queued", 6}};
    uint64_t id = 0;
    CN_CHECK(txn_begin_task(ckpt_txn_mgr(tst->ckp), 0, account, nullptr, &wait, &txn) == CN_OK);
    CN_CHECK(txn_stmt_begin(txn, true, &stmt) == CN_OK && store_stmt_open(txn, &ctx) == CN_OK);
    CN_CHECK(store_intern_n(txn, &wst, &wait, FMT_KS_NAMES, FMT_NAME_LABEL, 0, 0, &name, 1, &id) == CN_WAIT);
    CN_CHECK(txn_stmt_end(txn, CN_ERR_CANCELLED) == CN_ERR_CANCELLED);
    txn_rollback(txn);
    mem_account_close(tst->base.runtime, account);
}

/* A statement ends while the interning task holds its name, and the database closes: the task's commit comes before the
 * closing checkpoint, at any schedule. */
CN_TEST(u_ckpt_close_interning)
{
    struct ck_test *tst = &ck_test;
    for (uint64_t seed = 1; seed <= 32 && *failed == 0; seed++) {
        CN_CHECK(ck_start(tst, seed, "C:\\ck.db") && ck_create(tst) && ck_recover(tst, 0) == CN_OK);
        CN_CHECK(buf_test_run(&tst->base, 1, intern_body, tst));
        CN_CHECK(ckpt_close_clean(tst->ckp) == CN_OK && tst->ckp->log.next_block == 0);
        const struct store_intern *srv = ckpt_store(tst->ckp)->intern;
        CN_CHECK(srv->head == 0 && srv->batch == 0 && srv->sys == nullptr);
        ck_stop(tst);
    }
}

CN_TEST(u_ckpt_small_log)
{
    struct ck_test *tst = &ck_test;
    CN_CHECK(ck_start(tst, 23, "C:\\ck.db"));
    CN_CHECK(ck_attach(tst, true) == CN_OK);
    tst->log_bytes = FMT_LOG_BYTES_MIN;
    CN_CHECK(buf_test_run(&tst->base, 1, create_body, tst) && tst->status == CN_OK && ck_recover(tst, 0) == CN_OK);
    uint64_t max = tst->ckp->batch_payload_max;
    // One PUT with a 10-byte key: the transaction's bytes are 61 plus the value, whose length takes 3 bytes.
    uint32_t at_max = (uint32_t)(max - FMT_TXN_BEGIN_BYTES - FMT_TXN_COMMIT_BYTES - 15);
    uint64_t generation = tst->ckp->root.generation;
    struct txn *txn = ck_txn_put(tst, 1, at_max);
    CN_CHECK(txn != nullptr && txn_log_bytes(txn) == max && ck_commit(tst, txn, nullptr) == CN_OK);
    CN_CHECK(tst->ckp->root.generation == generation && tst->ckp->log.next_block > 0);
    txn = ck_txn_put(tst, 2, at_max + 1);
    CN_CHECK(txn != nullptr && txn_log_bytes(txn) == max + 1 && ck_commit(tst, txn, nullptr) == CN_OK);
    CN_CHECK(tst->ckp->root.generation == generation + 1);
    ck_stop(tst);
}

CN_TEST(u_outcome_in_progress)
{
    struct ck_test *tst = &ck_test;
    CN_CHECK(ck_start(tst, 24, "C:\\ck.db") && ck_create(tst) && ck_recover(tst, 0) == CN_OK);
    struct txn *txn = ck_txn_put(tst, 1, 20);
    CN_CHECK(txn != nullptr);
    uint8_t token[32];
    memcpy(token, tst->ckp->root.prologue.db_id, 16);
    base_wcursor wcur = {token + 16, token + 32};
    CN_CHECK(base_wr_u64le(&wcur, txn_id(txn)) && base_wr_u64le(&wcur, txn_nonce(txn)));
    CN_CHECK(ck_outcome(tst, token, nullptr) == CN_OUTCOME_IN_PROGRESS);
    struct cn_commit_info info;
    CN_CHECK(ck_commit(tst, txn, &info) == CN_OK && memcmp(info.token, token, 32) == 0);
    CN_CHECK(ck_outcome(tst, token, nullptr) == CN_OUTCOME_COMMITTED);
    // Another nonce for that id: this file holds no commit of it.
    token[31] ^= 1;
    CN_CHECK(ck_outcome(tst, token, nullptr) == CN_OUTCOME_NOT_COMMITTED);
    token[0] ^= 1;
    struct ck_outcome ask = {.ckp = tst->ckp};
    memcpy(ask.token, token, 32);
    CN_CHECK(buf_test_run(&tst->base, 1, outcome_body, &ask) && ask.status == CN_ERR_FOREIGN_TOKEN);
    ck_stop(tst);
}

CN_TEST(u_ckpt_pin_commit)
{
    struct ck_test *tst = &ck_test;
    CN_CHECK(ck_start(tst, 25, "C:\\ck.db") && ck_create(tst) && ck_recover(tst, 0) == CN_OK);
    struct txn *txn = ck_txn_put(tst, 1, 20);
    uint64_t generation = tst->ckp->root.generation;
    CN_CHECK(txn != nullptr && ckpt_pin_add(tst->ckp, 77, txn) == CN_OK);
    CN_CHECK(ck_commit(tst, txn, nullptr) == CN_OK);
    // A pin takes the checkpoint path: the root that holds the commit also holds the pin of that very image.
    const struct fmt_root *root = &tst->ckp->root;
    CN_CHECK(root->generation == generation + 1 && root->n_pins == 1 && root->pins[0].job == 77);
    CN_CHECK(root->pins[0].csn == root->ckpt_csn && root->pins[0].epoch == root->epoch);
    for (uint64_t job = 0; job < 3; job++) CN_CHECK(ckpt_pin_add(tst->ckp, job, txn) == CN_OK);
    CN_CHECK(ckpt_pin_add(tst->ckp, 9, txn) == CN_ERR_BUSY);
    for (uint64_t job = 0; job < 3; job++) CN_CHECK(ckpt_pin_drop(tst->ckp, job, txn) == CN_OK);
    txn = ck_txn_put(tst, 2, 20);
    CN_CHECK(txn != nullptr && ckpt_pin_drop(tst->ckp, 77, txn) == CN_OK && ck_commit(tst, txn, nullptr) == CN_OK);
    CN_CHECK(tst->ckp->root.n_pins == 0);
    CN_CHECK(ck_recover(tst, 0) == CN_OK && tst->ckp->root.n_pins == 0 && tst->info.txns == 0);
    ck_stop(tst);
}

CN_TEST(f_ckpt_group_sync_fail)
{
    struct ck_test *tst = &ck_test;
    CN_CHECK(ck_start(tst, 26, "C:\\ck.db") && ck_create(tst) && ck_recover(tst, 0) == CN_OK);
    struct txn *txn = ck_txn_put(tst, 1, 20);
    CN_CHECK(txn != nullptr && ck_commit(tst, txn, nullptr) == CN_OK);
    os_sim_fail_nth(OS_SIM_CALL_SYNC, os_sim_calls(OS_SIM_CALL_SYNC) + 1, OS_SIM_FAIL, CN_ERR_IO, false);
    struct cn_commit_info info;
    txn = ck_txn_put(tst, 2, 20);
    CN_CHECK(txn != nullptr && ck_commit(tst, txn, &info) == CN_COMMIT_UNKNOWN && ckpt_halted(tst->ckp) != CN_OK);
    struct txn *later = nullptr;
    CN_CHECK(txn_begin(ckpt_txn_mgr(tst->ckp), 0, nullptr, 0, &later) != CN_OK);
    // No checkpoint after a halt, not even at the clean close: it writes nothing.
    uint64_t writes = ck_writes();
    CN_CHECK(ck_checkpoint(tst, CKPT_REASON_LOG) == CN_ERR_IO_HALTED);
    CN_CHECK(ckpt_close_clean(tst->ckp) != CN_OK && ck_writes() == writes);
    CN_CHECK(ck_recover(tst, 0) == CN_OK);
    uint32_t outcome = ck_outcome(tst, info.token, nullptr);
    CN_CHECK(outcome == CN_OUTCOME_COMMITTED || outcome == CN_OUTCOME_NOT_COMMITTED);
    ck_stop(tst);
}

/* A checkpoint-path commit whose sync number nth of C5, C6 and C7 fails: unknown and halted, then the recovered root
 * decides. */
static uint32_t ck_cycle_sync_fail(struct ck_test *tst, uint64_t seed, uint64_t nth)
{
    if (!ck_start(tst, seed, "C:\\ck.db") || !ck_create(tst) || ck_recover(tst, 0) != CN_OK) return 0;
    struct txn *txn = ck_txn_put(tst, 1, 20);
    if (txn == nullptr || ckpt_pin_add(tst->ckp, 5, txn) != CN_OK) return 0;
    os_sim_fail_nth(OS_SIM_CALL_SYNC, os_sim_calls(OS_SIM_CALL_SYNC) + nth, OS_SIM_FAIL, CN_ERR_IO, false);
    struct cn_commit_info info;
    if (ck_commit(tst, txn, &info) != CN_COMMIT_UNKNOWN || ckpt_halted(tst->ckp) == CN_OK) return 0;
    if (ck_recover(tst, 0) != CN_OK) return 0;
    uint32_t outcome = ck_outcome(tst, info.token, nullptr);
    ck_stop(tst);
    return outcome;
}

CN_TEST(f_ckpt_commit_unknown)
{
    // C7's sync fails after C6 published the root: committed.
    CN_CHECK(ck_cycle_sync_fail(&ck_test, 29, 3) == CN_OUTCOME_COMMITTED);
    // C5's sync fails: the old root holds, so not committed.
    CN_CHECK(ck_cycle_sync_fail(&ck_test, 30, 1) == CN_OUTCOME_NOT_COMMITTED);
}

struct ck_lob_read {
    struct ckpt *ckp;
    uint64_t n;
    uint64_t len;
    bool same;
};

/* Worker: the delta entry of key n holds a large value of the logged content after its tag. */
static void lob_read_body(void *arg, uint32_t, int *failed)
{
    struct ck_lob_read *ask = arg;
    struct ckpt *ckp = ask->ckp;
    uint8_t key[16];
    bt_cursor cur;
    CN_CHECK(bt_seek(&cur, ckp->deps.buf, ckp->sm, &ckp->delta, log_test_key(key, ask->n, 10), BT_GE) == CN_OK);
    cn_slice got_key, got_val;
    bool lob = false;
    CN_CHECK(bt_entry(&cur, &got_key, &got_val, &lob) == CN_OK && lob && got_val.len == 33 && got_val.ptr[0] == 0);
    lob_loc loc = {.file = ckp->deps.db_slot, .lease = buf_file_lease(ckp->deps.buf, ckp->deps.db_slot)};
    base_cursor vcur = {got_val.ptr + 1, got_val.ptr + got_val.len};
    CN_CHECK(fmt_lob_decode(&vcur, &loc.lob) && loc.lob.inner_tag == FMT_TAG_BYTES);
    bt_cursor_close(&cur);
    static uint8_t back[sizeof ck_value];
    ask->len = loc.lob.len;
    ask->same = true;
    for (uint64_t at = 0; at < loc.lob.len && ask->same;) {
        uint32_t n = 0;
        CN_CHECK(lob_read(ckp->deps.buf, ckp->sm, &loc, at, back, sizeof back, &n) == CN_OK && n > 0);
        for (uint32_t i = 0; i < n; i++) ask->same = ask->same && back[i] == (uint8_t)(ask->n + 1);
        at += n;
    }
}

struct ck_owners {
    struct ckpt *ckp;
    uint32_t published;
};

/* Worker: KS_OWNER rows on the meta tree. */
static void owners_body(void *arg, uint32_t, int *failed)
{
    struct ck_owners *ask = arg;
    const uint8_t prefix[2] = {FMT_KS_OWNER >> 8, FMT_KS_OWNER & 0xFF};
    bt_cursor cur;
    struct ckpt *ckp = ask->ckp;
    cn_status status = bt_seek(&cur, ckp->deps.buf, ckp->sm, &ckp->meta.tree, (cn_slice){prefix, 2}, BT_GE);
    while (status == CN_OK) {
        cn_slice key, val;
        bool lob = false;
        CN_CHECK(bt_entry(&cur, &key, &val, &lob) == CN_OK);
        if (key.len < 2 || memcmp(key.ptr, prefix, 2) != 0) break;
        ask->published++;
        status = bt_next(&cur);
    }
    CN_CHECK(status == CN_OK || status == CN_EOF);
    bt_cursor_close(&cur);
}

CN_TEST(u_recover_large_value)
{
    struct ck_test *tst = &ck_test;
    CN_CHECK(ck_start(tst, 28, "C:\\ck.db") && ck_create(tst) && ck_recover(tst, 0) == CN_OK);
    struct txn *txn = ck_txn_put(tst, 4, 5000);
    struct ck_put more = {.txn = txn, .n = 5, .value_len = 3000};
    CN_CHECK(txn != nullptr && buf_test_run(&tst->base, 1, put_body, &more) && more.status == CN_OK);
    CN_CHECK(ck_commit(tst, txn, nullptr) == CN_OK);
    // Crash: replay writes each value as a large one, under a staging owner of its own that is published with its
    // entry.
    CN_CHECK(ck_recover(tst, 0) == CN_OK && tst->info.txns == 1);
    struct ck_lob_read ask = {.ckp = tst->ckp, .n = 4};
    CN_CHECK(buf_test_run(&tst->base, 1, lob_read_body, &ask) && ask.len == 4999 && ask.same);
    ask.n = 5;
    CN_CHECK(buf_test_run(&tst->base, 1, lob_read_body, &ask) && ask.len == 2999 && ask.same);
    struct ck_owners owners = {.ckp = tst->ckp};
    CN_CHECK(buf_test_run(&tst->base, 1, owners_body, &owners) && owners.published == 2);
    ask.n = 4;
    // Published: a second crash finds the owner row and replays onto a fresh one.
    CN_CHECK(ck_recover(tst, 0) == CN_OK && buf_test_run(&tst->base, 1, lob_read_body, &ask) && ask.same);
    ck_stop(tst);
}

static void seq_fill_body(void *arg, uint32_t, int *failed)
{
    struct ck_test *tst = arg;
    uint64_t first = 0;
    struct sch_wait_desc wait = {0};
    for (uint64_t graph = 1; graph <= tst->ckp->n_seqs; graph++)
        CN_CHECK(ckpt_seq_take(tst->ckp, FMT_SEQ_NODE, graph, 1, &wait, &first) == CN_OK && first == 1);
}

static void seq_full_body(void *arg, uint32_t index, int *failed)
{
    struct ck_test *tst = arg;
    uint64_t first = 0;
    struct sch_wait_desc wait = {0};
    seq_fill_body(arg, index, failed);
    CN_CHECK(ckpt_seq_take(tst->ckp, FMT_SEQ_NODE, 0, 1, &wait, &first) == CN_WAIT && wait.word == &tst->ckp->ended);
}

static void seq_after_body(void *arg, uint32_t, int *failed)
{
    struct ck_test *tst = arg;
    uint64_t first = 0;
    struct sch_wait_desc wait = {0};
    CN_CHECK(ckpt_seq_take(tst->ckp, FMT_SEQ_NODE, 0, 1, &wait, &first) == CN_OK && first == 1);
    // An entry that is taken over reloads its row from KS_SEQ.
    CN_CHECK(ckpt_seq_take(tst->ckp, FMT_SEQ_NODE, 1, 1, &wait, &first) == CN_OK && first == 2);
}

CN_TEST(u_ckpt_seq_table_full)
{
    struct ck_test *tst = &ck_test;
    CN_CHECK(ck_start(tst, 27, "C:\\ck.db") && ck_create(tst) && ck_recover(tst, 0) == CN_OK);
    CN_CHECK(buf_test_run(&tst->base, 1, seq_full_body, tst));
    // The full take asked for a checkpoint. After the checkpoint ends, the take goes through.
    uint32_t ticket = 0;
    CN_CHECK(ckpt_request(tst->ckp, CKPT_REASON_SEQ, &ticket) == CN_OK);
    while (!ckpt_reached(atomic_load(&tst->ckp->ended), ticket))
        os_park(&tst->ckp->ended, atomic_load(&tst->ckp->ended), 100);
    CN_CHECK(tst->ckp->ended_status == CN_OK);
    CN_CHECK(buf_test_run(&tst->base, 1, seq_after_body, tst));
    ck_stop(tst);
}

static void seq_named_body(void *arg, uint32_t, int *failed)
{
    struct txn *txn = arg;
    uint64_t first = 0;
    struct sch_wait_desc wait = {0};
    CN_CHECK(txn_seq_take(txn, FMT_SEQ_NODE, 1000, 1, &wait, &first) == CN_OK && first == 1);
}

static void seq_reload_body(void *arg, uint32_t, int *failed)
{
    struct ck_test *tst = arg;
    uint64_t first = 0;
    struct sch_wait_desc wait = {0};
    CN_CHECK(ckpt_seq_take(tst->ckp, FMT_SEQ_NODE, 1000, 1, &wait, &first) == CN_OK && first == 2);
}

/* A transaction took from a sequence that a checkpoint wrote, then as many others as the table holds moved: its commit
 * logs the value from the row, with no slot free. */
CN_TEST(u_ckpt_seq_commit_evicted)
{
    struct ck_test *tst = &ck_test;
    CN_CHECK(ck_start(tst, 32, "C:\\ck.db") && ck_create(tst) && ck_recover(tst, 0) == CN_OK);
    struct txn *txn = ck_txn_put(tst, 1, 100);
    CN_CHECK(txn != nullptr && buf_test_run(&tst->base, 1, seq_named_body, txn));
    CN_CHECK(ck_checkpoint(tst, CKPT_REASON_SEQ) == CN_OK);
    CN_CHECK(buf_test_run(&tst->base, 1, seq_fill_body, tst));
    CN_CHECK(ck_commit(tst, txn, nullptr) == CN_OK && ckpt_halted(tst->ckp) == CN_OK);
    CN_CHECK(ck_recover(tst, 0) == CN_OK && buf_test_run(&tst->base, 1, seq_reload_body, tst));
    ck_stop(tst);
}

/* A takes from G while B loads G, takes two values, flushes them and lets H take G's slot over: a switch to B at each
 * point of A's take in turn. */
struct seq_race {
    struct ck_test *tst;
    uint32_t k;
    _Atomic uint32_t go;
    bool a_done, b_late, evicted;
    uint64_t a_first, b_first;
};

enum : uint64_t { SEQ_RACE_G = 1000 };

/* ckpt_seq.c's home slot of a key. */
static uint32_t seq_home(const struct ckpt *ckp, uint16_t seq, uint64_t graph)
{
    uint64_t hash = (graph * 0x9E3779B97F4A7C15ull) ^ ((uint64_t)seq * 0xC2B2AE3D27D4EB4Full);
    return (uint32_t)((hash ^ hash >> 29) % ckp->n_seqs);
}

static uint32_t seq_slot_of(struct ckpt *ckp, uint64_t graph)
{
    enum : uint32_t { PER_SLAB = MEM_SLAB_BYTES / CKPT_SEQ_ENTRY_BYTES };
    for (uint32_t index = 0; index < ckp->n_seqs; index++) {
        const struct ckpt_seq *ent = (struct ckpt_seq *)ckp->seq_slab[index / PER_SLAB].ptr + index % PER_SLAB;
        if (ent->used && ent->seq == FMT_SEQ_NODE && ent->graph == graph) return index;
    }
    return UINT32_MAX;
}

static void seq_race_body(void *arg, uint32_t index, int *failed)
{
    struct seq_race *rc = arg;
    struct ckpt *ckp = rc->tst->ckp;
    struct sch_wait_desc wait = {0};
    if (index == 0) {
        static uint8_t points[64];
        atomic_store(&rc->go, 1);
        os_unpark_all(&rc->go);
        memset(points, 0, rc->k);
        points[rc->k] = 1;
        os_sim_schedule(points, rc->k + 1);
        CN_CHECK(ckpt_seq_take(ckp, FMT_SEQ_NODE, SEQ_RACE_G, 1, &wait, &rc->a_first) == CN_OK);
        rc->a_done = true;
        return;
    }
    while (atomic_load(&rc->go) == 0) os_park(&rc->go, 0, 100);
    rc->b_late = rc->a_done;
    CN_CHECK(ckpt_seq_take(ckp, FMT_SEQ_NODE, SEQ_RACE_G, 2, &wait, &rc->b_first) == CN_OK);
    // Nothing else leads: B flushes the moved values as a checkpoint's C2 does.
    CN_CHECK(ckpt_seq_upsert(ckp) == CN_OK);
    uint32_t slot = seq_slot_of(ckp, SEQ_RACE_G);
    if (slot == UINT32_MAX) return;
    uint64_t h = SEQ_RACE_G + 1;
    while (seq_home(ckp, FMT_SEQ_NODE, h) != slot) h++;
    uint64_t first = 0;
    CN_CHECK(ckpt_seq_take(ckp, FMT_SEQ_NODE, h, 1, &wait, &first) == CN_OK && first == 1);
    rc->evicted = !rc->a_done && seq_slot_of(ckp, h) == slot && seq_slot_of(ckp, SEQ_RACE_G) == UINT32_MAX;
}

static void seq_next_body(void *arg, uint32_t, int *failed)
{
    struct seq_race *rc = arg;
    struct sch_wait_desc wait = {0};
    uint64_t first = 0;
    CN_CHECK(ckpt_seq_take(rc->tst->ckp, FMT_SEQ_NODE, SEQ_RACE_G, 1, &wait, &first) == CN_OK);
    // A and B took disjoint values, and a later take is above both.
    const uint64_t a_end = rc->a_first + 1, b_end = rc->b_first + 2;
    CN_CHECK(a_end <= rc->b_first || b_end <= rc->a_first);
    CN_CHECK(first >= a_end && first >= b_end);
}

CN_TEST(u_ckpt_seq_miss_race)
{
    struct ck_test *tst = &ck_test;
    struct seq_race rc = {.tst = tst};
    uint32_t raced = 0;
    for (rc.k = 0; rc.k < 63 && *failed == 0; rc.k++) {
        CN_CHECK(ck_start_n(tst, 31, "C:\\ck.db", 2) && ck_create(tst) && ck_recover(tst, 0) == CN_OK);
        rc.go = 0;
        rc.a_done = rc.b_late = rc.evicted = false;
        os_sim_schedule(nullptr, 0);
        CN_CHECK(buf_test_run(&tst->base, 2, seq_race_body, &rc));
        os_sim_schedule(nullptr, 0);
        const bool disjoint = buf_test_run(&tst->base, 1, seq_next_body, &rc);
        if (!disjoint)
            printf("  switch at point %u of the take: A took %llu, B %llu\n", rc.k, (unsigned long long)rc.a_first,
                   (unsigned long long)rc.b_first);
        CN_CHECK(disjoint);
        ck_stop(tst);
        if (rc.b_late) break;
        raced += rc.evicted;
    }
    // Some switch fell inside A's take, and a later one after it.
    CN_CHECK(raced > 0 && rc.b_late);
}

/* Host thread: parks up to ms of simulated time for the checkpoint count to leave seen; whether it did. */
static bool ended_after(struct ck_test *tst, uint32_t seen, uint32_t ms)
{
    uint64_t until = os_now_monotonic_ns() + (uint64_t)ms * 1000000;
    for (uint64_t now = os_now_monotonic_ns(); now < until; now = os_now_monotonic_ns()) {
        if (atomic_load(&tst->ckp->ended) != seen) return true;
        os_park(&tst->ckp->ended, seen, (uint32_t)((until - now + 999999) / 1000000));
    }
    return atomic_load(&tst->ckp->ended) != seen;
}

/* With nothing else asking, a log that holds a commit is checkpointed 60 s after the last checkpoint, so a crash then
 * leaves a file a read-only open takes; an empty log is never checkpointed by time. */
CN_TEST(u_ckpt_timer)
{
    struct ck_test *tst = &ck_test;
    CN_CHECK(ck_start(tst, 29, "C:\\ck.db") && ck_create(tst) && ck_recover(tst, 0) == CN_OK);
    uint32_t seen = atomic_load(&tst->ckp->ended);
    CN_CHECK(!ended_after(tst, seen, 120000));
    // The open counts as a checkpoint more than 60 s ago, so the first batch's commit is checkpointed at once.
    struct txn *txn = ck_txn_put(tst, 1, 100);
    CN_CHECK(txn != nullptr && ck_commit(tst, txn, nullptr) == CN_OK);
    CN_CHECK(ended_after(tst, seen, 1000) && tst->ckp->ended_status == CN_OK && tst->ckp->log.next_block == 0);
    // A commit after that checkpoint waits the whole period.
    const uint64_t last = tst->ckp->last_ckpt_ns;
    seen = atomic_load(&tst->ckp->ended);
    txn = ck_txn_put(tst, 2, 100);
    CN_CHECK(txn != nullptr && ck_commit(tst, txn, nullptr) == CN_OK && tst->ckp->log.next_block > 0);
    CN_CHECK(!ended_after(tst, seen, 30000) && tst->ckp->log.next_block > 0);
    CN_CHECK(ended_after(tst, seen, 40000) && tst->ckp->ended_status == CN_OK && tst->ckp->log.next_block == 0);
    CN_CHECK(tst->ckp->last_ckpt_ns >= last + CKPT_TIMER_NS && atomic_load(&tst->ckp->timer_due_ns) == 0);
    seen = atomic_load(&tst->ckp->ended);
    CN_CHECK(!ended_after(tst, seen, 120000));
    // The process ends without closing: a read-only open finds nothing to replay.
    CN_CHECK(ck_recover(tst, CKPT_OPEN_READ_ONLY) == CN_OK && tst->info.batches == 0);
    ck_stop(tst);
}
