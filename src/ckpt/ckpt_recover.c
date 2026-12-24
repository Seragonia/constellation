/* Recovery, R5 to R11, after ckpt_slots_read has judged the slots. */
#include "ckpt_internal.h"

/* What the passes found, kept for R10 and R11. */
struct recovery {
    struct ckpt *ckp;
    struct base_error *err;
    struct ckpt_slots slots;
    struct log_scan scan;
    struct sm_edit edit;
    uint64_t batches;
    uint64_t n;
    uint64_t bound;
    uint64_t last_csn;
    uint64_t accept_block; /* the block whose loss the open accepts, for both scans */
    uint64_t owner_next;   /* the next staging owner, from the staging floor */
    bool seen;
    bool read_write;
    bool repaired;        /* a slot that did not hold r was rewritten */
    struct fmt_root next; /* r' */
};

static cn_status fail(struct base_error *err, cn_status code, const char *message)
{
    if (err != nullptr && err->code == CN_OK) base_error_set(err, code, 0, message);
    return code;
}

/* R5 and R6 against r, then R7 on a second scan of the same batches. */
static cn_status scan_log(struct recovery *rcv)
{
    struct ckpt *ckp = rcv->ckp;
    CN_TRY(log_scan_begin(&rcv->scan, ckp->deps.sch, ckp->deps.file, &ckp->root, ckp->buffers[1], rcv->accept_block,
                          rcv->err));
    rcv->batches = rcv->scan.batches;
    rcv->seen = rcv->scan.seen;
    uint64_t max_id = 0;
    struct log_txn_view txn;
    cn_status status;
    while ((status = log_scan_next_txn(&rcv->scan, &txn)) == CN_OK) {
        rcv->n++;
        rcv->last_csn = txn.csn;
        if (txn.txn_id > max_id) max_id = txn.txn_id;
    }
    if (status != CN_EOF) return fail(rcv->err, status, "a complete log batch does not verify");
    rcv->bound = ckp->root.txn_id_bound > max_id + 1 ? ckp->root.txn_id_bound : max_id + 1;
    return CN_OK;
}

/* One bt operation in an edit of its own. Replay allocates only pages that are free in r. */
static cn_status edit_put(struct recovery *rcv, bt_tree *tree, cn_slice key, cn_slice val, uint32_t flags)
{
    cn_status status = ckpt_edit_put(rcv->ckp, &rcv->edit, SM_RELEASE, MEM_ACC_RES_COMMIT, tree, key, val, flags);
    if (status == CN_ERR_DISK_FULL && rcv->edit.error.code != CN_OK) *rcv->err = rcv->edit.error;
    return status;
}

static cn_status put_status(struct recovery *rcv, uint64_t txn_id, struct fmt_status_row row)
{
    uint8_t key[TXN_STATUS_KEY_BYTES], val[FMT_STATUS_ROW_BYTES];
    txn_status_row(key, val, txn_id, &row);
    return edit_put(rcv, &rcv->ckp->meta.tree, (cn_slice){key, sizeof key}, (cn_slice){val, sizeof val}, 0);
}

static cn_status meta_put(void *ctx, cn_slice key, cn_slice val)
{
    struct recovery *rcv = ctx;
    return edit_put(rcv, &rcv->ckp->meta.tree, key, val, 0);
}

/* R9: a value past the inline limit, given as its tag then its content, becomes a large value under a fresh staging
 * owner, which the install of its entry publishes (05-tree.md rule 10). */
static cn_status replay_lob(struct recovery *rcv, cn_slice key, uint64_t len, const struct base_src *value)
{
    struct ckpt *ckp = rcv->ckp;
    uint8_t chunk[1024];
    uint32_t got = 0;
    CN_TRY(value->read_at(value, 0, chunk, 1, &got));
    if (got != 1) return CN_ERR_IO;
    // The writer's slab is recovery's background-task grant. Nothing else is admitted before the open ends.
    mem_account account = 0;
    struct mem_admission queue = {0};
    cn_status status = mem_admit(ckp->deps.mem, 1, 1, MEM_ADMIT_BACKGROUND, &queue, &account);
    if (status == CN_WAIT) {
        mem_admit_cancel(ckp->deps.mem, &queue);
        status = CN_ERR_MEMORY_LIMIT;
    }
    CN_TRY(status);
    const struct run_ctx ctx = {
        .runtime = ckp->deps.mem, .account = account, .temp = ckp->deps.temp, .pool = ckp->deps.buf, .error = rcv->err};
    uint64_t owner = rcv->owner_next++;
    const struct lob_target target = {&ctx, &ckp->meta, ckp->sm, owner, ckp->deps.db_slot};
    struct lob_writer writer;
    lob_loc loc;
    status = lob_write_begin(&writer, &target, chunk[0]);
    for (uint64_t at = 1; status == CN_OK && at < len; at += got) {
        uint64_t want = len - at < sizeof chunk ? len - at : sizeof chunk;
        status = value->read_at(value, at, chunk, (uint32_t)want, &got);
        if (status == CN_OK && got == 0) status = CN_ERR_IO;
        // No checkpoint runs during recovery, so no freeze is pending and lob_write never waits.
        if (status == CN_OK) status = lob_write(&writer, (cn_slice){chunk, got});
        if (status == CN_WAIT) status = CN_ERR_INTERNAL;
    }
    if (status == CN_OK) status = lob_write_end(&writer, &loc);
    if (status != CN_OK) lob_write_abort(&writer);
    mem_account_close(ckp->deps.mem, account);
    CN_TRY(status);
    uint8_t val[1 + 32];
    val[0] = 0;
    base_wcursor out = {val + 1, val + sizeof val};
    // The tag is one that no large value may hold. The written pages stay with the unpublished owner, which reclaim
    // frees.
    if (!fmt_lob_encode(&loc.lob, &out))
        return fail(rcv->err, CN_ERR_CORRUPT_LOG, "a logged large value has a bad tag");
    status =
        ckpt_edit_put_lob(ckp, &rcv->edit, MEM_ACC_RES_COMMIT, &ckp->delta, key, (cn_slice){val, sizeof val}, owner);
    if (status == CN_ERR_DISK_FULL && rcv->edit.error.code != CN_OK) *rcv->err = rcv->edit.error;
    return status;
}

/* R9, one record of transaction T'. */
static cn_status replay_record(struct recovery *rcv, uint64_t t_new, const struct fmt_log_record *rec,
                               const struct base_src *value)
{
    struct ckpt *ckp = rcv->ckp;
    if (rec->type == FMT_REC_SEQ) {
        cn_status status = ckpt_seq_raise(ckp, rec->seq, rec->graph, rec->next);
        if (status != CN_WAIT) return status;
        // The table is sized by this open's arena, which may be smaller than the writer's: every entry holds a moved
        // value, so they go to the tree R10 publishes, and each entry can then be taken over.
        CN_TRY(ckpt_seq_flush(ckp, meta_put, rcv));
        return ckpt_seq_raise(ckp, rec->seq, rec->graph, rec->next);
    }
    uint8_t key[FMT_KEY_MAX + FMT_VERSION_SUFFIX_BYTES];
    uint8_t val[1 + FMT_INLINE_VALUE_MAX];
    if (rec->key.len > FMT_KEY_MAX) return fail(rcv->err, CN_ERR_CORRUPT_LOG, "a logged key is too long");
    memcpy(key, rec->key.ptr, rec->key.len);
    txn_suffix(key + rec->key.len, t_new, 0);
    cn_slice versioned = {key, rec->key.len + FMT_VERSION_SUFFIX_BYTES};
    uint32_t len = 1, flags = 0;
    if (rec->type == FMT_REC_DEL) {
        val[0] = 1;
    } else if (rec->type == FMT_REC_ADD) {
        val[0] = 2;
        base_put_le64(val + 1, (uint64_t)rec->delta);
        len = 9;
        flags = BT_PUT_ADD;
    } else {
        if (rec->value_len > FMT_INLINE_VALUE_MAX) return replay_lob(rcv, versioned, rec->value_len, value);
        val[0] = 0;
        for (uint32_t at = 0, got = 0; at < rec->value_len; at += got) {
            CN_TRY(value->read_at(value, at, val + 1 + at, (uint32_t)rec->value_len - at, &got));
            if (got == 0) return CN_ERR_IO;
        }
        len += (uint32_t)rec->value_len;
    }
    return edit_put(rcv, &ckp->delta, versioned, (cn_slice){val, len}, flags);
}

/* R9: the second scan, under the same accepted loss, must find what the first verified and R10 repairs. */
static cn_status replay(struct recovery *rcv)
{
    struct ckpt *ckp = rcv->ckp;
    struct log_scan *scan = &rcv->scan;
    const struct log_scan first = *scan;
    CN_TRY(
        log_scan_begin(scan, ckp->deps.sch, ckp->deps.file, &ckp->root, ckp->buffers[1], rcv->accept_block, rcv->err));
    if (scan->batches != first.batches || scan->dropped_from_block != first.dropped_from_block ||
        scan->unreadable_blocks != first.unreadable_blocks || scan->unreadable_first != first.unreadable_first ||
        scan->unreadable_end != first.unreadable_end || scan->tail_blocks != first.tail_blocks ||
        scan->lost_acknowledged != first.lost_acknowledged)
        return fail(rcv->err, CN_ERR_IO, "the log read back differently");
    struct log_txn_view txn;
    cn_status status;
    for (uint64_t i = 0; (status = log_scan_next_txn(scan, &txn)) == CN_OK; i++) {
        uint64_t t_new = rcv->bound + i;
        struct fmt_log_record rec;
        struct base_src value;
        while ((status = log_scan_next_record(scan, &rec, &value)) == CN_OK)
            CN_TRY(replay_record(rcv, t_new, &rec, &value));
        if (status != CN_EOF) return status;
        CN_TRY(put_status(rcv, t_new, (struct fmt_status_row){.csn = txn.csn}));
        CN_TRY(
            put_status(rcv, txn.txn_id,
                       (struct fmt_status_row){.csn = txn.csn, .nonce = txn.nonce, .flags = FMT_STATUS_OUTCOME_ONLY}));
    }
    if (status != CN_EOF) return status;
    return ckpt_seq_flush(ckp, meta_put, rcv);
}

static cn_status zero_blocks(struct ckpt *ckp, uint32_t first, uint32_t end)
{
    uint8_t *zero = ckp->buffers[0];
    memset(zero, 0, MEM_SLAB_BYTES);
    for (uint32_t block = first; block < end;) {
        uint32_t n = end - block < MEM_SLAB_BYTES / FMT_PAGE_SIZE ? end - block : MEM_SLAB_BYTES / FMT_PAGE_SIZE;
        os_io req = {.file = ckp->deps.file,
                     .offset = (ckp->root.log_start_page + block) * FMT_PAGE_SIZE,
                     .buf = zero,
                     .len = n * FMT_PAGE_SIZE,
                     .op = OS_IO_WRITE};
        os_io *one = &req;
        CN_TRY(os_io_submit(&one, 1));
        sch_wait_io(ckp->deps.sch, &req);
        if (req.status != CN_OK) return req.status;
        if (req.done_len != req.len) return CN_ERR_IO;
        block += n;
    }
    return os_file_sync(ckp->deps.file);
}

/* R10. A slot holds r' afterwards unless the step that writes it failed. */
static cn_status repair(struct recovery *rcv)
{
    struct ckpt *ckp = rcv->ckp;
    const struct fmt_root *prev_root = &ckp->root;
    struct fmt_root *next = &rcv->next;
    if (!rcv->seen && rcv->slots.same && rcv->scan.unreadable_blocks == 0) return CN_OK;
    if (rcv->seen) {
        sm_capture(ckp->sm, next);
        next->meta = bt_tree_ref(&ckp->meta.tree);
        next->delta = bt_tree_ref(&ckp->delta);
        next->freed_runs = bt_meta_freed_rows(&ckp->meta);
        next->generation = prev_root->generation + 1;
        next->epoch = prev_root->epoch + 1;
        next->log_epoch = prev_root->log_epoch + 1;
        next->ckpt_csn = rcv->n > 0 ? rcv->last_csn : prev_root->ckpt_csn;
        next->txn_id_bound = rcv->bound + rcv->n;
        next->floor_hold_csn = next->ckpt_csn + CKPT_FLOOR_HOLD;
    }
    if (rcv->n > 0) {
        buf_epoch_set(ckp->deps.buf, ckp->deps.db_slot, prev_root->epoch + 2);
        CN_TRY(buf_flush_gen(ckp->deps.buf, ckp->deps.db_slot, prev_root->epoch + 1));
        CN_TRY(os_file_sync(ckp->deps.file));
    }
    uint8_t held = rcv->slots.chosen, other = (uint8_t)(1 - held);
    ckp->newest_slot = held;
    if (rcv->seen || !rcv->slots.same) {
        cn_status status =
            ckpt_root_write(ckp->deps.sch, ckp->deps.file, other, next, ckp->buffers[0], ckp->slot_bytes);
        if (status != CN_OK) {
            if (status != CN_ERR_DISK_FULL || rcv->seen)
                return fail(rcv->err, status, "recovery could not write a root");
            atomic_store(&ckp->repair_pending, true);
            return CN_OK;
        }
        rcv->repaired = !rcv->slots.same;
    }
    if (rcv->seen) {
        cn_status status = ckpt_root_write(ckp->deps.sch, ckp->deps.file, held, next, ckp->buffers[0], ckp->slot_bytes);
        if (status == CN_ERR_DISK_FULL) {
            atomic_store(&ckp->repair_pending, true);
            ckp->newest_slot = other;
            return CN_OK;
        }
        if (status != CN_OK) return fail(rcv->err, status, "recovery could not write a root");
    }
    if (rcv->scan.unreadable_blocks > 0) {
        cn_status status = zero_blocks(ckp, rcv->scan.unreadable_first, rcv->scan.unreadable_end);
        if (status != CN_OK) return fail(rcv->err, status, "recovery could not zero the unreadable log blocks");
    }
    return CN_OK;
}

/* The largest owner of the tag's rows (a two-byte tag, then the owner, big-endian), 0 for none. */
static cn_status last_owner(struct ckpt *ckp, uint16_t tag, uint64_t *owner)
{
    bt_cursor cur;
    const uint8_t after[2] = {(uint8_t)(tag >> 8), (uint8_t)(tag + 1)};
    *owner = 0;
    cn_status status = bt_seek(&cur, ckp->deps.buf, ckp->sm, &ckp->meta.tree, (cn_slice){after, 2}, BT_LT);
    if (status == CN_OK) {
        cn_slice key, val;
        bool lob = false;
        status = bt_entry(&cur, &key, &val, &lob);
        if (status == CN_OK && key.len >= 2 && key.ptr[0] == after[0] && key.ptr[1] == (uint8_t)tag) {
            base_cursor vcur = {key.ptr + 2, key.ptr + key.len};
            if (!base_rd_u64be(&vcur, owner)) status = CN_ERR_CORRUPT_PAGE;
        }
    }
    bt_cursor_close(&cur);
    return status == CN_EOF ? CN_OK : status;
}

static cn_status staging_floor(struct ckpt *ckp, uint64_t *floor)
{
    uint64_t staged = 0, owned = 0, seq = 0;
    CN_TRY(last_owner(ckp, FMT_KS_STAGED, &staged));
    CN_TRY(last_owner(ckp, FMT_KS_OWNER, &owned));
    CN_TRY(ckpt_seq_peek(ckp, FMT_SEQ_STAGING_OWNER, 0, &seq));
    *floor = staged > owned ? staged + 1 : owned + 1;
    if (seq > *floor) *floor = seq;
    return CN_OK;
}

static cn_status open_state(struct ckpt *ckp)
{
    CN_TRY(mem_slab_get(ckp->deps.mem, MEM_ACC_RES_COMMIT, &ckp->group[0]));
    CN_TRY(mem_slab_get(ckp->deps.mem, MEM_ACC_RES_COMMIT, &ckp->group[1]));
    ckp->buffers[0] = ckp->group[0].ptr;
    ckp->buffers[1] = ckp->group[1].ptr;
    os_mutex_init(&ckp->queue_mutex, OS_RANK_COMMIT_QUEUE);
    ckp->queue_ready = true;
    return ckpt_seq_init(ckp);
}

/* R9 to R11 once the slots and the log have been judged. read_only skips straight to R11 on r. A new file's open
 * (fresh) starts no task. */
static cn_status recover_open(struct recovery *rcv, uint32_t flags, bool fresh, struct cn_recovery_info *info)
{
    struct ckpt *ckp = rcv->ckp;
    const struct fmt_root *prev_root = &ckp->root;
    buf_epoch_set(ckp->deps.buf, ckp->deps.db_slot, prev_root->epoch + 1);
    cn_status status = sm_open(ckp->deps.mem, ckp->deps.buf, ckp->deps.sch, &ckp->gate, ckp->deps.db_slot,
                               ckp->deps.file, prev_root, ckp->deps.max_file_bytes, &ckp->sm);
    if (status != CN_OK) return fail(rcv->err, status, "the space map could not be opened");
    if (ckp->deps.temp_shares_file) {
        ckp->sm->temp = ckp->deps.temp;
        ckp->sm->resize_temp = tmp_database_resize;
    }
    bt_meta_init(&ckp->meta, ckp->sm, &prev_root->meta, prev_root->freed_runs);
    bt_tree_init(&ckp->delta, &prev_root->delta, BT_TREE_ID_DELTA, 0);
    uint64_t floor = 0;
    CN_TRY(staging_floor(ckp, &floor));
    rcv->owner_next = floor;
    rcv->next = *prev_root;
    if (rcv->read_write) {
        if (rcv->n > 0) CN_TRY(replay(rcv));
        CN_TRY(repair(rcv));
    }
    uint64_t published = rcv->n > 0 ? rcv->last_csn : prev_root->ckpt_csn;
    uint64_t catalog = prev_root->catalog_version;
    uint32_t log_blocks = prev_root->log_blocks;
    bool safe = false;
    if (rcv->read_write) CN_TRY(os_file_overwrite_ok(ckp->deps.file, &safe));
    ckp->root = rcv->next;
    buf_epoch_set(ckp->deps.buf, ckp->deps.db_slot, ckp->root.epoch + 1);
    ckp->env = (struct txn_env){.pool = ckp->deps.buf,
                                .sm = ckp->sm,
                                .sch = ckp->deps.sch,
                                .gate = &ckp->gate,
                                .meta = &ckp->meta,
                                .fold_gen = &ckp->fold_gen,
                                .ckpt = ckp,
                                .seq_take = ckpt_seq_take,
                                .commit = ckpt_env_commit};
    const struct txn_config config = {.env = &ckp->env,
                                      .runtime = ckp->deps.mem,
                                      .temp = ckp->deps.temp,
                                      .delta = bt_tree_ref(&ckp->delta),
                                      .published_csn = published,
                                      .next_txn_id = rcv->bound + rcv->n,
                                      .next_staging_owner = rcv->owner_next,
                                      .batch_payload_max = fmt_batch_payload_max(FMT_PAGE_SIZE, log_blocks),
                                      .catalog_version = catalog,
                                      .require_serializable = (flags & CKPT_OPEN_REQUIRE_SERIALIZABLE) != 0};
    status = txn_mgr_open(&config, &ckp->txn);
    if (status != CN_OK) return fail(rcv->err, status, "the transaction manager could not be opened");
    status = store_open(ckp->deps.mem, ckp->txn, ckp->root.prologue.db_id, ckp->deps.claim_slots, ckp->deps.cat_entries,
                        &ckp->store);
    if (status != CN_OK) return fail(rcv->err, status, "the store could not be opened");
    ckp->env.store = ckp->store;
    ckp->env.stmt_clear = store_stmt_clear;
    ckp->staging_floor = rcv->owner_next;
    ckp->next_csn = published;
    atomic_store(&ckp->published, published);
    atomic_store(&ckp->floor_txn, ckp->root.outcome_floor_txn);
    ckp->batch_payload_max = config.batch_payload_max;
    ckpt_pin_views(ckp);
    ckp->last_ckpt_ns = os_now_monotonic_ns();
    if (rcv->read_write) {
        // R4 synced the entire fixed run. Later space-map growth only adds pages beyond it.
        os_file *file = ckp->deps.file;
        if (!fresh && safe) file = os_file_log_writer(file);
        log_open(&ckp->log, ckp->deps.sch, file, &ckp->root, ckp->buffers);
        if (!fresh && !ckp->deps.temp_shares_file)
            CN_TRY(os_file_lock_range(file, FMT_LOG_RUN_OFFSET, log_blocks * FMT_PAGE_SIZE));
        status = fresh ? CN_OK : ckpt_tasks_start(ckp);
        if (status != CN_OK) return fail(rcv->err, status, "the commit tasks could not start");
    }
    *info = (struct cn_recovery_info){.struct_size = sizeof *info,
                                      .batches = rcv->batches,
                                      .txns = rcv->n,
                                      .tail_blocks = rcv->scan.tail_blocks,
                                      .unreadable_blocks = rcv->scan.unreadable_blocks,
                                      .dropped_from_block = rcv->scan.dropped_from_block,
                                      .corruption_page = sm_corruption_page(ckp->sm),
                                      .slot_used = rcv->slots.chosen,
                                      .slots_repaired = rcv->repaired,
                                      .repair_pending = atomic_load(&ckp->repair_pending),
                                      .lost_acknowledged = rcv->scan.lost_acknowledged,
                                      .log_ignored = (flags & CKPT_OPEN_IMAGE_ONLY) != 0};
    return CN_OK;
}

/* R2 to R8. */
static cn_status recover_judge(struct recovery *rcv, uint32_t flags)
{
    struct ckpt *ckp = rcv->ckp;
    CN_TRY(ckpt_slots_read(ckp, rcv->read_write, &rcv->slots, rcv->err));
    ckp->root = rcv->slots.root;
    uint8_t other = (uint8_t)(1 - rcv->slots.chosen);
    if (rcv->read_write && rcv->slots.unreadable[other]) {
        cn_status status =
            ckpt_root_write(ckp->deps.sch, ckp->deps.file, other, &ckp->root, ckp->buffers[other], ckp->slot_bytes);
        if (status != CN_OK) return fail(rcv->err, status, "recovery could not overwrite the unreadable root slot");
        rcv->slots.same = true;
        rcv->repaired = true;
        ckp->slot_epoch[other] = ckp->root.epoch;
    }
    if (rcv->read_write) CN_TRY(os_file_sync(ckp->deps.file));
    rcv->scan.dropped_from_block = LOG_SCAN_ACCEPT_NONE;
    if ((flags & CKPT_OPEN_IMAGE_ONLY) != 0) return CN_OK;
    rcv->accept_block = rcv->read_write && (flags & CKPT_OPEN_ACCEPT_LOG_LOSS) != 0 ? ckp->deps.accept_log_loss_block
                                                                                    : LOG_SCAN_ACCEPT_NONE;
    CN_TRY(scan_log(rcv));
    if (!rcv->read_write && rcv->batches > 0)
        return fail(rcv->err, CN_ERR_RECOVERY_REQUIRED,
                    "the log holds commits to replay: open read-write, or read-only with CN_OPEN_IMAGE_ONLY");
    return CN_OK;
}

/* Recovery of the file or, with fresh, the open of a new file's root, which no slot holds yet. */
static cn_status open_db(const struct ckpt_deps *deps, uint32_t open_flags, const struct fmt_root *fresh,
                         struct cn_recovery_info *info, struct ckpt **out, struct base_error *err)
{
    *out = nullptr;
    bool read_write = (open_flags & CKPT_OPEN_READ_ONLY) == 0;
    if (read_write && (open_flags & CKPT_OPEN_IMAGE_ONLY) != 0)
        return fail(err, CN_ERR_ARGUMENT, "an image-only open must be read-only");
    mem_slab slab = {0};
    CN_TRY(mem_slab_get(deps->mem, MEM_ACC_FIXED, &slab));
    struct ckpt *ckp = slab.ptr;
    // Filled field by field, because a compound literal of the whole state would sit on the stack first.
    memset(ckp, 0, sizeof *ckp);
    ckp->deps = *deps;
    ckp->self = slab;
    atomic_init(&ckp->halted, CN_OK);
    // The recovery state shares the open state's slab, so recovery takes no account beyond the open's own.
    enum : size_t { RC_AT = (sizeof(struct ckpt) + 63) / 64 * 64 };
    static_assert(RC_AT + sizeof(struct recovery) <= MEM_SLAB_BYTES);
    struct recovery *rcv = (struct recovery *)((uint8_t *)slab.ptr + RC_AT);
    memset(rcv, 0, sizeof *rcv);
    rcv->ckp = ckp;
    rcv->err = err;
    rcv->read_write = read_write;
    cn_status status = open_state(ckp);
    if (status != CN_OK) fail(err, status, "no memory for the open");
    if (status == CN_OK && fresh != nullptr) {
        ckp->root = *fresh;
        rcv->slots.same = true;
        rcv->scan.dropped_from_block = LOG_SCAN_ACCEPT_NONE;
        status = ckpt_slot_bytes(deps->file, &ckp->slot_bytes);
    } else if (status == CN_OK) {
        status = recover_judge(rcv, open_flags);
    }
    if (status == CN_OK) status = recover_open(rcv, open_flags, fresh != nullptr, info);
    if (status != CN_OK) {
        ckpt_close(ckp);
        return fail(err, status, "recovery failed");
    }
    *out = ckp;
    return CN_OK;
}

cn_status ckpt_recover(const struct ckpt_deps *deps, uint32_t open_flags, struct cn_recovery_info *info,
                       struct ckpt **out, struct base_error *err)
{
    return open_db(deps, open_flags, nullptr, info, out, err);
}

cn_status ckpt_open_new(const struct ckpt_deps *deps, const struct fmt_root *root, struct ckpt **out,
                        struct base_error *err)
{
    struct cn_recovery_info info;
    return open_db(deps, 0, root, &info, out, err);
}
