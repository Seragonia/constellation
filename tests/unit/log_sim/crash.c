/* Crashes on os_sim at every write and sync of a batch workload. The scan finds exactly the acknowledged batches, or
 * one more whose writes all landed, and never reports a torn tail as corruption. */
#include "log_test.h"
#include "os_sim.h"

static const uint32_t workload_counts[] = {2, 1, 3, 1, 2, 1};
enum : uint32_t { WORKLOAD_BATCHES = sizeof(workload_counts) / sizeof(workload_counts[0]), CRASH_CSN = 40 };

struct crash_run {
    struct log_test test;
    uint32_t policy;
    uint32_t acked;
    uint32_t found;
    bool unreadable;
};

// Scans that met a sector which the crash left unreadable: the open fails with the read error and loses nothing.
static uint32_t unreadable_scans;

/* Writes the workload until a batch fails. acked counts the batches whose sync returned. */
static void workload_body(void *arg, uint32_t, int *)
{
    struct crash_run *run = arg;
    uint64_t txn_number = 0;
    for (uint32_t i = 0; i < WORKLOAD_BATCHES; i++) {
        if (log_test_write_batch(&run->test.log, txn_number, workload_counts[i], CRASH_CSN + 1 + txn_number,
                                 i % 2 ? 4096 : 333) != CN_OK)
            return;
        run->acked++;
        txn_number += workload_counts[i];
    }
}

static void scan_body(void *arg, uint32_t, int *failed)
{
    struct crash_run *run = arg;
    struct log_test *test = &run->test;
    static struct log_scan scan;
    cn_status status =
        log_scan_begin(&scan, test->sch, test->file, &test->root, test->scan_block, LOG_SCAN_ACCEPT_NONE, nullptr);
    if (status == CN_ERR_IO && (run->policy & OS_SIM_CRASH_UNREADABLE) != 0) {
        unreadable_scans++;
        run->unreadable = true;
        return;
    }
    CN_CHECK(status == CN_OK);
    run->found = scan.batches;
    uint64_t txn_number = 0;
    for (uint32_t i = 0; i < scan.batches && i < WORKLOAD_BATCHES; i++)
        for (uint32_t j = 0; j < workload_counts[i]; j++, txn_number++)
            CN_CHECK(log_test_read_txn(&scan, txn_number, CRASH_CSN + 1 + txn_number));
    struct log_txn_view view;
    CN_CHECK(log_scan_next_txn(&scan, &view) == CN_EOF);
}

/* One run: crash at call nth of call_class (0: no crash), then reopen and scan. */
static bool crash_once(struct crash_run *run, uint32_t call_class, uint64_t nth, uint32_t policy, uint64_t choice)
{
    os_sim_reset(nth * 131 + choice * 7 + policy);
    memset(run, 0, sizeof(*run));
    run->policy = policy;
    struct log_test *test = &run->test;
    bool ok = log_test_start(test, 1) == CN_OK &&
              log_test_create(test, "crash", log_test_root(3, LOG_TEST_BLOCKS, CRASH_CSN)) == CN_OK;
    bool verified = false;
    ok = ok && os_file_create_durable(test->file, test->path, &verified) == CN_OK;
    if (ok && nth > 0) os_sim_crash_at(call_class, os_sim_calls(call_class) + nth, policy, choice);
    ok = ok && log_test_run(test, 1, workload_body, run) && log_test_reopen(test) == CN_OK &&
         log_test_run(test, 1, scan_body, run);
    bool expected = run->unreadable || run->found == run->acked || run->found == run->acked + 1;
    if (!ok || !expected)
        printf("  crash at call %llu of class %u, policy %u, choice %llu: acked %u, found %u\n",
               (unsigned long long)nth, call_class, policy, (unsigned long long)choice, run->acked, run->found);
    log_test_close(test);
    log_test_stop(test);
    return ok && expected;
}

CN_TEST(f_log_scan_crash)
{
    static struct crash_run run;
    // A run without a crash acknowledges every batch and counts the calls at which to crash.
    CN_CHECK(crash_once(&run, OS_SIM_CALL_WRITE, 0, OS_SIM_CRASH_LOSE, 0) && run.acked == WORKLOAD_BATCHES);
    os_sim_reset(0);
    memset(&run, 0, sizeof(run));
    CN_CHECK(log_test_start(&run.test, 1) == CN_OK);
    CN_CHECK(log_test_create(&run.test, "count", log_test_root(3, LOG_TEST_BLOCKS, CRASH_CSN)) == CN_OK);
    uint64_t writes = os_sim_calls(OS_SIM_CALL_WRITE), syncs = os_sim_calls(OS_SIM_CALL_SYNC);
    CN_CHECK(log_test_run(&run.test, 1, workload_body, &run));
    writes = os_sim_calls(OS_SIM_CALL_WRITE) - writes;
    syncs = os_sim_calls(OS_SIM_CALL_SYNC) - syncs;
    log_test_close(&run.test);
    log_test_stop(&run.test);
    CN_CHECK(syncs == WORKLOAD_BATCHES && writes > WORKLOAD_BATCHES);

    static const uint32_t policies[] = {OS_SIM_CRASH_LOSE, OS_SIM_CRASH_KEEP, OS_SIM_CRASH_PREFIX, OS_SIM_CRASH_RANDOM,
                                        OS_SIM_CRASH_RANDOM | OS_SIM_CRASH_UNREADABLE};
    static const uint32_t classes[] = {OS_SIM_CALL_WRITE, OS_SIM_CALL_SYNC};
    for (uint32_t class_index = 0; class_index < 2; class_index++) {
        uint64_t calls = classes[class_index] == OS_SIM_CALL_WRITE ? writes : syncs;
        for (uint64_t nth = 1; nth <= calls + 1; nth++)
            for (uint32_t policy_index = 0; policy_index < sizeof(policies) / sizeof(policies[0]); policy_index++)
                for (uint64_t choice = 0; choice < (policy_index < 2 ? 1u : 3u); choice++)
                    CN_CHECK(crash_once(&run, classes[class_index], nth, policies[policy_index], choice));
    }
    CN_CHECK(unreadable_scans > 0);
}
