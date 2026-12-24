/* The commit queue, the leader (P1 to P7), the two tasks, pins and commit outcomes. */
#include "ckpt_internal.h"

enum : uint8_t { PHASE_NEW, PHASE_REPAIR, PHASE_C1, PHASE_LOG_FULL, PHASE_QUEUED };

void ckpt_word_wake(struct ckpt *ckp, _Atomic uint32_t *word)
{
    sch_wake(ckp->deps.sch, word);
    os_unpark_all(word);
}

void ckpt_queue_kick(struct ckpt *ckp)
{
    atomic_fetch_add_explicit(&ckp->queue_word, 1, memory_order_release);
    ckpt_word_wake(ckp, &ckp->queue_word);
}

bool ckpt_lead_try(struct ckpt *ckp)
{
    if (ckp->leading) return false;
    ckp->leading = true;
    return true;
}

static struct ckpt_commit *entry_at(const struct ckpt *ckp, uint32_t nth)
{
    return ckp->ring[(ckp->ring_head + nth) % ckp->ring_cap];
}

/* Holding leadership: removes the first n entries, then sets each done with the status already in it. */
static void ckpt_queue_pop(struct ckpt *ckp, uint32_t n)
{
    os_mutex_lock(&ckp->queue_mutex);
    for (uint32_t ent = 0; ent < n; ent++) ckp->wake[ent] = entry_at(ckp, ent);
    ckp->ring_head = (ckp->ring_head + n) % ckp->ring_cap;
    ckp->ring_count -= n;
    os_mutex_unlock(&ckp->queue_mutex);
    for (uint32_t ent = 0; ent < n; ent++) {
        atomic_store_explicit(&ckp->wake[ent]->done, 1, memory_order_release);
        ckpt_word_wake(ckp, &ckp->wake[ent]->done);
    }
}

/* A halted engine: every queued entry fails, one with a csn as unknown. */
static void fail_queued(struct ckpt *ckp)
{
    os_mutex_lock(&ckp->queue_mutex);
    uint32_t n = ckp->ring_count < CKPT_GROUP_MAX ? ckp->ring_count : CKPT_GROUP_MAX;
    os_mutex_unlock(&ckp->queue_mutex);
    for (uint32_t ent = 0; ent < n; ent++) {
        struct ckpt_commit *rec = entry_at(ckp, ent);
        rec->status = rec->csn != 0 ? CN_COMMIT_UNKNOWN : CN_ERR_IO_HALTED;
    }
    ckpt_queue_pop(ckp, n);
}

/* Rule 3: the slot's halt, from a cleaner write, becomes the engine's. */
cn_status ckpt_halt_check(struct ckpt *ckp)
{
    struct buf_file_stats stats;
    buf_file_stats(ckp->deps.buf, ckp->deps.db_slot, &stats);
    if (stats.halted != CN_OK) ckpt_halt(ckp, stats.halted);
    return ckpt_halted(ckp);
}

/* The KS_TREEDIR rows of the trees txn built, the last one publishing their staging owner (07-mvcc.md, "Index and
 * constraint builds"). */
static cn_status trees_install(struct ckpt *ckp, struct txn *txn, mem_account account, bool *installed)
{
    uint64_t owner = 0, n_trees = 0;
    txn_tree_fn *tree = nullptr;
    void *ctx = nullptr;
    txn_publish_get(txn, &owner, &n_trees, &tree, &ctx);
    const struct txn_rebuild *build = txn_rebuild_get(txn);
    uint64_t total = n_trees + (build ? build->n_trees : 0);
    for (uint64_t nth = 0; nth < total; nth++) {
        uint16_t tag = 0;
        uint64_t graph = 0, index = 0;
        struct fmt_tree_ref ref;
        if (nth < n_trees) {
            CN_TRY(tree(ctx, nth, &tag, &graph, &index, &ref));
        } else {
            uint64_t i = nth - n_trees;
            tag = build->trees[i].tag;
            graph = build->trees[i].graph;
            index = build->trees[i].index;
            ref = build->trees[i].ref;
            // A rewrite may leave no row: the entry then names no tree.
            if (ref.root.page_id == 0) ref = (struct fmt_tree_ref){0};
        }
        uint8_t key[2 + 2 + 8 + 8] = {FMT_KS_TREEDIR >> 8, FMT_KS_TREEDIR & 0xFF, (uint8_t)(tag >> 8), (uint8_t)tag};
        uint8_t val[64];
        base_put_be64(key + 4, graph);
        base_put_be64(key + 12, index);
        base_wcursor vout = {val, val + sizeof val};
        if (!fmt_tree_ref_encode(&ref, &vout)) return CN_ERR_INTERNAL;
        const cn_slice k = {key, sizeof key}, v = {val, (size_t)(vout.p - val)};
        if (nth + 1 < total)
            CN_TRY(ckpt_edit_put(ckp, &ckp->lead_edit, SM_MAINTENANCE, account, &ckp->meta.tree, k, v, BT_PUT_UPSERT));
        else
            CN_TRY(ckpt_edit_put_owned(ckp, &ckp->lead_edit, account, &ckp->meta.tree, k, v, owner));
        *installed = true;
    }
    return CN_OK;
}

cn_status ckpt_entry_prepare(struct ckpt *ckp, struct txn *txn, mem_account account)
{
    uint64_t csn = ckp->next_csn + 1;
    CN_TRY(txn_validate_final(txn, csn));
    struct txn_rebuild *build = txn_rebuild_get(txn);
    if (build) {
        CN_TRY(txn_rebuild_fence(txn, true));
        // Freeze the readers of the old directory before the first copy-on-write directory change.
        sch_gate_freeze(&ckp->gate);
        buf_epoch_advance(ckp->deps.buf, ckp->deps.db_slot);
        txn_view_publish(ckp->txn, buf_epoch(ckp->deps.buf, ckp->deps.db_slot));
        sch_gate_release(&ckp->gate);
    }
    bool installed = build != nullptr;
    cn_status status = build ? store_rebuild_trim(txn) : CN_OK;
    if (status == CN_OK) status = trees_install(ckp, txn, account, &installed);
    for (uint32_t i = 0; build && status == CN_OK && i < build->n_runs; i++)
        status = ckpt_retire_run(ckp, account, &build->runs[i]);
    const struct fmt_status_row row = {.csn = csn, .nonce = txn_nonce(txn)};
    if (status == CN_OK) status = ckpt_status_put(ckp, &ckp->lead_edit, account, txn_id(txn), &row);
    if (status != CN_OK && installed) {
        // No root may ever hold a part of the trees, and the rollback leaves their pages to the next open.
        ckpt_halt(ckp, status);
        (void)txn_publish_set(txn, 0, 0, nullptr, nullptr);
    }
    CN_TRY(status);
    ckp->next_csn = csn;
    txn_committing(txn, csn);
    return CN_OK;
}

struct encoder {
    struct log_batch *batch;
    uint32_t crc;
    cn_status status;
};

static void put_bytes(struct encoder *enc, const uint8_t *bytes, uint64_t n)
{
    enc->crc = base_crc32c(enc->crc, bytes, n);
    if (enc->status == CN_OK) enc->status = log_batch_append(enc->batch, (cn_slice){bytes, n});
}

static void put_record(struct encoder *enc, const struct fmt_log_record *rec)
{
    uint8_t head[LOG_HEAD_MAX];
    base_wcursor out = {head, head + sizeof head};
    if (!fmt_log_record_encode(rec, &out)) {
        if (enc->status == CN_OK) enc->status = CN_ERR_INTERNAL;
        return;
    }
    put_bytes(enc, head, (uint64_t)(out.p - head));
}

/* A failed redo read moves nothing, so there is one retry at the same place. */
static cn_status redo_next(struct txn_redo_iter *iter, struct txn_redo_rec *rec)
{
    cn_status status = txn_redo_iter_next(iter, rec);
    return status == CN_ERR_IO ? txn_redo_iter_next(iter, rec) : status;
}

static cn_status redo_value(struct encoder *enc, struct txn_redo_iter *iter, uint64_t len)
{
    uint8_t chunk[1024];
    for (uint64_t left = len; left > 0;) {
        uint32_t got = 0;
        cn_status status = txn_redo_iter_value(iter, chunk, sizeof chunk, &got);
        if (status == CN_ERR_IO) status = txn_redo_iter_value(iter, chunk, sizeof chunk, &got);
        CN_TRY(status);
        if (got == 0 || got > left) return CN_ERR_CORRUPT_TEMP;
        put_bytes(enc, chunk, got);
        left -= got;
    }
    return enc->status;
}

/* P4 for one transaction: TXN_BEGIN, its redo list, then TXN_COMMIT with the checksum of everything before its own
 * field. */
static cn_status encode_txn(struct ckpt *ckp, struct encoder *enc, struct txn *txn, uint64_t csn)
{
    enc->crc = 0;
    put_record(enc,
               &(struct fmt_log_record){.type = FMT_REC_TXN_BEGIN, .txn_id = txn_id(txn), .nonce = txn_nonce(txn)});
    struct txn_redo_iter *iter = &ckp->redo;
    CN_TRY(txn_redo_iter_open(txn, iter));
    uint64_t changes = 0;
    cn_status status = CN_OK;
    while (status == CN_OK && enc->status == CN_OK) {
        struct txn_redo_rec rec;
        status = redo_next(iter, &rec);
        if (status != CN_OK) break;
        struct fmt_log_record out = {.type = rec.op, .key = rec.key};
        if (rec.op == FMT_REC_SEQ) {
            // The value in RAM now is above every value this transaction took.
            out.seq = rec.seq;
            out.graph = rec.graph;
            status = ckpt_seq_peek(ckp, rec.seq, rec.graph, &out.next);
        } else {
            changes++;
            out.delta = rec.delta;
            out.value_len = rec.op == FMT_REC_PUT ? rec.val_len : 0;
        }
        if (status == CN_OK) put_record(enc, &out);
        if (status == CN_OK && rec.op == FMT_REC_PUT) status = redo_value(enc, iter, rec.val_len);
    }
    txn_redo_iter_close(iter);
    if (status != CN_EOF) return status != CN_OK ? status : enc->status;
    struct fmt_log_record commit = {
        .type = FMT_REC_TXN_COMMIT, .txn_id = txn_id(txn), .csn = csn, .n_changes = changes};
    uint8_t head[FMT_TXN_COMMIT_BYTES];
    base_wcursor out = {head, head + sizeof head};
    if (!fmt_log_record_encode(&commit, &out)) return CN_ERR_INTERNAL;
    commit.txn_crc = base_crc32c(enc->crc, head, FMT_TXN_COMMIT_BYTES - sizeof(uint32_t));
    out = (base_wcursor){head, head + sizeof head};
    if (!fmt_log_record_encode(&commit, &out)) return CN_ERR_INTERNAL;
    if (enc->status == CN_OK) enc->status = log_batch_append(enc->batch, (cn_slice){head, sizeof head});
    return enc->status;
}

/* P4 to P6 for the n transactions that P3 gave csns. P7 is the caller's pop. */
static void write_group(struct ckpt *ckp, uint32_t n, uint64_t bytes, uint32_t reserved)
{
    struct encoder enc = {.batch = &ckp->batch};
    cn_status status = log_batch_begin(&ckp->log, &ckp->batch, bytes, reserved);
    bool begun = status == CN_OK;
    for (uint32_t txn = 0; txn < n && status == CN_OK; txn++)
        status = encode_txn(ckp, &enc, ckp->committing[txn], ckp->committing_recs[txn]->csn);
    uint64_t sync_start = os_now_monotonic_ns();
    if (status == CN_OK) {
        status = log_batch_write_sync(&ckp->batch);
    } else if (begun) {
        log_batch_abort(&ckp->batch);
    }
    uint64_t sync_ns = os_now_monotonic_ns() - sync_start;
    if (status == CN_OK) {
        txn_publish(ckp->txn, ckp->committing, n);
        atomic_store_explicit(&ckp->published, ckp->next_csn, memory_order_release);
    } else {
        ckpt_halt(ckp, status == CN_ERR_IO_HALTED ? CN_ERR_IO : status);
    }
    for (uint32_t txn = 0; txn < n; txn++) {
        ckp->committing_recs[txn]->status = status == CN_OK ? CN_OK : CN_COMMIT_UNKNOWN;
        ckp->committing_recs[txn]->sync_ns = sync_ns;
    }
}

/* P3 over the head of the queue while its entries fit in one batch, then P4 to P7. */
static void lead_batch(struct ckpt *ckp)
{
    os_mutex_lock(&ckp->queue_mutex);
    uint32_t avail = ckp->ring_count;
    os_mutex_unlock(&ckp->queue_mutex);
    uint32_t taken = 0, n = 0, reserved = 0;
    uint64_t bytes = 0;
    for (; taken < avail && n < CKPT_GROUP_MAX; taken++) {
        struct ckpt_commit *rec = entry_at(ckp, taken);
        if (rec->ckpt_path || reserved + rec->blocks > ckp->log.batch_blocks_max) break;
        if (rec->epoch_tag != (uint32_t)ckp->log.epoch) {
            // Reserved before a checkpoint restarted the run.
            cn_status status = log_reserve(&ckp->log, rec->blocks, &rec->epoch_tag);
            if (status != CN_OK) {
                if (taken > 0) break;
                if (rec->ticket != 0 && ckp->ended_status != CN_OK)
                    status = ckp->ended_status;
                else
                    status = ckpt_request(ckp, CKPT_REASON_LOG, &rec->ticket);
                if (status == CN_OK) break;
                rec->status = status;
                continue;
            }
        }
        cn_status status = ckpt_halt_check(ckp);
        if (status == CN_OK) status = ckpt_entry_prepare(ckp, rec->txn, MEM_ACC_RES_COMMIT);
        if (status != CN_OK) {
            log_unreserve(&ckp->log, rec->blocks, rec->epoch_tag);
            rec->status = status;
            if (ckpt_halted(ckp) == CN_OK) continue;
            taken++;
            break;
        }
        rec->csn = ckp->next_csn;
        ckp->committing[n] = rec->txn;
        ckp->committing_recs[n++] = rec;
        reserved += rec->blocks;
        bytes += txn_log_bytes(rec->txn);
    }
    if (n > 0 && ckpt_halted(ckp) == CN_OK) {
        write_group(ckp, n, bytes, reserved);
    } else {
        for (uint32_t txn = 0; txn < n; txn++) ckp->committing_recs[txn]->status = CN_COMMIT_UNKNOWN;
    }
    ckpt_queue_pop(ckp, taken);
    uint32_t ticket = 0;
    if (2 * (uint64_t)ckp->log.next_block > ckp->log.log_blocks) (void)ckpt_request(ckp, CKPT_REASON_LOG, &ticket);
    // The first batch of the log starts the timer; the release of leadership wakes the task to arm its wait.
    uint64_t none = 0;
    if (ckp->log.next_block > 0)
        atomic_compare_exchange_strong_explicit(&ckp->timer_due_ns, &none, ckp->last_ckpt_ns + CKPT_TIMER_NS,
                                                memory_order_acq_rel, memory_order_relaxed);
}

/* Under queue_mutex: the head entry, unless it waits for the checkpoint its re-reservation asked for. */
static struct ckpt_commit *ready_head(struct ckpt *ckp)
{
    if (ckp->ring_count == 0) return nullptr;
    struct ckpt_commit *head = entry_at(ckp, 0);
    uint32_t ended = atomic_load_explicit(&ckp->ended, memory_order_acquire);
    return head->ticket == 0 || ckpt_reached(ended, head->ticket) ? head : nullptr;
}

void ckpt_lead(struct ckpt *ckp)
{
    for (;;) {
        os_mutex_lock(&ckp->queue_mutex);
        struct ckpt_commit *head = ready_head(ckp);
        if (head == nullptr) ckp->leading = false;
        os_mutex_unlock(&ckp->queue_mutex);
        if (head == nullptr) {
            ckpt_queue_kick(ckp);
            return;
        }
        if (ckpt_halt_check(ckp) != CN_OK) {
            fail_queued(ckp);
        } else if (head->ckpt_path) {
            (void)ckpt_cycle(ckp, head);
            ckpt_queue_pop(ckp, 1);
        } else {
            lead_batch(ckp);
        }
    }
}

static enum sch_turn_result leader_turn(void *state, struct sch_wait_desc *wait, cn_status *status)
{
    struct ckpt *ckp = state;
    *status = CN_OK;
    os_mutex_lock(&ckp->queue_mutex);
    uint32_t seen = atomic_load_explicit(&ckp->queue_word, memory_order_acquire);
    bool closing = ckp->closing;
    bool lead = !closing && ready_head(ckp) != nullptr && ckpt_lead_try(ckp);
    os_mutex_unlock(&ckp->queue_mutex);
    if (closing) return SCH_DONE;
    if (!lead) {
        sch_wait_arm(wait, &ckp->queue_word, seen);
        return SCH_WAIT;
    }
    ckpt_lead(ckp);
    return SCH_AGAIN;
}

cn_status ckpt_tasks_start(struct ckpt *ckp)
{
    CN_TRY(mem_slab_get(ckp->deps.mem, MEM_ACC_FIXED, &ckp->queue_slab));
    for (uint32_t slab = 0; slab < 2; slab++) {
        CN_TRY(mem_slab_get(ckp->deps.mem, MEM_ACC_FIXED, &ckp->commit_slab[slab]));
        memset(ckp->commit_slab[slab].ptr, 0, MEM_SLAB_BYTES);
    }
    ckp->ring = (struct ckpt_commit **)ckp->queue_slab.ptr;
    ckp->ring_cap = MEM_SLAB_BYTES / sizeof(struct ckpt_commit *);
    CN_TRY(sch_owner_open(ckp->deps.sch, SCH_TICKETS_DEFAULT, nullptr, &ckp->owner));
    struct sch_task *leader = nullptr, *checkpoint = nullptr;
    CN_TRY(sch_task_spawn(ckp->deps.sch, ckp->owner, SCH_CLASS_COMMIT_LEADER, leader_turn, ckp, &leader));
    return sch_task_spawn(ckp->deps.sch, ckp->owner, SCH_CLASS_CHECKPOINT, ckpt_task_turn, ckp, &checkpoint);
}

void ckpt_tasks_stop(struct ckpt *ckp)
{
    if (ckp->owner != nullptr) {
        os_mutex_lock(&ckp->queue_mutex);
        ckp->closing = true;
        os_mutex_unlock(&ckp->queue_mutex);
        ckpt_queue_kick(ckp);
        sch_owner_close(ckp->deps.sch, ckp->owner);
        ckp->owner = nullptr;
    }
    ckp->ring = nullptr;
    if (ckp->queue_slab.ptr != nullptr) mem_slab_put(ckp->deps.mem, MEM_ACC_FIXED, ckp->queue_slab);
    ckp->queue_slab = (mem_slab){0};
    for (uint32_t slab = 0; slab < 2; slab++) {
        if (ckp->commit_slab[slab].ptr != nullptr) mem_slab_put(ckp->deps.mem, MEM_ACC_FIXED, ckp->commit_slab[slab]);
        ckp->commit_slab[slab] = (mem_slab){0};
    }
}

cn_status ckpt_request(struct ckpt *ckp, uint32_t reason, uint32_t *ticket)
{
    *ticket = 0;
    if (ckp->ring == nullptr) return CN_ERR_NOT_ALLOWED;
    if (ckpt_halted(ckp) != CN_OK) return CN_ERR_IO_HALTED;
    os_mutex_lock(&ckp->queue_mutex);
    ckp->requested |= reason;
    *ticket = ckp->started + 1;
    os_mutex_unlock(&ckp->queue_mutex);
    ckpt_queue_kick(ckp);
    return CN_OK;
}

cn_status ckpt_wait(struct ckpt *ckp, uint32_t ticket, struct sch_wait_desc *wait, cn_status *ended)
{
    uint32_t seen = atomic_load_explicit(&ckp->ended, memory_order_acquire);
    if (ckpt_reached(seen, ticket)) {
        *ended = ckp->ended_status;
        return CN_OK;
    }
    sch_wait_arm(wait, &ckp->ended, seen);
    return CN_WAIT;
}

/* CN_OK once word has reached ticket. Otherwise a host thread parks and looks again, while a worker gets CN_WAIT with
 * wait armed. */
static cn_status await(_Atomic uint32_t *word, uint32_t ticket, struct sch_wait_desc *wait)
{
    for (;;) {
        uint32_t seen = atomic_load_explicit(word, memory_order_acquire);
        if (ckpt_reached(seen, ticket)) return CN_OK;
        if (wait != nullptr) {
            sch_wait_arm(wait, word, seen);
            return CN_WAIT;
        }
        os_park(word, seen, 1000);
    }
}

static bool pin_ops_of(struct ckpt *ckp, const struct txn *txn, bool remove)
{
    bool found = false;
    os_mutex_lock(&ckp->queue_mutex);
    for (uint32_t op = 0; op < ckp->n_pin_ops;) {
        if (ckp->pin_ops[op].txn != txn) {
            op++;
            continue;
        }
        found = true;
        if (!remove) break;
        ckp->pin_ops[op] = ckp->pin_ops[--ckp->n_pin_ops];
    }
    os_mutex_unlock(&ckp->queue_mutex);
    return found;
}

static struct ckpt_commit *commit_at(struct ckpt *ckp, uint32_t index)
{
    return (struct ckpt_commit *)ckp->commit_slab[index / CKPT_COMMITS_PER_SLAB].ptr + index % CKPT_COMMITS_PER_SLAB;
}

/* txn's record, or a fresh one. There is one per transaction, and there are more records than table entries. */
static struct ckpt_commit *commit_of(struct ckpt *ckp, struct txn *txn)
{
    uint32_t slot = CKPT_COMMITS, free_at = CKPT_COMMITS;
    os_mutex_lock(&ckp->queue_mutex);
    for (uint32_t index = 0; index < CKPT_COMMITS && slot == CKPT_COMMITS; index++) {
        const struct txn *owner = commit_at(ckp, index)->txn;
        if (owner == txn) slot = index;
        if (owner == nullptr && free_at == CKPT_COMMITS) free_at = index;
    }
    bool fresh = slot == CKPT_COMMITS;
    if (fresh) slot = free_at;
    CN_ASSERT(slot < CKPT_COMMITS);
    struct ckpt_commit *rec = commit_at(ckp, slot);
    if (fresh) *rec = (struct ckpt_commit){.txn = txn, .start_ns = os_now_monotonic_ns()};
    os_mutex_unlock(&ckp->queue_mutex);
    return rec;
}

static cn_status commit_end(struct ckpt *ckp, struct ckpt_commit *rec, cn_status status, struct cn_commit_info *out)
{
    CN_ASSERT(status < 800 || status >= 900);
    if (out != nullptr && status == CN_OK) {
        out->csn = rec->csn;
        out->log_bytes = rec->ckpt_path ? 0 : txn_log_bytes(rec->txn);
        out->sync_us = rec->sync_ns / 1000;
        uint64_t total = (os_now_monotonic_ns() - rec->start_ns) / 1000;
        out->queue_wait_us = total > out->sync_us ? total - out->sync_us : 0;
    }
    (void)pin_ops_of(ckp, rec->txn, true);
    os_mutex_lock(&ckp->queue_mutex);
    rec->txn = nullptr;
    os_mutex_unlock(&ckp->queue_mutex);
    return status;
}

/* P1: a pending repair first, then the path, then the blocks on the log path. A full run asks for a checkpoint. */
static cn_status choose_path(struct ckpt *ckp, struct ckpt_commit *rec)
{
    if (rec->phase == PHASE_NEW && atomic_load(&ckp->repair_pending)) {
        CN_TRY(ckpt_request(ckp, CKPT_REASON_REPAIR, &rec->ticket));
        rec->phase = PHASE_REPAIR;
        return CN_OK;
    }
    // A repair that is still pending after its retry fails the commit: no log block is written before it ends.
    if (atomic_load(&ckp->repair_pending)) return CN_ERR_DISK_FULL;
    CN_TRY(txn_commit_prepare(rec->txn));
    uint64_t owner = 0, n_trees = 0;
    txn_tree_fn *tree = nullptr;
    void *ctx = nullptr;
    txn_publish_get(rec->txn, &owner, &n_trees, &tree, &ctx);
    uint64_t bytes = txn_log_bytes(rec->txn);
    rec->ckpt_path = bytes > ckp->batch_payload_max || owner != 0 || n_trees != 0 || pin_ops_of(ckp, rec->txn, false);
    if (rec->ckpt_path) {
        // Its C1 runs first, so its C2 to C8 meet few dirty pages.
        rec->phase = ckpt_request(ckp, CKPT_REASON_COMMIT, &rec->ticket) == CN_OK ? PHASE_C1 : PHASE_QUEUED;
        return CN_OK;
    }
    rec->blocks = (uint32_t)((bytes + 16 + LOG_PAYLOAD_BYTES - 1) / LOG_PAYLOAD_BYTES);
    cn_status status = log_reserve(&ckp->log, rec->blocks, &rec->epoch_tag);
    if (status == CN_ERR_LOG_FULL) {
        CN_TRY(ckpt_request(ckp, CKPT_REASON_LOG, &rec->ticket));
        rec->phase = PHASE_LOG_FULL;
        return CN_OK;
    }
    rec->phase = PHASE_QUEUED;
    return status;
}

static void enqueue(struct ckpt *ckp, struct ckpt_commit *rec, bool owned)
{
    rec->ticket = 0;
    os_mutex_lock(&ckp->queue_mutex);
    CN_ASSERT(ckp->ring_count < ckp->ring_cap);
    ckp->ring[(ckp->ring_head + ckp->ring_count) % ckp->ring_cap] = rec;
    ckp->ring_count++;
    // A worker with the first small commit can lead one group without parking and waking the leader task.
    bool lead =
        owned && !rec->ckpt_path && rec->blocks == 1 && ckp->ring_count == 1 && !ckp->closing && ckpt_lead_try(ckp);
    os_mutex_unlock(&ckp->queue_mutex);
    if (lead) {
        lead_batch(ckp);
        os_mutex_lock(&ckp->queue_mutex);
        ckp->leading = false;
        os_mutex_unlock(&ckp->queue_mutex);
    }
    ckpt_queue_kick(ckp);
}

cn_status ckpt_commit_owned(struct ckpt *ckp, struct txn *txn, struct sch_wait_desc *wait, struct cn_commit_info *out,
                            const struct sch_owner *owner)
{
    if (out != nullptr) {
        *out = (struct cn_commit_info){.struct_size = sizeof *out};
        memcpy(out->token, ckp->root.prologue.db_id, 16);
        static_assert(sizeof out->token == 32);
        base_put_le64(out->token + 16, txn_id(txn));
        base_put_le64(out->token + 24, txn_nonce(txn));
    }
    CN_ASSERT(wait != nullptr);
    if (ckp->ring == nullptr || txn_id(txn) == 0) return CN_ERR_MISUSE;
    struct ckpt_commit *rec = commit_of(ckp, txn);
    if (rec->phase != PHASE_NEW && rec->phase != PHASE_QUEUED && owner != nullptr && sch_cancelled(owner))
        return commit_end(ckp, rec, CN_ERR_CANCELLED, out);
    for (uint32_t step = 0; rec->phase <= PHASE_REPAIR && step < 2; step++) {
        if (rec->phase == PHASE_REPAIR) CN_TRY(await(&ckp->ended, rec->ticket, wait));
        cn_status status = ckpt_halted(ckp) != CN_OK ? CN_ERR_IO_HALTED : choose_path(ckp, rec);
        if (status != CN_OK) return commit_end(ckp, rec, status, out);
        if (rec->phase == PHASE_QUEUED) enqueue(ckp, rec, owner != nullptr);
    }
    if (rec->phase == PHASE_C1) {
        CN_TRY(await(&ckp->c1_ended, rec->ticket, wait));
        rec->phase = PHASE_QUEUED;
        enqueue(ckp, rec, owner != nullptr);
    }
    while (rec->phase == PHASE_LOG_FULL) {
        CN_TRY(await(&ckp->ended, rec->ticket, wait));
        if (owner != nullptr && sch_cancelled(owner)) return commit_end(ckp, rec, CN_ERR_CANCELLED, out);
        if (ckpt_halted(ckp) != CN_OK) return commit_end(ckp, rec, CN_ERR_IO_HALTED, out);
        cn_status status = log_reserve(&ckp->log, rec->blocks, &rec->epoch_tag);
        if (status == CN_ERR_LOG_FULL) {
            status = ckp->ended_status;
            if (status == CN_OK) status = ckpt_request(ckp, CKPT_REASON_LOG, &rec->ticket);
            if (status == CN_OK) continue;
        }
        if (status != CN_OK) return commit_end(ckp, rec, status, out);
        rec->phase = PHASE_QUEUED;
        enqueue(ckp, rec, owner != nullptr);
    }
    CN_TRY(await(&rec->done, 1, wait));
    return commit_end(ckp, rec, rec->status, out);
}

cn_status ckpt_commit(struct ckpt *ckp, struct txn *txn, struct sch_wait_desc *wait, struct cn_commit_info *out)
{
    return ckpt_commit_owned(ckp, txn, wait, out, nullptr);
}

cn_status ckpt_env_commit(struct ckpt *ckp, struct txn *txn, struct sch_wait_desc *wait)
{
    return ckpt_commit(ckp, txn, wait, nullptr);
}

cn_status ckpt_close_clean(struct ckpt *ckp)
{
    if (ckp->store != nullptr) store_stop(ckp->store);
    cn_status status = ckpt_halted(ckp);
    uint32_t ticket = 0;
    if (status == CN_OK && ckp->ring != nullptr) status = ckpt_request(ckp, CKPT_REASON_CLOSE, &ticket);
    if (status == CN_OK && ticket != 0) {
        (void)await(&ckp->ended, ticket, nullptr);
        status = ckp->ended_status;
    }
    ckpt_tasks_stop(ckp);
    return status;
}

cn_status ckpt_pin_add(struct ckpt *ckp, uint64_t job, struct txn *txn)
{
    os_mutex_lock(&ckp->queue_mutex);
    uint32_t live = ckp->root.n_pins;
    for (uint32_t op = 0; op < ckp->n_pin_ops; op++) live = ckp->pin_ops[op].add ? live + 1 : live - 1;
    bool room = live < CKPT_PINS_MAX && ckp->n_pin_ops < 2 * CKPT_PINS_MAX;
    if (room) ckp->pin_ops[ckp->n_pin_ops++] = (struct ckpt_pin_op){.job = job, .txn = txn, .add = true};
    os_mutex_unlock(&ckp->queue_mutex);
    return room ? CN_OK : CN_ERR_BUSY;
}

cn_status ckpt_pin_drop(struct ckpt *ckp, uint64_t job, struct txn *txn)
{
    cn_status status = CN_ERR_ARGUMENT;
    os_mutex_lock(&ckp->queue_mutex);
    for (uint32_t op = 0; op < ckp->n_pin_ops && status != CN_OK; op++) {
        if (ckp->pin_ops[op].txn != txn || ckp->pin_ops[op].job != job || !ckp->pin_ops[op].add) continue;
        ckp->pin_ops[op] = ckp->pin_ops[--ckp->n_pin_ops];
        status = CN_OK;
    }
    for (uint32_t pin = 0; pin < ckp->root.n_pins && status != CN_OK; pin++) {
        if (ckp->root.pins[pin].job != job || ckp->n_pin_ops >= 2 * CKPT_PINS_MAX) continue;
        ckp->pin_ops[ckp->n_pin_ops++] = (struct ckpt_pin_op){.job = job, .txn = txn, .add = false};
        status = CN_OK;
    }
    os_mutex_unlock(&ckp->queue_mutex);
    return status;
}

void ckpt_pin_forget(struct ckpt *ckp, const struct txn *txn)
{
    (void)pin_ops_of(ckp, txn, true);
}

uint32_t ckpt_pin_jobs(struct ckpt *ckp, uint64_t jobs[CKPT_PINS_MAX])
{
    os_mutex_lock(&ckp->queue_mutex);
    const uint32_t n = ckp->root.n_pins;
    for (uint32_t pin = 0; pin < n; pin++) jobs[pin] = ckp->root.pins[pin].job;
    os_mutex_unlock(&ckp->queue_mutex);
    return n;
}

static bool root_pins(const struct fmt_root *root, uint64_t job)
{
    for (uint32_t pin = 0; pin < root->n_pins; pin++)
        if (root->pins[pin].job == job) return true;
    return false;
}

void ckpt_pin_views(struct ckpt *ckp)
{
    // Drops come first, so the views of the root's pins never exceed the slots txn keeps for them.
    for (uint32_t slot = 0; slot < CKPT_PINS_MAX; slot++) {
        struct view *view = ckp->pin_view[slot];
        if (view == nullptr || root_pins(&ckp->root, ckp->pin_job[slot])) continue;
        os_mutex_lock(&ckp->queue_mutex);
        ckp->pin_view[slot] = nullptr;
        os_mutex_unlock(&ckp->queue_mutex);
        txn_view_drop(ckp->txn, view);
    }
    for (uint32_t pin = 0; pin < ckp->root.n_pins; pin++) {
        const struct fmt_durable_pin *dur = &ckp->root.pins[pin];
        uint64_t csn = 0;
        if (ckpt_pin_view(ckp, dur->job, &csn) != nullptr) continue;
        uint32_t slot = 0;
        while (ckp->pin_view[slot] != nullptr) slot++;
        struct view *view = txn_view_pin(ckp->txn, dur->epoch, &dur->meta, &dur->delta);
        os_mutex_lock(&ckp->queue_mutex);
        ckp->pin_job[slot] = dur->job;
        ckp->pin_view[slot] = view;
        os_mutex_unlock(&ckp->queue_mutex);
    }
}

struct view *ckpt_pin_view(struct ckpt *ckp, uint64_t job, uint64_t *csn)
{
    struct view *view = nullptr;
    *csn = 0;
    os_mutex_lock(&ckp->queue_mutex);
    for (uint32_t slot = 0; slot < CKPT_PINS_MAX && view == nullptr; slot++)
        if (ckp->pin_view[slot] != nullptr && ckp->pin_job[slot] == job) view = ckp->pin_view[slot];
    for (uint32_t pin = 0; pin < ckp->root.n_pins && view != nullptr; pin++)
        if (ckp->root.pins[pin].job == job) *csn = ckp->root.pins[pin].csn;
    os_mutex_unlock(&ckp->queue_mutex);
    return view;
}

cn_status ckpt_outcome_floor_raise(struct ckpt *ckp, uint64_t id)
{
    os_mutex_lock(&ckp->queue_mutex);
    bool held = ckp->root.floor_hold_csn != 0;
    os_mutex_unlock(&ckp->queue_mutex);
    if (held) return CN_ERR_BUSY;
    uint64_t floor = atomic_load_explicit(&ckp->floor_txn, memory_order_relaxed);
    while (floor <= id && !atomic_compare_exchange_weak_explicit(&ckp->floor_txn, &floor, id + 1, memory_order_relaxed,
                                                                 memory_order_relaxed)) {
    }
    return CN_OK;
}

/* Reads the KS_STATUS row of id: sets *found, and the row when found. */
static cn_status status_row(struct ckpt *ckp, uint64_t id, bool *found, struct fmt_status_row *row)
{
    uint8_t key[TXN_STATUS_KEY_BYTES];
    txn_status_key(key, id);
    bt_cursor cur;
    *found = false;
    cn_status status = bt_seek(&cur, ckp->deps.buf, ckp->sm, &ckp->meta.tree, (cn_slice){key, sizeof key}, BT_GE);
    if (status == CN_OK) {
        cn_slice got_key, got_val;
        bool lob = false;
        status = bt_entry(&cur, &got_key, &got_val, &lob);
        *found = status == CN_OK && got_key.len == sizeof key && memcmp(got_key.ptr, key, sizeof key) == 0;
        base_cursor vcur = {got_val.ptr, got_val.ptr + got_val.len};
        if (*found && (lob || !fmt_status_row_decode(&vcur, row))) status = CN_ERR_CORRUPT_PAGE;
    }
    bt_cursor_close(&cur);
    return status == CN_EOF ? CN_OK : status;
}

cn_status ckpt_commit_outcome(struct ckpt *ckp, const uint8_t token[32], uint32_t *outcome, uint64_t *csn)
{
    *outcome = 0;
    *csn = 0;
    if (memcmp(token, ckp->root.prologue.db_id, 16) != 0) return CN_ERR_FOREIGN_TOKEN;
    base_cursor rcur = {token + 16, token + 32};
    uint64_t id = 0, nonce = 0;
    if (!base_rd_u64le(&rcur, &id) || !base_rd_u64le(&rcur, &nonce)) return CN_ERR_ARGUMENT;
    if (txn_id_live(ckp->txn, id, nonce)) {
        *outcome = CN_OUTCOME_IN_PROGRESS;
        return CN_OK;
    }
    bool found = false;
    struct fmt_status_row row = {0};
    CN_TRY(status_row(ckp, id, &found, &row));
    if (found && row.nonce == nonce) {
        bool published = row.csn <= atomic_load_explicit(&ckp->published, memory_order_acquire);
        *outcome = published ? CN_OUTCOME_COMMITTED : CN_OUTCOME_IN_PROGRESS;
        *csn = published ? row.csn : 0;
    } else {
        bool kept = id >= atomic_load_explicit(&ckp->floor_txn, memory_order_relaxed);
        *outcome = kept ? CN_OUTCOME_NOT_COMMITTED : CN_OUTCOME_EXPIRED;
    }
    return CN_OK;
}
