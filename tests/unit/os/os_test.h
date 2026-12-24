/* Helpers for the os tests: scratch directories, links and running this test binary as a child. */
#ifndef CN_OS_TEST_H
#define CN_OS_TEST_H

#include "cn_test.h"
#include "os_internal.h"

#include <stdlib.h>
#include <string.h>
#ifndef _WIN32
#include <dirent.h>
#endif

enum { OS_TEST_PATH = 400 };

/* A fresh directory <cwd>/os_<name>_<pid>; its path goes into dir. */
static inline void os_test_dir(const char *name, char dir[OS_TEST_PATH])
{
    char cwd[OS_TEST_PATH];
    cn_test_cwd(cwd, OS_TEST_PATH);
    snprintf(dir, OS_TEST_PATH, "%s" OS_SEP "os_%s_%lu", cwd, name, cn_test_pid());
    cn_test_mkdir(dir);
}

static inline void os_test_join(char out[OS_TEST_PATH], const char *dir, const char *name)
{
    snprintf(out, OS_TEST_PATH, "%s" OS_SEP "%s", dir, name);
}

/* Whether two paths name the same place as the file system compares names. */
static inline bool os_test_same_path(const char *left, const char *right)
{
#ifdef _WIN32
    return _stricmp(left, right) == 0;
#else
    return strcmp(left, right) == 0;
#endif
}

/* A symbolic link at link to target, made as a directory link when directory is set (Windows tells them apart). */
static inline bool os_test_symlink(const char *link, const char *target, bool directory)
{
#ifdef _WIN32
    DWORD flags = SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE | (directory ? SYMBOLIC_LINK_FLAG_DIRECTORY : 0);
    return CreateSymbolicLinkA(link, target, flags) != 0;
#else
    (void)directory;
    return symlink(target, link) == 0;
#endif
}

/* Removes dir and its files and links, without following the links. A test removes its own subdirectories first. */
static inline void os_test_remove(const char *dir)
{
    char path[OS_TEST_PATH];
#ifdef _WIN32
    char pattern[OS_TEST_PATH];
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
#else
    DIR *listing = opendir(dir);
    for (struct dirent *entry; listing != nullptr && (entry = readdir(listing)) != nullptr;) {
        if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0) continue;
        os_test_join(path, dir, entry->d_name);
        struct stat st;
        if (lstat(path, &st) == 0 && S_ISDIR(st.st_mode))
            rmdir(path);
        else
            unlink(path);
    }
    if (listing != nullptr) closedir(listing);
    rmdir(dir);
#endif
}

/* Runs this binary with only test id selected and with CN_OS_CHILD=mode, CN_OS_CHILD_ARG=arg. Returns its exit code. */
static inline uint32_t os_test_child(const char *id, const char *mode, const char *arg)
{
    cn_test_set_env("CN_OS_CHILD_ARG", arg);
    uint32_t code = cn_test_child(id, "CN_OS_CHILD", mode);
    cn_test_set_env("CN_OS_CHILD_ARG", nullptr);
    return code;
}

/* The child mode in which the process is run, or "" for a normal run. */
static inline const char *os_test_mode(void)
{
    return cn_test_env("CN_OS_CHILD");
}

/* The argument a child was given. */
static inline const char *os_test_arg(void)
{
    return cn_test_env("CN_OS_CHILD_ARG");
}

/* Ends a child at once with code. */
[[noreturn]] static inline void os_test_exit(uint32_t code)
{
#ifdef _WIN32
    ExitProcess(code);
#else
    _exit((int)code);
#endif
}

/* Waits until n requests completed into done[]; true, so it chains after their submit in one check. A request that
 * never completes hangs the test, which the ctest timeout reports. */
static inline bool os_test_collect(os_io **done, uint32_t n)
{
    for (uint32_t got = 0; got < n;) got += os_io_collect(done + got, n - got, UINT32_MAX);
    return true;
}

static inline uint64_t os_test_calls(uint32_t kind)
{
    struct os_counters sum;
    os_counters_read(&sum);
    return sum.calls[kind];
}

/* Makes the next OS call that fault guards fail once, for failures that the real OS gives no way to cause. */
static inline void os_test_fault(enum os_fault fault)
{
    atomic_fetch_or(&os_state.faults, (uint32_t)fault);
}

/* True when the armed fault was used. Also disarms it. */
static inline bool os_test_fault_used(enum os_fault fault)
{
    return (atomic_fetch_and(&os_state.faults, ~(uint32_t)fault) & fault) == 0;
}

#endif
