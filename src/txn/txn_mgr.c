/* The manager: fixed tables, begin and end, the begin gate, views, counters, key guards, index gates and the system
 * transaction. */
#include "txn_internal.h"

static uint32_t clamp_u32(uint64_t view, uint32_t lo_key, uint32_t hi_key)
{
    return view < lo_key ? lo_key : view > hi_key ? hi_key : (uint32_t)view;
}

static uint32_t txn_max_of(uint64_t arena_bytes)
{
    return clamp_u32(arena_bytes / 524288, 16, 1024);
}

static uint32_t cache_entries_of(uint64_t arena_bytes)
{
    return clamp_u32(arena_bytes / 262144, 256, 65536);
}

static uint32_t index_slots_of(uint32_t txn_max)
{
    uint32_t n = 1;
    while (n < 2 * (txn_max + 1)) n <<= 1;
    return n;
}

/* Pools keep a 64-byte header per slab and 16-byte strides; arrays neither, so this bound covers both. */
static uint32_t slabs_for(uint32_t size, uint32_t count)
{
    uint32_t per = (MEM_SLAB_BYTES - 64) / ((size + 15) & ~15u);
    return (count + per - 1) / per;
}

uint64_t txn_fixed_bytes(uint64_t arena_bytes, uint32_t statements_max)
{
    uint32_t txn_max = txn_max_of(arena_bytes), heads = txn_max + statements_max;
    uint64_t slabs = 1 + slabs_for(sizeof(struct txn), heads) + slabs_for(sizeof(struct txn_rw), txn_max) +
                     slabs_for(sizeof(struct view), heads + 2 + FMT_DURABLE_PINS) +
                     slabs_for(8, index_slots_of(txn_max)) + slabs_for(32, cache_entries_of(arena_bytes)) +
                     slabs_for(8, txn_max + 1);
    return slabs * MEM_SLAB_BYTES;
}

static cn_status array_init(mem_runtime *runtime, struct txn_array *array, uint32_t size, uint32_t count)
{
    *array = (struct txn_array){.per_slab = MEM_SLAB_BYTES / size, .size = size, .count = count};
    uint32_t n = slabs_for(size, count);
    CN_ASSERT(n <= TXN_SLABS_MAX);
    for (; array->n_slabs < n; array->n_slabs++) {
        mem_slab slab;
        CN_TRY(mem_slab_get(runtime, MEM_ACC_FIXED, &slab));
        memset(slab.ptr, 0, MEM_SLAB_BYTES);
        array->slabs[array->n_slabs] = slab.ptr;
    }
    return CN_OK;
}

static void array_free(mem_runtime *runtime, struct txn_array *array)
{
    for (uint32_t i = 0; i < array->n_slabs; i++) mem_slab_put(runtime, MEM_ACC_FIXED, (mem_slab){array->slabs[i]});
    array->n_slabs = 0;
}

static struct view *view_at(struct txn_mgr *mgr, uint32_t slot)
{
    return txn_array_at(&mgr->views, slot);
}

static void view_live(struct txn_mgr *mgr, struct view *view, uint64_t epoch)
{
    *view = (struct view){.meta = &mgr->env->meta->tree, .delta = &mgr->delta, .epoch = epoch};
}

void txn_mgr_close(struct txn_mgr *mgr)
{
    if (mgr == nullptr) return;
    mem_runtime *runtime = mgr->runtime;
    mem_pool_deinit(&mgr->heads);
    mem_pool_deinit(&mgr->rws);
    array_free(runtime, &mgr->views);
    array_free(runtime, &mgr->index);
    array_free(runtime, &mgr->cache);
    array_free(runtime, &mgr->all_heads);
    os_mutex_deinit(&mgr->mutex);
    mem_slab_put(runtime, MEM_ACC_FIXED, (mem_slab){mgr});
}

cn_status txn_mgr_open(const struct txn_config *config, struct txn_mgr **out)
{
    static_assert(sizeof(struct txn_mgr) <= MEM_SLAB_BYTES);
    static_assert(sizeof(struct view) <= 256);
    *out = nullptr;
    mem_slab slab;
    CN_TRY(mem_slab_get(config->runtime, MEM_ACC_FIXED, &slab));
    struct txn_mgr *mgr = slab.ptr;
    memset(mgr, 0, sizeof *mgr);
    const struct txn_env *env = config->env;
    struct mem_stats stats;
    mem_stats_read(config->runtime, &stats);
    mgr->env = env;
    mgr->runtime = config->runtime;
    mgr->temp = config->temp;
    mgr->batch_payload_max = config->batch_payload_max;
    mgr->txn_max = txn_max_of(stats.arena_bytes);
    mgr->heads_max = mgr->txn_max + mem_statements_max(config->runtime);
    mgr->views_max = mgr->heads_max + 2 + FMT_DURABLE_PINS;
    mgr->index_slots = index_slots_of(mgr->txn_max);
    atomic_init(&mgr->next_txn_id, config->next_txn_id == 0 ? 1 : config->next_txn_id);
    atomic_init(&mgr->next_owner, config->next_staging_owner == 0 ? 1 : config->next_staging_owner);
    atomic_init(&mgr->catalog_version, config->catalog_version);
    mgr->data_csn = config->published_csn;
    atomic_init(&mgr->published_csn, config->published_csn);
    atomic_init(&mgr->last_abort, 0);
    atomic_init(&mgr->registration, 0);
    bt_tree_init(&mgr->delta, &config->delta, BT_TREE_ID_DELTA, 0);
    os_mutex_init(&mgr->mutex, OS_RANK_TXN_TABLES);
    cn_status status = os_random(mgr->sip_key, sizeof mgr->sip_key);
    if (status == CN_OK)
        status = mem_pool_init(mgr->runtime, MEM_ACC_FIXED, sizeof(struct txn), mgr->heads_max, &mgr->heads);
    if (status == CN_OK)
        status = mem_pool_init(mgr->runtime, MEM_ACC_FIXED, sizeof(struct txn_rw), mgr->txn_max, &mgr->rws);
    if (status == CN_OK) status = array_init(mgr->runtime, &mgr->views, sizeof(struct view), mgr->views_max);
    if (status == CN_OK) status = array_init(mgr->runtime, &mgr->index, 8, mgr->index_slots);
    if (status == CN_OK) status = array_init(mgr->runtime, &mgr->cache, 32, cache_entries_of(stats.arena_bytes));
    if (status == CN_OK) status = array_init(mgr->runtime, &mgr->all_heads, 8, mgr->txn_max + 1);
    if (status != CN_OK) {
        txn_mgr_close(mgr);
        return status;
    }
    view_live(mgr, view_at(mgr, 0), buf_epoch(env->pool, env->sm->slot));
    for (uint32_t i = 1; i < mgr->views_max; i++) view_at(mgr, i)->refs = i + 1 < mgr->views_max ? i + 2 : 0;
    mgr->free_view = mgr->views_max > 1 ? 2 : 0;
    *out = mgr;
    return CN_OK;
}

const struct txn_env *txn_mgr_env(const struct txn_mgr *mgr)
{
    return mgr->env;
}

void txn_wake_all(struct txn_mgr *mgr)
{
    atomic_fetch_add_explicit(&mgr->wake_word, 1, memory_order_seq_cst);
    sch_wake(mgr->env->sch, &mgr->wake_word);
    os_unpark_all(&mgr->wake_word);
}

/* Under the mutex. */
static struct txn **heads_slot(struct txn_mgr *mgr, uint32_t slot)
{
    return (struct txn **)txn_array_at(&mgr->all_heads, slot);
}

static void heads_add(struct txn_mgr *mgr, struct txn *txn)
{
    *heads_slot(mgr, mgr->n_heads++) = txn;
}

static void heads_remove(struct txn_mgr *mgr, const struct txn *txn)
{
    for (uint32_t i = 0; i < mgr->n_heads; i++)
        if (*heads_slot(mgr, i) == txn) {
            *heads_slot(mgr, i) = *heads_slot(mgr, --mgr->n_heads);
            return;
        }
}

static uint32_t view_index(const struct txn_mgr *mgr, const struct view *view)
{
    for (uint32_t slab_no = 0;; slab_no++) {
        uintptr_t base = (uintptr_t)mgr->views.slabs[slab_no];
        if ((uintptr_t)view >= base && (uintptr_t)view < base + MEM_SLAB_BYTES)
            return slab_no * mgr->views.per_slab + (uint32_t)(((uintptr_t)view - base) / sizeof(struct view));
    }
}

/* A frozen view goes back to the free list with its last reference; refs then links the list. */
static void view_unpin(struct txn_mgr *mgr, struct view *view)
{
    CN_ASSERT(view->refs > 0);
    if (--view->refs == (view->pin ? 1u : 0u)) view->since_ns = 0;
    if (view->refs != 0 || !view->frozen) return;
    uint32_t index = view_index(mgr, view);
    *view = (struct view){.refs = mgr->free_view};
    mgr->free_view = index + 1;
}

/* Under the mutex: a transaction's reference, taken at now (read before the mutex: a clock read may switch threads). */
static void view_take(struct txn_mgr *mgr, struct view *view, uint64_t now)
{
    if (view->refs++ == (view->pin ? 1u : 0u)) {
        view->since_ns = now;
        view->freed_mark = bt_meta_freed_pages(mgr->env->meta);
    }
}

static void head_init(struct txn_mgr *mgr, struct txn *txn, struct txn_rw *part, uint32_t flags, uint64_t now)
{
    *txn = (struct txn){.mgr = mgr,
                        .rw = part,
                        .snapshot = atomic_load_explicit(&mgr->published_csn, memory_order_relaxed),
                        .catalog_version = atomic_load_explicit(&mgr->catalog_version, memory_order_acquire),
                        .state = TXN_ACTIVE,
                        .flags = (uint8_t)flags};
    if (part == nullptr) {
        txn->view = view_at(mgr, mgr->current_view);
        view_take(mgr, txn->view, now);
        return;
    }
    part->reg = ++mgr->reg_counter;
    part->begin_ns = now;
    part->log_bytes = FMT_TXN_BEGIN_BYTES + FMT_TXN_COMMIT_BYTES;
    part->ctx =
        (struct run_ctx){.runtime = mgr->runtime, .account = part->account, .temp = mgr->temp, .pool = mgr->env->pool};
    heads_add(mgr, txn);
}

/* Under the mutex: an entry, or nullptr when the table is full. */
static struct txn *take_entry(struct txn_mgr *mgr, uint32_t flags, mem_account account, uint64_t now)
{
    bool read_only = (flags & TXN_READ_ONLY) != 0;
    if (mgr->switching || (!read_only && mgr->bulk_writer)) return nullptr;
    struct txn_rw *part = nullptr;
    if (!read_only) {
        part = mem_pool_get(&mgr->rws);
        if (part == nullptr) return nullptr;
    }
    struct txn *txn = mem_pool_get(&mgr->heads);
    if (txn == nullptr) {
        if (part != nullptr) mem_pool_put(&mgr->rws, part);
        return nullptr;
    }
    if (part != nullptr) {
        memset(part, 0, sizeof *part);
        part->account = account;
    }
    head_init(mgr, txn, part, flags, now);
    return txn;
}

/* CN_OK when no bit holds a new writer, CN_WAIT while one does, or the status a bit carries. */
static cn_status gate_state(struct txn_mgr *mgr)
{
    uint32_t bits = atomic_load_explicit(&mgr->gate_bits, memory_order_acquire);
    for (uint32_t i = 0; i < 2; i++)
        if ((bits >> i & 1) != 0 && mgr->gate_status[i] != CN_OK) return mgr->gate_status[i];
    return bits != 0 ? CN_WAIT : CN_OK;
}

/* txn_begin_task with the begin time the caller read: a clock read may switch threads, so it is read once per begin. */
static cn_status begin_at(struct txn_mgr *mgr, uint32_t flags, mem_account account, const _Atomic uint32_t *cancel,
                          struct sch_wait_desc *wait, struct txn **out, uint64_t now)
{
    *out = nullptr;
    if (cancel != nullptr && atomic_load_explicit(cancel, memory_order_acquire) != 0) return CN_ERR_CANCELLED;
    // Read before the checks: an end or a gate clear after them changes the word, so the armed wait never misses it.
    uint32_t seen = atomic_load_explicit(&mgr->wake_word, memory_order_seq_cst);
    cn_status status = (flags & TXN_READ_ONLY) != 0 ? CN_OK : gate_state(mgr);
    if (status == CN_OK) {
        os_mutex_lock(&mgr->mutex);
        *out = take_entry(mgr, flags, account, now);
        os_mutex_unlock(&mgr->mutex);
        if (*out != nullptr) return CN_OK;
        status = CN_WAIT;
    }
    if (status == CN_WAIT) sch_wait_arm(wait, &mgr->wake_word, seen);
    return status;
}

cn_status txn_begin_task(struct txn_mgr *mgr, uint32_t flags, mem_account account, const _Atomic uint32_t *cancel,
                         struct sch_wait_desc *wait, struct txn **out)
{
    return begin_at(mgr, flags, account, cancel, wait, out, os_now_monotonic_ns());
}

cn_status txn_begin(struct txn_mgr *mgr, uint32_t flags, const _Atomic uint32_t *cancel, uint32_t busy_timeout_ms,
                    struct txn **out)
{
    *out = nullptr;
    bool read_only = (flags & TXN_READ_ONLY) != 0;
    uint32_t slabs = (flags & TXN_SERIALIZABLE) != 0 ? TXN_RW_SLABS_SERIALIZABLE : TXN_RW_SLABS;
    uint64_t timeout_ms = busy_timeout_ms == 0 ? TXN_BUSY_DEFAULT_MS : busy_timeout_ms;
    const uint64_t start = os_now_monotonic_ns();
    uint64_t deadline = busy_timeout_ms == UINT32_MAX ? UINT64_MAX : start + timeout_ms * 1000000;
    struct mem_admission queue = {0};
    mem_account account = 0;
    bool admitted = read_only;
    cn_status status = CN_OK;
    for (;;) {
        struct sch_wait_desc wait = {0};
        uint32_t seen = atomic_load_explicit(&mgr->wake_word, memory_order_seq_cst);
        // The API keeps its running bit and call sequence above the cancellation bit.
        status = cancel && (atomic_load_explicit(cancel, memory_order_acquire) & 1u) ? CN_ERR_CANCELLED
                 : admitted ? CN_OK : gate_state(mgr);
        // A writer held by a gate holds no memory: it is admitted only once the gates are open.
        if (status == CN_WAIT) sch_wait_arm(&wait, &mgr->wake_word, seen);
        if (status == CN_OK && !admitted) {
            status = mem_admit(mgr->runtime, slabs, slabs, MEM_ADMIT_TXN, &queue, &account);
            admitted = status == CN_OK;
            if (status == CN_WAIT) sch_wait_arm(&wait, queue.word, queue.value);
        }
        if (status == CN_OK) status = begin_at(mgr, flags, account, nullptr, &wait, out, start);
        if (status == CN_OK) {
            if (!read_only) (*out)->rw->own_account = true;
            return CN_OK;
        }
        if (status != CN_WAIT) break;
        if (os_now_monotonic_ns() >= deadline) {
            status = CN_ERR_BUSY;
            break;
        }
        os_park(wait.word, wait.value, 1);
    }
    mem_admit_cancel(mgr->runtime, &queue);
    if (admitted && !read_only) mem_account_close(mgr->runtime, account);
    return status;
}

void txn_begin_gate_set(struct txn_mgr *mgr, uint32_t bit, bool set, cn_status status)
{
    CN_ASSERT(bit == TXN_GATE_DELTA || bit == TXN_GATE_CKPT);
    mgr->gate_status[bit >> 1] = set ? status : CN_OK;
    if (set)
        atomic_fetch_or_explicit(&mgr->gate_bits, bit, memory_order_release);
    else
        atomic_fetch_and_explicit(&mgr->gate_bits, ~bit, memory_order_release);
    txn_wake_all(mgr);
}

/* Ends a transaction that is no longer in the index: the entry, its view or its streams and account. */
static void entry_free(struct txn *txn)
{
    struct txn_mgr *mgr = txn->mgr;
    struct txn_rw *part = txn->rw;
    bool system = part != nullptr && part->system;
    if (part != nullptr && part->rebuild != nullptr) {
        struct txn_rebuild *build = part->rebuild;
        const mem_account account = build->account;
        build->release(mgr->env->store, build->claim);
        if (txn->state == TXN_ABORTED && !part->csn && part->publish_owner) {
            // A freeze or a failed reclaim leaves the unpublished runs for recovery.
            struct sch_wait_desc wait = {0};
            struct sm_edit *edit = (void *)build;
            for (bool done = false; !done;) {
                if (bt_meta_reclaim_step(mgr->env->meta, mgr->env->sm, edit, part->publish_owner, BT_STEP_ROWS,
                                         &wait, &done) != CN_OK) break;
            }
        }
        mem_slab_put(mgr->runtime, account, (mem_slab){build});
        mem_account_close(mgr->runtime, account);
    }
    if (part != nullptr) txn_rw_release(mgr, part);
    os_mutex_lock(&mgr->mutex);
    if (txn->view) view_unpin(mgr, txn->view);
    if (system) {
        mgr->system_busy = false;
    } else if (part) {
        mem_pool_put(&mgr->rws, part);
    }
    if (!system) mem_pool_put(&mgr->heads, txn);
    os_mutex_unlock(&mgr->mutex);
    txn_wake_all(mgr);
}

void txn_stmt_state_clear(struct txn *txn)
{
    const struct txn_env *env = txn->mgr->env;
    if (txn->stmt_state != nullptr && env->stmt_clear != nullptr) env->stmt_clear(env->store, txn->stmt_state);
    txn->stmt_state = nullptr;
}

void **txn_stmt_state(struct txn *txn)
{
    return &txn->stmt_state;
}

/* Leaves the table unpublished from state from. */
static void leave(struct txn *txn, uint8_t from)
{
    struct txn_mgr *mgr = txn->mgr;
    txn_stmt_state_clear(txn);
    if (txn->rw != nullptr) {
        os_mutex_lock(&mgr->mutex);
        CN_ASSERT(txn->state == from);
        txn->state = TXN_ABORTED;
        if (mgr->bulk_writer == txn) mgr->bulk_writer = nullptr;
        if (txn->rw->rebuild && mgr->switching) {
            // Installation started and the checkpoint halted. Recovery owns the staging rows.
            txn->rw->publish_owner = 0;
            mgr->switching = false;
        }
        if (from == TXN_ACTIVE && txn->rw->id)
            atomic_store_explicit(&mgr->last_abort, txn->rw->id, memory_order_release);
        if (txn->rw->id != 0) txn_index_remove(mgr, txn->rw->id);
        heads_remove(mgr, txn);
        os_mutex_unlock(&mgr->mutex);
        txn_wake_all(mgr);
    }
    entry_free(txn);
}

void txn_rollback(struct txn *txn)
{
    leave(txn, TXN_ACTIVE);
}

void txn_abandon(struct txn *txn)
{
    CN_ASSERT(txn->rw != nullptr);
    leave(txn, TXN_COMMITTING);
}

void txn_end(struct txn *txn)
{
    CN_ASSERT(txn->state == TXN_COMMITTED);
    txn_stmt_state_clear(txn);
    entry_free(txn);
}

void txn_publish(struct txn_mgr *mgr, struct txn *const *group, uint32_t n)
{
    if (n == 0) return;
    os_mutex_lock(&mgr->mutex);
    for (uint32_t i = 0; i < n; i++) {
        struct txn *txn = group[i];
        const struct txn_rw *part = txn->rw;
        CN_ASSERT(txn->state == TXN_COMMITTING);
        txn->state = TXN_COMMITTED;
        if (!part->system) mgr->data_csn = part->csn;
        if (part->rebuild) mgr->switching = false;
        if (mgr->bulk_writer == txn) mgr->bulk_writer = nullptr;
        txn_cache_put(mgr, part->id, part->csn, part->nonce, 0);
        txn_index_remove(mgr, part->id);
        heads_remove(mgr, txn);
        // Under the hold that publishes the csn, so a transaction sees the new catalog exactly when its version moves.
        if (part->catalog_changed) atomic_store_explicit(&mgr->catalog_version, part->csn, memory_order_release);
    }
    atomic_store_explicit(&mgr->published_csn, group[n - 1]->rw->csn, memory_order_release);
    os_mutex_unlock(&mgr->mutex);
    txn_wake_all(mgr);
}

void txn_committing(struct txn *txn, uint64_t csn)
{
    os_mutex_lock(&txn->mgr->mutex);
    txn->rw->csn = csn;
    txn->state = TXN_COMMITTING;
    os_mutex_unlock(&txn->mgr->mutex);
}

const struct txn_env *txn_env(const struct txn *txn)
{
    return txn->mgr->env;
}

uint64_t txn_id(const struct txn *txn)
{
    return txn->rw != nullptr ? txn->rw->id : 0;
}

bool txn_can_write(const struct txn *txn)
{
    return txn->rw != nullptr;
}

uint32_t txn_stmt(const struct txn *txn)
{
    return txn->stmt;
}

uint64_t txn_snapshot(const struct txn *txn)
{
    return txn->snapshot;
}

uint64_t txn_catalog_version(const struct txn *txn)
{
    return txn->catalog_version;
}

bool txn_catalog_changed(const struct txn *txn)
{
    return txn->rw != nullptr && txn->rw->catalog_changed;
}

uint64_t txn_nonce(const struct txn *txn)
{
    return txn->rw != nullptr ? txn->rw->nonce : 0;
}

uint64_t txn_log_bytes(const struct txn *txn)
{
    return txn->rw != nullptr ? txn->rw->log_bytes : 0;
}

void txn_conflict(const struct txn *txn, uint16_t *keyspace, uint64_t *other)
{
    *keyspace = txn->rw != nullptr ? txn->rw->conflict_keyspace : 0;
    *other = txn->rw != nullptr ? txn->rw->conflict_txn : 0;
}

void txn_conflict_note(struct txn *txn, uint16_t keyspace, uint64_t other)
{
    if (txn->rw == nullptr) return;
    txn->rw->conflict_keyspace = keyspace;
    txn->rw->conflict_txn = other;
}

void txn_catalog_set(struct txn *txn)
{
    txn->rw->catalog_changed = true;
}

uint64_t txn_catalog_current(struct txn_mgr *mgr)
{
    return atomic_load_explicit(&mgr->catalog_version, memory_order_acquire);
}

struct view *txn_view(struct txn *txn)
{
    if (!txn->rw) return txn->view;
    os_mutex_lock(&txn->mgr->mutex);
    struct view *view = txn->view ? txn->view : view_at(txn->mgr, txn->mgr->current_view);
    os_mutex_unlock(&txn->mgr->mutex);
    return view;
}

uint64_t txn_merge_horizon(struct txn_mgr *mgr)
{
    os_mutex_lock(&mgr->mutex);
    uint64_t horizon = atomic_load_explicit(&mgr->published_csn, memory_order_relaxed);
    for (uint32_t i = 0; i < mgr->n_heads; i++) {
        const struct txn *txn = *heads_slot(mgr, i);
        if (txn->snapshot < horizon) horizon = txn->snapshot;
    }
    os_mutex_unlock(&mgr->mutex);
    return horizon;
}

void txn_view_publish(struct txn_mgr *mgr, uint64_t epoch)
{
    os_mutex_lock(&mgr->mutex);
    struct view *cur = view_at(mgr, mgr->current_view);
    if (cur->refs == 0) {
        cur->epoch = epoch;
    } else {
        // Slots number every snapshot plus two, so a free one always exists.
        CN_ASSERT(mgr->free_view != 0);
        uint32_t next = mgr->free_view - 1;
        struct view *fresh = view_at(mgr, next);
        mgr->free_view = fresh->refs;
        const struct fmt_tree_ref meta = bt_tree_ref(cur->meta), delta = bt_tree_ref(cur->delta);
        bt_tree_init(&cur->meta_copy, &meta, cur->meta->tree_id, cur->meta->keyspace);
        bt_tree_init(&cur->delta_copy, &delta, cur->delta->tree_id, cur->delta->keyspace);
        cur->meta = &cur->meta_copy;
        cur->delta = &cur->delta_copy;
        cur->frozen = true;
        view_live(mgr, fresh, epoch);
        mgr->current_view = next;
    }
    os_mutex_unlock(&mgr->mutex);
}

struct view *txn_view_pin(struct txn_mgr *mgr, uint64_t epoch, const struct fmt_tree_ref *meta,
                          const struct fmt_tree_ref *delta)
{
    os_mutex_lock(&mgr->mutex);
    // A slot per durable pin on top of every snapshot plus two, so a free one always exists.
    CN_ASSERT(mgr->free_view != 0);
    struct view *view = view_at(mgr, mgr->free_view - 1);
    mgr->free_view = view->refs;
    *view = (struct view){.epoch = epoch, .frozen = true, .pin = true, .refs = 1};
    bt_tree_init(&view->meta_copy, meta, mgr->env->meta->tree.tree_id, mgr->env->meta->tree.keyspace);
    bt_tree_init(&view->delta_copy, delta, mgr->delta.tree_id, mgr->delta.keyspace);
    view->meta = &view->meta_copy;
    view->delta = &view->delta_copy;
    os_mutex_unlock(&mgr->mutex);
    return view;
}

static void view_attach(struct txn_mgr *mgr, struct txn *txn, struct view *view, uint64_t snapshot)
{
    const uint64_t now = os_now_monotonic_ns();
    os_mutex_lock(&mgr->mutex);
    view_unpin(mgr, txn->view);
    txn->view = view;
    view_take(mgr, view, now);
    txn->snapshot = snapshot;
    os_mutex_unlock(&mgr->mutex);
}

cn_status txn_begin_view_task(struct txn_mgr *mgr, struct view *view, uint64_t snapshot, const _Atomic uint32_t *cancel,
                              struct sch_wait_desc *wait, struct txn **out)
{
    CN_TRY(txn_begin_task(mgr, TXN_READ_ONLY, 0, cancel, wait, out));
    view_attach(mgr, *out, view, snapshot);
    return CN_OK;
}

cn_status txn_begin_view(struct txn_mgr *mgr, struct view *view, uint64_t snapshot, const _Atomic uint32_t *cancel,
                         uint32_t busy_timeout_ms, struct txn **out)
{
    CN_TRY(txn_begin(mgr, TXN_READ_ONLY, cancel, busy_timeout_ms, out));
    view_attach(mgr, *out, view, snapshot);
    return CN_OK;
}

void txn_view_drop(struct txn_mgr *mgr, struct view *view)
{
    os_mutex_lock(&mgr->mutex);
    CN_ASSERT(view->pin);
    view->pin = false;
    view_unpin(mgr, view);
    os_mutex_unlock(&mgr->mutex);
}

uint32_t txn_view_epochs(struct txn_mgr *mgr, uint64_t *out, uint32_t max)
{
    uint32_t n = 0;
    os_mutex_lock(&mgr->mutex);
    for (uint32_t i = 0; i < mgr->views_max && n < max; i++) {
        const struct view *view = view_at(mgr, i);
        if ((view->frozen || i == mgr->current_view) && view->refs > 0) {
            uint32_t j = n++;
            for (; j > 0 && out[j - 1] > view->epoch; j--) out[j] = out[j - 1];
            out[j] = view->epoch;
        }
    }
    os_mutex_unlock(&mgr->mutex);
    return n;
}

void txn_ages(struct txn_mgr *mgr, struct txn_ages *out)
{
    *out = (struct txn_ages){0};
    uint64_t now = os_now_monotonic_ns(), since = UINT64_MAX, mark = 0, begin = UINT64_MAX;
    os_mutex_lock(&mgr->mutex);
    for (uint32_t i = 0; i < mgr->views_max; i++) {
        const struct view *view = view_at(mgr, i);
        if (!view->frozen && i != mgr->current_view) continue;
        out->pins += view->pin;
        if (view->since_ns != 0 && view->since_ns < since) {
            since = view->since_ns;
            mark = view->freed_mark;
        }
    }
    for (uint32_t i = 0; i < mgr->n_heads; i++) {
        const struct txn_rw *part = (*heads_slot(mgr, i))->rw;
        if (!part->system && part->begin_ns < begin) begin = part->begin_ns;
    }
    os_mutex_unlock(&mgr->mutex);
    if (since != UINT64_MAX) {
        out->view_ns = now > since ? now - since : 1;
        out->view_freed_pages = bt_meta_freed_pages(mgr->env->meta) - mark;
    }
    if (begin != UINT64_MAX) out->rw_ns = now > begin ? now - begin : 1;
}

void txn_ckpt_capture(struct txn_mgr *mgr, uint64_t *txn_id_bound, uint64_t *oldest_active_txn)
{
    os_mutex_lock(&mgr->mutex);
    uint64_t bound = atomic_load_explicit(&mgr->next_txn_id, memory_order_relaxed), oldest = bound;
    for (uint32_t i = 0; i < mgr->n_heads; i++) {
        const struct txn_rw *part = (*heads_slot(mgr, i))->rw;
        if (part->id != 0 && part->id < oldest) oldest = part->id;
    }
    os_mutex_unlock(&mgr->mutex);
    *txn_id_bound = bound;
    *oldest_active_txn = oldest;
}

struct fmt_tree_ref txn_delta_ref(struct txn_mgr *mgr)
{
    return bt_tree_ref(&mgr->delta);
}

uint64_t txn_delta_pages(struct txn_mgr *mgr)
{
    return atomic_load_explicit(&mgr->delta.n_pages, memory_order_relaxed);
}

bool txn_id_live(struct txn_mgr *mgr, uint64_t id, uint64_t nonce)
{
    if (id == 0) return false;
    os_mutex_lock(&mgr->mutex);
    const struct txn *txn = txn_index_find(mgr, id);
    bool live = txn != nullptr && txn->rw->nonce == nonce && (txn->state == TXN_ACTIVE || txn->state == TXN_COMMITTING);
    os_mutex_unlock(&mgr->mutex);
    return live;
}

uint64_t txn_counter_next(struct txn_mgr *mgr, uint16_t counter)
{
    if (counter == FMT_SEQ_STAGING_OWNER) return atomic_fetch_add_explicit(&mgr->next_owner, 1, memory_order_relaxed);
    CN_ASSERT(counter == FMT_SEQ_TXN);
    uint64_t id = atomic_load_explicit(&mgr->next_txn_id, memory_order_relaxed);
    do {
        if (id >= TXN_ID_MAX_NEXT) return 0;
    } while (!atomic_compare_exchange_weak_explicit(&mgr->next_txn_id, &id, id + 1, memory_order_relaxed,
                                                    memory_order_relaxed));
    return id;
}

void txn_counter_raise(struct txn_mgr *mgr, uint16_t counter, uint64_t next)
{
    CN_ASSERT(counter == FMT_SEQ_TXN || counter == FMT_SEQ_STAGING_OWNER);
    _Atomic uint64_t *word = counter == FMT_SEQ_TXN ? &mgr->next_txn_id : &mgr->next_owner;
    uint64_t cur = atomic_load_explicit(word, memory_order_relaxed);
    while (cur < next &&
           !atomic_compare_exchange_weak_explicit(word, &cur, next, memory_order_relaxed, memory_order_relaxed)) {
    }
}

static bool endpoint_guard(const uint8_t *key_bytes, uint64_t len, uint8_t pair[16])
{
    uint16_t tag = (uint16_t)(len >= 2 ? key_bytes[0] << 8 | key_bytes[1] : 0);
    uint32_t offset = tag == FMT_KS_NODE || tag == FMT_KS_OUT || tag == FMT_KS_IN ? 10
                      : tag == FMT_KS_LABEL || tag == FMT_KS_RTYPE                ? 18
                                                                                  : 0;
    if (offset == 0 || len < offset + 8) return false;
    memcpy(pair, key_bytes + 2, 8);
    memcpy(pair + 8, key_bytes + offset, 8);
    return true;
}

uint32_t txn_guard_index(const struct txn_mgr *mgr, cn_slice key)
{
    uint8_t pair[16];
    base_siphash sip;
    base_siphash_init(&sip, mgr->sip_key, 1, 3, false);
    if (endpoint_guard(key.ptr, key.len, pair))
        base_siphash_update(&sip, pair, sizeof pair);
    else
        base_siphash_update(&sip, key.ptr, key.len);
    return (uint32_t)(base_siphash_final(&sip, nullptr) % TXN_GUARDS);
}

void txn_key_guard(struct txn_mgr *mgr, cn_slice key)
{
    sch_latch_excl(&mgr->guards[txn_guard_index(mgr, key)], OS_RANK_KEY_GUARD);
}

void txn_key_unguard(struct txn_mgr *mgr, cn_slice key)
{
    sch_latch_release_excl(&mgr->guards[txn_guard_index(mgr, key)], OS_RANK_KEY_GUARD);
}

bool txn_guard_solo(struct txn *txn, uint64_t *aborted)
{
    struct txn_mgr *mgr = txn->mgr;
    if (!sch_latch_try_excl(&mgr->registration, OS_RANK_KEY_GUARD)) return false;
    os_mutex_lock(&mgr->mutex);
    bool solo = txn->snapshot == atomic_load_explicit(&mgr->published_csn, memory_order_relaxed);
    for (uint32_t i = 0; solo && i < mgr->n_heads; i++) {
        const struct txn *other = *heads_slot(mgr, i);
        if (other != txn && other->rw->id) solo = false;
    }
    os_mutex_unlock(&mgr->mutex);
    if (!solo) txn_unguard_solo(mgr);
    else *aborted = atomic_load_explicit(&mgr->last_abort, memory_order_acquire);
    return solo;
}

void txn_unguard_solo(struct txn_mgr *mgr)
{
    sch_latch_release_excl(&mgr->registration, OS_RANK_KEY_GUARD);
}

void txn_key_guard_n(struct txn_mgr *mgr, const uint32_t *indexes, uint32_t n)
{
    for (uint32_t i = 0; i < n; i++) {
        CN_ASSERT(indexes[i] < TXN_GUARDS && (i == 0 || indexes[i] >= indexes[i - 1]));
        if (i == 0 || indexes[i] != indexes[i - 1]) sch_latch_excl(&mgr->guards[indexes[i]], OS_RANK_KEY_GUARD);
    }
}

void txn_key_unguard_n(struct txn_mgr *mgr, const uint32_t *indexes, uint32_t n)
{
    for (uint32_t i = n; i-- > 0;)
        if (i == 0 || indexes[i] != indexes[i - 1]) sch_latch_release_excl(&mgr->guards[indexes[i]], OS_RANK_KEY_GUARD);
}

static struct txn_gate *gate_find(struct txn_mgr *mgr, uint64_t index_id)
{
    for (uint32_t i = 0; i < TXN_GATES; i++)
        if (mgr->gates[i].used && mgr->gates[i].index_id == index_id) return &mgr->gates[i];
    return nullptr;
}

cn_status txn_index_gate_add(struct txn_mgr *mgr, uint64_t graph, uint64_t index_id, struct sch_wait_desc *wait,
                             uint64_t *gate_reg)
{
    uint32_t seen = atomic_load_explicit(&mgr->wake_word, memory_order_seq_cst);
    cn_status status = CN_WAIT;
    os_mutex_lock(&mgr->mutex);
    if (gate_find(mgr, index_id) != nullptr) {
        status = CN_ERR_BUSY;
    } else {
        for (uint32_t i = 0; i < TXN_GATES && status == CN_WAIT; i++) {
            struct txn_gate *gate = &mgr->gates[i];
            if (gate->used) continue;
            *gate_reg = ++mgr->reg_counter;
            gate->graph = graph;
            gate->index_id = index_id;
            gate->g = *gate_reg;
            gate->used = true;
            status = CN_OK;
        }
    }
    os_mutex_unlock(&mgr->mutex);
    if (status == CN_WAIT) sch_wait_arm(wait, &mgr->wake_word, seen);
    return status;
}

void txn_index_gate_remove(struct txn_mgr *mgr, uint64_t index_id)
{
    os_mutex_lock(&mgr->mutex);
    struct txn_gate *gate = gate_find(mgr, index_id);
    CN_ASSERT(gate != nullptr);
    gate->used = false;
    atomic_fetch_add_explicit(&gate->word, 1, memory_order_seq_cst);
    os_mutex_unlock(&mgr->mutex);
    sch_wake(mgr->env->sch, &gate->word);
    txn_wake_all(mgr);
}

cn_status txn_index_gate_drained(struct txn_mgr *mgr, uint64_t gate_reg, struct sch_wait_desc *wait)
{
    uint32_t seen = atomic_load_explicit(&mgr->wake_word, memory_order_seq_cst);
    bool older = false;
    os_mutex_lock(&mgr->mutex);
    for (uint32_t i = 0; i < mgr->n_heads && !older; i++) older = (*heads_slot(mgr, i))->rw->reg < gate_reg;
    os_mutex_unlock(&mgr->mutex);
    if (!older) return CN_OK;
    sch_wait_arm(wait, &mgr->wake_word, seen);
    return CN_WAIT;
}

cn_status txn_index_gate_check(struct txn *txn, uint64_t index_id, struct sch_wait_desc *wait)
{
    if (txn->rw == nullptr) return CN_OK;
    struct txn_mgr *mgr = txn->mgr;
    cn_status status = CN_OK;
    os_mutex_lock(&mgr->mutex);
    struct txn_gate *gate = gate_find(mgr, index_id);
    if (gate != nullptr && txn->rw->reg >= gate->g) {
        sch_wait_arm(wait, &gate->word, atomic_load_explicit(&gate->word, memory_order_relaxed));
        status = CN_WAIT;
    }
    os_mutex_unlock(&mgr->mutex);
    return status;
}

cn_status txn_build_settle(struct txn *txn, uint64_t *mark, struct sch_wait_desc *wait)
{
    struct txn_mgr *mgr = txn->mgr;
    if (txn->rw == nullptr) return CN_ERR_MISUSE;
    uint32_t seen = atomic_load_explicit(&mgr->wake_word, memory_order_seq_cst);
    bool older = false;
    os_mutex_lock(&mgr->mutex);
    if (*mark == 0) *mark = ++mgr->reg_counter;
    for (uint32_t i = 0; i < mgr->n_heads && !older; i++) {
        const struct txn *other = *heads_slot(mgr, i);
        older = other != txn && other->rw->reg < *mark;
    }
    // Every write the build must see is published now, and later writers of the graph conflict on its entry.
    if (!older) {
        txn->snapshot = atomic_load_explicit(&mgr->published_csn, memory_order_relaxed);
        txn->catalog_version = atomic_load_explicit(&mgr->catalog_version, memory_order_acquire);
    }
    os_mutex_unlock(&mgr->mutex);
    if (!older) return CN_OK;
    sch_wait_arm(wait, &mgr->wake_word, seen);
    return CN_WAIT;
}

cn_status txn_system_begin(struct txn_mgr *mgr, struct txn **out)
{
    *out = nullptr;
    os_mutex_lock(&mgr->mutex);
    bool busy = mgr->system_busy || mgr->switching;
    if (!busy) {
        mgr->system_busy = true;
        memset(&mgr->system_rw, 0, sizeof mgr->system_rw);
        mgr->system_rw.account = MEM_ACC_RES_SYSTXN;
        mgr->system_rw.system = true;
        head_init(mgr, &mgr->system_head, &mgr->system_rw, 0, 0);
        *out = &mgr->system_head;
    }
    os_mutex_unlock(&mgr->mutex);
    return busy ? CN_ERR_BUSY : CN_OK;
}

void txn_system_end(struct txn *txn)
{
    CN_ASSERT(txn->rw != nullptr && txn->rw->system);
    if (txn->state == TXN_COMMITTED)
        txn_end(txn);
    else if (txn->state == TXN_COMMITTING)
        txn_abandon(txn);
    else
        txn_rollback(txn);
}

cn_status txn_begin_load(struct txn_mgr *mgr, uint64_t graph, mem_account account, const _Atomic uint32_t *cancel,
                         struct sch_wait_desc *wait, struct txn **out)
{
    *out = nullptr;
    if (cancel != nullptr && atomic_load_explicit(cancel, memory_order_acquire) != 0) return CN_ERR_CANCELLED;
    cn_status status = CN_ERR_BUSY;
    const uint64_t now = os_now_monotonic_ns();
    os_mutex_lock(&mgr->mutex);
    if (mgr->bulk_writer) {
        sch_wait_arm(wait, &mgr->wake_word, atomic_load(&mgr->wake_word));
        status = CN_WAIT;
    }
    for (uint32_t i = 0; i < TXN_GATES && status == CN_ERR_BUSY; i++) {
        struct txn_gate *gate = &mgr->gates[i];
        if (!gate->used || gate->graph != graph) continue;
        sch_wait_arm(wait, &gate->word, atomic_load_explicit(&gate->word, memory_order_relaxed));
        status = CN_WAIT;
    }
    if (status != CN_WAIT) {
        *out = take_entry(mgr, 0, account, now);
        if (*out != nullptr) status = CN_OK;
    }
    os_mutex_unlock(&mgr->mutex);
    return status;
}

void txn_publish_drop(struct txn_rw *part)
{
    struct tmp_stream stream;
    // A load refuses only bytes tmp_stream_save does not write.
    if (part->publish_spilled && tmp_stream_load(&part->ctx, part->publish_saved, &stream) == CN_OK)
        tmp_stream_drop(&stream);
    part->publish_spilled = false;
    part->publish_trees = 0;
}

struct txn_rebuild *txn_rebuild_get(const struct txn *txn)
{
    return txn->rw ? txn->rw->rebuild : nullptr;
}

void txn_rebuild_set(struct txn *txn, struct txn_rebuild *build)
{
    static_assert(sizeof *build <= MEM_SLAB_BYTES);
    txn->rw->rebuild = build;
    txn->rw->stmt_wrote = true;
    txn_checkpoint_only(txn);
}

cn_status txn_rebuild_fence(struct txn *txn, bool install)
{
    struct txn_mgr *mgr = txn->mgr;
    const uint64_t now = install ? os_now_monotonic_ns() : 0;
    os_mutex_lock(&mgr->mutex);
    // Interning a new property name or set changes only the dictionary.
    bool alone = !(txn->flags & TXN_EDIT_ONLY) && txn->snapshot >= mgr->data_csn;
    for (uint32_t i = 0; alone && i < mgr->n_heads; i++) {
        const struct txn *other = *heads_slot(mgr, i);
        if (other != txn && (other->rw->id || other->rw->system || ((txn->flags | other->flags) & TXN_AUTOCOMMIT)))
            alone = false;
    }
    if (alone && !install && (txn->flags & TXN_AUTOCOMMIT)) mgr->bulk_writer = txn;
    if (alone && install) {
        mgr->switching = true;
        // The replacement has no delta versions from which an older snapshot could recover the old rows.
        for (uint32_t i = 0; i < mgr->n_heads; i++) {
            struct txn *other = *heads_slot(mgr, i);
            if (other == txn || other->view) continue;
            other->view = view_at(mgr, mgr->current_view);
            view_take(mgr, other->view, now);
        }
    }
    os_mutex_unlock(&mgr->mutex);
    return alone ? CN_OK : CN_ERR_CONFLICT;
}

void txn_rebuild_cancel(struct txn *txn)
{
    if (!(txn->flags & TXN_AUTOCOMMIT)) return;
    struct txn_mgr *mgr = txn->mgr;
    os_mutex_lock(&mgr->mutex);
    if (mgr->bulk_writer == txn) mgr->bulk_writer = nullptr;
    os_mutex_unlock(&mgr->mutex);
    txn_wake_all(mgr);
}

cn_status txn_publish_set(struct txn *txn, uint64_t owner, uint64_t n_trees, txn_tree_fn *tree, void *ctx)
{
    struct txn_rw *part = txn->rw;
    if (part == nullptr || (n_trees != 0 && tree == nullptr)) return CN_ERR_ARGUMENT;
    txn_publish_drop(part);
    // Copied now: the commit runs after the statement that built the trees has freed its memory.
    struct tmp_stream stream = {0};
    cn_status status = CN_OK;
    for (uint64_t nth = 0; nth < n_trees && status == CN_OK; nth++) {
        struct txn_tree_row row = {0};
        status = tree(ctx, nth, &row.tag, &row.graph, &row.index, &row.ref);
        if (status != CN_OK) break;
        if (nth < TXN_PUBLISH_INLINE) {
            part->publish_rows[nth] = row;
            continue;
        }
        if (nth == TXN_PUBLISH_INLINE) status = tmp_stream_create(&part->ctx, TMP_REWINDABLE, &stream);
        if (status == CN_OK) status = tmp_stream_append(&stream, (cn_slice){(const uint8_t *)&row, sizeof row});
    }
    if (status == CN_OK && n_trees > TXN_PUBLISH_INLINE) status = tmp_stream_seal(&stream);
    if (status != CN_OK) {
        tmp_stream_drop(&stream);
        return status;
    }
    if (n_trees > TXN_PUBLISH_INLINE) {
        tmp_stream_save(&stream, part->publish_saved);
        part->publish_spilled = true;
    }
    part->publish_owner = owner;
    part->publish_trees = n_trees;
    return CN_OK;
}

static cn_status publish_row(void *ctx, uint64_t nth, uint16_t *tag, uint64_t *graph, uint64_t *index,
                             struct fmt_tree_ref *ref)
{
    struct txn_rw *part = ctx;
    struct txn_tree_row spilled;
    const struct txn_tree_row *row = &spilled;
    if (nth < TXN_PUBLISH_INLINE) {
        row = &part->publish_rows[nth];
    } else {
        struct tmp_stream stream;
        uint32_t n = 0;
        CN_TRY(tmp_stream_load(&part->ctx, part->publish_saved, &stream));
        cn_status status = tmp_stream_read_at(&stream, (nth - TXN_PUBLISH_INLINE) * sizeof spilled, (uint8_t *)&spilled,
                                              sizeof spilled, &n);
        tmp_stream_save(&stream, part->publish_saved);
        CN_TRY(status);
        if (n != sizeof spilled) return CN_ERR_CORRUPT_TEMP;
    }
    *tag = row->tag;
    *graph = row->graph;
    *index = row->index;
    *ref = row->ref;
    return CN_OK;
}

void txn_publish_get(const struct txn *txn, uint64_t *owner, uint64_t *n_trees, txn_tree_fn **tree, void **ctx)
{
    struct txn_rw *part = txn->rw;
    *owner = part != nullptr ? part->publish_owner : 0;
    *n_trees = part != nullptr ? part->publish_trees : 0;
    *tree = part != nullptr ? publish_row : nullptr;
    *ctx = part;
}
