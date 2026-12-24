/* Maintenance claims across threads, and the catalog cache's version rule and torn-read guard. */
#include "cn_test.h"
#include "store_internal.h"

enum : uint32_t { SLOTS = 8, THREADS = 6, TREES = 3, ITERATIONS = 20000 };

static struct store_claim claims[SLOTS];
static _Atomic uint32_t holders[TREES];
static _Atomic uint32_t taken[TREES];
static _Atomic uint32_t violations;
static _Atomic uint32_t next_thread;

static int claim_thread(void *)
{
    uint64_t seed = (uint64_t)atomic_fetch_add(&next_thread, 1) * 7919 + 1;
    for (uint32_t i = 0; i < ITERATIONS; i++) {
        seed = seed * 6364136223846793005ull + 1442695040888963407ull;
        uint32_t tree = (uint32_t)(seed >> 33) % TREES;
        uint32_t slot = 0;
        // Trees 0 and 1 differ only in their index, and tree 2 differs in its tag.
        if (!store_claim_take(claims, SLOTS, tree == 2 ? FMT_KS_IN : FMT_KS_OUT, 5, tree == 1, &slot)) continue;
        if (atomic_fetch_add(&holders[tree], 1) != 0) atomic_fetch_add(&violations, 1);
        atomic_fetch_add(&taken[tree], 1);
        cn_test_yield();
        atomic_fetch_sub(&holders[tree], 1);
        store_claim_drop(claims, slot);
    }
    return 0;
}

CN_TEST(u_store_claim_race)
{
    cn_test_thread *threads[THREADS];
    atomic_store(&next_thread, 0);
    for (uint32_t i = 0; i < THREADS; i++) threads[i] = cn_test_thread_start(claim_thread, nullptr);
    for (uint32_t i = 0; i < THREADS; i++)
        CN_CHECK(threads[i] != nullptr && cn_test_thread_wait(threads[i], UINT32_MAX, nullptr));
    CN_CHECK(atomic_load(&violations) == 0);
    for (uint32_t i = 0; i < TREES; i++) CN_CHECK(atomic_load(&taken[i]) > 0);
    for (uint32_t i = 0; i < SLOTS; i++) CN_CHECK(atomic_load(&claims[i].state) == 0);
    // A held tree refuses a second claim, a distinct one is taken, and a full table refuses.
    uint32_t slot_a = 0, slot_b = 0, slot_c = 0;
    CN_CHECK(store_claim_take(claims, 2, FMT_KS_OUT, 1, 0, &slot_a));
    CN_CHECK(!store_claim_take(claims, 2, FMT_KS_OUT, 1, 0, &slot_c));
    CN_CHECK(store_claim_take(claims, 2, FMT_KS_OUT, 2, 0, &slot_b) && slot_b != slot_a);
    CN_CHECK(!store_claim_take(claims, 2, FMT_KS_IN, 9, 0, &slot_c));
    store_claim_drop(claims, slot_a);
    store_claim_drop(claims, slot_b);
    CN_CHECK(store_claim_take(claims, 2, FMT_KS_OUT, 1, 0, &slot_a));
    store_claim_drop(claims, slot_a);
}

/* ---- u_store_cat_cache_version ---- */

enum : uint32_t { CAT_N = 256 };

static struct store_cat_slot cat_slots[CAT_N];
static struct store_cat_slot *cat_segments[2] = {cat_slots, cat_slots + STORE_CAT_SEGMENT};
static struct store_cat cache = {cat_segments, CAT_N};
static _Atomic bool cat_stop;
static _Atomic uint32_t cat_torn;

static struct cat_entry cat_make(uint64_t id, uint64_t version)
{
    struct cat_entry entry = {.catalog_version = version, .id = id, .kind = CAT_GRAPH, .len = 232};
    for (uint32_t i = 0; i < 232; i++) entry.body[i] = (uint8_t)(version + i);
    return entry;
}

static int cat_writer(void *)
{
    for (uint64_t ver = 1; !atomic_load(&cat_stop); ver++) {
        struct cat_entry entry = cat_make(42, ver);
        store_cat_fill(&cache, &entry);
    }
    return 0;
}

CN_TEST(u_store_cat_cache_version)
{
    static_assert(STORE_CAT_SEGMENT * 2 >= CAT_N);
    static struct cat_entry entry, out;
    entry = cat_make(7, 3);
    CN_CHECK(!store_cat_lookup(&cache, CAT_GRAPH, 7, 3, &out));
    store_cat_fill(&cache, &entry);
    CN_CHECK(store_cat_lookup(&cache, CAT_GRAPH, 7, 3, &out) && memcmp(&out, &entry, sizeof entry) == 0);
    CN_CHECK(!store_cat_lookup(&cache, CAT_GRAPH, 7, 4, &out));
    CN_CHECK(!store_cat_lookup(&cache, CAT_INDEX, 7, 3, &out));
    CN_CHECK(!store_cat_lookup(&cache, CAT_GRAPH, 8, 3, &out));
    // A descriptor longer than the body of a slot is not kept, so its reader takes it from the tree.
    entry = cat_make(9, 3);
    entry.len = STORE_CAT_BODY + 1;
    store_cat_fill(&cache, &entry);
    CN_CHECK(!store_cat_lookup(&cache, CAT_GRAPH, 9, 3, &out));
    // Readers racing a writer see whole entries or miss.
    cn_test_thread *writer = cn_test_thread_start(cat_writer, nullptr);
    CN_CHECK(writer != nullptr);
    uint32_t hits = 0;
    struct store_cat_slot *slot = nullptr;
    while (slot == nullptr)
        for (uint32_t i = 0; i < CAT_N && slot == nullptr; i++)
            if (atomic_load(&cat_slots[i].words[1]) == 42) slot = &cat_slots[i];
    for (uint32_t i = 0; i < 1000000; i++) {
        // Ask for the version that the slot holds right now, so that most reads race a fill of the same entry.
        uint64_t version = atomic_load(&slot->words[0]);
        if (store_cat_lookup(&cache, CAT_GRAPH, 42, version, &out)) {
            hits++;
            entry = cat_make(42, out.catalog_version);
            if (memcmp(&out, &entry, sizeof entry) != 0) atomic_fetch_add(&cat_torn, 1);
        }
    }
    atomic_store(&cat_stop, true);
    CN_CHECK(cn_test_thread_wait(writer, UINT32_MAX, nullptr));
    CN_CHECK(atomic_load(&cat_torn) == 0);
    CN_CHECK(hits > 0);
}
