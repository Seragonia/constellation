/* Layer 9: the graph model over keyspaces. It holds the catalog, statistics, the merged stream of base and delta,
 * graph writes, and the maintenance claims of drain, trim and purge. For engine workers, inside a transaction,
 * unless stated. */
#ifndef CN_STORE_H
#define CN_STORE_H

#include "base.h"
#include "bt.h"
#include "fmt.h"
#include "sch.h"
#include "val.h"

struct txn;
struct txn_mgr;
struct store;

enum : uint8_t { STAT_NODES = 1, STAT_RELS, STAT_QUADS, STAT_PROP_VALUES, STAT_INDEX_KEYS };
enum : uint8_t { STORE_GRAPH_CREATE = 1, STORE_GRAPH_CLEAR, STORE_GRAPH_DROP };
/* The length of the body of a graph descriptor: name id, instance, 8 reserved bytes, model. */
enum : uint32_t { STORE_GRAPH_DESC_BYTES = 25 };
/* The slabs of the account that name interning opens at store_open, which are part of the minimum limit. */
enum : uint32_t { STORE_INTERN_SLABS = 3 };
/* The model byte of the descriptor. A name created by store_graph_create or store_graph_replace is LPG. */
enum : uint8_t { STORE_MODEL_LPG = 1, STORE_MODEL_RDF = 2 };
enum : uint8_t { CAT_GRAPH = 1, CAT_CONSTRAINT, CAT_INDEX, CAT_FT_INDEX, CAT_VEC_INDEX, CAT_PROCEDURE, CAT_SETTING };
enum : uint32_t { STORE_ROWS_MAX = 128, STORE_ITER_BYTES = 10240, STORE_WSTATE_BYTES = 256, STORE_BUILD_BYTES = 528 };

/* kind FMT_TAG_NODE: node is the node. FMT_TAG_RELATIONSHIP: node is the source, followed by type, dst and rel_id. */
struct store_owner {
    uint8_t kind;
    uint8_t pad[7];
    uint64_t graph, node, type, dst, rel_id;
};
static_assert(sizeof(struct store_owner) == 48);

/* One descriptor as of one catalog version. body holds len bytes, and the rest is zero. The catalog row is an inline
 * value: its state byte and a body of at most CAT_BODY_BYTES. */
enum : uint32_t { CAT_BODY_BYTES = 976 };
struct cat_entry {
    uint64_t catalog_version, id;
    uint8_t kind, state;
    uint16_t len;
    uint8_t pad[4];
    uint8_t body[CAT_BODY_BYTES];
};
static_assert(sizeof(struct cat_entry) == 1000);

struct store_shape {
    uint64_t pages, entries;
    uint8_t height;
    uint8_t pad[7];
};

/* Slotted keyspaces: visible rows as logical keys and value encodings without the delta flag, in the slab of the
 * iterator until its next call. The value of a MERGE_SUM row is the integer encoding of its sum. */
struct store_row {
    cn_slice key, value;
    uint64_t leaf; /* the base leaf page the row came from; 0 for a row from the delta */
    bool value_is_lob;
    uint8_t pad[7];
};
struct store_rows {
    uint32_t n;
    uint32_t pad;
    struct store_row row[STORE_ROWS_MAX];
};

struct store_iter {
    alignas(8) uint8_t opaque[STORE_ITER_BYTES];
};

/* One per writing operator, zeroed before each change. A call that returns CN_WAIT has armed wait, and keeps in wst
 * which redo records it appended and which installs it made. The caller calls again with the same arguments and wst. */
struct store_wstate {
    alignas(8) uint8_t opaque[STORE_WSTATE_BYTES];
};

/* Decoded CAT_INDEX, CAT_FT_INDEX, CAT_VEC_INDEX and CAT_CONSTRAINT descriptors (06-model.md, "Catalog descriptors").
 */
enum : uint8_t { CAT_ELEM_NODE = 1, CAT_ELEM_REL = 2 };
enum : uint8_t { CAT_INDEX_VALUE = 1, CAT_INDEX_FTS = 2, CAT_INDEX_VEC = 3 };
enum : uint8_t {
    CAT_CONSTRAINT_UNIQUE = 1,
    CAT_CONSTRAINT_NOT_NULL,
    CAT_CONSTRAINT_NODE_KEY,
    CAT_CONSTRAINT_ENDPOINT = 5,
    CAT_CONSTRAINT_FOREIGN_KEY
};
enum : uint32_t { CAT_PROPS_MAX = 8 };
struct cat_index {
    uint64_t id, graph;
    uint64_t label;     /* a label id on nodes, a relationship type id on relationships */
    uint64_t key_index; /* the index component of its KS_KEY or KS_FT_* entries, new at each creation; 0 when it keeps
                           none */
    uint64_t props[CAT_PROPS_MAX];
    cn_slice spec; /* kind-specific bytes (fts_tok_spec, vec_spec), borrowed from the cat_entry */
    uint8_t index_kind, element, n_props;
    uint8_t pad[5];
};
struct cat_constraint {
    uint64_t id, graph, label, key_index;
    uint64_t props[CAT_PROPS_MAX];
    cn_slice spec; /* ENDPOINT: source and target label ids; FOREIGN_KEY: the parent constraint id */
    uint8_t kind, element, n_props;
    bool unique;
    uint8_t pad[4];
};
/* CN_ERR_CORRUPT_PAGE for a body that breaks the layout. out->spec borrows from entry. */
[[nodiscard]] cn_status store_cat_index_decode(const struct cat_entry *entry, struct cat_index *out);
[[nodiscard]] cn_status store_cat_constraint_decode(const struct cat_entry *entry, struct cat_constraint *out);

/* The index-maintenance table of fts and vec (06-model.md). */
struct store_index_prep {
    uint64_t ids[2];
    uint32_t done; /* installs and appends on_change completed */
};
struct store_index_stmt {
    alignas(8) uint8_t state[256];
};
struct store_index_ops {
    cn_status (*prepare)(struct txn *, const struct cat_index *, const val_ref *new_v, struct store_index_stmt *stmt,
                         struct sch_wait_desc *wait, struct store_index_prep *out);
    cn_status (*on_change)(struct txn *, const struct cat_index *, const struct store_owner *, uint64_t prop,
                           const val_ref *old_v, const val_ref *new_v, struct store_index_stmt *stmt,
                           const struct run_ctx *ctx, struct store_wstate *wst, struct sch_wait_desc *wait,
                           struct store_index_prep *prep);
    cn_status (*flush_step)(struct txn *, const struct cat_index *, struct store_index_stmt *stmt,
                            const struct run_ctx *ctx, struct store_wstate *wst, struct sch_wait_desc *wait,
                            bool *done);
    void (*stmt_drop)(struct store_index_stmt *stmt);
};
/* Called before the workers start: sets the table of one index kind. */
[[nodiscard]] cn_status store_index_ops_set(uint8_t index_kind, const struct store_index_ops *ops);
/* Called by the operator that opens a writing statement, before its first store write. It opens the state of the
 * statement, a slab of ctx's account, through which writes report a constraint by name in ctx->error.
 * store_index_register opens it too. */
[[nodiscard]] cn_status store_stmt_open(struct txn *txn, const struct run_ctx *ctx);
/* Where the open statement adds up its changes (BASE_COUNTS of them); nullptr: they are not counted. */
void store_stmt_count_into(struct txn *txn, _Atomic(uint64_t) *counts);
/* operator that opens a writing statement. The operator may cover each index that writes the statement's state takes
 * one entry (in a slab) of ctx's account at the first call, CN_ERR_MEMORY_LIMIT once its slab is full.
 * Registering the same id and kind again after a park will replace the borrowed pointer. The maintenance state is
 * kept. */
[[nodiscard]] cn_status store_index_register(struct txn *txn, const struct run_ctx *ctx, uint8_t index_kind,
                                             const struct cat_index *index);
/* A writer without a plan (a load, a job): registers every full-text and vector index of graph at the snapshot, once a
 * statement; the caller calls store_index_flush before the statement ends. */
[[nodiscard]] cn_status store_search_register(struct txn *txn, const struct run_ctx *ctx, uint64_t graph);
/* The element whose @id is id, of kind FMT_TAG_NODE or FMT_TAG_RELATIONSHIP, at the snapshot (Gremlin g.V(id), imports
 * that keep ids); found is false when there is none. Engine worker. */
[[nodiscard]] cn_status store_userid_find(struct txn *txn, uint64_t graph, uint8_t kind, const val_ref *id, bool *found,
                                          struct store_owner *out);
/* exec, in the end-of-statement checks after the deleted-node check (07-mvcc.md): every foreign-key group that the
 * statement touched holds no visible child without a visible parent (NO ACTION). CN_ERR_CONSTRAINT names the foreign
 * key in the run_ctx error of the statement; temp-file errors pass through. */
[[nodiscard]] cn_status store_stmt_check(struct txn *txn);
/* exec, at every Eager barrier and before the statement ends: runs the flush_step of each registered index until done,
 * with ctx and its cat_index. CN_WAIT with wait armed and the place kept in wst. */
[[nodiscard]] cn_status store_index_flush(struct txn *txn, struct store_wstate *wst, struct sch_wait_desc *wait,
                                          const struct run_ctx *ctx);

/* txn_env.stmt_clear: clear the state of the index-maintenance of a statement, and free the large value whose entry it
 * did not install. Holding nothing; never fails, waits for a pending freeze. */
void store_stmt_clear(void *store, void *state);

/* Any thread, including an engine worker, after txn_mgr_open. The caller stores the result in the store field of its
 * txn_env. claim_slots is the number of background task slots, cat_entries is a power of two, and hash_key is the
 * database's key for cut keys, the random db_id of the root. MEM_ACC_FIXED. */
[[nodiscard]] cn_status store_open(mem_runtime *runtime, struct txn_mgr *mgr,
                                   const uint8_t hash_key[FMT_KEY_HASH_BYTES], uint32_t claim_slots,
                                   uint32_t cat_entries, struct store **out);
/* Host thread, once after store_open and before the first statement: starts the interning task. CN_ERR_MISUSE on a
 * second call. */
[[nodiscard]] cn_status store_start(struct store *store);
/* Host thread, after every statement ended: parks until the interning task committed what a cancelled statement left
 * it. ckpt's tasks still run, since that commit waits for them. Nothing if the store has no task. */
void store_stop(struct store *store);
/* Called after every statement has ended. A started store is closed on the host thread, which parks until its interning
 * task ends. A store that was never started closes on any thread. */
void store_close(struct store *store);
uint64_t store_fixed_bytes(uint32_t claim_slots, uint32_t cat_entries);

[[nodiscard]] cn_status store_graph_resolve(struct txn *txn, const struct base_src *name, uint64_t *graph);
/* The graph named "default" at the snapshot: its instance and catalog id. CN_ERR_ENTITY_NOT_FOUND when the name is
 * gone. */
[[nodiscard]] cn_status store_graph_default(struct txn *txn, uint64_t *instance, uint64_t *catalog_id);
/* ckpt_create calls it inside its system transaction, on an engine worker. It writes the name of the default graph
 * ("default"), its descriptor and the KS_GRAPHS(instance, 0) row; CN_ERR_ARGUMENT when the name exists. Instance 1 is
 * reserved for it, so every instance allocator starts at 2. Resumes like a change. */
[[nodiscard]] cn_status store_graph_create(struct txn *sys, struct store_wstate *wst, struct sch_wait_desc *wait,
                                           const struct base_src *name, uint64_t instance);
/* Points the graph name at instance new_graph, creating the name and its descriptor when they are missing. new_graph 0
 * drops the name. Resumes like a change. */
[[nodiscard]] cn_status store_graph_replace(struct txn *txn, struct store_wstate *wst, struct sch_wait_desc *wait,
                                            const struct base_src *name, uint64_t new_graph);
[[nodiscard]] cn_status store_node_create(struct txn *txn, struct store_wstate *wst, struct sch_wait_desc *wait,
                                          uint64_t graph, uint64_t label_set, uint64_t *node);
[[nodiscard]] cn_status store_node_delete(struct txn *txn, struct store_wstate *wst, struct sch_wait_desc *wait,
                                          uint64_t graph, uint64_t node, bool detach);
[[nodiscard]] cn_status store_node_set_labels(struct txn *txn, struct store_wstate *wst, struct sch_wait_desc *wait,
                                              uint64_t graph, uint64_t node, uint64_t label_set);
enum : uint32_t { STORE_UPDATE_ROWS = 64, STORE_INCIDENT_ROWS = 16, STORE_DETACH_NODES = 32, STORE_DETACH_RELS = 768 };
struct store_detach {
    uint64_t nodes[STORE_DETACH_NODES];
    uint64_t rel[STORE_DETACH_RELS][4];
    uint32_t n, phase, pos;
    bool complete;
};
/* Removes eligible incident groups and, when complete is set on return, their target nodes. */
[[nodiscard]] cn_status store_detach_edges(struct txn *txn, struct store_wstate *wst, struct sch_wait_desc *wait,
                                           uint64_t graph, struct store_detach *group, uint32_t nodes);
struct store_update {
    uint64_t node;
    val_ref value;
};
/* Takes sorted node ids. CN_EOF if any value needs a scalar read. */
[[nodiscard]] cn_status store_update_existing(struct txn *txn, uint64_t graph, uint64_t prop, struct store_update *rows,
                                              uint32_t n, bool read);
typedef cn_status store_update_fn(void *arg, struct store_update *rows, uint32_t n);
/* Takes sorted distinct node ids. The optional transform runs on visible numeric values before any install. CN_EOF
 * means that scalar maintenance is required. The caller retains the transformed rows across waits. */
[[nodiscard]] cn_status store_prop_updates(struct txn *txn, struct store_wstate *wst, struct sch_wait_desc *wait,
                                           uint64_t graph, uint64_t prop, struct store_update *rows, uint32_t n,
                                           store_update_fn *transform, void *arg);
/* Only a missing value deletes. A Gremlin property can hold a null. */
[[nodiscard]] cn_status store_prop_put(struct txn *txn, struct store_wstate *wst, struct sch_wait_desc *wait,
                                       const struct store_owner *owner, uint64_t prop, const val_ref *value);
static inline cn_status store_prop_set(struct txn *txn, struct store_wstate *wst, struct sch_wait_desc *wait,
                                       const struct store_owner *owner, uint64_t prop, const val_ref *value)
{
    return store_prop_put(txn, wst, wait, owner, prop,
                          value != nullptr && value->tag == FMT_TAG_NULL ? nullptr : value);
}
[[nodiscard]] cn_status store_rel_create(struct txn *txn, struct store_wstate *wst, struct sch_wait_desc *wait,
                                         uint64_t graph, uint64_t src, uint64_t type, uint64_t dst, uint64_t *rel_id);
[[nodiscard]] cn_status store_rel_delete(struct txn *txn, struct store_wstate *wst, struct sch_wait_desc *wait,
                                         uint64_t graph, uint64_t src, uint64_t type, uint64_t dst, uint64_t rel_id);
[[nodiscard]] cn_status store_quad_put(struct txn *txn, struct store_wstate *wst, struct sch_wait_desc *wait,
                                       uint64_t graph, const uint64_t spog[4], bool *was_new);
[[nodiscard]] cn_status store_quad_del(struct txn *txn, struct store_wstate *wst, struct sch_wait_desc *wait,
                                       uint64_t graph, const uint64_t spog[4], bool *existed);
[[nodiscard]] cn_status store_named_graph_op(struct txn *txn, struct store_wstate *wst, struct sch_wait_desc *wait,
                                             uint64_t graph, uint64_t named_graph, uint8_t action, bool silent);
/* kind is FMT_NAME_LABEL to FMT_NAME_GRAPH or FMT_NAME_SCHEMA in KS_NAMES (graph 0, a string entry), and 0 in
 * KS_TERM2ID (any term; an inline one returns its inline id) and KS_FT_TERM (strings, CN_ERR_TYPE otherwise). index is
 * the KS_FT_TERM index, else 0. Every missing entry is queued at once, with one CN_WAIT until their system transaction
 * is acknowledged. Names and terms may have any length, including a large value (LOB_REF). It needs the statement state
 * of store_stmt_open, whose end cancels a request that is still queued; CN_ERR_ARGUMENT without it. */
[[nodiscard]] cn_status store_intern_n(struct txn *txn, struct store_wstate *wst, struct sch_wait_desc *wait,
                                       uint16_t dict_keyspace, uint8_t kind, uint64_t graph, uint64_t index,
                                       const val_ref *entries, uint32_t n, uint64_t *ids);
/* The same for n entries read through entry(ctx, idx, &val). Each id is given to id(ctx, idx, id), with new ids in
 * submission order. */
[[nodiscard]] cn_status store_intern_each(struct txn *txn, struct store_wstate *wst, struct sch_wait_desc *wait,
                                          uint16_t dict_keyspace, uint8_t kind, uint64_t graph, uint64_t index,
                                          uint64_t n, cn_status (*entry)(void *ctx, uint64_t idx, val_ref *val),
                                          cn_status (*id)(void *ctx, uint64_t idx, uint64_t id), void *ctx);
/* The id of the label set or property set (kind FMT_NAME_LABEL_SET or FMT_NAME_PROP_SET) of n strictly ascending ids,
 * interned as by store_intern_n; CN_ERR_ARGUMENT for ids out of order. */
[[nodiscard]] cn_status store_intern_set(struct txn *txn, struct store_wstate *wst, struct sch_wait_desc *wait,
                                         uint8_t kind, const uint64_t *ids, uint32_t n, uint64_t *set_id);
/* The same for a set of any size. Its ids are read by position through id_at(ctx, idx, &id), each possibly more than
 * once. An error of id_at ends the call. */
typedef cn_status store_id_fn(void *ctx, uint64_t idx, uint64_t *id);
[[nodiscard]] cn_status store_intern_set_each(struct txn *txn, struct store_wstate *wst, struct sch_wait_desc *wait,
                                              uint8_t kind, uint64_t n, store_id_fn *id_at, void *ctx,
                                              uint64_t *set_id);
/* The KS_KEY range [low, high) of an equality probe on index for the tuple values[0..n), with each bound at most
 * FMT_KEY_MAX bytes. It is the value component of the tuple as store writes it, cut past 400 bytes with the hash of the
 * database. A cut range also holds other tuples with the same cut, so the caller compares the full values.
 * CN_ERR_ARGUMENT for n of 0 or past CAT_PROPS_MAX. */
[[nodiscard]] cn_status store_index_range(const struct txn *txn, uint64_t graph, uint64_t index, const val_ref *values,
                                          uint32_t n, uint8_t *low, uint32_t *low_len, uint8_t *high,
                                          uint32_t *high_len);
/* The KS_KEY range [low, high) of an index of one property that holds every value of one type group from *from to *to,
 * ends included, or every string that starts with *from when prefix; a nullptr end is open. It can hold values past an
 * end, so the caller compares; any false when the ends are of two groups or the prefix is no string. */
[[nodiscard]] cn_status store_index_span(const struct txn *txn, uint64_t graph, uint64_t index, const val_ref *from,
                                         const val_ref *to, bool prefix, uint8_t *low, uint32_t *low_len, uint8_t *high,
                                         uint32_t *high_len, bool *any);
/* The KS_KEY entry of owner in key_index for props[0..n_props): the logical key as store writes it, at most FMT_KEY_MAX
 * bytes into key, from the owner's values at the view of the transaction. present is false when the owner lacks one of
 * them, and cut is set when the value component is cut. CN_ERR_ARGUMENT for n_props of 0 or past CAT_PROPS_MAX. */
[[nodiscard]] cn_status store_key_entry(struct txn *txn, uint64_t key_index, const uint64_t *props, uint32_t n_props,
                                        const struct store_owner *owner, uint8_t *key, uint32_t *len, bool *present,
                                        bool *cut);
/* Whether two owners hold equal tuples of props[0..n_props) at the view of the transaction, as a uniqueness check
 * compares them under a cut key. Needs the statement state. */
[[nodiscard]] cn_status store_key_same(struct txn *txn, const uint64_t *props, uint32_t n_props,
                                       const struct store_owner *first, const struct store_owner *second, bool *same);
/* The id of a term in graph's KS_TERM2ID at the latest committed state, or its inline id; no interning. */
[[nodiscard]] cn_status store_term_find(struct txn *txn, uint64_t graph, const val_ref *term, bool *found,
                                        uint64_t *id);
/* The value component a full-text term has in its KS_FT_TERM key, into out of STORE_FT_PART_MAX bytes. *cut: it is cut,
 * so the row keeps the term after its id and the key ends with a disambiguator. */
enum : uint32_t { STORE_FT_PART_MAX = FMT_KEY_CUT_PREFIX + 2 + FMT_KEY_HASH_BYTES };
[[nodiscard]] cn_status store_ft_term_part(struct txn *txn, const val_ref *term, uint8_t *out, uint32_t *len,
                                           bool *cut);
/* The id of a full-text term in KS_FT_TERM of graph's index at the latest committed state; no interning. CN_ERR_TYPE
 * for a term that is not a string. */
[[nodiscard]] cn_status store_ft_term_find(struct txn *txn, uint64_t graph, uint64_t index, const val_ref *term,
                                           bool *found, uint64_t *id);
/* Writes the term of id to out: decoded from an inline id, otherwise read from KS_ID2TERM; CN_ERR_ENTITY_NOT_FOUND. */
[[nodiscard]] cn_status store_term_get(struct txn *txn, uint64_t graph, uint64_t id, struct val_sink *out);
/* The same term as a value. An inline one borrows buf (FMT_INLINE_VALUE_MAX + 1 bytes). A longer one is the LOB_REF of
 * its large value in the database, valid as long as the view of the transaction. */
[[nodiscard]] cn_status store_term_value(struct txn *txn, uint64_t graph, uint64_t id, uint8_t *buf, val_ref *out);
/* The text of the label, type or property name id at the view of the transaction, of any length.
 * CN_ERR_ENTITY_NOT_FOUND for an unknown id, CN_ERR_ARGUMENT for a set kind. */
[[nodiscard]] cn_status store_name_get(struct txn *txn, uint8_t kind, uint64_t id, struct val_sink *out);
/* The generic installs of the index keyspaces. store_put stores a value encoding, with a LOB_REF past the inline limit
 * stored as a large value of the database (CN_ERR_MISUSE without the statement state). store_put_raw stores the bytes,
 * 1 to FMT_INLINE_VALUE_MAX, of a keyspace whose 04-format.md value is a fixed layout (KS_FT_OWNER's doc u64,
 * KS_FT_POST, KS_FT_DOC). */
[[nodiscard]] cn_status store_put(struct txn *txn, struct store_wstate *wst, struct sch_wait_desc *wait,
                                  cn_slice logical_key, const val_ref *value);
[[nodiscard]] cn_status store_put_raw(struct txn *txn, struct store_wstate *wst, struct sch_wait_desc *wait,
                                      cn_slice logical_key, cn_slice bytes);
[[nodiscard]] cn_status store_del(struct txn *txn, struct store_wstate *wst, struct sch_wait_desc *wait,
                                  cn_slice logical_key);
/* Seeks within an owner's (property, ordinal, meta) range, inclusive on the first call. */
struct store_pmeta {
    uint64_t prop, ordinal, meta;
    bool after, lob;
    uint32_t len;
    uint8_t bytes[FMT_INLINE_VALUE_MAX + 1];
};
[[nodiscard]] cn_status store_pmeta_next(struct txn *txn, const struct store_owner *owner, struct store_pmeta *row);
/* Writes to KS_PMETA a Gremlin multi-property value (ordinal >= 1, meta 0), or the meta-property meta of the value at
 * ordinal, together with the record key of the owner, unchanged (06-model.md). CN_ERR_ENTITY_NOT_FOUND for an owner
 * that the writer does not see. A LOB_REF value needs the statement state, as in store_put. */
[[nodiscard]] cn_status store_pmeta_put(struct txn *txn, struct store_wstate *wst, struct sch_wait_desc *wait,
                                        const struct store_owner *owner, uint64_t prop, uint64_t ordinal, uint64_t meta,
                                        const val_ref *value);
[[nodiscard]] cn_status store_pmeta_del(struct txn *txn, struct store_wstate *wst, struct sch_wait_desc *wait,
                                        const struct store_owner *owner, uint64_t prop, uint64_t ordinal,
                                        uint64_t meta);
/* MERGE_SUM keyspaces. */
[[nodiscard]] cn_status store_add(struct txn *txn, struct store_wstate *wst, struct sch_wait_desc *wait,
                                  cn_slice logical_key, int64_t delta);
/* Whether the catalog entry of the graph has a version committed after the snapshot of the transaction, at the latest
 * committed state. */
[[nodiscard]] cn_status store_graph_changed(struct txn *txn, uint64_t graph, bool *changed);
/* The declared constraints and indexes of a graph at the snapshot, resumable from the cursor alone. */
struct store_cat_cursor {
    uint64_t graph;
    uint64_t next_id;
    uint8_t kind;
    bool done;
    uint8_t pad[6];
};
void store_constraints_open(struct txn *txn, uint64_t graph, struct store_cat_cursor *cur);
/* CN_EOF after the last. */
[[nodiscard]] cn_status store_constraints_next(struct txn *txn, struct store_cat_cursor *cur, struct cat_entry *out);

/* low and high are logical keys, for the range [low, high); an empty high is the end of the range of the base tree.
 * index is 0 outside index keyspaces. Takes one slab of ctx's account until store_iter_close. pred may be null and is
 * otherwise borrowed until the close. It only lets the iterator pass over base leaves whose zone maps refuse it, so the
 * caller still filters the rows. */
[[nodiscard]] cn_status store_iter_open(struct store_iter *iter, struct txn *txn, const struct run_ctx *ctx,
                                        uint16_t keyspace, uint64_t graph, uint64_t index, cn_slice low, cn_slice high,
                                        const struct bt_pred *pred);
/* Consumes a node or label scan. Raises last to the greatest physical id under prefix, including tombstones. */
[[nodiscard]] cn_status store_iter_node_end(struct store_iter *iter, cn_slice prefix, uint64_t *last);
/* Another range [low, high) of the open iterator's keyspace, graph and index, within the turn that opened it: the rows
 * a close and store_iter_open would give, read from the iterator's place when the range lies in the base leaf it is on.
 */
[[nodiscard]] cn_status store_iter_range(struct store_iter *iter, cn_slice low, cn_slice high);
/* Packed keyspaces; CN_EOF after the last row. Values follow fmt_value_ref, including scalar encodings. The iterator
 * owns the bodies until its next call. With numbers, a run of base rows fills only the last column, the owner; the
 * others are those of the range itself. */
[[nodiscard]] cn_status store_iter_next_column(struct store_iter *iter, struct fmt_block *out,
                                               struct fmt_numbers *numbers);
static inline cn_status store_iter_next_block(struct store_iter *iter, struct fmt_block *out)
{
    return store_iter_next_column(iter, out, nullptr);
}
/* All keyspaces. A packed row's value is other columns (u64 LE) followed by its value. CN_EOF at last row. After
 * CN_ERR_NO_FRAME, the next call goes on past the last row given. */
[[nodiscard]] cn_status store_iter_next_rows(struct store_iter *iter, const struct store_rows **out);
/* Releases the pins and the slab; safe on a zeroed iterator. */
void store_iter_close(struct store_iter *iter);
/* The number of rows that store_iter_next_block copied from base blocks a column at a time, bypassing the per-row
 * merge; for tests. */
uint64_t store_iter_block_rows(const struct store_iter *iter);
/* A base tree of one keyspace built from sorted rows, with pages written once under the staging owner of the
 * transaction. */
struct store_tree_build {
    alignas(8) uint8_t opaque[STORE_BUILD_BYTES];
};
void store_tree_emit(struct store_tree_build *builder, void (*emit)(void *, const struct fmt_inner_cell *), void *ctx);
cn_status store_tree_child(struct store_tree_build *builder, struct sch_wait_desc *wait, struct fmt_inner_cell cell);
/* A built tree: KS_TREEDIR row store_tree_publish. */
struct store_tree_ref {
    uint16_t keyspace;
    uint8_t pad[6];
    uint64_t graph, sub_id;
    struct fmt_tree_ref ref;
};
/* sub_id is the index of a 0x04xx keyspace, else 0. Needs the statement state (store_stmt_open), whose run_ctx holds
 * the slabs of the builder. One staging owner per transaction holds every tree that it builds. */
[[nodiscard]] cn_status store_tree_build_open(struct txn *txn, uint16_t keyspace, uint64_t graph, uint64_t sub_id,
                                              struct store_tree_build *builder);
/* Takes logical keys in strictly ascending order. With value_is_lob, the value is the lob_loc of a temp large value
 * (after the other columns of a packed keyspace), which is copied under the build. CN_WAIT while a freeze is pending:
 * wait on wait and call again with the same row. */
[[nodiscard]] cn_status store_tree_build_add(struct store_tree_build *builder, struct sch_wait_desc *wait, cn_slice key,
                                             cn_slice value, bool value_is_lob);
/* CN_WAIT while a freeze is pending: wait on wait and call again. */
[[nodiscard]] cn_status store_tree_build_end(struct store_tree_build *builder, struct sch_wait_desc *wait,
                                             struct store_tree_ref *out);
/* Safe on a zeroed, half-built or ended builder. A build that has not ended gives back every page that it staged, and
 * the other trees of the transaction stay. CN_WAIT while a freeze is pending: wait on wait and call again. */
[[nodiscard]] cn_status store_tree_build_abort(struct store_tree_build *builder, struct sch_wait_desc *wait);
/* Records refs[0..n) for the caller's commit through txn_publish_set, so the commit takes the checkpoint path and
 * installs them with the publication of the owner. refs is copied. */
[[nodiscard]] cn_status store_tree_publish(struct txn *txn, const struct store_tree_ref *refs, uint64_t n);
/* The value of a large row (value_is_lob) is its fmt_lob. This binds it to the database file for lob_read, valid as
 * long as the view of the transaction. CN_ERR_CORRUPT_PAGE when value is not a fmt_lob. */
[[nodiscard]] cn_status store_row_lob(const struct txn *txn, cn_slice value, lob_loc *out);
/* A stored value: a large one by its reference, any other decoded, its bytes borrowed from value. */
[[nodiscard]] static inline cn_status store_row_value(const struct txn *txn, cn_slice value, bool is_lob, val_ref *out)
{
    if (is_lob) {
        lob_loc loc;
        CN_TRY(store_row_lob(txn, value, &loc));
        *out = (val_ref){.tag = FMT_TAG_LOB_REF};
        memcpy(out->u.raw, &loc, sizeof loc);
        return CN_OK;
    }
    base_cursor cur = {value.ptr, value.ptr + value.len};
    return val_decode(&cur, out) && cur.p == cur.end ? CN_OK : CN_ERR_CORRUPT_PAGE;
}

/* The id of a name at the latest committed state, without interning; *found is false when it is absent. */
[[nodiscard]] cn_status store_name_find(struct txn *txn, uint8_t kind, const struct base_src *name, bool *found,
                                        uint64_t *id);
/* Point read (engine worker; uses its decode scratch slab within the call). CN_ERR_ENTITY_NOT_FOUND when no version is
 * visible. */
[[nodiscard]] cn_status store_catalog_get(struct txn *txn, uint8_t kind, uint64_t id, struct cat_entry *out);
/* The whole stored value of the descriptor, for bodies larger than that of cat_entry: the KS_CATALOG value encoding (a
 * bytes value of state u8 and body) or, with *is_lob, its large-value reference. Point read as above;
 * CN_ERR_ENTITY_NOT_FOUND, and CN_ERR_ARGUMENT when cap is below FMT_INLINE_VALUE_MAX + 1. Not cached. */
[[nodiscard]] cn_status store_catalog_read(struct txn *txn, uint8_t kind, uint64_t id, uint8_t *val, uint32_t cap,
                                           uint32_t *len, bool *is_lob);
/* Point read (engine worker; uses its decode scratch slab within the call); 0 when the key has no row. */
[[nodiscard]] cn_status store_stat_read(struct txn *txn, uint64_t graph, uint8_t stat, const uint64_t subject[3],
                                        int64_t *value);
/* store_stat_read for a value that chooses how to run and never what is answered: a serializable transaction does not
 * record it as read. */
[[nodiscard]] cn_status store_stat_estimate(struct txn *txn, uint64_t graph, uint8_t stat, const uint64_t subject[3],
                                            int64_t *value);
/* The labels of an element (for a relationship, its type) and its properties at the view of the transaction, streamed
 * with one call each. A callback error stops the walk and is returned. CN_ERR_ENTITY_NOT_FOUND when the element is not
 * visible. */
[[nodiscard]] cn_status store_element_labels(struct txn *txn, const struct store_owner *owner,
                                             cn_status (*label)(void *ctx, uint64_t label), void *ctx);
/* Whether the node has the label at the view of the transaction. It takes one read of KS_LABEL when the node has it.
 * When it does not, the record of the node is read too, which tells a node without the label from
 * CN_ERR_ENTITY_NOT_FOUND. */
[[nodiscard]] cn_status store_node_has_label(struct txn *txn, uint64_t graph, uint64_t node, uint64_t label, bool *has);
[[nodiscard]] cn_status
store_element_props(struct txn *txn, const struct store_owner *owner,
                    cn_status (*prop)(void *ctx, uint64_t prop, cn_slice value_enc, bool is_lob), void *ctx);
/* One property of an element, read at its own key. val takes at most FMT_INLINE_VALUE_MAX + 1 bytes, and found is false
 * when the element has no such property. An absent property costs a second read, of the element, which gives
 * CN_ERR_ENTITY_NOT_FOUND when it is not visible. */
[[nodiscard]] cn_status store_element_prop(struct txn *txn, const struct store_owner *owner, uint64_t prop,
                                           uint8_t *val, uint32_t *len, bool *is_lob, bool *found);
/* Point read (engine worker; uses its decode scratch slab within the call). The shape is that of the base tree; zero
 * when there is none. */
[[nodiscard]] cn_status store_tree_shape(struct txn *txn, uint16_t keyspace, uint64_t graph, uint64_t index,
                                         struct store_shape *out);

/* The drain, trim or purge state of a background task between its steps, zeroed before the first. A step takes 4 slabs
 * of ctx's grant, and more while it builds or frees. It holds the maintenance claim of the base tree to its end, and
 * returns CN_WAIT with wait armed: call again with the same task. CN_ERR_BUSY: another step holds the tree, so try
 * later. */
enum : uint32_t { STORE_MAINT_BYTES = 2560 };
struct store_maint {
    alignas(8) uint8_t opaque[STORE_MAINT_BYTES];
};
/* One step: a trim step while a KS_DRAIN row is left, otherwise one drain step (05-tree.md, Drain). The drain takes the
 * next base tree whose delta holds a version committed at or below the merge horizon, from where the last step stopped.
 * Sets and clears the begin gate. CN_EOF once a pass over the delta has found nothing to fold. */
[[nodiscard]] cn_status store_drain_step(struct store *store, const struct run_ctx *ctx, struct store_maint *maint,
                                         struct sch_wait_desc *wait);
/* One trim step (64 delta leaves) of the first KS_DRAIN row, which is deleted together with the last entries of its
 * range. CN_EOF when no row is left. */
[[nodiscard]] cn_status store_trim_step(struct store *store, const struct run_ctx *ctx, struct store_maint *maint,
                                        struct sch_wait_desc *wait);
/* One purge step: search next instance of graph whose DROPPED row was committed below the merge horizon, then next tree
 * of an index that no catalog entry names; otherwise delete 64 delta leaves or 64 pages of the one being purged; CN_EOF
 * if nothing is left. */
[[nodiscard]] cn_status store_purge_step(struct store *store, const struct run_ctx *ctx, struct store_maint *maint,
                                         struct sch_wait_desc *wait);
/* The bytes of the live delta and its cap, max(4 MiB, 1% of the file) (05-tree.md). Above the cap, the engine keeps a
 * drain task ready. Any thread. */
void store_delta_size(struct store *store, uint64_t *bytes, uint64_t *cap);
/* Ends a task that a step left in CN_WAIT: its slabs, transaction and claim go back, and its staged pages stay with
 * their unpublished owner for the reclaim at the next open. Safe on any task. */
void store_maint_drop(struct store_maint *maint);
/* At checkpoint installation, with writers fenced and readers frozen. */
[[nodiscard]] cn_status store_rebuild_trim(struct txn *txn);

enum : uint8_t {
    STORE_CHECK_ORDER = 1,
    STORE_CHECK_CORRUPT,
    STORE_CHECK_STAT,
    STORE_CHECK_TWIN,
    STORE_CHECK_DUPLICATE,
    STORE_CHECK_MISSING,
    STORE_CHECK_BOUND,
    STORE_CHECK_COUNT,
    STORE_CHECK_PAGE_COUNT,
    STORE_CHECK_UNALLOCATED,
    STORE_CHECK_UNREACHED,
    STORE_CHECK_INEXACT,
};
struct store_check_problem {
    uint8_t kind;
    uint8_t stat;
    uint16_t keyspace;
    cn_status status;
    uint64_t graph;
    uint64_t subject;
    int64_t expected, found;
    cn_slice key;
    bool page; /* a page check's problem: subject is the page */
};
typedef cn_status store_check_sink_fn(void *ctx, const struct store_check_problem *problem);
enum : uint32_t { STORE_CHECK_BYTES = 8192 };
struct store_check {
    alignas(8) uint8_t opaque[STORE_CHECK_BYTES];
};
/* One walk of the model checks of the graph, resumable: the caller zeroes check before the first call and calls again
 * with the same check until *done. A call takes at most rows records and then returns CN_OK with *done false. A sink
 * that returns CN_PENDING (having taken the problem) makes the call return CN_PENDING with *done false. iters: two
 * store iterators that the caller provides, opened and closed only inside each call. The walk parks its sorter between
 * calls, so it holds no slab while the caller waits. */
[[nodiscard]] cn_status store_check_graph(struct txn *txn, const struct run_ctx *ctx, uint64_t graph, uint32_t rows,
                                          struct store_check *check, struct store_iter *iters,
                                          store_check_sink_fn *sink, void *sink_ctx, bool *done);

/* The page check of the whole database at txn's snapshot (store_check_pages.c, CN_CHECK_PAGES). The contract is that of
 * store_check_graph, except that the state is a slab of ctx's account, taken by the first call and given back when the
 * walk ends or fails. The subject of a problem is the page, and keyspace is the tag of the tree. Zeroed before the
 * first call. */
struct store_check_pages {
    mem_slab slab;
};
[[nodiscard]] cn_status store_check_pages(struct txn *txn, const struct run_ctx *ctx, uint32_t rows,
                                          struct store_check_pages *check, store_check_sink_fn *sink, void *sink_ctx,
                                          bool *done);
/* The smallest graph at or above from that the catalog of the snapshot lists (a KS_GRAPHS row or tree), for the model
 * checks of every graph; *found is false past the last one. */
[[nodiscard]] cn_status store_check_next_graph(struct txn *txn, uint64_t from, uint64_t *graph, bool *found);
/* The finding kinds of the model checks added after the page checks (store_check.c). */
enum : uint8_t {
    STORE_CHECK_ENTRY_MISSING = STORE_CHECK_INEXACT + 1,
    STORE_CHECK_ENTRY_EXTRA,
    STORE_CHECK_UNIQUE,
    STORE_CHECK_QUAD,
    STORE_CHECK_TERM,
    STORE_CHECK_NAME,
};

#endif
