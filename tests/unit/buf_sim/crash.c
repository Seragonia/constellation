/* Crashes on os_sim: whatever survives of writes in flight, the pages a durable root reaches read back unchanged. */
#include "buf_test.h"
#include "os_sim.h"

enum : uint64_t { CRASH_ROOT_PAGES = 4 };

struct crash_run {
    struct buf_test test;
    struct buf_test_file db;
    uint32_t policy;
    uint64_t choice;
};

/* Pages 1-4 of generation 1 are durable; at epoch 2 they are copied and changed, new pages join, cleaning and a flush
 * put writes in flight, and the disk crashes. */
static void crash_body(void *arg, uint32_t, int *failed)
{
    struct crash_run *run = arg;
    struct buf_test *test = &run->test;
    buf_pool *pool = test->pool;
    buf_epoch_set(pool, run->db.slot, 1);
    buf_frame *frame = nullptr, *copy = nullptr;
    for (uint64_t id = 1; id <= CRASH_ROOT_PAGES; id++) {
        CN_CHECK(buf_test_new(test, &run->db, id, (uint8_t)id, &frame) == CN_OK);
        buf_unfix(pool, frame, BUF_EXCLUSIVE);
    }
    buf_epoch_advance(pool, run->db.slot);
    CN_CHECK(buf_flush_gen(pool, run->db.slot, 1) == CN_OK);
    CN_CHECK(os_file_sync(run->db.file) == CN_OK);

    for (uint64_t id = 1; id <= CRASH_ROOT_PAGES; id++) {
        CN_CHECK(buf_test_fix(test, &run->db, id, 1, BUF_EXCLUSIVE, &frame) == CN_OK);
        CN_CHECK(buf_needs_cow(pool, frame));
        CN_CHECK(buf_cow(pool, frame, 10 + id, &copy) == CN_OK);
        memset(buf_data(copy) + FMT_PAGE_HDR_BYTES, 0xC0, FMT_PAGE_SIZE - FMT_PAGE_HDR_BYTES);
        buf_unfix(pool, copy, BUF_EXCLUSIVE);
        buf_unfix(pool, frame, BUF_EXCLUSIVE);
        CN_CHECK(buf_test_new(test, &run->db, 20 + id, 0xD0, &frame) == CN_OK);
        buf_unfix(pool, frame, BUF_EXCLUSIVE);
        if (id == 2) CN_CHECK(buf_clean_step(pool, 3) == CN_OK);
    }
    buf_epoch_advance(pool, run->db.slot);
    CN_CHECK(buf_flush_gen(pool, run->db.slot, 2) == CN_OK);
    CN_CHECK(buf_clean_step(pool, BUF_BATCH) == CN_OK);
    os_sim_crash(run->policy, run->choice);
    // The writes in flight complete failed, which halts the file; nothing more reaches its disk.
    CN_CHECK(buf_clean_step(pool, 0) == CN_OK);
    buf_discard_file(pool, run->db.slot);
}

/* After the crash: every page the durable root reaches verifies with its old bytes. */
static void crash_check_body(void *arg, uint32_t, int *failed)
{
    struct crash_run *run = arg;
    for (uint64_t id = 1; id <= CRASH_ROOT_PAGES; id++) {
        CN_CHECK(buf_test_disk_fill(&run->test, &run->db, id) == (int)id);
        struct fmt_page_hdr hdr;
        CN_CHECK(fmt_page_check(run->test.scratch, FMT_PAGE_SIZE, BUF_TEST_SEED, &hdr, nullptr) == CN_OK);
        CN_CHECK(hdr.write_gen == 1);
    }
}

CN_TEST(f_buf_overwrite_reachable)
{
    static struct crash_run run;
    static const uint32_t policies[] = {OS_SIM_CRASH_LOSE, OS_SIM_CRASH_KEEP, OS_SIM_CRASH_PREFIX, OS_SIM_CRASH_RANDOM};
    for (uint32_t policy = 0; policy < 4; policy++) {
        for (uint64_t choice = 0; choice < (policy < 2 ? 1u : 12u); choice++) {
            for (uint32_t unreadable = 0; unreadable < 2; unreadable++) {
                os_sim_reset(choice * 8 + policy * 2ull + unreadable);
                run = (struct crash_run){.policy = policies[policy] | (unreadable ? OS_SIM_CRASH_UNREADABLE : 0),
                                         .choice = choice};
                CN_CHECK(buf_test_start(&run.test, 1, 64ull << 20) == CN_OK);
                CN_CHECK(buf_test_file_open(&run.test, &run.db, "reachable", false, BUF_TEST_SEED));
                bool verified = false;
                CN_CHECK(os_file_create_durable(run.db.file, run.db.path, &verified) == CN_OK);
                CN_CHECK(buf_test_run(&run.test, 1, crash_body, &run));
                buf_test_file_close(&run.db);
                CN_CHECK(os_file_open(run.db.path, OS_READ | OS_WRITE | OS_DIRECT, &run.db.file, nullptr) == CN_OK);
                CN_CHECK(buf_test_run(&run.test, 1, crash_check_body, &run));
                buf_test_file_close(&run.db);
                buf_test_stop(&run.test);
            }
        }
    }
}
