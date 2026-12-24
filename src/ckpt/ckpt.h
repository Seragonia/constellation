/* Layer 7, one per open database: creation, recovery, checkpoints, both commit paths, sequences, commit outcomes and
 * the one halt. api's engine embeds it. Engine workers unless stated. */
#ifndef CN_CKPT_H
#define CN_CKPT_H

#include "base.h"
#include "bt.h"
#include "constellation.h"
#include "log.h"
#include "txn.h"

#define CKPT_CORRUPTION_CLEAR 1
#define CKPT_TEST_HOLD        1
#define CKPT_TEMP_SHARES_FILE 1

enum : uint32_t {
    CKPT_DIRTY_MAX = 256,
    CKPT_SEQ_ENTRY_BYTES = 32,
    CKPT_SEQ_TABLE_MIN = 64,
    CKPT_SEQ_TABLE_MAX = 4096,
    CKPT_PINS_MAX = FMT_DURABLE_PINS,
    CKPT_SPACE_PAGES = 2048,
    /* open flags, the values of cn_open_options.flags */
    CKPT_OPEN_READ_ONLY = 0x01u,
    CKPT_OPEN_REQUIRE_SERIALIZABLE = 0x08u,
    CKPT_OPEN_ACCEPT_LOG_LOSS = 0x20u,
    CKPT_OPEN_IMAGE_ONLY = 0x40u,
    /* checkpoint reasons */
    CKPT_REASON_LOG = 1u << 0,
    CKPT_REASON_COMMIT = 1u << 1,
    CKPT_REASON_CLOSE = 1u << 2,
    CKPT_REASON_TIMER = 1u << 3,
    CKPT_REASON_SEQ = 1u << 4,
    CKPT_REASON_REPAIR = 1u << 5,
    CKPT_REASON_SPACE = 1u << 6,
};

enum : uint64_t { CKPT_FLOOR_HOLD = 1ull << 20, CKPT_ID_SPACE = 1ull << 63 };

/* api fills it from cn_open_options. db_id comes from entropy, so the file slot can be attached with its seed first. */
struct ckpt_create_opts {
    uint8_t db_id[16];
    uint64_t log_bytes;
    uint64_t wall_ns;
};

/* The database file is attached to the pool at db_slot. temp holds redo lists. */
struct ckpt_deps {
    mem_runtime *mem;
    struct sch *sch;
    buf_pool *buf;
    uint8_t db_slot;
    bool temp_shares_file;
    uint8_t pad[6];
    os_file *file;
    struct tmp_space *temp;
    uint64_t arena_bytes;
    uint64_t max_file_bytes;
    /* The sizes store_open takes: background task slots, and catalog cache entries (a power of two). */
    uint32_t claim_slots;
    uint32_t cat_entries;
    /* The accept-loss open repairs only the block that a refused open reported (cn_error position). */
    uint64_t accept_log_loss_block;
};

struct ckpt;
void ckpt_test_hold(struct ckpt *ckp, bool hold);
uint64_t ckpt_corruption_mark(struct ckpt *ckp);
void ckpt_corruption_clear(struct ckpt *ckp, uint64_t mark);
[[nodiscard]] cn_status ckpt_commit_owned(struct ckpt *ckp, struct txn *txn, struct sch_wait_desc *wait,
                                          struct cn_commit_info *out, const struct sch_owner *owner);

/* The bytes of the fixed state at this arena, for T in 01-memory.md. */
uint64_t ckpt_fixed_bytes(uint64_t arena_bytes);
/* On a worker, before the open: the db_id of a valid root, read with R2's slot reads and writing nothing. With no valid
 * root, *restart when the file proves an interrupted creation (a creation record, or a file of at most one slot that is
 * all zero); else CN_ERR_IO if a slot was unreadable, CN_ERR_FORMAT_VERSION or CN_ERR_FORMAT_FEATURE for a newer file,
 * CN_ERR_CORRUPT_ROOT. */
[[nodiscard]] cn_status ckpt_probe(struct sch *sch, os_file *file, uint8_t db_id[16], bool *restart);
/* A new file of the root slots and the log run holding the default graph, both slots at generation 2 and synced.
 * CN_ERR_ARGUMENT for a log size outside its limits, the I/O errors, CN_ERR_DISK_FULL (also before any write when the
 * log run leaves no page under max_file_bytes), CN_ERR_UNSUPPORTED_DEVICE. */
[[nodiscard]] cn_status ckpt_create(const struct ckpt_deps *deps, const struct ckpt_create_opts *opts,
                                    struct base_error *err);
/* R1 to R11. On CN_OK *out is the open database. On any error nothing is left open, and nothing was written but pages
 * free in the recovered root, or the steps of R10. */
[[nodiscard]] cn_status ckpt_recover(const struct ckpt_deps *deps, uint32_t open_flags, struct cn_recovery_info *info,
                                     struct ckpt **out, struct base_error *err);
/* The transaction manager recovery opened (api statements). */
struct txn_mgr *ckpt_txn_mgr(const struct ckpt *ckp);
/* The open's store. api calls store_start on it from the host thread before the first statement. */
struct store *ckpt_store(const struct ckpt *ckp);
/* Any thread: asks the checkpoint task for a checkpoint. *ticket names the first one that will serve it.
 * CN_ERR_IO_HALTED after a halt, CN_ERR_NOT_ALLOWED on a read-only open. */
[[nodiscard]] cn_status ckpt_request(struct ckpt *ckp, uint32_t reason, uint32_t *ticket);
/* Worker, holding nothing: CN_OK with *ended the status of the checkpoint that served ticket, else CN_WAIT with wait
 * armed. */
[[nodiscard]] cn_status ckpt_wait(struct ckpt *ckp, uint32_t ticket, struct sch_wait_desc *wait, cn_status *ended);
/* Worker, as P1 seals the redo stream: runs P1 to P7 or the checkpoint path, and the caller then ends or rolls back
 * txn. On CN_WAIT with wait armed, the caller calls again with the same txn and does not touch it in between. Otherwise
 * CN_OK (txn_end), CN_COMMIT_UNKNOWN with the token in out (the engine halted, txn_abandon), or an error that left txn
 * uncommitted (txn_rollback). out may be null. */
[[nodiscard]] cn_status ckpt_commit(struct ckpt *ckp, struct txn *txn, struct sch_wait_desc *wait,
                                    struct cn_commit_info *out);
/* CN_OUTCOME_* in *outcome; CN_ERR_FOREIGN_TOKEN. */
[[nodiscard]] cn_status ckpt_commit_outcome(struct ckpt *ckp, const uint8_t token[32], uint32_t *outcome,
                                            uint64_t *csn);
/* Any thread: takes n values from first. CN_ERR_ID_SPACE past 2^63 - 1, moving nothing. CN_WAIT when the table is full
 * of moved entries, after requesting a checkpoint, holding nothing, with wait armed until a checkpoint ends. */
[[nodiscard]] cn_status ckpt_seq_take(struct ckpt *ckp, uint16_t seq, uint64_t graph, uint64_t n,
                                      struct sch_wait_desc *wait, uint64_t *first);
/* For a bulk load, before its checkpoint commit: the sequence starts at next or above. */
[[nodiscard]] cn_status ckpt_seq_raise(struct ckpt *ckp, uint16_t seq, uint64_t graph, uint64_t next);
/* For the status sweep, before it removes the KS_STATUS row of id. CN_OK raises the outcome floor past id. CN_ERR_BUSY
 * while the floor hold of an unclean open stands, and the row then stays. */
[[nodiscard]] cn_status ckpt_outcome_floor_raise(struct ckpt *ckp, uint64_t id);
/* Frozen view of job's durable pin, its csn for txn_begin_view_task; null when root has no pin of job. */
struct view *ckpt_pin_view(struct ckpt *ckp, uint64_t job, uint64_t *csn);
/* CN_ERR_BUSY past 4. */
[[nodiscard]] cn_status ckpt_pin_add(struct ckpt *ckp, uint64_t job, struct txn *txn);
[[nodiscard]] cn_status ckpt_pin_drop(struct ckpt *ckp, uint64_t job, struct txn *txn);
/* Before txn_rollback of a transaction that added or dropped a pin: a later one at its address must not commit that. */
void ckpt_pin_forget(struct ckpt *ckp, const struct txn *txn);
/* The jobs of the root's pins, and their number. */
uint32_t ckpt_pin_jobs(struct ckpt *ckp, uint64_t jobs[CKPT_PINS_MAX]);
/* Host thread: sets the ring that CHECKPOINT events go to from now on. nullptr, the default, emits none. */
void ckpt_set_events(struct ckpt *ckp, struct base_events *events);
/* Any thread. The first status wins. Halts the log, the file's slot and every later commit and checkpoint. */
void ckpt_halt(struct ckpt *ckp, cn_status status);
/* CN_OK, or the status that halted writes. */
cn_status ckpt_halted(const struct ckpt *ckp);
/* Any thread. The same, once a failed page write or a tree edit that failed after its first change halted the file. */
cn_status ckpt_halt_check(struct ckpt *ckp);
/* The first page a verification judged corrupt, 0 for none. Covers the root's record and those seen since. */
uint64_t ckpt_corruption_page(const struct ckpt *ckp);
/* A release pass (05-tree.md rule 4), then the sweep of staging owners (rule 10) and the trim of commit status rows
 * (07-mvcc.md), in the state of the background task's free run, zeroed on its first step. */
struct ckpt_release {
    struct sm_edit edit;
    uint64_t epoch;     /* the durable epoch the pass releases up to */
    uint64_t owner_end; /* the pass retires the owners below it: writers publish more meanwhile */
    struct bt_release_pos at;
    struct txn_delta_walk walk;
    uint64_t walk_gen; /* the fold_gen before the walk, plus 1; 0 while none runs */
    bool open;
    bool released;
};
/* Any thread: whether a checkpoint has ended since the last pass, so that more freed runs may be releasable. */
bool ckpt_release_due(struct ckpt *ckp);
/* Any thread, after steps that free pages: asks for a checkpoint once the pages freed since the last such request
 * outnumber half the free pages, or half of CKPT_SPACE_PAGES when fewer are free (with any, once there is one), and
 * then sets *ticket to it. */
void ckpt_space_check(struct ckpt *ckp, bool any, uint32_t *ticket);
/* Worker, holding nothing: one step of the pass, with a slab of ctx's account for the view epochs. CN_OK while the pass
 * goes on, CN_EOF at its end, CN_WAIT with wait armed. Any other status ends the pass, and the next checkpoint starts
 * another. */
[[nodiscard]] cn_status ckpt_release_step(struct ckpt *ckp, const struct run_ctx *ctx, struct ckpt_release *pass,
                                          struct sch_wait_desc *wait);
/* Host thread: runs the final checkpoint and returns the halt's status or the checkpoint's. The commit and checkpoint
 * tasks then end. ckpt_close follows whatever it returns. */
[[nodiscard]] cn_status ckpt_close_clean(struct ckpt *ckp);
/* After the last task ended; never fails. */
void ckpt_close(struct ckpt *ckp);

#endif
