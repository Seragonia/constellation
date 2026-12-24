#include "exec_internal.h"

#include "pc.h"

/* A sealed segment: its saved stream and the position of its bytes in the spool. */
struct segment {
    uint8_t saved[TMP_SAVED_BYTES];
    uint64_t start;
    uint64_t len;
};

/* The reader points into this state, so a spool may be copied only once it is parked, or sealed with no reader. */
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
    mem_slab held;     /* while every byte written fits in one slab: those bytes, and no temp stream */
    uint32_t held_len;
    uint8_t mode;
    bool open;
    bool writing;
    bool reading;
    bool holds_lobs; /* rewindable: a written row referenced a large value */
    bool may_hold;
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

static cn_status seal(struct spool *spl);

/* Bytes were given back or lost, so a refused page ends the statement here: the call cannot be made again. */
static cn_status fail(struct spool *spl, cn_status status)
{
    return spl->failed = exec_no_retry(status);
}

static void held_put(struct spool *spl)
{
    if (spl->held.ptr != nullptr) mem_slab_put(spl->ctx->run.runtime, spl->ctx->run.account, spl->held);
    spl->held = (mem_slab){0};
    spl->held_len = 0;
}

/* Moves the held bytes to a temp stream, which then takes the writes; those of a sealed spool become its first
 * segment. */
static cn_status held_spill(struct spool *spl)
{
    const bool sealed = !spl->writing;
    CN_TRY(tmp_stream_create(&spl->ctx->run, (enum tmp_mode)spl->mode, &spl->stream));
    cn_status status = tmp_stream_append(&spl->stream, (cn_slice){spl->held.ptr, spl->held_len});
    if (status != CN_OK) {
        tmp_stream_drop(&spl->stream);
        return status;
    }
    held_put(spl);
    spl->writing = true;
    if (!sealed) return CN_OK;
    spl->total = 0;
    status = seal(spl);
    if (status != CN_OK) { // the slab is gone, so no later read may take the spool for whole
        if (spl->writing) tmp_stream_drop(&spl->stream);
        spl->writing = false;
        return fail(spl, status);
    }
    return CN_OK;
}

static cn_status append(struct spool *spl, cn_slice bytes)
{
    if (spl->held.ptr == nullptr) return tmp_stream_append(&spl->stream, bytes);
    if (bytes.len > MEM_SLAB_BYTES - spl->held_len) {
        CN_TRY(held_spill(spl));
        return tmp_stream_append(&spl->stream, bytes);
    }
    memcpy((uint8_t *)spl->held.ptr + spl->held_len, bytes.ptr, bytes.len);
    spl->held_len += (uint32_t)bytes.len;
    return CN_OK;
}

/* A dense node scan that feeds an eager write needs only the first (graph, id) of a consecutive vector. All other
 * spans, including null bits, stay unchanged. */
static bool node_run(const struct exec_batch *batch)
{
    if (batch->n_cols != 1 || batch->rows < 2 || exec_col_kind_of(batch, 0) != EXEC_COL_NODE) return false;
    uint32_t off, n;
    if (!exec_batch_span(batch, 2, &off, &n)) return false;
    const struct exec_node *nodes = (const void *)((const uint8_t *)batch + off);
    for (uint32_t i = 1; i < batch->rows; i++)
        if (nodes[i].graph != nodes[0].graph || nodes[i].id != nodes[0].id + i) return false;
    return true;
}

cn_status exec_spool_write(struct exec_spool *spool, const struct exec_batch *batch)
{
    struct spool *spl = state(spool);
    CN_ASSERT(spl->open && !spl->reading);
    if (!spl->writing && spl->held.ptr != nullptr) CN_TRY(held_spill(spl));
    if (!spl->writing && spl->n_segments == 0 && spl->may_hold) {
        // The first bytes stay in a slab of their own until they outgrow it, so a short spool never reaches the temp
        // file. That slab takes the place of the reader's window, so it costs no more than the stream.
        CN_TRY(mem_slab_get(spl->ctx->run.runtime, spl->ctx->run.account, &spl->held));
        spl->writing = true;
    } else if (!spl->writing) {
        CN_TRY(tmp_stream_create(&spl->ctx->run, (enum tmp_mode)spl->mode, &spl->stream));
        spl->writing = true;
    }
    if (spl->mode == TMP_REWINDABLE && !spl->holds_lobs) spl->holds_lobs = exec_batch_has_lobs(batch);
    // A record is its length followed by the pieces of the batch, so a batch of few rows takes few bytes. Adjacent
    // pieces go in one append.
    uint32_t len = 0, off = 0, n = 0;
    for (uint32_t i = 0; exec_batch_span(batch, i, &off, &n); i++) len += n;
    uint8_t prefix[4] = {(uint8_t)len, (uint8_t)(len >> 8), (uint8_t)(len >> 16), (uint8_t)(len >> 24)};
    bool dense = spl->may_hold && node_run(batch);
    if (dense) prefix[3] |= 0x80;
    CN_TRY(append(spl, (cn_slice){prefix, sizeof prefix}));
    uint32_t start = 0, run = 0;
    for (uint32_t i = 0; exec_batch_span(batch, i, &off, &n); i++) {
        if (dense && i == 2) n = sizeof(struct exec_node);
        if (n > 0 && off != start + run) {
            CN_TRY(append(spl, (cn_slice){(const uint8_t *)batch + start, run}));
            start = off;
            run = 0;
        }
        run += n;
    }
    return append(spl, (cn_slice){(const uint8_t *)batch + start, run});
}

/* Gives back a saved segment's extents. */
static void drop_saved(struct spool *spl, const struct segment *seg)
{
    struct tmp_stream stream;
    if (tmp_stream_load(&spl->ctx->run, seg->saved, &stream) == CN_OK) tmp_stream_drop(&stream);
}

static cn_status seal(struct spool *spl)
{
    if (!spl->writing) return CN_OK;
    if (spl->held.ptr != nullptr) {
        spl->writing = false;
        spl->total = spl->held_len;
        if (spl->held_len == 0) held_put(spl);
        return CN_OK;
    }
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

cn_status exec_spool_seal(struct exec_spool *spool)
{
    return seal(state(spool));
}

/* Puts the segment being read back as saved bytes (rewindable), or drops what is left of it (forward, at its end). */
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
        return fail(spl, status);
    }
    return CN_OK;
}

/* Reads exactly n bytes of the current segment; CN_EOF only when the segment ends before the first byte. */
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

/* Opens the reader on read_segment, past the bytes already consumed. */
static cn_status load(struct spool *spl)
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
    if (spl->read_pos > spl->reader.pos) tmp_reader_skip_to(&spl->reader, spl->read_pos);
    spl->read_pos = spl->reader.pos;
    return CN_OK;
}

static cn_status read_at(struct spool *spl, uint64_t offset, uint8_t *dst, uint32_t cap, uint32_t *n)
{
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
        return fail(spl, put);
    }
    return status;
}

/* Where the bytes of a record come from: the reader, or offsets of the spool, which leave the reader where it is. */
struct source {
    struct spool *spl;
    uint64_t at;
    bool direct;
};

static cn_status take(struct source *src, uint8_t *dst, uint32_t n)
{
    struct spool *spl = src->spl;
    if (spl->held.ptr != nullptr) {
        uint64_t *at = src->direct ? &src->at : &spl->read_pos;
        if (n > spl->held_len - *at)
            return base_error_set(spl->ctx->run.error, CN_ERR_CORRUPT_TEMP, 0, "temp spool record cut");
        memcpy(dst, (const uint8_t *)spl->held.ptr + *at, n);
        *at += n;
        return CN_OK;
    }
    cn_status status = src->direct || n == 0 ? CN_OK : read_exact(spl, dst, n);
    for (uint32_t done = 0, got = 0; src->direct && done < n; done += got, src->at += got) {
        CN_TRY(read_at(spl, src->at, dst + done, n - done, &got));
        if (got == 0) {
            status = CN_EOF;
            break;
        }
    }
    if (status == CN_EOF) return base_error_set(spl->ctx->run.error, CN_ERR_CORRUPT_TEMP, 0, "temp spool record cut");
    return status;
}

/* The record after its length: each piece to its place in out, placed by the header and directory read before it. */
static cn_status record(struct source *src, const uint8_t prefix[4], struct exec_batch *out)
{
    struct base_error *err = src->spl->ctx->run.error;
    const uint32_t len =
        (uint32_t)prefix[0] | (uint32_t)prefix[1] << 8 | (uint32_t)prefix[2] << 16 | (uint32_t)(prefix[3] & 0x7f) << 24;
    const bool dense = (prefix[3] & 0x80) != 0;
    uint32_t off = 0, n = 0, used = 0;
    if (len > MEM_SLAB_BYTES) return base_error_set(err, CN_ERR_CORRUPT_TEMP, 0, "temp batch length");
    for (uint32_t i = 0; exec_batch_span(out, i, &off, &n); i++) {
        if (n > len - used || off > MEM_SLAB_BYTES - n)
            return base_error_set(err, CN_ERR_CORRUPT_TEMP, 0, "temp batch length");
        if (dense && i == 2) {
            if (out->n_cols != 1 || out->rows < 2 || n != out->rows * sizeof(struct exec_node) ||
                exec_col_kind_of(out, 0) != EXEC_COL_NODE || off % alignof(struct exec_node))
                return base_error_set(err, CN_ERR_CORRUPT_TEMP, 0, "temp node run");
            struct exec_node *nodes = (void *)((uint8_t *)out + off);
            CN_TRY(take(src, (uint8_t *)nodes, sizeof *nodes));
            for (uint32_t j = 1; j < out->rows; j++) nodes[j] = (struct exec_node){nodes[0].graph, nodes[0].id + j};
        } else
            CN_TRY(take(src, (uint8_t *)out + off, n));
        used += n;
    }
    if (used != len) return base_error_set(err, CN_ERR_CORRUPT_TEMP, 0, "temp batch length");
    return exec_batch_check(out, exec_batch_bytes(out), err);
}

/* A record cut short by a refused page is read again from its start at, unless the stream has given that back. */
static cn_status step_back(struct spool *spl, uint64_t at)
{
    if (spl->stream.released > at / TMP_PAYLOAD_BYTES) return fail(spl, CN_ERR_NO_FRAME);
    tmp_reader_close(&spl->reader);
    const cn_status status = tmp_reader_open(&spl->stream, &spl->reader);
    if (status != CN_OK) return fail(spl, status);
    tmp_reader_skip_to(&spl->reader, at);
    spl->read_pos = at;
    return CN_ERR_NO_FRAME;
}

cn_status exec_spool_first(struct exec_spool *spool, struct exec_batch *out)
{
    struct source src = {.spl = state(spool), .direct = true};
    uint8_t prefix[4];
    if (src.spl->total == 0) return src.spl->failed != CN_OK ? src.spl->failed : CN_EOF;
    CN_TRY(take(&src, prefix, sizeof prefix));
    return record(&src, prefix, out);
}

cn_status exec_spool_read(struct exec_spool *spool, struct exec_batch *out)
{
    struct spool *spl = state(spool);
    CN_ASSERT(spl->open && !spl->writing);
    if (spl->failed != CN_OK) return spl->failed;
    if (spl->held.ptr != nullptr) {
        uint8_t prefix[4];
        if (spl->read_pos == spl->held_len) {
            if (spl->mode == TMP_FORWARD) {
                held_put(spl); /* read once: the next writes start the spool again */
                spl->read_pos = 0;
                spl->total = 0;
            }
            return CN_EOF;
        }
        struct source src = {.spl = spl};
        CN_TRY(take(&src, prefix, sizeof prefix));
        return record(&src, prefix, out);
    }
    for (;;) {
        if (!spl->reading) {
            if (spl->read_segment == spl->n_segments) return CN_EOF;
            CN_TRY(load(spl));
        }
        uint8_t prefix[4];
        const uint64_t at = spl->read_pos;
        cn_status status = read_exact(spl, prefix, sizeof prefix);
        if (status == CN_EOF) {
            CN_TRY(unload(spl, true));
            spl->read_segment++;
            spl->read_pos = 0;
            continue;
        }
        CN_TRY(status);
        status = record(&(struct source){.spl = spl}, prefix, out);
        return status == CN_ERR_NO_FRAME ? step_back(spl, at) : status;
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

void exec_spool_hold(struct exec_spool *spool)
{
    state(spool)->may_hold = true;
}

void exec_spool_park(struct exec_spool *spool)
{
    struct spool *spl = state(spool);
    CN_ASSERT(!spl->writing);
    if (spl->reading) (void)unload(spl, false); /* a failure is kept in failed */
    // A parked spool keeps no slab: its held bytes go to the temp file. After a failure they stay held.
    if (spl->held.ptr != nullptr && spl->failed == CN_OK) (void)held_spill(spl);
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
    if (spl->held.ptr != nullptr)
        held_put(spl);
    else if (spl->writing || spl->reading)
        tmp_stream_drop(&spl->stream);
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
    // Stale and at its row until the row is there: a refused read starts over.
    *cur = (struct exec_cursor){.spool = cur->spool, .batch = cur->batch, .ord = cur->ord, .stale = 1};
    CN_TRY(exec_spool_rewind(cur->spool));
    for (uint64_t ord = 0;;) {
        cn_status status = exec_spool_read(cur->spool, cur->batch);
        if (status == CN_EOF) cur->stale = 0;
        CN_TRY(status);
        uint32_t n = exec_live_count(cur->batch);
        if (cur->ord - ord < n) {
            cur->idx = (uint32_t)(cur->ord - ord);
            cur->loaded = 1;
            cur->stale = 0;
            return CN_OK;
        }
        ord += n;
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
