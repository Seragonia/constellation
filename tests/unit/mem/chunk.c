/* Chunks, the third-party hooks and object pools. */
#include "mem_test.h"

CN_TEST(u_mem_chunk)
{
    mem_runtime *runtime = mem_test_runtime(8);
    CN_CHECK(runtime != nullptr);
    mem_account account = 0;
    CN_CHECK(mem_account_open(runtime, 3, 3, &account) == CN_OK);
    mem_chunk chunk;
    CN_CHECK(mem_chunk_init(runtime, account, &chunk) == CN_OK && mem_test_used(runtime, account) == 1);

    void *ptr = nullptr;
    CN_CHECK(mem_chunk_alloc(&chunk, MEM_CHUNK_ALLOC_MAX + 1, 8, &ptr) == CN_ERR_ARGUMENT && ptr == nullptr);
    CN_CHECK(mem_chunk_alloc(&chunk, 8, 3, &ptr) == CN_ERR_ARGUMENT);
    CN_CHECK(mem_chunk_alloc(&chunk, 8, 128, &ptr) == CN_ERR_ARGUMENT);
    uint8_t *previous = nullptr;
    for (uint32_t i = 0; i < 100; i++) {
        uint32_t align = 1u << (i % 7);
        CN_CHECK(mem_chunk_alloc(&chunk, 1 + i * 7, align, &ptr) == CN_OK);
        CN_CHECK((uintptr_t)ptr % align == 0 && (uint8_t *)ptr > previous);
        memset(ptr, 0xA5, 1 + i * 7);
        previous = ptr;
    }
    CN_CHECK(mem_test_used(runtime, account) == 1);
    // An allocation of the largest size takes a slab of its own, after the slab's header.
    CN_CHECK(mem_chunk_alloc(&chunk, MEM_CHUNK_ALLOC_MAX, 64, &ptr) == CN_OK);
    CN_CHECK((uintptr_t)ptr % MEM_SLAB_BYTES == MEM_SLAB_BYTES - MEM_CHUNK_ALLOC_MAX);
    memset(ptr, 0x5A, MEM_CHUNK_ALLOC_MAX);
    CN_CHECK(mem_chunk_alloc(&chunk, MEM_CHUNK_ALLOC_MAX, 8, &ptr) == CN_OK);
    CN_CHECK(mem_test_used(runtime, account) == 3);
    CN_CHECK(mem_chunk_alloc(&chunk, MEM_CHUNK_ALLOC_MAX, 8, &ptr) == CN_ERR_NO_GRANT && ptr == nullptr);
#if MEM_ASAN
    // The header and the gap after every allocation stay poisoned.
    CN_CHECK(__asan_address_is_poisoned(chunk.first) && __asan_address_is_poisoned(chunk.current));
    CN_CHECK(__asan_address_is_poisoned((uint8_t *)previous + 1 + 99 * 7));
#endif

    mem_chunk_reset(&chunk);
    CN_CHECK(mem_test_used(runtime, account) == 1);
    CN_CHECK(mem_chunk_alloc(&chunk, 16, 16, &ptr) == CN_OK && (uint8_t *)ptr < previous);
    CN_CHECK(mem_test_invariants(runtime));
    // An allocation and its gap that end the slab exactly leave no byte, so even a zero-size allocation moves to a new
    // slab instead of naming the first byte of the next one.
    mem_chunk_reset(&chunk);
    CN_CHECK(mem_chunk_alloc(&chunk, MEM_CHUNK_ALLOC_MAX - 16, 64, &ptr) == CN_OK && chunk.offset == MEM_SLAB_BYTES);
    void *empty = nullptr;
    CN_CHECK(mem_chunk_alloc(&chunk, 0, 1, &empty) == CN_OK && mem_test_used(runtime, account) == 2);
    CN_CHECK((uint8_t *)empty == (uint8_t *)chunk.current + (MEM_SLAB_BYTES - MEM_CHUNK_ALLOC_MAX));
    // Eight bytes less leave one 8-byte start for one more allocation in the same slab.
    mem_chunk_reset(&chunk);
    CN_CHECK(mem_chunk_alloc(&chunk, MEM_CHUNK_ALLOC_MAX - 24, 1, &ptr) == CN_OK);
    CN_CHECK(mem_chunk_alloc(&chunk, 1, 1, &empty) == CN_OK && mem_test_used(runtime, account) == 1);
    CN_CHECK((uint8_t *)empty == (uint8_t *)chunk.first + MEM_SLAB_BYTES - 8);
    CN_CHECK(mem_chunk_alloc(&chunk, 0, 1, &empty) == CN_OK && mem_test_used(runtime, account) == 2);
    // Starts are rounded to 8 bytes, so the whole 16-byte gap after an odd size stays poisoned.
    mem_chunk_reset(&chunk);
    void *odd = nullptr, *next = nullptr;
    CN_CHECK(mem_chunk_alloc(&chunk, 5, 1, &odd) == CN_OK && mem_chunk_alloc(&chunk, 8, 1, &next) == CN_OK);
    CN_CHECK((uint8_t *)next == (uint8_t *)odd + 24 && (uintptr_t)odd % 8 == 0);
#if MEM_ASAN
    CN_CHECK(__asan_region_is_poisoned(odd, 5) == nullptr && __asan_region_is_poisoned(next, 8) == nullptr);
    for (uint32_t i = 5; i < 21; i++) CN_CHECK(__asan_address_is_poisoned((uint8_t *)odd + i));
#endif
    mem_chunk_deinit(&chunk);
    mem_chunk_deinit(&chunk);
    CN_CHECK(mem_test_used(runtime, account) == 0 && chunk.first == nullptr);
    mem_account_close(runtime, account);
    mem_runtime_deinit(runtime);
}

CN_TEST(u_mem_tp)
{
    mem_runtime *runtime = mem_test_runtime(8);
    CN_CHECK(runtime != nullptr);
    mem_account account = 0;
    CN_CHECK(mem_account_open(runtime, 2, 2, &account) == CN_OK);
    mem_chunk chunk;
    CN_CHECK(mem_chunk_init(runtime, account, &chunk) == CN_OK);
    void *ptr = mem_tp_alloc(&chunk, 3, 100);
    CN_CHECK(ptr != nullptr && (uintptr_t)ptr % 16 == 0);
    mem_tp_free(&chunk, ptr);
    CN_CHECK(mem_tp_alloc(&chunk, 65536, 65536) == nullptr);
    CN_CHECK(mem_tp_alloc(&chunk, 1, MEM_CHUNK_ALLOC_MAX + 1) == nullptr);
    CN_CHECK(mem_tp_alloc(&chunk, 1, MEM_CHUNK_ALLOC_MAX) != nullptr);
    // Over the grant.
    CN_CHECK(mem_tp_alloc(&chunk, 1, MEM_CHUNK_ALLOC_MAX) == nullptr);
    mem_chunk_deinit(&chunk);
    mem_account_close(runtime, account);
    mem_runtime_deinit(runtime);
}

CN_TEST(u_mem_pool)
{
    mem_runtime *runtime = mem_test_runtime(8);
    CN_CHECK(runtime != nullptr);
    mem_account account = 0;
    CN_CHECK(mem_account_open(runtime, 4, 4, &account) == CN_OK);
    mem_pool pool;
    CN_CHECK(mem_pool_init(runtime, account, 0, 1, &pool) == CN_ERR_ARGUMENT);
    CN_CHECK(mem_pool_init(runtime, account, MEM_SLAB_BYTES, 1, &pool) == CN_ERR_ARGUMENT);
    // Over the grant: the slabs taken so far go back.
    CN_CHECK(mem_pool_init(runtime, account, 1000, 1000, &pool) == CN_ERR_NO_GRANT);
    CN_CHECK(mem_test_used(runtime, account) == 0 && pool.slabs == nullptr);

    CN_CHECK(mem_pool_init(runtime, account, 1000, 200, &pool) == CN_OK);
    CN_CHECK(pool.object_size == 1000 && pool.stride == 1008 && mem_test_used(runtime, account) == 4);
#if MEM_ASAN
    // Free objects are poisoned completely, including the slab header.
    CN_CHECK(__asan_address_is_poisoned(pool.free_objects) && __asan_address_is_poisoned(pool.slabs));
    CN_CHECK(__asan_address_is_poisoned((uint8_t *)pool.free_objects + 999));
#endif
    void *objects[200];
    for (uint32_t i = 0; i < 200; i++) {
        objects[i] = mem_pool_get(&pool);
        CN_CHECK(objects[i] != nullptr && (uintptr_t)objects[i] % 16 == 0);
        // Objects never straddle a slab.
        CN_CHECK((uintptr_t)objects[i] % MEM_SLAB_BYTES + pool.stride <= MEM_SLAB_BYTES);
        CN_CHECK(i == 0 || objects[i] != objects[i - 1]);
        memset(objects[i], (int)i, 1000);
#if MEM_ASAN
        // The padding up to the stride stays poisoned.
        CN_CHECK(__asan_region_is_poisoned(objects[i], 1000) == nullptr);
        CN_CHECK(__asan_address_is_poisoned((uint8_t *)objects[i] + 1000));
#endif
    }
    CN_CHECK(mem_pool_get(&pool) == nullptr);
    mem_pool_put(&pool, objects[17]);
    mem_pool_put(&pool, objects[42]);
#if MEM_ASAN
    CN_CHECK(__asan_address_is_poisoned(objects[42]) && __asan_address_is_poisoned((uint8_t *)objects[42] + 999));
#endif
    CN_CHECK(mem_pool_get(&pool) == objects[42] && mem_pool_get(&pool) == objects[17]);
    for (uint32_t i = 0; i < 200; i++) mem_pool_put(&pool, objects[i]);
    CN_CHECK(runtime->slab_state[((uint8_t *)objects[0] - runtime->base) / MEM_SLAB_BYTES] == MEM_SLAB_POOL);
    CN_CHECK(mem_test_invariants(runtime));
    mem_pool_deinit(&pool);
    CN_CHECK(mem_test_used(runtime, account) == 0);

    mem_pool empty;
    CN_CHECK(mem_pool_init(runtime, account, 64, 0, &empty) == CN_OK && mem_pool_get(&empty) == nullptr);
    mem_pool_deinit(&empty);

    // An object smaller than the free-list link: once the object is taken, the bytes of the link past it are padding
    // again.
    mem_pool small;
    CN_CHECK(mem_pool_init(runtime, account, 5, 4, &small) == CN_OK && small.stride == 16);
    uint8_t *object = mem_pool_get(&small);
    CN_CHECK(object != nullptr);
#if MEM_ASAN
    CN_CHECK(__asan_region_is_poisoned(object, 5) == nullptr);
    for (uint32_t i = 5; i < 16; i++) CN_CHECK(__asan_address_is_poisoned(object + i));
#endif
    mem_pool_put(&small, object);
    mem_pool_deinit(&small);
    mem_account_close(runtime, account);
    mem_runtime_deinit(runtime);
}
