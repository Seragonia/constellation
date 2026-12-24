/* The machine's memory and cores, in a file of its own so that a test double of os_machine can stand in without a
 * clash. */
#include "os_internal.h"

/* The first answer is kept: under a process cap below what the process already uses, the calls below fail. */
static _Atomic bool machine_known;
static uint64_t machine_bytes;
static uint32_t machine_cores;

cn_status os_machine(uint64_t *physical_bytes, uint32_t *physical_cores)
{
    if (atomic_load_explicit(&machine_known, memory_order_acquire)) {
        *physical_bytes = machine_bytes;
        *physical_cores = machine_cores;
        return CN_OK;
    }
    *physical_bytes = 0;
    *physical_cores = 0;
    MEMORYSTATUSEX status = {.dwLength = sizeof(status)};
    os_count(OS_CALL_OTHER);
    if (!GlobalMemoryStatusEx(&status)) return CN_ERR_IO;
    // One entry per physical core across every processor group. The first call only gets the size of the list.
    DWORD len = 0;
    os_count(OS_CALL_OTHER);
    if (GetLogicalProcessorInformationEx(RelationProcessorCore, nullptr, &len) ||
        GetLastError() != ERROR_INSUFFICIENT_BUFFER)
        return CN_ERR_IO;
    os_count(OS_CALL_OTHER);
    uint8_t *list = VirtualAlloc(nullptr, len, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (list == nullptr) return CN_ERR_IO;
    os_count(OS_CALL_OTHER);
    bool ok =
        GetLogicalProcessorInformationEx(RelationProcessorCore, (SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX *)list, &len);
    uint32_t cores = 0;
    for (DWORD at = 0; ok && at < len; at += ((SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX *)(list + at))->Size) cores++;
    VirtualFree(list, 0, MEM_RELEASE);
    if (!ok || cores == 0) return CN_ERR_IO;
    *physical_bytes = machine_bytes = status.ullTotalPhys;
    *physical_cores = machine_cores = cores;
    atomic_store_explicit(&machine_known, true, memory_order_release);
    return CN_OK;
}
