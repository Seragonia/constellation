/* Memory reservation and commit, the process cap, clocks and entropy. */
#include "os_test.h"

#include <time.h>
#ifdef _WIN32
#include <psapi.h>
#else
#include <signal.h>
#include <sys/mman.h>
#include <sys/wait.h>
#endif

enum : uint64_t { MIB = 1 << 20 };

static void idle(void *arg)
{
    (void)arg;
}

/* Whether the page at addr is in memory. */
static bool resident(void *addr)
{
#ifdef _WIN32
    PSAPI_WORKING_SET_EX_INFORMATION page = {.VirtualAddress = addr};
    return K32QueryWorkingSetEx(GetCurrentProcess(), &page, sizeof(page)) && page.VirtualAttributes.Valid;
#else
#ifdef __APPLE__
    char vector = 0;
#else
    unsigned char vector = 0;
#endif
    return mincore(addr, 4096, &vector) == 0 && (vector & 1) != 0;
#endif
}

CN_TEST(u_os_mem_commit)
{
    void *base = nullptr;
    CN_CHECK(os_mem_reserve(1ull << 47, &base) == CN_ERR_OS_COMMIT && base == nullptr);
    CN_CHECK(os_mem_reserve(16 * MIB, &base) == CN_OK && base != nullptr);
    CN_CHECK((uintptr_t)base % 65536 == 0);
    uint64_t before = 0, after = 0, peak = 0;
    CN_CHECK(os_process_memory(&before, &peak) == CN_OK && peak >= before);
    CN_CHECK(os_mem_commit(base, 8 * MIB) == CN_OK);
    CN_CHECK(os_process_memory(&after, &peak) == CN_OK && after >= before + 8 * MIB && peak >= after);
    uint8_t *bytes = base;
    bytes[0] = 1;
    bytes[8 * MIB - 1] = 2;
    // Committing again keeps the contents.
    CN_CHECK(os_mem_commit(base, 8 * MIB) == CN_OK && bytes[0] == 1 && bytes[8 * MIB - 1] == 2);
    os_mem_release(base, 16 * MIB);
    os_mem_release(nullptr, 0);

    // An unaligned range is touched up to its last page.
    CN_CHECK(os_mem_reserve(65536, &base) == CN_OK && os_mem_commit((uint8_t *)base + 100, 4096) == CN_OK);
    CN_CHECK(resident((uint8_t *)base + 4096));
    os_mem_release(base, 65536);
}

CN_TEST(u_os_process_cap)
{
    if (strcmp(os_test_mode(), "cap") == 0) {
        // In a child: the cap holds commits, and a thread whose stack cannot be committed fails to start.
        uint64_t private_bytes = 0, peak = 0;
        void *base = nullptr;
        if (os_process_memory(&private_bytes, &peak) != CN_OK) os_test_exit(10);
        if (os_mem_reserve(512 * MIB, &base) != CN_OK) os_test_exit(11);
        uint64_t cap = 0;
        if (os_process_cap_get(&cap) != CN_ERR_NOT_FOUND || cap != 0) os_test_exit(18);
#ifdef __APPLE__
        // macOS enforces no cap on a process's private memory.
        os_test_exit(os_process_cap_set(private_bytes + 64 * MIB) == CN_ERR_UNSUPPORTED ? 0 : 12);
#endif
        if (os_process_cap_set(private_bytes + 64 * MIB) != CN_OK) os_test_exit(12);
        if (os_process_cap_get(&cap) != CN_OK || cap != private_bytes + 64 * MIB) os_test_exit(19);
        // A second cap could only lower the first, so it is refused.
        if (os_process_cap_set(private_bytes + 512 * MIB) != CN_ERR_ARGUMENT) os_test_exit(17);
        if (os_mem_commit(base, 256 * MIB) != CN_ERR_OS_COMMIT) os_test_exit(13);
        if (os_mem_commit(base, 8 * MIB) != CN_OK) os_test_exit(14);
        // A stack larger than the cap leaves is refused at start; a normal one still starts.
        if (os_thread_start(1, idle, nullptr, (uint32_t)(128 * MIB)) != CN_ERR_OS_COMMIT) os_test_exit(15);
        if (os_thread_start(1, idle, nullptr, 262144) != CN_OK) os_test_exit(16);
        os_thread_join(1);
        os_test_exit(0);
    }
    CN_CHECK(os_test_child("u_os_process_cap", "cap", "") == 0);
}

CN_TEST(u_os_machine)
{
    // There is at least one physical core and at most as many as logical processors. The memory is the installed RAM.
    uint64_t bytes = 0;
    uint32_t cores = 0;
    CN_CHECK(os_machine(&bytes, &cores) == CN_OK);
#ifdef _WIN32
    MEMORYSTATUSEX status = {.dwLength = sizeof(status)};
    CN_CHECK(GlobalMemoryStatusEx(&status) && bytes == status.ullTotalPhys && bytes >= 1ull << 30);
    CN_CHECK(cores >= 1 && cores <= GetActiveProcessorCount(ALL_PROCESSOR_GROUPS));
#else
    uint64_t pages = (uint64_t)sysconf(_SC_PHYS_PAGES), page = (uint64_t)sysconf(_SC_PAGESIZE);
    CN_CHECK(bytes == pages * page && bytes >= 1ull << 30);
    CN_CHECK(cores >= 1 && cores <= (uint64_t)sysconf(_SC_NPROCESSORS_CONF));
#endif
}

/* The counter behind os_now_monotonic_ns, in nanoseconds and converted as there. */
static uint64_t counter_ns(void)
{
#ifdef _WIN32
    LARGE_INTEGER ticks, frequency;
    QueryPerformanceCounter(&ticks);
    QueryPerformanceFrequency(&frequency);
    uint64_t count = (uint64_t)ticks.QuadPart, frequency_hz = (uint64_t)frequency.QuadPart;
    return count / frequency_hz * 1000000000ull + count % frequency_hz * 1000000000ull / frequency_hz;
#else
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (uint64_t)now.tv_sec * 1000000000ull + (uint64_t)now.tv_nsec;
#endif
}

CN_TEST(u_os_clock_entropy)
{
    // The monotonic clock moves by the sleep at least and by no more than the counter read around it.
    uint64_t outer_start = counter_ns();
    uint64_t start = os_now_monotonic_ns();
    cn_test_sleep(20);
    uint64_t later = os_now_monotonic_ns();
    uint64_t outer_later = counter_ns();
    CN_CHECK(later - start >= 15000000ull && later - start <= outer_later - outer_start);
    // The wall clock counts from 1970 like time(), read before and after it.
    uint64_t crt_before = (uint64_t)time(nullptr);
    uint64_t wall_s = os_now_wall_ns() / 1000000000ull;
    uint64_t crt_after = (uint64_t)time(nullptr);
    CN_CHECK(wall_s + 1 >= crt_before && wall_s <= crt_after + 1);

    uint8_t first[64] = {0}, second[64] = {0}, zero[64] = {0};
    CN_CHECK(os_random(first, sizeof(first)) == CN_OK && os_random(second, sizeof(second)) == CN_OK);
    CN_CHECK(memcmp(first, zero, sizeof(zero)) != 0 && memcmp(first, second, sizeof(first)) != 0);
    CN_CHECK(os_random(first, 0) == CN_OK);
    CN_CHECK(os_process_id() == cn_test_pid());
}

CN_TEST(u_os_runtime_claim)
{
    if (strcmp(os_test_mode(), "claimed") == 0) {
        // In a child where another copy of the engine already holds the mark.
        if (cn_test_mark_take() != 1) os_test_exit(10);
        if (os_runtime_claim() != CN_ERR_RUNTIME_MISMATCH) os_test_exit(11);
        if (os_runtime_claim() != CN_ERR_RUNTIME_MISMATCH) os_test_exit(12);
        os_test_exit(0);
    }
    // This copy claims the mark and may claim it again. Once released, the mark is gone until the next claim.
    CN_CHECK(os_runtime_claim() == CN_OK && os_runtime_claim() == CN_OK);
    CN_CHECK(os_test_child("u_os_runtime_claim", "claimed", "") == 0);
    os_runtime_release();
    os_runtime_release();
    CN_CHECK(cn_test_mark_take() == 1);
    cn_test_mark_drop();
    CN_CHECK(os_runtime_claim() == CN_OK);
    CN_CHECK(cn_test_mark_take() == 0);
}

#ifndef _WIN32
/* A forked child that lives on holds no part of the mark: the parent releases it and claims it again. */
CN_TEST(u_os_runtime_fork)
{
    int ready[2], done[2];
    char byte = 0;
    CN_CHECK(os_runtime_claim() == CN_OK && pipe(ready) == 0 && pipe(done) == 0);
    pid_t child = fork();
    if (child == 0) {
        close(done[1]);
        _exit(write(ready[1], &byte, 1) == 1 && read(done[0], &byte, 1) == 0 ? 0 : 1);
    }
    CN_CHECK(child > 0 && read(ready[0], &byte, 1) == 1);
    os_runtime_release();
    cn_status again = os_runtime_claim();
    close(done[1]);
    int status = 0;
    CN_CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    close(ready[0]), close(ready[1]), close(done[0]);
    CN_CHECK(again == CN_OK);
}
#endif

CN_TEST(u_os_cli_init)
{
#ifdef _WIN32
    if (strcmp(os_test_mode(), "cli") == 0) {
        // In a child: the boxes are off, and the state directory is made under LOCALAPPDATA, here a test directory.
        static _Atomic uint32_t interrupts;
        if (os_cli_init(&interrupts) != CN_OK) ExitProcess(10);
        UINT wanted = SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX | SEM_NOOPENFILEERRORBOX;
        if ((GetErrorMode() & wanted) != wanted) ExitProcess(11);
        if (!SetEnvironmentVariableA("LOCALAPPDATA", os_test_arg())) ExitProcess(12);
        char state[OS_TEST_PATH], expected[OS_TEST_PATH];
        os_test_join(expected, os_test_arg(), "constellation");
        if (os_state_dir(state, sizeof(state)) != CN_OK || strcmp(state, expected) != 0) ExitProcess(13);
        if (GetFileAttributesA(state) == INVALID_FILE_ATTRIBUTES) ExitProcess(14);
        if (os_state_dir(state, sizeof(state)) != CN_OK || os_state_dir(state, 4) != CN_ERR_ARGUMENT) ExitProcess(15);
        ExitProcess(0);
    }
    char dir[OS_TEST_PATH], state[OS_TEST_PATH];
    os_test_dir("cli_init", dir);
    CN_CHECK(os_test_child("u_os_cli_init", "cli", dir) == 0);
    os_test_join(state, dir, "constellation");
    RemoveDirectoryA(state);
    os_test_remove(dir);
#else
#ifdef __APPLE__
    static const char *const made[] = {"Library", "Library/Application Support",
                                       "Library/Application Support/constellation"};
#else
    static const char *const made[] = {"constellation"};
#endif
    enum { MADE = sizeof(made) / sizeof(made[0]) };
    if (strcmp(os_test_mode(), "cli") == 0) {
        // In a child: a closed pipe is no signal, an interrupt is counted, and the state directory is made under the
        // directory the environment names, here a test directory.
        static _Atomic uint32_t interrupts;
        if (os_cli_init(&interrupts) != CN_OK) os_test_exit(10);
        struct sigaction pipe_action;
        if (sigaction(SIGPIPE, nullptr, &pipe_action) != 0 || pipe_action.sa_handler != SIG_IGN) os_test_exit(11);
        if (raise(SIGINT) != 0 || atomic_load(&interrupts) != 1) os_test_exit(16);
#ifdef __APPLE__
        cn_test_set_env("HOME", os_test_arg());
#else
        cn_test_set_env("XDG_STATE_HOME", os_test_arg());
#endif
        char state[OS_TEST_PATH], expected[OS_TEST_PATH];
        os_test_join(expected, os_test_arg(), made[MADE - 1]);
        if (os_state_dir(state, sizeof(state)) != CN_OK || strcmp(state, expected) != 0) os_test_exit(13);
        if (!cn_test_exists(state)) os_test_exit(14);
        if (os_state_dir(state, sizeof(state)) != CN_OK || os_state_dir(state, 4) != CN_ERR_ARGUMENT) os_test_exit(15);
        os_test_exit(0);
    }
    char dir[OS_TEST_PATH], state[OS_TEST_PATH];
    os_test_dir("cli_init", dir);
    CN_CHECK(os_test_child("u_os_cli_init", "cli", dir) == 0);
    for (uint32_t i = MADE; i > 0; i--) {
        os_test_join(state, dir, made[i - 1]);
        cn_test_rmdir(state);
    }
    os_test_remove(dir);
#endif
}

#ifndef _WIN32
/* A pool source of one block, of memory that a forked child does not get, as the arena is. */
static void *fork_block;

static void *fork_block_take(void *)
{
    void *block = fork_block;
    fork_block = nullptr;
    return block;
}

static void fork_block_give(void *, void *block)
{
    fork_block = block;
}

CN_TEST(u_os_fork_close)
{
    // A forked child closes its copies of the engine's descriptors at once, so the lock lives with the parent alone.
    // Enough files are open that the last one's object is in a block of the pool source.
    enum { MANY = 8 * 64, BLOCK = 65536 };
    static os_file *files[MANY];
    char dir[OS_TEST_PATH], path[OS_TEST_PATH];
    os_test_dir("fork_close", dir);
    os_test_join(path, dir, "locked.db");
    os_file *file = nullptr;
    os_dir *held = nullptr;
    CN_CHECK(os_file_open(path, OS_READ | OS_WRITE | OS_CREATE_NEW | OS_LOCK_EXCLUSIVE, &file, nullptr) == CN_OK);
    CN_CHECK(os_dir_open(dir, &held, nullptr) == CN_OK);
    CN_CHECK(os_mem_reserve(BLOCK, &fork_block) == CN_OK && os_mem_commit(fork_block, BLOCK) == CN_OK);
    os_pool_source(&(struct os_block_source){.take = fork_block_take, .give = fork_block_give, .block_bytes = BLOCK});
    uint32_t opened = 0;
    while (opened < MANY && fork_block != nullptr && os_file_open(path, OS_READ, &files[opened], nullptr) == CN_OK)
        opened++;
    CN_CHECK(opened > 0 && fork_block == nullptr);
    const int last = files[opened - 1]->fd;
    int ready[2], finish[2];
    CN_CHECK(pipe(ready) == 0 && pipe(finish) == 0);
    pid_t child = fork();
    if (child == 0) {
        // Only calls that are safe after a fork: the child reports, then waits for the parent's word.
        char closed = fcntl(file->fd, F_GETFD) == -1 && errno == EBADF && fcntl(held->fd, F_GETFD) == -1 &&
                      fcntl(last, F_GETFD) == -1;
        char word = 0;
        close(finish[1]);
        bool told = write(ready[1], &closed, 1) == 1 && read(finish[0], &word, 1) == 1;
        _exit(told ? 0 : 1);
    }
    CN_CHECK(child > 0);
    close(ready[1]); // so that the read ends when the child dies in its fork handler
    char closed = 0;
    CN_CHECK(read(ready[0], &closed, 1) == 1 && closed == 1);
    // The parent's lock still holds; closed in the parent while the child lives, it is free again.
    os_file *other = nullptr;
    CN_CHECK(os_file_open(path, OS_READ | OS_LOCK_SHARED, &other, nullptr) == CN_ERR_LOCKED);
    os_file_close(file);
    CN_CHECK(os_file_open(path, OS_READ | OS_WRITE | OS_LOCK_EXCLUSIVE, &file, nullptr) == CN_OK);
    CN_CHECK(write(finish[1], "x", 1) == 1);
    int status = 1;
    CN_CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    close(ready[0]), close(finish[0]), close(finish[1]);
    for (uint32_t i = 0; i < opened; i++) os_file_close(files[i]);
    os_file_close(file);
    os_dir_close(held);
    os_pool_source(nullptr);
    os_mem_release(fork_block, BLOCK);
    os_test_remove(dir);
}
#endif
