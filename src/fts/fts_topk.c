/* A top k by key bytes: a 2-slab heap of the top k and its boundary group, and the external sorter past it. */
#include <string.h>

#include "fts.h"
#include "mem.h"
#include "pc.h"

struct topk_work {
    struct run_ctx run;
    mem_slab heap[2];
    struct sorter sorter;
    uint64_t limit, count, ties, seq, at, emitted;
    uint32_t key_len, group_len, entry_len, per_slab;
    uint8_t top[FTS_TOPK_ENTRY_MAX], cut[FTS_TOPK_ENTRY_MAX], last[FTS_TOPK_ENTRY_MAX], out[FTS_TOPK_ENTRY_MAX];
    bool spilled, has_cut, finished, drained, parked, sorter_open, rest_open, held;
    struct pc_stack rest; /* what a parked heap has left, or a full one on its way to the sorter; held: out is part */
};
static_assert(sizeof(struct topk_work) <= FTS_TOPK_BYTES);

static struct topk_work *work_of(struct fts_topk *topk)
{
    return (struct topk_work *)(void *)topk->state;
}

static uint8_t *slot(struct topk_work *work, uint64_t idx)
{
    return (uint8_t *)work->heap[idx / work->per_slab].ptr + (idx % work->per_slab) * work->entry_len;
}

static int entry_cmp(struct topk_work *work, uint64_t lhs, uint64_t rhs)
{
    return memcmp(slot(work, lhs), slot(work, rhs), work->key_len);
}

static void entry_swap(struct topk_work *work, uint64_t lhs, uint64_t rhs)
{
    uint8_t tmp[FTS_TOPK_ENTRY_MAX];
    memcpy(tmp, slot(work, lhs), work->entry_len);
    memcpy(slot(work, lhs), slot(work, rhs), work->entry_len);
    memcpy(slot(work, rhs), tmp, work->entry_len);
}

static void sift_down(struct topk_work *work, uint64_t idx, uint64_t len)
{
    for (;;) {
        uint64_t big = idx, child = 2 * idx + 1;
        if (child < len && entry_cmp(work, child, big) > 0) big = child;
        if (child + 1 < len && entry_cmp(work, child + 1, big) > 0) big = child + 1;
        if (big == idx) return;
        entry_swap(work, idx, big);
        idx = big;
    }
}

static void heap_push(struct topk_work *work, const uint8_t *ent)
{
    uint64_t i = work->count++;
    memcpy(slot(work, i), ent, work->entry_len);
    while (i > 0 && entry_cmp(work, (i - 1) / 2, i) < 0) {
        entry_swap(work, (i - 1) / 2, i);
        i = (i - 1) / 2;
    }
}

static void heap_pop(struct topk_work *work)
{
    entry_swap(work, 0, --work->count);
    sift_down(work, 0, work->count);
}

/* The entries that share the group of the top form a subtree at the root; a stackless walk counts them. */
static uint64_t top_group(struct topk_work *work)
{
    uint64_t i = 0, n = 0;
    for (;;) {
        if (i < work->count && memcmp(slot(work, i), work->top, work->group_len) == 0) {
            n++;
            if (2 * i + 1 < work->count) {
                i = 2 * i + 1;
                continue;
            }
        }
        while (i > 0 && i % 2 == 0) i = (i - 1) / 2;
        if (i == 0) return n;
        i++;
    }
}

/* Adds one sorter record, spilling the run area first when it is full; equal keys need distinct seqs. */
static cn_status put(struct topk_work *work, const uint8_t *ent)
{
    const uint64_t seq = work->seq++;
    for (;;) {
        bool stored = false;
        CN_TRY(sort_add(&work->sorter, ent, work->key_len, seq, ent + work->key_len, work->entry_len - work->key_len,
                        &stored));
        if (stored) return CN_OK;
        for (bool done = false; !done;) CN_TRY(sort_spill_step(&work->sorter, &done));
    }
}

static void heap_free(struct topk_work *work)
{
    for (uint32_t i = 0; i < 2; i++)
        if (work->heap[i].ptr != nullptr) mem_slab_put(work->run.runtime, work->run.account, work->heap[i]);
    work->heap[0] = work->heap[1] = (mem_slab){0};
}

/* The entries from work->at on go to pages, the last one first, and the heap's slabs back. A call after a failure goes
 * on where it stopped. */
static cn_status to_pages(struct topk_work *work)
{
    if (!work->rest_open) CN_TRY(pc_stack_open(&work->rest, &work->run, work->entry_len));
    work->rest_open = true;
    for (; work->count > work->at; work->count--) CN_TRY(pc_stack_push(&work->rest, slot(work, work->count - 1)));
    heap_free(work);
    return CN_OK;
}

/* The sorter takes the heap's slabs, and its entries through pages. A call after a failure goes on where it stopped. */
static cn_status to_sorter(struct topk_work *work)
{
    if (!work->rest_open) {
        // Every heap entry is at most the top, so later entries beyond its group can never reach the result.
        work->has_cut = work->count >= work->limit;
        memcpy(work->cut, work->top, work->group_len);
    }
    if (!work->sorter_open) {
        CN_TRY(to_pages(work));
        const struct sort_spec spec = {.slabs = SORT_SLABS_MIN, .prefix_len = work->key_len, .limit = UINT64_MAX};
        CN_TRY(sort_open(&work->sorter, &work->run, &spec));
        work->sorter_open = true;
    }
    for (;;) {
        if (!work->held) {
            const cn_status status = pc_stack_pop(&work->rest, work->out);
            if (status == CN_EOF) break;
            CN_TRY(status);
            work->held = true;
        }
        CN_TRY(put(work, work->out));
        work->held = false;
    }
    pc_stack_close(&work->rest);
    work->rest_open = false;
    work->spilled = true;
    return CN_OK;
}

cn_status fts_topk_open(struct fts_topk *topk, struct run_ctx *run, uint64_t limit, uint32_t key_len,
                        uint32_t group_len, uint32_t payload_len)
{
    CN_ASSERT(key_len >= 1 && key_len <= SORT_PREFIX_MAX && group_len >= 1 && group_len <= key_len &&
              key_len + payload_len <= FTS_TOPK_ENTRY_MAX);
    struct topk_work *work = work_of(topk);
    memset(work, 0, sizeof *work);
    work->run = *run;
    work->limit = limit;
    work->key_len = key_len;
    work->group_len = group_len;
    work->entry_len = key_len + payload_len;
    work->per_slab = MEM_SLAB_BYTES / work->entry_len;
    for (uint32_t i = 0; i < 2; i++) CN_TRY(mem_slab_get(run->runtime, run->account, &work->heap[i]));
    return CN_OK;
}

cn_status fts_topk_add(struct fts_topk *topk, const uint8_t *entry)
{
    struct topk_work *work = work_of(topk);
    CN_ASSERT(!work->finished);
    if (work->limit == 0) return CN_OK;
    if (!work->spilled) {
        const int vs_top = work->count == 0 ? 1 : memcmp(entry, work->top, work->group_len);
        if (work->count >= work->limit && vs_top > 0) return CN_OK;
        if (!work->rest_open && work->count < 2ull * work->per_slab) {
            heap_push(work, entry);
            if (vs_top > 0) {
                memcpy(work->top, entry, work->group_len);
                work->ties = 1;
            } else if (vs_top == 0) {
                work->ties++;
            }
            // The group of the top leaves the heap once limit entries lie strictly below it.
            while (work->count - work->ties >= work->limit) {
                for (uint64_t i = work->ties; i > 0; i--) heap_pop(work);
                memcpy(work->top, slot(work, 0), work->group_len);
                work->ties = top_group(work);
            }
            return CN_OK;
        }
        CN_TRY(to_sorter(work));
    }
    if (work->has_cut && memcmp(entry, work->cut, work->group_len) > 0) return CN_OK;
    return put(work, entry);
}

bool fts_topk_takes(const struct fts_topk *topk, const uint8_t *lead, uint32_t len)
{
    const struct topk_work *work = (const struct topk_work *)(const void *)topk->state;
    if (work->spilled) return !work->has_cut || memcmp(lead, work->cut, len) <= 0;
    return work->limit != 0 && (work->count < work->limit || memcmp(lead, work->top, len) <= 0);
}

static cn_status finish(struct topk_work *work)
{
    work->finished = true;
    if (!work->spilled) {
        for (uint64_t len = work->count; len > 1; len--) {
            entry_swap(work, 0, len - 1);
            sift_down(work, 0, len - 1);
        }
        return CN_OK;
    }
    for (bool ready = false; !ready;) CN_TRY(sort_finish_step(&work->sorter, &ready));
    return CN_OK;
}

cn_status fts_topk_next(struct fts_topk *topk, const uint8_t **entry)
{
    struct topk_work *work = work_of(topk);
    if (!work->finished) CN_TRY(finish(work));
    if (work->drained) return CN_EOF;
    if (work->rest_open) {
        const cn_status status = pc_stack_pop(&work->rest, work->out);
        work->drained = status == CN_EOF;
        if (status != CN_OK && status != CN_EOF) return status;
    } else if (!work->spilled) {
        work->drained = work->at == work->count;
        if (!work->drained) memcpy(work->out, slot(work, work->at++), work->entry_len);
    } else {
        cn_slice key, payload;
        const cn_status status = sort_next(&work->sorter, &key, &payload);
        work->drained = status == CN_EOF;
        if (status != CN_OK && status != CN_EOF) return status;
        if (status == CN_OK) {
            memcpy(work->out, key.ptr, key.len);
            if (payload.len > 0) memcpy(work->out + key.len, payload.ptr, payload.len);
        }
    }
    // Past limit, only the rest of the boundary group follows.
    if (!work->drained && work->emitted >= work->limit && memcmp(work->out, work->last, work->group_len) != 0)
        work->drained = true;
    if (work->drained) return CN_EOF;
    memcpy(work->last, work->out, work->group_len);
    work->emitted++;
    *entry = work->out;
    return CN_OK;
}

cn_status fts_topk_park(struct fts_topk *topk)
{
    struct topk_work *work = work_of(topk);
    CN_ASSERT(work->finished);
    if (!work->spilled) return to_pages(work);
    if (!work->sorter_open || work->parked) return CN_OK;
    // A drained sorter has nothing left to keep, and parking it would strand its runs.
    if (work->drained) {
        sort_close(&work->sorter);
        work->sorter_open = false;
        return CN_OK;
    }
    CN_TRY(sort_park(&work->sorter));
    work->parked = true;
    return CN_OK;
}

cn_status fts_topk_unpark(struct fts_topk *topk)
{
    struct topk_work *work = work_of(topk);
    if (!work->parked) return CN_OK;
    CN_TRY(sort_unpark(&work->sorter, SORT_SLABS_MIN));
    work->parked = false;
    return CN_OK;
}

void fts_topk_close(struct fts_topk *topk)
{
    struct topk_work *work = work_of(topk);
    if (work->sorter_open) sort_close(&work->sorter);
    if (work->rest_open) pc_stack_close(&work->rest);
    heap_free(work);
    memset(work, 0, sizeof *work);
}
