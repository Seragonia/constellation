/* GQL front end internals: its scan table, its GQLSTATUS tables and the program around the query. */
#ifndef CN_GQ_INTERNAL_H
#define CN_GQ_INTERNAL_H

#include "cy_bind.h"
#include "gql.h"

enum : uint32_t { GQ_PUNCT_COUNT = CY_PUNCT_COUNT + 3, GQ_ERROR_COUNT = 21, GQ_PRODUCTION_COUNT = 40 };
extern const struct lang_punct gq_puncts[GQ_PUNCT_COUNT];
extern const struct lang_error_map gq_errors[GQ_ERROR_COUNT];
extern const struct lang_production gq_grammar[GQ_PRODUCTION_COUNT];

#define GQ_SCAN_TABLE                                                                                                  \
    {.keywords = cy_keywords,                                                                                          \
     .keyword_count = CY_KEYWORD_COUNT,                                                                                \
     .flags = LANG_SCAN_KEYWORDS_FOLD | LANG_SCAN_PAREN_DECIDE | LANG_SCAN_COMMENT_SLASH | LANG_SCAN_COMMENT_DASH |   \
              LANG_SCAN_QUOTE_SINGLE | LANG_SCAN_QUOTE_DOUBLE | LANG_SCAN_QUOTE_BACKTICK | LANG_SCAN_NUMBER_HEX |      \
              LANG_SCAN_NUMBER_OCTAL_0O | LANG_SCAN_NUMBER_UNDERSCORE | LANG_SCAN_NUMBER_SUFFIX |                      \
              LANG_SCAN_NUMBER_WORDS | LANG_SCAN_PARAM_DOLLAR | LANG_SCAN_GQL_FORMS,                                   \
     .puncts = gq_puncts,                                                                                              \
     .punct_count = GQ_PUNCT_COUNT,                                                                                    \
     .ident_class = LANG_IDENT_XID}

/* The GQLSTATUS of an error: 42000 for a statement that does not compile, 0A000 for a refused feature, the data
 * exception classes at run time. */
const char *gq_status_code(cn_status code);

/* The program around the query: what comes before it (session and transaction commands, USE, the catalog
 * statements), the query itself, what comes after it (COMMIT or ROLLBACK). */
enum : uint8_t { GQ_PROLOGUE = 0, GQ_QUERY, GQ_EPILOGUE, GQ_BIND, GQ_DONE };
enum : uint8_t { GQ_BODY_NONE = 0, GQ_BODY_QUERY, GQ_BODY_CATALOG };
enum : uint8_t { GQ_GRAPH_SESSION = 0, GQ_GRAPH_HOME, GQ_GRAPH_NAMED };
struct gq_program {
    struct lang_actions actions;
    plan_ref session_leaf;
    uint64_t use_off; /* USE's graph name in the text, when use is GQ_GRAPH_NAMED */
    uint64_t use_len;
    plan_ref root; /* the query, or a QUERY node of the catalog statements */
    uint8_t phase;
    uint8_t body;
    uint8_t use;
    uint8_t pad[5];
};

/* Reads the prologue: on return the parser stands at the query, or the program is whole (body GQ_BODY_NONE or
 * GQ_BODY_CATALOG with root set). */
cn_status gq_prologue(struct lang_parser *parser, struct gq_program *program);
/* Reads COMMIT or ROLLBACK, an optional ';', then the end of the text. */
cn_status gq_epilogue(struct lang_parser *parser, struct gq_program *program);

#endif
