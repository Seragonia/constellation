/* Cleaning and flushing: writes from stable copies with no latch held, frozen pages under buf_flush_gen, one claim per
 * write, and cache slabs given back to admissions and taken again. */
#include "buf_test.h"

struct clean_run {
    struct buf_test test;
    struct buf_test_file db;
    uint32_t rounds;
    uint64_t page_id;
    uint64_t written;
    _Atomic uint32_t anomalies;
};

static cn_status clean_open(struct clean_run *run, const char *name, uint32_t n_workers)
{
    *run = (struct clean_run){0};
    CN_TRY(buf_test_start(&run->test, n_workers, 64ull << 20));
    return buf_test_file_open(&run->test, &run->db, name, false, BUF_TEST_SEED) ? CN_OK : CN_ERR_IO;
}

static void clean_close_body(void *arg, uint32_t, int *)
{
    struct clean_run *run = arg;
    buf_discard_file(run->test.pool, run->db.slot);
}

static void clean_close(struct clean_run *run)
{
    (void)buf_test_run(&run->test, 1, clean_close_body, run);
    buf_test_file_close(&run->db);
    buf_test_stop(&run->test);
}

/* Fixes the page exclusive, sets its body to fill and marks it dirty. */
static cn_status clean_modify(struct clean_run *run, uint64_t page_id, uint64_t write_gen, uint8_t fill)
{
    buf_frame *frame = nullptr;
    CN_TRY(buf_test_fix(&run->test, &run->db, page_id, write_gen, BUF_EXCLUSIVE, &frame));
    memset(buf_data(frame) + FMT_PAGE_HDR_BYTES, fill, FMT_PAGE_SIZE - FMT_PAGE_HDR_BYTES);
    buf_mark_dirty(run->test.pool, frame);
    buf_unfix(run->test.pool, frame, BUF_EXCLUSIVE);
    return CN_OK;
}

static void clean_no_latch_body(void *arg, uint32_t, int *failed)
{
    struct clean_run *run = arg;
    struct buf_test *test = &run->test;
    buf_epoch_set(test->pool, run->db.slot, 1);
    buf_frame *frame = nullptr;
    CN_CHECK(buf_test_new(test, &run->db, 5, 1, &frame) == CN_OK);
    if (strcmp(buf_test_mode(), "latched") == 0) (void)buf_clean_step(test->pool, BUF_BATCH); // traps
    buf_unfix(test->pool, frame, BUF_EXCLUSIVE);
    CN_CHECK(buf_clean_step(test->pool, BUF_BATCH) == CN_OK);
    CN_CHECK(buf_test_stats(test).frames_dirty == 0);
    // Clean but written, or clean but pinned, the frame stays.
    CN_CHECK(!buf_test_evicts(test->pool, run->db.slot, 5));
    // Changed while its write is in flight: the completion leaves it dirty and the next batch writes it again.
    CN_CHECK(clean_modify(run, 5, 1, 2) == CN_OK);
    CN_CHECK(buf_clean_step(test->pool, BUF_BATCH) == CN_OK);
    CN_CHECK(buf_clean_step(test->pool, 0) == CN_OK);
    struct buf_stats stats = buf_test_stats(test);
    CN_CHECK(stats.pages_written == 2 && stats.frames_dirty == 0);
    CN_CHECK(buf_test_disk_fill(test, &run->db, 5) == 2);
    CN_CHECK(buf_test_fix(test, &run->db, 5, 1, BUF_PIN, &frame) == CN_OK);
    CN_CHECK(!buf_test_evicts(test->pool, run->db.slot, 5));
    buf_unfix(test->pool, frame, BUF_PIN);
    CN_CHECK(buf_test_evicts(test->pool, run->db.slot, 5));
}

CN_TEST(u_buf_clean_no_latch)
{
    static struct clean_run run;
    if (strcmp(buf_test_mode(), "") == 0) CN_CHECK(buf_test_child("u_buf_clean_no_latch", "latched") != 0);
    CN_CHECK(clean_open(&run, "clean_no_latch", 1) == CN_OK);
    CN_CHECK(buf_test_run(&run.test, 1, clean_no_latch_body, &run));
    clean_close(&run);
}

/* The frozen image reaches the disk whether the older cleaner write completes before or during the flush. */
static void flush_inflight_body(void *arg, uint32_t, int *failed)
{
    struct clean_run *run = arg;
    struct buf_test *test = &run->test;
    for (uint32_t before = 0; before < 2; before++) {
        uint64_t page_id = 7 + before, gen = buf_epoch(test->pool, run->db.slot);
        buf_frame *frame = nullptr;
        CN_CHECK(buf_test_new(test, &run->db, page_id, 1, &frame) == CN_OK);
        buf_unfix(test->pool, frame, BUF_EXCLUSIVE);
        CN_CHECK(buf_clean_step(test->pool, BUF_BATCH) == CN_OK);
        CN_CHECK(clean_modify(run, page_id, gen, 2) == CN_OK);
        buf_epoch_advance(test->pool, run->db.slot);
        if (before == 1) CN_CHECK(buf_clean_step(test->pool, 0) == CN_OK);
        // A page of the new epoch stays dirty: the flush writes only frozen ones.
        CN_CHECK(buf_test_new(test, &run->db, 100 + before, 3, &frame) == CN_OK);
        buf_unfix(test->pool, frame, BUF_EXCLUSIVE);
        uint64_t written = buf_test_stats(test).pages_written;
        CN_CHECK(buf_flush_gen(test->pool, run->db.slot, gen) == CN_OK);
        struct buf_stats stats = buf_test_stats(test);
        CN_CHECK(stats.frames_dirty == 1 && stats.pages_written == written + 1 + (before == 0));
        CN_CHECK(buf_pages_detach(test->pool, run->db.slot, 100 + before, 1));
        CN_CHECK(buf_test_disk_fill(test, &run->db, page_id) == 2);
        // Nothing older is dirty, so a second flush writes nothing.
        CN_CHECK(buf_flush_gen(test->pool, run->db.slot, gen) == CN_OK);
        CN_CHECK(buf_test_stats(test).pages_written == stats.pages_written);
    }
}

CN_TEST(u_buf_flush_gen_inflight)
{
    static struct clean_run run;
    CN_CHECK(clean_open(&run, "flush_inflight", 1) == CN_OK);
    CN_CHECK(buf_test_run(&run.test, 1, flush_inflight_body, &run));
    clean_close(&run);
}

static void claim_setup_body(void *arg, uint32_t, int *failed)
{
    struct clean_run *run = arg;
    struct buf_test *test = &run->test;
    if (run->page_id != 0) CN_CHECK(buf_test_disk_fill(test, &run->db, run->page_id) == (uint8_t)run->page_id);
    run->page_id++;
    buf_frame *frame = nullptr;
    CN_CHECK(buf_test_new(test, &run->db, run->page_id, (uint8_t)run->page_id, &frame) == CN_OK);
    buf_unfix(test->pool, frame, BUF_EXCLUSIVE);
    buf_epoch_advance(test->pool, run->db.slot);
    run->written = buf_test_stats(test).pages_written;
}

/* Two cleaners and a flush race for the page; afterwards exactly one write happened. */
static void claim_race_body(void *arg, uint32_t index, int *failed)
{
    struct clean_run *run = arg;
    struct buf_test *test = &run->test;
    if (index < 2) {
        CN_CHECK(buf_clean_step(test->pool, BUF_BATCH) == CN_OK);
        CN_CHECK(buf_clean_step(test->pool, 0) == CN_OK);
    } else {
        CN_CHECK(buf_flush_gen(test->pool, run->db.slot, buf_epoch(test->pool, run->db.slot) - 1) == CN_OK);
        CN_CHECK(buf_test_stats(test).frames_dirty == 0);
    }
}

CN_TEST(u_buf_claim_once)
{
    static struct clean_run run;
    CN_CHECK(clean_open(&run, "claim_once", 3) == CN_OK);
    for (uint32_t round = 0; round < 100; round++) {
        CN_CHECK(buf_test_run(&run.test, 1, claim_setup_body, &run));
        CN_CHECK(buf_test_run(&run.test, 3, claim_race_body, &run));
        CN_CHECK(buf_test_stats(&run.test).pages_written == run.written + 1);
    }
    clean_close(&run);
}

enum : uint32_t { ACCOUNT_SLABS = 4 };

/* Every frame in use is linked under its own key, and attached cache frames are either listed free or linked. */
static bool shrink_consistent(buf_pool *pool)
{
    uint32_t used = atomic_load_explicit(&pool->frames_used, memory_order_relaxed), linked = 0, listed = 0, cache = 0;
    for (uint32_t i = 0; i < used; i++) {
        buf_frame *frame = buf_frame_at(pool, i);
        uint32_t state = atomic_load_explicit(&frame->state, memory_order_relaxed);
        if (frame->data == nullptr && (state != BUF_FREE || frame->listed)) return false;
        if (frame->list == BUF_LIST_CACHE) listed += frame->listed;
        if (buf_residency(state) == BUF_FREE) continue;
        uint32_t file = atomic_load_explicit(&frame->file, memory_order_relaxed);
        uint64_t page_id = atomic_load_explicit(&frame->page_id, memory_order_relaxed);
        if (buf_lookup(pool, buf_bucket(pool, file, page_id), file, page_id) != frame) return false;
        linked++;
        cache += frame->list == BUF_LIST_CACHE;
    }
    return listed == atomic_load_explicit(&pool->free_count, memory_order_relaxed) &&
           linked == atomic_load_explicit(&pool->frames_resident, memory_order_relaxed) &&
           listed + cache == atomic_load_explicit(&pool->frames_attached, memory_order_relaxed);
}

/* Fills the cache with clean pages until it stops growing. */
static cn_status shrink_fill(struct clean_run *run, uint64_t first, uint64_t n)
{
    for (uint64_t id = first; id < first + n; id++) {
        buf_frame *frame = nullptr;
        CN_TRY(buf_test_new(&run->test, &run->db, id, (uint8_t)id, &frame));
        buf_unfix(run->test.pool, frame, BUF_EXCLUSIVE);
    }
    while (buf_test_stats(&run->test).frames_dirty != 0) CN_TRY(buf_clean_step(run->test.pool, BUF_BATCH));
    return buf_clean_step(run->test.pool, 0);
}

static void shrink_grow_body(void *arg, uint32_t, int *failed)
{
    struct clean_run *run = arg;
    struct buf_test *test = &run->test;
    buf_pool *pool = test->pool;
    struct mem_stats stats;
    mem_stats_read(test->runtime, &stats);
    uint64_t arena_pages = stats.arena_bytes / FMT_PAGE_SIZE;
    CN_CHECK(shrink_fill(run, 0, arena_pages) == CN_OK);
    uint32_t attached = atomic_load_explicit(&pool->frames_attached, memory_order_relaxed);
    CN_CHECK(shrink_consistent(pool) && attached < arena_pages && buf_test_stats(test).evictions > 0);

    // An admission larger than the free slabs asks the cache, which gives whole groups back at its next step.
    struct mem_admission queue = {0};
    mem_account account = 0;
    const uint32_t wanted = 100;
    // A pinned frame keeps the first cache group the release tries: the frames it took from that group go back.
    buf_frame *held = nullptr;
    uint32_t first = 0;
    while (buf_frame_at(pool, first)->list != BUF_LIST_CACHE) first += BUF_GROUP_FRAMES;
    buf_frame *middle = buf_frame_at(pool, first + BUF_GROUP_FRAMES / 2);
    CN_CHECK(buf_test_fix(test, &run->db, atomic_load_explicit(&middle->page_id, memory_order_relaxed), 0, BUF_PIN,
                          &held) == CN_OK);
    CN_CHECK(mem_admit(test->runtime, wanted, wanted, 0, &queue, &account) == CN_WAIT);
    CN_CHECK(mem_grant_shrink_request(test->runtime, MEM_ACC_CACHE) > 0);
    for (uint32_t step = 0; step < 4 && mem_admit(test->runtime, wanted, wanted, 0, &queue, &account) == CN_WAIT;
         step++)
        CN_CHECK(buf_clean_step(pool, 0) == CN_OK);
    CN_CHECK(account != 0 && mem_grant_shrink_request(test->runtime, MEM_ACC_CACHE) == 0);
    uint32_t shrunk = atomic_load_explicit(&pool->frames_attached, memory_order_relaxed);
    CN_CHECK(shrunk < attached && shrink_consistent(pool));
    buf_unfix(pool, held, BUF_PIN);
    mem_account_close(test->runtime, account);

    // The cache grows back into the freed slabs; every page still reads back as its own.
    CN_CHECK(shrink_fill(run, arena_pages, attached) == CN_OK);
    CN_CHECK(atomic_load_explicit(&pool->frames_attached, memory_order_relaxed) > shrunk && shrink_consistent(pool));
    for (uint64_t id = 0; id < arena_pages + attached; id += 97) {
        buf_frame *frame = nullptr;
        CN_CHECK(buf_test_fix(test, &run->db, id, 0, BUF_SHARED, &frame) == CN_OK);
        CN_CHECK(buf_data(frame)[BUF_TEST_FILL_AT] == (uint8_t)id);
        buf_unfix(pool, frame, BUF_SHARED);
    }
    CN_CHECK(shrink_consistent(pool));
}

CN_TEST(u_buf_shrink_grow)
{
    static struct clean_run run;
    CN_CHECK(clean_open(&run, "shrink_grow", 1) == CN_OK);
    CN_CHECK(buf_test_run(&run.test, 1, shrink_grow_body, &run));
    clean_close(&run);
}

/* The cache grows into every free slab with dirty pages, then an account of several slabs opens: the cache writes its
 * pages and gives whole groups back. */
static void account_dirty_body(void *arg, uint32_t, int *failed)
{
    struct clean_run *run = arg;
    struct buf_test *test = &run->test;
    buf_pool *pool = test->pool;
    uint64_t id = 0;
    for (; buf_test_stats(test).evictions == 0; id++) {
        buf_frame *frame = nullptr;
        CN_CHECK(buf_test_new(test, &run->db, id, (uint8_t)id, &frame) == CN_OK);
        buf_unfix(pool, frame, BUF_EXCLUSIVE);
    }
    const uint32_t attached = atomic_load_explicit(&pool->frames_attached, memory_order_relaxed);
    CN_CHECK(buf_test_stats(test).frames_dirty * 10 > (uint64_t)attached * 9);
    mem_account account = 0;
    CN_CHECK(mem_account_open(test->runtime, ACCOUNT_SLABS, ACCOUNT_SLABS, &account) == CN_ERR_MEMORY_LIMIT);
    CN_CHECK(buf_account_open(pool, ACCOUNT_SLABS, ACCOUNT_SLABS, &account) == CN_OK);
    CN_CHECK(atomic_load_explicit(&pool->frames_attached, memory_order_relaxed) + ACCOUNT_SLABS * BUF_GROUP_FRAMES <=
             attached);
    CN_CHECK(shrink_consistent(pool));
    mem_account_close(test->runtime, account);
    for (uint64_t page = 0; page < id; page += 97) {
        buf_frame *frame = nullptr;
        CN_CHECK(buf_test_fix(test, &run->db, page, 0, BUF_SHARED, &frame) == CN_OK);
        CN_CHECK(buf_data(frame)[BUF_TEST_FILL_AT] == (uint8_t)page);
        buf_unfix(pool, frame, BUF_SHARED);
    }
}

CN_TEST(u_buf_account_open_dirty)
{
    static struct clean_run run;
    run = (struct clean_run){0};
    CN_CHECK(buf_test_start(&run.test, 1, 16ull << 20) == CN_OK);
    CN_CHECK(buf_test_file_open(&run.test, &run.db, "account_dirty", false, BUF_TEST_SEED));
    CN_CHECK(buf_test_run(&run.test, 1, account_dirty_body, &run));
    clean_close(&run);
}

enum : uint32_t { READ_ROUNDS = 8 };

/* Dirty pages fill the cache. Without a checkpoint, the cleaner must still make room for a recurring read set. */
static void dirty_read_body(void *arg, uint32_t, int *failed)
{
    struct clean_run *run = arg;
    struct buf_test *test = &run->test;
    buf_pool *pool = test->pool;
    const uint64_t dirty_at = (16ull << 20) / FMT_PAGE_SIZE;
    uint64_t id = dirty_at;
    for (; buf_test_stats(test).evictions == 0; id++) {
        buf_frame *frame = nullptr;
        CN_CHECK(buf_test_new(test, &run->db, id, (uint8_t)id, &frame) == CN_OK);
        buf_unfix(pool, frame, BUF_EXCLUSIVE);
    }
    const uint32_t attached = atomic_load_explicit(&pool->frames_attached, memory_order_relaxed);
    const uint32_t set = attached / 4;
    CN_CHECK(buf_test_stats(test).frames_dirty * 10 > (uint64_t)attached * 9);
    for (uint64_t page = 0; page < set; page++) CN_CHECK(buf_test_put(test, &run->db, page, 0, (uint8_t)page) == CN_OK);
    uint64_t misses = 0;
    for (uint32_t round = 0; round < READ_ROUNDS; round++) {
        uint64_t before = buf_test_stats(test).misses;
        for (uint64_t page = 0; page < set; page++) {
            buf_frame *frame = nullptr;
            CN_CHECK(buf_test_fix(test, &run->db, page, 0, BUF_SHARED, &frame) == CN_OK);
            CN_CHECK(buf_data(frame)[BUF_TEST_FILL_AT] == (uint8_t)page);
            buf_unfix(pool, frame, BUF_SHARED);
        }
        misses = buf_test_stats(test).misses - before;
    }
    // Without the batches, the clean frames stay one batch's worth and every read of the cycle misses.
    CN_CHECK(misses * 10 < set);
    // The dirty pages still read back as written.
    for (uint64_t page = dirty_at; page < id; page += 97) {
        buf_frame *frame = nullptr;
        CN_CHECK(buf_test_fix(test, &run->db, page, 0, BUF_SHARED, &frame) == CN_OK);
        CN_CHECK(buf_data(frame)[FMT_PAGE_HDR_BYTES] == (uint8_t)page);
        buf_unfix(pool, frame, BUF_SHARED);
    }
}

static void dirty_read(const char *name, bool temp, int *failed)
{
    static struct clean_run run;
    run = (struct clean_run){0};
    CN_CHECK(buf_test_start(&run.test, 1, 16ull << 20) == CN_OK);
    CN_CHECK(buf_test_file_open(&run.test, &run.db, name, temp, BUF_TEST_SEED));
    CN_CHECK(buf_test_run(&run.test, 1, dirty_read_body, &run));
    clean_close(&run);
}

CN_TEST(u_buf_temp_dirty_clean)
{
    dirty_read("temp_dirty", true, failed);
}

CN_TEST(u_buf_db_dirty_clean)
{
    dirty_read("db_dirty", false, failed);
}
