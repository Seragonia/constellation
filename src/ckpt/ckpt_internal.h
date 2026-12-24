/* What the ckpt files share: the open database's state and the root slot transfers. */
#ifndef CN_CKPT_INTERNAL_H
#define CN_CKPT_INTERNAL_H

#include "ckpt.h"
#include "store.h"
#include "tmp.h"

/* One (seq, graph) entry of the sequence table. moved: next changed since the last checkpoint wrote it. */
struct ckpt_seq {
    _Atomic uint64_t next;
    uint64_t graph;
    uint64_t written;
    uint16_t seq;
    bool used;
    uint8_t pad[5];
};
static_assert(sizeof(struct ckpt_seq) == CKPT_SEQ_ENTRY_BYTES);

enum : uint64_t { CKPT_TIMER_NS = 60ull * 1000 * 1000 * 1000 };
enum : uint32_t {
    CKPT_GROUP_MAX = 256,
    CKPT_COMMIT_BYTES = 64,
    CKPT_COMMITS_PER_SLAB = MEM_SLAB_BYTES / CKPT_COMMIT_BYTES,
    /* Above txn_max + 1 (the system transaction) at every arena. */
    CKPT_COMMITS = 2 * CKPT_COMMITS_PER_SLAB,
};

/* One commit from P1 to its result, kept across the committer's waits. It is free while txn is null. done is set last.
 * ticket: the checkpoint that P1 or the leader's re-reservation waits for, 0 for none. */
struct ckpt_commit {
    struct txn *txn;
    _Atomic uint32_t done;
    cn_status status;
    uint64_t csn;
    uint64_t start_ns;
    uint64_t sync_ns;
    uint32_t blocks;
    uint32_t epoch_tag;
    uint32_t ticket;
    uint8_t phase;
    bool ckpt_path;
    uint8_t pad[10];
};
static_assert(sizeof(struct ckpt_commit) == CKPT_COMMIT_BYTES);

/* A durable pin that the checkpoint commit of txn adds or drops. */
struct ckpt_pin_op {
    uint64_t job;
    struct txn *txn;
    bool add;
    uint8_t pad[7];
};

struct ckpt {
    mem_slab self;
    struct ckpt_deps deps;
    struct txn_env env;
    struct txn_mgr *txn;
    struct store *store;
    struct sm *sm;
    struct bt_meta meta;
    bt_tree delta;
    _Atomic uint64_t fold_gen;
    struct log log;
    mem_slab group[2];
    uint8_t *buffers[2];
    /* The newest durable root and what each slot holds: its epoch, 0 for a damaged slot. */
    struct fmt_root root;
    struct fmt_root slot_root[2];    /* decoded by R3 */
    uint64_t slot_epoch[2];          /* under queue_mutex once the tasks run */
    _Atomic uint64_t released_epoch; /* the durable epoch the last release pass served */
    uint64_t staging_floor;          /* every staging owner below it belongs to an earlier open (R11) */
    /* The release pass's alone: no version in the delta is of a transaction below trim_end, and the fold_gen its walk
     * began at, plus 1. */
    uint64_t trim_end;
    uint64_t trim_gen;
    _Atomic uint64_t space_mark; /* bt_meta_freed_pages at the last CKPT_REASON_SPACE request */
    uint64_t batch_payload_max;
    /* The sequence table, under seq_mutex. */
    os_mutex seq_mutex;
    mem_slab seq_slab[2];
    uint64_t seq_takeovers; /* entries taken over by another key, under seq_mutex */
    /* The commit queue, leadership and checkpoint requests, under queue_mutex. queue_word changes on every enqueue,
     * every release of leadership and every checkpoint end; both tasks park on it. */
    os_mutex queue_mutex;
    mem_slab queue_slab;
    mem_slab commit_slab[2];
    struct ckpt_commit **ring;
    struct ckpt_pin_op pin_ops[2 * CKPT_PINS_MAX];
    /* The frozen view of each durable pin of root, by job. The pointers are under queue_mutex. */
    struct view *pin_view[CKPT_PINS_MAX];
    uint64_t pin_job[CKPT_PINS_MAX];
    /* Leader state. */
    uint64_t next_csn;          /* the last csn given */
    _Atomic uint64_t published; /* the last csn published, read by outcome lookups */
    _Atomic uint64_t floor_txn;
    uint64_t last_ckpt_ns;
    /* 60 s after the last checkpoint while the log holds a batch, else 0: the leader sets it, C8 clears it. */
    _Atomic uint64_t timer_due_ns;
    _Atomic(struct base_events *) events; /* CHECKPOINT events, nullptr for none */
    uint64_t run_start_ns;                /* the running checkpoint's C1 start, and its file's pages written then */
    uint64_t run_start_written;
    struct txn *committing[CKPT_GROUP_MAX];
    struct ckpt_commit *committing_recs[CKPT_GROUP_MAX];
    struct ckpt_commit *wake[CKPT_GROUP_MAX];
    struct fmt_root next_root; /* R, from C3 to C8 */
    struct sm_edit lead_edit;
    struct txn_redo_iter redo;
    struct log_batch batch;
    struct sch_owner *owner; /* of the two tasks */
    struct sch_gate gate;
    uint32_t slot_bytes;
    _Atomic cn_status halted;
    uint32_t n_seqs;
    uint32_t ring_cap;
    uint32_t ring_head;
    uint32_t ring_count;
    uint32_t requested;
    uint32_t started;
    _Atomic uint32_t queue_word;
    _Atomic uint32_t ended;
    _Atomic uint32_t c1_ended;
    _Atomic cn_status ended_status;
    uint32_t n_pin_ops;
    uint32_t ckpt_reasons;
    _Atomic bool repair_pending;
    bool seq_mutex_ready;
    bool queue_ready;
    bool leading;
    bool closing;
    uint8_t newest_slot; /* while repair_pending, the slot that holds root */
    uint8_t ckpt_phase;
    bool hold;
};

/* The slot transfer size of the file: the physical sector, at least 4,096 and at most
 * 65,536 bytes. CN_ERR_SECTOR_SIZE for a logical sector above a page. */
[[nodiscard]] cn_status ckpt_slot_bytes(os_file *file, uint32_t *out);
/* Encodes root into buf, zero-padded to slot_bytes, writes it to slot and syncs. CN_ERR_INTERNAL, before any write, for
 * a root its decoder would refuse. */
[[nodiscard]] cn_status ckpt_root_write(struct sch *sch, os_file *file, uint8_t slot, const struct fmt_root *root,
                                        uint8_t *buf, uint32_t slot_bytes);
/* R1 to R4: reads and judges both slots into the group buffers. */
struct ckpt_slots {
    struct fmt_root root;
    uint8_t chosen;
    bool valid[2];
    bool unreadable[2];
    bool same; /* both slots hold root */
};
[[nodiscard]] cn_status ckpt_slots_read(struct ckpt *ckp, bool read_write, struct ckpt_slots *out,
                                        struct base_error *err);

/* ckpt_create's open of the root it built in memory, with no slot written: R9 to R11 without tasks. */
[[nodiscard]] cn_status ckpt_open_new(const struct ckpt_deps *deps, const struct fmt_root *root, struct ckpt **out,
                                      struct base_error *err);
/* C8 and R11: one frozen view per durable pin of root, and none for a pin that root no longer holds. */
void ckpt_pin_views(struct ckpt *ckp);

/* Sequences. */
[[nodiscard]] cn_status ckpt_seq_init(struct ckpt *ckp);
void ckpt_seq_close(struct ckpt *ckp);
/* Value a take would take, moving nothing. */
[[nodiscard]] cn_status ckpt_seq_peek(struct ckpt *ckp, uint16_t seq, uint64_t graph, uint64_t *next);
/* Upserts KS_SEQ through put for every entry that moved since it was last written. */
typedef cn_status ckpt_put_fn(void *ctx, cn_slice key, cn_slice val);
[[nodiscard]] cn_status ckpt_seq_flush(struct ckpt *ckp, ckpt_put_fn *put, void *ctx);

/* Meta-tree rows. */

/* One put in an edit of its own, with frames under account. A failure after the edit's first change halts writes. */
[[nodiscard]] cn_status ckpt_edit_put(struct ckpt *ckp, struct sm_edit *edit, uint8_t cls, mem_account account,
                                      bt_tree *tree, cn_slice key, cn_slice val, uint32_t flags);
/* Installs a large value's entry and publishes its staging owner in the same edit (05-tree.md rule 10). */
[[nodiscard]] cn_status ckpt_edit_put_lob(struct ckpt *ckp, struct sm_edit *edit, mem_account account, bt_tree *tree,
                                          cn_slice key, cn_slice val, uint64_t owner);
/* An upsert that publishes owner in the same edit: the last KS_TREEDIR row of a commit's built trees. */
cn_status ckpt_retire_run(struct ckpt *ckp, mem_account account, const struct txn_old_run *run);
[[nodiscard]] cn_status ckpt_edit_put_owned(struct ckpt *ckp, struct sm_edit *edit, mem_account account, bt_tree *tree,
                                            cn_slice key, cn_slice val, uint64_t owner);
/* Writes the KS_STATUS row of txn with csn, in an edit of its own. */
[[nodiscard]] cn_status ckpt_status_put(struct ckpt *ckp, struct sm_edit *edit, mem_account account, uint64_t txn_id,
                                        const struct fmt_status_row *row);

/* The commit queue and tasks (ckpt_commit.c): opened by a read-write open, ended by ckpt_close_clean or ckpt_close. */
[[nodiscard]] cn_status ckpt_tasks_start(struct ckpt *ckp);
/* On ckpt_create's open, on its worker: creates the default graph, with name "default" and instance 1, in a system
 * transaction committed on the checkpoint path in the caller's turn. */
[[nodiscard]] cn_status ckpt_default_graph(struct ckpt *ckp);
void ckpt_tasks_stop(struct ckpt *ckp);
/* Holding leadership: runs P1 to P7 for queued entries, and C2 to C8 for a checkpoint-path entry, until the queue is
 * empty or its head waits for a checkpoint. Then releases leadership. */
void ckpt_lead(struct ckpt *ckp);
/* Under queue_mutex: takes leadership if free. */
bool ckpt_lead_try(struct ckpt *ckp);
/* Changes queue_word and wakes whatever is parked on it. */
void ckpt_queue_kick(struct ckpt *ckp);

/* Holding leadership: P3 for one transaction, with the csn taken only once its KS_STATUS row is in. */
[[nodiscard]] cn_status ckpt_entry_prepare(struct ckpt *ckp, struct txn *txn, mem_account account);
/* Holding leadership: the KS_SEQ upsert of every moved sequence, frames under MEM_ACC_RES_CKPT. */
[[nodiscard]] cn_status ckpt_seq_upsert(struct ckpt *ckp);
/* txn_env.commit. */
[[nodiscard]] cn_status ckpt_env_commit(struct ckpt *ckp, struct txn *txn, struct sch_wait_desc *wait);
/* Wakes the tasks and host threads that wait on word. */
void ckpt_word_wake(struct ckpt *ckp, _Atomic uint32_t *word);
/* Whether counter has reached ticket. */
static inline bool ckpt_reached(uint32_t counter, uint32_t ticket)
{
    return (int32_t)(counter - ticket) >= 0;
}

/* Checkpoint (ckpt_run.c). Holding leadership, with no batch in flight: runs C2 to C8. rec is the checkpoint-path
 * commit, which gets its status, or null. Returns the checkpoint's status. */
[[nodiscard]] cn_status ckpt_cycle(struct ckpt *ckp, struct ckpt_commit *rec);
/* The checkpoint task's turn. */
enum sch_turn_result ckpt_task_turn(void *state, struct sch_wait_desc *wait, cn_status *status);

#endif
