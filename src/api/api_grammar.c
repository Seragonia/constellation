/* cn_grammar_export: the db.grammar procedure run as a statement of the connection. Its rows are the language's
 * productions, then the labels, relationship types and property keys of the view, each kind in name byte order. */
#include <stdio.h>
#include <string.h>

#include "api_internal.h"
#include "exec.h"
#include "lang.h"
#include "mem.h"
#include "store.h"
#include "val.h"

enum : uint32_t {
    CALL_LANGS = 1u << CN_LANG_OPENCYPHER | 1u << CN_LANG_GQL,
    /* KS_NAMES keys: the keyspace tag, the kind, then the escaped name; a cut one keeps its first bytes, a mark, a
     * hash and a disambiguator, and only the full names put cut keys that share those first bytes in order. */
    NAME_STEM = 3 + FMT_KEY_CUT_PREFIX,
    NAME_CUT_KEY = NAME_STEM + 2 + FMT_KEY_HASH_BYTES + FMT_KEY_DISAMB_BYTES,
};
enum : uint8_t { PH_PRODUCTIONS, PH_NAMES, PH_DONE };

/* One string built in temp storage, inline in bytes, or large with the reference this file holds. */
struct held {
    struct val_builder builder;
    val_ref value;
    bool open;
    uint8_t bytes[FMT_INLINE_VALUE_MAX];
};

struct grammar_work {
    mem_slab slab;
    const struct lang_frontend *frontend;
    struct store_iter iter;
    const struct store_rows *rows;
    struct held cell[2]; /* the name and text of the row the sink has not taken */
    struct held last;    /* in a group of cut keys, the name given last */
    struct held best;    /* the smallest name after last that a pass has seen */
    const char *kind;    /* of the row not taken; nullptr when none */
    uint32_t production, at;
    uint16_t low_len;
    uint8_t phase;
    bool iter_open, in_group, have_last;
    uint8_t low[NAME_CUT_KEY + 1]; /* the next name key to read */
    uint8_t stem[NAME_STEM];
};
static_assert(sizeof(struct grammar_work) <= MEM_SLAB_BYTES);

static struct grammar_work **work_slot(uint8_t *state)
{
    return (struct grammar_work **)(void *)state;
}

static void held_close(struct exec_ctx *ctx, struct held *held)
{
    if (!held->open) return;
    if (held->value.tag == FMT_TAG_LOB_REF) exec_lob_unref(ctx->lobs, (const lob_loc *)(const void *)held->value.u.raw);
    val_builder_close(&held->builder);
    *held = (struct held){0};
}

static void work_free(struct exec_ctx *ctx, uint8_t *state)
{
    struct grammar_work *work = *work_slot(state);
    if (work == nullptr) return;
    if (work->iter_open) store_iter_close(&work->iter);
    for (uint32_t i = 0; i < 2; i++) held_close(ctx, &work->cell[i]);
    held_close(ctx, &work->last);
    held_close(ctx, &work->best);
    mem_slab_put(ctx->run.runtime, ctx->run.account, work->slab);
    *work_slot(state) = nullptr;
}

struct builder_sink {
    struct val_sink base;
    struct val_builder *builder;
};

static cn_status builder_write(struct val_sink *sink, const uint8_t *bytes, uint32_t n)
{
    return val_builder_append(((struct builder_sink *)(void *)sink)->builder, (cn_slice){bytes, n});
}

static cn_status held_begin(struct exec_ctx *ctx, struct held *held, struct builder_sink *sink)
{
    held_close(ctx, held);
    held->open = true;
    held->value = (val_ref){.tag = FMT_TAG_NULL};
    *sink = (struct builder_sink){.base.write = builder_write, .builder = &held->builder};
    return val_builder_init(&held->builder, &ctx->run, FMT_TAG_STRING);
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

static cn_status held_name(struct exec_ctx *ctx, struct held *held, uint8_t kind, uint64_t id)
{
    struct builder_sink sink;
    CN_TRY(held_begin(ctx, held, &sink));
    CN_TRY(store_name_get(ctx->txn, kind, id, &sink.base));
    return held_end(ctx, held);
}

/* The row's text: the name as the language quotes it, or null for a name the language has no spelling of. */
static cn_status held_quoted(struct exec_ctx *ctx, const struct lang_frontend *frontend, struct held *held,
                             const val_ref *name)
{
    struct val_reader reader;
    struct base_src src;
    struct builder_sink sink;
    CN_TRY(held_begin(ctx, held, &sink));
    CN_TRY(val_src_open(&src, &reader, name, &ctx->run));
    const cn_status status = frontend->quote_name(&src, &sink.base);
    if (status == CN_ERR_UNSUPPORTED) {
        held_close(ctx, held);
        return CN_OK;
    }
    CN_TRY(status);
    return held_end(ctx, held);
}

/* Compares a name streamed through it with ref: cmp ends as the sign of name minus ref. */
struct cmp_sink {
    struct val_sink base;
    const struct base_src *ref;
    uint64_t off;
    int cmp;
    uint8_t buf[512];
};

static cn_status cmp_write(struct val_sink *sink, const uint8_t *bytes, uint32_t n)
{
    struct cmp_sink *cmp = (struct cmp_sink *)(void *)sink;
    for (uint32_t at = 0; cmp->cmp == 0 && at < n;) {
        if (cmp->off == cmp->ref->len) {
            cmp->cmp = 1;
            break;
        }
        const uint64_t left = cmp->ref->len - cmp->off;
        const uint32_t want = (uint32_t)(n - at < sizeof cmp->buf ? n - at : sizeof cmp->buf);
        uint32_t got = 0;
        CN_TRY(cmp->ref->read_at(cmp->ref, cmp->off, cmp->buf, want < left ? want : (uint32_t)left, &got));
        if (got == 0) return CN_ERR_CORRUPT_PAGE;
        const int diff = memcmp(bytes + at, cmp->buf, got);
        cmp->cmp = diff < 0 ? -1 : diff > 0 ? 1 : 0;
        at += got;
        cmp->off += got;
    }
    return CN_OK;
}

static cn_status name_cmp(struct exec_ctx *ctx, uint8_t kind, uint64_t id, const val_ref *ref, int *out)
{
    struct val_reader reader;
    struct base_src src;
    CN_TRY(val_src_open(&src, &reader, ref, &ctx->run));
    struct cmp_sink sink = {.base.write = cmp_write, .ref = &src};
    CN_TRY(store_name_get(ctx->txn, kind, id, &sink.base));
    *out = sink.cmp != 0 ? sink.cmp : sink.off < src.len ? -1 : 0;
    return CN_OK;
}

static const char *kind_text(uint8_t kind)
{
    return kind == FMT_NAME_LABEL ? "label" : kind == FMT_NAME_RTYPE ? "type" : "property";
}

/* The row of one production: its name, and its rule as "name ::= body". */
static cn_status production_row(struct exec_ctx *ctx, struct grammar_work *work)
{
    const struct lang_production *prod = &work->frontend->grammar[work->production++];
    const size_t name_len = strlen(prod->name);
    struct builder_sink sink;
    CN_TRY(held_begin(ctx, &work->cell[0], &sink));
    CN_TRY(builder_write(&sink.base, (const uint8_t *)prod->name, (uint32_t)name_len));
    CN_TRY(held_end(ctx, &work->cell[0]));
    CN_TRY(held_begin(ctx, &work->cell[1], &sink));
    static const char defines[] = " ::= ";
    if (strncmp(prod->ebnf, prod->name, name_len) != 0 || strncmp(prod->ebnf + name_len, defines, 4) != 0) {
        CN_TRY(builder_write(&sink.base, (const uint8_t *)prod->name, (uint32_t)name_len));
        CN_TRY(builder_write(&sink.base, (const uint8_t *)defines, sizeof defines - 1));
    }
    CN_TRY(builder_write(&sink.base, (const uint8_t *)prod->ebnf, (uint32_t)strlen(prod->ebnf)));
    CN_TRY(held_end(ctx, &work->cell[1]));
    work->kind = "production";
    return CN_OK;
}

static cn_status name_row(struct exec_ctx *ctx, struct grammar_work *work, uint8_t kind, uint64_t id)
{
    CN_TRY(held_name(ctx, &work->cell[0], kind, id));
    CN_TRY(held_quoted(ctx, work->frontend, &work->cell[1], &work->cell[0].value));
    work->kind = kind_text(kind);
    return CN_OK;
}

static cn_status row_id(const struct store_row *row, uint64_t *id)
{
    base_cursor cur = {row->value.ptr, row->value.ptr + row->value.len};
    if (row->value_is_lob || !base_rd_u64le(&cur, id)) return CN_ERR_CORRUPT_PAGE;
    return CN_OK;
}

/* The first key past every key that starts with stem. */
static uint16_t stem_after(const uint8_t *stem, uint8_t *out)
{
    uint32_t len = NAME_STEM;
    memcpy(out, stem, len);
    while (out[len - 1] == 0xFF) len--;
    out[len - 1]++;
    return (uint16_t)len;
}

/* One pass over the group of cut keys that share the stem: the row of the smallest name after the last one given, or
 * the end of the group. */
static cn_status group_step(struct exec_ctx *ctx, struct grammar_work *work)
{
    const uint8_t kind = work->stem[2];
    uint8_t high[NAME_STEM];
    const uint16_t high_len = stem_after(work->stem, high);
    CN_TRY(store_iter_open(&work->iter, ctx->txn, &ctx->run, FMT_KS_NAMES, 0, 0, (cn_slice){work->stem, NAME_STEM},
                           (cn_slice){high, high_len}, nullptr));
    work->iter_open = true;
    bool found = false;
    uint64_t best_id = 0;
    for (;;) {
        const struct store_rows *rows = nullptr;
        const cn_status status = store_iter_next_rows(&work->iter, &rows);
        if (status == CN_EOF) break;
        CN_TRY(status);
        for (uint32_t i = 0; i < rows->n; i++) {
            uint64_t id = 0;
            int cmp = 0;
            CN_TRY(row_id(&rows->row[i], &id));
            if (work->have_last) CN_TRY(name_cmp(ctx, kind, id, &work->last.value, &cmp));
            if (work->have_last && cmp <= 0) continue;
            if (found) CN_TRY(name_cmp(ctx, kind, id, &work->best.value, &cmp));
            if (found && cmp >= 0) continue;
            CN_TRY(held_name(ctx, &work->best, kind, id));
            found = true;
            best_id = id;
        }
    }
    store_iter_close(&work->iter);
    work->iter_open = false;
    if (!found) {
        work->in_group = false;
        work->low_len = stem_after(work->stem, work->low);
        return CN_OK;
    }
    held_close(ctx, &work->last);
    memcpy(&work->last, &work->best, sizeof work->last);
    if (work->last.value.tag == FMT_TAG_STRING) work->last.value.u.s.ptr = work->last.bytes;
    memset(&work->best, 0, sizeof work->best);
    work->have_last = true;
    return name_row(ctx, work, kind, best_id);
}

/* The next label, type or property row; CN_EOF after the last. */
static cn_status names_step(struct exec_ctx *ctx, struct grammar_work *work)
{
    if (work->in_group) return group_step(ctx, work);
    if (!work->iter_open) {
        const uint8_t high[3] = {(uint8_t)(FMT_KS_NAMES >> 8), (uint8_t)FMT_KS_NAMES, FMT_NAME_PROPERTY + 1};
        CN_TRY(store_iter_open(&work->iter, ctx->txn, &ctx->run, FMT_KS_NAMES, 0, 0, (cn_slice){work->low, work->low_len},
                               (cn_slice){high, sizeof high}, nullptr));
        work->iter_open = true;
        work->rows = nullptr;
    }
    while (work->rows == nullptr || work->at == work->rows->n) {
        CN_TRY(store_iter_next_rows(&work->iter, &work->rows));
        work->at = 0;
    }
    const struct store_row *row = &work->rows->row[work->at++];
    const uint8_t kind = row->key.len > 3 ? row->key.ptr[2] : 0;
    if (kind < FMT_NAME_LABEL || kind > FMT_NAME_PROPERTY || row->key.len > NAME_CUT_KEY) return CN_ERR_CORRUPT_PAGE;
    if (row->key.len == NAME_CUT_KEY) {
        memcpy(work->stem, row->key.ptr, NAME_STEM);
        work->in_group = true;
        work->have_last = false;
        store_iter_close(&work->iter);
        work->iter_open = false;
        return group_step(ctx, work);
    }
    uint64_t id = 0;
    CN_TRY(row_id(row, &id));
    memcpy(work->low, row->key.ptr, row->key.len);
    work->low[row->key.len] = 0;
    work->low_len = (uint16_t)(row->key.len + 1);
    return name_row(ctx, work, kind, id);
}

static cn_status grammar_open(struct exec_ctx *ctx, const val_ref *args, struct exec_proc_sink *sink)
{
    if (args[0].tag != FMT_TAG_INTEGER) return exec_error(ctx, CN_ERR_TYPE, EXEC_DETAIL_ARG_TYPE, nullptr, 0);
    const struct lang_frontend *frontend =
        args[0].u.i > 0 && args[0].u.i <= CN_LANG_GRAPHQL ? lang_frontend_find((cn_lang)args[0].u.i) : nullptr;
    if (frontend == nullptr) return exec_error(ctx, CN_ERR_ARGUMENT, EXEC_DETAIL_ARG_VALUE, nullptr, 0);
    mem_slab slab;
    CN_TRY(mem_slab_get(ctx->run.runtime, ctx->run.account, &slab));
    struct grammar_work *work = slab.ptr;
    memset(work, 0, sizeof *work);
    work->slab = slab;
    work->frontend = frontend;
    work->low[0] = (uint8_t)(FMT_KS_NAMES >> 8);
    work->low[1] = (uint8_t)FMT_KS_NAMES;
    work->low[2] = FMT_NAME_LABEL;
    work->low_len = 3;
    *work_slot(sink->state) = work;
    sink->cleanup = work_free;
    return CN_OK;
}

static cn_status proc_grammar(struct exec_ctx *ctx, const val_ref *args, uint32_t, struct exec_proc_sink *sink)
{
    if (*work_slot(sink->state) == nullptr) CN_TRY(grammar_open(ctx, args, sink));
    struct grammar_work *work = *work_slot(sink->state);
    for (;;) {
        if (work->kind != nullptr) {
            const val_ref row[3] = {
                {.tag = FMT_TAG_STRING, .u.s = {(const uint8_t *)work->kind, strlen(work->kind)}},
                work->cell[0].value, work->cell[1].value};
            const cn_status status = sink->row(sink, row, 3);
            if (status == CN_PENDING && work->iter_open) {
                store_iter_close(&work->iter);
                work->iter_open = false;
            }
            CN_TRY(status);
            held_close(ctx, &work->cell[0]);
            held_close(ctx, &work->cell[1]);
            work->kind = nullptr;
        }
        if (work->phase == PH_PRODUCTIONS && work->production < work->frontend->production_count) {
            CN_TRY(production_row(ctx, work));
            continue;
        }
        if (work->phase == PH_PRODUCTIONS) work->phase = PH_NAMES;
        const cn_status status = work->phase == PH_NAMES ? names_step(ctx, work) : CN_EOF;
        if (status != CN_EOF) {
            CN_TRY(status);
            continue;
        }
        work_free(ctx, sink->state);
        return CN_OK;
    }
}

static const struct func_column grammar_outputs[] = {
    {"kind", 4, 1u << FMT_TAG_STRING},
    {"name", 4, 1u << FMT_TAG_STRING},
    {"text", 4, 1u << FMT_TAG_STRING | 1u << FMT_TAG_NULL}};

cn_status api_grammar_register(struct exec_funcs *funcs)
{
    static const char name[] = "db.grammar";
    const struct func_entry entry = {
        .name = name,
        // NOLINTNEXTLINE(performance-no-int-to-ptr): impl holds the procedure's pointer
        .impl = (const void *)(uintptr_t)proc_grammar,
        .name_len = sizeof name - 1,
        .langs = CALL_LANGS,
        .arg_types = {1u << FMT_TAG_INTEGER},
        .argc_min = 1,
        .argc_max = 1,
        .kind = FUNC_PROCEDURE_TABLE,
        .error_rule = FUNC_ERR_ANY,
        .side_effect = FUNC_FX_READS,
        .outputs = grammar_outputs,
        .n_outputs = 3,
    };
    return exec_func_register(funcs, &entry);
}

cn_status cn_grammar_export(cn_conn conn, uint32_t lang, cn_result *out, cn_error *err)
{
    struct base_error error;
    base_error_set(&error, CN_OK, 0, nullptr);
    if (out != nullptr) out->v = 0;
    if (out == nullptr || lang < CN_LANG_OPENCYPHER || lang > CN_LANG_GRAPHQL ||
        lang_frontend_find((cn_lang)lang) == nullptr) {
        base_error_set(&error, CN_ERR_ARGUMENT, 0, "out is null, or lang is not a CN_LANG_* value");
        return api_error_out(err, &error);
    }
    char text[96];
    const int len = snprintf(text, sizeof text, "CALL db.grammar(%u) YIELD kind, name, text RETURN kind, name, text", lang);
    cn_stmt stmt = {0};
    cn_status status = cn_prepare(conn, CN_LANG_OPENCYPHER, text, (uint64_t)len, 0, &stmt, err);
    if (status != CN_OK) return status;
    status = cn_execute(stmt, out, err);
    (void)cn_stmt_close(stmt);
    return status;
}
