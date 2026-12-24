/* The GQL front-end entry: the program's prologue, the query in the openCypher parser's GQL mode, the epilogue, then
 * the bind on the graph that the program uses. */
#include "gq_internal.h"

#include <stdio.h>
#include <string.h>

struct gq_compile {
    struct cy_state parse;
    struct cy_bind bind;
    struct gq_program program;
};
static_assert(sizeof(struct gq_compile) <= LANG_FRONTEND_STATE_MAX);

/* A statement that does not compile is 42000, and a refused feature is 0A000; other failures keep their class. */
static cn_status compile_code(struct base_error *err, cn_status status)
{
    if (status == CN_OK || status == LANG_YIELD || err == nullptr) return status;
    const cn_status code = err->code != CN_OK ? err->code : status;
    const bool statement = code >= CN_ERR_SYNTAX && code <= CN_ERR_ENTITY_NOT_FOUND;
    (void)snprintf(err->language_code, sizeof err->language_code, "%s", statement ? "42000" : gq_status_code(code));
    return status;
}

static cn_status graph_token(struct lang_compile *compile, plan_ref leaf, struct lang_token *tok)
{
    struct lang_ast *node;
    CN_TRY(plan_arena_pin(lang_compile_arena(compile), leaf, (void **)&node));
    *tok = (struct lang_token){.kind = (uint16_t)(node->token >> 16),
                               .flags = (uint16_t)node->token,
                               .offset = node->offset,
                               .len = node->len};
    plan_arena_unpin(lang_compile_arena(compile), leaf);
    return CN_OK;
}

static cn_status resolve(struct lang_compile *compile, plan_ref leaf, uint64_t *graph)
{
    if (compile->ctx->txn == nullptr) return lang_bound_graph(compile, graph);
    struct lang_token_source name = {.scanner = lang_compile_scanner(compile)};
    struct base_src src = compile->gql_graph;
    if (leaf != 0) {
        CN_TRY(graph_token(compile, leaf, &name.token));
        CN_TRY(lang_token_src(&name, &src));
    }
    const cn_status status = store_graph_resolve(compile->ctx->txn, &src, graph);
    if (status == CN_ERR_ENTITY_NOT_FOUND)
        return base_error_set(compile->ctx->run.error, CN_ERR_ENTITY_NOT_FOUND, 0,
                              leaf != 0 ? "no graph has this name" : "the session graph no longer exists");
    return status;
}

static cn_status bound_graph(struct lang_compile *compile, const struct gq_program *program, uint64_t *graph)
{
    if (program->actions.session == LANG_SESSION_SET_GRAPH)
        CN_TRY(graph_token(compile, program->session_leaf, &compile->gql_set));
    if (program->use == GQ_GRAPH_NAMED) return resolve(compile, program->root, graph);
    if (program->use == GQ_GRAPH_SESSION && compile->gql_graph.len != 0) return resolve(compile, 0, graph);
    return lang_bound_graph(compile, graph);
}

/* For session and transaction commands alone: a plan with no rows. */
static cn_status empty_plan(struct lang_compile *compile, plan_ref *plan)
{
    struct plan_arena *arena = lang_compile_arena(compile);
    const struct plan_values values = {0};
    plan_ref params = 0;
    struct plan_node *node = nullptr;
    CN_TRY(plan_node_new(arena, PLAN_OP_VALUES, plan));
    CN_TRY(plan_arena_alloc(arena, sizeof values, &params));
    void *bytes = nullptr;
    CN_TRY(plan_arena_pin(arena, params, &bytes));
    memcpy(bytes, &values, sizeof values);
    plan_arena_unpin(arena, params);
    CN_TRY(plan_node_pin(arena, *plan, &node));
    node->params = params;
    plan_node_unpin(arena, *plan);
    return CN_OK;
}

static cn_status finish(struct lang_compile *compile, struct gq_compile *state, plan_ref plan)
{
    struct plan_sem sem = compile->frontend->sem;
    memcpy(sem.pad, &state->program.actions, sizeof sem.pad);
    lang_compile_set_params(compile, state->bind.params);
    return lang_compile_set_result(compile, plan, &sem);
}

static cn_status gq_bind_open(struct lang_compile *compile, struct gq_compile *state, bool *done)
{
    struct gq_program *program = &state->program;
    uint64_t graph = 0;
    CN_TRY(bound_graph(compile, program, &graph));
    program->actions.graph = graph;
    if (program->body == GQ_BODY_NONE) {
        plan_ref plan = 0;
        CN_TRY(empty_plan(compile, &plan));
        *done = true;
        return finish(compile, state, plan);
    }
    const plan_ref root = program->body == GQ_BODY_CATALOG ? program->root : state->parse.result;
    return cy_bind_open_on(compile, &state->bind, root, graph);
}

static cn_status gq_step_inner(struct lang_compile *compile, struct gq_compile *state, bool *done)
{
    struct lang_parser *parser = lang_compile_parser(compile);
    struct gq_program *program = &state->program;
    if (program->phase == GQ_PROLOGUE) {
        CN_TRY(gq_prologue(parser, program));
        state->parse.gql = true;
        program->phase = program->body == GQ_BODY_QUERY ? GQ_QUERY : GQ_EPILOGUE;
    }
    if (program->phase == GQ_QUERY) {
        bool parsed = false;
        CN_TRY(cy_parse_step(parser, &state->parse, &state->parse.result, &parsed));
        if (!parsed) return CN_OK;
        program->phase = GQ_EPILOGUE;
    }
    if (program->phase == GQ_EPILOGUE) {
        CN_TRY(gq_epilogue(parser, program));
        program->phase = GQ_BIND;
        CN_TRY(gq_bind_open(compile, state, done));
        if (*done) return CN_OK;
    }
    plan_ref plan = 0;
    CN_TRY(cy_bind_run(compile, &state->bind, &plan));
    *done = true;
    return finish(compile, state, plan);
}

static cn_status gq_step(struct lang_compile *compile, bool *done)
{
    struct gq_compile *state = lang_compile_state(compile);
    *done = false;
    return compile_code(compile->ctx->run.error, gq_step_inner(compile, state, done));
}

static void gq_close(struct lang_compile *compile)
{
    struct gq_compile *state = lang_compile_state(compile);
    cy_bind_close(&state->bind);
}

const struct lang_frontend lang_gql_frontend = {
    .lang = CN_LANG_GQL,
    .state_bytes = LANG_FRONTEND_STATE_MAX,
    .name = "gql",
    .scan = GQ_SCAN_TABLE,
    .ops = CY_OPTABLE,
    .sem = {.cmp_mode = VAL_CMP_CYPHER,
            .result_kind = PLAN_RESULT_BAG,
            .missing = PLAN_MISSING_NULL,
            .int_overflow = PLAN_OVERFLOW_ERROR,
            .div_zero = PLAN_DIV_ERROR_IEEE},
    .step = gq_step,
    .close = gq_close,
    .quote_name = cy_quote_name,
    .errors = gq_errors,
    .error_count = GQ_ERROR_COUNT,
    .production_count = GQ_PRODUCTION_COUNT,
    .grammar = gq_grammar,
    .status_code = gq_status_code,
};
