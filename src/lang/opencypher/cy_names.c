/* openCypher tables: keywords, punctuation, operators, the runtime error table and name quoting. */
#include "exec.h"
#include "opencypher_internal.h"
#include "val.h"

const struct lang_keyword cy_keywords[] = {
#define CY_KW_ROW(name, text, reserved) {text, CY_KW_##name, reserved, 0},
    CY_KEYWORDS(CY_KW_ROW)
#undef CY_KW_ROW
};
const uint32_t cy_keyword_count = sizeof cy_keywords / sizeof cy_keywords[0];
static_assert(sizeof cy_keywords / sizeof cy_keywords[0] == CY_KEYWORD_COUNT);

const struct lang_punct cy_puncts[] = {
    {"..", CY_P_RANGE},    {"<>", CY_P_NE},    {"<=", CY_P_LE},    {">=", CY_P_GE},      {"=~", CY_P_REGEX},
    {"+=", CY_P_PLUS_EQ},  {"(", CY_P_LPAREN}, {")", CY_P_RPAREN}, {"[", CY_P_LBRACKET}, {"]", CY_P_RBRACKET},
    {"{", CY_P_LBRACE},    {"}", CY_P_RBRACE}, {",", CY_P_COMMA},  {".", CY_P_DOT},      {":", CY_P_COLON},
    {";", CY_P_SEMICOLON}, {"|", CY_P_BAR},    {"=", CY_P_EQ},     {"<", CY_P_LT},       {">", CY_P_GT},
    {"+", CY_P_PLUS},      {"-", CY_P_MINUS},  {"*", CY_P_STAR},   {"/", CY_P_SLASH},    {"%", CY_P_PERCENT},
    {"^", CY_P_CARET},     {"&", CY_P_AMP},    {"!", CY_P_BANG},
};
const uint32_t cy_punct_count = sizeof cy_puncts / sizeof cy_puncts[0];
static_assert(sizeof cy_puncts / sizeof cy_puncts[0] == CY_PUNCT_COUNT);

/* Precedence from the CIP of 2021-08-10: OR, XOR, AND, NOT, comparisons (chained), string, list and null predicates,
 * + -, * / %, ^ (left), unary + -. Implementations are resolved by name when the exec registry lands. */
enum : uint8_t {
    CY_PREC_OR = 1,
    CY_PREC_XOR,
    CY_PREC_AND,
    CY_PREC_NOT,
    CY_PREC_COMPARE,
    CY_PREC_PREDICATE,
    CY_PREC_ADD,
    CY_PREC_MUL,
    CY_PREC_POW,
    CY_PREC_UNARY
};
#define CY_OP(tok, arity, prec, chain) {tok, arity, prec, 0, chain, {0}, 0}
const struct lang_op cy_ops[] = {
    CY_OP(CY_KW_OR, 2, CY_PREC_OR, 0),
    CY_OP(CY_KW_XOR, 2, CY_PREC_XOR, 0),
    CY_OP(CY_KW_AND, 2, CY_PREC_AND, 0),
    CY_OP(CY_KW_NOT, 1, CY_PREC_NOT, 0),
    CY_OP(CY_P_EQ, 2, CY_PREC_COMPARE, 1),
    CY_OP(CY_P_NE, 2, CY_PREC_COMPARE, 1),
    CY_OP(CY_P_LT, 2, CY_PREC_COMPARE, 1),
    CY_OP(CY_P_GT, 2, CY_PREC_COMPARE, 1),
    CY_OP(CY_P_LE, 2, CY_PREC_COMPARE, 1),
    CY_OP(CY_P_GE, 2, CY_PREC_COMPARE, 1),
    CY_OP(CY_KW_STARTS_WITH, 2, CY_PREC_PREDICATE, 0),
    CY_OP(CY_KW_ENDS_WITH, 2, CY_PREC_PREDICATE, 0),
    CY_OP(CY_KW_CONTAINS, 2, CY_PREC_PREDICATE, 0),
    CY_OP(CY_KW_IN, 2, CY_PREC_PREDICATE, 0),
    CY_OP(CY_P_REGEX, 2, CY_PREC_PREDICATE, 0),
    CY_OP(CY_KW_IS_NULL, 3, CY_PREC_PREDICATE, 0),
    CY_OP(CY_KW_IS_NOT_NULL, 3, CY_PREC_PREDICATE, 0),
    CY_OP(CY_P_PLUS, 2, CY_PREC_ADD, 0),
    CY_OP(CY_P_MINUS, 2, CY_PREC_ADD, 0),
    CY_OP(CY_P_STAR, 2, CY_PREC_MUL, 0),
    CY_OP(CY_P_SLASH, 2, CY_PREC_MUL, 0),
    CY_OP(CY_P_PERCENT, 2, CY_PREC_MUL, 0),
    CY_OP(CY_P_CARET, 2, CY_PREC_POW, 0),
    CY_OP(CY_P_PLUS, 1, CY_PREC_UNARY, 0),
    CY_OP(CY_P_MINUS, 1, CY_PREC_UNARY, 0),
};
#undef CY_OP
const uint32_t cy_op_count = sizeof cy_ops / sizeof cy_ops[0];
static_assert(sizeof cy_ops / sizeof cy_ops[0] == CY_OP_COUNT);

/* Runtime details as the TCK names them, sorted by (detail, func). A function-specific row wins over the "" row. */
const struct lang_error_map cy_errors[] = {
    {EXEC_DETAIL_INT_OVERFLOW, CN_ERR_ARGUMENT, "", "ArithmeticError.IntegerOverflow", nullptr},
    {EXEC_DETAIL_DIV_ZERO, CN_ERR_ARGUMENT, "", "ArithmeticError.DivisionByZero", nullptr},
    {EXEC_DETAIL_ROW_COUNT_NEGATIVE, CN_ERR_SYNTAX, "", "SyntaxError.NegativeIntegerArgument", nullptr},
    {EXEC_DETAIL_ROW_COUNT_NOT_INTEGER, CN_ERR_SYNTAX, "", "SyntaxError.InvalidArgumentType", nullptr},
    {EXEC_DETAIL_ARG_TYPE, CN_ERR_TYPE, "", "TypeError.InvalidArgumentType", nullptr},
    {EXEC_DETAIL_ARG_TYPE, CN_ERR_TYPE, "labels", "TypeError.InvalidArgumentValue", nullptr},
    {EXEC_DETAIL_ARG_TYPE, CN_ERR_ARGUMENT, "range", "ArgumentError.InvalidArgumentType", nullptr},
    {EXEC_DETAIL_ARG_TYPE, CN_ERR_TYPE, "toBoolean", "TypeError.InvalidArgumentValue", nullptr},
    {EXEC_DETAIL_ARG_TYPE, CN_ERR_TYPE, "toFloat", "TypeError.InvalidArgumentValue", nullptr},
    {EXEC_DETAIL_ARG_TYPE, CN_ERR_TYPE, "toInteger", "TypeError.InvalidArgumentValue", nullptr},
    {EXEC_DETAIL_ARG_TYPE, CN_ERR_TYPE, "toString", "TypeError.InvalidArgumentValue", nullptr},
    {EXEC_DETAIL_ARG_TYPE, CN_ERR_TYPE, "type", "TypeError.InvalidArgumentValue", nullptr},
    {EXEC_DETAIL_ARG_VALUE, CN_ERR_TYPE, "", "TypeError.InvalidArgumentValue", nullptr},
    {EXEC_DETAIL_ARG_VALUE, CN_ERR_ARGUMENT, "range", "ArgumentError.NumberOutOfRange", nullptr},
    {EXEC_DETAIL_NUMBER_OUT_OF_RANGE, CN_ERR_ARGUMENT, "", "ArgumentError.NumberOutOfRange", nullptr},
    {EXEC_DETAIL_MAP_KEY_NOT_STRING, CN_ERR_TYPE, "", "TypeError.MapElementAccessByNonString", nullptr},
    {EXEC_DETAIL_INDEX_NOT_INTEGER, CN_ERR_TYPE, "", "TypeError.InvalidArgumentType", nullptr},
    {EXEC_DETAIL_OPERAND_TYPE, CN_ERR_TYPE, "", "TypeError.InvalidArgumentType", nullptr},
    {EXEC_DETAIL_PROPERTY_TYPE, CN_ERR_TYPE, "", "TypeError.InvalidPropertyType", nullptr},
    {EXEC_DETAIL_DELETED_ENTITY, CN_ERR_ENTITY_NOT_FOUND, "", "EntityNotFound.DeletedEntityAccess", nullptr},
    {EXEC_DETAIL_MERGE_NULL, CN_ERR_SEMANTIC, "", "SemanticError.MergeReadOwnWrites", nullptr},
    {EXEC_DETAIL_DELETE_CONNECTED, CN_ERR_CONSTRAINT, "", "ConstraintVerificationFailed.DeleteConnectedNode", nullptr},
    {EXEC_DETAIL_UNIQUE, CN_ERR_CONSTRAINT, "", "ConstraintValidationFailed.UniquenessViolation", nullptr},
    {EXEC_DETAIL_NOT_NULL, CN_ERR_CONSTRAINT, "", "ConstraintValidationFailed.NotNullViolation", nullptr},
    {EXEC_DETAIL_FOREIGN_KEY, CN_ERR_CONSTRAINT, "", "ConstraintValidationFailed.ForeignKeyViolation", nullptr},
    {EXEC_DETAIL_ENDPOINT_LABEL, CN_ERR_CONSTRAINT, "", "ConstraintValidationFailed.EndpointLabelViolation", nullptr},
    {EXEC_DETAIL_PROCEDURE_RESULT, CN_ERR_SEMANTIC, "", "ProcedureError.InvalidProcedureResult", nullptr},
    {EXEC_DETAIL_REGEX_SYNTAX, CN_ERR_TYPE, "", "TypeError.InvalidArgumentValue", "invalid regular expression: %1"},
    {EXEC_DETAIL_PARAMETER_MISSING, CN_ERR_SEMANTIC, "", "ParameterMissing.MissingParameter", nullptr},
};
const uint32_t cy_error_count = sizeof cy_errors / sizeof cy_errors[0];
static_assert(sizeof cy_errors / sizeof cy_errors[0] == CY_ERROR_COUNT);

/* Backticks around the name, each backtick doubled, as the scanner reads a quoted name back. */
cn_status cy_quote_name(const struct base_src *name, struct val_sink *out)
{
    static const uint8_t tick = '`';
    cn_status status = out->write(out, &tick, 1);
    uint8_t buf[256];
    for (uint64_t off = 0; status == CN_OK && off < name->len;) {
        uint32_t n = 0;
        status = name->read_at(name, off, buf, sizeof buf, &n);
        uint32_t start = 0;
        for (uint32_t i = 0; status == CN_OK && i < n; i++) {
            if (buf[i] == tick) {
                status = out->write(out, buf + start, i + 1 - start);
                start = i;
            }
        }
        if (status == CN_OK) status = out->write(out, buf + start, n - start);
        off += n;
    }
    return status == CN_OK ? out->write(out, &tick, 1) : status;
}
