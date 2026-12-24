/* Address space: the only os_sim file that reserves, commits and releases memory. The memory of the engine is real
 * and is counted as the private bytes of the simulated process. The memory of the store belongs to the test process
 * itself. */
#include "os_sim_internal.h"

#include <stdlib.h>
#ifndef _WIN32
#include <sys/mman.h>
#include <unistd.h>
#endif

enum : uint64_t { OS_SIM_MEM_PAGE = 4096, OS_SIM_RESERVE_ALIGN = 65536 };

static void *os_sim_host_reserve(uint64_t bytes)
{
#ifdef _WIN32
    return VirtualAlloc(nullptr, bytes, MEM_RESERVE, PAGE_NOACCESS);
#else
    // Reservations are 65,536-aligned, as every one is on Windows: the mapping is made larger and trimmed.
    uint64_t page = (uint64_t)sysconf(_SC_PAGESIZE);
    uint64_t length = (bytes + page - 1) / page * page, span = length + OS_SIM_RESERVE_ALIGN - page;
    uint8_t *mapped = mmap(nullptr, span, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (mapped == MAP_FAILED) return nullptr;
    uint64_t head = (OS_SIM_RESERVE_ALIGN - (uintptr_t)mapped % OS_SIM_RESERVE_ALIGN) % OS_SIM_RESERVE_ALIGN;
    if (head > 0) munmap(mapped, head);
    if (span - head > length) munmap(mapped + head + length, span - head - length);
    return mapped + head;
#endif
}

static bool os_sim_host_commit(void *addr, uint64_t bytes)
{
#ifdef _WIN32
    return VirtualAlloc(addr, bytes, MEM_COMMIT, PAGE_READWRITE) != nullptr;
#else
    // The host's page, which mprotect needs, is 16 KiB on an ARM64 Mac where the simulated one stays 4 KiB.
#if defined(__APPLE__) && defined(__aarch64__)
    const uintptr_t host_page = 16384;
#else
    const uintptr_t host_page = OS_SIM_MEM_PAGE;
#endif
    uint8_t *first = (uint8_t *)addr - (uintptr_t)addr % host_page;
    return mprotect(first, (size_t)((uint8_t *)addr + bytes - first), PROT_READ | PROT_WRITE) == 0;
#endif
}

static void os_sim_host_release(void *base, uint64_t bytes)
{
#ifdef _WIN32
    (void)bytes;
    BOOL released = VirtualFree(base, 0, MEM_RELEASE);
    CN_ASSERT(released);
#else
    int unmapped = munmap(base, bytes);
    CN_ASSERT(unmapped == 0);
#endif
}

static struct os_sim_reservation *os_sim_reservation_of(const void *addr)
{
    for (uint32_t i = 0; i < OS_SIM_RESERVATIONS; i++) {
        struct os_sim_reservation *entry = &os_sim.reservations[i];
        if (entry->base == nullptr) continue;
        if ((const uint8_t *)addr >= (const uint8_t *)entry->base &&
            (const uint8_t *)addr < (const uint8_t *)entry->base + entry->bytes)
            return entry;
    }
    return nullptr;
}

void os_sim_mem_reset(void)
{
    for (uint32_t i = 0; i < OS_SIM_RESERVATIONS; i++) free(os_sim.reservations[i].ranges);
}

cn_status os_mem_reserve(uint64_t bytes, void **base)
{
    *base = nullptr;
    os_sim_step(OS_SIM_KIND_OTHER, bytes, true);
    CN_TRY(os_sim_fault_status(os_sim_fault_take(OS_SIM_CALL_RESERVE)));
    struct os_sim_reservation *entry = nullptr;
    for (uint32_t i = 0; entry == nullptr && i < OS_SIM_RESERVATIONS; i++)
        if (os_sim.reservations[i].base == nullptr) entry = &os_sim.reservations[i];
    if (entry == nullptr) os_sim_trap("more than 256 reservations at once, a test-only bound");
    void *reserved = os_sim_host_reserve(bytes);
    if (reserved == nullptr) return CN_ERR_OS_COMMIT;
    *entry = (struct os_sim_reservation){.base = reserved, .bytes = bytes};
    *base = reserved;
    return CN_OK;
}

/* Bytes of the pages of [start, end) not committed yet: a commit again of a committed page costs nothing. */
static uint64_t os_sim_uncommitted(const struct os_sim_reservation *entry, uint64_t start, uint64_t end)
{
    uint64_t fresh = end - start;
    for (uint32_t i = 0; i < entry->range_count; i++) {
        uint64_t low = entry->ranges[i][0] > start ? entry->ranges[i][0] : start;
        uint64_t high = entry->ranges[i][1] < end ? entry->ranges[i][1] : end;
        if (low < high) fresh -= high - low;
    }
    return fresh;
}

/* Adds [start, end) to the committed ranges, merging the ones it touches; false when the host gives no memory. */
static bool os_sim_mark_committed(struct os_sim_reservation *entry, uint64_t start, uint64_t end)
{
    uint32_t first = 0;
    while (first < entry->range_count && entry->ranges[first][1] < start) first++;
    uint32_t last = first;
    while (last < entry->range_count && entry->ranges[last][0] <= end) {
        if (entry->ranges[last][0] < start) start = entry->ranges[last][0];
        if (entry->ranges[last][1] > end) end = entry->ranges[last][1];
        last++;
    }
    if (first == last) {
        if (entry->range_count == entry->range_cap) {
            uint32_t cap = entry->range_cap == 0 ? 8 : entry->range_cap * 2;
            void *grown = realloc(entry->ranges, (size_t)cap * sizeof entry->ranges[0]);
            if (grown == nullptr) return false;
            entry->ranges = grown;
            entry->range_cap = cap;
        }
        memmove(&entry->ranges[first + 1], &entry->ranges[first],
                (size_t)(entry->range_count - first) * sizeof entry->ranges[0]);
        entry->range_count++;
        last = first + 1;
    }
    entry->ranges[first][0] = start;
    entry->ranges[first][1] = end;
    memmove(&entry->ranges[first + 1], &entry->ranges[last],
            (size_t)(entry->range_count - last) * sizeof entry->ranges[0]);
    entry->range_count -= last - first - 1;
    return true;
}

cn_status os_mem_commit(void *addr, uint64_t bytes)
{
    os_sim_step(OS_SIM_KIND_OTHER, bytes, true);
    CN_TRY(os_sim_fault_status(os_sim_fault_take(OS_SIM_CALL_COMMIT)));
    struct os_sim_reservation *entry = os_sim_reservation_of(addr);
    CN_ASSERT(entry != nullptr);
    uint64_t offset = (uint64_t)((uint8_t *)addr - (uint8_t *)entry->base);
    uint64_t start = offset / OS_SIM_MEM_PAGE * OS_SIM_MEM_PAGE;
    uint64_t end = (offset + bytes + OS_SIM_MEM_PAGE - 1) / OS_SIM_MEM_PAGE * OS_SIM_MEM_PAGE;
    uint64_t fresh = os_sim_uncommitted(entry, start, end);
    if (os_sim.cap != 0 && os_sim.committed + fresh > os_sim.cap) return CN_ERR_OS_COMMIT;
    if (!os_sim_host_commit(addr, bytes) || !os_sim_mark_committed(entry, start, end)) return CN_ERR_OS_COMMIT;
    entry->committed += fresh;
    os_sim.committed += fresh;
    if (os_sim.committed > os_sim.peak) os_sim.peak = os_sim.committed;
    return CN_OK;
}

void os_mem_release(void *base, uint64_t bytes)
{
    if (base == nullptr) return;
    os_sim_step(OS_SIM_KIND_OTHER, bytes, true);
    struct os_sim_reservation *entry = os_sim_reservation_of(base);
    // A reservation made before the last reset is released without an account to settle.
    if (entry != nullptr) {
        os_sim.committed -= entry->committed;
        free(entry->ranges);
        *entry = (struct os_sim_reservation){0};
    }
    os_sim_host_release(base, bytes);
}

void *os_sim_region_reserve(uint64_t bytes)
{
    return os_sim_host_reserve(bytes);
}

bool os_sim_region_commit(void *addr, uint64_t bytes)
{
    return os_sim_host_commit(addr, bytes);
}

void os_sim_region_decommit(void *addr, uint64_t bytes)
{
    if (bytes == 0) return;
#ifdef _WIN32
    BOOL decommitted = VirtualFree(addr, bytes, MEM_DECOMMIT);
    CN_ASSERT(decommitted);
#else
    // Fresh anonymous pages in place of the old ones give their memory back and read as zeros, as a decommit does.
    void *fresh = mmap(addr, bytes, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED, -1, 0);
    CN_ASSERT(fresh == addr);
#endif
}
