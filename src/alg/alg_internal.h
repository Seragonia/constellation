/* The run's control slab, range scans of the store, the rank map, option and value helpers, and the roster. */
#ifndef CN_ALG_INTERNAL_H
#define CN_ALG_INTERNAL_H

#include "alg.h"
#include "mem.h"
#include "store.h"

enum : uint32_t {
    ALG_TURN_WORK = 4096,    /* edge visits or element updates per turn */
    ALG_LIST_MAX = 128,      /* an inline list holds at most 111 ids */
    ALG_HOMES = 2,           /* store iterators open at once */
    ALG_BLOCK_IDS = 2048,    /* ids per rank-map block */
    ALG_BLOCK_BYTES = 264,   /* a 256-byte bitmap and the rank of the block's first present id */
    ALG_RESERVE_SLABS = 6,   /* the control slab, one iterator and one sorter or pq, which arrays never take */
    ALG_SORT_SLABS = 4,      /* a sorter's least; alg_state_sorter adds spare budget */
    ALG_SORT_SLABS_MAX = 34, /* sort's widest fan-in, 32, and its 2 other slabs */
    ALG_KEY_BYTES = 64,
    ALG_TEXT_BYTES = 4096,
    ALG_CACHE_SLOTS = 8, /* Leiden refining a node reads six blocks: its own and a hub's in two arrays, offsets, arcs */
    ALG_CACHE_BYTES = 1024,
    ALG_MSG_BYTES = BASE_ERROR_MESSAGE_BYTES,
};

/* A range [lo, hi) of one keyspace of the run's graph. Between turns it keeps its next key, not the iterator: home is
 * 0 while suspended (else the 1-based store iterator home), and the next call reopens at lo. */
struct alg_scan {
    uint8_t lo[ALG_KEY_BYTES];
    uint8_t hi[ALG_KEY_BYTES];
    const struct store_rows *rows;
    uint32_t at;
    uint16_t keyspace;
    uint8_t lo_len, hi_len;
    uint8_t home;
    bool eof;
    uint8_t pad[2];
};

/* A place in a node's adjacency, after the edge it was taken at. */
struct alg_edge_mark {
    uint64_t type, neighbour, rel_id, at;
    uint8_t half;
    uint8_t pad[7];
};

enum alg_reg_kind : uint8_t {
    ALG_REG_ARRAY = 1,
    ALG_REG_PQ,
    ALG_REG_SORTER,
    ALG_REG_STREAM,
    ALG_REG_QUEUE,
    ALG_REG_STACK
};
struct alg_reg {
    void *handle;
    uint64_t seq;   /* a sorter's next record number */
    uint32_t slabs; /* in-grant slabs of an array */
    uint32_t elem;  /* an array's element size */
    uint8_t kind;
    bool persist;
    bool saved; /* a parked stream's bytes are in image */
    uint8_t pad;
    uint8_t image[TMP_SAVED_BYTES];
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
    ALG_PH_START,
    ALG_PH_RESTORE,
    ALG_PH_RUN,
    ALG_PH_DONE,
};

/* A state image streams through write or read; CN_WAIT offers the same bytes again on the next call. */
struct alg_image_io {
    cn_status (*write)(void *ctx, cn_slice bytes);
    cn_status (*read)(void *ctx, uint8_t *dst, uint32_t n);
    void *ctx;
};

/* The head of the control slab; the store iterator homes and the algorithm's block follow it. */
struct alg_core {
    const struct alg_desc *desc;
    struct alg_args args;
    struct txn *view;
    struct run_ctx *ctx;
    struct alg_sink sink;
    mem_slab control;
    void *self;
    struct store_iter *homes;
    struct alg_scan *home_owner[ALG_HOMES];
    struct alg_pos pos;
    uint64_t n_nodes; /* ranks: 0 .. n_nodes - 1 */
    uint64_t id_min;  /* dense: rank = id - id_min */
    uint64_t id_max;
    uint64_t est_nodes; /* from statistics, for plan */
    uint64_t est_rels;
    uint64_t build_at;
    uint64_t build_rank;
    uint32_t budget, held, work, n_regs;
    uint32_t n_types, n_labels, label_at;
    cn_status status; /* sticky once a run call failed */
    uint8_t phase;
    bool dense;
    bool all_types, all_labels;
    bool stop_at_unit; /* a job's run: each step returns at a unit end, where the state may be saved */
    bool at_unit;
    uint8_t image_stage;
    uint8_t pad;
    uint32_t iters_open;
    uint32_t image_reg;
    uint64_t image_at, image_count;
    uint64_t units; /* unit ends so far */
    struct alg_image_io image;
    struct pc_array inv;     /* rank -> id, unless dense */
    struct pc_array blocks;  /* id block -> 264-byte block, unless dense */
    struct pc_array adj_off; /* simple view: n_nodes + 1 offsets into adj */
    struct pc_array adj;     /* simple view: neighbour ranks */
    struct sorter build_sort;
    struct alg_scan build_scan;
    struct alg_edge_iter build_it;
    struct alg_reg regs[ALG_STATE_MAX];
    val_ref options; /* borrowed while plan runs, null after */
    uint64_t sources[ALG_LIST_MAX];
    uint32_t n_sources;
    bool all_sources;
    uint8_t pad2[3];
    uint64_t types[ALG_LIST_MAX];
    uint64_t labels[ALG_LIST_MAX];
    uint8_t block[ALG_BLOCK_BYTES];
    uint8_t text[ALG_TEXT_BYTES];
    uint64_t cache_clock;
    struct alg_cached cache[ALG_CACHE_SLOTS];
};

/* The run handle holds only the core's address, so its bytes may be copied. */
struct alg_handle {
    struct alg_core *core;
};
static_assert(sizeof(struct alg_handle) <= ALG_RUN_BYTES);

enum : uint32_t {
    ALG_HOMES_OFFSET = (sizeof(struct alg_core) + 63) & ~63u,
    ALG_SELF_OFFSET = (ALG_HOMES_OFFSET + ALG_HOMES * sizeof(struct store_iter) + 63) & ~63u,
    ALG_SELF_MAX = MEM_SLAB_BYTES - ALG_SELF_OFFSET,
};

static inline struct alg_core *alg_core_of(const struct alg_run *run)
{
    return ((const struct alg_handle *)run->state)->core;
}

/* Reads through the block cache. Every write to an array read this way goes through alg_write, which keeps the cached
 * block equal to the array; closing or opening an array drops its blocks. */
cn_status alg_read(struct alg_core *core, struct pc_array *arr, uint64_t idx, void *dst);
cn_status alg_write(struct alg_core *core, struct pc_array *arr, uint64_t idx, const void *src);
static inline cn_status alg_write_u64(struct alg_core *core, struct pc_array *arr, uint64_t idx, uint64_t val)
{
    return alg_write(core, arr, idx, &val);
}

/* Paged queues and stacks, registered so a close frees them; always paged, so a park leaves them. */
cn_status alg_state_queue(struct alg_run *run, struct pc_queue *queue, uint32_t elem_size);
cn_status alg_state_stack(struct alg_run *run, struct pc_stack *stack, uint32_t elem_size);

/* State images, at a unit end of a run with stop_at_unit: the self block, then each of the algorithm's arrays with the
 * elements of the persistent ones. The rank map and the simple view are not in it: a restore rebuilds them from the
 * same input. *done once the whole image is written; CN_ERR_INTERNAL when the algorithm holds anything but arrays. */
cn_status alg_run_save(struct alg_run *run, const struct alg_image_io *out, bool *done);
/* Right after alg_run_open: the run reads the image instead of calling start, then goes on from that unit end. */
void alg_run_restore(struct alg_run *run, const struct alg_image_io *image);
void alg_run_stop_at_units(struct alg_run *run);
bool alg_run_at_unit(const struct alg_run *run);

/* Scans. */
void alg_scan_init(struct alg_core *core, struct alg_scan *scan, uint16_t keyspace, const uint64_t *ids, uint32_t n);
void alg_scan_after(struct alg_scan *scan, cn_slice key); /* resumes after key */
cn_status alg_scan_next(struct alg_core *core, struct alg_scan *scan, cn_slice *key, cn_slice *value); /* CN_EOF */
void alg_scan_suspend(struct alg_core *core, struct alg_scan *scan);
void alg_scans_suspend(struct alg_core *core);
uint64_t alg_key_u64(cn_slice key, uint32_t col); /* key column col after keyspace and graph */

/* Edge iterators: the place after the last edge, reopening there, and the last relationship's own (src, type, dst,
 * rel_id) ids. */
void alg_edges_mark(const struct alg_edge_iter *iter, struct alg_edge_mark *out);
cn_status alg_edges_open_after(struct alg_run *run, struct alg_edge_iter *iter, uint64_t rank, uint8_t dir,
                               const struct alg_edge_mark *mark);
void alg_edges_rel(const struct alg_edge_iter *iter, uint64_t ids[4]);

/* Errors and values. */
[[gnu::format(printf, 3, 4)]] cn_status alg_fail(struct alg_core *core, cn_status code, const char *fmt, ...);
cn_status alg_weight(struct alg_core *core, const struct alg_edge *edge, double *out);
enum alg_wcheck : uint8_t { ALG_W_ANY, ALG_W_NONNEG, ALG_W_POSITIVE };
/* 1.0 when unweighted; CN_ERR_ARGUMENT naming the relationship for NaN, an infinity or a value the check refuses. */
cn_status alg_weight_checked(struct alg_core *core, const struct alg_edge *edge, uint8_t check, double *out);
cn_status alg_node_value(struct alg_core *core, uint64_t rank, val_ref *out);
val_ref alg_int_value(int64_t val);
val_ref alg_float_value(double val);
val_ref alg_null_value(void);
val_ref alg_rel_value(const struct alg_core *core, const uint64_t ids[4]);

/* Lists of ids: *all when the list is null; CN_ERR_TYPE for another value, CN_ERR_UNSUPPORTED for a large one. */
cn_status alg_list_ids(struct alg_core *core, const val_ref *list, uint64_t *out, uint32_t *n, bool *all);
/* The source ids as sorted distinct ranks, at most ALG_LIST_MAX; CN_ERR_ARGUMENT naming a node outside the view. The
 * caller takes every rank when core->all_sources. */
cn_status alg_sources(struct alg_core *core, uint64_t *ranks, uint32_t *n);
cn_status alg_core_rank(struct alg_core *core, uint64_t node, uint64_t *rank); /* CN_ERR_NOT_FOUND */
cn_status alg_core_id(struct alg_core *core, uint64_t rank, uint64_t *node);
/* Options: every key must be one of names; values read by name with a default. */
cn_status alg_opts_check(struct alg_core *core, const char *const *names, uint32_t n);
cn_status alg_opt_f64(struct alg_core *core, const char *name, double def, double *out);
cn_status alg_opt_u64(struct alg_core *core, const char *name, uint64_t def, uint64_t *out);
cn_status alg_opt_str(struct alg_core *core, const char *name, cn_slice *out); /* empty when absent */
/* An id or a list of ids, at most ALG_LIST_MAX; *n 0 when absent. */
cn_status alg_opt_ids(struct alg_core *core, const char *name, uint64_t *out, uint32_t *n);

/* The SipHash-2-4 word of the little-endian words (first, second), keyed by the seed in both key halves. */
uint64_t alg_rng(uint64_t seed, uint64_t first, uint64_t second);
/* The flow graph's first relationship ordinal: 0, set higher by tests to cross 2^32. */
extern uint64_t alg_flow_first_ord;

/* One unit of work; true when the turn is spent. */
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
static inline void alg_be64(uint8_t *ptr, uint64_t val)
{
    for (uint32_t i = 0; i < 8; i++) ptr[i] = (uint8_t)(val >> (56 - 8 * i));
}
static inline uint64_t alg_rd_be64(const uint8_t *ptr)
{
    uint64_t val = 0;
    for (uint32_t i = 0; i < 8; i++) val = val << 8 | ptr[i];
    return val;
}
/* The target has no 128-bit float conversion; two halves, rounded twice, are close enough for a threshold. */
static inline double alg_i128_f64(__int128 val)
{
    bool neg = val < 0;
    unsigned __int128 mag = neg ? -(unsigned __int128)val : (unsigned __int128)val;
    double res = (double)(uint64_t)(mag >> 64) * 18446744073709551616.0 + (double)(uint64_t)mag;
    return neg ? -res : res;
}
/* The sort_combine_fn that sums the 8-byte payloads of equal keys. */
cn_status alg_sum_u64(void *ctx, uint8_t *acc, uint32_t *acc_len, const uint8_t *next, uint32_t next_len);
/* Sorter adds that spill in place when the area is full. */
cn_status alg_sort_add(struct alg_core *core, struct sorter *sorter, const uint8_t *key, uint32_t key_len,
                       const uint8_t *payload, uint32_t payload_len);

/* Emits a row and returns from the caller on CN_PENDING or an error; the caller has moved its place past the row. */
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
