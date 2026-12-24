/* Accounts, grants, shrink requests and the two FIFO admission lanes, all under the budget lock. */
#include "mem_internal.h"

static uint32_t mem_free_slabs(const mem_runtime *runtime)
{
    return runtime->slab_count - runtime->granted_total;
}

static uint32_t mem_saturating_sub(uint32_t value, uint32_t taken)
{
    return value > taken ? value - taken : 0;
}

static uint32_t mem_min(uint32_t left, uint32_t right)
{
    return left < right ? left : right;
}

static bool mem_anyone_waits(const mem_runtime *runtime)
{
    return runtime->queue_head[MEM_LANE_STATEMENT] != nullptr || runtime->queue_head[MEM_LANE_BACKGROUND] != nullptr;
}

/* The part of the background floor that background grants do not hold stays free. */
static uint32_t mem_background_floor(const mem_runtime *runtime)
{
    return mem_saturating_sub(MEM_BACKGROUND_MIN_SLABS, runtime->background_granted);
}

/* The part of the transaction floor that transaction accounts do not hold stays free for the next one. */
static uint32_t mem_txn_floor(const mem_runtime *runtime)
{
    return mem_saturating_sub(MEM_TXN_SLABS, runtime->txn_granted);
}

/* The free slabs that an admission may take. While statements wait, a background task takes only from the floor, which
 * is why it never waits behind them for it. */
static uint32_t mem_admit_available(const mem_runtime *runtime, bool background)
{
    uint32_t free = mem_saturating_sub(mem_free_slabs(runtime), mem_txn_floor(runtime));
    if (!background) return mem_saturating_sub(free, mem_background_floor(runtime));
    if (runtime->queue_head[MEM_LANE_STATEMENT] != nullptr) return mem_min(free, mem_background_floor(runtime));
    return free;
}

/* The free slabs that an open or a growth may take: none while anyone waits, and never the admission or background
 * floors. */
static uint32_t mem_grow_available(const mem_runtime *runtime)
{
    if (mem_anyone_waits(runtime)) return 0;
    uint32_t kept = mem_saturating_sub(MEM_ADMISSION_FLOOR_SLABS, runtime->admitted_total);
    if (kept < mem_background_floor(runtime)) kept = mem_background_floor(runtime);
    return mem_saturating_sub(mem_free_slabs(runtime), kept + mem_txn_floor(runtime));
}

static bool mem_is_admitted(const struct mem_account_entry *entry)
{
    return entry->state == MEM_ACCOUNT_ADMITTED || entry->state == MEM_ACCOUNT_BACKGROUND ||
           entry->state == MEM_ACCOUNT_TXN;
}

/* Updates the runtime's totals for a grant that changed by added and removed slabs. */
static void mem_grant_count(mem_runtime *runtime, const struct mem_account_entry *entry, uint32_t added,
                            uint32_t removed)
{
    runtime->granted_total = runtime->granted_total + added - removed;
    if (mem_is_admitted(entry)) runtime->admitted_total = runtime->admitted_total + added - removed;
    if (entry->state == MEM_ACCOUNT_BACKGROUND)
        runtime->background_granted = runtime->background_granted + added - removed;
    if (entry->state == MEM_ACCOUNT_TXN) runtime->txn_granted = runtime->txn_granted + added - removed;
    if (entry->retired) runtime->retired_granted = runtime->retired_granted + added - removed;
}

static void mem_grant_change(mem_runtime *runtime, struct mem_account_entry *entry, uint32_t added, uint32_t removed)
{
    if (added != 0) atomic_fetch_add_explicit(&entry->grant_used, (uint64_t)added << 32, memory_order_seq_cst);
    if (removed != 0) atomic_fetch_sub_explicit(&entry->grant_used, (uint64_t)removed << 32, memory_order_seq_cst);
    mem_grant_count(runtime, entry, added, removed);
}

static void mem_entry_reset(struct mem_account_entry *entry, uint32_t floor, uint8_t state)
{
    atomic_store_explicit(&entry->grant_used, 0, memory_order_relaxed);
    atomic_store_explicit(&entry->peak, 0, memory_order_relaxed);
    atomic_store_explicit(&entry->shrink_wanted, 0, memory_order_relaxed);
    entry->floor = floor;
    entry->state = state;
    entry->retired = false;
    entry->owner = nullptr;
}

/* Bumps the park word when someone waits; the caller unparks after unlocking. */
static bool mem_queue_bump(mem_runtime *runtime)
{
    if (!mem_anyone_waits(runtime)) return false;
    atomic_fetch_add_explicit(&runtime->admission_word, 1, memory_order_release);
    return true;
}

static void mem_unlock_and_wake(mem_runtime *runtime, bool wake)
{
    os_mutex_unlock(&runtime->budget_lock);
    if (wake) os_unpark_all(&runtime->admission_word);
}

static cn_status mem_account_take(mem_runtime *runtime, uint32_t floor, uint32_t granted, uint8_t state,
                                  mem_account *out)
{
    mem_account id = runtime->closed_head;
    if (id == 0) return CN_ERR_BUSY;
    struct mem_account_entry *entry = &runtime->accounts[id];
    runtime->closed_head = entry->next_closed;
    mem_entry_reset(entry, floor, state);
    mem_grant_change(runtime, entry, granted, 0);
    if (id >= runtime->account_high) runtime->account_high = id + 1u;
    *out = id;
    return CN_OK;
}

cn_status mem_account_open(mem_runtime *runtime, uint32_t min_slabs, uint32_t want_slabs, mem_account *out)
{
    *out = 0;
    if (mem_test_fail()) return CN_ERR_NO_GRANT;
    if (min_slabs > want_slabs) return CN_ERR_ARGUMENT;
    os_mutex_lock(&runtime->budget_lock);
    uint32_t available = mem_grow_available(runtime);
    cn_status status = CN_ERR_NO_GRANT;
    if (!mem_anyone_waits(runtime))
        status = available < min_slabs
                     ? CN_ERR_MEMORY_LIMIT
                     : mem_account_take(runtime, min_slabs, mem_min(want_slabs, available), MEM_ACCOUNT_OPEN, out);
    os_mutex_unlock(&runtime->budget_lock);
    return status;
}

/* The first share is part of the floors granted at init, so only the databases after it grow the reserves. */
cn_status mem_reserve_db_add(mem_runtime *runtime)
{
    os_mutex_lock(&runtime->budget_lock);
    cn_status status = CN_OK;
    if (runtime->db_shares != 0)
        status = mem_anyone_waits(runtime) ? CN_ERR_NO_GRANT
                 : mem_grow_available(runtime) < MEM_DB_RES_COMMIT_SLABS + MEM_DB_RES_CKPT_SLABS +
                                                     MEM_DB_RES_SYSTXN_SLABS + runtime->db_fixed_slabs
                     ? CN_ERR_MEMORY_LIMIT
                     : CN_OK;
    if (status == CN_OK && runtime->db_shares != 0) {
        mem_grant_change(runtime, &runtime->accounts[MEM_ACC_RES_COMMIT], MEM_DB_RES_COMMIT_SLABS, 0);
        mem_grant_change(runtime, &runtime->accounts[MEM_ACC_RES_CKPT], MEM_DB_RES_CKPT_SLABS, 0);
        mem_grant_change(runtime, &runtime->accounts[MEM_ACC_RES_SYSTXN], MEM_DB_RES_SYSTXN_SLABS, 0);
        mem_grant_change(runtime, &runtime->accounts[MEM_ACC_FIXED], runtime->db_fixed_slabs, 0);
    }
    if (status == CN_OK) runtime->db_shares++;
    os_mutex_unlock(&runtime->budget_lock);
    return status;
}

void mem_reserve_db_remove(mem_runtime *runtime)
{
    static const uint32_t share[] = {[MEM_ACC_RES_COMMIT] = MEM_DB_RES_COMMIT_SLABS,
                                     [MEM_ACC_RES_CKPT] = MEM_DB_RES_CKPT_SLABS,
                                     [MEM_ACC_RES_SYSTXN] = MEM_DB_RES_SYSTXN_SLABS};
    os_mutex_lock(&runtime->budget_lock);
    CN_ASSERT(runtime->db_shares != 0);
    bool shrunk = runtime->db_shares > 1;
    for (mem_account id = MEM_ACC_RES_COMMIT; id <= MEM_ACC_RES_SYSTXN; id++) {
        if (share[id] == 0) continue;
        struct mem_account_entry *entry = &runtime->accounts[id];
        uint64_t word = atomic_load_explicit(&entry->grant_used, memory_order_relaxed);
        CN_ASSERT(mem_word_granted(word) - mem_word_used(word) >= share[id]);
        if (shrunk) mem_grant_change(runtime, entry, 0, share[id]);
    }
    if (shrunk) {
        struct mem_account_entry *entry = &runtime->accounts[MEM_ACC_FIXED];
        uint64_t word = atomic_load_explicit(&entry->grant_used, memory_order_relaxed);
        CN_ASSERT(mem_word_granted(word) - mem_word_used(word) >= runtime->db_fixed_slabs);
        mem_grant_change(runtime, entry, 0, runtime->db_fixed_slabs);
    }
    runtime->db_shares--;
    mem_unlock_and_wake(runtime, shrunk && mem_queue_bump(runtime));
}

static uint32_t mem_reclaim_locked(mem_runtime *runtime, struct mem_account_entry *entry);

/* Caller holds the budget lock. */
static void mem_account_close_locked(mem_runtime *runtime, mem_account account)
{
    struct mem_account_entry *entry = mem_account_entry(runtime, account);
    uint64_t word = atomic_load_explicit(&entry->grant_used, memory_order_relaxed);
    CN_ASSERT(mem_word_used(word) == 0);
    mem_grant_change(runtime, entry, 0, mem_word_granted(word));
    runtime->shrink_outstanding -= atomic_load_explicit(&entry->shrink_wanted, memory_order_relaxed);
    mem_entry_reset(entry, 0, MEM_ACCOUNT_CLOSED);
    entry->next_closed = runtime->closed_head;
    runtime->closed_head = account;
}

void mem_account_close(mem_runtime *runtime, mem_account account)
{
    CN_ASSERT(account >= MEM_ACC_FIRST_DYNAMIC);
    os_mutex_lock(&runtime->budget_lock);
    mem_account_close_locked(runtime, account);
    mem_unlock_and_wake(runtime, mem_queue_bump(runtime));
}

void mem_account_retire(mem_runtime *runtime, mem_account account)
{
    CN_ASSERT(account >= MEM_ACC_FIRST_DYNAMIC);
    os_mutex_lock(&runtime->budget_lock);
    struct mem_account_entry *entry = mem_account_entry(runtime, account);
    CN_ASSERT(entry->state != MEM_ACCOUNT_TXN && !entry->retired);
    // A shrink request for the whole grant: the unused part comes back now, and each put returns the share of its slab.
    entry->retired = true;
    entry->floor = 0;
    uint32_t granted = mem_word_granted(atomic_load_explicit(&entry->grant_used, memory_order_relaxed));
    runtime->retired_granted += granted;
    uint32_t wanted = atomic_load_explicit(&entry->shrink_wanted, memory_order_relaxed);
    runtime->shrink_outstanding += granted - wanted;
    atomic_store_explicit(&entry->shrink_wanted, granted, memory_order_seq_cst);
    mem_reclaim_locked(runtime, entry);
    if (mem_word_used(atomic_load_explicit(&entry->grant_used, memory_order_seq_cst)) == 0)
        mem_account_close_locked(runtime, account);
    mem_unlock_and_wake(runtime, mem_queue_bump(runtime));
}

bool mem_grant_grow(mem_runtime *runtime, mem_account account, uint32_t extra_slabs)
{
    if (mem_test_fail()) return false;
    os_mutex_lock(&runtime->budget_lock);
    struct mem_account_entry *entry = mem_account_entry(runtime, account);
    // An account that was asked to shrink does not grow.
    bool grown = entry->state != MEM_ACCOUNT_FIXED && entry->state != MEM_ACCOUNT_TXN &&
                 atomic_load_explicit(&entry->shrink_wanted, memory_order_relaxed) == 0 &&
                 extra_slabs <= mem_grow_available(runtime);
    if (grown) mem_grant_change(runtime, entry, extra_slabs, 0);
    os_mutex_unlock(&runtime->budget_lock);
    return grown;
}

void mem_grant_fill(mem_runtime *runtime, mem_account account, uint32_t slabs)
{
    // Each slab lowers what admission keeps free of the next, so one call for all of them could be refused.
    while (mem_grant_of(runtime, account) < slabs && mem_grant_grow(runtime, account, 1)) {
    }
}

uint32_t mem_grant_shrink(mem_runtime *runtime, mem_account account, uint32_t slabs)
{
    os_mutex_lock(&runtime->budget_lock);
    struct mem_account_entry *entry = mem_account_entry(runtime, account);
    CN_ASSERT(entry->state != MEM_ACCOUNT_FIXED && entry->state != MEM_ACCOUNT_TXN);
    uint64_t word = atomic_load_explicit(&entry->grant_used, memory_order_seq_cst);
    uint32_t taken = 0;
    do {
        uint32_t used = mem_word_used(word);
        taken = mem_min(mem_saturating_sub(mem_word_granted(word), used > entry->floor ? used : entry->floor), slabs);
    } while (taken != 0 &&
             !atomic_compare_exchange_weak_explicit(&entry->grant_used, &word, word - ((uint64_t)taken << 32),
                                                    memory_order_seq_cst, memory_order_seq_cst));
    mem_grant_count(runtime, entry, 0, taken);
    mem_unlock_and_wake(runtime, taken != 0 && mem_queue_bump(runtime));
    return taken;
}

uint32_t mem_grant_of(mem_runtime *runtime, mem_account account)
{
    return mem_word_granted(
        atomic_load_explicit(&mem_account_entry(runtime, account)->grant_used, memory_order_relaxed));
}

uint32_t mem_used_of(mem_runtime *runtime, mem_account account)
{
    return mem_word_used(atomic_load_explicit(&mem_account_entry(runtime, account)->grant_used, memory_order_relaxed));
}

uint32_t mem_grant_shrink_request(mem_runtime *runtime, mem_account account)
{
    return atomic_load_explicit(&mem_account_entry(runtime, account)->shrink_wanted, memory_order_relaxed);
}

/* Takes back the unused grant above the floor, up to the amount of the shrink request. The caller holds the budget
 * lock. */
static uint32_t mem_reclaim_locked(mem_runtime *runtime, struct mem_account_entry *entry)
{
    uint32_t wanted = atomic_load_explicit(&entry->shrink_wanted, memory_order_relaxed);
    if (wanted == 0) return 0;
    uint64_t word = atomic_load_explicit(&entry->grant_used, memory_order_seq_cst);
    uint32_t taken = 0;
    do {
        uint32_t used = mem_word_used(word);
        uint32_t keep = used > entry->floor ? used : entry->floor;
        taken = mem_min(mem_saturating_sub(mem_word_granted(word), keep), wanted);
        if (taken == 0) return 0;
    } while (!atomic_compare_exchange_weak_explicit(&entry->grant_used, &word, word - ((uint64_t)taken << 32),
                                                    memory_order_seq_cst, memory_order_seq_cst));
    atomic_store_explicit(&entry->shrink_wanted, wanted - taken, memory_order_seq_cst);
    runtime->shrink_outstanding -= taken;
    mem_grant_count(runtime, entry, 0, taken);
    return taken;
}

void mem_grant_reclaim(mem_runtime *runtime, mem_account account)
{
    os_mutex_lock(&runtime->budget_lock);
    // A concurrent put's reclaim might have closed a retired account since this put's slab was put back.
    struct mem_account_entry *entry = &runtime->accounts[account];
    uint32_t freed = entry->state == MEM_ACCOUNT_CLOSED ? 0 : mem_reclaim_locked(runtime, entry);
    if (entry->state != MEM_ACCOUNT_CLOSED && entry->retired &&
        mem_word_used(atomic_load_explicit(&entry->grant_used, memory_order_seq_cst)) == 0) {
        mem_account_close_locked(runtime, account);
        freed = 1;
    }
    mem_unlock_and_wake(runtime, freed != 0 && mem_queue_bump(runtime));
}

uint32_t mem_grant_park(mem_runtime *runtime, mem_account account, uint32_t keep)
{
    os_mutex_lock(&runtime->budget_lock);
    struct mem_account_entry *entry = mem_account_entry(runtime, account);
    CN_ASSERT(entry->state == MEM_ACCOUNT_ADMITTED && !entry->retired);
    uint64_t word = atomic_load_explicit(&entry->grant_used, memory_order_seq_cst);
    uint32_t taken = 0;
    do {
        taken = mem_saturating_sub(mem_word_granted(word), mem_word_used(word) + keep);
    } while (taken != 0 &&
             !atomic_compare_exchange_weak_explicit(&entry->grant_used, &word, word - ((uint64_t)taken << 32),
                                                    memory_order_seq_cst, memory_order_seq_cst));
    runtime->shrink_outstanding -= atomic_load_explicit(&entry->shrink_wanted, memory_order_relaxed);
    atomic_store_explicit(&entry->shrink_wanted, 0, memory_order_seq_cst);
    mem_grant_count(runtime, entry, 0, taken);
    mem_unlock_and_wake(runtime, taken != 0 && mem_queue_bump(runtime));
    return taken;
}

void mem_grant_join(mem_runtime *runtime, mem_account account, mem_account from)
{
    os_mutex_lock(&runtime->budget_lock);
    const uint32_t granted = mem_grant_of(runtime, from);
    mem_account_close_locked(runtime, from);
    mem_grant_change(runtime, mem_account_entry(runtime, account), granted, 0);
    os_mutex_unlock(&runtime->budget_lock);
}

/* Asks one holder for up to *deficit more slabs, lowers *deficit by what it asked, and takes what the holder has
 * unused at once. Returns the slabs taken. */
static uint32_t mem_ask(mem_runtime *runtime, struct mem_account_entry *entry, uint32_t *deficit)
{
    uint32_t wanted = atomic_load_explicit(&entry->shrink_wanted, memory_order_relaxed);
    uint32_t granted = mem_word_granted(atomic_load_explicit(&entry->grant_used, memory_order_relaxed));
    uint32_t asked = mem_min(mem_saturating_sub(granted, entry->floor + wanted), *deficit);
    if (asked == 0) return 0;
    atomic_store_explicit(&entry->shrink_wanted, wanted + asked, memory_order_seq_cst);
    runtime->shrink_outstanding += asked;
    *deficit -= asked;
    return mem_reclaim_locked(runtime, entry);
}

/* Asks for the part of the deficit that is not already asked for, in this order: the cache above its floor, then
 * running statements and tasks above their minimum. Returns the number of slabs taken back at once. */
static uint32_t mem_request_shrink(mem_runtime *runtime, uint32_t deficit)
{
    deficit = mem_saturating_sub(deficit, runtime->shrink_outstanding - runtime->retired_granted);
    uint32_t taken = mem_ask(runtime, &runtime->accounts[MEM_ACC_CACHE], &deficit);
    for (uint32_t id = MEM_ACC_FIRST_DYNAMIC; deficit != 0 && id < runtime->account_high; id++)
        if (mem_is_admitted(&runtime->accounts[id])) taken += mem_ask(runtime, &runtime->accounts[id], &deficit);
    return taken;
}

/* A retired account keeps its request, which is for its whole grant and which each put lowers. */
static void mem_clear_shrink_requests(mem_runtime *runtime)
{
    for (uint32_t id = 0; runtime->shrink_outstanding != runtime->retired_granted && id < runtime->account_high; id++) {
        struct mem_account_entry *entry = &runtime->accounts[id];
        if (entry->retired) continue;
        runtime->shrink_outstanding -= atomic_load_explicit(&entry->shrink_wanted, memory_order_relaxed);
        atomic_store_explicit(&entry->shrink_wanted, 0, memory_order_relaxed);
    }
}

/* The slabs that an admission can get from the free slabs and from every grant that ends or shrinks. Once all admitted
 * accounts have ended and the cache is at its floor, nothing more ever comes back. */
static uint64_t mem_releasable(const mem_runtime *runtime, bool background)
{
    const struct mem_account_entry *cache = &runtime->accounts[MEM_ACC_CACHE];
    uint64_t releasable =
        (uint64_t)mem_free_slabs(runtime) + runtime->admitted_total - runtime->retired_granted +
        mem_saturating_sub(mem_word_granted(atomic_load_explicit(&cache->grant_used, memory_order_relaxed)),
                           cache->floor);
    if (!background) releasable -= releasable < MEM_BACKGROUND_MIN_SLABS ? releasable : MEM_BACKGROUND_MIN_SLABS;
    // Slabs that the transaction floor holds or gets back go only to transactions.
    return releasable > MEM_TXN_SLABS ? releasable - MEM_TXN_SLABS : 0;
}

/* Serves the head of a lane now, or returns CN_WAIT after asking holders for the missing slabs. Sets *gave_back when an
 * ask took slabs back at once, which may serve the head of the other lane. Fails before asking anyone when the account
 * table is full or when no release can ever serve the head, so that no holder is cut for nothing. */
static cn_status mem_admit_head(mem_runtime *runtime, uint32_t min_slabs, uint32_t want_slabs, bool background,
                                mem_account *out, bool *gave_back)
{
    if (runtime->closed_head == 0) return CN_ERR_BUSY;
    uint32_t available = mem_admit_available(runtime, background);
    if (available < min_slabs && mem_releasable(runtime, background) < min_slabs) return CN_ERR_MEMORY_LIMIT;
    // A background task behind waiting statements can use only the floor, so asking holders would not help it.
    if (available < min_slabs && (!background || runtime->queue_head[MEM_LANE_STATEMENT] == nullptr)) {
        *gave_back = mem_request_shrink(runtime, min_slabs - available) != 0;
        available = mem_admit_available(runtime, background);
    }
    if (available < min_slabs) return CN_WAIT;
    return mem_account_take(runtime, min_slabs, mem_min(want_slabs, available),
                            background ? MEM_ACCOUNT_BACKGROUND : MEM_ACCOUNT_ADMITTED, out);
}

/* Unlinks queue and clears it. True when the head of a lane changed: the requests of a head that had asked are dropped,
 * and every waiter looks again, with the new head asking for what it lacks. */
static bool mem_queue_leave(mem_runtime *runtime, struct mem_admission *queue)
{
    uint32_t lane = queue->background ? MEM_LANE_BACKGROUND : MEM_LANE_STATEMENT;
    bool was_head = runtime->queue_head[lane] == queue;
    // A background head asks holders only while no statement waits.
    bool asked = was_head && (lane == MEM_LANE_STATEMENT || runtime->queue_head[MEM_LANE_STATEMENT] == nullptr);
    if (queue->prev != nullptr)
        queue->prev->next = queue->next;
    else
        runtime->queue_head[lane] = queue->next;
    if (queue->next != nullptr)
        queue->next->prev = queue->prev;
    else
        runtime->queue_tail[lane] = queue->prev;
    runtime->waiting--;
    *queue = (struct mem_admission){0};
    if (!was_head) return false;
    if (asked) mem_clear_shrink_requests(runtime);
    return mem_queue_bump(runtime);
}

static void mem_queue_join(mem_runtime *runtime, struct mem_admission *queue, bool background)
{
    uint32_t lane = background ? MEM_LANE_BACKGROUND : MEM_LANE_STATEMENT;
    *queue = (struct mem_admission){.prev = runtime->queue_tail[lane], .queued = true, .background = background};
    if (runtime->queue_tail[lane] != nullptr)
        runtime->queue_tail[lane]->next = queue;
    else
        runtime->queue_head[lane] = queue;
    runtime->queue_tail[lane] = queue;
    runtime->waiting++;
}

cn_status mem_admit(mem_runtime *runtime, uint32_t min_slabs, uint32_t want_slabs, uint32_t flags,
                    struct mem_admission *queue, mem_account *out)
{
    *out = 0;
    bool background = (flags & MEM_ADMIT_BACKGROUND) != 0;
    os_mutex_lock(&runtime->budget_lock);
    bool txn = (flags & MEM_ADMIT_TXN) != 0;
    uint32_t ceiling = runtime->admit_ceiling - (background ? 0 : MEM_BACKGROUND_MIN_SLABS) - MEM_TXN_SLABS;
    cn_status status = CN_WAIT;
    bool gave_back = false;
    if (min_slabs == 0 || min_slabs > want_slabs ||
        (flags & ~(MEM_ADMIT_BACKGROUND | MEM_ADMIT_TXN | MEM_ADMIT_RESUME)) != 0 ||
        (background && (flags != MEM_ADMIT_BACKGROUND || min_slabs > MEM_BACKGROUND_MIN_SLABS)) ||
        (txn && want_slabs > MEM_TXN_SLABS) || (queue->queued && queue->background != background)) {
        status = CN_ERR_ARGUMENT;
    } else if (txn && min_slabs <= mem_txn_floor(runtime)) {
        // The floor that no other grant takes: one transaction account is always grantable, ahead of any queue.
        status =
            mem_account_take(runtime, min_slabs, mem_min(want_slabs, mem_txn_floor(runtime)), MEM_ACCOUNT_TXN, out);
    } else if (min_slabs > ceiling) {
        status = CN_ERR_MEMORY_LIMIT;
    } else if (!queue->queued && runtime->closed_head == 0) {
        status = CN_ERR_BUSY;
    } else {
        if (!queue->queued) mem_queue_join(runtime, queue, background);
        // A head that lacks what a parked statement still holds would wait for that one's end, which waits behind it.
        const bool resumes = (flags & MEM_ADMIT_RESUME) != 0 && mem_admit_available(runtime, false) >= min_slabs;
        if (resumes || runtime->queue_head[background ? MEM_LANE_BACKGROUND : MEM_LANE_STATEMENT] == queue)
            status = mem_admit_head(runtime, min_slabs, want_slabs, background, out, &gave_back);
    }
    // Slabs an ask took back may serve the other lane's head: move the word before the caller reads it.
    bool wake = gave_back && mem_queue_bump(runtime);
    // Only CN_WAIT leaves the object queued.
    if (status == CN_WAIT) {
        queue->word = &runtime->admission_word;
        queue->value = atomic_load_explicit(&runtime->admission_word, memory_order_acquire);
    } else if (queue->queued) {
        wake = mem_queue_leave(runtime, queue) || wake;
    }
    mem_unlock_and_wake(runtime, wake);
    return status;
}

void mem_admit_cancel(mem_runtime *runtime, struct mem_admission *queue)
{
    os_mutex_lock(&runtime->budget_lock);
    bool wake = queue->queued && mem_queue_leave(runtime, queue);
    mem_unlock_and_wake(runtime, wake);
}

void mem_account_owner(mem_runtime *runtime, mem_account account, const void *owner)
{
    os_mutex_lock(&runtime->budget_lock);
    mem_account_entry(runtime, account)->owner = owner;
    os_mutex_unlock(&runtime->budget_lock);
}

bool mem_admit_blocked(mem_runtime *runtime, const struct mem_admission *queue, uint32_t min_slabs, const void *owner)
{
    os_mutex_lock(&runtime->budget_lock);
    uint64_t needed = min_slabs;
    for (uint32_t id = MEM_ACC_FIRST_DYNAMIC; id < runtime->account_high; id++) {
        const struct mem_account_entry *entry = &runtime->accounts[id];
        if (entry->owner == owner && mem_is_admitted(entry) && !entry->retired)
            needed += mem_word_granted(atomic_load_explicit(&entry->grant_used, memory_order_relaxed));
    }
    // The holders were asked for their unused slabs only for the head.
    const bool blocked = runtime->queue_head[MEM_LANE_STATEMENT] == queue && mem_releasable(runtime, false) < needed;
    os_mutex_unlock(&runtime->budget_lock);
    return blocked;
}

uint32_t mem_admit_preview(mem_runtime *runtime, uint32_t min_slabs, uint32_t want_slabs)
{
    os_mutex_lock(&runtime->budget_lock);
    uint32_t available = runtime->queue_head[MEM_LANE_STATEMENT] == nullptr ? mem_admit_available(runtime, false) : 0;
    os_mutex_unlock(&runtime->budget_lock);
    if (available < min_slabs || min_slabs > want_slabs) return 0;
    return mem_min(want_slabs, available);
}

uint32_t mem_grow_preview(mem_runtime *runtime)
{
    os_mutex_lock(&runtime->budget_lock);
    uint32_t slabs = mem_grow_available(runtime);
    os_mutex_unlock(&runtime->budget_lock);
    return slabs;
}
