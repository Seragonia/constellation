/* The checkpoint: the task's C1, then C2 to C8 holding leadership, alone or with a checkpoint-path commit. */
#include "ckpt_internal.h"

enum : uint32_t { CLEAN_PAGES = 64 };
enum : uint64_t { TIMER_NS = 60ull * 1000 * 1000 * 1000 };
enum : uint8_t { PHASE_IDLE, PHASE_C1, PHASE_C2 };

static cn_status seq_put(void *ctx, cn_slice key, cn_slice val)
{
    struct ckpt *ckp = ctx;
    return ckpt_edit_put(ckp, &ckp->lead_edit, SM_MAINTENANCE, MEM_ACC_RES_CKPT, &ckp->meta.tree, key, val, 0);
}

cn_status ckpt_seq_upsert(struct ckpt *ckp)
{
    return ckpt_seq_flush(ckp, seq_put, ckp);
}

/* C1's cleaning: until at most CKPT_DIRTY_MAX pages are dirty, or the cleaner wrote as many pages as the cache holds.
 */
static cn_status c1_clean(struct ckpt *ckp)
{
    struct buf_file_stats file;
    struct buf_stats pool;
    buf_file_stats(ckp->deps.buf, ckp->deps.db_slot, &file);
    buf_stats_read(ckp->deps.buf, &pool);
    uint64_t start = file.written;
    bool gate = file.dirty > CKPT_DIRTY_MAX;
    if (gate) txn_begin_gate_set(ckp->txn, TXN_GATE_CKPT, true, CN_OK);
    cn_status status = CN_OK;
    while (status == CN_OK && file.dirty > CKPT_DIRTY_MAX && file.written - start < pool.frames_resident) {
        status = buf_clean_step(ckp->deps.buf, CLEAN_PAGES);
        buf_file_stats(ckp->deps.buf, ckp->deps.db_slot, &file);
        if (file.halted != CN_OK) {
            ckpt_halt(ckp, file.halted);
            status = file.halted;
        }
    }
    // A halt keeps the bit set with its status, so new writers fail rather than wait.
    if (gate && ckpt_halted(ckp) == CN_OK) txn_begin_gate_set(ckp->txn, TXN_GATE_CKPT, false, CN_OK);
    return status;
}

/* C3 under the exclusive freeze gate: R, the pins of entry's transaction, the epoch advance and a new view. */
static void c3_capture(struct ckpt *ckp, struct fmt_root *next, const struct txn *pin_txn)
{
    const struct fmt_root *prev = &ckp->root;
    *next = *prev;
    next->generation = prev->generation + 1;
    next->meta = ckp->meta.tree.ref;
    next->delta = txn_delta_ref(ckp->txn);
    next->ckpt_csn = ckp->next_csn;
    next->catalog_version = txn_catalog_current(ckp->txn);
    uint64_t oldest = 0;
    txn_ckpt_capture(ckp->txn, &next->txn_id_bound, &oldest);
    next->epoch = buf_epoch(ckp->deps.buf, ckp->deps.db_slot);
    next->log_epoch = ckp->log.epoch + 1;
    sm_capture(ckp->sm, next);
    next->freed_runs = bt_meta_freed_rows(&ckp->meta);
    // After an unclean open the floor stays until ckpt_csn passes the hold, so lost tokens never read as expired.
    if (prev->floor_hold_csn != 0 && next->ckpt_csn < prev->floor_hold_csn) {
        next->outcome_floor_txn = prev->outcome_floor_txn;
    } else {
        next->floor_hold_csn = 0;
        uint64_t floor = atomic_load_explicit(&ckp->floor_txn, memory_order_relaxed);
        next->outcome_floor_txn = floor < oldest ? floor : oldest;
    }
    next->written_wall_ns = os_now_wall_ns();
    os_mutex_lock(&ckp->queue_mutex);
    for (uint32_t op = 0; pin_txn != nullptr && op < ckp->n_pin_ops; op++) {
        const struct ckpt_pin_op *pin_op = &ckp->pin_ops[op];
        if (pin_op->txn != pin_txn) continue;
        if (pin_op->add) {
            next->pins[next->n_pins++] = (struct fmt_durable_pin){.job = pin_op->job,
                                                                  .epoch = next->epoch,
                                                                  .csn = next->ckpt_csn,
                                                                  .meta = next->meta,
                                                                  .delta = next->delta};
            continue;
        }
        for (uint32_t pin = 0; pin < next->n_pins; pin++) {
            if (next->pins[pin].job != pin_op->job) continue;
            next->pins[pin] = next->pins[--next->n_pins];
            next->pins[next->n_pins] = (struct fmt_durable_pin){0};
            break;
        }
    }
    os_mutex_unlock(&ckp->queue_mutex);
    buf_epoch_advance(ckp->deps.buf, ckp->deps.db_slot);
    txn_view_publish(ckp->txn, buf_epoch(ckp->deps.buf, ckp->deps.db_slot));
}

/* C4 to C7; a failed C6 write may still have landed, so recovery decides the outcome of any failure. No checkpoint
 * runs while a repair is pending, so both slots hold the newest root and C6 writes slot A. */
static cn_status c4_c7(struct ckpt *ckp, const struct fmt_root *next)
{
    cn_status status = buf_flush_gen(ckp->deps.buf, ckp->deps.db_slot, next->epoch);
    if (status == CN_OK) status = os_file_sync(ckp->deps.file);
    if (status != CN_OK) return status;
    status = ckpt_root_write(ckp->deps.sch, ckp->deps.file, 0, next, ckp->buffers[0], ckp->slot_bytes);
    if (status != CN_OK) return status;
    return ckpt_root_write(ckp->deps.sch, ckp->deps.file, 1, next, ckp->buffers[0], ckp->slot_bytes);
}

/* Holding leadership, R10 step 4's retry: the slot that missed the root gets it. A failure keeps the repair pending
 * and halts nothing: the other slot holds the root. */
static cn_status repair_step(struct ckpt *ckp)
{
    if (!atomic_load(&ckp->repair_pending)) return CN_OK;
    CN_TRY(ckpt_root_write(ckp->deps.sch, ckp->deps.file, (uint8_t)(1 - ckp->newest_slot), &ckp->root, ckp->buffers[0],
                           ckp->slot_bytes));
    atomic_store(&ckp->repair_pending, false);
    return CN_OK;
}

cn_status ckpt_cycle(struct ckpt *ckp, struct ckpt_commit *rec)
{
    struct txn *txn = rec != nullptr ? rec->txn : nullptr;
    // C2: nothing durable changes until C3, so a failure here only skips the checkpoint.
    cn_status status = ckpt_seq_upsert(ckp);
    if (status == CN_OK && txn != nullptr) status = ckpt_entry_prepare(ckp, txn, MEM_ACC_RES_CKPT);
    if (status != CN_OK) {
        if (rec != nullptr) rec->status = status;
        return status;
    }
    if (rec != nullptr) rec->csn = ckp->next_csn;
    struct fmt_root *next = &ckp->next_root;
    sch_gate_freeze(&ckp->gate);
    c3_capture(ckp, next, txn);
    sch_gate_release(&ckp->gate);
    status = c4_c7(ckp, next);
    if (status != CN_OK) {
        ckpt_halt(ckp, status);
        // The transaction is COMMITTING from C2 on, so only txn_abandon can end it.
        if (rec != nullptr) rec->status = CN_COMMIT_UNKNOWN;
        return status;
    }
    if (txn != nullptr) {
        txn_publish(ckp->txn, &txn, 1);
        atomic_store_explicit(&ckp->published, ckp->next_csn, memory_order_release);
        rec->status = CN_OK;
    }
    // C8.
    os_mutex_lock(&ckp->queue_mutex);
    ckp->root = *next;
    os_mutex_unlock(&ckp->queue_mutex);
    ckp->slot_epoch[0] = ckp->slot_epoch[1] = next->epoch;
    ckpt_pin_views(ckp);
    log_restart(&ckp->log, next->log_epoch);
    ckp->last_ckpt_ns = os_now_monotonic_ns();
    return CN_OK;
}

cn_status ckpt_default_graph(struct ckpt *ckp)
{
    static const cn_slice name = {(const uint8_t *)"default", 7};
    const struct base_src src = base_src_slice(&name);
    struct txn *sys = nullptr;
    CN_TRY(txn_system_begin(ckp->txn, &sys));
    uint32_t stmt = 0;
    struct store_wstate wst = {0};
    struct sch_wait_desc wait = {0};
    cn_status status = txn_stmt_begin(sys, true, &stmt);
    // Nothing else runs on this open, so no step waits.
    if (status == CN_OK) status = store_graph_create(sys, &wst, &wait, &src, 1);
    if (status == CN_WAIT) status = CN_ERR_INTERNAL;
    status = txn_stmt_end(sys, status);
    if (status == CN_OK) status = txn_commit_prepare(sys);
    struct ckpt_commit rec = {.txn = sys, .ckpt_path = true};
    if (status == CN_OK) {
        (void)ckpt_cycle(ckp, &rec);
        status = rec.status;
    }
    if (status == CN_COMMIT_UNKNOWN) {
        txn_abandon(sys);
    } else {
        txn_system_end(sys);
    }
    return status;
}

static void finish(struct ckpt *ckp, cn_status status)
{
    ckp->ended_status = status;
    os_mutex_lock(&ckp->queue_mutex);
    uint32_t number = ckp->started;
    os_mutex_unlock(&ckp->queue_mutex);
    atomic_store_explicit(&ckp->c1_ended, number, memory_order_release);
    atomic_store_explicit(&ckp->ended, number, memory_order_release);
    ckpt_word_wake(ckp, &ckp->c1_ended);
    ckpt_word_wake(ckp, &ckp->ended);
    ckpt_queue_kick(ckp);
}

/* Leadership, or false with wait armed until it changes hands. */
static bool lead_or_arm(struct ckpt *ckp, struct sch_wait_desc *wait)
{
    os_mutex_lock(&ckp->queue_mutex);
    uint32_t seen = atomic_load_explicit(&ckp->queue_word, memory_order_acquire);
    bool lead = ckpt_lead_try(ckp);
    os_mutex_unlock(&ckp->queue_mutex);
    if (!lead) sch_wait_arm(wait, &ckp->queue_word, seen);
    return lead;
}

static void lead_release(struct ckpt *ckp)
{
    os_mutex_lock(&ckp->queue_mutex);
    ckp->leading = false;
    os_mutex_unlock(&ckp->queue_mutex);
    ckpt_queue_kick(ckp);
}

/* Whether the requested reasons need C2 to C8: a commit's own request needs only C1, a repair none, a timer one a
 * non-empty log. */
static bool needs_cycle(const struct ckpt *ckp)
{
    uint32_t reasons = ckp->ckpt_reasons & ~(uint32_t)(CKPT_REASON_COMMIT | CKPT_REASON_REPAIR);
    if (reasons != CKPT_REASON_TIMER) return reasons != 0;
    return ckp->log.next_block > 0 && os_now_monotonic_ns() - ckp->last_ckpt_ns >= TIMER_NS;
}

enum sch_turn_result ckpt_task_turn(void *state, struct sch_wait_desc *wait, cn_status *status)
{
    struct ckpt *ckp = state;
    *status = CN_OK;
    for (;;) {
        if (ckp->ckpt_phase == PHASE_IDLE) {
            os_mutex_lock(&ckp->queue_mutex);
            uint32_t seen = atomic_load_explicit(&ckp->queue_word, memory_order_acquire);
            bool closing = ckp->closing;
            ckp->ckpt_reasons = ckp->requested;
            if (!closing && ckp->requested != 0) {
                ckp->requested = 0;
                ckp->started++;
            }
            os_mutex_unlock(&ckp->queue_mutex);
            if (closing) return SCH_DONE;
            if (ckp->ckpt_reasons == 0) {
                sch_wait_arm(wait, &ckp->queue_word, seen);
                return SCH_WAIT;
            }
            ckp->ckpt_phase = PHASE_C1;
        }
        if (ckp->ckpt_phase == PHASE_C1) {
            cn_status halt = ckpt_halted(ckp);
            if (halt != CN_OK) {
                ckp->ckpt_phase = PHASE_IDLE;
                finish(ckp, halt);
                continue;
            }
            // The repair and the upsert hold leadership, so neither runs beside a batch or C2's upsert.
            if (!lead_or_arm(ckp, wait)) return SCH_WAIT;
            cn_status got = repair_step(ckp);
            bool more = got == CN_OK && ckp->ckpt_reasons != CKPT_REASON_REPAIR;
            if (more) got = ckpt_seq_upsert(ckp);
            lead_release(ckp);
            if (more && got == CN_OK) got = c1_clean(ckp);
            if (!more || got != CN_OK || !needs_cycle(ckp)) {
                ckp->ckpt_phase = PHASE_IDLE;
                finish(ckp, got);
                continue;
            }
            os_mutex_lock(&ckp->queue_mutex);
            uint32_t number = ckp->started;
            os_mutex_unlock(&ckp->queue_mutex);
            atomic_store_explicit(&ckp->c1_ended, number, memory_order_release);
            ckpt_word_wake(ckp, &ckp->c1_ended);
            ckp->ckpt_phase = PHASE_C2;
        }
        if (!lead_or_arm(ckp, wait)) return SCH_WAIT;
        cn_status got = ckpt_halted(ckp);
        if (got == CN_OK) got = ckpt_cycle(ckp, nullptr);
        ckp->ckpt_phase = PHASE_IDLE;
        finish(ckp, got);
        // Still the leader: the commits that waited from C2 to C8 go now.
        ckpt_lead(ckp);
    }
}
