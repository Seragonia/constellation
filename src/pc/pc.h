/* Layer 6: paged containers. Engine workers holding no latch and at most 8 pins; one task at a time per container.
 * No page stays fixed between calls. Indexes and counts are 64-bit and checked. */
#ifndef CN_PC_H
#define CN_PC_H

#include "base.h"
#include "buf.h"
#include "tmp.h"

enum : uint32_t { PC_ELEM_MAX = 512, PC_HANDLE_BYTES = 256 };

/* A handle holds no pointer into itself, so its bytes can be copied (exec's stage state does). It holds a pointer to
 * the caller's run_ctx, which the statement owns and must outlive the handle, and pointers to its own slabs. A copy
 * shares those slabs, so the source is dead after a copy: only one of them may be used or closed. A handle is zeroed
 * when closed; a closed or failed one holds no slab and no page. */
struct pc_array {
    alignas(8) uint8_t state[PC_HANDLE_BYTES];
};
struct pc_stack {
    alignas(8) uint8_t state[PC_HANDLE_BYTES];
};
struct pc_queue {
    alignas(8) uint8_t state[PC_HANDLE_BYTES];
};
struct pc_pq {
    alignas(8) uint8_t state[PC_HANDLE_BYTES];
};

/* size_hint is the expected element count: at most 8,192 data slabs of the array's own grant are taken when it fits.
 * With PC_HINT_GROW the array takes no slab at open and stays in memory while the account's grant grows by each slab
 * it needs, so it uses no slab another holder of the grant counts on; at the first slab the grant cannot grow by,
 * or past 8,192 slabs, it moves to pages for good. */
enum : uint64_t { PC_HINT_GROW = UINT64_MAX };
cn_status pc_array_open(struct pc_array *arr, struct run_ctx *ctx, uint32_t elem_size, uint64_t size_hint);
cn_status pc_array_get(struct pc_array *arr, uint64_t index, void *dst); /* never allocates; holes read as zero */
cn_status pc_array_set(struct pc_array *arr, uint64_t index, const void *src);
/* Elements [first, first + n) to or from a buffer of n elements, each leaf page fixed once; holes read as zero.
 * A failed write may leave a prefix of the run written. */
cn_status pc_array_read_run(struct pc_array *arr, uint64_t first, uint64_t n, void *dst);
/* A run in one grant slab until the next mutation, park or close. Null for all other runs. */
const void *pc_array_view(struct pc_array *arr, uint64_t first, uint64_t n);
/* Resident elements only, in slabs of MEM_SLAB_BYTES / elem_size. Access existing indices only,
 * until the next array operation that can change storage. Null for paged or empty arrays. */
const mem_slab *pc_array_slabs(struct pc_array *arr);
/* Copy a resident array into a separate grant. On refusal out remains closed. */
bool pc_array_clone_resident(struct pc_array *out, struct run_ctx *ctx, struct pc_array *src);
cn_status pc_array_write_run(struct pc_array *arr, uint64_t first, uint64_t n, const void *src);
/* Moves in-grant contents to pages and gives the slabs back; idempotent. */
cn_status pc_array_park(struct pc_array *arr);
/* Moves the paged contents back into slabs of the grant when they fit in at most slabs slabs; else stays paged. */
cn_status pc_array_unpark(struct pc_array *arr, uint32_t slabs);
void pc_array_close(struct pc_array *arr);
/* One past the highest index ever set; 0 for a new array. */
uint64_t pc_array_size(const struct pc_array *arr);

/* On an array of elem_size 8, one bit per 64 bits of the words. */
cn_status pc_bitmap_test(struct pc_array *arr, uint64_t bit, bool *out);
cn_status pc_bitmap_set(struct pc_array *arr, uint64_t bit);
cn_status pc_bitmap_clear(struct pc_array *arr, uint64_t bit);
cn_status pc_bitmap_next_set(struct pc_array *arr, uint64_t from,
                             uint64_t *bit); /* CN_EOF when no set bit is at or after from */

cn_status pc_stack_open(struct pc_stack *stk, struct run_ctx *ctx, uint32_t elem_size);
cn_status pc_stack_push(struct pc_stack *stk, const void *elem);
cn_status pc_stack_pop(struct pc_stack *stk, void *elem); /* CN_EOF when empty */
void pc_stack_close(struct pc_stack *stk);

cn_status pc_queue_open(struct pc_queue *que, struct run_ctx *ctx, uint32_t elem_size);
cn_status pc_queue_push(struct pc_queue *que, const void *elem);
cn_status pc_queue_pop(struct pc_queue *que, void *elem); /* CN_EOF when empty */
void pc_queue_close(struct pc_queue *que);

/* Elements order by memcmp of all elem_size bytes. slabs is the grant: one heap slab, and up to slabs - 2 open runs. */
cn_status pc_pq_open(struct pc_pq *pqs, struct run_ctx *ctx, uint32_t elem_size, uint32_t slabs);
cn_status pc_pq_push(struct pc_pq *pqs, const void *elem);
cn_status pc_pq_pop_min(struct pc_pq *pqs, void *elem); /* CN_EOF when empty */
cn_status pc_pq_park(struct pc_pq *pqs);
cn_status pc_pq_unpark(struct pc_pq *pqs, uint32_t slabs); /* at least 4, and at least the parked run count plus 2 */
void pc_pq_close(struct pc_pq *pqs);

#endif
