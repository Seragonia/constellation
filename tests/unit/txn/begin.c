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
    struct sch_wait_desc wait = {0};
    for (uint32_t i = 0; i < 3; i++) {
        gate_bits(mgr, sets[i], true);
        CN_CHECK(txn_begin_task(mgr, 0, 0, nullptr, &wait, &txn) == CN_WAIT && txn == nullptr);
        CN_CHECK(txn_begin_task(mgr, TXN_SERIALIZABLE, 0, nullptr, &wait, &txn) == CN_WAIT && txn == nullptr);
        // Readers, transactions already begun and the next transaction of a statement that commits as it goes never
        // wait.
        CN_CHECK(txn_begin(mgr, TXN_READ_ONLY, nullptr, 1, &reader) == CN_OK);
        txn_rollback(reader);
        CN_CHECK(txn_stmt_begin(old, true, &stmt_no) == CN_OK && txn_stmt_end(old, CN_OK) == CN_OK);
        CN_CHECK(txn_begin(mgr, TXN_AUTOCOMMIT | TXN_CONTINUES, nullptr, 1, &txn) == CN_OK);
        txn_rollback(txn);
        if (i == 2) {
            gate_bits(mgr, TXN_GATE_DELTA, false);
            CN_CHECK(txn_begin_task(mgr, 0, 0, nullptr, &wait, &txn) == CN_WAIT);
        }
        gate_bits(mgr, sets[i], false);
        CN_CHECK(txn_begin(mgr, 0, nullptr, 1, &txn) == CN_OK);
        txn_rollback(txn);
    }
    txn_rollback(old);
    // A bit with a status returns it, and a cancel ends the wait.
    txn_begin_gate_set(mgr, TXN_GATE_DELTA, true, CN_ERR_DISK_FULL);
    CN_CHECK(txn_begin(mgr, 0, nullptr, 1000, &txn) == CN_ERR_DISK_FULL && txn == nullptr);
    txn_begin_gate_set(mgr, TXN_GATE_DELTA, true, CN_OK);
    _Atomic uint32_t cancel = 1;
    CN_CHECK(txn_begin(mgr, 0, &cancel, 1000, &txn) == CN_ERR_CANCELLED && txn == nullptr);
    txn_begin_gate_set(mgr, TXN_GATE_DELTA, false, CN_OK);
    CN_CHECK(txn_begin(mgr, TXN_AUTOCOMMIT, nullptr, 1, &old) == CN_OK);
    CN_CHECK(txn_rebuild_fence(old, false) == CN_OK);
    CN_CHECK(txn_begin_task(mgr, 0, 0, nullptr, &wait, &txn) == CN_WAIT && wait.word);
    CN_CHECK(txn_begin(mgr, 0, nullptr, 1, &txn) == CN_ERR_BUSY);
    CN_CHECK(txn_begin(mgr, 0, &cancel, 1000, &txn) == CN_ERR_CANCELLED);
    CN_CHECK(txn_begin(mgr, TXN_READ_ONLY, nullptr, 1, &reader) == CN_OK);
    txn_rollback(reader);
    txn_rebuild_cancel(old);
    CN_CHECK(txn_begin(mgr, 0, nullptr, 1, &txn) == CN_OK);
    txn_rollback(txn);
    txn_rollback(old);
    // A clear from a worker wakes a parked BEGIN, and the time the gate held it does not count toward its 1 ms busy
    // timeout.
    txn_begin_gate_set(mgr, TXN_GATE_CKPT, true, CN_OK);
    struct sch_owner *owner = nullptr;
    struct sch_task *task = nullptr;
    CN_CHECK(sch_owner_open(test->b.s.base.sch, SCH_TICKETS_DEFAULT, nullptr, &owner) == CN_OK);
    CN_CHECK(sch_task_spawn(test->b.s.base.sch, owner, SCH_CLASS_STATEMENT, clear_turn, test, &task) == CN_OK);
    uint64_t start = os_now_monotonic_ns();
    atomic_store_explicit(&clear_go, 1, memory_order_release);
    cn_status status = txn_begin(mgr, 0, nullptr, 1, &txn);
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

/* Every head is a reader on its own epoch: publications still never wait, and all slots come back. */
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
    // Every slot free again: table fills again.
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

static void rebuild_release(void *, uint32_t) {}

/* A rebuild whose installation started, over the live delta without the versions it folded. */
static cn_status rebuild_install(struct txn_test *test, struct txn **out)
{
    mem_account account = 0;
    mem_slab slab;
    CN_TRY(mem_account_open(test->b.s.base.runtime, 1, 1, &account));
    CN_TRY(mem_slab_get(test->b.s.base.runtime, account, &slab));
    struct txn_rebuild *build = slab.ptr;
    memset(build, 0, sizeof *build);
    build->account = account;
    build->release = rebuild_release;
    CN_TRY(txn_begin(test->mgr, 0, nullptr, 1, out));
    txn_rebuild_set(*out, build);
    CN_TRY(txn_rebuild_fence(*out, true));
    views_publish(test);
    bt_tree_init(&test->mgr->delta, &(const struct fmt_tree_ref){.leaf_kind = FMT_PAGE_LEAF_SLOTTED}, BT_TREE_ID_DELTA,
                 0);
    return CN_OK;
}

static void rebuild_body(void *arg, uint32_t, int *failed)
{
    struct txn_test *test = arg;
    struct txn_mgr *mgr = test->mgr;
    struct txn *txn = nullptr, *reader = nullptr;
    struct sch_wait_desc wait = {0};
    CN_CHECK(txn_begin(mgr, 0, nullptr, 1, &txn) == CN_OK && txn_test_write(test, txn, 1, 7) == CN_OK &&
             txn_test_commit(test, txn) == CN_OK);
    CN_CHECK(rebuild_install(test, &txn) == CN_OK);
    CN_CHECK(txn_begin_task(mgr, TXN_READ_ONLY, 0, nullptr, &wait, &reader) == CN_WAIT);
    // The installation failed: readers and writers that start later see the rows before it.
    txn_rollback(txn);
    CN_CHECK(txn_begin(mgr, TXN_READ_ONLY, nullptr, 1, &reader) == CN_OK && txn_test_read(test, reader, 1) == 7);
    txn_rollback(reader);
    CN_CHECK(txn_begin(mgr, 0, nullptr, 1, &txn) == CN_OK && txn_test_read(test, txn, 1) == 7);
    txn_rollback(txn);
}

CN_TEST(u_txn_rebuild_install_fails)
{
    struct txn_test *test = &begin_test;
    CN_CHECK(txn_test_start(test, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test->b.s.base, 1, rebuild_body, test));
    txn_test_stop(test);
}

static void ids_body(void *arg, uint32_t, int *failed)
{
    struct txn_test *test = arg;
    struct txn_mgr *mgr = test->mgr;
    struct txn *txn = nullptr, *reader = nullptr;
    uint32_t stmt_no;
    // Statements 2^32 - 3 and 2^32 - 2 write and read their own versions, and the next statement is refused.
    CN_CHECK(txn_begin(mgr, 0, nullptr, 1, &txn) == CN_OK);
    txn->stmt = UINT32_MAX - 3;
    CN_CHECK(txn_test_write(test, txn, 1, 7) == CN_OK && txn_stmt(txn) == UINT32_MAX - 2 &&
             txn_test_read(test, txn, 1) == 7);
    CN_CHECK(txn_test_write(test, txn, 1, 8) == CN_OK && txn_stmt(txn) == TXN_STMT_MAX &&
             txn_test_read(test, txn, 1) == 8);
    CN_CHECK(txn_stmt_begin(txn, false, &stmt_no) == CN_ERR_TXN_ABORTED &&
             txn_commit_prepare(txn) == CN_ERR_TXN_ABORTED);
    txn_rollback(txn);
    // The last four ids commit, and the next writer is refused at its first write while readers continue.
    atomic_store(&mgr->next_txn_id, TXN_ID_MAX_NEXT - 4);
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

struct begin_job {
    struct txn_mgr *mgr;
    const _Atomic uint32_t *cancel;
    struct view *view;
    uint64_t snapshot;
    mem_account account;
    _Atomic uint32_t turns;
    cn_status first;
    cn_status status;
    struct txn *txn;
};

/* The BEGIN of a task: a writer, or a reader on view when one is set. */
static enum sch_turn_result begin_turn(void *state, struct sch_wait_desc *wait, cn_status *status)
{
    struct begin_job *job = state;
    cn_status got = job->view != nullptr
                        ? txn_begin_view_task(job->mgr, job->view, job->snapshot, job->cancel, wait, &job->txn)
                        : txn_begin_task(job->mgr, 0, job->account, job->cancel, wait, &job->txn);
    if (atomic_load_explicit(&job->turns, memory_order_relaxed) == 0) job->first = got;
    atomic_fetch_add_explicit(&job->turns, 1, memory_order_release);
    if (got == CN_WAIT) return SCH_WAIT;
    job->status = got;
    *status = got;
    return SCH_DONE;
}

/* Spawns job's task, lets it wait, runs release, and returns once the task has ended. */
static void begin_job_run(struct txn_test *test, struct begin_job *job, _Atomic uint32_t *cancel,
                          void (*release)(struct txn_test *, void *), void *ctx)
{
    struct sch *sch = test->b.s.base.sch;
    struct sch_owner *owner = nullptr;
    struct sch_task *task = nullptr;
    if (sch_owner_open(sch, SCH_TICKETS_DEFAULT, cancel, &owner) != CN_OK) return;
    if (sch_task_spawn(sch, owner, SCH_CLASS_STATEMENT, begin_turn, job, &task) == CN_OK) {
        while (atomic_load_explicit(&job->turns, memory_order_acquire) == 0) {
        }
        release(test, ctx);
    }
    sch_owner_close(sch, owner);
}

static void gate_clear(struct txn_test *test, void *)
{
    txn_begin_gate_set(test->mgr, TXN_GATE_CKPT, false, CN_OK);
}

static void head_free(struct txn_test *, void *ctx)
{
    txn_rollback(ctx);
}

static void owner_cancel(struct txn_test *test, void *ctx)
{
    _Atomic uint32_t *cancel = ctx;
    atomic_fetch_or_explicit(cancel, 1, memory_order_release);
    sch_wake(test->b.s.base.sch, cancel);
}

CN_TEST(u_txn_begin_task)
{
    struct txn_test *test = &begin_test;
    CN_CHECK(txn_test_start(test, 0) == CN_OK);
    struct txn_mgr *mgr = test->mgr;
    mem_account account = 0;
    CN_CHECK(mem_account_open(test->b.s.base.runtime, TXN_RW_SLABS, TXN_RW_SLABS, &account) == CN_OK);
    struct sch_wait_desc wait = {0};
    struct txn *txn = nullptr, *reader = nullptr;
    // A gate arms the wait on the word of the manager, the status of a gate refuses, a cancel ends the wait, and
    // readers pass.
    txn_begin_gate_set(mgr, TXN_GATE_CKPT, true, CN_OK);
    CN_CHECK(txn_begin_task(mgr, 0, account, nullptr, &wait, &txn) == CN_WAIT && txn == nullptr);
    CN_CHECK(wait.word == &mgr->wake_word && wait.value == atomic_load_explicit(&mgr->wake_word, memory_order_relaxed));
    _Atomic uint32_t cancelled = 1;
    CN_CHECK(txn_begin_task(mgr, 0, account, &cancelled, &wait, &txn) == CN_ERR_CANCELLED && txn == nullptr);
    CN_CHECK(txn_begin_task(mgr, TXN_READ_ONLY, 0, nullptr, &wait, &reader) == CN_OK);
    txn_begin_gate_set(mgr, TXN_GATE_DELTA, true, CN_ERR_DISK_FULL);
    CN_CHECK(txn_begin_task(mgr, 0, account, nullptr, &wait, &txn) == CN_ERR_DISK_FULL && txn == nullptr);
    txn_begin_gate_set(mgr, TXN_GATE_DELTA, false, CN_OK);
    // A task waits on the gate and resumes when the clear changes the word.
    struct begin_job writer = {.mgr = mgr, .account = account};
    begin_job_run(test, &writer, nullptr, gate_clear, nullptr);
    CN_CHECK(writer.first == CN_WAIT && writer.status == CN_OK && writer.txn != nullptr);
    txn_rollback(writer.txn);
    // With the table full, the BEGIN of a view waits for a free head and reads at the csn of the view.
    static struct txn *readers[4096];
    // The reader holds the last head.
    uint32_t n = mgr->heads_max - 1, last = n - 1;
    CN_CHECK(n >= 1 && n <= 4096);
    for (uint32_t i = 0; i < n; i++)
        CN_CHECK(txn_begin_task(mgr, TXN_READ_ONLY, 0, nullptr, &wait, &readers[i]) == CN_OK);
    struct begin_job viewer = {.mgr = mgr, .view = txn_view(reader), .snapshot = txn_snapshot(reader)};
    begin_job_run(test, &viewer, nullptr, head_free, readers[last]);
    CN_CHECK(viewer.first == CN_WAIT && viewer.status == CN_OK);
    CN_CHECK(txn_view(viewer.txn) == txn_view(reader) && txn_snapshot(viewer.txn) == txn_snapshot(reader));
    txn_rollback(viewer.txn);
    // A cancel while the task waits wakes it, and its BEGIN returns CN_ERR_CANCELLED.
    CN_CHECK(txn_begin_task(mgr, TXN_READ_ONLY, 0, nullptr, &wait, &readers[last]) == CN_OK);
    _Atomic uint32_t cancel = 0;
    struct begin_job stopped = {.mgr = mgr, .cancel = &cancel, .account = account};
    begin_job_run(test, &stopped, &cancel, owner_cancel, &cancel);
    CN_CHECK(stopped.first == CN_WAIT && stopped.status == CN_ERR_CANCELLED && stopped.txn == nullptr);
    for (uint32_t i = 0; i < n; i++) txn_rollback(readers[i]);
    txn_rollback(reader);
    mem_account_close(test->b.s.base.runtime, account);
    CN_CHECK(mgr->n_heads == 0);
    txn_test_stop(test);
}
