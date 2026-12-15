/* Layer 9: the graph model over keyspaces: catalog, statistics, the merged stream of base and delta, graph writes and
 * the maintenance claims of drain, trim and purge. Engine workers, inside a transaction, unless stated. */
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
/* A graph descriptor's body length, and its options bits. */
enum : uint32_t { STORE_GRAPH_DESC_BYTES = 25 };
/* The account name interning opens at store_open, part of the minimum limit. */
enum : uint32_t { STORE_INTERN_SLABS = 3 };
/* The descriptor's model byte. A name created by store_graph_create or store_graph_replace is LPG. */
enum : uint8_t { STORE_MODEL_LPG = 1, STORE_MODEL_RDF = 2 };
enum : uint64_t { STORE_GRAPH_INDEX = 1u << 0 };
enum : uint8_t { CAT_GRAPH = 1, CAT_CONSTRAINT, CAT_INDEX, CAT_FT_INDEX, CAT_VEC_INDEX, CAT_PROCEDURE, CAT_SETTING };
enum : uint32_t { STORE_ROWS_MAX = 128, STORE_ITER_BYTES = 10240, STORE_WSTATE_BYTES = 256, STORE_BUILD_BYTES = 512 };

/* kind FMT_TAG_NODE: node; FMT_TAG_RELATIONSHIP: node is the source, then type, dst and rel_id. */
struct store_owner {
    uint8_t kind;
    uint8_t pad[7];
    uint64_t graph, node, type, dst, rel_id;
};
static_assert(sizeof(struct store_owner) == 48);

/* One descriptor as of one catalog version; body holds len bytes, the rest zero. The catalog row is an inline value:
 * its state byte and a body of at most CAT_BODY_BYTES. */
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

/* Slotted keyspaces: visible rows as logical keys and value encodings without the delta flag, in the iterator's slab
 * until its next call. A MERGE_SUM row's value is the integer encoding of its sum. */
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

/* One per writing operator, zeroed before each change. A call that returns CN_WAIT armed wait and keeps in wst which
 * redo records it appended and which installs it made; the caller calls again with the same arguments and wst. */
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
    CAT_CONSTRAINT_TYPE,
    CAT_CONSTRAINT_ENDPOINT,
    CAT_CONSTRAINT_FOREIGN_KEY
};
enum : uint32_t { CAT_PROPS_MAX = 8 };
struct cat_index {
    uint64_t id, graph;
    uint64_t label;     /* a label id on nodes, a relationship type id on relationships */
    uint64_t key_index; /* the index component of its KS_KEY or KS_FT_* entries, new at each creation; 0 when it keeps none */
    uint64_t props[CAT_PROPS_MAX];
    cn_slice spec; /* kind-specific bytes (fts_tok_spec, vec_spec), borrowed from the cat_entry */
    uint8_t index_kind, element, n_props;
    uint8_t pad[5];
};
struct cat_constraint {
    uint64_t id, graph, label, key_index;
    uint64_t props[CAT_PROPS_MAX];
    cn_slice
        spec; /* TYPE: the value tag; ENDPOINT: source and target label ids; FOREIGN_KEY: the parent constraint id */
    uint8_t kind, element, n_props;
    bool unique;
    uint8_t pad[4];
};
/* CN_ERR_CORRUPT_PAGE for a body that breaks the layout; out->spec borrows entry. */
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
/* Before workers start: the table of one index kind. */
[[nodiscard]] cn_status store_index_ops_set(uint8_t index_kind, const struct store_index_ops *ops);
/* The operator that opens a writing statement, before its first store write: the statement's state, a slab of ctx's
 * account, through which writes report a constraint by name in ctx->error. store_index_register opens it too. */
[[nodiscard]] cn_status store_stmt_open(struct txn *txn, const struct run_ctx *ctx);
/* The operator that opens a writing statement, for each index its writes may cover: the statement's state takes one
 * entry, in a slab of ctx's account at the first call; CN_ERR_MEMORY_LIMIT past STORE_STMT_INDEXES. Registering
 * the same id and kind after a park replaces the borrowed pointer and keeps the maintenance state. */
[[nodiscard]] cn_status store_index_register(struct txn *txn, const struct run_ctx *ctx, uint8_t index_kind,
                                             const struct cat_index *index);
/* The element whose @id is id, kind FMT_TAG_NODE or FMT_TAG_RELATIONSHIP, at the snapshot (Gremlin g.V(id), imports
 * that keep ids); found false when none. Engine worker. */
[[nodiscard]] cn_status store_userid_find(struct txn *txn, uint64_t graph, uint8_t kind, const val_ref *id, bool *found,
                                          struct store_owner *out);
/* exec, in the end-of-statement checks after the deleted-node check (07-mvcc.md): every foreign-key group the
 * statement touched holds no visible child without a visible parent (NO ACTION). CN_ERR_CONSTRAINT names the foreign
 * key in the statement's run_ctx error; temp-file errors pass through. */
[[nodiscard]] cn_status store_stmt_check(struct txn *txn);
/* exec, at every Eager barrier and before the statement ends: each registered index's flush_step until done, with
 * ctx and its cat_index; CN_WAIT with wait armed and the place kept in wst. */
[[nodiscard]] cn_status store_index_flush(struct txn *txn, struct store_wstate *wst, struct sch_wait_desc *wait,
                                          const struct run_ctx *ctx);

/* txn_env.stmt_clear: drops a statement's index-maintenance state. Never fails or waits. */
void store_stmt_clear(void *store, void *state);

/* Any thread, an engine worker included, after txn_mgr_open; the caller stores the result in its txn_env's store
 * field. claim_slots is the number of background task slots; cat_entries a power of two; hash_key the database's key
 * for cut keys, the root's random db_id. MEM_ACC_FIXED. */
[[nodiscard]] cn_status store_open(mem_runtime *runtime, struct txn_mgr *mgr,
                                   const uint8_t hash_key[FMT_KEY_HASH_BYTES], uint32_t claim_slots,
                                   uint32_t cat_entries, struct store **out);
/* Host thread, once after store_open and before the first statement: starts the interning task. CN_ERR_MISUSE on a
 * second call. */
[[nodiscard]] cn_status store_start(struct store *store);
/* After every statement ended. A started store is closed on the host thread, which parks until its interning task
 * ends; a store never started closes on any thread. */
void store_close(struct store *store);
uint64_t store_fixed_bytes(uint32_t claim_slots, uint32_t cat_entries);

[[nodiscard]] cn_status store_graph_resolve(struct txn *txn, const struct base_src *name, uint64_t *graph);
/* The graph named "default" at the snapshot: its instance and catalog id. CN_ERR_ENTITY_NOT_FOUND when the name is
 * gone. */
[[nodiscard]] cn_status store_graph_default(struct txn *txn, uint64_t *instance, uint64_t *catalog_id);
/* ckpt_create, inside its system transaction, on an engine worker: the default graph's name ("default"), its
 * descriptor and the KS_GRAPHS(instance, 0) row; CN_ERR_ARGUMENT when the name exists. Instance 1 is reserved for it,
 * so every instance allocator starts at 2. Resumes like a change. */
[[nodiscard]] cn_status store_graph_create(struct txn *sys, struct store_wstate *wst, struct sch_wait_desc *wait,
                                           const struct base_src *name, uint64_t instance);
/* Points the graph name at instance new_graph, creating the name and its descriptor when missing; new_graph 0 drops
 * the name. Resumes like a change. */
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
/* Remove eligible incident groups and, when complete is set on return, their target nodes. */
[[nodiscard]] cn_status store_detach_edges(struct txn *txn, struct store_wstate *wst, struct sch_wait_desc *wait,
                                           uint64_t graph, struct store_detach *group, uint32_t nodes);
struct store_update {
    uint64_t node;
    val_ref value;
};
/* Sorted node IDs. CN_EOF if any value needs a scalar read. */
[[nodiscard]] cn_status store_update_existing(struct txn *txn, uint64_t graph, uint64_t prop,
                                              struct store_update *rows, uint32_t n, bool read);
typedef cn_status store_update_fn(void *arg, struct store_update *rows, uint32_t n);
/* Sorted distinct node ids. Optional transform runs on visible numeric values before any installs.
 * CN_EOF requires scalar maintenance. The caller retains the transformed rows across waits. */
[[nodiscard]] cn_status store_prop_updates(struct txn *txn, struct store_wstate *wst, struct sch_wait_desc *wait,
                                           uint64_t graph, uint64_t prop, struct store_update *rows, uint32_t n,
                                           store_update_fn *transform, void *arg);
/* Only a missing value deletes. A Gremlin property can hold a null. */
[[nodiscard]] cn_status store_prop_put(struct txn *txn, struct store_wstate *wst, struct sch_wait_desc *wait,
                                       const struct store_owner *owner, uint64_t prop, const val_ref *value);
static inline cn_status store_prop_set(struct txn *txn, struct store_wstate *wst, struct sch_wait_desc *wait,
                                       const struct store_owner *owner, uint64_t prop, const val_ref *value)
{
    return store_prop_put(txn, wst, wait, owner, prop, value != nullptr && value->tag == FMT_TAG_NULL ? nullptr : value);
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
/* kind: FMT_NAME_LABEL to FMT_NAME_GRAPH or FMT_NAME_SCHEMA in KS_NAMES (graph 0, a string entry); 0 in KS_TERM2ID
 * (any term; an inline one returns its inline id) and KS_FT_TERM (strings, CN_ERR_TYPE otherwise); index: the
 * KS_FT_TERM index, else 0. Every missing entry queued at once; one CN_WAIT until their system transaction is
 * acknowledged. Names and terms of any length, a large value (LOB_REF) included. Needs the statement state of
 * store_stmt_open, whose end cancels a request still queued: CN_ERR_ARGUMENT without it. */
[[nodiscard]] cn_status store_intern_n(struct txn *txn, struct store_wstate *wst, struct sch_wait_desc *wait,
                                       uint16_t dict_keyspace, uint8_t kind, uint64_t graph, uint64_t index,
                                       const val_ref *entries, uint32_t n, uint64_t *ids);
/* The same for n entries read through entry(ctx, idx, &val); each id is given to id(ctx, idx, id), new ids in
 * submission order. */
[[nodiscard]] cn_status store_intern_each(struct txn *txn, struct store_wstate *wst, struct sch_wait_desc *wait,
                                          uint16_t dict_keyspace, uint8_t kind, uint64_t graph, uint64_t index,
                                          uint64_t n, cn_status (*entry)(void *ctx, uint64_t idx, val_ref *val),
                                          cn_status (*id)(void *ctx, uint64_t idx, uint64_t id), void *ctx);
/* The id of the label set or property set (kind FMT_NAME_LABEL_SET or FMT_NAME_PROP_SET) of n strictly ascending ids,
 * interned like store_intern_n; CN_ERR_ARGUMENT for ids out of order. */
[[nodiscard]] cn_status store_intern_set(struct txn *txn, struct store_wstate *wst, struct sch_wait_desc *wait,
                                         uint8_t kind, const uint64_t *ids, uint32_t n, uint64_t *set_id);
/* The same for a set of any size, its ids read by position through id_at(ctx, idx, &id), each possibly more than once;
 * an error of id_at ends the call. */
typedef cn_status store_id_fn(void *ctx, uint64_t idx, uint64_t *id);
[[nodiscard]] cn_status store_intern_set_each(struct txn *txn, struct store_wstate *wst, struct sch_wait_desc *wait,
                                              uint8_t kind, uint64_t n, store_id_fn *id_at, void *ctx,
                                              uint64_t *set_id);
/* The KS_KEY range [low, high) of an equality probe on index's tuple values[0..n), each bound at most FMT_KEY_MAX
 * bytes: the tuple's value component as store writes it, cut past 400 bytes with the database's hash, so a cut range
 * also holds other tuples with the same cut and the caller compares the full values. CN_ERR_ARGUMENT for n of 0 or past
 * CAT_PROPS_MAX. */
[[nodiscard]] cn_status store_index_range(const struct txn *txn, uint64_t graph, uint64_t index, const val_ref *values,
                                          uint32_t n, uint8_t *low, uint32_t *low_len, uint8_t *high,
                                          uint32_t *high_len);
/* owner's KS_KEY entry in key_index for props[0..n_props): the logical key as store writes it, at most FMT_KEY_MAX
 * bytes into key, from the owner's values at the transaction's view; present false when it lacks one of them, cut when
 * the value component is cut. CN_ERR_ARGUMENT for n_props of 0 or past CAT_PROPS_MAX. */
[[nodiscard]] cn_status store_key_entry(struct txn *txn, uint64_t key_index, const uint64_t *props, uint32_t n_props,
                                        const struct store_owner *owner, uint8_t *key, uint32_t *len, bool *present,
                                        bool *cut);
/* Whether two owners hold equal tuples of props[0..n_props) at the transaction's view, as a uniqueness check compares
 * them under a cut key; needs the statement state. */
[[nodiscard]] cn_status store_key_same(struct txn *txn, const uint64_t *props, uint32_t n_props,
                                       const struct store_owner *first, const struct store_owner *second, bool *same);
/* A term's id in graph's KS_TERM2ID at the latest committed state, or its inline id; no interning. */
[[nodiscard]] cn_status store_term_find(struct txn *txn, uint64_t graph, const val_ref *term, bool *found,
                                        uint64_t *id);
/* A full-text term's id in KS_FT_TERM of graph's index at the latest committed state; no interning. CN_ERR_TYPE for a
 * term that is not a string. */
[[nodiscard]] cn_status store_ft_term_find(struct txn *txn, uint64_t graph, uint64_t index, const val_ref *term,
                                           bool *found, uint64_t *id);
/* The term of id, written to out: decoded from an inline id, else read from KS_ID2TERM; CN_ERR_ENTITY_NOT_FOUND. */
[[nodiscard]] cn_status store_term_get(struct txn *txn, uint64_t graph, uint64_t id, struct val_sink *out);
/* The same term as a value: an inline one borrows buf (FMT_INLINE_VALUE_MAX + 1 bytes), a longer one is the LOB_REF of
 * its database large value, valid while the transaction's view is. */
[[nodiscard]] cn_status store_term_value(struct txn *txn, uint64_t graph, uint64_t id, uint8_t *buf, val_ref *out);
/* The text of the label, type or property name id at the transaction's view, any length; CN_ERR_ENTITY_NOT_FOUND for an
 * unknown id, CN_ERR_ARGUMENT for a set kind. */
[[nodiscard]] cn_status store_name_get(struct txn *txn, uint8_t kind, uint64_t id, struct val_sink *out);
/* The generic installs of the index keyspaces. store_put stores a value encoding, a LOB_REF past the inline limit
 * as a database large value (CN_ERR_MISUSE without the statement state); store_put_raw stores the bytes a keyspace
 * whose 04-format.md value is a fixed layout keeps (KS_FT_OWNER's doc u64, KS_FT_POST, KS_FT_DOC), 1 to
 * FMT_INLINE_VALUE_MAX bytes. */
[[nodiscard]] cn_status store_put(struct txn *txn, struct store_wstate *wst, struct sch_wait_desc *wait,
                                  cn_slice logical_key, const val_ref *value);
[[nodiscard]] cn_status store_put_raw(struct txn *txn, struct store_wstate *wst, struct sch_wait_desc *wait,
                                      cn_slice logical_key, cn_slice bytes);
[[nodiscard]] cn_status store_del(struct txn *txn, struct store_wstate *wst, struct sch_wait_desc *wait,
                                  cn_slice logical_key);
/* Seek within an owner's (property, ordinal, meta) range, inclusive on the first call. */
struct store_pmeta {
    uint64_t prop, ordinal, meta;
    bool after, lob;
    uint32_t len;
    uint8_t bytes[FMT_INLINE_VALUE_MAX + 1];
};
[[nodiscard]] cn_status store_pmeta_next(struct txn *txn, const struct store_owner *owner, struct store_pmeta *row);
/* A Gremlin multi-property value (ordinal >= 1, meta 0) or meta-property meta of the value at ordinal, KS_PMETA,
 * written together with the owner's record key unchanged (06-model.md); CN_ERR_ENTITY_NOT_FOUND for an owner the
 * writer does not see. A LOB_REF value needs the statement state, as store_put. */
[[nodiscard]] cn_status store_pmeta_put(struct txn *txn, struct store_wstate *wst, struct sch_wait_desc *wait,
                                        const struct store_owner *owner, uint64_t prop, uint64_t ordinal, uint64_t meta,
                                        const val_ref *value);
[[nodiscard]] cn_status store_pmeta_del(struct txn *txn, struct store_wstate *wst, struct sch_wait_desc *wait,
                                        const struct store_owner *owner, uint64_t prop, uint64_t ordinal,
                                        uint64_t meta);
/* MERGE_SUM keyspaces. */
[[nodiscard]] cn_status store_add(struct txn *txn, struct store_wstate *wst, struct sch_wait_desc *wait,
                                  cn_slice logical_key, int64_t delta);
/* Per-row rules only, from the after-image; never reads other rows. CN_ERR_CONSTRAINT names the constraint in err:
 * CN_DIAG_OTHER, its catalog id in decimal. */
[[nodiscard]] cn_status store_check_row(struct txn *txn, const struct store_owner *owner,
                                        const struct base_src *after_image, struct base_error *err);
/* Whether the graph's catalog entry has a version committed after the transaction's snapshot, at the latest committed
 * state. */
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

/* low and high: logical keys, [low, high), high empty for the end of the base tree's range; index 0 outside index
 * keyspaces. One slab of ctx's account until store_iter_close. pred may be null, else borrowed until the close: it only
 * lets the iterator pass over base leaves whose zone maps refuse it, so the caller still filters the rows. */
[[nodiscard]] cn_status store_iter_open(struct store_iter *iter, struct txn *txn, const struct run_ctx *ctx,
                                        uint16_t keyspace, uint64_t graph, uint64_t index, cn_slice low, cn_slice high,
                                        const struct bt_pred *pred);
/* Consumes a node or label scan. Raises last to the greatest physical id under prefix, including tombstones. */
[[nodiscard]] cn_status store_iter_node_end(struct store_iter *iter, cn_slice prefix, uint64_t *last);
/* Another range [low, high) of the open iterator's keyspace, graph and index, within the turn that opened it: the rows
 * a close and store_iter_open would give, read from the iterator's place when the range lies in the base leaf it is on.
 */
[[nodiscard]] cn_status store_iter_range(struct store_iter *iter, cn_slice low, cn_slice high);
/* Packed keyspaces; CN_EOF after the last row. Values follow fmt_value_ref, including scalar encodings.
 * The iterator owns the bodies until its next call. With numbers, a run of base rows fills only the last column, the
 * owner: the others are the range's own. */
[[nodiscard]] cn_status store_iter_next_column(struct store_iter *iter, struct fmt_block *out, struct fmt_numbers *numbers);
static inline cn_status store_iter_next_block(struct store_iter *iter, struct fmt_block *out)
{
    return store_iter_next_column(iter, out, nullptr);
}
/* Every keyspace; a packed row's value is its other columns (u64 LE) then its value. CN_EOF after the last row. */
[[nodiscard]] cn_status store_iter_next_rows(struct store_iter *iter, const struct store_rows **out);
/* Releases pins and the slab; safe on a zeroed iterator. */
void store_iter_close(struct store_iter *iter);
/* The rows store_iter_next_block copied from base blocks a column at a time, past the per-row merge; for tests. */
uint64_t store_iter_block_rows(const struct store_iter *iter);
/* A base tree of one keyspace built from sorted rows, pages written once under the transaction's staging owner. */
struct store_tree_build {
    alignas(8) uint8_t opaque[STORE_BUILD_BYTES];
};
void store_tree_emit(struct store_tree_build *builder, void (*emit)(void *, const struct fmt_inner_cell *), void *ctx);
cn_status store_tree_child(struct store_tree_build *builder, struct sch_wait_desc *wait, struct fmt_inner_cell cell);
/* A built tree: the KS_TREEDIR row store_tree_publish installs. */
struct store_tree_ref {
    uint16_t keyspace;
    uint8_t pad[6];
    uint64_t graph, sub_id;
    struct fmt_tree_ref ref;
};
/* sub_id is the index of a 0x04xx keyspace, else 0. Needs the statement state (store_stmt_open), whose run_ctx holds
 * the builder's slabs; one staging owner per transaction holds every tree it builds. */
[[nodiscard]] cn_status store_tree_build_open(struct txn *txn, uint16_t keyspace, uint64_t graph, uint64_t sub_id,
                                              struct store_tree_build *builder);
/* Logical keys in strictly ascending order. With value_is_lob the value is a temp large value's lob_loc (after a packed
 * keyspace's other columns), copied under the build. CN_WAIT while a freeze is pending: wait on wait and call again
 * with the same row. */
[[nodiscard]] cn_status store_tree_build_add(struct store_tree_build *builder, struct sch_wait_desc *wait, cn_slice key,
                                             cn_slice value, bool value_is_lob);
/* CN_WAIT while a freeze is pending: wait on wait and call again. */
[[nodiscard]] cn_status store_tree_build_end(struct store_tree_build *builder, struct sch_wait_desc *wait,
                                             struct store_tree_ref *out);
/* Safe on a zeroed, half-built or ended builder: a build not ended gives back every page it staged, and the
 * transaction's other trees stay. CN_WAIT while a freeze is pending: wait on wait and call again. */
[[nodiscard]] cn_status store_tree_build_abort(struct store_tree_build *builder, struct sch_wait_desc *wait);
/* Records refs[0..n) for the caller's commit through txn_publish_set, so the commit takes the checkpoint path and
 * installs them with the owner's publication; refs is copied. */
[[nodiscard]] cn_status store_tree_publish(struct txn *txn, const struct store_tree_ref *refs, uint64_t n);
/* A large row's value (value_is_lob) is its fmt_lob; this binds it to the database file for lob_read, valid while the
 * transaction's view is. CN_ERR_CORRUPT_PAGE when value is no fmt_lob. */
[[nodiscard]] cn_status store_row_lob(const struct txn *txn, cn_slice value, lob_loc *out);

/* A name's id at the latest committed state, without interning; *found false when absent. */
[[nodiscard]] cn_status store_name_find(struct txn *txn, uint8_t kind, const struct base_src *name, bool *found,
                                        uint64_t *id);
/* Point read (engine worker; uses its decode scratch slab within the call). CN_ERR_ENTITY_NOT_FOUND when no version is
 * visible. */
[[nodiscard]] cn_status store_catalog_get(struct txn *txn, uint8_t kind, uint64_t id, struct cat_entry *out);
/* The descriptor's whole stored value, for bodies past cat_entry's: the KS_CATALOG value encoding (a bytes value of
 * state u8 and body), or with *is_lob its large-value reference. Point read as above; CN_ERR_ENTITY_NOT_FOUND, and
 * CN_ERR_ARGUMENT when cap is below FMT_INLINE_VALUE_MAX + 1. Not cached. */
[[nodiscard]] cn_status store_catalog_read(struct txn *txn, uint8_t kind, uint64_t id, uint8_t *val, uint32_t cap,
                                           uint32_t *len, bool *is_lob);
/* Point read (engine worker; uses its decode scratch slab within the call); 0 when the key has no row. */
[[nodiscard]] cn_status store_stat_read(struct txn *txn, uint64_t graph, uint8_t stat, const uint64_t subject[3],
                                        int64_t *value);
/* An element's labels (a relationship: its type) and its properties at the transaction's view, one call each, streamed:
 * a callback error stops the walk and is returned. CN_ERR_ENTITY_NOT_FOUND when the element is not visible. */
[[nodiscard]] cn_status store_element_labels(struct txn *txn, const struct store_owner *owner,
                                             cn_status (*label)(void *ctx, uint64_t label), void *ctx);
/* Whether the node has the label at the transaction's view: one read of KS_LABEL when it has, and the node's record
 * when it has not, which tells a node without the label from CN_ERR_ENTITY_NOT_FOUND. */
[[nodiscard]] cn_status store_node_has_label(struct txn *txn, uint64_t graph, uint64_t node, uint64_t label, bool *has);
[[nodiscard]] cn_status
store_element_props(struct txn *txn, const struct store_owner *owner,
                    cn_status (*prop)(void *ctx, uint64_t prop, cn_slice value_enc, bool is_lob), void *ctx);
/* One property of an element, read at its own key: val takes at most FMT_INLINE_VALUE_MAX + 1 bytes, and found is
 * false when the element has no such property. An absent property costs a second read, of the element, which gives
 * CN_ERR_ENTITY_NOT_FOUND when it is not visible. */
[[nodiscard]] cn_status store_element_prop(struct txn *txn, const struct store_owner *owner, uint64_t prop,
                                           uint8_t *val, uint32_t *len, bool *is_lob, bool *found);
/* Point read (engine worker; uses its decode scratch slab within the call). The base tree's; zero when it has none. */
[[nodiscard]] cn_status store_tree_shape(struct txn *txn, uint16_t keyspace, uint64_t graph, uint64_t index,
                                         struct store_shape *out);

/* A background task's drain, trim or purge state between its steps, zeroed before the first. A step takes 4 slabs of
 * ctx's grant and more while it builds or frees, holds the base tree's maintenance claim to its end, and returns
 * CN_WAIT with wait armed: call again with the same task. CN_ERR_BUSY: another step holds the tree, try later. */
enum : uint32_t { STORE_MAINT_BYTES = 2560 };
struct store_maint {
    alignas(8) uint8_t opaque[STORE_MAINT_BYTES];
};
/* One step: a trim step while a KS_DRAIN row is left, else one drain step (05-tree.md, Drain) of the next base tree
 * whose delta holds a version committed at or below the merge horizon, from where the last step stopped. Sets and
 * clears the begin gate. CN_EOF once a pass over the delta found nothing to fold. */
[[nodiscard]] cn_status store_drain_step(struct store *store, const struct run_ctx *ctx, struct store_maint *maint,
                                         struct sch_wait_desc *wait);
/* One trim step (64 delta leaves) of the first KS_DRAIN row, deleted with its range's last entries; CN_EOF when no row
 * is left. */
[[nodiscard]] cn_status store_trim_step(struct store *store, const struct run_ctx *ctx, struct store_maint *maint,
                                        struct sch_wait_desc *wait);
/* One purge step: finds the next graph instance whose DROPPED row committed below the merge horizon, or deletes 64
 * delta leaves or frees 64 pages of the one being purged. CN_EOF when no such instance is left. */
[[nodiscard]] cn_status store_purge_step(struct store *store, const struct run_ctx *ctx, struct store_maint *maint,
                                         struct sch_wait_desc *wait);
/* The live delta's bytes and its cap, max(4 MiB, 1% of the file) (05-tree.md): above the cap the engine keeps a drain
 * task ready. Any thread. */
void store_delta_size(struct store *store, uint64_t *bytes, uint64_t *cap);
/* Ends a task that a step left in CN_WAIT: its slabs, transaction and claim go back, and its staged pages stay with
 * their unpublished owner for the next open's reclaim. Safe on any task. */
void store_maint_drop(struct store_maint *maint);
/* At checkpoint installation with writers fenced and readers frozen. */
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
/* One walk of the graph's model checks, resumable: the caller zeroes check before the first call and calls again with
 * the same check until *done. A call takes at most rows records and then returns CN_OK with *done false; a sink that
 * returns CN_PENDING (having taken the problem) makes the call return CN_PENDING with *done false. iters: two store
 * iterators the caller provides, opened and closed inside each call only. The walk parks its sorter between calls, so
 * it holds no slab while the caller waits. */
[[nodiscard]] cn_status store_check_graph(struct txn *txn, const struct run_ctx *ctx, uint64_t graph, uint32_t rows,
                                          struct store_check *check, struct store_iter *iters,
                                          store_check_sink_fn *sink, void *sink_ctx, bool *done);

/* The page check of the whole database at txn's snapshot (store_check_pages.c, CN_CHECK_PAGES): the same contract as
 * store_check_graph, except that the state is a slab of ctx's account, taken by the first call and given back when the
 * walk ends or fails. A problem's subject is the page; keyspace is the tree's tag. Zeroed before the first call. */
struct store_check_pages {
    mem_slab slab;
};
[[nodiscard]] cn_status store_check_pages(struct txn *txn, const struct run_ctx *ctx, uint32_t rows,
                                          struct store_check_pages *check, store_check_sink_fn *sink, void *sink_ctx,
                                          bool *done);
/* The smallest graph at or above from that the snapshot's catalog lists (a KS_GRAPHS row or tree), for the model checks
 * of every graph; *found false past the last one. */
[[nodiscard]] cn_status store_check_next_graph(struct txn *txn, uint64_t from, uint64_t *graph, bool *found);
/* Finding kinds of the model checks added after the page checks (store_check.c). */
enum : uint8_t {
    STORE_CHECK_ENTRY_MISSING = STORE_CHECK_INEXACT + 1,
    STORE_CHECK_ENTRY_EXTRA,
    STORE_CHECK_UNIQUE,
    STORE_CHECK_QUAD,
    STORE_CHECK_TERM,
    STORE_CHECK_NAME,
};

#endif
