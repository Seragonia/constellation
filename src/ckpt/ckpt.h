/* Layer 7: one per open database. Creation, recovery, checkpoints, both commit paths, sequences, commit outcomes and
 * the one halt. api's engine embeds it. Engine workers unless stated. */
#ifndef CN_CKPT_H
#define CN_CKPT_H

#include "base.h"
#include "bt.h"
#include "constellation.h"
#include "log.h"
#include "txn.h"

#define CKPT_CORRUPTION_CLEAR 1
#define CKPT_TEST_HOLD 1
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

/* api fills it from cn_open_options; db_id comes from entropy, so the file slot can be attached with its seed first. */
struct ckpt_create_opts {
    uint8_t db_id[16];
    uint64_t log_bytes;
    uint64_t wall_ns;
};

/* The database file is attached to the pool at db_slot; temp holds redo lists. */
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
    /* store_open's: background task slots, and catalog cache entries (a power of two). */
    uint32_t claim_slots;
    uint32_t cat_entries;
    /* The accept-loss open repairs only the block a refused open reported (cn_error position). */
    uint64_t accept_log_loss_block;
};

struct ckpt;
void ckpt_test_hold(struct ckpt *ckp, bool hold);
uint64_t ckpt_corruption_mark(struct ckpt *ckp);
void ckpt_corruption_clear(struct ckpt *ckp, uint64_t mark);
[[nodiscard]] cn_status ckpt_commit_owned(struct ckpt *ckp, struct txn *txn, struct sch_wait_desc *wait,
                                          struct cn_commit_info *out, const struct sch_owner *owner);

/* Bytes of the fixed state at this arena, for 01-memory.md's T. */
uint64_t ckpt_fixed_bytes(uint64_t arena_bytes);
/* An interrupted creation has only zero bytes in the slot spans and fits the initial layout. */
[[nodiscard]] cn_status ckpt_read_id(struct sch *sch, os_file *file, uint8_t db_id[16], bool *empty);
/* A new file of the root slots and the log run holding the default graph, both slots at generation 2 and synced.
 * CN_ERR_ARGUMENT for a log size outside its limits, the I/O errors, CN_ERR_DISK_FULL,
 * CN_ERR_UNSUPPORTED_DEVICE. */
[[nodiscard]] cn_status ckpt_create(const struct ckpt_deps *deps, const struct ckpt_create_opts *opts,
                                    struct base_error *err);
/* R1 to R11: on CN_OK *out is the open database; on any error nothing is left open and nothing but pages free in the
 * recovered root, or the steps of R10, was written. */
[[nodiscard]] cn_status ckpt_recover(const struct ckpt_deps *deps, uint32_t open_flags, struct cn_recovery_info *info,
                                     struct ckpt **out, struct base_error *err);
/* The transaction manager recovery opened, for api's statements. */
struct txn_mgr *ckpt_txn_mgr(const struct ckpt *ckp);
/* The open's store; api calls store_start on it from the host thread before the first statement. */
struct store *ckpt_store(const struct ckpt *ckp);
/* Any thread: asks the checkpoint task for a checkpoint; *ticket names the first one that will serve it.
 * CN_ERR_IO_HALTED after a halt, CN_ERR_NOT_ALLOWED on a read-only open. */
[[nodiscard]] cn_status ckpt_request(struct ckpt *ckp, uint32_t reason, uint32_t *ticket);
/* Worker, holding nothing: CN_OK with *ended the status of the checkpoint that served ticket, else CN_WAIT with wait
 * armed. */
[[nodiscard]] cn_status ckpt_wait(struct ckpt *ckp, uint32_t ticket, struct sch_wait_desc *wait, cn_status *ended);
/* Worker, as P1 seals the redo stream: P1 to P7 or the checkpoint path; the caller then ends or rolls back txn. CN_WAIT
 * with wait armed, and the caller calls again with the same txn, touching it in between not at all. CN_OK (txn_end),
 * CN_COMMIT_UNKNOWN with the token in out (the engine halted; txn_abandon), or an error that left txn uncommitted
 * (txn_rollback). out may be null. */
[[nodiscard]] cn_status ckpt_commit(struct ckpt *ckp, struct txn *txn, struct sch_wait_desc *wait,
                                    struct cn_commit_info *out);
/* CN_OUTCOME_* in *outcome; CN_ERR_FOREIGN_TOKEN. */
[[nodiscard]] cn_status ckpt_commit_outcome(struct ckpt *ckp, const uint8_t token[32], uint32_t *outcome,
                                            uint64_t *csn);
/* Any thread: n values from first. CN_ERR_ID_SPACE past 2^63 - 1, moving nothing; CN_WAIT when the table is full of
 * moved entries, after requesting a checkpoint, holding nothing, with wait armed until a checkpoint ends. */
[[nodiscard]] cn_status ckpt_seq_take(struct ckpt *ckp, uint16_t seq, uint64_t graph, uint64_t n,
                                      struct sch_wait_desc *wait, uint64_t *first);
/* A bulk load, before its checkpoint commit: the sequence starts at next or above. */
[[nodiscard]] cn_status ckpt_seq_raise(struct ckpt *ckp, uint16_t seq, uint64_t graph, uint64_t next);
/* The status sweep, before it removes the KS_STATUS row of id: CN_OK raises the outcome floor past id; CN_ERR_BUSY
 * while an unclean open's floor hold stands, and the row stays. */
[[nodiscard]] cn_status ckpt_outcome_floor_raise(struct ckpt *ckp, uint64_t id);
/* The frozen view of job's durable pin and its csn, for txn_begin_view; null when the root holds no pin of job. */
struct view *ckpt_pin_view(struct ckpt *ckp, uint64_t job, uint64_t *csn);
/* CN_ERR_BUSY past 4. */
[[nodiscard]] cn_status ckpt_pin_add(struct ckpt *ckp, uint64_t job, struct txn *txn);
[[nodiscard]] cn_status ckpt_pin_drop(struct ckpt *ckp, uint64_t job, struct txn *txn);
/* Host thread: the ring CHECKPOINT events go to from now on; nullptr, the default, emits none. */
void ckpt_set_events(struct ckpt *ckp, struct base_events *events);
/* Any thread. The first status wins: halts the log, the file's slot and every later commit and checkpoint. */
void ckpt_halt(struct ckpt *ckp, cn_status status);
/* CN_OK, or the status that halted writes. */
cn_status ckpt_halted(const struct ckpt *ckp);
/* The first page a verification judged corrupt, 0 for none: the root's record and those seen since. */
uint64_t ckpt_corruption_page(const struct ckpt *ckp);
/* A release pass of freed runs (05-tree.md rule 4) in a background task's state, zeroed before its first step. */
struct ckpt_release {
    struct sm_edit edit;
    uint64_t epoch; /* the durable epoch the pass releases up to */
    struct bt_release_pos at;
    bool open;
};
/* Any thread: whether a checkpoint ended since the last pass, so more freed runs may be releasable. */
bool ckpt_release_due(struct ckpt *ckp);
/* Any thread, after steps that free pages: asks for a checkpoint once the pages freed since the last such request
 * outnumber half the free pages, or half CKPT_SPACE_PAGES when fewer are free (with any, once there is one), and then
 * sets *ticket to it. */
void ckpt_space_check(struct ckpt *ckp, bool any, uint32_t *ticket);
/* Worker, holding nothing: one step of the pass, a slab of ctx's account for the view epochs. CN_OK while the pass
 * goes on, CN_EOF at its end, CN_WAIT with wait armed; another status ends the pass, and the next checkpoint starts
 * another. */
[[nodiscard]] cn_status ckpt_release_step(struct ckpt *ckp, const struct run_ctx *ctx, struct ckpt_release *pass,
                                          struct sch_wait_desc *wait);
/* Host thread: the final checkpoint, the halt's status or the checkpoint's; then the commit and checkpoint tasks end.
 * ckpt_close follows whatever it returns. */
[[nodiscard]] cn_status ckpt_close_clean(struct ckpt *ckp);
/* After the last task ended; never fails. */
void ckpt_close(struct ckpt *ckp);

#endif
