/* Layer 14: graph algorithms and jobs. One task drives a run; a run is never shared between tasks. */
#ifndef CN_ALG_H
#define CN_ALG_H

#include "base.h"
#include "exec.h"
#include "pc.h"
#include "sort.h"
#include "val.h"

struct txn;
struct sch_wait_desc;
struct txn_mgr;
struct ckpt;
struct store;
struct sch;
struct tmp_space;
struct exec_funcs;
struct alg_jobs;

/* Filled by api at open, borrowed for the database's life. */
struct alg_env {
    struct txn_mgr *mgr;
    struct ckpt *ckpt;
    struct store *store;
    struct sch *sch;
    struct mem_runtime *runtime;
    struct tmp_space *temp;
    struct buf_pool *pool;
    struct alg_jobs *jobs; /* job_table_open's */
};

enum : uint32_t {
    ALG_SLABS_MIN = 6,     /* the inline Algorithm operator */
    ALG_JOB_SLABS_MIN = 8, /* a job's background grant */
    ALG_STATE_MAX = 16,    /* containers registered per run */
    ALG_COLS_MAX = 8,
    ALG_RUN_BYTES = 1024,
    ALG_EDGE_ITER_BYTES = 3072,
};

enum alg_flag : uint32_t { ALG_EXACT = 1u, ALG_APPROX = 2u, ALG_SIMPLE_VIEW = 4u };
enum alg_dir : uint8_t { ALG_DIR_OUT = 1, ALG_DIR_IN = 2, ALG_DIR_BOTH = 3 };
enum alg_mode : uint8_t { ALG_MODE_INLINE = 1, ALG_MODE_TABLE, ALG_MODE_PROPERTY, ALG_MODE_STREAM };
enum alg_job_state : uint8_t {
    ALG_JOB_RUNNING = 1,
    ALG_JOB_WAIT_ACK,
    ALG_JOB_PAUSED_DISK_FULL,
    ALG_JOB_DONE,
    ALG_JOB_FAILED,
    ALG_JOB_CANCELLED,
};

/* An output row's place: lexicographic order; minor is dense within a major. */
struct alg_pos {
    uint64_t major;
    uint64_t minor;
};

/* An output column as the function registry lists it: one value tag of 04-format.md, and null when nullable. */
#define ALG_COL(text, tag, nullable) {(text), sizeof(text) - 1, 1u << (tag) | ((nullable) ? 1u << FMT_TAG_NULL : 0u)}

/* Borrowed for the call that takes them; lists and the options map may be large values. */
struct alg_args {
    val_ref labels;  /* list of label ids, or null for every node */
    val_ref types;   /* list of type ids, or null for every relationship */
    val_ref sources; /* list of node ids, or null for every node */
    val_ref options; /* map; each algorithm's plan refuses keys it does not list */
    uint64_t graph;
    uint64_t weight_prop; /* 0: unweighted */
    uint64_t seed;
    uint8_t dir;
    uint8_t pad[7];
};

struct alg_estimate {
    uint64_t state_bytes;
    uint64_t temp_bytes;
    uint64_t page_reads_per_pass;
    uint64_t passes;  /* UINT64_MAX when data-dependent */
    uint64_t rows_hi; /* output rows, 128-bit upper bound */
    uint64_t rows_lo;
    double seconds;
    bool fits;
    bool resumable_mid_run; /* false when the whole run is one unit */
    uint8_t pad[6];
};

struct alg_run {
    alignas(8) uint8_t state[ALG_RUN_BYTES];
};

struct alg_desc {
    const char *name;
    uint32_t version;
    uint32_t flags;
    const struct func_column *cols;
    uint32_t n_cols;
    uint32_t self_bytes; /* the control block, in the run's control slab, zeroed; a state image holds it whole */
    cn_status (*plan)(struct alg_run *run, struct alg_estimate *out); /* options and sizes; reads no page */
    cn_status (*start)(struct alg_run *run);                          /* opens state; not called on restore */
    cn_status (*step)(struct alg_run *run, struct sch_wait_desc *wait, bool *done); /* one bounded turn */
};

/* Receives each row once, in position order. CN_PENDING: the row is taken and the sink is full. */
struct alg_sink {
    cn_status (*row)(void *ctx, struct alg_pos pos, const val_ref *row, uint32_t n_cols);
    void *ctx;
};

/* view: the input snapshot; ctx: the grant, temp space, pool, cancel flag and error; budget: slabs of ctx's account
 * the run may hold, at least ALG_SLABS_MIN. */
struct alg_input {
    struct txn *view;
    struct run_ctx *ctx;
    uint32_t budget_slabs;
};

/* The roster entry by name; nullptr when none. A lint fails the build if an ALG_APPROX entry has a roster name. */
const struct alg_desc *alg_find(cn_slice name);
cn_status alg_estimate(const struct alg_desc *desc, const struct alg_args *args, const struct alg_input *input,
                       struct alg_estimate *out);

/* Errors of every run call: CN_ERR_TEMP_FULL, CN_ERR_CORRUPT_TEMP, the I/O errors, CN_ERR_CANCELLED, CN_ERR_ARGUMENT
 * naming the element (weights, options), the store errors; CN_WAIT with wait armed; CN_PENDING from the sink. */
cn_status alg_run_open(struct alg_run *run, const struct alg_desc *desc, const struct alg_args *args,
                       const struct alg_input *input, const struct alg_sink *sink);
cn_status alg_run_step(struct alg_run *run, struct sch_wait_desc *wait, bool *done);
/* Every registered container to its pages or park image; no slab held after. Idempotent. */
cn_status alg_run_park(struct alg_run *run);
cn_status alg_run_unpark(struct alg_run *run, uint32_t slabs);
/* Frees every container, stream and slab; safe zeroed, failed or parked; never writes the error. */
void alg_run_close(struct alg_run *run);

/* For the algorithm's own code, inside plan, start and step. */
void *alg_self(struct alg_run *run);
const struct alg_args *alg_args_of(const struct alg_run *run);
cn_status alg_emit(struct alg_run *run, const val_ref *row, uint32_t n_cols); /* taken; CN_PENDING: return now */
void alg_unit_end(struct alg_run *run); /* major + 1 and minor 0 when the unit emitted a row; a job may checkpoint */
/* In-grant when n fits the budget left, else paged. persist: saved and restored by job checkpoints. */
cn_status alg_state_array(struct alg_run *run, struct pc_array *arr, uint64_t n, uint32_t elem_size, bool persist);
cn_status alg_state_pq(struct alg_run *run, struct pc_pq *heap, uint32_t elem_size);
cn_status alg_state_sorter(struct alg_run *run, struct sorter *sorter, const struct sort_spec *spec);
cn_status alg_state_stream(struct alg_run *run, struct tmp_stream *stream, enum tmp_mode mode);
void alg_state_close(struct alg_run *run, void *handle); /* any handle registered above */

uint64_t alg_node_count(const struct alg_run *run);
cn_status alg_node_rank(struct alg_run *run, uint64_t node, uint64_t *rank); /* CN_ERR_NOT_FOUND outside the view */
cn_status alg_node_id(struct alg_run *run, uint64_t rank, uint64_t *node);

struct alg_edge {
    uint64_t src; /* ranks */
    uint64_t dst;
    uint64_t rel_id; /* UINT64_MAX in the simple view */
    uint64_t type;
    val_ref weight; /* null when unweighted; integer, decimal or float, checked per algorithm */
};
struct alg_edge_iter {
    alignas(8) uint8_t state[ALG_EDGE_ITER_BYTES];
};
/* rank UINT64_MAX scans every relationship of the view. Adjacency order: (type, neighbour id, rel_id); in the simple
 * view, neighbour rank. Takes one slab until closed; keeps keys, not pages, between turns. */
cn_status alg_edges_open(struct alg_run *run, struct alg_edge_iter *iter, uint64_t rank, uint8_t dir);
cn_status alg_edges_next(struct alg_edge_iter *iter, struct sch_wait_desc *wait, struct alg_edge *out); /* CN_EOF */
void alg_edges_close(struct alg_edge_iter *iter);

/* Jobs. Submission is an autocommit checkpoint commit with a durable pin; CN_ERR_BUSY past 4 pins,
 * CN_ERR_SEMANTIC inside an explicit transaction. */
struct alg_job_opts {
    uint8_t mode; /* ALG_MODE_TABLE, _PROPERTY or _STREAM */
    bool resumable;
    uint8_t pad[6];
    uint64_t property; /* ALG_MODE_PROPERTY: the property key written */
};
struct alg_job_status {
    struct alg_pos acked;
    uint64_t units_done;
    uint64_t units_total; /* UINT64_MAX: unknown */
    uint64_t rows_hi;
    uint64_t rows_lo;
    uint64_t bytes_read;
    uint64_t bytes_written;
    uint64_t temp_bytes;
    uint64_t state_bytes;
    uint64_t pinned_bytes;
    uint8_t state;
    uint8_t pad[7];
};
/* From algo.submit inside its autocommit statement: the KS_JOB row and the pin go into txn, so its commit is the
 * submission commit, and a task slot is reserved for txn until job_after_commit; CN_ERR_BUSY when none is free. ctx is
 * the statement's. *job and wst are zeroed before the first call; after CN_WAIT the caller calls again with both as
 * they are. */
cn_status job_submit(struct txn *txn, struct run_ctx *ctx, const struct alg_env *env, const struct alg_desc *desc,
                     const struct alg_args *args, const struct alg_job_opts *opts, struct store_wstate *wst,
                     struct sch_wait_desc *wait, uint64_t *job);
enum : uint32_t { ALG_JOB_TABLE_SLABS = 2 };
/* The job tasks' table, in env->jobs: api, at open before job_resume_all, and at close, which cancels and waits. Its
 * account of ALG_JOB_TABLE_SLABS is part of the minimum limit. */
cn_status job_table_open(struct alg_env *env);
void job_table_close(struct alg_env *env);
/* api, after the commit outcome of every autocommit statement and before txn_end, txn_rollback or txn_abandon, on
 * any thread: committed is true only when ckpt_commit returned CN_OK. It starts the task of each job txn submitted, in
 * the slot job_submit reserved for it, or frees those slots. A job whose commit returned CN_COMMIT_UNKNOWN and did
 * commit waits for job_resume_all at the next open; one whose task fails to start stays RUNNING until algo.resume. */
void job_after_commit(const struct alg_env *env, const struct txn *txn, bool committed);
/* The procedures', each in its statement's txn and ctx. status reads the row as of the last checkpoint. ack puts the
 * position under KS_JOBSTATE(job, "ack") in txn, wst as for job_submit. resume: CN_ERR_JOB_VERSION unless restart,
 * CN_ERR_ARGUMENT for a job that ended. drop ends the job, deletes its rows and drops its pin: CN_WAIT until its task
 * has done so. */
cn_status job_status(struct txn *txn, struct run_ctx *ctx, const struct alg_env *env, uint64_t job,
                     struct alg_job_status *out);
cn_status job_ack(struct txn *txn, const struct alg_env *env, uint64_t job, struct alg_pos pos,
                  struct store_wstate *wst, struct sch_wait_desc *wait);
cn_status job_resume(struct txn *txn, struct run_ctx *ctx, const struct alg_env *env, uint64_t job, bool restart);
cn_status job_cancel(const struct alg_env *env, uint64_t job);
cn_status job_drop(const struct alg_env *env, uint64_t job, struct sch_wait_desc *wait);
cn_status job_resume_all(const struct alg_env *env); /* after recovery, before statements, on a worker */

/* Registers the Algorithm operator kind, and the roster and the job procedures in one database's funcs; api, before
 * the workers start. */
cn_status alg_register(struct exec_funcs *funcs);

#endif
