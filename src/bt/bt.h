/* Layer 6: copy-on-write B+ trees with slotted and packed leaves, cursors, point writes, bulk builds, large values,
 * and the meta-tree bookkeeping of the space map. Engine workers. */
#ifndef CN_BT_H
#define CN_BT_H

#include "base.h"
#include "buf.h"
#include "fmt.h"
#include "sch.h"
#include "sm.h"

enum : uint32_t {
    BT_PUT_UPSERT = 0,
    BT_PUT_ADD = 1,
    BT_PUT_LOB = 2,
    BT_CURSOR_BYTES = 2304,
    /* Rows one retirement or reclaim step handles at most. */
    BT_STEP_ROWS = 64,
    /* Pages a free plan lists at most. */
    BT_PLAN_PAGES = 64,
    /* Bytes the cells of one bt_splice may take, half an inner page past its head; each cell costs its key, its
     * summary and BT_SPLICE_CELL more. */
    BT_SPLICE_ROOM = (FMT_PAGE_SIZE - 32) / 2,
    BT_SPLICE_CELL = 28 + 3,
    BT_TREE_ID_META = 1,
    BT_TREE_ID_DELTA = 2,
};

enum bt_seek : uint8_t { BT_GE, BT_GT, BT_LE, BT_LT };

/* ref.n_pages and ref.n_entries are statistics kept in the two atomics and copied into ref under the exclusive freeze
 * gate. root_latch guards ref.root and ref.height (rank 3, the root's parent). */
typedef struct bt_tree {
    struct fmt_tree_ref ref;
    uint32_t tree_id;
    uint16_t keyspace; /* packed trees: the keyspace of their blocks */
    _Atomic uint32_t root_latch;
    _Atomic uint64_t n_pages;
    _Atomic uint64_t n_entries;
} bt_tree;

/* Caller-allocated; holds no pin between calls except the leaf of the block bt_block decoded last. */
typedef struct bt_cursor {
    alignas(8) uint8_t opaque[BT_CURSOR_BYTES];
} bt_cursor;

/* A zone-map test on one column (FMT_ARITY_MAX names the value): low and high are inclusive bounds as normalized key
 * components, empty for an open end. */
typedef struct bt_pred {
    uint16_t column;
    uint8_t pad[6];
    cn_slice low, high;
} bt_pred;

/* The meta tree and the counters of its KS_FREED rows: bt owns KS_FREED, KS_STAGED and KS_OWNER, sm only bits. */
struct bt_meta {
    struct sm *sm;
    bt_tree tree;
    _Atomic uint64_t seq;
    _Atomic uint64_t freed_rows;
    _Atomic uint64_t freed_pages; /* pages of the runs freed since open, never lowered */
};

void bt_tree_init(bt_tree *tree, const struct fmt_tree_ref *ref, uint32_t tree_id, uint16_t keyspace);
/* ref with the two statistics copied in; under the exclusive freeze gate, or with no writer of the tree. */
struct fmt_tree_ref bt_tree_ref(const bt_tree *tree);
/* Host or worker; the meta tree's reference and the root's freed_runs. */
void bt_meta_init(struct bt_meta *meta, struct sm *map, const struct fmt_tree_ref *ref, uint64_t freed_runs);

/* Starts the cursor afresh, whatever it held: close one that bt_block left holding a leaf first. */
cn_status bt_seek(bt_cursor *cur, buf_pool *pool, struct sm *map, const bt_tree *tree, cn_slice key, uint8_t mode);
/* BT_GE or BT_GT on a cursor bt_seek started, to the same result as a bt_seek: when key lies in the leaf the cursor is
 * on, the root is not visited. same_block: the cursor stayed on the packed block bt_block decoded last, which is still
 * held and valid. */
cn_status bt_seek_from(bt_cursor *cur, cn_slice key, uint8_t mode, bool *same_block);
/* CN_EOF at the end. */
cn_status bt_next(bt_cursor *cur);
cn_status bt_prev(bt_cursor *cur);
/* Slotted: copies held by the cursor, valid until the next bt_ call. */
cn_status bt_entry(bt_cursor *cur, cn_slice *key, cn_slice *val, bool *val_is_lob);
/* Packed: decodes the current block into caller memory; its value bytes stay valid until the next bt_ call. */
cn_status bt_block(bt_cursor *cur, struct fmt_block *out);
/* Two pages of the caller's, the same one twice when nothing borrows from it. The last block's bytes lie in bytes[at];
 * a caller that keeps them past the next call sets next to the other page. parent, a page or null, holds the parent of
 * a walk's leaves. */
struct bt_copies {
    uint8_t *bytes[2], *parent;
    uint8_t at, next;
};
/* Decode into caller memory. The body slices borrow from copy, with no leaf pinned on return. A cursor that walks copies
 * its leaf whole and steps through its blocks without fixing the page again. */
cn_status bt_block_copy(bt_cursor *cur, struct fmt_block *out, struct bt_copies *copy, struct fmt_numbers *numbers);
/* True if the zone map of the current leaf proves no row matches; the cursor then stands after that leaf. */
bool bt_skip_child(bt_cursor *cur, const struct bt_pred *pred);
void bt_cursor_close(bt_cursor *cur);
/* The page id of the leaf the cursor stands on, 0 when it stands on none. */
uint64_t bt_cursor_leaf(const bt_cursor *cur);
/* A cursor moving forward and standing on a leaf: the leaf's reference, the separator that starts the next leaf (empty
 * at the tree's end; borrowed until the next bt_ call) and whether the leaf is its level-1 parent's last child (true
 * for a root leaf). CN_ERR_ARGUMENT otherwise. */
cn_status bt_cursor_leaf_span(const bt_cursor *cur, fmt_pref *leaf, cn_slice *upper, bool *last_in_parent);
/* Lower bound under key guards, with the miss rules of bt_group_first. */
cn_status bt_guard_seek(bt_cursor *cur, buf_pool *pool, struct sm *map, const bt_tree *tree, cn_slice key);
/* Under the prefix's key guard: the group's entries in order. A page that is not resident is not read: no I/O starts,
 * nothing changes, and CN_MISS returns holding no pin; the caller releases its guards, calls bt_miss_wait holding
 * nothing, retakes them in order and calls again. */
cn_status bt_group_first(bt_cursor *cur, buf_pool *pool, struct sm *map, const bt_tree *tree, cn_slice prefix);
/* CN_EOF after the group's last entry. */
cn_status bt_group_next(bt_cursor *cur, cn_slice prefix);
/* On a cursor bt_group_first opened on the tree, in any state: the group's first entry after after_key, which starts
 * with prefix and need not exist, with the CN_MISS rules of bt_group_first; CN_EOF if there is none. A resumed check
 * costs one descent instead of a walk from the group's start. */
cn_status bt_group_seek(bt_cursor *cur, cn_slice prefix, cn_slice after_key);
/* Holding nothing: reads the page the last CN_MISS named, or cleans frames when it found none clean. */
cn_status bt_miss_wait(bt_cursor *cur);

/* Inside the caller's edit, holding no pin or latch; miss is null except under a key guard (an install or a trim),
 * where a page that is not resident, or no clean frame, gives CN_MISS as for bt_group_first (bt_miss_wait then reads
 * the page or cleans), and the copies and splits made before it are not logical changes. BT_PUT_ADD takes the delta
 * flag 0x02 and an i64 (little-endian) and adds it to an entry of the same key, which must have the same form;
 * CN_ERR_ARGUMENT on an overflow or another form, before any change. A replaced or deleted large value goes to
 * sm_free_lob. bt_del returns CN_EOF when the key is absent. */
cn_status bt_put(buf_pool *pool, struct sm *map, struct sm_edit *edit, bt_tree *tree, cn_slice key, cn_slice val,
                 uint32_t flags, bt_cursor *miss);
struct bt_update {
    cn_slice key, value;
};
/* Upsert a nonempty prefix of sorted inline entries on one leaf. A miss changes no entries.
 * Nonzero aborted permits replacing inline delta versions of that rolled-back transaction. */
cn_status bt_put_leaf(buf_pool *pool, struct sm *map, struct sm_edit *edit, bt_tree *tree,
                      const struct bt_update *items, uint32_t count, uint64_t aborted, bt_cursor *miss, uint32_t *done);
/* With writers fenced, delete the consecutive inline keys matching the start of items in one leaf. */
cn_status bt_del_leaf(buf_pool *pool, struct sm *map, struct sm_edit *edit, bt_tree *tree,
                      const struct bt_update *items, uint32_t count, uint32_t *done);
cn_status bt_del(buf_pool *pool, struct sm *map, struct sm_edit *edit, bt_tree *tree, cn_slice key, bt_cursor *miss);
/* Pages one bt_put or bt_del may take from the edit's reservation, copies of the space map included. */
uint32_t bt_op_pages(const bt_tree *tree, const struct sm *map);

/* Inside the edit, between operations, holding nothing. */
cn_status bt_meta_flush_frees(struct bt_meta *meta, struct sm *map, struct sm_edit *edit);
/* The steps below open and end their own edit in edit, the caller's zeroed task state, and return CN_WAIT while a
 * freeze is pending. n_pages at most 64; the row and the bits in one edit (rule 10). */
cn_status bt_meta_stage_run(struct bt_meta *meta, struct sm *map, struct sm_edit *edit, uint64_t owner, uint64_t build,
                            uint32_t n_pages, enum sm_class cls, struct sch_wait_desc *wait, uint64_t *first_page);
/* Gives back the unused tail of a run, which has no frame. */
cn_status bt_meta_stage_trim(struct bt_meta *meta, struct sm *map, struct sm_edit *edit, uint64_t owner, uint64_t build,
                             uint64_t first_page, uint32_t used, struct sch_wait_desc *wait);
/* Inserts KS_OWNER(owner) inside the publishing edit. */
cn_status bt_meta_publish(struct bt_meta *meta, struct sm *map, struct sm_edit *edit, uint64_t owner);
/* A published owner: rows only, bits kept. */
cn_status bt_meta_retire_step(struct bt_meta *meta, struct sm *map, struct sm_edit *edit, uint64_t owner,
                              uint32_t max_rows, struct sch_wait_desc *wait, bool *done);
/* view_epochs: sorted, every referenced view and durable pin (txn_view_epochs). durable_epoch: the older epoch of the
 * two root slots. */
cn_status bt_meta_release_step(struct bt_meta *meta, struct sm *map, struct sm_edit *edit, uint64_t durable_epoch,
                               const uint64_t *view_epochs, uint32_t n_views, uint32_t max_runs,
                               struct sch_wait_desc *wait);
/* Where a release pass stands between its steps; zeroed before the first. */
enum : uint32_t { BT_RELEASE_KEY = 18 };
struct bt_release_pos {
    uint8_t key[BT_RELEASE_KEY];
    bool set;   /* the pass goes on at key; unset once a step has looked at the last row the pass may release */
    bool again; /* at key itself: a large value still being shortened */
};
/* bt_meta_release_step from where the pass's last step stopped. */
cn_status bt_meta_release_from(struct bt_meta *meta, struct sm *map, struct sm_edit *edit, uint64_t durable_epoch,
                               const uint64_t *view_epochs, uint32_t n_views, uint32_t max_runs,
                               struct bt_release_pos *at, struct sch_wait_desc *wait);
/* An unpublished owner. */
cn_status bt_meta_reclaim_step(struct bt_meta *meta, struct sm *map, struct sm_edit *edit, uint64_t owner,
                               uint32_t max_runs, struct sch_wait_desc *wait, bool *done);
/* The runs of one build of an unpublished owner, as an aborted build leaves them; the owner's other builds stay. */
cn_status bt_meta_reclaim_build_step(struct bt_meta *meta, struct sm *map, struct sm_edit *edit, uint64_t owner,
                                     uint64_t build, uint32_t max_runs, struct sch_wait_desc *wait, bool *done);
/* The root's freed_runs, read under the exclusive freeze gate. */
uint64_t bt_meta_freed_rows(const struct bt_meta *meta);
/* Any thread: the pages of the runs freed since open. */
uint64_t bt_meta_freed_pages(const struct bt_meta *meta);

/* Bulk build from sorted input into staged runs of owner: pages written once, full, bottom-up. In two slabs of ctx's
 * account; holds at most one pin. */
struct bt_builder {
    void (*emit)(void *, const struct fmt_inner_cell *);
    void *emit_ctx;
    const struct run_ctx *ctx;
    struct bt_meta *meta;
    struct sm *sm;
    mem_slab slabs[2];
    uint64_t owner;
    uint64_t build; /* the KS_STAGED build its runs go under: 0 unless set after bt_build_begin */
    uint8_t cls;    /* the sm_class its runs reserve as: SM_ORDINARY unless set after bt_build_begin */
    uint64_t run_first;
    uint32_t run_pages;
    uint32_t run_used;
    uint32_t tree_id;
    uint32_t n_cells; /* leaves_only: cells of sealed leaves not yet taken */
    uint32_t cells_taken;
    uint32_t resume; /* rows of an interrupted bt_build_add_block already taken */
    uint64_t n_entries;
    uint64_t n_pages;
    uint64_t leaf_rows;
    struct fmt_summary leaf_sum; /* the union over the open leaf's rows */
    uint16_t keyspace;
    uint8_t leaf_kind;
    uint8_t arity;
    uint8_t key_cols;
    uint8_t levels; /* open inner levels */
    bool leaves_only;
    bool started;
    struct sch_wait_desc wait;
};

cn_status bt_build_begin(struct bt_builder *bld, const struct run_ctx *ctx, struct bt_meta *meta, struct sm *map,
                         uint64_t owner, uint16_t keyspace, uint8_t leaf_kind, uint8_t arity, uint8_t key_cols,
                         uint32_t tree_id, bool leaves_only);
cn_status bt_build_add(struct bt_builder *bld, cn_slice key, cn_slice val, bool val_is_lob);
cn_status bt_build_child(struct bt_builder *bld, struct fmt_inner_cell cell);
/* CN_WAIT while a freeze is pending, with part of the block taken: wait on b->wait and call again with the same block.
 * After any other error the builder only aborts. row_sums: one summary of kind 1-3 per row, or of kind 0 for a value
 * with no bounds, computed by the caller, for a keyspace with value summaries (KS_NPROP), else nullptr; the leaf's
 * summary is their union. */
cn_status bt_build_add_block(struct bt_builder *bld, const struct fmt_block *block, const struct fmt_summary *row_sums);
/* leaves_only: the inner cells of sealed leaves, key and summary borrowed until the next call. */
uint32_t bt_build_take_cells(struct bt_builder *bld, struct fmt_inner_cell *out, uint32_t max);
/* An empty input gives the empty reference. In leaves_only mode the cells stay to take until bt_build_abort. */
cn_status bt_build_end(struct bt_builder *bld, bt_tree *out);
/* Safe on a zeroed or half-built builder; the staged runs stay with owner for reclaim. */
void bt_build_abort(struct bt_builder *bld);

/* Drain splice: the child references of [from, to) in the level-1 parent holding from become cells, which fit in
 * BT_SPLICE_ROOM, inside the caller's edit; the first cell takes the key of the entry it replaces. A splice that leaves
 * the parent no child removes and frees it. The replaced children are the caller's to free. CN_ERR_ARGUMENT, before
 * any logical change, when the cells do not fit or would leave the root, or a parent's only child, with no child. */
cn_status bt_splice(buf_pool *pool, struct sm *map, struct sm_edit *edit, bt_tree *tree, cn_slice from, cn_slice dst,
                    const struct fmt_inner_cell *cells, uint32_t n);

/* Inside the caller's edit: underfull pages on the path of key merge with a sibling or take cells from it, slotted
 * leaves included, and a root with one child goes. For a delta trim after its deletes; a no-op at height 1. */
cn_status bt_rebalance(buf_pool *pool, struct sm *map, struct sm_edit *edit, bt_tree *tree, cn_slice key);

/* Up to BT_PLAN_PAGES pages from the left of a tree and the large values of their entries, read before the edit. */
struct bt_free_plan {
    mem_slab slab;
    const struct run_ctx *ctx;
    uint32_t n_pages;
    uint32_t n_lobs;
    uint32_t n_parents_freed; /* inner pages emptied, the last ones of pages */
    bool whole;               /* the plan frees the whole tree */
    fmt_pref pages[BT_PLAN_PAGES];
};

cn_status bt_free_tree_plan(const struct run_ctx *ctx, const bt_tree *tree, struct sm *map, uint32_t max_pages,
                            struct bt_free_plan *out);
void bt_free_plan_drop(struct bt_free_plan *plan);
/* Inside the edit, holding nothing: unlinks the plan's pages, then frees them and its large values, flushing through
 * meta as the pending buffer fills; done once the tree is empty. */
cn_status bt_free_tree_step(buf_pool *pool, struct sm *map, struct bt_meta *meta, struct sm_edit *edit, bt_tree *tree,
                            const struct bt_free_plan *plan, bool *done);

/* Large values: the locator bound to the file slot and its open generation, which lob_read checks. */
typedef struct lob_loc {
    struct fmt_lob lob;
    uint8_t file;
    uint8_t pad[3];
    uint32_t lease;
} lob_loc;

/* A database target names meta, sm and a staging owner; a temp target has meta null and takes ctx's temp space. */
struct lob_target {
    const struct run_ctx *ctx;
    struct bt_meta *meta;
    struct sm *sm;
    uint64_t owner;
    uint8_t file;
};

/* A database value takes its pages from staged runs of its owner, a temp one from temp extents, data and index pages
 * from separate ones so that a drop frees each extent once. */
struct lob_writer {
    struct lob_target target;
    mem_slab slab; /* the open data page, the open index page of each level and the staging edit */
    uint64_t len;
    uint64_t resume; /* bytes of an interrupted lob_write already taken */
    uint64_t run_first[2];
    uint32_t run_pages[2];
    uint32_t run_used[2];
    uint32_t data_used; /* bytes in the open data page */
    uint32_t n_index[FMT_LOB_DEPTH_MAX];
    uint64_t build; /* the build its runs stage under, as bt_builder.build: 0 unless set after lob_write_begin */
    uint8_t file;
    uint8_t inner_tag;
    uint8_t cls; /* the sm_class of a database value's runs: SM_ORDINARY unless set after lob_write_begin */
    bool started;
    struct sch_wait_desc wait;
};

cn_status lob_write_begin(struct lob_writer *writer, const struct lob_target *target, uint8_t inner_tag);
/* CN_WAIT while a freeze is pending, with part of bytes taken: wait on w->wait and call again with the same bytes. */
cn_status lob_write(struct lob_writer *writer, cn_slice bytes);
cn_status lob_write_end(struct lob_writer *writer, lob_loc *out);
/* Safe on a zeroed or half-written writer; a temp value is dropped, a database one stays with its owner. */
void lob_write_abort(struct lob_writer *writer);
/* The locator of a database value stored in map's file, bound to that file's current lease. */
lob_loc lob_loc_of(buf_pool *pool, const struct sm *map, const struct fmt_lob *lob);
/* CN_EOF with *n 0 at len; off above len is CN_ERR_ARGUMENT. */
cn_status lob_read(buf_pool *pool, struct sm *map, const lob_loc *loc, uint64_t off, uint8_t *dst, uint32_t cap,
                   uint32_t *n);
/* Every page of a temp value back to its space. */
void lob_drop_temp(const struct run_ctx *ctx, const lob_loc *loc);

enum : uint8_t { BT_CHECK_CORRUPT = 1, BT_CHECK_ORDER, BT_CHECK_BOUND, BT_CHECK_COUNT, BT_CHECK_PAGES };
struct bt_check_problem {
    uint8_t kind;
    uint8_t level;
    uint32_t tree_id;
    uint64_t page;
    cn_status status;
    uint64_t expected, found;
    cn_slice key;
};
/* Called with each page before it is read (tree_id 0 for a large value's page); a CN_WAIT from it is retried. */
typedef cn_status bt_check_visit_fn(void *ctx, uint64_t page, uint32_t tree_id);
typedef cn_status bt_check_sink_fn(void *ctx, const struct bt_check_problem *problem);
enum : uint32_t { BT_CHECK_BYTES = 53248 };
struct bt_check {
    alignas(8) uint8_t opaque[BT_CHECK_BYTES];
};
/* One structure walk of a tree (CN_CHECK_PAGES), resumable: the caller zeroes check before the first call and calls
 * again with the same check until *done, each call taking at most budget pages. ref is read on the first call only.
 * tree_id is the tree's page id (1 meta, 2 delta, the CRC32C of its KS_TREEDIR key otherwise); keyspace its packed
 * keyspace, 0 for a slotted tree. A sink that returns CN_PENDING makes the call return CN_PENDING after its step. The
 * entry and page counts of ref are compared at the end unless a page was reported corrupt and skipped. */
[[nodiscard]] cn_status bt_check_tree(buf_pool *pool, struct sm *map, const struct fmt_tree_ref *ref, uint32_t tree_id,
                                      uint16_t keyspace, uint32_t budget, struct bt_check *check,
                                      bt_check_visit_fn *visit, bt_check_sink_fn *sink, void *ctx, bool *done);
/* The same walk of one large value's pages (its index and data pages, visited with tree_id 0), from its locator. */
[[nodiscard]] cn_status bt_check_lob(buf_pool *pool, struct sm *map, const struct fmt_lob *lob, uint32_t budget,
                                     struct bt_check *check, bt_check_visit_fn *visit, bt_check_sink_fn *sink, void *ctx,
                                     bool *done);

#endif
