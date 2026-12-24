/* Layer 7: snapshots, views, transaction state, visibility, installs and group check, statement atomicity, redo list,
 * key guard, serializable read range and publication. Engine workers (if any). */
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
    TXN_SEQ_RECENT = 8,
    TXN_STMT_MAX = UINT32_MAX - 1,
    TXN_STATUS_KEY_BYTES = 10, /* KS_STATUS key: tag, txn id */
    TXN_RANGE_KEY = 63,        /* bytes a read range keeps of each end; a cut only widens it */
    /* txn_begin flags */
    TXN_READ_ONLY = 1u << 0,
    TXN_SERIALIZABLE = 1u << 1,
    TXN_AUTOCOMMIT = 1u << 2,
    TXN_EDIT_ONLY = 1u << 3,
    TXN_CONTINUES = 1u << 4, /* the next transaction of a statement that commits as it goes: no begin gate holds it */
    TXN_SNAPSHOT = 1u << 5,  /* snapshot isolation under require_serializable too: an algorithm job's */
    /* begin_gate bits */
    TXN_GATE_DELTA = 1u << 0,
    TXN_GATE_CKPT = 1u << 1,
};

enum txn_state : uint8_t { TXN_ACTIVE = 1, TXN_COMMITTING, TXN_COMMITTED, TXN_ABORTED };
/* What a group check refuses, besides a version that another transaction wrote and the caller cannot see
 * (CN_ERR_CONFLICT). TXN_CHECK_EMPTY also refuses a live entry that the caller sees (CN_ERR_CONSTRAINT). */
enum txn_check : uint8_t { TXN_CHECK_OTHERS, TXN_CHECK_EMPTY };

/* An OUTCOME_ONLY row becomes TXN_ABORTED. Set csn for COMMITTING and COMMITTED. */
struct txn_status {
    uint64_t csn;
    uint8_t state;
};

/* The roots that one reader sees. While the view is current, meta and delta point at the live trees and change in
 * place. A frozen view points at its own copies, whose pages never change. Read the pointers under the shared freeze
 * gate. */
struct view {
    bt_tree *meta;
    bt_tree *delta;
    uint64_t epoch;
    bool frozen;
    bool pin; /* holds a reference for a durable pin of the root */
    uint8_t pad[2];
    uint32_t refs; /* txn's, under the snapshot-table mutex */
    /* The time at which a transaction first took it, and bt_meta_freed_pages at that time; 0 while only a pin holds
     * it. */
    uint64_t since_ns;
    uint64_t freed_mark;
    bt_tree meta_copy;
    bt_tree delta_copy;
};

/* Registered by ckpt at open, so that layer 7 calls ckpt without including it. seq_take is ckpt_seq_take, commit is
 * ckpt_commit without the info, and store is the object of the store layer, opaque here. */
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
    /* Workers only, and never blocks: CN_WAIT with wait armed on the durability of the commit. The caller calls again
     * with the same txn, which nothing else touches meanwhile. */
    cn_status (*commit)(struct ckpt *, struct txn *, struct sch_wait_desc *wait);
    /* store: frees the statement state of txn_stmt_state. It is called with store at txn_stmt_end and txn_rollback when
     * the slot is set, and the slot is cleared after. */
    void (*stmt_clear)(void *store, void *state);
};

/* Host thread. env is borrowed for the life of the manager; delta is the delta reference of the root. */
struct txn_config {
    const struct txn_env *env;
    mem_runtime *runtime;
    struct tmp_space *temp; /* redo lists */
    struct fmt_tree_ref delta;
    uint64_t published_csn;
    uint64_t next_txn_id;
    uint64_t next_staging_owner;
    uint64_t batch_payload_max;
    uint64_t catalog_version;
    bool require_serializable; /* every read-write transaction but a system or a TXN_SNAPSHOT one */
};

/* A position of a group check, which the caller keeps across CN_MISS; zero before the first call. */
struct txn_group_pos {
    uint8_t last[FMT_KEY_MAX + FMT_VERSION_SUFFIX_BYTES];
    uint16_t last_len;
    bool started;
    bool decided; /* the logical key of last has had its newest visible version */
};

/* One redo record, where op is an FMT_REC_ type (PUT, DEL, ADD, SEQ). For PUT, the value is read in pieces with
 * txn_redo_iter_value. key borrows from the iterator. */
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

/* Host thread; the tables come from MEM_ACC_FIXED. Errors: CN_ERR_NO_ENTROPY and the slab errors. */
[[nodiscard]] cn_status txn_mgr_open(const struct txn_config *config, struct txn_mgr **out);
/* Called after every transaction has ended and every view reference has been dropped. */
void txn_mgr_close(struct txn_mgr *mgr);
/* The bytes of the fixed tables for this arena, for the T of 01-memory.md. */
uint64_t txn_fixed_bytes(uint64_t arena_bytes, uint32_t statements_max);
const struct txn_env *txn_mgr_env(const struct txn_mgr *mgr);

/* Host thread; parks holding nothing. busy_timeout_ms 0 is 30,000 ms, UINT32_MAX no limit; time held by a begin gate
 * does not count. CN_ERR_BUSY, CN_ERR_CANCELLED, CN_ERR_NO_GRANT is never returned: the transaction account waits; a
 * begin_gate status (CN_ERR_DISK_FULL) for read-write transactions. */
[[nodiscard]] cn_status txn_begin(struct txn_mgr *mgr, uint32_t flags, const _Atomic uint32_t *cancel,
                                  uint32_t busy_timeout_ms, struct txn **out);
/* txn_begin from a task: CN_WAIT with wait armed while the table is full or a gate holds a writer, never a park;
 * CN_ERR_CANCELLED, or a begin_gate status. account is the caller's. It is open for the slabs of a read-write
 * transaction (redo list and read ranges), and the caller closes it after the transaction ends. It is 0 for a read-only
 * one. */
[[nodiscard]] cn_status txn_begin_task(struct txn_mgr *mgr, uint32_t flags, mem_account account,
                                       const _Atomic uint32_t *cancel, struct sch_wait_desc *wait, struct txn **out);
/* store: TXN_GATE_DELTA; ckpt: TXN_GATE_CKPT. status is returned to new writers while the bit is set and status is not
 * CN_OK. */
void txn_begin_gate_set(struct txn_mgr *mgr, uint32_t bit, bool set, cn_status status);
/* The first writing statement takes the transaction id: CN_ERR_ID_SPACE past 2^63 - 1. CN_ERR_TXN_ABORTED once the
 * transaction is abort-only or past TXN_STMT_MAX statements. */
[[nodiscard]] cn_status txn_stmt_begin(struct txn *txn, bool writes, uint32_t *stmt_seq);
/* An error after the first txn_redo_append of the statement makes the transaction abort-only. Returns result. */
cn_status txn_stmt_end(struct txn *txn, cn_status result);
/* P1: closes the redo list to appends and seals spilled streams. When serializable, V = published_csn, then the ranges
 * are checked against (S, V]. CN_ERR_TXN_ABORTED when abort-only, CN_ERR_SERIALIZATION. */
[[nodiscard]] cn_status txn_commit_prepare(struct txn *txn);
/* Both commit paths, inside the queue: checks the ranges against (V, csn). */
[[nodiscard]] cn_status txn_validate_final(struct txn *txn, uint64_t csn);
/* The KS_STATUS key of id, and its row as the commit leader and recovery write it. */
void txn_status_key(uint8_t key[TXN_STATUS_KEY_BYTES], uint64_t id);
void txn_status_row(uint8_t key[TXN_STATUS_KEY_BYTES], uint8_t val[FMT_STATUS_ROW_BYTES], uint64_t id,
                    const struct fmt_status_row *row);
/* The key suffix of a delta version, ~id then ~stmt, big-endian, so the newest version of a key sorts first. */
void txn_suffix(uint8_t out[FMT_VERSION_SUFFIX_BYTES], uint64_t id, uint32_t stmt);
void txn_suffix_read(const uint8_t *suffix, uint64_t *id, uint32_t *stmt);
/* P3, after the KS_STATUS insert: from here the transaction reads as COMMITTING(csn). Cannot fail. */
void txn_committing(struct txn *txn, uint64_t csn);
/* Only once the engine halted, after a commit that ended CN_COMMIT_UNKNOWN or failed after txn_committing: frees the
 * COMMITTING transaction without publishing it. Its KS_STATUS row stays, so a reader in this open may still see it
 * committed; recovery decides the outcome from the log. */
void txn_abandon(struct txn *txn);
/* What a checkpoint commit installs in addition to the versions: n_trees KS_TREEDIR rows, read through tree during the
 * call and kept by the transaction, and the staging owner that it publishes in the catalog install's edit. The number
 * of rows is not limited: past a few, they go to a temp stream, whose errors are returned like callback errors. A
 * failed call leaves no row. */
typedef cn_status txn_tree_fn(void *ctx, uint64_t nth, uint16_t *tag, uint64_t *graph, uint64_t *index,
                              struct fmt_tree_ref *ref);
[[nodiscard]] cn_status txn_publish_set(struct txn *txn, uint64_t owner, uint64_t n_trees, txn_tree_fn *tree,
                                        void *ctx);
/* ckpt: what txn_publish_set recorded. n_trees and owner are 0 when nothing was recorded. */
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
/* Preflight may choose the edit path. The installation repeats the check and fences new starts until publication. */
cn_status txn_rebuild_fence(struct txn *txn, bool install);
void txn_rebuild_cancel(struct txn *txn);
/* P6: published_csn becomes the group's last csn and each transaction moves to the status cache. Cannot fail. The
 * transactions stay allocated until txn_end. */
void txn_publish(struct txn_mgr *mgr, struct txn *const *group, uint32_t n);
/* Never fails: the aborted state needs no I/O, and the stream drops follow. Also ends a read-only transaction. */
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
/* The txn_log_bytes of 04-format.md, with TXN_BEGIN and TXN_COMMIT included. 0 for a read-only transaction. */
uint64_t txn_log_bytes(const struct txn *txn);
/* The keyspace and the other transaction of the last CN_ERR_CONFLICT. */
void txn_conflict(const struct txn *txn, uint16_t *keyspace, uint64_t *other);
/* Called by store for a conflict that its own checks found, before it returns CN_ERR_CONFLICT. */
void txn_conflict_note(struct txn *txn, uint16_t keyspace, uint64_t other);
/* store's per-statement state, opaque here: null at the start of each statement and cleared through env->stmt_clear. */
void **txn_stmt_state(struct txn *txn);
/* Called by store whenever it writes KS_CATALOG: publishing the transaction raises the catalog version to its csn, so
 * transactions that begin afterwards read the new version. */
void txn_catalog_set(struct txn *txn);
/* ckpt at C3, under the exclusive freeze gate: the csn of the last published catalog change. */
uint64_t txn_catalog_current(struct txn_mgr *mgr);

/* Called with no page latch held. guarded: the caller holds a key guard, so a page that is not resident gives CN_MISS
 * (see txn_miss_wait). A failed read returns its error, never "aborted". */
[[nodiscard]] cn_status txn_status_get(struct txn *txn, uint64_t txn_id, bool guarded, struct txn_status *out);
/* Rules 1, 2 and 4. The dictionary rule, rule 3, is the caller's. */
bool txn_visible(const struct txn *txn, uint64_t writer, uint32_t stmt, const struct txn_status *outcome);
/* Status lookup and visibility in a single call; *csn is the writer's csn if committed, else 0. */
[[nodiscard]] cn_status txn_version_visible(struct txn *txn, uint64_t writer, uint32_t stmt, bool guarded,
                                            bool *visible, uint64_t *csn);
/* Called holding nothing, after CN_MISS from txn_status_get, txn_install or txn_group_check: reads the page that
 * missed. */
[[nodiscard]] cn_status txn_miss_wait(struct txn *txn, bt_cursor *cur);
/* Whether what the transaction reads is recorded: a serializable read-write one. */
bool txn_records(const struct txn *txn);
/* Any worker, no mutex held. Records that the transaction read every logical key from low on, below high, or with
 * through set up to high and every key that high begins. Nothing for a transaction that records nothing. */
void txn_read_range(struct txn *txn, cn_slice low, cn_slice high, bool through);
/* Records a read that no range tells: any later commit of another transaction fails this one. */
void txn_read_all(struct txn *txn);
/* A registered writer always uses the current view. */
struct view *txn_view(struct txn *txn);
uint64_t txn_merge_horizon(struct txn_mgr *mgr);

/* Install steps 2 to 4, under the guard that the caller holds and inside the caller's edit: walks the key's delta
 * group, then puts logical_key with the suffix (T_R, q_R). delta_value starts with its flag byte. BT_PUT_ADD in
 * bt_flags selects the MERGE_SUM install, which walks nothing. Returns CN_OK, CN_MISS (release the guards, call
 * txn_miss_wait, then call again), CN_ERR_CONFLICT or a read error. */
[[nodiscard]] cn_status txn_install(struct txn *txn, struct sm_edit *edit, bt_cursor *miss, cn_slice logical_key,
                                    cn_slice delta_value, uint32_t bt_flags);
/* Takes sorted versioned keys whose logical keys are all guarded. Installs the prefix that fits in the first leaf. */
[[nodiscard]] cn_status txn_install_leaf(struct txn *txn, struct sm_edit *edit, bt_cursor *miss,
                                         struct bt_update *items, uint32_t count, uint32_t *done);
/* Checks every delta version under prefix, after pos, under the prefix's guard. Returns CN_OK at the end, CN_MISS with
 * pos kept, CN_ERR_CONFLICT, CN_ERR_CONSTRAINT (TXN_CHECK_EMPTY) or a read error. */
[[nodiscard]] cn_status txn_group_check(struct txn *txn, bt_cursor *cur, cn_slice prefix, enum txn_check check,
                                        struct txn_group_pos *pos);

/* The transaction will publish by checkpoint, including any earlier writes. */
void txn_checkpoint_only(struct txn *txn);

/* Called before each install, with no latch and no guard held. Copies the key and value bytes, and reads the bytes of a
 * large value through lob_read. Any failure makes the transaction abort-only. */
[[nodiscard]] cn_status txn_redo_append(struct txn *txn, uint8_t type /* FMT_REC_PUT, DEL, ADD */, cn_slice logical_key,
                                        cn_slice value_enc, bool is_lob, int64_t delta);
[[nodiscard]] cn_status txn_redo_iter_open(struct txn *txn, struct txn_redo_iter *iter); /* commit leader only */
/* CN_EOF after the last record. A failed read moves nothing, and the leader retries an I/O error once. */
[[nodiscard]] cn_status txn_redo_iter_next(struct txn_redo_iter *iter, struct txn_redo_rec *out);
[[nodiscard]] cn_status txn_redo_iter_value(struct txn_redo_iter *iter, uint8_t *dst, uint32_t cap, uint32_t *n);
void txn_redo_iter_close(struct txn_redo_iter *iter);
/* Takes n values of (seq, graph) through ckpt_seq_take, then adds a SEQ record unless one of the last 8 takes named
 * that sequence. CN_ERR_ARGUMENT for a seq that no record names, CN_ERR_ID_SPACE, or CN_WAIT with wait armed as in
 * ckpt_seq_take. */
[[nodiscard]] cn_status txn_seq_take(struct txn *txn, uint16_t seq, uint64_t graph, uint64_t n,
                                     struct sch_wait_desc *wait, uint64_t *first);
/* Transaction ids and staging owners: never logged. */
uint64_t txn_counter_next(struct txn_mgr *mgr, uint16_t counter);

/* Key guards: exclusive, rank 1, released before any wait. */
uint32_t txn_guard_index(const struct txn_mgr *mgr, cn_slice logical_key); /* endpoint prefix or whole key */
void txn_key_guard(struct txn_mgr *mgr, cn_slice logical_key);
void txn_key_unguard(struct txn_mgr *mgr, cn_slice logical_key);
/* Excludes first-write registration for the length of one edit when no writer can conflict. */
bool txn_guard_solo(struct txn *txn, uint64_t *aborted);
void txn_unguard_solo(struct txn_mgr *mgr);
/* Takes the indexes in ascending order, a repeated index once. Traps on any other order. */
void txn_key_guard_n(struct txn_mgr *mgr, const uint32_t *indexes, uint32_t n);
void txn_key_unguard_n(struct txn_mgr *mgr, const uint32_t *indexes, uint32_t n);

/* Under the exclusive freeze gate: freezes the current view and makes a new current view at epoch. */
void txn_view_publish(struct txn_mgr *mgr, uint64_t epoch);
/* ckpt, for a durable pin of the root: a frozen view of that image, referenced until txn_view_drop. Cannot fail. */
struct view *txn_view_pin(struct txn_mgr *mgr, uint64_t epoch, const struct fmt_tree_ref *meta,
                          const struct fmt_tree_ref *delta);
void txn_view_drop(struct txn_mgr *mgr, struct view *view);
/* A read-only transaction on the view of a durable pin (ckpt_pin_view) at the pin's csn, waiting as txn_begin_task. */
[[nodiscard]] cn_status txn_begin_view_task(struct txn_mgr *mgr, struct view *view, uint64_t snapshot,
                                            const _Atomic uint32_t *cancel, struct sch_wait_desc *wait,
                                            struct txn **out);
/* The sorted epochs of the referenced views. Returns their count, at most max. */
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
/* A walk of the live delta that finds the oldest transaction it still names, zeroed before the first step. */
struct txn_delta_walk {
    uint64_t oldest;
    uint32_t len;
    uint8_t key[FMT_KEY_MAX + FMT_VERSION_SUFFIX_BYTES];
};
/* Worker, holding nothing: a bounded step of the walk. After *done no version in the delta, now or later, is of a
 * transaction below oldest. */
[[nodiscard]] cn_status txn_delta_walk_step(struct txn_mgr *mgr, struct txn_delta_walk *walk, bool *done);
/* Active or committing in this open: the outcome of a transaction that no reader can see yet. */
bool txn_id_live(struct txn_mgr *mgr, uint64_t id, uint64_t nonce);

/* For a schema build's autocommit transaction, after it wrote its graph's catalog entry and before it reads. CN_OK once
 * every other read-write transaction registered before *mark (0: take the next registration value) has ended, with the
 * snapshot and catalog version moved to the latest publication. CN_WAIT with wait armed while one is active. */
[[nodiscard]] cn_status txn_build_settle(struct txn *txn, uint64_t *mark, struct sch_wait_desc *wait);

/* The system transaction (interning) uses the reserved table entry and the MEM_ACC_RES_SYSTXN account. There is one at
 * a time and it never waits: CN_ERR_BUSY while one is open. store commits it through env->commit, then calls
 * txn_system_end. */
[[nodiscard]] cn_status txn_system_begin(struct txn_mgr *mgr, struct txn **out);
void txn_system_end(struct txn *txn);

#endif
