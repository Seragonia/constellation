/* GQL tables: punctuation, the runtime error table and GQLSTATUS. Keywords and operators are openCypher's; GQL's own
 * words are names that the parser recognizes in place. */
#include "gq_internal.h"

#include "exec.h"

/* || is concatenation, which the + of strings and lists already is. */
const struct lang_punct gq_puncts[] = {
    {"..", CY_P_RANGE},   {"<>", CY_P_NE},       {"<=", CY_P_LE},    {">=", CY_P_GE},    {"=~", CY_P_REGEX},
    {"+=", CY_P_PLUS_EQ}, {"||", CY_P_PLUS},     {"(", CY_P_LPAREN}, {")", CY_P_RPAREN}, {"[", CY_P_LBRACKET},
    {"]", CY_P_RBRACKET}, {"{", CY_P_LBRACE},    {"}", CY_P_RBRACE}, {",", CY_P_COMMA},  {".", CY_P_DOT},
    {":", CY_P_COLON},    {";", CY_P_SEMICOLON}, {"|", CY_P_BAR},    {"=", CY_P_EQ},     {"<", CY_P_LT},
    {">", CY_P_GT},       {"+", CY_P_PLUS},      {"-", CY_P_MINUS},  {"*", CY_P_STAR},   {"/", CY_P_SLASH},
    {"%", CY_P_PERCENT},  {"^", CY_P_CARET},     {"&", CY_P_AMP},    {"!", CY_P_BANG},   {"~", CY_P_TILDE},
    {"?", CY_P_QUESTION},
};
static_assert(sizeof gq_puncts / sizeof gq_puncts[0] == GQ_PUNCT_COUNT);

/* Runtime details as GQLSTATUS, sorted by detail: 22 is a data exception, G1 a dependent object, and G2 a graph type
 * violation. */
const struct lang_error_map gq_errors[] = {
    {EXEC_DETAIL_INT_OVERFLOW, CN_ERR_ARGUMENT, "", "22003", nullptr},
    {EXEC_DETAIL_DIV_ZERO, CN_ERR_ARGUMENT, "", "22012", nullptr},
    {EXEC_DETAIL_ROW_COUNT_NEGATIVE, CN_ERR_ARGUMENT, "", "22G02", nullptr},
    {EXEC_DETAIL_ROW_COUNT_NOT_INTEGER, CN_ERR_TYPE, "", "22G03", nullptr},
    {EXEC_DETAIL_ARG_TYPE, CN_ERR_TYPE, "", "22G03", nullptr},
    {EXEC_DETAIL_ARG_VALUE, CN_ERR_ARGUMENT, "", "22000", nullptr},
    {EXEC_DETAIL_NUMBER_OUT_OF_RANGE, CN_ERR_ARGUMENT, "", "22003", nullptr},
    {EXEC_DETAIL_MAP_KEY_NOT_STRING, CN_ERR_TYPE, "", "22G03", nullptr},
    {EXEC_DETAIL_INDEX_NOT_INTEGER, CN_ERR_TYPE, "", "22G03", nullptr},
    {EXEC_DETAIL_OPERAND_TYPE, CN_ERR_TYPE, "", "22G03", nullptr},
    {EXEC_DETAIL_PROPERTY_TYPE, CN_ERR_TYPE, "", "22G03", nullptr},
    {EXEC_DETAIL_DELETED_ENTITY, CN_ERR_ENTITY_NOT_FOUND, "", "22000", nullptr},
    {EXEC_DETAIL_DELETE_CONNECTED, CN_ERR_CONSTRAINT, "", "G1001", nullptr},
    {EXEC_DETAIL_UNIQUE, CN_ERR_CONSTRAINT, "", "G2000", nullptr},
    {EXEC_DETAIL_NOT_NULL, CN_ERR_CONSTRAINT, "", "G2000", nullptr},
    {EXEC_DETAIL_FOREIGN_KEY, CN_ERR_CONSTRAINT, "", "G2000", nullptr},
    {EXEC_DETAIL_ENDPOINT_LABEL, CN_ERR_CONSTRAINT, "", "G2000", nullptr},
    {EXEC_DETAIL_REGEX_SYNTAX, CN_ERR_ARGUMENT, "", "22000", "invalid regular expression: %1"},
    {EXEC_DETAIL_FLOAT_OVERFLOW, CN_ERR_ARGUMENT, "", "22003", nullptr},
    {EXEC_DETAIL_TEMPORAL_RANGE, CN_ERR_ARGUMENT, "", "22008", nullptr},
    {EXEC_DETAIL_PARAMETER_MISSING, CN_ERR_SEMANTIC, "", "42000", nullptr},
};
static_assert(sizeof gq_errors / sizeof gq_errors[0] == GQ_ERROR_COUNT);

const char *gq_status_code(cn_status code)
{
    switch (code) {
    case CN_OK: return "00000";
    case CN_ERR_SYNTAX:
    case CN_ERR_SEMANTIC:
    case CN_ERR_ENTITY_NOT_FOUND: return "42000";
    case CN_ERR_UNSUPPORTED: return "0A000";
    case CN_ERR_TYPE: return "22G03";
    case CN_ERR_ARGUMENT:
    case CN_ERR_UNKNOWN_ZONE: return "22000";
    case CN_ERR_CONSTRAINT: return "G2000";
    case CN_COMMIT_UNKNOWN: return "40003";
    default: return code >= CN_ERR_CONFLICT && code <= CN_ERR_FOREIGN_TOKEN ? "40000" : "XX000";
    }
}
