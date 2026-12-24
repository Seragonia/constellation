/* The minimum limit, runtime scopes, slab get and put, and the lock-free free stack under threads. */
#include "mem_test.h"
#include "os/os_test.h"

#include <stdio.h>

/* A, without and with the 4 slabs of the CLI, and the engine-bound L_MIN of the minimum-limit table. */
static const struct {
    uint32_t n_workers, library_slabs, cli_slabs;
    uint64_t cli_limit;
} mem_test_minimums[] = {{1, 74, 78, 11665408}, {8, 95, 99, 14876672}, {64, 267, 271, 40828928}};

/* Fixed tables that grow with the arena, like the caches. */
static uint64_t mem_test_growing_bytes(uint32_t arena_slabs, uint32_t n_workers, uint32_t, void *ctx)
{
    (void)ctx;
    return 100000 + 896ull * n_workers + 2048ull * arena_slabs;
}

static uint64_t mem_test_unbounded_bytes(uint32_t arena_slabs, uint32_t n_workers, uint32_t, void *ctx)
{
    (void)n_workers;
    (void)ctx;
    return (uint64_t)arena_slabs * MEM_SLAB_BYTES;
}

/* The minimum arena by brute force: the smallest s whose tables, overhead and floors fit in s slabs. The overhead is 16
 * frames of 72 bytes plus 7 bytes of slab tables per slab, and the account table holds 64 + 4 x 4 entries. */
static uint32_t mem_test_min_slabs(const struct mem_terms *terms, uint32_t n_workers)
{
    uint64_t floors =
        8 + (96 + 16ull * n_workers + 15) / 16 + 2ull * n_workers + 19 + 4ull * 3 + 8 + 3 + terms->cli_slabs;
    for (uint32_t slabs = 1; slabs < 100000; slabs++) {
        uint64_t tables = terms->fixed_bytes(slabs, n_workers, 4, terms->ctx) + 80ull * 32;
        uint64_t needed = (tables + 65535) / 65536 + ((uint64_t)slabs * 1159 + 65535) / 65536 + floors;
        if (needed <= slabs) return slabs;
    }
    return 0;
}

CN_TEST(u_mem_min_formula)
{
    struct mem_terms growing = {.fixed_bytes = mem_test_growing_bytes};
    struct mem_terms cli = {.fixed_bytes = mem_test_fixed_bytes, .cli_slabs = 4};
    const struct mem_terms *cases[] = {&mem_test_terms, &cli, &growing};
    for (uint32_t workers = 1; workers <= 64; workers++) {
        for (uint32_t i = 0; i < 3; i++) {
            uint32_t min_slabs = 0;
            CN_CHECK(mem_min_arena_slabs(cases[i], workers, &min_slabs));
            CN_CHECK(min_slabs != 0 && min_slabs == mem_test_min_slabs(cases[i], workers));
            uint64_t minimum = mem_test_min_limit(cases[i], workers);
            mem_runtime *runtime = nullptr;
            struct base_error err;
            CN_CHECK(mem_runtime_init(minimum - MEM_SLAB_BYTES, workers, MEM_SCOPE_ENGINE, cases[i], &runtime, &err) ==
                     CN_ERR_LIMIT_TOO_SMALL);
            CN_CHECK(mem_runtime_init(minimum, workers, MEM_SCOPE_ENGINE, cases[i], &runtime, &err) == CN_OK);
            CN_CHECK(runtime->slab_count == min_slabs && mem_test_invariants(runtime));
            mem_runtime_deinit(runtime);
        }
    }

    // The checkpoints of the minimum-limit table.
    for (uint32_t i = 0; i < 3; i++) {
        uint32_t library_slabs = 0, cli_slabs = 0;
        CN_CHECK(mem_min_arena_slabs(&mem_test_terms, mem_test_minimums[i].n_workers, &library_slabs));
        CN_CHECK(mem_min_arena_slabs(&cli, mem_test_minimums[i].n_workers, &cli_slabs));
        CN_CHECK(library_slabs == mem_test_minimums[i].library_slabs && cli_slabs == mem_test_minimums[i].cli_slabs);
        CN_CHECK(mem_test_min_limit(&cli, mem_test_minimums[i].n_workers) == mem_test_minimums[i].cli_limit);
    }

    for (uint32_t i = 0; i < 3; i++) {
        uint64_t minimum = mem_test_min_limit(cases[i], 1);
        mem_runtime *runtime = nullptr;
        struct base_error err;
        CN_CHECK(mem_runtime_init(minimum - MEM_SLAB_BYTES, 1, MEM_SCOPE_ENGINE, cases[i], &runtime, &err) ==
                 CN_ERR_LIMIT_TOO_SMALL);
        CN_CHECK(runtime == nullptr && err.code == CN_ERR_LIMIT_TOO_SMALL);
        char value[32];
        snprintf(value, sizeof(value), "%llu", (unsigned long long)minimum);
        CN_CHECK(strstr(err.message, value) != nullptr);
        CN_CHECK(mem_runtime_init(minimum, 1, MEM_SCOPE_ENGINE, cases[i], &runtime, &err) == CN_OK);
        // At the minimum, every floor is exactly held and statements_max is at its floor.
        CN_CHECK(mem_statements_max(runtime) == 4 && runtime->account_count == 80);
        CN_CHECK(runtime->slab_count - runtime->granted_total ==
                 2 + MEM_ADMISSION_FLOOR_SLABS + MEM_TXN_SLABS + cases[i]->cli_slabs);
        struct mem_stats stats;
        mem_stats_read(runtime, &stats);
        CN_CHECK(stats.limit == minimum && stats.scope == MEM_SCOPE_ENGINE && stats.engine_peak <= minimum);
        CN_CHECK(stats.arena_committed == (uint64_t)runtime->header_slabs * MEM_SLAB_BYTES);
        CN_CHECK(stats.used_slabs[MEM_ACC_FIXED] == runtime->header_slabs);
        CN_CHECK(runtime->cache_floor == 7 && mem_test_granted(runtime, MEM_ACC_RES_COMMIT) == 3);
        CN_CHECK(mem_test_invariants(runtime));
        mem_runtime_deinit(runtime);
    }

    mem_runtime *runtime = nullptr;
    struct base_error err;
    struct mem_terms unbounded = {.fixed_bytes = mem_test_unbounded_bytes};
    CN_CHECK(mem_runtime_init(1ull << 40, 1, MEM_SCOPE_ENGINE, &unbounded, &runtime, &err) == CN_ERR_ARGUMENT);
    uint64_t minimum = mem_test_min_limit(&mem_test_terms, 1);
    CN_CHECK(mem_runtime_init(minimum, 0, MEM_SCOPE_ENGINE, &mem_test_terms, &runtime, &err) == CN_ERR_ARGUMENT);
    CN_CHECK(mem_runtime_init(minimum, 1, 2, &mem_test_terms, &runtime, &err) == CN_ERR_ARGUMENT);
    mem_runtime_deinit(nullptr);

    // At a larger arena, statements_max follows the scheduler's formula: every slab above the minimum holds a third of
    // a parked statement.
    runtime = mem_test_runtime(300);
    CN_CHECK(runtime != nullptr && mem_statements_max(runtime) >= 4 + 290 / 3);
    CN_CHECK(runtime->account_count == 64 + 4 * mem_statements_max(runtime));
    mem_runtime_deinit(runtime);
}

/* A child run that puts a slab to an account that did not get it, or puts it twice. Exits 0 only if nothing traps. */
static uint32_t mem_test_bad_put(const char *mode)
{
    mem_runtime *runtime = mem_test_runtime(8);
    mem_account first = 0, second = 0;
    mem_slab slab, other;
    if (runtime == nullptr || mem_account_open(runtime, 2, 2, &first) != CN_OK ||
        mem_account_open(runtime, 2, 2, &second) != CN_OK || mem_slab_get(runtime, first, &slab) != CN_OK ||
        mem_slab_get(runtime, second, &other) != CN_OK)
        return 2;
    if (strcmp(mode, "wrong_account") == 0) {
        mem_slab_put(runtime, second, slab);
    } else {
        mem_slab_put(runtime, first, slab);
        mem_slab_put(runtime, second, slab);
    }
    return 0;
}

/* Records the statements_max of the last sizing. */
static uint64_t mem_test_counting_bytes(uint32_t arena_slabs, uint32_t n_workers, uint32_t statements_max, void *ctx)
{
    uint32_t *seen = ctx;
    *seen = statements_max;
    return mem_test_fixed_bytes(arena_slabs, n_workers, statements_max, nullptr);
}

CN_TEST(u_mem_terms_statements)
{
    // The tables are sized at the statements_max that the open fixes, so the pools of a module match what it later
    // takes.
    uint32_t seen = 0;
    const struct mem_terms terms = {.fixed_bytes = mem_test_counting_bytes, .ctx = &seen};
    mem_runtime *runtime = nullptr;
    struct base_error err;
    CN_CHECK(mem_runtime_init(256ull << 20, 2, MEM_SCOPE_ENGINE, &terms, &runtime, &err) == CN_OK);
    CN_CHECK(mem_statements_max(runtime) > 4 && seen == mem_statements_max(runtime));
    mem_runtime_deinit(runtime);
}

CN_TEST(u_mem_slab)
{
    const char *mode = os_test_mode();
    if (mode[0] != 0) _Exit((int)mem_test_bad_put(mode));
    // Invariant 2: a slab goes back only to the account that holds it.
    CN_CHECK(os_test_child("u_mem_slab", "wrong_account", "") != 0);
    CN_CHECK(os_test_child("u_mem_slab", "stale_put", "") != 0);

    mem_runtime *runtime = mem_test_runtime(8);
    CN_CHECK(runtime != nullptr);
    mem_account account = 0;
    CN_CHECK(mem_account_open(runtime, 4, 4, &account) == CN_OK);
    struct mem_stats before, after;
    mem_stats_read(runtime, &before);
    mem_slab slabs[4];
    for (uint32_t i = 0; i < 4; i++) {
        CN_CHECK(mem_slab_get(runtime, account, &slabs[i]) == CN_OK);
        CN_CHECK((uintptr_t)slabs[i].ptr % MEM_SLAB_BYTES == 0);
        // Fresh slabs are committed in address order.
        CN_CHECK(i == 0 || (uint8_t *)slabs[i].ptr == (uint8_t *)slabs[i - 1].ptr + MEM_SLAB_BYTES);
        memset(slabs[i].ptr, (int)i, MEM_SLAB_BYTES);
    }
    mem_slab extra = {.ptr = runtime};
    CN_CHECK(mem_slab_get(runtime, account, &extra) == CN_ERR_NO_GRANT && extra.ptr == nullptr);
    mem_stats_read(runtime, &after);
    CN_CHECK(after.arena_committed == before.arena_committed + 4ull * MEM_SLAB_BYTES);
    CN_CHECK(after.used_slabs[MEM_ACC_FIRST_DYNAMIC] == 4 && after.peak_slabs[MEM_ACC_FIRST_DYNAMIC] == 4);
    CN_CHECK(mem_test_invariants(runtime));

    // The last slab put is the next one out, and nothing new is committed for it.
    mem_slab_put(runtime, account, slabs[2]);
    mem_slab_put(runtime, account, slabs[1]);
#if MEM_ASAN
    CN_CHECK(__asan_address_is_poisoned(slabs[1].ptr) && __asan_address_is_poisoned(slabs[2].ptr));
#endif
    mem_slab again;
    CN_CHECK(mem_slab_get(runtime, account, &again) == CN_OK && again.ptr == slabs[1].ptr);
    mem_stats_read(runtime, &before);
    CN_CHECK(before.arena_committed == after.arena_committed);
    mem_slab_put(runtime, account, again);
    mem_slab_put(runtime, account, slabs[0]);
    mem_slab_put(runtime, account, slabs[3]);
    CN_CHECK(mem_test_used(runtime, account) == 0 && mem_test_invariants(runtime));
    mem_stats_read(runtime, &after);
    CN_CHECK(after.used_slabs[MEM_ACC_FIRST_DYNAMIC] == 0 && after.peak_slabs[MEM_ACC_FIRST_DYNAMIC] == 4);
    mem_account_close(runtime, account);

    // The cache's slabs hold frames.
    mem_slab frame;
    CN_CHECK(mem_slab_get(runtime, MEM_ACC_CACHE, &frame) == CN_OK);
    CN_CHECK(runtime->slab_state[((uint8_t *)frame.ptr - runtime->base) / MEM_SLAB_BYTES] == MEM_SLAB_FRAMES);
    mem_slab_put(runtime, MEM_ACC_CACHE, frame);
    mem_runtime_deinit(runtime);
}

static cn_status mem_test_commit_refused(void *, uint64_t)
{
    return CN_ERR_OS_COMMIT;
}

CN_TEST(u_mem_process_scope)
{
    uint64_t private_bytes = 0, peak_bytes = 0;
    CN_CHECK(os_process_memory(&private_bytes, &peak_bytes) == CN_OK);
    // Room for the process to grow a little between this read and the runtime's own.
    uint64_t limit = private_bytes + 262144 + 128ull * MEM_SLAB_BYTES;
    mem_runtime *runtime = nullptr;
    struct base_error err;
    // By default only the header is committed. When the cap refuses a slab, the error is the memory limit.
    CN_CHECK(mem_runtime_init(limit, 1, MEM_SCOPE_PROCESS, &mem_test_terms, &runtime, &err) == CN_OK);
    struct mem_stats stats;
    mem_slab refused;
    mem_stats_read(runtime, &stats);
    CN_CHECK(stats.scope == MEM_SCOPE_PROCESS &&
             stats.arena_committed == (uint64_t)runtime->header_slabs * MEM_SLAB_BYTES);
    runtime->commit = mem_test_commit_refused;
    CN_CHECK(mem_slab_get(runtime, MEM_ACC_CACHE, &refused) == CN_ERR_MEMORY_LIMIT);
    mem_stats_read(runtime, &stats);
    CN_CHECK(stats.commit_failures == 1 && mem_test_invariants(runtime));
    mem_runtime_deinit(runtime);
    struct mem_terms committed = mem_test_terms;
    committed.commit_all = true;
    CN_CHECK(mem_runtime_init(limit, 1, MEM_SCOPE_PROCESS, &committed, &runtime, &err) == CN_OK);
    mem_stats_read(runtime, &stats);
    CN_CHECK(stats.scope == MEM_SCOPE_PROCESS && stats.arena_committed == stats.arena_bytes);
    CN_CHECK(stats.arena_bytes <= limit - private_bytes - 262144);
    mem_slab slab;
#if MEM_ASAN
    // Slabs that no one has taken stay poisoned, though committed.
    CN_CHECK(__asan_address_is_poisoned(runtime->base + (uint64_t)runtime->header_slabs * MEM_SLAB_BYTES));
    CN_CHECK(__asan_address_is_poisoned(runtime->base + runtime->arena_bytes - 1));
#endif
    CN_CHECK(mem_slab_get(runtime, MEM_ACC_CACHE, &slab) == CN_OK);
    // The free stack hands out the lowest address first.
    CN_CHECK((uint8_t *)slab.ptr == runtime->base + (uint64_t)runtime->header_slabs * MEM_SLAB_BYTES);
    mem_slab_put(runtime, MEM_ACC_CACHE, slab);
    CN_CHECK(mem_test_invariants(runtime));
    mem_runtime_deinit(runtime);
}

enum { MEM_TEST_THREADS = 4, MEM_TEST_ROUNDS = 20000 };

struct mem_test_hammer {
    mem_runtime *runtime;
    mem_account account;
    _Atomic uint32_t failures;
};

static void mem_test_hammer_run(void *arg)
{
    struct mem_test_hammer *hammer = arg;
    for (uint32_t round = 0; round < MEM_TEST_ROUNDS; round++) {
        mem_slab held[3];
        uint32_t got = 0;
        for (; got < 3; got++)
            if (mem_slab_get(hammer->runtime, hammer->account, &held[got]) != CN_OK) break;
        // A slab handed to two holders at once shows the other holder's stamp.
        for (uint32_t i = 0; i < got; i++) *(uintptr_t *)held[i].ptr = (uintptr_t)&held[i];
        for (uint32_t i = 0; i < got; i++)
            if (*(volatile uintptr_t *)held[i].ptr != (uintptr_t)&held[i])
                atomic_fetch_add_explicit(&hammer->failures, 1, memory_order_relaxed);
        for (uint32_t i = 0; i < got; i++) mem_slab_put(hammer->runtime, hammer->account, held[i]);
    }
}

CN_TEST(u_mem_slab_threads)
{
    mem_runtime *runtime = mem_test_runtime(16);
    CN_CHECK(runtime != nullptr);
    struct mem_test_hammer hammer = {.runtime = runtime};
    // Fewer slabs than the threads can ask for at once, so gets also fail at the grant.
    CN_CHECK(mem_account_open(runtime, 10, 10, &hammer.account) == CN_OK);
    for (uint32_t i = 0; i < MEM_TEST_THREADS; i++)
        CN_CHECK(os_thread_start(i + 1, mem_test_hammer_run, &hammer, MEM_STACK_BYTES) == CN_OK);
    for (uint32_t i = 0; i < MEM_TEST_THREADS; i++) os_thread_join(i + 1);
    CN_CHECK(atomic_load_explicit(&hammer.failures, memory_order_relaxed) == 0);
    CN_CHECK(mem_test_used(runtime, hammer.account) == 0 && mem_test_invariants(runtime));
    CN_CHECK(atomic_load_explicit(&runtime->accounts[hammer.account].peak, memory_order_relaxed) <= 10);
    mem_account_close(runtime, hammer.account);
    mem_runtime_deinit(runtime);
}
