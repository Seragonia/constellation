/* Address space: the only file that reserves, commits and releases memory. */
#include "os_internal.h"

#include <sys/mman.h>
#ifdef __APPLE__
#include <mach/mach.h>
#endif

#if defined(__APPLE__) && defined(__aarch64__)
enum { OS_PAGE_BYTES = 16384, OS_RESERVE_ALIGN = 65536 }; /* the page of an ARM64 Mac */
#else
enum { OS_PAGE_BYTES = 4096, OS_RESERVE_ALIGN = 65536 };
#endif

bool os_mem_inherit(void *base, uint64_t bytes, bool inherit)
{
#ifdef __APPLE__
    return minherit(base, bytes, inherit ? VM_INHERIT_COPY : VM_INHERIT_NONE) == 0;
#else
    return madvise(base, bytes, inherit ? MADV_DOFORK : MADV_DONTFORK) == 0;
#endif
}

// A reservation is an inaccessible private anonymous mapping, charged to nothing until os_mem_commit makes it writable.
// A forked child never inherits it, so a fork during a direct write from it never makes the parent's page
// copy-on-write (02-os.md).
cn_status os_mem_reserve(uint64_t bytes, void **base)
{
    *base = nullptr;
    uint64_t page = (uint64_t)sysconf(_SC_PAGESIZE);
    if (bytes == 0 || bytes > UINT64_MAX / 2 || page > OS_RESERVE_ALIGN) return CN_ERR_OS_COMMIT;
    // Slabs are 65,536-aligned as on Windows, where every reservation is: the mapping is made larger and trimmed.
    uint64_t length = (bytes + page - 1) / page * page, span = length + OS_RESERVE_ALIGN - page;
    os_count(OS_CALL_OTHER);
    uint8_t *mapped = mmap(nullptr, span, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (mapped == MAP_FAILED) return CN_ERR_OS_COMMIT;
    uint64_t head = (OS_RESERVE_ALIGN - (uintptr_t)mapped % OS_RESERVE_ALIGN) % OS_RESERVE_ALIGN;
    if (head > 0) munmap(mapped, head);
    if (span - head > length) munmap(mapped + head + length, span - head - length);
    void *reserved = mapped + head;
    bool kept = os_mem_inherit(reserved, bytes, false);
#ifndef __APPLE__
    (void)madvise(reserved, bytes, MADV_NOHUGEPAGE); // a huge page would commit 2 MiB for one touched slab
#endif
    if (!kept) {
        munmap(reserved, bytes);
        return CN_ERR_OS_COMMIT;
    }
    *base = reserved;
    return CN_OK;
}

// Writing each page makes it resident, so the commit is charged now and never faults later; Linux counts a writable
// private mapping against RLIMIT_DATA at the mprotect, and its pages against the cgroup at the touch. Not
// instrumented: a thread's own stack is committed through here.
[[gnu::no_sanitize("address")]] cn_status os_mem_commit(void *addr, uint64_t bytes)
{
    os_count(OS_CALL_OTHER);
    uint64_t lead = (uintptr_t)addr % OS_PAGE_BYTES;
    uint8_t *page = (uint8_t *)addr - lead;
    uint64_t span = (lead + bytes + OS_PAGE_BYTES - 1) / OS_PAGE_BYTES * OS_PAGE_BYTES;
    if (mprotect(page, span, PROT_READ | PROT_WRITE) != 0) return CN_ERR_OS_COMMIT;
    // A read of an untouched private page maps the shared zero page; a write takes a page of its own.
    for (uint64_t at = 0; at < span; at += OS_PAGE_BYTES) {
        volatile uint8_t *byte = page + at;
        *byte = *byte;
    }
    return CN_OK;
}

void os_mem_release(void *base, uint64_t bytes)
{
    if (base == nullptr) return;
    os_count(OS_CALL_OTHER);
    int released = munmap(base, bytes);
    CN_ASSERT(released == 0);
}
