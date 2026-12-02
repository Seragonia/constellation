/* mem.h: chunk and pool sizes and the rank order of the lock table. */
#include "cn_test.h"
#include "mem.h"

static_assert(sizeof(mem_chunk) == 24);
static_assert(sizeof(mem_pool) == 40);

CN_TEST(u_mem_header)
{
    CN_CHECK(MEM_CHUNK_ALLOC_MAX < MEM_SLAB_BYTES);
    CN_CHECK(MEM_RANK_KEY_GUARD < MEM_RANK_TREE_LATCH && MEM_RANK_TREE_LATCH < MEM_RANK_IO_POOL);
}
