/* Latch word transitions, exclusion under threads, and the freeze gate with open edits. */
#include "sch_test.h"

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
    sch_test_sleep(20);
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

struct two_freezers {
    struct sch_gate gate;
    _Atomic uint32_t frozen;     /* freezers that took the gate */
    _Atomic uint32_t edit_open;  /* the first freezer's edit, between its begin and its end */
    _Atomic uint32_t violations; /* a freeze held while that edit was open */
};

static void spin_ms(uint32_t millis)
{
    uint64_t end = os_now_monotonic_ns() + (uint64_t)millis * 1000000;
    while (os_now_monotonic_ns() < end) {
    }
}

/* The first freezer begins an edit the moment it releases, before the second, parked on the gate, wakes. */
static DWORD WINAPI two_freezers_thread(void *arg)
{
    struct two_freezers *run = arg;
    sch_gate_freeze(&run->gate);
    bool first = atomic_fetch_add_explicit(&run->frozen, 1, memory_order_acq_rel) == 0;
    if (!first) {
        spin_ms(5);
        if (atomic_load_explicit(&run->edit_open, memory_order_acquire) != 0)
            atomic_fetch_add_explicit(&run->violations, 1, memory_order_relaxed);
    }
    sch_gate_release(&run->gate);
    struct sch_wait_desc wait = {0};
    if (first && sch_edit_begin(nullptr, &run->gate, &wait) == CN_OK) {
        atomic_store_explicit(&run->edit_open, 1, memory_order_release);
        spin_ms(20);
        atomic_store_explicit(&run->edit_open, 0, memory_order_release);
        sch_edit_end(nullptr, &run->gate);
    }
    return 0;
}

CN_TEST(u_sch_freeze_two)
{
    // Host threads, so the edits are not counted against a worker. Both freezers pass the open-edit check while a view
    // replacement holds the gate, then queue for it.
    for (uint32_t round = 0; round < 20; round++) {
        static struct two_freezers run;
        run = (struct two_freezers){0};
        sch_gate_excl(&run.gate);
        HANDLE threads[2];
        for (uint32_t i = 0; i < 2; i++) threads[i] = CreateThread(nullptr, 0, two_freezers_thread, &run, 0, nullptr);
        CN_CHECK(threads[0] != nullptr && threads[1] != nullptr);
        // Holding the gate, the host may not park.
        spin_ms(20);
        sch_gate_release(&run.gate);
        CN_CHECK(WaitForMultipleObjects(2, threads, TRUE, 10000) == WAIT_OBJECT_0);
        for (uint32_t i = 0; i < 2; i++) CloseHandle(threads[i]);
        CN_CHECK(run.frozen == 2 && run.violations == 0);
        CN_CHECK(run.gate.latch_word == 0 && run.gate.freeze_pending == 0 && run.gate.open_edits == 0);
    }
}

enum { WAKE_FREEZERS = 2, WAKE_EDITORS = 3, WAKE_ROUNDS = 20000 };

struct freeze_wake {
    struct sch_gate gate;
    _Atomic uint32_t round;    /* freezers freeze once per value; WAKE_ROUNDS and above end the threads */
    _Atomic uint32_t finished; /* freezes ended, over all rounds */
};

static DWORD WINAPI freeze_wake_freezer(void *arg)
{
    struct freeze_wake *run = arg;
    for (uint32_t round = 0; round < WAKE_ROUNDS; round++) {
        uint32_t open = 0;
        while ((open = atomic_load_explicit(&run->round, memory_order_acquire)) < round) {
        }
        if (open > WAKE_ROUNDS) return 0;
        sch_gate_freeze(&run->gate);
        // Long enough for the other freezer to park on the editors' count.
        for (uint32_t i = 0; i < 200; i++) (void)atomic_load_explicit(&run->round, memory_order_relaxed);
        sch_gate_release(&run->gate);
        atomic_fetch_add_explicit(&run->finished, 1, memory_order_release);
    }
    return 0;
}

static DWORD WINAPI freeze_wake_editor(void *arg)
{
    struct freeze_wake *run = arg;
    struct sch_wait_desc wait = {0};
    while (atomic_load_explicit(&run->round, memory_order_acquire) < WAKE_ROUNDS)
        if (sch_edit_begin(nullptr, &run->gate, &wait) == CN_OK) sch_edit_end(nullptr, &run->gate);
    return 0;
}

CN_TEST(u_sch_freeze_wake)
{
    // Two freezers per round, with edits beginning and backing out all along. A freezer that read a count above zero
    // parks on it, and the edit that brings the count to zero must wake it even when the other freezer released the
    // gate in between: with no freezer left to come, nothing else would.
    static struct freeze_wake run;
    HANDLE threads[WAKE_FREEZERS + WAKE_EDITORS];
    for (uint32_t i = 0; i < WAKE_FREEZERS + WAKE_EDITORS; i++) {
        threads[i] = CreateThread(nullptr, 0, i < WAKE_FREEZERS ? freeze_wake_freezer : freeze_wake_editor, &run, 0,
                                  nullptr);
        CN_CHECK(threads[i] != nullptr);
    }
    bool stuck = false;
    for (uint32_t round = 0; round < WAKE_ROUNDS && !stuck; round++) {
        uint64_t limit = os_now_monotonic_ns() + 2000000000u;
        while (!stuck && atomic_load_explicit(&run.finished, memory_order_acquire) != (round + 1) * WAKE_FREEZERS)
            stuck = os_now_monotonic_ns() > limit;
        atomic_store_explicit(&run.round, stuck ? WAKE_ROUNDS + 1 : round + 1, memory_order_release);
    }
    CN_CHECK(!stuck);
    // The wake a parked freezer missed, so the threads end.
    while (WaitForMultipleObjects(WAKE_FREEZERS, threads, TRUE, 10) != WAIT_OBJECT_0)
        os_unpark_all(&run.gate.open_edits);
    CN_CHECK(WaitForMultipleObjects(WAKE_FREEZERS + WAKE_EDITORS, threads, TRUE, 10000) == WAIT_OBJECT_0);
    for (uint32_t i = 0; i < WAKE_FREEZERS + WAKE_EDITORS; i++) CloseHandle(threads[i]);
    CN_CHECK(run.gate.latch_word == 0 && run.gate.freeze_pending == 0 && run.gate.open_edits == 0);
}
