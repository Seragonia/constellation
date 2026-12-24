/* Gremlin lowering internals: the traverser row, the frame stack of nested traversals, and the helpers that the step
 * files share. */
#ifndef CN_LANG_GREMLIN_LOWER_INTERNAL_H
#define CN_LANG_GREMLIN_LOWER_INTERNAL_H

#include "gremlin_internal.h"

/* What the current column holds. */
enum : uint8_t { CUR_NODE = 1, CUR_RELATIONSHIP, CUR_VALUE };

/* lower_row.gtype: a GType typeOf sees in place of the value's own, which the value format does not keep. */
enum : uint8_t {
    DECLARED_BYTE = 1,
    DECLARED_SHORT,
    DECLARED_INT,
    DECLARED_LONG,
    DECLARED_GRAPH,
    DECLARED_SET,
    DECLARED_TREE
};

/* What a nested traversal hands back: one value for a SUBQUERY, [current, path?, sack?, loops?] for an Apply branch, or
 * that and the parent's tags for a repeat body. */
enum : uint8_t { HAND_SUB = 1, HAND_BRANCH, HAND_BODY };

/* An as() label, newest first; it never changes once made, so frames can share the chain. */
struct lower_tag {
    plan_ref below;
    plan_ref name; /* plan_name */
    plan_ref label;
    uint32_t position; /* one-based column holding this label's one-based path position */
    uint32_t history;  /* one-based column of earlier repeat bindings for Pop.all */
    uint32_t col;
    uint8_t kind;
    uint8_t absent;  /* set in some branches only: unbound where unset, and select() leaves those traversers out */
    uint8_t carried; /* a label of a repeat() body: each round's binding replaces the Repeat row's column */
    uint8_t pad;
};

/* One column of the path, newest first. */
struct lower_step_col {
    plan_ref below;
    uint32_t col;
    uint32_t pad;
};

/* The traverser row: where the current value, the path, the sack, the loop counter, the bulk and the tags are. */
struct lower_row {
    uint32_t n_cols;
    uint32_t cur_col;
    uint32_t path_col;  /* a list value of the path before path_cols, or PLAN_COL_NONE */
    uint32_t sack_col;  /* PLAN_COL_NONE without withSack() */
    uint32_t loops_col; /* PLAN_COL_NONE outside a repeat() body that counts */
    uint32_t gtype_col; /* while this column is current, typeOf sees gtype, which asNumber or cap made it with */
    uint32_t bulk_col;  /* while bulk is set: how many equal traversers the row stands for */
    /* One-based columns: what unfold() took its item from, to distinguish a map entry from a map, and what order(local)
     * took its list from. */
    uint32_t unfold_source, unfold_result, order_source, order_result;
    uint32_t path_result;
    uint8_t cur_kind;
    uint8_t track_path;
    uint8_t gtype;      /* 0 or DECLARED_* */
    uint8_t bulk;       /* set from a repeat() that merges equal traversers to the step that reads their counts */
    plan_ref path_cols; /* lower_step_col chain */
    plan_ref tags;      /* lower_tag chain */
    plan_ref order;     /* the plan_sort of the last order() whose keys the row still has, or 0 */
};

/* A nested traversal that a waiting step asked for, and how its frame starts and ends. */
struct lower_request {
    plan_ref arg;        /* the nested chain's last call */
    plan_ref prefix;     /* a filter expression right after the Argument, or 0 */
    plan_ref start_expr; /* the start value, projected after the Argument, or 0 */
    uint32_t start_col;  /* the start column, or PLAN_COL_NONE for the parent's current one */
    uint32_t end_eq_col; /* keep only rows whose last value equals this column, or PLAN_COL_NONE */
    uint64_t trim;       /* steps dropped from the chain's end */
    uint64_t skip;       /* steps dropped from the chain's start */
    uint32_t role;
    uint32_t extra_cols; /* columns the Argument receives after that row: the Repeat's mark columns */
    plan_ref loop_name;  /* repeat(name, ...): the tag loops(name) reads the body's counter by, or 0 */
    uint8_t hand;
    uint8_t in_body;     /* the frame starts from the Repeat's row, as the body does */
    uint8_t together;    /* the Argument holds every traverser's row as one list, which the frame unrolls */
    uint8_t plain;       /* a strategy's own filter: its traversal is not filtered by the strategies */
    uint8_t unwind;      /* the start column is a list whose items the frame starts from, one row each */
    uint8_t bulk;        /* the Repeat's row ends with a bulk column, which the body merges equal traversers into */
    plan_ref hand_names; /* local(): the step labels whose columns the branch hands back after its row, or 0 */
    plan_ref body_names; /* repeat(): the step labels its body binds, each a column of the Repeat's row, or 0 */
};

/* A finished nested traversal: its plan, for the request with the same arg and role. */
struct lower_done {
    plan_ref arg;
    plan_ref plan;
    uint32_t role;
    uint32_t pad;
};

/* One chain being lowered: calls list[next, end) remain, and current is the plan so far. */
struct lower_frame {
    plan_ref list;
    uint64_t next;
    uint64_t end;
    plan_ref current;
    plan_ref below;
    plan_ref attach; /* the parent frame, 0 for the query */
    struct lower_row row;
    uint32_t end_eq_col;
    uint32_t hand_tags; /* a repeat body hands back this many of its tags */
    uint8_t hand;
    uint8_t waiting;
    uint8_t keep_lost;  /* a step restarted the row, so the kept columns hand back null */
    uint8_t productive; /* withStrategies(ProductiveByStrategy): a by() with no value keeps null */
    uint8_t body_kind;  /* what the waiting repeat()'s body hands back as its current value */
    uint8_t no_bulk;    /* withBulk(false): a barrier's merged traversers go on as one */
    uint8_t pad[2];
    uint64_t step_end;                       /* the waiting step's end: the call after its modulators */
    plan_ref requests;                       /* the waiting step's lower_request list */
    plan_ref done;                           /* the waiting step's lower_done list */
    plan_ref pre_until, pre_emit, pre_times; /* repeat() modulators written before it */
    plan_ref effects;                        /* the side-effect collections known here, a lower_effect chain */
    plan_ref gate;                           /* a together branch's gate: its rows run only when this gives one */
    plan_ref sack_init;                      /* withSack()'s initial value, until the spawn step uses it */
    plan_ref stage_tags;                     /* match(): the tags before its first pattern */
    plan_ref stage_row;                      /* group(): the lower_row of the rows folded per key */
    plan_ref subgraph;                       /* withStrategies(SubgraphStrategy) call, 0 when none */
    plan_ref partition;                      /* withStrategies(PartitionStrategy) call, 0 when none */
    plan_ref reserved;                       /* withStrategies(ReservedKeysVerificationStrategy) call, 0 when none */
    uint32_t stage;                          /* the round of a step lowered in several rounds */
    uint32_t keep_cols;                      /* a together branch hands back the row's first keep_cols columns */
    uint32_t add_col;                        /* addV(): the column of its input traverser, read by its properties */
    plan_ref hand_names;                     /* the request's hand_names */
    plan_ref sack_merge;                     /* withSack()'s merge operator, which a barrier merges sacks by, or 0 */
};

/* A side-effect collection: its name, its kind ("list", "group", ...), and the initial value and operator of
 * withSideEffect(). */
struct lower_effect {
    plan_ref below;
    plan_ref name;
    plan_ref init;
    plan_ref reducer;
    char kind[16];
    uint8_t whole;    /* a global aggregate(): the operator takes its whole collection once */
    uint8_t bulk_set; /* aggregate() made it: a BulkSet, when no older record of the name gave the collection */
    uint8_t pad[6];
};

/* The lowering of one query. */
struct lower_ctx {
    struct lang_parser *parser;
    struct plan_arena *arena;
    struct binder *binder; /* null: no registry function binds */
    struct gremlin_state *state;
    uint64_t graph;
    const struct lang_ast *call; /* the step being lowered, where registry errors point */
    plan_ref seed;               /* withStrategies(SeedStrategy(seed: n)): n, or 0 */
    uint32_t seeded;             /* the seeded steps so far: each draws from its own stream, by its number */
    uint32_t pad;
};

/* The step being lowered: the call at list[index], with its modulators up to step_end. In the planning pass, the step
 * only asks for its nested traversals; in the building pass, it finds them finished and builds its operators. */
struct lower_subs;
struct step_ctx {
    struct lower_ctx *ctx;
    struct lower_frame *frame;
    plan_ref call_ref;
    struct lang_ast call;
    uint64_t index;
    bool planning;
    bool again;     /* the building pass asks for another round of the same step */
    bool id_values; /* the predicate tests ids, so its values pass through id:given */
    uint8_t pad[1];
    uint32_t pred_args; /* where(): the predicate arguments resolved so far, which pick their by() */
    /* where(): a predicate argument names a step label or a side effect; *collection is set when it is a collection */
    cn_status (*pred_arg)(struct step_ctx *step, plan_ref arg, struct lower_subs *subs, plan_ref *out,
                          bool *collection);
    plan_ref
        by_present;    /* where(): the by() values tested so far are there; a by() with no value drops the traverser */
    plan_ref by_there; /* the test that the last by_value() found a value, null included; 0 when there always is one */
    plan_ref by_given; /* its value, unbound where there is none */
};

/* Nested traversals used as values or tests: each SUBQUERY expression and its sub-plan, until gr_place runs the
 * sub-plans per row and turns the expressions into columns. */
struct lower_subs {
    plan_ref plans;
    plan_ref exprs;
    uint32_t count;
    uint32_t pad;
};

/* arena helpers */
cn_status gr_node(struct plan_arena *arena, uint16_t oper, plan_ref input, uint32_t bytes, const void *record,
                  plan_ref *out);
cn_status gr_node_flags(struct plan_arena *arena, plan_ref node, uint8_t flags, uint8_t join_kind);
cn_status gr_place(struct lower_ctx *ctx, plan_ref *current, uint32_t *n_cols, struct lower_subs *subs);

/* expressions */
cn_status gr_expr(struct plan_arena *arena, uint8_t kind, uint8_t oper, uint64_t arg, uint64_t aux, plan_ref *out);
cn_status gr_expr_child(struct plan_arena *arena, plan_ref expr, plan_ref child);
cn_status gr_expr2(struct plan_arena *arena, uint8_t kind, uint8_t oper, plan_ref left, plan_ref right, plan_ref *out);
cn_status gr_column(struct plan_arena *arena, uint32_t col, plan_ref *out);
cn_status gr_const(struct lower_ctx *ctx, uint64_t pos, const val_ref *value, plan_ref *out);
cn_status gr_int(struct lower_ctx *ctx, int64_t number, plan_ref *out);
cn_status gr_bool(struct lower_ctx *ctx, bool yes, plan_ref *out);
cn_status gr_cstring(struct lower_ctx *ctx, const char *text, plan_ref *out);
/* A number or string literal node as a constant, of any length. */
cn_status gr_literal(struct lower_ctx *ctx, const struct lang_ast *ast, plan_ref *out);
cn_status gr_name(struct lower_ctx *ctx, const uint8_t *bytes, uint32_t len, uint8_t kind, plan_ref *out);
cn_status gr_map_key(struct lower_ctx *ctx, plan_ref key, plan_ref *name);
cn_status gr_name_of(struct lower_ctx *ctx, plan_ref ref, uint8_t kind, plan_ref *out);
cn_status gr_name_or_null(struct lower_ctx *ctx, plan_ref ref, uint8_t kind, plan_ref *out);
/* The parameter's index in the statement's list, to which it is added on first use, and its name record. */
cn_status gr_param_index(struct lower_ctx *ctx, const struct lang_ast *ast, uint64_t *index, plan_ref *name);
/* A single collection of ids, literal or bound. Other arguments leave *out at 0. */
cn_status gr_id_list(struct step_ctx *step, plan_ref ref, struct lower_subs *subs, plan_ref *out);
cn_status gr_raw_name(struct lower_ctx *ctx, uint64_t offset, uint64_t len, uint8_t kind, plan_ref *out);
/* A name record of the bytes that a source reads, of any length; pos places an error. */
cn_status gr_name_src(struct lower_ctx *ctx, const struct base_src *src, uint8_t kind, uint64_t pos, plan_ref *out);
bool gr_name_equal(struct lower_ctx *ctx, plan_ref a_name, plan_ref b_name);
cn_status gr_sub(struct plan_arena *arena, struct lower_subs *subs, plan_ref plan, uint8_t oper, plan_ref *out);
/* value through id:given, which compares a user's id in the way an element's id compares (a string "1" is 1). */
cn_status gr_id_given(struct step_ctx *step, plan_ref *value);
cn_status gr_call_expr(struct lower_ctx *ctx, const struct lang_ast *site, const char *name, const plan_ref *args,
                       uint32_t argc, plan_ref *out);
cn_status gr_call_list(struct lower_ctx *ctx, const struct lang_ast *site, const char *name, plan_ref args,
                       plan_ref *out);
/* An Argument, then the rows listed in its column 0 one by one, with the n_cols values of each item back in columns 0
 * to n_cols-1: this is how a branch that runs over all traversers together starts. */
cn_status gr_unroll(struct lower_ctx *ctx, plan_ref input, uint32_t n_cols, plan_ref *out);
/* After an Apply or Repeat whose inner rows are [current, path?, sack?, loops?] from column base; and their count. */
void gr_adopt_branch(struct lower_row *row, uint32_t base);
uint32_t gr_branch_width(const struct lower_row *row);
/* An ordered Union of the plans in branches, each of which gives width columns. */
cn_status gr_union(struct lower_ctx *ctx, plan_ref branches, uint32_t width, plan_ref *out);
cn_status gr_func_id(struct lower_ctx *ctx, const struct lang_ast *site, const char *name, uint32_t argc, uint32_t *id);

/* syntax tree reading */
cn_status gr_arg(struct plan_arena *arena, const struct lang_ast *call, uint64_t index, plan_ref *out);
cn_status gr_args(struct plan_arena *arena, const struct lang_ast *call, uint64_t *out);
uint8_t gr_slot(const struct lang_ast *call, uint64_t index);
bool gr_is_traversal(struct plan_arena *arena, plan_ref ref);
cn_status gr_enum(struct plan_arena *arena, plan_ref ref, uint8_t group, uint16_t *member);
/* A string literal as a name record of kind; for any other node, is_string is false and there is no record. */
cn_status gr_string_name(struct lower_ctx *ctx, plan_ref ref, uint8_t kind, bool *is_string, plan_ref *out);
cn_status gr_integer(struct lower_ctx *ctx, plan_ref ref, int64_t *out, bool *is_integer);
cn_status gr_chain(struct plan_arena *arena, plan_ref last, plan_ref *list, uint64_t *from, uint64_t *end);

/* values and predicates; a nested traversal argument is a SUBQUERY VALUE of the step's child of that arg and role */
cn_status gr_value(struct step_ctx *step, plan_ref ref, uint32_t role, struct lower_subs *subs, plan_ref *out);
/* gr_value with a nested traversal that starts from column start, not from the current traverser. */
cn_status gr_value_from(struct step_ctx *step, plan_ref ref, uint32_t role, uint32_t start, struct lower_subs *subs,
                        plan_ref *out);
cn_status gr_predicate(struct step_ctx *step, plan_ref value, plan_ref pred, struct lower_subs *subs, plan_ref *out);
/* The DECLARED_* of an integer GType keyword; 0 for any other. */
uint8_t gr_declared_gtype(uint16_t gtype);

/* errors */
cn_status gr_refuse(struct lower_ctx *ctx, cn_status code, const struct lang_ast *call, const char *format);
cn_status gr_unsupported(struct lower_ctx *ctx, const struct lang_ast *call);

/* nested traversals of the step */
cn_status gr_child(struct step_ctx *step, const struct lower_request *request, plan_ref *plan);
struct lower_request gr_request_of(plan_ref arg, uint32_t role, uint8_t hand);

/* the row */
cn_status gr_cur(struct lower_ctx *ctx, const struct lower_frame *frame, plan_ref *out);
cn_status gr_set_current(struct lower_ctx *ctx, struct lower_frame *frame, uint32_t col, uint8_t kind);
cn_status gr_project(struct lower_ctx *ctx, struct lower_frame *frame, plan_ref expr, struct lower_subs *subs,
                     uint8_t kind);
cn_status gr_filter(struct lower_ctx *ctx, struct lower_frame *frame, plan_ref predicate, struct lower_subs *subs);
cn_status gr_unwind(struct lower_ctx *ctx, struct lower_frame *frame, plan_ref list, struct lower_subs *subs);
cn_status gr_path_expr(struct lower_ctx *ctx, const struct lower_row *row, plan_ref *out);
cn_status gr_tag_find(struct lower_ctx *ctx, const struct lower_row *row, plan_ref name, uint32_t *col);
cn_status gr_tag_add(struct lower_ctx *ctx, struct lower_row *row, plan_ref name, uint32_t col, uint8_t kind);
cn_status gr_repeat_row(struct lower_ctx *ctx, const struct lower_row *outer, bool bulk, plan_ref body_names,
                        struct lower_row *out, plan_ref *items);
cn_status gr_apply(struct lower_ctx *ctx, struct lower_frame *frame, plan_ref inner, uint8_t join_kind);
cn_status gr_aggregate(struct lower_ctx *ctx, struct lower_frame *frame, plan_ref keys, plan_ref items,
                       struct lower_subs *subs);
cn_status gr_agg_item(struct lower_ctx *ctx, const struct lang_ast *site, const char *name, const plan_ref *args,
                      uint32_t argc, plan_ref *out);

/* steps */
uint64_t gr_step_end(struct plan_arena *arena, plan_ref list, uint64_t index, uint64_t end, uint16_t keyword);
/* A named argument of a withStrategies() call: its value node, or 0 when the call does not give it. */
cn_status gr_strategy_arg(struct lower_ctx *ctx, plan_ref strategy, const char *key, plan_ref *value);
/* The infix and() and or() of a chain, from index from on, as the filters for which they stand. */
cn_status gr_connective(struct lower_ctx *ctx, plan_ref *list, uint64_t from, uint64_t *end);
/* The chain list from index `from` on, with the strategies' filters after each step that reads or adds elements. */
cn_status gr_expand(struct lower_ctx *ctx, plan_ref subgraph, plan_ref partition, plan_ref *list, uint64_t from,
                    uint64_t *end);
cn_status gr_step(struct step_ctx *step);
cn_status gr_terminal(struct lower_ctx *ctx, struct lower_frame *frame, const struct lang_ast *call);

#endif
