/* The compile driver: opens the scanner, parser and binder for the statement's front end and runs its steps. */
#include "exec.h"
#include "lang.h"

cn_status lang_compile_open(struct lang_compile *comp, struct exec_ctx *ctx, cn_lang lang, const struct base_src *text,
                            const struct lang_param_types *params, uint32_t flags)
{
    memset(comp, 0, sizeof *comp);
    const struct lang_frontend *frontend = lang_frontend_find(lang);
    if (frontend == nullptr)
        return base_error_set(ctx->run.error, CN_ERR_UNSUPPORTED, 0,
                              lang == CN_LANG_GQL      ? "GQL is not built"
                              : lang == CN_LANG_SQLPGQ ? "SQL/PGQ is not built"
                                                       : "this query language is not built");
    CN_ASSERT(frontend->state_bytes <= LANG_FRONTEND_STATE_MAX);
    comp->frontend = frontend;
    comp->ctx = ctx;
    comp->params = params;
    comp->text = *text;
    comp->flags = flags;
    // The seed is per statement, so the binder's hash order cannot be chosen by the query text.
    uint8_t key[16];
    memcpy(key, &ctx->seed, sizeof ctx->seed);
    for (uint32_t i = 0; i < 8; i++) key[8 + i] = (uint8_t)(key[i] ^ 0x5c);
    cn_status status = bind_open(&comp->binder, ctx->arena, &ctx->run, key);
    if (status != CN_OK) {
        comp->frontend = nullptr;
        return status;
    }
    comp->binder.funcs = ctx->funcs;
    comp->binder.lobs = ctx->lobs;
    lang_scan_open(&comp->scanner, &ctx->run, ctx->arena, &comp->text, &frontend->scan);
    lang_parser_open(&comp->parser, &comp->scanner, ctx->arena);
    status = plan_sem_set(ctx->arena, &frontend->sem);
    if (status != CN_OK) lang_compile_close(comp);
    return status;
}

cn_status lang_compile_step(struct lang_compile *comp, bool *done)
{
    *done = comp->done != 0;
    if (*done) return CN_OK;
    comp->parser.budget = LANG_TURN_STEPS;
    bool finished = false;
    cn_status status = comp->frontend->step(comp, &finished);
    plan_arena_unpin_all(comp->ctx->arena);
    if (status == LANG_YIELD) return CN_OK;
    CN_TRY(status);
    if (!finished) return CN_OK;
    if (comp->deferred) {
        comp->done = 1;
        *done = true;
        return CN_OK;
    }
    if (comp->result == 0) return base_error_set(comp->ctx->run.error, CN_ERR_INTERNAL, 0, "the front end set no plan");
    CN_TRY(lang_distinct_unions(comp->ctx->arena, &comp->ctx->run, comp->result));
    CN_TRY(plan_place_eager(comp->ctx->arena, comp->result));
    CN_TRY(lang_columns(comp->ctx->arena, &comp->ctx->run, comp->result));
    CN_TRY(plan_validate(comp->ctx->arena, comp->result, comp->ctx->run.error));
    comp->done = 1;
    *done = true;
    return CN_OK;
}

// cppcheck-suppress constParameterPointer ; lang.h fixes the signature
plan_ref lang_compile_result(struct lang_compile *comp)
{
    return comp->done ? comp->result : 0;
}

void lang_compile_close(struct lang_compile *comp)
{
    if (comp->frontend == nullptr) return;
    if (comp->frontend->close != nullptr) comp->frontend->close(comp);
    lang_parser_close(&comp->parser);
    lang_scan_close(&comp->scanner);
    bind_close(&comp->binder);
    comp->frontend = nullptr;
}

struct lang_scanner *lang_compile_scanner(struct lang_compile *comp)
{
    return &comp->scanner;
}

struct lang_parser *lang_compile_parser(struct lang_compile *comp)
{
    return &comp->parser;
}

struct binder *lang_compile_binder(struct lang_compile *comp)
{
    return &comp->binder;
}

struct plan_arena *lang_compile_arena(struct lang_compile *comp)
{
    return comp->ctx->arena;
}

// cppcheck-suppress constParameterPointer ; the front end writes its state through the result
void *lang_compile_state(struct lang_compile *comp)
{
    return comp->state;
}

void lang_compile_set_params(struct lang_compile *comp, plan_ref names)
{
    comp->param_names = names;
}

plan_ref lang_compile_params(const struct lang_compile *comp)
{
    return comp->done ? comp->param_names : 0;
}

void lang_compile_defer(struct lang_compile *comp)
{
    comp->deferred = 1;
}

bool lang_compile_deferred(const struct lang_compile *comp)
{
    return comp->deferred != 0;
}

cn_status lang_compile_set_result(struct lang_compile *comp, plan_ref root, const struct plan_sem *sem)
{
    comp->result = root;
    return sem == nullptr ? CN_OK : plan_sem_set(comp->ctx->arena, sem);
}
