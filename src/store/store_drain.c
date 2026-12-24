/* Drain, trim, purge (05-tree.md): steps that move delta versions of committed deltas into base trees, delete from
 * delta what base now includes, and free what no snapshot of a dropped graph instance or index can reach. */
#include <string.h>

#include "store_internal.h"

enum : uint32_t {
    LEAVES_MAX = 64,
    OUT_MAX = 66,
    LOB_PAGES_MAX = 1024,
    IN_LEAVES_MAX = 256,
    SKIP_MAX = 16,
    PROBE_MAX = 64,
    /* 28 fixed bytes for a cell plus a 3-byte slot. */
    CELL_FIXED = 31,
    /* The part of a KS_DRAIN key before the start of its range: its own tag, then the tag, graph and index of the
     * tree. */
    DRAIN_HEAD = 20,
    MIB4 = 4u << 20,
};

enum : uint8_t { KIND_NONE, KIND_DRAIN, KIND_TRIM, KIND_PURGE };
/* The phases of trim come first, because a drain step trims before it drains. */
enum : uint8_t { T_FIND, T_EDIT, D_BEGIN, D_SCAN, D_FREEZE, D_FOLD, D_END, D_SPLICE, D_RECLAIM };
enum : uint8_t { U_DELTA, U_TREE };
enum : uint8_t { G_TREE, G_ROWS, G_INSTANCE };
enum : uint8_t { GATE_CLEAR, GATE_WAIT, GATE_FULL };

cn_status store_drain_test_fail = CN_OK;

/* A row as the delta holds it: a logical key, and the value without its flag byte. */
struct row {
    uint16_t key_len, val_len;
    bool lob;
    uint8_t key[FMT_KEY_MAX];
    uint8_t val[STORE_DVAL_MAX];
};

struct cell {
    fmt_pref child;
    uint64_t rows;
    uint16_t key_len, sum_len;
    uint8_t key[FMT_INNER_KEY_MAX];
    uint8_t sum[FMT_INNER_SUMMARY_MAX];
};

struct skip {
    uint16_t tag;
    uint64_t graph, index;
};

/* The working state of a step, in the first slab of the task's grant while the step runs. */
struct work {
    struct store *store;
    const struct txn_env *env;
    const struct run_ctx *ctx;
    struct txn *ro;
    bt_tree *live;     /* the delta every edit changes */
    struct view *view; /* drain and purge: the view the step froze */
    uint64_t horizon;  /* M */
    uint64_t keep_writer;
    uint32_t keep_stmt;
    uint64_t cached_writer;
    struct txn_status cached;
    uint8_t phase;
    bool undecided; /* index purge: a catalog version's writer has not ended */
    bool claimed, folded_any, out_pending, out_copy, lob_open, bld_open, has_base, packed, sum;
    bool b_has, b_eof, b_next, d_has, d_eof, rest, last_child, starts_parent, empty_tree, range_end, resume_set;
    uint32_t slot;
    cn_status fail;
    uint16_t tag;
    uint64_t graph, index;
    uint32_t plen, tree_id, key_hi, in_row;
    const struct fmt_keyspace_info *info;
    struct fmt_tree_ref base_ref;
    bt_tree base;
    uint64_t owner;
    struct bt_builder bld;
    struct lob_writer lw;
    lob_loc lob_src;
    uint64_t lob_off, lob_pages;
    uint32_t chunk_len;
    fmt_pref leaf;
    uint16_t upper_len, from_len, resume_len;
    uint8_t upper[FMT_INNER_KEY_MAX], from[FMT_KEY_MAX], resume[STORE_DKEY_MAX];
    struct cell *cells;
    uint32_t n_cells, cell_bytes;
    fmt_pref *in_leaves;
    uint32_t n_in;
    struct fmt_lob *lobs;
    uint32_t n_lobs, lob_max;
    struct fmt_block *out_block;
    struct fmt_summary *out_sums;
    uint8_t *out_vals;
    uint32_t out_used;
    /* Deletions: each candidate is its length as u16, its leaf as u64 and its delta key, in the list slab. */
    uint8_t *list;
    uint32_t list_used, list_done;
    struct row brow, out;
    struct store_key a, b, last, lo, hi, dkey;
    struct fmt_block in;
    struct fmt_inner_cell icells[OUT_MAX];
    struct bt_free_plan plan;
    struct store_merge merge;
    bt_cursor dc, bc, xc, miss;
    struct sm_edit edit;
    uint8_t chunk[FMT_PAGE_SIZE];
};
static_assert(sizeof(struct work) <= MEM_SLAB_BYTES);

/* The task between steps: the position of the drain sweep, the trim row, and the instance that the purge is working
 * on. */
struct task {
    struct work *w;
    const struct run_ctx *ctx;
    mem_slab slabs[4];
    uint8_t n_slabs, kind, n_skip, action, p_stage;
    bool pass_folded, pass_busy, trimming, del_set, purging, dropped_in_delta;
    bool by_index; /* the pass is past the instances: purge_inst, p_tag and p_index are its place in KS_TREEDIR */
    uint16_t pos_len, ta_len, del_len, t_tag, p_tag;
    uint64_t t_graph, t_index, purge_next, purge_inst, p_index;
    struct skip skip[SKIP_MAX];
    uint8_t pos[FMT_KEY_MAX];
    uint8_t ta[FMT_KEY_MAX];
    uint8_t del[STORE_DKEY_MAX];
};
static_assert(sizeof(struct task) <= STORE_MAINT_BYTES && alignof(struct task) <= 8);

static uint16_t rd16(const uint8_t *src)
{
    return (uint16_t)(src[0] << 8 | src[1]);
}

static void key_set(struct store_key *key, cn_slice bytes)
{
    memmove(key->b, bytes.ptr, bytes.len);
    key->len = (uint16_t)bytes.len;
}

/* The successor of the prefix as a big-endian number of the same length: every key with the prefix sorts below it. */
static void key_succ(struct store_key *key)
{
    for (uint32_t i = key->len; i-- > 0;)
        if (++key->b[i] != 0) return;
}

/* The shortest prefix of next, at least min_len long, that sorts above prev. */
static void key_sep(struct store_key *out, cn_slice prev, cn_slice next, uint32_t min_len)
{
    uint32_t len = min_len;
    while (len < next.len && store_key_cmp((cn_slice){next.ptr, len}, prev) <= 0) len++;
    key_set(out, (cn_slice){next.ptr, len});
}

static bool has_prefix(cn_slice key, const struct store_key *prefix)
{
    return key.len >= prefix->len && memcmp(key.ptr, prefix->b, prefix->len) == 0;
}

/* The base tree to which a delta key belongs; false for a keyspace with no base trees. */
static bool tree_of(cn_slice key, uint16_t *tag, uint64_t *graph, uint64_t *index)
{
    if (key.len < 2) return false;
    *tag = rd16(key.ptr);
    const struct fmt_keyspace_info *info = fmt_keyspace(*tag);
    if (info == nullptr || info->ks_class == FMT_KS_CLASS_M) return false;
    const uint32_t plen = store_base_prefix(*tag);
    if (key.len < plen) return false;
    *graph = plen >= 10 ? base_be64(key.ptr + 2) : 0;
    *index = plen == 18 ? base_be64(key.ptr + 10) : 0;
    return true;
}

static struct task *task_of(struct store_maint *maint)
{
    return (struct task *)(void *)maint->opaque;
}

/* The class bit of a value tag, for the type_mask of a summary. */
static uint16_t value_class(uint8_t tag)
{
    switch (tag) {
    case FMT_TAG_FALSE:
    case FMT_TAG_TRUE: return FMT_CLASS_BOOLEAN;
    case FMT_TAG_INTEGER: return FMT_CLASS_INTEGER;
    case FMT_TAG_FLOAT: return FMT_CLASS_FLOAT;
    case FMT_TAG_DECIMAL: return FMT_CLASS_DECIMAL;
    case FMT_TAG_STRING: return FMT_CLASS_STRING;
    case FMT_TAG_BYTES: return FMT_CLASS_BYTES;
    case FMT_TAG_LIST:
    case FMT_TAG_SET: return FMT_CLASS_LIST;
    case FMT_TAG_MAP: return FMT_CLASS_MAP;
    case FMT_TAG_DATE:
    case FMT_TAG_LOCAL_TIME:
    case FMT_TAG_TIME:
    case FMT_TAG_LOCAL_DATETIME:
    case FMT_TAG_DATETIME:
    case FMT_TAG_DURATION: return FMT_CLASS_TEMPORAL;
    case FMT_TAG_IRI:
    case FMT_TAG_BLANK_NODE:
    case FMT_TAG_RDF_LITERAL: return FMT_CLASS_RDF_TERM;
    case FMT_TAG_VECTOR: return FMT_CLASS_VECTOR;
    default: return FMT_CLASS_OTHER;
    }
}

/* The first 8 bytes of a key as it streams by. */
struct head_sink {
    struct val_sink sink;
    uint64_t head;
    uint32_t len;
};

static cn_status head_write(struct val_sink *sink, const uint8_t *bytes, uint32_t n)
{
    struct head_sink *out = (struct head_sink *)sink;
    for (uint32_t i = 0; i < n && out->len < 8; i++, out->len++) out->head |= (uint64_t)bytes[i] << (56 - 8 * out->len);
    return CN_OK;
}

cn_status store_row_summary(const struct txn_env *env, const struct fmt_value_ref *ref, struct fmt_summary *out)
{
    val_ref value = {.tag = FMT_TAG_LOB_REF};
    uint8_t enc[STORE_DVAL_MAX];
    if (ref->tag == FMT_TAG_LOB_REF) {
        lob_loc loc = {0};
        base_cursor cur = {ref->body.ptr, ref->body.ptr + ref->body.len};
        if (!fmt_lob_decode(&cur, &loc.lob) || cur.p != cur.end) return CN_ERR_ARGUMENT;
        loc = lob_loc_of(env->pool, env->sm, &loc.lob);
        memcpy(value.u.raw, &loc, sizeof loc);
    } else {
        if (ref->body.len >= sizeof enc) return CN_ERR_ARGUMENT;
        enc[0] = ref->tag;
        memcpy(enc + 1, ref->body.ptr, ref->body.len);
        base_cursor cur = {enc, enc + 1 + ref->body.len};
        if (!val_decode(&cur, &value) || cur.p != cur.end) return CN_ERR_ARGUMENT;
    }
    struct head_sink sink = {{head_write}, 0, 0};
    const cn_status keyed = val_key(&value, VAL_CMP_CYPHER, env->pool, &sink.sink);
    if (keyed == CN_ERR_TYPE) {
        // A type Cypher does not order (bytes, a UUID, a vector, an RDF term) has no bounds: kind 0, which never skips.
        *out = (struct fmt_summary){.type_mask = value_class(store_value_tag(&value))};
        return CN_OK;
    }
    CN_TRY(keyed);
    *out = (struct fmt_summary){.min = sink.head,
                                .max = sink.head,
                                .type_mask = value_class(store_value_tag(&value)),
                                .kind = FMT_SUMMARY_PREFIX};
    return CN_OK;
}

/* ---- the step's memory, transaction, and claim ---- */

static cn_status work_open(struct task *task, struct store *store, const struct run_ctx *ctx, uint8_t kind)
{
    task->ctx = ctx;
    for (; task->n_slabs < 4; task->n_slabs++) {
        const cn_status status = mem_slab_get(ctx->runtime, ctx->account, &task->slabs[task->n_slabs]);
        if (status != CN_OK) {
            while (task->n_slabs > 0) mem_slab_put(ctx->runtime, ctx->account, task->slabs[--task->n_slabs]);
            return status;
        }
    }
    struct work *work = task->slabs[0].ptr;
    memset(work, 0, sizeof *work);
    work->store = store;
    work->env = txn_mgr_env(store->mgr);
    work->ctx = ctx;
    work->cells = task->slabs[1].ptr;
    work->in_leaves = (fmt_pref *)(void *)(work->cells + OUT_MAX);
    static_assert(OUT_MAX * sizeof(struct cell) + IN_LEAVES_MAX * sizeof(fmt_pref) <= MEM_SLAB_BYTES);
    work->lobs = task->slabs[2].ptr;
    work->list = task->slabs[2].ptr;
    work->lob_max = MEM_SLAB_BYTES / sizeof(struct fmt_lob);
    work->out_block = task->slabs[3].ptr;
    work->out_sums =
        (struct fmt_summary *)(void *)((uint8_t *)task->slabs[3].ptr + ((sizeof(struct fmt_block) + 7) & ~7u));
    work->out_vals = (uint8_t *)(work->out_sums + FMT_BLOCK_ROWS_MAX);
    task->w = work;
    task->kind = kind;
    return CN_OK;
}

static uint32_t out_room(const struct work *work)
{
    return (uint32_t)(MEM_SLAB_BYTES - (size_t)(work->out_vals - (uint8_t *)work->out_block)) - work->out_used;
}

static void claim_drop(struct work *work)
{
    if (work->claimed) store_claim_drop(work->store->claims, work->slot);
    work->claimed = false;
}

static bool claim_take(struct work *work)
{
    if (!work->claimed)
        work->claimed = store_claim_take(work->store->claims, work->store->n_claims, work->tag, work->graph,
                                         work->index, &work->slot);
    return work->claimed;
}

/* Gives back everything a step holds; its staged pages stay with their owner, which the reopen reclaims. */
static void work_close(struct task *task)
{
    struct work *work = task->w;
    if (work == nullptr) return;
    if (work->bld_open) bt_build_abort(&work->bld);
    if (work->lob_open) lob_write_abort(&work->lw);
    bt_free_plan_drop(&work->plan);
    bt_cursor_close(&work->dc);
    bt_cursor_close(&work->bc);
    bt_cursor_close(&work->xc);
    if (work->ro != nullptr) txn_rollback(work->ro);
    claim_drop(work);
    while (task->n_slabs > 0) mem_slab_put(task->ctx->runtime, task->ctx->account, task->slabs[--task->n_slabs]);
    task->w = nullptr;
    task->kind = KIND_NONE;
}

static void ro_end(struct work *work)
{
    txn_rollback(work->ro);
    work->ro = nullptr;
}

/* Begins a read-only transaction on the current view, whose delta is the live one. */
static cn_status begin_current(struct work *work, struct sch_wait_desc *wait)
{
    for (;;) {
        if (work->ro == nullptr) CN_TRY(txn_begin_task(work->store->mgr, TXN_READ_ONLY, 0, nullptr, wait, &work->ro));
        sch_gate_shared(work->env->gate);
        const struct view *view = txn_view(work->ro);
        const bool frozen = view->frozen;
        if (!frozen) work->live = view->delta;
        sch_gate_release(work->env->gate);
        if (!frozen) return CN_OK;
        ro_end(work);
        // A halt in a rebuild's installation leaves a frozen view current.
        struct buf_file_stats file;
        buf_file_stats(work->env->pool, sm_slot(work->env->sm), &file);
        CN_TRY(file.halted);
    }
}

/* Drain step 1: under the exclusive gate, the current view freezes where it stands and M is read. The transaction must
 * stand on the view being frozen, so one that another freeze has passed meanwhile begins again. */
static cn_status freeze(struct work *work, struct sch_wait_desc *wait)
{
    for (;;) {
        CN_TRY(begin_current(work, wait));
        sch_gate_freeze(work->env->gate);
        if (!txn_view(work->ro)->frozen) {
            const uint8_t slot = sm_slot(work->env->sm);
            buf_epoch_advance(work->env->pool, slot);
            // M is read first. A transaction that begins on the new view, including a read-only one, then has a
            // snapshot at or above it, whatever commits publish between the two holds.
            work->horizon = txn_merge_horizon(work->store->mgr);
            txn_view_publish(work->store->mgr, buf_epoch(work->env->pool, slot));
            work->view = txn_view(work->ro);
            sch_gate_release(work->env->gate);
            return CN_OK;
        }
        sch_gate_release(work->env->gate);
        ro_end(work);
    }
}

static cn_status status_of(struct work *work, uint64_t writer, struct txn_status *out)
{
    if (writer != work->cached_writer || writer == 0) {
        CN_TRY(txn_status_get(work->ro, writer, false, &work->cached));
        work->cached_writer = writer;
    }
    *out = work->cached;
    return CN_OK;
}

static cn_status foldable(struct work *work, uint64_t writer, uint64_t horizon, bool *yes, uint64_t *csn)
{
    struct txn_status state;
    CN_TRY(status_of(work, writer, &state));
    *yes = state.state == TXN_COMMITTED && state.csn <= horizon;
    *csn = state.csn;
    return CN_OK;
}

/* The first meta entry at or above key, copied; *found is false past the end or when it lacks the first prefix bytes of
 * key. */
static cn_status meta_seek(struct work *work, const bt_tree *meta, cn_slice key, uint32_t prefix, struct store_key *out,
                           uint8_t *val, uint32_t cap, uint32_t *len, bool *found)
{
    *found = false;
    cn_status status = bt_seek(&work->xc, work->env->pool, work->env->sm, meta, key, BT_GE);
    if (status == CN_OK) {
        cn_slice hit_key, hit_val;
        bool lob = false;
        status = bt_entry(&work->xc, &hit_key, &hit_val, &lob);
        if (status == CN_OK && hit_key.len >= prefix && memcmp(hit_key.ptr, key.ptr, prefix) == 0) {
            if (lob || hit_val.len > cap || hit_key.len > FMT_KEY_MAX) {
                status = CN_ERR_CORRUPT_PAGE;
            } else {
                key_set(out, hit_key);
                memcpy(val, hit_val.ptr, hit_val.len);
                *len = (uint32_t)hit_val.len;
                *found = true;
            }
        }
    }
    bt_cursor_close(&work->xc);
    return status == CN_EOF ? CN_OK : status;
}

static cn_status meta_get(struct work *work, const bt_tree *meta, cn_slice key, uint8_t *val, uint32_t cap,
                          uint32_t *len, bool *found)
{
    struct store_key got;
    CN_TRY(meta_seek(work, meta, key, (uint32_t)key.len, &got, val, cap, len, found));
    *found = *found && got.len == key.len;
    return CN_OK;
}

static void tree_set(struct work *work, uint16_t tag, uint64_t graph, uint64_t index)
{
    work->tag = tag;
    work->graph = graph;
    work->index = index;
    work->plen = store_base_prefix(tag);
    work->info = fmt_keyspace(tag);
    work->packed = work->info->leaf_kind == FMT_PAGE_LEAF_PACKED;
    work->sum = work->info->merge_sum;
}

/* The KS_TREEDIR reference of the tree in meta, or an empty one with the shape of its keyspace. */
static cn_status tree_ref(struct work *work, const bt_tree *meta, struct fmt_tree_ref *ref, bool *found)
{
    struct store_key dir;
    store_key_treedir(&dir, work->tag, work->graph, work->index);
    work->tree_id = base_crc32c(0, dir.b, dir.len);
    uint8_t val[64];
    uint32_t len = 0;
    CN_TRY(meta_get(work, meta, store_key_slice(&dir), val, sizeof val, &len, found));
    *ref = (struct fmt_tree_ref){.leaf_kind = work->info->leaf_kind};
    if (work->packed) {
        ref->arity = work->info->arity;
        ref->key_cols = work->info->key_cols;
    }
    if (!*found) return CN_OK;
    struct fmt_tree_ref row;
    base_cursor cur = {val, val + len};
    if (!fmt_tree_ref_decode(&cur, &row) || cur.p != cur.end) return CN_ERR_CORRUPT_PAGE;
    if (row.root.page_id != 0) *ref = row;
    return CN_OK;
}

/* ---- edits ---- */

static uint32_t flush_pages(const struct work *work)
{
    return bt_op_pages(&work->env->meta->tree, work->env->sm) - 2;
}

static cn_status flush_if(struct work *work)
{
    if (sm_pending_count(&work->edit) <= SM_PENDING_FLUSH_AT) return CN_OK;
    return bt_meta_flush_frees(work->env->meta, work->env->sm, &work->edit);
}

/* Puts one free into the pending buffer, which is flushed first when it could not take it. */
static cn_status free_one(struct work *work, const fmt_pref *page, const struct fmt_lob *lob)
{
    if (sm_pending_count(&work->edit) + 1 >= SM_PENDING_MAX)
        CN_TRY(bt_meta_flush_frees(work->env->meta, work->env->sm, &work->edit));
    if (page != nullptr)
        sm_free(&work->edit, page->page_id, 1, page->write_gen);
    else
        sm_free_lob(&work->edit, lob);
    return CN_OK;
}

static cn_status edit_begin(struct work *work, uint32_t pages, struct sch_wait_desc *wait)
{
    CN_TRY(sch_edit_begin(work->env->sch, work->env->gate, wait));
    memset(&work->edit, 0, sizeof work->edit);
    const cn_status status = sm_reserve_pages(work->env->sm, &work->edit, pages, SM_MAINTENANCE);
    if (status != CN_OK) sch_edit_end(work->env->sch, work->env->gate);
    return status;
}

/* The last flush, then the reservation and the edit end. A failure after the first change halts writes. */
static cn_status edit_end(struct work *work, cn_status status)
{
    if (status == CN_OK || status == CN_MISS) {
        const cn_status flushed = bt_meta_flush_frees(work->env->meta, work->env->sm, &work->edit);
        if (flushed != CN_OK) status = flushed;
    }
    if (status != CN_OK && status != CN_MISS && work->edit.changed)
        buf_file_halt(work->env->pool, sm_slot(work->env->sm), status);
    sm_unreserve_pages(work->env->sm, &work->edit);
    sch_edit_end(work->env->sch, work->env->gate);
    return status;
}

static cn_status meta_put(struct work *work, cn_slice key, cn_slice val)
{
    CN_TRY(flush_if(work));
    bt_tree *meta = &work->env->meta->tree;
    cn_status status = bt_put(work->env->pool, work->env->sm, &work->edit, meta, key, val, BT_PUT_UPSERT, nullptr);
    // A read error inside an edit is retried once, because a write changes its entry only at its end.
    if (status == CN_ERR_IO)
        status = bt_put(work->env->pool, work->env->sm, &work->edit, meta, key, val, BT_PUT_UPSERT, nullptr);
    return status;
}

static cn_status meta_del(struct work *work, cn_slice key)
{
    CN_TRY(flush_if(work));
    bt_tree *meta = &work->env->meta->tree;
    cn_status status = bt_del(work->env->pool, work->env->sm, &work->edit, meta, key, nullptr);
    if (status == CN_ERR_IO) status = bt_del(work->env->pool, work->env->sm, &work->edit, meta, key, nullptr);
    return status == CN_EOF ? CN_OK : status;
}

/* Writes the KS_TREEDIR row of the tree in work->base, or removes it once the tree is empty. */
static cn_status treedir_write(struct work *work)
{
    struct store_key dir;
    store_key_treedir(&dir, work->tag, work->graph, work->index);
    if (work->base.ref.root.page_id == 0) return meta_del(work, store_key_slice(&dir));
    struct fmt_tree_ref ref = work->base.ref;
    ref.n_pages = atomic_load_explicit(&work->base.n_pages, memory_order_relaxed);
    ref.n_entries = atomic_load_explicit(&work->base.n_entries, memory_order_relaxed);
    uint8_t val[64];
    base_wcursor out = {val, val + sizeof val};
    if (!fmt_tree_ref_encode(&ref, &out)) return CN_ERR_CORRUPT_PAGE;
    return meta_put(work, store_key_slice(&dir), (cn_slice){val, (size_t)(out.p - val)});
}

static void drain_key(struct store_key *key, uint16_t tag, uint64_t graph, uint64_t index, cn_slice start)
{
    store_key_tag(key, FMT_KS_DRAIN);
    store_key_u16(key, tag);
    store_key_u64(key, graph);
    store_key_u64(key, index);
    store_key_bytes(key, start);
}

/* ---- deletions: trim, and the delta ranges of the purge ---- */

static void bytes_reverse(uint8_t *p, uint32_t n)
{
    for (uint32_t i = 0; i < n / 2; i++) {
        const uint8_t t = p[i];
        p[i] = p[n - 1 - i];
        p[n - 1 - i] = t;
    }
}

/* The record at off in the list moves behind the records after it. */
static void rec_to_end(struct work *work, uint32_t off)
{
    const uint32_t size = 10 + (uint32_t)(work->list[off] << 8 | work->list[off + 1]), all = work->list_used - off;
    bytes_reverse(work->list + off, size);
    bytes_reverse(work->list + off + size, all - size);
    bytes_reverse(work->list + off, all);
}

/* Reads up to 64 leaves of [lo, hi) from the position of the task: the entries that a trim may remove (aborted, or
 * committed at or below the horizon), or every entry for a purge. The position moves only once their edits are done. A
 * reader of the live delta takes the newest visible version of a key, so the newest committed candidate of a key is
 * deleted after its older ones. A step that stops inside the key keeps it, and the next step starts at it. */
static cn_status delete_read(struct task *task, bool trim)
{
    struct work *work = task->w;
    work->list_used = work->list_done = 0;
    work->range_end = work->resume_set = false;
    cn_status status = task->del_set ? bt_seek(&work->dc, work->env->pool, work->env->sm, work->live,
                                               (cn_slice){task->del, task->del_len}, BT_GT)
                                     : bt_seek(&work->dc, work->env->pool, work->env->sm, work->live,
                                               store_key_slice(&work->lo), BT_GE);
    uint64_t leaf = 0;
    uint32_t leaves = 0, head = UINT32_MAX;
    uint8_t group[FMT_KEY_MAX], before[STORE_DKEY_MAX];
    uint16_t group_len = 0, before_len = 0;
    bool in_group = false, before_set = false;
    for (; status == CN_OK; status = bt_next(&work->dc)) {
        cn_slice key, val, logical;
        bool lob = false;
        uint64_t writer = 0;
        uint32_t stmt = 0;
        status = bt_entry(&work->dc, &key, &val, &lob);
        if (status != CN_OK) break;
        if (!store_suffix_split(key, &logical, &writer, &stmt)) {
            status = CN_ERR_CORRUPT_PAGE;
            break;
        }
        if (store_key_cmp(logical, store_key_slice(&work->hi)) >= 0) break;
        const bool same = in_group && store_key_cmp(logical, (cn_slice){group, group_len}) == 0;
        if (!same) {
            if (head != UINT32_MAX) rec_to_end(work, head);
            head = UINT32_MAX;
            memcpy(group, logical.ptr, logical.len);
            group_len = (uint16_t)logical.len;
            in_group = true;
        }
        const uint64_t here = bt_cursor_leaf(&work->dc);
        if ((here != leaf && ++leaves > LEAVES_MAX) || work->list_used + 10 + key.len > MEM_SLAB_BYTES) {
            bt_cursor_close(&work->dc);
            if (head != UINT32_MAX) {
                const uint32_t size = 10 + (uint32_t)(work->list[head] << 8 | work->list[head + 1]);
                memmove(work->list + head, work->list + head + size, work->list_used - head - size);
                work->list_used -= size;
                memcpy(work->resume, before, before_len);
                work->resume_len = before_len;
                work->resume_set = before_set;
            }
            return CN_OK;
        }
        leaf = here;
        bool pick = !trim && (!work->keep_writer || writer != work->keep_writer || stmt < work->keep_stmt);
        if (trim) {
            struct txn_status state;
            status = status_of(work, writer, &state);
            if (status != CN_OK) break;
            pick = state.state == TXN_ABORTED || (state.state == TXN_COMMITTED && state.csn <= work->horizon);
            if (pick && state.state == TXN_COMMITTED && head == UINT32_MAX) {
                head = work->list_used;
                memcpy(before, work->resume, work->resume_len);
                before_len = work->resume_len;
                before_set = work->resume_set;
            }
        }
        memcpy(work->resume, key.ptr, key.len);
        work->resume_len = (uint16_t)key.len;
        work->resume_set = true;
        if (pick) {
            uint8_t *rec = work->list + work->list_used;
            rec[0] = (uint8_t)(work->resume_len >> 8);
            rec[1] = (uint8_t)work->resume_len;
            memcpy(rec + 2, &here, 8);
            memcpy(rec + 10, work->resume, work->resume_len);
            work->list_used += 10 + work->resume_len;
        }
    }
    bt_cursor_close(&work->dc);
    if (status != CN_OK && status != CN_EOF) return status;
    if (head != UINT32_MAX) rec_to_end(work, head);
    work->range_end = true;
    return CN_OK;
}

static void delete_commit(struct task *task)
{
    const struct work *work = task->w;
    if (!work->resume_set) return;
    memcpy(task->del, work->resume, work->resume_len);
    task->del_len = work->resume_len;
    task->del_set = true;
}

static cn_slice cand_key(const struct work *work, uint32_t off, uint64_t *leaf)
{
    const uint8_t *rec = work->list + off;
    memcpy(leaf, rec + 2, 8);
    return (cn_slice){rec + 10, (size_t)(rec[0] << 8 | rec[1])};
}

/* Deletes the candidates in edits as large as the reservation bound allows, each delete under its key guard, then
 * rebalances each touched leaf. The edit that ends a range also deletes final, when given. */
static cn_status delete_edits(struct work *work, cn_slice final, struct sch_wait_desc *wait)
{
    const uint32_t op_d = bt_op_pages(work->live, work->env->sm), flush = flush_pages(work),
                   op_m = bt_op_pages(&work->env->meta->tree, work->env->sm);
    const uint32_t per_edit = (SM_RESERVE_MAX - op_m - 3 * flush) / (2 * (op_d + flush));
    struct txn_mgr *mgr = work->store->mgr;
    for (;;) {
        const bool last = work->range_end && final.len != 0;
        if (work->list_done == work->list_used && !last) return CN_OK;
        CN_TRY(edit_begin(work, per_edit * 2 * (op_d + flush) + op_m + 3 * flush, wait));
        // Readers of the current view seek again when this moves.
        atomic_fetch_add_explicit(work->env->fold_gen, 1, memory_order_release);
        cn_status status = CN_OK;
        const uint32_t first = work->list_done;
        for (uint32_t count = 0; status == CN_OK && count < per_edit && work->list_done < work->list_used; count++) {
            uint64_t leaf = 0;
            const cn_slice key = cand_key(work, work->list_done, &leaf);
            cn_slice logical;
            uint64_t writer = 0;
            uint32_t stmt = 0;
            if (!store_suffix_split(key, &logical, &writer, &stmt)) {
                status = CN_ERR_CORRUPT_PAGE;
                break;
            }
            status = flush_if(work);
            if (status != CN_OK) break;
            if (work->keep_writer) {
                struct bt_update *items = (void *)work->cells;
                uint32_t n = 0, off = work->list_done;
                while (off < work->list_used && n < MEM_SLAB_BYTES / sizeof *items) {
                    uint64_t page;
                    cn_slice next = cand_key(work, off, &page);
                    if (page != leaf) break;
                    items[n++].key = next;
                    off += 10 + (uint32_t)next.len;
                }
                uint32_t done = 0;
                status = bt_del_leaf(work->env->pool, work->env->sm, &work->edit, work->live, items, n, &done);
                for (uint32_t j = 0; j < done; j++) work->list_done += 10 + (uint32_t)items[j].key.len;
                continue;
            }
            txn_key_guard(mgr, logical);
            status = bt_del(work->env->pool, work->env->sm, &work->edit, work->live, key, &work->miss);
            if (status == CN_ERR_IO && work->edit.changed)
                status = bt_del(work->env->pool, work->env->sm, &work->edit, work->live, key, &work->miss);
            txn_key_unguard(mgr, logical);
            if (status == CN_EOF) status = CN_OK;
            if (status == CN_OK) work->list_done += 10 + (uint32_t)key.len;
        }
        uint64_t prev = 0;
        for (uint32_t off = first; (status == CN_OK || status == CN_MISS) && off < work->list_done;) {
            uint64_t leaf = 0;
            const cn_slice key = cand_key(work, off, &leaf);
            off += 10 + (uint32_t)key.len;
            if (leaf == prev) continue;
            prev = leaf;
            cn_status balanced = flush_if(work);
            if (balanced == CN_OK)
                balanced = bt_rebalance(work->env->pool, work->env->sm, &work->edit, work->live, key);
            if (balanced != CN_OK) status = balanced;
        }
        const bool finished = status == CN_OK && last && work->list_done == work->list_used;
        if (finished) status = meta_del(work, final);
        status = edit_end(work, status);
        if (status == CN_MISS) {
            CN_TRY(bt_miss_wait(&work->miss));
            continue;
        }
        CN_TRY(status);
        if (finished) return CN_OK;
    }
}

/* No other writer can commit between the merge snapshot and this cut. Leave later statements of the rebuilding
 * transaction above the replacement base. */
cn_status store_rebuild_trim(struct txn *txn)
{
    const struct txn_rebuild *r = txn_rebuild_get(txn);
    if (!r->folded) return CN_OK;
    struct store *store = txn_env(txn)->store;
    struct run_ctx ctx = {.runtime = store->runtime, .pool = txn_env(txn)->pool, .account = r->account};
    struct task task = {0};
    CN_TRY(work_open(&task, store, &ctx, KIND_TRIM));
    struct work *w = task.w;
    w->live = txn_view(txn)->delta;
    w->keep_writer = txn_id(txn);
    w->keep_stmt = r->stmt;
    cn_status status = CN_OK;
    for (uint32_t i = 0; status == CN_OK && i < r->n_lobs; i++) {
        status = edit_begin(w, flush_pages(w), nullptr);
        if (status == CN_OK) status = edit_end(w, free_one(w, nullptr, &r->lobs[i]));
    }
    for (uint32_t i = 0; status == CN_OK && i < r->n_trees; i++) {
        store_key_prefix(&w->lo, r->trees[i].tag, r->trees[i].graph, r->trees[i].index);
        if (r->prop) store_key_u64(&w->lo, r->prop);
        w->hi = w->lo;
        key_succ(&w->hi);
        task.del_set = false;
        do {
            status = delete_read(&task, false);
            if (status == CN_OK) status = delete_edits(w, (cn_slice){0}, nullptr);
            if (status == CN_OK) delete_commit(&task);
        } while (status == CN_OK && !w->range_end);
    }
    work_close(&task);
    return status;
}

/* ---- trim ---- */

/* The first KS_DRAIN row of the current meta whose tree the step can claim becomes the trim row of the task. CN_EOF
 * when there is none, CN_ERR_BUSY when other steps hold every tree of the first 64. */
static cn_status first_row(struct task *task)
{
    struct work *work = task->w;
    struct store_key from, got;
    store_key_tag(&from, FMT_KS_DRAIN);
    uint8_t val[FMT_INNER_KEY_MAX + 16];
    uint32_t len = 0;
    for (uint32_t probe = 0; probe < PROBE_MAX; probe++) {
        bool found = false;
        CN_TRY(
            meta_seek(work, txn_view(work->ro)->meta, store_key_slice(&from), 2, &got, val, sizeof val, &len, &found));
        if (!found) return probe == 0 ? CN_EOF : CN_ERR_BUSY;
        if (got.len < DRAIN_HEAD || fmt_keyspace(rd16(got.b + 2)) == nullptr) return CN_ERR_CORRUPT_PAGE;
        tree_set(work, rd16(got.b + 2), base_be64(got.b + 4), base_be64(got.b + 12));
        if (claim_take(work)) {
            task->t_tag = work->tag;
            task->t_graph = work->graph;
            task->t_index = work->index;
            task->ta_len = (uint16_t)(got.len - DRAIN_HEAD);
            memcpy(task->ta, got.b + DRAIN_HEAD, task->ta_len);
            task->trimming = true;
            task->del_set = false;
            return CN_OK;
        }
        from = got;
        from.b[from.len++] = 0;
    }
    return CN_ERR_BUSY;
}

/* The trim row of the task, read again at each step: [lo, hi) and the horizon; *found is false once it is gone. */
static cn_status trim_row(struct task *task, bool *found)
{
    struct work *work = task->w;
    tree_set(work, task->t_tag, task->t_graph, task->t_index);
    struct store_key dkey;
    drain_key(&dkey, task->t_tag, task->t_graph, task->t_index, (cn_slice){task->ta, task->ta_len});
    uint8_t val[FMT_INNER_KEY_MAX + 16];
    uint32_t len = 0;
    CN_TRY(meta_get(work, txn_view(work->ro)->meta, store_key_slice(&dkey), val, sizeof val, &len, found));
    if (!*found) return CN_OK;
    struct fmt_drain_row row;
    base_cursor cur = {val, val + len};
    if (!fmt_drain_row_decode(&cur, &row) || cur.p != cur.end) return CN_ERR_CORRUPT_PAGE;
    work->horizon = row.horizon;
    store_key_prefix(&work->lo, work->tag, work->graph, work->index);
    work->hi = work->lo;
    if (row.range_end.len == 0)
        key_succ(&work->hi);
    else
        store_key_bytes(&work->hi, row.range_end);
    store_key_bytes(&work->lo, (cn_slice){task->ta, task->ta_len});
    return CN_OK;
}

/* One trim step of the task's row, or of the first row; CN_EOF when no row is left. */
static cn_status trim_run(struct task *task, struct sch_wait_desc *wait)
{
    struct work *work = task->w;
    while (work->phase == T_FIND) {
        CN_TRY(begin_current(work, wait));
        if (!task->trimming) CN_TRY(first_row(task));
        bool found = false;
        CN_TRY(trim_row(task, &found));
        if (!found) {
            task->trimming = false;
            claim_drop(work);
            continue;
        }
        if (!claim_take(work)) return CN_ERR_BUSY;
        CN_TRY(delete_read(task, true));
        // A status read while a freeze passed may come from the frozen view, where a later commit reads as aborted.
        if (!txn_view(work->ro)->frozen) {
            work->phase = T_EDIT;
            break;
        }
        ro_end(work);
    }
    struct store_key dkey;
    drain_key(&dkey, work->tag, work->graph, work->index, (cn_slice){task->ta, task->ta_len});
    CN_TRY(delete_edits(work, store_key_slice(&dkey), wait));
    delete_commit(task);
    if (work->range_end) task->trimming = false;
    return CN_OK;
}

/* ---- drain: the input ---- */

/* The base key of a logical one. */
static uint32_t base_key(const struct work *work, cn_slice logical, uint8_t *out)
{
    return store_base_key(work->tag, work->packed, (cn_slice){logical.ptr + work->plen, logical.len - work->plen}, out);
}

static bool below_upper(const struct work *work, cn_slice logical, cn_slice upper)
{
    if (upper.len == 0) return true;
    uint8_t bkey[FMT_KEY_MAX];
    return store_key_cmp((cn_slice){bkey, base_key(work, logical, bkey)}, upper) < 0;
}

/* The key of the entry at which cur stands: that of a slotted entry, or the key columns of the first row of a packed
 * block. */
static cn_status entry_key(struct work *work, bt_cursor *cur, uint8_t *out, uint32_t *len)
{
    if (work->packed) {
        CN_TRY(bt_block(cur, &work->in));
        *len = work->in.key_cols * 8u;
        for (uint32_t col = 0; col < work->in.key_cols; col++) base_put_be64(out + 8 * col, work->in.columns[col][0]);
        return CN_OK;
    }
    cn_slice key, val;
    bool lob = false;
    CN_TRY(bt_entry(cur, &key, &val, &lob));
    memcpy(out, key.ptr, key.len);
    *len = (uint32_t)key.len;
    return CN_OK;
}

/* Decodes the base row at which the base cursor stands, as a logical key and in the value form that the delta holds. */
static cn_status in_decode(struct work *work)
{
    struct row *row = &work->brow;
    struct store_key prefix;
    store_key_prefix(&prefix, work->tag, work->graph, work->index);
    memcpy(row->key, prefix.b, prefix.len);
    uint32_t key_len = prefix.len, val_len = 0;
    row->lob = false;
    if (!work->packed) {
        cn_slice key, val;
        bool lob = false;
        CN_TRY(bt_entry(&work->bc, &key, &val, &lob));
        if (key.len > FMT_KEY_MAX - prefix.len || val.len > FMT_INLINE_VALUE_MAX) return CN_ERR_CORRUPT_PAGE;
        memcpy(row->key + key_len, key.ptr, key.len);
        memcpy(row->val, val.ptr, val.len);
        row->key_len = (uint16_t)(key_len + key.len);
        row->val_len = (uint16_t)val.len;
        row->lob = lob;
        return CN_OK;
    }
    const struct fmt_block *blk = &work->in;
    const uint32_t idx = work->in_row;
    for (uint32_t col = 0; col < blk->key_cols; col++) {
        const uint32_t width = store_col_bytes(work->tag, col);
        if (width < 8 && blk->columns[col][idx] >> (8 * width) != 0) return CN_ERR_CORRUPT_PAGE;
        for (uint32_t i = 0; i < width; i++)
            row->key[key_len++] = (uint8_t)(blk->columns[col][idx] >> (8 * (width - 1 - i)));
    }
    for (uint32_t col = blk->key_cols; col < blk->arity; col++, val_len += 8)
        base_put_le64(row->val + val_len, blk->columns[col][idx]);
    if (blk->has_value) {
        const struct fmt_value_ref *val = &blk->values[idx];
        row->lob = val->tag == FMT_TAG_LOB_REF;
        if (!row->lob) row->val[val_len++] = val->tag;
        if (val->body.len > FMT_INLINE_VALUE_MAX - val_len) return CN_ERR_CORRUPT_PAGE;
        if (val->body.len != 0) {
            memcpy(row->val + val_len, val->body.ptr, val->body.len);
            val_len += (uint32_t)val->body.len;
        } else if (val->tag == FMT_TAG_INTEGER || val->tag == FMT_TAG_FLOAT) {
            base_put_le64(row->val + val_len, val->scalar);
            val_len += 8;
        }
    }
    row->key_len = (uint16_t)key_len;
    row->val_len = (uint16_t)val_len;
    return CN_OK;
}

/* The base cursor has moved to a new entry: takes its first row, and whether it opens the next leaf. */
static cn_status in_take(struct work *work, cn_status status)
{
    work->b_has = work->b_next = false;
    if (status == CN_EOF) {
        work->b_eof = true;
        return CN_OK;
    }
    CN_TRY(status);
    if (work->packed) {
        CN_TRY(bt_block(&work->bc, &work->in));
        if (work->in.n_rows == 0) return CN_ERR_CORRUPT_PAGE;
        work->in_row = 0;
    }
    work->b_next = bt_cursor_leaf(&work->bc) != work->leaf.page_id;
    work->b_has = !work->b_next;
    return in_decode(work);
}

static cn_status in_next(struct work *work)
{
    if (work->packed && ++work->in_row < work->in.n_rows) return in_decode(work);
    return in_take(work, bt_next(&work->bc));
}

/* Enters the leaf in which the base cursor stands: its span, its place in the step, and its longest key. */
static cn_status leaf_enter(struct work *work)
{
    cn_slice upper;
    bool last = false;
    CN_TRY(bt_cursor_leaf_span(&work->bc, &work->leaf, &upper, &last));
    memcpy(work->upper, upper.ptr, upper.len);
    work->upper_len = (uint16_t)upper.len;
    work->last_child = last;
    work->in_leaves[work->n_in++] = work->leaf;
    work->b_has = true;
    work->b_next = false;
    if (work->packed) {
        work->key_hi = 8u * work->info->key_cols;
        return CN_OK;
    }
    // The rest of the leaf may be copied into new leaves if the step stops inside it, so its keys bound their cells.
    uint8_t first[FMT_KEY_MAX];
    uint32_t first_len = 0;
    CN_TRY(entry_key(work, &work->bc, first, &first_len));
    cn_status status =
        bt_seek(&work->xc, work->env->pool, work->env->sm, &work->base, (cn_slice){first, first_len}, BT_GE);
    for (; status == CN_OK && bt_cursor_leaf(&work->xc) == work->leaf.page_id; status = bt_next(&work->xc)) {
        cn_slice key, val;
        bool lob = false;
        status = bt_entry(&work->xc, &key, &val, &lob);
        if (status != CN_OK) break;
        if (key.len > work->key_hi) work->key_hi = (uint32_t)key.len;
    }
    bt_cursor_close(&work->xc);
    return status == CN_EOF ? CN_OK : status;
}

/* Seeks the base cursor to the first entry of the input leaf that covers key: the leaf of the last entry at or below
 * key, or the next one when key is at or past that leaf's bound. starts_parent: no leaf of its parent comes before it.
 */
static cn_status locate(struct work *work, cn_slice key)
{
    buf_pool *pool = work->env->pool;
    struct sm *map = work->env->sm;
    uint8_t bkey[FMT_KEY_MAX], ent[FMT_KEY_MAX], first[FMT_KEY_MAX];
    const uint32_t bkey_len = base_key(work, key, bkey);
    uint32_t ent_len = 0, first_len = 0;
    cn_slice upper;
    bool last = false;
    fmt_pref leaf;
    cn_status status = bt_seek(&work->xc, pool, map, &work->base, (cn_slice){bkey, bkey_len}, BT_LE);
    if (status == CN_EOF) {
        bt_cursor_close(&work->xc);
        work->starts_parent = true;
        return bt_seek(&work->bc, pool, map, &work->base, (cn_slice){nullptr, 0}, BT_GE);
    }
    CN_TRY(status);
    CN_TRY(entry_key(work, &work->xc, ent, &ent_len));
    CN_TRY(bt_seek(&work->bc, pool, map, &work->base, (cn_slice){ent, ent_len}, BT_GE));
    CN_TRY(bt_cursor_leaf_span(&work->bc, &leaf, &upper, &last));
    if (upper.len != 0 && store_key_cmp((cn_slice){bkey, bkey_len}, upper) >= 0) {
        bt_cursor_close(&work->xc);
        work->starts_parent = last;
        memcpy(first, upper.ptr, upper.len);
        return bt_seek(&work->bc, pool, map, &work->base, (cn_slice){first, upper.len}, BT_GE);
    }
    // key falls in this leaf: walk back to its first entry, then ask the leaf before it whether it ended its parent.
    memcpy(first, ent, ent_len);
    first_len = ent_len;
    for (status = bt_prev(&work->xc); status == CN_OK && bt_cursor_leaf(&work->xc) == leaf.page_id;
         status = bt_prev(&work->xc))
        CN_TRY(entry_key(work, &work->xc, first, &first_len));
    work->starts_parent = status == CN_EOF;
    if (status == CN_OK) {
        CN_TRY(entry_key(work, &work->xc, ent, &ent_len));
        CN_TRY(bt_seek(&work->bc, pool, map, &work->base, (cn_slice){ent, ent_len}, BT_GE));
        CN_TRY(bt_cursor_leaf_span(&work->bc, &leaf, &upper, &last));
        work->starts_parent = last;
    } else if (status != CN_EOF) {
        return status;
    }
    bt_cursor_close(&work->xc);
    return bt_seek(&work->bc, pool, map, &work->base, (cn_slice){first, first_len}, BT_GE);
}

/* Takes the entry of the delta cursor as the next group, or notes the end of the tree's range. */
static cn_status delta_take(struct work *work, cn_status status)
{
    work->d_has = false;
    if (status == CN_EOF) {
        work->d_eof = true;
        return CN_OK;
    }
    CN_TRY(status);
    cn_slice key, val, logical;
    bool lob = false;
    uint64_t writer = 0;
    uint32_t stmt = 0;
    CN_TRY(bt_entry(&work->dc, &key, &val, &lob));
    if (!store_suffix_split(key, &logical, &writer, &stmt)) return CN_ERR_CORRUPT_PAGE;
    struct store_key prefix;
    store_key_prefix(&prefix, work->tag, work->graph, work->index);
    if (!has_prefix(logical, &prefix)) {
        work->d_eof = true;
        return CN_OK;
    }
    key_set(&work->dkey, logical);
    work->d_has = true;
    return CN_OK;
}

/* ---- drain: the output ---- */

static cn_status cells_take(struct work *work)
{
    struct fmt_inner_cell got[8];
    for (uint32_t taken; (taken = bt_build_take_cells(&work->bld, got, 8)) != 0;)
        for (uint32_t i = 0; i < taken; i++) {
            if (work->n_cells == OUT_MAX) return CN_ERR_ARGUMENT;
            struct cell *cell = &work->cells[work->n_cells++];
            cell->child = got[i].child;
            cell->rows = got[i].rows;
            cell->key_len = (uint16_t)got[i].key.len;
            cell->sum_len = (uint16_t)got[i].summary.len;
            memcpy(cell->key, got[i].key.ptr, got[i].key.len);
            memcpy(cell->sum, got[i].summary.ptr, got[i].summary.len);
            work->cell_bytes += CELL_FIXED + cell->key_len + cell->sum_len;
        }
    return CN_OK;
}

static cn_status wait_of(const struct work *work, cn_status status, struct sch_wait_desc *wait)
{
    if (status == CN_WAIT) *wait = work->bld.wait;
    return status;
}

/* Gives the gathered packed rows to the builder. The block stays until it is taken whole. */
static cn_status block_flush(struct work *work, struct sch_wait_desc *wait)
{
    struct fmt_block *block = work->out_block;
    if (block->n_rows == 0) return CN_OK;
    const bool summed = work->info->summary == 1;
    for (uint32_t idx = 0; summed && idx < block->n_rows; idx++)
        CN_TRY(store_row_summary(work->env, &block->values[idx], &work->out_sums[idx]));
    CN_TRY(wait_of(work, bt_build_add_block(&work->bld, block, summed ? work->out_sums : nullptr), wait));
    block->n_rows = 0;
    work->out_used = 0;
    return cells_take(work);
}

/* Puts one row into the packed block: its key columns, then its other columns and value. */
static cn_status block_row(struct work *work, const struct row *row)
{
    struct fmt_block *block = work->out_block;
    const uint32_t idx = block->n_rows, extra = (uint32_t)(work->info->arity - work->info->key_cols) * 8;
    uint32_t pos = work->plen;
    for (uint32_t col = 0; col < work->info->key_cols; col++) {
        const uint32_t width = store_col_bytes(work->tag, col);
        if (row->key_len < pos + width) return CN_ERR_CORRUPT_PAGE;
        uint64_t val = 0;
        for (uint32_t i = 0; i < width; i++) val = val << 8 | row->key[pos + i];
        block->columns[col][idx] = val;
        pos += width;
    }
    // A keyspace without a value holds a null in the delta, because a log PUT carries at least one byte. The base row
    // has none.
    const bool null_only = !work->info->has_value && row->val_len == extra + 1 && row->val[extra] == FMT_TAG_NULL;
    const uint32_t val_len = null_only ? extra : row->val_len;
    if (pos != row->key_len || val_len < extra || (work->info->has_value ? val_len == extra : val_len != extra))
        return CN_ERR_CORRUPT_PAGE;
    for (uint32_t col = work->info->key_cols; col < work->info->arity; col++)
        block->columns[col][idx] = base_le64(row->val + (col - work->info->key_cols) * 8);
    if (work->info->has_value) {
        uint8_t *bytes = work->out_vals + work->out_used;
        const uint32_t len = row->val_len - extra;
        memcpy(bytes, row->val + extra, len);
        work->out_used += len;
        block->values[idx] = row->lob ? (struct fmt_value_ref){.body = {bytes, len}, .tag = FMT_TAG_LOB_REF}
                                      : (struct fmt_value_ref){.body = {bytes + 1, len - 1}, .tag = bytes[0]};
    }
    block->n_rows++;
    return CN_OK;
}

/* Copies the large value of a folded delta version page by page into new pages of the step's owner. */
static cn_status lob_copy(struct work *work, struct sch_wait_desc *wait)
{
    struct row *row = &work->out;
    const uint32_t extra = work->packed ? (uint32_t)(work->info->arity - work->info->key_cols) * 8 : 0;
    if (!work->lob_open) {
        struct fmt_lob lob;
        base_cursor cur = {row->val + extra, row->val + row->val_len};
        if (!fmt_lob_decode(&cur, &lob) || cur.p != cur.end) return CN_ERR_CORRUPT_PAGE;
        work->lob_src = lob_loc_of(work->env->pool, work->env->sm, &lob);
        const struct lob_target target = {.ctx = work->ctx,
                                          .meta = work->env->meta,
                                          .sm = work->env->sm,
                                          .owner = work->owner,
                                          .file = sm_slot(work->env->sm)};
        CN_TRY(lob_write_begin(&work->lw, &target, lob.inner_tag));
        work->lw.cls = SM_MAINTENANCE;
        work->lob_open = true;
        work->lob_off = 0;
        work->chunk_len = 0;
        work->lob_pages += lob.len / FMT_PAGE_SIZE + 1;
    }
    cn_status status = CN_OK;
    for (;;) {
        if (work->chunk_len != 0) {
            status = lob_write(&work->lw, (cn_slice){work->chunk, work->chunk_len});
            if (status != CN_OK) break;
            work->lob_off += work->chunk_len;
            work->chunk_len = 0;
        }
        if (work->lob_off == work->lob_src.lob.len) break;
        CN_TRY(lob_read(work->env->pool, work->env->sm, &work->lob_src, work->lob_off, work->chunk, sizeof work->chunk,
                        &work->chunk_len));
        if (work->chunk_len == 0) return CN_ERR_CORRUPT_PAGE;
    }
    lob_loc loc;
    if (status == CN_OK) status = lob_write_end(&work->lw, &loc);
    if (status == CN_WAIT) *wait = work->lw.wait;
    CN_TRY(status);
    work->lob_open = false;
    base_wcursor out = {row->val + extra, row->val + sizeof row->val};
    if (!fmt_lob_encode(&loc.lob, &out)) return CN_ERR_CORRUPT_PAGE;
    row->val_len = (uint16_t)(out.p - row->val);
    return CN_OK;
}

/* Gives work->out to the builder. out_pending stays set until it is taken, so a step that waits gives it again. */
static cn_status emit(struct work *work, struct sch_wait_desc *wait)
{
    struct row *row = &work->out;
    if (work->out_copy) {
        CN_TRY(lob_copy(work, wait));
        work->out_copy = false;
    }
    if (row->key_len - work->plen > work->key_hi) work->key_hi = row->key_len - work->plen;
    if (!work->packed) {
        uint8_t key[FMT_KEY_MAX];
        const uint32_t len = base_key(work, (cn_slice){row->key, row->key_len}, key);
        CN_TRY(wait_of(
            work, bt_build_add(&work->bld, (cn_slice){key, len}, (cn_slice){row->val, row->val_len}, row->lob), wait));
        work->out_pending = false;
        return cells_take(work);
    }
    if (work->out_block->n_rows == FMT_BLOCK_ROWS_MAX || row->val_len > out_room(work)) CN_TRY(block_flush(work, wait));
    CN_TRY(block_row(work, row));
    work->out_pending = false;
    return CN_OK;
}

/* The pages of the splice edit. They cover the splice twice over, or a new root and one operation, and the KS_TREEDIR
 * write, the KS_DRAIN write and the publication, one operation each. They also cover a flush before each of the four
 * and two at the end, and the flushes of the frees, 79 per flush. */
static uint32_t splice_pages(const struct work *work, uint32_t n_in, uint32_t n_lobs, uint32_t margin)
{
    const uint32_t op_b = bt_op_pages(&work->base, work->env->sm) + margin,
                   op_m = bt_op_pages(&work->env->meta->tree, work->env->sm) + margin, flush = op_m - 2,
                   frees = n_in + n_lobs + 1, flushes = 6 + (frees + SM_PENDING_MAX - 2) / (SM_PENDING_MAX - 1);
    const uint32_t splice = work->base_ref.height >= 2 ? 2 * op_b : 1 + op_b;
    return splice + 3 * op_m + flushes * flush;
}

/* The most leaves the packed rows waiting in the block can seal. The builder seals a leaf only when the next row does
 * not fit, and a row is its columns, a value of at most 1,000 bytes and, at the start of a part, the part's head: so
 * every leaf it seals is more than half full. The leaf under way may seal on the first row, which is the one more. */
static uint32_t pending_leaves(const struct work *work)
{
    const uint32_t rows = work->packed ? work->out_block->n_rows : 0;
    const uint32_t head = (uint32_t)work->info->arity * 22 + 16, row = (uint32_t)work->info->arity * 8 + 3;
    const uint32_t half = FMT_PAGE_SIZE / 2 - head;
    return rows == 0 ? 0 : 1 + (rows * row + work->out_used + head + half - 1) / half;
}

/* Whether the step may take one more item: after it, a stop that copies the rest of the input leaf into two more leaves
 * still keeps every bound. The leaves that the waiting packed rows may seal count as taken. When they do not fit, the
 * rows go to the builder first. */
static cn_status room(struct work *work, struct sch_wait_desc *wait, bool *allowed)
{
    const uint32_t cell_max = CELL_FIXED + work->key_hi + (work->info->summary != 0 ? FMT_INNER_SUMMARY_MAX : 0);
    const uint32_t pending = pending_leaves(work);
    bool fits = work->cell_bytes + (pending + 3) * cell_max <= BT_SPLICE_ROOM && work->n_cells + pending + 3 <= OUT_MAX;
    if (!fits && pending != 0) {
        CN_TRY(block_flush(work, wait));
        fits = work->cell_bytes + 3 * cell_max <= BT_SPLICE_ROOM && work->n_cells + 3 <= OUT_MAX;
    }
    *allowed = fits && work->lob_pages < LOB_PAGES_MAX && work->n_lobs < work->lob_max &&
               splice_pages(work, work->n_in + 1, work->n_lobs + 1, 2) <= SM_RESERVE_MAX;
    return CN_OK;
}

static cn_status sum_of(const struct row *row, int64_t *sum, uint64_t *folded)
{
    if (row->lob || row->val_len != 17 || row->val[0] != FMT_TAG_MERGE_SUM) return CN_ERR_CORRUPT_PAGE;
    *sum = (int64_t)base_le64(row->val + 1);
    *folded = base_le64(row->val + 9);
    return CN_OK;
}

static void sum_row(struct row *row, int64_t sum, uint64_t folded)
{
    row->val[0] = FMT_TAG_MERGE_SUM;
    base_put_le64(row->val + 1, (uint64_t)sum);
    base_put_le64(row->val + 9, folded);
    row->val_len = 17;
    row->lob = false;
}

/* A base row that the step replaces or deletes gives its large value to the splice edit. */
static cn_status list_lob(struct work *work, const struct row *row)
{
    if (!row->lob) return CN_OK;
    const uint32_t extra = work->packed ? (uint32_t)(work->info->arity - work->info->key_cols) * 8 : 0;
    base_cursor cur = {row->val + extra, row->val + row->val_len};
    if (!fmt_lob_decode(&cur, &work->lobs[work->n_lobs]) || cur.p != cur.end) return CN_ERR_CORRUPT_PAGE;
    work->n_lobs++;
    return CN_OK;
}

/* One logical key: its delta group folded at M over its base row, with the result in work->out when a row remains. */
static cn_status item(struct work *work, bool base_part, bool delta_part)
{
    struct row *out = &work->out;
    const struct row *base = &work->brow;
    const cn_slice src = base_part ? (cn_slice){base->key, base->key_len} : store_key_slice(&work->dkey);
    memcpy(out->key, src.ptr, src.len);
    out->key_len = (uint16_t)src.len;
    const cn_slice key_k = {out->key, out->key_len};
    int64_t sum = 0;
    uint64_t base_folded = 0;
    if (work->sum && base_part) CN_TRY(sum_of(base, &sum, &base_folded));
    bool folded = false, chosen = false, tomb = false;
    while (delta_part && work->d_has && store_key_cmp(store_key_slice(&work->dkey), key_k) == 0) {
        cn_slice key, val, logical;
        bool lob = false, yes = false;
        uint64_t writer = 0, csn = 0;
        uint32_t stmt = 0;
        CN_TRY(bt_entry(&work->dc, &key, &val, &lob));
        if (!store_suffix_split(key, &logical, &writer, &stmt) || val.len == 0 || val.len > STORE_DVAL_MAX)
            return CN_ERR_CORRUPT_PAGE;
        uint8_t copy[STORE_DVAL_MAX];
        memcpy(copy, val.ptr, val.len);
        const uint32_t len = (uint32_t)val.len;
        CN_TRY(foldable(work, writer, work->horizon, &yes, &csn));
        if (yes && work->sum) {
            if (copy[0] != FMT_DELTA_INCREMENT || len != 9 || lob) return CN_ERR_CORRUPT_PAGE;
            const int64_t add = (int64_t)base_le64(copy + 1);
            // Increments at or below the folded csn of the base are already in its sum.
            if (csn > base_folded && ckd_add(&sum, sum, add)) return CN_ERR_CORRUPT_PAGE;
            folded = true;
        } else if (yes && !chosen) {
            if (copy[0] > FMT_DELTA_TOMBSTONE) return CN_ERR_CORRUPT_PAGE;
            chosen = folded = true;
            tomb = copy[0] == FMT_DELTA_TOMBSTONE;
            memcpy(out->val, copy + 1, len - 1);
            out->val_len = (uint16_t)(len - 1);
            out->lob = lob;
        }
        CN_TRY(delta_take(work, bt_next(&work->dc)));
    }
    work->folded_any |= folded;
    key_set(&work->last, key_k);
    if (work->sum) {
        if (base_part || folded) {
            sum_row(out, sum, folded ? work->horizon : base_folded);
            work->out_pending = true;
        }
    } else if (chosen) {
        if (base_part) CN_TRY(list_lob(work, base));
        work->out_pending = !tomb;
        work->out_copy = !tomb && out->lob;
    } else if (base_part) {
        *out = *base;
        work->out_pending = true;
    }
    return base_part ? in_next(work) : CN_OK;
}

/* ---- drain: the step ---- */

static bool skipped(const struct task *task, uint16_t tag, uint64_t graph, uint64_t index)
{
    for (uint32_t i = 0; i < task->n_skip; i++)
        if (task->skip[i].tag == tag && task->skip[i].graph == graph && task->skip[i].index == index) return true;
    return false;
}

/* Reads at most 64 delta leaves from the position of the sweep, to find the first version committed at or below the
 * horizon in a tree that the step can claim. The tree is claimed before the freeze, so a purge that freed it meanwhile
 * shows in the frozen meta. This sets the tree and the start of its range, a, which is the shortest key above the delta
 * key before it. */
static cn_status scan(struct task *task, bool *found, bool *at_end)
{
    struct work *work = task->w;
    const uint64_t horizon = txn_merge_horizon(work->store->mgr);
    *found = *at_end = false;
    uint8_t past[STORE_DKEY_MAX];
    memcpy(past, task->pos, task->pos_len);
    memset(past + task->pos_len, 0xFF, FMT_VERSION_SUFFIX_BYTES);
    cn_status status = bt_seek(&work->dc, work->env->pool, work->env->sm, work->live,
                               (cn_slice){past, task->pos_len == 0 ? 0 : task->pos_len + FMT_VERSION_SUFFIX_BYTES},
                               task->pos_len == 0 ? BT_GE : BT_GT);
    key_set(&work->last, (cn_slice){task->pos, task->pos_len});
    uint64_t leaf = 0;
    uint32_t leaves = 0;
    while (status == CN_OK) {
        cn_slice key, val, logical;
        bool lob = false, yes = false;
        uint64_t writer = 0, csn = 0, graph = 0, index = 0;
        uint32_t stmt = 0;
        uint16_t tag = 0;
        status = bt_entry(&work->dc, &key, &val, &lob);
        if (status != CN_OK) break;
        if (!store_suffix_split(key, &logical, &writer, &stmt)) {
            status = CN_ERR_CORRUPT_PAGE;
            break;
        }
        const uint64_t here = bt_cursor_leaf(&work->dc);
        if (here != leaf && ++leaves > LEAVES_MAX) break;
        leaf = here;
        const bool tree = tree_of(logical, &tag, &graph, &index), skip = tree && skipped(task, tag, graph, index);
        if (tree && !skip) {
            status = foldable(work, writer, horizon, &yes, &csn);
            if (status != CN_OK) break;
            if (yes) {
                tree_set(work, tag, graph, index);
                if (claim_take(work)) {
                    key_sep(&work->a, store_key_slice(&work->last), logical, work->plen);
                    bt_cursor_close(&work->dc);
                    *found = true;
                    return CN_OK;
                }
                // Another step holds the tree: the pass goes on past it, and does not end as if nothing were left.
                task->pass_busy = true;
            }
        }
        if (skip || yes) {
            struct store_key next;
            store_key_prefix(&next, tag, graph, index);
            key_succ(&next);
            key_set(&work->last, logical);
            status = bt_seek(&work->dc, work->env->pool, work->env->sm, work->live, store_key_slice(&next), BT_GE);
            continue;
        }
        key_set(&work->last, logical);
        status = bt_next(&work->dc);
    }
    bt_cursor_close(&work->dc);
    if (status != CN_OK && status != CN_EOF) return status;
    *at_end = status == CN_EOF;
    task->pos_len = *at_end ? 0 : work->last.len;
    memcpy(task->pos, work->last.b, task->pos_len);
    return CN_OK;
}

/* Step 2's start: the base tree of the frozen view, the first input leaf and the builder. */
static cn_status prep(struct work *work)
{
    CN_TRY(tree_ref(work, work->view->meta, &work->base_ref, &work->has_base));
    work->has_base = work->has_base && work->base_ref.root.page_id != 0;
    if (!work->has_base) work->base_ref.root = (fmt_pref){0};
    bt_tree_init(&work->base, &work->base_ref, work->tree_id, work->tag);
    work->owner = txn_counter_next(work->store->mgr, FMT_SEQ_STAGING_OWNER);
    work->out_block->n_rows = 0;
    work->out_block->keyspace = work->tag;
    work->out_block->arity = work->info->arity;
    work->out_block->key_cols = work->info->key_cols;
    work->out_block->has_value = work->info->has_value;
    CN_TRY(bt_build_begin(&work->bld, work->ctx, work->env->meta, work->env->sm, work->owner, work->tag,
                          work->info->leaf_kind, work->info->arity, work->info->key_cols, work->tree_id, true));
    work->bld_open = true;
    work->bld.cls = SM_MAINTENANCE;
    CN_TRY(delta_take(
        work, bt_seek(&work->dc, work->env->pool, work->env->sm, work->view->delta, store_key_slice(&work->a), BT_GE)));
    if (!work->d_has) return CN_ERR_BUSY;
    if (!work->has_base) {
        // No base: one empty input leaf with no bound stands for the whole range.
        work->starts_parent = work->last_child = work->b_eof = true;
        return CN_OK;
    }
    CN_TRY(locate(work, store_key_slice(&work->dkey)));
    CN_TRY(in_take(work, CN_OK));
    if (!work->b_next) return CN_ERR_CORRUPT_PAGE;
    uint32_t len = 0;
    CN_TRY(entry_key(work, &work->bc, work->from, &len));
    work->from_len = (uint16_t)len;
    return leaf_enter(work);
}

/* The end of the range, b: the shortest key above the last one taken and at or below the next one that the step
 * leaves. */
static void set_b(struct work *work, bool base_next, bool delta_next)
{
    cn_slice next = {0};
    bool have = false;
    if (base_next) {
        next = (cn_slice){work->brow.key, work->brow.key_len};
        have = true;
    }
    if (delta_next && (!have || store_key_cmp(store_key_slice(&work->dkey), next) < 0)) {
        next = store_key_slice(&work->dkey);
        have = true;
    }
    if (have)
        key_sep(&work->b, store_key_slice(&work->last), next, work->plen);
    else
        work->b.len = 0;
}

/* Takes items until the step stops: inside a leaf when a bound would break, or at the end of a leaf when that is also
 * the end of its parent, after 256 leaves, or before a leaf with no delta key. */
static cn_status fold(struct work *work, struct sch_wait_desc *wait)
{
    for (;;) {
        if (work->out_pending) CN_TRY(emit(work, wait));
        const cn_slice upper = {work->upper, work->upper_len};
        const bool d_in = !work->rest && work->d_has && below_upper(work, store_key_slice(&work->dkey), upper);
        if (!work->b_has && !d_in) {
            if (work->rest) return CN_OK;
            bool ok = false;
            if (!work->last_child && work->b_next && work->d_has && work->n_in < IN_LEAVES_MAX)
                CN_TRY(room(work, wait, &ok));
            if (ok) {
                cn_slice next_upper;
                fmt_pref next;
                bool next_last = false;
                CN_TRY(bt_cursor_leaf_span(&work->bc, &next, &next_upper, &next_last));
                ok = below_upper(work, store_key_slice(&work->dkey), next_upper);
            }
            if (!ok) {
                set_b(work, work->b_next, work->d_has);
                return CN_OK;
            }
            CN_TRY(leaf_enter(work));
            continue;
        }
        if (!work->rest && work->folded_any) {
            bool ok = false;
            CN_TRY(room(work, wait, &ok));
            if (!ok) {
                // Stop inside the leaf: its other base rows are copied as they are, and nothing more is folded.
                set_b(work, work->b_has, d_in);
                work->rest = true;
                continue;
            }
        }
        if (work->rest) {
            work->out = work->brow;
            work->out_pending = true;
            CN_TRY(in_next(work));
            continue;
        }
        const int cmp =
            !work->b_has ? 1
            : !d_in      ? -1
                         : store_key_cmp((cn_slice){work->brow.key, work->brow.key_len}, store_key_slice(&work->dkey));
        CN_TRY(item(work, cmp <= 0, cmp >= 0));
    }
}

/* Step 3: the new leaves replace the input leaves in their parent, or become the tree. */
static cn_status splice(struct work *work)
{
    // The tree must still be the one that the step read. No other step holds it, but a bulk build may publish one.
    struct fmt_tree_ref now;
    bool found = false;
    CN_TRY(tree_ref(work, &work->env->meta->tree, &now, &found));
    if ((found ? now.root.page_id : 0) != work->base_ref.root.page_id) return CN_ERR_BUSY;
    atomic_fetch_add_explicit(work->env->fold_gen, 1, memory_order_release);
    if (!work->empty_tree) {
        for (uint32_t i = 0; i < work->n_cells; i++)
            work->icells[i] = (struct fmt_inner_cell){.child = work->cells[i].child,
                                                      .rows = work->cells[i].rows,
                                                      .key = {work->cells[i].key, work->cells[i].key_len},
                                                      .summary = {work->cells[i].sum, work->cells[i].sum_len}};
        const cn_slice from = {work->from, work->from_len},
                       until = {work->upper, work->last_child ? 0 : work->upper_len};
        CN_TRY(flush_if(work));
        cn_status status = bt_splice(work->env->pool, work->env->sm, &work->edit, &work->base, from, until,
                                     work->icells, work->n_cells);
        if (status == CN_ERR_IO && work->edit.changed)
            status = bt_splice(work->env->pool, work->env->sm, &work->edit, &work->base, from, until, work->icells,
                               work->n_cells);
        CN_TRY(status);
    } else if (work->has_base && work->base_ref.height >= 2) {
        CN_TRY(free_one(work, &work->base_ref.root, nullptr));
    }
    if (work->empty_tree) work->base.ref.root = (fmt_pref){0};
    for (uint32_t i = 0; i < work->n_in; i++) CN_TRY(free_one(work, &work->in_leaves[i], nullptr));
    for (uint32_t i = 0; i < work->n_lobs; i++) CN_TRY(free_one(work, nullptr, &work->lobs[i]));
    CN_TRY(treedir_write(work));
    struct store_key dkey;
    drain_key(&dkey, work->tag, work->graph, work->index, (cn_slice){work->a.b + work->plen, work->a.len - work->plen});
    uint8_t val[FMT_INNER_KEY_MAX + 16];
    base_wcursor out = {val, val + sizeof val};
    const struct fmt_drain_row row = {
        .range_end = {work->b.b + work->plen, work->b.len == 0 ? 0 : work->b.len - work->plen},
        .horizon = work->horizon};
    if (dkey.len > FMT_LEAF_KEY_MAX || !fmt_drain_row_encode(&row, &out)) return CN_ERR_ARGUMENT;
    CN_TRY(meta_put(work, store_key_slice(&dkey), (cn_slice){val, (size_t)(out.p - val)}));
    CN_TRY(flush_if(work));
    return bt_meta_publish(work->env->meta, work->env->sm, &work->edit, work->owner);
}

/* Ends a step before its edit: the builder and the large-value writer stop, and the staged pages of the owner are
 * reclaimed. A corrupt page stops drains of that tree for the life of the task. */
static void abandon(struct task *task, cn_status status)
{
    struct work *work = task->w;
    work->fail = status;
    if (status == CN_ERR_CORRUPT_PAGE && task->n_skip < SKIP_MAX)
        task->skip[task->n_skip++] = (struct skip){.tag = work->tag, .graph = work->graph, .index = work->index};
    if (work->bld_open) bt_build_abort(&work->bld);
    if (work->lob_open) lob_write_abort(&work->lw);
    work->bld_open = work->lob_open = false;
    memset(&work->edit, 0, sizeof work->edit);
    work->phase = D_RECLAIM;
}

static void pos_set(struct task *task)
{
    task->pos_len = task->w->last.len;
    memcpy(task->pos, task->w->last.b, task->pos_len);
}

static cn_status drain_run(struct task *task, struct sch_wait_desc *wait)
{
    struct work *work = task->w;
    for (;;) {
        cn_status status = CN_OK;
        switch (work->phase) {
        case D_BEGIN:
            CN_TRY(begin_current(work, wait));
            work->phase = D_SCAN;
            break;
        case D_SCAN: {
            bool found = false, at_end = false;
            CN_TRY(scan(task, &found, &at_end));
            if (!found) {
                const bool any = task->pass_folded || task->pass_busy;
                if (at_end) task->pass_folded = task->pass_busy = false;
                return at_end && !any ? CN_EOF : CN_OK;
            }
            work->phase = D_FREEZE;
            break;
        }
        case D_FREEZE:
            CN_TRY(freeze(work, wait));
            status = prep(work);
            if (status != CN_OK)
                abandon(task, status);
            else
                work->phase = D_FOLD;
            break;
        case D_FOLD:
            status = fold(work, wait);
            if (status == CN_WAIT) return status;
            if (status != CN_OK)
                abandon(task, status);
            else
                work->phase = D_END;
            break;
        case D_END: {
            status = block_flush(work, wait);
            bt_tree built;
            if (status == CN_OK) status = wait_of(work, bt_build_end(&work->bld, &built), wait);
            if (status == CN_OK) status = cells_take(work);
            if (status == CN_WAIT) return status;
            const bool whole = work->starts_parent && work->last_child;
            if (status != CN_OK) {
                abandon(task, status);
            } else if (!work->folded_any) {
                abandon(task, CN_OK);
                pos_set(task);
            } else {
                // Emptying the level-1 root empties the tree. bt_splice removes an emptied level-1 parent below the
                // root.
                work->empty_tree = work->n_cells == 0 && (!work->has_base || work->base_ref.height <= 1 ||
                                                          (whole && work->base_ref.height == 2));
                work->phase = D_SPLICE;
            }
            break;
        }
        case D_SPLICE:
            status = edit_begin(work, splice_pages(work, work->n_in, work->n_lobs, 0), wait);
            if (status == CN_WAIT) return status;
            if (status == CN_OK) status = edit_end(work, splice(work));
            if (status != CN_OK && !work->edit.changed) {
                abandon(task, status);
                break;
            }
            CN_TRY(status);
            pos_set(task);
            task->pass_folded = true;
            return CN_OK;
        default:
            for (bool done = work->owner == 0; !done;)
                CN_TRY(bt_meta_reclaim_step(work->env->meta, work->env->sm, &work->edit, work->owner, 64, wait, &done));
            return work->fail;
        }
    }
}

void store_delta_size(struct store *store, uint64_t *bytes, uint64_t *cap)
{
    const uint64_t onep = sm_file_pages(txn_mgr_env(store->mgr)->sm) * FMT_PAGE_SIZE / 100;
    *bytes = txn_delta_pages(store->mgr) * FMT_PAGE_SIZE;
    struct mem_stats stats;
    mem_stats_read(store->runtime, &stats);
    uint64_t floor = stats.limit / 64;
    if (floor < MIB4) floor = MIB4;
    *cap = onep > floor ? onep : floor;
}

/* A failed step ends its task even between the two thresholds. Wake waiting writers with the disk error or let
 * them begin so the next commit can start a new drain; a writer the disk error refuses starts one itself
 * (api_engine_begin), which needs the delta above its cap, so at or below it the gate is open. */
static void gate_update(struct store *store, cn_status status)
{
    uint64_t bytes = 0, cap = 0;
    store_delta_size(store, &bytes, &cap);
    uint8_t want = atomic_load_explicit(&store->delta_gate, memory_order_relaxed);
    if (bytes <= cap)
        want = GATE_CLEAR;
    else if (status == CN_ERR_DISK_FULL && (want != GATE_CLEAR || bytes > 2 * cap))
        want = GATE_FULL;
    else if (status != CN_OK)
        want = GATE_CLEAR;
    else if (want == GATE_FULL || bytes > 2 * cap)
        want = GATE_WAIT;
    if (atomic_exchange_explicit(&store->delta_gate, want, memory_order_relaxed) == want) return;
    txn_begin_gate_set(store->mgr, TXN_GATE_DELTA, want != GATE_CLEAR, want == GATE_FULL ? CN_ERR_DISK_FULL : CN_OK);
}

/* ---- purge ---- */

static cn_status vis_before(void *ctx, uint64_t writer, uint32_t stmt, bool *visible, uint64_t *csn)
{
    (void)stmt;
    struct work *work = ctx;
    struct txn_status state;
    CN_TRY(status_of(work, writer, &state));
    *visible = state.state == TXN_COMMITTED && state.csn < work->horizon;
    *csn = state.csn;
    return CN_OK;
}

/* The smallest instance at or above from with a KS_GRAPHS row in the frozen delta or a KS_GRAPHS tree. */
static cn_status next_instance(struct work *work, uint64_t from, uint64_t *inst, bool *any)
{
    struct store_key low, got;
    store_key_prefix(&low, FMT_KS_GRAPHS, from, 0);
    *any = false;
    cn_status status =
        bt_seek(&work->xc, work->env->pool, work->env->sm, work->view->delta, store_key_slice(&low), BT_GE);
    if (status == CN_OK) {
        cn_slice key, val;
        bool lob = false;
        status = bt_entry(&work->xc, &key, &val, &lob);
        if (status == CN_OK && key.len >= 10 && rd16(key.ptr) == FMT_KS_GRAPHS) {
            *inst = base_be64(key.ptr + 2);
            *any = true;
        }
    }
    bt_cursor_close(&work->xc);
    if (status != CN_OK && status != CN_EOF) return status;
    store_key_treedir(&low, FMT_KS_GRAPHS, from, 0);
    uint8_t val[64];
    uint32_t len = 0;
    bool found = false;
    CN_TRY(meta_seek(work, work->view->meta, store_key_slice(&low), 4, &got, val, sizeof val, &len, &found));
    if (found && got.len >= 12 && (!*any || base_be64(got.b + 4) < *inst)) {
        *inst = base_be64(got.b + 4);
        *any = true;
    }
    return CN_OK;
}

/* Whether the instance's own KS_GRAPHS(instance, 0) row reads DROPPED below M, and whether the delta holds it. */
static cn_status instance_dropped(struct work *work, uint64_t inst, bool *dropped, bool *in_delta)
{
    tree_set(work, FMT_KS_GRAPHS, inst, 0);
    bool has = false;
    CN_TRY(tree_ref(work, work->view->meta, &work->base_ref, &has));
    bt_tree_init(&work->base, &work->base_ref, work->tree_id, work->tag);
    struct store_key low, high;
    store_key_ids(&low, FMT_KS_GRAPHS, (const uint64_t[]){inst, 0}, 2);
    store_key_ids(&high, FMT_KS_GRAPHS, (const uint64_t[]){inst, 1}, 2);
    CN_TRY(store_merge_open(&work->merge, work->env->pool, work->env->sm, work->view->delta, &work->base, nullptr,
                            store_key_slice(&low), store_key_slice(&high), false, nullptr, vis_before, work, nullptr,
                            nullptr, nullptr));
    cn_slice key, value;
    bool lob = false;
    cn_status status = store_merge_next(&work->merge, &key, &value, &lob);
    *dropped = false;
    if (status == CN_OK) {
        struct fmt_graphs_row row;
        base_cursor cur = {value.ptr, value.ptr + value.len};
        if (lob || !fmt_graphs_row_decode(&cur, &row) || cur.p != cur.end) {
            status = CN_ERR_CORRUPT_PAGE;
        } else {
            *dropped = (row.flags & FMT_GRAPHS_DROPPED) != 0;
            *in_delta = work->merge.out_leaf == 0;
        }
    }
    store_merge_close(&work->merge);
    return status == CN_EOF ? CN_OK : status;
}

/* A tree of one index, and whether a catalog entry names the index. */
struct index_tree {
    uint64_t graph, index;
    uint16_t tag;
    bool named;
};
enum : uint32_t { INDEX_TREES_MAX = MEM_SLAB_BYTES / sizeof(struct index_tree) };

static cn_status vis_index(void *ctx, uint64_t writer, uint32_t stmt, bool *visible, uint64_t *csn)
{
    struct work *work = ctx;
    CN_TRY(vis_before(ctx, writer, stmt, visible, csn));
    if (work->cached.state == TXN_ACTIVE || work->cached.state == TXN_COMMITTING) work->undecided = true;
    return CN_OK;
}

/* The index trees among the next INDEX_TREES_MAX rows of KS_TREEDIR from the task's place, which moves past them. */
static cn_status index_trees(struct task *task, struct index_tree *trees, uint32_t *n, bool *last)
{
    struct work *work = task->w;
    struct store_key low;
    store_key_treedir(&low, task->p_tag, task->purge_inst, task->p_index);
    *n = 0;
    *last = false;
    cn_status status =
        bt_seek(&work->xc, work->env->pool, work->env->sm, work->view->meta, store_key_slice(&low), BT_GE);
    for (uint32_t i = 0; status == CN_OK && i < INDEX_TREES_MAX; i++) {
        cn_slice key, val;
        bool lob = false;
        status = bt_entry(&work->xc, &key, &val, &lob);
        if (status != CN_OK) break;
        if (key.len < 2 || rd16(key.ptr) != FMT_KS_TREEDIR) {
            status = CN_EOF;
            break;
        }
        if (key.len != 20) {
            status = CN_ERR_CORRUPT_PAGE;
            break;
        }
        const struct index_tree tree = {
            .graph = base_be64(key.ptr + 4), .index = base_be64(key.ptr + 12), .tag = rd16(key.ptr + 2)};
        task->p_tag = tree.tag;
        task->purge_inst = tree.graph;
        task->p_index = tree.index + 1;
        if (store_base_prefix(tree.tag) == 18) trees[(*n)++] = tree;
        status = bt_next(&work->xc);
    }
    bt_cursor_close(&work->xc);
    *last = status == CN_EOF;
    return status == CN_EOF ? CN_OK : status;
}

/* Marks the trees whose index a catalog entry below M names. A build writes its graph's entry before its first row, so
 * the writer of an entry that has not ended may be building one of them: undecided. */
static cn_status index_names(struct work *work, struct index_tree *trees, uint32_t n)
{
    tree_set(work, FMT_KS_CATALOG, 0, 0);
    bool has = false;
    CN_TRY(tree_ref(work, work->view->meta, &work->base_ref, &has));
    bt_tree_init(&work->base, &work->base_ref, work->tree_id, work->tag);
    struct store_key low, high;
    store_key_tag(&low, FMT_KS_CATALOG);
    store_key_tag(&high, FMT_KS_CATALOG);
    store_key_u8(&high, CAT_VEC_INDEX + 1);
    work->undecided = false;
    CN_TRY(store_merge_open(&work->merge, work->env->pool, work->env->sm, work->view->delta, &work->base, nullptr,
                            store_key_slice(&low), store_key_slice(&high), false, nullptr, vis_index, work, nullptr,
                            nullptr, nullptr));
    cn_slice key, value;
    bool lob = false;
    cn_status status;
    while ((status = store_merge_next(&work->merge, &key, &value, &lob)) == CN_OK) {
        if (key.len < 3 || key.ptr[2] < CAT_CONSTRAINT) continue;
        struct cat_entry entry;
        uint64_t index = 0;
        status = lob ? CN_ERR_CORRUPT_PAGE : store_cat_value(key.ptr[2], 0, 0, value.ptr, (uint32_t)value.len, &entry);
        if (status == CN_OK) status = store_cat_key_index(&entry, &index);
        if (status != CN_OK) break;
        for (uint32_t i = 0; i < n; i++) trees[i].named = trees[i].named || trees[i].index == index;
    }
    store_merge_close(&work->merge);
    // A writer that ended after the freeze: the frozen view may lack its status.
    if (txn_catalog_current(work->store->mgr) >= work->horizon) work->undecided = true;
    return status == CN_EOF ? CN_OK : status;
}

static void purge_start(struct task *task, uint64_t inst, uint16_t tag, uint64_t index)
{
    task->purging = true;
    task->purge_inst = inst;
    task->p_tag = tag;
    task->p_index = index;
    task->p_stage = 0;
    task->action = U_DELTA;
    task->del_set = false;
}

/* The next tree of an index that no catalog entry names, on the view the step froze. */
static cn_status index_find(struct task *task)
{
    struct work *work = task->w;
    struct index_tree *trees = (struct index_tree *)(void *)work->list;
    uint32_t n = 0;
    bool last = false;
    CN_TRY(index_trees(task, trees, &n, &last));
    if (n != 0) CN_TRY(index_names(work, trees, n));
    for (uint32_t i = 0; i < n && !work->undecided; i++) {
        if (trees[i].named) continue;
        purge_start(task, trees[i].graph, trees[i].tag, trees[i].index);
        return CN_OK;
    }
    if (!last && !work->undecided) return CN_OK;
    task->by_index = false;
    return CN_EOF;
}

/* At most 64 instances from the task's position on, on a view frozen as in the first drain step; after the last one,
 * the indexes. */
static cn_status purge_find(struct task *task, struct sch_wait_desc *wait)
{
    struct work *work = task->w;
    CN_TRY(freeze(work, wait));
    if (task->by_index) return index_find(task);
    uint64_t from = task->purge_next;
    for (uint32_t probe = 0; probe < PROBE_MAX; probe++) {
        uint64_t inst = 0;
        bool any = false, dropped = false, in_delta = false;
        CN_TRY(next_instance(work, from, &inst, &any));
        if (!any) break;
        CN_TRY(instance_dropped(work, inst, &dropped, &in_delta));
        if (dropped) {
            task->dropped_in_delta = in_delta;
            purge_start(task, inst, 0x0100, 0);
            return CN_OK;
        }
        from = inst + 1;
        if (from == 0) break;
        if (probe + 1 == PROBE_MAX) {
            task->purge_next = from;
            return CN_OK;
        }
    }
    task->purge_next = 0;
    task->by_index = true;
    task->purge_inst = task->p_index = 0;
    task->p_tag = 0;
    return index_find(task);
}

/* The smallest index at or above from of a tree (tag, instance, index) with delta entries or a KS_TREEDIR row. */
static cn_status unit_probe(struct work *work, uint16_t tag, uint64_t inst, uint64_t from, uint64_t *index, bool *found)
{
    const uint32_t plen = store_base_prefix(tag);
    struct store_key low, got, head;
    store_key_prefix(&head, tag, inst, 0);
    head.len = 10;
    store_key_prefix(&low, tag, inst, from);
    *found = false;
    cn_status status = bt_seek(&work->xc, work->env->pool, work->env->sm, work->live, store_key_slice(&low), BT_GE);
    if (status == CN_OK) {
        cn_slice key, val;
        bool lob = false;
        status = bt_entry(&work->xc, &key, &val, &lob);
        if (status == CN_OK && has_prefix(key, &head) && key.len >= plen) {
            *index = plen == 18 ? base_be64(key.ptr + 10) : 0;
            *found = true;
        }
    }
    bt_cursor_close(&work->xc);
    if (status != CN_OK && status != CN_EOF) return status;
    store_key_treedir(&low, tag, inst, from);
    uint8_t val[64];
    uint32_t len = 0;
    bool row = false;
    CN_TRY(meta_seek(work, &work->env->meta->tree, store_key_slice(&low), 12, &got, val, sizeof val, &len, &row));
    if (row && got.len >= 20 && (!*found || base_be64(got.b + 12) < *index)) {
        *index = base_be64(got.b + 12);
        *found = true;
    }
    return CN_OK;
}

/* The next base tree of the instance that still has delta entries or pages, in tag order; KS_GRAPHS comes last. */
static cn_status next_unit(struct task *task, bool *any)
{
    struct work *work = task->w;
    *any = false;
    for (; task->p_tag <= 0x04FF; task->p_tag++, task->p_index = 0, task->action = U_DELTA, task->del_set = false) {
        const uint16_t tag = task->p_tag;
        const struct fmt_keyspace_info *info = fmt_keyspace(tag);
        if (tag == FMT_KS_GRAPHS || info == nullptr || info->ks_class == FMT_KS_CLASS_M || store_base_prefix(tag) < 10)
            continue;
        uint64_t index = 0;
        bool found = false;
        CN_TRY(unit_probe(work, tag, task->purge_inst, task->p_index, &index, &found));
        if (!found) continue;
        if (index != task->p_index) {
            task->p_index = index;
            task->action = U_DELTA;
            task->del_set = false;
        }
        *any = true;
        return CN_OK;
    }
    return CN_OK;
}

/* One step of a delta range [lo, hi): 64 leaves are read, then deleted. */
static cn_status delta_step(struct task *task, struct sch_wait_desc *wait, bool *done)
{
    struct work *work = task->w;
    if (work->phase == T_FIND) {
        CN_TRY(delete_read(task, false));
        work->phase = T_EDIT;
    }
    CN_TRY(delete_edits(work, (cn_slice){0}, wait));
    delete_commit(task);
    *done = work->range_end;
    if (*done) task->del_set = false;
    return CN_OK;
}

/* One step of freeing the tree in work: up to 64 pages from its left, read before the edit. */
static cn_status free_step(struct task *task, struct sch_wait_desc *wait, bool *done)
{
    struct work *work = task->w;
    *done = false;
    if (work->phase == T_FIND) {
        bool found = false;
        CN_TRY(tree_ref(work, &work->env->meta->tree, &work->base_ref, &found));
        if (!found) {
            *done = true;
            return CN_OK;
        }
        bt_tree_init(&work->base, &work->base_ref, work->tree_id, work->tag);
        if (work->base_ref.root.page_id != 0)
            CN_TRY(bt_free_tree_plan(work->ctx, &work->base, work->env->sm, LEAVES_MAX, &work->plan));
        work->phase = T_EDIT;
    }
    const uint32_t op_m = bt_op_pages(&work->env->meta->tree, work->env->sm),
                   flushes = 4 + (work->plan.n_pages + work->plan.n_lobs) / (SM_PENDING_MAX - 1);
    CN_TRY(edit_begin(work, 2 * bt_op_pages(&work->base, work->env->sm) + op_m + flushes * (op_m - 2), wait));
    bool whole = work->base_ref.root.page_id == 0;
    cn_status status = whole ? CN_OK
                             : bt_free_tree_step(work->env->pool, work->env->sm, work->env->meta, &work->edit,
                                                 &work->base, &work->plan, &whole);
    if (status == CN_OK) {
        if (whole) work->base.ref.root = (fmt_pref){0};
        status = treedir_write(work);
    }
    status = edit_end(work, status);
    CN_TRY(status);
    *done = whole;
    return CN_OK;
}

/* One bounded piece of a purge. An index: one step of the delta range or pages of one tree, whose KS_TREEDIR row goes
 * last, so a restart finds the tree again. An instance: the same, then KS_GRAPHS, whose DROPPED row is the last
 * regardless of where it is, so a restart finds the instance again. */
static cn_status purge_run(struct task *task, struct sch_wait_desc *wait)
{
    struct work *work = task->w;
    if (!task->purging) return purge_find(task, wait);
    CN_TRY(begin_current(work, wait));
    const uint64_t inst = task->purge_inst;
    bool done = false;
    if (task->p_stage == 0) {
        bool any = task->by_index;
        if (!any) CN_TRY(next_unit(task, &any));
        if (!any) {
            task->p_stage = 1;
            return CN_OK;
        }
        tree_set(work, task->p_tag, inst, task->p_index);
        if (!claim_take(work)) return CN_ERR_BUSY;
        if (task->action == U_DELTA) {
            store_key_prefix(&work->lo, work->tag, inst, task->p_index);
            work->hi = work->lo;
            key_succ(&work->hi);
            CN_TRY(delta_step(task, wait, &done));
            if (done) task->action = U_TREE;
            return CN_OK;
        }
        CN_TRY(free_step(task, wait, &done));
        if (done) {
            if (work->plen == 18 && task->p_index != UINT64_MAX) {
                task->p_index++;
            } else {
                task->p_tag++;
                task->p_index = 0;
            }
            task->action = U_DELTA;
            if (task->by_index) task->purging = false;
        }
        return CN_OK;
    }
    static const uint8_t order[2][3] = {{G_ROWS, G_INSTANCE, G_TREE}, {G_TREE, G_ROWS, G_INSTANCE}};
    const uint8_t stage = order[task->dropped_in_delta][task->p_stage - 1];
    tree_set(work, FMT_KS_GRAPHS, inst, 0);
    if (!claim_take(work)) return CN_ERR_BUSY;
    if (stage == G_TREE) {
        CN_TRY(free_step(task, wait, &done));
    } else {
        store_key_ids(&work->lo, FMT_KS_GRAPHS, (const uint64_t[]){inst, stage == G_ROWS ? 1 : 0}, 2);
        if (stage == G_ROWS) {
            store_key_prefix(&work->hi, FMT_KS_GRAPHS, inst, 0);
            key_succ(&work->hi);
        } else {
            store_key_ids(&work->hi, FMT_KS_GRAPHS, (const uint64_t[]){inst, 1}, 2);
        }
        CN_TRY(delta_step(task, wait, &done));
    }
    if (done && ++task->p_stage == 4) {
        task->purging = false;
        task->purge_next = inst == UINT64_MAX ? 0 : inst + 1;
    }
    return CN_OK;
}

/* ---- the steps ---- */

static cn_status step_open(struct task *task, struct store *store, const struct run_ctx *ctx, uint8_t kind)
{
    if (task->w == nullptr) return work_open(task, store, ctx, kind);
    return task->kind == kind ? CN_OK : CN_ERR_BUSY;
}

cn_status store_drain_step(struct store *store, const struct run_ctx *ctx, struct store_maint *maint,
                           struct sch_wait_desc *wait)
{
    struct task *task = task_of(maint);
    cn_status status = step_open(task, store, ctx, KIND_DRAIN);
    if (status == CN_OK && store_drain_test_fail != CN_OK) {
        status = store_drain_test_fail;
        store_drain_test_fail = CN_OK;
        work_close(task);
    }
    if (status != CN_OK) {
        gate_update(store, status);
        return status;
    }
    struct work *work = task->w;
    status = CN_EOF;
    // KS_DRAIN rows are trimmed before more is drained, so a row is never overwritten. A row whose tree another step
    // holds waits for that step, and the drain passes over that tree.
    if (work->phase < D_BEGIN) status = trim_run(task, wait);
    if (status == CN_EOF || status == CN_ERR_BUSY) {
        claim_drop(work);
        if (work->phase < D_BEGIN) work->phase = D_BEGIN;
        status = drain_run(task, wait);
    }
    if (status == CN_WAIT) return status;
    if (work->live != nullptr || status != CN_OK) gate_update(store, status);
    work_close(task);
    return status;
}

cn_status store_trim_step(struct store *store, const struct run_ctx *ctx, struct store_maint *maint,
                          struct sch_wait_desc *wait)
{
    struct task *task = task_of(maint);
    CN_TRY(step_open(task, store, ctx, KIND_TRIM));
    const cn_status status = trim_run(task, wait);
    if (status != CN_WAIT) work_close(task);
    return status;
}

cn_status store_purge_step(struct store *store, const struct run_ctx *ctx, struct store_maint *maint,
                           struct sch_wait_desc *wait)
{
    struct task *task = task_of(maint);
    CN_TRY(step_open(task, store, ctx, KIND_PURGE));
    const cn_status status = purge_run(task, wait);
    if (status != CN_WAIT) work_close(task);
    return status;
}

void store_maint_drop(struct store_maint *maint)
{
    work_close(task_of(maint));
}
