/* Traversals: bfs, khop, sssp, and the per-source family closeness, harmonic and apsp. */
#include <stdio.h>

#include "alg_internal.h"

/* bfs and khop: levels from the sources; rows of level L are unit L. */

enum : uint8_t { BFS_SEED, BFS_EMIT, BFS_EXPAND };

struct bfs {
    struct pc_array level; /* level + 1; 0 unvisited */
    struct pc_array order; /* ranks in visit order */
    struct alg_edge_iter it;
    uint64_t max_level, n_order, lo, hi, at, level_no;
    struct pc_array seeds;
    uint64_t n_seeds;
    uint8_t phase;
    bool it_open;
};

static cn_status bfs_plan_common(struct alg_run *run, struct alg_estimate *out, const char *opt, uint64_t def)
{
    struct alg_core *core = alg_core_of(run);
    struct bfs *bfs = alg_self(run);
    const char *names[] = {opt};
    CN_TRY(alg_opts_check(core, names, 1));
    CN_TRY(alg_opt_u64(core, opt, def, &bfs->max_level));
    out->state_bytes = 16 * core->est_nodes;
    out->page_reads_per_pass = core->est_rels;
    out->passes = 1;
    out->rows_lo = core->est_nodes;
    out->resumable_mid_run = true;
    return CN_OK;
}

static cn_status bfs_plan(struct alg_run *run, struct alg_estimate *out)
{
    return bfs_plan_common(run, out, "max_level", UINT64_MAX);
}

static cn_status khop_plan(struct alg_run *run, struct alg_estimate *out)
{
    return bfs_plan_common(run, out, "k", 1);
}

static cn_status bfs_start(struct alg_run *run)
{
    struct alg_core *core = alg_core_of(run);
    struct bfs *bfs = alg_self(run);
    uint64_t n = core->n_nodes;
    CN_TRY(alg_state_array(run, &bfs->level, n, 8, true));
    CN_TRY(alg_state_array(run, &bfs->order, n, 8, true));
    if (!core->all_sources) CN_TRY(alg_sources(run, &bfs->seeds, &bfs->n_seeds));
    bfs->phase = BFS_SEED;
    return CN_OK;
}

static cn_status bfs_visit(struct bfs *bfs, uint64_t rank, uint64_t level)
{
    CN_TRY(alg_set_u64(&bfs->level, rank, level + 1));
    return alg_set_u64(&bfs->order, bfs->n_order++, rank);
}

static cn_status bfs_step(struct alg_run *run, struct sch_wait_desc *wait, bool *done)
{
    struct alg_core *core = alg_core_of(run);
    struct bfs *bfs = alg_self(run);
    for (;;) {
        if (alg_tick(core)) return CN_OK;
        switch (bfs->phase) {
        case BFS_SEED:
            if (core->all_sources ? bfs->at < core->n_nodes : bfs->at < bfs->n_seeds) {
                uint64_t seed = bfs->at;
                if (!core->all_sources) CN_TRY(alg_get_u64(&bfs->seeds, bfs->at, &seed));
                CN_TRY(bfs_visit(bfs, seed, 0));
                bfs->at++;
                continue;
            }
            bfs->lo = 0;
            bfs->hi = bfs->n_order;
            bfs->at = 0;
            bfs->phase = BFS_EMIT;
            continue;
        case BFS_EMIT: {
            if (bfs->lo + bfs->at < bfs->hi) {
                uint64_t rank = 0;
                CN_TRY(alg_get_u64(&bfs->order, bfs->lo + bfs->at, &rank));
                val_ref row[2] = {{0}, alg_int_value((int64_t)bfs->level_no)};
                CN_TRY(alg_node_value(core, rank, &row[0]));
                bfs->at++;
                ALG_EMIT(run, row, 2);
                continue;
            }
            if (bfs->lo == bfs->hi || bfs->level_no >= bfs->max_level) {
                *done = true;
                return CN_OK;
            }
            bfs->at = bfs->lo;
            bfs->phase = BFS_EXPAND;
            continue;
        }
        default: {
            if (!bfs->it_open) {
                if (bfs->at == bfs->hi) {
                    alg_unit_end(run);
                    bfs->lo = bfs->hi;
                    bfs->hi = bfs->n_order;
                    bfs->at = 0;
                    bfs->level_no++;
                    bfs->phase = BFS_EMIT;
                    continue;
                }
                uint64_t rank = 0;
                CN_TRY(alg_get_u64(&bfs->order, bfs->at, &rank));
                CN_TRY(alg_edges_open(run, &bfs->it, rank, core->args.dir));
                bfs->it_open = true;
            }
            struct alg_edge edge;
            cn_status status = alg_edges_next(&bfs->it, wait, &edge);
            if (status == CN_EOF) {
                alg_edges_close(&bfs->it);
                bfs->it_open = false;
                bfs->at++;
                continue;
            }
            CN_TRY(status);
            uint64_t seen = 0;
            CN_TRY(alg_get_u64(&bfs->level, edge.dst, &seen));
            if (seen == 0) CN_TRY(bfs_visit(bfs, edge.dst, bfs->level_no + 1));
        }
        }
    }
}

static const struct func_column level_cols[] = {ALG_COL("node", FMT_TAG_NODE, false),
                                                ALG_COL("level", FMT_TAG_INTEGER, false)};

const struct alg_desc alg_bfs = {"bfs", 2, ALG_EXACT, level_cols, 2, sizeof(struct bfs), bfs_plan, bfs_start, bfs_step};
const struct alg_desc alg_khop = {"khop",    2,         ALG_EXACT, level_cols, 2, sizeof(struct bfs),
                                  khop_plan, bfs_start, bfs_step};

/* A Dijkstra queue entry: the non-negative distance's bits and the rank, big-endian, so memcmp is the order. */
static void pq_entry(uint8_t out[16], double dist, uint64_t rank)
{
    uint64_t bits = 0;
    memcpy(&bits, &dist, 8);
    alg_be64(out, bits);
    alg_be64(out + 8, rank);
}

static void pq_entry_read(const uint8_t bytes[16], double *dist, uint64_t *rank)
{
    uint64_t bits = alg_rd_be64(bytes);
    memcpy(dist, &bits, 8);
    *rank = alg_rd_be64(bytes + 8);
}

/* sssp: Dijkstra for non-negative weights, Bellman-Ford when a weight is negative; one unit. */

enum : uint8_t { SSSP_CHECK, SSSP_DIJKSTRA, SSSP_BF, SSSP_CYCLE, SSSP_EMIT };

struct sssp_elem {
    double dist;
    uint64_t pred; /* predecessor rank + 1; UINT64_MAX for the source; 0 unreached */
};

struct sssp {
    struct pc_array dist;
    struct pc_pq pq;
    struct alg_edge_iter it;
    uint64_t source, cur, at, round, last_changed;
    double cur_d;
    uint8_t phase;
    bool it_open, changed, negative;
};

// cppcheck-suppress constParameterCallback ; the alg_desc plan signature
static cn_status sssp_plan(struct alg_run *run, struct alg_estimate *out)
{
    struct alg_core *core = alg_core_of(run);
    CN_TRY(alg_opts_check(core, nullptr, 0));
    if (core->all_sources || core->n_sources != 1)
        return alg_fail(core, CN_ERR_ARGUMENT, "sssp needs exactly one source");
    out->state_bytes = 16 * core->est_nodes;
    out->page_reads_per_pass = core->est_rels;
    out->passes = 1;
    out->rows_lo = core->est_nodes;
    return CN_OK;
}

static cn_status sssp_start(struct alg_run *run)
{
    struct alg_core *core = alg_core_of(run);
    struct sssp *sssp = alg_self(run);
    CN_TRY(alg_source_rank(core, 0, &sssp->source));
    CN_TRY(alg_state_array(run, &sssp->dist, core->n_nodes, sizeof(struct sssp_elem), false));
    const struct sssp_elem src = {0.0, UINT64_MAX};
    CN_TRY(alg_set(&sssp->dist, sssp->source, &src));
    sssp->phase = core->args.weight_prop != 0 ? SSSP_CHECK : SSSP_DIJKSTRA;
    if (sssp->phase == SSSP_DIJKSTRA) {
        uint8_t entry[16];
        CN_TRY(alg_state_pq(run, &sssp->pq, 16));
        pq_entry(entry, 0.0, sssp->source);
        CN_TRY(pc_pq_push(&sssp->pq, entry));
    }
    return CN_OK;
}

/* Relaxes from -> to; ties go to the smaller predecessor. */
static cn_status sssp_relax(struct sssp *sssp, uint64_t from, double from_d, uint64_t dest, double wgt, bool *improved)
{
    *improved = false;
    if (dest == sssp->source || from == dest) return CN_OK;
    struct sssp_elem cur;
    CN_TRY(alg_get(&sssp->dist, dest, &cur));
    double next_d = from_d + wgt;
    if (cur.pred == 0 || next_d < cur.dist) {
        *improved = true;
        const struct sssp_elem next = {next_d, from + 1};
        return alg_set(&sssp->dist, dest, &next);
    }
    if (next_d == cur.dist && from + 1 < cur.pred) {
        const struct sssp_elem next = {next_d, from + 1};
        return alg_set(&sssp->dist, dest, &next);
    }
    return CN_OK;
}

static cn_status sssp_all_edges(struct alg_run *run, struct sssp *sssp)
{
    if (sssp->it_open) return CN_OK;
    sssp->it_open = true;
    return alg_edges_open(run, &sssp->it, UINT64_MAX, ALG_DIR_OUT);
}

static cn_status sssp_check(struct alg_run *run, struct sssp *sssp, struct sch_wait_desc *wait)
{
    struct alg_core *core = alg_core_of(run);
    CN_TRY(sssp_all_edges(run, sssp));
    struct alg_edge edge;
    cn_status status = alg_edges_next(&sssp->it, wait, &edge);
    if (status == CN_EOF) {
        alg_edges_close(&sssp->it);
        sssp->it_open = false;
        sssp->phase = sssp->negative ? SSSP_BF : SSSP_DIJKSTRA;
        if (!sssp->negative) {
            uint8_t entry[16];
            CN_TRY(alg_state_pq(run, &sssp->pq, 16));
            pq_entry(entry, 0.0, sssp->source);
            CN_TRY(pc_pq_push(&sssp->pq, entry));
        }
        return CN_OK;
    }
    CN_TRY(status);
    double wgt = 0;
    CN_TRY(alg_weight_checked(core, &edge, ALG_W_ANY, &wgt));
    if (wgt < 0) sssp->negative = true;
    return CN_OK;
}

static cn_status sssp_dijkstra(struct alg_run *run, struct sssp *sssp, struct sch_wait_desc *wait)
{
    struct alg_core *core = alg_core_of(run);
    if (!sssp->it_open) {
        uint8_t entry[16];
        cn_status status = pc_pq_pop_min(&sssp->pq, entry);
        if (status == CN_EOF) {
            alg_state_close(run, &sssp->pq);
            sssp->phase = SSSP_EMIT;
            sssp->at = 0;
            return CN_OK;
        }
        CN_TRY(status);
        pq_entry_read(entry, &sssp->cur_d, &sssp->cur);
        struct sssp_elem cur;
        CN_TRY(alg_get(&sssp->dist, sssp->cur, &cur));
        if (sssp->cur_d > cur.dist) return CN_OK;
        CN_TRY(alg_edges_open(run, &sssp->it, sssp->cur, core->args.dir));
        sssp->it_open = true;
    }
    struct alg_edge edge;
    cn_status status = alg_edges_next(&sssp->it, wait, &edge);
    if (status == CN_EOF) {
        alg_edges_close(&sssp->it);
        sssp->it_open = false;
        return CN_OK;
    }
    CN_TRY(status);
    double wgt = 0;
    CN_TRY(alg_weight_checked(core, &edge, ALG_W_NONNEG, &wgt));
    bool improved = false;
    CN_TRY(sssp_relax(sssp, sssp->cur, sssp->cur_d, edge.dst, wgt, &improved));
    if (!improved) return CN_OK;
    uint8_t entry[16];
    pq_entry(entry, sssp->cur_d + wgt, edge.dst);
    return pc_pq_push(&sssp->pq, entry);
}

/* One edge of a Bellman-Ford round over every relationship, in the run's direction. */
static cn_status sssp_bf_edge(struct sssp *sssp, uint64_t from, uint64_t dest, double wgt)
{
    struct sssp_elem elem;
    CN_TRY(alg_get(&sssp->dist, from, &elem));
    if (elem.pred == 0) return CN_OK;
    bool improved = false;
    CN_TRY(sssp_relax(sssp, from, elem.dist, dest, wgt, &improved));
    if (improved) {
        sssp->changed = true;
        sssp->last_changed = dest;
    }
    return CN_OK;
}

static cn_status sssp_bf(struct alg_run *run, struct sssp *sssp, struct sch_wait_desc *wait)
{
    struct alg_core *core = alg_core_of(run);
    CN_TRY(sssp_all_edges(run, sssp));
    struct alg_edge edge;
    cn_status status = alg_edges_next(&sssp->it, wait, &edge);
    if (status == CN_EOF) {
        alg_edges_close(&sssp->it);
        sssp->it_open = false;
        if (!sssp->changed) {
            sssp->phase = SSSP_EMIT;
            sssp->at = 0;
        } else if (++sssp->round >= core->n_nodes) {
            sssp->phase = SSSP_CYCLE;
            sssp->at = 0;
            sssp->cur = sssp->last_changed;
        }
        sssp->changed = false;
        return CN_OK;
    }
    CN_TRY(status);
    double wgt = 0;
    CN_TRY(alg_weight_checked(core, &edge, ALG_W_ANY, &wgt));
    uint8_t dir = core->args.dir;
    if (dir & ALG_DIR_OUT) CN_TRY(sssp_bf_edge(sssp, edge.src, edge.dst, wgt));
    if (dir & ALG_DIR_IN) CN_TRY(sssp_bf_edge(sssp, edge.dst, edge.src, wgt));
    return CN_OK;
}

/* A node changed in round n lies on or after a negative cycle: n steps back along predecessors land on it. */
static cn_status sssp_cycle(const struct alg_run *run, struct sssp *sssp)
{
    struct alg_core *core = alg_core_of(run);
    if (sssp->at < core->n_nodes) {
        struct sssp_elem cur;
        CN_TRY(alg_get(&sssp->dist, sssp->cur, &cur));
        if (cur.pred == UINT64_MAX) {
            uint64_t id = 0;
            CN_TRY(alg_core_id(core, sssp->source, &id));
            return alg_fail(core, CN_ERR_ARGUMENT, "negative cycle through node %llu", (unsigned long long)id);
        }
        sssp->cur = cur.pred - 1;
        sssp->at++;
        return CN_OK;
    }
    char text[ALG_MSG_BYTES];
    int len = snprintf(text, sizeof text, "negative cycle through nodes");
    uint64_t node = sssp->cur;
    do {
        uint64_t id = 0;
        CN_TRY(alg_core_id(core, node, &id));
        if (len < (int)sizeof text - 24)
            len += snprintf(text + len, sizeof text - (size_t)len, " %llu", (unsigned long long)id);
        struct sssp_elem cur;
        CN_TRY(alg_get(&sssp->dist, node, &cur));
        node = cur.pred - 1;
    } while (node != sssp->cur);
    return alg_fail(core, CN_ERR_ARGUMENT, "%s", text);
}

static cn_status sssp_step(struct alg_run *run, struct sch_wait_desc *wait, bool *done)
{
    struct alg_core *core = alg_core_of(run);
    struct sssp *sssp = alg_self(run);
    while (!alg_tick(core)) {
        switch (sssp->phase) {
        case SSSP_CHECK: CN_TRY(sssp_check(run, sssp, wait)); break;
        case SSSP_DIJKSTRA: CN_TRY(sssp_dijkstra(run, sssp, wait)); break;
        case SSSP_BF: CN_TRY(sssp_bf(run, sssp, wait)); break;
        case SSSP_CYCLE: CN_TRY(sssp_cycle(run, sssp)); break;
        default: {
            if (sssp->at == core->n_nodes) {
                *done = true;
                return CN_OK;
            }
            struct sssp_elem cur;
            uint64_t rank = sssp->at++;
            CN_TRY(alg_get(&sssp->dist, rank, &cur));
            if (cur.pred == 0) break;
            val_ref row[3] = {{0}, alg_float_value(cur.dist), alg_null_value()};
            CN_TRY(alg_node_value(core, rank, &row[0]));
            if (cur.pred != UINT64_MAX) CN_TRY(alg_node_value(core, cur.pred - 1, &row[2]));
            ALG_EMIT(run, row, 3);
        }
        }
    }
    return CN_OK;
}

static const struct func_column sssp_cols[] = {ALG_COL("node", FMT_TAG_NODE, false),
                                               ALG_COL("distance", FMT_TAG_FLOAT, false),
                                               ALG_COL("predecessor", FMT_TAG_NODE, true)};
const struct alg_desc alg_sssp = {"sssp",    1,          ALG_EXACT, sssp_cols, 3, sizeof(struct sssp),
                                  sssp_plan, sssp_start, sssp_step};

/* One source's traversal: breadth first in hops, or Dijkstra over float64 sums when weighted. Each element carries
 * the ordinal of the source that wrote it, so nothing is cleared between sources. */
struct trav {
    struct pc_array dist; /* stamp u64, distance f64 */
    struct pc_queue queue;
    struct pc_pq pq;
    struct alg_edge_iter it;
    uint64_t stamp, cur;
    double cur_d;
    bool weighted, active, it_open;
};

struct trav_elem {
    uint64_t stamp;
    double dist;
};

static cn_status trav_open(struct alg_run *run, struct trav *trav)
{
    trav->weighted = alg_core_of(run)->args.weight_prop != 0;
    return alg_state_array(run, &trav->dist, alg_node_count(run), sizeof(struct trav_elem), false);
}

static cn_status trav_push(struct trav *trav, uint64_t rank, double dist)
{
    if (!trav->weighted) return pc_queue_push(&trav->queue, &rank);
    uint8_t entry[16];
    pq_entry(entry, dist, rank);
    return pc_pq_push(&trav->pq, entry);
}

static cn_status trav_begin(struct alg_run *run, struct trav *trav, uint64_t source)
{
    trav->stamp++;
    // A queue frees no page as it pops, so each source gets a new one.
    if (trav->weighted)
        CN_TRY(alg_state_pq(run, &trav->pq, 16));
    else
        CN_TRY(alg_state_queue(run, &trav->queue, 8));
    trav->active = true;
    const struct trav_elem elem = {trav->stamp, 0.0};
    CN_TRY(alg_set(&trav->dist, source, &elem));
    return trav_push(trav, source, 0.0);
}

static void trav_end(struct alg_run *run, struct trav *trav)
{
    if (trav->it_open) alg_edges_close(&trav->it);
    alg_state_close(run, trav->weighted ? (void *)&trav->pq : (void *)&trav->queue);
    trav->it_open = trav->active = false;
}

/* The next settled node; *got false when the turn is spent; CN_EOF when the source is done. */
static cn_status trav_next(struct alg_run *run, struct trav *trav, uint64_t *rank, double *dist, bool *got)
{
    struct alg_core *core = alg_core_of(run);
    *got = false;
    while (!alg_tick(core)) {
        if (!trav->it_open) {
            const bool weighted = trav->weighted;
            uint8_t entry[16];
            cn_status status = weighted ? pc_pq_pop_min(&trav->pq, entry) : pc_queue_pop(&trav->queue, &trav->cur);
            if (status == CN_EOF) {
                trav_end(run, trav);
                return CN_EOF;
            }
            CN_TRY(status);
            struct trav_elem cur;
            if (weighted) pq_entry_read(entry, &trav->cur_d, &trav->cur);
            CN_TRY(alg_get(&trav->dist, trav->cur, &cur));
            if (weighted && trav->cur_d > cur.dist) continue;
            trav->cur_d = cur.dist;
            CN_TRY(alg_edges_open(run, &trav->it, trav->cur, core->args.dir));
            trav->it_open = true;
            *rank = trav->cur;
            *dist = trav->cur_d;
            *got = true;
            return CN_OK;
        }
        struct alg_edge edge;
        cn_status status = alg_edges_next(&trav->it, nullptr, &edge);
        if (status == CN_EOF) {
            alg_edges_close(&trav->it);
            trav->it_open = false;
            continue;
        }
        CN_TRY(status);
        double wgt = 1.0;
        if (trav->weighted) CN_TRY(alg_weight_checked(core, &edge, ALG_W_NONNEG, &wgt));
        struct trav_elem next;
        CN_TRY(alg_get(&trav->dist, edge.dst, &next));
        double next_d = trav->cur_d + wgt;
        if (next.stamp == trav->stamp && next.dist <= next_d) continue;
        next = (struct trav_elem){trav->stamp, next_d};
        CN_TRY(alg_set(&trav->dist, edge.dst, &next));
        CN_TRY(trav_push(trav, edge.dst, next_d));
    }
    return CN_OK;
}

/* closeness, harmonic and apsp: one source per unit, in rank order. */

enum : uint32_t { CENTRAL_CLOSENESS = 1, CENTRAL_HARMONIC, CENTRAL_APSP };

struct central {
    struct trav trav;
    struct sorter sort;
    struct val_xacc36 sum;
    struct pc_array ranks;
    uint64_t n_ranks;
    uint64_t at, reached, source;
    uint32_t kind;
    bool in_source, emitting;
};

static cn_status central_plan(struct alg_run *run, struct alg_estimate *out, uint32_t kind)
{
    struct alg_core *core = alg_core_of(run);
    struct central *cen = alg_self(run);
    cen->kind = kind;
    CN_TRY(alg_opts_check(core, nullptr, 0));
    uint64_t sources = core->all_sources ? core->est_nodes : core->n_sources;
    out->state_bytes = 16 * core->est_nodes;
    out->page_reads_per_pass = core->est_rels;
    out->passes = sources;
    out->resumable_mid_run = true;
    if (kind == CENTRAL_APSP) {
        unsigned __int128 rows = (unsigned __int128)sources * core->est_nodes;
        out->rows_hi = (uint64_t)(rows >> 64);
        out->rows_lo = (uint64_t)rows;
    } else {
        out->rows_lo = sources;
    }
    return CN_OK;
}

static cn_status closeness_plan(struct alg_run *run, struct alg_estimate *out)
{
    return central_plan(run, out, CENTRAL_CLOSENESS);
}
static cn_status harmonic_plan(struct alg_run *run, struct alg_estimate *out)
{
    return central_plan(run, out, CENTRAL_HARMONIC);
}
static cn_status apsp_plan(struct alg_run *run, struct alg_estimate *out)
{
    return central_plan(run, out, CENTRAL_APSP);
}

static cn_status central_start(struct alg_run *run)
{
    struct alg_core *core = alg_core_of(run);
    struct central *cen = alg_self(run);
    if (!core->all_sources) CN_TRY(alg_sources(run, &cen->ranks, &cen->n_ranks));
    return trav_open(run, &cen->trav);
}

static cn_status central_score(struct alg_run *run, struct central *cen)
{
    struct alg_core *core = alg_core_of(run);
    double score = 0.0;
    if (cen->kind == CENTRAL_HARMONIC) {
        score = val_xacc_round(&cen->sum);
    } else if (cen->reached > 1) {
        // Wasserman-Faust: the reached share of the graph times the mean distance's inverse.
        double reach = (double)(cen->reached - 1);
        score = (reach / (double)(core->n_nodes - 1)) * (reach / val_xacc_round(&cen->sum));
    }
    val_ref row[2] = {{0}, alg_float_value(score)};
    CN_TRY(alg_node_value(core, cen->source, &row[0]));
    cen->in_source = false;
    cn_status status = alg_emit(run, row, 2);
    // A source is one unit; it ends with its row, so a stop there holds no queue or iterator.
    if (status == CN_OK || status == CN_PENDING) alg_unit_end(run);
    return status;
}

static cn_status central_settled(const struct alg_run *run, struct central *cen, uint64_t rank, double dist)
{
    cen->reached++;
    if (cen->kind == CENTRAL_CLOSENESS) {
        val_xacc_add(&cen->sum, dist);
    } else if (cen->kind == CENTRAL_HARMONIC && rank != cen->source) {
        val_xacc_add(&cen->sum, 1.0 / dist);
    } else if (cen->kind == CENTRAL_APSP) {
        uint8_t key[8];
        alg_be64(key, rank);
        CN_TRY(alg_sort_add(alg_core_of(run), &cen->sort, key, 8, (const uint8_t *)&dist, 8));
    }
    return CN_OK;
}

static cn_status apsp_rows(struct alg_run *run, struct central *cen)
{
    struct alg_core *core = alg_core_of(run);
    if (!cen->emitting) {
        bool ready = false;
        CN_TRY(sort_finish_step(&cen->sort, &ready));
        cen->emitting = ready;
        return CN_OK;
    }
    cn_slice key, payload;
    cn_status status = sort_next(&cen->sort, &key, &payload);
    if (status == CN_EOF) {
        alg_state_close(run, &cen->sort);
        cen->emitting = cen->in_source = false;
        alg_unit_end(run);
        return CN_OK;
    }
    CN_TRY(status);
    double dist = 0;
    memcpy(&dist, payload.ptr, 8);
    val_ref row[3] = {{0}, {0}, alg_float_value(dist)};
    CN_TRY(alg_node_value(core, cen->source, &row[0]));
    CN_TRY(alg_node_value(core, alg_rd_be64(key.ptr), &row[1]));
    ALG_EMIT(run, row, 3);
    return CN_OK;
}

static cn_status central_step(struct alg_run *run, struct sch_wait_desc *, bool *done)
{
    struct alg_core *core = alg_core_of(run);
    struct central *cen = alg_self(run);
    while (!alg_tick(core)) {
        if (!cen->in_source) {
            uint64_t total = core->all_sources ? core->n_nodes : cen->n_ranks;
            if (cen->at == total) {
                *done = true;
                return CN_OK;
            }
            cen->source = cen->at;
            if (!core->all_sources) CN_TRY(alg_get_u64(&cen->ranks, cen->at, &cen->source));
            cen->at++;
            cen->reached = 0;
            cen->sum = (struct val_xacc36){0};
            if (cen->kind == CENTRAL_APSP) {
                const struct sort_spec spec = {.slabs = ALG_SORT_SLABS, .prefix_len = 8, .limit = UINT64_MAX};
                CN_TRY(alg_state_sorter(run, &cen->sort, &spec));
            }
            CN_TRY(trav_begin(run, &cen->trav, cen->source));
            cen->in_source = true;
        }
        if (cen->trav.active) {
            uint64_t rank = 0;
            double dist = 0;
            bool got = false;
            cn_status status = trav_next(run, &cen->trav, &rank, &dist, &got);
            if (status == CN_OK && got) CN_TRY(central_settled(run, cen, rank, dist));
            if (status != CN_EOF) CN_TRY(status);
            continue;
        }
        if (cen->kind == CENTRAL_APSP)
            CN_TRY(apsp_rows(run, cen));
        else
            CN_TRY(central_score(run, cen));
    }
    return CN_OK;
}

static const struct func_column score_cols[] = {ALG_COL("node", FMT_TAG_NODE, false),
                                                ALG_COL("score", FMT_TAG_FLOAT, false)};
static const struct func_column apsp_cols[] = {ALG_COL("source", FMT_TAG_NODE, false),
                                               ALG_COL("target", FMT_TAG_NODE, false),
                                               ALG_COL("distance", FMT_TAG_FLOAT, false)};

const struct alg_desc alg_closeness = {
    "closeness", 2, ALG_EXACT, score_cols, 2, sizeof(struct central), closeness_plan, central_start, central_step};
const struct alg_desc alg_harmonic = {
    "harmonic", 2, ALG_EXACT, score_cols, 2, sizeof(struct central), harmonic_plan, central_start, central_step};
const struct alg_desc alg_apsp = {
    "apsp", 2, ALG_EXACT, apsp_cols, 3, sizeof(struct central), apsp_plan, central_start, central_step};
