/* A random model over admit, cancel, get, put, grow, open, close, cache traffic and a full account table, checking
 * after every step: FIFO per lane, the lane rules, grant bounds, failures only when nothing can serve and with no grant
 * cut or request added, no request with an empty queue and no lost wake-up. */
#include "mem_test.h"

enum {
    MEM_MODEL_HOLDERS = 12,
    MEM_MODEL_HELD = 64,
    MEM_MODEL_STEPS = 50000,
    MEM_MODEL_SEEDS = 6,
    MEM_MODEL_ACCOUNTS = 512,
    /* Large enough minimums to reach CN_ERR_MEMORY_LIMIT at small arenas. */
    MEM_MODEL_OPEN_MIN = 20,
    MEM_MODEL_STATEMENT_MIN = 70,
};

struct mem_model_holder {
    struct mem_admission queue;
    mem_account account;
    uint32_t min_slabs, want_slabs, flags;
    bool waiting;
    uint32_t held_count;
    mem_slab held[MEM_MODEL_HELD];
};

struct mem_model {
    mem_runtime *runtime;
    uint64_t seed;
    struct mem_model_holder holders[MEM_MODEL_HOLDERS];
    uint32_t cache_count;
    mem_slab cache[MEM_MODEL_HELD];
    mem_account cache_owner[MEM_MODEL_HELD];
    /* Empty accounts that fill the table, so admissions meet CN_ERR_BUSY. */
    uint32_t filler_count;
    mem_account fillers[MEM_MODEL_ACCOUNTS];
    uint32_t grants[MEM_MODEL_ACCOUNTS];
    uint32_t served, waits, limits, busy;
};

static uint32_t mem_model_floor(const mem_runtime *runtime)
{
    return runtime->background_granted >= MEM_BACKGROUND_MIN_SLABS
               ? 0
               : MEM_BACKGROUND_MIN_SLABS - runtime->background_granted;
}

static uint32_t mem_model_txn_floor(const mem_runtime *runtime)
{
    return runtime->txn_granted >= MEM_TXN_SLABS ? 0 : MEM_TXN_SLABS - runtime->txn_granted;
}

/* What a lane's head could take now without asking anyone. */
static uint32_t mem_model_available(const mem_runtime *runtime, bool background)
{
    uint32_t free = mem_test_free(runtime), floor = mem_model_floor(runtime), txn_floor = mem_model_txn_floor(runtime);
    free = free > txn_floor ? free - txn_floor : 0;
    if (!background) return free > floor ? free - floor : 0;
    if (runtime->queue_head[MEM_LANE_STATEMENT] != nullptr) return free < floor ? free : floor;
    return free;
}

/* Slabs that could ever reach an admission: free, admitted grants, the plan cache and the cache above its floor. */
static uint64_t mem_model_releasable(mem_runtime *runtime, bool background)
{
    uint64_t releasable =
        (uint64_t)mem_test_free(runtime) + runtime->admitted_total - runtime->retired_granted +
        mem_test_granted(runtime, MEM_ACC_PLANCACHE);
    uint32_t cache = mem_test_granted(runtime, MEM_ACC_CACHE), floor = runtime->accounts[MEM_ACC_CACHE].floor;
    releasable += cache > floor ? cache - floor : 0;
    if (!background) releasable = releasable > MEM_BACKGROUND_MIN_SLABS ? releasable - MEM_BACKGROUND_MIN_SLABS : 0;
    return releasable > MEM_TXN_SLABS ? releasable - MEM_TXN_SLABS : 0;
}

static uint32_t mem_model_grant(mem_runtime *runtime, uint32_t id)
{
    return runtime->accounts[id].state == MEM_ACCOUNT_CLOSED ? 0 : mem_test_granted(runtime, (mem_account)id);
}

static void mem_model_snapshot(struct mem_model *model)
{
    for (uint32_t id = 0; id < model->runtime->account_high; id++)
        model->grants[id] = mem_model_grant(model->runtime, id);
}

static bool mem_model_unchanged(const struct mem_model *model)
{
    for (uint32_t id = 0; id < model->runtime->account_high; id++)
        if (mem_model_grant(model->runtime, id) != model->grants[id]) return false;
    return true;
}

/* A call for a holder that waits or starts an admission. False when the result breaks a rule. */
static bool mem_model_admit(struct mem_model *model, struct mem_model_holder *holder)
{
    mem_runtime *runtime = model->runtime;
    bool background = (holder->flags & MEM_ADMIT_BACKGROUND) != 0;
    // A transaction the transaction floor covers is served at once, ahead of every queue, or finds the table full.
    if ((holder->flags & MEM_ADMIT_TXN) != 0 && holder->min_slabs <= mem_model_txn_floor(runtime)) {
        bool full = runtime->closed_head == 0;
        uint32_t txn_floor = mem_model_txn_floor(runtime);
        cn_status status =
            mem_admit(runtime, holder->min_slabs, holder->want_slabs, holder->flags, &holder->queue, &holder->account);
        holder->waiting = false;
        if (holder->queue.queued) return false;
        if (status == CN_ERR_BUSY) return full;
        model->served += status == CN_OK;
        return status == CN_OK && mem_test_granted(runtime, holder->account) >= holder->min_slabs &&
               mem_test_granted(runtime, holder->account) <=
                   (holder->want_slabs < txn_floor ? holder->want_slabs : txn_floor);
    }
    uint32_t lane = background ? MEM_LANE_BACKGROUND : MEM_LANE_STATEMENT;
    bool head = runtime->queue_head[lane] == nullptr || runtime->queue_head[lane] == &holder->queue;
    bool newcomer = !holder->queue.queued;
    bool capped = background && runtime->queue_head[MEM_LANE_STATEMENT] != nullptr;
    bool full = runtime->closed_head == 0;
    uint32_t floor = mem_model_floor(runtime), available = mem_model_available(runtime, background);
    uint32_t ceiling = runtime->admit_ceiling - (background ? 0 : MEM_BACKGROUND_MIN_SLABS) - MEM_TXN_SLABS;
    uint64_t releasable = mem_model_releasable(runtime, background);
    uint32_t requested = runtime->shrink_outstanding;
    mem_model_snapshot(model);
    cn_status status =
        mem_admit(runtime, holder->min_slabs, holder->want_slabs, holder->flags, &holder->queue, &holder->account);
    holder->waiting = status == CN_WAIT;
    if (status != CN_WAIT && holder->queue.queued) return false;
    // A failed call cuts no grant and adds no request.
    bool untouched = mem_model_unchanged(model) && runtime->shrink_outstanding <= requested;
    switch (status) {
    case CN_ERR_MEMORY_LIMIT:
        // Count only failures at the head, not those above the ceiling that fail on arrival.
        model->limits += holder->min_slabs <= ceiling;
        // Only when no release could ever serve it.
        return (head || newcomer) && available < holder->min_slabs && releasable < holder->min_slabs && untouched;
    case CN_ERR_BUSY: model->busy++; return full && (head || newcomer) && untouched;
    case CN_WAIT:
        model->waits++;
        // A newcomer finding the table full is refused; a waiting head can still be served some day; a background
        // head behind statements and a waiter behind a head ask nobody.
        if (newcomer && full && holder->min_slabs <= ceiling) return false;
        if (head && releasable < holder->min_slabs) return false;
        if (!head || capped) return mem_model_unchanged(model) && runtime->shrink_outstanding == requested;
        return true;
    case CN_OK: {
        model->served++;
        uint32_t granted = mem_test_granted(runtime, holder->account);
        return head && granted >= holder->min_slabs && granted <= holder->want_slabs && (!capped || granted <= floor);
    }
    default: return false;
    }
}

/* Fills the account table with empty accounts, or empties it again. */
static void mem_model_fillers(struct mem_model *model)
{
    if (model->filler_count != 0) {
        while (model->filler_count != 0) mem_account_close(model->runtime, model->fillers[--model->filler_count]);
        return;
    }
    while (model->filler_count < MEM_MODEL_ACCOUNTS &&
           mem_account_open(model->runtime, 0, 0, &model->fillers[model->filler_count]) == CN_OK)
        model->filler_count++;
    // Leave up to two entries, so admissions fill the table while others wait.
    for (uint32_t spare = mem_test_next(&model->seed) % 3; spare != 0 && model->filler_count != 0; spare--)
        mem_account_close(model->runtime, model->fillers[--model->filler_count]);
}

static void mem_model_close(struct mem_model *model, struct mem_model_holder *holder)
{
    mem_test_put_all(model->runtime, holder->account, holder->held, &holder->held_count);
    mem_account_close(model->runtime, holder->account);
    holder->account = 0;
}

/* The caches take and give slabs, and give back whatever they are asked. */
static bool mem_model_cache(struct mem_model *model, uint32_t action)
{
    mem_runtime *runtime = model->runtime;
    mem_account account = mem_test_next(&model->seed) % 2 ? MEM_ACC_CACHE : MEM_ACC_PLANCACHE;
    if (action == 0 && model->cache_count < MEM_MODEL_HELD) {
        if (mem_slab_get(runtime, account, &model->cache[model->cache_count]) == CN_OK)
            model->cache_owner[model->cache_count++] = account;
    } else if (action == 1 && model->cache_count != 0) {
        model->cache_count--;
        mem_slab_put(runtime, model->cache_owner[model->cache_count], model->cache[model->cache_count]);
    } else if (action == 2) {
        bool waiting = runtime->waiting != 0;
        if (mem_grant_grow(runtime, account, 1) && waiting) return false;
    }
    return true;
}

static bool mem_model_step(struct mem_model *model)
{
    mem_runtime *runtime = model->runtime;
    struct mem_model_holder *holder = &model->holders[mem_test_next(&model->seed) % MEM_MODEL_HOLDERS];
    uint32_t action = mem_test_next(&model->seed) % 12;
    bool fine = true;
    if (holder->waiting && action < 3) {
        mem_admit_cancel(runtime, &holder->queue);
        holder->waiting = false;
    } else if (holder->waiting) {
        fine = mem_model_admit(model, holder);
    } else if (holder->account == 0 && action < 4) {
        uint32_t min_slabs = mem_test_next(&model->seed) % (MEM_MODEL_OPEN_MIN + 1);
        uint32_t want_slabs = min_slabs + mem_test_next(&model->seed) % 6;
        bool waiting = runtime->waiting != 0, full = runtime->closed_head == 0;
        cn_status status = mem_account_open(runtime, min_slabs, want_slabs, &holder->account);
        fine = status == CN_OK ? !waiting
                               : status == CN_ERR_MEMORY_LIMIT || (status == CN_ERR_NO_GRANT && waiting) ||
                                     (status == CN_ERR_BUSY && full);
    } else if (holder->account == 0) {
        bool background = action < 6, txn = action == 11;
        holder->flags = background ? MEM_ADMIT_BACKGROUND : txn ? MEM_ADMIT_TXN : 0;
        uint32_t most = background ? MEM_BACKGROUND_MIN_SLABS : txn ? MEM_TXN_SLABS : MEM_MODEL_STATEMENT_MIN;
        holder->min_slabs = 1 + mem_test_next(&model->seed) % most;
        holder->want_slabs =
            holder->min_slabs + mem_test_next(&model->seed) % (txn ? 1 + most - holder->min_slabs : 20);
        holder->queue = (struct mem_admission){0};
        fine = mem_model_admit(model, holder);
    } else if (holder->held_count != 0 && (action < 3 || mem_grant_shrink_request(runtime, holder->account) != 0)) {
        mem_slab_put(runtime, holder->account, holder->held[--holder->held_count]);
    } else if (action < 7 && holder->held_count < MEM_MODEL_HELD) {
        if (mem_slab_get(runtime, holder->account, &holder->held[holder->held_count]) == CN_OK) holder->held_count++;
    } else if (action == 7) {
        bool waiting = runtime->waiting != 0;
        fine = !(mem_grant_grow(runtime, holder->account, 1 + mem_test_next(&model->seed) % 4) && waiting);
    } else if (action == 8) {
        fine = mem_model_cache(model, mem_test_next(&model->seed) % 3);
    } else if (action == 9) {
        mem_model_fillers(model);
    } else {
        mem_model_close(model, holder);
    }
    while (model->cache_count != 0 && (mem_grant_shrink_request(runtime, MEM_ACC_CACHE) != 0 ||
                                       mem_grant_shrink_request(runtime, MEM_ACC_PLANCACHE) != 0)) {
        model->cache_count--;
        mem_slab_put(runtime, model->cache_owner[model->cache_count], model->cache[model->cache_count]);
    }
    if (!fine || !mem_test_invariants(runtime) ||
        mem_test_free(runtime) < mem_model_floor(runtime) + mem_model_txn_floor(runtime))
        return false;
    if (runtime->waiting == 0 && runtime->shrink_outstanding != 0) return false;
    // A head whose word did not move must not be servable without asking anyone: that is a lost wake-up.
    for (uint32_t lane = 0; lane < MEM_LANES; lane++) {
        struct mem_admission *head = runtime->queue_head[lane];
        if (head == nullptr || atomic_load_explicit(head->word, memory_order_relaxed) != head->value) continue;
        const struct mem_model_holder *waiter = (const struct mem_model_holder *)head;
        if (mem_model_available(runtime, lane == MEM_LANE_BACKGROUND) >= waiter->min_slabs) return false;
    }
    return true;
}

/* Too large for a worker-sized stack frame; tests run one at a time. */
static struct mem_model mem_model_state;

static void mem_model_run(uint64_t seed, uint32_t extra_slabs, int *failed)
{
    struct mem_model *model = &mem_model_state;
    uint32_t served = model->served, waits = model->waits, limits = model->limits, busy = model->busy;
    memset(model, 0, sizeof(*model));
    model->served = served;
    model->waits = waits;
    model->limits = limits;
    model->busy = busy;
    model->runtime = mem_test_runtime(extra_slabs);
    model->seed = seed;
    CN_CHECK(model->runtime != nullptr && model->runtime->account_count <= MEM_MODEL_ACCOUNTS);
    for (uint32_t step = 0; step < MEM_MODEL_STEPS; step++) CN_CHECK(mem_model_step(model));
    // Emptying the table and closing every holder serves every waiter in turn.
    if (model->filler_count != 0) mem_model_fillers(model);
    for (uint32_t round = 0; round < 3 * MEM_MODEL_HOLDERS; round++) {
        for (uint32_t i = 0; i < MEM_MODEL_HOLDERS; i++) {
            struct mem_model_holder *holder = &model->holders[i];
            if (holder->waiting) CN_CHECK(mem_model_admit(model, holder));
            if (!holder->waiting && holder->account != 0) mem_model_close(model, holder);
        }
    }
    while (model->cache_count != 0) CN_CHECK(mem_model_cache(model, 1));
    for (uint32_t i = 0; i < MEM_MODEL_HOLDERS; i++) CN_CHECK(!model->holders[i].waiting);
    CN_CHECK(model->runtime->shrink_outstanding == 0 && mem_test_invariants(model->runtime));
    mem_runtime_deinit(model->runtime);
}

CN_TEST(u_mem_model)
{
    for (uint64_t seed = 1; seed <= MEM_MODEL_SEEDS && *failed == 0; seed++)
        mem_model_run(seed * 0x9E3779B97F4A7C15ull + seed, (uint32_t)(seed % 6) * 12, failed);
    // Every outcome is reached, so each rule above was checked.
    const struct mem_model *model = &mem_model_state;
    CN_CHECK(model->served != 0 && model->waits != 0 && model->limits != 0 && model->busy != 0);
}
