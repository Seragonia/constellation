/* The Analyze operator: CALL db.analyze() rebuilds the graph's KS_HIST rows in the statement's transaction, in bounded
 * turns, with one state slab, one iterator and one sorter at a time. */
#include "exec_internal.h"
#include "opt_internal.h"
#include "sm.h"
#include "sort.h"
#include "txn.h"

#include <math.h>
#include <string.h>

enum : uint32_t {
    AN_QUEUE = 24,          /* KS_HIST changes waiting for store */
    AN_VALUE_MAX = 640,     /* the largest KS_HIST value: the HyperLogLog registers */
    AN_STAGE = 128,         /* sorter records one input row may make */
    AN_REC_KEY = 41,        /* type class and key prefix, the longest sorter key */
    AN_KEY_MAX = 512,       /* the longest logical key */
    AN_TURN_ROWS = 1024,    /* rows a scan turn reads */
    AN_TURN_RECORDS = 1024, /* sorted records an emit turn reads */
    AN_WINDOW = STORE_ROWS_MAX,
    AN_SET_MAX = 111, /* labels of one label set */
    AN_POOL = 1024,   /* labels of the window's nodes */
    AN_CACHE = 64,    /* label sets remembered */
    AN_CACHE_LABELS = 7,
    AN_TYPES = 256, /* relationship counts remembered */
    AN_HLL_REGS = 1024,
    AN_HLL_BITS = 10,
    AN_LOG_BUCKETS = 32,
    AN_HUBS = 16,
    AN_CLASSES = 32,
    AN_DEGREE_SKETCH = 24 + 8 * AN_LOG_BUCKETS,
    AN_HUB_FIRST = OPT_HIST_SKETCH + 1,
    AN_CLASS_ROWS = 2 + OPT_HIST_MCV, /* a bucket, the common values and the header that one record can close */
    AN_DEGREE_ROWS = 2 + AN_HUBS,
    AN_PRED_ROWS = 4,
    AN_NODE_KEY = 18,
    AN_PROP_KEY = 26,
    AN_EDGE_KEY = 42, /* KS_OUT, KS_IN and KS_POSG */
    AN_TRIPLE_KEY = 24,
};
static_assert(AN_CLASSES > FMT_TAG_MERGE_SUM && AN_HLL_REGS * 5 / 8 == AN_VALUE_MAX);
static_assert(AN_SET_MAX + 1 <= AN_STAGE && AN_POOL >= 2 * AN_SET_MAX);

enum : uint8_t {
    AN_DELETE,
    AN_PROP,
    AN_DEGREE,
    AN_TRIPLE,      /* sampled relationships, keyed by target */
    AN_TRIPLE_SEEK, /* their target labels, into a temp stream */
    AN_TRIPLE_ROLL, /* the stream into (source label, type, target label) counts */
    AN_PRED,
    AN_DONE
};
enum : uint8_t { AN_SORT_IN, AN_SORT_FINISH, AN_SORT_OUT };
/* A window merge: a run of nodes, then the relationships leaving them, then those entering them. */
enum : uint8_t { AN_WIN_NODES, AN_WIN_OUT, AN_WIN_IN };
/* Why a scan turn ended. */
enum : uint8_t { AN_SCAN_TURN, AN_SCAN_ROW, AN_SCAN_SPILL, AN_SCAN_EOF };

struct an_put {
    uint8_t key[OPT_HIST_KEY_BYTES];
    bool del;
    uint16_t len;
    uint8_t value[AN_VALUE_MAX];
};

struct an_rec {
    uint8_t key_len, payload_len;
    uint8_t key[AN_REC_KEY];
    uint8_t payload[16];
};

/* Degrees of one (label, type, direction): nodes with at least one, their sum, extremes, log2 buckets, top nodes. */
struct an_hub {
    uint64_t node, degree;
};
struct an_degree {
    uint64_t nodes, sum, min, max, n_hubs;
    uint64_t log[AN_LOG_BUCKETS];
    struct an_hub hubs[AN_HUBS];
};

struct an_mcv {
    uint8_t prefix[OPT_KEY_PREFIX];
    uint64_t count;
};

/* One property key's histograms, built from its sorted sample of (type class, value prefix). */
struct an_prop {
    uint64_t prop, count, all, sampled;
    uint64_t class_n[AN_CLASSES];
    uint8_t element, cls;
    bool active, in_group;
    uint32_t bucket, step;
    uint8_t group[OPT_KEY_PREFIX], min[OPT_KEY_PREFIX];
    uint64_t group_n, cum, bucket_distinct, distinct;
    uint64_t last_leaf, pairs, shared; /* HIST_CLUSTER: adjacent sampled base rows, and those on one leaf */
    struct an_mcv mcv[OPT_HIST_MCV];
    uint32_t n_mcv;
};

struct an_node {
    uint64_t node, set;
    uint32_t first, n; /* its labels in the pool */
};
struct an_cache_slot {
    uint64_t set;
    uint64_t labels[AN_CACHE_LABELS];
    uint32_t n;
    bool valid;
};
struct an_type {
    uint64_t type, count;
    bool valid;
};

struct an_state {
    struct store_iter iter;
    struct sorter sorter;
    struct store_wstate ws;
    struct tmp_stream stream;
    struct tmp_reader reader;
    uint64_t seq, commit, graph;
    uint64_t next_prop; /* HIST_PROP */
    struct an_prop prop;
    /* The window merge, and the (node, type) run of the degree merge. */
    struct an_node window[AN_WINDOW];
    uint64_t next_node, want_type, run_type, run_count;
    uint64_t pool[AN_POOL];
    struct an_cache_slot cache[AN_CACHE];
    struct an_type types[AN_TYPES];
    /* HIST_TRIPLE: the target whose labels the pool holds. */
    uint64_t dst;
    /* HIST_PRED_DISTINCT: the predicate in progress and its sketches, subjects then objects. */
    uint64_t pred, pred_rows;
    uint32_t resume_len, high_len;
    uint32_t q_head, q_n, stage_pos, stage_n;
    uint32_t window_n, window_at, pool_n, run_node, dst_n;
    bool iter_open, sorter_open, stream_open, reader_open, spilling, scan_done;
    bool nodes_done, run_open, dst_known, pred_open;
    uint8_t phase, sort, win;
    uint8_t ks; /* HIST_PROP: 0 nodes, 1 relationships */
    struct an_put queue[AN_QUEUE];
    struct an_rec stage[AN_STAGE];
    uint8_t resume[AN_KEY_MAX + 1];
    uint8_t high[AN_KEY_MAX];
    uint8_t hll[2][AN_HLL_REGS];
};
static_assert(sizeof(struct an_state) <= MEM_SLAB_BYTES);

struct an_op {
    mem_slab slab;
    uint64_t rows_in;
    uint32_t pos;
};
static_assert(sizeof(struct an_op) <= sizeof(((exec_op *)nullptr)->priv));

static struct an_op *an_op_of(exec_op *oper)
{
    return (struct an_op *)(void *)oper->priv;
}

/* Keys and integers. */

static void an_put_be64(uint8_t *out, uint64_t value)
{
    for (uint32_t i = 0; i < 8; i++) out[i] = (uint8_t)(value >> (56 - 8 * i));
}

static uint64_t an_be64(const uint8_t *src)
{
    uint64_t value = 0;
    for (uint32_t i = 0; i < 8; i++) value = value << 8 | src[i];
    return value;
}

static void an_put_le64(uint8_t *out, uint64_t value)
{
    for (uint32_t i = 0; i < 8; i++) out[i] = (uint8_t)(value >> (8 * i));
}

static uint64_t an_le64(const uint8_t *src)
{
    uint64_t value = 0;
    for (uint32_t i = 0; i < 8; i++) value |= (uint64_t)src[i] << (8 * i);
    return value;
}

/* The logical key of tag, graph and n id columns; returns its length. */
static uint32_t an_key(uint8_t *out, uint16_t tag, uint64_t graph, const uint64_t *cols, uint32_t n)
{
    out[0] = (uint8_t)(tag >> 8);
    out[1] = (uint8_t)tag;
    an_put_be64(out + 2, graph);
    for (uint32_t i = 0; i < n; i++) an_put_be64(out + 10 + (size_t)8 * i, cols[i]);
    return 10 + 8 * n;
}

/* Id column col of a logical key of id columns. */
static uint64_t an_col(cn_slice key, uint32_t col)
{
    return an_be64(key.ptr + 10 + (size_t)8 * col);
}

/* The first key above every key that starts with prefix, inside the graph; 0, the end of the graph's tree, when none
 * is: store takes no bound past the (keyspace, graph) prefix. */
static uint32_t an_key_end(const uint8_t *prefix, uint32_t len, uint8_t *out)
{
    memcpy(out, prefix, len);
    for (uint32_t i = len; i > 10; i--)
        if (++out[i - 1] != 0) return len;
    return 0;
}

/* The keys of tag from (graph, first) up to every key of (graph, last). */
static void an_range(struct an_state *ana, uint16_t tag, uint64_t first, uint64_t last)
{
    uint8_t prefix[AN_NODE_KEY];
    ana->resume_len = an_key(ana->resume, tag, ana->graph, &first, 1);
    an_key(prefix, tag, ana->graph, &last, 1);
    ana->high_len = an_key_end(prefix, AN_NODE_KEY, ana->high);
}

static void an_range_graph(struct an_state *ana, uint16_t tag)
{
    ana->resume_len = an_key(ana->resume, tag, ana->graph, nullptr, 0);
    ana->high_len = an_key_end(ana->resume, ana->resume_len, ana->high);
}

static uint64_t an_hash_id(uint64_t id)
{
    uint8_t bytes[8];
    an_put_be64(bytes, id);
    return opt_sample_hash((cn_slice){bytes, sizeof bytes});
}

static uint32_t an_type_slot(uint64_t type)
{
    static_assert(AN_TYPES == 256);
    return (uint32_t)((type * 0x9E3779B97F4A7C15u) >> 56);
}

static uint32_t an_log2(uint64_t value)
{
    return 63 - (uint32_t)__builtin_clzll(value | 1);
}

/* HyperLogLog of 1,024 registers of 5 bits. */

static void an_hll_add(uint8_t *regs, uint64_t hash)
{
    uint64_t rest = hash << AN_HLL_BITS;
    uint32_t rank = rest == 0 ? 31 : (uint32_t)__builtin_clzll(rest) + 1;
    uint32_t idx = (uint32_t)(hash >> (64 - AN_HLL_BITS));
    if (rank > 31) rank = 31;
    if (rank > regs[idx]) regs[idx] = (uint8_t)rank;
}

static uint64_t an_hll_estimate(const uint8_t *regs)
{
    double sum = 0;
    uint32_t zeros = 0;
    for (uint32_t i = 0; i < AN_HLL_REGS; i++) {
        sum += ldexp(1.0, -(int)regs[i]);
        zeros += regs[i] == 0;
    }
    const double regs_n = AN_HLL_REGS;
    double estimate = 0.7213 / (1 + 1.079 / regs_n) * regs_n * regs_n / sum;
    // Linear counting below 2.5 m, where the raw estimate is biased.
    if (estimate <= 2.5 * regs_n && zeros > 0) estimate = regs_n * log(regs_n / zeros);
    return (uint64_t)(estimate + 0.5);
}

static void an_hll_pack(const uint8_t *regs, uint8_t out[AN_VALUE_MAX])
{
    memset(out, 0, AN_VALUE_MAX);
    for (uint32_t i = 0; i < AN_HLL_REGS; i++) {
        uint32_t bit = 5 * i;
        uint32_t bits = (uint32_t)regs[i] << (bit % 8);
        out[bit / 8] |= (uint8_t)bits;
        if (bits > 0xFF) out[bit / 8 + 1] |= (uint8_t)(bits >> 8);
    }
}

/* Degree aggregates: hubs by degree, then the smaller node; merging in any order gives the same aggregate. */

static bool an_hub_before(const struct an_hub *lhs, const struct an_hub *rhs)
{
    return lhs->degree > rhs->degree || (lhs->degree == rhs->degree && lhs->node < rhs->node);
}

static void an_hub_insert(struct an_degree *agg, struct an_hub hub)
{
    uint32_t pos = (uint32_t)agg->n_hubs;
    while (pos > 0 && an_hub_before(&hub, &agg->hubs[pos - 1])) pos--;
    if (pos == AN_HUBS) return;
    uint32_t kept = agg->n_hubs < AN_HUBS ? (uint32_t)agg->n_hubs : AN_HUBS - 1;
    memmove(&agg->hubs[pos + 1], &agg->hubs[pos], (kept - pos) * sizeof hub);
    agg->hubs[pos] = hub;
    if (agg->n_hubs < AN_HUBS) agg->n_hubs++;
}

static void an_degree_one(struct an_degree *agg, uint64_t node, uint64_t degree)
{
    *agg = (struct an_degree){.nodes = 1, .sum = degree, .min = degree, .max = degree};
    uint32_t log = an_log2(degree);
    agg->log[log < AN_LOG_BUCKETS ? log : AN_LOG_BUCKETS - 1] = 1;
    an_hub_insert(agg, (struct an_hub){node, degree});
}

static void an_degree_merge(struct an_degree *acc, const struct an_degree *next)
{
    acc->nodes += next->nodes;
    acc->sum += next->sum;
    acc->min = next->min < acc->min ? next->min : acc->min;
    acc->max = next->max > acc->max ? next->max : acc->max;
    for (uint32_t i = 0; i < AN_LOG_BUCKETS; i++) acc->log[i] += next->log[i];
    for (uint32_t i = 0; i < next->n_hubs; i++) an_hub_insert(acc, next->hubs[i]);
}

/* A degree payload: one (node, degree), or a whole aggregate once records combined. */
static cn_status an_degree_read(const uint8_t *bytes, uint64_t len, struct an_degree *out)
{
    if (len == sizeof(struct an_hub)) {
        an_degree_one(out, an_le64(bytes), an_le64(bytes + 8));
        return CN_OK;
    }
    if (len != sizeof *out) return CN_ERR_CORRUPT_TEMP;
    memcpy(out, bytes, sizeof *out);
    return out->n_hubs <= AN_HUBS ? CN_OK : CN_ERR_CORRUPT_TEMP;
}

static cn_status an_degree_combine(void *, uint8_t *acc, uint32_t *acc_len, const uint8_t *next, uint32_t next_len)
{
    struct an_degree sum, more;
    CN_TRY(an_degree_read(acc, *acc_len, &sum));
    CN_TRY(an_degree_read(next, next_len, &more));
    an_degree_merge(&sum, &more);
    memcpy(acc, &sum, sizeof sum);
    *acc_len = sizeof sum;
    return CN_OK;
}

static cn_status an_count_combine(void *, uint8_t *acc, uint32_t *acc_len, const uint8_t *next, uint32_t next_len)
{
    if (*acc_len != 8 || next_len != 8) return CN_ERR_CORRUPT_TEMP;
    an_put_le64(acc, an_le64(acc) + an_le64(next));
    *acc_len = 8;
    return CN_OK;
}

/* Equi-depth: bucket step of 64 closes once the class's running sample count reaches this. */
static uint64_t an_threshold(uint64_t sampled, uint32_t step)
{
    uint64_t whole = sampled / OPT_HIST_BUCKETS, part = sampled % OPT_HIST_BUCKETS;
    return step * whole + (step * part + OPT_HIST_BUCKETS - 1) / OPT_HIST_BUCKETS;
}

/* The 16 most common values of at least two rows; a later value replaces only a strictly rarer one. */
static void an_mcv_offer(struct an_prop *prop, const uint8_t *prefix, uint64_t count)
{
    if (count < 2) return;
    uint32_t pos = prop->n_mcv;
    if (pos == OPT_HIST_MCV) {
        pos = 0;
        for (uint32_t i = 1; i < OPT_HIST_MCV; i++) {
            const struct an_mcv *item = &prop->mcv[i], *worst = &prop->mcv[pos];
            if (item->count < worst->count ||
                (item->count == worst->count && memcmp(item->prefix, worst->prefix, OPT_KEY_PREFIX) > 0))
                pos = i;
        }
        if (prop->mcv[pos].count >= count) return;
    } else {
        prop->n_mcv++;
    }
    memcpy(prop->mcv[pos].prefix, prefix, OPT_KEY_PREFIX);
    prop->mcv[pos].count = count;
}

/* Most common first, then by prefix. */
static void an_mcv_sort(struct an_prop *prop)
{
    for (uint32_t i = 1; i < prop->n_mcv; i++)
        for (uint32_t j = i; j > 0; j--) {
            struct an_mcv *lhs = &prop->mcv[j - 1], *rhs = &prop->mcv[j];
            if (lhs->count > rhs->count ||
                (lhs->count == rhs->count && memcmp(lhs->prefix, rhs->prefix, OPT_KEY_PREFIX) < 0))
                break;
            struct an_mcv swap = *lhs;
            *lhs = *rhs;
            *rhs = swap;
        }
}

/* The queue of KS_HIST changes, handed to store in order. */

static uint32_t an_room(const struct an_state *ana)
{
    return AN_QUEUE - ana->q_n;
}

static struct an_put *an_push(struct an_state *ana)
{
    CN_ASSERT(ana->q_n < AN_QUEUE);
    return &ana->queue[(ana->q_head + ana->q_n++) % AN_QUEUE];
}

static void an_put_bytes(struct an_state *ana, uint8_t stat, const uint64_t subject[3], uint32_t bucket,
                         const uint8_t *bytes, uint32_t len)
{
    struct an_put *put = an_push(ana);
    opt_hist_key(ana->graph, stat, subject, bucket, put->key);
    put->del = false;
    put->len = (uint16_t)len;
    memcpy(put->value, bytes, len);
}

static cn_status an_put_row(struct an_state *ana, uint8_t stat, const uint64_t subject[3], uint32_t bucket,
                            const struct opt_hist_row *row)
{
    uint8_t bytes[OPT_HIST_ROW_BYTES];
    CN_TRY(opt_hist_encode(row, bytes));
    an_put_bytes(ana, stat, subject, bucket, bytes, sizeof bytes);
    return CN_OK;
}

static cn_status an_put_head(struct an_state *ana, uint8_t stat, const uint64_t subject[3], struct opt_hist_head *head)
{
    uint8_t bytes[OPT_HIST_HEAD_BYTES];
    head->commit = ana->commit;
    CN_TRY(opt_hist_head_encode(head, bytes));
    an_put_bytes(ana, stat, subject, 0, bytes, sizeof bytes);
    return CN_OK;
}

/* CN_WAIT keeps the change in progress and its write state for the next call. */
static cn_status an_drain(struct an_state *ana, struct exec_ctx *ctx)
{
    while (ana->q_n > 0) {
        const struct an_put *put = &ana->queue[ana->q_head];
        const cn_slice key = {put->key, OPT_HIST_KEY_BYTES};
        const val_ref value = {.tag = FMT_TAG_BYTES, .u.s = {put->value, put->len}};
        CN_TRY(put->del ? store_del(ctx->txn, &ana->ws, ctx->wait, key)
                        : store_put(ctx->txn, &ana->ws, ctx->wait, key, &value));
        memset(&ana->ws, 0, sizeof ana->ws);
        ana->q_head = (ana->q_head + 1) % AN_QUEUE;
        ana->q_n--;
    }
    return CN_OK;
}

static cn_status an_stat(const struct an_state *ana, struct exec_ctx *ctx, uint8_t stat, uint64_t first,
                         uint64_t second, uint64_t *out)
{
    int64_t value = 0;
    CN_TRY(store_stat_read(ctx->txn, ana->graph, stat, (const uint64_t[]){first, second, 0}, &value));
    *out = value > 0 ? (uint64_t)value : 0;
    return CN_OK;
}

/* The sorter. */

static cn_status an_sort_open(struct an_state *ana, struct exec_ctx *ctx, uint32_t key_len, sort_combine_fn combine)
{
    const struct sort_spec spec = {
        .slabs = SORT_SLABS_MIN, .prefix_len = key_len, .limit = UINT64_MAX, .combine = combine};
    CN_TRY(sort_open(&ana->sorter, &ctx->run, &spec));
    ana->sorter_open = true;
    ana->sort = AN_SORT_IN;
    ana->seq = 0;
    return CN_OK;
}

static void an_sort_close(struct an_state *ana)
{
    if (ana->sorter_open) sort_close(&ana->sorter);
    ana->sorter_open = false;
}

static struct an_rec *an_stage(struct an_state *ana, uint32_t key_len, uint32_t payload_len)
{
    CN_ASSERT(ana->stage_n < AN_STAGE && key_len <= AN_REC_KEY && payload_len <= 16);
    struct an_rec *rec = &ana->stage[ana->stage_n++];
    rec->key_len = (uint8_t)key_len;
    rec->payload_len = (uint8_t)payload_len;
    return rec;
}

/* A full run area starts a spill; the record is added again after it. */
static cn_status an_flush(struct an_state *ana)
{
    while (ana->stage_pos < ana->stage_n) {
        const struct an_rec *rec = &ana->stage[ana->stage_pos];
        bool stored = false;
        CN_TRY(sort_add(&ana->sorter, rec->key, rec->key_len, ana->seq, rec->payload, rec->payload_len, &stored));
        if (!stored) {
            ana->spilling = true;
            return CN_OK;
        }
        ana->seq++;
        ana->stage_pos++;
    }
    ana->stage_pos = ana->stage_n = 0;
    return CN_OK;
}

/* One turn of the sorter's end; true once records can be read. */
static cn_status an_sort_ready(struct an_state *ana, bool *ready)
{
    *ready = ana->sort == AN_SORT_OUT;
    if (*ready) return CN_OK;
    ana->sort = AN_SORT_FINISH;
    bool done = false;
    CN_TRY(sort_finish_step(&ana->sorter, &done));
    if (done) ana->sort = AN_SORT_OUT;
    return CN_OK;
}

/* Scans: a turn reads at most AN_TURN_ROWS rows from the resume key and closes the iterator before it returns. The
 * callback consumes a row, or sets *stop to read it again next turn. */

typedef cn_status an_row_fn(struct an_state *ana, struct exec_ctx *ctx, const struct store_row *row, bool *stop);

static cn_status an_scan(struct an_state *ana, struct exec_ctx *ctx, uint16_t tag, an_row_fn *take, uint8_t *why)
{
    *why = AN_SCAN_TURN;
    CN_TRY(store_iter_open(&ana->iter, ctx->txn, &ctx->run, tag, ana->graph, 0,
                           (cn_slice){ana->resume, ana->resume_len}, (cn_slice){ana->high, ana->high_len}, nullptr));
    ana->iter_open = true;
    cn_status status = CN_OK;
    for (uint32_t read = 0; status == CN_OK && *why == AN_SCAN_TURN && read < AN_TURN_ROWS;) {
        const struct store_rows *rows = nullptr;
        status = store_iter_next_rows(&ana->iter, &rows);
        if (status == CN_EOF) {
            *why = AN_SCAN_EOF;
            status = CN_OK;
            break;
        }
        for (uint32_t i = 0; status == CN_OK && *why == AN_SCAN_TURN && i < rows->n; i++, read++) {
            const struct store_row *row = &rows->row[i];
            bool stop = false;
            status = row->key.len > AN_KEY_MAX ? CN_ERR_CORRUPT_PAGE : take(ana, ctx, row, &stop);
            if (status != CN_OK) break;
            if (stop) {
                *why = AN_SCAN_ROW;
                break;
            }
            // The next turn starts at the first key above this one: a packed keyspace compares whole columns, so a
            // key with a byte appended would find this row again.
            ana->resume_len = an_key_end(row->key.ptr, (uint32_t)row->key.len, ana->resume);
            if (ana->stage_n > 0) status = an_flush(ana);
            if (ana->spilling) *why = AN_SCAN_SPILL;
            if (ana->resume_len == 0) *why = AN_SCAN_EOF;
        }
    }
    store_iter_close(&ana->iter);
    ana->iter_open = false;
    return status;
}

/* Every earlier KS_HIST row of the graph goes first. */

static cn_status an_delete_take(struct an_state *ana, struct exec_ctx *, const struct store_row *row, bool *stop)
{
    if (an_room(ana) == 0) {
        *stop = true;
        return CN_OK;
    }
    if (row->key.len != OPT_HIST_KEY_BYTES) return CN_ERR_CORRUPT_PAGE;
    struct an_put *put = an_push(ana);
    memcpy(put->key, row->key.ptr, OPT_HIST_KEY_BYTES);
    put->del = true;
    put->len = 0;
    return CN_OK;
}

static cn_status an_delete_step(struct an_state *ana, struct exec_ctx *ctx)
{
    uint8_t why = 0;
    CN_TRY(an_scan(ana, ctx, FMT_KS_HIST, an_delete_take, &why));
    if (why == AN_SCAN_EOF) {
        ana->phase = AN_PROP;
        an_range_graph(ana, FMT_KS_NPROP);
    }
    return CN_OK;
}

/* HIST_PROP: per property key, its sample sorted by (type class, value key prefix). */

struct an_prefix_sink {
    struct val_sink sink;
    uint8_t *bytes;
    uint32_t len;
};

static cn_status an_prefix_write(struct val_sink *sink, const uint8_t *bytes, uint32_t n)
{
    struct an_prefix_sink *prefix = (struct an_prefix_sink *)sink;
    uint32_t room = OPT_KEY_PREFIX - prefix->len, take = n < room ? n : room;
    memcpy(prefix->bytes + prefix->len, bytes, take);
    prefix->len += take;
    return CN_OK;
}

static cn_status an_prop_take(struct an_state *ana, struct exec_ctx *ctx, const struct store_row *row, bool *stop)
{
    struct an_prop *prop = &ana->prop;
    if (row->key.len != AN_PROP_KEY) return CN_ERR_CORRUPT_PAGE;
    if (!prop->active || an_col(row->key, 0) != prop->prop) {
        // A new key: the previous key's histograms first, then this key's count.
        ana->next_prop = an_col(row->key, 0);
        *stop = true;
        return CN_OK;
    }
    if (!opt_sample_keeps(opt_sample_hash(row->key), prop->count)) return CN_OK;
    // A delta row has no leaf: the pairs count base rows only.
    if (row->leaf != 0) {
        if (prop->last_leaf != 0) {
            prop->pairs++;
            prop->shared += row->leaf == prop->last_leaf;
        }
        prop->last_leaf = row->leaf;
    }
    base_cursor input = {row->value.ptr, row->value.ptr + row->value.len};
    val_ref value = {0};
    uint8_t tag = 0;
    const struct txn_env *env = txn_env(ctx->txn);
    // A large value, a lob cell or a LOB_REF, keys as its inline twin read from the database file through the pool.
    lob_loc loc = {0};
    bool large = row->value_is_lob;
    if (large) {
        if (!fmt_lob_decode(&input, &loc.lob) || input.p != input.end) return CN_ERR_CORRUPT_PAGE;
    } else {
        if (!val_decode(&input, &value) || input.p != input.end) return CN_ERR_CORRUPT_PAGE;
        large = value.tag == FMT_TAG_LOB_REF;
        if (large) memcpy(&loc.lob, value.u.raw, sizeof loc.lob);
    }
    tag = value.tag;
    if (large) {
        loc.file = env->sm->slot;
        loc.lease = buf_file_lease(env->pool, loc.file);
        static_assert(sizeof loc <= sizeof value.u.raw);
        value = (val_ref){.tag = FMT_TAG_LOB_REF};
        memcpy(value.u.raw, &loc, sizeof loc);
        tag = loc.lob.inner_tag;
    }
    struct an_rec *rec = an_stage(ana, AN_REC_KEY, 0);
    memset(rec->key, 0, AN_REC_KEY);
    struct an_prefix_sink sink = {{an_prefix_write}, rec->key + 1, 0};
    cn_status status = val_key(&value, VAL_CMP_CYPHER, env->pool, &sink.sink);
    if (status == CN_ERR_TYPE) {
        // A type Cypher does not order has no histogram.
        ana->stage_n--;
        return CN_OK;
    }
    CN_TRY(status);
    rec->key[0] = opt_type_class(tag);
    prop->class_n[rec->key[0]]++;
    prop->sampled++;
    return CN_OK;
}

static const uint64_t *an_prop_subject(const struct an_prop *prop, uint64_t subject[3])
{
    subject[0] = prop->prop;
    subject[1] = prop->cls;
    subject[2] = prop->element;
    return subject;
}

/* Ends the run of one value: its rows join the bucket, which closes at the next equi-depth step they reach. */
static cn_status an_group_end(struct an_state *ana)
{
    struct an_prop *prop = &ana->prop;
    uint64_t subject[3];
    uint64_t sampled = prop->class_n[prop->cls];
    if (prop->distinct++ == 0) memcpy(prop->min, prop->group, OPT_KEY_PREFIX);
    prop->cum += prop->group_n;
    prop->bucket_distinct++;
    an_mcv_offer(prop, prop->group, prop->group_n);
    if (prop->cum >= an_threshold(sampled, prop->step)) {
        struct opt_hist_row row = {.rows_le = prop->cum, .distinct = prop->bucket_distinct};
        memcpy(row.bound, prop->group, OPT_KEY_PREFIX);
        CN_TRY(an_put_row(ana, HIST_PROP, an_prop_subject(prop, subject), ++prop->bucket, &row));
        prop->bucket_distinct = 0;
        while (prop->step <= OPT_HIST_BUCKETS && an_threshold(sampled, prop->step) <= prop->cum) prop->step++;
    }
    return CN_OK;
}

/* The common values and the header of one (key, class). */
static cn_status an_class_end(struct an_state *ana)
{
    struct an_prop *prop = &ana->prop;
    uint64_t subject[3];
    an_prop_subject(prop, subject);
    an_mcv_sort(prop);
    for (uint32_t i = 0; i < prop->n_mcv; i++) {
        struct opt_hist_row row = {.rows_le = prop->mcv[i].count, .distinct = 1};
        memcpy(row.bound, prop->mcv[i].prefix, OPT_KEY_PREFIX);
        CN_TRY(an_put_row(ana, HIST_PROP, subject, OPT_HIST_MCV_FIRST + i, &row));
    }
    uint64_t sampled = prop->class_n[prop->cls], rows = sampled;
    // Under the sample size every row was kept; above it, the class's share of the exact count.
    if (prop->count > OPT_SAMPLE_ROWS && prop->sampled > 0)
        rows = (uint64_t)opt_min((double)sampled * (double)prop->count / (double)prop->sampled + 0.5, 0x1p62);
    struct opt_hist_head head = {.sampled = sampled,
                                 .rows = rows > sampled ? rows : sampled,
                                 .nulls = prop->all > prop->count ? prop->all - prop->count : 0,
                                 .distinct = prop->distinct};
    memcpy(head.min, prop->min, OPT_KEY_PREFIX);
    memcpy(head.max, prop->group, OPT_KEY_PREFIX);
    CN_TRY(an_put_head(ana, HIST_PROP, subject, &head));
    prop->cum = prop->bucket_distinct = prop->distinct = 0;
    prop->bucket = prop->n_mcv = 0;
    prop->step = 1;
    return CN_OK;
}

/* Reads sorted (class, prefix) records while the queue can take what one record closes. */
static cn_status an_prop_emit(struct an_state *ana, bool *done)
{
    struct an_prop *prop = &ana->prop;
    *done = false;
    for (uint32_t i = 0; i < AN_TURN_RECORDS && an_room(ana) >= AN_CLASS_ROWS + 1; i++) {
        cn_slice key, payload;
        cn_status status = sort_next(&ana->sorter, &key, &payload);
        if (status == CN_EOF) {
            if (prop->in_group) {
                CN_TRY(an_group_end(ana));
                CN_TRY(an_class_end(ana));
            }
            if (prop->pairs > 0) {
                const uint64_t subject[3] = {prop->element == PLAN_ELEMENT_NODE ? FMT_KS_NPROP : FMT_KS_EPROP,
                                             prop->prop, 0};
                uint8_t bytes[16];
                an_put_le64(bytes, prop->pairs);
                an_put_le64(bytes + 8, prop->shared);
                an_put_bytes(ana, HIST_CLUSTER, subject, 0, bytes, sizeof bytes);
            }
            *done = true;
            return CN_OK;
        }
        CN_TRY(status);
        if (key.len != AN_REC_KEY || key.ptr[0] >= AN_CLASSES) return CN_ERR_CORRUPT_TEMP;
        bool same_class = prop->in_group && key.ptr[0] == prop->cls;
        if (same_class && memcmp(key.ptr + 1, prop->group, OPT_KEY_PREFIX) == 0) {
            prop->group_n++;
            continue;
        }
        if (prop->in_group) {
            CN_TRY(an_group_end(ana));
            if (!same_class) CN_TRY(an_class_end(ana));
        }
        prop->cls = key.ptr[0];
        memcpy(prop->group, key.ptr + 1, OPT_KEY_PREFIX);
        prop->group_n = 1;
        prop->in_group = true;
    }
    return CN_OK;
}

static cn_status an_prop_step(struct an_state *ana, struct exec_ctx *ctx)
{
    static const uint16_t tags[2] = {FMT_KS_NPROP, FMT_KS_EPROP};
    struct an_prop *prop = &ana->prop;
    if (prop->active && ana->sort != AN_SORT_IN) {
        bool ready = false, done = false;
        CN_TRY(an_sort_ready(ana, &ready));
        if (ready) CN_TRY(an_prop_emit(ana, &done));
        if (!done) return CN_OK;
        an_sort_close(ana);
        prop->active = false;
        return CN_OK;
    }
    if (ana->scan_done) {
        // Relationship properties next, then degrees.
        ana->scan_done = false;
        if (ana->ks++ == 0) {
            an_range_graph(ana, FMT_KS_EPROP);
            return CN_OK;
        }
        ana->phase = AN_DEGREE;
        return CN_OK;
    }
    uint8_t why = 0;
    CN_TRY(an_scan(ana, ctx, tags[ana->ks], an_prop_take, &why));
    if (why == AN_SCAN_EOF) ana->scan_done = true;
    if (why != AN_SCAN_EOF && why != AN_SCAN_ROW) return CN_OK;
    if (prop->active) {
        ana->sort = AN_SORT_FINISH;
        return CN_OK;
    }
    if (why == AN_SCAN_EOF) return CN_OK;
    uint8_t element = ana->ks == 0 ? PLAN_ELEMENT_NODE : PLAN_ELEMENT_RELATIONSHIP;
    *prop = (struct an_prop){.prop = ana->next_prop, .element = element, .step = 1, .active = true};
    CN_TRY(an_stat(ana, ctx, STAT_PROP_VALUES, prop->prop, element, &prop->count));
    CN_TRY(an_stat(ana, ctx, ana->ks == 0 ? STAT_NODES : STAT_RELS, 0, 0, &prop->all));
    return an_sort_open(ana, ctx, AN_REC_KEY, nullptr);
}

/* Window merges for HIST_DEGREE and HIST_TRIPLE: up to 128 nodes of KS_NODE with their labels, then the KS_OUT (and
 * KS_IN) range of exactly those nodes, in node order. A label set's labels come from a small cache, else from
 * store_element_labels of a node that has it. */

static cn_status an_node_take(struct an_state *ana, struct exec_ctx *, const struct store_row *row, bool *stop)
{
    if (ana->window_n == AN_WINDOW) {
        *stop = true;
        return CN_OK;
    }
    if (row->key.len != AN_NODE_KEY || row->value.len != 16) return CN_ERR_CORRUPT_PAGE;
    ana->window[ana->window_n++] = (struct an_node){.node = an_col(row->key, 0), .set = an_le64(row->value.ptr)};
    return CN_OK;
}

struct an_labels_ctx {
    struct an_state *ana;
    uint32_t n;
};

static cn_status an_label_seen(void *ctx, uint64_t label)
{
    struct an_labels_ctx *labels = ctx;
    if (labels->n == AN_SET_MAX) return CN_ERR_CORRUPT_PAGE;
    labels->ana->pool[labels->ana->pool_n + labels->n++] = label;
    return CN_OK;
}

/* Appends node's labels to the pool after pool_n; set is its label set when known, else UINT64_MAX. */
static cn_status an_labels(struct an_state *ana, struct exec_ctx *ctx, uint64_t node, uint64_t set, uint32_t *n)
{
    *n = 0;
    if (set == 0) return CN_OK;
    struct an_cache_slot *slot = &ana->cache[(set * 0x9E3779B97F4A7C15u) >> 58];
    static_assert(AN_CACHE == 64);
    if (set != UINT64_MAX && slot->valid && slot->set == set) {
        memcpy(&ana->pool[ana->pool_n], slot->labels, slot->n * sizeof slot->labels[0]);
        *n = slot->n;
        return CN_OK;
    }
    struct an_labels_ctx labels = {ana, 0};
    const struct store_owner owner = {.kind = FMT_TAG_NODE, .graph = ana->graph, .node = node};
    CN_TRY(store_element_labels(ctx->txn, &owner, an_label_seen, &labels));
    if (set != UINT64_MAX && labels.n <= AN_CACHE_LABELS) {
        *slot = (struct an_cache_slot){.set = set, .n = labels.n, .valid = true};
        memcpy(slot->labels, &ana->pool[ana->pool_n], labels.n * sizeof slot->labels[0]);
    }
    *n = labels.n;
    return CN_OK;
}

/* The next window, with no iterator open while its labels are read. */
static cn_status an_window_nodes(struct an_state *ana, struct exec_ctx *ctx)
{
    ana->window_n = ana->window_at = ana->pool_n = 0;
    ana->resume_len = an_key(ana->resume, FMT_KS_NODE, ana->graph, &ana->next_node, 1);
    ana->high_len = an_key_end(ana->resume, 10, ana->high);
    uint8_t why = 0;
    CN_TRY(an_scan(ana, ctx, FMT_KS_NODE, an_node_take, &why));
    uint32_t read = ana->window_n;
    if (read == 0) {
        ana->nodes_done = true;
        return CN_OK;
    }
    for (uint32_t i = 0; i < read; i++) {
        if (i > 0 && ana->pool_n > AN_POOL - AN_SET_MAX) {
            ana->window_n = i;
            break;
        }
        struct an_node *node = &ana->window[i];
        CN_TRY(an_labels(ana, ctx, node->node, node->set, &node->n));
        node->first = ana->pool_n;
        ana->pool_n += node->n;
    }
    uint64_t last = ana->window[ana->window_n - 1].node;
    if (ana->window_n < read) {
        ana->next_node = ana->window[ana->window_n].node;
        ana->nodes_done = false;
    } else {
        ana->next_node = last + 1;
        ana->nodes_done = why == AN_SCAN_EOF || last == UINT64_MAX;
    }
    an_range(ana, FMT_KS_OUT, ana->window[0].node, last);
    ana->win = AN_WIN_OUT;
    return CN_OK;
}

/* Moves the window cursor to node; false when the window does not hold it. */
static bool an_window_find(struct an_state *ana, uint64_t node)
{
    while (ana->window_at < ana->window_n && ana->window[ana->window_at].node < node) ana->window_at++;
    return ana->window_at < ana->window_n && ana->window[ana->window_at].node == node;
}

/* One sorter record per label of the run's node, and one for label 0, any node. */
static void an_run_close(struct an_state *ana)
{
    const struct an_node *node = &ana->window[ana->run_node];
    for (uint32_t i = 0; i <= node->n; i++) {
        struct an_rec *rec = an_stage(ana, 17, sizeof(struct an_hub));
        an_put_be64(rec->key, i < node->n ? ana->pool[node->first + i] : 0);
        an_put_be64(rec->key + 8, ana->run_type);
        rec->key[16] = ana->win == AN_WIN_OUT ? 1 : 2;
        an_put_le64(rec->payload, node->node);
        an_put_le64(rec->payload + 8, ana->run_count);
    }
    ana->run_open = false;
}

static cn_status an_degree_take(struct an_state *ana, struct exec_ctx *, const struct store_row *row, bool *)
{
    if (row->key.len != AN_EDGE_KEY) return CN_ERR_CORRUPT_PAGE;
    uint64_t from = an_col(row->key, 0), type = an_col(row->key, 1);
    if (ana->run_open && (ana->window[ana->run_node].node != from || ana->run_type != type)) an_run_close(ana);
    if (!an_window_find(ana, from)) return CN_OK;
    if (!ana->run_open) {
        ana->run_open = true;
        ana->run_node = ana->window_at;
        ana->run_type = type;
        ana->run_count = 0;
    }
    ana->run_count++;
    return CN_OK;
}

/* A sampled relationship: one record per source label, keyed by its target. */
static cn_status an_triple_take(struct an_state *ana, struct exec_ctx *, const struct store_row *row, bool *stop)
{
    if (row->key.len != AN_EDGE_KEY) return CN_ERR_CORRUPT_PAGE;
    uint64_t src = an_col(row->key, 0), type = an_col(row->key, 1), dst = an_col(row->key, 2);
    if (!an_window_find(ana, src)) return CN_OK;
    const struct an_type *count = &ana->types[an_type_slot(type)];
    if (!count->valid || count->type != type) {
        ana->want_type = type;
        *stop = true;
        return CN_OK;
    }
    if (!opt_sample_keeps(opt_sample_hash(row->key), count->count)) return CN_OK;
    const struct an_node *node = &ana->window[ana->window_at];
    for (uint32_t i = 0; i < node->n; i++) {
        struct an_rec *rec = an_stage(ana, 8, 16);
        an_put_be64(rec->key, dst);
        an_put_le64(rec->payload, ana->pool[node->first + i]);
        an_put_le64(rec->payload + 8, type);
    }
    return CN_OK;
}

/* One turn of the window merge; *finished once every node was merged. */
static cn_status an_window_step(struct an_state *ana, struct exec_ctx *ctx, bool *finished)
{
    *finished = false;
    if (ana->win == AN_WIN_NODES) {
        if (ana->nodes_done) {
            *finished = true;
            return CN_OK;
        }
        return an_window_nodes(ana, ctx);
    }
    bool degree = ana->phase == AN_DEGREE;
    uint8_t why = 0;
    CN_TRY(an_scan(ana, ctx, ana->win == AN_WIN_OUT ? FMT_KS_OUT : FMT_KS_IN, degree ? an_degree_take : an_triple_take,
                   &why));
    if (why == AN_SCAN_ROW) {
        struct an_type *count = &ana->types[an_type_slot(ana->want_type)];
        *count = (struct an_type){.type = ana->want_type, .valid = true};
        return an_stat(ana, ctx, STAT_RELS, ana->want_type, 0, &count->count);
    }
    if (why != AN_SCAN_EOF) return CN_OK;
    if (ana->run_open) an_run_close(ana);
    ana->window_at = 0;
    if (degree && ana->win == AN_WIN_OUT) {
        an_range(ana, FMT_KS_IN, ana->window[0].node, ana->window[ana->window_n - 1].node);
        ana->win = AN_WIN_IN;
        return CN_OK;
    }
    ana->win = AN_WIN_NODES;
    return CN_OK;
}

/* HIST_DEGREE rows of one (label, type, direction): header, degree sketch, top nodes. */
static cn_status an_degree_rows(struct an_state *ana, struct exec_ctx *ctx, cn_slice key, cn_slice payload)
{
    struct an_degree agg;
    if (key.len != 17 || key.ptr[16] < 1 || key.ptr[16] > 2) return CN_ERR_CORRUPT_TEMP;
    CN_TRY(an_degree_read(payload.ptr, payload.len, &agg));
    const uint64_t subject[3] = {an_be64(key.ptr), an_be64(key.ptr + 8), key.ptr[16]};
    uint64_t nodes = 0;
    CN_TRY(an_stat(ana, ctx, STAT_NODES, subject[0], 0, &nodes));
    if (nodes < agg.nodes) nodes = agg.nodes;
    struct opt_hist_head head = {.sampled = nodes, .rows = nodes, .nulls = nodes - agg.nodes};
    an_put_be64(head.min, agg.min);
    an_put_be64(head.max, agg.max);
    CN_TRY(an_put_head(ana, HIST_DEGREE, subject, &head));
    uint8_t sketch[AN_DEGREE_SKETCH];
    an_put_le64(sketch, agg.sum);
    an_put_le64(sketch + 8, agg.nodes);
    an_put_le64(sketch + 16, agg.max);
    for (uint32_t i = 0; i < AN_LOG_BUCKETS; i++) an_put_le64(sketch + 24 + (size_t)8 * i, agg.log[i]);
    an_put_bytes(ana, HIST_DEGREE, subject, OPT_HIST_SKETCH, sketch, sizeof sketch);
    for (uint32_t i = 0; i < agg.n_hubs; i++) {
        struct opt_hist_row row = {.rows_le = agg.hubs[i].degree, .distinct = 1};
        an_put_be64(row.bound, agg.hubs[i].node);
        CN_TRY(an_put_row(ana, HIST_DEGREE, subject, AN_HUB_FIRST + i, &row));
    }
    return CN_OK;
}

static cn_status an_degree_emit(struct an_state *ana, struct exec_ctx *ctx, bool *done)
{
    *done = false;
    for (uint32_t i = 0; i < AN_TURN_RECORDS && an_room(ana) >= AN_DEGREE_ROWS; i++) {
        cn_slice key, payload;
        cn_status status = sort_next(&ana->sorter, &key, &payload);
        if (status == CN_EOF) {
            *done = true;
            return CN_OK;
        }
        CN_TRY(status);
        CN_TRY(an_degree_rows(ana, ctx, key, payload));
    }
    return CN_OK;
}

static cn_status an_merge_step(struct an_state *ana, struct exec_ctx *ctx)
{
    bool degree = ana->phase == AN_DEGREE;
    if (!ana->sorter_open) {
        ana->win = AN_WIN_NODES;
        ana->next_node = 0;
        ana->nodes_done = false;
        return degree ? an_sort_open(ana, ctx, 17, an_degree_combine) : an_sort_open(ana, ctx, 8, nullptr);
    }
    if (ana->sort == AN_SORT_IN) {
        bool finished = false;
        CN_TRY(an_window_step(ana, ctx, &finished));
        if (finished) ana->sort = AN_SORT_FINISH;
        return CN_OK;
    }
    bool ready = false, done = false;
    CN_TRY(an_sort_ready(ana, &ready));
    if (!ready) return CN_OK;
    if (!degree) {
        ana->phase = AN_TRIPLE_SEEK;
        return CN_OK;
    }
    CN_TRY(an_degree_emit(ana, ctx, &done));
    if (done) {
        an_sort_close(ana);
        ana->phase = AN_TRIPLE;
    }
    return CN_OK;
}

/* HIST_TRIPLE: the sampled relationships in target order get their target's labels; (source label, type, target
 * label) records go to a temp stream, which the sorter then counts. */

static cn_status an_triple_seek(struct an_state *ana, struct exec_ctx *ctx)
{
    if (!ana->stream_open) {
        CN_TRY(tmp_stream_create(&ctx->run, TMP_FORWARD, &ana->stream));
        ana->stream_open = true;
        ana->dst_known = false;
    }
    for (uint32_t i = 0; i < AN_TURN_RECORDS; i++) {
        cn_slice key, payload;
        cn_status status = sort_next(&ana->sorter, &key, &payload);
        if (status == CN_EOF) {
            an_sort_close(ana);
            CN_TRY(tmp_stream_seal(&ana->stream));
            ana->phase = AN_TRIPLE_ROLL;
            return CN_OK;
        }
        CN_TRY(status);
        if (key.len != 8 || payload.len != 16) return CN_ERR_CORRUPT_TEMP;
        uint64_t dst = an_be64(key.ptr);
        if (!ana->dst_known || dst != ana->dst) {
            ana->pool_n = 0;
            CN_TRY(an_labels(ana, ctx, dst, UINT64_MAX, &ana->dst_n));
            ana->dst = dst;
            ana->dst_known = true;
        }
        uint8_t rec[AN_TRIPLE_KEY];
        an_put_be64(rec, an_le64(payload.ptr));
        an_put_be64(rec + 8, an_le64(payload.ptr + 8));
        for (uint32_t j = 0; j < ana->dst_n; j++) {
            an_put_be64(rec + 16, ana->pool[j]);
            CN_TRY(tmp_stream_append(&ana->stream, (cn_slice){rec, sizeof rec}));
        }
    }
    return CN_OK;
}

static cn_status an_triple_emit(struct an_state *ana, struct exec_ctx *ctx, bool *done)
{
    *done = false;
    for (uint32_t i = 0; i < AN_TURN_RECORDS && an_room(ana) > 0; i++) {
        cn_slice key, payload;
        cn_status status = sort_next(&ana->sorter, &key, &payload);
        if (status == CN_EOF) {
            *done = true;
            return CN_OK;
        }
        CN_TRY(status);
        if (key.len != AN_TRIPLE_KEY || payload.len != 8) return CN_ERR_CORRUPT_TEMP;
        const uint64_t subject[3] = {an_be64(key.ptr), an_be64(key.ptr + 8), an_be64(key.ptr + 16)};
        uint64_t sampled = an_le64(payload.ptr), rels = 0, rows = sampled;
        CN_TRY(an_stat(ana, ctx, STAT_RELS, subject[1], 0, &rels));
        // Scaled by the type's sampling rate.
        if (rels > OPT_SAMPLE_ROWS)
            rows = (uint64_t)opt_min((double)sampled * (double)rels / (double)OPT_SAMPLE_ROWS + 0.5, 0x1p62);
        struct opt_hist_head head = {.sampled = sampled, .rows = rows > sampled ? rows : sampled};
        CN_TRY(an_put_head(ana, HIST_TRIPLE, subject, &head));
    }
    return CN_OK;
}

static cn_status an_triple_roll(struct an_state *ana, struct exec_ctx *ctx)
{
    if (!ana->sorter_open) {
        CN_TRY(tmp_reader_open(&ana->stream, &ana->reader));
        ana->reader_open = true;
        return an_sort_open(ana, ctx, AN_TRIPLE_KEY, an_count_combine);
    }
    if (ana->sort == AN_SORT_IN) {
        for (uint32_t i = 0; i < AN_TURN_RECORDS && !ana->spilling; i++) {
            struct an_rec *rec = an_stage(ana, AN_TRIPLE_KEY, 8);
            uint32_t n = 0;
            cn_status status = tmp_stream_read(&ana->reader, rec->key, AN_TRIPLE_KEY, &n);
            if (status == CN_EOF) {
                ana->stage_n--;
                tmp_reader_close(&ana->reader);
                ana->reader_open = false;
                tmp_stream_drop(&ana->stream);
                ana->stream_open = false;
                ana->sort = AN_SORT_FINISH;
                return CN_OK;
            }
            CN_TRY(status);
            if (n != AN_TRIPLE_KEY) return CN_ERR_CORRUPT_TEMP;
            an_put_le64(rec->payload, 1);
            CN_TRY(an_flush(ana));
        }
        return CN_OK;
    }
    bool ready = false, done = false;
    CN_TRY(an_sort_ready(ana, &ready));
    if (ready) CN_TRY(an_triple_emit(ana, ctx, &done));
    if (done) {
        an_sort_close(ana);
        ana->phase = AN_PRED;
        an_range_graph(ana, FMT_KS_POSG);
    }
    return CN_OK;
}

/* HIST_PRED_DISTINCT: per predicate of KS_POSG, a header and a sketch for its subjects and its objects. */

static cn_status an_pred_end(struct an_state *ana)
{
    for (uint8_t side = 0; side < 2; side++) {
        const uint64_t subject[3] = {ana->pred, side + 1u, 0};
        uint64_t distinct = an_hll_estimate(ana->hll[side]);
        struct opt_hist_head head = {.sampled = ana->pred_rows,
                                     .rows = ana->pred_rows,
                                     .distinct = distinct < ana->pred_rows ? distinct : ana->pred_rows};
        CN_TRY(an_put_head(ana, HIST_PRED_DISTINCT, subject, &head));
        uint8_t packed[AN_VALUE_MAX];
        an_hll_pack(ana->hll[side], packed);
        an_put_bytes(ana, HIST_PRED_DISTINCT, subject, OPT_HIST_SKETCH, packed, sizeof packed);
    }
    ana->pred_open = false;
    return CN_OK;
}

static cn_status an_pred_take(struct an_state *ana, struct exec_ctx *, const struct store_row *row, bool *stop)
{
    if (row->key.len != AN_EDGE_KEY) return CN_ERR_CORRUPT_PAGE;
    uint64_t pred = an_col(row->key, 0);
    if (ana->pred_open && pred != ana->pred) {
        if (an_room(ana) < AN_PRED_ROWS) {
            *stop = true;
            return CN_OK;
        }
        CN_TRY(an_pred_end(ana));
    }
    if (!ana->pred_open) {
        ana->pred_open = true;
        ana->pred = pred;
        ana->pred_rows = 0;
        memset(ana->hll, 0, sizeof ana->hll);
    }
    ana->pred_rows++;
    an_hll_add(ana->hll[0], an_hash_id(an_col(row->key, 2)));
    an_hll_add(ana->hll[1], an_hash_id(an_col(row->key, 1)));
    return CN_OK;
}

static cn_status an_pred_step(struct an_state *ana, struct exec_ctx *ctx)
{
    uint8_t why = 0;
    CN_TRY(an_scan(ana, ctx, FMT_KS_POSG, an_pred_take, &why));
    if (why != AN_SCAN_EOF || (ana->pred_open && an_room(ana) < AN_PRED_ROWS)) return CN_OK;
    if (ana->pred_open) CN_TRY(an_pred_end(ana));
    ana->phase = AN_DONE;
    return CN_OK;
}

/* The operator. Input rows pass through; the analysis runs once, after them, when there was one. */

static cn_status an_open(exec_op *oper, struct exec_ctx *ctx)
{
    struct an_op *self = an_op_of(oper);
    *self = (struct an_op){0};
    if (ctx->txn == nullptr) return CN_ERR_INTERNAL;
    struct plan_node *node = nullptr;
    CN_TRY(plan_node_pin(ctx->arena, oper->node, &node));
    plan_ref params = node->params;
    plan_node_unpin(ctx->arena, oper->node);
    if (params == 0) return CN_ERR_INTERNAL;
    // The statement's bound graph, in its procedure call record.
    void *pinned = nullptr;
    CN_TRY(plan_arena_pin(ctx->arena, params, &pinned));
    uint64_t graph = ((const struct plan_procedure_call *)pinned)->graph;
    plan_arena_unpin(ctx->arena, params);
    CN_TRY(exec_op_slab(oper, &self->slab));
    struct an_state *ana = self->slab.ptr;
    memset(ana, 0, sizeof *ana);
    ana->graph = graph;
    ana->commit = txn_snapshot(ctx->txn);
    ana->phase = AN_DELETE;
    an_range_graph(ana, FMT_KS_HIST);
    return CN_OK;
}

static cn_status an_pass(exec_op *oper, struct exec_batch *batch)
{
    struct an_op *self = an_op_of(oper);
    struct exec_ctx *ctx = exec_op_ctx(oper);
    struct exec_batch *out = exec_out(oper);
    uint32_t live = batch->has_sel ? batch->n_sel : batch->rows;
    const uint16_t *sel = batch->has_sel ? exec_batch_sel(batch) : nullptr;
    for (; self->pos < live; self->pos++) {
        uint32_t row = sel != nullptr ? sel[self->pos] : self->pos;
        CN_TRY(exec_row_begin_or_emit(oper, out));
        cn_status status = exec_copy_cells(ctx, batch, row, out, 0);
        if (status != CN_OK) return exec_row_fail(oper, out, status);
        CN_TRY(exec_row_end_or_emit(oper, out));
        self->rows_in++;
    }
    self->pos = 0;
    return CN_OK;
}

static cn_status an_finish(exec_op *oper)
{
    struct an_op *self = an_op_of(oper);
    struct exec_ctx *ctx = exec_op_ctx(oper);
    struct an_state *ana = self->slab.ptr;
    if (self->rows_in == 0) return CN_EOF;
    CN_TRY(an_drain(ana, ctx));
    if (ana->spilling) {
        bool done = false;
        CN_TRY(sort_spill_step(&ana->sorter, &done));
        ana->spilling = !done;
        return CN_OK;
    }
    if (ana->stage_n > 0) return an_flush(ana);
    switch (ana->phase) {
    case AN_DELETE: return an_delete_step(ana, ctx);
    case AN_PROP: return an_prop_step(ana, ctx);
    case AN_DEGREE:
    case AN_TRIPLE: return an_merge_step(ana, ctx);
    case AN_TRIPLE_SEEK: return an_triple_seek(ana, ctx);
    case AN_TRIPLE_ROLL: return an_triple_roll(ana, ctx);
    case AN_PRED: return an_pred_step(ana, ctx);
    default: return CN_EOF;
    }
}

/* State stays in the operator's slabs between turns; nothing is held that a park could give back early. */
static cn_status an_park(exec_op *)
{
    return CN_OK;
}

static cn_status an_shrink(exec_op *, uint32_t, uint32_t *freed)
{
    *freed = 0;
    return CN_OK;
}

static void an_close(exec_op *oper)
{
    struct an_op *self = an_op_of(oper);
    struct an_state *ana = self->slab.ptr;
    if (ana == nullptr) return;
    if (ana->iter_open) store_iter_close(&ana->iter);
    an_sort_close(ana);
    if (ana->reader_open) tmp_reader_close(&ana->reader);
    if (ana->stream_open) tmp_stream_drop(&ana->stream);
    exec_op_slab_put(oper, self->slab);
    self->slab = (mem_slab){0};
}

cn_status opt_register(void)
{
    static const exec_vtab vtab = {an_open, an_pass, an_finish, an_park, an_park, an_shrink, an_close};
    struct exec_op_decl decl = {.min_slabs = 6, .want_slabs = 6, .flags = EXEC_OP_WRITES};
    // The write no plan may cross: the statement is never read-only.
    decl.effects.inline_entries[0] = (struct plan_effect){.kind = PLAN_EFFECT_CATALOG, .id = 0};
    return exec_op_register(PLAN_OP_ANALYZE, &vtab, &decl);
}
