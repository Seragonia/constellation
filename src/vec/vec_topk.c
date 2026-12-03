/* Exact top k for vector search: fts_topk keeps the entries by rounded distance and owner, and each group of equal
 * rounded distances is ordered by exact keys in a long-key sorter stage of its own. */
#include "vec.h"

#include <string.h>

#include "fts.h"
#include "mem.h"
#include "sort.h"
#include "tmp.h"

enum : uint32_t {
    DIST = 8, /* the rounded-distance part of an entry */
    LONG_PREFIX = 64,
};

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
    bool has_pending, in_group, ranks_open, spool_open;
    struct sorter ranks;
    struct tmp_stream spool;
    struct tmp_reader spool_reader;
    struct vec_key key;
    uint8_t long_key[VEC_KEY_ENCODED_MAX + 8];
};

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
    topk->work = work;
    return fts_topk_open(&work->best, &work->run, limit, VEC_ENTRY_BYTES, DIST, payload_len);
}

cn_status vec_topk_add(struct vec_topk *topk, uint64_t owner, const val_ref *row, const uint8_t *payload)
{
    struct topk_work *work = topk->work;
    CN_TRY(vec_key_compute(work->query, row, &work->run, &work->key));
    uint8_t ent[FTS_TOPK_ENTRY_MAX];
    vec_entry_encode(vec_key_round(work->query, &work->key), owner, ent);
    if (work->entry_len > VEC_ENTRY_BYTES) memcpy(ent + VEC_ENTRY_BYTES, payload, work->entry_len - VEC_ENTRY_BYTES);
    return fts_topk_add(&work->best, ent);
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

static uint64_t owner_of(const uint8_t *bytes)
{
    uint64_t owner = 0;
    for (uint32_t i = 0; i < 8; i++) owner = owner << 8 | bytes[i];
    return owner;
}

/* One rank record, spilling the run area first when it is full. */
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

/* A tied owner's exact key, read again from its stored vector, then the owner: the rank sorter's order. */
static cn_status rank_add(struct topk_work *work, const uint8_t *ent)
{
    const uint64_t owner = owner_of(ent + DIST);
    val_ref row;
    CN_TRY(work->fetch(work->fetch_ctx, owner, ent + VEC_ENTRY_BYTES, &row));
    CN_TRY(vec_key_compute(work->query, &row, &work->run, &work->key));
    const uint32_t len = vec_key_encode(&work->key, work->long_key);
    for (uint32_t i = 0; i < 8; i++) work->long_key[len + i] = (uint8_t)(owner >> (56 - 8 * i));
    return put(work, len + 8, ent + VEC_ENTRY_BYTES);
}

/* The group goes to a spool, so the entry sorter can park while the rank sorter runs. */
static cn_status group_collect(struct topk_work *work, const uint8_t *first, const uint8_t *second)
{
    memcpy(work->group, first, work->entry_len);
    CN_TRY(tmp_stream_create(&work->run, TMP_FORWARD, &work->spool));
    work->spool_open = true;
    CN_TRY(tmp_stream_append(&work->spool, (cn_slice){first, work->entry_len}));
    uint8_t ent[FTS_TOPK_ENTRY_MAX];
    memcpy(ent, second, work->entry_len);
    uint64_t size = 1;
    for (bool got = true; got;) {
        if (memcmp(ent, first, DIST) != 0) {
            memcpy(work->pending, ent, work->entry_len);
            work->has_pending = true;
            break;
        }
        size++;
        CN_TRY(tmp_stream_append(&work->spool, (cn_slice){ent, work->entry_len}));
        CN_TRY(source_next(work, ent, &got));
    }
    CN_TRY(tmp_stream_seal(&work->spool));
    CN_TRY(fts_topk_park(&work->best));
    const struct sort_spec spec = {
        .slabs = SORT_SLABS_LONG_MIN, .prefix_len = LONG_PREFIX, .long_keys = true, .limit = UINT64_MAX};
    CN_TRY(sort_open(&work->ranks, &work->run, &spec));
    work->ranks_open = true;
    CN_TRY(tmp_reader_open(&work->spool, &work->spool_reader));
    cn_status status = CN_OK;
    for (uint64_t i = 0; i < size && status == CN_OK; i++) {
        uint32_t got = 0;
        status = tmp_stream_read(&work->spool_reader, ent, work->entry_len, &got);
        if (status == CN_OK && got != work->entry_len) status = CN_ERR_CORRUPT_TEMP;
        if (status == CN_OK) status = rank_add(work, ent);
    }
    tmp_reader_close(&work->spool_reader);
    tmp_stream_drop(&work->spool);
    work->spool_open = false;
    CN_TRY(status);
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
        *owner = owner_of(key.ptr + key.len - 8);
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
    if (work->spool_open) tmp_stream_drop(&work->spool);
    if (work->ranks_open) sort_close(&work->ranks);
    fts_topk_close(&work->best);
    mem_slab_put(work->run.runtime, work->run.account, work->slab);
    topk->work = nullptr;
}
