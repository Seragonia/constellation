/* The parts of the Gremlin front end object that need no compile: punctuation, the runtime error table with TinkerPop's
 * texts, name quoting, compile errors and the phases of one turn. */
#include "gremlin_internal.h"

#include <stdio.h>
#include <string.h>

const struct lang_punct gremlin_puncts[GREMLIN_PUNCT_COUNT] = {
    {"..", GREMLIN_TOK_RANGE}, {"(", GREMLIN_TOK_LPAREN}, {")", GREMLIN_TOK_RPAREN}, {"{", GREMLIN_TOK_LBRACE},
    {"}", GREMLIN_TOK_RBRACE}, {"[", GREMLIN_TOK_LBRACK}, {"]", GREMLIN_TOK_RBRACK}, {";", GREMLIN_TOK_SEMI},
    {",", GREMLIN_TOK_COMMA},  {".", GREMLIN_TOK_DOT},    {":", GREMLIN_TOK_COLON},  {"-", GREMLIN_TOK_MINUS},
    {"+", GREMLIN_TOK_PLUS},
};

/* Runtime messages as the 3.8.3 feature files check them. A func of "step:variant" names one of a step's checks: the
 * argument, the traversal argument, or a local form. */
#define COLLECTION_ROWS(step)                                                                                          \
    {EXEC_DETAIL_ARG_TYPE, CN_ERR_TYPE, step, "",                                                                      \
     step " step can only take an array or an Iterable type for incoming traversers, encountered %1"},                 \
        {EXEC_DETAIL_ARG_TYPE, CN_ERR_TYPE, step ":argument", "",                                                      \
         step " step can only take an array or an Iterable as an argument, encountered %1"},                           \
        {EXEC_DETAIL_ARG_TYPE, CN_ERR_TYPE, step ":traversal", "",                                                     \
         "traversal argument for " step " step must yield an iterable type, encountered %1"}
#define COLLECTION_NULL_ROWS(step)                                                                                     \
    {EXEC_DETAIL_ARG_VALUE, CN_ERR_ARGUMENT, step, "", "Incoming traverser for " step " step can't be null"},          \
        {EXEC_DETAIL_ARG_VALUE, CN_ERR_ARGUMENT, step ":argument", "",                                                 \
         "Argument provided for " step " step can't be null"},                                                         \
        {EXEC_DETAIL_ARG_VALUE, CN_ERR_ARGUMENT, step ":traversal", "",                                                \
         "traversal argument for " step " step must yield an iterable type, not null"}
#define STRING_ROW(step)                                                                                               \
    {EXEC_DETAIL_ARG_TYPE, CN_ERR_TYPE, step, "", "The " step "() step can only take string as argument"}
#define STRING_LOCAL_ROW(step)                                                                                         \
    {EXEC_DETAIL_ARG_TYPE, CN_ERR_TYPE, step ":local", "",                                                             \
     "The " step "(local) step can only take string or list of strings"}

/* Sorted by (detail, func); u_lang_error_maps checks it. */
const struct lang_error_map gremlin_errors[] = {
    {EXEC_DETAIL_ARG_TYPE, CN_ERR_TYPE, "asNumber", "", "Can't parse type %1 as number."},
    COLLECTION_ROWS("combine"),
    {EXEC_DETAIL_ARG_TYPE, CN_ERR_TYPE, "concat", "", "String concat() can only take string as argument"},
    {EXEC_DETAIL_ARG_TYPE, CN_ERR_TYPE, "conjoin", "",
     "conjoin step can only take an array or an Iterable type for incoming traversers, encountered %1"},
    COLLECTION_ROWS("difference"),
    COLLECTION_ROWS("disjunct"),
    COLLECTION_ROWS("intersect"),
    STRING_ROW("length"),
    {EXEC_DETAIL_ARG_TYPE, CN_ERR_TYPE, "ltrim", "", "The lTrim() step can only take string as argument"},
    {EXEC_DETAIL_ARG_TYPE, CN_ERR_TYPE, "ltrim:local", "",
     "The lTrim(local) step can only take string or list of strings"},
    {EXEC_DETAIL_ARG_TYPE, CN_ERR_TYPE, "merge", "",
     "merge step can only take an array or an Iterable type for incoming traversers, encountered %1"},
    {EXEC_DETAIL_ARG_TYPE, CN_ERR_TYPE, "merge:argument", "",
     "merge step can only take an array or an Iterable as an argument, encountered %1"},
    {EXEC_DETAIL_ARG_TYPE, CN_ERR_TYPE, "merge:map", "",
     "merge step expected provided argument to evaluate to a Map, encountered %1"},
    {EXEC_DETAIL_ARG_TYPE, CN_ERR_TYPE, "merge:mismatch", "",
     "step type mismatch: expected argument to be Iterable but got Map"},
    {EXEC_DETAIL_ARG_TYPE, CN_ERR_TYPE, "merge:traversal", "",
     "traversal argument for merge step must yield an iterable type, encountered %1"},
    COLLECTION_ROWS("product"),
    STRING_ROW("replace"),
    {EXEC_DETAIL_ARG_TYPE, CN_ERR_TYPE, "rtrim", "", "The rTrim() step can only take string as argument"},
    {EXEC_DETAIL_ARG_TYPE, CN_ERR_TYPE, "rtrim:local", "",
     "The rTrim(local) step can only take string or list of strings"},
    STRING_ROW("split"),
    STRING_ROW("substring"),
    STRING_ROW("toLower"),
    STRING_ROW("toUpper"),
    STRING_ROW("trim"),
    STRING_LOCAL_ROW("trim"),
    {EXEC_DETAIL_ARG_VALUE, CN_ERR_ARGUMENT, "addE:outV", "", "Out Vertex not specified"},
    {EXEC_DETAIL_ARG_VALUE, CN_ERR_ARGUMENT, "asBool", "", "Can't parse %1 as Boolean."},
    {EXEC_DETAIL_ARG_VALUE, CN_ERR_ARGUMENT, "asDate", "", "Can't parse %1 as Date."},
    {EXEC_DETAIL_ARG_VALUE, CN_ERR_ARGUMENT, "asNumber", "", "Can't parse string '%1' as number."},
    {EXEC_DETAIL_ARG_VALUE, CN_ERR_ARGUMENT, "asString", "", "Can't parse %1 as String."},
    {EXEC_DETAIL_ARG_VALUE, CN_ERR_ARGUMENT, "asString:local", "", "Can't parse %1 as String."},
    COLLECTION_NULL_ROWS("combine"),
    {EXEC_DETAIL_ARG_VALUE, CN_ERR_ARGUMENT, "conjoin", "", "Incoming traverser for conjoin step can't be null"},
    COLLECTION_NULL_ROWS("difference"),
    COLLECTION_NULL_ROWS("disjunct"),
    {EXEC_DETAIL_ARG_VALUE, CN_ERR_ARGUMENT, "fail", "", "%1"},
    COLLECTION_NULL_ROWS("intersect"),
    COLLECTION_NULL_ROWS("merge"),
    {EXEC_DETAIL_ARG_VALUE, CN_ERR_ARGUMENT, "mergeE:id", "", "Vertex id could not be resolved from mergeE: %1"},
    {EXEC_DETAIL_ARG_VALUE, CN_ERR_ARGUMENT, "mergeE:inV", "", "In Vertex not specified"},
    {EXEC_DETAIL_ARG_VALUE, CN_ERR_ARGUMENT, "mergeE:outV", "", "Out Vertex not specified"},
    {EXEC_DETAIL_ARG_VALUE, CN_ERR_ARGUMENT, "mergeE:vertex", "",
     "%1 must resolve to a Vertex or the ID of a Vertex present in the graph"},
    {EXEC_DETAIL_ARG_VALUE, CN_ERR_ARGUMENT, "option:onCreate", "",
     "option(onCreate) cannot override values from merge() argument"},
    COLLECTION_NULL_ROWS("product"),
    {EXEC_DETAIL_ARG_VALUE, CN_ERR_ARGUMENT, "property:hidden", "", "Property key can not be a hidden key: %1"},
    {EXEC_DETAIL_ARG_VALUE, CN_ERR_ARGUMENT, "property:label", "", "Label can not be a hidden key: %1"},
    {EXEC_DETAIL_ARG_VALUE, CN_ERR_ARGUMENT, "property:reserved", "",
     "%1 is setting a property key to a reserved word: %2"},
    {EXEC_DETAIL_ARG_VALUE, CN_ERR_ARGUMENT, "range", "", "Not a legal range: [%1, %2]"},
    {EXEC_DETAIL_NUMBER_OUT_OF_RANGE, CN_ERR_ARGUMENT, "asNumber", "",
     "Can't convert number of type %1 to %2 due to overflow."},
};
/* The array is unsized above, so that a missing row fails here instead of leaving a zero row with a null func. */
static_assert(sizeof gremlin_errors / sizeof gremlin_errors[0] == GREMLIN_ERROR_COUNT);

static const char hex_digits[] = "0123456789abcdef";

/* A name as a Gremlin string literal: in single quotes, with quote, backslash and control characters escaped. */
cn_status gremlin_quote_name(const struct base_src *name, struct val_sink *out)
{
    uint8_t piece[256];
    uint8_t quoted[sizeof piece * 6];
    CN_TRY(out->write(out, (const uint8_t *)"'", 1));
    for (uint64_t off = 0; off < name->len;) {
        uint32_t n = 0, len = 0;
        CN_TRY(name->read_at(name, off, piece, sizeof piece, &n));
        if (n == 0) return CN_ERR_IO;
        for (uint32_t i = 0; i < n; i++) {
            uint8_t byte = piece[i];
            if (byte == '\'' || byte == '\\') {
                quoted[len++] = '\\';
                quoted[len++] = byte;
            } else if (byte < 0x20) {
                for (const char *escape = "\\u00"; *escape != '\0'; escape++) quoted[len++] = (uint8_t)*escape;
                quoted[len++] = (uint8_t)hex_digits[byte >> 4];
                quoted[len++] = (uint8_t)hex_digits[byte & 15];
            } else {
                quoted[len++] = byte;
            }
        }
        CN_TRY(out->write(out, quoted, len));
        off += n;
    }
    return out->write(out, (const uint8_t *)"'", 1);
}

cn_status gremlin_error(struct lang_parser *parser, cn_status code, uint32_t detail, uint8_t diag, uint64_t pos,
                        const char *message)
{
    struct run_ctx *ctx = parser->scanner->ctx;
    (void)base_error_set(ctx->error, code, detail, message);
    if (ctx->error != nullptr) {
        ctx->error->position = pos;
        ctx->error->phase = CN_PHASE_COMPILE;
        base_error_set_diag(ctx->error, diag, (cn_slice){nullptr, 0});
    }
    return code;
}

cn_status gremlin_step_phases(struct lang_parser *parser, struct binder *binder, struct plan_arena *arena,
                              struct gremlin_state *state)
{
    state->budget = parser->budget != 0 ? parser->budget : UINT64_MAX;
    if (state->phase == GREMLIN_PHASE_PARSE) {
        CN_TRY(gremlin_parse(parser, state));
        CN_TRY(gremlin_check_start(parser, state));
        state->phase = GREMLIN_PHASE_CHECK;
    }
    if (state->phase == GREMLIN_PHASE_CHECK) {
        CN_TRY(gremlin_check(parser, state));
        state->phase = GREMLIN_PHASE_LOWER;
    }
    if (state->phase == GREMLIN_PHASE_LOWER) {
        CN_TRY(gremlin_lower(parser, binder, arena, state));
        state->phase = GREMLIN_PHASE_DONE;
    }
    return CN_OK;
}
