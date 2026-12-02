/* One worker on os_sim: metadata that depends on the arena alone, tasks sharing a page whose read pauses, read-ahead
 * the worker collects itself, and every order of a cleaner, its completion and a writer. */
#include "buf_test.h"
#include "os_sim.h"

struct sched_run {
    struct buf_test test;
    struct buf_test_file db;
    uint64_t base;
    uint32_t fixed_slabs;
    uint32_t cache_slabs;
    uint32_t turns;
    _Atomic uint32_t step;
};

static void sched_close_body(void *arg, uint32_t, int *)
{
    struct sched_run *run = arg;
    buf_discard_file(run->test.pool, run->db.slot);
}

static cn_status sched_open(struct sched_run *run, uint64_t seed, uint32_t n_workers, const char *name)
{
    os_sim_reset(seed);
    *run = (struct sched_run){0};
    CN_TRY(buf_test_start(&run->test, n_workers, 64ull << 20));
    return buf_test_file_open(&run->test, &run->db, name, false, BUF_TEST_SEED) ? CN_OK : CN_ERR_IO;
}

static void sched_close(struct sched_run *run)
{
    (void)buf_test_run(&run->test, 1, sched_close_body, run);
    buf_test_file_close(&run->db);
    buf_test_stop(&run->test);
}

/* Reads 8 pages from run->base on and records the fixed and cache slabs in use with them resident. */
static void metadata_body(void *arg, uint32_t, int *failed)
{
    struct sched_run *run = arg;
    struct buf_test *test = &run->test;
    for (uint64_t id = run->base; id < run->base + 8; id++) {
        CN_CHECK(buf_test_put(test, &run->db, id, 0, (uint8_t)id) == CN_OK);
        buf_frame *frame = nullptr;
        CN_CHECK(buf_test_fix(test, &run->db, id, 0, BUF_SHARED, &frame) == CN_OK);
        CN_CHECK(buf_data(frame)[BUF_TEST_FILL_AT] == (uint8_t)id);
        buf_unfix(test->pool, frame, BUF_SHARED);
    }
    struct mem_stats stats;
    mem_stats_read(test->runtime, &stats);
    run->fixed_slabs = stats.used_slabs[MEM_ACC_FIXED];
    run->cache_slabs = stats.used_slabs[MEM_ACC_CACHE];
    CN_CHECK(buf_test_stats(test).frames_resident == 8);
}

CN_TEST(s_buf_metadata_by_ram)
{
    static struct sched_run run;
    static const uint64_t bases[] = {1, 1ull << 28, 10ull << 28}; // 4 KiB, 1 TiB and 10 TiB into the file
    uint32_t fixed = 0, cache = 0;
    for (uint32_t i = 0; i < 3; i++) {
        CN_CHECK(sched_open(&run, 3, 1, "metadata") == CN_OK);
        run.base = bases[i];
        CN_CHECK(buf_test_run(&run.test, 1, metadata_body, &run));
        if (i == 0) {
            fixed = run.fixed_slabs;
            cache = run.cache_slabs;
        }
        CN_CHECK(run.fixed_slabs == fixed && run.cache_slabs == cache);
        sched_close(&run);
    }
}

/* Task 0 pins all its 12 frames, each read paused until it collects it, then starts a read-ahead of page 50 and
 * yields; task 1 needs page 50 while that read is still in flight. */
static enum sch_turn_result all_pinned_turn(void *state, struct sch_wait_desc *, cn_status *status)
{
    struct sched_run *run = state;
    struct buf_test *test = &run->test;
    buf_frame *frames[BUF_PIN_MAX];
    *status = CN_ERR_INTERNAL;
    uint32_t turn = atomic_fetch_add_explicit(&run->step, 1, memory_order_relaxed);
    if (turn == 0) {
        for (uint32_t i = 0; i < BUF_PIN_MAX; i++)
            if (buf_test_fix(test, &run->db, 30 + i, 0, BUF_PIN, &frames[i]) != CN_OK) return SCH_DONE;
        for (uint32_t i = 0; i < BUF_PIN_MAX; i++) buf_unfix(test->pool, frames[i], BUF_PIN);
        buf_prefetch(test->pool, run->db.slot, &(fmt_pref){50, 0}, 1);
        return SCH_AGAIN;
    }
    if (buf_test_fix(test, &run->db, 50, 0, BUF_EXCLUSIVE, &frames[0]) != CN_OK) return SCH_DONE;
    bool page = buf_data(frames[0])[BUF_TEST_FILL_AT] == 50;
    buf_unfix(test->pool, frames[0], BUF_EXCLUSIVE);
    run->turns++;
    *status = page && os_rank_held() == 0 ? CN_OK : CN_ERR_INTERNAL;
    return SCH_DONE;
}

static void all_pinned_setup_body(void *arg, uint32_t, int *failed)
{
    struct sched_run *run = arg;
    for (uint64_t id = 30; id <= 50; id++) CN_CHECK(buf_test_put(&run->test, &run->db, id, 0, (uint8_t)id) == CN_OK);
}

CN_TEST(s_buf_all_pinned)
{
    static struct sched_run run;
    CN_CHECK(sched_open(&run, 4, 1, "all_pinned") == CN_OK);
    CN_CHECK(buf_test_run(&run.test, 1, all_pinned_setup_body, &run));
    struct sch_owner *owner = nullptr;
    struct sch_task *task = nullptr;
    CN_CHECK(sch_owner_open(run.test.sch, SCH_TICKETS_DEFAULT, nullptr, &owner) == CN_OK);
    for (uint32_t i = 0; i < 2; i++)
        CN_CHECK(sch_task_spawn(run.test.sch, owner, SCH_CLASS_STATEMENT, all_pinned_turn, &run, &task) == CN_OK);
    sch_owner_close(run.test.sch, owner);
    CN_CHECK(run.turns == 2);
    struct buf_stats stats = buf_test_stats(&run.test);
    CN_CHECK(stats.pages_read == BUF_PIN_MAX + 1 && stats.misses == BUF_PIN_MAX);
    sched_close(&run);
}

static void prefetch_n1_body(void *arg, uint32_t, int *failed)
{
    struct sched_run *run = arg;
    struct buf_test *test = &run->test;
    buf_pool *pool = test->pool;
    buf_epoch_set(pool, run->db.slot, 1);
    for (uint64_t id = 1; id <= 4; id++) CN_CHECK(buf_test_put(test, &run->db, id, 1, (uint8_t)id) == CN_OK);
    // The read of page 1 is in flight when the turn fixes it: the worker collects it itself.
    buf_prefetch(pool, run->db.slot, (const fmt_pref[]){{1, 1}, {2, 1}}, 2);
    buf_frame *frame = nullptr;
    CN_CHECK(!buf_try_fix_resident(pool, run->db.slot, (fmt_pref){1, 1}, BUF_SHARED, &frame));
    CN_CHECK(buf_test_fix(test, &run->db, 1, 1, BUF_SHARED, &frame) == CN_OK);
    CN_CHECK(buf_data(frame)[BUF_TEST_FILL_AT] == 1);
    buf_unfix(pool, frame, BUF_SHARED);
    CN_CHECK(buf_test_fix(test, &run->db, 2, 1, BUF_SHARED, &frame) == CN_OK);
    buf_unfix(pool, frame, BUF_SHARED);
    struct buf_stats stats = buf_test_stats(test);
    CN_CHECK(stats.pages_read == 2 && stats.misses == 0);

    // A cleaning write of page 1 is in flight when the turn fixes it to write: the change survives the completion.
    CN_CHECK(buf_test_fix(test, &run->db, 1, 1, BUF_EXCLUSIVE, &frame) == CN_OK);
    buf_mark_dirty(pool, frame);
    buf_unfix(pool, frame, BUF_EXCLUSIVE);
    CN_CHECK(buf_clean_step(pool, BUF_BATCH) == CN_OK);
    CN_CHECK(buf_test_fix(test, &run->db, 1, 1, BUF_EXCLUSIVE, &frame) == CN_OK);
    memset(buf_data(frame) + FMT_PAGE_HDR_BYTES, 0xE1, FMT_PAGE_SIZE - FMT_PAGE_HDR_BYTES);
    buf_mark_dirty(pool, frame);
    buf_unfix(pool, frame, BUF_EXCLUSIVE);
    CN_CHECK(buf_clean_step(pool, 0) == CN_OK);
    CN_CHECK(buf_test_stats(test).frames_dirty == 1);
    CN_CHECK(buf_clean_step(pool, BUF_BATCH) == CN_OK && buf_clean_step(pool, 0) == CN_OK);
    CN_CHECK(buf_test_disk_fill(test, &run->db, 1) == 0xE1);

    // A batch starts only once the previous one completed, so its copies are never overwritten in flight.
    for (uint64_t id = 200; id < 202; id++) {
        CN_CHECK(buf_test_new(test, &run->db, id, (uint8_t)id, &frame) == CN_OK);
        buf_unfix(pool, frame, BUF_EXCLUSIVE);
        CN_CHECK(buf_clean_step(pool, 1) == CN_OK);
    }
    CN_CHECK(buf_clean_step(pool, 0) == CN_OK);
    CN_CHECK(buf_test_disk_fill(test, &run->db, 200) == 200 && buf_test_disk_fill(test, &run->db, 201) == 201);

    // Read-ahead pauses while free and clean frames are below the floor of 12 x N + 24, and resumes once cleaned.
    uint32_t pages = 0;
    for (uint64_t id = 100; atomic_load_explicit(&pool->free_count, memory_order_relaxed) != 0 || pages < 36; id++) {
        CN_CHECK(buf_test_new(test, &run->db, id, 1, &frame) == CN_OK);
        buf_unfix(pool, frame, BUF_EXCLUSIVE);
        pages++;
    }
    uint64_t read = buf_test_stats(test).pages_read;
    buf_prefetch(pool, run->db.slot, (const fmt_pref[]){{3, 1}}, 1);
    CN_CHECK(buf_test_stats(test).pages_read == read &&
             atomic_load_explicit(&pool->frames_resident, memory_order_relaxed) == pages + 4);
    while (buf_test_stats(test).frames_dirty != 0) CN_CHECK(buf_clean_step(pool, BUF_BATCH) == CN_OK);
    CN_CHECK(buf_clean_step(pool, 0) == CN_OK);
    buf_prefetch(pool, run->db.slot, (const fmt_pref[]){{3, 1}}, 1);
    CN_CHECK(buf_test_fix(test, &run->db, 3, 1, BUF_SHARED, &frame) == CN_OK);
    buf_unfix(pool, frame, BUF_SHARED);
    CN_CHECK(buf_test_stats(test).pages_read == read + 1);
}

CN_TEST(s_buf_prefetch_n1)
{
    static struct sched_run run;
    CN_CHECK(sched_open(&run, 5, 1, "prefetch") == CN_OK);
    CN_CHECK(buf_test_run(&run.test, 1, prefetch_n1_body, &run));
    sched_close(&run);
}

static void redirty_setup_body(void *arg, uint32_t, int *failed)
{
    struct sched_run *run = arg;
    buf_frame *frame = nullptr;
    buf_epoch_set(run->test.pool, run->db.slot, 1);
    CN_CHECK(buf_test_new(&run->test, &run->db, 1, 0, &frame) == CN_OK);
    buf_unfix(run->test.pool, frame, BUF_EXCLUSIVE);
}

/* Task 0 cleans and collects; task 1 changes the page three times. */
static void redirty_race_body(void *arg, uint32_t index, int *failed)
{
    struct sched_run *run = arg;
    struct buf_test *test = &run->test;
    if (index == 0) {
        CN_CHECK(buf_clean_step(test->pool, BUF_BATCH) == CN_OK);
        CN_CHECK(buf_clean_step(test->pool, 0) == CN_OK);
        return;
    }
    for (uint8_t fill = 1; fill <= 3; fill++) {
        buf_frame *frame = nullptr;
        CN_CHECK(buf_test_fix(test, &run->db, 1, 1, BUF_EXCLUSIVE, &frame) == CN_OK);
        memset(buf_data(frame) + FMT_PAGE_HDR_BYTES, fill, FMT_PAGE_SIZE - FMT_PAGE_HDR_BYTES);
        buf_mark_dirty(test->pool, frame);
        buf_unfix(test->pool, frame, BUF_EXCLUSIVE);
    }
}

/* Clean means the last change is on disk; dirty means eviction refuses the frame and the next batch writes it. */
static void redirty_check_body(void *arg, uint32_t, int *failed)
{
    struct sched_run *run = arg;
    struct buf_test *test = &run->test;
    buf_pool *pool = test->pool;
    if (buf_test_stats(test).frames_dirty == 0) {
        CN_CHECK(buf_test_disk_fill(test, &run->db, 1) == 3);
        return;
    }
    uint32_t bucket = buf_bucket(pool, run->db.slot, 1);
    os_mutex_lock(buf_stripe(pool, bucket));
    buf_frame *frame = buf_lookup(pool, bucket, run->db.slot, 1);
    os_mutex_unlock(buf_stripe(pool, bucket));
    CN_CHECK(frame != nullptr && buf_grab(pool, frame, &bucket) && !buf_evict_grabbed(pool, bucket, frame));
    CN_CHECK(buf_clean_step(pool, BUF_BATCH) == CN_OK && buf_clean_step(pool, 0) == CN_OK);
    CN_CHECK(buf_test_stats(test).frames_dirty == 0 && buf_test_disk_fill(test, &run->db, 1) == 3);
}

CN_TEST(u_buf_clean_redirty_race)
{
    static struct sched_run run;
    for (uint64_t seed = 1; seed <= 300; seed++) {
        CN_CHECK(sched_open(&run, seed, 2, "redirty") == CN_OK);
        CN_CHECK(buf_test_run(&run.test, 1, redirty_setup_body, &run));
        CN_CHECK(buf_test_run(&run.test, 2, redirty_race_body, &run));
        CN_CHECK(buf_test_run(&run.test, 1, redirty_check_body, &run));
        sched_close(&run);
    }
}
