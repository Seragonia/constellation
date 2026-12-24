/* Temp streams: a chain of extents written from the tail slab, and read through readers, read_at and the index. */
#include "tmp_internal.h"

/* Seeded with the stream and the ordinal, written once each, so whatever else the extent's place holds fails. */
static uint32_t tmp_extent_crc(const uint8_t *bytes, uint64_t stream_id, uint64_t ordinal)
{
    uint8_t seed[16];
    base_wcursor cur = {seed, seed + sizeof(seed)};
    bool written = base_wr_u64le(&cur, stream_id) && base_wr_u64le(&cur, ordinal);
    CN_ASSERT(written);
    return base_crc32c(base_crc32c(0, seed, sizeof(seed)), bytes + 4, TMP_EXTENT_BYTES - 4);
}

static uint64_t tmp_min(uint64_t left, uint64_t right)
{
    return left < right ? left : right;
}

/* The oldest readable byte. It is capped at the length, because the last extent, freed at the end of a sealed stream,
 * is only partly payload. */
static uint64_t tmp_retained(const struct tmp_stream *stream)
{
    return tmp_min(stream->released * TMP_PAYLOAD_BYTES, stream->length);
}

/* Every call returns early once status is set, so this keeps the first write error. */
static cn_status tmp_fail(struct tmp_stream *stream, cn_status status)
{
    stream->status = status;
    return status;
}

/* Of the errors that leave the stream as it was, only a full temp space is kept. */
static cn_status tmp_keep(struct tmp_stream *stream, cn_status status)
{
    return status == CN_ERR_TEMP_FULL ? tmp_fail(stream, status) : status;
}

static cn_status tmp_slab_take(struct tmp_stream *stream, mem_slab *slab)
{
    if (slab->ptr != nullptr) return CN_OK;
    return mem_slab_get(stream->ctx.temp->runtime, stream->ctx.account, slab);
}

static void tmp_slab_put(struct tmp_stream *stream, mem_slab *slab)
{
    if (slab->ptr != nullptr) mem_slab_put(stream->ctx.temp->runtime, stream->ctx.account, *slab);
    slab->ptr = nullptr;
}

cn_status tmp_stream_create(struct run_ctx *ctx, enum tmp_mode mode, struct tmp_stream *stream)
{
    CN_ASSERT(ctx->temp != nullptr && mode <= TMP_FORWARD);
    *stream = (struct tmp_stream){.ctx = *ctx,
                                  .cache = {.ordinal = UINT32_MAX},
                                  .id = tmp_space_new_id(ctx->temp),
                                  .tail_extent = TMP_NONE,
                                  .mode = mode};
    return CN_OK;
}

/* Fill one half while the other is on the port. Requests and their buffers live until the last completion. */
enum : uint32_t { TMP_HALF = TMP_DEPTH / 2 };

struct tmp_batch {
    mem_slab slabs[TMP_DEPTH];
    uint64_t extents[TMP_HALF];
    os_io req[TMP_HALF];
    os_io *list[TMP_HALF];
    uint64_t first;
    uint64_t spare;
    uint32_t reserved;
    uint32_t pending;
    uint32_t filled;
    uint32_t start;
    uint32_t half; /* slabs in each half: TMP_HALF for a writer, fewer for a reader that holds less */
    bool grew;
};

static struct tmp_batch *tmp_batch_take(struct tmp_stream *stream, mem_slab *current, bool grow, uint32_t half)
{
    mem_runtime *rt = stream->ctx.temp->runtime;
    mem_account account = stream->ctx.account;
    if (grow && (account < MEM_ACC_FIRST_DYNAMIC || !mem_grant_grow(rt, account, TMP_DEPTH))) return nullptr;
    mem_slab meta;
    if (mem_slab_get(rt, account, &meta) == CN_OK) {
        struct tmp_batch *batch = meta.ptr;
        *batch = (struct tmp_batch){.grew = grow, .first = TMP_NONE, .half = half};
        for (uint32_t i = 1; i < 2 * half; i++) {
            mem_slab slab;
            if (mem_slab_get(rt, account, &slab) != CN_OK) {
                while (--i) mem_slab_put(rt, account, batch->slabs[i]);
                mem_slab_put(rt, account, meta);
                goto refused;
            }
            // The free stack of the arena often hands back a contiguous range in reverse order.
            uint32_t j = i;
            while (j > 1 && (uintptr_t)batch->slabs[j - 1].ptr > (uintptr_t)slab.ptr) {
                batch->slabs[j] = batch->slabs[j - 1];
                j--;
            }
            batch->slabs[j] = slab;
        }
        batch->slabs[0] = *current;
        return batch;
    }
refused:
    if (grow) (void)mem_grant_shrink(rt, account, TMP_DEPTH);
    return nullptr;
}

void tmp_stream_buffer(struct tmp_stream *stream)
{
    CN_ASSERT(!stream->writer && !stream->length);
    if (tmp_slab_take(stream, &stream->tail) == CN_OK)
        stream->writer = tmp_batch_take(stream, &stream->tail, false, TMP_HALF);
}

void tmp_reader_buffer(struct tmp_reader *reader, uint32_t slabs)
{
    CN_ASSERT(slabs >= 2 && slabs <= TMP_DEPTH && (slabs & (slabs - 1)) == 0);
    if (reader->stream->sealed && reader->stream->completed >= slabs / 2)
        reader->ahead = tmp_batch_take(reader->stream, &reader->window.slab, false, slabs / 2);
}

static cn_status tmp_batch_wait(struct tmp_stream *stream, struct tmp_batch *batch)
{
    if (!batch->pending) return CN_OK;
    sch_wait_io_many(stream->ctx.temp->sch, batch->list, batch->pending);
    uint32_t n = batch->pending;
    batch->pending = 0;
    for (uint32_t i = 0; i < n; i++) {
        const os_io *req = batch->list[i];
        if (req->status != CN_OK) {
            cn_status status = req->status == CN_ERR_CORRUPT_TRUNCATED ? CN_ERR_CORRUPT_TEMP : req->status;
            return base_error_set(stream->ctx.error, status, 0,
                                  req->op == OS_IO_READ ? "temp read failed" : "temp write failed");
        }
    }
    return CN_OK;
}

static void tmp_join(struct tmp_stream *stream, struct tmp_batch *batch)
{
    if (batch && batch->pending) sch_wait_io_many(stream->ctx.temp->sch, batch->list, batch->pending);
}

static void tmp_batch_put(struct tmp_stream *stream, struct tmp_batch **slot, mem_slab *current)
{
    struct tmp_batch *batch = *slot;
    if (!batch) return;
    struct tmp_space *space = stream->ctx.temp;
    tmp_join(stream, batch);
    while (batch->reserved) tmp_extent_give(space, batch->spare + --batch->reserved);
    for (uint32_t i = 1; i < TMP_DEPTH; i++) tmp_slab_put(stream, &batch->slabs[i]);
    *current = batch->slabs[0];
    bool grew = batch->grew;
    mem_slab_put(space->runtime, stream->ctx.account, (mem_slab){batch});
    if (grew) (void)mem_grant_shrink(space->runtime, stream->ctx.account, TMP_DEPTH);
    *slot = nullptr;
}

static cn_status tmp_submit(struct tmp_stream *stream, struct tmp_batch *batch, uint8_t op, uint32_t start, uint32_t n)
{
    uint32_t count = 0;
    for (uint32_t i = 0; i < n;) {
        uint32_t end = i + 1;
        while (end < n && batch->extents[end] == batch->extents[end - 1] + 1 &&
               (uintptr_t)batch->slabs[start + end].ptr ==
                   (uintptr_t)batch->slabs[start + end - 1].ptr + TMP_EXTENT_BYTES)
            end++;
        batch->req[count] = (os_io){.file = stream->ctx.temp->file,
                                    .op = op,
                                    .buf = batch->slabs[start + i].ptr,
                                    .offset = batch->extents[i] * TMP_EXTENT_BYTES,
                                    .len = (end - i) * TMP_EXTENT_BYTES};
        batch->list[count] = &batch->req[count];
        count++;
        i = end;
    }
    cn_status status = os_io_submit(batch->list, count);
    if (status != CN_OK)
        return base_error_set(stream->ctx.error, status, 0,
                              op == OS_IO_READ ? "temp read failed" : "temp write failed");
    base_obs_add(op == OS_IO_READ ? BASE_OBS_TEMP_READ : BASE_OBS_TEMP_WRITTEN, n * TMP_EXTENT_BYTES);
    batch->pending = count;
    return CN_OK;
}

static cn_status tmp_write_batch(struct tmp_stream *stream, bool drain)
{
    struct tmp_batch *batch = stream->writer;
    if (!batch) return CN_OK;
    CN_TRY(tmp_fail(stream, tmp_batch_wait(stream, batch)));
    if (batch->filled) {
        CN_TRY(tmp_fail(stream, tmp_submit(stream, batch, OS_IO_WRITE, batch->start, batch->filled)));
        batch->start += batch->filled;
        batch->filled = 0;
        if (batch->start == TMP_DEPTH) batch->start = 0;
    }
    if (drain) CN_TRY(tmp_fail(stream, tmp_batch_wait(stream, batch)));
    return CN_OK;
}

static cn_status tmp_next_extent(struct tmp_stream *stream, uint64_t *extent)
{
    struct tmp_batch *batch = stream->writer;
    if (!batch) return tmp_extent_take(stream->ctx.temp, stream->ctx.error, extent);
    if (batch->reserved) {
        batch->reserved--;
        *extent = batch->spare++;
        return CN_OK;
    }
    CN_TRY(tmp_extent_group(stream->ctx.temp, stream->ctx.error, extent, &batch->reserved));
    batch->spare = *extent + 1;
    return CN_OK;
}

static cn_status tmp_tail_write(struct tmp_stream *stream, uint64_t next)
{
    uint8_t *bytes = stream->tail.ptr;
    base_wcursor cur = {bytes + 4, bytes + TMP_HEADER_BYTES};
    bool written = base_wr_u32le(&cur, 0) && base_wr_u64le(&cur, next);
    cur = (base_wcursor){bytes, bytes + 4};
    written = written && base_wr_u32le(&cur, tmp_extent_crc(bytes, stream->id, stream->completed));
    CN_ASSERT(written);
    if (!stream->writer)
        CN_TRY(tmp_fail(stream,
                        tmp_extent_io(stream->ctx.temp, stream->ctx.error, OS_IO_WRITE, stream->tail_extent, bytes)));
    return tmp_keep(stream, tmp_index_add(stream, stream->completed, stream->tail_extent));
}

/* The tail extent is complete: it is written and indexed, and a new extent becomes the tail unless last is set. */
static cn_status tmp_tail_flush(struct tmp_stream *stream, bool last)
{
    struct tmp_space *space = stream->ctx.temp;
    if (!last && stream->grows && stream->completed == 1 && !stream->writer && stream->ctx.runtime)
        stream->writer = tmp_batch_take(stream, &stream->tail, true, TMP_HALF);
    uint64_t next = TMP_NONE;
    cn_status status = last ? CN_OK : tmp_keep(stream, tmp_next_extent(stream, &next));
    if (status == CN_OK) status = tmp_tail_write(stream, next);
    if (status != CN_OK) {
        tmp_join(stream, stream->writer);
        if (next != TMP_NONE) tmp_extent_give(space, next);
        return status;
    }
    struct tmp_batch *batch = stream->writer;
    if (batch) batch->extents[batch->filled++] = stream->tail_extent;
    stream->completed++;
    stream->tail_extent = next;
    if (batch) {
        if (last || (batch->start + batch->filled) % TMP_HALF == 0) CN_TRY(tmp_write_batch(stream, last));
        stream->tail = batch->slabs[batch->start + batch->filled];
    }
    return CN_OK;
}

cn_status tmp_stream_append(struct tmp_stream *stream, cn_slice bytes)
{
    CN_ASSERT(!stream->sealed);
    CN_TRY(stream->status);
    uint64_t length = stream->length, completed = stream->completed;
    for (uint64_t done = 0; done < bytes.len;) {
        uint64_t in_tail = stream->length - stream->completed * TMP_PAYLOAD_BYTES;
        cn_status status = CN_OK;
        if (stream->tail_extent == TMP_NONE) {
            CN_TRY(tmp_slab_take(stream, &stream->tail));
            status = tmp_keep(stream, tmp_next_extent(stream, &stream->tail_extent));
        } else if (in_tail == TMP_PAYLOAD_BYTES) {
            status = tmp_tail_flush(stream, false);
            in_tail = 0;
        }
        if (status != CN_OK) {
            // The bytes of this call are taken back while none of their extents is complete; after that, the error
            // stays.
            if (stream->completed != completed) return tmp_fail(stream, status);
            stream->length = length;
            return status;
        }
        uint64_t chunk = tmp_min(bytes.len - done, TMP_PAYLOAD_BYTES - in_tail);
        memcpy((uint8_t *)stream->tail.ptr + TMP_HEADER_BYTES + in_tail, bytes.ptr + done, chunk);
        stream->length += chunk;
        done += chunk;
    }
    return CN_OK;
}

cn_status tmp_stream_seal(struct tmp_stream *stream)
{
    CN_ASSERT(!stream->sealed);
    CN_TRY(stream->status);
    if (stream->tail_extent != TMP_NONE) {
        uint64_t in_tail = stream->length - stream->completed * TMP_PAYLOAD_BYTES;
        memset((uint8_t *)stream->tail.ptr + TMP_HEADER_BYTES + in_tail, 0, TMP_PAYLOAD_BYTES - in_tail);
        CN_TRY(tmp_tail_flush(stream, true));
    }
    tmp_batch_put(stream, &stream->writer, &stream->tail);
    tmp_slab_put(stream, &stream->tail);
    stream->sealed = true;
    return CN_OK;
}

static cn_status tmp_prefetch(struct tmp_stream *stream, struct tmp_batch *batch, uint32_t start, uint64_t first)
{
    uint32_t n = (uint32_t)tmp_min(batch->half, stream->completed - first);
    for (uint32_t i = 0; i < n; i++) {
        CN_TRY(tmp_index_get(stream, first + i, &batch->extents[i]));
        if (batch->extents[i] == TMP_NONE)
            return base_error_set(stream->ctx.error, CN_ERR_CORRUPT_TEMP, 0, "temp index entry missing");
    }
    return tmp_submit(stream, batch, OS_IO_READ, start, n);
}

/* Reads extent ordinal into the window, through the link from the extent before it when the window holds that one. */
static cn_status tmp_window_load(struct tmp_stream *stream, struct tmp_window *window, uint64_t ordinal,
                                 struct tmp_batch *batch)
{
    uint64_t extent = window->ordinal != UINT32_MAX && window->ordinal + 1 == ordinal ? window->next : TMP_NONE;
    window->ordinal = UINT32_MAX;
    if (batch) {
        if (ordinal < batch->first || ordinal >= batch->first + batch->filled) {
            bool sequential = batch->pending && ordinal == batch->first + batch->filled;
            uint32_t start = batch->start ^ batch->half;
            batch->first = TMP_NONE;
            batch->filled = 0;
            CN_TRY(tmp_batch_wait(stream, batch));
            if (!sequential) {
                CN_TRY(tmp_prefetch(stream, batch, start, ordinal));
                CN_TRY(tmp_batch_wait(stream, batch));
            }
            batch->start = start;
            batch->filled = (uint32_t)tmp_min(batch->half, stream->completed - ordinal);
            batch->first = ordinal;
            if (ordinal + batch->filled < stream->completed)
                CN_TRY(tmp_prefetch(stream, batch, start ^ batch->half, ordinal + batch->filled));
        }
        window->slab = batch->slabs[batch->start + (uint32_t)(ordinal - batch->first)];
    } else {
        CN_TRY(tmp_write_batch(stream, true));
        if (extent == TMP_NONE) CN_TRY(tmp_index_get(stream, ordinal, &extent));
        if (extent == TMP_NONE)
            return base_error_set(stream->ctx.error, CN_ERR_CORRUPT_TEMP, 0, "temp index entry missing");
        CN_TRY(tmp_extent_io(stream->ctx.temp, stream->ctx.error, OS_IO_READ, extent, window->slab.ptr));
    }
    uint8_t *bytes = window->slab.ptr;
    base_cursor cur = {bytes, bytes + TMP_HEADER_BYTES};
    uint32_t crc = 0, zero = 0;
    uint64_t next = 0;
    bool decoded = base_rd_u32le(&cur, &crc) && base_rd_u32le(&cur, &zero) && base_rd_u64le(&cur, &next);
    if (!decoded || crc != tmp_extent_crc(bytes, stream->id, ordinal)) {
        if (batch) {
            tmp_join(stream, batch);
            batch->first = TMP_NONE;
            batch->filled = 0;
        }
        return base_error_set(stream->ctx.error, CN_ERR_CORRUPT_TEMP, 0, "temp extent failed its checksum");
    }
    static_assert(TMP_FILE_EXTENTS_MAX < UINT32_MAX);
    window->ordinal = (uint32_t)ordinal;
    window->next = (uint32_t)next;
    return CN_OK;
}

static cn_status tmp_copy(struct tmp_stream *stream, struct tmp_window *window, struct tmp_batch *batch,
                          uint64_t offset, uint8_t *dst, uint32_t want)
{
    for (uint32_t done = 0; done < want;) {
        uint64_t ordinal = offset / TMP_PAYLOAD_BYTES;
        uint64_t within = offset % TMP_PAYLOAD_BYTES;
        const uint8_t *bytes = stream->tail.ptr;
        if (ordinal < stream->completed) {
            CN_TRY(tmp_slab_take(stream, &window->slab));
            if (window->ordinal != ordinal) CN_TRY(tmp_window_load(stream, window, ordinal, batch));
            bytes = window->slab.ptr;
        }
        uint32_t chunk = (uint32_t)tmp_min(want - done, TMP_PAYLOAD_BYTES - within);
        memcpy(dst + done, bytes + TMP_HEADER_BYTES + within, chunk);
        done += chunk;
        offset += chunk;
    }
    return CN_OK;
}

/* Frees the written extents below ordinal target in order: first the entry, then retained, then the extent. A failure
 * changes nothing, so a later call tries again. */
static cn_status tmp_release_to(struct tmp_stream *stream, uint64_t target)
{
    if (target > stream->released && stream->writer) CN_TRY(tmp_write_batch(stream, true));
    while (stream->released < tmp_min(target, stream->completed)) {
        uint64_t extent = 0;
        CN_TRY(tmp_index_release(stream, stream->released, &extent));
        stream->released++;
        tmp_extent_give(stream->ctx.temp, extent);
    }
    return CN_OK;
}

cn_status tmp_reader_open(struct tmp_stream *stream, struct tmp_reader *reader)
{
    *reader = (struct tmp_reader){.stream = stream, .window = {.ordinal = UINT32_MAX}, .pos = tmp_retained(stream)};
    if (!stream->completed && stream->tail.ptr) return CN_OK;
    return tmp_slab_take(stream, &reader->window.slab);
}

void tmp_reader_close(struct tmp_reader *reader)
{
    // A dropped stream is zeroed: its account is gone, so the window slab could not go back.
    CN_ASSERT(reader->stream == nullptr || reader->stream->ctx.temp != nullptr);
    if (reader->stream != nullptr) {
        tmp_batch_put(reader->stream, &reader->ahead, &reader->window.slab);
        tmp_slab_put(reader->stream, &reader->window.slab);
    }
    *reader = (struct tmp_reader){0};
}

cn_status tmp_stream_read(struct tmp_reader *reader, uint8_t *dst, uint32_t cap, uint32_t *n)
{
    *n = 0;
    struct tmp_stream *stream = reader->stream;
    CN_ASSERT(reader->pos >= tmp_retained(stream));
    CN_TRY(stream->status);
    bool ended = stream->sealed && reader->pos == stream->length;
    // Frees first what the earlier reads finished, so a failure leaves this read undone.
    if (stream->mode == TMP_FORWARD) {
        cn_status status = tmp_release_to(stream, ended ? stream->completed : reader->pos / TMP_PAYLOAD_BYTES);
        if (status != CN_OK) {
            tmp_join(stream, reader->ahead);
            return status;
        }
    }
    uint32_t want = (uint32_t)tmp_min(cap, stream->length - reader->pos);
    CN_TRY(tmp_copy(stream, &reader->window, reader->ahead, reader->pos, dst, want));
    reader->pos += want;
    *n = want;
    return want == 0 && ended ? CN_EOF : CN_OK;
}

cn_slice tmp_reader_view(const struct tmp_reader *reader)
{
    uint64_t within = reader->pos % TMP_PAYLOAD_BYTES;
    if (reader->window.ordinal != reader->pos / TMP_PAYLOAD_BYTES) return (cn_slice){0};
    return (cn_slice){(uint8_t *)reader->window.slab.ptr + TMP_HEADER_BYTES + within,
                      tmp_min(reader->stream->length - reader->pos, TMP_PAYLOAD_BYTES - within)};
}

void tmp_reader_skip_to(struct tmp_reader *reader, uint64_t pos)
{
    CN_ASSERT(pos >= reader->pos && pos <= reader->stream->length);
    tmp_join(reader->stream, reader->ahead);
    reader->pos = pos;
}

cn_status tmp_stream_read_at(struct tmp_stream *stream, uint64_t offset, uint8_t *dst, uint32_t cap, uint32_t *n)
{
    *n = 0;
    CN_ASSERT(offset >= tmp_retained(stream) && offset <= stream->length);
    CN_TRY(stream->status);
    uint32_t want = (uint32_t)tmp_min(cap, stream->length - offset);
    CN_TRY(tmp_copy(stream, &stream->cache, nullptr, offset, dst, want));
    *n = want;
    return CN_OK;
}

cn_status tmp_stream_read_exact(struct tmp_stream *stream, uint64_t offset, uint8_t *dst, uint32_t n)
{
    uint32_t got = 0;
    CN_TRY(tmp_stream_read_at(stream, offset, dst, n, &got));
    return got == n ? CN_OK : CN_ERR_CORRUPT_TEMP;
}

void tmp_stream_release_below(struct tmp_stream *stream, uint64_t offset)
{
    CN_ASSERT(stream->mode == TMP_FORWARD && offset <= stream->length);
    if (stream->status != CN_OK) return;
    // A release that fails changes nothing and returns nothing, and the next read or drop meets the fault itself.
    struct base_error *error = stream->ctx.error;
    stream->ctx.error = nullptr;
    (void)tmp_release_to(stream, offset / TMP_PAYLOAD_BYTES);
    stream->ctx.error = error;
}

cn_status tmp_stream_rewind(struct tmp_reader *reader)
{
    CN_ASSERT(reader->stream->released == 0);
    reader->pos = 0;
    return reader->stream->status;
}

void tmp_stream_drop(struct tmp_stream *stream)
{
    struct tmp_space *space = stream->ctx.temp;
    if (space == nullptr) return;
    tmp_batch_put(stream, &stream->writer, &stream->tail);
    if (stream->tail_extent != TMP_NONE) tmp_extent_give(space, stream->tail_extent);
    tmp_index_free(stream);
    tmp_slab_put(stream, &stream->tail);
    tmp_slab_put(stream, &stream->cache.slab);
    *stream = (struct tmp_stream){0};
}

void tmp_stream_save(struct tmp_stream *stream, uint8_t out[TMP_SAVED_BYTES])
{
    CN_ASSERT(stream->sealed && stream->status == CN_OK);
    base_wcursor cur = {out, out + TMP_SAVED_BYTES};
    bool written = base_wr_u64le(&cur, stream->id) && base_wr_u64le(&cur, stream->length) &&
                   base_wr_u64le(&cur, stream->released) && base_wr_u64le(&cur, stream->completed);
    for (uint32_t i = 0; i < TMP_ROOT_ENTRIES; i++) written = written && base_wr_u64le(&cur, stream->root[i]);
    written = written && base_wr_u8(&cur, stream->height) && base_wr_u8(&cur, stream->mode) && base_wr_u8(&cur, 1);
    while (written && base_wcursor_remaining(&cur) > 0) written = base_wr_u8(&cur, 0);
    CN_ASSERT(written);
    tmp_slab_put(stream, &stream->cache.slab);
    *stream = (struct tmp_stream){0};
}

/* Why a loaded stream is not what tmp_stream_save writes, or nullptr. */
static const char *tmp_saved_refusal(const struct tmp_stream *stream, uint8_t sealed, bool padded)
{
    uint64_t extents = stream->length / TMP_PAYLOAD_BYTES + (stream->length % TMP_PAYLOAD_BYTES != 0);
    if (sealed != 1) return "saved temp stream not sealed";
    if (!padded) return "saved temp stream with a nonzero pad";
    if (stream->id == 0 || stream->id >= atomic_load_explicit(&stream->ctx.temp->next_stream, memory_order_relaxed))
        return "saved temp stream of an unknown id";
    if (stream->mode > TMP_FORWARD) return "saved temp stream with a bad mode";
    if (stream->completed != extents) return "saved temp stream whose extents disagree with its length";
    if (stream->released > stream->completed || (stream->mode == TMP_REWINDABLE && stream->released != 0))
        return "saved temp stream released past what its mode allows";
    struct tmp_stats stats;
    tmp_space_stats(stream->ctx.temp, &stats);
    return tmp_index_refusal(stream, stats.file_extents);
}

cn_status tmp_stream_load(struct run_ctx *ctx, const uint8_t saved[TMP_SAVED_BYTES], struct tmp_stream *stream)
{
    CN_ASSERT(ctx->temp != nullptr);
    *stream =
        (struct tmp_stream){.ctx = *ctx, .cache = {.ordinal = UINT32_MAX}, .tail_extent = TMP_NONE, .sealed = true};
    base_cursor cur = {saved, saved + TMP_SAVED_BYTES};
    uint8_t sealed = 0, pad = 0;
    bool read = base_rd_u64le(&cur, &stream->id) && base_rd_u64le(&cur, &stream->length) &&
                base_rd_u64le(&cur, &stream->released) && base_rd_u64le(&cur, &stream->completed);
    for (uint32_t i = 0; i < TMP_ROOT_ENTRIES; i++) read = read && base_rd_u64le(&cur, &stream->root[i]);
    read = read && base_rd_u8(&cur, &stream->height) && base_rd_u8(&cur, &stream->mode) && base_rd_u8(&cur, &sealed);
    bool padded = true;
    while (read && base_cursor_remaining(&cur) > 0) {
        read = base_rd_u8(&cur, &pad);
        padded = padded && pad == 0;
    }
    CN_ASSERT(read);
    const char *refused = tmp_saved_refusal(stream, sealed, padded);
    if (refused == nullptr) return CN_OK;
    *stream = (struct tmp_stream){0};
    return base_error_set(ctx->error, CN_ERR_CORRUPT_TEMP, 0, refused);
}
