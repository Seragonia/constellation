/* The fts.* procedures: one full-text index, named by a string, searched at the statement's view. */
#include <string.h>

#include "exec.h"
#include "fts.h"
#include "fts_internal.h"
#include "mem.h"

enum : uint32_t { STEP_HITS = 256, TOP_KEY = 16, REL_PAYLOAD = 24, CALL_LANGS = 1u << 1 | 1u << 2 };
enum : uint8_t { PH_QUERY, PH_HITS, PH_EMIT };

struct search_work {
    struct fts_query query;
    struct fts_topk top;
    struct cat_entry entry;
    struct cat_index index; /* its spec borrows entry */
    struct fts_hit hit;
    mem_slab slab;
    uint64_t count;
    const uint8_t *held; /* a top entry the sink has not taken */
    bool query_open, top_open, counting;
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
    if (work->query_open) fts_query_close(&work->query);
    if (work->top_open) fts_topk_close(&work->top);
    mem_slab_put(ctx->run.runtime, ctx->run.account, work->slab);
    *work_slot(state) = nullptr;
}

cn_status fts_index_find(struct exec_ctx *ctx, uint8_t cat_kind, const val_ref *name, struct cat_entry *entry,
                         struct cat_index *out)
{
    // A name past an inline value is longer than any stored name.
    const bool inline_name = name->tag == FMT_TAG_STRING;
    if (!inline_name && name->tag != FMT_TAG_LOB_REF)
        return exec_error(ctx, CN_ERR_TYPE, EXEC_DETAIL_ARG_TYPE, nullptr, 0);
    bool found = false;
    uint64_t id = 0;
    if (inline_name) {
        const struct base_src src = base_src_slice(&name->u.s);
        CN_TRY(store_name_find(ctx->txn, FMT_NAME_SCHEMA, &src, &found, &id));
    }
    const cn_status status = found ? store_catalog_get(ctx->txn, cat_kind, id, entry) : CN_ERR_ENTITY_NOT_FOUND;
    if (status == CN_ERR_ENTITY_NOT_FOUND)
        return fts_option_error(ctx, inline_name ? name->u.s : (cn_slice){0},
                                cat_kind == CAT_FT_INDEX ? "no full-text index of this name"
                                                         : "no vector index of this name");
    CN_TRY(status);
    return store_cat_index_decode(entry, out);
}

static uint64_t u64_be(const uint8_t *bytes)
{
    uint64_t value = 0;
    for (uint32_t i = 0; i < 8; i++) value = value << 8 | bytes[i];
    return value;
}

/* Score descending, then owner ascending, in memcmp order; then a relationship's source, type and target. */
static void top_entry(const struct fts_hit *hit, uint8_t *out)
{
    uint64_t bits = 0;
    memcpy(&bits, &hit->score, sizeof bits);
    const uint64_t desc = ~(bits >> 63 != 0 ? ~bits : bits | 1ull << 63);
    const uint64_t rel[3] = {hit->element.node, hit->element.type, hit->element.dst};
    for (uint32_t i = 0; i < 8; i++) {
        out[i] = (uint8_t)(desc >> (56 - 8 * i));
        out[8 + i] = (uint8_t)(hit->owner >> (56 - 8 * i));
        for (uint32_t col = 0; hit->element.kind == FMT_TAG_RELATIONSHIP && col < 3; col++)
            out[TOP_KEY + 8 * col + i] = (uint8_t)(rel[col] >> (56 - 8 * i));
    }
}

static cn_status search_open(struct exec_ctx *ctx, const val_ref *args, struct exec_proc_sink *sink, bool plain,
                             bool counting)
{
    uint64_t limit = 0;
    if (!counting) {
        if (args[2].tag != FMT_TAG_INTEGER) return exec_error(ctx, CN_ERR_TYPE, EXEC_DETAIL_ARG_TYPE, nullptr, 0);
        if (args[2].u.i < 0) return exec_error(ctx, CN_ERR_ARGUMENT, EXEC_DETAIL_ARG_VALUE, nullptr, 0);
        limit = (uint64_t)args[2].u.i;
    }
    mem_slab slab;
    CN_TRY(mem_slab_get(ctx->run.runtime, ctx->run.account, &slab));
    struct search_work *work = slab.ptr;
    memset(work, 0, sizeof *work);
    work->slab = slab;
    work->counting = counting;
    *work_slot(sink->state) = work;
    sink->cleanup = work_free;
    CN_TRY(fts_index_find(ctx, CAT_FT_INDEX, &args[0], &work->entry, &work->index));
    if (!counting) {
        const uint32_t payload = work->index.element == CAT_ELEM_REL ? REL_PAYLOAD : 0;
        CN_TRY(fts_topk_open(&work->top, &ctx->run, limit, TOP_KEY, TOP_KEY, payload));
        work->top_open = true;
    }
    const cn_status status = fts_query_open(&work->query, ctx, &work->index, &args[1], plain, ctx->run.error);
    if (status == CN_ERR_TYPE) return exec_error(ctx, status, EXEC_DETAIL_ARG_TYPE, nullptr, 0);
    CN_TRY(status);
    work->query_open = true;
    return CN_OK;
}

/* Hits into the top k, or counted; CN_PENDING after a step's share. */
static cn_status hits_step(struct search_work *work, struct sch_wait_desc *wait)
{
    for (uint32_t item = 0; item < STEP_HITS; item++) {
        const cn_status status = fts_query_next(&work->query, wait, &work->hit);
        if (status == CN_EOF) {
            work->phase = PH_EMIT;
            return CN_OK;
        }
        CN_TRY(status);
        if (work->counting) {
            work->count++;
            continue;
        }
        uint8_t ent[TOP_KEY + REL_PAYLOAD];
        top_entry(&work->hit, ent);
        CN_TRY(fts_topk_add(&work->top, ent));
    }
    return CN_PENDING;
}

/* A node, or a relationship from its source, type and target after the key. */
static val_ref element_value(const struct cat_index *index, const uint8_t *ent)
{
    const bool node = index->element != CAT_ELEM_REL;
    const uint64_t owner = u64_be(ent + 8);
    const uint64_t ids[5] = {index->graph, node ? owner : u64_be(ent + TOP_KEY), u64_be(ent + TOP_KEY + 8),
                             u64_be(ent + TOP_KEY + 16), owner};
    val_ref value = {.tag = node ? FMT_TAG_NODE : FMT_TAG_RELATIONSHIP};
    for (uint32_t i = 0; i < (node ? 2u : 5u); i++)
        for (uint32_t byte = 0; byte < 8; byte++) value.u.raw[8 * i + byte] = (uint8_t)(ids[i] >> (8 * byte));
    return value;
}

static double score_of(const uint8_t *ent)
{
    const uint64_t asc = ~u64_be(ent);
    const uint64_t bits = asc >> 63 != 0 ? asc ^ 1ull << 63 : ~asc;
    double score = 0;
    memcpy(&score, &bits, sizeof score);
    return score;
}

static cn_status emit_step(struct exec_ctx *ctx, struct search_work *work, struct exec_proc_sink *sink)
{
    if (work->counting) {
        const val_ref count = {.tag = FMT_TAG_INTEGER, .u.i = (int64_t)work->count};
        CN_TRY(sink->row(sink, &count, 1));
        work_free(ctx, sink->state);
        return CN_OK;
    }
    for (;;) {
        if (work->held == nullptr) {
            const cn_status status = fts_topk_next(&work->top, &work->held);
            if (status == CN_EOF) {
                work_free(ctx, sink->state);
                return CN_OK;
            }
            CN_TRY(status);
        }
        const val_ref row[2] = {element_value(&work->index, work->held),
                                {.tag = FMT_TAG_FLOAT, .u.f = score_of(work->held)}};
        CN_TRY(sink->row(sink, row, 2));
        work->held = nullptr;
    }
}

static cn_status search_call(struct exec_ctx *ctx, const val_ref *args, struct exec_proc_sink *sink, bool plain,
                             bool counting)
{
    if (*work_slot(sink->state) == nullptr) CN_TRY(search_open(ctx, args, sink, plain, counting));
    struct search_work *work = *work_slot(sink->state);
    for (;;) {
        bool done = false;
        switch (work->phase) {
        case PH_QUERY:
            CN_TRY(fts_query_step(&work->query, ctx->wait, &done));
            if (!done) return CN_PENDING;
            work->phase = PH_HITS;
            break;
        case PH_HITS: CN_TRY(hits_step(work, ctx->wait)); break;
        default: return emit_step(ctx, work, sink);
        }
    }
}

static cn_status proc_search(struct exec_ctx *ctx, const val_ref *args, uint32_t, struct exec_proc_sink *sink)
{
    return search_call(ctx, args, sink, true, false);
}

static cn_status proc_query(struct exec_ctx *ctx, const val_ref *args, uint32_t, struct exec_proc_sink *sink)
{
    return search_call(ctx, args, sink, false, false);
}

static cn_status proc_count(struct exec_ctx *ctx, const val_ref *args, uint32_t, struct exec_proc_sink *sink)
{
    return search_call(ctx, args, sink, false, true);
}

enum : uint32_t {
    T_STRING = 1u << FMT_TAG_STRING,
    T_INTEGER = 1u << FMT_TAG_INTEGER,
    T_ELEMENT = 1u << FMT_TAG_NODE | 1u << FMT_TAG_RELATIONSHIP,
};
static const struct func_column scored[] = {{"node", 4, T_ELEMENT}, {"score", 5, 1u << FMT_TAG_FLOAT}};
static const struct func_column counted[] = {{"count", 5, T_INTEGER}};

// cppcheck-suppress constParameterPointer ; call is a function
cn_status fts_proc_register(struct exec_funcs *funcs, const char *name, exec_proc_fn *call,
                            const struct func_column *outputs, uint16_t n_outputs, const uint32_t *arg_types,
                            uint16_t argc_min, uint16_t argc_max, uint8_t flags)
{
    struct func_entry entry = {
        .name = name,
        // NOLINTNEXTLINE(performance-no-int-to-ptr): impl holds the procedure's pointer
        .impl = (const void *)(uintptr_t)call,
        .name_len = (uint32_t)strlen(name),
        .langs = CALL_LANGS,
        .argc_min = argc_min,
        .argc_max = argc_max,
        .kind = FUNC_PROCEDURE_TABLE,
        .error_rule = FUNC_ERR_ANY,
        .side_effect = FUNC_FX_READS,
        .flags = flags,
        .outputs = outputs,
        .n_outputs = n_outputs,
    };
    memcpy(entry.arg_types, arg_types, sizeof(uint32_t) * argc_max);
    return exec_func_register(funcs, &entry);
}

cn_status fts_search_register(struct exec_funcs *funcs)
{
    static const uint32_t searched[] = {T_STRING, T_STRING, T_INTEGER};
    CN_TRY(fts_proc_register(funcs, "fts.search", proc_search, scored, 2, searched, 3, 3, 0));
    CN_TRY(fts_proc_register(funcs, "fts.query", proc_query, scored, 2, searched, 3, 3, 0));
    return fts_proc_register(funcs, "fts.count", proc_count, counted, 1, searched, 2, 2, 0);
}
