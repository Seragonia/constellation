/* Monotonic and wall clocks. */
#include "os_internal.h"

enum : uint64_t { OS_NS_PER_S = 1000000000, OS_UNIX_EPOCH_FILETIME = 116444736000000000 };

uint64_t os_now_monotonic_ns(void)
{
    LARGE_INTEGER ticks, frequency;
    QueryPerformanceCounter(&ticks);
    QueryPerformanceFrequency(&frequency);
    uint64_t count = (uint64_t)ticks.QuadPart, frequency_hz = (uint64_t)frequency.QuadPart;
    return count / frequency_hz * OS_NS_PER_S + count % frequency_hz * OS_NS_PER_S / frequency_hz;
}

/* Nanoseconds since 1970-01-01 UTC. */
uint64_t os_now_wall_ns(void)
{
    FILETIME now;
    GetSystemTimePreciseAsFileTime(&now);
    uint64_t ticks = (uint64_t)now.dwHighDateTime << 32 | now.dwLowDateTime;
    return (ticks - OS_UNIX_EPOCH_FILETIME) * 100;
}
