/* Internals of the openCypher front end: the token kinds, the AST kinds that the parser builds, and the frame machine
 * of the parser. */
#ifndef CN_LANG_OPENCYPHER_INTERNAL_H
#define CN_LANG_OPENCYPHER_INTERNAL_H
#include "opencypher.h"

/* Keywords in the byte order of their text: name, text, reserved. Reserved words are never variables, functions or
 * parameters unless quoted. They stay valid as labels, types and keys. */
// clang-format off
#define CY_KEYWORDS(X)                                                                                                 \
    X(ADD, "ADD", 1)                                                                                                   \
    X(ALL, "ALL", 1)                                                                                                   \
    X(AND, "AND", 1)                                                                                                   \
    X(ANY, "ANY", 0)                                                                                                   \
    X(AS, "AS", 1)                                                                                                     \
    X(ASC, "ASC", 1)                                                                                                   \
    X(ASCENDING, "ASCENDING", 1)                                                                                       \
    X(BY, "BY", 1)                                                                                                     \
    X(CALL, "CALL", 0)                                                                                                 \
    X(CASE, "CASE", 1)                                                                                                 \
    X(COLLECT, "COLLECT", 0)                                                                                           \
    X(CONSTRAINT, "CONSTRAINT", 1)                                                                                     \
    X(CONTAINS, "CONTAINS", 1)                                                                                         \
    X(COPY, "COPY", 0)                                                                                                 \
    X(COUNT, "COUNT", 0)                                                                                               \
    X(CREATE, "CREATE", 1)                                                                                             \
    X(CSV, "CSV", 0)                                                                                                   \
    X(CYPHER, "CYPHER", 0)                                                                                             \
    X(DELETE, "DELETE", 1)                                                                                             \
    X(DESC, "DESC", 1)                                                                                                 \
    X(DESCENDING, "DESCENDING", 1)                                                                                     \
    X(DETACH, "DETACH", 1)                                                                                             \
    X(DISTINCT, "DISTINCT", 1)                                                                                         \
    X(DO, "DO", 1)                                                                                                     \
    X(DROP, "DROP", 1)                                                                                                 \
    X(ELSE, "ELSE", 1)                                                                                                 \
    X(END, "END", 1)                                                                                                   \
    X(ENDS_WITH, "ENDS WITH", 1)                                                                                       \
    X(EXISTS, "EXISTS", 1)                                                                                             \
    X(FALSE, "FALSE", 1)                                                                                               \
    X(FIELDTERMINATOR, "FIELDTERMINATOR", 0)                                                                           \
    X(FOR, "FOR", 1)                                                                                                   \
    X(FOREACH, "FOREACH", 0)                                                                                           \
    X(FROM, "FROM", 0)                                                                                                 \
    X(HEADERS, "HEADERS", 0)                                                                                           \
    X(IN, "IN", 1)                                                                                                     \
    X(IS, "IS", 1)                                                                                                     \
    X(IS_NOT_NULL, "IS NOT NULL", 1)                                                                                   \
    X(IS_NULL, "IS NULL", 1)                                                                                           \
    X(LIMIT, "LIMIT", 1)                                                                                               \
    X(LOAD, "LOAD", 0)                                                                                                 \
    X(MANDATORY, "MANDATORY", 1)                                                                                       \
    X(MATCH, "MATCH", 1)                                                                                               \
    X(MERGE, "MERGE", 1)                                                                                               \
    X(NONE, "NONE", 0)                                                                                                 \
    X(NOT, "NOT", 1)                                                                                                   \
    X(NULL, "NULL", 1)                                                                                                 \
    X(OF, "OF", 1)                                                                                                     \
    X(OFFSET, "OFFSET", 0)                                                                                             \
    X(ON, "ON", 1)                                                                                                     \
    X(OPTIONAL, "OPTIONAL", 1)                                                                                         \
    X(OPTIONS, "OPTIONS", 0)                                                                                           \
    X(OR, "OR", 1)                                                                                                     \
    X(ORDER, "ORDER", 1)                                                                                               \
    X(PATH, "PATH", 0)                                                                                                 \
    X(PATHS, "PATHS", 0)                                                                                               \
    X(REMOVE, "REMOVE", 1)                                                                                             \
    X(REQUIRE, "REQUIRE", 1)                                                                                           \
    X(RETURN, "RETURN", 1)                                                                                             \
    X(SCALAR, "SCALAR", 1)                                                                                             \
    X(SET, "SET", 1)                                                                                                   \
    X(SHORTEST, "SHORTEST", 0)                                                                                         \
    X(SINGLE, "SINGLE", 0)                                                                                             \
    X(SKIP, "SKIP", 1)                                                                                                 \
    X(STARTS_WITH, "STARTS WITH", 1)                                                                                   \
    X(THEN, "THEN", 1)                                                                                                 \
    X(TRUE, "TRUE", 1)                                                                                                 \
    X(UNION, "UNION", 1)                                                                                               \
    X(UNIQUE, "UNIQUE", 1)                                                                                             \
    X(UNWIND, "UNWIND", 1)                                                                                             \
    X(WHEN, "WHEN", 1)                                                                                                 \
    X(WHERE, "WHERE", 1)                                                                                               \
    X(WITH, "WITH", 1)                                                                                                 \
    X(XOR, "XOR", 1)                                                                                                   \
    X(YIELD, "YIELD", 0)
// clang-format on

enum cy_keyword : uint16_t {
    CY_KW_BEFORE_FIRST = LANG_TOK_KEYWORD - 1,
#define CY_KW_ENUM(name, text, reserved) CY_KW_##name,
    CY_KEYWORDS(CY_KW_ENUM)
#undef CY_KW_ENUM
        CY_KW_PAST_LAST
};

/* Punctuation, longest first in the scan table. */
enum cy_punct : uint16_t {
    CY_P_LPAREN = LANG_TOK_PUNCT,
    CY_P_RPAREN,
    CY_P_LBRACKET,
    CY_P_RBRACKET,
    CY_P_LBRACE,
    CY_P_RBRACE,
    CY_P_COMMA,
    CY_P_DOT,
    CY_P_RANGE,
    CY_P_COLON,
    CY_P_SEMICOLON,
    CY_P_BAR,
    CY_P_EQ,
    CY_P_NE,
    CY_P_LT,
    CY_P_GT,
    CY_P_LE,
    CY_P_GE,
    CY_P_PLUS,
    CY_P_MINUS,
    CY_P_STAR,
    CY_P_SLASH,
    CY_P_PERCENT,
    CY_P_CARET,
    CY_P_REGEX,
    CY_P_PLUS_EQ,
    CY_P_AMP,
    CY_P_BANG
};

/* Front-end AST types; children in order listed. */
enum cy_ast : uint16_t {
    CY_AST_QUERY = LANG_AST_FRONTEND, /* clauses in text order, a UNION node between single queries */
    CY_AST_UNION,                     /* flags CY_FLAG_ALL */
    CY_AST_CLAUSE,                    /* op: the clause keyword; parts (WHERE, SKIP, LIMIT, ON) are clauses too */
    CY_AST_PATTERN,                   /* path patterns of one clause */
    CY_AST_PATH,                      /* variable or 0, selector clause or 0, then node, relationship, node ... */
    CY_AST_NODE,                      /* variable or 0, label expression or 0, properties or 0, WHERE or 0 */
    CY_AST_REL,                       /* same, then the length range or 0; op the direction */
    CY_AST_QUANTIFIED,                /* a parenthesized path with its quantifier range */
    CY_AST_RANGE,                     /* lower or 0, upper or 0; flags CY_RANGE_* */
    CY_AST_LABEL_OR,                  /* label expression trees: | & ! % and names */
    CY_AST_LABEL_AND,
    CY_AST_LABEL_NOT,
    CY_AST_LABEL_ANY,
    CY_AST_LABEL,                 /* one name */
    CY_AST_LABEL_TEST,            /* subject, label expression */
    CY_AST_ITEM,                  /* expression or YIELD field, alias or 0; spans the item's text; op '*' */
    CY_AST_SORT_ITEM,             /* expression; op CY_KW_DESC when descending */
    CY_AST_SET_ITEM,              /* = or +=: target, value */
    CY_AST_CASE,                  /* subject or 0, then WHEN, THEN pairs, then ELSE or 0 */
    CY_AST_LIST_COMPREHENSION,    /* variable, list, WHERE or 0, projection or 0 */
    CY_AST_PATTERN_COMPREHENSION, /* path variable or 0, pattern, WHERE or 0, projection */
    CY_AST_QUANTIFIER,            /* op ALL, ANY, NONE, SINGLE: variable, list, predicate */
    CY_AST_REDUCE,                /* accumulator, initial, variable, list, expression */
    CY_AST_MAP_PROJECTION,        /* subject, then selectors */
    CY_AST_MAP_SELECTOR,          /* op: CY_P_DOT for .key, CY_P_STAR for .*, 0 for a variable, CY_P_COLON key: */
    CY_AST_SUBQUERY,              /* op EXISTS, COUNT, COLLECT: a query or a pattern with WHERE */
    CY_AST_COUNT_STAR,
    CY_AST_PROCEDURE, /* name, arguments (or none when implicit), YIELD items, WHERE */
    CY_AST_SCHEMA,    /* op a PLAN_CATALOG_* index or constraint operation: name or 0, then for a create the variable,
                         the label or type, each property's variable and key, then OPTIONS' expression when
                         CY_SCHEMA_OPTIONS; flags CY_SCHEMA_* */
    CY_AST_COPY_ITEM, /* COPY's item: the names (a list), the source expression, then the item map or 0 */
    CY_AST_TYPE_TEST, /* x IS [NOT] :: T: the value; op CY_KW_NOT when negated; token the list of the type's codes */
};
/* The op of a LANG_AST_CALL when the argument form specific to trim or normalize named the function that the call
 * stands for. */
enum : uint16_t {
    CY_CALL_LTRIM = 1,
    CY_CALL_RTRIM,
    CY_CALL_BTRIM,
    CY_CALL_NFC,
    CY_CALL_NFD,
    CY_CALL_NFKC,
    CY_CALL_NFKD
};
enum : uint32_t {
    CY_RANGE_STAR = 1,           /* written with * */
    CY_RANGE_DOTS = 2,           /* .. or a comma present: a range, not one count */
    CY_FLAG_DISTINCT = 4,        /* WITH, RETURN, function calls */
    CY_FLAG_IMPLICIT_ARGS = 8,   /* CALL name without parentheses */
    CY_FLAG_OPTIONAL = 16,       /* OPTIONAL MATCH */
    CY_FLAG_MANDATORY = 32,      /* MANDATORY MATCH */
    CY_FLAG_DETACH = 64,         /* DETACH DELETE */
    CY_FLAG_HEADERS = 128,       /* LOAD CSV WITH HEADERS */
    CY_FLAG_ALL = 256,           /* UNION ALL */
    CY_FLAG_STAR = 512,          /* YIELD * */
    CY_FLAG_ON_CREATE = 1024,    /* ON CREATE SET; ON MATCH SET without it */
    CY_SCHEMA_IF = 2048,         /* IF NOT EXISTS, IF EXISTS */
    CY_SCHEMA_REL = 4096,        /* FOR ()-[v:TYPE]-() */
    CY_SCHEMA_UNIQUE = 8192,     /* IS UNIQUE */
    CY_SCHEMA_KEY = 16384,       /* IS NODE KEY, IS RELATIONSHIP KEY, IS KEY */
    CY_SCHEMA_NOT_NULL = 32768,  /* IS NOT NULL */
    CY_SCHEMA_FULLTEXT = 65536,  /* CREATE FULLTEXT INDEX */
    CY_SCHEMA_VECTOR = 131072,   /* CREATE VECTOR INDEX */
    CY_SCHEMA_OPTIONS = 262144,  /* OPTIONS: the map expression is the last child */
    CY_FLAG_COPY_GRAPH = 524288, /* COPY GRAPH: the graph's name or 0, the target, the map or 0 */
    CY_SEL_SHORTEST = 1,         /* path selector flags */
    CY_SEL_GROUP = 2,
    CY_SEL_FUNCTION = 4 /* shortestPath() or allShortestPaths() */
};
/* GQL (src/lang/gql) uses this parser with cy_state.gql set. These are its punctuation beyond that of openCypher, the
 * clause ops of FINISH and of the conjunctions of composite queries (CY_AST_UNION's op; 0 is UNION), its clause flags,
 * and the path mode that a selector node carries in bits CY_SEL_MODE_SHIFT and up as a PLAN_PATH_* value (0: none
 * written). */
enum : uint16_t { CY_P_TILDE = CY_P_BANG + 1, CY_P_QUESTION };
enum : uint16_t { CY_GQL_FINISH = CY_KW_PAST_LAST, CY_GQL_EXCEPT, CY_GQL_INTERSECT, CY_GQL_OTHERWISE };
enum : uint32_t {
    CY_FLAG_GQL_NO_AGG = 1u << 20,  /* the WITH of FILTER or LET: no aggregate */
    CY_FLAG_GQL_STAR = 1u << 21,    /* the WITH * of an ORDER BY, OFFSET or LIMIT statement: no WHERE */
    CY_FLAG_REPEATABLE = 1u << 22,  /* MATCH REPEATABLE ELEMENTS */
    CY_FLAG_GQL_REPLACE = 1u << 23, /* CREATE OR REPLACE GRAPH; CY_SCHEMA_IF is IF NOT EXISTS or IF EXISTS */
    CY_FLAG_GQL_GROUP = 1u << 24,   /* a RETURN with GROUP BY, and each item that it names */
    CY_SEL_MODE_SHIFT = 3
};
enum : uint16_t {
    CY_DIR_RIGHT = 1,
    CY_DIR_LEFT = 2,
    CY_DIR_BOTH = 3,
    CY_DIR_NONE = 4 /* juxtaposed: no relationship */
};

/* The frames of the parser: the top one is here, and the ones below it are copied into the arena. */
struct cy_frame {
    uint8_t kind;
    uint8_t state;
    uint16_t flags;
    uint16_t term; /* the token that ends a query frame */
    uint16_t pad;  /* a keyword or direction kept between steps */
    uint64_t mark; /* the text offset where a projection item starts */
    plan_ref node; /* the node the frame builds */
    plan_ref cur;  /* the clause, element or entry being built */
    plan_ref saved;
};

struct cy_state {
    struct cy_frame top;
    plan_ref delivered; /* the expression or child frame result the top frame resumes with */
    plan_ref result;
    struct lang_token
        pending; /* ALL read as a clause quantifier but followed by '(': the operand all(...) starts here */
    bool started;
    bool has_pending;
    bool gql; /* the GQL dialect: set by the GQL front end before the first step */
    uint8_t pad[5];
};
static_assert(sizeof(struct cy_state) <= LANG_FRONTEND_STATE_MAX);

/* Precedence from the CIP of 2021-08-10: OR, XOR, AND, NOT, comparisons (chained), string, list and null predicates, +
 * -, * / %, ^ (left), unary + -. Implementations are resolved by name when the exec registry lands. */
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

enum : uint32_t {
    CY_KEYWORD_COUNT = (uint32_t)CY_KW_PAST_LAST - (uint32_t)LANG_TOK_KEYWORD,
    CY_PUNCT_COUNT = (uint32_t)CY_P_BANG - (uint32_t)CY_P_LPAREN + 1,
    CY_OP_COUNT = 26,
    CY_ERROR_COUNT = 29
};
extern const struct lang_keyword cy_keywords[CY_KEYWORD_COUNT];
extern const uint32_t cy_keyword_count;
extern const struct lang_punct cy_puncts[CY_PUNCT_COUNT];
extern const uint32_t cy_punct_count;
extern const struct lang_op cy_ops[CY_OP_COUNT];
extern const struct lang_error_map cy_errors[CY_ERROR_COUNT];
extern const uint32_t cy_error_count;

#define CY_SCAN_TABLE                                                                                                  \
    {.keywords = cy_keywords,                                                                                          \
     .keyword_count = CY_KEYWORD_COUNT,                                                                                \
     .flags = LANG_SCAN_KEYWORDS_FOLD | LANG_SCAN_PAREN_DECIDE | LANG_SCAN_COMMENT_SLASH | LANG_SCAN_QUOTE_SINGLE |    \
              LANG_SCAN_QUOTE_DOUBLE | LANG_SCAN_QUOTE_BACKTICK | LANG_SCAN_NUMBER_HEX | LANG_SCAN_NUMBER_OCTAL_0O |   \
              LANG_SCAN_NUMBER_UNDERSCORE | LANG_SCAN_NUMBER_SUFFIX | LANG_SCAN_NUMBER_WORDS |                         \
              LANG_SCAN_PARAM_DOLLAR | LANG_SCAN_NO_DOUBLED_QUOTE,                                                     \
     .puncts = cy_puncts,                                                                                              \
     .punct_count = CY_PUNCT_COUNT,                                                                                    \
     .ident_class = LANG_IDENT_XID}
#define CY_OPTABLE {.ops = cy_ops, .count = CY_OP_COUNT}

cn_status cy_quote_name(const struct base_src *name, struct val_sink *out);

/* One turn of parsing the statement, bounded by the parser budget that the caller set. *done is set, with the query
 * node in *ast, when the whole text is parsed. */
cn_status cy_parse_step(struct lang_parser *parser, struct cy_state *state, plan_ref *ast, bool *done);

#endif
