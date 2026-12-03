/* The Gremlin front end object and its compile step. */
#include "gremlin_internal.h"

static cn_status gremlin_step(struct lang_compile *compile, bool *done)
{
    struct gremlin_state *state = lang_compile_state(compile);
    *done = false;
    CN_TRY(lang_bound_graph(compile, &state->graph));
    CN_TRY(gremlin_step_phases(lang_compile_parser(compile), lang_compile_binder(compile), lang_compile_arena(compile),
                               state));
    CN_TRY(lang_compile_set_result(compile, state->plan, &lang_gremlin_frontend.sem));
    lang_compile_set_params(compile, state->params);
    *done = true;
    return CN_OK;
}

const struct lang_frontend lang_gremlin_frontend = {
    .lang = CN_LANG_GREMLIN,
    .state_bytes = sizeof(struct gremlin_state),
    .name = "gremlin",
    .scan = GREMLIN_SCAN_TABLE,
    .sem =
        {
            .cmp_mode = VAL_CMP_GREMLIN,
            .result_kind = PLAN_RESULT_BAG_BULK,
            .path_mode = PLAN_PATH_WALK,
            .missing = PLAN_MISSING_NO_ROW,
            .bad_type_rule = PLAN_BAD_TYPE_FALSE,
            .null_order = PLAN_NULLS_BY_MODE,
            .int_overflow = PLAN_OVERFLOW_PROMOTE,
            .div_zero = PLAN_DIV_ERROR,
            .clock = PLAN_CLOCK_REALTIME,
            .write_visibility = PLAN_VIS_STEP,
            .error_scope = PLAN_ERRORS_STATEMENT,
            .union_columns = PLAN_UNION_BY_POSITION,
            .merge_rule = 1,
            .empty_agg = CN_LANG_GREMLIN,
        },
    .step = gremlin_step,
    .quote_name = gremlin_quote_name,
    .errors = gremlin_errors,
    .error_count = GREMLIN_ERROR_COUNT,
    .production_count = GREMLIN_PRODUCTION_COUNT,
    .grammar = gremlin_grammar,
};
