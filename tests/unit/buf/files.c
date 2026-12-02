/* File slots: copies of one database and temp files never share a frame, a closed slot leaves nothing behind for the
 * next file bound to it, and each database file keeps its own epoch. */
#include "buf_test.h"

struct files_run {
    struct buf_test test;
    struct buf_test_file files[4];
};

/* Cleans every dirty page and waits for the writes. */
static cn_status files_clean(struct buf_test *test)
{
    while (buf_test_stats(test).frames_dirty != 0) CN_TRY(buf_clean_step(test->pool, BUF_BATCH));
    return buf_clean_step(test->pool, 0);
}

/* Each file gets page id with its own fill at the same generation; once detached, each reads back its own. */
static void files_own_bytes(struct files_run *run, uint32_t first, uint64_t page_id, int *failed)
{
    struct buf_test *test = &run->test;
    uint64_t resident = buf_test_stats(test).frames_resident;
    for (uint32_t i = first; i < first + 2; i++) {
        buf_frame *frame = nullptr;
        CN_CHECK(buf_test_new(test, &run->files[i], page_id, (uint8_t)(0xA0 + i), &frame) == CN_OK);
        buf_unfix(test->pool, frame, BUF_EXCLUSIVE);
    }
    CN_CHECK(buf_test_stats(test).frames_resident == resident + 2);
    CN_CHECK(files_clean(test) == CN_OK);
    for (uint32_t i = first; i < first + 2; i++) {
        CN_CHECK(buf_test_disk_fill(test, &run->files[i], page_id) == (int)(0xA0 + i));
        CN_CHECK(buf_pages_detach(test->pool, run->files[i].slot, page_id, 1));
    }
    for (uint32_t i = first; i < first + 2; i++) {
        buf_frame *frame = nullptr;
        CN_CHECK(buf_test_fix(test, &run->files[i], page_id, buf_epoch(test->pool, run->files[i].slot), BUF_SHARED,
                              &frame) == CN_OK);
        CN_CHECK(buf_data(frame)[BUF_TEST_FILL_AT] == 0xA0 + i);
        buf_unfix(test->pool, frame, BUF_SHARED);
    }
}

static void file_slots_body(void *arg, uint32_t, int *failed)
{
    struct files_run *run = arg;
    struct buf_test *test = &run->test;
    buf_epoch_set(test->pool, run->files[0].slot, 1);
    buf_epoch_set(test->pool, run->files[1].slot, 1);
    int own = 0;
    files_own_bytes(run, 0, 3, &own);
    CN_CHECK(own == 0);
    files_own_bytes(run, 2, 4, &own);
    CN_CHECK(own == 0);
    // The key holds the file: a lookup under another file's slot finds nothing.
    uint32_t bucket = buf_bucket(test->pool, run->files[0].slot, 3);
    os_mutex_lock(buf_stripe(test->pool, bucket));
    bool foreign = buf_lookup(test->pool, bucket, run->files[1].slot, 3) != nullptr;
    os_mutex_unlock(buf_stripe(test->pool, bucket));
    CN_CHECK(!foreign);

    // The first copy closes while a cleaner write of it is in flight.
    buf_frame *frame = nullptr;
    CN_CHECK(buf_test_fix(test, &run->files[0], 3, 1, BUF_EXCLUSIVE, &frame) == CN_OK);
    memset(buf_data(frame) + FMT_PAGE_HDR_BYTES, 0xC0, FMT_PAGE_SIZE - FMT_PAGE_HDR_BYTES);
    buf_mark_dirty(test->pool, frame);
    buf_unfix(test->pool, frame, BUF_EXCLUSIVE);
    uint64_t written = buf_test_stats(test).pages_written;
    CN_CHECK(buf_clean_step(test->pool, BUF_BATCH) == CN_OK);
    uint8_t closed = run->files[0].slot;
    buf_discard_file(test->pool, closed);
    struct buf_stats stats = buf_test_stats(test);
    CN_CHECK(stats.pages_written == written + 1 && stats.frames_resident == 3 && stats.frames_dirty == 0);
    CN_CHECK(buf_test_disk_fill(test, &run->files[0], 3) == 0xC0);
}

/* The slot freed above is bound again; its new file sees none of the old one's frames. */
static void file_slots_reuse_body(void *arg, uint32_t, int *failed)
{
    struct files_run *run = arg;
    struct buf_test *test = &run->test;
    const struct buf_test_file *reused = &run->files[0];
    CN_CHECK(buf_epoch(test->pool, reused->slot) == 0);
    buf_frame *frame = nullptr;
    CN_CHECK(buf_test_fix(test, reused, 3, 0, BUF_SHARED, &frame) == CN_ERR_CORRUPT_TRUNCATED);
    CN_CHECK(buf_test_put(test, reused, 3, 0, 0xD0) == CN_OK);
    CN_CHECK(buf_test_fix(test, reused, 3, 0, BUF_SHARED, &frame) == CN_OK);
    CN_CHECK(buf_data(frame)[BUF_TEST_FILL_AT] == 0xD0);
    buf_unfix(test->pool, frame, BUF_SHARED);
    for (uint32_t i = 0; i < 4; i++) buf_discard_file(test->pool, run->files[i].slot);
    CN_CHECK(buf_test_stats(test).frames_resident == 0);
}

CN_TEST(u_buf_file_slots)
{
    static struct files_run run;
    static const char *names[4] = {"copy_a", "copy_b", "temp_a", "temp_b"};
    CN_CHECK(buf_test_start(&run.test, 1, 64ull << 20) == CN_OK);
    for (uint32_t i = 0; i < 4; i++)
        CN_CHECK(buf_test_file_open(&run.test, &run.files[i], names[i], i >= 2, BUF_TEST_SEED));
    CN_CHECK(buf_test_run(&run.test, 1, file_slots_body, &run));
    uint8_t closed = run.files[0].slot;
    buf_test_file_close(&run.files[0]);
    CN_CHECK(buf_test_file_open(&run.test, &run.files[0], "reused", false, BUF_TEST_SEED));
    CN_CHECK(run.files[0].slot == closed);
    CN_CHECK(buf_test_run(&run.test, 1, file_slots_reuse_body, &run));
    for (uint32_t i = 0; i < 4; i++) buf_test_file_close(&run.files[i]);
    buf_test_stop(&run.test);
}

/* A runs at epoch e + 1 = 3 with a durable page of generation 2; B opens from a root of epoch 1. */
static void epoch_body(void *arg, uint32_t, int *failed)
{
    struct files_run *run = arg;
    struct buf_test *test = &run->test;
    struct buf_test_file *first = &run->files[0], *second = &run->files[1];
    buf_epoch_set(test->pool, first->slot, 3);
    CN_CHECK(buf_test_put(test, first, 10, 2, 0x10) == CN_OK);
    buf_epoch_set(test->pool, second->slot, 1);
    CN_CHECK(buf_test_put(test, second, 10, 1, 0x20) == CN_OK);
    CN_CHECK(buf_epoch(test->pool, first->slot) == 3);

    buf_frame *old = nullptr, *copy = nullptr;
    CN_CHECK(buf_test_fix(test, first, 10, 2, BUF_EXCLUSIVE, &old) == CN_OK);
    CN_CHECK(buf_needs_cow(test->pool, old));
    CN_CHECK(buf_cow(test->pool, old, 11, &copy) == CN_OK);
    memset(buf_data(copy) + FMT_PAGE_HDR_BYTES, 0x11, FMT_PAGE_SIZE - FMT_PAGE_HDR_BYTES);
    buf_unfix(test->pool, copy, BUF_EXCLUSIVE);
    buf_unfix(test->pool, old, BUF_EXCLUSIVE);

    // B's page of its own epoch changes in place; B's epoch moves and B closes, A's stays.
    CN_CHECK(buf_test_fix(test, second, 10, 1, BUF_EXCLUSIVE, &old) == CN_OK);
    CN_CHECK(!buf_needs_cow(test->pool, old));
    buf_mark_dirty(test->pool, old);
    buf_unfix(test->pool, old, BUF_EXCLUSIVE);
    buf_epoch_advance(test->pool, second->slot);
    CN_CHECK(buf_epoch(test->pool, second->slot) == 2 && buf_epoch(test->pool, first->slot) == 3);
    CN_CHECK(files_clean(test) == CN_OK);
    CN_CHECK(buf_flush_gen(test->pool, first->slot, 2) == CN_OK);
    buf_discard_file(test->pool, second->slot);
    CN_CHECK(buf_epoch(test->pool, first->slot) == 3);

    // Only the copy was written; the page A's durable root reaches is untouched.
    CN_CHECK(buf_test_disk_fill(test, first, 10) == 0x10 && buf_test_disk_fill(test, first, 11) == 0x11);
    CN_CHECK(buf_test_stats(test).pages_written == 2);
    buf_discard_file(test->pool, first->slot);
}

CN_TEST(u_buf_epoch_per_file)
{
    static struct files_run run;
    CN_CHECK(buf_test_start(&run.test, 1, 64ull << 20) == CN_OK);
    CN_CHECK(buf_test_file_open(&run.test, &run.files[0], "epoch_a", false, BUF_TEST_SEED));
    CN_CHECK(buf_test_file_open(&run.test, &run.files[1], "epoch_b", false, BUF_TEST_SEED));
    CN_CHECK(buf_test_run(&run.test, 1, epoch_body, &run));
    buf_test_file_close(&run.files[0]);
    buf_test_file_close(&run.files[1]);
    buf_test_stop(&run.test);
}
