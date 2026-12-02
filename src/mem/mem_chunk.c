/* Bump-pointer chunks over an account's slabs, the third-party allocation hooks, and fixed-size object pools. */
#include "mem_internal.h"

struct mem_chunk_header {
    mem_runtime *runtime;
    uint8_t *next;
};
static_assert(sizeof(struct mem_chunk_header) <= MEM_CHUNK_HEADER_BYTES);

enum : uint32_t {
    MEM_REDZONE_BYTES = MEM_ASAN ? 16 : 0,
    MEM_POOL_HEADER_BYTES = 16,
    MEM_POOL_ALIGN = 16,
    MEM_TP_ALIGN = 16,
};

static cn_status mem_chunk_slab(mem_runtime *runtime, mem_account account, uint8_t **out)
{
    mem_slab slab;
    CN_TRY(mem_slab_take(runtime, account, MEM_SLAB_OWNED, &slab));
    *out = slab.ptr;
    *(struct mem_chunk_header *)slab.ptr = (struct mem_chunk_header){.runtime = runtime};
    mem_poison((uint8_t *)slab.ptr + MEM_CHUNK_HEADER_BYTES, MEM_CHUNK_ALLOC_MAX);
    return CN_OK;
}

cn_status mem_chunk_init(mem_runtime *runtime, mem_account account, mem_chunk *chunk)
{
    *chunk = (mem_chunk){.account = account};
    uint8_t *first = nullptr;
    CN_TRY(mem_chunk_slab(runtime, account, &first));
    chunk->first = first;
    chunk->current = first;
    chunk->offset = MEM_CHUNK_HEADER_BYTES;
    return CN_OK;
}

cn_status mem_chunk_alloc(mem_chunk *chunk, uint32_t size, uint32_t align, void **out)
{
    *out = nullptr;
    if (size > MEM_CHUNK_ALLOC_MAX || align == 0 || align > MEM_CHUNK_HEADER_BYTES || (align & (align - 1)) != 0)
        return CN_ERR_ARGUMENT;
    CN_ASSERT(chunk->current != nullptr);
    uint32_t start = (chunk->offset + align - 1) & ~(align - 1);
    if (start + size > MEM_SLAB_BYTES) {
        struct mem_chunk_header *current = chunk->current;
        uint8_t *next = nullptr;
        CN_TRY(mem_chunk_slab(current->runtime, chunk->account, &next));
        current->next = next;
        chunk->current = next;
        start = MEM_CHUNK_HEADER_BYTES;
    }
    uint8_t *ptr = (uint8_t *)chunk->current + start;
    mem_unpoison(ptr, size);
    chunk->offset = start + size + MEM_REDZONE_BYTES;
    *out = ptr;
    return CN_OK;
}

void mem_chunk_reset(mem_chunk *chunk)
{
    struct mem_chunk_header *first = chunk->first;
    if (first == nullptr) return;
    uint8_t *next = first->next;
    while (next != nullptr) {
        uint8_t *after = ((struct mem_chunk_header *)next)->next;
        mem_slab_give(first->runtime, chunk->account, next, MEM_SLAB_OWNED);
        next = after;
    }
    first->next = nullptr;
    chunk->current = first;
    chunk->offset = MEM_CHUNK_HEADER_BYTES;
    mem_poison((uint8_t *)first + MEM_CHUNK_HEADER_BYTES, MEM_CHUNK_ALLOC_MAX);
}

void mem_chunk_deinit(mem_chunk *chunk)
{
    struct mem_chunk_header *first = chunk->first;
    if (first == nullptr) return;
    mem_chunk_reset(chunk);
    mem_slab_give(first->runtime, chunk->account, first, MEM_SLAB_OWNED);
    *chunk = (mem_chunk){0};
}

void *mem_tp_alloc(void *opaque_chunk, uint32_t items, uint32_t size)
{
    uint32_t bytes = 0;
    void *ptr = nullptr;
    if (ckd_mul(&bytes, items, size) || mem_chunk_alloc(opaque_chunk, bytes, MEM_TP_ALIGN, &ptr) != CN_OK)
        return nullptr;
    return ptr;
}

// Chunk memory lives until the statement resets the chunk.
void mem_tp_free(void *opaque_chunk, void *ptr)
{
    (void)opaque_chunk;
    (void)ptr;
}

cn_status mem_pool_init(mem_runtime *runtime, mem_account account, uint32_t object_size, uint32_t count, mem_pool *pool)
{
    *pool = (mem_pool){.runtime = runtime, .count = count, .account = account};
    if (object_size == 0 || object_size > MEM_SLAB_BYTES - MEM_POOL_HEADER_BYTES) return CN_ERR_ARGUMENT;
    uint32_t stride = (object_size + MEM_POOL_ALIGN - 1) & ~(MEM_POOL_ALIGN - 1);
    uint32_t per_slab = (MEM_SLAB_BYTES - MEM_POOL_HEADER_BYTES) / stride;
    pool->object_size = stride;
    // Objects are threaded in address order, so the first gets come from the lowest slab.
    void **tail = &pool->free_objects;
    for (uint32_t remaining = count; remaining != 0;) {
        mem_slab slab;
        cn_status status = mem_slab_take(runtime, account, MEM_SLAB_POOL, &slab);
        if (status != CN_OK) {
            *tail = nullptr;
            mem_pool_deinit(pool);
            return status;
        }
        *(void **)slab.ptr = pool->slabs;
        pool->slabs = slab.ptr;
        uint32_t n = remaining < per_slab ? remaining : per_slab;
        uint8_t *object = (uint8_t *)slab.ptr + MEM_POOL_HEADER_BYTES;
        for (uint32_t i = 0; i < n; i++, object += stride) {
            *tail = object;
            tail = (void **)object;
            mem_poison(object + sizeof(void *), stride - sizeof(void *));
        }
        remaining -= n;
    }
    *tail = nullptr;
    return CN_OK;
}

void *mem_pool_get(mem_pool *pool)
{
    void *object = pool->free_objects;
    if (object == nullptr) return nullptr;
    pool->free_objects = *(void **)object;
    mem_unpoison(object, pool->object_size);
    return object;
}

void mem_pool_put(mem_pool *pool, void *object)
{
    CN_ASSERT(object != nullptr);
    *(void **)object = pool->free_objects;
    pool->free_objects = object;
    mem_poison((uint8_t *)object + sizeof(void *), pool->object_size - sizeof(void *));
}

void mem_pool_deinit(mem_pool *pool)
{
    void *slab = pool->slabs;
    while (slab != nullptr) {
        void *next = *(void **)slab;
        mem_slab_give(pool->runtime, pool->account, slab, MEM_SLAB_POOL);
        slab = next;
    }
    *pool = (mem_pool){0};
}
