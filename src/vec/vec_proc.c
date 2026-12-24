/* The vector.* procedures: the exact top k over one property of a label's nodes, or of a vector index's nodes or
 * relationships. vector.search_approx reads an approximate index's probed lists and ranks exactly the vectors their
 * codes do not rule out; over a vector index without the approximate option it is the exact scan, which meets its
 * contract with recall 1. */
#include <stdio.h>
#include <string.h>

#include "exec.h"
#include "fts.h"
#include "mem.h"
#include "vec.h"
#include "vec_internal.h"

enum : uint32_t { STEP_OWNERS = 256, REL_PAYLOAD = 24, LIST_CHUNK_BYTES = 512, NPROBE_DEFAULT = 32 };
enum : uint8_t { PH_SCAN, PH_PROBE, PH_EMIT };

struct search_work {
    union { /* the scan's elements, or the probe's candidates: never both */
        struct fts_owners owners;
        struct vec_probe probe;
    };
    struct vec_query query;
    struct vec_topk topk;
    struct cat_entry entry;
    struct cat_index index; /* the label or type and property scanned; a vector index's spec borrows entry */
    struct val_items items;
    struct txn *txn;
    struct run_ctx *run;
    struct store_owner owner;
    val_ref fetched; /* the owner's vector a fetch read; inline ones in buf */
    val_ref coerced; /* a list query as a vector, inline in qbuf or a temp large value */
    mem_slab slab;
    uint64_t limit, passed, held_owner; /* passed: the rows of the top k behind the held one */
    double held_distance;
    const uint8_t *held_payload;
    uint8_t buf[FMT_INLINE_VALUE_MAX], qbuf[FMT_INLINE_VALUE_MAX];
    bool owners_open, topk_open, probe_open, held, found, coerced_lob;
    uint8_t phase;
};
static_assert(sizeof(struct search_work) <= MEM_SLAB_BYTES);

/* In the sink's state, which is zeroed for each input row. */
struct search_state {
    struct search_work *work;
    uint64_t taken; /* rows the sink took, from this search or one before it that a refused page ended */
};
static_assert(sizeof(struct search_state) <= EXEC_PROC_STATE_BYTES);

static struct search_state *state_of(uint8_t *state)
{
    return (struct search_state *)(void *)state;
}

static void work_free(struct exec_ctx *ctx, uint8_t *state)
{
    struct search_work *work = state_of(state)->work;
    if (work == nullptr) return;
    if (work->owners_open) fts_owners_close(&work->owners);
    if (work->topk_open) vec_topk_close(&work->topk);
    if (work->probe_open) vec_probe_close(&work->probe);
    if (work->coerced_lob) {
        lob_loc loc;
        memcpy(&loc, work->coerced.u.raw, sizeof loc);
        lob_drop_temp(work->run, &loc);
    }
    mem_slab_put(ctx->run.runtime, ctx->run.account, work->slab);
    state_of(state)->work = nullptr;
}

static bool rels(const struct search_work *work)
{
    return work->index.element == CAT_ELEM_REL;
}

/* Keeps the owner's value of the scanned property in work->fetched, copied out of the store's scratch. */
static cn_status take_prop(void *arg, uint64_t prop, cn_slice value_enc, bool is_lob)
{
    struct search_work *work = arg;
    if (prop != work->index.props[0]) return CN_OK;
    work->found = true;
    if (value_enc.len > sizeof work->buf) return CN_ERR_CORRUPT_PAGE;
    memcpy(work->buf, value_enc.ptr, value_enc.len);
    return store_row_value(work->txn, (cn_slice){work->buf, value_enc.len}, is_lob, &work->fetched);
}

/* The indexed property of element into work->fetched, read at its own key; work->found says whether it has one. */
static cn_status read_prop(struct search_work *work, const struct store_owner *element)
{
    uint8_t val[FMT_INLINE_VALUE_MAX + 1];
    uint32_t len = 0;
    bool lob = false;
    work->found = false;
    CN_TRY(store_element_prop(work->txn, element, work->index.props[0], val, &len, &lob, &work->found));
    return work->found ? take_prop(work, work->index.props[0], (cn_slice){val, len}, lob) : CN_OK;
}

/* The element of a top-k row: a node, or a relationship whose source, type and target are carried in the payload. */
static struct store_owner owner_at(const struct search_work *work, uint64_t owner, const uint8_t *payload)
{
    if (!rels(work)) return (struct store_owner){.kind = FMT_TAG_NODE, .graph = work->index.graph, .node = owner};
    return (struct store_owner){.kind = FMT_TAG_RELATIONSHIP,
                                .graph = work->index.graph,
                                .node = base_le64(payload),
                                .type = base_le64(payload + 8),
                                .dst = base_le64(payload + 16),
                                .rel_id = owner};
}

static cn_status fetch(void *arg, uint64_t owner, const uint8_t *payload, val_ref *row)
{
    struct search_work *work = arg;
    const struct store_owner element = owner_at(work, owner, payload);
    CN_TRY(read_prop(work, &element));
    if (!work->found) return CN_ERR_INTERNAL;
    *row = work->fetched;
    return CN_OK;
}

/* The id of a name. *found is false for a name that was never interned, which no element carries. */
static cn_status name_id(struct exec_ctx *ctx, uint8_t kind, const val_ref *name, bool *found, uint64_t *id)
{
    *found = false;
    // A name longer than an inline value is longer than any stored name.
    if (name->tag == FMT_TAG_LOB_REF) return CN_OK;
    if (name->tag != FMT_TAG_STRING) return exec_error(ctx, CN_ERR_TYPE, EXEC_DETAIL_ARG_TYPE, nullptr, 0);
    const struct base_src src = base_src_slice(&name->u.s);
    return store_name_find(ctx->txn, kind, &src, found, id);
}

static cn_status metric_of(struct exec_ctx *ctx, const val_ref *name, uint8_t *metric)
{
    static const char *const names[] = {"l2", "cosine", "ip", "l1"};
    if (name->tag != FMT_TAG_STRING) return exec_error(ctx, CN_ERR_TYPE, EXEC_DETAIL_ARG_TYPE, nullptr, 0);
    for (uint8_t i = 0; i < 4; i++)
        if (name->u.s.len == strlen(names[i]) && memcmp(name->u.s.ptr, names[i], name->u.s.len) == 0) {
            *metric = (uint8_t)(VEC_L2SQ + i);
            return CN_OK;
        }
    char message[96];
    snprintf(message, sizeof message, "metric is 'l2', 'cosine', 'ip' or 'l1', not '%.*s'",
             (int)(name->u.s.len < 32 ? name->u.s.len : 32), (const char *)name->u.s.ptr);
    return base_error_set(ctx->run.error, CN_ERR_ARGUMENT, 0, message);
}

static cn_status limit_of(struct exec_ctx *ctx, const val_ref *limit, uint64_t *out)
{
    if (limit->tag != FMT_TAG_INTEGER) return exec_error(ctx, CN_ERR_TYPE, EXEC_DETAIL_ARG_TYPE, nullptr, 0);
    if (limit->u.i < 0) return base_error_set(ctx->run.error, CN_ERR_ARGUMENT, 0, "k must be nonnegative");
    *out = (uint64_t)limit->u.i;
    return CN_OK;
}

static cn_status work_open(struct exec_ctx *ctx, struct exec_proc_sink *sink, uint64_t limit, struct search_work **out)
{
    mem_slab slab;
    CN_TRY(mem_slab_get(ctx->run.runtime, ctx->run.account, &slab));
    struct search_work *work = slab.ptr;
    memset(work, 0, sizeof *work);
    work->slab = slab;
    work->txn = ctx->txn;
    work->run = &ctx->run;
    work->limit = limit;
    state_of(sink->state)->work = work;
    sink->cleanup = work_free;
    *out = work;
    return CN_OK;
}

/* Writes the list's items as f64 coordinates into chunk and counts them in *n. CN_ERR_ARGUMENT naming a non-number. */
static cn_status list_items(struct search_work *work, base_wcursor *chunk, struct lob_writer *writer, uint32_t *n)
{
    *n = 0;
    for (;;) {
        val_ref key, item;
        const cn_status status = val_items_next(&work->items, &key, &item);
        if (status == CN_EOF) return CN_OK;
        CN_TRY(status);
        if (item.tag != FMT_TAG_INTEGER && item.tag != FMT_TAG_FLOAT) {
            char message[64];
            snprintf(message, sizeof message, "query item %u is not a number", *n);
            return base_error_set(work->run->error, CN_ERR_ARGUMENT, 0, message);
        }
        (*n)++;
        if (chunk == nullptr) continue;
        const double coord = item.tag == FMT_TAG_FLOAT ? item.u.f : (double)item.u.i;
        uint64_t bits = 0;
        memcpy(&bits, &coord, sizeof bits);
        if (writer != nullptr && chunk->end - chunk->p < 8) {
            CN_TRY(lob_write(writer, (cn_slice){work->qbuf, (size_t)(chunk->p - work->qbuf)}));
            chunk->p = work->qbuf;
        }
        CN_ASSERT(base_wr_u64le(chunk, bits));
    }
}

/* A list of numbers as an f64 vector: inline when it fits, otherwise a temp large value that the work drops. */
static cn_status list_vector(struct search_work *work, const val_ref *list, const val_ref **out)
{
    uint32_t dims = 0;
    CN_TRY(val_items_open(&work->items, list, work->run->pool));
    CN_TRY(list_items(work, nullptr, nullptr, &dims));
    const uint64_t body = 5 + 8ull * dims;
    struct lob_writer writer = {0};
    const bool large = body + 8 > FMT_INLINE_VALUE_MAX;
    if (large) CN_TRY(lob_write_begin(&writer, &(struct lob_target){.ctx = work->run}, FMT_TAG_VECTOR));
    base_wcursor chunk = {work->qbuf, work->qbuf + (large ? LIST_CHUNK_BYTES : sizeof work->qbuf)};
    CN_ASSERT(base_wr_u8(&chunk, VEC_F64) && base_wr_u32le(&chunk, dims));
    cn_status status = val_items_open(&work->items, list, work->run->pool);
    if (status == CN_OK) status = list_items(work, &chunk, large ? &writer : nullptr, &dims);
    if (status == CN_OK && large) status = lob_write(&writer, (cn_slice){work->qbuf, (size_t)(chunk.p - work->qbuf)});
    if (large) {
        lob_loc loc;
        if (status == CN_OK) status = lob_write_end(&writer, &loc);
        if (status != CN_OK) {
            lob_write_abort(&writer);
            return status;
        }
        work->coerced = (val_ref){.tag = FMT_TAG_LOB_REF};
        memcpy(work->coerced.u.raw, &loc, sizeof loc);
        work->coerced_lob = true;
    } else {
        CN_TRY(status);
        work->coerced = (val_ref){.tag = FMT_TAG_VECTOR, .u.s = {work->qbuf, (size_t)(chunk.p - work->qbuf)}};
    }
    *out = &work->coerced;
    return CN_OK;
}

/* The query as a vector of dims coordinates (any number for 0), with a clear message for a wrong dimension. */
static cn_status query_of(struct exec_ctx *ctx, struct search_work *work, const val_ref *arg, uint32_t dims,
                          uint8_t metric, const val_ref **out)
{
    *out = arg;
    const bool list =
        arg->tag == FMT_TAG_LIST ||
        (arg->tag == FMT_TAG_LOB_REF && ((const lob_loc *)(const void *)arg->u.raw)->lob.inner_tag == FMT_TAG_LIST);
    if (list) CN_TRY(list_vector(work, arg, out));
    cn_status status = vec_query_open(&work->query, *out, metric, work->run);
    if (status == CN_ERR_TYPE) return exec_error(ctx, status, EXEC_DETAIL_ARG_TYPE, nullptr, 0);
    if (status == CN_OK && dims != 0 && work->query.dims != dims) {
        char message[80];
        snprintf(message, sizeof message, "the query has %u dimensions, the index %u", work->query.dims, dims);
        return base_error_set(work->run->error, CN_ERR_ARGUMENT, 0, message);
    }
    if (status == CN_ERR_ARGUMENT) {
        struct vec_query shape;
        const bool zero = metric == VEC_COSINE && vec_query_open(&shape, *out, VEC_L2SQ, work->run) == CN_OK;
        return base_error_set(work->run->error, status, 0,
                              zero ? "the query is a zero vector, which has no cosine distance"
                                   : "the query holds a NaN or an infinity");
    }
    return status;
}

static cn_status topk_open(struct search_work *work)
{
    work->topk_open = true;
    return vec_topk_open(&work->topk, work->run, &work->query, work->limit, rels(work) ? REL_PAYLOAD : 0, fetch, work);
}

/* Every element of the index or label, from the first. */
static cn_status owners_open(struct search_work *work)
{
    CN_TRY(fts_owners_open(&work->owners, work->txn, work->run, &work->index));
    work->owners_open = true;
    work->phase = PH_SCAN;
    return CN_OK;
}

/* Checks the query against metric, then opens the scan's iterators and top k. */
static cn_status scan_open(struct exec_ctx *ctx, struct search_work *work, const val_ref *query, uint32_t dims,
                           uint8_t metric)
{
    const val_ref *vector = nullptr;
    CN_TRY(query_of(ctx, work, query, dims, metric, &vector));
    CN_TRY(topk_open(work));
    return owners_open(work);
}

/* The owner's fetched vector into the top k. */
static cn_status row_add(struct search_work *work)
{
    const bool rel = work->owner.kind == FMT_TAG_RELATIONSHIP;
    uint8_t payload[REL_PAYLOAD];
    base_wcursor cur = {payload, payload + sizeof payload};
    CN_ASSERT(base_wr_u64le(&cur, work->owner.node) && base_wr_u64le(&cur, work->owner.type) &&
              base_wr_u64le(&cur, work->owner.dst));
    return vec_topk_add(&work->topk, rel ? work->owner.rel_id : work->owner.node, &work->fetched, payload);
}

/* The probe's candidates by their exact distance; the exact scan instead when they may lack one of a search of every
 * list. */
static cn_status probe_step(struct search_work *work)
{
    for (uint32_t item = 0; item < STEP_OWNERS; item++) {
        const cn_status status = vec_probe_next(&work->probe, &work->topk, &work->owner);
        if (status == CN_EOF) {
            const bool cut = vec_probe_cut(&work->probe);
            vec_probe_close(&work->probe);
            work->probe_open = false;
            work->phase = PH_EMIT;
            if (!cut) return CN_OK;
            vec_topk_close(&work->topk);
            CN_TRY(topk_open(work));
            return owners_open(work);
        }
        CN_TRY(status);
        CN_TRY(read_prop(work, &work->owner));
        if (!work->found) return CN_ERR_CORRUPT_PAGE;
        CN_TRY(row_add(work));
    }
    return CN_PENDING;
}

static cn_status scan_step(struct search_work *work)
{
    for (uint32_t item = 0; item < STEP_OWNERS; item++) {
        const cn_status status = fts_owners_next(&work->owners, &work->owner);
        if (status == CN_EOF) {
            fts_owners_close(&work->owners);
            work->owners_open = false;
            work->phase = PH_EMIT;
            return CN_OK;
        }
        CN_TRY(status);
        CN_TRY(read_prop(work, &work->owner));
        if (!work->found) continue;
        const cn_status check = vec_check(&work->fetched, work->query.dims, work->query.metric, work->run);
        // A null or a value that is not a vector is skipped, as a WHERE on the property would skip it.
        if (check == CN_ERR_TYPE) continue;
        CN_TRY(vec_refuse(work->run, &work->owner, work->query.dims, false, &work->fetched, check));
        CN_TRY(row_add(work));
    }
    return CN_PENDING;
}

static val_ref element_value(const struct store_owner *owner)
{
    const uint64_t ids[5] = {owner->graph, owner->node, owner->type, owner->dst, owner->rel_id};
    return exec_element(owner->kind, ids, owner->kind == FMT_TAG_NODE ? 2 : 5);
}

static cn_status emit(struct exec_ctx *ctx, struct search_work *work, struct exec_proc_sink *sink)
{
    uint64_t *taken = &state_of(sink->state)->taken;
    for (;;) {
        if (!work->held) {
            const cn_status status =
                work->passed == work->limit
                    ? CN_EOF
                    : vec_topk_next(&work->topk, &work->held_owner, &work->held_distance, &work->held_payload);
            if (status == CN_EOF) {
                work_free(ctx, sink->state);
                return CN_OK;
            }
            CN_TRY(status);
            work->held = true;
        }
        if (work->passed == *taken) {
            const struct store_owner element = owner_at(work, work->held_owner, work->held_payload);
            const val_ref row[2] = {element_value(&element), {.tag = FMT_TAG_FLOAT, .u.f = work->held_distance}};
            CN_TRY(sink->row(sink, row, 2));
            ++*taken;
        }
        work->held = false;
        work->passed++;
    }
}

static cn_status search_step(struct exec_ctx *ctx, struct search_work *work, struct exec_proc_sink *sink)
{
    switch (work->phase) {
    case PH_SCAN: CN_TRY(scan_step(work)); break;
    case PH_PROBE: CN_TRY(probe_step(work)); break;
    default: return emit(ctx, work, sink);
    }
    return work->phase == PH_EMIT ? emit(ctx, work, sink) : CN_PENDING;
}

typedef cn_status open_fn(struct exec_ctx *ctx, const val_ref *args, uint32_t argc, struct exec_proc_sink *sink);

static cn_status search_call(struct exec_ctx *ctx, const val_ref *args, uint32_t argc, struct exec_proc_sink *sink,
                             open_fn *open)
{
    const struct search_state *state = state_of(sink->state);
    cn_status status = state->work == nullptr ? open(ctx, args, argc, sink) : CN_OK;
    if (status == CN_OK) status = search_step(ctx, state->work, sink);
    // What a refused page cut short is not taken up again: the next call searches from the start. Not so for a row that
    // the sink refused.
    if (status == CN_ERR_NO_FRAME && state->work != nullptr && !state->work->held) work_free(ctx, sink->state);
    return status;
}

static cn_status exact_open(struct exec_ctx *ctx, const val_ref *args, uint32_t, struct exec_proc_sink *sink)
{
    struct search_work *work = nullptr;
    uint8_t metric = 0;
    uint64_t limit = 0;
    CN_TRY(metric_of(ctx, &args[4], &metric));
    CN_TRY(limit_of(ctx, &args[3], &limit));
    CN_TRY(work_open(ctx, sink, limit, &work));
    bool label_found = false, prop_found = false;
    CN_TRY(name_id(ctx, FMT_NAME_LABEL, &args[0], &label_found, &work->index.label));
    CN_TRY(name_id(ctx, FMT_NAME_PROPERTY, &args[1], &prop_found, &work->index.props[0]));
    work->index.graph = sink->graph;
    work->index.element = CAT_ELEM_NODE;
    work->index.n_props = 1;
    CN_TRY(scan_open(ctx, work, &args[2], 0, metric));
    // An unknown label or property holds no vector.
    if (!label_found || !prop_found) {
        fts_owners_close(&work->owners);
        work->owners_open = false;
        work->phase = PH_EMIT;
    }
    return CN_OK;
}

/* vector.search_exact(label, property, query, k, metric) */
static cn_status proc_exact(struct exec_ctx *ctx, const val_ref *args, uint32_t argc, struct exec_proc_sink *sink)
{
    return search_call(ctx, args, argc, sink, exact_open);
}

/* The options map of vector.search_approx: nprobe, a positive integer. */
static cn_status nprobe_of(struct exec_ctx *ctx, struct search_work *work, const val_ref *options, uint64_t *nprobe)
{
    if (options->tag == FMT_TAG_NULL) return CN_OK;
    cn_status status = val_items_open(&work->items, options, work->run->pool);
    if (status == CN_ERR_TYPE) return fts_option_error(ctx, (cn_slice){0}, "the search options must be a map");
    while (status == CN_OK) {
        val_ref key, value;
        status = val_items_next(&work->items, &key, &value);
        if (status != CN_OK) break;
        const cn_slice name = key.u.s.ptr != nullptr ? (cn_slice){key.u.s.ptr, key.u.s.len} : (cn_slice){0};
        if (!fts_option_is(name, "nprobe")) return fts_option_error(ctx, name, "unknown search option");
        if (value.tag != FMT_TAG_INTEGER || value.u.i < 1)
            return fts_option_error(ctx, name, "nprobe must be a positive integer");
        *nprobe = (uint64_t)value.u.i;
    }
    return status == CN_EOF ? CN_OK : status;
}

/* EXPLAIN's detail: the approximate index probed and its nprobe, or the exact scan of a plain index. */
static cn_status approx_detail(struct exec_ctx *ctx, const val_ref *args, uint32_t argc, struct exec_proc_sink *sink)
{
    struct search_work *work = nullptr;
    struct vec_spec spec;
    uint64_t nprobe = NPROBE_DEFAULT;
    const bool probe_known = argc <= 3 || args[3].tag != FMT_TAG_UNBOUND;
    if (args[0].tag != FMT_TAG_STRING) return CN_OK;
    CN_TRY(work_open(ctx, sink, 0, &work));
    cn_status status = probe_known && argc > 3 ? nprobe_of(ctx, work, &args[3], &nprobe) : CN_OK;
    if (status == CN_OK) status = fts_index_find(ctx, CAT_VEC_INDEX, &args[0], &work->entry, &work->index);
    if (status == CN_OK) status = vec_spec_decode(work->index.spec, &spec);
    work_free(ctx, sink->state);
    if (status == CN_ERR_CANCELLED) return status;
    // An unknown index or a wrong option fails the run, but not EXPLAIN.
    if (status != CN_OK) {
        base_error_set(ctx->run.error, CN_OK, 0, nullptr);
        return CN_OK;
    }
    const int len = (int)args[0].u.s.len;
    const char *name = (const char *)args[0].u.s.ptr;
    int n = 0;
    if (!(spec.flags & VEC_SPEC_APPROX))
        n = snprintf(sink->detail, sink->detail_cap, "exact scan, index %.*s", len, name);
    else if (probe_known)
        n = snprintf(sink->detail, sink->detail_cap, "approximate index %.*s, nprobe %llu", len, name,
                     (unsigned long long)nprobe);
    else
        n = snprintf(sink->detail, sink->detail_cap, "approximate index %.*s", len, name);
    sink->detail_len = n < 0 ? 0 : (uint32_t)n;
    return CN_OK;
}

/* An approximate index's probe, otherwise the exact scan of the index's property. */
static cn_status approx_open(struct exec_ctx *ctx, const val_ref *args, uint32_t argc, struct exec_proc_sink *sink)
{
    struct search_work *work = nullptr;
    uint64_t limit = 0;
    CN_TRY(limit_of(ctx, &args[2], &limit));
    CN_TRY(work_open(ctx, sink, limit, &work));
    uint64_t nprobe = NPROBE_DEFAULT;
    if (argc > 3) CN_TRY(nprobe_of(ctx, work, &args[3], &nprobe));
    CN_TRY(fts_index_find(ctx, CAT_VEC_INDEX, &args[0], &work->entry, &work->index));
    struct vec_spec spec;
    CN_TRY(vec_spec_decode(work->index.spec, &spec));
    if (!(spec.flags & VEC_SPEC_APPROX)) return scan_open(ctx, work, &args[1], spec.dims, spec.metric);
    const val_ref *vector = nullptr;
    CN_TRY(query_of(ctx, work, &args[1], spec.dims, spec.metric, &vector));
    CN_TRY(topk_open(work));
    CN_TRY(vec_probe_open(&work->probe, work->txn, work->run, &work->index, &work->query, limit, nprobe));
    work->probe_open = true;
    work->phase = PH_PROBE;
    return CN_OK;
}

/* vector.search_approx(index, query, k, {nprobe}) */
static cn_status proc_approx(struct exec_ctx *ctx, const val_ref *args, uint32_t argc, struct exec_proc_sink *sink)
{
    return sink->detail != nullptr ? approx_detail(ctx, args, argc, sink)
                                   : search_call(ctx, args, argc, sink, approx_open);
}

cn_status vec_search_register(struct exec_funcs *funcs)
{
    enum : uint32_t {
        T_STRING = 1u << FMT_TAG_STRING,
        T_INTEGER = 1u << FMT_TAG_INTEGER,
        T_VECTOR = 1u << FMT_TAG_VECTOR | 1u << FMT_TAG_LIST,
        T_MAP = 1u << FMT_TAG_MAP,
    };
    static const struct func_column nearest[] = {{"node", 4, 1u << FMT_TAG_NODE | 1u << FMT_TAG_RELATIONSHIP},
                                                 {"distance", 8, 1u << FMT_TAG_FLOAT}};
    static const uint32_t exact[] = {T_STRING, T_STRING, T_VECTOR, T_INTEGER, T_STRING};
    static const uint32_t approx[] = {T_STRING, T_VECTOR, T_INTEGER, T_MAP};
    CN_TRY(fts_proc_register(funcs, "vector.search_exact", proc_exact, nearest, 2, exact, 5, 5, 0, FTS_SEARCH_SLABS));
    return fts_proc_register(funcs, "vector.search_approx", proc_approx, nearest, 2, approx, 3, 4, FUNC_EXPLAINS,
                             FTS_SEARCH_SLABS);
}
