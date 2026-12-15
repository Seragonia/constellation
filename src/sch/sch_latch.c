/* Latches on a 32-bit word that park through os_park, and the freeze gate built on one. */
#include "sch_internal.h"

enum : uint32_t { SCH_LATCH_HELD = SCH_LATCH_EXCLUSIVE | SCH_LATCH_SHARED_MASK };
/* The pending word counts the freezers that wait for the gate or hold it; the top bit says one of them holds it. */
enum : uint32_t { SCH_FREEZE_HELD = 1u << 31 };

/* One compare-exchange loop per acquire; false when the word's bits refuse it. */
static bool sch_latch_take_shared(_Atomic uint32_t *latch_word)
{
    uint32_t word = atomic_load_explicit(latch_word, memory_order_relaxed);
    while ((word & (SCH_LATCH_EXCLUSIVE | SCH_LATCH_WRITER_WAITS)) == 0) {
        CN_ASSERT((word & SCH_LATCH_SHARED_MASK) != SCH_LATCH_SHARED_MASK);
        if (atomic_compare_exchange_weak_explicit(latch_word, &word, word + 1, memory_order_acquire,
                                                  memory_order_relaxed))
            return true;
    }
    return false;
}

static bool sch_latch_take_excl(_Atomic uint32_t *latch_word)
{
    uint32_t word = atomic_load_explicit(latch_word, memory_order_relaxed);
    while ((word & SCH_LATCH_HELD) == 0) {
        if (atomic_compare_exchange_weak_explicit(latch_word, &word,
                                                  (word | SCH_LATCH_EXCLUSIVE) & ~SCH_LATCH_WRITER_WAITS,
                                                  memory_order_acquire, memory_order_relaxed))
            return true;
    }
    return false;
}

bool sch_latch_try_shared(_Atomic uint32_t *latch_word, enum os_lock_rank rank)
{
    if (!sch_latch_take_shared(latch_word)) return false;
    os_rank_enter(rank, false);
    return true;
}

bool sch_latch_try_excl(_Atomic uint32_t *latch_word, enum os_lock_rank rank)
{
    if (!sch_latch_take_excl(latch_word)) return false;
    os_rank_enter(rank, false);
    return true;
}

/* The rank is checked before any wait, where a wrong order would deadlock. A failed acquire sets the waiter bits it
 * needs in one compare-exchange and parks on the value it stored, so a release landing in between changes the word
 * and the park returns at once. */
static void sch_latch_acquire(_Atomic uint32_t *latch_word, enum os_lock_rank rank, bool exclusive)
{
    os_rank_enter(rank, true);
    if (exclusive ? sch_latch_take_excl(latch_word) : sch_latch_take_shared(latch_word)) return;
    uint64_t start = os_now_monotonic_ns();
    uint32_t blocked_by = exclusive ? SCH_LATCH_HELD : SCH_LATCH_EXCLUSIVE | SCH_LATCH_WRITER_WAITS;
    uint32_t wait_bits = exclusive ? SCH_LATCH_WAITERS | SCH_LATCH_WRITER_WAITS : SCH_LATCH_WAITERS;
    for (;;) {
        if (exclusive ? sch_latch_take_excl(latch_word) : sch_latch_take_shared(latch_word)) break;
        uint32_t word = atomic_load_explicit(latch_word, memory_order_relaxed);
        if ((word & blocked_by) == 0) continue;
        uint32_t parked = word | wait_bits;
        if (parked != word && !atomic_compare_exchange_strong_explicit(latch_word, &word, parked, memory_order_relaxed,
                                                                       memory_order_relaxed))
            continue;
        os_park_latch(latch_word, parked);
    }
    os_counter_lock_wait(rank, os_now_monotonic_ns() - start);
}

void sch_latch_shared(_Atomic uint32_t *latch_word, enum os_lock_rank rank)
{
    sch_latch_acquire(latch_word, rank, false);
}

void sch_latch_excl(_Atomic uint32_t *latch_word, enum os_lock_rank rank)
{
    sch_latch_acquire(latch_word, rank, true);
}

/* A release that leaves no holder clears the waiters bit and wakes everyone; with holders left nobody could proceed. */
static void sch_latch_release(_Atomic uint32_t *latch_word, uint32_t held, enum os_lock_rank rank)
{
    uint32_t word = atomic_load_explicit(latch_word, memory_order_relaxed);
    uint32_t released = 0;
    do {
        released = word - held;
        if ((released & SCH_LATCH_HELD) == 0) released &= ~SCH_LATCH_WAITERS;
    } while (!atomic_compare_exchange_weak_explicit(latch_word, &word, released, memory_order_release,
                                                    memory_order_relaxed));
    os_rank_leave(rank);
    if ((word & SCH_LATCH_WAITERS) != 0 && (released & SCH_LATCH_WAITERS) == 0) os_unpark_all(latch_word);
}

void sch_latch_release_shared(_Atomic uint32_t *latch_word, enum os_lock_rank rank)
{
    CN_ASSERT((atomic_load_explicit(latch_word, memory_order_relaxed) & SCH_LATCH_SHARED_MASK) != 0);
    sch_latch_release(latch_word, 1, rank);
}

void sch_latch_release_excl(_Atomic uint32_t *latch_word, enum os_lock_rank rank)
{
    CN_ASSERT((atomic_load_explicit(latch_word, memory_order_relaxed) & SCH_LATCH_HELD) == SCH_LATCH_EXCLUSIVE);
    sch_latch_release(latch_word, SCH_LATCH_EXCLUSIVE, rank);
}

void sch_gate_shared(struct sch_gate *gate)
{
    sch_latch_shared(&gate->latch_word, OS_RANK_FREEZE_GATE);
}

void sch_gate_excl(struct sch_gate *gate)
{
    sch_latch_excl(&gate->latch_word, OS_RANK_FREEZE_GATE);
}

void sch_gate_release(struct sch_gate *gate)
{
    // A shared holder never sees the exclusive bit, so the bit says which hold this is.
    if ((atomic_load_explicit(&gate->latch_word, memory_order_relaxed) & SCH_LATCH_EXCLUSIVE) == 0) {
        sch_latch_release_shared(&gate->latch_word, OS_RANK_FREEZE_GATE);
        return;
    }
    // Only the freezer's own hold ends the freeze; a view replacement leaves a waiting freeze pending.
    bool frozen = (atomic_load_explicit(&gate->freeze_pending, memory_order_seq_cst) & SCH_FREEZE_HELD) != 0;
    if (frozen) atomic_fetch_sub_explicit(&gate->freeze_pending, SCH_FREEZE_HELD | 1, memory_order_seq_cst);
    sch_latch_release_excl(&gate->latch_word, OS_RANK_FREEZE_GATE);
    if (frozen) os_unpark_all(&gate->freeze_pending);
}

static void sch_edit_leave(struct sch_gate *gate)
{
    uint32_t before = atomic_fetch_sub_explicit(&gate->open_edits, 1, memory_order_seq_cst);
    CN_ASSERT(before != 0);
    if (before == 1 && atomic_load_explicit(&gate->freeze_pending, memory_order_seq_cst) != 0)
        os_unpark_all(&gate->open_edits);
}

/* The freezer wakes synchronous editors directly. Task waits still need polling because it never calls sch_wake. */
cn_status sch_edit_begin(struct sch *sch, struct sch_gate *gate, struct sch_wait_desc *wait)
{
    CN_ASSERT(os_rank_held() == 0);
    for (;;) {
        // The count goes up before the pending word is read, and the freeze does the reverse, so one sees the other.
        atomic_fetch_add_explicit(&gate->open_edits, 1, memory_order_seq_cst);
        uint32_t pending = atomic_load_explicit(&gate->freeze_pending, memory_order_seq_cst);
        if (pending == 0) {
            sch_count_edit(sch, 1);
            return CN_OK;
        }
        sch_edit_leave(gate);
        if (wait != nullptr) {
            sch_wait_arm_polled(wait, &gate->freeze_pending, pending);
            return CN_WAIT;
        }
        os_park(&gate->freeze_pending, pending, UINT32_MAX);
    }
}

void sch_edit_end(struct sch *sch, struct sch_gate *gate)
{
    sch_count_edit(sch, -1);
    sch_edit_leave(gate);
}

/* Each freezer counts itself in the pending word for its whole wait, so another freezer's release leaves its mark up:
 * the edit that brings the count to zero sees the mark and wakes it. Once it has read zero no edit opens until its own
 * release, so the gate is taken without a second look. */
void sch_gate_freeze(struct sch_gate *gate)
{
    atomic_fetch_add_explicit(&gate->freeze_pending, 1, memory_order_seq_cst);
    uint32_t open_edits = 0;
    while ((open_edits = atomic_load_explicit(&gate->open_edits, memory_order_seq_cst)) != 0)
        os_park(&gate->open_edits, open_edits, UINT32_MAX);
    sch_gate_excl(gate);
    atomic_fetch_or_explicit(&gate->freeze_pending, SCH_FREEZE_HELD, memory_order_seq_cst);
}
