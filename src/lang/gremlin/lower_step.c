/* Gremlin steps into plan operators. Each step runs twice: a planning pass that only asks for its nested traversals
 * (gr_child), then a building pass that finds them lowered and builds its operators. A step that needs no nested
 * traversal builds in the second pass all the same. Steps whose meaning is a value function or an aggregate bind a
 * registry entry named after the step (gr_func_id). */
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
    case GREMLIN_KW_FROM:
    case GREMLIN_KW_TO: return true;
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

/* The n-th modulator of keyword after the step; false when there is none. */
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

/* The value of T.id, T.label, T.key or T.value of subject. */
static cn_status token_value(struct step_ctx *step, uint16_t member, plan_ref subject, plan_ref *out)
{
    const char *name = member == GREMLIN_KW_ID      ? "id"
                       : member == GREMLIN_KW_LABEL ? "label"
                       : member == GREMLIN_KW_KEY   ? "key"
                                                    : "value";
    return call1(step, name, subject, out);
}

/* by() modulators */

enum by_kind : uint8_t { BY_IDENTITY = 1, BY_KEY, BY_TOKEN, BY_COLUMN, BY_TRAVERSAL };

/* The value a by() modulator gives for the subject column, and its order. role tells its nested traversal apart. */
static cn_status by_value(struct step_ctx *step, const struct lang_ast *by_mod, uint32_t role, uint32_t subject_col,
                          struct lower_subs *subs, plan_ref *out, bool *descending, bool *shuffle)
{
    struct lower_ctx *ctx = step->ctx;
    struct plan_arena *arena = ctx->arena;
    *descending = false;
    if (shuffle != nullptr) *shuffle = false;
    plan_ref subject = 0;
    CN_TRY(gr_column(arena, subject_col, &subject));
    *out = subject;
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
            continue;
        }
        CN_TRY(gr_enum(arena, arg, GREMLIN_ENUM_COLUMN, &member));
        if (member != 0) {
            CN_TRY(call1(step, member == GREMLIN_KW_KEYS ? "select:keys" : "select:values", subject, out));
            continue;
        }
        if (gr_is_traversal(arena, arg)) {
            struct lower_request request = gr_request_of(arg, role, HAND_SUB);
            request.start_col = subject_col;
            plan_ref plan = 0;
            CN_TRY(gr_child(step, &request, &plan));
            if (!step->planning) CN_TRY(gr_sub(arena, subs, plan, PLAN_SUBQUERY_VALUE, out));
            continue;
        }
        bool is_string = false;
        plan_ref name = 0;
        CN_TRY(gr_string_name(ctx, arg, FMT_NAME_PROPERTY, &is_string, &name));
        if (is_string) {
            CN_TRY(prop_of(ctx, subject, name, out));
            continue;
        }
        return gr_unsupported(ctx, by_mod);
    }
    return CN_OK;
}

/* The i-th by() modulator, round robin over count of them, or null when there are none. */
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

/* V(ids...) and E(ids...): a Scan, or per traverser in the middle of a traversal. */
static cn_status lower_scan(struct step_ctx *step)
{
    struct lower_ctx *ctx = step->ctx;
    struct lower_frame *frame = step->frame;
    struct lower_subs subs = {0};
    plan_ref ids = 0;
    uint64_t args = arg_count(step);
    if (args > 0) {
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
        struct plan_join join = {.mark_col = PLAN_COL_NONE};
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
    if (frame->current == 0) {
        frame->current = values;
        frame->row.n_cols = 1;
        CN_TRY(gr_set_current(ctx, frame, 0, CUR_VALUE));
        return spawned(step);
    }
    // In the middle of a traversal the injected values come first, then the traversers; the row restarts.
    plan_ref items = 0, cur = 0;
    CN_TRY(gr_cur(ctx, frame, &cur));
    CN_TRY(plan_list_append(ctx->arena, &items, cur));
    struct plan_project narrow = {.items = items};
    CN_TRY(gr_node(ctx->arena, PLAN_OP_PROJECT, frame->current, sizeof narrow, &narrow, &frame->current));
    plan_ref both = 0;
    CN_TRY(plan_node_new(ctx->arena, PLAN_OP_UNION, &both));
    CN_TRY(plan_node_child_add(ctx->arena, both, values));
    CN_TRY(plan_node_child_add(ctx->arena, both, frame->current));
    CN_TRY(gr_node_flags(ctx->arena, both, PLAN_NODE_ORDERED_BRANCHES, 0));
    frame->current = both;
    struct lower_row row = {.n_cols = 1,
                            .path_col = PLAN_COL_NONE,
                            .sack_col = PLAN_COL_NONE,
                            .loops_col = PLAN_COL_NONE,
                            .track_path = frame->row.track_path};
    frame->row = row;
    return gr_set_current(ctx, frame, 0, CUR_VALUE);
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
                                 .graph = ctx->graph};
    uint64_t args = arg_count(step);
    for (uint64_t i = first_label; i < args; i++) {
        plan_ref arg = 0, name = 0, label = 0;
        CN_TRY(arg_of(step, i, &arg));
        CN_TRY(gr_name_of(ctx, arg, FMT_NAME_RTYPE, &name));
        CN_TRY(gr_expr(ctx->arena, PLAN_EXPR_LABEL, 0, PLAN_ID_ANY, name, &label));
        if (record.types == 0) {
            record.types = label;
            continue;
        }
        CN_TRY(gr_expr2(ctx->arena, PLAN_EXPR_OR, 0, record.types, label, &record.types));
    }
    CN_TRY(gr_node(ctx->arena, PLAN_OP_EXPAND, frame->current, sizeof record, &record, &frame->current));
    frame->row.n_cols += 2;
    return gr_set_current(ctx, frame, to_edge ? record.rel_col : record.to_col, to_edge ? CUR_RELATIONSHIP : CUR_NODE);
}

static uint8_t direction_of(uint16_t member)
{
    if (member == GREMLIN_KW_IN || member == GREMLIN_KW_INU) return PLAN_DIR_IN;
    if (member == GREMLIN_KW_BOTH || member == GREMLIN_KW_BOTHU) return PLAN_DIR_BOTH;
    return PLAN_DIR_OUT;
}

/* outV(), inV(), bothV(), otherV() and toV(direction): an edge's end nodes. */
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

/* One label name, ORed into any: the element has that label or one of the others. */
static cn_status label_any(struct step_ctx *step, plan_ref arg, plan_ref *any)
{
    struct lower_ctx *ctx = step->ctx;
    struct lower_frame *frame = step->frame;
    plan_ref name = 0, label = 0;
    CN_TRY(gr_name_of(ctx, arg, frame->row.cur_kind == CUR_RELATIONSHIP ? FMT_NAME_RTYPE : FMT_NAME_LABEL, &name));
    CN_TRY(gr_expr(ctx->arena, PLAN_EXPR_LABEL, 0, PLAN_ID_ANY, name, &label));
    if (*any == 0) {
        *any = label;
        return CN_OK;
    }
    return gr_expr2(ctx->arena, PLAN_EXPR_OR, 0, *any, label, any);
}

/* A label test on a set of labels: a name or P.eq / P.within pass an element with one of the names as a label, P.neq /
 * P.without pass one with none of them. Other predicates leave found false and compare the joined label text. */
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

/* has() in its forms: key, key and value or predicate or traversal, label key and value, T and value. A property
 * test also needs the property to exist: a missing value never passes a predicate. */
static cn_status lower_has(struct step_ctx *step)
{
    struct lower_ctx *ctx = step->ctx;
    struct plan_arena *arena = ctx->arena;
    struct lower_frame *frame = step->frame;
    uint64_t args = arg_count(step);
    struct lower_subs subs = {0};
    plan_ref first = 0, cur = 0, subject = 0, test = 0, label_test = 0;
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
            plan_ref name = 0, label = 0, column = 0;
            CN_TRY(gr_name_of(ctx, first, frame->row.cur_kind == CUR_RELATIONSHIP ? FMT_NAME_RTYPE : FMT_NAME_LABEL,
                              &name));
            CN_TRY(gr_expr(arena, PLAN_EXPR_LABEL, 0, PLAN_ID_ANY, name, &label));
            CN_TRY(gr_cur(ctx, frame, &column));
            CN_TRY(gr_expr2(arena, PLAN_EXPR_HAS_LABELS, 0, column, label, &label_test));
            CN_TRY(arg_of(step, 1, &key));
            value_index = 2;
        }
        plan_ref name = 0;
        CN_TRY(gr_name_of(ctx, key, FMT_NAME_PROPERTY, &name));
        CN_TRY(prop_of(ctx, cur, name, &subject));
    }
    if (args == 1) {
        bool negate = step->call.op == GREMLIN_KW_HASNOT;
        CN_TRY(gr_expr2(arena, PLAN_EXPR_IS_NULL, negate ? 0 : 1, subject, 0, &test));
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
            CN_TRY(gr_predicate(step, subject, pred_arg, &subs, &test));
        }
    }
    if (member == 0 && args > 1) {
        plan_ref present = 0;
        CN_TRY(gr_expr2(arena, PLAN_EXPR_IS_NULL, 1, subject, 0, &present));
        CN_TRY(gr_expr2(arena, PLAN_EXPR_AND, 0, present, test, &test));
    }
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
    CN_TRY(call1(step, function, cur, &subject));
    if (args == 1 && gr_slot(&step->call, 0) == GREMLIN_SLOT_TRAVERSAL_PREDICATE) {
        CN_TRY(gr_predicate(step, subject, first, &subs, &test));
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
        CN_TRY(gr_expr2(arena, PLAN_EXPR_HAS_LABELS, 0, column, labels, &test));
    } else {
        plan_ref list = 0;
        CN_TRY(gr_expr(arena, PLAN_EXPR_LIST, 0, 0, 0, &list));
        for (uint64_t i = 0; i < args; i++) {
            plan_ref arg = 0, value = 0;
            CN_TRY(arg_of(step, i, &arg));
            CN_TRY(gr_value(step, arg, (uint32_t)i, &subs, &value));
            CN_TRY(gr_expr_child(arena, list, value));
        }
        CN_TRY(gr_expr2(arena, PLAN_EXPR_IN, 0, subject, list, &test));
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

/* filter(t), not(t), and(t...), or(t...), where(t): existence of the nested traversals' results. */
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
        // The i earlier tests' mark columns come before this one's row.
        request.extra_cols = (uint8_t)i;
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

/* The column of a label: an as() tag, else nothing. */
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

/* where(P) and where(label, P): the current value or a label's value against the labels P names, after by(). */
static cn_status lower_where_predicate(struct step_ctx *step)
{
    struct lower_ctx *ctx = step->ctx;
    struct plan_arena *arena = ctx->arena;
    struct lower_frame *frame = step->frame;
    uint64_t args = arg_count(step);
    struct lower_subs subs = {0};
    uint32_t left_col = frame->row.cur_col;
    plan_ref pred = 0;
    if (args == 2) {
        plan_ref label = 0;
        CN_TRY(arg_of(step, 0, &label));
        CN_TRY(label_col(step, label, &left_col));
        if (left_col == PLAN_COL_NONE) return unknown_label(step, label);
        CN_TRY(arg_of(step, 1, &pred));
    } else {
        CN_TRY(arg_of(step, 0, &pred));
    }
    struct lang_ast pred_ast, by_ast;
    const struct lang_ast *by_mod = nullptr;
    CN_TRY(gremlin_ast_get(arena, pred, &pred_ast));
    plan_ref left = 0, right = 0, test = 0;
    bool descending = false;
    CN_TRY(by_at(step, 0, &by_ast, &by_mod));
    CN_TRY(by_value(step, by_mod, ROLE_BY, left_col, &subs, &left, &descending, nullptr));
    // The predicate's argument names a label: P.eq('a'), P.within('a', 'b') compare with those labels' values.
    if (pred_ast.kind != GREMLIN_AST_CALL || (pred_ast.flags & GREMLIN_CALL_PARENS) == 0)
        return gr_unsupported(ctx, &step->call);
    uint64_t pred_args = 0;
    CN_TRY(gr_args(arena, &pred_ast, &pred_args));
    plan_ref list = 0;
    CN_TRY(gr_expr(arena, PLAN_EXPR_LIST, 0, 0, 0, &list));
    for (uint64_t i = 0; i < pred_args; i++) {
        plan_ref label = 0, value = 0;
        uint32_t col = PLAN_COL_NONE;
        CN_TRY(gr_arg(arena, &pred_ast, i, &label));
        CN_TRY(label_col(step, label, &col));
        if (col == PLAN_COL_NONE) return unknown_label(step, label);
        CN_TRY(by_at(step, 1, &by_ast, &by_mod));
        CN_TRY(by_value(step, by_mod, ROLE_BY + 1 + (uint32_t)i, col, &subs, &value, &descending, nullptr));
        CN_TRY(gr_expr_child(arena, list, value));
        if (right == 0) right = value;
    }
    BUILDING(step);
    uint8_t cmp = 0;
    switch (pred_ast.op) {
    case GREMLIN_KW_EQ: cmp = PLAN_CMP_EQ; break;
    case GREMLIN_KW_NEQ: cmp = PLAN_CMP_NE; break;
    case GREMLIN_KW_LT: cmp = PLAN_CMP_LT; break;
    case GREMLIN_KW_LTE: cmp = PLAN_CMP_LE; break;
    case GREMLIN_KW_GT: cmp = PLAN_CMP_GT; break;
    case GREMLIN_KW_GTE: cmp = PLAN_CMP_GE; break;
    default: break;
    }
    if (cmp != 0 && right != 0) {
        CN_TRY(gr_expr2(arena, PLAN_EXPR_COMPARE, cmp, left, right, &test));
    } else if (pred_ast.op == GREMLIN_KW_WITHIN || pred_ast.op == GREMLIN_KW_WITHOUT) {
        CN_TRY(gr_expr2(arena, PLAN_EXPR_IN, 0, left, list, &test));
        if (pred_ast.op == GREMLIN_KW_WITHOUT) CN_TRY(gr_expr2(arena, PLAN_EXPR_NOT, 0, test, 0, &test));
    } else {
        return gr_unsupported(ctx, &step->call);
    }
    return gr_filter(ctx, frame, test, &subs);
}

/* where(t): a traversal that may start at as('a') (from that label) and end at as('b') (equal to that label). */
static cn_status lower_where_traversal(struct step_ctx *step)
{
    struct lower_ctx *ctx = step->ctx;
    struct plan_arena *arena = ctx->arena;
    plan_ref arg = 0, list = 0, first_ref = 0, last_ref = 0;
    CN_TRY(arg_of(step, 0, &arg));
    uint64_t from = 0, end = 0;
    CN_TRY(gr_chain(arena, arg, &list, &from, &end));
    struct lower_request request = gr_request_of(arg, 0, HAND_SUB);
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
    if (last.op == GREMLIN_KW_AS && end - from > 1) {
        plan_ref label = 0;
        CN_TRY(gr_arg(arena, &last, 0, &label));
        CN_TRY(label_col(step, label, &request.end_eq_col));
        if (request.end_eq_col != PLAN_COL_NONE) request.trim = 1;
    }
    plan_ref plan = 0, test = 0;
    CN_TRY(gr_child(step, &request, &plan));
    BUILDING(step);
    struct lower_subs subs = {0};
    CN_TRY(gr_sub(arena, &subs, plan, PLAN_SUBQUERY_EXISTS, &test));
    return gr_filter(ctx, step->frame, test, &subs);
}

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
    if (args == 0) {
        plan_ref key = 0;
        CN_TRY(by_value(step, by_mod, ROLE_BY, frame->row.cur_col, &subs, &key, &descending, nullptr));
        CN_TRY(plan_list_append(ctx->arena, &record.keys, key));
    }
    for (uint64_t i = 0; i < args; i++) {
        plan_ref label = 0, key = 0;
        uint32_t col = PLAN_COL_NONE;
        CN_TRY(arg_of(step, i, &label));
        CN_TRY(label_col(step, label, &col));
        if (col == PLAN_COL_NONE) return unknown_label(step, label);
        CN_TRY(by_value(step, by_mod, ROLE_BY + (uint32_t)i, col, &subs, &key, &descending, nullptr));
        CN_TRY(plan_list_append(ctx->arena, &record.keys, key));
    }
    BUILDING(step);
    CN_TRY(gr_place(ctx, &frame->current, &frame->row.n_cols, &subs));
    return gr_node(ctx->arena, PLAN_OP_DISTINCT, frame->current, sizeof record, &record, &frame->current);
}

/* limit, skip, range and tail; Scope.local applies them to the current list. */
static cn_status lower_limits(struct step_ctx *step)
{
    struct lower_ctx *ctx = step->ctx;
    struct lower_frame *frame = step->frame;
    bool local = has_scope_local(step);
    uint64_t first = local ? 1 : 0, args = arg_count(step);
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
        // tail(n): the last n traversers, collected then unrolled.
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
    CN_TRY(gr_expr2(arena, PLAN_EXPR_QUANTIFIER, oper, cur, test, &quant));
    return gr_filter(ctx, step->frame, quant, &subs);
}

/* Value functions: a registry entry named after the step over the current value and the step's arguments. */
static cn_status lower_function(struct step_ctx *step, const char *name_override, uint8_t kind, bool flat)
{
    struct lower_ctx *ctx = step->ctx;
    struct lower_frame *frame = step->frame;
    bool local = has_scope_local(step);
    uint64_t args = arg_count(step), first = local ? 1 : 0;
    struct lower_subs subs = {0};
    plan_ref call_args[16] = {0};
    if (args - first + 1 > 16) return gr_unsupported(ctx, &step->call);
    uint32_t argc = 0;
    CN_TRY(gr_cur(ctx, frame, &call_args[argc++]));
    for (uint64_t i = first; i < args; i++) {
        plan_ref arg = 0;
        CN_TRY(arg_of(step, i, &arg));
        CN_TRY(gr_value(step, arg, (uint32_t)i, &subs, &call_args[argc++]));
    }
    // with() modulators pass their key and value: valueMap().with(WithOptions.tokens).
    uint32_t withs = 0;
    CN_TRY(count_modulators(step, GREMLIN_KW_WITH, &withs));
    for (uint32_t with_index = 0; with_index < withs && argc + 2 <= 16; with_index++) {
        plan_ref ref = 0;
        struct lang_ast with;
        bool found = false;
        CN_TRY(modulator(step, GREMLIN_KW_WITH, with_index, &ref, &with, &found));
        uint64_t with_args = 0;
        CN_TRY(gr_args(ctx->arena, &with, &with_args));
        for (uint64_t i = 0; i < with_args && i < 2; i++) {
            plan_ref arg = 0;
            CN_TRY(gr_arg(ctx->arena, &with, i, &arg));
            CN_TRY(gr_value(step, arg, ROLE_OPTION + with_index * 2 + (uint32_t)i, &subs, &call_args[argc++]));
        }
    }
    BUILDING(step);
    char name[40];
    if (name_override != nullptr) {
        (void)snprintf(name, sizeof name, "%s", name_override);
    } else {
        CN_TRY(step_name(step, name, 32));
        if (local) memcpy(name + strlen(name), ":local", sizeof ":local");
    }
    plan_ref value = 0;
    CN_TRY(gr_call_expr(ctx, &step->call, name, call_args, argc, &value));
    if (flat) {
        CN_TRY(gr_unwind(ctx, frame, value, &subs));
        frame->row.cur_kind = kind;
        return CN_OK;
    }
    return gr_project(ctx, frame, value, &subs, kind);
}

/* count, sum, min, max, mean, fold: an Aggregate, or with Scope.local a function of the current list. */
static cn_status lower_reduce(struct step_ctx *step)
{
    struct lower_ctx *ctx = step->ctx;
    struct lower_frame *frame = step->frame;
    if (has_scope_local(step)) return lower_function(step, nullptr, CUR_VALUE, false);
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
    plan_ref item = 0, items = 0;
    CN_TRY(gr_agg_item(ctx, &step->call, name, args, argc, &item));
    CN_TRY(plan_list_append(ctx->arena, &items, item));
    return gr_aggregate(ctx, frame, 0, items, &subs);
}

/* group() and groupCount(): per key the reduction of its values, then one map of key to reduction. */
static cn_status lower_group(struct step_ctx *step)
{
    struct lower_ctx *ctx = step->ctx;
    struct plan_arena *arena = ctx->arena;
    struct lower_frame *frame = step->frame;
    bool count = step->call.op == GREMLIN_KW_GROUPCOUNT;
    struct lower_subs key_subs = {0};
    struct lang_ast key_ast, value_ast;
    const struct lang_ast *key_by = nullptr, *value_by = nullptr;
    plan_ref key = 0, value = 0, value_arg = 0;
    bool descending = false;
    uint32_t bys = 0;
    CN_TRY(count_modulators(step, GREMLIN_KW_BY, &bys));
    if (bys > 0) CN_TRY(by_at(step, 0, &key_ast, &key_by));
    if (bys > 1 && !count) CN_TRY(by_at(step, 1, &value_ast, &value_by));
    CN_TRY(by_value(step, key_by, ROLE_BY, frame->row.cur_col, &key_subs, &key, &descending, nullptr));
    // The value modulator: a traversal ending in a reducing step reduces each group with that step.
    const char *reducer = count ? "count" : "fold";
    uint64_t trim = 0;
    if (value_by != nullptr) {
        uint64_t value_args = 0;
        CN_TRY(gr_args(arena, value_by, &value_args));
        if (value_args == 1) CN_TRY(gr_arg(arena, value_by, 0, &value_arg));
        if (value_arg != 0 && gr_is_traversal(arena, value_arg)) {
            plan_ref list = 0, last_ref = 0;
            uint64_t from = 0, end = 0;
            struct lang_ast last;
            CN_TRY(gr_chain(arena, value_arg, &list, &from, &end));
            CN_TRY(plan_list_get(arena, list, end - 1, &last_ref));
            CN_TRY(gremlin_ast_get(arena, last_ref, &last));
            uint64_t last_args = 0;
            CN_TRY(gr_args(arena, &last, &last_args));
            static const struct {
                uint16_t keyword;
                const char *name;
            } reducers[] = {{GREMLIN_KW_COUNT, "count"}, {GREMLIN_KW_SUM, "sum"},   {GREMLIN_KW_MIN, "min"},
                            {GREMLIN_KW_MAX, "max"},     {GREMLIN_KW_MEAN, "mean"}, {GREMLIN_KW_FOLD, "fold"}};
            for (size_t i = 0; i < sizeof reducers / sizeof reducers[0]; i++)
                if (last.op == reducers[i].keyword && last_args == 0) {
                    reducer = reducers[i].name;
                    trim = 1;
                }
            if (trim == 1 && end - from == 1) {
                // by(count()) reduces the elements themselves.
                value_arg = 0;
                value_by = nullptr;
            }
        }
    }
    plan_ref value_plan = 0;
    if (value_arg != 0 && gr_is_traversal(arena, value_arg)) {
        struct lower_request request = gr_request_of(value_arg, ROLE_BY + 1, HAND_BRANCH);
        request.trim = trim;
        CN_TRY(gr_child(step, &request, &value_plan));
    }
    BUILDING(step);
    // Keys first, as a column, so the value traversal's rows keep them.
    uint32_t element_col = frame->row.cur_col;
    uint8_t element_kind = frame->row.cur_kind;
    CN_TRY(gr_project(ctx, frame, key, &key_subs, CUR_VALUE));
    uint32_t key_col = frame->row.cur_col;
    plan_ref cur_value = 0;
    if (value_plan != 0) {
        // The value traversal starts from the element, not from its key.
        frame->row.cur_col = element_col;
        frame->row.cur_kind = element_kind;
        CN_TRY(gr_apply(ctx, frame, value_plan, PLAN_JOIN_INNER));
        CN_TRY(gr_cur(ctx, frame, &cur_value));
    } else if (value_by != nullptr) {
        struct lower_subs value_subs = {0};
        CN_TRY(by_value(step, value_by, ROLE_BY + 1, element_col, &value_subs, &value, &descending, nullptr));
        CN_TRY(gr_place(ctx, &frame->current, &frame->row.n_cols, &value_subs));
        cur_value = value;
    } else {
        CN_TRY(gr_column(arena, element_col, &cur_value));
    }
    plan_ref keys = 0, items = 0, item = 0, key_column = 0;
    CN_TRY(gr_column(arena, key_col, &key_column));
    CN_TRY(plan_list_append(arena, &keys, key_column));
    CN_TRY(gr_agg_item(ctx, &step->call, reducer, &cur_value, 1, &item));
    CN_TRY(plan_list_append(arena, &items, item));
    uint64_t args = arg_count(step);
    if (args == 1) {
        // group('x') and groupCount('x') fill a side-effect collection and let traversers pass.
        plan_ref arg = 0, name = 0, pair = 0;
        CN_TRY(arg_of(step, 0, &arg));
        CN_TRY(gr_name_of(ctx, arg, 0, &name));
        CN_TRY(gr_expr2(arena, PLAN_EXPR_LIST, 0, key_column, cur_value, &pair));
        struct plan_side_effect record = {.name = name, .expr = pair};
        CN_TRY(gr_node(arena, PLAN_OP_SIDE_EFFECT, frame->current, sizeof record, &record, &frame->current));
        struct lower_effect effect = {.below = frame->effects, .name = name};
        (void)snprintf(effect.kind, sizeof effect.kind, "%s", count ? "groupCount" : "group");
        return gr_new(arena, &effect, sizeof effect, &frame->effects);
    }
    CN_TRY(gr_aggregate(ctx, frame, keys, items, nullptr));
    plan_ref pair_args[2] = {0, 0}, map_item = 0, map_items = 0;
    CN_TRY(gr_column(arena, 0, &pair_args[0]));
    CN_TRY(gr_column(arena, 1, &pair_args[1]));
    CN_TRY(gr_agg_item(ctx, &step->call, "group", pair_args, 2, &map_item));
    CN_TRY(plan_list_append(arena, &map_items, map_item));
    return gr_aggregate(ctx, frame, 0, map_items, nullptr);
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
        plan_ref args[9] = {0};
        uint32_t argc = 1;
        CN_TRY(gr_cur(ctx, frame, &args[0]));
        for (uint32_t i = 0; i < bys && argc + 1 < 9; i++) {
            plan_ref ref = 0, arg = 0;
            struct lang_ast by_mod;
            bool found = false;
            CN_TRY(modulator(step, GREMLIN_KW_BY, i, &ref, &by_mod, &found));
            uint64_t by_args = 0;
            CN_TRY(gr_args(ctx->arena, &by_mod, &by_args));
            for (uint64_t j = 0; j < by_args && argc < 9; j++) {
                CN_TRY(gr_arg(ctx->arena, &by_mod, j, &arg));
                if (gr_is_traversal(ctx->arena, arg)) return gr_unsupported(ctx, &by_mod);
                CN_TRY(gr_value(step, arg, ROLE_BY + i, &subs, &args[argc++]));
            }
        }
        BUILDING(step);
        plan_ref value = 0;
        CN_TRY(gr_call_expr(ctx, &step->call, "order:local", args, argc, &value));
        return gr_project(ctx, frame, value, &subs, CUR_VALUE);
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
        if (shuffle) {
            plan_ref none = 0;
            CN_TRY(gr_call_expr(ctx, &step->call, "rand", &none, 0, &shuffle_key));
            expr = shuffle_key;
        }
        struct plan_sort_key key = {.expr = expr, .descending = descending};
        plan_ref key_ref = 0;
        CN_TRY(gr_new(ctx->arena, &key, sizeof key, &key_ref));
        CN_TRY(plan_list_append(ctx->arena, &record.keys, key_ref));
    }
    BUILDING(step);
    CN_TRY(gr_place(ctx, &frame->current, &frame->row.n_cols, &subs));
    return gr_node(ctx->arena, PLAN_OP_SORT, frame->current, sizeof record, &record, &frame->current);
}

/* path(): the path list, its elements through by() modulators round robin. */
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
        CN_TRY(gr_path_expr(ctx, &frame->row, &path));
        CN_TRY(gr_project(ctx, frame, path, nullptr, CUR_VALUE));
        return CN_OK;
    }
    if (frame->row.path_col != PLAN_COL_NONE) {
        // A path that crossed a nested traversal is one list value: by() runs over its elements in the registry.
        plan_ref args[9] = {0};
        uint32_t argc = 0;
        CN_TRY(gr_path_expr(ctx, &frame->row, &args[argc++]));
        for (uint32_t i = 0; i < bys && argc < 9; i++) {
            plan_ref ref = 0, arg = 0;
            struct lang_ast by_mod;
            bool found = false;
            CN_TRY(modulator(step, GREMLIN_KW_BY, i, &ref, &by_mod, &found));
            uint64_t by_args = 0;
            CN_TRY(gr_args(arena, &by_mod, &by_args));
            if (by_args != 1) {
                CN_TRY(gr_cstring(ctx, "", &args[argc++]));
                continue;
            }
            CN_TRY(gr_arg(arena, &by_mod, 0, &arg));
            if (gr_is_traversal(arena, arg)) return gr_unsupported(ctx, &by_mod);
            CN_TRY(gr_value(step, arg, ROLE_BY + i, &subs, &args[argc++]));
        }
        BUILDING(step);
        CN_TRY(gr_call_expr(ctx, &step->call, "path:by", args, argc, &path));
        return gr_project(ctx, frame, path, &subs, CUR_VALUE);
    }
    plan_ref reversed = 0;
    uint64_t n = 0;
    for (plan_ref ref = frame->row.path_cols; ref != 0; n++) {
        struct lower_step_col col;
        CN_TRY(gr_read(arena, ref, &col, sizeof col));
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
        CN_TRY(gr_expr_child(arena, path, item));
    }
    BUILDING(step);
    return gr_project(ctx, frame, path, &subs, CUR_VALUE);
}

/* The value of select's key: a tag, a side-effect collection, or the current map's entry. */
static cn_status select_key(struct step_ctx *step, plan_ref arg, struct lower_subs *subs, uint32_t *col, plan_ref *out)
{
    struct lower_ctx *ctx = step->ctx;
    CN_TRY(label_col(step, arg, col));
    if (*col != PLAN_COL_NONE) return gr_column(ctx->arena, *col, out);
    plan_ref name = 0;
    CN_TRY(gr_name_of(ctx, arg, 0, &name));
    for (plan_ref ref = step->frame->effects; ref != 0;) {
        struct lower_effect effect;
        CN_TRY(gr_read(ctx->arena, ref, &effect, sizeof effect));
        if (gr_name_equal(ctx, effect.name, name)) {
            plan_ref args[2] = {0, 0};
            CN_TRY(gr_value(step, arg, ROLE_EXISTS, subs, &args[0]));
            CN_TRY(gr_cstring(ctx, effect.kind, &args[1]));
            return gr_call_expr(ctx, &step->call, "cap", args, 2, out);
        }
        ref = effect.below;
    }
    plan_ref cur = 0, key = 0;
    CN_TRY(gr_cur(ctx, step->frame, &cur));
    CN_TRY(gr_value(step, arg, ROLE_EXISTS, subs, &key));
    return gr_expr2(ctx->arena, PLAN_EXPR_INDEX, 0, cur, key, out);
}

/* select(keys...), select(Pop, keys...), select(Column), select(traversal), each key's value through by(). */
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
        CN_TRY(call1(step, member == GREMLIN_KW_KEYS ? "select:keys" : "select:values", cur, &value));
        return gr_project(ctx, frame, value, nullptr, CUR_VALUE);
    }
    if (gr_slot(&step->call, 0) == GREMLIN_SLOT_TRAVERSAL_POP) first = 1;
    if (gr_is_traversal(arena, first_arg)) {
        plan_ref key = 0, cur = 0, value = 0;
        CN_TRY(gr_value(step, first_arg, 0, &subs, &key));
        BUILDING(step);
        CN_TRY(gr_cur(ctx, frame, &cur));
        CN_TRY(gr_expr2(arena, PLAN_EXPR_INDEX, 0, cur, key, &value));
        return gr_project(ctx, frame, value, &subs, CUR_VALUE);
    }
    if (args - first == 1) {
        plan_ref arg = 0, value = 0;
        uint32_t col = PLAN_COL_NONE;
        CN_TRY(arg_of(step, first, &arg));
        CN_TRY(select_key(step, arg, &subs, &col, &value));
        struct lang_ast by_ast;
        const struct lang_ast *by_mod = nullptr;
        CN_TRY(by_at(step, 0, &by_ast, &by_mod));
        uint8_t kind = CUR_VALUE;
        for (plan_ref ref = frame->row.tags; ref != 0 && col != PLAN_COL_NONE;) {
            struct lower_tag tag;
            CN_TRY(gr_read(arena, ref, &tag, sizeof tag));
            if (tag.col == col) {
                kind = tag.kind;
                break;
            }
            ref = tag.below;
        }
        if (by_mod != nullptr) {
            bool descending = false;
            if (col == PLAN_COL_NONE) {
                // A computed key: projected first, so by() has a column to start from.
                BUILDING(step);
                CN_TRY(gr_project(ctx, frame, value, &subs, CUR_VALUE));
                subs = (struct lower_subs){0};
                col = frame->row.cur_col;
            }
            CN_TRY(by_value(step, by_mod, ROLE_BY, col, &subs, &value, &descending, nullptr));
            kind = CUR_VALUE;
        }
        BUILDING(step);
        return gr_project(ctx, frame, value, &subs, kind);
    }
    plan_ref map = 0;
    CN_TRY(gr_expr(arena, PLAN_EXPR_MAP, 0, 0, 0, &map));
    for (uint64_t i = first; i < args; i++) {
        plan_ref arg = 0, value = 0, name = 0, entry = 0;
        uint32_t col = PLAN_COL_NONE;
        CN_TRY(arg_of(step, i, &arg));
        CN_TRY(select_key(step, arg, &subs, &col, &value));
        struct lang_ast by_ast;
        const struct lang_ast *by_mod = nullptr;
        CN_TRY(by_at(step, (uint32_t)(i - first), &by_ast, &by_mod));
        if (by_mod != nullptr && col != PLAN_COL_NONE) {
            bool descending = false;
            CN_TRY(by_value(step, by_mod, ROLE_BY + (uint32_t)i, col, &subs, &value, &descending, nullptr));
        }
        CN_TRY(gr_name_of(ctx, arg, FMT_NAME_PROPERTY, &name));
        CN_TRY(gr_expr(arena, PLAN_EXPR_PROP, 0, PLAN_ID_ANY, name, &entry));
        CN_TRY(gr_expr_child(arena, entry, value));
        CN_TRY(gr_expr_child(arena, map, entry));
    }
    BUILDING(step);
    return gr_project(ctx, frame, map, &subs, CUR_VALUE);
}

/* project(keys...).by(...): a map of each key to its by() value of the current traverser. */
static cn_status lower_project_step(struct step_ctx *step)
{
    struct lower_ctx *ctx = step->ctx;
    struct plan_arena *arena = ctx->arena;
    struct lower_frame *frame = step->frame;
    struct lower_subs subs = {0};
    uint64_t args = arg_count(step);
    uint32_t bys = 0;
    CN_TRY(count_modulators(step, GREMLIN_KW_BY, &bys));
    plan_ref map = 0;
    CN_TRY(gr_expr(arena, PLAN_EXPR_MAP, 0, 0, 0, &map));
    for (uint64_t i = 0; i < args; i++) {
        plan_ref arg = 0, value = 0, name = 0, entry = 0, ref = 0;
        struct lang_ast by_mod;
        bool found = false, descending = false;
        CN_TRY(arg_of(step, i, &arg));
        if (i < bys) CN_TRY(modulator(step, GREMLIN_KW_BY, (uint32_t)i, &ref, &by_mod, &found));
        CN_TRY(by_value(step, found ? &by_mod : nullptr, ROLE_BY + (uint32_t)i, frame->row.cur_col, &subs, &value,
                        &descending, nullptr));
        CN_TRY(gr_name_of(ctx, arg, FMT_NAME_PROPERTY, &name));
        CN_TRY(gr_expr(arena, PLAN_EXPR_PROP, 0, PLAN_ID_ANY, name, &entry));
        CN_TRY(gr_expr_child(arena, entry, value));
        CN_TRY(gr_expr_child(arena, map, entry));
    }
    BUILDING(step);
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

/* A window of a string literal's decoded text, read at any offset: the scanner reads it in pieces, so the text has
 * no length limit. */
struct math_bytes {
    struct lang_scanner *scan;
    struct lang_token token;
    uint64_t win_at;
    uint32_t win_len;
    uint8_t win[256];
};

/* The byte at at, or -1 past the end. */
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
    CN_TRY(gr_read(ctx->arena, vars, &map, sizeof map));
    *known = false;
    for (uint32_t i = 0; i < map.child_count && !*known; i++) {
        plan_ref child = 0;
        CN_TRY(plan_list_get(ctx->arena, map.children, i, &child));
        CN_TRY(gr_read(ctx->arena, child, &entry, sizeof entry));
        *known = gr_name_equal(ctx, entry.aux, name);
    }
    return CN_OK;
}

/* math(expression).by(...): the registry's math over the expression, given as the string constant it is, and a map of
 * its variables: _ the current value and every other variable a label, each through the next by() in order of first
 * use. */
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
        // Function names are short: only a word's first bytes are kept to tell them.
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
        if (!(word_len == 1 && head[0] == '_')) {
            CN_TRY(gr_tag_find(ctx, &frame->row, name, &col));
            if (col == PLAN_COL_NONE) {
                char shown[64], message[128];
                uint32_t n = 0;
                CN_TRY(word_src.read_at(&word_src, 0, (uint8_t *)shown, sizeof shown, &n));
                (void)snprintf(message, sizeof message, "the math() variable %.*s is not a step label", (int)n, shown);
                return gremlin_error(ctx->parser, CN_ERR_SEMANTIC, GREMLIN_DETAIL_NOT_SUPPORTED, CN_DIAG_OTHER,
                                     step->call.offset, message);
            }
        }
        struct lang_ast by_ast;
        const struct lang_ast *by_mod = nullptr;
        bool descending = false;
        CN_TRY(by_at(step, used, &by_ast, &by_mod));
        CN_TRY(by_value(step, by_mod, ROLE_BY + used, col, &subs, &value, &descending, nullptr));
        CN_TRY(gr_expr(arena, PLAN_EXPR_PROP, 0, PLAN_ID_ANY, name, &entry));
        CN_TRY(gr_expr_child(arena, entry, value));
        CN_TRY(gr_expr_child(arena, vars, entry));
        used++;
    }
    BUILDING(step);
    const plan_ref args[2] = {text, vars};
    plan_ref value = 0;
    CN_TRY(gr_call_expr(ctx, &step->call, "math", args, 2, &value));
    return gr_project(ctx, frame, value, &subs, CUR_VALUE);
}
/* Branching */

/* A branch with no steps: the Argument, the prefix filter, then the branch row. */
static cn_status identity_branch(struct lower_ctx *ctx, const struct lower_row *row, plan_ref prefix, plan_ref *out)
{
    struct plan_arena *arena = ctx->arena;
    CN_TRY(plan_node_new(arena, PLAN_OP_ARGUMENT, out));
    if (prefix != 0) {
        struct plan_filter filter = {.predicate = prefix};
        CN_TRY(gr_node(arena, PLAN_OP_FILTER, *out, sizeof filter, &filter, out));
    }
    plan_ref items = 0, expr = 0;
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
    struct plan_project record = {.items = items};
    return gr_node(arena, PLAN_OP_PROJECT, *out, sizeof record, &record, out);
}

/* Branch plans run per traverser, their rows in branch order. */
static cn_status apply_branches(struct lower_ctx *ctx, struct lower_frame *frame, plan_ref branches, uint64_t count)
{
    struct plan_arena *arena = ctx->arena;
    plan_ref inner = 0;
    if (count == 0) {
        uint32_t width = 1u + (frame->row.track_path ? 1u : 0u) + (frame->row.sack_col != PLAN_COL_NONE ? 1u : 0u) +
                         (frame->row.loops_col != PLAN_COL_NONE ? 1u : 0u);
        struct plan_values none = {.n_cols = width};
        CN_TRY(gr_node(arena, PLAN_OP_VALUES, 0, sizeof none, &none, &inner));
    } else if (count == 1) {
        CN_TRY(plan_list_get(arena, branches, 0, &inner));
    } else {
        CN_TRY(plan_node_new(arena, PLAN_OP_UNION, &inner));
        CN_TRY(gr_node_flags(arena, inner, PLAN_NODE_ORDERED_BRANCHES, 0));
        struct plan_set_op record = {.by_name = PLAN_UNION_BY_POSITION};
        uint32_t width = 1u + (frame->row.track_path ? 1u : 0u) + (frame->row.sack_col != PLAN_COL_NONE ? 1u : 0u) +
                         (frame->row.loops_col != PLAN_COL_NONE ? 1u : 0u);
        for (uint64_t i = 0; i < count; i++) {
            plan_ref branch = 0, map = 0;
            CN_TRY(plan_list_get(arena, branches, i, &branch));
            CN_TRY(plan_node_child_add(arena, inner, branch));
            for (uint32_t col = 0; col < width; col++) CN_TRY(plan_list_append(arena, &map, col));
            CN_TRY(plan_list_append(arena, &record.columns, map));
        }
        plan_ref params = 0;
        CN_TRY(gr_new(arena, &record, sizeof record, &params));
        struct plan_node *pinned = nullptr;
        CN_TRY(plan_node_pin(arena, inner, &pinned));
        pinned->params = params;
        plan_node_unpin(arena, inner);
    }
    return gr_apply(ctx, frame, inner, PLAN_JOIN_INNER);
}

static cn_status lower_union(struct step_ctx *step)
{
    uint64_t args = arg_count(step);
    plan_ref branches = 0;
    for (uint64_t i = 0; i < args; i++) {
        plan_ref arg = 0, plan = 0;
        CN_TRY(arg_of(step, i, &arg));
        struct lower_request request = gr_request_of(arg, (uint32_t)i, HAND_BRANCH);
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
    return apply_branches(step->ctx, step->frame, branches, args);
}

/* local(t), flatMap(t), map(t): t per traverser; map() keeps its first result. */
static cn_status lower_per_traverser(struct step_ctx *step)
{
    struct lower_ctx *ctx = step->ctx;
    plan_ref arg = 0, plan = 0;
    CN_TRY(arg_of(step, 0, &arg));
    struct lower_request request = gr_request_of(arg, 0, HAND_BRANCH);
    CN_TRY(gr_child(step, &request, &plan));
    BUILDING(step);
    if (step->call.op == GREMLIN_KW_MAP) {
        plan_ref one = 0;
        CN_TRY(gr_int(ctx, 1, &one));
        struct plan_limit record = {.limit = one};
        CN_TRY(gr_node(ctx->arena, PLAN_OP_LIMIT, plan, sizeof record, &record, &plan));
    }
    return gr_apply(ctx, step->frame, plan, PLAN_JOIN_INNER);
}

/* The branches of a choice step and the tests they filter on. Test i is column base + i: the nested traversals'
 * columns first, then the projected tests. Branch prefixes name these columns in the planning pass, before any of
 * them exists. */
struct choice {
    struct lower_subs subs;
    plan_ref tests;
    plan_ref branches;
    uint64_t count;
    uint32_t base;
    uint32_t expected_subs;
};

/* coalesce() and optional(): branch i runs when the branches before it have no result. */
static cn_status choice_coalesce(struct step_ctx *step, struct choice *choice)
{
    struct lower_ctx *ctx = step->ctx;
    struct plan_arena *arena = step->ctx->arena;
    struct lower_frame *frame = step->frame;
    uint16_t keyword = step->call.op;
    uint64_t args = arg_count(step);
    // Branch i runs when the branches before it have no result.
    uint64_t n = keyword == GREMLIN_KW_OPTIONAL ? 1 : args;
    // Every branch's row counts the checks' columns, which gr_place puts before the Apply.
    uint8_t checks = (uint8_t)(keyword == GREMLIN_KW_OPTIONAL ? 1 : args > 0 ? args - 1 : 0);
    plan_ref none_before = 0;
    for (uint64_t i = 0; i < n; i++) {
        plan_ref arg = 0, plan = 0, exists_plan = 0, test = 0, column = 0;
        CN_TRY(arg_of(step, i, &arg));
        struct lower_request request = gr_request_of(arg, (uint32_t)i, HAND_BRANCH);
        request.prefix = none_before;
        request.extra_cols = checks;
        CN_TRY(gr_child(step, &request, &plan));
        if (!step->planning) CN_TRY(plan_list_append(arena, &choice->branches, plan));
        if (i + 1 == args && keyword == GREMLIN_KW_COALESCE) break;
        struct lower_request check = gr_request_of(arg, ROLE_EXISTS + (uint32_t)i, HAND_SUB);
        CN_TRY(gr_child(step, &check, &exists_plan));
        if (!step->planning) CN_TRY(gr_sub(arena, &choice->subs, exists_plan, PLAN_SUBQUERY_EXISTS, &test));
        choice->expected_subs++;
        CN_TRY(gr_column(arena, choice->base + (uint32_t)i, &column));
        CN_TRY(gr_expr2(arena, PLAN_EXPR_NOT, 0, column, 0, &column));
        if (none_before != 0) CN_TRY(gr_expr2(arena, PLAN_EXPR_AND, 0, none_before, column, &column));
        none_before = column;
    }
    choice->count = n;
    if (keyword == GREMLIN_KW_OPTIONAL && !step->planning) {
        plan_ref identity = 0;
        CN_TRY(identity_branch(ctx, &frame->row, none_before, &identity));
        CN_TRY(plan_list_append(arena, &choice->branches, identity));
        choice->count++;
    }
    return CN_OK;
}

/* choose(test, then[, else]): a traversal's existence or a predicate on the current value. */
static cn_status choice_test(struct step_ctx *step, struct choice *choice)
{
    struct lower_ctx *ctx = step->ctx;
    struct plan_arena *arena = step->ctx->arena;
    struct lower_frame *frame = step->frame;
    uint64_t args = arg_count(step);
    plan_ref arg0 = 0;
    CN_TRY(arg_of(step, 0, &arg0));
    // choose(test, then[, else]): a traversal's existence or a predicate on the current value.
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
        struct lower_request request = gr_request_of(arg, (uint32_t)i, HAND_BRANCH);
        // The test column is placed before the Apply, so each branch's row counts it.
        request.extra_cols = 1;
        request.prefix = i == 1 ? column : negated;
        CN_TRY(gr_child(step, &request, &plan));
        if (!step->planning) CN_TRY(plan_list_append(arena, &choice->branches, plan));
    }
    choice->count = args - 1;
    if (args == 2 && !step->planning) {
        plan_ref identity = 0;
        CN_TRY(identity_branch(ctx, &frame->row, negated, &identity));
        CN_TRY(plan_list_append(arena, &choice->branches, identity));
        choice->count++;
    }
    return CN_OK;
}

/* choose(t).option(key, branch) and branch(t).option(...): t's value against each option's key. */
static cn_status choice_options(struct step_ctx *step, struct choice *choice)
{
    struct lower_ctx *ctx = step->ctx;
    struct plan_arena *arena = step->ctx->arena;
    struct lower_frame *frame = step->frame;
    uint16_t keyword = step->call.op;
    plan_ref arg0 = 0;
    CN_TRY(arg_of(step, 0, &arg0));
    // choose(t).option(key, branch) and branch(t).option(...): t's value against each option's key.
    plan_ref plan = 0, picked = 0;
    uint16_t function = 0;
    CN_TRY(gr_enum(arena, arg0, GREMLIN_ENUM_T, &function));
    if (function != 0) {
        plan_ref cur = 0;
        CN_TRY(gr_cur(ctx, frame, &cur));
        CN_TRY(token_value(step, function, cur, &picked));
        if (!step->planning) CN_TRY(plan_list_append(arena, &choice->tests, picked));
    } else if (gr_is_traversal(arena, arg0)) {
        struct lower_request check = gr_request_of(arg0, ROLE_EXISTS, HAND_SUB);
        CN_TRY(gr_child(step, &check, &plan));
        if (!step->planning) CN_TRY(gr_sub(arena, &choice->subs, plan, PLAN_SUBQUERY_VALUE, &picked));
        choice->expected_subs = 1;
    } else {
        return gr_unsupported(ctx, &step->call);
    }
    plan_ref value = 0, keys = 0, none = 0;
    CN_TRY(gr_column(arena, choice->base, &value));
    CN_TRY(gr_expr(arena, PLAN_EXPR_LIST, 0, 0, 0, &keys));
    uint32_t options = 0;
    CN_TRY(count_modulators(step, GREMLIN_KW_OPTION, &options));
    bool has_none = false;
    for (uint32_t i = 0; i < options; i++) {
        plan_ref ref = 0, key = 0, body = 0, test = 0;
        struct lang_ast option;
        bool found = false;
        CN_TRY(modulator(step, GREMLIN_KW_OPTION, i, &ref, &option, &found));
        uint64_t option_args = 0;
        CN_TRY(gr_args(arena, &option, &option_args));
        if (option_args != 2) return gr_unsupported(ctx, &option);
        CN_TRY(gr_arg(arena, &option, 0, &key));
        CN_TRY(gr_arg(arena, &option, 1, &body));
        uint16_t pick = 0;
        CN_TRY(gr_enum(arena, key, GREMLIN_ENUM_PICK, &pick));
        if (pick == GREMLIN_KW_NONE) {
            has_none = true;
            none = ref;
            continue;
        }
        if (pick == GREMLIN_KW_UNPRODUCTIVE) {
            CN_TRY(gr_expr2(arena, PLAN_EXPR_IS_NULL, 0, value, 0, &test));
        } else if (pick != GREMLIN_KW_ANY) {
            struct lang_ast key_ast;
            CN_TRY(gremlin_ast_get(arena, key, &key_ast));
            bool predicate = key_ast.kind == GREMLIN_AST_CALL && (key_ast.flags & GREMLIN_CALL_PARENS) &&
                             !gr_is_traversal(arena, key);
            if (predicate) {
                CN_TRY(gr_predicate(step, value, key, nullptr, &test));
            } else {
                plan_ref constant = 0, same = 0;
                CN_TRY(gr_value(step, key, ROLE_OPTION + 500 + i, nullptr, &constant));
                CN_TRY(gr_expr2(arena, PLAN_EXPR_COMPARE, PLAN_CMP_EQ, value, constant, &test));
                CN_TRY(gr_value(step, key, ROLE_OPTION + 500 + i, nullptr, &same));
                CN_TRY(gr_expr_child(arena, keys, same));
            }
        }
        struct lower_request request = gr_request_of(body, ROLE_OPTION + i, HAND_BRANCH);
        request.extra_cols = 1; // the picked value, placed before the Apply
        request.prefix = test;
        CN_TRY(gr_child(step, &request, &plan));
        if (!step->planning) CN_TRY(plan_list_append(arena, &choice->branches, plan));
        choice->count++;
    }
    // Pick.none, or for choose() the identity: traversers whose value matches no key.
    plan_ref unmatched = 0, member = 0, value_again = 0;
    CN_TRY(gr_column(arena, choice->base, &value_again));
    CN_TRY(gr_expr2(arena, PLAN_EXPR_IN, 0, value_again, keys, &member));
    CN_TRY(gr_expr2(arena, PLAN_EXPR_NOT, 0, member, 0, &unmatched));
    if (has_none) {
        struct lang_ast option;
        plan_ref body = 0;
        CN_TRY(gremlin_ast_get(arena, none, &option));
        CN_TRY(gr_arg(arena, &option, 1, &body));
        struct lower_request request = gr_request_of(body, ROLE_OPTION + 999, HAND_BRANCH);
        request.extra_cols = 1;
        request.prefix = unmatched;
        CN_TRY(gr_child(step, &request, &plan));
        if (!step->planning) CN_TRY(plan_list_append(arena, &choice->branches, plan));
        choice->count++;
    } else if (keyword == GREMLIN_KW_CHOOSE && !step->planning) {
        plan_ref identity = 0;
        CN_TRY(identity_branch(ctx, &frame->row, unmatched, &identity));
        CN_TRY(plan_list_append(arena, &choice->branches, identity));
        choice->count++;
    }
    return CN_OK;
}

/* choose(), branch(), coalesce(), optional(): each branch filtered by a test computed before the Apply. */
static cn_status lower_choice(struct step_ctx *step)
{
    struct lower_ctx *ctx = step->ctx;
    struct plan_arena *arena = ctx->arena;
    struct lower_frame *frame = step->frame;
    uint16_t keyword = step->call.op;
    struct choice choice = {.base = frame->row.n_cols};
    if (keyword == GREMLIN_KW_COALESCE || keyword == GREMLIN_KW_OPTIONAL) {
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
    return apply_branches(ctx, frame, choice.branches, choice.count);
}

/* repeat(): the row narrowed to the Repeat's shape S. A traversal until() or emit() is a mark column after S,
 * computed on the input and again at the end of the body, so the Repeat tests a column; each place lowers the
 * traversal on its own. */
static cn_status repeat_test(struct step_ctx *step, plan_ref modulator_ref, uint32_t role, uint32_t col,
                             struct lower_subs *input_subs, struct lower_subs *body_subs, plan_ref *out)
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
        plan_ref plan = 0, test = 0;
        CN_TRY(gr_child(step, &request, &plan));
        if (!step->planning)
            CN_TRY(gr_sub(ctx->arena, place == 0 ? input_subs : body_subs, plan, PLAN_SUBQUERY_EXISTS, &test));
    }
    return gr_column(ctx->arena, col, out);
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
    plan_ref body = 0, body_plan = 0;
    CN_TRY(arg_of(step, 0, &body));
    struct lower_request request = gr_request_of(body, 0, HAND_BODY);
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
    CN_TRY(gr_repeat_row(ctx, &frame->row, &row, &items));
    uint32_t width = row.n_cols;
    struct lower_subs input_subs = {0}, body_subs = {0};
    struct plan_repeat record = {.flags = flags};
    CN_TRY(repeat_test(step, until, 1, width, &input_subs, &body_subs, &record.until));
    CN_TRY(repeat_test(step, emit, 2, width + input_subs.count, &input_subs, &body_subs, &record.emit));
    CN_TRY(repeat_test(step, times, 3, 0, nullptr, nullptr, &record.times));
    BUILDING(step);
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
    frame->pre_until = frame->pre_emit = frame->pre_times = 0;
    return CN_OK;
}

/* match(patterns...): one pattern per round, each from a bound label to a new or bound one. */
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

static cn_status lower_match(struct step_ctx *step)
{
    struct lower_ctx *ctx = step->ctx;
    struct plan_arena *arena = ctx->arena;
    struct lower_frame *frame = step->frame;
    uint64_t args = arg_count(step);
    if (frame->stage == 0 && !step->planning) frame->stage_tags = frame->row.tags;
    uint32_t stage = frame->stage;
    if (stage < args) {
        plan_ref pattern = 0, start = 0, end_label = 0;
        CN_TRY(arg_of(step, stage, &pattern));
        CN_TRY(pattern_labels(step, pattern, &start, &end_label));
        struct lower_request request = gr_request_of(pattern, stage, HAND_BRANCH);
        if (start != 0) {
            CN_TRY(label_col(step, start, &request.start_col));
            // An unbound start label is the incoming traverser.
            if (request.start_col == PLAN_COL_NONE && !step->planning) {
                plan_ref name = 0;
                CN_TRY(gr_name_of(ctx, start, 0, &name));
                CN_TRY(gr_tag_add(ctx, &frame->row, name, frame->row.cur_col, frame->row.cur_kind));
            }
        }
        uint32_t end_col = PLAN_COL_NONE;
        if (end_label != 0) {
            CN_TRY(label_col(step, end_label, &end_col));
            request.trim = 1;
            request.end_eq_col = end_col;
        }
        plan_ref plan = 0;
        CN_TRY(gr_child(step, &request, &plan));
        BUILDING(step);
        uint32_t keep_cur = frame->row.cur_col;
        uint8_t keep_kind = frame->row.cur_kind;
        CN_TRY(gr_apply(ctx, frame, plan, PLAN_JOIN_INNER));
        if (end_label != 0 && end_col == PLAN_COL_NONE) {
            plan_ref name = 0;
            CN_TRY(gr_name_of(ctx, end_label, 0, &name));
            CN_TRY(gr_tag_add(ctx, &frame->row, name, frame->row.cur_col, CUR_VALUE));
        }
        frame->row.cur_col = keep_cur;
        frame->row.cur_kind = keep_kind;
        step->again = true;
        return CN_OK;
    }
    BUILDING(step);
    // The result: a map of the labels the patterns bound.
    plan_ref map = 0;
    CN_TRY(gr_expr(arena, PLAN_EXPR_MAP, 0, 0, 0, &map));
    for (plan_ref ref = frame->row.tags; ref != 0 && ref != frame->stage_tags;) {
        struct lower_tag tag;
        plan_ref value = 0, entry = 0;
        CN_TRY(gr_read(arena, ref, &tag, sizeof tag));
        CN_TRY(gr_column(arena, tag.col, &value));
        CN_TRY(gr_expr(arena, PLAN_EXPR_PROP, 0, PLAN_ID_ANY, tag.name, &entry));
        CN_TRY(gr_expr_child(arena, entry, value));
        CN_TRY(gr_expr_child(arena, map, entry));
        ref = tag.below;
    }
    return gr_project(ctx, frame, map, nullptr, CUR_VALUE);
}

/* Side effects */

static cn_status add_effect(struct step_ctx *step, plan_ref name, const char *kind)
{
    struct lower_effect effect = {.below = step->frame->effects, .name = name};
    (void)snprintf(effect.kind, sizeof effect.kind, "%s", kind);
    return gr_new(step->ctx->arena, &effect, sizeof effect, &step->frame->effects);
}

/* aggregate('x'), aggregate(local, 'x'), subgraph('x'), tree('x'): a SideEffect; global aggregate is a barrier. */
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
    CN_TRY(by_at(step, 0, &by_ast, &by_mod));
    CN_TRY(by_value(step, by_mod, ROLE_BY, frame->row.cur_col, &subs, &value, &descending, nullptr));
    BUILDING(step);
    CN_TRY(gr_name_of(ctx, arg, 0, &name));
    const char *kind = "list";
    if (step->call.op == GREMLIN_KW_TREE) {
        kind = "tree";
        CN_TRY(gr_path_expr(ctx, &frame->row, &value));
    }
    if (step->call.op == GREMLIN_KW_SUBGRAPH) kind = "subgraph";
    CN_TRY(gr_place(ctx, &frame->current, &frame->row.n_cols, &subs));
    struct plan_side_effect record = {.name = name, .expr = value};
    CN_TRY(gr_node(ctx->arena, PLAN_OP_SIDE_EFFECT, frame->current, sizeof record, &record, &frame->current));
    if (step->call.op == GREMLIN_KW_AGGREGATE && !local)
        CN_TRY(gr_node(ctx->arena, PLAN_OP_BARRIER, frame->current, 0, nullptr, &frame->current));
    return add_effect(step, name, kind);
}

/* cap(names...): after every traverser, the collections' values, one or a map of them. */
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
    if (args > 1) CN_TRY(gr_expr(arena, PLAN_EXPR_MAP, 0, 0, 0, &map));
    for (uint64_t i = 0; i < args; i++) {
        plan_ref arg = 0, name = 0, call_args[2] = {0, 0};
        CN_TRY(arg_of(step, i, &arg));
        CN_TRY(gr_name_of(ctx, arg, 0, &name));
        const char *kind = "list";
        for (plan_ref ref = frame->effects; ref != 0;) {
            struct lower_effect effect;
            CN_TRY(gr_read(arena, ref, &effect, sizeof effect));
            if (gr_name_equal(ctx, effect.name, name)) {
                kind = effect.kind[0] == 'l'   ? "list"
                       : effect.kind[0] == 't' ? "tree"
                       : effect.kind[0] == 's' ? "subgraph"
                       : effect.kind[5] == 'C' ? "groupCount"
                                               : "group";
                break;
            }
            ref = effect.below;
        }
        CN_TRY(gr_value(step, arg, 0, nullptr, &call_args[0]));
        CN_TRY(gr_cstring(ctx, kind, &call_args[1]));
        CN_TRY(gr_call_expr(ctx, &step->call, "cap", call_args, 2, &value));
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
    if (frame->row.sack_col == PLAN_COL_NONE) return gr_unsupported(ctx, &step->call);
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
        if (col == PLAN_COL_NONE) return unknown_label(step, arg);
        CN_TRY(gr_column(arena, col, &ends[side]));
    }
    BUILDING(step);
    if (frame->current == 0) {
        struct plan_values one = {.n_rows = 1};
        plan_ref row = 0;
        CN_TRY(plan_list_append(arena, &one.rows, row));
        CN_TRY(gr_node(arena, PLAN_OP_VALUES, 0, sizeof one, &one, &frame->current));
    }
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
    if (label_arg != 0 && label_value == 0) {
        CN_TRY(gr_name_of(ctx, label_arg, edge ? FMT_NAME_RTYPE : FMT_NAME_LABEL, &name));
    } else if (label_value == 0) {
        CN_TRY(gr_name(ctx, (const uint8_t *)(edge ? "edge" : "vertex"), edge ? 4 : 6,
                       edge ? FMT_NAME_RTYPE : FMT_NAME_LABEL, &name));
    }
    if (name != 0) {
        CN_TRY(gr_expr(arena, PLAN_EXPR_LABEL, 0, PLAN_ID_ANY, name, &label));
    } else {
        // A label from a nested traversal is known only at run time.
        CN_TRY(gr_expr(arena, PLAN_EXPR_LABEL, 0, PLAN_ID_ANY, 0, &label));
        CN_TRY(gr_expr_child(arena, label, label_value));
    }
    CN_TRY(plan_list_append(arena, &item.labels, label));
    CN_TRY(gr_expr(arena, PLAN_EXPR_MAP, 0, 0, 0, &item.properties));
    plan_ref item_ref = 0;
    CN_TRY(gr_new(arena, &item, sizeof item, &item_ref));
    struct plan_writes record = {.graph = ctx->graph};
    CN_TRY(plan_list_append(arena, &record.items, item_ref));
    CN_TRY(gr_node(arena, PLAN_OP_CREATE, frame->current, sizeof record, &record, &frame->current));
    CN_TRY(write_effect(ctx, frame->current, edge ? PLAN_EFFECT_REL_EXISTENCE : PLAN_EFFECT_NODE_EXISTENCE));
    CN_TRY(gr_set_current(ctx, frame, frame->row.n_cols++, edge ? CUR_RELATIONSHIP : CUR_NODE));
    return frame->row.n_cols == 1 ? spawned(step) : CN_OK;
}

/* property([cardinality,] key, value, [key, value]...) or property(map): SetProperty items on the element. */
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
    /* list and set keep every value, so the new value is the registry's merge of the old one and the argument. */
    const char *multi = card == GREMLIN_KW_LIST ? "property:list" : card == GREMLIN_KW_SET ? "property:set" : nullptr;
    plan_ref cur = 0;
    CN_TRY(gr_cur(ctx, frame, &cur));
    struct plan_writes record = {.graph = ctx->graph};
    if (args - first == 1) {
        plan_ref arg = 0, map = 0;
        CN_TRY(arg_of(step, first, &arg));
        CN_TRY(gr_value(step, arg, 0, &subs, &map));
        if (multi != nullptr) {
            const plan_ref call_args[2] = {cur, map};
            CN_TRY(gr_call_expr(ctx, &step->call, multi, call_args, 2, &map));
        }
        struct plan_write_item item = {.op = PLAN_WRITE_PROPS_MERGE, .target_col = frame->row.cur_col, .value = map};
        plan_ref item_ref = 0;
        CN_TRY(gr_new(arena, &item, sizeof item, &item_ref));
        CN_TRY(plan_list_append(arena, &record.items, item_ref));
    }
    for (uint64_t i = first; i + 1 < args; i += 2) {
        plan_ref key = 0, value_arg = 0, value = 0, name = 0;
        CN_TRY(arg_of(step, i, &key));
        CN_TRY(arg_of(step, i + 1, &value_arg));
        CN_TRY(gr_value(step, value_arg, (uint32_t)i, &subs, &value));
        if (multi != nullptr) {
            plan_ref key_value = 0;
            CN_TRY(gr_value(step, key, (uint32_t)i, &subs, &key_value));
            const plan_ref call_args[3] = {cur, key_value, value};
            CN_TRY(gr_call_expr(ctx, &step->call, multi, call_args, 3, &value));
        }
        uint16_t member = 0;
        CN_TRY(gr_enum(arena, key, GREMLIN_ENUM_T, &member));
        if (member != 0) {
            const char *token = member == GREMLIN_KW_ID ? "~id" : "~label";
            CN_TRY(gr_name(ctx, (const uint8_t *)token, (uint32_t)strlen(token), 0, &name));
        } else {
            CN_TRY(gr_name_of(ctx, key, FMT_NAME_PROPERTY, &name));
        }
        struct plan_write_item item = {.op = PLAN_WRITE_PROPERTY,
                                       .target_col = frame->row.cur_col,
                                       .key = PLAN_ID_ANY,
                                       .name = name,
                                       .value = value};
        plan_ref item_ref = 0;
        CN_TRY(gr_new(arena, &item, sizeof item, &item_ref));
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

/* mergeV(map) and mergeE(map) with option(onCreate | onMatch, map): a Merge over the match of the map. */
static cn_status lower_merge(struct step_ctx *step)
{
    struct lower_ctx *ctx = step->ctx;
    struct plan_arena *arena = ctx->arena;
    struct lower_frame *frame = step->frame;
    bool edge = step->call.op == GREMLIN_KW_MERGEE;
    struct lower_subs subs = {0};
    plan_ref search = 0;
    if (arg_count(step) == 1) {
        plan_ref arg = 0;
        CN_TRY(arg_of(step, 0, &arg));
        CN_TRY(gr_value(step, arg, 0, &subs, &search));
    } else {
        CN_TRY(gr_cur(ctx, frame, &search));
    }
    plan_ref on_values[2] = {0, 0};
    uint32_t options = 0;
    CN_TRY(count_modulators(step, GREMLIN_KW_OPTION, &options));
    for (uint32_t i = 0; i < options; i++) {
        plan_ref ref = 0, key = 0, value = 0;
        struct lang_ast option;
        bool found = false;
        CN_TRY(modulator(step, GREMLIN_KW_OPTION, i, &ref, &option, &found));
        CN_TRY(gr_arg(arena, &option, 0, &key));
        uint16_t member = 0;
        CN_TRY(gr_enum(arena, key, GREMLIN_ENUM_MERGE, &member));
        uint64_t option_args = 0;
        CN_TRY(gr_args(arena, &option, &option_args));
        if (option_args < 2) continue;
        CN_TRY(gr_arg(arena, &option, 1, &value));
        CN_TRY(gr_value(step, value, ROLE_OPTION + i, &subs, &on_values[member == GREMLIN_KW_ONMATCH ? 1 : 0]));
    }
    BUILDING(step);
    if (frame->current == 0) {
        struct plan_values one = {.n_rows = 1};
        plan_ref row = 0;
        CN_TRY(plan_list_append(arena, &one.rows, row));
        CN_TRY(gr_node(arena, PLAN_OP_VALUES, 0, sizeof one, &one, &frame->current));
        frame->row.n_cols = 0;
    }
    // The search map is a column of the input; the match is every element whose properties and tokens it holds.
    CN_TRY(gr_project(ctx, frame, search, &subs, CUR_VALUE));
    uint32_t search_col = frame->row.cur_col;
    // The scan runs under an Argument of the input row, and its element takes the next column of that row.
    uint32_t elem_col = frame->row.n_cols;
    struct plan_scan scan = {
        .element = edge ? PLAN_ELEMENT_RELATIONSHIP : PLAN_ELEMENT_NODE, .out_col = elem_col, .graph = ctx->graph};
    plan_ref argument = 0, match = 0, element = 0, map = 0, test = 0;
    CN_TRY(plan_node_new(arena, PLAN_OP_ARGUMENT, &argument));
    CN_TRY(gr_node(arena, PLAN_OP_SCAN, argument, sizeof scan, &scan, &match));
    CN_TRY(gr_column(arena, elem_col, &element));
    CN_TRY(gr_column(arena, search_col, &map));
    const plan_ref args[2] = {element, map};
    CN_TRY(gr_call_expr(ctx, &step->call, edge ? "mergeE:match" : "mergeV:match", args, 2, &test));
    struct plan_filter filter = {.predicate = test};
    CN_TRY(gr_node(arena, PLAN_OP_FILTER, match, sizeof filter, &filter, &match));
    // The Merge's match row is the element alone: its writes read the input row, then this row.
    struct plan_project project = {0};
    CN_TRY(gr_column(arena, elem_col, &element));
    CN_TRY(plan_list_append(arena, &project.items, element));
    CN_TRY(gr_node(arena, PLAN_OP_PROJECT, match, sizeof project, &project, &match));
    struct plan_merge record = {.graph = ctx->graph};
    struct plan_create_item item = {.element = scan.element, .direction = PLAN_DIR_OUT, .out_col = frame->row.n_cols};
    CN_TRY(gr_column(arena, search_col, &item.properties));
    plan_ref item_ref = 0;
    CN_TRY(gr_new(arena, &item, sizeof item, &item_ref));
    CN_TRY(plan_list_append(arena, &record.pattern, item_ref));
    for (uint32_t side = 0; side < 2; side++) {
        if (on_values[side] == 0) continue;
        struct plan_write_item write = {
            .op = PLAN_WRITE_PROPS_MERGE, .target_col = frame->row.n_cols, .value = on_values[side]};
        plan_ref write_ref = 0;
        CN_TRY(gr_new(arena, &write, sizeof write, &write_ref));
        CN_TRY(plan_list_append(arena, side == 0 ? &record.on_create : &record.on_match, write_ref));
    }
    plan_ref merge = 0;
    CN_TRY(gr_node(arena, PLAN_OP_MERGE, match, sizeof record, &record, &merge));
    CN_TRY(write_effect(ctx, merge, PLAN_EFFECT_ANY));
    CN_TRY(gr_apply(ctx, frame, merge, PLAN_JOIN_INNER));
    frame->row.cur_kind = edge ? CUR_RELATIONSHIP : CUR_NODE;
    return CN_OK;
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
        return CN_OK;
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
            CN_TRY(gr_read(ctx->arena, frame->effects, &effect, sizeof effect));
            CN_TRY(arg_of(step, 1, &init_arg));
            CN_TRY(gr_value(step, init_arg, 0, nullptr, &effect.init));
            CN_TRY(gr_write(ctx->arena, frame->effects, &effect, sizeof effect));
        }
        return CN_OK;
    }
    case GREMLIN_KW_WITHSTRATEGIES:
    case GREMLIN_KW_WITHOUTSTRATEGIES:
    case GREMLIN_KW_WITHBULK:
    case GREMLIN_KW_WITHPATH:
    case GREMLIN_KW_WITH: return CN_OK;
    default: return gr_unsupported(ctx, &step->call);
    }
}

/* The step dispatch */

static bool needs_computer(uint16_t keyword)
{
    return keyword == GREMLIN_KW_CONNECTEDCOMPONENT || keyword == GREMLIN_KW_PAGERANK ||
           keyword == GREMLIN_KW_PEERPRESSURE || keyword == GREMLIN_KW_SHORTESTPATH;
}

/* Value-function steps: the registry name is the step's own, with ":local" for Scope.local. */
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
    case GREMLIN_KW_FORMAT:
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
    case GREMLIN_KW_VALUEMAP:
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
    for (uint64_t i = 0; i < args; i++) {
        plan_ref arg = 0, name = 0;
        CN_TRY(arg_of(step, i, &arg));
        CN_TRY(gr_name_of(step->ctx, arg, 0, &name));
        CN_TRY(gr_tag_add(step->ctx, &step->frame->row, name, step->frame->row.cur_col, step->frame->row.cur_kind));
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

static cn_status lower_values(struct step_ctx *step)
{
    struct lower_ctx *ctx = step->ctx;
    struct lower_frame *frame = step->frame;
    if (arg_count(step) != 1) return lower_function(step, nullptr, CUR_VALUE, true);
    BUILDING(step);
    plan_ref key = 0, prop = 0;
    CN_TRY(arg_of(step, 0, &key));
    CN_TRY(col_prop(ctx, frame->row.cur_col, key, &prop));
    CN_TRY(gr_project(ctx, frame, prop, nullptr, CUR_VALUE));
    // A missing property gives no traverser.
    plan_ref cur = 0, present = 0;
    CN_TRY(gr_cur(ctx, frame, &cur));
    CN_TRY(gr_expr2(ctx->arena, PLAN_EXPR_IS_NULL, 1, cur, 0, &present));
    return gr_filter(ctx, frame, present, nullptr);
}

static cn_status lower_unfold(struct step_ctx *step)
{
    BUILDING(step);
    plan_ref cur = 0, list = 0;
    CN_TRY(gr_cur(step->ctx, step->frame, &cur));
    CN_TRY(call1(step, "unfold", cur, &list));
    return gr_unwind(step->ctx, step->frame, list, nullptr);
}

static cn_status lower_simple(struct step_ctx *step, uint16_t oper, const void *record, uint32_t bytes)
{
    BUILDING(step);
    return gr_node(step->ctx->arena, oper, step->frame->current, bytes, record, &step->frame->current);
}

/* A filter by a registry predicate over the current value or path: coin, simplePath, cyclicPath, timeLimit. */
static cn_status lower_test_function(struct step_ctx *step, const char *name, bool on_path)
{
    struct lower_ctx *ctx = step->ctx;
    struct lower_subs subs = {0};
    plan_ref args[2] = {0, 0};
    uint32_t argc = 1;
    if (on_path) {
        CN_TRY(gr_path_expr(ctx, &step->frame->row, &args[0]));
    } else {
        CN_TRY(gr_cur(ctx, step->frame, &args[0]));
    }
    if (arg_count(step) == 1) {
        plan_ref arg = 0;
        CN_TRY(arg_of(step, 0, &arg));
        CN_TRY(gr_value(step, arg, 0, &subs, &args[argc++]));
    }
    BUILDING(step);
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
        return lower_reduce(step);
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
    case GREMLIN_KW_PROPERTIES: return lower_function(step, nullptr, CUR_VALUE, true);
    case GREMLIN_KW_UNFOLD: return lower_unfold(step);
    case GREMLIN_KW_PATH: return lower_path(step);
    case GREMLIN_KW_SELECT: return lower_select(step);
    case GREMLIN_KW_PROJECT: return lower_project_step(step);
    case GREMLIN_KW_MATH: return lower_math(step);
    case GREMLIN_KW_LOOPS: {
        BUILDING(step);
        plan_ref value = 0;
        if (step->frame->row.loops_col == PLAN_COL_NONE) {
            CN_TRY(gr_int(ctx, 0, &value));
        } else {
            CN_TRY(gr_column(ctx->arena, step->frame->row.loops_col, &value));
        }
        return gr_project(ctx, step->frame, value, nullptr, CUR_VALUE);
    }
    case GREMLIN_KW_SACK: return lower_sack(step);
    case GREMLIN_KW_FAIL: return lower_function(step, nullptr, CUR_VALUE, false);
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
        BUILDING(step);
        plan_ref path = 0, item = 0, items = 0;
        CN_TRY(gr_path_expr(ctx, &step->frame->row, &path));
        CN_TRY(gr_agg_item(ctx, &step->call, "tree", &path, 1, &item));
        CN_TRY(plan_list_append(ctx->arena, &items, item));
        return gr_aggregate(ctx, step->frame, 0, items, nullptr);
    }
    case GREMLIN_KW_AGGREGATE:
    case GREMLIN_KW_SUBGRAPH: return lower_side_effect_step(step);
    case GREMLIN_KW_CAP: return lower_cap(step);
    case GREMLIN_KW_SIDEEFFECT: return lower_side_effect_traversal(step);
    case GREMLIN_KW_BARRIER: return lower_simple(step, PLAN_OP_BARRIER, nullptr, 0);
    case GREMLIN_KW_PROFILE: return lower_simple(step, PLAN_OP_PROFILE, nullptr, 0);
    case GREMLIN_KW_UNION: return lower_union(step);
    case GREMLIN_KW_LOCAL:
    case GREMLIN_KW_FLATMAP:
    case GREMLIN_KW_MAP: return lower_per_traverser(step);
    case GREMLIN_KW_CHOOSE:
    case GREMLIN_KW_BRANCH:
    case GREMLIN_KW_COALESCE:
    case GREMLIN_KW_OPTIONAL: return lower_choice(step);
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
    case GREMLIN_KW_TO:
    case GREMLIN_KW_OPTION:
    case GREMLIN_KW_READ:
    case GREMLIN_KW_WRITE: return CN_OK;
    default: return gr_refuse(ctx, CN_ERR_UNSUPPORTED, &step->call, "the Gremlin step %s() is not supported yet");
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
    if (keyword == GREMLIN_KW_CALL)
        return gr_refuse(ctx, CN_ERR_UNSUPPORTED, &step->call,
                         "%s() runs a provider service, and Constellation has none");
    if (keyword == GREMLIN_KW_TX || keyword == GREMLIN_KW_TOSTRING)
        return gr_refuse(ctx, CN_ERR_UNSUPPORTED, &step->call,
                         "%s() does not return traversal results and is not supported");
    if (is_function_step(keyword)) {
        uint8_t kind = keyword == GREMLIN_KW_ELEMENT ? CUR_NODE : CUR_VALUE;
        return lower_function(step, nullptr, kind, false);
    }
    return lower_navigation(step);
}

/* The terminal method: next() and next(n) limit the rows, hasNext() tests for one, toSet() drops duplicates. */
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
    default: return gr_refuse(ctx, CN_ERR_UNSUPPORTED, call, "the terminal method %s() is not supported yet");
    }
}
