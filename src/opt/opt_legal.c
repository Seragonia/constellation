/* Reads of plan nodes the rewrites share, and whether a node or a subtree writes. */
#include "opt_internal.h"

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
    return plan_arena_read(arena, ref, out, sizeof *out);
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
