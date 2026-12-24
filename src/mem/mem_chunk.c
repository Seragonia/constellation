/* Bump-pointer chunks over the slabs of an account, the third-party allocation hooks, and fixed-size object pools. */
#include "mem_internal.h"

struct mem_chunk_header {
    mem_runtime *runtime;
    uint8_t *next;
};
static_assert(sizeof(struct mem_chunk_header) <= MEM_CHUNK_HEADER_BYTES);

enum : uint32_t {
    /* Left after every chunk allocation in every build, and poisoned under ASan, so that both builds use the same
     * slabs. */
    MEM_CHUNK_GAP_BYTES = 16,
    /* Every allocation starts on an ASan granule, so unpoisoning it never opens the gap before it. Every build rounds,
     * so both builds still use the same slabs. */
    MEM_CHUNK_START_ALIGN = 8,
    MEM_POOL_HEADER_BYTES = 16,
    MEM_POOL_ALIGN = 16,
    MEM_TP_ALIGN = 16,
};

// Headers and free objects stay poisoned; each access opens only the bytes it touches.
static struct mem_chunk_header mem_chunk_header_read(const void *slab)
{
    mem_unpoison(slab, sizeof(struct mem_chunk_header));
    struct mem_chunk_header header = *(const struct mem_chunk_header *)slab;
    mem_poison(slab, MEM_CHUNK_HEADER_BYTES);
    return header;
}

static void mem_chunk_header_write(void *slab, struct mem_chunk_header header)
{
    mem_unpoison(slab, sizeof(struct mem_chunk_header));
    *(struct mem_chunk_header *)slab = header;
    mem_poison(slab, MEM_CHUNK_HEADER_BYTES);
}

static cn_status mem_chunk_slab(mem_runtime *runtime, mem_account account, uint8_t **out)
{
    mem_slab slab;
    CN_TRY(mem_slab_take(runtime, account, MEM_SLAB_OWNED, &slab));
    mem_poison(slab.ptr, MEM_SLAB_BYTES);
    mem_chunk_header_write(slab.ptr, (struct mem_chunk_header){.runtime = runtime});
    *out = slab.ptr;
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
    if (mem_test_fail()) return CN_ERR_NO_GRANT;
    if (size > MEM_CHUNK_ALLOC_MAX || align == 0 || align > MEM_CHUNK_ALIGN_MAX || (align & (align - 1)) != 0)
        return CN_ERR_ARGUMENT;
    CN_ASSERT(chunk->current != nullptr);
    if (align < MEM_CHUNK_START_ALIGN) align = MEM_CHUNK_START_ALIGN;
    uint32_t start = (chunk->offset + align - 1) & ~(align - 1);
    // Even a zero-size allocation needs a byte of this slab, so its address never names the next slab.
    if (start + (size == 0 ? 1 : size) > MEM_SLAB_BYTES) {
        struct mem_chunk_header current = mem_chunk_header_read(chunk->current);
        uint8_t *next = nullptr;
        CN_TRY(mem_chunk_slab(current.runtime, chunk->account, &next));
        current.next = next;
        mem_chunk_header_write(chunk->current, current);
        chunk->current = next;
        start = MEM_CHUNK_HEADER_BYTES;
    }
    uint8_t *ptr = (uint8_t *)chunk->current + start;
    mem_unpoison(ptr, size);
    chunk->offset = start + size + MEM_CHUNK_GAP_BYTES;
    *out = ptr;
    return CN_OK;
}

void mem_chunk_reset(mem_chunk *chunk)
{
    if (chunk->first == nullptr) return;
    struct mem_chunk_header first = mem_chunk_header_read(chunk->first);
    for (uint8_t *slab = first.next; slab != nullptr;) {
        uint8_t *next = mem_chunk_header_read(slab).next;
        mem_slab_give(first.runtime, chunk->account, slab, MEM_SLAB_OWNED);
        slab = next;
    }
    mem_chunk_header_write(chunk->first, (struct mem_chunk_header){.runtime = first.runtime});
    chunk->current = chunk->first;
    chunk->offset = MEM_CHUNK_HEADER_BYTES;
    mem_poison((uint8_t *)chunk->first + MEM_CHUNK_HEADER_BYTES, MEM_CHUNK_ALLOC_MAX);
}

void mem_chunk_deinit(mem_chunk *chunk)
{
    if (chunk->first == nullptr) return;
    mem_runtime *runtime = mem_chunk_header_read(chunk->first).runtime;
    mem_chunk_reset(chunk);
    mem_slab_give(runtime, chunk->account, chunk->first, MEM_SLAB_OWNED);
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

static void *mem_link_read(void *object)
{
    mem_unpoison(object, sizeof(void *));
    return *(void **)object;
}

/* Writes the free-list link into a free object and poisons all of it. */
static void mem_pool_push(mem_pool *pool, void *object)
{
    mem_unpoison(object, sizeof(void *));
    *(void **)object = pool->free_objects;
    pool->free_objects = object;
    mem_poison(object, pool->stride);
}

static uint32_t mem_pool_stride(uint32_t object_size)
{
    return (object_size + MEM_POOL_ALIGN - 1) & ~(MEM_POOL_ALIGN - 1);
}

uint32_t mem_pool_slabs(uint32_t object_size, uint32_t count)
{
    if (object_size == 0 || object_size > MEM_SLAB_BYTES - MEM_POOL_HEADER_BYTES) return 0;
    uint32_t per_slab = (MEM_SLAB_BYTES - MEM_POOL_HEADER_BYTES) / mem_pool_stride(object_size);
    return count / per_slab + (count % per_slab != 0);
}

cn_status mem_pool_init(mem_runtime *runtime, mem_account account, uint32_t object_size, uint32_t count, mem_pool *pool)
{
    *pool = (mem_pool){.runtime = runtime, .account = account};
    if (object_size == 0 || object_size > MEM_SLAB_BYTES - MEM_POOL_HEADER_BYTES) return CN_ERR_ARGUMENT;
    uint32_t stride = mem_pool_stride(object_size);
    uint32_t per_slab = (MEM_SLAB_BYTES - MEM_POOL_HEADER_BYTES) / stride;
    pool->object_size = object_size;
    pool->stride = stride;
    for (uint32_t remaining = count; remaining != 0;) {
        mem_slab slab;
        cn_status status = mem_slab_take(runtime, account, MEM_SLAB_POOL, &slab);
        if (status != CN_OK) {
            mem_pool_deinit(pool);
            return status;
        }
        *(void **)slab.ptr = pool->slabs;
        pool->slabs = slab.ptr;
        mem_poison(slab.ptr, MEM_SLAB_BYTES);
        uint32_t n = remaining < per_slab ? remaining : per_slab;
        // Pushed from the end, so that gets run through each slab in address order.
        for (uint32_t i = n; i > 0; i--)
            mem_pool_push(pool, (uint8_t *)slab.ptr + MEM_POOL_HEADER_BYTES + (uint64_t)(i - 1) * stride);
        remaining -= n;
    }
    return CN_OK;
}

void *mem_pool_get(mem_pool *pool)
{
    /* The admission of a host handle can fail. The worker pools include reserved task slots. */
#ifdef MEM_TEST_FAULTS
    if (os_thread_slot() == OS_THREAD_HOST && mem_test_fail()) return nullptr;
#endif
    void *object = pool->free_objects;
    if (object == nullptr) return nullptr;
    pool->free_objects = mem_link_read(object);
    mem_unpoison(object, pool->object_size);
    mem_poison((uint8_t *)object + pool->object_size, pool->stride - pool->object_size);
    return object;
}

void mem_pool_put(mem_pool *pool, void *object)
{
    CN_ASSERT(object != nullptr);
    mem_pool_push(pool, object);
}

void mem_pool_deinit(mem_pool *pool)
{
    for (void *slab = pool->slabs; slab != nullptr;) {
        void *next = mem_link_read(slab);
        mem_slab_give(pool->runtime, pool->account, slab, MEM_SLAB_POOL);
        slab = next;
    }
    *pool = (mem_pool){0};
}
