/* Status reads that fail, and failures at each fallible call when the manager opens and during the life of a redo
 * list. */
#include "os_sim.h"
#include "txn_test.h"

static struct txn_test fault_test;
static uint8_t big[60000];

static struct txn *begin(struct txn_test *test, uint32_t flags)
{
    struct txn *txn = nullptr;
    return txn_begin(test->mgr, flags, nullptr, 1, &txn) == CN_OK ? txn : nullptr;
}

static void fail_next(uint32_t call_class)
{
    os_sim_fail_nth(call_class, os_sim_calls(call_class) + 1, OS_SIM_FAIL, CN_ERR_IO, false);
}

/* The page that holds the status rows is not resident and its next read fails. */
static bool status_page_fails(struct txn_test *test)
{
    if (!txn_test_evict(test, test->b.meta.tree.ref.root)) return false;
    for (uint32_t i = 0; i < test->mgr->cache.n_slabs; i++) memset(test->mgr->cache.slabs[i], 0, MEM_SLAB_BYTES);
    fail_next(OS_SIM_CALL_READ);
    return true;
}

static void status_body(void *arg, uint32_t, int *failed)
{
    struct txn_test *test = arg;
    struct txn *writer = begin(test, 0);
    CN_CHECK(writer != nullptr && txn_test_write(test, writer, 1, 11) == CN_OK);
    uint64_t wid = txn_id(writer);
    CN_CHECK(txn_test_commit(test, writer) == CN_OK);
    struct txn *reader = begin(test, TXN_READ_ONLY), *other = begin(test, 0);
    CN_CHECK(reader != nullptr && other != nullptr);
    // A status lookup.
    struct txn_status outcome;
    CN_CHECK(status_page_fails(test));
    CN_CHECK(txn_status_get(reader, wid, false, &outcome) == CN_ERR_IO);
    CN_CHECK(txn_status_get(reader, wid, false, &outcome) == CN_OK && outcome.state == TXN_COMMITTED &&
             outcome.csn == 1);
    // On the error, a visibility check neither hides nor shows the version.
    bool visible = true;
    uint64_t csn = 7;
    CN_CHECK(status_page_fails(test));
    CN_CHECK(txn_version_visible(reader, wid, 1, false, &visible, &csn) == CN_ERR_IO && !visible && csn == 0);
    CN_CHECK(txn_version_visible(reader, wid, 1, false, &visible, &csn) == CN_OK && visible && csn == 1);
    // An install walk: the guarded lookup misses, its read fails, and the statement fails. A new writer installs.
    CN_CHECK(status_page_fails(test));
    CN_CHECK(txn_test_write(test, other, 1, 12) == CN_ERR_IO);
    uint32_t stmt_no;
    CN_CHECK(txn_stmt_begin(other, true, &stmt_no) == CN_ERR_TXN_ABORTED);
    txn_rollback(other);
    CN_CHECK(txn_test_read(test, reader, 1) == 11);
    struct txn *third = begin(test, 0);
    CN_CHECK(third != nullptr && txn_test_write(test, third, 1, 13) == CN_OK && txn_test_commit(test, third) == CN_OK);
    CN_CHECK(txn_test_read(test, reader, 1) == 11);
    txn_rollback(reader);
}

CN_TEST(u_txn_status_read_error)
{
    struct txn_test *test = &fault_test;
    os_sim_reset(1);
    CN_CHECK(txn_test_start(test, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test->b.s.base, 1, status_body, test));
    txn_test_stop(test);
}

static uint64_t extents_used(struct txn_test *test)
{
    struct tmp_stats stats;
    tmp_space_stats(test->b.temp, &stats);
    return stats.extents_used;
}

/* The whole life of a writer's redo list: appends past several extents, the seal, and a full read back. Returns the
 * first error. */
static cn_status redo_life(struct txn_test *test, int *failed)
{
    struct txn *txn = begin(test, 0);
    if (txn == nullptr) return CN_ERR_INTERNAL;
    uint32_t stmt_no;
    cn_status status = txn_stmt_begin(txn, true, &stmt_no);
    uint8_t key[TXN_TEST_KEY];
    big[0] = FMT_TAG_BYTES;
    for (uint64_t i = 0; i < 5 && status == CN_OK; i++)
        status = txn_redo_append(txn, FMT_REC_PUT, txn_test_key(key, i), (cn_slice){big, sizeof big}, false, 0);
    // A failed append fails the transaction at once, whatever the statement does with the error.
    if (status != CN_OK &&
        txn_redo_append(txn, FMT_REC_DEL, txn_test_key(key, 9), (cn_slice){0}, false, 0) != CN_ERR_TXN_ABORTED)
        *failed = 1;
    status = txn_stmt_end(txn, status);
    if (status == CN_OK) status = txn_commit_prepare(txn);
    struct txn_redo_iter iter = {0};
    if (status == CN_OK) status = txn_redo_iter_open(txn, &iter);
    struct txn_redo_rec rec;
    uint32_t records = 0;
    while (status == CN_OK && (status = txn_redo_iter_next(&iter, &rec)) == CN_OK) records++;
    txn_redo_iter_close(&iter);
    if (status == CN_EOF) status = records == 5 ? CN_OK : CN_ERR_INTERNAL;
    txn_rollback(txn);
    return status;
}

static void sweep_body(void *arg, uint32_t, int *failed)
{
    struct txn_test *test = arg;
    uint64_t start = extents_used(test);
    // Count the writes and reads of a clean life, then fail each in turn.
    const uint32_t classes[] = {OS_SIM_CALL_WRITE, OS_SIM_CALL_READ};
    for (uint32_t cls = 0; cls < 2; cls++) {
        uint64_t before = os_sim_calls(classes[cls]);
        CN_CHECK(redo_life(test, failed) == CN_OK && extents_used(test) == start);
        uint64_t calls = os_sim_calls(classes[cls]) - before;
        for (uint64_t nth = 1; nth <= calls; nth++) {
            os_sim_fail_nth(classes[cls], os_sim_calls(classes[cls]) + nth, OS_SIM_FAIL, CN_ERR_IO, false);
            CN_CHECK(redo_life(test, failed) != CN_OK && extents_used(test) == start);
            CN_CHECK(redo_life(test, failed) == CN_OK && extents_used(test) == start);
        }
    }
}

CN_TEST(f_txn_cleanup_sweep)
{
    struct txn_test *test = &fault_test;
    os_sim_reset(2);
    CN_CHECK(txn_test_start(test, 0) == CN_OK);
    // The manager's open fails at each slab commit and at the entropy read, and gives back every slab.
    struct mem_stats stats;
    txn_mgr_close(test->mgr);
    mem_stats_read(test->b.s.base.runtime, &stats);
    uint32_t fixed = stats.used_slabs[MEM_ACC_FIXED];
    const struct txn_config config = txn_test_config(test);
    fail_next(OS_SIM_CALL_RANDOM);
    CN_CHECK(txn_mgr_open(&config, &test->mgr) == CN_ERR_IO && test->mgr == nullptr);
    uint64_t before = os_sim_calls(OS_SIM_CALL_COMMIT);
    CN_CHECK(txn_mgr_open(&config, &test->mgr) == CN_OK);
    uint64_t commits = os_sim_calls(OS_SIM_CALL_COMMIT) - before;
    txn_mgr_close(test->mgr);
    for (uint64_t nth = 1; nth <= commits; nth++) {
        os_sim_fail_nth(OS_SIM_CALL_COMMIT, os_sim_calls(OS_SIM_CALL_COMMIT) + nth, OS_SIM_FAIL, CN_ERR_MEMORY_LIMIT,
                        false);
        CN_CHECK(txn_mgr_open(&config, &test->mgr) != CN_OK && test->mgr == nullptr);
        mem_stats_read(test->b.s.base.runtime, &stats);
        CN_CHECK(stats.used_slabs[MEM_ACC_FIXED] == fixed);
    }
    CN_CHECK(txn_mgr_open(&config, &test->mgr) == CN_OK);
    CN_CHECK(buf_test_run(&test->b.s.base, 1, sweep_body, test));
    txn_test_stop(test);
}
