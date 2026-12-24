#include "refused.h"

#include "bt.h"
#include "fts_internal.h"
#include "mem.h"
#include "sort.h"
#include "txn.h"

// The source defines these: here under other names, beside the library's.
#pragma clang diagnostic ignored "-Wmissing-prototypes"
#define fts_build_open  refused_build_open
#define fts_build_step  refused_build_step
#define fts_build_close refused_build_close
#define fts_register    refused_register
// Called above its definition.
void fts_build_close(struct fts_build *build);

#define tmp_stream_read(...)  (refuse() ? CN_ERR_NO_FRAME : tmp_stream_read(__VA_ARGS__))
#define sort_add(...)         (refuse() ? CN_ERR_NO_FRAME : sort_add(__VA_ARGS__))
#define sort_finish_step(...) (refuse() ? CN_ERR_NO_FRAME : sort_finish_step(__VA_ARGS__))
#define sort_next(...)        (refuse() ? CN_ERR_NO_FRAME : sort_next(__VA_ARGS__))
#define fts_point_read(...)   (refuse() ? CN_ERR_NO_FRAME : fts_point_read(__VA_ARGS__))
#define store_intern_n(...)   (refuse() ? CN_ERR_NO_FRAME : store_intern_n(__VA_ARGS__))
#define store_put(...)        (refuse() ? CN_ERR_NO_FRAME : store_put(__VA_ARGS__))
#define store_del(...)        (refuse() ? CN_ERR_NO_FRAME : store_del(__VA_ARGS__))
#define store_add(...)        (refuse() ? CN_ERR_NO_FRAME : store_add(__VA_ARGS__))

#include "fts_index.c" // NOLINT(bugprone-suspicious-include)

cn_status refused_fts_flush(struct txn *txn, const struct cat_index *index, struct store_index_stmt *stmt,
                            const struct run_ctx *ctx, struct store_wstate *wst, struct sch_wait_desc *wait, bool *done)
{
    return fts_flush_step(txn, index, stmt, ctx, wst, wait, done);
}
