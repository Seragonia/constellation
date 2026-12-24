/* Batches whose blocks are sound but whose contents the writer never produces. Each is refused with its rule. */
#include "log_test.h"

#include <string.h>

/* A record stream built in memory. */
struct stream {
    uint8_t bytes[98304];
    uint32_t len;
    uint32_t txn_start;
};

static void add_bytes(struct stream *stream, const uint8_t *bytes, uint32_t n)
{
    CN_ASSERT(n <= sizeof(stream->bytes) - stream->len);
    memcpy(stream->bytes + stream->len, bytes, n);
    stream->len += n;
}

static void add_record(struct stream *stream, struct fmt_log_record record)
{
    base_wcursor out = {stream->bytes + stream->len, stream->bytes + sizeof(stream->bytes)};
    if (record.type == FMT_REC_TXN_BEGIN) stream->txn_start = stream->len;
    bool encoded = fmt_log_record_encode(&record, &out);
    CN_ASSERT(encoded);
    stream->len = (uint32_t)(out.p - stream->bytes);
}

/* A commit record of txn_id, whose checksum is that of the stream since the last TXN_BEGIN, plus crc_delta. */
static void add_commit(struct stream *stream, uint64_t txn_id, uint64_t csn, uint64_t n_changes, uint32_t crc_delta)
{
    struct fmt_log_record commit = {.type = FMT_REC_TXN_COMMIT, .txn_id = txn_id, .csn = csn, .n_changes = n_changes};
    uint32_t commit_at = stream->len;
    add_record(stream, commit);
    commit.txn_crc = base_crc32c(0, stream->bytes + stream->txn_start, commit_at + 25 - stream->txn_start) + crc_delta;
    stream->len = commit_at;
    add_record(stream, commit);
}

static const uint8_t test_key[] = {1, 2, 3, 4};

/* One sound transaction with a PUT and a DEL. */
static void add_txn(struct stream *stream, uint64_t txn_id, uint64_t csn)
{
    static const uint8_t value[] = {0x03, 0x2A};
    add_record(stream, (struct fmt_log_record){.type = FMT_REC_TXN_BEGIN, .txn_id = txn_id, .nonce = 9});
    add_record(stream, (struct fmt_log_record){.type = FMT_REC_PUT, .key = {test_key, 4}, .value_len = 2});
    add_bytes(stream, value, 2);
    add_record(stream, (struct fmt_log_record){.type = FMT_REC_DEL, .key = {test_key, 4}});
    add_commit(stream, txn_id, csn, 2, 0);
}

/* Writes the stream as one batch through the writer, which adds the end record. */
static cn_status write_stream(struct log *log, const struct stream *stream)
{
    uint32_t blocks = stream->len / LOG_PAYLOAD_BYTES + 1, tag = 0;
    CN_TRY(log_reserve(log, blocks, &tag));
    struct log_batch batch;
    CN_TRY(log_batch_begin(log, &batch, stream->len, blocks));
    CN_TRY(log_batch_append(&batch, (cn_slice){stream->bytes, stream->len}));
    return log_batch_write_sync(&batch);
}

/* Seals and writes one block of epoch at its place, with its payload from bytes. */
static cn_status write_raw_block(struct log_test *test, uint64_t epoch, struct fmt_log_hdr hdr, const uint8_t *bytes,
                                 uint32_t *crc)
{
    uint8_t *block = test->scratch;
    memset(block, 0, FMT_PAGE_SIZE);
    memcpy(block + FMT_LOG_HDR_BYTES, bytes, hdr.payload_len);
    hdr.magic = FMT_LOG_MAGIC;
    hdr.epoch = epoch;
    base_wcursor out = {block, block + FMT_LOG_HDR_BYTES};
    bool encoded = fmt_log_hdr_encode(&hdr, &out);
    CN_ASSERT(encoded);
    fmt_log_block_seal(block, FMT_PAGE_SIZE, log_block_seed(log_db_seed(&test->root), epoch));
    base_cursor crc_field = {block, block + 4};
    bool read = base_rd_u32le(&crc_field, crc);
    CN_ASSERT(read);
    return log_test_io(test, OS_IO_WRITE, log_block_offset(hdr.block_seq), block);
}

enum change { CHANGE_CHAIN, CHANGE_PLACE, CHANGE_BATCH, CHANGE_LENGTH, CHANGE_VALUE_LEN };

/* Rewrites block number block of epoch with one field changed, sealed again so that its checksum passes.
 * CHANGE_VALUE_LEN expects the block to start with a TXN_BEGIN and a PUT of test_key, and makes the value 200,000 bytes
 * long. */
static cn_status change_block(struct log_test *test, uint64_t epoch, uint32_t block, enum change change)
{
    uint8_t *bytes = test->scratch + (size_t)4 * FMT_PAGE_SIZE;
    uint32_t seed = log_block_seed(log_db_seed(&test->root), epoch);
    struct fmt_log_hdr hdr;
    CN_TRY(log_test_io(test, OS_IO_READ, log_block_offset(block), bytes));
    CN_TRY(fmt_log_block_check(bytes, FMT_PAGE_SIZE, seed, &hdr, nullptr));
    if (change == CHANGE_CHAIN) hdr.prev_crc ^= 1;
    if (change == CHANGE_PLACE) hdr.block_seq += 7;
    if (change == CHANGE_BATCH) hdr.batch_seq += 7;
    if (change == CHANGE_LENGTH) hdr.blocks_in_batch += 7;
    if (change == CHANGE_VALUE_LEN) {
        const struct fmt_log_record put = {.type = FMT_REC_PUT, .key = {test_key, 4}, .value_len = 200000};
        uint8_t *put_at = bytes + FMT_LOG_HDR_BYTES + 17;
        base_wcursor record = {put_at, put_at + 16};
        bool encoded = fmt_log_record_encode(&put, &record);
        CN_ASSERT(encoded);
    }
    base_wcursor out = {bytes, bytes + FMT_LOG_HDR_BYTES};
    bool encoded = fmt_log_hdr_encode(&hdr, &out);
    CN_ASSERT(encoded);
    fmt_log_block_seal(bytes, FMT_PAGE_SIZE, seed);
    return log_test_io(test, OS_IO_WRITE, log_block_offset(block), bytes);
}

/* Scans the run for root and expects good transactions to pass and the next call to fail with rule at block. */
static bool refused_after(struct log_test *test, uint32_t good, const char *rule, uint64_t block)
{
    struct log_scan scan;
    struct base_error err;
    struct log_txn_view view;
    struct fmt_log_record head;
    struct base_src value;
    bool passed = log_scan_begin(&scan, test->sch, test->file, &test->root, test->scan_block, LOG_SCAN_ACCEPT_NONE,
                                 &err) == CN_OK;
    for (uint32_t i = 0; i < good && passed; i++) passed = log_scan_next_txn(&scan, &view) == CN_OK;
    if (!passed || log_scan_next_txn(&scan, &view) != CN_ERR_CORRUPT_LOG) {
        printf("  expected: %s\n", rule);
        return false;
    }
    bool named = strcmp(err.message, rule) == 0 && err.position == block;
    if (!named) printf("  got \"%s\" at %llu, expected \"%s\"\n", err.message, (unsigned long long)err.position, rule);
    // The failure stays: no later call turns it into an end.
    return named && log_scan_next_txn(&scan, &view) == CN_ERR_CORRUPT_LOG &&
           log_scan_next_record(&scan, &head, &value) == CN_ERR_CORRUPT_LOG;
}

struct refuse_case {
    const char *rule;
    void (*build)(struct stream *stream);
    uint32_t good;
};

static void bad_checksum(struct stream *stream)
{
    add_record(stream, (struct fmt_log_record){.type = FMT_REC_TXN_BEGIN, .txn_id = 2});
    add_commit(stream, 2, 2, 0, 1);
}

static void other_txn(struct stream *stream)
{
    add_record(stream, (struct fmt_log_record){.type = FMT_REC_TXN_BEGIN, .txn_id = 2});
    add_commit(stream, 3, 2, 0, 0);
}

static void id_space(struct stream *stream)
{
    add_record(stream, (struct fmt_log_record){.type = FMT_REC_TXN_BEGIN, .txn_id = 1ull << 63});
    add_commit(stream, 1ull << 63, 2, 0, 0);
}

static void csn_gap(struct stream *stream)
{
    add_txn(stream, 2, 3);
}

static void change_count(struct stream *stream)
{
    add_record(stream, (struct fmt_log_record){.type = FMT_REC_TXN_BEGIN, .txn_id = 2});
    add_record(stream, (struct fmt_log_record){.type = FMT_REC_SEQ, .seq = 3, .graph = 1, .next = 5});
    add_commit(stream, 2, 2, 1, 0);
}

static void outside_txn(struct stream *stream)
{
    add_record(stream, (struct fmt_log_record){.type = FMT_REC_DEL, .key = {test_key, 4}});
}

static void after_end(struct stream *stream)
{
    static const uint8_t end = FMT_REC_END;
    add_txn(stream, 2, 2);
    add_bytes(stream, &end, 1);
    add_txn(stream, 3, 3);
}

static void empty_batch(struct stream *stream)
{
    static const uint8_t end = FMT_REC_END;
    add_bytes(stream, &end, 1);
}

static void value_past_end(struct stream *stream)
{
    add_record(stream, (struct fmt_log_record){.type = FMT_REC_TXN_BEGIN, .txn_id = 2});
    add_record(stream, (struct fmt_log_record){.type = FMT_REC_PUT, .key = {test_key, 4}, .value_len = 5000});
    add_bytes(stream, test_key, 4);
}

static void no_decode(struct stream *stream)
{
    static const uint8_t unknown[] = {0x07, 0, 0, 0};
    add_record(stream, (struct fmt_log_record){.type = FMT_REC_TXN_BEGIN, .txn_id = 2});
    add_bytes(stream, unknown, sizeof(unknown));
}

static void no_commit(struct stream *stream)
{
    add_record(stream, (struct fmt_log_record){.type = FMT_REC_TXN_BEGIN, .txn_id = 2});
    add_record(stream, (struct fmt_log_record){.type = FMT_REC_TXN_BEGIN, .txn_id = 3});
}

static void refuse_body(void *arg, uint32_t, int *failed)
{
    struct log_test *test = arg;
    static const struct refuse_case cases[] = {
        {"log: transaction checksum", bad_checksum, 1},
        {"log: commit record of another transaction", other_txn, 1},
        {"log: commit record of another transaction", id_space, 1},
        {"log: csn does not follow the previous commit", csn_gap, 1},
        {"log: change count", change_count, 1},
        {"log: record outside a transaction", outside_txn, 1},
        {"log: bytes after the end record", after_end, 2},
        {"log: batch without a transaction", empty_batch, 1},
        {"log: value past the end of its batch", value_past_end, 1},
        {"log: record does not decode", no_decode, 1},
        {"log: transaction without its commit record", no_commit, 1},
    };
    static struct stream stream;
    for (uint32_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        // Each case writes its own epoch from block 0, so what the cases before it wrote is left over.
        test->root.log_epoch = 10 + i;
        log_open(&test->log, test->sch, test->file, &test->root, test->buffers);
        stream.len = 0;
        add_txn(&stream, 1, 1);
        CN_CHECK(write_stream(&test->log, &stream) == CN_OK);
        stream.len = 0;
        cases[i].build(&stream);
        CN_CHECK(write_stream(&test->log, &stream) == CN_OK);
        CN_CHECK(refused_after(test, cases[i].good, cases[i].rule, 1));
    }

    // Blocks that the writer never seals: a short block before the last of its batch, and a batch above the largest.
    test->root.log_epoch = 40;
    stream.len = 0;
    add_txn(&stream, 1, 1);
    struct fmt_log_hdr hdr = {
        .batch_seq = 1, .blocks_in_batch = 2, .payload_len = (uint16_t)(stream.len - 10), .block_seq = 0};
    uint32_t crc = 0;
    static const uint8_t end = FMT_REC_END;
    add_bytes(&stream, &end, 1);
    CN_CHECK(write_raw_block(test, 40, hdr, stream.bytes, &crc) == CN_OK);
    hdr = (struct fmt_log_hdr){
        .batch_seq = 1, .block_seq = 1, .block_in_batch = 1, .blocks_in_batch = 2, .payload_len = 11, .prev_crc = crc};
    CN_CHECK(write_raw_block(test, 40, hdr, stream.bytes + stream.len - 11, &crc) == CN_OK);
    struct log_scan scan;
    struct base_error err;
    struct log_txn_view view;
    CN_CHECK(log_scan_begin(&scan, test->sch, test->file, &test->root, test->scan_block, LOG_SCAN_ACCEPT_NONE, &err) ==
             CN_OK);
    CN_CHECK(scan.batches == 1 && log_scan_next_txn(&scan, &view) == CN_ERR_CORRUPT_LOG);
    CN_CHECK(strcmp(err.message, "log: block not full before the last of its batch") == 0 && err.position == 0);

    // A batch where the last commit ends the stream (no end record after it).
    test->root.log_epoch = 39;
    stream.len = 0;
    add_txn(&stream, 1, 1);
    hdr = (struct fmt_log_hdr){.batch_seq = 1, .blocks_in_batch = 1, .payload_len = (uint16_t)stream.len};
    CN_CHECK(write_raw_block(test, 39, hdr, stream.bytes, &crc) == CN_OK);
    CN_CHECK(log_scan_begin(&scan, test->sch, test->file, &test->root, test->scan_block, LOG_SCAN_ACCEPT_NONE, &err) ==
             CN_OK);
    CN_CHECK(scan.batches == 1 && log_scan_next_txn(&scan, &view) == CN_ERR_CORRUPT_LOG);
    CN_CHECK(strcmp(err.message, "log: batch without its end record") == 0 && err.position == 0);

    // A short block inside a batch, read only while a value crosses it.
    static const uint8_t zeros[(size_t)2 * LOG_PAYLOAD_BYTES];
    test->root.log_epoch = 38;
    stream.len = 0;
    add_record(&stream, (struct fmt_log_record){.type = FMT_REC_TXN_BEGIN, .txn_id = 1});
    add_record(&stream, (struct fmt_log_record){.type = FMT_REC_PUT, .key = {test_key, 4}, .value_len = sizeof(zeros)});
    add_bytes(&stream, zeros, sizeof(zeros));
    add_commit(&stream, 1, 1, 1, 0);
    add_bytes(&stream, &end, 1);
    crc = 0;
    for (uint32_t block = 0; block < 3; block++) {
        uint32_t len = block == 2 ? stream.len - 2 * LOG_PAYLOAD_BYTES : block == 1 ? 100 : LOG_PAYLOAD_BYTES;
        hdr = (struct fmt_log_hdr){.batch_seq = 1,
                                   .block_seq = block,
                                   .block_in_batch = (uint16_t)block,
                                   .blocks_in_batch = 3,
                                   .payload_len = (uint16_t)len,
                                   .prev_crc = crc};
        CN_CHECK(write_raw_block(test, 38, hdr, stream.bytes + (size_t)block * LOG_PAYLOAD_BYTES, &crc) == CN_OK);
    }
    CN_CHECK(log_scan_begin(&scan, test->sch, test->file, &test->root, test->scan_block, LOG_SCAN_ACCEPT_NONE, &err) ==
             CN_OK);
    CN_CHECK(scan.batches == 1 && log_scan_next_txn(&scan, &view) == CN_ERR_CORRUPT_LOG);
    CN_CHECK(strcmp(err.message, "log: block not full before the last of its batch") == 0 && err.position == 1);

    test->root.log_epoch = 41;
    test->root.log_blocks = 64;
    crc = 0;
    for (uint32_t block = 0; block < 17; block++) {
        hdr = (struct fmt_log_hdr){.batch_seq = 1,
                                   .block_seq = block,
                                   .block_in_batch = (uint16_t)block,
                                   .blocks_in_batch = 17,
                                   .payload_len = block < 16 ? LOG_PAYLOAD_BYTES : 1,
                                   .prev_crc = crc};
        memset(test->scratch + (size_t)2 * FMT_PAGE_SIZE, 0, FMT_PAGE_SIZE);
        CN_CHECK(write_raw_block(test, 41, hdr, test->scratch + (size_t)2 * FMT_PAGE_SIZE, &crc) == CN_OK);
    }
    CN_CHECK(log_scan_begin(&scan, test->sch, test->file, &test->root, test->scan_block, LOG_SCAN_ACCEPT_NONE, &err) ==
             CN_OK);
    CN_CHECK(scan.batches == 1 && log_scan_next_txn(&scan, &view) == CN_ERR_CORRUPT_LOG);
    CN_CHECK(strcmp(err.message, "log: batch longer than the largest batch") == 0 && err.position == 0);

    // A sound block that breaks the chain, sits out of place or names another batch ends the complete batches. The
    // later batch proves damage.
    test->root.log_blocks = LOG_TEST_BLOCKS;
    static const enum change changes[] = {CHANGE_CHAIN, CHANGE_PLACE, CHANGE_BATCH};
    for (uint32_t i = 0; i < sizeof(changes) / sizeof(changes[0]); i++) {
        enum change change = changes[i];
        test->root.log_epoch = 50 + i;
        log_open(&test->log, test->sch, test->file, &test->root, test->buffers);
        for (uint64_t csn = 1; csn <= 3; csn++) {
            stream.len = 0;
            add_txn(&stream, csn, csn);
            CN_CHECK(write_stream(&test->log, &stream) == CN_OK);
        }
        CN_CHECK(change_block(test, 50 + i, 1, change) == CN_OK);
        CN_CHECK(log_scan_begin(&scan, test->sch, test->file, &test->root, test->scan_block, LOG_SCAN_ACCEPT_NONE,
                                &err) == CN_ERR_CORRUPT_LOG);
        CN_CHECK(strcmp(err.message, "log: a synced batch is damaged") == 0 &&
                 err.position == (change == CHANGE_BATCH ? 1 : 2));
    }

    // Blocks of an epoch 2^32 later share the checksum seed, and their epoch field keeps them out.
    test->root.log_epoch = (1ull << 32) + 60;
    log_open(&test->log, test->sch, test->file, &test->root, test->buffers);
    stream.len = 0;
    add_txn(&stream, 1, 1);
    CN_CHECK(write_stream(&test->log, &stream) == CN_OK);
    test->root.log_epoch = 60;
    CN_CHECK(log_scan_begin(&scan, test->sch, test->file, &test->root, test->scan_block, LOG_SCAN_ACCEPT_NONE, &err) ==
             CN_OK);
    CN_CHECK(scan.batches == 0 && !scan.seen && log_scan_next_txn(&scan, &view) == CN_EOF);

    // Blocks changed on disk after the run check are still refused: a batch length, then a record read again once its
    // transaction outgrew the read window.
    test->root.log_epoch = 62;
    log_open(&test->log, test->sch, test->file, &test->root, test->buffers);
    for (uint64_t csn = 1; csn <= 2; csn++) {
        stream.len = 0;
        add_txn(&stream, csn, csn);
        CN_CHECK(write_stream(&test->log, &stream) == CN_OK);
    }
    CN_CHECK(log_scan_begin(&scan, test->sch, test->file, &test->root, test->scan_block, LOG_SCAN_ACCEPT_NONE, &err) ==
             CN_OK);
    CN_CHECK(change_block(test, 62, 1, CHANGE_LENGTH) == CN_OK);
    CN_CHECK(log_scan_next_txn(&scan, &view) == CN_OK);
    CN_CHECK(log_scan_next_txn(&scan, &view) == CN_ERR_CORRUPT_LOG);
    CN_CHECK(strcmp(err.message, "log: block changed since the run was checked") == 0 && err.position == 1);

    static const uint8_t value[(size_t)20 * LOG_PAYLOAD_BYTES];
    test->root.log_epoch = 61;
    log_open(&test->log, test->sch, test->file, &test->root, test->buffers);
    stream.len = 0;
    add_record(&stream, (struct fmt_log_record){.type = FMT_REC_TXN_BEGIN, .txn_id = 1});
    add_record(&stream, (struct fmt_log_record){.type = FMT_REC_PUT, .key = {test_key, 4}, .value_len = sizeof(value)});
    add_bytes(&stream, value, sizeof(value));
    add_commit(&stream, 1, 1, 1, 0);
    CN_CHECK(write_stream(&test->log, &stream) == CN_OK);
    CN_CHECK(log_scan_begin(&scan, test->sch, test->file, &test->root, test->scan_block, LOG_SCAN_ACCEPT_NONE, &err) ==
             CN_OK);
    CN_CHECK(log_scan_next_txn(&scan, &view) == CN_OK);
    CN_CHECK(change_block(test, 61, 0, CHANGE_VALUE_LEN) == CN_OK);
    struct fmt_log_record head;
    struct base_src source;
    CN_CHECK(log_scan_next_record(&scan, &head, &source) == CN_ERR_CORRUPT_LOG);
    CN_CHECK(strcmp(err.message, "log: block changed since the run was checked") == 0 && err.position == 0);
}

CN_TEST(u_log_scan_refuse)
{
    static struct log_test test;
    CN_CHECK(log_test_start(&test, 1) == CN_OK);
    CN_CHECK(log_test_create(&test, "refuse", log_test_root(1, LOG_TEST_BLOCKS, 0)) == CN_OK);
    CN_CHECK(log_test_run(&test, 1, refuse_body, &test));
    log_test_close(&test);
    log_test_stop(&test);
}
