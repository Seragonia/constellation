/* Helpers for the buf tests, on the real OS and on os_sim: a pool over a memory runtime and a scheduler, bodies run as
 * worker tasks, files of sealed pages, and child processes for traps. */
#ifndef CN_BUF_TEST_H
#define CN_BUF_TEST_H

#include "buf_internal.h"
#include "cn_test.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

enum : uint32_t { BUF_TEST_SEED = 0x5EED5EED, BUF_TEST_TASKS_MAX = 32, BUF_TEST_FILL_AT = 64 };

struct buf_test {
    mem_runtime *runtime;
    struct sch *sch;
    buf_pool *pool;
    uint8_t *scratch; /* one slab of aligned buffers for the tests' own transfers */
};

struct buf_test_file {
    char path[MAX_PATH];
    os_file *file;
    uint8_t slot;
};

/* The scheduler's tables and worker scratch, and buf's pool and slot-table slabs, frame-table directory and the
 * rounding of its two tables. */
static inline uint64_t buf_test_fixed_bytes(uint32_t, uint32_t n_workers, uint32_t, void *)
{
    return (2ull << 20) + (2ull * n_workers + 5) * MEM_SLAB_BYTES;
}

static inline cn_status buf_test_start(struct buf_test *test, uint32_t n_workers, uint64_t limit)
{
    struct base_error error;
    const struct mem_terms terms = {.fixed_bytes = buf_test_fixed_bytes};
    *test = (struct buf_test){0};
    void *scratch = nullptr;
    CN_TRY(os_mem_reserve(MEM_SLAB_BYTES, &scratch));
    test->scratch = scratch;
    CN_TRY(os_mem_commit(scratch, MEM_SLAB_BYTES));
    CN_TRY(mem_runtime_init(limit, n_workers, MEM_SCOPE_ENGINE, &terms, &test->runtime, &error));
    CN_TRY(sch_runtime_start(test->runtime, n_workers, &test->sch));
    const struct buf_config config = {.sch = test->sch, .page_size = FMT_PAGE_SIZE, .n_workers = n_workers};
    return buf_pool_init(test->runtime, &config, &test->pool);
}

static inline void buf_test_stop(struct buf_test *test)
{
    buf_pool_deinit(test->pool);
    if (test->sch != nullptr) sch_runtime_stop(test->sch);
    if (test->runtime != nullptr) mem_runtime_deinit(test->runtime);
    if (test->scratch != nullptr) os_mem_release(test->scratch, MEM_SLAB_BYTES);
}

typedef void buf_test_body(void *arg, uint32_t index, int *failed);

struct buf_test_call {
    buf_test_body *body;
    void *arg;
    uint32_t index;
    int failed;
};

static enum sch_turn_result buf_test_turn(void *state, struct sch_wait_desc *, cn_status *status)
{
    struct buf_test_call *call = state;
    call->body(call->arg, call->index, &call->failed);
    *status = CN_OK;
    return SCH_DONE;
}

/* Runs body as n_tasks worker tasks, given their index, and returns once all ended; false if any failed. */
static inline bool buf_test_run(struct buf_test *test, uint32_t n_tasks, buf_test_body *body, void *arg)
{
    struct buf_test_call calls[BUF_TEST_TASKS_MAX];
    struct sch_owner *owner = nullptr;
    if (n_tasks > BUF_TEST_TASKS_MAX || sch_owner_open(test->sch, SCH_TICKETS_DEFAULT, nullptr, &owner) != CN_OK)
        return false;
    bool spawned = true;
    for (uint32_t i = 0; i < n_tasks && spawned; i++) {
        calls[i] = (struct buf_test_call){.body = body, .arg = arg, .index = i};
        struct sch_task *task = nullptr;
        spawned = sch_task_spawn(test->sch, owner, SCH_CLASS_STATEMENT, buf_test_turn, &calls[i], &task) == CN_OK;
        if (!spawned) n_tasks = i;
    }
    sch_owner_close(test->sch, owner);
    for (uint32_t i = 0; i < n_tasks; i++) spawned = spawned && calls[i].failed == 0;
    return spawned;
}

/* A new file for asynchronous page transfers, bound to a pool slot. */
static inline bool buf_test_file_open(struct buf_test *test, struct buf_test_file *file, const char *name, bool temp,
                                      uint32_t seed)
{
    *file = (struct buf_test_file){0};
#ifdef BUF_TEST_SIM
    snprintf(file->path, MAX_PATH, "C:\\%s.db", name);
#else
    char cwd[MAX_PATH];
    GetCurrentDirectoryA(MAX_PATH, cwd);
    snprintf(file->path, MAX_PATH, "%s\\buf_%s_%lu.db", cwd, name, GetCurrentProcessId());
    DeleteFileA(file->path);
#endif
    return os_file_open(file->path, OS_READ | OS_WRITE | OS_CREATE_NEW | OS_DIRECT, &file->file, nullptr) == CN_OK &&
           buf_file_attach(test->pool, file->file, temp, seed, &file->slot) == CN_OK;
}

/* After buf_discard_file of its slot. */
static inline void buf_test_file_close(struct buf_test_file *file)
{
    if (file->file != nullptr) os_file_close(file->file);
    file->file = nullptr;
#ifndef BUF_TEST_SIM
    DeleteFileA(file->path);
#endif
}

/* Worker: one transfer of a page between buf and the file, served like any wait. */
static inline cn_status buf_test_io(struct buf_test *test, os_file *file, uint8_t direction, uint64_t page_id,
                                    uint8_t *buf)
{
    os_io req = {.file = file, .offset = page_id * FMT_PAGE_SIZE, .buf = buf, .len = FMT_PAGE_SIZE, .op = direction};
    os_io *batch = &req;
    if (os_io_submit(&batch, 1) != CN_OK) return CN_ERR_IO;
    sch_wait_io(test->sch, &req);
    return req.status == CN_OK && req.done_len != FMT_PAGE_SIZE ? CN_ERR_IO : req.status;
}

/* A sealed page: the header, then fill in every body byte. */
static inline void buf_test_page(uint8_t *page, uint64_t page_id, uint64_t write_gen, uint8_t type, uint32_t tree,
                                 uint8_t fill, uint32_t seed)
{
    struct fmt_page_hdr hdr = {.page_type = type,
                               .level = type == FMT_PAGE_INNER ? 1 : 0,
                               .page_id = page_id,
                               .write_gen = write_gen,
                               .tree_id = tree,
                               .free_off = FMT_PAGE_HDR_BYTES};
    memset(page + FMT_PAGE_HDR_BYTES, fill, FMT_PAGE_SIZE - FMT_PAGE_HDR_BYTES);
    base_wcursor cur = {page, page + FMT_PAGE_HDR_BYTES};
    bool encoded = fmt_page_hdr_encode(&hdr, &cur);
    CN_ASSERT(encoded);
    fmt_page_seal(page, FMT_PAGE_SIZE, seed);
}

/* Worker: writes a sealed leaf page of tree 1 straight to the file. */
static inline cn_status buf_test_put(struct buf_test *test, const struct buf_test_file *file, uint64_t page_id,
                                     uint64_t write_gen, uint8_t fill)
{
    buf_test_page(test->scratch, page_id, write_gen, FMT_PAGE_LEAF_SLOTTED, 1, fill, BUF_TEST_SEED);
    return buf_test_io(test, file->file, OS_IO_WRITE, page_id, test->scratch);
}

/* Worker: the fill byte of the page on disk, or -1 if it does not read back sealed under the test seed. */
static inline int buf_test_disk_fill(struct buf_test *test, const struct buf_test_file *file, uint64_t page_id)
{
    struct fmt_page_hdr hdr;
    if (buf_test_io(test, file->file, OS_IO_READ, page_id, test->scratch) != CN_OK ||
        fmt_page_check(test->scratch, FMT_PAGE_SIZE, BUF_TEST_SEED, &hdr, nullptr) != CN_OK || hdr.page_id != page_id)
        return -1;
    return test->scratch[BUF_TEST_FILL_AT];
}

/* Worker: fixes a leaf page of tree 1. */
static inline cn_status buf_test_fix(struct buf_test *test, const struct buf_test_file *file, uint64_t page_id,
                                     uint64_t write_gen, enum buf_mode mode, buf_frame **out)
{
    return buf_fix(test->pool, file->slot, (fmt_pref){page_id, write_gen}, FMT_PAGE_LEAF_SLOTTED, 1, mode, out);
}

/* Worker: a new leaf page of tree 1 whose body is fill, exclusive and dirty. */
static inline cn_status buf_test_new(struct buf_test *test, const struct buf_test_file *file, uint64_t page_id,
                                     uint8_t fill, buf_frame **out)
{
    CN_TRY(buf_new(test->pool, file->slot, page_id, FMT_PAGE_LEAF_SLOTTED, 1, out));
    memset(buf_data(*out) + FMT_PAGE_HDR_BYTES, fill, FMT_PAGE_SIZE - FMT_PAGE_HDR_BYTES);
    return CN_OK;
}

/* The page's frame, or nullptr; the caller knows nothing else changes it meanwhile. */
static inline buf_frame *buf_test_lookup(buf_pool *pool, uint8_t file, uint64_t page_id)
{
    uint32_t bucket = buf_bucket(pool, file, page_id);
    os_mutex_lock(buf_stripe(pool, bucket));
    buf_frame *frame = buf_lookup(pool, bucket, file, page_id);
    os_mutex_unlock(buf_stripe(pool, bucket));
    return frame;
}

/* Whether eviction takes the page's frame now; an evicted frame goes back to the free list. */
static inline bool buf_test_evicts(buf_pool *pool, uint8_t file, uint64_t page_id)
{
    buf_frame *frame = buf_test_lookup(pool, file, page_id);
    uint32_t bucket = 0;
    if (frame == nullptr || !buf_grab(pool, frame, &bucket) || !buf_evict_grabbed(pool, bucket, frame)) return false;
    buf_frame_free(pool, frame);
    return true;
}

static inline struct buf_stats buf_test_stats(struct buf_test *test)
{
    struct buf_stats stats;
    buf_stats_read(test->pool, &stats);
    return stats;
}

/* Runs this binary on test id alone with CN_BUF_CHILD=mode; returns its exit code, nonzero when it trapped. */
static inline uint32_t buf_test_child(const char *id, const char *mode)
{
    char exe[MAX_PATH], line[MAX_PATH + 64];
    GetModuleFileNameA(nullptr, exe, MAX_PATH);
    snprintf(line, sizeof(line), "\"%s\" %s", exe, id);
    SetEnvironmentVariableA("CN_BUF_CHILD", mode);
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX); // a trapping child opens no dialog
    STARTUPINFOA startup = {.cb = sizeof(startup)};
    PROCESS_INFORMATION child = {0};
    DWORD code = UINT32_MAX;
    if (CreateProcessA(exe, line, nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &startup, &child)) {
        WaitForSingleObject(child.hProcess, INFINITE);
        GetExitCodeProcess(child.hProcess, &code);
        // The child traps before closing its files; remove them by its pid.
        char pattern[MAX_PATH];
        snprintf(pattern, sizeof(pattern), "buf_*_%lu.db", child.dwProcessId);
        WIN32_FIND_DATAA found;
        HANDLE find = FindFirstFileA(pattern, &found);
        for (bool more = find != INVALID_HANDLE_VALUE; more; more = FindNextFileA(find, &found)) {
            DeleteFileA(found.cFileName);
        }
        if (find != INVALID_HANDLE_VALUE) FindClose(find);
        CloseHandle(child.hProcess);
        CloseHandle(child.hThread);
    }
    SetEnvironmentVariableA("CN_BUF_CHILD", nullptr);
    return code;
}

/* The child mode of this process, or "" in a normal run. */
static inline const char *buf_test_mode(void)
{
    static char mode[32];
    if (GetEnvironmentVariableA("CN_BUF_CHILD", mode, sizeof(mode)) == 0) mode[0] = 0;
    return mode;
}

#endif
