/* Layer 7: snapshots, views, transaction status, visibility, installs and group checks, statement atomicity, the redo
 * list, key guards, index gates, serializable read ranges and publication. Engine workers unless stated. */
#ifndef CN_TXN_H
#define CN_TXN_H

#include "base.h"
#include "bt.h"
#include "tmp.h"

struct txn;
struct txn_mgr;
struct ckpt;

enum : uint32_t {
    TXN_GUARDS = 1024,
    TXN_GATES = 64,
    TXN_SEQ_RECENT = 8,
    TXN_STMT_MAX = UINT32_MAX - 1,
    TXN_STATUS_KEY_BYTES = 10, /* KS_STATUS key: tag, txn id */
    /* txn_begin flags */
    TXN_READ_ONLY = 1u << 0,
    TXN_SERIALIZABLE = 1u << 1,
    TXN_AUTOCOMMIT = 1u << 2,
    TXN_EDIT_ONLY = 1u << 3,
    /* begin_gate bits */
    TXN_GATE_DELTA = 1u << 0,
    TXN_GATE_CKPT = 1u << 1,
};

enum txn_state : uint8_t { TXN_ACTIVE = 1, TXN_COMMITTING, TXN_COMMITTED, TXN_ABORTED };
/* What a group check refuses besides a version another transaction wrote and the caller cannot see (CN_ERR_CONFLICT):
 * TXN_CHECK_EMPTY also refuses a live entry the caller sees (CN_ERR_CONSTRAINT). */
enum txn_check : uint8_t { TXN_CHECK_OTHERS, TXN_CHECK_EMPTY };

/* An OUTCOME_ONLY row reads as TXN_ABORTED with the flag kept. csn is set for COMMITTING and COMMITTED. */
struct txn_status {
    uint64_t csn;
    uint8_t state;
    uint8_t flags;
};

/* The roots one reader sees. While current, meta and delta point at the live trees and change in place; a frozen
 * view points at its own copies, whose pages never change. Read the pointers under the shared freeze gate. */
struct view {
    bt_tree *meta;
    bt_tree *delta;
    uint64_t epoch;
    bool frozen;
    bool pin; /* holds a reference for a durable pin of the root */
    uint8_t pad[2];
    uint32_t refs; /* txn's, under the snapshot-table mutex */
    /* Since a transaction first took it, and bt_meta_freed_pages then; 0 while only a pin holds it. */
    uint64_t since_ns;
    uint64_t freed_mark;
    bt_tree meta_copy;
    bt_tree delta_copy;
};

/* Registered by ckpt at open, so layer 7 calls ckpt without including it. seq_take is ckpt_seq_take; commit is
 * ckpt_commit without the info. store is the store layer's object, opaque here. */
struct txn_env {
    buf_pool *pool;
    struct sm *sm;
    struct sch *sch;
    struct sch_gate *gate;
    struct bt_meta *meta;
    _Atomic uint64_t *fold_gen;
    struct ckpt *ckpt;
    void *store;
    cn_status (*seq_take)(struct ckpt *, uint16_t seq, uint64_t graph, uint64_t n, struct sch_wait_desc *wait,
                          uint64_t *first);
    /* Workers only, never blocks: CN_WAIT with wait armed on the commit's durability, and the caller calls again
     * with the same txn, which nothing else touches meanwhile. */
    cn_status (*commit)(struct ckpt *, struct txn *, struct sch_wait_desc *wait);
    /* store: frees the statement state of txn_stmt_state; called with store at txn_stmt_end and txn_rollback when
     * the slot is set, and the slot is cleared after. */
    void (*stmt_clear)(void *store, void *state);
};

/* Host thread. env is borrowed for the manager's life; delta is the root's delta reference. */
struct txn_config {
    const struct txn_env *env;
    mem_runtime *runtime;
    struct tmp_space *temp; /* redo lists and read ranges */
    struct fmt_tree_ref delta;
    uint64_t published_csn;
    uint64_t next_txn_id;
    uint64_t next_staging_owner;
    uint64_t batch_payload_max;
    uint64_t catalog_version;
};

/* A position of a group check, kept by the caller across CN_MISS; zero before the first call. */
struct txn_group_pos {
    uint8_t last[FMT_KEY_MAX + FMT_VERSION_SUFFIX_BYTES];
    uint16_t last_len;
    bool started;
    bool decided; /* the logical key of last has had its newest visible version */
};

/* One redo record, op an FMT_REC_ type (PUT, DEL, ADD, SEQ); for PUT the value is read in pieces with
 * txn_redo_iter_value. key borrows the iterator. */
struct txn_redo_rec {
    uint8_t op;
    bool is_lob;
    uint16_t seq;
    uint64_t graph;
    int64_t delta;
    uint64_t val_len;
    cn_slice key;
};

struct txn_redo_iter {
    struct tmp_reader reader;
    struct txn_redo_rec head; /* read, key not yet: a retry reads the key again */
    bool have_head;
    bool open;
    uint64_t val_left;
    uint8_t key[FMT_KEY_MAX];
};

/* Host thread; tables from MEM_ACC_FIXED. CN_ERR_NO_ENTROPY, the slab errors. */
[[nodiscard]] cn_status txn_mgr_open(const struct txn_config *config, struct txn_mgr **out);
/* After every transaction ended and every view reference was dropped. */
void txn_mgr_close(struct txn_mgr *mgr);
/* Bytes of the fixed tables at this arena, for 01-memory.md's T. */
uint64_t txn_fixed_bytes(uint64_t arena_bytes, uint32_t statements_max);
const struct txn_env *txn_mgr_env(const struct txn_mgr *mgr);

/* Host thread; parks holding nothing. busy_timeout_ms 0 is 30,000 ms, UINT32_MAX no limit. CN_ERR_BUSY,
 * CN_ERR_CANCELLED, CN_ERR_NO_GRANT is never returned: the transaction account waits; a begin_gate status
 * (CN_ERR_DISK_FULL) for read-write transactions. */
[[nodiscard]] cn_status txn_begin(struct txn_mgr *mgr, uint32_t flags, const _Atomic uint32_t *cancel,
                                  uint32_t busy_timeout_ms, struct txn **out);
/* txn_begin from a task: CN_WAIT with wait armed while the table is full or a gate holds a writer, never a park;
 * CN_ERR_CANCELLED, or a begin_gate status. account is the caller's, open for a read-write transaction's slabs (redo
 * list and read ranges) and closed by the caller after the transaction ends; 0 for a read-only one. */
[[nodiscard]] cn_status txn_begin_task(struct txn_mgr *mgr, uint32_t flags, mem_account account,
                                       const _Atomic uint32_t *cancel, struct sch_wait_desc *wait, struct txn **out);
/* A bulk load's read-write transaction, from a background task: checks every index gate of graph and registers the
 * snapshot in one hold. CN_WAIT with w armed while a gate of graph stands, registering nothing; CN_ERR_CANCELLED,
 * CN_ERR_BUSY when the table is full. account is the caller's, with room for the transaction's 2 slabs (redo list and
 * read ranges); it stays the caller's to close after the transaction ends. */
[[nodiscard]] cn_status txn_begin_load(struct txn_mgr *mgr, uint64_t graph, mem_account account,
                                       const _Atomic uint32_t *cancel, struct sch_wait_desc *wait, struct txn **out);
/* store: TXN_GATE_DELTA; ckpt: TXN_GATE_CKPT. status is returned to new writers while the bit is set and not CN_OK. */
void txn_begin_gate_set(struct txn_mgr *mgr, uint32_t bit, bool set, cn_status status);
/* The first writing statement takes the transaction id: CN_ERR_ID_SPACE past 2^63 - 1. CN_ERR_TXN_ABORTED once
 * abort-only or past TXN_STMT_MAX statements. */
[[nodiscard]] cn_status txn_stmt_begin(struct txn *txn, bool writes, uint32_t *stmt_seq);
/* An error after the statement's first txn_redo_append makes the transaction abort-only; returns result. */
cn_status txn_stmt_end(struct txn *txn, cn_status result);
/* P1: closes the redo list to appends and seals spilled streams; serializable: V = published_csn, then the ranges against (S, V]. CN_ERR_TXN_ABORTED when
 * abort-only, CN_ERR_SERIALIZATION. */
[[nodiscard]] cn_status txn_commit_prepare(struct txn *txn);
/* Both commit paths, inside the queue: the ranges against (V, csn). */
[[nodiscard]] cn_status txn_validate_final(struct txn *txn, uint64_t csn);
/* The KS_STATUS key of id, and its row as the commit leader and recovery write it. */
void txn_status_key(uint8_t key[TXN_STATUS_KEY_BYTES], uint64_t id);
void txn_status_row(uint8_t key[TXN_STATUS_KEY_BYTES], uint8_t val[FMT_STATUS_ROW_BYTES], uint64_t id,
                    const struct fmt_status_row *row);
/* A delta version's key suffix, ~id then ~stmt, big-endian, so a key's newest version sorts first. */
void txn_suffix(uint8_t out[FMT_VERSION_SUFFIX_BYTES], uint64_t id, uint32_t stmt);
void txn_suffix_read(const uint8_t *suffix, uint64_t *id, uint32_t *stmt);
/* P3, after the KS_STATUS insert: the transaction reads as COMMITTING(csn). Cannot fail. */
void txn_committing(struct txn *txn, uint64_t csn);
/* Only once the engine halted, after a commit that ended CN_COMMIT_UNKNOWN or failed after txn_committing: frees the
 * COMMITTING transaction without publishing it. Its KS_STATUS row stays, so a reader in this open may still see it
 * committed; recovery decides the outcome from the log. */
void txn_abandon(struct txn *txn);
/* What a checkpoint commit installs besides the versions: n_trees KS_TREEDIR rows, read through tree within the call
 * and kept by the transaction, and the staging owner it publishes in the catalog install's edit. Any number of
 * rows: past a few they go to a temp stream, whose errors are returned as a callback error is; a failed call leaves
 * no row. */
typedef cn_status txn_tree_fn(void *ctx, uint64_t nth, uint16_t *tag, uint64_t *graph, uint64_t *index,
                              struct fmt_tree_ref *ref);
[[nodiscard]] cn_status txn_publish_set(struct txn *txn, uint64_t owner, uint64_t n_trees, txn_tree_fn *tree,
                                        void *ctx);
/* ckpt: what txn_publish_set recorded; n_trees 0 and owner 0 when nothing. */
void txn_publish_get(const struct txn *txn, uint64_t *owner, uint64_t *n_trees, txn_tree_fn **tree, void **ctx);

struct txn_old_run {
    fmt_pref first;
    uint64_t count;
};
struct txn_rebuild {
    mem_account account;
    uint32_t stmt, claim, n_runs, n_trees, n_lobs;
    struct fmt_lob lobs[128];
    uint64_t prop; /* nonzero for a single rebuilt NPROP column */
    bool folded;
    void (*release)(void *, uint32_t);
    struct {
        uint16_t tag;
        uint64_t graph, index;
        struct fmt_tree_ref ref;
    } trees[16];
    struct txn_old_run runs[2048];
};
struct txn_rebuild *txn_rebuild_get(const struct txn *txn);
void txn_rebuild_set(struct txn *txn, struct txn_rebuild *build);
/* Preflight may choose the edit path. Installation repeats the check and fences new starts until publication. */
cn_status txn_rebuild_fence(struct txn *txn, bool install);
void txn_rebuild_cancel(struct txn *txn);
/* P6: published_csn becomes the group's last csn and each moves to the status cache; cannot fail. The transactions
 * stay allocated until txn_end. */
void txn_publish(struct txn_mgr *mgr, struct txn *const *group, uint32_t n);
/* Never fails; the aborted state needs no I/O; stream drops follow. Also ends a read-only transaction. */
void txn_rollback(struct txn *txn);
/* After txn_publish: returns the entry, its account and its streams. */
void txn_end(struct txn *txn);

const struct txn_env *txn_env(const struct txn *txn);
uint64_t txn_id(const struct txn *txn);       /* T_R; 0 before the first writing statement */
bool txn_can_write(const struct txn *txn);    /* a read-write transaction, which has its write part */
uint32_t txn_stmt(const struct txn *txn);     /* q_R */
uint64_t txn_snapshot(const struct txn *txn); /* S */
uint64_t txn_catalog_version(const struct txn *txn);
bool txn_catalog_changed(const struct txn *txn); /* it wrote KS_CATALOG: its own catalog is no published version */
uint64_t txn_nonce(const struct txn *txn);
/* 04-format.md's txn_log_bytes: TXN_BEGIN and TXN_COMMIT included; 0 for read-only. */
uint64_t txn_log_bytes(const struct txn *txn);
/* The keyspace and the other transaction of the last CN_ERR_CONFLICT. */
void txn_conflict(const struct txn *txn, uint16_t *keyspace, uint64_t *other);
/* store, for a conflict its own checks found, before it returns CN_ERR_CONFLICT. */
void txn_conflict_note(struct txn *txn, uint16_t keyspace, uint64_t other);
/* store's per-statement state, opaque here: null at each statement start, cleared through env->stmt_clear. */
void **txn_stmt_state(struct txn *txn);
/* store, whenever it writes KS_CATALOG: the transaction's publication raises the catalog version to its csn, so
 * transactions that begin afterwards read the new version. */
void txn_catalog_set(struct txn *txn);
/* ckpt at C3, under the exclusive freeze gate: the csn of the last published catalog change. */
uint64_t txn_catalog_current(struct txn_mgr *mgr);

/* Holding no page latch. guarded: under a key guard, a page that is not resident gives CN_MISS (txn_miss_wait). A
 * failed read returns its error, never "aborted". */
[[nodiscard]] cn_status txn_status_get(struct txn *txn, uint64_t txn_id, bool guarded, struct txn_status *out);
/* Rules 1, 2 and 4; the dictionary rule 3 is the caller's. */
bool txn_visible(const struct txn *txn, uint64_t writer, uint32_t stmt, const struct txn_status *outcome);
/* Status lookup and visibility in one call; *csn is the writer's csn when committed, else 0. */
[[nodiscard]] cn_status txn_version_visible(struct txn *txn, uint64_t writer, uint32_t stmt, bool guarded,
                                            bool *visible, uint64_t *csn);
/* Holding nothing, after CN_MISS from txn_status_get, txn_install or txn_group_check: reads the page that missed. */
[[nodiscard]] cn_status txn_miss_wait(struct txn *txn, bt_cursor *cur);
[[nodiscard]] cn_status txn_read_range(struct txn *txn, uint16_t keyspace, cn_slice lo_key, cn_slice hi_key);
/* A registered writer always uses the current view. */
struct view *txn_view(struct txn *txn);
uint64_t txn_merge_horizon(struct txn_mgr *mgr);

/* Install steps 2 to 4 under the guard the caller holds, inside the caller's edit: walks the key's delta group, then
 * puts logical_key with the suffix (T_R, q_R). delta_value starts with its flag byte. bt_flags BT_PUT_ADD is the
 * MERGE_SUM install, which walks nothing. CN_OK, CN_MISS (release the guards, txn_miss_wait, call again),
 * CN_ERR_CONFLICT, or a read error. */
[[nodiscard]] cn_status txn_install(struct txn *txn, struct sm_edit *edit, bt_cursor *miss, cn_slice logical_key,
                                    cn_slice delta_value, uint32_t bt_flags);
/* Sorted versioned keys, all logical keys guarded. Installs the prefix fitting the first leaf. */
[[nodiscard]] cn_status txn_install_leaf(struct txn *txn, struct sm_edit *edit, bt_cursor *miss, struct bt_update *items,
                                        uint32_t count, uint32_t *done);
/* Every delta version under prefix, after pos, under the prefix's guard. CN_OK at the end, CN_MISS with pos kept,
 * CN_ERR_CONFLICT, CN_ERR_CONSTRAINT (TXN_CHECK_EMPTY), or a read error. */
[[nodiscard]] cn_status txn_group_check(struct txn *txn, bt_cursor *cur, cn_slice prefix, enum txn_check check,
                                        struct txn_group_pos *pos);

/* The transaction will publish by checkpoint, including any earlier writes. */
void txn_checkpoint_only(struct txn *txn);

/* Before each install, holding no latch and no guard. Key and value bytes are copied; a large value's bytes are
 * copied through lob_read. Any failure makes the transaction abort-only. */
[[nodiscard]] cn_status txn_redo_append(struct txn *txn, uint8_t type /* FMT_REC_PUT, DEL, ADD */, cn_slice logical_key,
                                        cn_slice value_enc, bool is_lob, int64_t delta);
[[nodiscard]] cn_status txn_redo_iter_open(struct txn *txn, struct txn_redo_iter *iter); /* commit leader only */
/* CN_EOF after the last record; a failed read moves nothing, and the leader retries an I/O error once. */
[[nodiscard]] cn_status txn_redo_iter_next(struct txn_redo_iter *iter, struct txn_redo_rec *out);
[[nodiscard]] cn_status txn_redo_iter_value(struct txn_redo_iter *iter, uint8_t *dst, uint32_t cap, uint32_t *n);
void txn_redo_iter_close(struct txn_redo_iter *iter);
/* n values of (seq, graph) through ckpt_seq_take, then a SEQ record unless one of the last 8 takes named it.
 * CN_ERR_ARGUMENT for a seq no record names, CN_ERR_ID_SPACE, CN_WAIT with wait armed as ckpt_seq_take. */
[[nodiscard]] cn_status txn_seq_take(struct txn *txn, uint16_t seq, uint64_t graph, uint64_t n,
                                     struct sch_wait_desc *wait, uint64_t *first);
/* Transaction ids and staging owners: never logged. */
uint64_t txn_counter_next(struct txn_mgr *mgr, uint16_t counter);
/* ckpt at open: the counter starts at next or above. */
void txn_counter_raise(struct txn_mgr *mgr, uint16_t counter, uint64_t next);

/* Key guards: exclusive, rank 1, released before any wait. */
uint32_t txn_guard_index(const struct txn_mgr *mgr, cn_slice logical_key); /* endpoint prefix or whole key */
void txn_key_guard(struct txn_mgr *mgr, cn_slice logical_key);
void txn_key_unguard(struct txn_mgr *mgr, cn_slice logical_key);
/* Exclude first-write registration through one edit when no writer can conflict. */
bool txn_guard_solo(struct txn *txn, uint64_t *aborted);
void txn_unguard_solo(struct txn_mgr *mgr);
/* Ascending, a repeated index once; traps on another order. */
void txn_key_guard_n(struct txn_mgr *mgr, const uint32_t *indexes, uint32_t n);
void txn_key_unguard_n(struct txn_mgr *mgr, const uint32_t *indexes, uint32_t n);

/* Under the exclusive freeze gate: freezes the current view, makes a new current one at epoch. */
void txn_view_publish(struct txn_mgr *mgr, uint64_t epoch);
/* ckpt, for a durable pin of the root: a frozen view of that image, referenced until txn_view_drop. Cannot fail. */
struct view *txn_view_pin(struct txn_mgr *mgr, uint64_t epoch, const struct fmt_tree_ref *meta,
                          const struct fmt_tree_ref *delta);
void txn_view_drop(struct txn_mgr *mgr, struct view *view);
/* Host thread: a read-only transaction on a durable pin's view (ckpt_pin_view) at the pin's csn; waits as txn_begin. */
[[nodiscard]] cn_status txn_begin_view(struct txn_mgr *mgr, struct view *view, uint64_t snapshot,
                                       const _Atomic uint32_t *cancel, uint32_t busy_timeout_ms, struct txn **out);
/* txn_begin_view from a task, waiting as txn_begin_task. */
[[nodiscard]] cn_status txn_begin_view_task(struct txn_mgr *mgr, struct view *view, uint64_t snapshot,
                                            const _Atomic uint32_t *cancel, struct sch_wait_desc *wait,
                                            struct txn **out);
/* Sorted epochs of referenced views; the count, at most max. */
uint32_t txn_view_epochs(struct txn_mgr *mgr, uint64_t *out, uint32_t max);
/* For cn_memory_stats; any thread. Ages are 0 when nothing is held. */
struct txn_ages {
    uint64_t view_ns;          /* the oldest view a transaction holds, since it was first taken */
    uint64_t view_freed_pages; /* pages freed since then, which that view keeps allocated */
    uint64_t rw_ns;            /* the oldest read-write transaction, since its begin */
    uint32_t pins;             /* views held for durable pins */
};
void txn_ages(struct txn_mgr *mgr, struct txn_ages *out);
/* C3, under the exclusive freeze gate. */
void txn_ckpt_capture(struct txn_mgr *mgr, uint64_t *txn_id_bound, uint64_t *oldest_active_txn);
struct fmt_tree_ref txn_delta_ref(struct txn_mgr *mgr);
/* The live delta's pages now; any thread. */
uint64_t txn_delta_pages(struct txn_mgr *mgr);
/* Active or committing in this open: the outcome of a transaction no reader can see yet. */
bool txn_id_live(struct txn_mgr *mgr, uint64_t id, uint64_t nonce);

/* Index gates: a builder adds one per object, a covered writer checks before its first covered write. CN_ERR_BUSY when
 * a gate of index_id stands; CN_WAIT with w armed while all 64 are in use. */
[[nodiscard]] cn_status txn_index_gate_add(struct txn_mgr *mgr, uint64_t graph, uint64_t index_id,
                                           struct sch_wait_desc *wait, uint64_t *gate_reg);
void txn_index_gate_remove(struct txn_mgr *mgr, uint64_t index_id);
/* CN_OK when every read-write transaction with reg < g has ended, else CN_WAIT with w armed. */
[[nodiscard]] cn_status txn_index_gate_drained(struct txn_mgr *mgr, uint64_t gate_reg, struct sch_wait_desc *wait);
/* CN_OK, or CN_WAIT with w armed while the gate stands. */
[[nodiscard]] cn_status txn_index_gate_check(struct txn *txn, uint64_t index_id, struct sch_wait_desc *wait);
/* A schema build's autocommit transaction, after it wrote its graph's catalog entry and before it reads: CN_OK once
 * every other read-write transaction registered before *mark (0: take the next registration value) has ended, with
 * the snapshot and catalog version moved to the latest publication; CN_WAIT with wait armed while one is active. */
[[nodiscard]] cn_status txn_build_settle(struct txn *txn, uint64_t *mark, struct sch_wait_desc *wait);

/* The system transaction (interning): the reserved table entry and the MEM_ACC_RES_SYSTXN account; one at a time,
 * never waits. CN_ERR_BUSY while one is open. store commits it through env->commit, then calls txn_system_end. */
[[nodiscard]] cn_status txn_system_begin(struct txn_mgr *mgr, struct txn **out);
void txn_system_end(struct txn *txn);

#endif
