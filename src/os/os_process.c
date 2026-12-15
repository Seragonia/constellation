/* The process: id, memory counters, the memory cap and the thread count. */
#include "os_internal.h"

#include <psapi.h>
#include <tlhelp32.h>

uint32_t os_process_id(void)
{
    // Read from the thread's own block, no system call, so it is not counted as one.
    return GetCurrentProcessId();
}

cn_status os_process_memory(uint64_t *private_bytes, uint64_t *peak_bytes)
{
    *private_bytes = 0;
    *peak_bytes = 0;
    PROCESS_MEMORY_COUNTERS_EX counters = {.cb = sizeof(counters)};
    os_count(OS_CALL_OTHER);
    if (!K32GetProcessMemoryInfo(GetCurrentProcess(), (PROCESS_MEMORY_COUNTERS *)&counters, sizeof(counters)))
        return CN_ERR_IO;
    *private_bytes = counters.PrivateUsage;
    *peak_bytes = counters.PeakPagefileUsage;
    return CN_OK;
}

cn_status os_process_cap_set(uint64_t bytes)
{
    // A second job nested in the first could only lower the cap, never raise it, so the cap is set once.
    if (atomic_exchange_explicit(&os_state.cap_taken, true, memory_order_acq_rel)) return CN_ERR_ARGUMENT;
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limit = {
        .BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_PROCESS_MEMORY,
        .ProcessMemoryLimit = (SIZE_T)bytes,
    };
    os_count(OS_CALL_OTHER);
    HANDLE job = CreateJobObjectW(nullptr, nullptr);
    if (job == nullptr) {
        atomic_store_explicit(&os_state.cap_taken, false, memory_order_release);
        return CN_ERR_UNSUPPORTED;
    }
    os_count(OS_CALL_OTHER);
    bool ok = SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limit, sizeof(limit));
    os_count(OS_CALL_OTHER);
    ok = ok && AssignProcessToJobObject(job, GetCurrentProcess());
    // The process keeps its job alive; the handle is not needed once it is assigned.
    CloseHandle(job);
    if (!ok) atomic_store_explicit(&os_state.cap_taken, false, memory_order_release);
    return ok ? CN_OK : CN_ERR_UNSUPPORTED;
}

cn_status os_process_cap_get(uint64_t *bytes)
{
    *bytes = 0;
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limit = {0};
    os_count(OS_CALL_OTHER);
    // A null handle names the job the process is in; outside any job the query fails.
    if (!QueryInformationJobObject(nullptr, JobObjectExtendedLimitInformation, &limit, sizeof(limit), nullptr))
        return CN_ERR_NOT_FOUND;
    uint64_t cap = UINT64_MAX;
    DWORD flags = limit.BasicLimitInformation.LimitFlags;
    if ((flags & JOB_OBJECT_LIMIT_PROCESS_MEMORY) != 0) cap = limit.ProcessMemoryLimit;
    if ((flags & JOB_OBJECT_LIMIT_JOB_MEMORY) != 0 && limit.JobMemoryLimit < cap) cap = limit.JobMemoryLimit;
    if (cap == UINT64_MAX) return CN_ERR_NOT_FOUND;
    *bytes = cap;
    return CN_OK;
}

cn_status os_runtime_claim(void)
{
    if (atomic_load_explicit(&os_state.claimed, memory_order_acquire)) return CN_OK;
    static const wchar_t prefix[] = L"Local\\constellation-runtime-";
    wchar_t name[sizeof(prefix) / sizeof(prefix[0]) + 10];
    uint32_t len = sizeof(prefix) / sizeof(prefix[0]) - 1;
    wmemcpy(name, prefix, len);
    wchar_t digits[10];
    uint32_t count = 0;
    for (DWORD pid = GetCurrentProcessId(); count == 0 || pid != 0; pid /= 10)
        digits[count++] = (wchar_t)(L'0' + pid % 10);
    while (count > 0) name[len++] = digits[--count];
    name[len] = 0;
    os_count(OS_CALL_OTHER);
    HANDLE mark = CreateMutexW(nullptr, false, name);
    if (mark == nullptr) return CN_ERR_IO;
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        CloseHandle(mark);
        return CN_ERR_RUNTIME_MISMATCH;
    }
    // The handle stays open until os_runtime_release or the end of the process, either of which removes the mark.
    os_state.mark = mark;
    atomic_store_explicit(&os_state.claimed, true, memory_order_release);
    return CN_OK;
}

void os_runtime_release(void)
{
    if (!atomic_exchange_explicit(&os_state.claimed, false, memory_order_acq_rel)) return;
    CloseHandle(os_state.mark);
    os_state.mark = nullptr;
}

uint32_t os_thread_count(void)
{
    os_count(OS_CALL_OTHER);
    HANDLE snapshot =
        os_fault(OS_FAULT_SNAPSHOT) ? INVALID_HANDLE_VALUE : CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snapshot == INVALID_HANDLE_VALUE) return 0; // the calling thread always counts, so 0 says "could not list"
    DWORD self = GetCurrentProcessId();
    uint32_t n = 0;
    THREADENTRY32 entry = {.dwSize = sizeof(entry)};
    for (BOOL more = Thread32First(snapshot, &entry); more; more = Thread32Next(snapshot, &entry))
        if (entry.th32OwnerProcessID == self) n++;
    CloseHandle(snapshot);
    return n;
}
