/* Handoff slots: a worker task and the host thread of its statement pass one slab back and forth. */
#include "sch_internal.h"

/* Who holds the slab; a dropped slot was deinitialised while the host held it, so the host returns the slab. */
enum : uint32_t { SCH_SLAB_WITH_WORKER, SCH_SLAB_WITH_HOST, SCH_SLOT_CLOSED, SCH_SLOT_DROPPED };

cn_status sch_handoff_init(mem_runtime *runtime, mem_account account, struct sch_handoff *slot)
{
    *slot = (struct sch_handoff){.runtime = runtime, .account = account};
    return mem_slab_get(runtime, account, &slot->slab);
}

static void sch_handoff_put(struct sch_handoff *slot)
{
    mem_slab_put(slot->runtime, slot->account, slot->slab);
    slot->slab = (mem_slab){0};
    atomic_store_explicit(&slot->word, SCH_SLOT_CLOSED, memory_order_release);
}

/* Sets the request's cancel flag, so the task sees it when it wakes; a slot outside a request has none. */
static void sch_handoff_cancel(struct sch *sch, const struct sch_handoff *slot)
{
    if (slot->cancel == nullptr) return;
    atomic_store_explicit(slot->cancel, 1, memory_order_release);
    sch_wake(sch, slot->cancel);
}

void sch_handoff_deinit(struct sch *sch, struct sch_handoff *slot)
{
    if (slot->slab.ptr == nullptr) return;
    uint32_t state = SCH_SLAB_WITH_HOST;
    if (atomic_compare_exchange_strong_explicit(&slot->word, &state, SCH_SLOT_DROPPED, memory_order_acq_rel,
                                                memory_order_acquire)) {
        // The task stays parked until it is woken, so the request and its cancel pointer live until then.
        sch_handoff_cancel(sch, slot);
        sch_wake(sch, &slot->word);
        return;
    }
    if (state != SCH_SLOT_DROPPED) sch_handoff_put(slot);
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

/* True when the slab went back to the worker; a dropped slot's slab goes back to its account instead. */
static bool sch_handoff_return(struct sch_handoff *slot)
{
    uint32_t state = SCH_SLAB_WITH_HOST;
    if (atomic_compare_exchange_strong_explicit(&slot->word, &state, SCH_SLAB_WITH_WORKER, memory_order_acq_rel,
                                                memory_order_acquire))
        return true;
    if (state == SCH_SLOT_DROPPED) sch_handoff_put(slot);
    return false;
}

cn_status sch_handoff_host(struct sch *sch, struct sch_handoff *slot, sch_handoff_fn *provider, void *ctx)
{
    if (atomic_load_explicit(&slot->word, memory_order_acquire) != SCH_SLAB_WITH_HOST) {
        (void)sch_handoff_return(slot);
        return CN_ERR_CANCELLED;
    }
    if (slot->direction == SCH_HANDOFF_FROM_HOST) slot->len = 0;
    cn_status status = provider(ctx, slot->slab.ptr, &slot->len);
    if (status == CN_OK && slot->len > MEM_SLAB_BYTES) status = CN_ERR_ARGUMENT;
    // The slab goes back even on failure, so the task never stays parked; it wakes seeing the cancel and no bytes, so a
    // failed stream never looks like a short one.
    if (status != CN_OK) {
        slot->len = 0;
        sch_handoff_cancel(sch, slot);
    }
    if (sch_handoff_return(slot)) sch_wake(sch, &slot->word);
    return status;
}

bool sch_handoff_pending(const struct sch_handoff *slot)
{
    return atomic_load_explicit(&slot->word, memory_order_acquire) == SCH_SLAB_WITH_HOST;
}

void sch_handoff_close(struct sch_handoff *slot)
{
    if (atomic_load_explicit(&slot->word, memory_order_acquire) == SCH_SLOT_DROPPED)
        sch_handoff_put(slot);
    else
        atomic_store_explicit(&slot->word, SCH_SLOT_CLOSED, memory_order_release);
}
