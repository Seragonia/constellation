/* Exact top k for vector search. A k whose exact keys fit EXACT_SLABS slabs keeps them in a bounded heap. A larger one
 * keeps the entries by rounded distance and owner in fts_topk, and each group of equal rounded distances is ordered by
 * exact keys in a long-key sorter stage of its own, its vectors read again. */
#include "vec_internal.h"

#include <math.h>
#include <string.h>

#include "fts.h"
#include "mem.h"
#include "pc.h"
#include "sort.h"

enum : uint32_t {
    DIST = 8, /* the rounded-distance part of an entry */
    LONG_PREFIX = 64,
    EXACT_SLABS = 2,
};

/* A row of the bounded heap: its entry (rounded distance, owner), whose order the exact key refines, and its payload.
 */
struct exact_row {
    uint8_t ent[VEC_ENTRY_BYTES];
    struct vec_key key;
    uint8_t payload[FTS_TOPK_ENTRY_MAX - VEC_ENTRY_BYTES];
};
enum : uint32_t { EXACT_PER_SLAB = MEM_SLAB_BYTES / sizeof(struct exact_row) };

struct topk_work {
    struct run_ctx run;
    mem_slab slab;
    struct fts_topk best;
    const struct vec_query *query;
    vec_fetch_fn fetch;
    void *fetch_ctx;
    uint64_t seq;
    uint32_t entry_len;
    uint8_t group[FTS_TOPK_ENTRY_MAX], pending[FTS_TOPK_ENTRY_MAX], payload[FTS_TOPK_ENTRY_MAX];
    bool has_pending, in_group, ranks_open, tied_open;
    struct sorter ranks;
    struct pc_stack tied;
    struct vec_key key;
    uint8_t long_key[VEC_KEY_ENCODED_MAX + 8];
    mem_slab exact[EXACT_SLABS];
    uint64_t limit, count, at; /* the bounded heap: its rows, then the next one out */
    bool bounded, sorted;
};

static_assert(sizeof(struct topk_work) <= MEM_SLAB_BYTES);

static struct exact_row *row_at(struct topk_work *work, uint64_t idx)
{
    return (struct exact_row *)work->exact[idx / EXACT_PER_SLAB].ptr + idx % EXACT_PER_SLAB;
}

/* Rounded distance, then the exact key where those tie, then owner. */
static int row_cmp(const uint8_t *ent, const struct vec_key *key, const struct exact_row *row)
{
    int ord = memcmp(ent, row->ent, DIST);
    if (ord == 0) ord = vec_key_compare(key, &row->key);
    return ord != 0 ? ord : memcmp(ent + DIST, row->ent + DIST, VEC_ENTRY_BYTES - DIST);
}

static void row_swap(struct topk_work *work, uint64_t lhs, uint64_t rhs)
{
    struct exact_row tmp;
    memcpy(&tmp, row_at(work, lhs), sizeof tmp);
    memcpy(row_at(work, lhs), row_at(work, rhs), sizeof tmp);
    memcpy(row_at(work, rhs), &tmp, sizeof tmp);
}

static int rows_cmp(struct topk_work *work, uint64_t lhs, uint64_t rhs)
{
    const struct exact_row *row = row_at(work, lhs);
    return row_cmp(row->ent, &row->key, row_at(work, rhs));
}

/* A max-heap: the root is the farthest row kept. */
static void sift_down(struct topk_work *work, uint64_t idx, uint64_t len)
{
    for (;;) {
        uint64_t big = idx, child = 2 * idx + 1;
        if (child < len && rows_cmp(work, child, big) > 0) big = child;
        if (child + 1 < len && rows_cmp(work, child + 1, big) > 0) big = child + 1;
        if (big == idx) return;
        row_swap(work, idx, big);
        idx = big;
    }
}

static void bounded_add(struct topk_work *work, const uint8_t *ent)
{
    uint64_t idx = work->count;
    if (idx == work->limit) {
        if (row_cmp(ent, &work->key, row_at(work, 0)) >= 0) return;
        idx = 0;
    } else {
        work->count++;
    }
    struct exact_row *row = row_at(work, idx);
    memcpy(row->ent, ent, VEC_ENTRY_BYTES);
    row->key = work->key;
    memcpy(row->payload, ent + VEC_ENTRY_BYTES, work->entry_len - VEC_ENTRY_BYTES);
    if (idx == 0) {
        sift_down(work, 0, work->count);
        return;
    }
    while (idx > 0 && rows_cmp(work, (idx - 1) / 2, idx) < 0) {
        row_swap(work, (idx - 1) / 2, idx);
        idx = (idx - 1) / 2;
    }
}

static cn_status bounded_next(struct topk_work *work, uint64_t *owner, double *distance, const uint8_t **payload)
{
    if (!work->sorted) {
        for (uint64_t len = work->count; len > 1; len--) {
            row_swap(work, 0, len - 1);
            sift_down(work, 0, len - 1);
        }
        work->sorted = true;
    }
    if (work->at == work->count) return CN_EOF;
    const struct exact_row *row = row_at(work, work->at++);
    vec_entry_decode(row->ent, distance, owner);
    memcpy(work->payload, row->payload, work->entry_len - VEC_ENTRY_BYTES);
    *payload = work->payload;
    return CN_OK;
}

cn_status vec_topk_open(struct vec_topk *topk, struct run_ctx *run, const struct vec_query *query, uint64_t limit,
                        uint32_t payload_len, vec_fetch_fn fetch, void *fetch_ctx)
{
    topk->work = nullptr;
    mem_slab slab;
    CN_TRY(mem_slab_get(run->runtime, run->account, &slab));
    struct topk_work *work = slab.ptr;
    memset(work, 0, sizeof *work);
    work->run = *run;
    work->slab = slab;
    work->query = query;
    work->fetch = fetch;
    work->fetch_ctx = fetch_ctx;
    work->entry_len = VEC_ENTRY_BYTES + payload_len;
    work->limit = limit;
    topk->work = work;
    work->bounded = limit <= (uint64_t)EXACT_SLABS * EXACT_PER_SLAB;
    if (!work->bounded) return fts_topk_open(&work->best, &work->run, limit, VEC_ENTRY_BYTES, DIST, payload_len);
    for (uint64_t i = 0; i * EXACT_PER_SLAB < limit; i++)
        CN_TRY(mem_slab_get(run->runtime, run->account, &work->exact[i]));
    return CN_OK;
}

bool vec_topk_takes(const struct vec_topk *topk, double floor)
{
    struct topk_work *work = topk->work;
    // A floor that is not a number says nothing.
    if (work->limit == 0 || isnan(floor)) return work->limit != 0;
    uint8_t ent[VEC_ENTRY_BYTES];
    if (!work->bounded) {
        vec_entry_encode(floor, 0, ent);
        return fts_topk_takes(&work->best, ent, DIST);
    }
    if (work->count < work->limit) return true;
    double worst = 0;
    uint64_t owner = 0;
    vec_entry_decode(row_at(work, 0)->ent, &worst, &owner);
    return floor <= nextafter(worst, INFINITY);
}

cn_status vec_topk_add(struct vec_topk *topk, uint64_t owner, const val_ref *row, const uint8_t *payload)
{
    struct topk_work *work = topk->work;
    if (work->bounded && (work->limit == 0 || work->count == work->limit)) {
        if (work->limit == 0) return CN_OK;
        // A row whose distance is surely beyond the farthest row kept would be refused: its exact key is not needed.
        double floor = 0;
        CN_TRY(vec_distance_floor(work->query, row, &work->run, &floor));
        if (!vec_topk_takes(topk, floor)) return CN_OK;
    }
    CN_TRY(vec_key_compute(work->query, row, &work->run, &work->key));
    uint8_t ent[FTS_TOPK_ENTRY_MAX];
    vec_entry_encode(vec_key_round(work->query, &work->key), owner, ent);
    if (work->entry_len > VEC_ENTRY_BYTES) memcpy(ent + VEC_ENTRY_BYTES, payload, work->entry_len - VEC_ENTRY_BYTES);
    if (!work->bounded) return fts_topk_add(&work->best, ent);
    if (work->limit != 0) bounded_add(work, ent);
    return CN_OK;
}

static cn_status source_next(struct topk_work *work, uint8_t *out, bool *got)
{
    *got = true;
    if (work->has_pending) {
        memcpy(out, work->pending, work->entry_len);
        work->has_pending = false;
        return CN_OK;
    }
    const uint8_t *ent = nullptr;
    const cn_status status = fts_topk_next(&work->best, &ent);
    *got = status == CN_OK;
    if (status == CN_EOF) return CN_OK;
    CN_TRY(status);
    memcpy(out, ent, work->entry_len);
    return CN_OK;
}

/* Adds one rank record, spilling the run area first when it is full. */
static cn_status put(struct topk_work *work, uint32_t len, const uint8_t *payload)
{
    const uint64_t seq = work->seq++;
    for (;;) {
        bool stored = false;
        CN_TRY(sort_add(&work->ranks, work->long_key, len, seq, payload, work->entry_len - VEC_ENTRY_BYTES, &stored));
        if (stored) return CN_OK;
        for (bool done = false; !done;) CN_TRY(sort_spill_step(&work->ranks, &done));
    }
}

/* The exact key of a tied owner, read again from its stored vector, then the owner: the order of the rank sorter. */
static cn_status rank_add(struct topk_work *work, const uint8_t *ent)
{
    const uint64_t owner = base_be64(ent + DIST);
    val_ref row;
    CN_TRY(work->fetch(work->fetch_ctx, owner, ent + VEC_ENTRY_BYTES, &row));
    CN_TRY(vec_key_compute(work->query, &row, &work->run, &work->key));
    const uint32_t len = vec_key_encode(&work->key, work->long_key);
    base_put_be64(work->long_key + len, owner);
    return put(work, len + 8, ent + VEC_ENTRY_BYTES);
}

/* The group goes to pages, so the entries can park while the rank sorter is running. */
static cn_status group_collect(struct topk_work *work, const uint8_t *first, const uint8_t *second)
{
    memcpy(work->group, first, work->entry_len);
    CN_TRY(pc_stack_open(&work->tied, &work->run, work->entry_len));
    work->tied_open = true;
    CN_TRY(pc_stack_push(&work->tied, first));
    uint8_t ent[FTS_TOPK_ENTRY_MAX];
    memcpy(ent, second, work->entry_len);
    for (bool got = true; got;) {
        if (memcmp(ent, first, DIST) != 0) {
            memcpy(work->pending, ent, work->entry_len);
            work->has_pending = true;
            break;
        }
        CN_TRY(pc_stack_push(&work->tied, ent));
        CN_TRY(source_next(work, ent, &got));
    }
    CN_TRY(fts_topk_park(&work->best));
    const struct sort_spec spec = {
        .slabs = SORT_SLABS_LONG_MIN, .prefix_len = LONG_PREFIX, .long_keys = true, .limit = UINT64_MAX};
    CN_TRY(sort_open(&work->ranks, &work->run, &spec));
    work->ranks_open = true;
    cn_status status;
    while ((status = pc_stack_pop(&work->tied, ent)) == CN_OK) CN_TRY(rank_add(work, ent));
    if (status != CN_EOF) return status;
    pc_stack_close(&work->tied);
    work->tied_open = false;
    for (bool ready = false; !ready;) CN_TRY(sort_finish_step(&work->ranks, &ready));
    work->in_group = true;
    return CN_OK;
}

static cn_status group_next(struct topk_work *work, uint64_t *owner, double *distance, const uint8_t **payload,
                            bool *done)
{
    cn_slice key, rest;
    const cn_status status = sort_next(&work->ranks, &key, &rest);
    *done = status == CN_EOF;
    if (status == CN_OK) {
        uint64_t ignored = 0;
        vec_entry_decode(work->group, distance, &ignored);
        *owner = base_be64(key.ptr + key.len - 8);
        if (rest.len > 0) memcpy(work->payload, rest.ptr, rest.len);
        *payload = work->payload;
        return CN_OK;
    }
    if (status != CN_EOF) return status;
    sort_close(&work->ranks);
    work->ranks_open = false;
    work->in_group = false;
    return fts_topk_unpark(&work->best);
}

cn_status vec_topk_next(struct vec_topk *topk, uint64_t *owner, double *distance, const uint8_t **payload)
{
    struct topk_work *work = topk->work;
    if (work->bounded) return bounded_next(work, owner, distance, payload);
    for (;;) {
        if (work->in_group) {
            bool done = false;
            CN_TRY(group_next(work, owner, distance, payload, &done));
            if (!done) return CN_OK;
            continue;
        }
        uint8_t first[FTS_TOPK_ENTRY_MAX], second[FTS_TOPK_ENTRY_MAX];
        bool got = false;
        CN_TRY(source_next(work, first, &got));
        if (!got) return CN_EOF;
        CN_TRY(source_next(work, second, &got));
        if (got && memcmp(first, second, DIST) == 0) {
            CN_TRY(group_collect(work, first, second));
            continue;
        }
        if (got) {
            memcpy(work->pending, second, work->entry_len);
            work->has_pending = true;
        }
        vec_entry_decode(first, distance, owner);
        memcpy(work->payload, first + VEC_ENTRY_BYTES, work->entry_len - VEC_ENTRY_BYTES);
        *payload = work->payload;
        return CN_OK;
    }
}

void vec_topk_close(struct vec_topk *topk)
{
    struct topk_work *work = topk->work;
    if (work == nullptr) return;
    if (work->tied_open) pc_stack_close(&work->tied);
    if (work->ranks_open) sort_close(&work->ranks);
    fts_topk_close(&work->best);
    for (uint32_t i = 0; i < EXACT_SLABS; i++)
        if (work->exact[i].ptr != nullptr) mem_slab_put(work->run.runtime, work->run.account, work->exact[i]);
    mem_slab_put(work->run.runtime, work->run.account, work->slab);
    topk->work = nullptr;
}
