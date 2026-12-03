/* C1's throttle of new writers, on os_sim. */
#include "ck_test.h"
#include "txn_internal.h"

/* Host thread: commits n transactions of 100 values each, which leaves about 34 n dirty pages. */
static bool ck_dirty(struct ck_test *tst, uint64_t n)
{
    for (uint64_t i = 0; i < n; i++) {
        struct txn *txn = ck_txn_store(tst, i * 1000, 100, 900);
        if (txn == nullptr || ck_commit(tst, txn, nullptr) != CN_OK) return false;
    }
    return true;
}

static bool ck_gated(struct ck_test *tst)
{
    return (atomic_load(&ckpt_txn_mgr(tst->ckp)->gate_bits) & TXN_GATE_CKPT) != 0;
}

/* Host thread: until the checkpoint of ticket sets the throttle, false when it ended first. */
static bool ck_await_gate(struct ck_test *tst, uint32_t ticket)
{
    struct txn_mgr *mgr = ckpt_txn_mgr(tst->ckp);
    for (;;) {
        uint32_t seen = atomic_load(&mgr->wake_word);
        if (ck_gated(tst)) return true;
        if (ckpt_reached(atomic_load(&tst->ckp->ended), ticket)) return false;
        os_park(&mgr->wake_word, seen, 1);
    }
}

static cn_status ck_await_ticket(struct ck_test *tst, uint32_t ticket)
{
    for (;;) {
        uint32_t seen = atomic_load(&tst->ckp->ended);
        if (ckpt_reached(seen, ticket)) return tst->ckp->ended_status;
        os_park(&tst->ckp->ended, seen, 100);
    }
}

static bool ck_open_big_log(struct ck_test *tst, uint64_t seed, uint32_t n_workers)
{
    if (!ck_start_n(tst, seed, "C:\\ck.db", n_workers) || ck_attach(tst, true) != CN_OK) return false;
    tst->log_bytes = 32ull << 20;
    return buf_test_run(&tst->base, 1, create_body, tst) && tst->status == CN_OK && ck_recover(tst, 0) == CN_OK;
}

CN_TEST(u_ckpt_c1_throttle)
{
    struct ck_test *tst = &ck_test;
    CN_CHECK(ck_open_big_log(tst, 60, 2) && ck_dirty(tst, 20));
    struct txn_mgr *mgr = ckpt_txn_mgr(tst->ckp);
    struct txn *old = ck_txn_store(tst, 50000, 10, 900);
    uint32_t ticket = 0;
    CN_CHECK(old != nullptr && ckpt_request(tst->ckp, CKPT_REASON_LOG, &ticket) == CN_OK);
    CN_CHECK(ck_await_gate(tst, ticket));
    struct txn *txn = nullptr;
    CN_CHECK(txn_begin(mgr, TXN_READ_ONLY, nullptr, 1, &txn) == CN_OK);
    txn_rollback(txn);
    _Atomic uint32_t cancel = 1;
    txn = nullptr;
    CN_CHECK(txn_begin(mgr, 0, &cancel, 0, &txn) == CN_ERR_CANCELLED && txn == nullptr);
    // os_sim expires a timed park only once every thread waits, so while C1 cleans the begin times out or the gate
    // opens first; unit_txn's begin test times out on a gate that stays.
    cn_status got = txn_begin(mgr, 0, nullptr, 1, &txn);
    CN_CHECK(got == CN_ERR_BUSY ? txn == nullptr : got == CN_OK && !ck_gated(tst));
    if (got == CN_OK) txn_rollback(txn);
    txn = nullptr;
    // A begin waits until C1 ends, with at most CKPT_DIRTY_MAX pages dirty.
    CN_CHECK(txn_begin(mgr, 0, nullptr, UINT32_MAX, &txn) == CN_OK && !ck_gated(tst));
    struct buf_file_stats file;
    buf_file_stats(tst->base.pool, tst->slot, &file);
    uint64_t written = file.written, syncs = os_sim_calls(OS_SIM_CALL_SYNC);
    CN_CHECK(file.dirty <= CKPT_DIRTY_MAX);
    txn_rollback(txn);
    CN_CHECK(ck_await_ticket(tst, ticket) == CN_OK);
    buf_file_stats(tst->base.pool, tst->slot, &file);
    CN_CHECK(file.written - written <= CKPT_DIRTY_MAX && os_sim_calls(OS_SIM_CALL_SYNC) - syncs <= 3);
    CN_CHECK(ck_commit(tst, old, nullptr) == CN_OK);
    ck_stop(tst);
}

struct ck_writer {
    struct ck_test *tst;
    struct txn *txn;
    _Atomic uint32_t stop;
    uint64_t rounds;
    uint64_t put;
    bool open;
    mem_account account;
    struct base_error error;
    struct store_wstate wst;
    cn_status status;
};

/* Statements of 100 values, rewriting those ck_dirty stored, until told to stop; a put that waits resumes. */
static enum sch_turn_result writer_turn(void *state, struct sch_wait_desc *wait, cn_status *status)
{
    struct ck_writer *writer = state;
    const struct ck_test *tst = writer->tst;
    *status = CN_OK;
    if (!writer->open) {
        uint32_t stmt = 0;
        if (atomic_load(&writer->stop) != 0) return SCH_DONE;
        const struct run_ctx ctx = {.runtime = tst->base.runtime,
                                    .account = writer->account,
                                    .temp = tst->temp,
                                    .pool = tst->base.pool,
                                    .error = &writer->error};
        writer->status = txn_stmt_begin(writer->txn, true, &stmt);
        if (writer->status == CN_OK) writer->status = store_stmt_open(writer->txn, &ctx);
        if (writer->status != CN_OK) return SCH_DONE;
        writer->open = true;
        writer->put = 0;
        memset(&writer->wst, 0, sizeof writer->wst);
    }
    const val_ref value = {.tag = FMT_TAG_STRING, .u.s = {ck_value, 900}};
    while (writer->put < 100) {
        struct store_key key = {0};
        store_key_ids(&key, FMT_KS_NPROP, (const uint64_t[]){1, 5, writer->rounds % 20 * 1000 + writer->put}, 3);
        writer->status = store_put(writer->txn, &writer->wst, wait, store_key_slice(&key), &value);
        if (writer->status == CN_WAIT) return SCH_WAIT;
        if (writer->status != CN_OK) break;
        memset(&writer->wst, 0, sizeof writer->wst);
        writer->put++;
    }
    writer->status = txn_stmt_end(writer->txn, writer->status);
    writer->open = false;
    writer->rounds++;
    return writer->status == CN_OK ? SCH_AGAIN : SCH_DONE;
}

CN_TEST(u_ckpt_c1_bound)
{
    struct ck_test *tst = &ck_test;
    CN_CHECK(ck_open_big_log(tst, 62, 2) && ck_dirty(tst, 20));
    struct ck_writer writer = {.tst = tst, .txn = ck_txn_store(tst, 50000, 1, 900)};
    struct txn_mgr *mgr = ckpt_txn_mgr(tst->ckp);
    struct buf_stats pool;
    struct buf_file_stats file;
    buf_stats_read(tst->base.pool, &pool);
    buf_file_stats(tst->base.pool, tst->slot, &file);
    uint64_t written = file.written;
    struct sch_owner *owner = nullptr;
    struct sch_task *task = nullptr;
    uint32_t ticket = 0;
    CN_CHECK(mem_account_open(tst->base.runtime, 2, 4, &writer.account) == CN_OK);
    CN_CHECK(writer.txn != nullptr && sch_owner_open(tst->base.sch, SCH_TICKETS_DEFAULT, nullptr, &owner) == CN_OK);
    CN_CHECK(sch_task_spawn(tst->base.sch, owner, SCH_CLASS_STATEMENT, writer_turn, &writer, &task) == CN_OK);
    CN_CHECK(ckpt_request(tst->ckp, CKPT_REASON_LOG, &ticket) == CN_OK && ck_await_gate(tst, ticket));
    for (uint32_t seen = atomic_load(&mgr->wake_word); ck_gated(tst); seen = atomic_load(&mgr->wake_word))
        os_park(&mgr->wake_word, seen, 1);
    // C1 ends within one pass over the frames resident when it started, whatever the writer does meanwhile.
    buf_file_stats(tst->base.pool, tst->slot, &file);
    CN_CHECK(file.written - written <= pool.frames_resident + 64);
    atomic_store(&writer.stop, 1);
    sch_owner_close(tst->base.sch, owner);
    cn_status ended = ck_await_ticket(tst, ticket);
    CN_CHECK(writer.status == CN_OK && ended == CN_OK);
    txn_rollback(writer.txn);
    mem_account_close(tst->base.runtime, writer.account);
    ck_stop(tst);
}

CN_TEST(u_ckpt_throttle_exempt)
{
    struct ck_test *tst = &ck_test;
    CN_CHECK(ck_open_big_log(tst, 61, 1) && ck_dirty(tst, 20));
    struct txn_mgr *mgr = ckpt_txn_mgr(tst->ckp);
    // A pin sends this commit down the checkpoint path, whose own C1 throttles and whose system work never waits.
    struct txn *pinned = ck_txn_store(tst, 50000, 10, 900);
    CN_CHECK(pinned != nullptr && ckpt_pin_add(tst->ckp, 7, pinned) == CN_OK);
    uint32_t ticket = 0;
    CN_CHECK(ckpt_request(tst->ckp, CKPT_REASON_LOG, &ticket) == CN_OK && ck_await_gate(tst, ticket));
    struct txn *sys = nullptr;
    CN_CHECK(txn_system_begin(mgr, &sys) == CN_OK);
    txn_system_end(sys);
    CN_CHECK(ck_commit(tst, pinned, nullptr) == CN_OK && tst->ckp->root.n_pins == 1);
    CN_CHECK(ck_await_ticket(tst, ticket) == CN_OK);
    ck_stop(tst);
}
