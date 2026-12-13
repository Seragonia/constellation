/* The SPARQL front end object and its compile step: parse, check, then lower, each in bounded turns. */
#include "exec.h"
#include "lower.h"
#include "sparql.h"

#include <string.h>

enum sparql_stage : uint8_t { STAGE_OPEN, STAGE_PARSE, STAGE_CHECK, STAGE_LOWER };

struct sparql_state {
    uint8_t stage;
    bool syms_open;
    uint8_t pad[6];
    struct sparql_parse parse;
    struct sparql_syms syms;
    union {
        struct sparql_check check;
        struct sparql_lower lower;
    } u;
};
static_assert(sizeof(struct sparql_state) <= LANG_FRONTEND_STATE_MAX);

static void state_close(struct sparql_state *state)
{
    if (state->stage == STAGE_CHECK) sparql_check_close(&state->u.check);
    if (state->stage == STAGE_LOWER) sparql_lower_close(&state->u.lower);
    if (state->syms_open) sparql_syms_close(&state->syms);
    if (state->stage != STAGE_OPEN) sparql_parse_close(&state->parse);
    state->syms_open = false;
    state->stage = STAGE_OPEN;
}

static cn_status stage_step(struct lang_compile *compile, struct sparql_state *state, bool *done)
{
    struct binder *binder = lang_compile_binder(compile);
    switch (state->stage) {
    case STAGE_OPEN:
        sparql_parse_open(&state->parse, lang_compile_scanner(compile), lang_compile_arena(compile));
        state->stage = STAGE_PARSE;
        [[fallthrough]];
    case STAGE_PARSE:
        CN_TRY(sparql_parse_step(&state->parse));
        CN_TRY(sparql_syms_open(&state->syms, lang_compile_arena(compile), binder->ctx, binder->key));
        state->syms_open = true;
        state->syms.lobs = compile->ctx->lobs;
        sparql_check_open(&state->u.check, &state->parse, &state->syms, binder);
        state->stage = STAGE_CHECK;
        return LANG_YIELD;
    case STAGE_CHECK:
        CN_TRY(sparql_check_step(&state->u.check));
        sparql_check_close(&state->u.check);
        // The lowering resolves the same names again, so it starts from fresh symbols.
        sparql_syms_close(&state->syms);
        state->syms_open = false;
        CN_TRY(sparql_syms_open(&state->syms, lang_compile_arena(compile), binder->ctx, binder->key));
        state->syms_open = true;
        state->syms.lobs = compile->ctx->lobs;
        uint64_t graph = 0;
        CN_TRY(lang_bound_graph(compile, &graph));
        sparql_lower_open(&state->u.lower, &state->parse, &state->syms, binder, compile->ctx->lobs, graph);
        state->stage = STAGE_LOWER;
        return LANG_YIELD;
    default: {
        CN_TRY(sparql_lower_step(&state->u.lower));
        struct plan_sem sem = lang_sparql_frontend.sem;
        sem.result_kind = state->u.lower.result_kind;
        CN_TRY(lang_compile_set_result(compile, state->u.lower.root, &sem));
        *done = true;
        return CN_OK;
    }
    }
}

static cn_status sparql_step(struct lang_compile *compile, bool *done)
{
    struct sparql_state *state = lang_compile_state(compile);
    *done = false;
    cn_status status = stage_step(compile, state, done);
    if (status != LANG_YIELD) state_close(state);
    return status;
}

/* A compile abandoned between turns, or failed: its state may be all zero, which closes nothing. */
static void sparql_close(struct lang_compile *compile)
{
    state_close(lang_compile_state(compile));
}

/* A name as an IRI reference; bytes an IRIREF cannot hold, escaped or not, have no SPARQL spelling. */
static cn_status sparql_quote_name(const struct base_src *name, struct val_sink *out)
{
    uint8_t piece[256];
    if (name->len == 0) return CN_ERR_UNSUPPORTED;
    CN_TRY(out->write(out, (const uint8_t *)"<", 1));
    for (uint64_t off = 0; off < name->len;) {
        uint32_t n = 0;
        CN_TRY(name->read_at(name, off, piece, sizeof piece, &n));
        if (n == 0) return CN_ERR_IO;
        for (uint32_t i = 0; i < n; i++)
            if (piece[i] <= 0x20 || strchr("<>\"{}|^`\\", piece[i]) != nullptr) return CN_ERR_UNSUPPORTED;
        CN_TRY(out->write(out, piece, n));
        off += n;
    }
    return out->write(out, (const uint8_t *)">", 1);
}

const struct lang_frontend lang_sparql_frontend = {
    .lang = CN_LANG_SPARQL,
    .state_bytes = sizeof(struct sparql_state),
    .name = "sparql",
    .scan = SPARQL_SCAN_TABLE,
    .sem =
        {
            .cmp_mode = VAL_CMP_SPARQL_VALUE,
            .result_kind = PLAN_RESULT_BAG,
            .path_mode = PLAN_PATH_WALK,
            .missing = PLAN_MISSING_UNBOUND,
            .bad_type_rule = PLAN_BAD_TYPE_ERROR_VALUE,
            .null_order = PLAN_NULLS_BY_MODE,
            .int_overflow = PLAN_OVERFLOW_PROMOTE,
            .div_zero = PLAN_DIV_ERROR_VALUE,
            .clock = PLAN_CLOCK_STATEMENT,
            .write_visibility = PLAN_VIS_REQUEST,
            .error_scope = PLAN_ERRORS_REQUEST,
            .union_columns = PLAN_UNION_PAD_UNBOUND,
            .empty_agg = CN_LANG_SPARQL,
            .path_selector = PLAN_SELECT_REACHABLE,
        },
    .step = sparql_step,
    .close = sparql_close,
    .quote_name = sparql_quote_name,
    .errors = nullptr,
    .error_count = 0,
    .production_count = SPARQL_PRODUCTION_COUNT,
    .grammar = sparql_grammar,
};
