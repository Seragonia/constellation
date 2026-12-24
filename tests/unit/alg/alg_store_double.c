/* The store calls that alg makes, over an in-memory graph. */
#include "alg_test.h"

#include <stdlib.h>

enum : uint32_t { DG_KEY_MAX = 42, DG_WEIGHT_MAX = 64 };

struct dg_rel {
    uint64_t src, type, dst, rel_id;
    uint32_t wlen;
    uint8_t weight[DG_WEIGHT_MAX];
};

struct dg_key {
    uint8_t bytes[DG_KEY_MAX];
    uint8_t len;
    uint8_t value[16];
    uint8_t value_len;
};

struct dg_space {
    struct dg_key *keys;
    uint64_t n;
};

static struct {
    uint64_t *node_ids, *node_labels;
    uint64_t n_nodes, cap_nodes;
    struct dg_rel *rels;
    uint64_t n_rels, cap_rels;
    struct dg_space node, out, in, label;
    uint32_t open_iters;
} dgraph;

struct dg_iter {
    struct mem_runtime *runtime;
    uint16_t account;
    mem_slab slab;
    const struct dg_space *space;
    uint64_t at, end;
    struct store_rows rows;
};
static_assert(sizeof(struct dg_iter) <= sizeof(struct store_iter));

static void *grow(void *ptr, uint64_t *cap, uint64_t need, size_t elem)
{
    if (need <= *cap) return ptr;
    *cap = need * 2 + 16;
    void *next = realloc(ptr, *cap * elem);
    CN_ASSERT(next != nullptr);
    return next;
}

void dg_reset(void)
{
    free(dgraph.node.keys);
    free(dgraph.out.keys);
    free(dgraph.in.keys);
    free(dgraph.label.keys);
    dgraph.node = dgraph.out = dgraph.in = dgraph.label = (struct dg_space){0};
    dgraph.n_nodes = dgraph.n_rels = 0;
}

void dg_node(uint64_t id, uint64_t labels)
{
    uint64_t cap = dgraph.cap_nodes;
    dgraph.node_ids = grow(dgraph.node_ids, &dgraph.cap_nodes, dgraph.n_nodes + 1, 8);
    dgraph.node_labels = grow(dgraph.node_labels, &cap, dgraph.n_nodes + 1, 8);
    dgraph.node_ids[dgraph.n_nodes] = id;
    dgraph.node_labels[dgraph.n_nodes++] = labels;
}

void dg_rel_enc(uint64_t src, uint64_t type, uint64_t dst, uint64_t rel_id, const uint8_t *weight, uint32_t len)
{
    CN_ASSERT(len <= DG_WEIGHT_MAX);
    dgraph.rels = grow(dgraph.rels, &dgraph.cap_rels, dgraph.n_rels + 1, sizeof(struct dg_rel));
    struct dg_rel *rel = &dgraph.rels[dgraph.n_rels++];
    *rel = (struct dg_rel){.src = src, .type = type, .dst = dst, .rel_id = rel_id, .wlen = weight ? len : 0};
    if (weight != nullptr) memcpy(rel->weight, weight, len);
    if (weight == nullptr) rel->wlen = UINT32_MAX;
}

void dg_rel(uint64_t src, uint64_t type, uint64_t dst, uint64_t rel_id)
{
    dg_rel_enc(src, type, dst, rel_id, nullptr, 0);
}

static void rel_value(uint64_t src, uint64_t type, uint64_t dst, uint64_t rel_id, const val_ref *val)
{
    uint8_t enc[DG_WEIGHT_MAX];
    struct alg_test_buf buf = {{alg_test_buf_write}, enc, 0, sizeof enc};
    CN_ASSERT(val_encode(val, &buf.base) == CN_OK);
    dg_rel_enc(src, type, dst, rel_id, enc, buf.len);
}

void dg_rel_w(uint64_t src, uint64_t type, uint64_t dst, uint64_t rel_id, double weight)
{
    const val_ref val = alg_test_float(weight);
    rel_value(src, type, dst, rel_id, &val);
}

void dg_rel_i(uint64_t src, uint64_t type, uint64_t dst, uint64_t rel_id, int64_t weight)
{
    const val_ref val = alg_test_int(weight);
    rel_value(src, type, dst, rel_id, &val);
}

void dg_rel_dec(uint64_t src, uint64_t type, uint64_t dst, uint64_t rel_id, const char *weight)
{
    uint8_t enc[DG_WEIGHT_MAX];
    struct alg_test_buf buf = {{alg_test_buf_write}, enc, 0, sizeof enc};
    const cn_slice text = {(const uint8_t *)weight, strlen(weight)};
    const struct base_src src_text = base_src_slice(&text);
    CN_ASSERT(val_dec_parse(&src_text, &buf.base) == CN_OK);
    dg_rel_enc(src, type, dst, rel_id, enc, buf.len);
}

static void key_init(struct dg_key *key, uint16_t keyspace, const uint64_t *cols, uint32_t n)
{
    *key = (struct dg_key){.len = (uint8_t)(10 + 8 * n)};
    key->bytes[0] = (uint8_t)(keyspace >> 8);
    key->bytes[1] = (uint8_t)keyspace;
    base_put_be64(key->bytes + 2, ALG_TEST_GRAPH);
    for (uint32_t col = 0; col < n; col++) base_put_be64(key->bytes + 10 + 8 * (size_t)col, cols[col]);
}

static int key_cmp(const uint8_t *lhs, uint32_t alen, const uint8_t *rhs, uint32_t blen)
{
    int cmp = memcmp(lhs, rhs, alen < blen ? alen : blen);
    if (cmp != 0) return cmp;
    return alen < blen ? -1 : alen > blen;
}

static int key_qsort(const void *first, const void *second)
{
    const struct dg_key *lhs = first, *rhs = second;
    return key_cmp(lhs->bytes, lhs->len, rhs->bytes, rhs->len);
}

static void space_sort(struct dg_space *space)
{
    qsort(space->keys, space->n, sizeof space->keys[0], key_qsort);
}

void dg_finish(void)
{
    dgraph.node.keys = calloc(dgraph.n_nodes + 1, sizeof(struct dg_key));
    dgraph.out.keys = calloc(dgraph.n_rels + 1, sizeof(struct dg_key));
    dgraph.in.keys = calloc(dgraph.n_rels + 1, sizeof(struct dg_key));
    uint64_t n_label_keys = 0;
    for (uint64_t i = 0; i < dgraph.n_nodes; i++) n_label_keys += (uint64_t)__builtin_popcountll(dgraph.node_labels[i]);
    dgraph.label.keys = calloc(n_label_keys + 1, sizeof(struct dg_key));
    for (uint64_t i = 0; i < dgraph.n_nodes; i++) {
        struct dg_key *key = &dgraph.node.keys[dgraph.node.n++];
        key_init(key, FMT_KS_NODE, &dgraph.node_ids[i], 1);
        key->value_len = 16;
        memcpy(key->value, &dgraph.node_labels[i], 8);
        for (uint64_t label = 0; label < 64; label++) {
            if ((dgraph.node_labels[i] >> label & 1) == 0) continue;
            const uint64_t cols[2] = {label, dgraph.node_ids[i]};
            key_init(&dgraph.label.keys[dgraph.label.n++], FMT_KS_LABEL, cols, 2);
        }
    }
    for (uint64_t i = 0; i < dgraph.n_rels; i++) {
        const struct dg_rel *rel = &dgraph.rels[i];
        const uint64_t out[4] = {rel->src, rel->type, rel->dst, rel->rel_id};
        const uint64_t in_cols[4] = {rel->dst, rel->type, rel->src, rel->rel_id};
        struct dg_key *key = &dgraph.out.keys[dgraph.out.n++];
        key_init(key, FMT_KS_OUT, out, 4);
        uint64_t prop_set = rel->wlen != UINT32_MAX ? 1 : 0;
        memcpy(key->value, &prop_set, 8);
        key->value_len = 8;
        key_init(&dgraph.in.keys[dgraph.in.n++], FMT_KS_IN, in_cols, 4);
    }
    space_sort(&dgraph.node);
    space_sort(&dgraph.out);
    space_sort(&dgraph.in);
    space_sort(&dgraph.label);
}

uint32_t dg_open_iters(void)
{
    return dgraph.open_iters;
}

static uint64_t lower_bound(const struct dg_space *space, cn_slice key)
{
    uint64_t low = 0, high = space->n;
    while (low < high) {
        uint64_t mid = low + (high - low) / 2;
        if (key_cmp(space->keys[mid].bytes, space->keys[mid].len, key.ptr, (uint32_t)key.len) < 0)
            low = mid + 1;
        else
            high = mid;
    }
    return low;
}

cn_status store_iter_open(struct store_iter *iter, struct txn *, const struct run_ctx *ctx, uint16_t keyspace,
                          uint64_t graph, uint64_t index, cn_slice low, cn_slice high, const struct bt_pred *)
{
    CN_ASSERT(graph == ALG_TEST_GRAPH && index == 0);
    struct dg_iter *fake = (struct dg_iter *)iter->opaque;
    memset(fake, 0, sizeof *fake);
    fake->runtime = ctx->runtime;
    fake->account = ctx->account;
    switch (keyspace) {
    case FMT_KS_NODE: fake->space = &dgraph.node; break;
    case FMT_KS_OUT: fake->space = &dgraph.out; break;
    case FMT_KS_IN: fake->space = &dgraph.in; break;
    case FMT_KS_LABEL: fake->space = &dgraph.label; break;
    default: return CN_ERR_INTERNAL;
    }
    CN_TRY(mem_slab_get(ctx->runtime, ctx->account, &fake->slab));
    dgraph.open_iters++;
    fake->at = lower_bound(fake->space, low);
    fake->end = high.len == 0 ? fake->space->n : lower_bound(fake->space, high);
    return CN_OK;
}

cn_status store_iter_range(struct store_iter *iter, cn_slice low, cn_slice high)
{
    struct dg_iter *fake = (struct dg_iter *)iter->opaque;
    if (fake->space == nullptr) return CN_ERR_ARGUMENT;
    fake->at = lower_bound(fake->space, low);
    fake->end = high.len == 0 ? fake->space->n : lower_bound(fake->space, high);
    return CN_OK;
}

cn_status store_iter_node_end(struct store_iter *, cn_slice, uint64_t *)
{
    return CN_ERR_ARGUMENT; /* no packed keyspace here */
}

/* Blocks of 1 to FMT_BLOCK_ROWS_MAX rows, by the place they start at. */
cn_status store_iter_next_column(struct store_iter *iter, struct fmt_block *out, struct fmt_numbers *)
{
    struct dg_iter *fake = (struct dg_iter *)iter->opaque;
    if (fake->at >= fake->end) return CN_EOF;
    const struct dg_key *key = &fake->space->keys[fake->at];
    const uint32_t cols = (key->len - 10u) / 8;
    out->keyspace = (uint16_t)(key->bytes[0] << 8 | key->bytes[1]);
    out->key_cols = (uint8_t)cols;
    out->arity = (uint8_t)(cols + key->value_len / 8u);
    out->has_value = false;
    out->n_rows = 0;
    for (uint64_t left = 1 + fake->at % FMT_BLOCK_ROWS_MAX; left > 0 && fake->at < fake->end; left--) {
        key = &fake->space->keys[fake->at++];
        for (uint32_t col = 0; col < out->arity; col++) {
            uint64_t *cell = &out->columns[col][out->n_rows];
            if (col < cols)
                *cell = base_be64(key->bytes + 10 + 8 * (size_t)col);
            else
                memcpy(cell, key->value + 8 * (size_t)(col - cols), 8);
        }
        out->n_rows++;
    }
    return CN_OK;
}

cn_status store_iter_next_rows(struct store_iter *iter, const struct store_rows **out)
{
    struct dg_iter *fake = (struct dg_iter *)iter->opaque;
    if (fake->at >= fake->end) return CN_EOF;
    fake->rows.n = 0;
    while (fake->at < fake->end && fake->rows.n < STORE_ROWS_MAX) {
        const struct dg_key *key = &fake->space->keys[fake->at++];
        fake->rows.row[fake->rows.n++] =
            (struct store_row){.key = {key->bytes, key->len}, .value = {key->value, key->value_len}};
    }
    *out = &fake->rows;
    return CN_OK;
}

void store_iter_close(struct store_iter *iter)
{
    struct dg_iter *fake = (struct dg_iter *)iter->opaque;
    if (fake->slab.ptr != nullptr) {
        mem_slab_put(fake->runtime, fake->account, fake->slab);
        dgraph.open_iters--;
    }
    memset(fake, 0, sizeof *fake);
}

cn_status store_element_props(struct txn *, const struct store_owner *owner,
                              cn_status (*prop)(void *ctx, uint64_t prop, cn_slice value_enc, bool is_lob), void *ctx)
{
    CN_ASSERT(owner->kind == FMT_TAG_RELATIONSHIP);
    for (uint64_t i = 0; i < dgraph.n_rels; i++) {
        const struct dg_rel *rel = &dgraph.rels[i];
        if (rel->rel_id != owner->rel_id || rel->src != owner->node || rel->dst != owner->dst) continue;
        if (rel->wlen == UINT32_MAX) return CN_OK;
        return prop(ctx, ALG_TEST_WEIGHT, (cn_slice){rel->weight, rel->wlen}, false);
    }
    return CN_ERR_ENTITY_NOT_FOUND;
}

cn_status store_row_lob(const struct txn *, cn_slice value, lob_loc *out)
{
    base_cursor cur = {value.ptr, value.ptr + value.len};
    *out = (lob_loc){0};
    return fmt_lob_decode(&cur, &out->lob) && cur.p == cur.end ? CN_OK : CN_ERR_CORRUPT_PAGE;
}

cn_status store_stat_read(struct txn *, uint64_t graph, uint8_t stat, const uint64_t subject[3], int64_t *value)
{
    (void)subject;
    CN_ASSERT(graph == ALG_TEST_GRAPH);
    *value = stat == STAT_NODES ? (int64_t)dgraph.n_nodes : stat == STAT_RELS ? (int64_t)dgraph.n_rels : 0;
    return CN_OK;
}

struct sd_one_prop {
    uint64_t prop;
    uint8_t *val;
    uint32_t *len;
    bool *is_lob, *found;
};

static cn_status sd_one_prop_take(void *ctx, uint64_t prop, cn_slice value_enc, bool is_lob)
{
    const struct sd_one_prop *one = ctx;
    if (prop != one->prop) return CN_OK;
    memcpy(one->val, value_enc.ptr, value_enc.len);
    *one->len = (uint32_t)value_enc.len;
    *one->is_lob = is_lob;
    *one->found = true;
    return CN_OK;
}

cn_status store_element_prop(struct txn *txn, const struct store_owner *owner, uint64_t prop, uint8_t *val,
                             uint32_t *len, bool *is_lob, bool *found)
{
    struct sd_one_prop one = {prop, val, len, is_lob, found};
    *found = false;
    return store_element_props(txn, owner, sd_one_prop_take, &one);
}

/* The checks have no double, because the algorithm tests never call algo.check. */
cn_status store_check_graph(struct txn *, const struct run_ctx *, uint64_t, uint32_t, struct store_check *,
                            struct store_iter *, store_check_sink_fn *, void *, bool *)
{
    return CN_ERR_UNSUPPORTED;
}

cn_status store_check_pages(struct txn *, const struct run_ctx *, uint32_t, struct store_check_pages *,
                            store_check_sink_fn *, void *, bool *)
{
    return CN_ERR_UNSUPPORTED;
}

cn_status store_check_next_graph(struct txn *, uint64_t, uint64_t *, bool *)
{
    return CN_ERR_UNSUPPORTED;
}
