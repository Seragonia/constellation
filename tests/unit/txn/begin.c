/* BEGIN: the gate bits, the table limit with every view pinned, and the id and statement counters at their ends. */
#include "txn_test.h"

static struct txn_test begin_test;
static _Atomic uint32_t clear_go;

static enum sch_turn_result clear_turn(void *state, struct sch_wait_desc *, cn_status *status)
{
    struct txn_test *test = state;
    while (atomic_load_explicit(&clear_go, memory_order_acquire) == 0) {
    }
    // Long enough for the host to park at least once.
    for (uint64_t until = os_now_monotonic_ns() + 20000000; os_now_monotonic_ns() < until;) {
    }
    txn_begin_gate_set(test->mgr, TXN_GATE_CKPT, false, CN_OK);
    *status = CN_OK;
    return SCH_DONE;
}

static void gate_bits(struct txn_mgr *mgr, uint32_t bits, bool set)
{
    for (uint32_t bit = TXN_GATE_DELTA; bit <= TXN_GATE_CKPT; bit <<= 1)
        if ((bits & bit) != 0) txn_begin_gate_set(mgr, bit, set, CN_OK);
}

CN_TEST(u_txn_begin_gate)
{
    struct txn_test *test = &begin_test;
    CN_CHECK(txn_test_start(test, 0) == CN_OK);
    struct txn_mgr *mgr = test->mgr;
    struct txn *txn = nullptr, *reader = nullptr, *old = nullptr;
    uint32_t stmt_no;
    CN_CHECK(txn_begin(mgr, 0, nullptr, 1, &old) == CN_OK);
    const uint32_t sets[] = {TXN_GATE_DELTA, TXN_GATE_CKPT, TXN_GATE_DELTA | TXN_GATE_CKPT};
    for (uint32_t i = 0; i < 3; i++) {
        gate_bits(mgr, sets[i], true);
        CN_CHECK(txn_begin(mgr, 0, nullptr, 1, &txn) == CN_ERR_BUSY && txn == nullptr);
        CN_CHECK(txn_begin(mgr, TXN_SERIALIZABLE, nullptr, 3, &txn) == CN_ERR_BUSY && txn == nullptr);
        // Readers and transactions already begun never wait.
        CN_CHECK(txn_begin(mgr, TXN_READ_ONLY, nullptr, 1, &reader) == CN_OK);
        txn_rollback(reader);
        CN_CHECK(txn_stmt_begin(old, true, &stmt_no) == CN_OK && txn_stmt_end(old, CN_OK) == CN_OK);
        if (i == 2) {
            gate_bits(mgr, TXN_GATE_DELTA, false);
            CN_CHECK(txn_begin(mgr, 0, nullptr, 1, &txn) == CN_ERR_BUSY);
        }
        gate_bits(mgr, sets[i], false);
        CN_CHECK(txn_begin(mgr, 0, nullptr, 1, &txn) == CN_OK);
        txn_rollback(txn);
    }
    txn_rollback(old);
    // A bit with a status returns it; a cancel ends the wait.
    txn_begin_gate_set(mgr, TXN_GATE_DELTA, true, CN_ERR_DISK_FULL);
    CN_CHECK(txn_begin(mgr, 0, nullptr, 1000, &txn) == CN_ERR_DISK_FULL && txn == nullptr);
    txn_begin_gate_set(mgr, TXN_GATE_DELTA, true, CN_OK);
    _Atomic uint32_t cancel = 1;
    CN_CHECK(txn_begin(mgr, 0, &cancel, 1000, &txn) == CN_ERR_CANCELLED && txn == nullptr);
    txn_begin_gate_set(mgr, TXN_GATE_DELTA, false, CN_OK);
    // A clear from a worker wakes a parked BEGIN.
    txn_begin_gate_set(mgr, TXN_GATE_CKPT, true, CN_OK);
    struct sch_owner *owner = nullptr;
    struct sch_task *task = nullptr;
    CN_CHECK(sch_owner_open(test->b.s.base.sch, SCH_TICKETS_DEFAULT, nullptr, &owner) == CN_OK);
    CN_CHECK(sch_task_spawn(test->b.s.base.sch, owner, SCH_CLASS_STATEMENT, clear_turn, test, &task) == CN_OK);
    uint64_t start = os_now_monotonic_ns();
    atomic_store_explicit(&clear_go, 1, memory_order_release);
    cn_status status = txn_begin(mgr, 0, nullptr, 10000, &txn);
    uint64_t waited = os_now_monotonic_ns() - start;
    sch_owner_close(test->b.s.base.sch, owner);
    CN_CHECK(status == CN_OK && waited >= 20000000);
    txn_rollback(txn);
    CN_CHECK(mgr->n_heads == 0 && mgr->heads.free_objects != nullptr);
    txn_test_stop(test);
}

static void views_publish(struct txn_test *test)
{
    buf_pool *pool = bt_test_pool(&test->b);
    sch_gate_freeze(&test->b.s.gate);
    buf_epoch_advance(pool, test->b.s.file.slot);
    txn_view_publish(test->mgr, buf_epoch(pool, test->b.s.file.slot));
    sch_gate_release(&test->b.s.gate);
}

/* Every head a reader on its own epoch: publications still never wait, and all slots come back. */
static void views_body(void *arg, uint32_t, int *failed)
{
    struct txn_test *test = arg;
    struct txn_mgr *mgr = test->mgr;
    static struct txn *readers[4096];
    static uint64_t epochs[4096];
    uint32_t n = mgr->heads_max;
    CN_CHECK(n <= 4096);
    for (uint32_t i = 0; i < n; i++) {
        CN_CHECK(txn_begin(mgr, TXN_READ_ONLY, nullptr, 1, &readers[i]) == CN_OK);
        views_publish(test);
    }
    struct txn *txn = nullptr;
    CN_CHECK(txn_begin(mgr, TXN_READ_ONLY, nullptr, 1, &txn) == CN_ERR_BUSY);
    CN_CHECK(txn_begin(mgr, 0, nullptr, 1, &txn) == CN_ERR_BUSY);
    for (uint32_t i = 0; i < 4; i++) views_publish(test);
    CN_CHECK(txn_view_epochs(mgr, epochs, 4096) == n);
    for (uint32_t i = 1; i < n; i++) CN_CHECK(epochs[i - 1] < epochs[i]);
    for (uint32_t i = 0; i < n; i++) {
        CN_CHECK(txn_view(readers[i])->frozen && txn_view(readers[i])->epoch == epochs[i]);
        txn_rollback(readers[i]);
    }
    CN_CHECK(txn_view_epochs(mgr, epochs, 4096) == 0);
    // Every slot is free again: the table fills once more.
    for (uint32_t i = 0; i < n; i++) {
        CN_CHECK(txn_begin(mgr, TXN_READ_ONLY, nullptr, 1, &readers[i]) == CN_OK);
        views_publish(test);
    }
    for (uint32_t i = 0; i < n; i++) txn_rollback(readers[i]);
}

CN_TEST(u_txn_views_never_wait)
{
    struct txn_test *test = &begin_test;
    CN_CHECK(txn_test_start(test, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test->b.s.base, 1, views_body, test));
    txn_test_stop(test);
}

static void ids_body(void *arg, uint32_t, int *failed)
{
    struct txn_test *test = arg;
    struct txn_mgr *mgr = test->mgr;
    struct txn *txn = nullptr, *reader = nullptr;
    uint32_t stmt_no;
    // Statements 2^32 - 3 and 2^32 - 2 write and read their own versions; the next statement is refused.
    CN_CHECK(txn_begin(mgr, 0, nullptr, 1, &txn) == CN_OK);
    txn->stmt = UINT32_MAX - 3;
    CN_CHECK(txn_test_write(test, txn, 1, 7) == CN_OK && txn_stmt(txn) == UINT32_MAX - 2 &&
             txn_test_read(test, txn, 1) == 7);
    CN_CHECK(txn_test_write(test, txn, 1, 8) == CN_OK && txn_stmt(txn) == TXN_STMT_MAX &&
             txn_test_read(test, txn, 1) == 8);
    CN_CHECK(txn_stmt_begin(txn, false, &stmt_no) == CN_ERR_TXN_ABORTED &&
             txn_commit_prepare(txn) == CN_ERR_TXN_ABORTED);
    txn_rollback(txn);
    // The last four ids commit; the next writer is refused at its first write while readers continue.
    txn_counter_raise(mgr, FMT_SEQ_TXN, TXN_ID_MAX_NEXT - 4);
    for (uint64_t i = 0; i < 4; i++) {
        CN_CHECK(txn_begin(mgr, 0, nullptr, 1, &txn) == CN_OK && txn_test_write(test, txn, 2 + i, (uint8_t)i) == CN_OK);
        CN_CHECK(txn_id(txn) == TXN_ID_MAX_NEXT - 4 + i && txn_test_commit(test, txn) == CN_OK);
    }
    CN_CHECK(txn_begin(mgr, 0, nullptr, 1, &txn) == CN_OK);
    CN_CHECK(txn_stmt_begin(txn, true, &stmt_no) == CN_ERR_ID_SPACE && txn_id(txn) == 0);
    CN_CHECK(txn_stmt_begin(txn, false, &stmt_no) == CN_OK && txn_stmt_end(txn, CN_OK) == CN_OK);
    txn_rollback(txn);
    CN_CHECK(txn_begin(mgr, TXN_READ_ONLY, nullptr, 1, &reader) == CN_OK);
    for (uint64_t i = 0; i < 4; i++) CN_CHECK(txn_test_read(test, reader, 2 + i) == (int)i);
    txn_rollback(reader);
}

CN_TEST(u_txn_ids_near_limit)
{
    struct txn_test *test = &begin_test;
    CN_CHECK(txn_test_start(test, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test->b.s.base, 1, ids_body, test));
    txn_test_stop(test);
}
