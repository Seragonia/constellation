/* Memory reservation and commit, the process cap, clocks and entropy. */
#include "os_test.h"

#include <psapi.h>
#include <time.h>

enum : uint64_t { MIB = 1 << 20 };

static void idle(void *arg)
{
    (void)arg;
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
    PSAPI_WORKING_SET_EX_INFORMATION page = {.VirtualAddress = (uint8_t *)base + 4096};
    CN_CHECK(K32QueryWorkingSetEx(GetCurrentProcess(), &page, sizeof(page)) && page.VirtualAttributes.Valid);
    os_mem_release(base, 65536);
}

CN_TEST(u_os_process_cap)
{
    if (strcmp(os_test_mode(), "cap") == 0) {
        // In a child: the cap holds commits, and a thread whose stack cannot be committed fails to start.
        uint64_t private_bytes = 0, peak = 0;
        void *base = nullptr;
        if (os_process_memory(&private_bytes, &peak) != CN_OK) ExitProcess(10);
        if (os_mem_reserve(512 * MIB, &base) != CN_OK) ExitProcess(11);
        uint64_t cap = 0;
        if (os_process_cap_get(&cap) != CN_ERR_NOT_FOUND || cap != 0) ExitProcess(18);
        if (os_process_cap_set(private_bytes + 64 * MIB) != CN_OK) ExitProcess(12);
        if (os_process_cap_get(&cap) != CN_OK || cap != private_bytes + 64 * MIB) ExitProcess(19);
        // A second cap could only lower the first, so it is refused.
        if (os_process_cap_set(private_bytes + 512 * MIB) != CN_ERR_ARGUMENT) ExitProcess(17);
        if (os_mem_commit(base, 256 * MIB) != CN_ERR_OS_COMMIT) ExitProcess(13);
        if (os_mem_commit(base, 8 * MIB) != CN_OK) ExitProcess(14);
        // A stack larger than the cap leaves is refused at start; a normal one still starts.
        if (os_thread_start(1, idle, nullptr, (uint32_t)(128 * MIB)) != CN_ERR_OS_COMMIT) ExitProcess(15);
        if (os_thread_start(1, idle, nullptr, 262144) != CN_OK) ExitProcess(16);
        os_thread_join(1);
        ExitProcess(0);
    }
    CN_CHECK(os_test_child("u_os_process_cap", "cap", "") == 0);
}

CN_TEST(u_os_machine)
{
    // Physical cores are at least one and at most the logical processors; memory is the installed RAM.
    uint64_t bytes = 0;
    uint32_t cores = 0;
    CN_CHECK(os_machine(&bytes, &cores) == CN_OK);
    MEMORYSTATUSEX status = {.dwLength = sizeof(status)};
    CN_CHECK(GlobalMemoryStatusEx(&status) && bytes == status.ullTotalPhys && bytes >= 1ull << 30);
    CN_CHECK(cores >= 1 && cores <= GetActiveProcessorCount(ALL_PROCESSOR_GROUPS));
}

CN_TEST(u_os_clock_entropy)
{
    uint64_t start = os_now_monotonic_ns();
    Sleep(20);
    uint64_t later = os_now_monotonic_ns();
    CN_CHECK(later - start >= 15000000ull && later - start < 5000000000ull);
    // The wall clock counts from 1970 like time().
    uint64_t wall_s = os_now_wall_ns() / 1000000000ull;
    uint64_t crt_s = (uint64_t)time(nullptr);
    CN_CHECK(wall_s + 2 >= crt_s && wall_s <= crt_s + 2);

    uint8_t first[64] = {0}, second[64] = {0}, zero[64] = {0};
    CN_CHECK(os_random(first, sizeof(first)) == CN_OK && os_random(second, sizeof(second)) == CN_OK);
    CN_CHECK(memcmp(first, zero, sizeof(zero)) != 0 && memcmp(first, second, sizeof(first)) != 0);
    CN_CHECK(os_random(first, 0) == CN_OK);
    CN_CHECK(os_process_id() == GetCurrentProcessId());
}

CN_TEST(u_os_runtime_claim)
{
    if (strcmp(os_test_mode(), "claimed") == 0) {
        // In a child where another copy of the engine already holds the mark.
        wchar_t name[64];
        swprintf(name, 64, L"Local\\constellation-runtime-%lu", GetCurrentProcessId());
        HANDLE other = CreateMutexW(nullptr, false, name);
        if (other == nullptr) ExitProcess(10);
        if (os_runtime_claim() != CN_ERR_RUNTIME_MISMATCH) ExitProcess(11);
        if (os_runtime_claim() != CN_ERR_RUNTIME_MISMATCH) ExitProcess(12);
        ExitProcess(0);
    }
    // This copy claims the mark and may claim it again; once released, the mark is gone until the next claim.
    CN_CHECK(os_runtime_claim() == CN_OK && os_runtime_claim() == CN_OK);
    CN_CHECK(os_test_child("u_os_runtime_claim", "claimed", "") == 0);
    wchar_t name[64];
    swprintf(name, 64, L"Local\\constellation-runtime-%lu", GetCurrentProcessId());
    os_runtime_release();
    os_runtime_release();
    HANDLE probe = CreateMutexW(nullptr, false, name);
    CN_CHECK(probe != nullptr && GetLastError() != ERROR_ALREADY_EXISTS);
    CloseHandle(probe);
    CN_CHECK(os_runtime_claim() == CN_OK);
    probe = CreateMutexW(nullptr, false, name);
    CN_CHECK(probe != nullptr && GetLastError() == ERROR_ALREADY_EXISTS);
    CloseHandle(probe);
}

CN_TEST(u_os_cli_init)
{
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
}
