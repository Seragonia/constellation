/* Asynchronous I/O through the completion port: aligned transfers and short transfers. */
#include "os_test.h"

enum { SLAB = 65536 };

static uint32_t file_align(os_file *file)
{
    uint32_t logical = 0, physical = 0;
    bool direct = false;
    if (os_file_io_geometry(file, &logical, &physical, &direct) != CN_OK) return 0;
    return physical > 4096 ? physical : 4096;
}

static os_io request(os_file *file, uint8_t kind, uint64_t offset, void *buf, uint32_t len)
{
    return (os_io){.file = file, .offset = offset, .buf = buf, .len = len, .op = kind};
}

CN_TEST(u_os_log_writer)
{
    char dir[OS_TEST_PATH], path[OS_TEST_PATH];
    os_test_dir("log_writer", dir);
    os_test_join(path, dir, "log.db");
    os_file *file = nullptr, *other = nullptr;
    uint32_t mode = OS_READ | OS_WRITE | OS_DIRECT | OS_LOCK_DATABASE;
    CN_CHECK(os_file_open(path, mode | OS_CREATE_NEW, &file, nullptr) == CN_OK);
    CN_CHECK(os_file_open(path, mode, &other, nullptr) == CN_ERR_LOCKED);
    CN_CHECK(os_file_open(path, OS_READ | OS_LOCK_SHARED, &other, nullptr) == CN_ERR_LOCKED);
    void *slab = nullptr;
    CN_CHECK(os_mem_reserve(SLAB, &slab) == CN_OK && os_mem_commit(slab, SLAB) == CN_OK);
    uint32_t len = file_align(file);
    CN_CHECK(os_file_resize(file, len) == CN_OK && os_file_sync(file) == CN_OK);
    atomic_fetch_or(&os_state.faults, OS_FAULT_PORT_ADD);
    CN_CHECK(os_file_log_writer(file) == file);
    uint64_t syncs = os_test_calls(OS_CALL_SYNC);
    CN_CHECK(os_file_log_sync(file) == CN_OK && os_test_calls(OS_CALL_SYNC) == syncs + 1);
    os_file *writer = os_file_log_writer(file);
    CN_CHECK(writer != file && writer->direct && writer->write_through);
    memset(slab, 42, len);
    os_io req = request(writer, OS_IO_WRITE, 0, slab, len);
    os_io *one = &req, *done = nullptr;
    CN_CHECK(os_io_submit(&one, 1) == CN_OK && os_test_collect(&done, 1) && req.status == CN_OK);
    CN_CHECK(os_file_log_sync(writer) == CN_OK && os_test_calls(OS_CALL_SYNC) == syncs + 1);
    memset(slab, 0, len);
    req = request(file, OS_IO_READ, 0, slab, len);
    CN_CHECK(os_io_submit(&one, 1) == CN_OK && os_test_collect(&done, 1) && req.status == CN_OK);
    CN_CHECK(((uint8_t *)slab)[0] == 42);
    os_file_close(writer);
    os_file_close(file);
    CN_CHECK(os_file_open(path, OS_READ | OS_WRITE | OS_DIRECT | OS_LOCK_EXCLUSIVE, &file, nullptr) == CN_OK);
    CN_CHECK(os_file_log_writer(file) == file);
    os_file_close(file);
    os_mem_release(slab, SLAB);
    os_test_remove(dir);
}

CN_TEST(u_os_rw_align)
{
    char dir[OS_TEST_PATH], path[OS_TEST_PATH];
    os_test_dir("rw_align", dir);
    os_test_join(path, dir, "data.db");
    void *slab = nullptr;
    CN_CHECK(os_mem_reserve(SLAB, &slab) == CN_OK && os_mem_commit(slab, SLAB) == CN_OK);
    uint8_t *out = slab, *back = out + SLAB / 2;
    os_file *file = nullptr;
    uint32_t flags = OS_READ | OS_WRITE | OS_CREATE_NEW | OS_DIRECT | OS_LOCK_EXCLUSIVE;
    CN_CHECK(os_file_open(path, flags, &file, nullptr) == CN_OK);
    uint32_t logical = 0, physical = 0;
    bool direct = false;
    CN_CHECK(os_file_io_geometry(file, &logical, &physical, &direct) == CN_OK);
    CN_CHECK(direct && logical >= 512 && physical >= logical);
    uint32_t align = file_align(file);
    CN_CHECK(align * 4 <= SLAB / 2);
    for (uint32_t i = 0; i < align * 4; i++) out[i] = (uint8_t)(i * 7 + i / align);
    os_io writes[4], reads[4];
    os_io *batch[4], *done[4];
    for (uint32_t i = 0; i < 4; i++) {
        writes[i] = request(file, OS_IO_WRITE, (uint64_t)i * align, out + (size_t)i * align, align);
        batch[i] = &writes[i];
    }
    CN_CHECK(os_io_submit(batch, 4) == CN_OK && os_test_collect(done, 4));
    for (uint32_t i = 0; i < 4; i++) CN_CHECK(done[i]->status == CN_OK && done[i]->done_len == align);
    CN_CHECK(os_file_sync(file) == CN_OK);
    for (uint32_t i = 0; i < 4; i++) {
        reads[i] = request(file, OS_IO_READ, (uint64_t)i * align, back + (size_t)i * align, align);
        batch[i] = &reads[i];
    }
    CN_CHECK(os_io_submit(batch, 4) == CN_OK && os_test_collect(done, 4));
    for (uint32_t i = 0; i < 4; i++) CN_CHECK(done[i]->status == CN_OK && done[i]->done_len == align);
    CN_CHECK(memcmp(back, out, (size_t)align * 4) == 0);
    uint64_t size = 0;
    CN_CHECK(os_file_size(file, &size) == CN_OK && size == (uint64_t)align * 4);
    os_file_close(file);

    // A temp file takes the same transfers and is gone after close.
    os_test_join(path, dir, "spill.tmp");
    CN_CHECK(os_file_open(path, OS_READ | OS_WRITE | OS_TEMP | OS_DIRECT, &file, nullptr) == CN_OK);
    CN_CHECK(os_file_log_writer(file) == file);
    writes[0] = request(file, OS_IO_WRITE, 0, out, align);
    batch[0] = &writes[0];
    CN_CHECK(os_io_submit(batch, 1) == CN_OK && os_test_collect(done, 1) && done[0]->status == CN_OK);
    os_file_close(file);
    os_file_id id;
    CN_CHECK(os_path_identity(path, &id) == CN_ERR_NOT_FOUND);
    os_mem_release(slab, SLAB);
    os_test_remove(dir);
}

CN_TEST(u_os_short_io)
{
    char dir[OS_TEST_PATH], path[OS_TEST_PATH];
    os_test_dir("short_io", dir);
    os_test_join(path, dir, "short.db");
    void *slab = nullptr;
    CN_CHECK(os_mem_reserve(SLAB, &slab) == CN_OK && os_mem_commit(slab, SLAB) == CN_OK);
    os_file *file = nullptr;
    CN_CHECK(os_file_open(path, OS_READ | OS_WRITE | OS_CREATE_NEW | OS_DIRECT, &file, nullptr) == CN_OK);
    uint32_t align = file_align(file);
    os_io req = request(file, OS_IO_WRITE, 0, slab, align);
    os_io *batch = &req, *done = nullptr;
    CN_CHECK(os_io_submit(&batch, 1) == CN_OK && os_test_collect(&done, 1) && done->status == CN_OK);
    // Wholly past the end, and straddling it: both are truncation, never a short success.
    req = request(file, OS_IO_READ, align, slab, align);
    CN_CHECK(os_io_submit(&batch, 1) == CN_OK && os_test_collect(&done, 1));
    CN_CHECK(done == &req && req.status == CN_ERR_CORRUPT_TRUNCATED);
    req = request(file, OS_IO_READ, 0, slab, align * 2);
    CN_CHECK(os_io_submit(&batch, 1) == CN_OK && os_test_collect(&done, 1));
    CN_CHECK(req.status == CN_ERR_CORRUPT_TRUNCATED && req.done_len == align);
    os_file_close(file);

    // Buffered positioned reads report how much they got and 0 at the end.
    CN_CHECK(os_file_open(path, OS_READ, &file, nullptr) == CN_OK);
    uint32_t got = 0;
    CN_CHECK(os_file_read_at(file, align - 10, slab, 100, &got) == CN_OK && got == 10);
    CN_CHECK(os_file_read_at(file, align, slab, 100, &got) == CN_OK && got == 0);
    os_file_close(file);
    os_mem_release(slab, SLAB);
    os_test_remove(dir);
}

CN_TEST(u_os_io_wake)
{
    os_io *done[2];
    CN_CHECK(os_io_queue_depth() == 32);
    // A wake token ends a wait without handing back a request.
    os_io_wake(0);
    uint64_t start = os_now_monotonic_ns();
    CN_CHECK(os_io_collect(done, 2, 5000) == 0);
    CN_CHECK(os_now_monotonic_ns() - start < 2000000000ull);
    CN_CHECK(os_io_collect(done, 2, 0) == 0);
    // No room for a completion takes none and returns at once.
    CN_CHECK(os_io_collect(done, 0, 5000) == 0);
    // A wake the port refuses still ends the next wait.
    os_test_fault(OS_FAULT_PORT_POST);
    os_io_wake(0);
    CN_CHECK(os_test_fault_used(OS_FAULT_PORT_POST));
    start = os_now_monotonic_ns();
    CN_CHECK(os_io_collect(done, 2, 5000) == 0 && os_now_monotonic_ns() - start < 2000000000ull);
}

/* A collector blocked for up to 10 s on another thread. */
struct blocked {
    HANDLE thread;
    os_io *done[2];
    uint32_t got;
};

static DWORD WINAPI blocked_collect(void *arg)
{
    struct blocked *run = arg;
    run->got = os_io_collect(run->done, 2, 10000);
    return 0;
}

/* Starts the collector and returns once it is registered, so it is blocked or about to block. */
static bool blocked_start(struct blocked *run)
{
    DWORD id = 0;
    run->thread = CreateThread(nullptr, 0, blocked_collect, run, 0, &id);
    for (uint32_t tries = 0; run->thread != nullptr && tries < 5000; tries++) {
        for (uint32_t i = 0; i < OS_COLLECTORS; i++)
            if (atomic_load(&os_state.collectors[i]) == id) return true;
        Sleep(1);
    }
    return false;
}

/* True when the collector returned within 2 s, far below its own timeout. */
static bool blocked_ended(struct blocked *run)
{
    bool ended = WaitForSingleObject(run->thread, 2000) == WAIT_OBJECT_0;
    if (!ended) WaitForSingleObject(run->thread, INFINITE);
    CloseHandle(run->thread);
    return ended;
}

CN_TEST(u_os_io_refused)
{
    char dir[OS_TEST_PATH], path[OS_TEST_PATH];
    os_test_dir("io_refused", dir);
    os_test_join(path, dir, "spill.tmp");
    os_file *file = nullptr;
    CN_CHECK(os_file_open(path, OS_WRITE | OS_TEMP, &file, nullptr) == CN_OK);
    // A read the OS refuses at once, on a port that refuses the packet, still reaches a collector already blocked.
    uint8_t buf[16];
    os_io req = request(file, OS_IO_READ, 0, buf, sizeof(buf));
    os_io *batch = &req;
    struct blocked run = {0};
    CN_CHECK(blocked_start(&run));
    Sleep(50);
    os_test_fault(OS_FAULT_PORT_POST);
    CN_CHECK(os_io_submit(&batch, 1) == CN_OK && os_test_fault_used(OS_FAULT_PORT_POST));
    CN_CHECK(blocked_ended(&run) && run.got == 1 && run.done[0] == &req);
    CN_CHECK(req.status != CN_OK && atomic_load(&req.done) == 1);
    // So does a wake the port refuses.
    run = (struct blocked){0};
    CN_CHECK(blocked_start(&run));
    Sleep(50);
    os_test_fault(OS_FAULT_PORT_POST);
    os_io_wake(0);
    CN_CHECK(blocked_ended(&run) && run.got == 0);
    // Refused with no collector to alert, the read is returned by the next collect at once.
    os_test_fault(OS_FAULT_PORT_POST);
    CN_CHECK(os_io_submit(&batch, 1) == CN_OK && os_test_fault_used(OS_FAULT_PORT_POST));
    os_io *done[2];
    uint64_t start = os_now_monotonic_ns();
    CN_CHECK(os_io_collect(done, 2, 5000) == 1 && done[0] == &req);
    CN_CHECK(os_now_monotonic_ns() - start < 2000000000ull);
    os_file_close(file);
    os_test_remove(dir);
}

static void count_completion(os_io *req)
{
    uint32_t *calls = req->owner;
    // The handler runs before the done word is published, and sees the final status.
    if (atomic_load_explicit(&req->done, memory_order_relaxed) == 0 && req->status == CN_OK) (*calls)++;
}

CN_TEST(u_os_io_complete)
{
    char dir[OS_TEST_PATH], path[OS_TEST_PATH];
    os_test_dir("io_complete", dir);
    os_test_join(path, dir, "done.db");
    void *slab = nullptr;
    CN_CHECK(os_mem_reserve(SLAB, &slab) == CN_OK && os_mem_commit(slab, SLAB) == CN_OK);
    os_file *file = nullptr;
    CN_CHECK(os_file_open(path, OS_READ | OS_WRITE | OS_CREATE_NEW | OS_DIRECT, &file, nullptr) == CN_OK);
    uint32_t calls = 0;
    os_io req = request(file, OS_IO_WRITE, 0, slab, file_align(file));
    req.complete = count_completion;
    req.owner = &calls;
    req.done = 1;
    os_io *batch = &req, *done = nullptr;
    CN_CHECK(os_io_submit(&batch, 1) == CN_OK && atomic_load_explicit(&req.done, memory_order_acquire) == 0);
    CN_CHECK(os_test_collect(&done, 1) && done == &req);
    CN_CHECK(atomic_load_explicit(&req.done, memory_order_acquire) == 1 && calls == 1);
    os_file_close(file);
    os_mem_release(slab, SLAB);
    os_test_remove(dir);
}

CN_TEST(u_os_io_alert_process)
{
    if (strcmp(os_test_mode(), "alertable") == 0) {
        // An APC that reaches this child ends its alertable wait (exit 1) or crashes it.
        HANDLE ready = OpenEventA(EVENT_MODIFY_STATE, FALSE, os_test_arg());
        SetEvent(ready);
        ExitProcess(SleepEx(1000, TRUE) == WAIT_IO_COMPLETION ? 1 : 0);
    }
    char exe[OS_TEST_PATH], line[OS_TEST_PATH * 2], event_name[64];
    snprintf(event_name, sizeof(event_name), "cn_os_alert_%lu", GetCurrentProcessId());
    HANDLE ready = CreateEventA(nullptr, TRUE, FALSE, event_name);
    GetModuleFileNameA(nullptr, exe, OS_TEST_PATH);
    snprintf(line, sizeof(line), "\"%s\" u_os_io_alert_process", exe);
    SetEnvironmentVariableA("CN_OS_CHILD", "alertable");
    SetEnvironmentVariableA("CN_OS_CHILD_ARG", event_name);
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
    STARTUPINFOA startup = {.cb = sizeof(startup)};
    PROCESS_INFORMATION child = {0};
    bool started =
        CreateProcessA(exe, line, nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &startup, &child);
    SetEnvironmentVariableA("CN_OS_CHILD", nullptr);
    SetEnvironmentVariableA("CN_OS_CHILD_ARG", nullptr);
    CN_CHECK(started && WaitForSingleObject(ready, 10000) == WAIT_OBJECT_0);
    // A collector's thread id, read after the collector left, may name a thread of another process.
    DWORD free_slot = 0;
    CN_CHECK(atomic_compare_exchange_strong(&os_state.collectors[OS_COLLECTORS - 1], &free_slot, child.dwThreadId));
    os_test_fault(OS_FAULT_PORT_POST);
    os_io_wake(0);
    atomic_store(&os_state.collectors[OS_COLLECTORS - 1], 0);
    CN_CHECK(os_test_fault_used(OS_FAULT_PORT_POST));
    os_io *done[1];
    CN_CHECK(os_io_collect(done, 1, 0) == 0); // takes the wake that the port refused
    DWORD code = UINT32_MAX;
    WaitForSingleObject(child.hProcess, INFINITE);
    GetExitCodeProcess(child.hProcess, &code);
    CloseHandle(child.hProcess);
    CloseHandle(child.hThread);
    CloseHandle(ready);
    CN_CHECK(code == 0);
}
