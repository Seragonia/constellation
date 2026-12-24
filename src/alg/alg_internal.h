/* The run's control slab, range scans of the store, the rank map, option and value helpers, and the roster. */
#ifndef CN_ALG_INTERNAL_H
#define CN_ALG_INTERNAL_H

#include "alg.h"
#include "mem.h"
#include "store.h"

enum : uint32_t {
    ALG_TURN_WORK = 4096, /* edge visits or element updates per turn */
    ALG_LOCAL_IDS = 16,
    ALG_BLOCK_IDS = 2048,  /* ids per rank-map block */
    ALG_BLOCK_BYTES = 264, /* a 256-byte bitmap and the rank of the block's first present id */
    ALG_SORT_SLABS = 4,    /* with the control slab and one iterator, ALG_SLABS_MIN */
    ALG_EDGE_RUN = 128,    /* adjacency entries read at once */
    ALG_KEY_BYTES = 64,
    ALG_TEXT_BYTES = 4096,
    ALG_CACHE_SLOTS = 8, /* Leiden refining a node reads six blocks: its own and a hub's in two arrays, offsets, arcs */
    ALG_CACHE_BYTES = 1024,
    ALG_MSG_BYTES = BASE_ERROR_MESSAGE_BYTES,
};

/* A range [lo, hi) of one keyspace in the run's graph. One scan has the store iterator and the row block at a time; a
 * suspended one keeps its next key in lo and reopens there. */
struct alg_scan {
    uint8_t lo[ALG_KEY_BYTES];
    uint8_t hi[ALG_KEY_BYTES];
    uint32_t at, n; /* the next row of the block, and its rows */
    uint16_t keyspace;
    uint8_t lo_len, hi_len, key_cols;
    bool open, eof;
    uint8_t pad;
};

/* A place in a node's adjacency, after the edge it was taken at. */
struct alg_edge_mark {
    uint64_t at;
    uint8_t half;
    uint8_t pad[7];
};

/* One direction's relationships of the view, or the simple view: a node's entries are [off[rank], off[rank + 1]). */
struct alg_adj {
    struct pc_array off; /* n_nodes + 1 */
    struct pc_array far; /* neighbour ranks, in core->far_bytes bytes */
    struct pc_array wgt; /* float64, when weighted */
};

enum alg_reg_kind : uint8_t { ALG_REG_ARRAY = 1, ALG_REG_PQ, ALG_REG_SORTER, ALG_REG_QUEUE, ALG_REG_STACK };
struct alg_reg {
    void *handle;
    uint64_t seq;      /* a sorter's next record number */
    uint32_t elem;     /* an array's element size */
    uint32_t returned; /* slabs of a sorter's growth given back */
    uint8_t kind;
    bool persist;
    uint8_t pad[6];
};

/* A block of a paged array, read with one fix per leaf instead of one per element. */
struct alg_cached {
    struct pc_array *arr; /* null when empty */
    uint64_t first, used;
    uint32_t n, elem;
    alignas(8) uint8_t bytes[ALG_CACHE_BYTES];
};

enum alg_phase : uint8_t {
    ALG_PH_NODES = 1,
    ALG_PH_LABEL_SORT,
    ALG_PH_LABEL_READ,
    ALG_PH_BLOCKS,
    ALG_PH_PROJ_ADD,
    ALG_PH_PROJ_SORT,
    ALG_PH_PROJ_READ,
    ALG_PH_ADJ,
    ALG_PH_START,
    ALG_PH_RESTORE,
    ALG_PH_RUN,
    ALG_PH_DONE,
};

/* A state image streams through write or read. After CN_WAIT, the next call offers the same bytes again. */
struct alg_image_io {
    cn_status (*write)(void *ctx, cn_slice bytes);
    cn_status (*read)(void *ctx, uint8_t *dst, uint32_t n);
    void *ctx;
};

/* Control slab head; store iterator; row block; algorithm block after. */
struct alg_ids {
    uint64_t local[ALG_LOCAL_IDS];
    struct pc_array pages;
    bool paged;
};

struct alg_core {
    const struct alg_desc *desc;
    struct alg_args args;
    struct txn *view;
    struct run_ctx *ctx;
    struct alg_sink sink;
    mem_slab control;
    void *self;
    struct store_iter *home;
    struct fmt_block *rows;
    struct alg_scan *scanning; /* the one that has both */
    struct alg_pos pos;
    uint64_t n_nodes; /* ranks: 0 .. n_nodes - 1 */
    uint64_t id_min;  /* dense: rank = id - id_min */
    uint64_t id_max;
    uint64_t est_nodes; /* from statistics, for plan */
    uint64_t est_rels;
    uint64_t build_at;
    uint64_t build_rank;
    uint64_t state_bytes; /* the plan's estimate, without the adjacency */
    uint32_t work, n_regs;
    uint64_t n_types, n_labels, label_at;
    cn_status status; /* sticky once a run call failed */
    uint8_t phase;
    bool dense;
    bool all_types, all_labels;
    bool stop_at_unit; /* a job's run: each step returns at a unit end, where the state may be saved */
    bool at_unit;
    uint8_t image_stage;
    uint8_t adj_dirs;  /* the directions the plan asked for */
    uint8_t adj_check; /* enum alg_wcheck of its weights */
    uint8_t adj_half;  /* the direction being built */
    uint8_t far_bytes; /* 4, or 8 past 2^32 nodes */
    bool adj_open, adj_ready, adj_weighted, adj_negative, adj_grows;
    uint32_t iters_open;
    uint32_t image_reg;
    uint64_t image_at, image_count;
    uint64_t units; /* unit ends so far */
    struct alg_image_io image;
    struct pc_array inv;    /* rank -> id, unless dense */
    struct pc_array blocks; /* id block -> 264-byte block, unless dense */
    struct alg_adj adj[2];  /* outgoing (or the simple view), incoming */
    struct sorter build_sort;
    struct alg_scan build_scan;
    struct alg_edge_iter build_it;
    struct alg_reg regs[ALG_STATE_MAX];
    val_ref options; /* borrowed while plan runs, null after */
    struct alg_ids sources, types, labels, targets;
    uint64_t n_sources;
    bool all_sources;
    uint8_t block[ALG_BLOCK_BYTES];
    alignas(8) uint8_t text[ALG_TEXT_BYTES];
    uint64_t cache_clock;
    struct alg_cached cache[ALG_CACHE_SLOTS];
};

/* The run handle holds only the address of the core, so its bytes may be copied. */
struct alg_handle {
    struct alg_core *core;
};
static_assert(sizeof(struct alg_handle) <= ALG_RUN_BYTES);

enum : uint32_t {
    ALG_HOME_OFFSET = (sizeof(struct alg_core) + 63) & ~63u,
    ALG_ROWS_OFFSET = (ALG_HOME_OFFSET + sizeof(struct store_iter) + 63) & ~63u,
    ALG_SELF_OFFSET = (ALG_ROWS_OFFSET + sizeof(struct fmt_block) + 63) & ~63u,
    ALG_SELF_MAX = MEM_SLAB_BYTES - ALG_SELF_OFFSET,
};

static inline struct alg_core *alg_core_of(const struct alg_run *run)
{
    return ((const struct alg_handle *)run->state)->core;
}

/* Reads a paged array through the block cache. Each write to an array read this way will go through alg_write (which
 * keeps a cached block equal to the array), and closing or opening an array will drop the blocks. */
cn_status alg_read(struct alg_core *core, struct pc_array *arr, uint64_t idx, void *dst);
cn_status alg_write(struct alg_core *core, struct pc_array *arr, uint64_t idx, const void *src);
static inline cn_status alg_write_u64(struct alg_core *core, struct pc_array *arr, uint64_t idx, uint64_t val)
{
    return alg_write(core, arr, idx, &val);
}

/* Paged queues and stacks, registered so that a close frees them. They are always paged, so a park leaves them
 * alone. */
cn_status alg_state_queue(struct alg_run *run, struct pc_queue *queue, uint32_t elem_size);
cn_status alg_state_stack(struct alg_run *run, struct pc_stack *stack, uint32_t elem_size);

/* State images, at a unit end of a run with stop_at_unit: self block, and then each array of the algorithm's with the
 * elements of the persistent ones; rank map and adjacency not in it (rebuild from the same input on restore). *done
 * when the whole image has been written; CN_ERR_INTERNAL if the algorithm holds anything besides arrays. */
cn_status alg_run_save(struct alg_run *run, const struct alg_image_io *out, bool *done);
/* Called right after alg_run_open: the run reads the image instead of calling start, then goes on from that unit
 * end. */
void alg_run_restore(struct alg_run *run, const struct alg_image_io *image);
void alg_run_stop_at_units(struct alg_run *run);
bool alg_run_at_unit(const struct alg_run *run);

/* Scans. */
void alg_scan_init(struct alg_core *core, struct alg_scan *scan, uint16_t keyspace, const uint64_t *ids, uint32_t n);
cn_status alg_scan_next(struct alg_core *core, struct alg_scan *scan, uint32_t *row); /* of core->rows; CN_EOF */
void alg_scan_suspend(struct alg_core *core, struct alg_scan *scan);
void alg_scans_suspend(struct alg_core *core);

/* A plan's request for the relationships of the view as adjacency arrays, in the directions of dirs, every weight
 * checked while they are built. */
void alg_want_adjacency(struct alg_core *core, uint8_t dirs, uint8_t check);
/* The entries of rank in core->adj[half], [*low, *high), and the neighbour of one. */
cn_status alg_adj_range(struct alg_core *core, uint8_t half, uint64_t rank, uint64_t *low, uint64_t *high);
cn_status alg_adj_far(struct alg_core *core, uint8_t half, uint64_t idx, uint64_t *out);
/* The next entries of the node the iterator is at, in place until its next call; wgt null when unweighted. CN_EOF after
 * its last. */
cn_status alg_edges_run(struct alg_edge_iter *iter, const uint64_t **far, const double **wgt, uint32_t *n);

/* Edge iterators: the position following the last edge (where we reopen, in the adjacency), and the last relationship's
 * ids (src, type, dst, rel_id), in a scan of the store. */
void alg_edges_mark(const struct alg_edge_iter *iter, struct alg_edge_mark *out);
cn_status alg_edges_open_after(struct alg_run *run, struct alg_edge_iter *iter, uint64_t rank, uint8_t dir,
                               const struct alg_edge_mark *mark);
void alg_edges_rel(const struct alg_edge_iter *iter, uint64_t ids[4]);

/* Errors and values. */
[[gnu::format(printf, 3, 4)]] cn_status alg_fail(struct alg_core *core, cn_status code, const char *fmt, ...);
enum alg_wcheck : uint8_t { ALG_W_ANY, ALG_W_NONNEG, ALG_W_POSITIVE };
/* 1.0 when unweighted. CN_ERR_ARGUMENT naming the relationship for NaN, an infinity or a value the check refuses. */
cn_status alg_weight_checked(struct alg_core *core, const struct alg_edge *edge, uint8_t check, double *out);
cn_status alg_node_value(struct alg_core *core, uint64_t rank, val_ref *out);
/* The weight of an edge from the adjacency. */
static inline double alg_edge_weight(const struct alg_edge *edge)
{
    return edge->weight.tag == FMT_TAG_NULL ? 1.0 : edge->weight.u.f;
}
val_ref alg_rel_value(const struct alg_core *core, const uint64_t ids[4]);

cn_status alg_list_ids(struct alg_core *core, const val_ref *list, struct alg_ids *out, uint64_t *n, bool *all);
cn_status alg_id_at(struct alg_ids *list, uint64_t i, uint64_t *id);
cn_status alg_source_rank(struct alg_core *core, uint64_t i, uint64_t *rank);
cn_status alg_sources(struct alg_run *run, struct pc_array *ranks, uint64_t *n);
cn_status alg_core_rank(struct alg_core *core, uint64_t node, uint64_t *rank); /* CN_ERR_NOT_FOUND */
cn_status alg_core_id(struct alg_core *core, uint64_t rank, uint64_t *node);
/* Options: every key must be one of names. Values are read by name with a default. */
cn_status alg_opts_check(struct alg_core *core, const char *const *names, uint32_t n);
cn_status alg_opt_f64(struct alg_core *core, const char *name, double def, double *out);
cn_status alg_opt_u64(struct alg_core *core, const char *name, uint64_t def, uint64_t *out);
cn_status alg_opt_str(struct alg_core *core, const char *name, cn_slice *out); /* empty when absent */
cn_status alg_opt_ids(struct alg_core *core, const char *name, uint64_t *n);

/* The SipHash-2-4 word of the little-endian words (first, second), keyed by the seed in both key halves. */
uint64_t alg_rng(uint64_t seed, uint64_t first, uint64_t second);
/* The first relationship ordinal of the flow graph: 0, or higher when a test sets it to cross 2^32. */
extern uint64_t alg_flow_first_ord;

/* Counts one unit of work. True when the turn is spent. */
static inline bool alg_tick(struct alg_core *core)
{
    return ++core->work >= ALG_TURN_WORK || core->at_unit;
}
static inline cn_status alg_get(struct pc_array *arr, uint64_t idx, void *dst)
{
    return pc_array_get(arr, idx, dst);
}
static inline cn_status alg_set(struct pc_array *arr, uint64_t idx, const void *src)
{
    return pc_array_set(arr, idx, src);
}
static inline cn_status alg_get_u64(struct pc_array *arr, uint64_t idx, uint64_t *out)
{
    return pc_array_get(arr, idx, out);
}
static inline cn_status alg_set_u64(struct pc_array *arr, uint64_t idx, uint64_t val)
{
    return pc_array_set(arr, idx, &val);
}
static inline cn_status alg_get_f64(struct pc_array *arr, uint64_t idx, double *out)
{
    return pc_array_get(arr, idx, out);
}
static inline cn_status alg_set_f64(struct pc_array *arr, uint64_t idx, double val)
{
    return pc_array_set(arr, idx, &val);
}
/* The target has no 128-bit float conversion. Converting two halves, rounded twice, is close enough for a threshold. */
static inline double alg_i128_f64(__int128 val)
{
    bool neg = val < 0;
    unsigned __int128 mag = neg ? -(unsigned __int128)val : (unsigned __int128)val;
    double res = (double)(uint64_t)(mag >> 64) * 18446744073709551616.0 + (double)(uint64_t)mag;
    return neg ? -res : res;
}
/* The sort_combine_fn that sums the 8-byte payloads of equal keys. */
cn_status alg_sum_u64(void *ctx, uint8_t *acc, uint32_t *acc_len, const uint8_t *next, uint32_t next_len);
/* A sorter add that spills in place when the area is full. */
cn_status alg_sort_add(struct alg_core *core, struct sorter *sorter, const uint8_t *key, uint32_t key_len,
                       const uint8_t *payload, uint32_t payload_len);

/* Emits a row and returns from the caller on CN_PENDING or an error. The caller has already moved its place past the
 * row. */
#define ALG_EMIT(run, row, n)                                                                                          \
    do {                                                                                                               \
        cn_status alg_emit_status = alg_emit(run, row, n);                                                             \
        if (alg_emit_status != CN_OK) return alg_emit_status;                                                          \
    } while (0)

/* The roster. */
extern const struct alg_desc alg_bfs, alg_khop, alg_sssp, alg_closeness, alg_harmonic, alg_apsp;
extern const struct alg_desc alg_wcc, alg_scc, alg_kcore, alg_msf, alg_topological_sort, alg_has_cycle;
extern const struct alg_desc alg_coloring, alg_triangle_count, alg_local_clustering;
extern const struct alg_desc alg_pagerank, alg_label_propagation, alg_random_walk, alg_similarity;
extern const struct alg_desc alg_betweenness, alg_louvain, alg_max_flow, alg_min_cut, alg_matching_bipartite;
extern const struct alg_desc alg_matching_general, alg_leiden;
extern const struct alg_desc alg_check;

/* The KS_JOB row: what the job needs to run again, then its progress. A decoded row's name and lists borrow its bytes.
 */
enum : uint32_t { ALG_JOB_ROW_VERSION = 1, ALG_JOB_KEY_BYTES = 10 };
struct alg_job_row {
    cn_slice name;
    struct alg_args args;
    struct alg_job_opts opts;
    struct alg_job_status status;
    uint64_t csn, epoch; /* the input image, from the pin, once the job has started */
    uint32_t def_version;
    uint32_t pad;
};
cn_status alg_job_row_encode(const struct alg_job_row *row, uint8_t *out, uint32_t cap, uint32_t *len);
cn_status alg_job_row_decode(cn_slice bytes, struct alg_job_row *out); /* CN_ERR_CORRUPT_PAGE */
void alg_job_key(uint8_t out[ALG_JOB_KEY_BYTES], uint64_t job);

#endif
