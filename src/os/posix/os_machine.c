/* The machine's memory and cores; its own file so a test double of os_machine can stand in without a clash. */
#include "os_internal.h"

#ifdef __APPLE__
#include <sys/sysctl.h>

static cn_status os_machine_read(uint64_t *physical_bytes, uint32_t *physical_cores)
{
    uint64_t bytes = 0;
    int32_t cores = 0;
    size_t bytes_len = sizeof bytes, cores_len = sizeof cores;
    os_count(OS_CALL_OTHER);
    if (sysctlbyname("hw.memsize", &bytes, &bytes_len, nullptr, 0) != 0) return CN_ERR_IO;
    os_count(OS_CALL_OTHER);
    if (sysctlbyname("hw.physicalcpu", &cores, &cores_len, nullptr, 0) != 0 || cores <= 0) return CN_ERR_IO;
    *physical_bytes = bytes;
    *physical_cores = (uint32_t)cores;
    return CN_OK;
}
#else
#include <stdio.h>

/* Whether cpu is the first logical processor of its core: the first number of its thread_siblings_list. A system
 * without the topology files counts each logical processor as a core. */
static bool os_core_first(uint32_t cpu)
{
    char path[96], text[32] = {0};
    snprintf(path, sizeof path, "/sys/devices/system/cpu/cpu%u/topology/thread_siblings_list", cpu);
    os_count(OS_CALL_OTHER);
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return true;
    ssize_t got = read(fd, text, sizeof text - 1);
    close(fd);
    if (got <= 0) return true;
    uint32_t first = 0;
    for (const char *at = text; *at >= '0' && *at <= '9'; at++) first = first * 10 + (uint32_t)(*at - '0');
    return first == cpu;
}

static cn_status os_machine_read(uint64_t *physical_bytes, uint32_t *physical_cores)
{
    os_count(OS_CALL_OTHER);
    long pages = sysconf(_SC_PHYS_PAGES), page = sysconf(_SC_PAGESIZE), cpus = sysconf(_SC_NPROCESSORS_CONF);
    if (pages <= 0 || page <= 0 || cpus <= 0) return CN_ERR_IO;
    uint32_t cores = 0;
    for (uint32_t cpu = 0; cpu < (uint32_t)cpus; cpu++) cores += os_core_first(cpu);
    if (cores == 0) return CN_ERR_IO;
    *physical_bytes = (uint64_t)pages * (uint64_t)page;
    *physical_cores = cores;
    return CN_OK;
}
#endif

/* The first answer is kept, as on Windows, where a process cap can make a later one fail. */
static _Atomic bool machine_known;
static uint64_t machine_bytes;
static uint32_t machine_cores;

cn_status os_machine(uint64_t *physical_bytes, uint32_t *physical_cores)
{
    *physical_bytes = 0;
    *physical_cores = 0;
    if (!atomic_load_explicit(&machine_known, memory_order_acquire)) {
        CN_TRY(os_machine_read(physical_bytes, physical_cores));
        machine_bytes = *physical_bytes;
        machine_cores = *physical_cores;
        atomic_store_explicit(&machine_known, true, memory_order_release);
    }
    *physical_bytes = machine_bytes;
    *physical_cores = machine_cores;
    return CN_OK;
}
