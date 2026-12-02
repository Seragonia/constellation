/* Log block header and checksum, log records and the batch size formulas. */
#include "fmt_cursor.h"

bool fmt_log_hdr_encode(const struct fmt_log_hdr *hdr, base_wcursor *out)
{
    base_wcursor cur = *out;
    bool ok = base_wr_u32le(&cur, hdr->crc) && base_wr_u32le(&cur, hdr->magic) && base_wr_u64le(&cur, hdr->epoch) &&
              base_wr_u32le(&cur, hdr->block_seq) && base_wr_u32le(&cur, hdr->batch_seq) &&
              base_wr_u16le(&cur, hdr->block_in_batch) && base_wr_u16le(&cur, hdr->blocks_in_batch) &&
              base_wr_u16le(&cur, hdr->flags) && base_wr_u16le(&cur, hdr->payload_len) &&
              base_wr_u32le(&cur, hdr->prev_crc) && base_wr_u32le(&cur, hdr->reserved);
    return fmt_wr_commit(out, cur, ok);
}

cn_status fmt_log_block_check(const uint8_t *block, uint32_t page_size, uint32_t seed, struct fmt_log_hdr *out)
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
    if (hdr.crc != fmt_block_crc(block, page_size, seed) || hdr.magic != FMT_LOG_MAGIC || hdr.flags != 0 ||
        hdr.reserved != 0 || hdr.payload_len > page_size - FMT_LOG_HDR_BYTES || hdr.batch_seq == 0 ||
        hdr.block_in_batch >= hdr.blocks_in_batch)
        return CN_ERR_CORRUPT_LOG;
    uint8_t tail = 0;
    for (uint32_t i = FMT_LOG_HDR_BYTES + hdr.payload_len; i < page_size; i++) tail |= block[i];
    if (tail != 0) return CN_ERR_CORRUPT_LOG;
    *out = hdr;
    return CN_OK;
}

void fmt_log_block_seal(uint8_t *block, uint32_t page_size, uint32_t seed)
{
    fmt_page_seal(block, page_size, seed);
}

uint64_t fmt_log_record_size(uint8_t type, uint64_t key_len, uint64_t val_len)
{
    switch (type) {
    case FMT_REC_END: return 1;
    case FMT_REC_TXN_BEGIN: return FMT_TXN_BEGIN_BYTES;
    case FMT_REC_SEQ: return FMT_SEQ_RECORD_BYTES;
    case FMT_REC_TXN_COMMIT: return FMT_TXN_COMMIT_BYTES;
    default: break;
    }
    uint64_t size = 1 + base_leb128_size(key_len);
    bool overflow = ckd_add(&size, size, key_len);
    if (type == FMT_REC_PUT)
        overflow = overflow || ckd_add(&size, size, base_leb128_size(val_len)) || ckd_add(&size, size, val_len);
    else if (type == FMT_REC_ADD)
        overflow = overflow || ckd_add(&size, size, sizeof(int64_t));
    else
        CN_ASSERT(type == FMT_REC_DEL);
    CN_ASSERT(!overflow);
    return size;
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
    CN_ASSERT(payload > BATCH_TAIL_BYTES);
    return payload - BATCH_TAIL_BYTES;
}

static bool key_encode(cn_slice key, base_wcursor *cur)
{
    return key.len <= FMT_KEY_MAX && base_wr_leb128(cur, key.len) && base_wr_bytes(cur, key.ptr, key.len);
}

static bool key_decode(base_cursor *cur, cn_slice *key)
{
    uint64_t key_len = 0;
    return base_rd_leb128(cur, &key_len) && key_len <= FMT_KEY_MAX && fmt_rd_slice(cur, key_len, key);
}

bool fmt_log_record_encode(const struct fmt_log_record *record, base_wcursor *out)
{
    base_wcursor cur = *out;
    bool ok = base_wr_u8(&cur, record->type);
    switch (record->type) {
    case FMT_REC_END: break;
    case FMT_REC_TXN_BEGIN: ok = ok && base_wr_u64le(&cur, record->txn_id) && base_wr_u64le(&cur, record->nonce); break;
    case FMT_REC_PUT: ok = ok && key_encode(record->key, &cur) && base_wr_leb128(&cur, record->value_len); break;
    case FMT_REC_DEL: ok = ok && key_encode(record->key, &cur); break;
    case FMT_REC_SEQ:
        ok = ok && base_wr_u16le(&cur, record->seq) && base_wr_u64le(&cur, record->graph) &&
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
    case FMT_REC_PUT: ok = ok && key_decode(&cur, &out->key) && base_rd_leb128(&cur, &out->value_len); break;
    case FMT_REC_DEL: ok = ok && key_decode(&cur, &out->key); break;
    case FMT_REC_SEQ:
        ok =
            ok && base_rd_u16le(&cur, &out->seq) && base_rd_u64le(&cur, &out->graph) && base_rd_u64le(&cur, &out->next);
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
