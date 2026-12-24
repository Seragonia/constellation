/* The fixture of the ckpt tests on os_sim: one worker, a pool, and the database file attached under its seed. */
#ifndef CN_CK_TEST_H
#define CN_CK_TEST_H

#include "buf_test.h"
#include "ckpt_internal.h"
#include "log_test.h"
#include "os_sim.h"
#include "store_internal.h"

enum : uint64_t { CK_LIMIT = 64ull << 20, CK_LOG_BYTES = 1ull << 20 };
enum : uint32_t { CK_CLAIM_SLOTS = 4, CK_CAT_ENTRIES = 1024 };

struct ck_test {
    struct buf_test base;
    char path[CN_TEST_PATH];
    os_file *file;
    uint8_t slot;
    bool attached;
    struct ckpt_deps deps;
    struct ckpt *ckp;
    struct base_error err;
    struct cn_recovery_info info;
    uint32_t flags;
    cn_status status;
    uint64_t log_bytes; /* 0: CK_LOG_BYTES */
    mem_account temp_account;
    os_file *temp_file;
    struct tmp_space *temp;
};

static struct ck_test ck_test;
cn_status rl_load(struct ck_test *tst, uint64_t first, uint64_t n);
cn_status rl_put(struct ck_test *tst, uint64_t first, uint64_t n, struct txn **out);
bool rl_check_rows(struct ck_test *tst, uint64_t n);
static const uint8_t ck_db_id[16] = {0x31, 0x32, 0x33, 0x34, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};

static inline uint64_t ck_fixed_bytes(uint32_t, uint32_t n_workers, uint32_t, void *)
{
    return (2ull << 20) + (2ull * n_workers + 5) * MEM_SLAB_BYTES + ckpt_fixed_bytes(CK_LIMIT) +
           txn_fixed_bytes(CK_LIMIT, 1024) + store_fixed_bytes(CK_CLAIM_SLOTS, CK_CAT_ENTRIES) + 32ull * MEM_SLAB_BYTES;
}

static inline bool ck_start_n(struct ck_test *tst, uint64_t seed, const char *path, uint32_t n_workers)
{
    struct base_error error;
    const struct mem_terms terms = {.fixed_bytes = ck_fixed_bytes};
    os_sim_reset(seed);
    setvbuf(stdout, nullptr, _IONBF, 0);
    *tst = (struct ck_test){0};
    snprintf(tst->path, CN_TEST_PATH, "%s", path);
    void *scratch = nullptr;
    if (os_mem_reserve(MEM_SLAB_BYTES, &scratch) != CN_OK) return false;
    tst->base.scratch = scratch;
    return os_mem_commit(scratch, MEM_SLAB_BYTES) == CN_OK &&
           mem_runtime_init(CK_LIMIT, n_workers, MEM_SCOPE_ENGINE, &terms, &tst->base.runtime, &error) == CN_OK &&
           sch_runtime_start(tst->base.runtime, n_workers, &tst->base.sch) == CN_OK &&
           buf_pool_init(tst->base.runtime,
                         &(struct buf_config){.sch = tst->base.sch, .page_size = FMT_PAGE_SIZE, .n_workers = n_workers},
                         &tst->base.pool) == CN_OK &&
           mem_account_open(tst->base.runtime, 8, 8, &tst->temp_account) == CN_OK &&
           os_file_open("C:\\ck.tmp", OS_READ | OS_WRITE | OS_TEMP | OS_DIRECT, &tst->temp_file, nullptr) == CN_OK &&
           tmp_space_open(tst->base.runtime, tst->temp_account, tst->base.sch, tst->base.pool, tst->temp_file, 0,
                          &tst->temp) == CN_OK;
}

static inline bool ck_start(struct ck_test *tst, uint64_t seed, const char *path)
{
    return ck_start_n(tst, seed, path, 1);
}

/* Opens the file (new when create) and attaches it under the database's seed. */
static inline cn_status ck_attach(struct ck_test *tst, bool create)
{
    uint32_t flags = OS_READ | OS_WRITE | OS_DIRECT | (create ? OS_CREATE_NEW : 0u);
    CN_TRY(os_file_open(tst->path, flags, &tst->file, nullptr));
    uint32_t seed =
        (uint32_t)ck_db_id[0] | (uint32_t)ck_db_id[1] << 8 | (uint32_t)ck_db_id[2] << 16 | (uint32_t)ck_db_id[3] << 24;
    CN_TRY(buf_file_attach(tst->base.pool, tst->file, false, seed, &tst->slot));
    tst->attached = true;
    tst->deps = (struct ckpt_deps){.mem = tst->base.runtime,
                                   .sch = tst->base.sch,
                                   .buf = tst->base.pool,
                                   .db_slot = tst->slot,
                                   .file = tst->file,
                                   .temp = tst->temp,
                                   .arena_bytes = CK_LIMIT,
                                   .claim_slots = CK_CLAIM_SLOTS,
                                   .cat_entries = CK_CAT_ENTRIES,
                                   .accept_log_loss_block = LOG_SCAN_ACCEPT_NONE};
    return CN_OK;
}

static inline void create_body(void *arg, uint32_t, int *failed)
{
    struct ck_test *tst = arg;
    const struct ckpt_create_opts opts = {.log_bytes = tst->log_bytes != 0 ? tst->log_bytes : CK_LOG_BYTES,
                                          .wall_ns = 1};
    struct ckpt_create_opts opt_copy = opts;
    memcpy(opt_copy.db_id, ck_db_id, sizeof opt_copy.db_id);
    tst->status = ckpt_create(&tst->deps, &opt_copy, &tst->err);
    CN_CHECK(tst->status == CN_OK || tst->status == CN_ERR_UNSUPPORTED_DEVICE || tst->status == CN_ERR_SECTOR_SIZE);
}

static inline void recover_body(void *arg, uint32_t, int *)
{
    struct ck_test *tst = arg;
    tst->err = (struct base_error){0};
    tst->status = ckpt_recover(&tst->deps, tst->flags, &tst->info, &tst->ckp, &tst->err);
}

static inline void detach_body(void *arg, uint32_t, int *)
{
    struct ck_test *tst = arg;
    if (tst->attached) buf_discard_file(tst->base.pool, tst->slot);
    tst->attached = false;
}

/* Closes the database without a checkpoint, as a crash leaves it, and closes the file. The close ends ckpt's tasks, so
 * it runs on the host thread. */
static inline void ck_detach(struct ck_test *tst)
{
    if (tst->ckp != nullptr) ckpt_close(tst->ckp);
    tst->ckp = nullptr;
    (void)buf_test_run(&tst->base, 1, detach_body, tst);
    if (tst->file != nullptr) os_file_close(tst->file);
    tst->file = nullptr;
}

/* Worker: closing the space may wait for the pool's writes of its pages. */
static inline void temp_close_body(void *arg, uint32_t, int *)
{
    struct ck_test *tst = arg;
    tmp_space_close(tst->temp);
    tst->temp = nullptr;
}

static inline void ck_stop(struct ck_test *tst)
{
    ck_detach(tst);
    if (tst->temp != nullptr) (void)buf_test_run(&tst->base, 1, temp_close_body, tst);
    if (tst->temp_file != nullptr) os_file_close(tst->temp_file);
    tst->temp_file = nullptr;
    if (tst->temp_account != 0) mem_account_close(tst->base.runtime, tst->temp_account);
    tst->temp_account = 0;
    buf_test_stop(&tst->base);
}

/* After a simulated crash the temp file's handle is dead, so the space starts again on a new file. */
static inline bool ck_temp_reopen(struct ck_test *tst)
{
    ck_detach(tst);
    if (tst->temp != nullptr && !buf_test_run(&tst->base, 1, temp_close_body, tst)) return false;
    os_file_close(tst->temp_file);
    tst->temp_file = nullptr;
    // The crash may keep the old temp file on disk, so the space starts on a file of another name.
    return os_file_open("C:\\ck_after.tmp", OS_READ | OS_WRITE | OS_TEMP | OS_DIRECT, &tst->temp_file, nullptr) ==
               CN_OK &&
           tmp_space_open(tst->base.runtime, tst->temp_account, tst->base.sch, tst->base.pool, tst->temp_file, 0,
                          &tst->temp) == CN_OK;
}

static inline bool ck_create(struct ck_test *tst)
{
    return ck_attach(tst, true) == CN_OK && buf_test_run(&tst->base, 1, create_body, tst) && tst->status == CN_OK;
}

static inline cn_status ck_recover(struct ck_test *tst, uint32_t flags)
{
    ck_detach(tst);
    CN_TRY(ck_attach(tst, false));
    tst->flags = flags;
    if (!buf_test_run(&tst->base, 1, recover_body, tst)) return CN_ERR_INTERNAL;
    if (tst->status == CN_OK) CN_TRY(store_start(ckpt_store(tst->ckp)));
    return tst->status;
}

/* Worker: one slot transfer through the test's scratch slab. */
static inline cn_status ck_slot(struct ck_test *tst, uint8_t slot, uint8_t dir)
{
    uint32_t len = 0;
    CN_TRY(ckpt_slot_bytes(tst->file, &len));
    os_io req = {.file = tst->file,
                 .offset = slot == 0 ? FMT_SLOT_A_OFFSET : FMT_SLOT_B_OFFSET,
                 .buf = tst->base.scratch,
                 .len = len,
                 .op = dir};
    os_io *one = &req;
    CN_TRY(os_io_submit(&one, 1));
    sch_wait_io(tst->base.sch, &req);
    return req.status;
}

struct slot_edit {
    struct ck_test *tst;
    uint8_t slot;
    uint8_t
        how; /* 0 zero it, 1 a newer format_major, 2 an unknown feature_ro_compat bit; both with a valid prologue CRC */
};

static inline void slot_edit_body(void *arg, uint32_t, int *failed)
{
    struct slot_edit *edit = arg;
    uint8_t *bytes = edit->tst->base.scratch;
    CN_CHECK(ck_slot(edit->tst, edit->slot, OS_IO_READ) == CN_OK);
    if (edit->how == 0) {
        memset(bytes, 0, MEM_SLAB_BYTES);
    } else {
        bytes[edit->how == 1 ? 8 : 40] = 1;
        uint32_t crc = base_crc32c(0, bytes, 60);
        for (uint32_t i = 0; i < 4; i++) bytes[60 + i] = (uint8_t)(crc >> (8 * i));
    }
    CN_CHECK(ck_slot(edit->tst, edit->slot, OS_IO_WRITE) == CN_OK);
    CN_CHECK(os_file_sync(edit->tst->file) == CN_OK);
}

static inline void ck_slot_edit(struct ck_test *tst, uint8_t slot, uint8_t how)
{
    struct slot_edit edit = {tst, slot, how};
    bool ran = buf_test_run(&tst->base, 1, slot_edit_body, &edit);
    CN_ASSERT(ran);
}

static inline uint64_t ck_writes(void)
{
    return os_sim_calls(OS_SIM_CALL_WRITE) + os_sim_calls(OS_SIM_CALL_SYNC) + os_sim_calls(OS_SIM_CALL_RESIZE);
}

static uint8_t ck_value[70000];

struct ck_put {
    struct txn *txn;
    uint64_t n;
    uint32_t value_len;
    cn_status status;
};

/* Worker: one statement that logs a PUT of key n. */
static inline void put_body(void *arg, uint32_t, int *)
{
    struct ck_put *put = arg;
    uint32_t stmt = 0;
    memset(ck_value, (int)(put->n + 1), put->value_len);
    ck_value[0] = FMT_TAG_BYTES;
    put->status = txn_stmt_begin(put->txn, true, &stmt);
    if (put->status == CN_OK) {
        uint8_t key[16];
        put->status = txn_redo_append(put->txn, FMT_REC_PUT, log_test_key(key, put->n, 10),
                                      (cn_slice){ck_value, put->value_len}, false, 0);
    }
    put->status = txn_stmt_end(put->txn, put->status);
}

/* Host thread: a read-write transaction whose one statement logs a PUT of key n with value_len bytes. */
static inline struct txn *ck_txn_put(struct ck_test *tst, uint64_t n, uint32_t value_len)
{
    struct ck_put put = {.n = n, .value_len = value_len};
    if (txn_begin(ckpt_txn_mgr(tst->ckp), 0, nullptr, 0, &put.txn) != CN_OK) return nullptr;
    if (!buf_test_run(&tst->base, 1, put_body, &put) || put.status != CN_OK) {
        txn_rollback(put.txn);
        return nullptr;
    }
    return put.txn;
}

/* Host thread: ck_txn_put with puts statements of value_len bytes each. */
static inline struct txn *ck_txn_big(struct ck_test *tst, uint64_t n, uint32_t puts, uint32_t value_len)
{
    struct txn *txn = ck_txn_put(tst, n, value_len);
    for (uint32_t put = 1; txn != nullptr && put < puts; put++) {
        struct ck_put more = {.txn = txn, .n = n + 100ull * put, .value_len = value_len};
        if (!buf_test_run(&tst->base, 1, put_body, &more) || more.status != CN_OK) return nullptr;
    }
    return txn;
}

struct ck_store {
    struct ck_test *tst;
    struct txn *txn;
    uint64_t first;
    uint64_t n;
    uint32_t value_len;
    cn_status status;
};

/* Worker: one statement to store property values of nodes first.. of graph 1 dirties tree pages. A value past the
 * inline limit is stored as a large one. */
static inline void store_body(void *arg, uint32_t, int *)
{
    struct ck_store *job = arg;
    struct ck_test *tst = job->tst;
    struct base_error error = {0};
    mem_account account = 0;
    uint32_t stmt = 0;
    job->status = mem_account_open(tst->base.runtime, 2, 8, &account);
    if (job->status != CN_OK) return;
    struct run_ctx ctx = {
        .runtime = tst->base.runtime, .account = account, .temp = tst->temp, .pool = tst->base.pool, .error = &error};
    job->status = txn_stmt_begin(job->txn, true, &stmt);
    if (job->status == CN_OK) job->status = store_stmt_open(job->txn, &ctx);
    memset(ck_value, 0x61, job->value_len);
    val_ref value = {.tag = FMT_TAG_STRING, .u.s = {ck_value, job->value_len}};
    struct val_builder builder = {0};
    const bool large = job->value_len > FMT_INLINE_VALUE_MAX;
    if (large && job->status == CN_OK) {
        job->status = val_builder_init(&builder, &ctx, FMT_TAG_STRING);
        if (job->status == CN_OK) job->status = val_builder_append(&builder, (cn_slice){ck_value, job->value_len});
        if (job->status == CN_OK) job->status = val_builder_finish(&builder, &value);
    }
    for (uint64_t i = 0; i < job->n && job->status == CN_OK; i++) {
        struct store_key key = {0};
        store_key_ids(&key, FMT_KS_NPROP, (const uint64_t[]){1, 5, job->first + i}, 3);
        struct store_wstate wst = {0};
        struct sch_wait_desc wait = {0};
        job->status = store_put(job->txn, &wst, &wait, store_key_slice(&key), &value);
    }
    if (value.tag == FMT_TAG_LOB_REF) lob_drop_temp(&ctx, (const lob_loc *)(const void *)value.u.raw);
    if (large) val_builder_close(&builder);
    job->status = txn_stmt_end(job->txn, job->status);
    mem_account_close(tst->base.runtime, account);
}

/* Host thread: a read-write transaction that stored n values of value_len bytes from node first. */
static inline struct txn *ck_txn_store(struct ck_test *tst, uint64_t first, uint64_t n, uint32_t value_len)
{
    struct ck_store job = {.tst = tst, .first = first, .n = n, .value_len = value_len};
    if (txn_begin(ckpt_txn_mgr(tst->ckp), 0, nullptr, 0, &job.txn) != CN_OK) return nullptr;
    if (!buf_test_run(&tst->base, 1, store_body, &job) || job.status != CN_OK) {
        txn_rollback(job.txn);
        return nullptr;
    }
    return job.txn;
}

struct ck_commit_run {
    struct ckpt *ckp;
    struct txn *txn;
    struct cn_commit_info *info;
};

static inline enum sch_turn_result commit_turn(void *state, struct sch_wait_desc *wait, cn_status *status)
{
    struct ck_commit_run *run = state;
    *status = ckpt_commit(run->ckp, run->txn, wait, run->info);
    return *status == CN_WAIT ? SCH_WAIT : SCH_DONE;
}

/* Host thread: commits txn in a statement task and ends it when it has committed. */
static inline cn_status ck_commit(struct ck_test *tst, struct txn *txn, struct cn_commit_info *info)
{
    struct ck_commit_run run = {.ckp = tst->ckp, .txn = txn, .info = info};
    struct sch_request request = {.turn = commit_turn, .state = &run};
    if (sch_owner_open(tst->base.sch, SCH_TICKETS_DEFAULT, nullptr, &request.owner) != CN_OK) return CN_ERR_INTERNAL;
    cn_status status = sch_request_run(tst->base.sch, &request, 0, nullptr, nullptr);
    sch_owner_close(tst->base.sch, request.owner);
    if (status == CN_OK) {
        txn_end(txn);
    } else if (status == CN_COMMIT_UNKNOWN) {
        txn_abandon(txn);
    } else {
        txn_rollback(txn);
    }
    return status;
}

/* Host thread: a checkpoint for reason, and its status. */
static inline cn_status ck_checkpoint(struct ck_test *tst, uint32_t reason)
{
    uint32_t ticket = 0;
    CN_TRY(ckpt_request(tst->ckp, reason, &ticket));
    for (;;) {
        uint32_t seen = atomic_load(&tst->ckp->ended);
        if (ckpt_reached(seen, ticket)) return tst->ckp->ended_status;
        os_park(&tst->ckp->ended, seen, 100);
    }
}

struct ck_outcome {
    struct ckpt *ckp;
    uint8_t token[32];
    uint32_t outcome;
    uint64_t csn;
    cn_status status;
};

static inline void outcome_body(void *arg, uint32_t, int *)
{
    struct ck_outcome *ask = arg;
    ask->status = ckpt_commit_outcome(ask->ckp, ask->token, &ask->outcome, &ask->csn);
}

static inline uint32_t ck_outcome(struct ck_test *tst, const uint8_t token[32], uint64_t *csn)
{
    struct ck_outcome ask = {.ckp = tst->ckp};
    memcpy(ask.token, token, 32);
    if (!buf_test_run(&tst->base, 1, outcome_body, &ask) || ask.status != CN_OK) return 0;
    if (csn != nullptr) *csn = ask.csn;
    return ask.outcome;
}

struct ck_many {
    struct ckpt *ckp;
    struct txn *txn;
    struct cn_commit_info info;
    cn_status status;
};

static inline enum sch_turn_result many_turn(void *state, struct sch_wait_desc *wait, cn_status *status)
{
    struct ck_many *one = state;
    one->status = ckpt_commit(one->ckp, one->txn, wait, &one->info);
    *status = CN_OK;
    return one->status == CN_WAIT ? SCH_WAIT : SCH_DONE;
}

/* Host thread: commits many[0..n) as concurrent tasks and ends each transaction by its status. With hold, the leader
 * waits until all n are queued, so they form one batch. */
static inline bool ck_commit_many(struct ck_test *tst, struct ck_many *many, uint32_t n, bool hold)
{
    struct ckpt *ckp = tst->ckp;
    struct sch_owner *owner = nullptr;
    if (sch_owner_open(tst->base.sch, SCH_TICKETS_DEFAULT, nullptr, &owner) != CN_OK) return false;
    if (hold) {
        os_mutex_lock(&ckp->queue_mutex);
        bool took = ckpt_lead_try(ckp);
        os_mutex_unlock(&ckp->queue_mutex);
        CN_ASSERT(took);
    }
    bool spawned = true;
    for (uint32_t i = 0; i < n && spawned; i++) {
        many[i].ckp = ckp;
        struct sch_task *task = nullptr;
        spawned = sch_task_spawn(tst->base.sch, owner, SCH_CLASS_STATEMENT, many_turn, &many[i], &task) == CN_OK;
    }
    for (uint32_t queued = 0; hold && spawned && queued < n;) {
        uint32_t seen = atomic_load(&ckp->queue_word);
        os_mutex_lock(&ckp->queue_mutex);
        queued = ckp->ring_count;
        os_mutex_unlock(&ckp->queue_mutex);
        if (queued < n) os_park(&ckp->queue_word, seen, 100);
    }
    if (hold) {
        os_mutex_lock(&ckp->queue_mutex);
        ckp->leading = false;
        os_mutex_unlock(&ckp->queue_mutex);
        ckpt_queue_kick(ckp);
    }
    sch_owner_close(tst->base.sch, owner);
    for (uint32_t i = 0; i < n; i++) {
        if (many[i].status == CN_OK) {
            txn_end(many[i].txn);
        } else if (many[i].status == CN_COMMIT_UNKNOWN) {
            txn_abandon(many[i].txn);
        } else {
            txn_rollback(many[i].txn);
        }
    }
    return spawned;
}

#endif
