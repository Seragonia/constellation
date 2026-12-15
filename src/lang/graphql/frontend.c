/* The GraphQL front end object: plan flags, error table and the compile step. */
#include "gql_internal.h"

#include "exec.h"
#include "fmt.h"
#include "store.h"
#include "txn.h"

#include <string.h>

/* Runtime situations that are GraphQL field errors; the response keeps the other fields. */
static const struct lang_error_map gql_errors[] = {
    {EXEC_DETAIL_NON_NULL_FIELD, CN_ERR_TYPE, "", "", "Cannot return null for non-nullable field"},
    {EXEC_DETAIL_FIELD_INT_RANGE, CN_ERR_TYPE, "", "", "Int cannot represent a non 32-bit signed integer value"},
    {EXEC_DETAIL_FIELD_CARDINALITY, CN_ERR_TYPE, "", "", "Expected a single value but found a list"},
};

enum gql_stage : uint8_t { GQL_STAGE_OPEN, GQL_STAGE_PARSE, GQL_STAGE_CLASSIFY, GQL_STAGE_SCHEMA, GQL_STAGE_LOWER };

/* The stored schema is the default LPG graph's, whose catalog id is 0. */

/* The query's tree stays in the arena while the scanner reads the stored SDL, then the scanner returns to the query. */
struct gql_state {
    uint8_t stage;
    uint8_t pad[7];
    struct gql_parser parser, schema;
    struct gql_lower lower;
    plan_ref operation;
    uint64_t graph; /* the instance of the default graph, which holds the data */
    struct gql_lob_src lob;
    struct base_src sdl_src;
    uint8_t encoded[FMT_INLINE_VALUE_MAX + 16];
};
static_assert(sizeof(struct gql_state) <= LANG_FRONTEND_STATE_MAX);

static uint32_t turn_budget(struct lang_compile *compile)
{
    uint32_t budget = lang_compile_parser(compile)->budget;
    return budget != 0 ? budget : UINT32_MAX;
}

static void scan_text(struct lang_compile *compile, const struct base_src *text)
{
    struct lang_scanner *scanner = lang_compile_scanner(compile);
    struct lang_parser *syntax = lang_compile_parser(compile);
    struct run_ctx *run = scanner->ctx;
    uint32_t budget = syntax->budget;
    lang_parser_close(syntax);
    lang_scan_close(scanner);
    lang_scan_open(scanner, run, lang_compile_arena(compile), text, &lang_graphql_frontend.scan);
    lang_parser_open(syntax, scanner, lang_compile_arena(compile));
    syntax->budget = budget;
}

/* Reads the stored schema's SDL into the state and points the scanner at it. */
static struct gql_names names_of(struct lang_compile *compile)
{
    return (struct gql_names){
        .arena = lang_compile_arena(compile), .run = lang_compile_scanner(compile)->ctx, .lobs = compile->ctx->lobs};
}

/* The operation's variables are the statement's parameters, in definition order, so a host binds them by name. */
static cn_status variable_names(struct lang_compile *compile, struct gql_state *state)
{
    struct plan_arena *arena = lang_compile_arena(compile);
    struct gql_names names = names_of(compile);
    struct gql_node op_node, def;
    plan_ref list = 0;
    CN_TRY(gql_node_get(arena, state->operation, &op_node));
    for (plan_ref ref = op_node.first; ref != 0; ref = def.next) {
        plan_ref name = 0;
        CN_TRY(gql_node_get(arena, ref, &def));
        if (def.kind != GQL_VARIABLE_DEFINITION) continue;
        CN_TRY(gql_name_span(&names, lang_compile_scanner(compile), def.name, 0, &name));
        CN_TRY(plan_list_append(arena, &list, name));
    }
    lang_compile_set_params(compile, list);
    return CN_OK;
}

static cn_status read_schema(struct lang_compile *compile, struct gql_state *state)
{
    struct run_ctx *run = lang_compile_scanner(compile)->ctx;
    uint32_t len = 0;
    uint64_t instance = 0, graph = 0;
    bool is_lob = false;
    cn_status status = compile->ctx->txn == nullptr ? CN_ERR_ENTITY_NOT_FOUND
                                                    : store_graph_default(compile->ctx->txn, &instance, &graph);
    state->graph = instance;
    if (status == CN_OK)
        status = store_catalog_read(compile->ctx->txn, CAT_GRAPHQL_SCHEMA, graph, state->encoded, sizeof state->encoded,
                                    &len, &is_lob);
    if (status == CN_ERR_ENTITY_NOT_FOUND)
        return gql_error(run, CN_ERR_SEMANTIC, CN_DIAG_OTHER, 0, "no GraphQL schema is stored: send its SDL first");
    CN_TRY(status);
    base_cursor input = {state->encoded, state->encoded + len};
    val_ref sdl;
    if (is_lob) {
        // A large schema is a large row, its value the reference: read in place from the database file.
        const struct txn_env *env = txn_env(compile->ctx->txn);
        state->lob = (struct gql_lob_src){.pool = env->pool, .map = env->sm};
        if (store_row_lob(compile->ctx->txn, (cn_slice){state->encoded, len}, &state->lob.loc) != CN_OK ||
            state->lob.loc.lob.inner_tag != FMT_TAG_BYTES || gql_lob_source(&state->lob, &state->sdl_src) != CN_OK)
            return gql_error(run, CN_ERR_SEMANTIC, CN_DIAG_OTHER, 0, "the stored GraphQL schema cannot be read");
    } else if (!lang_graphql_schema_decode(&input, &sdl) || sdl.tag != FMT_TAG_BYTES) {
        return gql_error(run, CN_ERR_SEMANTIC, CN_DIAG_OTHER, 0, "the stored GraphQL schema cannot be read");
    } else {
        state->sdl_src = base_src_slice(&sdl.u.s);
    }
    scan_text(compile, &state->sdl_src);
    return gql_parse_open(&state->schema, lang_compile_parser(compile), lang_compile_arena(compile));
}

static cn_status gql_step(struct lang_compile *compile, bool *done)
{
    struct gql_state *state = lang_compile_state(compile);
    struct plan_arena *arena = lang_compile_arena(compile);
    bool finished = false;
    *done = false;
    switch (state->stage) {
    case GQL_STAGE_OPEN:
        CN_TRY(gql_parse_open(&state->parser, lang_compile_parser(compile), arena));
        state->stage = GQL_STAGE_PARSE;
        return LANG_YIELD;
    case GQL_STAGE_PARSE:
        CN_TRY(gql_parse_turn(&state->parser, turn_budget(compile), &finished));
        state->stage = GQL_STAGE_CLASSIFY;
        return LANG_YIELD;
    case GQL_STAGE_CLASSIFY: {
        uint8_t kind = 0;
        CN_TRY(gql_doc_classify(&state->parser, &kind));
        if (kind == GQL_DOC_TYPE_SYSTEM) {
            struct gql_model model;
            plan_ref root = 0;
            struct gql_names names = names_of(compile);
            CN_TRY(gql_model_build(&names, &state->parser, &model));
            CN_TRY(gql_schema_write(arena, lang_compile_scanner(compile)->ctx, compile->ctx->lobs,
                                    &lang_compile_scanner(compile)->text, &root));
            CN_TRY(lang_compile_set_result(compile, root, &lang_graphql_frontend.sem));
            *done = true;
            return CN_OK;
        }
        cn_slice name = compile->graphql_operation;
        CN_TRY(gql_operation_select(&state->parser, name.ptr, name.len, &state->operation));
        CN_TRY(variable_names(compile, state));
        CN_TRY(read_schema(compile, state));
        state->stage = GQL_STAGE_SCHEMA;
        return LANG_YIELD;
    }
    case GQL_STAGE_SCHEMA: {
        uint8_t kind = 0;
        struct gql_model model;
        CN_TRY(gql_parse_turn(&state->schema, turn_budget(compile), &finished));
        CN_TRY(gql_doc_classify(&state->schema, &kind));
        if (kind != GQL_DOC_TYPE_SYSTEM)
            return gql_error(lang_compile_scanner(compile)->ctx, CN_ERR_SEMANTIC, CN_DIAG_OTHER, 0,
                             "the stored GraphQL schema cannot be read");
        struct gql_names names = names_of(compile);
        CN_TRY(gql_model_build(&names, &state->schema, &model));
        scan_text(compile, &compile->text);
        CN_TRY(gql_lower_open(&state->lower, &names, &state->parser, lang_compile_binder(compile), &model,
                              state->operation, state->graph));
        state->lower.param = compile->ctx->param;
        state->lower.param_ctx = compile->ctx->param_ctx;
        state->lower.params = compile->params;
        state->stage = GQL_STAGE_LOWER;
        return LANG_YIELD;
    }
    default: {
        CN_TRY(gql_lower_turn(&state->lower, turn_budget(compile), &finished));
        *done = true;
        if (state->lower.deferred) {
            lang_compile_defer(compile);
            return CN_OK;
        }
        struct plan_sem sem = lang_graphql_frontend.sem;
        sem.value_keyed = state->lower.value_keyed;
        return lang_compile_set_result(compile, state->lower.root, &sem);
    }
    }
}

static bool is_name_byte(uint8_t byte, bool first)
{
    return byte == '_' || (byte >= 'A' && byte <= 'Z') || (byte >= 'a' && byte <= 'z') ||
           (!first && byte >= '0' && byte <= '9');
}

/* GraphQL has no quoted names: a name is written as it is, and one that is not a GraphQL name cannot be. */
static cn_status gql_quote_name(const struct base_src *name, struct val_sink *out)
{
    uint8_t piece[256];
    if (name->len == 0) return CN_ERR_UNSUPPORTED;
    for (uint64_t off = 0; off < name->len;) {
        uint32_t n = 0;
        CN_TRY(name->read_at(name, off, piece, sizeof piece, &n));
        if (n == 0) return CN_ERR_IO;
        for (uint32_t i = 0; i < n; i++)
            if (!is_name_byte(piece[i], off + i == 0)) return CN_ERR_UNSUPPORTED;
        CN_TRY(out->write(out, piece, n));
        off += n;
    }
    return CN_OK;
}

const struct lang_frontend lang_graphql_frontend = {
    .lang = CN_LANG_GRAPHQL,
    .state_bytes = sizeof(struct gql_state),
    .name = "graphql",
    .scan = GQL_SCAN_TABLE,
    .sem =
        {
            .cmp_mode = VAL_CMP_CYPHER,
            .result_kind = PLAN_RESULT_TREE,
            .path_mode = PLAN_PATH_NONE,
            .missing = PLAN_MISSING_NULL,
            .bad_type_rule = PLAN_BAD_TYPE_COMPILE,
            .null_order = PLAN_NULLS_LAST,
            .int_overflow = PLAN_OVERFLOW_ERROR,
            .div_zero = PLAN_DIV_ERROR,
            .clock = PLAN_CLOCK_STATEMENT,
            .write_visibility = PLAN_VIS_FIELD_ORDER,
            .error_scope = PLAN_ERRORS_FIELD,
            .union_columns = PLAN_UNION_NONE,
            .empty_agg = CN_LANG_GRAPHQL,
        },
    .step = gql_step,
    .quote_name = gql_quote_name,
    .errors = gql_errors,
    .error_count = sizeof gql_errors / sizeof gql_errors[0],
    .production_count = GQL_GRAMMAR_COUNT,
    .grammar = gql_grammar,
};
