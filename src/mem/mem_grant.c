/* Accounts, grants, shrink requests and the FIFO admission queue, all under the budget lock. */
#include "mem_internal.h"

static uint32_t mem_free_slabs(const mem_runtime *runtime)
{
    return runtime->slab_count - runtime->granted_total;
}

static uint32_t mem_saturating_sub(uint32_t value, uint32_t taken)
{
    return value > taken ? value - taken : 0;
}

/* Free slabs an admission may take: statements leave the background floor while no background task holds one. */
static uint32_t mem_admit_available(const mem_runtime *runtime, bool background)
{
    uint32_t kept = background || runtime->background_count != 0 ? 0 : MEM_BACKGROUND_MIN_SLABS;
    return mem_saturating_sub(mem_free_slabs(runtime), kept);
}

/* Free slabs an open or a growth may take without cutting into the admission floors. */
static uint32_t mem_open_available(const mem_runtime *runtime)
{
    return mem_saturating_sub(mem_free_slabs(runtime),
                              mem_saturating_sub(MEM_ADMISSION_FLOOR_SLABS, runtime->admitted_total));
}

static bool mem_is_admitted(const struct mem_account_entry *entry)
{
    return entry->state == MEM_ACCOUNT_ADMITTED || entry->state == MEM_ACCOUNT_BACKGROUND;
}

static void mem_grant_change(mem_runtime *runtime, struct mem_account_entry *entry, uint32_t added, uint32_t removed)
{
    if (added != 0) atomic_fetch_add_explicit(&entry->grant_used, (uint64_t)added << 32, memory_order_seq_cst);
    if (removed != 0) atomic_fetch_sub_explicit(&entry->grant_used, (uint64_t)removed << 32, memory_order_seq_cst);
    runtime->granted_total = runtime->granted_total + added - removed;
    if (mem_is_admitted(entry)) runtime->admitted_total = runtime->admitted_total + added - removed;
}

static void mem_entry_reset(struct mem_account_entry *entry, uint32_t floor, uint8_t state)
{
    atomic_store_explicit(&entry->grant_used, 0, memory_order_relaxed);
    atomic_store_explicit(&entry->peak, 0, memory_order_relaxed);
    atomic_store_explicit(&entry->shrink_wanted, 0, memory_order_relaxed);
    entry->floor = floor;
    entry->state = state;
}

/* Bumps the park word when someone waits; the caller unparks after unlocking. */
static bool mem_queue_bump(mem_runtime *runtime)
{
    if (runtime->queue_head == nullptr) return false;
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
    if (state == MEM_ACCOUNT_BACKGROUND) runtime->background_count++;
    if (id >= runtime->account_high) runtime->account_high = id + 1u;
    *out = id;
    return CN_OK;
}

cn_status mem_account_open(mem_runtime *runtime, uint32_t min_slabs, uint32_t want_slabs, mem_account *out)
{
    *out = 0;
    if (min_slabs > want_slabs) return CN_ERR_ARGUMENT;
    os_mutex_lock(&runtime->budget_lock);
    uint32_t available = mem_open_available(runtime);
    cn_status status = CN_ERR_MEMORY_LIMIT;
    if (available >= min_slabs)
        status = mem_account_take(runtime, min_slabs, want_slabs < available ? want_slabs : available, MEM_ACCOUNT_OPEN,
                                  out);
    os_mutex_unlock(&runtime->budget_lock);
    return status;
}

void mem_account_close(mem_runtime *runtime, mem_account account)
{
    CN_ASSERT(account >= MEM_ACC_FIRST_DYNAMIC);
    os_mutex_lock(&runtime->budget_lock);
    struct mem_account_entry *entry = mem_account_entry(runtime, account);
    uint64_t word = atomic_load_explicit(&entry->grant_used, memory_order_relaxed);
    CN_ASSERT(mem_word_used(word) == 0);
    mem_grant_change(runtime, entry, 0, mem_word_granted(word));
    runtime->shrink_outstanding -= atomic_load_explicit(&entry->shrink_wanted, memory_order_relaxed);
    if (entry->state == MEM_ACCOUNT_BACKGROUND) runtime->background_count--;
    mem_entry_reset(entry, 0, MEM_ACCOUNT_CLOSED);
    entry->next_closed = runtime->closed_head;
    runtime->closed_head = account;
    mem_unlock_and_wake(runtime, mem_queue_bump(runtime));
}

bool mem_grant_grow(mem_runtime *runtime, mem_account account, uint32_t extra_slabs)
{
    os_mutex_lock(&runtime->budget_lock);
    struct mem_account_entry *entry = mem_account_entry(runtime, account);
    uint32_t granted = mem_word_granted(atomic_load_explicit(&entry->grant_used, memory_order_relaxed));
    bool fixed = entry->state == MEM_ACCOUNT_FIXED && account != MEM_ACC_CACHE && account != MEM_ACC_PLANCACHE;
    // A waiting admission comes first, and an account asked to shrink does not grow.
    bool grown = !fixed && runtime->queue_head == nullptr &&
                 atomic_load_explicit(&entry->shrink_wanted, memory_order_relaxed) == 0 &&
                 extra_slabs <= mem_open_available(runtime) && extra_slabs <= mem_admit_available(runtime, false) &&
                 (account != MEM_ACC_PLANCACHE || extra_slabs <= runtime->plancache_max - granted);
    if (grown) mem_grant_change(runtime, entry, extra_slabs, 0);
    os_mutex_unlock(&runtime->budget_lock);
    return grown;
}

uint32_t mem_grant_shrink_request(mem_runtime *runtime, mem_account account)
{
    return atomic_load_explicit(&mem_account_entry(runtime, account)->shrink_wanted, memory_order_relaxed);
}

/* Takes back the unused grant above the floor, up to the shrink request. Caller holds the budget lock. */
static uint32_t mem_reclaim_locked(mem_runtime *runtime, struct mem_account_entry *entry)
{
    uint32_t wanted = atomic_load_explicit(&entry->shrink_wanted, memory_order_relaxed);
    if (wanted == 0) return 0;
    uint64_t word = atomic_load_explicit(&entry->grant_used, memory_order_seq_cst);
    uint32_t taken = 0;
    do {
        uint32_t used = mem_word_used(word);
        uint32_t keep = used > entry->floor ? used : entry->floor;
        taken = mem_saturating_sub(mem_word_granted(word), keep);
        if (taken > wanted) taken = wanted;
        if (taken == 0) return 0;
    } while (!atomic_compare_exchange_weak_explicit(&entry->grant_used, &word, word - ((uint64_t)taken << 32),
                                                    memory_order_seq_cst, memory_order_seq_cst));
    atomic_store_explicit(&entry->shrink_wanted, wanted - taken, memory_order_seq_cst);
    runtime->shrink_outstanding -= taken;
    runtime->granted_total -= taken;
    if (mem_is_admitted(entry)) runtime->admitted_total -= taken;
    return taken;
}

void mem_grant_reclaim(mem_runtime *runtime, mem_account account)
{
    os_mutex_lock(&runtime->budget_lock);
    uint32_t freed = mem_reclaim_locked(runtime, mem_account_entry(runtime, account));
    mem_unlock_and_wake(runtime, freed != 0 && mem_queue_bump(runtime));
}

/* Asks one holder for up to deficit more slabs and takes what it holds unused at once. Returns the slabs asked. */
static uint32_t mem_ask(mem_runtime *runtime, struct mem_account_entry *entry, uint32_t deficit)
{
    uint32_t wanted = atomic_load_explicit(&entry->shrink_wanted, memory_order_relaxed);
    uint32_t granted = mem_word_granted(atomic_load_explicit(&entry->grant_used, memory_order_relaxed));
    uint32_t asked = mem_saturating_sub(granted, entry->floor + wanted);
    if (asked > deficit) asked = deficit;
    if (asked == 0) return 0;
    atomic_store_explicit(&entry->shrink_wanted, wanted + asked, memory_order_seq_cst);
    runtime->shrink_outstanding += asked;
    mem_reclaim_locked(runtime, entry);
    return asked;
}

/* Asks for the deficit beyond what is already asked, in order: plan cache, cache above its floor, then running
 * statements and tasks above their minimum. */
static void mem_request_shrink(mem_runtime *runtime, uint32_t deficit)
{
    deficit = mem_saturating_sub(deficit, runtime->shrink_outstanding);
    deficit -= mem_ask(runtime, &runtime->accounts[MEM_ACC_PLANCACHE], deficit);
    deficit -= mem_ask(runtime, &runtime->accounts[MEM_ACC_CACHE], deficit);
    for (uint32_t id = MEM_ACC_FIRST_DYNAMIC; deficit != 0 && id < runtime->account_high; id++)
        if (mem_is_admitted(&runtime->accounts[id])) deficit -= mem_ask(runtime, &runtime->accounts[id], deficit);
}

static void mem_clear_shrink_requests(mem_runtime *runtime)
{
    for (uint32_t id = 0; runtime->shrink_outstanding != 0 && id < runtime->account_high; id++) {
        struct mem_account_entry *entry = &runtime->accounts[id];
        runtime->shrink_outstanding -= atomic_load_explicit(&entry->shrink_wanted, memory_order_relaxed);
        atomic_store_explicit(&entry->shrink_wanted, 0, memory_order_relaxed);
    }
}

/* Serves the head of the queue now, or returns CN_WAIT after asking holders for the missing slabs. */
static cn_status mem_admit_head(mem_runtime *runtime, uint32_t min_slabs, uint32_t want_slabs, bool background,
                                mem_account *out)
{
    uint32_t available = mem_admit_available(runtime, background);
    if (available < min_slabs) {
        mem_request_shrink(runtime, min_slabs - available);
        available = mem_admit_available(runtime, background);
    }
    if (available >= min_slabs)
        return mem_account_take(runtime, min_slabs, want_slabs < available ? want_slabs : available,
                                background ? MEM_ACCOUNT_BACKGROUND : MEM_ACCOUNT_ADMITTED, out);
    // Everything admitted ends and gives its grant back; if even that is short, waiting never ends.
    const struct mem_account_entry *cache = &runtime->accounts[MEM_ACC_CACHE];
    uint64_t releasable =
        (uint64_t)mem_free_slabs(runtime) + runtime->admitted_total +
        mem_word_granted(atomic_load_explicit(&runtime->accounts[MEM_ACC_PLANCACHE].grant_used, memory_order_relaxed)) +
        mem_saturating_sub(mem_word_granted(atomic_load_explicit(&cache->grant_used, memory_order_relaxed)),
                           cache->floor);
    if (!background) releasable -= releasable < MEM_BACKGROUND_MIN_SLABS ? releasable : MEM_BACKGROUND_MIN_SLABS;
    return releasable < min_slabs ? CN_ERR_MEMORY_LIMIT : CN_WAIT;
}

/* Unlinks queue and clears it. True when the head changed and a waiter must look again. */
static bool mem_queue_leave(mem_runtime *runtime, struct mem_admission *queue)
{
    bool was_head = runtime->queue_head == queue;
    if (queue->prev != nullptr)
        queue->prev->next = queue->next;
    else
        runtime->queue_head = queue->next;
    if (queue->next != nullptr)
        queue->next->prev = queue->prev;
    else
        runtime->queue_tail = queue->prev;
    runtime->waiting--;
    *queue = (struct mem_admission){0};
    if (runtime->queue_head == nullptr) {
        mem_clear_shrink_requests(runtime);
        return false;
    }
    return was_head && mem_queue_bump(runtime);
}

cn_status mem_admit(mem_runtime *runtime, uint32_t min_slabs, uint32_t want_slabs, uint32_t flags,
                    struct mem_admission *queue, mem_account *out)
{
    *out = 0;
    if (min_slabs == 0 || min_slabs > want_slabs || (flags & ~MEM_ADMIT_BACKGROUND) != 0) return CN_ERR_ARGUMENT;
    bool background = (flags & MEM_ADMIT_BACKGROUND) != 0;
    os_mutex_lock(&runtime->budget_lock);
    uint32_t ceiling = runtime->admit_ceiling - (background ? 0 : MEM_BACKGROUND_MIN_SLABS);
    bool wake = false;
    cn_status status = CN_WAIT;
    if (!queue->queued && min_slabs > ceiling) {
        status = CN_ERR_MEMORY_LIMIT;
    } else {
        if (!queue->queued) {
            *queue = (struct mem_admission){.prev = runtime->queue_tail, .queued = 1};
            if (runtime->queue_tail != nullptr)
                runtime->queue_tail->next = queue;
            else
                runtime->queue_head = queue;
            runtime->queue_tail = queue;
            runtime->waiting++;
        }
        if (runtime->queue_head == queue) {
            status = mem_admit_head(runtime, min_slabs, want_slabs, background, out);
            if (status != CN_WAIT) wake = mem_queue_leave(runtime, queue);
        }
        if (status == CN_WAIT) {
            queue->word = &runtime->admission_word;
            queue->value = atomic_load_explicit(&runtime->admission_word, memory_order_acquire);
        }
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

uint32_t mem_admit_preview(mem_runtime *runtime, uint32_t min_slabs, uint32_t want_slabs)
{
    os_mutex_lock(&runtime->budget_lock);
    uint32_t available = runtime->queue_head == nullptr ? mem_admit_available(runtime, false) : 0;
    os_mutex_unlock(&runtime->budget_lock);
    if (available < min_slabs || min_slabs > want_slabs) return 0;
    return want_slabs < available ? want_slabs : available;
}
