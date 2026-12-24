/* Helpers for the log tests, on the real OS and on os_sim: a scheduler over a memory runtime, bodies run as worker
 * tasks, a database file that holds a log run, transactions written through a batch, and the scan that reads them
 * back. */
#ifndef CN_LOG_TEST_H
#define CN_LOG_TEST_H

#include "cn_test.h"
#include "log_internal.h"

enum : uint32_t { LOG_TEST_TASKS_MAX = 32, LOG_TEST_BLOCKS = 1024, LOG_TEST_SLABS = 4 };

struct log_test {
    mem_runtime *runtime;
    struct sch *sch;
    uint8_t *memory; /* slabs 0 and 1 the group buffers, 2 the scan block, 3 scratch */
    uint8_t *buffers[2];
    uint8_t *scan_block;
    uint8_t *scratch;
    os_file *file;
    char path[CN_TEST_PATH];
    struct fmt_root root;
    struct log log;
};

static inline uint64_t log_test_fixed_bytes(uint32_t, uint32_t n_workers, uint32_t, void *)
{
    return (2ull << 20) + (2ull * n_workers + 4) * MEM_SLAB_BYTES;
}

/* A root that names epoch log_epoch of a log run of log_blocks blocks, after commit ckpt_csn. */
static inline struct fmt_root log_test_root(uint64_t log_epoch, uint32_t log_blocks, uint64_t ckpt_csn)
{
    struct fmt_root root = {.log_epoch = log_epoch, .log_blocks = log_blocks, .ckpt_csn = ckpt_csn};
    static const uint8_t db_id[16] = {0x11, 0x22, 0x33, 0x44, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
    memcpy(root.prologue.db_id, db_id, sizeof(db_id));
    return root;
}

static inline cn_status log_test_start(struct log_test *test, uint32_t n_workers)
{
    struct base_error error;
    const struct mem_terms terms = {.fixed_bytes = log_test_fixed_bytes};
    *test = (struct log_test){0};
    void *memory = nullptr;
    CN_TRY(os_mem_reserve((uint64_t)LOG_TEST_SLABS * MEM_SLAB_BYTES, &memory));
    test->memory = memory;
    CN_TRY(os_mem_commit(memory, (uint64_t)LOG_TEST_SLABS * MEM_SLAB_BYTES));
    test->buffers[0] = test->memory;
    test->buffers[1] = test->memory + MEM_SLAB_BYTES;
    test->scan_block = test->memory + (size_t)2 * MEM_SLAB_BYTES;
    test->scratch = test->memory + (size_t)3 * MEM_SLAB_BYTES;
    CN_TRY(mem_runtime_init(64ull << 20, n_workers, MEM_SCOPE_ENGINE, &terms, &test->runtime, &error));
    return sch_runtime_start(test->runtime, n_workers, &test->sch);
}

static inline void log_test_stop(struct log_test *test)
{
    if (test->sch != nullptr) sch_runtime_stop(test->sch);
    if (test->runtime != nullptr) mem_runtime_deinit(test->runtime);
    if (test->memory != nullptr) os_mem_release(test->memory, (uint64_t)LOG_TEST_SLABS * MEM_SLAB_BYTES);
}

/* A new database file whose size covers the root's log run. The log is opened on it. */
static inline cn_status log_test_create(struct log_test *test, const char *name, struct fmt_root root)
{
#ifdef LOG_TEST_SIM
    // A name that carries its volume ("D:\\x") lands there.
    snprintf(test->path, CN_TEST_PATH, "%s%s.db", strchr(name, ':') != nullptr ? "" : "C:\\", name);
#else
    char cwd[CN_TEST_PATH];
    cn_test_cwd(cwd, sizeof cwd);
    snprintf(test->path, CN_TEST_PATH, "%s/log_%s_%lu.db", cwd, name, cn_test_pid());
    cn_test_remove(test->path);
#endif
    test->root = root;
    CN_TRY(os_file_open(test->path, OS_READ | OS_WRITE | OS_CREATE_NEW | OS_DIRECT, &test->file, nullptr));
    CN_TRY(os_file_resize(test->file, log_block_offset(root.log_blocks)));
    log_open(&test->log, test->sch, test->file, &test->root, test->buffers);
    return CN_OK;
}

/* Closes the file and opens it again, as after a crash or a restart of the process. */
static inline cn_status log_test_reopen(struct log_test *test)
{
    if (test->file != nullptr) os_file_close(test->file);
    test->file = nullptr;
    CN_TRY(os_file_open(test->path, OS_READ | OS_WRITE | OS_DIRECT, &test->file, nullptr));
    log_open(&test->log, test->sch, test->file, &test->root, test->buffers);
    return CN_OK;
}

static inline void log_test_close(struct log_test *test)
{
    if (test->file != nullptr) os_file_close(test->file);
    test->file = nullptr;
#ifndef LOG_TEST_SIM
    cn_test_remove(test->path);
#endif
}

typedef void log_test_body(void *arg, uint32_t index, int *failed);

struct log_test_call {
    log_test_body *body;
    void *arg;
    uint32_t index;
    int failed;
};

static enum sch_turn_result log_test_turn(void *state, struct sch_wait_desc *, cn_status *status)
{
    struct log_test_call *call = state;
    call->body(call->arg, call->index, &call->failed);
    *status = CN_OK;
    return SCH_DONE;
}

/* Runs body as n_tasks worker tasks, each given its index, and returns once all have ended. False if any failed. */
static inline bool log_test_run(struct log_test *test, uint32_t n_tasks, log_test_body *body, void *arg)
{
    struct log_test_call calls[LOG_TEST_TASKS_MAX];
    struct sch_owner *owner = nullptr;
    if (n_tasks > LOG_TEST_TASKS_MAX || sch_owner_open(test->sch, SCH_TICKETS_DEFAULT, nullptr, &owner) != CN_OK)
        return false;
    bool spawned = true;
    for (uint32_t i = 0; i < n_tasks && spawned; i++) {
        calls[i] = (struct log_test_call){.body = body, .arg = arg, .index = i};
        struct sch_task *task = nullptr;
        spawned = sch_task_spawn(test->sch, owner, SCH_CLASS_STATEMENT, log_test_turn, &calls[i], &task) == CN_OK;
        if (!spawned) n_tasks = i;
    }
    sch_owner_close(test->sch, owner);
    for (uint32_t i = 0; i < n_tasks; i++) spawned = spawned && calls[i].failed == 0;
    return spawned;
}

/* Worker: one page transfer between scratch-sized memory and the file. */
static inline cn_status log_test_io(struct log_test *test, uint8_t direction, uint64_t offset, uint8_t *bytes)
{
    os_io req = {.file = test->file, .offset = offset, .buf = bytes, .len = FMT_PAGE_SIZE, .op = direction};
    os_io *one = &req;
    CN_TRY(os_io_submit(&one, 1));
    sch_wait_io(test->sch, &req);
    return req.status == CN_OK && req.done_len != FMT_PAGE_SIZE ? CN_ERR_IO : req.status;
}

/* The byte at offset value number value_id. */
static inline uint8_t log_test_value_byte(uint64_t value_id, uint64_t offset)
{
    return (uint8_t)(value_id * 31 + offset * 7 + (offset >> 8));
}

/* One transaction appended to a batch. It contains its records, its checksum and its change count. */
struct log_test_txn {
    struct log_batch *batch;
    uint64_t txn_id;
    uint64_t changes;
    uint32_t crc;
    cn_status status;
};

static inline void log_test_put_bytes(struct log_test_txn *txn, const uint8_t *bytes, uint64_t n)
{
    txn->crc = base_crc32c(txn->crc, bytes, n);
    if (txn->status == CN_OK) txn->status = log_batch_append(txn->batch, (cn_slice){bytes, n});
}

static inline void log_test_put_record(struct log_test_txn *txn, const struct fmt_log_record *record)
{
    uint8_t head[LOG_HEAD_MAX];
    base_wcursor out = {head, head + sizeof(head)};
    bool encoded = fmt_log_record_encode(record, &out);
    CN_ASSERT(encoded);
    log_test_put_bytes(txn, head, (uint64_t)(out.p - head));
    if (record->type == FMT_REC_PUT || record->type == FMT_REC_DEL || record->type == FMT_REC_ADD) txn->changes++;
}

static inline void log_test_begin_txn(struct log_test_txn *txn, struct log_batch *batch, uint64_t txn_id)
{
    *txn = (struct log_test_txn){.batch = batch, .txn_id = txn_id};
    log_test_put_record(txn, &(struct fmt_log_record){.type = FMT_REC_TXN_BEGIN, .txn_id = txn_id, .nonce = ~txn_id});
}

/* A PUT whose value consists of value_len bytes of value_id's pattern, split into pieces of piece bytes. */
static inline void log_test_put_value(struct log_test_txn *txn, cn_slice key, uint64_t value_id, uint64_t value_len,
                                      uint32_t piece)
{
    log_test_put_record(txn, &(struct fmt_log_record){.type = FMT_REC_PUT, .key = key, .value_len = value_len});
    uint8_t chunk[2048];
    piece = piece < sizeof(chunk) ? piece : sizeof(chunk);
    CN_ASSERT(piece > 0);
    for (uint64_t at = 0; at < value_len;) {
        uint32_t n = value_len - at < piece ? (uint32_t)(value_len - at) : piece;
        for (uint32_t i = 0; i < n; i++) chunk[i] = log_test_value_byte(value_id, at + i);
        log_test_put_bytes(txn, chunk, n);
        at += n;
    }
}

/* The commit record, with the checksum of everything before its own txn_crc field. */
static inline cn_status log_test_commit_txn(struct log_test_txn *txn, uint64_t csn)
{
    struct fmt_log_record commit = {
        .type = FMT_REC_TXN_COMMIT, .txn_id = txn->txn_id, .csn = csn, .n_changes = txn->changes};
    uint8_t head[FMT_TXN_COMMIT_BYTES];
    base_wcursor out = {head, head + sizeof(head)};
    bool encoded = fmt_log_record_encode(&commit, &out);
    CN_ASSERT(encoded);
    commit.txn_crc = base_crc32c(txn->crc, head, FMT_TXN_COMMIT_BYTES - sizeof(uint32_t));
    out = (base_wcursor){head, head + sizeof(head)};
    encoded = fmt_log_record_encode(&commit, &out);
    CN_ASSERT(encoded);
    if (txn->status == CN_OK) txn->status = log_batch_append(txn->batch, (cn_slice){head, sizeof(head)});
    return txn->status;
}

/* The test's standard key for record number n: keyspace 0x0102, then n as 8 bytes, key_len bytes in all. */
static inline cn_slice log_test_key(uint8_t *buf, uint64_t n, uint32_t key_len)
{
    CN_ASSERT(key_len >= 10 && key_len <= FMT_KEY_MAX);
    buf[0] = 1;
    buf[1] = 2;
    for (uint32_t i = 0; i < 8; i++) buf[2 + i] = (uint8_t)(n >> (8 * i));
    for (uint32_t i = 10; i < key_len; i++) buf[i] = (uint8_t)(n + i);
    return (cn_slice){buf, key_len};
}

/* The shape of transaction number txn_number of the test workload: a few records, sometimes a long key, a value that
 * crosses many blocks, an ADD and a SEQ. */
struct log_test_shape {
    uint32_t puts;
    uint32_t key_len;
    uint64_t value_len;
    bool add;
    bool del;
    bool seq;
};

static inline struct log_test_shape log_test_shape_of(uint64_t txn_number)
{
    static const uint64_t value_lens[] = {1, 30, 4055, 4056, 9000, 70000, 200000};
    return (struct log_test_shape){.puts = (uint32_t)(txn_number % 3),
                                   .key_len = txn_number % 4 == 1 ? FMT_KEY_MAX : 10 + (uint32_t)(txn_number % 7),
                                   .value_len = value_lens[txn_number % 7],
                                   .add = txn_number % 2 == 0,
                                   .del = txn_number % 5 == 3,
                                   .seq = txn_number % 3 == 1};
}

/* txn_log_bytes of the shape. */
static inline uint64_t log_test_shape_bytes(struct log_test_shape shape)
{
    uint64_t bytes = FMT_TXN_BEGIN_BYTES + FMT_TXN_COMMIT_BYTES;
    bytes += shape.puts * fmt_log_record_size(FMT_REC_PUT, shape.key_len, shape.value_len);
    if (shape.add) bytes += fmt_log_record_size(FMT_REC_ADD, shape.key_len, 0);
    if (shape.del) bytes += fmt_log_record_size(FMT_REC_DEL, shape.key_len, 0);
    if (shape.seq) bytes += FMT_SEQ_RECORD_BYTES;
    return bytes;
}

/* Appends transaction txn_number of the workload, with its csn. */
static inline cn_status log_test_write_txn(struct log_batch *batch, uint64_t txn_number, uint64_t csn, uint32_t piece)
{
    struct log_test_shape shape = log_test_shape_of(txn_number);
    struct log_test_txn txn;
    uint8_t key[FMT_KEY_MAX];
    log_test_begin_txn(&txn, batch, 1000 + txn_number);
    for (uint32_t i = 0; i < shape.puts; i++)
        log_test_put_value(&txn, log_test_key(key, txn_number * 8 + i, shape.key_len), txn_number * 8 + i,
                           shape.value_len, piece);
    if (shape.add)
        log_test_put_record(&txn, &(struct fmt_log_record){.type = FMT_REC_ADD,
                                                           .key = log_test_key(key, txn_number, shape.key_len),
                                                           .delta = -(int64_t)txn_number});
    if (shape.seq)
        log_test_put_record(
            &txn, &(struct fmt_log_record){.type = FMT_REC_SEQ, .seq = FMT_SEQ_TXN, .graph = txn_number, .next = csn});
    if (shape.del)
        log_test_put_record(&txn, &(struct fmt_log_record){.type = FMT_REC_DEL,
                                                           .key = log_test_key(key, txn_number + 1, shape.key_len)});
    return log_test_commit_txn(&txn, csn);
}

/* Writes transactions [first, first + count) as one batch, with csns from csn. */
static inline cn_status log_test_write_batch(struct log *log, uint64_t first, uint32_t count, uint64_t csn,
                                             uint32_t piece)
{
    uint64_t bytes = 0;
    uint32_t reserved = 0, tag = 0;
    for (uint32_t i = 0; i < count; i++) {
        uint64_t txn_bytes = log_test_shape_bytes(log_test_shape_of(first + i));
        uint32_t blocks = (uint32_t)((txn_bytes + 16 + LOG_PAYLOAD_BYTES - 1) / LOG_PAYLOAD_BYTES);
        CN_TRY(log_reserve(log, blocks, &tag));
        bytes += txn_bytes;
        reserved += blocks;
    }
    struct log_batch batch;
    CN_TRY(log_batch_begin(log, &batch, bytes, reserved));
    for (uint32_t i = 0; i < count; i++) CN_TRY(log_test_write_txn(&batch, first + i, csn + i, piece));
    return log_batch_write_sync(&batch);
}

/* Reads back every record of the scan's next transaction and checks that it is transaction txn_number with its csn. */
static inline bool log_test_read_txn(struct log_scan *scan, uint64_t txn_number, uint64_t csn)
{
    struct log_txn_view view;
    if (log_scan_next_txn(scan, &view) != CN_OK || view.txn_id != 1000 + txn_number || view.nonce != ~view.txn_id ||
        view.csn != csn)
        return false;
    struct log_test_shape shape = log_test_shape_of(txn_number);
    uint8_t key[FMT_KEY_MAX], chunk[2500];
    struct fmt_log_record head;
    struct base_src value;
    for (uint32_t i = 0; i < shape.puts; i++) {
        cn_slice want = log_test_key(key, txn_number * 8 + i, shape.key_len);
        if (log_scan_next_record(scan, &head, &value) != CN_OK || head.type != FMT_REC_PUT ||
            head.key.len != want.len || memcmp(head.key.ptr, want.ptr, want.len) != 0 || value.len != shape.value_len)
            return false;
        // Odd strides and offsets, so that pieces start and end inside blocks.
        for (uint64_t at = 0; at < value.len;) {
            uint32_t n = 0;
            if (value.read_at(&value, at, chunk, 2499, &n) != CN_OK || n == 0) return false;
            for (uint32_t j = 0; j < n; j++)
                if (chunk[j] != log_test_value_byte(txn_number * 8 + i, at + j)) return false;
            at += n;
        }
    }
    if (shape.add && (log_scan_next_record(scan, &head, &value) != CN_OK || head.type != FMT_REC_ADD ||
                      head.delta != -(int64_t)txn_number))
        return false;
    if (shape.seq && (log_scan_next_record(scan, &head, &value) != CN_OK || head.type != FMT_REC_SEQ ||
                      head.graph != txn_number || head.next != csn))
        return false;
    if (shape.del && (log_scan_next_record(scan, &head, &value) != CN_OK || head.type != FMT_REC_DEL)) return false;
    return log_scan_next_record(scan, &head, &value) == CN_EOF &&
           view.n_changes == txn_number % 3 + shape.add + shape.del;
}

#endif
