/* Address space: the only file that reserves, commits and releases memory. */
#include "os_internal.h"

enum { OS_PAGE_BYTES = 4096 };

cn_status os_mem_reserve(uint64_t bytes, void **base)
{
    *base = nullptr;
    os_count(OS_CALL_OTHER);
    void *reserved = VirtualAlloc(nullptr, bytes, MEM_RESERVE, PAGE_NOACCESS);
    if (reserved == nullptr) return CN_ERR_OS_COMMIT;
    *base = reserved;
    return CN_OK;
}

// Reading each page makes it resident, so the commit is charged now and never faults later. This is not instrumented,
// because a thread's own stack below its frame is committed through here.
[[gnu::no_sanitize("address")]] cn_status os_mem_commit(void *addr, uint64_t bytes)
{
    os_count(OS_CALL_OTHER);
    if (VirtualAlloc(addr, bytes, MEM_COMMIT, PAGE_READWRITE) == nullptr) return CN_ERR_OS_COMMIT;
    // Reads from the start of addr's page, so that an unaligned range also touches its last page.
    uint64_t lead = (uintptr_t)addr % OS_PAGE_BYTES;
    const volatile uint8_t *page = (const uint8_t *)addr - lead;
    for (uint64_t at = 0; at < lead + bytes; at += OS_PAGE_BYTES) (void)page[at];
    return CN_OK;
}

bool os_mem_inherit(void *, uint64_t, bool)
{
    return true; // Windows has no fork
}

void os_mem_release(void *base, uint64_t bytes)
{
    (void)bytes; // Windows releases a whole reservation from its base
    if (base == nullptr) return;
    os_count(OS_CALL_OTHER);
    BOOL released = VirtualFree(base, 0, MEM_RELEASE);
    CN_ASSERT(released);
}
