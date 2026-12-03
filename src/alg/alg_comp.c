/* Components and structure: wcc, scc, kcore, msf, topological order, cycles, coloring and triangles. */
#include "alg_internal.h"

static const struct func_column component_cols[] = {ALG_COL("node", FMT_TAG_NODE, false),
                                                    ALG_COL("component", FMT_TAG_INTEGER, false)};

/* Union-find: parent + 1, 0 for a root; the smaller rank becomes the root, so a root is its set's smallest id. */
static cn_status uf_find(struct pc_array *parent, uint64_t node, uint64_t *root)
{
    for (;;) {
        uint64_t par = 0, grand = 0;
        CN_TRY(alg_get_u64(parent, node, &par));
        if (par == 0) break;
        CN_TRY(alg_get_u64(parent, par - 1, &grand));
        if (grand == 0) {
            node = par - 1;
            break;
        }
        CN_TRY(alg_set_u64(parent, node, grand));
        node = grand - 1;
    }
    *root = node;
    return CN_OK;
}

static cn_status uf_union(struct pc_array *parent, uint64_t lhs, uint64_t rhs, bool *joined)
{
    CN_TRY(uf_find(parent, lhs, &lhs));
    CN_TRY(uf_find(parent, rhs, &rhs));
    *joined = lhs != rhs;
    if (lhs == rhs) return CN_OK;
    return lhs < rhs ? alg_set_u64(parent, rhs, lhs + 1) : alg_set_u64(parent, lhs, rhs + 1);
}

static cn_status emit_component(struct alg_run *run, uint64_t rank, uint64_t root_rank)
{
    struct alg_core *core = alg_core_of(run);
    uint64_t id = 0;
    CN_TRY(alg_core_id(core, root_rank, &id));
    val_ref row[2] = {{0}, alg_int_value((int64_t)id)};
    CN_TRY(alg_node_value(core, rank, &row[0]));
    ALG_EMIT(run, row, 2);
    return CN_OK;
}

// cppcheck-suppress constParameterPointer ; the plans that call it keep the alg_desc signature
static cn_status no_options(struct alg_run *run, struct alg_estimate *out, uint64_t bytes_per_node, bool resumable)
{
    struct alg_core *core = alg_core_of(run);
    CN_TRY(alg_opts_check(core, nullptr, 0));
    out->state_bytes = bytes_per_node * core->est_nodes;
    out->page_reads_per_pass = core->est_rels;
    out->passes = 1;
    out->rows_lo = core->est_nodes;
    out->resumable_mid_run = resumable;
    return CN_OK;
}

/* wcc */

enum : uint64_t { WCC_UNIT_EDGES = 1ull << 20 };

struct wcc {
    struct pc_array parent;
    struct alg_edge_iter it;
    uint64_t at, edges;
    bool edges_done, it_open;
};

static cn_status wcc_plan(struct alg_run *run, struct alg_estimate *out)
{
    return no_options(run, out, 8, true);
}

static cn_status wcc_start(struct alg_run *run)
{
    struct wcc *wcc = alg_self(run);
    CN_TRY(alg_state_array(run, &wcc->parent, alg_node_count(run), 8, true));
    wcc->it_open = true;
    return alg_edges_open(run, &wcc->it, UINT64_MAX, ALG_DIR_OUT);
}

static cn_status wcc_step(struct alg_run *run, struct sch_wait_desc *wait, bool *done)
{
    struct alg_core *core = alg_core_of(run);
    struct wcc *wcc = alg_self(run);
    while (!alg_tick(core)) {
        if (!wcc->edges_done) {
            struct alg_edge edge;
            cn_status status = alg_edges_next(&wcc->it, wait, &edge);
            if (status == CN_EOF) {
                alg_edges_close(&wcc->it);
                wcc->it_open = false;
                wcc->edges_done = true;
                continue;
            }
            CN_TRY(status);
            bool joined = false;
            CN_TRY(uf_union(&wcc->parent, edge.src, edge.dst, &joined));
            if (++wcc->edges % WCC_UNIT_EDGES == 0) alg_unit_end(run);
            continue;
        }
        if (wcc->at == core->n_nodes) {
            *done = true;
            return CN_OK;
        }
        uint64_t rank = wcc->at++, root = 0;
        CN_TRY(uf_find(&wcc->parent, rank, &root));
        CN_TRY(emit_component(run, rank, root));
    }
    return CN_OK;
}

const struct alg_desc alg_wcc = {"wcc",    1,         ALG_EXACT, component_cols, 2, sizeof(struct wcc),
                                 wcc_plan, wcc_start, wcc_step};

/* scc: Tarjan with explicit stacks. A call frame keeps the parent's place in its adjacency, not an iterator. */

enum : uint8_t { SCC_NEXT_ROOT, SCC_EDGES, SCC_POP, SCC_EMIT };

struct scc_frame {
    uint64_t rank;
    struct alg_edge_mark mark;
};

struct scc {
    struct pc_array index, low, label, min_rank;
    struct pc_stack stack, calls;
    struct alg_edge_iter it;
    uint64_t root_at, counter, cur, pop_min;
    uint8_t phase;
};

static cn_status scc_plan(struct alg_run *run, struct alg_estimate *out)
{
    return no_options(run, out, 64, false);
}

static cn_status scc_start(struct alg_run *run)
{
    struct scc *scc = alg_self(run);
    uint64_t n = alg_node_count(run);
    CN_TRY(alg_state_array(run, &scc->index, n, 8, false));
    CN_TRY(alg_state_array(run, &scc->low, n, 8, false));
    CN_TRY(alg_state_array(run, &scc->label, n, 8, false));
    CN_TRY(alg_state_array(run, &scc->min_rank, n, 8, false));
    CN_TRY(alg_state_stack(run, &scc->stack, 8));
    return alg_state_stack(run, &scc->calls, sizeof(struct scc_frame));
}

static cn_status scc_visit(struct alg_run *run, struct scc *scc, uint64_t val)
{
    scc->counter++;
    CN_TRY(alg_set_u64(&scc->index, val, scc->counter));
    CN_TRY(alg_set_u64(&scc->low, val, scc->counter));
    CN_TRY(pc_stack_push(&scc->stack, &val));
    scc->cur = val;
    scc->phase = SCC_EDGES;
    return alg_edges_open(run, &scc->it, val, alg_core_of(run)->args.dir);
}

static cn_status scc_lower(struct scc *scc, uint64_t node, uint64_t cand)
{
    uint64_t low = 0;
    CN_TRY(alg_get_u64(&scc->low, node, &low));
    return cand < low ? alg_set_u64(&scc->low, node, cand) : CN_OK;
}

static cn_status scc_return(struct alg_run *run, struct scc *scc)
{
    struct scc_frame frame;
    cn_status status = pc_stack_pop(&scc->calls, &frame);
    if (status == CN_EOF) {
        scc->phase = SCC_NEXT_ROOT;
        return CN_OK;
    }
    CN_TRY(status);
    uint64_t child_low = 0;
    CN_TRY(alg_get_u64(&scc->low, scc->cur, &child_low));
    CN_TRY(scc_lower(scc, frame.rank, child_low));
    scc->cur = frame.rank;
    scc->phase = SCC_EDGES;
    return alg_edges_open_after(run, &scc->it, frame.rank, alg_core_of(run)->args.dir, &frame.mark);
}

static cn_status scc_edge(struct alg_run *run, struct scc *scc, struct sch_wait_desc *wait)
{
    struct alg_edge edge;
    cn_status status = alg_edges_next(&scc->it, wait, &edge);
    if (status == CN_EOF) {
        alg_edges_close(&scc->it);
        uint64_t low = 0, index = 0;
        CN_TRY(alg_get_u64(&scc->low, scc->cur, &low));
        CN_TRY(alg_get_u64(&scc->index, scc->cur, &index));
        if (low == index) {
            scc->pop_min = UINT64_MAX;
            scc->phase = SCC_POP;
            return CN_OK;
        }
        return scc_return(run, scc);
    }
    CN_TRY(status);
    uint64_t index = 0, label = 0;
    CN_TRY(alg_get_u64(&scc->index, edge.dst, &index));
    if (index == 0) {
        struct scc_frame frame = {.rank = scc->cur};
        alg_edges_mark(&scc->it, &frame.mark);
        alg_edges_close(&scc->it);
        CN_TRY(pc_stack_push(&scc->calls, &frame));
        return scc_visit(run, scc, edge.dst);
    }
    CN_TRY(alg_get_u64(&scc->label, edge.dst, &label));
    return label == 0 ? scc_lower(scc, scc->cur, index) : CN_OK;
}

static cn_status scc_pop(struct alg_run *run, struct scc *scc)
{
    uint64_t wgt = 0;
    CN_TRY(pc_stack_pop(&scc->stack, &wgt));
    CN_TRY(alg_set_u64(&scc->label, wgt, scc->cur + 1));
    if (wgt < scc->pop_min) scc->pop_min = wgt;
    if (wgt != scc->cur) return CN_OK;
    CN_TRY(alg_set_u64(&scc->min_rank, scc->cur, scc->pop_min));
    return scc_return(run, scc);
}

static cn_status scc_step(struct alg_run *run, struct sch_wait_desc *wait, bool *done)
{
    struct alg_core *core = alg_core_of(run);
    struct scc *scc = alg_self(run);
    while (!alg_tick(core)) {
        switch (scc->phase) {
        case SCC_NEXT_ROOT: {
            if (scc->root_at == core->n_nodes) {
                scc->phase = SCC_EMIT;
                scc->root_at = 0;
                break;
            }
            uint64_t val = scc->root_at++, index = 0;
            CN_TRY(alg_get_u64(&scc->index, val, &index));
            if (index == 0) CN_TRY(scc_visit(run, scc, val));
            break;
        }
        case SCC_EDGES: CN_TRY(scc_edge(run, scc, wait)); break;
        case SCC_POP: CN_TRY(scc_pop(run, scc)); break;
        default: {
            if (scc->root_at == core->n_nodes) {
                *done = true;
                return CN_OK;
            }
            uint64_t rank = scc->root_at++, label = 0, min_rank = 0;
            CN_TRY(alg_get_u64(&scc->label, rank, &label));
            CN_TRY(alg_get_u64(&scc->min_rank, label - 1, &min_rank));
            CN_TRY(emit_component(run, rank, min_rank));
        }
        }
    }
    return CN_OK;
}

const struct alg_desc alg_scc = {"scc",    1,         ALG_EXACT, component_cols, 2, sizeof(struct scc),
                                 scc_plan, scc_start, scc_step};

/* Simple-view degree. */
static cn_status simple_degree(struct alg_core *core, uint64_t rank, uint64_t *degree)
{
    uint64_t low = 0, high = 0;
    CN_TRY(alg_get_u64(&core->adj_off, rank, &low));
    CN_TRY(alg_get_u64(&core->adj_off, rank + 1, &high));
    *degree = high - low;
    return CN_OK;
}

/* kcore: Batagelj-Zaversnik bucket peeling on the simple view. */

enum : uint8_t { KC_DEGREE, KC_PREFIX, KC_PLACE, KC_SHIFT, KC_PEEL, KC_EMIT };

struct kcore {
    struct pc_array deg, bin, pos, vert;
    struct alg_edge_iter it;
    uint64_t at, max_deg, start, cur, cur_deg;
    uint8_t phase;
    bool it_open;
};

static cn_status kcore_plan(struct alg_run *run, struct alg_estimate *out)
{
    return no_options(run, out, 32, true);
}

static cn_status kcore_start(struct alg_run *run)
{
    struct kcore *kcore = alg_self(run);
    uint64_t n = alg_node_count(run);
    CN_TRY(alg_state_array(run, &kcore->deg, n, 8, true));
    CN_TRY(alg_state_array(run, &kcore->pos, n, 8, true));
    CN_TRY(alg_state_array(run, &kcore->vert, n, 8, true));
    return alg_state_array(run, &kcore->bin, n + 1, 8, true);
}

static cn_status kcore_add(struct pc_array *arr, uint64_t idx, int64_t delta)
{
    uint64_t val = 0;
    CN_TRY(alg_get_u64(arr, idx, &val));
    return alg_set_u64(arr, idx, val + (uint64_t)delta);
}

/* vtx, a neighbour of the peeled node, moves one bucket down when its degree is higher. */
static cn_status kcore_lower(struct kcore *kcore, uint64_t vtx)
{
    uint64_t deg_u = 0;
    CN_TRY(alg_get_u64(&kcore->deg, vtx, &deg_u));
    if (deg_u <= kcore->cur_deg) return CN_OK;
    uint64_t par_u = 0, par_w = 0, wgt = 0;
    CN_TRY(alg_get_u64(&kcore->pos, vtx, &par_u));
    CN_TRY(alg_get_u64(&kcore->bin, deg_u, &par_w));
    CN_TRY(alg_get_u64(&kcore->vert, par_w, &wgt));
    if (vtx != wgt) {
        CN_TRY(alg_set_u64(&kcore->pos, vtx, par_w));
        CN_TRY(alg_set_u64(&kcore->vert, par_u, wgt));
        CN_TRY(alg_set_u64(&kcore->pos, wgt, par_u));
        CN_TRY(alg_set_u64(&kcore->vert, par_w, vtx));
    }
    CN_TRY(kcore_add(&kcore->bin, deg_u, 1));
    return alg_set_u64(&kcore->deg, vtx, deg_u - 1);
}

static cn_status kcore_phase(struct alg_run *run, struct kcore *kcore, bool *done)
{
    struct alg_core *core = alg_core_of(run);
    uint64_t n = core->n_nodes;
    switch (kcore->phase) {
    case KC_DEGREE: {
        if (kcore->at == n) return kcore->at = 0, kcore->phase = KC_PREFIX, CN_OK;
        uint64_t deg = 0;
        CN_TRY(simple_degree(core, kcore->at, &deg));
        CN_TRY(alg_set_u64(&kcore->deg, kcore->at, deg));
        CN_TRY(kcore_add(&kcore->bin, deg, 1));
        if (deg > kcore->max_deg) kcore->max_deg = deg;
        kcore->at++;
        return CN_OK;
    }
    case KC_PREFIX: {
        if (kcore->at > kcore->max_deg) return kcore->at = 0, kcore->phase = KC_PLACE, CN_OK;
        uint64_t count = 0;
        CN_TRY(alg_get_u64(&kcore->bin, kcore->at, &count));
        CN_TRY(alg_set_u64(&kcore->bin, kcore->at, kcore->start));
        kcore->start += count;
        kcore->at++;
        return CN_OK;
    }
    case KC_PLACE: {
        if (kcore->at == n) return kcore->at = kcore->max_deg, kcore->phase = KC_SHIFT, CN_OK;
        uint64_t deg = 0, par = 0;
        CN_TRY(alg_get_u64(&kcore->deg, kcore->at, &deg));
        CN_TRY(alg_get_u64(&kcore->bin, deg, &par));
        CN_TRY(alg_set_u64(&kcore->pos, kcore->at, par));
        CN_TRY(alg_set_u64(&kcore->vert, par, kcore->at));
        CN_TRY(alg_set_u64(&kcore->bin, deg, par + 1));
        kcore->at++;
        return CN_OK;
    }
    case KC_SHIFT: {
        if (kcore->at == 0) {
            CN_TRY(alg_set_u64(&kcore->bin, 0, 0));
            return kcore->phase = KC_PEEL, CN_OK;
        }
        uint64_t below = 0;
        CN_TRY(alg_get_u64(&kcore->bin, kcore->at - 1, &below));
        CN_TRY(alg_set_u64(&kcore->bin, kcore->at, below));
        kcore->at--;
        return CN_OK;
    }
    case KC_PEEL: {
        if (!kcore->it_open) {
            if (kcore->at == n) return kcore->at = 0, kcore->phase = KC_EMIT, CN_OK;
            CN_TRY(alg_get_u64(&kcore->vert, kcore->at, &kcore->cur));
            uint64_t deg = 0;
            CN_TRY(alg_get_u64(&kcore->deg, kcore->cur, &deg));
            if (deg != kcore->cur_deg) {
                // A degree is one unit; the next call opens the node's edges, so a stop here holds no iterator.
                alg_unit_end(run);
                kcore->cur_deg = deg;
                return CN_OK;
            }
            CN_TRY(alg_edges_open(run, &kcore->it, kcore->cur, ALG_DIR_BOTH));
            kcore->it_open = true;
        }
        struct alg_edge edge;
        cn_status status = alg_edges_next(&kcore->it, nullptr, &edge);
        if (status == CN_EOF) {
            alg_edges_close(&kcore->it);
            kcore->it_open = false;
            kcore->at++;
            return CN_OK;
        }
        CN_TRY(status);
        return kcore_lower(kcore, edge.dst);
    }
    default: {
        if (kcore->at == n) {
            *done = true;
            return CN_OK;
        }
        uint64_t rank = kcore->at++, deg = 0;
        CN_TRY(alg_get_u64(&kcore->deg, rank, &deg));
        val_ref row[2] = {{0}, alg_int_value((int64_t)deg)};
        CN_TRY(alg_node_value(core, rank, &row[0]));
        ALG_EMIT(run, row, 2);
        return CN_OK;
    }
    }
}

static cn_status kcore_step(struct alg_run *run, struct sch_wait_desc *, bool *done)
{
    struct kcore *kcore = alg_self(run);
    while (!*done && !alg_tick(alg_core_of(run))) CN_TRY(kcore_phase(run, kcore, done));
    return CN_OK;
}

static const struct func_column kcore_cols[] = {ALG_COL("node", FMT_TAG_NODE, false),
                                                ALG_COL("coreness", FMT_TAG_INTEGER, false)};
const struct alg_desc alg_kcore = {
    "kcore", 1, ALG_EXACT | ALG_SIMPLE_VIEW, kcore_cols, 2, sizeof(struct kcore), kcore_plan, kcore_start, kcore_step};

/* msf: Kruskal over (weight, source id, target id, rel_id). */

enum : uint32_t { MSF_KEY = 32 };

struct msf {
    struct pc_array parent;
    struct sorter sort;
    struct alg_edge_iter it;
    uint32_t wlen;
    uint8_t phase;
    uint8_t wbuf[FMT_INLINE_VALUE_MAX + 48];
};

static cn_status msf_plan(struct alg_run *run, struct alg_estimate *out)
{
    CN_TRY(no_options(run, out, 8, false));
    out->temp_bytes = (MSF_KEY + 48) * alg_core_of(run)->est_rels;
    return CN_OK;
}

static cn_status msf_start(struct alg_run *run)
{
    struct msf *msf = alg_self(run);
    const struct sort_spec spec = {.slabs = ALG_SORT_SLABS, .prefix_len = MSF_KEY, .limit = UINT64_MAX};
    CN_TRY(alg_state_array(run, &msf->parent, alg_node_count(run), 8, false));
    CN_TRY(alg_state_sorter(run, &msf->sort, &spec));
    return alg_edges_open(run, &msf->it, UINT64_MAX, ALG_DIR_OUT);
}

struct buf_sink {
    struct val_sink base;
    uint8_t *buf;
    uint32_t len, cap;
};

static cn_status buf_write(struct val_sink *sink, const uint8_t *bytes, uint32_t n)
{
    struct buf_sink *buf = (struct buf_sink *)sink;
    if (n > buf->cap - buf->len) return CN_ERR_INTERNAL;
    memcpy(buf->buf + buf->len, bytes, n);
    buf->len += n;
    return CN_OK;
}

/* Orders doubles by memcmp: flip every bit of a negative, the sign bit of the rest. */
static uint64_t f64_key(double num)
{
    uint64_t bits = 0;
    memcpy(&bits, &num, 8);
    return (bits >> 63) != 0 ? ~bits : bits | 1ull << 63;
}

static cn_status msf_add(const struct alg_run *run, struct msf *msf, const struct alg_edge *edge)
{
    struct alg_core *core = alg_core_of(run);
    double wgt = 0;
    CN_TRY(alg_weight_checked(core, edge, ALG_W_ANY, &wgt));
    uint64_t ids[4];
    alg_edges_rel(&msf->it, ids);
    uint8_t key[MSF_KEY];
    alg_be64(key, f64_key(wgt));
    alg_be64(key + 8, ids[0]);
    alg_be64(key + 16, ids[2]);
    alg_be64(key + 24, ids[3]);
    // Payload: ranks of both ends, the type, then the weight's value encoding.
    memcpy(msf->wbuf, &edge->src, 8);
    memcpy(msf->wbuf + 8, &edge->dst, 8);
    memcpy(msf->wbuf + 16, &ids[1], 8);
    struct buf_sink sink = {.base = {.write = buf_write}, .buf = msf->wbuf, .len = 24, .cap = sizeof msf->wbuf};
    const val_ref one = alg_int_value(1);
    CN_TRY(val_encode(edge->weight.tag == FMT_TAG_NULL ? &one : &edge->weight, &sink.base));
    return alg_sort_add(core, &msf->sort, key, MSF_KEY, msf->wbuf, sink.len);
}

static cn_status msf_take(struct alg_run *run, struct msf *msf, cn_slice key, cn_slice payload)
{
    struct alg_core *core = alg_core_of(run);
    uint64_t lhs = 0, rhs = 0;
    memcpy(&lhs, payload.ptr, 8);
    memcpy(&rhs, payload.ptr + 8, 8);
    bool joined = false;
    CN_TRY(uf_union(&msf->parent, lhs, rhs, &joined));
    if (!joined) return CN_OK;
    uint64_t ids[4] = {alg_rd_be64(key.ptr + 8), 0, alg_rd_be64(key.ptr + 16), alg_rd_be64(key.ptr + 24)};
    memcpy(&ids[1], payload.ptr + 16, 8);
    val_ref row[2] = {alg_rel_value(core, ids), {0}};
    base_cursor cur = {payload.ptr + 24, payload.ptr + payload.len};
    if (!val_decode(&cur, &row[1])) return alg_fail(core, CN_ERR_CORRUPT_TEMP, "msf: a sorted weight");
    ALG_EMIT(run, row, 2);
    return CN_OK;
}

static cn_status msf_step(struct alg_run *run, struct sch_wait_desc *wait, bool *done)
{
    struct alg_core *core = alg_core_of(run);
    struct msf *msf = alg_self(run);
    while (!alg_tick(core)) {
        if (msf->phase == 0) {
            struct alg_edge edge;
            cn_status status = alg_edges_next(&msf->it, wait, &edge);
            if (status == CN_EOF) {
                alg_edges_close(&msf->it);
                msf->phase = 1;
                continue;
            }
            CN_TRY(status);
            if (edge.src != edge.dst) CN_TRY(msf_add(run, msf, &edge));
        } else if (msf->phase == 1) {
            bool ready = false;
            CN_TRY(sort_finish_step(&msf->sort, &ready));
            if (ready) msf->phase = 2;
        } else {
            cn_slice key, payload;
            cn_status status = sort_next(&msf->sort, &key, &payload);
            if (status == CN_EOF) {
                *done = true;
                return CN_OK;
            }
            CN_TRY(status);
            CN_TRY(msf_take(run, msf, key, payload));
        }
    }
    return CN_OK;
}

static const struct func_column msf_cols[] = {ALG_COL("relationship", FMT_TAG_RELATIONSHIP, false),
                                              ALG_COL("weight", FMT_TAG_FLOAT, false)};
const struct alg_desc alg_msf = {"msf", 1, ALG_EXACT, msf_cols, 2, sizeof(struct msf), msf_plan, msf_start, msf_step};

/* topological_sort and has_cycle: Kahn, the smallest ready id first. */

enum : uint8_t { TOPO_INDEGREE, TOPO_READY, TOPO_DRAIN, TOPO_END };

struct topo {
    struct pc_array indeg;
    struct pc_pq ready;
    struct alg_edge_iter it;
    uint64_t at, emitted, cur;
    uint8_t phase;
    bool it_open, cycle_only;
};

static cn_status topo_plan(struct alg_run *run, struct alg_estimate *out)
{
    return no_options(run, out, 8, false);
}

static cn_status has_cycle_plan(struct alg_run *run, struct alg_estimate *out)
{
    ((struct topo *)alg_self(run))->cycle_only = true;
    CN_TRY(no_options(run, out, 8, false));
    out->rows_lo = 1;
    return CN_OK;
}

static cn_status topo_start(struct alg_run *run)
{
    struct topo *topo = alg_self(run);
    CN_TRY(alg_state_array(run, &topo->indeg, alg_node_count(run), 8, false));
    CN_TRY(alg_state_pq(run, &topo->ready, 8));
    topo->it_open = true;
    return alg_edges_open(run, &topo->it, UINT64_MAX, ALG_DIR_OUT);
}

static cn_status topo_push(struct topo *topo, uint64_t rank)
{
    uint8_t key[8];
    alg_be64(key, rank);
    return pc_pq_push(&topo->ready, key);
}

static cn_status topo_phase(struct alg_run *run, struct topo *topo, bool *done)
{
    struct alg_core *core = alg_core_of(run);
    uint8_t dir = core->args.dir;
    switch (topo->phase) {
    case TOPO_INDEGREE: {
        struct alg_edge edge;
        cn_status status = alg_edges_next(&topo->it, nullptr, &edge);
        if (status == CN_EOF) {
            alg_edges_close(&topo->it);
            topo->it_open = false;
            topo->phase = TOPO_READY;
            return CN_OK;
        }
        CN_TRY(status);
        if (dir & ALG_DIR_OUT) CN_TRY(kcore_add(&topo->indeg, edge.dst, 1));
        if (dir & ALG_DIR_IN) CN_TRY(kcore_add(&topo->indeg, edge.src, 1));
        return CN_OK;
    }
    case TOPO_READY: {
        if (topo->at == core->n_nodes) return topo->phase = TOPO_DRAIN, CN_OK;
        uint64_t deg = 0;
        CN_TRY(alg_get_u64(&topo->indeg, topo->at, &deg));
        if (deg == 0) CN_TRY(topo_push(topo, topo->at));
        topo->at++;
        return CN_OK;
    }
    case TOPO_DRAIN: {
        if (!topo->it_open) {
            uint8_t key[8];
            cn_status status = pc_pq_pop_min(&topo->ready, key);
            if (status == CN_EOF) return topo->phase = TOPO_END, CN_OK;
            CN_TRY(status);
            topo->cur = alg_rd_be64(key);
            CN_TRY(alg_edges_open(run, &topo->it, topo->cur, dir));
            topo->it_open = true;
            if (!topo->cycle_only) {
                val_ref row[2] = {{0}, alg_int_value((int64_t)topo->emitted)};
                CN_TRY(alg_node_value(core, topo->cur, &row[0]));
                topo->emitted++;
                ALG_EMIT(run, row, 2);
            } else {
                topo->emitted++;
            }
            return CN_OK;
        }
        struct alg_edge edge;
        cn_status status = alg_edges_next(&topo->it, nullptr, &edge);
        if (status == CN_EOF) {
            alg_edges_close(&topo->it);
            topo->it_open = false;
            return CN_OK;
        }
        CN_TRY(status);
        uint64_t deg = 0;
        CN_TRY(alg_get_u64(&topo->indeg, edge.dst, &deg));
        CN_TRY(alg_set_u64(&topo->indeg, edge.dst, deg - 1));
        return deg == 1 ? topo_push(topo, edge.dst) : CN_OK;
    }
    default: {
        bool cycle = topo->emitted < core->n_nodes;
        if (!topo->cycle_only) {
            if (cycle) return alg_fail(core, CN_ERR_ARGUMENT, "the graph has a cycle, so it has no topological order");
            *done = true;
            return CN_OK;
        }
        const val_ref row[1] = {{.tag = cycle ? FMT_TAG_TRUE : FMT_TAG_FALSE}};
        *done = true;
        ALG_EMIT(run, row, 1);
        return CN_OK;
    }
    }
}

static cn_status topo_step(struct alg_run *run, struct sch_wait_desc *, bool *done)
{
    struct topo *topo = alg_self(run);
    while (!*done && !alg_tick(alg_core_of(run))) CN_TRY(topo_phase(run, topo, done));
    return CN_OK;
}

static const struct func_column topo_cols[] = {ALG_COL("node", FMT_TAG_NODE, false),
                                               ALG_COL("order", FMT_TAG_INTEGER, false)};
static const struct func_column cycle_cols[] = {{"has_cycle", 9, 1u << FMT_TAG_TRUE | 1u << FMT_TAG_FALSE}};
const struct alg_desc alg_topological_sort = {"topological_sort",  1,         ALG_EXACT,  topo_cols, 2,
                                              sizeof(struct topo), topo_plan, topo_start, topo_step};
const struct alg_desc alg_has_cycle = {"has_cycle",    1,          ALG_EXACT, cycle_cols, 1, sizeof(struct topo),
                                       has_cycle_plan, topo_start, topo_step};

/* coloring: greedy in id order, the smallest colour no coloured neighbour has. seen[c] holds the rank + 1 of the node
 * that last met colour c, so no array is cleared between nodes. */

struct coloring {
    struct pc_array color; /* colour + 1; 0 uncoloured */
    struct pc_array seen;
    struct alg_edge_iter it;
    uint64_t at, probe;
    uint8_t phase;
};

static cn_status coloring_plan(struct alg_run *run, struct alg_estimate *out)
{
    return no_options(run, out, 16, false);
}

static cn_status coloring_start(struct alg_run *run)
{
    struct coloring *clr = alg_self(run);
    uint64_t n = alg_node_count(run);
    CN_TRY(alg_state_array(run, &clr->color, n, 8, false));
    return alg_state_array(run, &clr->seen, n + 1, 8, false);
}

static cn_status coloring_phase(struct alg_run *run, struct coloring *clr, bool *done)
{
    struct alg_core *core = alg_core_of(run);
    if (clr->at == core->n_nodes) {
        *done = true;
        return CN_OK;
    }
    if (clr->phase == 0) {
        CN_TRY(alg_edges_open(run, &clr->it, clr->at, ALG_DIR_BOTH));
        clr->phase = 1;
        return CN_OK;
    }
    if (clr->phase == 1) {
        struct alg_edge edge;
        cn_status status = alg_edges_next(&clr->it, nullptr, &edge);
        if (status == CN_EOF) {
            alg_edges_close(&clr->it);
            clr->phase = 2;
            clr->probe = 0;
            return CN_OK;
        }
        CN_TRY(status);
        uint64_t col = 0;
        CN_TRY(alg_read(core, &clr->color, edge.dst, &col));
        return col != 0 ? alg_write_u64(core, &clr->seen, col - 1, clr->at + 1) : CN_OK;
    }
    if (clr->phase == 2) {
        uint64_t mark = 0;
        CN_TRY(alg_read(core, &clr->seen, clr->probe, &mark));
        if (mark == clr->at + 1) {
            clr->probe++;
            return CN_OK;
        }
        CN_TRY(alg_write_u64(core, &clr->color, clr->at, clr->probe + 1));
        clr->phase = 3;
        return CN_OK;
    }
    val_ref row[2] = {{0}, alg_int_value((int64_t)clr->probe)};
    CN_TRY(alg_node_value(core, clr->at, &row[0]));
    clr->at++;
    clr->phase = 0;
    ALG_EMIT(run, row, 2);
    return CN_OK;
}

static cn_status coloring_step(struct alg_run *run, struct sch_wait_desc *, bool *done)
{
    struct coloring *clr = alg_self(run);
    while (!*done && !alg_tick(alg_core_of(run))) CN_TRY(coloring_phase(run, clr, done));
    return CN_OK;
}

static const struct func_column coloring_cols[] = {ALG_COL("node", FMT_TAG_NODE, false),
                                                   ALG_COL("color", FMT_TAG_INTEGER, false)};
const struct alg_desc alg_coloring = {"coloring",
                                      1,
                                      ALG_EXACT | ALG_SIMPLE_VIEW,
                                      coloring_cols,
                                      2,
                                      sizeof(struct coloring),
                                      coloring_plan,
                                      coloring_start,
                                      coloring_step};

/* triangle_count and local_clustering: for u, mark N(u); for each v > u in N(u), each w > v in N(v) that is marked
 * closes the triangle u < v < w, counted once and added to all three. */

enum : uint8_t { TRI_MARK, TRI_OUTER, TRI_INNER, TRI_EMIT };

struct triangles {
    struct pc_array count;
    struct pc_array mark; /* u + 1 for the neighbours of the current u */
    struct alg_edge_iter outer, inner;
    uint64_t u, v;
    uint8_t phase;
    bool clustering, opened;
};

static cn_status triangle_plan(struct alg_run *run, struct alg_estimate *out)
{
    return no_options(run, out, 16, false);
}

static cn_status clustering_plan(struct alg_run *run, struct alg_estimate *out)
{
    ((struct triangles *)alg_self(run))->clustering = true;
    return no_options(run, out, 16, false);
}

static cn_status triangle_start(struct alg_run *run)
{
    struct triangles *tri = alg_self(run);
    uint64_t n = alg_node_count(run);
    CN_TRY(alg_state_array(run, &tri->count, n, 8, false));
    return alg_state_array(run, &tri->mark, n, 8, false);
}

static cn_status triangle_emit(struct alg_run *run, struct triangles *tris)
{
    struct alg_core *core = alg_core_of(run);
    uint64_t tri = 0;
    CN_TRY(alg_get_u64(&tris->count, tris->u, &tri));
    val_ref row[2] = {{0}, alg_int_value((int64_t)tri)};
    if (tris->clustering) {
        uint64_t deg = 0;
        CN_TRY(simple_degree(core, tris->u, &deg));
        double pairs = (double)deg * (double)(deg - 1);
        row[1] = alg_float_value(deg < 2 ? 0.0 : 2.0 * (double)tri / pairs);
    }
    CN_TRY(alg_node_value(core, tris->u, &row[0]));
    tris->u++;
    tris->phase = TRI_MARK;
    ALG_EMIT(run, row, 2);
    return CN_OK;
}

static cn_status triangle_phase(struct alg_run *run, struct triangles *tri, bool *done)
{
    const struct alg_core *core = alg_core_of(run);
    if (tri->u == core->n_nodes) {
        *done = true;
        return CN_OK;
    }
    struct alg_edge edge;
    switch (tri->phase) {
    case TRI_MARK: {
        if (!tri->opened) {
            CN_TRY(alg_edges_open(run, &tri->outer, tri->u, ALG_DIR_BOTH));
            tri->opened = true;
        }
        cn_status status = alg_edges_next(&tri->outer, nullptr, &edge);
        if (status == CN_EOF) {
            alg_edges_close(&tri->outer);
            CN_TRY(alg_edges_open(run, &tri->outer, tri->u, ALG_DIR_BOTH));
            tri->phase = TRI_OUTER;
            return CN_OK;
        }
        CN_TRY(status);
        return alg_set_u64(&tri->mark, edge.dst, tri->u + 1);
    }
    case TRI_OUTER: {
        cn_status status = alg_edges_next(&tri->outer, nullptr, &edge);
        if (status == CN_EOF) {
            alg_edges_close(&tri->outer);
            tri->opened = false;
            tri->phase = TRI_EMIT;
            return CN_OK;
        }
        CN_TRY(status);
        if (edge.dst <= tri->u) return CN_OK;
        tri->v = edge.dst;
        CN_TRY(alg_edges_open(run, &tri->inner, tri->v, ALG_DIR_BOTH));
        tri->phase = TRI_INNER;
        return CN_OK;
    }
    case TRI_INNER: {
        cn_status status = alg_edges_next(&tri->inner, nullptr, &edge);
        if (status == CN_EOF) {
            alg_edges_close(&tri->inner);
            tri->phase = TRI_OUTER;
            return CN_OK;
        }
        CN_TRY(status);
        uint64_t mark = 0;
        if (edge.dst <= tri->v) return CN_OK;
        CN_TRY(alg_get_u64(&tri->mark, edge.dst, &mark));
        if (mark != tri->u + 1) return CN_OK;
        CN_TRY(kcore_add(&tri->count, tri->u, 1));
        CN_TRY(kcore_add(&tri->count, tri->v, 1));
        return kcore_add(&tri->count, edge.dst, 1);
    }
    default: return triangle_emit(run, tri);
    }
}

static cn_status triangle_step(struct alg_run *run, struct sch_wait_desc *, bool *done)
{
    struct triangles *tri = alg_self(run);
    while (!*done && !alg_tick(alg_core_of(run))) CN_TRY(triangle_phase(run, tri, done));
    return CN_OK;
}

static const struct func_column triangle_cols[] = {ALG_COL("node", FMT_TAG_NODE, false),
                                                   ALG_COL("triangles", FMT_TAG_INTEGER, false)};
static const struct func_column clustering_cols[] = {ALG_COL("node", FMT_TAG_NODE, false),
                                                     ALG_COL("coefficient", FMT_TAG_FLOAT, false)};
const struct alg_desc alg_triangle_count = {"triangle_count",
                                            1,
                                            ALG_EXACT | ALG_SIMPLE_VIEW,
                                            triangle_cols,
                                            2,
                                            sizeof(struct triangles),
                                            triangle_plan,
                                            triangle_start,
                                            triangle_step};
const struct alg_desc alg_local_clustering = {"local_clustering",
                                              1,
                                              ALG_EXACT | ALG_SIMPLE_VIEW,
                                              clustering_cols,
                                              2,
                                              sizeof(struct triangles),
                                              clustering_plan,
                                              triangle_start,
                                              triangle_step};
