/* Commit failures: a scenario is rerun with each commit failing, once and from then on. */
#include "mem_test.h"

/* The plan of the commit hook. Tests in one binary run one at a time. */
static struct mem_test_commit_plan {
    uint32_t calls, fail_at, failures;
    bool fail_after;
    mem_runtime *runtime;
    struct mem_admission *queue;
    mem_account *account;
} mem_test_commits;

static cn_status mem_test_commit(void *addr, uint64_t bytes)
{
    uint32_t call = mem_test_commits.calls++;
    if (call < mem_test_commits.fail_at || (call > mem_test_commits.fail_at && !mem_test_commits.fail_after))
        return os_mem_commit(addr, bytes);
    mem_test_commits.failures++;
    return CN_ERR_OS_COMMIT;
}

static void mem_test_commits_plan(mem_runtime *runtime, uint32_t fail_at, bool fail_after)
{
    mem_test_commits = (struct mem_test_commit_plan){.fail_at = fail_at, .fail_after = fail_after};
    runtime->commit = mem_test_commit;
}

static bool mem_test_status_ok(cn_status status)
{
    return status == CN_OK || status == CN_ERR_OS_COMMIT;
}

/* Slabs, a chunk and a pool on one account. Every result is OK or CN_ERR_OS_COMMIT, and everything goes back. */
static void mem_test_scenario(mem_runtime *runtime, int *failed)
{
    mem_account account = 0;
    CN_CHECK(mem_account_open(runtime, 12, 12, &account) == CN_OK);
    mem_slab slabs[3];
    uint32_t slab_count = 0;
    for (uint32_t i = 0; i < 3; i++) {
        cn_status status = mem_slab_get(runtime, account, &slabs[slab_count]);
        CN_CHECK(mem_test_status_ok(status) && (status == CN_OK) == (slabs[slab_count].ptr != nullptr));
        slab_count += status == CN_OK;
    }
    mem_chunk chunk;
    cn_status status = mem_chunk_init(runtime, account, &chunk);
    CN_CHECK(mem_test_status_ok(status));
    for (uint32_t i = 0; status == CN_OK && i < 40; i++) {
        void *ptr = nullptr;
        cn_status alloc = mem_chunk_alloc(&chunk, 4000, 16, &ptr);
        CN_CHECK(mem_test_status_ok(alloc) && (alloc == CN_OK) == (ptr != nullptr));
    }
    mem_pool pool;
    cn_status pooled = mem_pool_init(runtime, account, 1000, 100, &pool);
    CN_CHECK(mem_test_status_ok(pooled) && (pooled == CN_OK || pool.slabs == nullptr));
    CN_CHECK(mem_test_invariants(runtime));
    if (pooled == CN_OK) mem_pool_deinit(&pool);
    if (status == CN_OK) mem_chunk_deinit(&chunk);
    mem_test_put_all(runtime, account, slabs, &slab_count);
    CN_CHECK(mem_test_used(runtime, account) == 0 && mem_test_invariants(runtime));
    mem_account_close(runtime, account);
}

/* Lets a statement ask for the slab that the holder's get is committing, as if it came in between. */
static cn_status mem_test_commit_asked(void *addr, uint64_t bytes)
{
    (void)addr;
    (void)bytes;
    mem_runtime *runtime = mem_test_commits.runtime;
    os_mutex_unlock(&runtime->budget_lock);
    cn_status status = mem_admit(runtime, 1, 1, 0, mem_test_commits.queue, mem_test_commits.account);
    os_mutex_lock(&runtime->budget_lock);
    mem_test_commits.failures += status == CN_WAIT;
    return CN_ERR_OS_COMMIT;
}

CN_TEST(f_mem_alloc_fail)
{
    // Count the commits of a clean run.
    mem_runtime *runtime = mem_test_runtime(16);
    CN_CHECK(runtime != nullptr);
    mem_test_commits_plan(runtime, UINT32_MAX, false);
    mem_test_scenario(runtime, failed);
    if (*failed) return;
    uint32_t commits = mem_test_commits.calls;
    CN_CHECK(commits >= 8 && mem_test_commits.failures == 0);
    mem_runtime_deinit(runtime);

    for (uint32_t fail_at = 0; fail_at <= commits; fail_at++) {
        for (uint32_t after = 0; after < 2; after++) {
            runtime = mem_test_runtime(16);
            CN_CHECK(runtime != nullptr);
            mem_test_commits_plan(runtime, fail_at, after != 0);
            mem_test_scenario(runtime, failed);
            if (*failed) return;
            CN_CHECK(atomic_load_explicit(&runtime->commit_failures, memory_order_relaxed) ==
                     mem_test_commits.failures);
            CN_CHECK(fail_at == commits || mem_test_commits.failures != 0);
            mem_runtime_deinit(runtime);
        }
    }

    // A failed get gives its use back like a put: a statement that asked meanwhile gets the slab and is woken.
    runtime = mem_test_runtime(16);
    CN_CHECK(runtime != nullptr);
    uint32_t available = mem_admit_preview(runtime, 1, UINT32_MAX);
    mem_account holder = 0, statement = 0;
    struct mem_admission holder_queue = {0}, queue = {0};
    CN_CHECK(available <= 64 && mem_admit(runtime, 1, available, 0, &holder_queue, &holder) == CN_OK);
    mem_slab held[64];
    uint32_t held_count = 0;
    while (held_count < available - 1) {
        CN_CHECK(mem_slab_get(runtime, holder, &held[held_count]) == CN_OK);
        held_count++;
    }
    mem_test_commits = (struct mem_test_commit_plan){.runtime = runtime, .queue = &queue, .account = &statement};
    runtime->commit = mem_test_commit_asked;
    mem_slab last;
    CN_CHECK(mem_slab_get(runtime, holder, &last) == CN_ERR_OS_COMMIT && mem_test_commits.failures == 1);
    // The slab that was never handed out does not count in the peak.
    CN_CHECK(atomic_load_explicit(&runtime->accounts[holder].peak, memory_order_relaxed) == available - 1);
    CN_CHECK(mem_grant_shrink_request(runtime, holder) == 0 && mem_test_granted(runtime, holder) == available - 1);
    CN_CHECK(atomic_load_explicit(queue.word, memory_order_acquire) != queue.value);
    runtime->commit = os_mem_commit;
    CN_CHECK(mem_admit(runtime, 1, 1, 0, &queue, &statement) == CN_OK);
    mem_account_close(runtime, statement);
    mem_test_put_all(runtime, holder, held, &held_count);
    mem_account_close(runtime, holder);
    CN_CHECK(mem_test_invariants(runtime));
    mem_runtime_deinit(runtime);
}
