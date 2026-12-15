/* The vector index's maintenance: every covered write checks the new vector against the index's dimension and metric,
 * and a build checks every covered vector; an approximate index also keeps its entries (vec_ivf.c). And its part of
 * CREATE VECTOR INDEX. */
#include <stdio.h>

#include "exec.h"
#include "fts.h"
#include "mem.h"
#include "store.h"
#include "txn.h"
#include "vec.h"
#include "vec_internal.h"

cn_status vec_refuse(const struct run_ctx *run, const struct store_owner *owner, const struct vec_spec *spec,
                     const val_ref *value, cn_status status)
{
    if (status != CN_ERR_ARGUMENT) return status;
    struct vec_query query;
    const cn_status shape = vec_query_open(&query, value, VEC_L2SQ, run);
    char reason[64];
    if (shape == CN_OK && query.dims != spec->dims)
        snprintf(reason, sizeof reason, "%u dimensions, the index has %u", query.dims, spec->dims);
    else
        snprintf(reason, sizeof reason, "%s", shape == CN_OK ? "a zero vector under cosine" : "a NaN or an infinity");
    const bool rel = owner->kind == FMT_TAG_RELATIONSHIP;
    char message[160];
    snprintf(message, sizeof message, "invalid vector for the index on %s %llu: %s", rel ? "relationship" : "node",
             (unsigned long long)(rel ? owner->rel_id : owner->node), reason);
    return base_error_set(run->error, status, 0, message);
}

/* The check of a written vector runs in on_change, which knows the owner to name; a statement that fails there rolls
 * back like any failed write. */
static cn_status vec_prepare(struct txn *, const struct cat_index *, const val_ref *, struct store_index_stmt *,
                             struct sch_wait_desc *, struct store_index_prep *)
{
    return CN_OK;
}

static cn_status vec_on_change(struct txn *txn, const struct cat_index *index, const struct store_owner *owner,
                               uint64_t, const val_ref *old_v, const val_ref *new_v, struct store_index_stmt *stmt,
                               const struct run_ctx *ctx, struct store_wstate *wst, struct sch_wait_desc *wait,
                               struct store_index_prep *prep)
{
    struct vec_spec spec;
    CN_TRY(vec_spec_decode(index->spec, &spec));
    const struct run_ctx run = {.pool = txn_env(txn)->pool, .error = ctx->error};
    cn_status status = new_v == nullptr ? CN_ERR_TYPE : vec_check(new_v, spec.dims, spec.metric, &run);
    // Other values are not vectors of this index and stay out of it, as nulls do.
    if (status != CN_ERR_TYPE) CN_TRY(vec_refuse(&run, owner, &spec, new_v, status));
    if (!(spec.flags & VEC_SPEC_APPROX)) return CN_OK;
    // The old vector leads to the leaf it leaves, which may then merge.
    const bool old_vec = old_v != nullptr && vec_check(old_v, spec.dims, spec.metric, &run) == CN_OK;
    return vec_ivf_change(txn, index, owner, old_vec ? old_v : nullptr, status == CN_OK ? new_v : nullptr, stmt, ctx,
                          wst, wait, prep);
}

static cn_status vec_flush_step(struct txn *txn, const struct cat_index *index, struct store_index_stmt *stmt,
                                const struct run_ctx *ctx, struct store_wstate *wst, struct sch_wait_desc *wait,
                                bool *done)
{
    struct vec_spec spec;
    CN_TRY(vec_spec_decode(index->spec, &spec));
    if (spec.flags & VEC_SPEC_APPROX) return vec_ivf_flush_step(txn, index, stmt, ctx, wst, wait, done);
    *done = true;
    return CN_OK;
}

static void vec_stmt_drop(struct store_index_stmt *stmt)
{
    vec_ivf_stmt_drop(stmt);
}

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

/* approx selects vec_ivf.c's build, which keeps its own state in the rest of the bytes. */
struct build_state {
    struct build_work *bld;
    bool approx;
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
    return vec_refuse(&bld->run, &bld->owner, &bld->spec, &value, status);
}

static bool approx_build(struct vec_build *build)
{
    return ((struct build_state *)(void *)build->state)->approx;
}

cn_status vec_build_open(struct vec_build *build, struct exec_ctx *exec, const struct cat_index *index)
{
    memset(build, 0, sizeof *build);
    struct vec_spec spec;
    CN_TRY(vec_spec_decode(index->spec, &spec));
    if (spec.flags & VEC_SPEC_APPROX) {
        const cn_status status = vec_ivf_build_open(build, exec, index);
        ((struct build_state *)(void *)build->state)->approx = true;
        return status;
    }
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

cn_status vec_build_step(struct vec_build *build, struct sch_wait_desc *wait, bool *done)
{
    if (approx_build(build)) return vec_ivf_build_step(build, wait, done);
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
    if (approx_build(build)) {
        vec_ivf_build_close(build);
        return;
    }
    struct build_work *bld = build_of(build);
    if (bld == nullptr) return;
    if (bld->owners_open) fts_owners_close(&bld->owners);
    mem_slab_put(bld->run.runtime, bld->run.account, bld->slab);
    memset(build, 0, sizeof *build);
}

/* ---- CREATE VECTOR INDEX ---- */

struct vec_options {
    struct exec_ctx *ctx;
    struct vec_spec spec;
};

static cn_status vec_option(void *arg, cn_slice name, const val_ref *value)
{
    struct vec_options *opts = arg;
    if (fts_option_is(name, "vector.dimensions")) {
        if (value->tag != FMT_TAG_INTEGER || value->u.i < 1 || value->u.i > UINT32_MAX)
            return fts_option_error(opts->ctx, name, "vector.dimensions must be an integer from 1 to 4294967295");
        opts->spec.dims = (uint32_t)value->u.i;
        return CN_OK;
    }
    if (fts_option_is(name, "vector.similarity_function")) {
        const cn_slice text = value->tag == FMT_TAG_STRING && value->u.s.ptr != nullptr
                                  ? (cn_slice){value->u.s.ptr, value->u.s.len}
                                  : (cn_slice){0};
        // Neo4j's euclidean ranks as squared L2 does.
        opts->spec.metric = fts_option_is(text, "cosine")                                   ? VEC_COSINE
                            : fts_option_is(text, "euclidean") || fts_option_is(text, "l2") ? VEC_L2SQ
                            : fts_option_is(text, "ip")                                     ? VEC_NEG_IP
                                                                                            : 0;
        return opts->spec.metric != 0
                   ? CN_OK
                   : fts_option_error(opts->ctx, name,
                                      "vector.similarity_function must be 'cosine', 'euclidean', 'l2' or 'ip'");
    }
    if (fts_option_is(name, "vector.approximate")) {
        if (value->tag != FMT_TAG_TRUE && value->tag != FMT_TAG_FALSE)
            return fts_option_error(opts->ctx, name, "vector.approximate must be true or false");
        opts->spec.flags = value->tag == FMT_TAG_TRUE ? VEC_SPEC_APPROX : 0;
        return CN_OK;
    }
    return fts_option_error(opts->ctx, name, "unknown index option");
}

static cn_status vec_kind_spec(struct exec_ctx *ctx, const val_ref *options, uint8_t *out, uint32_t cap, uint32_t *len)
{
    struct vec_options opts = {.ctx = ctx, .spec = {.elem = VEC_F32, .metric = VEC_COSINE}};
    CN_TRY(fts_options_read(ctx, options, vec_option, &opts));
    if (opts.spec.dims == 0) return fts_option_error(ctx, (cn_slice){0}, "a vector index needs vector.dimensions");
    if ((opts.spec.flags & VEC_SPEC_APPROX) && opts.spec.metric != VEC_L2SQ && opts.spec.metric != VEC_NEG_IP)
        return fts_option_error(ctx, (cn_slice){0},
                                "vector.approximate needs vector.similarity_function 'euclidean' or 'l2' or 'ip'");
    if (cap < VEC_SPEC_BYTES) return CN_ERR_INTERNAL;
    *len = VEC_SPEC_BYTES;
    return vec_spec_encode(&opts.spec, out);
}

static cn_status vec_kind_open(void *build, struct exec_ctx *ctx, const struct cat_index *index)
{
    return vec_build_open(build, ctx, index);
}

static cn_status vec_kind_step(void *build, struct sch_wait_desc *wait, bool *done)
{
    return vec_build_step(build, wait, done);
}

static void vec_kind_close(void *build)
{
    vec_build_close(build);
}

static_assert(sizeof(struct vec_build) <= EXEC_INDEX_BUILD_BYTES);
static const struct exec_index_kind vec_kind = {vec_kind_spec, vec_kind_open, vec_kind_step, vec_kind_close};

static const struct store_index_ops vec_ops = {
    .prepare = vec_prepare, .on_change = vec_on_change, .flush_step = vec_flush_step, .stmt_drop = vec_stmt_drop};

cn_status vec_register(struct exec_funcs *funcs)
{
    // The maintenance table is the process's, the procedures each database's.
    static bool ops_set;
    if (!ops_set) {
        CN_TRY(store_index_ops_set(CAT_INDEX_VEC, &vec_ops));
        exec_index_kind_set(CAT_INDEX_VEC, &vec_kind);
    }
    ops_set = true;
    CN_TRY(vec_search_register(funcs));
    return vec_indexes_register(funcs);
}
