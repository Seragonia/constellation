/* db.indexes: the indexes of the bound graph, one row each, with their settings as CREATE took them. */
#include <string.h>

#include "bt.h"
#include "exec.h"
#include "fts.h"
#include "mem.h"
#include "store.h"
#include "vec_internal.h"

enum : uint8_t { CELL_NAME, CELL_LABELS, CELL_PROPS, CELL_OPTIONS, CELL_INNER, CELLS };

/* One built value: a string, list or map of any length; a large one is referenced by the statement while held. */
struct held {
    struct val_builder builder;
    val_ref value;
    bool open;
    uint8_t bytes[FMT_INLINE_VALUE_MAX]; /* an inline value, so no page stays pinned past the turn */
};

struct list_work {
    mem_slab slab;
    struct store_cat_cursor cur;
    struct cat_entry entry;
    struct cat_index index;
    struct held cell[CELLS];
    const char *type; /* of the row not taken; nullptr when none */
};
static_assert(sizeof(struct list_work) <= MEM_SLAB_BYTES);

struct builder_sink {
    struct val_sink base;
    struct val_builder *builder;
    uint64_t n;
};

static cn_status builder_write(struct val_sink *sink, const uint8_t *bytes, uint32_t n)
{
    struct builder_sink *out = (struct builder_sink *)(void *)sink;
    out->n += n;
    return out->builder != nullptr ? val_builder_append(out->builder, (cn_slice){bytes, n}) : CN_OK;
}

static void held_close(struct exec_ctx *ctx, struct held *held)
{
    if (!held->open) return;
    if (held->value.tag == FMT_TAG_LOB_REF) exec_lob_unref(ctx->lobs, (const lob_loc *)(const void *)held->value.u.raw);
    val_builder_close(&held->builder);
    *held = (struct held){0};
}

static cn_status held_begin(struct exec_ctx *ctx, struct held *held, uint8_t tag)
{
    held_close(ctx, held);
    held->open = true;
    held->value = (val_ref){.tag = FMT_TAG_NULL};
    return val_builder_init(&held->builder, &ctx->run, tag);
}

static cn_status held_end(struct exec_ctx *ctx, struct held *held)
{
    CN_TRY(val_builder_finish(&held->builder, &held->value));
    if (held->value.tag != FMT_TAG_LOB_REF) {
        val_builder_keep(&held->builder, &held->value, held->bytes);
        return CN_OK;
    }
    const cn_status status = exec_lob_ref(ctx->lobs, (const lob_loc *)(const void *)held->value.u.raw);
    if (status != CN_OK) lob_drop_temp(&ctx->run, (const lob_loc *)(const void *)held->value.u.raw);
    if (status != CN_OK) held->value = (val_ref){.tag = FMT_TAG_NULL};
    return status;
}

static void work_free(struct exec_ctx *ctx, uint8_t *state)
{
    struct list_work *work = *(struct list_work **)(void *)state;
    if (work == nullptr) return;
    for (uint32_t i = 0; i < CELLS; i++) held_close(ctx, &work->cell[i]);
    mem_slab_put(ctx->run.runtime, ctx->run.account, work->slab);
    *(struct list_work **)(void *)state = nullptr;
}

/* A name as one string item of a list: its length first, so it is read twice. */
static cn_status name_item(struct exec_ctx *ctx, struct val_builder *builder, uint8_t kind, uint64_t id)
{
    struct builder_sink count = {.base.write = builder_write};
    CN_TRY(store_name_get(ctx->txn, kind, id, &count.base));
    uint8_t head[1 + 10];
    base_wcursor cur = {head, head + sizeof head};
    CN_ASSERT(base_wr_u8(&cur, FMT_TAG_STRING) && base_wr_leb128(&cur, count.n));
    CN_TRY(val_builder_append(builder, (cn_slice){head, (size_t)(cur.p - head)}));
    struct builder_sink sink = {.base.write = builder_write, .builder = builder};
    return store_name_get(ctx->txn, kind, id, &sink.base);
}

/* One map entry: the key's length and bytes, then the value's encoding. */
static cn_status map_entry(struct val_builder *builder, const char *key, const val_ref *value)
{
    const size_t len = strlen(key);
    uint8_t head[10];
    base_wcursor cur = {head, head + sizeof head};
    CN_ASSERT(base_wr_leb128(&cur, len));
    CN_TRY(val_builder_append(builder, (cn_slice){head, (size_t)(cur.p - head)}));
    CN_TRY(val_builder_append(builder, (cn_slice){(const uint8_t *)key, len}));
    struct builder_sink sink = {.base.write = builder_write, .builder = builder};
    return val_encode(value, &sink.base);
}

static val_ref text_value(const char *text)
{
    return (val_ref){.tag = FMT_TAG_STRING, .u.s = {(const uint8_t *)text, strlen(text)}};
}

/* indexConfig's settings, keys in byte order, as 18-search.md names them. */
static cn_status config_entries(const struct cat_index *index, struct val_builder *builder)
{
    if (index->index_kind == CAT_INDEX_VEC) {
        struct vec_spec spec;
        CN_TRY(vec_spec_decode(index->spec, &spec));
        const val_ref dims = {.tag = FMT_TAG_INTEGER, .u.i = spec.dims};
        const val_ref metric = text_value(spec.metric == VEC_COSINE ? "cosine"
                                          : spec.metric == VEC_L2SQ ? "euclidean"
                                                                    : "ip");
        CN_TRY(map_entry(builder, "vector.dimensions", &dims));
        return map_entry(builder, "vector.similarity_function", &metric);
    }
    if (index->index_kind != CAT_INDEX_FTS) return CN_OK;
    struct fts_tok_spec spec;
    CN_TRY(fts_spec_decode(index->spec, &spec));
    const val_ref analyzer = text_value(spec.kind == FTS_TOK_UNICODE61 ? "unicode61"
                                        : spec.kind == FTS_TOK_PORTER  ? "porter"
                                                                       : "trigram");
    const val_ref case_sensitive = {.tag = spec.case_sensitive ? FMT_TAG_TRUE : FMT_TAG_FALSE};
    const val_ref diacritics = {.tag = FMT_TAG_INTEGER, .u.i = spec.remove_diacritics};
    const val_ref separators = {.tag = FMT_TAG_STRING, .u.s = spec.separators};
    const val_ref tokenchars = {.tag = FMT_TAG_STRING, .u.s = spec.tokenchars};
    CN_TRY(map_entry(builder, "fulltext.analyzer", &analyzer));
    CN_TRY(map_entry(builder, "fulltext.case_sensitive", &case_sensitive));
    CN_TRY(map_entry(builder, "fulltext.remove_diacritics", &diacritics));
    CN_TRY(map_entry(builder, "fulltext.separators", &separators));
    return map_entry(builder, "fulltext.tokenchars", &tokenchars);
}

static cn_status index_row(struct exec_ctx *ctx, struct list_work *work)
{
    const struct cat_index *index = &work->index;
    struct held *cell = work->cell;
    struct builder_sink sink = {.base.write = builder_write, .builder = &cell[CELL_NAME].builder};
    CN_TRY(held_begin(ctx, &cell[CELL_NAME], FMT_TAG_STRING));
    CN_TRY(store_name_get(ctx->txn, FMT_NAME_SCHEMA, index->id, &sink.base));
    CN_TRY(held_end(ctx, &cell[CELL_NAME]));
    CN_TRY(held_begin(ctx, &cell[CELL_LABELS], FMT_TAG_LIST));
    CN_TRY(name_item(ctx, &cell[CELL_LABELS].builder, index->element == CAT_ELEM_REL ? FMT_NAME_RTYPE : FMT_NAME_LABEL,
                     index->label));
    CN_TRY(held_end(ctx, &cell[CELL_LABELS]));
    CN_TRY(held_begin(ctx, &cell[CELL_PROPS], FMT_TAG_LIST));
    for (uint32_t i = 0; i < index->n_props; i++)
        CN_TRY(name_item(ctx, &cell[CELL_PROPS].builder, FMT_NAME_PROPERTY, index->props[i]));
    CN_TRY(held_end(ctx, &cell[CELL_PROPS]));
    CN_TRY(held_begin(ctx, &cell[CELL_INNER], FMT_TAG_MAP));
    CN_TRY(config_entries(index, &cell[CELL_INNER].builder));
    CN_TRY(held_end(ctx, &cell[CELL_INNER]));
    CN_TRY(held_begin(ctx, &cell[CELL_OPTIONS], FMT_TAG_MAP));
    CN_TRY(map_entry(&cell[CELL_OPTIONS].builder, "indexConfig", &cell[CELL_INNER].value));
    CN_TRY(held_end(ctx, &cell[CELL_OPTIONS]));
    work->type = index->index_kind == CAT_INDEX_FTS   ? "FULLTEXT"
                 : index->index_kind == CAT_INDEX_VEC ? "VECTOR"
                                                      : "RANGE";
    return CN_OK;
}

static cn_status proc_indexes(struct exec_ctx *ctx, const val_ref *, uint32_t, struct exec_proc_sink *sink)
{
    struct list_work *work = *(struct list_work **)(void *)sink->state;
    if (work == nullptr) {
        mem_slab slab;
        CN_TRY(mem_slab_get(ctx->run.runtime, ctx->run.account, &slab));
        work = slab.ptr;
        memset(work, 0, sizeof *work);
        work->slab = slab;
        store_constraints_open(ctx->txn, sink->graph, &work->cur);
        *(struct list_work **)(void *)sink->state = work;
        sink->cleanup = work_free;
    }
    for (;;) {
        if (work->type != nullptr) {
            const bool rel = work->index.element == CAT_ELEM_REL;
            const val_ref row[6] = {
                work->cell[CELL_NAME].value,   text_value(work->type),       text_value(rel ? "RELATIONSHIP" : "NODE"),
                work->cell[CELL_LABELS].value, work->cell[CELL_PROPS].value, work->cell[CELL_OPTIONS].value};
            CN_TRY(sink->row(sink, row, 6));
            for (uint32_t i = 0; i < CELLS; i++) held_close(ctx, &work->cell[i]);
            work->type = nullptr;
        }
        const cn_status status = store_constraints_next(ctx->txn, &work->cur, &work->entry);
        if (status == CN_EOF) {
            work_free(ctx, sink->state);
            return CN_OK;
        }
        CN_TRY(status);
        if (work->entry.kind == CAT_CONSTRAINT) continue;
        CN_TRY(store_cat_index_decode(&work->entry, &work->index));
        CN_TRY(index_row(ctx, work));
    }
}

static const struct func_column listed[] = {
    {"name", 4, 1u << FMT_TAG_STRING},        {"type", 4, 1u << FMT_TAG_STRING},
    {"entityType", 10, 1u << FMT_TAG_STRING}, {"labelsOrTypes", 13, 1u << FMT_TAG_LIST},
    {"properties", 10, 1u << FMT_TAG_LIST},   {"options", 7, 1u << FMT_TAG_MAP}};

cn_status vec_indexes_register(struct exec_funcs *funcs)
{
    static const uint32_t none[1] = {0};
    return fts_proc_register(funcs, "db.indexes", proc_indexes, listed, 6, none, 0, 0, 0);
}
