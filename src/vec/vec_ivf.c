/* The approximate vector index (18-search.md): a centroid tree in KS_VEC_CENT, each vector's sign code under its leaf
 * in KS_VEC_LIST, and each owner's place in KS_VEC_OWNER; its build, maintenance and probe. Squared L2 only. */
#include <math.h>
#include <string.h>

#include "exec.h"
#include "fts.h"
#include "mem.h"
#include "pc.h"
#include "sort.h"
#include "store.h"
#include "tmp.h"
#include "txn.h"
#include "vec_internal.h"

enum : uint32_t {
    LEAF_MAX = 1000,
    LEAF_TARGET = 500,
    FANOUT = 256,
    TRAIN_PER_CHILD = 64,
    ITERATIONS = 10,
    CHUNK = 256,
    OWNER_BYTES = 33,                    /* kind, then node or source, type, target and rel_id */
    LIST_HEAD = 16 + OWNER_BYTES,        /* the residual's norm and the code's factor as f64, then the owner */
    CENT_HEAD = FMT_VEC_CENT_TAIL_BYTES, /* member count and flags, then the f64 coordinates */
    KEY_MAX = 64,
    STEP_MEMBERS = 2048,
    CACHE_DOUBLES = MEM_SLAB_BYTES / 8,
    FRONT_BYTES = 25, /* distance and centroid as a vec entry, level, parent */
    CAND_PAYLOAD = 24,
    RERANK_MIN = 200,
    FRONT_SLABS = 4,
};

/* ---- keys ---- */

static base_wcursor key_start(uint8_t *buf, uint16_t keyspace, const struct cat_index *index)
{
    base_wcursor cur = {buf, buf + KEY_MAX};
    CN_ASSERT(base_wr_u8(&cur, (uint8_t)(keyspace >> 8)) && base_wr_u8(&cur, (uint8_t)keyspace) &&
              base_wr_u64be(&cur, index->graph) && base_wr_u64be(&cur, index->key_index));
    return cur;
}

static cn_slice key_end(const uint8_t *buf, const base_wcursor *cur)
{
    return (cn_slice){buf, (size_t)(cur->p - buf)};
}

static cn_slice cent_prefix(uint8_t *buf, const struct cat_index *index, uint8_t level, uint64_t parent)
{
    base_wcursor cur = key_start(buf, FMT_KS_VEC_CENT, index);
    CN_ASSERT(base_wr_u8(&cur, level) && base_wr_u64be(&cur, parent));
    return key_end(buf, &cur);
}

static cn_slice cent_key(uint8_t *buf, const struct cat_index *index, uint8_t level, uint64_t parent, uint64_t id)
{
    base_wcursor cur = key_start(buf, FMT_KS_VEC_CENT, index);
    CN_ASSERT(base_wr_u8(&cur, level) && base_wr_u64be(&cur, parent) && base_wr_u64be(&cur, id));
    return key_end(buf, &cur);
}

static cn_slice list_prefix(uint8_t *buf, const struct cat_index *index, uint64_t cluster)
{
    base_wcursor cur = key_start(buf, FMT_KS_VEC_LIST, index);
    CN_ASSERT(base_wr_u64be(&cur, cluster));
    return key_end(buf, &cur);
}

static cn_slice list_key(uint8_t *buf, const struct cat_index *index, uint64_t cluster, uint64_t vec)
{
    base_wcursor cur = key_start(buf, FMT_KS_VEC_LIST, index);
    CN_ASSERT(base_wr_u64be(&cur, cluster) && base_wr_u64be(&cur, vec));
    return key_end(buf, &cur);
}

static uint64_t vec_id(const struct store_owner *owner)
{
    return owner->kind == FMT_TAG_RELATIONSHIP ? owner->rel_id : owner->node;
}

static cn_slice owner_key(uint8_t *buf, const struct cat_index *index, const struct store_owner *owner)
{
    base_wcursor cur = key_start(buf, FMT_KS_VEC_OWNER, index);
    CN_ASSERT(base_wr_u8(&cur, owner->kind) && base_wr_u64be(&cur, vec_id(owner)));
    return key_end(buf, &cur);
}

/* The end of the keys that start with prefix: the prefix plus one as a big-endian number. */
static cn_slice prefix_end(cn_slice prefix, uint8_t *out)
{
    memcpy(out, prefix.ptr, prefix.len);
    for (size_t i = prefix.len; i > 0; i--) {
        if (out[i - 1] != 0xFF) {
            out[i - 1]++;
            break;
        }
        out[i - 1] = 0;
    }
    return (cn_slice){out, prefix.len};
}

static uint64_t key_u64(cn_slice key, size_t at)
{
    uint64_t value = 0;
    for (size_t i = 0; i < 8; i++) value = value << 8 | key.ptr[at + i];
    return value;
}

static void owner_put(uint8_t out[OWNER_BYTES], const struct store_owner *owner)
{
    base_wcursor cur = {out, out + OWNER_BYTES};
    const bool rel = owner->kind == FMT_TAG_RELATIONSHIP;
    CN_ASSERT(base_wr_u8(&cur, owner->kind) && base_wr_u64le(&cur, owner->node) &&
              base_wr_u64le(&cur, rel ? owner->type : 0) && base_wr_u64le(&cur, rel ? owner->dst : 0) &&
              base_wr_u64le(&cur, rel ? owner->rel_id : 0));
}

static cn_status owner_get(const uint8_t in[OWNER_BYTES], uint64_t graph, struct store_owner *out)
{
    base_cursor cur = {in, in + OWNER_BYTES};
    *out = (struct store_owner){.graph = graph};
    if (!base_rd_u8(&cur, &out->kind) || !base_rd_u64le(&cur, &out->node) || !base_rd_u64le(&cur, &out->type) ||
        !base_rd_u64le(&cur, &out->dst) || !base_rd_u64le(&cur, &out->rel_id) ||
        (out->kind != FMT_TAG_NODE && out->kind != FMT_TAG_RELATIONSHIP))
        return CN_ERR_CORRUPT_PAGE;
    return CN_OK;
}

static double rd_f64(const uint8_t *src)
{
    const uint64_t bits = base_le64(src);
    double value;
    memcpy(&value, &bits, sizeof value);
    return value;
}

static void wr_f64(uint8_t *dst, double value)
{
    uint64_t bits;
    memcpy(&bits, &value, sizeof bits);
    for (uint32_t i = 0; i < 8; i++) dst[i] = (uint8_t)(bits >> (8 * i));
}

/* ---- byte contents: a row's bytes value inline or large, or a temp stream ---- */

enum : uint8_t { BLOB_INLINE, BLOB_LOB, BLOB_TEMP };

struct blob {
    const uint8_t *ptr;
    struct tmp_stream *stream;
    const struct run_ctx *run;
    lob_loc loc;
    uint64_t base, len;
    uint8_t kind;
};

static cn_status blob_read(const struct blob *blob, uint64_t off, uint8_t *dst, uint32_t n)
{
    if (off > blob->len || blob->len - off < n) return CN_ERR_CORRUPT_PAGE;
    if (blob->kind == BLOB_INLINE) {
        memcpy(dst, blob->ptr + off, n);
        return CN_OK;
    }
    for (uint32_t done = 0, got = 0; done < n; done += got) {
        const cn_status status =
            blob->kind == BLOB_LOB
                ? lob_read(blob->run->pool, nullptr, &blob->loc, off + done, dst + done, n - done, &got)
                : tmp_stream_read_at(blob->stream, blob->base + off + done, dst + done, n - done, &got);
        if (status != CN_OK && status != CN_EOF) return status;
        if (got == 0) return CN_ERR_CORRUPT_PAGE;
    }
    return CN_OK;
}

/* A KS_VEC_CENT or KS_VEC_LIST row's value: a bytes value, inline or large. */
static cn_status blob_of_row(struct txn *txn, const struct run_ctx *run, const struct store_row *row, struct blob *out)
{
    *out = (struct blob){.run = run};
    if (row->value_is_lob) {
        CN_TRY(store_row_lob(txn, row->value, &out->loc));
        if (out->loc.lob.inner_tag != FMT_TAG_BYTES) return CN_ERR_CORRUPT_PAGE;
        out->kind = BLOB_LOB;
        out->len = out->loc.lob.len;
        return CN_OK;
    }
    base_cursor cur = {row->value.ptr, row->value.ptr + row->value.len};
    val_ref body;
    if (!val_decode(&cur, &body) || body.tag != FMT_TAG_BYTES || cur.p != cur.end) return CN_ERR_CORRUPT_PAGE;
    out->ptr = body.u.s.ptr;
    out->len = body.u.s.len;
    return CN_OK;
}

/* ---- coordinates: a vector value, f64 in a blob, or f64 in a paged array or a memory cache ---- */

enum : uint8_t { SRC_VALUE, SRC_BLOB, SRC_ARRAY, SRC_CACHE };

struct src {
    struct vec_body body;
    struct blob blob;
    struct pc_array *arr;
    const double *cache;
    uint64_t off; /* SRC_BLOB: byte offset; SRC_ARRAY, SRC_CACHE: element index */
    uint8_t kind;
};

struct scratch {
    double x[CHUNK], y[CHUNK];
    uint8_t raw[8 * CHUNK];
};

static cn_status src_read(struct src *src, uint32_t first, uint32_t n, double *out, uint8_t *raw)
{
    switch (src->kind) {
    case SRC_VALUE:
        for (uint32_t i = 0; i < n; i++) CN_TRY(vec_body_at(&src->body, first + i, &out[i]));
        return CN_OK;
    case SRC_BLOB:
        CN_TRY(blob_read(&src->blob, src->off + 8ull * first, raw, 8 * n));
        for (uint32_t i = 0; i < n; i++) out[i] = rd_f64(raw + 8 * i);
        return CN_OK;
    case SRC_ARRAY: return pc_array_read_run(src->arr, src->off + first, n, out);
    default: memcpy(out, src->cache + src->off + first, sizeof(double) * n); return CN_OK;
    }
}

static struct src src_blob(const struct blob *blob, uint64_t off)
{
    struct src src = {.kind = SRC_BLOB, .off = off};
    src.blob = *blob;
    return src;
}

static cn_status src_value(const val_ref *value, const struct run_ctx *run, struct src *out)
{
    *out = (struct src){.kind = SRC_VALUE};
    return vec_body_of(value, run, &out->body);
}

static cn_status centroid_distance(struct src *a, struct src *b, uint32_t dims, struct scratch *s, bool ip, double *out)
{
    double sum = 0;
    for (uint32_t first = 0; first < dims; first += CHUNK) {
        const uint32_t n = dims - first < CHUNK ? dims - first : CHUNK;
        CN_TRY(src_read(a, first, n, s->x, s->raw));
        CN_TRY(src_read(b, first, n, s->y, s->raw));
        for (uint32_t i = 0; i < n; i++)
            sum += ip ? -s->x[i] * s->y[i] : (s->x[i] - s->y[i]) * (s->x[i] - s->y[i]);
    }
    *out = sum;
    return CN_OK;
}

/* ---- values written: a bytes value inline, or a temp large value past the inline limit ---- */

struct outval {
    struct lob_writer writer;
    lob_loc loc;
    uint64_t len;
    uint32_t used;
    bool large, writing, done;
    uint8_t buf[16 + FMT_INLINE_VALUE_MAX]; /* room for the value head, then the content or a chunk of it */
};

static bool fits_inline(uint64_t len)
{
    uint8_t head[16];
    base_wcursor cur = {head, head + sizeof head};
    CN_ASSERT(
        fmt_value_head_encode(&(struct fmt_value_head){.count = len, .byte_len = len, .tag = FMT_TAG_BYTES}, &cur));
    return (uint64_t)(cur.p - head) + len <= FMT_INLINE_VALUE_MAX;
}

static void out_drop(struct outval *out, const struct run_ctx *run)
{
    if (out->writing) lob_write_abort(&out->writer);
    if (out->done && out->large) lob_drop_temp(run, &out->loc);
    out->writing = out->done = false;
}

static cn_status out_begin(struct outval *out, const struct run_ctx *run, uint64_t len)
{
    out_drop(out, run);
    out->len = len;
    out->used = 0;
    out->large = !fits_inline(len);
    if (!out->large) return CN_OK;
    CN_TRY(lob_write_begin(&out->writer, &(struct lob_target){.ctx = run}, FMT_TAG_BYTES));
    out->writing = true;
    return CN_OK;
}

/* A put can be longer than the buffer (a chunk of 256 coordinates is 2 KiB): a large value takes it in pieces. */
static cn_status out_put(struct outval *out, const uint8_t *bytes, uint32_t n)
{
    while (n != 0) {
        if (out->used == FMT_INLINE_VALUE_MAX) {
            if (!out->large) return CN_ERR_INTERNAL;
            CN_TRY(lob_write(&out->writer, (cn_slice){out->buf + 16, out->used}));
            out->used = 0;
        }
        const uint32_t room = FMT_INLINE_VALUE_MAX - out->used, take = n < room ? n : room;
        memcpy(out->buf + 16 + out->used, bytes, take);
        out->used += take;
        bytes += take;
        n -= take;
    }
    return CN_OK;
}

static cn_status out_end(struct outval *out)
{
    if (out->large) {
        CN_TRY(lob_write(&out->writer, (cn_slice){out->buf + 16, out->used}));
        CN_TRY(lob_write_end(&out->writer, &out->loc));
        out->writing = false;
    } else if (out->used != out->len) {
        return CN_ERR_INTERNAL;
    }
    out->done = true;
    return CN_OK;
}

/* The value for store_put. */
static val_ref out_value(const struct outval *out)
{
    if (!out->large) return (val_ref){.tag = FMT_TAG_BYTES, .u.s = {out->buf + 16, out->used}};
    val_ref value = {.tag = FMT_TAG_LOB_REF};
    memcpy(value.u.raw, &out->loc, sizeof out->loc);
    return value;
}

/* The row value for store_tree_build_add: the encoding, or the temp large value's locator. */
static cn_slice out_row(struct outval *out, bool *is_lob)
{
    *is_lob = out->large;
    if (out->large) return (cn_slice){(const uint8_t *)&out->loc, sizeof out->loc};
    uint8_t head[16];
    base_wcursor cur = {head, head + sizeof head};
    CN_ASSERT(fmt_value_head_encode(
        &(struct fmt_value_head){.count = out->used, .byte_len = out->used, .tag = FMT_TAG_BYTES}, &cur));
    const size_t head_len = (size_t)(cur.p - head);
    memcpy(out->buf + 16 - head_len, head, head_len);
    return (cn_slice){out->buf + 16 - head_len, head_len + out->used};
}

/* KS_VEC_LIST's value of vector o under centroid c: the residual r = o - c's norm, the factor <x, u> = sum |r_i| /
 * (sqrt(D) |r|) of the code x = sign(r) / sqrt(D) against u = r / |r|, the owner, then the code, bit i of byte i / 8
 * set where r_i >= 0. */
static cn_status code_make(struct src *o, struct src *c, uint32_t dims, struct scratch *s,
                           const uint8_t owner[OWNER_BYTES], struct outval *out, const struct run_ctx *run)
{
    double norm2 = 0, abs_sum = 0;
    for (uint32_t first = 0; first < dims; first += CHUNK) {
        const uint32_t n = dims - first < CHUNK ? dims - first : CHUNK;
        CN_TRY(src_read(o, first, n, s->x, s->raw));
        CN_TRY(src_read(c, first, n, s->y, s->raw));
        for (uint32_t i = 0; i < n; i++) {
            const double r = s->x[i] - s->y[i];
            norm2 += r * r;
            abs_sum += fabs(r);
        }
    }
    const double norm = sqrt(norm2);
    const double factor = norm > 0 ? abs_sum / (sqrt((double)dims) * norm) : 1;
    CN_TRY(out_begin(out, run, LIST_HEAD + (dims + 7ull) / 8));
    uint8_t head[LIST_HEAD];
    wr_f64(head, norm);
    wr_f64(head + 8, factor);
    memcpy(head + 16, owner, OWNER_BYTES);
    CN_TRY(out_put(out, head, LIST_HEAD));
    for (uint32_t first = 0; first < dims; first += CHUNK) {
        const uint32_t n = dims - first < CHUNK ? dims - first : CHUNK;
        CN_TRY(src_read(o, first, n, s->x, s->raw));
        CN_TRY(src_read(c, first, n, s->y, s->raw));
        uint8_t bits[CHUNK / 8] = {0};
        for (uint32_t i = 0; i < n; i++)
            if (s->x[i] - s->y[i] >= 0) bits[i / 8] |= (uint8_t)(1u << (i % 8));
        CN_TRY(out_put(out, bits, (n + 7) / 8));
    }
    return out_end(out);
}

/* KS_VEC_CENT's value: member count and flags, then the coordinates. */
static cn_status cent_make(struct src *c, uint32_t dims, uint64_t members, uint8_t flags, struct scratch *s,
                           struct outval *out, const struct run_ctx *run)
{
    CN_TRY(out_begin(out, run, CENT_HEAD + 8ull * dims));
    uint8_t tail[CENT_HEAD];
    base_wcursor cur = {tail, tail + sizeof tail};
    CN_ASSERT(fmt_vec_cent_tail_encode(&(struct fmt_vec_cent_tail){.member_count = members, .flags = flags}, &cur));
    CN_TRY(out_put(out, tail, CENT_HEAD));
    for (uint32_t first = 0; first < dims; first += CHUNK) {
        const uint32_t n = dims - first < CHUNK ? dims - first : CHUNK;
        CN_TRY(src_read(c, first, n, s->x, s->raw));
        for (uint32_t i = 0; i < n; i++) wr_f64(s->raw + 8 * i, s->x[i]);
        CN_TRY(out_put(out, s->raw, 8 * n));
    }
    return out_end(out);
}

static cn_status cent_check(const struct blob *blob, uint32_t dims)
{
    uint8_t tail[CENT_HEAD];
    CN_TRY(blob_read(blob, 0, tail, CENT_HEAD));
    base_cursor cur = {tail, tail + CENT_HEAD};
    struct fmt_vec_cent_tail decoded;
    return fmt_vec_cent_tail_decode(&cur, &decoded) && blob->len == CENT_HEAD + 8ull * dims ? CN_OK
                                                                                            : CN_ERR_CORRUPT_PAGE;
}

/* ---- maintenance ---- */

/* A leaf the statement's changes touched: a split when it gained members, a merge when it lost some. */
enum : uint8_t { CAND_SPLIT = 1, CAND_MERGE = 2 };
struct cand {
    uint64_t cluster, parent;
    uint8_t level, kinds, pad[6];
};

struct build_work;

struct change_work {
    struct run_ctx run;
    mem_slab slab;
    struct store_iter iter;
    struct scratch s;
    struct outval list, cent;
    uint64_t old_cluster, new_cluster;
    struct pc_array cands[2]; /* open addressing by cluster; cands[live] is the table, the other one its growth */
    uint64_t cand_cap, cand_n, flush_pos;
    struct build_work *rebal;
    uint8_t live;
    bool had, has, root_new, cands_open;
};
static_assert(sizeof(struct change_work) <= MEM_SLAB_BYTES);

struct change_stmt {
    struct change_work *work;
};
static_assert(sizeof(struct change_stmt) <= sizeof(struct store_index_stmt));

/* The nearest leaf by a greedy walk down the tree, and its level and parent; *found false for an empty tree. */
static cn_status descend(struct change_work *work, struct txn *txn, const struct cat_index *index, struct src *o,
                         uint32_t dims, uint64_t *leaf, uint8_t *leaf_level, uint64_t *leaf_parent, bool *found)
{
    *found = false;
    uint8_t level = 0;
    uint64_t parent = 0;
    for (;;) {
        uint8_t low[KEY_MAX], high[KEY_MAX];
        const cn_slice prefix = cent_prefix(low, index, level, parent);
        CN_TRY(store_iter_open(&work->iter, txn, &work->run, FMT_KS_VEC_CENT, index->graph, index->key_index, prefix,
                               prefix_end(prefix, high), nullptr));
        bool any = false;
        uint64_t best = 0;
        double best_d = 0;
        cn_status status = CN_OK;
        while (status == CN_OK) {
            const struct store_rows *rows = nullptr;
            status = store_iter_next_rows(&work->iter, &rows);
            for (uint32_t i = 0; status == CN_OK && i < rows->n; i++) {
                struct blob blob;
                status = blob_of_row(txn, &work->run, &rows->row[i], &blob);
                if (status == CN_OK) status = cent_check(&blob, dims);
                struct src c = src_blob(&blob, CENT_HEAD);
                double d = 0;
                if (status == CN_OK) status = centroid_distance(o, &c, dims, &work->s, false, &d);
                if (status == CN_OK && (!any || d < best_d)) {
                    any = true;
                    best_d = d;
                    best = key_u64(rows->row[i].key, prefix.len);
                }
            }
        }
        store_iter_close(&work->iter);
        if (status != CN_EOF) return status;
        if (!any) return CN_OK;
        *found = true;
        *leaf = best;
        *leaf_level = level;
        *leaf_parent = parent;
        if (level == UINT8_MAX) return CN_ERR_CORRUPT_PAGE;
        level++;
        parent = best;
    }
}

/* One row of a point range, its value in out handed to fn while the iterator holds it. */
static cn_status point_row(struct store_iter *iter, struct txn *txn, const struct run_ctx *run, uint16_t keyspace,
                           const struct cat_index *index, cn_slice key, struct blob *out, bool *found)
{
    uint8_t high[KEY_MAX + 1];
    memcpy(high, key.ptr, key.len);
    high[key.len] = 0;
    *found = false;
    CN_TRY(store_iter_open(iter, txn, run, keyspace, index->graph, index->key_index, key, (cn_slice){high, key.len + 1},
                           nullptr));
    const struct store_rows *rows = nullptr;
    const cn_status status = store_iter_next_rows(iter, &rows);
    if (status == CN_EOF) return CN_OK;
    CN_TRY(status);
    if (rows->n == 0) return CN_OK;
    *found = true;
    if (keyspace == FMT_KS_VEC_OWNER) {
        // A fixed 16-byte row, read by the caller from the iterator's row.
        *out = (struct blob){.ptr = rows->row[0].value.ptr, .len = rows->row[0].value.len};
        return rows->row[0].value_is_lob ? CN_ERR_CORRUPT_PAGE : CN_OK;
    }
    return blob_of_row(txn, run, &rows->row[0], out);
}

static uint64_t cand_slot(uint64_t cluster, uint64_t cap)
{
    return (cluster * 0x9E3779B97F4A7C15ull >> 20) & (cap - 1);
}

static cn_status cand_put(struct pc_array *table, uint64_t cap, const struct cand *cand, bool *added)
{
    *added = false;
    for (uint64_t i = cand_slot(cand->cluster, cap);; i = (i + 1) & (cap - 1)) {
        struct cand at;
        CN_TRY(pc_array_get(table, i, &at));
        if (at.cluster == cand->cluster) {
            at.kinds |= cand->kinds;
            return pc_array_set(table, i, &at);
        }
        if (at.cluster == 0) {
            *added = true;
            return pc_array_set(table, i, cand);
        }
    }
}

static cn_status cands_new(struct change_work *work, uint32_t which, uint64_t cap)
{
    CN_TRY(pc_array_open(&work->cands[which], &work->run, sizeof(struct cand), PC_HINT_GROW));
    const struct cand none = {0};
    cn_status status = CN_OK;
    for (uint64_t i = 0; status == CN_OK && i < cap; i++) status = pc_array_set(&work->cands[which], i, &none);
    if (status != CN_OK) pc_array_close(&work->cands[which]);
    return status;
}

static void cands_close(struct change_work *work)
{
    if (work->cands_open) pc_array_close(&work->cands[work->live]);
    work->cands_open = false;
    work->cand_n = 0;
    work->flush_pos = 0;
}

/* The table doubles past half full. */
static cn_status cand_add(struct change_work *work, uint64_t cluster, uint64_t parent, uint8_t level, uint8_t kind)
{
    if (!work->cands_open) {
        work->live = 0;
        work->cand_cap = 64;
        CN_TRY(cands_new(work, 0, work->cand_cap));
        work->cands_open = true;
    }
    if (2 * (work->cand_n + 1) > work->cand_cap) {
        const uint32_t next = work->live ^ 1u;
        const uint64_t cap = 2 * work->cand_cap;
        CN_TRY(cands_new(work, next, cap));
        cn_status status = CN_OK;
        for (uint64_t i = 0; status == CN_OK && i < work->cand_cap; i++) {
            struct cand at;
            bool added = false;
            status = pc_array_get(&work->cands[work->live], i, &at);
            if (status == CN_OK && at.cluster != 0) status = cand_put(&work->cands[next], cap, &at, &added);
        }
        if (status != CN_OK) {
            pc_array_close(&work->cands[next]);
            return status;
        }
        pc_array_close(&work->cands[work->live]);
        work->live = (uint8_t)next;
        work->cand_cap = cap;
    }
    const struct cand cand = {.cluster = cluster, .parent = parent, .level = level, .kinds = kind};
    bool added = false;
    CN_TRY(cand_put(&work->cands[work->live], work->cand_cap, &cand, &added));
    work->cand_n += added;
    return CN_OK;
}

/* The leaf an old vector left, when the walk down the tree still leads to it. */
static cn_status merge_note(struct change_work *work, struct txn *txn, const struct cat_index *index,
                            const struct vec_spec *spec, const val_ref *old_v)
{
    struct src o;
    uint64_t leaf = 0, parent = 0;
    uint8_t level = 0;
    bool found = false;
    CN_TRY(src_value(old_v, &work->run, &o));
    CN_TRY(descend(work, txn, index, &o, spec->dims, &leaf, &level, &parent, &found));
    return found && leaf == work->old_cluster ? cand_add(work, leaf, parent, level, CAND_MERGE) : CN_OK;
}

static cn_status change_plan(struct change_work *work, struct txn *txn, const struct cat_index *index,
                             const struct vec_spec *spec, const struct store_owner *owner, const val_ref *old_v,
                             const val_ref *new_v)
{
    uint8_t key[KEY_MAX];
    struct blob blob;
    bool found = false;
    cn_status status =
        point_row(&work->iter, txn, &work->run, FMT_KS_VEC_OWNER, index, owner_key(key, index, owner), &blob, &found);
    work->had = false;
    if (status == CN_OK && found) {
        base_cursor cur = {blob.ptr, blob.ptr + blob.len};
        struct fmt_vec_owner_row row;
        if (!fmt_vec_owner_row_decode(&cur, &row) || cur.p != cur.end) status = CN_ERR_CORRUPT_PAGE;
        work->old_cluster = row.cluster;
        work->had = status == CN_OK;
    }
    store_iter_close(&work->iter);
    CN_TRY(status);
    work->has = new_v != nullptr;
    work->root_new = false;
    if (work->had && old_v != nullptr) CN_TRY(merge_note(work, txn, index, spec, old_v));
    if (!work->has) return CN_OK;
    struct src o;
    CN_TRY(src_value(new_v, &work->run, &o));
    uint8_t level = 0;
    uint64_t parent = 0;
    CN_TRY(descend(work, txn, index, &o, spec->dims, &work->new_cluster, &level, &parent, &found));
    uint8_t owner_bytes[OWNER_BYTES];
    owner_put(owner_bytes, owner);
    if (!found) {
        // The first vector of an empty tree is its root and only leaf.
        work->root_new = true;
        work->new_cluster = 1;
        CN_TRY(cand_add(work, 1, 0, 0, CAND_SPLIT));
        CN_TRY(cent_make(&o, spec->dims, 0, 0, &work->s, &work->cent, &work->run));
        return code_make(&o, &o, spec->dims, &work->s, owner_bytes, &work->list, &work->run);
    }
    CN_TRY(cand_add(work, work->new_cluster, parent, level, CAND_SPLIT));
    status = point_row(&work->iter, txn, &work->run, FMT_KS_VEC_CENT, index,
                       cent_key(key, index, level, parent, work->new_cluster), &blob, &found);
    if (status == CN_OK && !found) status = CN_ERR_CORRUPT_PAGE;
    if (status == CN_OK) status = cent_check(&blob, spec->dims);
    struct src c = src_blob(&blob, CENT_HEAD);
    if (status == CN_OK) status = code_make(&o, &c, spec->dims, &work->s, owner_bytes, &work->list, &work->run);
    store_iter_close(&work->iter);
    return status;
}

cn_status vec_ivf_change(struct txn *txn, const struct cat_index *index, const struct store_owner *owner,
                         const val_ref *old_v, const val_ref *new_v, struct store_index_stmt *stmt,
                         const struct run_ctx *ctx, struct store_wstate *wst, struct sch_wait_desc *wait,
                         struct store_index_prep *prep)
{
    struct change_stmt *state = (struct change_stmt *)(void *)stmt->state;
    if (state->work == nullptr) {
        mem_slab slab;
        CN_TRY(mem_slab_get(ctx->runtime, ctx->account, &slab));
        state->work = slab.ptr;
        memset(state->work, 0, sizeof *state->work);
        state->work->slab = slab;
    }
    struct change_work *work = state->work;
    work->run = *ctx;
    struct vec_spec spec;
    CN_TRY(vec_spec_decode(index->spec, &spec));
    if (prep->done == 0) {
        CN_TRY(change_plan(work, txn, index, &spec, owner, old_v, new_v));
        prep->done = 1;
    }
    uint8_t key[KEY_MAX];
    const uint64_t vec = vec_id(owner);
    for (; prep->done <= 4; prep->done++) {
        switch (prep->done) {
        case 1:
            if (work->had) CN_TRY(store_del(txn, wst, wait, list_key(key, index, work->old_cluster, vec)));
            break;
        case 2:
            if (work->root_new) {
                const val_ref value = out_value(&work->cent);
                CN_TRY(store_put(txn, wst, wait, cent_key(key, index, 0, 0, 1), &value));
            }
            break;
        case 3:
            if (work->has) {
                const val_ref value = out_value(&work->list);
                CN_TRY(store_put(txn, wst, wait, list_key(key, index, work->new_cluster, vec), &value));
            }
            break;
        default:
            if (work->has) {
                uint8_t row[FMT_VEC_OWNER_ROW_BYTES];
                base_wcursor cur = {row, row + sizeof row};
                CN_ASSERT(fmt_vec_owner_row_encode(
                    &(struct fmt_vec_owner_row){.cluster = work->new_cluster, .vec = vec}, &cur));
                CN_TRY(store_put_raw(txn, wst, wait, owner_key(key, index, owner), (cn_slice){row, sizeof row}));
            } else if (work->had) {
                CN_TRY(store_del(txn, wst, wait, owner_key(key, index, owner)));
            }
            break;
        }
        memset(wst, 0, sizeof *wst);
    }
    out_drop(&work->list, &work->run);
    out_drop(&work->cent, &work->run);
    return CN_OK;
}

static void rebal_close(struct change_work *work);

void vec_ivf_stmt_drop(struct store_index_stmt *stmt)
{
    struct change_work *work = ((struct change_stmt *)(void *)stmt->state)->work;
    if (work == nullptr) return;
    rebal_close(work);
    cands_close(work);
    out_drop(&work->list, &work->run);
    out_drop(&work->cent, &work->run);
    mem_slab_put(work->run.runtime, work->run.account, work->slab);
    memset(stmt, 0, sizeof *stmt);
}

/* ---- builds ---- */

enum : uint8_t { B_SCAN, B_MEAN, B_PART, B_FINISH, B_TREES, B_CENT, B_PUBLISH, B_DONE };
enum : uint8_t { MODE_BUILD, MODE_SPLIT, MODE_MERGE };
enum : uint8_t { K_START, K_TRAIN, K_ASSIGN, K_LEAF };
enum : uint32_t { TREE_LIST, TREE_OWNER, TREE_CENT, TREES };

struct part {
    uint64_t lo, hi, id;
};

/* A centroid's place: its parent, members and flags; level u8 in the low byte of level_flags, flags above. */
struct meta {
    uint64_t parent, members;
    uint64_t level_flags;
};

struct build_work {
    struct fts_owners owners;
    struct run_ctx run;
    mem_slab slab, cache_slab;
    struct txn *txn;
    const struct cat_index *index;
    struct store_owner owner;
    struct vec_spec spec;
    struct tmp_stream vecs; /* per vector: the owner, then its f64 coordinates */
    struct pc_array perm, perm2, asg, cent, meta, sums, tdist, leafof;
    struct pc_queue parts;
    struct store_iter rows_iter; /* a split or merge: the leaf's list, then centroids */
    struct sorter sorter;
    struct store_tree_build trees[TREES];
    struct store_tree_ref refs[TREES];
    uint64_t rows[TREES];
    struct scratch s;
    struct outval out;
    struct part part;
    uint64_t n, rec_bytes, next_id, pos, train, iter, members[FANOUT];
    double dist[FANOUT];
    double *cache;                            /* the current children's centroids when they fit one slab */
    uint64_t target, target_parent, to, base; /* a split or merge: the leaf, its parent, the merge's sibling, ids */
    uint32_t k, tree;
    uint8_t phase, kphase, mode, target_level, sub, key[KEY_MAX], payload[16];
    uint32_t key_len;
    bool owners_open, vecs_open, arrays_open, parts_open, sorter_open, iter_open, pending, out_ready, tree_open[TREES];
};
static_assert(sizeof(struct build_work) <= MEM_SLAB_BYTES);

struct build_state {
    struct build_work *bld;
};
static_assert(sizeof(struct build_state) <= sizeof(struct vec_build));

static struct build_work *build_of(struct vec_build *build)
{
    return ((struct build_state *)(void *)build->state)->bld;
}

static uint64_t rec_vector(const struct build_work *bld, uint64_t rec)
{
    return rec * bld->rec_bytes + OWNER_BYTES;
}

static struct src rec_src(struct build_work *bld, uint64_t rec)
{
    return (struct src){.kind = SRC_BLOB,
                        .off = rec_vector(bld, rec),
                        .blob = {.kind = BLOB_TEMP, .stream = &bld->vecs, .run = &bld->run, .len = UINT64_MAX}};
}

static struct src cent_src(struct build_work *bld, uint64_t id)
{
    return (struct src){.kind = SRC_ARRAY, .arr = &bld->cent, .off = id * bld->spec.dims};
}

static cn_status scan_prop(void *arg, uint64_t prop, cn_slice value_enc, bool is_lob)
{
    struct build_work *bld = arg;
    if (prop != bld->index->props[0]) return CN_OK;
    val_ref value = {.tag = FMT_TAG_LOB_REF};
    if (is_lob) {
        lob_loc loc;
        CN_TRY(store_row_lob(bld->txn, value_enc, &loc));
        memcpy(value.u.raw, &loc, sizeof loc);
    } else {
        base_cursor cur = {value_enc.ptr, value_enc.ptr + value_enc.len};
        if (!val_decode(&cur, &value) || cur.p != cur.end) return CN_ERR_CORRUPT_PAGE;
    }
    const cn_status status = vec_check(&value, bld->spec.dims, bld->spec.metric, &bld->run);
    // Other values are not vectors of this index and stay out of it, as nulls do.
    if (status == CN_ERR_TYPE) return CN_OK;
    CN_TRY(vec_refuse(&bld->run, &bld->owner, &bld->spec, &value, status));
    uint8_t owner[OWNER_BYTES];
    owner_put(owner, &bld->owner);
    CN_TRY(tmp_stream_append(&bld->vecs, (cn_slice){owner, OWNER_BYTES}));
    struct src src;
    CN_TRY(src_value(&value, &bld->run, &src));
    for (uint32_t first = 0; first < bld->spec.dims; first += CHUNK) {
        const uint32_t n = bld->spec.dims - first < CHUNK ? bld->spec.dims - first : CHUNK;
        CN_TRY(src_read(&src, first, n, bld->s.x, bld->s.raw));
        for (uint32_t i = 0; i < n; i++) wr_f64(bld->s.raw + 8 * i, bld->s.x[i]);
        CN_TRY(tmp_stream_append(&bld->vecs, (cn_slice){bld->s.raw, 8 * n}));
    }
    bld->n++;
    return CN_OK;
}

static cn_status meta_get(struct build_work *bld, uint64_t id, struct meta *out)
{
    return pc_array_get(&bld->meta, id, out);
}

static cn_status meta_set(struct build_work *bld, uint64_t id, uint64_t parent, uint64_t members, uint8_t level,
                          uint8_t flags)
{
    const struct meta meta = {parent, members, (uint64_t)flags << 8 | level};
    return pc_array_set(&bld->meta, id, &meta);
}

enum : uint32_t { ARRAYS = 8 };

static void arrays_of(struct build_work *bld, struct pc_array *out[ARRAYS])
{
    struct pc_array *arrays[ARRAYS] = {&bld->perm, &bld->perm2, &bld->asg,   &bld->cent,
                                       &bld->meta, &bld->sums,  &bld->tdist, &bld->leafof};
    memcpy(out, arrays, sizeof arrays);
}

static cn_status arrays_open(struct build_work *bld)
{
    struct pc_array *arrays[ARRAYS];
    static const uint32_t sizes[ARRAYS] = {8, 8, 1, 8, sizeof(struct meta), 8, 8, 8};
    arrays_of(bld, arrays);
    bld->arrays_open = true;
    for (uint32_t i = 0; i < ARRAYS; i++) CN_TRY(pc_array_open(arrays[i], &bld->run, sizes[i], PC_HINT_GROW));
    CN_TRY(pc_queue_open(&bld->parts, &bld->run, sizeof(struct part)));
    bld->parts_open = true;
    if (bld->mode != MODE_BUILD) return CN_OK;
    const struct sort_spec spec = {.slabs = SORT_SLABS_MIN, .prefix_len = KEY_MAX, .limit = UINT64_MAX};
    CN_TRY(sort_open(&bld->sorter, &bld->run, &spec));
    bld->sorter_open = true;
    return CN_OK;
}

static cn_status scan_step(struct build_work *bld)
{
    for (uint32_t item = 0; item < STEP_MEMBERS / 8; item++) {
        const cn_status status = fts_owners_next(&bld->owners, &bld->owner);
        if (status == CN_EOF) {
            fts_owners_close(&bld->owners);
            bld->owners_open = false;
            CN_TRY(tmp_stream_seal(&bld->vecs));
            CN_TRY(arrays_open(bld));
            for (uint64_t i = 0; i < bld->n; i++) CN_TRY(pc_array_set(&bld->perm, i, &i));
            bld->pos = 0;
            bld->phase = bld->n == 0 ? B_FINISH : B_MEAN;
            return CN_OK;
        }
        CN_TRY(status);
        CN_TRY(store_element_props(bld->txn, &bld->owner, scan_prop, bld));
    }
    return CN_OK;
}

/* sums[slot] += the vector of rec. */
static cn_status sums_add(struct build_work *bld, uint64_t slot, uint64_t rec)
{
    struct src x = rec_src(bld, rec);
    const uint32_t dims = bld->spec.dims;
    for (uint32_t first = 0; first < dims; first += CHUNK) {
        const uint32_t n = dims - first < CHUNK ? dims - first : CHUNK;
        CN_TRY(src_read(&x, first, n, bld->s.x, bld->s.raw));
        CN_TRY(pc_array_read_run(&bld->sums, slot * dims + first, n, bld->s.y));
        for (uint32_t i = 0; i < n; i++) bld->s.y[i] += bld->s.x[i];
        CN_TRY(pc_array_write_run(&bld->sums, slot * dims + first, n, bld->s.y));
    }
    return CN_OK;
}

/* cent[id] = sums[slot] / count, and sums[slot] back to zero. */
static cn_status sums_take(struct build_work *bld, uint64_t slot, uint64_t count, uint64_t id)
{
    const uint32_t dims = bld->spec.dims;
    for (uint32_t first = 0; first < dims; first += CHUNK) {
        const uint32_t n = dims - first < CHUNK ? dims - first : CHUNK;
        CN_TRY(pc_array_read_run(&bld->sums, slot * dims + first, n, bld->s.y));
        for (uint32_t i = 0; i < n; i++) bld->s.x[i] = bld->s.y[i] / (double)count;
        CN_TRY(pc_array_write_run(&bld->cent, id * dims + first, n, bld->s.x));
        memset(bld->s.y, 0, sizeof(double) * n);
        CN_TRY(pc_array_write_run(&bld->sums, slot * dims + first, n, bld->s.y));
    }
    return CN_OK;
}

static cn_status rec_to_cent(struct build_work *bld, uint64_t rec, uint64_t id)
{
    struct src x = rec_src(bld, rec);
    const uint32_t dims = bld->spec.dims;
    for (uint32_t first = 0; first < dims; first += CHUNK) {
        const uint32_t n = dims - first < CHUNK ? dims - first : CHUNK;
        CN_TRY(src_read(&x, first, n, bld->s.x, bld->s.raw));
        CN_TRY(pc_array_write_run(&bld->cent, id * dims + first, n, bld->s.x));
    }
    return CN_OK;
}

static cn_status mean_step(struct build_work *bld)
{
    const uint64_t end = bld->pos + STEP_MEMBERS < bld->n ? bld->pos + STEP_MEMBERS : bld->n;
    for (; bld->pos < end; bld->pos++) CN_TRY(sums_add(bld, 0, bld->pos));
    if (bld->pos < bld->n) return CN_OK;
    CN_TRY(sums_take(bld, 0, bld->n, 1));
    CN_TRY(meta_set(bld, 1, 0, bld->n, 0, 0));
    CN_TRY(pc_queue_push(&bld->parts, &(struct part){0, bld->n, 1}));
    bld->next_id = 2;
    bld->kphase = K_START;
    bld->phase = B_PART;
    return CN_OK;
}

/* The children centroids into the cache when they fit it. */
static cn_status cache_load(struct build_work *bld)
{
    const uint64_t doubles = (uint64_t)bld->k * bld->spec.dims;
    if (bld->cache == nullptr || doubles > CACHE_DOUBLES) return CN_OK;
    return pc_array_read_run(&bld->cent, bld->next_id * bld->spec.dims, doubles, bld->cache);
}

/* The child nearest to rec, ties to the lowest. */
static cn_status nearest(struct build_work *bld, uint64_t rec, uint32_t *best, double *best_d)
{
    const uint32_t dims = bld->spec.dims;
    const bool cached = bld->cache != nullptr && (uint64_t)bld->k * dims <= CACHE_DOUBLES;
    struct src x = rec_src(bld, rec);
    for (uint32_t j = 0; j < bld->k; j++) bld->dist[j] = 0;
    for (uint32_t first = 0; first < dims; first += CHUNK) {
        const uint32_t n = dims - first < CHUNK ? dims - first : CHUNK;
        CN_TRY(src_read(&x, first, n, bld->s.x, bld->s.raw));
        for (uint32_t j = 0; j < bld->k; j++) {
            const double *c = bld->s.y;
            if (cached)
                c = bld->cache + (uint64_t)j * dims + first;
            else
                CN_TRY(pc_array_read_run(&bld->cent, (bld->next_id + j) * dims + first, n, bld->s.y));
            double sum = 0;
            for (uint32_t i = 0; i < n; i++) sum += (bld->s.x[i] - c[i]) * (bld->s.x[i] - c[i]);
            bld->dist[j] += sum;
        }
    }
    *best = 0;
    for (uint32_t j = 1; j < bld->k; j++)
        if (bld->dist[j] < bld->dist[*best]) *best = j;
    *best_d = bld->dist[*best];
    return CN_OK;
}

static cn_status perm_at(struct build_work *bld, uint64_t pos, uint64_t *rec)
{
    return pc_array_get(&bld->perm, pos, rec);
}

static uint64_t train_pos(const struct build_work *bld, uint64_t t)
{
    const uint64_t m = bld->part.hi - bld->part.lo;
    // t * m / train without overflow: t < train <= FANOUT * TRAIN_PER_CHILD.
    return bld->part.lo + t * (m / bld->train) + t * (m % bld->train) / bld->train;
}

static cn_status part_start(struct build_work *bld)
{
    cn_status status = pc_queue_pop(&bld->parts, &bld->part);
    if (status == CN_EOF) {
        bld->phase = B_FINISH;
        return CN_OK;
    }
    CN_TRY(status);
    const uint64_t m = bld->part.hi - bld->part.lo;
    bld->pos = bld->part.lo;
    if (m <= LEAF_MAX) {
        bld->kphase = K_LEAF;
        return CN_OK;
    }
    const uint64_t k = (m + LEAF_TARGET - 1) / LEAF_TARGET;
    bld->k = k > FANOUT ? FANOUT : (uint32_t)k;
    bld->train = (uint64_t)bld->k * TRAIN_PER_CHILD < m ? (uint64_t)bld->k * TRAIN_PER_CHILD : m;
    // Seeds spread over the training sample, so a deterministic build gives the same tree each time.
    for (uint32_t j = 0; j < bld->k; j++) {
        uint64_t rec = 0;
        CN_TRY(perm_at(bld, train_pos(bld, (uint64_t)j * bld->train / bld->k), &rec));
        CN_TRY(rec_to_cent(bld, rec, bld->next_id + j));
    }
    memset(bld->members, 0, sizeof bld->members);
    bld->iter = 0;
    bld->pos = 0;
    bld->kphase = K_TRAIN;
    return cache_load(bld);
}

/* The end of a training pass: centroids are the means; an empty child takes the farthest training vector left. */
static cn_status train_end(struct build_work *bld)
{
    for (uint32_t j = 0; j < bld->k; j++) {
        if (bld->members[j] != 0) {
            CN_TRY(sums_take(bld, j, bld->members[j], bld->next_id + j));
            continue;
        }
        uint64_t far = 0;
        double far_d = -1;
        for (uint64_t t = 0; t < bld->train; t++) {
            double d = 0;
            CN_TRY(pc_array_get(&bld->tdist, t, &d));
            if (d > far_d) {
                far_d = d;
                far = t;
            }
        }
        const double used = -1;
        CN_TRY(pc_array_set(&bld->tdist, far, &used));
        uint64_t rec = 0;
        CN_TRY(perm_at(bld, train_pos(bld, far), &rec));
        CN_TRY(rec_to_cent(bld, rec, bld->next_id + j));
    }
    memset(bld->members, 0, sizeof bld->members);
    bld->iter++;
    bld->pos = bld->iter < ITERATIONS ? 0 : bld->part.lo;
    if (bld->iter == ITERATIONS) bld->kphase = K_ASSIGN;
    return cache_load(bld);
}

static cn_status train_step(struct build_work *bld)
{
    const uint64_t end = bld->pos + STEP_MEMBERS < bld->train ? bld->pos + STEP_MEMBERS : bld->train;
    for (; bld->pos < end; bld->pos++) {
        uint64_t rec = 0;
        uint32_t best = 0;
        double d = 0;
        CN_TRY(perm_at(bld, train_pos(bld, bld->pos), &rec));
        CN_TRY(nearest(bld, rec, &best, &d));
        bld->members[best]++;
        CN_TRY(sums_add(bld, best, rec));
        CN_TRY(pc_array_set(&bld->tdist, bld->pos, &d));
    }
    return bld->pos < bld->train ? CN_OK : train_end(bld);
}

/* The partition's members grouped by child, each group a new partition under a new centroid. */
static cn_status part_split(struct build_work *bld, uint8_t level)
{
    uint64_t start[FANOUT];
    uint64_t at = bld->part.lo;
    for (uint32_t j = 0; j < bld->k; j++) {
        start[j] = at;
        at += bld->members[j];
    }
    for (uint64_t pos = bld->part.lo; pos < bld->part.hi; pos++) {
        uint8_t child = 0;
        uint64_t rec = 0;
        CN_TRY(pc_array_get(&bld->asg, pos, &child));
        CN_TRY(perm_at(bld, pos, &rec));
        CN_TRY(pc_array_set(&bld->perm2, start[child]++, &rec));
    }
    for (uint64_t pos = bld->part.lo; pos < bld->part.hi; pos++) {
        uint64_t rec = 0;
        CN_TRY(pc_array_get(&bld->perm2, pos, &rec));
        CN_TRY(pc_array_set(&bld->perm, pos, &rec));
    }
    at = bld->part.lo;
    for (uint32_t j = 0; j < bld->k; j++) {
        const uint64_t id = bld->next_id + j;
        CN_TRY(meta_set(bld, id, bld->part.id, bld->members[j], level, 0));
        CN_TRY(pc_queue_push(&bld->parts, &(struct part){at, at + bld->members[j], id}));
        at += bld->members[j];
    }
    bld->next_id += bld->k;
    return CN_OK;
}

static cn_status assign_step(struct build_work *bld)
{
    const uint64_t end = bld->pos + STEP_MEMBERS < bld->part.hi ? bld->pos + STEP_MEMBERS : bld->part.hi;
    for (; bld->pos < end; bld->pos++) {
        uint64_t rec = 0;
        uint32_t best = 0;
        double d = 0;
        CN_TRY(perm_at(bld, bld->pos, &rec));
        CN_TRY(nearest(bld, rec, &best, &d));
        const uint8_t child = (uint8_t)best;
        CN_TRY(pc_array_set(&bld->asg, bld->pos, &child));
        bld->members[best]++;
    }
    if (bld->pos < bld->part.hi) return CN_OK;
    struct meta meta;
    CN_TRY(meta_get(bld, bld->part.id, &meta));
    const uint64_t m = bld->part.hi - bld->part.lo;
    uint64_t largest = 0;
    for (uint32_t j = 0; j < bld->k; j++) largest = bld->members[j] > largest ? bld->members[j] : largest;
    // A split whose largest child keeps more than 90% made no progress: the partition stays one leaf.
    if (largest * 10 > m * 9) {
        CN_TRY(meta_set(bld, bld->part.id, meta.parent, m, (uint8_t)meta.level_flags, FMT_VEC_CENT_NO_SPLIT));
        bld->pos = bld->part.lo;
        bld->kphase = K_LEAF;
        return CN_OK;
    }
    if ((uint8_t)meta.level_flags == UINT8_MAX) return CN_ERR_INTERNAL;
    CN_TRY(part_split(bld, (uint8_t)(meta.level_flags + 1)));
    bld->kphase = K_START;
    return CN_OK;
}

static cn_status sorter_put(struct build_work *bld, cn_slice key, const uint8_t *payload, uint32_t len)
{
    for (;;) {
        bool stored = false;
        CN_TRY(sort_add(&bld->sorter, key.ptr, (uint32_t)key.len, 0, payload, len, &stored));
        if (stored) return CN_OK;
        for (bool done = false; !done;) CN_TRY(sort_spill_step(&bld->sorter, &done));
    }
}

/* A leaf's members go to the sorter: each list key with its record, and each owner key with its row. A split notes
 * each member's leaf instead. */
static cn_status leaf_step(struct build_work *bld)
{
    const uint64_t end = bld->pos + STEP_MEMBERS < bld->part.hi ? bld->pos + STEP_MEMBERS : bld->part.hi;
    for (; bld->pos < end; bld->pos++) {
        uint64_t rec = 0;
        CN_TRY(perm_at(bld, bld->pos, &rec));
        if (bld->mode != MODE_BUILD) {
            CN_TRY(pc_array_set(&bld->leafof, rec, &bld->part.id));
            continue;
        }
        uint8_t owner_bytes[OWNER_BYTES];
        struct blob vecs = {.kind = BLOB_TEMP, .stream = &bld->vecs, .run = &bld->run, .len = UINT64_MAX};
        CN_TRY(blob_read(&vecs, rec * bld->rec_bytes, owner_bytes, OWNER_BYTES));
        struct store_owner owner;
        CN_TRY(owner_get(owner_bytes, bld->index->graph, &owner));
        uint8_t key[KEY_MAX], payload[FMT_VEC_OWNER_ROW_BYTES];
        base_wcursor cur = {payload, payload + 8};
        CN_ASSERT(base_wr_u64le(&cur, rec));
        CN_TRY(sorter_put(bld, list_key(key, bld->index, bld->part.id, vec_id(&owner)), payload, 8));
        cur = (base_wcursor){payload, payload + sizeof payload};
        CN_ASSERT(fmt_vec_owner_row_encode(&(struct fmt_vec_owner_row){.cluster = bld->part.id, .vec = vec_id(&owner)},
                                           &cur));
        CN_TRY(sorter_put(bld, owner_key(key, bld->index, &owner), payload, sizeof payload));
    }
    if (bld->pos == bld->part.hi) bld->kphase = K_START;
    return CN_OK;
}

static cn_status part_step(struct build_work *bld)
{
    switch (bld->kphase) {
    case K_START: return part_start(bld);
    case K_TRAIN: return train_step(bld);
    case K_ASSIGN: return assign_step(bld);
    default: return leaf_step(bld);
    }
}

static cn_status tree_add(struct build_work *bld, uint32_t tree, struct sch_wait_desc *wait, cn_slice value,
                          bool is_lob)
{
    if (!bld->tree_open[tree]) {
        static const uint16_t keyspaces[] = {FMT_KS_VEC_LIST, FMT_KS_VEC_OWNER, FMT_KS_VEC_CENT};
        CN_TRY(store_tree_build_open(bld->txn, keyspaces[tree], bld->index->graph, bld->index->key_index,
                                     &bld->trees[tree]));
        bld->tree_open[tree] = true;
    }
    CN_TRY(store_tree_build_add(&bld->trees[tree], wait, (cn_slice){bld->key, bld->key_len}, value, is_lob));
    bld->rows[tree]++;
    return CN_OK;
}

static cn_status tree_end(struct build_work *bld, uint32_t tree, struct sch_wait_desc *wait)
{
    if (!bld->tree_open[tree]) return CN_OK;
    CN_TRY(store_tree_build_end(&bld->trees[tree], wait, &bld->refs[tree]));
    bld->tree_open[tree] = false;
    return CN_OK;
}

/* The sorted list rows, codes computed against their leaf, then the owner rows; a row is added again after CN_WAIT. */
static cn_status trees_step(struct build_work *bld, struct sch_wait_desc *wait)
{
    for (uint32_t item = 0; item < STEP_MEMBERS / 8; item++) {
        if (!bld->pending) {
            cn_slice key, payload;
            const cn_status status = sort_next(&bld->sorter, &key, &payload);
            if (status == CN_EOF) {
                CN_TRY(tree_end(bld, TREE_LIST, wait));
                CN_TRY(tree_end(bld, TREE_OWNER, wait));
                sort_close(&bld->sorter);
                bld->sorter_open = false;
                bld->pos = 1;
                bld->phase = B_CENT;
                return CN_OK;
            }
            CN_TRY(status);
            if (key.len > KEY_MAX || payload.len > sizeof bld->payload) return CN_ERR_INTERNAL;
            memcpy(bld->key, key.ptr, key.len);
            bld->key_len = (uint32_t)key.len;
            memcpy(bld->payload, payload.ptr, payload.len);
            bld->pending = true;
            bld->out_ready = false;
        }
        const cn_slice key = {bld->key, bld->key_len};
        const uint16_t keyspace = (uint16_t)(key.ptr[0] << 8 | key.ptr[1]);
        if (keyspace == FMT_KS_VEC_OWNER) {
            CN_TRY(tree_end(bld, TREE_LIST, wait));
            CN_TRY(tree_add(bld, TREE_OWNER, wait, (cn_slice){bld->payload, FMT_VEC_OWNER_ROW_BYTES}, false));
        } else {
            if (!bld->out_ready) {
                const uint64_t rec = base_le64(bld->payload), cluster = key_u64(key, 18);
                uint8_t owner_bytes[OWNER_BYTES];
                struct src x = rec_src(bld, rec), c = cent_src(bld, cluster);
                CN_TRY(blob_read(&x.blob, rec * bld->rec_bytes, owner_bytes, OWNER_BYTES));
                CN_TRY(code_make(&x, &c, bld->spec.dims, &bld->s, owner_bytes, &bld->out, &bld->run));
                bld->out_ready = true;
            }
            bool is_lob = false;
            const cn_slice value = out_row(&bld->out, &is_lob);
            CN_TRY(tree_add(bld, TREE_LIST, wait, value, is_lob));
            out_drop(&bld->out, &bld->run);
        }
        bld->pending = false;
    }
    return CN_OK;
}

/* Centroids in id order, which is key order: a breadth-first build numbers them by level, then parent. */
static cn_status cent_step(struct build_work *bld, struct sch_wait_desc *wait)
{
    for (uint32_t item = 0; item < STEP_MEMBERS / 64 && bld->pos < bld->next_id; item++) {
        struct meta meta;
        CN_TRY(meta_get(bld, bld->pos, &meta));
        if (!bld->pending) {
            struct src c = cent_src(bld, bld->pos);
            CN_TRY(cent_make(&c, bld->spec.dims, meta.members, (uint8_t)(meta.level_flags >> 8), &bld->s, &bld->out,
                             &bld->run));
            const cn_slice key = cent_key(bld->key, bld->index, (uint8_t)meta.level_flags, meta.parent, bld->pos);
            bld->key_len = (uint32_t)key.len;
            bld->pending = true;
        }
        bool is_lob = false;
        const cn_slice value = out_row(&bld->out, &is_lob);
        CN_TRY(tree_add(bld, TREE_CENT, wait, value, is_lob));
        out_drop(&bld->out, &bld->run);
        bld->pending = false;
        bld->pos++;
    }
    if (bld->pos < bld->next_id) return CN_OK;
    CN_TRY(tree_end(bld, TREE_CENT, wait));
    bld->phase = B_PUBLISH;
    return CN_OK;
}

cn_status vec_ivf_build_open(struct vec_build *build, struct exec_ctx *exec, const struct cat_index *index)
{
    memset(build, 0, sizeof *build);
    struct vec_spec spec;
    CN_TRY(vec_spec_decode(index->spec, &spec));
    if (index->n_props != 1 || index->key_index == 0) return CN_ERR_ARGUMENT;
    mem_slab slab;
    CN_TRY(mem_slab_get(exec->run.runtime, exec->run.account, &slab));
    struct build_work *bld = slab.ptr;
    memset(bld, 0, sizeof *bld);
    bld->run = exec->run;
    bld->slab = slab;
    bld->txn = exec->txn;
    bld->index = index;
    bld->spec = spec;
    bld->rec_bytes = OWNER_BYTES + 8ull * spec.dims;
    ((struct build_state *)(void *)build->state)->bld = bld;
    // The cache is a speed-up only: without its slab the centroids are read from their paged array.
    if (mem_slab_get(bld->run.runtime, bld->run.account, &bld->cache_slab) == CN_OK) bld->cache = bld->cache_slab.ptr;
    cn_status status = tmp_stream_create(&bld->run, TMP_REWINDABLE, &bld->vecs);
    bld->vecs_open = status == CN_OK;
    if (status == CN_OK) status = fts_owners_open(&bld->owners, bld->txn, &bld->run, index);
    bld->owners_open = status == CN_OK;
    if (status != CN_OK) vec_ivf_build_close(build);
    return status;
}

cn_status vec_ivf_build_step(struct vec_build *build, struct sch_wait_desc *wait, bool *done)
{
    struct build_work *bld = build_of(build);
    *done = false;
    switch (bld->phase) {
    case B_SCAN: return scan_step(bld);
    case B_MEAN: return mean_step(bld);
    case B_PART: return part_step(bld);
    case B_FINISH:
        if (!bld->sorter_open) {
            bld->phase = B_PUBLISH;
            return CN_OK;
        }
        for (bool ready = false; !ready;) CN_TRY(sort_finish_step(&bld->sorter, &ready));
        bld->phase = B_TREES;
        return CN_OK;
    case B_TREES: return trees_step(bld, wait);
    case B_CENT: return cent_step(bld, wait);
    case B_PUBLISH: {
        struct store_tree_ref refs[TREES];
        uint64_t n = 0;
        for (uint32_t i = 0; i < TREES; i++)
            if (bld->rows[i] != 0) refs[n++] = bld->refs[i];
        if (n != 0) CN_TRY(store_tree_publish(bld->txn, refs, n));
        bld->phase = B_DONE;
        *done = true;
        return CN_OK;
    }
    default: *done = true; return CN_OK;
    }
}

static void bld_free(struct build_work *bld)
{
    if (bld->owners_open) fts_owners_close(&bld->owners);
    if (bld->iter_open) store_iter_close(&bld->rows_iter);
    if (bld->sorter_open) sort_close(&bld->sorter);
    if (bld->parts_open) pc_queue_close(&bld->parts);
    if (bld->arrays_open) {
        struct pc_array *arrays[ARRAYS];
        arrays_of(bld, arrays);
        for (uint32_t i = 0; i < ARRAYS; i++) pc_array_close(arrays[i]);
    }
    if (bld->vecs_open) tmp_stream_drop(&bld->vecs);
    out_drop(&bld->out, &bld->run);
    // An abort that would wait leaves its pages to the rollback, which reclaims the transaction's staging owner.
    struct sch_wait_desc wait = {0};
    for (uint32_t i = 0; i < TREES; i++)
        if (bld->tree_open[i]) (void)store_tree_build_abort(&bld->trees[i], &wait);
    const struct run_ctx run = bld->run;
    if (bld->cache != nullptr) mem_slab_put(run.runtime, run.account, bld->cache_slab);
    mem_slab_put(run.runtime, run.account, bld->slab);
}

void vec_ivf_build_close(struct vec_build *build)
{
    struct build_work *bld = build_of(build);
    if (bld != nullptr) bld_free(bld);
    memset(build, 0, sizeof *build);
}

/* ---- rebalancing ---- */

/* At the statement's flush, inside its transaction, each leaf its changes touched is judged: past SPLIT_AT members it
 * splits as a build splits a partition, its members moving to the new leaves under it; below MERGE_AT its members move
 * to the nearest sibling leaf and its centroid goes. */
enum : uint32_t { SPLIT_AT = 2 * LEAF_MAX, MERGE_AT = LEAF_TARGET / 2 };
enum : uint8_t { R_SCAN = B_DONE + 1, R_IDS, R_MOVE, R_CENT, R_PICK, R_DROP, R_END };

static void rebal_close(struct change_work *work)
{
    if (work->rebal == nullptr) return;
    bld_free(work->rebal);
    work->rebal = nullptr;
}

/* New centroids take ids from the catalog sequence with the top bit set, past every id a build numbers. */
static uint64_t global_id(const struct build_work *bld, uint64_t local)
{
    return local == 1 ? bld->target : 1ull << 63 | (bld->base + local - 2);
}

static cn_status cent_load(struct build_work *bld, const struct blob *blob, uint64_t local)
{
    struct src c = src_blob(blob, CENT_HEAD);
    const uint32_t dims = bld->spec.dims;
    for (uint32_t first = 0; first < dims; first += CHUNK) {
        const uint32_t n = dims - first < CHUNK ? dims - first : CHUNK;
        CN_TRY(src_read(&c, first, n, bld->s.x, bld->s.raw));
        CN_TRY(pc_array_write_run(&bld->cent, local * dims + first, n, bld->s.x));
    }
    return CN_OK;
}

/* The leaf's members with their vectors, as a build's scan records them. */
static cn_status rebal_scan_step(struct build_work *bld)
{
    const struct store_rows *rows = nullptr;
    const cn_status status = store_iter_next_rows(&bld->rows_iter, &rows);
    if (status == CN_EOF) {
        store_iter_close(&bld->rows_iter);
        bld->iter_open = false;
        CN_TRY(tmp_stream_seal(&bld->vecs));
        CN_TRY(arrays_open(bld));
        for (uint64_t i = 0; i < bld->n; i++) CN_TRY(pc_array_set(&bld->perm, i, &i));
        if (bld->mode == MODE_MERGE) {
            bld->phase = R_PICK;
            return CN_OK;
        }
        CN_TRY(meta_set(bld, 1, 0, bld->n, bld->target_level, 0));
        CN_TRY(pc_queue_push(&bld->parts, &(struct part){0, bld->n, 1}));
        bld->next_id = 2;
        bld->kphase = K_START;
        bld->phase = B_PART;
        return CN_OK;
    }
    CN_TRY(status);
    for (uint32_t i = 0; i < rows->n; i++) {
        struct blob blob;
        uint8_t owner_bytes[OWNER_BYTES];
        CN_TRY(blob_of_row(bld->txn, &bld->run, &rows->row[i], &blob));
        CN_TRY(blob_read(&blob, 16, owner_bytes, OWNER_BYTES));
        CN_TRY(owner_get(owner_bytes, bld->index->graph, &bld->owner));
        CN_TRY(store_element_props(bld->txn, &bld->owner, scan_prop, bld));
    }
    return CN_OK;
}

/* The centroid row of id under the target's parent into cent[local]; *found false when it is gone. */
static cn_status sibling_load(struct build_work *bld, uint64_t id, uint64_t local, bool *found)
{
    uint8_t key[KEY_MAX];
    struct blob blob;
    cn_status status = point_row(&bld->rows_iter, bld->txn, &bld->run, FMT_KS_VEC_CENT, bld->index,
                                 cent_key(key, bld->index, bld->target_level, bld->target_parent, id), &blob, found);
    if (status == CN_OK && *found) status = cent_check(&blob, bld->spec.dims);
    if (status == CN_OK && *found) status = cent_load(bld, &blob, local);
    store_iter_close(&bld->rows_iter);
    return status;
}

/* Whether a centroid has no children. */
static cn_status is_leaf(struct build_work *bld, uint64_t id, bool *leaf)
{
    uint8_t low[KEY_MAX], high[KEY_MAX];
    *leaf = bld->target_level == UINT8_MAX;
    if (*leaf) return CN_OK;
    const cn_slice prefix = cent_prefix(low, bld->index, (uint8_t)(bld->target_level + 1), id);
    CN_TRY(store_iter_open(&bld->rows_iter, bld->txn, &bld->run, FMT_KS_VEC_CENT, bld->index->graph, bld->index->key_index,
                           prefix, prefix_end(prefix, high), nullptr));
    const struct store_rows *rows = nullptr;
    const cn_status status = store_iter_next_rows(&bld->rows_iter, &rows);
    store_iter_close(&bld->rows_iter);
    if (status == CN_EOF) *leaf = true;
    if (status == CN_OK) *leaf = rows->n == 0;
    return status == CN_EOF ? CN_OK : status;
}

/* The merge's sibling: the leaf under the same parent whose centroid is nearest the target's (cent[1] and cent[0]). */
static cn_status pick_step(struct build_work *bld)
{
    bool found = false;
    CN_TRY(sibling_load(bld, bld->target, 1, &found));
    if (!found) {
        bld->phase = R_END;
        return CN_OK;
    }
    uint8_t low[KEY_MAX], high[KEY_MAX];
    const cn_slice prefix = cent_prefix(low, bld->index, bld->target_level, bld->target_parent);
    CN_TRY(store_iter_open(&bld->rows_iter, bld->txn, &bld->run, FMT_KS_VEC_CENT, bld->index->graph, bld->index->key_index,
                           prefix, prefix_end(prefix, high), nullptr));
    uint64_t n = 0;
    cn_status status = CN_OK;
    while (status == CN_OK) {
        const struct store_rows *rows = nullptr;
        status = store_iter_next_rows(&bld->rows_iter, &rows);
        for (uint32_t i = 0; status == CN_OK && i < rows->n; i++) {
            const uint64_t id = key_u64(rows->row[i].key, prefix.len);
            if (id == bld->target) continue;
            struct blob blob;
            double d = 0;
            status = blob_of_row(bld->txn, &bld->run, &rows->row[i], &blob);
            if (status == CN_OK) status = cent_check(&blob, bld->spec.dims);
            struct src c = src_blob(&blob, CENT_HEAD), t = cent_src(bld, 1);
            if (status == CN_OK) status = centroid_distance(&c, &t, bld->spec.dims, &bld->s, false, &d);
            if (status == CN_OK) status = pc_array_set(&bld->perm2, n, &id);
            if (status == CN_OK) status = pc_array_set(&bld->tdist, n++, &d);
        }
    }
    store_iter_close(&bld->rows_iter);
    if (status != CN_EOF) return status;
    // Nearest first; an inner sibling is passed over.
    for (uint64_t tried = 0; tried < n; tried++) {
        uint64_t best = n, id = 0;
        double best_d = 0;
        for (uint64_t i = 0; i < n; i++) {
            double d = 0;
            CN_TRY(pc_array_get(&bld->tdist, i, &d));
            if (d >= 0 && (best == n || d < best_d)) {
                best = i;
                best_d = d;
            }
        }
        const double used = -1;
        CN_TRY(pc_array_set(&bld->tdist, best, &used));
        CN_TRY(pc_array_get(&bld->perm2, best, &id));
        bool leaf = false;
        CN_TRY(is_leaf(bld, id, &leaf));
        if (!leaf) continue;
        CN_TRY(sibling_load(bld, id, 0, &found));
        if (!found) return CN_ERR_CORRUPT_PAGE;
        bld->to = id;
        bld->pos = 0;
        bld->sub = 0;
        bld->phase = R_MOVE;
        return CN_OK;
    }
    bld->phase = R_END;
    return CN_OK;
}

/* Each member to its new leaf: the list row from the old leaf to the new one, its code against the new centroid, and
 * the owner row; a write that waits is made again. */
static cn_status move_step(struct build_work *bld, struct store_wstate *wst, struct sch_wait_desc *wait)
{
    for (uint32_t item = 0; item < STEP_MEMBERS / 8 && bld->pos < bld->n; item++) {
        uint64_t local = 0;
        if (bld->mode == MODE_SPLIT) CN_TRY(pc_array_get(&bld->leafof, bld->pos, &local));
        if (bld->mode == MODE_SPLIT && local == 1) {
            bld->pos++;
            continue;
        }
        const uint64_t to = bld->mode == MODE_SPLIT ? global_id(bld, local) : bld->to;
        uint8_t owner_bytes[OWNER_BYTES], key[KEY_MAX];
        struct src x = rec_src(bld, bld->pos);
        struct store_owner owner;
        CN_TRY(blob_read(&x.blob, bld->pos * bld->rec_bytes, owner_bytes, OWNER_BYTES));
        CN_TRY(owner_get(owner_bytes, bld->index->graph, &owner));
        const uint64_t vec = vec_id(&owner);
        if (bld->sub == 0) {
            struct src c = cent_src(bld, local);
            CN_TRY(code_make(&x, &c, bld->spec.dims, &bld->s, owner_bytes, &bld->out, &bld->run));
            bld->sub = 1;
        }
        if (bld->sub == 1) {
            CN_TRY(store_del(bld->txn, wst, wait, list_key(key, bld->index, bld->target, vec)));
            memset(wst, 0, sizeof *wst);
            bld->sub = 2;
        }
        if (bld->sub == 2) {
            const val_ref value = out_value(&bld->out);
            CN_TRY(store_put(bld->txn, wst, wait, list_key(key, bld->index, to, vec), &value));
            memset(wst, 0, sizeof *wst);
            out_drop(&bld->out, &bld->run);
            bld->sub = 3;
        }
        uint8_t row[FMT_VEC_OWNER_ROW_BYTES];
        base_wcursor cur = {row, row + sizeof row};
        CN_ASSERT(fmt_vec_owner_row_encode(&(struct fmt_vec_owner_row){.cluster = to, .vec = vec}, &cur));
        CN_TRY(store_put_raw(bld->txn, wst, wait, owner_key(key, bld->index, &owner), (cn_slice){row, sizeof row}));
        memset(wst, 0, sizeof *wst);
        bld->sub = 0;
        bld->pos++;
    }
    if (bld->pos < bld->n) return CN_OK;
    bld->pos = 2;
    bld->phase = bld->mode == MODE_SPLIT ? R_CENT : R_DROP;
    return CN_OK;
}

/* The split's new centroids, then the leaf's own row again when the split made no progress. */
static cn_status split_cent_step(struct build_work *bld, struct store_wstate *wst, struct sch_wait_desc *wait)
{
    uint8_t key[KEY_MAX];
    struct meta meta;
    if (bld->pos < bld->next_id) {
        CN_TRY(meta_get(bld, bld->pos, &meta));
        if (!bld->pending) {
            struct src c = cent_src(bld, bld->pos);
            CN_TRY(cent_make(&c, bld->spec.dims, meta.members, (uint8_t)(meta.level_flags >> 8), &bld->s, &bld->out,
                             &bld->run));
            bld->pending = true;
        }
        const val_ref value = out_value(&bld->out);
        CN_TRY(store_put(
            bld->txn, wst, wait,
            cent_key(key, bld->index, (uint8_t)meta.level_flags, global_id(bld, meta.parent), global_id(bld, bld->pos)),
            &value));
        memset(wst, 0, sizeof *wst);
        out_drop(&bld->out, &bld->run);
        bld->pending = false;
        bld->pos++;
        return CN_OK;
    }
    CN_TRY(meta_get(bld, 1, &meta));
    if (!(meta.level_flags >> 8 & FMT_VEC_CENT_NO_SPLIT)) {
        bld->phase = R_END;
        return CN_OK;
    }
    const cn_slice at = cent_key(key, bld->index, bld->target_level, bld->target_parent, bld->target);
    if (!bld->pending) {
        struct blob blob;
        bool found = false;
        cn_status status = point_row(&bld->rows_iter, bld->txn, &bld->run, FMT_KS_VEC_CENT, bld->index, at, &blob, &found);
        if (status == CN_OK && !found) status = CN_ERR_CORRUPT_PAGE;
        if (status == CN_OK) status = cent_check(&blob, bld->spec.dims);
        struct src c = src_blob(&blob, CENT_HEAD);
        if (status == CN_OK)
            status = cent_make(&c, bld->spec.dims, bld->n, FMT_VEC_CENT_NO_SPLIT, &bld->s, &bld->out, &bld->run);
        store_iter_close(&bld->rows_iter);
        CN_TRY(status);
        bld->pending = true;
    }
    const val_ref value = out_value(&bld->out);
    CN_TRY(store_put(bld->txn, wst, wait, at, &value));
    memset(wst, 0, sizeof *wst);
    out_drop(&bld->out, &bld->run);
    bld->pending = false;
    bld->phase = R_END;
    return CN_OK;
}

static cn_status rebal_step(struct build_work *bld, struct store_wstate *wst, struct sch_wait_desc *wait)
{
    uint8_t key[KEY_MAX];
    switch (bld->phase) {
    case R_SCAN: return rebal_scan_step(bld);
    case B_PART: return part_step(bld);
    case B_FINISH: bld->phase = R_IDS; return CN_OK;
    case R_IDS:
        if (bld->next_id > 2) CN_TRY(txn_seq_take(bld->txn, FMT_SEQ_CATALOG, 0, bld->next_id - 2, wait, &bld->base));
        bld->pos = 0;
        bld->sub = 0;
        bld->phase = R_MOVE;
        return CN_OK;
    case R_PICK: return pick_step(bld);
    case R_MOVE: return move_step(bld, wst, wait);
    case R_CENT: return split_cent_step(bld, wst, wait);
    case R_DROP:
        CN_TRY(store_del(bld->txn, wst, wait,
                         cent_key(key, bld->index, bld->target_level, bld->target_parent, bld->target)));
        memset(wst, 0, sizeof *wst);
        bld->phase = R_END;
        return CN_OK;
    default: return CN_OK;
    }
}

/* What a touched leaf needs: its flags and, counted up to the bounds, its members. */
static cn_status rebal_judge(struct change_work *work, struct txn *txn, const struct cat_index *index,
                             const struct cand *cand, uint8_t *mode)
{
    uint8_t key[KEY_MAX], high[KEY_MAX];
    struct blob blob;
    bool found = false;
    *mode = MODE_BUILD;
    cn_status status = point_row(&work->iter, txn, &work->run, FMT_KS_VEC_CENT, index,
                                 cent_key(key, index, cand->level, cand->parent, cand->cluster), &blob, &found);
    uint8_t tail[CENT_HEAD];
    struct fmt_vec_cent_tail decoded = {0};
    if (status == CN_OK && found) status = blob_read(&blob, 0, tail, CENT_HEAD);
    base_cursor cur = {tail, tail + CENT_HEAD};
    if (status == CN_OK && found && !fmt_vec_cent_tail_decode(&cur, &decoded)) status = CN_ERR_CORRUPT_PAGE;
    store_iter_close(&work->iter);
    // A leaf merged away earlier in this flush has no row.
    if (status != CN_OK || !found) return status;
    const cn_slice prefix = list_prefix(key, index, cand->cluster);
    CN_TRY(store_iter_open(&work->iter, txn, &work->run, FMT_KS_VEC_LIST, index->graph, index->key_index, prefix,
                           prefix_end(prefix, high), nullptr));
    uint64_t members = 0;
    while (status == CN_OK && members <= SPLIT_AT) {
        const struct store_rows *rows = nullptr;
        status = store_iter_next_rows(&work->iter, &rows);
        if (status == CN_OK) members += rows->n;
    }
    store_iter_close(&work->iter);
    if (status != CN_OK && status != CN_EOF) return status;
    if ((cand->kinds & CAND_SPLIT) && members > SPLIT_AT && !(decoded.flags & FMT_VEC_CENT_NO_SPLIT))
        *mode = MODE_SPLIT;
    else if ((cand->kinds & CAND_MERGE) && members < MERGE_AT)
        *mode = MODE_MERGE;
    return CN_OK;
}

static cn_status rebal_open(struct change_work *work, struct txn *txn, const struct cat_index *index,
                            const struct cand *cand, uint8_t mode)
{
    mem_slab slab;
    CN_TRY(mem_slab_get(work->run.runtime, work->run.account, &slab));
    struct build_work *bld = slab.ptr;
    memset(bld, 0, sizeof *bld);
    work->rebal = bld;
    bld->run = work->run;
    bld->slab = slab;
    bld->txn = txn;
    bld->index = index;
    bld->mode = mode;
    bld->target = cand->cluster;
    bld->target_parent = cand->parent;
    bld->target_level = cand->level;
    bld->phase = R_SCAN;
    CN_TRY(vec_spec_decode(index->spec, &bld->spec));
    bld->rec_bytes = OWNER_BYTES + 8ull * bld->spec.dims;
    if (mem_slab_get(bld->run.runtime, bld->run.account, &bld->cache_slab) == CN_OK) bld->cache = bld->cache_slab.ptr;
    CN_TRY(tmp_stream_create(&bld->run, TMP_REWINDABLE, &bld->vecs));
    bld->vecs_open = true;
    uint8_t low[KEY_MAX], high[KEY_MAX];
    const cn_slice prefix = list_prefix(low, index, cand->cluster);
    CN_TRY(store_iter_open(&bld->rows_iter, txn, &bld->run, FMT_KS_VEC_LIST, index->graph, index->key_index, prefix,
                           prefix_end(prefix, high), nullptr));
    bld->iter_open = true;
    return CN_OK;
}

cn_status vec_ivf_flush_step(struct txn *txn, const struct cat_index *index, struct store_index_stmt *stmt,
                             const struct run_ctx *ctx, struct store_wstate *wst, struct sch_wait_desc *wait,
                             bool *done)
{
    struct change_work *work = ((struct change_stmt *)(void *)stmt->state)->work;
    *done = false;
    if (work == nullptr || !work->cands_open) {
        *done = true;
        return CN_OK;
    }
    work->run = *ctx;
    if (work->rebal != nullptr) {
        const cn_status status = rebal_step(work->rebal, wst, wait);
        if (status == CN_WAIT) return status;
        if (status != CN_OK || work->rebal->phase == R_END) rebal_close(work);
        return status;
    }
    if (work->flush_pos == work->cand_cap) {
        // The next flush of the statement judges only the leaves touched after this one.
        cands_close(work);
        *done = true;
        return CN_OK;
    }
    struct cand cand;
    uint8_t mode = MODE_BUILD;
    CN_TRY(pc_array_get(&work->cands[work->live], work->flush_pos, &cand));
    if (cand.cluster != 0) CN_TRY(rebal_judge(work, txn, index, &cand, &mode));
    work->flush_pos++;
    if (mode == MODE_BUILD) return CN_OK;
    const cn_status status = rebal_open(work, txn, index, &cand, mode);
    if (status != CN_OK) rebal_close(work);
    return status;
}

/* ---- probes ---- */

enum : uint8_t { P_ROOTS, P_WALK, P_DONE };

struct probe_work {
    struct store_iter iter, cent_iter;
    struct pc_pq front;
    struct fts_topk cands;
    struct pc_array resid; /* q - c of the list being read */
    struct scratch s;
    struct src q;
    struct txn *txn;
    struct run_ctx *run;
    const struct cat_index *index;
    mem_slab slab;
    uint64_t k, nprobe, lists, entries, rerank;
    uint32_t dims;
    uint8_t phase;
    bool front_open, cands_open, resid_open, exhausted, ip;
};
static_assert(sizeof(struct probe_work) <= MEM_SLAB_BYTES);

static void front_entry(uint8_t out[FRONT_BYTES], double d, uint64_t id, uint8_t level, uint64_t parent)
{
    vec_entry_encode(d, id, out);
    out[VEC_ENTRY_BYTES] = level;
    base_wcursor cur = {out + VEC_ENTRY_BYTES + 1, out + FRONT_BYTES};
    CN_ASSERT(base_wr_u64be(&cur, parent));
}

/* The children of (level, parent) onto the frontier; *any whether there were some. */
static cn_status push_children(struct probe_work *work, uint8_t level, uint64_t parent, bool *any)
{
    *any = false;
    uint8_t low[KEY_MAX], high[KEY_MAX];
    const cn_slice prefix = cent_prefix(low, work->index, level, parent);
    CN_TRY(store_iter_open(&work->iter, work->txn, work->run, FMT_KS_VEC_CENT, work->index->graph,
                           work->index->key_index, prefix, prefix_end(prefix, high), nullptr));
    cn_status status = CN_OK;
    while (status == CN_OK) {
        const struct store_rows *rows = nullptr;
        status = store_iter_next_rows(&work->iter, &rows);
        for (uint32_t i = 0; status == CN_OK && i < rows->n; i++) {
            struct blob blob;
            double d = 0;
            status = blob_of_row(work->txn, work->run, &rows->row[i], &blob);
            if (status == CN_OK) status = cent_check(&blob, work->dims);
            struct src c = src_blob(&blob, CENT_HEAD);
            if (status == CN_OK) status = centroid_distance(&work->q, &c, work->dims, &work->s, work->ip, &d);
            uint8_t entry[FRONT_BYTES];
            front_entry(entry, d, key_u64(rows->row[i].key, prefix.len), level, parent);
            if (status == CN_OK) status = pc_pq_push(&work->front, entry);
            *any = true;
        }
    }
    store_iter_close(&work->iter);
    return status == CN_EOF ? CN_OK : status;
}

/* resid = q - c for the centroid id at (level, parent); its squared norm. */
static cn_status resid_set(struct probe_work *work, uint8_t level, uint64_t parent, uint64_t id, double *qc2)
{
    uint8_t key[KEY_MAX];
    struct blob blob;
    bool found = false;
    cn_status status = point_row(&work->cent_iter, work->txn, work->run, FMT_KS_VEC_CENT, work->index,
                                 cent_key(key, work->index, level, parent, id), &blob, &found);
    if (status == CN_OK && !found) status = CN_ERR_CORRUPT_PAGE;
    if (status == CN_OK) status = cent_check(&blob, work->dims);
    struct src c = src_blob(&blob, CENT_HEAD);
    double sum = 0;
    for (uint32_t first = 0; status == CN_OK && first < work->dims; first += CHUNK) {
        const uint32_t n = work->dims - first < CHUNK ? work->dims - first : CHUNK;
        status = src_read(&work->q, first, n, work->s.x, work->s.raw);
        if (status == CN_OK) status = src_read(&c, first, n, work->s.y, work->s.raw);
        for (uint32_t i = 0; status == CN_OK && i < n; i++) {
            if (work->ip) sum -= work->s.x[i] * work->s.y[i];
            else {
                work->s.x[i] -= work->s.y[i];
                sum += work->s.x[i] * work->s.x[i];
            }
        }
        if (status == CN_OK) status = pc_array_write_run(&work->resid, first, n, work->s.x);
    }
    store_iter_close(&work->cent_iter);
    *qc2 = sum;
    return status;
}

/* The estimate |o - c|^2 + |q - c|^2 - 2 |o - c| <x, q - c> / <x, u>, from the entry's code and factors. */
static cn_status estimate(struct probe_work *work, const struct blob *entry, double qc2, double *out)
{
    uint8_t head[16];
    CN_TRY(blob_read(entry, 0, head, sizeof head));
    const double norm = rd_f64(head), factor = rd_f64(head + 8);
    double dot = 0;
    for (uint32_t first = 0; first < work->dims; first += CHUNK) {
        const uint32_t n = work->dims - first < CHUNK ? work->dims - first : CHUNK;
        CN_TRY(pc_array_read_run(&work->resid, first, n, work->s.x));
        CN_TRY(blob_read(entry, LIST_HEAD + first / 8, work->s.raw, (n + 7) / 8));
        for (uint32_t i = 0; i < n; i++) dot += (work->s.raw[i / 8] >> (i % 8) & 1) ? work->s.x[i] : -work->s.x[i];
    }
    dot /= sqrt((double)work->dims);
    *out = work->ip ? qc2 - (factor > 0 ? norm * dot / factor : 0)
                    : norm * norm + qc2 - (factor > 0 ? 2 * norm * dot / factor : 0);
    return CN_OK;
}

/* The list of centroid id, every entry ranked by its estimate; *any whether it held entries. */
static cn_status read_list(struct probe_work *work, uint8_t level, uint64_t parent, uint64_t id, bool *any)
{
    *any = false;
    uint8_t low[KEY_MAX], high[KEY_MAX];
    const cn_slice prefix = list_prefix(low, work->index, id);
    CN_TRY(store_iter_open(&work->iter, work->txn, work->run, FMT_KS_VEC_LIST, work->index->graph,
                           work->index->key_index, prefix, prefix_end(prefix, high), nullptr));
    double qc2 = 0;
    cn_status status = CN_OK;
    while (status == CN_OK) {
        const struct store_rows *rows = nullptr;
        status = store_iter_next_rows(&work->iter, &rows);
        for (uint32_t i = 0; status == CN_OK && i < rows->n; i++) {
            if (!*any) status = resid_set(work, level, parent, id, &qc2);
            *any = true;
            struct blob blob;
            if (status == CN_OK) status = blob_of_row(work->txn, work->run, &rows->row[i], &blob);
            if (status == CN_OK && blob.len != LIST_HEAD + (work->dims + 7ull) / 8) status = CN_ERR_CORRUPT_PAGE;
            double d = 0;
            if (status == CN_OK) status = estimate(work, &blob, qc2, &d);
            uint8_t owner_bytes[OWNER_BYTES];
            if (status == CN_OK) status = blob_read(&blob, 16, owner_bytes, OWNER_BYTES);
            struct store_owner owner;
            if (status == CN_OK) status = owner_get(owner_bytes, work->index->graph, &owner);
            uint8_t entry[VEC_ENTRY_BYTES + CAND_PAYLOAD];
            vec_entry_encode(d, vec_id(&owner), entry);
            base_wcursor cur = {entry + VEC_ENTRY_BYTES, entry + sizeof entry};
            CN_ASSERT(base_wr_u64le(&cur, owner.node) && base_wr_u64le(&cur, owner.type) &&
                      base_wr_u64le(&cur, owner.dst));
            if (status == CN_OK) status = fts_topk_add(&work->cands, entry);
            work->entries++;
        }
    }
    store_iter_close(&work->iter);
    return status == CN_EOF ? CN_OK : status;
}

cn_status vec_probe_open(struct vec_probe *probe, struct txn *txn, struct run_ctx *run, const struct cat_index *index,
                         const struct vec_query *query, uint64_t k, uint64_t nprobe)
{
    probe->work = nullptr;
    mem_slab slab;
    CN_TRY(mem_slab_get(run->runtime, run->account, &slab));
    struct probe_work *work = slab.ptr;
    memset(work, 0, sizeof *work);
    work->slab = slab;
    work->txn = txn;
    work->run = run;
    work->index = index;
    work->k = k;
    work->nprobe = nprobe;
    work->dims = query->dims;
    work->ip = query->metric == VEC_NEG_IP;
    probe->work = work;
    work->rerank = k > RERANK_MIN / 4 ? 4 * k : RERANK_MIN;
    cn_status status = src_value(&query->vector, run, &work->q);
    if (status == CN_OK) status = pc_pq_open(&work->front, run, FRONT_BYTES, FRONT_SLABS);
    work->front_open = status == CN_OK;
    if (status == CN_OK)
        status = fts_topk_open(&work->cands, run, work->rerank, VEC_ENTRY_BYTES, VEC_ENTRY_BYTES, CAND_PAYLOAD);
    work->cands_open = status == CN_OK;
    if (status == CN_OK) status = pc_array_open(&work->resid, run, sizeof(double), PC_HINT_GROW);
    work->resid_open = status == CN_OK;
    if (status != CN_OK) vec_probe_close(probe);
    return status;
}

cn_status vec_probe_step(struct vec_probe *probe, bool *done)
{
    struct probe_work *work = probe->work;
    *done = false;
    if (work->phase == P_ROOTS) {
        bool any = false;
        CN_TRY(push_children(work, 0, 0, &any));
        work->phase = P_WALK;
        return CN_OK;
    }
    for (uint32_t item = 0; item < 8; item++) {
        if (work->phase == P_DONE || (work->lists >= work->nprobe && work->entries >= work->k)) {
            work->phase = P_DONE;
            *done = true;
            return CN_OK;
        }
        uint8_t entry[FRONT_BYTES];
        const cn_status status = pc_pq_pop_min(&work->front, entry);
        if (status == CN_EOF) {
            work->phase = P_DONE;
            work->exhausted = true;
            continue;
        }
        CN_TRY(status);
        double d = 0;
        uint64_t id = 0;
        vec_entry_decode(entry, &d, &id);
        const uint8_t level = entry[VEC_ENTRY_BYTES];
        const uint64_t parent = key_u64((cn_slice){entry, FRONT_BYTES}, VEC_ENTRY_BYTES + 1);
        bool children = false, listed = false;
        if (level == UINT8_MAX) return CN_ERR_CORRUPT_PAGE;
        CN_TRY(push_children(work, (uint8_t)(level + 1), id, &children));
        // An inner centroid's list is read too: entries a writer put under a leaf that was split since stay found.
        CN_TRY(read_list(work, level, parent, id, &listed));
        work->lists += listed;
    }
    return CN_OK;
}

cn_status vec_probe_next(struct vec_probe *probe, struct store_owner *owner)
{
    struct probe_work *work = probe->work;
    const uint8_t *entry = nullptr;
    CN_TRY(fts_topk_next(&work->cands, &entry));
    double d = 0;
    uint64_t id = 0;
    vec_entry_decode(entry, &d, &id);
    const uint8_t *payload = entry + VEC_ENTRY_BYTES;
    const bool rel = work->index->element == CAT_ELEM_REL;
    *owner = rel ? (struct store_owner){.kind = FMT_TAG_RELATIONSHIP,
                                        .graph = work->index->graph,
                                        .node = base_le64(payload),
                                        .type = base_le64(payload + 8),
                                        .dst = base_le64(payload + 16),
                                        .rel_id = id}
                 : (struct store_owner){.kind = FMT_TAG_NODE, .graph = work->index->graph, .node = id};
    return CN_OK;
}

void vec_probe_counts(const struct vec_probe *probe, uint64_t *lists, uint64_t *entries)
{
    const struct probe_work *work = probe->work;
    *lists = work == nullptr ? 0 : work->lists;
    *entries = work == nullptr ? 0 : work->entries;
}

bool vec_probe_cut(const struct vec_probe *probe)
{
    const struct probe_work *work = probe->work;
    return work->exhausted && work->entries > work->rerank;
}

void vec_probe_close(struct vec_probe *probe)
{
    struct probe_work *work = probe->work;
    if (work == nullptr) return;
    if (work->front_open) pc_pq_close(&work->front);
    if (work->cands_open) fts_topk_close(&work->cands);
    if (work->resid_open) pc_array_close(&work->resid);
    mem_slab_put(work->run->runtime, work->run->account, work->slab);
    probe->work = nullptr;
}
