/* Fixing pages: misses and hits, each read check, the copy-on-write rule and detaching runs. */
#include "buf_test.h"

struct fix_run {
    struct buf_test test;
    struct buf_test_file db;
    struct buf_test_file temp;
};

static void fix_miss_hit_body(void *arg, uint32_t, int *failed)
{
    struct fix_run *run = arg;
    struct buf_test *test = &run->test;
    buf_epoch_set(test->pool, run->db.slot, 5);
    for (uint64_t id = 1; id <= 3; id++) CN_CHECK(buf_test_put(test, &run->db, id, 3, (uint8_t)id) == CN_OK);
    buf_frame *frame = nullptr;
    CN_CHECK(buf_test_fix(test, &run->db, 1, 3, BUF_SHARED, &frame) == CN_OK);
    CN_CHECK(buf_data(frame)[BUF_TEST_FILL_AT] == 1);
    buf_unfix(test->pool, frame, BUF_SHARED);
    struct buf_stats stats = buf_test_stats(test);
    CN_CHECK(stats.misses == 1 && stats.hits == 0 && stats.pages_read == 1 && stats.frames_resident == 1);

    CN_CHECK(buf_test_fix(test, &run->db, 1, 3, BUF_EXCLUSIVE, &frame) == CN_OK);
    buf_unfix(test->pool, frame, BUF_EXCLUSIVE);
    stats = buf_test_stats(test);
    CN_CHECK(stats.misses == 1 && stats.hits == 1 && stats.pages_read == 1);

    // A resident page answers only the generation it holds; a newcomer for a missing page waits for nothing.
    CN_CHECK(buf_test_fix(test, &run->db, 1, 2, BUF_SHARED, &frame) == CN_ERR_CORRUPT_PAGE && frame == nullptr);
    CN_CHECK(buf_fix(test->pool, run->db.slot, (fmt_pref){1, 3}, FMT_PAGE_INNER, 1, BUF_SHARED, &frame) ==
             CN_ERR_CORRUPT_PAGE);
    CN_CHECK(buf_fix(test->pool, run->db.slot, (fmt_pref){1, 3}, FMT_PAGE_LEAF_SLOTTED, 2, BUF_SHARED, &frame) ==
             CN_ERR_CORRUPT_PAGE);
    CN_CHECK(buf_try_fix_resident(test->pool, run->db.slot, (fmt_pref){1, 3}, BUF_PIN, &frame));
    buf_latch(test->pool, frame, BUF_SHARED);
    buf_unfix(test->pool, frame, BUF_SHARED);
    CN_CHECK(!buf_try_fix_resident(test->pool, run->db.slot, (fmt_pref){1, 2}, BUF_SHARED, &frame));
    CN_CHECK(!buf_try_fix_resident(test->pool, run->db.slot, (fmt_pref){2, 3}, BUF_SHARED, &frame));
    CN_CHECK(buf_test_stats(test).pages_read == 1);

    // A page no file can hold is refused before any read.
    CN_CHECK(buf_test_fix(test, &run->db, UINT64_MAX / 1024, 3, BUF_SHARED, &frame) == CN_ERR_CORRUPT_PAGE);
    CN_CHECK(buf_test_fix(test, &run->db, 2, 3, BUF_PIN, &frame) == CN_OK);
    CN_CHECK(buf_data(frame)[BUF_TEST_FILL_AT] == 2);
    buf_unfix(test->pool, frame, BUF_PIN);
    buf_discard_file(test->pool, run->db.slot);
    CN_CHECK(buf_test_stats(test).frames_resident == 0);
}

CN_TEST(u_buf_fix_miss_hit)
{
    static struct fix_run run;
    CN_CHECK(buf_test_start(&run.test, 1, 64ull << 20) == CN_OK);
    CN_CHECK(buf_test_file_open(&run.test, &run.db, "miss_hit", false, BUF_TEST_SEED));
    CN_CHECK(buf_test_run(&run.test, 1, fix_miss_hit_body, &run));
    buf_test_file_close(&run.db);
    buf_test_stop(&run.test);
}

enum verify_rule : uint32_t {
    VERIFY_GOOD,
    VERIFY_CHECKSUM,
    VERIFY_HEADER,
    VERIFY_PAGE_ID,
    VERIFY_WRITE_GEN,
    VERIFY_TYPE,
    VERIFY_TREE,
    VERIFY_EPOCH,
    VERIFY_RULES,
};

/* Writes page id with one field broken and the checksum recomputed, unless the checksum is the rule. */
static cn_status verify_put(struct buf_test *test, const struct buf_test_file *file, uint64_t id, enum verify_rule rule)
{
    uint8_t *page = test->scratch;
    buf_test_page(page, rule == VERIFY_PAGE_ID ? id + 1 : id, rule == VERIFY_EPOCH ? 6 : 3,
                  rule == VERIFY_HEADER ? FMT_PAGE_INNER
                  : rule == VERIFY_TYPE ? FMT_PAGE_LOB_DATA
                                        : FMT_PAGE_LEAF_SLOTTED,
                  rule == VERIFY_TREE ? 2 : 1, 7, BUF_TEST_SEED);
    if (rule == VERIFY_HEADER) {
        page[6] = 0; // an inner page at level 0
        fmt_page_seal(page, FMT_PAGE_SIZE, BUF_TEST_SEED);
    }
    if (rule == VERIFY_CHECKSUM) page[FMT_PAGE_SIZE - 1] ^= 1;
    return buf_test_io(test, file->file, OS_IO_WRITE, id, page);
}

static void verify_body(void *arg, uint32_t, int *failed)
{
    struct fix_run *run = arg;
    struct buf_test *test = &run->test;
    buf_epoch_set(test->pool, run->db.slot, 5);
    buf_frame *frame = nullptr;
    for (uint32_t rule = VERIFY_GOOD; rule < VERIFY_RULES; rule++) {
        CN_CHECK(verify_put(test, &run->db, rule, rule) == CN_OK);
        uint64_t write_gen = rule == VERIFY_WRITE_GEN ? 2 : rule == VERIFY_EPOCH ? 6 : 3;
        cn_status status = buf_test_fix(test, &run->db, rule, write_gen, BUF_SHARED, &frame);
        CN_CHECK(rule == VERIFY_GOOD ? status == CN_OK : status == CN_ERR_CORRUPT_PAGE && frame == nullptr);
        if (rule == VERIFY_GOOD) buf_unfix(test->pool, frame, BUF_SHARED);
    }
    // A failed page is read again once fixed, and the repaired one passes.
    CN_CHECK(verify_put(test, &run->db, VERIFY_TREE, VERIFY_GOOD) == CN_OK);
    CN_CHECK(buf_test_fix(test, &run->db, VERIFY_TREE, 3, BUF_SHARED, &frame) == CN_OK);
    buf_unfix(test->pool, frame, BUF_SHARED);
    CN_CHECK(buf_test_stats(test).pages_read == 2);

    // Temp pages check the checksum and the page id only; the type and tree come from the page.
    for (uint32_t rule = VERIFY_GOOD; rule < VERIFY_RULES; rule++) {
        CN_CHECK(verify_put(test, &run->temp, rule, rule) == CN_OK);
        cn_status status =
            buf_fix(test->pool, run->temp.slot, (fmt_pref){rule, 0}, FMT_PAGE_TEMP_DATA, 0, BUF_SHARED, &frame);
        bool broken = rule == VERIFY_CHECKSUM || rule == VERIFY_HEADER || rule == VERIFY_PAGE_ID;
        CN_CHECK(broken ? status == CN_ERR_CORRUPT_PAGE : status == CN_OK);
        if (!broken) buf_unfix(test->pool, frame, BUF_SHARED);
    }
    buf_discard_file(test->pool, run->db.slot);
    buf_discard_file(test->pool, run->temp.slot);
}

CN_TEST(u_buf_verify_each_field)
{
    static struct fix_run run;
    CN_CHECK(buf_test_start(&run.test, 1, 64ull << 20) == CN_OK);
    CN_CHECK(buf_test_file_open(&run.test, &run.db, "verify", false, BUF_TEST_SEED));
    CN_CHECK(buf_test_file_open(&run.test, &run.temp, "verify_temp", true, BUF_TEST_SEED));
    CN_CHECK(buf_test_run(&run.test, 1, verify_body, &run));
    buf_test_file_close(&run.db);
    buf_test_file_close(&run.temp);
    buf_test_stop(&run.test);
}

static void cow_body(void *arg, uint32_t, int *failed)
{
    struct fix_run *run = arg;
    struct buf_test *test = &run->test;
    buf_epoch_set(test->pool, run->db.slot, 5);
    buf_frame *old = nullptr, *copy = nullptr;
    CN_CHECK(buf_test_new(test, &run->db, 10, 0xAB, &old) == CN_OK);
    CN_CHECK(!buf_needs_cow(test->pool, old));
    buf_mark_dirty(test->pool, old);
    buf_epoch_advance(test->pool, run->db.slot);
    CN_CHECK(buf_needs_cow(test->pool, old));
    if (strcmp(buf_test_mode(), "in_place") == 0) buf_mark_dirty(test->pool, old); // traps
    uint8_t *before = test->scratch + FMT_PAGE_SIZE;
    memcpy(before, buf_data(old), FMT_PAGE_SIZE);
    CN_CHECK(buf_cow(test->pool, old, 11, &copy) == CN_OK);
    CN_CHECK(memcmp(before, buf_data(old), FMT_PAGE_SIZE) == 0);
    CN_CHECK(!buf_needs_cow(test->pool, copy));
    buf_mark_dirty(test->pool, copy);
    struct fmt_page_hdr hdr;
    fmt_page_seal(buf_data(copy), FMT_PAGE_SIZE, BUF_TEST_SEED);
    CN_CHECK(fmt_page_check(buf_data(copy), FMT_PAGE_SIZE, BUF_TEST_SEED, &hdr, nullptr) == CN_OK);
    CN_CHECK(hdr.page_id == 11 && hdr.write_gen == 6 && hdr.page_type == FMT_PAGE_LEAF_SLOTTED && hdr.tree_id == 1);
    CN_CHECK(memcmp(before + FMT_PAGE_HDR_BYTES, buf_data(copy) + FMT_PAGE_HDR_BYTES,
                    FMT_PAGE_SIZE - FMT_PAGE_HDR_BYTES) == 0);
    buf_unfix(test->pool, copy, BUF_EXCLUSIVE);
    buf_unfix(test->pool, old, BUF_EXCLUSIVE);
    // A copy may not reuse the id it copies.
    CN_CHECK(buf_test_stats(test).frames_dirty == 2);
    buf_discard_file(test->pool, run->db.slot);
}

CN_TEST(u_buf_cow_rule)
{
    static struct fix_run run;
    if (strcmp(buf_test_mode(), "") == 0) CN_CHECK(buf_test_child("u_buf_cow_rule", "in_place") != 0);
    CN_CHECK(buf_test_start(&run.test, 1, 64ull << 20) == CN_OK);
    CN_CHECK(buf_test_file_open(&run.test, &run.db, "cow", false, BUF_TEST_SEED));
    CN_CHECK(buf_test_run(&run.test, 1, cow_body, &run));
    buf_test_file_close(&run.db);
    buf_test_stop(&run.test);
}

static void detach_body(void *arg, uint32_t, int *failed)
{
    struct fix_run *run = arg;
    struct buf_test *test = &run->test;
    buf_frame *frame = nullptr, *held = nullptr;
    for (uint64_t id = 20; id < 24; id++) {
        CN_CHECK(buf_test_new(test, &run->db, id, (uint8_t)id, &frame) == CN_OK);
        if (id == 22)
            held = frame;
        else
            buf_unfix(test->pool, frame, BUF_EXCLUSIVE);
    }
    // A pinned frame refuses the whole run, by id lookups and by a frame scan.
    CN_CHECK(!buf_pages_detach(test->pool, run->db.slot, 20, 4));
    CN_CHECK(!buf_pages_detach(test->pool, run->db.slot, 0, UINT64_MAX / 2));
    CN_CHECK(buf_test_stats(test).frames_resident == 4);
    buf_unfix(test->pool, held, BUF_EXCLUSIVE);
    // A caller holding a pin of its own, with no latch, could wait for itself forever.
    if (strcmp(buf_test_mode(), "own_pin") == 0 && buf_test_fix(test, &run->db, 22, 0, BUF_PIN, &frame) == CN_OK)
        buf_pages_detach_wait(test->pool, run->db.slot, 20, 4); // traps
    CN_CHECK(buf_pages_detach(test->pool, run->db.slot, 21, 2));
    struct buf_stats stats = buf_test_stats(test);
    CN_CHECK(stats.frames_resident == 2 && stats.frames_dirty == 2);
    CN_CHECK(buf_pages_detach(test->pool, run->db.slot, 0, UINT64_MAX / 2));
    stats = buf_test_stats(test);
    CN_CHECK(stats.frames_resident == 0 && stats.frames_dirty == 0 && stats.pages_written == 0);
    // A detached id is new again; a stale frame of a new id is dropped, never linked twice.
    CN_CHECK(buf_test_new(test, &run->db, 21, 9, &frame) == CN_OK);
    buf_unfix(test->pool, frame, BUF_EXCLUSIVE);
    CN_CHECK(buf_test_new(test, &run->db, 21, 10, &frame) == CN_OK);
    buf_unfix(test->pool, frame, BUF_EXCLUSIVE);
    stats = buf_test_stats(test);
    CN_CHECK(stats.frames_resident == 1 && stats.frames_dirty == 1);
    // A run with a write or a read in flight is refused too; the waiting detach waits for it and unlinks the run.
    CN_CHECK(buf_clean_step(test->pool, BUF_BATCH) == CN_OK);
    CN_CHECK(!buf_pages_detach(test->pool, run->db.slot, 21, 1));
    buf_pages_detach_wait(test->pool, run->db.slot, 21, 1);
    stats = buf_test_stats(test);
    CN_CHECK(stats.frames_resident == 0 && stats.pages_written == 1);
    buf_prefetch(test->pool, run->db.slot, &(fmt_pref){21, 0}, 1);
    CN_CHECK(buf_test_stats(test).frames_resident == 1 && !buf_pages_detach(test->pool, run->db.slot, 0, 64));
    buf_pages_detach_wait(test->pool, run->db.slot, 0, 64);
    stats = buf_test_stats(test);
    CN_CHECK(stats.frames_resident == 0 && stats.pages_read == 1);
    buf_discard_file(test->pool, run->db.slot);
}

CN_TEST(u_buf_pages_detach)
{
    static struct fix_run run;
    if (strcmp(buf_test_mode(), "") == 0) CN_CHECK(buf_test_child("u_buf_pages_detach", "own_pin") != 0);
    CN_CHECK(buf_test_start(&run.test, 1, 64ull << 20) == CN_OK);
    CN_CHECK(buf_test_file_open(&run.test, &run.db, "detach", false, BUF_TEST_SEED));
    CN_CHECK(buf_test_run(&run.test, 1, detach_body, &run));
    buf_test_file_close(&run.db);
    buf_test_stop(&run.test);
}

/* The owner's layout mark lasts over unfix and fix of the resident frame and is gone once the frame holds bytes read
 * again from disk or a page made new. */
static void shape_mark_body(void *arg, uint32_t, int *failed)
{
    struct fix_run *run = arg;
    struct buf_test *test = &run->test;
    buf_epoch_set(test->pool, run->db.slot, 5);
    CN_CHECK(buf_test_put(test, &run->db, 1, 3, 1) == CN_OK);
    buf_frame *frame = nullptr;
    CN_CHECK(buf_test_fix(test, &run->db, 1, 3, BUF_SHARED, &frame) == CN_OK && !buf_shape_checked(frame));
    buf_shape_set(frame);
    buf_unfix(test->pool, frame, BUF_SHARED);
    CN_CHECK(buf_test_fix(test, &run->db, 1, 3, BUF_SHARED, &frame) == CN_OK && buf_shape_checked(frame));
    buf_unfix(test->pool, frame, BUF_SHARED);
    CN_CHECK(buf_try_fix_resident(test->pool, run->db.slot, (fmt_pref){1, 3}, BUF_SHARED, &frame) &&
             buf_shape_checked(frame));
    buf_unfix(test->pool, frame, BUF_SHARED);
    CN_CHECK(buf_test_evicts(test->pool, run->db.slot, 1));
    CN_CHECK(buf_test_fix(test, &run->db, 1, 3, BUF_SHARED, &frame) == CN_OK && !buf_shape_checked(frame));
    buf_shape_set(frame);
    buf_unfix(test->pool, frame, BUF_SHARED);
    CN_CHECK(buf_test_evicts(test->pool, run->db.slot, 1));
    CN_CHECK(buf_test_new(test, &run->db, 2, 7, &frame) == CN_OK && !buf_shape_checked(frame));
    buf_unfix(test->pool, frame, BUF_EXCLUSIVE);
    buf_discard_file(test->pool, run->db.slot);
}

CN_TEST(u_buf_shape_mark)
{
    static struct fix_run run;
    CN_CHECK(buf_test_start(&run.test, 1, 64ull << 20) == CN_OK);
    CN_CHECK(buf_test_file_open(&run.test, &run.db, "shape_mark", false, BUF_TEST_SEED));
    CN_CHECK(buf_test_run(&run.test, 1, shape_mark_body, &run));
    buf_test_file_close(&run.db);
    buf_test_stop(&run.test);
}
