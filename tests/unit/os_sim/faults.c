/* Injected faults: failed calls, lying and failing syncs, damaged writes and reads, full disks and memory refusals. */
#include "sim_test.h"

static uint64_t next_call(uint32_t call_class)
{
    return os_sim_calls(call_class) + 1;
}

CN_TEST(f_os_sim_io_faults)
{
    os_sim_reset(8);
    uint8_t *slab = sim_test_slab();
    os_file *file = sim_test_open("C:\\f.db", true);
    CN_CHECK(slab != nullptr && file != nullptr);
    memset(slab, 0xA1, 8192);
    CN_CHECK(sim_test_io(file, OS_IO_WRITE, 0, slab, 8192, nullptr) == CN_OK && os_file_sync(file) == CN_OK);
    // A failed write is reported once; the next one goes through.
    os_sim_fail_nth(OS_SIM_CALL_WRITE, next_call(OS_SIM_CALL_WRITE), OS_SIM_FAIL, CN_ERR_IO, false);
    CN_CHECK(sim_test_io(file, OS_IO_WRITE, 0, slab, 4096, nullptr) == CN_ERR_IO);
    CN_CHECK(sim_test_io(file, OS_IO_WRITE, 0, slab, 4096, nullptr) == CN_OK);
    // A sync that fails having dropped the data, then succeeds: the page cache went back to the durable bytes.
    memset(slab, 0xB2, 4096);
    CN_CHECK(sim_test_io(file, OS_IO_WRITE, 0, slab, 4096, nullptr) == CN_OK);
    os_sim_fail_nth(OS_SIM_CALL_SYNC, next_call(OS_SIM_CALL_SYNC), OS_SIM_SYNC_DROP, CN_ERR_IO, false);
    CN_CHECK(os_file_sync(file) == CN_ERR_IO);
    CN_CHECK(os_file_sync(file) == CN_OK);
    CN_CHECK(sim_test_io(file, OS_IO_READ, 0, slab, 4096, nullptr) == CN_OK && sim_test_filled(slab, 4096, 0xA1));
    // A lying sync loses the data at the next crash.
    memset(slab, 0xC3, 4096);
    CN_CHECK(sim_test_io(file, OS_IO_WRITE, 0, slab, 4096, nullptr) == CN_OK);
    os_sim_fail_nth(OS_SIM_CALL_SYNC, next_call(OS_SIM_CALL_SYNC), OS_SIM_SYNC_LIE, CN_OK, false);
    CN_CHECK(os_file_sync(file) == CN_OK);
    os_sim_crash(OS_SIM_CRASH_LOSE, 0);
    os_file_close(file);
    file = sim_test_open("C:\\f.db", false);
    CN_CHECK(file != nullptr);
    CN_CHECK(sim_test_io(file, OS_IO_READ, 0, slab, 4096, nullptr) == CN_OK && sim_test_filled(slab, 4096, 0xA1));
    // A lost write reports success; a misdirected one lands one length further.
    memset(slab, 0xD4, 4096);
    os_sim_fail_nth(OS_SIM_CALL_WRITE, next_call(OS_SIM_CALL_WRITE), OS_SIM_LOST, CN_OK, false);
    CN_CHECK(sim_test_io(file, OS_IO_WRITE, 0, slab, 4096, nullptr) == CN_OK);
    os_sim_fail_nth(OS_SIM_CALL_WRITE, next_call(OS_SIM_CALL_WRITE), OS_SIM_MISDIRECT, CN_OK, false);
    CN_CHECK(sim_test_io(file, OS_IO_WRITE, 0, slab, 4096, nullptr) == CN_OK);
    CN_CHECK(sim_test_io(file, OS_IO_READ, 0, slab, 8192, nullptr) == CN_OK);
    CN_CHECK(sim_test_filled(slab, 4096, 0xA1) && sim_test_filled(slab + 4096, 4096, 0xD4));
    // A flipped bit changes exactly one bit of what is read.
    os_sim_fail_nth(OS_SIM_CALL_READ, next_call(OS_SIM_CALL_READ), OS_SIM_FLIP, CN_OK, false);
    CN_CHECK(sim_test_io(file, OS_IO_READ, 0, slab, 4096, nullptr) == CN_OK);
    uint32_t flipped = 0;
    for (uint32_t i = 0; i < 4096; i++) flipped += (uint32_t)__builtin_popcount(slab[i] ^ 0xA1u);
    CN_CHECK(flipped == 1);
    // A sync that fails after partial progress returns its error.
    CN_CHECK(sim_test_io(file, OS_IO_WRITE, 0, slab, 8192, nullptr) == CN_OK);
    os_sim_fail_nth(OS_SIM_CALL_SYNC, next_call(OS_SIM_CALL_SYNC), OS_SIM_SYNC_PARTIAL, CN_ERR_IO, false);
    CN_CHECK(os_file_sync(file) == CN_ERR_IO);
    os_file_close(file);
    os_mem_release(slab, SIM_TEST_SLAB);
}

CN_TEST(f_os_sim_disk_full)
{
    os_sim_reset(9);
    CN_CHECK(os_sim_volume_add('Z', &(struct os_sim_volume){.overwrite_unsafe = true}) == CN_OK);
    uint8_t *slab = sim_test_slab();
    os_file *file = sim_test_open("C:\\full.db", true);
    CN_CHECK(slab != nullptr && file != nullptr);
    os_sim_disk_limit(8192);
    CN_CHECK(sim_test_io(file, OS_IO_WRITE, 0, slab, 4096, nullptr) == CN_OK);
    CN_CHECK(os_file_resize(file, 8192) == CN_OK && os_file_resize(file, 12288) == CN_ERR_DISK_FULL);
    CN_CHECK(sim_test_io(file, OS_IO_WRITE, 8192, slab, 4096, nullptr) == CN_ERR_DISK_FULL);
    // A full NTFS-like volume still takes overwrites; a copy-on-write one does not.
    CN_CHECK(sim_test_io(file, OS_IO_WRITE, 0, slab, 4096, nullptr) == CN_OK);
    CN_CHECK(os_file_resize(file, 4096) == CN_OK);
    os_file *cow = sim_test_open("Z:\\cow.db", true);
    CN_CHECK(cow != nullptr && sim_test_io(cow, OS_IO_WRITE, 0, slab, 4096, nullptr) == CN_OK);
    CN_CHECK(sim_test_io(cow, OS_IO_WRITE, 0, slab, 4096, nullptr) == CN_ERR_DISK_FULL);
    // Freeing space lets growth go on.
    CN_CHECK(os_file_resize(file, 0) == CN_OK && sim_test_io(cow, OS_IO_WRITE, 4096, slab, 4096, nullptr) == CN_OK);
    // Sparse growth near the largest offset costs no storage until the limit refuses it.
    os_sim_disk_limit(UINT64_MAX);
    CN_CHECK(os_file_resize(file, (uint64_t)1 << 51) == CN_OK);
    CN_CHECK(sim_test_io(file, OS_IO_WRITE, ((uint64_t)1 << 51) - 4096, slab, 4096, nullptr) == CN_OK);
    CN_CHECK(os_file_resize(file, (uint64_t)INT64_MAX + 1) == CN_ERR_ARGUMENT);
    os_file_close(cow);
    os_file_close(file);
    os_mem_release(slab, SIM_TEST_SLAB);
}

static void idle(void *arg)
{
    (void)arg;
}

CN_TEST(f_os_sim_resource_faults)
{
    os_sim_reset(10);
    os_file *file = nullptr;
    os_sim_fail_nth(OS_SIM_CALL_OPEN, next_call(OS_SIM_CALL_OPEN), OS_SIM_FAIL, CN_ERR_IO, false);
    CN_CHECK(os_file_open("C:\\r.db", OS_READ | OS_WRITE | OS_CREATE_NEW, &file, nullptr) == CN_ERR_IO);
    CN_CHECK(os_file_open("C:\\r.db", OS_READ | OS_WRITE | OS_CREATE_NEW, &file, nullptr) == CN_OK);
    // A path replaced between the identity probe and the open: the opened file has another identity.
    os_file_id probed, opened;
    os_sim_fail_nth(OS_SIM_CALL_PROBE, next_call(OS_SIM_CALL_PROBE), OS_SIM_REPLACE, CN_OK, false);
    CN_CHECK(os_path_identity("C:\\r.db", &probed) == CN_OK);
    os_file_close(file);
    CN_CHECK(os_file_open("C:\\r.db", OS_READ, &file, nullptr) == CN_OK && os_file_identity(file, &opened) == CN_OK);
    CN_CHECK(memcmp(probed.bytes, opened.bytes, sizeof(probed.bytes)) != 0);
    os_file_close(file);

    void *base = nullptr;
    os_sim_fail_nth(OS_SIM_CALL_RESERVE, next_call(OS_SIM_CALL_RESERVE), OS_SIM_FAIL, CN_ERR_OS_COMMIT, false);
    CN_CHECK(os_mem_reserve(1 << 20, &base) == CN_ERR_OS_COMMIT && base == nullptr);
    CN_CHECK(os_mem_reserve(1 << 20, &base) == CN_OK && (uintptr_t)base % 65536 == 0);
    os_sim_fail_nth(OS_SIM_CALL_COMMIT, next_call(OS_SIM_CALL_COMMIT), OS_SIM_FAIL, CN_ERR_OS_COMMIT, true);
    CN_CHECK(os_mem_commit(base, 65536) == CN_ERR_OS_COMMIT);
    CN_CHECK(os_mem_commit(base, 65536) == CN_ERR_OS_COMMIT);
    os_mem_release(base, 1 << 20);

    // Under a cap, a commit or a thread stack past it is refused.
    os_sim_reset(11);
    uint64_t private_bytes = 0, peak = 0;
    CN_CHECK(os_process_cap_set(131072) == CN_OK && os_mem_reserve(1 << 20, &base) == CN_OK);
    CN_CHECK(os_mem_commit(base, 65536) == CN_OK && os_mem_commit((uint8_t *)base + 65536, 131072) == CN_ERR_OS_COMMIT);
    CN_CHECK(os_process_memory(&private_bytes, &peak) == CN_OK && private_bytes == 65536 && peak == 65536);
    CN_CHECK(os_thread_start(0, idle, nullptr, 262144) == CN_ERR_OS_COMMIT);
    os_mem_release(base, 1 << 20);
    CN_CHECK(os_process_memory(&private_bytes, &peak) == CN_OK && private_bytes == 0);
    os_sim_fail_nth(OS_SIM_CALL_RANDOM, next_call(OS_SIM_CALL_RANDOM), OS_SIM_FAIL, CN_ERR_NO_ENTROPY, false);
    uint8_t entropy[16];
    CN_CHECK(os_random(entropy, sizeof(entropy)) == CN_ERR_NO_ENTROPY);
    CN_CHECK(os_random(entropy, sizeof(entropy)) == CN_OK);
}
