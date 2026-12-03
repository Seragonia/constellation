#include "exec_internal.h"

#include "pc.h"

/* A sealed segment: its saved stream and where its bytes sit in the spool. */
struct segment {
    uint8_t saved[TMP_SAVED_BYTES];
    uint64_t start;
    uint64_t len;
};

/* The reader points into this state, so a spool is copied only once parked or sealed with no reader. */
struct spool {
    struct exec_ctx *ctx;
    struct pc_array segments;
    struct tmp_stream stream; /* the segment being written, or the one being read */
    struct tmp_reader reader;
    uint64_t n_segments;
    uint64_t total;
    uint64_t read_segment;
    uint64_t read_pos; /* bytes of read_segment consumed */
    uint64_t lost;     /* 1 + a segment whose extents a failed unload gave back; 0 for none */
    cn_status failed;  /* that unload's error, returned by every later read */
    uint8_t mode;
    bool open;
    bool writing;
    bool reading;
    bool holds_lobs; /* rewindable: a written row referenced a large value */
};
static_assert(sizeof(struct spool) <= EXEC_SPOOL_BYTES);

static struct spool *state(struct exec_spool *spool)
{
    return (struct spool *)(void *)spool->state;
}

cn_status exec_spool_open(struct exec_spool *spool, struct exec_ctx *ctx, enum tmp_mode mode)
{
    memset(spool, 0, sizeof *spool);
    struct spool *spl = state(spool);
    spl->ctx = ctx;
    spl->mode = mode;
    CN_TRY(pc_array_open(&spl->segments, &ctx->run, sizeof(struct segment), 0));
    spl->open = true;
    return CN_OK;
}

cn_status exec_spool_write(struct exec_spool *spool, const struct exec_batch *batch)
{
    struct spool *spl = state(spool);
    CN_ASSERT(spl->open && !spl->reading);
    if (!spl->writing) {
        CN_TRY(tmp_stream_create(&spl->ctx->run, (enum tmp_mode)spl->mode, &spl->stream));
        spl->writing = true;
    }
    if (spl->mode == TMP_REWINDABLE && !spl->holds_lobs) spl->holds_lobs = exec_batch_has_lobs(batch);
    uint32_t len = exec_batch_bytes(batch);
    uint8_t prefix[4] = {(uint8_t)len, (uint8_t)(len >> 8), (uint8_t)(len >> 16), (uint8_t)(len >> 24)};
    CN_TRY(tmp_stream_append(&spl->stream, (cn_slice){prefix, sizeof prefix}));
    return tmp_stream_append(&spl->stream, (cn_slice){(const uint8_t *)batch, len});
}

/* Gives back a saved segment's extents. */
static void drop_saved(struct spool *spl, const struct segment *seg)
{
    struct tmp_stream stream;
    if (tmp_stream_load(&spl->ctx->run, seg->saved, &stream) == CN_OK) tmp_stream_drop(&stream);
}

cn_status exec_spool_seal(struct exec_spool *spool)
{
    struct spool *spl = state(spool);
    if (!spl->writing) return CN_OK;
    CN_TRY(tmp_stream_seal(&spl->stream));
    struct segment seg = {.start = spl->total, .len = spl->stream.length};
    if (seg.len == 0) {
        tmp_stream_drop(&spl->stream);
        spl->writing = false;
        return CN_OK;
    }
    tmp_stream_save(&spl->stream, seg.saved);
    spl->writing = false;
    cn_status status = pc_array_set(&spl->segments, spl->n_segments, &seg);
    if (status != CN_OK) {
        drop_saved(spl, &seg);
        return status;
    }
    spl->n_segments++;
    spl->total += seg.len;
    return CN_OK;
}

/* Puts the segment being read back as saved bytes (rewindable) or drops what is left of it (forward, at its end). */
static cn_status unload(struct spool *spl, bool ended)
{
    tmp_reader_close(&spl->reader);
    spl->reading = false;
    if (ended && spl->mode == TMP_FORWARD) {
        tmp_stream_drop(&spl->stream); /* close skips segments below read_segment */
        return CN_OK;
    }
    struct segment seg;
    cn_status status = pc_array_get(&spl->segments, spl->read_segment, &seg);
    tmp_stream_save(&spl->stream, seg.saved);
    if (status == CN_OK) status = pc_array_set(&spl->segments, spl->read_segment, &seg);
    if (status != CN_OK) {
        drop_saved(spl, &seg);
        spl->lost = spl->read_segment + 1;
        spl->failed = status;
    }
    return status;
}

/* Reads exactly n bytes of the current segment; CN_EOF only when it ends before the first byte. */
static cn_status read_exact(struct spool *spl, uint8_t *dst, uint32_t n)
{
    for (uint32_t done = 0; done < n;) {
        uint32_t got = 0;
        cn_status status = tmp_stream_read(&spl->reader, dst + done, n - done, &got);
        if (status == CN_EOF)
            return done == 0 ? CN_EOF
                             : base_error_set(spl->ctx->run.error, CN_ERR_CORRUPT_TEMP, 0, "temp spool record cut");
        CN_TRY(status);
        done += got;
    }
    spl->read_pos += n;
    return CN_OK;
}

/* Opens the reader on read_segment and moves past the bytes already consumed, using dst as scratch. */
static cn_status load(struct spool *spl, uint8_t *dst)
{
    struct segment seg;
    CN_TRY(pc_array_get(&spl->segments, spl->read_segment, &seg));
    CN_TRY(tmp_stream_load(&spl->ctx->run, seg.saved, &spl->stream));
    cn_status status = tmp_reader_open(&spl->stream, &spl->reader);
    if (status != CN_OK) {
        uint8_t again[TMP_SAVED_BYTES];
        tmp_stream_save(&spl->stream, again);
        return status;
    }
    spl->reading = true;
    uint64_t skip = spl->read_pos - spl->reader.pos;
    spl->read_pos = spl->reader.pos;
    while (skip > 0) {
        uint32_t n = skip > MEM_SLAB_BYTES ? MEM_SLAB_BYTES : (uint32_t)skip;
        CN_TRY(read_exact(spl, dst, n));
        skip -= n;
    }
    return CN_OK;
}

cn_status exec_spool_read(struct exec_spool *spool, struct exec_batch *out)
{
    struct spool *spl = state(spool);
    CN_ASSERT(spl->open && !spl->writing);
    if (spl->failed != CN_OK) return spl->failed;
    for (;;) {
        if (!spl->reading) {
            if (spl->read_segment == spl->n_segments) return CN_EOF;
            CN_TRY(load(spl, (uint8_t *)out));
        }
        uint8_t prefix[4];
        cn_status status = read_exact(spl, prefix, sizeof prefix);
        if (status == CN_EOF) {
            CN_TRY(unload(spl, true));
            spl->read_segment++;
            spl->read_pos = 0;
            continue;
        }
        CN_TRY(status);
        uint32_t len =
            (uint32_t)prefix[0] | (uint32_t)prefix[1] << 8 | (uint32_t)prefix[2] << 16 | (uint32_t)prefix[3] << 24;
        if (len < EXEC_BATCH_HDR_BYTES || len > MEM_SLAB_BYTES)
            return base_error_set(spl->ctx->run.error, CN_ERR_CORRUPT_TEMP, 0, "temp batch length");
        status = read_exact(spl, (uint8_t *)out, len);
        if (status == CN_EOF)
            return base_error_set(spl->ctx->run.error, CN_ERR_CORRUPT_TEMP, 0, "temp spool record cut");
        CN_TRY(status);
        return exec_batch_check(out, len, spl->ctx->run.error);
    }
}

cn_status exec_spool_rewind(struct exec_spool *spool)
{
    struct spool *spl = state(spool);
    CN_ASSERT(spl->open && spl->mode == TMP_REWINDABLE && !spl->writing);
    if (spl->reading) CN_TRY(unload(spl, false));
    spl->read_segment = 0;
    spl->read_pos = 0;
    return CN_OK;
}

cn_status exec_spool_read_at(struct exec_spool *spool, uint64_t offset, uint8_t *dst, uint32_t cap, uint32_t *n)
{
    struct spool *spl = state(spool);
    CN_ASSERT(spl->open && !spl->writing && !spl->reading);
    *n = 0;
    if (spl->failed != CN_OK) return spl->failed;
    if (offset > spl->total) return CN_ERR_ARGUMENT;
    uint64_t low = 0;
    uint64_t high = spl->n_segments;
    struct segment seg = {0};
    while (low < high) { /* the last segment starting at or below offset */
        uint64_t mid = low + (high - low) / 2;
        CN_TRY(pc_array_get(&spl->segments, mid, &seg));
        if (seg.start <= offset)
            low = mid + 1;
        else
            high = mid;
    }
    if (low == 0 || offset == spl->total) return CN_OK;
    CN_TRY(pc_array_get(&spl->segments, low - 1, &seg));
    CN_TRY(tmp_stream_load(&spl->ctx->run, seg.saved, &spl->stream));
    cn_status status = tmp_stream_read_at(&spl->stream, offset - seg.start, dst, cap, n);
    tmp_stream_save(&spl->stream, seg.saved);
    cn_status put = pc_array_set(&spl->segments, low - 1, &seg);
    if (put != CN_OK) {
        drop_saved(spl, &seg);
        spl->lost = low;
        spl->failed = put;
    }
    return status != CN_OK ? status : put;
}

void exec_spool_park(struct exec_spool *spool)
{
    struct spool *spl = state(spool);
    CN_ASSERT(!spl->writing);
    if (spl->reading) (void)unload(spl, false); /* a failure is kept in failed */
}

/* A rewindable spool's rows are read any number of times, so the spool keeps their references and gives them back
 * when it goes. On a failure they wait for the statement's close. */
static void lobs_release(struct exec_spool *spool)
{
    struct spool *spl = state(spool);
    struct run_ctx *run = &spl->ctx->run;
    mem_slab slab;
    if (spl->failed != CN_OK || exec_spool_seal(spool) != CN_OK || exec_spool_rewind(spool) != CN_OK ||
        mem_slab_get(run->runtime, run->account, &slab) != CN_OK)
        return;
    while (exec_spool_read(spool, slab.ptr) == CN_OK) exec_batch_unref(spl->ctx->lobs, slab.ptr);
    mem_slab_put(run->runtime, run->account, slab);
}

void exec_spool_close(struct exec_spool *spool)
{
    struct spool *spl = state(spool);
    if (!spl->open) {
        memset(spool, 0, sizeof *spool);
        return;
    }
    if (spl->holds_lobs) lobs_release(spool);
    uint64_t skip = UINT64_MAX;
    if (spl->reading) {
        tmp_reader_close(&spl->reader);
        skip = spl->read_segment; /* its saved bytes and the loaded stream own the same extents */
    }
    if (spl->writing || spl->reading) tmp_stream_drop(&spl->stream);
    for (uint64_t i = spl->mode == TMP_FORWARD ? spl->read_segment : 0; i < spl->n_segments; i++) {
        struct segment seg;
        if (i == skip || i + 1 == spl->lost || pc_array_get(&spl->segments, i, &seg) != CN_OK || seg.len == 0) continue;
        drop_saved(spl, &seg);
    }
    pc_array_close(&spl->segments);
    memset(spool, 0, sizeof *spool);
}

static cn_status cursor_restore(struct exec_cursor *cur)
{
    uint64_t target = cur->ord;
    *cur = (struct exec_cursor){.spool = cur->spool, .batch = cur->batch};
    CN_TRY(exec_spool_rewind(cur->spool));
    for (;;) {
        CN_TRY(exec_spool_read(cur->spool, cur->batch));
        uint32_t n = exec_live_count(cur->batch);
        if (target - cur->ord < n) {
            cur->idx = (uint32_t)(target - cur->ord);
            cur->ord = target;
            cur->loaded = 1;
            return CN_OK;
        }
        cur->ord += n;
    }
}

cn_status exec_cursor_get(struct exec_cursor *cur, uint32_t *row)
{
    if (cur->stale) CN_TRY(cursor_restore(cur));
    while (!cur->loaded || cur->idx >= exec_live_count(cur->batch)) {
        cur->loaded = 0;
        CN_TRY(exec_spool_read(cur->spool, cur->batch));
        cur->loaded = 1;
        cur->idx = 0;
    }
    *row = exec_live_row(cur->batch, cur->idx);
    return CN_OK;
}

void exec_cursor_next(struct exec_cursor *cur)
{
    cur->idx++;
    cur->ord++;
}

cn_status exec_cursor_rewind(struct exec_cursor *cur)
{
    *cur = (struct exec_cursor){.spool = cur->spool, .batch = cur->batch};
    return exec_spool_rewind(cur->spool);
}
