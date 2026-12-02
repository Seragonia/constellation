/* Helpers for the os tests: scratch directories, wide paths and running this test binary as a child. */
#ifndef CN_OS_TEST_H
#define CN_OS_TEST_H

#include "cn_test.h"
#include "os_internal.h"

enum { OS_TEST_PATH = 400 };

/* A fresh directory <cwd>\os_<name>_<pid>; its path goes into dir. */
static inline void os_test_dir(const char *name, char dir[OS_TEST_PATH])
{
    char cwd[OS_TEST_PATH];
    GetCurrentDirectoryA(OS_TEST_PATH, cwd);
    snprintf(dir, OS_TEST_PATH, "%s\\os_%s_%lu", cwd, name, GetCurrentProcessId());
    CreateDirectoryA(dir, nullptr);
}

static inline void os_test_join(char out[OS_TEST_PATH], const char *dir, const char *name)
{
    snprintf(out, OS_TEST_PATH, "%s\\%s", dir, name);
}

/* Removes dir and its files and links (without following them); a test removes its own subdirectories first. */
static inline void os_test_remove(const char *dir)
{
    char pattern[OS_TEST_PATH], path[OS_TEST_PATH];
    os_test_join(pattern, dir, "*");
    WIN32_FIND_DATAA found;
    HANDLE search = FindFirstFileA(pattern, &found);
    if (search != INVALID_HANDLE_VALUE) {
        do {
            if (strcmp(found.cFileName, ".") == 0 || strcmp(found.cFileName, "..") == 0) continue;
            os_test_join(path, dir, found.cFileName);
            SetFileAttributesA(path, FILE_ATTRIBUTE_NORMAL);
            if (found.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
                RemoveDirectoryA(path);
            else
                DeleteFileA(path);
        } while (FindNextFileA(search, &found));
        FindClose(search);
    }
    RemoveDirectoryA(dir);
}

/* Runs this binary with only test id selected and CN_OS_CHILD=mode, CN_OS_CHILD_ARG=arg; returns its exit code. */
static inline uint32_t os_test_child(const char *id, const char *mode, const char *arg)
{
    char exe[OS_TEST_PATH], line[OS_TEST_PATH * 2];
    GetModuleFileNameA(nullptr, exe, OS_TEST_PATH);
    snprintf(line, sizeof(line), "\"%s\" %s", exe, id);
    SetEnvironmentVariableA("CN_OS_CHILD", mode);
    SetEnvironmentVariableA("CN_OS_CHILD_ARG", arg);
    // A trapping child must not open an error dialog.
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
    STARTUPINFOA startup = {.cb = sizeof(startup)};
    PROCESS_INFORMATION child = {0};
    DWORD code = UINT32_MAX;
    // Each child gets its own console without a window, so a console test can type into it.
    if (CreateProcessA(exe, line, nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &startup, &child)) {
        WaitForSingleObject(child.hProcess, INFINITE);
        GetExitCodeProcess(child.hProcess, &code);
        CloseHandle(child.hProcess);
        CloseHandle(child.hThread);
    }
    SetEnvironmentVariableA("CN_OS_CHILD", nullptr);
    SetEnvironmentVariableA("CN_OS_CHILD_ARG", nullptr);
    return code;
}

/* The child mode this process runs in, or "" in a normal run. */
static inline const char *os_test_mode(void)
{
    static char mode[64];
    if (GetEnvironmentVariableA("CN_OS_CHILD", mode, sizeof(mode)) == 0) mode[0] = 0;
    return mode;
}

/* The argument a child was given. */
static inline const char *os_test_arg(void)
{
    static char arg[OS_TEST_PATH];
    if (GetEnvironmentVariableA("CN_OS_CHILD_ARG", arg, sizeof(arg)) == 0) arg[0] = 0;
    return arg;
}

/* Waits until n requests completed into done[]; false after 10 s. */
static inline bool os_test_collect(os_io **done, uint32_t n)
{
    uint32_t got = 0;
    for (uint32_t tries = 0; got < n && tries < 100; tries++) got += os_io_collect(done + got, n - got, 100);
    return got == n;
}

static inline uint64_t os_test_calls(uint32_t kind)
{
    struct os_counters sum;
    os_counters_read(&sum);
    return sum.calls[kind];
}

/* Makes the next OS call that fault guards fail once, for failures the real OS gives no way to cause. */
static inline void os_test_fault(enum os_fault fault)
{
    atomic_fetch_or(&os_state.faults, (uint32_t)fault);
}

/* True when the armed fault was used, and disarms it. */
static inline bool os_test_fault_used(enum os_fault fault)
{
    return (atomic_fetch_and(&os_state.faults, ~(uint32_t)fault) & fault) == 0;
}

#endif
