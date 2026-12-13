/* openCypher binding and lowering: the syntax tree of one statement into a logical plan. Clauses, patterns and
 * expressions are frames of one machine on an arena stack, so no construct nests C calls. Internal to the front end. */
#ifndef CN_CY_BIND_H
#define CN_CY_BIND_H

#include "opencypher_internal.h"

#include "exec.h"
#include "fmt.h"
#include "pc.h"
#include "val.h"

/* Compile details of this front end, numbered after the core's; cy_fail gives each its TCK name. */
enum : uint32_t {
    CY_DETAIL_UNKNOWN_FUNCTION = LANG_DETAIL_FRONTEND,
    CY_DETAIL_INVALID_AGGREGATION,
    CY_DETAIL_AMBIGUOUS_AGGREGATION,
    CY_DETAIL_NESTED_AGGREGATION,
    CY_DETAIL_NO_EXPRESSION_ALIAS,
    CY_DETAIL_COLUMN_NAME_CONFLICT,
    CY_DETAIL_DIFFERENT_COLUMNS_IN_UNION,
    CY_DETAIL_INVALID_CLAUSE_COMPOSITION,
    CY_DETAIL_NO_VARIABLES_IN_SCOPE,
    CY_DETAIL_INVALID_PARAMETER_USE,
    CY_DETAIL_NOT_SUPPORTED,
    CY_DETAIL_INVALID_DELETE,
    CY_DETAIL_NO_SINGLE_RELATIONSHIP_TYPE,
    CY_DETAIL_REQUIRES_DIRECTED_RELATIONSHIP,
    CY_DETAIL_CREATING_VAR_LENGTH,
    CY_DETAIL_INVALID_ARGUMENT_TYPE,
    CY_DETAIL_PROPERTY_ON_VALUE,
    CY_DETAIL_NEGATIVE_INTEGER_ARGUMENT,
    CY_DETAIL_NON_CONSTANT_EXPRESSION,
    CY_DETAIL_RELATIONSHIP_UNIQUENESS,
    CY_DETAIL_PROCEDURE_NOT_FOUND,
    CY_DETAIL_INVALID_RELATIONSHIP_PATTERN,
    CY_DETAIL_UNEXPECTED_SYNTAX,
    CY_DETAIL_INVALID_NUMBER_OF_ARGUMENTS,
    CY_DETAIL_INVALID_ARGUMENT_PASSING_MODE,
    CY_DETAIL_END
};

/* LOAD CSV's plan_load.format. */
enum : uint8_t { CY_LOAD_CSV = 1 };

/* Value types: a mask of 1 << FMT_TAG_x, and for a list the mask of its elements (0 when unknown). */
struct cy_type {
    uint32_t tags;
    uint32_t elem;
};
#define CY_BIT(tag) (UINT32_C(1) << (tag))
#define CY_ANY      PLAN_TYPE_ANY_TAGS
#define CY_BOOL     (CY_BIT(FMT_TAG_TRUE) | CY_BIT(FMT_TAG_FALSE))
#define CY_NULL     CY_BIT(FMT_TAG_NULL)
#define CY_NUMBER   (CY_BIT(FMT_TAG_INTEGER) | CY_BIT(FMT_TAG_FLOAT))
#define CY_TEMPORAL                                                                                                    \
    (CY_BIT(FMT_TAG_DATE) | CY_BIT(FMT_TAG_LOCAL_TIME) | CY_BIT(FMT_TAG_TIME) | CY_BIT(FMT_TAG_LOCAL_DATETIME) |       \
     CY_BIT(FMT_TAG_DATETIME) | CY_BIT(FMT_TAG_DURATION))
#define CY_ENTITY (CY_BIT(FMT_TAG_NODE) | CY_BIT(FMT_TAG_RELATIONSHIP))

/* What a finished frame hands its parent: an expression, or a plan with its result names and width. */
enum : uint32_t {
    CY_V_CONST = 1,   /* literals and parameters only */
    CY_V_AGG = 2,     /* holds an aggregate */
    CY_V_NONDET = 4,  /* holds rand() or another non-deterministic call */
    CY_V_PATTERN = 8, /* a pattern predicate */
};
struct cy_val {
    plan_ref expr;
    plan_ref aux;
    struct cy_type type;
    uint32_t flags;
    uint32_t col;
    plan_ref list; /* a MERGE pattern's element columns in path order */
};

/* A variable's record, named by its binder entry's declared_at: the row column, or for a comprehension, quantifier or
 * reduce variable its nesting depth. */
enum : uint8_t { CY_VAR_LOCAL = 1, CY_VAR_ACCUMULATOR = 2, CY_VAR_NULLABLE = 4 };
struct cy_var {
    struct cy_type type;
    uint32_t col;
    uint32_t part; /* the query part or projection scope that declared it */
    uint32_t ctx_id;
    uint8_t kind; /* BIND_KIND_* */
    uint8_t flags;
    uint8_t pad[2];
    plan_ref name;
};

/* Expression modes of a plan context. */
enum : uint8_t {
    CY_MODE_NORMAL = 0, /* aggregates are not allowed */
    CY_MODE_AGG_ITEM,   /* an item of an aggregating projection */
    CY_MODE_ORDER,      /* ORDER BY of a DISTINCT or aggregating projection: projected names only */
    CY_MODE_CONST,      /* SKIP and LIMIT: no variables */
};

/* The plan being built for one query level: its operators so far, its row, and the expressions' surroundings. */
struct cy_ctx {
    plan_ref plan;      /* 0: one empty row */
    plan_ref vars;      /* the variables of the current part, as cy_var references */
    plan_ref sub_plans; /* sub-plans waiting for their Apply, and their SUBQUERY expressions */
    plan_ref sub_exprs;
    plan_ref inline_plans; /* sub-plans run inside the comprehension being bound, and their SUBQUERY expressions */
    plan_ref inline_exprs;
    plan_ref proj; /* the projection being bound (struct cy_proj), or 0 */
    uint32_t n_cols;
    uint32_t base; /* outer columns every projection keeps in front */
    uint32_t part;
    uint32_t id;
    uint32_t n_subs;
    uint16_t locals; /* comprehension depth */
    uint8_t mode;
    uint8_t in_agg;
    uint8_t reads; /* an expression read the graph since the last operator */
    uint8_t sort_agg;
    uint8_t search_tests; /* a path search's tests bind: every subquery runs inline in the search */
    uint8_t pad[5];
};

/* A projection under way: its items' expressions and, while aggregating, the aggregate calls met so far. */
enum : uint32_t { CY_ITEM_KEY = 1, CY_ITEM_SIMPLE = 2 };
struct cy_proj {
    plan_ref items;  /* the expression syntax of each item; 0 for a variable of * */
    plan_ref kinds;  /* per item: CY_ITEM_* | key index << 8 */
    plan_ref aggs;   /* plan_agg_item references */
    plan_ref hidden; /* ORDER BY aggregates absent from the items: their index in aggs */
    plan_ref names;  /* name records */
    plan_ref exprs;  /* the bound expressions */
    plan_ref types;  /* the items' type tags */
    plan_ref star;   /* per item: the cy_var reference of a * variable, else 0 */
    plan_ref sorts;  /* SORT_ITEM syntax, then the bound plan_sort_key references */
    plan_ref keys;
    plan_ref skip;
    plan_ref limit;
    plan_ref where;
    plan_ref extra_keys; /* subqueries beside an aggregate, grouped on after the item keys */
    uint64_t n_items;
    uint32_t n_keys; /* item keys, then n_extra keys kept for those subqueries */
    uint32_t n_extra;
    uint32_t base;
    uint64_t no_alias; /* 1 + where an item of WITH lacks its alias: raised once ORDER BY bound cleanly */
    uint32_t n_old;    /* the input's width */
    uint32_t part;     /* the part the projection starts */
    uint8_t aggregating;
    uint8_t distinct;
    uint8_t is_with;
    uint8_t pad[5];
};

/* One frame of the machine. ref is the syntax node, node its copy; the rest belongs to the frame's kind. */
struct cy_bind_frame {
    uint8_t kind;
    uint8_t state;
    uint16_t flags;
    uint32_t index;
    uint64_t count;
    plan_ref ref;
    struct lang_ast node;
    plan_ref out;
    plan_ref keep[3];
    struct cy_type type;
    uint32_t vflags;
    uint32_t extra;
};
static_assert(sizeof(struct cy_bind_frame) <= PC_ELEM_MAX);

enum : uint8_t {
    CY_F_EXPR = 1,
    CY_F_QUERY,
    CY_F_MATCH,
    CY_F_PATTERN,
    CY_F_PROJECTION,
    CY_F_UNWIND,
    CY_F_CREATE,
    CY_F_MERGE,
    CY_F_SET,
    CY_F_REMOVE,
    CY_F_DELETE,
    CY_F_CALL,
    CY_F_FOREACH,
    CY_F_LOAD,
    CY_F_COPY,
    CY_F_SUBPLAN,
    CY_F_SCHEMA, /* a schema command whose OPTIONS expression was bound */
};

/* Expression frame flags: a pattern may stand as a predicate here. */
enum : uint16_t { CY_EF_PREDICATE = 1 };

/* Query frame flags: what the query is part of. */
enum : uint16_t {
    CY_QF_TOP = 1,
    CY_QF_READ_ONLY = 2, /* EXISTS, COUNT and COLLECT subqueries */
    CY_QF_UNIT_OK = 4,   /* may end without RETURN when it writes */
    CY_QF_NO_RETURN = 8, /* may end without RETURN */
    CY_QF_UPDATES_ONLY = 16,
    CY_QF_ALONE = 32, /* the clause is the whole query */
};

/* Pattern frame modes. */
enum : uint16_t {
    CY_PF_MATCH = 1,
    CY_PF_PREDICATE = 2, /* a pattern predicate: no new named variables */
    CY_PF_MERGE = 4,
    CY_PF_VALUE = 8, /* shortestPath or allShortestPaths as a value: its path gets a column */
    CY_PF_REPEATABLE = 16, /* GQL's MATCH REPEATABLE ELEMENTS: no relationship uniqueness */
};

/* Reads of variables a later plan step cannot see. While hi is not 0, a variable looked up from a context other than
 * ctx adds col | part << 32 to cols; the reads that count are those of part in a column of [lo, hi). */
struct cy_watch {
    uint32_t ctx;
    uint32_t part;
    uint32_t lo;
    uint32_t hi;
    plan_ref cols;
};

struct cy_bind {
    struct lang_parser *parser;
    struct binder *binder;
    struct plan_arena *arena;
    struct run_ctx *run;
    struct exec_lobs *lobs; /* holds the statement's large constants; 0 outside a statement */
    struct txn *txn;        /* the statement's transaction; nullptr outside one */
    struct pc_stack frames;
    plan_ref root;  /* the statement being bound: where a path variable's uses are counted */
    uint64_t depth; /* frames on the stack below top */
    struct cy_bind_frame top;
    bool has_top;
    bool frames_open;
    bool missed; /* a registry miss waits: raised when nothing else fails */
    bool refused;
    uint32_t next_id;
    uint32_t uniq_next;
    struct cy_val value;
    struct cy_ctx ctx;
    struct cy_watch watch;
    plan_ref imports;     /* the subquery being entered: (name, cy_var) pairs, the comprehension variables it reads */
    plan_ref match_where; /* the WHERE of the MATCH whose pattern binds next */
    plan_ref params;      /* parameter name records by index */
    struct bind_name_index param_index;
    uint64_t graph;      /* every scan, expand, path search, write and procedure call reads or writes it */
    bool gql;            /* the statement is GQL (src/lang/gql), parsed and bound in this front end's GQL mode */
    struct base_error miss;
    struct base_error refusal;
};

/* Errors. cy_fail sets the error with the TCK name of detail; cy_miss records a registry miss, cy_refuse a form the
 * plan contract cannot express yet: both are raised at the end, when binding found nothing else. */
/* An undefined variable: its name, and the variables in scope close to it as suggestions. */
cn_status cy_undefined(struct cy_bind *bind, const struct lang_ast *variable, const char *message);
cn_status cy_fail(struct cy_bind *bind, cn_status code, uint32_t detail, uint64_t pos, const char *message);
cn_status cy_miss(struct cy_bind *bind, cn_status code, uint32_t detail, uint64_t pos, const char *message);
/* cy_miss of an unknown function, naming it and offering the registry's close names. */
cn_status cy_miss_function(struct cy_bind *bind, uint64_t pos, const char *message, const uint8_t *name, uint32_t len);
cn_status cy_refuse(struct cy_bind *bind, uint64_t pos, const char *message);
cn_status cy_error_code(struct base_error *err, cn_status status);

/* Arena records. */
cn_status cy_read(struct cy_bind *bind, plan_ref ref, void *out, uint32_t bytes);
cn_status cy_write(struct cy_bind *bind, plan_ref ref, const void *source, uint32_t bytes);
cn_status cy_new(struct cy_bind *bind, const void *record, uint32_t bytes, plan_ref *out);
cn_status cy_ast(struct cy_bind *bind, plan_ref ref, struct lang_ast *out);
cn_status cy_child(struct cy_bind *bind, const struct lang_ast *node, uint64_t index, plan_ref *out);
cn_status cy_count(struct cy_bind *bind, const struct lang_ast *node, uint64_t *out);
cn_status cy_get(struct cy_bind *bind, plan_ref list, uint64_t index, uint64_t *out);
cn_status cy_append(struct cy_bind *bind, plan_ref *list, uint64_t item);

/* Text and names. */
cn_status cy_text(struct cy_bind *bind, const struct lang_ast *node, uint8_t *dst, uint32_t cap, uint64_t *len);
cn_status cy_name(struct cy_bind *bind, const struct lang_ast *node, uint8_t kind, plan_ref *out);
cn_status cy_name_bytes(struct cy_bind *bind, const uint8_t *bytes, uint64_t len, uint8_t kind, plan_ref *out);
/* A name record of the source text at offset, len bytes of any length. */
cn_status cy_name_src(struct cy_bind *bind, uint64_t offset, uint64_t len, uint8_t kind, plan_ref *out);
/* The instance of the graph a name leaf names at the statement's snapshot; CN_ERR_ENTITY_NOT_FOUND when none. */
cn_status cy_graph_resolve(struct cy_bind *bind, const struct lang_ast *name, uint64_t *graph);
bool cy_name_equal(struct cy_bind *bind, plan_ref lhs, plan_ref rhs);
bool cy_word_is(struct cy_bind *bind, const struct lang_ast *node, const char *word);
cn_status cy_ast_equal(struct cy_bind *bind, plan_ref lhs, plan_ref rhs, bool *equal);

/* The machine. */
cn_status cy_push(struct cy_bind *bind, uint8_t kind, plan_ref ref, uint16_t flags);
cn_status cy_push_expr(struct cy_bind *bind, plan_ref ref, uint16_t flags);
cn_status cy_done(struct cy_bind *bind); /* pops the top frame; bind->value is what it delivers */
cn_status cy_expr_step(struct cy_bind *bind);
cn_status cy_query_step(struct cy_bind *bind);
cn_status cy_projection_step(struct cy_bind *bind);
cn_status cy_clause_step(struct cy_bind *bind);
cn_status cy_match_step(struct cy_bind *bind);
cn_status cy_pattern_step(struct cy_bind *bind);
cn_status cy_subplan_step(struct cy_bind *bind);
cn_status cy_update_step(struct cy_bind *bind);

/* Plan contexts: a sub-plan over the current row starts at an Argument of every column. */
cn_status cy_ctx_save(struct cy_bind *bind, plan_ref *saved);
cn_status cy_ctx_restore(struct cy_bind *bind, plan_ref saved);
cn_status cy_ctx_nested(struct cy_bind *bind);

/* Plan nodes over the current row. */
cn_status cy_node(struct cy_bind *bind, uint16_t oper, plan_ref input, const void *record, uint32_t bytes,
                  plan_ref *out);
cn_status cy_node_set(struct cy_bind *bind, plan_ref node, uint8_t flags, uint8_t join_kind, uint8_t row_order,
                      uint8_t null_target);
cn_status cy_effect(struct cy_bind *bind, plan_ref node, bool write, uint8_t kind);
cn_status cy_source(struct cy_bind *bind, plan_ref *out); /* the current plan, or an Argument of one row */
cn_status cy_argument(struct cy_bind *bind, plan_ref *out);
cn_status cy_filter(struct cy_bind *bind, plan_ref predicate);
cn_status cy_project(struct cy_bind *bind, plan_ref items, bool keep_input, uint32_t n_cols);
cn_status cy_apply(struct cy_bind *bind, plan_ref outer, plan_ref inner, uint32_t n_args, uint8_t join_kind,
                   uint32_t mark_col, plan_ref *out);
cn_status cy_place(struct cy_bind *bind); /* hoists waiting sub-plans into Apply operators */
cn_status cy_sub_add(struct cy_bind *bind, plan_ref plan, uint8_t oper, plan_ref *expr);
/* A sub-plan run at each evaluation inside a comprehension; its Argument gets the row, then the values of locals. */
cn_status cy_inline_add(struct cy_bind *bind, plan_ref plan, uint8_t oper, plan_ref locals, plan_ref *expr);
/* At the end of the outermost comprehension: with inline sub-plans, a Project computes it in a column of its own and
 * holds them; *hoisted tells whether *expr became that column's placeholder. */
cn_status cy_inline_hoist(struct cy_bind *bind, plan_ref *expr, bool *hoisted);
/* Beside an aggregate: keeps *out as the next extra grouping key and makes *out that key's column. */
cn_status cy_extra_key(struct cy_bind *bind, plan_ref *out);

/* Composite queries: the column maps of a Union by name, and GQL's EXCEPT and INTERSECT over the branches' plans and
 * names (cy_gql.c). */
cn_status cy_union_maps(struct cy_bind *bind, plan_ref branch_names, uint64_t n_branches, uint64_t pos, plan_ref *maps);
cn_status cy_gql_conjunction(struct cy_bind *bind, plan_ref branches, plan_ref branch_names, bool intersect, bool all,
                             uint64_t pos, plan_ref *out);
/* The openCypher name of a GQL function name of len bytes, any case; nullptr when GQL has no other name for it. */
const char *cy_gql_alias(const char *name, uint32_t len);

/* Expressions. */
cn_status cy_expr_new(struct cy_bind *bind, uint8_t kind, uint8_t oper, uint64_t arg, uint64_t aux, plan_ref *out);
cn_status cy_expr_add(struct cy_bind *bind, plan_ref expr, plan_ref child);
cn_status cy_expr2(struct cy_bind *bind, uint8_t kind, uint8_t oper, plan_ref lhs, plan_ref rhs, plan_ref *out);
cn_status cy_column(struct cy_bind *bind, uint32_t col, plan_ref *out);
cn_status cy_const(struct cy_bind *bind, uint64_t pos, const val_ref *value, plan_ref *out);
/* The string or bytes the builder holds as a constant: inline, or a temp large value the statement counts; the builder
 * is closed in every case. len is the value's byte length. */
cn_status cy_const_built(struct cy_bind *bind, uint64_t pos, struct val_builder *builder, uint64_t len, plan_ref *out);
cn_status cy_int(struct cy_bind *bind, int64_t number, plan_ref *out);
cn_status cy_and(struct cy_bind *bind, plan_ref lhs, plan_ref rhs, plan_ref *out); /* either may be 0 */
cn_status cy_prop(struct cy_bind *bind, plan_ref subject, plan_ref key_name, plan_ref *out);
cn_status cy_labels(struct cy_bind *bind, plan_ref labels, uint8_t name_kind, plan_ref *out);
cn_status cy_call(struct cy_bind *bind, uint64_t pos, const char *name, const plan_ref *args, uint32_t argc,
                  bool internal, plan_ref *out);
cn_status cy_agg_item(struct cy_bind *bind, uint64_t pos, const uint8_t *name, uint32_t len, plan_ref args,
                      uint32_t argc, bool distinct, plan_ref *out);
bool cy_type_known(struct cy_type type);
cn_status cy_check_predicate(struct cy_bind *bind, const struct cy_val *got, uint64_t pos);   /* boolean or null */
cn_status cy_path_value(struct cy_bind *bind, plan_ref var_ref, plan_ref cols, uint64_t pos); /* in a new column */
cn_status cy_has_aggregate(struct cy_bind *bind, plan_ref expr, bool *found); /* outside nested queries */
/* Adds the subqueries under root to *count, not those nested in another one, nor in an aggregate when asked. */
cn_status cy_count_subqueries(struct cy_bind *bind, plan_ref root, bool outside_aggregates, uint32_t *count);
cn_status cy_scoped_step(struct cy_bind *bind); /* comprehensions, quantifiers, reduce, map projections */

/* Variables. */
cn_status cy_lookup(struct cy_bind *bind, const struct lang_ast *variable, struct cy_var *var, bool *found);
/* Starts a watch of [first, past) in the current part, keeping the one under way in *saved. */
cn_status cy_watch_begin(struct cy_bind *bind, uint32_t first, uint32_t past, plan_ref *saved);
/* Ends the watch: *hits lists the reads that count; the saved watch comes back and inherits every read. */
cn_status cy_watch_end(struct cy_bind *bind, plan_ref saved, plan_ref *hits);
cn_status cy_declare(struct cy_bind *bind, const struct lang_ast *variable, uint8_t kind, struct cy_type type,
                     uint32_t col, struct cy_var *out);
cn_status cy_declare_name(struct cy_bind *bind, plan_ref name, const struct cy_var *var, uint64_t pos);
cn_status cy_var_expr(struct cy_bind *bind, const struct cy_var *var, plan_ref *out);
uint8_t cy_kind_of(struct cy_type type);
struct cy_type cy_kind_type(uint8_t kind);

/* The statement: binds the query at root into a plan ending in Result. */
/* Binding in turns of LANG_TURN_STEPS frame steps: run gives LANG_YIELD until it delivers the plan; close frees what
 * a bind abandoned between turns still holds, and is a no-op on a zeroed bind. */
cn_status cy_bind_open(struct lang_compile *compile, struct cy_bind *bind, plan_ref root);
/* The same on graph, the instance GQL's USE or session graph names. */
cn_status cy_bind_open_on(struct lang_compile *compile, struct cy_bind *bind, plan_ref root, uint64_t graph);
cn_status cy_bind_run(struct lang_compile *compile, struct cy_bind *bind, plan_ref *plan);
void cy_bind_close(struct cy_bind *bind);

#endif
