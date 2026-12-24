#include "exec_internal.h"
#include "sort.h"

#include <math.h>
#include <stdckdint.h>
#include <string.h>

/* Gremlin's sample(n) and fold(seed, operator) aggregates. */

enum : uint32_t { LANG_GREMLIN = 4 };

static cn_status empty_list(struct exec_ctx *, val_ref *out)
{
    static const uint8_t body[2] = {0, 0};
    *out = (val_ref){.tag = FMT_TAG_LIST, .u.s = {body, sizeof body}};
    return CN_OK;
}

/* sample(value, n[, weight]): Efraimidis and Spirakis's weighted sampling without replacement. For each value, sample
 * draws key log(u) / weight as it is encountered, and the n largest keys win; a weight of zero or less comes after all
 * the others, and as in TinkerPop a null one is an error only when there are more than n values. sample(value, n,
 * weight, seed, number) under SeedStrategy stores the weight as the key, and draws it at the end, as TinkerPop's
 * SampleGlobalStep does, from the step's seeded stream. */
struct sample_state {
    struct fn_out pairs; /* key, value, key, value, ... */
    struct fn_out result;
    int64_t want;
    int64_t seed;
    int32_t number; /* < 0: not seeded */
    bool null_weight;
};
static_assert(sizeof(struct sample_state) <= SORT_COMBINE_MAX);

static void sample_init(struct exec_ctx *, uint8_t *state)
{
    memset(state, 0, sizeof(struct sample_state));
    ((struct sample_state *)(void *)state)->number = -1;
}

static cn_status sample_step(struct exec_ctx *ctx, uint8_t *state, const val_ref *args, uint32_t n)
{
    struct sample_state *sample = (struct sample_state *)(void *)state;
    if (args[1].tag != FMT_TAG_INTEGER) return fn_type_error(ctx);
    if (args[1].u.i < 0) return fn_value_error(ctx);
    sample->want = args[1].u.i;
    double weight = 1;
    if (n > 2 && args[2].tag == FMT_TAG_UNBOUND) return CN_OK; // the by() gave nothing: the traverser is dropped
    const bool no_weight = n > 2 && fn_is_null(&args[2]);
    sample->null_weight = sample->null_weight || no_weight;
    if (n > 2 && !no_weight && !fn_number(&args[2], &weight)) return fn_type_error(ctx);
    if (no_weight || !(weight > 0)) weight = 0;
    if (n == 4 || (n == 5 && (args[3].tag != FMT_TAG_INTEGER || args[4].tag != FMT_TAG_INTEGER)))
        return fn_type_error(ctx);
    if (n == 5) {
        sample->seed = args[3].u.i;
        sample->number = (int32_t)args[4].u.i;
    }
    val_ref key = {.tag = FMT_TAG_FLOAT, .u.f = weight};
    if (n < 5 && weight == 0)
        key.u.f = -INFINITY;
    else if (n < 5)
        key.u.f = log((double)((fn_rand_u64(ctx) >> 11) + 1) * 0x1p-53) / weight; // a draw in (0, 1]
    if (sample->pairs.ctx == nullptr) fn_out_init(&sample->pairs, ctx, FMT_TAG_LIST);
    CN_TRY(fn_out_item(&sample->pairs, &key));
    return fn_out_item(&sample->pairs, &args[0]);
}

/* The pair following (key, index) in descending key order, with ties in input order; *found is false past the last
 * pair. */
static cn_status sample_next(struct exec_ctx *ctx, const val_ref *pairs, double key, uint64_t index, double *best_key,
                             uint64_t *best, bool *found)
{
    struct fn_iter iter = {0};
    val_ref unused, item;
    *found = false;
    CN_TRY(fn_iter_open(&iter, ctx, pairs));
    cn_status status = CN_OK;
    for (uint64_t i = 0; status == CN_OK && (status = fn_iter_next(&iter, &unused, &item)) == CN_OK; i++) {
        if (i % 2 == 1) {
            fn_item_drop(ctx, &item);
            continue;
        }
        double k = item.u.f;
        bool after = k < key || (k == key && i / 2 > index);
        bool better = !*found || k > *best_key || (k == *best_key && i / 2 < *best);
        if (after && better) {
            *found = true;
            *best_key = k;
            *best = i / 2;
        }
    }
    fn_iter_close(&iter);
    return status == CN_EOF ? CN_OK : status;
}

static cn_status sample_take(struct exec_ctx *ctx, const val_ref *pairs, uint64_t index, struct fn_out *out)
{
    struct fn_iter iter = {0};
    val_ref unused, item;
    CN_TRY(fn_iter_open(&iter, ctx, pairs));
    cn_status status = CN_OK;
    for (uint64_t i = 0; status == CN_OK && (status = fn_iter_next(&iter, &unused, &item)) == CN_OK; i++) {
        if (i == 2 * index + 1) status = fn_out_item(out, &item);
        fn_item_drop(ctx, &item);
        if (i == 2 * index + 1) break;
    }
    fn_iter_close(&iter);
    return status == CN_EOF ? CN_ERR_INTERNAL : status;
}

/* One pass through SampleGlobalStep's draws over the values that have not yet been taken, in order. The first one whose
 * weight over the weight left is bigger than nextDouble() will be taken and its weight will be nulled in *pairs. The
 * weight left begins at the whole weight, taken values included, as TinkerPop counts it. Once no value with a weight is
 * left (TinkerPop would draw forever), the first of the others is taken. */
static cn_status sample_pass(struct exec_ctx *ctx, struct sample_state *sample, double total, uint64_t *weighted,
                             val_ref *pairs, bool *drew)
{
    const val_ref seed = {.tag = FMT_TAG_INTEGER, .u.i = sample->seed};
    const val_ref number = {.tag = FMT_TAG_INTEGER, .u.i = sample->number};
    struct fn_iter iter = {0};
    struct fn_out next;
    val_ref unused, weight = {.tag = FMT_TAG_NULL}, item;
    double left = total;
    *drew = false;
    CN_TRY(fn_iter_open(&iter, ctx, pairs));
    fn_out_init(&next, ctx, FMT_TAG_LIST);
    cn_status status = CN_OK;
    for (uint64_t i = 0; status == CN_OK && (status = fn_iter_next(&iter, &unused, &item)) == CN_OK; i++) {
        if (i % 2 == 0) {
            weight = item; // a float, or null once taken
            continue;
        }
        if (!*drew && weight.tag == FMT_TAG_FLOAT) {
            double u = 0;
            status = fn_seeded_double(ctx, &seed, &number, &u);
            *drew = status == CN_OK && (*weighted == 0 || u <= weight.u.f / left);
            left -= weight.u.f;
            if (*drew) {
                *weighted -= weight.u.f > 0;
                status = fn_out_item(&sample->result, &item);
                weight = (val_ref){.tag = FMT_TAG_NULL};
            }
        }
        if (status == CN_OK) status = fn_out_item(&next, &weight);
        if (status == CN_OK) status = fn_out_item(&next, &item);
        fn_item_drop(ctx, &item);
    }
    fn_iter_close(&iter);
    if (status != CN_EOF) {
        fn_out_close(&next);
        return status;
    }
    fn_item_drop(ctx, pairs);
    *pairs = (val_ref){.tag = FMT_TAG_NULL};
    CN_TRY(fn_out_keep(&next, pairs));
    if (pairs->tag == FMT_TAG_LIST) {
        // The bytes must outlive the inline buffer in next, because the following draw reads them.
        memcpy(sample->pairs.buf, pairs->u.s.ptr, pairs->u.s.len);
        pairs->u.s.ptr = sample->pairs.buf;
    }
    return CN_OK;
}

/* SampleGlobalStep's draws: when there are no more values than wanted, all are kept in order; otherwise passes run
 * until enough are taken, in the order drawn. */
static cn_status sample_seeded(struct exec_ctx *ctx, struct sample_state *sample, val_ref *pairs)
{
    struct fn_iter iter = {0};
    val_ref unused, item;
    double total = 0;
    uint64_t weighted = 0;
    CN_TRY(fn_iter_open(&iter, ctx, pairs));
    bool all = iter.count / 2 <= (uint64_t)sample->want;
    cn_status status = CN_OK;
    for (uint64_t i = 0; status == CN_OK && (status = fn_iter_next(&iter, &unused, &item)) == CN_OK; i++) {
        if (i % 2 == 0) {
            total += item.u.f;
            weighted += item.u.f > 0;
        } else if (all) {
            status = fn_out_item(&sample->result, &item);
        }
        fn_item_drop(ctx, &item);
    }
    fn_iter_close(&iter);
    if (status != CN_EOF) return status;
    for (int64_t taken = 0; !all && taken < sample->want;) {
        bool drew = false;
        CN_TRY(sample_pass(ctx, sample, total, &weighted, pairs, &drew));
        taken += drew;
    }
    return CN_OK;
}

static cn_status sample_finalize(struct exec_ctx *ctx, const uint8_t *state, val_ref *out)
{
    struct sample_state *sample = (struct sample_state *)(void *)(uint8_t *)state;
    if (sample->null_weight && sample->pairs.count / 2 > (uint64_t)sample->want) return fn_type_error(ctx);
    if (sample->pairs.ctx == nullptr) fn_out_init(&sample->pairs, ctx, FMT_TAG_LIST);
    fn_out_init(&sample->result, ctx, FMT_TAG_LIST);
    val_ref pairs = {.tag = FMT_TAG_NULL};
    cn_status status = fn_out_keep(&sample->pairs, &pairs);
    if (status == CN_OK && sample->number >= 0) status = sample_seeded(ctx, sample, &pairs);
    double key = INFINITY; // every key is at most 0
    uint64_t index = 0;
    bool found = true;
    for (int64_t taken = 0; status == CN_OK && sample->number < 0 && taken < sample->want; taken++) {
        double best_key = 0;
        uint64_t best = 0;
        status = sample_next(ctx, &pairs, key, index, &best_key, &best, &found);
        if (status != CN_OK || !found) break;
        status = sample_take(ctx, &pairs, best, &sample->result);
        key = best_key;
        index = best;
    }
    fn_item_drop(ctx, &pairs);
    if (status != CN_OK) {
        fn_out_close(&sample->result);
        return status;
    }
    return fn_out_keep(&sample->result, out);
}

static void sample_close(struct exec_ctx *, uint8_t *state)
{
    struct sample_state *sample = (struct sample_state *)(void *)state;
    fn_out_close(&sample->pairs);
    fn_out_close(&sample->result);
}

static const struct exec_agg_vtab sample_vt = {sizeof(struct sample_state),
                                               sample_init,
                                               sample_step,
                                               nullptr,
                                               sample_finalize,
                                               empty_list,
                                               sample_close,
                                               nullptr,
                                               nullptr,
                                               nullptr};

/* fold(value, seed, operator): reduces the seed through the operator with each value. With a list seed, addAll appends
 * the values' items; with a map seed, it merges the maps through the group aggregate, and later keys win. Any other
 * operator keeps a number or boolean and runs the registry's operator. */
enum : uint8_t { FOLD_START, FOLD_SCALAR, FOLD_LIST, FOLD_MAP };

struct fold_state {
    uint8_t mode;
    uint8_t pad[7];
    val_ref acc;
    char op[16];
    union {
        struct fn_out list;
        uint8_t group[SORT_COMBINE_MAX - 96];
    } u;
};
static_assert(sizeof(struct fold_state) <= SORT_COMBINE_MAX);

static const struct exec_agg_vtab *group_vt(struct exec_ctx *ctx)
{
    const struct func_entry *entry = nullptr;
    if (exec_func_find(ctx->funcs, LANG_GREMLIN, (cn_slice){(const uint8_t *)"group", 5}, 2, &entry) != CN_OK)
        return nullptr;
    return entry->impl;
}

static void fold_init(struct exec_ctx *, uint8_t *state)
{
    memset(state, 0, sizeof(struct fold_state));
}

/* Adds a list's items to the list, or a map's entries to the group state. */
static cn_status fold_add(struct exec_ctx *ctx, struct fold_state *fold, const val_ref *value)
{
    uint8_t tag = fn_tag(value);
    if (fold->mode == FOLD_LIST ? tag != FMT_TAG_LIST : tag != FMT_TAG_MAP) return fn_type_error(ctx);
    const struct exec_agg_vtab *group = fold->mode == FOLD_MAP ? group_vt(ctx) : nullptr;
    if (fold->mode == FOLD_MAP && group == nullptr) return CN_ERR_INTERNAL;
    struct fn_iter iter = {0};
    val_ref key, item;
    CN_TRY(fn_iter_open(&iter, ctx, value));
    cn_status status = CN_OK;
    while (status == CN_OK && (status = fn_iter_next(&iter, &key, &item)) == CN_OK) {
        if (fold->mode == FOLD_LIST) {
            status = fn_out_item(&fold->u.list, &item);
        } else {
            const val_ref entry[2] = {key, item};
            status = group->step(ctx, fold->u.group, entry, 2);
            fn_item_drop(ctx, &key);
        }
        fn_item_drop(ctx, &item);
    }
    fn_iter_close(&iter);
    return status == CN_EOF ? CN_OK : status;
}

static bool fixed(const val_ref *value)
{
    return value->tag == FMT_TAG_NULL || value->tag == FMT_TAG_TRUE || value->tag == FMT_TAG_FALSE ||
           value->tag == FMT_TAG_INTEGER || value->tag == FMT_TAG_FLOAT;
}

static cn_status fold_step(struct exec_ctx *ctx, uint8_t *state, const val_ref *args, uint32_t)
{
    struct fold_state *fold = (struct fold_state *)(void *)state;
    if (fold->mode == FOLD_START) {
        if (args[2].tag != FMT_TAG_STRING) return fn_type_error(ctx);
        cn_slice op = args[2].u.s;
        if (op.len > 9 && memcmp(op.ptr, "Operator.", 9) == 0) op = (cn_slice){op.ptr + 9, op.len - 9};
        if (op.len >= sizeof fold->op) return fn_value_error(ctx);
        memcpy(fold->op, op.ptr, op.len);
        bool add_all = strcmp(fold->op, "addAll") == 0;
        uint8_t seed = fn_tag(&args[1]);
        if (add_all && seed == FMT_TAG_LIST) {
            fold->mode = FOLD_LIST;
            fn_out_init(&fold->u.list, ctx, FMT_TAG_LIST);
        } else if (add_all && seed == FMT_TAG_MAP) {
            const struct exec_agg_vtab *group = group_vt(ctx);
            if (group == nullptr || group->state_bytes > sizeof fold->u.group) return CN_ERR_INTERNAL;
            fold->mode = FOLD_MAP;
            group->init(ctx, fold->u.group);
        } else if (!add_all && fixed(&args[1])) {
            fold->mode = FOLD_SCALAR;
            fold->acc = args[1];
        } else {
            return fn_type_error(ctx);
        }
        if (fold->mode != FOLD_SCALAR) CN_TRY(fold_add(ctx, fold, &args[1]));
    }
    if (fold->mode != FOLD_SCALAR) return fold_add(ctx, fold, &args[0]);
    const struct func_entry *entry = nullptr;
    CN_TRY(exec_func_find(ctx->funcs, LANG_GREMLIN, (cn_slice){(const uint8_t *)"operator", 8}, 3, &entry));
    const val_ref call[3] = {
        {.tag = FMT_TAG_STRING, .u.s = {(const uint8_t *)fold->op, strlen(fold->op)}}, fold->acc, args[0]};
    val_ref next;
    CN_TRY(((exec_func_fn *)(uintptr_t)entry->impl)(ctx, call, 3, &next));
    if (!fixed(&next)) return fn_type_error(ctx);
    fold->acc = next;
    return CN_OK;
}

static cn_status fold_finalize(struct exec_ctx *ctx, const uint8_t *state, val_ref *out)
{
    struct fold_state *fold = (struct fold_state *)(void *)(uint8_t *)state;
    switch (fold->mode) {
    case FOLD_LIST: return fn_out_keep(&fold->u.list, out);
    case FOLD_MAP: return group_vt(ctx)->finalize(ctx, fold->u.group, out);
    default: *out = fold->acc; return CN_OK;
    }
}

static cn_status fold_empty(struct exec_ctx *, val_ref *out)
{
    *out = (val_ref){.tag = FMT_TAG_NULL};
    return CN_OK;
}

static void fold_close(struct exec_ctx *ctx, uint8_t *state)
{
    struct fold_state *fold = (struct fold_state *)(void *)state;
    if (fold->mode == FOLD_LIST) fn_out_close(&fold->u.list);
    if (fold->mode == FOLD_MAP) {
        const struct exec_agg_vtab *group = group_vt(ctx);
        if (group != nullptr && group->close != nullptr) group->close(ctx, fold->u.group);
    }
    fold->mode = FOLD_START;
}

static const struct exec_agg_vtab fold3_vt = {sizeof(struct fold_state),
                                              fold_init,
                                              fold_step,
                                              nullptr,
                                              fold_finalize,
                                              fold_empty,
                                              fold_close,
                                              nullptr,
                                              nullptr,
                                              nullptr};

/* bulk(count): the number of traversers a group's rows stand for; each row counts for its bulk count. */
static void bulk_init(struct exec_ctx *, uint8_t *state)
{
    memset(state, 0, sizeof(int64_t));
}

static cn_status bulk_add(struct exec_ctx *ctx, uint8_t *state, int64_t more)
{
    int64_t total = 0;
    memcpy(&total, state, sizeof total);
    if (more < 0 || ckd_add(&total, total, more))
        return exec_error(ctx, CN_ERR_ARGUMENT, EXEC_DETAIL_BULK_OVERFLOW, nullptr, 0);
    memcpy(state, &total, sizeof total);
    return CN_OK;
}

static cn_status bulk_step(struct exec_ctx *ctx, uint8_t *state, const val_ref *args, uint32_t)
{
    if (args[0].tag != FMT_TAG_INTEGER) return fn_type_error(ctx);
    return bulk_add(ctx, state, args[0].u.i);
}

static cn_status bulk_merge(struct exec_ctx *ctx, uint8_t *state, const uint8_t *other)
{
    int64_t more = 0;
    memcpy(&more, other, sizeof more);
    return bulk_add(ctx, state, more);
}

static cn_status bulk_finalize(struct exec_ctx *, const uint8_t *state, val_ref *out)
{
    *out = (val_ref){.tag = FMT_TAG_INTEGER};
    memcpy(&out->u.i, state, sizeof out->u.i);
    return CN_OK;
}

static cn_status bulk_empty(struct exec_ctx *, val_ref *out)
{
    *out = (val_ref){.tag = FMT_TAG_INTEGER};
    return CN_OK;
}

static const struct exec_agg_vtab bulk_vt = {sizeof(int64_t), bulk_init, bulk_step, bulk_merge, bulk_finalize,
                                             bulk_empty,      nullptr,   nullptr,   nullptr,    nullptr};

#define AGG(fname, vt, lo, hi, bits)                                                                                   \
    {.name = (fname),                                                                                                  \
     .impl = &(vt),                                                                                                    \
     .name_len = sizeof(fname) - 1,                                                                                    \
     .langs = 1u << LANG_GREMLIN,                                                                                      \
     .arg_types = {PLAN_TYPE_ANY_TAGS, PLAN_TYPE_ANY_TAGS},                                                            \
     .result_types = PLAN_TYPE_ANY_TAGS,                                                                               \
     .argc_min = (lo),                                                                                                 \
     .argc_max = (hi),                                                                                                 \
     .kind = FUNC_AGGREGATE_COLLECTING,                                                                                \
     .error_rule = FUNC_ERR_ON_ARGUMENT,                                                                               \
     .flags = (bits)}

static const struct func_entry rows[] = {
    AGG("sample", sample_vt, 2, 5, FUNC_READS_RANDOM),
    AGG("fold", fold3_vt, 3, 3, FUNC_DETERMINISTIC),
    {.name = "bulk",
     .impl = &bulk_vt,
     .name_len = 4,
     .langs = 1u << LANG_GREMLIN,
     .arg_types = {1u << FMT_TAG_INTEGER},
     .result_types = 1u << FMT_TAG_INTEGER,
     .argc_min = 1,
     .argc_max = 1,
     .kind = FUNC_AGGREGATE,
     .error_rule = FUNC_ERR_ON_ARGUMENT,
     .flags = FUNC_DETERMINISTIC},
};

const struct func_entry *exec_agg_gremlin_rows(uint32_t *n)
{
    *n = sizeof rows / sizeof rows[0];
    return rows;
}
