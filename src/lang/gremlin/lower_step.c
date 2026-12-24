/* Gremlin steps into plan operators. Each step runs twice: a planning pass that only asks for its nested traversals
 * (gr_child), then a building pass that finds them lowered and builds its operators. A step that needs no nested
 * traversal also builds in the second pass. Steps whose meaning is a value function or an aggregate bind a registry
 * entry named after the step (gr_func_id). */
#include "lower_internal.h"

#include "fmt.h"

#include <stdio.h>
#include <string.h>

enum : uint32_t { ROLE_BY = 1000, ROLE_OPTION = 2000, ROLE_EXISTS = 3000, ROLE_FROM = 4000, ROLE_TO = 4001 };

#define BUILDING(step)                                                                                                 \
    do {                                                                                                               \
        if ((step)->planning) return CN_OK;                                                                            \
    } while (0)

/* Modulators */

static bool is_modulator(uint16_t step, uint16_t keyword)
{
    switch (keyword) {
    case GREMLIN_KW_BY:
    case GREMLIN_KW_WITH:
    case GREMLIN_KW_FROM: return true;
    case GREMLIN_KW_TO: // to(direction, labels) is a step of its own
        return step == GREMLIN_KW_ADDE || step == GREMLIN_KW_PATH || step == GREMLIN_KW_SIMPLEPATH ||
               step == GREMLIN_KW_CYCLICPATH;
    case GREMLIN_KW_OPTION:
        return step == GREMLIN_KW_CHOOSE || step == GREMLIN_KW_BRANCH || step == GREMLIN_KW_MERGEV ||
               step == GREMLIN_KW_MERGEE;
    case GREMLIN_KW_TIMES:
    case GREMLIN_KW_UNTIL:
    case GREMLIN_KW_EMIT: return step == GREMLIN_KW_REPEAT;
    case GREMLIN_KW_READ:
    case GREMLIN_KW_WRITE: return step == GREMLIN_KW_IO;
    default: return false;
    }
}

uint64_t gr_step_end(struct plan_arena *arena, plan_ref list, uint64_t index, uint64_t end, uint16_t keyword)
{
    uint64_t next = index + 1;
    for (; next < end; next++) {
        plan_ref ref = 0;
        struct lang_ast ast;
        if (plan_list_get(arena, list, next, &ref) != CN_OK || gremlin_ast_get(arena, ref, &ast) != CN_OK) break;
        if (!is_modulator(keyword, ast.op)) break;
    }
    return next;
}

/* The n-th modulator of keyword after the step; *found is false when there is none. */
static cn_status modulator(struct step_ctx *step, uint16_t keyword, uint32_t n, plan_ref *ref, struct lang_ast *out,
                           bool *found)
{
    *found = false;
    uint32_t seen = 0;
    for (uint64_t i = step->index + 1; i < step->frame->step_end; i++) {
        CN_TRY(plan_list_get(step->ctx->arena, step->frame->list, i, ref));
        CN_TRY(gremlin_ast_get(step->ctx->arena, *ref, out));
        if (out->op != keyword) continue;
        if (seen++ == n) {
            *found = true;
            return CN_OK;
        }
    }
    return CN_OK;
}

static cn_status count_modulators(struct step_ctx *step, uint16_t keyword, uint32_t *count)
{
    *count = 0;
    for (uint64_t i = step->index + 1; i < step->frame->step_end; i++) {
        plan_ref ref = 0;
        struct lang_ast ast;
        CN_TRY(plan_list_get(step->ctx->arena, step->frame->list, i, &ref));
        CN_TRY(gremlin_ast_get(step->ctx->arena, ref, &ast));
        if (ast.op == keyword) (*count)++;
    }
    return CN_OK;
}

/* Small helpers */

static cn_status arg_of(struct step_ctx *step, uint64_t index, plan_ref *out)
{
    return gr_arg(step->ctx->arena, &step->call, index, out);
}

static uint64_t arg_count(struct step_ctx *step)
{
    uint64_t args = 0;
    (void)gr_args(step->ctx->arena, &step->call, &args);
    return args;
}

static bool has_scope_local(struct step_ctx *step)
{
    if (arg_count(step) == 0 || gr_slot(&step->call, 0) != GREMLIN_SLOT_TRAVERSAL_SCOPE) return false;
    plan_ref arg = 0;
    uint16_t member = 0;
    if (arg_of(step, 0, &arg) != CN_OK || gr_enum(step->ctx->arena, arg, GREMLIN_ENUM_SCOPE, &member) != CN_OK)
        return false;
    return member == GREMLIN_KW_LOCAL;
}

static cn_status step_name(struct step_ctx *step, char *name, uint32_t cap)
{
    CN_TRY(gremlin_text(step->ctx->parser, step->call.offset, step->call.len, name, cap));
    char *paren = strchr(name, '(');
    if (paren != nullptr) *paren = '\0';
    return CN_OK;
}

static cn_status prop_of(struct lower_ctx *ctx, plan_ref subject, plan_ref name, plan_ref *out)
{
    CN_TRY(gr_expr(ctx->arena, PLAN_EXPR_PROP, 0, PLAN_ID_ANY, name, out));
    return gr_expr_child(ctx->arena, *out, subject);
}

static cn_status col_prop(struct lower_ctx *ctx, uint32_t col, plan_ref key, plan_ref *out)
{
    plan_ref name = 0, subject = 0;
    CN_TRY(gr_name_of(ctx, key, FMT_NAME_PROPERTY, &name));
    CN_TRY(gr_column(ctx->arena, col, &subject));
    return prop_of(ctx, subject, name, out);
}

static cn_status call1(struct step_ctx *step, const char *name, plan_ref arg, plan_ref *out)
{
    return gr_call_expr(step->ctx, &step->call, name, &arg, 1, out);
}

/* The value of T.id, T.label, T.key, or T.value of subject. */
static cn_status token_value(struct step_ctx *step, uint16_t member, plan_ref subject, plan_ref *out)
{
    const char *name = member == GREMLIN_KW_ID      ? "id"
                       : member == GREMLIN_KW_LABEL ? "label"
                       : member == GREMLIN_KW_KEY   ? "key"
                                                    : "value";
    return call1(step, name, subject, out);
}

/* by() modulators */

/* What the row holds in column col: CUR_VALUE unless it is known to be an element. */
static cn_status col_kind(struct lower_ctx *ctx, const struct lower_row *row, uint32_t col, uint8_t *kind)
{
    *kind = col == row->cur_col ? row->cur_kind : CUR_VALUE;
    for (plan_ref ref = row->tags; ref != 0 && col != row->cur_col;) {
        struct lower_tag tag;
        CN_TRY(plan_arena_read(ctx->arena, ref, &tag, sizeof tag));
        if (tag.col == col) {
            *kind = tag.kind;
            break;
        }
        ref = tag.below;
    }
    return CN_OK;
}

/* The expression gives unbound where it would give null for having nothing. */
static cn_status unbound_on_miss(struct plan_arena *arena, plan_ref ref)
{
    struct plan_expr expr;
    CN_TRY(plan_arena_read(arena, ref, &expr, sizeof expr));
    expr.flags = PLAN_CASE_UNBOUND_ON_MISS;
    return plan_arena_write(arena, ref, &expr, sizeof expr);
}

/* What by(key) gives on subject beside value, the property of that name: *given is unbound if there is none, and *there
 * tests it. A property stored as null is there. */
static cn_status prop_given(struct step_ctx *step, plan_ref value, plan_ref subject, plan_ref key,
                            struct lower_subs *subs, plan_ref *given, plan_ref *there)
{
    struct plan_arena *arena = step->ctx->arena;
    plan_ref args[3] = {value, subject, 0}, some = 0;
    CN_TRY(gr_value(step, key, 0, subs, &args[2]));
    CN_TRY(gr_call_expr(step->ctx, &step->call, "by:value", args, 3, given));
    CN_TRY(call1(step, "by:there", *given, there));
    // Only a null is worth the call.
    CN_TRY(gr_expr2(arena, PLAN_EXPR_IS_NULL, 1, value, 0, &some));
    return gr_expr2(arena, PLAN_EXPR_OR, 0, some, *there, there);
}

/* select(keys) or select(values) of the subject: of a map entry, which has one key, that key and not a list. */
static cn_status column_value(struct step_ctx *step, uint16_t member, plan_ref subject, uint32_t subject_col,
                              plan_ref *out)
{
    const struct lower_row *row = &step->frame->row;
    plan_ref parts[2] = {subject, 0};
    if (subject_col != PLAN_COL_NONE && row->unfold_source != 0 && row->unfold_result == subject_col + 1)
        CN_TRY(gr_column(step->ctx->arena, row->unfold_source - 1, &parts[1]));
    return gr_call_expr(step->ctx, &step->call, member == GREMLIN_KW_KEYS ? "select:keys" : "select:values", parts,
                        parts[1] == 0 ? 1 : 2, out);
}

/* The value a by() modulator gives for the subject column, and its order. role tells its nested traversal apart.
 * step->by_there and step->by_given tell a by() that gives null from one that gives nothing, unless
 * ProductiveByStrategy makes them one. */
static cn_status by_value(struct step_ctx *step, const struct lang_ast *by_mod, uint32_t role, uint32_t subject_col,
                          struct lower_subs *subs, plan_ref *out, bool *descending, bool *shuffle)
{
    struct lower_ctx *ctx = step->ctx;
    struct plan_arena *arena = ctx->arena;
    *descending = false;
    if (shuffle != nullptr) *shuffle = false;
    // With no subject column, *out holds the expression of the subject.
    plan_ref subject = *out;
    if (subject_col != PLAN_COL_NONE) CN_TRY(gr_column(arena, subject_col, &subject));
    *out = step->by_given = subject;
    step->by_there = 0;
    if (by_mod == nullptr) return CN_OK;
    uint64_t args = 0;
    CN_TRY(gr_args(arena, by_mod, &args));
    for (uint64_t i = 0; i < args; i++) {
        plan_ref arg = 0;
        CN_TRY(gr_arg(arena, by_mod, i, &arg));
        uint16_t member = 0;
        CN_TRY(gr_enum(arena, arg, GREMLIN_ENUM_ORDER, &member));
        if (member != 0) {
            *descending = member == GREMLIN_KW_DESC || member == GREMLIN_KW_DECR;
            if (shuffle != nullptr) *shuffle = member == GREMLIN_KW_SHUFFLE;
            continue;
        }
        CN_TRY(gr_enum(arena, arg, GREMLIN_ENUM_T, &member));
        if (member != 0) {
            CN_TRY(token_value(step, member, subject, out));
            step->by_given = *out;
            continue;
        }
        CN_TRY(gr_enum(arena, arg, GREMLIN_ENUM_COLUMN, &member));
        if (member != 0) {
            CN_TRY(column_value(step, member, subject, subject_col, out));
            step->by_given = *out;
            continue;
        }
        if (gr_is_traversal(arena, arg)) {
            struct lower_request request = gr_request_of(arg, role, HAND_SUB);
            request.start_col = subject_col;
            if (subject_col == PLAN_COL_NONE) request.start_expr = subject;
            request.extra_cols = subs->count; // the earlier sub-plans' columns, placed before this one's Apply
            plan_ref plan = 0;
            CN_TRY(gr_child(step, &request, &plan));
            if (step->planning) {
                subs->count++;
                continue;
            }
            CN_TRY(gr_sub(arena, subs, plan, PLAN_SUBQUERY_VALUE, out));
            step->by_given = *out;
            if (step->frame->productive) continue;
            CN_TRY(unbound_on_miss(arena, *out));
            CN_TRY(call1(step, "by:there", *out, &step->by_there));
            continue;
        }
        bool is_string = false;
        plan_ref name = 0;
        CN_TRY(gr_string_name(ctx, arg, FMT_NAME_PROPERTY, &is_string, &name));
        if (is_string) {
            CN_TRY(prop_of(ctx, subject, name, out));
            step->by_given = *out;
            if (step->frame->productive) continue;
            CN_TRY(prop_given(step, *out, subject, arg, subs, &step->by_given, &step->by_there));
            continue;
        }
        return gr_unsupported(ctx, by_mod);
    }
    return CN_OK;
}

/* The nth by() modulator, round robin over their count, or null when there are none. */
static cn_status by_at(struct step_ctx *step, uint32_t nth, struct lang_ast *out, const struct lang_ast **by_mod)
{
    uint32_t count = 0;
    CN_TRY(count_modulators(step, GREMLIN_KW_BY, &count));
    *by_mod = nullptr;
    if (count == 0) return CN_OK;
    plan_ref ref = 0;
    bool found = false;
    CN_TRY(modulator(step, GREMLIN_KW_BY, nth % count, &ref, out, &found));
    if (found) *by_mod = out;
    return CN_OK;
}

/* Spawn and navigation */

static cn_status spawned(struct step_ctx *step)
{
    struct lower_frame *frame = step->frame;
    if (frame->sack_init == 0) return CN_OK;
    struct plan_project record = {.keep_input = 1};
    CN_TRY(plan_list_append(step->ctx->arena, &record.items, frame->sack_init));
    CN_TRY(gr_node(step->ctx->arena, PLAN_OP_PROJECT, frame->current, sizeof record, &record, &frame->current));
    frame->row.sack_col = frame->row.n_cols++;
    frame->sack_init = 0;
    return CN_OK;
}

/* V(ids...) and E(ids...): a Scan, which runs per traverser in the middle of a traversal. */
static cn_status lower_scan(struct step_ctx *step)
{
    struct lower_ctx *ctx = step->ctx;
    struct lower_frame *frame = step->frame;
    struct lower_subs subs = {0};
    plan_ref ids = 0;
    uint64_t args = arg_count(step);
    if (args == 1) {
        plan_ref arg = 0;
        CN_TRY(arg_of(step, 0, &arg));
        CN_TRY(gr_id_list(step, arg, &subs, &ids));
    }
    if (args > 0 && ids == 0) {
        CN_TRY(gr_expr(ctx->arena, PLAN_EXPR_LIST, 0, 0, 0, &ids));
        for (uint64_t i = 0; i < args; i++) {
            plan_ref arg = 0, value = 0;
            CN_TRY(arg_of(step, i, &arg));
            CN_TRY(gr_value(step, arg, (uint32_t)i, &subs, &value));
            CN_TRY(gr_expr_child(ctx->arena, ids, value));
        }
    }
    BUILDING(step);
    bool edges = step->call.op == GREMLIN_KW_E;
    uint8_t kind = edges ? CUR_RELATIONSHIP : CUR_NODE;
    struct plan_scan record = {.element = edges ? PLAN_ELEMENT_RELATIONSHIP : PLAN_ELEMENT_NODE, .graph = ctx->graph};
    plan_ref scan = 0;
    bool spawn = frame->current == 0;
    // A Scan in the middle numbers its own row: the Join after it puts that row after the left columns.
    record.out_col = 0;
    CN_TRY(gr_node(ctx->arena, PLAN_OP_SCAN, 0, sizeof record, &record, &scan));
    if (spawn) {
        frame->current = scan;
        frame->row.n_cols = 1;
        CN_TRY(gr_set_current(ctx, frame, 0, kind));
    } else {
        struct plan_join join = {0};
        plan_ref node = 0;
        CN_TRY(gr_node(ctx->arena, PLAN_OP_JOIN, frame->current, sizeof join, &join, &node));
        CN_TRY(plan_node_child_add(ctx->arena, node, scan));
        CN_TRY(gr_node_flags(ctx->arena, node, 0, PLAN_JOIN_CROSS));
        frame->current = node;
        CN_TRY(gr_set_current(ctx, frame, frame->row.n_cols++, kind));
    }
    if (ids != 0) {
        plan_ref cur = 0, id = 0, test = 0;
        CN_TRY(gr_cur(ctx, frame, &cur));
        CN_TRY(call1(step, "id", cur, &id));
        CN_TRY(gr_id_given(step, &ids));
        CN_TRY(gr_expr2(ctx->arena, PLAN_EXPR_IN, 0, id, ids, &test));
        CN_TRY(gr_filter(ctx, frame, test, &subs));
    }
    return spawn ? spawned(step) : CN_OK;
}

static cn_status lower_inject(struct step_ctx *step)
{
    struct lower_ctx *ctx = step->ctx;
    struct lower_frame *frame = step->frame;
    uint64_t args = arg_count(step);
    struct plan_values record = {.n_rows = (uint32_t)args, .n_cols = 1};
    struct lower_subs subs = {0};
    for (uint64_t i = 0; i < args; i++) {
        plan_ref arg = 0, value = 0, row = 0;
        CN_TRY(arg_of(step, i, &arg));
        CN_TRY(gr_value(step, arg, (uint32_t)i, &subs, &value));
        CN_TRY(plan_list_append(ctx->arena, &row, value));
        CN_TRY(plan_list_append(ctx->arena, &record.rows, row));
    }
    BUILDING(step);
    plan_ref values = 0;
    CN_TRY(gr_node(ctx->arena, PLAN_OP_VALUES, 0, sizeof record, &record, &values));
    if (frame->current == 0 || frame->row.cur_col == PLAN_COL_NONE) {
        // The start of the traversal, or a branch of g.union() that has no traverser: only the values.
        bool start = frame->current == 0;
        frame->current = values;
        frame->row = (struct lower_row){.n_cols = 1,
                                        .path_col = PLAN_COL_NONE,
                                        .sack_col = PLAN_COL_NONE,
                                        .loops_col = PLAN_COL_NONE,
                                        .track_path = frame->row.track_path};
        if (!start) frame->keep_lost = 1;
        CN_TRY(gr_set_current(ctx, frame, 0, CUR_VALUE));
        return start ? spawned(step) : CN_OK;
    }
    // In the middle of a traversal, the injected values come before the traversers, but a nested traversal's own
    // traverser comes first; the row restarts.
    plan_ref items = 0, cur = 0, branches = 0;
    struct plan_node *first = nullptr;
    CN_TRY(plan_node_pin(ctx->arena, frame->current, &first));
    bool nested = first->op == PLAN_OP_ARGUMENT;
    plan_node_unpin(ctx->arena, frame->current);
    CN_TRY(gr_cur(ctx, frame, &cur));
    CN_TRY(plan_list_append(ctx->arena, &items, cur));
    uint32_t width = 1;
    if (frame->row.track_path) {
        plan_ref path = 0, col = 0, single = 0;
        CN_TRY(gr_path_expr(ctx, &frame->row, &path));
        CN_TRY(plan_list_append(ctx->arena, &items, path));
        CN_TRY(gr_column(ctx->arena, 0, &col));
        CN_TRY(gr_expr2(ctx->arena, PLAN_EXPR_LIST, 0, col, 0, &single));
        struct plan_project inject = {0};
        CN_TRY(plan_list_append(ctx->arena, &inject.items, col));
        CN_TRY(plan_list_append(ctx->arena, &inject.items, single));
        CN_TRY(gr_node(ctx->arena, PLAN_OP_PROJECT, values, sizeof inject, &inject, &values));
        width = 2;
    }
    struct plan_project narrow = {.items = items};
    CN_TRY(gr_node(ctx->arena, PLAN_OP_PROJECT, frame->current, sizeof narrow, &narrow, &frame->current));
    CN_TRY(plan_list_append(ctx->arena, &branches, nested ? frame->current : values));
    CN_TRY(plan_list_append(ctx->arena, &branches, nested ? values : frame->current));
    CN_TRY(gr_union(ctx, branches, width, &frame->current));
    struct lower_row row = {.n_cols = width,
                            .path_col = width == 2 ? 1 : PLAN_COL_NONE,
                            .sack_col = PLAN_COL_NONE,
                            .loops_col = PLAN_COL_NONE,
                            .track_path = frame->row.track_path};
    frame->row = row;
    frame->keep_lost = 1;
    frame->row.cur_col = 0;
    frame->row.cur_kind = CUR_VALUE;
    return CN_OK;
}

static cn_status next_step(struct step_ctx *step, struct lang_ast *next)
{
    struct lower_frame *frame = step->frame;
    *next = (struct lang_ast){0};
    if (frame->step_end == frame->end) return CN_OK;
    plan_ref ref = 0;
    CN_TRY(plan_list_get(step->ctx->arena, frame->list, frame->step_end, &ref));
    return gremlin_ast_get(step->ctx->arena, ref, next);
}

/* A barrier or seeded shuffle observes edge insertion order within each traverser, with outgoing edges before incoming
 * ones. */
static cn_status ordered_expand(struct step_ctx *step, struct plan_expand expand)
{
    struct lower_ctx *ctx = step->ctx;
    struct plan_arena *arena = ctx->arena;
    struct lower_frame *frame = step->frame;
    struct plan_apply apply = {.mark_col = PLAN_COL_NONE};
    CN_TRY(plan_list_append(arena, &apply.arguments, expand.from_col));
    expand.from_col = 0;
    expand.rel_col = 1;
    expand.to_col = 2;
    plan_ref plan = 0, edge = 0, node = 0;
    CN_TRY(plan_node_new(arena, PLAN_OP_ARGUMENT, &plan));
    CN_TRY(gr_node(arena, PLAN_OP_EXPAND, plan, sizeof expand, &expand, &plan));
    CN_TRY(gr_column(arena, 1, &edge));
    CN_TRY(gr_column(arena, 2, &node));
    struct plan_sort sort = {0};
    if (expand.direction == PLAN_DIR_BOTH) {
        plan_ref source = 0, near = 0, key = 0;
        struct plan_sort_key side = {.descending = 1};
        CN_TRY(call1(step, "outV", edge, &source));
        CN_TRY(gr_column(arena, 0, &near));
        CN_TRY(gr_expr2(arena, PLAN_EXPR_COMPARE, PLAN_CMP_EQ, source, near, &side.expr));
        CN_TRY(plan_arena_new(arena, &side, sizeof side, &key));
        CN_TRY(plan_list_append(arena, &sort.keys, key));
    }
    struct plan_sort_key id = {0};
    plan_ref key = 0;
    CN_TRY(call1(step, "id", edge, &id.expr));
    CN_TRY(plan_arena_new(arena, &id, sizeof id, &key));
    CN_TRY(plan_list_append(arena, &sort.keys, key));
    CN_TRY(gr_node(arena, PLAN_OP_SORT, plan, sizeof sort, &sort, &plan));
    struct plan_project project = {0};
    CN_TRY(plan_list_append(arena, &project.items, edge));
    CN_TRY(plan_list_append(arena, &project.items, node));
    CN_TRY(gr_node(arena, PLAN_OP_PROJECT, plan, sizeof project, &project, &plan));
    CN_TRY(gr_node(arena, PLAN_OP_APPLY, frame->current, sizeof apply, &apply, &frame->current));
    CN_TRY(plan_node_child_add(arena, frame->current, plan));
    return gr_node_flags(arena, frame->current, PLAN_NODE_ONE_ROW_PER_CHUNK, PLAN_JOIN_INNER);
}

static cn_status lower_expand(struct step_ctx *step, uint8_t direction, bool to_edge, uint64_t first_label)
{
    struct lower_ctx *ctx = step->ctx;
    struct lower_frame *frame = step->frame;
    BUILDING(step);
    struct plan_expand record = {.from_col = frame->row.cur_col,
                                 .rel_col = frame->row.n_cols,
                                 .to_col = frame->row.n_cols + 1,
                                 .direction = direction,
                                 .flags = direction == PLAN_DIR_BOTH ? PLAN_PARAM_LOOP_TWICE : 0,
                                 .graph = ctx->graph};
    uint64_t args = arg_count(step);
    for (uint64_t i = first_label; i < args; i++) {
        plan_ref arg = 0, name = 0, label = 0;
        CN_TRY(arg_of(step, i, &arg));
        CN_TRY(gr_name_or_null(ctx, arg, FMT_NAME_RTYPE, &name));
        if (name == 0) continue; // a null type names no edge
        CN_TRY(gr_expr(ctx->arena, PLAN_EXPR_LABEL, 0, PLAN_ID_ANY, name, &label));
        if (record.types == 0) {
            record.types = label;
            continue;
        }
        CN_TRY(gr_expr2(ctx->arena, PLAN_EXPR_OR, 0, record.types, label, &record.types));
    }
    struct lang_ast next;
    CN_TRY(next_step(step, &next));
    if (next.op == GREMLIN_KW_BARRIER || ctx->seed != 0)
        CN_TRY(ordered_expand(step, record));
    else
        CN_TRY(gr_node(ctx->arena, PLAN_OP_EXPAND, frame->current, sizeof record, &record, &frame->current));
    frame->row.n_cols += 2;
    if (record.types == 0 && args > first_label) {
        plan_ref none = 0;
        CN_TRY(gr_bool(ctx, false, &none));
        CN_TRY(gr_filter(ctx, frame, none, nullptr));
    }
    return gr_set_current(ctx, frame, to_edge ? record.rel_col : record.to_col, to_edge ? CUR_RELATIONSHIP : CUR_NODE);
}

static uint8_t direction_of(uint16_t member)
{
    if (member == GREMLIN_KW_IN || member == GREMLIN_KW_INU) return PLAN_DIR_IN;
    if (member == GREMLIN_KW_BOTH || member == GREMLIN_KW_BOTHU) return PLAN_DIR_BOTH;
    return PLAN_DIR_OUT;
}

/* outV(), inV(), bothV(), otherV() and toV(direction): the end nodes of an edge. */
static cn_status lower_edge_ends(struct step_ctx *step, uint8_t direction, bool other)
{
    struct lower_ctx *ctx = step->ctx;
    struct lower_frame *frame = step->frame;
    BUILDING(step);
    plan_ref cur = 0, value = 0;
    CN_TRY(gr_cur(ctx, frame, &cur));
    if (other) {
        plan_ref args[2] = {cur, 0};
        CN_TRY(gr_path_expr(ctx, &frame->row, &args[1]));
        CN_TRY(gr_call_expr(ctx, &step->call, "otherV", args, 2, &value));
        return gr_project(ctx, frame, value, nullptr, CUR_NODE);
    }
    if (direction == PLAN_DIR_BOTH) {
        CN_TRY(call1(step, "bothV", cur, &value));
        CN_TRY(gr_unwind(ctx, frame, value, nullptr));
        frame->row.cur_kind = CUR_NODE;
        return CN_OK;
    }
    CN_TRY(call1(step, direction == PLAN_DIR_OUT ? "outV" : "inV", cur, &value));
    return gr_project(ctx, frame, value, nullptr, CUR_NODE);
}

/* Filters */

/* One label name, ORed into any: the element has that label or one of the others. A null name adds nothing. */
static cn_status label_any(struct step_ctx *step, plan_ref arg, plan_ref *any)
{
    struct lower_ctx *ctx = step->ctx;
    struct lower_frame *frame = step->frame;
    plan_ref name = 0, label = 0;
    CN_TRY(gr_name_or_null(ctx, arg, frame->row.cur_kind == CUR_RELATIONSHIP ? FMT_NAME_RTYPE : FMT_NAME_LABEL, &name));
    if (name == 0) return CN_OK;
    CN_TRY(gr_expr(ctx->arena, PLAN_EXPR_LABEL, 0, PLAN_ID_ANY, name, &label));
    if (*any == 0) {
        *any = label;
        return CN_OK;
    }
    return gr_expr2(ctx->arena, PLAN_EXPR_OR, 0, *any, label, any);
}

/* A label test on a set of labels: a name or P.eq / P.within passes an element with one of the names as a label, and
 * P.neq / P.without passes one with none of them. Other predicates leave found false and compare the joined label
 * text. */
static cn_status label_membership(struct step_ctx *step, plan_ref column, plan_ref pred, plan_ref *test, bool *found)
{
    struct plan_arena *arena = step->ctx->arena;
    plan_ref list = 0, ref = 0, labels = 0;
    uint64_t from = 0, end = 0;
    struct lang_ast call;
    *found = false;
    CN_TRY(gr_chain(arena, pred, &list, &from, &end));
    CN_TRY(plan_list_get(arena, list, 0, &ref));
    CN_TRY(gremlin_ast_get(arena, ref, &call));
    uint64_t head = 0;
    if (call.op == GREMLIN_KW_P) {
        head = 1;
        CN_TRY(plan_list_get(arena, list, 1, &ref));
        CN_TRY(gremlin_ast_get(arena, ref, &call));
    }
    if (call.op == GREMLIN_KW_TEXTP || end != head + 1) return CN_OK;
    bool bare = (call.flags & GREMLIN_CALL_PARENS) == 0;
    if (bare && head != 0) return CN_OK;
    uint16_t op = bare ? GREMLIN_KW_EQ : call.op;
    if (op != GREMLIN_KW_EQ && op != GREMLIN_KW_NEQ && op != GREMLIN_KW_WITHIN && op != GREMLIN_KW_WITHOUT)
        return CN_OK;
    if (bare) {
        CN_TRY(label_any(step, ref, &labels));
    } else {
        uint64_t n = 0;
        CN_TRY(gr_args(arena, &call, &n));
        for (uint64_t i = 0; i < n; i++) {
            plan_ref arg = 0;
            CN_TRY(gr_arg(arena, &call, i, &arg));
            CN_TRY(label_any(step, arg, &labels));
        }
    }
    if (labels == 0) return CN_OK;
    CN_TRY(gr_expr2(arena, PLAN_EXPR_HAS_LABELS, 0, column, labels, test));
    if (op == GREMLIN_KW_NEQ || op == GREMLIN_KW_WITHOUT) CN_TRY(gr_expr2(arena, PLAN_EXPR_NOT, 0, *test, 0, test));
    *found = true;
    return CN_OK;
}

/* has() in its forms: key; key and a value, predicate or traversal; label, key and value; T and value. A property test
 * also needs the property to exist: a missing value never passes a predicate. */
static cn_status lower_has(struct step_ctx *step)
{
    struct lower_ctx *ctx = step->ctx;
    struct plan_arena *arena = ctx->arena;
    struct lower_frame *frame = step->frame;
    uint64_t args = arg_count(step);
    struct lower_subs subs = {0};
    plan_ref first = 0, cur = 0, subject = 0, test = 0, label_test = 0, present = 0, values = 0;
    CN_TRY(arg_of(step, 0, &first));
    uint64_t value_index = 1;
    CN_TRY(gr_cur(ctx, frame, &cur));
    uint16_t member = 0;
    CN_TRY(gr_enum(arena, first, GREMLIN_ENUM_T, &member));
    if (member != 0) {
        if (args != 2) return gr_unsupported(ctx, &step->call);
        if (member == GREMLIN_KW_LABEL && frame->row.cur_kind != CUR_VALUE) {
            plan_ref pred_arg = 0;
            bool found = false;
            CN_TRY(arg_of(step, 1, &pred_arg));
            CN_TRY(label_membership(step, cur, pred_arg, &test, &found));
            if (found) {
                BUILDING(step);
                return gr_filter(ctx, frame, test, &subs);
            }
        }
        CN_TRY(token_value(step, member, cur, &subject));
    } else {
        plan_ref key = first;
        if (args == 3) {
            plan_ref label = 0;
            CN_TRY(label_any(step, first, &label));
            if (label == 0) {
                CN_TRY(gr_bool(ctx, false, &label_test));
            } else {
                plan_ref column = 0;
                CN_TRY(gr_cur(ctx, frame, &column));
                CN_TRY(gr_expr2(arena, PLAN_EXPR_HAS_LABELS, 0, column, label, &label_test));
            }
            CN_TRY(arg_of(step, 1, &key));
            value_index = 2;
        }
        plan_ref name = 0;
        CN_TRY(gr_name_or_null(ctx, key, FMT_NAME_PROPERTY, &name));
        if (name != 0) {
            CN_TRY(prop_of(ctx, cur, name, &subject));
            // A stored null is a property too, so the test for the property does not depend on its value.
            plan_ref lookup[2] = {cur, 0}, props = 0, size = 0, zero = 0;
            CN_TRY(gr_value(step, key, 0, &subs, &lookup[1]));
            CN_TRY(gr_call_expr(ctx, &step->call, "values", lookup, 2, &props));
            values = props;
            CN_TRY(call1(step, "count:local", props, &size));
            CN_TRY(gr_int(ctx, 0, &zero));
            CN_TRY(gr_expr2(arena, PLAN_EXPR_COMPARE, PLAN_CMP_GT, size, zero, &present));
        } else {
            val_ref none = {.tag = FMT_TAG_NULL}; // a null key is no property
            CN_TRY(gr_const(ctx, step->call.offset, &none, &subject));
            CN_TRY(gr_bool(ctx, false, &present));
        }
    }
    if (args == 1) {
        test = present;
        if (step->call.op == GREMLIN_KW_HASNOT) CN_TRY(gr_expr2(arena, PLAN_EXPR_NOT, 0, present, 0, &test));
    } else {
        plan_ref pred_arg = 0;
        CN_TRY(arg_of(step, value_index, &pred_arg));
        if (gr_is_traversal(arena, pred_arg)) {
            struct lower_request request = gr_request_of(pred_arg, 0, HAND_SUB);
            request.start_expr = subject;
            plan_ref plan = 0;
            CN_TRY(gr_child(step, &request, &plan));
            BUILDING(step);
            CN_TRY(gr_sub(arena, &subs, plan, PLAN_SUBQUERY_EXISTS, &test));
        } else {
            if (values) CN_TRY(gr_expr(arena, PLAN_EXPR_LOCAL, 0, 0, 0, &subject));
            step->id_values = member == GREMLIN_KW_ID;
            cn_status status = gr_predicate(step, subject, pred_arg, &subs, &test);
            step->id_values = false;
            CN_TRY(status);
            if (values) CN_TRY(gr_expr2(arena, PLAN_EXPR_QUANTIFIER, PLAN_QUANT_ANY, values, test, &test));
        }
    }
    if (member == 0 && args > 1) CN_TRY(gr_expr2(arena, PLAN_EXPR_AND, 0, present, test, &test));
    BUILDING(step);
    if (label_test != 0) CN_TRY(gr_expr2(arena, PLAN_EXPR_AND, 0, label_test, test, &test));
    return gr_filter(ctx, frame, test, &subs);
}

/* hasLabel, hasId, hasKey, hasValue: strings or values, or one predicate, on the label, id, key or value. */
static cn_status lower_has_token(struct step_ctx *step, const char *function)
{
    struct lower_ctx *ctx = step->ctx;
    struct plan_arena *arena = ctx->arena;
    struct lower_frame *frame = step->frame;
    uint64_t args = arg_count(step);
    struct lower_subs subs = {0};
    plan_ref cur = 0, subject = 0, test = 0;
    CN_TRY(gr_cur(ctx, frame, &cur));
    plan_ref first = 0;
    if (args > 0) CN_TRY(arg_of(step, 0, &first));
    bool found = false;
    if (args == 1 && step->call.op == GREMLIN_KW_HASLABEL && frame->row.cur_kind != CUR_VALUE) {
        CN_TRY(label_membership(step, cur, first, &test, &found));
    }
    if (found) {
        BUILDING(step);
        return gr_filter(ctx, frame, test, &subs);
    }
    if (step->call.op == GREMLIN_KW_HASLABEL && frame->row.cur_kind == CUR_VALUE) {
        // A value that is not an element has no label, so a null name matches nothing and never reads a label.
        plan_ref labels = 0;
        for (uint64_t i = 0; i < args; i++) {
            plan_ref arg = 0;
            CN_TRY(arg_of(step, i, &arg));
            CN_TRY(label_any(step, arg, &labels));
        }
        if (labels == 0) {
            CN_TRY(gr_bool(ctx, false, &test));
            BUILDING(step);
            return gr_filter(ctx, frame, test, &subs);
        }
    }
    CN_TRY(call1(step, function, cur, &subject));
    const bool ids = step->call.op == GREMLIN_KW_HASID;
    if (args == 1 && gr_slot(&step->call, 0) == GREMLIN_SLOT_TRAVERSAL_PREDICATE) {
        step->id_values = ids;
        cn_status status = gr_predicate(step, subject, first, &subs, &test);
        step->id_values = false;
        CN_TRY(status);
    } else if (step->call.op == GREMLIN_KW_HASLABEL && frame->row.cur_kind != CUR_VALUE) {
        // Label strings test the element's labels directly.
        plan_ref labels = 0;
        for (uint64_t i = 0; i < args; i++) {
            plan_ref arg = 0;
            CN_TRY(arg_of(step, i, &arg));
            CN_TRY(label_any(step, arg, &labels));
        }
        plan_ref column = 0;
        CN_TRY(gr_cur(ctx, frame, &column));
        if (labels == 0)
            CN_TRY(gr_bool(ctx, false, &test));
        else
            CN_TRY(gr_expr2(arena, PLAN_EXPR_HAS_LABELS, 0, column, labels, &test));
    } else {
        plan_ref list = 0;
        if (args == 1 && step->call.op == GREMLIN_KW_HASID) {
            plan_ref arg = 0;
            CN_TRY(arg_of(step, 0, &arg));
            CN_TRY(gr_id_list(step, arg, &subs, &list));
        }
        if (list == 0) {
            CN_TRY(gr_expr(arena, PLAN_EXPR_LIST, 0, 0, 0, &list));
            for (uint64_t i = 0; i < args; i++) {
                plan_ref arg = 0, value = 0;
                CN_TRY(arg_of(step, i, &arg));
                CN_TRY(gr_value(step, arg, (uint32_t)i, &subs, &value));
                CN_TRY(gr_expr_child(arena, list, value));
            }
        }
        if (ids) CN_TRY(gr_id_given(step, &list));
        CN_TRY(gr_expr2(arena, PLAN_EXPR_IN, 0, subject, list, &test));
        if (step->call.op == GREMLIN_KW_HASLABEL) {
            // An element held as a value: its label text, or one of a node's several labels.
            plan_ref labels = 0, column = 0, has = 0;
            for (uint64_t i = 0; i < args; i++) {
                plan_ref arg = 0;
                CN_TRY(arg_of(step, i, &arg));
                CN_TRY(label_any(step, arg, &labels));
            }
            CN_TRY(gr_cur(ctx, frame, &column));
            if (labels != 0) CN_TRY(gr_expr2(arena, PLAN_EXPR_HAS_LABELS, 0, column, labels, &has));
            if (has != 0) CN_TRY(gr_expr2(arena, PLAN_EXPR_OR, 0, has, test, &test));
        }
    }
    BUILDING(step);
    return gr_filter(ctx, frame, test, &subs);
}

static cn_status lower_is(struct step_ctx *step)
{
    struct lower_subs subs = {0};
    plan_ref arg = 0, cur = 0, test = 0;
    CN_TRY(arg_of(step, 0, &arg));
    CN_TRY(gr_cur(step->ctx, step->frame, &cur));
    CN_TRY(gr_predicate(step, cur, arg, &subs, &test));
    BUILDING(step);
    return gr_filter(step->ctx, step->frame, test, &subs);
}

/* filter(t), not(t), and(t...), or(t...), where(t): whether the nested traversals have results. */
static cn_status lower_exists_filter(struct step_ctx *step)
{
    struct lower_ctx *ctx = step->ctx;
    struct plan_arena *arena = ctx->arena;
    uint64_t args = arg_count(step);
    struct lower_subs subs = {0};
    plan_ref test = 0;
    for (uint64_t i = 0; i < args; i++) {
        plan_ref arg = 0, plan = 0, exists = 0;
        CN_TRY(arg_of(step, i, &arg));
        struct lower_request request = gr_request_of(arg, (uint32_t)i, HAND_SUB);
        // The mark columns of the i earlier tests come before this one's row.
        request.extra_cols = (uint32_t)i;
        request.plain = (step->call.flags & GREMLIN_CALL_SYNTHETIC) != 0;
        CN_TRY(gr_child(step, &request, &plan));
        if (step->planning) continue;
        CN_TRY(gr_sub(arena, &subs, plan, PLAN_SUBQUERY_EXISTS, &exists));
        if (test == 0) {
            test = exists;
            continue;
        }
        CN_TRY(gr_expr2(arena, step->call.op == GREMLIN_KW_OR ? PLAN_EXPR_OR : PLAN_EXPR_AND, 0, test, exists, &test));
    }
    BUILDING(step);
    if (test == 0) CN_TRY(gr_bool(ctx, step->call.op != GREMLIN_KW_OR, &test));
    if (step->call.op == GREMLIN_KW_NOT) CN_TRY(gr_expr2(arena, PLAN_EXPR_NOT, 0, test, 0, &test));
    return gr_filter(ctx, step->frame, test, &subs);
}

/* The column of a label: that of an as() tag, or none. */
static cn_status label_col(struct step_ctx *step, plan_ref arg, uint32_t *col)
{
    plan_ref name = 0;
    CN_TRY(gr_name_of(step->ctx, arg, 0, &name));
    return gr_tag_find(step->ctx, &step->frame->row, name, col);
}

static cn_status unknown_label(struct step_ctx *step, plan_ref arg)
{
    struct lang_ast ast;
    CN_TRY(gremlin_ast_get(step->ctx->arena, arg, &ast));
    char name[80], message[160];
    CN_TRY(gremlin_text(step->ctx->parser, ast.offset, ast.len, name, sizeof name));
    (void)snprintf(message, sizeof message, "the step label %s is not defined before this step", name);
    return gremlin_error(step->ctx->parser, CN_ERR_SEMANTIC, GREMLIN_DETAIL_NOT_SUPPORTED, CN_DIAG_OTHER, ast.offset,
                         message);
}

static cn_status select_key(struct step_ctx *step, plan_ref arg, struct lower_subs *subs, uint32_t *col, plan_ref *out,
                            plan_ref *present);

/* Adds the last by_value()'s test to *all, 0 while none has one. */
static cn_status by_there_and(struct step_ctx *step, plan_ref *all)
{
    if (step->by_there != 0 && *all != 0)
        return gr_expr2(step->ctx->arena, PLAN_EXPR_AND, 0, *all, step->by_there, all);
    if (*all == 0) *all = step->by_there;
    return CN_OK;
}

/* A name that no step label or side effect before the step has is read at run time, as TinkerPop's Scoping does: the
 * current map's entry, or else the side-effect collection to which a later step of a repeat() body adds. */
static cn_status scope_value(struct step_ctx *step, plan_ref arg, struct lower_subs *subs, plan_ref *out)
{
    struct lower_ctx *ctx = step->ctx;
    plan_ref key = 0, cur = 0, has = 0, entry = 0, effect = 0, args[2] = {0, 0};
    CN_TRY(gr_value(step, arg, ROLE_EXISTS, subs, &key));
    CN_TRY(gr_cur(ctx, step->frame, &cur));
    const plan_ref has_args[2] = {cur, key};
    CN_TRY(gr_call_expr(ctx, &step->call, "select:has", has_args, 2, &has));
    CN_TRY(gr_expr2(ctx->arena, PLAN_EXPR_INDEX, 0, cur, key, &entry));
    args[0] = key;
    CN_TRY(gr_cstring(ctx, "list", &args[1]));
    CN_TRY(gr_call_expr(ctx, &step->call, "cap", args, 2, &effect));
    CN_TRY(gr_expr(ctx->arena, PLAN_EXPR_CASE, PLAN_CASE_SEARCHED, 0, 0, out));
    CN_TRY(gr_expr_child(ctx->arena, *out, has));
    CN_TRY(gr_expr_child(ctx->arena, *out, entry));
    return gr_expr_child(ctx->arena, *out, effect);
}

static cn_status select_bindings(struct step_ctx *step, plan_ref name, uint16_t pop, uint32_t *col, plan_ref *out,
                                 bool *listed);

/* A projected where() comparison anchors its label at the first binding along the path. */
static cn_status where_subject(struct step_ctx *step, plan_ref arg, uint32_t *col, plan_ref *out)
{
    plan_ref name = 0;
    bool listed = false;
    CN_TRY(gr_name_of(step->ctx, arg, 0, &name));
    return select_bindings(step, name, GREMLIN_KW_FIRST, col, out, &listed);
}

/* The argument of a where() predicate: the value of the step label that it names, through the next by(), or else the
 * side-effect collection of that name. */
static cn_status where_arg(struct step_ctx *step, plan_ref arg, struct lower_subs *subs, plan_ref *out,
                           bool *collection)
{
    uint32_t col = PLAN_COL_NONE, nth = ++step->pred_args;
    CN_TRY(label_col(step, arg, &col));
    if (col == PLAN_COL_NONE) {
        plan_ref name = 0;
        CN_TRY(gr_name_of(step->ctx, arg, 0, &name));
        for (plan_ref ref = step->frame->effects; ref != 0;) {
            struct lower_effect effect;
            CN_TRY(plan_arena_read(step->ctx->arena, ref, &effect, sizeof effect));
            if (gr_name_equal(step->ctx, effect.name, name)) {
                *collection = true;
                plan_ref unused = 0;
                return select_key(step, arg, subs, &col, out, &unused);
            }
            ref = effect.below;
        }
        *collection = true;
        return scope_value(step, arg, subs, out);
    }
    struct lang_ast by_ast;
    const struct lang_ast *by_mod = nullptr;
    bool descending = false;
    CN_TRY(by_at(step, nth, &by_ast, &by_mod));
    if (by_mod != nullptr) CN_TRY(where_subject(step, arg, &col, out));
    CN_TRY(by_value(step, by_mod, ROLE_BY + nth, col, subs, out, &descending, nullptr));
    return by_there_and(step, &step->by_present);
}

/* where(P) and where(label, P): the current value or a label's value is compared with the labels that P names, each
 * through the next by() in turn. */
static cn_status lower_where_predicate(struct step_ctx *step)
{
    struct lower_frame *frame = step->frame;
    struct lower_subs subs = {0};
    uint32_t left_col = frame->row.cur_col;
    plan_ref pred = 0, left = 0, test = 0;
    struct lang_ast by_ast;
    const struct lang_ast *by_mod = nullptr;
    bool descending = false;
    CN_TRY(by_at(step, 0, &by_ast, &by_mod));
    if (arg_count(step) == 2) {
        plan_ref label = 0;
        CN_TRY(arg_of(step, 0, &label));
        CN_TRY(label_col(step, label, &left_col));
        if (left_col == PLAN_COL_NONE && by_mod != nullptr) return unknown_label(step, label);
        if (left_col == PLAN_COL_NONE)
            CN_TRY(scope_value(step, label, &subs, &left));
        else if (by_mod != nullptr)
            CN_TRY(where_subject(step, label, &left_col, &left));
        CN_TRY(arg_of(step, 1, &pred));
    } else {
        CN_TRY(arg_of(step, 0, &pred));
    }
    if (left == 0 || by_mod != nullptr)
        CN_TRY(by_value(step, by_mod, ROLE_BY, left_col, &subs, &left, &descending, nullptr));
    step->by_present = 0;
    if (by_mod != nullptr) CN_TRY(by_there_and(step, &step->by_present));
    step->pred_args = 0;
    step->pred_arg = where_arg;
    cn_status status = gr_predicate(step, left, pred, &subs, &test);
    step->pred_arg = nullptr;
    CN_TRY(status);
    BUILDING(step);
    if (step->by_present != 0) CN_TRY(gr_expr2(step->ctx->arena, PLAN_EXPR_AND, 0, step->by_present, test, &test));
    return gr_filter(step->ctx, frame, test, &subs);
}

/* A where() traversal as a test; it may start at as('a') (from that label) and end at as('b') (equal to that label). */
static cn_status where_test(struct step_ctx *step, plan_ref arg, uint32_t role, struct lower_subs *subs, plan_ref *test)
{
    struct lower_ctx *ctx = step->ctx;
    struct plan_arena *arena = ctx->arena;
    plan_ref list = 0, first_ref = 0, last_ref = 0;
    uint64_t from = 0, end = 0;
    CN_TRY(gr_chain(arena, arg, &list, &from, &end));
    struct lower_request request = gr_request_of(arg, role, HAND_SUB);
    request.extra_cols = role; // the earlier tests' mark columns come before this one's row
    struct lang_ast first, last;
    CN_TRY(plan_list_get(arena, list, from, &first_ref));
    CN_TRY(gremlin_ast_get(arena, first_ref, &first));
    CN_TRY(plan_list_get(arena, list, end - 1, &last_ref));
    CN_TRY(gremlin_ast_get(arena, last_ref, &last));
    if (first.op == GREMLIN_KW_AS) {
        plan_ref label = 0;
        CN_TRY(gr_arg(arena, &first, 0, &label));
        CN_TRY(label_col(step, label, &request.start_col));
        if (request.start_col == PLAN_COL_NONE) return unknown_label(step, label);
    }
    uint32_t end_col = PLAN_COL_NONE;
    if (last.op == GREMLIN_KW_AS && end - from > 1) {
        plan_ref label = 0;
        CN_TRY(gr_arg(arena, &last, 0, &label));
        CN_TRY(label_col(step, label, &end_col));
        if (end_col != PLAN_COL_NONE) request.trim = 1;
    }
    plan_ref plan = 0;
    CN_TRY(gr_child(step, &request, &plan));
    if (step->planning) return CN_OK;
    if (end_col == PLAN_COL_NONE) return gr_sub(arena, subs, plan, PLAN_SUBQUERY_EXISTS, test);
    // The end label is compared out here, because a reducing step such as count() restarts the traversal's row without
    // it.
    plan_ref values = 0, end_value = 0;
    CN_TRY(gr_sub(arena, subs, plan, PLAN_SUBQUERY_COLLECT, &values));
    CN_TRY(gr_column(arena, end_col, &end_value));
    return gr_expr2(arena, PLAN_EXPR_IN, 0, end_value, values, test);
}

/* and(), or() or not() as the only step of a where() traversal: its own traversals are where() traversals too. */
static cn_status where_connective(struct lower_ctx *ctx, plan_ref arg, struct lang_ast *call)
{
    struct plan_arena *arena = ctx->arena;
    plan_ref list = 0, ref = 0;
    uint64_t from = 0, end = 0;
    call->op = 0;
    if (!gr_is_traversal(arena, arg)) return CN_OK;
    CN_TRY(gr_chain(arena, arg, &list, &from, &end));
    // An infix and() or or() first joins the steps around it, as ConnectiveStrategy does before match() reads labels.
    const uint64_t steps = end;
    CN_TRY(gr_connective(ctx, &list, from, &end));
    if (end - from != 1) return CN_OK;
    CN_TRY(plan_list_get(arena, list, from, &ref));
    struct lang_ast step;
    CN_TRY(gremlin_ast_get(arena, ref, &step));
    if (step.op == GREMLIN_KW_AND || step.op == GREMLIN_KW_OR || step.op == GREMLIN_KW_NOT) *call = step;
    if (end == steps) return CN_OK;
    // The joined step replaces the traversal's last one, so the planning and the building passes find its traversals at
    // the same places.
    plan_ref receiver = 0, kids = 0;
    uint64_t n = 0;
    if (from > 0) CN_TRY(plan_list_get(arena, list, from - 1, &receiver));
    CN_TRY(plan_list_count(arena, step.children, &n));
    CN_TRY(plan_list_append(arena, &kids, receiver));
    for (uint64_t i = 1; i < n; i++) {
        plan_ref kid = 0;
        CN_TRY(plan_list_get(arena, step.children, i, &kid));
        CN_TRY(plan_list_append(arena, &kids, kid));
    }
    step.children = kids;
    *call = step;
    return gremlin_ast_put(arena, arg, &step);
}

struct where_work {
    plan_ref below;
    plan_ref node;
    plan_ref parent; /* the and/or/not expression the node's test joins, 0 for the step's own test */
};

/* The test of a where() traversal: and(), or() and not() are walked through a work list, and each leaf traversal is one
 * sub-plan. */
static cn_status where_tree(struct step_ctx *step, plan_ref node, struct lower_subs *subs, plan_ref *out)
{
    struct lower_ctx *ctx = step->ctx;
    struct plan_arena *arena = ctx->arena;
    plan_ref queue = 0, test = 0;
    uint32_t leaves = 0;
    struct where_work root = {.node = node};
    CN_TRY(plan_arena_new(arena, &root, sizeof root, &queue));
    while (queue != 0) {
        struct where_work work;
        CN_TRY(plan_arena_read(arena, queue, &work, sizeof work));
        queue = work.below;
        struct lang_ast call;
        CN_TRY(where_connective(step->ctx, work.node, &call));
        uint64_t args = 0;
        if (call.op != 0) CN_TRY(gr_args(arena, &call, &args));
        plan_ref item = 0;
        if (call.op == 0) {
            CN_TRY(where_test(step, work.node, leaves++, subs, &item));
        } else if (args == 0) {
            CN_TRY(gr_bool(ctx, call.op != GREMLIN_KW_OR, &item));
        } else if (args == 1 && call.op != GREMLIN_KW_NOT) {
            CN_TRY(gr_arg(arena, &call, 0, &work.node));
            CN_TRY(plan_arena_new(arena, &work, sizeof work, &queue));
            continue;
        } else {
            uint8_t kind = call.op == GREMLIN_KW_AND  ? PLAN_EXPR_AND
                           : call.op == GREMLIN_KW_OR ? PLAN_EXPR_OR
                                                      : PLAN_EXPR_NOT;
            CN_TRY(gr_expr(arena, kind, 0, 0, 0, &item));
            for (uint64_t i = args; i-- > 0;) {
                struct where_work child = {.below = queue, .parent = item};
                CN_TRY(gr_arg(arena, &call, i, &child.node));
                CN_TRY(plan_arena_new(arena, &child, sizeof child, &queue));
            }
        }
        if (work.parent == 0)
            test = item;
        else if (item != 0)
            CN_TRY(gr_expr_child(arena, work.parent, item));
    }
    *out = test;
    return CN_OK;
}

/* where(t) */
static cn_status lower_where_traversal(struct step_ctx *step)
{
    struct lower_subs subs = {0};
    plan_ref node = 0, test = 0;
    CN_TRY(arg_of(step, 0, &node));
    CN_TRY(where_tree(step, node, &subs, &test));
    BUILDING(step);
    return gr_filter(step->ctx, step->frame, test, &subs);
}

/* Whether a by() names no selector, only an order: the element itself is then its key. */
static cn_status by_is_identity(struct step_ctx *step, const struct lang_ast *by_mod, bool *identity)
{
    struct plan_arena *arena = step->ctx->arena;
    uint64_t args = 0;
    *identity = true;
    if (by_mod == nullptr) return CN_OK;
    CN_TRY(gr_args(arena, by_mod, &args));
    for (uint64_t i = 0; i < args && *identity; i++) {
        plan_ref arg = 0;
        uint16_t member = 0;
        CN_TRY(gr_arg(arena, by_mod, i, &arg));
        CN_TRY(gr_enum(arena, arg, GREMLIN_ENUM_ORDER, &member));
        *identity = member != 0;
    }
    return CN_OK;
}

/* dedup() in a repeat() body: TinkerPop runs one step for every round, so a key that passed in an earlier round drops
 * the traverser. The keys that passed are a hidden side-effect collection, named after the step's place in the text. */
static cn_status dedup_rounds(struct step_ctx *step, plan_ref keys)
{
    struct lower_ctx *ctx = step->ctx;
    struct plan_arena *arena = ctx->arena;
    struct lower_frame *frame = step->frame;
    uint64_t n = 0;
    plan_ref key = 0, name = 0, seen = 0, test = 0, args[2] = {0, 0};
    CN_TRY(plan_list_count(arena, keys, &n));
    if (n == 1) {
        CN_TRY(plan_list_get(arena, keys, 0, &key));
    } else {
        CN_TRY(gr_expr(arena, PLAN_EXPR_LIST, 0, 0, 0, &key));
        for (uint64_t i = 0; i < n; i++) {
            plan_ref item = 0;
            CN_TRY(plan_list_get(arena, keys, i, &item));
            CN_TRY(gr_expr_child(arena, key, item));
        }
    }
    char text[32];
    int len = snprintf(text, sizeof text,
                       "\x01"
                       "dedup@%llu",
                       (unsigned long long)step->call.offset);
    CN_TRY(gr_name(ctx, (const uint8_t *)text, (uint32_t)len, 0, &name));
    CN_TRY(gr_cstring(ctx, text, &args[0]));
    CN_TRY(gr_cstring(ctx, "list", &args[1]));
    CN_TRY(gr_call_expr(ctx, &step->call, "cap", args, 2, &seen));
    CN_TRY(gr_expr2(arena, PLAN_EXPR_IN, 0, key, seen, &test));
    CN_TRY(gr_expr2(arena, PLAN_EXPR_NOT, 0, test, 0, &test));
    CN_TRY(gr_filter(ctx, frame, test, nullptr));
    struct plan_side_effect record = {.name = name, .expr = key};
    return gr_node(arena, PLAN_OP_SIDE_EFFECT, frame->current, sizeof record, &record, &frame->current);
}

static cn_status reorder_rows(struct step_ctx *step, bool shuffle, plan_ref distinct);

static cn_status lower_dedup(struct step_ctx *step)
{
    struct lower_ctx *ctx = step->ctx;
    struct lower_frame *frame = step->frame;
    struct lower_subs subs = {0};
    if (has_scope_local(step)) {
        BUILDING(step);
        plan_ref cur = 0, value = 0;
        CN_TRY(gr_cur(ctx, frame, &cur));
        CN_TRY(call1(step, "dedup:local", cur, &value));
        return gr_project(ctx, frame, value, nullptr, CUR_VALUE);
    }
    uint64_t args = arg_count(step);
    struct lang_ast by_ast;
    const struct lang_ast *by_mod = nullptr;
    CN_TRY(by_at(step, 0, &by_ast, &by_mod));
    struct plan_distinct record = {0};
    bool descending = false;
    plan_ref there = 0;
    if (args == 0) {
        plan_ref key = 0;
        bool identity = false;
        CN_TRY(by_value(step, by_mod, ROLE_BY, frame->row.cur_col, &subs, &key, &descending, nullptr));
        CN_TRY(by_there_and(step, &there));
        CN_TRY(by_is_identity(step, by_mod, &identity));
        if (identity) CN_TRY(call1(step, "value:key", key, &key));
        CN_TRY(plan_list_append(ctx->arena, &record.keys, key));
    }
    for (uint64_t i = 0; i < args; i++) {
        plan_ref label = 0, key = 0;
        uint32_t col = PLAN_COL_NONE;
        CN_TRY(arg_of(step, i, &label));
        CN_TRY(label_col(step, label, &col));
        if (col == PLAN_COL_NONE) return unknown_label(step, label);
        CN_TRY(by_value(step, by_mod, ROLE_BY + (uint32_t)i, col, &subs, &key, &descending, nullptr));
        CN_TRY(by_there_and(step, &there));
        CN_TRY(plan_list_append(ctx->arena, &record.keys, key));
    }
    BUILDING(step);
    // A by() that gives an element nothing drops it, like order() does.
    if (there != 0)
        CN_TRY(gr_filter(ctx, frame, there, &subs));
    else
        CN_TRY(gr_place(ctx, &frame->current, &frame->row.n_cols, &subs));
    if (ctx->seed != 0) {
        CN_TRY(reorder_rows(step, false, record.keys));
    } else {
        CN_TRY(gr_node(ctx->arena, PLAN_OP_DISTINCT, frame->current, sizeof record, &record, &frame->current));
        if (frame->row.order != 0) {
            // Distinct gives its rows in the order of its keys.
            struct plan_sort order;
            CN_TRY(plan_arena_read(ctx->arena, frame->row.order, &order, sizeof order));
            CN_TRY(gr_node(ctx->arena, PLAN_OP_SORT, frame->current, sizeof order, &order, &frame->current));
        }
    }
    frame->row.bulk = 0; // one traverser per value goes on, however many were merged
    return frame->hand == HAND_BODY ? dedup_rounds(step, record.keys) : CN_OK;
}

/* limit, skip, range and tail; Scope.local applies them to the current list. */
static cn_status lower_limits(struct step_ctx *step)
{
    struct lower_ctx *ctx = step->ctx;
    struct lower_frame *frame = step->frame;
    bool local = has_scope_local(step);
    uint64_t args = arg_count(step);
    uint64_t first = args > 0 && gr_slot(&step->call, 0) == GREMLIN_SLOT_TRAVERSAL_SCOPE ? 1 : 0;
    struct lower_subs subs = {0};
    plan_ref low_expr = 0, high_expr = 0;
    if (args > first) {
        plan_ref arg = 0;
        CN_TRY(arg_of(step, first, &arg));
        CN_TRY(gr_value(step, arg, 0, &subs, &low_expr));
    }
    if (args > first + 1) {
        plan_ref arg = 0;
        CN_TRY(arg_of(step, first + 1, &arg));
        CN_TRY(gr_value(step, arg, 1, &subs, &high_expr));
    }
    BUILDING(step);
    uint16_t keyword = step->call.op;
    if (keyword == GREMLIN_KW_TAIL && low_expr == 0) CN_TRY(gr_int(ctx, 1, &low_expr));
    plan_ref cur = 0;
    CN_TRY(gr_cur(ctx, frame, &cur));
    if (local || keyword == GREMLIN_KW_TAIL) {
        char name[24];
        CN_TRY(step_name(step, name, 16));
        if (local) memcpy(name + strlen(name), ":local", sizeof ":local");
        const plan_ref call_args[3] = {cur, low_expr, high_expr};
        uint32_t argc = high_expr != 0 ? 3 : 2;
        if (local) {
            plan_ref value = 0;
            CN_TRY(gr_call_expr(ctx, &step->call, name, call_args, argc, &value));
            return gr_project(ctx, frame, value, &subs, CUR_VALUE);
        }
        // tail(n): the last n traversers, collected and then unrolled.
        plan_ref item = 0, items = 0, list = 0;
        CN_TRY(gr_agg_item(ctx, &step->call, "tail", call_args, 2, &item));
        CN_TRY(plan_list_append(ctx->arena, &items, item));
        uint8_t kind = frame->row.cur_kind;
        CN_TRY(gr_aggregate(ctx, frame, 0, items, &subs));
        CN_TRY(gr_cur(ctx, frame, &list));
        CN_TRY(gr_unwind(ctx, frame, list, nullptr));
        frame->row.cur_kind = kind;
        return CN_OK;
    }
    struct plan_limit record = {0};
    if (keyword == GREMLIN_KW_LIMIT) record.limit = low_expr;
    if (keyword == GREMLIN_KW_SKIP) record.skip = low_expr;
    if (keyword == GREMLIN_KW_RANGE) {
        int64_t low = 0, high = 0;
        bool low_int = false, high_int = false;
        plan_ref low_arg = 0, high_arg = 0;
        CN_TRY(arg_of(step, first, &low_arg));
        CN_TRY(arg_of(step, first + 1, &high_arg));
        CN_TRY(gr_integer(ctx, low_arg, &low, &low_int));
        CN_TRY(gr_integer(ctx, high_arg, &high, &high_int));
        if (low_int && high_int) {
            if (high != -1 && high < low) {
                char message[96];
                (void)snprintf(message, sizeof message, "Not a legal range: [%lld, %lld]", (long long)low,
                               (long long)high);
                return gremlin_error(ctx->parser, CN_ERR_ARGUMENT, GREMLIN_DETAIL_RANGE, CN_DIAG_ARGUMENTS,
                                     step->call.offset, message);
            }
            if (low > 0) CN_TRY(gr_int(ctx, low, &record.skip));
            if (high != -1) CN_TRY(gr_int(ctx, high - low, &record.limit));
        } else {
            record.skip = low_expr;
            CN_TRY(gr_expr2(ctx->arena, PLAN_EXPR_ARITH, PLAN_ARITH_SUB, high_expr, low_expr, &record.limit));
        }
    }
    CN_TRY(gr_place(ctx, &frame->current, &frame->row.n_cols, &subs));
    return gr_node(ctx->arena, PLAN_OP_LIMIT, frame->current, sizeof record, &record, &frame->current);
}

/* all(P), any(P), none(P): a quantifier over the current list. */
static cn_status lower_quantifier(struct step_ctx *step)
{
    struct lower_ctx *ctx = step->ctx;
    struct plan_arena *arena = ctx->arena;
    struct lower_subs subs = {0};
    plan_ref arg = 0, element = 0, test = 0, cur = 0, quant = 0;
    CN_TRY(arg_of(step, 0, &arg));
    CN_TRY(gr_expr(arena, PLAN_EXPR_LOCAL, 0, 0, 0, &element));
    CN_TRY(gr_predicate(step, element, arg, &subs, &test));
    BUILDING(step);
    uint8_t oper = step->call.op == GREMLIN_KW_ALL   ? PLAN_QUANT_ALL
                   : step->call.op == GREMLIN_KW_ANY ? PLAN_QUANT_ANY
                                                     : PLAN_QUANT_NONE;
    CN_TRY(gr_cur(ctx, step->frame, &cur));
    // A traverser that is not a list is filtered out: list:only gives null for it.
    plan_ref list = 0;
    CN_TRY(gr_call_expr(ctx, &step->call, "list:only", &cur, 1, &list));
    CN_TRY(gr_expr2(arena, PLAN_EXPR_QUANTIFIER, oper, list, test, &quant));
    return gr_filter(ctx, step->frame, quant, &subs);
}

/* The collection steps whose registry rows take a last flag: it is 1 when their argument is a nested traversal, whose
 * error messages differ from those of a literal argument. */
static bool takes_traversal_flag(uint16_t keyword)
{
    return keyword == GREMLIN_KW_COMBINE || keyword == GREMLIN_KW_DIFFERENCE || keyword == GREMLIN_KW_DISJUNCT ||
           keyword == GREMLIN_KW_INTERSECT || keyword == GREMLIN_KW_MERGE || keyword == GREMLIN_KW_PRODUCT;
}

static cn_status seed_args(struct step_ctx *step, plan_ref *args, uint32_t *argc);

/* Value functions: a registry entry named after the step, over the current value and the step's arguments. */
static cn_status lower_function(struct step_ctx *step, const char *name_override, uint8_t kind, bool flat)
{
    struct lower_ctx *ctx = step->ctx;
    struct lower_frame *frame = step->frame;
    bool local = has_scope_local(step);
    uint64_t args = arg_count(step), first = local ? 1 : 0;
    struct lower_subs subs = {0};
    plan_ref call_args = 0, expr = 0;
    bool traversal_arg = false;
    CN_TRY(gr_cur(ctx, frame, &expr));
    CN_TRY(plan_list_append(ctx->arena, &call_args, expr));
    for (uint64_t i = first; i < args; i++) {
        plan_ref arg = 0;
        CN_TRY(arg_of(step, i, &arg));
        if (i == first) traversal_arg = gr_is_traversal(ctx->arena, arg);
        CN_TRY(gr_value(step, arg, (uint32_t)i, &subs, &expr));
        CN_TRY(plan_list_append(ctx->arena, &call_args, expr));
    }
    if (takes_traversal_flag(step->call.op)) {
        CN_TRY(gr_int(ctx, traversal_arg ? 1 : 0, &expr));
        CN_TRY(plan_list_append(ctx->arena, &call_args, expr));
    }
    // with() modulators: the key and value: valueMap().with(WithOptions.tokens).
    uint32_t withs = 0;
    CN_TRY(count_modulators(step, GREMLIN_KW_WITH, &withs));
    for (uint32_t with_index = 0; with_index < withs; with_index++) {
        plan_ref ref = 0;
        struct lang_ast with;
        bool found = false;
        CN_TRY(modulator(step, GREMLIN_KW_WITH, with_index, &ref, &with, &found));
        uint64_t with_args = 0;
        CN_TRY(gr_args(ctx->arena, &with, &with_args));
        for (uint64_t i = 0; i < with_args && i < 2; i++) {
            plan_ref arg = 0;
            CN_TRY(gr_arg(ctx->arena, &with, i, &arg));
            CN_TRY(gr_value(step, arg, ROLE_OPTION + with_index * 2 + (uint32_t)i, &subs, &expr));
            CN_TRY(plan_list_append(ctx->arena, &call_args, expr));
        }
    }
    BUILDING(step);
    if (step->call.op == GREMLIN_KW_SAMPLE) {
        plan_ref seed[2];
        uint32_t n = 0;
        CN_TRY(seed_args(step, seed, &n));
        for (uint32_t i = 0; i < n; i++) CN_TRY(plan_list_append(ctx->arena, &call_args, seed[i]));
    }
    char name[40];
    if (name_override != nullptr) {
        (void)snprintf(name, sizeof name, "%s", name_override);
    } else {
        CN_TRY(step_name(step, name, 32));
        if (local) memcpy(name + strlen(name), ":local", sizeof ":local");
    }
    plan_ref value = 0;
    CN_TRY(gr_call_list(ctx, &step->call, name, call_args, &value));
    if (flat) {
        CN_TRY(gr_unwind(ctx, frame, value, &subs));
        frame->row.cur_kind = kind;
        return CN_OK;
    }
    return gr_project(ctx, frame, value, &subs, kind);
}

/* count, sum, min, max, mean, fold: an Aggregate or, with Scope.local, a function of the current list. */
static cn_status lower_reduce(struct step_ctx *step)
{
    struct lower_ctx *ctx = step->ctx;
    struct lower_frame *frame = step->frame;
    if (has_scope_local(step)) {
        if (step->call.op != GREMLIN_KW_COUNT && step->call.op != GREMLIN_KW_FOLD) {
            // sum, min, max and mean of an empty list give no result, as the global forms do.
            struct lower_subs subs = {0};
            plan_ref cur = 0, size = 0, zero = 0, some = 0;
            CN_TRY(gr_cur(ctx, frame, &cur));
            BUILDING(step);
            CN_TRY(gr_call_expr(ctx, &step->call, "count:local", &cur, 1, &size));
            CN_TRY(gr_int(ctx, 0, &zero));
            CN_TRY(gr_expr2(ctx->arena, PLAN_EXPR_COMPARE, PLAN_CMP_GT, size, zero, &some));
            CN_TRY(gr_filter(ctx, frame, some, &subs));
        }
        return lower_function(step, nullptr, CUR_VALUE, false);
    }
    struct lower_subs subs = {0};
    plan_ref args[3] = {0};
    uint32_t argc = 1;
    CN_TRY(gr_cur(ctx, frame, &args[0]));
    uint64_t n = arg_count(step);
    for (uint64_t i = 0; i < n && argc < 3; i++) {
        plan_ref arg = 0;
        CN_TRY(arg_of(step, i, &arg));
        CN_TRY(gr_value(step, arg, (uint32_t)i, &subs, &args[argc++]));
    }
    BUILDING(step);
    char name[16];
    CN_TRY(step_name(step, name, sizeof name));
    if (frame->row.bulk && step->call.op == GREMLIN_KW_COUNT) {
        // Each row counts for the traversers merged into it.
        CN_TRY(gr_column(ctx->arena, frame->row.bulk_col, &args[0]));
        memcpy(name, "bulk", sizeof "bulk");
    }
    if (frame->row.bulk && step->call.op == GREMLIN_KW_SUM) {
        plan_ref times[3] = {0, 0, args[0]};
        CN_TRY(gr_cstring(ctx, "mult", &times[0]));
        CN_TRY(gr_column(ctx->arena, frame->row.bulk_col, &times[1]));
        CN_TRY(gr_call_expr(ctx, &step->call, "operator", times, 3, &args[0]));
    }
    plan_ref item = 0, items = 0;
    // sum, min, max and mean of no traverser give no result: a row count goes first, and an empty input is dropped.
    bool counted = step->call.op != GREMLIN_KW_COUNT && step->call.op != GREMLIN_KW_FOLD;
    if (counted) {
        plan_ref one = 0;
        CN_TRY(gr_int(ctx, 1, &one));
        CN_TRY(gr_agg_item(ctx, &step->call, "count", &one, 1, &item));
        CN_TRY(plan_list_append(ctx->arena, &items, item));
    }
    CN_TRY(gr_agg_item(ctx, &step->call, name, args, argc, &item));
    CN_TRY(plan_list_append(ctx->arena, &items, item));
    CN_TRY(gr_aggregate(ctx, frame, 0, items, &subs));
    if (!counted) return CN_OK;
    plan_ref rows = 0, zero = 0, some = 0;
    CN_TRY(gr_column(ctx->arena, 0, &rows));
    CN_TRY(gr_int(ctx, 0, &zero));
    CN_TRY(gr_expr2(ctx->arena, PLAN_EXPR_COMPARE, PLAN_CMP_GT, rows, zero, &some));
    return gr_filter(ctx, frame, some, nullptr);
}

static cn_status labels_map(struct step_ctx *step, uint16_t pop, plan_ref *out);

/* format(text): %{name} reads the element's property or the map's key, or else the step label's value, and %{_} takes
 * the by() values in turn. A traverser is dropped when one of its names has no value. */
static cn_status lower_format(struct step_ctx *step)
{
    struct lower_ctx *ctx = step->ctx;
    struct lower_frame *frame = step->frame;
    struct plan_arena *arena = ctx->arena;
    struct lower_subs subs = {0};
    plan_ref text = 0, arg = 0, bys_list = 0;
    CN_TRY(arg_of(step, 0, &arg));
    CN_TRY(gr_value(step, arg, 0, &subs, &text));
    uint32_t bys = 0;
    CN_TRY(count_modulators(step, GREMLIN_KW_BY, &bys));
    for (uint32_t i = 0; i < bys; i++) {
        struct lang_ast by_ast;
        const struct lang_ast *by_mod = nullptr;
        plan_ref value = 0;
        bool descending = false;
        CN_TRY(by_at(step, i, &by_ast, &by_mod));
        CN_TRY(by_value(step, by_mod, ROLE_BY + i, frame->row.cur_col, &subs, &value, &descending, nullptr));
        CN_TRY(plan_list_append(arena, &bys_list, value));
    }
    BUILDING(step);
    plan_ref list = 0, cur = 0, labels = 0, result = 0, kept = 0;
    CN_TRY(gr_cur(ctx, frame, &cur));
    CN_TRY(plan_list_append(arena, &list, cur));
    CN_TRY(plan_list_append(arena, &list, text));
    CN_TRY(labels_map(step, 0, &labels));
    CN_TRY(plan_list_append(arena, &list, labels));
    uint64_t n = 0;
    CN_TRY(plan_list_count(arena, bys_list, &n));
    for (uint64_t i = 0; i < n; i++) {
        plan_ref value = 0;
        CN_TRY(plan_list_get(arena, bys_list, i, &value));
        CN_TRY(plan_list_append(arena, &list, value));
    }
    CN_TRY(gr_call_list(ctx, &step->call, "format", list, &result));
    CN_TRY(gr_project(ctx, frame, result, &subs, CUR_VALUE));
    CN_TRY(gr_cur(ctx, frame, &cur));
    CN_TRY(gr_expr2(arena, PLAN_EXPR_IS_NULL, 1, cur, 0, &kept));
    return gr_filter(ctx, frame, kept, nullptr);
}

/* sample(n) and sample(n).by(weight): n traversers drawn without replacement, then unrolled as for tail(n). */
static cn_status lower_sample(struct step_ctx *step)
{
    struct lower_ctx *ctx = step->ctx;
    struct lower_frame *frame = step->frame;
    struct lower_subs subs = {0};
    plan_ref args[5] = {0}, arg = 0;
    uint32_t argc = 2;
    CN_TRY(arg_of(step, 0, &arg));
    CN_TRY(gr_value(step, arg, 0, &subs, &args[1]));
    struct lang_ast by_ast;
    const struct lang_ast *by_mod = nullptr;
    bool descending = false;
    CN_TRY(by_at(step, 0, &by_ast, &by_mod));
    if (by_mod != nullptr) {
        CN_TRY(by_value(step, by_mod, ROLE_BY, frame->row.cur_col, &subs, &args[2], &descending, nullptr));
        args[2] = step->by_given;
        argc = 3;
    }
    BUILDING(step);
    // Under SeedStrategy, the weight comes before the seed; it is 1 without a by().
    if (ctx->seed != 0 && argc == 2) CN_TRY(gr_int(ctx, 1, &args[argc++]));
    CN_TRY(seed_args(step, args, &argc));
    // Whole rows are sampled, so each kept traverser keeps its path, its labels and the element from which its edge
    // came.
    struct lower_row row = frame->row;
    uint8_t keep_lost = frame->keep_lost;
    CN_TRY(gr_expr(ctx->arena, PLAN_EXPR_LIST, 0, 0, 0, &args[0]));
    for (uint32_t col = 0; col < row.n_cols; col++) {
        plan_ref value = 0;
        CN_TRY(gr_column(ctx->arena, col, &value));
        CN_TRY(gr_expr_child(ctx->arena, args[0], value));
    }
    plan_ref item = 0, items = 0;
    CN_TRY(gr_agg_item(ctx, &step->call, "sample", args, argc, &item));
    CN_TRY(plan_list_append(ctx->arena, &items, item));
    CN_TRY(gr_aggregate(ctx, frame, 0, items, &subs));
    CN_TRY(gr_unroll(ctx, frame->current, row.n_cols, &frame->current));
    frame->row = row;
    frame->keep_lost = keep_lost;
    return CN_OK;
}

/* The traversal of a by() value modulator, or 0 for a key or a property. */
static cn_status group_traversal(struct step_ctx *step, const struct lang_ast *value_by, plan_ref *traversal)
{
    struct plan_arena *arena = step->ctx->arena;
    uint64_t n = 0;
    *traversal = 0;
    if (value_by == nullptr) return CN_OK;
    CN_TRY(gr_args(arena, value_by, &n));
    if (n == 1) CN_TRY(gr_arg(arena, value_by, 0, traversal));
    if (*traversal != 0 && !gr_is_traversal(arena, *traversal)) *traversal = 0;
    return CN_OK;
}

/* A group() value traversal reduces each key's traversers at its first reducing step with no argument (count, sum,
 * min, max, mean or fold); the steps after it apply once to that reduction. An order() or sample() before steps
 * emits the key's elements one by one, so those steps see each element of the key's list (unwind). Without a
 * reducing step, a key keeps the value of the last traverser that gave one. */
static cn_status group_reduction(struct lower_ctx *ctx, plan_ref traversal, uint64_t *from, uint64_t *end, uint64_t *at,
                                 const char **reducer, bool *unwind, bool *cardinality)
{
    struct plan_arena *arena = ctx->arena;
    static const struct {
        uint16_t keyword;
        const char *name;
    } reducers[] = {{GREMLIN_KW_COUNT, "count"}, {GREMLIN_KW_SUM, "sum"},   {GREMLIN_KW_MIN, "min"},
                    {GREMLIN_KW_MAX, "max"},     {GREMLIN_KW_MEAN, "mean"}, {GREMLIN_KW_FOLD, "fold"}};
    plan_ref list = 0;
    CN_TRY(gr_chain(arena, traversal, &list, from, end));
    *at = *end;
    *reducer = "assign";
    *unwind = false;
    for (uint64_t i = *from; i < *end && *at == *end; i++) {
        plan_ref ref = 0;
        struct lang_ast call;
        uint64_t args = 0;
        CN_TRY(plan_list_get(arena, list, i, &ref));
        CN_TRY(gremlin_ast_get(arena, ref, &call));
        CN_TRY(gr_args(arena, &call, &args));
        if (call.op == GREMLIN_KW_SAMPLE || (call.op == GREMLIN_KW_ORDER && args == 0)) {
            // order() followed by by() orders by that by(), and a local sample() works on each list: neither emits
            // elements.
            plan_ref next = 0;
            struct lang_ast follow;
            bool local = false, modulated = false;
            if (args > 0) {
                plan_ref scope = 0;
                uint16_t member = 0;
                CN_TRY(gr_arg(arena, &call, 0, &scope));
                CN_TRY(gr_enum(arena, scope, GREMLIN_ENUM_SCOPE, &member));
                local = member == GREMLIN_KW_LOCAL;
            }
            if (i + 1 < *end) {
                CN_TRY(plan_list_get(arena, list, i + 1, &next));
                CN_TRY(gremlin_ast_get(arena, next, &follow));
                modulated = follow.op == GREMLIN_KW_BY;
            }
            if (call.op == GREMLIN_KW_ORDER && i + 1 < *end) {
                // Sorting does not change cardinality, including that of the list that a fold produces.
                uint64_t count_args = 0;
                bool folded = follow.op == GREMLIN_KW_FOLD && i + 3 == *end;
                if (folded) {
                    CN_TRY(plan_list_get(arena, list, i + 2, &next));
                    CN_TRY(gremlin_ast_get(arena, next, &follow));
                }
                if (follow.op == GREMLIN_KW_COUNT && (folded || i + 2 == *end)) {
                    CN_TRY(gr_args(arena, &follow, &count_args));
                    if (folded && count_args == 1) {
                        plan_ref scope = 0;
                        uint16_t member = 0;
                        CN_TRY(gr_arg(arena, &follow, 0, &scope));
                        CN_TRY(gr_enum(arena, scope, GREMLIN_ENUM_SCOPE, &member));
                        local = member == GREMLIN_KW_LOCAL;
                    }
                    if (local || (!folded && count_args == 0)) {
                        *at = i;
                        *reducer = "count";
                        *cardinality = true;
                        continue;
                    }
                }
            }
            if (i + 1 < *end && !local && !modulated) {
                *at = i;
                *reducer = "fold";
                *unwind = true;
            }
            continue;
        }
        if (args != 0) continue;
        for (size_t k = 0; k < sizeof reducers / sizeof reducers[0]; k++)
            if (call.op == reducers[k].keyword) {
                *at = i;
                *reducer = reducers[k].name;
            }
    }
    return CN_OK;
}

/* Whether a step of the value traversal before its reduction works across traversers (dedup, order, limit, range, tail,
 * skip, sample): TinkerPop runs it over all the traversers of a key, so it cannot run per element. */
static cn_status group_spans(struct lower_ctx *ctx, plan_ref traversal, uint64_t from, uint64_t to, bool *spans)
{
    struct plan_arena *arena = ctx->arena;
    plan_ref list = 0;
    uint64_t first = 0, end = 0;
    CN_TRY(gr_chain(arena, traversal, &list, &first, &end));
    *spans = false;
    for (uint64_t i = from; i < to && !*spans; i++) {
        plan_ref ref = 0, scope = 0;
        struct lang_ast call;
        uint64_t args = 0;
        uint16_t member = 0;
        CN_TRY(plan_list_get(arena, list, i, &ref));
        CN_TRY(gremlin_ast_get(arena, ref, &call));
        CN_TRY(gr_args(arena, &call, &args));
        if (args > 0 && gr_slot(&call, 0) == GREMLIN_SLOT_TRAVERSAL_SCOPE) {
            CN_TRY(gr_arg(arena, &call, 0, &scope));
            CN_TRY(gr_enum(arena, scope, GREMLIN_ENUM_SCOPE, &member));
        }
        bool across = call.op == GREMLIN_KW_DEDUP || call.op == GREMLIN_KW_ORDER || call.op == GREMLIN_KW_LIMIT ||
                      call.op == GREMLIN_KW_RANGE || call.op == GREMLIN_KW_TAIL || call.op == GREMLIN_KW_SKIP ||
                      call.op == GREMLIN_KW_SAMPLE;
        *spans = across && member != GREMLIN_KW_LOCAL;
    }
    return CN_OK;
}

/* The map of key to value: the key is in column 0, and value is given. */
static cn_status group_emit(struct step_ctx *step, plan_ref value)
{
    struct lower_ctx *ctx = step->ctx;
    plan_ref pair_args[2] = {0, value}, map_item = 0, map_items = 0;
    CN_TRY(gr_column(ctx->arena, 0, &pair_args[0]));
    CN_TRY(gr_agg_item(ctx, &step->call, "group", pair_args, 2, &map_item));
    CN_TRY(plan_list_append(ctx->arena, &map_items, map_item));
    return gr_aggregate(ctx, step->frame, 0, map_items, nullptr);
}

/* Seeded steps draw in traversal order. Groups use hash order, and dedup keeps the first row for each key. */
static cn_status reorder_rows(struct step_ctx *step, bool shuffle, plan_ref distinct)
{
    struct lower_ctx *ctx = step->ctx;
    struct plan_arena *arena = ctx->arena;
    struct lower_frame *frame = step->frame;
    struct lower_row row = frame->row;
    uint8_t keep_lost = frame->keep_lost;
    plan_ref list = 0, item = 0, items = 0, rows = 0, ordered = 0;
    struct plan_project only = {0};
    CN_TRY(gr_expr(arena, PLAN_EXPR_LIST, 0, 0, 0, &list));
    for (uint32_t col = 0; col < row.n_cols; col++) {
        plan_ref value = 0;
        CN_TRY(gr_column(arena, col, &value));
        CN_TRY(gr_expr_child(arena, list, value));
    }
    if (shuffle) {
        plan_ref key = 0;
        if (row.track_path)
            CN_TRY(gr_path_expr(ctx, &row, &key));
        else
            CN_TRY(gr_cur(ctx, frame, &key));
        CN_TRY(gr_expr_child(arena, list, key));
    }
    CN_TRY(gr_agg_item(ctx, &step->call, "fold", &list, 1, &item));
    CN_TRY(plan_list_append(arena, &items, item));
    if (distinct) {
        plan_ref key = 0;
        CN_TRY(gr_expr(arena, PLAN_EXPR_LIST, 0, 0, 0, &key));
        uint64_t count = 0;
        CN_TRY(plan_list_count(arena, distinct, &count));
        for (uint64_t i = 0; i < count; i++) {
            plan_ref expr = 0;
            CN_TRY(plan_list_get(arena, distinct, i, &expr));
            CN_TRY(gr_expr_child(arena, key, expr));
        }
        CN_TRY(gr_agg_item(ctx, &step->call, "fold", &key, 1, &item));
        CN_TRY(plan_list_append(arena, &items, item));
    }
    CN_TRY(gr_aggregate(ctx, frame, 0, items, nullptr));
    CN_TRY(gr_column(arena, 0, &rows));
    plan_ref args[3] = {rows, 0, 0};
    uint32_t argc = 1;
    if (shuffle) CN_TRY(seed_args(step, args, &argc));
    if (distinct) CN_TRY(gr_column(arena, 1, &args[argc++]));
    const char *name = distinct ? "dedup:rows" : shuffle ? "shuffle" : "hashmap:order";
    CN_TRY(gr_call_expr(ctx, &step->call, name, args, argc, &ordered));
    CN_TRY(plan_list_append(arena, &only.items, ordered));
    CN_TRY(gr_node(arena, PLAN_OP_PROJECT, frame->current, sizeof only, &only, &frame->current));
    CN_TRY(gr_unroll(ctx, frame->current, row.n_cols, &frame->current));
    frame->row = row;
    frame->keep_lost = keep_lost;
    return CN_OK;
}

/* The steps after the reducing step of a group() value, run once on each key's reduction: the key is column 0 and the
 * reduction column 1, and a key whose steps give nothing forms no group. */
static cn_status group_rest(struct step_ctx *step, plan_ref traversal, uint64_t skip, bool unwind)
{
    struct lower_ctx *ctx = step->ctx;
    struct lower_request request = gr_request_of(traversal, ROLE_BY + 2, HAND_BRANCH);
    request.start_col = 1;
    request.skip = skip;
    request.unwind = unwind;
    plan_ref rest = 0, value = 0;
    CN_TRY(gr_child(step, &request, &rest));
    BUILDING(step);
    if (ctx->seed != 0) CN_TRY(reorder_rows(step, false, 0));
    CN_TRY(gr_apply(ctx, step->frame, rest, PLAN_JOIN_INNER));
    CN_TRY(gr_cur(ctx, step->frame, &value));
    // The rest may give several values for a key; TinkerPop keeps the first.
    plan_ref keys = 0, items = 0, item = 0, key_column = 0, first = 0;
    CN_TRY(gr_column(ctx->arena, 0, &key_column));
    CN_TRY(plan_list_append(ctx->arena, &keys, key_column));
    CN_TRY(gr_agg_item(ctx, &step->call, "first", &value, 1, &item));
    CN_TRY(plan_list_append(ctx->arena, &items, item));
    CN_TRY(gr_aggregate(ctx, step->frame, keys, items, nullptr));
    CN_TRY(gr_column(ctx->arena, 1, &first));
    return group_emit(step, first);
}

/* Whether a group() value traversal groups again, with a group() or groupCount() of its own. */
static cn_status group_regroups(struct lower_ctx *ctx, plan_ref traversal, bool *regroups)
{
    plan_ref list = 0;
    uint64_t from = 0, end = 0;
    *regroups = false;
    CN_TRY(gr_chain(ctx->arena, traversal, &list, &from, &end));
    for (uint64_t i = from; i < end && !*regroups; i++) {
        plan_ref ref = 0;
        struct lang_ast call;
        uint64_t args = 0;
        CN_TRY(plan_list_get(ctx->arena, list, i, &ref));
        CN_TRY(gremlin_ast_get(ctx->arena, ref, &call));
        CN_TRY(gr_args(ctx->arena, &call, &args));
        *regroups = (call.op == GREMLIN_KW_GROUP || call.op == GREMLIN_KW_GROUPCOUNT) && args == 0;
    }
    return CN_OK;
}

/* The key of a value traversal that is values(key) followed by its reduction, or 0. The property is then read in place,
 * where a sub-plan run per traverser would cost a plan start for each. */
static cn_status group_property(struct lower_ctx *ctx, plan_ref traversal, uint64_t from, uint64_t at, plan_ref *key)
{
    plan_ref list = 0, ref = 0;
    uint64_t first = 0, end = 0, args = 0;
    struct lang_ast call;
    *key = 0;
    if (at != from + 1) return CN_OK;
    CN_TRY(gr_chain(ctx->arena, traversal, &list, &first, &end));
    CN_TRY(plan_list_get(ctx->arena, list, from, &ref));
    CN_TRY(gremlin_ast_get(ctx->arena, ref, &call));
    CN_TRY(gr_args(ctx->arena, &call, &args));
    if (call.op == GREMLIN_KW_VALUES && args == 1) CN_TRY(gr_arg(ctx->arena, &call, 0, key));
    return CN_OK;
}

/* group().by(key).by(a traversal that groups again): the rows of each key are folded whole, labels included. In a
 * second round, the value traversal runs once over the rows of each key, as TinkerPop's inner group() sees every
 * traverser of the key. */
static cn_status group_rows(struct step_ctx *step, const struct lang_ast *key_by, plan_ref traversal)
{
    struct lower_ctx *ctx = step->ctx;
    struct plan_arena *arena = ctx->arena;
    struct lower_frame *frame = step->frame;
    struct lower_request request = gr_request_of(traversal, ROLE_BY + 2, HAND_BRANCH);
    request.together = 1;
    plan_ref keys = 0, items = 0, item = 0, key_column = 0, value = 0;
    if (frame->stage == 1) {
        // The value traversal starts from the rows as they were before the fold.
        struct lower_row folded;
        plan_ref plan = 0, apply = 0;
        CN_TRY(plan_arena_read(arena, frame->stage_row, &folded, sizeof folded));
        frame->row = folded;
        CN_TRY(gr_child(step, &request, &plan));
        BUILDING(step);
        struct plan_apply record = {.mark_col = PLAN_COL_NONE};
        CN_TRY(plan_list_append(arena, &record.arguments, 1));
        CN_TRY(gr_node(arena, PLAN_OP_APPLY, frame->current, sizeof record, &record, &apply));
        CN_TRY(plan_node_child_add(arena, apply, plan));
        CN_TRY(gr_node_flags(arena, apply, PLAN_NODE_ONE_ROW_PER_CHUNK, PLAN_JOIN_INNER));
        frame->current = apply;
        // The Apply's rows: the key, the folded rows, the columns of the rows that the branch hands back, then its
        // value.
        CN_TRY(gr_column(arena, 0, &key_column));
        CN_TRY(plan_list_append(arena, &keys, key_column));
        CN_TRY(gr_column(arena, 2 + folded.n_cols, &value));
        CN_TRY(gr_agg_item(ctx, &step->call, "first", &value, 1, &item));
        CN_TRY(plan_list_append(arena, &items, item));
        CN_TRY(gr_aggregate(ctx, frame, keys, items, nullptr));
        CN_TRY(gr_column(arena, 1, &value));
        return group_emit(step, value);
    }
    struct lower_subs key_subs = {0};
    plan_ref key = 0, row = 0;
    bool descending = false;
    CN_TRY(by_value(step, key_by, ROLE_BY, frame->row.cur_col, &key_subs, &key, &descending, nullptr));
    BUILDING(step);
    uint32_t element_col = frame->row.cur_col;
    uint8_t element_kind = frame->row.cur_kind;
    if (step->by_there != 0) CN_TRY(gr_filter(ctx, frame, step->by_there, &key_subs));
    CN_TRY(gr_project(ctx, frame, key, &key_subs, CUR_VALUE));
    CN_TRY(gr_column(arena, frame->row.cur_col, &key_column));
    struct lower_row folded = frame->row;
    folded.cur_col = element_col;
    folded.cur_kind = element_kind;
    CN_TRY(plan_arena_new(arena, &folded, sizeof folded, &frame->stage_row));
    CN_TRY(gr_expr(arena, PLAN_EXPR_LIST, 0, 0, 0, &row));
    for (uint32_t col = 0; col < folded.n_cols; col++) {
        plan_ref column = 0;
        CN_TRY(gr_column(arena, col, &column));
        CN_TRY(gr_expr_child(arena, row, column));
    }
    CN_TRY(plan_list_append(arena, &keys, key_column));
    CN_TRY(gr_agg_item(ctx, &step->call, "fold", &row, 1, &item));
    CN_TRY(plan_list_append(arena, &items, item));
    CN_TRY(gr_aggregate(ctx, frame, keys, items, nullptr));
    step->again = true;
    return CN_OK;
}

/* group() and groupCount(): the reduction of the values of each key, then one map of key to reduction. A value
 * traversal with steps after its reducing step takes a second round, in which those steps run on the reductions. */
static cn_status lower_group(struct step_ctx *step)
{
    struct lower_ctx *ctx = step->ctx;
    struct plan_arena *arena = ctx->arena;
    struct lower_frame *frame = step->frame;
    bool count = step->call.op == GREMLIN_KW_GROUPCOUNT;
    bool effect = arg_count(step) == 1;
    struct lower_subs key_subs = {0};
    struct lang_ast key_ast, value_ast;
    const struct lang_ast *key_by = nullptr, *value_by = nullptr;
    plan_ref key = 0, value = 0, value_arg = 0;
    bool descending = false;
    uint32_t bys = 0;
    CN_TRY(count_modulators(step, GREMLIN_KW_BY, &bys));
    if (bys > 0) CN_TRY(by_at(step, 0, &key_ast, &key_by));
    if (bys > 1 && !count) CN_TRY(by_at(step, 1, &value_ast, &value_by));
    // The value modulator: a traversal reduces each group at its reducing step, and the reduction is the value.
    const char *reducer = count ? "count" : "fold";
    uint64_t from = 0, end = 0, at = 0;
    bool unwind = false, cardinality = false;
    CN_TRY(group_traversal(step, value_by, &value_arg));
    bool regroups = false;
    if (value_arg != 0 && !effect) CN_TRY(group_regroups(ctx, value_arg, &regroups));
    bool whole = false;
    if (value_arg != 0) CN_TRY(group_reduction(ctx, value_arg, &from, &end, &at, &reducer, &unwind, &cardinality));
    // A count over each whole group: an empty branch counts as zero, and a null traverser as one.
    if (regroups || (!effect && at > from && strcmp(reducer, "count") == 0)) return group_rows(step, key_by, value_arg);
    if (value_arg != 0 && !effect) CN_TRY(group_spans(ctx, value_arg, from, at < end ? at + 1 : end, &whole));
    if (whole && (frame->row.tags != 0 || frame->stage_row != 0)) return group_rows(step, key_by, value_arg);
    if (frame->stage == 1) return group_rest(step, value_arg, whole ? 0 : at + 1 - from, whole || unwind);
    if (whole) {
        // The key's elements are folded first, and the whole value traversal then runs once over the list of each key.
        reducer = "fold";
        value_arg = 0;
        value_by = nullptr;
    }
    CN_TRY(by_value(step, key_by, ROLE_BY, frame->row.cur_col, &key_subs, &key, &descending, nullptr));
    const plan_ref key_there = step->by_there;
    bool after = whole || (!cardinality && at + 1 < end);
    if (after && effect) return gr_unsupported(ctx, value_by);
    if (value_arg != 0 && at == from) {
        // by(count()) reduces the elements themselves.
        value_arg = 0;
        value_by = nullptr;
    }
    plan_ref prop_key = 0;
    if (value_arg != 0 && !effect) CN_TRY(group_property(ctx, value_arg, from, at, &prop_key));
    if (prop_key != 0) {
        value_arg = 0;
        value_by = nullptr;
    }
    plan_ref value_plan = 0;
    // group('x') lets every traverser pass, so its value traversal is a sub-plan that collects a list per traverser.
    if (value_arg != 0) {
        struct lower_request request = gr_request_of(value_arg, ROLE_BY + 1, effect ? HAND_SUB : HAND_BRANCH);
        request.trim = end - at;
        request.extra_cols = key_subs.count + 1; // the key and its sub-plans, placed before the Apply
        CN_TRY(gr_child(step, &request, &value_plan));
    }
    BUILDING(step);
    // Keys come first, as a column, so the rows of the value traversal keep them.
    uint32_t element_col = frame->row.cur_col;
    uint8_t element_kind = frame->row.cur_kind;
    // A traverser with its by() key being nothing is not a member of any group; group('x') still lets it pass.
    if (key_there != 0 && !effect) CN_TRY(gr_filter(ctx, frame, key_there, &key_subs));
    CN_TRY(gr_project(ctx, frame, key, &key_subs, CUR_VALUE));
    uint32_t key_col = frame->row.cur_col;
    plan_ref cur_value = 0;
    bool folds = strcmp(reducer, "fold") == 0, lists = effect && value_plan != 0;
    if (value_plan != 0) {
        // The value traversal starts from the element, not from its key.
        frame->row.cur_col = element_col;
        frame->row.cur_kind = element_kind;
        if (effect) {
            struct lower_subs value_subs = {0};
            CN_TRY(gr_sub(arena, &value_subs, value_plan, PLAN_SUBQUERY_COLLECT, &cur_value));
            CN_TRY(gr_place(ctx, &frame->current, &frame->row.n_cols, &value_subs));
        } else {
            // A fold of no values is still the key's list, so an element for which the value traversal gives nothing
            // keeps its row.
            CN_TRY(gr_apply(ctx, frame, value_plan, folds ? PLAN_JOIN_LEFT : PLAN_JOIN_INNER));
            CN_TRY(gr_cur(ctx, frame, &cur_value));
        }
    } else if (value_by != nullptr) {
        struct lower_subs value_subs = {0};
        CN_TRY(by_value(step, value_by, ROLE_BY + 1, element_col, &value_subs, &value, &descending, nullptr));
        CN_TRY(gr_place(ctx, &frame->current, &frame->row.n_cols, &value_subs));
        cur_value = step->by_given;
        if (effect && step->by_there != 0) {
            // The pair has a list of the value, or an empty one.
            plan_ref some = 0, none = 0;
            CN_TRY(gr_expr2(arena, PLAN_EXPR_LIST, 0, value, 0, &some));
            CN_TRY(gr_expr(arena, PLAN_EXPR_LIST, 0, 0, 0, &none));
            CN_TRY(gr_expr2(arena, PLAN_EXPR_CASE, PLAN_CASE_SEARCHED, step->by_there, some, &cur_value));
            CN_TRY(gr_expr_child(arena, cur_value, none));
            lists = true;
        }
    } else if (prop_key != 0) {
        // As values(), an element without the property is nothing to the reducer.
        plan_ref prop = 0, element = 0, given = 0, present = 0;
        CN_TRY(col_prop(ctx, element_col, prop_key, &prop));
        CN_TRY(gr_column(arena, element_col, &element));
        CN_TRY(prop_given(step, prop, element, prop_key, &key_subs, &given, &present));
        if (!folds) CN_TRY(gr_filter(ctx, frame, present, nullptr));
        CN_TRY(gr_project(ctx, frame, folds ? given : prop, nullptr, CUR_VALUE));
        CN_TRY(gr_cur(ctx, frame, &cur_value));
    } else {
        CN_TRY(gr_column(arena, element_col, &cur_value));
    }
    plan_ref keys = 0, items = 0, item = 0, key_column = 0;
    CN_TRY(gr_column(arena, key_col, &key_column));
    CN_TRY(plan_list_append(arena, &keys, key_column));
    const char *agg = reducer;
    bool bulk = frame->row.bulk != 0;
    if (bulk) {
        // Only a count per key reaches here with merged traversers: each row counts for its bulk.
        CN_TRY(gr_column(arena, frame->row.bulk_col, &cur_value));
        agg = "bulk";
    }
    CN_TRY(gr_agg_item(ctx, &step->call, agg, &cur_value, 1, &item));
    CN_TRY(plan_list_append(arena, &items, item));
    if (effect) {
        // group('x') and groupCount('x') fill a side-effect collection and let traversers pass.
        plan_ref arg = 0, name = 0, pair = 0;
        CN_TRY(arg_of(step, 0, &arg));
        CN_TRY(gr_name_of(ctx, arg, 0, &name));
        CN_TRY(gr_expr2(arena, PLAN_EXPR_LIST, 0, key_column, cur_value, &pair));
        if (key_there != 0) {
            CN_TRY(gr_expr2(arena, PLAN_EXPR_CASE, PLAN_CASE_SEARCHED, key_there, pair, &pair));
            CN_TRY(unbound_on_miss(arena, pair));
        }
        struct plan_side_effect record = {.name = name, .expr = pair};
        CN_TRY(gr_node(arena, PLAN_OP_SIDE_EFFECT, frame->current, sizeof record, &record, &frame->current));
        // The collection is complete before the next step reads it, as TinkerPop's side-effect barrier makes it.
        CN_TRY(gr_node(arena, PLAN_OP_BARRIER, frame->current, 0, nullptr, &frame->current));
        frame->row.cur_col = element_col;
        frame->row.cur_kind = element_kind;
        struct lower_effect added = {.below = frame->effects, .name = name};
        // cap() reduces the pairs by key: groupCount counts them, group folds them through the reducer of by(), and
        // "group[]:" marks values that are lists of the value traversal's results.
        const char *form = bulk ? "group:" : count ? "groupCount" : lists ? "group[]:" : "group:";
        // With merged traversers, the pairs are (key, bulk), and cap() sums the bulks of a key.
        (void)snprintf(added.kind, sizeof added.kind, "%s%s", form, bulk ? "sum" : count ? "" : reducer);
        return plan_arena_new(arena, &added, sizeof added, &frame->effects);
    }
    CN_TRY(gr_aggregate(ctx, frame, keys, items, nullptr));
    if (after) {
        step->again = true;
        return CN_OK;
    }
    plan_ref reduced = 0;
    CN_TRY(gr_column(arena, 1, &reduced));
    return group_emit(step, reduced);
}

/* One by() of a step whose registry function reads the items of a value (order(local), path().by()): its selector,
 * a property key, "" for the item itself or "~id", "~label", "~key", "~value", "~keys", "~values" for a token, and
 * its order, "asc", "desc" or "shuffle". */
static cn_status by_selector(struct step_ctx *step, const struct lang_ast *by_mod, uint32_t role,
                             struct lower_subs *subs, plan_ref *selector, plan_ref *order)
{
    struct lower_ctx *ctx = step->ctx;
    struct plan_arena *arena = ctx->arena;
    uint64_t n = 0;
    CN_TRY(gr_args(arena, by_mod, &n));
    const char *token = "", *direction = "asc";
    *selector = 0;
    for (uint64_t i = 0; i < n; i++) {
        plan_ref arg = 0;
        uint16_t member = 0;
        CN_TRY(gr_arg(arena, by_mod, i, &arg));
        if (i > 1 || gr_is_traversal(arena, arg)) return gr_unsupported(ctx, by_mod);
        CN_TRY(gr_enum(arena, arg, GREMLIN_ENUM_ORDER, &member));
        if (member != 0) {
            direction = member == GREMLIN_KW_DESC ? "desc" : member == GREMLIN_KW_SHUFFLE ? "shuffle" : "asc";
            continue;
        }
        CN_TRY(gr_enum(arena, arg, GREMLIN_ENUM_T, &member));
        if (member != 0) {
            token = member == GREMLIN_KW_ID      ? "~id"
                    : member == GREMLIN_KW_LABEL ? "~label"
                    : member == GREMLIN_KW_KEY   ? "~key"
                                                 : "~value";
            continue;
        }
        CN_TRY(gr_enum(arena, arg, GREMLIN_ENUM_COLUMN, &member));
        if (member != 0) {
            token = member == GREMLIN_KW_KEYS ? "~keys" : "~values";
            continue;
        }
        CN_TRY(gr_value(step, arg, role, subs, selector));
    }
    if (*selector == 0) CN_TRY(gr_cstring(ctx, token, selector));
    return gr_cstring(ctx, direction, order);
}

/* The one-based column of what the current list was before order(local), or of the current value itself. */
static uint32_t listed_col(const struct lower_row *row)
{
    return row->order_result == row->cur_col + 1 ? row->order_source : row->cur_col + 1;
}

/* order() and order(local) with by() modulators. */
static cn_status lower_order(struct step_ctx *step)
{
    struct lower_ctx *ctx = step->ctx;
    struct lower_frame *frame = step->frame;
    struct lower_subs subs = {0};
    if (has_scope_local(step)) {
        uint32_t bys = 0;
        CN_TRY(count_modulators(step, GREMLIN_KW_BY, &bys));
        plan_ref value = 0, list = 0;
        CN_TRY(gr_cur(ctx, frame, &value));
        CN_TRY(plan_list_append(ctx->arena, &list, value));
        for (uint32_t i = 0; i < bys; i++) {
            plan_ref ref = 0, selector = 0, order = 0;
            struct lang_ast by_mod;
            bool found = false;
            CN_TRY(modulator(step, GREMLIN_KW_BY, i, &ref, &by_mod, &found));
            CN_TRY(by_selector(step, &by_mod, ROLE_BY + i, &subs, &selector, &order));
            CN_TRY(plan_list_append(ctx->arena, &list, selector));
            CN_TRY(plan_list_append(ctx->arena, &list, order));
        }
        // Without a by(), the items themselves, in ascending order.
        if (bys == 0) {
            plan_ref item_key = 0, asc = 0;
            CN_TRY(gr_cstring(ctx, "", &item_key));
            CN_TRY(gr_cstring(ctx, "asc", &asc));
            CN_TRY(plan_list_append(ctx->arena, &list, item_key));
            CN_TRY(plan_list_append(ctx->arena, &list, asc));
        }
        BUILDING(step);
        const char *order_fn = frame->step_end < frame->end ? "order:entries" : "order:local";
        CN_TRY(gr_call_list(ctx, &step->call, order_fn, list, &value));
        const uint32_t source = listed_col(&frame->row);
        CN_TRY(gr_project(ctx, frame, value, &subs, CUR_VALUE));
        frame->row.order_source = source;
        frame->row.order_result = frame->row.cur_col + 1;
        return CN_OK;
    }
    uint32_t bys = 0;
    CN_TRY(count_modulators(step, GREMLIN_KW_BY, &bys));
    struct plan_sort record = {0};
    plan_ref shuffle_key = 0;
    for (uint32_t i = 0; i < (bys == 0 ? 1u : bys); i++) {
        struct lang_ast by_ast;
        const struct lang_ast *by_mod = nullptr;
        if (bys > 0) CN_TRY(by_at(step, i, &by_ast, &by_mod));
        plan_ref expr = 0;
        bool descending = false, shuffle = false;
        CN_TRY(by_value(step, by_mod, ROLE_BY + i, frame->row.cur_col, &subs, &expr, &descending, &shuffle));
        if (step->planning) continue;
        bool identity = false;
        CN_TRY(by_is_identity(step, by_mod, &identity));
        if (identity) CN_TRY(call1(step, "value:key", expr, &expr));
        // An element whose by() gives no value is left out of the order.
        if (step->by_there != 0) CN_TRY(gr_filter(ctx, frame, step->by_there, &subs));
        if (shuffle) {
            if (ctx->seed != 0 && bys == 1) return reorder_rows(step, true, 0);
            plan_ref none = 0;
            CN_TRY(gr_call_expr(ctx, &step->call, "rand", &none, 0, &shuffle_key));
            expr = shuffle_key;
        }
        struct plan_sort_key key = {.expr = expr, .descending = descending};
        plan_ref key_ref = 0;
        CN_TRY(plan_arena_new(ctx->arena, &key, sizeof key, &key_ref));
        CN_TRY(plan_list_append(ctx->arena, &record.keys, key_ref));
    }
    BUILDING(step);
    CN_TRY(gr_place(ctx, &frame->current, &frame->row.n_cols, &subs));
    frame->row.order = 0;
    if (shuffle_key == 0) CN_TRY(plan_arena_new(ctx->arena, &record, sizeof record, &frame->row.order));
    return gr_node(ctx->arena, PLAN_OP_SORT, frame->current, sizeof record, &record, &frame->current);
}

static cn_status path_segment(struct step_ctx *step, plan_ref *out);

static cn_status path_by(struct step_ctx *step, uint32_t bys, struct lower_subs *subs, plan_ref *path)
{
    struct lower_ctx *ctx = step->ctx;
    plan_ref list = 0, item = 0;
    CN_TRY(path_segment(step, &item));
    if (bys == 0) {
        *path = item;
        return CN_OK;
    }
    CN_TRY(plan_list_append(ctx->arena, &list, item));
    for (uint32_t i = 0; i < bys; i++) {
        plan_ref ref = 0, selector = 0, order = 0;
        struct lang_ast by_mod;
        bool found = false;
        CN_TRY(modulator(step, GREMLIN_KW_BY, i, &ref, &by_mod, &found));
        CN_TRY(by_selector(step, &by_mod, ROLE_BY + i, subs, &selector, &order));
        CN_TRY(plan_list_append(ctx->arena, &list, selector));
    }
    return gr_call_list(ctx, &step->call, step->call.op == GREMLIN_KW_TREE ? "tree:by" : "path:by", list, path);
}

/* path(): the path list, with its elements read through the by() modulators round robin. */
static cn_status lower_path(struct step_ctx *step)
{
    struct lower_ctx *ctx = step->ctx;
    struct lower_frame *frame = step->frame;
    struct plan_arena *arena = ctx->arena;
    uint32_t bys = 0;
    CN_TRY(count_modulators(step, GREMLIN_KW_BY, &bys));
    struct lower_subs subs = {0};
    plan_ref path = 0;
    if (bys == 0) {
        BUILDING(step);
        plan_ref elements = 0;
        CN_TRY(path_segment(step, &elements));
        CN_TRY(gr_call_expr(ctx, &step->call, "path", &elements, 1, &path));
        CN_TRY(gr_project(ctx, frame, path, nullptr, CUR_VALUE));
        return CN_OK;
    }
    uint32_t from = 0, to = 0;
    CN_TRY(count_modulators(step, GREMLIN_KW_FROM, &from));
    CN_TRY(count_modulators(step, GREMLIN_KW_TO, &to));
    bool traversal = false;
    for (uint32_t i = 0; i < bys && !traversal; i++) {
        struct lang_ast mod;
        plan_ref ref = 0, arg = 0;
        uint64_t args = 0;
        bool found = false;
        CN_TRY(modulator(step, GREMLIN_KW_BY, i, &ref, &mod, &found));
        CN_TRY(gr_args(arena, &mod, &args));
        if (args) CN_TRY(gr_arg(arena, &mod, 0, &arg));
        traversal = args && gr_is_traversal(arena, arg);
    }
    if ((!traversal && !frame->productive) || frame->row.path_col != PLAN_COL_NONE || from || to) {
        // A path that crossed a nested traversal is one list value: by() runs over its elements in the registry, which
        // gives null for a path whose by() yields nothing, and that traverser is dropped.
        CN_TRY(path_by(step, bys, &subs, &path));
        BUILDING(step);
        CN_TRY(call1(step, "path", path, &path));
        CN_TRY(gr_project(ctx, frame, path, &subs, CUR_VALUE));
        plan_ref cur = 0, kept = 0;
        CN_TRY(gr_cur(ctx, frame, &cur));
        CN_TRY(gr_expr2(arena, PLAN_EXPR_IS_NULL, 1, cur, 0, &kept));
        return gr_filter(ctx, frame, kept, nullptr);
    }
    plan_ref reversed = 0, there = 0;
    uint64_t n = 0;
    for (plan_ref ref = frame->row.path_cols; ref != 0; n++) {
        struct lower_step_col col;
        CN_TRY(plan_arena_read(arena, ref, &col, sizeof col));
        CN_TRY(plan_list_append(arena, &reversed, col.col));
        ref = col.below;
    }
    CN_TRY(gr_expr(arena, PLAN_EXPR_LIST, 0, 0, 0, &path));
    for (uint64_t i = n; i > 0; i--) {
        plan_ref col = 0, item = 0;
        struct lang_ast by_ast;
        const struct lang_ast *by_mod = nullptr;
        bool descending = false;
        CN_TRY(plan_list_get(arena, reversed, i - 1, &col));
        CN_TRY(by_at(step, (uint32_t)(n - i), &by_ast, &by_mod));
        CN_TRY(by_value(step, by_mod, ROLE_BY + (uint32_t)(n - i), (uint32_t)col, &subs, &item, &descending, nullptr));
        CN_TRY(by_there_and(step, &there));
        CN_TRY(gr_expr_child(arena, path, item));
    }
    BUILDING(step);
    if (there != 0) CN_TRY(gr_filter(ctx, frame, there, &subs));
    CN_TRY(call1(step, "path", path, &path));
    return gr_project(ctx, frame, path, &subs, CUR_VALUE);
}

/* withSideEffect(name, init, operator) folds the collected values into init with the operator; with no operator, a
 * collection init takes them all. */
static cn_status cap_reduce(struct step_ctx *step, plan_ref name, plan_ref *value)
{
    struct lower_ctx *ctx = step->ctx;
    bool whole = false;
    for (plan_ref ref = step->frame->effects; ref != 0;) {
        struct lower_effect effect;
        CN_TRY(plan_arena_read(ctx->arena, ref, &effect, sizeof effect));
        bool named = gr_name_equal(ctx, effect.name, name);
        whole = whole || (named && effect.whole);
        if (effect.init != 0 && named) {
            plan_ref args[4] = {effect.reducer, effect.init, *value, 0};
            if (args[0] == 0) CN_TRY(gr_cstring(ctx, "collect", &args[0]));
            if (whole) CN_TRY(gr_bool(ctx, true, &args[3]));
            return gr_call_expr(ctx, &step->call, "cap:reduce", args, whole ? 4 : 3, value);
        }
        ref = effect.below;
    }
    return CN_OK;
}

/* The value of a select key: a tag, a side-effect collection, or the current map's entry. When the key is none of
 * those, the traverser does not have it, so *present is the test that keeps the traverser. */
static cn_status select_key(struct step_ctx *step, plan_ref arg, struct lower_subs *subs, uint32_t *col, plan_ref *out,
                            plan_ref *present)
{
    struct lower_ctx *ctx = step->ctx;
    *present = 0;
    CN_TRY(label_col(step, arg, col));
    if (*col != PLAN_COL_NONE) {
        CN_TRY(gr_column(ctx->arena, *col, out));
        for (plan_ref ref = step->frame->row.tags; ref != 0;) {
            struct lower_tag tag;
            CN_TRY(plan_arena_read(ctx->arena, ref, &tag, sizeof tag));
            if (tag.col == *col) {
                if (tag.absent) CN_TRY(call1(step, "by:there", *out, present));
                break;
            }
            ref = tag.below;
        }
        return CN_OK;
    }
    plan_ref name = 0;
    CN_TRY(gr_name_of(ctx, arg, 0, &name));
    for (plan_ref ref = step->frame->effects; ref != 0;) {
        struct lower_effect effect;
        CN_TRY(plan_arena_read(ctx->arena, ref, &effect, sizeof effect));
        if (gr_name_equal(ctx, effect.name, name)) {
            plan_ref args[2] = {0, 0};
            CN_TRY(gr_value(step, arg, ROLE_EXISTS, subs, &args[0]));
            CN_TRY(gr_cstring(ctx, effect.kind, &args[1]));
            CN_TRY(gr_call_expr(ctx, &step->call, "cap", args, 2, out));
            CN_TRY(cap_reduce(step, name, out));
            if (step->frame->row.cur_col == PLAN_COL_NONE) return CN_OK;
            // The current map's entry comes before a side effect of the same name, as TinkerPop's Scoping reads it.
            plan_ref cur = 0, has = 0, entry = 0, choice = 0;
            CN_TRY(gr_cur(ctx, step->frame, &cur));
            const plan_ref has_args[2] = {cur, args[0]};
            CN_TRY(gr_call_expr(ctx, &step->call, "select:has", has_args, 2, &has));
            CN_TRY(gr_expr2(ctx->arena, PLAN_EXPR_INDEX, 0, cur, args[0], &entry));
            CN_TRY(gr_expr(ctx->arena, PLAN_EXPR_CASE, PLAN_CASE_SEARCHED, 0, 0, &choice));
            CN_TRY(gr_expr_child(ctx->arena, choice, has));
            CN_TRY(gr_expr_child(ctx->arena, choice, entry));
            CN_TRY(gr_expr_child(ctx->arena, choice, *out));
            *out = choice;
            return CN_OK;
        }
        ref = effect.below;
    }
    plan_ref cur = 0, key = 0;
    CN_TRY(gr_cur(ctx, step->frame, &cur));
    CN_TRY(gr_value(step, arg, ROLE_EXISTS, subs, &key));
    CN_TRY(gr_expr2(ctx->arena, PLAN_EXPR_INDEX, 0, cur, key, out));
    const plan_ref has_args[2] = {cur, key};
    return gr_call_expr(ctx, &step->call, "select:has", has_args, 2, present);
}

/* select(Pop.all, label) and select(Pop.mixed, label) over a label bound more than once: every binding in path order,
 * as one list. For a single binding, Pop.mixed gives only the value. select(Pop.first, label): the oldest. */
static cn_status select_bindings(struct step_ctx *step, plan_ref name, uint16_t pop, uint32_t *col, plan_ref *out,
                                 bool *listed)
{
    struct lower_ctx *ctx = step->ctx;
    plan_ref newest_first = 0;
    uint64_t count = 0;
    bool history = false;
    for (plan_ref ref = step->frame->row.tags; ref != 0;) {
        struct lower_tag tag;
        CN_TRY(plan_arena_read(ctx->arena, ref, &tag, sizeof tag));
        if (gr_name_equal(ctx, tag.name, name)) {
            CN_TRY(plan_list_append(ctx->arena, &newest_first, ref));
            history |= tag.history != 0;
            count++;
        }
        ref = tag.below;
    }
    if (pop == GREMLIN_KW_FIRST) {
        plan_ref ref = 0;
        struct lower_tag tag;
        CN_TRY(plan_list_get(ctx->arena, newest_first, count - 1, &ref));
        CN_TRY(plan_arena_read(ctx->arena, ref, &tag, sizeof tag));
        if (!tag.history) {
            *col = tag.col;
            return gr_column(ctx->arena, tag.col, out);
        }
    }
    if (!history && pop != GREMLIN_KW_ALL && count < 2) return CN_OK;
    plan_ref list = 0;
    CN_TRY(gr_expr(ctx->arena, PLAN_EXPR_LIST, 0, 0, 0, &list));
    *out = list;
    for (uint64_t i = count; i-- > 0;) {
        plan_ref ref = 0, column = 0;
        struct lower_tag tag;
        CN_TRY(plan_list_get(ctx->arena, newest_first, i, &ref));
        CN_TRY(plan_arena_read(ctx->arena, ref, &tag, sizeof tag));
        if (tag.history) {
            CN_TRY(gr_column(ctx->arena, tag.history - 1, &column));
            CN_TRY(gr_expr2(ctx->arena, PLAN_EXPR_ARITH, PLAN_ARITH_ADD, *out, column, out));
            CN_TRY(gr_expr(ctx->arena, PLAN_EXPR_LIST, 0, 0, 0, &list));
            CN_TRY(gr_expr2(ctx->arena, PLAN_EXPR_ARITH, PLAN_ARITH_ADD, *out, list, out));
        } else {
            CN_TRY(gr_column(ctx->arena, tag.col, &column));
            CN_TRY(gr_expr_child(ctx->arena, list, column));
        }
    }
    *col = PLAN_COL_NONE;
    *listed = true;
    if (pop == GREMLIN_KW_FIRST || (history && pop == GREMLIN_KW_MIXED)) {
        plan_ref zero = 0, first = 0, all = *out;
        CN_TRY(gr_int(ctx, 0, &zero));
        CN_TRY(gr_expr2(ctx->arena, PLAN_EXPR_INDEX, 0, all, zero, &first));
        if (pop == GREMLIN_KW_FIRST) {
            *out = first;
            return CN_OK;
        }
        plan_ref size = 0, one = 0, single = 0;
        CN_TRY(call1(step, "count:local", all, &size));
        CN_TRY(gr_int(ctx, 1, &one));
        CN_TRY(gr_expr2(ctx->arena, PLAN_EXPR_COMPARE, PLAN_CMP_EQ, size, one, &single));
        CN_TRY(gr_expr(ctx->arena, PLAN_EXPR_CASE, PLAN_CASE_SEARCHED, 0, 0, out));
        CN_TRY(gr_expr_child(ctx->arena, *out, single));
        CN_TRY(gr_expr_child(ctx->arena, *out, first));
        CN_TRY(gr_expr_child(ctx->arena, *out, all));
    }
    return CN_OK;
}

/* Every step label, as a map from its name to its binding by pop, as select(pop, label) reads it; with no pop, the
 * newest binding. */
static cn_status labels_map(struct step_ctx *step, uint16_t pop, plan_ref *out)
{
    struct lower_ctx *ctx = step->ctx;
    struct plan_arena *arena = ctx->arena;
    CN_TRY(gr_expr(arena, PLAN_EXPR_MAP, 0, 0, 0, out));
    for (plan_ref ref = step->frame->row.tags; ref != 0;) {
        struct lower_tag tag;
        CN_TRY(plan_arena_read(arena, ref, &tag, sizeof tag));
        ref = tag.below;
        uint32_t col = PLAN_COL_NONE;
        CN_TRY(gr_tag_find(ctx, &step->frame->row, tag.name, &col));
        if (col != tag.col) continue;
        plan_ref value = 0, entry = 0;
        bool listed = false;
        CN_TRY(gr_column(arena, col, &value));
        if (pop == GREMLIN_KW_ALL || pop == GREMLIN_KW_MIXED || pop == GREMLIN_KW_FIRST)
            CN_TRY(select_bindings(step, tag.name, pop, &col, &value, &listed));
        CN_TRY(gr_expr(arena, PLAN_EXPR_PROP, 0, PLAN_ID_ANY, tag.name, &entry));
        CN_TRY(gr_expr_child(arena, entry, value));
        CN_TRY(gr_expr_child(arena, *out, entry));
    }
    return CN_OK;
}

/* select(keys...), select(Pop, keys...), select(Column), select(traversal), with each key's value read through by(). */
static cn_status lower_select(struct step_ctx *step)
{
    struct lower_ctx *ctx = step->ctx;
    struct plan_arena *arena = ctx->arena;
    struct lower_frame *frame = step->frame;
    struct lower_subs subs = {0};
    uint64_t args = arg_count(step), first = 0;
    plan_ref first_arg = 0;
    CN_TRY(arg_of(step, 0, &first_arg));
    uint16_t member = 0;
    CN_TRY(gr_enum(arena, first_arg, GREMLIN_ENUM_COLUMN, &member));
    if (member != 0) {
        BUILDING(step);
        plan_ref cur = 0, value = 0;
        CN_TRY(gr_cur(ctx, frame, &cur));
        if (frame->row.path_result == frame->row.cur_col + 1) {
            CN_TRY(call1(step, "path:elements", cur, &value));
            if (member == GREMLIN_KW_KEYS) {
                plan_ref labels = 0;
                CN_TRY(plan_list_append(arena, &labels, value));
                for (plan_ref item = frame->row.tags; item != 0;) {
                    struct lower_tag tag;
                    CN_TRY(plan_arena_read(arena, item, &tag, sizeof tag));
                    if (tag.position) {
                        plan_ref index = 0;
                        CN_TRY(gr_column(arena, tag.position - 1, &index));
                        CN_TRY(plan_list_append(arena, &labels, index));
                        CN_TRY(plan_list_append(arena, &labels, tag.label));
                    }
                    item = tag.below;
                }
                CN_TRY(gr_call_list(ctx, &step->call, "path:labels", labels, &value));
            }
            return gr_project(ctx, frame, value, nullptr, CUR_VALUE);
        }
        CN_TRY(column_value(step, member, cur, frame->row.cur_col, &value));
        return gr_project(ctx, frame, value, nullptr, CUR_VALUE);
    }
    if (gr_slot(&step->call, 0) == GREMLIN_SLOT_TRAVERSAL_POP) first = 1;
    uint16_t pop = 0;
    if (first == 1) CN_TRY(gr_enum(arena, first_arg, GREMLIN_ENUM_POP, &pop));
    plan_ref key_arg = 0;
    CN_TRY(arg_of(step, first, &key_arg));
    if (gr_is_traversal(arena, key_arg)) {
        // A key computed per traverser: the current map's entry, or else the step label's value, as in TinkerPop's
        // Scoping.
        plan_ref key = 0, cur = 0, labels = 0, value = 0, present = 0;
        CN_TRY(gr_value(step, key_arg, 0, &subs, &key));
        struct lang_ast by_ast;
        const struct lang_ast *by_mod = nullptr;
        bool descending = false;
        CN_TRY(by_at(step, 0, &by_ast, &by_mod));
        if (step->planning) {
            uint32_t col = frame->row.n_cols + subs.count++;
            return by_value(step, by_mod, ROLE_BY, col, &subs, &value, &descending, nullptr);
        }
        CN_TRY(gr_cur(ctx, frame, &cur));
        CN_TRY(labels_map(step, pop, &labels));
        CN_TRY(gr_expr(arena, PLAN_EXPR_CASE, PLAN_CASE_SEARCHED, 0, 0, &value));
        const plan_ref maps[2] = {cur, labels};
        for (uint32_t i = 0; i < 2; i++) {
            const plan_ref has_args[2] = {maps[i], key};
            plan_ref has = 0, entry = 0;
            CN_TRY(gr_call_expr(ctx, &step->call, "select:has", has_args, 2, &has));
            CN_TRY(gr_expr2(arena, PLAN_EXPR_INDEX, 0, maps[i], key, &entry));
            CN_TRY(gr_expr_child(arena, value, has));
            CN_TRY(gr_expr_child(arena, value, entry));
            if (present == 0)
                present = has;
            else
                CN_TRY(gr_expr2(arena, PLAN_EXPR_OR, 0, present, has, &present));
        }
        CN_TRY(gr_place(ctx, &frame->current, &frame->row.n_cols, &subs));
        CN_TRY(gr_filter(ctx, frame, present, nullptr));
        if (by_mod == nullptr) return gr_project(ctx, frame, value, nullptr, CUR_VALUE);
        plan_ref history = frame->row.path_cols;
        CN_TRY(gr_project(ctx, frame, value, nullptr, CUR_VALUE));
        frame->row.path_cols = history;
        subs = (struct lower_subs){0};
        CN_TRY(by_value(step, by_mod, ROLE_BY, frame->row.cur_col, &subs, &value, &descending, nullptr));
        if (step->by_there != 0) CN_TRY(gr_filter(ctx, frame, step->by_there, &subs));
        return gr_project(ctx, frame, value, &subs, CUR_VALUE);
    }
    if (args - first == 1) {
        plan_ref arg = 0, value = 0, present = 0, name = 0;
        uint32_t col = PLAN_COL_NONE;
        CN_TRY(arg_of(step, first, &arg));
        CN_TRY(select_key(step, arg, &subs, &col, &value, &present));
        bool listed = false;
        if (col != PLAN_COL_NONE && (pop == GREMLIN_KW_ALL || pop == GREMLIN_KW_MIXED || pop == GREMLIN_KW_FIRST)) {
            CN_TRY(gr_name_of(ctx, arg, 0, &name));
            CN_TRY(select_bindings(step, name, pop, &col, &value, &listed));
        }
        struct lang_ast by_ast;
        const struct lang_ast *by_mod = nullptr;
        CN_TRY(by_at(step, 0, &by_ast, &by_mod));
        uint8_t kind = CUR_VALUE;
        if (col != PLAN_COL_NONE) CN_TRY(col_kind(ctx, &frame->row, col, &kind));
        if (present != 0 && !step->planning) CN_TRY(gr_filter(ctx, frame, present, nullptr));
        plan_ref by_arg = 0;
        uint64_t by_args = 0;
        if (by_mod != nullptr) CN_TRY(gr_args(arena, by_mod, &by_args));
        if (by_args == 1) CN_TRY(gr_arg(arena, by_mod, 0, &by_arg));
        if (by_mod != nullptr) {
            bool descending = false;
            if (col == PLAN_COL_NONE && (by_arg == 0 || !gr_is_traversal(arena, by_arg))) {
                // A computed key is projected first, so that by() has a column to start from.
                BUILDING(step);
                CN_TRY(gr_project(ctx, frame, value, &subs, CUR_VALUE));
                subs = (struct lower_subs){0};
                col = frame->row.cur_col;
            }
            CN_TRY(by_value(step, by_mod, ROLE_BY, col, &subs, &value, &descending, nullptr));
            kind = CUR_VALUE;
        }
        BUILDING(step);
        // A by() that yields nothing for the traverser leaves it out.
        if (by_mod != nullptr && step->by_there != 0) CN_TRY(gr_filter(ctx, frame, step->by_there, &subs));
        return gr_project(ctx, frame, value, &subs, kind);
    }
    plan_ref map = 0, present = 0, there = 0;
    CN_TRY(gr_expr(arena, PLAN_EXPR_MAP, 0, 0, 0, &map));
    for (uint64_t i = first; i < args; i++) {
        plan_ref arg = 0, value = 0, name = 0, entry = 0, key_present = 0;
        uint32_t col = PLAN_COL_NONE;
        CN_TRY(arg_of(step, i, &arg));
        CN_TRY(select_key(step, arg, &subs, &col, &value, &key_present));
        bool listed = false;
        if (col != PLAN_COL_NONE && (pop == GREMLIN_KW_ALL || pop == GREMLIN_KW_MIXED || pop == GREMLIN_KW_FIRST)) {
            CN_TRY(gr_name_of(ctx, arg, 0, &name));
            CN_TRY(select_bindings(step, name, pop, &col, &value, &listed));
        }
        if (pop == GREMLIN_KW_ALL && !listed) {
            CN_TRY(gr_expr2(arena, PLAN_EXPR_LIST, 0, value, 0, &value));
            col = PLAN_COL_NONE;
        }
        if (present == 0)
            present = key_present;
        else if (key_present != 0)
            CN_TRY(gr_expr2(arena, PLAN_EXPR_AND, 0, present, key_present, &present));
        struct lang_ast by_ast;
        const struct lang_ast *by_mod = nullptr;
        CN_TRY(by_at(step, (uint32_t)(i - first), &by_ast, &by_mod));
        if (by_mod != nullptr) {
            bool descending = false;
            CN_TRY(by_value(step, by_mod, ROLE_BY + (uint32_t)i, col, &subs, &value, &descending, nullptr));
            CN_TRY(by_there_and(step, &there));
        }
        CN_TRY(gr_name_of(ctx, arg, FMT_NAME_PROPERTY, &name));
        CN_TRY(gr_expr(arena, PLAN_EXPR_PROP, 0, PLAN_ID_ANY, name, &entry));
        CN_TRY(gr_expr_child(arena, entry, value));
        CN_TRY(gr_expr_child(arena, map, entry));
    }
    BUILDING(step);
    if (present != 0) CN_TRY(gr_filter(ctx, frame, present, nullptr));
    // A by() that yields nothing for one key leaves the traverser out.
    if (there != 0) CN_TRY(gr_filter(ctx, frame, there, &subs));
    return gr_project(ctx, frame, map, &subs, CUR_VALUE);
}

/* project(keys...).by(...): a map of each key to its by() value for the current traverser. */
static cn_status lower_project_step(struct step_ctx *step)
{
    struct lower_ctx *ctx = step->ctx;
    struct plan_arena *arena = ctx->arena;
    struct lower_frame *frame = step->frame;
    struct lower_subs subs = {0};
    uint64_t args = arg_count(step);
    uint32_t bys = 0;
    CN_TRY(count_modulators(step, GREMLIN_KW_BY, &bys));
    plan_ref pairs = 0, map = 0;
    for (uint64_t i = 0; i < args; i++) {
        plan_ref arg = 0, value = 0, key = 0, ref = 0;
        struct lang_ast by_mod;
        bool found = false, descending = false;
        CN_TRY(arg_of(step, i, &arg));
        if (i < bys) CN_TRY(modulator(step, GREMLIN_KW_BY, (uint32_t)i, &ref, &by_mod, &found));
        CN_TRY(gr_value(step, arg, 0, &subs, &key));
        CN_TRY(by_value(step, found ? &by_mod : nullptr, ROLE_BY + (uint32_t)i, frame->row.cur_col, &subs, &value,
                        &descending, nullptr));
        CN_TRY(plan_list_append(arena, &pairs, key));
        CN_TRY(plan_list_append(arena, &pairs, step->by_given));
    }
    BUILDING(step);
    CN_TRY(gr_call_list(ctx, &step->call, "project:map", pairs, &map));
    return gr_project(ctx, frame, map, &subs, CUR_VALUE);
}

static bool is_math_function(const char *word, size_t len)
{
    static const char *const names[] = {"abs",  "acos", "asin",  "atan",  "cbrt",     "ceil",    "cos",
                                        "cosh", "exp",  "expm1", "floor", "log",      "log10",   "log1p",
                                        "log2", "sin",  "sinh",  "sqrt",  "tan",      "tanh",    "signum",
                                        "pow",  "e",    "pi",    "phi",   "toradian", "todegree"};
    for (size_t i = 0; i < sizeof names / sizeof names[0]; i++)
        if (strlen(names[i]) == len && memcmp(names[i], word, len) == 0) return true;
    return false;
}

/* A window over the decoded text of a string literal, read at any offset: the scanner reads it in pieces, so the text
 * has no length limit. */
struct math_bytes {
    struct lang_scanner *scan;
    struct lang_token token;
    uint64_t win_at;
    uint32_t win_len;
    uint8_t win[256];
};

/* byte at at, -1 past end. */
static cn_status math_byte_at(struct math_bytes *text, uint64_t at, int *out)
{
    if (at < text->win_at || at - text->win_at >= text->win_len) {
        uint32_t n = 0;
        CN_TRY(lang_token_text_at(text->scan, &text->token, at, text->win, sizeof text->win, &n));
        text->win_at = at;
        text->win_len = n;
        if (n == 0) {
            *out = -1;
            return CN_OK;
        }
    }
    *out = text->win[at - text->win_at];
    return CN_OK;
}

/* A word of the expression, read through its window. */
struct math_word {
    struct math_bytes *text;
    uint64_t from;
};

static cn_status math_word_read(const struct base_src *src, uint64_t off, uint8_t *dst, uint32_t cap, uint32_t *n)
{
    const struct math_word *word = src->ctx;
    for (*n = 0; *n < cap && off + *n < src->len; (*n)++) {
        int byte = -1;
        CN_TRY(math_byte_at(word->text, word->from + off + *n, &byte));
        if (byte < 0) return CN_ERR_INTERNAL;
        dst[*n] = (uint8_t)byte;
    }
    return CN_OK;
}

/* Whether name is already a variable of the map. */
static cn_status math_var_known(struct lower_ctx *ctx, plan_ref vars, plan_ref name, bool *known)
{
    struct plan_expr map, entry;
    CN_TRY(plan_arena_read(ctx->arena, vars, &map, sizeof map));
    *known = false;
    for (uint32_t i = 0; i < map.child_count && !*known; i++) {
        plan_ref child = 0;
        CN_TRY(plan_list_get(ctx->arena, map.children, i, &child));
        CN_TRY(plan_arena_read(ctx->arena, child, &entry, sizeof entry));
        *known = gr_name_equal(ctx, entry.aux, name);
    }
    return CN_OK;
}

/* The initial value of the withSideEffect() variable name, or 0 when there is none. */
static cn_status math_effect_init(struct step_ctx *step, plan_ref name, plan_ref *init)
{
    *init = 0;
    for (plan_ref ref = step->frame->effects; ref != 0;) {
        struct lower_effect effect;
        CN_TRY(plan_arena_read(step->ctx->arena, ref, &effect, sizeof effect));
        if (gr_name_equal(step->ctx, effect.name, name)) {
            *init = effect.init;
            return CN_OK;
        }
        ref = effect.below;
    }
    return CN_OK;
}

/* math(expression).by(...): the registry's math over the expression, passed as the string constant that it is, and a
 * map of its variables. _ is the current value and every other variable is a label, each read through the next by() in
 * order of first use. */
static cn_status lower_math(struct step_ctx *step)
{
    struct lower_ctx *ctx = step->ctx;
    struct plan_arena *arena = ctx->arena;
    struct lower_frame *frame = step->frame;
    struct lower_subs subs = {0};
    plan_ref arg = 0, text = 0, vars = 0;
    CN_TRY(arg_of(step, 0, &arg));
    struct lang_ast ast;
    CN_TRY(gremlin_ast_get(arena, arg, &ast));
    if (ast.kind != LANG_AST_LITERAL || (uint16_t)(ast.token >> 16) != LANG_TOK_STRING)
        return gr_unsupported(ctx, &step->call);
    struct math_bytes source = {
        .scan = ctx->parser->scanner,
        .token = {.kind = LANG_TOK_STRING, .flags = (uint16_t)ast.token, .offset = ast.offset, .len = ast.len}};
    CN_TRY(gr_literal(ctx, &ast, &text));
    CN_TRY(gr_expr(arena, PLAN_EXPR_MAP, 0, 0, 0, &vars));
    uint32_t used = 0;
    uint64_t at = 0;
    int prev = -1;
    for (;;) {
        int byte = -1;
        CN_TRY(math_byte_at(&source, at, &byte));
        if (byte < 0) break;
        bool start = (byte >= 'a' && byte <= 'z') || (byte >= 'A' && byte <= 'Z') || byte == '_';
        bool number_suffix = (prev >= '0' && prev <= '9') || prev == '.';
        prev = byte;
        if (!start) {
            at++;
            continue;
        }
        // Function names are short, so only the first bytes of a word are kept to recognize them.
        char head[8];
        const uint64_t word_at = at;
        uint64_t word_len = 0;
        for (;; at++, word_len++) {
            int letter = -1;
            CN_TRY(math_byte_at(&source, at, &letter));
            bool name = letter >= 0 && ((letter >= 'a' && letter <= 'z') || (letter >= 'A' && letter <= 'Z') ||
                                        (letter >= '0' && letter <= '9') || letter == '_');
            if (!name) break;
            if (word_len < sizeof head) head[word_len] = (char)letter;
        }
        if (number_suffix || (word_len <= sizeof head && is_math_function(head, (size_t)word_len))) continue;
        struct math_word word = {&source, word_at};
        const struct base_src word_src = {.len = word_len, .read_at = math_word_read, .ctx = &word};
        uint32_t col = frame->row.cur_col;
        plan_ref name = 0, value = 0, entry = 0;
        bool known = false;
        CN_TRY(gr_name_src(ctx, &word_src, FMT_NAME_PROPERTY, step->call.offset, &name));
        CN_TRY(math_var_known(ctx, vars, name, &known));
        if (known) continue;
        plan_ref init = 0;
        bool from_map = false;
        if (!(word_len == 1 && head[0] == '_')) {
            CN_TRY(gr_tag_find(ctx, &frame->row, name, &col));
            if (col == PLAN_COL_NONE) CN_TRY(math_effect_init(step, name, &init));
            // Not a label: on a map traverser, such as a project() result, the variable is a key of the map.
            from_map = col == PLAN_COL_NONE && init == 0 && frame->row.cur_kind == CUR_VALUE;
            if (col == PLAN_COL_NONE && init == 0 && !from_map) {
                char shown[64], message[128];
                uint32_t n = 0;
                CN_TRY(word_src.read_at(&word_src, 0, (uint8_t *)shown, sizeof shown, &n));
                (void)snprintf(message, sizeof message, "the math() variable %.*s is not a step label", (int)n, shown);
                return gremlin_error(ctx->parser, CN_ERR_SEMANTIC, GREMLIN_DETAIL_NOT_SUPPORTED, CN_DIAG_OTHER,
                                     step->call.offset, message);
            }
        }
        if (init != 0) {
            value = init;
        } else if (from_map) {
            plan_ref cur = 0;
            CN_TRY(gr_cur(ctx, frame, &cur));
            CN_TRY(prop_of(ctx, cur, name, &value));
        } else {
            struct lang_ast by_ast;
            const struct lang_ast *by_mod = nullptr;
            bool descending = false;
            CN_TRY(by_at(step, used, &by_ast, &by_mod));
            CN_TRY(by_value(step, by_mod, ROLE_BY + used, col, &subs, &value, &descending, nullptr));
            // A traverser whose by() gives no value is left out.
            if (!step->planning && step->by_there != 0) CN_TRY(gr_filter(ctx, frame, step->by_there, &subs));
            used++;
        }
        CN_TRY(gr_expr(arena, PLAN_EXPR_PROP, 0, PLAN_ID_ANY, name, &entry));
        CN_TRY(gr_expr_child(arena, entry, value));
        CN_TRY(gr_expr_child(arena, vars, entry));
    }
    BUILDING(step);
    const plan_ref args[2] = {text, vars};
    plan_ref value = 0;
    CN_TRY(gr_call_expr(ctx, &step->call, "math", args, 2, &value));
    return gr_project(ctx, frame, value, &subs, CUR_VALUE);
}
/* Branching */

/* The step labels that a branch's own as() steps set, each added to *names once: the branch hands their columns
 * back. */
static cn_status branch_names(struct lower_ctx *ctx, plan_ref arg, plan_ref *names)
{
    struct plan_arena *arena = ctx->arena;
    plan_ref list = 0;
    uint64_t from = 0, end = 0, known = 0;
    if (!gr_is_traversal(arena, arg)) return CN_OK;
    CN_TRY(gr_chain(arena, arg, &list, &from, &end));
    for (uint64_t i = from; i < end; i++) {
        plan_ref ref = 0;
        struct lang_ast call;
        uint64_t labels = 0;
        CN_TRY(plan_list_get(arena, list, i, &ref));
        CN_TRY(gremlin_ast_get(arena, ref, &call));
        if (call.op != GREMLIN_KW_AS) continue;
        CN_TRY(gr_args(arena, &call, &labels));
        for (uint64_t k = 0; k < labels; k++) {
            plan_ref label = 0, name = 0;
            bool seen = false;
            CN_TRY(gr_arg(arena, &call, k, &label));
            CN_TRY(gr_name_of(ctx, label, 0, &name));
            CN_TRY(plan_list_count(arena, *names, &known));
            for (uint64_t j = 0; j < known && !seen; j++) {
                plan_ref other = 0;
                CN_TRY(plan_list_get(arena, *names, j, &other));
                seen = gr_name_equal(ctx, other, name);
            }
            if (!seen) CN_TRY(plan_list_append(arena, names, name));
        }
    }
    return CN_OK;
}

/* The handed-back label columns after the branch row, as tags; absent is set when a branch may not set them. */
static cn_status adopt_names(struct lower_ctx *ctx, struct lower_frame *frame, plan_ref names, bool absent)
{
    uint64_t count = 0;
    CN_TRY(plan_list_count(ctx->arena, names, &count));
    for (uint64_t i = 0; i < count; i++) {
        plan_ref name = 0;
        CN_TRY(plan_list_get(ctx->arena, names, i, &name));
        CN_TRY(gr_tag_add(ctx, &frame->row, name, frame->row.n_cols++, CUR_VALUE));
        struct lower_tag tag;
        CN_TRY(plan_arena_read(ctx->arena, frame->row.tags, &tag, sizeof tag));
        tag.absent = absent;
        CN_TRY(plan_arena_write(ctx->arena, frame->row.tags, &tag, sizeof tag));
    }
    return CN_OK;
}

/* A branch with no steps, the Argument, the prefix filter and the branch row, unbound for the other labels that
 * branches hand back: */
static cn_status identity_branch(struct lower_ctx *ctx, const struct lower_row *row, plan_ref prefix, uint32_t keep,
                                 plan_ref names, plan_ref *out)
{
    struct plan_arena *arena = ctx->arena;
    if (keep != 0)
        CN_TRY(gr_unroll(ctx, 0, keep, out));
    else
        CN_TRY(plan_node_new(arena, PLAN_OP_ARGUMENT, out));
    if (prefix != 0) {
        struct plan_filter filter = {.predicate = prefix};
        CN_TRY(gr_node(arena, PLAN_OP_FILTER, *out, sizeof filter, &filter, out));
    }
    plan_ref items = 0, expr = 0;
    for (uint32_t col = 0; col < keep; col++) {
        CN_TRY(gr_column(arena, col, &expr));
        CN_TRY(plan_list_append(arena, &items, expr));
    }
    CN_TRY(gr_column(arena, row->cur_col, &expr));
    CN_TRY(plan_list_append(arena, &items, expr));
    if (row->track_path) {
        CN_TRY(gr_path_expr(ctx, row, &expr));
        CN_TRY(plan_list_append(arena, &items, expr));
    }
    if (row->sack_col != PLAN_COL_NONE) {
        CN_TRY(gr_column(arena, row->sack_col, &expr));
        CN_TRY(plan_list_append(arena, &items, expr));
    }
    if (row->loops_col != PLAN_COL_NONE) {
        CN_TRY(gr_column(arena, row->loops_col, &expr));
        CN_TRY(plan_list_append(arena, &items, expr));
    }
    uint64_t count = 0;
    CN_TRY(plan_list_count(arena, names, &count));
    for (uint64_t i = 0; i < count; i++) {
        plan_ref name = 0;
        uint32_t col = PLAN_COL_NONE;
        val_ref unset = {.tag = FMT_TAG_UNBOUND};
        CN_TRY(plan_list_get(arena, names, i, &name));
        CN_TRY(gr_tag_find(ctx, row, name, &col));
        if (col == PLAN_COL_NONE)
            CN_TRY(gr_const(ctx, 0, &unset, &expr));
        else
            CN_TRY(gr_column(arena, col, &expr));
        CN_TRY(plan_list_append(arena, &items, expr));
    }
    struct plan_project record = {.items = items};
    return gr_node(arena, PLAN_OP_PROJECT, *out, sizeof record, &record, out);
}

/* A branch to look at, in the branch that contains it. */
struct branch_visit {
    plan_ref below, parent, arg;
};

static cn_status branch_push(struct plan_arena *arena, plan_ref parent, plan_ref arg, plan_ref *pending)
{
    struct branch_visit visit = {.below = *pending, .parent = parent, .arg = arg};
    return plan_arena_new(arena, &visit, sizeof visit, pending);
}

/* Whether a branch has state that is carried across traversers: step that counts, reduces, orders, dedups, collects, or
 * limits at its top level or in a branch of a union() or choice. Each branch keeps its answer, so the levels of a nest
 * that ask one after another look at each branch once. */
static cn_status branch_stateful(struct lower_ctx *ctx, plan_ref arg, bool *out)
{
    struct plan_arena *arena = ctx->arena;
    plan_ref pending = 0;
    CN_TRY(branch_push(arena, 0, arg, &pending));
    while (pending != 0 && !*out) {
        plan_ref at = pending, list = 0;
        uint64_t from = 0, end = 0;
        struct branch_visit visit;
        struct lang_ast branch;
        CN_TRY(plan_arena_read(arena, at, &visit, sizeof visit));
        pending = visit.below;
        if (!gr_is_traversal(arena, visit.arg)) continue;
        CN_TRY(gremlin_ast_get(arena, visit.arg, &branch));
        *out = (branch.flags & GREMLIN_BRANCH_STATEFUL) != 0;
        if ((branch.flags & GREMLIN_BRANCH_SEEN) == 0) {
            branch.flags |= GREMLIN_BRANCH_SEEN;
            CN_TRY(gremlin_ast_put(arena, visit.arg, &branch));
            CN_TRY(gr_chain(arena, visit.arg, &list, &from, &end));
        }
        for (uint64_t i = from; i < end && !*out; i++) {
            plan_ref ref = 0, first = 0;
            struct lang_ast call;
            CN_TRY(plan_list_get(arena, list, i, &ref));
            CN_TRY(gremlin_ast_get(arena, ref, &call));
            uint64_t args = 0;
            uint16_t scope = 0;
            CN_TRY(gr_args(arena, &call, &args));
            if (args > 0) CN_TRY(gr_arg(arena, &call, 0, &first));
            if (first != 0) CN_TRY(gr_enum(arena, first, GREMLIN_ENUM_SCOPE, &scope));
            switch (call.op) {
            case GREMLIN_KW_COUNT:
            case GREMLIN_KW_SUM:
            case GREMLIN_KW_MAX:
            case GREMLIN_KW_MIN:
            case GREMLIN_KW_MEAN:
            case GREMLIN_KW_ORDER:
            case GREMLIN_KW_DEDUP:
            case GREMLIN_KW_LIMIT:
            case GREMLIN_KW_RANGE:
            case GREMLIN_KW_TAIL:
            case GREMLIN_KW_SKIP:
            case GREMLIN_KW_SAMPLE: *out = scope != GREMLIN_KW_LOCAL; break;
            case GREMLIN_KW_FOLD:
            case GREMLIN_KW_GROUP:
            case GREMLIN_KW_GROUPCOUNT:
            case GREMLIN_KW_AGGREGATE:
            case GREMLIN_KW_BARRIER:
            case GREMLIN_KW_CAP:
            case GREMLIN_KW_TREE: *out = true; break;
            case GREMLIN_KW_UNION:
            case GREMLIN_KW_CHOOSE:
            case GREMLIN_KW_BRANCH:
            case GREMLIN_KW_OPTION:
                for (uint64_t a = 0; a < args; a++) {
                    plan_ref nested = 0;
                    CN_TRY(gr_arg(arena, &call, a, &nested));
                    CN_TRY(branch_push(arena, at, nested, &pending));
                }
                break;
            default: break;
            }
        }
        // The branches seen by now that are not around this one were looked at to their end.
        while (*out && at != 0) {
            CN_TRY(plan_arena_read(arena, at, &visit, sizeof visit));
            CN_TRY(gremlin_ast_get(arena, visit.arg, &branch));
            branch.flags |= GREMLIN_BRANCH_STATEFUL;
            CN_TRY(gremlin_ast_put(arena, visit.arg, &branch));
            at = visit.parent;
        }
    }
    return CN_OK;
}

/* Runs the branches of a step together: the rows of all traversers go into one list, which each branch unrolls, so a
 * branch that keeps state sees all of them, as in TinkerPop. With no traverser, no branch runs. The columns of the row
 * come back in their places, with the branch's columns after them. */
static cn_status apply_together(struct lower_ctx *ctx, struct lower_frame *frame, plan_ref branches, uint64_t count,
                                plan_ref names)
{
    struct plan_arena *arena = ctx->arena;
    uint32_t n = frame->row.n_cols;
    plan_ref row = 0, item = 0, items = 0, list = 0, none = 0, test = 0, inner = 0, apply = 0;
    CN_TRY(gr_expr(arena, PLAN_EXPR_LIST, 0, 0, 0, &row));
    for (uint32_t col = 0; col < n; col++) {
        plan_ref column = 0;
        CN_TRY(gr_column(arena, col, &column));
        CN_TRY(gr_expr_child(arena, row, column));
    }
    CN_TRY(gr_agg_item(ctx, ctx->call, "fold", &row, 1, &item));
    CN_TRY(plan_list_append(arena, &items, item));
    struct plan_aggregate fold = {.functions = items};
    CN_TRY(gr_node(arena, PLAN_OP_AGGREGATE, frame->current, sizeof fold, &fold, &frame->current));
    CN_TRY(gr_column(arena, 0, &list));
    CN_TRY(gr_expr(arena, PLAN_EXPR_LIST, 0, 0, 0, &none));
    CN_TRY(gr_expr2(arena, PLAN_EXPR_COMPARE, PLAN_CMP_NE, list, none, &test));
    struct plan_filter some = {.predicate = test};
    CN_TRY(gr_node(arena, PLAN_OP_FILTER, frame->current, sizeof some, &some, &frame->current));
    uint64_t labels = 0;
    CN_TRY(plan_list_count(arena, names, &labels));
    uint32_t width = gr_branch_width(&frame->row) + (uint32_t)labels;
    if (count == 1)
        CN_TRY(plan_list_get(arena, branches, 0, &inner));
    else
        CN_TRY(gr_union(ctx, branches, n + width, &inner));
    struct plan_apply record = {.mark_col = PLAN_COL_NONE};
    CN_TRY(plan_list_append(arena, &record.arguments, 0));
    CN_TRY(gr_node(arena, PLAN_OP_APPLY, frame->current, sizeof record, &record, &apply));
    CN_TRY(plan_node_child_add(arena, apply, inner));
    CN_TRY(gr_node_flags(arena, apply, PLAN_NODE_ONE_ROW_PER_CHUNK, PLAN_JOIN_INNER));
    // The list column goes, and the row's columns are back in their places.
    plan_ref kept = 0;
    for (uint32_t col = 1; col <= n + width; col++) {
        plan_ref column = 0;
        CN_TRY(gr_column(arena, col, &column));
        CN_TRY(plan_list_append(arena, &kept, column));
    }
    struct plan_project narrow = {.items = kept};
    CN_TRY(gr_node(arena, PLAN_OP_PROJECT, apply, sizeof narrow, &narrow, &frame->current));
    frame->row.n_cols = n + width - (uint32_t)labels;
    gr_adopt_branch(&frame->row, n);
    return adopt_names(ctx, frame, names, true);
}

/* Branch plans run per traverser, with their rows in branch order or, when together is set, over all traversers at
 * once. */
static cn_status apply_branches(struct lower_ctx *ctx, struct lower_frame *frame, plan_ref branches, uint64_t count,
                                bool together, plan_ref names)
{
    struct plan_arena *arena = ctx->arena;
    plan_ref inner = 0;
    if (together && count > 0) return apply_together(ctx, frame, branches, count, names);
    uint64_t labels = 0;
    CN_TRY(plan_list_count(arena, names, &labels));
    uint32_t width = gr_branch_width(&frame->row) + (uint32_t)labels;
    if (count == 0) {
        struct plan_values none = {.n_cols = width};
        CN_TRY(gr_node(arena, PLAN_OP_VALUES, 0, sizeof none, &none, &inner));
    } else if (count == 1) {
        CN_TRY(plan_list_get(arena, branches, 0, &inner));
    } else {
        CN_TRY(gr_union(ctx, branches, width, &inner));
    }
    CN_TRY(gr_apply(ctx, frame, inner, PLAN_JOIN_INNER));
    return adopt_names(ctx, frame, names, true);
}

static cn_status lower_union(struct step_ctx *step)
{
    uint64_t args = arg_count(step);
    plan_ref branches = 0;
    bool together = false;
    plan_ref names = 0;
    for (uint64_t i = 0; i < args; i++) {
        plan_ref arg = 0;
        CN_TRY(arg_of(step, i, &arg));
        CN_TRY(branch_stateful(step->ctx, arg, &together));
        CN_TRY(branch_names(step->ctx, arg, &names));
    }
    for (uint64_t i = 0; i < args; i++) {
        plan_ref arg = 0, plan = 0;
        CN_TRY(arg_of(step, i, &arg));
        struct lower_request request = gr_request_of(arg, (uint32_t)i, HAND_BRANCH);
        request.together = together;
        request.hand_names = names;
        CN_TRY(gr_child(step, &request, &plan));
        if (!step->planning) CN_TRY(plan_list_append(step->ctx->arena, &branches, plan));
    }
    BUILDING(step);
    if (step->frame->current == 0) {
        // g.union(...): the branches start from one empty row.
        struct plan_values one = {.n_rows = 1};
        plan_ref row = 0;
        CN_TRY(plan_list_append(step->ctx->arena, &one.rows, row));
        CN_TRY(gr_node(step->ctx->arena, PLAN_OP_VALUES, 0, sizeof one, &one, &step->frame->current));
        step->frame->row.cur_col = PLAN_COL_NONE;
    }
    return apply_branches(step->ctx, step->frame, branches, args, together, names);
}

/* local(t), flatMap(t), map(t): t runs per traverser; map() keeps its first result. */
static cn_status lower_per_traverser(struct step_ctx *step)
{
    struct lower_ctx *ctx = step->ctx;
    plan_ref arg = 0, plan = 0;
    CN_TRY(arg_of(step, 0, &arg));
    struct lower_request request = gr_request_of(arg, 0, HAND_BRANCH);
    // local() passes its traversers on, so the labels that its own steps set stay on them; map() and flatMap() do not.
    if (step->call.op == GREMLIN_KW_LOCAL) CN_TRY(branch_names(ctx, arg, &request.hand_names));
    CN_TRY(gr_child(step, &request, &plan));
    BUILDING(step);
    if (step->call.op == GREMLIN_KW_MAP) {
        plan_ref one = 0;
        CN_TRY(gr_int(ctx, 1, &one));
        struct plan_limit record = {.limit = one};
        CN_TRY(gr_node(ctx->arena, PLAN_OP_LIMIT, plan, sizeof record, &record, &plan));
    }
    struct lower_row before = step->frame->row;
    CN_TRY(gr_apply(ctx, step->frame, plan, PLAN_JOIN_INNER));
    if (before.track_path && step->call.op != GREMLIN_KW_LOCAL) {
        step->frame->row.path_col = before.path_col;
        step->frame->row.path_cols = before.path_cols;
        CN_TRY(gr_set_current(ctx, step->frame, step->frame->row.cur_col, CUR_VALUE));
    }
    return adopt_names(ctx, step->frame, request.hand_names, false);
}

/* The branches of a choice step and the tests by which they filter. Test i is column base + i: the columns of the
 * nested traversals come first, then the projected tests. Branch prefixes name these columns in the planning pass,
 * before any of them exists. */
struct choice {
    struct lower_subs subs;
    plan_ref tests;
    plan_ref branches;
    plan_ref names; /* the labels the branches hand back */
    uint64_t count;
    uint32_t base;
    uint32_t expected_subs;
    bool together;
    uint8_t pad[7];
};

/* coalesce(): branch i runs when the branches before it have no result. */
static cn_status choice_coalesce(struct step_ctx *step, struct choice *choice)
{
    struct plan_arena *arena = step->ctx->arena;
    uint64_t args = arg_count(step);
    // Branch i runs when the branches before it have no result.
    uint64_t n = args;
    // The row of every branch counts the columns of the checks, which gr_place puts before the Apply.
    uint32_t checks = (uint32_t)(args > 0 ? args - 1 : 0);
    plan_ref none_before = 0;
    for (uint64_t i = 0; i < n; i++) {
        plan_ref arg = 0;
        CN_TRY(arg_of(step, i, &arg));
        CN_TRY(branch_names(step->ctx, arg, &choice->names));
    }
    for (uint64_t i = 0; i < n; i++) {
        plan_ref arg = 0, plan = 0, exists_plan = 0, test = 0, column = 0;
        CN_TRY(arg_of(step, i, &arg));
        struct lower_request request = gr_request_of(arg, (uint32_t)i, HAND_BRANCH);
        request.hand_names = choice->names;
        request.prefix = none_before;
        request.extra_cols = checks;
        CN_TRY(gr_child(step, &request, &plan));
        if (!step->planning) CN_TRY(plan_list_append(arena, &choice->branches, plan));
        if (i + 1 == args) break;
        struct lower_request check = gr_request_of(arg, ROLE_EXISTS + (uint32_t)i, HAND_SUB);
        check.extra_cols = (uint32_t)i; // the earlier checks' marks are placed before this one
        CN_TRY(gr_child(step, &check, &exists_plan));
        if (!step->planning) CN_TRY(gr_sub(arena, &choice->subs, exists_plan, PLAN_SUBQUERY_EXISTS, &test));
        choice->expected_subs++;
        CN_TRY(gr_column(arena, choice->base + (uint32_t)i, &column));
        CN_TRY(gr_expr2(arena, PLAN_EXPR_NOT, 0, column, 0, &column));
        if (none_before != 0) CN_TRY(gr_expr2(arena, PLAN_EXPR_AND, 0, none_before, column, &column));
        none_before = column;
    }
    choice->count = n;
    return CN_OK;
}

/* optional(t): t's results, or the current traverser when t has none. A left join runs t once, so a write in t happens
 * once. */
static cn_status lower_optional(struct step_ctx *step)
{
    struct lower_ctx *ctx = step->ctx;
    struct lower_frame *frame = step->frame;
    plan_ref arg = 0, plan = 0, fallback = 0, found = 0, kept = 0;
    CN_TRY(arg_of(step, 0, &arg));
    struct lower_request request = gr_request_of(arg, 0, HAND_BRANCH);
    CN_TRY(gr_child(step, &request, &plan));
    BUILDING(step);
    CN_TRY(gr_column(ctx->arena, frame->row.cur_col, &fallback));
    plan_ref original = 0;
    if (frame->row.track_path) CN_TRY(gr_path_expr(ctx, &frame->row, &original));
    CN_TRY(gr_apply(ctx, frame, plan, PLAN_JOIN_LEFT));
    CN_TRY(gr_column(ctx->arena, frame->row.cur_col, &found));
    plan_ref args[2] = {0}, there = 0;
    CN_TRY(call1(step, "by:there", found, &there));
    CN_TRY(gr_expr2(ctx->arena, PLAN_EXPR_CASE, PLAN_CASE_SEARCHED, there, found, &kept));
    CN_TRY(gr_expr_child(ctx->arena, kept, fallback));
    CN_TRY(gr_project(ctx, frame, kept, nullptr, CUR_VALUE));
    if (frame->row.track_path) {
        uint32_t current = frame->row.cur_col;
        CN_TRY(gr_column(ctx->arena, frame->row.path_col, &args[0]));
        args[1] = original;
        CN_TRY(gr_call_expr(ctx, &step->call, "coalesce", args, 2, &kept));
        CN_TRY(gr_project(ctx, frame, kept, nullptr, CUR_VALUE));
        frame->row.path_col = frame->row.cur_col;
        frame->row.cur_col = current;
        frame->row.path_cols = 0;
    }
    return CN_OK;
}

/* choose(test, then[, else]): the test is the existence of a traversal's results, or a predicate on the current
 * value. */
static cn_status choice_test(struct step_ctx *step, struct choice *choice)
{
    struct lower_ctx *ctx = step->ctx;
    struct plan_arena *arena = step->ctx->arena;
    struct lower_frame *frame = step->frame;
    uint64_t args = arg_count(step);
    plan_ref arg0 = 0;
    CN_TRY(arg_of(step, 0, &arg0));
    // choose(test, then[, else]): the test is the existence of a traversal's results, or a predicate on the current
    // value.
    plan_ref test = 0, plan = 0, column = 0, negated = 0;
    if (gr_is_traversal(arena, arg0)) {
        struct lower_request check = gr_request_of(arg0, ROLE_EXISTS, HAND_SUB);
        CN_TRY(gr_child(step, &check, &plan));
        if (!step->planning) CN_TRY(gr_sub(arena, &choice->subs, plan, PLAN_SUBQUERY_EXISTS, &test));
        choice->expected_subs = 1;
    } else {
        plan_ref cur = 0;
        CN_TRY(gr_cur(ctx, frame, &cur));
        CN_TRY(gr_predicate(step, cur, arg0, &choice->subs, &test));
        if (!step->planning) CN_TRY(plan_list_append(arena, &choice->tests, test));
    }
    CN_TRY(gr_column(arena, choice->base, &column));
    CN_TRY(gr_expr2(arena, PLAN_EXPR_NOT, 0, column, 0, &negated));
    for (uint64_t i = 1; i < args; i++) {
        plan_ref arg = 0;
        CN_TRY(arg_of(step, i, &arg));
        CN_TRY(branch_stateful(ctx, arg, &choice->together));
        CN_TRY(branch_names(ctx, arg, &choice->names));
    }
    for (uint64_t i = 1; i < args; i++) {
        plan_ref arg = 0;
        CN_TRY(arg_of(step, i, &arg));
        struct lower_request request = gr_request_of(arg, (uint32_t)i, HAND_BRANCH);
        request.hand_names = choice->names;
        // The test column is placed before the Apply, so the row of each branch counts it.
        request.extra_cols = 1;
        request.together = choice->together;
        request.prefix = i == 1 ? column : negated;
        CN_TRY(gr_child(step, &request, &plan));
        if (!step->planning) CN_TRY(plan_list_append(arena, &choice->branches, plan));
    }
    choice->count = args - 1;
    if (args == 2 && !step->planning) {
        plan_ref identity = 0;
        CN_TRY(identity_branch(ctx, &frame->row, negated, choice->together ? choice->base + 1 : 0, choice->names,
                               &identity));
        CN_TRY(plan_list_append(arena, &choice->branches, identity));
        choice->count++;
    }
    return CN_OK;
}

/* Whether the picked value in value_col matches an option's key: the mark of its traversal in key_col, a predicate, or
 * equality with a value. */
static cn_status option_test(struct step_ctx *step, plan_ref key, uint16_t pick, uint32_t i, uint32_t value_col,
                             uint32_t key_col, plan_ref *out)
{
    struct plan_arena *arena = step->ctx->arena;
    if (key_col != PLAN_COL_NONE) return gr_column(arena, key_col, out);
    plan_ref value = 0;
    CN_TRY(gr_column(arena, value_col, &value));
    plan_ref present = 0;
    CN_TRY(call1(step, "by:there", value, &present));
    if (pick == GREMLIN_KW_UNPRODUCTIVE) return gr_expr2(arena, PLAN_EXPR_NOT, 0, present, 0, out);
    struct lang_ast key_ast;
    CN_TRY(gremlin_ast_get(arena, key, &key_ast));
    plan_ref test = 0;
    if (key_ast.kind == GREMLIN_AST_CALL && (key_ast.flags & GREMLIN_CALL_PARENS)) {
        CN_TRY(gr_predicate(step, value, key, nullptr, &test));
    } else {
        plan_ref constant = 0;
        CN_TRY(gr_value(step, key, ROLE_OPTION + 500 + i, nullptr, &constant));
        CN_TRY(gr_expr2(arena, PLAN_EXPR_COMPARE, PLAN_CMP_EQ, value, constant, &test));
    }
    // An absent value matches no option: the test is false, not unknown, so the options after it still see the value.
    return gr_expr2(arena, PLAN_EXPR_AND, 0, present, test, out);
}

/* choose(t).option(key, branch) and branch(t).option(...): the value of t against the key of each option. */
static cn_status choice_options(struct step_ctx *step, struct choice *choice)
{
    struct lower_ctx *ctx = step->ctx;
    struct plan_arena *arena = step->ctx->arena;
    struct lower_frame *frame = step->frame;
    uint16_t keyword = step->call.op;
    plan_ref arg0 = 0;
    CN_TRY(arg_of(step, 0, &arg0));
    // choose(t).option(key, branch) and branch(t).option(...): the value of t against the key of each option.
    plan_ref plan = 0, picked = 0;
    uint16_t function = 0;
    uint32_t options = 0, keyed = 0;
    CN_TRY(count_modulators(step, GREMLIN_KW_OPTION, &options));
    // A traversal key is an EXISTS sub-plan on the picked value, with one column each after the picker's.
    for (uint32_t i = 0; i < options; i++) {
        plan_ref ref = 0, key = 0;
        struct lang_ast option;
        bool found = false;
        uint64_t option_args = 0;
        CN_TRY(modulator(step, GREMLIN_KW_OPTION, i, &ref, &option, &found));
        CN_TRY(gr_args(arena, &option, &option_args));
        if (option_args != 2) return gr_unsupported(ctx, &option);
        CN_TRY(gr_arg(arena, &option, 0, &key));
        keyed += gr_is_traversal(arena, key);
        plan_ref body = 0;
        CN_TRY(gr_arg(arena, &option, 1, &body));
        CN_TRY(branch_stateful(ctx, body, &choice->together));
        CN_TRY(branch_names(ctx, body, &choice->names));
    }
    CN_TRY(gr_enum(arena, arg0, GREMLIN_ENUM_T, &function));
    uint32_t value_col = choice->base, key_col = choice->base + 1;
    if (function != 0) {
        value_col = choice->base + keyed;
        key_col = choice->base;
        plan_ref cur = 0;
        CN_TRY(gr_cur(ctx, frame, &cur));
        CN_TRY(token_value(step, function, cur, &picked));
        if (!step->planning) CN_TRY(plan_list_append(arena, &choice->tests, picked));
    } else if (gr_is_traversal(arena, arg0)) {
        struct lower_request check = gr_request_of(arg0, ROLE_EXISTS, HAND_SUB);
        CN_TRY(gr_child(step, &check, &plan));
        if (!step->planning) {
            CN_TRY(gr_sub(arena, &choice->subs, plan, PLAN_SUBQUERY_VALUE, &picked));
            CN_TRY(unbound_on_miss(arena, picked));
        }
        choice->expected_subs = 1;
    } else {
        return gr_unsupported(ctx, &step->call);
    }
    plan_ref none = 0, matched = 0, claimed = 0;
    bool has_none = false;
    for (uint32_t i = 0, keys_seen = 0; i < options; i++) {
        plan_ref ref = 0, key = 0, body = 0, test = 0;
        struct lang_ast option;
        bool found = false;
        CN_TRY(modulator(step, GREMLIN_KW_OPTION, i, &ref, &option, &found));
        CN_TRY(gr_arg(arena, &option, 0, &key));
        CN_TRY(gr_arg(arena, &option, 1, &body));
        uint16_t pick = 0;
        CN_TRY(gr_enum(arena, key, GREMLIN_ENUM_PICK, &pick));
        if (pick == GREMLIN_KW_NONE) {
            if (!has_none) none = ref;
            has_none = true;
            continue;
        }
        uint32_t col = PLAN_COL_NONE;
        if (pick == 0 && gr_is_traversal(arena, key)) {
            col = key_col + keys_seen++;
            struct lower_request check = gr_request_of(key, ROLE_OPTION + 700 + i, HAND_SUB);
            check.extra_cols = col - choice->base; // the picked value and earlier keys' marks, placed before it
            if (function != 0) {
                plan_ref cur = 0;
                CN_TRY(gr_cur(ctx, frame, &cur));
                CN_TRY(token_value(step, function, cur, &check.start_expr));
            } else {
                check.start_col = value_col;
            }
            CN_TRY(gr_child(step, &check, &plan));
            plan_ref exists = 0;
            if (!step->planning) CN_TRY(gr_sub(arena, &choice->subs, plan, PLAN_SUBQUERY_EXISTS, &exists));
            choice->expected_subs++;
        }
        if (pick != GREMLIN_KW_ANY) {
            plan_ref again = 0;
            CN_TRY(option_test(step, key, pick, i, value_col, col, &test));
            CN_TRY(option_test(step, key, pick, i, value_col, col, &again));
            struct lang_ast key_ast;
            CN_TRY(gremlin_ast_get(arena, key, &key_ast));
            // choose(): a predicate or Pick.unproductive option takes a traverser only if no earlier option of those
            // kinds did. branch() and equal keys run every matching option.
            bool first_match = keyword == GREMLIN_KW_CHOOSE &&
                               (pick == GREMLIN_KW_UNPRODUCTIVE ||
                                (key_ast.kind == GREMLIN_AST_CALL && (key_ast.flags & GREMLIN_CALL_PARENS)));
            if (first_match) {
                plan_ref claim = 0;
                if (claimed != 0) {
                    plan_ref open = 0;
                    CN_TRY(gr_expr2(arena, PLAN_EXPR_NOT, 0, claimed, 0, &open));
                    CN_TRY(gr_expr2(arena, PLAN_EXPR_AND, 0, test, open, &test));
                }
                CN_TRY(option_test(step, key, pick, i, value_col, col, &claim));
                if (claimed != 0) CN_TRY(gr_expr2(arena, PLAN_EXPR_OR, 0, claimed, claim, &claim));
                claimed = claim;
            }
            if (matched != 0) CN_TRY(gr_expr2(arena, PLAN_EXPR_OR, 0, matched, again, &again));
            matched = again;
        }
        struct lower_request request = gr_request_of(body, ROLE_OPTION + i, HAND_BRANCH);
        request.hand_names = choice->names;
        request.extra_cols = 1 + keyed; // the picked value and the key tests, placed before the Apply
        request.prefix = test;
        request.together = choice->together;
        CN_TRY(gr_child(step, &request, &plan));
        if (!step->planning) CN_TRY(plan_list_append(arena, &choice->branches, plan));
        choice->count++;
    }
    // Pick.none or, for choose(), the identity: traversers whose value matches no option.
    plan_ref unmatched = 0;
    if (matched != 0)
        CN_TRY(gr_expr2(arena, PLAN_EXPR_NOT, 0, matched, 0, &unmatched));
    else
        CN_TRY(gr_bool(ctx, true, &unmatched));
    // An absent key (no value from the picker) belongs to Pick.unproductive, never to Pick.none.
    plan_ref value = 0, present = 0, absent = 0;
    CN_TRY(gr_column(arena, value_col, &value));
    CN_TRY(call1(step, "by:there", value, &present));
    CN_TRY(gr_expr2(arena, PLAN_EXPR_NOT, 0, present, 0, &absent));
    if (has_none) {
        struct lang_ast option;
        plan_ref body = 0, prefix = 0;
        CN_TRY(gremlin_ast_get(arena, none, &option));
        CN_TRY(gr_arg(arena, &option, 1, &body));
        CN_TRY(gr_expr2(arena, PLAN_EXPR_AND, 0, unmatched, present, &prefix));
        struct lower_request request = gr_request_of(body, ROLE_OPTION + 999, HAND_BRANCH);
        request.hand_names = choice->names;
        request.extra_cols = 1 + keyed;
        request.prefix = prefix;
        request.together = choice->together;
        CN_TRY(gr_child(step, &request, &plan));
        if (!step->planning) CN_TRY(plan_list_append(arena, &choice->branches, plan));
        choice->count++;
    }
    if (keyword == GREMLIN_KW_CHOOSE && !step->planning) {
        // A traverser that no option takes passes through unchanged.
        plan_ref identity = 0, keep = unmatched;
        if (has_none) CN_TRY(gr_expr2(arena, PLAN_EXPR_AND, 0, unmatched, absent, &keep));
        CN_TRY(identity_branch(ctx, &frame->row, keep, choice->together ? choice->base + 1 + keyed : 0, choice->names,
                               &identity));
        CN_TRY(plan_list_append(arena, &choice->branches, identity));
        choice->count++;
    }
    return CN_OK;
}

/* choose(), branch(), coalesce(): each branch is filtered by a test computed before the Apply. */
static cn_status lower_choice(struct step_ctx *step)
{
    struct lower_ctx *ctx = step->ctx;
    struct plan_arena *arena = ctx->arena;
    struct lower_frame *frame = step->frame;
    uint16_t keyword = step->call.op;
    struct choice choice = {.base = frame->row.n_cols};
    if (keyword == GREMLIN_KW_COALESCE) {
        CN_TRY(choice_coalesce(step, &choice));
    } else if (keyword == GREMLIN_KW_CHOOSE && arg_count(step) >= 2) {
        CN_TRY(choice_test(step, &choice));
    } else {
        CN_TRY(choice_options(step, &choice));
    }
    BUILDING(step);
    if (choice.subs.count != choice.expected_subs) return gr_unsupported(ctx, &step->call);
    CN_TRY(gr_place(ctx, &frame->current, &frame->row.n_cols, &choice.subs));
    uint64_t n_tests = 0;
    CN_TRY(plan_list_count(arena, choice.tests, &n_tests));
    if (n_tests > 0) {
        struct plan_project record = {.items = choice.tests, .keep_input = 1};
        CN_TRY(gr_node(arena, PLAN_OP_PROJECT, frame->current, sizeof record, &record, &frame->current));
        frame->row.n_cols += (uint32_t)n_tests;
    }
    return apply_branches(ctx, frame, choice.branches, choice.count, choice.together, choice.names);
}

/* repeat(): the row is narrowed to the Repeat's shape S. A traversal until() or emit() is a mark column after S,
 * computed on the input and again at the end of the body, so the Repeat tests a column; each place lowers the traversal
 * on its own. */
/* repeat(name, ...) and loops(name): the tag of a named loop's counter, kept apart from step labels of the same
 * name. */
static cn_status loop_tag_name(struct step_ctx *step, uint64_t index, plan_ref *out)
{
    struct lower_ctx *ctx = step->ctx;
    plan_ref arg = 0, name_ref = 0, text = 0;
    struct plan_name name;
    void *from = nullptr, *to = nullptr;
    CN_TRY(arg_of(step, index, &arg));
    CN_TRY(gr_name_of(ctx, arg, 0, &name_ref));
    CN_TRY(plan_arena_read(ctx->arena, name_ref, &name, sizeof name));
    if (name.is_lob) return gr_unsupported(ctx, &step->call);
    CN_TRY(plan_arena_alloc(ctx->arena, (uint32_t)name.len + 1, &text));
    CN_TRY(plan_arena_pin(ctx->arena, text, &to));
    cn_status status = plan_arena_pin(ctx->arena, name.bytes, &from);
    if (status == CN_OK) {
        ((uint8_t *)to)[0] = 1;
        memcpy((uint8_t *)to + 1, from, name.len);
        plan_arena_unpin(ctx->arena, name.bytes);
    }
    plan_arena_unpin(ctx->arena, text);
    CN_TRY(status);
    name.len++;
    name.bytes = text;
    return plan_arena_new(ctx->arena, &name, sizeof name, out);
}

/* The step labels that a repeat() body binds with as(), each once. */
static cn_status body_labels(struct step_ctx *step, plan_ref body, plan_ref *names)
{
    struct lower_ctx *ctx = step->ctx;
    plan_ref list = 0;
    uint64_t from = 0, end = 0;
    *names = 0;
    CN_TRY(gr_chain(ctx->arena, body, &list, &from, &end));
    for (uint64_t i = from; i < end; i++) {
        plan_ref ref = 0;
        struct lang_ast call;
        uint64_t args = 0, n = 0;
        CN_TRY(plan_list_get(ctx->arena, list, i, &ref));
        CN_TRY(gremlin_ast_get(ctx->arena, ref, &call));
        if (call.op != GREMLIN_KW_AS) continue;
        CN_TRY(gr_args(ctx->arena, &call, &args));
        for (uint64_t a = 0; a < args; a++) {
            plan_ref arg = 0, name = 0;
            bool seen = false;
            CN_TRY(gr_arg(ctx->arena, &call, a, &arg));
            CN_TRY(gr_name_of(ctx, arg, 0, &name));
            CN_TRY(plan_list_count(ctx->arena, *names, &n));
            for (uint64_t k = 0; k < n && !seen; k++) {
                plan_ref other = 0;
                CN_TRY(plan_list_get(ctx->arena, *names, k, &other));
                seen = gr_name_equal(ctx, other, name);
            }
            if (!seen) CN_TRY(plan_list_append(ctx->arena, names, name));
        }
    }
    return CN_OK;
}

static cn_status repeat_test(struct step_ctx *step, plan_ref modulator_ref, uint32_t role, uint32_t col,
                             plan_ref loop_name, plan_ref body_names, bool bulk, struct lower_subs *input_subs,
                             struct lower_subs *body_subs, plan_ref *out)
{
    struct lower_ctx *ctx = step->ctx;
    *out = 0;
    if (modulator_ref == 0) return CN_OK;
    struct lang_ast mod;
    CN_TRY(gremlin_ast_get(ctx->arena, modulator_ref, &mod));
    uint64_t args = 0;
    CN_TRY(gr_args(ctx->arena, &mod, &args));
    if (args == 0) return gr_bool(ctx, true, out);
    plan_ref arg = 0;
    CN_TRY(gr_arg(ctx->arena, &mod, 0, &arg));
    if (mod.op == GREMLIN_KW_TIMES) return gr_value(step, arg, role, nullptr, out);
    if (!gr_is_traversal(ctx->arena, arg)) return gr_unsupported(ctx, &mod);
    for (uint32_t place = 0; place < 2; place++) {
        struct lower_request request = gr_request_of(arg, role + place * 10, HAND_SUB);
        request.in_body = 1;
        request.bulk = bulk;
        request.loop_name = loop_name;
        request.body_names = body_names;
        plan_ref plan = 0, test = 0;
        CN_TRY(gr_child(step, &request, &plan));
        if (!step->planning)
            CN_TRY(gr_sub(ctx->arena, place == 0 ? input_subs : body_subs, plan, PLAN_SUBQUERY_EXISTS, &test));
    }
    return gr_column(ctx->arena, col, out);
}

/* Bulk: a repeat() merges the equal traversers of each round into one row with a count, when every step from it to the
 * step that reads the counts gives the same result as one row per traverser would. TinkerPop does this with
 * LazyBarrierStrategy; here it is decided per repeat(), since merged rows come out in key order and only the steps
 * below take any order. */
enum : uint8_t { BULK_STOP, BULK_CARRY, BULK_END };

static cn_status bulk_body(struct lower_ctx *ctx, plan_ref traversal, bool *carries);

/* by(__.count()) */
static cn_status by_counts(struct lower_ctx *ctx, const struct lang_ast *by_mod, bool *counts)
{
    struct plan_arena *arena = ctx->arena;
    plan_ref arg = 0, list = 0, ref = 0;
    uint64_t args = 0, from = 0, end = 0;
    struct lang_ast call;
    *counts = false;
    CN_TRY(gr_args(arena, by_mod, &args));
    if (args != 1) return CN_OK;
    CN_TRY(gr_arg(arena, by_mod, 0, &arg));
    if (!gr_is_traversal(arena, arg)) return CN_OK;
    CN_TRY(gr_chain(arena, arg, &list, &from, &end));
    if (end != from + 1) return CN_OK;
    CN_TRY(plan_list_get(arena, list, from, &ref));
    CN_TRY(gremlin_ast_get(arena, ref, &call));
    CN_TRY(gr_args(arena, &call, &args));
    *counts = call.op == GREMLIN_KW_COUNT && args == 0;
    return CN_OK;
}

/* What the step at list[index], with its modulators up to step_end, is to bulked rows. *element: the current value is a
 * node or a relationship, which is all that a merge compares; in a body, only steps that keep it so carry bulk. */
static cn_status bulk_role(struct lower_ctx *ctx, plan_ref list, uint64_t index, uint64_t step_end, bool body,
                           bool *element, uint8_t *role)
{
    struct plan_arena *arena = ctx->arena;
    plan_ref ref = 0;
    struct lang_ast call;
    uint64_t args = 0;
    CN_TRY(plan_list_get(arena, list, index, &ref));
    CN_TRY(gremlin_ast_get(arena, ref, &call));
    CN_TRY(gr_args(arena, &call, &args));
    bool plain = true; // no nested traversal among the arguments
    for (uint64_t i = 0; i < args; i++) {
        plan_ref arg = 0;
        CN_TRY(gr_arg(arena, &call, i, &arg));
        plain = plain && !gr_is_traversal(arena, arg);
    }
    uint64_t mods = step_end - index - 1;
    *role = BULK_STOP;
    switch (call.op) {
    case GREMLIN_KW_OUT:
    case GREMLIN_KW_IN:
    case GREMLIN_KW_BOTH:
    case GREMLIN_KW_OUTE:
    case GREMLIN_KW_INE:
    case GREMLIN_KW_BOTHE:
    case GREMLIN_KW_OUTV:
    case GREMLIN_KW_INV:
    case GREMLIN_KW_BOTHV:
    case GREMLIN_KW_HAS:
    case GREMLIN_KW_HASNOT:
    case GREMLIN_KW_HASLABEL:
    case GREMLIN_KW_HASID:
        if (*element && plain && mods == 0) *role = BULK_CARRY;
        return CN_OK;
    case GREMLIN_KW_IDENTITY:
        if (args == 0) *role = BULK_CARRY;
        return CN_OK;
    default: break;
    }
    if (body) return CN_OK;
    switch (call.op) {
    case GREMLIN_KW_AS:
        if (*element) *role = BULK_CARRY;
        return CN_OK;
    case GREMLIN_KW_SELECT:
    case GREMLIN_KW_VALUES: {
        // Labels and keys given as strings; no later merge compares the values that they give.
        bool strings = args > 0 && mods == 0;
        for (uint64_t i = 0; i < args && strings; i++) {
            plan_ref arg = 0;
            struct lang_ast ast;
            bool is_integer = false;
            int64_t number = 0;
            CN_TRY(gr_arg(arena, &call, i, &arg));
            CN_TRY(gremlin_ast_get(arena, arg, &ast));
            CN_TRY(gr_integer(ctx, arg, &number, &is_integer));
            strings = ast.kind == LANG_AST_LITERAL && !is_integer;
        }
        if (strings && (call.op == GREMLIN_KW_SELECT || (args == 1 && *element))) {
            *role = BULK_CARRY;
            *element = false;
        }
        return CN_OK;
    }
    case GREMLIN_KW_REPEAT: {
        // Its times(), until() and emit() test single rows.
        plan_ref inner = 0;
        bool carries = false;
        if (!*element || args != 1) return CN_OK;
        CN_TRY(gr_arg(arena, &call, 0, &inner));
        CN_TRY(bulk_body(ctx, inner, &carries));
        if (carries) *role = BULK_CARRY;
        return CN_OK;
    }
    case GREMLIN_KW_COUNT:
    case GREMLIN_KW_SUM:
    case GREMLIN_KW_MIN:
    case GREMLIN_KW_MAX:
    case GREMLIN_KW_DEDUP:
        if (args == 0) *role = BULK_END;
        return CN_OK;
    case GREMLIN_KW_CAP:
    case GREMLIN_KW_TOLIST:
    case GREMLIN_KW_TOBULKSET:
    case GREMLIN_KW_ITERATE: *role = BULK_END; return CN_OK;
    case GREMLIN_KW_GROUP:
    case GREMLIN_KW_GROUPCOUNT: {
        // Counted per key: groupCount(), or group() whose second by() is count(). With a name, the traversers go on.
        bool counts = call.op == GREMLIN_KW_GROUPCOUNT && mods <= 1;
        if (call.op == GREMLIN_KW_GROUP && mods == 2) {
            plan_ref by_ref = 0;
            struct lang_ast by_mod;
            CN_TRY(plan_list_get(arena, list, index + 2, &by_ref));
            CN_TRY(gremlin_ast_get(arena, by_ref, &by_mod));
            if (by_mod.op == GREMLIN_KW_BY) CN_TRY(by_counts(ctx, &by_mod, &counts));
        }
        if (counts && plain && args <= 1) *role = args == 0 ? BULK_END : BULK_CARRY;
        return CN_OK;
    }
    default: return CN_OK;
    }
}

/* Whether every step of a repeat() body carries bulked rows from element to element. */
static cn_status bulk_body(struct lower_ctx *ctx, plan_ref traversal, bool *carries)
{
    struct plan_arena *arena = ctx->arena;
    plan_ref list = 0;
    uint64_t from = 0, end = 0;
    bool element = true;
    CN_TRY(gr_chain(arena, traversal, &list, &from, &end));
    *carries = end > from;
    for (uint64_t i = from; i < end && *carries; i++) {
        uint8_t role = BULK_STOP;
        CN_TRY(bulk_role(ctx, list, i, i + 1, true, &element, &role));
        *carries = role == BULK_CARRY;
    }
    return CN_OK;
}

/* Whether the repeat() being lowered merges its traversers: its row holds only nodes and relationships, its body
 * carries bulk, and the steps after it carry bulk up to one that reads it or to the end of the statement. */
static cn_status repeat_bulks(struct step_ctx *step, plan_ref body, bool *bulks)
{
    struct lower_ctx *ctx = step->ctx;
    struct plan_arena *arena = ctx->arena;
    const struct lower_frame *frame = step->frame;
    const struct lower_row *row = &frame->row;
    *bulks = row->bulk != 0; // a repeat() after one that merges: the look-ahead of the first covered this one
    if (*bulks) return CN_OK;
    bool element = row->cur_kind == CUR_NODE || row->cur_kind == CUR_RELATIONSHIP;
    if (!element || row->track_path || row->sack_col != PLAN_COL_NONE || frame->sack_init != 0 || frame->no_bulk ||
        frame->subgraph != 0 || frame->partition != 0 || ctx->binder == nullptr || arg_count(step) != 1)
        return CN_OK;
    for (plan_ref ref = row->tags; ref != 0;) {
        struct lower_tag tag;
        CN_TRY(plan_arena_read(arena, ref, &tag, sizeof tag));
        if (tag.kind != CUR_NODE && tag.kind != CUR_RELATIONSHIP) return CN_OK;
        ref = tag.below;
    }
    bool carries = false;
    CN_TRY(bulk_body(ctx, body, &carries));
    for (uint64_t i = frame->step_end; i < frame->end && carries; i++) {
        plan_ref ref = 0;
        struct lang_ast call;
        uint8_t role = BULK_STOP;
        CN_TRY(plan_list_get(arena, frame->list, i, &ref));
        CN_TRY(gremlin_ast_get(arena, ref, &call));
        uint64_t end = gr_step_end(arena, frame->list, i, frame->end, call.op);
        CN_TRY(bulk_role(ctx, frame->list, i, end, false, &element, &role));
        if (role == BULK_END) {
            *bulks = true;
            return CN_OK;
        }
        carries = role == BULK_CARRY;
        i = end - 1;
    }
    *bulks = carries && frame->attach == 0; // the statement's rows: Result gives each one bulk times
    return CN_OK;
}

static cn_status lower_repeat(struct step_ctx *step)
{
    struct lower_ctx *ctx = step->ctx;
    struct plan_arena *arena = ctx->arena;
    struct lower_frame *frame = step->frame;
    plan_ref until = frame->pre_until, emit = frame->pre_emit, times = frame->pre_times;
    uint8_t flags = (until != 0 ? PLAN_REPEAT_UNTIL_FIRST : 0) | (emit != 0 ? PLAN_REPEAT_EMIT_FIRST : 0);
    for (uint64_t i = step->index + 1; i < frame->step_end; i++) {
        plan_ref ref = 0;
        struct lang_ast mod;
        CN_TRY(plan_list_get(arena, frame->list, i, &ref));
        CN_TRY(gremlin_ast_get(arena, ref, &mod));
        if (mod.op == GREMLIN_KW_UNTIL) until = ref;
        if (mod.op == GREMLIN_KW_EMIT) emit = ref;
        if (mod.op == GREMLIN_KW_TIMES) times = ref;
    }
    if (times != 0 && times == frame->pre_times) flags |= PLAN_REPEAT_TIMES_FIRST;
    plan_ref body = 0, body_plan = 0, loop_name = 0;
    CN_TRY(arg_of(step, arg_count(step) - 1, &body));
    if (arg_count(step) == 2) CN_TRY(loop_tag_name(step, 0, &loop_name));
    struct lower_request request = gr_request_of(body, 0, HAND_BODY);
    request.loop_name = loop_name;
    CN_TRY(body_labels(step, body, &request.body_names));
    bool bulks = false;
    CN_TRY(repeat_bulks(step, body, &bulks));
    request.bulk = bulks;
    for (uint32_t i = 0; i < 2; i++) {
        plan_ref ref = i == 0 ? until : emit, arg = 0;
        struct lang_ast mod;
        if (ref == 0) continue;
        CN_TRY(gremlin_ast_get(arena, ref, &mod));
        uint64_t args = 0;
        CN_TRY(gr_args(arena, &mod, &args));
        if (args == 1) CN_TRY(gr_arg(arena, &mod, 0, &arg));
        if (arg != 0 && gr_is_traversal(arena, arg)) request.extra_cols++;
    }
    CN_TRY(gr_child(step, &request, &body_plan));
    struct lower_row row;
    plan_ref items = 0;
    CN_TRY(gr_repeat_row(ctx, &frame->row, bulks, request.body_names, &row, &items));
    uint32_t width = row.n_cols;
    struct lower_subs input_subs = {0}, body_subs = {0};
    struct plan_repeat record = {.flags = flags};
    struct lang_ast next;
    CN_TRY(next_step(step, &next));
    if (next.op == GREMLIN_KW_LIMIT && !flags && !(ctx->state->query_flags & GREMLIN_QUERY_MUTATES)) {
        plan_ref bound = 0;
        int64_t value = 0;
        bool literal = false;
        CN_TRY(gr_arg(arena, &next, 0, &bound));
        CN_TRY(gr_integer(ctx, bound, &value, &literal));
        if (literal && value == 1) record.flags |= PLAN_REPEAT_FIRST_RESULT;
    }
    CN_TRY(repeat_test(step, until, 1, width, loop_name, request.body_names, bulks, &input_subs, &body_subs,
                       &record.until));
    CN_TRY(repeat_test(step, emit, 2, width + input_subs.count, loop_name, request.body_names, bulks, &input_subs,
                       &body_subs, &record.emit));
    CN_TRY(repeat_test(step, times, 3, 0, 0, 0, false, nullptr, nullptr, &record.times));
    BUILDING(step);
    if (frame->body_kind != row.cur_kind && row.cur_kind != CUR_VALUE) {
        // The body hands back another kind than the one from which it starts, so the loop's current column holds any
        // value.
        plan_ref wide = 0, expr = 0, any = 0;
        uint64_t n = 0;
        CN_TRY(plan_list_count(arena, items, &n));
        for (uint64_t i = 0; i < n; i++) {
            CN_TRY(plan_list_get(arena, items, i, &expr));
            if (i == 0) CN_TRY(gr_call_expr(ctx, &step->call, "coalesce", &expr, 1, &any));
            CN_TRY(plan_list_append(arena, &wide, i == 0 ? any : expr));
        }
        items = wide;
        row.cur_kind = CUR_VALUE;
    }
    struct plan_project narrow = {.items = items};
    CN_TRY(gr_node(arena, PLAN_OP_PROJECT, frame->current, sizeof narrow, &narrow, &frame->current));
    uint32_t input_cols = width, body_cols = width;
    CN_TRY(gr_place(ctx, &frame->current, &input_cols, &input_subs));
    CN_TRY(gr_place(ctx, &body_plan, &body_cols, &body_subs));
    plan_ref repeat = 0;
    CN_TRY(gr_node(arena, PLAN_OP_REPEAT, frame->current, sizeof record, &record, &repeat));
    CN_TRY(plan_node_child_add(arena, repeat, body_plan));
    frame->current = repeat;
    frame->row = row;
    frame->row.n_cols = input_cols;
    frame->keep_lost = 1;
    frame->pre_until = frame->pre_emit = frame->pre_times = 0;
    return CN_OK;
}

/* match(patterns...): and() is opened into its patterns. A pattern that starts at as() binds: one per round, each from
 * a label bound before it, and the first from the incoming traverser. The others (where(), not(), or()) test the row
 * once every label is bound, each as a where() traversal. */
static cn_status pattern_labels(struct step_ctx *step, plan_ref pattern, plan_ref *start, plan_ref *end_label)
{
    struct plan_arena *arena = step->ctx->arena;
    plan_ref list = 0, ref = 0;
    uint64_t from = 0, end = 0;
    struct lang_ast ast;
    *start = 0;
    *end_label = 0;
    CN_TRY(gr_chain(arena, pattern, &list, &from, &end));
    CN_TRY(plan_list_get(arena, list, from, &ref));
    CN_TRY(gremlin_ast_get(arena, ref, &ast));
    if (ast.op == GREMLIN_KW_AS) CN_TRY(gr_arg(arena, &ast, 0, start));
    if (end - from < 2) return CN_OK;
    CN_TRY(plan_list_get(arena, list, end - 1, &ref));
    CN_TRY(gremlin_ast_get(arena, ref, &ast));
    if (ast.op == GREMLIN_KW_AS) CN_TRY(gr_arg(arena, &ast, 0, end_label));
    return CN_OK;
}

/* The patterns of match(), with and() opened: the binding ones first, then the tests. */
static cn_status match_patterns(struct step_ctx *step, plan_ref *binding, plan_ref *tests)
{
    struct plan_arena *arena = step->ctx->arena;
    plan_ref queue = 0;
    for (uint64_t i = arg_count(step); i-- > 0;) {
        struct where_work work = {.below = queue};
        CN_TRY(arg_of(step, i, &work.node));
        CN_TRY(plan_arena_new(arena, &work, sizeof work, &queue));
    }
    while (queue != 0) {
        struct where_work work;
        struct lang_ast call;
        plan_ref start = 0, end_label = 0;
        uint64_t args = 0;
        CN_TRY(plan_arena_read(arena, queue, &work, sizeof work));
        queue = work.below;
        CN_TRY(where_connective(step->ctx, work.node, &call));
        if (call.op == GREMLIN_KW_AND) {
            CN_TRY(gr_args(arena, &call, &args));
            for (uint64_t i = args; i-- > 0;) {
                struct where_work child = {.below = queue};
                CN_TRY(gr_arg(arena, &call, i, &child.node));
                CN_TRY(plan_arena_new(arena, &child, sizeof child, &queue));
            }
            continue;
        }
        CN_TRY(pattern_labels(step, work.node, &start, &end_label));
        CN_TRY(plan_list_append(arena, start != 0 ? binding : tests, work.node));
    }
    return CN_OK;
}

/* Whether a label is bound before match() (tags) or by the patterns listed in done. */
static cn_status match_bound(struct step_ctx *step, plan_ref tags, plan_ref done, plan_ref label, bool *bound)
{
    struct lower_ctx *ctx = step->ctx;
    plan_ref name = 0;
    uint64_t n = 0;
    uint32_t col = PLAN_COL_NONE;
    struct lower_row row = {.tags = tags};
    *bound = false;
    if (label == 0) return CN_OK;
    CN_TRY(gr_name_of(ctx, label, 0, &name));
    CN_TRY(gr_tag_find(ctx, &row, name, &col));
    *bound = col != PLAN_COL_NONE;
    CN_TRY(plan_list_count(ctx->arena, done, &n));
    for (uint64_t i = 0; i < n && !*bound; i++) {
        plan_ref pattern = 0, start = 0, end_label = 0;
        CN_TRY(plan_list_get(ctx->arena, done, i, &pattern));
        CN_TRY(pattern_labels(step, pattern, &start, &end_label));
        for (uint32_t k = 0; k < 2 && !*bound; k++) {
            plan_ref other = k == 0 ? start : end_label, other_name = 0;
            if (other == 0) continue;
            CN_TRY(gr_name_of(ctx, other, 0, &other_name));
            *bound = gr_name_equal(ctx, name, other_name);
        }
    }
    return CN_OK;
}

/* The binding patterns in the order in which they run: next is the first whose start is bound, or else the first whose
 * start is not the end of any other pattern. The incoming traverser binds that one, as TinkerPop picks the start label
 * of match(). */
static cn_status match_order(struct step_ctx *step, plan_ref tags, plan_ref binding, plan_ref *ordered)
{
    struct plan_arena *arena = step->ctx->arena;
    uint64_t n = 0;
    CN_TRY(plan_list_count(arena, binding, &n));
    for (uint64_t placed = 0; placed < n; placed++) {
        plan_ref pick = 0, fallback = 0, free_start = 0;
        for (uint64_t i = 0; i < n && pick == 0; i++) {
            plan_ref pattern = 0, start = 0, end_label = 0;
            bool done = false, bound = false, ended = false;
            CN_TRY(plan_list_get(arena, binding, i, &pattern));
            for (uint64_t k = 0; k < placed && !done; k++) {
                plan_ref other = 0;
                CN_TRY(plan_list_get(arena, *ordered, k, &other));
                done = other == pattern;
            }
            if (done) continue;
            if (fallback == 0) fallback = pattern;
            CN_TRY(pattern_labels(step, pattern, &start, &end_label));
            CN_TRY(match_bound(step, tags, *ordered, start, &bound));
            if (bound) pick = pattern;
            for (uint64_t k = 0; k < n && !ended && free_start == 0 && !bound; k++) {
                plan_ref other = 0, other_start = 0, other_end = 0, name = 0, end_name = 0;
                CN_TRY(plan_list_get(arena, binding, k, &other));
                CN_TRY(pattern_labels(step, other, &other_start, &other_end));
                if (other_end == 0) continue;
                CN_TRY(gr_name_of(step->ctx, start, 0, &name));
                CN_TRY(gr_name_of(step->ctx, other_end, 0, &end_name));
                ended = gr_name_equal(step->ctx, name, end_name);
            }
            if (!bound && !ended && free_start == 0) free_start = pattern;
        }
        if (pick == 0) pick = free_start != 0 ? free_start : fallback;
        CN_TRY(plan_list_append(arena, ordered, pick));
    }
    return CN_OK;
}

static cn_status lower_match(struct step_ctx *step)
{
    struct lower_ctx *ctx = step->ctx;
    struct plan_arena *arena = ctx->arena;
    struct lower_frame *frame = step->frame;
    if (frame->stage == 0 && !step->planning) frame->stage_tags = frame->row.tags;
    uint32_t stage = frame->stage;
    plan_ref binding = 0, tests = 0, ordered = 0;
    uint64_t n_binding = 0, n_tests = 0;
    CN_TRY(match_patterns(step, &binding, &tests));
    CN_TRY(match_order(step, stage == 0 ? frame->row.tags : frame->stage_tags, binding, &ordered));
    CN_TRY(plan_list_count(arena, ordered, &n_binding));
    CN_TRY(plan_list_count(arena, tests, &n_tests));
    if (stage < n_binding) {
        plan_ref pattern = 0, start = 0, end_label = 0;
        CN_TRY(plan_list_get(arena, ordered, stage, &pattern));
        CN_TRY(pattern_labels(step, pattern, &start, &end_label));
        struct lower_request request = gr_request_of(pattern, stage, HAND_BRANCH);
        CN_TRY(label_col(step, start, &request.start_col));
        // An unbound start label is the incoming traverser.
        if (request.start_col == PLAN_COL_NONE && !step->planning) {
            plan_ref name = 0;
            CN_TRY(gr_name_of(ctx, start, 0, &name));
            CN_TRY(gr_tag_add(ctx, &frame->row, name, frame->row.cur_col, frame->row.cur_kind));
        }
        uint32_t end_col = PLAN_COL_NONE;
        if (end_label != 0) {
            CN_TRY(label_col(step, end_label, &end_col));
            request.trim = 1;
        }
        plan_ref plan = 0;
        CN_TRY(gr_child(step, &request, &plan));
        BUILDING(step);
        uint32_t keep_cur = frame->row.cur_col;
        uint8_t keep_kind = frame->row.cur_kind;
        CN_TRY(gr_apply(ctx, frame, plan, PLAN_JOIN_INNER));
        plan_ref name = 0, reached = 0, label_value = 0, test = 0;
        if (end_label != 0 && end_col == PLAN_COL_NONE) {
            CN_TRY(gr_name_of(ctx, end_label, 0, &name));
            CN_TRY(gr_tag_add(ctx, &frame->row, name, frame->row.cur_col, CUR_VALUE));
        } else if (end_label != 0) {
            // A bound end label keeps the rows that reach it; a count() in the pattern restarts the pattern's row
            // without the label, so the test is out here.
            CN_TRY(gr_cur(ctx, frame, &reached));
            CN_TRY(gr_column(arena, end_col, &label_value));
            CN_TRY(gr_expr2(arena, PLAN_EXPR_COMPARE, PLAN_CMP_EQ, reached, label_value, &test));
            CN_TRY(gr_filter(ctx, frame, test, nullptr));
        }
        frame->row.cur_col = keep_cur;
        frame->row.cur_kind = keep_kind;
        step->again = true;
        return CN_OK;
    }
    if (stage < n_binding + n_tests) {
        plan_ref pattern = 0, test = 0;
        struct lower_subs subs = {0};
        CN_TRY(plan_list_get(arena, tests, stage - n_binding, &pattern));
        CN_TRY(where_tree(step, pattern, &subs, &test));
        BUILDING(step);
        CN_TRY(gr_filter(ctx, frame, test, &subs));
        step->again = true;
        return CN_OK;
    }
    BUILDING(step);
    // The result: a map of the labels at which the patterns start or end, bound before match() or by it.
    plan_ref map = 0, added = 0, queue = 0;
    for (uint64_t i = 0; i < n_tests; i++) {
        struct where_work work = {.below = queue};
        CN_TRY(plan_list_get(arena, tests, i, &work.node));
        CN_TRY(plan_arena_new(arena, &work, sizeof work, &queue));
    }
    while (queue != 0) {
        struct where_work work;
        struct lang_ast call;
        uint64_t args = 0;
        CN_TRY(plan_arena_read(arena, queue, &work, sizeof work));
        queue = work.below;
        CN_TRY(where_connective(step->ctx, work.node, &call));
        if (call.op != 0) CN_TRY(gr_args(arena, &call, &args));
        if (call.op == 0) CN_TRY(plan_list_append(arena, &ordered, work.node));
        for (uint64_t i = 0; i < args; i++) {
            struct where_work child = {.below = queue};
            CN_TRY(gr_arg(arena, &call, i, &child.node));
            CN_TRY(plan_arena_new(arena, &child, sizeof child, &queue));
        }
    }
    uint64_t n_sources = 0;
    CN_TRY(plan_list_count(arena, ordered, &n_sources));
    CN_TRY(gr_expr(arena, PLAN_EXPR_MAP, 0, 0, 0, &map));
    for (uint64_t i = 0; i < n_sources * 2; i++) {
        plan_ref pattern = 0, labels[2] = {0, 0}, value = 0, entry = 0, name = 0;
        uint64_t n_added = 0;
        bool seen = false;
        CN_TRY(plan_list_get(arena, ordered, i / 2, &pattern));
        CN_TRY(pattern_labels(step, pattern, &labels[0], &labels[1]));
        if (labels[i % 2] == 0) continue;
        CN_TRY(gr_name_of(ctx, labels[i % 2], 0, &name));
        CN_TRY(plan_list_count(arena, added, &n_added));
        for (uint64_t k = 0; k < n_added && !seen; k++) {
            plan_ref other = 0;
            CN_TRY(plan_list_get(arena, added, k, &other));
            seen = gr_name_equal(ctx, name, other);
        }
        if (seen) continue;
        CN_TRY(plan_list_append(arena, &added, name));
        uint32_t col = PLAN_COL_NONE;
        CN_TRY(gr_tag_find(ctx, &frame->row, name, &col));
        if (col == PLAN_COL_NONE) continue;
        CN_TRY(gr_column(arena, col, &value));
        CN_TRY(gr_expr(arena, PLAN_EXPR_PROP, 0, PLAN_ID_ANY, name, &entry));
        CN_TRY(gr_expr_child(arena, entry, value));
        CN_TRY(gr_expr_child(arena, map, entry));
    }
    return gr_project(ctx, frame, map, nullptr, CUR_VALUE);
}

/* Side effects */

static cn_status add_effect(struct step_ctx *step, plan_ref name, const char *kind)
{
    struct lower_effect effect = {.below = step->frame->effects, .name = name};
    (void)snprintf(effect.kind, sizeof effect.kind, "%s", kind);
    return plan_arena_new(step->ctx->arena, &effect, sizeof effect, &step->frame->effects);
}

/* aggregate('x'), aggregate(local, 'x'), subgraph('x'), tree('x'): a SideEffect; a global aggregate is a barrier. */
static cn_status lower_side_effect_step(struct step_ctx *step)
{
    struct lower_ctx *ctx = step->ctx;
    struct lower_frame *frame = step->frame;
    bool local = has_scope_local(step);
    plan_ref arg = 0, name = 0, value = 0;
    CN_TRY(arg_of(step, local ? 1 : 0, &arg));
    struct lower_subs subs = {0};
    struct lang_ast by_ast;
    const struct lang_ast *by_mod = nullptr;
    bool descending = false;
    const char *kind = "list";
    if (step->call.op == GREMLIN_KW_TREE) {
        kind = "tree";
        uint32_t bys = 0;
        CN_TRY(count_modulators(step, GREMLIN_KW_BY, &bys));
        CN_TRY(path_by(step, bys, &subs, &value));
    } else {
        CN_TRY(by_at(step, 0, &by_ast, &by_mod));
        CN_TRY(by_value(step, by_mod, ROLE_BY, frame->row.cur_col, &subs, &value, &descending, nullptr));
        value = step->by_given;
    }
    BUILDING(step);
    CN_TRY(gr_name_of(ctx, arg, 0, &name));
    if (step->call.op == GREMLIN_KW_SUBGRAPH) kind = "subgraph";
    CN_TRY(gr_place(ctx, &frame->current, &frame->row.n_cols, &subs));
    struct plan_side_effect record = {.name = name, .expr = value};
    CN_TRY(gr_node(ctx->arena, PLAN_OP_SIDE_EFFECT, frame->current, sizeof record, &record, &frame->current));
    CN_TRY(add_effect(step, name, kind));
    if (step->call.op != GREMLIN_KW_AGGREGATE) return CN_OK;
    // At the top of the query, the barrier adds every traverser at once; inside local(), it adds one at a time.
    struct lower_effect *added = nullptr;
    CN_TRY(plan_arena_pin(ctx->arena, frame->effects, (void **)&added));
    added->whole = !local && frame->attach == 0;
    added->bulk_set = 1;
    plan_arena_unpin(ctx->arena, frame->effects);
    if (local) return CN_OK;
    return gr_node(ctx->arena, PLAN_OP_BARRIER, frame->current, 0, nullptr, &frame->current);
}

/* cap(names...): once every traverser has passed, the value of the collection, or a map of the values when there are
 * several. */
static cn_status lower_cap(struct step_ctx *step)
{
    struct lower_ctx *ctx = step->ctx;
    struct plan_arena *arena = ctx->arena;
    struct lower_frame *frame = step->frame;
    uint64_t args = arg_count(step);
    BUILDING(step);
    CN_TRY(gr_aggregate(ctx, frame, 0, 0, nullptr));
    frame->row.n_cols = 0;
    plan_ref map = 0, value = 0;
    uint8_t declared = 0;
    if (args > 1) CN_TRY(gr_expr(arena, PLAN_EXPR_MAP, 0, 0, 0, &map));
    for (uint64_t i = 0; i < args; i++) {
        plan_ref arg = 0, name = 0, call_args[2] = {0, 0};
        CN_TRY(arg_of(step, i, &arg));
        CN_TRY(gr_name_of(ctx, arg, 0, &name));
        char kind[sizeof((struct lower_effect *)nullptr)->kind] = "list";
        bool found = false, bulk_set = false;
        for (plan_ref ref = frame->effects; ref != 0;) {
            struct lower_effect effect;
            CN_TRY(plan_arena_read(arena, ref, &effect, sizeof effect));
            if (gr_name_equal(ctx, effect.name, name)) {
                if (!found) memcpy(kind, effect.kind, sizeof kind);
                found = true;
                bulk_set = effect.bulk_set != 0; // the oldest record made the collection
            }
            ref = effect.below;
        }
        CN_TRY(gr_value(step, arg, 0, nullptr, &call_args[0]));
        CN_TRY(gr_cstring(ctx, kind, &call_args[1]));
        declared = strcmp(kind, "subgraph") == 0 ? DECLARED_GRAPH : bulk_set ? DECLARED_SET : 0;
        if (strcmp(kind, "tree") == 0) declared = DECLARED_TREE;
        CN_TRY(gr_call_expr(ctx, &step->call, "cap", call_args, 2, &value));
        CN_TRY(cap_reduce(step, name, &value));
        if (map == 0) break;
        plan_ref entry = 0, key = 0;
        CN_TRY(gr_name_of(ctx, arg, FMT_NAME_PROPERTY, &key));
        CN_TRY(gr_expr(arena, PLAN_EXPR_PROP, 0, PLAN_ID_ANY, key, &entry));
        CN_TRY(gr_expr_child(arena, entry, value));
        CN_TRY(gr_expr_child(arena, map, entry));
    }
    struct plan_project record = {0};
    CN_TRY(plan_list_append(arena, &record.items, map != 0 ? map : value));
    CN_TRY(gr_node(arena, PLAN_OP_PROJECT, frame->current, sizeof record, &record, &frame->current));
    frame->row.n_cols = 1;
    frame->row.gtype = map == 0 ? declared : 0;
    frame->row.gtype_col = 0;
    return gr_set_current(ctx, frame, 0, CUR_VALUE);
}

/* sideEffect(t): t runs for each traverser, which passes unchanged. */
static cn_status lower_side_effect_traversal(struct step_ctx *step)
{
    struct lower_ctx *ctx = step->ctx;
    plan_ref arg = 0, plan = 0, count = 0;
    CN_TRY(arg_of(step, 0, &arg));
    struct lower_request request = gr_request_of(arg, 0, HAND_SUB);
    CN_TRY(gr_child(step, &request, &plan));
    BUILDING(step);
    struct lower_subs subs = {0};
    CN_TRY(gr_sub(ctx->arena, &subs, plan, PLAN_SUBQUERY_COUNT, &count));
    // The count column keeps the side effect's rows from being pruned; the traverser stays current.
    return gr_place(ctx, &step->frame->current, &step->frame->row.n_cols, &subs);
}

/* sack() reads the sack; sack(operator).by(value) folds the value into it. */
/* A Project to the row's own columns, read from the list in column list_col, with the sack column set to sack. */
static cn_status sack_row(struct step_ctx *step, uint32_t list_col, plan_ref sack)
{
    struct lower_ctx *ctx = step->ctx;
    struct lower_frame *frame = step->frame;
    plan_ref items = 0, row = 0;
    CN_TRY(gr_column(ctx->arena, list_col, &row));
    for (uint32_t col = 0; col < frame->row.n_cols; col++) {
        plan_ref at = 0, item = sack;
        if (col != frame->row.sack_col) {
            CN_TRY(gr_int(ctx, col, &at));
            CN_TRY(gr_expr2(ctx->arena, PLAN_EXPR_INDEX, 0, row, at, &item));
        }
        CN_TRY(plan_list_append(ctx->arena, &items, item));
    }
    struct plan_project record = {.items = items};
    return gr_node(ctx->arena, PLAN_OP_PROJECT, frame->current, sizeof record, &record, &frame->current);
}

/* Whether a column tells traversers apart at a barrier: the current value, the path, the loop count and the labels do,
 * and the working columns of the steps do not. */
static cn_status merge_key(struct lower_ctx *ctx, const struct lower_frame *frame, uint32_t col, bool *key)
{
    const struct lower_row *row = &frame->row;
    *key = col == row->cur_col || col == row->path_col || col == row->loops_col || col < frame->keep_cols;
    for (plan_ref ref = row->tags; ref != 0 && !*key;) {
        struct lower_tag tag;
        CN_TRY(plan_arena_read(ctx->arena, ref, &tag, sizeof tag));
        *key = tag.col == col;
        ref = tag.below;
    }
    for (plan_ref ref = row->path_cols; ref != 0 && !*key;) {
        struct lower_step_col step;
        CN_TRY(plan_arena_read(ctx->arena, ref, &step, sizeof step));
        *key = step.col == col;
        ref = step.below;
    }
    return CN_OK;
}

/* barrier(): with the merge operator of withSack(), equal traversers merge and their sacks are merged by it; they go on
 * once per traverser merged, or once under withBulk(false). barrier(normSack): each sack becomes its share of the
 * traversers, a BigDecimal when the sack is one, otherwise a double. */
static cn_status lower_barrier(struct step_ctx *step)
{
    struct lower_ctx *ctx = step->ctx;
    struct plan_arena *arena = ctx->arena;
    struct lower_frame *frame = step->frame;
    BUILDING(step);
    uint16_t member = 0;
    if (arg_count(step) == 1) {
        plan_ref arg = 0;
        CN_TRY(arg_of(step, 0, &arg));
        CN_TRY(gr_enum(arena, arg, GREMLIN_ENUM_BARRIER, &member));
        if (member == 0) {
            int64_t size = 0;
            bool literal = false;
            CN_TRY(gr_integer(ctx, arg, &size, &literal));
            if (literal && size <= 0)
                return gremlin_error(ctx->parser, CN_ERR_ARGUMENT, GREMLIN_DETAIL_RANGE, CN_DIAG_ARGUMENTS,
                                     step->call.offset, "barrier size must be positive");
        }
    }
    bool norm = member == GREMLIN_KW_NORMSACK;
    if (frame->row.sack_col == PLAN_COL_NONE || (!norm && frame->sack_merge == 0))
        return gr_node(arena, PLAN_OP_BARRIER, frame->current, 0, nullptr, &frame->current);
    uint32_t n = frame->row.n_cols;
    plan_ref keys = 0, items = 0, item = 0, row = 0, sack = 0, list = 0;
    CN_TRY(gr_column(arena, frame->row.sack_col, &sack));
    if (norm) {
        // Every row goes into one list, then comes back one by one, so each knows how many there are.
        CN_TRY(gr_expr(arena, PLAN_EXPR_LIST, 0, 0, 0, &row));
        for (uint32_t col = 0; col < n; col++) {
            plan_ref column = 0;
            CN_TRY(gr_column(arena, col, &column));
            CN_TRY(gr_expr_child(arena, row, column));
        }
        CN_TRY(gr_agg_item(ctx, &step->call, "fold", &row, 1, &item));
    } else {
        for (uint32_t col = 0; col < n; col++) {
            plan_ref column = 0;
            bool key = false;
            CN_TRY(merge_key(ctx, frame, col, &key));
            if (!key || col == frame->row.sack_col) continue;
            CN_TRY(gr_column(arena, col, &column));
            CN_TRY(plan_list_append(arena, &keys, column));
        }
        CN_TRY(gr_agg_item(ctx, &step->call, "fold", &sack, 1, &item));
    }
    CN_TRY(plan_list_append(arena, &items, item));
    struct plan_aggregate record = {.keys = keys, .functions = items};
    CN_TRY(gr_node(arena, PLAN_OP_AGGREGATE, frame->current, sizeof record, &record, &frame->current));
    uint64_t n_keys = 0;
    CN_TRY(plan_list_count(arena, keys, &n_keys));
    uint32_t list_col = (uint32_t)n_keys;
    CN_TRY(gr_column(arena, list_col, &list));
    if (norm || !frame->no_bulk) {
        struct plan_unwind unwind = {.list = list, .out_col = list_col + 1};
        CN_TRY(gr_node(arena, PLAN_OP_UNWIND, frame->current, sizeof unwind, &unwind, &frame->current));
    }
    plan_ref merged = 0;
    if (norm) {
        plan_ref total = 0, kind = 0, is_decimal = 0, one = 0, decimal_one = 0, share = 0, decimal_share = 0;
        CN_TRY(gr_call_expr(ctx, &step->call, "count:local", &list, 1, &total));
        CN_TRY(gr_column(arena, list_col + 1, &row));
        plan_ref at = 0, old = 0;
        CN_TRY(gr_int(ctx, frame->row.sack_col, &at));
        CN_TRY(gr_expr2(arena, PLAN_EXPR_INDEX, 0, row, at, &old));
        CN_TRY(gr_cstring(ctx, "BIGDECIMAL", &kind));
        const plan_ref type_args[2] = {old, kind};
        CN_TRY(gr_call_expr(ctx, &step->call, "typeOf", type_args, 2, &is_decimal));
        val_ref unit = {.tag = FMT_TAG_FLOAT, .u.f = 1.0};
        CN_TRY(gr_const(ctx, step->call.offset, &unit, &one));
        CN_TRY(gr_int(ctx, 1, &decimal_one));
        const plan_ref number_args[2] = {decimal_one, kind};
        CN_TRY(gr_call_expr(ctx, &step->call, "asNumber", number_args, 2, &decimal_one));
        plan_ref div = 0;
        CN_TRY(gr_cstring(ctx, "div", &div));
        const plan_ref share_args[3] = {div, one, total}, decimal_args[3] = {div, decimal_one, total};
        CN_TRY(gr_call_expr(ctx, &step->call, "operator", share_args, 3, &share));
        CN_TRY(gr_call_expr(ctx, &step->call, "operator", decimal_args, 3, &decimal_share));
        CN_TRY(gr_expr(arena, PLAN_EXPR_CASE, PLAN_CASE_SEARCHED, 0, 0, &merged));
        CN_TRY(gr_expr_child(arena, merged, is_decimal));
        CN_TRY(gr_expr_child(arena, merged, decimal_share));
        CN_TRY(gr_expr_child(arena, merged, share));
        return sack_row(step, list_col + 1, merged);
    }
    // The first sack, then the merge operator over the others.
    plan_ref first = 0, rest = 0, zero = 0, from = 0, to = 0;
    CN_TRY(gr_int(ctx, 0, &zero));
    CN_TRY(gr_int(ctx, 1, &from));
    CN_TRY(gr_call_expr(ctx, &step->call, "count:local", &list, 1, &to));
    CN_TRY(gr_expr2(arena, PLAN_EXPR_INDEX, 0, list, zero, &first));
    CN_TRY(gr_expr2(arena, PLAN_EXPR_SLICE, 0, list, from, &rest));
    CN_TRY(gr_expr_child(arena, rest, to));
    const plan_ref reduce_args[3] = {frame->sack_merge, first, rest};
    CN_TRY(gr_call_expr(ctx, &step->call, "cap:reduce", reduce_args, 3, &merged));
    // The row comes back in its places: the keys in order, the merged sack, and null for the working columns.
    plan_ref back = 0;
    for (uint32_t col = 0, at = 0; col < n; col++) {
        plan_ref column = merged;
        bool key = false;
        val_ref null_value = {.tag = FMT_TAG_NULL};
        CN_TRY(merge_key(ctx, frame, col, &key));
        if (col != frame->row.sack_col && key) CN_TRY(gr_column(arena, at++, &column));
        if (col != frame->row.sack_col && !key) CN_TRY(gr_const(ctx, step->call.offset, &null_value, &column));
        CN_TRY(plan_list_append(arena, &back, column));
    }
    struct plan_project project = {.items = back};
    return gr_node(arena, PLAN_OP_PROJECT, frame->current, sizeof project, &project, &frame->current);
}

static cn_status lower_sack(struct step_ctx *step)
{
    struct lower_ctx *ctx = step->ctx;
    struct plan_arena *arena = ctx->arena;
    struct lower_frame *frame = step->frame;
    struct lower_subs subs = {0};
    if (arg_count(step) == 0) {
        BUILDING(step);
        plan_ref value = 0;
        if (frame->row.sack_col == PLAN_COL_NONE) {
            val_ref null_value = {.tag = FMT_TAG_NULL};
            CN_TRY(gr_const(ctx, step->call.offset, &null_value, &value));
        } else {
            CN_TRY(gr_column(arena, frame->row.sack_col, &value));
        }
        return gr_project(ctx, frame, value, nullptr, CUR_VALUE);
    }
    plan_ref arg = 0, value = 0;
    CN_TRY(arg_of(step, 0, &arg));
    struct lang_ast by_ast;
    const struct lang_ast *by_mod = nullptr;
    bool descending = false;
    CN_TRY(by_at(step, 0, &by_ast, &by_mod));
    CN_TRY(by_value(step, by_mod, ROLE_BY, frame->row.cur_col, &subs, &value, &descending, nullptr));
    BUILDING(step);
    if (frame->row.sack_col == PLAN_COL_NONE) {
        // With no withSack(), the sack starts as null, as a spawn without one would give it.
        plan_ref initial = 0;
        val_ref null_value = {.tag = FMT_TAG_NULL};
        CN_TRY(gr_const(ctx, step->call.offset, &null_value, &initial));
        struct plan_project record = {.keep_input = 1};
        CN_TRY(plan_list_append(arena, &record.items, initial));
        CN_TRY(gr_node(arena, PLAN_OP_PROJECT, frame->current, sizeof record, &record, &frame->current));
        frame->row.sack_col = frame->row.n_cols++;
    }
    uint16_t member = 0;
    CN_TRY(gr_enum(arena, arg, GREMLIN_ENUM_OPERATOR, &member));
    plan_ref sack = 0, updated = 0;
    CN_TRY(gr_column(arena, frame->row.sack_col, &sack));
    uint8_t arith = member == GREMLIN_KW_SUM     ? PLAN_ARITH_ADD
                    : member == GREMLIN_KW_MINUS ? PLAN_ARITH_SUB
                    : member == GREMLIN_KW_MULT  ? PLAN_ARITH_MUL
                    : member == GREMLIN_KW_DIV   ? PLAN_ARITH_DIV
                                                 : 0;
    if (arith != 0) {
        CN_TRY(gr_expr2(arena, PLAN_EXPR_ARITH, arith, sack, value, &updated));
    } else if (member == GREMLIN_KW_ASSIGN) {
        updated = value;
    } else {
        plan_ref args[3] = {0, sack, value};
        CN_TRY(gr_value(step, arg, ROLE_OPTION, &subs, &args[0]));
        CN_TRY(gr_call_expr(ctx, &step->call, "operator", args, 3, &updated));
    }
    // A by() that yields nothing for the traverser leaves it out.
    if (step->by_there != 0)
        CN_TRY(gr_filter(ctx, frame, step->by_there, &subs));
    else
        CN_TRY(gr_place(ctx, &frame->current, &frame->row.n_cols, &subs));
    struct plan_project record = {.keep_input = 1};
    CN_TRY(plan_list_append(arena, &record.items, updated));
    CN_TRY(gr_node(arena, PLAN_OP_PROJECT, frame->current, sizeof record, &record, &frame->current));
    frame->row.sack_col = frame->row.n_cols++;
    return CN_OK;
}

/* Writes */

static cn_status write_effect(struct lower_ctx *ctx, plan_ref node, uint8_t kind)
{
    return plan_effect_add(ctx->arena, node, true, kind, PLAN_ID_ANY);
}

/* The value argument of a property(T.label, v) step, when call is one; *found is false for any other property step. */
static cn_status label_property(struct plan_arena *arena, const struct lang_ast *call, bool *found, uint64_t *index)
{
    uint64_t args = 0, first = 0;
    plan_ref key = 0;
    uint16_t member = 0;
    *found = false;
    CN_TRY(gr_args(arena, call, &args));
    if (args > 0 && gr_slot(call, 0) == GREMLIN_SLOT_TRAVERSAL_CARDINALITY) first = 1;
    if (args - first != 2) return CN_OK;
    CN_TRY(gr_arg(arena, call, first, &key));
    CN_TRY(gr_enum(arena, key, GREMLIN_ENUM_T, &member));
    *found = member == GREMLIN_KW_LABEL;
    *index = first + 1;
    return CN_OK;
}

/* The value of the last property(T.label, v) in the run of properties right after addV(): the label of the new
 * vertex. */
static cn_status add_label_arg(struct step_ctx *step, plan_ref *arg, uint64_t *index)
{
    struct plan_arena *arena = step->ctx->arena;
    *arg = 0;
    for (uint64_t i = step->index + 1; i < step->frame->end; i++) {
        plan_ref ref = 0;
        struct lang_ast call;
        bool found = false;
        uint64_t at = 0;
        CN_TRY(plan_list_get(arena, step->frame->list, i, &ref));
        CN_TRY(gremlin_ast_get(arena, ref, &call));
        if (call.op != GREMLIN_KW_PROPERTY) break;
        CN_TRY(label_property(arena, &call, &found, &at));
        if (!found) continue;
        CN_TRY(gr_arg(arena, &call, at, arg));
        *index = at;
    }
    return CN_OK;
}

/* The value of a withSideEffect() named by arg, when the query has one of that name; *found is false otherwise. */
static cn_status effect_value(struct step_ctx *step, plan_ref arg, struct lower_subs *subs, plan_ref *out, bool *found)
{
    plan_ref name = 0;
    *found = false;
    CN_TRY(gr_name_of(step->ctx, arg, 0, &name));
    for (plan_ref ref = step->frame->effects; ref != 0;) {
        struct lower_effect effect;
        CN_TRY(plan_arena_read(step->ctx->arena, ref, &effect, sizeof effect));
        if (gr_name_equal(step->ctx, effect.name, name)) {
            uint32_t col = PLAN_COL_NONE;
            plan_ref unused = 0;
            *found = true;
            return select_key(step, arg, subs, &col, out, &unused);
        }
        ref = effect.below;
    }
    return CN_OK;
}

/* Whether the step is a property(T.label, v) in the run of properties after addV(): only there it names the label. */
static bool after_add(struct step_ctx *step)
{
    struct plan_arena *arena = step->ctx->arena;
    for (uint64_t i = step->index; i > 0; i--) {
        plan_ref ref = 0;
        struct lang_ast call;
        if (plan_list_get(arena, step->frame->list, i - 1, &ref) != CN_OK) return false;
        if (gremlin_ast_get(arena, ref, &call) != CN_OK) return false;
        if (call.op == GREMLIN_KW_ADDV) return true;
        if (call.op != GREMLIN_KW_PROPERTY) return false;
    }
    return false;
}

/* addV(label) and addE(label).from(a).to(b). */
static cn_status lower_add(struct step_ctx *step)
{
    struct lower_ctx *ctx = step->ctx;
    struct plan_arena *arena = ctx->arena;
    struct lower_frame *frame = step->frame;
    bool edge = step->call.op == GREMLIN_KW_ADDE;
    struct lower_subs subs = {0};
    uint64_t args = arg_count(step);
    plan_ref label_arg = 0, label_value = 0;
    if (args == 1) {
        CN_TRY(arg_of(step, 0, &label_arg));
        if (gr_is_traversal(arena, label_arg)) CN_TRY(gr_value(step, label_arg, 0, &subs, &label_value));
    }
    // A vertex label known only per row (a traversal, or property(T.label, v) after addV()) is set after the create.
    plan_ref row_label = 0;
    if (!edge) {
        plan_ref arg = 0;
        uint64_t at = 0;
        CN_TRY(add_label_arg(step, &arg, &at));
        if (arg != 0)
            CN_TRY(gr_value(step, arg, (uint32_t)at, &subs, &row_label));
        else
            row_label = label_value;
    }
    // from() and to(): a label, a nested traversal, or the current element.
    plan_ref ends[2] = {0, 0};
    for (uint32_t side = 0; side < 2 && edge; side++) {
        plan_ref ref = 0, arg = 0;
        struct lang_ast mod;
        bool found = false;
        CN_TRY(modulator(step, side == 0 ? GREMLIN_KW_FROM : GREMLIN_KW_TO, 0, &ref, &mod, &found));
        if (!found) continue;
        CN_TRY(gr_arg(arena, &mod, 0, &arg));
        if (gr_is_traversal(arena, arg)) {
            CN_TRY(gr_value(step, arg, side == 0 ? ROLE_FROM : ROLE_TO, &subs, &ends[side]));
            continue;
        }
        uint32_t col = PLAN_COL_NONE;
        CN_TRY(label_col(step, arg, &col));
        if (col != PLAN_COL_NONE) {
            CN_TRY(gr_column(arena, col, &ends[side]));
            continue;
        }
        bool collection = false;
        CN_TRY(effect_value(step, arg, &subs, &ends[side], &collection));
        if (!collection) return unknown_label(step, arg);
    }
    BUILDING(step);
    if (frame->current == 0) {
        struct plan_values one = {.n_rows = 1};
        plan_ref row = 0;
        CN_TRY(plan_list_append(arena, &one.rows, row));
        CN_TRY(gr_node(arena, PLAN_OP_VALUES, 0, sizeof one, &one, &frame->current));
    }
    frame->add_col = frame->row.cur_col;
    CN_TRY(gr_place(ctx, &frame->current, &frame->row.n_cols, &subs));
    uint32_t end_cols[2] = {frame->row.cur_col, frame->row.cur_col};
    for (uint32_t side = 0; side < 2 && edge; side++) {
        if (ends[side] == 0) continue;
        struct plan_project record = {.keep_input = 1};
        CN_TRY(plan_list_append(arena, &record.items, ends[side]));
        CN_TRY(gr_node(arena, PLAN_OP_PROJECT, frame->current, sizeof record, &record, &frame->current));
        end_cols[side] = frame->row.n_cols++;
    }
    struct plan_create_item item = {.element = edge ? PLAN_ELEMENT_RELATIONSHIP : PLAN_ELEMENT_NODE,
                                    .direction = PLAN_DIR_OUT,
                                    .out_col = frame->row.n_cols,
                                    .from_col = end_cols[0],
                                    .to_col = end_cols[1]};
    plan_ref name = 0, label = 0;
    if (row_label == 0 && label_arg != 0 && label_value == 0) {
        CN_TRY(gr_name_of(ctx, label_arg, edge ? FMT_NAME_RTYPE : FMT_NAME_LABEL, &name));
    } else if (row_label == 0 && label_value == 0) {
        CN_TRY(gr_name(ctx, (const uint8_t *)(edge ? "edge" : "vertex"), edge ? 4 : 6,
                       edge ? FMT_NAME_RTYPE : FMT_NAME_LABEL, &name));
    }
    if (name != 0) {
        CN_TRY(gr_expr(arena, PLAN_EXPR_LABEL, 0, PLAN_ID_ANY, name, &label));
        CN_TRY(plan_list_append(arena, &item.labels, label));
    } else if (edge) {
        // A relationship type from a nested traversal is known only at run time, so the write names it per row.
        CN_TRY(plan_list_append(arena, &item.labels, label_value));
    }
    CN_TRY(gr_expr(arena, PLAN_EXPR_MAP, 0, 0, 0, &item.properties));
    plan_ref item_ref = 0;
    CN_TRY(plan_arena_new(arena, &item, sizeof item, &item_ref));
    struct plan_writes record = {.graph = ctx->graph};
    CN_TRY(plan_list_append(arena, &record.items, item_ref));
    CN_TRY(gr_node(arena, PLAN_OP_CREATE, frame->current, sizeof record, &record, &frame->current));
    CN_TRY(write_effect(ctx, frame->current, edge ? PLAN_EFFECT_REL_EXISTENCE : PLAN_EFFECT_NODE_EXISTENCE));
    if (row_label != 0) {
        struct plan_write_item write = {
            .op = PLAN_WRITE_LABEL, .target_col = item.out_col, .key = PLAN_ID_ANY, .key_expr = row_label};
        plan_ref write_ref = 0;
        struct plan_writes labels = {.graph = ctx->graph};
        CN_TRY(plan_arena_new(arena, &write, sizeof write, &write_ref));
        CN_TRY(plan_list_append(arena, &labels.items, write_ref));
        CN_TRY(gr_node(arena, PLAN_OP_SET_LABELS, frame->current, sizeof labels, &labels, &frame->current));
        CN_TRY(write_effect(ctx, frame->current, PLAN_EFFECT_LABEL));
    }
    CN_TRY(gr_set_current(ctx, frame, frame->row.n_cols++, edge ? CUR_RELATIONSHIP : CUR_NODE));
    return frame->row.n_cols == 1 ? spawned(step) : CN_OK;
}

static cn_status reserved_key(struct step_ctx *step, plan_ref key);

static uint8_t cardinality(uint16_t card)
{
    return card == GREMLIN_KW_LIST ? PLAN_PROP_LIST : card == GREMLIN_KW_SET ? PLAN_PROP_SET : PLAN_PROP_SINGLE;
}

static cn_status property_map(struct lower_ctx *ctx, plan_ref literal, plan_ref map, uint32_t col, uint16_t card,
                              plan_ref *items)
{
    struct lang_ast ast = {0};
    struct plan_arena *arena = ctx->arena;
    if (literal) CN_TRY(gremlin_ast_get(arena, literal, &ast));
    uint64_t count = 0;
    if (ast.kind == GREMLIN_AST_LIST && ast.children) CN_TRY(plan_list_count(arena, ast.children, &count));
    for (uint64_t i = 0; i < count; i++) {
        struct lang_ast entry, val;
        plan_ref ref = 0, key = 0, value = 0;
        CN_TRY(plan_list_get(arena, ast.children, i, &ref));
        CN_TRY(gremlin_ast_get(arena, ref, &entry));
        if (entry.kind != GREMLIN_AST_ENTRY) return gr_unsupported(ctx, &ast);
        CN_TRY(plan_list_get(arena, entry.children, 0, &key));
        CN_TRY(plan_list_get(arena, entry.children, 1, &value));
        CN_TRY(gremlin_ast_get(arena, value, &val));
        uint16_t mode = card;
        if (val.kind == GREMLIN_AST_CALL && (val.flags & GREMLIN_CALL_PARENS) &&
            (val.op == GREMLIN_KW_SINGLE || val.op == GREMLIN_KW_LIST || val.op == GREMLIN_KW_SET))
            mode = val.op;
        struct plan_write_item item = {
            .op = PLAN_WRITE_PROPERTY, .target_col = col, .key = PLAN_ID_ANY, .cardinality = cardinality(mode)};
        CN_TRY(gr_map_key(ctx, key, &item.name));
        if (!item.name)
            return gremlin_error(ctx->parser, CN_ERR_TYPE, GREMLIN_DETAIL_ARGUMENTS, CN_DIAG_OTHER, val.offset,
                                 "a property key must be a string or token");
        CN_TRY(prop_of(ctx, map, item.name, &item.value));
        CN_TRY(plan_arena_new(arena, &item, sizeof item, &ref));
        CN_TRY(plan_list_append(arena, items, ref));
    }
    if (count) return CN_OK;
    struct plan_write_item item = {
        .op = PLAN_WRITE_PROPS_MERGE, .target_col = col, .value = map, .cardinality = cardinality(card)};
    plan_ref ref = 0;
    CN_TRY(plan_arena_new(arena, &item, sizeof item, &ref));
    return plan_list_append(arena, items, ref);
}

/* property([cardinality,] key, value, [key, value]...) or property(map). */
static cn_status lower_property(struct step_ctx *step)
{
    struct lower_ctx *ctx = step->ctx;
    struct plan_arena *arena = ctx->arena;
    struct lower_frame *frame = step->frame;
    struct lower_subs subs = {0};
    uint64_t args = arg_count(step), first = 0;
    uint16_t card = 0;
    if (args > 0 && gr_slot(&step->call, 0) == GREMLIN_SLOT_TRAVERSAL_CARDINALITY) {
        plan_ref arg = 0;
        CN_TRY(arg_of(step, 0, &arg));
        CN_TRY(gr_enum(arena, arg, GREMLIN_ENUM_CARDINALITY, &card));
        first = 1;
    }
    struct plan_writes record = {.graph = ctx->graph};
    if (args - first == 1) {
        plan_ref arg = 0, map = 0;
        CN_TRY(arg_of(step, first, &arg));
        CN_TRY(gr_value(step, arg, 0, &subs, &map));
        CN_TRY(property_map(ctx, arg, map, frame->row.cur_col, card, &record.items));
    }
    for (uint64_t i = first; i + 1 < args; i += 2) {
        plan_ref key = 0, value_arg = 0, value = 0, name = 0, key_value = 0;
        bool meta = i != first;
        CN_TRY(arg_of(step, i, &key));
        CN_TRY(arg_of(step, i + 1, &value_arg));
        CN_TRY(reserved_key(step, key));
        uint16_t member = 0;
        CN_TRY(gr_enum(arena, key, GREMLIN_ENUM_T, &member));
        if (member == GREMLIN_KW_LABEL) {
            // The label of the vertex that addV() makes; anywhere else there is no label to set.
            if (!after_add(step)) return gr_unsupported(ctx, &step->call);
            continue;
        }
        // A value after addV() is read from the traverser that addV() was given, because the new vertex is not its
        // input.
        if (after_add(step))
            CN_TRY(gr_value_from(step, value_arg, (uint32_t)i, frame->add_col, &subs, &value));
        else
            CN_TRY(gr_value(step, value_arg, (uint32_t)i, &subs, &value));
        bool computed = member == 0 && gr_is_traversal(arena, key);
        if (computed) CN_TRY(gr_value(step, key, (uint32_t)i, &subs, &key_value));
        if (member == GREMLIN_KW_ID && (meta || after_add(step))) {
            // The new vertex's user-supplied id (06-model.md); the store keeps it unique.
            CN_TRY(gr_name(ctx, (const uint8_t *)"@id", 3, FMT_NAME_PROPERTY, &name));
            CN_TRY(gr_id_given(step, &value));
        } else if (member != 0) {
            const char *token = member == GREMLIN_KW_ID ? "~id" : "~label";
            CN_TRY(gr_name(ctx, (const uint8_t *)token, (uint32_t)strlen(token), 0, &name));
        } else if (!computed) {
            CN_TRY(gr_name_of(ctx, key, FMT_NAME_PROPERTY, &name));
        }
        struct plan_write_item item = {.op = PLAN_WRITE_PROPERTY,
                                       .cardinality = meta                       ? PLAN_PROP_META
                                                      : !card && after_add(step) ? PLAN_PROP_LIST
                                                                                 : cardinality(card),
                                       .target_col = frame->row.cur_col,
                                       .key = PLAN_ID_ANY,
                                       .name = name,
                                       .key_expr = computed ? key_value : 0,
                                       .value = value};
        plan_ref item_ref = 0;
        CN_TRY(plan_arena_new(arena, &item, sizeof item, &item_ref));
        CN_TRY(plan_list_append(arena, &record.items, item_ref));
    }
    BUILDING(step);
    CN_TRY(gr_place(ctx, &frame->current, &frame->row.n_cols, &subs));
    CN_TRY(gr_node(arena, PLAN_OP_SET_PROPERTY, frame->current, sizeof record, &record, &frame->current));
    return write_effect(ctx, frame->current, PLAN_EFFECT_PROP_KEY);
}

/* drop(): deletes the element or property, and keeps no traverser. */
static cn_status lower_drop(struct step_ctx *step)
{
    struct lower_ctx *ctx = step->ctx;
    struct lower_frame *frame = step->frame;
    BUILDING(step);
    plan_ref cur = 0, never = 0;
    CN_TRY(gr_cur(ctx, frame, &cur));
    struct plan_delete record = {.detach = 1, .graph = ctx->graph};
    CN_TRY(plan_list_append(ctx->arena, &record.targets, cur));
    CN_TRY(gr_node(ctx->arena, PLAN_OP_DELETE, frame->current, sizeof record, &record, &frame->current));
    CN_TRY(write_effect(ctx, frame->current, PLAN_EFFECT_ANY));
    CN_TRY(gr_bool(ctx, false, &never));
    return gr_filter(ctx, frame, never, nullptr);
}

/* An option of mergeV() or mergeE() that may be given only once: a second one is an error. seen has one bit per
 * kind. */
static cn_status merge_option_once(struct step_ctx *step, const struct lang_ast *option, uint16_t member,
                                   uint32_t *seen)
{
    static const char *const names[] = {"onCreate", "onMatch", "outV", "inV"};
    static const uint16_t kinds[] = {GREMLIN_KW_ONCREATE, GREMLIN_KW_ONMATCH, GREMLIN_KW_OUTV, GREMLIN_KW_INV};
    for (uint32_t k = 0; k < 4; k++) {
        if (member != kinds[k]) continue;
        if (*seen & (1u << k)) {
            char message[80];
            (void)snprintf(message, sizeof message, "option(%s) can only be specified once", names[k]);
            return gremlin_error(step->ctx->parser, CN_ERR_SEMANTIC, GREMLIN_DETAIL_ARGUMENTS, CN_DIAG_OTHER,
                                 option->offset, message);
        }
        *seen |= 1u << k;
    }
    return CN_OK;
}

/* A map literal of a merge with a string key in the hidden namespace ("~id" written as text, not T.id): TinkerPop
 * refuses it, just as merge:props refuses one that reaches it as a token. */
static cn_status merge_hidden_literal(struct step_ctx *step, plan_ref value)
{
    struct plan_arena *arena = step->ctx->arena;
    struct lang_ast ast;
    uint64_t count = 0;
    CN_TRY(gremlin_ast_get(arena, value, &ast));
    if (ast.kind != GREMLIN_AST_LIST || ast.children == 0) return CN_OK;
    CN_TRY(plan_list_count(arena, ast.children, &count));
    for (uint64_t i = 0; i < count; i++) {
        plan_ref entry_ref = 0, key = 0;
        struct lang_ast entry, key_ast;
        char text[64], message[128];
        CN_TRY(plan_list_get(arena, ast.children, i, &entry_ref));
        CN_TRY(gremlin_ast_get(arena, entry_ref, &entry));
        if (entry.kind != GREMLIN_AST_ENTRY) return CN_OK;
        CN_TRY(plan_list_get(arena, entry.children, 0, &key));
        CN_TRY(gremlin_ast_get(arena, key, &key_ast));
        if (key_ast.kind != LANG_AST_LITERAL || key_ast.len < 3) continue;
        CN_TRY(gremlin_text(step->ctx->parser, key_ast.offset, key_ast.len, text, sizeof text));
        if ((text[0] != '\'' && text[0] != '"') || text[1] != '~') continue;
        text[strlen(text) - 1] = '\0'; /* the closing quote */
        (void)snprintf(message, sizeof message, "Property key can not be a hidden key: %s", text + 1);
        return gremlin_error(step->ctx->parser, CN_ERR_ARGUMENT, GREMLIN_DETAIL_ARGUMENTS, CN_DIAG_OTHER,
                             key_ast.offset, message);
    }
    return CN_OK;
}

/* A merge value as an expression: its column, or null when the step has none. */
static cn_status merge_value(struct lower_ctx *ctx, uint32_t col, plan_ref *out)
{
    if (col != PLAN_COL_NONE) return gr_column(ctx->arena, col, out);
    const val_ref null = {.tag = FMT_TAG_NULL};
    return gr_const(ctx, 0, &null, out);
}

static cn_status merge_text(struct lower_ctx *ctx, const char *text, plan_ref *out)
{
    const val_ref value = {.tag = FMT_TAG_STRING, .u.s = {(const uint8_t *)text, strlen(text)}};
    return gr_const(ctx, 0, &value, out);
}

/* Projects name(column a, column b) as a new column of the frame. */
static cn_status merge_project(struct step_ctx *step, const char *name, uint32_t a, uint32_t b, plan_ref extra,
                               uint32_t *col)
{
    struct lower_ctx *ctx = step->ctx;
    plan_ref args[3] = {0}, value = 0;
    uint32_t n = 0;
    CN_TRY(merge_value(ctx, a, &args[n++]));
    CN_TRY(merge_value(ctx, b, &args[n++]));
    if (extra != 0) args[n++] = extra;
    CN_TRY(gr_call_expr(ctx, &step->call, name, args, n, &value));
    struct lower_subs none = {0};
    CN_TRY(gr_project(ctx, step->frame, value, &none, CUR_VALUE));
    *col = step->frame->row.cur_col;
    return CN_OK;
}

/* The label of the element to create, checked against the search: onCreate may not change its values, and an edge names
 * both ends, each a vertex of the graph. It is evaluated only when the Merge creates. */
static cn_status merge_label(struct step_ctx *step, bool edge, uint32_t search, uint32_t create, plan_ref *out)
{
    struct lower_ctx *ctx = step->ctx;
    plan_ref args[2] = {0}, map = 0, name = 0;
    CN_TRY(merge_value(ctx, search, &args[0]));
    CN_TRY(merge_value(ctx, create, &args[1]));
    CN_TRY(gr_call_expr(ctx, &step->call, "option:onCreate", args, 2, &map));
    if (edge) {
        plan_ref out_given = 0, in_given = 0;
        CN_TRY(gr_call_expr(ctx, &step->call, "mergeE:outV", &map, 1, &out_given));
        CN_TRY(gr_call_expr(ctx, &step->call, "mergeE:inV", &out_given, 1, &in_given));
        args[0] = in_given;
        CN_TRY(gr_int(ctx, (int64_t)ctx->graph, &args[1]));
        CN_TRY(gr_call_expr(ctx, &step->call, "mergeE:id", args, 2, &map));
    }
    CN_TRY(merge_text(ctx, edge ? "edge" : "vertex", &name));
    args[0] = map;
    args[1] = name;
    plan_ref merged = 0;
    CN_TRY(gr_call_expr(ctx, &step->call, "merge:label", args, 2, &merged));
    return gr_call_expr(ctx, &step->call, "property:label", &merged, 1, out);
}

static cn_status merge_write(struct plan_arena *arena, const struct plan_write_item *write, plan_ref *list)
{
    plan_ref ref = 0;
    CN_TRY(plan_arena_new(arena, write, sizeof *write, &ref));
    return plan_list_append(arena, list, ref);
}

/* property:hidden of the onMatch map. A constant map is projected before the Merge, so a hidden key is refused whether
 * or not the Merge matches; the map of a traversal is checked only when a match writes it. */
static cn_status merge_hidden(struct step_ctx *step, uint32_t col, bool eager, plan_ref *out)
{
    plan_ref matched = 0;
    CN_TRY(gr_column(step->ctx->arena, col, &matched));
    CN_TRY(gr_call_expr(step->ctx, &step->call, "property:hidden", &matched, 1, out));
    if (!eager) return CN_OK;
    struct lower_subs none = {0};
    CN_TRY(gr_project(step->ctx, step->frame, *out, &none, CUR_VALUE));
    return gr_column(step->ctx->arena, step->frame->row.cur_col, out);
}

/* The search of a merge: the elements of the graph that match the search map in search_col, given as elem_col, in the
 * write partition when a PartitionStrategy names one; partition_map is the entry that a created element takes. */
static cn_status merge_search(struct step_ctx *step, bool edge, uint32_t elem_col, uint32_t search_col,
                              struct lower_subs *subs, plan_ref *out, plan_ref *partition_map)
{
    struct lower_ctx *ctx = step->ctx;
    struct plan_arena *arena = ctx->arena;
    struct lower_frame *frame = step->frame;
    struct plan_scan scan = {
        .element = edge ? PLAN_ELEMENT_RELATIONSHIP : PLAN_ELEMENT_NODE, .out_col = elem_col, .graph = ctx->graph};
    plan_ref argument = 0, element = 0, map = 0, test = 0;
    CN_TRY(plan_node_new(arena, PLAN_OP_ARGUMENT, &argument));
    CN_TRY(gr_node(arena, PLAN_OP_SCAN, argument, sizeof scan, &scan, out));
    CN_TRY(gr_column(arena, elem_col, &element));
    CN_TRY(gr_column(arena, search_col, &map));
    const plan_ref args[2] = {element, map};
    CN_TRY(gr_call_expr(ctx, &step->call, edge ? "mergeE:match" : "mergeV:match", args, 2, &test));
    // withStrategies(PartitionStrategy): the match is in the write partition, and a created element is put there.
    plan_ref partition_key = 0, partition_write = 0;
    *partition_map = 0;
    if (frame->partition != 0) {
        CN_TRY(gr_strategy_arg(ctx, frame->partition, "partitionKey", &partition_key));
        CN_TRY(gr_strategy_arg(ctx, frame->partition, "writePartition", &partition_write));
    }
    if (partition_key != 0 && partition_write != 0) {
        plan_ref name = 0, prop = 0, value = 0, eq = 0, item = 0;
        bool is_string = false;
        CN_TRY(gr_string_name(ctx, partition_key, FMT_NAME_PROPERTY, &is_string, &name));
        CN_TRY(prop_of(ctx, element, name, &prop));
        CN_TRY(gr_value(step, partition_write, 0, subs, &value));
        CN_TRY(gr_expr2(arena, PLAN_EXPR_COMPARE, PLAN_CMP_EQ, prop, value, &eq));
        CN_TRY(gr_expr2(arena, PLAN_EXPR_AND, 0, test, eq, &test));
        CN_TRY(gr_expr(arena, PLAN_EXPR_MAP, 0, 0, 0, partition_map));
        CN_TRY(gr_expr(arena, PLAN_EXPR_PROP, 0, PLAN_ID_ANY, name, &item));
        CN_TRY(gr_value(step, partition_write, 0, subs, &value));
        CN_TRY(gr_expr_child(arena, item, value));
        CN_TRY(gr_expr_child(arena, *partition_map, item));
    }
    struct plan_filter filter = {.predicate = test};
    return gr_node(arena, PLAN_OP_FILTER, *out, sizeof filter, &filter, out);
}

/* The onMatch traversal of a merge, in the round after the Merge. It starts from the matched element, so it runs only
 * where the Merge's mark after the element says that it matched, and its map is merged into the element. */
static cn_status merge_on_match(struct step_ctx *step)
{
    struct lower_ctx *ctx = step->ctx;
    struct plan_arena *arena = ctx->arena;
    struct lower_frame *frame = step->frame;
    uint32_t options = 0;
    plan_ref value = 0, matched = 0, plan = 0, map = 0, hidden = 0;
    uint32_t role = 0;
    CN_TRY(count_modulators(step, GREMLIN_KW_OPTION, &options));
    for (uint32_t i = 0; i < options && value == 0; i++) {
        plan_ref ref = 0, key = 0;
        struct lang_ast option;
        bool found = false;
        uint16_t member = 0;
        CN_TRY(modulator(step, GREMLIN_KW_OPTION, i, &ref, &option, &found));
        CN_TRY(gr_arg(arena, &option, 0, &key));
        CN_TRY(gr_enum(arena, key, GREMLIN_ENUM_MERGE, &member));
        if (member == GREMLIN_KW_ONMATCH) CN_TRY(gr_arg(arena, &option, 1, &value));
        role = ROLE_OPTION + i;
    }
    struct lower_request request = gr_request_of(value, role, HAND_SUB);
    CN_TRY(gr_column(arena, frame->row.cur_col + 1, &matched));
    CN_TRY(gr_expr2(arena, PLAN_EXPR_NOT, 0, matched, 0, &request.prefix));
    CN_TRY(gr_child(step, &request, &plan));
    BUILDING(step);
    struct lower_subs subs = {0};
    CN_TRY(gr_sub(arena, &subs, plan, PLAN_SUBQUERY_VALUE, &map));
    CN_TRY(gr_call_expr(ctx, &step->call, "property:hidden", &map, 1, &hidden));
    struct plan_writes record = {.graph = ctx->graph};
    const struct plan_write_item write = {
        .op = PLAN_WRITE_PROPS_MERGE, .target_col = frame->row.cur_col, .value = hidden};
    CN_TRY(merge_write(arena, &write, &record.items));
    // Reads and writes per traverser, so that a later traverser's onMatch reads what an earlier one wrote, as in
    // TinkerPop.
    plan_ref inner = 0;
    uint32_t n_cols = frame->row.n_cols;
    CN_TRY(plan_node_new(arena, PLAN_OP_ARGUMENT, &inner));
    CN_TRY(gr_place(ctx, &inner, &n_cols, &subs));
    CN_TRY(gr_node(arena, PLAN_OP_SET_PROPERTY, inner, sizeof record, &record, &inner));
    CN_TRY(write_effect(ctx, inner, PLAN_EFFECT_PROP_KEY));
    return gr_apply(ctx, frame, inner, PLAN_JOIN_SEMI);
}

/* mergeV(map) and mergeE(map) with option(onCreate | onMatch | outV | inV, value): a Merge over the match of the map.
 * The element it creates takes the search and onCreate's entries, its label from their T.label, an edge its ends
 * from their Direction keys, where Merge.outV and Merge.inV stand for the options' vertices. */
static cn_status lower_merge(struct step_ctx *step)
{
    struct lower_ctx *ctx = step->ctx;
    struct plan_arena *arena = ctx->arena;
    struct lower_frame *frame = step->frame;
    bool edge = step->call.op == GREMLIN_KW_MERGEE;
    struct lower_subs subs = {0};
    enum : uint32_t { M_SEARCH, M_CREATE, M_MATCH, M_OUTV, M_INV, M_COUNT };
    plan_ref values[M_COUNT] = {0}, match_literal = 0;
    uint16_t match_card = 0;
    bool constant[M_COUNT] = {false}; /* an option's map is a literal or parameter, not a traversal */
    bool match_later = false;         /* onMatch is a traversal, run from the matched element in the next round */
    if (frame->stage == 1) return merge_on_match(step);
    if (arg_count(step) == 1) {
        plan_ref arg = 0;
        CN_TRY(arg_of(step, 0, &arg));
        CN_TRY(merge_hidden_literal(step, arg));
        CN_TRY(gr_value(step, arg, 0, &subs, &values[M_SEARCH]));
    } else {
        CN_TRY(gr_cur(ctx, frame, &values[M_SEARCH]));
    }
    uint32_t options = 0, seen = 0;
    CN_TRY(count_modulators(step, GREMLIN_KW_OPTION, &options));
    for (uint32_t i = 0; i < options; i++) {
        plan_ref ref = 0, key = 0, value = 0;
        struct lang_ast option;
        bool found = false;
        CN_TRY(modulator(step, GREMLIN_KW_OPTION, i, &ref, &option, &found));
        CN_TRY(gr_arg(arena, &option, 0, &key));
        uint16_t member = 0;
        CN_TRY(gr_enum(arena, key, GREMLIN_ENUM_MERGE, &member));
        CN_TRY(merge_option_once(step, &option, member, &seen));
        uint64_t option_args = 0;
        CN_TRY(gr_args(arena, &option, &option_args));
        if (option_args < 2) continue;
        CN_TRY(gr_arg(arena, &option, 1, &value));
        uint32_t slot = member == GREMLIN_KW_ONMATCH ? M_MATCH
                        : member == GREMLIN_KW_OUTV  ? M_OUTV
                        : member == GREMLIN_KW_INV   ? M_INV
                                                     : M_CREATE;
        CN_TRY(merge_hidden_literal(step, value));
        if (slot == M_MATCH && !edge) {
            match_literal = value;
            if (option_args == 3) {
                plan_ref arg = 0;
                CN_TRY(gr_arg(arena, &option, 2, &arg));
                CN_TRY(gr_enum(arena, arg, GREMLIN_ENUM_CARDINALITY, &match_card));
            }
        }
        if (slot == M_MATCH && gr_is_traversal(arena, value)) {
            match_later = true;
            continue;
        }
        uint32_t subs_before = subs.count;
        CN_TRY(gr_value(step, value, ROLE_OPTION + i, &subs, &values[slot]));
        constant[slot] = subs.count == subs_before;
    }
    BUILDING(step);
    if (frame->current == 0) {
        struct plan_values one = {.n_rows = 1};
        plan_ref row = 0;
        CN_TRY(plan_list_append(arena, &one.rows, row));
        CN_TRY(gr_node(arena, PLAN_OP_VALUES, 0, sizeof one, &one, &frame->current));
        frame->row.n_cols = 0;
    }
    // Each value is a column of the input; the first of them places the sub-plans of all.
    uint32_t cols[M_COUNT];
    bool placed = false;
    for (uint32_t k = 0; k < M_COUNT; k++) {
        struct lower_subs none = {0};
        cols[k] = PLAN_COL_NONE;
        if (values[k] == 0) continue;
        CN_TRY(gr_project(ctx, frame, values[k], placed ? &none : &subs, CUR_VALUE));
        cols[k] = frame->row.cur_col;
        placed = true;
    }
    uint32_t search_col = cols[M_SEARCH], create_col = cols[M_CREATE], union_col = 0, ends[2] = {0, 0};
    if (edge) {
        plan_ref in_v = 0;
        CN_TRY(merge_value(ctx, cols[M_INV], &in_v));
        CN_TRY(merge_project(step, "merge:ends", cols[M_SEARCH], cols[M_OUTV], in_v, &search_col));
        if (cols[M_CREATE] != PLAN_COL_NONE) {
            CN_TRY(merge_value(ctx, cols[M_INV], &in_v));
            CN_TRY(merge_project(step, "merge:ends", cols[M_CREATE], cols[M_OUTV], in_v, &create_col));
        }
    }
    // A constant onCreate is checked against the search whether or not the Merge creates; the union is the same map.
    CN_TRY(merge_project(step, constant[M_CREATE] ? "option:onCreate" : "merge:union", search_col, create_col, 0,
                         &union_col));
    if (edge) {
        static const char *const end_keys[2] = {"~out", "~in"};
        for (uint32_t side = 0; side < 2; side++) {
            plan_ref args[3] = {0}, value = 0;
            struct lower_subs none = {0};
            CN_TRY(gr_column(arena, union_col, &args[0]));
            CN_TRY(merge_text(ctx, end_keys[side], &args[1]));
            CN_TRY(gr_int(ctx, (int64_t)ctx->graph, &args[2]));
            CN_TRY(gr_call_expr(ctx, &step->call, "merge:end", args, 3, &value));
            CN_TRY(gr_project(ctx, frame, value, &none, CUR_VALUE));
            ends[side] = frame->row.cur_col;
        }
    }
    plan_ref on_match = 0, match = 0, element = 0, partition_map = 0;
    if (cols[M_MATCH] != PLAN_COL_NONE) CN_TRY(merge_hidden(step, cols[M_MATCH], constant[M_MATCH], &on_match));
    // The scan runs under an Argument of the input row, and its element takes the next column of that row.
    uint32_t elem_col = frame->row.n_cols;
    CN_TRY(merge_search(step, edge, elem_col, search_col, &subs, &match, &partition_map));
    // The Merge's match row is only the element: its writes read the input row, then this row.
    struct plan_project project = {0};
    CN_TRY(gr_column(arena, elem_col, &element));
    CN_TRY(plan_list_append(arena, &project.items, element));
    CN_TRY(gr_node(arena, PLAN_OP_PROJECT, match, sizeof project, &project, &match));
    // With an onMatch traversal, the Merge marks the rows that it created, after the element, for the onMatch round.
    struct plan_merge record = {
        .graph = ctx->graph, .created_col = frame->row.n_cols + 1, .flags = match_later ? PLAN_MERGE_MARK : 0};
    struct plan_create_item item = {.element = edge ? PLAN_ELEMENT_RELATIONSHIP : PLAN_ELEMENT_NODE,
                                    .direction = PLAN_DIR_OUT,
                                    .out_col = frame->row.n_cols,
                                    .from_col = ends[0],
                                    .to_col = ends[1]};
    plan_ref union_value = 0, label = 0;
    CN_TRY(gr_column(arena, union_col, &union_value));
    CN_TRY(gr_call_expr(ctx, &step->call, "merge:props", &union_value, 1, &item.properties));
    CN_TRY(merge_label(step, edge, search_col, create_col, &label));
    if (edge) CN_TRY(plan_list_append(arena, &item.labels, label));
    plan_ref item_ref = 0;
    CN_TRY(plan_arena_new(arena, &item, sizeof item, &item_ref));
    CN_TRY(plan_list_append(arena, &record.pattern, item_ref));
    if (!edge) {
        const struct plan_write_item write = {
            .op = PLAN_WRITE_LABEL, .target_col = frame->row.n_cols, .key = PLAN_ID_ANY, .key_expr = label};
        CN_TRY(merge_write(arena, &write, &record.on_create));
    }
    if (on_match != 0)
        CN_TRY(property_map(ctx, match_literal, on_match, frame->row.n_cols, match_card, &record.on_match));
    if (partition_map != 0) {
        const struct plan_write_item write = {
            .op = PLAN_WRITE_PROPS_MERGE, .target_col = frame->row.n_cols, .value = partition_map};
        CN_TRY(merge_write(arena, &write, &record.on_create));
    }
    plan_ref merge = 0;
    CN_TRY(gr_node(arena, PLAN_OP_MERGE, match, sizeof record, &record, &merge));
    CN_TRY(write_effect(ctx, merge, PLAN_EFFECT_ANY));
    CN_TRY(gr_apply(ctx, frame, merge, PLAN_JOIN_INNER));
    frame->row.cur_kind = edge ? CUR_RELATIONSHIP : CUR_NODE;
    if (match_later) frame->row.n_cols = frame->row.cur_col + 2;
    step->again = match_later;
    return CN_OK;
}

/* The parts of a call()'s parameters: the entries of a map literal, the with() entries, a statement parameter that
 * holds the map, and the traversal that gives it. The plan refs are 0 when absent. */
struct call_params {
    plan_ref literal_keys, literal_values;
    plan_ref with_keys, with_values;
    plan_ref dynamic;
    plan_ref traversal;
};

/* The last entry of keys/values with the same name as wanted, or 0 when there is none. */
static cn_status call_entry(struct lower_ctx *ctx, plan_ref keys, plan_ref values, plan_ref wanted, plan_ref *out)
{
    *out = 0;
    uint64_t count = 0;
    CN_TRY(plan_list_count(ctx->arena, keys, &count));
    for (uint64_t i = 0; i < count; i++) {
        plan_ref given = 0;
        CN_TRY(plan_list_get(ctx->arena, keys, i, &given));
        if (gr_name_equal(ctx, given, wanted)) CN_TRY(plan_list_get(ctx->arena, values, i, out));
    }
    return CN_OK;
}

/* The values that may give the argument named wanted, where the first non-null one wins: the entry of that name in the
 * traversal's map, in the parameter map and in the map literal (prop is the name as a property key, read as null when
 * the map lacks it). A with() entry alone gives the argument, and sets fixed. *n is the number of values in list (at
 * most 3). */
static cn_status call_given(struct lower_ctx *ctx, const struct call_params *params, plan_ref wanted, plan_ref prop,
                            plan_ref *list, uint32_t *n, bool *fixed)
{
    *n = 0;
    *fixed = false;
    CN_TRY(call_entry(ctx, params->with_keys, params->with_values, wanted, &list[0]));
    if (list[0] != 0) {
        *n = 1;
        *fixed = true;
        return CN_OK;
    }
    if (params->traversal != 0) CN_TRY(prop_of(ctx, params->traversal, prop, &list[(*n)++]));
    if (params->dynamic != 0) CN_TRY(prop_of(ctx, params->dynamic, prop, &list[(*n)++]));
    plan_ref literal = 0;
    CN_TRY(call_entry(ctx, params->literal_keys, params->literal_values, wanted, &literal));
    if (literal != 0) {
        list[(*n)++] = literal;
        *fixed = true;
    }
    return CN_OK;
}

/* call(name, params) and with(key, value): runs the procedure name of the CALL namespace once per traverser; each of
 * its rows is a traverser that holds its one output, or a map of its outputs. The name is --list when none is given.
 * The parameters are a map (a literal, or a statement parameter), a traversal that gives a map (after the map or alone)
 * and with() entries, which win over the traversal and the map. A procedure that names its arguments takes each by
 * name, with a missing one as null; an argument named id that the call does not give is the traverser's element id, as
 * a TinkerPop service reads the traverser. A procedure that names none takes the values in the order in which they are
 * written. */
static cn_status lower_call(struct step_ctx *step)
{
    struct lower_ctx *ctx = step->ctx;
    struct plan_arena *arena = ctx->arena;
    struct lower_frame *frame = step->frame;
    struct lower_subs subs = {0};
    uint64_t args = arg_count(step);
    plan_ref name_arg = 0, name = 0, literal_keys = 0, literal_values = 0, with_keys = 0, with_values = 0;
    plan_ref dynamic = 0, traversal = 0;
    uint64_t start = 0;
    if (args > 3) return gr_refuse(ctx, CN_ERR_UNSUPPORTED, &step->call, "%s() takes a name, a map and a traversal");
    if (args == 0) {
        CN_TRY(gr_name(ctx, (const uint8_t *)"--list", sizeof "--list" - 1, 0, &name));
    } else {
        CN_TRY(arg_of(step, 0, &name_arg));
        CN_TRY(gr_name_of(ctx, name_arg, 0, &name));
        start = 1;
    }
    for (uint64_t i = start; i < args; i++) {
        plan_ref arg = 0, value = 0;
        CN_TRY(arg_of(step, i, &arg));
        if (gr_is_traversal(arena, arg)) {
            if (traversal != 0)
                return gr_refuse(ctx, CN_ERR_UNSUPPORTED, &step->call, "%s() takes one parameter traversal");
            CN_TRY(gr_value(step, arg, ROLE_BY, &subs, &traversal));
            continue;
        }
        if (i != start)
            return gr_refuse(ctx, CN_ERR_UNSUPPORTED, &step->call,
                             "%s() takes its parameters as a map, then a traversal");
        CN_TRY(gr_value(step, arg, 0, &subs, &value));
        if (step->planning) continue;
        struct plan_expr expr;
        CN_TRY(plan_arena_read(arena, value, &expr, sizeof expr));
        if (expr.kind == PLAN_EXPR_PARAM) {
            dynamic = value;
            continue;
        }
        if (expr.kind != PLAN_EXPR_MAP)
            return gr_refuse(ctx, CN_ERR_UNSUPPORTED, &step->call, "%s() takes its parameters as a map literal");
        for (uint32_t k = 0; k < expr.child_count; k++) {
            plan_ref entry_ref = 0, entry_value = 0;
            struct plan_expr entry;
            CN_TRY(plan_list_get(arena, expr.children, k, &entry_ref));
            CN_TRY(plan_arena_read(arena, entry_ref, &entry, sizeof entry));
            CN_TRY(plan_list_get(arena, entry.children, 0, &entry_value));
            CN_TRY(plan_list_append(arena, &literal_keys, entry.aux));
            CN_TRY(plan_list_append(arena, &literal_values, entry_value));
        }
    }
    uint32_t withs = 0;
    CN_TRY(count_modulators(step, GREMLIN_KW_WITH, &withs));
    for (uint32_t i = 0; i < withs; i++) {
        plan_ref ref = 0, key_arg = 0, value_arg = 0, key = 0, value = 0;
        struct lang_ast with;
        bool found = false;
        CN_TRY(modulator(step, GREMLIN_KW_WITH, i, &ref, &with, &found));
        uint64_t with_args = 0;
        CN_TRY(gr_args(arena, &with, &with_args));
        CN_TRY(gr_arg(arena, &with, 0, &key_arg));
        CN_TRY(gr_name_of(ctx, key_arg, 0, &key));
        if (with_args > 1) {
            CN_TRY(gr_arg(arena, &with, 1, &value_arg));
            CN_TRY(gr_value(step, value_arg, ROLE_OPTION + i, &subs, &value));
        } else {
            CN_TRY(gr_bool(ctx, true, &value));
        }
        CN_TRY(plan_list_append(arena, &with_keys, key));
        CN_TRY(plan_list_append(arena, &with_values, value));
    }
    BUILDING(step);
    uint64_t supplied = 0;
    CN_TRY(plan_list_count(arena, with_values, &supplied));
    uint64_t literal_count = 0;
    CN_TRY(plan_list_count(arena, literal_values, &literal_count));
    supplied += literal_count;
    struct plan_name text;
    CN_TRY(plan_arena_read(arena, name, &text, sizeof text));
    struct lang_name key = {.len = text.len, .u.inline_bytes = text.bytes};
    const struct func_entry *entry = nullptr;
    struct plan_procedure_call record = {.graph = ctx->graph};
    cn_status status =
        ctx->binder == nullptr || ctx->binder->funcs == nullptr
            ? CN_ERR_NOT_FOUND
            : bind_func_lookup(ctx->binder, CN_LANG_OPENCYPHER, &key, (uint32_t)supplied, &entry, &record.func);
    if (status == CN_ERR_NOT_FOUND)
        return gr_refuse(ctx, CN_ERR_SEMANTIC, &step->call, "%s() names no procedure with these parameters");
    CN_TRY(status);
    if (entry->args == nullptr) {
        if (dynamic != 0 || traversal != 0)
            return gr_refuse(ctx, CN_ERR_UNSUPPORTED, &step->call,
                             "%s() passes its parameters by position, not by name");
        for (uint64_t i = 0; i < supplied; i++) {
            plan_ref value = 0;
            if (i < literal_count)
                CN_TRY(plan_list_get(arena, literal_values, i, &value));
            else
                CN_TRY(plan_list_get(arena, with_values, i - literal_count, &value));
            CN_TRY(plan_list_append(arena, &record.args, value));
        }
    }
    const struct call_params params = {literal_keys, literal_values, with_keys, with_values, dynamic, traversal};
    for (uint32_t i = 0; entry->args != nullptr && i < entry->argc_max; i++) {
        plan_ref wanted = 0, prop = 0, given = 0, list[4] = {0};
        uint32_t n = 0;
        bool fixed = false;
        const struct func_column *arg = &entry->args[i];
        CN_TRY(gr_name(ctx, (const uint8_t *)arg->name, arg->name_len, 0, &wanted));
        CN_TRY(gr_name(ctx, (const uint8_t *)arg->name, arg->name_len, FMT_NAME_PROPERTY, &prop));
        CN_TRY(call_given(ctx, &params, wanted, prop, list, &n, &fixed));
        if (!fixed && arg->name_len == 2 && memcmp(arg->name, "id", 2) == 0 && frame->current != 0 &&
            frame->row.cur_col != PLAN_COL_NONE) {
            plan_ref current = 0;
            CN_TRY(gr_column(arena, frame->row.cur_col, &current));
            CN_TRY(gr_call_expr(ctx, &step->call, "id", &current, 1, &list[n++]));
        }
        if (n == 0) {
            if (i < entry->argc_min)
                return gr_refuse(ctx, CN_ERR_ARGUMENT, &step->call, "%s() lacks a parameter the procedure names");
            val_ref null_value = {.tag = FMT_TAG_NULL};
            CN_TRY(gr_const(ctx, step->call.offset, &null_value, &list[n++]));
        }
        if (n == 1)
            given = list[0];
        else
            CN_TRY(gr_call_expr(ctx, &step->call, "coalesce", list, n, &given));
        CN_TRY(plan_list_append(arena, &record.args, given));
    }
    if (frame->current == 0) {
        struct plan_values one = {.n_rows = 1};
        plan_ref row = 0;
        CN_TRY(plan_list_append(arena, &one.rows, row));
        CN_TRY(gr_node(arena, PLAN_OP_VALUES, 0, sizeof one, &one, &frame->current));
        frame->row.n_cols = 0;
    }
    CN_TRY(gr_place(ctx, &frame->current, &frame->row.n_cols, &subs));
    uint32_t first = frame->row.n_cols;
    for (uint16_t out = 0; out < entry->n_outputs; out++) CN_TRY(plan_list_append(arena, &record.yields, first + out));
    frame->row.n_cols += entry->n_outputs;
    plan_ref node = 0;
    if (entry->kind == FUNC_PROCEDURE_OPERATOR) {
        CN_TRY(bind_procedure_node(ctx->binder, entry, record.func, record.args, record.yields, record.graph, &node));
        CN_TRY(plan_node_child_add(arena, node, frame->current));
    } else {
        record.mode = entry->side_effect;
        CN_TRY(gr_node(arena, PLAN_OP_PROCEDURE_CALL, frame->current, sizeof record, &record, &node));
        // Only a procedure that declares writes makes the traversal a writing one.
        if (record.mode == FUNC_FX_WRITES)
            CN_TRY(plan_effect_add(arena, node, true, PLAN_EFFECT_PROP_KEY, PLAN_ID_ANY));
        if (record.mode == FUNC_FX_READS) { // so an earlier write in the traversal is done before it reads
            CN_TRY(plan_effect_add(arena, node, false, PLAN_EFFECT_PROP_KEY, PLAN_ID_ANY));
            CN_TRY(plan_effect_add(arena, node, false, PLAN_EFFECT_LABEL, PLAN_ID_ANY));
        }
    }
    frame->current = node;
    if (entry->n_outputs == 1) return gr_set_current(ctx, frame, first, CUR_VALUE);
    plan_ref map = 0;
    CN_TRY(gr_expr(arena, PLAN_EXPR_MAP, 0, 0, 0, &map));
    for (uint16_t out = 0; out < entry->n_outputs; out++) {
        plan_ref field = 0, column = 0, item = 0;
        CN_TRY(gr_name(ctx, (const uint8_t *)entry->outputs[out].name, entry->outputs[out].name_len, FMT_NAME_PROPERTY,
                       &field));
        CN_TRY(gr_column(arena, first + out, &column));
        CN_TRY(gr_expr(arena, PLAN_EXPR_PROP, 0, PLAN_ID_ANY, field, &item));
        CN_TRY(gr_expr_child(arena, item, column));
        CN_TRY(gr_expr_child(arena, map, item));
    }
    return gr_project(ctx, frame, map, nullptr, CUR_VALUE);
}

/* withStrategies(ProductiveByStrategy): the by() modulators keep a null for a missing value. */
static cn_status set_productive(struct step_ctx *step, plan_ref arg)
{
    struct lang_ast ast;
    char name[32];
    CN_TRY(gremlin_ast_get(step->ctx->arena, arg, &ast));
    CN_TRY(gremlin_text(step->ctx->parser, ast.offset, ast.len, name, sizeof name));
    if (strcmp(name, "ProductiveByStrategy") == 0) step->frame->productive = 1;
    return CN_OK;
}

/* withStrategies(SubgraphStrategy) or (PartitionStrategy): the call, whose arguments gr_expand reads. */
static cn_status set_filter_strategy(struct step_ctx *step, plan_ref arg)
{
    struct lang_ast ast;
    char name[64];
    CN_TRY(gremlin_ast_get(step->ctx->arena, arg, &ast));
    CN_TRY(gremlin_text(step->ctx->parser, ast.offset, ast.len, name, sizeof name));
    if (strcmp(name, "SubgraphStrategy") == 0) step->frame->subgraph = arg;
    if (strcmp(name, "PartitionStrategy") == 0) step->frame->partition = arg;
    if (strcmp(name, "ReservedKeysVerificationStrategy") == 0) step->frame->reserved = arg;
    if (strcmp(name, "SeedStrategy") == 0) return gr_strategy_arg(step->ctx, arg, "seed", &step->ctx->seed);
    return CN_OK;
}

/* Under SeedStrategy, the seed and the step's stream number are the last arguments of a coin() or sample(local)
 * call. */
static cn_status seed_args(struct step_ctx *step, plan_ref *args, uint32_t *argc)
{
    struct lower_ctx *ctx = step->ctx;
    int64_t seed = 0;
    bool is_integer = false;
    if (ctx->seed == 0) return CN_OK;
    CN_TRY(gr_integer(ctx, ctx->seed, &seed, &is_integer));
    if (!is_integer) return gr_refuse(ctx, CN_ERR_ARGUMENT, &step->call, "SeedStrategy needs an integer seed");
    CN_TRY(gr_int(ctx, seed, &args[(*argc)++]));
    return gr_int(ctx, ctx->seeded++, &args[(*argc)++]);
}

/* withStrategies(ReservedKeysVerificationStrategy(throwException: true)): setting a reserved key is an error. The keys
 * default to id and label. */
static cn_status reserved_key(struct step_ctx *step, plan_ref key)
{
    struct lower_ctx *ctx = step->ctx;
    struct plan_arena *arena = ctx->arena;
    plan_ref flag = 0, keys = 0, name = 0;
    struct lang_ast flag_ast, key_ast;
    if (step->frame->reserved == 0) return CN_OK;
    CN_TRY(gr_strategy_arg(ctx, step->frame->reserved, "throwException", &flag));
    if (flag == 0) return CN_OK;
    CN_TRY(gremlin_ast_get(ctx->arena, flag, &flag_ast));
    if (flag_ast.op != GREMLIN_KW_TRUE) return CN_OK;
    bool is_string = false;
    CN_TRY(gr_string_name(ctx, key, FMT_NAME_PROPERTY, &is_string, &name));
    if (!is_string) return CN_OK;
    CN_TRY(gremlin_ast_get(arena, key, &key_ast));
    CN_TRY(gr_strategy_arg(ctx, step->frame->reserved, "keys", &keys));
    bool reserved = false;
    if (keys == 0) {
        plan_ref id = 0, label = 0;
        CN_TRY(gr_name(ctx, (const uint8_t *)"id", 2, FMT_NAME_PROPERTY, &id));
        CN_TRY(gr_name(ctx, (const uint8_t *)"label", 5, FMT_NAME_PROPERTY, &label));
        reserved = gr_name_equal(ctx, name, id) || gr_name_equal(ctx, name, label);
    } else {
        struct lang_ast set;
        uint64_t count = 0;
        CN_TRY(gremlin_ast_get(arena, keys, &set));
        if (set.children != 0) CN_TRY(plan_list_count(arena, set.children, &count));
        for (uint64_t i = 0; i < count && !reserved; i++) {
            plan_ref item = 0, item_name = 0;
            bool item_string = false;
            CN_TRY(plan_list_get(arena, set.children, i, &item));
            CN_TRY(gr_string_name(ctx, item, FMT_NAME_PROPERTY, &item_string, &item_name));
            reserved = item_string && gr_name_equal(ctx, name, item_name);
        }
    }
    if (!reserved) return CN_OK;
    char text[64], message[160];
    CN_TRY(gremlin_text(ctx->parser, key_ast.offset, key_ast.len, text, sizeof text));
    size_t len = strlen(text);
    if (len >= 2) {
        text[len - 1] = '\0';
        memmove(text, text + 1, len - 1);
    }
    (void)snprintf(message, sizeof message,
                   "ReservedKeysVerificationStrategy is setting a property key to a reserved word: %s", text);
    return gremlin_error(ctx->parser, CN_ERR_ARGUMENT, GREMLIN_DETAIL_ARGUMENTS, CN_DIAG_OTHER, key_ast.offset,
                         message);
}

/* Sources */

static cn_status lower_source(struct step_ctx *step)
{
    struct lower_ctx *ctx = step->ctx;
    struct lower_frame *frame = step->frame;
    uint64_t args = arg_count(step);
    switch (step->call.op) {
    case GREMLIN_KW_WITHSACK: {
        plan_ref arg = 0;
        CN_TRY(arg_of(step, 0, &arg));
        CN_TRY(gr_value(step, arg, 0, nullptr, &frame->sack_init));
        if (args < 2) return CN_OK;
        CN_TRY(arg_of(step, 1, &arg));
        return gr_value(step, arg, ROLE_OPTION, nullptr, &frame->sack_merge);
    }
    case GREMLIN_KW_WITHSIDEEFFECT: {
        BUILDING(step);
        plan_ref arg = 0, name = 0;
        CN_TRY(arg_of(step, 0, &arg));
        CN_TRY(gr_name_of(ctx, arg, 0, &name));
        CN_TRY(add_effect(step, name, "list"));
        if (args > 1) {
            struct lower_effect effect;
            plan_ref init_arg = 0;
            CN_TRY(plan_arena_read(ctx->arena, frame->effects, &effect, sizeof effect));
            CN_TRY(arg_of(step, 1, &init_arg));
            CN_TRY(gr_value(step, init_arg, 0, nullptr, &effect.init));
            if (args > 2) {
                plan_ref reducer_arg = 0;
                CN_TRY(arg_of(step, 2, &reducer_arg));
                CN_TRY(gr_value(step, reducer_arg, 0, nullptr, &effect.reducer));
            }
            CN_TRY(plan_arena_write(ctx->arena, frame->effects, &effect, sizeof effect));
        }
        return CN_OK;
    }
    case GREMLIN_KW_WITHSTRATEGIES:
        for (uint64_t i = 0; i < args; i++) {
            plan_ref arg = 0;
            CN_TRY(arg_of(step, i, &arg));
            CN_TRY(set_productive(step, arg));
            CN_TRY(set_filter_strategy(step, arg));
        }
        if (!step->planning && (frame->subgraph != 0 || frame->partition != 0))
            CN_TRY(gr_expand(ctx, frame->subgraph, frame->partition, &frame->list, frame->next + 1, &frame->end));
        return CN_OK;
    case GREMLIN_KW_WITHOUTSTRATEGIES:
    case GREMLIN_KW_WITHBULK: {
        plan_ref arg = 0;
        struct lang_ast flag;
        CN_TRY(arg_of(step, 0, &arg));
        CN_TRY(gremlin_ast_get(ctx->arena, arg, &flag));
        frame->no_bulk = flag.op == GREMLIN_KW_FALSE;
        return CN_OK;
    }
    case GREMLIN_KW_WITHPATH: return CN_OK;
    case GREMLIN_KW_WITH: {
        static const char option[] = "gremlin.tinkergraph.allowNullPropertyValues";
        if (args != 2) return CN_OK;
        plan_ref arg = 0, key = 0, name = 0;
        bool string = false;
        CN_TRY(arg_of(step, 0, &arg));
        CN_TRY(gr_string_name(ctx, arg, 0, &string, &key));
        if (!string) return CN_OK;
        CN_TRY(gr_name(ctx, (const uint8_t *)option, sizeof option - 1, 0, &name));
        if (gr_name_equal(ctx, key, name)) {
            struct lang_ast flag;
            CN_TRY(arg_of(step, 1, &arg));
            CN_TRY(gremlin_ast_get(ctx->arena, arg, &flag));
            ctx->state->drop_null_properties = flag.op == GREMLIN_KW_FALSE;
        }
        return CN_OK;
    }
    default: return gr_unsupported(ctx, &step->call);
    }
}

/* The step dispatch */

static bool needs_computer(uint16_t keyword)
{
    return keyword == GREMLIN_KW_CONNECTEDCOMPONENT || keyword == GREMLIN_KW_PAGERANK ||
           keyword == GREMLIN_KW_PEERPRESSURE || keyword == GREMLIN_KW_SHORTESTPATH;
}

/* Value-function steps: the registry name is the step's own name, with ":local" for Scope.local. */
static bool is_function_step(uint16_t keyword)
{
    switch (keyword) {
    case GREMLIN_KW_ASBOOL:
    case GREMLIN_KW_ASDATE:
    case GREMLIN_KW_ASNUMBER:
    case GREMLIN_KW_ASSTRING:
    case GREMLIN_KW_CONCAT:
    case GREMLIN_KW_CONJOIN:
    case GREMLIN_KW_DATEADD:
    case GREMLIN_KW_DATEDIFF:
    case GREMLIN_KW_LTRIM:
    case GREMLIN_KW_RTRIM:
    case GREMLIN_KW_TRIM:
    case GREMLIN_KW_LENGTH:
    case GREMLIN_KW_REPLACE:
    case GREMLIN_KW_REVERSE:
    case GREMLIN_KW_SPLIT:
    case GREMLIN_KW_SUBSTRING:
    case GREMLIN_KW_TOLOWER:
    case GREMLIN_KW_TOUPPER:
    case GREMLIN_KW_COMBINE:
    case GREMLIN_KW_DIFFERENCE:
    case GREMLIN_KW_DISJUNCT:
    case GREMLIN_KW_INTERSECT:
    case GREMLIN_KW_MERGE:
    case GREMLIN_KW_PRODUCT:
    case GREMLIN_KW_ID:
    case GREMLIN_KW_LABEL:
    case GREMLIN_KW_KEY:
    case GREMLIN_KW_VALUE:
    case GREMLIN_KW_INDEX:
    case GREMLIN_KW_ELEMENT:
    case GREMLIN_KW_ELEMENTMAP:
    case GREMLIN_KW_PROPERTYMAP: return true;
    default: return false;
    }
}

static cn_status pre_repeat(struct step_ctx *step)
{
    BUILDING(step);
    struct lower_frame *frame = step->frame;
    if (step->call.op == GREMLIN_KW_UNTIL) frame->pre_until = step->call_ref;
    if (step->call.op == GREMLIN_KW_EMIT) frame->pre_emit = step->call_ref;
    if (step->call.op == GREMLIN_KW_TIMES) frame->pre_times = step->call_ref;
    return CN_OK;
}

static cn_status lower_as(struct step_ctx *step)
{
    BUILDING(step);
    uint64_t args = arg_count(step);
    struct lower_frame *frame = step->frame;
    uint32_t position = 0;
    if (frame->row.track_path) {
        plan_ref path = 0, size = 0;
        CN_TRY(gr_path_expr(step->ctx, &frame->row, &path));
        CN_TRY(call1(step, "count:local", path, &size));
        struct plan_project project = {.keep_input = 1};
        CN_TRY(plan_list_append(step->ctx->arena, &project.items, size));
        CN_TRY(gr_node(step->ctx->arena, PLAN_OP_PROJECT, frame->current, sizeof project, &project, &frame->current));
        position = ++frame->row.n_cols;
    }
    for (uint64_t i = 0; i < args; i++) {
        plan_ref arg = 0, name = 0;
        CN_TRY(arg_of(step, i, &arg));
        CN_TRY(gr_name_of(step->ctx, arg, 0, &name));
        struct lower_tag tag = {.below = frame->row.tags,
                                .name = name,
                                .col = frame->row.cur_col,
                                .kind = frame->row.cur_kind,
                                .position = position};
        if (position) CN_TRY(gr_value(step, arg, 0, nullptr, &tag.label));
        CN_TRY(plan_arena_new(step->ctx->arena, &tag, sizeof tag, &frame->row.tags));
    }
    return CN_OK;
}

static cn_status lower_constant(struct step_ctx *step)
{
    struct lower_subs subs = {0};
    plan_ref arg = 0, value = 0;
    CN_TRY(arg_of(step, 0, &arg));
    CN_TRY(gr_value(step, arg, 0, &subs, &value));
    BUILDING(step);
    return gr_project(step->ctx, step->frame, value, &subs, CUR_VALUE);
}

/* by(unfold()): the by() operand is only the unfold step, applied to each value of the map. */
static bool is_bare_unfold(struct plan_arena *arena, const struct lang_ast *by_mod)
{
    uint64_t args = 0;
    plan_ref arg = 0, receiver = 0;
    struct lang_ast ast, root;
    if (gr_args(arena, by_mod, &args) != CN_OK || args != 1 || gr_arg(arena, by_mod, 0, &arg) != CN_OK) return false;
    if (gremlin_ast_get(arena, arg, &ast) != CN_OK || ast.kind != GREMLIN_AST_CALL || ast.op != GREMLIN_KW_UNFOLD)
        return false;
    if (gr_args(arena, &ast, &args) != CN_OK || args != 0) return false;
    if (ast.children != 0 && plan_list_get(arena, ast.children, 0, &receiver) != CN_OK) return false;
    if (receiver == 0) return true;
    return gremlin_ast_get(arena, receiver, &root) == CN_OK && root.op == GREMLIN_KW_ANON_TRAVERSAL_ROOT;
}

/* valueMap(): the registry row takes the token bits (1 ~id, 2 ~label) and the unfold bit before the keys. A leading
 * true or false is the tokens flag; with(WithOptions.tokens, ...) sets the bits. */
static cn_status lower_value_map(struct step_ctx *step)
{
    struct lower_ctx *ctx = step->ctx;
    struct lower_frame *frame = step->frame;
    struct lower_subs subs = {0};
    uint64_t args = arg_count(step);
    uint32_t tokens = 0, unfold = 0;
    plan_ref keys = 0, expr = 0;
    CN_TRY(gr_cur(ctx, frame, &expr));
    CN_TRY(plan_list_append(ctx->arena, &keys, expr));
    CN_TRY(plan_list_append(ctx->arena, &keys, 0));
    CN_TRY(plan_list_append(ctx->arena, &keys, 0));
    if (has_scope_local(step)) return gr_unsupported(ctx, &step->call);
    for (uint64_t i = 0; i < args; i++) {
        plan_ref arg = 0;
        struct lang_ast ast;
        CN_TRY(arg_of(step, i, &arg));
        if (i == 0) {
            CN_TRY(gremlin_ast_get(ctx->arena, arg, &ast));
            if (ast.op == GREMLIN_KW_TRUE || ast.op == GREMLIN_KW_FALSE) {
                if (ast.op == GREMLIN_KW_TRUE) tokens = 3;
                continue;
            }
        }
        CN_TRY(gr_value(step, arg, (uint32_t)i, &subs, &expr));
        CN_TRY(plan_list_append(ctx->arena, &keys, expr));
    }
    uint32_t withs = 0;
    CN_TRY(count_modulators(step, GREMLIN_KW_WITH, &withs));
    for (uint32_t w = 0; w < withs; w++) {
        plan_ref ref = 0;
        struct lang_ast with;
        bool found = false;
        CN_TRY(modulator(step, GREMLIN_KW_WITH, w, &ref, &with, &found));
        uint64_t with_args = 0;
        CN_TRY(gr_args(ctx->arena, &with, &with_args));
        plan_ref key = 0;
        uint16_t member = 0;
        if (with_args == 0 || gr_arg(ctx->arena, &with, 0, &key) != CN_OK) return gr_unsupported(ctx, &with);
        CN_TRY(gr_enum(ctx->arena, key, GREMLIN_ENUM_WITH_KEY, &member));
        if (member != GREMLIN_KW_TOKENS) return gr_unsupported(ctx, &with);
        if (with_args == 1) {
            tokens |= 3;
            continue;
        }
        plan_ref value = 0;
        CN_TRY(gr_arg(ctx->arena, &with, 1, &value));
        CN_TRY(gr_enum(ctx->arena, value, GREMLIN_ENUM_WITH_VALUE, &member));
        if (member == GREMLIN_KW_IDS)
            tokens |= 1;
        else if (member == GREMLIN_KW_LABELS)
            tokens |= 2;
        else if (member == GREMLIN_KW_TOKENS)
            tokens |= 3;
        else
            return gr_unsupported(ctx, &with);
    }
    uint32_t bys = 0;
    CN_TRY(count_modulators(step, GREMLIN_KW_BY, &bys));
    for (uint32_t b = 0; b < bys; b++) {
        plan_ref ref = 0;
        struct lang_ast by_mod;
        bool found = false;
        CN_TRY(modulator(step, GREMLIN_KW_BY, b, &ref, &by_mod, &found));
        if (!found || !is_bare_unfold(ctx->arena, &by_mod)) return gr_unsupported(ctx, &by_mod);
        unfold = 1;
    }
    BUILDING(step);
    plan_ref value = 0;
    CN_TRY(gr_int(ctx, tokens, &expr));
    CN_TRY(plan_list_set(ctx->arena, keys, 1, expr));
    CN_TRY(gr_int(ctx, unfold, &expr));
    CN_TRY(plan_list_set(ctx->arena, keys, 2, expr));
    CN_TRY(gr_call_list(ctx, &step->call, "valueMap", keys, &value));
    return gr_project(ctx, frame, value, &subs, CUR_VALUE);
}

static cn_status lower_values(struct step_ctx *step)
{
    return lower_function(step, nullptr, CUR_VALUE, true);
}

static cn_status lower_unfold(struct step_ctx *step)
{
    BUILDING(step);
    plan_ref cur = 0, list = 0;
    CN_TRY(gr_cur(step->ctx, step->frame, &cur));
    CN_TRY(call1(step, "path:elements", cur, &cur));
    CN_TRY(call1(step, "unfold", cur, &list));
    step->frame->row.unfold_source = listed_col(&step->frame->row);
    CN_TRY(gr_unwind(step->ctx, step->frame, list, nullptr));
    step->frame->row.unfold_result = step->frame->row.cur_col + 1;
    return CN_OK;
}

static cn_status lower_simple(struct step_ctx *step, uint16_t oper, const void *record, uint32_t bytes)
{
    BUILDING(step);
    return gr_node(step->ctx->arena, oper, step->frame->current, bytes, record, &step->frame->current);
}

/* The path or, with from() and to(), its part from the step that one labels to the step that the other labels, both
 * included. */
static cn_status path_segment(struct step_ctx *step, plan_ref *out)
{
    struct lower_ctx *ctx = step->ctx;
    struct plan_arena *arena = ctx->arena;
    const struct lower_row *row = &step->frame->row;
    static const uint16_t sides[2] = {GREMLIN_KW_FROM, GREMLIN_KW_TO};
    plan_ref bounds[3] = {0, 0, 0};
    CN_TRY(gr_path_expr(ctx, row, &bounds[0]));
    for (uint32_t k = 0; k < 2; k++) {
        plan_ref ref = 0, label = 0, name = 0;
        struct lang_ast mod;
        bool found = false;
        CN_TRY(modulator(step, sides[k], 0, &ref, &mod, &found));
        if (!found) continue;
        CN_TRY(gr_arg(arena, &mod, 0, &label));
        CN_TRY(gr_name_of(ctx, label, 0, &name));
        for (plan_ref item = row->tags; item != 0;) {
            struct lower_tag tag;
            CN_TRY(plan_arena_read(arena, item, &tag, sizeof tag));
            if (tag.position && gr_name_equal(ctx, tag.name, name)) {
                CN_TRY(gr_column(arena, tag.position - 1, &bounds[k + 1]));
                break;
            }
            item = tag.below;
        }
        if (!bounds[k + 1]) return unknown_label(step, label);
    }
    if (!bounds[1] && !bounds[2]) {
        *out = bounds[0];
        return CN_OK;
    }
    if (bounds[1]) {
        plan_ref one = 0;
        CN_TRY(gr_int(ctx, 1, &one));
        CN_TRY(gr_expr2(arena, PLAN_EXPR_ARITH, PLAN_ARITH_SUB, bounds[1], one, &bounds[1]));
    } else {
        CN_TRY(gr_int(ctx, 0, &bounds[1]));
    }
    if (!bounds[2]) CN_TRY(call1(step, "count:local", bounds[0], &bounds[2]));
    return gr_call_expr(ctx, &step->call, "range:local", bounds, 3, out);
}

/* A filter by a registry predicate over the current value or path: coin, simplePath, cyclicPath, timeLimit. */
static cn_status lower_test_function(struct step_ctx *step, const char *name, bool on_path)
{
    struct lower_ctx *ctx = step->ctx;
    struct lower_subs subs = {0};
    plan_ref args[4] = {0, 0, 0, 0};
    uint32_t argc = 1;
    if (on_path) {
        uint32_t bys = 0;
        CN_TRY(count_modulators(step, GREMLIN_KW_BY, &bys));
        CN_TRY(path_by(step, bys, &subs, &args[0]));
    } else {
        CN_TRY(gr_cur(ctx, step->frame, &args[0]));
    }
    if (arg_count(step) == 1) {
        plan_ref arg = 0;
        CN_TRY(arg_of(step, 0, &arg));
        CN_TRY(gr_value(step, arg, 0, &subs, &args[argc++]));
    }
    BUILDING(step);
    if (step->call.op == GREMLIN_KW_COIN) CN_TRY(seed_args(step, args, &argc));
    plan_ref test = 0;
    CN_TRY(gr_call_expr(ctx, &step->call, name, args, argc, &test));
    return gr_filter(ctx, step->frame, test, &subs);
}

static cn_status lower_mapping(struct step_ctx *step);

/* Spawn, navigation and filter steps; the rest go on to lower_mapping. */
static cn_status lower_navigation(struct step_ctx *step)
{
    struct lower_ctx *ctx = step->ctx;
    uint16_t keyword = step->call.op;
    switch (keyword) {
    case GREMLIN_KW_V:
    case GREMLIN_KW_E: return lower_scan(step);
    case GREMLIN_KW_INJECT: return lower_inject(step);
    case GREMLIN_KW_OUT: return lower_expand(step, PLAN_DIR_OUT, false, 0);
    case GREMLIN_KW_IN: return lower_expand(step, PLAN_DIR_IN, false, 0);
    case GREMLIN_KW_BOTH: return lower_expand(step, PLAN_DIR_BOTH, false, 0);
    case GREMLIN_KW_OUTE: return lower_expand(step, PLAN_DIR_OUT, true, 0);
    case GREMLIN_KW_INE: return lower_expand(step, PLAN_DIR_IN, true, 0);
    case GREMLIN_KW_BOTHE: return lower_expand(step, PLAN_DIR_BOTH, true, 0);
    case GREMLIN_KW_TO: {
        // to(direction, labels...) walks like out(), in() or both(); to(vertex) is an addE() modulator, not a step.
        plan_ref arg = 0;
        uint16_t member = 0;
        if (arg_count(step) == 0) return CN_OK;
        CN_TRY(arg_of(step, 0, &arg));
        CN_TRY(gr_enum(ctx->arena, arg, GREMLIN_ENUM_DIRECTION, &member));
        if (member == 0) return CN_OK;
        return lower_expand(step, direction_of(member), false, 1);
    }
    case GREMLIN_KW_TOE:
    case GREMLIN_KW_TOV: {
        plan_ref arg = 0;
        uint16_t member = 0;
        CN_TRY(arg_of(step, 0, &arg));
        CN_TRY(gr_enum(ctx->arena, arg, GREMLIN_ENUM_DIRECTION, &member));
        if (keyword == GREMLIN_KW_TOE) return lower_expand(step, direction_of(member), true, 1);
        return lower_edge_ends(step, direction_of(member), false);
    }
    case GREMLIN_KW_OUTV: return lower_edge_ends(step, PLAN_DIR_OUT, false);
    case GREMLIN_KW_INV: return lower_edge_ends(step, PLAN_DIR_IN, false);
    case GREMLIN_KW_BOTHV: return lower_edge_ends(step, PLAN_DIR_BOTH, false);
    case GREMLIN_KW_OTHERV: return lower_edge_ends(step, PLAN_DIR_BOTH, true);
    case GREMLIN_KW_HAS:
    case GREMLIN_KW_HASNOT: return lower_has(step);
    case GREMLIN_KW_HASLABEL: return lower_has_token(step, "label");
    case GREMLIN_KW_HASID: return lower_has_token(step, "id");
    case GREMLIN_KW_HASKEY: return lower_has_token(step, "key");
    case GREMLIN_KW_HASVALUE: return lower_has_token(step, "value");
    case GREMLIN_KW_IS: return lower_is(step);
    case GREMLIN_KW_FILTER:
    case GREMLIN_KW_NOT:
    case GREMLIN_KW_AND:
    case GREMLIN_KW_OR: return lower_exists_filter(step);
    case GREMLIN_KW_WHERE: {
        plan_ref arg = 0;
        CN_TRY(arg_of(step, 0, &arg));
        if (arg_count(step) == 1 && gr_is_traversal(ctx->arena, arg)) return lower_where_traversal(step);
        return lower_where_predicate(step);
    }
    case GREMLIN_KW_DEDUP: return lower_dedup(step);
    case GREMLIN_KW_LIMIT:
    case GREMLIN_KW_SKIP:
    case GREMLIN_KW_RANGE:
    case GREMLIN_KW_TAIL: return lower_limits(step);
    case GREMLIN_KW_ALL:
    case GREMLIN_KW_ANY: return lower_quantifier(step);
    case GREMLIN_KW_NONE:
        if (arg_count(step) == 1) return lower_quantifier(step);
        [[fallthrough]];
    case GREMLIN_KW_DISCARD: {
        BUILDING(step);
        plan_ref never = 0;
        CN_TRY(gr_bool(ctx, false, &never));
        return gr_filter(ctx, step->frame, never, nullptr);
    }
    case GREMLIN_KW_COIN: return lower_test_function(step, "coin", false);
    case GREMLIN_KW_TIMELIMIT: return lower_test_function(step, "timeLimit", false);
    case GREMLIN_KW_SIMPLEPATH: return lower_test_function(step, "simplePath", true);
    case GREMLIN_KW_CYCLICPATH: return lower_test_function(step, "cyclicPath", true);
    case GREMLIN_KW_SAMPLE:
        if (has_scope_local(step)) return lower_function(step, nullptr, CUR_VALUE, false);
        return lower_sample(step);
    default: return lower_mapping(step);
    }
}

/* Map, reduce, side-effect, branch and write steps. */
static cn_status lower_mapping(struct step_ctx *step)
{
    struct lower_ctx *ctx = step->ctx;
    uint16_t keyword = step->call.op;
    switch (keyword) {
    case GREMLIN_KW_CONSTANT: return lower_constant(step);
    case GREMLIN_KW_IDENTITY: return CN_OK;
    case GREMLIN_KW_VALUES: return lower_values(step);
    case GREMLIN_KW_PROPERTIES: return lower_function(step, "properties", CUR_VALUE, true);
    case GREMLIN_KW_UNFOLD: return lower_unfold(step);
    case GREMLIN_KW_PATH:
        CN_TRY(lower_path(step));
        if (!step->planning) step->frame->row.path_result = step->frame->row.cur_col + 1;
        return CN_OK;
    case GREMLIN_KW_SELECT: return lower_select(step);
    case GREMLIN_KW_PROJECT: return lower_project_step(step);
    case GREMLIN_KW_MATH: return lower_math(step);
    case GREMLIN_KW_LOOPS: {
        BUILDING(step);
        plan_ref value = 0;
        uint32_t col = step->frame->row.loops_col;
        if (arg_count(step) == 1) {
            plan_ref name = 0;
            CN_TRY(loop_tag_name(step, 0, &name));
            CN_TRY(gr_tag_find(ctx, &step->frame->row, name, &col));
        }
        if (col == PLAN_COL_NONE) {
            CN_TRY(gr_int(ctx, 0, &value));
        } else {
            CN_TRY(gr_column(ctx->arena, col, &value));
        }
        return gr_project(ctx, step->frame, value, nullptr, CUR_VALUE);
    }
    case GREMLIN_KW_SACK: return lower_sack(step);
    case GREMLIN_KW_FAIL: return lower_function(step, nullptr, CUR_VALUE, false);
    case GREMLIN_KW_FORMAT: return lower_format(step);
    case GREMLIN_KW_ORDER: return lower_order(step);
    case GREMLIN_KW_COUNT:
    case GREMLIN_KW_SUM:
    case GREMLIN_KW_MIN:
    case GREMLIN_KW_MAX:
    case GREMLIN_KW_MEAN:
    case GREMLIN_KW_FOLD: return lower_reduce(step);
    case GREMLIN_KW_GROUP:
    case GREMLIN_KW_GROUPCOUNT: return lower_group(step);
    case GREMLIN_KW_TREE: {
        if (arg_count(step) == 1) return lower_side_effect_step(step);
        uint32_t bys = 0;
        struct lower_subs subs = {0};
        plan_ref path = 0, item = 0, items = 0, paths = 0, tree = 0;
        CN_TRY(count_modulators(step, GREMLIN_KW_BY, &bys));
        CN_TRY(path_by(step, bys, &subs, &path));
        BUILDING(step);
        CN_TRY(gr_agg_item(ctx, &step->call, "fold", &path, 1, &item));
        CN_TRY(plan_list_append(ctx->arena, &items, item));
        CN_TRY(gr_aggregate(ctx, step->frame, 0, items, &subs));
        CN_TRY(gr_cur(ctx, step->frame, &paths));
        CN_TRY(call1(step, "tree", paths, &tree));
        CN_TRY(gr_project(ctx, step->frame, tree, nullptr, CUR_VALUE));
        step->frame->row.gtype = DECLARED_TREE;
        step->frame->row.gtype_col = step->frame->row.cur_col;
        return CN_OK;
    }
    case GREMLIN_KW_AGGREGATE:
    case GREMLIN_KW_SUBGRAPH: return lower_side_effect_step(step);
    case GREMLIN_KW_CAP: return lower_cap(step);
    case GREMLIN_KW_SIDEEFFECT: return lower_side_effect_traversal(step);
    case GREMLIN_KW_BARRIER: return lower_barrier(step);
    case GREMLIN_KW_PROFILE: return lower_simple(step, PLAN_OP_PROFILE, nullptr, 0);
    case GREMLIN_KW_UNION: return lower_union(step);
    case GREMLIN_KW_LOCAL:
    case GREMLIN_KW_FLATMAP:
    case GREMLIN_KW_MAP: return lower_per_traverser(step);
    case GREMLIN_KW_CHOOSE:
    case GREMLIN_KW_BRANCH:
    case GREMLIN_KW_COALESCE: return lower_choice(step);
    case GREMLIN_KW_OPTIONAL: return lower_optional(step);
    case GREMLIN_KW_REPEAT: return lower_repeat(step);
    case GREMLIN_KW_UNTIL:
    case GREMLIN_KW_EMIT:
    case GREMLIN_KW_TIMES: return pre_repeat(step);
    case GREMLIN_KW_MATCH: return lower_match(step);
    case GREMLIN_KW_AS: return lower_as(step);
    case GREMLIN_KW_ADDV:
    case GREMLIN_KW_ADDE: return lower_add(step);
    case GREMLIN_KW_PROPERTY: return lower_property(step);
    case GREMLIN_KW_DROP: return lower_drop(step);
    case GREMLIN_KW_MERGEV:
    case GREMLIN_KW_MERGEE: return lower_merge(step);
    case GREMLIN_KW_BY:
    case GREMLIN_KW_WITH:
    case GREMLIN_KW_FROM:
    case GREMLIN_KW_OPTION:
    case GREMLIN_KW_READ:
    case GREMLIN_KW_WRITE: return CN_OK;
    default: return gr_unsupported(ctx, &step->call);
    }
}

cn_status gr_step(struct step_ctx *step)
{
    struct lower_ctx *ctx = step->ctx;
    uint16_t keyword = step->call.op;
    uint32_t alt = step->call.flags >> GREMLIN_ALT_SHIFT;
    uint8_t family = alt != 0 ? gremlin_alts[alt - 1].family : 0;
    if (family == GREMLIN_FAMILY_SOURCE) return lower_source(step);
    if (needs_computer(keyword))
        return gr_refuse(ctx, CN_ERR_UNSUPPORTED, &step->call,
                         "%s() needs a GraphComputer, which Constellation does not run");
    if (keyword == GREMLIN_KW_IO)
        return gr_refuse(ctx, CN_ERR_NOT_ALLOWED, &step->call,
                         "%s() reads and writes files, which the host has not granted");
    if (keyword == GREMLIN_KW_CALL) return lower_call(step);
    if (keyword == GREMLIN_KW_TX || keyword == GREMLIN_KW_TOSTRING)
        return gr_refuse(ctx, CN_ERR_UNSUPPORTED, &step->call,
                         "%s() does not return traversal results and is not supported");
    if (keyword == GREMLIN_KW_VALUEMAP) return lower_value_map(step);
    if (is_function_step(keyword)) {
        uint8_t kind = keyword == GREMLIN_KW_ELEMENT ? CUR_NODE : CUR_VALUE;
        CN_TRY(lower_function(step, keyword == GREMLIN_KW_VALUE ? "value" : nullptr, kind, false));
        if (keyword == GREMLIN_KW_ASNUMBER && arg_count(step) == 1 && !step->planning) {
            plan_ref arg = 0;
            uint16_t gtype = 0;
            CN_TRY(arg_of(step, 0, &arg));
            CN_TRY(gr_enum(ctx->arena, arg, GREMLIN_ENUM_GTYPE, &gtype));
            step->frame->row.gtype = gr_declared_gtype(gtype);
            step->frame->row.gtype_col = step->frame->row.cur_col;
        }
        return CN_OK;
    }
    return lower_navigation(step);
}

/* The terminal method: next() and next(n) limit the rows, hasNext() tests for one, and toSet() drops duplicates. */
cn_status gr_terminal(struct lower_ctx *ctx, struct lower_frame *frame, const struct lang_ast *call)
{
    struct plan_arena *arena = ctx->arena;
    uint64_t args = 0;
    CN_TRY(gr_args(arena, call, &args));
    if (frame->current == 0) return CN_OK;
    switch (call->op) {
    case GREMLIN_KW_TOLIST:
    case GREMLIN_KW_TOBULKSET:
    case GREMLIN_KW_ITERATE: return CN_OK;
    case GREMLIN_KW_NEXT:
    case GREMLIN_KW_TRYNEXT: {
        int64_t n = 1;
        if (args == 1) {
            plan_ref arg = 0;
            bool is_integer = false;
            CN_TRY(gr_arg(arena, call, 0, &arg));
            CN_TRY(gr_integer(ctx, arg, &n, &is_integer));
        }
        struct plan_limit record = {0};
        CN_TRY(gr_int(ctx, n, &record.limit));
        return gr_node(arena, PLAN_OP_LIMIT, frame->current, sizeof record, &record, &frame->current);
    }
    case GREMLIN_KW_HASNEXT: {
        plan_ref one = 0, exists = 0;
        CN_TRY(gr_int(ctx, 1, &one));
        struct plan_limit limit = {.limit = one};
        plan_ref inner = 0;
        CN_TRY(gr_node(arena, PLAN_OP_LIMIT, frame->current, sizeof limit, &limit, &inner));
        struct plan_values single = {.n_rows = 1};
        plan_ref row = 0;
        CN_TRY(plan_list_append(arena, &single.rows, row));
        CN_TRY(gr_node(arena, PLAN_OP_VALUES, 0, sizeof single, &single, &frame->current));
        struct lower_subs subs = {0};
        CN_TRY(gr_sub(arena, &subs, inner, PLAN_SUBQUERY_EXISTS, &exists));
        frame->row =
            (struct lower_row){.path_col = PLAN_COL_NONE, .sack_col = PLAN_COL_NONE, .loops_col = PLAN_COL_NONE};
        return gr_project(ctx, frame, exists, &subs, CUR_VALUE);
    }
    case GREMLIN_KW_TOSET: {
        plan_ref column = 0;
        struct plan_distinct record = {0};
        CN_TRY(gr_cur(ctx, frame, &column));
        CN_TRY(plan_list_append(arena, &record.keys, column));
        return gr_node(arena, PLAN_OP_DISTINCT, frame->current, sizeof record, &record, &frame->current);
    }
    case GREMLIN_KW_EXPLAIN: return gr_node(arena, PLAN_OP_EXPLAIN, frame->current, 0, nullptr, &frame->current);
    default: return CN_ERR_INTERNAL;
    }
}
