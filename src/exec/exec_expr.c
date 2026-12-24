#include "exec_internal.h"
#include "pc.h"

#include <math.h>

/* One postfix step: the kind, op and argument of a plan_expr, with its child count. extra holds a jump target, the
 * bounds present in a SLICE, the number of one-item lists around a LIST, or, for a name looked up at run time, the
 * names_added + 1 of its last miss. */
struct insn {
    uint8_t kind;
    uint8_t op;
    uint16_t flags;
    uint32_t argc;
    uint64_t arg;
    uint64_t aux;
    uint64_t extra;
};
static_assert(sizeof(struct insn) == 32);

/* Steps that belong to the evaluator itself, numbered after the plan's kinds. */
enum : uint8_t {
    X_IN_CHECK = 64,
    X_GUARD,
    X_COALESCE,
    X_MAP_KEY,     /* a MAP entry: leaves its key's name, then its value */
    X_SUBJECT,     /* HAS_LABELS: the element its LABEL and WILDCARD steps test */
    X_LOOP_OPEN,   /* pops a list and opens a loop at depth arg; null jumps to extra with null */
    X_LOOP_NEXT,   /* the loop's next item, or a jump to extra once there is none */
    X_LOOP_STEP,   /* pops the body's value: back to extra, or ahead to the end once decided */
    X_LOOP_SKIP,   /* pops a comprehension's filter: back to extra unless true */
    X_LOOP_ADD,    /* a comprehension's item, popped or the loop's own (argc 0): adds it, back to extra */
    X_JUMP,        /* to extra */
    X_JUMP_UNLESS, /* pops a condition: to extra unless true */
    X_CASE_TEST,   /* pops a when and compares it with the tested value under it: to extra unless equal */
    X_SWAP_DROP,   /* drops the value under the top: a simple CASE's tested value */
    X_CASE_MISS,   /* pops argc, pushes null or, under PLAN_CASE_UNBOUND_ON_MISS, unbound */
    X_BUILD_OPEN,  /* opens the builder of a LIST of more than LIST_DIRECT items */
    X_BUILD_ADD,   /* pops an item into the innermost builder */
    X_MAP_JOIN,    /* pops two maps, pushes their union; the upper one's entry wins */
    X_ONCE,        /* a call no row changes: pushes the value kept in cell arg and jumps to extra, once there is one */
    X_ONCE_KEEP,   /* keeps the call's value in cell arg */
};

enum : uint32_t {
    BLOCK_INSNS = PLAN_OBJECT_MAX / sizeof(struct insn),
    BLOCK_BYTES = BLOCK_INSNS * sizeof(struct insn),
    STACK_BYTES = MEM_SLAB_BYTES / 2, /* the value stack and its marks in the expression scratch slab */
    STACK_VALUES = STACK_BYTES / (sizeof(val_ref) + sizeof(uint32_t)),
    CANCEL_STEPS = 4096,
    LIST_DIRECT = 8, /* a longer LIST adds its items to a builder one by one, so they never share the stack or bytes */
    MAP_CHUNK = 64,  /* a longer MAP is built this many entries at a time and joined */
    ONCE_BYTES = 32, /* a kept value's encoding is stored in elements of this size */
};

/* The part of a window of elements that lies deeper than the window: the window's lower half moves here when it fills
 * and comes back when the window runs empty. */
struct deep {
    struct pc_stack stack;
    uint64_t n;
    bool open;
};

static cn_status deep_spill(struct deep *deep, struct run_ctx *run, void *window, uint32_t elem, uint32_t n)
{
    const uint8_t *from = window;
    if (!deep->open) CN_TRY(pc_stack_open(&deep->stack, run, elem));
    deep->open = true;
    for (uint32_t i = 0; i < n / 2; i++) {
        CN_TRY(pc_stack_push(&deep->stack, from + (size_t)i * elem));
        deep->n++;
    }
    memmove(window, from + (size_t)(n / 2) * elem, (size_t)(n - n / 2) * elem);
    return CN_OK;
}

/* Puts back elements under the n in the window; the caller has checked that deep holds them. */
static cn_status deep_fill(struct deep *deep, void *window, uint32_t elem, uint32_t n, uint32_t back)
{
    uint8_t *to = window;
    memmove(to + (size_t)back * elem, to, (size_t)n * elem);
    for (uint32_t i = back; i-- > 0;) {
        CN_TRY(pc_stack_pop(&deep->stack, to + (size_t)i * elem));
        deep->n--;
    }
    return CN_OK;
}

static void deep_close(struct deep *deep)
{
    if (deep->open) pc_stack_close(&deep->stack);
    deep->open = false;
}

struct expr {
    struct exec_ctx *ctx;
    plan_ref blocks; /* arena list of instruction blocks */
    plan_ref first;  /* blocks' first item: most programs fit it, and a row then walks no list */
    uint32_t n_insn;
    uint8_t mode;
    uint8_t int_overflow;
    uint8_t div_zero;
    uint8_t open;
};
static_assert(sizeof(struct expr) <= sizeof(struct exec_expr));

static struct expr *state(struct exec_expr *compiled)
{
    return (struct expr *)(void *)compiled->state;
}

static cn_status unsupported(struct exec_ctx *ctx, const char *what)
{
    return base_error_set(ctx->run.error, CN_ERR_UNSUPPORTED, 0, what);
}

/* The number of children a kind takes, or UINT32_MAX for a kind that this version does not evaluate. */
static uint32_t arity(uint8_t kind, uint8_t oper, uint32_t child_count)
{
    switch (kind) {
    case PLAN_EXPR_CONST:
    case PLAN_EXPR_PARAM:
    case PLAN_EXPR_COLUMN: return child_count == 0 ? 0 : UINT32_MAX;
    case PLAN_EXPR_NOT:
    case PLAN_EXPR_IS_NULL: return child_count == 1 ? 1 : UINT32_MAX;
    case PLAN_EXPR_COMPARE: return child_count == 2 && oper >= PLAN_CMP_EQ && oper <= PLAN_CMP_GE ? 2 : UINT32_MAX;
    case PLAN_EXPR_ARITH:
        if (oper == PLAN_ARITH_NEG) return child_count == 1 ? 1 : UINT32_MAX;
        return child_count == 2 && oper >= PLAN_ARITH_ADD && oper <= PLAN_ARITH_POW ? 2 : UINT32_MAX;
    case PLAN_EXPR_AND:
    case PLAN_EXPR_OR:
    case PLAN_EXPR_XOR: return child_count >= 2 ? child_count : UINT32_MAX;
    case PLAN_EXPR_CALL:
    case PLAN_EXPR_LIST:
    case PLAN_EXPR_MAP: return child_count;
    case PLAN_EXPR_PROP: return child_count == (oper == PLAN_PROP_PAIR ? 2u : 1u) ? child_count : UINT32_MAX;
    case PLAN_EXPR_IN:
    case PLAN_EXPR_INDEX:
    case PLAN_EXPR_HAS_LABELS: return child_count == 2 ? 2 : UINT32_MAX;
    case PLAN_EXPR_SLICE: return child_count == 3 ? 3 : UINT32_MAX;
    case PLAN_EXPR_QUANTIFIER:
        return child_count == 2 && oper >= PLAN_QUANT_ALL && oper <= PLAN_QUANT_SINGLE ? 2 : UINT32_MAX;
    case PLAN_EXPR_COMPREHENSION:
        if (oper == PLAN_COMPREHEND_LIST) return child_count == 3 ? 3 : UINT32_MAX;
        return oper == PLAN_COMPREHEND_REDUCE && child_count == 4 ? 4 : UINT32_MAX;
    case PLAN_EXPR_CASE:
        if (oper == PLAN_CASE_SEARCHED) return child_count >= 2 ? child_count : UINT32_MAX;
        return oper == PLAN_CASE_SIMPLE && child_count >= 3 ? child_count : UINT32_MAX;
    case PLAN_EXPR_SUBQUERY:
        return oper >= PLAN_SUBQUERY_EXISTS && oper <= PLAN_SUBQUERY_VALUE ? child_count : UINT32_MAX;
    case PLAN_EXPR_LOCAL:
    case PLAN_EXPR_LABEL:
    case PLAN_EXPR_WILDCARD: return child_count == 0 ? 0 : UINT32_MAX;
    default: return UINT32_MAX;
    }
}

/* Writes the n insns of the scratch to a new arena object of exactly their size. Most programs are a few insns, and
 * there is one per Values cell, so a full block for each would fill the arena with empty space. */
static cn_status flush_block(struct expr *prog, const struct insn *insns, uint32_t n)
{
    struct plan_arena *arena = prog->ctx->arena;
    plan_ref block = 0;
    void *pinned = nullptr;
    CN_TRY(plan_arena_alloc(arena, n * (uint32_t)sizeof *insns, &block));
    CN_TRY(plan_arena_pin(arena, block, &pinned));
    memcpy(pinned, insns, n * sizeof *insns);
    plan_arena_unpin(arena, block);
    return plan_list_append(arena, &prog->blocks, block);
}

/* Appends one step, and writes the scratch block out when it fills. */
static cn_status emit(struct expr *prog, struct insn *insns, const struct insn *insn)
{
    insns[prog->n_insn % BLOCK_INSNS] = *insn;
    if (++prog->n_insn % BLOCK_INSNS != 0) return CN_OK;
    return flush_block(prog, insns, BLOCK_INSNS);
}

/* The step at pos, either in the scratch block or in a block already written out, which is then pinned as *block until
 * it is unpinned. */
static cn_status step_at(struct expr *prog, struct insn *insns, uint32_t pos, struct insn **slot, plan_ref *block)
{
    *slot = &insns[pos % BLOCK_INSNS];
    *block = 0;
    if (pos / BLOCK_INSNS == prog->n_insn / BLOCK_INSNS) return CN_OK;
    struct insn *pinned = nullptr;
    CN_TRY(plan_list_get(prog->ctx->arena, prog->blocks, pos / BLOCK_INSNS, block));
    CN_TRY(plan_arena_pin(prog->ctx->arena, *block, (void **)&pinned));
    *slot = &pinned[pos % BLOCK_INSNS];
    return CN_OK;
}

/* Sets the jump target of the step at pos; *old gets the target it held, which links the jumps of a CASE to its end
 * until that end is known. */
static cn_status patch(struct expr *prog, struct insn *insns, uint32_t pos, uint64_t target, uint64_t *old, bool append)
{
    struct insn *slot = nullptr;
    plan_ref block = 0;
    CN_TRY(step_at(prog, insns, pos, &slot, &block));
    if (old != nullptr) *old = slot->extra;
    slot->extra = target;
    if (append) {
        if (slot->kind == X_LOOP_OPEN)
            slot->op = PLAN_COMPREHEND_LIST;
        else
            *slot = (struct insn){.kind = X_SWAP_DROP, .argc = 2};
    }
    if (block != 0) plan_arena_unpin(prog->ctx->arena, block);
    return CN_OK;
}

struct walk_frame {
    plan_ref node;
    uint32_t next_child;
    uint32_t child_count; /* UINT32_MAX until the node is read */
    uint32_t loop;        /* a loop's X_LOOP_OPEN, or a CASE's last test */
    uint32_t chain;       /* a CASE's jumps to its end: the last one's position + 1, each linking the one before */
    plan_ref in_cache;
    uint32_t reads;
    bool append;
    bool coalesce;
    uint8_t parent_kind;
    uint8_t present; /* SLICE: bit i for each child the plan gives; an absent bound is child 0 */
};

/* The child before which a loop opens: the body for a quantifier, the filter for a comprehension, or UINT32_MAX when
 * there is no loop. */
static uint32_t loop_child(const struct plan_expr *node)
{
    if (node->kind == PLAN_EXPR_QUANTIFIER) return 1;
    if (node->kind != PLAN_EXPR_COMPREHENSION) return UINT32_MAX;
    return node->op == PLAN_COMPREHEND_REDUCE ? 2 : 1;
}

/* The children that the plan allows to be 0: the bounds of a SLICE, the filter of a comprehension and the mapping of a
 * list comprehension. */
static bool optional_child(const struct plan_expr *node, uint32_t idx)
{
    if (node->kind == PLAN_EXPR_SLICE) return idx > 0;
    return node->kind == PLAN_EXPR_COMPREHENSION && idx >= loop_child(node) &&
           (idx == loop_child(node) || node->op == PLAN_COMPREHEND_LIST);
}

/* The end of a CASE branch: a simple CASE drops its tested value, then comes a jump to the end, and the last test jumps
 * here when it misses. */
static cn_status case_branch_end(struct expr *prog, struct insn *insns, struct walk_frame *frame, bool simple)
{
    if (simple) CN_TRY(emit(prog, insns, &(struct insn){.kind = X_SWAP_DROP, .argc = 2}));
    CN_TRY(emit(prog, insns, &(struct insn){.kind = X_JUMP, .extra = frame->chain}));
    frame->chain = prog->n_insn;
    return patch(prog, insns, frame->loop, prog->n_insn, nullptr, false);
}

/* The steps that a node takes before its child idx: the subject of a label test, the head of a loop before its filter
 * or body, the filter test of a comprehension, and the tests and jumps of a CASE. */
static cn_status between(struct expr *prog, struct insn *insns, struct walk_frame *frame, const struct plan_expr *node,
                         uint32_t idx, uint32_t *loops)
{
    if (idx && (node->kind == PLAN_EXPR_AND || node->kind == PLAN_EXPR_OR || frame->coalesce)) {
        CN_TRY(emit(prog, insns,
                    &(struct insn){
                        .kind = X_GUARD, .op = node->kind, .argc = frame->coalesce ? 1 : idx, .extra = frame->chain}));
        frame->chain = prog->n_insn;
        return CN_OK;
    }
    if (idx == 1 && node->kind == PLAN_EXPR_IN && prog->ctx->stmt && prog->ctx->compiled &&
        (prog->mode == VAL_CMP_CYPHER || prog->mode == VAL_CMP_GREMLIN)) {
        struct exec_ctx *ctx = prog->ctx;
        struct plan_expr rhs;
        plan_ref ref;
        CN_TRY(plan_list_get(ctx->arena, node->children, idx, &ref));
        CN_TRY(exec_object_get(ctx, ref, &rhs, sizeof rhs));
        bool fixed = rhs.kind == PLAN_EXPR_PARAM || rhs.kind == PLAN_EXPR_CONST || rhs.kind == PLAN_EXPR_LIST;
        for (uint32_t i = 0; fixed && i < rhs.child_count; i++) {
            struct plan_expr child;
            CN_TRY(plan_list_get(ctx->arena, rhs.children, i, &ref));
            CN_TRY(exec_object_get(ctx, ref, &child, sizeof child));
            fixed = child.kind == PLAN_EXPR_CONST || child.kind == PLAN_EXPR_PARAM;
        }
        if (fixed) {
            CN_TRY(plan_arena_alloc(ctx->arena, 8, &frame->in_cache));
            frame->loop = prog->n_insn;
            ctx->serial = 1;
            return emit(prog, insns, &(struct insn){.kind = X_IN_CHECK, .arg = frame->in_cache, .argc = 1});
        }
    }
    if (idx == 1 && node->kind == PLAN_EXPR_HAS_LABELS) return emit(prog, insns, &(struct insn){.kind = X_SUBJECT});
    if (node->kind == PLAN_EXPR_LIST) {
        if (node->child_count <= LIST_DIRECT) return CN_OK;
        return emit(prog, insns, &(struct insn){.kind = idx == 0 ? X_BUILD_OPEN : X_BUILD_ADD, .argc = idx != 0});
    }
    if (node->kind == PLAN_EXPR_MAP) {
        if (idx == 0 || idx % MAP_CHUNK != 0) return CN_OK;
        CN_TRY(emit(prog, insns, &(struct insn){.kind = PLAN_EXPR_MAP, .argc = 2 * MAP_CHUNK}));
        return idx == MAP_CHUNK ? CN_OK : emit(prog, insns, &(struct insn){.kind = X_MAP_JOIN, .argc = 2});
    }
    if (node->kind == PLAN_EXPR_CASE) {
        bool simple = node->op == PLAN_CASE_SIMPLE;
        if (idx <= (uint32_t)simple) return CN_OK;
        if ((idx - simple) % 2 == 0) return case_branch_end(prog, insns, frame, simple);
        frame->loop = prog->n_insn;
        return emit(prog, insns, &(struct insn){.kind = simple ? X_CASE_TEST : X_JUMP_UNLESS, .argc = 1});
    }
    uint32_t open = loop_child(node);
    if (idx == open + 1 && node->kind == PLAN_EXPR_COMPREHENSION && (frame->present >> open & 1u))
        return emit(prog, insns, &(struct insn){.kind = X_LOOP_SKIP, .argc = 1, .extra = frame->loop + 1});
    if (idx != open) return CN_OK;
    frame->loop = prog->n_insn;
    CN_TRY(
        emit(prog, insns,
             &(struct insn){.kind = X_LOOP_OPEN, .op = node->op, .argc = open, .arg = (*loops)++, .aux = node->kind}));
    return emit(prog, insns, &(struct insn){.kind = X_LOOP_NEXT});
}

/* The end of a CASE: a miss or the end of the last branch, after which its jumps to the end are patched. A CASE has no
 * step of its own. */
static cn_status case_finish(struct expr *prog, struct insn *insns, struct walk_frame *frame,
                             const struct plan_expr *node)
{
    bool simple = node->op == PLAN_CASE_SIMPLE;
    if ((node->child_count - simple) % 2 == 0) {
        CN_TRY(case_branch_end(prog, insns, frame, simple));
        CN_TRY(emit(prog, insns, &(struct insn){.kind = X_CASE_MISS, .flags = node->flags, .argc = simple}));
    } else if (simple) {
        CN_TRY(emit(prog, insns, &(struct insn){.kind = X_SWAP_DROP, .argc = 2}));
    }
    for (uint64_t pos = frame->chain; pos != 0;)
        CN_TRY(patch(prog, insns, (uint32_t)pos - 1, prog->n_insn, &pos, false));
    return CN_OK;
}

static cn_status child_expr(struct exec_ctx *ctx, const struct plan_expr *node, uint32_t i, struct plan_expr *out)
{
    plan_ref ref;
    CN_TRY(plan_list_get(ctx->arena, node->children, i, &ref));
    return exec_object_get(ctx, ref, out, sizeof *out);
}

/* The node's own step once all its children are in. A loop closes here, so its jumps are patched. */
static cn_status finish(struct expr *prog, struct insn *insns, struct walk_frame *frame, const struct plan_expr *node,
                        uint32_t *loops)
{
    struct insn insn = {node->kind, node->op, node->flags, node->child_count, node->arg, node->aux, 0};
    switch (node->kind) {
    case PLAN_EXPR_AND:
    case PLAN_EXPR_OR:
    case PLAN_EXPR_CALL:
        if (frame->coalesce) insn = (struct insn){.kind = X_COALESCE, .argc = 1};
        CN_TRY(emit(prog, insns, &insn));
        if (frame->in_cache != 0) {
            CN_TRY(emit(prog, insns, &(struct insn){.kind = X_ONCE_KEEP, .arg = frame->in_cache, .argc = 1}));
            CN_TRY(patch(prog, insns, frame->loop, prog->n_insn, nullptr, false));
        }
        for (uint64_t pos = frame->chain; pos;)
            CN_TRY(patch(prog, insns, (uint32_t)pos - 1, prog->n_insn, &pos, false));
        return CN_OK;
    case PLAN_EXPR_IN:
        insn.extra = frame->in_cache;
        if (insn.extra) CN_TRY(patch(prog, insns, frame->loop, prog->n_insn + 1, nullptr, false));
        break;
    case PLAN_EXPR_PROP:
        if (node->op == PLAN_PROP_PAIR) return frame->parent_kind == PLAN_EXPR_MAP ? CN_OK : CN_ERR_INTERNAL;
        if (frame->parent_kind == PLAN_EXPR_MAP) insn.kind = X_MAP_KEY;
        break;
    case PLAN_EXPR_LIST:
        if (node->child_count == 1) {
            // A list of one short list adds one level to the step that builds the inner list, which writes all levels
            // at once from the outside in.
            struct plan_expr child;
            CN_TRY(child_expr(prog->ctx, node, 0, &child));
            if (child.kind == PLAN_EXPR_LIST && child.child_count <= LIST_DIRECT) {
                struct insn *last = nullptr;
                plan_ref block = 0;
                CN_TRY(step_at(prog, insns, prog->n_insn - 1, &last, &block));
                last->extra++;
                if (block != 0) plan_arena_unpin(prog->ctx->arena, block);
                return CN_OK;
            }
        }
        if (node->child_count <= LIST_DIRECT) break;
        CN_TRY(emit(prog, insns, &(struct insn){.kind = X_BUILD_ADD, .argc = 1}));
        insn = (struct insn){.kind = PLAN_EXPR_COMPREHENSION}; /* the builder ends as a list comprehension does */
        break;
    case PLAN_EXPR_MAP:
        if (node->child_count <= MAP_CHUNK) {
            insn.argc = 2 * node->child_count;
            break;
        }
        insn.argc = 2 * (node->child_count - (node->child_count - 1) / MAP_CHUNK * MAP_CHUNK);
        CN_TRY(emit(prog, insns, &insn));
        insn = (struct insn){.kind = X_MAP_JOIN, .argc = 2};
        break;
    case PLAN_EXPR_SLICE:
        insn.argc = 1u + (frame->present >> 1 & 1u) + (frame->present >> 2 & 1u);
        insn.extra = frame->present;
        break;
    case PLAN_EXPR_CASE: return case_finish(prog, insns, frame, node);
    case PLAN_EXPR_QUANTIFIER:
    case PLAN_EXPR_COMPREHENSION: {
        uint32_t body = node->child_count - 1;
        bool quantifier = node->kind == PLAN_EXPR_QUANTIFIER;
        if (frame->append) CN_TRY(patch(prog, insns, prog->n_insn - 1, 0, nullptr, true));
        CN_TRY(emit(prog, insns,
                    &(struct insn){.kind = quantifier ? X_LOOP_STEP : X_LOOP_ADD,
                                   .op = node->op,
                                   .argc = frame->present >> body & 1u,
                                   .extra = frame->loop + 1}));
        CN_TRY(patch(prog, insns, frame->loop, prog->n_insn + 1, nullptr, frame->append));
        CN_TRY(patch(prog, insns, frame->loop + 1, prog->n_insn, nullptr, false));
        insn.argc = 0;
        --*loops;
        break;
    }
    default: break;
    }
    return emit(prog, insns, &insn);
}

/* Arena objects are 8-aligned and at least 8 bytes long, so ref / 8 names exactly one object. */
cn_status exec_compiled_get(struct exec_ctx *ctx, plan_ref ref, uint64_t out[2])
{
    out[0] = out[1] = 0;
    return ctx->compiled != nullptr && ref != 0 ? pc_array_get(ctx->compiled, ref / 8, out) : CN_OK;
}

cn_status exec_compiled_put(struct exec_ctx *ctx, plan_ref ref, uint64_t first, uint64_t second)
{
    const uint64_t entry[2] = {first, second};
    return ctx->compiled != nullptr && ref != 0 ? pc_array_set(ctx->compiled, ref / 8, entry) : CN_OK;
}

cn_status exec_compiled_save(struct exec_ctx *ctx, plan_ref ref, const void *bytes, uint32_t n)
{
    uint64_t cached[2];
    void *pinned = nullptr;
    if (ctx->compiled == nullptr) return CN_OK;
    CN_TRY(exec_compiled_get(ctx, ref, cached));
    plan_ref object = cached[0];
    if (object == 0) CN_TRY(plan_arena_alloc(ctx->arena, n, &object));
    CN_TRY(plan_arena_pin(ctx->arena, object, &pinned));
    memcpy(pinned, bytes, n);
    plan_arena_unpin(ctx->arena, object);
    return cached[0] == 0 ? exec_compiled_put(ctx, ref, object, n) : CN_OK;
}

cn_status exec_compiled_load(struct exec_ctx *ctx, plan_ref ref, void *out, uint32_t n, bool *found)
{
    uint64_t cached[2];
    CN_TRY(exec_compiled_get(ctx, ref, cached));
    *found = cached[0] != 0;
    if (!*found) return CN_OK;
    if (cached[1] != n) return CN_ERR_INTERNAL;
    return exec_object_get(ctx, cached[0], out, n);
}

static bool row_value(const struct plan_expr *expr)
{
    return expr->kind == PLAN_EXPR_CONST || expr->kind == PLAN_EXPR_PARAM;
}

cn_status exec_call_fixed(struct plan_arena *arena, const struct exec_funcs *funcs, const struct plan_expr *call,
                          bool *fixed)
{
    const struct func_entry *entry =
        call->kind == PLAN_EXPR_CALL && call->arg <= UINT32_MAX ? exec_func_get(funcs, (uint32_t)call->arg) : nullptr;
    *fixed = entry != nullptr && entry->kind == FUNC_SCALAR && entry->side_effect == FUNC_FX_NONE &&
             (entry->flags & (FUNC_DETERMINISTIC | FUNC_HOSTED | FUNC_READS_RANDOM)) == FUNC_DETERMINISTIC;
    for (uint32_t i = 0; *fixed && i < call->child_count; i++) {
        struct plan_expr arg, item;
        plan_ref ref = 0;
        CN_TRY(plan_list_get(arena, call->children, i, &ref));
        CN_TRY(plan_arena_read(arena, ref, &arg, sizeof arg));
        const bool map = arg.kind == PLAN_EXPR_MAP;
        *fixed = row_value(&arg) || map || arg.kind == PLAN_EXPR_LIST;
        for (uint32_t at = 0; *fixed && at < arg.child_count; at++) {
            CN_TRY(plan_list_get(arena, arg.children, at, &ref));
            CN_TRY(plan_arena_read(arena, ref, &item, sizeof item));
            if (map) { // an entry: a PROP over its value
                *fixed = item.kind == PLAN_EXPR_PROP && item.op != PLAN_PROP_PAIR && item.child_count == 1;
                if (!*fixed) break;
                CN_TRY(plan_list_get(arena, item.children, 0, &ref));
                CN_TRY(plan_arena_read(arena, ref, &item, sizeof item));
            }
            *fixed = row_value(&item);
        }
    }
    return CN_OK;
}

/* Only the leading local may read the accumulator. Other reads need a complete list at every iteration. */
static cn_status append_shape(struct exec_ctx *ctx, const struct plan_expr *node, uint32_t depth, bool *append)
{
    struct plan_expr initial, body, left, right;
    CN_TRY(child_expr(ctx, node, 0, &initial));
    CN_TRY(child_expr(ctx, node, 3, &body));
    if (initial.kind != PLAN_EXPR_LIST || body.kind != PLAN_EXPR_ARITH || body.op != PLAN_ARITH_ADD) return CN_OK;
    CN_TRY(child_expr(ctx, &body, 0, &left));
    CN_TRY(child_expr(ctx, &body, 1, &right));
    *append = left.kind == PLAN_EXPR_LOCAL && left.arg == depth && left.aux && right.kind == PLAN_EXPR_LIST;
    return CN_OK;
}

/* Walks the plan_expr tree in post-order with an explicit stack, so depth uses no C stack; the frames past depth_max
 * continue in deep. */
static cn_status walk(struct expr *prog, struct insn *insns, struct walk_frame *stack, uint32_t depth_max,
                      struct deep *deep, plan_ref expr)
{
    struct exec_ctx *ctx = prog->ctx;
    uint32_t depth = 0;
    uint32_t loops = 0, reads = 0;
    stack[depth++] = (struct walk_frame){.node = expr, .child_count = UINT32_MAX};
    while (depth > 0) {
        struct walk_frame *top = &stack[depth - 1];
        struct plan_expr node;
        CN_TRY(exec_object_get(ctx, top->node, &node, sizeof node));
        if (top->child_count == UINT32_MAX) {
            if (arity(node.kind, node.op, node.child_count) == UINT32_MAX)
                return unsupported(ctx, "expression not supported by the executor");
            if (top->parent_kind == PLAN_EXPR_MAP && node.kind != PLAN_EXPR_PROP) return CN_ERR_INTERNAL;
            if (node.kind == PLAN_EXPR_SUBQUERY || node.kind == PLAN_EXPR_PARAM) ctx->serial = 1;
            if (node.kind == PLAN_EXPR_CALL) {
                const struct func_entry *f = exec_func_get(ctx->funcs, (uint32_t)node.arg);
                top->coalesce = f && !(f->flags & FUNC_HOSTED) && f->name_len == 8 && !memcmp(f->name, "coalesce", 8);
                if (!f || !(f->flags & FUNC_DETERMINISTIC) || (f->flags & (FUNC_HOSTED | FUNC_READS_RANDOM)) ||
                    f->side_effect != FUNC_FX_NONE)
                    ctx->serial = 1;
                bool fixed = false;
                // The root call stays the last step, where exec_expr_root_call finds it.
                if (depth > 1 && !top->coalesce && ctx->stmt != nullptr && ctx->compiled != nullptr)
                    CN_TRY(exec_call_fixed(ctx->arena, ctx->funcs, &node, &fixed));
                if (fixed) {
                    CN_TRY(plan_arena_alloc(ctx->arena, 8, &top->in_cache));
                    top->loop = prog->n_insn;
                    CN_TRY(emit(prog, insns, &(struct insn){.kind = X_ONCE, .arg = top->in_cache}));
                }
            }
            if (node.kind == PLAN_EXPR_LOCAL && node.aux) reads++;
            top->child_count = node.child_count;
        }
        if (top->next_child < top->child_count) {
            uint32_t idx = top->next_child++;
            plan_ref child = 0;
            CN_TRY(plan_list_get(ctx->arena, node.children, idx, &child));
            if (child == 0 && !optional_child(&node, idx)) return CN_ERR_INTERNAL;
            if (idx == 2 && node.kind == PLAN_EXPR_COMPREHENSION && node.op == PLAN_COMPREHEND_REDUCE) {
                top->reads = reads;
                CN_TRY(append_shape(ctx, &node, loops, &top->append));
            }
            CN_TRY(between(prog, insns, top, &node, idx, &loops));
            if (child == 0) continue;
            top->present |= (uint8_t)(1u << (idx & 7));
            if (depth == depth_max) {
                CN_TRY(deep_spill(deep, &ctx->run, stack, sizeof *stack, depth));
                depth -= depth / 2;
            }
            stack[depth++] = (struct walk_frame){.node = child, .child_count = UINT32_MAX, .parent_kind = node.kind};
            continue;
        }
        if (reads - top->reads != 1) top->append = false;
        CN_TRY(finish(prog, insns, top, &node, &loops));
        if (--depth == 0 && deep->n != 0) {
            depth = deep->n < depth_max / 2 ? (uint32_t)deep->n : depth_max / 2;
            CN_TRY(deep_fill(deep, stack, sizeof *stack, 0, depth));
        }
    }
    return CN_OK;
}

cn_status exec_expr_open(struct exec_expr *compiled, struct exec_ctx *ctx, plan_ref expr)
{
    memset(compiled, 0, sizeof *compiled);
    struct expr *prog = state(compiled);
    struct plan_sem sem;
    CN_TRY(plan_sem_get(ctx->arena, &sem));
    *prog = (struct expr){.ctx = ctx,
                          .mode = sem.cmp_mode != 0 ? sem.cmp_mode : VAL_CMP_CYPHER,
                          .int_overflow = sem.int_overflow,
                          .div_zero = sem.div_zero,
                          .open = 1};
    uint64_t cached[2];
    CN_TRY(exec_compiled_get(ctx, expr, cached));
    if (cached[0] != 0) {
        prog->blocks = cached[0];
        prog->n_insn = (uint32_t)cached[1];
        return prog->n_insn == 0 ? CN_OK : plan_list_get(ctx->arena, prog->blocks, 0, &prog->first);
    }
    uint8_t *scratch = sch_worker_scratch(ctx->sch, SCH_SCRATCH_EXPRESSION).ptr;
    struct insn *insns = (struct insn *)(void *)scratch;
    struct walk_frame *stack = (struct walk_frame *)(void *)(scratch + BLOCK_BYTES);
    struct deep deep = {0};
    cn_status status = walk(prog, insns, stack, (MEM_SLAB_BYTES - BLOCK_BYTES) / sizeof *stack, &deep, expr);
    deep_close(&deep);
    CN_TRY(status);
    if (prog->n_insn % BLOCK_INSNS != 0) CN_TRY(flush_block(prog, insns, prog->n_insn % BLOCK_INSNS));
    if (prog->n_insn != 0) CN_TRY(plan_list_get(ctx->arena, prog->blocks, 0, &prog->first));
    return exec_compiled_put(ctx, expr, prog->blocks, prog->n_insn);
}

void exec_expr_close(struct exec_expr *expr)
{
    memset(expr, 0, sizeof *expr); /* the program's pages go with the arena */
}

/* A quantifier's or comprehension's walk over its list. It lives in the evaluation's bytes, which go back to base when
 * it closes. A list comprehension's builder follows it. */
struct loop {
    struct loop *outer;
    struct fn_iter iter;
    val_ref item; /* the LOCAL of depth */
    val_ref acc;  /* REDUCE's accumulator, the LOCAL of depth with aux 1; its bytes sit at mark */
    struct fn_out *out;
    uint64_t depth;
    uint32_t floor; /* where the bytes of the list began: the result settles there */
    uint32_t base;  /* bytes_used before the loop */
    uint32_t mark;  /* bytes_used after it and its builder */
    uint32_t work;  /* each item starts again here: mark, past the accumulator's bytes */
    uint64_t made;  /* exec_lobs_mark when the loop began */
    uint32_t trues, falses;
    bool nulls;
};

/* The evaluation's scratch: the value stack, then a bump area for the bytes that results borrow. A nested evaluation
 * takes what its outer one leaves free of both. marks[i] is bytes_used when the evaluation of stack[i] began, so a step
 * that pops values gives back every byte since the first one's mark, except those of its result. The stack is a window:
 * its lower half moves to the deep stacks when it fills. */
struct eval {
    struct expr *x;
    val_ref *stack;
    uint32_t *marks;
    struct deep deep_values, deep_marks;
    uint32_t sp, stack_cap;
    uint8_t *bytes;
    uint32_t bytes_used, bytes_cap;
    uint32_t next;   /* the step after this one */
    val_ref subject; /* the element LABEL and WILDCARD test */
    struct loop *loop;
};

cn_status exec_func_bytes(struct exec_ctx *ctx, uint32_t n, uint8_t **out)
{
    struct eval *evaluator = ctx->eval;
    if (evaluator == nullptr) return base_error_set(ctx->run.error, CN_ERR_INTERNAL, 0, "no expression is running");
    if (n > evaluator->bytes_cap - evaluator->bytes_used)
        return unsupported(ctx, "values too large for one expression");
    *out = evaluator->bytes + evaluator->bytes_used;
    evaluator->bytes_used += n;
    return CN_OK;
}

static bool is_null(const val_ref *src_value)
{
    return src_value->tag == FMT_TAG_NULL || src_value->tag == FMT_TAG_UNBOUND;
}

/* Ends the bytes at floor, after moving the result's own bytes there when they lie above it. */
static void reclaim(struct eval *evaluator, uint32_t floor, val_ref *out)
{
    uint8_t *low = evaluator->bytes + floor;
    evaluator->bytes_used = floor;
    if (exec_tag_body(out->tag) != EXEC_BODY_BYTES) return;
    uintptr_t at = (uintptr_t)out->u.s.ptr;
    if (at < (uintptr_t)low || at >= (uintptr_t)(evaluator->bytes + evaluator->bytes_cap)) return;
    memmove(low, out->u.s.ptr, out->u.s.len);
    out->u.s.ptr = low;
    evaluator->bytes_used = floor + (uint32_t)out->u.s.len;
}

static cn_status push(struct eval *evaluator, const val_ref *value, uint32_t mark)
{
    if (evaluator->sp == evaluator->stack_cap) {
        struct run_ctx *run = &evaluator->x->ctx->run;
        if (evaluator->sp < 2) return unsupported(evaluator->x->ctx, "expression needs a deeper value stack");
        CN_TRY(deep_spill(&evaluator->deep_values, run, evaluator->stack, sizeof(val_ref), evaluator->sp));
        CN_TRY(deep_spill(&evaluator->deep_marks, run, evaluator->marks, sizeof(uint32_t), evaluator->sp));
        evaluator->sp -= evaluator->sp / 2;
    }
    evaluator->marks[evaluator->sp] = mark;
    evaluator->stack[evaluator->sp++] = *value;
    return CN_OK;
}

/* Brings deeper values back under the window until it holds at least need values, and up to half of its size. */
static cn_status stack_fill(struct eval *evaluator, uint32_t need)
{
    uint32_t back = need - evaluator->sp;
    if (need > evaluator->stack_cap) return unsupported(evaluator->x->ctx, "expression needs a deeper value stack");
    if (evaluator->stack_cap / 2 > need) back = evaluator->stack_cap / 2 - evaluator->sp;
    if (back > evaluator->deep_values.n) back = (uint32_t)evaluator->deep_values.n;
    CN_TRY(deep_fill(&evaluator->deep_values, evaluator->stack, sizeof(val_ref), evaluator->sp, back));
    CN_TRY(deep_fill(&evaluator->deep_marks, evaluator->marks, sizeof(uint32_t), evaluator->sp, back));
    evaluator->sp += back;
    return CN_OK;
}

static cn_status operand_type(struct exec_ctx *ctx)
{
    return exec_error(ctx, CN_ERR_TYPE, EXEC_DETAIL_OPERAND_TYPE, nullptr, 0);
}

static cn_status do_const(struct eval *evaluator, const struct insn *insn, val_ref *out)
{
    struct exec_ctx *ctx = evaluator->x->ctx;
    const uint8_t *pinned = nullptr;
    CN_TRY(plan_arena_pin(ctx->arena, insn->arg, (void **)&pinned));
    if (insn->flags & PLAN_EXPR_CONST_LOB) {
        *out = (val_ref){.tag = FMT_TAG_LOB_REF};
        memcpy(out->u.raw, pinned, sizeof(lob_loc));
        plan_arena_unpin(ctx->arena, insn->arg);
        return CN_OK;
    }
    base_cursor cur = {pinned, pinned + insn->aux};
    bool ok = insn->aux <= PLAN_OBJECT_MAX && val_decode(&cur, out) && cur.p == cur.end;
    cn_status status = ok ? CN_OK : base_error_set(ctx->run.error, CN_ERR_INTERNAL, 0, "constant not decodable");
    if (ok && exec_tag_body(out->tag) == EXEC_BODY_BYTES) {
        if (out->u.s.len > evaluator->bytes_cap - evaluator->bytes_used) {
            status = unsupported(ctx, "constants too large for one expression");
        } else {
            memcpy(evaluator->bytes + evaluator->bytes_used, out->u.s.ptr, out->u.s.len);
            out->u.s.ptr = evaluator->bytes + evaluator->bytes_used;
            evaluator->bytes_used += (uint32_t)out->u.s.len;
        }
    }
    plan_arena_unpin(ctx->arena, insn->arg);
    return status;
}

static val_ref truth(int8_t tri)
{
    return (val_ref){.tag = tri < 0 ? FMT_TAG_NULL : tri ? FMT_TAG_TRUE : FMT_TAG_FALSE};
}

/* -1 for null, 0 for false, 1 for true; CN_ERR_TYPE for a value that is not a boolean. */
static cn_status as_tri(const struct expr *prog, const val_ref *src_value, int8_t *tri)
{
    if (is_null(src_value))
        *tri = -1;
    else if (src_value->tag == FMT_TAG_TRUE || src_value->tag == FMT_TAG_FALSE)
        *tri = (int8_t)(src_value->tag == FMT_TAG_TRUE);
    else if (prog->mode == VAL_CMP_SPARQL_VALUE) {
        bool value = false, okay = false;
        CN_TRY(fn_sparql_ebv(prog->ctx, src_value, &value, &okay));
        *tri = okay ? (int8_t)value : -1;
    } else
        return operand_type(prog->ctx);
    return CN_OK;
}

/* Kleene AND, OR and XOR over the argc operands. */
static cn_status do_logic(const struct expr *prog, uint8_t kind, const val_ref *args, uint32_t argc, val_ref *out)
{
    int8_t acc = kind == PLAN_EXPR_AND ? 1 : 0;
    for (uint32_t i = 0; i < argc; i++) {
        int8_t tri_t = 0;
        CN_TRY(as_tri(prog, &args[i], &tri_t));
        if (kind == PLAN_EXPR_AND)
            acc = (int8_t)((acc == 0 || tri_t == 0) ? 0 : (acc < 0 || tri_t < 0) ? -1 : 1);
        else if (kind == PLAN_EXPR_OR)
            acc = (int8_t)((acc == 1 || tri_t == 1) ? 1 : (acc < 0 || tri_t < 0) ? -1 : 0);
        else
            acc = (acc < 0 || tri_t < 0) ? -1 : (int8_t)(acc ^ tri_t);
    }
    *out = truth(acc);
    return CN_OK;
}

static cn_status do_compare(struct expr *prog, uint8_t oper, const val_ref *src_value, const val_ref *value,
                            val_ref *out)
{
    struct exec_ctx *ctx = prog->ctx;
    int8_t tri = -1;
    // In Cypher's mode, two integers need no walk of the values: val_equal and val_compare give the same answers.
    if (prog->mode == VAL_CMP_CYPHER && src_value->tag == FMT_TAG_INTEGER && value->tag == FMT_TAG_INTEGER) {
        const int64_t lhs = src_value->u.i, rhs = value->u.i;
        *out = truth((int8_t)(oper == PLAN_CMP_EQ   ? lhs == rhs
                              : oper == PLAN_CMP_NE ? lhs != rhs
                              : oper == PLAN_CMP_LT ? lhs < rhs
                              : oper == PLAN_CMP_LE ? lhs <= rhs
                              : oper == PLAN_CMP_GT ? lhs > rhs
                                                    : lhs >= rhs));
        return CN_OK;
    }
    val_ref numbers[2], dates[2];
    if (prog->mode == VAL_CMP_SPARQL_VALUE &&
        (fn_tag(src_value) == FMT_TAG_RDF_LITERAL || fn_tag(value) == FMT_TAG_RDF_LITERAL)) {
        CN_TRY(fn_sparql_native(ctx, src_value, &numbers[0]));
        CN_TRY(fn_sparql_native(ctx, value, &numbers[1]));
        src_value = &numbers[0];
        value = &numbers[1];
        CN_TRY(fn_sparql_date(ctx, src_value, &dates[0]));
        CN_TRY(fn_sparql_date(ctx, value, &dates[1]));
        if (!fn_is_null(&dates[0]) && !fn_is_null(&dates[1])) {
            src_value = &dates[0];
            value = &dates[1];
        }
    }
    if (oper == PLAN_CMP_EQ || oper == PLAN_CMP_NE) {
        CN_TRY(val_equal(src_value, value, prog->mode, ctx->vals, &tri));
        if (oper == PLAN_CMP_NE && tri >= 0) tri = (int8_t)!tri;
    } else {
        int8_t ord = 0;
        uint8_t rel = VAL_REL_NULL;
        CN_TRY(val_compare(src_value, value, prog->mode, ctx->vals, &ord, &rel));
        if (rel == VAL_REL_UNORDERED)
            tri = 0;
        else if (rel != VAL_REL_NULL)
            tri = (int8_t)(oper == PLAN_CMP_LT   ? rel == VAL_REL_LT
                           : oper == PLAN_CMP_LE ? rel != VAL_REL_GT
                           : oper == PLAN_CMP_GT ? rel == VAL_REL_GT
                                                 : rel != VAL_REL_LT);
    }
    *out = truth(tri);
    return CN_OK;
}

static cn_status arith_error(struct exec_ctx *ctx, uint32_t detail)
{
    return exec_error(ctx, CN_ERR_ARGUMENT, detail, nullptr, 0);
}

static cn_status do_float(struct expr *prog, uint8_t oper, double lhs, double rhs, val_ref *out)
{
    double row = 0;
    switch (oper) {
    case PLAN_ARITH_ADD: row = lhs + rhs; break;
    case PLAN_ARITH_SUB: row = lhs - rhs; break;
    case PLAN_ARITH_MUL: row = lhs * rhs; break;
    case PLAN_ARITH_DIV:
        if (rhs == 0 && prog->div_zero == PLAN_DIV_ERROR) return arith_error(prog->ctx, EXEC_DETAIL_DIV_ZERO);
        row = lhs / rhs;
        break;
    case PLAN_ARITH_MOD:
        if (rhs == 0 && prog->div_zero == PLAN_DIV_ERROR) return arith_error(prog->ctx, EXEC_DETAIL_DIV_ZERO);
        row = fmod(lhs, rhs);
        break;
    case PLAN_ARITH_POW: row = pow(lhs, rhs); break;
    default: row = -lhs; break;
    }
    *out = (val_ref){.tag = FMT_TAG_FLOAT, .u.f = row};
    return CN_OK;
}

static cn_status do_int(struct expr *prog, uint8_t oper, int64_t lhs, int64_t rhs, val_ref *out)
{
    int64_t row = 0;
    bool overflow = false;
    switch (oper) {
    case PLAN_ARITH_ADD: overflow = ckd_add(&row, lhs, rhs); break;
    case PLAN_ARITH_SUB: overflow = ckd_sub(&row, lhs, rhs); break;
    case PLAN_ARITH_MUL: overflow = ckd_mul(&row, lhs, rhs); break;
    case PLAN_ARITH_DIV:
    case PLAN_ARITH_MOD:
        if (rhs == 0) return arith_error(prog->ctx, EXEC_DETAIL_DIV_ZERO);
        overflow = lhs == INT64_MIN && rhs == -1;
        if (!overflow) row = oper == PLAN_ARITH_DIV ? lhs / rhs : lhs % rhs;
        if (overflow && oper == PLAN_ARITH_MOD) overflow = false, row = 0;
        break;
    case PLAN_ARITH_POW: return do_float(prog, oper, (double)lhs, (double)rhs, out);
    default: overflow = ckd_sub(&row, (int64_t)0, lhs); break;
    }
    if (overflow) {
        if (prog->int_overflow == PLAN_OVERFLOW_PROMOTE) return do_float(prog, oper, (double)lhs, (double)rhs, out);
        return arith_error(prog->ctx, EXEC_DETAIL_INT_OVERFLOW);
    }
    *out = (val_ref){.tag = FMT_TAG_INTEGER, .u.i = row};
    return CN_OK;
}

static bool numeric(const val_ref *value)
{
    return value->tag == FMT_TAG_INTEGER || value->tag == FMT_TAG_FLOAT;
}

static double as_double(const val_ref *value)
{
    return value->tag == FMT_TAG_FLOAT ? value->u.f : (double)value->u.i;
}

/* Arithmetic on two values that are not both numbers: Cypher's + joins strings and lists, and the temporal types have
 * their own sums and products. */
static cn_status do_typed(struct expr *prog, uint8_t oper, const val_ref *left, const val_ref *right, val_ref *out)
{
    struct exec_ctx *ctx = prog->ctx;
    switch (oper) {
    case PLAN_ARITH_ADD: return exec_value_add(ctx, left, right, out);
    case PLAN_ARITH_SUB: return fn_temporal_sub(ctx, left, right, out);
    case PLAN_ARITH_MUL: return fn_duration_mul(ctx, left, right, out);
    case PLAN_ARITH_DIV: return fn_duration_div(ctx, left, right, out);
    default: return operand_type(ctx);
    }
}

static cn_status do_arith(struct expr *prog, uint8_t oper, const val_ref *args, uint32_t argc, val_ref *out)
{
    const val_ref *src_value = &args[0];
    const val_ref *value = argc == 2 ? &args[1] : &args[0];
    // SPARQL has no null: an unbound operand or an operand that is no number is an error value, so a FILTER drops
    // the row and a BIND leaves its variable unbound.
    const bool sparql = prog->mode == VAL_CMP_SPARQL_TERM || prog->mode == VAL_CMP_SPARQL_VALUE;
    if (is_null(src_value) || is_null(value)) {
        *out = (val_ref){.tag = sparql ? FMT_TAG_UNBOUND : FMT_TAG_NULL};
        return CN_OK;
    }
    if (oper == PLAN_ARITH_NEG && value->tag == FMT_TAG_DURATION)
        return fn_duration_mul(prog->ctx, value, &(val_ref){.tag = FMT_TAG_INTEGER, .u.i = -1}, out);
    val_ref numbers[2];
    if (prog->mode == VAL_CMP_SPARQL_VALUE &&
        (fn_tag(src_value) == FMT_TAG_RDF_LITERAL || fn_tag(value) == FMT_TAG_RDF_LITERAL)) {
        CN_TRY(fn_sparql_native(prog->ctx, src_value, &numbers[0]));
        CN_TRY(fn_sparql_native(prog->ctx, value, &numbers[1]));
        // XPath promotes to xsd:float unless an operand is an xsd:double.
        bool single = false;
        double lhs = 0, rhs = 0;
        CN_TRY(fn_sparql_single(prog->ctx, src_value, value, &single));
        if (single && fn_number_of(prog->ctx, &numbers[0], &lhs) && fn_number_of(prog->ctx, &numbers[1], &rhs)) {
            CN_TRY(do_float(prog, oper, (double)(float)lhs, (double)(float)rhs, &numbers[0]));
            return fn_sparql_float(prog->ctx, numbers[0].u.f, out);
        }
        src_value = &numbers[0];
        value = &numbers[1];
    }
    if (prog->mode == VAL_CMP_SPARQL_VALUE && oper == PLAN_ARITH_SUB &&
        (fn_tag(src_value) == FMT_TAG_RDF_LITERAL || src_value->tag == FMT_TAG_DATE))
        return fn_sparql_date_diff(prog->ctx, src_value, value, out);
    // SPARQL divides two integers as decimals.
    if (fn_tag(src_value) == FMT_TAG_DECIMAL || fn_tag(value) == FMT_TAG_DECIMAL ||
        (sparql && oper == PLAN_ARITH_DIV && src_value->tag == FMT_TAG_INTEGER && value->tag == FMT_TAG_INTEGER)) {
        static const val_ref zero = {.tag = FMT_TAG_INTEGER};
        if (oper == PLAN_ARITH_NEG) return fn_decimal(prog->ctx, VAL_DEC_SUB, &zero, value, 0, 0, out);
        if (src_value->tag == FMT_TAG_FLOAT || value->tag == FMT_TAG_FLOAT) {
            double a, b;
            if (!fn_number_of(prog->ctx, src_value, &a) || !fn_number_of(prog->ctx, value, &b))
                return operand_type(prog->ctx);
            return do_float(prog, oper, a, b, out);
        }
        if (oper >= PLAN_ARITH_ADD && oper <= PLAN_ARITH_DIV) {
            static const uint8_t ops[] = {VAL_DEC_ADD, VAL_DEC_SUB, VAL_DEC_MUL, VAL_DEC_DIV};
            int64_t scale = prog->mode == VAL_CMP_GREMLIN ? 34 : 18;
            if (oper == PLAN_ARITH_DIV && prog->div_zero == PLAN_DIV_ERROR_VALUE) {
                int8_t equal = 0;
                CN_TRY(val_equal(value, &zero, VAL_CMP_SPARQL_VALUE, prog->ctx->vals, &equal));
                if (equal == 1) {
                    *out = (val_ref){.tag = FMT_TAG_UNBOUND};
                    return CN_OK;
                }
            }
            CN_TRY(
                fn_decimal(prog->ctx, ops[oper - PLAN_ARITH_ADD], src_value, value, scale, VAL_ROUND_HALF_EVEN, out));
            if (!sparql || oper != PLAN_ARITH_DIV) return CN_OK;
            const val_ref quotient = *out;
            struct fn_enc_sink held;
            CN_TRY(fn_dec_strip(prog->ctx, &quotient, &held, out));
            return held.len == 0 ? CN_OK : fn_enc_value(prog->ctx, &held, out);
        }
    }
    if (!numeric(src_value) || !numeric(value)) {
        if (sparql) {
            *out = (val_ref){.tag = FMT_TAG_UNBOUND};
            return CN_OK;
        }
        return argc == 2 ? do_typed(prog, oper, src_value, value, out) : operand_type(prog->ctx);
    }
    if (src_value->tag == FMT_TAG_INTEGER && value->tag == FMT_TAG_INTEGER)
        return do_int(prog, oper, src_value->u.i, value->u.i, out);
    return do_float(prog, oper, as_double(src_value), as_double(value), out);
}

static cn_status do_call(struct exec_ctx *ctx, uint64_t id, const val_ref *args, uint32_t argc, val_ref *out)
{
    const struct func_entry *entry = id <= UINT32_MAX ? exec_func_get(ctx->funcs, (uint32_t)id) : nullptr;
    if (entry == nullptr || entry->kind != FUNC_SCALAR || entry->impl == nullptr)
        return unsupported(ctx, "function not supported by the executor");
    if (entry->flags & FUNC_NULL_IN_NULL_OUT)
        for (uint32_t i = 0; i < argc; i++)
            if (is_null(&args[i])) {
                *out = (val_ref){.tag = FMT_TAG_NULL};
                return CN_OK;
            }
    const cn_slice outer = ctx->func;
    const struct func_entry *outer_entry = ctx->entry;
    ctx->func = (cn_slice){(const uint8_t *)entry->name, entry->name_len};
    ctx->entry = entry;
    cn_status status = ((exec_func_fn *)(uintptr_t)entry->impl)(ctx, args, argc, out);
    ctx->func = outer;
    ctx->entry = outer_entry;
    return status;
}

/* The id of the name a PROP or LABEL step holds, looked up at run time when the plan has only its name: *found
 * false while the database has none. A miss is not looked up again until the statement interns a name. */
static cn_status name_id(struct eval *evaluator, struct insn *insn, uint8_t kind, bool *found)
{
    struct exec_ctx *ctx = evaluator->x->ctx;
    *found = insn->arg != PLAN_ID_ANY;
    if (*found || insn->aux == 0 || insn->extra == ctx->names_added + 1) return CN_OK;
    uint64_t id = 0;
    CN_TRY(exec_name_find(ctx, insn->aux, kind, found, &id));
    if (*found)
        insn->arg = id;
    else
        insn->extra = ctx->names_added + 1;
    return CN_OK;
}

static cn_status do_prop(struct eval *evaluator, struct insn *insn, const val_ref *subject, val_ref *out)
{
    struct exec_ctx *ctx = evaluator->x->ctx;
    uint8_t tag = fn_tag(subject);
    bool found = false;
    if (is_null(subject)) return CN_OK;
    if (tag == FMT_TAG_MAP) {
        val_ref key;
        if (insn->aux == 0) return unsupported(ctx, "a map key known only by its id");
        CN_TRY(exec_name_value(ctx, insn->aux, &key));
        return exec_value_get(ctx, subject, &key, out);
    }
    if (tag >= FMT_TAG_DATE && tag <= FMT_TAG_DURATION && insn->aux != 0) {
        val_ref key;
        CN_TRY(exec_name_value(ctx, insn->aux, &key));
        cn_status status = fn_temporal_field(ctx, subject, key.u.s, out);
        return status == CN_ERR_NOT_FOUND ? operand_type(ctx) : status;
    }
    if (tag != FMT_TAG_NODE && tag != FMT_TAG_RELATIONSHIP) return operand_type(ctx);
    CN_TRY(name_id(evaluator, insn, FMT_NAME_PROPERTY, &found));
    return found ? exec_value_prop(ctx, subject, insn->arg, out) : CN_OK;
}

struct label_find {
    uint64_t want; /* PLAN_ID_ANY for any label */
    bool hit;
};

static cn_status label_take(void *arg, uint64_t label)
{
    struct label_find *find = arg;
    find->hit = find->hit || find->want == PLAN_ID_ANY || label == find->want;
    return CN_OK;
}

/* LABEL or WILDCARD against the subject: the labels of a node, or the type of a relationship. */
static cn_status do_label(struct eval *evaluator, struct insn *insn, val_ref *out)
{
    struct exec_ctx *ctx = evaluator->x->ctx;
    const val_ref *subject = &evaluator->subject;
    bool node = subject->tag == FMT_TAG_NODE;
    struct label_find find = {PLAN_ID_ANY, false};
    *out = truth(0);
    if (!node && subject->tag != FMT_TAG_RELATIONSHIP) return CN_OK;
    if (insn->kind == PLAN_EXPR_LABEL) {
        bool found = false;
        CN_TRY(name_id(evaluator, insn, node ? FMT_NAME_LABEL : FMT_NAME_RTYPE, &found));
        if (!found) return CN_OK;
        find.want = insn->arg;
    }
    if (!node) {
        *out = truth((int8_t)(find.want == PLAN_ID_ANY || exec_u64_at(subject->u.raw, 2) == find.want));
        return CN_OK;
    }
    const struct store_owner owner = {
        .kind = FMT_TAG_NODE, .graph = exec_u64_at(subject->u.raw, 0), .node = exec_u64_at(subject->u.raw, 1)};
    cn_status status = find.want == PLAN_ID_ANY
                           ? store_element_labels(ctx->txn, &owner, label_take, &find)
                           : store_node_has_label(ctx->txn, owner.graph, owner.node, find.want, &find.hit);
    if (status == CN_ERR_ENTITY_NOT_FOUND)
        return exec_error(ctx, CN_ERR_ENTITY_NOT_FOUND, EXEC_DETAIL_DELETED_ENTITY, nullptr, 0);
    CN_TRY(status);
    *out = truth((int8_t)find.hit);
    return CN_OK;
}

/* Loops */

/* Copies the value's bytes to bytes + dest, where they stay while the evaluation's bytes after them are reused. */
static cn_status settle(struct eval *evaluator, uint32_t dest, val_ref *value)
{
    evaluator->bytes_used = dest;
    if (exec_tag_body(value->tag) != EXEC_BODY_BYTES || value->u.s.len == 0) return CN_OK;
    if (value->u.s.len > evaluator->bytes_cap - dest)
        return unsupported(evaluator->x->ctx, "values too large for one expression");
    memmove(evaluator->bytes + dest, value->u.s.ptr, value->u.s.len);
    value->u.s.ptr = evaluator->bytes + dest;
    evaluator->bytes_used = dest + (uint32_t)value->u.s.len;
    return CN_OK;
}

/* A loop's frame at the end of the bytes, followed by a list builder when the loop builds one; the caller links it. */
static cn_status loop_frame(struct eval *evaluator, bool builds, struct loop **out)
{
    struct exec_ctx *ctx = evaluator->x->ctx;
    uint32_t base = evaluator->bytes_used;
    uint32_t pad = (uint32_t)(-(uintptr_t)(evaluator->bytes + base) & (alignof(struct loop) - 1));
    uint32_t frame = pad + (uint32_t)(sizeof(struct loop) + (builds ? sizeof(struct fn_out) : 0));
    if (frame > evaluator->bytes_cap - base) return unsupported(ctx, "values too large for one expression");
    struct loop *loop = (struct loop *)(void *)(evaluator->bytes + base + pad);
    *loop = (struct loop){.outer = evaluator->loop, .floor = base, .base = base, .mark = base + frame};
    loop->acc = (val_ref){.tag = FMT_TAG_NULL};
    if (builds) {
        loop->out = (struct fn_out *)(void *)(loop + 1);
        fn_out_init(loop->out, ctx, FMT_TAG_LIST);
    }
    *out = loop;
    return CN_OK;
}

/* The builder of a long LIST is a loop frame that no LOCAL names and that has no list to walk. */
static cn_status build_open(struct eval *evaluator)
{
    struct loop *loop = nullptr;
    CN_TRY(loop_frame(evaluator, true, &loop));
    loop->depth = UINT64_MAX;
    evaluator->loop = loop;
    evaluator->bytes_used = loop->mark;
    return CN_OK;
}

/* The item's bytes are given back once the builder holds the item. */
static cn_status build_add(struct eval *evaluator)
{
    struct loop *loop = evaluator->loop;
    CN_TRY(fn_out_item(loop->out, &evaluator->stack[--evaluator->sp]));
    evaluator->bytes_used = loop->mark;
    return CN_OK;
}

/* Pops the list, and REDUCE's initial value under it; a null list gives null. */
static cn_status loop_open(struct eval *evaluator, const struct insn *insn)
{
    struct exec_ctx *ctx = evaluator->x->ctx;
    val_ref *list = &evaluator->stack[evaluator->sp - 1];
    evaluator->sp -= insn->argc;
    if (is_null(list)) {
        evaluator->stack[evaluator->sp++] = (val_ref){.tag = FMT_TAG_NULL};
        evaluator->next = (uint32_t)insn->extra;
        return CN_OK;
    }
    if (fn_tag(list) != FMT_TAG_LIST) return operand_type(ctx);
    struct loop *loop = nullptr;
    CN_TRY(loop_frame(evaluator, insn->aux == PLAN_EXPR_COMPREHENSION && insn->op == PLAN_COMPREHEND_LIST, &loop));
    loop->depth = insn->arg;
    loop->floor = evaluator->marks[evaluator->sp];
    CN_TRY(fn_iter_open(&loop->iter, ctx, list));
    evaluator->loop = loop;
    loop->acc = insn->argc == 2 ? list[-1] : (val_ref){.tag = FMT_TAG_NULL};
    if (loop->out && insn->argc == 2) CN_TRY(fn_out_list(loop->out, &loop->acc));
    CN_TRY(settle(evaluator, loop->mark, &loop->acc));
    loop->work = evaluator->bytes_used;
    loop->made = exec_lobs_mark(ctx->lobs);
    return CN_OK;
}

static void loop_close(struct eval *evaluator)
{
    struct loop *loop = evaluator->loop;
    fn_iter_close(&loop->iter);
    if (loop->out != nullptr) fn_out_close(loop->out);
    evaluator->loop = loop->outer;
    evaluator->bytes_used = loop->base;
}

/* The result of a comprehension: the built list or the accumulator, moved to where the loop began. */
static cn_status loop_result(struct eval *evaluator, val_ref *out)
{
    struct loop *loop = evaluator->loop;
    uint32_t base = loop->base;
    *out = loop->acc;
    if (loop->out != nullptr) {
        struct fn_out *built = loop->out;
        loop->out = nullptr;
        CN_TRY(fn_out_end(built, out));
    }
    loop_close(evaluator);
    return settle(evaluator, base, out);
}

/* Adds an item to a list comprehension, or makes it REDUCE's accumulator. */
static cn_status loop_add(struct eval *evaluator, const struct insn *insn)
{
    struct loop *loop = evaluator->loop;
    val_ref item = insn->argc == 1 ? evaluator->stack[--evaluator->sp] : loop->item;
    evaluator->next = (uint32_t)insn->extra;
    if (loop->out && insn->op == PLAN_COMPREHEND_REDUCE) return fn_out_list(loop->out, &item);
    if (loop->out != nullptr) return fn_out_item(loop->out, &item);
    loop->acc = item;
    CN_TRY(settle(evaluator, loop->mark, &loop->acc));
    loop->work = evaluator->bytes_used;
    return CN_OK;
}

static cn_status loop_next(struct eval *evaluator, const struct insn *insn)
{
    struct loop *loop = evaluator->loop;
    val_ref key;
    evaluator->bytes_used = loop->work;
    // Of the large values the loop has made so far, only the accumulator is still useful. A string joined in a loop
    // therefore holds two copies in temp, not one per item.
    exec_lobs_made_drop(evaluator->x->ctx->lobs, loop->made, &loop->acc, 1);
    cn_status status = fn_iter_next(&loop->iter, &key, &loop->item);
    if (status != CN_EOF) return status;
    evaluator->next = (uint32_t)insn->extra;
    return CN_OK;
}

static cn_status loop_step(struct eval *evaluator, const struct insn *insn)
{
    struct loop *loop = evaluator->loop;
    int8_t tri = 0;
    CN_TRY(as_tri(evaluator->x, &evaluator->stack[--evaluator->sp], &tri));
    loop->nulls = loop->nulls || tri < 0;
    loop->trues += tri > 0;
    loop->falses += tri == 0;
    bool decided = insn->op == PLAN_QUANT_ALL      ? loop->falses > 0
                   : insn->op == PLAN_QUANT_SINGLE ? loop->trues > 1
                                                   : loop->trues > 0;
    if (!decided) evaluator->next = (uint32_t)insn->extra;
    return CN_OK;
}

static val_ref loop_end(struct eval *evaluator, uint8_t oper)
{
    const struct loop *loop = evaluator->loop;
    int8_t tri = 0;
    switch (oper) {
    case PLAN_QUANT_ALL: tri = (int8_t)(loop->falses > 0 ? 0 : loop->nulls ? -1 : 1); break;
    case PLAN_QUANT_ANY: tri = (int8_t)(loop->trues > 0 ? 1 : loop->nulls ? -1 : 0); break;
    case PLAN_QUANT_NONE: tri = (int8_t)(loop->trues > 0 ? 0 : loop->nulls ? -1 : 1); break;
    default: tri = (int8_t)(loop->trues > 1 ? 0 : loop->nulls ? -1 : loop->trues == 1); break;
    }
    loop_close(evaluator);
    return truth(tri);
}

static cn_status do_local(const struct eval *evaluator, const struct insn *insn, val_ref *out)
{
    for (const struct loop *loop = evaluator->loop; loop != nullptr; loop = loop->outer)
        if (loop->depth == insn->arg) {
            *out = insn->aux == 0 ? loop->item : loop->acc;
            return CN_OK;
        }
    return CN_ERR_INTERNAL;
}

static cn_status in_test(struct expr *prog, const uint64_t set[2], val_ref *item)
{
    uint64_t count = set[1] >> 1;
    if (is_null(item) && (prog->mode != VAL_CMP_GREMLIN || item->tag == FMT_TAG_UNBOUND)) {
        *item = truth(count ? -1 : 0);
        return CN_OK;
    }
    bool hit = false;
    if (item->tag != FMT_TAG_FLOAT || !isnan(item->u.f))
        CN_TRY(
            exec_in_probe(prog->ctx, exec_in_cache(prog->ctx->stmt), set[0] - 1, count, prog->mode, item, false, &hit));
    *item = truth(hit ? 1 : (set[1] & 1) ? -1 : 0);
    return CN_OK;
}

/* SPARQL's IN is = on each item: true for any equal one, or else an error if an item is one (held as null). */
static cn_status in_equals(struct expr *prog, const val_ref *args, val_ref *out)
{
    struct fn_iter iter;
    CN_TRY(fn_iter_open(&iter, prog->ctx, &args[1]));
    val_ref key, value, result = truth(0);
    int8_t tri = 0, acc = 0;
    cn_status status = CN_OK;
    while (acc != 1 && (status = fn_iter_next(&iter, &key, &value)) == CN_OK) {
        if (is_null(&args[0]) || is_null(&value))
            result = truth(-1);
        else
            status = do_compare(prog, PLAN_CMP_EQ, &args[0], &value, &result);
        if (status == CN_OK) status = as_tri(prog, &result, &tri);
        if (status != CN_OK) break;
        acc = (int8_t)(tri == 1 ? 1 : tri < 0 ? -1 : acc);
    }
    fn_iter_close(&iter);
    if (status != CN_OK && status != CN_EOF) return status;
    *out = truth(acc);
    return CN_OK;
}

static cn_status in_build(struct expr *prog, plan_ref ref, const val_ref *args, val_ref *out)
{
    struct exec_ctx *ctx = prog->ctx;
    if (prog->mode == VAL_CMP_SPARQL_VALUE && fn_tag(&args[1]) == FMT_TAG_LIST) return in_equals(prog, args, out);
    if (!ref || fn_tag(&args[1]) != FMT_TAG_LIST) return exec_value_in(ctx, prog->mode, args, args + 1, out);
    uint64_t cached[2];
    CN_TRY(exec_compiled_get(ctx, ref, cached));
    if (cached[1]) return exec_value_in(ctx, prog->mode, args, args + 1, out);
    struct pc_array *array = exec_in_cache(ctx->stmt);
    struct fn_iter iter;
    CN_TRY(fn_iter_open(&iter, ctx, args + 1));
    uint64_t base = pc_array_size(array), count = iter.count;
    uint64_t set[] = {base + 1, count << 1};
    cn_status status = CN_OK;
    if (!base) status = pc_array_open(array, &ctx->run, sizeof(struct in_slot), PC_HINT_GROW);
    if (status == CN_OK) status = pc_array_set(array, base + 2 * count, &(struct in_slot){0});
    uint32_t tags = 0;
    bool fixed = true;
    for (uint64_t i = 0; status == CN_OK && i < count; i++) {
        val_ref key, value;
        status = fn_iter_next(&iter, &key, &value);
        if (status != CN_OK) break;
        if (value.tag == FMT_TAG_UNBOUND) {
            fixed = false;
            break;
        }
        if (value.tag == FMT_TAG_NULL && prog->mode != VAL_CMP_GREMLIN) {
            set[1] |= 1;
            continue;
        }
        uint32_t tag = 1u << fn_tag(&value);
        if (!(tags & tag)) {
            tags |= tag;
            if (!val_mode_eq_is_key(prog->mode, tag, tag)) {
                fixed = false;
                break;
            }
        }
        if (value.tag == FMT_TAG_FLOAT && isnan(value.u.f)) continue;
        bool found;
        status = exec_in_probe(ctx, array, base, count, prog->mode, &value, true, &found);
        if (!(i % CANCEL_STEPS) && ctx->run.cancel && atomic_load(ctx->run.cancel)) status = CN_ERR_CANCELLED;
    }
    fn_iter_close(&iter);
    CN_TRY(status);
    if (!fixed) {
        CN_TRY(exec_compiled_put(ctx, ref, 0, 1));
        return exec_value_in(ctx, prog->mode, args, args + 1, out);
    }
    CN_TRY(exec_compiled_put(ctx, ref, set[0], set[1]));
    *out = args[0];
    return in_test(prog, set, out);
}

_Atomic uint32_t exec_test_fixed_calls; /* evaluations of calls that no row changes */

struct once_sink {
    struct val_sink base;
    uint32_t len;
    bool over;
    uint8_t bytes[FMT_INLINE_VALUE_MAX + ONCE_BYTES];
};

static cn_status once_write(struct val_sink *sink, const uint8_t *bytes, uint32_t n)
{
    struct once_sink *out = (struct once_sink *)sink;
    out->over = out->over || n > sizeof out->bytes - ONCE_BYTES - out->len;
    if (out->over) return CN_OK;
    memcpy(out->bytes + out->len, bytes, n);
    out->len += n;
    return CN_OK;
}

/* Keeps an inline value; a large one is made again by each row. */
static cn_status once_keep(struct exec_ctx *ctx, plan_ref cell, const val_ref *value)
{
    struct pc_array *array = exec_once(ctx->stmt);
    struct once_sink sink = {.base = {once_write}};
    atomic_fetch_add(&exec_test_fixed_calls, 1);
    if (array == nullptr || value->tag == FMT_TAG_LOB_REF || value->tag == FMT_TAG_UNBOUND) return CN_OK;
    CN_TRY(val_encode(value, &sink.base));
    if (sink.over) return CN_OK;
    const uint64_t first = pc_array_size(array);
    if (first == 0) CN_TRY(pc_array_open(array, &ctx->run, ONCE_BYTES, PC_HINT_GROW));
    for (uint32_t at = 0; at < sink.len; at += ONCE_BYTES)
        CN_TRY(pc_array_set(array, first + at / ONCE_BYTES, sink.bytes + at));
    return exec_compiled_put(ctx, cell, first + 1, sink.len);
}

static cn_status once_push(struct eval *evaluator, const struct insn *insn)
{
    struct exec_ctx *ctx = evaluator->x->ctx;
    uint64_t kept[2];
    val_ref value;
    CN_TRY(exec_compiled_get(ctx, insn->arg, kept));
    const uint32_t mark = evaluator->bytes_used, len = (uint32_t)kept[1];
    uint8_t *bytes = evaluator->bytes + mark;
    if (kept[0] == 0 || evaluator->bytes_cap - mark < len + ONCE_BYTES) return CN_OK;
    for (uint32_t at = 0; at < len; at += ONCE_BYTES)
        CN_TRY(pc_array_get(exec_once(ctx->stmt), kept[0] - 1 + at / ONCE_BYTES, bytes + at));
    base_cursor cursor = {bytes, bytes + len};
    if (!val_decode(&cursor, &value)) return CN_ERR_INTERNAL;
    if (exec_tag_body(value.tag) == EXEC_BODY_BYTES) evaluator->bytes_used += len;
    evaluator->next = (uint32_t)insn->extra;
    return push(evaluator, &value, mark);
}

/* The steps that move the stack in their own way. */
static cn_status control(struct eval *evaluator, struct insn *insn)
{
    struct exec_ctx *ctx = evaluator->x->ctx;
    switch (insn->kind) {
    case X_COALESCE:
        if (is_null(&evaluator->stack[evaluator->sp - 1]))
            evaluator->stack[evaluator->sp - 1] = (val_ref){.tag = FMT_TAG_NULL};
        return CN_OK;
    case X_GUARD: {
        val_ref *value = &evaluator->stack[evaluator->sp - 1];
        if (insn->op == PLAN_EXPR_CALL) {
            if (is_null(value))
                evaluator->bytes_used = evaluator->marks[--evaluator->sp];
            else
                evaluator->next = (uint32_t)insn->extra;
            return CN_OK;
        }
        int8_t test = 0;
        CN_TRY(as_tri(evaluator->x, value, &test));
        if (test == (insn->op == PLAN_EXPR_OR)) {
            evaluator->sp -= insn->argc;
            evaluator->bytes_used = evaluator->marks[evaluator->sp];
            evaluator->stack[evaluator->sp++] = truth(test);
            evaluator->next = (uint32_t)insn->extra;
        }
        return CN_OK;
    }
    case X_IN_CHECK: {
        uint64_t set[2];
        CN_TRY(exec_compiled_get(ctx, insn->arg, set));
        if (set[0]) {
            evaluator->next = (uint32_t)insn->extra;
            return in_test(evaluator->x, set, &evaluator->stack[evaluator->sp - 1]);
        }
        return CN_OK;
    }
    case X_SUBJECT:
        if (evaluator->sp == 0) return CN_ERR_INTERNAL;
        evaluator->subject = evaluator->stack[evaluator->sp - 1];
        return CN_OK;
    case X_MAP_KEY: {
        val_ref value = evaluator->stack[evaluator->sp - 1];
        if (insn->aux == 0) return unsupported(ctx, "a map key known only by its id");
        CN_TRY(exec_name_value(ctx, insn->aux, &evaluator->stack[evaluator->sp - 1]));
        return push(evaluator, &value, evaluator->marks[evaluator->sp - 1]);
    }
    case X_BUILD_OPEN: return build_open(evaluator);
    case X_BUILD_ADD: return build_add(evaluator);
    case X_MAP_JOIN: {
        val_ref map;
        evaluator->sp -= 2;
        CN_TRY(exec_value_map_join(ctx, &evaluator->stack[evaluator->sp], &evaluator->stack[evaluator->sp + 1], &map));
        reclaim(evaluator, evaluator->marks[evaluator->sp], &map);
        evaluator->stack[evaluator->sp++] = map;
        return CN_OK;
    }
    case X_ONCE: return once_push(evaluator, insn);
    case X_ONCE_KEEP: return once_keep(ctx, insn->arg, &evaluator->stack[evaluator->sp - 1]);
    case X_LOOP_OPEN: return loop_open(evaluator, insn);
    case X_LOOP_NEXT: return loop_next(evaluator, insn);
    case X_LOOP_STEP: return loop_step(evaluator, insn);
    case X_LOOP_ADD: return loop_add(evaluator, insn);
    case X_JUMP: evaluator->next = (uint32_t)insn->extra; return CN_OK;
    case X_SWAP_DROP:
        evaluator->stack[evaluator->sp - 2] = evaluator->stack[evaluator->sp - 1];
        evaluator->sp--;
        return CN_OK;
    case X_CASE_MISS: {
        const val_ref miss = {.tag = (insn->flags & PLAN_CASE_UNBOUND_ON_MISS) ? FMT_TAG_UNBOUND : FMT_TAG_NULL};
        evaluator->sp -= insn->argc;
        return push(evaluator, &miss, insn->argc != 0 ? evaluator->marks[evaluator->sp] : evaluator->bytes_used);
    }
    default: break;
    }
    /* The tests: X_LOOP_SKIP, X_JUMP_UNLESS and X_CASE_TEST jump to extra unless their test holds. The bytes of the
     * tested value are given back. */
    val_ref test = evaluator->stack[--evaluator->sp];
    int8_t tri = 0;
    if (insn->kind == X_CASE_TEST)
        CN_TRY(val_equal(&evaluator->stack[evaluator->sp - 1], &test, evaluator->x->mode, ctx->vals, &tri));
    else
        CN_TRY(as_tri(evaluator->x, &test, &tri));
    evaluator->bytes_used = evaluator->marks[evaluator->sp];
    if (tri != 1) evaluator->next = (uint32_t)insn->extra;
    return CN_OK;
}

static cn_status step(struct eval *evaluator, struct insn *insn, const struct exec_batch *batch, uint32_t row)
{
    struct expr *prog = evaluator->x;
    struct exec_ctx *ctx = prog->ctx;
    uint32_t argc = insn->argc;
    /* A step reads at most one value under its arguments. */
    if (evaluator->sp <= argc && evaluator->deep_values.n != 0) CN_TRY(stack_fill(evaluator, argc + 1));
    if (argc > evaluator->sp) return CN_ERR_INTERNAL;
    if (insn->kind >= X_IN_CHECK) return control(evaluator, insn);
    val_ref *args = &evaluator->stack[evaluator->sp - argc];
    val_ref out = {.tag = FMT_TAG_NULL};
    uint32_t floor = argc != 0 ? evaluator->marks[evaluator->sp - argc] : evaluator->bytes_used;
    switch (insn->kind) {
    case PLAN_EXPR_CONST: CN_TRY(do_const(evaluator, insn, &out)); break;
    case PLAN_EXPR_PARAM:
        if (ctx->param == nullptr || insn->arg > UINT32_MAX)
            return exec_error(ctx, CN_ERR_ARGUMENT, EXEC_DETAIL_PARAMETER_MISSING, nullptr, 0);
        CN_TRY(ctx->param(ctx->param_ctx, (uint32_t)insn->arg, &out));
        break;
    case PLAN_EXPR_COLUMN:
        if (batch == nullptr || insn->arg >= batch->n_cols) return CN_ERR_INTERNAL;
        if (insn->arg < exec_batch_direct(batch)) {
            exec_cell_get(batch, (uint32_t)insn->arg, row, &out);
            break;
        }
        if (evaluator->bytes_cap - evaluator->bytes_used < FMT_INLINE_VALUE_MAX)
            return unsupported(ctx, "too many overflow columns read in one expression");
        CN_TRY(exec_cell_read(ctx, batch, (uint32_t)insn->arg, row, evaluator->bytes + evaluator->bytes_used, &out));
        if (exec_tag_body(out.tag) == EXEC_BODY_BYTES && out.u.s.ptr == evaluator->bytes + evaluator->bytes_used)
            evaluator->bytes_used += (uint32_t)out.u.s.len;
        break;
    case PLAN_EXPR_LOCAL: CN_TRY(do_local(evaluator, insn, &out)); break;
    case PLAN_EXPR_AND:
    case PLAN_EXPR_OR:
    case PLAN_EXPR_XOR: CN_TRY(do_logic(prog, insn->kind, args, argc, &out)); break;
    case PLAN_EXPR_NOT: {
        int8_t tri = 0;
        CN_TRY(as_tri(prog, &args[0], &tri));
        out = truth(tri < 0 ? -1 : (int8_t)!tri);
        break;
    }
    case PLAN_EXPR_IS_NULL: out = truth((int8_t)(is_null(&args[0]) != (insn->op == 1))); break;
    case PLAN_EXPR_COMPARE: CN_TRY(do_compare(prog, insn->op, &args[0], &args[1], &out)); break;
    case PLAN_EXPR_ARITH: CN_TRY(do_arith(prog, insn->op, args, argc, &out)); break;
    case PLAN_EXPR_CALL: CN_TRY(do_call(ctx, insn->arg, args, argc, &out)); break;
    case PLAN_EXPR_PROP: CN_TRY(do_prop(evaluator, insn, &args[0], &out)); break;
    case PLAN_EXPR_IN: CN_TRY(in_build(prog, insn->extra, args, &out)); break;
    case PLAN_EXPR_LIST: CN_TRY(exec_value_list(ctx, args, argc, insn->extra, &out)); break;
    case PLAN_EXPR_MAP: CN_TRY(exec_value_map(ctx, args, argc / 2, &out)); break;
    case PLAN_EXPR_INDEX: CN_TRY(exec_value_index(ctx, &args[0], &args[1], &out)); break;
    case PLAN_EXPR_SLICE:
        CN_TRY(exec_value_slice(ctx, &args[0], (insn->extra & 2) ? &args[1] : nullptr,
                                (insn->extra & 4) ? &args[argc - 1] : nullptr, &out));
        break;
    case PLAN_EXPR_LABEL:
    case PLAN_EXPR_WILDCARD: CN_TRY(do_label(evaluator, insn, &out)); break;
    case PLAN_EXPR_HAS_LABELS:
        if (is_null(&args[0])) break;
        if (args[0].tag != FMT_TAG_NODE && args[0].tag != FMT_TAG_RELATIONSHIP) return operand_type(ctx);
        out = args[1];
        break;
    case PLAN_EXPR_QUANTIFIER:
        floor = evaluator->loop->floor;
        out = loop_end(evaluator, insn->op);
        break;
    case PLAN_EXPR_COMPREHENSION:
        floor = evaluator->loop->floor;
        CN_TRY(loop_result(evaluator, &out));
        break;
    case PLAN_EXPR_SUBQUERY:
        CN_TRY(exec_inline_value(ctx, insn->arg, insn->aux, insn->op, args, argc, batch, row, &out));
        break;
    default: return CN_ERR_INTERNAL;
    }
    evaluator->sp -= argc;
    reclaim(evaluator, floor, &out);
    return push(evaluator, &out, floor);
}

/* Runs the steps before stop, which leave n values: the whole program leaves its result, and all steps except a root
 * call leave the arguments of that call. */
static cn_status run_steps(struct exec_expr *expr, const struct exec_batch *input, uint32_t row, uint32_t stop,
                           val_ref *out, uint32_t n)
{
    struct expr *prog = state(expr);
    CN_ASSERT(prog->open);
    struct exec_ctx *ctx = prog->ctx;
    struct eval *outer = ctx->eval;
    struct eval evaluator = {.x = prog, .subject = {.tag = FMT_TAG_NULL}};
    if (outer == nullptr) {
        uint8_t *scratch = sch_worker_scratch(ctx->sch, SCH_SCRATCH_EXPRESSION).ptr;
        evaluator.stack = (val_ref *)(void *)scratch;
        evaluator.marks = (uint32_t *)(void *)(scratch + STACK_VALUES * sizeof(val_ref));
        evaluator.stack_cap = STACK_VALUES;
        evaluator.bytes = scratch + STACK_BYTES;
        evaluator.bytes_cap = STACK_BYTES;
    } else {
        evaluator.stack = outer->stack + outer->sp;
        evaluator.marks = outer->marks + outer->sp;
        evaluator.stack_cap = outer->stack_cap - outer->sp;
        evaluator.bytes = outer->bytes + outer->bytes_used;
        evaluator.bytes_cap = outer->bytes_cap - outer->bytes_used;
    }
    /* An evaluation cut by CN_WAIT or CN_CALL runs again, and it must draw the same rand() values. */
    const uint64_t rand_state = ctx->rand_state;
    const uint64_t made = exec_lobs_mark(ctx->lobs);
    ctx->eval = &evaluator;
    plan_ref pinned_ref = 0;
    uint32_t pinned_idx = UINT32_MAX;
    struct insn *block = nullptr;
    cn_status status = CN_OK;
    for (uint32_t pc = 0, steps = 0; pc < stop && status == CN_OK; pc = evaluator.next) {
        if (pc / BLOCK_INSNS != pinned_idx) {
            if (pinned_ref != 0) plan_arena_unpin(ctx->arena, pinned_ref);
            pinned_ref = 0;
            pinned_idx = pc / BLOCK_INSNS;
            pinned_ref = prog->first;
            if (pinned_idx != 0) status = plan_list_get(ctx->arena, prog->blocks, pinned_idx, &pinned_ref);
            if (status == CN_OK) status = plan_arena_pin(ctx->arena, pinned_ref, (void **)&block);
            if (status != CN_OK) {
                pinned_ref = 0;
                break;
            }
        }
        evaluator.next = pc + 1;
        if (++steps % CANCEL_STEPS == 0 && ctx->run.cancel != nullptr && atomic_load(ctx->run.cancel) != 0)
            status = CN_ERR_CANCELLED;
        else
            status = step(&evaluator, &block[pc % BLOCK_INSNS], input, row);
    }
    if (pinned_ref != 0) plan_arena_unpin(ctx->arena, pinned_ref);
    while (evaluator.loop != nullptr) loop_close(&evaluator);
    if (status == CN_OK && evaluator.sp < n && evaluator.deep_values.n != 0) status = stack_fill(&evaluator, n);
    const bool deeper = evaluator.deep_values.n != 0;
    deep_close(&evaluator.deep_values);
    deep_close(&evaluator.deep_marks);
    ctx->eval = outer;
    if (outer == nullptr && (status == CN_WAIT || status == CN_CALL)) ctx->rand_state = rand_state;
    if (status == CN_OK && (evaluator.sp != n || deeper)) status = CN_ERR_INTERNAL;
    // Past this point, no large value that the steps made is of use unless the results name it.
    exec_lobs_made_drop(ctx->lobs, made, evaluator.stack, status == CN_OK ? n : 0);
    CN_TRY(status);
    memcpy(out, evaluator.stack, n * sizeof *out);
    return CN_OK;
}

bool exec_expr_running(const struct exec_ctx *ctx)
{
    const struct eval *evaluator = ctx->eval;
    return evaluator != nullptr && evaluator->x != nullptr;
}

cn_status exec_expr_eval(struct exec_expr *expr, const struct exec_batch *input, uint32_t row, val_ref *out)
{
    return run_steps(expr, input, row, state(expr)->n_insn, out, 1);
}

cn_status exec_expr_root_call(struct exec_expr *expr, const struct func_entry **entry, uint32_t *argc)
{
    struct expr *prog = state(expr);
    struct exec_ctx *ctx = prog->ctx;
    const struct insn *pinned = nullptr;
    *entry = nullptr;
    if (prog->n_insn == 0) return CN_OK;
    const uint32_t last = prog->n_insn - 1;
    plan_ref block = prog->first;
    if (last / BLOCK_INSNS != 0) CN_TRY(plan_list_get(ctx->arena, prog->blocks, last / BLOCK_INSNS, &block));
    CN_TRY(plan_arena_pin(ctx->arena, block, (void **)&pinned));
    const struct insn *insn = &pinned[last % BLOCK_INSNS];
    if (insn->kind == PLAN_EXPR_CALL && insn->arg <= UINT32_MAX) {
        *entry = exec_func_get(ctx->funcs, (uint32_t)insn->arg);
        *argc = insn->argc;
    }
    plan_arena_unpin(ctx->arena, block);
    return CN_OK;
}

cn_status exec_expr_args(struct exec_expr *expr, const struct exec_batch *input, uint32_t row, val_ref *args,
                         uint32_t argc)
{
    return run_steps(expr, input, row, state(expr)->n_insn - 1, args, argc);
}

cn_status exec_scratch_run(struct exec_ctx *ctx, cn_status (*run)(struct exec_ctx *ctx, void *arg), void *arg)
{
    if (ctx->eval != nullptr) return run(ctx, arg);
    uint8_t *scratch = sch_worker_scratch(ctx->sch, SCH_SCRATCH_EXPRESSION).ptr;
    struct eval evaluator = {.stack = (val_ref *)(void *)scratch,
                             .marks = (uint32_t *)(void *)(scratch + STACK_VALUES * sizeof(val_ref)),
                             .stack_cap = STACK_VALUES,
                             .bytes = scratch + STACK_BYTES,
                             .bytes_cap = STACK_BYTES,
                             .subject = {.tag = FMT_TAG_NULL}};
    ctx->eval = &evaluator;
    cn_status status = run(ctx, arg);
    ctx->eval = nullptr;
    return status;
}

cn_status exec_expr_test(struct exec_expr *expr, const struct exec_batch *input, uint32_t row, int8_t *tri)
{
    val_ref value;
    CN_TRY(exec_expr_eval(expr, input, row, &value));
    return as_tri(state(expr), &value, tri);
}

enum : uint8_t { VEC_CONST = 1, VEC_INT, VEC_NODE_ID };

static bool vec_is_id(const struct exec_ctx *ctx, uint64_t func)
{
    const struct func_entry *entry = func <= UINT32_MAX ? exec_func_get(ctx->funcs, (uint32_t)func) : nullptr;
    // Gremlin's id() may be a user-supplied id of any type, not the integer that the store gave the element.
    return entry != nullptr && entry->kind == FUNC_SCALAR && entry->name_len == 2 &&
           memcmp(entry->name, "id", 2) == 0 && (entry->result_types & ~(1u << FMT_TAG_NULL)) == 1u << FMT_TAG_INTEGER;
}

static cn_status vprog_const(struct exec_ctx *ctx, const struct insn *insn, struct exec_vstep *step, bool *ok);

static cn_status vec_const(struct exec_ctx *ctx, const struct insn *insn, struct exec_vec_side *side, bool *ok)
{
    struct exec_vstep step = {0};
    CN_TRY(vprog_const(ctx, insn, &step, ok));
    *ok = *ok && step.tag == FMT_TAG_INTEGER;
    if (*ok) *side = (struct exec_vec_side){.value = (int64_t)step.bits, .kind = VEC_CONST};
    return CN_OK;
}

cn_status exec_expr_vec(struct exec_expr *compiled, struct exec_vec *vec)
{
    struct expr *prog = state(compiled);
    struct exec_ctx *ctx = prog->ctx;
    struct exec_vec made = {0};
    struct exec_vec_side pending[2];
    uint32_t n_pending = 0;
    bool ok = prog->mode == VAL_CMP_CYPHER && prog->n_insn <= BLOCK_INSNS, joined = false;
    struct insn *block = nullptr;
    CN_ASSERT(prog->open);
    *vec = (struct exec_vec){0};
    if (!ok) return CN_OK;
    CN_TRY(plan_arena_pin(ctx->arena, prog->first, (void **)&block));
    cn_status status = CN_OK;
    for (uint32_t pc = 0; pc < prog->n_insn && ok && status == CN_OK; pc++) {
        const struct insn *insn = &block[pc];
        switch (insn->kind) {
        case PLAN_EXPR_COLUMN:
            ok = insn->argc == 0 && n_pending < 2 && insn->arg < UINT32_MAX;
            if (ok) pending[n_pending++] = (struct exec_vec_side){.col = (uint32_t)insn->arg, .kind = VEC_INT};
            break;
        case PLAN_EXPR_CONST:
            ok = n_pending < 2;
            if (ok) status = vec_const(ctx, insn, &pending[n_pending], &ok);
            n_pending += ok;
            break;
        case PLAN_EXPR_CALL:
            ok =
                insn->argc == 1 && n_pending > 0 && pending[n_pending - 1].kind == VEC_INT && vec_is_id(ctx, insn->arg);
            if (ok) pending[n_pending - 1].kind = VEC_NODE_ID;
            break;
        case PLAN_EXPR_COMPARE:
            ok = insn->argc == 2 && n_pending == 2 && made.n < EXEC_VEC_TERMS && !joined;
            if (ok) {
                made.op[made.n] = insn->op;
                made.side[made.n][0] = pending[0];
                made.side[made.n++][1] = pending[1];
                n_pending = 0;
            }
            break;
        case X_GUARD: ok = insn->op == PLAN_EXPR_AND; break;
        case PLAN_EXPR_AND:
            ok = n_pending == 0 && insn->argc == made.n && pc + 1 == prog->n_insn;
            joined = true;
            break;
        default: ok = false;
        }
    }
    plan_arena_unpin(ctx->arena, prog->first);
    CN_TRY(status);
    if (ok && n_pending == 0 && (made.n == 1 || (made.n > 1 && joined))) *vec = made;
    return CN_OK;
}

/* A constant that the batch evaluator accepts: an integer, a float, a boolean or null, with its bits. */
static cn_status vprog_const(struct exec_ctx *ctx, const struct insn *insn, struct exec_vstep *step, bool *ok)
{
    const uint8_t *pinned = nullptr;
    val_ref value;
    *ok = (insn->flags & PLAN_EXPR_CONST_LOB) == 0 && insn->aux <= PLAN_OBJECT_MAX;
    if (!*ok) return CN_OK;
    CN_TRY(plan_arena_pin(ctx->arena, insn->arg, (void **)&pinned));
    base_cursor cur = {pinned, pinned + insn->aux};
    *ok = val_decode(&cur, &value) && cur.p == cur.end &&
          (value.tag == FMT_TAG_INTEGER || value.tag == FMT_TAG_FLOAT || value.tag == FMT_TAG_TRUE ||
           value.tag == FMT_TAG_FALSE || value.tag == FMT_TAG_NULL);
    if (*ok) {
        step->tag = value.tag;
        if (value.tag == FMT_TAG_FLOAT) memcpy(&step->bits, &value.u.f, sizeof step->bits);
        if (value.tag == FMT_TAG_INTEGER) memcpy(&step->bits, &value.u.i, sizeof step->bits);
    }
    plan_arena_unpin(ctx->arena, insn->arg);
    return CN_OK;
}

/* The caller has already checked independence and the optional property validator. */
cn_status exec_row_local(struct exec_ctx *ctx, plan_ref compiled, bool *ok)
{
    plan_ref ref;
    struct exec_expr expr;
    CN_TRY(plan_list_get(ctx->arena, compiled, 0, &ref));
    CN_TRY(exec_object_get(ctx, ref, &expr, sizeof expr));
    const struct expr *prog = state(&expr);
    *ok = prog->mode == VAL_CMP_CYPHER;
    for (uint32_t i = 0; *ok && i < prog->n_insn;) {
        CN_TRY(plan_list_get(ctx->arena, prog->blocks, i / BLOCK_INSNS, &ref));
        const struct insn *b = nullptr;
        CN_TRY(plan_arena_pin(ctx->arena, ref, (void **)&b));
        for (uint32_t j = 0; *ok && j < BLOCK_INSNS && i < prog->n_insn; j++, i++) {
            if (b[j].kind == PLAN_EXPR_COLUMN) *ok = b[j].arg == 0;
            if (b[j].kind == PLAN_EXPR_SUBQUERY) *ok = false;
            if (b[j].kind == PLAN_EXPR_CALL) {
                const struct func_entry *entry = exec_func_get(ctx->funcs, (uint32_t)b[j].arg);
                *ok = entry && (entry->flags & FUNC_DETERMINISTIC) &&
                      !(entry->flags & (FUNC_READS_RANDOM | FUNC_READS_CLOCK));
            }
        }
        plan_arena_unpin(ctx->arena, ref);
    }
    return CN_OK;
}

cn_status exec_update_open(struct exec_ctx *ctx, plan_ref compiled, uint32_t col, uint64_t prop,
                           struct exec_update *out)
{
    plan_ref ref;
    CN_TRY(plan_list_get(ctx->arena, compiled, 0, &ref));
    CN_TRY(exec_object_get(ctx, ref, &out->program, sizeof out->program));
    struct expr *prog = state(&out->program);
    if (prog->mode != VAL_CMP_CYPHER || prog->n_insn != 4) return CN_OK;
    struct insn *b = nullptr;
    CN_TRY(plan_arena_pin(ctx->arena, prog->first, (void **)&b));
    cn_status status = CN_OK;
    if (b[1].kind == PLAN_EXPR_PROP && b[1].arg == PLAN_ID_ANY) {
        bool found;
        status = name_id(&(struct eval){.x = prog}, &b[1], FMT_NAME_PROPERTY, &found);
    }
    if (status == CN_OK && b[0].kind == PLAN_EXPR_COLUMN && b[0].arg == col && b[1].kind == PLAN_EXPR_PROP &&
        b[1].arg == prop && b[2].kind == PLAN_EXPR_CONST && b[3].kind == PLAN_EXPR_ARITH && b[3].argc == 2) {
        struct exec_vstep rhs = {0};
        bool ok;
        status = vprog_const(ctx, &b[2], &rhs, &ok);
        if (status == CN_OK && ok && (rhs.tag == FMT_TAG_INTEGER || rhs.tag == FMT_TAG_FLOAT)) {
            out->rhs.tag = rhs.tag;
            memcpy(out->rhs.u.raw, &rhs.bits, sizeof rhs.bits);
            out->op = b[3].op;
            out->enabled = true;
        }
    }
    plan_arena_unpin(ctx->arena, prog->first);
    return status;
}

cn_status exec_update_apply(void *arg, struct store_update *rows, uint32_t n)
{
    struct exec_update *update = arg;
    struct expr *prog = state(&update->program);
    for (uint32_t i = 0; i < n; i++) {
        val_ref result;
        const val_ref args[] = {rows[i].value, update->rhs};
        CN_TRY(do_arith(prog, update->op, args, 2, &result));
        rows[i].value = result;
    }
    return CN_OK;
}

/* The program as batch steps in postfix order, for the kinds that exec_vec.c runs; n stays 0 for any other program. */
cn_status exec_vprog_open(struct exec_expr *compiled, struct exec_vprog *out)
{
    struct expr *prog = state(compiled);
    struct exec_ctx *ctx = prog->ctx;
    CN_ASSERT(prog->open);
    *out = (struct exec_vprog){.div_zero = prog->div_zero};
    if (prog->mode != VAL_CMP_CYPHER || prog->n_insn == 0 || prog->n_insn > BLOCK_INSNS) return CN_OK;
    if (prog->n_insn > EXEC_VPROG_STEPS) return CN_OK;
    struct insn *block = nullptr;
    CN_TRY(plan_arena_pin(ctx->arena, prog->first, (void **)&block));
    uint32_t n = 0, depth = 0, guarded = 0;
    bool ok = true;
    cn_status status = CN_OK;
    for (uint32_t pc = 0; pc < prog->n_insn && ok && status == CN_OK; pc++) {
        const struct insn *insn = &block[pc];
        struct exec_vstep step = {0};
        uint32_t pops = 0;
        bool emit = true;
        switch (insn->kind) {
        case PLAN_EXPR_COLUMN:
            ok = insn->argc == 0 && insn->arg < UINT32_MAX;
            step.kind = PLAN_EXPR_COLUMN;
            step.col = (uint32_t)insn->arg;
            break;
        case PLAN_EXPR_CALL:
            // The id of a column: the column's own step becomes the node's id, so id() needs no step of its own.
            ok = insn->argc == 1 && n > 0 && out->step[n - 1].kind == PLAN_EXPR_COLUMN && vec_is_id(ctx, insn->arg);
            if (ok) out->step[n - 1].kind = PLAN_EXPR_CALL;
            emit = false;
            break;
        case PLAN_EXPR_CONST:
            step.kind = PLAN_EXPR_CONST;
            status = vprog_const(ctx, insn, &step, &ok);
            break;
        case PLAN_EXPR_COMPARE:
            ok = insn->argc == 2;
            step.kind = PLAN_EXPR_COMPARE;
            step.op = insn->op;
            pops = 2;
            break;
        case X_GUARD:
            ok = insn->op != PLAN_EXPR_CALL;
            if (guarded < insn->extra) guarded = (uint32_t)insn->extra;
            emit = false;
            break;
        case PLAN_EXPR_ARITH:
            ok = pc >= guarded && insn->op != PLAN_ARITH_POW && insn->argc == (insn->op == PLAN_ARITH_NEG ? 1u : 2u);
            step.kind = PLAN_EXPR_ARITH;
            step.op = insn->op;
            pops = insn->argc;
            break;
        case PLAN_EXPR_AND:
        case PLAN_EXPR_OR:
            ok = insn->argc >= 2 && insn->argc <= EXEC_VPROG_DEPTH;
            step.kind = insn->kind;
            step.argc = (uint8_t)insn->argc;
            pops = insn->argc;
            break;
        case PLAN_EXPR_NOT:
            ok = insn->argc == 1;
            step.kind = PLAN_EXPR_NOT;
            pops = 1;
            break;
        case PLAN_EXPR_IS_NULL:
            ok = insn->argc == 1;
            step.kind = PLAN_EXPR_IS_NULL;
            step.op = insn->op;
            pops = 1;
            break;
        default: ok = false; break;
        }
        ok = ok && pops <= depth;
        if (!ok) break;
        depth = depth - pops + (emit ? 1u : 0u);
        ok = depth <= EXEC_VPROG_DEPTH;
        if (ok && emit) out->step[n++] = step;
    }
    plan_arena_unpin(ctx->arena, prog->first);
    CN_TRY(status);
    if (ok && depth == 1) out->n = n;
    return CN_OK;
}

bool exec_vec_fits(const struct exec_vec *vec, const struct exec_batch *batch)
{
    const uint8_t int_flags = (uint8_t)(FMT_TAG_INTEGER << EXEC_COL_TAG_SHIFT);
    for (uint32_t i = 0; i < 2 * vec->n; i++) {
        const struct exec_vec_side *side = &vec->side[i / 2][i % 2];
        if (side->kind == VEC_CONST) continue;
        const uint8_t kind = exec_col_kind_of(batch, side->col);
        if (kind != (side->kind == VEC_INT ? EXEC_COL_FIXED8 : EXEC_COL_NODE)) return false;
        if (exec_col_flags_of(batch, side->col) != (kind == EXEC_COL_FIXED8 ? int_flags : 0)) return false;
    }
    return true;
}

static bool vec_value(const struct exec_vec_side *side, struct exec_batch *batch, uint32_t row, int64_t *value)
{
    *value = side->value;
    if (side->kind == VEC_CONST) return true;
    if ((exec_col_valid(batch, side->col)[row / 64] >> (row % 64) & 1u) == 0) return false;
    *value = (int64_t)(side->kind == VEC_INT ? exec_col_fixed(batch, side->col)[row]
                                             : exec_col_node(batch, side->col)[row].id);
    return true;
}

bool exec_vec_test(const struct exec_vec *vec, struct exec_batch *batch, uint32_t row)
{
    for (uint32_t i = 0; i < vec->n; i++) {
        int64_t lhs = 0, rhs = 0;
        if (!vec_value(&vec->side[i][0], batch, row, &lhs) || !vec_value(&vec->side[i][1], batch, row, &rhs))
            return false;
        const uint8_t oper = vec->op[i];
        if (!(oper == PLAN_CMP_EQ   ? lhs == rhs
              : oper == PLAN_CMP_NE ? lhs != rhs
              : oper == PLAN_CMP_LT ? lhs < rhs
              : oper == PLAN_CMP_LE ? lhs <= rhs
              : oper == PLAN_CMP_GT ? lhs > rhs
                                    : lhs >= rhs))
            return false;
    }
    return true;
}

bool exec_vec_left_fits(const struct exec_vec *vec, const struct exec_batch *left, uint32_t n_left)
{
    const uint8_t int_flags = (uint8_t)(FMT_TAG_INTEGER << EXEC_COL_TAG_SHIFT);
    for (uint32_t i = 0; i < 2 * vec->n; i++) {
        const struct exec_vec_side *side = &vec->side[i / 2][i % 2];
        if (side->kind == VEC_CONST || side->col >= n_left) continue;
        const uint8_t kind = exec_col_kind_of(left, side->col);
        if (kind != (side->kind == VEC_INT ? EXEC_COL_FIXED8 : EXEC_COL_NODE)) return false;
        if (exec_col_flags_of(left, side->col) != (kind == EXEC_COL_FIXED8 ? int_flags : 0)) return false;
    }
    return true;
}

bool exec_vec_right(const struct exec_vec *vec, uint32_t n_left, const struct exec_batch *right, uint32_t row,
                    int64_t *values, uint64_t *valid)
{
    *valid = 0;
    for (uint32_t i = 0; i < 2 * vec->n; i++) {
        const struct exec_vec_side *side = &vec->side[i / 2][i % 2];
        val_ref cell;
        values[i] = 0;
        if (side->kind == VEC_CONST || side->col < n_left) continue;
        exec_cell_phys_get(right, side->col - n_left, row, &cell);
        if (cell.tag == FMT_TAG_NULL) continue;
        if (cell.tag != (side->kind == VEC_INT ? FMT_TAG_INTEGER : FMT_TAG_NODE)) return false;
        values[i] = side->kind == VEC_INT ? cell.u.i : (int64_t)exec_u64_at(cell.u.raw, 1);
        *valid |= 1ull << i;
    }
    return true;
}

void exec_vec_row(const struct exec_vec *vec, struct exec_batch *left, uint32_t row, uint32_t n_left,
                  struct exec_vec_row *out)
{
    *out = (struct exec_vec_row){.n = vec->n};
    for (uint32_t i = 0; i < vec->n; i++) {
        out->op[i] = vec->op[i];
        for (uint32_t k = 0; k < 2; k++) {
            const struct exec_vec_side *side = &vec->side[i][k];
            out->right[i][k] = side->kind != VEC_CONST && side->col >= n_left;
            if (!out->right[i][k] && !vec_value(side, left, row, &out->value[i][k])) out->never = true;
        }
    }
}

cn_status exec_expr_column(struct exec_expr *compiled, uint32_t *col)
{
    struct expr *prog = state(compiled);
    CN_ASSERT(prog->open);
    *col = UINT32_MAX;
    if (prog->n_insn != 1) return CN_OK;
    struct insn *block = nullptr;
    CN_TRY(plan_arena_pin(prog->ctx->arena, prog->first, (void **)&block));
    if (block[0].kind == PLAN_EXPR_COLUMN && block[0].argc == 0 && block[0].arg < UINT32_MAX)
        *col = (uint32_t)block[0].arg;
    plan_arena_unpin(prog->ctx->arena, prog->first);
    return CN_OK;
}
