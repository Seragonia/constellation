/* The load's streams and their readers. KEYS, NODES, NAMES, REJ_TEXT and TERMV are rewindable; the others are read
 * once, in order. A synthetic load's relationship streams (ld.h) are generated: a read gives the next generated record,
 * a write is checked against it, and nothing goes to temp. */
#include <string.h>

#include "ld_internal.h"

cn_status ld_stream_open(struct ld_state *st, uint32_t which)
{
    if (ld_synthetic_stream(st, which)) {
        st->synth_put[which == LD_S_IN ? 0 : 1] = 0;
        return CN_OK;
    }
    const enum tmp_mode mode = which == LD_S_NODES || which == LD_S_KEYS || which == LD_S_NAMES ||
                                       which == LD_S_REJ_TEXT || which == LD_S_TERMV
                                   ? TMP_REWINDABLE
                                   : TMP_FORWARD;
    CN_TRY(tmp_stream_create(&st->exec->run, mode, &st->streams[which]));
    tmp_stream_grow(&st->streams[which]);
    if (!st->append && !st->synthetic) {
        if (which == LD_S_PROPS || which == LD_S_EPROPS || which == LD_S_LABELS) st->packed[which] = 8;
        if (which == LD_S_END2 && st->rank_map) st->packed[which] = 12;
        if (which == LD_S_IN && st->n_rels) st->packed[which] = 16;
        if (which == LD_S_RTYPE) st->packed[which] = 12;
        st->wide[which] = false;
    }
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

static void put_head(struct ld_state *st, struct ld_chunk **tail)
{
    struct run_ctx *run = &st->exec->run;
    struct ld_chunk *head = (*tail)->next;
    if (*tail == head)
        *tail = nullptr;
    else
        (*tail)->next = head->next;
    mem_slab_put(run->runtime, run->account, (mem_slab){head});
}

static void drop_head(struct ld_state *st, struct ld_chunk **tail)
{
    put_head(st, tail);
    (void)mem_grant_shrink(st->exec->run.runtime, st->exec->run.account, 1);
}

cn_status ld_stream_put(struct ld_state *st, uint32_t which, const uint8_t *bytes, uint32_t n)
{
    struct ld_chunk **tail = tail_of(st, which);
    if (tail && n && !st->streams[which].length && n <= sizeof(*tail)->bytes) {
        if (!*tail || n > sizeof(*tail)->bytes - (*tail)->used) {
            if (*tail && which == LD_S_END2 && st->packed[which] && !st->wide[which] && n > 32) {
                // Only dense batches contain multiple records, all of 16 bytes.
                uint32_t take = (uint32_t)(sizeof(*tail)->bytes - (*tail)->used);
                memcpy((*tail)->bytes + (*tail)->used, bytes, take);
                (*tail)->used += take;
                n -= take;
                bytes += take;
            }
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

/* The prefix comes first, so a fresh stream takes it and then the bytes already in temp, and replaces the old one. */
static cn_status unstage(struct ld_state *st, uint32_t which, struct ld_chunk **tail)
{
    struct tmp_stream *old = &st->streams[which];
    struct tmp_stream fresh;
    CN_TRY(tmp_stream_create(&st->exec->run, (enum tmp_mode)old->mode, &fresh));
    tmp_stream_grow(&fresh);
    cn_status status = CN_OK;
    for (struct ld_chunk *chunk = (*tail)->next; status == CN_OK; chunk = chunk->next) {
        status = tmp_stream_append(&fresh, (cn_slice){chunk->bytes + chunk->pos, chunk->used - chunk->pos});
        if (chunk == *tail) break;
    }
    if (status == CN_OK && old->length) {
        struct tmp_reader reader;
        status = tmp_reader_open(old, &reader);
        if (status == CN_OK) {
            for (uint32_t n = 1; status == CN_OK && n;) {
                uint8_t buf[2048];
                status = tmp_stream_read(&reader, buf, sizeof buf, &n);
                if (status == CN_OK) status = tmp_stream_append(&fresh, (cn_slice){buf, n});
            }
            tmp_reader_close(&reader);
            if (status == CN_EOF) status = CN_OK;
        }
    }
    if (status != CN_OK) {
        tmp_stream_drop(&fresh);
        return status;
    }
    tmp_stream_drop(old);
    *old = fresh;
    return CN_OK;
}

cn_status ld_stream_unstage(struct ld_state *st, uint32_t *freed)
{
    *freed = 0;
    for (uint32_t which = 0; which < LD_S_COUNT; which++) {
        struct ld_chunk **tail = tail_of(st, which);
        if (!tail || !*tail || !st->stream_open[which] || st->streams[which].sealed) continue;
        CN_TRY(unstage(st, which, tail));
        for (; *tail; ++*freed) put_head(st, tail);
    }
    return CN_OK;
}

cn_status ld_stream_seal(struct ld_state *st, uint32_t which)
{
    if (ld_synthetic_stream(st, which))
        return st->synth_put[which == LD_S_IN ? 0 : 1] == st->n_rels ? CN_OK : CN_ERR_INTERNAL;
    return tmp_stream_seal(&st->streams[which]);
}

cn_status ld_reader_open(struct ld_state *st, uint32_t reader, uint32_t which)
{
    struct ld_reader *r = &st->readers[reader];
    if (ld_synthetic_stream(st, which)) {
        st->synth_read[reader] = 0;
    } else {
        CN_TRY(tmp_reader_open(&st->streams[which], &r->reader));
        // A pass reads its streams in order: in slabs the grant grows by, the reader keeps reads on the disk ahead of
        // it.
        struct run_ctx *run = &st->exec->run;
        if (st->streams[which].sealed && mem_grant_grow(run->runtime, run->account, TMP_DEPTH)) {
            tmp_reader_buffer(&r->reader, TMP_DEPTH);
            r->grown = r->reader.ahead != nullptr;
            if (!r->grown) (void)mem_grant_shrink(run->runtime, run->account, TMP_DEPTH);
        }
    }
    r->open = true;
    st->readers[reader].stream = (uint8_t)which;
    return CN_OK;
}

void ld_reader_close(struct ld_state *st, uint32_t reader)
{
    if (!st->readers[reader].open) return;
    if (!ld_synthetic_stream(st, st->readers[reader].stream)) tmp_reader_close(&st->readers[reader].reader);
    if (st->readers[reader].grown) {
        struct run_ctx *run = &st->exec->run;
        (void)mem_grant_shrink(run->runtime, run->account, TMP_DEPTH);
        st->readers[reader].grown = false;
    }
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
        if (status == CN_EOF && k == 0) return got == 0 ? CN_EOF : CN_ERR_CORRUPT_TEMP;
        CN_TRY(status == CN_EOF ? CN_OK : status);
        got += k;
    }
    return CN_OK;
}

void ld_expand_key(uint8_t *dst, const uint8_t *src, uint32_t width)
{
    for (uint32_t i = 0; i < width; i += 4) {
        memset(dst + 2 * i, 0, 4);
        memcpy(dst + 2 * i + 4, src + i, 4);
    }
}

cn_status ld_read_var(struct ld_state *st, uint32_t reader, uint8_t *key, uint32_t *key_len, uint8_t *payload,
                      uint32_t *payload_len, uint32_t key_cap, uint32_t payload_cap)
{
    const uint8_t which = st->readers[reader].stream;
    if (ld_synthetic_stream(st, which)) {
        if (st->synth_read[reader] == st->n_rels) return CN_EOF;
        *key_len = ld_synthetic_record(st, which, st->synth_read[reader]++, key);
        *payload_len = 0;
        return CN_OK;
    }
    uint8_t head[4];
    CN_TRY(ld_read(st, reader, head, 4));
    uint32_t width = st->packed[which];
    if (width && base_le32(head) != UINT32_MAX) {
        uint8_t buf[20];
        memcpy(buf, head, 4);
        CN_TRY(ld_read(st, reader, buf + 4, width));
        *key_len = which == LD_S_END2 ? 32 : 2 * width;
        *payload_len = base_le32(buf + width);
        if (*key_len > key_cap || *payload_len > payload_cap) return CN_ERR_CORRUPT_TEMP;
        ld_expand_key(key, buf, width);
        if (which == LD_S_END2) {
            memset(key + 24, 0, 8);
            if (!*payload_len) {
                if (payload_cap < 16) return CN_ERR_CORRUPT_TEMP;
                memset(payload, 0, 16);
                *payload_len = 16;
                return CN_OK;
            }
        }
        return ld_read(st, reader, payload, *payload_len);
    }
    if (width) CN_TRY(ld_read(st, reader, head, 4));
    *key_len = base_le32(head);
    if (*key_len > key_cap) return CN_ERR_CORRUPT_TEMP;
    CN_TRY(ld_read(st, reader, key, *key_len));
    CN_TRY(ld_read(st, reader, head, 4));
    *payload_len = base_le32(head);
    if (*payload_len > payload_cap) return CN_ERR_CORRUPT_TEMP;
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
    uint32_t width = st->packed[which];
    if (width) {
        bool fits = key_len == (which == LD_S_END2 ? 32 : 2 * width);
        for (uint32_t i = 0; fits && i < width; i += 4) {
            fits = base_le32(key + 2 * i) == 0;
            memcpy(head + i, key + 2 * i + 4, 4);
        }
        if (fits && base_le32(head) != UINT32_MAX) {
            if (which == LD_S_END2 && base_le64(payload) == base_le64(payload + 8)) payload_len = 0;
            base_put_le32(head + width, payload_len);
            if (payload_len + width + 4 <= sizeof head) {
                if (payload_len) memcpy(head + width + 4, payload, payload_len);
                return ld_stream_put(st, which, head, width + 4 + payload_len);
            }
            CN_TRY(ld_stream_put(st, which, head, width + 4));
            return ld_stream_put(st, which, payload, payload_len);
        }
        st->wide[which] = true;
        base_put_le32(head, UINT32_MAX);
        CN_TRY(ld_stream_put(st, which, head, 4));
    }
    base_put_le32(head, key_len);
    if ((uint64_t)key_len + payload_len + 8 <= sizeof head) {
        if (key_len) memcpy(head + 4, key, key_len);
        base_put_le32(head + 4 + key_len, payload_len);
        if (payload_len) memcpy(head + 8 + key_len, payload, payload_len);
        return ld_stream_put(st, which, head, key_len + payload_len + 8);
    }
    CN_TRY(ld_stream_put(st, which, head, 4));
    CN_TRY(ld_stream_put(st, which, key, key_len));
    base_put_le32(head, payload_len);
    CN_TRY(ld_stream_put(st, which, head, 4));
    return ld_stream_put(st, which, payload, payload_len);
}

void ld_stream_drop(struct ld_state *st, uint32_t which)
{
    if (ld_synthetic_stream(st, which)) return;
    struct ld_chunk **tail = tail_of(st, which);
    while (tail && *tail) drop_head(st, tail);
    tmp_stream_drop(&st->streams[which]);
    st->stream_open[which] = false;
}

// The record bytes stay in their staging slabs. Each pass merges the buckets of the workers in input order.
enum : uint32_t {
    RADIX_PARTS = 16,
    RADIX_PER = MEM_SLAB_BYTES / 4,
    RADIX_SLABS = 2048,
    DIR_SIZE = MEM_SLAB_BYTES / sizeof(void *)
};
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
    uint32_t *pages[2][RADIX_SLABS];
    uint8_t **dir[8];
    uint32_t dirs, packed;
    uint8_t diff[32];
    uint64_t base;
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

static uint32_t *offset_at(struct ld_radix *r, uint32_t bank, uint32_t i)
{
    return &r->pages[bank][i / RADIX_PER][i % RADIX_PER];
}

static uint8_t *record_at(struct ld_radix *r, uint32_t offset)
{
    uint32_t page = offset / MEM_SLAB_BYTES;
    return r->dir[page / DIR_SIZE][page % DIR_SIZE] + offset % MEM_SLAB_BYTES;
}

static void histogram(void *ctx, uint32_t part)
{
    struct ld_radix *r = ctx;
    uint32_t *bins = r->bins[part];
    memset(bins, 0, sizeof r->bins[part]);
    uint32_t end = r->n * (part + 1) / r->parts;
    for (uint32_t i = r->n * part / r->parts; i < end; i++) bins[record_at(r, *offset_at(r, r->bank, i))[r->digit]]++;
}

static void scatter(void *ctx, uint32_t part)
{
    struct ld_radix *r = ctx;
    uint32_t *bins = r->bins[part];
    uint32_t end = r->n * (part + 1) / r->parts;
    for (uint32_t i = r->n * part / r->parts; i < end; i++) {
        uint32_t offset = *offset_at(r, r->bank, i);
        const uint8_t *key = record_at(r, offset);
        *offset_at(r, r->bank ^ 1, bins[key[r->digit]]++) = offset;
    }
}

void ld_radix_close(struct ld_state *st)
{
    struct ld_radix *r = st->radix;
    struct run_ctx *run = &st->exec->run;
    uint32_t grant = 4 + r->dirs + 2 * r->slabs + (r->split ? PART_GRANT : 0);
    for (uint32_t b = 0; b < 2; b++)
        for (uint32_t i = 0; i < r->slabs; i++)
            if (r->pages[b][i]) mem_slab_put(run->runtime, run->account, (mem_slab){r->pages[b][i]});
    for (uint32_t i = 0; i < r->dirs; i++)
        if (r->dir[i]) mem_slab_put(run->runtime, run->account, (mem_slab){r->dir[i]});
    ld_stream_drop(st, r->which);
    mem_slab_put(run->runtime, run->account, (mem_slab){r});
    (void)mem_grant_shrink(run->runtime, run->account, grant);
    st->radix = nullptr;
    st->sorter_open = false;
}

cn_status ld_radix_next(struct ld_state *st, uint32_t len)
{
    struct ld_radix *r = st->radix;
    if (st->reuse_edges && r->which == LD_S_END2) {
        r->base = st->rel_base;
        while (r->pos < r->n) {
            uint8_t *row = record_at(r, *offset_at(r, r->bank, r->pos));
            if (base_le32(row + 12)) break;
            base_put_le32(row + 12, r->pos++);
            st->rel_next++;
        }
    }
    if (r->pos == r->n) return CN_EOF;
    if (len != r->width) return CN_ERR_CORRUPT_TEMP;
    const uint8_t *key = record_at(r, *offset_at(r, r->bank, r->pos++));
    uint32_t width = r->packed ? r->packed : len;
    if (r->packed)
        ld_expand_key(st->work.ptr, key, width);
    else
        memcpy(st->work.ptr, key, len);
    st->rec_len = base_le32(key + width);
    if (st->rec_len) memcpy(st->pay.ptr, key + width + 4, st->rec_len);
    return CN_OK;
}

static void radix_passes(struct ld_state *st, struct ld_radix *r, uint32_t start, uint32_t end)
{
    for (uint32_t digit = end; digit-- > start;) {
        if (!r->diff[digit]) continue;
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
}

cn_status ld_radix_sort(struct ld_state *st, uint32_t which, uint32_t width)
{
    struct ld_chunk **tail = tail_of(st, which);
    if (!tail || !*tail || st->streams[which].length || !width || width > 32 || width % 8) return CN_OK;
    if (st->wide[which]) return CN_OK;
    uint32_t packed = st->packed[which], bytes = packed ? packed : width;
    uint32_t header = packed ? 0 : 4, last = packed ? 4 : 8;
    uint64_t n = 0;
    uint32_t chunks = 0, diff[8] = {0};
    const uint8_t *prev = nullptr;
    bool ordered = true, suffix = true, small = true;
    struct ld_chunk *chunk = *tail;
    do {
        chunk = chunk->next;
        chunks++;
        for (uint32_t off = 0; off < chunk->used;) {
            const uint8_t *row = chunk->bytes + off;
            if (chunk->used - off < header + bytes + 4 || (header && base_le32(row) != width)) return CN_OK;
            const uint8_t *key = row + header;
            uint32_t len = base_le32(key + bytes);
            if (len > 84) small = false;
            if (len > chunk->used - off - header - bytes - 4) return CN_OK;
            if ((which == LD_S_PROPS || which == LD_S_EPROPS) && len && key[bytes + 4] == FMT_TAG_LOB_REF) return CN_OK;
            if (which == LD_S_END2 && len != 16 && !(packed && len == 0)) return CN_OK;
            if (prev) {
                if (ordered && memcmp(prev, key, bytes) > 0) ordered = false;
                if (suffix && memcmp(prev + bytes - last, key + bytes - last, last) > 0) suffix = false;
                for (uint32_t i = 0; i < bytes / 4; i++) {
                    uint32_t a, b;
                    memcpy(&a, prev + i * 4, 4);
                    memcpy(&b, key + i * 4, 4);
                    diff[i] |= a ^ b;
                }
            }
            prev = key;
            n++;
            off += header + bytes + 4 + len;
        }
    } while (chunk != *tail);
    if (chunks > 8 * DIR_SIZE || n > RADIX_SLABS * RADIX_PER) return CN_OK;
    struct run_ctx *run = &st->exec->run;
    uint32_t pages = ((uint32_t)n + RADIX_PER - 1) / RADIX_PER;
    uint32_t dirs = (chunks + DIR_SIZE - 1) / DIR_SIZE;
    uint32_t grant = 4 + dirs + 2 * pages;
    if (!mem_grant_grow(run->runtime, run->account, grant)) {
        if (st->merge_extra <= 30) return CN_OK;
        uint32_t held = st->merge_extra - 30;
        if (held > grant) held = grant;
        if (held < grant && !mem_grant_grow(run->runtime, run->account, grant - held)) return CN_OK;
        st->merge_extra -= held;
    }
    mem_slab slab;
    cn_status status = mem_slab_get(run->runtime, run->account, &slab);
    if (status != CN_OK) {
        (void)mem_grant_shrink(run->runtime, run->account, grant);
        return status;
    }
    struct ld_radix *r = st->radix = slab.ptr;
    memset(r, 0, sizeof *r);
    st->sorter_open = true;
    r->which = which;
    r->slabs = pages;
    r->dirs = dirs;
    r->packed = packed;
    memcpy(r->diff, diff, sizeof diff);
    for (uint32_t i = 0; i < dirs; i++) {
        CN_TRY(mem_slab_get(run->runtime, run->account, &slab));
        r->dir[i] = slab.ptr;
    }
    r->split = small && pages >= 2 * RANGES && mem_grant_grow(run->runtime, run->account, PART_GRANT);
    r->width = width;
    r->parts = pages < RADIX_PARTS ? pages : RADIX_PARTS;
    for (uint32_t b = 0; b < 2; b++)
        for (uint32_t i = 0; i < pages; i++) {
            CN_TRY(mem_slab_get(run->runtime, run->account, &slab));
            r->pages[b][i] = slab.ptr;
        }
    for (uint32_t i = 0; i < chunks; i++) {
        chunk = chunk->next;
        r->dir[i / DIR_SIZE][i % DIR_SIZE] = chunk->bytes;
        for (uint32_t off = 0; off < chunk->used;) {
            const uint8_t *key = chunk->bytes + off + header;
            *offset_at(r, 0, r->n++) = i * MEM_SLAB_BYTES + off + header;
            off += header + bytes + 4 + base_le32(key + bytes);
        }
    }
    if (!ordered) radix_passes(st, r, 0, suffix ? bytes - last : bytes);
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
    // The rank replaces the input sequence, and the first side offset becomes the property set.
    uint8_t *row = record_at(r, *offset_at(r, r->bank, r->pos - 1));
    if (r->packed) {
        uint32_t rank = r->pos - 1;
        r->base = st->rel_base;
        if (base_le32(row + 12)) {
            rank |= 1u << 31;
            base_put_le64(row + 16, props);
        }
        base_put_le32(row + 12, rank);
        return;
    }
    base_put_be64(row + 24, id);
    base_put_le32(row + 32, 8);
    base_put_le64(row + 36, props);
}

// Each worker has four bytes per row in the idle bank for leaf separators. Only small rows are split, so at least 32
// fit on a page.
static uint8_t *range_cell(struct range *part, uint32_t i)
{
    struct ld_radix *r = part->run;
    uint32_t slab = part->first / RADIX_PER + i / (MEM_SLAB_BYTES / CELL_BYTES);
    CN_ASSERT(slab < (part->end + RADIX_PER - 1) / RADIX_PER);
    return (uint8_t *)r->pages[r->bank ^ 1][slab] + (i * CELL_BYTES) % MEM_SLAB_BYTES;
}

static cn_slice tree_row(struct ld_radix *r, uint32_t i, uint8_t *key)
{
    const uint8_t *row = record_at(r, *offset_at(r, r->bank, i));
    if (!r->packed) {
        memcpy(key, row, r->width);
        return (cn_slice){row + r->width + 4, base_le32(row + r->width)};
    }
    if (r->which != LD_S_END2) {
        ld_expand_key(key, row, r->packed);
        return (cn_slice){row + r->packed + 4, base_le32(row + r->packed)};
    }
    uint32_t rank = base_le32(row + 12);
    uint64_t id = r->base + (rank & 0x7fffffffu);
    if (r->tag == FMT_KS_RTYPE) {
        ld_expand_key(key, row + 4, 4);
        ld_expand_key(key + 8, row, 4);
        base_put_be64(key + 16, id);
    } else {
        ld_expand_key(key, row, 12);
        base_put_be64(key + 24, id);
        if (r->tag == FMT_KS_OUT) {
            static const uint8_t empty[8];
            return (cn_slice){rank >> 31 ? row + 16 : empty, 8};
        }
        memcpy(key + 4, row + 8, 4);
        memcpy(key + 20, row, 4);
    }
    return (cn_slice){nullptr, 0};
}

static void save_cell(void *ctx, const struct fmt_inner_cell *cell)
{
    struct range *part = ctx;
    uint8_t *slot = range_cell(part, part->cells++);
    struct fmt_inner_cell copy = *cell;
    uint8_t key[32];
    if (!copy.key.len && part->first) {
        struct ld_radix *r = part->run;
        (void)tree_row(r, part->first, key);
        copy.key = (cn_slice){key, r->width};
    }
    base_wcursor dst = {slot, slot + CELL_BYTES};
    CN_ASSERT(fmt_inner_cell_encode(&copy, &dst));
}

static cn_status build_run(struct ld_state *st, struct ld_radix *r, struct range *part)
{
    uint8_t key[42] = {(uint8_t)(r->tag >> 8), (uint8_t)r->tag};
    base_put_be64(key + 2, st->instance);
    for (; part->pos < part->end; part->pos++) {
        cn_slice value = tree_row(r, part->pos, key + 10);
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

static cn_status build_pending(struct ld_state *st)
{
    // Allocate the staging owners on the statement worker. Each worker returns its freeze wait to the parent.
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
        if (r->split && r->status == CN_WAIT) r->status = store_tree_build_end(&r->build, &r->wait, &st->refs[r->ref]);
        if (r->status == CN_WAIT) st->wait = r->wait;
        CN_TRY(r->status);
    }
    return CN_OK;
}

cn_status ld_runs_build(struct ld_state *st)
{
    for (;;) {
        CN_TRY(build_pending(st));
        struct ld_radix *r = st->pending[0];
        if (!r->packed || r->which != LD_S_END2 || r->tag == FMT_KS_IN) break;
        // OUT is ordered by source and then by id within each type. Stable passes on the type give RTYPE. Stable passes
        // on the destination then give IN, without another copy.
        CN_ASSERT(st->n_pending == 1);
        bool out = r->tag == FMT_KS_OUT;
        radix_passes(st, r, out ? 4 : 8, out ? 8 : 12);
        r->tag = out ? FMT_KS_RTYPE : FMT_KS_IN;
        r->width = out ? 24 : 32;
        r->ref = out ? 6 : 5;
        r->open = false;
        memset(r->ranges, 0, sizeof r->ranges);
    }
    ld_runs_close(st);
    return CN_OK;
}
