#include "exec.h"
#include "lang.h"

#include <string.h>

/* Two nodes need a Distinct over their rows, which the operator does not do itself: a Union with PLAN_NODE_DISTINCT
 * (SPARQL's path steps and graph nodes, Cypher's UNION without ALL) and a ConstructGraph (the triples of CONSTRUCT and
 * DESCRIBE form a set). Such a node becomes a Distinct over every column; the node itself turns into the Distinct, so
 * every parent keeps its reference, and its child is a copy of the original without the flag, with its children,
 * params and effects. A ConstructGraph already under a Distinct is left as it is, so a second pass changes nothing. */

struct frame {
    plan_ref ref;
    uint16_t parent;
};

static bool needs_distinct(const struct plan_node *node, uint16_t parent)
{
    if (node->op == PLAN_OP_CONSTRUCT_GRAPH) return parent != PLAN_OP_DISTINCT;
    return node->op == PLAN_OP_UNION && (node->flags & PLAN_NODE_DISTINCT) != 0;
}

/* Makes ref a Distinct over every column of a copy of orig, which it returns in copy. */
static cn_status distinct_rewrite(struct plan_arena *arena, plan_ref ref, const struct plan_node *orig, plan_ref *copy)
{
    struct plan_node *pinned = nullptr;
    struct plan_distinct distinct = {0};
    plan_ref params = 0;
    CN_TRY(plan_node_new(arena, orig->op, copy));
    CN_TRY(plan_node_pin(arena, *copy, &pinned));
    *pinned = *orig;
    pinned->flags = orig->flags & ~PLAN_NODE_DISTINCT;
    pinned->columns = 0;
    plan_node_unpin(arena, *copy);
    void *bytes = nullptr;
    CN_TRY(plan_arena_alloc(arena, sizeof distinct, &params));
    CN_TRY(plan_arena_pin(arena, params, &bytes));
    memcpy(bytes, &distinct, sizeof distinct);
    plan_arena_unpin(arena, params);
    CN_TRY(plan_node_pin(arena, ref, &pinned));
    pinned->op = PLAN_OP_DISTINCT;
    pinned->flags = 0;
    pinned->columns = 0;
    pinned->children = 0;
    pinned->child_count = 0;
    pinned->params = params;
    plan_node_unpin(arena, ref);
    return plan_node_child_add(arena, ref, *copy);
}

static cn_status push_children(struct plan_arena *arena, struct pc_stack *stack, plan_ref list, uint16_t parent)
{
    uint64_t count = 0;
    CN_TRY(plan_list_count(arena, list, &count));
    for (uint64_t i = 0; i < count; i++) {
        struct frame child = {.parent = parent};
        CN_TRY(plan_list_get(arena, list, i, &child.ref));
        CN_TRY(pc_stack_push(stack, &child));
    }
    return CN_OK;
}

static cn_status visit(struct plan_arena *arena, struct pc_stack *stack, struct frame at)
{
    struct plan_node *pinned = nullptr;
    CN_TRY(plan_node_pin(arena, at.ref, &pinned));
    struct plan_node node = *pinned;
    plan_node_unpin(arena, at.ref);
    if (!needs_distinct(&node, at.parent)) return push_children(arena, stack, node.children, node.op);
    /* The copy is not visited: its children are, as the copy's own. */
    plan_ref copy = 0;
    CN_TRY(distinct_rewrite(arena, at.ref, &node, &copy));
    return push_children(arena, stack, node.children, node.op);
}

cn_status lang_distinct_unions(struct plan_arena *arena, struct run_ctx *run, plan_ref root)
{
    struct pc_stack stack = {0};
    CN_TRY(pc_stack_open(&stack, run, sizeof(struct frame)));
    struct frame top = {.ref = root};
    cn_status status = pc_stack_push(&stack, &top);
    struct frame at = {0};
    while (status == CN_OK && (status = pc_stack_pop(&stack, &at)) == CN_OK) status = visit(arena, &stack, at);
    pc_stack_close(&stack);
    return status == CN_EOF ? CN_OK : status;
}
