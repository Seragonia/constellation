#include "store_internal.h"

enum : uint32_t { CLAIM_FREE, CLAIM_FILLING, CLAIM_HELD };

/* A taker publishes its claim, then looks for another holder of the tree and backs off if it finds one. Of two racing
 * takers, at least one sees the other (both steps are sequentially consistent), so two never both hold one tree. Both
 * may back off, which only delays a step. */
bool store_claim_take(struct store_claim *table, uint32_t n, uint16_t tag, uint64_t graph, uint64_t index,
                      uint32_t *slot)
{
    uint32_t mine = n;
    for (uint32_t i = 0; i < n && mine == n; i++) {
        uint32_t expected = CLAIM_FREE;
        if (atomic_compare_exchange_strong(&table[i].state, &expected, CLAIM_FILLING)) mine = i;
    }
    if (mine == n) return false;
    atomic_store_explicit(&table[mine].tag, tag, memory_order_relaxed);
    atomic_store_explicit(&table[mine].graph, graph, memory_order_relaxed);
    atomic_store_explicit(&table[mine].index, index, memory_order_relaxed);
    atomic_store(&table[mine].state, CLAIM_HELD);
    for (uint32_t i = 0; i < n; i++) {
        if (i == mine || atomic_load(&table[i].state) != CLAIM_HELD) continue;
        uint16_t other = atomic_load_explicit(&table[i].tag, memory_order_relaxed);
        if (atomic_load_explicit(&table[i].graph, memory_order_relaxed) == graph &&
            (!tag || !other ||
             (other == tag && atomic_load_explicit(&table[i].index, memory_order_relaxed) == index))) {
            atomic_store(&table[mine].state, CLAIM_FREE);
            return false;
        }
    }
    *slot = mine;
    return true;
}

void store_claim_drop(struct store_claim *table, uint32_t slot)
{
    CN_ASSERT(atomic_load(&table[slot].state) == CLAIM_HELD);
    atomic_store(&table[slot].state, CLAIM_FREE);
}
