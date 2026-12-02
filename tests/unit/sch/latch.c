/* Latch word transitions, exclusion under threads, and the freeze gate with open edits. */
#include "cn_test.h"
#include "sch.h"

enum { LATCH_THREADS = 4, LATCH_ROUNDS = 20000 };

struct latch_race {
    _Atomic uint32_t latch_word;
    _Atomic uint32_t readers_inside;
    _Atomic uint32_t writers_inside;
    _Atomic uint32_t violations;
    uint32_t exclusive_count; /* a plain counter only writers touch */
};

static void latch_race_thread(void *arg)
{
    struct latch_race *race = arg;
    for (uint32_t i = 0; i < LATCH_ROUNDS; i++) {
        if (i % 8 == 0) {
            sch_latch_excl(&race->latch_word, OS_RANK_TREE_LATCH);
            if (atomic_fetch_add_explicit(&race->writers_inside, 1, memory_order_relaxed) != 0 ||
                atomic_load_explicit(&race->readers_inside, memory_order_relaxed) != 0)
                atomic_fetch_add_explicit(&race->violations, 1, memory_order_relaxed);
            race->exclusive_count++;
            atomic_fetch_sub_explicit(&race->writers_inside, 1, memory_order_relaxed);
            sch_latch_release_excl(&race->latch_word, OS_RANK_TREE_LATCH);
        } else {
            sch_latch_shared(&race->latch_word, OS_RANK_TREE_LATCH);
            atomic_fetch_add_explicit(&race->readers_inside, 1, memory_order_relaxed);
            if (atomic_load_explicit(&race->writers_inside, memory_order_relaxed) != 0)
                atomic_fetch_add_explicit(&race->violations, 1, memory_order_relaxed);
            atomic_fetch_sub_explicit(&race->readers_inside, 1, memory_order_relaxed);
            sch_latch_release_shared(&race->latch_word, OS_RANK_TREE_LATCH);
        }
    }
}

CN_TEST(u_sch_latch)
{
    _Atomic uint32_t word = 0;
    CN_CHECK(sch_latch_try_shared(&word, OS_RANK_TREE_LATCH) && word == 1);
    CN_CHECK(!sch_latch_try_excl(&word, OS_RANK_TREE_LATCH));
    sch_latch_release_shared(&word, OS_RANK_TREE_LATCH);
    CN_CHECK(word == 0);
    CN_CHECK(sch_latch_try_excl(&word, OS_RANK_TREE_LATCH) && word == SCH_LATCH_EXCLUSIVE);
    CN_CHECK(!sch_latch_try_shared(&word, OS_RANK_TREE_LATCH));
    sch_latch_release_excl(&word, OS_RANK_TREE_LATCH);
    CN_CHECK(word == 0);

    // A waiting writer keeps new readers out; its own acquire clears the bit.
    word = SCH_LATCH_WRITER_WAITS;
    CN_CHECK(!sch_latch_try_shared(&word, OS_RANK_TREE_LATCH));
    CN_CHECK(sch_latch_try_excl(&word, OS_RANK_TREE_LATCH) && word == SCH_LATCH_EXCLUSIVE);
    atomic_fetch_or_explicit(&word, SCH_LATCH_WAITERS, memory_order_relaxed);
    sch_latch_release_excl(&word, OS_RANK_TREE_LATCH);
    CN_CHECK(word == 0);
    CN_CHECK(sch_latch_try_shared(&word, OS_RANK_TREE_LATCH) && sch_latch_try_shared(&word, OS_RANK_TREE_LATCH));
    atomic_fetch_or_explicit(&word, SCH_LATCH_WAITERS, memory_order_relaxed);
    sch_latch_release_shared(&word, OS_RANK_TREE_LATCH);
    CN_CHECK(word == (SCH_LATCH_WAITERS | 1));
    sch_latch_release_shared(&word, OS_RANK_TREE_LATCH);
    CN_CHECK(word == 0);

    static struct latch_race race;
    for (uint32_t i = 0; i < LATCH_THREADS; i++) CN_CHECK(os_thread_start(i, latch_race_thread, &race, 65536) == CN_OK);
    for (uint32_t i = 0; i < LATCH_THREADS; i++) os_thread_join(i);
    CN_CHECK(race.violations == 0);
    CN_CHECK(race.exclusive_count == LATCH_THREADS * LATCH_ROUNDS / 8);
    CN_CHECK(race.latch_word == 0);
}

struct freeze_run {
    struct sch_gate *gate;
    _Atomic uint32_t frozen;
    _Atomic uint32_t thaw;
};

/* Latches belong to the thread that took them, so the freezer also releases. */
static void freeze_thread(void *arg)
{
    struct freeze_run *run = arg;
    sch_gate_freeze(run->gate);
    atomic_store_explicit(&run->frozen, 1, memory_order_release);
    os_unpark_all(&run->frozen);
    // Parking with the gate held would trap, so the holder spins.
    while (atomic_load_explicit(&run->thaw, memory_order_acquire) == 0) {
    }
    sch_gate_release(run->gate);
}

CN_TEST(u_sch_freeze_gate)
{
    static struct sch_gate gate;
    struct sch_wait_desc wait = {0};
    CN_CHECK(sch_edit_begin(nullptr, &gate, &wait) == CN_OK && gate.open_edits == 1);
    sch_edit_end(nullptr, &gate);
    sch_gate_shared(&gate);
    sch_gate_shared(&gate);
    CN_CHECK(gate.latch_word == 2);
    sch_gate_release(&gate);
    sch_gate_release(&gate);
    CN_CHECK(gate.latch_word == 0);

    sch_gate_freeze(&gate);
    CN_CHECK(gate.latch_word == SCH_LATCH_EXCLUSIVE && gate.freeze_pending != 0);
    sch_gate_release(&gate);
    CN_CHECK(gate.latch_word == 0 && gate.freeze_pending == 0);

    // A freeze waits for the open edit; edits that begin while it waits or holds the gate back out.
    static struct freeze_run run;
    run.gate = &gate;
    CN_CHECK(sch_edit_begin(nullptr, &gate, &wait) == CN_OK);
    CN_CHECK(os_thread_start(0, freeze_thread, &run, 65536) == CN_OK);
    while (atomic_load_explicit(&gate.freeze_pending, memory_order_acquire) == 0) os_park(&gate.freeze_pending, 0, 1);
    CN_CHECK(sch_edit_begin(nullptr, &gate, &wait) == CN_WAIT);
    _Atomic uint32_t pause = 0;
    os_park(&pause, 0, 20);
    CN_CHECK(atomic_load_explicit(&run.frozen, memory_order_acquire) == 0);
    sch_edit_end(nullptr, &gate);
    while (atomic_load_explicit(&run.frozen, memory_order_acquire) == 0) os_park(&run.frozen, 0, UINT32_MAX);
    CN_CHECK(gate.latch_word == SCH_LATCH_EXCLUSIVE);
    CN_CHECK(sch_edit_begin(nullptr, &gate, &wait) == CN_WAIT && gate.open_edits == 0);
    CN_CHECK(wait.word == &gate.freeze_pending && wait.value == gate.freeze_pending);
    atomic_store_explicit(&run.thaw, 1, memory_order_release);
    os_thread_join(0);
    CN_CHECK(gate.latch_word == 0 && gate.freeze_pending == 0 && gate.open_edits == 0);
}
