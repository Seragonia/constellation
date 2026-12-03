/* KS_HIST rows: one validator for the Analyze writer and the planner's reader, the fixed-key sample, and the
 * selectivity a property comparison gets from a histogram. */
#include "opt_internal.h"

#include <string.h>

static bool opt_hist_valid(const struct opt_hist_row *row)
{
    return row->rows_le <= INT64_MAX && row->distinct <= row->rows_le;
}

static void opt_put_u64(uint8_t *dst, uint64_t value)
{
    for (uint32_t i = 0; i < 8; i++) dst[i] = (uint8_t)(value >> (8 * i));
}

static uint64_t opt_get_u64(const uint8_t *src)
{
    uint64_t value = 0;
    for (uint32_t i = 0; i < 8; i++) value |= (uint64_t)src[i] << (8 * i);
    return value;
}

cn_status opt_hist_encode(const struct opt_hist_row *row, uint8_t out[OPT_HIST_ROW_BYTES])
{
    if (!opt_hist_valid(row)) return CN_ERR_CORRUPT_PAGE;
    memcpy(out, row->bound, OPT_KEY_PREFIX);
    opt_put_u64(out + OPT_KEY_PREFIX, row->rows_le);
    opt_put_u64(out + OPT_KEY_PREFIX + 8, row->distinct);
    return CN_OK;
}

cn_status opt_hist_decode(cn_slice bytes, struct opt_hist_row *out)
{
    if (bytes.len != OPT_HIST_ROW_BYTES) return CN_ERR_CORRUPT_PAGE;
    memcpy(out->bound, bytes.ptr, OPT_KEY_PREFIX);
    out->rows_le = opt_get_u64(bytes.ptr + OPT_KEY_PREFIX);
    out->distinct = opt_get_u64(bytes.ptr + OPT_KEY_PREFIX + 8);
    return opt_hist_valid(out) ? CN_OK : CN_ERR_CORRUPT_PAGE;
}

static bool opt_head_valid(const struct opt_hist_head *head)
{
    return head->rows <= INT64_MAX && head->sampled <= head->rows && head->distinct <= head->sampled &&
           head->nulls <= INT64_MAX;
}

cn_status opt_hist_head_encode(const struct opt_hist_head *head, uint8_t out[OPT_HIST_HEAD_BYTES])
{
    if (!opt_head_valid(head)) return CN_ERR_CORRUPT_PAGE;
    const uint64_t fields[5] = {head->sampled, head->rows, head->nulls, head->distinct, head->commit};
    for (uint32_t i = 0; i < 5; i++) opt_put_u64(out + (size_t)8 * i, fields[i]);
    memcpy(out + 40, head->min, OPT_KEY_PREFIX);
    memcpy(out + 80, head->max, OPT_KEY_PREFIX);
    return CN_OK;
}

cn_status opt_hist_head_decode(cn_slice bytes, struct opt_hist_head *out)
{
    if (bytes.len != OPT_HIST_HEAD_BYTES) return CN_ERR_CORRUPT_PAGE;
    out->sampled = opt_get_u64(bytes.ptr);
    out->rows = opt_get_u64(bytes.ptr + 8);
    out->nulls = opt_get_u64(bytes.ptr + 16);
    out->distinct = opt_get_u64(bytes.ptr + 24);
    out->commit = opt_get_u64(bytes.ptr + 32);
    memcpy(out->min, bytes.ptr + 40, OPT_KEY_PREFIX);
    memcpy(out->max, bytes.ptr + 80, OPT_KEY_PREFIX);
    return opt_head_valid(out) ? CN_OK : CN_ERR_CORRUPT_PAGE;
}

void opt_hist_key(uint64_t graph, uint8_t stat, const uint64_t subject[3], uint32_t bucket,
                  uint8_t out[OPT_HIST_KEY_BYTES])
{
    uint32_t pos = 0;
    out[pos++] = (uint8_t)(FMT_KS_HIST >> 8);
    out[pos++] = (uint8_t)FMT_KS_HIST;
    for (uint32_t i = 0; i < 8; i++) out[pos++] = (uint8_t)(graph >> (56 - 8 * i));
    out[pos++] = stat;
    for (uint32_t part = 0; part < 3; part++)
        for (uint32_t i = 0; i < 8; i++) out[pos++] = (uint8_t)(subject[part] >> (56 - 8 * i));
    for (uint32_t i = 0; i < 4; i++) out[pos++] = (uint8_t)(bucket >> (24 - 8 * i));
}

uint8_t opt_type_class(uint8_t tag)
{
    return tag == FMT_TAG_INTEGER || tag == FMT_TAG_FLOAT || tag == FMT_TAG_DECIMAL ? FMT_TAG_FLOAT : tag;
}

/* The library's fixed sampling key: the same snapshot samples the same rows after any reopen and at any N. */
static const uint8_t opt_sample_key[16] = {0x63, 0x6f, 0x6e, 0x73, 0x74, 0x65, 0x6c, 0x6c,
                                           0x61, 0x74, 0x69, 0x6f, 0x6e, 0x2d, 0x31, 0x34};

uint64_t opt_sample_hash(cn_slice key)
{
    base_siphash hash;
    base_siphash_init(&hash, opt_sample_key, 1, 3, false);
    base_siphash_update(&hash, key.ptr, key.len);
    return base_siphash_final(&hash, nullptr);
}

bool opt_sample_keeps(uint64_t hash, uint64_t count)
{
    if (count <= OPT_SAMPLE_ROWS) return true;
    // hash < floor(2^64 * SAMPLE / count) is (hash + 1) * count <= 2^64 * SAMPLE; multiplying avoids the 128-bit
    // division the Windows runtime lacks.
    unsigned __int128 lhs = ((unsigned __int128)hash + 1) * count;
    return lhs <= ((unsigned __int128)OPT_SAMPLE_ROWS << 64);
}

/* A literal's 40-byte key prefix in the statistic's mode, zero padded. */
struct opt_prefix_sink {
    struct val_sink sink;
    uint8_t bytes[OPT_KEY_PREFIX];
    uint32_t len;
};

static cn_status opt_prefix_write(struct val_sink *sink, const uint8_t *bytes, uint32_t n)
{
    struct opt_prefix_sink *prefix = (struct opt_prefix_sink *)sink;
    uint32_t room = OPT_KEY_PREFIX - prefix->len, take = n < room ? n : room;
    memcpy(prefix->bytes + prefix->len, bytes, take);
    prefix->len += take;
    return CN_OK;
}

/* Reads the literal's prefix and type class; false for a value the key does not order or a large one, which then
 * keeps the defaults. */
static cn_status opt_literal_prefix(struct opt_state *state, plan_ref literal, struct opt_prefix_sink *prefix,
                                    uint8_t *type_class, bool *usable)
{
    struct plan_expr expr;
    *usable = false;
    CN_TRY(opt_read(state->arena, literal, &expr, sizeof expr));
    if (expr.aux == 0 || expr.aux > FMT_INLINE_VALUE_MAX) return CN_OK;
    void *bytes = nullptr;
    CN_TRY(plan_arena_pin(state->arena, expr.arg, &bytes));
    base_cursor input = {bytes, (const uint8_t *)bytes + expr.aux};
    val_ref value;
    cn_status status = CN_OK;
    if (val_decode(&input, &value) && value.tag != FMT_TAG_NULL && value.tag != FMT_TAG_LOB_REF) {
        *prefix = (struct opt_prefix_sink){.sink.write = opt_prefix_write};
        status = val_key(&value, VAL_CMP_CYPHER, nullptr, &prefix->sink);
        *type_class = opt_type_class(value.tag);
        *usable = status == CN_OK;
        // A type the mode does not order keeps the defaults; any other failure is the compile's.
        if (status == CN_ERR_TYPE || status == CN_ERR_UNSUPPORTED) status = CN_OK;
    }
    plan_arena_unpin(state->arena, expr.arg);
    return status;
}

struct opt_hist_scan {
    struct store_iter iter;
    struct opt_hist_head head;
    bool have_head, matched_mcv, located;
    uint64_t prev_le, mcv_count, bucket_rows, bucket_distinct, le_at;
};

static cn_status opt_hist_row_value(const struct store_row *row, cn_slice *out)
{
    base_cursor input = {row->value.ptr, row->value.ptr + row->value.len};
    val_ref value;
    if (row->value_is_lob || !val_decode(&input, &value) || value.tag != FMT_TAG_BYTES) return CN_ERR_CORRUPT_PAGE;
    *out = value.u.s;
    return CN_OK;
}

static cn_status opt_hist_take(struct opt_hist_scan *scan, const struct store_row *row, const uint8_t *prefix)
{
    if (row->key.len != OPT_HIST_KEY_BYTES) return CN_ERR_CORRUPT_PAGE;
    const uint8_t *tail = row->key.ptr + OPT_HIST_KEY_BYTES - 4;
    uint32_t bucket = (uint32_t)tail[0] << 24 | (uint32_t)tail[1] << 16 | (uint32_t)tail[2] << 8 | tail[3];
    cn_slice bytes = {0};
    CN_TRY(opt_hist_row_value(row, &bytes));
    if (bucket == 0) {
        CN_TRY(opt_hist_head_decode(bytes, &scan->head));
        scan->have_head = true;
        return CN_OK;
    }
    if (bucket >= OPT_HIST_SKETCH) return CN_OK;
    struct opt_hist_row item;
    CN_TRY(opt_hist_decode(bytes, &item));
    if (bucket >= OPT_HIST_MCV_FIRST) {
        if (memcmp(item.bound, prefix, OPT_KEY_PREFIX) == 0) {
            scan->matched_mcv = true;
            scan->mcv_count = item.rows_le;
        }
        return CN_OK;
    }
    if (item.rows_le < scan->prev_le) return CN_ERR_CORRUPT_PAGE;
    if (!scan->located && memcmp(item.bound, prefix, OPT_KEY_PREFIX) >= 0) {
        scan->located = true;
        scan->bucket_rows = item.rows_le - scan->prev_le;
        scan->bucket_distinct = item.distinct;
        scan->le_at = item.rows_le;
    }
    scan->prev_le = item.rows_le;
    return CN_OK;
}

static double opt_hist_fraction(const struct opt_hist_scan *scan, uint8_t oper)
{
    double sampled = opt_max((double)scan->head.sampled, 1);
    if (oper == PLAN_CMP_EQ) {
        if (scan->matched_mcv) return (double)scan->mcv_count / sampled;
        if (!scan->located) return 0;
        return (double)scan->bucket_rows / opt_max((double)scan->bucket_distinct, 1) / sampled;
    }
    double below = scan->located ? (double)scan->le_at / sampled : (double)scan->prev_le / sampled;
    below = opt_min(below, 1);
    return oper == PLAN_CMP_LT || oper == PLAN_CMP_LE ? below : 1 - below;
}

double opt_lookup_pages(double keys, double leaves, double cluster)
{
    double touched = opt_min(keys, leaves);
    return opt_add(touched, opt_mul(1 - cluster, keys - touched));
}

cn_status opt_cluster(struct opt_state *state, uint16_t keyspace, uint64_t key, double *out)
{
    *out = 1;
    if (state->run == nullptr) return CN_OK;
    plan_arena_unpin_all(state->arena);
    mem_slab slab = {0};
    CN_TRY(mem_slab_get(state->run->runtime, state->run->account, &slab));
    static_assert(sizeof(struct store_iter) <= MEM_SLAB_BYTES);
    struct store_iter *iter = slab.ptr;
    memset(iter, 0, sizeof *iter);
    const uint64_t subject[3] = {keyspace, key, 0};
    uint8_t low[OPT_HIST_KEY_BYTES], high[OPT_HIST_KEY_BYTES];
    opt_hist_key(state->graph, HIST_CLUSTER, subject, 0, low);
    opt_hist_key(state->graph, HIST_CLUSTER, subject, 1, high);
    cn_status status = store_iter_open(iter, state->txn, state->run, FMT_KS_HIST, state->graph, 0,
                                       (cn_slice){low, sizeof low}, (cn_slice){high, sizeof high}, nullptr);
    while (status == CN_OK) {
        const struct store_rows *rows = nullptr;
        status = store_iter_next_rows(iter, &rows);
        for (uint32_t i = 0; status == CN_OK && i < rows->n; i++) {
            cn_slice bytes = {0};
            status = opt_hist_row_value(&rows->row[i], &bytes);
            if (status != CN_OK) break;
            uint64_t pairs = bytes.len == 16 ? opt_get_u64(bytes.ptr) : 0;
            uint64_t shared = bytes.len == 16 ? opt_get_u64(bytes.ptr + 8) : 1;
            if (pairs == 0 || shared > pairs) {
                status = CN_ERR_CORRUPT_PAGE;
                break;
            }
            *out = (double)shared / (double)pairs;
        }
    }
    store_iter_close(iter);
    if (status == CN_EOF) status = CN_OK;
    mem_slab_put(state->run->runtime, state->run->account, slab);
    return status;
}

cn_status opt_hist_selectivity(struct opt_state *state, uint64_t key, uint8_t element, uint8_t oper, plan_ref literal,
                               bool *found, double *out)
{
    *found = false;
    struct opt_prefix_sink prefix;
    uint8_t type_class = 0;
    bool usable = false;
    CN_TRY(opt_literal_prefix(state, literal, &prefix, &type_class, &usable));
    if (!usable || state->run == nullptr) return CN_OK;
    // No arena page stays pinned while the iterator holds its leaf: store and buf keep the frames.
    plan_arena_unpin_all(state->arena);
    mem_slab slab = {0};
    CN_TRY(mem_slab_get(state->run->runtime, state->run->account, &slab));
    static_assert(sizeof(struct opt_hist_scan) <= MEM_SLAB_BYTES);
    struct opt_hist_scan *scan = slab.ptr;
    memset(scan, 0, sizeof *scan);
    const uint64_t subject[3] = {key, type_class, element};
    uint8_t low[OPT_HIST_KEY_BYTES], high[OPT_HIST_KEY_BYTES];
    opt_hist_key(state->graph, HIST_PROP, subject, 0, low);
    opt_hist_key(state->graph, HIST_PROP, subject, OPT_HIST_SKETCH, high);
    cn_status status = store_iter_open(&scan->iter, state->txn, state->run, FMT_KS_HIST, state->graph, 0,
                                       (cn_slice){low, sizeof low}, (cn_slice){high, sizeof high}, nullptr);
    while (status == CN_OK) {
        const struct store_rows *rows = nullptr;
        status = store_iter_next_rows(&scan->iter, &rows);
        for (uint32_t i = 0; status == CN_OK && i < rows->n; i++)
            status = opt_hist_take(scan, &rows->row[i], prefix.bytes);
    }
    store_iter_close(&scan->iter);
    if (status == CN_EOF) status = CN_OK;
    if (status == CN_OK && scan->have_head && scan->head.sampled > 0) {
        double all = (double)(element == PLAN_ELEMENT_RELATIONSHIP ? state->rels_all : state->nodes_all);
        double with = opt_min((double)scan->head.rows / opt_max(all, 1), 1);
        *out = opt_mul(opt_hist_fraction(scan, oper), with);
        *found = true;
    }
    mem_slab_put(state->run->runtime, state->run->account, slab);
    return status;
}
