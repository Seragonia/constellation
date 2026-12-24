/* The checkpoint: the task's C1, then C2 to C8 holding leadership, alone or with a checkpoint-path commit. */
#include "ckpt_internal.h"

enum : uint32_t { CLEAN_PAGES = 64 };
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
    while (file.halted == CN_OK && file.dirty > CKPT_DIRTY_MAX && file.written - start < pool.frames_resident) {
        buf_clean_step(ckp->deps.buf, CLEAN_PAGES);
        buf_file_stats(ckp->deps.buf, ckp->deps.db_slot, &file);
    }
    // Dirty counts fall on submission, so finish the last batch before handing the file to C2.
    if (gate && file.halted == CN_OK) {
        buf_clean_step(ckp->deps.buf, 0);
        buf_file_stats(ckp->deps.buf, ckp->deps.db_slot, &file);
    }
    if (file.halted != CN_OK) ckpt_halt(ckp, file.halted);
    // A halt keeps the bit set with its status, so new writers fail instead of waiting.
    if (gate && ckpt_halted(ckp) == CN_OK) txn_begin_gate_set(ckp->txn, TXN_GATE_CKPT, false, CN_OK);
    return file.halted;
}

/* C3 under the exclusive freeze gate: R, the pins of the entry's transaction, the epoch advance and a new view. */
static void c3_capture(struct ckpt *ckp, struct fmt_root *next, const struct txn *pin_txn)
{
    const struct fmt_root *prev = &ckp->root;
    *next = *prev;
    next->generation = prev->generation + 1;
    next->meta = bt_tree_ref(&ckp->meta.tree);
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

/* C4 to C7. A failed C6 write may still have landed, so recovery decides the outcome of any failure. No checkpoint runs
 * while a repair is pending, so both slots hold the newest root and C6 writes slot A. */
static cn_status c4_c7(struct ckpt *ckp, const struct fmt_root *next)
{
    cn_status status = buf_flush_gen(ckp->deps.buf, ckp->deps.db_slot, next->epoch);
    if (status == CN_OK) status = os_file_sync(ckp->deps.file);
    if (status != CN_OK) return status;
    status = ckpt_root_write(ckp->deps.sch, ckp->deps.file, 0, next, ckp->buffers[0], ckp->slot_bytes);
    if (status != CN_OK) return status;
    return ckpt_root_write(ckp->deps.sch, ckp->deps.file, 1, next, ckp->buffers[0], ckp->slot_bytes);
}

/* Holding leadership: the retry of R10 step 4, in which the slot that missed the root gets it. A failure keeps the
 * repair pending and halts nothing, because the other slot holds the root. */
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
    ckp->slot_epoch[0] = ckp->slot_epoch[1] = next->epoch;
    os_mutex_unlock(&ckp->queue_mutex);
    ckpt_pin_views(ckp);
    log_restart(&ckp->log, next->log_epoch);
    ckp->last_ckpt_ns = os_now_monotonic_ns();
    atomic_store_explicit(&ckp->timer_due_ns, 0, memory_order_release);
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

void ckpt_set_events(struct ckpt *ckp, struct base_events *events)
{
    atomic_store_explicit(&ckp->events, events, memory_order_release);
}

/* CHECKPOINT at C1's start and at the end: the file's dirty pages, its pages written since C1, and the microseconds. */
static void checkpoint_event(struct ckpt *ckp, bool start, cn_status status)
{
    struct base_events *events = atomic_load_explicit(&ckp->events, memory_order_acquire);
    struct buf_file_stats file;
    buf_file_stats(ckp->deps.buf, ckp->deps.db_slot, &file);
    const uint64_t now = os_now_monotonic_ns();
    // Kept even when no ring is set: the ring may be set while this checkpoint runs, and its end event needs its own
    // start.
    if (start) {
        ckp->run_start_ns = now;
        ckp->run_start_written = file.written;
    }
    if (events == nullptr) return;
    struct base_event event = {
        .version = 1,
        .kind = BASE_EVENT_CHECKPOINT,
        .outcome = (uint16_t)status,
        .time_ns = now,
        .counters = {file.dirty, file.written - ckp->run_start_written, (now - ckp->run_start_ns) / 1000}};
    base_event_emit(events, &event);
}

static void finish(struct ckpt *ckp, cn_status status)
{
    checkpoint_event(ckp, false, status);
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

/* Whether the requested reasons need C2 to C8. A commit's own request needs only C1, a repair needs none, and a timer
 * request needs a non-empty log. */
static bool needs_cycle(const struct ckpt *ckp)
{
    uint32_t reasons = ckp->ckpt_reasons & ~(uint32_t)(CKPT_REASON_COMMIT | CKPT_REASON_REPAIR);
    if (reasons != CKPT_REASON_TIMER) return reasons != 0;
    return atomic_load_explicit(&ckp->timer_due_ns, memory_order_acquire) != 0 &&
           os_now_monotonic_ns() - ckp->last_ckpt_ns >= CKPT_TIMER_NS;
}

void ckpt_test_hold(struct ckpt *ckp, bool hold)
{
    os_mutex_lock(&ckp->queue_mutex);
    ckp->hold = hold;
    os_mutex_unlock(&ckp->queue_mutex);
    if (!hold) ckpt_queue_kick(ckp);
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
            uint64_t due = ckp->hold ? 0 : atomic_load_explicit(&ckp->timer_due_ns, memory_order_acquire);
            uint64_t now = due != 0 ? os_now_monotonic_ns() : 0;
            if (due != 0 && now >= due) {
                ckp->requested |= CKPT_REASON_TIMER;
                // A checkpoint that fails leaves the log as it was: the next try comes a period later.
                due = now + CKPT_TIMER_NS;
                atomic_store_explicit(&ckp->timer_due_ns, due, memory_order_release);
            }
            ckp->ckpt_reasons = ckp->hold ? 0 : ckp->requested;
            if (!closing && ckp->ckpt_reasons != 0) {
                ckp->requested = 0;
                ckp->started++;
            }
            os_mutex_unlock(&ckp->queue_mutex);
            if (closing) return SCH_DONE;
            if (ckp->ckpt_reasons == 0) {
                sch_wait_arm_until(wait, &ckp->queue_word, seen, due);
                return SCH_WAIT;
            }
            ckp->ckpt_phase = PHASE_C1;
            checkpoint_event(ckp, true, CN_OK);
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

enum : uint32_t { RELEASE_RUNS = 64, RELEASE_VIEWS = MEM_SLAB_BYTES / sizeof(uint64_t) };

/* The older epoch of the two root slots. No durable root reaches a run freed at or before it. */
static uint64_t durable_epoch(struct ckpt *ckp)
{
    os_mutex_lock(&ckp->queue_mutex);
    uint64_t epoch = ckp->slot_epoch[0] < ckp->slot_epoch[1] ? ckp->slot_epoch[0] : ckp->slot_epoch[1];
    os_mutex_unlock(&ckp->queue_mutex);
    return epoch;
}

bool ckpt_release_due(struct ckpt *ckp)
{
    return durable_epoch(ckp) > atomic_load_explicit(&ckp->released_epoch, memory_order_acquire);
}

void ckpt_space_check(struct ckpt *ckp, bool any, uint32_t *ticket)
{
    // Freed pages come back only after checkpoints, so waiting for the timer would grow the file by all of them. Half
    // the free pages leaves the writes room while the checkpoint runs.
    const uint64_t freed = bt_meta_freed_pages(&ckp->meta);
    uint64_t mark = atomic_load_explicit(&ckp->space_mark, memory_order_relaxed);
    uint64_t room = sm_free_pages(ckp->sm);
    if (room < CKPT_SPACE_PAGES) room = CKPT_SPACE_PAGES;
    if (any) room = 0;
    uint32_t asked = 0;
    if (2 * (freed - mark) > room &&
        atomic_compare_exchange_strong_explicit(&ckp->space_mark, &mark, freed, memory_order_relaxed,
                                                memory_order_relaxed) &&
        ckpt_request(ckp, CKPT_REASON_SPACE, &asked) == CN_OK)
        *ticket = asked;
}

static cn_status pass_end(struct ckpt *ckp, struct ckpt_release *pass, cn_status status)
{
    pass->open = false;
    atomic_store_explicit(&ckp->released_epoch, pass->epoch, memory_order_release);
    return status == CN_OK ? CN_EOF : status;
}

/* The first rows of KS_STATUS whose commits are before end, in id order: keys and ids, at most BT_EDIT_ROWS. */
static cn_status status_rows(struct ckpt *ckp, uint64_t end, uint8_t keys[][TXN_STATUS_KEY_BYTES], uint64_t *ids,
                             uint32_t *n)
{
    uint8_t low[TXN_STATUS_KEY_BYTES];
    txn_status_key(low, 0);
    bt_cursor cur;
    *n = 0;
    cn_status status = bt_seek(&cur, ckp->deps.buf, ckp->sm, &ckp->meta.tree, (cn_slice){low, sizeof low}, BT_GE);
    while (status == CN_OK && *n < BT_EDIT_ROWS) {
        cn_slice key, val;
        bool lob = false;
        struct fmt_status_row row;
        status = bt_entry(&cur, &key, &val, &lob);
        if (status != CN_OK || key.len != sizeof low || memcmp(key.ptr, low, 2) != 0) break;
        base_cursor vcur = {val.ptr, val.ptr + val.len};
        if (lob || !fmt_status_row_decode(&vcur, &row)) {
            status = CN_ERR_CORRUPT_PAGE;
            break;
        }
        if (row.csn >= end) break;
        memcpy(keys[*n], key.ptr, sizeof low);
        ids[(*n)++] = base_be64(key.ptr + 2);
        status = bt_next(&cur);
    }
    bt_cursor_close(&cur);
    return status == CN_EOF ? CN_OK : status;
}

/* Deletes the oldest rows that no version in the delta and no token within the outcome window needs, or walks the
 * delta one step further to learn which those are. */
static cn_status status_trim_step(struct ckpt *ckp, struct ckpt_release *pass, struct sch_wait_desc *wait, bool *done)
{
    uint8_t keys[BT_EDIT_ROWS][TXN_STATUS_KEY_BYTES];
    uint64_t ids[BT_EDIT_ROWS];
    uint32_t n = 0, gone = 0;
    os_mutex_lock(&ckp->queue_mutex);
    const uint64_t csn = ckp->root.ckpt_csn;
    const bool held = ckp->root.floor_hold_csn != 0;
    os_mutex_unlock(&ckp->queue_mutex);
    if (!held && csn > CKPT_FLOOR_HOLD) CN_TRY(status_rows(ckp, csn - CKPT_FLOOR_HOLD, keys, ids, &n));
    *done = n == 0;
    if (*done) return CN_OK;
    while (gone < n && ids[gone] < ckp->trim_end) gone++;
    if (gone != 0) {
        // Before the rows go: a lookup that misses its row finds the floor above it.
        CN_TRY(ckpt_outcome_floor_raise(ckp, ids[gone - 1]));
        return bt_meta_rows_delete(&ckp->meta, ckp->sm, &pass->edit, keys[0], TXN_STATUS_KEY_BYTES, gone, wait);
    }
    if (pass->walk_gen == 0) {
        const uint64_t gen = atomic_load_explicit(&ckp->fold_gen, memory_order_acquire) + 1;
        uint64_t bytes = 0, cap = 0;
        store_delta_size(ckp->store, &bytes, &cap);
        // A delta above its cap is about to be drained, and one that was not trimmed since the last walk still holds
        // what stopped it.
        *done = bytes > cap || gen == ckp->trim_gen;
        if (*done) return CN_OK;
        pass->walk = (struct txn_delta_walk){0};
        pass->walk_gen = gen;
    }
    bool walked = false;
    CN_TRY(txn_delta_walk_step(ckp->txn, &pass->walk, &walked));
    *done = pass->walk.oldest <= ids[0];
    if (!walked && !*done) return CN_OK;
    ckp->trim_end = pass->walk.oldest;
    ckp->trim_gen = pass->walk_gen;
    pass->walk_gen = 0;
    return CN_OK;
}

cn_status ckpt_release_step(struct ckpt *ckp, const struct run_ctx *ctx, struct ckpt_release *pass,
                            struct sch_wait_desc *wait)
{
    if (!pass->open) {
        pass->epoch = durable_epoch(ckp);
        pass->owner_end = txn_counter_next(ckp->txn, FMT_SEQ_STAGING_OWNER);
        pass->at = (struct bt_release_pos){0};
        pass->walk_gen = 0;
        pass->released = false;
        pass->open = true;
    }
    if (pass->released) {
        bool done = false;
        cn_status status =
            bt_meta_sweep_step(&ckp->meta, ckp->sm, &pass->edit, ckp->staging_floor, pass->owner_end, wait, &done);
        if (status == CN_OK && done) status = status_trim_step(ckp, pass, wait, &done);
        if (status == CN_WAIT || (status == CN_OK && !done)) return status;
        return pass_end(ckp, pass, status);
    }
    mem_slab views = {0};
    cn_status status = mem_slab_get(ctx->runtime, ctx->account, &views);
    if (status == CN_OK) {
        uint32_t n = txn_view_epochs(ckp->txn, views.ptr, RELEASE_VIEWS);
        // A full slab may have left out a view that still reads a freed run, so the pass ends and releases nothing
        // more.
        if (n < RELEASE_VIEWS)
            status = bt_meta_release_from(&ckp->meta, ckp->sm, &pass->edit, pass->epoch, views.ptr, n, RELEASE_RUNS,
                                          &pass->at, wait);
        else
            pass->at.set = false;
        mem_slab_put(ctx->runtime, ctx->account, views);
    }
    if (status == CN_WAIT) return status;
    if (status != CN_OK) return pass_end(ckp, pass, status);
    pass->released = !pass->at.set;
    return CN_OK;
}
