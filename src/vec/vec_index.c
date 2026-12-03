/* The vector index's maintenance: version 1 keeps no index entries (searches are exact scans), so a covered write
 * only checks the new vector against the index's dimension and metric, and a build checks every covered vector. */
#include <stdio.h>

#include "exec.h"
#include "fts.h"
#include "mem.h"
#include "store.h"
#include "txn.h"
#include "vec.h"
#include "vec_internal.h"

static cn_status vec_prepare(struct txn *txn, const struct cat_index *index, const val_ref *new_v,
                             struct store_index_stmt *, struct sch_wait_desc *, struct store_index_prep *)
{
    if (new_v == nullptr) return CN_OK;
    struct vec_spec spec;
    CN_TRY(vec_spec_decode(index->spec, &spec));
    const struct run_ctx run = {.pool = txn_env(txn)->pool};
    cn_status status = vec_check(new_v, spec.dims, spec.metric, &run);
    // Other values are not vectors of this index and stay out of it, as nulls do.
    return status == CN_ERR_TYPE ? CN_OK : status;
}

static cn_status vec_on_change(struct txn *, const struct cat_index *, const struct store_owner *, uint64_t,
                               const val_ref *, const val_ref *, struct store_index_stmt *, const struct run_ctx *,
                               struct store_wstate *, struct sch_wait_desc *, struct store_index_prep *)
{
    return CN_OK;
}

static cn_status vec_flush_step(struct txn *, const struct cat_index *, struct store_index_stmt *,
                                const struct run_ctx *, struct store_wstate *, struct sch_wait_desc *, bool *done)
{
    *done = true;
    return CN_OK;
}

static void vec_stmt_drop(struct store_index_stmt *) {}

/* ---- builds ---- */

enum : uint32_t { STEP_OWNERS = 256 };

struct build_work {
    struct fts_owners owners;
    struct run_ctx run;
    mem_slab slab;
    struct txn *txn;
    const struct cat_index *index;
    struct store_owner owner;
    struct vec_spec spec;
    bool owners_open;
};
static_assert(sizeof(struct build_work) <= MEM_SLAB_BYTES);

struct build_state {
    struct build_work *bld;
};
static_assert(sizeof(struct build_state) <= sizeof(struct vec_build));

static struct build_work *build_of(struct vec_build *build)
{
    return ((struct build_state *)(void *)build->state)->bld;
}

static cn_status check_prop(void *arg, uint64_t prop, cn_slice value_enc, bool is_lob)
{
    struct build_work *bld = arg;
    if (prop != bld->index->props[0]) return CN_OK;
    val_ref value = {.tag = FMT_TAG_LOB_REF};
    if (is_lob) {
        lob_loc loc;
        CN_TRY(store_row_lob(bld->txn, value_enc, &loc));
        memcpy(value.u.raw, &loc, sizeof loc);
    } else {
        base_cursor cur = {value_enc.ptr, value_enc.ptr + value_enc.len};
        if (!val_decode(&cur, &value) || cur.p != cur.end) return CN_ERR_CORRUPT_PAGE;
    }
    const cn_status status = vec_check(&value, bld->spec.dims, bld->spec.metric, &bld->run);
    // Other values are not vectors of this index and stay out of it, as nulls do.
    if (status == CN_ERR_TYPE) return CN_OK;
    if (status == CN_ERR_ARGUMENT) {
        const bool rel = bld->owner.kind == FMT_TAG_RELATIONSHIP;
        char message[96];
        snprintf(message, sizeof message, "invalid vector for the index on %s %llu", rel ? "relationship" : "node",
                 (unsigned long long)(rel ? bld->owner.rel_id : bld->owner.node));
        return base_error_set(bld->run.error, status, 0, message);
    }
    return status;
}

cn_status vec_build_open(struct vec_build *build, struct exec_ctx *exec, const struct cat_index *index)
{
    memset(build, 0, sizeof *build);
    struct vec_spec spec;
    CN_TRY(vec_spec_decode(index->spec, &spec));
    if (index->n_props != 1) return CN_ERR_ARGUMENT;
    mem_slab slab;
    CN_TRY(mem_slab_get(exec->run.runtime, exec->run.account, &slab));
    struct build_work *bld = slab.ptr;
    memset(bld, 0, sizeof *bld);
    bld->run = exec->run;
    bld->slab = slab;
    bld->txn = exec->txn;
    bld->index = index;
    bld->spec = spec;
    ((struct build_state *)(void *)build->state)->bld = bld;
    const cn_status status = fts_owners_open(&bld->owners, bld->txn, &bld->run, index);
    bld->owners_open = status == CN_OK;
    if (status != CN_OK) vec_build_close(build);
    return status;
}

cn_status vec_build_step(struct vec_build *build, struct sch_wait_desc *, bool *done)
{
    struct build_work *bld = build_of(build);
    *done = false;
    for (uint32_t item = 0; item < STEP_OWNERS; item++) {
        const cn_status status = fts_owners_next(&bld->owners, &bld->owner);
        if (status == CN_EOF) {
            fts_owners_close(&bld->owners);
            bld->owners_open = false;
            *done = true;
            return CN_OK;
        }
        CN_TRY(status);
        CN_TRY(store_element_props(bld->txn, &bld->owner, check_prop, bld));
    }
    return CN_OK;
}

void vec_build_close(struct vec_build *build)
{
    struct build_work *bld = build_of(build);
    if (bld == nullptr) return;
    if (bld->owners_open) fts_owners_close(&bld->owners);
    mem_slab_put(bld->run.runtime, bld->run.account, bld->slab);
    memset(build, 0, sizeof *build);
}

static const struct store_index_ops vec_ops = {
    .prepare = vec_prepare, .on_change = vec_on_change, .flush_step = vec_flush_step, .stmt_drop = vec_stmt_drop};

cn_status vec_register(struct exec_funcs *funcs)
{
    // The maintenance table is the process's, the procedures each database's.
    static bool ops_set;
    if (!ops_set) CN_TRY(store_index_ops_set(CAT_INDEX_VEC, &vec_ops));
    ops_set = true;
    return vec_search_register(funcs);
}
