/* Plan cache hit: the counts that a physical plan was costed with are read again at the execution's snapshot. */
#include "opt_internal.h"

/* Whether a name that the plan holds by its text has an id at the snapshot, and that id. A name stored as a large value
 * fails closed: it counts as resolved with no id, so a kept plan is compiled again and a count reads as unknown. */
cn_status opt_name_resolves(struct plan_arena *arena, struct txn *txn, plan_ref ref, bool *resolves, uint64_t *out)
{
    struct plan_name name;
    *resolves = true;
    *out = PLAN_ID_ANY;
    CN_TRY(plan_arena_read(arena, ref, &name, sizeof name));
    if (name.is_lob || name.len > PLAN_OBJECT_MAX) return CN_OK;
    void *bytes = nullptr;
    if (name.len > 0) CN_TRY(plan_arena_pin(arena, name.bytes, &bytes));
    cn_slice text = {bytes, name.len};
    struct base_src src = base_src_slice(&text);
    cn_status status = store_name_find(txn, name.kind, &src, resolves, out);
    if (name.len > 0) plan_arena_unpin(arena, name.bytes);
    if (status != CN_OK) *resolves = true;
    if (status != CN_OK || !*resolves) *out = PLAN_ID_ANY;
    return status;
}

cn_status opt_fresh_step(struct plan_arena *arena, plan_ref physical_root, struct txn *txn, uint64_t graph,
                         uint64_t *pos, bool *stale)
{
    if (*pos == UINT64_MAX) return CN_OK;
    struct plan_node root;
    struct plan_physical physical;
    uint64_t n = 0;
    cn_status status = opt_node_read(arena, physical_root, &root);
    if (status == CN_OK) status = plan_arena_read(arena, root.physical, &physical, sizeof physical);
    if (status == CN_OK) status = plan_list_count(arena, physical.recorded, &n);
    for (uint32_t turn = 0; status == CN_OK && *pos < n && turn < OPT_TURN_ITEMS; turn++) {
        plan_ref ref = 0;
        struct plan_stat_record rec;
        status = plan_list_get(arena, physical.recorded, *pos, &ref);
        if (status == CN_OK) status = plan_arena_read(arena, ref, &rec, sizeof rec);
        if (status != CN_OK) break;
        if (rec.name != 0) {
            bool resolves = false;
            uint64_t id = 0;
            status = opt_name_resolves(arena, txn, rec.name, &resolves, &id);
            if (status != CN_OK) break;
            if (resolves) {
                *stale = true;
                *pos = UINT64_MAX;
                break;
            }
            ++*pos;
            continue;
        }
        int64_t now = 0;
        const uint64_t key[3] = {rec.subject, 0, 0};
        status = store_stat_estimate(txn, graph, rec.stat, key, &now);
        if (status != CN_OK) break;
        if (opt_count_moved((int64_t)rec.value, now)) {
            *stale = true;
            *pos = UINT64_MAX;
            break;
        }
        ++*pos;
    }
    plan_arena_unpin_all(arena);
    if (status == CN_OK && *pos >= n) *pos = UINT64_MAX;
    return status;
}
