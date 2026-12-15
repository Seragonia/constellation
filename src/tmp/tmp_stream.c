/* Temp streams: a chain of extents written from the tail slab, read through readers, read_at and the index. */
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

/* The oldest readable byte: the last extent freed at the end of a sealed stream is only partly payload. */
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

/* Of the errors that leave the stream as it was, only a full temp space stays. */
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
                                  .cache = {.ordinal = TMP_NONE},
                                  .id = tmp_space_new_id(ctx->temp),
                                  .tail_extent = TMP_NONE,
                                  .mode = mode};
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
    CN_TRY(
        tmp_fail(stream, tmp_extent_io(stream->ctx.temp, stream->ctx.error, OS_IO_WRITE, stream->tail_extent, bytes)));
    return tmp_keep(stream, tmp_index_add(stream, stream->completed, stream->tail_extent));
}

/* The tail extent is complete: written and indexed, and a new extent becomes the tail unless last. */
static cn_status tmp_tail_flush(struct tmp_stream *stream, bool last)
{
    struct tmp_space *space = stream->ctx.temp;
    uint64_t next = TMP_NONE;
    if (!last) CN_TRY(tmp_keep(stream, tmp_extent_take(space, stream->ctx.error, &next)));
    cn_status status = tmp_tail_write(stream, next);
    if (status != CN_OK) {
        if (next != TMP_NONE) tmp_extent_give(space, next);
        return status;
    }
    stream->completed++;
    stream->tail_extent = next;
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
            status = tmp_keep(stream, tmp_extent_take(stream->ctx.temp, stream->ctx.error, &stream->tail_extent));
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
    tmp_slab_put(stream, &stream->tail);
    stream->sealed = true;
    return CN_OK;
}

/* Reads extent ordinal into the window, through its link from the extent before when the window holds that one. */
static cn_status tmp_window_load(struct tmp_stream *stream, struct tmp_window *window, uint64_t ordinal)
{
    uint64_t extent = window->ordinal != TMP_NONE && window->ordinal + 1 == ordinal ? window->next : TMP_NONE;
    window->ordinal = TMP_NONE;
    if (extent == TMP_NONE) CN_TRY(tmp_index_get(stream, ordinal, &extent));
    if (extent == TMP_NONE)
        return base_error_set(stream->ctx.error, CN_ERR_CORRUPT_TEMP, 0, "temp index entry missing");
    uint8_t *bytes = window->slab.ptr;
    CN_TRY(tmp_extent_io(stream->ctx.temp, stream->ctx.error, OS_IO_READ, extent, bytes));
    base_cursor cur = {bytes, bytes + TMP_HEADER_BYTES};
    uint32_t crc = 0, zero = 0;
    uint64_t next = 0;
    bool decoded = base_rd_u32le(&cur, &crc) && base_rd_u32le(&cur, &zero) && base_rd_u64le(&cur, &next);
    if (!decoded || crc != tmp_extent_crc(bytes, stream->id, ordinal))
        return base_error_set(stream->ctx.error, CN_ERR_CORRUPT_TEMP, 0, "temp extent failed its checksum");
    window->ordinal = ordinal;
    window->next = next;
    return CN_OK;
}

static cn_status tmp_copy(struct tmp_stream *stream, struct tmp_window *window, uint64_t offset, uint8_t *dst,
                          uint32_t want)
{
    for (uint32_t done = 0; done < want;) {
        uint64_t ordinal = offset / TMP_PAYLOAD_BYTES;
        uint64_t within = offset % TMP_PAYLOAD_BYTES;
        const uint8_t *bytes = stream->tail.ptr;
        if (ordinal < stream->completed) {
            CN_TRY(tmp_slab_take(stream, &window->slab));
            if (window->ordinal != ordinal) CN_TRY(tmp_window_load(stream, window, ordinal));
            bytes = window->slab.ptr;
        }
        uint32_t chunk = (uint32_t)tmp_min(want - done, TMP_PAYLOAD_BYTES - within);
        memcpy(dst + done, bytes + TMP_HEADER_BYTES + within, chunk);
        done += chunk;
        offset += chunk;
    }
    return CN_OK;
}

/* Frees the written extents below ordinal target in order: entry first, then retained, then the extent. A failure
 * changes nothing, so a later call tries again. */
static cn_status tmp_release_to(struct tmp_stream *stream, uint64_t target)
{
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
    *reader = (struct tmp_reader){.stream = stream, .window = {.ordinal = TMP_NONE}, .pos = tmp_retained(stream)};
    if (!stream->completed && stream->tail.ptr) return CN_OK;
    return tmp_slab_take(stream, &reader->window.slab);
}

void tmp_reader_close(struct tmp_reader *reader)
{
    // A dropped stream is zeroed: its account is gone, so the window slab could not go back.
    CN_ASSERT(reader->stream == nullptr || reader->stream->ctx.temp != nullptr);
    if (reader->stream != nullptr) tmp_slab_put(reader->stream, &reader->window.slab);
    *reader = (struct tmp_reader){0};
}

cn_status tmp_stream_read(struct tmp_reader *reader, uint8_t *dst, uint32_t cap, uint32_t *n)
{
    *n = 0;
    struct tmp_stream *stream = reader->stream;
    CN_ASSERT(reader->pos >= tmp_retained(stream));
    CN_TRY(stream->status);
    bool ended = stream->sealed && reader->pos == stream->length;
    // Frees what the earlier reads finished first, so a failure leaves this read undone.
    if (stream->mode == TMP_FORWARD)
        CN_TRY(tmp_release_to(stream, ended ? stream->completed : reader->pos / TMP_PAYLOAD_BYTES));
    uint32_t want = (uint32_t)tmp_min(cap, stream->length - reader->pos);
    CN_TRY(tmp_copy(stream, &reader->window, reader->pos, dst, want));
    reader->pos += want;
    *n = want;
    return want == 0 && ended ? CN_EOF : CN_OK;
}

void tmp_reader_skip_to(struct tmp_reader *reader, uint64_t pos)
{
    CN_ASSERT(pos >= reader->pos && pos <= reader->stream->length);
    reader->pos = pos;
}

cn_status tmp_stream_read_at(struct tmp_stream *stream, uint64_t offset, uint8_t *dst, uint32_t cap, uint32_t *n)
{
    *n = 0;
    CN_ASSERT(offset >= tmp_retained(stream) && offset <= stream->length);
    CN_TRY(stream->status);
    uint32_t want = (uint32_t)tmp_min(cap, stream->length - offset);
    CN_TRY(tmp_copy(stream, &stream->cache, offset, dst, want));
    *n = want;
    return CN_OK;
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
    *stream = (struct tmp_stream){.ctx = *ctx, .cache = {.ordinal = TMP_NONE}, .tail_extent = TMP_NONE, .sealed = true};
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
