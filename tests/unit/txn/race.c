/* Writers on four threads increment shared counters: the first committer wins, so no increment is lost. */
#include "txn_test.h"

enum : uint32_t { RACE_NODES = 3, RACE_TXNS = 40 };

static struct txn_test race_test;
static _Atomic uint32_t race_lock;
static _Atomic uint32_t race_commits[RACE_NODES];

/* The commit leader runs one group at a time. */
static cn_status race_commit(struct txn_test *test, struct txn *txn)
{
    uint32_t free = 0;
    while (!atomic_compare_exchange_weak_explicit(&race_lock, &free, 1, memory_order_acquire, memory_order_relaxed))
        free = 0;
    cn_status status = txn_test_commit(test, txn);
    atomic_store_explicit(&race_lock, 0, memory_order_release);
    return status;
}

static void race_body(void *arg, uint32_t index, int *failed)
{
    struct txn_test *test = arg;
    txn_test_worker = index;
    for (uint32_t i = 0; i < RACE_TXNS; i++) {
        uint64_t node = (index + i) % RACE_NODES;
        struct txn *txn = nullptr;
        CN_CHECK(txn_begin(test->mgr, 0, nullptr, 1000, &txn) == CN_OK);
        int seen = txn_test_read(test, txn, node);
        CN_CHECK(seen >= -1);
        cn_status status = txn_test_write(test, txn, node, (uint8_t)(seen + 1));
        CN_CHECK(status == CN_OK || status == CN_ERR_CONFLICT);
        if (status == CN_OK) status = race_commit(test, txn);
        CN_CHECK(status == CN_OK || status == CN_ERR_CONFLICT);
        if (status == CN_OK) {
            atomic_fetch_add_explicit(&race_commits[node], 1, memory_order_relaxed);
        } else {
            uint16_t keyspace = 0;
            uint64_t other = 0;
            txn_conflict(txn, &keyspace, &other);
            CN_CHECK(keyspace == FMT_KS_NODE && other != 0);
            txn_rollback(txn);
        }
    }
}

/* Each counter holds exactly its number of commits. */
static void race_check(void *arg, uint32_t, int *failed)
{
    struct txn_test *test = arg;
    txn_test_worker = 0;
    struct txn *reader = nullptr;
    CN_CHECK(txn_begin(test->mgr, TXN_READ_ONLY, nullptr, 1, &reader) == CN_OK);
    uint32_t total = 0;
    for (uint32_t i = 0; i < RACE_NODES; i++) {
        uint32_t commits = atomic_load_explicit(&race_commits[i], memory_order_relaxed);
        total += commits;
        CN_CHECK(txn_test_read(test, reader, i) == (int)commits - 1);
    }
    txn_rollback(reader);
    CN_CHECK(total > 0 && test->mgr->n_heads == 0);
}

CN_TEST(u_txn_install_race)
{
    struct txn_test *test = &race_test;
    for (uint32_t i = 0; i < RACE_NODES; i++) atomic_store_explicit(&race_commits[i], 0, memory_order_relaxed);
    CN_CHECK(txn_test_start_n(test, TXN_TEST_WORKERS, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test->b.s.base, TXN_TEST_WORKERS, race_body, test));
    CN_CHECK(buf_test_run(&test->b.s.base, 1, race_check, test));
    txn_test_stop(test);
}
