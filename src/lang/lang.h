/* Layer 13: the scanner core, the expression loop, the scope table, the binder pieces and the front-end contract every
 * language shares. Compile tasks on engine workers; one task at a time per scanner, parser or binder. */
#ifndef CN_LANG_H
#define CN_LANG_H

#include "base.h"
#include "bt.h"
#include "pc.h"
#include "plan.h"

/* lang.h — layer 13. Runs as a compile task on a worker. */
/* Language ids are the public constants CN_LANG_OPENCYPHER = 1, CN_LANG_GQL, CN_LANG_GREMLIN,
 * CN_LANG_SPARQL, CN_LANG_GRAPHQL (uint32_t). */
typedef uint32_t cn_lang;
#define CN_LANG_OPENCYPHER 1u
#define CN_LANG_GQL        2u
#define CN_LANG_GREMLIN    4u
#define CN_LANG_SPARQL     5u
#define CN_LANG_GRAPHQL    6u

struct lang_compile;
struct exec_ctx;
/* The parameters an execute binds, by name with their plan_type tag masks; nullptr at prepare, where every parameter
 * is ANY and none is known to be present. A procedure called without parentheses takes the parameters named after its
 * arguments. */
struct lang_param {
    uint32_t types;
};
/* Parameter i is pages[i / per_page][i % per_page]: a statement may have any number of parameters. */
struct lang_param_types {
    const struct lang_param *const *pages;
    uint32_t n;
    uint32_t per_page;
};
struct func_entry;
struct exec_funcs;
struct val_sink;

cn_status
lang_compile_step(struct lang_compile *comp,
                  bool *done); /* one bounded turn: scan, parse, bind, validate; an inner piece that used its turn
                                  returns a lang-private status that becomes done = false and never leaves lang */
cn_status lang_compile_open(struct lang_compile *comp, struct exec_ctx *, cn_lang lang, const struct base_src *text,
                            const struct lang_param_types *params, uint32_t flags /* EXPLAIN, PROFILE */);
plan_ref lang_compile_result(struct lang_compile *comp);
/* The statement's parameters once the compile is done: a list of name records (plan_name) in the order of the indexes
 * PLAN_EXPR_PARAM carries, 0 for none. The api names bound values by it. */
plan_ref lang_compile_params(const struct lang_compile *comp);
void lang_compile_close(struct lang_compile *comp); /* a failed open holds nothing; closing again does nothing */

/* lang-private: the step used its turn budget; lang_compile_step turns it into done = false and never returns it. */
#define LANG_YIELD 990u
enum : uint32_t { LANG_FRONTEND_STATE_MAX = 4096 };

enum lang_ident_class : uint8_t { LANG_IDENT_XID = 1, LANG_IDENT_SPARQL_PN, LANG_IDENT_ASCII, LANG_IDENT_GREMLIN };

/* lang_scan_table.flags */
enum : uint32_t {
    LANG_SCAN_KEYWORDS_FOLD = 1u << 0,  /* keywords match case-insensitively */
    LANG_SCAN_NAMES_FOLD = 1u << 1,     /* unquoted names fold (SQL) */
    LANG_SCAN_ESCAPE_PREPASS = 1u << 2, /* SPARQL \u and \U before tokens */
    LANG_SCAN_IRI_MODE = 1u << 3,       /* '<' may open an IRI */
    LANG_SCAN_PAREN_DECIDE = 1u << 4,   /* pattern-or-expression scan-ahead */
    LANG_SCAN_COMMENT_SLASH = 1u << 5,  /* // and slash-star */
    LANG_SCAN_COMMENT_DASH = 1u << 6,   /* -- */
    LANG_SCAN_COMMENT_HASH = 1u << 7,   /* # */
    LANG_SCAN_QUOTE_SINGLE = 1u << 8,
    LANG_SCAN_QUOTE_DOUBLE = 1u << 9,
    LANG_SCAN_QUOTE_TRIPLE = 1u << 10,
    LANG_SCAN_QUOTE_BACKTICK = 1u << 11,
    LANG_SCAN_NUMBER_HEX = 1u << 12,
    LANG_SCAN_NUMBER_OCTAL_0O = 1u << 13,
    LANG_SCAN_NUMBER_UNDERSCORE = 1u << 14,
    LANG_SCAN_NUMBER_SUFFIX = 1u << 15, /* Gremlin type suffixes, openCypher f/d */
    LANG_SCAN_NUMBER_WORDS = 1u << 16,  /* INF, INFINITY, NAN */
    LANG_SCAN_PARAM_DOLLAR = 1u << 17,
    LANG_SCAN_PARAM_COLON = 1u << 18,
    LANG_SCAN_VAR_QUESTION = 1u << 19,   /* SPARQL ?x and $x */
    LANG_SCAN_BLANK_LINE_END = 1u << 20, /* CLI: a blank line ends a statement */
    LANG_SCAN_NUMBER_OCTAL_0 = 1u << 21, /* C-style 017; a leading 0 is then never an error */
    LANG_SCAN_ESCAPE_JAVA = 1u
        << 22, /* \b \t \n \f \r \" \' \\, octal \377, \uuuu1234, backslash-newline joins; no \U */
    LANG_SCAN_SPACE_PLAIN = 1u << 23,      /* white space is [ \t\r\n\f] only */
    LANG_SCAN_NO_DOUBLED_QUOTE = 1u << 24, /* a doubled string quote is not an escape (backtick names keep it) */
    LANG_SCAN_ESCAPE_GRAPHQL = 1u << 25,   /* \/ and \u{...}, surrogate pairs; triple-quoted block strings */
    LANG_SCAN_SPACE_GRAPHQL = 1u << 26,    /* white space is tab, space, LF, CR and the insignificant comma */
    LANG_SCAN_BOM = 1u << 27,              /* a U+FEFF at the start of the text is skipped */
    LANG_SCAN_GQL_FORMS = 1u << 28,        /* 0x and 0o in lower case only; \U takes six hex digits */
    LANG_SCAN_NUMBER_GRAPHQL = 1u << 29,   /* an integer part with no leading zero, and no '.' after a number */
};

struct lang_keyword {
    const char *text; /* upper case when LANG_SCAN_KEYWORDS_FOLD */
    uint16_t token;
    uint8_t reserved; /* 1: never a name unless quoted */
    uint8_t pad;
};

struct lang_punct {
    const char *text;
    uint16_t kind; /* at least LANG_TOK_PUNCT */
};

struct lang_scan_table {
    const struct lang_keyword *keywords; /* sorted by text */
    uint32_t keyword_count;
    uint32_t flags;
    const struct lang_punct *puncts; /* longest first */
    uint32_t punct_count;
    uint8_t ident_class;
    uint8_t pad[3];
};

struct lang_op {
    uint16_t token;
    uint8_t arity;      /* 1 prefix, 2 infix, 3 postfix */
    uint8_t precedence; /* higher binds tighter */
    uint8_t right_assoc;
    uint8_t chain; /* 1: a flat chain built as one n-ary node */
    uint8_t pad[2];
    uint32_t func; /* exec registry id of the operator's implementation */
};

struct lang_optable {
    const struct lang_op *ops;
    uint32_t count;
    uint32_t pad;
};

/* One row of a front end's runtime error table; rows sorted by (detail, func), each pair unique. */
struct lang_error_map {
    uint32_t detail; /* enum exec_detail */
    cn_status code;
    const char *func;          /* registry function or step name; "" for any */
    const char *language_code; /* at most 63 bytes; "" for none */
    const char *message;       /* replaces the engine's message when not null; %1..%3 take the strings the raising
                                * function stored in the error */
};

/* One production of the exported grammar, with the inputs c_<lang>_grammar_cov runs. */
struct lang_production {
    const char *name;
    const char *ebnf;
    const char *accepted;
    const char *rejected;
    const char *source;
};

struct lang_frontend {
    cn_lang lang;
    uint32_t state_bytes; /* at most LANG_FRONTEND_STATE_MAX */
    const char *name;     /* the CLI's --language value */
    struct lang_scan_table scan;
    struct lang_optable ops;
    struct plan_sem sem;                                      /* defaults copied into each plan */
    cn_status (*step)(struct lang_compile *comp, bool *done); /* parse and bind, resumable; LANG_YIELD at budget */
    /* Frees what step still holds; lang_compile_close calls it once, also for a compile abandoned between turns or
     * failed, whose state may be all zero. May be null. */
    void (*close)(struct lang_compile *comp);
    cn_status (*quote_name)(const struct base_src *name, struct val_sink *out); /* grammar export */
    const struct lang_error_map *errors;
    uint32_t error_count;
    uint32_t production_count;
    const struct lang_production *grammar;
    /* The language code of an error no row of errors names, such as GQL's GQLSTATUS; may be null. */
    const char *(*status_code)(cn_status code);
};

/* The session and transaction actions of a statement, in its plan_sem.pad (GQL's program): begin a transaction
 * (LANG_TXN_READ_ONLY or LANG_TXN_READ_WRITE) before the body, end it (LANG_TXN_COMMIT or LANG_TXN_ROLLBACK) after,
 * change the session graph (to gql_set or back to the default), and the
 * graph instance the plan reads and writes. */
enum : uint8_t { LANG_TXN_READ_ONLY = 1, LANG_TXN_READ_WRITE };
enum : uint8_t { LANG_TXN_COMMIT = 1, LANG_TXN_ROLLBACK };
enum : uint8_t { LANG_SESSION_SET_GRAPH = 1, LANG_SESSION_RESET_GRAPH, LANG_SESSION_CLOSE };
struct lang_actions {
    uint8_t begin, end, session, pad[5];
    uint64_t graph;
};
static_assert(sizeof(struct lang_actions) == sizeof(((struct plan_sem *)nullptr)->pad));

/* Null when the language's front end is not built. Any thread. */
const struct lang_frontend *lang_frontend_find(cn_lang lang);

/* The compile's parts, for its front end only, valid during step. */
struct lang_scanner *lang_compile_scanner(struct lang_compile *comp);
struct lang_parser *lang_compile_parser(struct lang_compile *comp);
struct binder *lang_compile_binder(struct lang_compile *comp);
struct plan_arena *lang_compile_arena(struct lang_compile *comp);
void *lang_compile_state(struct lang_compile *comp); /* state_bytes, zeroed at open, kept across turns */
cn_status lang_compile_set_result(struct lang_compile *comp, plan_ref root, const struct plan_sem *sem);
void lang_compile_set_params(struct lang_compile *comp, plan_ref names); /* lang_compile_params' list */
/* Parameter values: ctx->param is set during an execute's compile and null at prepare. A front end that needs them,
 * such as GraphQL's variable coercion, calls lang_compile_defer when it is null and returns done: the compile ends
 * with no plan and lang_compile_deferred is true, and the api compiles again at the first execute. Prepare never fails
 * a valid statement for lack of values. */
void lang_compile_defer(struct lang_compile *comp);
bool lang_compile_deferred(const struct lang_compile *comp);
/* The statement's bound graph: the default graph's instance, instance 1 outside a transaction or without one. */
cn_status lang_bound_graph(struct lang_compile *comp, uint64_t *graph);
/* The row of (detail, func) in the statement language's table, else of (detail, ""), else null. */
const struct lang_error_map *lang_error_find(const struct lang_frontend *frontend, uint32_t detail, const char *func);

/* Parses a registration signature, ns.name(a :: INTEGER, b = 1 :: FLOAT?) :: STRING? or :: (out :: STRING?, ...),
 * into entry: its name, argument count and types, and for a procedure its outputs. The caller lends room for the
 * outputs in entry->outputs (n_outputs entries) and for the argument names in entry->args (argc_max entries, or
 * nullptr to drop them). The entry's strings point into the caller's text. Errors: CN_ERR_SYNTAX at the byte offset,
 * CN_ERR_ARGUMENT for an unknown type name. */
cn_status lang_signature_parse(const struct base_src *text, struct func_entry *entry, struct base_error *err);

/* Token kinds shared by every language. Punctuation kinds are the language's, from LANG_TOK_PUNCT; keyword tokens are
 * the language's, from LANG_TOK_KEYWORD. */
enum lang_tok : uint16_t {
    LANG_TOK_END = 1,     /* end of the text */
    LANG_TOK_NAME,        /* identifier that is no keyword */
    LANG_TOK_QUOTED_NAME, /* a name in backticks */
    LANG_TOK_INTEGER,
    LANG_TOK_FLOAT,
    LANG_TOK_STRING,
    LANG_TOK_PARAMETER,  /* the name after the sigil; offset and length include the sigil */
    LANG_TOK_VARIABLE,   /* SPARQL ?x or $x, sigil included */
    LANG_TOK_IRI,        /* <...>, brackets included */
    LANG_TOK_BLANK_LINE, /* LANG_SCAN_BLANK_LINE_END: a statement ends here */
    LANG_TOK_PUNCT = 32,
    LANG_TOK_KEYWORD = 256,
};

/* lang_token.flags: number forms, and LANG_TOKF_RESERVED on a reserved keyword. A suffix stays in the token. */
enum : uint16_t {
    LANG_NUM_HEX = 1,
    LANG_NUM_OCTAL = 2,
    LANG_NUM_FRACTION = 4,
    LANG_NUM_EXPONENT = 8,
    LANG_NUM_SUFFIX = 16,
    LANG_TOKF_RESERVED = 0x8000
};
/* lang_token.paren of a '(' under LANG_SCAN_PAREN_DECIDE. */
enum : uint8_t { LANG_PAREN_EXPRESSION = 1, LANG_PAREN_PATTERN = 2 };

/* 32 bytes: kind and flags, parenthesis decision and pad, byte offset, length, value reference. */
struct lang_token {
    uint16_t kind;
    uint16_t flags;
    uint8_t paren;
    uint8_t pad[3];
    uint64_t offset;
    uint64_t len;
    plan_ref value;
};
static_assert(sizeof(struct lang_token) == 32);

enum : uint32_t { LANG_WINDOW_BYTES = 4096 };

/* Reads the text through a window of LANG_WINDOW_BYTES; parenthesis decisions in a pc_array. Under
 * LANG_SCAN_ESCAPE_PREPASS the scanner reads a view of the text with \u and \U escapes replaced outside strings and
 * IRIs, and token positions are offsets in that view until lang_scan_raw_pos maps them back. */
struct lang_scanner {
    struct base_src text;
    struct base_src raw;
    const struct lang_scan_table *table;
    struct run_ctx *ctx;
    struct plan_arena *arena;
    plan_ref spans; /* prepass: the replaced escapes in text order */
    uint64_t span_count;
    uint8_t prepass_done;
    uint64_t pos;          /* the next byte to scan */
    uint64_t window_start; /* text offset of window[0] */
    uint32_t window_len;
    uint8_t parens_open; /* the decision array is open */
    uint8_t pad[3];
    uint64_t work;          /* bytes scanned since the last cancel check */
    uint64_t paren_next;    /* ordinal of the next '(' */
    uint64_t paren_decided; /* ordinals below this one are decided */
    struct pc_array parens;
    struct lang_text_resume {
        uint64_t token; /* the token's offset + 1; 0 when nothing is kept */
        uint64_t out;   /* decoded bytes before pos */
        uint64_t pos;
        uint64_t line, lead, indent, first, last; /* block strings */
        uint8_t content;
        uint8_t pad[7];
    } resume; /* where lang_token_text_at stopped, so pieces read in order cost their own length */
    uint8_t window[LANG_WINDOW_BYTES];
};

/* Errors: CN_ERR_SYNTAX at the byte offset (ctx->error position, phase compile, kind CN_DIAG_SYNTAX, detail one of
 * LANG_DETAIL_*), the text's read errors, CN_ERR_CANCELLED, and for the scan-ahead the pc errors. */
enum : uint32_t {
    LANG_DETAIL_INVALID_UTF8 = 1,
    LANG_DETAIL_UNEXPECTED_SYNTAX,
    LANG_DETAIL_INVALID_NUMBER_LITERAL,
    LANG_DETAIL_INVALID_UNICODE_LITERAL,
    LANG_DETAIL_INTEGER_OVERFLOW,
    LANG_DETAIL_FLOATING_POINT_OVERFLOW,
    LANG_DETAIL_UNDEFINED_VARIABLE,
    LANG_DETAIL_VARIABLE_ALREADY_BOUND,
    LANG_DETAIL_VARIABLE_TYPE_CONFLICT,
    /* Front ends number their own compile details from here. */
    LANG_DETAIL_FRONTEND = 32,
};

void lang_scan_open(struct lang_scanner *scan, struct run_ctx *ctx, struct plan_arena *arena,
                    const struct base_src *text, const struct lang_scan_table *table);
void lang_scan_close(struct lang_scanner *scan); /* safe zeroed */
cn_status lang_scan_next(struct lang_scanner *, struct lang_token *out);
/* For a front end's own term scanner: skips white space and comments from the scan position and returns the new one;
 * lang_scan_set_pos resumes scanning after a term the front end read itself. */
cn_status lang_scan_skip_space(struct lang_scanner *, uint64_t *pos);
void lang_scan_set_pos(struct lang_scanner *, uint64_t pos);
/* Reads [pos, pos + cap) of the text the scanner sees; *n bytes, fewer only at its end. */
cn_status lang_scan_read(struct lang_scanner *, uint64_t pos, uint8_t *dst, uint32_t cap, uint32_t *n);
/* The original text offset of a scanner position; the identity without the prepass. */
cn_status lang_scan_raw_pos(struct lang_scanner *, uint64_t pos, uint64_t *raw);

/* The content of a name, quoted name, parameter, variable, IRI or string token, quotes and sigil removed and escapes
 * resolved, folded under LANG_SCAN_NAMES_FOLD, read again from the text: the first cap bytes go to dst (may be nullptr
 * with cap 0), *len is the whole length. */
cn_status lang_token_text(struct lang_scanner *scan, const struct lang_token *token, uint8_t *dst, uint32_t cap,
                          uint64_t *len);
/* The same content from byte off: up to cap bytes to dst, *n of them, fewer only at its end. Reading a token in order,
 * piece after piece, costs the length read; any other order rescans from the token's start. */
cn_status lang_token_text_at(struct lang_scanner *scan, const struct lang_token *token, uint64_t off, uint8_t *dst,
                             uint32_t cap, uint32_t *n);

/* Syntax nodes: 40 bytes, children as an arena list of references. Front ends add their own kinds from
 * LANG_AST_FRONTEND. */
enum lang_ast_kind : uint16_t {
    LANG_AST_LITERAL = 1, /* a number, string or keyword literal token */
    LANG_AST_PARAMETER,
    LANG_AST_VARIABLE,
    LANG_AST_UNARY,    /* op: the operator's token; one child; flags LANG_AST_POSTFIX for a postfix operator */
    LANG_AST_BINARY,   /* op as above; two children */
    LANG_AST_CHAIN,    /* a flat chain: operand, OPERATOR, operand, OPERATOR, operand ... */
    LANG_AST_OPERATOR, /* op: the operator's token, inside a chain */
    LANG_AST_PROPERTY, /* children: the map, then the key name */
    LANG_AST_INDEX,    /* children: the list, then the index */
    LANG_AST_SLICE,    /* children: the list, from (or 0), to (or 0) */
    LANG_AST_CALL,     /* children: the arguments; the name's token in [offset, offset + len) */
    LANG_AST_LIST,
    LANG_AST_MAP,  /* children: key name, value, key name, value ... */
    LANG_AST_NAME, /* a map key or property name */
    LANG_AST_FRONTEND = 64,
};
enum : uint32_t { LANG_AST_POSTFIX = 1 };

struct lang_ast {
    uint16_t kind;
    uint16_t op;
    uint32_t flags;
    uint64_t offset;
    uint64_t len;
    plan_ref children;
    uint64_t token; /* the token kind and flags of a leaf, as kind << 16 | flags */
};
static_assert(sizeof(struct lang_ast) == 40);

/* A parser over a scanner: one token of lookahead; the expression loop's stacks in the arena, kept across turns. */
struct lang_parser {
    struct lang_scanner *scanner;
    struct plan_arena *arena;
    struct lang_token look;
    bool primed;
    uint8_t state; /* the expression loop's position; 0 when no expression is open */
    uint8_t stacks_open;
    uint8_t pad;
    uint32_t budget; /* loop steps left in this turn, set by the caller; 0 never yields */
    uint64_t groups; /* grouping parentheses open since the innermost frame */
    struct pc_stack operands;
    struct pc_stack ops;
};

/* What a hook did: LEAF, ast is a whole operand; OPEN, ast is a node whose items the loop parses next (each item
 * becomes a child, then the item hook runs); NONE, the hook does not take this token. */
enum : uint8_t { LANG_EXPR_NONE = 0, LANG_EXPR_LEAF, LANG_EXPR_OPEN, LANG_EXPR_SEPARATOR };
struct lang_expr_action {
    uint8_t step;
    uint8_t pad[7];
    plan_ref ast;
};

/* A front end's own expression forms. The loop owns every stack, so a hook never parses a nested expression itself:
 * it returns OPEN and the loop parses the items. Any hook may be null. */
struct lang_expr_hooks {
    void *ctx;
    /* At an operand position, before the shared forms (literals, parameters, names, a parenthesized expression). */
    cn_status (*operand)(struct lang_parser *, void *ctx, struct lang_expr_action *out);
    /* A postfix form, or SEPARATOR to end an item at frame level only, outside grouping parentheses. */
    cn_status (*postfix)(struct lang_parser *, void *ctx, plan_ref operand, struct lang_expr_action *out);
    /* After each item of an open node: consume a separator and return OPEN for the next item, or the closer and
     * return LEAF; NONE is a syntax error at the current token. */
    cn_status (*item)(struct lang_parser *, void *ctx, plan_ref node, struct lang_expr_action *out);
};

void lang_parser_open(struct lang_parser *parser, struct lang_scanner *scan, struct plan_arena *arena);
void lang_parser_close(struct lang_parser *parser); /* safe zeroed */
/* The lookahead token, scanned on first use. */
cn_status lang_parser_peek(struct lang_parser *parser, const struct lang_token **out);
cn_status lang_parser_advance(struct lang_parser *parser);
/* A syntax error at the lookahead token, which is the offending name, with the keywords close to it as suggestions. */
cn_status lang_parser_error(struct lang_parser *parser, const char *message);
/* Offers the keywords of table within the binder's edit distance of wrong as the error's suggestions. */
void lang_suggest_keywords(struct base_error *error, const struct lang_scan_table *table, const uint8_t *wrong,
                           uint64_t len);
/* The same for the scalar and aggregate functions of lang in the registry. */
void lang_suggest_functions(struct base_error *error, const struct exec_funcs *funcs, uint32_t lang,
                            const uint8_t *wrong, uint64_t len);
cn_status lang_ast_new(struct lang_parser *parser, uint16_t kind, uint16_t oper, const struct lang_token *token,
                       plan_ref *out);
cn_status lang_ast_child_add(struct lang_parser *parser, plan_ref node, plan_ref child); /* child may be 0 */

/* One expression by precedence climbing over ops, with no recursion and no depth limit. The operand hook runs first
 * at every operand position; the postfix hook first at every operator position, then ops of arity 2 and 3. The
 * expression ends before the first token that continues nothing; that token is not consumed. Every hook may consume
 * any number of tokens. LANG_YIELD when budget runs out: call again with the same arguments to resume; a hook that
 * returned is never called again for the same step. Hooks never call lang_expr_parse. */
/* For a postfix hook whose form binds looser than some operators: reduces the pending operators of precedence above
 * prec down to the nearest group or frame, and gives the operand the form then applies to. */
cn_status lang_expr_reduce_above(struct lang_parser *parser, uint8_t prec, plan_ref *operand);
cn_status lang_expr_parse(struct lang_parser *, const struct lang_optable *, const struct lang_expr_hooks *,
                          plan_ref *ast_out);

/* A name is inline bytes up to 1,000 bytes, else a temp large value; both are compared by streaming. */
struct lang_name {
    uint64_t len;
    uint8_t is_lob;
    union {
        plan_ref inline_bytes;
        lob_loc lob;
    } u;
}; /* lob_loc of 05-tree.md: temp file slot and lease */

enum : uint8_t {
    BIND_KIND_NODE = 1,
    BIND_KIND_RELATIONSHIP,
    BIND_KIND_PATH,
    BIND_KIND_VALUE,
    BIND_KIND_GRAPH,
    BIND_KIND_PROCEDURE_OUTPUT,
    BIND_KIND_ANY = 255, /* want_kind for a use that takes any bound kind */
};

/* What bind_resolve found: the scope entry, whether the name was already bound, and the entry's fields. */
struct bind_sym {
    plan_ref entry;
    plan_ref name;
    uint8_t kind;
    bool bound;
    bool nullable;
    uint8_t pad[5];
    uint64_t declared_at;
};

/* The scope table: entries in arena pages, found through a hashed index; positions are byte offsets. */
struct binder {
    struct plan_arena *arena;
    struct run_ctx *ctx;
    struct pc_array index;  /* open addressing: entry references by SipHash slot */
    struct pc_stack scopes; /* entry count at each push */
    uint8_t key[16];
    uint64_t entries;               /* entries pushed and not popped */
    uint64_t capacity;              /* index slots, a power of two */
    uint64_t occupied;              /* index slots in use, tombstones included */
    plan_ref top;                   /* the newest entry */
    uint64_t clause;                /* the declared-at clause of new entries */
    const struct exec_funcs *funcs; /* set by lang_compile_open, or by the caller of bind_open */
    struct exec_lobs *lobs;         /* counts the temp large values of long names; set by lang_compile_open */
};

cn_status bind_open(struct binder *binder, struct plan_arena *arena, struct run_ctx *ctx, const uint8_t key[16]);
void bind_close(struct binder *binder);
/* A name record of len bytes: in the arena up to 1,000 bytes, else a temp large value counted in binder->lobs. */
cn_status bind_name_new(struct binder *binder, const uint8_t *bytes, uint64_t len, plan_ref *out);
/* The same for the bytes a source reads, of any length. */
cn_status bind_name_src(struct binder *binder, const struct base_src *src, plan_ref *out);
/* A temp large value holding a name's LEB128 length, then its bytes read from src, counted in lobs so a plan holding
 * it is not kept past its execution: the large form of a name record. */
cn_status lang_name_lob(struct exec_lobs *lobs, struct run_ctx *ctx, const struct base_src *src, lob_loc *loc);
cn_status lang_decimal_bytes(struct exec_lobs *lobs, struct run_ctx *ctx, const struct base_src *src,
                             uint8_t bytes[FMT_INLINE_VALUE_MAX], uint32_t *n, lob_loc *loc);
/* The same for a value of tag STRING or IRI. */
cn_status lang_text_lob(struct exec_lobs *lobs, struct run_ctx *ctx, uint8_t tag, const struct base_src *src,
                        lob_loc *loc);
/* A string or IRI constant whose text passes this many bytes is a temp large value: with its tag and length its
 * encoding could pass FMT_INLINE_VALUE_MAX. */
enum : uint32_t { LANG_TEXT_INLINE_MAX = FMT_INLINE_VALUE_MAX - 16 };
/* Name records compared by their bytes, whatever their length. */
cn_status bind_name_equal(struct binder *binder, plan_ref lhs, plan_ref rhs, bool *equal);
cn_status bind_name_compare(struct binder *binder, plan_ref lhs, plan_ref rhs, int *order);
/* Whether two of the first n name records of list are equal, by hashing: a projection of any width is checked in time
 * linear in its names. */
cn_status bind_names_repeat(struct binder *binder, plan_ref list, uint64_t n, bool *repeat);
/* A hashed index over a list of distinct name records, so a statement with any number of names finds each in constant
 * time. Zeroed means empty; closed by its owner. */
struct bind_name_index {
    struct pc_array slots; /* a list index plus one per slot; zero is empty */
    uint64_t capacity;     /* a power of two, at least twice the list */
    bool open;
};
/* *at is name's index in *list, appended at the end when no equal record is there. */
cn_status bind_name_index_find(struct binder *binder, struct bind_name_index *index, plan_ref *list, plan_ref name,
                               uint64_t *at);
void bind_name_index_close(struct bind_name_index *index);
/* min(cap, len - off) bytes of a name record from off; CN_ERR_ARGUMENT past its end. */
cn_status bind_name_read(struct binder *binder, plan_ref record, uint64_t off, uint8_t *dst, uint32_t cap,
                         uint32_t *n);

cn_status bind_scope_push(struct binder *), bind_scope_pop(struct binder *);
/* The innermost entry of name; bound false when none. CN_ERR_SEMANTIC with LANG_DETAIL_VARIABLE_TYPE_CONFLICT when
 * it is bound with a kind other than want_kind. name.u.inline_bytes is the arena object of its bytes. */
cn_status bind_resolve(struct binder *, const struct lang_name *name, uint8_t want_kind, struct bind_sym *out);
/* Declares name in the innermost scope; CN_ERR_SEMANTIC with LANG_DETAIL_VARIABLE_ALREADY_BOUND when it is bound
 * there with another kind. */
cn_status bind_declare(struct binder *, plan_ref name, uint8_t kind, struct bind_sym *out);
/* The registry entry of name for lang and argc, and its id for plan_expr CALL arg and plan_agg_item func.
 * CN_ERR_NOT_FOUND, with no error written, when none matches: the front end reports it in its own terms. */
cn_status bind_func_lookup(struct binder *, cn_lang, const struct lang_name *name, uint32_t argc,
                           const struct func_entry **out, uint32_t *id);
/* The node of an operator procedure (FUNC_PROCEDURE_OPERATOR, such as db.analyze or an algorithm) of registry id func:
 * its params a plan_procedure_call of func, args, yields and graph, and its effects its operator's declared ones plus
 * (GRAPH, graph), written when the operator or the procedure writes, else read. exec takes a node's effects from the
 * node only. */
cn_status bind_procedure_node(struct binder *, const struct func_entry *entry, uint32_t func, plan_ref args,
                              plan_ref yields, uint64_t graph, plan_ref *out);
cn_status bind_error(struct binder *, uint32_t code, uint32_t detail, uint8_t kind, uint64_t pos,
                     const struct lang_name *name); /* name may be null; a non-null name arms the suggestion pass, which
                                                       runs in the following turns */

/* Fills plan_node.columns of every node of the plan at root that has none, from its children and its operator's output
 * (12-plan.md); lang_compile runs it after lowering, for every front end. CN_ERR_INTERNAL for an operator only the
 * optimizer or io makes, CN_ERR_UNSUPPORTED past 65,535 columns in one row. */
cn_status lang_columns(struct plan_arena *, struct run_ctx *, plan_ref root);
/* Rewrites every Union with PLAN_NODE_DISTINCT, and every ConstructGraph, under root into a Distinct over a copy of
 * itself (lang_rewrite.c); lang_compile runs it after lowering, before the Eager pass, for every front end. */
cn_status lang_distinct_unions(struct plan_arena *, struct run_ctx *, plan_ref root);

/* The int64 a number token holds, with negative when a unary minus applies to it directly. CN_ERR_SYNTAX with
 * LANG_DETAIL_INTEGER_OVERFLOW beyond the int64 range, at the token. */
cn_status bind_integer(struct lang_scanner *scan, const struct lang_token *token, bool negative, int64_t *out);

struct lang_digits {
    struct lang_scanner *scanner;
    uint64_t offset;
    uint64_t len; /* the token's bytes before the suffix */
    bool negative;
};
cn_status bind_digits(struct lang_scanner *scan, const struct lang_token *token, bool negative,
                      struct lang_digits *text, struct base_src *out);

/* One statement's compile, in the compile window the caller holds; its fields belong to lang. ctx->arena is open. */
enum : uint32_t { LANG_TURN_STEPS = 4096 };
struct lang_compile {
    const struct lang_frontend *frontend;
    struct exec_ctx *ctx;
    const struct lang_param_types *params;
    struct base_src text;
    plan_ref result;
    plan_ref param_names;
    uint32_t flags;
    uint8_t done;
    uint8_t deferred;
    uint8_t pad[2];
    /* CN_STMT_GRAPHQL_OPERATION, or empty: zeroed by lang_compile_open; the api sets it after the open and again at
     * every resume, since it points into the caller's statement options. */
    cn_slice graphql_operation;
    /* GQL's session graph name, or empty for the default graph: the api sets it after the open; the connection holds
     * the bytes while the statement runs. */
    struct base_src gql_graph;
    struct lang_token gql_set;
    struct binder binder;
    struct lang_parser parser;
    struct lang_scanner scanner;
    alignas(16) uint8_t state[LANG_FRONTEND_STATE_MAX];
};

#endif
