/* Jobs: submission, the background task, state checkpoints, output, and the control calls. */
#include "alg_internal.h"
#include "ckpt.h"

#include <stddef.h>
#include <string.h>

enum : uint32_t {
    JOB_SLOTS = 4, /* the pin limit */
    JOB_RUN_SLABS = ALG_SLABS_MIN,
    JOB_STAGE_ROWS = 128,
    JOB_STAGE_BYTES = 240,
    JOB_ROW_BYTES = 8192,
    JOB_KEY_BYTES = 32,
    JOB_DROP_KEYS = 128,
};
enum job_mode : uint8_t { MODE_RUN = 1, MODE_FAIL, MODE_DROP };
enum : uint32_t { SLOT_FREE, SLOT_TASK, SLOT_RESERVED };
enum job_phase : uint8_t {
    PH_ADMIT = 1,
    PH_VIEW,
    PH_ROW,
    PH_TXN,
    PH_OPEN,
    PH_RUN,
    PH_SAVE,
    PH_PUT_STATE,
    PH_PUT_ROW,
    PH_COMMIT,
    PH_ACK,
    PH_END_ROW,
    PH_DROP_SCAN,
    PH_DROP_DEL,
    PH_EXIT,
};

struct job_staged {
    struct alg_pos pos;
    uint64_t node;
    uint16_t len;
    uint8_t bytes[JOB_STAGE_BYTES];
};

/* The job's work slab: the KS_JOB row's bytes, staged output rows and keys to delete. */
struct job_work {
    struct store_iter iter;
    uint8_t row[JOB_ROW_BYTES];
    uint8_t state[FMT_INLINE_VALUE_MAX]; /* a state image that fits an inline value */
    struct job_staged staged[JOB_STAGE_ROWS];
    uint8_t keys[JOB_DROP_KEYS][JOB_KEY_BYTES];
};
static_assert(sizeof(struct job_work) <= MEM_SLAB_BYTES);

struct alg_job {
    _Atomic uint32_t cancel;       /* the run's: job_cancel and job_drop set it */
    _Atomic uint32_t owner_cancel; /* the owner's, never set: the ending writes must not be cancelled */
    _Atomic uint32_t ended;        /* bumped when the task ends, for a drop that waits */
    _Atomic uint32_t acks;         /* bumped by job_ack, for a STREAM job that waits */
    _Atomic uint32_t busy;         /* SLOT_TASK from spawn until the task's last turn, or SLOT_RESERVED */
    struct alg_jobs *table;
    const struct txn *reserver; /* SLOT_RESERVED: the submitting transaction, until job_after_commit */
    struct sch_owner *owner;
    struct sch_task *task;
    uint64_t id;
    uint8_t mode, phase, next, end_state, end_step;
    bool restart, have_state, value_built, run_open, done;
    cn_status result;
    struct mem_admission queue, txn_queue;
    mem_account account, txn_account;
    mem_slab work;
    struct run_ctx ctx;
    struct base_error error;
    struct txn *view, *txn;
    uint64_t csn;
    struct store_wstate wst;
    struct val_builder builder;
    val_ref value;
    uint8_t value_bytes[FMT_INLINE_VALUE_MAX]; /* an inline value, kept across a CN_WAIT without its page pinned */
    struct val_reader reader;
    val_ref state_value;
    struct alg_handle handle;
    struct alg_image_io image;
    const struct alg_desc *desc;
    struct alg_job_row row;
    struct alg_pos last; /* the last position this unit emitted */
    uint32_t n_staged, n_flushed, n_keys, n_deleted, acks_seen;
    uint8_t drop_from[JOB_KEY_BYTES + 1];
    uint32_t drop_from_len;
    uint64_t ckpt_end_ns, ckpt_took_ns, ckpt_start_ns;
};

struct alg_jobs {
    const struct alg_env *env;
    mem_account account;
    mem_slab slab;
    struct alg_job slots[JOB_SLOTS];
    struct store_iter scan; /* job_resume_all's */
    uint8_t row[JOB_ROW_BYTES];
};
static_assert(sizeof(struct alg_jobs) <= MEM_SLAB_BYTES);

/* Keys. */

static uint32_t key_head(uint8_t *out, uint16_t keyspace, uint64_t job)
{
    out[0] = (uint8_t)(keyspace >> 8);
    out[1] = (uint8_t)keyspace;
    for (uint32_t i = 0; i < 8; i++) out[2 + i] = (uint8_t)(job >> (56 - 8 * i));
    return 10;
}

static uint32_t key_u64(uint8_t *out, uint64_t value)
{
    for (uint32_t i = 0; i < 8; i++) out[i] = (uint8_t)(value >> (56 - 8 * i));
    return 8;
}

/* KS_JOBSTATE(job, name), a name without zero bytes. */
static uint32_t key_state(uint8_t *out, uint64_t job, const char *name)
{
    uint32_t len = key_head(out, FMT_KS_JOBSTATE, job);
    size_t name_len = strlen(name);
    memcpy(out + len, name, name_len);
    len += (uint32_t)name_len;
    out[len++] = 0;
    out[len++] = 0;
    return len;
}

static uint32_t key_out(uint8_t *out, uint64_t job, struct alg_pos pos)
{
    uint32_t len = key_head(out, FMT_KS_JOBOUT, job);
    len += key_u64(out + len, pos.major);
    return len + key_u64(out + len, pos.minor);
}

static cn_slice slice(const uint8_t *bytes, uint32_t len)
{
    return (cn_slice){bytes, len};
}

/* Values. */

struct byte_sink {
    struct val_sink base;
    uint8_t *bytes;
    uint32_t len, cap;
};

static cn_status byte_write(struct val_sink *sink, const uint8_t *bytes, uint32_t n)
{
    struct byte_sink *buf = (struct byte_sink *)(void *)sink;
    if (n > buf->cap - buf->len) return CN_ERR_UNSUPPORTED;
    memcpy(buf->bytes + buf->len, bytes, n);
    buf->len += n;
    return CN_OK;
}

/* The bytes value at key: an inline one copied to dst (cap bytes), a large one as its LOB_REF. CN_ERR_NOT_FOUND when
 * absent. */
static cn_status find_value(struct store_iter *iter, struct txn *txn, struct run_ctx *ctx, cn_slice key, uint8_t *dst,
                            uint32_t cap, val_ref *out)
{
    uint8_t high[JOB_KEY_BYTES + 1];
    memcpy(high, key.ptr, key.len);
    high[key.len] = 0;
    cn_status status = store_iter_open(iter, txn, ctx, (uint16_t)(key.ptr[0] << 8 | key.ptr[1]), 0, 0, key,
                                       slice(high, (uint32_t)key.len + 1), nullptr);
    const struct store_rows *rows = nullptr;
    if (status == CN_OK) status = store_iter_next_rows(iter, &rows);
    if (status == CN_EOF || (status == CN_OK && rows->n == 0)) status = CN_ERR_NOT_FOUND;
    *out = (val_ref){.tag = FMT_TAG_NULL};
    if (status == CN_OK) {
        const struct store_row *row = &rows->row[0];
        base_cursor cur = {row->value.ptr, row->value.ptr + row->value.len};
        if (row->value_is_lob) {
            out->tag = FMT_TAG_LOB_REF;
            status = store_row_lob(txn, row->value, (lob_loc *)(void *)out->u.raw);
        } else if (!val_decode(&cur, out) || out->tag != FMT_TAG_BYTES || out->u.s.len > cap) {
            status = CN_ERR_CORRUPT_PAGE;
        } else {
            memcpy(dst, out->u.s.ptr, out->u.s.len);
            out->u.s.ptr = dst;
        }
    }
    store_iter_close(iter);
    return status;
}

/* The same, a large value read whole into dst. */
static cn_status read_value(struct store_iter *iter, struct txn *txn, struct run_ctx *ctx, cn_slice key, uint8_t *dst,
                            uint32_t cap, uint32_t *len)
{
    val_ref value;
    CN_TRY(find_value(iter, txn, ctx, key, dst, cap, &value));
    *len = (uint32_t)value.u.s.len;
    if (value.tag != FMT_TAG_LOB_REF) return CN_OK;
    struct val_reader reader;
    CN_TRY(val_reader_open(&reader, &value, ctx));
    if (reader.len > cap) return CN_ERR_CORRUPT_PAGE;
    *len = 0;
    while (*len < reader.len) {
        uint32_t got = 0;
        CN_TRY(val_reader_read(&reader, dst + *len, cap - *len, &got));
        if (got == 0) return CN_ERR_CORRUPT_PAGE;
        *len += got;
    }
    return CN_OK;
}

static cn_status build_begin(struct alg_job *slot)
{
    slot->builder = (struct val_builder){0};
    return val_builder_init(&slot->builder, &slot->ctx, FMT_TAG_BYTES);
}

static void build_close(struct alg_job *slot)
{
    if (slot->value.tag == FMT_TAG_LOB_REF) lob_drop_temp(&slot->ctx, (const lob_loc *)(const void *)slot->value.u.raw);
    val_builder_close(&slot->builder);
    slot->value = (val_ref){.tag = FMT_TAG_NULL};
    slot->value_built = false;
}

/* Puts the built value at key; it stays built across CN_WAIT. */
static cn_status put_built(struct alg_job *slot, struct sch_wait_desc *wait, cn_slice key)
{
    if (!slot->value_built) {
        CN_TRY(val_builder_finish(&slot->builder, &slot->value));
        val_builder_keep(&slot->builder, &slot->value, slot->value_bytes);
        slot->value_built = true;
    }
    CN_TRY(store_put(slot->txn, &slot->wst, wait, key, &slot->value));
    slot->wst = (struct store_wstate){0};
    build_close(slot);
    return CN_OK;
}

/* The KS_JOB row with the job's status, as the value to put. */
static cn_status build_row(struct alg_job *slot)
{
    struct job_work *work = slot->work.ptr;
    uint32_t len = 0;
    uint8_t *bytes = (uint8_t *)work->staged; /* free between units */
    CN_TRY(alg_job_row_encode(&slot->row, bytes, sizeof work->staged, &len));
    CN_TRY(build_begin(slot));
    return val_builder_append(&slot->builder, slice(bytes, len));
}

/* Transactions. */

static cn_status txn_open(struct alg_job *slot, struct sch_wait_desc *wait)
{
    struct txn_mgr *mgr = slot->table->env->mgr;
    if (slot->txn_account == 0)
        CN_TRY(mem_admit(slot->ctx.runtime, MEM_TXN_SLABS, MEM_TXN_SLABS, MEM_ADMIT_TXN, &slot->txn_queue,
                         &slot->txn_account));
    CN_TRY(txn_begin_task(mgr, 0, slot->txn_account, &slot->owner_cancel, wait, &slot->txn));
    uint32_t stmt = 0;
    cn_status status = txn_stmt_begin(slot->txn, true, &stmt);
    if (status == CN_OK) status = store_stmt_open(slot->txn, &slot->ctx);
    if (status != CN_OK) {
        txn_rollback(slot->txn);
        slot->txn = nullptr;
    }
    return status;
}

static void txn_close(struct alg_job *slot, bool committed)
{
    if (slot->txn != nullptr) {
        if (committed)
            txn_end(slot->txn);
        else
            txn_rollback(slot->txn);
    }
    slot->txn = nullptr;
    if (slot->txn_account != 0) mem_account_close(slot->ctx.runtime, slot->txn_account);
    slot->txn_account = 0;
    slot->txn_queue = (struct mem_admission){0};
}

/* Commits the open transaction; CN_WAIT with wait armed. */
static cn_status txn_commit(struct alg_job *slot, struct sch_wait_desc *wait)
{
    CN_TRY(txn_stmt_end(slot->txn, CN_OK));
    cn_status status = ckpt_commit(slot->table->env->ckpt, slot->txn, wait, nullptr);
    if (status == CN_WAIT) return status;
    txn_close(slot, status == CN_OK);
    return status;
}

/* The run. */

static struct alg_run *run_of(const struct alg_job *slot, struct alg_run *run)
{
    memset(run, 0, sizeof *run);
    memcpy(run->state, &slot->handle, sizeof slot->handle);
    return run;
}

static bool past_ack(const struct alg_job *slot, struct alg_pos pos)
{
    struct alg_pos acked = slot->row.status.acked;
    return pos.major > acked.major || (pos.major == acked.major && pos.minor > acked.minor);
}

/* A row of a STREAM job delivered before a restart is not staged again. */
static cn_status job_sink(void *ctx, struct alg_pos pos, const val_ref *row, uint32_t n_cols)
{
    struct alg_job *slot = ctx;
    bool stream = slot->row.opts.mode == ALG_MODE_STREAM;
    if (stream && (slot->row.status.acked.major | slot->row.status.acked.minor) != 0 && !past_ack(slot, pos))
        return CN_OK;
    struct job_staged *stage = &((struct job_work *)slot->work.ptr)->staged[slot->n_staged];
    base_wcursor cur = {stage->bytes, stage->bytes + JOB_STAGE_BYTES};
    bool property = slot->row.opts.mode == ALG_MODE_PROPERTY;
    if (property) {
        // The node's property takes the row's second column.
        if (n_cols < 2 || row[0].tag != FMT_TAG_NODE) return CN_ERR_ARGUMENT;
        memcpy(&stage->node, row[0].u.raw + 8, sizeof stage->node);
    }
    uint8_t items[JOB_STAGE_BYTES];
    struct byte_sink buf = {{byte_write}, items, 0, sizeof items};
    for (uint32_t i = property ? 1 : 0; i < (property ? 2 : n_cols); i++) CN_TRY(val_encode(&row[i], &buf.base));
    if (!property && (!base_wr_leb128(&cur, n_cols) || !base_wr_leb128(&cur, buf.len))) return CN_ERR_UNSUPPORTED;
    if (!base_wr_bytes(&cur, items, buf.len)) return CN_ERR_UNSUPPORTED;
    stage->pos = pos;
    stage->len = (uint16_t)(cur.p - stage->bytes);
    slot->last = pos;
    struct alg_job_status *status = &slot->row.status;
    status->rows_lo++;
    if (status->rows_lo == 0) status->rows_hi++;
    return ++slot->n_staged == JOB_STAGE_ROWS ? CN_PENDING : CN_OK;
}

/* Writes the staged rows into the open transaction. */
static cn_status flush(struct alg_job *slot, struct sch_wait_desc *wait)
{
    const struct job_work *work = slot->work.ptr;
    for (; slot->n_flushed < slot->n_staged; slot->n_flushed++) {
        const struct job_staged *stage = &work->staged[slot->n_flushed];
        if (slot->row.opts.mode == ALG_MODE_PROPERTY) {
            base_cursor cur = {stage->bytes, stage->bytes + stage->len};
            val_ref value;
            if (!val_decode(&cur, &value)) return CN_ERR_INTERNAL;
            const struct store_owner owner = {.kind = FMT_TAG_NODE, .graph = slot->row.args.graph, .node = stage->node};
            CN_TRY(store_prop_set(slot->txn, &slot->wst, wait, &owner, slot->row.opts.property, &value));
        } else {
            uint8_t key[JOB_KEY_BYTES];
            uint32_t len = key_out(key, slot->id, stage->pos);
            const val_ref value = {.tag = FMT_TAG_LIST, .u.s = {stage->bytes, stage->len}};
            CN_TRY(store_put(slot->txn, &slot->wst, wait, slice(key, len), &value));
        }
        slot->wst = (struct store_wstate){0};
    }
    slot->n_staged = slot->n_flushed = 0;
    return CN_OK;
}

/* State images go through the value builder on save and the value reader on restore. */
static cn_status image_write(void *ctx, cn_slice bytes)
{
    struct alg_job *slot = ctx;
    slot->row.status.state_bytes += bytes.len;
    return val_builder_append(&slot->builder, bytes);
}

static cn_status image_read(void *ctx, uint8_t *dst, uint32_t n)
{
    struct alg_job *slot = ctx;
    for (uint32_t done = 0; done < n;) {
        uint32_t got = 0;
        CN_TRY(val_reader_read(&slot->reader, dst + done, n - done, &got));
        if (got == 0) return CN_ERR_CORRUPT_PAGE;
        done += got;
    }
    return CN_OK;
}

/* The acknowledged position, kept apart from the row because algo.ack writes it; zero when none. */
static cn_status read_ack(struct store_iter *iter, struct txn *txn, struct run_ctx *ctx, uint64_t job,
                          struct alg_pos *out)
{
    uint8_t key[JOB_KEY_BYTES], ack[16];
    uint32_t ack_len = 0;
    uint32_t len = key_state(key, job, "ack");
    cn_status status = read_value(iter, txn, ctx, slice(key, len), ack, sizeof ack, &ack_len);
    *out = (struct alg_pos){0};
    if (status == CN_ERR_NOT_FOUND) return CN_OK;
    if (status != CN_OK) return status;
    base_cursor cur = {ack, ack + ack_len};
    return ack_len == 16 && base_rd_u64be(&cur, &out->major) && base_rd_u64be(&cur, &out->minor) ? CN_OK
                                                                                                 : CN_ERR_CORRUPT_PAGE;
}

/* The KS_JOB row, the "ack" position and whether a state is stored, from the open transaction. */
static const char *const arg_names[] = {"labels", "types", "sources", "options"};

static cn_status read_row(struct alg_job *slot)
{
    struct job_work *work = slot->work.ptr;
    uint8_t key[JOB_KEY_BYTES];
    uint32_t len = 0;
    alg_job_key(key, slot->id);
    CN_TRY(
        read_value(&work->iter, slot->txn, &slot->ctx, slice(key, ALG_JOB_KEY_BYTES), work->row, JOB_ROW_BYTES, &len));
    CN_TRY(alg_job_row_decode(slice(work->row, len), &slot->row));
    struct alg_args *args = &slot->row.args;
    val_ref *values[] = {&args->labels, &args->types, &args->sources, &args->options};
    for (uint32_t i = 0; i < 4; i++) {
        if (values[i]->tag != FMT_TAG_LOB_REF) continue;
        cn_slice arg_key = slice(key, key_state(key, slot->id, arg_names[i]));
        CN_TRY(find_value(&work->iter, slot->txn, &slot->ctx, arg_key, work->state, sizeof work->state, values[i]));
        if (values[i]->tag != FMT_TAG_LOB_REF) return CN_ERR_CORRUPT_PAGE;
    }
    CN_TRY(read_ack(&work->iter, slot->txn, &slot->ctx, slot->id, &slot->row.status.acked));
    cn_status status = find_value(&work->iter, slot->txn, &slot->ctx, slice(key, key_state(key, slot->id, "state")),
                                  work->state, sizeof work->state, &slot->state_value);
    slot->have_state = status == CN_OK;
    return status == CN_ERR_NOT_FOUND ? CN_OK : status;
}

static cn_status run_open(struct alg_job *slot)
{
    slot->desc = alg_find(slot->row.name);
    if (slot->desc == nullptr || (slot->desc->version != slot->row.def_version && !slot->restart))
        return CN_ERR_JOB_VERSION;
    struct alg_run run;
    const struct alg_input input = {.view = slot->view, .ctx = &slot->ctx, .budget_slabs = JOB_RUN_SLABS};
    const struct alg_sink sink = {job_sink, slot};
    CN_TRY(alg_run_open(&run, slot->desc, &slot->row.args, &input, &sink));
    memcpy(&slot->handle, run.state, sizeof slot->handle);
    slot->run_open = true;
    alg_run_stop_at_units(&run);
    slot->image = (struct alg_image_io){image_write, image_read, slot};
    if (slot->have_state && !slot->restart) {
        CN_TRY(val_reader_open(&slot->reader, &slot->state_value, &slot->ctx));
        alg_run_restore(&run, &slot->image);
    } else {
        slot->row.status = (struct alg_job_status){.units_total = UINT64_MAX};
    }
    slot->row.status.state = ALG_JOB_RUNNING;
    slot->ckpt_end_ns = os_now_monotonic_ns();
    return CN_OK;
}

static void run_close(struct alg_job *slot)
{
    struct alg_run run;
    if (slot->run_open) alg_run_close(run_of(slot, &run));
    slot->run_open = false;
}

/* A checkpoint at a unit end once the time since the last is 4 times what the last took; at every one when STREAM. */
static bool checkpoint_due(const struct alg_job *slot)
{
    if (slot->row.opts.mode == ALG_MODE_STREAM) return true;
    return os_now_monotonic_ns() - slot->ckpt_end_ns >= 4 * slot->ckpt_took_ns;
}

static cn_status run_step(struct alg_job *slot, struct sch_wait_desc *wait)
{
    if (slot->n_staged > 0) return flush(slot, wait);
    if (slot->done) {
        slot->end_state = ALG_JOB_DONE;
        slot->phase = PH_END_ROW;
        return CN_OK;
    }
    struct alg_run run;
    cn_status status = alg_run_step(run_of(slot, &run), wait, &slot->done);
    if (status != CN_OK) return status;
    if (!slot->done && alg_run_at_unit(&run)) {
        slot->row.status.units_done++;
        if (checkpoint_due(slot)) {
            slot->ckpt_start_ns = os_now_monotonic_ns();
            slot->row.status.state_bytes = 0;
            CN_TRY(build_begin(slot));
            slot->phase = PH_SAVE;
        }
    }
    return CN_OK;
}

static cn_status save_step(struct alg_job *slot, struct sch_wait_desc *wait)
{
    if (slot->n_staged > 0) return flush(slot, wait);
    bool saved = false;
    struct alg_run run;
    CN_TRY(alg_run_save(run_of(slot, &run), &slot->image, &saved));
    if (saved) slot->phase = PH_PUT_STATE;
    return CN_OK;
}

static cn_status commit_step(struct alg_job *slot, struct sch_wait_desc *wait)
{
    CN_TRY(txn_commit(slot, wait));
    uint64_t now = os_now_monotonic_ns();
    slot->ckpt_took_ns = now - slot->ckpt_start_ns;
    slot->ckpt_end_ns = now;
    slot->phase = slot->next;
    return CN_OK;
}

/* A STREAM job goes on once every position it emitted is acknowledged. */
static enum sch_turn_result ack_step(struct alg_job *slot, struct sch_wait_desc *wait, cn_status *status)
{
    slot->acks_seen = atomic_load_explicit(&slot->acks, memory_order_acquire);
    if (atomic_load_explicit(&slot->cancel, memory_order_acquire) != 0) {
        *status = CN_ERR_CANCELLED;
        return SCH_AGAIN;
    }
    if (slot->txn == nullptr) {
        *status = txn_open(slot, wait);
        if (*status != CN_OK) return *status == CN_WAIT ? SCH_WAIT : SCH_AGAIN;
    }
    *status = read_row(slot);
    if (*status != CN_OK) return SCH_AGAIN;
    if (!past_ack(slot, slot->last)) {
        slot->row.status.state = ALG_JOB_RUNNING;
        slot->phase = PH_RUN;
        return SCH_AGAIN;
    }
    slot->row.status.state = ALG_JOB_WAIT_ACK;
    txn_close(slot, false);
    sch_wait_arm_polled(wait, &slot->acks, slot->acks_seen);
    return SCH_WAIT;
}

/* The last transaction of a job that ends, fails or pauses: its row, and for an end the state and the pin dropped. */
static cn_status end_step(struct alg_job *slot, struct sch_wait_desc *wait)
{
    bool ends = slot->end_state != ALG_JOB_PAUSED_DISK_FULL;
    uint8_t key[JOB_KEY_BYTES];
    switch (slot->end_step) {
    case 0:
        if (ends) CN_TRY(store_del(slot->txn, &slot->wst, wait, slice(key, key_state(key, slot->id, "state"))));
        slot->wst = (struct store_wstate){0};
        slot->end_step++;
        return CN_OK;
    case 1:
        if (ends) CN_TRY(ckpt_pin_drop(slot->table->env->ckpt, slot->id, slot->txn));
        slot->row.status.state = slot->end_state;
        CN_TRY(build_row(slot));
        slot->end_step++;
        return CN_OK;
    default:
        alg_job_key(key, slot->id);
        CN_TRY(put_built(slot, wait, slice(key, ALG_JOB_KEY_BYTES)));
        slot->next = PH_EXIT;
        slot->phase = PH_COMMIT;
        return CN_OK;
    }
}

/* A drop deletes the output in batches of keys, then the job's rows and its pin, in one transaction. */
static cn_status drop_scan(struct alg_job *slot)
{
    struct job_work *work = slot->work.ptr;
    uint8_t high[JOB_KEY_BYTES];
    uint32_t high_len = key_head(high, FMT_KS_JOBOUT, slot->id + 1);
    if (slot->drop_from_len == 0) slot->drop_from_len = key_head(slot->drop_from, FMT_KS_JOBOUT, slot->id);
    slot->n_keys = slot->n_deleted = 0;
    CN_TRY(store_iter_open(&work->iter, slot->txn, &slot->ctx, FMT_KS_JOBOUT, 0, 0,
                           slice(slot->drop_from, slot->drop_from_len), slice(high, high_len), nullptr));
    cn_status status = CN_OK;
    while (status == CN_OK && slot->n_keys < JOB_DROP_KEYS) {
        const struct store_rows *rows = nullptr;
        status = store_iter_next_rows(&work->iter, &rows);
        for (uint32_t i = 0; status == CN_OK && i < rows->n && slot->n_keys < JOB_DROP_KEYS; i++) {
            if (rows->row[i].key.len != 26) {
                status = CN_ERR_CORRUPT_PAGE;
                break;
            }
            memcpy(work->keys[slot->n_keys++], rows->row[i].key.ptr, 26);
        }
    }
    store_iter_close(&work->iter);
    if (status != CN_OK && status != CN_EOF) return status;
    if (slot->n_keys > 0) {
        memcpy(slot->drop_from, work->keys[slot->n_keys - 1], 26);
        slot->drop_from[26] = 0;
        slot->drop_from_len = 27;
        slot->phase = PH_DROP_DEL;
        return CN_OK;
    }
    slot->end_step = 0;
    slot->phase = PH_DROP_DEL;
    slot->n_keys = UINT32_MAX;
    return CN_OK;
}

static cn_status drop_del(struct alg_job *slot, struct sch_wait_desc *wait)
{
    if (slot->n_keys != UINT32_MAX) {
        const struct job_work *work = slot->work.ptr;
        for (; slot->n_deleted < slot->n_keys; slot->n_deleted++) {
            CN_TRY(store_del(slot->txn, &slot->wst, wait, slice(work->keys[slot->n_deleted], 26)));
            slot->wst = (struct store_wstate){0};
        }
        slot->phase = PH_DROP_SCAN;
        return CN_OK;
    }
    // The job's own rows, then its pin when it still has one.
    static const char *const names[2] = {"state", "ack"};
    uint8_t key[JOB_KEY_BYTES];
    for (; slot->end_step < 7; slot->end_step++) {
        uint32_t len = slot->end_step == 0 ? (alg_job_key(key, slot->id), ALG_JOB_KEY_BYTES)
                                           : key_state(key, slot->id, slot->end_step < 3 ? names[slot->end_step - 1]
                                                                                     : arg_names[slot->end_step - 3]);
        CN_TRY(store_del(slot->txn, &slot->wst, wait, slice(key, len)));
        slot->wst = (struct store_wstate){0};
    }
    uint64_t csn = 0;
    if (ckpt_pin_view(slot->table->env->ckpt, slot->id, &csn) != nullptr)
        CN_TRY(ckpt_pin_drop(slot->table->env->ckpt, slot->id, slot->txn));
    slot->next = PH_EXIT;
    slot->phase = PH_COMMIT;
    return CN_OK;
}

/* After an error in a running job: the run and its transaction go, and a new transaction records how it ended. */
static void fail(struct alg_job *slot, cn_status status)
{
    run_close(slot);
    if (slot->value_built || slot->builder.open) build_close(slot);
    txn_close(slot, false);
    slot->n_staged = slot->n_flushed = 0;
    slot->result = status;
    slot->end_state = status == CN_ERR_CANCELLED   ? ALG_JOB_CANCELLED
                      : status == CN_ERR_DISK_FULL ? ALG_JOB_PAUSED_DISK_FULL
                                                   : ALG_JOB_FAILED;
    slot->end_step = 0;
    slot->next = PH_END_ROW;
    slot->phase = PH_TXN;
}

static void finish(struct alg_job *slot)
{
    run_close(slot);
    if (slot->value_built || slot->builder.open) build_close(slot);
    txn_close(slot, false);
    if (slot->view != nullptr) txn_rollback(slot->view);
    slot->view = nullptr;
    if (slot->work.ptr != nullptr) mem_slab_put(slot->ctx.runtime, slot->account, slot->work);
    slot->work = (mem_slab){nullptr};
    if (slot->account != 0) mem_account_close(slot->ctx.runtime, slot->account);
    slot->account = 0;
}

static cn_status turn_phase(struct alg_job *slot, struct sch_wait_desc *wait)
{
    const struct alg_env *env = slot->table->env;
    switch (slot->phase) {
    case PH_ADMIT:
        CN_TRY(mem_admit(env->runtime, ALG_JOB_SLABS_MIN, ALG_JOB_SLABS_MIN, MEM_ADMIT_BACKGROUND, &slot->queue,
                         &slot->account));
        slot->ctx.account = slot->account;
        CN_TRY(mem_slab_get(env->runtime, slot->account, &slot->work));
        slot->next = PH_ROW;
        slot->phase = PH_TXN;
        return CN_OK;
    case PH_TXN:
        CN_TRY(txn_open(slot, wait));
        slot->phase = slot->next;
        return CN_OK;
    case PH_ROW:
        CN_TRY(read_row(slot));
        slot->phase = slot->mode == MODE_DROP ? PH_DROP_SCAN : slot->mode == MODE_FAIL ? PH_END_ROW : PH_VIEW;
        slot->end_state = ALG_JOB_FAILED;
        return CN_OK;
    case PH_VIEW: {
        struct view *view = ckpt_pin_view(env->ckpt, slot->id, &slot->csn);
        if (view == nullptr) return base_error_set(&slot->error, CN_ERR_INTERNAL, 0, "the job has no pin");
        CN_TRY(txn_begin_view_task(env->mgr, view, slot->csn, &slot->owner_cancel, wait, &slot->view));
        slot->row.csn = slot->csn;
        slot->phase = PH_OPEN;
        return CN_OK;
    }
    case PH_OPEN:
        CN_TRY(run_open(slot));
        slot->phase = PH_RUN;
        return CN_OK;
    case PH_RUN: return run_step(slot, wait);
    case PH_SAVE: return save_step(slot, wait);
    case PH_PUT_STATE: {
        uint8_t key[JOB_KEY_BYTES];
        uint32_t len = key_state(key, slot->id, "state");
        CN_TRY(put_built(slot, wait, slice(key, len)));
        CN_TRY(build_row(slot));
        slot->phase = PH_PUT_ROW;
        return CN_OK;
    }
    case PH_PUT_ROW: {
        uint8_t key[JOB_KEY_BYTES];
        alg_job_key(key, slot->id);
        CN_TRY(put_built(slot, wait, slice(key, ALG_JOB_KEY_BYTES)));
        slot->next = slot->row.opts.mode == ALG_MODE_STREAM ? PH_ACK : PH_TXN;
        slot->phase = PH_COMMIT;
        return CN_OK;
    }
    case PH_COMMIT:
        CN_TRY(commit_step(slot, wait));
        if (slot->phase == PH_TXN) slot->next = PH_RUN;
        return CN_OK;
    case PH_END_ROW: return end_step(slot, wait);
    case PH_DROP_SCAN: return drop_scan(slot);
    case PH_DROP_DEL: return drop_del(slot, wait);
    default: return CN_ERR_INTERNAL;
    }
}

static enum sch_turn_result job_turn(void *state, struct sch_wait_desc *wait, cn_status *status)
{
    struct alg_job *slot = state;
    *status = CN_OK;
    if (slot->phase == PH_ACK) {
        enum sch_turn_result turn = ack_step(slot, wait, status);
        if (*status == CN_OK || *status == CN_WAIT) return turn;
    } else {
        *status = turn_phase(slot, wait);
        if (*status == CN_WAIT) return SCH_WAIT;
        if (*status == CN_PENDING) *status = CN_OK; /* the stage is full: flushed next turn */
        if (*status == CN_OK && slot->phase != PH_EXIT) return SCH_AGAIN;
    }
    // A running job records its failure; a failure while it ends, fails or drops ends the task.
    bool running = slot->mode == MODE_RUN && slot->phase >= PH_VIEW && slot->phase <= PH_ACK && slot->phase != PH_ROW &&
                   slot->next != PH_EXIT && slot->next != PH_END_ROW && slot->next != PH_ROW;
    if (*status != CN_OK && running) {
        fail(slot, *status);
        return SCH_AGAIN;
    }
    if (*status != CN_OK) slot->result = *status;
    finish(slot);
    *status = slot->result;
    struct sch *sch = slot->table->env->sch;
    atomic_store_explicit(&slot->busy, SLOT_FREE, memory_order_release);
    atomic_fetch_add_explicit(&slot->ended, 1, memory_order_release);
    sch_wake(sch, &slot->ended);
    return SCH_DONE;
}

/* The control calls. */

static struct alg_job *slot_of(const struct alg_env *env, uint64_t job)
{
    for (uint32_t i = 0; i < JOB_SLOTS; i++) {
        struct alg_job *slot = &env->jobs->slots[i];
        if (slot->id == job) return slot;
    }
    return nullptr;
}

static bool slot_busy(struct alg_job *slot)
{
    return atomic_load_explicit(&slot->busy, memory_order_acquire) != 0;
}

static bool slot_reserved(struct alg_job *slot)
{
    return atomic_load_explicit(&slot->busy, memory_order_acquire) == SLOT_RESERVED;
}

static bool slot_running(struct alg_job *slot)
{
    return atomic_load_explicit(&slot->busy, memory_order_acquire) == SLOT_TASK;
}

/* Starts job's task in slot, which is free or reserved for it. */
static cn_status slot_start(const struct alg_env *env, struct alg_job *slot, uint64_t job, uint8_t mode, bool restart)
{
    struct sch_owner *owner = slot->owner;
    uint32_t ended = atomic_load_explicit(&slot->ended, memory_order_relaxed);
    memset((uint8_t *)slot + offsetof(struct alg_job, table), 0, sizeof *slot - offsetof(struct alg_job, table));
    atomic_store_explicit(&slot->cancel, 0, memory_order_relaxed);
    atomic_store_explicit(&slot->ended, ended, memory_order_relaxed);
    slot->table = env->jobs;
    slot->owner = owner;
    slot->id = job;
    slot->mode = mode;
    slot->restart = restart;
    slot->phase = PH_ADMIT;
    slot->ctx = (struct run_ctx){
        .runtime = env->runtime, .temp = env->temp, .pool = env->pool, .cancel = &slot->cancel, .error = &slot->error};
    atomic_store_explicit(&slot->busy, SLOT_TASK, memory_order_release);
    cn_status status = sch_task_spawn(env->sch, owner, SCH_CLASS_BACKGROUND_JOB, job_turn, slot, &slot->task);
    if (status != CN_OK) atomic_store_explicit(&slot->busy, SLOT_FREE, memory_order_release);
    return status;
}

/* A free slot for job, or job's own when its task has ended; CN_ERR_BUSY past 4 jobs at once. */
static cn_status spawn(const struct alg_env *env, uint64_t job, uint8_t mode, bool restart)
{
    struct alg_job *slot = slot_of(env, job);
    for (uint32_t i = 0; slot == nullptr && i < JOB_SLOTS; i++)
        if (!slot_busy(&env->jobs->slots[i])) slot = &env->jobs->slots[i];
    if (slot == nullptr) return CN_ERR_BUSY;
    if (slot_busy(slot)) return CN_OK;
    return slot_start(env, slot, job, mode, restart);
}

/* The slot txn reserved for the submission in progress, else a free one reserved now. */
static struct alg_job *reserve(const struct alg_env *env, const struct txn *txn, uint64_t job)
{
    for (uint32_t i = 0; i < JOB_SLOTS; i++) {
        struct alg_job *slot = &env->jobs->slots[i];
        if (slot_reserved(slot) && slot->reserver == txn && slot->id == job) return slot;
    }
    for (uint32_t i = 0; i < JOB_SLOTS; i++) {
        struct alg_job *slot = &env->jobs->slots[i];
        uint32_t expected = SLOT_FREE;
        if (!atomic_compare_exchange_strong_explicit(&slot->busy, &expected, SLOT_RESERVED, memory_order_acq_rel,
                                                     memory_order_relaxed))
            continue;
        slot->id = 0;
        slot->reserver = txn;
        slot->end_step = 0;
        return slot;
    }
    return nullptr;
}

cn_status job_table_open(struct alg_env *env)
{
    mem_account account = 0;
    mem_slab slab = {nullptr};
    CN_TRY(buf_account_open(env->pool, ALG_JOB_TABLE_SLABS, ALG_JOB_TABLE_SLABS, &account));
    cn_status status = mem_slab_get(env->runtime, account, &slab);
    if (status != CN_OK) {
        mem_account_close(env->runtime, account);
        return status;
    }
    struct alg_jobs *table = slab.ptr;
    memset(table, 0, sizeof *table);
    table->env = env;
    table->account = account;
    table->slab = slab;
    for (uint32_t i = 0; i < JOB_SLOTS && status == CN_OK; i++) {
        table->slots[i].table = table;
        status = sch_owner_open(env->sch, SCH_TICKETS_MIN, &table->slots[i].owner_cancel, &table->slots[i].owner);
    }
    env->jobs = table;
    if (status != CN_OK) job_table_close(env);
    return status;
}

void job_table_close(struct alg_env *env)
{
    struct alg_jobs *table = env->jobs;
    if (table == nullptr) return;
    for (uint32_t i = 0; i < JOB_SLOTS; i++) {
        struct alg_job *slot = &table->slots[i];
        atomic_store_explicit(&slot->cancel, 1, memory_order_release);
        if (slot->owner != nullptr) sch_owner_close(env->sch, slot->owner);
    }
    // The table lives in its own slab, so the account is read before the slab goes back.
    mem_account account = table->account;
    mem_slab_put(env->runtime, account, table->slab);
    mem_account_close(env->runtime, account);
    env->jobs = nullptr;
}

void job_after_commit(const struct alg_env *env, const struct txn *txn, bool committed)
{
    for (uint32_t i = 0; i < JOB_SLOTS; i++) {
        struct alg_job *slot = &env->jobs->slots[i];
        if (!slot_reserved(slot) || slot->reserver != txn) continue;
        // A start that fails leaves a committed job RUNNING without a task, for algo.resume or the next open.
        if (committed && slot->id != 0 && slot_start(env, slot, slot->id, MODE_RUN, false) == CN_OK) continue;
        slot->id = 0;
        slot->reserver = nullptr;
        atomic_store_explicit(&slot->busy, SLOT_FREE, memory_order_release);
    }
}

cn_status job_submit(struct txn *txn, struct run_ctx *ctx, const struct alg_env *env, const struct alg_desc *desc,
                     const struct alg_args *args, const struct alg_job_opts *opts, struct store_wstate *wst,
                     struct sch_wait_desc *wait, uint64_t *job)
{
    if (opts->mode < ALG_MODE_TABLE || opts->mode > ALG_MODE_STREAM) return CN_ERR_ARGUMENT;
    if (opts->mode == ALG_MODE_PROPERTY && (desc->n_cols < 2 || desc->cols[0].types != 1u << FMT_TAG_NODE))
        return CN_ERR_ARGUMENT;
    struct alg_job *slot = reserve(env, txn, *job);
    if (slot == nullptr) return CN_ERR_BUSY;
    if (*job == 0) {
        CN_TRY(txn_seq_take(txn, FMT_SEQ_JOB, 0, 1, wait, job));
        slot->id = *job;
    }
    const val_ref *values[] = {&args->labels, &args->types, &args->sources, &args->options};
    for (; slot->end_step < 4; slot->end_step++) {
        const val_ref *arg = values[slot->end_step];
        if (arg->tag != FMT_TAG_LOB_REF) continue;
        uint8_t arg_key[JOB_KEY_BYTES];
        uint32_t n = key_state(arg_key, *job, arg_names[slot->end_step]);
        CN_TRY(store_put(txn, wst, wait, slice(arg_key, n), arg));
        *wst = (struct store_wstate){0};
    }
    const struct alg_job_row row = {
        .name = {(const uint8_t *)desc->name, strlen(desc->name)},
        .args = *args,
        .opts = *opts,
        .status = {.state = ALG_JOB_RUNNING, .units_total = UINT64_MAX},
        .def_version = desc->version,
    };
    mem_slab slab = {nullptr};
    CN_TRY(mem_slab_get(ctx->runtime, ctx->account, &slab));
    uint32_t len = 0;
    struct val_builder builder = {0};
    val_ref value = {.tag = FMT_TAG_NULL};
    uint8_t key[ALG_JOB_KEY_BYTES];
    alg_job_key(key, *job);
    // The row goes in as one bytes value; past an inline value store_put keeps it as a database large value.
    cn_status status = alg_job_row_encode(&row, slab.ptr, MEM_SLAB_BYTES, &len);
    if (status == CN_OK) status = val_builder_init(&builder, ctx, FMT_TAG_BYTES);
    if (status == CN_OK) status = val_builder_append(&builder, (cn_slice){slab.ptr, len});
    if (status == CN_OK) status = val_builder_finish(&builder, &value);
    if (status == CN_OK) status = store_put(txn, wst, wait, (cn_slice){key, sizeof key}, &value);
    // Every job is pinned, so even one that is not resumable reads exactly the submission commit's image.
    if (status == CN_OK) status = ckpt_pin_add(env->ckpt, *job, txn);
    if (value.tag == FMT_TAG_LOB_REF) lob_drop_temp(ctx, (const lob_loc *)(const void *)value.u.raw);
    val_builder_close(&builder);
    mem_slab_put(ctx->runtime, ctx->account, slab);
    return status;
}

/* The row of job in txn, read into the caller's slab. */
static cn_status row_in(struct txn *txn, struct run_ctx *ctx, uint64_t job, mem_slab *slab, struct alg_job_row *out)
{
    CN_TRY(mem_slab_get(ctx->runtime, ctx->account, slab));
    struct job_work *work = slab->ptr;
    uint8_t key[ALG_JOB_KEY_BYTES];
    uint32_t len = 0;
    alg_job_key(key, job);
    cn_status status = read_value(&work->iter, txn, ctx, slice(key, sizeof key), work->row, JOB_ROW_BYTES, &len);
    if (status == CN_OK) status = alg_job_row_decode(slice(work->row, len), out);
    if (status == CN_OK) status = read_ack(&work->iter, txn, ctx, job, &out->status.acked);
    return status;
}

cn_status job_status(struct txn *txn, struct run_ctx *ctx, const struct alg_env *, uint64_t job,
                     struct alg_job_status *out)
{
    mem_slab slab = {nullptr};
    struct alg_job_row row;
    cn_status status = row_in(txn, ctx, job, &slab, &row);
    if (status == CN_OK) *out = row.status;
    if (slab.ptr != nullptr) mem_slab_put(ctx->runtime, ctx->account, slab);
    return status;
}

cn_status job_resume(struct txn *txn, struct run_ctx *ctx, const struct alg_env *env, uint64_t job, bool restart)
{
    mem_slab slab = {nullptr};
    struct alg_job_row row;
    cn_status status = row_in(txn, ctx, job, &slab, &row);
    if (status == CN_OK) {
        const struct alg_desc *desc = alg_find(row.name);
        bool ended = row.status.state == ALG_JOB_DONE || row.status.state == ALG_JOB_FAILED ||
                     row.status.state == ALG_JOB_CANCELLED;
        if (ended)
            status = CN_ERR_ARGUMENT;
        else if (!restart && (desc == nullptr || desc->version != row.def_version))
            status = CN_ERR_JOB_VERSION;
        else
            status = spawn(env, job, MODE_RUN, restart);
    }
    if (slab.ptr != nullptr) mem_slab_put(ctx->runtime, ctx->account, slab);
    return status;
}

cn_status job_ack(struct txn *txn, const struct alg_env *env, uint64_t job, struct alg_pos pos,
                  struct store_wstate *wst, struct sch_wait_desc *wait)
{
    uint8_t key[JOB_KEY_BYTES], bytes[16];
    key_u64(bytes, pos.major);
    key_u64(bytes + 8, pos.minor);
    const val_ref value = {.tag = FMT_TAG_BYTES, .u.s = {bytes, sizeof bytes}};
    uint32_t len = key_state(key, job, "ack");
    CN_TRY(store_put(txn, wst, wait, slice(key, len), &value));
    struct alg_job *slot = slot_of(env, job);
    if (slot != nullptr && slot_running(slot)) atomic_fetch_add_explicit(&slot->acks, 1, memory_order_release);
    return CN_OK;
}

cn_status job_cancel(const struct alg_env *env, uint64_t job)
{
    struct alg_job *slot = slot_of(env, job);
    if (slot != nullptr && slot_running(slot)) {
        atomic_store_explicit(&slot->cancel, 1, memory_order_release);
        sch_wake(env->sch, &slot->acks);
    }
    return CN_OK;
}

cn_status job_drop(const struct alg_env *env, uint64_t job, struct sch_wait_desc *wait)
{
    struct alg_job *slot = slot_of(env, job);
    if (slot != nullptr && slot_reserved(slot)) return CN_ERR_NOT_FOUND; /* its submission has not committed */
    if (slot != nullptr && !slot_busy(slot) && slot->mode == MODE_DROP) {
        cn_status status = slot->result;
        slot->id = 0;
        return status;
    }
    if (slot == nullptr || !slot_busy(slot)) {
        CN_TRY(spawn(env, job, MODE_DROP, false));
        slot = slot_of(env, job);
    } else {
        atomic_store_explicit(&slot->cancel, 1, memory_order_release);
        sch_wake(env->sch, &slot->acks);
    }
    uint32_t ended = atomic_load_explicit(&slot->ended, memory_order_acquire);
    if (!slot_busy(slot)) return CN_ERR_NO_FRAME; /* ended between the checks: call again */
    sch_wait_arm(wait, &slot->ended, ended);
    return CN_WAIT;
}

/* The first job id at or after low, by its KS_JOB key; CN_EOF past the last. */
static cn_status next_job(struct alg_jobs *table, struct txn *txn, struct run_ctx *ctx, uint64_t low, uint64_t *job)
{
    uint8_t from[ALG_JOB_KEY_BYTES], high[ALG_JOB_KEY_BYTES];
    alg_job_key(from, low);
    alg_job_key(high, UINT64_MAX);
    CN_TRY(store_iter_open(&table->scan, txn, ctx, FMT_KS_JOB, 0, 0, slice(from, sizeof from), slice(high, sizeof high),
                           nullptr));
    const struct store_rows *rows = nullptr;
    cn_status status = store_iter_next_rows(&table->scan, &rows);
    if (status == CN_OK && rows->n == 0) status = CN_EOF;
    if (status == CN_OK) {
        base_cursor key = {rows->row[0].key.ptr + 2, rows->row[0].key.ptr + rows->row[0].key.len};
        if (rows->row[0].key.len != ALG_JOB_KEY_BYTES || !base_rd_u64be(&key, job)) status = CN_ERR_CORRUPT_PAGE;
    }
    store_iter_close(&table->scan);
    return status;
}

cn_status job_resume_all(const struct alg_env *env)
{
    struct alg_jobs *table = env->jobs;
    struct base_error error = {0};
    static const _Atomic uint32_t never = 0;
    struct run_ctx ctx = {.runtime = env->runtime,
                          .account = table->account,
                          .temp = env->temp,
                          .pool = env->pool,
                          .cancel = &never,
                          .error = &error};
    struct txn *txn = nullptr;
    CN_TRY(txn_begin(env->mgr, TXN_READ_ONLY, nullptr, 0, &txn));
    uint64_t job = 0;
    cn_status status = CN_OK;
    for (uint64_t low = 1; status == CN_OK && low != 0; low = job + 1) {
        status = next_job(table, txn, &ctx, low, &job);
        uint8_t key[ALG_JOB_KEY_BYTES];
        uint32_t len = 0;
        alg_job_key(key, job);
        if (status == CN_OK)
            status = read_value(&table->scan, txn, &ctx, slice(key, sizeof key), table->row, JOB_ROW_BYTES, &len);
        struct alg_job_row row;
        if (status == CN_OK) status = alg_job_row_decode(slice(table->row, len), &row);
        if (status != CN_OK || (row.status.state != ALG_JOB_RUNNING && row.status.state != ALG_JOB_WAIT_ACK)) continue;
        // A job that is not resumable is not restarted: its task marks it failed and drops its pin.
        status = spawn(env, job, row.opts.resumable ? MODE_RUN : MODE_FAIL, false);
    }
    txn_rollback(txn);
    return status == CN_EOF ? CN_OK : status;
}
