/* Layer 6: the external sorter. Engine workers holding no latch and at most 8 pins; one task at a time per sorter.
 * Order is (user key, seq). A key longer than prefix_len is kept whole in the sorter's key stream when long_keys is
 * set; its record keeps the prefix and a 12-byte reference to the key. */
#ifndef CN_SORT_H
#define CN_SORT_H

#include "base.h"
#include "tmp.h"

enum : uint32_t {
    SORT_SLABS_MIN = 4,
    SORT_SLABS_LONG_MIN = 6,
    SORT_PREFIX_MAX = 480,
    SORT_REF_BYTES = 12,
    SORT_RECORD_MAX = 65536,
    SORT_COMBINE_MAX = 4096,
    SORT_TAIL_BUF_BYTES = 4096,
    SORT_RUN_SLABS_MAX = 65536,
};

/* acc holds *acc_len bytes in a buffer of SORT_COMBINE_MAX; next is the payload of the next record with an equal key.
 */
typedef cn_status (*sort_combine_fn)(void *combine_ctx, uint8_t *acc, uint32_t *acc_len, const uint8_t *next,
                                     uint32_t next_len);

struct sort_spec {
    uint32_t slabs;          /* g: at least SORT_SLABS_MIN, or SORT_SLABS_LONG_MIN when long_keys */
    uint32_t prefix_len;     /* 1 to SORT_PREFIX_MAX */
    uint32_t share;          /* slabs of the grant beyond g the run area may take without asking for growth */
    bool long_keys;          /* keys may be longer than prefix_len; their tails go to the sorter's key stream */
    uint64_t limit;          /* records kept after collapse; UINT64_MAX keeps all */
    bool unique;             /* never with combine */
    bool one_run;            /* merge down to one sealed run */
    sort_combine_fn combine; /* nullptr for none */
    void *combine_ctx;
    /* Referenced keys preserve the first 16 bytes of order. Plain sorts only. */
    cn_status (*compare)(void *ctx, cn_slice a, cn_slice b, int *order);
    void *compare_ctx;
};

/* The sorter's state, private to sort.c: zeroed is closed, and a control block of at most 320 bytes. */
struct sorter {
    alignas(8) uint8_t state[320];
};

/* takes the workspace slab; CN_ASSERT for g below the minimum for the keys, a prefix outside 1 to 480, or unique with
 * combine. */
cn_status sort_open(struct sorter *sst, struct run_ctx *ctx, const struct sort_spec *spec);
/* stored false: the run area is full; call sort_spill_step until done, then add the same record again. */
cn_status sort_add(struct sorter *sst, const uint8_t *key, uint32_t key_len, uint64_t seq, const uint8_t *payload,
                   uint32_t payload_len, bool *stored);
/* One turn of writing the full area as a run. */
cn_status sort_spill_step(struct sorter *sst, bool *done);
/* Input ended: one turn of the last run or a merge. ready when sort_next may be called. */
cn_status sort_finish_step(struct sorter *sst, bool *ready);
/* Next record in order: CN_EOF at the end; slices valid until the next call. */
cn_status sort_next(struct sorter *sst, cn_slice *key, cn_slice *payload);
/* Writes the state to a park image and frees every slab; the image's saved form stays in the handle. Idempotent. A
 * sorter with long keys parks only after sort_finish_step has begun. */
cn_status sort_park(struct sorter *sst);
/* Reads the image back at slabs: at least SORT_SLABS_MIN, and 2 more than the parked merge's inputs (3 with long keys).
 */
cn_status sort_unpark(struct sorter *sst, uint32_t slabs);
/* Slabs of extra grant requested by this run area. */
uint32_t sort_growth(const struct sorter *sst);
/* Frees every run, key stream and slab; safe on a zeroed, failed or parked sorter. */
void sort_close(struct sorter *sst);

#endif
