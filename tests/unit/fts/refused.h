/* The search and maintenance sources built once more for the tests, where a counted call of a layer below answers
 * CN_ERR_NO_FRAME, as it does when every frame of the cache is busy. */
#ifndef CN_FTS_REFUSED_H
#define CN_FTS_REFUSED_H

#include "exec.h"
#include "fts.h"
#include "store.h"
#include "vec_internal.h"

/* The call numbered at is refused, or every one numbered a multiple of every. */
struct refusal {
    uint64_t at, every, calls, hits;
};
extern struct refusal refusal;
bool refuse(void);
/* status, or the refusal in its place. */
cn_status refused(cn_status status);

cn_status refused_probe_open(struct vec_probe *probe, struct txn *txn, struct run_ctx *run,
                             const struct cat_index *index, const struct vec_query *query, uint64_t k, uint64_t nprobe);
cn_status refused_probe_next(struct vec_probe *probe, const struct vec_topk *topk, struct store_owner *owner);
bool refused_probe_cut(const struct vec_probe *probe);
void refused_probe_close(struct vec_probe *probe);
cn_status refused_vec_flush(struct txn *txn, const struct cat_index *index, struct store_index_stmt *stmt,
                            const struct run_ctx *ctx, struct store_wstate *wst, struct sch_wait_desc *wait,
                            bool *done);
cn_status refused_owners_open(struct fts_owners *walk, struct txn *txn, const struct run_ctx *ctx,
                              const struct cat_index *index);
cn_status refused_owners_next(struct fts_owners *walk, struct store_owner *out);
void refused_owners_close(struct fts_owners *walk);
/* The fts.* procedures. */
cn_status refused_search_register(struct exec_funcs *funcs);
/* The vector.* procedures. */
cn_status refused_vec_search_register(struct exec_funcs *funcs);
cn_status refused_fts_flush(struct txn *txn, const struct cat_index *index, struct store_index_stmt *stmt,
                            const struct run_ctx *ctx, struct store_wstate *wst, struct sch_wait_desc *wait,
                            bool *done);

#endif
