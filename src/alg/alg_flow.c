/* max_flow and min_cut by FIFO push-relabel, matching_bipartite by Hopcroft-Karp, matching_general by Edmonds. */
#include <stdio.h>

#include "alg_internal.h"

/* An amount: an exact 128-bit count of 10^-scale units, or float64 when any capacity is a float. */
struct amount {
    __int128 i;
    double f;
};

struct flow_rel {
    uint64_t u, v; /* ranks */
    uint64_t type, rel_id;
    struct amount cap, flow;
    int64_t scale; /* the capacity's own decimal scale until the graph's common one applies */
};

struct flow_arc {
    uint64_t ord;
    uint64_t other;
    uint8_t reverse; /* 1: the arc runs against the relationship */
    uint8_t pad[7];
};

/* Building: one scan of the view into rel records and sorted arc records. */
enum : uint8_t { BUILD_SCAN, BUILD_SCALE, BUILD_SORT, BUILD_READ, BUILD_DONE };
enum : uint32_t { ARC_KEY = 17 };

struct flow_graph {
    struct pc_array rels, arcs, off;
    struct sorter sort;
    struct alg_edge_iter it;
    uint64_t first_ord, n_rels, n_arcs, next_node, scaled; /* ordinals run from first_ord to n_rels */
    int64_t scale; /* the largest decimal scale: every exact amount counts 10^-scale units */
    __int128 total;
    uint8_t phase;
    bool by_neighbour; /* arcs per node by (neighbour, ordinal) instead of ordinal */
    bool floats;
    uint8_t text[64];
};

/* Below this every sum of capacities, and so every excess, stays exact. */
static const __int128 amount_max = (__int128)1 << 126;

struct digit_sink {
    struct val_sink base;
    uint8_t *ptr;
    uint32_t len, cap;
};

static cn_status digit_write(struct val_sink *sink, const uint8_t *bytes, uint32_t n)
{
    struct digit_sink *digits = (struct digit_sink *)sink;
    if (n > digits->cap - digits->len) return CN_ERR_ARGUMENT;
    memcpy(digits->ptr + digits->len, bytes, n);
    digits->len += n;
    return CN_OK;
}

static bool times_ten(__int128 *value, int64_t times)
{
    for (int64_t i = 0; i < times; i++)
        if (__builtin_mul_overflow(*value, 10, value) || *value > amount_max) return false;
    return true;
}

/* A decimal capacity as a count of 10^-scale units, trailing zeros dropped. */
static cn_status decimal_units(struct alg_core *core, struct flow_graph *graph, const struct alg_edge *edge,
                               struct amount *out, int64_t *scale)
{
    bool negative = false;
    struct digit_sink digits = {{digit_write}, graph->text, 0, sizeof graph->text};
    cn_status status = val_dec_digits(&edge->weight, &negative, scale, &digits.base);
    while (status == CN_OK && *scale > 0 && digits.len > 1 && graph->text[digits.len - 1] == '0') {
        digits.len--;
        (*scale)--;
    }
    __int128 units = 0;
    for (uint32_t i = 0; status == CN_OK && i < digits.len; i++)
        if (!times_ten(&units, 1) || __builtin_add_overflow(units, graph->text[i] - '0', &units))
            status = CN_ERR_ARGUMENT;
    if (status == CN_OK && *scale < 0 && !times_ten(&units, -*scale)) status = CN_ERR_ARGUMENT;
    if (status != CN_OK || units > amount_max)
        return alg_fail(core, CN_ERR_ARGUMENT, "relationship %llu: decimal capacity beyond 2^126 units",
                        (unsigned long long)edge->rel_id);
    if (*scale < 0) *scale = 0;
    out->i = negative ? -units : units;
    return CN_OK;
}

uint64_t alg_flow_first_ord;

static cn_status graph_open(struct alg_run *run, struct flow_graph *graph)
{
    graph->first_ord = graph->n_rels = graph->scaled = alg_flow_first_ord;
    const struct sort_spec spec = {.slabs = ALG_SORT_SLABS, .prefix_len = ARC_KEY, .limit = UINT64_MAX};
    CN_TRY(alg_state_array(run, &graph->rels, 0, sizeof(struct flow_rel), true));
    CN_TRY(alg_state_array(run, &graph->arcs, 0, sizeof(struct flow_arc), true));
    CN_TRY(alg_state_array(run, &graph->off, alg_node_count(run) + 1, 8, true));
    CN_TRY(alg_state_sorter(run, &graph->sort, &spec));
    return alg_edges_open(run, &graph->it, UINT64_MAX, ALG_DIR_OUT);
}

static cn_status arc_add(struct alg_core *core, struct flow_graph *graph, uint64_t node, uint64_t other, uint64_t ord,
                         uint8_t reverse)
{
    uint8_t key[ARC_KEY], payload[8];
    alg_be64(key, node);
    alg_be64(key + 8, graph->by_neighbour ? other : ord);
    key[16] = reverse;
    memcpy(payload, graph->by_neighbour ? &ord : &other, 8);
    return alg_sort_add(core, &graph->sort, key, ARC_KEY, payload, 8);
}

// Integers and decimals stay exact; a float capacity puts the whole graph in float64, decimals rounded to it.
static cn_status capacity(struct alg_core *core, struct flow_graph *graph, const struct alg_edge *edge,
                          struct flow_rel *rel)
{
    rel->cap = (struct amount){.i = 1, .f = 1.0};
    if (edge->weight.tag == FMT_TAG_NULL) return CN_OK;
    double flow = 0;
    CN_TRY(alg_weight_checked(core, edge, ALG_W_NONNEG, &flow));
    rel->cap.f = flow;
    if (edge->weight.tag == FMT_TAG_INTEGER) {
        rel->cap.i = edge->weight.u.i;
    } else if (edge->weight.tag == FMT_TAG_DECIMAL) {
        CN_TRY(decimal_units(core, graph, edge, &rel->cap, &rel->scale));
        if (rel->scale > graph->scale) graph->scale = rel->scale;
    } else {
        graph->floats = true;
    }
    return CN_OK;
}

/* One relationship's capacity to the common scale; the total bounds every excess. */
static cn_status scale_step(struct alg_core *core, struct flow_graph *graph)
{
    struct flow_rel rel;
    CN_TRY(alg_get(&graph->rels, graph->scaled, &rel));
    if (!times_ten(&rel.cap.i, graph->scale - rel.scale) ||
        __builtin_add_overflow(graph->total, rel.cap.i, &graph->total) || graph->total > amount_max)
        return alg_fail(core, CN_ERR_ARGUMENT, "the capacities add up past 2^126 units of 10^-%lld",
                        (long long)graph->scale);
    rel.scale = graph->scale;
    return alg_set(&graph->rels, graph->scaled++, &rel);
}

/* One step of the build; *ready once the arcs and offsets are in place. */
static cn_status graph_step(struct alg_run *run, struct flow_graph *graph, bool *ready)
{
    struct alg_core *core = alg_core_of(run);
    *ready = false;
    if (graph->phase == BUILD_SCAN) {
        struct alg_edge edge;
        cn_status status = alg_edges_next(&graph->it, nullptr, &edge);
        if (status == CN_EOF) {
            alg_edges_close(&graph->it);
            graph->phase = graph->floats ? BUILD_SORT : BUILD_SCALE;
            return CN_OK;
        }
        CN_TRY(status);
        uint64_t ids[4];
        alg_edges_rel(&graph->it, ids);
        struct flow_rel rel = {.u = edge.src, .v = edge.dst, .type = ids[1], .rel_id = ids[3]};
        CN_TRY(capacity(core, graph, &edge, &rel));
        uint64_t ord = graph->n_rels++;
        CN_TRY(alg_set(&graph->rels, ord, &rel));
        if (edge.src == edge.dst && !graph->by_neighbour) return CN_OK;
        CN_TRY(arc_add(core, graph, edge.src, edge.dst, ord, 0));
        return arc_add(core, graph, edge.dst, edge.src, ord, 1);
    }
    if (graph->phase == BUILD_SCALE) {
        if (graph->scaled == graph->n_rels) {
            graph->phase = BUILD_SORT;
            return CN_OK;
        }
        return scale_step(core, graph);
    }
    if (graph->phase == BUILD_SORT) {
        bool done = false;
        CN_TRY(sort_finish_step(&graph->sort, &done));
        if (done) graph->phase = BUILD_READ;
        return CN_OK;
    }
    if (graph->phase == BUILD_READ) {
        cn_slice key, payload;
        cn_status status = sort_next(&graph->sort, &key, &payload);
        uint64_t node = status == CN_EOF ? core->n_nodes : alg_rd_be64(key.ptr);
        if (status != CN_EOF) CN_TRY(status);
        while (graph->next_node <= node && graph->next_node <= core->n_nodes)
            CN_TRY(alg_set_u64(&graph->off, graph->next_node++, graph->n_arcs));
        if (status == CN_EOF) {
            alg_state_close(run, &graph->sort);
            graph->phase = BUILD_DONE;
            *ready = true;
            return CN_OK;
        }
        uint64_t second = alg_rd_be64(key.ptr + 8), third = 0;
        memcpy(&third, payload.ptr, 8);
        struct flow_arc arc = {.ord = graph->by_neighbour ? third : second,
                               .other = graph->by_neighbour ? second : third,
                               .reverse = key.ptr[16]};
        return alg_set(&graph->arcs, graph->n_arcs++, &arc);
    }
    *ready = true;
    return CN_OK;
}

static cn_status arc_range(struct flow_graph *graph, uint64_t node, uint64_t *low, uint64_t *high)
{
    CN_TRY(alg_get_u64(&graph->off, node, low));
    return alg_get_u64(&graph->off, node + 1, high);
}

static cn_status rel_value(struct alg_core *core, const struct flow_rel *rel, val_ref *out)
{
    uint64_t ids[4] = {0, rel->type, 0, rel->rel_id};
    CN_TRY(alg_core_id(core, rel->u, &ids[0]));
    CN_TRY(alg_core_id(core, rel->v, &ids[2]));
    *out = alg_rel_value(core, ids);
    return CN_OK;
}

/* Amounts. */

static bool amt_pos(bool floats, struct amount lhs)
{
    return floats ? lhs.f > 0.0 : lhs.i > 0;
}

static struct amount amt_sub(struct amount lhs, struct amount rhs)
{
    return (struct amount){lhs.i - rhs.i, lhs.f - rhs.f};
}

static struct amount amt_add(struct amount lhs, struct amount rhs)
{
    return (struct amount){lhs.i + rhs.i, lhs.f + rhs.f};
}

static struct amount amt_min(bool floats, struct amount lhs, struct amount rhs)
{
    return (floats ? lhs.f <= rhs.f : lhs.i <= rhs.i) ? lhs : rhs;
}

/* max_flow and min_cut. */

struct flow_node {
    uint64_t height, cur;
    struct amount excess;
    bool queued;
    uint8_t pad[15];
};

enum : uint8_t { FLOW_BUILD, FLOW_INIT, FLOW_RUN, FLOW_EMIT, FLOW_CUT_SEARCH, FLOW_CUT_EMIT };

struct max_flow {
    struct flow_graph g;
    struct pc_array node;
    struct pc_queue queue;
    struct pc_array seen; /* min_cut: 1 on the source side */
    uint64_t source, target, target_id, cur, at, lo, hi, min_height;
    uint8_t phase;
    bool cut, relabelling, cut_open;
};

static cn_status flow_plan_common(struct alg_run *run, struct alg_estimate *out, bool cut)
{
    struct alg_core *core = alg_core_of(run);
    struct max_flow *flow = alg_self(run);
    flow->cut = cut;
    static const char *const names[] = {"target"};
    CN_TRY(alg_opts_check(core, names, 1));
    uint64_t n = 0;
    CN_TRY(alg_opt_ids(core, "target", &n));
    if (n != 1 || core->all_sources || core->n_sources != 1)
        return alg_fail(core, CN_ERR_ARGUMENT, "%s needs one source and one target", core->desc->name);
    if (core->args.dir != ALG_DIR_OUT)
        return alg_fail(core, CN_ERR_ARGUMENT, "%s follows relationships outward", core->desc->name);
    out->state_bytes = (sizeof(struct flow_rel) + 2 * sizeof(struct flow_arc)) * core->est_rels +
                       (sizeof(struct flow_node) + 16) * core->est_nodes;
    out->temp_bytes = 2ull * (ARC_KEY + 16) * core->est_rels;
    out->page_reads_per_pass = core->est_rels;
    out->passes = UINT64_MAX;
    out->rows_lo = cut ? 0 : 1;
    return CN_OK;
}

static cn_status max_flow_plan(struct alg_run *run, struct alg_estimate *out)
{
    return flow_plan_common(run, out, false);
}

static cn_status min_cut_plan(struct alg_run *run, struct alg_estimate *out)
{
    return flow_plan_common(run, out, true);
}

static cn_status max_flow_start(struct alg_run *run)
{
    struct alg_core *core = alg_core_of(run);
    struct max_flow *flow = alg_self(run);
    CN_TRY(alg_source_rank(core, 0, &flow->source));
    CN_TRY(alg_id_at(&core->targets, 0, &flow->target_id));
    cn_status status = alg_core_rank(core, flow->target_id, &flow->target);
    if (status == CN_ERR_NOT_FOUND)
        return alg_fail(core, CN_ERR_ARGUMENT, "node %llu is not in the graph view",
                        (unsigned long long)flow->target_id);
    CN_TRY(status);
    if (flow->source == flow->target) return alg_fail(core, CN_ERR_ARGUMENT, "the source is the target");
    CN_TRY(alg_state_array(run, &flow->node, core->n_nodes, sizeof(struct flow_node), false));
    CN_TRY(alg_state_queue(run, &flow->queue, 8));
    return graph_open(run, &flow->g);
}

static cn_status flow_enqueue(struct max_flow *flow, uint64_t rank, struct flow_node *n)
{
    if (n->queued || rank == flow->source || rank == flow->target) return CN_OK;
    n->queued = true;
    return pc_queue_push(&flow->queue, &rank);
}

/* Moves amount along an arc from `from` to its other end. */
static cn_status flow_push(struct max_flow *flow, struct flow_node *fnode, const struct flow_arc *arc,
                           struct amount amount)
{
    struct flow_rel rel;
    struct flow_node dest;
    CN_TRY(alg_get(&flow->g.rels, arc->ord, &rel));
    rel.flow = arc->reverse ? amt_sub(rel.flow, amount) : amt_add(rel.flow, amount);
    CN_TRY(alg_set(&flow->g.rels, arc->ord, &rel));
    fnode->excess = amt_sub(fnode->excess, amount);
    CN_TRY(alg_get(&flow->node, arc->other, &dest));
    dest.excess = amt_add(dest.excess, amount);
    CN_TRY(flow_enqueue(flow, arc->other, &dest));
    return alg_set(&flow->node, arc->other, &dest);
}

static cn_status residual(struct max_flow *flow, const struct flow_arc *arc, struct amount *out)
{
    struct flow_rel rel;
    CN_TRY(alg_get(&flow->g.rels, arc->ord, &rel));
    *out = arc->reverse ? rel.flow : amt_sub(rel.cap, rel.flow);
    return CN_OK;
}

/* Saturates every arc out of the source, one arc per call. */
static cn_status flow_init(struct max_flow *flow)
{
    if (flow->at == flow->hi) {
        flow->phase = FLOW_RUN;
        return CN_OK;
    }
    struct flow_arc arc;
    struct flow_node src;
    struct amount res;
    CN_TRY(alg_get(&flow->g.arcs, flow->at++, &arc));
    CN_TRY(residual(flow, &arc, &res));
    if (arc.reverse || !amt_pos(flow->g.floats, res)) return CN_OK;
    CN_TRY(alg_get(&flow->node, flow->source, &src));
    CN_TRY(flow_push(flow, &src, &arc, res));
    return alg_set(&flow->node, flow->source, &src);
}

/* One arc of discharging the current node, or of its relabel scan. */
static cn_status flow_discharge(struct max_flow *flow)
{
    struct flow_node n;
    if (flow->cur == UINT64_MAX) {
        cn_status status = pc_queue_pop(&flow->queue, &flow->cur);
        if (status == CN_EOF) {
            flow->phase = flow->cut ? FLOW_CUT_SEARCH : FLOW_EMIT;
            return CN_OK;
        }
        CN_TRY(status);
        CN_TRY(alg_get(&flow->node, flow->cur, &n));
        n.queued = false;
        CN_TRY(alg_set(&flow->node, flow->cur, &n));
        CN_TRY(arc_range(&flow->g, flow->cur, &flow->lo, &flow->hi));
        return CN_OK;
    }
    CN_TRY(alg_get(&flow->node, flow->cur, &n));
    if (!amt_pos(flow->g.floats, n.excess)) {
        flow->cur = UINT64_MAX;
        return CN_OK;
    }
    if (flow->relabelling) {
        if (n.cur == flow->hi - flow->lo) {
            n.height = flow->min_height + 1;
            n.cur = 0;
            flow->relabelling = false;
            return alg_set(&flow->node, flow->cur, &n);
        }
        struct flow_arc arc;
        struct flow_node dest;
        struct amount res;
        CN_TRY(alg_get(&flow->g.arcs, flow->lo + n.cur, &arc));
        CN_TRY(residual(flow, &arc, &res));
        if (amt_pos(flow->g.floats, res)) {
            CN_TRY(alg_get(&flow->node, arc.other, &dest));
            if (dest.height < flow->min_height) flow->min_height = dest.height;
        }
        n.cur++;
        return alg_set(&flow->node, flow->cur, &n);
    }
    if (n.cur == flow->hi - flow->lo) {
        flow->relabelling = true;
        flow->min_height = UINT64_MAX - 1;
        n.cur = 0;
        return alg_set(&flow->node, flow->cur, &n);
    }
    struct flow_arc arc;
    struct flow_node dest;
    struct amount res;
    CN_TRY(alg_get(&flow->g.arcs, flow->lo + n.cur, &arc));
    CN_TRY(residual(flow, &arc, &res));
    CN_TRY(alg_get(&flow->node, arc.other, &dest));
    if (amt_pos(flow->g.floats, res) && n.height == dest.height + 1) {
        CN_TRY(flow_push(flow, &n, &arc, amt_min(flow->g.floats, n.excess, res)));
        if (!amt_pos(flow->g.floats, n.excess)) return alg_set(&flow->node, flow->cur, &n);
    }
    n.cur++;
    return alg_set(&flow->node, flow->cur, &n);
}

/* The target has no 128-bit division: long division by 10 over 32-bit pieces. Returns the remainder. */
static uint32_t div10(unsigned __int128 *value)
{
    uint64_t rem = 0;
    unsigned __int128 quot = 0;
    for (int shift = 96; shift >= 0; shift -= 32) {
        uint64_t piece = rem << 32 | ((uint64_t)(*value >> shift) & 0xffffffffu);
        quot |= (unsigned __int128)(piece / 10) << shift;
        rem = piece % 10;
    }
    *value = quot;
    return (uint32_t)rem;
}

/* An exact amount past int64 or with a scale is a decimal, its encoding in the graph's text buffer. */
static cn_status amount_value(struct flow_graph *graph, struct amount lhs, val_ref *out)
{
    if (graph->floats) {
        *out = alg_float_value(lhs.f);
        return CN_OK;
    }
    if (graph->scale == 0 && lhs.i <= INT64_MAX) {
        *out = alg_int_value((int64_t)lhs.i);
        return CN_OK;
    }
    char text[64];
    uint32_t n = 0;
    char digits[48];
    for (unsigned __int128 rest = (unsigned __int128)lhs.i; n == 0 || rest > 0;)
        digits[n++] = (char)('0' + div10(&rest));
    for (uint32_t i = 0; i < n; i++) text[i] = digits[n - 1 - i];
    int len = snprintf(text + n, sizeof text - n, "E-%lld", (long long)graph->scale);
    const cn_slice bytes = {(const uint8_t *)text, n + (uint32_t)len};
    const struct base_src src = base_src_slice(&bytes);
    struct digit_sink enc = {{digit_write}, graph->text, 0, sizeof graph->text};
    CN_TRY(val_dec_parse(&src, &enc.base));
    base_cursor cur = {graph->text, graph->text + enc.len};
    bool decoded = val_decode(&cur, out);
    CN_ASSERT(decoded);
    return CN_OK;
}

/* min_cut: the source side is what the residual graph reaches; cut rows are the relationships leaving it. */
static cn_status cut_search(struct max_flow *flow)
{
    if (flow->cur == UINT64_MAX) {
        cn_status status = pc_queue_pop(&flow->queue, &flow->cur);
        if (status == CN_EOF) {
            flow->phase = FLOW_CUT_EMIT;
            flow->at = flow->g.first_ord;
            return CN_OK;
        }
        CN_TRY(status);
        CN_TRY(arc_range(&flow->g, flow->cur, &flow->lo, &flow->hi));
        flow->at = flow->lo;
        return CN_OK;
    }
    if (flow->at == flow->hi) {
        flow->cur = UINT64_MAX;
        return CN_OK;
    }
    struct flow_arc arc;
    struct amount res;
    uint64_t seen = 0;
    CN_TRY(alg_get(&flow->g.arcs, flow->at++, &arc));
    CN_TRY(residual(flow, &arc, &res));
    CN_TRY(alg_get_u64(&flow->seen, arc.other, &seen));
    if (seen != 0 || !amt_pos(flow->g.floats, res)) return CN_OK;
    CN_TRY(alg_set_u64(&flow->seen, arc.other, 1));
    return pc_queue_push(&flow->queue, &arc.other);
}

static cn_status flow_phase(struct alg_run *run, struct max_flow *flow, bool *done)
{
    struct alg_core *core = alg_core_of(run);
    switch (flow->phase) {
    case FLOW_BUILD: {
        bool ready = false;
        CN_TRY(graph_step(run, &flow->g, &ready));
        if (!ready) return CN_OK;
        struct flow_node src = {.height = core->n_nodes};
        CN_TRY(alg_set(&flow->node, flow->source, &src));
        CN_TRY(arc_range(&flow->g, flow->source, &flow->at, &flow->hi));
        flow->cur = UINT64_MAX;
        flow->phase = FLOW_INIT;
        return CN_OK;
    }
    case FLOW_INIT: return flow_init(flow);
    case FLOW_RUN: return flow_discharge(flow);
    case FLOW_EMIT: {
        struct flow_node tnode;
        CN_TRY(alg_get(&flow->node, flow->target, &tnode));
        val_ref row[1];
        CN_TRY(amount_value(&flow->g, tnode.excess, row));
        *done = true;
        ALG_EMIT(run, row, 1);
        return CN_OK;
    }
    case FLOW_CUT_SEARCH:
        if (!flow->cut_open) {
            flow->cut_open = true;
            alg_state_close(run, &flow->queue);
            CN_TRY(alg_state_array(run, &flow->seen, core->n_nodes, 8, false));
            CN_TRY(alg_state_queue(run, &flow->queue, 8));
            CN_TRY(alg_set_u64(&flow->seen, flow->source, 1));
            CN_TRY(pc_queue_push(&flow->queue, &flow->source));
            flow->cur = UINT64_MAX;
            return CN_OK;
        }
        return cut_search(flow);
    default: {
        if (flow->at == flow->g.n_rels) {
            *done = true;
            return CN_OK;
        }
        struct flow_rel rel;
        uint64_t in_u = 0, in_v = 0;
        CN_TRY(alg_get(&flow->g.rels, flow->at++, &rel));
        CN_TRY(alg_get_u64(&flow->seen, rel.u, &in_u));
        CN_TRY(alg_get_u64(&flow->seen, rel.v, &in_v));
        if (in_u == 0 || in_v != 0) return CN_OK;
        val_ref row[1];
        CN_TRY(rel_value(core, &rel, &row[0]));
        ALG_EMIT(run, row, 1);
        return CN_OK;
    }
    }
}

static cn_status max_flow_step(struct alg_run *run, struct sch_wait_desc *, bool *done)
{
    struct max_flow *flow = alg_self(run);
    while (!*done && !alg_tick(alg_core_of(run))) CN_TRY(flow_phase(run, flow, done));
    return CN_OK;
}

static const struct func_column flow_cols[] = {ALG_COL("value", FMT_TAG_FLOAT, false)};
static const struct func_column cut_cols[] = {ALG_COL("relationship", FMT_TAG_RELATIONSHIP, false)};
const struct alg_desc alg_max_flow = {
    "max_flow", 1, ALG_EXACT, flow_cols, 1, sizeof(struct max_flow), max_flow_plan, max_flow_start, max_flow_step};
const struct alg_desc alg_min_cut = {
    "min_cut", 1, ALG_EXACT, cut_cols, 1, sizeof(struct max_flow), min_cut_plan, max_flow_start, max_flow_step};

/* matching_bipartite: sides by 2-colouring in id order, then Hopcroft-Karp phases with left nodes and neighbours in id
 * order; the arc taken to a neighbour is its smallest ordinal. */

struct match_node {
    uint64_t mate; /* rank + 1; 0 unmatched */
    uint64_t mate_ord;
    uint64_t dist;
    uint64_t cur;
    uint8_t color; /* 0 none, 1 left, 2 right */
    uint8_t pad[7];
};

enum : uint8_t { HK_BUILD, HK_COLOR, HK_BFS_SEED, HK_BFS, HK_DFS_ROOT, HK_DFS, HK_EMIT };
enum : uint64_t { HK_INF = UINT64_MAX };

struct matching {
    struct flow_graph g;
    struct pc_array node;
    struct pc_queue queue;
    struct pc_stack stack;
    uint64_t at, cur, lo, hi, nil_dist;
    uint8_t phase;
    bool found, queue_open;
};

// cppcheck-suppress constParameterCallback ; the alg_desc plan signature
static cn_status matching_plan(struct alg_run *run, struct alg_estimate *out)
{
    struct alg_core *core = alg_core_of(run);
    CN_TRY(alg_opts_check(core, nullptr, 0));
    out->state_bytes = (sizeof(struct flow_rel) + 2 * sizeof(struct flow_arc)) * core->est_rels +
                       sizeof(struct match_node) * core->est_nodes;
    out->temp_bytes = 2ull * (ARC_KEY + 16) * core->est_rels;
    out->page_reads_per_pass = core->est_rels;
    out->passes = UINT64_MAX;
    out->rows_lo = core->est_nodes / 2;
    out->resumable_mid_run = true;
    return CN_OK;
}

static cn_status matching_start(struct alg_run *run)
{
    struct matching *match = alg_self(run);
    match->g.by_neighbour = true;
    CN_TRY(alg_state_array(run, &match->node, alg_node_count(run), sizeof(struct match_node), true));
    return graph_open(run, &match->g);
}

static cn_status queue_fresh(struct alg_run *run, struct matching *match)
{
    if (match->queue_open) alg_state_close(run, &match->queue);
    match->queue_open = true;
    return alg_state_queue(run, &match->queue, 8);
}

/* Colouring: one arc per call, breadth first from each uncoloured node in rank order. */
static cn_status hk_color(struct alg_run *run, struct matching *match)
{
    struct alg_core *core = alg_core_of(run);
    struct match_node n;
    if (match->cur == UINT64_MAX) {
        cn_status status = pc_queue_pop(&match->queue, &match->cur);
        if (status == CN_EOF) {
            for (; match->at < core->n_nodes; match->at++) {
                CN_TRY(alg_get(&match->node, match->at, &n));
                if (n.color != 0) continue;
                n.color = 1;
                CN_TRY(alg_set(&match->node, match->at, &n));
                return pc_queue_push(&match->queue, &match->at);
            }
            match->phase = HK_BFS_SEED;
            match->at = 0;
            alg_state_close(run, &match->queue);
            match->queue_open = false;
            return CN_OK;
        }
        CN_TRY(status);
        CN_TRY(arc_range(&match->g, match->cur, &match->lo, &match->hi));
        return CN_OK;
    }
    if (match->lo == match->hi) {
        match->cur = UINT64_MAX;
        return CN_OK;
    }
    struct flow_arc arc;
    struct match_node other;
    CN_TRY(alg_get(&match->g.arcs, match->lo++, &arc));
    CN_TRY(alg_get(&match->node, match->cur, &n));
    CN_TRY(alg_get(&match->node, arc.other, &other));
    if (other.color == n.color) {
        uint64_t id = 0;
        CN_TRY(alg_core_id(core, match->cur, &id));
        return alg_fail(core, CN_ERR_ARGUMENT, "the graph is not bipartite: node %llu is on an odd cycle",
                        (unsigned long long)id);
    }
    if (other.color != 0) return CN_OK;
    other.color = (uint8_t)(3 - n.color);
    CN_TRY(alg_set(&match->node, arc.other, &other));
    return pc_queue_push(&match->queue, &arc.other);
}

/* Layers from the free left nodes; nil_dist is the length of the shortest augmenting path. */
static cn_status hk_bfs(struct alg_run *run, struct matching *match)
{
    const struct alg_core *core = alg_core_of(run);
    struct match_node n;
    if (match->phase == HK_BFS_SEED) {
        if (!match->queue_open) return queue_fresh(run, match);
        if (match->at == core->n_nodes) {
            match->phase = HK_BFS;
            match->cur = UINT64_MAX;
            match->nil_dist = HK_INF;
            return CN_OK;
        }
        CN_TRY(alg_get(&match->node, match->at, &n));
        n.dist = n.color == 1 && n.mate == 0 ? 0 : HK_INF;
        n.cur = 0;
        CN_TRY(alg_set(&match->node, match->at, &n));
        if (n.dist == 0) CN_TRY(pc_queue_push(&match->queue, &match->at));
        match->at++;
        return CN_OK;
    }
    if (match->cur == UINT64_MAX) {
        cn_status status = pc_queue_pop(&match->queue, &match->cur);
        if (status == CN_EOF) {
            match->phase = match->nil_dist == HK_INF ? HK_EMIT : HK_DFS_ROOT;
            match->at = 0;
            alg_state_close(run, &match->queue);
            match->queue_open = false;
            return match->phase == HK_EMIT ? CN_OK : alg_state_stack(run, &match->stack, 8);
        }
        CN_TRY(status);
        CN_TRY(arc_range(&match->g, match->cur, &match->lo, &match->hi));
        return CN_OK;
    }
    if (match->lo == match->hi) {
        match->cur = UINT64_MAX;
        return CN_OK;
    }
    struct flow_arc arc;
    struct match_node val, wgt;
    CN_TRY(alg_get(&match->g.arcs, match->lo++, &arc));
    CN_TRY(alg_get(&match->node, match->cur, &n));
    CN_TRY(alg_get(&match->node, arc.other, &val));
    if (val.mate == 0) {
        if (match->nil_dist == HK_INF) match->nil_dist = n.dist + 1;
        return CN_OK;
    }
    CN_TRY(alg_get(&match->node, val.mate - 1, &wgt));
    if (wgt.dist != HK_INF) return CN_OK;
    wgt.dist = n.dist + 1;
    CN_TRY(alg_set(&match->node, val.mate - 1, &wgt));
    uint64_t next = val.mate - 1;
    return pc_queue_push(&match->queue, &next);
}

/* Augments along the stack: each left node takes the arc it stands at. */
static cn_status hk_augment(struct matching *match)
{
    uint64_t vtx = 0;
    for (;;) {
        cn_status status = pc_stack_pop(&match->stack, &vtx);
        if (status == CN_EOF) return CN_OK;
        CN_TRY(status);
        struct match_node unode, vnode;
        struct flow_arc arc;
        uint64_t low = 0, high = 0;
        CN_TRY(alg_get(&match->node, vtx, &unode));
        CN_TRY(arc_range(&match->g, vtx, &low, &high));
        CN_TRY(alg_get(&match->g.arcs, low + unode.cur, &arc));
        CN_TRY(alg_get(&match->node, arc.other, &vnode));
        unode.mate = arc.other + 1;
        unode.mate_ord = arc.ord;
        vnode.mate = vtx + 1;
        vnode.mate_ord = arc.ord;
        CN_TRY(alg_set(&match->node, vtx, &unode));
        CN_TRY(alg_set(&match->node, arc.other, &vnode));
    }
}

/* Depth first in the layers, one arc per call. */
static cn_status hk_dfs(struct alg_run *run, struct matching *match)
{
    const struct alg_core *core = alg_core_of(run);
    struct match_node n;
    if (match->phase == HK_DFS_ROOT) {
        if (match->at == core->n_nodes) {
            // A phase is one unit; its stack is empty here and the next phase opens its own queue.
            alg_state_close(run, &match->stack);
            alg_unit_end(run);
            match->phase = HK_BFS_SEED;
            match->at = 0;
            return CN_OK;
        }
        uint64_t root = match->at++;
        CN_TRY(alg_get(&match->node, root, &n));
        if (n.color != 1 || n.mate != 0) return CN_OK;
        CN_TRY(pc_stack_push(&match->stack, &root));
        match->cur = root;
        match->phase = HK_DFS;
        return CN_OK;
    }
    CN_TRY(alg_get(&match->node, match->cur, &n));
    uint64_t low = 0, high = 0;
    CN_TRY(arc_range(&match->g, match->cur, &low, &high));
    if (low + n.cur == high) {
        // A dead end: drop it from the layers and resume its parent at the next arc.
        uint64_t top = 0;
        n.dist = HK_INF;
        CN_TRY(alg_set(&match->node, match->cur, &n));
        CN_TRY(pc_stack_pop(&match->stack, &top));
        cn_status status = pc_stack_pop(&match->stack, &match->cur);
        if (status == CN_EOF) {
            match->phase = HK_DFS_ROOT;
            return CN_OK;
        }
        CN_TRY(status);
        CN_TRY(pc_stack_push(&match->stack, &match->cur));
        CN_TRY(alg_get(&match->node, match->cur, &n));
        n.cur++;
        return alg_set(&match->node, match->cur, &n);
    }
    struct flow_arc arc;
    struct match_node val;
    CN_TRY(alg_get(&match->g.arcs, low + n.cur, &arc));
    CN_TRY(alg_get(&match->node, arc.other, &val));
    if (val.mate == 0) {
        if (n.dist + 1 == match->nil_dist) {
            CN_TRY(hk_augment(match));
            match->phase = HK_DFS_ROOT;
            return CN_OK;
        }
    } else {
        struct match_node wgt;
        CN_TRY(alg_get(&match->node, val.mate - 1, &wgt));
        if (wgt.dist == n.dist + 1) {
            match->cur = val.mate - 1;
            return pc_stack_push(&match->stack, &match->cur);
        }
    }
    n.cur++;
    return alg_set(&match->node, match->cur, &n);
}

static cn_status matching_phase(struct alg_run *run, struct matching *match, bool *done)
{
    struct alg_core *core = alg_core_of(run);
    switch (match->phase) {
    case HK_BUILD: {
        bool ready = false;
        CN_TRY(graph_step(run, &match->g, &ready));
        if (!ready) return CN_OK;
        match->phase = HK_COLOR;
        match->cur = UINT64_MAX;
        return queue_fresh(run, match);
    }
    case HK_COLOR: return hk_color(run, match);
    case HK_BFS_SEED:
    case HK_BFS: return hk_bfs(run, match);
    case HK_DFS_ROOT:
    case HK_DFS: return hk_dfs(run, match);
    default: {
        if (match->at == core->n_nodes) {
            *done = true;
            return CN_OK;
        }
        struct match_node n;
        CN_TRY(alg_get(&match->node, match->at++, &n));
        if (n.color != 1 || n.mate == 0) return CN_OK;
        struct flow_rel rel;
        CN_TRY(alg_get(&match->g.rels, n.mate_ord, &rel));
        val_ref row[1];
        CN_TRY(rel_value(core, &rel, &row[0]));
        ALG_EMIT(run, row, 1);
        return CN_OK;
    }
    }
}

static cn_status matching_step(struct alg_run *run, struct sch_wait_desc *, bool *done)
{
    struct matching *match = alg_self(run);
    while (!*done && !alg_tick(alg_core_of(run))) CN_TRY(matching_phase(run, match, done));
    return CN_OK;
}

static const struct func_column matching_cols[] = {ALG_COL("relationship", FMT_TAG_RELATIONSHIP, false)};
const struct alg_desc alg_matching_bipartite = {
    "matching_bipartite", 1, ALG_EXACT, matching_cols, 1, sizeof(struct matching), matching_plan, matching_start,
    matching_step};

/* matching_general: Edmonds' blossom search from each free root in rank order, over the same arcs. A node's tree
 * fields count only when its stamp is the current root's, so a search clears nothing; base reads as the node itself
 * otherwise. */

struct blossom_node {
    uint64_t mate, mate_ord;     /* mate: rank + 1, 0 unmatched */
    uint64_t parent, parent_ord; /* parent: rank + 1, 0 none */
    uint64_t base;
    uint64_t stamp, lca_mark, blossom_mark;
    bool used;
    uint8_t pad[7];
};

enum : uint8_t { MG_BUILD, MG_ROOT, MG_POP, MG_SCAN, MG_EMIT };

struct matching_general {
    struct flow_graph g;
    struct pc_array node, queue, touched; /* queue and touched hold ranks of the current search */
    uint64_t at, root, cur, lo, hi, q_head, q_tail, n_touched;
    uint64_t stamp, lca_stamp, blossom_stamp;
    uint8_t phase;
};

// cppcheck-suppress constParameterCallback ; the alg_desc plan signature
static cn_status general_plan(struct alg_run *run, struct alg_estimate *out)
{
    struct alg_core *core = alg_core_of(run);
    CN_TRY(alg_opts_check(core, nullptr, 0));
    out->state_bytes = (sizeof(struct flow_rel) + 2 * sizeof(struct flow_arc)) * core->est_rels +
                       (sizeof(struct blossom_node) + 16) * core->est_nodes;
    out->temp_bytes = 2ull * (ARC_KEY + 16) * core->est_rels;
    out->page_reads_per_pass = core->est_rels;
    out->passes = UINT64_MAX;
    out->rows_lo = 0;
    out->resumable_mid_run = true;
    return CN_OK;
}

static cn_status general_start(struct alg_run *run)
{
    struct matching_general *gen = alg_self(run);
    uint64_t n = alg_node_count(run);
    gen->g.by_neighbour = true;
    CN_TRY(alg_state_array(run, &gen->node, n, sizeof(struct blossom_node), true));
    CN_TRY(alg_state_array(run, &gen->queue, n, 8, false));
    CN_TRY(alg_state_array(run, &gen->touched, n, 8, false));
    return graph_open(run, &gen->g);
}

/* A node with its tree fields as the current search sees them. */
static cn_status bl_get(struct matching_general *gen, uint64_t rank, struct blossom_node *out)
{
    CN_TRY(alg_get(&gen->node, rank, out));
    if (out->stamp == gen->stamp) return CN_OK;
    out->parent = out->parent_ord = 0;
    out->base = rank;
    out->used = false;
    return CN_OK;
}

/* Writes a node, entering it in the current search the first time. */
static cn_status bl_set(struct matching_general *gen, uint64_t rank, struct blossom_node *node)
{
    if (node->stamp != gen->stamp) {
        node->stamp = gen->stamp;
        CN_TRY(alg_set_u64(&gen->touched, gen->n_touched++, rank));
    }
    return alg_set(&gen->node, rank, node);
}

static cn_status bl_push(struct matching_general *gen, uint64_t rank)
{
    return alg_set_u64(&gen->queue, gen->q_tail++, rank);
}

/* The base where the tree paths from the outer nodes first and second meet. */
static cn_status bl_lca(struct alg_core *core, struct matching_general *gen, uint64_t first, uint64_t second,
                        uint64_t *out)
{
    struct blossom_node n;
    gen->lca_stamp++;
    for (;;) {
        CN_TRY(bl_get(gen, first, &n));
        first = n.base;
        CN_TRY(bl_get(gen, first, &n));
        n.lca_mark = gen->lca_stamp;
        CN_TRY(bl_set(gen, first, &n));
        core->work++;
        if (n.mate == 0) break;
        CN_TRY(bl_get(gen, n.mate - 1, &n));
        first = n.parent - 1;
    }
    for (;;) {
        CN_TRY(bl_get(gen, second, &n));
        second = n.base;
        CN_TRY(bl_get(gen, second, &n));
        core->work++;
        if (n.lca_mark == gen->lca_stamp) {
            *out = second;
            return CN_OK;
        }
        CN_TRY(bl_get(gen, n.mate - 1, &n));
        second = n.parent - 1;
    }
}

static cn_status bl_mark_base(struct matching_general *gen, uint64_t rank)
{
    struct blossom_node n;
    CN_TRY(bl_get(gen, rank, &n));
    uint64_t base = n.base;
    CN_TRY(bl_get(gen, base, &n));
    n.blossom_mark = gen->blossom_stamp;
    return bl_set(gen, base, &n);
}

/* Walks down from an outer node to the base, pointing each outer node's parent across the blossom. */
static cn_status bl_mark_path(struct alg_core *core, struct matching_general *gen, uint64_t from, uint64_t base,
                              uint64_t across, uint64_t across_ord)
{
    for (;;) {
        struct blossom_node n, mate;
        CN_TRY(bl_get(gen, from, &n));
        if (n.base == base) return CN_OK;
        CN_TRY(bl_mark_base(gen, from));
        CN_TRY(bl_mark_base(gen, n.mate - 1));
        CN_TRY(bl_get(gen, from, &n));
        n.parent = across + 1;
        n.parent_ord = across_ord;
        CN_TRY(bl_set(gen, from, &n));
        across = n.mate - 1;
        CN_TRY(bl_get(gen, across, &mate));
        across_ord = mate.parent_ord;
        from = mate.parent - 1;
        core->work++;
    }
}

/* Contracts the blossom closed by the arc (vtx, other): every touched node whose base is in it takes the new base. */
static cn_status bl_contract(struct alg_core *core, struct matching_general *gen, uint64_t vtx, uint64_t other,
                             uint64_t ord)
{
    uint64_t base = 0;
    CN_TRY(bl_lca(core, gen, vtx, other, &base));
    gen->blossom_stamp++;
    CN_TRY(bl_mark_path(core, gen, vtx, base, other, ord));
    CN_TRY(bl_mark_path(core, gen, other, base, vtx, ord));
    for (uint64_t i = 0; i < gen->n_touched; i++) {
        uint64_t rank = 0;
        struct blossom_node n, inner;
        CN_TRY(alg_get_u64(&gen->touched, i, &rank));
        CN_TRY(bl_get(gen, rank, &n));
        CN_TRY(bl_get(gen, n.base, &inner));
        core->work++;
        if (inner.blossom_mark != gen->blossom_stamp) continue;
        CN_TRY(bl_get(gen, rank, &n));
        n.base = base;
        bool push = !n.used;
        n.used = true;
        CN_TRY(bl_set(gen, rank, &n));
        if (push) CN_TRY(bl_push(gen, rank));
    }
    return CN_OK;
}

/* Flips the path ending at the free node end; the matched pairs keep the ordinal of the arc between them. */
static cn_status bl_augment(struct matching_general *gen, uint64_t end)
{
    uint64_t vtx = end + 1;
    while (vtx != 0) {
        struct blossom_node n, par;
        CN_TRY(bl_get(gen, vtx - 1, &n));
        uint64_t prev = n.parent - 1, ord = n.parent_ord;
        CN_TRY(bl_get(gen, prev, &par));
        uint64_t next = par.mate;
        n.mate = prev + 1;
        n.mate_ord = ord;
        par.mate = vtx;
        par.mate_ord = ord;
        CN_TRY(bl_set(gen, vtx - 1, &n));
        CN_TRY(bl_set(gen, prev, &par));
        vtx = next;
    }
    return CN_OK;
}

/* One arc of the node being scanned. */
static cn_status bl_arc(struct alg_run *run, struct matching_general *gen)
{
    struct alg_core *core = alg_core_of(run);
    struct flow_arc arc;
    struct blossom_node n, other;
    CN_TRY(alg_get(&gen->g.arcs, gen->lo++, &arc));
    if (gen->lo == gen->hi) gen->phase = MG_POP;
    CN_TRY(bl_get(gen, gen->cur, &n));
    CN_TRY(bl_get(gen, arc.other, &other));
    if (n.base == other.base || n.mate == arc.other + 1) return CN_OK;
    bool outer = arc.other == gen->root;
    if (!outer && other.mate != 0) {
        struct blossom_node mate;
        CN_TRY(bl_get(gen, other.mate - 1, &mate));
        outer = mate.parent != 0;
    }
    if (outer) return bl_contract(core, gen, gen->cur, arc.other, arc.ord);
    if (other.parent != 0) return CN_OK;
    other.parent = gen->cur + 1;
    other.parent_ord = arc.ord;
    CN_TRY(bl_set(gen, arc.other, &other));
    if (other.mate == 0) {
        // One augmentation is one unit.
        CN_TRY(bl_augment(gen, arc.other));
        alg_unit_end(run);
        gen->phase = MG_ROOT;
        return CN_OK;
    }
    struct blossom_node mate;
    CN_TRY(bl_get(gen, other.mate - 1, &mate));
    mate.used = true;
    CN_TRY(bl_set(gen, other.mate - 1, &mate));
    return bl_push(gen, other.mate - 1);
}

static cn_status general_phase(struct alg_run *run, struct matching_general *gen, bool *done)
{
    struct alg_core *core = alg_core_of(run);
    struct blossom_node n;
    switch (gen->phase) {
    case MG_BUILD: {
        bool ready = false;
        CN_TRY(graph_step(run, &gen->g, &ready));
        if (ready) gen->phase = MG_ROOT;
        return CN_OK;
    }
    case MG_ROOT:
        // A root whose search fails never gains a path later, so one pass over the roots is enough.
        if (gen->at == core->n_nodes) {
            gen->phase = MG_EMIT;
            gen->at = 0;
            return CN_OK;
        }
        gen->root = gen->at++;
        CN_TRY(alg_get(&gen->node, gen->root, &n));
        if (n.mate != 0) return CN_OK;
        gen->stamp++;
        gen->q_head = gen->q_tail = gen->n_touched = 0;
        CN_TRY(bl_get(gen, gen->root, &n));
        n.used = true;
        CN_TRY(bl_set(gen, gen->root, &n));
        gen->phase = MG_POP;
        return bl_push(gen, gen->root);
    case MG_POP:
        if (gen->q_head == gen->q_tail) {
            gen->phase = MG_ROOT;
            return CN_OK;
        }
        CN_TRY(alg_get_u64(&gen->queue, gen->q_head++, &gen->cur));
        CN_TRY(arc_range(&gen->g, gen->cur, &gen->lo, &gen->hi));
        if (gen->lo < gen->hi) gen->phase = MG_SCAN;
        return CN_OK;
    case MG_SCAN: return bl_arc(run, gen);
    default: {
        if (gen->at == core->n_nodes) {
            *done = true;
            return CN_OK;
        }
        uint64_t rank = gen->at++;
        CN_TRY(alg_get(&gen->node, rank, &n));
        if (n.mate == 0 || n.mate - 1 < rank) return CN_OK;
        struct flow_rel rel;
        CN_TRY(alg_get(&gen->g.rels, n.mate_ord, &rel));
        val_ref row[1];
        CN_TRY(rel_value(core, &rel, &row[0]));
        ALG_EMIT(run, row, 1);
        return CN_OK;
    }
    }
}

static cn_status general_step(struct alg_run *run, struct sch_wait_desc *, bool *done)
{
    struct matching_general *gen = alg_self(run);
    while (!*done && !alg_tick(alg_core_of(run))) CN_TRY(general_phase(run, gen, done));
    return CN_OK;
}

const struct alg_desc alg_matching_general = {
    "matching_general", 1,           ALG_EXACT, matching_cols, 1, sizeof(struct matching_general), general_plan,
    general_start,      general_step};
