/* Gremlin lowering internals: the traverser row, the frame stack of nested traversals, and the helpers the step
 * files share. */
#ifndef CN_LANG_GREMLIN_LOWER_INTERNAL_H
#define CN_LANG_GREMLIN_LOWER_INTERNAL_H

#include "gremlin_internal.h"

/* What the current column holds. */
enum : uint8_t { CUR_NODE = 1, CUR_RELATIONSHIP, CUR_VALUE };

/* What a nested traversal hands back: one value for a SUBQUERY, [current, path?, sack?, loops?] for an Apply branch,
 * that and the parent's tags for a repeat body. */
enum : uint8_t { HAND_SUB = 1, HAND_BRANCH, HAND_BODY };

/* An as() label, newest first; never changed once made, so frames can share the chain. */
struct lower_tag {
    plan_ref below;
    plan_ref name; /* plan_name */
    uint32_t col;
    uint8_t kind;
    uint8_t pad[3];
};

/* One column of the path, newest first. */
struct lower_step_col {
    plan_ref below;
    uint32_t col;
    uint32_t pad;
};

/* The traverser row: where the current value, the path, the sack, the loop counter and the tags live. */
struct lower_row {
    uint32_t n_cols;
    uint32_t cur_col;
    uint32_t path_col;  /* a list value of the path before path_cols, or PLAN_COL_NONE */
    uint32_t sack_col;  /* PLAN_COL_NONE without withSack() */
    uint32_t loops_col; /* PLAN_COL_NONE outside a repeat() body that counts */
    uint8_t cur_kind;
    uint8_t track_path;
    uint8_t pad[2];
    plan_ref path_cols; /* lower_step_col chain */
    plan_ref tags;      /* lower_tag chain */
};

/* A nested traversal a waiting step asked for, and how its frame starts and ends. */
struct lower_request {
    plan_ref arg;        /* the nested chain's last call */
    plan_ref prefix;     /* a filter expression right after the Argument, or 0 */
    plan_ref start_expr; /* the start value, projected after the Argument, or 0 */
    uint32_t start_col;  /* the start column, or PLAN_COL_NONE for the parent's current one */
    uint32_t end_eq_col; /* keep only rows whose last value equals this column, or PLAN_COL_NONE */
    uint64_t trim;       /* steps dropped from the chain's end */
    uint32_t role;
    uint32_t extra_cols; /* columns the Argument receives after that row: the Repeat's mark columns */
    uint8_t hand;
    uint8_t in_body;  /* the frame starts from the Repeat's row, as the body does */
    uint8_t together; /* the Argument holds every traverser's row as one list, which the frame unrolls */
    uint8_t pad;
};

/* A finished nested traversal: its plan, for the request of the same arg and role. */
struct lower_done {
    plan_ref arg;
    plan_ref plan;
    uint32_t role;
    uint32_t pad;
};

/* One chain being lowered: calls list[next, end) remain; current is the plan so far. */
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
    uint8_t keep_lost; /* a step restarted the row, so the kept columns hand back null */
    uint8_t pad[5];
    uint64_t step_end;                       /* the waiting step's end: the call after its modulators */
    plan_ref requests;                       /* the waiting step's lower_request list */
    plan_ref done;                           /* the waiting step's lower_done list */
    plan_ref pre_until, pre_emit, pre_times; /* repeat() modulators written before it */
    plan_ref effects;                        /* the side-effect collections known here, a lower_effect chain */
    plan_ref sack_init;                      /* withSack()'s initial value, until the spawn step uses it */
    plan_ref stage_tags;                     /* match(): the tags before its first pattern */
    uint32_t stage;                          /* the round of a step lowered in several rounds */
    uint32_t keep_cols;                      /* a together branch hands back the row's first keep_cols columns */
};

/* A side-effect collection: its name, its kind ("list", "group", ...) and withSideEffect()'s initial value. */
struct lower_effect {
    plan_ref below;
    plan_ref name;
    plan_ref init;
    char kind[16];
};

/* The lowering of one query. */
struct lower_ctx {
    struct lang_parser *parser;
    struct plan_arena *arena;
    struct binder *binder; /* null: no registry function binds */
    struct gremlin_state *state;
    uint64_t graph;
    const struct lang_ast *call; /* the step being lowered, where registry errors point */
};

/* The step being lowered: call at list[index], its modulators up to step_end. In the planning pass the step only
 * asks for its nested traversals; in the building pass it finds them finished and builds its operators. */
struct lower_subs;
struct step_ctx {
    struct lower_ctx *ctx;
    struct lower_frame *frame;
    plan_ref call_ref;
    struct lang_ast call;
    uint64_t index;
    bool planning;
    bool again; /* the building pass asks for another round of the same step */
    uint8_t pad[2];
    uint32_t pred_args; /* where(): the predicate arguments resolved so far, which pick their by() */
    /* where(): a predicate argument names a step label or a side effect; *collection when it is a collection */
    cn_status (*pred_arg)(struct step_ctx *step, plan_ref arg, struct lower_subs *subs, plan_ref *out,
                          bool *collection);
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
cn_status gr_read(struct plan_arena *arena, plan_ref ref, void *out, uint32_t bytes);
cn_status gr_write(struct plan_arena *arena, plan_ref ref, const void *source, uint32_t bytes);
cn_status gr_new(struct plan_arena *arena, const void *record, uint32_t bytes, plan_ref *out);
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
cn_status gr_name_of(struct lower_ctx *ctx, plan_ref ref, uint8_t kind, plan_ref *out);
cn_status gr_name_or_null(struct lower_ctx *ctx, plan_ref ref, uint8_t kind, plan_ref *out);
/* The parameter's index in the statement's list, added on first use, and its name record. */
cn_status gr_param_index(struct lower_ctx *ctx, const struct lang_ast *ast, uint64_t *index, plan_ref *name);
cn_status gr_raw_name(struct lower_ctx *ctx, uint64_t offset, uint64_t len, uint8_t kind, plan_ref *out);
/* A name record of the bytes a source reads, of any length; pos places an error. */
cn_status gr_name_src(struct lower_ctx *ctx, const struct base_src *src, uint8_t kind, uint64_t pos, plan_ref *out);
bool gr_name_equal(struct lower_ctx *ctx, plan_ref a_name, plan_ref b_name);
cn_status gr_sub(struct plan_arena *arena, struct lower_subs *subs, plan_ref plan, uint8_t oper, plan_ref *out);
cn_status gr_call_expr(struct lower_ctx *ctx, const struct lang_ast *site, const char *name, const plan_ref *args,
                       uint32_t argc, plan_ref *out);
cn_status gr_call_list(struct lower_ctx *ctx, const struct lang_ast *site, const char *name, plan_ref args, plan_ref *out);
/* Argument, then the rows listed in its column 0 one by one, each item's n_cols values back in columns 0 to n_cols-1:
 * how a branch that runs over all traversers together starts. */
cn_status gr_unroll(struct lower_ctx *ctx, uint32_t n_cols, plan_ref *out);
/* After an Apply or Repeat whose inner rows are [current, path?, sack?, loops?] from column base; and their count. */
cn_status gr_adopt_branch(struct lower_ctx *ctx, struct lower_row *row, uint32_t base, uint8_t kind);
uint32_t gr_branch_width(const struct lower_row *row);
/* An ordered Union of the plans in branches, each giving width columns. */
cn_status gr_union(struct lower_ctx *ctx, plan_ref branches, uint32_t width, plan_ref *out);
cn_status gr_func_id(struct lower_ctx *ctx, const struct lang_ast *site, const char *name, uint32_t argc, uint32_t *id);

/* syntax tree reading */
cn_status gr_arg(struct plan_arena *arena, const struct lang_ast *call, uint64_t index, plan_ref *out);
cn_status gr_args(struct plan_arena *arena, const struct lang_ast *call, uint64_t *out);
uint8_t gr_slot(const struct lang_ast *call, uint64_t index);
bool gr_is_traversal(struct plan_arena *arena, plan_ref ref);
cn_status gr_enum(struct plan_arena *arena, plan_ref ref, uint8_t group, uint16_t *member);
/* A string literal as a name record of kind; is_string false, and no record, for any other node. */
cn_status gr_string_name(struct lower_ctx *ctx, plan_ref ref, uint8_t kind, bool *is_string, plan_ref *out);
cn_status gr_integer(struct lower_ctx *ctx, plan_ref ref, int64_t *out, bool *is_integer);
cn_status gr_chain(struct plan_arena *arena, plan_ref last, plan_ref *list, uint64_t *from, uint64_t *end);

/* values and predicates; a nested traversal argument is a SUBQUERY VALUE of the step's child of that arg and role */
cn_status gr_value(struct step_ctx *step, plan_ref ref, uint32_t role, struct lower_subs *subs, plan_ref *out);
cn_status gr_predicate(struct step_ctx *step, plan_ref value, plan_ref pred, struct lower_subs *subs, plan_ref *out);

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
cn_status gr_repeat_row(struct lower_ctx *ctx, const struct lower_row *outer, struct lower_row *out, plan_ref *items);
cn_status gr_apply(struct lower_ctx *ctx, struct lower_frame *frame, plan_ref inner, uint8_t join_kind);
cn_status gr_aggregate(struct lower_ctx *ctx, struct lower_frame *frame, plan_ref keys, plan_ref items,
                       struct lower_subs *subs);
cn_status gr_agg_item(struct lower_ctx *ctx, const struct lang_ast *site, const char *name, const plan_ref *args,
                      uint32_t argc, plan_ref *out);

/* steps */
uint64_t gr_step_end(struct plan_arena *arena, plan_ref list, uint64_t index, uint64_t end, uint16_t keyword);
cn_status gr_step(struct step_ctx *step);
cn_status gr_terminal(struct lower_ctx *ctx, struct lower_frame *frame, const struct lang_ast *call);

#endif
