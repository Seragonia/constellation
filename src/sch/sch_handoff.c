/* Handoff slots: a worker task and the host thread of its statement pass one slab back and forth. */
#include "sch_internal.h"

/* Who holds the slab, or closed: the request has ended or the slot was deinitialised. */
enum : uint32_t { SCH_SLAB_WITH_WORKER, SCH_SLAB_WITH_HOST, SCH_SLOT_CLOSED };

cn_status sch_handoff_init(mem_runtime *runtime, mem_account account, struct sch_handoff *slot)
{
    *slot = (struct sch_handoff){.runtime = runtime, .account = account};
    return mem_slab_get(runtime, account, &slot->slab);
}

void sch_handoff_deinit(struct sch_handoff *slot)
{
    if (slot->slab.ptr == nullptr) return;
    // Only the request's task, which then holds the slab, or anyone once sch_request_run has returned. Any other thread
    // cancels the request and waits for it.
    CN_ASSERT(atomic_load_explicit(&slot->word, memory_order_acquire) != SCH_SLAB_WITH_HOST);
    CN_ASSERT(slot->host_word == nullptr || os_thread_slot() != OS_THREAD_HOST);
    mem_slab_put(slot->runtime, slot->account, slot->slab);
    slot->slab = (mem_slab){0};
    atomic_store_explicit(&slot->word, SCH_SLOT_CLOSED, memory_order_release);
}

cn_status sch_handoff(struct sch_handoff *slot, uint8_t direction, struct sch_wait_desc *wait)
{
    CN_ASSERT(direction == SCH_HANDOFF_FROM_HOST || direction == SCH_HANDOFF_TO_HOST);
    CN_ASSERT(direction == SCH_HANDOFF_FROM_HOST || slot->len <= MEM_SLAB_BYTES);
    CN_ASSERT(atomic_load_explicit(&slot->word, memory_order_relaxed) == SCH_SLAB_WITH_WORKER);
    slot->direction = direction;
    atomic_store_explicit(&slot->word, SCH_SLAB_WITH_HOST, memory_order_release);
    if (slot->host_word != nullptr) {
        atomic_fetch_xor_explicit(slot->host_word, SCH_REQUEST_HANDOVER, memory_order_release);
        os_unpark_all(slot->host_word);
    }
    sch_wait_arm(wait, &slot->word, SCH_SLAB_WITH_HOST);
    wait->ignores_cancel = true;
    return CN_WAIT;
}

cn_status sch_handoff_host(struct sch *sch, struct sch_handoff *slot, sch_handoff_fn *provider, void *ctx)
{
    if (atomic_load_explicit(&slot->word, memory_order_acquire) != SCH_SLAB_WITH_HOST) return CN_ERR_CANCELLED;
    if (slot->direction == SCH_HANDOFF_FROM_HOST) slot->len = 0;
    cn_status status = provider(ctx, slot->slab.ptr, &slot->len);
    if (status == CN_OK && slot->len > MEM_SLAB_BYTES) status = CN_ERR_ARGUMENT;
    // The slab goes back even on failure, so the task never stays parked. It wakes to see the cancel and no bytes, so a
    // failed stream never looks like a short one.
    if (status != CN_OK) {
        slot->len = 0;
        atomic_fetch_or_explicit(slot->cancel, 1, memory_order_release);
        sch_wake(sch, slot->cancel);
    }
    atomic_store_explicit(&slot->word, SCH_SLAB_WITH_WORKER, memory_order_release);
    sch_wake(sch, &slot->word);
    return status;
}

bool sch_handoff_pending(const struct sch_handoff *slot)
{
    return atomic_load_explicit(&slot->word, memory_order_acquire) == SCH_SLAB_WITH_HOST;
}

void sch_handoff_close(struct sch_handoff *slot)
{
    atomic_store_explicit(&slot->word, SCH_SLOT_CLOSED, memory_order_release);
}
