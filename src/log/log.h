/* Layer 7: the log run, batch writes and the recovery scan. Leader, checkpoint task and recovery only, unless stated.
 */
#ifndef CN_LOG_H
#define CN_LOG_H

#include "base.h"
#include "fmt.h"
#include "os.h"
#include "sch.h"

enum : uint32_t {
    LOG_PAYLOAD_BYTES = FMT_PAGE_SIZE - FMT_LOG_HDR_BYTES,
    /* A record head that crosses a block is reassembled: the type, two LEB128 lengths of at most 10 bytes each, and the
     * key. */
    LOG_HEAD_MAX = 1 + 10 + FMT_KEY_MAX + 10,
    /* The blocks in one slab: a group buffer, and the read window of the scan. */
    LOG_SLAB_BLOCKS = MEM_SLAB_BYTES / FMT_PAGE_SIZE,
};

/* The accept_block of log_scan_begin when the open accepts no loss. */
enum : uint64_t { LOG_SCAN_ACCEPT_NONE = UINT64_MAX };

/* Plain data owned by the engine. The fields belong to the log, and the caller reads them only where stated. */
struct log {
    struct sch *sch;
    os_file *file;
    uint8_t *buffers[2];
    uint64_t epoch;
    /* The low 32 bits of the epoch, then the number of blocks that written batches and reservations hold. Any
     * thread. */
    _Atomic uint64_t claim;
    uint32_t db_seed;
    uint32_t log_blocks;
    uint32_t batch_blocks_max;
    /* The first block of the next batch; 0 means that the epoch holds no batch yet. */
    uint32_t next_block;
    uint32_t batch_seq;
    uint32_t prev_crc;
    cn_status halted;
    bool batch_open;
};

/* One batch being written through the two group buffers. */
struct log_batch {
    struct log *log;
    os_io writes[2];
    uint64_t bytes_left;
    uint32_t first_block;
    uint32_t blocks;
    uint32_t block;
    uint32_t fill;
    uint32_t buffer_base;
    uint8_t current;
    bool writing[2];
};

struct log_txn_view {
    uint64_t txn_id;
    uint64_t nonce;
    uint64_t csn;
    uint64_t n_changes;
};

/* One scan of the run against a root: the complete batches, then their transactions and records. */
struct log_scan {
    struct sch *sch;
    os_file *file;
    uint8_t *window;
    uint8_t *block;
    struct base_error *err;
    uint64_t epoch;
    uint64_t next_csn;
    uint64_t batch_len;
    uint64_t pos;
    uint64_t txn_end;
    uint64_t txn_next;
    uint64_t value_start;
    cn_status failed;
    uint32_t seed;
    uint32_t log_blocks;
    uint32_t window_first;
    uint32_t window_blocks;
    uint32_t slow_end; /* blocks below it, in a slab whose read failed twice, are read one at a time */
    uint32_t matched;
    uint32_t batches;
    uint32_t batch;
    uint32_t batch_first;
    uint32_t batch_blocks;
    uint32_t checked_end;
    /* Found by log_scan_begin and read by the caller. The unreadable blocks, which are counted as invalid, lie in
     * [unreadable_first, unreadable_end). tail_blocks counts the blocks that pass the checksum for the epoch, from the
     * first block after the complete batches. dropped_from_block is that first block when an accepted loss dropped
     * batches, else LOG_SCAN_ACCEPT_NONE. */
    uint32_t unreadable_blocks;
    uint32_t unreadable_first;
    uint32_t unreadable_end;
    uint32_t tail_blocks;
    uint64_t dropped_from_block;
    bool lost_acknowledged;
    bool seen;
    bool in_txn;
    uint8_t head[LOG_HEAD_MAX];
};

/* Starts the root's log epoch at block 0. buffers are two slabs of MEM_ACC_RES_COMMIT, borrowed until the database
 * closes. Group buffer 0 is free for the root encode whenever no batch is open. */
void log_open(struct log *log, struct sch *sch, os_file *file, const struct fmt_root *root, uint8_t *const buffers[2]);
/* Any thread. blocks is the count for one transaction, at most the batch maximum. CN_ERR_LOG_FULL until a checkpoint
 * restarts the run. *epoch_tag names the epoch that the blocks belong to. */
[[nodiscard]] cn_status log_reserve(struct log *log, uint32_t blocks, uint32_t *epoch_tag);
/* Any thread. Gives back blocks that no batch will use. Does nothing if the run has restarted since they were
 * reserved. */
void log_unreserve(struct log *log, uint32_t blocks, uint32_t epoch_tag);
/* Worker. bytes is the sum of the batch's txn_log_bytes, and reserved is the number of blocks that its entries reserved
 * in this epoch. What the batch does not use goes back to the run, and the caller must not unreserve any of reserved
 * afterwards. CN_ERR_IO_HALTED after any failed batch. */
[[nodiscard]] cn_status log_batch_begin(struct log *log, struct log_batch *batch, uint64_t bytes, uint32_t reserved);
/* Worker, holding no latch: the next bytes of the record stream. A record may span calls. After a failure, the caller
 * ends the batch with log_batch_abort. */
[[nodiscard]] cn_status log_batch_append(struct log_batch *batch, cn_slice piece);
/* Worker: once exactly bytes have been appended, adds the end record and waits for durability. Any error ends the batch
 * and halts the log. */
[[nodiscard]] cn_status log_batch_write_sync(struct log_batch *batch);
/* Worker: called when a redo list could not be read back. Waits for the writes of the batch and halts the log. */
void log_batch_abort(struct log_batch *batch);
/* Called by the checkpoint while it holds the queue, after both roots name new_epoch, the next epoch. */
void log_restart(struct log *log, uint64_t new_epoch);

/* Worker: checks the whole run against root and counts its complete batches. block_buf is one page-aligned slab that
 * the scan borrows. A slab whose read fails twice is read block by block, each block twice; a block that still fails is
 * unreadable. The candidate batch is the first block after the complete batches and, if that block starts batch k + 1,
 * the rest of the batch. When it has an unreadable block, the result is CN_ERR_IO with the block in err, unless the
 * first unreadable block is accept_block: then it and every later batch are dropped. CN_ERR_CORRUPT_LOG when a synced
 * batch is damaged, with the block in err (may be nullptr). CN_ERR_IO for a run past the end of the file or a refused
 * read. */
[[nodiscard]] cn_status log_scan_begin(struct log_scan *scan, struct sch *sch, os_file *file,
                                       const struct fmt_root *root, uint8_t *block_buf, uint64_t accept_block,
                                       struct base_error *err);
/* Worker: the next transaction, verified whole (checksum, csn chain, change count) before it is returned. CN_EOF after
 * the last one; CN_ERR_CORRUPT_LOG and CN_ERR_IO on errors. */
[[nodiscard]] cn_status log_scan_next_txn(struct log_scan *scan, struct log_txn_view *out);
/* Worker: the next PUT, DEL, ADD or SEQ record of that transaction; CN_EOF after its last one. head->key borrows from
 * the scan, and the value of a PUT reads its bytes block by block through block_buf. Both stay valid until the next
 * scan call. */
[[nodiscard]] cn_status log_scan_next_record(struct log_scan *scan, struct fmt_log_record *head,
                                             struct base_src *value);

#endif
