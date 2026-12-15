/* The one halt, the corruption record, single-put edits and the close. */
#include "ckpt_internal.h"

struct put_job {
    struct ckpt *ckp;
    struct sm_edit *edit;
    bt_tree *tree;
    cn_slice key;
    cn_slice val;
    uint32_t flags;
    uint64_t owner; /* nonzero: published in the same edit */
};

// cppcheck-suppress constParameterCallback ; the buf_with_reserve body signature
static cn_status put_body(void *arg)
{
    const struct put_job *job = arg;
    struct ckpt *ckp = job->ckp;
    if (job->key.len)
        CN_TRY(bt_put(ckp->deps.buf, ckp->sm, job->edit, job->tree, job->key, job->val, job->flags, nullptr));
    if (job->owner != 0) CN_TRY(bt_meta_publish(&ckp->meta, ckp->sm, job->edit, job->owner));
    return bt_meta_flush_frees(&ckp->meta, ckp->sm, job->edit);
}

static cn_status edit_run(struct ckpt *ckp, struct sm_edit *edit, uint8_t cls, mem_account account, struct put_job *job,
                          const struct txn_old_run *run)
{
    memset(edit, 0, sizeof *edit);
    struct sch_wait_desc wait = {0};
    // Only a checkpoint freezes, and it holds leadership or runs recovery, as every caller here does.
    if (sch_edit_begin(ckp->deps.sch, &ckp->gate, &wait) != CN_OK) return CN_ERR_INTERNAL;
    uint32_t pages = bt_op_pages(job->tree, ckp->sm) + 4 * bt_op_pages(&ckp->meta.tree, ckp->sm);
    cn_status status = sm_reserve_pages(ckp->sm, edit, pages, cls);
    if (status == CN_OK && run) sm_free(edit, run->first.page_id, run->count, run->first.write_gen);
    if (status == CN_OK) status = buf_with_reserve(ckp->deps.buf, ckp->deps.db_slot, account, put_body, job);
    sm_unreserve_pages(ckp->sm, edit);
    if (status != CN_OK && edit->changed) ckpt_halt(ckp, status);
    sch_edit_end(ckp->deps.sch, &ckp->gate);
    return status;
}

cn_status ckpt_edit_put(struct ckpt *ckp, struct sm_edit *edit, uint8_t cls, mem_account account, bt_tree *tree,
                        cn_slice key, cn_slice val, uint32_t flags)
{
    struct put_job job = {ckp, edit, tree, key, val, flags, 0};
    return edit_run(ckp, edit, cls, account, &job, nullptr);
}

cn_status ckpt_retire_run(struct ckpt *ckp, mem_account account, const struct txn_old_run *run)
{
    struct put_job job = {.ckp = ckp, .edit = &ckp->lead_edit, .tree = &ckp->meta.tree};
    return edit_run(ckp, job.edit, SM_MAINTENANCE, account, &job, run);
}

cn_status ckpt_edit_put_lob(struct ckpt *ckp, struct sm_edit *edit, mem_account account, bt_tree *tree, cn_slice key,
                            cn_slice val, uint64_t owner)
{
    struct put_job job = {ckp, edit, tree, key, val, BT_PUT_LOB, owner};
    return edit_run(ckp, edit, SM_RELEASE, account, &job, nullptr);
}

cn_status ckpt_edit_put_owned(struct ckpt *ckp, struct sm_edit *edit, mem_account account, bt_tree *tree,
                              cn_slice key, cn_slice val, uint64_t owner)
{
    struct put_job job = {ckp, edit, tree, key, val, BT_PUT_UPSERT, owner};
    return edit_run(ckp, edit, SM_MAINTENANCE, account, &job, nullptr);
}

cn_status ckpt_status_put(struct ckpt *ckp, struct sm_edit *edit, mem_account account, uint64_t txn_id,
                          const struct fmt_status_row *row)
{
    uint8_t key[TXN_STATUS_KEY_BYTES], val[FMT_STATUS_ROW_BYTES];
    txn_status_row(key, val, txn_id, row);
    return ckpt_edit_put(ckp, edit, SM_MAINTENANCE, account, &ckp->meta.tree, (cn_slice){key, sizeof key},
                         (cn_slice){val, sizeof val}, 0);
}

struct txn_mgr *ckpt_txn_mgr(const struct ckpt *ckp)
{
    return ckp->txn;
}

struct store *ckpt_store(const struct ckpt *ckp)
{
    return ckp->store;
}

void ckpt_halt(struct ckpt *ckp, cn_status status)
{
    cn_status ok = CN_OK;
    if (status == CN_OK || !atomic_compare_exchange_strong(&ckp->halted, &ok, status)) return;
    // The log is halted by the leader, which reads halted before every batch; the file slot and new writers here.
    buf_file_halt(ckp->deps.buf, ckp->deps.db_slot, status);
    if (ckp->txn != nullptr) txn_begin_gate_set(ckp->txn, TXN_GATE_CKPT, true, status);
}

cn_status ckpt_halted(const struct ckpt *ckp)
{
    return atomic_load(&ckp->halted);
}

uint64_t ckpt_corruption_mark(struct ckpt *ckp)
{
    return sm_corruption_mark(ckp->sm);
}

void ckpt_corruption_clear(struct ckpt *ckp, uint64_t mark)
{
    sm_corruption_clear(ckp->sm, mark);
}

uint64_t ckpt_corruption_page(const struct ckpt *ckp)
{
    return ckp->sm == nullptr ? 0 : sm_corruption_page(ckp->sm);
}

void ckpt_close(struct ckpt *ckp)
{
    if (ckp == nullptr) return;
    ckpt_tasks_stop(ckp);
    for (uint32_t slot = 0; slot < CKPT_PINS_MAX; slot++)
        if (ckp->pin_view[slot] != nullptr) txn_view_drop(ckp->txn, ckp->pin_view[slot]);
    if (ckp->store != nullptr) store_close(ckp->store);
    if (ckp->txn != nullptr) txn_mgr_close(ckp->txn);
    if (ckp->sm != nullptr) sm_close(ckp->sm);
    ckpt_seq_close(ckp);
    if (ckp->queue_ready) os_mutex_deinit(&ckp->queue_mutex);
    for (uint32_t grp = 0; grp < 2; grp++)
        if (ckp->group[grp].ptr != nullptr) mem_slab_put(ckp->deps.mem, MEM_ACC_RES_COMMIT, ckp->group[grp]);
    mem_slab_put(ckp->deps.mem, MEM_ACC_FIXED, ckp->self);
}
