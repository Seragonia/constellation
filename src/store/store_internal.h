/* store's internal pieces: key building, the merged stream, maintenance claims and the catalog cache. */
#ifndef CN_STORE_INTERNAL_H
#define CN_STORE_INTERNAL_H

#include "store.h"
#include "tmp.h"
#include "txn.h"

enum : uint32_t {
    STORE_DKEY_MAX = FMT_KEY_MAX + FMT_VERSION_SUFFIX_BYTES,
    /* A delta value: the flag byte and an inline value. */
    STORE_DVAL_MAX = FMT_INLINE_VALUE_MAX + 1,
    STORE_PREFIX_MAX = 18,
    /* The catalog cache keeps descriptors whose body is at most this; a longer one is read from the tree. */
    STORE_CAT_BODY = 232,
    STORE_CAT_SEGMENT = MEM_CHUNK_ALLOC_MAX / 264,
};

/* A logical key, or a delta key once its suffix is appended. Writers assert the bound: every key store builds has a
 * fixed shape below it. */
struct store_key {
    uint16_t len;
    uint8_t b[STORE_DKEY_MAX];
};
cn_status store_base_lookup(struct txn *txn, const bt_tree *meta, bt_cursor *cur, uint16_t tag, uint64_t graph,
                            uint64_t index, bt_tree *out, bool *found);

void store_key_tag(struct store_key *key, uint16_t tag);
void store_key_u8(struct store_key *key, uint8_t val);
void store_key_u16(struct store_key *key, uint16_t val);
void store_key_u64(struct store_key *key, uint64_t val);
void store_key_bytes(struct store_key *key, cn_slice bytes);
/* tag, then each id as u64 BE. */
void store_key_ids(struct store_key *key, uint16_t tag, const uint64_t *ids, uint32_t n);
/* The version suffix (~writer, ~stmt): newest first. */
void store_key_suffix(struct store_key *key, uint64_t writer, uint32_t stmt);
/* Set kinds hold lists of ids from the set sequence; every other name kind is a string from the catalog sequence. */
static inline bool store_name_is_set(uint8_t kind)
{
    return kind == FMT_NAME_LABEL_SET || kind == FMT_NAME_PROP_SET;
}

static inline cn_slice store_key_slice(const struct store_key *key)
{
    return (cn_slice){key->b, key->len};
}
/* false when the key is too short to hold a tag and a suffix. */
[[nodiscard]] bool store_suffix_split(cn_slice delta_key, cn_slice *logical, uint64_t *writer, uint32_t *stmt);
/* Bytes of the tag, graph and index components a base tree's keys leave out: 2, 10 or 18. */
uint32_t store_base_prefix(uint16_t tag);
/* Logical bytes of packed key column col: the statistic ids are u8 in the logical key, u64 in the block. */
uint32_t store_col_bytes(uint16_t tag, uint32_t col);
/* A logical key past its base prefix as the base tree's key, into out (FMT_KEY_MAX bytes); the length. */
uint32_t store_base_key(uint16_t tag, bool packed, cn_slice rest, uint8_t *out);
/* The base tree's KS_TREEDIR key: 0x8002, tag, graph, index. */
void store_key_treedir(struct store_key *key, uint16_t tag, uint64_t graph, uint64_t index);
/* -1, 0, 1 by memcmp, a shorter key first on a tie. */
int store_key_cmp(cn_slice lhs, cn_slice rhs);

/* Visibility of a delta version: *csn is the writer's commit number, 0 for the reader's own uncommitted version. */
typedef cn_status store_vis_fn(void *ctx, uint64_t writer, uint32_t stmt, bool *visible, uint64_t *csn);

/* The base tree as KS_TREEDIR names it now, null when it has none; a drain splice may have replaced the root. */
typedef cn_status store_rebase_fn(void *ctx, const bt_tree **base);

struct store_block {
    struct fmt_numbers numbers;
    struct fmt_block decoded;
    uint8_t bytes[FMT_PAGE_SIZE];
};

/* The merged stream of 05-tree.md over one delta and one base tree, one logical key at a time. */
uint64_t store_iter_base_leaf(const struct store_iter *iter);
void store_iter_retire(struct store_iter *iter, struct txn_rebuild *replacement);

struct store_merge {
    struct txn_rebuild *retire;
    bt_cursor delta;
    bt_cursor base;
    buf_pool *pool;
    struct sm *sm;
    const bt_tree *delta_tree;
    const bt_tree *base_tree;    /* null or rootless: no base */
    struct fmt_block *block;     /* packed base: the block being read, caller memory */
    struct store_block *block_mem; /* the caller's block, for a base that appears after a drain */
    struct bt_copies copies;
    store_rebase_fn *rebase;     /* on the current view: finds the base after each read of fold_gen */
    void *rebase_ctx;
    const struct bt_pred *pred;
    store_vis_fn *vis;
    void *vis_ctx;
    const _Atomic uint64_t *fold_gen; /* null on a frozen view */
    uint64_t gen;
    uint32_t prefix_len;
    uint32_t b_row;
    uint16_t tag;
    bool sum;
    bool d_has, d_eof, b_has, b_eof, b_block;
    bool b_started; /* the base cursor was started on base_tree since the last read of fold_gen */
    bool emitted; /* last holds the last key emitted; else the range start */
    bool out_lob;
    bool b_lob;
    uint64_t out_leaf; /* the base leaf of the row emitted last, 0 for a delta row */
    uint16_t d_len, b_len, last_len, hi_len, b_val_len, out_len;
    uint8_t d_key[FMT_KEY_MAX];
    uint8_t b_key[FMT_KEY_MAX];
    uint8_t last[FMT_KEY_MAX];
    uint8_t hi[FMT_KEY_MAX];
    uint8_t b_val[STORE_DVAL_MAX];
    uint8_t out_val[STORE_DVAL_MAX];
};

/* low must start with the base prefix (tag, graph, index); high empty means the end of that prefix. block is needed for
 * a packed base. With rebase set, base is ignored: rebase finds it after each read of fold_gen. */
[[nodiscard]] cn_status store_merge_open(struct store_merge *merge, buf_pool *pool, struct sm *space,
                                         const bt_tree *delta, const bt_tree *base, struct store_block *block,
                                         cn_slice low, cn_slice high, bool sum, const struct bt_pred *pred,
                                         store_vis_fn *vis, void *vis_ctx, const _Atomic uint64_t *fold_gen,
                                         store_rebase_fn *rebase, void *rebase_ctx);
/* Starts again on [low, high) of the same base prefix, to what a close and store_merge_open would give; the base cursor
 * moves from its place (bt_seek_from) while no fold happened. */
[[nodiscard]] cn_status store_merge_range(struct store_merge *merge, cn_slice low, cn_slice high);
/* The next visible key, its value without the delta flag; borrowed until the next call. CN_EOF at the end. */
[[nodiscard]] cn_status store_merge_next(struct store_merge *merge, cn_slice *key, cn_slice *value, bool *is_lob);
void store_merge_close(struct store_merge *merge);
/* The rows from the base row under the cursor to its block's end, when they are the next rows as they stand: in range,
 * no delta key at or before the last of them, no fold since the last read. Leaves the cursor on their last row
 * for store_merge_block_skip, or n is 0 and the cursor does not move. */
[[nodiscard]] cn_status store_merge_block_rest(struct store_merge *merge, uint32_t *first, uint32_t *n);
[[nodiscard]] cn_status store_merge_block_skip(struct store_merge *merge);

cn_status store_change_set(struct txn *txn, struct store_wstate *wst, struct sch_wait_desc *wait, uint64_t props,
                           uint64_t prop, bool add, uint64_t *out);
cn_status store_build_value(struct txn *txn, struct store_tree_build *builder, struct sch_wait_desc *wait,
                            cn_slice key, const val_ref *value);
cn_status store_build_begin(struct txn *txn, const struct run_ctx *ctx, uint16_t keyspace, uint64_t graph,
                            uint64_t sub_id, uint64_t owner, uint64_t number, struct store_tree_build *builder);

/* Maintenance claims: at most one drain, trim or purge step per base tree at once, in a fixed table. */
struct store_claim {
    _Atomic uint32_t state;
    _Atomic uint16_t tag;
    _Atomic uint64_t graph;
    _Atomic uint64_t index;
};
/* false when another step holds the tree, or may be taking it at this instant; try again later. */
[[nodiscard]] bool store_claim_take(struct store_claim *table, uint32_t n, uint16_t tag, uint64_t graph, uint64_t index,
                                    uint32_t *slot);
void store_claim_drop(struct store_claim *table, uint32_t slot);

/* The catalog cache: direct-mapped, a 64-bit sequence lock per entry. */
struct store_cat_slot {
    _Atomic uint64_t seq;
    _Atomic uint64_t words[(offsetof(struct cat_entry, body) + STORE_CAT_BODY) / 8];
};
struct store_cat {
    struct store_cat_slot **segments;
    uint32_t n; /* a power of two */
};
bool store_cat_lookup(const struct store_cat *cache, uint8_t kind, uint64_t id, uint64_t version,
                      struct cat_entry *out);
/* Best effort: skipped while another writer holds the slot. */
void store_cat_fill(const struct store_cat *cache, const struct cat_entry *entry);

/* The first visible row of [low, high) (high empty: the base prefix's end), in the worker's decode scratch slab; key
 * may be null. */
[[nodiscard]] cn_status store_first_row(struct txn *txn, uint16_t tag, uint64_t graph, uint64_t index, cn_slice low,
                                        cn_slice high, struct store_key *key, uint8_t *val, uint32_t *len, bool *lob,
                                        bool *found);
/* The visible value of one logical key, in the worker's decode scratch slab: val holds STORE_DVAL_MAX bytes. */
[[nodiscard]] cn_status store_point_read(struct txn *txn, uint16_t tag, uint64_t graph, uint64_t index, cn_slice key,
                                         uint8_t *val, uint32_t *len, bool *lob, bool *found);

enum : uint32_t {
    STORE_INDEX_KINDS = 8,
    /* The end of the decode scratch slab a write keeps its sets in; point reads stay below it. */
    STORE_WORK_BYTES = 16384,
};

/* A label or property set read in place, inline or from its large value in pieces: n ascending ids, each item 9 bytes
 * (the integer tag, then the id u64 LE) from base on. Set 0 is empty. */
struct store_set {
    uint64_t n, base;
    bool lob;
    uint8_t pad[7];
    lob_loc loc;
    uint8_t items[FMT_INLINE_VALUE_MAX];
};
[[nodiscard]] cn_status store_set_open(struct txn *txn, uint8_t kind, uint64_t set_id, struct store_set *set);
[[nodiscard]] cn_status store_set_at(const struct txn *txn, const struct store_set *set, uint64_t pos, uint64_t *id);
/* The position of the first id not below id, and whether it is id. */
[[nodiscard]] cn_status store_set_find(const struct txn *txn, const struct store_set *set, uint64_t id, uint64_t *pos,
                                       bool *has);
/* The property keys a CAT_INDEX, CAT_FT_INDEX, CAT_VEC_INDEX or CAT_CONSTRAINT descriptor names. */
[[nodiscard]] cn_status store_cat_props(const struct cat_entry *entry, uint64_t props[CAT_PROPS_MAX], uint8_t *n);
/* A KS_NPROP row's summary: kind 3 from the first 8 bytes of its value's Cypher key, or kind 0, which bounds nothing,
 * for a type Cypher does not order (bytes, a UUID, a vector, an RDF term). */
[[nodiscard]] cn_status store_row_summary(const struct txn_env *env, const struct fmt_value_ref *ref,
                                          struct fmt_summary *out);
extern cn_status store_drain_test_fail; /* for tests: the next drain step fails with this in place of its work */
extern _Thread_local uint32_t store_test_install_waits; /* nonzero counts forced waits between redo and install */

/* The table of a registered index kind. */
const struct store_index_ops *store_index_ops(uint8_t index_kind);
/* A KS_CATALOG value of (kind, id) as a cat_entry of catalog version version. */
[[nodiscard]] cn_status store_cat_value(uint8_t kind, uint64_t id, uint64_t version, const uint8_t *val, uint32_t len,
                                        struct cat_entry *out);
/* A dictionary entry: kinds 1 to 4 a name's UTF-8 bytes, 5 and 6 a set as the list body of its count ascending ids, 9
 * bytes each (the integer tag, then the id u64 LE). The body is read in pieces, so an entry has no size limit. */
struct store_name {
    uint8_t kind;
    uint8_t pad[7];
    uint64_t count;
    struct base_src body;
};
enum : uint32_t { STORE_NAME_HEAD = 1 + 2 * 10 };
/* Reads [off, off + n) of src whole. */
[[nodiscard]] cn_status store_src_read(const struct base_src *src, uint64_t off, uint8_t *dst, uint32_t n);
/* The head of name's KS_NAMEID value: its tag, then its length, or its count and length; the head's length. */
uint32_t store_name_head(const struct store_name *name, uint8_t head[STORE_NAME_HEAD]);
/* A dictionary key's value component as it streams by: its first FMT_KEY_CUT_PREFIX bytes, its length and its hash. */
struct store_scan {
    uint8_t head[FMT_KEY_CUT_PREFIX];
    uint64_t len;
    struct fmt_hash_state hash;
    const uint8_t *hash_key;
};
void store_scan_emit(struct store_scan *scan, const uint8_t *bytes, uint32_t n);
/* Value idx of a tuple, or *present false when the owner lacks it; out may borrow ctx until the next call. */
typedef cn_status store_tuple_fn(void *ctx, uint32_t idx, val_ref *out, bool *present);
/* tag, graph, index, then the tuple's value component as 04-format.md keeps it in KS_KEY and KS_FKEY: one value's
 * Cypher key or the list form, cut past 400 bytes (*cut). *present false, key unset, when a value is missing. */
[[nodiscard]] cn_status store_key_tuple(const struct txn *txn, uint16_t tag, uint64_t graph, uint64_t index, uint32_t n,
                                        store_tuple_fn *value_of, void *ctx, struct store_key *key, bool *present,
                                        bool *cut);
/* A value's tag, a large value's that of its content. */
static inline uint8_t store_value_tag(const val_ref *value)
{
    return value->tag == FMT_TAG_LOB_REF ? ((const lob_loc *)(const void *)value->u.raw)->lob.inner_tag : value->tag;
}
/* A term dictionary: KS_TERM2ID of graph, or KS_FT_TERM of graph's full-text index. */
struct store_dict {
    uint64_t graph, index;
    uint16_t keyspace;
};
/* A value's encoding read by position: an inline value encoded into buf, or a large value's head, then its content.
 * src reads through the struct, which must stay in place while src is used. */
struct store_enc {
    struct base_src src;
    const struct txn_env *env;
    lob_loc loc;
    uint32_t head_len;
    uint8_t head[1 + 10];
    uint8_t buf[FMT_INLINE_VALUE_MAX];
};
[[nodiscard]] cn_status store_enc_open(const struct txn_env *env, const val_ref *value, struct store_enc *enc);
/* A stored value's bytes from skip on: inline, or a large value's content, its tag first when tagged. */
struct store_vsrc {
    struct base_src src;
    const struct txn_env *env;
    const uint8_t *val;
    lob_loc loc;
    uint64_t skip;
    bool lob, tagged;
    uint8_t pad[6];
};
/* CN_ERR_CORRUPT_PAGE for a large value whose reference breaks its layout. */
[[nodiscard]] cn_status store_vsrc_open(const struct txn_env *env, const uint8_t *val, uint32_t len, bool lob,
                                        bool tagged, uint64_t skip, struct store_vsrc *out);
/* Whether two sources hold the same bytes, compared in pieces. */
[[nodiscard]] cn_status store_src_same(const struct base_src *lhs, const struct base_src *rhs, bool *same);
/* A term as its dictionary sees it: its key component as it streamed by, the component's hash and its encoding. */
struct store_term {
    struct store_scan scan;
    uint8_t hash[FMT_KEY_HASH_BYTES];
    struct store_enc enc;
};
/* The key and id of term in dict, as store_name_key does for names; an inline term of KS_TERM2ID is found with its
 * inline id. A term of any length, a large one (LOB_REF) read in pieces. probe, when given, keeps the term's
 * component, hash and encoding for the request; it is left unset for an inline id. */
[[nodiscard]] cn_status store_term_key(struct txn *txn, const struct store_dict *dict, const val_ref *term,
                                       bool build_only, struct store_key *key, uint32_t *disamb, bool *found,
                                       uint64_t *id, struct store_term *probe);
/* The same from a term's component, hash and encoding (its first byte the term's tag), as a request keeps them. */
[[nodiscard]] cn_status store_term_lookup(struct txn *txn, const struct store_dict *dict, const struct store_scan *scan,
                                          const uint8_t hash[FMT_KEY_HASH_BYTES], const struct base_src *enc,
                                          bool build_only, struct store_key *key, uint32_t *disamb, bool *found,
                                          uint64_t *id);
struct store_dict_lob;
/* The dictionary rows of term id at key in the system transaction sys: KS_TERM2ID and KS_ID2TERM, or the KS_FT_TERM
 * entry with the full term when its key was cut. A value past FMT_INLINE_VALUE_MAX is a large value written with
 * ctx's account and kept in lob: KS_ID2TERM's is the term, KS_FT_TERM's a bytes value holding the inline form. Resumes
 * like a change. */
[[nodiscard]] cn_status store_term_put(struct txn *sys, struct store_wstate *wst, struct sch_wait_desc *wait,
                                       const struct run_ctx *ctx, struct store_dict_lob *lob,
                                       const struct store_dict *dict, const struct store_key *key, uint64_t id,
                                       const struct base_src *encoding);
/* Whether the entry id holds the value ctx stands for; tail reads the rest of its dictionary value after the id. */
typedef cn_status store_dict_same(struct txn *txn, const void *ctx, uint64_t id, const struct base_src *tail,
                                  bool *same);
/* key holds the dictionary key up to its value component; this appends the component (cut with a disambiguator past
 * FMT_KEY_CUT_PREFIX bytes) and finds the entry whose value, a u64 LE id first, same_fn accepts. Not found, key and
 * *disamb are those a new entry takes. build_only rebuilds the key of disambiguator *disamb without a read. */
[[nodiscard]] cn_status store_dict_found(struct txn *txn, uint16_t tag, uint64_t graph, uint64_t index,
                                         const struct store_scan *scan, const uint8_t hash[FMT_KEY_HASH_BYTES],
                                         bool build_only, struct store_key *key, uint32_t *disamb, bool *found,
                                         uint64_t *id, store_dict_same *same_fn, const void *ctx);
/* The first bytes of the string name id of kind, at most cap, and its whole length; a large name too.
 * CN_ERR_CORRUPT_PAGE when the id has no committed entry. */
[[nodiscard]] cn_status store_name_prefix(struct txn *txn, uint8_t kind, uint64_t id, uint8_t *dst, uint32_t cap,
                                          uint32_t *n, uint64_t *len);
/* Bytes [off, off + n) of name's KS_NAMEID value encoding, head then body. */
[[nodiscard]] cn_status store_name_bytes(const struct store_name *name, const uint8_t *head, uint32_t head_len,
                                         uint64_t off, uint8_t *dst, uint32_t n);
/* The KS_NAMES key of name and its id when interned; for a cut key not found, disamb is the next free disambiguator and
 * key carries it. build_only builds the key with the disambiguator *disamb and reads nothing. CN_ERR_ARGUMENT for a
 * name that is not UTF-8 and a set out of order. */
[[nodiscard]] cn_status store_name_key(struct txn *txn, const struct store_name *name, bool build_only,
                                       struct store_key *key, uint32_t *disamb, bool *found, uint64_t *id);
/* A KS_NAMEID value past FMT_INLINE_VALUE_MAX, written before its entry: the writer, its reference and staging owner,
 * and the bytes given so far. Zeroed before each entry. */
struct store_dict_lob {
    struct lob_writer writer;
    lob_loc loc;
    uint64_t owner;
    uint64_t pos;
    bool ended;
    uint8_t pad[7];
};
/* The KS_NAMES and KS_NAMEID rows of name, whose id is taken, in the system transaction sys; a value past
 * FMT_INLINE_VALUE_MAX is a large value written with ctx's account and kept in lob (CN_ERR_ARGUMENT when lob is null).
 * Resumes like a change. */
[[nodiscard]] cn_status store_dict_put(struct txn *sys, struct store_wstate *wst, struct sch_wait_desc *wait,
                                       const struct run_ctx *ctx, struct store_dict_lob *lob,
                                       const struct store_name *name, const struct store_key *names, uint64_t id);
/* The id of a name or set whose body is read in pieces, interned like store_intern_n. */
[[nodiscard]] cn_status store_intern_name(struct txn *txn, struct store_wstate *wst, struct sch_wait_desc *wait,
                                          const struct store_name *name, uint64_t *id);
/* A node's record, a relationship's property set, at the transaction's view. */
[[nodiscard]] cn_status store_node_row(struct txn *txn, uint64_t graph, uint64_t node, bool *found,
                                       struct fmt_node_row *row);
[[nodiscard]] cn_status store_rel_props(struct txn *txn, const struct store_owner *owner, bool *found,
                                        uint64_t *prop_set);

struct store_incidents {
    uint64_t rel[STORE_INCIDENT_ROWS][4];
    uint32_t n, phase;
    bool exhausted;
    struct store_wstate change;
};
cn_status store_incidents(struct txn *txn, uint64_t graph, uint64_t node, uint64_t *after, struct store_incidents *out);

/* A statement's index-maintenance state, in txn_stmt_state: one slab of the statement's account, one entry per
 * registered index, freed by store_stmt_clear. */
struct store_stmt_index {
    const struct cat_index *index;
    uint64_t id;
    uint8_t kind;
    uint8_t pad[7];
    struct store_index_stmt state;
    struct store_wstate ws;       /* flush_step's own */
    struct store_wstate change;   /* on_change's own */
    struct store_index_prep prep; /* of the change in progress */
};
/* A statement makes one change at a time, so the old value of the change in progress has one place. */
struct store_stmt {
    mem_runtime *runtime;
    mem_slab slab;
    mem_account account;
    const struct run_ctx *ctx;
    uint32_t ticket; /* its interning ticket, index + 1; 0 when none */
    uint32_t old_len;
    struct store_wstate pending_set;
    uint64_t pending_props;
    bool pending_add, set_wait, edge_filter;
    bool old_lob; /* old holds a large value's locator */
    union {
        uint8_t old[FMT_INLINE_VALUE_MAX];
        struct store_incidents incidents;
    };
    struct store_dict_lob lob; /* the database copy of a large property value being set */
    struct tmp_stream
        deferred; /* what store_stmt_check reads at the statement's end: foreign-key groups, endpoint records */
    bool defer_open;
    uint32_t n;
    struct store_stmt_index entries[];
};
enum : uint32_t {
    STORE_STMT_INDEXES = (MEM_SLAB_BYTES - sizeof(struct store_stmt)) / sizeof(struct store_stmt_index),
    STORE_EDGE_BYTES = MEM_SLAB_BYTES - sizeof(struct store_stmt),
};

struct store {
    mem_runtime *runtime;
    struct txn_mgr *mgr;
    mem_chunk chunk;
    struct store_claim *claims;
    uint32_t n_claims;
    struct store_cat cat;
    uint8_t hash_key[FMT_KEY_HASH_BYTES];
    struct store_intern *intern;
    _Atomic uint8_t delta_gate; /* TXN_GATE_DELTA as the last drain step left it: clear, wait or disk full */
};

/* Interning requests (07-mvcc.md "Dictionary interning"): a ticket holds a statement's missing entries as records of
 * count u64 LE, body length u64 LE and body, inline or in a saved temp stream. The statement fills it in one call and
 * queues it; the task owns it from then on until it is done, and frees it when it was cancelled meanwhile. */
enum : uint32_t { STORE_TICKETS = 32, STORE_TICKET_INLINE = 1024 };
enum : uint8_t {
    STORE_TICKET_FREE,
    STORE_TICKET_FILLING,
    STORE_TICKET_QUEUED,
    STORE_TICKET_SERVING,
    STORE_TICKET_DONE
};
struct store_ticket {
    _Atomic uint32_t word; /* moves when the ticket is done */
    uint8_t state;
    uint8_t kind;
    bool cancelled;
    bool spilled;
    uint16_t keyspace; /* KS_NAMES, KS_TERM2ID or KS_FT_TERM */
    uint64_t graph, index;
    uint32_t next; /* queue link, index + 1 */
    cn_status status;
    uint64_t bytes;
    struct tmp_space *temp;
    uint8_t saved[TMP_SAVED_BYTES];
    uint8_t inline_bytes[STORE_TICKET_INLINE];
};

/* The interning task and its tickets, kept for the store's life, so the task never waits for a task slot. */
struct store_intern {
    struct sch *sch;
    struct sch_owner *owner;
    struct sch_task *task;
    struct run_ctx ctx; /* the task's own account and error */
    struct base_error error;
    os_mutex lock;              /* the queue, every ticket's state, cancelled and next, and stop */
    _Atomic uint32_t word;      /* moves when a ticket is queued and at close */
    _Atomic uint32_t free_word; /* moves when a ticket is freed */
    uint32_t head, tail;
    bool stop;
    /* The task's progress through the tickets of one system transaction, linked from batch. */
    uint8_t phase;
    bool stmt_ended, entry_started, loaded;
    uint32_t batch, cur, disamb;
    mem_account account;
    cn_status result;
    uint64_t off, id;
    struct txn *sys;
    struct store_wstate ws;
    struct store_dict_lob lob;
    struct tmp_stream stream;
    struct store_ticket tickets[STORE_TICKETS];
};
/* Host thread, from store_open and store_close: the task is spawned and stopped. */
[[nodiscard]] cn_status store_intern_open(struct store *store);
void store_intern_close(struct store *store);
/* store_stmt_clear: a ticket still queued or served is cancelled and freed by the task; any other is freed now. */
void store_intern_cancel(struct store *store, uint32_t ticket);

#endif
