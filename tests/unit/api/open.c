#include <stddef.h>
#include <string.h>

#include "api_test.h"

#ifndef _WIN32
#include <sys/wait.h>
#include <unistd.h>
#endif

static cn_status api_test_open_with(const cn_open_options *options, cn_error *error)
{
    cn_db database = {0};
    cn_status status = cn_open(nullptr, 0, options, &database, error);
    if (status == CN_OK) cn_close(database);
    return status;
}

static bool api_test_refused(cn_open_options options, cn_status code, const char *message)
{
    cn_error error;
    cn_db database = {.v = 99};
    cn_status status = cn_open("x.db", 4, &options, &database, &error);
    return status == code && database.v == 0 && cn_error_code(&error) == code &&
           strcmp(cn_error_message(&error), message) == 0 && api_test_runtime() == nullptr;
}

CN_TEST(u_api_open_flags)
{
    cn_open_options opts = api_test_options();
    opts.flags = CN_OPEN_CREATE | CN_OPEN_MUST_EXIST;
    CN_CHECK(api_test_refused(opts, CN_ERR_ARGUMENT, "CN_OPEN_CREATE with CN_OPEN_MUST_EXIST"));
    opts.flags = CN_OPEN_ACCEPT_LOG_LOSS | CN_OPEN_READ_ONLY;
    CN_CHECK(api_test_refused(opts, CN_ERR_ARGUMENT, "CN_OPEN_ACCEPT_LOG_LOSS with a read-only open"));
    opts.flags = CN_OPEN_ACCEPT_LOG_LOSS | CN_OPEN_IMAGE_ONLY | CN_OPEN_READ_ONLY;
    CN_CHECK(api_test_refused(opts, CN_ERR_ARGUMENT, "CN_OPEN_ACCEPT_LOG_LOSS with a read-only open"));
    opts.flags = CN_OPEN_IMAGE_ONLY;
    CN_CHECK(api_test_refused(opts, CN_ERR_ARGUMENT, "CN_OPEN_IMAGE_ONLY without CN_OPEN_READ_ONLY"));
    opts.flags = 0x100;
    CN_CHECK(api_test_refused(opts, CN_ERR_MISUSE, "flags holds an unknown CN_OPEN_ bit"));
    opts.flags = 0;
    opts.limit_scope = 2;
    CN_CHECK(api_test_refused(opts, CN_ERR_ARGUMENT, "limit_scope is not a CN_LIMIT_ value"));
    opts.limit_scope = CN_LIMIT_PROCESS; // no OS cap is set in this process
    CN_CHECK(api_test_refused(opts, CN_ERR_UNSUPPORTED,
                              "limit_scope CN_LIMIT_PROCESS needs an OS cap at or below memory_limit in place"));
    opts = api_test_options();
    opts.file_access = 3;
    CN_CHECK(api_test_refused(opts, CN_ERR_ARGUMENT, "file_access is not a CN_FS_ value"));
    opts = api_test_options();
    opts.durability = 2;
    CN_CHECK(api_test_refused(opts, CN_ERR_ARGUMENT, "durability is not CN_DURABLE or CN_NO_SYNC"));
    opts = api_test_options();
    opts.page_size = 8192;
    CN_CHECK(api_test_refused(opts, CN_ERR_ARGUMENT, "page_size must be 0 or 4096"));
    opts = api_test_options();
    opts.threads = 65;
    CN_CHECK(api_test_refused(opts, CN_ERR_ARGUMENT, "threads above 64"));
    opts = api_test_options();
    opts.temp_dir_len = 3;
    CN_CHECK(api_test_refused(opts, CN_ERR_ARGUMENT, "temp_dir_len without temp_dir"));
    opts = api_test_options();
    opts.temp_dir = "";
    CN_CHECK(api_test_refused(opts, CN_ERR_ARGUMENT, "temp_dir is empty: pass null for the automatic one"));

    // A repair flag on an in-memory database, in each of the three spellings.
    cn_error error;
    cn_db database = {0};
    opts = api_test_options();
    opts.flags = CN_OPEN_ACCEPT_LOG_LOSS;
    CN_CHECK(cn_open(nullptr, 0, &opts, &database, &error) == CN_ERR_ARGUMENT);
    CN_CHECK(cn_open("", 0, &opts, &database, &error) == CN_ERR_ARGUMENT);
    CN_CHECK(cn_open(":memory:", 8, &opts, &database, &error) == CN_ERR_ARGUMENT);
    CN_CHECK(strcmp(cn_error_message(&error), "a repair flag on an in-memory database") == 0);
    // The same flag on a file reaches the engine, which names the block it refuses.
    opts.accept_log_loss_block = 12;
    CN_CHECK(cn_open("x.db", 4, &opts, &database, &error) == CN_OK);
    CN_CHECK(!api_double.last_in_memory && api_double.last_options.accept_log_loss_block == 12);
    CN_CHECK(cn_close(database) == CN_OK);
    CN_CHECK(cn_open(nullptr, 3, &opts, &database, &error) == CN_ERR_ARGUMENT);
    CN_CHECK(cn_open("a\0b", 3, &opts, &database, &error) == CN_ERR_ARGUMENT && !database.v);
    CN_CHECK(cn_open(nullptr, 0, &opts, nullptr, &error) == CN_ERR_ARGUMENT);
}

CN_TEST(u_api_struct_size)
{
    // The struct of an older caller: the fields past its size take their defaults.
    cn_open_options opts = api_test_options();
    opts.struct_size = offsetof(cn_open_options, limit_scope);
    opts.busy_timeout_ms = 5;
    CN_CHECK(api_test_open_with(&opts, nullptr) == CN_OK);
    CN_CHECK(api_double.last_options.busy_timeout_ms == 30000 && api_double.last_options.memory_limit == 64ull << 20);
    // The defaults with no options at all: a quarter of the machine and every core.
    CN_CHECK(api_test_open_with(nullptr, nullptr) == CN_OK);
    CN_CHECK(api_double.last_options.memory_limit == 1ull << 28 && api_double.last_options.threads == 2);
    CN_CHECK(api_double.last_options.busy_timeout_ms == 30000);
    opts = api_test_options();
    opts.busy_timeout_ms = UINT32_MAX;
    CN_CHECK(api_test_open_with(&opts, nullptr) == CN_OK && api_double.last_options.busy_timeout_ms == UINT32_MAX);

    // The struct of a newer caller: a zero tail is accepted, and a nonzero one names its byte.
    struct {
        cn_open_options known;
        uint64_t newer[2];
    } bigger = {.known = api_test_options()};
    bigger.known.struct_size = sizeof bigger;
    CN_CHECK(api_test_open_with(&bigger.known, nullptr) == CN_OK);
    bigger.newer[1] = 1;
    cn_error error;
    cn_db database = {0};
    CN_CHECK(cn_open(nullptr, 0, &bigger.known, &database, &error) == CN_ERR_MISUSE);
    CN_CHECK(strcmp(cn_error_message(&error), "options carry an unknown nonzero field at byte 104") == 0);
    opts.struct_size = 3;
    CN_CHECK(api_test_refused(opts, CN_ERR_ARGUMENT, "options struct_size below 4"));

    // Output structs: only the caller's size is written, and a larger size is zeroed past the known fields.
    CN_CHECK(api_test_open(&database) == CN_OK);
    struct {
        cn_recovery_info info;
        uint8_t tail[16];
    } out;
    memset(&out, 0xAB, sizeof out);
    out.info.struct_size = offsetof(cn_recovery_info, txns);
    CN_CHECK(cn_db_recovery_info(database, &out.info) == CN_OK);
    CN_CHECK(out.info.struct_size == offsetof(cn_recovery_info, txns) && out.info.batches == 5);
    CN_CHECK(out.info.txns == 0xABABABABABABABABull);
    out.info.struct_size = sizeof out;
    CN_CHECK(cn_db_recovery_info(database, &out.info) == CN_OK);
    CN_CHECK(out.info.struct_size == sizeof out && out.info.batches == 5 && out.tail[15] == 0);
    out.info.struct_size = 2;
    CN_CHECK(cn_db_recovery_info(database, &out.info) == CN_ERR_ARGUMENT);
    CN_CHECK(cn_db_recovery_info(database, nullptr) == CN_ERR_ARGUMENT);
    CN_CHECK(cn_db_health(database, nullptr) == CN_ERR_ARGUMENT);
    CN_CHECK(cn_memory_stats(database, nullptr) == CN_ERR_ARGUMENT);
    CN_CHECK(cn_db_open_handles(database, nullptr, 1) == CN_ERR_ARGUMENT);
    struct cn_db_health health = {.struct_size = sizeof health};
    CN_CHECK(cn_db_health(database, &health) == CN_OK);
    CN_CHECK(health.check_state == CN_HEALTH_CHECK_NONE && health.corruption_page == 9);
    struct cn_memory_stats stats = {.struct_size = sizeof stats};
    CN_CHECK(cn_memory_stats(database, &stats) == CN_OK);
    CN_CHECK(stats.limit == 64ull << 20 && stats.scope == CN_LIMIT_ENGINE && stats.arena_bytes > 0);
    // The runtime's buffer pool holds the cleaner's slab of stable copies.
    CN_CHECK(stats.stack_bytes == 2ull * MEM_STACK_BYTES && stats.reserve_bytes == MEM_SLAB_BYTES);
    CN_CHECK(cn_close(database) == CN_OK);
}

CN_TEST(u_api_runtime_life)
{
    cn_db first = {0}, second = {0}, third = {0};
    CN_CHECK(api_test_open(&first) == CN_OK);
    CN_CHECK(api_test_open(&second) == CN_OK);
    CN_CHECK(api_double.engines_open == 2);
    // A later open must ask for the same runtime as the one already running.
    cn_open_options opts = api_test_options();
    opts.threads = 3;
    cn_error error;
    CN_CHECK(cn_open(nullptr, 0, &opts, &third, &error) == CN_ERR_RUNTIME_MISMATCH && third.v == 0);
    // When the engine refuses a later open, the others stay untouched and the engine's error is reported.
    api_double.engine_fail = CN_ERR_IO;
    CN_CHECK(api_test_open(&third) == CN_ERR_IO);
    opts = api_test_options();
    const cn_status refusals[] = {CN_ERR_IO,
                                  CN_ERR_LOCKED,
                                  CN_ERR_NOT_LOCAL,
                                  CN_ERR_FS_UNVERIFIED,
                                  CN_ERR_SECTOR_SIZE,
                                  CN_ERR_UNSUPPORTED_DEVICE,
                                  CN_ERR_FORMAT_VERSION,
                                  CN_ERR_FORMAT_FEATURE,
                                  CN_ERR_CORRUPT_LOG,
                                  CN_ERR_CORRUPT_TRUNCATED,
                                  CN_ERR_RECOVERY_REQUIRED,
                                  CN_ERR_OS_COMMIT,
                                  CN_ERR_NO_ENTROPY,
                                  CN_ERR_DISK_FULL};
    for (size_t i = 0; i < sizeof refusals / sizeof refusals[0]; i++) {
        api_double.engine_fail = refusals[i];
        CN_CHECK(cn_open("db", 2, &opts, &third, &error) == refusals[i] && third.v == 0);
        CN_CHECK(cn_error_code(&error) == refusals[i] && cn_error_phase(&error) == CN_PHASE_OPEN &&
                 cn_error_position(&error) == 77);
    }
    api_double.engine_fail = CN_OK;
    CN_CHECK(api_double.engines_open == 2);
    CN_CHECK(cn_close(first) == CN_OK);
    CN_CHECK(api_test_runtime() != nullptr);
    CN_CHECK(cn_close(second) == CN_OK);
    CN_CHECK(api_test_runtime() == nullptr);
    // A failed first open ends the runtime that it started.
    api_double.engine_fail = CN_ERR_CORRUPT_ROOT;
    CN_CHECK(api_test_open(&third) == CN_ERR_CORRUPT_ROOT);
    api_double.engine_fail = CN_OK;
    CN_CHECK(api_test_runtime() == nullptr);
    CN_CHECK(api_test_open(&third) == CN_OK);
    CN_CHECK(cn_close(third) == CN_OK);
}

#ifndef _WIN32
static cn_test_event *fork_opening, *fork_resume;

static void fork_on_open(void)
{
    cn_test_event_set(fork_opening);
    cn_test_event_wait(fork_resume, UINT32_MAX);
}

static int fork_open_thread(void *arg)
{
    return api_test_open(arg) == CN_OK ? 0 : 1;
}

/* Whether a child forked now gets status from its own open, which it closes. */
static bool fork_child_opens(cn_status status)
{
    const pid_t child = fork();
    if (child == 0) {
        alarm(60); // ends a child that waits for a lock no thread of it holds
        cn_db database = {0};
        bool same = api_test_open(&database) == status;
        if (status == CN_OK) same = same && cn_close(database) == CN_OK;
        _exit(same ? 0 : 1);
    }
    int ended = 1;
    return child > 0 && waitpid(child, &ended, 0) == child && WIFEXITED(ended) && WEXITSTATUS(ended) == 0;
}

CN_TEST(u_api_fork_open)
{
    // A parent with no runtime leaves its child free to open.
    CN_CHECK(fork_child_opens(CN_OK));
    // Forked while another thread is inside the first open and holds the open lock: refused at once.
    cn_db database = {0};
    fork_opening = cn_test_event_new();
    fork_resume = cn_test_event_new();
    api_double.on_open = fork_on_open;
    cn_test_thread *thread = cn_test_thread_start(fork_open_thread, &database);
    CN_CHECK(thread != nullptr && cn_test_event_wait(fork_opening, UINT32_MAX));
    const bool refused = fork_child_opens(CN_ERR_FORKED);
    cn_test_event_set(fork_resume);
    int code = 1;
    CN_CHECK(cn_test_thread_wait(thread, UINT32_MAX, &code) && code == 0);
    api_double.on_open = nullptr;
    CN_CHECK(refused);
    CN_CHECK(fork_child_opens(CN_ERR_FORKED));
    CN_CHECK(cn_close(database) == CN_OK);
    // The runtime has ended, so a child may start its own.
    CN_CHECK(fork_child_opens(CN_OK));
    cn_test_event_free(fork_opening);
    cn_test_event_free(fork_resume);
}
#endif

CN_TEST(u_api_error_copy)
{
    cn_error storage;
    cn_error *error = &storage;
    cn_open_options opts = api_test_options();
    opts.page_size = 1;
    cn_db database = {0};
    CN_CHECK(cn_open(nullptr, 0, &opts, &database, error) == CN_ERR_ARGUMENT);
    CN_CHECK(cn_error_code(error) == CN_ERR_ARGUMENT && cn_error_detail(error) == 0);
    CN_CHECK(cn_error_position(error) == UINT64_MAX && cn_error_os(error) == 0 && cn_error_retryable(error) == 0);
    CN_CHECK(strcmp(cn_error_message(error), "page_size must be 0 or 4096") == 0);
    CN_CHECK(strcmp(cn_error_language_code(error), "") == 0 && cn_error_kind(error) == 0);
    uint8_t token[32];
    CN_CHECK(cn_error_token(error, nullptr) == CN_ERR_ARGUMENT);
    CN_CHECK(cn_error_token(error, token) == CN_ERR_MISUSE);
    CN_CHECK(cn_error_code(nullptr) == CN_OK && cn_error_position(nullptr) == UINT64_MAX);
    CN_CHECK(cn_error_detail(nullptr) == 0 && cn_error_phase(nullptr) == 0 && cn_error_os(nullptr) == 0);
    CN_CHECK(cn_error_kind(nullptr) == 0 && cn_error_retryable(nullptr) == 0);
    CN_CHECK(cn_error_message(nullptr)[0] == 0 && cn_error_language_code(nullptr)[0] == 0);
    char name[64];
    uint32_t n = 9;
    CN_CHECK(cn_error_name(error, name, sizeof name, &n) == CN_OK && n == 0);
    CN_CHECK(cn_error_suggestion(error, 0, name, sizeof name, &n) == CN_EOF);

    // Diagnostics written by the engine side come back whole.
    struct base_error engine;
    base_error_set(&engine, CN_ERR_SEMANTIC, 0, "unknown function");
    base_error_set_diag(&engine, CN_DIAG_UNKNOWN_NAME, (cn_slice){(const uint8_t *)"lenght", 6});
    base_error_suggest(&engine, (cn_slice){(const uint8_t *)"length", 6});
    base_error_suggest(&engine, (cn_slice){(const uint8_t *)"left", 4});
    CN_CHECK(api_error_out(error, &engine) == CN_ERR_SEMANTIC);
    CN_CHECK(cn_error_kind(error) == CN_DIAG_UNKNOWN_NAME);
    CN_CHECK(cn_error_name(error, name, sizeof name, &n) == CN_OK && n == 6 && memcmp(name, "lenght", 6) == 0);
    CN_CHECK(cn_error_name(error, name, 5, &n) == CN_ERR_ARGUMENT && n == 6);
    CN_CHECK(cn_error_suggestion(error, 0, name, 5, &n) == CN_ERR_ARGUMENT && n == 6);
    CN_CHECK(cn_error_suggestion(error, 0, name, sizeof name, &n) == CN_OK && memcmp(name, "length", n) == 0);
    CN_CHECK(cn_error_suggestion(error, 1, name, sizeof name, &n) == CN_OK && n == 4);
    CN_CHECK(cn_error_suggestion(error, 2, name, sizeof name, &n) == CN_EOF);
    CN_CHECK(cn_error_code(nullptr) == CN_OK && strcmp(cn_error_message(nullptr), "") == 0);
    CN_CHECK(cn_abi_version() >> 16 == 0 && cn_version_string()[0] != '\0');
}
