/* Gremlin front end internals: syntax tree kinds, the method signature table and the three compile phases. */
#ifndef CN_LANG_GREMLIN_INTERNAL_H
#define CN_LANG_GREMLIN_INTERNAL_H

#include "exec.h"
#include "gremlin.h"

enum gremlin_family : uint8_t {
    GREMLIN_FAMILY_SOURCE = 1, /* g.withX(...) */
    GREMLIN_FAMILY_SPAWN,      /* g.V(), g.inject(...) */
    GREMLIN_FAMILY_STEP,       /* .out(), .has(...) */
    GREMLIN_FAMILY_PREDICATE,  /* P.gt(1), TextP.containing('a') */
    GREMLIN_FAMILY_TERMINAL,   /* .toList(), .next(2) */
};

/* One alternative of a method rule: its keyword token, its family, and its slot kinds at gremlin_slots[slot_start
 * ...]. */
struct gremlin_alt {
    uint16_t keyword;
    uint8_t family;
    uint8_t slot_count;
    uint16_t slot_start;
};

enum : uint8_t { GREMLIN_SLOT_OPTIONAL = 0x80, GREMLIN_SLOT_KIND = 0x7F };

/* Enum tokens by group; a spelling is a member alone or Class.member, and some take one value (Cardinality.list(1)). */
enum gremlin_enum_group : uint8_t {
    GREMLIN_ENUM_T = 1,
    GREMLIN_ENUM_SCOPE,
    GREMLIN_ENUM_BARRIER,
    GREMLIN_ENUM_MERGE,
    GREMLIN_ENUM_ORDER,
    GREMLIN_ENUM_DIRECTION,
    GREMLIN_ENUM_CARDINALITY,
    GREMLIN_ENUM_COLUMN,
    GREMLIN_ENUM_POP,
    GREMLIN_ENUM_OPERATOR,
    GREMLIN_ENUM_PICK,
    GREMLIN_ENUM_DT,
    GREMLIN_ENUM_GTYPE,
    GREMLIN_ENUM_WITH_KEY,
    GREMLIN_ENUM_WITH_VALUE,
    GREMLIN_ENUM_IO_VALUE
};
struct gremlin_enum {
    uint16_t class_keyword;
    uint16_t member;
    uint8_t group;
    uint8_t takes_value;
};

#include "gremlin_grammar.h"

enum : uint32_t {
    GREMLIN_ALT_COUNT = GREMLIN_ALTS_SIZE,
    GREMLIN_PRODUCTION_COUNT = GREMLIN_GRAMMAR_SIZE,
    GREMLIN_KEYWORD_COUNT = GREMLIN_KEYWORDS_SIZE,
};
static_assert(GREMLIN_ALT_COUNT == GREMLIN_PRODUCTION_COUNT);

/* Punctuation tokens. */
enum : uint16_t {
    GREMLIN_TOK_LPAREN = LANG_TOK_PUNCT,
    GREMLIN_TOK_RPAREN,
    GREMLIN_TOK_LBRACE,
    GREMLIN_TOK_RBRACE,
    GREMLIN_TOK_LBRACK,
    GREMLIN_TOK_RBRACK,
    GREMLIN_TOK_SEMI,
    GREMLIN_TOK_COMMA,
    GREMLIN_TOK_RANGE,
    GREMLIN_TOK_DOT,
    GREMLIN_TOK_COLON,
    GREMLIN_TOK_MINUS,
    GREMLIN_TOK_PLUS,
};

enum : uint32_t { GREMLIN_PUNCT_COUNT = 13, GREMLIN_ERROR_COUNT = 71 };
extern const struct lang_punct gremlin_puncts[GREMLIN_PUNCT_COUNT];
/* Sorted by (detail, func) with strcmp; a func of "step:variant" names one of a step's checks. */
extern const struct lang_error_map gremlin_errors[GREMLIN_ERROR_COUNT];
cn_status gremlin_quote_name(const struct base_src *name, struct val_sink *out);

#define GREMLIN_SCAN_TABLE                                                                                             \
    {.keywords = gremlin_keywords,                                                                                     \
     .keyword_count = GREMLIN_KEYWORD_COUNT,                                                                           \
     .flags = LANG_SCAN_COMMENT_SLASH | LANG_SCAN_QUOTE_SINGLE | LANG_SCAN_QUOTE_DOUBLE | LANG_SCAN_NUMBER_HEX |       \
              LANG_SCAN_NUMBER_UNDERSCORE | LANG_SCAN_NUMBER_SUFFIX | LANG_SCAN_NUMBER_OCTAL_0 |                       \
              LANG_SCAN_ESCAPE_JAVA | LANG_SCAN_SPACE_PLAIN | LANG_SCAN_NO_DOUBLED_QUOTE,                              \
     .puncts = gremlin_puncts,                                                                                         \
     .punct_count = GREMLIN_PUNCT_COUNT,                                                                               \
     .ident_class = LANG_IDENT_GREMLIN}

/* Syntax tree, as lang_ast nodes:
 * - QUERIES: children the queries of the statement, in order.
 * - CALL: one method or name of a chain, op its keyword token (0 for an identifier), flags GREMLIN_CALL_PARENS when
 *   it has an argument list; children[0] is the receiver (the call before the dot, or 0), then the arguments.
 * - LITERAL (LANG_AST_LITERAL): a number, string, or a sign applied to a number or Infinity (flags NEGATIVE, op the
 *   sign token); token holds the literal token's kind and flags.
 * - LIST, SET, MAP_EMPTY, ENTRY (key : value), RANGE (low .. high), PAREN (a parenthesized map key). */
enum : uint16_t {
    GREMLIN_AST_QUERIES = LANG_AST_FRONTEND,
    GREMLIN_AST_CALL,
    GREMLIN_AST_LIST,
    GREMLIN_AST_SET,
    GREMLIN_AST_MAP_EMPTY,
    GREMLIN_AST_ENTRY,
    GREMLIN_AST_RANGE,
    GREMLIN_AST_PAREN,
};
/* lang_ast.flags; the check phase stores the matched alternative + 1 of a method call above GREMLIN_ALT_SHIFT. */
enum : uint32_t {
    GREMLIN_CALL_PARENS = 1,
    GREMLIN_LITERAL_NEGATIVE = 2,
    GREMLIN_LITERAL_SIGNED = 4,
    GREMLIN_CALL_NEW = 8,
    GREMLIN_CALL_SYNTHETIC = 32,   /* a step a strategy added: its nested traversals are not filtered again */
    GREMLIN_BRANCH_SEEN = 64,      /* a branch whose steps were looked at for state carried across traversers */
    GREMLIN_BRANCH_STATEFUL = 128, /* and one that has it */
    GREMLIN_ALT_SHIFT = 16
};

static inline cn_status gremlin_ast_get(struct plan_arena *arena, plan_ref ref, struct lang_ast *out)
{
    void *ptr = nullptr;
    CN_TRY(plan_arena_pin(arena, ref, &ptr));
    *out = *(struct lang_ast *)ptr;
    plan_arena_unpin(arena, ref);
    return CN_OK;
}

static inline cn_status gremlin_ast_put(struct plan_arena *arena, plan_ref ref, const struct lang_ast *ast)
{
    void *ptr = nullptr;
    CN_TRY(plan_arena_pin(arena, ref, &ptr));
    *(struct lang_ast *)ptr = *ast;
    plan_arena_unpin(arena, ref);
    return CN_OK;
}

/* The compile state kept in lang_compile_state across turns; it holds only references, never pointers. */
enum : uint8_t { GREMLIN_PHASE_PARSE = 0, GREMLIN_PHASE_CHECK, GREMLIN_PHASE_LOWER, GREMLIN_PHASE_DONE };
struct gremlin_state {
    uint8_t phase;
    uint8_t mode;        /* the parse loop's position, a gremlin_parse_mode */
    uint8_t query_flags; /* the check phase's findings on the current query, GREMLIN_QUERY_* */
    uint8_t deferred;    /* a parameter names a label or key, and the compile has no values: wait for the execute */
    uint8_t value_keyed; /* a parameter's value named a label or key, so the plan holds for that value only */
    uint8_t drop_null_properties;
    uint8_t tag_history;
    uint8_t pad[1];
    plan_ref tree;      /* the QUERIES node */
    plan_ref frames;    /* the parse phase's open containers: a chain of gremlin_frame records */
    plan_ref pending;   /* the parse phase's last finished node */
    plan_ref work;      /* the check and lower phases' work stack: a chain of gremlin_work records */
    plan_ref plan;      /* the lowered root */
    plan_ref branches;  /* preceding queries of a query list */
    uint64_t budget;    /* units left in this turn: tokens when parsing, tree nodes after */
    uint64_t query_pos; /* offset of the current query */
    plan_ref params;    /* the query's parameter names, plan_name records in order of first use */
    struct bind_name_index param_index;
    uint64_t graph; /* the statement's bound graph, where scans, expands and writes run; set before each turn */
    /* The parameter values of the execute, set before each turn; null at prepare. */
    cn_status (*param)(void *param_ctx, uint32_t index, val_ref *out);
    void *param_ctx;
};
enum : uint8_t {
    GREMLIN_QUERY_READ_ONLY = 1,   /* withStrategies(ReadOnlyStrategy) */
    GREMLIN_QUERY_NO_COMPUTER = 2, /* withStrategies(VertexProgramRestrictionStrategy) */
    GREMLIN_QUERY_COMPUTER = 4,    /* VertexProgramStrategy */
    GREMLIN_QUERY_EDGE_LABELS = 8, /* EdgeLabelVerificationStrategy(throwException: true) */
    GREMLIN_QUERY_MUTATES = 16,    /* a step that writes */
    GREMLIN_QUERY_UNLABELED = 32,  /* a vertex step without an edge label */
    GREMLIN_QUERY_PATH = 64,       /* a step that reads the path, or withPath() */
    GREMLIN_QUERY_LOOPS = 128,     /* loops() */
};
enum gremlin_parse_mode : uint8_t {
    GREMLIN_MODE_TERM = 0,
    GREMLIN_MODE_AFTER_LITERAL,
    GREMLIN_MODE_AFTER_NAME,
    GREMLIN_MODE_AFTER_CALL,
    GREMLIN_MODE_AFTER
};
/* An open container of the parse phase: QUERIES, the argument list of a CALL, LIST, SET, PAREN or the value of an
 * ENTRY. */
struct gremlin_frame {
    plan_ref node;
    plan_ref below;
    uint64_t items;
    uint16_t kind; /* the node's GREMLIN_AST_* kind */
    uint8_t pad[6];
};
static_assert(sizeof(struct gremlin_state) <= LANG_FRONTEND_STATE_MAX);

/* What one tree node must be, as a work item of the check phase. */
struct gremlin_work {
    plan_ref node;
    plan_ref below;
    uint8_t want; /* a GREMLIN_SLOT_* kind, or one of GREMLIN_WANT_* */
    uint8_t pad[7];
};
enum : uint8_t {
    GREMLIN_WANT_QUERY = 100, /* one query of the statement */
    GREMLIN_WANT_CHAIN_STEPS, /* the steps of an anonymous or spawned chain, node its last call */
    GREMLIN_WANT_MAP_KEY,
    GREMLIN_WANT_CONFIGURATION, /* name : genericArgument of a strategy */
    GREMLIN_WANT_TERMINATED,    /* g...terminal() as a value */
    GREMLIN_WANT_PREDICATE,     /* a predicate chain, node its last call */
    GREMLIN_WANT_REPEAT_BODY,   /* the steps of repeat()'s traversal */
    GREMLIN_WANT_QUERY_END,     /* the current query's strategy checks, after all of its parts */
};

/* The family bits of a keyword's alternatives, 1 << family; 0 for a word that no method has. */
uint32_t gremlin_keyword_families(uint16_t keyword);
/* Reads at most cap - 1 bytes of the text at [offset, offset + len) as a NUL-terminated string. */
cn_status gremlin_text(struct lang_parser *parser, uint64_t offset, uint64_t len, char *out, uint32_t cap);

/* Each phase returns CN_OK when it has finished, LANG_YIELD when the turn budget is spent, and otherwise the
 * statement's error. */
cn_status gremlin_parse(struct lang_parser *parser, struct gremlin_state *state);
/* Queues the statement's queries for the check phase. */
cn_status gremlin_check_start(struct lang_parser *parser, struct gremlin_state *state);
cn_status gremlin_check(struct lang_parser *parser, struct gremlin_state *state);
cn_status gremlin_lower(struct lang_parser *parser, struct binder *binder, struct plan_arena *arena,
                        struct gremlin_state *state);
/* One turn of the three phases, after which state->plan holds the lowered root; the compile step and the tests call
 * it. */
cn_status gremlin_step_phases(struct lang_parser *parser, struct binder *binder, struct plan_arena *arena,
                              struct gremlin_state *state);

/* The bit of a slot kind in an argument's mask of satisfiable kinds. */
static inline uint64_t gremlin_slot_bit(uint8_t kind)
{
    return UINT64_C(1) << (kind & GREMLIN_SLOT_KIND);
}

/* Sets an error with the statement's position: compile phase, and the given code, detail and message. */
cn_status gremlin_error(struct lang_parser *parser, cn_status code, uint32_t detail, uint8_t diag, uint64_t pos,
                        const char *message);

/* Compile error details of this front end, after the core's LANG_DETAIL_* ones. */
enum : uint32_t {
    GREMLIN_DETAIL_ARGUMENTS = LANG_DETAIL_FRONTEND, /* no form of the method takes these arguments here */
    GREMLIN_DETAIL_READ_ONLY,
    GREMLIN_DETAIL_REPEAT_UNDEFINED,
    GREMLIN_DETAIL_INJECT_IN_REPEAT,
    GREMLIN_DETAIL_PICK_TRAVERSAL,
    GREMLIN_DETAIL_COMPUTER,
    GREMLIN_DETAIL_EDGE_LABEL,
    GREMLIN_DETAIL_BY_MODULATOR,
    GREMLIN_DETAIL_NUMERIC_TYPE,
    GREMLIN_DETAIL_RANGE,
    GREMLIN_DETAIL_NOT_SUPPORTED,
};

/* TinkerPop's compile-time messages, copied from the 3.8.3 feature files. */
#define GREMLIN_MSG_READ_ONLY        "The provided traversal has a mutating step and thus is not read only"
#define GREMLIN_MSG_REPEAT_UNDEFINED "The repeat()-traversal was not defined"
#define GREMLIN_MSG_INJECT_IN_REPEAT "The parent of inject()-step can not be repeat()-step"
#define GREMLIN_MSG_PICK_TRAVERSAL   "Traversal is not allowed as a Pick token"
#define GREMLIN_MSG_COMPUTER         "The TraversalSource does not allow the use of a GraphComputer"
#define GREMLIN_MSG_EDGE_LABEL       "The provided traversal contains a vertex step without any specified edge label"

#endif
