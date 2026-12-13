/* The vector.* procedures: the exact top k over one property of a label's nodes, or of a vector index's nodes or
 * relationships. vector.search_approx reads an approximate index's probed lists and reranks their best candidates
 * exactly; over a vector index without the approximate option it is the exact scan, which meets its contract with
 * recall 1. */
#include <stdio.h>
#include <string.h>

#include "exec.h"
#include "fts.h"
#include "mem.h"
#include "vec.h"
#include "vec_internal.h"

enum : uint32_t { STEP_OWNERS = 256, REL_PAYLOAD = 24, LIST_CHUNK_BYTES = 512, NPROBE_DEFAULT = 32 };
enum : uint8_t { PH_SCAN, PH_PROBE, PH_RERANK, PH_EMIT };

struct search_work {
    struct fts_owners owners;
    struct vec_query query;
    struct vec_topk topk;
    struct vec_probe probe;
    struct cat_entry entry;
    struct cat_index index; /* the label or type and property scanned; a vector index's spec borrows entry */
    struct val_items items;
    struct txn *txn;
    struct run_ctx *run;
    struct store_owner owner;
    val_ref fetched; /* the owner's vector a fetch read; inline ones in buf */
    val_ref coerced; /* a list query as a vector, inline in qbuf or a temp large value */
    mem_slab slab;
    uint64_t limit, emitted, held_owner;
    double held_distance;
    const uint8_t *held_payload;
    uint8_t buf[FMT_INLINE_VALUE_MAX], qbuf[FMT_INLINE_VALUE_MAX];
    bool owners_open, topk_open, probe_open, held, found, coerced_lob;
    uint8_t phase;
};
static_assert(sizeof(struct search_work) <= MEM_SLAB_BYTES);

static struct search_work **work_slot(uint8_t *state)
{
    return (struct search_work **)(void *)state;
}

static void work_free(struct exec_ctx *ctx, uint8_t *state)
{
    struct search_work *work = *work_slot(state);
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
    *work_slot(state) = nullptr;
}

static bool rels(const struct search_work *work)
{
    return work->index.element == CAT_ELEM_REL;
}

/* Keeps the scanned property's value of the owner in work->fetched, copied out of the store's scratch. */
static cn_status take_prop(void *arg, uint64_t prop, cn_slice value_enc, bool is_lob)
{
    struct search_work *work = arg;
    if (prop != work->index.props[0]) return CN_OK;
    work->found = true;
    if (is_lob) {
        lob_loc loc;
        CN_TRY(store_row_lob(work->txn, value_enc, &loc));
        work->fetched = (val_ref){.tag = FMT_TAG_LOB_REF};
        memcpy(work->fetched.u.raw, &loc, sizeof loc);
        return CN_OK;
    }
    if (value_enc.len > sizeof work->buf) return CN_ERR_CORRUPT_PAGE;
    memcpy(work->buf, value_enc.ptr, value_enc.len);
    base_cursor cur = {work->buf, work->buf + value_enc.len};
    if (!val_decode(&cur, &work->fetched) || cur.p != cur.end) return CN_ERR_CORRUPT_PAGE;
    return CN_OK;
}

static uint64_t u64_le(const uint8_t *bytes)
{
    uint64_t value = 0;
    for (uint32_t i = 0; i < 8; i++) value |= (uint64_t)bytes[i] << (8 * i);
    return value;
}

/* The element of a top-k row: a node, or a relationship whose source, type and target ride in the payload. */
static struct store_owner owner_at(const struct search_work *work, uint64_t owner, const uint8_t *payload)
{
    if (!rels(work)) return (struct store_owner){.kind = FMT_TAG_NODE, .graph = work->index.graph, .node = owner};
    return (struct store_owner){.kind = FMT_TAG_RELATIONSHIP,
                                .graph = work->index.graph,
                                .node = u64_le(payload),
                                .type = u64_le(payload + 8),
                                .dst = u64_le(payload + 16),
                                .rel_id = owner};
}

static cn_status fetch(void *arg, uint64_t owner, const uint8_t *payload, val_ref *row)
{
    struct search_work *work = arg;
    const struct store_owner element = owner_at(work, owner, payload);
    work->found = false;
    CN_TRY(store_element_props(work->txn, &element, take_prop, work));
    if (!work->found) return CN_ERR_INTERNAL;
    *row = work->fetched;
    return CN_OK;
}

/* A name's id; *found false for a name never interned, which no element carries. */
static cn_status name_id(struct exec_ctx *ctx, uint8_t kind, const val_ref *name, bool *found, uint64_t *id)
{
    *found = false;
    // A name past an inline value is longer than any stored name.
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
    return exec_error(ctx, CN_ERR_ARGUMENT, EXEC_DETAIL_ARG_VALUE, &name->u.s, 1);
}

static cn_status limit_of(struct exec_ctx *ctx, const val_ref *limit, uint64_t *out)
{
    if (limit->tag != FMT_TAG_INTEGER) return exec_error(ctx, CN_ERR_TYPE, EXEC_DETAIL_ARG_TYPE, nullptr, 0);
    if (limit->u.i < 0) return exec_error(ctx, CN_ERR_ARGUMENT, EXEC_DETAIL_ARG_VALUE, nullptr, 0);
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
    *work_slot(sink->state) = work;
    sink->cleanup = work_free;
    *out = work;
    return CN_OK;
}

/* The list's items as f64 coordinates into chunk; *n counts them. CN_ERR_ARGUMENT naming a non-number. */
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

/* A list of numbers as an f64 vector: inline when it fits, else a temp large value the work drops. */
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

/* The query as a vector of dims coordinates (any, for 0); a clear message for a wrong dimension. */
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
    if (status == CN_ERR_ARGUMENT) return exec_error(ctx, status, EXEC_DETAIL_ARG_VALUE, nullptr, 0);
    return status;
}

/* The query against metric, then the scan's iterators and top k. */
static cn_status scan_open(struct exec_ctx *ctx, struct search_work *work, const val_ref *query, uint32_t dims,
                           uint8_t metric)
{
    const val_ref *vector = nullptr;
    CN_TRY(query_of(ctx, work, query, dims, metric, &vector));
    CN_TRY(vec_topk_open(&work->topk, work->run, &work->query, work->limit, rels(work) ? REL_PAYLOAD : 0, fetch, work));
    work->topk_open = true;
    CN_TRY(fts_owners_open(&work->owners, work->txn, work->run, &work->index));
    work->owners_open = true;
    return CN_OK;
}

/* The probe's candidates, each read again and ranked by its exact distance. */
static cn_status rerank_step(struct search_work *work)
{
    for (uint32_t item = 0; item < STEP_OWNERS; item++) {
        const cn_status status = vec_probe_next(&work->probe, &work->owner);
        if (status == CN_EOF) {
            vec_probe_close(&work->probe);
            work->probe_open = false;
            work->phase = PH_EMIT;
            return CN_OK;
        }
        CN_TRY(status);
        work->found = false;
        CN_TRY(store_element_props(work->txn, &work->owner, take_prop, work));
        if (!work->found) return CN_ERR_CORRUPT_PAGE;
        const bool rel = work->owner.kind == FMT_TAG_RELATIONSHIP;
        uint8_t payload[REL_PAYLOAD];
        base_wcursor cur = {payload, payload + sizeof payload};
        CN_ASSERT(base_wr_u64le(&cur, work->owner.node) && base_wr_u64le(&cur, work->owner.type) &&
                  base_wr_u64le(&cur, work->owner.dst));
        CN_TRY(vec_topk_add(&work->topk, rel ? work->owner.rel_id : work->owner.node, &work->fetched, payload));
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
        work->found = false;
        CN_TRY(store_element_props(work->txn, &work->owner, take_prop, work));
        if (!work->found) continue;
        const cn_status check = vec_check(&work->fetched, work->query.dims, work->query.metric, work->run);
        // A null or a value that is not a vector is skipped, as a WHERE on the property would skip it.
        if (check == CN_ERR_TYPE) continue;
        const bool rel = work->owner.kind == FMT_TAG_RELATIONSHIP;
        const uint64_t owner = rel ? work->owner.rel_id : work->owner.node;
        if (check == CN_ERR_ARGUMENT) {
            char message[64];
            snprintf(message, sizeof message, "invalid vector for %s %llu", rel ? "relationship" : "node",
                     (unsigned long long)owner);
            return base_error_set(work->run->error, check, 0, message);
        }
        CN_TRY(check);
        uint8_t payload[REL_PAYLOAD];
        base_wcursor cur = {payload, payload + sizeof payload};
        CN_ASSERT(base_wr_u64le(&cur, work->owner.node) && base_wr_u64le(&cur, work->owner.type) &&
                  base_wr_u64le(&cur, work->owner.dst));
        CN_TRY(vec_topk_add(&work->topk, owner, &work->fetched, payload));
    }
    return CN_PENDING;
}

static val_ref element_value(const struct store_owner *owner)
{
    const bool node = owner->kind == FMT_TAG_NODE;
    const uint64_t ids[5] = {owner->graph, owner->node, owner->type, owner->dst, owner->rel_id};
    val_ref value = {.tag = owner->kind};
    for (uint32_t i = 0; i < (node ? 2u : 5u); i++)
        for (uint32_t byte = 0; byte < 8; byte++) value.u.raw[8 * i + byte] = (uint8_t)(ids[i] >> (8 * byte));
    return value;
}

static cn_status emit(struct exec_ctx *ctx, struct search_work *work, struct exec_proc_sink *sink)
{
    for (;;) {
        if (!work->held) {
            const cn_status status =
                work->emitted == work->limit
                    ? CN_EOF
                    : vec_topk_next(&work->topk, &work->held_owner, &work->held_distance, &work->held_payload);
            if (status == CN_EOF) {
                work_free(ctx, sink->state);
                return CN_OK;
            }
            CN_TRY(status);
            work->held = true;
        }
        const struct store_owner element = owner_at(work, work->held_owner, work->held_payload);
        const val_ref row[2] = {element_value(&element), {.tag = FMT_TAG_FLOAT, .u.f = work->held_distance}};
        CN_TRY(sink->row(sink, row, 2));
        work->held = false;
        work->emitted++;
    }
}

static cn_status search_step(struct exec_ctx *ctx, struct search_work *work, struct exec_proc_sink *sink)
{
    switch (work->phase) {
    case PH_SCAN: CN_TRY(scan_step(work)); break;
    case PH_PROBE: {
        bool done = false;
        CN_TRY(vec_probe_step(&work->probe, &done));
        if (!done) break;
        work->phase = PH_RERANK;
        if (vec_probe_cut(&work->probe)) {
            vec_probe_close(&work->probe);
            work->probe_open = false;
            CN_TRY(fts_owners_open(&work->owners, work->txn, work->run, &work->index));
            work->owners_open = true;
            work->phase = PH_SCAN;
        }
        break;
    }
    case PH_RERANK: CN_TRY(rerank_step(work)); break;
    default: return emit(ctx, work, sink);
    }
    return work->phase == PH_EMIT ? emit(ctx, work, sink) : CN_PENDING;
}

/* vector.search_exact(label, property, query, k, metric) */
static cn_status proc_exact(struct exec_ctx *ctx, const val_ref *args, uint32_t, struct exec_proc_sink *sink)
{
    struct search_work *work = *work_slot(sink->state);
    if (work != nullptr) return search_step(ctx, work, sink);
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
    return search_step(ctx, work, sink);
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
    // An unknown index or a wrong option fails the run, not EXPLAIN.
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

/* vector.search_approx(index, query, k, {nprobe}): an approximate index's probe, else the index's property scanned
 * exactly. */
static cn_status proc_approx(struct exec_ctx *ctx, const val_ref *args, uint32_t argc, struct exec_proc_sink *sink)
{
    if (sink->detail != nullptr) return approx_detail(ctx, args, argc, sink);
    struct search_work *work = *work_slot(sink->state);
    if (work != nullptr) return search_step(ctx, work, sink);
    uint64_t limit = 0;
    CN_TRY(limit_of(ctx, &args[2], &limit));
    CN_TRY(work_open(ctx, sink, limit, &work));
    uint64_t nprobe = NPROBE_DEFAULT;
    if (argc > 3) CN_TRY(nprobe_of(ctx, work, &args[3], &nprobe));
    CN_TRY(fts_index_find(ctx, CAT_VEC_INDEX, &args[0], &work->entry, &work->index));
    struct vec_spec spec;
    CN_TRY(vec_spec_decode(work->index.spec, &spec));
    if (!(spec.flags & VEC_SPEC_APPROX)) {
        CN_TRY(scan_open(ctx, work, &args[1], spec.dims, spec.metric));
        return search_step(ctx, work, sink);
    }
    const val_ref *vector = nullptr;
    CN_TRY(query_of(ctx, work, &args[1], spec.dims, spec.metric, &vector));
    CN_TRY(vec_topk_open(&work->topk, work->run, &work->query, work->limit, rels(work) ? REL_PAYLOAD : 0, fetch, work));
    work->topk_open = true;
    CN_TRY(vec_probe_open(&work->probe, work->txn, work->run, &work->index, &work->query, limit, nprobe));
    work->probe_open = true;
    work->phase = PH_PROBE;
    return search_step(ctx, work, sink);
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
    CN_TRY(fts_proc_register(funcs, "vector.search_exact", proc_exact, nearest, 2, exact, 5, 5, 0));
    return fts_proc_register(funcs, "vector.search_approx", proc_approx, nearest, 2, approx, 3, 4, FUNC_EXPLAINS);
}
