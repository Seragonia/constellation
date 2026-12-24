/* Accounts, grant growth and shrink requests, the FIFO admission queue, and random sequences over the invariants. */
#include "mem_test.h"

CN_TEST(u_mem_account)
{
    mem_runtime *runtime = mem_test_runtime(0);
    CN_CHECK(runtime != nullptr);
    // At the minimum, only the worker scratch is left beside the admission and transaction floors.
    CN_CHECK(mem_test_free(runtime) == 2 + MEM_ADMISSION_FLOOR_SLABS + MEM_TXN_SLABS);
    mem_account scratch = 0, other = 0;
    CN_CHECK(mem_account_open(runtime, 3, 2, &scratch) == CN_ERR_ARGUMENT);
    CN_CHECK(mem_account_open(runtime, 1, 9, &scratch) == CN_OK && mem_test_granted(runtime, scratch) == 2);
    CN_CHECK(mem_account_open(runtime, 1, 1, &other) == CN_ERR_MEMORY_LIMIT && other == 0);
    CN_CHECK(!mem_grant_grow(runtime, scratch, 1));
    mem_account_close(runtime, scratch);

    // Fixed tables and reserves never grow.
    CN_CHECK(!mem_grant_grow(runtime, MEM_ACC_FIXED, 1));
    CN_CHECK(!mem_grant_grow(runtime, MEM_ACC_RES_COMMIT, 1));
    CN_CHECK(mem_grant_grow(runtime, MEM_ACC_CACHE, 2) && !mem_grant_grow(runtime, MEM_ACC_CACHE, 1));
    CN_CHECK(mem_test_granted(runtime, MEM_ACC_CACHE) == runtime->cache_floor + 2);
    CN_CHECK(mem_grant_shrink_request(runtime, MEM_ACC_CACHE) == 0);

    // The account table is full after 64 + 4 x 4 - 7 dynamic accounts.
    mem_account accounts[80];
    uint32_t opened = 0;
    while (opened < 80 && mem_account_open(runtime, 0, 0, &accounts[opened]) == CN_OK) opened++;
    CN_CHECK(opened == 73);
    CN_CHECK(mem_account_open(runtime, 0, 0, &other) == CN_ERR_BUSY);
    while (opened > 0) mem_account_close(runtime, accounts[--opened]);
    CN_CHECK(mem_test_invariants(runtime));
    mem_runtime_deinit(runtime);

    // An open takes no slab while anyone waits, and never takes the background floor.
    runtime = mem_test_runtime(20);
    CN_CHECK(runtime != nullptr);
    uint32_t available = mem_admit_preview(runtime, 1, UINT32_MAX);
    struct mem_admission filler_queue = {0}, queue = {0};
    mem_account filler = 0, waiter = 0;
    CN_CHECK(mem_admit(runtime, available, available, 0, &filler_queue, &filler) == CN_OK);
    CN_CHECK(mem_test_free(runtime) == MEM_BACKGROUND_MIN_SLABS + MEM_TXN_SLABS);
    CN_CHECK(mem_account_open(runtime, 1, 1, &other) == CN_ERR_MEMORY_LIMIT);
    CN_CHECK(mem_account_open(runtime, 0, 4, &other) == CN_OK && mem_test_granted(runtime, other) == 0);
    CN_CHECK(!mem_grant_grow(runtime, other, 1) && !mem_grant_grow(runtime, MEM_ACC_CACHE, 1));
    mem_account_close(runtime, other);
    CN_CHECK(mem_admit(runtime, 1, 1, 0, &queue, &waiter) == CN_WAIT);
    CN_CHECK(mem_account_open(runtime, 0, 0, &other) == CN_ERR_NO_GRANT && other == 0);
    mem_admit_cancel(runtime, &queue);
    mem_account_close(runtime, filler);
    CN_CHECK(mem_account_open(runtime, 1, 1, &other) == CN_OK);
    mem_account_close(runtime, other);

    // Growth takes nothing while anyone waits, even with free slabs above every floor.
    filler = mem_test_admit_now(runtime, MEM_STATEMENT_MIN_SLABS, MEM_STATEMENT_MIN_SLABS, 0);
    CN_CHECK(filler != 0);
    uint32_t free_slabs = mem_test_free(runtime);
    CN_CHECK(free_slabs > MEM_ADMISSION_FLOOR_SLABS - MEM_STATEMENT_MIN_SLABS);
    CN_CHECK(mem_admit(runtime, free_slabs - 7, free_slabs - 7, 0, &queue, &waiter) == CN_WAIT);
    CN_CHECK(!mem_grant_grow(runtime, MEM_ACC_CACHE, 1));
    mem_admit_cancel(runtime, &queue);
    CN_CHECK(mem_grant_grow(runtime, MEM_ACC_CACHE, 1));
    mem_account_close(runtime, filler);
    CN_CHECK(mem_test_invariants(runtime));
    mem_runtime_deinit(runtime);
}

CN_TEST(s_mem_two_queries)
{
    mem_runtime *runtime = mem_test_runtime(20);
    CN_CHECK(runtime != nullptr);
    // A holder that cannot shrink leaves exactly 21 slabs to statements.
    uint32_t available = mem_admit_preview(runtime, 1, UINT32_MAX);
    CN_CHECK(available > 21);
    mem_account filler = mem_test_admit_now(runtime, available - 21, available - 21, 0);
    CN_CHECK(filler != 0 && mem_admit_preview(runtime, 13, 13) == 13);

    struct mem_admission first_queue = {0}, second_queue = {0};
    mem_account first = 0, second = 0;
    CN_CHECK(mem_admit(runtime, 13, 13, 0, &first_queue, &first) == CN_OK);
    CN_CHECK(mem_test_granted(runtime, first) == 13);
    CN_CHECK(mem_admit(runtime, 13, 13, 0, &second_queue, &second) == CN_WAIT && second == 0);
    CN_CHECK(second_queue.word != nullptr && second_queue.queued != 0);
    CN_CHECK(atomic_load_explicit(second_queue.word, memory_order_acquire) == second_queue.value);
    CN_CHECK(mem_admit_preview(runtime, 1, 1) == 0);
    struct mem_stats stats;
    mem_stats_read(runtime, &stats);
    CN_CHECK(stats.admissions_waiting == 1);

    // Calling again before anything has changed keeps the place.
    CN_CHECK(mem_admit(runtime, 13, 13, 0, &second_queue, &second) == CN_WAIT);
    mem_account_close(runtime, first);
    CN_CHECK(atomic_load_explicit(second_queue.word, memory_order_acquire) != second_queue.value);
    CN_CHECK(mem_admit(runtime, 13, 13, 0, &second_queue, &second) == CN_OK && second != 0);
    CN_CHECK(second_queue.queued == 0 && second_queue.word == nullptr);
    mem_account_close(runtime, second);
    mem_account_close(runtime, filler);
    CN_CHECK(mem_test_invariants(runtime));
    mem_runtime_deinit(runtime);
}

CN_TEST(u_mem_admit_fifo)
{
    mem_runtime *runtime = mem_test_runtime(40);
    CN_CHECK(runtime != nullptr);
    uint32_t available = mem_admit_preview(runtime, 13, UINT32_MAX);
    mem_account big = mem_test_admit_now(runtime, 13, UINT32_MAX, 0);
    CN_CHECK(big != 0 && mem_test_granted(runtime, big) == available);
    mem_slab held[128];
    uint32_t held_count = 0;
    while (held_count < 128 && mem_slab_get(runtime, big, &held[held_count]) == CN_OK) held_count++;
    CN_CHECK(held_count == available && held_count > 15);

    // Two waiters queue in order, and the head asks the holder above its minimum to give back.
    struct mem_admission head = {0}, tail = {0};
    mem_account head_account = 0, tail_account = 0;
    CN_CHECK(mem_admit(runtime, 13, 13, 0, &head, &head_account) == CN_WAIT);
    CN_CHECK(mem_admit(runtime, 2, 2, 0, &tail, &tail_account) == CN_WAIT);
    CN_CHECK(head.next == &tail && tail.prev == &head);
    CN_CHECK(mem_grant_shrink_request(runtime, big) == 13);
    // A failing call leaves the queue: only CN_WAIT keeps a place.
    CN_CHECK(mem_admit(runtime, 2, 2, MEM_ADMIT_BACKGROUND, &tail, &tail_account) == CN_ERR_ARGUMENT);
    CN_CHECK(!tail.queued && head.next == nullptr && runtime->queue_tail[MEM_LANE_STATEMENT] == &head);
    CN_CHECK(mem_admit(runtime, 2, 2, 0, &tail, &tail_account) == CN_WAIT && head.next == &tail);
    CN_CHECK(mem_admit(runtime, 0, 2, 0, &tail, &tail_account) == CN_ERR_ARGUMENT);
    CN_CHECK(!tail.queued && head.next == nullptr && runtime->waiting == 1);
    CN_CHECK(mem_admit(runtime, 2, 2, 0, &tail, &tail_account) == CN_WAIT && head.next == &tail);
    CN_CHECK(!mem_grant_grow(runtime, big, 1));

    // Each slab put shrinks the grant and moves the word, and the tail cannot pass the head.
    mem_slab_put(runtime, big, held[--held_count]);
    CN_CHECK(atomic_load_explicit(head.word, memory_order_acquire) != head.value);
    CN_CHECK(mem_test_granted(runtime, big) == available - 1 && mem_grant_shrink_request(runtime, big) == 12);
    CN_CHECK(mem_admit(runtime, 2, 2, 0, &tail, &tail_account) == CN_WAIT);
    for (uint32_t i = 0; i < 12; i++) mem_slab_put(runtime, big, held[--held_count]);
    CN_CHECK(mem_grant_shrink_request(runtime, big) == 0 && mem_test_granted(runtime, big) == available - 13);
    CN_CHECK(mem_admit(runtime, 2, 2, 0, &tail, &tail_account) == CN_WAIT);
    CN_CHECK(mem_admit(runtime, 13, 13, 0, &head, &head_account) == CN_OK);
    // Serving the head wakes the tail, which now asks for its own 2 slabs.
    CN_CHECK(atomic_load_explicit(tail.word, memory_order_acquire) != tail.value);
    CN_CHECK(mem_admit(runtime, 2, 2, 0, &tail, &tail_account) == CN_WAIT);
    CN_CHECK(mem_grant_shrink_request(runtime, big) == 2);
    mem_slab_put(runtime, big, held[--held_count]);
    mem_slab_put(runtime, big, held[--held_count]);
    CN_CHECK(mem_admit(runtime, 2, 2, 0, &tail, &tail_account) == CN_OK);
    CN_CHECK(mem_test_invariants(runtime));

    mem_test_put_all(runtime, big, held, &held_count);
    mem_account_close(runtime, big);
    mem_account_close(runtime, head_account);
    mem_account_close(runtime, tail_account);
    CN_CHECK(runtime->shrink_outstanding == 0 && mem_test_invariants(runtime));
    mem_runtime_deinit(runtime);
}

CN_TEST(u_mem_admit_cancel)
{
    mem_runtime *runtime = mem_test_runtime(20);
    CN_CHECK(runtime != nullptr);
    uint32_t available = mem_admit_preview(runtime, 1, UINT32_MAX);
    mem_account filler = mem_test_admit_now(runtime, 1, available, 0);
    CN_CHECK(filler != 0);
    mem_slab held[64];
    uint32_t held_count = 0;
    while (held_count < 64 && mem_slab_get(runtime, filler, &held[held_count]) == CN_OK) held_count++;
    CN_CHECK(held_count == available && held_count > 15);

    struct mem_admission first = {0}, middle = {0}, last = {0};
    mem_account account = 0;
    CN_CHECK(mem_admit(runtime, 13, 13, 0, &first, &account) == CN_WAIT);
    CN_CHECK(mem_admit(runtime, 13, 13, 0, &middle, &account) == CN_WAIT);
    CN_CHECK(mem_admit(runtime, 2, 2, 0, &last, &account) == CN_WAIT);
    CN_CHECK(mem_grant_shrink_request(runtime, filler) == 13);

    // Leaving from the middle keeps the order and wakes nobody.
    mem_admit_cancel(runtime, &middle);
    CN_CHECK(middle.queued == 0 && first.next == &last && last.prev == &first);
    CN_CHECK(atomic_load_explicit(last.word, memory_order_acquire) == last.value);
    struct mem_stats stats;
    mem_stats_read(runtime, &stats);
    CN_CHECK(stats.admissions_waiting == 2);
    mem_admit_cancel(runtime, &middle);

    // Leaving from the tail with waiters ahead keeps the head and its requests.
    CN_CHECK(mem_admit(runtime, 13, 13, 0, &middle, &account) == CN_WAIT && last.next == &middle);
    mem_admit_cancel(runtime, &middle);
    CN_CHECK(last.next == nullptr && runtime->queue_tail[MEM_LANE_STATEMENT] == &last);
    CN_CHECK(mem_grant_shrink_request(runtime, filler) == 13);

    // Leaving from the head drops its requests and wakes the next waiter, which then asks for its own slabs.
    mem_admit_cancel(runtime, &first);
    CN_CHECK(atomic_load_explicit(last.word, memory_order_acquire) != last.value);
    CN_CHECK(mem_grant_shrink_request(runtime, filler) == 0 && runtime->shrink_outstanding == 0);
    CN_CHECK(mem_admit(runtime, 2, 2, 0, &last, &account) == CN_WAIT);
    CN_CHECK(mem_grant_shrink_request(runtime, filler) == 2);

    // Last waiter leaves drops every shrink request.
    mem_admit_cancel(runtime, &last);
    mem_stats_read(runtime, &stats);
    CN_CHECK(stats.admissions_waiting == 0 && runtime->shrink_outstanding == 0);
    CN_CHECK(mem_grant_shrink_request(runtime, filler) == 0);
    CN_CHECK(mem_test_granted(runtime, filler) == available);
    CN_CHECK(mem_test_invariants(runtime));
    mem_test_put_all(runtime, filler, held, &held_count);
    mem_account_close(runtime, filler);
    CN_CHECK(mem_admit(runtime, 13, 13, 0, &first, &account) == CN_OK);
    mem_account_close(runtime, account);
    mem_runtime_deinit(runtime);
}

enum { MEM_TEST_CANCEL_ROUNDS = 3000 };

struct mem_test_release {
    mem_runtime *runtime;
    mem_account account;
    _Atomic uint32_t stop;
    uint32_t held_count;
    mem_slab held[64];
};

/* Gives slabs back and takes them again, so that grants shrink while the queue changes. */
static void mem_test_release_run(void *arg)
{
    struct mem_test_release *release = arg;
    while (!atomic_load_explicit(&release->stop, memory_order_acquire)) {
        if (release->held_count != 0)
            mem_slab_put(release->runtime, release->account, release->held[--release->held_count]);
        if (mem_slab_get(release->runtime, release->account, &release->held[release->held_count]) == CN_OK)
            release->held_count++;
    }
}

CN_TEST(u_mem_admit_cancel_threads)
{
    mem_runtime *runtime = mem_test_runtime(20);
    CN_CHECK(runtime != nullptr);
    uint32_t available = mem_admit_preview(runtime, 1, UINT32_MAX);
    struct mem_test_release release = {.runtime = runtime};
    release.account = mem_test_admit_now(runtime, 1, available, 0);
    CN_CHECK(release.account != 0 && available <= 64);
    while (mem_slab_get(runtime, release.account, &release.held[release.held_count]) == CN_OK) release.held_count++;
    CN_CHECK(os_thread_start(1, mem_test_release_run, &release, MEM_STACK_BYTES) == CN_OK);
    // Waiters join and leave from both ends while the holder gives back. A served waiter closes at once.
    struct mem_admission queues[3] = {0};
    mem_account account = 0;
    uint64_t seed = 7;
    uint32_t bad = 0;
    for (uint32_t round = 0; round < MEM_TEST_CANCEL_ROUNDS; round++) {
        struct mem_admission *queue = &queues[mem_test_next(&seed) % 3];
        if (queue->queued && mem_test_next(&seed) % 2 == 0) {
            mem_admit_cancel(runtime, queue);
            bad += queue->queued;
            continue;
        }
        cn_status status = mem_admit(runtime, 1 + mem_test_next(&seed) % 13, 13, 0, queue, &account);
        if (status == CN_OK) mem_account_close(runtime, account);
        bad += status != CN_OK && status != CN_WAIT;
    }
    for (uint32_t i = 0; i < 3; i++) mem_admit_cancel(runtime, &queues[i]);
    atomic_store_explicit(&release.stop, 1, memory_order_release);
    os_thread_join(1);
    CN_CHECK(bad == 0 && runtime->waiting == 0 && runtime->shrink_outstanding == 0);
    CN_CHECK(runtime->queue_head[MEM_LANE_STATEMENT] == nullptr && mem_test_invariants(runtime));
    mem_test_put_all(runtime, release.account, release.held, &release.held_count);
    mem_account_close(runtime, release.account);
    mem_runtime_deinit(runtime);
}

CN_TEST(u_mem_admit_background)
{
    mem_runtime *runtime = mem_test_runtime(20);
    CN_CHECK(runtime != nullptr);
    uint32_t available = mem_admit_preview(runtime, 1, UINT32_MAX);
    mem_account filler = mem_test_admit_now(runtime, 1, available, 0);
    CN_CHECK(filler != 0);
    mem_slab held[64];
    uint32_t held_count = 0;
    while (held_count < 64 && mem_slab_get(runtime, filler, &held[held_count]) == CN_OK) held_count++;
    CN_CHECK(held_count == available && held_count > 15);

    // A statement waits at the head. A background task still takes its floor at once, and only the floor.
    struct mem_admission statement_queue = {0}, task_queue = {0}, second_queue = {0};
    mem_account statement = 0, task = 0, second = 0;
    CN_CHECK(mem_admit(runtime, 13, 13, 0, &statement_queue, &statement) == CN_WAIT);
    CN_CHECK(mem_admit(runtime, MEM_BACKGROUND_MIN_SLABS, 100, MEM_ADMIT_BACKGROUND, &task_queue, &task) == CN_OK);
    CN_CHECK(mem_test_granted(runtime, task) == MEM_BACKGROUND_MIN_SLABS && !task_queue.queued);
    CN_CHECK(mem_grant_shrink_request(runtime, filler) == 13);
    // A second task waits in its own lane for the floor and asks no holder.
    CN_CHECK(mem_admit(runtime, 1, 1, MEM_ADMIT_BACKGROUND, &second_queue, &second) == CN_WAIT);
    CN_CHECK(runtime->shrink_outstanding == 13 && runtime->waiting == 2);
    mem_account_close(runtime, task);
    CN_CHECK(atomic_load_explicit(second_queue.word, memory_order_acquire) != second_queue.value);
    CN_CHECK(mem_admit(runtime, 1, 1, MEM_ADMIT_BACKGROUND, &second_queue, &second) == CN_OK);
    // The statement is served once the holder gives back, leaving the background grant aside.
    mem_test_put_all(runtime, filler, held, &held_count);
    CN_CHECK(mem_admit(runtime, 13, 13, 0, &statement_queue, &statement) == CN_OK);
    CN_CHECK(runtime->waiting == 0 && mem_test_invariants(runtime));
    mem_account_close(runtime, second);
    mem_account_close(runtime, statement);
    mem_account_close(runtime, filler);
    CN_CHECK(mem_test_invariants(runtime));
    mem_runtime_deinit(runtime);

    // With more free slabs than the floor, a background task behind a waiting statement still gets only the floor, and
    // a background head behind that statement asks no holder.
    runtime = mem_test_runtime(20);
    CN_CHECK(runtime != nullptr);
    available = mem_admit_preview(runtime, 1, UINT32_MAX);
    filler = mem_test_admit_now(runtime, available - 5, available - 5, 0);
    CN_CHECK(filler != 0 && mem_test_free(runtime) == MEM_BACKGROUND_MIN_SLABS + MEM_TXN_SLABS + 5);
    CN_CHECK(mem_admit(runtime, 13, 13, 0, &statement_queue, &statement) == CN_WAIT);
    task = mem_test_admit_now(runtime, 1, 100, MEM_ADMIT_BACKGROUND);
    CN_CHECK(task != 0 && mem_test_granted(runtime, task) == MEM_BACKGROUND_MIN_SLABS);
    held_count = 0;
    while (held_count < MEM_BACKGROUND_MIN_SLABS && mem_slab_get(runtime, task, &held[held_count]) == CN_OK)
        held_count++;
    CN_CHECK(mem_admit(runtime, 5, 5, MEM_ADMIT_BACKGROUND, &second_queue, &second) == CN_WAIT);
    CN_CHECK(mem_grant_shrink_request(runtime, task) == 0 && runtime->shrink_outstanding == 0);
    mem_admit_cancel(runtime, &second_queue);
    mem_admit_cancel(runtime, &statement_queue);
    mem_test_put_all(runtime, task, held, &held_count);
    mem_account_close(runtime, task);
    mem_account_close(runtime, filler);
    CN_CHECK(mem_test_invariants(runtime));
    mem_runtime_deinit(runtime);
}

CN_TEST(u_mem_admit_background_wake)
{
    mem_runtime *runtime = mem_test_runtime(40);
    CN_CHECK(runtime != nullptr);
    // The cache holds 5 slabs above its floor, and a statement holds the rest of what statements may take.
    CN_CHECK(mem_grant_grow(runtime, MEM_ACC_CACHE, 5));
    mem_slab frames[64];
    uint32_t frame_count = 0;
    while (frame_count < 64 && mem_slab_get(runtime, MEM_ACC_CACHE, &frames[frame_count]) == CN_OK) frame_count++;
    uint32_t available = mem_admit_preview(runtime, 1, UINT32_MAX);
    mem_account filler = mem_test_admit_now(runtime, available, available, 0);
    mem_account task = mem_test_admit_now(runtime, 1, MEM_BACKGROUND_MIN_SLABS, MEM_ADMIT_BACKGROUND);
    CN_CHECK(filler != 0 && task != 0 && mem_test_granted(runtime, task) == MEM_BACKGROUND_MIN_SLABS);
    mem_slab held[MEM_BACKGROUND_MIN_SLABS];
    uint32_t held_count = 0;
    while (held_count < MEM_BACKGROUND_MIN_SLABS) {
        CN_CHECK(mem_slab_get(runtime, task, &held[held_count]) == CN_OK);
        held_count++;
    }
    // A background head waits, and the task then leaves 7 slabs of its grant unused.
    struct mem_admission background_queue = {0}, statement_queue = {0};
    mem_account background = 0, statement = 0;
    CN_CHECK(mem_admit(runtime, 5, 5, MEM_ADMIT_BACKGROUND, &background_queue, &background) == CN_WAIT);
    for (uint32_t i = 0; i < 7; i++) mem_slab_put(runtime, task, held[--held_count]);
    // The ask of a statement head takes that unused grant back at once: the background floor grows, so the word moves.
    CN_CHECK(mem_admit(runtime, 13, 13, 0, &statement_queue, &statement) == CN_WAIT);
    CN_CHECK(mem_test_granted(runtime, task) == 1 && runtime->background_granted == 1);
    CN_CHECK(atomic_load_explicit(background_queue.word, memory_order_acquire) != background_queue.value);
    CN_CHECK(atomic_load_explicit(statement_queue.word, memory_order_acquire) == statement_queue.value);
    CN_CHECK(mem_admit(runtime, 5, 5, MEM_ADMIT_BACKGROUND, &background_queue, &background) == CN_OK);
    mem_account_close(runtime, background);
    mem_admit_cancel(runtime, &statement_queue);
    mem_test_put_all(runtime, task, held, &held_count);
    mem_test_put_all(runtime, MEM_ACC_CACHE, frames, &frame_count);
    mem_account_close(runtime, task);
    mem_account_close(runtime, filler);
    CN_CHECK(mem_test_invariants(runtime));
    mem_runtime_deinit(runtime);
}

CN_TEST(u_mem_admit_limit)
{
    mem_runtime *runtime = mem_test_runtime(20);
    CN_CHECK(runtime != nullptr);
    struct mem_admission queue = {0};
    mem_account account = 0;
    CN_CHECK(mem_admit(runtime, 0, 1, 0, &queue, &account) == CN_ERR_ARGUMENT);
    CN_CHECK(mem_admit(runtime, 2, 1, 0, &queue, &account) == CN_ERR_ARGUMENT);
    CN_CHECK(mem_admit(runtime, 1, 1, MEM_ADMIT_RESUME << 1, &queue, &account) == CN_ERR_ARGUMENT);
    // A background task's minimum is at most the background floor.
    CN_CHECK(mem_admit(runtime, MEM_BACKGROUND_MIN_SLABS + 1, 20, MEM_ADMIT_BACKGROUND, &queue, &account) ==
             CN_ERR_ARGUMENT);
    // A request above the arena less the fixed tables, the reserves, the cache floor and the background floor fails at
    // once.
    uint32_t ceiling = runtime->admit_ceiling - MEM_BACKGROUND_MIN_SLABS - MEM_TXN_SLABS;
    CN_CHECK(mem_admit(runtime, ceiling + 1, ceiling + 1, 0, &queue, &account) == CN_ERR_MEMORY_LIMIT);
    CN_CHECK(queue.queued == 0);

    // Statements leave the background and transaction floors free, and a background task takes its floor.
    uint32_t available = mem_admit_preview(runtime, 1, UINT32_MAX);
    CN_CHECK(available == mem_test_free(runtime) - MEM_BACKGROUND_MIN_SLABS - MEM_TXN_SLABS);
    mem_account statement = mem_test_admit_now(runtime, available, available, 0);
    CN_CHECK(statement != 0 && mem_admit_preview(runtime, 1, 1) == 0);
    mem_account task = mem_test_admit_now(runtime, MEM_BACKGROUND_MIN_SLABS, 100, MEM_ADMIT_BACKGROUND);
    CN_CHECK(task != 0 && mem_test_granted(runtime, task) == MEM_BACKGROUND_MIN_SLABS);
    mem_account_close(runtime, task);

    // Memory held by open accounts never returns to admissions, so a request above the rest fails at the head.
    mem_account_close(runtime, statement);
    mem_account held = 0;
    uint32_t spare = mem_test_free(runtime) - MEM_ADMISSION_FLOOR_SLABS - MEM_TXN_SLABS;
    CN_CHECK(mem_account_open(runtime, spare, spare, &held) == CN_OK);
    uint32_t rest = mem_admit_preview(runtime, 1, UINT32_MAX);
    CN_CHECK(rest + 1 <= ceiling);
    // A head that can never be served fails before asking anyone: the unused grant of a holder stays.
    mem_account unused = mem_test_admit_now(runtime, 1, rest, 0);
    CN_CHECK(unused != 0 && mem_test_granted(runtime, unused) == rest);
    CN_CHECK(mem_admit(runtime, rest + 1, rest + 1, 0, &queue, &account) == CN_ERR_MEMORY_LIMIT);
    CN_CHECK(queue.queued == 0 && account == 0);
    CN_CHECK(mem_test_granted(runtime, unused) == rest && runtime->shrink_outstanding == 0);
    mem_account_close(runtime, unused);
    struct mem_stats stats;
    mem_stats_read(runtime, &stats);
    CN_CHECK(stats.admissions_waiting == 0);
    mem_account_close(runtime, held);
    CN_CHECK(mem_test_invariants(runtime));
    mem_runtime_deinit(runtime);
}

CN_TEST(u_mem_admit_busy)
{
    mem_runtime *runtime = mem_test_runtime(40);
    CN_CHECK(runtime != nullptr);
    uint32_t available = mem_admit_preview(runtime, 1, UINT32_MAX);
    mem_account big = mem_test_admit_now(runtime, 1, available, 0);
    CN_CHECK(big != 0);
    mem_account accounts[200];
    uint32_t opened = 0;
    while (opened < 200 && mem_account_open(runtime, 0, 0, &accounts[opened]) == CN_OK) opened++;
    CN_CHECK(opened > 0 && opened < 200);
    // A full account table fails at once: no holder is asked, and nobody queues for an entry.
    struct mem_admission queue = {0};
    mem_account account = 0;
    CN_CHECK(mem_admit(runtime, 13, 13, 0, &queue, &account) == CN_ERR_BUSY && !queue.queued);
    CN_CHECK(mem_test_granted(runtime, big) == available && runtime->shrink_outstanding == 0);
    mem_slab held[128];
    uint32_t held_count = 0;
    while (held_count < 128 && mem_slab_get(runtime, big, &held[held_count]) == CN_OK) held_count++;
    CN_CHECK(mem_admit(runtime, 13, 13, MEM_ADMIT_BACKGROUND, &queue, &account) == CN_ERR_ARGUMENT);
    CN_CHECK(mem_admit(runtime, 8, 8, MEM_ADMIT_BACKGROUND, &queue, &account) == CN_ERR_BUSY);
    CN_CHECK(mem_admit(runtime, 13, 13, 0, &queue, &account) == CN_ERR_BUSY && runtime->waiting == 0);
    CN_CHECK(mem_grant_shrink_request(runtime, big) == 0);
    // A statement head whose last entry went to a background task fails the same way and drops its requests.
    mem_account_close(runtime, accounts[--opened]);
    struct mem_admission head = {0};
    mem_account task = 0;
    CN_CHECK(mem_admit(runtime, 13, 13, 0, &head, &account) == CN_WAIT && mem_grant_shrink_request(runtime, big) == 13);
    CN_CHECK(mem_admit(runtime, 1, 1, MEM_ADMIT_BACKGROUND, &queue, &task) == CN_OK);
    // A newcomer behind the head does not queue for an entry.
    struct mem_admission tail = {0};
    CN_CHECK(mem_admit(runtime, 2, 2, 0, &tail, &account) == CN_ERR_BUSY && !tail.queued && head.next == nullptr);
    CN_CHECK(mem_admit(runtime, 13, 13, 0, &head, &account) == CN_ERR_BUSY && !head.queued);
    CN_CHECK(runtime->waiting == 0 && runtime->shrink_outstanding == 0 && mem_grant_shrink_request(runtime, big) == 0);
    mem_account_close(runtime, task);
    mem_test_put_all(runtime, big, held, &held_count);
    while (opened > 0) mem_account_close(runtime, accounts[--opened]);
    mem_account_close(runtime, big);
    CN_CHECK(runtime->waiting == 0 && mem_test_invariants(runtime));
    mem_runtime_deinit(runtime);
}

CN_TEST(u_mem_grant_shrink)
{
    mem_runtime *runtime = mem_test_runtime(80);
    CN_CHECK(runtime != nullptr && mem_grant_grow(runtime, MEM_ACC_CACHE, 4));
    mem_slab frames[16];
    uint32_t frame_count = 0;
    while (frame_count < 16 && mem_slab_get(runtime, MEM_ACC_CACHE, &frames[frame_count]) == CN_OK) frame_count++;
    CN_CHECK(frame_count == runtime->cache_floor + 4 && frame_count > 2);
    uint32_t available = mem_admit_preview(runtime, 1, UINT32_MAX);
    mem_account filler = mem_test_admit_now(runtime, available, available, 0);
    CN_CHECK(filler != 0);

    // The cache is asked for what is above its floor, never for more.
    struct mem_admission queue = {0};
    mem_account account = 0;
    CN_CHECK(mem_admit(runtime, 5, 5, 0, &queue, &account) == CN_WAIT);
    CN_CHECK(mem_grant_shrink_request(runtime, MEM_ACC_CACHE) == 4);
    CN_CHECK(mem_grant_shrink_request(runtime, filler) == 0);
    for (uint32_t i = 0; i < 4; i++) {
        mem_slab_put(runtime, MEM_ACC_CACHE, frames[--frame_count]);
        CN_CHECK(mem_admit(runtime, 5, 5, 0, &queue, &account) == CN_WAIT);
    }
    CN_CHECK(mem_test_granted(runtime, MEM_ACC_CACHE) == runtime->cache_floor);
    CN_CHECK(mem_grant_shrink_request(runtime, MEM_ACC_CACHE) == 0);
    mem_account_close(runtime, filler);
    CN_CHECK(mem_admit(runtime, 5, 5, 0, &queue, &account) == CN_OK);
    mem_test_put_all(runtime, MEM_ACC_CACHE, frames, &frame_count);
    mem_account_close(runtime, account);
    CN_CHECK(mem_test_invariants(runtime));
    mem_runtime_deinit(runtime);
}

/* Beside one statement at the minimum arena, growth of several slabs at once is refused, and slab by slab it reaches
 * the parked floor. */
CN_TEST(u_mem_grant_fill)
{
    mem_runtime *runtime = mem_test_runtime(0);
    CN_CHECK(runtime != nullptr);
    mem_account account = mem_test_admit_now(runtime, MEM_STATEMENT_MIN_SLABS, MEM_STATEMENT_MIN_SLABS, 0);
    CN_CHECK(account != 0);
    const uint32_t target = MEM_STATEMENT_MIN_SLABS + MEM_PARKED_FLOOR_SLABS;
    CN_CHECK(!mem_grant_grow(runtime, account, MEM_PARKED_FLOOR_SLABS));
    mem_grant_fill(runtime, account, target);
    CN_CHECK(mem_test_granted(runtime, account) == target);
    mem_grant_fill(runtime, account, 1);
    CN_CHECK(mem_test_granted(runtime, account) == target);
    mem_grant_fill(runtime, account, UINT32_MAX);
    CN_CHECK(mem_test_free(runtime) == MEM_BACKGROUND_MIN_SLABS + MEM_TXN_SLABS);
    mem_account_close(runtime, account);
    CN_CHECK(mem_test_invariants(runtime));
    mem_runtime_deinit(runtime);
}

/* A holder gives back unused growth, never a used slab and never below its min, and the admission queue wakes. */
CN_TEST(u_mem_grant_give_back)
{
    mem_runtime *runtime = mem_test_runtime(80);
    CN_CHECK(runtime != nullptr);
    mem_account scratch = 0;
    mem_slab held[128];
    uint32_t count = 0;
    CN_CHECK(mem_account_open(runtime, 2, 2, &scratch) == CN_OK && mem_grant_grow(runtime, scratch, 3));
    while (count < 3 && mem_slab_get(runtime, scratch, &held[count]) == CN_OK) count++;
    CN_CHECK(count == 3 && mem_grant_shrink(runtime, scratch, 10) == 2 && mem_test_granted(runtime, scratch) == 3);
    mem_slab_put(runtime, scratch, held[--count]);
    CN_CHECK(mem_grant_shrink(runtime, scratch, 10) == 1 && mem_test_granted(runtime, scratch) == 2);
    mem_test_put_all(runtime, scratch, held, &count);
    CN_CHECK(mem_grant_shrink(runtime, scratch, 10) == 0 && mem_test_granted(runtime, scratch) == 2);
    mem_account_close(runtime, scratch);

    // Growth given back while an admission waits serves that admission.
    CN_CHECK(mem_account_open(runtime, 0, 0, &scratch) == CN_OK && mem_grant_grow(runtime, scratch, 3));
    uint32_t available = mem_admit_preview(runtime, 1, UINT32_MAX);
    mem_account filler = mem_test_admit_now(runtime, 1, available, 0);
    CN_CHECK(filler != 0 && available <= 128);
    while (count < available && mem_slab_get(runtime, filler, &held[count]) == CN_OK) count++;
    CN_CHECK(count == available);
    struct mem_admission queue = {0};
    mem_account account = 0;
    CN_CHECK(mem_admit(runtime, 3, 3, 0, &queue, &account) == CN_WAIT);
    uint32_t word = atomic_load(&runtime->admission_word);
    CN_CHECK(mem_grant_shrink(runtime, scratch, 3) == 3 && atomic_load(&runtime->admission_word) != word);
    CN_CHECK(mem_admit(runtime, 3, 3, 0, &queue, &account) == CN_OK);
    mem_account_close(runtime, scratch);
    mem_test_put_all(runtime, filler, held, &count);
    mem_account_close(runtime, account);
    mem_account_close(runtime, filler);
    CN_CHECK(mem_test_invariants(runtime));
    mem_runtime_deinit(runtime);
}

struct mem_test_put_one {
    mem_runtime *runtime;
    mem_account account;
    mem_slab slab;
};

static void mem_test_put_thread(void *arg)
{
    const struct mem_test_put_one *put = arg;
    mem_slab_put(put->runtime, put->account, put->slab);
}

CN_TEST(u_mem_account_retire)
{
    mem_runtime *runtime = mem_test_runtime(80);
    CN_CHECK(runtime != nullptr);
    uint32_t free_at_start = mem_test_free(runtime);
    mem_account result = 0;
    mem_slab held[128];
    uint32_t count = 0;
    // The unused grant comes back at once, each put returns its share, and the last put closes the account.
    CN_CHECK(mem_account_open(runtime, 2, 2, &result) == CN_OK && mem_grant_grow(runtime, result, 3));
    while (count < 3 && mem_slab_get(runtime, result, &held[count]) == CN_OK) count++;
    CN_CHECK(count == 3);
    mem_account_retire(runtime, result);
    CN_CHECK(mem_test_granted(runtime, result) == 3 && mem_test_free(runtime) == free_at_start - 3);
    CN_CHECK(!mem_grant_grow(runtime, result, 1) && mem_test_invariants(runtime));
    mem_slab_put(runtime, result, held[--count]);
    CN_CHECK(mem_test_granted(runtime, result) == 2 && runtime->accounts[result].state != MEM_ACCOUNT_CLOSED);
    mem_test_put_all(runtime, result, held, &count);
    CN_CHECK(runtime->accounts[result].state == MEM_ACCOUNT_CLOSED && mem_test_free(runtime) == free_at_start);
    // The reclaim of a put that lost the race to the closing put finds the account closed and does nothing.
    mem_grant_reclaim(runtime, result);
    CN_CHECK(runtime->accounts[result].state == MEM_ACCOUNT_CLOSED && mem_test_invariants(runtime));

    // An account retired with nothing out closes at once.
    CN_CHECK(mem_account_open(runtime, 2, 2, &result) == CN_OK);
    mem_account_retire(runtime, result);
    CN_CHECK(runtime->accounts[result].state == MEM_ACCOUNT_CLOSED && mem_test_free(runtime) == free_at_start);

    // The last two slabs, put from two threads at once, close the account exactly once.
    for (uint32_t round = 0; round < 200; round++) {
        CN_CHECK(mem_account_open(runtime, 2, 2, &result) == CN_OK);
        struct mem_test_put_one puts[2] = {{runtime, result, {0}}, {runtime, result, {0}}};
        CN_CHECK(mem_slab_get(runtime, result, &puts[0].slab) == CN_OK);
        CN_CHECK(mem_slab_get(runtime, result, &puts[1].slab) == CN_OK);
        mem_account_retire(runtime, result);
        CN_CHECK(os_thread_start(1, mem_test_put_thread, &puts[0], MEM_STACK_BYTES) == CN_OK);
        CN_CHECK(os_thread_start(2, mem_test_put_thread, &puts[1], MEM_STACK_BYTES) == CN_OK);
        os_thread_join(1);
        os_thread_join(2);
        CN_CHECK(runtime->accounts[result].state == MEM_ACCOUNT_CLOSED && mem_test_free(runtime) == free_at_start);
        CN_CHECK(mem_test_invariants(runtime));
    }

    // The last put of a retired account serves a waiting admission.
    uint32_t available = mem_admit_preview(runtime, 1, UINT32_MAX);
    mem_account holder = mem_test_admit_now(runtime, 1, available, 0);
    CN_CHECK(holder != 0 && available <= 128);
    while (count < available && mem_slab_get(runtime, holder, &held[count]) == CN_OK) count++;
    CN_CHECK(count == available);
    struct mem_admission queue = {0};
    mem_account account = 0;
    CN_CHECK(mem_admit(runtime, 3, 3, 0, &queue, &account) == CN_WAIT);
    mem_account_retire(runtime, holder);
    uint32_t word = atomic_load(&runtime->admission_word);
    mem_test_put_all(runtime, holder, held, &count);
    CN_CHECK(atomic_load(&runtime->admission_word) != word);
    CN_CHECK(mem_admit(runtime, 3, 3, 0, &queue, &account) == CN_OK);
    mem_account_close(runtime, account);
    CN_CHECK(runtime->accounts[holder].state == MEM_ACCOUNT_CLOSED && mem_test_invariants(runtime));

    // Only the host gives a retired grant back, so an admission that nothing else can serve fails at once instead of
    // waiting.
    holder = mem_test_admit_now(runtime, 1, available, 0);
    while (count < available && mem_slab_get(runtime, holder, &held[count]) == CN_OK) count++;
    CN_CHECK(holder != 0 && count == available);
    mem_account_retire(runtime, holder);
    CN_CHECK(mem_admit(runtime, 3, 3, 0, &queue, &account) == CN_ERR_MEMORY_LIMIT && !queue.queued);
    // A head that leaves clears the requests it made, but never the request of a retired account: each put still
    // returns its slab.
    while (count > 2) mem_slab_put(runtime, holder, held[--count]);
    mem_account other = mem_test_admit_now(runtime, 1, available, 0);
    mem_slab other_held[128];
    uint32_t other_count = 0;
    while (other_count < 128 && mem_slab_get(runtime, other, &other_held[other_count]) == CN_OK) other_count++;
    CN_CHECK(other != 0 && mem_admit(runtime, 3, 3, 0, &queue, &account) == CN_WAIT);
    mem_admit_cancel(runtime, &queue);
    mem_slab_put(runtime, holder, held[--count]);
    CN_CHECK(mem_test_granted(runtime, holder) == 1 && !mem_grant_grow(runtime, holder, 1));
    mem_test_put_all(runtime, holder, held, &count);
    mem_test_put_all(runtime, other, other_held, &other_count);
    mem_account_close(runtime, other);
    CN_CHECK(runtime->accounts[holder].state == MEM_ACCOUNT_CLOSED && mem_test_invariants(runtime));
    mem_runtime_deinit(runtime);
}

/* A parked statement keeps what it uses and the slabs to close with, below its min; a second admission brings the rest
 * of its grant back. */
CN_TEST(u_mem_park)
{
    enum : uint32_t { USED = 5 };
    mem_runtime *runtime = mem_test_runtime(16);
    CN_CHECK(runtime != nullptr);
    const uint32_t available = mem_admit_preview(runtime, 1, UINT32_MAX);
    CN_CHECK(available > USED + MEM_PARKED_SLABS);
    mem_account holder = mem_test_admit_now(runtime, available, available, 0);
    CN_CHECK(holder != 0);
    mem_slab held[USED];
    uint32_t count = 0;
    while (count < USED && mem_slab_get(runtime, holder, &held[count]) == CN_OK) count++;
    CN_CHECK(count == USED);
    struct mem_admission queue = {0};
    mem_account account = 0;
    CN_CHECK(mem_admit(runtime, 1, 1, 0, &queue, &account) == CN_WAIT);
    CN_CHECK(mem_grant_shrink_request(runtime, holder) == 0); // its min is its grant
    const uint32_t word = queue.value, given = mem_grant_park(runtime, holder, MEM_PARKED_SLABS);
    CN_CHECK(given == available - USED - MEM_PARKED_SLABS && atomic_load(queue.word) != word);
    CN_CHECK(mem_test_granted(runtime, holder) == USED + MEM_PARKED_SLABS && mem_test_invariants(runtime));
    CN_CHECK(mem_admit(runtime, 1, 1, 0, &queue, &account) == CN_OK);
    CN_CHECK(mem_grant_park(runtime, holder, MEM_PARKED_SLABS) == 0);
    mem_account back = 0;
    CN_CHECK(mem_admit(runtime, given, given, 0, &queue, &back) == CN_WAIT);
    mem_account_close(runtime, account);
    CN_CHECK(mem_admit(runtime, given, given, 0, &queue, &back) == CN_OK);
    mem_grant_join(runtime, holder, back);
    CN_CHECK(mem_test_granted(runtime, holder) == available && mem_test_invariants(runtime));

    // Two parked statements: the first in the queue needs what the other keeps, so the other is served behind it.
    CN_CHECK(mem_grant_park(runtime, holder, MEM_PARKED_SLABS) == given);
    mem_account other = mem_test_admit_now(runtime, given, given, 0);
    CN_CHECK(other != 0 && mem_grant_park(runtime, other, MEM_PARKED_SLABS) == given - MEM_PARKED_SLABS);
    struct mem_admission behind = {0};
    CN_CHECK(mem_admit(runtime, given, given, MEM_ADMIT_RESUME, &queue, &back) == CN_WAIT);
    CN_CHECK(mem_admit(runtime, 1, 1, 0, &behind, &account) == CN_WAIT);
    mem_admit_cancel(runtime, &behind);
    const uint32_t rest = given - MEM_PARKED_SLABS;
    CN_CHECK(mem_admit(runtime, rest, rest, MEM_ADMIT_RESUME, &behind, &account) == CN_OK);
    mem_grant_join(runtime, other, account);
    CN_CHECK(mem_test_granted(runtime, other) == given && mem_test_invariants(runtime));
    CN_CHECK(mem_admit(runtime, given, given, MEM_ADMIT_RESUME, &queue, &back) == CN_WAIT);
    mem_account_close(runtime, other);
    CN_CHECK(mem_admit(runtime, given, given, MEM_ADMIT_RESUME, &queue, &back) == CN_OK);
    mem_grant_join(runtime, holder, back);
    CN_CHECK(mem_grant_park(runtime, holder, 0) == given + MEM_PARKED_SLABS);
    CN_CHECK(mem_test_granted(runtime, holder) == USED && mem_test_invariants(runtime));
    mem_test_put_all(runtime, holder, held, &count);
    mem_account_close(runtime, holder);
    CN_CHECK(mem_test_free(runtime) >= available && mem_test_invariants(runtime));
    mem_runtime_deinit(runtime);
}

/* An admission is blocked when its own owner's accounts hold what it lacks, and not when another's do, nor behind the
 * head of the queue. */
CN_TEST(u_mem_admit_blocked)
{
    static const char own = 0, other = 0;
    mem_runtime *runtime = mem_test_runtime(16);
    CN_CHECK(runtime != nullptr);
    const uint32_t available = mem_admit_preview(runtime, 1, UINT32_MAX);
    CN_CHECK(available > 8);
    mem_account idle = mem_test_admit_now(runtime, available - 2, available - 2, 0);
    mem_account running = mem_test_admit_now(runtime, 1, 1, 0);
    CN_CHECK(idle != 0 && running != 0);
    mem_account_owner(runtime, idle, &own);
    mem_account_owner(runtime, running, &other);
    struct mem_admission queue = {0}, behind = {0};
    mem_account account = 0;
    CN_CHECK(mem_admit(runtime, 3, 3, 0, &queue, &account) == CN_WAIT);
    CN_CHECK(mem_admit(runtime, 3, 3, 0, &behind, &account) == CN_WAIT);
    CN_CHECK(mem_admit_blocked(runtime, &queue, 3, &own) && !mem_admit_blocked(runtime, &queue, 3, &other));
    CN_CHECK(!mem_admit_blocked(runtime, &behind, 3, &own));
    // The running statement's slab is enough for two.
    CN_CHECK(!mem_admit_blocked(runtime, &queue, 2, &own));
    mem_account_close(runtime, idle);
    CN_CHECK(!mem_admit_blocked(runtime, &queue, 3, &own));
    mem_admit_cancel(runtime, &behind);
    mem_admit_cancel(runtime, &queue);
    mem_account_close(runtime, running);
    CN_CHECK(mem_test_free(runtime) >= available && mem_test_invariants(runtime));
    mem_runtime_deinit(runtime);
}

/* Each open database holds its share of the commit and checkpoint reserves. The share of the first is in the floors,
 * and each later one is taken all or nothing and given back when the database closes. */
CN_TEST(u_mem_reserve_db)
{
    // The minimum arena holds the share of one database and not a second.
    mem_runtime *runtime = mem_test_runtime(0);
    CN_CHECK(runtime != nullptr);
    uint32_t free_slabs = mem_test_free(runtime);
    CN_CHECK(mem_reserve_db_add(runtime) == CN_OK && mem_test_free(runtime) == free_slabs);
    CN_CHECK(mem_reserve_db_add(runtime) == CN_ERR_MEMORY_LIMIT);
    CN_CHECK(mem_test_granted(runtime, MEM_ACC_RES_COMMIT) == MEM_DB_RES_COMMIT_SLABS &&
             mem_test_granted(runtime, MEM_ACC_RES_CKPT) == MEM_DB_RES_CKPT_SLABS &&
             mem_test_granted(runtime, MEM_ACC_RES_SYSTXN) == MEM_DB_RES_SYSTXN_SLABS);
    mem_reserve_db_remove(runtime);
    CN_CHECK(mem_test_free(runtime) == free_slabs && mem_test_invariants(runtime));
    mem_runtime_deinit(runtime);

    // With room, two databases hold two shares, and each slab of them can be taken.
    runtime = mem_test_runtime(20);
    CN_CHECK(runtime != nullptr);
    free_slabs = mem_test_free(runtime);
    CN_CHECK(mem_reserve_db_add(runtime) == CN_OK && mem_reserve_db_add(runtime) == CN_OK);
    // Each database has its own system transaction slab, so two databases can intern at once.
    enum : uint32_t {
        COMMIT = 2 * MEM_DB_RES_COMMIT_SLABS,
        CKPT = COMMIT + 2 * MEM_DB_RES_CKPT_SLABS,
        ALL = CKPT + 2 * MEM_DB_RES_SYSTXN_SLABS,
    };
    mem_slab slabs[ALL], extra = {0};
    uint32_t got = 0;
    while (got < ALL && mem_slab_get(runtime,
                                     got < COMMIT ? MEM_ACC_RES_COMMIT
                                     : got < CKPT ? MEM_ACC_RES_CKPT
                                                  : MEM_ACC_RES_SYSTXN,
                                     &slabs[got]) == CN_OK)
        got++;
    CN_CHECK(got == ALL && mem_slab_get(runtime, MEM_ACC_RES_CKPT, &extra) == CN_ERR_NO_GRANT &&
             mem_slab_get(runtime, MEM_ACC_RES_SYSTXN, &extra) == CN_ERR_NO_GRANT);
    while (got > 0) {
        got--;
        mem_slab_put(runtime,
                     got < COMMIT ? MEM_ACC_RES_COMMIT
                     : got < CKPT ? MEM_ACC_RES_CKPT
                                  : MEM_ACC_RES_SYSTXN,
                     slabs[got]);
    }
    mem_reserve_db_remove(runtime);
    CN_CHECK(mem_test_free(runtime) == free_slabs);

    // No second share is taken while an admission waits.
    uint32_t available = mem_admit_preview(runtime, 1, UINT32_MAX);
    struct mem_admission filler_queue = {0}, queue = {0};
    mem_account filler = 0, waiter = 0;
    CN_CHECK(mem_admit(runtime, available, available, 0, &filler_queue, &filler) == CN_OK);
    CN_CHECK(mem_admit(runtime, 1, 1, 0, &queue, &waiter) == CN_WAIT);
    CN_CHECK(mem_reserve_db_add(runtime) == CN_ERR_NO_GRANT);
    mem_admit_cancel(runtime, &queue);
    mem_account_close(runtime, filler);
    CN_CHECK(mem_reserve_db_add(runtime) == CN_OK);
    mem_reserve_db_remove(runtime);
    mem_reserve_db_remove(runtime);
    CN_CHECK(mem_test_free(runtime) == free_slabs && mem_test_invariants(runtime));
    mem_runtime_deinit(runtime);
}

static uint64_t mem_test_share_db_bytes(uint32_t, uint32_t, uint32_t, void *)
{
    return 3ull * MEM_SLAB_BYTES;
}

static uint64_t mem_test_share_fixed_bytes(uint32_t arena_slabs, uint32_t n_workers, uint32_t statements_max, void *ctx)
{
    return mem_test_fixed_bytes(arena_slabs, n_workers, statements_max, ctx) +
           mem_test_share_db_bytes(arena_slabs, n_workers, statements_max, ctx);
}

static const struct mem_terms mem_test_share_terms = {.fixed_bytes = mem_test_share_fixed_bytes,
                                                      .db_fixed_bytes = mem_test_share_db_bytes};

static mem_runtime *mem_test_share_runtime(uint32_t extra_slabs)
{
    mem_runtime *runtime = nullptr;
    struct base_error err;
    uint64_t limit = mem_test_min_limit(&mem_test_share_terms, 1) + (uint64_t)extra_slabs * MEM_SLAB_BYTES;
    if (mem_runtime_init(limit, 1, MEM_SCOPE_ENGINE, &mem_test_share_terms, &runtime, &err) != CN_OK) return nullptr;
    return runtime;
}

/* Each database after the first takes its share of MEM_ACC_FIXED with its reserves, and gives it all back. */
CN_TEST(u_mem_db_fixed_share)
{
    enum : uint32_t { SHARE = MEM_DB_RES_COMMIT_SLABS + MEM_DB_RES_CKPT_SLABS + MEM_DB_RES_SYSTXN_SLABS + 3 };
    mem_runtime *runtime = mem_test_share_runtime(20);
    CN_CHECK(runtime != nullptr);
    if (runtime == nullptr) return;
    uint32_t free_slabs = mem_test_free(runtime);
    uint32_t fixed = mem_test_granted(runtime, MEM_ACC_FIXED);
    CN_CHECK(mem_reserve_db_add(runtime) == CN_OK && mem_test_free(runtime) == free_slabs);
    CN_CHECK(mem_reserve_db_add(runtime) == CN_OK && mem_test_free(runtime) == free_slabs - SHARE);
    CN_CHECK(mem_test_granted(runtime, MEM_ACC_FIXED) == fixed + 3);
    mem_reserve_db_remove(runtime);
    CN_CHECK(mem_test_free(runtime) == free_slabs && mem_test_granted(runtime, MEM_ACC_FIXED) == fixed);
    CN_CHECK(mem_test_invariants(runtime));
    mem_runtime_deinit(runtime);

    // Fewer free slabs than the share: the second database is refused, and nothing that it would take changes.
    runtime = mem_test_share_runtime(20);
    CN_CHECK(runtime != nullptr);
    if (runtime == nullptr) return;
    free_slabs = mem_test_free(runtime);
    mem_account filler = 0;
    CN_CHECK(mem_account_open(runtime, 1, UINT32_MAX, &filler) == CN_OK);
    CN_CHECK(mem_reserve_db_add(runtime) == CN_OK);
    uint32_t left = mem_test_free(runtime);
    fixed = mem_test_granted(runtime, MEM_ACC_FIXED);
    CN_CHECK(mem_reserve_db_add(runtime) == CN_ERR_MEMORY_LIMIT);
    CN_CHECK(mem_test_free(runtime) == left && mem_test_granted(runtime, MEM_ACC_FIXED) == fixed);
    mem_account_close(runtime, filler);
    CN_CHECK(mem_reserve_db_add(runtime) == CN_OK && mem_test_free(runtime) == free_slabs - SHARE);
    mem_reserve_db_remove(runtime);
    mem_reserve_db_remove(runtime);
    CN_CHECK(mem_test_free(runtime) == free_slabs && mem_test_invariants(runtime));
    mem_runtime_deinit(runtime);
}

/* With every slab that a statement may take admitted and a statement queued, a transaction account still comes at once
 * from the transaction floor. A second one waits like a statement and takes the floor once the first gives it back. */
CN_TEST(u_mem_txn_floor)
{
    mem_runtime *runtime = mem_test_runtime(0);
    CN_CHECK(runtime != nullptr);
    if (runtime == nullptr) return;
    uint32_t available = mem_admit_preview(runtime, 1, UINT32_MAX);
    mem_account filler = mem_test_admit_now(runtime, available, available, 0);
    mem_account open = 0, first = 0, second = 0, refused = 0;
    CN_CHECK(filler != 0 && mem_account_open(runtime, 1, 1, &open) == CN_ERR_MEMORY_LIMIT);
    struct mem_admission statement_queue = {0}, first_queue = {0}, second_queue = {0}, bad_queue = {0};
    mem_account statement = 0;
    CN_CHECK(mem_admit(runtime, 1, 1, 0, &statement_queue, &statement) == CN_WAIT);
    CN_CHECK(mem_admit(runtime, 1, 1, MEM_ADMIT_TXN | MEM_ADMIT_BACKGROUND, &bad_queue, &refused) == CN_ERR_ARGUMENT);
    CN_CHECK(mem_admit(runtime, 1, MEM_TXN_SLABS + 1, MEM_ADMIT_TXN, &bad_queue, &refused) == CN_ERR_ARGUMENT);
    CN_CHECK(mem_admit(runtime, 2, MEM_TXN_SLABS, MEM_ADMIT_TXN, &first_queue, &first) == CN_OK);
    CN_CHECK(!first_queue.queued && mem_test_granted(runtime, first) == MEM_TXN_SLABS);
    CN_CHECK(runtime->txn_granted == MEM_TXN_SLABS && !mem_grant_grow(runtime, first, 1));
    CN_CHECK(mem_admit(runtime, 1, 1, MEM_ADMIT_TXN, &second_queue, &second) == CN_WAIT && second_queue.queued);
    mem_account_close(runtime, first);
    CN_CHECK(atomic_load_explicit(second_queue.word, memory_order_acquire) != second_queue.value);
    CN_CHECK(mem_admit(runtime, 1, 1, MEM_ADMIT_TXN, &second_queue, &second) == CN_OK && !second_queue.queued);
    CN_CHECK(runtime->txn_granted == 1 && mem_test_invariants(runtime));
    mem_account_close(runtime, second);
    mem_admit_cancel(runtime, &statement_queue);
    mem_account_close(runtime, filler);
    CN_CHECK(mem_test_invariants(runtime));
    mem_runtime_deinit(runtime);
}
