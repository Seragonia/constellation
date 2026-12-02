/* Random sequences over the invariants: one thread checking after every step, then threads admitting, parking,
 * cancelling, shrinking and releasing at once. */
#include "mem_test.h"

enum { MEM_TEST_HOLDERS = 6, MEM_TEST_HELD_MAX = 64, MEM_TEST_STEPS = 4000, MEM_TEST_ROUNDS = 2000 };

struct mem_test_holder {
    struct mem_admission queue;
    mem_account account;
    uint32_t min_slabs, want_slabs, flags;
    bool waiting;
    uint32_t held_count;
    mem_slab held[MEM_TEST_HELD_MAX];
};

static bool mem_test_holder_admit(mem_runtime *runtime, struct mem_test_holder *holder)
{
    cn_status status =
        mem_admit(runtime, holder->min_slabs, holder->want_slabs, holder->flags, &holder->queue, &holder->account);
    holder->waiting = status == CN_WAIT;
    return status == CN_OK || status == CN_WAIT || status == CN_ERR_MEMORY_LIMIT;
}

static void mem_test_holder_close(mem_runtime *runtime, struct mem_test_holder *holder)
{
    mem_test_put_all(runtime, holder->account, holder->held, &holder->held_count);
    mem_account_close(runtime, holder->account);
    holder->account = 0;
}

static void mem_test_bound_steps(int *failed)
{
    mem_runtime *runtime = mem_test_runtime(5);
    CN_CHECK(runtime != nullptr);
    struct mem_test_holder holders[MEM_TEST_HOLDERS] = {0};
    uint64_t seed = 0x9E3779B97F4A7C15u;
    uint32_t waits = 0;
    for (uint32_t step = 0; step < MEM_TEST_STEPS; step++) {
        struct mem_test_holder *holder = &holders[mem_test_next(&seed) % MEM_TEST_HOLDERS];
        uint32_t action = mem_test_next(&seed) % 8;
        if (holder->waiting && action == 7) {
            mem_admit_cancel(runtime, &holder->queue);
            holder->waiting = false;
        } else if (holder->waiting) {
            CN_CHECK(mem_test_holder_admit(runtime, holder));
        } else if (holder->account == 0) {
            holder->flags = action == 0 ? MEM_ADMIT_BACKGROUND : 0;
            holder->min_slabs = 1 + mem_test_next(&seed) % (action == 0 ? MEM_BACKGROUND_MIN_SLABS : 13);
            holder->want_slabs = holder->min_slabs + mem_test_next(&seed) % 20;
            CN_CHECK(mem_test_holder_admit(runtime, holder));
            waits += holder->waiting;
        } else if (holder->held_count != 0 &&
                   (action == 4 || action == 5 || mem_grant_shrink_request(runtime, holder->account) != 0)) {
            // A holder asked to shrink gives back at its next boundary.
            mem_slab_put(runtime, holder->account, holder->held[--holder->held_count]);
        } else if (action < 4 && holder->held_count < MEM_TEST_HELD_MAX) {
            if (mem_slab_get(runtime, holder->account, &holder->held[holder->held_count]) == CN_OK)
                holder->held_count++;
        } else if (action == 6) {
            (void)mem_grant_grow(runtime, holder->account, 1 + mem_test_next(&seed) % 4);
        } else {
            mem_test_holder_close(runtime, holder);
        }
        CN_CHECK(mem_test_invariants(runtime));
    }
    CN_CHECK(waits > 10);
    // Closing every holder serves every waiter in turn.
    for (uint32_t round = 0; round < MEM_TEST_HOLDERS + 1; round++) {
        for (uint32_t i = 0; i < MEM_TEST_HOLDERS; i++) {
            if (holders[i].waiting) CN_CHECK(mem_test_holder_admit(runtime, &holders[i]));
            if (!holders[i].waiting && holders[i].account != 0) mem_test_holder_close(runtime, &holders[i]);
        }
    }
    for (uint32_t i = 0; i < MEM_TEST_HOLDERS; i++) CN_CHECK(!holders[i].waiting && holders[i].account == 0);
    CN_CHECK(runtime->shrink_outstanding == 0 && mem_test_free(runtime) == runtime->admit_ceiling);
    CN_CHECK(mem_test_invariants(runtime));
    mem_runtime_deinit(runtime);
}

struct mem_test_shared {
    mem_runtime *runtime;
    _Atomic uint32_t stop, served, cancels, waits, stalls, doubles, bad;
};

static void mem_test_count(_Atomic uint32_t *counter)
{
    atomic_fetch_add_explicit(counter, 1, memory_order_relaxed);
}

/* Puts the top slab back after checking that no other holder wrote over its stamp. */
static void mem_test_put_top(struct mem_test_shared *shared, mem_account account, mem_slab *held, uint32_t *count)
{
    mem_slab *top = &held[--*count];
    if (*(volatile uintptr_t *)top->ptr != (uintptr_t)top) mem_test_count(&shared->doubles);
    mem_slab_put(shared->runtime, account, *top);
}

/* Waits for an admission like the scheduler: parks on the word and calls again, or gives up now and then, always on
 * the worker's first wait. Returns the last status, CN_WAIT when it gave up. */
static cn_status mem_test_wait(struct mem_test_shared *shared, struct mem_test_holder *holder, uint64_t *seed,
                               bool *first_wait)
{
    for (;;) {
        cn_status status = mem_admit(shared->runtime, holder->min_slabs, holder->want_slabs, holder->flags,
                                     &holder->queue, &holder->account);
        if (status != CN_WAIT) return status;
        if (*first_wait || mem_test_next(seed) % 50 == 0) {
            *first_wait = false;
            mem_admit_cancel(shared->runtime, &holder->queue);
            mem_test_count(&shared->cancels);
            return CN_WAIT;
        }
        mem_test_count(&shared->waits);
        uint32_t value = holder->queue.value;
        uint64_t start = os_now_monotonic_ns();
        os_park(holder->queue.word, value, 3000);
        // Three seconds with no change to the word is a lost wake-up.
        if (atomic_load_explicit(holder->queue.word, memory_order_acquire) == value &&
            os_now_monotonic_ns() - start > 2500000000ull)
            mem_test_count(&shared->stalls);
    }
}

static void mem_test_worker(void *arg)
{
    struct mem_test_shared *shared = arg;
    uint64_t seed = 0x9E3779B97F4A7C15ull ^ (uint64_t)(uintptr_t)&seed;
    struct mem_test_holder holder = {0};
    bool first_wait = true;
    for (uint32_t round = 0; round < MEM_TEST_ROUNDS; round++) {
        bool background = mem_test_next(&seed) % 6 == 0;
        holder.flags = background ? MEM_ADMIT_BACKGROUND : 0;
        holder.min_slabs = background ? MEM_BACKGROUND_MIN_SLABS : 1 + mem_test_next(&seed) % 13;
        holder.want_slabs = holder.min_slabs + mem_test_next(&seed) % 10;
        cn_status status = mem_test_wait(shared, &holder, &seed, &first_wait);
        if (status == CN_WAIT || status == CN_ERR_MEMORY_LIMIT) continue;
        if (status != CN_OK || holder.queue.queued) {
            mem_test_count(&shared->bad);
            continue;
        }
        mem_test_count(&shared->served);
        uint32_t steps = 5 + mem_test_next(&seed) % 40;
        for (uint32_t step = 0; step < steps; step++) {
            // A morsel boundary: give back what is asked.
            for (uint32_t asked = mem_grant_shrink_request(shared->runtime, holder.account);
                 asked != 0 && holder.held_count != 0; asked--)
                mem_test_put_top(shared, holder.account, holder.held, &holder.held_count);
            uint32_t action = mem_test_next(&seed) % 6;
            if (action < 3 && holder.held_count < MEM_TEST_HELD_MAX) {
                mem_slab *slab = &holder.held[holder.held_count];
                if (mem_slab_get(shared->runtime, holder.account, slab) != CN_OK) continue;
                *(uintptr_t *)slab->ptr = (uintptr_t)slab;
                holder.held_count++;
            } else if (action == 3 && holder.held_count != 0) {
                mem_test_put_top(shared, holder.account, holder.held, &holder.held_count);
            } else if (action == 4) {
                (void)mem_grant_grow(shared->runtime, holder.account, 1 + mem_test_next(&seed) % 3);
            }
        }
        while (holder.held_count != 0) mem_test_put_top(shared, holder.account, holder.held, &holder.held_count);
        mem_account_close(shared->runtime, holder.account);
    }
}

/* The cache and the plan cache grow and give back when asked, like the buffer pool. */
static void mem_test_caches(void *arg)
{
    struct mem_test_shared *shared = arg;
    uint64_t seed = 12345;
    mem_slab held[MEM_TEST_HELD_MAX];
    mem_account owner[MEM_TEST_HELD_MAX];
    uint32_t held_count = 0;
    while (!atomic_load_explicit(&shared->stop, memory_order_acquire)) {
        uint32_t action = mem_test_next(&seed) % 5;
        mem_account account = action % 2 == 0 ? MEM_ACC_CACHE : MEM_ACC_PLANCACHE;
        bool asked = mem_grant_shrink_request(shared->runtime, MEM_ACC_CACHE) != 0 ||
                     mem_grant_shrink_request(shared->runtime, MEM_ACC_PLANCACHE) != 0;
        if ((asked || action == 4) && held_count != 0) {
            held_count--;
            mem_slab_put(shared->runtime, owner[held_count], held[held_count]);
        } else if (action < 2 && held_count < MEM_TEST_HELD_MAX) {
            if (mem_slab_get(shared->runtime, account, &held[held_count]) == CN_OK) owner[held_count++] = account;
        } else {
            (void)mem_grant_grow(shared->runtime, account, 1);
        }
    }
    while (held_count != 0) {
        held_count--;
        mem_slab_put(shared->runtime, owner[held_count], held[held_count]);
    }
}

/* Reads the totals under the budget lock while everything runs. */
static void mem_test_checker(void *arg)
{
    struct mem_test_shared *shared = arg;
    while (!atomic_load_explicit(&shared->stop, memory_order_acquire)) {
        os_mutex_lock(&shared->runtime->budget_lock);
        uint64_t granted = 0, admitted = 0, wanted = 0;
        for (uint32_t id = 0; id < shared->runtime->account_high; id++) {
            struct mem_account_entry *entry = &shared->runtime->accounts[id];
            if (entry->state == MEM_ACCOUNT_CLOSED) continue;
            uint64_t word = atomic_load_explicit(&entry->grant_used, memory_order_seq_cst);
            granted += mem_word_granted(word);
            admitted += entry->state == MEM_ACCOUNT_ADMITTED || entry->state == MEM_ACCOUNT_BACKGROUND ||
                                entry->state == MEM_ACCOUNT_TXN
                            ? mem_word_granted(word)
                            : 0;
            wanted += atomic_load_explicit(&entry->shrink_wanted, memory_order_relaxed);
            if (mem_word_used(word) > mem_word_granted(word)) mem_test_count(&shared->bad);
        }
        if (granted != shared->runtime->granted_total || granted > shared->runtime->slab_count ||
            admitted != shared->runtime->admitted_total || wanted != shared->runtime->shrink_outstanding)
            mem_test_count(&shared->bad);
        os_mutex_unlock(&shared->runtime->budget_lock);
    }
}

static void mem_test_bound_threads(int *failed)
{
    struct mem_test_shared shared = {.runtime = mem_test_runtime(120)};
    CN_CHECK(shared.runtime != nullptr && shared.runtime->plancache_max >= 2);
    // Every slab a statement may take is held until a worker has waited and one has cancelled, so the threads
    // contend however the machine schedules them.
    uint32_t available = mem_admit_preview(shared.runtime, 1, UINT32_MAX);
    mem_account filler = mem_test_admit_now(shared.runtime, available, available, 0);
    CN_CHECK(filler != 0);
    for (uint32_t i = 0; i < MEM_TEST_HOLDERS; i++)
        CN_CHECK(os_thread_start(i + 1, mem_test_worker, &shared, MEM_STACK_BYTES) == CN_OK);
    uint64_t deadline = os_now_monotonic_ns() + 10000000000ull;
    while ((atomic_load_explicit(&shared.waits, memory_order_relaxed) == 0 ||
            atomic_load_explicit(&shared.cancels, memory_order_relaxed) == 0) &&
           os_now_monotonic_ns() < deadline) {
    }
    if (filler != 0) mem_account_close(shared.runtime, filler);
    CN_CHECK(os_thread_start(MEM_TEST_HOLDERS + 1, mem_test_caches, &shared, MEM_STACK_BYTES) == CN_OK);
    CN_CHECK(os_thread_start(MEM_TEST_HOLDERS + 2, mem_test_checker, &shared, MEM_STACK_BYTES) == CN_OK);
    for (uint32_t i = 0; i < MEM_TEST_HOLDERS; i++) os_thread_join(i + 1);
    atomic_store_explicit(&shared.stop, 1, memory_order_release);
    os_thread_join(MEM_TEST_HOLDERS + 1);
    os_thread_join(MEM_TEST_HOLDERS + 2);
    CN_CHECK(shared.doubles == 0 && shared.bad == 0 && shared.stalls == 0);
    CN_CHECK(shared.served > MEM_TEST_ROUNDS && shared.waits > 0 && shared.cancels > 0);
    CN_CHECK(shared.runtime->shrink_outstanding == 0 && shared.runtime->waiting == 0);
    CN_CHECK(mem_test_invariants(shared.runtime));
    mem_runtime_deinit(shared.runtime);
}

CN_TEST(u_mem_bound)
{
    mem_test_bound_steps(failed);
    if (*failed == 0) mem_test_bound_threads(failed);
}
