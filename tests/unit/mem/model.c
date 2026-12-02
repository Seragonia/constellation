/* A random model over admit, cancel, get, put, grow, open, close and cache traffic, checking after every step: FIFO
 * per lane, the lane rules, grant bounds, no request with an empty queue and no lost wake-up. */
#include "mem_test.h"

enum { MEM_MODEL_HOLDERS = 10, MEM_MODEL_HELD = 64, MEM_MODEL_STEPS = 50000, MEM_MODEL_SEEDS = 4 };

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
};

static uint32_t mem_model_floor(const mem_runtime *runtime)
{
    return runtime->background_granted >= MEM_BACKGROUND_MIN_SLABS
               ? 0
               : MEM_BACKGROUND_MIN_SLABS - runtime->background_granted;
}

/* What a lane's head could take now without asking anyone. */
static uint32_t mem_model_available(const mem_runtime *runtime, bool background)
{
    uint32_t free = mem_test_free(runtime), floor = mem_model_floor(runtime);
    if (!background) return free > floor ? free - floor : 0;
    if (runtime->queue_head[MEM_LANE_STATEMENT] != nullptr) return free < floor ? free : floor;
    return free;
}

/* A call for a holder that waits or starts an admission. False when the result breaks a rule. */
static bool mem_model_admit(struct mem_model *model, struct mem_model_holder *holder)
{
    mem_runtime *runtime = model->runtime;
    bool background = holder->flags != 0;
    uint32_t lane = background ? MEM_LANE_BACKGROUND : MEM_LANE_STATEMENT;
    bool may_serve = runtime->queue_head[lane] == nullptr || runtime->queue_head[lane] == &holder->queue;
    bool capped = background && runtime->queue_head[MEM_LANE_STATEMENT] != nullptr;
    uint32_t floor = mem_model_floor(runtime);
    cn_status status =
        mem_admit(runtime, holder->min_slabs, holder->want_slabs, holder->flags, &holder->queue, &holder->account);
    holder->waiting = status == CN_WAIT;
    if (status != CN_WAIT && holder->queue.queued) return false;
    if (status != CN_OK) return status == CN_WAIT || status == CN_ERR_MEMORY_LIMIT;
    uint32_t granted = mem_test_granted(runtime, holder->account);
    return may_serve && granted >= holder->min_slabs && granted <= holder->want_slabs && (!capped || granted <= floor);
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
    if (holder->waiting && action == 0) {
        mem_admit_cancel(runtime, &holder->queue);
        holder->waiting = false;
    } else if (holder->waiting) {
        fine = mem_model_admit(model, holder);
    } else if (holder->account == 0 && action < 2) {
        uint32_t min_slabs = mem_test_next(&model->seed) % 3;
        uint32_t want_slabs = min_slabs + mem_test_next(&model->seed) % 6;
        bool waiting = runtime->waiting != 0;
        cn_status status = mem_account_open(runtime, min_slabs, want_slabs, &holder->account);
        fine = status == CN_OK ? !waiting : status == CN_ERR_MEMORY_LIMIT || (status == CN_ERR_NO_GRANT && waiting);
    } else if (holder->account == 0) {
        bool background = action < 5;
        holder->flags = background ? MEM_ADMIT_BACKGROUND : 0;
        holder->min_slabs = 1 + mem_test_next(&model->seed) % (background ? MEM_BACKGROUND_MIN_SLABS : 13);
        holder->want_slabs = holder->min_slabs + mem_test_next(&model->seed) % 20;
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
    } else {
        mem_model_close(model, holder);
    }
    while (model->cache_count != 0 && (mem_grant_shrink_request(runtime, MEM_ACC_CACHE) != 0 ||
                                       mem_grant_shrink_request(runtime, MEM_ACC_PLANCACHE) != 0)) {
        model->cache_count--;
        mem_slab_put(runtime, model->cache_owner[model->cache_count], model->cache[model->cache_count]);
    }
    if (!fine || !mem_test_invariants(runtime) || mem_test_free(runtime) < mem_model_floor(runtime)) return false;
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
    memset(model, 0, sizeof(*model));
    model->runtime = mem_test_runtime(extra_slabs);
    model->seed = seed;
    CN_CHECK(model->runtime != nullptr);
    for (uint32_t step = 0; step < MEM_MODEL_STEPS; step++) CN_CHECK(mem_model_step(model));
    // Closing every holder serves every waiter in turn.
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
        mem_model_run(seed * 0x9E3779B97F4A7C15ull, (uint32_t)(seed % 4) * 15, failed);
}
