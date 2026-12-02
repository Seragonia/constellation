/* The log run's reservations and the batch writer: blocks sealed in order, two group buffers, one sync per batch. */
#include "log_internal.h"

enum : uint32_t { LOG_BUFFER_BLOCKS = MEM_SLAB_BYTES / FMT_PAGE_SIZE };

static uint64_t log_claim_word(uint64_t epoch, uint32_t claimed)
{
    return (uint64_t)(uint32_t)epoch << 32 | claimed;
}

void log_open(struct log *log, struct sch *sch, os_file *file, const struct fmt_root *root, uint8_t *const buffers[2])
{
    log->sch = sch;
    log->file = file;
    log->buffers[0] = buffers[0];
    log->buffers[1] = buffers[1];
    log->epoch = root->log_epoch;
    atomic_init(&log->claim, log_claim_word(root->log_epoch, 0));
    log->db_seed = log_db_seed(root);
    log->log_blocks = root->log_blocks;
    log->batch_blocks_max = fmt_batch_blocks_max(root->log_blocks);
    log->next_block = 0;
    log->batch_seq = 0;
    log->prev_crc = 0;
    log->halted = CN_OK;
    log->batch_open = false;
}

cn_status log_reserve(struct log *log, uint32_t blocks, uint32_t *epoch_tag)
{
    *epoch_tag = 0;
    CN_ASSERT(blocks > 0 && blocks <= log->batch_blocks_max);
    uint64_t word = atomic_load_explicit(&log->claim, memory_order_relaxed);
    do {
        if ((uint32_t)word > log->log_blocks - blocks) return CN_ERR_LOG_FULL;
    } while (!atomic_compare_exchange_weak_explicit(&log->claim, &word, word + blocks, memory_order_relaxed,
                                                    memory_order_relaxed));
    *epoch_tag = (uint32_t)(word >> 32);
    return CN_OK;
}

void log_unreserve(struct log *log, uint32_t blocks, uint32_t epoch_tag)
{
    uint64_t word = atomic_load_explicit(&log->claim, memory_order_relaxed);
    do {
        if ((uint32_t)(word >> 32) != epoch_tag) return;
        CN_ASSERT((uint32_t)word >= blocks);
    } while (!atomic_compare_exchange_weak_explicit(&log->claim, &word, word - blocks, memory_order_relaxed,
                                                    memory_order_relaxed));
}

void log_restart(struct log *log, uint64_t new_epoch)
{
    CN_ASSERT(!log->batch_open && new_epoch == log->epoch + 1);
    log->epoch = new_epoch;
    log->next_block = 0;
    log->batch_seq = 0;
    log->prev_crc = 0;
    // Reservations of the old epoch end here; their owners reserve again.
    atomic_store_explicit(&log->claim, log_claim_word(new_epoch, 0), memory_order_relaxed);
}

cn_status log_batch_begin(struct log *log, struct log_batch *batch, uint64_t bytes, uint32_t reserved)
{
    if (log->halted != CN_OK) return log->halted;
    CN_ASSERT(!log->batch_open && bytes > 0);
    // The end record always takes one more byte: blocks = ceil((bytes + 1) / payload).
    uint64_t blocks = bytes / LOG_PAYLOAD_BYTES + 1;
    CN_ASSERT(blocks <= log->batch_blocks_max && blocks <= reserved && blocks <= log->log_blocks - log->next_block);
    uint64_t before = atomic_fetch_sub_explicit(&log->claim, reserved - blocks, memory_order_relaxed);
    CN_ASSERT((uint32_t)before >= reserved - blocks);
    *batch =
        (struct log_batch){.log = log, .bytes_left = bytes, .first_block = log->next_block, .blocks = (uint32_t)blocks};
    log->next_block += (uint32_t)blocks;
    log->batch_open = true;
    return CN_OK;
}

static uint8_t *log_block_bytes(const struct log_batch *batch)
{
    return batch->log->buffers[batch->current] + (size_t)(batch->block - batch->buffer_base) * FMT_PAGE_SIZE;
}

static void log_seal(struct log_batch *batch)
{
    struct log *log = batch->log;
    uint8_t *block = log_block_bytes(batch);
    memset(block + FMT_LOG_HDR_BYTES + batch->fill, 0, LOG_PAYLOAD_BYTES - batch->fill);
    const struct fmt_log_hdr hdr = {.magic = FMT_LOG_MAGIC,
                                    .epoch = log->epoch,
                                    .block_seq = batch->first_block + batch->block,
                                    .batch_seq = log->batch_seq + 1,
                                    .block_in_batch = (uint16_t)batch->block,
                                    .blocks_in_batch = (uint16_t)batch->blocks,
                                    .payload_len = (uint16_t)batch->fill,
                                    .prev_crc = log->prev_crc};
    base_wcursor out = {block, block + FMT_LOG_HDR_BYTES};
    bool encoded = fmt_log_hdr_encode(&hdr, &out);
    CN_ASSERT(encoded);
    fmt_log_block_seal(block, FMT_PAGE_SIZE, log_block_seed(log->db_seed, log->epoch));
    base_cursor crc_field = {block, block + sizeof(uint32_t)};
    bool read = base_rd_u32le(&crc_field, &log->prev_crc);
    CN_ASSERT(read);
}

/* Hands the current buffer's sealed blocks to the OS; a refused submission fails like the write. */
static void log_submit(struct log_batch *batch)
{
    struct log *log = batch->log;
    os_io *req = &batch->writes[batch->current];
    req->file = log->file;
    req->offset = log_block_offset(batch->first_block + batch->buffer_base);
    req->buf = log->buffers[batch->current];
    req->len = (batch->block - batch->buffer_base) * FMT_PAGE_SIZE;
    req->op = OS_IO_WRITE;
    req->complete = nullptr;
    req->owner = nullptr;
    req->status = CN_OK;
    req->done_len = 0;
    cn_status status = os_io_submit(&req, 1);
    if (status != CN_OK) req->status = status;
    batch->writing[batch->current] = status == CN_OK;
}

/* Waits for one buffer's write, if any, and returns how it ended. */
static cn_status log_settle(struct log_batch *batch, uint8_t which)
{
    os_io *req = &batch->writes[which];
    if (batch->writing[which]) sch_wait_io(batch->log->sch, req);
    batch->writing[which] = false;
    return req->status;
}

/* Nothing is in flight on return, and no later batch can start. */
static cn_status log_fail(struct log_batch *batch, cn_status status)
{
    (void)log_settle(batch, 0);
    (void)log_settle(batch, 1);
    batch->log->halted = CN_ERR_IO_HALTED;
    batch->log->batch_open = false;
    return status;
}

/* Seals the block being filled; a full buffer, or the batch's last block, goes to disk, and filling moves to the
 * other buffer once its previous write is done. */
static cn_status log_block_done(struct log_batch *batch)
{
    log_seal(batch);
    batch->block++;
    batch->fill = 0;
    if (batch->block - batch->buffer_base < LOG_BUFFER_BLOCKS && batch->block < batch->blocks) return CN_OK;
    log_submit(batch);
    if (batch->block == batch->blocks) return CN_OK;
    batch->current ^= 1;
    batch->buffer_base = batch->block;
    cn_status status = log_settle(batch, batch->current);
    return status == CN_OK ? CN_OK : log_fail(batch, status);
}

cn_status log_batch_append(struct log_batch *batch, cn_slice piece)
{
    CN_ASSERT(batch->log->batch_open && piece.len <= batch->bytes_left);
    const uint8_t *bytes = piece.ptr;
    for (uint64_t left = piece.len; left > 0;) {
        uint32_t room = LOG_PAYLOAD_BYTES - batch->fill;
        uint32_t n = left < room ? (uint32_t)left : room;
        memcpy(log_block_bytes(batch) + FMT_LOG_HDR_BYTES + batch->fill, bytes, n);
        bytes += n;
        left -= n;
        batch->fill += n;
        batch->bytes_left -= n;
        if (batch->fill == LOG_PAYLOAD_BYTES) CN_TRY(log_block_done(batch));
    }
    return CN_OK;
}

cn_status log_batch_write_sync(struct log_batch *batch)
{
    struct log *log = batch->log;
    CN_ASSERT(log->batch_open && batch->bytes_left == 0 && batch->block + 1 == batch->blocks);
    log_block_bytes(batch)[FMT_LOG_HDR_BYTES + batch->fill++] = FMT_REC_END;
    CN_TRY(log_block_done(batch));
    cn_status status = log_settle(batch, 0);
    cn_status other = log_settle(batch, 1);
    if (status == CN_OK) status = other;
    if (status == CN_OK) status = os_file_sync(log->file);
    if (status != CN_OK) return log_fail(batch, status);
    log->batch_seq++;
    log->batch_open = false;
    return CN_OK;
}

void log_batch_abort(struct log_batch *batch)
{
    if (batch->log->batch_open) (void)log_fail(batch, CN_ERR_IO_HALTED);
}
