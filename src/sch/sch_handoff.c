/* Handoff slots: a worker task and the host thread of its statement pass one slab back and forth. */
#include "sch.h"

/* The slot's word says who owns the slab. */
enum : uint32_t { SCH_HANDOFF_WORKER = 0, SCH_HANDOFF_HOST = 1 };

cn_status sch_handoff_init(mem_runtime *runtime, mem_account account, struct sch_handoff *slot)
{
    *slot = (struct sch_handoff){.runtime = runtime, .account = account};
    return mem_slab_get(runtime, account, &slot->slab);
}

void sch_handoff_deinit(struct sch_handoff *slot)
{
    if (slot->slab.ptr != nullptr) {
        CN_ASSERT(atomic_load_explicit(&slot->word, memory_order_acquire) == SCH_HANDOFF_WORKER);
        mem_slab_put(slot->runtime, slot->account, slot->slab);
    }
    *slot = (struct sch_handoff){0};
}

cn_status sch_handoff(struct sch *, struct sch_handoff *slot, uint8_t direction, struct sch_wait_desc *wait)
{
    CN_ASSERT(direction == SCH_HANDOFF_FROM_HOST || direction == SCH_HANDOFF_TO_HOST);
    CN_ASSERT(direction == SCH_HANDOFF_FROM_HOST || slot->len <= MEM_SLAB_BYTES);
    slot->direction = direction;
    atomic_store_explicit(&slot->word, SCH_HANDOFF_HOST, memory_order_release);
    os_unpark_all(&slot->word);
    sch_wait_arm(wait, &slot->word, SCH_HANDOFF_HOST);
    return CN_WAIT;
}

cn_status sch_handoff_host(struct sch *sch, struct sch_handoff *slot, sch_handoff_fn *provider, void *ctx)
{
    while (atomic_load_explicit(&slot->word, memory_order_acquire) != SCH_HANDOFF_HOST)
        os_park(&slot->word, SCH_HANDOFF_WORKER, UINT32_MAX);
    if (slot->direction == SCH_HANDOFF_FROM_HOST) slot->len = 0;
    cn_status status = provider(ctx, slot->slab.ptr, &slot->len);
    // The slab goes back to the task even on failure, so it never stays parked; the caller cancels the statement.
    if (slot->len > MEM_SLAB_BYTES) {
        slot->len = 0;
        if (status == CN_OK) status = CN_ERR_ARGUMENT;
    }
    atomic_store_explicit(&slot->word, SCH_HANDOFF_WORKER, memory_order_release);
    sch_wake(sch, &slot->word);
    return status;
}
