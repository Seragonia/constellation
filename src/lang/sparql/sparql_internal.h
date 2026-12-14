/* The SPARQL front end inside: the term scanner, the LL(1) parse into syntax nodes (one per named production, and a
 * LANG_AST_LITERAL leaf per token with its terminal in token >> 16), and the static checks. */
#ifndef CN_SPARQL_INTERNAL_H
#define CN_SPARQL_INTERNAL_H

#include "grammar.h"

struct exec_lobs;

enum : uint32_t { SPARQL_TURN_TOKENS = 256, SPARQL_TURN_NODES = 1024, SPARQL_READ_BYTES = 64 };

/* Reads code points of the scanner's view of the text (escapes already replaced) through a small window. */
struct sparql_reader {
    struct lang_scanner *scanner;
    uint64_t start; /* view offset of bytes[0] */
    uint32_t len;
    uint32_t pad;
    uint8_t bytes[SPARQL_READ_BYTES];
};

/* The code point at pos and its *n bytes; *n is 0 past the end. Ill-formed UTF-8 is a syntax error. */
[[nodiscard]] cn_status sparql_read_cp(struct sparql_reader *reader, uint64_t pos, uint32_t *code_point, uint32_t *n);

/* One parse frame: a grammar symbol to expand or match, or a close marker that restores the parent node. */
struct sparql_frame {
    uint16_t symbol;
    uint16_t pad;
    uint32_t pad2;
    plan_ref node; /* close marker: the parent to restore */
};
enum : uint16_t { SPARQL_CLOSE = UINT16_MAX };

struct sparql_parse {
    struct lang_scanner *scanner;
    struct plan_arena *arena;
    struct run_ctx *ctx;
    struct sparql_reader reader;
    struct pc_stack frames;
    bool frames_open;
    bool started;
    bool have_look;
    uint8_t pad[5];
    struct lang_token look;
    plan_ref parent; /* the open node children go to */
    plan_ref root;
    uint64_t last_end; /* end of the last token matched */
};

/* The parse state lives in the front end's state bytes; its stack is an arena pc_stack. */
void sparql_parse_open(struct sparql_parse *parse, struct lang_scanner *scanner, struct plan_arena *arena);
/* One bounded turn: LANG_YIELD after SPARQL_TURN_TOKENS tokens, CN_OK with parse->root set at the end. */
[[nodiscard]] cn_status sparql_parse_step(struct sparql_parse *parse);
void sparql_parse_close(struct sparql_parse *parse);

/* The next token: SPARQL terms here, everything else from lang_scan_next. */
[[nodiscard]] cn_status sparql_scan_next(struct sparql_parse *parse, struct lang_token *out);

/* An error of code at the view position pos, mapped to the raw text, phase compile, diagnostics kind. */
cn_status sparql_error(struct lang_scanner *scanner, cn_status code, uint32_t detail, uint8_t diag, uint64_t pos,
                       const char *message);
/* A syntax error at pos: sparql_error with CN_ERR_SYNTAX and CN_DIAG_SYNTAX. */
cn_status sparql_syntax_error(struct lang_scanner *scanner, uint32_t detail, uint64_t pos, const char *message);

/* A symbol: a variable, blank node label or prefix, with its name bytes after the record; a name above SPARQL_NAME_MAX
 * is a temp large value instead, and the record holds its lob_loc after it. */
/* SPARQL_SYM_BNODE: the columns of a BNODE(string) site. */
enum : uint8_t { SPARQL_SYM_VAR = 1, SPARQL_SYM_LABEL, SPARQL_SYM_PREFIX, SPARQL_SYM_BNODE, SPARQL_SYM_TEMPLATE_LABEL };
enum : uint32_t { SPARQL_NAME_MAX = 1000 };
struct sparql_sym {
    uint64_t hash;
    uint64_t len;
    uint8_t space;
    uint8_t is_lob;
    uint8_t pad[6];
    uint64_t last;  /* variable: see the scope log */
    uint64_t scope; /* label: owning pattern, prefix: 1 once declared, variable: last VALUES block */
    uint64_t group; /* variable: serial of the last SELECT that groups by it */
    uint64_t proj;  /* variable: serial of the last SELECT that projects it */
    plan_ref value; /* prefix: its namespace IRI record */
    uint64_t iri_at, iri_len; /* prefix: where its declared IRI's text is, for the check's function lookup */
};

/* The scope log: one entry per variable occurrence that binds, undone back to a mark when a scope ends. A variable's
 * last is 1 + the position of its newest entry, so "in scope since mark m" is last > m. */
struct sparql_log_entry {
    plan_ref sym;
    uint64_t prev;
};

struct sparql_syms {
    struct plan_arena *arena;
    struct run_ctx *ctx;
    struct exec_lobs *lobs; /* counts the temp large values of names above SPARQL_NAME_MAX; set after open */
    struct pc_array slots;  /* symbol references by hash, open addressing */
    struct pc_array log;
    uint64_t capacity;
    uint64_t used;
    uint64_t log_len;
    uint8_t key[16];
    bool slots_open, log_open;
    uint8_t pad[6];
};

[[nodiscard]] cn_status sparql_syms_open(struct sparql_syms *syms, struct plan_arena *arena, struct run_ctx *ctx,
                                         const uint8_t key[16]);
void sparql_syms_close(struct sparql_syms *syms);
/* The symbol of (space, name), created on first use. */
[[nodiscard]] cn_status sparql_sym_get(struct sparql_syms *syms, uint8_t space, const uint8_t *name, uint32_t len,
                                       plan_ref *out);
/* The same for a name read in pieces, of any length; a name above SPARQL_NAME_MAX needs syms->lobs. */
[[nodiscard]] cn_status sparql_sym_get_src(struct sparql_syms *syms, uint8_t space, const struct base_src *name,
                                           plan_ref *out);
/* min(cap, len - off) bytes of a symbol's name from off; CN_ERR_ARGUMENT past its end. */
[[nodiscard]] cn_status sparql_sym_read(struct sparql_syms *syms, plan_ref sym, uint64_t off, uint8_t *dst,
                                        uint32_t cap, uint32_t *n);
[[nodiscard]] cn_status sparql_var_add(struct sparql_syms *syms, plan_ref var);
[[nodiscard]] cn_status sparql_var_truncate(struct sparql_syms *syms, uint64_t mark);

/* A name's bytes read in pieces: the first len bytes of a token's text in the scanner, or the len bytes of a symbol's
 * name. Each returned source points at its descriptor, which must outlive it. */
struct sparql_text {
    struct lang_scanner *scanner;
    uint64_t offset;
};
struct sparql_sym_text {
    struct sparql_syms *syms;
    plan_ref sym;
};
struct base_src sparql_text_src(struct sparql_text *text, uint64_t len);
struct base_src sparql_sym_src(struct sparql_sym_text *text, uint64_t len);
/* Shortens name to the bytes before its first ':', the prefix of a prefixed name; a name without one is kept whole. */
[[nodiscard]] cn_status sparql_trim_prefix(struct base_src *name);

/* Compile errors of the static checks, CN_ERR_SEMANTIC unless noted. */
enum : uint32_t {
    SPARQL_DETAIL_UNKNOWN_PREFIX = LANG_DETAIL_FRONTEND,
    SPARQL_DETAIL_LABEL_SCOPE,     /* a blank node label in two basic graph patterns or update operations */
    SPARQL_DETAIL_NOT_GROUPED,     /* a projected variable outside the grouping */
    SPARQL_DETAIL_AGGREGATE_PLACE, /* an aggregate outside SELECT, HAVING and ORDER BY, or inside another */
    SPARQL_DETAIL_VALUES_WIDTH,
    SPARQL_DETAIL_DATA_VARIABLE,  /* a variable in INSERT DATA or DELETE DATA */
    SPARQL_DETAIL_DELETE_BLANK,   /* a blank node in a DELETE pattern or DELETE DATA */
    SPARQL_DETAIL_ALIAS_IN_SCOPE, /* a BIND or SELECT alias over a variable already in scope */
};

/* One node of the check walk; flags and the two scopes pass from a node to its children. */
struct sparql_check_frame {
    plan_ref node;
    plan_ref children;
    uint64_t next, count;
    uint64_t mark;        /* scope log length on entry */
    uint64_t group_mark;  /* the scope log length where the innermost group began */
    uint64_t label_scope; /* the pattern blank node labels belong to */
    uint64_t aux;         /* a group: the scope of its current basic graph pattern; a subquery: 1 for SELECT * */
    uint16_t kind;
    uint16_t flags;
    uint32_t pad;
};

/* The static checks of SPARQL 1.1 (BIND and SELECT alias scope, grouping, aggregate places, VALUES widths, blank node
 * label scopes, data without variables, deletes without blank nodes, declared prefixes) over a parsed request. */
struct sparql_check {
    struct sparql_parse *parse;
    struct sparql_syms *syms;
    struct binder *binder;
    plan_ref prefix; /* the prefix of the PrefixDecl being checked */
    struct pc_stack frames;
    struct pc_stack scratch; /* the walks inside a SELECT clause */
    struct sparql_check_frame cur;
    uint64_t scopes, serial;
    plan_ref select_query, request_values; /* the top-level SELECT and the request's trailing VALUES */
    bool frames_open, scratch_open, started;
    uint8_t pad[5];
    uint8_t name[SPARQL_NAME_MAX + 8];
};

void sparql_check_open(struct sparql_check *check, struct sparql_parse *parse, struct sparql_syms *syms,
                       struct binder *binder);
/* One bounded turn: LANG_YIELD after SPARQL_TURN_NODES nodes, CN_OK when the whole tree passed. */
[[nodiscard]] cn_status sparql_check_step(struct sparql_check *check);
void sparql_check_close(struct sparql_check *check);

/* Character classes of the SPARQL 1.1 grammar (19.8 [164] to [166]). */
bool sparql_is_pn_chars_base(uint32_t code_point);
bool sparql_is_pn_chars(uint32_t code_point); /* PN_CHARS: PN_CHARS_U, '-', digits and the combining marks */

/* The core scanner's table for SPARQL: IRIs, strings, variables, punctuation, '#' comments, the escape prepass. */
#define SPARQL_SCAN_TABLE                                                                                              \
    {.keywords = nullptr,                                                                                              \
     .keyword_count = 0,                                                                                               \
     .flags = LANG_SCAN_ESCAPE_PREPASS | LANG_SCAN_IRI_MODE | LANG_SCAN_COMMENT_HASH | LANG_SCAN_QUOTE_SINGLE |        \
              LANG_SCAN_QUOTE_DOUBLE | LANG_SCAN_QUOTE_TRIPLE | LANG_SCAN_VAR_QUESTION | LANG_SCAN_SPACE_PLAIN |       \
              LANG_SCAN_NO_DOUBLED_QUOTE,                                                                              \
     .puncts = sparql_puncts,                                                                                          \
     .punct_count = SPARQL_PUNCT_COUNT,                                                                                \
     .ident_class = LANG_IDENT_SPARQL_PN}
extern const struct lang_scan_table sparql_scan_table;

#endif
