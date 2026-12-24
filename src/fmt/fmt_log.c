/* The log block header and checksum, log records and the batch size formulas. */
#include "fmt_cursor.h"

static_assert(FMT_BATCH_PAYLOAD_MAX == 256 * (FMT_PAGE_SIZE - FMT_LOG_HDR_BYTES) - 16);

/* The header rule that is broken, or nullptr; the checksum and the bytes after the payload are checked with the
 * block. */
static const char *log_hdr_rule(const struct fmt_log_hdr *hdr, uint32_t page_size)
{
    if (hdr->magic != FMT_LOG_MAGIC || hdr->flags != 0 || hdr->reserved != 0)
        return "log block: magic, flags or reserved field";
    if (hdr->payload_len > page_size - FMT_LOG_HDR_BYTES) return "log block: payload_len beyond the block";
    if (hdr->batch_seq == 0 || hdr->block_in_batch >= hdr->blocks_in_batch)
        return "log block: batch_seq or block position in its batch";
    return nullptr;
}

bool fmt_log_hdr_encode(const struct fmt_log_hdr *hdr, base_wcursor *out)
{
    base_wcursor cur = *out;
    bool ok = log_hdr_rule(hdr, FMT_PAGE_SIZE) == nullptr && base_wr_u32le(&cur, hdr->crc) &&
              base_wr_u32le(&cur, hdr->magic) && base_wr_u64le(&cur, hdr->epoch) &&
              base_wr_u32le(&cur, hdr->block_seq) && base_wr_u32le(&cur, hdr->batch_seq) &&
              base_wr_u16le(&cur, hdr->block_in_batch) && base_wr_u16le(&cur, hdr->blocks_in_batch) &&
              base_wr_u16le(&cur, hdr->flags) && base_wr_u16le(&cur, hdr->payload_len) &&
              base_wr_u32le(&cur, hdr->prev_crc) && base_wr_u32le(&cur, hdr->reserved);
    return fmt_wr_commit(out, cur, ok);
}

cn_status fmt_log_block_check(const uint8_t *block, uint32_t page_size, uint32_t seed, struct fmt_log_hdr *out,
                              struct base_error *err)
{
    *out = (struct fmt_log_hdr){0};
    CN_ASSERT(page_size > FMT_LOG_HDR_BYTES);
    base_cursor cur = {block, block + FMT_LOG_HDR_BYTES};
    struct fmt_log_hdr hdr = {0};
    bool ok = base_rd_u32le(&cur, &hdr.crc) && base_rd_u32le(&cur, &hdr.magic) && base_rd_u64le(&cur, &hdr.epoch) &&
              base_rd_u32le(&cur, &hdr.block_seq) && base_rd_u32le(&cur, &hdr.batch_seq) &&
              base_rd_u16le(&cur, &hdr.block_in_batch) && base_rd_u16le(&cur, &hdr.blocks_in_batch) &&
              base_rd_u16le(&cur, &hdr.flags) && base_rd_u16le(&cur, &hdr.payload_len) &&
              base_rd_u32le(&cur, &hdr.prev_crc) && base_rd_u32le(&cur, &hdr.reserved);
    CN_ASSERT(ok);
    const char *broken =
        hdr.crc != fmt_block_crc(block, page_size, seed) ? "log block: checksum" : log_hdr_rule(&hdr, page_size);
    uint8_t tail = 0;
    for (uint32_t i = FMT_LOG_HDR_BYTES + hdr.payload_len; broken == nullptr && i < page_size; i++) tail |= block[i];
    if (tail != 0) broken = "log block: byte after the payload not zero";
    if (broken != nullptr) return base_error_set(err, CN_ERR_CORRUPT_LOG, 0, broken);
    *out = hdr;
    return CN_OK;
}

void fmt_log_block_seal(uint8_t *block, uint32_t page_size, uint32_t seed)
{
    fmt_page_seal(block, page_size, seed);
}

/* Every key starts with its keyspace tag. */
enum : uint32_t { KEY_MIN = 2 };

static bool key_len_valid(uint64_t key_len)
{
    return key_len >= KEY_MIN && key_len <= FMT_KEY_MAX;
}

uint64_t fmt_log_record_size(uint8_t type, uint64_t key_len, uint64_t val_len)
{
    switch (type) {
    case FMT_REC_END: return 1;
    case FMT_REC_TXN_BEGIN: return FMT_TXN_BEGIN_BYTES;
    case FMT_REC_SEQ: return FMT_SEQ_RECORD_BYTES;
    case FMT_REC_TXN_COMMIT: return FMT_TXN_COMMIT_BYTES;
    case FMT_REC_PUT:
    case FMT_REC_DEL:
    case FMT_REC_ADD: break;
    default: return 0;
    }
    // A PUT carries one whole value encoding, which is at least its tag byte.
    if (!key_len_valid(key_len) || (type == FMT_REC_PUT && (val_len == 0 || val_len > FMT_BATCH_PAYLOAD_MAX))) return 0;
    uint64_t size = 1 + base_leb128_size(key_len) + key_len;
    if (type == FMT_REC_PUT) size += base_leb128_size(val_len) + val_len;
    if (type == FMT_REC_ADD) size += sizeof(int64_t);
    return size <= FMT_BATCH_PAYLOAD_MAX ? size : 0;
}

uint32_t fmt_batch_blocks_max(uint32_t log_blocks)
{
    return log_blocks / 4 < 256 ? log_blocks / 4 : 256;
}

uint64_t fmt_batch_payload_max(uint32_t page_size, uint32_t log_blocks)
{
    // The end-of-records byte and the padding after it always fit in the last 16 bytes.
    enum : uint32_t { BATCH_TAIL_BYTES = 16 };
    CN_ASSERT(page_size > FMT_LOG_HDR_BYTES);
    uint64_t payload = (uint64_t)fmt_batch_blocks_max(log_blocks) * (page_size - FMT_LOG_HDR_BYTES);
    CN_ASSERT(payload > BATCH_TAIL_BYTES && payload - BATCH_TAIL_BYTES <= FMT_BATCH_PAYLOAD_MAX);
    return payload - BATCH_TAIL_BYTES;
}

static bool key_encode(cn_slice key, base_wcursor *cur)
{
    return key_len_valid(key.len) && base_wr_leb128(cur, key.len) && base_wr_bytes(cur, key.ptr, key.len);
}

static bool key_decode(base_cursor *cur, cn_slice *key)
{
    uint64_t key_len = 0;
    return base_rd_leb128(cur, &key_len) && key_len_valid(key_len) && fmt_rd_slice(cur, key_len, key);
}

static bool seq_valid(uint16_t seq)
{
    return seq >= FMT_SEQ_TXN && seq <= FMT_SEQ_STAGING_OWNER;
}

bool fmt_log_record_encode(const struct fmt_log_record *record, base_wcursor *out)
{
    base_wcursor cur = *out;
    bool ok = base_wr_u8(&cur, record->type);
    switch (record->type) {
    case FMT_REC_END: break;
    case FMT_REC_TXN_BEGIN: ok = ok && base_wr_u64le(&cur, record->txn_id) && base_wr_u64le(&cur, record->nonce); break;
    case FMT_REC_PUT:
        ok = ok && fmt_log_record_size(FMT_REC_PUT, record->key.len, record->value_len) != 0 &&
             key_encode(record->key, &cur) && base_wr_leb128(&cur, record->value_len);
        break;
    case FMT_REC_DEL: ok = ok && key_encode(record->key, &cur); break;
    case FMT_REC_SEQ:
        ok = ok && seq_valid(record->seq) && base_wr_u16le(&cur, record->seq) && base_wr_u64le(&cur, record->graph) &&
             base_wr_u64le(&cur, record->next);
        break;
    case FMT_REC_TXN_COMMIT:
        ok = ok && base_wr_u64le(&cur, record->txn_id) && base_wr_u64le(&cur, record->csn) &&
             base_wr_u64le(&cur, record->n_changes) && base_wr_u32le(&cur, record->txn_crc);
        break;
    case FMT_REC_ADD: ok = ok && key_encode(record->key, &cur) && base_wr_u64le(&cur, (uint64_t)record->delta); break;
    default: ok = false;
    }
    return fmt_wr_commit(out, cur, ok);
}

bool fmt_log_record_decode(base_cursor *input, struct fmt_log_record *out)
{
    *out = (struct fmt_log_record){0};
    base_cursor cur = *input;
    uint64_t delta = 0;
    bool ok = base_rd_u8(&cur, &out->type);
    switch (out->type) {
    case FMT_REC_END: break;
    case FMT_REC_TXN_BEGIN: ok = ok && base_rd_u64le(&cur, &out->txn_id) && base_rd_u64le(&cur, &out->nonce); break;
    case FMT_REC_PUT:
        ok = ok && key_decode(&cur, &out->key) && base_rd_leb128(&cur, &out->value_len) &&
             fmt_log_record_size(FMT_REC_PUT, out->key.len, out->value_len) != 0;
        break;
    case FMT_REC_DEL: ok = ok && key_decode(&cur, &out->key); break;
    case FMT_REC_SEQ:
        ok = ok && base_rd_u16le(&cur, &out->seq) && seq_valid(out->seq) && base_rd_u64le(&cur, &out->graph) &&
             base_rd_u64le(&cur, &out->next);
        break;
    case FMT_REC_TXN_COMMIT:
        ok = ok && base_rd_u64le(&cur, &out->txn_id) && base_rd_u64le(&cur, &out->csn) &&
             base_rd_u64le(&cur, &out->n_changes) && base_rd_u32le(&cur, &out->txn_crc);
        break;
    case FMT_REC_ADD:
        ok = ok && key_decode(&cur, &out->key) && base_rd_u64le(&cur, &delta);
        out->delta = (int64_t)delta;
        break;
    default: ok = false;
    }
    return fmt_rd_commit(input, cur, ok, out, sizeof *out);
}
