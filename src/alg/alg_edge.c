#include "alg_internal.h"

#include <stddef.h>

/* Scans. A logical key consists of the keyspace, the graph and the key columns, each big-endian. */

void alg_scan_init(struct alg_core *core, struct alg_scan *scan, uint16_t keyspace, const uint64_t *ids, uint32_t n)
{
    CN_ASSERT(n <= 4);
    alg_scan_suspend(core, scan);
    *scan = (struct alg_scan){.keyspace = keyspace,
                              .key_cols = keyspace == FMT_KS_NODE    ? 1
                                          : keyspace == FMT_KS_LABEL ? 2
                                                                     : 4};
    scan->lo[0] = (uint8_t)(keyspace >> 8);
    scan->lo[1] = (uint8_t)keyspace;
    base_put_be64(scan->lo + 2, core->args.graph);
    for (uint32_t i = 0; i < n; i++) base_put_be64(scan->lo + 10 + 8 * (size_t)i, ids[i]);
    scan->lo_len = (uint8_t)(10 + 8 * n);
    if (n == 0) return;
    // hi: prefix + one over its id columns, or the end of the keyspace when all are ones.
    memcpy(scan->hi, scan->lo, scan->lo_len);
    for (int32_t i = scan->lo_len - 1; i >= 10; i--) {
        if (++scan->hi[i] != 0) {
            scan->hi_len = scan->lo_len;
            return;
        }
    }
}

/* Moves lo past the block's last row taken, before the block goes. */
static void scan_keep(const struct alg_core *core, struct alg_scan *scan)
{
    if (scan->at == 0) return;
    for (uint32_t col = 0; col < scan->key_cols; col++)
        base_put_be64(scan->lo + 10 + 8 * (size_t)col, core->rows->columns[col][scan->at - 1]);
    scan->lo_len = (uint8_t)(10 + 8 * scan->key_cols);
    scan->lo[scan->lo_len++] = 0;
    scan->at = scan->n = 0;
}

cn_status alg_scan_next(struct alg_core *core, struct alg_scan *scan, uint32_t *row)
{
    if (scan->eof) return CN_EOF;
    if (!scan->open) {
        alg_scans_suspend(core);
        CN_TRY(store_iter_open(core->home, core->view, core->ctx, scan->keyspace, core->args.graph, 0,
                               (cn_slice){scan->lo, scan->lo_len}, (cn_slice){scan->hi, scan->hi_len}, nullptr));
        scan->open = true;
        core->scanning = scan;
    }
    if (scan->at == scan->n) {
        scan_keep(core, scan);
        cn_status status = store_iter_next_block(core->home, core->rows);
        if (status == CN_EOF) {
            scan->eof = true;
            alg_scan_suspend(core, scan);
            return CN_EOF;
        }
        CN_TRY(status);
        if (core->rows->key_cols != scan->key_cols || core->rows->n_rows == 0 ||
            core->rows->n_rows > FMT_BLOCK_ROWS_MAX)
            return CN_ERR_CORRUPT_PAGE;
        scan->n = core->rows->n_rows;
    }
    *row = scan->at++;
    return CN_OK;
}

void alg_scan_suspend(struct alg_core *core, struct alg_scan *scan)
{
    if (!scan->open) return;
    scan_keep(core, scan);
    store_iter_close(core->home);
    core->scanning = nullptr;
    scan->open = false;
    scan->at = scan->n = 0;
}

void alg_scans_suspend(struct alg_core *core)
{
    if (core->scanning != nullptr) alg_scan_suspend(core, core->scanning);
}

/* Edge iterators. */

enum : uint8_t { IT_RAW_NODE = 1, IT_RAW_ALL, IT_ADJ_NODE, IT_ADJ_ALL };

struct edge_it {
    struct alg_core *core;
    struct alg_scan scan;
    uint64_t rank, node, at, end;
    uint64_t near_id, near_rank; /* a scan's last node; rank UINT64_MAX outside the view */
    uint64_t last[4];            /* a scan's last relationship: src id, type, dst id, rel_id */
    uint8_t dir, half, mode;
    bool open;
    /* The entries read of adjacency buf_half from place first on, n of them: they outlive a close, so a pass over the
     * nodes in rank order reads a paged adjacency in whole runs. */
    uint64_t first;
    uint32_t n;
    uint8_t buf_half;
    union {
        struct {
            uint64_t far[ALG_EDGE_RUN];
            double wgt[ALG_EDGE_RUN];
        };
        uint8_t wbuf[FMT_INLINE_VALUE_MAX + 1]; /* a scan's weight */
    };
};
static_assert(sizeof(struct edge_it) <= ALG_EDGE_ITER_BYTES);

static struct edge_it *it_of(struct alg_edge_iter *iter)
{
    return (struct edge_it *)iter->state;
}

static void half_init(struct edge_it *edges)
{
    alg_scan_init(edges->core, &edges->scan, edges->half == 0 ? FMT_KS_OUT : FMT_KS_IN, &edges->node, 1);
}

static uint8_t half_first(uint8_t dir)
{
    return (dir & ALG_DIR_OUT) != 0 ? 0 : 1;
}

cn_status alg_adj_range(struct alg_core *core, uint8_t half, uint64_t rank, uint64_t *low, uint64_t *high)
{
    CN_TRY(alg_read(core, &core->adj[half].off, rank, low));
    return alg_read(core, &core->adj[half].off, rank + 1, high);
}

cn_status alg_adj_far(struct alg_core *core, uint8_t half, uint64_t idx, uint64_t *out)
{
    *out = 0; /* an entry of 4 bytes fills the low half */
    return alg_read(core, &core->adj[half].far, idx, out);
}

cn_status alg_edges_open(struct alg_run *run, struct alg_edge_iter *iter, uint64_t rank, uint8_t dir)
{
    struct alg_core *core = alg_core_of(run);
    struct edge_it *edges = it_of(iter);
    CN_ASSERT(dir >= ALG_DIR_OUT && dir <= ALG_DIR_BOTH);
    if (!edges->open) core->iters_open++;
    memset(edges, 0, offsetof(struct edge_it, first));
    edges->core = core;
    edges->rank = rank;
    edges->dir = (core->desc->flags & ALG_SIMPLE_VIEW) != 0 && core->adj_ready ? ALG_DIR_OUT : dir;
    edges->half = half_first(edges->dir);
    edges->near_id = UINT64_MAX;
    edges->open = true;
    if (core->adj_ready) {
        edges->mode = rank == UINT64_MAX ? IT_ADJ_ALL : IT_ADJ_NODE;
        if (edges->mode == IT_ADJ_ALL) edges->rank = 0;
        return alg_adj_range(core, edges->half, edges->rank, &edges->at, &edges->end);
    }
    edges->n = 0;
    if (rank == UINT64_MAX) {
        edges->mode = IT_RAW_ALL;
        alg_scan_init(core, &edges->scan, edges->half == 0 ? FMT_KS_OUT : FMT_KS_IN, nullptr, 0);
        return CN_OK;
    }
    edges->mode = IT_RAW_NODE;
    CN_TRY(alg_core_id(core, rank, &edges->node));
    half_init(edges);
    return CN_OK;
}

void alg_edges_close(struct alg_edge_iter *iter)
{
    struct edge_it *edges = it_of(iter);
    if (edges->open) {
        alg_scan_suspend(edges->core, &edges->scan);
        edges->core->iters_open--;
    }
    memset(edges, 0, offsetof(struct edge_it, first));
}

static cn_status type_wanted(struct alg_core *core, uint64_t type, bool *wanted)
{
    *wanted = core->all_types;
    for (uint64_t i = 0; !*wanted && i < core->n_types; i++) {
        uint64_t id;
        CN_TRY(alg_id_at(&core->types, i, &id));
        *wanted = id == type;
    }
    return CN_OK;
}

static cn_status edge_weight(struct edge_it *edges, uint64_t prop_set, struct alg_edge *out)
{
    struct alg_core *core = edges->core;
    bool found = false, lob = false;
    uint32_t len = 0;
    if (prop_set != 0) {
        const struct store_owner owner = {.kind = FMT_TAG_RELATIONSHIP,
                                          .graph = core->args.graph,
                                          .node = edges->last[0],
                                          .type = edges->last[1],
                                          .dst = edges->last[2],
                                          .rel_id = edges->last[3]};
        // The weight alone, at its own key: one read per relationship, whatever its other properties.
        CN_TRY(store_element_prop(core->view, &owner, core->args.weight_prop, edges->wbuf, &len, &lob, &found));
    }
    if (!found)
        return alg_fail(core, CN_ERR_ARGUMENT, "relationship %llu has no weight", (unsigned long long)edges->last[3]);
    if (lob) {
        lob_loc loc;
        CN_TRY(store_row_lob(core->view, (cn_slice){edges->wbuf, len}, &loc));
        if (loc.lob.inner_tag != FMT_TAG_DECIMAL)
            return alg_fail(core, CN_ERR_ARGUMENT, "relationship %llu: weight is not a number",
                            (unsigned long long)edges->last[3]);
        out->weight = (val_ref){.tag = FMT_TAG_LOB_REF};
        memcpy(out->weight.u.raw, &loc, sizeof loc);
        return CN_OK;
    }
    base_cursor cur = {edges->wbuf, edges->wbuf + len};
    if (!val_decode(&cur, &out->weight) || cur.p != cur.end)
        return alg_fail(core, CN_ERR_CORRUPT_PAGE, "relationship %llu: weight value",
                        (unsigned long long)edges->last[3]);
    uint8_t tag = out->weight.tag;
    if (tag != FMT_TAG_INTEGER && tag != FMT_TAG_FLOAT && tag != FMT_TAG_DECIMAL)
        return alg_fail(core, CN_ERR_ARGUMENT, "relationship %llu: weight is not a number",
                        (unsigned long long)edges->last[3]);
    return CN_OK;
}

/* The rank of a scan's node, UINT64_MAX when it is outside the view. */
static cn_status rank_or_none(struct alg_core *core, uint64_t node, uint64_t *rank)
{
    cn_status status = alg_core_rank(core, node, rank);
    if (status != CN_ERR_NOT_FOUND) return status;
    *rank = UINT64_MAX;
    return CN_OK;
}

static cn_status raw_next(struct edge_it *edges, struct alg_edge *out)
{
    struct alg_core *core = edges->core;
    for (;;) {
        uint32_t row = 0;
        cn_status status = alg_scan_next(core, &edges->scan, &row);
        if (status == CN_EOF && edges->mode == IT_RAW_NODE && edges->half == 0 && edges->dir == ALG_DIR_BOTH) {
            edges->half = 1;
            half_init(edges);
            continue;
        }
        CN_TRY(status);
        uint64_t col[4];
        for (uint32_t i = 0; i < 4; i++) col[i] = core->rows->columns[i][row];
        bool wanted;
        CN_TRY(type_wanted(core, col[1], &wanted));
        if (!wanted) continue;
        if (col[0] != edges->near_id) {
            CN_TRY(rank_or_none(core, col[0], &edges->near_rank));
            edges->near_id = col[0];
        }
        uint64_t far = UINT64_MAX;
        if (edges->near_rank != UINT64_MAX) CN_TRY(rank_or_none(core, col[2], &far));
        if (far == UINT64_MAX) continue;
        // KS_IN keys are (dst, type, src, rel_id).
        bool is_in = edges->half == 1;
        edges->last[0] = is_in ? col[2] : col[0];
        edges->last[1] = col[1];
        edges->last[2] = is_in ? col[0] : col[2];
        edges->last[3] = col[3];
        *out = (struct alg_edge){.src = edges->near_rank, .dst = far, .rel_id = col[3], .type = col[1]};
        if (core->args.weight_prop == 0) return CN_OK;
        return edge_weight(edges, is_in ? 1 : core->rows->columns[4][row], out);
    }
}

/* Reads the entries at the iterator's place, unless it has them. A paged adjacency is read on past the node. */
static cn_status adj_fill(struct edge_it *edges)
{
    struct alg_core *core = edges->core;
    while (edges->at == edges->end) {
        if (edges->half == 0 && edges->dir == ALG_DIR_BOTH) {
            edges->half = 1;
        } else {
            if (edges->mode == IT_ADJ_NODE || edges->rank + 1 >= core->n_nodes) return CN_EOF;
            edges->rank++;
            edges->half = half_first(edges->dir);
        }
        CN_TRY(alg_adj_range(core, edges->half, edges->rank, &edges->at, &edges->end));
    }
    if (edges->buf_half == edges->half && edges->at - edges->first < edges->n) return CN_OK;
    struct alg_adj *adj = &core->adj[edges->half];
    uint64_t left = (pc_array_slabs(&adj->far) != nullptr ? edges->end : pc_array_size(&adj->far)) - edges->at;
    uint32_t n = left < ALG_EDGE_RUN ? (uint32_t)left : ALG_EDGE_RUN;
    edges->n = 0;
    if (core->far_bytes == 4) {
        uint32_t low[ALG_EDGE_RUN];
        CN_TRY(pc_array_read_run(&adj->far, edges->at, n, low));
        for (uint32_t i = 0; i < n; i++) edges->far[i] = low[i];
    } else {
        CN_TRY(pc_array_read_run(&adj->far, edges->at, n, edges->far));
    }
    if (core->adj_weighted) CN_TRY(pc_array_read_run(&adj->wgt, edges->at, n, edges->wgt));
    edges->first = edges->at;
    edges->buf_half = edges->half;
    edges->n = n;
    return CN_OK;
}

cn_status alg_edges_run(struct alg_edge_iter *iter, const uint64_t **far, const double **wgt, uint32_t *n)
{
    struct edge_it *edges = it_of(iter);
    CN_TRY(adj_fill(edges));
    uint64_t at = edges->at - edges->first, stop = edges->end - edges->first;
    if (stop > edges->n) stop = edges->n;
    *far = edges->far + at;
    *wgt = edges->core->adj_weighted ? edges->wgt + at : nullptr;
    *n = (uint32_t)(stop - at);
    edges->at += stop - at;
    return CN_OK;
}

static cn_status adj_next(struct edge_it *edges, struct alg_edge *out)
{
    CN_TRY(adj_fill(edges));
    uint64_t at = edges->at++ - edges->first;
    *out = (struct alg_edge){.src = edges->rank, .dst = edges->far[at], .rel_id = UINT64_MAX};
    if (edges->core->adj_weighted) out->weight = val_float(edges->wgt[at]);
    return CN_OK;
}

cn_status alg_edges_next(struct alg_edge_iter *iter, struct sch_wait_desc *, struct alg_edge *out)
{
    struct edge_it *edges = it_of(iter);
    return edges->mode >= IT_ADJ_NODE ? adj_next(edges, out) : raw_next(edges, out);
}

void alg_edges_mark(const struct alg_edge_iter *iter, struct alg_edge_mark *out)
{
    const struct edge_it *edges = (const struct edge_it *)iter->state;
    *out = (struct alg_edge_mark){.at = edges->at, .half = edges->half};
}

cn_status alg_edges_open_after(struct alg_run *run, struct alg_edge_iter *iter, uint64_t rank, uint8_t dir,
                               const struct alg_edge_mark *mark)
{
    CN_TRY(alg_edges_open(run, iter, rank, dir));
    struct edge_it *edges = it_of(iter);
    CN_ASSERT(edges->mode == IT_ADJ_NODE);
    edges->half = mark->half;
    CN_TRY(alg_adj_range(edges->core, edges->half, rank, &edges->at, &edges->end));
    edges->at = mark->at;
    return CN_OK;
}

void alg_edges_rel(const struct alg_edge_iter *iter, uint64_t ids[4])
{
    memcpy(ids, ((const struct edge_it *)iter->state)->last, 4 * sizeof(uint64_t));
}

/* Weights. */

static cn_status alg_weight(struct alg_core *core, const struct alg_edge *edge, double *out)
{
    const val_ref *wgt = &edge->weight;
    switch (wgt->tag) {
    case FMT_TAG_NULL: *out = 1.0; return CN_OK;
    case FMT_TAG_INTEGER: *out = (double)wgt->u.i; return CN_OK;
    case FMT_TAG_FLOAT: *out = wgt->u.f; return CN_OK;
    default: break;
    }
    return val_dec_double(core->ctx->pool, wgt, out);
}

cn_status alg_weight_checked(struct alg_core *core, const struct alg_edge *edge, uint8_t check, double *out)
{
    CN_TRY(alg_weight(core, edge, out));
    double wgt = *out;
    bool finite = __builtin_isfinite(wgt);
    if (!finite || (check == ALG_W_NONNEG && wgt < 0.0) || (check == ALG_W_POSITIVE && !(wgt > 0.0))) {
        const char *rule = check == ALG_W_POSITIVE ? "finite and positive"
                           : check == ALG_W_NONNEG ? "finite and not negative"
                                                   : "finite";
        return alg_fail(core, CN_ERR_ARGUMENT, "relationship %llu: weight %g must be %s",
                        (unsigned long long)edge->rel_id, wgt, rule);
    }
    return CN_OK;
}

/* Values. */

cn_status alg_node_value(struct alg_core *core, uint64_t rank, val_ref *out)
{
    uint64_t id = 0;
    CN_TRY(alg_core_id(core, rank, &id));
    *out = (val_ref){.tag = FMT_TAG_NODE};
    memcpy(out->u.raw, &core->args.graph, 8);
    memcpy(out->u.raw + 8, &id, 8);
    return CN_OK;
}

val_ref alg_rel_value(const struct alg_core *core, const uint64_t ids[4])
{
    val_ref val = {.tag = FMT_TAG_RELATIONSHIP};
    memcpy(val.u.raw, &core->args.graph, 8);
    memcpy(val.u.raw + 8, ids, 32);
    return val;
}

/* Lists and options. */

/* Argument lists and the options map that contains them are read before any scan opens its iterator. */
static struct val_items *items_of(struct alg_core *core, uint32_t i)
{
    static_assert(sizeof(struct val_items) <= sizeof(struct store_iter));
    static_assert(sizeof(struct val_items) <= sizeof(struct fmt_block));
    return i == 0 ? (struct val_items *)(void *)core->home : (struct val_items *)(void *)core->rows;
}

static cn_status add_id(struct alg_core *core, struct alg_ids *list, uint64_t i, uint64_t id)
{
    if (i < ALG_LOCAL_IDS) {
        list->local[i] = id;
        return CN_OK;
    }
    if (i == ALG_LOCAL_IDS) {
        CN_TRY(pc_array_open(&list->pages, core->ctx, sizeof id, 0));
        list->paged = true;
    }
    return alg_set_u64(&list->pages, i - ALG_LOCAL_IDS, id);
}

cn_status alg_id_at(struct alg_ids *list, uint64_t i, uint64_t *id)
{
    if (i >= ALG_LOCAL_IDS) return alg_get_u64(&list->pages, i - ALG_LOCAL_IDS, id);
    *id = list->local[i];
    return CN_OK;
}

cn_status alg_list_ids(struct alg_core *core, const val_ref *list, struct alg_ids *out, uint64_t *n, bool *all)
{
    *n = 0;
    *all = list->tag == FMT_TAG_NULL;
    if (*all) return CN_OK;
    struct val_items *items = items_of(core, 1);
    uint8_t tag =
        list->tag == FMT_TAG_LOB_REF ? ((const lob_loc *)(const void *)list->u.raw)->lob.inner_tag : list->tag;
    if (tag != FMT_TAG_LIST && tag != FMT_TAG_SET) return alg_fail(core, CN_ERR_TYPE, "expected an id list");
    base_cursor legacy = {0};
    uint64_t remaining = 0;
    if (list->tag != FMT_TAG_LOB_REF && list->u.s.ptr == nullptr) {
        CN_TRY(val_items_open_item(items, items_of(core, 0)));
    } else if (list->tag != FMT_TAG_LOB_REF && list->u.s.len > FMT_INLINE_VALUE_MAX) {
        // Older job rows can carry a list body larger than an inline value.
        legacy = (base_cursor){list->u.s.ptr, list->u.s.ptr + list->u.s.len};
        uint64_t len;
        if (!base_rd_leb128(&legacy, &remaining) || !base_rd_leb128(&legacy, &len) ||
            base_cursor_remaining(&legacy) != len)
            return CN_ERR_CORRUPT_PAGE;
    } else {
        CN_TRY(val_items_open(items, list, core->ctx->pool));
    }
    for (;;) {
        val_ref item, key;
        if (legacy.p != nullptr) {
            if (!remaining) return legacy.p == legacy.end ? CN_OK : CN_ERR_CORRUPT_PAGE;
            if (!val_decode(&legacy, &item)) return CN_ERR_CORRUPT_PAGE;
            remaining--;
        } else {
            cn_status status = val_items_next(items, &key, &item);
            if (status == CN_EOF) return CN_OK;
            CN_TRY(status);
        }
        uint64_t id;
        if (item.tag == FMT_TAG_INTEGER && item.u.i >= 0)
            id = (uint64_t)item.u.i;
        else if (item.tag == FMT_TAG_NODE)
            memcpy(&id, item.u.raw + 8, 8);
        else
            return alg_fail(core, CN_ERR_TYPE, "id list item %llu is not an id", (unsigned long long)*n);
        CN_TRY(add_id(core, out, *n, id));
        (*n)++;
    }
}

cn_status alg_source_rank(struct alg_core *core, uint64_t i, uint64_t *rank)
{
    uint64_t id;
    CN_TRY(alg_id_at(&core->sources, i, &id));
    cn_status status = alg_core_rank(core, id, rank);
    if (status == CN_ERR_NOT_FOUND)
        return alg_fail(core, CN_ERR_ARGUMENT, "node %llu is not in the graph view", (unsigned long long)id);
    return status;
}

cn_status alg_sources(struct alg_run *run, struct pc_array *ranks, uint64_t *n)
{
    struct alg_core *core = alg_core_of(run);
    *n = 0;
    CN_TRY(alg_state_array(run, ranks, sizeof(uint64_t), true));
    for (uint64_t i = 0; i < core->n_sources; i++) {
        uint64_t rank = 0, prev = 0;
        CN_TRY(alg_source_rank(core, i, &rank));
        uint64_t pos = *n;
        while (pos) {
            CN_TRY(alg_get_u64(ranks, pos - 1, &prev));
            if (prev <= rank) break;
            pos--;
        }
        if (pos && prev == rank) continue;
        for (uint64_t j = *n; j > pos; j--) {
            CN_TRY(alg_get_u64(ranks, j - 1, &prev));
            CN_TRY(alg_set_u64(ranks, j, prev));
        }
        CN_TRY(alg_set_u64(ranks, pos, rank));
        (*n)++;
    }
    return CN_OK;
}

static cn_status opts_walk(struct alg_core *core, cn_status (*each)(void *, cn_slice, const val_ref *), void *ctx)
{
    const val_ref *options = &core->options;
    if (options->tag == FMT_TAG_NULL) return CN_OK;
    uint8_t tag =
        options->tag == FMT_TAG_LOB_REF ? ((const lob_loc *)(const void *)options->u.raw)->lob.inner_tag : options->tag;
    if (tag != FMT_TAG_MAP) return alg_fail(core, CN_ERR_TYPE, "expected an options map");
    struct val_items *items = items_of(core, 0);
    CN_TRY(val_items_open(items, options, core->ctx->pool));
    for (;;) {
        val_ref key, value;
        cn_status status = val_items_next(items, &key, &value);
        if (status == CN_EOF) return CN_OK;
        CN_TRY(status);
        if (!key.u.s.ptr) return alg_fail(core, CN_ERR_ARGUMENT, "unknown option name");
        status = each(ctx, key.u.s, &value);
        if (status == CN_EOF) return CN_OK;
        CN_TRY(status);
    }
}

static bool name_is(cn_slice key, const char *name)
{
    return strlen(name) == key.len && memcmp(name, key.ptr, key.len) == 0;
}

struct opts_names {
    struct alg_core *core;
    const char *const *names;
    uint32_t n;
};

static cn_status opt_known(void *ctx, cn_slice key, const val_ref *)
{
    const struct opts_names *names = ctx;
    for (uint32_t i = 0; i < names->n; i++)
        if (name_is(key, names->names[i])) return CN_OK;
    int len = key.len > 64 ? 64 : (int)key.len;
    return alg_fail(names->core, CN_ERR_ARGUMENT, "%s has no option '%.*s'", names->core->desc->name, len,
                    (const char *)key.ptr);
}

cn_status alg_opts_check(struct alg_core *core, const char *const *names, uint32_t n)
{
    struct opts_names known = {core, names, n};
    return opts_walk(core, opt_known, &known);
}

struct opt_find {
    const char *name;
    val_ref value;
    bool found;
};

static cn_status opt_match(void *ctx, cn_slice key, const val_ref *value)
{
    struct opt_find *find = ctx;
    if (name_is(key, find->name)) {
        find->value = *value;
        find->found = true;
        return CN_EOF;
    }
    return CN_OK;
}

cn_status alg_opt_f64(struct alg_core *core, const char *name, double def, double *out)
{
    struct opt_find find = {.name = name};
    CN_TRY(opts_walk(core, opt_match, &find));
    *out = def;
    if (!find.found) return CN_OK;
    if (find.value.tag == FMT_TAG_INTEGER)
        *out = (double)find.value.u.i;
    else if (find.value.tag == FMT_TAG_FLOAT && __builtin_isfinite(find.value.u.f))
        *out = find.value.u.f;
    else
        return alg_fail(core, CN_ERR_ARGUMENT, "option %s must be a finite number", name);
    return CN_OK;
}

cn_status alg_opt_u64(struct alg_core *core, const char *name, uint64_t def, uint64_t *out)
{
    struct opt_find find = {.name = name};
    CN_TRY(opts_walk(core, opt_match, &find));
    *out = def;
    if (!find.found) return CN_OK;
    if (find.value.tag != FMT_TAG_INTEGER || find.value.u.i < 0)
        return alg_fail(core, CN_ERR_ARGUMENT, "option %s must be a non-negative integer", name);
    *out = (uint64_t)find.value.u.i;
    return CN_OK;
}

cn_status alg_opt_str(struct alg_core *core, const char *name, cn_slice *out)
{
    struct opt_find find = {.name = name};
    CN_TRY(opts_walk(core, opt_match, &find));
    *out = (cn_slice){nullptr, 0};
    if (!find.found) return CN_OK;
    if (find.value.tag != FMT_TAG_STRING || !find.value.u.s.ptr)
        return alg_fail(core, CN_ERR_ARGUMENT, "option %s must be a string", name);
    *out = find.value.u.s;
    return CN_OK;
}

cn_status alg_opt_ids(struct alg_core *core, const char *name, uint64_t *n)
{
    struct opt_find find = {.name = name};
    CN_TRY(opts_walk(core, opt_match, &find));
    *n = 0;
    if (!find.found) return CN_OK;
    if (find.value.tag == FMT_TAG_INTEGER || find.value.tag == FMT_TAG_NODE) {
        uint64_t *out = core->targets.local;
        if (find.value.tag == FMT_TAG_NODE)
            memcpy(out, find.value.u.raw + 8, 8);
        else if (find.value.u.i >= 0)
            *out = (uint64_t)find.value.u.i;
        else
            return alg_fail(core, CN_ERR_ARGUMENT, "option %s must be a node id", name);
        *n = 1;
        return CN_OK;
    }
    bool all = false;
    return alg_list_ids(core, &find.value, &core->targets, n, &all);
}
