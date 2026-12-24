/* Expression walks for the rewrites and the ordering: the columns that an expression reads, and copies of it with its
 * columns renumbered. They go breadth first over arena queues and never recurse. */
#include "opt_internal.h"

static bool opt_list_has(struct plan_arena *arena, plan_ref list, uint64_t value, cn_status *status)
{
    uint64_t n = 0;
    *status = plan_list_count(arena, list, &n);
    for (uint64_t index = 0; index < n && *status == CN_OK; index++) {
        plan_ref item = 0;
        *status = plan_list_get(arena, list, index, &item);
        if (*status == CN_OK && item == value) return true;
    }
    return false;
}

bool opt_starts_with(const struct opt_state *state, const struct plan_expr *expr)
{
    if (!state->funcs || expr->kind != PLAN_EXPR_CALL || expr->child_count != 2 || expr->arg > UINT32_MAX) return false;
    const struct func_entry *entry = exec_func_get(state->funcs, (uint32_t)expr->arg);
    return entry && entry->kind == FUNC_SCALAR && entry->name_len == 11 && !memcmp(entry->name, "starts_with", 11);
}

/* The registry says whether a call can fail and draws the same value twice. A function of an element, on a column of
 * that element's type, has a proven argument. */
static cn_status call_flags(struct opt_state *state, const struct plan_expr *call, uint8_t *flags)
{
    const struct func_entry *entry =
        state->funcs != nullptr && call->arg <= UINT32_MAX ? exec_func_get(state->funcs, (uint32_t)call->arg) : nullptr;
    if (entry == nullptr) {
        *flags |= OPT_EXPR_MAY_FAIL | OPT_EXPR_VOLATILE;
        return CN_OK;
    }
    if ((entry->flags & (FUNC_DETERMINISTIC | FUNC_READS_RANDOM)) != FUNC_DETERMINISTIC ||
        entry->side_effect != FUNC_FX_NONE)
        *flags |= OPT_EXPR_VOLATILE;
    if (entry->error_rule == FUNC_ERR_NEVER) return CN_OK;
    struct plan_expr arg = {0};
    if (call->child_count == 1) {
        plan_ref ref = 0;
        CN_TRY(plan_list_get(state->arena, call->children, 0, &ref));
        CN_TRY(plan_arena_read(state->arena, ref, &arg, sizeof arg));
    }
    const uint32_t elements = 1u << FMT_TAG_NODE | 1u << FMT_TAG_RELATIONSHIP;
    uint32_t takes = entry->arg_types[0];
    if (entry->flags & FUNC_NULL_IN_NULL_OUT) takes |= 1u << FMT_TAG_NULL;
    if (arg.kind != PLAN_EXPR_COLUMN || arg.type.tags == 0 || (arg.type.tags & ~takes) ||
        (entry->arg_types[0] & ~elements))
        *flags |= OPT_EXPR_MAY_FAIL;
    return CN_OK;
}

static uint8_t opt_kind_flags(const struct plan_expr *expr)
{
    switch (expr->kind) {
    case PLAN_EXPR_CONST:
    case PLAN_EXPR_PARAM:
    case PLAN_EXPR_COLUMN:
    case PLAN_EXPR_PROP:
    case PLAN_EXPR_AND:
    case PLAN_EXPR_OR:
    case PLAN_EXPR_XOR:
    case PLAN_EXPR_NOT:
    case PLAN_EXPR_COMPARE:
    case PLAN_EXPR_IS_NULL:
    case PLAN_EXPR_IN:
    case PLAN_EXPR_LIST:
    case PLAN_EXPR_LABEL:
    case PLAN_EXPR_HAS_LABELS:
    case PLAN_EXPR_WILDCARD: return 0;
    default: return OPT_EXPR_MAY_FAIL;
    }
}

struct date_sink {
    struct val_sink sink;
    uint8_t bytes[9];
    uint32_t n;
};

static cn_status date_write(struct val_sink *base, const uint8_t *bytes, uint32_t n)
{
    struct date_sink *sink = (struct date_sink *)base;
    CN_ASSERT(n <= sizeof sink->bytes - sink->n);
    memcpy(sink->bytes + sink->n, bytes, n);
    sink->n += n;
    return CN_OK;
}

/* Only a valid calendar literal is independent of the clock and unable to fail. Leave errors at their evaluation
 * site. */
static cn_status fold_date(struct opt_state *state, plan_ref ref, struct plan_expr *call)
{
    if (state->funcs == nullptr || call->child_count != 1 || call->arg > UINT32_MAX) return CN_OK;
    const struct func_entry *entry = exec_func_get(state->funcs, (uint32_t)call->arg);
    if (!entry || entry->kind != FUNC_SCALAR || entry->name_len != 4 || memcmp(entry->name, "date", 4)) return CN_OK;
    struct plan_expr arg;
    plan_ref child = 0;
    CN_TRY(plan_list_get(state->arena, call->children, 0, &child));
    CN_TRY(plan_arena_read(state->arena, child, &arg, sizeof arg));
    uint8_t text[12];
    if (arg.kind != PLAN_EXPR_CONST || arg.aux != sizeof text || (arg.flags & PLAN_EXPR_CONST_LOB)) return CN_OK;
    CN_TRY(plan_arena_read(state->arena, arg.arg, text, sizeof text));
    base_cursor input = {text, text + sizeof text};
    val_ref value;
    struct date_sink sink = {.sink = {date_write}};
    if (!val_decode(&input, &value) || input.p != input.end || value.tag != FMT_TAG_STRING ||
        val_temporal_parse(FMT_TAG_DATE, value.u.s, &sink.sink) != CN_OK)
        return CN_OK;
    plan_ref date = 0;
    CN_TRY(plan_arena_new(state->arena, sink.bytes, sink.n, &date));
    *call = (struct plan_expr){.kind = PLAN_EXPR_CONST, .type = call->type, .arg = date, .aux = sink.n};
    return plan_arena_write(state->arena, ref, call, sizeof *call);
}

cn_status opt_null_make(struct opt_state *state, plan_ref *out)
{
    const val_ref null = {.tag = FMT_TAG_NULL};
    struct date_sink sink = {.sink = {date_write}};
    plan_ref bytes = 0;
    CN_TRY(val_encode(&null, &sink.sink));
    CN_TRY(plan_arena_new(state->arena, sink.bytes, sink.n, &bytes));
    const struct plan_expr expr = {.kind = PLAN_EXPR_CONST, .arg = bytes, .aux = sink.n};
    return plan_arena_new(state->arena, &expr, sizeof expr, out);
}

/* A property, or a column, that is not known to hold only the tags wanted (or null) raises where it holds another. Not
 * in SPARQL, where such a value is an error that drops the row, nor in Gremlin, whose lowering writes no such
 * operand. */
cn_status opt_type_flags(struct opt_state *state, plan_ref ref, uint32_t wanted, uint8_t *flags)
{
    struct plan_expr expr;
    if (state->cmp_mode > VAL_CMP_CYPHER) return CN_OK;
    CN_TRY(plan_arena_read(state->arena, ref, &expr, sizeof expr));
    const uint32_t tags = expr.type.tags == 0 ? PLAN_TYPE_ANY_TAGS : expr.type.tags;
    if ((expr.kind == PLAN_EXPR_PROP || expr.kind == PLAN_EXPR_COLUMN) && (tags & ~(wanted | 1u << FMT_TAG_NULL)))
        *flags |= OPT_EXPR_MAY_FAIL;
    return CN_OK;
}

static const uint32_t boolean_tags = 1u << FMT_TAG_TRUE | 1u << FMT_TAG_FALSE;

cn_status opt_cond_scan(struct opt_state *state, plan_ref root, plan_ref *cols, uint8_t *flags)
{
    CN_TRY(opt_type_flags(state, root, boolean_tags, flags));
    return opt_expr_scan(state, root, cols, flags);
}

cn_status opt_expr_scan(struct opt_state *state, plan_ref root, plan_ref *cols, uint8_t *flags)
{
    struct plan_arena *arena = state->arena;
    plan_ref queue = 0;
    uint64_t n = 1;
    CN_TRY(plan_list_append(arena, &queue, root));
    for (uint64_t index = 0; index < n; index++) {
        plan_ref ref = 0;
        struct plan_expr expr;
        CN_TRY(plan_list_get(arena, queue, index, &ref));
        CN_TRY(plan_arena_read(arena, ref, &expr, sizeof expr));
        if (expr.kind == PLAN_EXPR_CALL) CN_TRY(fold_date(state, ref, &expr));
        if (expr.kind == PLAN_EXPR_CALL)
            CN_TRY(call_flags(state, &expr, flags));
        else
            *flags |= opt_kind_flags(&expr);
        if (expr.kind == PLAN_EXPR_PROP && expr.child_count == 1) {
            // Of a computed value: only a map or a temporal has fields.
            struct plan_expr owner;
            plan_ref owner_ref = 0;
            CN_TRY(plan_list_get(arena, expr.children, 0, &owner_ref));
            CN_TRY(plan_arena_read(arena, owner_ref, &owner, sizeof owner));
            if (owner.kind != PLAN_EXPR_COLUMN && owner.kind != PLAN_EXPR_PARAM) *flags |= OPT_EXPR_MAY_FAIL;
        }
        if (expr.kind == PLAN_EXPR_COLUMN) {
            cn_status status = CN_OK;
            bool seen = opt_list_has(arena, *cols, expr.arg, &status);
            CN_TRY(status);
            if (!seen) CN_TRY(plan_list_append(arena, cols, expr.arg));
        }
        const bool logic = expr.kind == PLAN_EXPR_AND || expr.kind == PLAN_EXPR_OR || expr.kind == PLAN_EXPR_XOR ||
                           expr.kind == PLAN_EXPR_NOT;
        for (uint32_t child = 0; child < expr.child_count; child++) {
            plan_ref next = 0;
            CN_TRY(plan_list_get(arena, expr.children, child, &next));
            if (logic) CN_TRY(opt_type_flags(state, next, boolean_tags, flags));
            if (expr.kind == PLAN_EXPR_IN && child == 1) CN_TRY(opt_type_flags(state, next, 1u << FMT_TAG_LIST, flags));
            // The bounds of a SLICE, and the filter and mapping of a comprehension, may be absent: a child of 0.
            if (next == 0) continue;
            CN_TRY(plan_list_append(arena, &queue, next));
            n++;
        }
    }
    return CN_OK;
}

struct opt_copy_pair {
    plan_ref src;
    plan_ref dst;
    bool map_entry; /* a MAP's child: its PROP names an entry, not a property read */
    uint8_t pad[7];
};

cn_status opt_expr_copy(struct plan_arena *arena, plan_ref root, const struct opt_col_map *map, plan_ref *out)
{
    struct plan_expr blank = {0};
    struct opt_copy_pair pair = {.src = root};
    plan_ref queue = 0, item = 0;
    CN_TRY(plan_arena_new(arena, &blank, sizeof blank, &pair.dst));
    *out = pair.dst;
    CN_TRY(plan_arena_new(arena, &pair, sizeof pair, &item));
    CN_TRY(plan_list_append(arena, &queue, item));
    uint64_t n = 1;
    for (uint64_t index = 0; index < n; index++) {
        struct plan_expr expr;
        CN_TRY(plan_list_get(arena, queue, index, &item));
        CN_TRY(plan_arena_read(arena, item, &pair, sizeof pair));
        CN_TRY(plan_arena_read(arena, pair.src, &expr, sizeof expr));
        struct plan_expr copy = expr;
        copy.children = 0;
        if (expr.kind == PLAN_EXPR_COLUMN) CN_TRY(map->map(map->ctx, expr.arg, &copy.arg));
        bool hit = false;
        if (expr.kind == PLAN_EXPR_PROP && !pair.map_entry && map->prop != nullptr)
            CN_TRY(map->prop(map->ctx, &expr, &hit, &copy.arg));
        if (hit) {
            copy = (struct plan_expr){.kind = PLAN_EXPR_COLUMN, .type = expr.type, .arg = copy.arg};
            CN_TRY(plan_arena_write(arena, pair.dst, &copy, sizeof copy));
            continue;
        }
        for (uint32_t child = 0; child < expr.child_count; child++) {
            struct opt_copy_pair next = {.map_entry = expr.kind == PLAN_EXPR_MAP};
            CN_TRY(plan_list_get(arena, expr.children, child, &next.src));
            if (next.src == 0) {
                CN_TRY(plan_list_append(arena, &copy.children, 0));
                continue;
            }
            CN_TRY(plan_arena_new(arena, &blank, sizeof blank, &next.dst));
            CN_TRY(plan_list_append(arena, &copy.children, next.dst));
            CN_TRY(plan_arena_new(arena, &next, sizeof next, &item));
            CN_TRY(plan_list_append(arena, &queue, item));
            n++;
        }
        CN_TRY(plan_arena_write(arena, pair.dst, &copy, sizeof copy));
    }
    return CN_OK;
}

cn_status opt_expr_make(struct plan_arena *arena, uint8_t kind, uint8_t oper, uint64_t arg, const plan_ref *children,
                        uint32_t n, plan_ref *out)
{
    struct plan_expr expr = {.kind = kind, .op = oper, .arg = arg, .child_count = n};
    expr.type.tags = PLAN_TYPE_ANY_TAGS;
    for (uint32_t index = 0; index < n; index++) CN_TRY(plan_list_append(arena, &expr.children, children[index]));
    return plan_arena_new(arena, &expr, sizeof expr, out);
}
