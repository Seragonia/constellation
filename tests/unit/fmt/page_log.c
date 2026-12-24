/* The checksums and rules of pages and log blocks, the sizes of log records, and the batch limits. */
#include "cn_test.h"
#include "fmt.h"

enum : uint32_t { DB_SEED = 0x04030201, LOG_SEED = 0x04030201 ^ 9 };

static uint8_t page[FMT_PAGE_SIZE];

/* Writes a page header field by field, so that it can break any rule, then seals the page. */
static void page_raw(const struct fmt_page_hdr *hdr)
{
    memset(page, 0x5A, sizeof page);
    base_wcursor out = {page, page + FMT_PAGE_HDR_BYTES};
    bool ok = base_wr_u32le(&out, 0) && base_wr_u8(&out, hdr->page_type) && base_wr_u8(&out, hdr->flags) &&
              base_wr_u16le(&out, hdr->level) && base_wr_u64le(&out, hdr->page_id) &&
              base_wr_u64le(&out, hdr->write_gen) && base_wr_u32le(&out, hdr->tree_id) &&
              base_wr_u16le(&out, hdr->n_entries) && base_wr_u16le(&out, hdr->free_off);
    CN_ASSERT(ok);
    fmt_page_seal(page, FMT_PAGE_SIZE, DB_SEED);
}

static struct fmt_page_hdr page_hdr(uint8_t page_type, uint16_t level, uint16_t free_off)
{
    return (struct fmt_page_hdr){0, page_type, 0, level, (uint64_t)1 << 35, 77, 0xDEADBEEF, 3, free_off};
}

/* The encoder writes exactly the raw bytes of a header that the check accepts, and refuses one that the check
 * refuses. */
static bool encoder_agrees(const struct fmt_page_hdr *hdr, bool valid)
{
    uint8_t bytes[FMT_PAGE_HDR_BYTES];
    base_wcursor out = {bytes, bytes + sizeof bytes};
    bool written = fmt_page_hdr_encode(hdr, &out);
    if (!valid) return !written && out.p == bytes;
    return written && memcmp(bytes + 4, page + 4, FMT_PAGE_HDR_BYTES - 4) == 0;
}

struct page_case {
    struct fmt_page_hdr hdr;
    const char *rule;
};

CN_TEST(u_fmt_page_check)
{
    struct fmt_page_hdr hdr;
    struct base_error err;
    struct fmt_page_hdr sample = page_hdr(FMT_PAGE_INNER, 2, 900);
    page_raw(&sample);
    CN_CHECK(fmt_page_check(page, FMT_PAGE_SIZE, DB_SEED, &hdr, &err) == CN_OK && encoder_agrees(&sample, true));
    CN_CHECK(hdr.page_type == FMT_PAGE_INNER && hdr.flags == 0 && hdr.level == 2 && hdr.page_id == (uint64_t)1 << 35);
    CN_CHECK(hdr.write_gen == 77 && hdr.tree_id == 0xDEADBEEF && hdr.n_entries == 3 && hdr.free_off == 900);
    CN_CHECK(hdr.crc == base_crc32c(DB_SEED, page + 4, FMT_PAGE_SIZE - 4));
    CN_CHECK(page[4] == FMT_PAGE_INNER && page[6] == 2 && page[8 + 4] == 8 && page[24] == 0xEF && page[30] == 0x84);

    CN_CHECK(fmt_page_check(page, FMT_PAGE_SIZE, DB_SEED + 1, &hdr, &err) == CN_ERR_CORRUPT_PAGE && hdr.page_id == 0);
    CN_CHECK(strcmp(err.message, "page: checksum") == 0);
    page[FMT_PAGE_SIZE - 1] ^= 1;
    CN_CHECK(fmt_page_check(page, FMT_PAGE_SIZE, DB_SEED, &hdr, &err) == CN_ERR_CORRUPT_PAGE);

    // Each broken rule is refused by the check, with its name, and by the encoder.
    static const uint8_t reserved_types[] = {0, 1, 2, 6, 10, 14, 255};
    static const uint16_t outside[] = {0, FMT_PAGE_HDR_BYTES - 1, FMT_PAGE_SIZE + 1};
    struct page_case cases[16];
    uint32_t n = 0;
    for (uint32_t i = 0; i < sizeof reserved_types; i++)
        cases[n++] = (struct page_case){page_hdr(reserved_types[i], 0, 32), "page: reserved page_type"};
    for (uint32_t i = 0; i < sizeof outside / sizeof outside[0]; i++)
        cases[n++] =
            (struct page_case){page_hdr(FMT_PAGE_LOB_DATA, 0, outside[i]), "page: free_off outside the page body"};
    // No page flag is defined. A leaf, and any page outside the inner levels of a tree, has level 0. An inner page has
    // level 1 to 34.
    cases[n] = (struct page_case){page_hdr(FMT_PAGE_LEAF_SLOTTED, 0, 32), "page: flags not zero"};
    cases[n++].hdr.flags = 1;
    cases[n++] = (struct page_case){page_hdr(FMT_PAGE_LEAF_PACKED, 1, 32), "page: level not the page type's"};
    cases[n++] = (struct page_case){page_hdr(FMT_PAGE_LOB_INDEX, 1, 32), "page: level not the page type's"};
    cases[n++] = (struct page_case){page_hdr(FMT_PAGE_INNER, 0, 32), "page: level not the page type's"};
    cases[n++] =
        (struct page_case){page_hdr(FMT_PAGE_INNER, FMT_TREE_HEIGHT_MAX, 32), "page: level not the page type's"};
    for (uint32_t i = 0; i < n; i++) {
        page_raw(&cases[i].hdr);
        cn_status status = fmt_page_check(page, FMT_PAGE_SIZE, DB_SEED, &hdr, &err);
        if (status != CN_ERR_CORRUPT_PAGE || strcmp(err.message, cases[i].rule) != 0) printf("  case %u\n", i);
        CN_CHECK(status == CN_ERR_CORRUPT_PAGE && strcmp(err.message, cases[i].rule) == 0);
        CN_CHECK(encoder_agrees(&cases[i].hdr, false));
    }

    // free_off is an offset: a full LOB_DATA page has it at the page end, after PS - 32 content bytes, and an empty one
    // has it at 32.
    static const struct fmt_page_hdr valid[] = {
        {0, FMT_PAGE_LOB_DATA, 0, 0, 1, 1, 1, 0, FMT_PAGE_SIZE},
        {0, FMT_PAGE_LOB_DATA, 0, 0, 1, 1, 1, 0, FMT_PAGE_HDR_BYTES},
        {0, FMT_PAGE_INNER, 0, FMT_TREE_HEIGHT_MAX - 1, 1, 1, 1, 0, FMT_PAGE_SIZE},
        {0, FMT_PAGE_LEAF_PACKED, 0, 0, 1, 1, 1, 0, FMT_PAGE_SIZE},
    };
    for (uint32_t i = 0; i < sizeof valid / sizeof valid[0]; i++) {
        page_raw(&valid[i]);
        CN_CHECK(fmt_page_check(page, FMT_PAGE_SIZE, DB_SEED, &hdr, nullptr) == CN_OK &&
                 encoder_agrees(&valid[i], true));
    }
}

static struct fmt_log_hdr log_sample(void)
{
    return (struct fmt_log_hdr){0, FMT_LOG_MAGIC, 9, 17, 4, 1, 2, 0, 100, 0x12345678, 0};
}

/* Writes a log block header field by field, so that it can break any rule, then a payload of 0x33 bytes, then seals the
 * block. */
static void log_seal(const struct fmt_log_hdr *hdr)
{
    memset(page, 0, sizeof page);
    base_wcursor out = {page, page + FMT_LOG_HDR_BYTES};
    bool ok = base_wr_u32le(&out, 0) && base_wr_u32le(&out, hdr->magic) && base_wr_u64le(&out, hdr->epoch) &&
              base_wr_u32le(&out, hdr->block_seq) && base_wr_u32le(&out, hdr->batch_seq) &&
              base_wr_u16le(&out, hdr->block_in_batch) && base_wr_u16le(&out, hdr->blocks_in_batch) &&
              base_wr_u16le(&out, hdr->flags) && base_wr_u16le(&out, hdr->payload_len) &&
              base_wr_u32le(&out, hdr->prev_crc) && base_wr_u32le(&out, hdr->reserved);
    CN_ASSERT(ok);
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
    uint8_t written[FMT_LOG_HDR_BYTES];
    base_wcursor out = {written, written + sizeof written};
    CN_CHECK(fmt_log_hdr_encode(&hdr, &out) && memcmp(written + 4, page + 4, FMT_LOG_HDR_BYTES - 4) == 0);
    CN_CHECK(fmt_log_block_check(page, FMT_PAGE_SIZE, LOG_SEED ^ 1, &back, &err) == CN_ERR_CORRUPT_LOG &&
             back.epoch == 0);

    // A byte after the payload, even when sealed, breaks the rule that the rest is zero.
    page[FMT_LOG_HDR_BYTES + 100] = 1;
    fmt_log_block_seal(page, FMT_PAGE_SIZE, LOG_SEED);
    CN_CHECK(fmt_log_block_check(page, FMT_PAGE_SIZE, LOG_SEED, &back, &err) == CN_ERR_CORRUPT_LOG);
    CN_CHECK(strcmp(err.message, "log block: byte after the payload not zero") == 0);

    // Each broken header rule is refused by the check, with its name, and by the encoder.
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
        out = (base_wcursor){written, written + sizeof written};
        CN_CHECK(!fmt_log_hdr_encode(&broken[i], &out) && out.p == written);
    }
    hdr.payload_len = FMT_PAGE_SIZE - FMT_LOG_HDR_BYTES;
    log_seal(&hdr);
    out = (base_wcursor){written, written + sizeof written};
    CN_CHECK(fmt_log_block_check(page, FMT_PAGE_SIZE, LOG_SEED, &back, &err) == CN_OK &&
             fmt_log_hdr_encode(&hdr, &out));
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
    // A record which no batch can hold has size 0, whatever the lengths: nothing traps.
    CN_CHECK(fmt_log_record_size(0x07, 2, 0) == 0 && fmt_log_record_size(FMT_REC_DEL, 1, 0) == 0);
    CN_CHECK(fmt_log_record_size(FMT_REC_ADD, FMT_KEY_MAX + 1, 0) == 0 &&
             fmt_log_record_size(FMT_REC_DEL, UINT64_MAX, 0) == 0);
    CN_CHECK(fmt_log_record_size(FMT_REC_PUT, 2, FMT_BATCH_PAYLOAD_MAX + 1) == 0);
    CN_CHECK(fmt_log_record_size(FMT_REC_PUT, UINT64_MAX, UINT64_MAX) == 0);
    CN_CHECK(fmt_log_record_size(FMT_REC_PUT, 2, 0) == 0);
    // The largest PUT is a whole batch, with type, key length, 2-byte key, 3-byte value length and value.
    CN_CHECK(fmt_log_record_size(FMT_REC_PUT, 2, FMT_BATCH_PAYLOAD_MAX - 7) == FMT_BATCH_PAYLOAD_MAX);
    CN_CHECK(fmt_log_record_size(FMT_REC_PUT, 2, FMT_BATCH_PAYLOAD_MAX - 6) == 0);
    // DEL and ADD do not carry any value, so val_len does not count.
    CN_CHECK(fmt_log_record_size(FMT_REC_DEL, 2, UINT64_MAX) == 4);
    CN_CHECK(fmt_log_record_size(FMT_REC_ADD, 2, UINT64_MAX) == 12);

    uint32_t default_blocks = (8u << 20) / FMT_PAGE_SIZE;
    uint32_t min_blocks = FMT_LOG_BYTES_MIN / FMT_PAGE_SIZE;
    CN_CHECK(fmt_batch_blocks_max(default_blocks) == 256 && fmt_batch_blocks_max(min_blocks) == 16);
    CN_CHECK(fmt_batch_blocks_max(1023) == 255 && fmt_batch_blocks_max(FMT_LOG_BYTES_MAX / FMT_PAGE_SIZE) == 256);
    uint64_t payload_max = fmt_batch_payload_max(FMT_PAGE_SIZE, default_blocks);
    CN_CHECK(payload_max == 1038320);
    CN_CHECK(fmt_batch_payload_max(FMT_PAGE_SIZE, min_blocks) == 16 * (FMT_PAGE_SIZE - FMT_LOG_HDR_BYTES) - 16);

    // One PUT sized so that its transaction is exactly the batch limit fits, and one byte more does not.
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
    // An unknown summary kind may fill the largest summary.
    static const uint8_t unknown_summary[FMT_INNER_SUMMARY_MAX] = {FMT_SUMMARY_SIGNATURE + 1};
    struct fmt_inner_cell inner = {{1, 1}, 1, {long_key, sizeof long_key}, {unknown_summary, sizeof unknown_summary}};
    out = (base_wcursor){cell_bytes, cell_bytes + sizeof cell_bytes};
    CN_CHECK(fmt_inner_cell_encode(&inner, &out) && out.p == cell_bytes + FMT_INNER_CELL_MAX);
}
