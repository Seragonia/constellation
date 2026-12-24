/* Batches written and scanned back, reservations of the run, and the run restarted in a new epoch. */
#include "log_test.h"

struct write_run {
    struct log_test test;
};

/* The header of block number block as it is on disk. */
static bool block_header(struct log_test *test, uint32_t block, struct fmt_log_hdr *hdr)
{
    return log_test_io(test, OS_IO_READ, log_block_offset(block), test->scratch) == CN_OK &&
           fmt_log_block_check(test->scratch, FMT_PAGE_SIZE,
                               log_block_seed(log_db_seed(&test->root), test->root.log_epoch), hdr, nullptr) == CN_OK;
}

/* One transaction whose records fill exactly two block payloads, so that the end record opens a third block. */
static cn_status write_exact_txn(struct log *log, uint64_t csn)
{
    enum : uint64_t { VALUE_LEN = 2 * LOG_PAYLOAD_BYTES - 46 - 14 };
    uint8_t key[FMT_KEY_MAX];
    uint64_t bytes = FMT_TXN_BEGIN_BYTES + fmt_log_record_size(FMT_REC_PUT, 10, VALUE_LEN) + FMT_TXN_COMMIT_BYTES;
    CN_ASSERT(bytes == 2ull * LOG_PAYLOAD_BYTES);
    uint32_t tag = 0;
    CN_TRY(log_reserve(log, 3, &tag));
    struct log_batch batch;
    CN_TRY(log_batch_begin(log, &batch, bytes, 3));
    struct log_test_txn txn;
    log_test_begin_txn(&txn, &batch, 777);
    log_test_put_value(&txn, log_test_key(key, 777, 10), 777, VALUE_LEN, 4096);
    CN_TRY(log_test_commit_txn(&txn, csn));
    return log_batch_write_sync(&batch);
}

static void round_trip_body(void *arg, uint32_t, int *failed)
{
    struct write_run *run = arg;
    struct log_test *test = &run->test;
    // Batches of 1 to 4 transactions, appended in pieces of 1, 7 and 4,096 bytes.
    static const uint32_t counts[] = {4, 1, 2, 3, 1, 4, 2, 1};
    static const uint32_t pieces[] = {4096, 1, 7, 4096, 13, 4096, 7, 4096};
    uint64_t txn_number = 0;
    for (uint32_t i = 0; i < sizeof(counts) / sizeof(counts[0]); i++) {
        CN_CHECK(log_test_write_batch(&test->log, txn_number, counts[i], 101 + txn_number, pieces[i]) == CN_OK);
        txn_number += counts[i];
    }
    uint32_t exact_first = test->log.next_block;
    CN_CHECK(write_exact_txn(&test->log, 101 + txn_number) == CN_OK);
    CN_CHECK(test->log.next_block == exact_first + 3);

    // Each block names its place, its batch and the checksum of the block before it.
    struct fmt_log_hdr first, second, end;
    CN_CHECK(block_header(test, 0, &first) && block_header(test, 1, &second));
    CN_CHECK(first.epoch == 5 && first.block_seq == 0 && first.batch_seq == 1 && first.block_in_batch == 0 &&
             first.prev_crc == 0 && second.block_seq == 1 && second.prev_crc == first.crc);
    CN_CHECK(block_header(test, exact_first + 2, &end));
    CN_CHECK(end.batch_seq == 9 && end.block_in_batch == 2 && end.blocks_in_batch == 3 && end.payload_len == 1);

    struct log_scan scan;
    CN_CHECK(log_scan_begin(&scan, test->sch, test->file, &test->root, test->scan_block, LOG_SCAN_ACCEPT_NONE,
                            nullptr) == CN_OK);
    CN_CHECK(scan.seen && scan.batches == 9);
    for (uint64_t txn = 0; txn < txn_number; txn++) CN_CHECK(log_test_read_txn(&scan, txn, 101 + txn));
    struct log_txn_view view;
    CN_CHECK(log_scan_next_txn(&scan, &view) == CN_OK && view.txn_id == 777 && view.n_changes == 1);
    // Records left unread are skipped.
    CN_CHECK(log_scan_next_txn(&scan, &view) == CN_EOF);
    CN_CHECK(log_scan_next_txn(&scan, &view) == CN_EOF);

    // A new epoch starts at block 0, and the scan of its root sees only its own batches.
    log_restart(&test->log, 6);
    CN_CHECK(log_test_write_batch(&test->log, 50, 2, 500, 4096) == CN_OK);
    test->root.log_epoch = 6;
    test->root.ckpt_csn = 499;
    CN_CHECK(log_scan_begin(&scan, test->sch, test->file, &test->root, test->scan_block, LOG_SCAN_ACCEPT_NONE,
                            nullptr) == CN_OK);
    CN_CHECK(scan.batches == 1 && log_test_read_txn(&scan, 50, 500) && log_test_read_txn(&scan, 51, 501));
    CN_CHECK(log_scan_next_txn(&scan, &view) == CN_EOF);

    // A run that holds no block of the root's epoch is empty and unseen.
    test->root.log_epoch = 9;
    CN_CHECK(log_scan_begin(&scan, test->sch, test->file, &test->root, test->scan_block, LOG_SCAN_ACCEPT_NONE,
                            nullptr) == CN_OK);
    CN_CHECK(!scan.seen && log_scan_next_txn(&scan, &view) == CN_EOF);

    // A torn first block leaves no complete batch, yet the epoch was seen in the block after it.
    log_restart(&test->log, 7);
    CN_CHECK(log_test_write_batch(&test->log, 4, 1, 1, 4096) == CN_OK && test->log.next_block == 3);
    memset(test->scratch, 0, FMT_PAGE_SIZE);
    CN_CHECK(log_test_io(test, OS_IO_WRITE, log_block_offset(0), test->scratch) == CN_OK);
    test->root.log_epoch = 7;
    CN_CHECK(log_scan_begin(&scan, test->sch, test->file, &test->root, test->scan_block, LOG_SCAN_ACCEPT_NONE,
                            nullptr) == CN_OK);
    CN_CHECK(scan.seen && scan.batches == 0 && log_scan_next_txn(&scan, &view) == CN_EOF);
}

CN_TEST(u_log_batch_round_trip)
{
    static struct write_run run;
    CN_CHECK(log_test_start(&run.test, 1) == CN_OK);
    CN_CHECK(log_test_create(&run.test, "round_trip", log_test_root(5, LOG_TEST_BLOCKS, 100)) == CN_OK);
    CN_CHECK(log_test_run(&run.test, 1, round_trip_body, &run));
    log_test_close(&run.test);
    log_test_stop(&run.test);
}

static uint32_t claimed(struct log *log)
{
    return (uint32_t)atomic_load_explicit(&log->claim, memory_order_relaxed);
}

static void reserve_body(void *arg, uint32_t, int *failed)
{
    struct write_run *run = arg;
    struct log *log = &run->test.log;
    uint32_t tag = 1;
    // The low 32 bits of the epoch tag each reservation.
    for (uint32_t i = 0; i < 4; i++) CN_CHECK(log_reserve(log, 256, &tag) == CN_OK && tag == 7);
    CN_CHECK(log_reserve(log, 1, &tag) == CN_ERR_LOG_FULL && tag == 0);
    log_unreserve(log, 256, 7);
    CN_CHECK(log_reserve(log, 200, &tag) == CN_OK);
    CN_CHECK(log_reserve(log, 57, &tag) == CN_ERR_LOG_FULL);
    CN_CHECK(log_reserve(log, 56, &tag) == CN_OK && claimed(log) == LOG_TEST_BLOCKS);
    // The blocks of a batch stay claimed, and what was reserved beyond them goes back.
    log_unreserve(log, LOG_TEST_BLOCKS - 256, 7);
    CN_CHECK(log_test_write_batch(log, 0, 1, 1, 4096) == CN_OK);
    CN_CHECK(claimed(log) == 256 + log->next_block);
    log_unreserve(log, 256, 7);
    CN_CHECK(claimed(log) == log->next_block && log->next_block == 1);
    static const uint8_t bytes[100];
    struct log_batch batch;
    CN_CHECK(log_reserve(log, 5, &tag) == CN_OK);
    CN_CHECK(log_batch_begin(log, &batch, sizeof(bytes), 5) == CN_OK && claimed(log) == 2 && log->next_block == 2);
    CN_CHECK(log_batch_append(&batch, (cn_slice){bytes, sizeof(bytes)}) == CN_OK);
    CN_CHECK(log_batch_write_sync(&batch) == CN_OK && claimed(log) == 2);
    // A restart drops the reservations of the old epoch, and giving them back late changes nothing.
    CN_CHECK(log_reserve(log, 10, &tag) == CN_OK);
    log_restart(log, (1ull << 32) + 8);
    CN_CHECK(claimed(log) == 0 && log->next_block == 0);
    log_unreserve(log, 10, 7);
    CN_CHECK(claimed(log) == 0);
    CN_CHECK(log_reserve(log, 10, &tag) == CN_OK && tag == 8 && claimed(log) == 10);
}

CN_TEST(u_log_reserve)
{
    static struct write_run run;
    CN_CHECK(log_test_start(&run.test, 1) == CN_OK);
    CN_CHECK(log_test_create(&run.test, "reserve", log_test_root((1ull << 32) + 7, LOG_TEST_BLOCKS, 0)) == CN_OK);
    CN_CHECK(log_test_run(&run.test, 1, reserve_body, &run));
    log_test_close(&run.test);
    log_test_stop(&run.test);
}

enum : uint32_t { THREAD_RESERVERS = 7, THREAD_ROUNDS = 3000, THREAD_BATCHES = 300 };

/* Task 0 writes batches and restarts the run when it is full, while the others reserve blocks and give them back. */
static void threads_body(void *arg, uint32_t index, int *failed)
{
    struct write_run *run = arg;
    struct log *log = &run->test.log;
    if (index == 0) {
        for (uint32_t i = 0; i < THREAD_BATCHES; i++) {
            cn_status status = log_test_write_batch(log, i % 2, 1, 1, 4096);
            // The reservers can hold the whole run for a moment, so restart once it holds batches, then try again.
            for (uint32_t attempt = 0; status == CN_ERR_LOG_FULL && attempt < 1000000; attempt++) {
                if (log->next_block > 0) log_restart(log, log->epoch + 1);
                status = log_test_write_batch(log, i % 2, 1, 1, 4096);
            }
            CN_CHECK(status == CN_OK);
        }
        return;
    }
    for (uint32_t i = 0; i < THREAD_ROUNDS; i++) {
        uint32_t blocks = (index * 7 + i) % 64 + 1, tag = 0;
        if (log_reserve(log, blocks, &tag) == CN_OK) log_unreserve(log, blocks, tag);
    }
}

CN_TEST(u_log_reserve_threads)
{
    static struct write_run run;
    CN_CHECK(log_test_start(&run.test, 4) == CN_OK);
    CN_CHECK(log_test_create(&run.test, "threads", log_test_root(1, 256, 0)) == CN_OK);
    CN_CHECK(log_test_run(&run.test, THREAD_RESERVERS + 1, threads_body, &run));
    // Every reservation came back or ended with its epoch, so only the written batches hold blocks.
    uint64_t word = atomic_load_explicit(&run.test.log.claim, memory_order_relaxed);
    CN_CHECK((uint32_t)word == run.test.log.next_block && (uint32_t)(word >> 32) == (uint32_t)run.test.log.epoch);
    CN_CHECK(run.test.log.epoch > 1);
    log_test_close(&run.test);
    log_test_stop(&run.test);
}
