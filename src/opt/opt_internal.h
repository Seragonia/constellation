/* The optimizer's private parts: cost arithmetic, the one chooser, move legality, the KS_HIST rows and the compile
 * state shared by the copy, rewrite, ordering and build phases. */
#ifndef CN_OPT_INTERNAL_H
#define CN_OPT_INTERNAL_H

#include "opt.h"

#define OPT_CLAMP_MAX 1e300

/* Every product goes through this, so no infinity or NaN reaches a comparison. */
double opt_clamp(double value);
double opt_mul(double lhs, double rhs);
double opt_add(double lhs, double rhs);
double opt_min(double lhs, double rhs);
double opt_max(double lhs, double rhs);

/* The four counters of one operator; cost in microseconds. */
struct opt_work {
    double pages_random;
    double qd_eff;
    double bytes_seq;
    double rows;
    double t_row_us;
    double temp_bytes;
    double passes;
};
double opt_cost(const struct opt_costs *costs, const struct opt_work *work);
/* Queue depth of batched lookups: fixed, so the plan never follows N. */
enum : uint32_t { OPT_QD_BATCH = 32, OPT_ROW_BYTES = 48 };
/* Bytes an operator of kind spills for rows of width columns at its declared want_slabs, and the merge passes. */
void opt_spill(uint16_t kind, double rows, uint64_t width, double *temp_bytes, double *passes);

/* One candidate of a choice; ordinal is its stable identity (pattern element, operator kind, edge). */
struct opt_cand {
    double cost;
    double upper;
    uint64_t ordinal;
};
/* Index of the chosen candidate; n > 0. */
uint32_t opt_pick(const struct opt_cand *cands, uint32_t n);
/* The same rule over a stream: first every candidate through opt_pick_min, then every one through opt_pick_safe. */
struct opt_pick_run {
    struct opt_cand best;
    struct opt_cand safe;
    uint64_t best_at, safe_at;
    bool any;
};
void opt_pick_min(struct opt_pick_run *run, const struct opt_cand *cand, uint64_t pos);
void opt_pick_safe(struct opt_pick_run *run, const struct opt_cand *cand, uint64_t pos);
uint64_t opt_pick_result(const struct opt_pick_run *run);

/* Whether a count recorded at compile and the count now are more than OPT_STALE_FACTOR apart, by +1. */
bool opt_count_moved(int64_t then, int64_t now);

cn_status opt_node_read(struct plan_arena *arena, plan_ref ref, struct plan_node *out);
/* Whether hit is true for root or any operator below it; breadth first over an arena queue, no recursion. */
cn_status opt_subtree_find(struct plan_arena *arena, plan_ref root, bool (*hit)(const struct plan_node *), bool *found);
bool opt_writes(const struct plan_node *node);
/* Copies an arena object of size bytes, and the reverse; opt_new allocates and writes. */
cn_status opt_read(struct plan_arena *arena, plan_ref ref, void *out, uint32_t size);
cn_status opt_write(struct plan_arena *arena, plan_ref ref, const void *src, uint32_t size);
cn_status opt_new(struct plan_arena *arena, const void *src, uint32_t size, plan_ref *out);
/* Adds every entry of src's read and write sets to node's. */
cn_status opt_effects_copy(struct plan_arena *arena, const struct plan_node *src, plan_ref node);

/* An expression about to move: what it reads (with the existence kind of each element it reads from) and its kind. */
enum : uint8_t {
    OPT_EXPR_MAY_FAIL = 1u << 0, /* some function may raise a runtime error, or an operand type is not proven */
    OPT_EXPR_VOLATILE = 1u << 1, /* rand(), a clock, a non-deterministic host function */
};
struct opt_expr {
    const struct plan_effect *reads;
    uint32_t n_reads;
    uint8_t flags;
};
/* Whether the expression may move across every node of path (an arena list of plan_refs, the operators strictly
 * between its old and new points); down is true when it moves below them, toward the leaves. */
cn_status opt_can_move(struct plan_arena *arena, const struct opt_expr *expr, plan_ref path, bool down, bool *allowed);
/* Whether a Limit may move below the operator ref, given whether anything below the new point writes. */
cn_status opt_limit_can_cross(struct plan_arena *arena, plan_ref ref, bool writes_below, bool *allowed);

/* Expression walks. Columns read go to cols (an arena list of integers, each once); flags gets OPT_EXPR_* from the
 * kinds met: a function call or arithmetic may fail, a parameter-free CALL is not proven deterministic. */
cn_status opt_expr_scan(struct plan_arena *arena, plan_ref root, plan_ref *cols, uint8_t *flags);
/* A copy of root with every COLUMN's index passed through map; with prop set, a PROP it hits becomes the COLUMN col
 * (already in the new numbering). */
struct opt_col_map {
    cn_status (*map)(void *ctx, uint64_t col, uint64_t *out);
    void *ctx;
    cn_status (*prop)(void *ctx, const struct plan_expr *prop, bool *hit, uint64_t *col);
};
cn_status opt_expr_copy(struct plan_arena *arena, plan_ref root, const struct opt_col_map *map, plan_ref *out);
struct opt_state;
bool opt_starts_with(const struct opt_state *state, const struct plan_expr *expr);
cn_status opt_pred_scan(struct opt_state *state, plan_ref root, plan_ref *cols, uint8_t *flags);
/* Column remaps (opt_cols.c). The node's parameters with every input column passed through input and every output
 * column through output, as a new record; known is false for an operator the remap does not cover, params then the
 * node's own. */
cn_status opt_cols_params(struct opt_state *state, const struct plan_node *node, const struct opt_col_map *input,
                          const struct opt_col_map *output, plan_ref *params, bool *known);
/* Puts the outer-row id at column 0 of the Apply's inner sub-plan when every operator of it can carry it. */
cn_status opt_outer_row_tag(struct opt_state *state, plan_ref apply);
/* Puts the columns of a wide Project at the walk's entry index in order of the references above it. */
cn_status opt_cols_order(struct opt_state *state, uint64_t index);
/* Gives a node Scan without a child, at the walk's entry index, the properties of its element that the operators above
 * it read, up to the first that rebuilds its row, as columns after the element (plan_scan.props). */
cn_status opt_scan_props(struct opt_state *state, uint64_t index);
cn_status opt_conjuncts(struct opt_state *state, plan_ref pred, plan_ref *out);
/* Both collect their writes in state->commit; each step applies the next one. */
cn_status opt_cols_commit_step(struct opt_state *state);
/* An expression of kind with the given children. */
cn_status opt_expr_make(struct plan_arena *arena, uint8_t kind, uint8_t oper, uint64_t arg, const plan_ref *children,
                        uint32_t n, plan_ref *out);

/* One KS_HIST bucket row: bound key prefix, rows at or below the bound, distinct values in the bucket. A most common
 * value row has the value's prefix, its count and distinct 1. */
enum : uint32_t { OPT_KEY_PREFIX = 40, OPT_HIST_HEAD_BYTES = 120, OPT_HIST_MCV_FIRST = 65, OPT_HIST_SKETCH = 81 };
struct opt_hist_row {
    uint8_t bound[OPT_KEY_PREFIX];
    uint64_t rows_le;
    uint64_t distinct;
};
/* Bucket 0: sampled rows, rows at the snapshot, nulls, distinct estimate, commit number, then min and max prefixes. */
struct opt_hist_head {
    uint64_t sampled, rows, nulls, distinct, commit;
    uint8_t min[OPT_KEY_PREFIX];
    uint8_t max[OPT_KEY_PREFIX];
};
/* CN_ERR_CORRUPT_PAGE for any row the encoder would refuse. */
cn_status opt_hist_encode(const struct opt_hist_row *row, uint8_t out[OPT_HIST_ROW_BYTES]);
cn_status opt_hist_decode(cn_slice bytes, struct opt_hist_row *out);
cn_status opt_hist_head_encode(const struct opt_hist_head *head, uint8_t out[OPT_HIST_HEAD_BYTES]);
cn_status opt_hist_head_decode(cn_slice bytes, struct opt_hist_head *out);
/* The KS_HIST logical key of (graph, stat, subject, bucket). */
enum : uint32_t { OPT_HIST_KEY_BYTES = 39 };
void opt_hist_key(uint64_t graph, uint8_t stat, const uint64_t subject[3], uint32_t bucket,
                  uint8_t out[OPT_HIST_KEY_BYTES]);
/* The type class of a value's tag in a HIST_PROP subject: one class for every number. */
uint8_t opt_type_class(uint8_t tag);
/* Whether the sample keeps a row whose key hashes to hash, for a subject of count rows. */
bool opt_sample_keeps(uint64_t hash, uint64_t count);
uint64_t opt_sample_hash(cn_slice key);

/* One node of a walk over a tree: the node, its parent's entry, its children's entries and what the build learned. */
struct opt_rec {
    plan_ref node;   /* the logical node in the copy, the working node after it */
    plan_ref copy;   /* the copy phase's twin */
    uint64_t parent; /* entry index, UINT64_MAX at the root */
    uint64_t first_child;
    uint32_t child_count;
    uint32_t pad;
    uint64_t width; /* output columns */
    struct plan_card card;
};

enum : uint8_t {
    OPT_PHASE_COUNTS,
    OPT_PHASE_CATALOG,
    OPT_PHASE_COPY_WALK,
    OPT_PHASE_COPY,
    OPT_PHASE_PASS_WALK,
    OPT_PHASE_PASS,
    OPT_PHASE_BUILD_WALK,
    OPT_PHASE_BUILD,
    OPT_PHASE_ORDER,
    OPT_PHASE_EAGER_WALK,
    OPT_PHASE_EAGER,
    OPT_PHASE_DONE
};
enum : uint32_t { OPT_TURN_ITEMS = 256 };

/* A value index the catalog declares: the KS_KEY entries of one property of one label or type. */
struct opt_index {
    uint64_t id;
    uint64_t label;
    uint64_t prop;
    uint8_t element;
    uint8_t pad[7];
};

enum : uint8_t { OPT_WRITES_NO = 1, OPT_WRITES_YES };
struct opt_state {
    struct plan_arena *arena;
    struct txn *txn;
    struct run_ctx *run;
    const struct opt_costs *costs;
    uint64_t graph;
    uint32_t flags;
    uint8_t phase;
    uint8_t cmp_mode;
    uint8_t pass;   /* rewrite passes run */
    uint8_t rule;   /* rewrite rule of the pass in progress */
    bool changed;   /* the pass changed the plan */
    bool seg_reset; /* the ordering ran out of frames: it starts over from the segment root */
    uint8_t root_writes; /* whether the plan writes: 0 not known yet, else OPT_WRITES_NO or OPT_WRITES_YES */
    uint8_t pad[5];
    plan_ref logical_root;
    plan_ref root;       /* the working root: the copy, rewritten, then built in place */
    plan_ref entries;    /* list of opt_rec of the current walk, root first, breadth first */
    plan_ref recorded;   /* list of plan_stat_record */
    plan_ref indexes;    /* list of opt_index */
    plan_ref maintained; /* list of opt_index: one per property of each full-text and vector index */
    uint64_t n_entries;
    uint64_t cursor;      /* next entry to discover, visit or build */
    uint64_t child_next;  /* next child of the entry being discovered */
    uint64_t child_first; /* entry index its first child got */
    int64_t nodes_all;
    int64_t rels_all;
    plan_ref seg;    /* the ordering in progress */
    plan_ref commit; /* column remap writes not applied yet (opt_cols.c) */
    uint64_t n_commit, committed;
    uint64_t counted; /* next entry of the pass after the finishing one */
    struct store_cat_cursor cat;
    plan_ref result;
    const struct exec_funcs *funcs;
};
static_assert(sizeof(struct opt_state) <= sizeof(struct opt));

/* Estimates (opt_est.c). */
cn_status opt_count(struct opt_state *state, uint8_t stat, uint64_t subject, plan_ref name, double *out);
cn_status opt_name_resolves(struct plan_arena *arena, struct txn *txn, plan_ref ref, bool *resolves, uint64_t *out);
cn_status opt_id_of(struct opt_state *state, const struct plan_expr *expr, uint64_t *id);
struct plan_card opt_card3(double est, double lower, double upper);
cn_status opt_label_card(struct opt_state *state, plan_ref root, uint8_t stat, double all, struct plan_card *out);
cn_status opt_selectivity(struct opt_state *state, plan_ref pred, double rows, uint8_t element, uint8_t *stats,
                          double *out);
struct opt_est {
    struct plan_card card;
    double pages;
    uint8_t stats;
};
cn_status opt_scan_est(struct opt_state *state, const struct plan_scan *params, struct opt_est *out);
cn_status opt_expand_est(struct opt_state *state, const struct plan_expand *params, struct plan_card input,
                         struct opt_est *out);
double opt_mean_degree(const struct opt_state *state, const struct plan_card *typed, uint8_t direction);
/* A PathSearch's rows from its input's: a hop per row with any relationship move, none without one. */
cn_status opt_path_card(struct opt_state *state, const struct plan_path_search *params, struct plan_card input,
                        struct plan_card *out);
struct plan_card opt_join_card(uint8_t kind, bool keyed, struct plan_card left, struct plan_card right);
cn_status opt_estimate(struct opt_state *state, const struct plan_node *node, const struct plan_card *inputs,
                       struct plan_card sum, struct opt_est *out);
/* The node's output width from its parameters and its children's widths. */
cn_status opt_width(struct opt_state *state, const struct plan_node *node, const uint64_t *child_widths, uint64_t *out);
/* Writes node's physical record from est and its width. */
/* The elements a Seek's index covers: the count of its label. */
cn_status opt_seek_rows(struct opt_state *state, const struct plan_seek *params, double *out);
cn_status opt_physical_set(struct opt_state *state, plan_ref node, const struct opt_est *est, uint64_t width);
/* Histogram selectivity of PROP(element, key) compared by oper with a literal; false when no KS_HIST rows. */
/* HIST_CLUSTER of a property key in keyspace (KS_NPROP or KS_EPROP): the share of adjacent sampled rows on one leaf,
 * 1 without ANALYZE. */
cn_status opt_cluster(struct opt_state *state, uint16_t keyspace, uint64_t key, double *out);
/* Distinct pages read by keys lookups into a range of leaves, at clustering cluster (14, Cost model). */
double opt_lookup_pages(double keys, double leaves, double cluster);
cn_status opt_hist_selectivity(struct opt_state *state, uint64_t key, uint8_t element, uint8_t oper, plan_ref literal,
                               bool *found, double *out);

/* Walks (opt_plan.c): breadth-first discovery of the tree under state->root into state->entries. */
cn_status opt_rec_get(struct opt_state *state, uint64_t index, plan_ref *ref, struct opt_rec *rec);
cn_status opt_walk_start(struct opt_state *state, plan_ref root);
cn_status opt_walk_step(struct opt_state *state, uint32_t *budget, bool *done);

/* Rewrites (opt_rewrite.c). */
cn_status opt_catalog_step(struct opt_state *state, uint32_t *budget, bool *done);
/* Whether ref is id(column) = value or elementId(column) = value with a constant or a parameter a Seek on KS_NODE can
 * take as its key; with each set, also id(column) IN list, *each telling which. */
cn_status opt_id_eq(struct opt_state *state, plan_ref ref, uint64_t *col, plan_ref *value, bool *each, bool *match);
cn_status opt_copy_one(struct opt_state *state, uint64_t index);
/* What one HashAggregate or HashDistinct record holds: exec's HGROUP_KEYS_MAX and HGROUP_ITEM_ARGS_MAX. */
enum : uint32_t { OPT_HASH_KEYS_MAX = 16, OPT_HASH_ARGS_MAX = 8 };
/* Finishing pass (opt_rewrite.c): a label Filter on an Expand's far node moves into the Expand. */
cn_status opt_far_label(struct opt_state *state, plan_ref ref, const struct plan_node *node);
cn_status opt_adjacency(struct opt_state *state, plan_ref ref);
cn_status opt_join_filter(struct opt_state *state, uint64_t parent, plan_ref join_ref);
cn_status opt_const_int(struct opt_state *state, plan_ref ref, int64_t *out, bool *found);
cn_status opt_count_rows(struct opt_state *state, plan_ref ref);
enum : uint8_t { OPT_RULE_PUSHDOWN, OPT_RULE_LIMIT, OPT_RULE_SEEK, OPT_RULE_OPTIONAL, OPT_RULES };
cn_status opt_rewrite_one(struct opt_state *state, uint8_t rule, uint64_t index);

/* Ordering (opt_order.c): whether entry index roots a segment worth ordering, then the ordering in turns. */
cn_status opt_order_start(struct opt_state *state, uint64_t index, bool *started);
cn_status opt_order_step(struct opt_state *state, uint32_t *budget, bool *done);
/* In the finishing pass, with rewrites on or off: a Sort on its keys over each input of a keyed Join. */
cn_status opt_join_sorts(struct opt_state *state, uint64_t index);

#endif
