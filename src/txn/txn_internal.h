/* Shared by the txn sources: the manager, the transaction head and its read-write part. */
#ifndef CN_TXN_INTERNAL_H
#define CN_TXN_INTERNAL_H

#include "txn.h"

enum : uint32_t {
    TXN_SLABS_MAX = 64,
    TXN_REDO_HEAD_BYTES = 24,
    TXN_RW_SLABS = 2,
    TXN_RW_SLABS_SERIALIZABLE = 3,
    TXN_BUSY_DEFAULT_MS = 30000, /* busy_timeout_ms 0 */
};

enum : uint64_t { TXN_ID_MAX_NEXT = 1ull << 63 }; /* ids stop at 2^63 - 1 */

/* Objects of one size in slabs of MEM_ACC_FIXED, found by index. */

struct txn_array {
    void *slabs[TXN_SLABS_MAX];
    uint32_t n_slabs;
    uint32_t per_slab;
    uint32_t size;
    uint32_t count;
};

static inline void *txn_array_at(const struct txn_array *array, uint32_t slot)
{
    return (uint8_t *)array->slabs[slot / array->per_slab] + (size_t)(slot % array->per_slab) * array->size;
}

/* Direct-mapped, never an active id; a sequence lock per entry, odd while written. */
struct txn_cache_entry {
    _Atomic uint32_t seq;
    _Atomic uint32_t flags;
    _Atomic uint64_t txn_id;
    _Atomic uint64_t csn;
    _Atomic uint64_t nonce;
};
static_assert(sizeof(struct txn_cache_entry) == 32);

struct txn_gate {
    uint64_t graph;
    uint64_t index_id;
    uint64_t g;
    _Atomic uint32_t word; /* changes at every removal of the slot's gate, so a waiter never misses one */
    bool used;
};

struct txn_seq_recent {
    uint64_t graph;
    uint16_t seq;
};

enum { TXN_PUBLISH_INLINE = 4 }; /* an index build publishes one or two trees; a bulk load many */

/* The read-write part: an entry of the transaction table. */
struct txn_rw {
    struct txn_rebuild *rebuild;
    uint64_t id;
    uint64_t nonce;
    uint64_t reg;
    uint64_t v; /* published_csn at prepare */
    uint64_t log_bytes;
    uint64_t csn;
    uint64_t conflict_txn;
    uint64_t publish_owner;
    uint64_t publish_trees;
    uint64_t begin_ns;
    uint16_t conflict_keyspace;
    uint8_t n_recent;
    uint8_t recent_next;
    bool abort_only;
    bool stmt_wrote;
    bool redo_open;
    bool redo_dropped;
    bool ranges_open;
    bool ranges_full;
    bool system;
    bool catalog_changed; /* txn_catalog_set: its publication raises the catalog version */
    bool own_account;     /* admitted by txn_begin, closed at the end */
    mem_account account;
    struct run_ctx ctx;
    struct tmp_stream redo;
    struct tmp_stream ranges;
    struct txn_seq_recent recent[TXN_SEQ_RECENT];
    struct txn_tree_row {
        uint16_t tag;
        uint8_t pad[6];
        uint64_t graph, index;
        struct fmt_tree_ref ref;
    } publish_rows[TXN_PUBLISH_INLINE];
    /* Rows past the inline ones: a sealed temp stream, kept saved so it holds no slab of the fixed-size account. */
    uint8_t publish_saved[TMP_SAVED_BYTES];
    bool publish_spilled;
};
static_assert(sizeof(struct txn_rw) <= 1152);

/* Every transaction: a snapshot-table entry. */
struct txn {
    struct txn_mgr *mgr;
    struct txn_rw *rw;
    struct view *view; /* pinned at read-only begin or by a concurrent rebuild */
    uint64_t snapshot;
    uint64_t catalog_version;
    uint64_t miss_id; /* a status lookup that missed under a guard */
    void *stmt_state;
    uint32_t stmt;
    uint8_t state;
    uint8_t flags;
};
static_assert(sizeof(struct txn) <= 64);

struct txn_mgr {
    const struct txn_env *env;
    mem_runtime *runtime;
    struct tmp_space *temp;
    bt_tree delta;
    uint8_t sip_key[16];
    uint64_t batch_payload_max;
    _Atomic uint64_t next_txn_id;
    _Atomic uint64_t next_owner;
    _Atomic uint64_t catalog_version;
    _Atomic uint64_t published_csn;
    _Atomic uint64_t last_abort;
    _Atomic uint32_t registration;
    /* Bumped and woken at every end, publication, gate change and gate removal. */
    _Atomic uint32_t wake_word;
    _Atomic uint32_t gate_bits;
    cn_status gate_status[2];
    _Atomic uint32_t guards[TXN_GUARDS];
    os_mutex mutex; /* rank 9: everything below */
    uint32_t txn_max;
    uint32_t heads_max;
    uint32_t views_max;
    uint32_t rw_used;
    uint32_t index_slots;
    uint64_t reg_counter;
    uint32_t current_view;
    uint32_t free_view; /* index + 1 of the first free view slot, linked through refs */
    bool system_busy;
    bool switching;
    struct txn *bulk_writer;
    uint64_t data_csn;
    mem_pool heads;
    mem_pool rws;
    struct txn_array views;
    struct txn_array index; /* struct txn *, null when empty; linear probing on txn id */
    struct txn_array cache;
    struct txn_array all_heads; /* uint64_t: the head pointers in use, for the horizon and capture */
    uint32_t n_heads;
    struct txn_gate gates[TXN_GATES];
    struct txn_rw system_rw;
    struct txn system_head;
};

void txn_wake_all(struct txn_mgr *mgr);
void txn_stmt_state_clear(struct txn *txn);
/* Under the mutex. */
void txn_index_insert(struct txn_mgr *mgr, struct txn *txn);
void txn_index_remove(struct txn_mgr *mgr, uint64_t id);
struct txn *txn_index_find(struct txn_mgr *mgr, uint64_t id);
void txn_cache_put(struct txn_mgr *mgr, uint64_t id, uint64_t csn, uint64_t nonce, uint8_t flags);
/* Drops the streams; the account closes once both are gone. */
void txn_rw_release(struct txn_mgr *mgr, struct txn_rw *part);
/* Forgets the rows txn_publish_set recorded and frees their temp extents. */
void txn_publish_drop(struct txn_rw *part);
/* Ranges in (low, high]: a version another transaction committed there, or COMMITTING below high. */
cn_status txn_ranges_scan(struct txn *txn, uint64_t low, uint64_t high);

#endif
