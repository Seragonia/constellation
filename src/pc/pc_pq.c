/* The priority queue: a heap in one workspace slab, sorted runs as TMP_FORWARD streams with one reader slab each, and a
 * merge of every open run into one when the grant has no slab for another run. Park writes the heap and the runs to an
 * image and gives the slab back; unpark reads the image, drops it, and reopens the runs at their positions. */
#include "pc.h"

#include <string.h>

enum : uint32_t {
    PQ_HEAP_BYTES = 16384,
    PQ_RUNS_MAX = 32,
    PQ_HEAD_STRIDE = PC_ELEM_MAX,
    PQ_IMG_HEAD = 16,
    PQ_IMG_RUN = TMP_SAVED_BYTES + 8 + 8 + 8,
};

struct pc_pq_work {
    uint8_t heap[PQ_HEAP_BYTES];
    uint8_t heads[PQ_RUNS_MAX * PQ_HEAD_STRIDE];
    uint8_t saved[PQ_RUNS_MAX][TMP_SAVED_BYTES];
    uint64_t remaining[PQ_RUNS_MAX];
    uint64_t pos[PQ_RUNS_MAX];
    bool has_head[PQ_RUNS_MAX];
    struct tmp_stream runs[PQ_RUNS_MAX];
    struct tmp_reader readers[PQ_RUNS_MAX];
};
static_assert(sizeof(struct pc_pq_work) <= MEM_SLAB_BYTES);

struct pc_pq_state {
    struct run_ctx *ctx;
    mem_slab work;
    uint32_t elem;
    uint32_t heap_cap;
    uint32_t heap_count;
    uint32_t run_count;
    uint32_t max_runs;
    bool parked;
    uint8_t park_saved[TMP_SAVED_BYTES];
};
static_assert(sizeof(struct pc_pq_state) <= PC_HANDLE_BYTES);

static struct pc_pq_state *pq_of(struct pc_pq *pqs)
{
    return (struct pc_pq_state *)pqs->state;
}

static struct pc_pq_work *pq_work(const struct pc_pq_state *pqs)
{
    return (struct pc_pq_work *)pqs->work.ptr;
}

static uint8_t *pq_head(struct pc_pq_work *work, uint32_t run) /* cppcheck-suppress constParameterPointer */
{
    return work->heads + (size_t)run * PQ_HEAD_STRIDE;
}

static int pq_compare(const struct pc_pq_state *pqs, const uint8_t *left, const uint8_t *right)
{
    return memcmp(left, right, pqs->elem);
}

static void pq_heap_swap(struct pc_pq_state *pqs, uint32_t slot_a, uint32_t slot_b)
{
    uint8_t *heap = pq_work(pqs)->heap;
    uint8_t tmp[PC_ELEM_MAX];
    memcpy(tmp, heap + (size_t)slot_a * pqs->elem, pqs->elem);
    memcpy(heap + (size_t)slot_a * pqs->elem, heap + (size_t)slot_b * pqs->elem, pqs->elem);
    memcpy(heap + (size_t)slot_b * pqs->elem, tmp, pqs->elem);
}

static void pq_heap_insert(struct pc_pq_state *pqs, const uint8_t *elem)
{
    uint8_t *heap = pq_work(pqs)->heap;
    uint32_t idx = pqs->heap_count++;
    memcpy(heap + (size_t)idx * pqs->elem, elem, pqs->elem);
    while (idx > 0) {
        uint32_t parent = (idx - 1) / 2;
        if (pq_compare(pqs, heap + (size_t)parent * pqs->elem, heap + (size_t)idx * pqs->elem) <= 0) break;
        pq_heap_swap(pqs, parent, idx);
        idx = parent;
    }
}

/* Moves the heap's minimum into dst; the heap must not be empty. */
static void pq_heap_pop(struct pc_pq_state *pqs, uint8_t *dst)
{
    uint8_t *heap = pq_work(pqs)->heap;
    memcpy(dst, heap, pqs->elem);
    pqs->heap_count--;
    if (pqs->heap_count == 0) return;
    memcpy(heap, heap + (size_t)pqs->heap_count * pqs->elem, pqs->elem);
    uint32_t idx = 0;
    for (;;) {
        uint32_t child = 2 * idx + 1;
        if (child >= pqs->heap_count) break;
        if (child + 1 < pqs->heap_count &&
            pq_compare(pqs, heap + (size_t)(child + 1) * pqs->elem, heap + (size_t)child * pqs->elem) < 0)
            child++;
        if (pq_compare(pqs, heap + (size_t)idx * pqs->elem, heap + (size_t)child * pqs->elem) <= 0) break;
        pq_heap_swap(pqs, idx, child);
        idx = child;
    }
}

/* Reads exactly n bytes; a stream that ends early is corrupt. Errors go to ctx's error object. */
static cn_status pq_read_bytes(struct run_ctx *ctx, struct tmp_reader *reader, uint8_t *dst, uint64_t n)
{
    uint64_t got = 0;
    while (got < n) {
        uint32_t key_x = 0;
        uint64_t left = n - got;
        uint32_t cap = left < UINT32_MAX ? (uint32_t)left : UINT32_MAX;
        cn_status status = tmp_stream_read(reader, dst + got, cap, &key_x);
        if (status == CN_EOF || (status == CN_OK && key_x == 0)) {
            base_error_set(ctx->error, CN_ERR_CORRUPT_TEMP, 0, "priority queue run ends early");
            return CN_ERR_CORRUPT_TEMP;
        }
        if (status != CN_OK) return status;
        got += key_x;
    }
    return CN_OK;
}

/* Moves run src into slot dst with its reader: the reader points at the stream in its own slot. */
static void pq_move_run(struct pc_pq_work *work, uint32_t dst, uint32_t src)
{
    if (dst == src) return;
    work->runs[dst] = work->runs[src];
    work->readers[dst] = work->readers[src];
    work->readers[dst].stream = &work->runs[dst];
    memcpy(pq_head(work, dst), pq_head(work, src), PQ_HEAD_STRIDE);
    work->remaining[dst] = work->remaining[src];
    work->has_head[dst] = work->has_head[src];
}

/* Closes run r, drops its stream, and fills its slot from the last run. */
static void pq_retire_run(struct pc_pq_state *pqs, uint32_t run)
{
    struct pc_pq_work *work = pq_work(pqs);
    tmp_reader_close(&work->readers[run]);
    tmp_stream_drop(&work->runs[run]);
    uint32_t last = pqs->run_count - 1;
    pq_move_run(work, run, last);
    work->has_head[last] = false;
    pqs->run_count--;
}

/* Moves run r on to its next element, or retires it when none is left. */
static cn_status pq_advance(struct pc_pq_state *pqs, uint32_t run)
{
    struct pc_pq_work *work = pq_work(pqs);
    work->remaining[run]--;
    if (work->remaining[run] == 0) {
        pq_retire_run(pqs, run);
        return CN_OK;
    }
    return pq_read_bytes(pqs->ctx, &work->readers[run], pq_head(work, run), pqs->elem);
}

/* Opens run r's reader at byte pos, skipping what the head already took, and sets its state. */
static cn_status pq_reopen(struct pc_pq_state *pqs, uint32_t run)
{
    struct pc_pq_work *work = pq_work(pqs);
    CN_TRY(tmp_reader_open(&work->runs[run], &work->readers[run]));
    uint8_t skip[PQ_HEAD_STRIDE];
    while (work->readers[run].pos < work->pos[run]) {
        uint64_t left = work->pos[run] - work->readers[run].pos;
        uint32_t chunk = left < PQ_HEAD_STRIDE ? (uint32_t)left : PQ_HEAD_STRIDE;
        cn_status status = pq_read_bytes(pqs->ctx, &work->readers[run], skip, chunk);
        if (status != CN_OK) {
            tmp_reader_close(&work->readers[run]);
            return status;
        }
    }
    return CN_OK;
}

/* Opens the reader of a freshly written run and reads its head. */
static cn_status pq_open_run(struct pc_pq_state *pqs, uint32_t run, uint64_t records)
{
    struct pc_pq_work *work = pq_work(pqs);
    CN_TRY(tmp_reader_open(&work->runs[run], &work->readers[run]));
    work->remaining[run] = records;
    work->has_head[run] = true;
    cn_status status = pq_read_bytes(pqs->ctx, &work->readers[run], pq_head(work, run), pqs->elem);
    if (status != CN_OK) {
        tmp_reader_close(&work->readers[run]);
        work->has_head[run] = false;
        return status;
    }
    work->pos[run] = work->readers[run].pos;
    return CN_OK;
}

/* Writes the heap, in order, as the newest run. A failed write drops the stream, so none stays counted as used. */
static cn_status pq_write_run(struct pc_pq_state *pqs)
{
    struct pc_pq_work *work = pq_work(pqs);
    uint32_t run = pqs->run_count;
    struct tmp_stream *stream = &work->runs[run];
    CN_TRY(tmp_stream_create(pqs->ctx, TMP_FORWARD, stream));
    uint64_t written = 0;
    uint8_t elem[PC_ELEM_MAX];
    cn_status status = CN_OK;
    while (pqs->heap_count > 0 && status == CN_OK) {
        pq_heap_pop(pqs, elem);
        status = tmp_stream_append(stream, (cn_slice){elem, pqs->elem});
        written++;
    }
    if (status == CN_OK) status = tmp_stream_seal(stream);
    if (status == CN_OK) status = pq_open_run(pqs, run, written);
    if (status != CN_OK) {
        tmp_stream_drop(stream);
        return status;
    }
    pqs->run_count++;
    return CN_OK;
}

/* Merges every open run into one: the output stream's tail is the one slab the merge adds. */
static cn_status pq_merge_all(struct pc_pq_state *pqs)
{
    struct pc_pq_work *work = pq_work(pqs);
    struct tmp_stream out;
    CN_TRY(tmp_stream_create(pqs->ctx, TMP_FORWARD, &out));
    uint64_t total = 0;
    uint8_t elem[PC_ELEM_MAX];
    cn_status status = CN_OK;
    while (pqs->run_count > 0 && status == CN_OK) {
        uint32_t best = 0;
        for (uint32_t run = 1; run < pqs->run_count; run++)
            if (pq_compare(pqs, pq_head(work, run), pq_head(work, best)) < 0) best = run;
        memcpy(elem, pq_head(work, best), pqs->elem);
        status = tmp_stream_append(&out, (cn_slice){elem, pqs->elem});
        total++;
        if (status == CN_OK) status = pq_advance(pqs, best);
    }
    if (status == CN_OK) status = tmp_stream_seal(&out);
    if (status != CN_OK) {
        tmp_stream_drop(&out);
        return status;
    }
    /* Every old run is retired, so slot 0 is free for the merged run. */
    work->runs[0] = out;
    status = pq_open_run(pqs, 0, total);
    if (status != CN_OK) {
        tmp_stream_drop(&work->runs[0]);
        return status;
    }
    pqs->run_count = 1;
    return CN_OK;
}

cn_status pc_pq_open(struct pc_pq *pqs, struct run_ctx *ctx, uint32_t elem_size, uint32_t slabs)
{
    CN_ASSERT(elem_size >= 1 && elem_size <= PC_ELEM_MAX && slabs >= 4 && ctx->temp != nullptr);
    memset(pqs, 0, sizeof(*pqs));
    struct pc_pq_state *state = pq_of(pqs);
    cn_status status = mem_slab_get(ctx->runtime, ctx->account, &state->work);
    if (status != CN_OK) return status == CN_ERR_NO_GRANT ? CN_ERR_INTERNAL : status;
    memset(state->work.ptr, 0, MEM_SLAB_BYTES);
    state->ctx = ctx;
    state->elem = elem_size;
    state->heap_cap = PQ_HEAP_BYTES / elem_size;
    state->max_runs = slabs - 2 < PQ_RUNS_MAX ? slabs - 2 : PQ_RUNS_MAX;
    return CN_OK;
}

cn_status pc_pq_push(struct pc_pq *pqs, const void *elem)
{
    struct pc_pq_state *state = pq_of(pqs);
    CN_ASSERT(!state->parked);
    if (state->heap_count == state->heap_cap) {
        if (state->run_count == state->max_runs) CN_TRY(pq_merge_all(state));
        CN_TRY(pq_write_run(state));
    }
    pq_heap_insert(state, elem);
    return CN_OK;
}

/* The least head or heap top; the heap wins ties, so equal elements leave the heap first. */
cn_status pc_pq_pop_min(struct pc_pq *pqs, void *elem)
{
    struct pc_pq_state *state = pq_of(pqs);
    CN_ASSERT(!state->parked);
    struct pc_pq_work *work = pq_work(state);
    bool in_heap = state->heap_count > 0;
    int64_t best = -1;
    for (uint32_t run = 0; run < state->run_count; run++) {
        if (!work->has_head[run]) continue;
        if (best < 0) {
            if (!in_heap || pq_compare(state, pq_head(work, run), work->heap) < 0) best = run;
        } else if (pq_compare(state, pq_head(work, run), pq_head(work, (uint32_t)best)) < 0) {
            best = run;
        }
    }
    if (best < 0 && !in_heap) return CN_EOF;
    if (best < 0 || (in_heap && pq_compare(state, work->heap, pq_head(work, (uint32_t)best)) <= 0)) {
        pq_heap_pop(state, elem);
        return CN_OK;
    }
    memcpy(elem, pq_head(work, (uint32_t)best), state->elem);
    return pq_advance(state, (uint32_t)best);
}

/* Reads the image's records into the workspace: its counts, the heap, and each run's saved form, position, remaining
 * count and head. The caller decides what to do with the streams. */
static cn_status pq_image_read(const struct pc_pq_state *pqs, struct tmp_reader *reader, struct run_ctx *ctx,
                               uint32_t *heap_n, uint32_t *run_n)
{
    struct pc_pq_work *work = pq_work(pqs);
    uint8_t head[PQ_IMG_HEAD];
    CN_TRY(pq_read_bytes(ctx, reader, head, PQ_IMG_HEAD));
    uint64_t heaps = 0, runs = 0;
    for (uint32_t idx = 0; idx < 8; idx++) {
        heaps |= (uint64_t)head[idx] << (8 * idx);
        runs |= (uint64_t)head[8 + idx] << (8 * idx);
    }
    if (heaps > pqs->heap_cap || runs > pqs->max_runs) {
        base_error_set(ctx->error, CN_ERR_CORRUPT_TEMP, 0, "priority queue image does not decode");
        return CN_ERR_CORRUPT_TEMP;
    }
    for (uint32_t run = 0; run < runs; run++) {
        uint8_t rec[PQ_IMG_RUN];
        CN_TRY(pq_read_bytes(ctx, reader, rec, PQ_IMG_RUN));
        memcpy(work->saved[run], rec, TMP_SAVED_BYTES);
        uint64_t remaining = 0, pos = 0;
        for (uint32_t idx = 0; idx < 8; idx++) {
            remaining |= (uint64_t)rec[TMP_SAVED_BYTES + idx] << (8 * idx);
            pos |= (uint64_t)rec[TMP_SAVED_BYTES + 8 + idx] << (8 * idx);
        }
        work->remaining[run] = remaining;
        work->pos[run] = pos;
        work->has_head[run] = rec[TMP_SAVED_BYTES + 16] == 1;
        CN_TRY(pq_read_bytes(ctx, reader, pq_head(work, run), pqs->elem));
    }
    CN_TRY(pq_read_bytes(ctx, reader, work->heap, heaps * pqs->elem));
    *heap_n = (uint32_t)heaps;
    *run_n = (uint32_t)runs;
    return CN_OK;
}

/* Gives the handle's runs back from their saved forms: each stream loads, and each reader reopens at its position. */
static cn_status pq_runs_load(struct pc_pq_state *pqs, uint32_t n)
{
    struct pc_pq_work *work = pq_work(pqs);
    for (uint32_t run = 0; run < n; run++) {
        cn_status status = tmp_stream_load(pqs->ctx, work->saved[run], &work->runs[run]);
        if (status == CN_OK && work->has_head[run]) status = pq_reopen(pqs, run);
        if (status != CN_OK) {
            for (uint32_t kx = 0; kx < run; kx++) {
                if (work->has_head[kx]) tmp_reader_close(&work->readers[kx]);
                tmp_stream_drop(&work->runs[kx]);
            }
            return status;
        }
    }
    return CN_OK;
}

cn_status pc_pq_park(struct pc_pq *pqs)
{
    struct pc_pq_state *state = pq_of(pqs);
    if (state->parked) return CN_OK;
    struct pc_pq_work *work = pq_work(state);
    for (uint32_t run = 0; run < state->run_count; run++) {
        work->pos[run] = work->readers[run].pos;
        tmp_reader_close(&work->readers[run]);
        tmp_stream_save(&work->runs[run], work->saved[run]);
    }
    struct tmp_stream image;
    cn_status status = tmp_stream_create(state->ctx, TMP_FORWARD, &image);
    uint8_t head[PQ_IMG_HEAD] = {0};
    for (uint32_t idx = 0; idx < 8; idx++) {
        head[idx] = (uint8_t)((uint64_t)state->heap_count >> (8 * idx));
        head[8 + idx] = (uint8_t)((uint64_t)state->run_count >> (8 * idx));
    }
    if (status == CN_OK) status = tmp_stream_append(&image, (cn_slice){head, PQ_IMG_HEAD});
    for (uint32_t run = 0; run < state->run_count && status == CN_OK; run++) {
        uint8_t rec[PQ_IMG_RUN] = {0};
        memcpy(rec, work->saved[run], TMP_SAVED_BYTES);
        for (uint32_t idx = 0; idx < 8; idx++) {
            rec[TMP_SAVED_BYTES + idx] = (uint8_t)(work->remaining[run] >> (8 * idx));
            rec[TMP_SAVED_BYTES + 8 + idx] = (uint8_t)(work->pos[run] >> (8 * idx));
        }
        rec[TMP_SAVED_BYTES + 16] = work->has_head[run];
        status = tmp_stream_append(&image, (cn_slice){rec, PQ_IMG_RUN});
        if (status == CN_OK) status = tmp_stream_append(&image, (cn_slice){pq_head(work, run), state->elem});
    }
    if (status == CN_OK && state->heap_count > 0)
        status = tmp_stream_append(&image, (cn_slice){work->heap, (size_t)state->heap_count * state->elem});
    if (status == CN_OK) status = tmp_stream_seal(&image);
    if (status != CN_OK) {
        tmp_stream_drop(&image);
        /* The runs come back from their saved forms, so the queue still holds them. */
        cn_status restored = pq_runs_load(state, state->run_count);
        return restored == CN_OK ? status : restored;
    }
    tmp_stream_save(&image, state->park_saved);
    mem_slab_put(state->ctx->runtime, state->ctx->account, state->work);
    state->work = (mem_slab){nullptr};
    state->parked = true;
    return CN_OK;
}

/* Reads the image back into a slab of the grant. The image is dropped only once every record has been read. */
cn_status pc_pq_unpark(struct pc_pq *pqs, uint32_t slabs)
{
    struct pc_pq_state *state = pq_of(pqs);
    CN_ASSERT(state->parked && slabs >= 4);
    cn_status status = mem_slab_get(state->ctx->runtime, state->ctx->account, &state->work);
    if (status != CN_OK) return status == CN_ERR_NO_GRANT ? CN_ERR_INTERNAL : status;
    memset(state->work.ptr, 0, MEM_SLAB_BYTES);
    state->max_runs = slabs - 2 < PQ_RUNS_MAX ? slabs - 2 : PQ_RUNS_MAX;
    struct tmp_stream image;
    status = tmp_stream_load(state->ctx, state->park_saved, &image);
    struct tmp_reader reader;
    if (status == CN_OK) status = tmp_reader_open(&image, &reader);
    uint32_t heap_n = 0, run_n = 0;
    if (status == CN_OK) {
        status = pq_image_read(state, &reader, state->ctx, &heap_n, &run_n);
        tmp_reader_close(&reader);
    }
    if (status != CN_OK) {
        mem_slab_put(state->ctx->runtime, state->ctx->account, state->work);
        state->work = (mem_slab){nullptr};
        return status;
    }
    tmp_stream_drop(&image);
    state->heap_count = heap_n;
    state->run_count = run_n;
    status = pq_runs_load(state, run_n);
    if (status != CN_OK) {
        /* The image is gone and the runs it named are no longer held: the statement fails with the error. */
        mem_slab_put(state->ctx->runtime, state->ctx->account, state->work);
        state->work = (mem_slab){nullptr};
        state->heap_count = 0;
        state->run_count = 0;
        state->parked = false;
        return status;
    }
    state->parked = false;
    return CN_OK;
}

void pc_pq_close(struct pc_pq *pqs)
{
    struct pc_pq_state *state = pq_of(pqs);
    if (state->ctx == nullptr) return;
    struct run_ctx quiet = *state->ctx;
    quiet.error = nullptr;
    if (state->parked) {
        /* Cleanup reads the image through a slab, and drops the image and every run it names. */
        if (state->work.ptr == nullptr && mem_slab_get(state->ctx->runtime, state->ctx->account, &state->work) == CN_OK)
            memset(state->work.ptr, 0, MEM_SLAB_BYTES);
        if (state->work.ptr != nullptr) {
            struct tmp_stream image;
            struct run_ctx *saved_ctx = state->ctx;
            state->ctx = &quiet;
            if (tmp_stream_load(&quiet, state->park_saved, &image) == CN_OK) {
                struct tmp_reader reader;
                uint32_t heap_n = 0, run_n = 0;
                bool read = tmp_reader_open(&image, &reader) == CN_OK &&
                            pq_image_read(state, &reader, &quiet, &heap_n, &run_n) == CN_OK;
                tmp_reader_close(&reader);
                tmp_stream_drop(&image);
                if (read) {
                    struct pc_pq_work *work = pq_work(state);
                    for (uint32_t run = 0; run < run_n; run++) {
                        if (tmp_stream_load(&quiet, work->saved[run], &work->runs[run]) == CN_OK)
                            tmp_stream_drop(&work->runs[run]);
                    }
                }
            }
            state->ctx = saved_ctx;
        } else {
            struct tmp_stream image;
            if (tmp_stream_load(&quiet, state->park_saved, &image) == CN_OK) tmp_stream_drop(&image);
        }
    } else if (state->work.ptr != nullptr) {
        struct pc_pq_work *work = pq_work(state);
        for (uint32_t run = state->run_count; run-- > 0;) {
            tmp_reader_close(&work->readers[run]);
            tmp_stream_drop(&work->runs[run]);
        }
    }
    if (state->work.ptr != nullptr) mem_slab_put(state->ctx->runtime, state->ctx->account, state->work);
    memset(state, 0, sizeof(*state));
}
