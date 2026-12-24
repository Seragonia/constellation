/* One open database: its file, its temp space, recovery, the store and the registries that statements run with. */
#include "api_internal.h"
#include "exec.h"
#include "fts.h"
#include "ld.h"
#include "opt.h"
#include "store.h"
#include "vec.h"

#include <stdio.h>

enum : uint64_t { ENGINE_LOG_BYTES = 8ull << 20 };
enum : uint32_t { ENGINE_ACCOUNT_MIN = 3 };
#define ENGINE_FILES_FULL "the buffer pool serves 64 files, two per open database: close a database first"
enum engine_op : uint8_t {
    ENGINE_PROBE,
    ENGINE_CREATE,
    ENGINE_RECOVER,
    ENGINE_DISCARD,
    ENGINE_TEMP_CLOSE,
    ENGINE_JOBS
};

/* One step of the open or the close that must run on a worker. */
struct engine_step {
    struct api_engine *engine;
    const struct ckpt_deps *deps;
    const struct ckpt_create_opts *create;
    struct cn_recovery_info *recovery;
    struct base_error *error;
    uint8_t *db_id;
    bool restart;
    uint32_t open_flags;
    uint8_t op;
};

static cn_status maint_open(struct api_engine *engine);
static void maint_close(struct api_engine *engine);

static enum sch_turn_result engine_turn(void *state, struct sch_wait_desc *, cn_status *status)
{
    struct engine_step *step = state;
    struct api_engine *engine = step->engine;
    *status = CN_OK;
    switch (step->op) {
    case ENGINE_PROBE: *status = ckpt_probe(engine->sch, engine->file, step->db_id, &step->restart); break;
    case ENGINE_CREATE: *status = ckpt_create(step->deps, step->create, step->error); break;
    case ENGINE_RECOVER:
        *status = ckpt_recover(step->deps, step->open_flags, step->recovery, &engine->ckpt, step->error);
        break;
    case ENGINE_DISCARD:
        buf_discard_file(engine->pool, engine->slot);
        engine->attached = false;
        break;
    case ENGINE_TEMP_CLOSE:
        tmp_space_close(engine->temp);
        engine->temp = nullptr;
        break;
    case ENGINE_JOBS:
        *status = job_resume_all(&engine->alg);
        // A delta left above its cap by the last close is drained from the open on.
        api_engine_maintain(engine);
        break;
    default: *status = CN_ERR_INTERNAL;
    }
    return SCH_DONE;
}

static cn_status engine_run(struct api_engine *engine, struct engine_step *step, uint8_t op)
{
    step->engine = engine;
    step->op = op;
    return api_task_run(engine->sch, engine_turn, step);
}

static void hex(char *out, const uint8_t *bytes, uint32_t n)
{
    for (uint32_t i = 0; i < n; i++) {
        out[2 * i] = "0123456789abcdef"[bytes[i] >> 4];
        out[2 * i + 1] = "0123456789abcdef"[bytes[i] & 15];
    }
}

static void unhex(uint8_t *out, const char *digits, uint32_t n)
{
    for (uint32_t i = 0; i < n; i++) {
        uint8_t byte = 0;
        for (uint32_t half = 0; half < 2; half++) {
            char c = digits[2 * i + half];
            byte = (uint8_t)(byte << 4 | (c <= '9' ? c - '0' : c - 'a' + 10));
        }
        out[i] = byte;
    }
}

/* The files an open puts in its temp directory: the owner record, the temp file, an in-memory database's file. */
static const char *const engine_temp_files[] = {"owner", "temp", "data"};

/* Whether the directory `name` is a dead open's: it holds nothing but engine_temp_files, and its owner record, which no
 * open holds locked, names the directory. entry is a name buffer of OS_DIR_NAME_BYTES. */
static bool engine_temp_dead(os_dir *dir, const char *name, char *entry)
{
    bool is_dir = false, restart = true;
    cn_status status;
    while ((status = os_dir_next(dir, restart, entry, OS_DIR_NAME_BYTES, &is_dir)) == CN_OK) {
        restart = false;
        bool known = false;
        for (uint32_t i = 0; i < 3; i++) known = known || strcmp(entry, engine_temp_files[i]) == 0;
        if (is_dir || !known) return false;
    }
    os_file *owner = nullptr;
    if (status != CN_EOF || os_dir_open_file(dir, "owner", OS_READ | OS_LOCK_EXCLUSIVE, &owner, nullptr) != CN_OK)
        return false;
    uint8_t record[65], want[64] = {0};
    uint32_t done = 0;
    bool whole = os_file_read_at(owner, 0, record, sizeof record, &done) == CN_OK && done == 64;
    os_file_close(owner);
    unhex(want, name + 3, 16);
    unhex(want + 16, name + 36, 16);
    // Any process id: the record's opener is gone.
    memset(record + 32, 0, 4);
    return whole && memcmp(record, want, sizeof want) == 0;
}

/* Removes the temp directories whose opener is gone: the name starts with the first `match` bytes of temp_name and
 * engine_temp_dead proves the directory an open's. A database sweeps its own (36 bytes: "cn-" and its id); an in-memory
 * one, whose id no later open shares, matches any database id. Best effort: an open never fails here. */
static void engine_temp_sweep(struct api_engine *engine, char *name, uint32_t match)
{
    bool is_dir = false, restart = true;
    char entry[OS_DIR_NAME_BYTES];
    while (os_dir_next(engine->temp_parent, restart, name, OS_DIR_NAME_BYTES, &is_dir) == CN_OK) {
        restart = false;
        static const char digits[] = "0123456789abcdef";
        if (!is_dir || strncmp(name, engine->temp_name, match) != 0 || strspn(name + 3, digits) != 32 ||
            name[35] != '-' || strspn(name + 36, digits) != 32 || name[68] != 0)
            continue;
        os_dir *dead = nullptr;
        if (os_dir_open_dir(engine->temp_parent, name, &dead) != CN_OK) continue;
        bool gone = engine_temp_dead(dead, name, entry);
        // The owner record goes last, so a directory a failure leaves behind still proves whose it is.
        for (uint32_t i = 3; gone && i-- > 0;) {
            cn_status status = os_dir_remove(dead, engine_temp_files[i]);
            gone = status == CN_OK || status == CN_ERR_NOT_FOUND;
        }
        os_dir_close(dead);
        if (gone) (void)os_dir_remove(engine->temp_parent, name);
    }
}

/* The owner record: db_id, the random half of the name and the process id, held open and locked until close. */
static cn_status engine_temp_owner(struct api_engine *engine, const uint8_t db_id[16], const uint8_t random[16],
                                   struct base_error *error)
{
    uint8_t record[64] = {0};
    uint32_t pid = os_process_id();
    memcpy(record, db_id, 16);
    memcpy(record + 16, random, 16);
    memcpy(record + 32, &pid, sizeof pid);
    CN_TRY(os_dir_create_file(engine->temp_dir, "owner", OS_READ | OS_WRITE | OS_LOCK_EXCLUSIVE, &engine->temp_owner,
                              error));
    return os_file_write_at(engine->temp_owner, 0, record, sizeof record);
}

/* Opens the private temp directory under dir and the temp file in it. The file of an in-memory database lives there
 * too. */
static cn_status engine_temp_open(struct api_engine *engine, const char *dir, const uint8_t db_id[16],
                                  uint64_t temp_max_bytes, bool in_memory, char *scratch, struct base_error *error)
{
    uint8_t random[16];
    CN_TRY(os_random(random, sizeof random));
    memcpy(engine->temp_name, "cn-", 3);
    hex(engine->temp_name + 3, db_id, 16);
    engine->temp_name[35] = '-';
    hex(engine->temp_name + 36, random, 16);
    engine->temp_name[68] = '\0';
    bool fallback = engine->read_only && !in_memory && engine->options.temp_dir == nullptr;
    for (;;) {
        cn_status status = os_dir_open(dir, &engine->temp_parent, error);
        if (status == CN_ERR_NOT_FOUND) return base_error_set(error, CN_ERR_IO, 0, "the temp directory does not exist");
        if (status == CN_OK) {
            engine_temp_sweep(engine, scratch, in_memory ? 3 : 36);
            status = os_dir_create_dir(engine->temp_parent, engine->temp_name, &engine->temp_dir, error);
        }
        if (status == CN_OK) break;
        if (!fallback || status != CN_ERR_FILE_ACCESS_DENIED) return status;
        os_dir_close(engine->temp_parent);
        engine->temp_parent = nullptr;
        fallback = false;
        CN_TRY(os_temp_root(scratch, ENGINE_PATH_MAX));
        dir = scratch;
        base_error_set(error, CN_OK, 0, nullptr);
    }
    CN_TRY(engine_temp_owner(engine, db_id, random, error));
    CN_TRY(os_dir_canonical(engine->temp_dir, scratch, ENGINE_PATH_MAX - 8));
    size_t len = strlen(scratch);
    memcpy(scratch + len, OS_SEP "temp", 6);
    CN_TRY(os_file_open(scratch, OS_READ | OS_WRITE | OS_TEMP | OS_DIRECT, &engine->temp_file, error));
    cn_status status = tmp_space_open(engine->mem, engine->account, engine->sch, engine->pool, engine->temp_file,
                                      temp_max_bytes, &engine->temp);
    if (status == CN_ERR_BUSY) return base_error_set(error, status, 0, ENGINE_FILES_FULL);
    CN_TRY(status);
    if (!in_memory) return CN_OK;
    memcpy(scratch + len, OS_SEP "data", 6);
    return os_file_open(scratch, OS_READ | OS_WRITE | OS_TEMP | OS_DIRECT, &engine->file, error);
}

/* The database's directory: the path up to its last separator, or the current directory. */
static void engine_dir_of(char *out, const char *db_path, uint64_t path_len)
{
    memcpy(out, db_path, path_len);
    out[path_len] = '\0';
    char *path = out, *cut = nullptr;
    for (char *at = path; *at != '\0'; at++)
        if (os_path_sep(*at)) cut = at;
    if (cut == nullptr) {
        memcpy(path, ".", 2);
    } else {
        // "C:\file" keeps the root's separator.
        cut[cut == path || cut[-1] == ':' ? 1 : 0] = '\0';
    }
}

/* Another process holds the file open: say so, with the name. */
static cn_status engine_locked(const char *path, struct base_error *error)
{
    char message[2 * BASE_ERROR_MESSAGE_BYTES];
    snprintf(message, sizeof message, "another process has the database file open: %s", path);
    return base_error_set(error, CN_ERR_LOCKED, 0, message);
}

/* Opens the file at path, held in scratch as a C string, or creates it. The directory of a created file is open in
 * engine->made_dir before the file exists, so a failed open can always remove the name again. */
static cn_status engine_file_open(struct api_engine *engine, char *scratch, const char *path, uint64_t path_len,
                                  uint32_t flags, bool *created, struct base_error *error)
{
    uint32_t mode = OS_READ | OS_DIRECT | (engine->read_only ? OS_LOCK_SHARED : OS_WRITE | OS_LOCK_DATABASE);
    *created = false;
    cn_status status = CN_ERR_NOT_FOUND;
    if (!(flags & CN_OPEN_CREATE)) status = os_file_open(scratch, mode, &engine->file, error);
    if (status == CN_ERR_LOCKED) return engine_locked(scratch, error);
    if (status != CN_ERR_NOT_FOUND) return status;
    if (engine->read_only || (flags & CN_OPEN_MUST_EXIST))
        return base_error_set(error, CN_ERR_IO, 0, "the database file does not exist");
    engine_dir_of(scratch, path, path_len);
    status = os_dir_open(scratch, &engine->made_dir, error);
    if (status == CN_ERR_NOT_FOUND)
        return base_error_set(error, CN_ERR_IO, 0, "the directory of the database file does not exist");
    CN_TRY(status);
    memcpy(scratch, path, path_len);
    scratch[path_len] = '\0';
    status = os_file_open(scratch, mode | OS_CREATE_NEW, &engine->file, error);
    *created = status == CN_OK;

    if (!*created) {
        os_dir_close(engine->made_dir);
        engine->made_dir = nullptr;
        if (status == CN_ERR_FILE_EXISTS) {
            if ((flags & CN_OPEN_CREATE) && !engine->read_only) {
                status = os_file_open(scratch, mode, &engine->file, error);
                if (status != CN_ERR_LOCKED) return status;
            }
            return base_error_set(error, CN_ERR_FILE_EXISTS, 0, "the database file already exists");
        }
    }
    return status;
}

/* Binds the file to a pool slot, which takes the database's share of the reserves. While a memory admission waits, the
 * share is refused, so the open retries until the busy timeout. */
static cn_status engine_attach(struct api_engine *engine, uint32_t seed, struct base_error *error)
{
    uint64_t deadline = os_now_monotonic_ns() + (uint64_t)engine->busy_timeout_ms * 1000000;
    for (;;) {
        cn_status status = buf_file_attach(engine->pool, engine->file, false, seed, &engine->slot);
        engine->attached = status == CN_OK;
        if (status == CN_ERR_BUSY) return base_error_set(error, status, 0, ENGINE_FILES_FULL);
        if (status != CN_ERR_NO_GRANT) return status;
        if (engine->busy_timeout_ms != UINT32_MAX && os_now_monotonic_ns() >= deadline)
            return base_error_set(error, CN_ERR_BUSY, 0,
                                  "memory admissions kept the open waiting past busy_timeout_ms");
        _Atomic uint32_t never = 0;
        os_park(&never, 0, 1);
    }
}

static cn_status engine_registries(struct api_engine *engine)
{
    static_assert(sizeof(struct base_events) <= MEM_SLAB_BYTES);
    cn_status status = mem_slab_get(engine->mem, engine->account, &engine->events_slab);
    if (status == CN_ERR_NO_GRANT)
        status = mem_grant_grow(engine->mem, engine->account, 1)
                     ? mem_slab_get(engine->mem, engine->account, &engine->events_slab)
                     : CN_ERR_MEMORY_LIMIT;
    CN_TRY(status);
    engine->events = engine->events_slab.ptr;
    base_events_init(engine->events);
    CN_TRY(exec_funcs_open(&engine->funcs, engine->mem, engine->account));
    CN_TRY(opt_register());
    CN_TRY(alg_register(engine->funcs));
    CN_TRY(ld_register());
    CN_TRY(fts_register(engine->funcs));
    CN_TRY(api_grammar_register(engine->funcs));
    return vec_register(engine->funcs);
}

static cn_status engine_open(struct api_engine *engine, const char *path, uint64_t path_len,
                             const cn_open_options *options, struct cn_recovery_info *recovery,
                             struct base_error *error)
{
    uint64_t minimum = 2ull * mem_statements_max(engine->mem) * TMP_EXTENT_BYTES;
    if (options->temp_max_bytes && options->temp_max_bytes < minimum) {
        char message[96];
        snprintf(message, sizeof message, "temp_max_bytes below the minimum of %llu bytes",
                 (unsigned long long)minimum);
        return base_error_set(error, CN_ERR_ARGUMENT, 0, message);
    }
    void *scratch_mem = nullptr;
    CN_TRY(mem_chunk_alloc(&engine->chunk, ENGINE_PATH_MAX, 1, &scratch_mem));
    char *scratch = scratch_mem;
    engine->path_buffer = scratch;
    bool in_memory = path == nullptr, created = in_memory;
    engine->in_memory = in_memory;
    uint8_t db_id[16];
    struct engine_step step = {.error = error, .db_id = db_id};
    if (path_len >= ENGINE_PATH_MAX - 8 || options->temp_dir_len >= ENGINE_PATH_MAX - 8)
        return base_error_set(error, CN_ERR_ARGUMENT, 0, "a path is longer than 32,759 bytes");
    if (!in_memory) {
        memcpy(scratch, path, path_len);
        scratch[path_len] = '\0';
        CN_TRY(engine_file_open(engine, scratch, path, path_len, options->flags, &created, error));
        if (!engine->read_only) CN_TRY(os_file_lock_range(engine->file, 0, FMT_LOG_RUN_OFFSET));
        if (!created) {
            cn_status status = engine_run(engine, &step, ENGINE_PROBE);
            if ((options->flags & CN_OPEN_CREATE) && !step.restart &&
                (status == CN_OK || status == CN_ERR_CORRUPT_ROOT))
                return base_error_set(error, CN_ERR_FILE_EXISTS, 0, "the database file already exists");
            if (status == CN_ERR_CORRUPT_ROOT || (step.restart && engine->read_only))
                return base_error_set(error, CN_ERR_CORRUPT_ROOT, 0, "the file holds no root record of a database");
            CN_TRY(status);
            created = step.restart;
            if (!created) engine->creation_unverified = os_file_created_since_boot(engine->file);
        }
    }
    if (created) CN_TRY(os_random(db_id, sizeof db_id));
    memcpy(engine->db_id, db_id, sizeof db_id);

    engine->options.temp_dir = nullptr;
    if (options->temp_dir != nullptr) {
        if (!in_memory && options->temp_dir_len != 0) {
            void *copy = nullptr;
            CN_TRY(mem_chunk_alloc(&engine->chunk, (uint32_t)options->temp_dir_len, 1, &copy));
            engine->options.temp_dir = memcpy(copy, options->temp_dir, options->temp_dir_len);
        }
        memcpy(scratch, options->temp_dir, options->temp_dir_len);
        scratch[options->temp_dir_len] = '\0';
    } else if (in_memory) {
        CN_TRY(os_temp_root(scratch, ENGINE_PATH_MAX));
    } else {
        engine_dir_of(scratch, path, path_len);
    }
    CN_TRY(engine_temp_open(engine, scratch, db_id, options->temp_max_bytes, in_memory, scratch, error));

    uint32_t seed = base_le32(db_id);
    struct mem_stats stats;
    mem_stats_read(engine->mem, &stats);
    struct ckpt_deps deps = {.mem = engine->mem,
                             .sch = engine->sch,
                             .buf = engine->pool,
                             .file = engine->file,
                             .temp = engine->temp,
                             .arena_bytes = stats.arena_bytes,
                             .max_file_bytes = options->max_file_bytes,
                             .claim_slots = API_CLAIM_SLOTS,
                             .cat_entries = api_cat_entries((uint32_t)(stats.arena_bytes / MEM_SLAB_BYTES)),
                             .accept_log_loss_block = (options->flags & CN_OPEN_ACCEPT_LOG_LOSS)
                                                          ? options->accept_log_loss_block
                                                          : LOG_SCAN_ACCEPT_NONE};
    deps.temp_shares_file = in_memory;
    step.deps = &deps;
    CN_TRY(engine_attach(engine, seed, error));
    deps.db_slot = engine->slot;
    if (created) {
        struct ckpt_create_opts create = {.log_bytes = options->log_bytes != 0 ? options->log_bytes : ENGINE_LOG_BYTES,
                                          .wall_ns = os_now_wall_ns()};
        memcpy(create.db_id, db_id, sizeof db_id);
        if (step.restart) CN_TRY(os_file_resize(engine->file, 0));
        step.create = &create;
        CN_TRY(engine_run(engine, &step, ENGINE_CREATE));
        if (!in_memory) {
            // The new name is durable before the first commit is acknowledged.
            bool verified = false;
            memcpy(scratch, path, path_len);
            scratch[path_len] = '\0';
            CN_TRY(os_file_create_durable(engine->file, scratch, &verified));
            engine->creation_unverified = !verified;
            if (!verified && !(options->flags & CN_OPEN_ALLOW_UNVERIFIED_FS))
                return base_error_set(error, CN_ERR_FS_UNVERIFIED, 0,
                                      "durable file creation is unverified on this file system and OS build");
        }
        // Recovery starts from a slot with no frame left from the creation.
        CN_TRY(engine_run(engine, &step, ENGINE_DISCARD));
        CN_TRY(engine_attach(engine, seed, error));
        deps.db_slot = engine->slot;
    }
    step.recovery = recovery;
    step.open_flags = options->flags & (CKPT_OPEN_READ_ONLY | CKPT_OPEN_ACCEPT_LOG_LOSS | CKPT_OPEN_IMAGE_ONLY |
                                        CKPT_OPEN_REQUIRE_SERIALIZABLE);
    CN_TRY(engine_run(engine, &step, ENGINE_RECOVER));
    CN_TRY(store_start(ckpt_store(engine->ckpt)));
    CN_TRY(engine_registries(engine));
    ckpt_set_events(engine->ckpt, engine->events);
    engine->alg = (struct alg_env){.mgr = ckpt_txn_mgr(engine->ckpt),
                                   .ckpt = engine->ckpt,
                                   .sch = engine->sch,
                                   .runtime = engine->mem,
                                   .temp = engine->temp,
                                   .pool = engine->pool};
    CN_TRY(job_table_open(&engine->alg));
    engine->jobs_open = true;
    CN_TRY(maint_open(engine));
    if (engine->read_only) return CN_OK;
    return engine_run(engine, &step, ENGINE_JOBS);
}

/* The maintenance task: one at a time per database. */
enum maint_phase : uint8_t { MAINT_ADMIT, MAINT_DRAIN, MAINT_TRIM, MAINT_PURGE, MAINT_END };
struct engine_maint {
    struct api_engine *engine;
    struct sch_owner *owner;
    struct sch_task *task;
    _Atomic uint32_t cancel;
    _Atomic uint32_t busy;
    _Atomic uint32_t wanted; /* a commit found the task running since it last read the delta */
    struct mem_admission queue;
    mem_account account;
    struct run_ctx ctx;
    struct base_error error;
    struct store_maint steps;
    struct ckpt_release release;
    uint32_t space_ticket;    /* the checkpoint this task's frees asked for, 0 for none */
    _Atomic uint64_t started; /* tasks that drain */
    uint8_t phase;
    bool admitted;
    bool drain;
};

/* Sets up a run of the task for the caller that turned busy from 0 to 1. */
static void maint_start(struct engine_maint *maint, bool drain)
{
    struct api_engine *engine = maint->engine;
    // A commit from here on is drained by this run, or seen at its end.
    atomic_store_explicit(&maint->wanted, 0, memory_order_relaxed);
    memset(&maint->steps, 0, sizeof maint->steps);
    memset(&maint->queue, 0, sizeof maint->queue);
    memset(&maint->release, 0, sizeof maint->release);
    maint->space_ticket = 0;
    maint->phase = MAINT_ADMIT;
    maint->admitted = false;
    maint->drain = drain;
    maint->ctx = (struct run_ctx){.runtime = engine->mem,
                                  .temp = engine->temp,
                                  .pool = engine->pool,
                                  .cancel = &maint->cancel,
                                  .error = &maint->error};
    if (drain) atomic_fetch_add_explicit(&maint->started, 1, memory_order_relaxed);
}

static enum sch_turn_result maint_turn(void *state, struct sch_wait_desc *wait, cn_status *status)
{
    struct engine_maint *maint = state;
    struct api_engine *engine = maint->engine;
    struct store *store = ckpt_store(engine->ckpt);
    cn_status step = CN_ERR_CANCELLED;
    *status = CN_OK;
    if (atomic_load_explicit(&maint->cancel, memory_order_acquire) == 0) {
        uint64_t bytes = 0, cap = 0;
        if (maint->phase == MAINT_ADMIT) {
            step = mem_admit(engine->mem, MEM_BACKGROUND_MIN_SLABS, MEM_BACKGROUND_MIN_SLABS, MEM_ADMIT_BACKGROUND,
                             &maint->queue, &maint->account);
            // Does not wait for memory: the next commit asks again.
            if (step == CN_WAIT) mem_admit_cancel(engine->mem, &maint->queue);
            if (step == CN_WAIT) step = CN_ERR_BUSY;
            if (step == CN_OK) {
                maint->admitted = true;
                maint->ctx.account = maint->account;
                // Every release pass is followed by a purge, a draining task's by the one after its trim.
                maint->phase = maint->drain ? MAINT_DRAIN : MAINT_PURGE;
            }
        } else if (maint->release.open || ckpt_release_due(engine->ckpt)) {
            // Runs between drain steps, so each drain writes into the pages the ones before it freed.
            step = ckpt_release_step(engine->ckpt, &maint->ctx, &maint->release, wait);
            // A failed pass releases again after the next checkpoint. The drain goes on.
            if (step != CN_WAIT) step = CN_OK;
        } else if (maint->space_ticket != 0) {
            // The release above then gives back the freed pages before the next writes need them. A drain that ran on
            // would grow the file whenever it outpaced the checkpoint.
            cn_status ended = CN_OK;
            step = ckpt_wait(engine->ckpt, maint->space_ticket, wait, &ended);
            if (step != CN_WAIT) {
                maint->space_ticket = 0;
                step = CN_OK;
            }
        } else if (maint->phase == MAINT_END) {
            bool committed = atomic_exchange_explicit(&maint->wanted, 0, memory_order_acq_rel) != 0;
            store_delta_size(store, &bytes, &cap);
            step = CN_EOF;
            // A commit that found this task releasing, or past its drain, started no drain.
            if ((committed || !maint->drain) && bytes > cap) {
                maint->drain = true;
                maint->phase = MAINT_DRAIN;
                atomic_fetch_add_explicit(&maint->started, 1, memory_order_relaxed);
                step = CN_OK;
            }
        } else if (maint->phase == MAINT_DRAIN) {
            step = store_drain_step(store, &maint->ctx, &maint->steps, wait);
        } else if (maint->phase == MAINT_TRIM) {
            step = store_trim_step(store, &maint->ctx, &maint->steps, wait);
        } else {
            step = store_purge_step(store, &maint->ctx, &maint->steps, wait);
        }
        if (maint->phase >= MAINT_DRAIN && maint->phase < MAINT_END)
            ckpt_space_check(engine->ckpt, false, &maint->space_ticket);
    }
    if (step == CN_WAIT) return SCH_WAIT;
    if (step == CN_OK) return SCH_AGAIN;
    if (step == CN_EOF && maint->phase < MAINT_END) {
        // Otherwise the next statement's writes would grow the file by the pages the trim and purge freed.
        if (++maint->phase == MAINT_END) ckpt_space_check(engine->ckpt, maint->drain, &maint->space_ticket);
        return SCH_AGAIN;
    }
    // Done, cancelled or failed: a failed step left the delta as it was, and the next commit starts another task.
    store_maint_drop(&maint->steps);
    if (maint->admitted) mem_account_close(engine->mem, maint->account);
    // A commit between the delta's last read and this store found the task busy and started none. Sequentially
    // consistent with the commit's store of wanted and its exchange of busy, so one of the two sees the other.
    atomic_store_explicit(&maint->busy, 0, memory_order_seq_cst);
    uint32_t idle = 0;
    if (atomic_load_explicit(&maint->cancel, memory_order_acquire) != 0 ||
        atomic_load_explicit(&maint->wanted, memory_order_seq_cst) == 0 ||
        !atomic_compare_exchange_strong_explicit(&maint->busy, &idle, 1, memory_order_acq_rel, memory_order_relaxed))
        return SCH_DONE;
    uint64_t bytes = 0, cap = 0;
    store_delta_size(store, &bytes, &cap);
    maint_start(maint, bytes > cap);
    return SCH_AGAIN;
}

void api_engine_maintain(struct api_engine *engine)
{
    struct engine_maint *maint = engine->maint;
    uint64_t bytes = 0, cap = 0;
    uint32_t idle = 0;
    if (maint == nullptr || engine->read_only) return;
    store_delta_size(ckpt_store(engine->ckpt), &bytes, &cap);
    bool drain = bytes > cap;
    if (!drain && !ckpt_release_due(engine->ckpt)) return;
    atomic_store_explicit(&maint->wanted, 1, memory_order_seq_cst);
    if (!atomic_compare_exchange_strong_explicit(&maint->busy, &idle, 1, memory_order_seq_cst, memory_order_seq_cst))
        return;
    maint_start(maint, drain);
    if (sch_task_spawn(engine->sch, maint->owner, SCH_CLASS_TREE_MAINTENANCE, maint_turn, maint, &maint->task) != CN_OK)
        atomic_store_explicit(&maint->busy, 0, memory_order_release);
}

cn_status api_engine_begin(struct api_engine *engine, uint32_t flags, const _Atomic uint32_t *cancel, struct txn **out)
{
    cn_status status = txn_begin(ckpt_txn_mgr(engine->ckpt), flags, cancel, engine->busy_timeout_ms, out);
    if (status == CN_ERR_DISK_FULL) api_engine_maintain(engine);
    return status;
}

void api_engine_pages(struct api_engine *engine, uint64_t *file_pages, uint64_t *free_pages)
{
    struct sm *map = txn_mgr_env(ckpt_txn_mgr(engine->ckpt))->sm;
    *file_pages = sm_file_pages(map);
    *free_pages = sm_free_pages(map);
}

struct sch_owner *api_engine_owner(struct api_engine *engine)
{
    return engine->maint->owner;
}

bool api_engine_maint_busy(struct api_engine *engine)
{
    return engine->maint != nullptr && atomic_load_explicit(&engine->maint->busy, memory_order_acquire) != 0;
}

void api_engine_delta(struct api_engine *engine, uint64_t *bytes, uint64_t *cap, uint64_t *tasks)
{
    store_delta_size(ckpt_store(engine->ckpt), bytes, cap);
    *tasks = engine->maint == nullptr ? 0 : atomic_load_explicit(&engine->maint->started, memory_order_relaxed);
}

static cn_status maint_open(struct api_engine *engine)
{
    void *object = nullptr;
    CN_TRY(mem_chunk_alloc(&engine->chunk, sizeof(struct engine_maint), 16, &object));
    struct engine_maint *maint = object;
    memset(maint, 0, sizeof *maint);
    maint->engine = engine;
    CN_TRY(sch_owner_open(engine->sch, SCH_TICKETS_DEFAULT, &maint->cancel, &maint->owner));
    engine->maint = maint;
    return CN_OK;
}

/* Cancels the task and waits for its last turn. */
static void maint_close(struct api_engine *engine)
{
    struct engine_maint *maint = engine->maint;
    if (maint == nullptr) return;
    engine->maint = nullptr;
    atomic_store_explicit(&maint->cancel, 1, memory_order_release);
    sch_wake(engine->sch, &maint->cancel);
    sch_owner_close(engine->sch, maint->owner);
}

cn_status api_engine_open(struct mem_runtime *mem, struct sch *sch, buf_pool *pool, const char *path, uint64_t path_len,
                          const cn_open_options *options, struct api_engine **out, struct cn_recovery_info *recovery,
                          struct base_error *error)
{
    *out = nullptr;
    mem_account account = 0;
    cn_status status = buf_account_open(pool, ENGINE_ACCOUNT_MIN, API_ENGINE_ACCOUNT_WANT, &account);
    // An admission that waits holds the open back like any shortage: cn_open retries while another database is open.
    if (status != CN_OK)
        return base_error_set(error, status == CN_ERR_NO_GRANT ? CN_ERR_MEMORY_LIMIT : status, 0,
                              "no memory left for another open database");
    mem_chunk chunk = {0};
    void *object = nullptr;
    status = mem_chunk_init(mem, account, &chunk);
    if (status == CN_OK) status = mem_chunk_alloc(&chunk, sizeof(struct api_engine), 8, &object);
    if (status != CN_OK) {
        if (chunk.first != nullptr) mem_chunk_deinit(&chunk);
        mem_account_close(mem, account);
        return base_error_set(error, status, 0, "no memory left for another open database");
    }
    struct api_engine *engine = object;
    *engine = (struct api_engine){.mem = mem,
                                  .sch = sch,
                                  .pool = pool,
                                  .account = account,
                                  .chunk = chunk,
                                  .threads = options->threads,
                                  .busy_timeout_ms = options->busy_timeout_ms,
                                  .options = *options,
                                  .read_only = (options->flags & CN_OPEN_READ_ONLY) != 0};
    api_templates_open(engine);
    api_hosts_open(engine);
    void *grants = nullptr;
    io_fs_init(&engine->fs, options->file_access, nullptr);
    io_fs_init(&engine->no_fs, IO_FS_RESTRICTED, nullptr);
    status = mem_chunk_alloc(&engine->chunk, IO_GRANTS_MAX * sizeof(struct io_grant), 8, &grants);
    engine->fs.grants = grants;
    if (status == CN_OK) status = engine_open(engine, path, path_len, options, recovery, error);
    if (status == CN_OK) status = os_file_identity(engine->file, &engine->fs.db_id);
    if (status == CN_OK) {
        buf_file_identify(engine->pool, engine->slot, &engine->fs.db_id);
        // A probe that found no file left its refusal in the error.
        base_error_set(error, CN_OK, 0, nullptr);
        if (engine->made_dir != nullptr) os_dir_close(engine->made_dir);
        engine->made_dir = nullptr;
        *out = engine;
        return CN_OK;
    }
    // A shortage that no layer below put into words comes from the limit: the grant statuses never reach the host.
    if (status == CN_ERR_NO_GRANT || status == CN_ERR_NO_FRAME)
        status = base_error_set(error, CN_ERR_MEMORY_LIMIT, 0, "memory_limit leaves no room to open this database");
    if (error->code != status) {
        char other[64];
        snprintf(other, sizeof other, "the database could not be opened (error %u)", (unsigned)status);
        const char *message = other;
        if (status == CN_ERR_SECTOR_SIZE) message = "the disk's logical sector is larger than 4,096 bytes";
        if (status == CN_ERR_CORRUPT_PAGE) message = "a database page is corrupt";
        if (status == CN_ERR_CORRUPT_LOG) message = "the database log is corrupt";
        if (status == CN_ERR_FORMAT_VERSION) message = "unsupported database format version";
        base_error_set(error, status, 0, message);
    }
    error->phase = CN_PHASE_OPEN;
    os_dir *made_dir = engine->made_dir;
    api_engine_close(engine);
    if (made_dir != nullptr) {
        // The file this open created holds no database, so its name is removed and the next open creates it again.
        char name[OS_DIR_NAME_BYTES];
        uint64_t at = path_len;
        while (at > 0 && !os_path_sep(path[at - 1])) at--;
        if (path_len - at < sizeof name) {
            memcpy(name, path + at, path_len - at);
            name[path_len - at] = '\0';
            (void)os_dir_remove(made_dir, name);
        }
        os_dir_close(made_dir);
    }
    return status;
}

void api_engine_close(struct api_engine *engine)
{
    struct engine_step step = {0};
    if (engine->jobs_open) job_table_close(&engine->alg);
    maint_close(engine);
    exec_adj_cache_close(&engine->adjacency);
    if (engine->ckpt != nullptr) {
        // The file closes whatever the last checkpoint did. The status of a halt was already given to its statements.
        if (!engine->read_only) (void)ckpt_close_clean(engine->ckpt);
        ckpt_close(engine->ckpt);
    }
    if (engine->funcs != nullptr) exec_funcs_close(engine->funcs);
    api_hosts_close(engine);
    if (engine->events != nullptr) mem_slab_put(engine->mem, engine->account, engine->events_slab);
    if (engine->attached) (void)engine_run(engine, &step, ENGINE_DISCARD);
    if (engine->file != nullptr) os_file_close(engine->file);
    io_fs_deinit(&engine->fs);
    io_fs_deinit(&engine->no_fs);
    api_templates_close(engine);
    if (engine->temp != nullptr) (void)engine_run(engine, &step, ENGINE_TEMP_CLOSE);
    if (engine->temp_file != nullptr) os_file_close(engine->temp_file);
    if (engine->temp_owner != nullptr) {
        os_file_close(engine->temp_owner);
        (void)os_dir_remove(engine->temp_dir, "owner");
    }
    if (engine->temp_dir != nullptr) {
        os_dir_close(engine->temp_dir);
        (void)os_dir_remove(engine->temp_parent, engine->temp_name);
    }
    if (engine->temp_parent != nullptr) os_dir_close(engine->temp_parent);
    mem_runtime *mem = engine->mem;
    mem_account account = engine->account;
    mem_chunk chunk = engine->chunk;
    mem_chunk_deinit(&chunk);
    mem_account_close(mem, account);
}

void api_engine_health(struct api_engine *engine, struct cn_db_health *out)
{
    out->halted = ckpt_halt_check(engine->ckpt);
    out->corruption_page = ckpt_corruption_page(engine->ckpt);
    out->check_state = CN_HEALTH_CHECK_NONE;
}
