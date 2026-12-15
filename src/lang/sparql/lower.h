/* The SPARQL lowering: a checked syntax tree into the plan algebra. A post-order walk leaves one item per child on an
 * item stack; each production's exit combines its children's items into its own. Variables stay symbols until an
 * expression is placed over a plan, where they become that plan's columns. */
#ifndef CN_SPARQL_LOWER_H
#define CN_SPARQL_LOWER_H

#include "sparql_internal.h"
#include "val.h"

enum : uint32_t {
    SPARQL_COLS_NONE = UINT32_MAX,
};

/* What an item holds. */
enum sparql_item_what : uint8_t {
    ITEM_NONE = 0,
    ITEM_TOKEN,   /* kind: the terminal; c: the length */
    ITEM_TERM,    /* a: a sparql_term */
    ITEM_EXPR,    /* a: an unplaced expression */
    ITEM_LIST,    /* a: a list of references, n entries */
    ITEM_TRIPLES, /* a: a list of sparql_triple */
    ITEM_PATH,    /* a: a sparql_path */
    ITEM_PATTERN, /* a: the plan, b: its column symbols, n columns, c: the group's filters not placed yet */
    ITEM_QUERY,   /* a: a sparql_query */
    ITEM_OPS,     /* a: a list of update operation plans */
};

/* item.flags */
enum : uint8_t {
    ITEM_DISTINCT = 1,
    ITEM_STAR = 2,
    ITEM_SIGNED = 4,
    ITEM_REDUCED = 8,
    ITEM_DESC = 16,
    ITEM_SILENT = 32,
    ITEM_UNIT = 64, /* a pattern: the one-row, no-column start of a group */
};

/* In a pattern's column symbols, bit 0 marks a column that may be unbound; symbols are 8-aligned references. */
enum : uint64_t { SPARQL_MAYBE = 1 };

struct sparql_item {
    uint8_t what;
    uint8_t flags;
    uint16_t kind; /* the production, or for a token its terminal */
    uint32_t n;
    uint64_t offset;
    plan_ref a, b, c;
};

/* A term: a variable or blank node (sym), or a constant expression (an IRI with its bytes, a literal). extra lists
 * the triples a blank node property list or collection brings. The text of an IRI or string is an arena object up to
 * LANG_TEXT_INLINE_MAX bytes, else (is_lob) a temp large value whose lob_loc the object holds. */
enum : uint8_t { TERM_VAR = 1, TERM_LABEL, TERM_CONST, TERM_IRI };
struct sparql_term {
    uint8_t kind;
    uint8_t is_lob;
    uint8_t pad[6];
    uint64_t len; /* IRI and string bytes */
    plan_ref sym;
    plan_ref expr;
    plan_ref bytes; /* IRI and string content */
    plan_ref extra;
};

/* A path: a predicate (term), a negated set (list of terms, inverse ones flagged by path records of op PATH_INV), a
 * sequence or alternative of a list, an inverse or a repetition of a. */
enum : uint8_t { PATH_TERM = 1, PATH_SEQ, PATH_ALT, PATH_INV, PATH_MOD, PATH_NEG };
struct sparql_path {
    uint8_t op;
    uint8_t mod; /* '?', '*' or '+' */
    uint8_t pad[6];
    plan_ref a;    /* PATH_TERM: the term; PATH_INV and PATH_MOD: the path */
    plan_ref list; /* PATH_SEQ, PATH_ALT, PATH_NEG */
};

/* A triple or quad pattern; g is 0 for the active graph. */
struct sparql_triple {
    plan_ref s, path, o, g;
};

/* A query form waiting for the request's trailing VALUES. */
struct sparql_query {
    uint16_t form; /* the QueryForm production's child */
    uint8_t flags;
    uint8_t pad[5];
    struct sparql_item where;
    plan_ref select;   /* SELECT: list of sparql_select_item; DESCRIBE: list of terms */
    plan_ref modifier; /* a sparql_modifier, or 0 */
    plan_ref templ;    /* CONSTRUCT: list of sparql_triple */
};

struct sparql_select_item {
    plan_ref sym;
    plan_ref expr; /* 0 for a plain variable */
};

struct sparql_modifier {
    plan_ref group;        /* list of sparql_select_item: the key and its variable, if any */
    plan_ref having;       /* list of expressions */
    plan_ref order;        /* list of sparql_select_item with sym 1 for descending */
    int64_t limit, offset; /* -1 when absent */
};

/* An aggregate inside an expression, kept as a pending column until the query's grouping places it. */
struct sparql_agg {
    uint8_t distinct;
    uint8_t pad[3];
    uint32_t col;       /* the aggregate's output column once placed; SPARQL_COLS_NONE before */
    plan_ref name;      /* the function name record */
    plan_ref args;      /* list of expressions */
    plan_ref separator; /* GROUP_CONCAT: a string constant expression, or 0 */
};

/* plan_expr.flags of expressions not placed yet: a variable (arg: its symbol), an aggregate (arg: its sparql_agg), an
 * EXISTS (arg: the pattern item record). */
/* The lowering's markers, in the plan_expr.flags bits plan.h leaves to front ends; placing an expression clears them.
 */
enum : uint16_t { EXPR_VAR = 0x100, EXPR_AGG = 0x200, EXPR_EXISTS = 0x400, EXPR_BNODE = 0x800 };
static_assert(((EXPR_VAR | EXPR_AGG | EXPR_EXISTS | EXPR_BNODE) & ~PLAN_EXPR_FLAGS_FRONTEND) == 0);

struct sparql_lower_frame {
    plan_ref node;
    plan_ref children;
    uint64_t next, count;
    uint64_t base;  /* item stack height on entry */
    plan_ref graph; /* the active graph's sparql_term, 0 for the default graph */
    uint16_t kind;
    bool splice; /* a right-recursive repeat of its parent: its children's items stay for the parent to combine */
    uint8_t pad[5];
};

struct exec_lobs;

struct sparql_lower {
    struct sparql_parse *parse;
    struct sparql_syms *syms;
    struct binder *binder;  /* function lookups; nullptr refuses every function */
    struct exec_lobs *lobs; /* the statement's temp large values, which hold literals above one arena object */
    struct plan_arena *arena;
    struct pc_stack frames;
    struct pc_stack scratch;
    struct pc_array items;
    uint64_t n_items;
    struct sparql_lower_frame cur;
    plan_ref base;             /* the BASE IRI's sparql_term, or 0 */
    plan_ref from, from_named; /* the dataset: lists of IRI expressions, 0 for the store's */
    plan_ref with;             /* WITH: the IRI term of the update's default graph */
    uint64_t graph;            /* the statement's bound graph, read or written by each Scan, PathSearch, UpdateQuads */
    uint64_t hidden;           /* names given to anonymous blank nodes and path joints */
    uint64_t scans;            /* quad scans lowered so far */
    plan_ref root;             /* the plan, once lowered */
    uint8_t result_kind;       /* PLAN_RESULT_BAG, or SET for CONSTRUCT and DESCRIBE */
    bool frames_open, scratch_open, items_open, started;
    uint8_t pad[3];
    uint8_t text[SPARQL_NAME_MAX + 24];
};

void sparql_lower_open(struct sparql_lower *lower, struct sparql_parse *parse, struct sparql_syms *syms,
                       struct binder *binder, struct exec_lobs *lobs, uint64_t graph);
/* One bounded turn: LANG_YIELD after SPARQL_TURN_NODES nodes, CN_OK with l->root the plan. */
[[nodiscard]] cn_status sparql_lower_step(struct sparql_lower *lower);
void sparql_lower_close(struct sparql_lower *lower);

/* Arena records, lists and plan nodes. */
[[nodiscard]] cn_status sparql_rec_new(struct sparql_lower *lower, const void *rec, uint32_t bytes, plan_ref *out);
[[nodiscard]] cn_status sparql_rec_read(struct sparql_lower *lower, plan_ref ref, void *rec, uint32_t bytes);
[[nodiscard]] cn_status sparql_rec_write(struct sparql_lower *lower, plan_ref ref, const void *rec, uint32_t bytes);
[[nodiscard]] cn_status sparql_list_get(struct sparql_lower *lower, plan_ref list, uint64_t index, plan_ref *out);
[[nodiscard]] cn_status sparql_list_count(struct sparql_lower *lower, plan_ref list, uint64_t *out);
[[nodiscard]] cn_status sparql_node(struct sparql_lower *lower, uint16_t oper, plan_ref input, const void *params,
                                    uint32_t bytes, plan_ref *out);
[[nodiscard]] cn_status sparql_node_flags(struct sparql_lower *lower, plan_ref ref, uint8_t flags, uint8_t join_kind);
[[nodiscard]] cn_status sparql_expr(struct sparql_lower *lower, uint8_t kind, uint8_t oper, uint64_t arg, uint64_t aux,
                                    plan_ref *out);
[[nodiscard]] cn_status sparql_expr_child(struct sparql_lower *lower, plan_ref parent, plan_ref child);
[[nodiscard]] cn_status sparql_expr_read(struct sparql_lower *lower, plan_ref ref, struct plan_expr *out);
[[nodiscard]] cn_status sparql_expr_write(struct sparql_lower *lower, plan_ref ref, const struct plan_expr *source);
/* A copy of an expression tree, so one tree can be placed over two plans. */
[[nodiscard]] cn_status sparql_expr_copy(struct sparql_lower *lower, plan_ref expr, plan_ref *out);

/* Items. */
[[nodiscard]] cn_status sparql_item_get(struct sparql_lower *lower, uint64_t index, struct sparql_item *out);
[[nodiscard]] cn_status sparql_item_push(struct sparql_lower *lower, const struct sparql_item *item);

/* Errors at a source position. */
cn_status sparql_fail(struct sparql_lower *lower, cn_status code, uint32_t detail, uint64_t pos, const char *message);
cn_status sparql_unsupported(struct sparql_lower *lower, uint64_t pos, const char *message);

/* Terms and constants (term.c). */
[[nodiscard]] cn_status sparql_const(struct sparql_lower *lower, const val_ref *value, plan_ref *out);
[[nodiscard]] cn_status sparql_iri_term(struct sparql_lower *lower, const uint8_t *iri, uint32_t len, plan_ref *out);
[[nodiscard]] cn_status sparql_call_ref(struct sparql_lower *lower, uint64_t pos, plan_ref name, uint32_t len,
                                        plan_ref args, plan_ref *out);
/* Whether the registry's function of name and argc is an aggregate (a host aggregate called by its IRI). */
[[nodiscard]] cn_status sparql_is_aggregate(struct sparql_lower *lower, plan_ref name, uint32_t len, uint64_t argc,
                                            bool *out);
[[nodiscard]] cn_status sparql_name(struct sparql_lower *lower, const uint8_t *bytes, uint32_t len, plan_ref *out);
/* The same for the bytes a source reads, of any length. */
[[nodiscard]] cn_status sparql_name_src(struct sparql_lower *lower, const struct base_src *src, plan_ref *out);
[[nodiscard]] cn_status sparql_call(struct sparql_lower *lower, uint64_t pos, const char *name, uint32_t len,
                                    plan_ref args, plan_ref *out);
[[nodiscard]] cn_status sparql_hidden_term(struct sparql_lower *lower, plan_ref *out);
/* A blank node column read, not placed yet: placing it adds the column below the operator. */
[[nodiscard]] cn_status sparql_bnode_expr(struct sparql_lower *lower, plan_ref key, plan_ref *out);
[[nodiscard]] cn_status sparql_template_key(struct sparql_lower *lower, plan_ref label, plan_ref *key);
/* A variable's expression, not placed yet. */
[[nodiscard]] cn_status sparql_var_expr(struct sparql_lower *lower, plan_ref sym, plan_ref *out);
/* A term's expression: a constant, a variable not placed yet, or in a template a blank node made per solution. */
[[nodiscard]] cn_status sparql_term_expr(struct sparql_lower *lower, plan_ref ref, bool templ, plan_ref *out);
/* The exit of a term production: Iri, String, RDFLiteral, NumericLiteral, SignedNumber, BooleanLiteral, BlankNode,
 * Var, the prologue's declarations. */
[[nodiscard]] cn_status sparql_term_exit(struct sparql_lower *lower, uint16_t kind, uint64_t base,
                                         struct sparql_item *out);
extern const char sparql_rdf_type[], sparql_rdf_first[], sparql_rdf_rest[], sparql_rdf_nil[];

/* The text of terms, of any length (text.c). Each source points at its descriptor, which must outlive it. */
struct sparql_lob_text {
    struct run_ctx *ctx;
    lob_loc loc;
    uint64_t skip;
};
/* len bytes of a temp large value from skip. */
struct base_src sparql_lob_src(struct sparql_lob_text *text, uint64_t skip, uint64_t len);
struct sparql_term_text {
    struct sparql_lower *lower;
    plan_ref bytes;
    struct sparql_lob_text lob;
};
/* The text of an IRI or string term. */
[[nodiscard]] cn_status sparql_term_src(struct sparql_lower *lower, const struct sparql_term *term,
                                        struct sparql_term_text *text, struct base_src *out);
struct sparql_token_text {
    struct lang_scanner *scanner;
    struct lang_token token;
};
/* The content of an IRI or string token, escapes resolved. */
[[nodiscard]] cn_status sparql_token_src(struct sparql_lower *lower, const struct sparql_item *token,
                                         struct sparql_token_text *text, struct base_src *out);
struct sparql_range {
    const struct base_src *src;
    uint64_t from, len;
};
struct sparql_cat {
    struct sparql_range parts[2];
    uint32_t n;
};
/* The parts one after the other. */
struct base_src sparql_cat_src(struct sparql_cat *cat);
struct sparql_local {
    struct lang_scanner *scanner;
    uint64_t pos, len; /* the local part in the text */
    uint64_t raw, out; /* where reading in order stopped */
    bool escaped;
    uint8_t pad[7];
};
/* A prefixed name's local part, its '\' escapes removed. */
[[nodiscard]] cn_status sparql_local_src(struct sparql_local *local, struct base_src *out);
/* The bytes of inner, ASCII letters lower-cased. */
struct base_src sparql_case_src(const struct base_src *inner);
/* A CONST expression of the temp large value whose lob_loc held holds; len is the value's length. */
[[nodiscard]] cn_status sparql_lob_const(struct sparql_lower *lower, plan_ref held, uint64_t len, plan_ref *out);
/* A TERM_IRI or TERM_CONST (a string) term of the bytes src reads, with its constant. */
[[nodiscard]] cn_status sparql_text_term(struct sparql_lower *lower, uint8_t kind, uint64_t pos,
                                         const struct base_src *src, plan_ref *out);
[[nodiscard]] cn_status sparql_text_equal(struct sparql_lower *lower, const struct sparql_term *lhs,
                                          const struct sparql_term *rhs, bool *equal);
/* The IRI term of ref resolved against base (RFC 3986 5.2.2). */
[[nodiscard]] cn_status sparql_iri_resolve(struct sparql_lower *lower, uint64_t pos, const struct base_src *base,
                                           const struct base_src *ref, plan_ref *out);

/* Expressions (expr.c). */
[[nodiscard]] cn_status sparql_expr_exit(struct sparql_lower *lower, uint16_t kind, uint64_t base,
                                         struct sparql_item *out);
/* Places expr over the pattern: EXISTS becomes a mark column of an Apply added to the pattern, variables its columns,
 * and when after_group is set, aggregates their columns. */
[[nodiscard]] cn_status sparql_place(struct sparql_lower *lower, struct sparql_item *pattern, plan_ref expr,
                                     plan_ref *out);
/* Places expr over a join's row: the left columns, then the right ones; a shared variable is the bound side. A
 * BNODE(string) in expr adds columns to right. */
[[nodiscard]] cn_status sparql_place_pair(struct sparql_lower *lower, const struct sparql_item *left,
                                          struct sparql_item *right, plan_ref expr, plan_ref *out);
/* The aggregates inside expr, appended to list once each. */
[[nodiscard]] cn_status sparql_aggs_find(struct sparql_lower *lower, plan_ref expr, plan_ref *list);
/* Whether expr holds an EXISTS or NOT EXISTS. */
[[nodiscard]] cn_status sparql_has_exists(struct sparql_lower *lower, plan_ref expr, bool *out);
/* The column of sym in a pattern's symbols, SPARQL_COLS_NONE when absent. */
[[nodiscard]] cn_status sparql_column(struct sparql_lower *lower, plan_ref vars, plan_ref sym, uint32_t *out);

/* Patterns (pattern.c). */
[[nodiscard]] cn_status sparql_pattern_exit(struct sparql_lower *lower, uint16_t kind, uint64_t base,
                                            struct sparql_item *out);
/* The one-row, no-column pattern. */
[[nodiscard]] cn_status sparql_unit(struct sparql_lower *lower, struct sparql_item *out);
[[nodiscard]] cn_status sparql_join(struct sparql_lower *lower, struct sparql_item *left,
                                    const struct sparql_item *right, uint8_t join_kind, plan_ref predicate);
/* Union of the n patterns on the item stack from base, one column per variable, padded with unbound. */
[[nodiscard]] cn_status sparql_union(struct sparql_lower *lower, uint64_t base, uint64_t n, struct sparql_item *out);
[[nodiscard]] cn_status sparql_scan(struct sparql_lower *lower, plan_ref s, plan_ref p, plan_ref o, plan_ref graph,
                                    uint64_t pos, struct sparql_item *out);
[[nodiscard]] cn_status sparql_filter(struct sparql_lower *lower, struct sparql_item *pattern, plan_ref expr);
/* The group's filters placed over it. */
[[nodiscard]] cn_status sparql_finish_group(struct sparql_lower *lower, struct sparql_item *pattern);
/* A basic graph pattern of triples over the active graph. */
[[nodiscard]] cn_status sparql_bgp(struct sparql_lower *lower, plan_ref triples, plan_ref graph,
                                   struct sparql_item *out);
/* Appends a column computed by expr (not placed yet) under the name sym (0 for a hidden one). */
[[nodiscard]] cn_status sparql_extend(struct sparql_lower *lower, struct sparql_item *pattern, plan_ref sym,
                                      plan_ref expr);
/* Adds the blank node columns of keys the pattern lacks, one Project below its operator. */
[[nodiscard]] cn_status sparql_bnode_columns(struct sparql_lower *lower, struct sparql_item *pattern, plan_ref keys);
/* Keeps the columns of syms, in that order; a symbol the pattern lacks becomes an unbound column. */
[[nodiscard]] cn_status sparql_project(struct sparql_lower *lower, struct sparql_item *pattern, plan_ref syms);

/* Queries and updates (query.c). */
[[nodiscard]] cn_status sparql_query_exit(struct sparql_lower *lower, uint16_t kind, uint64_t base,
                                          struct sparql_item *out);

#endif
