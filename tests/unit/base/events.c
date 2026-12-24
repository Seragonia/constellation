/* The observation event ring: order, overflow, in-progress and dropped slots, and concurrent emitters and readers. */
#include "cn_test.h"

#include "base.h"

static struct base_events ring;
static struct base_event out[BASE_EVENT_SLOTS + 100];

static void emit_id(struct base_events *events, uint64_t id)
{
    struct base_event event = {.version = 1, .kind = 2, .exec_id = id};
    for (uint32_t i = 0; i < 5; i++) event.counters[i] = id;
    base_event_emit(events, &event);
}

CN_TEST(u_base_events)
{
    base_events_init(&ring);
    uint32_t n = 0;
    uint64_t lost = 0;
    emit_id(nullptr, 1);
    base_events_read(&ring, out, 10, &n, &lost);
    CN_CHECK(n == 0 && lost == 0);
    for (uint64_t id = 0; id < 5; id++) emit_id(&ring, id);
    base_events_read(&ring, out, 3, &n, &lost);
    CN_CHECK(n == 3 && lost == 0 && out[0].exec_id == 0 && out[2].exec_id == 2 && out[2].kind == 2);
    base_events_read(&ring, out, 10, &n, &lost);
    CN_CHECK(n == 2 && lost == 0 && out[1].exec_id == 4 && out[1].counters[4] == 4);

    // Emitters lap a slow reader: it gets the last full ring and counts the rest as lost.
    for (uint64_t id = 0; id < 1000; id++) emit_id(&ring, 100 + id);
    base_events_read(&ring, out, BASE_EVENT_SLOTS + 100, &n, &lost);
    CN_CHECK(n == BASE_EVENT_SLOTS && lost == 1000 - BASE_EVENT_SLOTS);
    CN_CHECK(out[0].exec_id == 100 + 1000 - BASE_EVENT_SLOTS && out[n - 1].exec_id == 1099);

    // An event that is still being written stops the read, and the next read gets it.
    uint64_t head = atomic_load(&ring.head);
    emit_id(&ring, 7);
    struct base_event_slot *slot = &ring.slots[head % BASE_EVENT_SLOTS];
    atomic_store(&slot->seq, 2 * head + 1);
    base_events_read(&ring, out, 10, &n, &lost);
    CN_CHECK(n == 0 && lost == 0);
    atomic_store(&slot->seq, 2 * head + 2);
    base_events_read(&ring, out, 10, &n, &lost);
    CN_CHECK(n == 1 && lost == 0 && out[0].exec_id == 7);

    // An emitter that finds its slot still being written by a stalled one, a lap behind, drops its event and never
    // waits.
    head = atomic_load(&ring.head);
    slot = &ring.slots[head % BASE_EVENT_SLOTS];
    atomic_store(&slot->seq, 2 * (head - BASE_EVENT_SLOTS) + 1);
    emit_id(&ring, 8);
    CN_CHECK(atomic_load(&slot->seq) == 2 * (head - BASE_EVENT_SLOTS) + 1);
    emit_id(&ring, 9);
    base_events_read(&ring, out, 10, &n, &lost);
    CN_CHECK(n == 1 && lost == 1 && out[0].exec_id == 9);

    // A reader 2^40 events behind skips straight to the last ring instead of walking the gap.
    atomic_fetch_add(&ring.head, 1ull << 40);
    base_events_read(&ring, out, 10, &n, &lost);
    CN_CHECK(n == 0 && lost == 1ull << 40);
}

enum { EMITTERS = 4, READERS = 2, PER_EMITTER = 200000 };

struct shared {
    _Atomic uint32_t emitting;
    uint64_t taken[READERS], lost[READERS];
    bool torn[READERS], unordered[READERS];
};

static struct shared shared;
static struct base_event batches[READERS][64];

static int emitter(void *arg)
{
    uint64_t base = (uint64_t)*(const uint32_t *)arg << 32;
    for (uint64_t i = 1; i <= PER_EMITTER; i++) emit_id(&ring, base | i);
    atomic_fetch_sub(&shared.emitting, 1);
    return 0;
}

static int reader(void *arg)
{
    uint32_t own = *(const uint32_t *)arg;
    uint64_t last[EMITTERS] = {0};
    for (;;) {
        bool done = atomic_load(&shared.emitting) == 0;
        uint32_t n = 0;
        uint64_t lost = 0;
        base_events_read(&ring, batches[own], 64, &n, &lost);
        shared.lost[own] += lost;
        shared.taken[own] += n;
        for (uint32_t i = 0; i < n; i++) {
            const struct base_event *event = &batches[own][i];
            uint64_t id = event->exec_id;
            for (uint32_t ci = 0; ci < 5; ci++) shared.torn[own] |= event->counters[ci] != id;
            uint32_t source = (uint32_t)(id >> 32);
            if (source >= EMITTERS || (id & UINT32_MAX) <= last[source])
                shared.unordered[own] = true;
            else
                last[source] = id & UINT32_MAX;
        }
        if (done && n == 0 && lost == 0) return 0;
    }
}

CN_TEST(u_base_events_threads)
{
    // Each event goes whole to one reader or into the lost count of one reader, and the events of one emitter keep
    // their order.
    base_events_init(&ring);
    shared = (struct shared){.emitting = EMITTERS};
    static const uint32_t ids[EMITTERS] = {0, 1, 2, 3};
    cn_test_thread *threads[EMITTERS + READERS];
    for (uint32_t i = 0; i < READERS; i++)
        CN_CHECK((threads[i] = cn_test_thread_start(reader, (void *)&ids[i])) != nullptr);
    for (uint32_t i = 0; i < EMITTERS; i++)
        CN_CHECK((threads[READERS + i] = cn_test_thread_start(emitter, (void *)&ids[i])) != nullptr);
    for (uint32_t i = 0; i < EMITTERS + READERS; i++) CN_CHECK(cn_test_thread_wait(threads[i], UINT32_MAX, nullptr));
    uint64_t total = 0;
    for (uint32_t i = 0; i < READERS; i++) {
        CN_CHECK(!shared.torn[i] && !shared.unordered[i]);
        total += shared.taken[i] + shared.lost[i];
    }
    CN_CHECK(total == (uint64_t)EMITTERS * PER_EMITTER && atomic_load(&ring.head) == total);
    CN_CHECK(shared.taken[0] + shared.taken[1] > 0);
}
