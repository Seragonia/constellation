/* Open, fail, read and close cycles from two threads over the real engine, watched for leaks. A cycle takes about
 * 70 ms in debug, so the default run does 1,000 per thread and CN_API_CYCLES_FULL the 50,000 of the spec. */
#include "engine_test.h"

#include <stdlib.h>
#ifdef _WIN32
#include <windows.h>
#else
#include <dirent.h>
#endif

// Another thread's open database moves the handle count between two samples of this thread, hence the slack.
enum : uint32_t { CYCLES_SHORT = 1000, CYCLES_FULL = 50000, SAMPLE_CYCLE = 100, WORKER_COUNT = 2, HANDLE_SLACK = 16 };
enum : uint64_t { PRIVATE_SLACK = 16ull << 20 };

static uint32_t cycles_per_thread;

struct leak_sample {
    uint32_t handles;
    uint64_t private_bytes;
};

struct cycle_worker {
    char path[CN_TEST_PATH];
    uint32_t failed_cycle; /* 0 while the thread runs clean, else the cycle whose check failed */
    const char *failed_step;
    cn_status failed_status;
    cn_error error; /* the open's or the create's */
    struct leak_sample at_sample;
    struct leak_sample at_last;
};

static struct cycle_worker workers[WORKER_COUNT];

static int64_t count_of(cn_conn conn, const char *text)
{
    cn_stmt stmt;
    cn_result result;
    cn_batch batch;
    cn_value value;
    int64_t got = -1;
    if (cn_prepare(conn, CN_LANG_OPENCYPHER, text, strlen(text), 0, &stmt, nullptr) != CN_OK) return -1;
    if (cn_execute(stmt, &result, nullptr) == CN_OK) {
        if (cn_result_next(result, &batch, nullptr) == CN_OK) {
            if (cn_batch_value(batch, 0, 0, &value) == CN_OK && value.type == CN_TYPE_INT64) got = value.u.i64;
            cn_batch_release(batch);
        }
        cn_result_close(result);
    }
    cn_stmt_close(stmt);
    return got;
}

static bool syntax_error_refused(cn_conn conn)
{
    cn_stmt stmt;
    const char *text = "RETURN 1 +";
    cn_status status = cn_prepare(conn, CN_LANG_OPENCYPHER, text, strlen(text), 0, &stmt, nullptr);
    if (status == CN_OK) cn_stmt_close(stmt);
    return status != CN_OK;
}

/* The process's open handles, or on POSIX its open descriptors. */
static bool handle_count(uint32_t *out)
{
#ifdef _WIN32
    DWORD handles = 0;
    if (!GetProcessHandleCount(GetCurrentProcess(), &handles)) return false;
    *out = handles;
#else
    DIR *fds = opendir("/dev/fd");
    if (fds == nullptr) return false;
    *out = 0;
    for (struct dirent *entry; (entry = readdir(fds)) != nullptr;) *out += entry->d_name[0] != '.';
    closedir(fds);
#endif
    return true;
}

static bool sample_process(struct leak_sample *out, cn_db database)
{
    uint32_t handles = 0;
    struct cn_memory_stats stats = {.struct_size = sizeof stats};
    if (!handle_count(&handles)) return false;
    if (cn_memory_stats(database, &stats) != CN_OK) return false;
    out->handles = handles;
    out->private_bytes = stats.process_private_bytes;
    return true;
}

static bool failed(struct cycle_worker *worker, const char *step, cn_status status)
{
    worker->failed_step = step;
    worker->failed_status = status;
    return false;
}

static bool cycle_checks(struct cycle_worker *worker, uint32_t cycle, cn_db database, cn_conn conn)
{
    if (!syntax_error_refused(conn)) return failed(worker, "syntax error", CN_OK);
    if (exec_text(conn, "UNWIND [1, 0] AS x RETURN 1 / x") == CN_OK) return failed(worker, "division", CN_OK);
    if (count_of(conn, "RETURN 41 + 1") != 42) return failed(worker, "read", CN_OK);
    if (cycle == 1) {
        cn_stmt stmt;
        cn_result result;
        cn_batch batch;
        cn_status status = cn_prepare(conn, CN_LANG_OPENCYPHER, "CREATE (:C)", 11, 0, &stmt, &worker->error);
        if (status != CN_OK) return failed(worker, "create", status);
        status = cn_execute(stmt, &result, &worker->error);
        if (status == CN_OK) {
            while ((status = cn_result_next(result, &batch, &worker->error)) == CN_OK) cn_batch_release(batch);
            cn_result_close(result);
        }
        cn_stmt_close(stmt);
        if (status != CN_EOF) return failed(worker, "create", status);
    }
    if (count_of(conn, "MATCH (c:C) RETURN count(c)") != 1) return failed(worker, "count", CN_OK);
    if (cycle == SAMPLE_CYCLE && !sample_process(&worker->at_sample, database)) return failed(worker, "sample", CN_OK);
    if (cycle == cycles_per_thread && !sample_process(&worker->at_last, database))
        return failed(worker, "sample", CN_OK);
    return true;
}

static bool run_cycle(struct cycle_worker *worker, uint32_t cycle)
{
    cn_db database;
    cn_conn conn;
    cn_open_options options = {.flags = CN_OPEN_ALLOW_UNVERIFIED_FS,
                               .struct_size = sizeof options,
                               .busy_timeout_ms = UINT32_MAX,
                               .memory_limit = 256ull << 20,
                               .threads = 2};
    cn_status status = cn_open(worker->path, strlen(worker->path), &options, &database, &worker->error);
    if (status != CN_OK) return failed(worker, "open", status);
    status = cn_connect(database, &conn, nullptr);
    if (status != CN_OK) {
        cn_close(database);
        return failed(worker, "connect", status);
    }
    bool ok = cycle_checks(worker, cycle, database, conn);
    /* The connection holds a handle until it is disconnected, so the handle check comes after the disconnect. */
    bool handles_clear = cn_disconnect(conn) == CN_OK && all_closed(database);
    status = cn_close(database);
    if (ok && !handles_clear) return failed(worker, "handles left", CN_OK);
    if (ok && status != CN_OK) return failed(worker, "close", status);
    return ok;
}

static int cycle_worker_run(void *arg)
{
    struct cycle_worker *worker = arg;
    for (uint32_t cycle = 1; cycle <= cycles_per_thread; cycle++) {
        if (!run_cycle(worker, cycle)) {
            worker->failed_cycle = cycle;
            break;
        }
    }
    return 0;
}

static bool worker_clean(const struct cycle_worker *worker)
{
    if (worker->failed_cycle == 0) return true;
    printf("  %s: cycle %u failed at %s, status %u: %s\n", worker->path, worker->failed_cycle, worker->failed_step,
           (unsigned)worker->failed_status, cn_error_message(&worker->error));
    return false;
}

static bool handles_and_bytes_flat(const struct cycle_worker *worker)
{
    return worker->at_last.handles <= worker->at_sample.handles + HANDLE_SLACK &&
           worker->at_last.private_bytes <= worker->at_sample.private_bytes + PRIVATE_SLACK;
}

static bool reopens_clean(const char *path)
{
    cn_db database;
    if (db_open_at(path, &database) != CN_OK) return false;
    bool closed = all_closed(database);
    return cn_close(database) == CN_OK && closed;
}

/* Two threads each run cycles of open, fail, read and close on their own file. No thread fails, the process's handle
 * count and private bytes at the last cycle stay within slack of cycle 100, and both files reopen clean. */
CN_TEST(x_api_cycles)
{
    cycles_per_thread = getenv("CN_API_CYCLES_FULL") != nullptr ? CYCLES_FULL : CYCLES_SHORT;
    memset(workers, 0, sizeof workers);
    scratch_path(workers[0].path, sizeof workers[0].path, "cycles_a");
    scratch_path(workers[1].path, sizeof workers[1].path, "cycles_b");

    cn_test_thread *threads[WORKER_COUNT];
    bool created = true;
    for (uint32_t i = 0; i < WORKER_COUNT; i++) {
        threads[i] = cn_test_thread_start(cycle_worker_run, &workers[i]);
        if (threads[i] == nullptr) created = false;
    }
    for (uint32_t i = 0; i < WORKER_COUNT; i++)
        if (threads[i] != nullptr) cn_test_thread_wait(threads[i], UINT32_MAX, nullptr);

    bool clean = created && worker_clean(&workers[0]) && worker_clean(&workers[1]);
    bool flat = clean && handles_and_bytes_flat(&workers[0]) && handles_and_bytes_flat(&workers[1]);
    bool reopened = reopens_clean(workers[0].path) && reopens_clean(workers[1].path);
    cn_test_remove(workers[0].path);
    cn_test_remove(workers[1].path);
    CN_CHECK(clean);
    CN_CHECK(flat);
    CN_CHECK(reopened);
}
