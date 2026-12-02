/* Helpers for the sch tests: a memory runtime with a scheduler, a start word, a bounded wait for a count, and a file
 * to read pages from. */
#ifndef CN_SCH_TEST_H
#define CN_SCH_TEST_H

#include "os/os_test.h"
#include "sch.h"

struct sch_test {
    mem_runtime *runtime;
    struct sch *sch;
};

/* Room for the scheduler's tables and worker scratch, the only fixed tables in these tests. */
static inline uint64_t sch_test_fixed_bytes(uint32_t, uint32_t, uint32_t, void *)
{
    return 2ull << 20;
}

static inline cn_status sch_test_start(struct sch_test *test, uint32_t n_workers)
{
    struct base_error error;
    const struct mem_terms terms = {.fixed_bytes = sch_test_fixed_bytes};
    *test = (struct sch_test){0};
    CN_TRY(mem_runtime_init(64ull << 20, n_workers, MEM_SCOPE_ENGINE, &terms, &test->runtime, &error));
    return sch_runtime_start(test->runtime, n_workers, &test->sch);
}

static inline void sch_test_stop(struct sch_test *test)
{
    sch_runtime_stop(test->sch);
    if (test->runtime != nullptr) mem_runtime_deinit(test->runtime);
}

/* Parks the host thread until *count reaches target or 10 s pass; true when it did. */
static inline bool sch_test_wait_count(_Atomic uint32_t *count, uint32_t target)
{
    uint64_t deadline = os_now_monotonic_ns() + 10000000000ull;
    uint32_t seen = 0;
    while ((seen = atomic_load_explicit(count, memory_order_acquire)) < target) {
        if (os_now_monotonic_ns() > deadline) return false;
        os_park(count, seen, 5);
    }
    return true;
}

/* Sleeps the host thread for ms milliseconds; a park alone may return early. */
static inline void sch_test_sleep(uint32_t ms)
{
    _Atomic uint32_t never = 0;
    uint64_t end = os_now_monotonic_ns() + (uint64_t)ms * 1000000;
    for (uint64_t now = os_now_monotonic_ns(); now < end; now = os_now_monotonic_ns())
        os_park(&never, 0, (uint32_t)((end - now + 999999) / 1000000));
}

/* Turns call this first: SCH_WAIT until the test opens the start word, so every task starts together. */
static inline bool sch_test_held(_Atomic uint32_t *start, struct sch_wait_desc *wait)
{
    if (atomic_load_explicit(start, memory_order_acquire) != 0) return false;
    sch_wait_arm(wait, start, 0);
    return true;
}

static inline void sch_test_open(struct sch *sch, _Atomic uint32_t *start)
{
    atomic_store_explicit(start, 1, memory_order_release);
    sch_wake(sch, start);
}

static inline void sch_test_busy(uint64_t nanoseconds)
{
    uint64_t end = os_now_monotonic_ns() + nanoseconds;
    while (os_now_monotonic_ns() < end) {
    }
}

struct sch_test_file {
    char dir[OS_TEST_PATH];
    os_file *file;
    uint8_t *pages; /* one slab of direct-I/O page buffers */
};

/* A file of one slab of zeros, read through direct I/O. */
static inline bool sch_test_file_open(struct sch_test_file *pages, const char *name)
{
    char path[OS_TEST_PATH];
    void *buffers = nullptr;
    *pages = (struct sch_test_file){0};
    // A directory left by a trapped run whose process id came back would refuse the new file.
    os_test_dir(name, pages->dir);
    os_test_remove(pages->dir);
    os_test_dir(name, pages->dir);
    os_test_join(path, pages->dir, "pages.db");
    if (os_mem_reserve(MEM_SLAB_BYTES, &buffers) != CN_OK) return false;
    pages->pages = buffers;
    return os_mem_commit(buffers, MEM_SLAB_BYTES) == CN_OK &&
           os_file_open(path, OS_READ | OS_WRITE | OS_CREATE_NEW | OS_DIRECT, &pages->file, nullptr) == CN_OK &&
           os_file_resize(pages->file, MEM_SLAB_BYTES) == CN_OK;
}

static inline void sch_test_file_close(struct sch_test_file *pages)
{
    if (pages->file != nullptr) os_file_close(pages->file);
    if (pages->pages != nullptr) os_mem_release(pages->pages, MEM_SLAB_BYTES);
    os_test_remove(pages->dir);
}

/* A read of 4 KiB page index into its own buffer. */
static inline os_io sch_test_read(const struct sch_test_file *pages, uint32_t index, void (*complete)(os_io *),
                                  void *owner)
{
    return (os_io){.file = pages->file,
                   .offset = (uint64_t)index * 4096,
                   .buf = pages->pages + (size_t)index * 4096,
                   .len = 4096,
                   .op = OS_IO_READ,
                   .complete = complete,
                   .owner = owner};
}

#endif
