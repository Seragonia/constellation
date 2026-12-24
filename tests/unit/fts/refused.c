#include "refused.h"

#include <math.h>
#include <string.h>

#include "fts_internal.h"
#include "mem.h"
#include "pc.h"
#include "sort.h"
#include "tmp.h"
#include "txn.h"

struct refusal refusal;

bool refuse(void)
{
    refusal.calls++;
    const bool hit = refusal.calls == refusal.at || (refusal.every != 0 && refusal.calls % refusal.every == 0);
    refusal.hits += hit;
    return hit;
}

cn_status refused(cn_status status)
{
    return refuse() ? CN_ERR_NO_FRAME : status;
}

/* The iterator has read rows that it does not give. */
static cn_status next_rows_refused(struct store_iter *iter, const struct store_rows **out)
{
    const struct store_rows *rows = nullptr;
    const cn_status status = store_iter_next_rows(iter, &rows);
    if (refuse()) return CN_ERR_NO_FRAME;
    if (status == CN_OK) *out = rows;
    return status;
}

// The sources define these: here under other names, beside the library's.
#pragma clang diagnostic ignored "-Wmissing-prototypes"
#define fts_owners_open     refused_owners_open
#define fts_owners_next     refused_owners_next
#define fts_owners_close    refused_owners_close
#define fts_index_find      refused_index_find
#define fts_proc_register   refused_proc_register
#define fts_search_register refused_search_register
#define vec_ivf_change      refused_ivf_change
#define vec_ivf_flush_step  refused_vec_flush
#define vec_ivf_stmt_drop   refused_ivf_stmt_drop
#define vec_ivf_build_open  refused_ivf_build_open
#define vec_ivf_build_step  refused_ivf_build_step
#define vec_ivf_build_close refused_ivf_build_close
#define vec_probe_open      refused_probe_open
#define vec_probe_next      refused_probe_next
#define vec_probe_cut       refused_probe_cut
#define vec_probe_close     refused_probe_close
// Called above its definition.
void vec_ivf_build_close(struct vec_build *build);

#define store_iter_next_rows next_rows_refused
// A refused cursor has read a hit that it does not give; the other calls refused did nothing.
#define fts_query_step(...)     refused(fts_query_step(__VA_ARGS__))
#define fts_query_next(...)     refused(fts_query_next(__VA_ARGS__))
#define store_iter_open(...)    (refuse() ? CN_ERR_NO_FRAME : store_iter_open(__VA_ARGS__))
#define store_name_find(...)    (refuse() ? CN_ERR_NO_FRAME : store_name_find(__VA_ARGS__))
#define store_catalog_get(...)  (refuse() ? CN_ERR_NO_FRAME : store_catalog_get(__VA_ARGS__))
#define store_put(...)          (refuse() ? CN_ERR_NO_FRAME : store_put(__VA_ARGS__))
#define store_put_raw(...)      (refuse() ? CN_ERR_NO_FRAME : store_put_raw(__VA_ARGS__))
#define store_del(...)          (refuse() ? CN_ERR_NO_FRAME : store_del(__VA_ARGS__))
#define pc_array_open(...)      (refuse() ? CN_ERR_NO_FRAME : pc_array_open(__VA_ARGS__))
#define pc_array_get(...)       (refuse() ? CN_ERR_NO_FRAME : pc_array_get(__VA_ARGS__))
#define pc_array_set(...)       (refuse() ? CN_ERR_NO_FRAME : pc_array_set(__VA_ARGS__))
#define pc_array_read_run(...)  (refuse() ? CN_ERR_NO_FRAME : pc_array_read_run(__VA_ARGS__))
#define pc_array_write_run(...) (refuse() ? CN_ERR_NO_FRAME : pc_array_write_run(__VA_ARGS__))
#define fts_query_open(...)     (refuse() ? CN_ERR_NO_FRAME : fts_query_open(__VA_ARGS__))
#define fts_query_owner(...)    (refuse() ? CN_ERR_NO_FRAME : fts_query_owner(__VA_ARGS__))
#define fts_topk_open(...)      (refuse() ? CN_ERR_NO_FRAME : fts_topk_open(__VA_ARGS__))
#define fts_topk_add(...)       (refuse() ? CN_ERR_NO_FRAME : fts_topk_add(__VA_ARGS__))
#define fts_topk_next(...)      (refuse() ? CN_ERR_NO_FRAME : fts_topk_next(__VA_ARGS__))

// NOLINTBEGIN(bugprone-suspicious-include)
#include "fts_proc.c"
#include "fts_scan.c"
#include "vec_ivf.c"
// NOLINTEND(bugprone-suspicious-include)
