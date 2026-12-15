/* The load's streams and their readers. KEYS and NODES are rewindable; the others are read once, in order. A synthetic
 * load's relationship streams (ld.h) are generated: a read gives the next generated record, a write is checked against
 * it, and nothing goes to temp. */
#include <string.h>

#include "ld_internal.h"

cn_status ld_stream_open(struct ld_state *st, uint32_t which)
{
    if (ld_synthetic_stream(st, which)) {
        st->synth_put[which == LD_S_IN ? 0 : 1] = 0;
        return CN_OK;
    }
    const enum tmp_mode mode = which == LD_S_NODES || which == LD_S_KEYS || which == LD_S_NAMES || which == LD_S_REJ_TEXT
                                   ? TMP_REWINDABLE
                                   : TMP_FORWARD;
    CN_TRY(tmp_stream_create(&st->exec->run, mode, &st->streams[which]));
    st->stream_open[which] = true;
    return CN_OK;
}

/* Forward-only input to the index sorts. Keep a prefix in the growing grant and the rest in temp. */
struct ld_chunk {
    struct ld_chunk *next;
    uint32_t used, pos;
    uint8_t bytes[MEM_SLAB_BYTES - 16];
};
static_assert(sizeof(struct ld_chunk) == MEM_SLAB_BYTES);

static struct ld_chunk **tail_of(struct ld_state *st, uint32_t which)
{
    if (st->append) return nullptr;
    switch (which) {
    case LD_S_PROPS: return &st->staged[0];
    case LD_S_LABELS: return &st->staged[1];
    case LD_S_END2: return &st->staged[2];
    case LD_S_IN: return &st->staged[3];
    case LD_S_RTYPE: return &st->staged[4];
    case LD_S_EPROPS: return &st->staged[5];
    case LD_S_NROWS: return st->parallel ? &st->staged[6] : nullptr;
    case LD_S_NODES: return st->parallel ? &st->staged[7] : nullptr;
    case LD_S_NODE_INDEX: return &st->staged[8];
    default: return nullptr;
    }
}

static void drop_head(struct ld_state *st, struct ld_chunk **tail)
{
    struct run_ctx *run = &st->exec->run;
    struct ld_chunk *head = (*tail)->next;
    if (*tail == head) *tail = nullptr;
    else (*tail)->next = head->next;
    mem_slab_put(run->runtime, run->account, (mem_slab){head});
    (void)mem_grant_shrink(run->runtime, run->account, 1);
}

cn_status ld_stream_put(struct ld_state *st, uint32_t which, const uint8_t *bytes, uint32_t n)
{
    struct ld_chunk **tail = tail_of(st, which);
    if (tail && n && !st->streams[which].length && n <= sizeof (*tail)->bytes) {
        if (!*tail || n > sizeof (*tail)->bytes - (*tail)->used) {
            struct run_ctx *run = &st->exec->run;
            if (!mem_grant_grow(run->runtime, run->account, 1)) goto spill;
            mem_slab slab;
            cn_status status = mem_slab_get(run->runtime, run->account, &slab);
            if (status != CN_OK) {
                (void)mem_grant_shrink(run->runtime, run->account, 1);
                return status;
            }
            struct ld_chunk *chunk = slab.ptr;
            chunk->used = chunk->pos = 0;
            chunk->next = *tail ? (*tail)->next : chunk;
            if (*tail) (*tail)->next = chunk;
            *tail = chunk;
        }
        memcpy((*tail)->bytes + (*tail)->used, bytes, n);
        (*tail)->used += n;
        return CN_OK;
    }
spill:
    return tmp_stream_append(&st->streams[which], (cn_slice){bytes, n});
}

cn_status ld_stream_seal(struct ld_state *st, uint32_t which)
{
    if (ld_synthetic_stream(st, which))
        return st->synth_put[which == LD_S_IN ? 0 : 1] == st->n_rels ? CN_OK : CN_ERR_INTERNAL;
    return tmp_stream_seal(&st->streams[which]);
}

cn_status ld_reader_open(struct ld_state *st, uint32_t reader, uint32_t which)
{
    if (ld_synthetic_stream(st, which))
        st->synth_read[reader] = 0;
    else
        CN_TRY(tmp_reader_open(&st->streams[which], &st->readers[reader].reader));
    st->readers[reader].open = true;
    st->readers[reader].stream = (uint8_t)which;
    return CN_OK;
}

void ld_reader_close(struct ld_state *st, uint32_t reader)
{
    if (!st->readers[reader].open)
        return;
    if (!ld_synthetic_stream(st, st->readers[reader].stream))
        tmp_reader_close(&st->readers[reader].reader);
    st->readers[reader].open = false;
}

cn_status ld_reader_rewind(struct ld_state *st, uint32_t reader)
{
    return tmp_stream_rewind(&st->readers[reader].reader);
}

cn_status ld_read(struct ld_state *st, uint32_t reader, uint8_t *dst, uint32_t n)
{
    uint32_t got = 0;
    struct ld_chunk **tail = tail_of(st, st->readers[reader].stream);
    while (got < n && tail && *tail) {
        struct ld_chunk *head = (*tail)->next;
        uint32_t take = head->used - head->pos;
        if (take > n - got) take = n - got;
        memcpy(dst + got, head->bytes + head->pos, take);
        head->pos += take;
        got += take;
        if (head->pos == head->used) drop_head(st, tail);
    }
    while (got < n) {
        uint32_t k = 0;
        const cn_status status = tmp_stream_read(&st->readers[reader].reader, dst + got, n - got, &k);
        if (status == CN_EOF && k == 0)
            return got == 0 ? CN_EOF : CN_ERR_CORRUPT_TEMP;
        CN_TRY(status == CN_EOF ? CN_OK : status);
        got += k;
    }
    return CN_OK;
}

cn_status ld_read_var(struct ld_state *st, uint32_t reader, uint8_t *key, uint32_t *key_len, uint8_t *payload,
                      uint32_t *payload_len, uint32_t key_cap, uint32_t payload_cap)
{
    const uint8_t which = st->readers[reader].stream;
    if (ld_synthetic_stream(st, which)) {
        if (st->synth_read[reader] == st->n_rels)
            return CN_EOF;
        *key_len = ld_synthetic_record(st, which, st->synth_read[reader]++, key);
        *payload_len = 0;
        return CN_OK;
    }
    uint8_t head[4];
    CN_TRY(ld_read(st, reader, head, 4));
    *key_len = get_u32le(head);
    if (*key_len > key_cap)
        return CN_ERR_CORRUPT_TEMP;
    CN_TRY(ld_read(st, reader, key, *key_len));
    CN_TRY(ld_read(st, reader, head, 4));
    *payload_len = get_u32le(head);
    if (*payload_len > payload_cap)
        return CN_ERR_CORRUPT_TEMP;
    return ld_read(st, reader, payload, *payload_len);
}

cn_status ld_put_var(struct ld_state *st, uint32_t which, const uint8_t *key, uint32_t key_len, const uint8_t *payload,
                     uint32_t payload_len)
{
    if (ld_synthetic_stream(st, which)) {
        uint8_t want[32];
        uint64_t *at = &st->synth_put[which == LD_S_IN ? 0 : 1];
        const uint32_t want_len = ld_synthetic_record(st, which, (*at)++, want);
        return key_len == want_len && payload_len == 0 && memcmp(key, want, want_len) == 0 ? CN_OK : CN_ERR_INTERNAL;
    }
    uint8_t head[128];
    put_u32le(head, key_len);
    if ((uint64_t)key_len + payload_len + 8 <= sizeof head) {
        if (key_len) memcpy(head + 4, key, key_len);
        put_u32le(head + 4 + key_len, payload_len);
        if (payload_len) memcpy(head + 8 + key_len, payload, payload_len);
        return ld_stream_put(st, which, head, key_len + payload_len + 8);
    }
    CN_TRY(ld_stream_put(st, which, head, 4));
    CN_TRY(ld_stream_put(st, which, key, key_len));
    put_u32le(head, payload_len);
    CN_TRY(ld_stream_put(st, which, head, 4));
    return ld_stream_put(st, which, payload, payload_len);
}

void ld_stream_drop(struct ld_state *st, uint32_t which)
{
    if (ld_synthetic_stream(st, which))
        return;
    struct ld_chunk **tail = tail_of(st, which);
    while (tail && *tail) drop_head(st, tail);
    tmp_stream_drop(&st->streams[which]);
    st->stream_open[which] = false;
}

// The record bytes stay in their staging slabs. Each pass merges the workers' buckets in input order.
enum : uint32_t { RADIX_PARTS = 16, RADIX_PER = MEM_SLAB_BYTES / sizeof(void *), RADIX_SLABS = 2048 };
enum { RANGES = 4, CELL_BYTES = 128, PART_GRANT = 3 * RANGES };
struct range {
    struct ld_radix *run;
    struct store_tree_build build;
    struct sch_wait_desc wait;
    uint32_t first, pos, end, cells, taken;
    cn_status status;
    bool open;
};
struct ld_radix {
    const uint8_t **pages[2][RADIX_SLABS];
    uint32_t bins[RADIX_PARTS][256];
    uint32_t which, width, n, pos, slabs, bank, digit, parts;
    struct store_tree_build build;
    struct sch_wait_desc wait;
    cn_status status;
    uint32_t ref;
    uint16_t tag;
    bool open, split;
    struct range ranges[RANGES];
};
static_assert(sizeof(struct ld_radix) <= MEM_SLAB_BYTES);

static const uint8_t **record_at(struct ld_radix *r, uint32_t bank, uint32_t i)
{
    return &r->pages[bank][i / RADIX_PER][i % RADIX_PER];
}

static void histogram(void *ctx, uint32_t part)
{
    struct ld_radix *r = ctx;
    uint32_t *bins = r->bins[part];
    memset(bins, 0, sizeof r->bins[part]);
    uint32_t end = r->n * (part + 1) / r->parts;
    for (uint32_t i = r->n * part / r->parts; i < end; i++)
        bins[(*record_at(r, r->bank, i))[r->digit]]++;
}

static void scatter(void *ctx, uint32_t part)
{
    struct ld_radix *r = ctx;
    uint32_t *bins = r->bins[part];
    uint32_t end = r->n * (part + 1) / r->parts;
    for (uint32_t i = r->n * part / r->parts; i < end; i++) {
        const uint8_t *key = *record_at(r, r->bank, i);
        *record_at(r, r->bank ^ 1, bins[key[r->digit]]++) = key;
    }
}

void ld_radix_close(struct ld_state *st)
{
    struct ld_radix *r = st->radix;
    struct run_ctx *run = &st->exec->run;
    uint32_t grant = 4 + 2 * r->slabs + (r->split ? PART_GRANT : 0);
    for (uint32_t b = 0; b < 2; b++)
        for (uint32_t i = 0; i < r->slabs; i++)
            if (r->pages[b][i]) mem_slab_put(run->runtime, run->account, (mem_slab){r->pages[b][i]});
    ld_stream_drop(st, r->which);
    mem_slab_put(run->runtime, run->account, (mem_slab){r});
    (void)mem_grant_shrink(run->runtime, run->account, grant);
    st->radix = nullptr;
    st->sorter_open = false;
}

cn_status ld_radix_next(struct ld_state *st, uint32_t len)
{
    struct ld_radix *r = st->radix;
    if (r->pos == r->n) return CN_EOF;
    if (len != r->width) return CN_ERR_CORRUPT_TEMP;
    const uint8_t *key = *record_at(r, r->bank, r->pos++);
    memcpy((uint8_t *)st->work.ptr + WORK_KEY_AT, key, len);
    st->rec_len = get_u32le(key + len);
    if (st->rec_len) memcpy(st->pay.ptr, key + len + 4, st->rec_len);
    return CN_OK;
}

cn_status ld_radix_sort(struct ld_state *st, uint32_t which, uint32_t width)
{
    struct ld_chunk **tail = tail_of(st, which);
    if (!tail || !*tail || st->streams[which].length || !width || width > 32 || width % 8) return CN_OK;
    uint64_t n = 0;
    uint64_t diff[4] = {0};
    const uint8_t *prev = nullptr;
    bool ordered = true, suffix = true, small = true;
    struct ld_chunk *chunk = *tail;
    do {
        chunk = chunk->next;
        for (uint32_t off = 0; off < chunk->used;) {
            const uint8_t *row = chunk->bytes + off;
            if (chunk->used - off < width + 8 || get_u32le(row) != width) return CN_OK;
            uint32_t len = get_u32le(row + 4 + width);
            if (len > 160) small = false;
            if (len > LD_PAYLOAD_MAX || len > chunk->used - off - width - 8) return CN_OK;
            if ((which == LD_S_PROPS || which == LD_S_EPROPS) && len && row[8 + width] == FMT_TAG_LOB_REF)
                return CN_OK;
            if (which == LD_S_END2 && len != 16) return CN_OK;
            const uint8_t *key = row + 4;
            if (prev) {
                if (ordered && memcmp(prev, key, width) > 0) ordered = false;
                if (suffix && memcmp(prev + width - 8, key + width - 8, 8) > 0) suffix = false;
                for (uint32_t i = 0; i < width / 8; i++) {
                    uint64_t a, b;
                    memcpy(&a, prev + i * 8, 8);
                    memcpy(&b, key + i * 8, 8);
                    diff[i] |= a ^ b;
                }
            }
            prev = key;
            n++;
            off += width + 8 + len;
        }
    } while (chunk != *tail);
    if (n > RADIX_SLABS * RADIX_PER) return CN_OK;
    struct run_ctx *run = &st->exec->run;
    uint32_t pages = ((uint32_t)n + RADIX_PER - 1) / RADIX_PER;
    uint32_t grant = 4 + 2 * pages;
    if (!mem_grant_grow(run->runtime, run->account, grant)) return CN_OK;
    mem_slab slab;
    cn_status status = mem_slab_get(run->runtime, run->account, &slab);
    if (status != CN_OK) {
        (void)mem_grant_shrink(run->runtime, run->account, grant);
        return status;
    }
    struct ld_radix *r = st->radix = slab.ptr;
    memset(r, 0, sizeof *r);
    st->sorter_open = true;
    r->slabs = pages;
    r->which = which;
    r->split = small && pages >= 2 * RANGES && (which == LD_S_PROPS || which == LD_S_IN) &&
               mem_grant_grow(run->runtime, run->account, PART_GRANT);
    r->width = width;
    r->parts = pages < RADIX_PARTS ? pages : RADIX_PARTS;
    for (uint32_t b = 0; b < 2; b++)
        for (uint32_t i = 0; i < pages; i++) {
            CN_TRY(mem_slab_get(run->runtime, run->account, &slab));
            r->pages[b][i] = slab.ptr;
        }
    do {
        chunk = chunk->next;
        for (uint32_t off = 0; off < chunk->used;) {
            const uint8_t *key = chunk->bytes + off + 4;
            *record_at(r, 0, r->n++) = key;
            off += width + 8 + get_u32le(key + width);
        }
    } while (chunk != *tail);
    if (ordered) return CN_OK;
    for (uint32_t digit = suffix ? width - 8 : width; digit-- > 0;) {
        if (!((const uint8_t *)diff)[digit]) continue;
        r->digit = digit;
        sch_parallel(st->exec->sch, r->parts, histogram, r);
        uint32_t pos = 0;
        for (uint32_t k = 0; k < 256; k++)
            for (uint32_t p = 0; p < r->parts; p++) {
                uint32_t count = r->bins[p][k];
                r->bins[p][k] = pos;
                pos += count;
            }
        sch_parallel(st->exec->sch, r->parts, scatter, r);
        r->bank ^= 1;
    }
    return CN_OK;
}

void ld_queue_build(struct ld_state *st, uint16_t tag, uint32_t ref)
{
    struct ld_radix *r = st->radix;
    r->tag = tag;
    r->ref = ref;
    r->pos = 0;
    st->pending[st->n_pending++] = r;
    st->radix = nullptr;
    st->sorter_open = false;
}

void ld_radix_out(struct ld_state *st, uint64_t id, uint64_t props)
{
    struct ld_radix *r = st->radix;
    // The rank replaces the input sequence and the first side offset becomes the property set.
    uint8_t *row = (uint8_t *)*record_at(r, r->bank, r->pos - 1);
    put_u64be(row + 24, id);
    put_u32le(row + 32, 8);
    put_u64le(row + 36, props);
}

// At most 160 payload bytes and 32 key bytes per row. Even 16 rows fit a page, so the idle
// pointer bank has room for a separator and summary per leaf. Each range owns whole slabs.
static uint8_t *range_cell(struct range *part, uint32_t i)
{
    struct ld_radix *r = part->run;
    uint32_t slab = part->first / RADIX_PER + i / (MEM_SLAB_BYTES / CELL_BYTES);
    CN_ASSERT(slab < (part->end + RADIX_PER - 1) / RADIX_PER);
    return (uint8_t *)r->pages[r->bank ^ 1][slab] + (i * CELL_BYTES) % MEM_SLAB_BYTES;
}

static void save_cell(void *ctx, const struct fmt_inner_cell *cell)
{
    struct range *part = ctx;
    uint8_t *slot = range_cell(part, part->cells++);
    struct fmt_inner_cell copy = *cell;
    if (!copy.key.len && part->first) {
        struct ld_radix *r = part->run;
        copy.key = (cn_slice){*record_at(r, r->bank, part->first), r->width};
    }
    base_wcursor dst = {slot, slot + CELL_BYTES};
    CN_ASSERT(fmt_inner_cell_encode(&copy, &dst));
}

static cn_status build_run(struct ld_state *st, struct ld_radix *r, struct range *part)
{
    uint8_t key[42] = {(uint8_t)(r->tag >> 8), (uint8_t)r->tag};
    put_u64be(key + 2, st->instance);
    for (; part->pos < part->end; part->pos++) {
        const uint8_t *row = *record_at(r, r->bank, part->pos);
        memcpy(key + 10, row, r->width);
        cn_slice value = {row + r->width + 4, get_u32le(row + r->width)};
        CN_TRY(store_tree_build_add(&part->build, &part->wait, (cn_slice){key, 10 + r->width}, value, false));
    }
    struct store_tree_ref unused;
    return store_tree_build_end(&part->build, &part->wait, r->split ? &unused : &st->refs[r->ref]);
}

static void build_piece(void *arg, uint32_t i)
{
    struct ld_state *st = arg;
    struct ld_radix *r = st->pending[i / RANGES];
    struct range *part = &r->ranges[i % RANGES];
    if (part->open && part->status == CN_WAIT) part->status = build_run(st, r, part);
}

void ld_runs_close(struct ld_state *st)
{
    while (st->n_pending) {
        struct ld_radix *r = st->pending[--st->n_pending];
        for (uint32_t j = 0; j < RANGES; j++) {
            struct range *part = &r->ranges[j];
            if (part->open && part->status != CN_OK) (void)store_tree_build_abort(&part->build, &part->wait);
        }
        if (r->open && r->status != CN_OK) (void)store_tree_build_abort(&r->build, &r->wait);
        st->radix = r;
        ld_radix_close(st);
    }
}

cn_status ld_runs_build(struct ld_state *st)
{
    // Allocate staging owners on the statement worker. Each worker returns its freeze wait to the parent.
    for (uint32_t i = 0; i < st->n_pending; i++) {
        struct ld_radix *r = st->pending[i];
        if (r->split && !r->open) {
            CN_TRY(store_tree_build_open(st->exec->txn, r->tag, st->instance, 0, &r->build));
            r->open = true;
            r->status = CN_WAIT;
        }
        uint32_t count = r->split ? RANGES : 1;
        for (uint32_t j = 0; j < count; j++) {
            struct range *part = &r->ranges[j];
            if (part->open) continue;
            CN_TRY(store_tree_build_open(st->exec->txn, r->tag, st->instance, 0, &part->build));
            part->open = true;
            part->run = r;
            part->status = CN_WAIT;
            part->first = part->pos = (r->slabs * j / count) * RADIX_PER;
            part->end = j + 1 == count ? r->n : (r->slabs * (j + 1) / count) * RADIX_PER;
            if (r->split) store_tree_emit(&part->build, save_cell, part);
        }
    }
    sch_parallel(st->exec->sch, st->n_pending * RANGES, build_piece, st);
    for (uint32_t i = 0; i < st->n_pending; i++) {
        struct ld_radix *r = st->pending[i];
        for (uint32_t j = 0; j < RANGES; j++) {
            struct range *part = &r->ranges[j];
            if (part->status == CN_WAIT) st->wait = part->wait;
            CN_TRY(part->status);
            for (; part->taken < part->cells; part->taken++) {
                uint8_t *slot = range_cell(part, part->taken);
                base_cursor src = {slot, slot + CELL_BYTES};
                struct fmt_inner_cell cell;
                CN_ASSERT(fmt_inner_cell_decode(&src, &cell));
                cn_status status = store_tree_child(&r->build, &st->wait, cell);
                CN_TRY(status);
            }
        }
        if (r->split && r->status == CN_WAIT)
            r->status = store_tree_build_end(&r->build, &r->wait, &st->refs[r->ref]);
        if (r->status == CN_WAIT) st->wait = r->wait;
        CN_TRY(r->status);
    }
    ld_runs_close(st);
    return CN_OK;
}


