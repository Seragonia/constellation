#include "api_cli.h"
#include "api_internal.h"
#include "store.h"

#include <stddef.h>

/* One runtime per process. g_open_lock orders the opens and the end of the runtime. g_live is the runtime while it can
 * be used, and g_calls counts the calls inside it, whose end the runtime's end waits for. */
static struct api_runtime g_runtime;
static bool g_cli_mode; /* set by api_runtime_cli_enable; the runtime then has the CLI's account */
static _Atomic(struct api_runtime *) g_live;
static _Atomic uint32_t g_calls;
static _Atomic uint32_t g_owner;     /* the process of the runtime, from before its start until after its end, else 0 */
static _Atomic uint64_t g_open_lock; /* the process id << 32, the next ticket << 16, the ticket served */
static _Atomic uint32_t g_open_turn; /* advanced by each unlock, for the waiters to park on */
_Atomic uint64_t api_gen_floor;
static thread_local bool t_ends_runtime;
thread_local uint32_t api_t_callback_depth;

enum : uint32_t { API_BUSY_DEFAULT_MS = 30000, API_THREADS_MAX = 64 };

static uint64_t api_open_word(uint32_t process, uint16_t next, uint16_t served)
{
    return (uint64_t)process << 32 | (uint32_t)next << 16 | served;
}

/* A ticket lock: a thread that closes and opens in a loop would nearly always win a lock taken by whoever wakes first,
 * and another thread's open would never get it. Tickets of another process are those a fork copied: their threads are
 * not in this one, so the lock is free. */
static void api_open_lock(void)
{
    const uint32_t process = os_process_id();
    uint64_t word = atomic_load_explicit(&g_open_lock, memory_order_relaxed), taken = 0;
    uint16_t mine = 0;
    do {
        const uint64_t own = word >> 32 == process ? word : 0;
        mine = (uint16_t)(own >> 16);
        taken = api_open_word(process, (uint16_t)(mine + 1), (uint16_t)own);
    } while (
        !atomic_compare_exchange_weak_explicit(&g_open_lock, &word, taken, memory_order_acquire, memory_order_relaxed));
    for (;;) {
        const uint32_t turn = atomic_load_explicit(&g_open_turn, memory_order_acquire);
        if ((uint16_t)atomic_load_explicit(&g_open_lock, memory_order_acquire) == mine) return;
        os_park(&g_open_turn, turn, 10);
    }
}

static void api_open_unlock(void)
{
    uint64_t word = atomic_load_explicit(&g_open_lock, memory_order_relaxed), given = 0;
    do {
        given = api_open_word((uint32_t)(word >> 32), (uint16_t)(word >> 16), (uint16_t)(word + 1));
    } while (
        !atomic_compare_exchange_weak_explicit(&g_open_lock, &word, given, memory_order_release, memory_order_relaxed));
    atomic_fetch_add_explicit(&g_open_turn, 1, memory_order_release);
    os_unpark_all(&g_open_turn);
}

static cn_status api_entry_check(void)
{
    if (os_thread_slot() != OS_THREAD_HOST || api_t_callback_depth != 0) return CN_ERR_MISUSE;
    return CN_OK;
}

void api_runtime_cli_enable(void)
{
    g_cli_mode = true;
}

struct api_runtime *api_runtime_live(void)
{
    return atomic_load_explicit(&g_live, memory_order_seq_cst);
}

bool api_forked(void)
{
    const uint32_t owner = atomic_load_explicit(&g_owner, memory_order_relaxed);
    return owner != 0 && owner != os_process_id();
}

cn_status api_enter(struct api_runtime **out)
{
    *out = nullptr;
    CN_TRY(api_entry_check());
    atomic_fetch_add_explicit(&g_calls, 1, memory_order_seq_cst);
    struct api_runtime *runtime = atomic_load_explicit(&g_live, memory_order_seq_cst);
    if (runtime == nullptr || api_forked()) {
        atomic_fetch_sub_explicit(&g_calls, 1, memory_order_seq_cst);
        return runtime == nullptr ? CN_ERR_HANDLE_CLOSED : CN_ERR_FORKED;
    }
    *out = runtime;
    return CN_OK;
}

const char *api_enter_text(cn_status status)
{
    return status == CN_ERR_MISUSE   ? "an engine thread or a callback called the API"
           : status == CN_ERR_FORKED ? "the process forked after its databases opened"
                                     : "the database of this handle is closed";
}

/* A pool block of the OS layer: one slab, granted to the runtime's OS account before it is committed. */
static void *api_os_block_take(void *ctx)
{
    struct api_runtime *runtime = ctx;
    if (!mem_grant_grow(runtime->mem, runtime->os_account, 1)) return nullptr;
    mem_slab slab;
    if (mem_slab_get(runtime->mem, runtime->os_account, &slab) == CN_OK) return slab.ptr;
    (void)mem_grant_shrink(runtime->mem, runtime->os_account, 1);
    return nullptr;
}

static void api_os_block_give(void *ctx, void *block)
{
    struct api_runtime *runtime = ctx;
    mem_slab_put(runtime->mem, runtime->os_account, (mem_slab){block});
    (void)mem_grant_shrink(runtime->mem, runtime->os_account, 1);
}

/* The OS layer's pools take their blocks from the arena while the runtime lives. */
static cn_status api_os_account_open(struct api_runtime *runtime)
{
    cn_status status = mem_account_open(runtime->mem, 0, 0, &runtime->os_account);
    if (status != CN_OK) return status;
    const struct os_block_source source = {
        .take = api_os_block_take, .give = api_os_block_give, .ctx = runtime, .block_bytes = MEM_SLAB_BYTES};
    os_pool_source(&source);
    return CN_OK;
}

static void api_os_account_close(struct api_runtime *runtime)
{
    os_pool_source(nullptr);
    mem_account_close(runtime->mem, runtime->os_account);
}

static void api_runtime_end(struct api_runtime *runtime)
{
    buf_pool_deinit(runtime->pool);
    sch_runtime_stop(runtime->sch);
    mem_pool_deinit(&runtime->conns);
    mem_pool_deinit(&runtime->dbs);
    api_table_deinit(runtime);
    api_gen_floor = runtime->gen_max;
    if (runtime->cli_account != 0) mem_account_close(runtime->mem, runtime->cli_account);
    api_os_account_close(runtime);
    mem_runtime_deinit(runtime->mem);
    os_mutex_deinit(&runtime->lock);
    memset(runtime, 0, sizeof *runtime);
    g_cli_mode = false;
    os_runtime_release();
    atomic_store_explicit(&g_owner, 0, memory_order_relaxed);
}

void api_leave(void)
{
    if (atomic_fetch_sub_explicit(&g_calls, 1, memory_order_seq_cst) == 1 &&
        atomic_load_explicit(&g_live, memory_order_seq_cst) == nullptr)
        os_unpark_all(&g_calls);
    if (!t_ends_runtime) return;
    // This thread closed the last database: the runtime ends once no call is inside it.
    t_ends_runtime = false;
    for (uint32_t calls = 0; (calls = atomic_load_explicit(&g_calls, memory_order_seq_cst)) != 0;)
        os_park(&g_calls, calls, 10);
    api_runtime_end(&g_runtime);
    api_open_unlock();
}

cn_status api_error_out(cn_error *out, const struct base_error *error)
{
    if (out != nullptr) memcpy(out, error, sizeof *error);
    return error->code;
}

cn_status api_error_end(cn_error *out, struct base_error *error, cn_status status, const char *message)
{
    // The grant statuses never reach the host.
    if (status == CN_ERR_NO_GRANT || status == CN_ERR_NO_FRAME) status = CN_ERR_MEMORY_LIMIT;
    if (status != CN_OK && error->code != status) base_error_set(error, status, 0, message);
    return api_error_out(out, error);
}

cn_status api_out_begin(void *out, uint32_t *struct_size)
{
    *struct_size = 0;
    if (out == nullptr) return CN_ERR_ARGUMENT;
    uint32_t size = 0;
    memcpy(&size, out, sizeof size);
    if (size < sizeof size) return CN_ERR_ARGUMENT;
    memset(out, 0, size);
    memcpy(out, &size, sizeof size);
    *struct_size = size;
    return CN_OK;
}

/* Copies the fields of a filled struct that fit the caller's struct_size, keeping the caller's size. */
static cn_status api_out_copy(void *out, const void *filled, uint32_t known)
{
    uint32_t size = 0;
    CN_TRY(api_out_begin(out, &size));
    if (size > known) size = known;
    memcpy((uint8_t *)out + sizeof size, (const uint8_t *)filled + sizeof size, size - sizeof size);
    return CN_OK;
}

static char *api_u64_text(char *end, uint64_t value)
{
    *--end = '\0';
    do *--end = (char)('0' + value % 10);
    while ((value /= 10) != 0);
    return end;
}

/* The caller's options with defaults applied. An unknown nonzero tail is CN_ERR_MISUSE. */
static cn_status api_options_resolve(const cn_open_options *input, bool in_memory, cn_open_options *out,
                                     struct base_error *error)
{
    *out = (cn_open_options){.struct_size = sizeof *out};
    if (input != nullptr) {
        uint32_t size = input->struct_size;
        if (size < sizeof size) return base_error_set(error, CN_ERR_ARGUMENT, 0, "options struct_size below 4");
        const uint8_t *bytes = (const uint8_t *)input;
        for (uint32_t i = sizeof *out; i < size; i++) {
            if (bytes[i] == 0) continue;
            static const char prefix[] = "options carry an unknown nonzero field at byte ";
            char text[sizeof prefix + 24];
            char number[24];
            const char *digits = api_u64_text(number + sizeof number, i);
            memcpy(text, prefix, sizeof prefix - 1);
            memcpy(text + sizeof prefix - 1, digits, (size_t)(number + sizeof number - digits));
            return base_error_set(error, CN_ERR_MISUSE, 0, text);
        }
        memcpy(out, input, size < sizeof *out ? size : sizeof *out);
        out->struct_size = sizeof *out;
    }
    uint32_t flags = out->flags;
    if (flags & ~0xFFu) return base_error_set(error, CN_ERR_MISUSE, 0, "flags holds an unknown CN_OPEN_ bit");
    if ((flags & CN_OPEN_CREATE) && (flags & CN_OPEN_MUST_EXIST))
        return base_error_set(error, CN_ERR_ARGUMENT, 0, "CN_OPEN_CREATE with CN_OPEN_MUST_EXIST");
    if ((flags & CN_OPEN_ACCEPT_LOG_LOSS) && (flags & (CN_OPEN_READ_ONLY | CN_OPEN_IMAGE_ONLY)))
        return base_error_set(error, CN_ERR_ARGUMENT, 0, "CN_OPEN_ACCEPT_LOG_LOSS with a read-only open");
    if ((flags & CN_OPEN_IMAGE_ONLY) && !(flags & CN_OPEN_READ_ONLY))
        return base_error_set(error, CN_ERR_ARGUMENT, 0, "CN_OPEN_IMAGE_ONLY without CN_OPEN_READ_ONLY");
    if (in_memory && (flags & (CN_OPEN_ACCEPT_LOG_LOSS | CN_OPEN_IMAGE_ONLY)))
        return base_error_set(error, CN_ERR_ARGUMENT, 0, "a repair flag on an in-memory database");
    if (out->limit_scope > CN_LIMIT_PROCESS)
        return base_error_set(error, CN_ERR_ARGUMENT, 0, "limit_scope is not a CN_LIMIT_ value");
    if (out->file_access > CN_FS_ALL)
        return base_error_set(error, CN_ERR_ARGUMENT, 0, "file_access is not a CN_FS_ value");
    if (out->durability > CN_NO_SYNC)
        return base_error_set(error, CN_ERR_ARGUMENT, 0, "durability is not CN_DURABLE or CN_NO_SYNC");
    if (out->page_size != 0 && out->page_size != 4096)
        return base_error_set(error, CN_ERR_ARGUMENT, 0, "page_size must be 0 or 4096");
    if (out->threads > API_THREADS_MAX) return base_error_set(error, CN_ERR_ARGUMENT, 0, "threads above 64");
    if (out->temp_dir == nullptr && out->temp_dir_len != 0)
        return base_error_set(error, CN_ERR_ARGUMENT, 0, "temp_dir_len without temp_dir");
    if (out->temp_dir != nullptr && out->temp_dir_len == 0)
        return base_error_set(error, CN_ERR_ARGUMENT, 0, "temp_dir is empty: pass null for the automatic one");
    if (out->busy_timeout_ms == 0) out->busy_timeout_ms = API_BUSY_DEFAULT_MS;
    if (out->memory_limit == 0 || out->threads == 0) {
        uint64_t physical_bytes = 0;
        uint32_t cores = 0;
        cn_status status = os_machine(&physical_bytes, &cores);
        if (status != CN_OK) return base_error_set(error, status, 0, "cannot read the machine's memory and cores");
        if (out->memory_limit == 0) out->memory_limit = physical_bytes / 4;
        if (out->threads == 0) out->threads = cores == 0 ? 1 : cores > API_THREADS_MAX ? API_THREADS_MAX : cores;
    }
    if (out->limit_scope == CN_LIMIT_PROCESS) {
        uint64_t cap = 0;
        if (os_process_cap_get(&cap) != CN_OK || cap > out->memory_limit)
            return base_error_set(error, CN_ERR_UNSUPPORTED, 0,
                                  "limit_scope CN_LIMIT_PROCESS needs an OS cap at or below memory_limit in place");
    }
    return CN_OK;
}

/* The pool object, its slot table, the frame-table directory and the last partial slab of its two tables. */
enum : uint64_t { API_BUF_FIXED_BYTES = 5ull * MEM_SLAB_BYTES, API_DB_FIXED_BYTES = 2ull * MEM_SLAB_BYTES };

/* The tables one open database takes from MEM_ACC_FIXED: the space map's state and one slab of recovery, which no
 * sizing call counts, then recovery, transactions and the store. */
static uint64_t api_db_fixed_bytes(uint32_t arena_slabs, uint32_t, uint32_t statements_max, void *)
{
    uint64_t arena_bytes = (uint64_t)arena_slabs * MEM_SLAB_BYTES;
    return API_DB_FIXED_BYTES + ckpt_fixed_bytes(arena_bytes) + txn_fixed_bytes(arena_bytes, statements_max) +
           store_fixed_bytes(API_CLAIM_SLOTS, api_cat_entries(arena_slabs));
}

/* The runtime's tables and the pool object, plus the tables of one open database. */
static uint64_t api_fixed_bytes(uint32_t arena_slabs, uint32_t n_workers, uint32_t statements_max, void *)
{
    return api_table_bytes(arena_slabs, statements_max) + sch_fixed_bytes(n_workers, statements_max) +
           API_BUF_FIXED_BYTES + api_db_fixed_bytes(arena_slabs, n_workers, statements_max, nullptr);
}

cn_status api_task_run(struct sch *sch, sch_turn_fn *turn, void *state)
{
    struct sch_request request = {.turn = turn, .state = state};
    CN_TRY(sch_owner_open(sch, SCH_TICKETS_DEFAULT, nullptr, &request.owner));
    cn_status status = sch_request_run(sch, &request, 0, nullptr, nullptr);
    sch_owner_close(sch, request.owner);
    return status;
}

struct account_job {
    buf_pool *pool;
    uint32_t min_slabs, want_slabs;
    mem_account *out;
};

static enum sch_turn_result account_turn(void *state, struct sch_wait_desc *, cn_status *status)
{
    const struct account_job *job = state;
    *status = buf_account_open(job->pool, job->min_slabs, job->want_slabs, job->out);
    return SCH_DONE;
}

cn_status api_account_open(struct api_runtime *runtime, uint32_t busy_timeout_ms, const struct api_conn *conn,
                           uint32_t min_slabs, uint32_t want_slabs, mem_account *out)
{
    cn_status status = buf_account_open(runtime->pool, min_slabs, want_slabs, out);
    if (sch_on_worker()) return status;
    if (status == CN_ERR_MEMORY_LIMIT) {
        struct account_job job = {.pool = runtime->pool, .min_slabs = min_slabs, .want_slabs = want_slabs, .out = out};
        status = api_task_run(runtime->sch, account_turn, &job);
    }
    if (status != CN_ERR_NO_GRANT && status != CN_ERR_MEMORY_LIMIT) return status;
    // Running statements hold the slabs, or an admission waits for them: queue like a statement, which asks the holders
    // to give slabs back and fails at once only if no release could ever serve the account.
    struct mem_admission queue = {0};
    bool swept = false;
    const uint64_t since = os_now_monotonic_ns(), deadline = since + (uint64_t)busy_timeout_ms * 1000000;
    for (;;) {
        status = mem_admit(runtime->mem, min_slabs, want_slabs, 0, &queue, out);
        if (status != CN_WAIT) return status;
        if (conn != nullptr && swept && mem_admit_blocked(runtime->mem, &queue, min_slabs, conn)) status = CN_ERR_BUSY;
        if (conn != nullptr && (atomic_load_explicit(&conn->cancel, memory_order_acquire) & API_CANCELLED))
            status = CN_ERR_CANCELLED;
        if (busy_timeout_ms != UINT32_MAX && os_now_monotonic_ns() >= deadline) status = CN_ERR_BUSY;
        if (status != CN_WAIT) {
            mem_admit_cancel(runtime->mem, &queue);
            return status;
        }
        swept = api_admission_wait(runtime, conn, &queue, since);
    }
}

static cn_status api_runtime_start(const cn_open_options *options, struct base_error *error)
{
    struct api_runtime *runtime = &g_runtime;
    if (api_gen_floor >= API_GEN_MAX)
        return base_error_set(error, CN_ERR_ID_SPACE, 0, "handle generations of this process are used up");
    cn_status status = os_runtime_claim();
    if (status != CN_OK) return base_error_set(error, status, 0, "another copy of the engine runs in this process");
    const struct mem_terms terms = {.fixed_bytes = api_fixed_bytes,
                                    .db_fixed_bytes = api_db_fixed_bytes,
                                    .cli_slabs = g_cli_mode ? API_CLI_SLABS : 0,
                                    .db_slabs = API_DB_ACCOUNT_SLABS,
                                    .commit_all = (options->flags & CN_OPEN_COMMIT_ARENA) != 0};
    status =
        mem_runtime_init(options->memory_limit, options->threads, options->limit_scope, &terms, &runtime->mem, error);
    if (status != CN_OK) {
        os_runtime_release();
        return status;
    }
    status = api_os_account_open(runtime);
    if (status == CN_OK && g_cli_mode) {
        status = mem_account_open(runtime->mem, API_CLI_SLABS, API_CLI_SLABS, &runtime->cli_account);
        if (status != CN_OK) api_os_account_close(runtime);
    }
    if (status != CN_OK) {
        mem_runtime_deinit(runtime->mem);
        memset(runtime, 0, sizeof *runtime);
        os_runtime_release();
        return base_error_set(error, status == CN_ERR_NO_GRANT ? CN_ERR_MEMORY_LIMIT : status, 0,
                              "the runtime's memory accounts could not open");
    }
    os_mutex_init(&runtime->lock, OS_RANK_TXN_TABLES);
    status = sch_runtime_start(runtime->mem, options->threads, &runtime->sch);
    if (status == CN_OK) {
        const struct buf_config config = {
            .sch = runtime->sch, .page_size = FMT_PAGE_SIZE, .n_workers = options->threads};
        status = buf_pool_init(runtime->mem, &config, &runtime->pool);
        if (status == CN_OK) {
            status = api_table_init(runtime, api_gen_floor);
            if (status != CN_OK) buf_pool_deinit(runtime->pool);
        }
        if (status != CN_OK) sch_runtime_stop(runtime->sch);
    }
    if (status != CN_OK) {
        os_mutex_deinit(&runtime->lock);
        api_os_account_close(runtime);
        mem_runtime_deinit(runtime->mem);
        memset(runtime, 0, sizeof *runtime);
        os_runtime_release();
        return base_error_set(error, status == CN_ERR_NO_GRANT ? CN_ERR_MEMORY_LIMIT : status, 0,
                              "the engine runtime could not start");
    }
    runtime->threads = options->threads;
    runtime->scope = options->limit_scope;
    runtime->limit = options->memory_limit;
    return CN_OK;
}

/* The open lock keeps the files and the first engine's path buffer live through the lookup. */
static cn_status open_alias(struct api_runtime *runtime, const char *path, uint64_t len, const cn_open_options *opts,
                            cn_db *out, struct base_error *error)
{
    char *name = runtime->files->engine->path_buffer;
    memcpy(name, path, len);
    name[len] = 0;
    os_file_id id;
    cn_status status = os_path_identity(name, &id);
    if (status == CN_ERR_NOT_FOUND) return CN_OK;
    if (status != CN_OK) return base_error_set(error, status, 0, "cannot identify the database file");
    for (struct api_db *db = runtime->files; db != nullptr; db = db->next) {
        struct api_engine *engine = db->engine;
        if (memcmp(&id, &engine->fs.db_id, sizeof id) != 0) continue;
        os_file_id held;
        status = os_file_identity(engine->file, &held);
        if (status != CN_OK || memcmp(&id, &held, sizeof id) != 0)
            return base_error_set(error, status == CN_OK ? CN_ERR_BUSY : status, 0, "database file identity changed");
        const cn_open_options *first = &engine->options;
        const uint32_t modes = CN_OPEN_READ_ONLY | CN_OPEN_IMAGE_ONLY | CN_OPEN_REQUIRE_SERIALIZABLE;
        if (((first->flags ^ opts->flags) & modes) || (opts->flags & CN_OPEN_ACCEPT_LOG_LOSS) ||
            first->durability != opts->durability || first->file_access != opts->file_access ||
            first->busy_timeout_ms != opts->busy_timeout_ms ||
            first->max_snapshot_age_ms != opts->max_snapshot_age_ms || first->max_txn_age_ms != opts->max_txn_age_ms ||
            first->max_file_bytes != opts->max_file_bytes || first->temp_max_bytes != opts->temp_max_bytes ||
            first->temp_dir_len != opts->temp_dir_len ||
            (opts->temp_dir_len && memcmp(first->temp_dir, opts->temp_dir, opts->temp_dir_len) != 0))
            return base_error_set(error, CN_ERR_ALREADY_OPEN, 0, "the database is open with different options");
        status = api_handle_new(runtime, CN_KIND_DB, db, UINT32_MAX, &out->v);
        if (status != CN_OK) return base_error_set(error, status, 0, "the handle table is full");
        db->handles++;
        break;
    }
    return CN_OK;
}

static cn_status api_open_locked(const char *path, uint64_t path_len, const cn_open_options *options, cn_db *out,
                                 bool *alias, struct base_error *error)
{
    struct api_runtime *runtime = atomic_load_explicit(&g_live, memory_order_relaxed);
    bool first = runtime == nullptr;
    if (first) {
        atomic_store_explicit(&g_owner, os_process_id(), memory_order_relaxed);
        const cn_status started = api_runtime_start(options, error);
        if (started != CN_OK) {
            atomic_store_explicit(&g_owner, 0, memory_order_relaxed);
            return started;
        }
        runtime = &g_runtime;
    } else if (runtime->limit != options->memory_limit || runtime->threads != options->threads ||
               runtime->scope != options->limit_scope) {
        return base_error_set(error, CN_ERR_RUNTIME_MISMATCH, 0,
                              "memory_limit, threads and limit_scope must match the databases already open");
    } else if (path != nullptr && !(options->flags & CN_OPEN_CREATE) && runtime->files != nullptr) {
        cn_status status = open_alias(runtime, path, path_len, options, out, error);
        if (status != CN_OK) {
            error->phase = CN_PHASE_OPEN;
            return status;
        }
        if (out->v != 0) {
            *alias = true;
            return CN_OK;
        }
    }
    cn_status status = CN_OK;
    os_mutex_lock(&runtime->lock);
    struct api_db *database = mem_pool_get(&runtime->dbs);
    os_mutex_unlock(&runtime->lock);
    if (database == nullptr) {
        status = CN_ERR_BUSY;
        base_error_set(error, status, 0, "64 databases are open in this process");
    }
    if (status == CN_OK) {
        *database = (struct api_db){0};
        database->recovery.struct_size = sizeof database->recovery;
        status = api_engine_open(runtime->mem, runtime->sch, runtime->pool, path, path_len, options, &database->engine,
                                 &database->recovery, error);
        if (status == CN_OK) {
            status = api_handle_new(runtime, CN_KIND_DB, database, UINT32_MAX, &out->v);
            if (status != CN_OK) {
                api_engine_close(database->engine);
                base_error_set(error, status, 0, "the handle table is full");
            }
        }
    }
    if (status != CN_OK) {
        if (database != nullptr) {
            os_mutex_lock(&runtime->lock);
            mem_pool_put(&runtime->dbs, database);
            os_mutex_unlock(&runtime->lock);
        }
        if (first) api_runtime_end(runtime);
        return status;
    }
    database->handles = 1;
    if (path != nullptr && database->engine->file != nullptr) {
        database->next = runtime->files;
        runtime->files = database;
    }
    runtime->db_count++;
    if (first) atomic_store_explicit(&g_live, runtime, memory_order_seq_cst);
    return CN_OK;
}

static cn_status api_db_begin(cn_db handle, struct api_runtime **runtime, struct api_db **database);

cn_status cn_open(const char *path, uint64_t path_len, const cn_open_options *options, cn_db *out, cn_error *err)
{
    struct base_error error;
    base_error_set(&error, CN_OK, 0, nullptr);
    cn_status status = CN_OK;
    if (out == nullptr) {
        base_error_set(&error, CN_ERR_ARGUMENT, 0, "out is null");
        return api_error_out(err, &error);
    }
    out->v = 0;
    status = api_entry_check();
    if (status != CN_OK) {
        base_error_set(&error, status, 0, "the API was called from an engine worker or a callback");
        return api_error_out(err, &error);
    }
    if (api_forked()) {
        base_error_set(&error, CN_ERR_FORKED, 0, "the engine was started before a fork");
        return api_error_out(err, &error);
    }
    if (path == nullptr && path_len != 0) {
        base_error_set(&error, CN_ERR_ARGUMENT, 0, "path_len without path");
        return api_error_out(err, &error);
    }
    bool in_memory = path == nullptr || path_len == 0 || (path_len == 8 && memcmp(path, ":memory:", 8) == 0);
    if (path_len >= ENGINE_PATH_MAX - 8 || (path_len && memchr(path, 0, path_len))) {
        base_error_set(&error, CN_ERR_ARGUMENT, 0, "invalid database path");
        return api_error_out(err, &error);
    }
    cn_open_options resolved;
    status = api_options_resolve(options, in_memory, &resolved, &error);
    // A shortage while other databases are open can end when their statements do, so the open retries until the busy
    // timeout, outside the lock so that they can close meanwhile.
    uint64_t deadline = os_now_monotonic_ns() + (uint64_t)resolved.busy_timeout_ms * 1000000;
    bool alias = false;
    uint32_t backoff = 25;
    while (status == CN_OK) {
        api_open_lock();
        const struct api_runtime *runtime = atomic_load_explicit(&g_live, memory_order_relaxed);
        api_open_locked(in_memory ? nullptr : path, in_memory ? 0 : path_len, &resolved, out, &alias, &error);
        bool others = runtime != nullptr && runtime->db_count != 0;
        api_open_unlock();
        uint32_t delay = 1;
        if (error.code == CN_ERR_LOCKED ||
            (error.code == CN_ERR_FILE_ACCESS_DENIED && error.detail != CN_DETAIL_NOT_REGULAR)) {
            delay = backoff;
            if (backoff < 250) backoff += 25;
        } else if (error.code != CN_ERR_MEMORY_LIMIT || !others) {
            break;
        }
        if (resolved.busy_timeout_ms != UINT32_MAX) {
            uint64_t now = os_now_monotonic_ns();
            if (now >= deadline) break;
            uint64_t left = (deadline - now + 999999) / 1000000;
            if (delay > left) delay = (uint32_t)left;
        }
        _Atomic uint32_t never = 0;
        os_park(&never, 0, delay);
        base_error_set(&error, CN_OK, 0, nullptr);
    }
    struct api_runtime *runtime = nullptr;
    struct api_db *database = nullptr;
    if (!alias && error.code == CN_OK && api_db_begin(*out, &runtime, &database) == CN_OK) {
        api_health_start(*out, database);
        api_object_end(runtime, out->v);
    }
    return api_error_out(err, &error);
}

cn_status cn_close(cn_db database)
{
    return api_handle_close(database.v, CN_KIND_DB, nullptr);
}

void api_db_destroy(struct api_runtime *runtime, struct api_db *database)
{
    api_open_lock();
    if (--database->handles != 0) {
        api_open_unlock();
        return;
    }
    if (database->engine->file != nullptr && !database->engine->in_memory) {
        struct api_db **at = &runtime->files;
        while (*at != database) at = &(*at)->next;
        *at = database->next;
    }
    api_engine_close(database->engine);
    os_mutex_lock(&runtime->lock);
    mem_pool_put(&runtime->dbs, database);
    os_mutex_unlock(&runtime->lock);
    if (--runtime->db_count != 0) {
        api_open_unlock();
        return;
    }
    // The last database: the runtime ends when this thread leaves its call, and the open lock stays held until then.
    atomic_store_explicit(&g_live, nullptr, memory_order_seq_cst);
    t_ends_runtime = true;
}

static cn_status api_db_begin(cn_db handle, struct api_runtime **runtime, struct api_db **database)
{
    return api_object_begin(handle.v, CN_KIND_DB, nullptr, runtime, (void **)database, nullptr);
}

cn_status cn_db_recovery_info(cn_db handle, cn_recovery_info *out)
{
    struct api_runtime *runtime = nullptr;
    struct api_db *database = nullptr;
    CN_TRY(api_db_begin(handle, &runtime, &database));
    cn_status status = api_out_copy(out, &database->recovery, sizeof database->recovery);
    api_object_end(runtime, handle.v);
    return status;
}

cn_status cn_db_health(cn_db handle, struct cn_db_health *out)
{
    struct api_runtime *runtime = nullptr;
    struct api_db *database = nullptr;
    CN_TRY(api_db_begin(handle, &runtime, &database));
    struct cn_db_health health = {.struct_size = sizeof health};
    api_engine_health(database->engine, &health);
    api_health_read(handle, database, &health);
    cn_status status = api_out_copy(out, &health, sizeof health);
    api_object_end(runtime, handle.v);
    return status;
}

static_assert(sizeof(cn_event) == sizeof(struct base_event) &&
              offsetof(cn_event, counters) == offsetof(struct base_event, counters));
static_assert(BASE_EVENT_STMT_END == CN_EVENT_STMT_END && BASE_EVENT_GRANT_WAIT == CN_EVENT_GRANT_WAIT &&
              BASE_EVENT_SPILL == CN_EVENT_SPILL && BASE_EVENT_COMMIT == CN_EVENT_COMMIT &&
              BASE_EVENT_CHECKPOINT == CN_EVENT_CHECKPOINT);

cn_status cn_events_read(cn_db handle, cn_event *out, uint32_t cap, uint32_t *n, uint64_t *lost)
{
    struct api_runtime *runtime = nullptr;
    struct api_db *database = nullptr;
    if (n == nullptr || lost == nullptr || (out == nullptr && cap != 0)) return CN_ERR_ARGUMENT;
    *n = 0;
    *lost = 0;
    CN_TRY(api_db_begin(handle, &runtime, &database));
    base_events_read(database->engine->events, (struct base_event *)(void *)out, cap, n, lost);
    api_object_end(runtime, handle.v);
    return CN_OK;
}

cn_status api_db_delta(cn_db handle, uint64_t *bytes, uint64_t *cap, uint64_t *tasks)
{
    struct api_runtime *runtime = nullptr;
    struct api_db *database = nullptr;
    CN_TRY(api_db_begin(handle, &runtime, &database));
    api_engine_delta(database->engine, bytes, cap, tasks);
    api_object_end(runtime, handle.v);
    return CN_OK;
}

cn_status api_db_pages(cn_db handle, uint64_t *file_pages, uint64_t *free_pages)
{
    struct api_runtime *runtime = nullptr;
    struct api_db *database = nullptr;
    CN_TRY(api_db_begin(handle, &runtime, &database));
    api_engine_pages(database->engine, file_pages, free_pages);
    api_object_end(runtime, handle.v);
    return CN_OK;
}

cn_status api_db_funcs(cn_db handle, struct exec_funcs **out)
{
    struct api_runtime *runtime = nullptr;
    struct api_db *database = nullptr;
    CN_TRY(api_db_begin(handle, &runtime, &database));
    *out = database->engine->funcs;
    api_object_end(runtime, handle.v);
    return CN_OK;
}

cn_status api_db_opt_flags(cn_db handle, uint32_t flags)
{
    struct api_runtime *runtime = nullptr;
    struct api_db *database = nullptr;
    CN_TRY(api_db_begin(handle, &runtime, &database));
    atomic_store_explicit(&database->engine->opt_flags, flags, memory_order_relaxed);
    api_object_end(runtime, handle.v);
    return CN_OK;
}

cn_status api_db_ckpt(cn_db handle, struct ckpt **out)
{
    struct api_runtime *runtime = nullptr;
    struct api_db *database = nullptr;
    CN_TRY(api_db_begin(handle, &runtime, &database));
    *out = database->engine->ckpt;
    api_object_end(runtime, handle.v);
    return CN_OK;
}

cn_status api_db_maint_busy(cn_db handle, bool *busy)
{
    struct api_runtime *runtime = nullptr;
    struct api_db *database = nullptr;
    CN_TRY(api_db_begin(handle, &runtime, &database));
    *busy = api_engine_maint_busy(database->engine);
    api_object_end(runtime, handle.v);
    return CN_OK;
}

cn_status cn_db_open_handles(cn_db handle, uint32_t *counts, uint32_t cap)
{
    if (counts == nullptr && cap != 0) return CN_ERR_ARGUMENT;
    for (uint32_t i = 0; i < cap; i++) counts[i] = 0;
    struct api_runtime *runtime = nullptr;
    struct api_db *database = nullptr;
    CN_TRY(api_db_begin(handle, &runtime, &database));
    uint32_t root = api_slot_of(handle.v);
    os_mutex_lock(&runtime->lock);
    for (uint32_t slot = 0; slot < runtime->slot_count; slot++) {
        const struct api_slot *entry = api_slot_at(runtime, slot);
        if ((atomic_load_explicit(&entry->state, memory_order_relaxed) & API_REFS) == 0) continue;
        uint32_t top = slot;
        while (api_slot_at(runtime, top)->parent != UINT32_MAX) top = api_slot_at(runtime, top)->parent;
        if (top == root && entry->kind < cap) counts[entry->kind]++;
    }
    os_mutex_unlock(&runtime->lock);
    api_object_end(runtime, handle.v);
    return CN_OK;
}

static_assert(CN_FS_NONE == IO_FS_NONE && CN_FS_GRANTED_ONLY == IO_FS_GRANTED_ONLY && CN_FS_ALL == IO_FS_ALL &&
              CN_FS_READ == IO_FS_READ && CN_FS_WRITE == IO_FS_WRITE && CN_DETAIL_NOT_REGULAR == 1);

cn_status cn_fs_grant(cn_db handle, const char *dir, uint64_t len, uint32_t rights, cn_error *err)
{
    struct base_error error;
    base_error_set(&error, CN_OK, 0, nullptr);
    struct api_runtime *runtime = nullptr;
    struct api_db *database = nullptr;
    cn_status status = api_db_begin(handle, &runtime, &database);
    if (status != CN_OK) {
        base_error_set(&error, status, 0, "not an open database");
        return api_error_out(err, &error);
    }
    (void)io_fs_grant(&database->engine->fs, dir, len, rights, &error);
    api_object_end(runtime, handle.v);
    return api_error_out(err, &error);
}

cn_status cn_fs_revoke_all(cn_db handle)
{
    struct api_runtime *runtime = nullptr;
    struct api_db *database = nullptr;
    CN_TRY(api_db_begin(handle, &runtime, &database));
    io_fs_revoke_all(&database->engine->fs);
    api_object_end(runtime, handle.v);
    return CN_OK;
}

cn_status cn_memory_stats(cn_db handle, struct cn_memory_stats *out)
{
    struct api_runtime *runtime = nullptr;
    struct api_db *database = nullptr;
    CN_TRY(api_db_begin(handle, &runtime, &database));
    struct mem_stats stats;
    mem_stats_read(runtime->mem, &stats);
    struct cn_memory_stats filled = {
        .struct_size = sizeof filled,
        .scope = stats.scope,
        .limit = stats.limit,
        .arena_bytes = stats.arena_bytes,
        .arena_committed = stats.arena_committed,
        .engine_peak = stats.engine_peak,
        .image_bytes = stats.image_bytes,
        .stack_bytes = (uint64_t)runtime->threads * MEM_STACK_BYTES,
        .cache_bytes = (uint64_t)stats.used_slabs[MEM_ACC_CACHE] * MEM_SLAB_BYTES,
        .statement_bytes = (uint64_t)stats.used_slabs[MEM_ACC_FIRST_DYNAMIC] * MEM_SLAB_BYTES,
        .result_bytes = atomic_load_explicit(&runtime->result_slabs, memory_order_relaxed) * MEM_SLAB_BYTES,
        .commit_failures = stats.commit_failures,
        .admissions_waiting = stats.admissions_waiting,
        .creation_unverified = database->engine->creation_unverified,
    };
    if (database->engine->temp != nullptr) {
        struct tmp_stats temp;
        tmp_space_stats(database->engine->temp, &temp);
        filled.temp_bytes = temp.extents_used * TMP_EXTENT_BYTES + temp.database_bytes;
        filled.temp_max_bytes = temp.max_bytes;
    }
    if (database->engine->ckpt != nullptr) {
        struct txn_ages ages;
        txn_ages(ckpt_txn_mgr(database->engine->ckpt), &ages);
        filled.oldest_view_age_ms = ages.view_ns / 1000000;
        filled.oldest_view_held_bytes = ages.view_freed_pages * FMT_PAGE_SIZE;
        filled.oldest_txn_age_ms = ages.rw_ns / 1000000;
        filled.durable_pins = ages.pins;
    }
    for (mem_account account = MEM_ACC_RES_COMMIT; account < MEM_ACC_FIRST_DYNAMIC; account++)
        filled.reserve_bytes += (uint64_t)stats.used_slabs[account] * MEM_SLAB_BYTES;
    if (os_process_memory(&filled.process_private_bytes, &filled.process_peak_bytes) != CN_OK)
        filled.process_private_bytes = filled.process_peak_bytes = 0;
    cn_status status = api_out_copy(out, &filled, sizeof filled);
    api_object_end(runtime, handle.v);
    return status;
}
