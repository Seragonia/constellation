/* The openCypher front-end entry: language flags, tables and the compile step. */
#include "cy_bind.h"

#include <stdio.h>

/* A character the scanner refused: outside ASCII, the TCK calls it an invalid Unicode character. */
static void unicode_code(struct lang_compile *compile, struct base_error *err)
{
    uint8_t byte = 0;
    uint32_t n = 0;
    if (err == nullptr || err->detail != LANG_DETAIL_UNEXPECTED_SYNTAX || err->language_code[0] != 0) return;
    if (lang_scan_read(lang_compile_parser(compile)->scanner, err->position, &byte, 1, &n) != CN_OK || n != 1) return;
    if (byte >= 0x80)
        (void)snprintf(err->language_code, sizeof err->language_code, "SyntaxError.InvalidUnicodeCharacter");
}

/* The compile's state: the parse, then the bind; parse comes first, where the parser takes its state. */
struct cy_compile {
    struct cy_state parse;
    struct cy_bind bind;
    bool binding;
};
static_assert(sizeof(struct cy_compile) <= LANG_FRONTEND_STATE_MAX);

cn_status cy_step(struct lang_compile *compile, bool *done)
{
    struct cy_compile *state = lang_compile_state(compile);
    struct base_error *err = compile->ctx->run.error;
    plan_ref plan = 0;
    if (!state->binding) {
        cn_status parsed = cy_parse_step(lang_compile_parser(compile), &state->parse, &state->parse.result, done);
        if (parsed == CN_ERR_SYNTAX) unicode_code(compile, err);
        CN_TRY(cy_error_code(err, parsed));
        if (!*done) return CN_OK;
        *done = false;
        state->binding = true;
        CN_TRY(cy_error_code(err, cy_bind_open(compile, &state->bind, state->parse.result)));
    }
    cn_status status = cy_bind_run(compile, &state->bind, &plan);
    if (status != CN_OK) return cy_error_code(err, status);
    *done = true;
    lang_compile_set_params(compile, state->bind.params);
    return lang_compile_set_result(compile, plan, nullptr);
}

static void cy_close(struct lang_compile *compile)
{
    struct cy_compile *state = lang_compile_state(compile);
    cy_bind_close(&state->bind);
}

const struct lang_frontend lang_opencypher_frontend = {
    .lang = CN_LANG_OPENCYPHER,
    .state_bytes = LANG_FRONTEND_STATE_MAX,
    .name = "opencypher",
    .scan = CY_SCAN_TABLE,
    .ops = CY_OPTABLE,
    .sem = {.cmp_mode = VAL_CMP_CYPHER,
            .result_kind = PLAN_RESULT_BAG,
            .path_mode = PLAN_PATH_TRAIL,
            .missing = PLAN_MISSING_NULL,
            .bad_type_rule = PLAN_BAD_TYPE_RUNTIME,
            .null_order = PLAN_NULLS_LARGEST,
            .int_overflow = PLAN_OVERFLOW_ERROR,
            .div_zero = PLAN_DIV_ERROR_IEEE,
            .clock = PLAN_CLOCK_STATEMENT,
            .write_visibility = PLAN_VIS_CLAUSE,
            .error_scope = PLAN_ERRORS_STATEMENT,
            .union_columns = PLAN_UNION_BY_NAME,
            .merge_rule = 1,
            .empty_agg = CN_LANG_OPENCYPHER,
            .path_selector = PLAN_SELECT_ALL},
    .step = cy_step,
    .close = cy_close,
    .quote_name = cy_quote_name,
    .errors = cy_errors,
    .error_count = CY_ERROR_COUNT,
};
