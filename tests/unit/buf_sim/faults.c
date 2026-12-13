/* Failed transfers on os_sim: reads that fail or come back damaged, database writes that fail and halt the file, and
 * temp writes that fail one page. */
#include "buf_test.h"
#include "os_sim.h"

struct fault_run {
    struct buf_test test;
    struct buf_test_file db;
    struct buf_test_file temp;
    struct buf_test_file other;
};

/* Arms fault on the next read or write. */
static void fault_next(uint32_t call_class, enum os_sim_fault fault)
{
    os_sim_fail_nth(call_class, os_sim_calls(call_class) + 1, fault, CN_ERR_IO, false);
}

static void read_fail_body(void *arg, uint32_t, int *failed)
{
    struct fault_run *run = arg;
    struct buf_test *test = &run->test;
    for (uint64_t id = 1; id <= 2; id++) CN_CHECK(buf_test_put(test, &run->db, id, 0, (uint8_t)id) == CN_OK);
    static const struct {
        enum os_sim_fault fault;
        cn_status status;
    } cases[] = {{OS_SIM_FAIL, CN_ERR_IO},
                 {OS_SIM_SHORT, CN_ERR_IO},
                 {OS_SIM_ZERO, CN_ERR_IO},
                 {OS_SIM_FLIP, CN_ERR_CORRUPT_PAGE}};
    buf_frame *frame = nullptr;
    uint64_t read = 0;
    for (uint32_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        // A failed read caches nothing: the next fix reads the page again and gets it.
        fault_next(OS_SIM_CALL_READ, cases[i].fault);
        CN_CHECK(buf_test_fix(test, &run->db, 1, 0, BUF_SHARED, &frame) == cases[i].status && frame == nullptr);
        CN_CHECK(buf_test_stats(test).pages_read == read);
        CN_CHECK(buf_test_fix(test, &run->db, 1, 0, BUF_SHARED, &frame) == CN_OK);
        CN_CHECK(buf_data(frame)[BUF_TEST_FILL_AT] == 1);
        buf_unfix(test->pool, frame, BUF_SHARED);
        CN_CHECK(buf_test_stats(test).pages_read == ++read);
        CN_CHECK(buf_pages_detach(test->pool, run->db.slot, 1, 1));
    }
    // A fix waiting on a read-ahead gets the read's error, and a later fix reads again.
    fault_next(OS_SIM_CALL_READ, OS_SIM_FAIL);
    buf_prefetch(test->pool, run->db.slot, &(fmt_pref){2, 0}, 1);
    CN_CHECK(buf_test_fix(test, &run->db, 2, 0, BUF_SHARED, &frame) == CN_ERR_IO);
    CN_CHECK(buf_test_fix(test, &run->db, 2, 0, BUF_SHARED, &frame) == CN_OK);
    buf_unfix(test->pool, frame, BUF_SHARED);
    // A scanner's pin on the failed frame does not keep its error: the next fix reads again.
    CN_CHECK(buf_pages_detach(test->pool, run->db.slot, 1, 1));
    fault_next(OS_SIM_CALL_READ, OS_SIM_FAIL);
    CN_CHECK(buf_test_fix(test, &run->db, 1, 0, BUF_SHARED, &frame) == CN_ERR_IO);
    buf_frame *doomed = buf_test_lookup(test->pool, run->db.slot, 1);
    CN_CHECK(doomed != nullptr);
    atomic_fetch_add_explicit(&doomed->pins, 1, memory_order_relaxed);
    cn_status again = buf_test_fix(test, &run->db, 1, 0, BUF_SHARED, &frame);
    atomic_fetch_sub_explicit(&doomed->pins, 1, memory_order_relaxed);
    CN_CHECK(again == CN_OK && frame == doomed);
    if (again == CN_OK) buf_unfix(test->pool, frame, BUF_SHARED);
    // A refused submission fails the read the same way.
    fault_next(OS_SIM_CALL_PORT, OS_SIM_FAIL);
    CN_CHECK(buf_test_fix(test, &run->db, 3, 0, BUF_SHARED, &frame) == CN_ERR_IO);
    buf_discard_file(test->pool, run->db.slot);
}

CN_TEST(f_buf_read_fail)
{
    static struct fault_run run;
    os_sim_reset(1);
    CN_CHECK(buf_test_start(&run.test, 1, 64ull << 20) == CN_OK);
    CN_CHECK(buf_test_file_open(&run.test, &run.db, "read_fail", false, BUF_TEST_SEED));
    CN_CHECK(buf_test_run(&run.test, 1, read_fail_body, &run));
    buf_test_file_close(&run.db);
    buf_test_stop(&run.test);
}

static void extent_body(void *arg, uint32_t, int *failed)
{
    struct fault_run *run = arg;
    struct buf_test *test = &run->test;
    fmt_pref pages[BUF_BATCH];
    for (uint32_t i = 0; i < BUF_BATCH; i++) {
        pages[i] = (fmt_pref){i, 0};
        CN_CHECK(buf_test_put(test, &run->temp, i, 0, (uint8_t)i) == CN_OK);
    }
    uint64_t before = os_sim_calls(OS_SIM_CALL_READ);
    buf_prefetch(test->pool, run->temp.slot, pages, BUF_BATCH);
    for (uint32_t i = 0; i < BUF_BATCH; i++) {
        buf_frame *frame = nullptr;
        CN_CHECK(buf_test_fix(test, &run->temp, i, 0, BUF_SHARED, &frame) == CN_OK);
        CN_CHECK(buf_data(frame)[BUF_TEST_FILL_AT] == i);
        buf_unfix(test->pool, frame, BUF_SHARED);
    }
    CN_CHECK(os_sim_calls(OS_SIM_CALL_READ) == before + 1);
    buf_discard_file(test->pool, run->temp.slot);
}

CN_TEST(u_buf_temp_extent)
{
    static struct fault_run run;
    os_sim_reset(1);
    CN_CHECK(buf_test_start(&run.test, 1, 64ull << 20) == CN_OK);
    CN_CHECK(buf_test_file_open(&run.test, &run.temp, "extent", true, BUF_TEST_SEED));
    CN_CHECK(buf_test_run(&run.test, 1, extent_body, &run));
    buf_test_file_close(&run.temp);
    buf_test_stop(&run.test);
}

static void write_fail_body(void *arg, uint32_t, int *failed)
{
    struct fault_run *run = arg;
    struct buf_test *test = &run->test;
    buf_epoch_set(test->pool, run->db.slot, 1);
    buf_frame *frame = nullptr;
    CN_CHECK(buf_test_new(test, &run->db, 5, 5, &frame) == CN_OK);
    buf_unfix(test->pool, frame, BUF_EXCLUSIVE);
    fault_next(OS_SIM_CALL_WRITE, OS_SIM_FAIL);
    CN_CHECK(buf_clean_step(test->pool, BUF_BATCH) == CN_OK);
    // The page changes again while its failing write is in flight: it counts as one dirty page.
    CN_CHECK(buf_test_fix(test, &run->db, 5, 1, BUF_EXCLUSIVE, &frame) == CN_OK);
    buf_mark_dirty(test->pool, frame);
    buf_unfix(test->pool, frame, BUF_EXCLUSIVE);
    CN_CHECK(buf_clean_step(test->pool, 0) == CN_OK);
    // The page stays dirty and resident for as long as the pool lives; the file takes no new write.
    struct buf_stats stats = buf_test_stats(test);
    CN_CHECK(stats.frames_dirty == 1 && stats.pages_written == 0);
    CN_CHECK(buf_test_new(test, &run->db, 6, 6, &frame) == CN_ERR_IO_HALTED && frame == nullptr);
    uint64_t writes = os_sim_calls(OS_SIM_CALL_WRITE);
    CN_CHECK(buf_clean_step(test->pool, BUF_BATCH) == CN_OK && buf_clean_step(test->pool, 0) == CN_OK);
    CN_CHECK(os_sim_calls(OS_SIM_CALL_WRITE) == writes);
    buf_epoch_advance(test->pool, run->db.slot);
    CN_CHECK(buf_flush_gen(test->pool, run->db.slot, 1) == CN_ERR_IO_HALTED);
    CN_CHECK(os_sim_calls(OS_SIM_CALL_WRITE) == writes);
    CN_CHECK(buf_try_fix_resident(test->pool, run->db.slot, (fmt_pref){5, 1}, BUF_SHARED, &frame));
    CN_CHECK(buf_data(frame)[BUF_TEST_FILL_AT] == 5);
    buf_unfix(test->pool, frame, BUF_SHARED);

    // A temp file's failed write loses that page: its fixes and the file's new pages get the write's status until the
    // statement drops the page; then the file writes again. The file's other pages are still read.
    CN_CHECK(buf_test_new(test, &run->temp, 4, 4, &frame) == CN_OK);
    buf_unfix(test->pool, frame, BUF_EXCLUSIVE);
    CN_CHECK(buf_clean_step(test->pool, BUF_BATCH) == CN_OK && buf_clean_step(test->pool, 0) == CN_OK);
    CN_CHECK(buf_test_evicts(test->pool, run->temp.slot, 4));
    CN_CHECK(buf_test_new(test, &run->temp, 1, 1, &frame) == CN_OK);
    buf_unfix(test->pool, frame, BUF_EXCLUSIVE);
    os_sim_fail_nth(OS_SIM_CALL_WRITE, os_sim_calls(OS_SIM_CALL_WRITE) + 1, OS_SIM_FAIL, CN_ERR_DISK_FULL, false);
    CN_CHECK(buf_clean_step(test->pool, BUF_BATCH) == CN_OK && buf_clean_step(test->pool, 0) == CN_OK);
    CN_CHECK(buf_test_fix(test, &run->temp, 1, 0, BUF_SHARED, &frame) == CN_ERR_DISK_FULL && frame == nullptr);
    CN_CHECK(!buf_test_evicts(test->pool, run->temp.slot, 1));
    CN_CHECK(buf_test_new(test, &run->temp, 2, 2, &frame) == CN_ERR_DISK_FULL);
    uint64_t reads = os_sim_calls(OS_SIM_CALL_READ);
    buf_prefetch(test->pool, run->temp.slot, &(fmt_pref){4, 0}, 1);
    CN_CHECK(os_sim_calls(OS_SIM_CALL_READ) == reads + 1);
    CN_CHECK(buf_test_fix(test, &run->temp, 4, 0, BUF_SHARED, &frame) == CN_OK);
    if (frame != nullptr) buf_unfix(test->pool, frame, BUF_SHARED);
    CN_CHECK(buf_test_stats(test).pages_read == 1);
    CN_CHECK(buf_pages_detach(test->pool, run->temp.slot, 4, 1));
    CN_CHECK(buf_test_fix(test, &run->temp, 4, 0, BUF_SHARED, &frame) == CN_OK);
    if (frame != nullptr) buf_unfix(test->pool, frame, BUF_SHARED);
    // The owner reads the lost page from its frame before it drops it.
    CN_CHECK(!buf_fix_lost(test->pool, run->temp.slot, 4, &frame) && frame == nullptr);
    CN_CHECK(buf_fix_lost(test->pool, run->temp.slot, 1, &frame) && buf_data(frame)[BUF_TEST_FILL_AT] == 1);
    CN_CHECK(!buf_pages_detach(test->pool, run->temp.slot, 1, 1));
    if (frame != nullptr) buf_unfix(test->pool, frame, BUF_PIN);
    CN_CHECK(buf_pages_detach(test->pool, run->temp.slot, 1, 1));
    CN_CHECK(buf_test_new(test, &run->temp, 2, 2, &frame) == CN_OK);
    buf_unfix(test->pool, frame, BUF_EXCLUSIVE);
    CN_CHECK(buf_clean_step(test->pool, BUF_BATCH) == CN_OK && buf_clean_step(test->pool, 0) == CN_OK);
    CN_CHECK(buf_test_disk_fill(test, &run->temp, 2) == 2);
    CN_CHECK(buf_test_new(test, &run->temp, 1, 3, &frame) == CN_OK);
    buf_unfix(test->pool, frame, BUF_EXCLUSIVE);
    CN_CHECK(buf_clean_step(test->pool, BUF_BATCH) == CN_OK && buf_clean_step(test->pool, 0) == CN_OK);
    CN_CHECK(buf_test_disk_fill(test, &run->temp, 1) == 3);

    // A short write is a failed one; when it fails while buf_flush_gen waits for it, the flush writes nothing more.
    buf_epoch_set(test->pool, run->other.slot, 1);
    CN_CHECK(buf_test_new(test, &run->other, 1, 1, &frame) == CN_OK);
    buf_unfix(test->pool, frame, BUF_EXCLUSIVE);
    fault_next(OS_SIM_CALL_WRITE, OS_SIM_SHORT);
    CN_CHECK(buf_clean_step(test->pool, BUF_BATCH) == CN_OK);
    buf_epoch_advance(test->pool, run->other.slot);
    writes = os_sim_calls(OS_SIM_CALL_WRITE);
    CN_CHECK(buf_flush_gen(test->pool, run->other.slot, 1) == CN_ERR_IO_HALTED);
    CN_CHECK(os_sim_calls(OS_SIM_CALL_WRITE) == writes && buf_test_stats(test).frames_dirty == 2);
    CN_CHECK(buf_test_new(test, &run->other, 2, 2, &frame) == CN_ERR_IO_HALTED);
    buf_discard_file(test->pool, run->other.slot);
    buf_discard_file(test->pool, run->temp.slot);
    buf_discard_file(test->pool, run->db.slot);
    CN_CHECK(buf_test_stats(test).frames_dirty == 0);

    // The halted slot, bound to another file, writes again.
    uint8_t halted = run->db.slot;
    buf_test_file_close(&run->db);
    CN_CHECK(buf_test_file_open(test, &run->db, "write_again", false, BUF_TEST_SEED) && run->db.slot == halted);
    CN_CHECK(buf_test_new(test, &run->db, 1, 1, &frame) == CN_OK);
    buf_unfix(test->pool, frame, BUF_EXCLUSIVE);
    CN_CHECK(buf_clean_step(test->pool, BUF_BATCH) == CN_OK && buf_clean_step(test->pool, 0) == CN_OK);
    CN_CHECK(buf_test_disk_fill(test, &run->db, 1) == 1);
    buf_discard_file(test->pool, run->db.slot);
}

CN_TEST(f_buf_write_fail_halts)
{
    static struct fault_run run;
    os_sim_reset(2);
    CN_CHECK(buf_test_start(&run.test, 1, 64ull << 20) == CN_OK);
    CN_CHECK(buf_test_file_open(&run.test, &run.db, "write_fail", false, BUF_TEST_SEED));
    CN_CHECK(buf_test_file_open(&run.test, &run.temp, "write_fail_temp", true, BUF_TEST_SEED));
    CN_CHECK(buf_test_file_open(&run.test, &run.other, "write_short", false, BUF_TEST_SEED));
    CN_CHECK(buf_test_run(&run.test, 1, write_fail_body, &run));
    buf_test_file_close(&run.db);
    buf_test_file_close(&run.temp);
    buf_test_file_close(&run.other);
    buf_test_stop(&run.test);
}

/* A full temp volume ends a spill with its status; database callers still get frames, from the lost pages. */
static void disk_full_body(void *arg, uint32_t, int *failed)
{
    struct fault_run *run = arg;
    struct buf_test *test = &run->test;
    buf_pool *pool = test->pool;
    CN_CHECK(buf_test_put(test, &run->db, 1, 0, 7) == CN_OK);
    os_sim_disk_limit(2ull * FMT_PAGE_SIZE);
    buf_frame *frame = nullptr;
    cn_status status = CN_OK;
    uint64_t id = 1;
    for (; id < 100000 && status == CN_OK; id++) {
        status = buf_test_new(test, &run->temp, id, 1, &frame);
        if (status == CN_OK) buf_unfix(pool, frame, BUF_EXCLUSIVE);
    }
    CN_CHECK(status == CN_ERR_DISK_FULL && buf_test_stats(test).frames_dirty == 0);
    CN_CHECK(buf_test_fix(test, &run->db, 1, 0, BUF_SHARED, &frame) == CN_OK);
    if (frame == nullptr) return;
    // A scanner's pin keeps page 1, so the new page needs a second lost frame.
    buf_unfix(pool, frame, BUF_SHARED);
    atomic_fetch_add_explicit(&frame->pins, 1, memory_order_relaxed);
    buf_frame *created = nullptr;
    CN_CHECK(buf_test_new(test, &run->db, 2, 1, &created) == CN_OK);
    if (created != nullptr) buf_unfix(pool, created, BUF_EXCLUSIVE);
    atomic_fetch_sub_explicit(&frame->pins, 1, memory_order_relaxed);
    // The lost pages evicted for the database are listed, and a miss of one fails.
    struct buf_slot *slot = &pool->slots[run->temp.slot];
    CN_CHECK(atomic_load(&slot->gone_count) >= 1 && atomic_load(&slot->lost_gone) == 0);
    for (uint32_t i = 0; i < BUF_GONE_MAX; i++) {
        uint64_t entry = atomic_load(&slot->gone[i]);
        if (entry != 0) CN_CHECK(buf_test_fix(test, &run->temp, entry - 1, 0, BUF_SHARED, &frame) == CN_ERR_DISK_FULL);
    }
    os_sim_disk_limit(UINT64_MAX);
    CN_CHECK(buf_clean_step(pool, 0) == CN_OK && buf_pages_detach(pool, run->temp.slot, 1, id));
    // Once its lost pages are detached, the file spills again.
    CN_CHECK(atomic_load(&slot->gone_count) == 0 && atomic_load(&slot->lost) == 0);
    CN_CHECK(buf_test_new(test, &run->temp, 1, 1, &frame) == CN_OK);
    if (frame != nullptr) buf_unfix(pool, frame, BUF_EXCLUSIVE);
    buf_discard_file(pool, run->temp.slot);
}

static void disk_full_again_body(void *arg, uint32_t, int *failed)
{
    struct fault_run *run = arg;
    struct buf_test *test = &run->test;
    buf_frame *frame = nullptr;
    CN_CHECK(buf_test_new(test, &run->temp, 1, 1, &frame) == CN_OK);
    buf_unfix(test->pool, frame, BUF_EXCLUSIVE);
    CN_CHECK(buf_clean_step(test->pool, BUF_BATCH) == CN_OK && buf_clean_step(test->pool, 0) == CN_OK);
    CN_CHECK(buf_test_disk_fill(test, &run->temp, 1) == 1);
    // The slot of the discarded file reads its new file's pages.
    CN_CHECK(buf_pages_detach(test->pool, run->temp.slot, 1, 1));
    CN_CHECK(buf_test_fix(test, &run->temp, 1, 0, BUF_SHARED, &frame) == CN_OK);
    if (frame != nullptr) buf_unfix(test->pool, frame, BUF_SHARED);
    buf_discard_file(test->pool, run->temp.slot);
    buf_discard_file(test->pool, run->db.slot);
}

CN_TEST(f_buf_temp_disk_full)
{
    static struct fault_run run;
    os_sim_reset(11);
    CN_CHECK(buf_test_start(&run.test, 1, 16ull << 20) == CN_OK);
    CN_CHECK(buf_test_file_open(&run.test, &run.db, "full_db", false, BUF_TEST_SEED));
    CN_CHECK(buf_test_file_open(&run.test, &run.temp, "full_temp", true, BUF_TEST_SEED));
    CN_CHECK(buf_test_run(&run.test, 1, disk_full_body, &run));
    buf_test_file_close(&run.temp);
    CN_CHECK(buf_test_file_open(&run.test, &run.temp, "full_temp_next", true, BUF_TEST_SEED));
    CN_CHECK(buf_test_run(&run.test, 1, disk_full_again_body, &run));
    buf_test_file_close(&run.temp);
    buf_test_file_close(&run.db);
    buf_test_stop(&run.test);
}

/* Takes one lost temp page's frame, as a database caller that finds no other frame would. */
static void lost_evict(int *failed, buf_pool *pool)
{
    buf_frame *frame = buf_frame_take_lost(pool);
    CN_CHECK(frame != nullptr);
    if (frame != nullptr) buf_frame_free(pool, frame);
}

/* Evicted lost pages are listed: a listed page's miss fails, another page still reads, a detach frees its entries, and
 * an eviction with the list full fails every miss of the file. */
static void lost_list_body(void *arg, uint32_t, int *failed)
{
    struct fault_run *run = arg;
    struct buf_test *test = &run->test;
    buf_pool *pool = test->pool;
    struct buf_slot *slot = &pool->slots[run->temp.slot];
    buf_frame *frame = nullptr;
    CN_CHECK(buf_test_put(test, &run->temp, 1, 0, 7) == CN_OK);
    enum : uint32_t { LOST_PAGES = BUF_GONE_MAX + 2 };
    for (uint64_t id = 2; id < 2 + LOST_PAGES; id++) {
        CN_CHECK(buf_test_new(test, &run->temp, id, 1, &frame) == CN_OK);
        if (frame != nullptr) buf_unfix(pool, frame, BUF_EXCLUSIVE);
    }
    os_sim_disk_limit(FMT_PAGE_SIZE);
    for (uint32_t i = 0; i < 64 && buf_test_stats(test).frames_dirty != 0; i++)
        CN_CHECK(buf_clean_step(pool, BUF_BATCH) == CN_OK && buf_clean_step(pool, 0) == CN_OK);
    CN_CHECK(buf_test_stats(test).frames_dirty == 0 && atomic_load(&slot->lost) == LOST_PAGES);
    for (uint32_t i = 0; i < BUF_GONE_MAX; i++) lost_evict(failed, pool);
    CN_CHECK(atomic_load(&slot->gone_count) == BUF_GONE_MAX && atomic_load(&slot->lost_gone) == 0);
    uint64_t listed = atomic_load(&slot->gone[0]) - 1;
    CN_CHECK(buf_test_fix(test, &run->temp, listed, 0, BUF_SHARED, &frame) == CN_ERR_DISK_FULL);
    CN_CHECK(buf_test_fix(test, &run->temp, 1, 0, BUF_SHARED, &frame) == CN_OK);
    if (frame != nullptr) {
        CN_CHECK(buf_data(frame)[BUF_TEST_FILL_AT] == 7);
        buf_unfix(pool, frame, BUF_SHARED);
    }
    CN_CHECK(buf_test_evicts(pool, run->temp.slot, 1));
    CN_CHECK(buf_test_new(test, &run->temp, 1000, 1, &frame) == CN_ERR_DISK_FULL);
    // A detached page leaves the list and the count, and the next evicted page takes its entry.
    CN_CHECK(buf_pages_detach(pool, run->temp.slot, listed, 1));
    CN_CHECK(atomic_load(&slot->gone_count) == BUF_GONE_MAX - 1 && atomic_load(&slot->lost) == LOST_PAGES - 1);
    lost_evict(failed, pool);
    CN_CHECK(atomic_load(&slot->gone_count) == BUF_GONE_MAX && atomic_load(&slot->lost_gone) == 0);
    CN_CHECK(buf_test_fix(test, &run->temp, 1, 0, BUF_SHARED, &frame) == CN_OK);
    if (frame != nullptr) buf_unfix(pool, frame, BUF_SHARED);
    CN_CHECK(buf_test_evicts(pool, run->temp.slot, 1));
    // The 65th page evicted at once has no entry: every miss of the file fails until it is discarded.
    lost_evict(failed, pool);
    CN_CHECK(atomic_load(&slot->lost_gone) == 1);
    CN_CHECK(buf_test_fix(test, &run->temp, 1, 0, BUF_SHARED, &frame) == CN_ERR_DISK_FULL);
    os_sim_disk_limit(UINT64_MAX);
    CN_CHECK(buf_pages_detach(pool, run->temp.slot, 2, LOST_PAGES));
    CN_CHECK(atomic_load(&slot->gone_count) == 0 && atomic_load(&slot->lost) == 1);
    CN_CHECK(buf_test_fix(test, &run->temp, 1, 0, BUF_SHARED, &frame) == CN_ERR_DISK_FULL);
    buf_discard_file(pool, run->temp.slot);
}

CN_TEST(f_buf_temp_lost_list)
{
    static struct fault_run run;
    os_sim_reset(12);
    CN_CHECK(buf_test_start(&run.test, 1, 16ull << 20) == CN_OK);
    CN_CHECK(buf_test_file_open(&run.test, &run.temp, "lost_list", true, BUF_TEST_SEED));
    CN_CHECK(buf_test_run(&run.test, 1, lost_list_body, &run));
    buf_test_file_close(&run.temp);
    buf_test_stop(&run.test);
}
