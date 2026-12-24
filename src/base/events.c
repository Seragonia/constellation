/* The observation event ring of one database. A sequence number in each slot makes each copy whole without a lock. */
#include "base.h"

static_assert(sizeof(struct base_event) == 64 && sizeof(struct base_events) == 65536);

thread_local struct base_obs *base_obs_now;

void base_events_init(struct base_events *events)
{
    memset(events, 0, sizeof *events);
}

void base_event_emit(struct base_events *events, const struct base_event *event)
{
    if (events == nullptr) return;
    uint64_t taken = atomic_fetch_add_explicit(&events->head, 1, memory_order_relaxed);
    struct base_event_slot *slot = &events->slots[taken % BASE_EVENT_SLOTS];
    // The slot is free when no event is being written to it and none later than taken took it. Otherwise this event is
    // dropped, and the next read counts it as lost.
    uint64_t seq = atomic_load_explicit(&slot->seq, memory_order_relaxed);
    do {
        if ((seq & 1) != 0 || seq > 2 * taken) return;
    } while (!atomic_compare_exchange_weak_explicit(&slot->seq, &seq, 2 * taken + 1, memory_order_acquire,
                                                    memory_order_relaxed));
    // The odd sequence is visible before any word changes, so a reader copying meanwhile sees the change.
    atomic_thread_fence(memory_order_release);
    uint64_t words[8];
    memcpy(words, event, sizeof words);
    for (uint32_t i = 0; i < 8; i++) atomic_store_explicit(&slot->words[i], words[i], memory_order_relaxed);
    atomic_store_explicit(&slot->seq, 2 * taken + 2, memory_order_release);
}

void base_events_read(struct base_events *events, struct base_event *out, uint32_t cap, uint32_t *n, uint64_t *lost)
{
    *n = 0;
    *lost = 0;
    uint64_t cursor = atomic_load_explicit(&events->cursor, memory_order_acquire);
    while (*n < cap) {
        uint64_t head = atomic_load_explicit(&events->head, memory_order_acquire);
        if (cursor >= head) break;
        // Events emitters have lapped since are gone.
        uint64_t first = head - cursor > BASE_EVENT_SLOTS ? head - BASE_EVENT_SLOTS : cursor;
        struct base_event_slot *slot = &events->slots[first % BASE_EVENT_SLOTS];
        uint64_t seq = atomic_load_explicit(&slot->seq, memory_order_acquire);
        if (seq == 2 * first + 1) break; // still being written: the next read gets it
        uint64_t words[8];
        for (uint32_t i = 0; i < 8; i++) words[i] = atomic_load_explicit(&slot->words[i], memory_order_relaxed);
        atomic_thread_fence(memory_order_acquire);
        bool whole = seq == 2 * first + 2 && atomic_load_explicit(&slot->seq, memory_order_relaxed) == seq;
        // Another reader that moved the cursor took these events, so start again from where it left it.
        if (!atomic_compare_exchange_strong_explicit(&events->cursor, &cursor, first + 1, memory_order_acq_rel,
                                                     memory_order_acquire))
            continue;
        *lost += first - cursor + (whole ? 0 : 1);
        if (whole) memcpy(&out[(*n)++], words, sizeof words);
        cursor = first + 1;
    }
}
