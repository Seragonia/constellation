/* os_sim schedules: metadata that depends on the arena alone, tasks sharing a page whose read pauses, read-ahead the
 * worker collects itself, frames for a task below its pin limit and from the reserves, cleaners racing writers and
 * each other, and read-ahead racing a lost page's eviction. */
#include "buf_test.h"
#include "os_sim.h"

struct sched_run {
    struct buf_test test;
    struct buf_test_file db;
    struct buf_test_file other;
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
    // A read-ahead page is handed out without a wait only once a fix compared its type and tree.
    buf_frame *ahead = buf_test_lookup(pool, run->db.slot, 2);
    CN_CHECK(ahead != nullptr);
    sch_wait_frame(test->sch, &ahead->state, BUF_RESIDENCY, BUF_READING);
    CN_CHECK(!buf_try_fix_resident(pool, run->db.slot, (fmt_pref){2, 1}, BUF_SHARED, &frame));
    CN_CHECK(buf_test_fix(test, &run->db, 2, 1, BUF_SHARED, &frame) == CN_OK);
    buf_unfix(pool, frame, BUF_SHARED);
    CN_CHECK(buf_try_fix_resident(pool, run->db.slot, (fmt_pref){2, 1}, BUF_SHARED, &frame));
    buf_unfix(pool, frame, BUF_SHARED);
    struct buf_stats stats = buf_test_stats(test);
    CN_CHECK(stats.pages_read == 2 && stats.misses == 0);
    buf_test_page(test->scratch, 5, 1, FMT_PAGE_LOB_DATA, 99, 5, BUF_TEST_SEED);
    CN_CHECK(buf_test_io(test, run->db.file, OS_IO_WRITE, 5, test->scratch) == CN_OK);
    buf_prefetch(pool, run->db.slot, &(fmt_pref){5, 1}, 1);
    ahead = buf_test_lookup(pool, run->db.slot, 5);
    CN_CHECK(ahead != nullptr);
    sch_wait_frame(test->sch, &ahead->state, BUF_RESIDENCY, BUF_READING);
    CN_CHECK(!buf_try_fix_resident(pool, run->db.slot, (fmt_pref){5, 1}, BUF_SHARED, &frame));
    CN_CHECK(buf_test_fix(test, &run->db, 5, 1, BUF_SHARED, &frame) == CN_ERR_CORRUPT_PAGE);
    CN_CHECK(buf_pages_detach(pool, run->db.slot, 5, 1));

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

    // Read-ahead pauses while free and clean unpinned frames are below the floor of 16 x N + 24, and resumes once
    // cleaned.
    uint32_t pages = 0;
    for (uint64_t id = 100; atomic_load_explicit(&pool->free_count, memory_order_relaxed) != 0 || pages < 64; id++) {
        CN_CHECK(buf_test_new(test, &run->db, id, 1, &frame) == CN_OK);
        buf_unfix(pool, frame, BUF_EXCLUSIVE);
        pages++;
    }
    uint64_t read = buf_test_stats(test).pages_read;
    buf_prefetch(pool, run->db.slot, (const fmt_pref[]){{3, 1}}, 1);
    CN_CHECK(buf_test_stats(test).pages_read == read &&
             atomic_load_explicit(&pool->frames_resident, memory_order_relaxed) == pages + 4);
    // Dropping dirty pages leaves free and clean frames a pin limit above the floor; that many pinned pages take the
    // margin.
    for (uint64_t id = 300; id <= 300 + BUF_PIN_MAX; id++)
        CN_CHECK(buf_test_put(test, &run->db, id, 1, (uint8_t)id) == CN_OK);
    struct buf_stats now = buf_test_stats(test);
    uint64_t spare =
        atomic_load_explicit(&pool->free_count, memory_order_relaxed) + now.frames_resident - now.frames_dirty;
    uint64_t drop = pool->floor_frames + BUF_PIN_MAX - spare;
    CN_CHECK(spare < pool->floor_frames && drop <= pages && buf_pages_detach(pool, run->db.slot, 100, drop));
    buf_frame *pinned[BUF_PIN_MAX];
    for (uint32_t i = 0; i < BUF_PIN_MAX; i++)
        CN_CHECK(buf_test_fix(test, &run->db, 300 + i, 1, BUF_PIN, &pinned[i]) == CN_OK);
    uint64_t resident = atomic_load_explicit(&pool->frames_resident, memory_order_relaxed);
    buf_prefetch(pool, run->db.slot, (const fmt_pref[]){{300 + BUF_PIN_MAX, 1}}, 1);
    CN_CHECK(atomic_load_explicit(&pool->frames_resident, memory_order_relaxed) == resident);
    for (uint32_t i = 0; i < BUF_PIN_MAX; i++) buf_unfix(pool, pinned[i], BUF_PIN);
    // A cleaning batch in flight takes 16 more: of 20 pages asked for, read-ahead starts the 16 the margin holds.
    fmt_pref asked[20];
    for (uint32_t i = 0; i < 20; i++) {
        asked[i] = (fmt_pref){320 + i, 1};
        CN_CHECK(buf_test_put(test, &run->db, 320 + i, 1, (uint8_t)i) == CN_OK);
    }
    CN_CHECK(buf_clean_step(pool, BUF_BATCH) == CN_OK);
    resident = atomic_load_explicit(&pool->frames_resident, memory_order_relaxed);
    buf_prefetch(pool, run->db.slot, asked, 20);
    CN_CHECK(atomic_load_explicit(&pool->frames_resident, memory_order_relaxed) == resident + BUF_PIN_MAX);
    for (uint64_t id = 320; id < 320 + BUF_PIN_MAX; id++) {
        ahead = buf_test_lookup(pool, run->db.slot, id);
        if (ahead != nullptr) sch_wait_frame(test->sch, &ahead->state, BUF_RESIDENCY, BUF_READING);
    }
    while (buf_test_stats(test).frames_dirty != 0) CN_CHECK(buf_clean_step(pool, BUF_BATCH) == CN_OK);
    CN_CHECK(buf_clean_step(pool, 0) == CN_OK);
    read = buf_test_stats(test).pages_read;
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

/* Fills the cache with new pages until it evicts, all clean but the last; *next is the next free page id. */
static void sched_fill(struct sched_run *run, uint64_t *next, int *failed)
{
    struct buf_test *test = &run->test;
    buf_epoch_set(test->pool, run->db.slot, 1);
    for (*next = 1; buf_test_stats(test).evictions == 0; (*next)++) {
        buf_frame *frame = nullptr;
        CN_CHECK(buf_test_new(test, &run->db, *next, (uint8_t)*next, &frame) == CN_OK);
        buf_unfix(test->pool, frame, BUF_EXCLUSIVE);
    }
}

/* Adds delta to the pins of every resident cache frame, as other tasks holding them would; returns how many. */
static uint32_t sched_pin_all(buf_pool *pool, int32_t delta)
{
    uint32_t used = atomic_load_explicit(&pool->frames_used, memory_order_relaxed), pinned = 0;
    for (uint32_t i = 0; i < used; i++) {
        buf_frame *frame = buf_frame_at(pool, i);
        if (frame->list != BUF_LIST_CACHE ||
            buf_residency(atomic_load_explicit(&frame->state, memory_order_relaxed)) != BUF_VALID)
            continue;
        atomic_fetch_add_explicit(&frame->pins, (uint32_t)delta, memory_order_relaxed);
        pinned++;
    }
    return pinned;
}

/* Every resident page is dirty. With the 16 at the cleaning hand pinned by others, a task holding no pin still gets a
 * frame, from a later batch; and frames other tasks hold latched do not shrink a batch. */
static void below_limit_body(void *arg, uint32_t, int *failed)
{
    struct sched_run *run = arg;
    struct buf_test *test = &run->test;
    buf_pool *pool = test->pool;
    uint64_t id = 0;
    sched_fill(run, &id, failed);
    // Only hits, which take no frame: the pages resident now all turn dirty.
    uint32_t used = atomic_load_explicit(&pool->frames_used, memory_order_relaxed), n = 0;
    for (uint32_t i = 0; i < used; i++) {
        const buf_frame *resident = buf_frame_at(pool, i);
        if (buf_residency(atomic_load_explicit(&resident->state, memory_order_relaxed)) != BUF_VALID) continue;
        buf_frame *frame = nullptr;
        CN_CHECK(buf_test_fix(test, &run->db, atomic_load_explicit(&resident->page_id, memory_order_relaxed), 1,
                              BUF_EXCLUSIVE, &frame) == CN_OK);
        buf_mark_dirty(pool, frame);
        buf_unfix(pool, frame, BUF_EXCLUSIVE);
    }
    struct buf_stats stats = buf_test_stats(test);
    CN_CHECK(atomic_load_explicit(&pool->free_count, memory_order_relaxed) == 0 &&
             stats.frames_dirty == stats.frames_resident);
    buf_frame *held[BUF_BATCH];
    pool->clean_hand = 0;
    for (uint32_t i = 0; i < used && n < BUF_BATCH; i++) {
        buf_frame *frame = buf_frame_at(pool, i);
        if ((atomic_load_explicit(&frame->state, memory_order_relaxed) & BUF_DIRTY) == 0) continue;
        atomic_fetch_add_explicit(&frame->pins, 1, memory_order_relaxed);
        held[n++] = frame;
    }
    buf_frame *frame = nullptr;
    CN_CHECK(n == BUF_BATCH && buf_test_new(test, &run->db, id, 1, &frame) == CN_OK);
    if (frame != nullptr) buf_unfix(pool, frame, BUF_EXCLUSIVE);
    for (uint32_t i = 0; i < n; i++) buf_unpin(held[i]);
    // Other tasks hold 12 of the dirty frames at the hand exclusive.
    n = 0;
    for (uint32_t i = 0; i < used && n < BUF_PIN_MAX; i++) {
        buf_frame *dirty = buf_frame_at(pool, i);
        if ((atomic_load_explicit(&dirty->state, memory_order_relaxed) & BUF_DIRTY) == 0) continue;
        atomic_fetch_or_explicit(&dirty->latch, SCH_LATCH_EXCLUSIVE, memory_order_relaxed);
        held[n++] = dirty;
    }
    pool->clean_hand = 0;
    uint64_t written = buf_test_stats(test).pages_written;
    CN_CHECK(buf_clean_step(pool, BUF_BATCH) == CN_OK && buf_clean_step(pool, 0) == CN_OK);
    CN_CHECK(buf_test_stats(test).pages_written == written + BUF_BATCH);
    for (uint32_t i = 0; i < n; i++)
        atomic_fetch_and_explicit(&held[i]->latch, ~SCH_LATCH_EXCLUSIVE, memory_order_relaxed);
}

CN_TEST(s_buf_frame_below_pin_limit)
{
    static struct sched_run run;
    os_sim_reset(6);
    run = (struct sched_run){0};
    CN_CHECK(buf_test_start(&run.test, 1, 16ull << 20) == CN_OK);
    CN_CHECK(buf_test_file_open(&run.test, &run.db, "below_limit", false, BUF_TEST_SEED));
    CN_CHECK(buf_test_run(&run.test, 1, below_limit_body, &run));
    sched_close(&run);
}

/* A reserved stretch of a turn: takes n new pages, checks whether one more fails, gives them back. */
struct reserve_take {
    struct sched_run *run;
    const struct buf_test_file *file;
    uint64_t *id;
    uint32_t n;
    bool full;
    cn_status leave; /* what the stretch returns, as one that stops early */
    struct reserve_take *inner;
    mem_account inner_account;
};

static cn_status reserve_take_body(void *arg)
{
    struct reserve_take *take = arg;
    struct buf_test *test = &take->run->test;
    if (take->inner != nullptr)
        CN_TRY(
            buf_with_reserve(test->pool, take->inner->file->slot, take->inner_account, reserve_take_body, take->inner));
    buf_frame *taken[BUF_PIN_MAX], *extra = nullptr;
    uint32_t got = 0;
    cn_status status = CN_OK;
    while (got < take->n && status == CN_OK) {
        status = buf_test_new(test, take->file, (*take->id)++, 1, &taken[got]);
        got += status == CN_OK;
    }
    if (status == CN_OK && take->full && buf_test_new(test, take->file, (*take->id)++, 1, &extra) != CN_ERR_NO_FRAME)
        status = CN_ERR_INTERNAL;
    for (uint32_t i = 0; i < got; i++) buf_unfix(test->pool, taken[i], BUF_EXCLUSIVE);
    return status != CN_OK ? status : take->leave;
}

/* With every cache frame pinned by others, commit takes its 8 frames and checkpoint its 24, which come back to their
 * reserve once written and evicted and never serve the cache. The reserve ends with the call that asked for it, even
 * when the stretch stops early, and a nested call gives the outer one back. */
static void reserve_body(void *arg, uint32_t, int *failed)
{
    struct sched_run *run = arg;
    struct buf_test *test = &run->test;
    buf_pool *pool = test->pool;
    uint64_t id = 0;
    sched_fill(run, &id, failed);
    CN_CHECK(buf_clean_step(pool, BUF_BATCH) == CN_OK && buf_clean_step(pool, 0) == CN_OK);
    uint32_t pinned = sched_pin_all(pool, 1);
    buf_frame *frame = nullptr;
    CN_CHECK(atomic_load_explicit(&pool->free_count, memory_order_relaxed) == 0);
    CN_CHECK(buf_test_new(test, &run->db, id++, 1, &frame) == CN_ERR_NO_FRAME);
    struct reserve_take commit = {.run = run, .file = &run->db, .id = &id, .n = BUF_RESERVE_COMMIT, .full = true};
    for (uint32_t round = 0; round < 2; round++)
        CN_CHECK(buf_with_reserve(pool, run->db.slot, MEM_ACC_RES_COMMIT, reserve_take_body, &commit) == CN_OK);
    struct reserve_take ckpt = {.run = run, .file = &run->db, .id = &id, .n = BUF_PIN_MAX};
    CN_CHECK(buf_with_reserve(pool, run->db.slot, MEM_ACC_RES_CKPT, reserve_take_body, &ckpt) == CN_OK);
    struct reserve_take early = {.run = run, .file = &run->db, .id = &id, .n = 1, .leave = CN_ERR_IO};
    CN_CHECK(buf_with_reserve(pool, run->db.slot, MEM_ACC_RES_COMMIT, reserve_take_body, &early) == CN_ERR_IO);
    CN_CHECK(buf_test_new(test, &run->db, id++, 1, &frame) == CN_ERR_NO_FRAME);
    struct reserve_take outer = {.run = run,
                                 .file = &run->db,
                                 .id = &id,
                                 .n = BUF_RESERVE_COMMIT,
                                 .full = true,
                                 .inner = &ckpt,
                                 .inner_account = MEM_ACC_RES_CKPT};
    CN_CHECK(buf_with_reserve(pool, run->db.slot, MEM_ACC_RES_COMMIT, reserve_take_body, &outer) == CN_OK);
    CN_CHECK(buf_test_new(test, &run->db, id++, 1, &frame) == CN_ERR_NO_FRAME);
    // A second database has reserves of its own; the first one's never serve its pages.
    struct reserve_take cross = {.run = run, .file = &run->other, .id = &id, .n = 1};
    CN_CHECK(buf_with_reserve(pool, run->db.slot, MEM_ACC_RES_COMMIT, reserve_take_body, &cross) == CN_ERR_NO_FRAME);
    struct reserve_take own = {.run = run, .file = &run->other, .id = &id, .n = BUF_RESERVE_COMMIT, .full = true};
    CN_CHECK(buf_with_reserve(pool, run->other.slot, MEM_ACC_RES_COMMIT, reserve_take_body, &own) == CN_OK);
    buf_discard_file(pool, run->other.slot);
    CN_CHECK(atomic_load_explicit(&pool->reserve_frames, memory_order_relaxed) ==
             BUF_RESERVE_COMMIT + BUF_RESERVE_CKPT);
    CN_CHECK(sched_pin_all(pool, -1) == pinned);
}

CN_TEST(u_buf_reserve_frames)
{
    static struct sched_run run;
    os_sim_reset(7);
    run = (struct sched_run){0};
    CN_CHECK(buf_test_start(&run.test, 1, 16ull << 20) == CN_OK);
    CN_CHECK(buf_test_file_open(&run.test, &run.db, "reserve", false, BUF_TEST_SEED));
    CN_CHECK(buf_test_file_open(&run.test, &run.other, "reserve_other", false, BUF_TEST_SEED));
    CN_CHECK(buf_test_run(&run.test, 1, reserve_body, &run));
    buf_test_file_close(&run.other);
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

enum : uint32_t { TWO_PAGES = 64 };

static void two_setup_body(void *arg, uint32_t, int *failed)
{
    struct sched_run *run = arg;
    buf_epoch_set(run->test.pool, run->db.slot, 1);
    for (uint64_t id = 1; id <= TWO_PAGES; id++) {
        buf_frame *frame = nullptr;
        CN_CHECK(buf_test_new(&run->test, &run->db, id, (uint8_t)id, &frame) == CN_OK);
        buf_unfix(run->test.pool, frame, BUF_EXCLUSIVE);
    }
}

static void two_clean_body(void *arg, uint32_t, int *failed)
{
    struct sched_run *run = arg;
    while (buf_test_stats(&run->test).frames_dirty != 0) CN_CHECK(buf_clean_step(run->test.pool, BUF_BATCH) == CN_OK);
    CN_CHECK(buf_clean_step(run->test.pool, 0) == CN_OK);
}

static void two_check_body(void *arg, uint32_t, int *failed)
{
    struct sched_run *run = arg;
    for (uint64_t id = 1; id <= TWO_PAGES; id++) CN_CHECK(buf_test_disk_fill(&run->test, &run->db, id) == (int)id);
}

/* Two tasks clean the same pages at once: no batch reuses a copy that a write in flight still reads. */
CN_TEST(s_buf_two_cleaners)
{
    static struct sched_run run;
    for (uint64_t seed = 1; seed <= 100; seed++) {
        CN_CHECK(sched_open(&run, seed, 2, "two_cleaners") == CN_OK);
        CN_CHECK(buf_test_run(&run.test, 1, two_setup_body, &run));
        CN_CHECK(buf_test_run(&run.test, 2, two_clean_body, &run));
        CN_CHECK(buf_test_run(&run.test, 1, two_check_body, &run));
        sched_close(&run);
    }
}

/* Temp page 1 is on disk with fill 1, then rewritten with fill 2 by a write that fails: the cache holds the only good
 * copy, as a lost page, and it is the one resident frame. */
static void lost_setup_body(void *arg, uint32_t, int *failed)
{
    struct sched_run *run = arg;
    struct buf_test *test = &run->test;
    buf_frame *frame = nullptr;
    CN_CHECK(buf_test_put(test, &run->other, 1, 0, 1) == CN_OK);
    CN_CHECK(buf_test_new(test, &run->other, 1, 2, &frame) == CN_OK);
    buf_unfix(test->pool, frame, BUF_EXCLUSIVE);
    os_sim_fail_nth(OS_SIM_CALL_WRITE, os_sim_calls(OS_SIM_CALL_WRITE) + 1, OS_SIM_FAIL, CN_ERR_DISK_FULL, false);
    CN_CHECK(buf_clean_step(test->pool, BUF_BATCH) == CN_OK && buf_clean_step(test->pool, 0) == CN_OK);
    CN_CHECK(buf_test_stats(test).frames_resident == 1);
}

/* Task 0 prefetches page 1 while task 1 evicts the lost page for a database caller. */
static void lost_race_body(void *arg, uint32_t index, int *)
{
    struct sched_run *run = arg;
    if (index == 0) {
        buf_prefetch(run->test.pool, run->other.slot, &(fmt_pref){1, 0}, 1);
        return;
    }
    buf_frame *frame = buf_frame_take_lost(run->test.pool);
    if (frame != nullptr) buf_frame_free(run->test.pool, frame);
}

static void lost_check_body(void *arg, uint32_t, int *failed)
{
    struct sched_run *run = arg;
    struct buf_test *test = &run->test;
    buf_frame *frame = nullptr;
    cn_status status = buf_test_fix(test, &run->other, 1, 0, BUF_SHARED, &frame);
    if (frame != nullptr) {
        run->turns += buf_data(frame)[BUF_TEST_FILL_AT] == 1;
        buf_unfix(test->pool, frame, BUF_SHARED);
    }
    CN_CHECK(status == CN_ERR_DISK_FULL);
}

static void lost_discard_body(void *arg, uint32_t, int *)
{
    struct sched_run *run = arg;
    buf_discard_file(run->test.pool, run->other.slot);
}

/* A prefetch never links a temp page once a lost page of its file was evicted: the disk holds a stale image. */
CN_TEST(s_buf_prefetch_lost_race)
{
    static struct sched_run run;
    uint32_t stale = 0, broken = 0;
    for (uint64_t seed = 1; seed <= 200; seed++) {
        // Every seed closes what it opened, so a failure stays in this test.
        if (sched_open(&run, seed, 2, "prefetch_lost") != CN_OK) {
            broken++;
            break;
        }
        bool opened = buf_test_file_open(&run.test, &run.other, "prefetch_lost_temp", true, BUF_TEST_SEED);
        bool ran = opened && buf_test_run(&run.test, 1, lost_setup_body, &run) &&
                   buf_test_run(&run.test, 2, lost_race_body, &run);
        broken += !(ran && buf_test_run(&run.test, 1, lost_check_body, &run));
        stale += run.turns;
        if (opened) (void)buf_test_run(&run.test, 1, lost_discard_body, &run);
        buf_test_file_close(&run.other);
        sched_close(&run);
    }
    CN_CHECK(broken == 0 && stale == 0);
}

/* A page made and unfixed is resident: fixing it again in each mode is a hit and reads the clock not once. */
static void hit_clock_body(void *arg, uint32_t, int *failed)
{
    struct sched_run *run = arg;
    buf_pool *pool = run->test.pool;
    buf_frame *frame = nullptr;
    buf_epoch_set(pool, run->db.slot, 1);
    CN_CHECK(buf_test_new(&run->test, &run->db, 1, 0, &frame) == CN_OK);
    buf_unfix(pool, frame, BUF_EXCLUSIVE);
    for (enum buf_mode mode = BUF_PIN; mode <= BUF_EXCLUSIVE; mode++) {
        uint64_t reads = os_sim_clock_reads();
        CN_CHECK(buf_test_fix(&run->test, &run->db, 1, 1, mode, &frame) == CN_OK);
        CN_CHECK(os_sim_clock_reads() == reads);
        buf_unfix(pool, frame, mode);
    }
}

CN_TEST(u_buf_hit_no_clock)
{
    static struct sched_run run;
    os_sim_reset(11);
    run = (struct sched_run){0};
    CN_CHECK(buf_test_start(&run.test, 1, 16ull << 20) == CN_OK);
    CN_CHECK(buf_test_file_open(&run.test, &run.db, "hit_clock", false, BUF_TEST_SEED));
    CN_CHECK(buf_test_run(&run.test, 1, hit_clock_body, &run));
    sched_close(&run);
}
