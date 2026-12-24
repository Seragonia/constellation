/* Crashes: which unsynced writes and names survive under each policy, torn writes, and handles after a crash. */
#include "sim_test.h"

/* Writes 4,096 bytes of value at offset of path, and creates the file when create is set. When sync is set it syncs,
 * and the name of a created file is then made durable too. */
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
    bool verified = true;
    if (ok && sync && create) ok = os_file_create_durable(file, path, &verified) == CN_OK && verified;
    os_file_close(file);
    os_mem_release(slab, SIM_TEST_SLAB);
    return ok;
}

/* The size of the file, and how many of the 512-byte sectors in its first 8,192 bytes are wholly value. */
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

/* Submits one write of value over [offset, offset + 4,096) of file and leaves it in flight. */
static bool submit_write(os_io *req, os_file *file, uint8_t *slab, uint64_t offset, uint8_t value)
{
    memset(slab, value, 4096);
    *req = (os_io){.file = file, .offset = offset, .buf = slab, .len = 4096, .op = OS_IO_WRITE};
    os_io *batch = req;
    return os_io_submit(&batch, 1) == CN_OK;
}

static bool collect_one(void)
{
    os_io *collected = nullptr;
    return sim_test_collect(&collected);
}

CN_TEST(u_sim_log_fallback)
{
    os_sim_reset(43);
    CN_CHECK(os_sim_volume_add('D', &(struct os_sim_volume){.direct_refused = true}) == CN_OK);
    os_file *file = sim_test_open("D:\\buffered.db", true);
    CN_CHECK(file != nullptr && os_file_log_writer(file) == file);
    CN_CHECK(os_file_sync(file) == CN_OK && os_sim_calls(OS_SIM_CALL_SYNC) == 1);
    os_file_close(file);
    CN_CHECK(os_file_open("locked.db", OS_READ | OS_WRITE | OS_DIRECT | OS_CREATE_NEW | OS_LOCK_EXCLUSIVE, &file,
                          nullptr) == CN_OK);
    CN_CHECK(os_file_log_writer(file) == file);
    os_file_close(file);
}

CN_TEST(u_sim_log_write_through)
{
    for (uint32_t complete = 0; complete <= 3; complete++) {
        os_sim_reset(42);
        const char *path = complete >= 2 ? "V:\\log.db" : "log.db";
        CN_CHECK(os_sim_volume_add('V', &(struct os_sim_volume){.volatile_cache = true}) == CN_OK);
        CN_CHECK(put(path, true, 4096, 1, true));
        os_file *file = nullptr, *other = nullptr;
        uint32_t mode = OS_READ | OS_WRITE | OS_DIRECT | OS_LOCK_DATABASE;
        CN_CHECK(os_file_open(path, mode, &file, nullptr) == CN_OK);
        CN_CHECK(os_file_open(path, mode, &other, nullptr) == CN_ERR_LOCKED);
        os_file *writer = os_file_log_writer(file);
        CN_CHECK(writer != file);
        uint8_t *slab = sim_test_slab();
        CN_CHECK(slab != nullptr);
        memset(slab, 2, 4096);
        CN_CHECK(sim_test_io(file, OS_IO_WRITE, 4096, slab, 4096, nullptr) == CN_OK);
        os_io req;
        CN_CHECK(submit_write(&req, writer, slab, 0, 3));
        if (complete) {
            CN_CHECK(collect_one() && req.status == CN_OK);
            if (complete == 3) {
                CN_CHECK(os_file_sync(writer) == CN_OK);
            } else {
                os_sim_fail_nth(OS_SIM_CALL_SYNC, os_sim_calls(OS_SIM_CALL_SYNC) + 1, OS_SIM_FAIL, CN_ERR_IO, false);
                CN_CHECK(os_file_sync(writer) == CN_ERR_IO);
            }
        }
        os_sim_crash(OS_SIM_CRASH_LOSE, 0);
        if (!complete) CN_CHECK(collect_one() && req.status == CN_ERR_IO);
        os_file_close(writer);
        os_file_close(file);
        os_mem_release(slab, SIM_TEST_SLAB);
        uint64_t size = 0;
        CN_CHECK(sectors_equal(path, 3, &size) == (complete == 1 || complete == 3 ? 8u : 0u) && size == 8192);
        CN_CHECK(sectors_equal(path, 1, &size) == (complete == 3 ? 0u : 8u));
    }
}

/* Writes 64 KiB of value over the start of path through a buffered handle, and syncs it. */
static bool put_synced(const char *path, uint8_t *slab, uint8_t value)
{
    os_file *file = nullptr;
    if (os_file_open(path, OS_READ | OS_WRITE, &file, nullptr) != CN_OK) return false;
    memset(slab, value, SIM_TEST_SLAB);
    bool ok = os_file_write_at(file, 0, slab, SIM_TEST_SLAB) == CN_OK && os_file_sync(file) == CN_OK;
    os_file_close(file);
    return ok;
}

/* Whether the first 64 KiB of path read back as value. */
static bool reads_back(const char *path, uint8_t *slab, uint8_t value)
{
    os_file *file = nullptr;
    uint32_t got = 0;
    if (os_file_open(path, OS_READ, &file, nullptr) != CN_OK) return false;
    bool ok = os_file_read_at(file, 0, slab, SIM_TEST_SLAB, &got) == CN_OK && got == SIM_TEST_SLAB &&
              sim_test_filled(slab, SIM_TEST_SLAB, value);
    os_file_close(file);
    return ok;
}

CN_TEST(f_os_sim_crash_landed)
{
    // Only a write that reached the disk at a power cut leaves its sectors unreadable. A read in flight does not, nor
    // does a write that the cut found still in flight from an earlier cut.
    os_sim_reset(28);
    uint8_t *slab = sim_test_slab(), *other = sim_test_slab();
    CN_CHECK(slab != nullptr && other != nullptr && put("C:\\land.db", true, 0, 1, true));
    CN_CHECK(put_synced("C:\\land.db", slab, 0x11));
    os_file *file = sim_test_open("C:\\land.db", false);
    os_io req = {.file = file, .offset = 0, .buf = other, .len = SIM_TEST_SLAB, .op = OS_IO_READ};
    os_io *batch = &req, *collected = nullptr;
    CN_CHECK(file != nullptr && os_io_submit(&batch, 1) == CN_OK);
    os_sim_crash(OS_SIM_CRASH_KEEP | OS_SIM_CRASH_UNREADABLE, 1);
    CN_CHECK(sim_test_collect(&collected) && req.status == CN_ERR_IO);
    os_file_close(file);
    CN_CHECK(reads_back("C:\\land.db", slab, 0x11));
    // This write lands at the first cut and may spoil its sectors. Once rewritten and synced, they survive the second
    // cut.
    file = sim_test_open("C:\\land.db", false);
    memset(other, 0x22, SIM_TEST_SLAB);
    req = (os_io){.file = file, .offset = 0, .buf = other, .len = SIM_TEST_SLAB, .op = OS_IO_WRITE};
    CN_CHECK(file != nullptr && os_io_submit(&batch, 1) == CN_OK);
    os_sim_crash(OS_SIM_CRASH_KEEP | OS_SIM_CRASH_UNREADABLE, 2);
    os_file_close(file);
    CN_CHECK(put_synced("C:\\land.db", slab, 0x33));
    os_sim_crash(OS_SIM_CRASH_KEEP | OS_SIM_CRASH_UNREADABLE, 3);
    CN_CHECK(reads_back("C:\\land.db", slab, 0x33));
    CN_CHECK(sim_test_collect(&collected) && req.status == CN_ERR_IO);
    os_mem_release(other, SIM_TEST_SLAB);
    os_mem_release(slab, SIM_TEST_SLAB);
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

    // A prefix keeps only the earlier of two unsynced writes, and does not count a synced write between them.
    CN_CHECK(put("C:\\d.db", true, 0, 0, true));
    CN_CHECK(put("C:\\c.db", false, 0, 0x01, false) && put("C:\\d.db", false, 0, 0x07, true));
    CN_CHECK(put("C:\\c.db", false, 4096, 0x01, false) && put("C:\\c.db", false, 0, 0x02, false));
    os_sim_crash(OS_SIM_CRASH_PREFIX, 2);
    CN_CHECK(sectors_equal("C:\\c.db", 0x01, &size) == 16);

    // A write tears at the volume's atomic sector: 512 bytes on C:, never inside 4,096 bytes on F:.
    CN_CHECK(os_sim_volume_add('F', &(struct os_sim_volume){.physical_sector = 4096}) == CN_OK);
    CN_CHECK(put("C:\\t.db", true, 0, 0, true) && put("F:\\u.db", true, 0, 0, true));
    bool torn = false;
    for (uint64_t choice = 0; choice < 16; choice++) {
        CN_CHECK(put("C:\\t.db", false, 0, 0xEE, false) && put("F:\\u.db", false, 0, 0xEE, false));
        os_sim_crash(OS_SIM_CRASH_RANDOM, choice);
        uint32_t kept = sectors_equal("C:\\t.db", 0xEE, &size);
        torn = torn || (kept > 0 && kept < 8);
        kept = sectors_equal("F:\\u.db", 0xEE, &size);
        CN_CHECK(kept == 0 || kept == 8);
        CN_CHECK(put("C:\\t.db", false, 0, 0, true) && put("F:\\u.db", false, 0, 0, true));
    }
    CN_CHECK(torn);

    // A shrink is durable only once synced. Until then, a crash may bring back the old size and bytes.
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
    os_file_id id, original;
    CN_CHECK(put("C:\\synced.db", true, 0, 2, true));
    os_dir *root = nullptr;
    os_file *staged = nullptr;
    bool published = false;
    CN_CHECK(os_dir_open("C:\\", &root, nullptr) == CN_OK);
    CN_CHECK(os_dir_create_file(root, "stage", OS_WRITE, &staged, nullptr) == CN_OK && os_file_sync(staged) == CN_OK);
    CN_CHECK(os_dir_publish(root, staged, "final", &published) == CN_OK);
    // A sync writes the data of a file, never its name.
    CN_CHECK(put("C:\\never.db", true, 0, 1, false));
    os_file *unnamed = sim_test_open("C:\\data-only.db", true);
    CN_CHECK(unnamed != nullptr && os_file_sync(unnamed) == CN_OK);
    os_sim_crash(OS_SIM_CRASH_LOSE, 0);
    os_file_close(unnamed);
    os_file_close(staged);
    CN_CHECK(os_dir_entry_identity(root, "stage", &id) == CN_ERR_IO);
    os_dir_close(root);
    CN_CHECK(os_path_identity("C:\\never.db", &id) == CN_ERR_NOT_FOUND);
    CN_CHECK(os_path_identity("C:\\data-only.db", &id) == CN_ERR_NOT_FOUND);
    CN_CHECK(sectors_equal("C:\\synced.db", 2, &size) == 8);
    CN_CHECK(os_path_identity("C:\\final", &id) == CN_OK && os_path_identity("C:\\stage", &id) == CN_ERR_NOT_FOUND);

    // The directory flush of a publish is a sync call of its own. When it fails, or a crash cuts it, the rename may go
    // back.
    CN_CHECK(os_dir_open("C:\\", &root, nullptr) == CN_OK);
    CN_CHECK(os_dir_create_file(root, "stage2", OS_WRITE, &staged, nullptr) == CN_OK);
    os_sim_fail_nth(OS_SIM_CALL_SYNC, os_sim_calls(OS_SIM_CALL_SYNC) + 1, OS_SIM_FAIL, CN_ERR_IO, false);
    CN_CHECK(os_dir_publish(root, staged, "final2", &published) == CN_ERR_IO && published);
    CN_CHECK(os_dir_entry_identity(root, "final2", &id) == CN_OK);
    CN_CHECK(os_dir_publish(root, staged, "final3", &published) == CN_OK);
    os_file_close(staged);
    CN_CHECK(os_dir_create_file(root, "stage4", OS_WRITE, &staged, nullptr) == CN_OK);
    CN_CHECK(os_dir_publish(root, staged, "final4", &published) == CN_OK);
    os_sim_crash_at(OS_SIM_CALL_SYNC, os_sim_calls(OS_SIM_CALL_SYNC) + 1, OS_SIM_CRASH_LOSE, 0);
    CN_CHECK(os_dir_publish(root, staged, "final5", &published) == CN_ERR_IO);
    os_file_close(staged);
    os_dir_close(root);
    CN_CHECK(os_path_identity("C:\\final3", &id) == CN_OK && os_path_identity("C:\\final4", &id) == CN_OK);
    CN_CHECK(os_path_identity("C:\\final5", &id) == CN_ERR_NOT_FOUND);

    // A write still in flight at a crash fails, and under KEEP it has reached the disk.
    uint8_t *slab = sim_test_slab();
    os_file *file = sim_test_open("C:\\synced.db", false);
    CN_CHECK(slab != nullptr && file != nullptr);
    os_io req;
    CN_CHECK(submit_write(&req, file, slab, 4096, 3));
    os_sim_crash(OS_SIM_CRASH_KEEP, 0);
    os_io *collected = nullptr;
    CN_CHECK(sim_test_collect(&collected) && collected == &req && req.status == CN_ERR_IO);
    os_file_close(file);
    CN_CHECK(sectors_equal("C:\\synced.db", 3, &size) == 8 && size == 8192);

    // Unless its handle could not write, or a fault had lost it.
    CN_CHECK(os_file_open("C:\\synced.db", OS_READ | OS_DIRECT, &file, nullptr) == CN_OK);
    CN_CHECK(submit_write(&req, file, slab, 8192, 4));
    os_sim_crash(OS_SIM_CRASH_KEEP, 0);
    CN_CHECK(collect_one());
    os_file_close(file);
    file = sim_test_open("C:\\synced.db", false);
    os_sim_fail_nth(OS_SIM_CALL_WRITE, os_sim_calls(OS_SIM_CALL_WRITE) + 1, OS_SIM_LOST, CN_OK, false);
    CN_CHECK(file != nullptr && submit_write(&req, file, slab, 8192, 4));
    os_sim_crash(OS_SIM_CRASH_KEEP, 0);
    CN_CHECK(collect_one());
    os_file_close(file);
    CN_CHECK(sectors_equal("C:\\synced.db", 3, &size) == 8 && size == 8192);

    // A power cut may leave a sector that is being written unreadable, until it is written again.
    bool spoiled = false;
    for (uint64_t round = 0; round < 8 && !spoiled; round++) {
        file = sim_test_open("C:\\synced.db", false);
        CN_CHECK(file != nullptr && submit_write(&req, file, slab, 0, 5));
        os_sim_crash(OS_SIM_CRASH_KEEP | OS_SIM_CRASH_UNREADABLE, round);
        CN_CHECK(collect_one());
        os_file_close(file);
        file = sim_test_open("C:\\synced.db", false);
        CN_CHECK(file != nullptr);
        spoiled = sim_test_io(file, OS_IO_READ, 0, slab, 4096, nullptr) == CN_ERR_IO;
        os_file_close(file);
    }
    CN_CHECK(spoiled);
    // A buffered write of part of a sector reads the rest first, so it fails there. Writing the whole sector heals it.
    CN_CHECK(os_file_open("C:\\synced.db", OS_READ | OS_WRITE, &file, nullptr) == CN_OK);
    uint32_t got = 0, bad = 0;
    while (bad < 4096 && os_file_read_at(file, bad, slab, 512, &got) == CN_OK) bad += 512;
    CN_CHECK(bad < 4096 && os_file_write_at(file, bad + 100, slab, 10) == CN_ERR_IO);
    // A cut inside it fails the same way and changes nothing: the size and the sectors past the cut stay.
    uint8_t past_bytes[512], again[512];
    uint32_t past = bad + 512;
    uint64_t size_before = 0, size_after = 0;
    while (past < 8192 && os_file_read_at(file, past, past_bytes, 512, &got) != CN_OK) past += 512;
    CN_CHECK(past < 8192 && os_file_size(file, &size_before) == CN_OK);
    CN_CHECK(os_file_resize(file, bad + 100) == CN_ERR_IO);
    CN_CHECK(os_file_size(file, &size_after) == CN_OK && size_after == size_before);
    CN_CHECK(os_file_read_at(file, past, again, 512, &got) == CN_OK && memcmp(again, past_bytes, 512) == 0);
    CN_CHECK(os_file_write_at(file, bad, slab, 512) == CN_OK && os_file_read_at(file, bad, slab, 512, &got) == CN_OK);
    os_file_close(file);
    CN_CHECK(put("C:\\synced.db", false, 0, 6, true) && sectors_equal("C:\\synced.db", 6, &size) == 8);

    // A crash armed on a sync: the sync fails and its data is gone.
    file = sim_test_open("C:\\synced.db", false);
    CN_CHECK(file != nullptr);
    memset(slab, 4, 4096);
    CN_CHECK(sim_test_io(file, OS_IO_WRITE, 0, slab, 4096, nullptr) == CN_OK);
    os_sim_crash_at(OS_SIM_CALL_SYNC, os_sim_calls(OS_SIM_CALL_SYNC) + 1, OS_SIM_CRASH_LOSE, 0);
    CN_CHECK(os_file_sync(file) == CN_ERR_IO);
    os_file_close(file);
    CN_CHECK(sectors_equal("C:\\synced.db", 6, &size) == 8);
    os_mem_release(slab, SIM_TEST_SLAB);

    // A removal is durable only once its directory is flushed, here by a create made durable beside it. Until then a
    // crash brings the old file back, even when a new file took its name meanwhile.
    CN_CHECK(put("C:\\gone.db", true, 0, 5, true));
    CN_CHECK(os_path_identity("C:\\gone.db", &original) == CN_OK);
    CN_CHECK(os_dir_open("C:\\", &root, nullptr) == CN_OK && os_dir_remove(root, "gone.db") == CN_OK);
    CN_CHECK(os_path_identity("C:\\gone.db", &id) == CN_ERR_NOT_FOUND);
    CN_CHECK(os_dir_create_file(root, "gone.db", OS_WRITE, &staged, nullptr) == CN_OK);
    os_file_close(staged);
    os_sim_crash(OS_SIM_CRASH_LOSE, 0);
    os_dir_close(root);
    CN_CHECK(sectors_equal("C:\\gone.db", 5, &size) == 8);
    CN_CHECK(os_path_identity("C:\\gone.db", &id) == CN_OK && memcmp(id.bytes, original.bytes, sizeof(id.bytes)) == 0);
    CN_CHECK(os_dir_open("C:\\", &root, nullptr) == CN_OK && os_dir_remove(root, "gone.db") == CN_OK);
    CN_CHECK(put("C:\\flush.db", true, 0, 2, true));
    os_sim_crash(OS_SIM_CRASH_LOSE, 0);
    os_dir_close(root);
    CN_CHECK(os_path_identity("C:\\gone.db", &id) == CN_ERR_NOT_FOUND);

    // The same holds for the delete on close of a temp file whose name a flush wrote.
    os_file *temp = nullptr;
    CN_CHECK(os_file_open("C:\\t.tmp", OS_READ | OS_WRITE | OS_TEMP, &temp, nullptr) == CN_OK);
    CN_CHECK(put("C:\\flush2.db", true, 0, 2, true));
    os_file_close(temp);
    CN_CHECK(os_path_identity("C:\\t.tmp", &id) == CN_ERR_NOT_FOUND);
    os_sim_crash(OS_SIM_CRASH_LOSE, 0);
    CN_CHECK(os_path_identity("C:\\t.tmp", &id) == CN_OK);
}
