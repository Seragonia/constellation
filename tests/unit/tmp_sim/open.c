/* Opening the temp space on os_sim: sector sizes, a failed geometry query and a pool with no free slot. */
#include "os_sim.h"
#include "tmp_test.h"

struct open_run {
    struct tmp_test test;
    os_file *files[3];
};

static void open_body(void *arg, uint32_t, int *failed)
{
    struct open_run *run = arg;
    struct tmp_test *test = &run->test;
    struct tmp_space *space = nullptr;
    // Trunks and temp pages move 4 KiB at a time: a larger logical sector is refused, 4 KiB is taken.
    CN_CHECK(tmp_space_open(test->base.runtime, test->account, test->base.sch, test->base.pool, run->files[0], 0,
                            &space) == CN_ERR_SECTOR_SIZE &&
             space == nullptr);
    os_sim_fail_nth(OS_SIM_CALL_INFO, os_sim_calls(OS_SIM_CALL_INFO) + 1, OS_SIM_FAIL, CN_ERR_IO, false);
    CN_CHECK(tmp_space_open(test->base.runtime, test->account, test->base.sch, test->base.pool, run->files[1], 0,
                            &space) == CN_ERR_IO);
    CN_CHECK(tmp_test_slabs(test) == 0);
    CN_CHECK(tmp_space_open(test->base.runtime, test->account, test->base.sch, test->base.pool, run->files[1], 0,
                            &test->space) == CN_OK);
    test->ctx.temp = test->space;
    static uint8_t bytes[TMP_EXTENT_BYTES];
    struct tmp_stream stream;
    CN_CHECK(tmp_stream_create(&test->ctx, TMP_FORWARD, &stream) == CN_OK);
    CN_CHECK(tmp_test_append(&stream, 1, 10ull * TMP_PAYLOAD_BYTES, TMP_PAYLOAD_BYTES, bytes) == CN_OK);
    CN_CHECK(tmp_stream_seal(&stream) == CN_OK && tmp_test_read_all(&stream, 1, TMP_EXTENT_BYTES, bytes));
    tmp_stream_drop(&stream);
    tmp_space_close(test->space);
    test->space = nullptr;
    // With every pool slot bound, there is no space, and its slab comes back.
    uint8_t slots[BUF_FILES];
    for (uint32_t i = 0; i < BUF_FILES; i++)
        CN_CHECK(buf_file_attach(test->base.pool, run->files[2], true, 0, &slots[i]) == CN_OK);
    CN_CHECK(tmp_space_open(test->base.runtime, test->account, test->base.sch, test->base.pool, run->files[2], 0,
                            &space) == CN_ERR_BUSY);
    CN_CHECK(tmp_test_slabs(test) == 0);
    for (uint32_t i = 0; i < BUF_FILES; i++) buf_discard_file(test->base.pool, slots[i]);
}

CN_TEST(u_tmp_space_open)
{
    static struct open_run run;
    static const char *const paths[] = {"D:\\tmp.tmp", "E:\\tmp.tmp", "C:\\tmp.tmp"};
    os_sim_reset(1);
    memset(&run, 0, sizeof(run));
    CN_CHECK(os_sim_volume_add('D', &(struct os_sim_volume){.logical_sector = 8192, .physical_sector = 8192}) == CN_OK);
    CN_CHECK(os_sim_volume_add('E', &(struct os_sim_volume){.logical_sector = 4096, .physical_sector = 16384}) ==
             CN_OK);
    CN_CHECK(buf_test_start(&run.test.base, 1, 64ull << 20) == CN_OK);
    run.test.scratch_slabs = 2; // one worker's
    CN_CHECK(mem_account_open(run.test.base.runtime, TMP_TEST_SLABS, TMP_TEST_SLABS, &run.test.account) == CN_OK);
    run.test.ctx = (struct run_ctx){.account = run.test.account, .pool = run.test.base.pool, .error = &run.test.error};
    for (uint32_t i = 0; i < 3; i++)
        CN_CHECK(os_file_open(paths[i], OS_READ | OS_WRITE | OS_TEMP | OS_DIRECT, &run.files[i], nullptr) == CN_OK);
    CN_CHECK(buf_test_run(&run.test.base, 1, open_body, &run));
    for (uint32_t i = 0; i < 3; i++) os_file_close(run.files[i]);
    tmp_test_stop(&run.test);
}
