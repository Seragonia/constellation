/* Page and log block checksums and rules, log record sizes and the batch limits. */
#include "cn_test.h"
#include "fmt.h"

enum : uint32_t { DB_SEED = 0x04030201, LOG_SEED = 0x04030201 ^ 9 };

static uint8_t page[FMT_PAGE_SIZE];

static void page_sample(uint8_t page_type, uint16_t free_off)
{
    memset(page, 0x5A, sizeof page);
    struct fmt_page_hdr hdr = {0, page_type, 1, 2, (uint64_t)1 << 35, 77, 0xDEADBEEF, 3, free_off};
    base_wcursor out = {page, page + sizeof page};
    CN_ASSERT(fmt_page_hdr_encode(&hdr, &out) && out.p == page + FMT_PAGE_HDR_BYTES);
    fmt_page_seal(page, FMT_PAGE_SIZE, DB_SEED);
}

CN_TEST(u_fmt_page_check)
{
    struct fmt_page_hdr hdr;
    struct base_error err;
    page_sample(FMT_PAGE_LEAF_PACKED, 900);
    CN_CHECK(fmt_page_check(page, FMT_PAGE_SIZE, DB_SEED, &hdr, &err) == CN_OK);
    CN_CHECK(hdr.page_type == FMT_PAGE_LEAF_PACKED && hdr.flags == 1 && hdr.level == 2 &&
             hdr.page_id == (uint64_t)1 << 35);
    CN_CHECK(hdr.write_gen == 77 && hdr.tree_id == 0xDEADBEEF && hdr.n_entries == 3 && hdr.free_off == 900);
    CN_CHECK(hdr.crc == base_crc32c(DB_SEED, page + 4, FMT_PAGE_SIZE - 4));
    CN_CHECK(page[4] == FMT_PAGE_LEAF_PACKED && page[8 + 4] == 8 && page[24] == 0xEF && page[30] == 0x84);

    CN_CHECK(fmt_page_check(page, FMT_PAGE_SIZE, DB_SEED + 1, &hdr, &err) == CN_ERR_CORRUPT_PAGE && hdr.page_id == 0);
    CN_CHECK(strcmp(err.message, "page: checksum") == 0);
    page[FMT_PAGE_SIZE - 1] ^= 1;
    CN_CHECK(fmt_page_check(page, FMT_PAGE_SIZE, DB_SEED, &hdr, &err) == CN_ERR_CORRUPT_PAGE);
    static const uint8_t reserved_types[] = {0, 1, 2, 6, 10, 14, 255};
    for (uint32_t i = 0; i < sizeof reserved_types; i++) {
        page_sample(reserved_types[i], 32);
        CN_CHECK(fmt_page_check(page, FMT_PAGE_SIZE, DB_SEED, &hdr, &err) == CN_ERR_CORRUPT_PAGE);
        CN_CHECK(strcmp(err.message, "page: reserved page_type") == 0);
    }
    // free_off is an offset: a full LOB_DATA page has it at the page end, PS - 32 content bytes; an empty one at 32.
    page_sample(FMT_PAGE_LOB_DATA, FMT_PAGE_SIZE);
    CN_CHECK(fmt_page_check(page, FMT_PAGE_SIZE, DB_SEED, &hdr, &err) == CN_OK);
    CN_CHECK(hdr.free_off - FMT_PAGE_HDR_BYTES == FMT_PAGE_SIZE - 32);
    page_sample(FMT_PAGE_LOB_DATA, FMT_PAGE_HDR_BYTES);
    CN_CHECK(fmt_page_check(page, FMT_PAGE_SIZE, DB_SEED, &hdr, nullptr) == CN_OK);
    static const uint16_t outside[] = {0, FMT_PAGE_HDR_BYTES - 1, FMT_PAGE_SIZE + 1};
    for (uint32_t i = 0; i < sizeof outside / sizeof outside[0]; i++) {
        page_sample(FMT_PAGE_LOB_DATA, outside[i]);
        CN_CHECK(fmt_page_check(page, FMT_PAGE_SIZE, DB_SEED, &hdr, &err) == CN_ERR_CORRUPT_PAGE);
        CN_CHECK(strcmp(err.message, "page: free_off outside the page body") == 0);
    }
}

static struct fmt_log_hdr log_sample(void)
{
    return (struct fmt_log_hdr){0, FMT_LOG_MAGIC, 9, 17, 4, 1, 2, 0, 100, 0x12345678, 0};
}

static void log_seal(const struct fmt_log_hdr *hdr)
{
    memset(page, 0, sizeof page);
    base_wcursor out = {page, page + sizeof page};
    CN_ASSERT(fmt_log_hdr_encode(hdr, &out) && out.p == page + FMT_LOG_HDR_BYTES);
    uint32_t payload = hdr->payload_len < FMT_PAGE_SIZE - FMT_LOG_HDR_BYTES ? hdr->payload_len : 0;
    memset(page + FMT_LOG_HDR_BYTES, 0x33, payload);
    fmt_log_block_seal(page, FMT_PAGE_SIZE, LOG_SEED);
}

CN_TEST(u_fmt_log_block_check)
{
    struct fmt_log_hdr hdr = log_sample();
    struct fmt_log_hdr back;
    struct base_error err;
    log_seal(&hdr);
    CN_CHECK(fmt_log_block_check(page, FMT_PAGE_SIZE, LOG_SEED, &back, &err) == CN_OK);
    CN_CHECK(back.epoch == 9 && back.block_seq == 17 && back.batch_seq == 4 && back.block_in_batch == 1);
    CN_CHECK(back.blocks_in_batch == 2 && back.payload_len == 100 && back.prev_crc == 0x12345678);
    CN_CHECK(page[4] == 'C' && page[5] == 'N' && page[6] == 'L' && page[7] == 'G' && page[30] == 100);
    CN_CHECK(fmt_log_block_check(page, FMT_PAGE_SIZE, LOG_SEED ^ 1, &back, &err) == CN_ERR_CORRUPT_LOG &&
             back.epoch == 0);

    // A byte after the payload, sealed, still breaks the rule that the rest is zero.
    page[FMT_LOG_HDR_BYTES + 100] = 1;
    fmt_log_block_seal(page, FMT_PAGE_SIZE, LOG_SEED);
    CN_CHECK(fmt_log_block_check(page, FMT_PAGE_SIZE, LOG_SEED, &back, &err) == CN_ERR_CORRUPT_LOG);
    CN_CHECK(strcmp(err.message, "log block: byte after the payload not zero") == 0);

    static const char *const rules[] = {
        "log block: magic, flags or reserved field",           "log block: magic, flags or reserved field",
        "log block: magic, flags or reserved field",           "log block: payload_len beyond the block",
        "log block: batch_seq or block position in its batch", "log block: batch_seq or block position in its batch",
        "log block: batch_seq or block position in its batch"};
    struct fmt_log_hdr broken[7];
    for (uint32_t i = 0; i < 7; i++) broken[i] = log_sample();
    broken[0].magic ^= 1;
    broken[1].flags = 1;
    broken[2].reserved = 1;
    broken[3].payload_len = FMT_PAGE_SIZE - FMT_LOG_HDR_BYTES + 1;
    broken[4].batch_seq = 0;
    broken[5].block_in_batch = 2;
    broken[6].blocks_in_batch = 0;
    for (uint32_t i = 0; i < 7; i++) {
        log_seal(&broken[i]);
        CN_CHECK(fmt_log_block_check(page, FMT_PAGE_SIZE, LOG_SEED, &back, &err) == CN_ERR_CORRUPT_LOG);
        CN_CHECK(strcmp(err.message, rules[i]) == 0);
    }
    hdr.payload_len = FMT_PAGE_SIZE - FMT_LOG_HDR_BYTES;
    log_seal(&hdr);
    CN_CHECK(fmt_log_block_check(page, FMT_PAGE_SIZE, LOG_SEED, &back, &err) == CN_OK);
}

static const uint8_t key_bytes[FMT_KEY_MAX] = {1, 1};

CN_TEST(u_fmt_log_sizes)
{
    static const uint64_t key_lens[] = {2, 127, 128, FMT_KEY_MAX};
    static const uint64_t value_lens[] = {1, 127, 128, FMT_BATCH_PAYLOAD_MAX - 1 - 2 - FMT_KEY_MAX - 3};
    static const uint8_t types[] = {FMT_REC_END, FMT_REC_TXN_BEGIN,  FMT_REC_PUT, FMT_REC_DEL,
                                    FMT_REC_SEQ, FMT_REC_TXN_COMMIT, FMT_REC_ADD};
    uint8_t head[600];
    for (uint32_t i = 0; i < sizeof types; i++) {
        for (uint32_t j = 0; j < sizeof key_lens / sizeof key_lens[0]; j++) {
            for (uint32_t value_index = 0; value_index < sizeof value_lens / sizeof value_lens[0]; value_index++) {
                bool keyed = types[i] == FMT_REC_PUT || types[i] == FMT_REC_DEL || types[i] == FMT_REC_ADD;
                struct fmt_log_record record = {.type = types[i], .next = UINT64_MAX, .seq = FMT_SEQ_NODE};
                record.key = (cn_slice){key_bytes, keyed ? key_lens[j] : 0};
                record.value_len = types[i] == FMT_REC_PUT ? value_lens[value_index] : 0;
                base_wcursor out = {head, head + sizeof head};
                CN_CHECK(fmt_log_record_encode(&record, &out));
                uint64_t encoded = (uint64_t)(out.p - head) + record.value_len;
                CN_CHECK(fmt_log_record_size(types[i], record.key.len, record.value_len) == encoded);
            }
        }
    }
    CN_CHECK(fmt_log_record_size(FMT_REC_TXN_BEGIN, 0, 0) == FMT_TXN_BEGIN_BYTES);
    CN_CHECK(fmt_log_record_size(FMT_REC_SEQ, 0, 0) == FMT_SEQ_RECORD_BYTES);
    CN_CHECK(fmt_log_record_size(FMT_REC_TXN_COMMIT, 0, 0) == FMT_TXN_COMMIT_BYTES);
    // A record no batch can hold has size 0, whatever its lengths: nothing traps.
    CN_CHECK(fmt_log_record_size(0x07, 2, 0) == 0 && fmt_log_record_size(FMT_REC_DEL, 1, 0) == 0);
    CN_CHECK(fmt_log_record_size(FMT_REC_ADD, FMT_KEY_MAX + 1, 0) == 0 &&
             fmt_log_record_size(FMT_REC_DEL, UINT64_MAX, 0) == 0);
    CN_CHECK(fmt_log_record_size(FMT_REC_PUT, 2, FMT_BATCH_PAYLOAD_MAX + 1) == 0);
    CN_CHECK(fmt_log_record_size(FMT_REC_PUT, UINT64_MAX, UINT64_MAX) == 0);
    CN_CHECK(fmt_log_record_size(FMT_REC_PUT, 2, 0) == 0);
    // The largest PUT is a whole batch: type, key length, 2-byte key, 3-byte value length, value.
    CN_CHECK(fmt_log_record_size(FMT_REC_PUT, 2, FMT_BATCH_PAYLOAD_MAX - 7) == FMT_BATCH_PAYLOAD_MAX);
    CN_CHECK(fmt_log_record_size(FMT_REC_PUT, 2, FMT_BATCH_PAYLOAD_MAX - 6) == 0);
    // DEL and ADD carry no value, so val_len does not count.
    CN_CHECK(fmt_log_record_size(FMT_REC_DEL, 2, UINT64_MAX) == 4);
    CN_CHECK(fmt_log_record_size(FMT_REC_ADD, 2, UINT64_MAX) == 12);

    uint32_t default_blocks = FMT_LOG_BYTES_DEFAULT / FMT_PAGE_SIZE;
    uint32_t min_blocks = FMT_LOG_BYTES_MIN / FMT_PAGE_SIZE;
    CN_CHECK(fmt_batch_blocks_max(default_blocks) == 256 && fmt_batch_blocks_max(min_blocks) == 16);
    CN_CHECK(fmt_batch_blocks_max(1023) == 255 && fmt_batch_blocks_max(FMT_LOG_BYTES_MAX / FMT_PAGE_SIZE) == 256);
    uint64_t payload_max = fmt_batch_payload_max(FMT_PAGE_SIZE, default_blocks);
    CN_CHECK(payload_max == 1038320);
    CN_CHECK(fmt_batch_payload_max(FMT_PAGE_SIZE, min_blocks) == 16 * (FMT_PAGE_SIZE - FMT_LOG_HDR_BYTES) - 16);

    // One PUT sized so its transaction is exactly the batch limit fits; one byte more does not.
    uint64_t frame = FMT_TXN_BEGIN_BYTES + FMT_TXN_COMMIT_BYTES;
    // A PUT head is a DEL record of the same key, then the 3-byte value length.
    uint64_t value_len = payload_max - frame - fmt_log_record_size(FMT_REC_DEL, 20, 0) - 3;
    uint64_t txn_bytes = frame + fmt_log_record_size(FMT_REC_PUT, 20, value_len);
    CN_CHECK(base_leb128_size(value_len) == 3 && txn_bytes == payload_max);
    CN_CHECK(frame + fmt_log_record_size(FMT_REC_PUT, 20, value_len + 1) > payload_max);

    // A delta cell with the longest key and the largest inline value behind its flag byte is exactly CELL_MAX.
    static uint8_t cell_bytes[FMT_CELL_MAX + 1];
    static uint8_t value[FMT_INLINE_VALUE_MAX + 1];
    static uint8_t long_key[FMT_INNER_KEY_MAX];
    struct fmt_leaf_cell cell = {{long_key, sizeof long_key}, {value, sizeof value}, false};
    base_wcursor out = {cell_bytes, cell_bytes + sizeof cell_bytes};
    CN_CHECK(fmt_leaf_cell_encode(&cell, &out) && out.p == cell_bytes + FMT_CELL_MAX);
    struct fmt_inner_cell inner = {{1, 1}, 1, {long_key, sizeof long_key}, {value, FMT_INNER_SUMMARY_MAX}};
    out = (base_wcursor){cell_bytes, cell_bytes + sizeof cell_bytes};
    CN_CHECK(fmt_inner_cell_encode(&inner, &out) && out.p == cell_bytes + FMT_INNER_CELL_MAX);
}
