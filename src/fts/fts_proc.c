/* The fts.* procedures: each searches one full-text index, named by a string, at the statement's view. */
#include <string.h>

#include "exec.h"
#include "fts.h"
#include "fts_internal.h"
#include "mem.h"

enum : uint32_t { STEP_HITS = 1024, TOP_KEY = 16, REL_PAYLOAD = 24, CALL_LANGS = 1u << 1 | 1u << 2 };
enum : uint8_t { PH_QUERY, PH_HITS, PH_EMIT };

struct search_work {
    struct fts_query query;
    struct fts_topk top;
    struct cat_entry entry;
    struct cat_index index; /* its spec borrows entry */
    struct fts_hit hit;
    mem_slab slab;
    uint64_t limit, count, passed; /* passed: the rows of the top k behind held */
    const uint8_t *held;           /* a top entry the sink has not taken */
    bool query_open, counting;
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
    if (work->query_open) fts_query_close(&work->query);
    fts_topk_close(&work->top);
    mem_slab_put(ctx->run.runtime, ctx->run.account, work->slab);
    state_of(state)->work = nullptr;
}

cn_status fts_index_find(struct exec_ctx *ctx, uint8_t cat_kind, const val_ref *name, struct cat_entry *entry,
                         struct cat_index *out)
{
    // A name too long for an inline value is longer than any stored name.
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

/* A top entry's first bytes: descending on score. */
static void top_score(double score, uint8_t out[8])
{
    uint64_t bits = 0;
    memcpy(&bits, &score, sizeof bits);
    base_put_be64(out, ~(bits >> 63 != 0 ? ~bits : bits | 1ull << 63));
}

/* The rest of it: ascending on owner, then a relationship's source, type and target. */
static void top_owner(const struct fts_hit *hit, uint8_t *out)
{
    const uint64_t rel[3] = {hit->element.node, hit->element.type, hit->element.dst};
    base_put_be64(out + 8, hit->owner);
    for (uint32_t col = 0; hit->element.kind == FMT_TAG_RELATIONSHIP && col < 3; col++)
        base_put_be64(out + TOP_KEY + 8 * (size_t)col, rel[col]);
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
    state_of(sink->state)->work = work;
    sink->cleanup = work_free;
    work->limit = limit;
    CN_TRY(fts_index_find(ctx, CAT_FT_INDEX, &args[0], &work->entry, &work->index));
    const cn_status status =
        fts_query_open(&work->query, ctx, &work->index, &args[1], plain, counting, sink->extra, ctx->run.error);
    if (status == CN_ERR_TYPE) return exec_error(ctx, status, EXEC_DETAIL_ARG_TYPE, nullptr, 0);
    CN_TRY(status);
    work->query_open = true;
    return CN_OK;
}

/* Hits to top k (or count) or CN_PENDING from a step's share. The owner is read for a hit whose score can stay. */
static cn_status hits_step(struct search_work *work)
{
    for (uint32_t item = 0; item < STEP_HITS; item++) {
        const cn_status status = fts_query_next(&work->query, &work->hit);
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
        top_score(work->hit.score, ent);
        if (!fts_topk_takes(&work->top, ent, 8)) continue;
        CN_TRY(fts_query_owner(&work->query, &work->hit));
        top_owner(&work->hit, ent);
        CN_TRY(fts_topk_add(&work->top, ent));
    }
    fts_query_rest(&work->query);
    return CN_PENDING;
}

/* A node, or a relationship built from its source, type and target after the key. */
static val_ref element_value(const struct cat_index *index, const uint8_t *ent)
{
    const bool node = index->element != CAT_ELEM_REL;
    const uint64_t owner = base_be64(ent + 8);
    const uint64_t ids[5] = {index->graph, node ? owner : base_be64(ent + TOP_KEY), base_be64(ent + TOP_KEY + 8),
                             base_be64(ent + TOP_KEY + 16), owner};
    return node ? exec_element(FMT_TAG_NODE, ids, 2) : exec_element(FMT_TAG_RELATIONSHIP, ids, 5);
}

static double score_of(const uint8_t *ent)
{
    const uint64_t asc = ~base_be64(ent);
    const uint64_t bits = asc >> 63 != 0 ? asc ^ 1ull << 63 : ~asc;
    double score = 0;
    memcpy(&score, &bits, sizeof score);
    return score;
}

static cn_status emit_step(struct exec_ctx *ctx, struct search_work *work, struct exec_proc_sink *sink)
{
    uint64_t *taken = &state_of(sink->state)->taken;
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
        if (work->passed == *taken) {
            const val_ref row[2] = {element_value(&work->index, work->held),
                                    {.tag = FMT_TAG_FLOAT, .u.f = score_of(work->held)}};
            CN_TRY(sink->row(sink, row, 2));
            ++*taken;
        }
        work->passed++;
        work->held = nullptr;
    }
}

static cn_status search_step(struct exec_ctx *ctx, struct search_work *work, struct exec_proc_sink *sink)
{
    for (;;) {
        bool done = false;
        switch (work->phase) {
        case PH_QUERY:
            CN_TRY(fts_query_step(&work->query, ctx->wait, &done));
            if (!done) return CN_PENDING;
            // Only now: the evaluation needs the slabs.
            if (!work->counting)
                CN_TRY(fts_topk_open(&work->top, &ctx->run, work->limit, TOP_KEY, TOP_KEY,
                                     work->index.element == CAT_ELEM_REL ? REL_PAYLOAD : 0));
            work->phase = PH_HITS;
            break;
        case PH_HITS: CN_TRY(hits_step(work)); break;
        default: return emit_step(ctx, work, sink);
        }
    }
}

static cn_status search_call(struct exec_ctx *ctx, const val_ref *args, struct exec_proc_sink *sink, bool plain,
                             bool counting)
{
    const struct search_state *state = state_of(sink->state);
    cn_status status = state->work == nullptr ? search_open(ctx, args, sink, plain, counting) : CN_OK;
    if (status == CN_OK) status = search_step(ctx, state->work, sink);
    // What a refused page cut short is not taken up again: the next call searches from the start. Not so for a row that
    // the sink refused.
    if (status == CN_ERR_NO_FRAME && state->work != nullptr && state->work->held == nullptr)
        work_free(ctx, sink->state);
    return status;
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

cn_status fts_proc_register(struct exec_funcs *funcs, const char *name, exec_proc_fn *call,
                            const struct func_column *outputs, uint16_t n_outputs, const uint32_t *arg_types,
                            uint16_t argc_min, uint16_t argc_max, uint8_t flags, uint8_t min_slabs)
{
    struct func_entry entry = {
        .name = name,
        .impl = (const void *)(uintptr_t)call,
        .name_len = (uint32_t)strlen(name),
        .langs = CALL_LANGS,
        .argc_min = argc_min,
        .argc_max = argc_max,
        .kind = FUNC_PROCEDURE_TABLE,
        .error_rule = FUNC_ERR_ANY,
        .side_effect = FUNC_FX_READS,
        .flags = flags,
        .min_slabs = min_slabs,
        .outputs = outputs,
        .n_outputs = n_outputs,
    };
    memcpy(entry.arg_types, arg_types, sizeof(uint32_t) * argc_max);
    return exec_func_register(funcs, &entry);
}

cn_status fts_search_register(struct exec_funcs *funcs)
{
    static const uint32_t searched[] = {T_STRING, T_STRING, T_INTEGER};
    CN_TRY(
        fts_proc_register(funcs, "fts.search", proc_search, scored, 2, searched, 3, 3, FUNC_GROWS, FTS_SEARCH_SLABS));
    CN_TRY(fts_proc_register(funcs, "fts.query", proc_query, scored, 2, searched, 3, 3, FUNC_GROWS, FTS_SEARCH_SLABS));
    return fts_proc_register(funcs, "fts.count", proc_count, counted, 1, searched, 2, 2, FUNC_GROWS, FTS_SEARCH_SLABS);
}
