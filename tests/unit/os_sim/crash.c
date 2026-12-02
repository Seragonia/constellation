/* Crashes: which unsynced writes and names survive under each policy, torn writes, and handles after a crash. */
#include "sim_test.h"

/* Writes 4,096 bytes of value at offset of path, creating the file when create; syncs when sync. */
static bool put(const char *path, bool create, uint64_t offset, uint8_t value, bool sync)
{
    uint8_t *slab = sim_test_slab();
    os_file *file = slab == nullptr ? nullptr : sim_test_open(path, create);
    bool ok = file != nullptr;
    if (ok) {
        memset(slab, value, 4096);
        ok = sim_test_io(file, OS_IO_WRITE, offset, slab, 4096, nullptr) == CN_OK;
    }
    if (ok && sync) ok = os_file_sync(file) == CN_OK;
    os_file_close(file);
    os_mem_release(slab, SIM_TEST_SLAB);
    return ok;
}

/* The file's size and how many of the 512-byte sectors in its first 8,192 bytes are wholly value. */
static uint32_t sectors_equal(const char *path, uint8_t value, uint64_t *size)
{
    *size = 0;
    uint8_t *slab = sim_test_slab();
    os_file *file = slab == nullptr ? nullptr : sim_test_open(path, false);
    uint32_t count = 0;
    if (file != nullptr && os_file_size(file, size) == CN_OK && *size != 0) {
        uint32_t len = *size < 8192 ? (uint32_t)*size : 8192;
        if (sim_test_io(file, OS_IO_READ, 0, slab, len, nullptr) == CN_OK)
            for (uint32_t at = 0; at < len; at += 512) count += sim_test_filled(slab + at, 512, value);
    }
    os_file_close(file);
    os_mem_release(slab, SIM_TEST_SLAB);
    return count;
}

CN_TEST(f_os_sim_crash_data)
{
    os_sim_reset(6);
    uint64_t size = 0;
    CN_CHECK(put("C:\\c.db", true, 0, 0xAA, true));
    CN_CHECK(put("C:\\c.db", false, 0, 0xBB, false) && put("C:\\c.db", false, 4096, 0xCC, false));
    os_file *held = sim_test_open("C:\\c.db", false);
    os_sim_crash(OS_SIM_CRASH_LOSE, 0);
    CN_CHECK(os_file_size(held, &size) == CN_ERR_IO);
    os_file_close(held);
    CN_CHECK(sectors_equal("C:\\c.db", 0xAA, &size) == 8 && size == 4096);

    CN_CHECK(put("C:\\c.db", false, 0, 0xBB, false) && put("C:\\c.db", false, 4096, 0xCC, false));
    os_sim_crash(OS_SIM_CRASH_KEEP, 0);
    CN_CHECK(sectors_equal("C:\\c.db", 0xBB, &size) == 8 && size == 8192);

    // A prefix keeps the earlier of two unsynced writes only.
    CN_CHECK(put("C:\\c.db", false, 0, 0x01, false) && put("C:\\c.db", false, 0, 0x02, false));
    os_sim_crash(OS_SIM_CRASH_PREFIX, 1);
    CN_CHECK(sectors_equal("C:\\c.db", 0x01, &size) == 8);

    // A write tears at the volume's atomic sector: 512 bytes on T:, never inside 4,096 bytes on C:.
    CN_CHECK(os_sim_volume_add('T', &(struct os_sim_volume){.physical_sector = 512}) == CN_OK);
    CN_CHECK(put("T:\\t.db", true, 0, 0, true) && put("C:\\u.db", true, 0, 0, true));
    bool torn = false;
    for (uint64_t choice = 0; choice < 16; choice++) {
        CN_CHECK(put("T:\\t.db", false, 0, 0xEE, false) && put("C:\\u.db", false, 0, 0xEE, false));
        os_sim_crash(OS_SIM_CRASH_RANDOM, choice);
        uint32_t kept = sectors_equal("T:\\t.db", 0xEE, &size);
        torn = torn || (kept > 0 && kept < 8);
        kept = sectors_equal("C:\\u.db", 0xEE, &size);
        CN_CHECK(kept == 0 || kept == 8);
        CN_CHECK(put("T:\\t.db", false, 0, 0, true) && put("C:\\u.db", false, 0, 0, true));
    }
    CN_CHECK(torn);

    // A shrink is durable only once synced: until then a crash may bring back the old size and bytes.
    CN_CHECK(put("C:\\s.db", true, 0, 0x5A, true) && put("C:\\s.db", false, 4096, 0x5A, true));
    os_file *cut = sim_test_open("C:\\s.db", false);
    CN_CHECK(cut != nullptr && os_file_resize(cut, 100) == CN_OK && os_file_resize(cut, 8192) == CN_OK);
    CN_CHECK(sectors_equal("C:\\s.db", 0, &size) == 15 && size == 8192);
    os_sim_crash(OS_SIM_CRASH_LOSE, 0);
    os_file_close(cut);
    CN_CHECK(sectors_equal("C:\\s.db", 0x5A, &size) == 16 && size == 8192);
    cut = sim_test_open("C:\\s.db", false);
    CN_CHECK(cut != nullptr && os_file_resize(cut, 4096) == CN_OK && os_file_sync(cut) == CN_OK);
    CN_CHECK(os_file_resize(cut, 512) == CN_OK);
    os_sim_crash(OS_SIM_CRASH_LOSE, 0);
    os_file_close(cut);
    CN_CHECK(sectors_equal("C:\\s.db", 0x5A, &size) == 8 && size == 4096);
    cut = sim_test_open("C:\\s.db", false);
    CN_CHECK(cut != nullptr && os_file_resize(cut, 0) == CN_OK);
    os_sim_crash(OS_SIM_CRASH_KEEP, 0);
    os_file_close(cut);
    CN_CHECK(sectors_equal("C:\\s.db", 0x5A, &size) == 0 && size == 0);
}

CN_TEST(f_os_sim_crash_names)
{
    os_sim_reset(7);
    uint64_t size = 0;
    os_file_id id;
    CN_CHECK(put("C:\\never.db", true, 0, 1, false) && put("C:\\synced.db", true, 0, 2, true));
    os_dir *root = nullptr;
    os_file *staged = nullptr;
    CN_CHECK(os_dir_open("C:\\", &root, nullptr) == CN_OK);
    CN_CHECK(os_dir_create_file(root, "stage", OS_WRITE, &staged, nullptr) == CN_OK && os_file_sync(staged) == CN_OK);
    CN_CHECK(os_dir_publish(root, staged, "final") == CN_OK);
    os_sim_crash(OS_SIM_CRASH_LOSE, 0);
    os_file_close(staged);
    CN_CHECK(os_dir_entry_identity(root, "stage", &id) == CN_ERR_IO);
    os_dir_close(root);
    CN_CHECK(os_path_identity("C:\\never.db", &id) == CN_ERR_NOT_FOUND);
    CN_CHECK(sectors_equal("C:\\synced.db", 2, &size) == 8);
    CN_CHECK(os_path_identity("C:\\final", &id) == CN_OK && os_path_identity("C:\\stage", &id) == CN_ERR_NOT_FOUND);

    // A removal is durable only once its directory is flushed, here by a sync of another file in it.
    CN_CHECK(put("C:\\gone.db", true, 0, 5, true));
    CN_CHECK(os_dir_open("C:\\", &root, nullptr) == CN_OK && os_dir_remove(root, "gone.db") == CN_OK);
    CN_CHECK(os_path_identity("C:\\gone.db", &id) == CN_ERR_NOT_FOUND);
    os_sim_crash(OS_SIM_CRASH_LOSE, 0);
    os_dir_close(root);
    CN_CHECK(sectors_equal("C:\\gone.db", 5, &size) == 8);
    CN_CHECK(os_dir_open("C:\\", &root, nullptr) == CN_OK && os_dir_remove(root, "gone.db") == CN_OK);
    CN_CHECK(put("C:\\synced.db", false, 0, 2, true));
    os_sim_crash(OS_SIM_CRASH_LOSE, 0);
    os_dir_close(root);
    CN_CHECK(os_path_identity("C:\\gone.db", &id) == CN_ERR_NOT_FOUND);

    // A write still in flight at a crash fails, and under KEEP it reached the disk.
    uint8_t *slab = sim_test_slab();
    os_file *file = sim_test_open("C:\\synced.db", false);
    CN_CHECK(slab != nullptr && file != nullptr);
    memset(slab, 3, 4096);
    os_io req = {.file = file, .offset = 4096, .buf = slab, .len = 4096, .op = OS_IO_WRITE};
    os_io *batch = &req, *collected = nullptr;
    CN_CHECK(os_io_submit(&batch, 1) == CN_OK);
    os_sim_crash(OS_SIM_CRASH_KEEP, 0);
    CN_CHECK(os_io_collect(&collected, 1, 0) == 1 && collected == &req && req.status == CN_ERR_IO);
    os_file_close(file);
    CN_CHECK(sectors_equal("C:\\synced.db", 3, &size) == 8 && size == 8192);

    // A crash armed on a sync: the sync fails and its data is gone.
    file = sim_test_open("C:\\synced.db", false);
    CN_CHECK(file != nullptr);
    memset(slab, 4, 4096);
    CN_CHECK(sim_test_io(file, OS_IO_WRITE, 0, slab, 4096, nullptr) == CN_OK);
    os_sim_crash_at(OS_SIM_CALL_SYNC, os_sim_calls(OS_SIM_CALL_SYNC) + 1, OS_SIM_CRASH_LOSE, 0);
    CN_CHECK(os_file_sync(file) == CN_ERR_IO);
    os_file_close(file);
    CN_CHECK(sectors_equal("C:\\synced.db", 2, &size) == 8);
    os_mem_release(slab, SIM_TEST_SLAB);
}
