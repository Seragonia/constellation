/* libFuzzer: the log block check after resealing, then every record of the payload. A header and each record that
 * decode must encode back to their bytes. */
#include "fmt.h"

// NOLINTNEXTLINE(readability-identifier-naming,misc-use-internal-linkage): libFuzzer names its entry point
int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);

// NOLINTNEXTLINE(readability-identifier-naming)
int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    enum : uint32_t { SEED = 0x106 };
    static uint8_t block[FMT_PAGE_SIZE];
    memset(block, 0, sizeof block);
    memcpy(block, data, size < sizeof block ? size : sizeof block);
    if (size > 0 && (data[0] & 1) != 0) fmt_log_block_seal(block, FMT_PAGE_SIZE, SEED);
    struct fmt_log_hdr hdr;
    struct base_error err;
    uint8_t head[FMT_KEY_MAX + 32];
    if (fmt_log_block_check(block, FMT_PAGE_SIZE, SEED, &hdr, &err) == CN_OK) {
        base_wcursor hdr_out = {head, head + sizeof head};
        CN_ASSERT(fmt_log_hdr_encode(&hdr, &hdr_out) && hdr_out.p == head + FMT_LOG_HDR_BYTES &&
                  memcmp(head, block, FMT_LOG_HDR_BYTES) == 0);
    } else {
        CN_ASSERT(err.message[0] != 0);
    }
    size_t used = size < sizeof block ? size : sizeof block;
    base_cursor payload = {block + (used < FMT_LOG_HDR_BYTES ? used : FMT_LOG_HDR_BYTES), block + used};
    struct fmt_log_record record;
    for (const uint8_t *start = payload.p; fmt_log_record_decode(&payload, &record); start = payload.p) {
        // A record that decodes has a size and encodes back to its bytes, up to its streamed PUT value.
        base_wcursor out = {head, head + sizeof head};
        CN_ASSERT(fmt_log_record_encode(&record, &out) && out.p - head == payload.p - start &&
                  memcmp(head, start, (size_t)(payload.p - start)) == 0);
        uint64_t record_size = fmt_log_record_size(record.type, record.key.len, record.value_len);
        CN_ASSERT(record_size == (uint64_t)(out.p - head) + record.value_len);
        if (record.type == FMT_REC_END) break;
    }
    return 0;
}
