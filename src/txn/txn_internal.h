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

/* Objects of one size, in slabs of MEM_ACC_FIXED and found by index. */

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

/* Direct-mapped, never holds an active id. Each entry has a sequence lock, odd while the entry is written. */
struct txn_cache_entry {
    alignas(32) _Atomic uint32_t seq;
    _Atomic uint64_t txn_id;
    _Atomic uint64_t csn;
};
static_assert(sizeof(struct txn_cache_entry) == 32);

struct txn_seq_recent {
    uint64_t graph;
    uint16_t seq;
};

enum { TXN_PUBLISH_INLINE = 4 }; /* an index build publishes one or two trees; a bulk load many */

/* What a serializable transaction read: logical keys in [low, high). */
struct txn_range {
    uint8_t low_len, high_len;
    uint8_t low[TXN_RANGE_KEY], high[TXN_RANGE_KEY];
};
enum : uint32_t { TXN_RANGES_MAX = MEM_SLAB_BYTES / sizeof(struct txn_range) - 1 };

/* One slab of the transaction's account. */
struct txn_ranges {
    os_mutex mutex; /* rank 9: the workers of a statement record at once */
    uint32_t n;
    bool all; /* txn_read_all */
    uint8_t pad[59];
    struct txn_range range[TXN_RANGES_MAX];
};
static_assert(sizeof(struct txn_ranges) == MEM_SLAB_BYTES);

/* The read-write part is an entry in the transaction table. */
struct txn_rw {
    struct txn_rebuild *rebuild;
    struct txn_ranges *ranges; /* null unless serializable */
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
    bool system;
    bool catalog_changed; /* txn_catalog_set: its publication raises the catalog version */
    bool own_account;     /* admitted by txn_begin, closed at the end */
    mem_account account;
    struct run_ctx ctx;
    struct tmp_stream redo;
    struct txn_seq_recent recent[TXN_SEQ_RECENT];
    struct txn_tree_row {
        uint16_t tag;
        uint8_t pad[6];
        uint64_t graph, index;
        struct fmt_tree_ref ref;
    } publish_rows[TXN_PUBLISH_INLINE];
    /* The rows past the inline ones: a sealed temp stream, kept saved so that it holds no slab of the fixed-size
     * account. */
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
    bool require_serializable;
    _Atomic uint64_t next_txn_id;
    _Atomic uint64_t next_owner;
    _Atomic uint64_t catalog_version;
    _Atomic uint64_t published_csn;
    _Atomic uint64_t write_csn; /* the newest csn given to a transaction that is not a system one */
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
    uint32_t index_slots;
    uint64_t reg_counter;
    uint32_t current_view;
    uint32_t free_view; /* index + 1 of the first free view slot, linked through refs */
    bool system_busy;
    struct view *switching; /* the view an installing rebuild replaces, null otherwise */
    struct txn *bulk_writer;
    uint64_t data_csn;
    mem_pool heads;
    mem_pool rws;
    struct txn_array views;
    struct txn_array index; /* struct txn *, null when empty; linear probing on txn id */
    struct txn_array cache;
    struct txn_array all_heads; /* uint64_t: the head pointers in use, for the horizon and capture */
    uint32_t n_heads;
    struct txn_rw system_rw;
    struct txn system_head;
};

void txn_stmt_state_clear(struct txn *txn);
/* Under the mutex. */
void txn_index_insert(struct txn_mgr *mgr, struct txn *txn);
void txn_index_remove(struct txn_mgr *mgr, uint64_t id);
struct txn *txn_index_find(struct txn_mgr *mgr, uint64_t id);
void txn_cache_put(struct txn_mgr *mgr, uint64_t id, uint64_t csn);
/* Drops streams, account closes when both gone. */
void txn_rw_release(struct txn_mgr *mgr, struct txn_rw *part);
/* Forgets the rows that txn_publish_set recorded and frees their temp extents. */
void txn_publish_drop(struct txn_rw *part);

#endif
