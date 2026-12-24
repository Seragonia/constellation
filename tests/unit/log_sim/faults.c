/* Failed and torn transfers on os_sim: a torn tail is dropped, damage before a later batch is refused, a failed write
 * or sync halts the log, and a read that fails once is tried again. */
#include "log_test.h"
#include "os_sim.h"

struct fault_run {
    struct log_test test;
    uint32_t policy;
    uint64_t choice;
    uint32_t sector;
    uint32_t block;   /* the block a crash spoiled */
    uint32_t spoiled; /* runs whose block read back unreadable */
};

/* Sets the run's case. A compound literal of the whole run would not fit in the stack frame of a test. */
static void fault_case(struct fault_run *run, uint32_t policy, uint64_t choice, uint32_t sector)
{
    memset(run, 0, sizeof(*run));
    run->policy = policy;
    run->choice = choice;
    run->sector = sector;
}

static bool fault_start(struct fault_run *run, uint64_t seed, const char *name, uint64_t log_epoch, uint32_t log_blocks,
                        uint64_t ckpt_csn)
{
    os_sim_reset(seed);
    if (run->sector != 0) {
        const struct os_sim_volume volume = {.logical_sector = 512, .physical_sector = run->sector};
        if (os_sim_volume_add('D', &volume) != CN_OK) return false;
    }
    bool verified = false;
    return log_test_start(&run->test, 1) == CN_OK &&
           log_test_create(&run->test, name, log_test_root(log_epoch, log_blocks, ckpt_csn)) == CN_OK &&
           os_file_create_durable(run->test.file, run->test.path, &verified) == CN_OK;
}

static void fault_stop(struct fault_run *run)
{
    log_test_close(&run->test);
    log_test_stop(&run->test);
}

/* Scans the run and checks it holds exactly the first batches of one transaction each, txn_number from 0. */
static bool scan_holds(struct log_test *test, uint32_t batches, struct base_error *err, cn_status *status)
{
    struct log_scan scan;
    *status = log_scan_begin(&scan, test->sch, test->file, &test->root, test->scan_block, LOG_SCAN_ACCEPT_NONE, err);
    if (*status != CN_OK || scan.batches != batches) return false;
    for (uint32_t i = 0; i < batches; i++)
        if (!log_test_read_txn(&scan, i, test->root.ckpt_csn + 1 + i)) return false;
    struct log_txn_view view;
    return log_scan_next_txn(&scan, &view) == CN_EOF;
}

/* Writes batches [first, first + n), of one transaction each. */
static cn_status write_batches(struct log_test *test, uint32_t first, uint32_t n)
{
    for (uint32_t i = first; i < first + n; i++)
        CN_TRY(log_test_write_batch(&test->log, i, 1, test->root.ckpt_csn + 1 + i, 4096));
    return CN_OK;
}

/* Transaction 5 holds two 70,000-byte values: its batch fills three group buffers. */
enum : uint32_t { MULTI_BUFFER_TXN = 5 };

static void torn_tail_body(void *arg, uint32_t, int *failed)
{
    struct fault_run *run = arg;
    CN_CHECK(write_batches(&run->test, 0, MULTI_BUFFER_TXN) == CN_OK);
    // The batch's second buffer write crashes the disk while the first is unsynced.
    os_sim_crash_at(OS_SIM_CALL_WRITE, os_sim_calls(OS_SIM_CALL_WRITE) + 2, run->policy, run->choice);
    CN_CHECK(write_batches(&run->test, MULTI_BUFFER_TXN, 1) == CN_ERR_IO);
}

// Torn tails that left a sector unreadable: such an open fails with the read error instead of guessing.
static uint32_t unreadable_tails;

static void scan_five_body(void *arg, uint32_t, int *failed)
{
    struct fault_run *run = arg;
    struct base_error err;
    cn_status status;
    bool holds = scan_holds(&run->test, MULTI_BUFFER_TXN, &err, &status);
    if (!holds && status == CN_ERR_IO && (run->policy & OS_SIM_CRASH_UNREADABLE) != 0) {
        unreadable_tails++;
        return;
    }
    CN_CHECK(holds);
}

/* Writes three batches, damages one block of batch damaged (1-based), and scans. */
static void damage_body(void *arg, uint32_t, int *failed)
{
    struct fault_run *run = arg;
    struct log_test *test = &run->test;
    CN_CHECK(write_batches(test, 0, 3) == CN_OK);
    uint32_t damaged = (uint32_t)run->choice;
    memset(test->scratch, 0x5A, FMT_PAGE_SIZE);
    CN_CHECK(log_test_io(test, OS_IO_WRITE, log_block_offset(damaged - 1), test->scratch) == CN_OK);
    CN_CHECK(os_file_sync(test->file) == CN_OK);
    uint64_t writes = os_sim_calls(OS_SIM_CALL_WRITE), syncs = os_sim_calls(OS_SIM_CALL_SYNC);
    struct base_error err;
    cn_status status;
    if (damaged < 3) {
        // A later batch proves that the damaged one was synced, so it is refused, and the scan wrote nothing.
        CN_CHECK(!scan_holds(test, 0, &err, &status) && status == CN_ERR_CORRUPT_LOG);
        CN_CHECK(strcmp(err.message, "log: a synced batch is damaged") == 0 && err.position == damaged);
    } else {
        // Damage to the last batch alone cannot be told from a torn tail.
        CN_CHECK(scan_holds(test, 2, &err, &status));
    }
    CN_CHECK(os_sim_calls(OS_SIM_CALL_WRITE) == writes && os_sim_calls(OS_SIM_CALL_SYNC) == syncs);
}

/* Epoch 3 reaches past block 100, and epoch 4 ends near block 40. A crash before the next root keeps epoch 4. */
static void older_tail_body(void *arg, uint32_t, int *failed)
{
    struct fault_run *run = arg;
    struct log *log = &run->test.log;
    for (uint32_t i = 0; log->next_block < 100; i++)
        CN_CHECK(log_test_write_batch(log, MULTI_BUFFER_TXN, 1, 1 + i, 4096) == CN_OK);
    log_restart(log, 4);
    uint32_t batches = 0;
    for (; log->next_block < 40; batches++)
        CN_CHECK(log_test_write_batch(log, batches, 1, run->test.root.ckpt_csn + 1 + batches, 4096) == CN_OK);
    run->choice = batches;
    os_sim_crash(OS_SIM_CRASH_LOSE, 0);
}

static void scan_epoch_body(void *arg, uint32_t, int *failed)
{
    struct fault_run *run = arg;
    struct base_error err;
    cn_status status;
    CN_CHECK(scan_holds(&run->test, (uint32_t)run->choice, &err, &status));
}

CN_TEST(f_log_torn_vs_corrupt)
{
    static struct fault_run run;
    static const uint32_t policies[] = {OS_SIM_CRASH_KEEP, OS_SIM_CRASH_PREFIX, OS_SIM_CRASH_RANDOM,
                                        OS_SIM_CRASH_RANDOM | OS_SIM_CRASH_UNREADABLE};
    for (uint32_t policy_index = 0; policy_index < 4; policy_index++) {
        for (uint64_t choice = 0; choice < 6; choice++) {
            fault_case(&run, policies[policy_index], choice, 0);
            CN_CHECK(fault_start(&run, policy_index * 16ull + choice, "torn", 7, LOG_TEST_BLOCKS, 20));
            CN_CHECK(log_test_run(&run.test, 1, torn_tail_body, &run));
            CN_CHECK(log_test_reopen(&run.test) == CN_OK);
            CN_CHECK(log_test_run(&run.test, 1, scan_five_body, &run));
            fault_stop(&run);
        }
    }
    CN_CHECK(unreadable_tails > 0);
    for (uint64_t damaged = 1; damaged <= 3; damaged++) {
        fault_case(&run, 0, damaged, 0);
        CN_CHECK(fault_start(&run, damaged, "damaged", 7, LOG_TEST_BLOCKS, 20));
        CN_CHECK(log_test_run(&run.test, 1, damage_body, &run));
        fault_stop(&run);
    }
    fault_case(&run, 0, 0, 0);
    CN_CHECK(fault_start(&run, 9, "older", 3, 2048, 60));
    CN_CHECK(log_test_run(&run.test, 1, older_tail_body, &run));
    run.test.root.log_epoch = 4;
    CN_CHECK(log_test_reopen(&run.test) == CN_OK);
    CN_CHECK(log_test_run(&run.test, 1, scan_epoch_body, &run));
    fault_stop(&run);
}

/* Batch A is acknowledged. Batch B, which starts in the block after A's last, tears in a crash. */
static void reuse_body(void *arg, uint32_t, int *failed)
{
    struct fault_run *run = arg;
    const struct log *log = &run->test.log;
    CN_CHECK(write_batches(&run->test, 0, 1) == CN_OK);
    CN_CHECK(log->next_block == 1);
    uint32_t call_class = run->choice % 2 ? OS_SIM_CALL_SYNC : OS_SIM_CALL_WRITE;
    os_sim_crash_at(call_class, os_sim_calls(call_class) + 1, run->policy, run->choice / 2);
    CN_CHECK(write_batches(&run->test, 1, 1) == CN_ERR_IO);
}

static void reuse_scan_body(void *arg, uint32_t, int *failed)
{
    struct fault_run *run = arg;
    struct log_scan scan;
    struct log_test *test = &run->test;
    CN_CHECK(log_scan_begin(&scan, test->sch, test->file, &test->root, test->scan_block, LOG_SCAN_ACCEPT_NONE,
                            nullptr) == CN_OK);
    CN_CHECK(scan.batches >= 1 && log_test_read_txn(&scan, 0, test->root.ckpt_csn + 1));
}

CN_TEST(f_log_reuse_sector)
{
    static struct fault_run run;
    static const uint32_t sectors[] = {0, 4096};
    for (uint32_t sector_index = 0; sector_index < 2; sector_index++) {
        for (uint64_t choice = 0; choice < 12; choice++) {
            fault_case(&run, choice < 4 ? OS_SIM_CRASH_KEEP : OS_SIM_CRASH_RANDOM, choice, sectors[sector_index]);
            CN_CHECK(fault_start(&run, choice, sector_index ? "D:\\reuse" : "reuse", 2, LOG_TEST_BLOCKS, 0));
            CN_CHECK(log_test_run(&run.test, 1, reuse_body, &run));
            CN_CHECK(log_test_reopen(&run.test) == CN_OK);
            CN_CHECK(log_test_run(&run.test, 1, reuse_scan_body, &run));
            fault_stop(&run);
        }
    }
}

static void sync_fail_body(void *arg, uint32_t, int *failed)
{
    struct fault_run *run = arg;
    struct log *log = &run->test.log;
    CN_CHECK(write_batches(&run->test, 0, 1) == CN_OK);
    os_sim_fail_nth(OS_SIM_CALL_SYNC, os_sim_calls(OS_SIM_CALL_SYNC) + 1, (enum os_sim_fault)run->policy, CN_ERR_IO,
                    false);
    CN_CHECK(write_batches(&run->test, 1, 1) == CN_ERR_IO);
    // The failed sync is never retried: no later batch starts, so none can follow a torn one.
    uint64_t syncs = os_sim_calls(OS_SIM_CALL_SYNC);
    struct log_batch batch;
    CN_CHECK(log_batch_begin(log, &batch, 100, 1) == CN_ERR_IO_HALTED);
    CN_CHECK(write_batches(&run->test, 2, 1) == CN_ERR_IO_HALTED);
    CN_CHECK(os_sim_calls(OS_SIM_CALL_SYNC) == syncs);
    os_sim_crash(OS_SIM_CRASH_LOSE, 0);
}

static void sync_scan_body(void *arg, uint32_t, int *failed)
{
    struct fault_run *run = arg;
    struct log_scan scan;
    struct log_test *test = &run->test;
    CN_CHECK(log_scan_begin(&scan, test->sch, test->file, &test->root, test->scan_block, LOG_SCAN_ACCEPT_NONE,
                            nullptr) == CN_OK);
    // A partial sync may have made the whole batch durable. The batch was never acknowledged, so its presence is
    // allowed but not required.
    CN_CHECK(scan.batches == 1 || (run->policy == OS_SIM_SYNC_PARTIAL && scan.batches == 2));
    for (uint32_t i = 0; i < scan.batches; i++) CN_CHECK(log_test_read_txn(&scan, i, test->root.ckpt_csn + 1 + i));
}

CN_TEST(f_log_sync_fail_once)
{
    static struct fault_run run;
    static const uint32_t faults[] = {OS_SIM_FAIL, OS_SIM_SYNC_DROP, OS_SIM_SYNC_PARTIAL};
    for (uint32_t fault_index = 0; fault_index < 3; fault_index++) {
        for (uint64_t seed = 0; seed < 3; seed++) {
            fault_case(&run, faults[fault_index], 0, 0);
            CN_CHECK(fault_start(&run, fault_index * 8ull + seed, "sync_fail", 2, LOG_TEST_BLOCKS, 5));
            CN_CHECK(log_test_run(&run.test, 1, sync_fail_body, &run));
            CN_CHECK(log_test_reopen(&run.test) == CN_OK);
            CN_CHECK(log_test_run(&run.test, 1, sync_scan_body, &run));
            fault_stop(&run);
        }
    }
}

/* A write that fails, is cut short or is never submitted ends its batch with that error and halts the log. */
static void write_fail_body(void *arg, uint32_t, int *failed)
{
    struct fault_run *run = arg;
    struct log_test *test = &run->test;
    static const struct {
        uint32_t call_class;
        enum os_sim_fault fault;
        cn_status status;
        uint64_t nth;
    } cases[] = {{OS_SIM_CALL_WRITE, OS_SIM_FAIL, CN_ERR_DISK_FULL, 1},
                 {OS_SIM_CALL_WRITE, OS_SIM_FAIL, CN_ERR_IO, 3},
                 {OS_SIM_CALL_WRITE, OS_SIM_SHORT, CN_ERR_IO, 2},
                 {OS_SIM_CALL_PORT, OS_SIM_FAIL, CN_ERR_IO, 1}};
    const uint32_t which = (uint32_t)run->choice;
    CN_CHECK(write_batches(test, 0, 2) == CN_OK);
    os_sim_fail_nth(cases[which].call_class, os_sim_calls(cases[which].call_class) + cases[which].nth,
                    cases[which].fault, cases[which].status, false);
    CN_CHECK(write_batches(test, MULTI_BUFFER_TXN, 1) == cases[which].status);
    CN_CHECK(test->log.halted == CN_ERR_IO_HALTED && !test->log.batch_open);
    CN_CHECK(write_batches(test, 2, 1) == CN_ERR_IO_HALTED);
    struct base_error err;
    cn_status status;
    CN_CHECK(scan_holds(test, 2, &err, &status));
}

/* When a redo list cannot be read back, the batch is abandoned part way and the log halts. */
static void abort_body(void *arg, uint32_t, int *failed)
{
    struct fault_run *run = arg;
    struct log *log = &run->test.log;
    CN_CHECK(write_batches(&run->test, 0, 1) == CN_OK);
    uint32_t tag = 0;
    CN_CHECK(log_reserve(log, 40, &tag) == CN_OK);
    struct log_batch batch;
    CN_CHECK(log_batch_begin(log, &batch, 140000, 40) == CN_OK);
    for (uint32_t i = 0; i < 20; i++) CN_CHECK(log_batch_append(&batch, (cn_slice){run->test.scratch, 4096}) == CN_OK);
    log_batch_abort(&batch);
    log_batch_abort(&batch);
    CN_CHECK(log->halted == CN_ERR_IO_HALTED && log_batch_begin(log, &batch, 100, 1) == CN_ERR_IO_HALTED);
    struct base_error err;
    cn_status status;
    CN_CHECK(scan_holds(&run->test, 1, &err, &status));
}

/* A read that fails or comes back short once is tried again. A read that fails twice ends the scan with its error,
 * wherever the block lies, and leaves the run as it was for the next try. */
static void read_fail_body(void *arg, uint32_t, int *failed)
{
    struct fault_run *run = arg;
    struct log_test *test = &run->test;
    CN_CHECK(write_batches(test, 0, 3) == CN_OK);
    struct base_error err;
    cn_status status;
    static const enum os_sim_fault once[] = {OS_SIM_FAIL, OS_SIM_SHORT, OS_SIM_ZERO};
    for (uint32_t i = 0; i < 3; i++) {
        for (uint64_t nth = 1; nth <= 3; nth++) {
            os_sim_fail_nth(OS_SIM_CALL_READ, os_sim_calls(OS_SIM_CALL_READ) + nth, once[i], CN_ERR_IO, false);
            CN_CHECK(scan_holds(test, 3, &err, &status));
        }
    }
    // The first block of the run, then the last block of the last batch. The scan reads windows of a slab in order. A
    // slab read that fails twice is read again block by block, so the scan passes. When the block's own reads fail
    // twice too, that block is unreadable and lies in the candidate batch, so the open fails and names it.
    for (uint32_t i = 0; i < 4; i++) {
        uint32_t block = i % 2 == 0 ? 0 : test->log.next_block - 1;
        uint64_t next = os_sim_calls(OS_SIM_CALL_READ) + block / LOG_SLAB_BLOCKS + 1;
        os_sim_fail_nth(OS_SIM_CALL_READ, next, OS_SIM_FAIL, CN_ERR_IO, false);
        os_sim_fail_nth(OS_SIM_CALL_READ, next + 1, OS_SIM_FAIL, CN_ERR_IO, false);
        uint64_t writes = os_sim_calls(OS_SIM_CALL_WRITE);
        if (i < 2) {
            CN_CHECK(scan_holds(test, 3, &err, &status));
            continue;
        }
        uint64_t single = next + 2 + block % LOG_SLAB_BLOCKS;
        os_sim_fail_nth(OS_SIM_CALL_READ, single, OS_SIM_FAIL, CN_ERR_IO, false);
        os_sim_fail_nth(OS_SIM_CALL_READ, single + 1, OS_SIM_FAIL, CN_ERR_IO, false);
        CN_CHECK(!scan_holds(test, 3, &err, &status) && status == CN_ERR_IO && err.position == block);
        CN_CHECK(os_sim_calls(OS_SIM_CALL_WRITE) == writes && scan_holds(test, 3, &err, &status));
    }
    // A port that refuses the read is not a bad block: its error ends the scan.
    os_sim_fail_nth(OS_SIM_CALL_PORT, os_sim_calls(OS_SIM_CALL_PORT) + 1, OS_SIM_FAIL, CN_ERR_IO, false);
    CN_CHECK(!scan_holds(test, 3, &err, &status) && status == CN_ERR_IO);
    // A run that reaches past the end of the file fails with the same error.
    CN_CHECK(os_file_resize(test->file, log_block_offset(LOG_TEST_BLOCKS - 1)) == CN_OK);
    CN_CHECK(!scan_holds(test, 3, &err, &status) && status == CN_ERR_IO);
    CN_CHECK(os_file_resize(test->file, log_block_offset(LOG_TEST_BLOCKS)) == CN_OK);

    // Reads that fail twice in the transaction pass, as a slab and then as a block, in a record head and in a value end
    // it with the error, never with a clean end, and the error stays. Transaction 5 is longer than a slab, so its
    // records are read again.
    CN_CHECK(write_batches(test, 3, MULTI_BUFFER_TXN - 2) == CN_OK);
    for (uint32_t step = 0; step < 3; step++) {
        struct log_scan scan;
        struct log_txn_view view;
        struct fmt_log_record head;
        struct base_src value;
        CN_CHECK(log_scan_begin(&scan, test->sch, test->file, &test->root, test->scan_block, LOG_SCAN_ACCEPT_NONE,
                                &err) == CN_OK);
        for (uint64_t txn = 0; step > 0 && txn < MULTI_BUFFER_TXN; txn++)
            CN_CHECK(log_test_read_txn(&scan, txn, test->root.ckpt_csn + 1 + txn));
        CN_CHECK(step == 0 || log_scan_next_txn(&scan, &view) == CN_OK);
        CN_CHECK(step < 2 || log_scan_next_record(&scan, &head, &value) == CN_OK);
        uint64_t next = os_sim_calls(OS_SIM_CALL_READ) + 1;
        for (uint64_t k = 0; k < 4; k++) os_sim_fail_nth(OS_SIM_CALL_READ, next + k, OS_SIM_FAIL, CN_ERR_IO, false);
        if (step == 0) {
            CN_CHECK(log_scan_next_txn(&scan, &view) == CN_ERR_IO && log_scan_next_txn(&scan, &view) == CN_ERR_IO);
        } else if (step == 1) {
            CN_CHECK(log_scan_next_record(&scan, &head, &value) == CN_ERR_IO);
        } else {
            uint8_t bytes[16];
            uint32_t n = 0;
            CN_CHECK(value.len == 70000 && value.read_at(&value, 69000, bytes, sizeof(bytes), &n) == CN_ERR_IO);
        }
        CN_CHECK(log_scan_next_record(&scan, &head, &value) == CN_ERR_IO);
        CN_CHECK(log_scan_next_txn(&scan, &view) == CN_ERR_IO);
    }
    CN_CHECK(scan_holds(test, MULTI_BUFFER_TXN + 1, &err, &status));
}

CN_TEST(f_log_write_fail)
{
    static struct fault_run run;
    for (uint64_t which = 0; which < 4; which++) {
        fault_case(&run, 0, which, 0);
        CN_CHECK(fault_start(&run, which, "write_fail", 2, LOG_TEST_BLOCKS, 0));
        CN_CHECK(log_test_run(&run.test, 1, write_fail_body, &run));
        fault_stop(&run);
    }
    fault_case(&run, 0, 0, 0);
    CN_CHECK(fault_start(&run, 5, "abort", 2, LOG_TEST_BLOCKS, 0));
    CN_CHECK(log_test_run(&run.test, 1, abort_body, &run));
    fault_stop(&run);
    fault_case(&run, 0, 0, 0);
    CN_CHECK(fault_start(&run, 6, "read_fail", 2, LOG_TEST_BLOCKS, 0));
    CN_CHECK(log_test_run(&run.test, 1, read_fail_body, &run));
    fault_stop(&run);
}

/* The unreadable-block cases, by run->choice: 0 is a block after the candidate, 1 is block p, and 2 is the first block
 * of batch 4 of 5, which batch 5 proves was synced. */
static void spoil_body(void *arg, uint32_t, int *failed)
{
    struct fault_run *run = arg;
    struct log_test *test = &run->test;
    CN_CHECK(write_batches(test, 0, 3) == CN_OK);
    uint32_t next = test->log.next_block, target = run->choice == 0 ? next + 1 : next;
    if (run->choice == 2) CN_CHECK(write_batches(test, 3, 2) == CN_OK);
    run->block = target;
    // A write in flight when the power fails can leave its sectors unreadable.
    memset(test->scratch, 0, FMT_PAGE_SIZE);
    os_io req = {.file = test->file,
                 .offset = log_block_offset(target),
                 .buf = test->scratch,
                 .len = FMT_PAGE_SIZE,
                 .op = OS_IO_WRITE};
    os_io *one = &req;
    CN_CHECK(os_io_submit(&one, 1) == CN_OK);
    os_sim_crash(OS_SIM_CRASH_KEEP | OS_SIM_CRASH_UNREADABLE, 0);
    sch_wait_io(test->sch, &req);
}

static bool spoiled(struct log_test *test, uint32_t block)
{
    // Read twice, as the scan does: a passing read error does not mean that the block is spoiled.
    for (uint32_t attempt = 0; attempt < 2; attempt++)
        if (log_test_io(test, OS_IO_READ, log_block_offset(block), test->scratch) != CN_ERR_IO) return false;
    return true;
}

static void unreadable_scan_body(void *arg, uint32_t, int *failed)
{
    struct fault_run *run = arg;
    struct log_test *test = &run->test;
    uint32_t block = run->block;
    if (!spoiled(test, block)) return; // the seed's coins left every sector readable
    run->spoiled++;
    struct log_scan scan;
    struct base_error err;
    cn_status status;
    uint64_t writes = os_sim_calls(OS_SIM_CALL_WRITE);
    if (run->choice == 0) {
        // Outside the candidate batch, the block is invalid and counted, and the open is never refused.
        CN_CHECK(scan_holds(test, 3, &err, &status));
        CN_CHECK(log_scan_begin(&scan, test->sch, test->file, &test->root, test->scan_block, LOG_SCAN_ACCEPT_NONE,
                                &err) == CN_OK);
        CN_CHECK(scan.unreadable_blocks == 1 && scan.unreadable_first == block && scan.unreadable_end == block + 1);
        CN_CHECK(scan.tail_blocks == 0 && scan.dropped_from_block == LOG_SCAN_ACCEPT_NONE);
    } else {
        // In the candidate batch, the open is refused and names the block. Accepting another block changes nothing.
        CN_CHECK(!scan_holds(test, 3, &err, &status) && status == CN_ERR_IO && err.position == block);
        CN_CHECK(strstr(err.message, "CN_OPEN_ACCEPT_LOG_LOSS") != nullptr);
        CN_CHECK(log_scan_begin(&scan, test->sch, test->file, &test->root, test->scan_block, block + 1, &err) ==
                     CN_ERR_IO &&
                 err.position == block);
        CN_CHECK(log_scan_begin(&scan, test->sch, test->file, &test->root, test->scan_block, block, &err) == CN_OK);
        CN_CHECK(scan.batches == 3 && scan.dropped_from_block == block && scan.unreadable_blocks == 1);
        CN_CHECK(scan.lost_acknowledged == (run->choice == 2) && (scan.tail_blocks > 0) == (run->choice == 2));
        for (uint32_t i = 0; i < 3; i++) CN_CHECK(log_test_read_txn(&scan, i, test->root.ckpt_csn + 1 + i));
        struct log_txn_view view;
        CN_CHECK(log_scan_next_txn(&scan, &view) == CN_EOF);
    }
    CN_CHECK(os_sim_calls(OS_SIM_CALL_WRITE) == writes);
}

CN_TEST(f_log_scan_unreadable)
{
    static struct fault_run run;
    for (uint64_t which = 0; which < 3; which++) {
        uint32_t found = 0;
        for (uint64_t seed = 0; seed < 8; seed++) {
            fault_case(&run, 0, which, 0);
            CN_CHECK(fault_start(&run, 100 + which * 8 + seed, "unreadable", 2, LOG_TEST_BLOCKS, 0));
            CN_CHECK(log_test_run(&run.test, 1, spoil_body, &run));
            CN_CHECK(log_test_reopen(&run.test) == CN_OK);
            CN_CHECK(log_test_run(&run.test, 1, unreadable_scan_body, &run));
            found += run.spoiled;
            fault_stop(&run);
        }
        CN_CHECK(found > 0);
    }
}
