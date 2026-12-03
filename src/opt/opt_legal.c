/* Move legality: the one check every rewrite and physical choice makes before it changes where an expression is
 * evaluated, a property is read or a row is removed. */
#include "opt_internal.h"

#include <string.h>

cn_status opt_read(struct plan_arena *arena, plan_ref ref, void *out, uint32_t size)
{
    void *bytes = nullptr;
    CN_TRY(plan_arena_pin(arena, ref, &bytes));
    memcpy(out, bytes, size);
    plan_arena_unpin(arena, ref);
    return CN_OK;
}

cn_status opt_write(struct plan_arena *arena, plan_ref ref, const void *src, uint32_t size)
{
    void *bytes = nullptr;
    CN_TRY(plan_arena_pin(arena, ref, &bytes));
    memcpy(bytes, src, size);
    plan_arena_unpin(arena, ref);
    return CN_OK;
}

cn_status opt_new(struct plan_arena *arena, const void *src, uint32_t size, plan_ref *out)
{
    CN_TRY(plan_arena_alloc(arena, size, out));
    return opt_write(arena, *out, src, size);
}

cn_status opt_effects_copy(struct plan_arena *arena, const struct plan_node *src, plan_ref node)
{
    for (uint32_t write = 0; write < 2; write++) {
        const struct plan_effects *set = write ? &src->writes : &src->reads;
        uint64_t n = 0;
        CN_TRY(plan_effect_count(arena, set, &n));
        for (uint64_t index = 0; index < n; index++) {
            struct plan_effect effect;
            CN_TRY(plan_effect_at(arena, set, index, &effect));
            CN_TRY(plan_effect_add(arena, node, write, effect.kind, effect.id));
        }
    }
    return CN_OK;
}

cn_status opt_node_read(struct plan_arena *arena, plan_ref ref, struct plan_node *out)
{
    return opt_read(arena, ref, out, sizeof *out);
}

static cn_status opt_writes_meet(struct plan_arena *arena, const struct plan_node *node, const struct opt_expr *expr,
                                 bool *meet)
{
    uint64_t n = 0;
    CN_TRY(plan_effect_count(arena, &node->writes, &n));
    *meet = false;
    for (uint64_t index = 0; index < n && !*meet; index++) {
        struct plan_effect written;
        CN_TRY(plan_effect_at(arena, &node->writes, index, &written));
        for (uint32_t read_index = 0; read_index < expr->n_reads && !*meet; read_index++)
            *meet = plan_effects_meet(&written, &expr->reads[read_index]);
    }
    return CN_OK;
}

cn_status opt_subtree_find(struct plan_arena *arena, plan_ref root, bool (*hit)(const struct plan_node *), bool *found)
{
    plan_ref queue = 0;
    CN_TRY(plan_list_append(arena, &queue, root));
    *found = false;
    for (uint64_t index = 0, queued = 1; index < queued && !*found; index++) {
        plan_ref ref = 0;
        struct plan_node node;
        CN_TRY(plan_list_get(arena, queue, index, &ref));
        CN_TRY(opt_node_read(arena, ref, &node));
        *found = hit(&node);
        for (uint32_t child_index = 0; child_index < node.child_count && !*found; child_index++) {
            plan_ref child = 0;
            CN_TRY(plan_list_get(arena, node.children, child_index, &child));
            CN_TRY(plan_list_append(arena, &queue, child));
            queued++;
        }
    }
    return CN_OK;
}

bool opt_writes(const struct plan_node *node)
{
    return node->writes.inline_entries[0].kind != 0;
}

static bool opt_removes_rows(uint16_t kind)
{
    switch (kind) {
    case PLAN_OP_FILTER:
    case PLAN_OP_JOIN:
    case PLAN_OP_EXPAND:
    case PLAN_OP_EXPAND_INTO:
    case PLAN_OP_MULTIWAY_EXPAND:
    case PLAN_OP_PATH_SEARCH:
    case PLAN_OP_LIMIT:
    case PLAN_OP_TOP_K:
    case PLAN_OP_UNIQUE_RELS: return true;
    default: return false;
    }
}

static cn_status opt_can_cross(struct plan_arena *arena, const struct opt_expr *expr, plan_ref ref, bool down,
                               bool *allowed)
{
    struct plan_node node;
    CN_TRY(opt_node_read(arena, ref, &node));
    *allowed = false;
    if (node.op == PLAN_OP_EAGER || (expr->flags & OPT_EXPR_VOLATILE)) return CN_OK;
    bool keeps_rows = node.op == PLAN_OP_JOIN && node.join_kind == PLAN_JOIN_LEFT;
    if (down && (expr->flags & OPT_EXPR_MAY_FAIL) && opt_removes_rows(node.op) && !keeps_rows) return CN_OK;
    bool meet = false;
    CN_TRY(opt_writes_meet(arena, &node, expr, &meet));
    if (meet) return CN_OK;
    if (node.op == PLAN_OP_APPLY || node.op == PLAN_OP_UNION) {
        bool writes = false;
        CN_TRY(opt_subtree_find(arena, ref, opt_writes, &writes));
        if (writes) return CN_OK;
    }
    *allowed = true;
    return CN_OK;
}

cn_status opt_can_move(struct plan_arena *arena, const struct opt_expr *expr, plan_ref path, bool down, bool *allowed)
{
    uint64_t n = 0;
    CN_TRY(plan_list_count(arena, path, &n));
    *allowed = true;
    for (uint64_t index = 0; index < n && *allowed; index++) {
        plan_ref ref = 0;
        CN_TRY(plan_list_get(arena, path, index, &ref));
        CN_TRY(opt_can_cross(arena, expr, ref, down, allowed));
    }
    return CN_OK;
}

cn_status opt_limit_can_cross(struct plan_arena *arena, plan_ref ref, bool writes_below, bool *allowed)
{
    struct plan_node node;
    CN_TRY(opt_node_read(arena, ref, &node));
    *allowed = node.op == PLAN_OP_PROJECT && !writes_below;
    return CN_OK;
}
