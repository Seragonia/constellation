#include "api_internal.h"

static uint64_t api_state_gen(uint64_t state)
{
    return state >> 24;
}

static uint64_t api_handle_gen(uint64_t handle)
{
    return handle >> 24;
}

struct api_slot *api_slot_at(struct api_runtime *runtime, uint32_t slot)
{
    return &runtime->pages[slot / API_SLOTS_PER_PAGE][slot % API_SLOTS_PER_PAGE];
}

static uint32_t api_connections_max(uint32_t arena_slabs)
{
    uint32_t mib = arena_slabs / (1u << 20 >> 16);
    return mib < 4 ? 4 : mib > 1024 ? 1024 : mib;
}

static uint32_t api_slots_for(uint32_t arena_slabs, uint32_t statements_max)
{
    uint64_t slots = api_connections_max(arena_slabs) + (uint64_t)statements_max * (3 + 3 * CN_CREDIT_BATCHES_MAX) + 64;
    return slots > API_SLOTS_MAX ? API_SLOTS_MAX : (uint32_t)slots;
}

enum : uint32_t { API_DBS_MAX = 64, API_OBJECT_STRIDE = 512 };
static_assert(sizeof(struct api_db) <= API_OBJECT_STRIDE && sizeof(struct api_conn) <= API_OBJECT_STRIDE);

static uint64_t api_pool_bytes(uint32_t count)
{
    uint32_t per_slab = MEM_SLAB_BYTES / API_OBJECT_STRIDE;
    return (uint64_t)((count + per_slab - 1) / per_slab) * MEM_SLAB_BYTES;
}

uint64_t api_table_bytes(uint32_t arena_slabs, uint32_t statements_max)
{
    uint32_t slots = api_slots_for(arena_slabs, statements_max);
    uint64_t pages = (slots + API_SLOTS_PER_PAGE - 1) / API_SLOTS_PER_PAGE;
    return pages * MEM_SLAB_BYTES + api_pool_bytes(API_DBS_MAX) + api_pool_bytes(api_connections_max(arena_slabs));
}

static void api_free_push(struct api_runtime *runtime, uint32_t slot)
{
    api_slot_at(runtime, slot)->next_free = UINT32_MAX;
    if (runtime->free_tail == UINT32_MAX)
        runtime->free_head = slot;
    else
        api_slot_at(runtime, runtime->free_tail)->next_free = slot;
    runtime->free_tail = slot;
}

cn_status api_table_init(struct api_runtime *runtime, uint64_t gen_floor)
{
    struct mem_stats stats;
    mem_stats_read(runtime->mem, &stats);
    uint32_t arena_slabs = (uint32_t)(stats.arena_bytes / MEM_SLAB_BYTES);
    runtime->slot_count = api_slots_for(arena_slabs, mem_statements_max(runtime->mem));
    runtime->page_count = (runtime->slot_count + API_SLOTS_PER_PAGE - 1) / API_SLOTS_PER_PAGE;
    runtime->free_head = runtime->free_tail = UINT32_MAX;
    runtime->gen_max = gen_floor;
    for (uint32_t page = 0; page < runtime->page_count; page++) {
        mem_slab slab;
        cn_status status = mem_slab_get(runtime->mem, MEM_ACC_FIXED, &slab);
        if (status != CN_OK) {
            runtime->page_count = page;
            api_table_deinit(runtime);
            return status;
        }
        runtime->pages[page] = slab.ptr;
    }
    for (uint32_t slot = 0; slot < runtime->slot_count; slot++) {
        struct api_slot *entry = api_slot_at(runtime, slot);
        *entry = (struct api_slot){.parent = UINT32_MAX};
        atomic_init(&entry->state, gen_floor << 24);
        api_free_push(runtime, slot);
    }
    cn_status status = mem_pool_init(runtime->mem, MEM_ACC_FIXED, API_OBJECT_STRIDE, API_DBS_MAX, &runtime->dbs);
    if (status == CN_OK) {
        status = mem_pool_init(runtime->mem, MEM_ACC_FIXED, API_OBJECT_STRIDE, api_connections_max(arena_slabs),
                               &runtime->conns);
        if (status != CN_OK) mem_pool_deinit(&runtime->dbs);
    }
    if (status != CN_OK) api_table_deinit(runtime);
    return status;
}

void api_table_deinit(struct api_runtime *runtime)
{
    for (uint32_t page = 0; page < runtime->page_count; page++)
        mem_slab_put(runtime->mem, MEM_ACC_FIXED, (mem_slab){runtime->pages[page]});
    runtime->page_count = 0;
}

cn_status api_slot_reserve(struct api_runtime *runtime, uint32_t *slot)
{
    os_mutex_lock(&runtime->lock);
    *slot = runtime->free_head;
    if (*slot != UINT32_MAX) {
        runtime->free_head = api_slot_at(runtime, *slot)->next_free;
        if (runtime->free_head == UINT32_MAX) runtime->free_tail = UINT32_MAX;
    }
    os_mutex_unlock(&runtime->lock);
    return *slot == UINT32_MAX ? CN_ERR_BUSY : CN_OK;
}

void api_slot_unreserve(struct api_runtime *runtime, uint32_t slot)
{
    os_mutex_lock(&runtime->lock);
    api_free_push(runtime, slot);
    os_mutex_unlock(&runtime->lock);
}

cn_status api_handle_publish(struct api_runtime *runtime, uint32_t slot, uint8_t kind, void *object, uint32_t parent,
                             uint64_t *out)
{
    *out = 0;
    os_mutex_lock(&runtime->lock);
    if (parent != UINT32_MAX) {
        struct api_slot *root = api_slot_at(runtime, parent);
        while (root->parent != UINT32_MAX) root = api_slot_at(runtime, root->parent);
        if (atomic_load_explicit(&root->state, memory_order_acquire) & API_CLOSING) {
            api_free_push(runtime, slot);
            os_mutex_unlock(&runtime->lock);
            return CN_ERR_HANDLE_CLOSED;
        }
    }
    struct api_slot *entry = api_slot_at(runtime, slot);
    uint64_t gen = api_state_gen(atomic_load_explicit(&entry->state, memory_order_relaxed)) + 1;
    if (gen > runtime->gen_max) runtime->gen_max = gen;
    if (parent != UINT32_MAX)
        atomic_fetch_add_explicit(&api_slot_at(runtime, parent)->state, API_REF, memory_order_relaxed);
    entry->object = object;
    entry->kind = kind;
    entry->parent = parent;
    atomic_store_explicit(&entry->state, gen << 24 | API_REF, memory_order_release);
    *out = API_HANDLE(slot, kind, gen);
    os_mutex_unlock(&runtime->lock);
    return CN_OK;
}

cn_status api_handle_new(struct api_runtime *runtime, uint8_t kind, void *object, uint32_t parent, uint64_t *out)
{
    uint32_t slot = UINT32_MAX;
    *out = 0;
    CN_TRY(api_slot_reserve(runtime, &slot));
    return api_handle_publish(runtime, slot, kind, object, parent, out);
}

cn_status api_acquire(struct api_runtime *runtime, uint64_t handle, uint8_t kind, void **object)
{
    *object = nullptr;
    uint32_t slot = api_slot_of(handle);
    if (slot >= runtime->slot_count || (handle >> API_SLOT_BITS & 15) != kind) return CN_ERR_HANDLE_CLOSED;
    struct api_slot *entry = api_slot_at(runtime, slot);
    uint64_t state = atomic_load_explicit(&entry->state, memory_order_acquire);
    do {
        if (api_state_gen(state) != api_handle_gen(handle) || (state & API_CLOSING) || (state & API_REFS) == 0)
            return CN_ERR_HANDLE_CLOSED;
        // Release: a closer that sees this reference also sees the sweep that took it (api_results_park).
    } while (!atomic_compare_exchange_weak_explicit(&entry->state, &state, state + API_REF, memory_order_acq_rel,
                                                    memory_order_acquire));
    // The kind is part of the handle value, so a matching generation also matches the kind.
    *object = entry->object;
    return CN_OK;
}

void *api_acquire_from(struct api_runtime *runtime, uint8_t kind, uint32_t *slot)
{
    for (; *slot < runtime->slot_count; ++*slot) {
        os_mutex_lock(&runtime->lock);
        const struct api_slot *entry = api_slot_at(runtime, *slot);
        const uint64_t state = atomic_load_explicit(&entry->state, memory_order_acquire);
        const bool live = (state & API_REFS) != 0 && !(state & API_CLOSING) && entry->kind == kind;
        os_mutex_unlock(&runtime->lock);
        void *object = nullptr;
        if (live && api_acquire(runtime, API_HANDLE(*slot, kind, api_state_gen(state)), kind, &object) == CN_OK)
            return object;
    }
    return nullptr;
}

static void api_destroy(struct api_runtime *runtime, uint8_t kind, void *object)
{
    switch (kind) {
    case CN_KIND_DB: api_db_destroy(runtime, object); break;
    case CN_KIND_CONN: api_conn_destroy(runtime, object); break;
    case CN_KIND_STMT: api_stmt_destroy(runtime, object); break;
    case CN_KIND_STMT_BUILDER: api_builder_destroy(runtime, object); break;
    case CN_KIND_RESULT: api_result_destroy(runtime, object); break;
    case CN_KIND_BATCH: api_batch_destroy(runtime, object); break;
    case CN_KIND_LOB: api_lob_destroy(runtime, object); break;
    case CN_KIND_VALUE_READER: api_reader_destroy(object); break;
    case CN_KIND_VALUE_WRITER: break; // its builders went at close; the object lives in its statement's chunk
    default: CN_ASSERT(false);
    }
}

void api_release(struct api_runtime *runtime, uint32_t slot)
{
    while (slot != UINT32_MAX) {
        struct api_slot *entry = api_slot_at(runtime, slot);
        uint64_t before = atomic_fetch_sub_explicit(&entry->state, API_REF, memory_order_acq_rel);
        CN_ASSERT((before & API_REFS) != 0);
        if ((before & API_REFS) != API_REF) return;
        // Last reference: nobody else can reach the object. Frees it, then the slot, then lets go of the parent.
        uint32_t parent = entry->parent;
        api_destroy(runtime, entry->kind, entry->object);
        uint64_t gen = api_state_gen(before);
        os_mutex_lock(&runtime->lock);
        atomic_store_explicit(&entry->state, gen << 24, memory_order_release);
        entry->object = nullptr;
        if (gen < API_GEN_MAX) api_free_push(runtime, slot); // a slot at the last generation is retired
        os_mutex_unlock(&runtime->lock);
        slot = parent;
    }
}

static void close_children(struct api_runtime *runtime, uint32_t database);

cn_status api_handle_close(uint64_t handle, uint8_t kind, void (*on_close)(struct api_runtime *runtime, void *object))
{
    struct api_runtime *runtime = nullptr;
    cn_status entered = api_enter(&runtime);
    if (entered == CN_ERR_HANDLE_CLOSED && (handle >> API_SLOT_BITS & 15) == kind && api_handle_gen(handle) != 0 &&
        api_handle_gen(handle) <= api_gen_floor)
        return CN_OK;
    CN_TRY(entered);
    void *object = nullptr;
    cn_status status = api_acquire(runtime, handle, kind, &object);
    if (status != CN_OK) {
        // Closing again, or closing a handle this table issued and already freed, is the idempotent success.
        uint32_t slot = api_slot_of(handle);
        if (slot < runtime->slot_count && (handle >> API_SLOT_BITS & 15) == kind && api_handle_gen(handle) != 0) {
            uint64_t state = atomic_load_explicit(&api_slot_at(runtime, slot)->state, memory_order_acquire);
            if (api_handle_gen(handle) < api_state_gen(state) ||
                (api_handle_gen(handle) == api_state_gen(state) && ((state & API_CLOSING) || !(state & API_REFS))))
                status = CN_OK;
        }
        api_leave();
        return status;
    }
    struct api_slot *entry = api_slot_at(runtime, api_slot_of(handle));
    uint64_t prior = atomic_fetch_or_explicit(&entry->state, API_CLOSING, memory_order_acq_rel);
    if (!(prior & API_CLOSING)) {
        if (kind == CN_KIND_DB) close_children(runtime, api_slot_of(handle));
        if (on_close != nullptr) on_close(runtime, object);
        api_release(runtime, api_slot_of(handle));
    }
    api_release(runtime, api_slot_of(handle));
    api_leave();
    return CN_OK;
}

static void close_handle(uint8_t kind, uint64_t handle)
{
    switch (kind) {
    case CN_KIND_LOB: (void)cn_lob_close((cn_lob){handle}); break;
    case CN_KIND_VALUE_READER: (void)cn_value_reader_close((cn_value_reader){handle}); break;
    case CN_KIND_VALUE_WRITER: (void)cn_value_writer_close((cn_value_writer){handle}); break;
    case CN_KIND_BATCH: (void)cn_batch_release((cn_batch){handle}); break;
    case CN_KIND_RESULT: (void)cn_result_close((cn_result){handle}); break;
    case CN_KIND_STMT_BUILDER: (void)cn_stmt_builder_abort((cn_stmt_builder){handle}); break;
    case CN_KIND_STMT: (void)cn_stmt_close((cn_stmt){handle}); break;
    case CN_KIND_CONN: (void)cn_disconnect((cn_conn){handle}); break;
    default: (void)cn_close((cn_db){handle}); break;
    }
}

static void close_children(struct api_runtime *runtime, uint32_t database)
{
    // Publication shares this lock. A child either appears here or sees its root closing.
    os_mutex_lock(&runtime->lock);
    for (uint32_t slot = 0; slot < runtime->slot_count; slot++) {
        const struct api_slot *entry = api_slot_at(runtime, slot);
        uint64_t state = atomic_load_explicit(&entry->state, memory_order_acquire);
        if (!(state & API_REFS) || (state & API_CLOSING) || entry->parent == UINT32_MAX) continue;
        uint32_t root = entry->parent;
        while (api_slot_at(runtime, root)->parent != UINT32_MAX) root = api_slot_at(runtime, root)->parent;
        if (root != database) continue;
        uint8_t kind = entry->kind;
        uint64_t handle = API_HANDLE(slot, kind, api_state_gen(state));
        os_mutex_unlock(&runtime->lock);
        close_handle(kind, handle);
        os_mutex_lock(&runtime->lock);
    }
    os_mutex_unlock(&runtime->lock);
}

void api_test_close_all(void)
{
    struct api_runtime *runtime;
    if (api_enter(&runtime) != CN_OK) return;
    uint32_t count = runtime->slot_count;
    api_leave();
    for (uint32_t slot = 0; slot < count; slot++) {
        if (api_enter(&runtime) != CN_OK) return;
        const struct api_slot *entry = api_slot_at(runtime, slot);
        uint64_t state = atomic_load(&entry->state);
        bool db = (state & API_REFS) && !(state & API_CLOSING) && entry->kind == CN_KIND_DB;
        api_leave();
        if (db) (void)cn_close((cn_db){API_HANDLE(slot, CN_KIND_DB, api_state_gen(state))});
    }
}
