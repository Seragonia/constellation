/* opt.h is layer 12. It runs in the compile task, except the Analyze operator, which runs in a statement. */
#ifndef CN_OPT_H
#define CN_OPT_H

#include "base.h"
#include "exec.h"
#include "plan.h"
#include "store.h"

enum : uint32_t {
    OPT_REWRITES_OFF = 1u << 0, /* binder order, binary cycle plans, logical access paths: the oracle plan */
    OPT_PASS_MAX = 8,
    OPT_MULTIWAY_RANGES = 4,
    OPT_STALE_FACTOR = 4,
    OPT_SAMPLE_ROWS = 1000000,
    OPT_HIST_BUCKETS = 64,
    OPT_HIST_MCV = 16,
    OPT_HIST_ROW_BYTES = 56,
};

/* Sampled statistics in KS_HIST; the exact counts are the STAT_* of store.h. */
enum : uint8_t {
    HIST_PROP = 1,          /* key, type class, element kind */
    HIST_DEGREE = 2,        /* label (0 any), type, direction */
    HIST_TRIPLE = 3,        /* source label, type, target label */
    HIST_PRED_DISTINCT = 4, /* predicate, 1 subject or 2 object */
    HIST_CLUSTER = 5,       /* keyspace, key */
};

/* Device and row constants from the database settings, all positive and finite. */
struct opt_costs {
    double t_rand_us;          /* 100 */
    double seq_bytes_per_us;   /* 3 GiB/s */
    double write_bytes_per_us; /* 2 GiB/s */
    double t_row_stream_us;    /* 0.05 */
    double t_row_sort_us;      /* 0.2 */
};

struct opt_env {
    struct txn *txn;     /* snapshot for counts, KS_HIST and the catalog */
    struct run_ctx *run; /* the compile task's: KS_HIST iterators take their slab from its account */
    uint64_t graph;
    const struct opt_costs *costs;
    uint32_t flags; /* OPT_REWRITES_OFF */
    uint32_t pad;
    const struct exec_funcs *funcs; /* the statement's registry, or null: no rewrite then reads a call's function */
};

struct opt {
    alignas(8) uint8_t state[512];
}; /* zeroed is closed */

/* The logical plan must have passed plan_validate and plan_place_eager. It stays unchanged. */
cn_status opt_open(struct opt *opt, struct plan_arena *arena, plan_ref logical_root, const struct opt_env *env);
/* One compile turn: at most 256 plan nodes or candidates. It returns holding no pin and no open iterator. */
cn_status opt_step(struct opt *opt, bool *done);
plan_ref opt_result(const struct opt *opt); /* physical root once done, else 0 */
void opt_close(struct opt *opt);            /* safe zeroed or failed; frees no arena page; never writes the error */

/* Plan cache hit: rechecks the counts a physical plan recorded. *pos starts at 0 and is UINT64_MAX when done;
 *stale becomes true when one count moved past OPT_STALE_FACTOR or an unknown name now resolves. One turn per call. */
cn_status opt_fresh_step(struct plan_arena *arena, plan_ref physical_root, struct txn *txn, uint64_t graph,
                         uint64_t *pos, bool *stale);

/* Registers the Analyze operator (PLAN_OP_ANALYZE) with exec_op_register. Called from api/modules.c, before the workers
 * start. */
cn_status opt_register(void);

#endif
