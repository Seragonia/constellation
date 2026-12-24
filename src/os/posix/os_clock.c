/* Monotonic and wall clocks. */
#include "os_internal.h"

#include <time.h>

enum : uint64_t { OS_NS_PER_S = 1000000000 };

static uint64_t os_clock_ns(clockid_t clock)
{
    struct timespec now;
    int read = clock_gettime(clock, &now);
    CN_ASSERT(read == 0);
    return (uint64_t)now.tv_sec * OS_NS_PER_S + (uint64_t)now.tv_nsec;
}

/* The time a system sleeps counts on macOS, as on Windows, and not on Linux. */
uint64_t os_now_monotonic_ns(void)
{
    return os_clock_ns(CLOCK_MONOTONIC);
}

/* Nanoseconds since 1970-01-01 UTC. */
uint64_t os_now_wall_ns(void)
{
    return os_clock_ns(CLOCK_REALTIME);
}
