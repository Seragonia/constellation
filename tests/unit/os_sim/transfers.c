/* Transfers that the real layer cannot be made to produce: short and zero-byte transfers inside a file, and the
 * buffered fallback. */
#include "sim_test.h"

CN_TEST(u_os_sim_short_io)
{
    os_sim_reset(4);
    uint8_t *slab = sim_test_slab();
    CN_CHECK(slab != nullptr);
    os_file *file = sim_test_open("C:\\short.db", true);
    CN_CHECK(file != nullptr);
    uint32_t done = 0;
    memset(slab, 0x5A, 8192);
    CN_CHECK(sim_test_io(file, OS_IO_WRITE, 0, slab, 8192, &done) == CN_OK && done == 8192);
    // Inside the file, a short or empty read is an I/O error. Past its end, it is truncation.
    os_sim_fail_nth(OS_SIM_CALL_READ, os_sim_calls(OS_SIM_CALL_READ) + 1, OS_SIM_SHORT, CN_OK, false);
    CN_CHECK(sim_test_io(file, OS_IO_READ, 0, slab, 8192, &done) == CN_ERR_IO && done == 4096);
    os_sim_fail_nth(OS_SIM_CALL_READ, os_sim_calls(OS_SIM_CALL_READ) + 1, OS_SIM_ZERO, CN_OK, false);
    CN_CHECK(sim_test_io(file, OS_IO_READ, 4096, slab, 4096, &done) == CN_ERR_IO && done == 0);
    CN_CHECK(sim_test_io(file, OS_IO_READ, 4096, slab, 8192, &done) == CN_ERR_CORRUPT_TRUNCATED && done == 4096);
    CN_CHECK(sim_test_io(file, OS_IO_READ, 8192, slab, 4096, &done) == CN_ERR_CORRUPT_TRUNCATED && done == 0);
    CN_CHECK(sim_test_io(file, OS_IO_READ, UINT64_MAX - 4095, slab, 4096, &done) == CN_ERR_IO);
    // A zero-byte or short write is an I/O error, and the zero-byte one changes nothing.
    memset(slab, 0x11, 4096);
    os_sim_fail_nth(OS_SIM_CALL_WRITE, os_sim_calls(OS_SIM_CALL_WRITE) + 1, OS_SIM_ZERO, CN_OK, false);
    CN_CHECK(sim_test_io(file, OS_IO_WRITE, 0, slab, 4096, &done) == CN_ERR_IO && done == 0);
    os_sim_fail_nth(OS_SIM_CALL_WRITE, os_sim_calls(OS_SIM_CALL_WRITE) + 1, OS_SIM_SHORT, CN_OK, false);
    CN_CHECK(sim_test_io(file, OS_IO_WRITE, 4096, slab, 4096, &done) == CN_ERR_IO && done == 2048);
    CN_CHECK(sim_test_io(file, OS_IO_READ, 0, slab, 8192, &done) == CN_OK);
    CN_CHECK(sim_test_filled(slab, 4096, 0x5A) && sim_test_filled(slab + 4096, 2048, 0x11));
    os_file_close(file);

    // Buffered positioned transfers: a short read reports its count, and a short or empty write fails.
    CN_CHECK(os_file_open("C:\\short.db", OS_READ | OS_WRITE, &file, nullptr) == CN_OK);
    os_sim_fail_nth(OS_SIM_CALL_READ, os_sim_calls(OS_SIM_CALL_READ) + 1, OS_SIM_SHORT, CN_OK, false);
    CN_CHECK(os_file_read_at(file, 0, slab, 4096, &done) == CN_OK && done == 2048);
    os_sim_fail_nth(OS_SIM_CALL_WRITE, os_sim_calls(OS_SIM_CALL_WRITE) + 1, OS_SIM_ZERO, CN_OK, false);
    CN_CHECK(os_file_write_at(file, 0, slab, 100) == CN_ERR_IO);
    os_sim_fail_nth(OS_SIM_CALL_WRITE, os_sim_calls(OS_SIM_CALL_WRITE) + 1, OS_SIM_SHORT, CN_OK, false);
    CN_CHECK(os_file_write_at(file, 0, slab, 2048) == CN_ERR_IO);
    CN_CHECK(os_file_read_at(file, 8000, slab, 1000, &done) == CN_OK && done == 192);
    os_file_close(file);
    os_mem_release(slab, SIM_TEST_SLAB);
}

CN_TEST(u_os_sim_buffered_fallback)
{
    os_sim_reset(5);
    struct os_sim_volume refusing = {.physical_sector = 8192, .direct_refused = true, .overwrite_unsafe = true};
    CN_CHECK(os_sim_volume_add('E', &refusing) == CN_OK);
    CN_CHECK(os_sim_volume_add('F', &(struct os_sim_volume){.logical_sector = 4096, .physical_sector = 512}) ==
             CN_ERR_ARGUMENT);
    uint8_t *slab = sim_test_slab();
    CN_CHECK(slab != nullptr);
    os_file *file = sim_test_open("E:\\fallback.db", true);
    CN_CHECK(file != nullptr);
    uint32_t logical = 0, physical = 0;
    bool direct = true, safe = true;
    CN_CHECK(os_file_io_geometry(file, &logical, &physical, &direct) == CN_OK);
    CN_CHECK(logical == 512 && physical == 8192 && !direct);
    CN_CHECK(os_file_overwrite_ok(file, &safe) == CN_OK && !safe);
    // The buffered file still takes the same asynchronous calls and keeps the bytes.
    memset(slab, 0xC3, 8192);
    CN_CHECK(sim_test_io(file, OS_IO_WRITE, 8192, slab, 8192, nullptr) == CN_OK);
    memset(slab, 0, 16384);
    CN_CHECK(sim_test_io(file, OS_IO_READ, 0, slab, 16384, nullptr) == CN_OK);
    CN_CHECK(sim_test_filled(slab, 8192, 0) && sim_test_filled(slab + 8192, 8192, 0xC3));
    os_file_close(file);

    file = sim_test_open("C:\\direct.db", true);
    CN_CHECK(file != nullptr);
    CN_CHECK(os_file_io_geometry(file, &logical, &physical, &direct) == CN_OK);
    CN_CHECK(logical == 512 && physical == 512 && direct);
    CN_CHECK(os_file_overwrite_ok(file, &safe) == CN_OK && safe);
    os_file_close(file);
    os_mem_release(slab, SIM_TEST_SLAB);
}

CN_TEST(u_os_sim_write_buffer_late)
{
    // The device or the cache reads the buffer of a write until the write completes, so bytes changed after the submit
    // can land, on a direct file and on a buffered one alike.
    os_sim_reset(6);
    CN_CHECK(os_sim_volume_add('E', &(struct os_sim_volume){.direct_refused = true}) == CN_OK);
    uint8_t *slab = sim_test_slab();
    CN_CHECK(slab != nullptr);
    const char *paths[] = {"C:\\late.db", "E:\\late.db"};
    for (uint32_t i = 0; i < 2; i++) {
        os_file *file = sim_test_open(paths[i], true);
        CN_CHECK(file != nullptr);
        memset(slab, 0xAA, 4096);
        os_io req = {.file = file, .buf = slab, .len = 4096, .op = OS_IO_WRITE};
        os_io *batch = &req, *collected = nullptr;
        CN_CHECK(os_io_submit(&batch, 1) == CN_OK);
        memset(slab, 0xBB, 4096);
        CN_CHECK(sim_test_collect(&collected) && collected == &req && req.status == CN_OK);
        memset(slab, 0, 4096);
        CN_CHECK(sim_test_io(file, OS_IO_READ, 0, slab, 4096, nullptr) == CN_OK);
        CN_CHECK(sim_test_filled(slab, 4096, 0xBB));
        os_file_close(file);
    }
    os_mem_release(slab, SIM_TEST_SLAB);
}

CN_TEST(u_os_offset_near_max)
{
    // The largest NTFS file on 4 KiB clusters, which also bounds the format's largest database file on Windows.
    static const uint64_t cap = (1ull << 44) - 65536;
    static const uint64_t offsets[] = {(1ull << 32) - 4096, 1ull << 32, cap - 4096};
    os_sim_reset(6);
    uint8_t *slab = sim_test_slab();
    CN_CHECK(slab != nullptr);
    os_file *file = sim_test_open("C:\\near_max.db", true);
    CN_CHECK(file != nullptr);
    CN_CHECK(os_file_resize(file, cap) == CN_OK);
    for (uint32_t i = 0; i < 3; i++) {
        memset(slab, 0xA0 + (int)i, 4096);
        CN_CHECK(sim_test_io(file, OS_IO_WRITE, offsets[i], slab, 4096, nullptr) == CN_OK);
    }
    for (uint32_t i = 0; i < 3; i++) {
        CN_CHECK(sim_test_io(file, OS_IO_READ, offsets[i], slab, 4096, nullptr) == CN_OK);
        CN_CHECK(sim_test_filled(slab, 4096, (uint8_t)(0xA0 + i)));
    }
    // One page past the cap fails whole; cut to 32 bits, these would land on pages 0 and 2^32 - 64 KiB.
    CN_CHECK(os_file_resize(file, cap + 4096) == CN_ERR_IO);
    memset(slab, 0xEE, 4096);
    CN_CHECK(sim_test_io(file, OS_IO_WRITE, cap, slab, 4096, nullptr) == CN_ERR_IO);
    CN_CHECK(sim_test_io(file, OS_IO_READ, cap, slab, 4096, nullptr) == CN_ERR_IO);
    CN_CHECK(sim_test_io(file, OS_IO_READ, 0, slab, 4096, nullptr) == CN_OK && sim_test_filled(slab, 4096, 0));
    CN_CHECK(sim_test_io(file, OS_IO_READ, (1ull << 32) - 65536, slab, 4096, nullptr) == CN_OK);
    CN_CHECK(sim_test_filled(slab, 4096, 0));
    os_file_close(file);
    os_mem_release(slab, SIM_TEST_SLAB);
}
