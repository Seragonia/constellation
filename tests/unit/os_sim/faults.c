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
    // A failed write is reported once, and the next one goes through.
    os_sim_fail_nth(OS_SIM_CALL_WRITE, next_call(OS_SIM_CALL_WRITE), OS_SIM_FAIL, CN_ERR_IO, false);
    CN_CHECK(sim_test_io(file, OS_IO_WRITE, 0, slab, 4096, nullptr) == CN_ERR_IO);
    CN_CHECK(sim_test_io(file, OS_IO_WRITE, 0, slab, 4096, nullptr) == CN_OK);
    // A sync that fails having dropped the data: reads still see the new bytes, and a later sync that succeeds does not
    // save them, so a crash even under KEEP loses them.
    memset(slab, 0xB2, 4096);
    CN_CHECK(sim_test_io(file, OS_IO_WRITE, 0, slab, 4096, nullptr) == CN_OK);
    os_sim_fail_nth(OS_SIM_CALL_SYNC, next_call(OS_SIM_CALL_SYNC), OS_SIM_SYNC_DROP, CN_ERR_IO, false);
    CN_CHECK(os_file_sync(file) == CN_ERR_IO);
    CN_CHECK(os_file_sync(file) == CN_OK);
    // The cache may evict those clean pages, and a read then sees what the disk holds.
    bool evicted = false;
    for (uint32_t round = 0; round < 16 && !evicted; round++) {
        CN_CHECK(sim_test_io(file, OS_IO_READ, 0, slab, 4096, nullptr) == CN_OK);
        for (uint32_t at = 0; at < 4096; at += 512) {
            CN_CHECK(sim_test_filled(slab + at, 512, 0xB2) || sim_test_filled(slab + at, 512, 0xA1));
            evicted = evicted || slab[at] == 0xA1;
        }
    }
    CN_CHECK(evicted);
    // A lying sync loses the data at the next crash too.
    memset(slab, 0xC3, 4096);
    CN_CHECK(sim_test_io(file, OS_IO_WRITE, 4096, slab, 4096, nullptr) == CN_OK);
    os_sim_fail_nth(OS_SIM_CALL_SYNC, next_call(OS_SIM_CALL_SYNC), OS_SIM_SYNC_LIE, CN_OK, false);
    CN_CHECK(os_file_sync(file) == CN_OK);
    os_sim_crash(OS_SIM_CRASH_KEEP, 0);
    os_file_close(file);
    file = sim_test_open("C:\\f.db", false);
    CN_CHECK(file != nullptr);
    CN_CHECK(sim_test_io(file, OS_IO_READ, 0, slab, 8192, nullptr) == CN_OK && sim_test_filled(slab, 4096, 0xA1));
    CN_CHECK(sim_test_filled(slab + 4096, 4096, 0xC3)); // KEEP keeps what the lying sync left unsynced
    // A lost write reports success. A misdirected one lands one length further.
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
    // A file sync and a create made durable both need write access.
    os_file *reader = nullptr;
    bool verified = true;
    CN_CHECK(os_file_open("C:\\f.db", OS_READ, &reader, nullptr) == CN_OK && os_file_sync(reader) == CN_ERR_IO);
    CN_CHECK(os_file_create_durable(reader, "C:\\f.db", &verified) == CN_ERR_IO && !verified);
    os_file_close(reader);
    // An asynchronous read needs read access.
    os_file *writer = nullptr;
    CN_CHECK(os_file_open("C:\\f.db", OS_WRITE | OS_DIRECT, &writer, nullptr) == CN_OK);
    CN_CHECK(sim_test_io(writer, OS_IO_READ, 0, slab, 4096, nullptr) == CN_ERR_IO);
    os_file_close(writer);
    os_file_close(file);

    // A request is bound to its file: one that is still in flight when its handle closes completes into that file,
    // never into the next file that the slot of the handle holds.
    os_file *first = sim_test_open("C:\\first.db", true);
    CN_CHECK(first != nullptr);
    memset(slab, 0xAB, 4096);
    os_io req = {.file = first, .offset = 0, .buf = slab, .len = 4096, .op = OS_IO_WRITE};
    os_io *batch = &req, *collected = nullptr;
    CN_CHECK(os_io_submit(&batch, 1) == CN_OK);
    os_file_close(first);
    os_file *second = sim_test_open("C:\\second.db", true);
    CN_CHECK(second == first && sim_test_collect(&collected) && req.status == CN_OK);
    uint64_t size = 0;
    CN_CHECK(os_file_size(second, &size) == CN_OK && size == 0);
    os_file_close(second);
    first = sim_test_open("C:\\first.db", false);
    CN_CHECK(first != nullptr && os_file_size(first, &size) == CN_OK && size == 4096);
    os_file_close(first);

    // A completion port that cannot be created fails the submit, and no request is handed over.
    first = sim_test_open("C:\\first.db", false);
    os_sim_fail_nth(OS_SIM_CALL_PORT, next_call(OS_SIM_CALL_PORT), OS_SIM_FAIL, CN_ERR_IO, false);
    req = (os_io){.file = first, .offset = 0, .buf = slab, .len = 4096, .op = OS_IO_READ};
    CN_CHECK(os_io_submit(&batch, 1) == CN_ERR_IO && os_io_collect(&collected, 1, 0) == 0);
    os_file_close(first);
    os_mem_release(slab, SIM_TEST_SLAB);
}

CN_TEST(f_os_sim_disk_full)
{
    os_sim_reset(9);
    CN_CHECK(os_sim_volume_add('Z', &(struct os_sim_volume){.overwrite_unsafe = true}) == CN_OK);
    uint8_t *slab = sim_test_slab();
    os_file *file = sim_test_open("C:\\full.db", true);
    os_file *cow = sim_test_open("Z:\\cow.db", true);
    os_dir *root = nullptr, *made = nullptr;
    os_file *staged = nullptr, *other = nullptr;
    bool published = true;
    CN_CHECK(slab != nullptr && file != nullptr && cow != nullptr && os_dir_open("C:\\", &root, nullptr) == CN_OK);
    CN_CHECK(os_dir_create_file(root, "stage", OS_WRITE, &staged, nullptr) == CN_OK);
    os_sim_disk_limit(8192);
    CN_CHECK(sim_test_io(file, OS_IO_WRITE, 0, slab, 4096, nullptr) == CN_OK);
    CN_CHECK(os_file_resize(file, 8192) == CN_OK && os_file_resize(file, 12288) == CN_ERR_DISK_FULL);
    CN_CHECK(sim_test_io(file, OS_IO_WRITE, 8192, slab, 4096, nullptr) == CN_ERR_DISK_FULL);
    // A full disk has no room for a new entry either.
    CN_CHECK(os_file_open("C:\\new.db", OS_WRITE | OS_CREATE_NEW, &other, nullptr) == CN_ERR_DISK_FULL);
    CN_CHECK(os_dir_create_dir(root, "made", &made, nullptr) == CN_ERR_DISK_FULL);
    CN_CHECK(os_dir_publish(root, staged, "final", &published) == CN_ERR_DISK_FULL && !published);
    os_file_close(staged);
    os_dir_close(root);
    // A full NTFS-like volume still takes overwrites, but a copy-on-write one does not.
    CN_CHECK(sim_test_io(file, OS_IO_WRITE, 0, slab, 4096, nullptr) == CN_OK);
    CN_CHECK(os_file_resize(file, 4096) == CN_OK);
    CN_CHECK(sim_test_io(cow, OS_IO_WRITE, 0, slab, 4096, nullptr) == CN_OK);
    CN_CHECK(sim_test_io(cow, OS_IO_WRITE, 0, slab, 4096, nullptr) == CN_ERR_DISK_FULL);
    // Freeing space lets growth go on.
    CN_CHECK(os_file_resize(file, 0) == CN_OK && sim_test_io(cow, OS_IO_WRITE, 4096, slab, 4096, nullptr) == CN_OK);
    // Sparse growth up to the largest NTFS file costs no storage; past it, growth is an I/O error.
    os_sim_disk_limit(UINT64_MAX);
    uint64_t largest = ((uint64_t)1 << 44) - 65536;
    CN_CHECK(os_file_resize(file, largest) == CN_OK);
    CN_CHECK(sim_test_io(file, OS_IO_WRITE, largest - 4096, slab, 4096, nullptr) == CN_OK);
    CN_CHECK(sim_test_io(file, OS_IO_WRITE, largest, slab, 4096, nullptr) == CN_ERR_IO);
    CN_CHECK(os_file_resize(file, largest + 1) == CN_ERR_IO);
    // A transfer past it is refused before it counts as a call, so no fault armed for that call applies.
    os_file *sync = nullptr;
    uint32_t got = 0;
    uint64_t reads = os_sim_calls(OS_SIM_CALL_READ), writes = os_sim_calls(OS_SIM_CALL_WRITE);
    CN_CHECK(os_file_open("C:\\full.db", OS_READ | OS_WRITE, &sync, nullptr) == CN_OK);
    CN_CHECK(os_file_write_at(sync, largest, slab, 1) == CN_ERR_IO &&
             os_file_read_at(sync, largest, slab, 1, &got) == CN_ERR_IO);
    CN_CHECK(os_sim_calls(OS_SIM_CALL_READ) == reads && os_sim_calls(OS_SIM_CALL_WRITE) == writes);
    os_file_close(sync);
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
    bool verified = false;
    CN_CHECK(os_file_create_durable(file, "C:\\r.db", &verified) == CN_OK && verified);
    // The path is probed as os_path_identity probes it: it must name this file, and probe faults reach it.
    os_file *other = nullptr;
    CN_CHECK(os_file_create_durable(file, "C:\\other.db", &verified) == CN_ERR_NOT_FOUND);
    CN_CHECK(os_file_open("C:\\other.db", OS_WRITE | OS_CREATE_NEW, &other, nullptr) == CN_OK);
    CN_CHECK(os_file_create_durable(file, "C:\\other.db", &verified) == CN_ERR_ARGUMENT);
    os_file_close(other);
    uint64_t probes = os_sim_calls(OS_SIM_CALL_PROBE);
    os_sim_fail_nth(OS_SIM_CALL_PROBE, probes + 1, OS_SIM_FAIL, CN_ERR_IO, false);
    CN_CHECK(os_file_create_durable(file, "C:\\r.db", &verified) == CN_ERR_IO);
    CN_CHECK(os_sim_calls(OS_SIM_CALL_PROBE) == probes + 1);
    // A path replaced between the identity probe and the open: the opened file has another identity, and a crash before
    // the replacer has flushed the directory brings the durable original back.
    os_file_id probed, opened;
    os_file_close(file);
    os_sim_fail_nth(OS_SIM_CALL_PROBE, next_call(OS_SIM_CALL_PROBE), OS_SIM_REPLACE, CN_OK, false);
    CN_CHECK(os_path_identity("C:\\r.db", &probed) == CN_OK);
    CN_CHECK(os_file_open("C:\\r.db", OS_READ, &file, nullptr) == CN_OK && os_file_identity(file, &opened) == CN_OK);
    CN_CHECK(memcmp(probed.bytes, opened.bytes, sizeof(probed.bytes)) != 0);
    os_file_close(file);
    os_sim_crash(OS_SIM_CRASH_LOSE, 0);
    CN_CHECK(os_path_identity("C:\\r.db", &opened) == CN_OK);
    CN_CHECK(memcmp(probed.bytes, opened.bytes, sizeof(probed.bytes)) == 0);

    void *base = nullptr;
    os_sim_fail_nth(OS_SIM_CALL_RESERVE, next_call(OS_SIM_CALL_RESERVE), OS_SIM_FAIL, CN_ERR_OS_COMMIT, false);
    CN_CHECK(os_mem_reserve(1 << 20, &base) == CN_ERR_OS_COMMIT && base == nullptr);
    CN_CHECK(os_mem_reserve(1 << 20, &base) == CN_OK && (uintptr_t)base % 65536 == 0);
    os_sim_fail_nth(OS_SIM_CALL_COMMIT, next_call(OS_SIM_CALL_COMMIT), OS_SIM_FAIL, CN_ERR_OS_COMMIT, true);
    CN_CHECK(os_mem_commit(base, 65536) == CN_ERR_OS_COMMIT);
    CN_CHECK(os_mem_commit(base, 65536) == CN_ERR_OS_COMMIT);
    os_mem_release(base, 1 << 20);

    // The process holds more than the memory of the engine, at least the C runtime and its image, so a cap that only
    // the engine's commits fit under is refused.
    os_sim_reset(11);
    uint64_t private_bytes = 0, peak = 0, start_bytes = 0;
    CN_CHECK(os_process_memory(&start_bytes, &peak) == CN_OK && start_bytes >= 1200000 && start_bytes <= 2400000);
    CN_CHECK(os_process_cap_set(65536) == CN_OK && os_mem_reserve(1 << 20, &base) == CN_OK);
    CN_CHECK(os_mem_commit(base, 65536) == CN_ERR_OS_COMMIT);
    os_mem_release(base, 1 << 20);
    // Under a cap, a commit or a thread stack that goes past it is refused.
    uint64_t other_seed_bytes = start_bytes;
    os_sim_reset(12);
    CN_CHECK(os_process_memory(&start_bytes, &peak) == CN_OK && start_bytes != other_seed_bytes); // seeded extra
    uint64_t cap = 1;
    CN_CHECK(os_process_cap_get(&cap) == CN_ERR_NOT_FOUND && cap == 0);
    CN_CHECK(os_process_cap_set(start_bytes + 131072) == CN_OK && os_mem_reserve(1 << 20, &base) == CN_OK);
    CN_CHECK(os_process_cap_set(1 << 30) == CN_ERR_ARGUMENT); // set once, like the real job object
    CN_CHECK(os_process_cap_get(&cap) == CN_OK && cap == start_bytes + 131072);
    uint32_t cores = 1;
    os_sim_fail_nth(OS_SIM_CALL_INFO, next_call(OS_SIM_CALL_INFO), OS_SIM_FAIL, CN_ERR_IO, false);
    CN_CHECK(os_machine(&private_bytes, &cores) == CN_ERR_IO && private_bytes == 0 && cores == 0);
    CN_CHECK(os_machine(&private_bytes, &cores) == CN_OK);
    CN_CHECK(private_bytes == OS_SIM_MACHINE_BYTES && cores == OS_SIM_MACHINE_CORES);
    CN_CHECK(os_mem_commit(base, 65536) == CN_OK && os_mem_commit((uint8_t *)base + 65536, 131072) == CN_ERR_OS_COMMIT);
    // Committing pages again costs nothing more.
    CN_CHECK(os_mem_commit(base, 65536) == CN_OK && os_mem_commit((uint8_t *)base + 4096, 100) == CN_OK);
    CN_CHECK(os_process_memory(&private_bytes, &peak) == CN_OK && private_bytes == start_bytes + 65536);
    CN_CHECK(peak == start_bytes + 65536);
    CN_CHECK(os_thread_start(0, idle, nullptr, 262144) == CN_ERR_OS_COMMIT);
    os_mem_release(base, 1 << 20);
    CN_CHECK(os_process_memory(&private_bytes, &peak) == CN_OK && private_bytes == start_bytes);
    os_sim_fail_nth(OS_SIM_CALL_RANDOM, next_call(OS_SIM_CALL_RANDOM), OS_SIM_FAIL, CN_ERR_NO_ENTROPY, false);
    uint8_t entropy[16];
    CN_CHECK(os_random(entropy, sizeof(entropy)) == CN_ERR_NO_ENTROPY);
    CN_CHECK(os_random(entropy, sizeof(entropy)) == CN_OK);
    // This copy claims the runtime mark and may claim it again. The mark of another copy refuses it.
    CN_CHECK(os_runtime_claim() == CN_OK && os_runtime_claim() == CN_OK);
    os_sim_reset(13);
    os_sim_runtime_claimed_elsewhere();
    CN_CHECK(os_runtime_claim() == CN_ERR_RUNTIME_MISMATCH);
    // The CLI's set-up counts console interrupts, and its state directory is made once.
    static _Atomic uint32_t interrupts;
    char state[32];
    CN_CHECK(os_cli_init(&interrupts) == CN_OK);
    os_sim_interrupt();
    os_sim_interrupt();
    CN_CHECK(interrupts == 2);
    CN_CHECK(os_state_dir(state, sizeof(state)) == CN_OK && strcmp(state, "C:\\constellation") == 0);
    CN_CHECK(os_state_dir(state, sizeof(state)) == CN_OK && os_state_dir(state, 4) == CN_ERR_ARGUMENT);
}

CN_TEST(f_os_sim_fault_slots)
{
    // A one-shot fault frees its slot when it fires, so a long campaign never runs out of the 16.
    os_sim_reset(25);
    uint8_t entropy[16];
    for (uint32_t i = 0; i < 40; i++) {
        os_sim_fail_nth(OS_SIM_CALL_RANDOM, next_call(OS_SIM_CALL_RANDOM), OS_SIM_FAIL, CN_ERR_NO_ENTROPY, false);
        CN_CHECK(os_random(entropy, sizeof(entropy)) == CN_ERR_NO_ENTROPY);
    }
    CN_CHECK(os_random(entropy, sizeof(entropy)) == CN_OK);
}

static void idle_stack(void *arg)
{
    (void)arg;
}

CN_TEST(f_os_sim_thread_memory)
{
    // A thread's stack is counted as private bytes while the thread runs and goes back when the thread ends.
    os_sim_reset(26);
    uint64_t before = 0, during = 0, after = 0, peak = 0;
    CN_CHECK(os_process_memory(&before, &peak) == CN_OK);
    CN_CHECK(os_thread_start(0, idle_stack, nullptr, 1 << 20) == CN_OK);
    CN_CHECK(os_process_memory(&during, &peak) == CN_OK && during == before + (1 << 20));
    os_thread_join(0);
    CN_CHECK(os_process_memory(&after, &peak) == CN_OK && after == before && peak == during);
}

CN_TEST(f_os_sim_test_bounds)
{
    // Bounds that only the simulation has trap rather than return a status that the real OS could give. A thread
    // started while a latch is held traps as on the real layer.
    const char *mode = sim_test_mode();
    if (mode[0] != 0) {
        os_sim_reset(27);
        if (strcmp(mode, "names") == 0)
            for (uint32_t i = 0; i < 1100; i++) {
                char path[32];
                os_file *file = nullptr;
                snprintf(path, sizeof(path), "C:\\n%u", i);
                if (os_file_open(path, OS_WRITE | OS_CREATE_NEW, &file, nullptr) != CN_OK) _Exit(2);
                os_file_close(file);
            }
        if (strcmp(mode, "reservations") == 0)
            for (uint32_t i = 0; i < 300; i++) {
                void *base = nullptr;
                if (os_mem_reserve(65536, &base) != CN_OK) _Exit(2);
            }
        if (strcmp(mode, "requests") == 0) {
            os_file *file = nullptr;
            (void)os_file_open("C:\\t.tmp", OS_READ | OS_WRITE | OS_TEMP, &file, nullptr);
            static uint8_t byte[1];
            static os_io reqs[300];
            for (uint32_t i = 0; i < 300; i++) {
                reqs[i] = (os_io){.file = file, .offset = i, .buf = byte, .len = 1, .op = OS_IO_READ};
                os_io *batch = &reqs[i];
                if (file == nullptr || os_io_submit(&batch, 1) != CN_OK) _Exit(2);
            }
        }
        if (strcmp(mode, "latch") == 0) {
            os_rank_enter(OS_RANK_TREE_LATCH, true);
            (void)os_thread_start(0, idle_stack, nullptr, 262144);
        }
        _Exit(0);
    }
    for (uint32_t i = 0; i < 4; i++) {
        const char *modes[] = {"names", "reservations", "requests", "latch"};
        uint32_t code = sim_test_child("f_os_sim_test_bounds", modes[i]);
        CN_CHECK(code != 0 && code != 2);
    }
    CN_CHECK(sim_test_child("f_os_sim_test_bounds", "none") == 0);
}

CN_TEST(f_os_sim_keepalive)
{
    os_sim_reset(19);
    uint8_t *slab = sim_test_slab();
    os_dir *root = nullptr;
    os_file_id id;
    uint64_t size = 1;
    CN_CHECK(slab != nullptr && os_dir_open("C:\\", &root, nullptr) == CN_OK);
    // A temp file loses its name at its last close, but lives until its last write in flight completes, so no new file
    // takes its place.
    os_file *temp = nullptr;
    CN_CHECK(os_file_open("C:\\t.tmp", OS_READ | OS_WRITE | OS_TEMP, &temp, nullptr) == CN_OK);
    memset(slab, 0xAB, 8192);
    os_io pair[2] = {{.file = temp, .offset = 0, .buf = slab, .len = 4096, .op = OS_IO_WRITE},
                     {.file = temp, .offset = 4096, .buf = slab + 4096, .len = 4096, .op = OS_IO_WRITE}};
    os_io *both[2] = {&pair[0], &pair[1]}, *collected = nullptr;
    CN_CHECK(os_io_submit(both, 2) == CN_OK);
    os_file_close(temp);
    CN_CHECK(os_path_identity("C:\\t.tmp", &id) == CN_ERR_NOT_FOUND);
    CN_CHECK(sim_test_collect(&collected));
    os_file *fresh = sim_test_open("C:\\n1.db", true);
    CN_CHECK(fresh != nullptr && sim_test_collect(&collected));
    CN_CHECK(pair[0].status == CN_OK && pair[1].status == CN_OK);
    CN_CHECK(os_file_size(fresh, &size) == CN_OK && size == 0);
    os_file_close(fresh);
    os_io req = {0};
    os_io *batch = &req;

    // A file whose last handle has closed is removed at once, even though a write on it is still in flight.
    os_file *file = sim_test_open("C:\\k.db", true);
    CN_CHECK(file != nullptr);
    req = (os_io){.file = file, .offset = 0, .buf = slab, .len = 4096, .op = OS_IO_WRITE};
    CN_CHECK(os_io_submit(&batch, 1) == CN_OK);
    os_file_close(file);
    CN_CHECK(os_dir_remove(root, "k.db") == CN_OK);
    CN_CHECK(sim_test_collect(&collected) && req.status == CN_OK);
    CN_CHECK(os_path_identity("C:\\k.db", &id) == CN_ERR_NOT_FOUND);

    // A removal that a directory flush made durable leaves a file with a write in flight alive.
    bool verified = true;
    os_file *held = sim_test_open("C:\\r.db", true);
    CN_CHECK(held != nullptr && os_file_create_durable(held, "C:\\r.db", &verified) == CN_OK);
    CN_CHECK(os_dir_remove(root, "r.db") == CN_ERR_LOCKED);
    req = (os_io){.file = held, .offset = 0, .buf = slab, .len = 4096, .op = OS_IO_WRITE};
    CN_CHECK(os_io_submit(&batch, 1) == CN_OK);
    os_file_close(held);
    CN_CHECK(os_dir_remove(root, "r.db") == CN_OK);
    os_file *other = sim_test_open("C:\\o.db", true);
    CN_CHECK(other != nullptr && os_file_create_durable(other, "C:\\o.db", &verified) == CN_OK);
    os_file_close(other);
    fresh = sim_test_open("C:\\n2.db", true);
    CN_CHECK(fresh != nullptr && sim_test_collect(&collected) && req.status == CN_OK);
    CN_CHECK(os_file_size(fresh, &size) == CN_OK && size == 0);
    os_file_close(fresh);
    os_dir_close(root);
    os_mem_release(slab, SIM_TEST_SLAB);
}
