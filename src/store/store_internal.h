/* The internal pieces of store: key building, the merged stream, maintenance claims and the catalog cache. */
#ifndef CN_STORE_INTERNAL_H
#define CN_STORE_INTERNAL_H

#include "store.h"
#include "tmp.h"
#include "txn.h"

enum : uint32_t {
    STORE_DKEY_MAX = FMT_KEY_MAX + FMT_VERSION_SUFFIX_BYTES,
    /* A delta value: the flag byte and an inline value. */
    STORE_DVAL_MAX = FMT_INLINE_VALUE_MAX + 1,
    /* The catalog cache keeps descriptors whose body is at most this long; a longer one is read from the tree. */
    STORE_CAT_BODY = 232,
    STORE_CAT_SEGMENT = MEM_CHUNK_ALLOC_MAX / 264,
};

/* A logical key, or a delta key once its suffix is appended. Writers assert the bound: every key that store builds has
 * a fixed shape below it. */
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
/* The bytes a base tree's keys omit: tag, then graph and index where store_base_prefix counts them. */
void store_key_prefix(struct store_key *key, uint16_t tag, uint64_t graph, uint64_t index);
/* KS_CATALOG and KS_NAMEID: tag, kind, id. */
void store_key_kind(struct store_key *key, uint16_t tag, uint8_t kind, uint64_t id);
/* The owner's KS_NODE or KS_OUT row, and its value of prop in KS_NPROP or KS_EPROP; each returns the keyspace. */
uint16_t store_key_owner(struct store_key *key, const struct store_owner *owner);
uint16_t store_key_prop(struct store_key *key, const struct store_owner *owner, uint64_t prop);
/* What the owner's KS_PMETA keys begin with. */
void store_key_pmeta(struct store_key *key, const struct store_owner *owner);
/* store_key_same on the caller's run context, for a transaction without a statement. */
[[nodiscard]] cn_status store_props_same(struct txn *txn, const struct run_ctx *run, const uint64_t *props,
                                         uint32_t n_props, const struct store_owner *first,
                                         const struct store_owner *second, bool *same);
/* The least key above every key that begins with key. */
void store_key_after(struct store_key *key);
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
/* False when the key is too short to hold a tag and a suffix. */
[[nodiscard]] bool store_suffix_split(cn_slice delta_key, cn_slice *logical, uint64_t *writer, uint32_t *stmt);
/* The bytes of the tag, graph and index components that the keys of a base tree leave out: 2, 10 or 18. */
uint32_t store_base_prefix(uint16_t tag);
/* The logical bytes of packed key column col: the statistic ids are u8 in the logical key and u64 in the block. */
uint32_t store_col_bytes(uint16_t tag, uint32_t col);
/* Writes the part of a logical key past its base prefix, as the key of the base tree, into out (FMT_KEY_MAX bytes).
 * Returns the length. */
uint32_t store_base_key(uint16_t tag, bool packed, cn_slice rest, uint8_t *out);
/* The KS_TREEDIR key of the base tree: 0x8002, tag, graph, index. */
void store_key_treedir(struct store_key *key, uint16_t tag, uint64_t graph, uint64_t index);
/* Returns -1, 0 or 1 by memcmp, with a shorter key first on a tie. */
int store_key_cmp(cn_slice lhs, cn_slice rhs);

/* The visibility of a delta version: *csn is the commit number of the writer, 0 for the reader's own uncommitted
 * version. */
typedef cn_status store_vis_fn(void *ctx, uint64_t writer, uint32_t stmt, bool *visible, uint64_t *csn);

/* The base tree as KS_TREEDIR names it now, null when it has none. A drain splice may have replaced the root. */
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
    const bt_tree *base_tree;      /* null or rootless: no base */
    struct fmt_block *block;       /* packed base: the block being read, caller memory */
    struct store_block *block_mem; /* the caller's block, for a base that appears after a drain */
    struct bt_copies copies;
    store_rebase_fn *rebase; /* on the current view: finds the base after each read of fold_gen */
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
    bool emitted;   /* last holds the last key emitted; else the range start */
    bool astray;    /* an error left a cursor off its place: the next call seeks again past last */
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

/* low must start with the base prefix (tag, graph, index), and an empty high means the end of that prefix. block is
 * needed for a packed base. With rebase set, base is ignored: rebase finds it after each read of fold_gen. */
[[nodiscard]] cn_status store_merge_open(struct store_merge *merge, buf_pool *pool, struct sm *space,
                                         const bt_tree *delta, const bt_tree *base, struct store_block *block,
                                         cn_slice low, cn_slice high, bool sum, const struct bt_pred *pred,
                                         store_vis_fn *vis, void *vis_ctx, const _Atomic uint64_t *fold_gen,
                                         store_rebase_fn *rebase, void *rebase_ctx);
/* Starts again on [low, high) of the same base prefix, with the result that a close and store_merge_open would give.
 * The base cursor moves from its place (bt_seek_from) while no fold has happened. */
[[nodiscard]] cn_status store_merge_range(struct store_merge *merge, cn_slice low, cn_slice high);
/* The next visible key, with its value without the delta flag; both are borrowed until the next call. CN_EOF at the
 * end. */
[[nodiscard]] cn_status store_merge_next(struct store_merge *merge, cn_slice *key, cn_slice *value, bool *is_lob);
void store_merge_close(struct store_merge *merge);
/* The rows from the base row under the cursor to the end of its block, when they are the next rows as they stand: in
 * range, with no delta key at or before the last of them, and no fold since the last read. Leaves the cursor on their
 * last row for store_merge_block_skip; otherwise n is 0 and the cursor does not move. */
[[nodiscard]] cn_status store_merge_block_rest(struct store_merge *merge, uint32_t *first, uint32_t *n);
[[nodiscard]] cn_status store_merge_block_skip(struct store_merge *merge);

cn_status store_change_set(struct txn *txn, struct store_wstate *wst, struct sch_wait_desc *wait, uint64_t props,
                           uint64_t prop, bool add, uint64_t *out);
cn_status store_build_value(struct txn *txn, struct store_tree_build *builder, struct sch_wait_desc *wait, cn_slice key,
                            const val_ref *value);
cn_status store_build_begin(struct txn *txn, const struct run_ctx *ctx, uint16_t keyspace, uint64_t graph,
                            uint64_t sub_id, uint64_t owner, uint64_t number, struct store_tree_build *builder);

/* Maintenance claims: at most one drain, trim or purge step per base tree at a time, in a fixed table. */
struct store_claim {
    _Atomic uint32_t state;
    _Atomic uint16_t tag;
    _Atomic uint64_t graph;
    _Atomic uint64_t index;
};
/* False when another step holds the tree, or may be taking it at this instant; try again later. */
[[nodiscard]] bool store_claim_take(struct store_claim *table, uint32_t n, uint16_t tag, uint64_t graph, uint64_t index,
                                    uint32_t *slot);
void store_claim_drop(struct store_claim *table, uint32_t slot);

cn_status store_cat_value(uint8_t kind, uint64_t id, uint64_t version, const uint8_t *val, uint32_t len,
                          struct cat_entry *out);
/* The key_index of a constraint's or an index's entry: 0 when it has no trees. */
cn_status store_cat_key_index(const struct cat_entry *entry, uint64_t *key_index);

/* The catalog cache: direct-mapped, with a 64-bit sequence lock per entry. */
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

/* The first visible row of [low, high), read in the decode scratch slab of the worker. An empty high means the end of
 * the base prefix. key may be null. */
[[nodiscard]] cn_status store_first_row(struct txn *txn, uint16_t tag, uint64_t graph, uint64_t index, cn_slice low,
                                        cn_slice high, struct store_key *key, uint8_t *val, uint32_t *len, bool *lob,
                                        bool *found);
/* The visible value of one logical key, read in the decode scratch slab of the worker. val holds STORE_DVAL_MAX
 * bytes. */
[[nodiscard]] cn_status store_point_read(struct txn *txn, uint16_t tag, uint64_t graph, uint64_t index, cn_slice key,
                                         uint8_t *val, uint32_t *len, bool *lob, bool *found);

enum : uint32_t {
    STORE_INDEX_KINDS = 8,
    /* The end of the decode scratch slab, where a write keeps its sets; point reads stay below it. */
    STORE_WORK_BYTES = 16384,
};

/* A label or property set read in place, either inline or in pieces from its large value: n ascending ids, each item 9
 * bytes (the integer tag, then the id as u64 LE), from base on. Set 0 is empty. */
struct store_set {
    uint64_t n, base;
    bool lob;
    uint8_t pad[7];
    lob_loc loc;
    uint8_t items[FMT_INLINE_VALUE_MAX];
};
[[nodiscard]] cn_status store_set_open(struct txn *txn, uint8_t kind, uint64_t set_id, struct store_set *set);
[[nodiscard]] cn_status store_set_at(const struct txn *txn, const struct store_set *set, uint64_t pos, uint64_t *id);
/* The position of the first id that is not below id, and whether it is id. */
[[nodiscard]] cn_status store_set_find(const struct txn *txn, const struct store_set *set, uint64_t id, uint64_t *pos,
                                       bool *has);
/* The property keys that a CAT_INDEX, CAT_FT_INDEX, CAT_VEC_INDEX or CAT_CONSTRAINT descriptor names. */
[[nodiscard]] cn_status store_cat_props(const struct cat_entry *entry, uint64_t props[CAT_PROPS_MAX], uint8_t *n);
/* The summary of a KS_NPROP row: kind 3 from the first 8 bytes of the Cypher key of its value, or kind 0, which bounds
 * nothing, for a type that Cypher does not order (bytes, a UUID, a vector, an RDF term). */
[[nodiscard]] cn_status store_row_summary(const struct txn_env *env, const struct fmt_value_ref *ref,
                                          struct fmt_summary *out);
extern cn_status store_drain_test_fail; /* for tests: the next drain step fails with this in place of its work */
extern _Thread_local uint32_t store_test_install_waits; /* nonzero counts forced waits between redo and install */

/* The table of a registered index kind. */
const struct store_index_ops *store_index_ops(uint8_t index_kind);
/* A dictionary entry: kinds 1 to 4 a name's UTF-8 bytes, 5 and 6 a set as the list body of its count ascending ids, 9
 * bytes each (the integer tag, then the id u64 LE). The body is read in pieces, so an entry has no size limit. */
struct store_name {
    uint8_t kind;
    uint8_t pad[7];
    uint64_t count;
    struct base_src body;
};
enum : uint32_t { STORE_NAME_HEAD = 1 + 2 * 10 };
/* Reads all of [off, off + n) from src. */
[[nodiscard]] cn_status store_src_read(const struct base_src *src, uint64_t off, uint8_t *dst, uint32_t n);
/* The same of a large value's content. */
[[nodiscard]] cn_status store_lob_read(buf_pool *pool, struct sm *map, const lob_loc *loc, uint64_t off, uint8_t *dst,
                                       uint32_t n);
/* Writes the head of name's KS_NAMEID value: its tag, then its length, or its count and length. Returns the length of
 * the head. */
uint32_t store_name_head(const struct store_name *name, uint8_t head[STORE_NAME_HEAD]);
/* Value component as it streams a dictionary key: its first FMT_KEY_CUT_PREFIX bytes, length and hash; no
 * hash without a hash_key. */
struct store_scan {
    uint8_t head[FMT_KEY_CUT_PREFIX];
    uint64_t len;
    struct fmt_hash_state hash;
    const uint8_t *hash_key;
};
void store_scan_emit(struct store_scan *scan, const uint8_t *bytes, uint32_t n);
/* Value idx of a tuple, or *present false when the owner lacks it; out may borrow ctx until the next call. */
typedef cn_status store_tuple_fn(void *ctx, uint32_t idx, val_ref *out, bool *present);
/* Builds tag, graph and index, then the value component of the tuple as 04-format.md keeps it in KS_KEY and KS_FKEY:
 * the Cypher key of one value or the list form, cut past 400 bytes (*cut). When a value is missing, *present is false
 * and key is not set. */
[[nodiscard]] cn_status store_key_tuple(const struct txn *txn, uint16_t tag, uint64_t graph, uint64_t index, uint32_t n,
                                        store_tuple_fn *value_of, void *ctx, struct store_key *key, bool *present,
                                        bool *cut);
/* The tag of a value; for a large value, the tag of its content. */
static inline uint8_t store_value_tag(const val_ref *value)
{
    return value->tag == FMT_TAG_LOB_REF ? ((const lob_loc *)(const void *)value->u.raw)->lob.inner_tag : value->tag;
}
/* A term dictionary: KS_TERM2ID of graph, or KS_FT_TERM of the graph's full-text index. */
struct store_dict {
    uint64_t graph, index;
    uint16_t keyspace;
};
/* The encoding of a value, read by position: an inline value encoded into buf, or the head of a large value, then its
 * content. src reads through the struct, which must stay in place while src is used. */
struct store_enc {
    struct base_src src;
    const struct txn_env *env;
    lob_loc loc;
    uint8_t buf[FMT_INLINE_VALUE_MAX];
};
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
/* A term as its dictionary sees it: its key component as it streamed by, the component's hash and its encoding. */
struct store_term {
    struct store_scan scan;
    uint8_t hash[FMT_KEY_HASH_BYTES];
    struct store_enc enc;
};
/* The key and id of term in dict, as store_name_key gives them for names. An inline term of KS_TERM2ID is found with
 * its inline id. A term may have any length, and a large one (LOB_REF) is read in pieces. probe, when given, keeps the
 * component, hash and encoding of the term for the request; it is left unset for an inline id. */
[[nodiscard]] cn_status store_term_key(struct txn *txn, const struct store_dict *dict, const val_ref *term,
                                       bool build_only, struct store_key *key, uint32_t *disamb, bool *found,
                                       uint64_t *id, struct store_term *probe);
/* The same from the component, hash and encoding of a term (the first byte of the encoding is the term's tag), as a
 * request keeps them. */
[[nodiscard]] cn_status store_term_lookup(struct txn *txn, const struct store_dict *dict, const struct store_scan *scan,
                                          const uint8_t hash[FMT_KEY_HASH_BYTES], const struct base_src *enc,
                                          bool build_only, struct store_key *key, uint32_t *disamb, bool *found,
                                          uint64_t *id);
struct store_dict_lob;
/* Writes the dictionary rows of term id at key in the system transaction sys: KS_TERM2ID and KS_ID2TERM, or the
 * KS_FT_TERM entry, with the full term when its key was cut. A value past FMT_INLINE_VALUE_MAX is a large value written
 * with ctx's account and kept in lob: for KS_ID2TERM it is the term, for KS_FT_TERM a bytes value that holds the inline
 * form. Resumes like a change. */
[[nodiscard]] cn_status store_term_put(struct txn *sys, struct store_wstate *wst, struct sch_wait_desc *wait,
                                       const struct run_ctx *ctx, struct store_dict_lob *lob,
                                       const struct store_dict *dict, const struct store_key *key, uint64_t id,
                                       const struct base_src *encoding);
/* Whether the entry id holds the value that ctx stands for. tail reads the rest of its dictionary value after the
 * id. */
typedef cn_status store_dict_same(struct txn *txn, const void *ctx, uint64_t id, const struct base_src *tail,
                                  bool *same);
/* key holds the dictionary key up to its value component. This appends the component (cut with a disambiguator past
 * FMT_KEY_CUT_PREFIX bytes) and finds the entry that same_fn accepts by its value, which starts with a u64 LE id. When
 * none is found, key and *disamb are those that a new entry takes. build_only rebuilds the key of disambiguator *disamb
 * without a read. */
[[nodiscard]] cn_status store_dict_found(struct txn *txn, uint16_t tag, uint64_t graph, uint64_t index,
                                         const struct store_scan *scan, const uint8_t hash[FMT_KEY_HASH_BYTES],
                                         bool build_only, struct store_key *key, uint32_t *disamb, bool *found,
                                         uint64_t *id, store_dict_same *same_fn, const void *ctx);
/* The descriptor of the graph with this catalog id, its length and reserved bytes checked. */
[[nodiscard]] cn_status store_graph_desc_get(struct txn *txn, uint64_t catalog_id, struct cat_entry *entry);
/* The first bytes, at most cap, of the string name id of kind, and its whole length, also for a large name.
 * CN_ERR_CORRUPT_PAGE when the id has no committed entry. */
[[nodiscard]] cn_status store_name_prefix(struct txn *txn, uint8_t kind, uint64_t id, uint8_t *dst, uint32_t cap,
                                          uint32_t *n, uint64_t *len);
/* Bytes [off, off + n) of the encoding of name's KS_NAMEID value, the head and then the body. */
[[nodiscard]] cn_status store_name_bytes(const struct store_name *name, const uint8_t *head, uint32_t head_len,
                                         uint64_t off, uint8_t *dst, uint32_t n);
/* The KS_NAMES key of name, and its id when it is interned. For a cut key that is not found, disamb is the next free
 * disambiguator and key carries it. build_only builds the key with the disambiguator *disamb and reads nothing.
 * CN_ERR_ARGUMENT for a name that is not UTF-8 and for a set out of order. */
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
    bool
        installed; /* an entry owns the pages: until then they are the staging owner's, and go back if the write ends */
    uint8_t pad[6];
};
/* Writes the KS_NAMES and KS_NAMEID rows of name, whose id is already taken, in the system transaction sys. A value
 * past FMT_INLINE_VALUE_MAX is a large value written with ctx's account and kept in lob (CN_ERR_ARGUMENT when lob is
 * null). Resumes like a change. */
[[nodiscard]] cn_status store_dict_put(struct txn *sys, struct store_wstate *wst, struct sch_wait_desc *wait,
                                       const struct run_ctx *ctx, struct store_dict_lob *lob,
                                       const struct store_name *name, const struct store_key *names, uint64_t id);
/* The id of a name or set whose body is read in pieces, interned as by store_intern_n. */
[[nodiscard]] cn_status store_intern_name(struct txn *txn, struct store_wstate *wst, struct sch_wait_desc *wait,
                                          const struct store_name *name, uint64_t *id);
/* The record of a node, or the property set of a relationship, at the view of the transaction. */
[[nodiscard]] cn_status store_node_row(struct txn *txn, uint64_t graph, uint64_t node, bool *found,
                                       struct fmt_node_row *row);
[[nodiscard]] cn_status store_rel_props(struct txn *txn, const struct store_owner *owner, bool *found,
                                        uint64_t *prop_set);
/* The property set and label set (0 of a relationship) of the owner; CN_ERR_ENTITY_NOT_FOUND if it is not visible. */
[[nodiscard]] cn_status store_owner_sets(struct txn *txn, const struct store_owner *owner, uint64_t *props,
                                         uint64_t *labels);

struct store_incidents {
    uint64_t rel[STORE_INCIDENT_ROWS][4];
    uint32_t n, phase;
    bool exhausted;
    struct store_wstate change;
};
cn_status store_incidents(struct txn *txn, uint64_t graph, uint64_t node, uint64_t *after, struct store_incidents *out);

/* The index-maintenance state of a statement, in txn_stmt_state: one slab of the statement's account, with one entry
 * per registered index, freed by store_stmt_clear. */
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
/* A descriptor of store_search_register; they fill the statement's slab from its end, towards the entries. */
struct store_search {
    struct cat_entry entry;
    struct cat_index index; /* its spec borrows entry */
};
/* A statement makes one change at a time, so the old value of the change in progress has one place. */
struct store_stmt {
    mem_runtime *runtime;
    mem_slab slab;
    mem_account account;
    const struct run_ctx *ctx;
    _Atomic(uint64_t) *counts; /* store_stmt_count_into */
    uint32_t ticket;           /* its interning ticket, index + 1; 0 when none */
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
    bool searched; /* store_search_register has run */
    uint32_t n, n_searches;
    struct store_stmt_index entries[];
};
enum : uint32_t {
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

/* Interning requests (07-mvcc.md "Dictionary interning"): a ticket holds the missing entries of a statement as records
 * of count u64 LE, body length u64 LE and body, inline or in a saved temp stream. The statement fills it in one call
 * and queues it. The task owns it from then on until it is done, and frees it when it was cancelled meanwhile. */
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

/* The interning task and its tickets, kept for the life of the store, so the task never waits for a task slot. */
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
    /* The progress of the task through the tickets of one system transaction, linked from batch. */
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
/* Host thread, from store_open and store_close: spawns and stops the task. */
[[nodiscard]] cn_status store_intern_open(struct store *store);
void store_intern_close(struct store *store);
/* store_stmt_clear: a ticket that is still queued or being served is cancelled, and the task frees it. Any other is
 * freed now. */
void store_intern_cancel(struct store *store, uint32_t ticket);

#endif
