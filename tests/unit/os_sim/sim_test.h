/* Helpers for the os_sim tests: an aligned buffer and one asynchronous transfer at a time. */
#ifndef CN_SIM_TEST_H
#define CN_SIM_TEST_H

#include "cn_test.h"
#include "os_sim.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

enum { SIM_TEST_SLAB = 65536 };

/* A committed 64 KiB buffer, released with os_mem_release(buf, SIM_TEST_SLAB). */
static inline uint8_t *sim_test_slab(void)
{
    void *slab = nullptr;
    if (os_mem_reserve(SIM_TEST_SLAB, &slab) != CN_OK) return nullptr;
    if (os_mem_commit(slab, SIM_TEST_SLAB) != CN_OK) return nullptr;
    return slab;
}

/* Submits one request and collects it; returns its status, its byte count in *done when done is not nullptr. */
static inline cn_status sim_test_io(os_file *file, uint8_t op, uint64_t offset, uint8_t *buf, uint32_t len,
                                    uint32_t *done)
{
    os_io req = {.file = file, .offset = offset, .buf = buf, .len = len, .op = op};
    os_io *batch = &req, *collected = nullptr;
    if (os_io_submit(&batch, 1) != CN_OK) return CN_ERR_INTERNAL;
    while (os_io_collect(&collected, 1, 1000) == 0) {
    }
    if (done != nullptr) *done = req.done_len;
    return req.status;
}

/* Collects one completion into *done, waiting as long as a real collector would; false if none came. */
static inline bool sim_test_collect(os_io **done)
{
    for (uint32_t tries = 0; tries < 100; tries++)
        if (os_io_collect(done, 1, 100) == 1) return true;
    return false;
}

/* Opens path for asynchronous read and write, creating it when create. */
static inline os_file *sim_test_open(const char *path, bool create)
{
    os_file *file = nullptr;
    uint32_t flags = OS_READ | OS_WRITE | OS_DIRECT | (create ? OS_CREATE_NEW : 0);
    return os_file_open(path, flags, &file, nullptr) == CN_OK ? file : nullptr;
}

/* Runs this test binary on test id alone with CN_SIM_CHILD=mode; returns its exit code. */
static inline uint32_t sim_test_child(const char *id, const char *mode)
{
    char exe[MAX_PATH], line[MAX_PATH + 64];
    GetModuleFileNameA(nullptr, exe, MAX_PATH);
    snprintf(line, sizeof(line), "\"%s\" %s", exe, id);
    SetEnvironmentVariableA("CN_SIM_CHILD", mode);
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX); // a trapping child opens no dialog
    STARTUPINFOA startup = {.cb = sizeof(startup)};
    PROCESS_INFORMATION child = {0};
    DWORD code = UINT32_MAX;
    if (CreateProcessA(exe, line, nullptr, nullptr, FALSE, 0, nullptr, nullptr, &startup, &child)) {
        WaitForSingleObject(child.hProcess, INFINITE);
        GetExitCodeProcess(child.hProcess, &code);
        CloseHandle(child.hProcess);
        CloseHandle(child.hThread);
    }
    SetEnvironmentVariableA("CN_SIM_CHILD", nullptr);
    return code;
}

/* The child mode of this process, or "" in a normal run. */
static inline const char *sim_test_mode(void)
{
    static char mode[32];
    if (GetEnvironmentVariableA("CN_SIM_CHILD", mode, sizeof(mode)) == 0) mode[0] = 0;
    return mode;
}

/* Whether every byte of buf[0, len) equals value. */
static inline bool sim_test_filled(const uint8_t *buf, uint32_t len, uint8_t value)
{
    for (uint32_t i = 0; i < len; i++)
        if (buf[i] != value) return false;
    return true;
}

#endif
