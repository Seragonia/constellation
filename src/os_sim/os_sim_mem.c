/* Address space: the only os_sim file that reserves, commits and releases memory. The engine's memory is real and
 * counted as the simulated process's private bytes; the store's is the test process's own. */
#include "os_sim_internal.h"

static struct os_sim_reservation *os_sim_reservation_of(const void *addr)
{
    for (uint32_t i = 0; i < OS_SIM_RESERVATIONS; i++) {
        struct os_sim_reservation *entry = &os_sim.reservations[i];
        if (entry->base == nullptr) continue;
        MEMORY_BASIC_INFORMATION info;
        if (VirtualQuery(addr, &info, sizeof(info)) != 0 && info.AllocationBase == entry->base) return entry;
    }
    return nullptr;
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
    void *reserved = VirtualAlloc(nullptr, bytes, MEM_RESERVE, PAGE_NOACCESS);
    if (reserved == nullptr) return CN_ERR_OS_COMMIT;
    *entry = (struct os_sim_reservation){.base = reserved};
    *base = reserved;
    return CN_OK;
}

/* Bytes of the pages of [addr, addr + bytes) not committed yet: a commit again of a committed page costs nothing. */
static uint64_t os_sim_uncommitted(const void *addr, uint64_t bytes)
{
    const uint8_t *first = (const uint8_t *)addr - (uintptr_t)addr % 4096;
    const uint8_t *page = first;
    const uint8_t *end = first + ((uintptr_t)addr % 4096 + bytes + 4095) / 4096 * 4096;
    uint64_t fresh = 0;
    while (page < end) {
        MEMORY_BASIC_INFORMATION info;
        SIZE_T queried = VirtualQuery(page, &info, sizeof(info));
        CN_ASSERT(queried != 0);
        const uint8_t *region_end = (const uint8_t *)info.BaseAddress + info.RegionSize;
        const uint8_t *stop = region_end < end ? region_end : end;
        if (info.State != MEM_COMMIT) fresh += (uint64_t)(stop - page);
        page = stop;
    }
    return fresh;
}

cn_status os_mem_commit(void *addr, uint64_t bytes)
{
    os_sim_step(OS_SIM_KIND_OTHER, bytes, true);
    CN_TRY(os_sim_fault_status(os_sim_fault_take(OS_SIM_CALL_COMMIT)));
    struct os_sim_reservation *entry = os_sim_reservation_of(addr);
    CN_ASSERT(entry != nullptr);
    uint64_t fresh = os_sim_uncommitted(addr, bytes);
    if (os_sim.cap != 0 && os_sim.committed + fresh > os_sim.cap) return CN_ERR_OS_COMMIT;
    if (VirtualAlloc(addr, bytes, MEM_COMMIT, PAGE_READWRITE) == nullptr) return CN_ERR_OS_COMMIT;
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
        *entry = (struct os_sim_reservation){0};
    }
    BOOL released = VirtualFree(base, 0, MEM_RELEASE);
    CN_ASSERT(released);
}

void *os_sim_region_reserve(uint64_t bytes)
{
    return VirtualAlloc(nullptr, bytes, MEM_RESERVE, PAGE_NOACCESS);
}

bool os_sim_region_commit(void *addr, uint64_t bytes)
{
    return VirtualAlloc(addr, bytes, MEM_COMMIT, PAGE_READWRITE) != nullptr;
}

void os_sim_region_decommit(void *addr, uint64_t bytes)
{
    if (bytes == 0) return;
    BOOL decommitted = VirtualFree(addr, bytes, MEM_DECOMMIT);
    CN_ASSERT(decommitted);
}
