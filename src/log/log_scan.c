/* The recovery scan: complete batches of the root's epoch, a torn tail told from a damaged synced batch, then each
 * transaction verified whole before its records are handed out. */
#include "log_internal.h"

enum : uint64_t { LOG_ID_SPACE = 1ull << 63 };

static cn_status scan_corrupt(struct log_scan *scan, uint64_t block, const char *rule)
{
    base_error_set(scan->err, CN_ERR_CORRUPT_LOG, 0, rule);
    if (scan->err != nullptr) scan->err->position = block;
    return CN_ERR_CORRUPT_LOG;
}

/* The block of the current batch that holds stream byte pos. */
static uint64_t scan_block_of(const struct log_scan *scan, uint64_t pos)
{
    return scan->batch_first + pos / LOG_PAYLOAD_BYTES;
}

/* Points scan->block at block, reading the window of blocks from it when it is not loaded. A read that fails is tried
 * once more; a second failure is the scan's error, never a torn block: an acknowledged batch behind a passing device
 * fault must not be dropped, and the next open can try again. */
static cn_status scan_read(struct log_scan *scan, uint32_t block)
{
    if (block - scan->window_first >= scan->window_blocks) {
        uint32_t left = scan->log_blocks - block;
        scan->window_first = block;
        scan->window_blocks = 0;
        uint32_t count = left < LOG_SLAB_BLOCKS ? left : LOG_SLAB_BLOCKS;
        cn_status status = CN_OK;
        for (uint32_t attempt = 0; attempt < 2; attempt++) {
            os_io req = {.file = scan->file,
                         .offset = log_block_offset(block),
                         .buf = scan->window,
                         .len = count * FMT_PAGE_SIZE,
                         .op = OS_IO_READ};
            os_io *one = &req;
            CN_TRY(os_io_submit(&one, 1));
            sch_wait_io(scan->sch, &req);
            status = req.status;
            if (status == CN_OK) break;
        }
        // Past the end of the file too: the open has one error for a run it cannot read.
        if (status != CN_OK) return CN_ERR_IO;
        scan->window_blocks = count;
    }
    scan->block = scan->window + (size_t)(block - scan->window_first) * FMT_PAGE_SIZE;
    return CN_OK;
}

/* Whether the block passes its checksum and header checks for the root's epoch. */
static cn_status scan_probe(struct log_scan *scan, uint32_t block, struct fmt_log_hdr *hdr, bool *valid)
{
    *valid = false;
    CN_TRY(scan_read(scan, block));
    *valid =
        fmt_log_block_check(scan->block, FMT_PAGE_SIZE, scan->seed, hdr, nullptr) == CN_OK && hdr->epoch == scan->epoch;
    return CN_OK;
}

/* The complete batches from block 0: valid, chained blocks of consecutive batches. Returns the first block after
 * them. */
static cn_status scan_complete_batches(struct log_scan *scan, uint32_t *after)
{
    uint32_t prev_crc = 0, batch_start = 0;
    uint16_t blocks_in_batch = 0;
    for (uint32_t block = 0; block < scan->log_blocks; block++) {
        struct fmt_log_hdr hdr;
        bool valid = false;
        CN_TRY(scan_probe(scan, block, &hdr, &valid));
        if (!valid) break;
        scan->seen = true;
        uint32_t index = block - batch_start;
        if (index == 0) blocks_in_batch = hdr.blocks_in_batch;
        if (hdr.block_seq != block || hdr.prev_crc != prev_crc || hdr.batch_seq != scan->batches + 1 ||
            hdr.block_in_batch != index || hdr.blocks_in_batch != blocks_in_batch)
            break;
        prev_crc = hdr.crc;
        if (index + 1 == blocks_in_batch) {
            scan->batches++;
            batch_start = block + 1;
        }
    }
    *after = batch_start;
    return CN_OK;
}

cn_status log_scan_begin(struct log_scan *scan, struct sch *sch, os_file *file, const struct fmt_root *root,
                         uint8_t *block_buf, struct base_error *err)
{
    *scan = (struct log_scan){.sch = sch,
                              .file = file,
                              .err = err,
                              .epoch = root->log_epoch,
                              .seed = log_block_seed(log_db_seed(root), root->log_epoch),
                              .log_blocks = root->log_blocks,
                              .matched = UINT32_MAX};
    scan->window = block_buf;
    scan->block = block_buf;
    if (ckd_add(&scan->next_csn, root->ckpt_csn, 1)) scan->next_csn = UINT64_MAX;
    uint32_t after = 0;
    cn_status status = scan_complete_batches(scan, &after);
    scan->checked_end = after;
    // A later batch proves batch k + 1 was synced: rule 1 of the writer never starts a batch before the last sync.
    for (uint32_t block = after; status == CN_OK && block < scan->log_blocks; block++) {
        struct fmt_log_hdr hdr;
        bool valid = false;
        status = scan_probe(scan, block, &hdr, &valid);
        if (status != CN_OK || !valid) continue;
        scan->seen = true;
        if (hdr.batch_seq > scan->batches + 1) status = scan_corrupt(scan, block, "log: a synced batch is damaged");
    }
    scan->failed = status;
    return status;
}

bool log_scan_seen(const struct log_scan *scan)
{
    return scan->seen;
}

/* The loaded block is block index of the current batch, as the run check found it; out is its header. */
static cn_status scan_block_matches(struct log_scan *scan, uint32_t index, struct fmt_log_hdr *out)
{
    uint32_t block = scan->batch_first + index;
    bool last = index + 1 == scan->batch_blocks;
    struct fmt_log_hdr hdr;
    const char *rule = "log: block changed since the run was checked";
    if (fmt_log_block_check(scan->block, FMT_PAGE_SIZE, scan->seed, &hdr, nullptr) == CN_OK &&
        hdr.epoch == scan->epoch && hdr.block_seq == block && hdr.batch_seq == scan->batch &&
        hdr.block_in_batch == index && hdr.blocks_in_batch == scan->batch_blocks) {
        if (last ? hdr.payload_len > 0 : hdr.payload_len == LOG_PAYLOAD_BYTES) {
            *out = hdr;
            scan->matched = block;
            return CN_OK;
        }
        rule = "log: block not full before the last of its batch";
    }
    return scan_corrupt(scan, block, rule);
}

static cn_status scan_batch_block(struct log_scan *scan, uint32_t index)
{
    CN_TRY(scan_read(scan, scan->batch_first + index));
    if (scan->matched == scan->batch_first + index) return CN_OK;
    struct fmt_log_hdr hdr;
    return scan_block_matches(scan, index, &hdr);
}

/* Steps to the next complete batch and learns its stream length from its last block. */
static cn_status scan_open_batch(struct log_scan *scan)
{
    scan->batch_first += scan->batch_blocks;
    scan->batch++;
    scan->batch_blocks = 0;
    scan->batch_len = 0;
    scan->pos = 0;
    CN_TRY(scan_read(scan, scan->batch_first));
    struct fmt_log_hdr hdr;
    if (fmt_log_block_check(scan->block, FMT_PAGE_SIZE, scan->seed, &hdr, nullptr) != CN_OK)
        return scan_corrupt(scan, scan->batch_first, "log: block changed since the run was checked");
    if (hdr.blocks_in_batch > fmt_batch_blocks_max(scan->log_blocks))
        return scan_corrupt(scan, scan->batch_first, "log: batch longer than the largest batch");
    // Batches end where the run check found them, so every block read stays inside the run.
    if (hdr.blocks_in_batch > scan->checked_end - scan->batch_first)
        return scan_corrupt(scan, scan->batch_first, "log: block changed since the run was checked");
    scan->batch_blocks = hdr.blocks_in_batch;
    CN_TRY(scan_block_matches(scan, 0, &hdr));
    uint32_t last = scan->batch_blocks - 1;
    if (last > 0) {
        CN_TRY(scan_read(scan, scan->batch_first + last));
        CN_TRY(scan_block_matches(scan, last, &hdr));
    }
    scan->batch_len = (uint64_t)last * LOG_PAYLOAD_BYTES + hdr.payload_len;
    return CN_OK;
}

/* Copies stream bytes [pos, pos + len) of the batch to dst, or adds them to crc. */
static cn_status scan_span(struct log_scan *scan, uint64_t pos, uint64_t len, uint8_t *dst, uint32_t *crc)
{
    CN_ASSERT(pos <= scan->batch_len && len <= scan->batch_len - pos);
    while (len > 0) {
        uint32_t offset = (uint32_t)(pos % LOG_PAYLOAD_BYTES);
        CN_TRY(scan_batch_block(scan, (uint32_t)(pos / LOG_PAYLOAD_BYTES)));
        uint32_t n = len < LOG_PAYLOAD_BYTES - offset ? (uint32_t)len : LOG_PAYLOAD_BYTES - offset;
        const uint8_t *bytes = scan->block + FMT_LOG_HDR_BYTES + offset;
        if (dst != nullptr) {
            memcpy(dst, bytes, n);
            dst += n;
        }
        if (crc != nullptr) *crc = base_crc32c(*crc, bytes, n);
        pos += n;
        len -= n;
    }
    return CN_OK;
}

/* Decodes the record head at pos into scan->head, which the key then borrows. A head that crosses a block is read
 * whole only when the bytes of this block do not decode. */
static cn_status scan_head(struct log_scan *scan, uint64_t pos, struct fmt_log_record *out, uint32_t *head_len)
{
    *head_len = 0;
    uint64_t left = scan->batch_len - pos;
    uint64_t want = left < LOG_HEAD_MAX ? left : LOG_HEAD_MAX;
    uint64_t in_block = LOG_PAYLOAD_BYTES - pos % LOG_PAYLOAD_BYTES;
    uint64_t have = want < in_block ? want : in_block;
    CN_TRY(scan_span(scan, pos, have, scan->head, nullptr));
    base_cursor cur = {scan->head, scan->head + have};
    if (!fmt_log_record_decode(&cur, out) && have < want) {
        CN_TRY(scan_span(scan, pos + have, want - have, scan->head + have, nullptr));
        cur = (base_cursor){scan->head, scan->head + want};
        (void)fmt_log_record_decode(&cur, out);
    }
    if (cur.p == scan->head) return scan_corrupt(scan, scan_block_of(scan, pos), "log: record does not decode");
    *head_len = (uint32_t)(cur.p - scan->head);
    return CN_OK;
}

/* Reads one transaction from its TXN_BEGIN at scan->pos to its TXN_COMMIT, checking everything the commit claims. */
static cn_status scan_verify_txn(struct log_scan *scan, const struct fmt_log_record *begin, uint32_t begin_len,
                                 struct log_txn_view *out)
{
    uint32_t crc = base_crc32c(0, scan->head, begin_len);
    uint64_t here = scan->pos + begin_len, changes = 0;
    for (;;) {
        struct fmt_log_record rec;
        uint32_t len = 0;
        CN_TRY(scan_head(scan, here, &rec, &len));
        uint64_t block = scan_block_of(scan, here);
        switch (rec.type) {
        case FMT_REC_PUT:
            if (rec.value_len > scan->batch_len - here - len)
                return scan_corrupt(scan, block, "log: value past the end of its batch");
            crc = base_crc32c(crc, scan->head, len);
            CN_TRY(scan_span(scan, here + len, rec.value_len, nullptr, &crc));
            here += len + rec.value_len;
            changes++;
            break;
        case FMT_REC_DEL:
        case FMT_REC_ADD: changes++; [[fallthrough]];
        case FMT_REC_SEQ:
            crc = base_crc32c(crc, scan->head, len);
            here += len;
            break;
        case FMT_REC_TXN_COMMIT:
            crc = base_crc32c(crc, scan->head, len - sizeof(uint32_t));
            if (rec.txn_crc != crc) return scan_corrupt(scan, block, "log: transaction checksum");
            if (rec.txn_id != begin->txn_id || begin->txn_id >= LOG_ID_SPACE)
                return scan_corrupt(scan, block, "log: commit record of another transaction");
            if (rec.csn != scan->next_csn || rec.csn >= LOG_ID_SPACE)
                return scan_corrupt(scan, block, "log: csn does not follow the previous commit");
            if (rec.n_changes != changes) return scan_corrupt(scan, block, "log: change count");
            // The writer ends every batch with an end record, so a commit never ends the stream.
            if (here + len == scan->batch_len) return scan_corrupt(scan, block, "log: batch without its end record");
            *out = (struct log_txn_view){
                .txn_id = rec.txn_id, .nonce = begin->nonce, .csn = rec.csn, .n_changes = changes};
            scan->txn_end = here;
            scan->txn_next = here + len;
            return CN_OK;
        default: return scan_corrupt(scan, block, "log: transaction without its commit record");
        }
    }
}

static cn_status scan_next_txn(struct log_scan *scan, struct log_txn_view *out)
{
    if (scan->in_txn) scan->pos = scan->txn_next;
    scan->in_txn = false;
    struct fmt_log_record rec;
    uint32_t len = 0;
    for (;;) {
        bool opened = scan->pos == scan->batch_len;
        if (opened) {
            if (scan->batch == scan->batches) return CN_EOF;
            CN_TRY(scan_open_batch(scan));
        }
        CN_TRY(scan_head(scan, scan->pos, &rec, &len));
        if (rec.type == FMT_REC_TXN_BEGIN) break;
        uint64_t block = scan_block_of(scan, scan->pos);
        if (rec.type != FMT_REC_END) return scan_corrupt(scan, block, "log: record outside a transaction");
        if (opened) return scan_corrupt(scan, block, "log: batch without a transaction");
        if (scan->pos + len != scan->batch_len) return scan_corrupt(scan, block, "log: bytes after the end record");
        scan->pos = scan->batch_len;
    }
    CN_TRY(scan_verify_txn(scan, &rec, len, out));
    scan->next_csn++;
    scan->pos += len;
    scan->in_txn = true;
    return CN_OK;
}

cn_status log_scan_next_txn(struct log_scan *scan, struct log_txn_view *out)
{
    *out = (struct log_txn_view){0};
    if (scan->failed != CN_OK) return scan->failed;
    cn_status status = scan_next_txn(scan, out);
    if (status != CN_OK && status != CN_EOF) scan->failed = status;
    return status;
}

static cn_status scan_value_read(const struct base_src *src, uint64_t off, uint8_t *dst, uint32_t cap, uint32_t *n)
{
    struct log_scan *scan = src->ctx;
    *n = 0;
    CN_ASSERT(off <= src->len);
    if (scan->failed != CN_OK) return scan->failed;
    uint64_t left = src->len - off;
    uint32_t count = cap < left ? cap : (uint32_t)left;
    cn_status status = scan_span(scan, scan->value_start + off, count, dst, nullptr);
    if (status != CN_OK) {
        scan->failed = status;
        return status;
    }
    *n = count;
    return CN_OK;
}

static cn_status scan_next_record(struct log_scan *scan, struct fmt_log_record *head, struct base_src *value)
{
    if (scan->pos == scan->txn_end) return CN_EOF;
    uint32_t len = 0;
    CN_TRY(scan_head(scan, scan->pos, head, &len));
    uint64_t end = scan->pos + len;
    bool body = head->type == FMT_REC_PUT || head->type == FMT_REC_DEL || head->type == FMT_REC_ADD ||
                head->type == FMT_REC_SEQ;
    if (!body || end > scan->txn_end || head->value_len > scan->txn_end - end)
        return scan_corrupt(scan, scan_block_of(scan, scan->pos), "log: block changed since the run was checked");
    if (head->type == FMT_REC_PUT) {
        scan->value_start = end;
        *value = (struct base_src){.len = head->value_len, .read_at = scan_value_read, .ctx = scan};
    }
    scan->pos = end + head->value_len;
    return CN_OK;
}

cn_status log_scan_next_record(struct log_scan *scan, struct fmt_log_record *head, struct base_src *value)
{
    *head = (struct fmt_log_record){0};
    *value = (struct base_src){0};
    CN_ASSERT(scan->in_txn || scan->failed != CN_OK);
    if (scan->failed != CN_OK) return scan->failed;
    cn_status status = scan_next_record(scan, head, value);
    if (status != CN_OK && status != CN_EOF) scan->failed = status;
    return status;
}
