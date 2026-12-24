/* Parquet nested columns. The records of each nested leaf are keyed by row, then for each list above the leaf by the
 * list's first rank and the item's index, then by the leaf's rank, and one sort puts the row group in document order.
 * The column of a row is then built from its records in two walks with an explicit stack: one checks the records
 * against the schema and measures each container, and the other writes. The entries of a string-keyed MAP are sorted by
 * key when the map closes in the first walk; the second visits them in that order. */
#include "io_parquet.h"
#include "pc.h"
#include "sort.h"

#include <string.h>

enum : uint32_t {
    N_HEAD = 10, /* a sorted record's payload: definition level u32, tag u8, where u8, length u32, then the body or its
                  * offset in the cells stream */
    N_REC = 12,  /* a nested record's head: key length u64, payload length u32 */
    N_BUF = 512,
    SORT_KEY = 16384, /* a map key's bytes the sorter sees; longer keys that tie compare their rest */
    CMP_BYTES = 4096,
};
static_assert(SORT_KEY <= PQ_MAP_BYTES && 2 * CMP_BYTES <= PQ_KEY_BYTES);

enum : uint8_t { IN_NESTED, IN_CELLS };
enum : uint8_t { TOP_TREE, TOP_CELL, TOP_LEAF }; /* a VARIANT column's value: built here, a binary, a primitive */
/* How the items of a frame are encoded: in the engine's own encoding, as the [metadata, value] list of a raw VARIANT,
 * or as the items of a Variant container inside its value. */
enum : uint8_t { ENC_OURS, ENC_WRAP, ENC_VARIANT };

struct level {
    uint32_t item;
    uint32_t first_rank;
    uint64_t index;
};
enum : uint32_t { LEVELS_WIN = PQ_MAP_BYTES / sizeof(struct level) };

/* The sort phase: a leaf's levels (paged past LEVELS_WIN), the key being built, and where its records go. */
struct feed {
    struct io_reader_state *reader;
    struct sorter sorter;
    struct tmp_stream spill; /* deep: keys past the window, records here first */
    struct pc_array levels;
    uint32_t fill; /* the key's bytes in the window */
    bool deep;
    bool levels_open;
};

/* An entry of a string-keyed MAP: where its records and containers start, its index, and its key. */
struct entry {
    uint64_t pos;
    uint64_t pre;
    uint64_t e;
    uint64_t key_at;
    uint32_t key_len;
    uint32_t win; /* the key's copy in the window, while the map sorts there */
    uint8_t src;
    uint8_t pad[7];
};

/* A container's counts from the first walk, by pre-order index. */
struct size_rec {
    uint64_t count;
    uint64_t body;
    uint64_t pos_end;
    uint64_t pre_end;
    uint64_t order_at;
    uint64_t aux; /* a raw VARIANT's value length, a Variant object's largest field id */
};

struct frame {
    struct pq_node node;
    uint64_t pre;
    uint64_t n;     /* items done */
    uint64_t total; /* second walk: items to write */
    uint64_t acc;   /* first walk: the items' bytes */
    uint64_t order;
    uint64_t pos_end;
    uint64_t pre_end;
    struct entry entry;      /* a string MAP's pair */
    struct pq_variant shred; /* a shredded object's value, which holds its other fields */
    uint64_t shred_next;     /* the next of them */
    uint64_t shred_count;
    uint64_t meta_at; /* the enclosing VARIANT's metadata, in the cells stream */
    uint64_t meta_len;
    uint64_t max_id;
    uint32_t child; /* a struct's or pair's next child */
    uint64_t plen;  /* the node's key prefix */
    uint64_t cplen; /* its children's */
    bool root;
    bool bare; /* a string MAP's pair: its key and value go straight into the map */
    uint8_t enc;
};

static_assert(sizeof(struct frame) <= PC_ELEM_MAX);

struct rec {
    uint64_t next;
    uint64_t body;
    uint64_t key_at;
    uint64_t key_len;
    uint32_t def;
    uint32_t len;
    uint8_t tag;
    uint8_t src;
};

struct nest {
    struct io_reader_state *reader;
    struct pc_stack frames;
    struct pc_array sizes;
    struct pc_stack pending;
    struct pc_array order;
    struct pc_array ties;
    struct pc_array deep; /* the expected key past the window, in 4-byte words */
    struct sorter sorter;
    uint64_t start;
    uint64_t pos;
    uint64_t pre;
    uint64_t n_order;
    uint64_t top_acc;
    uint64_t skip;    /* leading bytes not passed on */
    uint64_t matched; /* the record at pos agrees with the expected key on this many bytes */
    io_piece_fn *piece;
    void *piece_ctx;
    struct pq_variant top_cell; /* a VARIANT column's value, when not shredded in this row */
    struct rec top_rec;         /* or its shredded primitive */
    struct pq_variant shred;    /* the value of the shredded object visit opens next */
    uint64_t shred_count;
    uint8_t top_kind;
    uint8_t top_tag;
    uint32_t out_len;
    uint32_t top;
    uint32_t col;
    bool measure;
    bool top_null;
    bool ties_open;
    bool sorter_open;
    bool deep_open;
    bool raw;
};

static uint8_t *win(struct nest *n, uint32_t off)
{
    return pq_win(n->reader, off);
}

static uint8_t *area(struct nest *n, uint32_t off)
{
    return pq_win(n->reader, PQ_WIN_WORK + PQ_WORK_NESTED + off);
}

static void put_be(uint8_t *dst, uint64_t value, uint32_t n)
{
    for (uint32_t idx = 0; idx < n; idx++) dst[idx] = (uint8_t)(value >> (8 * (n - 1 - idx)));
}

static uint64_t be(const uint8_t *src, uint32_t n)
{
    uint64_t value = 0;
    for (uint32_t idx = 0; idx < n; idx++) value = value << 8 | src[idx];
    return value;
}

static struct tmp_stream *stream_of(struct io_reader_state *reader, uint8_t src)
{
    return src == IN_NESTED ? &pq_of(reader)->nested : &pq_of(reader)->cells;
}

/* seq orders equal keys, because the sorter does not accept two equal (key, seq) pairs. */
static cn_status sort_put(struct sorter *sorter, const uint8_t *key, uint32_t key_len, uint64_t seq,
                          const uint8_t *payload, uint32_t len)
{
    bool stored = false;
    CN_TRY(sort_add(sorter, key, key_len, seq, payload, len, &stored));
    if (stored) return CN_OK;
    for (bool done = false; !done;) CN_TRY(sort_spill_step(sorter, &done));
    CN_TRY(sort_add(sorter, key, key_len, seq, payload, len, &stored));
    return stored ? CN_OK : CN_ERR_INTERNAL;
}

/* The head of a nested record, in the nested stream and in the spill: key length u64, payload length u32. */
static cn_status rec_head(struct tmp_stream *stream, uint64_t key_len, uint32_t payload_len)
{
    uint8_t head[N_REC];
    base_put_le_n(head, key_len, 8);
    base_put_le_n(head + 8, payload_len, 4);
    return tmp_stream_append(stream, (cn_slice){head, sizeof(head)});
}

static cn_status level_at(struct feed *feed, uint32_t idx, struct level *lvl)
{
    if (idx >= LEVELS_WIN) return pc_array_get(&feed->levels, idx - LEVELS_WIN, lvl);
    memcpy(lvl, pq_win(feed->reader, PQ_WIN_MAP) + (size_t)idx * sizeof(*lvl), sizeof(*lvl));
    return CN_OK;
}

static cn_status level_set(struct feed *feed, uint32_t idx, const struct level *lvl)
{
    if (idx < LEVELS_WIN) {
        memcpy(pq_win(feed->reader, PQ_WIN_MAP) + (size_t)idx * sizeof(*lvl), lvl, sizeof(*lvl));
        return CN_OK;
    }
    if (!feed->levels_open) {
        CN_TRY(pc_array_open(&feed->levels, &feed->reader->ctx->run, sizeof(*lvl), 0));
        feed->levels_open = true;
    }
    return pc_array_set(&feed->levels, idx - LEVELS_WIN, lvl);
}

/* The bytes of a key collect in the window; the full windows of a deep key go to the spill. */
static cn_status key_put(struct feed *feed, uint64_t value, uint32_t len)
{
    uint8_t *key = pq_win(feed->reader, PQ_WIN_KEY);
    uint8_t bytes[8];
    put_be(bytes, value, len);
    for (uint32_t idx = 0; idx < len; idx++) {
        if (feed->fill == PQ_KEY_BYTES) {
            CN_ASSERT(feed->deep);
            CN_TRY(tmp_stream_append(&feed->spill, (cn_slice){key, PQ_KEY_BYTES}));
            feed->fill = 0;
        }
        key[feed->fill++] = bytes[idx];
    }
    return CN_OK;
}

static cn_status level_error(struct io_reader_state *reader, const struct pq_slot *slot, const char *reason)
{
    (void)io_source_error(reader, CN_ERR_IMPORT_CORRUPT, slot->chunk.start, reason);
    return CN_ERR_IMPORT_CORRUPT;
}

/* Puts the leaf's records in [slot->cursor, end) into the sorter or the spill. The item index at each list comes from
 * the repetition levels: there is one counter per list, which is reset when a list above it repeats. */
static cn_status leaf_feed(struct feed *feed, const struct pq_slot *slot, uint64_t end)
{
    struct io_reader_state *reader = feed->reader;
    struct io_read_parquet *pstate = pq_of(reader);
    uint32_t depth = slot->leaf.max_rep;
    struct pq_node node;
    CN_TRY(pq_node_get(reader, slot->leaf.node, &node));
    uint32_t rank = node.first_rank;
    for (uint32_t k = depth, up = node.parent;;) {
        if (up == PQ_NONE) {
            if (k != 0) return CN_ERR_CORRUPT_TEMP;
            break;
        }
        CN_TRY(pq_node_get(reader, up, &node));
        if (node.kind == PQ_N_LIST) {
            if (k == 0) return CN_ERR_CORRUPT_TEMP;
            CN_TRY(level_set(feed, --k, &(struct level){.item = node.item, .first_rank = node.first_rank}));
        }
        up = node.parent;
    }
    uint8_t payload[N_HEAD + PQ_NEST_INLINE];
    uint64_t rows = 0;
    uint32_t open = 0; /* the lists with an item at the previous record */
    for (uint64_t pos = slot->cursor; pos < end;) {
        uint8_t head[PQ_LEVELS_HEAD + PQ_RECORD_HEAD];
        if (end - pos < sizeof(head)) return CN_ERR_CORRUPT_TEMP;
        CN_TRY(tmp_stream_read_exact(&pstate->cells, pos, head, sizeof(head)));
        uint32_t def = (uint32_t)base_le_n(head, 4);
        uint32_t rep = (uint32_t)base_le_n(head + 4, 4);
        uint32_t len = (uint32_t)base_le_n(head + 9, 4);
        uint64_t body = pos + sizeof(head);
        if (len > end - body) return CN_ERR_CORRUPT_TEMP;
        pos = body + len;
        struct level lvl;
        uint32_t deep = 0;
        for (; deep < depth; deep++) {
            CN_TRY(level_at(feed, deep, &lvl));
            if (def < lvl.item) break;
        }
        if (rep == 0) {
            if (rows == pstate->group_rows)
                return level_error(reader, slot, "Parquet nested leaf holds more rows than its row group");
            rows++;
        } else if (rows == 0 || rep > open || rep > deep) {
            return level_error(reader, slot, "Parquet repetition level without its list");
        }
        for (uint32_t idx = rep > 0 ? rep - 1 : 0; idx < depth; idx++) {
            CN_TRY(level_at(feed, idx, &lvl));
            lvl.index = idx + 1 == rep ? lvl.index + 1 : 0;
            CN_TRY(level_set(feed, idx, &lvl));
        }
        open = deep;
        base_put_le_n(payload, def, 4);
        payload[4] = head[8];
        // A VARIANT's binaries stay in the cells stream, where its decoder reads them.
        payload[5] = len <= PQ_NEST_INLINE && !slot->leaf.vbin ? IN_NESTED : IN_CELLS;
        base_put_le_n(payload + 6, len, 4);
        uint32_t payload_len = N_HEAD;
        if (payload[5] == IN_NESTED) {
            CN_TRY(tmp_stream_read_exact(&pstate->cells, body, payload + N_HEAD, len));
            payload_len += len;
        } else {
            base_put_le_n(payload + N_HEAD, body, 8);
            payload_len += 8;
        }
        if (feed->deep) CN_TRY(rec_head(&feed->spill, 12 + 12 * (uint64_t)deep, payload_len));
        feed->fill = 0;
        CN_TRY(key_put(feed, rows - 1, 8));
        for (uint32_t idx = 0; idx < deep; idx++) {
            CN_TRY(level_at(feed, idx, &lvl));
            CN_TRY(key_put(feed, lvl.first_rank, 4));
            CN_TRY(key_put(feed, lvl.index, 8));
        }
        CN_TRY(key_put(feed, rank, 4));
        const uint8_t *key = pq_win(reader, PQ_WIN_KEY);
        if (!feed->deep) {
            CN_TRY(sort_put(&feed->sorter, key, feed->fill, pos, payload, payload_len));
            continue;
        }
        CN_TRY(tmp_stream_append(&feed->spill, (cn_slice){key, feed->fill}));
        CN_TRY(tmp_stream_append(&feed->spill, (cn_slice){payload, payload_len}));
    }
    if (rows != pstate->group_rows)
        return level_error(reader, slot, "Parquet nested leaf holds fewer rows than its row group");
    return CN_OK;
}

static cn_status drain(struct io_reader_state *reader, struct sorter *sorter)
{
    struct tmp_stream *nested = &pq_of(reader)->nested;
    CN_TRY(tmp_stream_create(&reader->ctx->run, TMP_REWINDABLE, nested));
    for (;;) {
        cn_slice key;
        cn_slice payload;
        cn_status status = sort_next(sorter, &key, &payload);
        if (status == CN_EOF) break;
        CN_TRY(status);
        CN_TRY(rec_head(nested, key.len, (uint32_t)payload.len));
        CN_TRY(tmp_stream_append(nested, key));
        CN_TRY(tmp_stream_append(nested, payload));
    }
    return tmp_stream_seal(nested);
}

/* One pass over the spilled records, in the order that the previous pass left (spill order for the first pass), sorted
 * by the bytes of their keys from pass * PQ_KEY_BYTES. The sorter keeps that order for equal chunks. */
static cn_status chunk_pass(struct feed *feed, struct tmp_stream *order, uint64_t *count, uint64_t pass, bool first)
{
    struct run_ctx *run = &feed->reader->ctx->run;
    uint8_t *key = pq_win(feed->reader, PQ_WIN_KEY);
    uint64_t from = pass * PQ_KEY_BYTES;
    uint64_t pos = 0;
    uint64_t seq = 0;
    for (; first ? pos < feed->spill.length : seq < *count; seq++) {
        uint8_t head[N_REC];
        if (!first) {
            CN_TRY(tmp_stream_read_exact(order, 8 * seq, head, 8));
            pos = base_le_n(head, 8);
        }
        CN_TRY(tmp_stream_read_exact(&feed->spill, pos, head, N_REC));
        uint64_t key_len = base_le_n(head, 8);
        uint64_t left = key_len > from ? key_len - from : 0;
        uint32_t take = left < PQ_KEY_BYTES ? (uint32_t)left : PQ_KEY_BYTES;
        CN_TRY(tmp_stream_read_exact(&feed->spill, pos + N_REC + from, key, take));
        uint8_t place[8];
        base_put_le_n(place, pos, 8);
        CN_TRY(sort_put(&feed->sorter, key, take, seq, place, sizeof(place)));
        if (first) pos += N_REC + key_len + base_le_n(head + 8, 4);
    }
    *count = seq;
    for (bool ready = false; !ready;) CN_TRY(sort_finish_step(&feed->sorter, &ready));
    tmp_stream_drop(order);
    struct tmp_stream *out = pass > 0 ? order : &pq_of(feed->reader)->nested;
    CN_TRY(tmp_stream_create(run, TMP_REWINDABLE, out));
    uint8_t *buf = pq_win(feed->reader, PQ_WIN_PEEK);
    for (;;) {
        cn_slice unused;
        cn_slice payload;
        cn_status status = sort_next(&feed->sorter, &unused, &payload);
        if (status == CN_EOF) break;
        CN_TRY(status);
        if (payload.len != 8) return CN_ERR_CORRUPT_TEMP;
        if (pass > 0) {
            CN_TRY(tmp_stream_append(out, payload));
            continue;
        }
        pos = base_le_n(payload.ptr, 8);
        uint8_t head[N_REC];
        CN_TRY(tmp_stream_read_exact(&feed->spill, pos, head, N_REC));
        for (uint64_t left = N_REC + base_le_n(head, 8) + base_le_n(head + 8, 4); left > 0;) {
            uint32_t take = left < PQ_KEY_BYTES ? (uint32_t)left : PQ_KEY_BYTES;
            CN_TRY(tmp_stream_read_exact(&feed->spill, pos, buf, take));
            CN_TRY(tmp_stream_append(out, (cn_slice){buf, take}));
            pos += take;
            left -= take;
        }
    }
    return tmp_stream_seal(out);
}

/* Keys longer than the window are sorted by one chunk per pass, the last chunk first. Each pass keeps the order of the
 * one before for equal chunks, so the pass over the first chunk leaves the records in key order. The cells stream waits
 * as saved bytes, so a pass holds only the sorter, the read slabs of the spill and of the order, and the window. */
static cn_status chunk_passes(struct feed *feed)
{
    struct io_read_parquet *pstate = pq_of(feed->reader);
    struct run_ctx *run = &feed->reader->ctx->run;
    CN_TRY(tmp_stream_seal(&feed->spill));
    uint8_t saved[TMP_SAVED_BYTES];
    tmp_stream_save(&pstate->cells, saved);
    const struct sort_spec spec = {
        .slabs = SORT_SLABS_LONG_MIN, .prefix_len = SORT_PREFIX_MAX, .long_keys = true, .limit = UINT64_MAX};
    struct tmp_stream order = {0};
    uint64_t count = 0;
    cn_status status = CN_OK;
    uint64_t passes = (pstate->key_max - 1) / PQ_KEY_BYTES + 1;
    for (uint64_t pass = passes; status == CN_OK && pass-- > 0;) {
        status = sort_open(&feed->sorter, run, &spec);
        if (status == CN_OK) status = chunk_pass(feed, &order, &count, pass, pass + 1 == passes);
        sort_close(&feed->sorter);
    }
    tmp_stream_drop(&order);
    cn_status loaded = tmp_stream_load(run, saved, &pstate->cells);
    return status != CN_OK ? status : loaded;
}

cn_status pq_nested_sort(struct io_reader_state *reader)
{
    struct io_read_parquet *pstate = pq_of(reader);
    pstate->sorts_opened++;
    struct feed feed = {.reader = reader, .deep = pstate->key_max > PQ_KEY_BYTES};
    bool long_keys = pstate->key_max > SORT_PREFIX_MAX;
    struct sort_spec spec = {.slabs = long_keys ? SORT_SLABS_LONG_MIN : SORT_SLABS_MIN,
                             .prefix_len = long_keys ? SORT_PREFIX_MAX : (uint32_t)pstate->key_max,
                             .long_keys = long_keys,
                             .limit = UINT64_MAX};
    cn_status status = feed.deep ? tmp_stream_create(&reader->ctx->run, TMP_REWINDABLE, &feed.spill)
                                 : sort_open(&feed.sorter, &reader->ctx->run, &spec);
    struct pq_slot slot;
    struct pq_slot next;
    if (status == CN_OK) status = pq_slot_get(reader, 0, &next);
    for (uint32_t leaf = 0; leaf < pstate->n_leaves && status == CN_OK; leaf++) {
        slot = next;
        uint64_t end = pstate->cells.length;
        if (leaf + 1 < pstate->n_leaves) {
            status = pq_slot_get(reader, leaf + 1, &next);
            end = next.cursor;
        }
        if (status == CN_OK && slot.leaf.nested) status = leaf_feed(&feed, &slot, end);
    }
    if (feed.levels_open) pc_array_close(&feed.levels);
    if (feed.deep) {
        if (status == CN_OK) status = chunk_passes(&feed);
        tmp_stream_drop(&feed.spill);
        return status;
    }
    for (bool ready = false; status == CN_OK && !ready;) status = sort_finish_step(&feed.sorter, &ready);
    if (status == CN_OK) status = drain(reader, &feed.sorter);
    sort_close(&feed.sorter);
    return status;
}

static cn_status bad(struct nest *n, const char *reason)
{
    const struct io_read_parquet *pstate = pq_of(n->reader);
    return io_row_error(n->reader, CN_ERR_IMPORT_CORRUPT, pstate->record + pstate->row + 1, n->col, 0, reason,
                        (cn_slice){nullptr, 0});
}

static const char *const disagree = "Parquet nested leaves disagree";

/* The record at n->pos; *found is false at the end of the stream. */
static cn_status peek(struct nest *n, struct rec *rec, bool *found)
{
    struct tmp_stream *nested = &pq_of(n->reader)->nested;
    *found = n->pos < nested->length;
    if (!*found) return CN_OK;
    uint8_t head[N_REC + N_HEAD + 8];
    CN_TRY(tmp_stream_read_exact(nested, n->pos, head, N_REC));
    rec->key_at = n->pos + N_REC;
    rec->key_len = base_le_n(head, 8);
    uint32_t payload = (uint32_t)base_le_n(head + 8, 4);
    if (rec->key_len > nested->length - rec->key_at || payload < N_HEAD) return CN_ERR_CORRUPT_TEMP;
    uint64_t place = rec->key_at + rec->key_len;
    CN_TRY(tmp_stream_read_exact(nested, place, head + N_REC, N_HEAD));
    rec->def = (uint32_t)base_le_n(head + N_REC, 4);
    rec->tag = head[N_REC + 4];
    rec->src = head[N_REC + 5];
    rec->len = (uint32_t)base_le_n(head + N_REC + 6, 4);
    if (rec->src == IN_NESTED) {
        if (payload != N_HEAD + rec->len || payload > nested->length - place) return CN_ERR_CORRUPT_TEMP;
        rec->body = place + N_HEAD;
    } else {
        if (payload != N_HEAD + 8 || rec->src != IN_CELLS) return CN_ERR_CORRUPT_TEMP;
        CN_TRY(tmp_stream_read_exact(nested, place + N_HEAD, head + N_REC + N_HEAD, 8));
        rec->body = base_le_n(head + N_REC + N_HEAD, 8);
    }
    rec->next = place + payload;
    return CN_OK;
}

static void seek(struct nest *n, uint64_t pos)
{
    n->pos = pos;
    n->matched = 0;
}

/* The expected key: its first PQ_KEY_BYTES are in the window and the rest is paged. Its parts sit at multiples of 4. */
static cn_status expect_put(struct nest *n, uint64_t off, uint64_t value, uint32_t len)
{
    if (off < n->matched) n->matched = off;
    uint8_t bytes[8];
    put_be(bytes, value, len);
    for (uint32_t idx = 0; idx < len; idx += 4, off += 4) {
        if (off < PQ_KEY_BYTES) {
            memcpy(win(n, PQ_WIN_KEY + (uint32_t)off), bytes + idx, 4);
            continue;
        }
        if (!n->deep_open) {
            CN_TRY(pc_array_open(&n->deep, &n->reader->ctx->run, 4, 0));
            n->deep_open = true;
        }
        CN_TRY(pc_array_set(&n->deep, (off - PQ_KEY_BYTES) / 4, bytes + idx));
    }
    return CN_OK;
}

static cn_status expect_get(struct nest *n, uint64_t off, uint8_t *dst, uint32_t len)
{
    for (uint32_t idx = 0; idx < len; idx += 4, off += 4) {
        if (off < PQ_KEY_BYTES)
            memcpy(dst + idx, win(n, PQ_WIN_KEY + (uint32_t)off), 4);
        else
            CN_TRY(pc_array_get(&n->deep, (off - PQ_KEY_BYTES) / 4, dst + idx));
    }
    return CN_OK;
}

/* *same is set when the record's key starts with the first len bytes of the expected key; only the bytes past matched
 * are read. */
static cn_status key_match(struct nest *n, const struct rec *rec, uint64_t len, bool *same)
{
    struct tmp_stream *nested = &pq_of(n->reader)->nested;
    uint8_t *lhs = win(n, PQ_WIN_PEEK);
    uint8_t *rhs = lhs + CMP_BYTES;
    *same = rec->key_len >= len;
    for (uint64_t off = n->matched; *same && off < len; off += CMP_BYTES) {
        uint32_t take = len - off < CMP_BYTES ? (uint32_t)(len - off) : CMP_BYTES;
        CN_TRY(tmp_stream_read_exact(nested, rec->key_at + off, lhs, take));
        CN_TRY(expect_get(n, off, rhs, take));
        *same = memcmp(lhs, rhs, take) == 0;
    }
    if (*same && len > n->matched) n->matched = len;
    return CN_OK;
}

/* The key part of the record at off, big-endian; the caller has checked that the key is long enough. */
static cn_status key_part(struct nest *n, const struct rec *rec, uint64_t off, uint32_t len, uint64_t *value)
{
    uint8_t bytes[8];
    CN_TRY(tmp_stream_read_exact(&pq_of(n->reader)->nested, rec->key_at + off, bytes, len));
    *value = be(bytes, len);
    return CN_OK;
}

static cn_status emit(struct nest *n, const uint8_t *bytes, uint64_t len)
{
    uint8_t *buf = area(n, PQ_VARIANT_OUT);
    while (len > 0) {
        uint64_t take = n->skip < len ? n->skip : len;
        if (take == 0) {
            take = N_BUF - n->out_len < len ? N_BUF - n->out_len : len;
            memcpy(buf + n->out_len, bytes, take);
            n->out_len += (uint32_t)take;
            if (n->out_len == N_BUF) {
                CN_TRY(n->piece(n->piece_ctx, (cn_slice){buf, N_BUF}));
                n->out_len = 0;
            }
        } else {
            n->skip -= take;
        }
        bytes += take;
        len -= take;
    }
    return CN_OK;
}

static cn_status emit_leb(struct nest *n, uint64_t value)
{
    uint8_t bytes[10];
    base_wcursor cur = {bytes, bytes + sizeof(bytes)};
    bool fits = base_wr_leb128(&cur, value);
    CN_ASSERT(fits);
    return emit(n, bytes, (uint64_t)(cur.p - bytes));
}

static cn_status emit_body(struct nest *n, uint8_t src, uint64_t place, uint32_t len)
{
    uint8_t *buf = area(n, PQ_VARIANT_COPY);
    for (uint32_t done = 0; done < len;) {
        uint32_t want = len - done < N_BUF ? len - done : N_BUF;
        CN_TRY(tmp_stream_read_exact(stream_of(n->reader, src), place + done, buf, want));
        CN_TRY(emit(n, buf, want));
        done += want;
    }
    return CN_OK;
}

/* Reads len bytes, from place, of the field names copied into the table. */
static cn_status name_part(struct nest *n, uint64_t place, uint8_t *dst, uint32_t len)
{
    struct io_read_parquet *pstate = pq_of(n->reader);
    uint64_t base = (uint64_t)pstate->n_leaves + pstate->n_nodes;
    union pq_entry chunk;
    while (len > 0) {
        CN_TRY(pc_array_get(&pstate->table, base + place / sizeof(chunk), &chunk));
        uint32_t off = (uint32_t)(place % sizeof(chunk));
        uint32_t take = (uint32_t)sizeof(chunk) - off < len ? (uint32_t)sizeof(chunk) - off : len;
        memcpy(dst, (const uint8_t *)&chunk + off, take);
        dst += take;
        place += take;
        len -= take;
    }
    return CN_OK;
}

static cn_status emit_name(struct nest *n, uint64_t place, uint32_t len)
{
    uint8_t *buf = area(n, PQ_VARIANT_COPY);
    for (uint32_t done = 0; done < len;) {
        uint32_t want = len - done < N_BUF ? len - done : N_BUF;
        CN_TRY(name_part(n, place + done, buf, want));
        CN_TRY(emit(n, buf, want));
        done += want;
    }
    return CN_OK;
}

static uint64_t container_size(uint64_t count, uint64_t body)
{
    return 1 + base_leb128_size(count) + base_leb128_size(body) + body;
}

/* An item of frame f done; a Variant container's place, and an object's field id in f's entry, kept for its offsets.
 */
static cn_status account(struct nest *n, struct frame *frm, uint64_t bytes)
{
    if (n->measure && frm->enc == ENC_VARIANT) {
        frm->entry.pos = frm->acc;
        if (frm->entry.e > frm->max_id) frm->max_id = frm->entry.e;
        CN_TRY(pc_stack_push(&n->pending, &frm->entry));
    }
    frm->acc += bytes;
    frm->n++;
    return CN_OK;
}

/* A null node or an empty list: one record for each leaf under it, at the same place, with a level in [low, high). */
static cn_status markers(struct nest *n, const struct pq_node *node, uint64_t plen, uint32_t low, uint32_t high)
{
    for (uint32_t step = 0; step < node->n_ranks; step++) {
        struct rec rec;
        bool same = false;
        CN_TRY(peek(n, &rec, &same));
        same = same && rec.key_len == plen + 4;
        if (same) CN_TRY(key_match(n, &rec, plen, &same));
        uint64_t rank = 0;
        if (same) CN_TRY(key_part(n, &rec, plen, 4, &rank));
        if (!same || rank != (uint64_t)node->first_rank + step || rec.def < low || rec.def >= high)
            return bad(n, disagree);
        seek(n, rec.next);
    }
    return CN_OK;
}

static cn_status key_read(struct nest *n, const struct entry *ent, uint64_t off, uint8_t *dst, uint32_t len)
{
    return tmp_stream_read_exact(stream_of(n->reader, ent->src), ent->key_at + off, dst, len);
}

/* The order of the keys of two entries that share their first SORT_KEY bytes, compared from there. */
static cn_status tail_order(struct nest *n, const struct entry *lhs, const struct entry *rhs, int *order)
{
    uint8_t *lhs_buf = win(n, PQ_WIN_PEEK);
    uint8_t *rhs_buf = lhs_buf + CMP_BYTES;
    for (uint64_t off = SORT_KEY;; off += CMP_BYTES) {
        uint64_t left_len = lhs->key_len - off;
        uint64_t right_len = rhs->key_len - off;
        uint64_t common = left_len < right_len ? left_len : right_len;
        uint32_t take = common < CMP_BYTES ? (uint32_t)common : CMP_BYTES;
        if (take > 0) {
            CN_TRY(key_read(n, lhs, off, lhs_buf, take));
            CN_TRY(key_read(n, rhs, off, rhs_buf, take));
            *order = memcmp(lhs_buf, rhs_buf, take);
            if (*order != 0) return CN_OK;
        }
        if (take < CMP_BYTES) {
            *order = left_len < right_len ? -1 : left_len > right_len ? 1 : 0;
            return CN_OK;
        }
    }
}

/* Reads an entry of the window (whose keys are there too) or of the ties array (whose keys are equal on their first
 * SORT_KEY bytes). */
static cn_status ent_get(struct nest *n, bool paged, uint64_t idx, struct entry *ent)
{
    if (paged) return pc_array_get(&n->ties, idx, ent);
    memcpy(ent, win(n, PQ_WIN_MAP) + idx * sizeof(*ent), sizeof(*ent));
    return CN_OK;
}

static cn_status ent_put(struct nest *n, bool paged, uint64_t idx, const struct entry *ent)
{
    if (paged) return pc_array_set(&n->ties, idx, ent);
    memcpy(win(n, PQ_WIN_MAP) + idx * sizeof(*ent), ent, sizeof(*ent));
    return CN_OK;
}

static cn_status ent_order(struct nest *n, bool paged, const struct entry *lhs, const struct entry *rhs, int *order)
{
    if (paged) return tail_order(n, lhs, rhs, order);
    uint32_t common = lhs->key_len < rhs->key_len ? lhs->key_len : rhs->key_len;
    *order = memcmp(win(n, PQ_WIN_MAP + lhs->win), win(n, PQ_WIN_MAP + rhs->win), common);
    if (*order == 0) *order = lhs->key_len < rhs->key_len ? -1 : lhs->key_len > rhs->key_len ? 1 : 0;
    return CN_OK;
}

static cn_status sift(struct nest *n, bool paged, uint64_t root, uint64_t end)
{
    for (;;) {
        uint64_t child = 2 * root + 1;
        if (child >= end) return CN_OK;
        struct entry lhs;
        struct entry rhs;
        int order = 0;
        if (child + 1 < end) {
            CN_TRY(ent_get(n, paged, child, &lhs));
            CN_TRY(ent_get(n, paged, child + 1, &rhs));
            CN_TRY(ent_order(n, paged, &lhs, &rhs, &order));
            child += order < 0;
        }
        CN_TRY(ent_get(n, paged, root, &lhs));
        CN_TRY(ent_get(n, paged, child, &rhs));
        CN_TRY(ent_order(n, paged, &lhs, &rhs, &order));
        if (order >= 0) return CN_OK;
        CN_TRY(ent_put(n, paged, root, &rhs));
        CN_TRY(ent_put(n, paged, child, &lhs));
        root = child;
    }
}

/* Sorts count entries in place, checks that each key appears once, and appends them to the order array. */
static cn_status sorted_append(struct nest *n, bool paged, uint64_t count)
{
    for (uint64_t start = count / 2; start-- > 0;) CN_TRY(sift(n, paged, start, count));
    for (uint64_t end = count; end > 1; end--) {
        struct entry lhs;
        struct entry rhs;
        CN_TRY(ent_get(n, paged, 0, &lhs));
        CN_TRY(ent_get(n, paged, end - 1, &rhs));
        CN_TRY(ent_put(n, paged, 0, &rhs));
        CN_TRY(ent_put(n, paged, end - 1, &lhs));
        CN_TRY(sift(n, paged, 0, end - 1));
    }
    struct entry prev = {0};
    for (uint64_t k = 0; k < count; k++) {
        struct entry cur;
        CN_TRY(ent_get(n, paged, k, &cur));
        int order = 1;
        if (k > 0) CN_TRY(ent_order(n, paged, &prev, &cur, &order));
        if (order == 0) return bad(n, "Parquet MAP repeats a key");
        CN_TRY(pc_array_set(&n->order, n->n_order++, &cur));
        prev = cur;
    }
    return CN_OK;
}

static cn_status sorter_put(struct nest *n, const struct entry *ent, const uint8_t *key)
{
    return sort_put(&n->sorter, key, ent->key_len < SORT_KEY ? ent->key_len : SORT_KEY, ent->pos, (const uint8_t *)ent,
                    sizeof(*ent));
}

/* A run of entries whose keys the sorter saw as equal: one alone goes out, more are full keys that tie. */
static cn_status ties_flush(struct nest *n, const struct entry *held, uint64_t group)
{
    if (group == 1) return pc_array_set(&n->order, n->n_order++, held);
    return group == 0 ? CN_OK : sorted_append(n, true, group);
}

static cn_status sorter_drain(struct nest *n)
{
    for (bool ready = false; !ready;) CN_TRY(sort_finish_step(&n->sorter, &ready));
    uint8_t *prev = win(n, PQ_WIN_MAP);
    uint64_t prev_len = 0;
    uint64_t group = 0;
    struct entry held = {0};
    for (;;) {
        cn_slice key;
        cn_slice payload;
        cn_status status = sort_next(&n->sorter, &key, &payload);
        if (status == CN_EOF) break;
        CN_TRY(status);
        if (payload.len != sizeof(struct entry) || key.len > SORT_KEY) return CN_ERR_CORRUPT_TEMP;
        struct entry ent;
        memcpy(&ent, payload.ptr, sizeof(ent));
        bool same = group > 0 && key.len == prev_len && memcmp(key.ptr, prev, key.len) == 0;
        if (same && key.len < SORT_KEY) return bad(n, "Parquet MAP repeats a key");
        if (!same) {
            CN_TRY(ties_flush(n, &held, group));
            memcpy(prev, key.ptr, key.len);
            prev_len = key.len;
            held = ent;
            group = 1;
            continue;
        }
        if (!n->ties_open) {
            CN_TRY(pc_array_open(&n->ties, &n->reader->ctx->run, sizeof(struct entry), 0));
            n->ties_open = true;
        }
        if (group == 1) CN_TRY(pc_array_set(&n->ties, 0, &held));
        CN_TRY(pc_array_set(&n->ties, group++, &ent));
    }
    CN_TRY(ties_flush(n, &held, group));
    sort_close(&n->sorter);
    n->sorter_open = false;
    return CN_OK;
}

/* Moves the count entries of the map that just closed from the pending stack into the order array, sorted by key: in
 * the window when they fit, otherwise through the sorter. */
static cn_status map_sort(struct nest *n, uint64_t count, uint64_t *order_at)
{
    *order_at = n->n_order;
    uint8_t *map = win(n, PQ_WIN_MAP);
    uint64_t kept = 0;
    uint32_t top = PQ_MAP_BYTES;
    for (uint64_t idx = 0; idx < count; idx++) {
        struct entry ent;
        cn_status status = pc_stack_pop(&n->pending, &ent);
        if (status == CN_EOF) return CN_ERR_CORRUPT_TEMP;
        CN_TRY(status);
        if (!n->sorter_open && ent.key_len <= top && (kept + 1) * sizeof(ent) <= top - ent.key_len) {
            top -= ent.key_len;
            CN_TRY(key_read(n, &ent, 0, map + top, ent.key_len));
            ent.win = top;
            memcpy(map + kept++ * sizeof(ent), &ent, sizeof(ent));
            continue;
        }
        if (!n->sorter_open) {
            const struct sort_spec spec = {
                .slabs = SORT_SLABS_LONG_MIN, .prefix_len = SORT_PREFIX_MAX, .long_keys = true, .limit = UINT64_MAX};
            CN_TRY(sort_open(&n->sorter, &n->reader->ctx->run, &spec));
            n->sorter_open = true;
            for (uint64_t k = 0; k < kept; k++) {
                struct entry old;
                memcpy(&old, map + k * sizeof(old), sizeof(old));
                CN_TRY(sorter_put(n, &old, map + old.win));
            }
        }
        CN_TRY(key_read(n, &ent, 0, map, ent.key_len < SORT_KEY ? ent.key_len : SORT_KEY));
        CN_TRY(sorter_put(n, &ent, map));
    }
    return n->sorter_open ? sorter_drain(n) : sorted_append(n, false, kept);
}

static cn_status write_leaf(struct nest *n, const struct rec *rec, bool map_key)
{
    if (!map_key) CN_TRY(emit(n, &rec->tag, 1));
    if (map_key || rec->tag == FMT_TAG_STRING || rec->tag == FMT_TAG_BYTES) CN_TRY(emit_leb(n, rec->len));
    return emit_body(n, rec->src, rec->body, rec->len);
}

static uint64_t leaf_size(const struct rec *rec, bool map_key)
{
    bool text = map_key || rec->tag == FMT_TAG_STRING || rec->tag == FMT_TAG_BYTES;
    return (map_key ? 0 : 1) + (text ? base_leb128_size(rec->len) : 0) + rec->len;
}

/* The number of bytes that a Variant container gives each offset or id, for values up to value. */
static uint32_t vwidth(uint64_t value)
{
    return value <= UINT8_MAX ? 1 : value <= UINT16_MAX ? 2 : value < 1u << 24 ? 3 : 4;
}

/* The head of a Variant container: the header, the count, the field ids of an object, then the offsets. The fields of
 * an object come in key order, because those of the schema are sorted and those of its value are merged in. */
static cn_status vhead(struct nest *n, const struct frame *sub, const struct size_rec *size)
{
    bool object = (sub->node.vflags & PQ_VF_OBJECT) != 0;
    uint32_t large = size->count > UINT8_MAX;
    uint32_t off_size = vwidth(size->body);
    uint32_t id_size = vwidth(size->aux);
    uint8_t head[8];
    head[0] = (uint8_t)(object ? 2 | (off_size - 1) << 2 | (id_size - 1) << 4 | large << 6
                               : 3 | (off_size - 1) << 2 | large << 4);
    base_put_le_n(head + 1, size->count, large != 0 ? 4 : 1);
    CN_TRY(emit(n, head, large != 0 ? 5 : 2));
    for (uint32_t pass = object ? 0 : 1; pass < 2; pass++) {
        uint32_t width = pass == 0 ? id_size : off_size;
        for (uint64_t k = 0; k < size->count; k++) {
            struct entry kid;
            CN_TRY(pc_array_get(&n->order, size->order_at + k, &kid));
            base_put_le_n(head, pass == 0 ? kid.e : kid.pos, width);
            CN_TRY(emit(n, head, width));
        }
    }
    base_put_le_n(head, size->body, off_size);
    return emit(n, head, off_size);
}

/* The size of a Variant container, from the bytes of its items, which its offsets must be able to reach. */
static cn_status vsize(struct nest *n, const struct frame *sub, uint64_t *size)
{
    if (sub->acc > UINT32_MAX)
        return bad(n, "Parquet VARIANT container above 4 GiB, past what the Variant encoding holds");
    uint64_t id_size = (sub->node.vflags & PQ_VF_OBJECT) != 0 ? vwidth(sub->max_id) : 0;
    *size = (sub->n > UINT8_MAX ? 5 : 2) + sub->n * id_size + (sub->n + 1) * vwidth(sub->acc) + sub->acc;
    return CN_OK;
}

/* A typed_value leaf inside a raw VARIANT, written as a Variant primitive. */
static cn_status vleaf(struct nest *n, struct frame *frm, const struct rec *rec)
{
    bool text = rec->tag == FMT_TAG_STRING || rec->tag == FMT_TAG_BYTES;
    uint8_t body[PQ_VBODY_MAX] = {0};
    if (!text && rec->len > sizeof(body)) return CN_ERR_CORRUPT_TEMP;
    if (!text) CN_TRY(tmp_stream_read_exact(stream_of(n->reader, rec->src), rec->body, body, rec->len));
    uint8_t enc[PQ_VENC_MAX];
    uint32_t len = 0;
    if (!pq_variant_encode(rec->tag, body, rec->len, enc, &len))
        return bad(n, "Parquet VARIANT typed_value holds a value the Variant encoding lacks");
    if (!n->measure) CN_TRY(emit(n, enc, len));
    if (!n->measure && text) CN_TRY(emit_body(n, rec->src, rec->body, rec->len));
    return account(n, frm, len + (text ? rec->len : 0));
}

static cn_status open_node(struct nest *n, struct frame *frm, const struct pq_node *node, uint8_t tag)
{
    struct frame sub = {
        .node = *node, .plen = frm->cplen, .cplen = frm->cplen, .meta_at = frm->meta_at, .meta_len = frm->meta_len};
    sub.enc = node->kind == PQ_N_VARIANT ? ENC_WRAP : frm->enc != ENC_OURS ? ENC_VARIANT : ENC_OURS;
    if ((node->vflags & PQ_VF_OBJECT) != 0) {
        sub.shred = n->shred;
        sub.shred_count = n->shred_count;
        n->shred_count = 0;
    }
    sub.bare = node->kind == PQ_N_PAIR && frm->node.kind == PQ_N_LIST && frm->node.map && !frm->root;
    if (node->kind == PQ_N_LIST) {
        sub.cplen += 12;
        CN_TRY(expect_put(n, sub.plen, node->first_rank, 4));
        CN_TRY(expect_put(n, sub.plen + 4, 0, 8));
    }
    if (sub.bare) {
        sub.entry = (struct entry){.pos = n->pos, .pre = n->pre, .e = frm->n};
    } else if (n->measure) {
        sub.pre = n->pre++;
    } else {
        struct size_rec size;
        CN_TRY(pc_array_get(&n->sizes, n->pre++, &size));
        sub.total = size.count;
        sub.order = size.order_at;
        sub.pos_end = size.pos_end;
        sub.pre_end = size.pre_end;
        if (sub.enc == ENC_VARIANT) {
            CN_TRY(vhead(n, &sub, &size));
        } else {
            CN_TRY(emit(n, &tag, 1));
            CN_TRY(emit_leb(n, size.count));
            CN_TRY(emit_leb(n, size.body));
        }
        if (sub.enc == ENC_WRAP) {
            static const uint8_t bytes = FMT_TAG_BYTES;
            CN_TRY(emit(n, &bytes, 1));
            CN_TRY(emit_leb(n, sub.meta_len));
            CN_TRY(emit_body(n, IN_CELLS, sub.meta_at, (uint32_t)sub.meta_len));
            CN_TRY(emit(n, &bytes, 1));
            CN_TRY(emit_leb(n, size.aux));
        }
    }
    CN_TRY(pc_stack_push(&n->frames, frm));
    *frm = sub;
    return CN_OK;
}

static cn_status variant_take(struct nest *n, struct frame *frm, const struct pq_node *node, struct pq_node *next,
                              bool *done);

/* The node at the head of the records: a value, a null, an empty list, or a container opened as the new frame. */
static cn_status visit(struct nest *n, struct frame *frm, const struct pq_node *node)
{
    uint64_t plen = frm->cplen;
    bool map_key = frm->bare && frm->child == 1;
    struct pq_node typed;
    struct rec rec;
    // A VARIANT that is not null goes on as its typed_value, unless its value was written.
    for (;;) {
        bool same = false;
        CN_TRY(peek(n, &rec, &same));
        same = same && rec.key_len >= plen + 4;
        if (same) CN_TRY(key_match(n, &rec, plen, &same));
        uint64_t rank = 0;
        if (same) CN_TRY(key_part(n, &rec, plen, 4, &rank));
        if (!same || rank - node->first_rank >= node->n_ranks || rec.def < node->slot) return bad(n, disagree);
        if (rec.def < node->def) {
            if (map_key) return bad(n, "Parquet MAP key is null");
            CN_TRY(markers(n, node, plen, node->slot, node->def));
            if ((frm->node.vflags & PQ_VF_OBJECT) != 0) return CN_OK; // a shredded field's null group: missing
            n->top_null = frm->root;
            static const uint8_t null = FMT_TAG_NULL;
            if (!n->measure) CN_TRY(emit(n, &null, 1));
            return account(n, frm, 1);
        }
        if (node->kind != PQ_N_VARIANT) break;
        bool done = false;
        CN_TRY(variant_take(n, frm, node, &typed, &done));
        if (done) return CN_OK;
        node = &typed;
    }
    if (node->kind == PQ_N_LEAF) {
        if (rec.key_len != plen + 4) return bad(n, disagree);
        seek(n, rec.next);
        if (frm->enc != ENC_OURS) return vleaf(n, frm, &rec);
        if (map_key) {
            frm->entry.key_at = rec.body;
            frm->entry.key_len = rec.len;
            frm->entry.src = rec.src;
        }
        if (!n->measure) CN_TRY(write_leaf(n, &rec, map_key));
        return account(n, frm, leaf_size(&rec, map_key));
    }
    uint8_t tag = node->kind == PQ_N_STRUCT || node->map ? FMT_TAG_MAP : FMT_TAG_LIST;
    if (node->kind == PQ_N_LIST && rec.def < node->item) {
        CN_TRY(markers(n, node, plen, node->def, node->item));
        // The header of a Variant array is 3; no items and one offset follow.
        const uint8_t empty[3] = {frm->enc != ENC_OURS ? 3 : tag, 0, 0};
        if (!n->measure) CN_TRY(emit(n, empty, sizeof(empty)));
        return account(n, frm, sizeof(empty));
    }
    return open_node(n, frm, node, tag);
}

/* Takes the record of a VARIANT's binary leaf; *present is set when it holds one. */
static cn_status leaf_take(struct nest *n, uint64_t plen, const struct pq_node *leaf, struct rec *rec, bool *present)
{
    bool same = false;
    CN_TRY(peek(n, rec, &same));
    same = same && rec->key_len == plen + 4;
    if (same) CN_TRY(key_match(n, rec, plen, &same));
    uint64_t rank = 0;
    if (same) CN_TRY(key_part(n, rec, plen, 4, &rank));
    if (!same || rank != leaf->first_rank || rec->def < leaf->slot) return bad(n, disagree);
    seek(n, rec->next);
    *present = rec->def >= leaf->def;
    return CN_OK;
}

static cn_status nest_piece(void *ctx, cn_slice piece)
{
    return emit(ctx, piece.ptr, piece.len);
}

/* The value of a VARIANT binary into frame frm: measured or written. */
static cn_status variant_value(struct nest *n, struct frame *frm, const struct pq_variant *cell)
{
    uint64_t size = 0;
    if (frm->enc != ENC_OURS) {
        // Inside a raw VARIANT, its binary is written as it is.
        size = cell->value_len;
        if (!n->measure) CN_TRY(emit_body(n, IN_CELLS, cell->value, (uint32_t)cell->value_len));
    } else if (n->measure) {
        CN_TRY(pq_variant_size(n->reader, cell, &size));
    } else {
        CN_TRY(pq_variant_write(n->reader, cell, nest_piece, n));
    }
    return account(n, frm, size);
}

/* The order of a key in a shredded object's value against the name of a shredded field. */
static cn_status name_order(struct nest *n, uint64_t key_off, uint64_t key_len, const struct pq_node *node, int *order)
{
    uint8_t *lhs = win(n, PQ_WIN_PEEK);
    uint8_t *rhs = lhs + CMP_BYTES;
    uint64_t common = key_len < node->name_len ? key_len : node->name_len;
    for (uint64_t done = 0; done < common; done += CMP_BYTES) {
        uint32_t take = common - done < CMP_BYTES ? (uint32_t)(common - done) : CMP_BYTES;
        CN_TRY(tmp_stream_read_exact(&pq_of(n->reader)->cells, key_off + done, lhs, take));
        CN_TRY(name_part(n, node->name_at + done, rhs, take));
        *order = memcmp(lhs, rhs, take);
        if (*order != 0) return CN_OK;
    }
    *order = key_len < node->name_len ? -1 : key_len > node->name_len;
    return CN_OK;
}

/* The metadata id of the name of shredded field node, which the spec puts in each VARIANT's metadata: found by binary
 * search in a sorted dictionary, and otherwise by trying each string in turn. */
static cn_status field_id(struct nest *n, const struct frame *frm, const struct pq_node *node, uint64_t *id)
{
    const struct io_read_parquet *pstate = pq_of(n->reader);
    struct pq_variant meta = {
        .meta = frm->meta_at, .meta_len = frm->meta_len, .row = pstate->record + pstate->row + 1, .col = n->col};
    struct pq_vkey key;
    CN_TRY(pq_variant_key(n->reader, &meta, UINT64_MAX, &key));
    for (uint64_t low = 0, high = key.dict_size; low < high;) {
        uint64_t probe = key.sorted ? low + (high - low) / 2 : low;
        CN_TRY(pq_variant_key(n->reader, &meta, probe, &key));
        int order = 0;
        CN_TRY(name_order(n, key.off, key.len, node, &order));
        if (order == 0) {
            *id = probe;
            return CN_OK;
        }
        if (!key.sorted || order < 0)
            low = probe + 1;
        else
            high = probe;
    }
    return bad(n, "Parquet VARIANT metadata lacks a shredded field name");
}

/* Merges into frame frm the fields in a partially shredded object's value that sort before the next shredded field, or
 * all of them once no shredded field is left. */
static cn_status shred_merge(struct nest *n, struct frame *frm)
{
    struct pq_node next;
    bool bounded = frm->child < frm->node.n_children;
    if (bounded) CN_TRY(pq_node_get(n->reader, frm->node.first_child + frm->child, &next));
    for (; frm->shred_next < frm->shred_count; frm->shred_next++) {
        struct pq_vfield field;
        CN_TRY(pq_variant_field(n->reader, &frm->shred, frm->shred_next, &field));
        int order = -1;
        if (bounded) CN_TRY(name_order(n, field.key_off, field.key_len, &next, &order));
        if (order == 0) return bad(n, "Parquet VARIANT value repeats a shredded field");
        if (order > 0) return CN_OK;
        frm->entry.e = field.id;
        if (frm->enc == ENC_OURS && n->measure) frm->acc += base_leb128_size(field.key_len) + field.key_len;
        if (frm->enc == ENC_OURS && !n->measure) {
            CN_TRY(emit_leb(n, field.key_len));
            CN_TRY(emit_body(n, IN_CELLS, field.key_off, (uint32_t)field.key_len));
        }
        CN_TRY(variant_value(n, frm, &field.cell));
    }
    return CN_OK;
}

/* A VARIANT: takes its metadata (only for the outermost) and its value, then either writes the value and sets *done, or
 * gives its typed_value in *next for visit. A shredded field that is set in neither is missing from its object, and an
 * element set in neither is null. */
static cn_status variant_take(struct nest *n, struct frame *frm, const struct pq_node *node, struct pq_node *next,
                              bool *done)
{
    *done = true;
    const struct io_read_parquet *pstate = pq_of(n->reader);
    uint64_t plen = frm->cplen;
    uint32_t child = node->first_child;
    struct pq_node part;
    struct rec rec;
    bool present = false;
    if ((node->vflags & PQ_VF_META) != 0) {
        CN_TRY(pq_node_get(n->reader, child++, &part));
        CN_TRY(leaf_take(n, plen, &part, &rec, &present));
        if (!present) return bad(n, "Parquet VARIANT metadata is null");
        frm->meta_at = rec.body;
        frm->meta_len = rec.len;
        // When raw, its own frame writes the metadata, then the value in the Variant encoding.
        if (n->raw) CN_TRY(open_node(n, frm, node, FMT_TAG_LIST));
    }
    struct pq_variant cell = {
        .meta = frm->meta_at, .meta_len = frm->meta_len, .row = pstate->record + pstate->row + 1, .col = n->col};
    bool value = false;
    if ((node->vflags & PQ_VF_VALUE) != 0) {
        CN_TRY(pq_node_get(n->reader, child++, &part));
        CN_TRY(leaf_take(n, plen, &part, &rec, &value));
        cell.value = rec.body;
        cell.value_len = rec.len;
    }
    bool typed = false;
    if ((node->vflags & PQ_VF_TYPED) != 0) {
        CN_TRY(pq_node_get(n->reader, child, &part));
        CN_TRY(peek(n, &rec, &typed));
        typed = typed && rec.def >= part.def;
        if (!typed) CN_TRY(markers(n, &part, plen, part.slot, part.def));
    }
    bool field = (frm->node.vflags & PQ_VF_OBJECT) != 0;
    if (!typed && !value) {
        if (field) return CN_OK;
        n->top_null = frm->root;
        static const uint8_t null = FMT_TAG_NULL;
        if (!n->measure) CN_TRY(emit(n, &null, 1));
        return account(n, frm, 1);
    }
    if (field && frm->enc == ENC_OURS && n->measure) frm->acc += base_leb128_size(node->name_len) + node->name_len;
    if (field && frm->enc == ENC_OURS && !n->measure) {
        CN_TRY(emit_leb(n, node->name_len));
        CN_TRY(emit_name(n, node->name_at, node->name_len));
    }
    if (!typed && !frm->root) return variant_value(n, frm, &cell);
    if (!typed) {
        n->top_kind = TOP_CELL;
        n->top_cell = cell;
        return account(n, frm, 0);
    }
    bool object = (part.vflags & PQ_VF_OBJECT) != 0;
    if (value && !object) return bad(n, "Parquet VARIANT value set beside a typed_value that is not an object");
    if (frm->root) {
        n->top_kind = part.kind == PQ_N_LEAF ? TOP_LEAF : TOP_TREE;
        n->top_tag = object ? FMT_TAG_MAP : FMT_TAG_LIST;
        n->top_rec = rec;
    }
    if (value) {
        // The object's frame, which visit opens next, merges the fields of the value.
        struct pq_vfield fields;
        CN_TRY(pq_variant_field(n->reader, &cell, UINT64_MAX, &fields));
        n->shred = cell;
        n->shred_count = fields.n;
    }
    *next = part;
    *done = false;
    return CN_OK;
}

/* Puts the next item of frame frm into *child; *more is false when the frame is complete. */
static cn_status next_child(struct nest *n, struct frame *frm, struct pq_node *child, bool *more)
{
    *more = false;
    if (frm->enc == ENC_WRAP) return CN_OK; // its one value came with it
    if (frm->root) {
        if (frm->child > 0) return CN_OK;
        frm->child = 1;
        *more = true;
        return pq_node_get(n->reader, n->top, child);
    }
    if (frm->node.kind == PQ_N_STRUCT || frm->node.kind == PQ_N_PAIR) {
        bool object = (frm->node.vflags & PQ_VF_OBJECT) != 0;
        if (object) CN_TRY(shred_merge(n, frm));
        if (frm->child == frm->node.n_children) {
            if (frm->node.kind == PQ_N_STRUCT || frm->child == 2) return CN_OK;
            // A map entry without a value has a null one.
            static const uint8_t null = FMT_TAG_NULL;
            frm->child = 2;
            if (!n->measure) CN_TRY(emit(n, &null, 1));
            return account(n, frm, 1);
        }
        CN_TRY(pq_node_get(n->reader, frm->node.first_child + frm->child++, child));
        *more = true;
        // The name of a shredded field is written with its value, which may be missing; when raw, its id is.
        if (object && frm->enc != ENC_OURS && n->measure) CN_TRY(field_id(n, frm, child, &frm->entry.e));
        if (frm->node.kind == PQ_N_PAIR || object) return CN_OK;
        if (n->measure) {
            frm->acc += base_leb128_size(child->name_len) + child->name_len;
            return CN_OK;
        }
        CN_TRY(emit_leb(n, child->name_len));
        return emit_name(n, child->name_at, child->name_len);
    }
    uint64_t idx = frm->n;
    if (n->measure) {
        if (idx > 0) {
            struct rec rec;
            bool same = false;
            CN_TRY(peek(n, &rec, &same));
            same = same && rec.key_len >= frm->plen + 12;
            if (same) CN_TRY(key_match(n, &rec, frm->plen, &same));
            uint8_t part[12];
            if (same)
                CN_TRY(tmp_stream_read_exact(&pq_of(n->reader)->nested, rec.key_at + frm->plen, part, sizeof(part)));
            if (!same || be(part, 4) != frm->node.first_rank || be(part + 4, 8) != idx) return CN_OK;
        }
    } else if (idx == frm->total) {
        if (frm->node.map) {
            seek(n, frm->pos_end);
            n->pre = frm->pre_end;
        }
        return CN_OK;
    } else if (frm->node.map) {
        struct entry entry;
        CN_TRY(pc_array_get(&n->order, frm->order + idx, &entry));
        seek(n, entry.pos);
        n->pre = entry.pre;
        idx = entry.e;
    }
    CN_TRY(expect_put(n, frm->plen + 4, idx, 8));
    *more = true;
    return pq_node_get(n->reader, frm->node.first_child, child);
}

/* Moves the count items of the Variant container that just closed from the pending stack into the order array, in
 * order. */
static cn_status kids_order(struct nest *n, uint64_t count, uint64_t *order_at)
{
    *order_at = n->n_order;
    n->n_order += count;
    for (uint64_t k = count; k-- > 0;) {
        struct entry kid;
        cn_status status = pc_stack_pop(&n->pending, &kid);
        if (status == CN_EOF) return CN_ERR_CORRUPT_TEMP;
        CN_TRY(status);
        CN_TRY(pc_array_set(&n->order, *order_at + k, &kid));
    }
    return CN_OK;
}

/* Frame frm is complete: records its counts and puts its parent back in frm. */
static cn_status close_frame(struct nest *n, struct frame *frm)
{
    struct frame sub = *frm;
    CN_TRY(pc_stack_pop(&n->frames, frm));
    if (!n->measure) return account(n, frm, 0);
    uint64_t order_at = 0;
    if (sub.node.kind == PQ_N_LIST && sub.node.map) CN_TRY(map_sort(n, sub.n, &order_at));
    if (sub.enc == ENC_VARIANT) CN_TRY(kids_order(n, sub.n, &order_at));
    if (sub.bare) {
        CN_TRY(pc_stack_push(&n->pending, &sub.entry));
        return account(n, frm, sub.acc);
    }
    struct size_rec size = {sub.n, sub.acc, n->pos, n->pre, order_at, sub.max_id};
    uint64_t bytes = container_size(sub.n, sub.acc);
    if (sub.enc == ENC_VARIANT) CN_TRY(vsize(n, &sub, &bytes));
    if (sub.enc == ENC_WRAP) {
        size.count = 2;
        size.body = 2 + base_leb128_size(sub.meta_len) + sub.meta_len + base_leb128_size(sub.acc) + sub.acc;
        size.aux = sub.acc;
        bytes = container_size(2, size.body);
    }
    CN_TRY(pc_array_set(&n->sizes, sub.pre, &size));
    return account(n, frm, bytes);
}

static cn_status walk(struct nest *n, bool measure)
{
    n->measure = measure;
    seek(n, n->start);
    n->pre = 0;
    struct frame frm = {.root = true, .cplen = 8};
    for (;;) {
        struct pq_node child;
        bool more = false;
        CN_TRY(next_child(n, &frm, &child, &more));
        if (more) {
            CN_TRY(visit(n, &frm, &child));
        } else if (frm.root) {
            n->top_acc = frm.acc;
            return CN_OK;
        } else {
            CN_TRY(close_frame(n, &frm));
        }
    }
}

static cn_status nest_pieces(void *ctx, io_piece_fn *piece, void *piece_ctx)
{
    struct nest *n = ctx;
    n->piece = piece;
    n->piece_ctx = piece_ctx;
    n->out_len = 0;
    CN_TRY(walk(n, false));
    if (n->out_len > 0) CN_TRY(piece(piece_ctx, (cn_slice){area(n, PQ_VARIANT_OUT), n->out_len}));
    n->out_len = 0;
    return CN_OK;
}

static cn_status leaf_pieces(void *ctx, io_piece_fn *piece, void *piece_ctx)
{
    struct nest *n = ctx;
    n->piece = piece;
    n->piece_ctx = piece_ctx;
    n->out_len = 0;
    CN_TRY(emit_body(n, n->top_rec.src, n->top_rec.body, n->top_rec.len));
    if (n->out_len > 0) CN_TRY(piece(piece_ctx, (cn_slice){area(n, PQ_VARIANT_OUT), n->out_len}));
    n->out_len = 0;
    return CN_OK;
}

/* A VARIANT column that is shredded as a primitive in this row: its value is set like that of a flat column. */
static cn_status leaf_set(struct nest *n, struct exec_batch *out)
{
    const struct rec *rec = &n->top_rec;
    if (rec->len > FMT_INLINE_VALUE_MAX) {
        n->skip = 0;
        return io_set_long(n->reader, out, n->col, rec->tag, leaf_pieces, n);
    }
    uint8_t *body = area(n, PQ_VARIANT_INLINE);
    CN_TRY(tmp_stream_read_exact(stream_of(n->reader, rec->src), rec->body, body, rec->len));
    val_ref value;
    CN_TRY(pq_cell_ref(rec->tag, body, rec->len, &value));
    return exec_batch_cell_set(n->reader->ctx, out, n->col, &value);
}

static cn_status nest_set(struct nest *n, struct exec_batch *out)
{
    CN_TRY(walk(n, true));
    uint64_t end = n->pos;
    struct exec_ctx *exec = n->reader->ctx;
    struct pq_node top;
    CN_TRY(pq_node_get(n->reader, n->top, &top));
    bool variant = top.kind == PQ_N_VARIANT;
    if (n->top_null) {
        val_ref null = {.tag = FMT_TAG_NULL};
        CN_TRY(exec_batch_cell_set(exec, out, n->col, &null));
    } else if (variant && n->top_kind == TOP_CELL) {
        CN_TRY(pq_variant_set(n->reader, out, &n->top_cell));
    } else if (variant && n->top_kind == TOP_LEAF) {
        CN_TRY(leaf_set(n, out));
    } else {
        uint8_t tag = variant && !n->raw ? n->top_tag : top.kind == PQ_N_STRUCT || top.map ? FMT_TAG_MAP : FMT_TAG_LIST;
        if (n->top_acc - 1 >= FMT_INLINE_VALUE_MAX) {
            struct size_rec size;
            CN_TRY(pc_array_get(&n->sizes, 0, &size));
            // A val_builder writes the head itself.
            n->skip = 1 + base_leb128_size(size.count) + base_leb128_size(size.body);
            CN_TRY(io_set_long(n->reader, out, n->col, tag, nest_pieces, n));
        } else {
            n->skip = 1;
            struct pq_inline_out collected = {.buf = area(n, PQ_VARIANT_INLINE)};
            cn_status status = nest_pieces(n, pq_inline_piece, &collected);
            n->piece_ctx = nullptr;
            CN_TRY(status);
            val_ref value = {.tag = tag, .u.s = {collected.buf, collected.len}};
            CN_TRY(exec_batch_cell_set(exec, out, n->col, &value));
        }
        if (n->pos != end) return CN_ERR_CORRUPT_TEMP;
    }
    pq_of(n->reader)->nested_pos = end;
    return CN_OK;
}

cn_status pq_nested_set(struct io_reader_state *reader, struct exec_batch *out, uint32_t top, uint32_t col, bool raw)
{
    const struct io_read_parquet *pstate = pq_of(reader);
    struct nest n = {.reader = reader, .start = pstate->nested_pos, .top = top, .col = col, .raw = raw};
    struct run_ctx *run = &reader->ctx->run;
    cn_status status = pc_stack_open(&n.frames, run, sizeof(struct frame));
    if (status == CN_OK) status = pc_array_open(&n.sizes, run, sizeof(struct size_rec), 0);
    if (status == CN_OK) status = pc_stack_open(&n.pending, run, sizeof(struct entry));
    if (status == CN_OK) status = pc_array_open(&n.order, run, sizeof(struct entry), 0);
    if (status == CN_OK) status = expect_put(&n, 0, pstate->row, 8);
    if (status == CN_OK) status = nest_set(&n, out);
    if (n.sorter_open) sort_close(&n.sorter);
    if (n.ties_open) pc_array_close(&n.ties);
    if (n.deep_open) pc_array_close(&n.deep);
    pc_array_close(&n.order);
    pc_stack_close(&n.pending);
    pc_array_close(&n.sizes);
    pc_stack_close(&n.frames);
    return status;
}
