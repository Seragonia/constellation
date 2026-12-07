#include <string.h>

#include "store_internal.h"

enum : uint32_t { WORDS = (offsetof(struct cat_entry, body) + STORE_CAT_BODY) / 8 };
static_assert(sizeof(struct store_cat_slot) == 264);

static struct store_cat_slot *slot_of(const struct store_cat *cache, uint8_t kind, uint64_t id)
{
    uint64_t hash = (id ^ (uint64_t)kind << 56) * 0x9E3779B97F4A7C15ull;
    uint32_t i = (uint32_t)(hash >> 32) & (cache->n - 1);
    return &cache->segments[i / STORE_CAT_SEGMENT][i % STORE_CAT_SEGMENT];
}

bool store_cat_lookup(const struct store_cat *cache, uint8_t kind, uint64_t id, uint64_t version, struct cat_entry *out)
{
    struct store_cat_slot *slot = slot_of(cache, kind, id);
    uint64_t before = atomic_load_explicit(&slot->seq, memory_order_acquire);
    if (before % 2 != 0) return false;
    uint64_t words[WORDS];
    for (uint32_t i = 0; i < WORDS; i++) words[i] = atomic_load_explicit(&slot->words[i], memory_order_relaxed);
    atomic_thread_fence(memory_order_acquire);
    if (atomic_load_explicit(&slot->seq, memory_order_relaxed) != before) return false;
    memcpy(out, words, sizeof words);
    memset((uint8_t *)out + sizeof words, 0, sizeof *out - sizeof words);
    return before != 0 && out->catalog_version == version && out->kind == kind && out->id == id;
}

void store_cat_fill(const struct store_cat *cache, const struct cat_entry *entry)
{
    if (entry->len > STORE_CAT_BODY) return;
    struct store_cat_slot *slot = slot_of(cache, entry->kind, entry->id);
    uint64_t seq = atomic_load_explicit(&slot->seq, memory_order_relaxed);
    if (seq % 2 != 0 || !atomic_compare_exchange_strong(&slot->seq, &seq, seq + 1)) return;
    atomic_thread_fence(memory_order_release);
    uint64_t words[WORDS];
    memcpy(words, entry, sizeof words);
    for (uint32_t i = 0; i < WORDS; i++) atomic_store_explicit(&slot->words[i], words[i], memory_order_relaxed);
    atomic_store_explicit(&slot->seq, seq + 2, memory_order_release);
}
