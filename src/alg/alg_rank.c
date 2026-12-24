/* Ranking and neighbourhood algorithms: pagerank, label_propagation, random_walk and similarity. */
#include <math.h>
#include <stdlib.h>

#include "alg_internal.h"
#include "cr_log.h"

static uint8_t flip_dir(uint8_t dir)
{
    return dir == ALG_DIR_OUT ? ALG_DIR_IN : dir == ALG_DIR_IN ? ALG_DIR_OUT : ALG_DIR_BOTH;
}

static cn_status rank_listed(struct pc_array *ranks, uint64_t n, uint64_t rank, bool *found)
{
    uint64_t low = 0, high = n;
    *found = false;
    while (low < high) {
        uint64_t mid = low + (high - low) / 2, id;
        CN_TRY(alg_get_u64(ranks, mid, &id));
        if (id == rank) {
            *found = true;
            break;
        }
        if (id < rank)
            low = mid + 1;
        else
            high = mid;
    }
    return CN_OK;
}

/* pagerank: power iteration, where each node pulls the shares of its in-neighbours. One round per unit. */

enum : uint8_t { PR_DEGREE, PR_START, PR_PULL, PR_EMIT };

struct pagerank {
    struct pc_array score;
    struct pc_array share[2]; /* score over out-weight, of this round and the next; 0 without an out-weight */
    struct pc_array out;      /* out-weight, or out-degree */
    struct alg_edge_iter it;
    struct val_xacc36 sum, change, dangling;
    double damping, tolerance, spread; /* spread: what the dangling nodes give every node this round */
    uint64_t max_rounds, round, at;
    struct pc_array ranks;
    uint64_t n_ranks;
    uint8_t cur, phase;
    bool it_open;
};

static cn_status pagerank_plan(struct alg_run *run, struct alg_estimate *out)
{
    struct alg_core *core = alg_core_of(run);
    struct pagerank *pagerank = alg_self(run);
    static const char *const names[] = {"damping", "max_iterations", "tolerance"};
    CN_TRY(alg_opts_check(core, names, 3));
    CN_TRY(alg_opt_f64(core, "damping", 0.85, &pagerank->damping));
    CN_TRY(alg_opt_u64(core, "max_iterations", 20, &pagerank->max_rounds));
    CN_TRY(alg_opt_f64(core, "tolerance", 1e-7, &pagerank->tolerance));
    if (!(pagerank->damping >= 0.0 && pagerank->damping < 1.0))
        return alg_fail(core, CN_ERR_ARGUMENT, "option damping must be at least 0 and below 1");
    if (pagerank->tolerance < 0.0) return alg_fail(core, CN_ERR_ARGUMENT, "option tolerance must not be negative");
    // Out-degrees are counted in the direction the rounds read; out-weights need their own.
    alg_want_adjacency(core, core->args.weight_prop != 0 ? ALG_DIR_BOTH : flip_dir(core->args.dir), ALG_W_NONNEG);
    out->state_bytes = 32 * core->est_nodes;
    out->page_reads_per_pass = core->est_rels;
    out->passes = pagerank->max_rounds + 1;
    out->rows_lo = core->est_nodes;
    out->resumable_mid_run = true;
    return CN_OK;
}

static cn_status pagerank_start(struct alg_run *run)
{
    struct alg_core *core = alg_core_of(run);
    struct pagerank *pagerank = alg_self(run);
    CN_TRY(alg_state_array(run, &pagerank->share[0], 8, true));
    CN_TRY(alg_state_array(run, &pagerank->share[1], 8, true));
    CN_TRY(alg_state_array(run, &pagerank->score, 8, true));
    CN_TRY(alg_state_array(run, &pagerank->out, 8, true));
    if (!core->all_sources) CN_TRY(alg_sources(run, &pagerank->ranks, &pagerank->n_ranks));
    return CN_OK;
}

/* share no in-neighbour: teleport term. */
static cn_status pagerank_base(struct alg_core *core, struct pagerank *pagerank, uint64_t rank, double *out)
{
    bool found = core->all_sources;
    if (!found) CN_TRY(rank_listed(&pagerank->ranks, pagerank->n_ranks, rank, &found));
    uint64_t n = core->all_sources ? core->n_nodes : pagerank->n_ranks;
    *out = found ? (1.0 - pagerank->damping) / (double)n : 0.0;
    return CN_OK;
}

/* The next entries of node at in dir; CN_EOF after its last, with the iterator closed. */
static cn_status pagerank_edges(struct alg_run *run, struct pagerank *pagerank, uint8_t dir, const uint64_t **far,
                                const double **wgt, uint32_t *n)
{
    if (!pagerank->it_open) {
        CN_TRY(alg_edges_open(run, &pagerank->it, pagerank->at, dir));
        pagerank->it_open = true;
        pagerank->sum = (struct val_xacc36){0};
    }
    cn_status status = alg_edges_run(&pagerank->it, far, wgt, n);
    if (status == CN_OK) alg_core_of(run)->work += *n;
    if (status != CN_EOF) return status;
    alg_edges_close(&pagerank->it);
    pagerank->it_open = false;
    return CN_EOF;
}

static cn_status pagerank_degree(struct alg_run *run, struct pagerank *pagerank)
{
    struct alg_core *core = alg_core_of(run);
    if (pagerank->at == core->n_nodes) {
        pagerank->at = 0;
        pagerank->phase = PR_START;
        return CN_OK;
    }
    const bool weighted = core->args.weight_prop != 0;
    const uint64_t *far = nullptr;
    const double *wgt = nullptr;
    uint32_t n = 0;
    cn_status status =
        pagerank_edges(run, pagerank, weighted ? core->args.dir : flip_dir(core->args.dir), &far, &wgt, &n);
    if (status == CN_EOF) {
        if (weighted) CN_TRY(alg_set_f64(&pagerank->out, pagerank->at, val_xacc_round(&pagerank->sum)));
        pagerank->at++;
        return CN_OK;
    }
    CN_TRY(status);
    for (uint32_t i = 0; i < n; i++) {
        if (weighted) {
            val_xacc_add(&pagerank->sum, wgt[i]);
            continue;
        }
        double count = 0;
        CN_TRY(alg_get_f64(&pagerank->out, far[i], &count));
        CN_TRY(alg_set_f64(&pagerank->out, far[i], count + 1.0));
    }
    return CN_OK;
}

/* The score of node at, and what its neighbours take of it. */
static cn_status pagerank_store(struct pagerank *pagerank, uint8_t round, double score)
{
    double out = 0;
    CN_TRY(alg_get_f64(&pagerank->out, pagerank->at, &out));
    if (out == 0.0) val_xacc_add(&pagerank->dangling, score);
    CN_TRY(alg_set_f64(&pagerank->share[round], pagerank->at, out > 0.0 ? score / out : 0.0));
    CN_TRY(alg_set_f64(&pagerank->score, pagerank->at, score));
    pagerank->at++;
    return CN_OK;
}

static void pagerank_round_begin(const struct alg_core *core, struct pagerank *pagerank)
{
    pagerank->spread = val_xacc_round(&pagerank->dangling) / (double)core->n_nodes;
    pagerank->dangling = pagerank->change = (struct val_xacc36){0};
    pagerank->at = 0;
    pagerank->phase = pagerank->round < pagerank->max_rounds ? PR_PULL : PR_EMIT;
}

static cn_status pagerank_pull(struct alg_run *run, struct pagerank *pagerank)
{
    struct alg_core *core = alg_core_of(run);
    if (pagerank->at == core->n_nodes) {
        pagerank->round++;
        pagerank->cur ^= 1;
        bool settled = val_xacc_round(&pagerank->change) < pagerank->tolerance;
        pagerank_round_begin(core, pagerank);
        if (settled) pagerank->phase = PR_EMIT;
        alg_unit_end(run);
        return CN_OK;
    }
    const uint64_t *far = nullptr;
    const double *wgt = nullptr;
    uint32_t n = 0;
    cn_status status = pagerank_edges(run, pagerank, flip_dir(core->args.dir), &far, &wgt, &n);
    if (status == CN_EOF) {
        double base = 0, prev = 0;
        CN_TRY(pagerank_base(core, pagerank, pagerank->at, &base));
        CN_TRY(alg_get_f64(&pagerank->score, pagerank->at, &prev));
        double next = base + pagerank->damping * (val_xacc_round(&pagerank->sum) + pagerank->spread);
        val_xacc_add(&pagerank->change, fabs(next - prev));
        return pagerank_store(pagerank, pagerank->cur ^ 1, next);
    }
    CN_TRY(status);
    enum : uint32_t { PER_SLAB = MEM_SLAB_BYTES / sizeof(double) };
    struct pc_array *share = &pagerank->share[pagerank->cur];
    const mem_slab *slabs = pc_array_slabs(share);
    for (uint32_t i = 0; i < n; i++) {
        double val = 0;
        if (slabs != nullptr)
            val = ((const double *)slabs[far[i] / PER_SLAB].ptr)[far[i] % PER_SLAB];
        else
            CN_TRY(alg_get_f64(share, far[i], &val));
        val_xacc_add(&pagerank->sum, wgt != nullptr ? val * wgt[i] : val);
    }
    return CN_OK;
}

static cn_status pagerank_step(struct alg_run *run, struct sch_wait_desc *, bool *done)
{
    struct alg_core *core = alg_core_of(run);
    struct pagerank *pagerank = alg_self(run);
    while (!alg_tick(core)) {
        if (pagerank->phase == PR_DEGREE) {
            CN_TRY(pagerank_degree(run, pagerank));
        } else if (pagerank->phase == PR_START) {
            if (pagerank->at == core->n_nodes)
                pagerank_round_begin(core, pagerank);
            else
                CN_TRY(pagerank_store(pagerank, 0, 1.0 / (double)core->n_nodes));
        } else if (pagerank->phase == PR_PULL) {
            CN_TRY(pagerank_pull(run, pagerank));
        } else {
            if (pagerank->at == core->n_nodes) {
                *done = true;
                return CN_OK;
            }
            double score = 0;
            CN_TRY(alg_get_f64(&pagerank->score, pagerank->at, &score));
            val_ref row[2] = {{0}, val_float(score)};
            CN_TRY(alg_node_value(core, pagerank->at, &row[0]));
            pagerank->at++;
            ALG_EMIT(run, row, 2);
        }
    }
    return CN_OK;
}

static const struct func_column score_cols[] = {ALG_COL("node", FMT_TAG_NODE, false),
                                                ALG_COL("score", FMT_TAG_FLOAT, false)};
const struct alg_desc alg_pagerank = {
    "pagerank", 3, 0, score_cols, 2, sizeof(struct pagerank), pagerank_plan, pagerank_start, pagerank_step};

/* label_propagation: synchronous rounds on the simple view. A node takes the most frequent neighbour label, the
 * smallest on ties. Its labels are sorted in the control block while they fit, else through the sorter. */

enum : uint32_t { LP_BUF = 1024 };
enum : uint8_t { LP_ROUND, LP_SORT, LP_EMIT };

struct label_prop {
    struct pc_array label[2];
    struct sorter sort;
    uint64_t max_rounds, round, at, best, best_count, run_label, run_count;
    uint64_t lo, hi, pos;
    uint32_t n_buf;
    uint8_t cur, phase;
    bool finishing;
    uint64_t buf[LP_BUF];
};

static cn_status label_prop_plan(struct alg_run *run, struct alg_estimate *out)
{
    struct alg_core *core = alg_core_of(run);
    struct label_prop *lprop = alg_self(run);
    static const char *const names[] = {"max_iterations"};
    CN_TRY(alg_opts_check(core, names, 1));
    CN_TRY(alg_opt_u64(core, "max_iterations", 10, &lprop->max_rounds));
    out->state_bytes = 16 * core->est_nodes;
    out->page_reads_per_pass = 2 * core->est_rels;
    out->passes = lprop->max_rounds + 1;
    out->rows_lo = core->est_nodes;
    out->resumable_mid_run = true;
    return CN_OK;
}

static cn_status label_prop_start(struct alg_run *run)
{
    struct label_prop *lprop = alg_self(run);
    CN_TRY(alg_state_array(run, &lprop->label[0], 8, true));
    CN_TRY(alg_state_array(run, &lprop->label[1], 8, true));
    lprop->phase = lprop->max_rounds == 0 ? LP_EMIT : LP_ROUND;
    return CN_OK;
}

/* Labels are stored + 1. An unwritten 0 is the node's own id, the label of round 0. */
static cn_status label_get(struct alg_core *core, struct label_prop *lprop, uint64_t rank, uint64_t *out)
{
    CN_TRY(alg_read(core, &lprop->label[lprop->cur], rank, out));
    if (*out != 0) {
        (*out)--;
        return CN_OK;
    }
    return alg_core_id(core, rank, out);
}

static int u64_cmp(const void *first, const void *second)
{
    uint64_t lhs = *(const uint64_t *)first, rhs = *(const uint64_t *)second;
    return (lhs > rhs) - (lhs < rhs);
}

/* Counts count copies of one label of a sorted run; the best is the most frequent, the smallest first. */
static void label_count(struct label_prop *lprop, uint64_t label, uint64_t count)
{
    if (lprop->run_count > 0 && label == lprop->run_label) {
        lprop->run_count += count;
    } else {
        lprop->run_label = label;
        lprop->run_count = count;
    }
    if (lprop->run_count > lprop->best_count) {
        lprop->best = label;
        lprop->best_count = lprop->run_count;
    }
}

static cn_status label_store(struct alg_run *run, struct label_prop *lprop)
{
    uint64_t own = 0;
    struct alg_core *core = alg_core_of(run);
    CN_TRY(label_get(core, lprop, lprop->at, &own));
    CN_TRY(
        alg_write_u64(core, &lprop->label[lprop->cur ^ 1], lprop->at, (lprop->best_count > 0 ? lprop->best : own) + 1));
    lprop->at++;
    lprop->pos = 0;
    if (lprop->at == core->n_nodes) {
        lprop->at = 0;
        lprop->cur ^= 1;
        lprop->round++;
        if (lprop->round == lprop->max_rounds) lprop->phase = LP_EMIT;
        alg_unit_end(run);
    }
    return CN_OK;
}

static cn_status label_node(struct alg_run *run, struct label_prop *lprop)
{
    struct alg_core *core = alg_core_of(run);
    if (lprop->pos == 0) {
        CN_TRY(alg_adj_range(core, 0, lprop->at, &lprop->lo, &lprop->hi));
        lprop->pos = lprop->lo;
        lprop->n_buf = 0;
        lprop->best_count = lprop->run_count = 0;
        if (lprop->hi - lprop->lo > LP_BUF) {
            // Equal labels sum into one record, so a hub whose neighbours share few labels sorts few.
            const struct sort_spec spec = {
                .slabs = ALG_SORT_SLABS, .prefix_len = 8, .limit = UINT64_MAX, .combine = alg_sum_u64};
            CN_TRY(alg_state_sorter(run, &lprop->sort, &spec));
            lprop->phase = LP_SORT;
            return CN_OK;
        }
        if (lprop->hi == lprop->lo) return label_store(run, lprop);
    }
    uint64_t neighbour = 0;
    CN_TRY(alg_adj_far(core, 0, lprop->pos, &neighbour));
    CN_TRY(label_get(core, lprop, neighbour, &lprop->buf[lprop->n_buf]));
    lprop->n_buf++;
    if (++lprop->pos < lprop->hi) return CN_OK;
    qsort(lprop->buf, lprop->n_buf, sizeof lprop->buf[0], u64_cmp);
    for (uint32_t i = 0; i < lprop->n_buf; i++) label_count(lprop, lprop->buf[i], 1);
    return label_store(run, lprop);
}

/* A hub: every neighbour label goes through the sorter, and the labels are then counted in order. */
static cn_status label_hub(struct alg_run *run, struct label_prop *lprop)
{
    struct alg_core *core = alg_core_of(run);
    if (lprop->pos < lprop->hi) {
        uint64_t neighbour = 0, label = 0;
        uint8_t key[8];
        CN_TRY(alg_adj_far(core, 0, lprop->pos, &neighbour));
        CN_TRY(label_get(core, lprop, neighbour, &label));
        base_put_be64(key, label);
        const uint64_t one = 1;
        CN_TRY(alg_sort_add(core, &lprop->sort, key, 8, (const uint8_t *)&one, 8));
        lprop->pos++;
        return CN_OK;
    }
    if (!lprop->finishing) {
        bool ready = false;
        CN_TRY(sort_finish_step(&lprop->sort, &ready));
        lprop->finishing = ready;
        return CN_OK;
    }
    cn_slice key, payload;
    cn_status status = sort_next(&lprop->sort, &key, &payload);
    if (status == CN_EOF) {
        alg_state_close(run, &lprop->sort);
        lprop->finishing = false;
        lprop->phase = LP_ROUND;
        return label_store(run, lprop);
    }
    CN_TRY(status);
    uint64_t count = 0;
    memcpy(&count, payload.ptr, 8);
    label_count(lprop, base_be64(key.ptr), count);
    return CN_OK;
}

static cn_status label_prop_step(struct alg_run *run, struct sch_wait_desc *, bool *done)
{
    struct alg_core *core = alg_core_of(run);
    struct label_prop *lprop = alg_self(run);
    while (!alg_tick(core)) {
        if (lprop->phase == LP_ROUND) {
            CN_TRY(label_node(run, lprop));
        } else if (lprop->phase == LP_SORT) {
            CN_TRY(label_hub(run, lprop));
        } else {
            if (lprop->at == core->n_nodes) {
                *done = true;
                return CN_OK;
            }
            uint64_t label = 0;
            CN_TRY(label_get(core, lprop, lprop->at, &label));
            val_ref row[2] = {{0}, val_int((int64_t)label)};
            CN_TRY(alg_node_value(core, lprop->at, &row[0]));
            lprop->at++;
            ALG_EMIT(run, row, 2);
        }
    }
    return CN_OK;
}

static const struct func_column label_cols[] = {ALG_COL("node", FMT_TAG_NODE, false),
                                                ALG_COL("label", FMT_TAG_INTEGER, false)};
const struct alg_desc alg_label_propagation = {"label_propagation",
                                               1,
                                               ALG_SIMPLE_VIEW,
                                               label_cols,
                                               2,
                                               sizeof(struct label_prop),
                                               label_prop_plan,
                                               label_prop_start,
                                               label_prop_step};

/* random_walk: walker i steps from its source. Step t takes edge floor(r * degree / 2^64) of the adjacency, where r is
 * the SipHash-2-4 word of (i, t) under the seed. A node without an edge ends the walk. */

uint64_t alg_rng(uint64_t seed, uint64_t first, uint64_t second)
{
    uint8_t key[16], words[16];
    base_put_le64(key, seed);
    base_put_le64(key + 8, seed);
    base_put_le64(words, first);
    base_put_le64(words + 8, second);
    base_siphash sip;
    base_siphash_init(&sip, key, 2, 4, false);
    base_siphash_update(&sip, words, sizeof words);
    return base_siphash_final(&sip, nullptr);
}

enum : uint8_t { RW_START, RW_COUNT, RW_PICK };

struct random_walk {
    struct alg_edge_iter it;
    uint64_t length, per_node, walker, cur, step, degree, pick, seen;
    struct pc_array ranks;
    uint64_t n_ranks;
    uint8_t phase;
    bool it_open;
};

static cn_status random_walk_plan(struct alg_run *run, struct alg_estimate *out)
{
    struct alg_core *core = alg_core_of(run);
    struct random_walk *walk = alg_self(run);
    static const char *const names[] = {"walk_length", "walks_per_node"};
    CN_TRY(alg_opts_check(core, names, 2));
    CN_TRY(alg_opt_u64(core, "walk_length", 10, &walk->length));
    CN_TRY(alg_opt_u64(core, "walks_per_node", 1, &walk->per_node));
    if (core->args.weight_prop != 0) return alg_fail(core, CN_ERR_ARGUMENT, "random_walk takes no weight");
    uint64_t walkers = (core->all_sources ? core->est_nodes : core->n_sources) * walk->per_node;
    unsigned __int128 rows = (unsigned __int128)walkers * (walk->length + 1);
    // A step opens the node's scan twice, which costs about as much as 128 entries of the adjacency.
    if (rows >= core->est_rels / 128) alg_want_adjacency(core, core->args.dir, ALG_W_ANY);
    out->page_reads_per_pass = 2 * walkers * walk->length;
    out->passes = 1;
    out->rows_hi = (uint64_t)(rows >> 64);
    out->rows_lo = (uint64_t)rows;
    out->resumable_mid_run = true;
    return CN_OK;
}

static cn_status random_walk_start(struct alg_run *run)
{
    struct alg_core *core = alg_core_of(run);
    struct random_walk *walk = alg_self(run);
    if (!core->all_sources) CN_TRY(alg_sources(run, &walk->ranks, &walk->n_ranks));
    return CN_OK;
}

static cn_status walk_emit(struct alg_run *run, const struct random_walk *walk)
{
    val_ref row[3] = {val_int((int64_t)walk->walker), val_int((int64_t)walk->step), {0}};
    CN_TRY(alg_node_value(alg_core_of(run), walk->cur, &row[2]));
    ALG_EMIT(run, row, 3);
    return CN_OK;
}

/* The edge the walk takes of degree. */
static uint64_t walk_pick(const struct alg_core *core, const struct random_walk *walk, uint64_t degree)
{
    unsigned __int128 product = (unsigned __int128)alg_rng(core->args.seed, walk->walker, walk->step) * degree;
    return (uint64_t)(product >> 64);
}

/* One step in the adjacency, by place. */
static cn_status walk_adjacency(struct alg_run *run, struct random_walk *walk)
{
    struct alg_core *core = alg_core_of(run);
    uint64_t low[2] = {0}, high[2] = {0};
    for (uint8_t half = 0; half < 2; half++)
        if ((core->args.dir & (ALG_DIR_OUT << half)) != 0)
            CN_TRY(alg_adj_range(core, half, walk->cur, &low[half], &high[half]));
    uint64_t first = high[0] - low[0], degree = first + high[1] - low[1];
    if (degree == 0) {
        walk->step = walk->length;
        return CN_OK;
    }
    uint64_t pick = walk_pick(core, walk, degree);
    uint8_t half = pick < first ? 0 : 1;
    CN_TRY(alg_adj_far(core, half, low[half] + pick - (half == 0 ? 0 : first), &walk->cur));
    walk->step++;
    return walk_emit(run, walk);
}

static cn_status random_walk_phase(struct alg_run *run, struct random_walk *walk, bool *done)
{
    struct alg_core *core = alg_core_of(run);
    uint8_t dir = core->args.dir;
    if (walk->phase == RW_START) {
        uint64_t sources = core->all_sources ? core->n_nodes : walk->n_ranks;
        uint64_t pos = walk->walker / (walk->per_node == 0 ? 1 : walk->per_node);
        if (walk->per_node == 0 || pos == sources) {
            *done = true;
            return CN_OK;
        }
        walk->cur = pos;
        if (!core->all_sources) CN_TRY(alg_get_u64(&walk->ranks, pos, &walk->cur));
        walk->step = 0;
        walk->phase = RW_COUNT;
        return walk_emit(run, walk);
    }
    if (!walk->it_open) {
        if (walk->step == walk->length) {
            walk->walker++;
            walk->phase = RW_START;
            alg_unit_end(run);
            return CN_OK;
        }
        if (core->adj_ready) return walk_adjacency(run, walk);
        CN_TRY(alg_edges_open(run, &walk->it, walk->cur, dir));
        walk->it_open = true;
        walk->seen = 0;
        if (walk->phase == RW_COUNT) walk->degree = 0;
    }
    struct alg_edge edge;
    cn_status status = alg_edges_next(&walk->it, nullptr, &edge);
    if (status == CN_EOF) {
        alg_edges_close(&walk->it);
        walk->it_open = false;
        if (walk->phase == RW_PICK || walk->degree == 0) {
            // Only a dead end reaches here, because a pick ends at its edge.
            walk->step = walk->length;
            return CN_OK;
        }
        walk->pick = walk_pick(core, walk, walk->degree);
        walk->phase = RW_PICK;
        return CN_OK;
    }
    CN_TRY(status);
    if (walk->phase == RW_COUNT) {
        walk->degree++;
        return CN_OK;
    }
    if (walk->seen++ < walk->pick) return CN_OK;
    alg_edges_close(&walk->it);
    walk->it_open = false;
    walk->cur = edge.dst;
    walk->step++;
    walk->phase = RW_COUNT;
    return walk_emit(run, walk);
}

static cn_status random_walk_step(struct alg_run *run, struct sch_wait_desc *, bool *done)
{
    struct random_walk *walk = alg_self(run);
    while (!*done && !alg_tick(alg_core_of(run))) CN_TRY(random_walk_phase(run, walk, done));
    return CN_OK;
}

static const struct func_column walk_cols[] = {ALG_COL("walker", FMT_TAG_INTEGER, false),
                                               ALG_COL("step", FMT_TAG_INTEGER, false),
                                               ALG_COL("node", FMT_TAG_NODE, false)};
const struct alg_desc alg_random_walk = {
    "random_walk",   2, 0, walk_cols, 3, sizeof(struct random_walk), random_walk_plan, random_walk_start,
    random_walk_step};

/* similarity on the simple view: for the pairs (sources[i], targets[i]), or the top k of each source among the nodes
 * two steps away, ties to the smaller id. Adamic-Adar and resource allocation sum their terms in common-neighbour
 * order. */

enum : uint8_t { SIM_COMMON = 1, SIM_JACCARD, SIM_ADAMIC_ADAR, SIM_RESOURCE, SIM_PREFERENTIAL };
enum : uint8_t { SIM_PAIRS, SIM_SPREAD, SIM_SCORE, SIM_TOP };

struct sim_elem {
    uint64_t stamp; /* source ordinal + 1 */
    uint64_t common;
    double acc;
};

struct similarity {
    struct pc_array cand;    /* sim_elem per node */
    struct pc_array touched; /* candidates of the current source */
    struct pc_pq top;
    uint64_t k, at, source, n_touched, i, j, v_hi, emitted;
    struct pc_array targets;
    struct pc_array ranks;
    uint64_t n_ids, n_targets, n_ranks;
    uint8_t metric, phase;
    bool in_source;
};

static cn_status similarity_plan(struct alg_run *run, struct alg_estimate *out)
{
    struct alg_core *core = alg_core_of(run);
    struct similarity *sim = alg_self(run);
    static const char *const names[] = {"metric", "k", "targets"};
    static const char *const metrics[] = {"common_neighbours", "jaccard", "adamic_adar", "resource_allocation",
                                          "preferential_attachment"};
    CN_TRY(alg_opts_check(core, names, 3));
    CN_TRY(alg_opt_u64(core, "k", 10, &sim->k));
    CN_TRY(alg_opt_ids(core, "targets", &sim->n_targets));
    cn_slice metric;
    CN_TRY(alg_opt_str(core, "metric", &metric));
    sim->metric = SIM_JACCARD;
    if (metric.len > 0) {
        sim->metric = 0;
        for (uint8_t met = 0; met < 5; met++)
            if (strlen(metrics[met]) == metric.len && memcmp(metrics[met], metric.ptr, metric.len) == 0)
                sim->metric = met + 1;
        if (sim->metric == 0)
            return alg_fail(core, CN_ERR_ARGUMENT, "similarity has no metric '%.*s'",
                            metric.len > 64 ? 64 : (int)metric.len, (const char *)metric.ptr);
    }
    if (sim->n_targets > 0 && (core->all_sources || core->n_sources != sim->n_targets))
        return alg_fail(core, CN_ERR_ARGUMENT, "similarity needs one source per target");
    uint64_t sources = core->all_sources ? core->est_nodes : core->n_sources;
    out->state_bytes = 32 * core->est_nodes;
    out->page_reads_per_pass = core->est_rels;
    out->passes = 1;
    out->rows_lo = sim->n_targets > 0 ? sim->n_targets : sources * sim->k;
    out->resumable_mid_run = true;
    return CN_OK;
}

static cn_status similarity_start(struct alg_run *run)
{
    struct alg_core *core = alg_core_of(run);
    struct similarity *sim = alg_self(run);
    if (sim->n_targets > 0) {
        // Pairs keep the caller's order, so the ids are ranked one by one.
        CN_TRY(alg_state_array(run, &sim->ranks, 8, true));
        CN_TRY(alg_state_array(run, &sim->targets, 8, true));
        for (uint64_t i = 0; i < sim->n_targets; i++) {
            uint64_t left, right, id;
            CN_TRY(alg_source_rank(core, i, &left));
            CN_TRY(alg_id_at(&core->targets, i, &id));
            cn_status status = alg_core_rank(core, id, &right);
            if (status == CN_ERR_NOT_FOUND)
                return alg_fail(core, CN_ERR_ARGUMENT, "similarity pair %llu has a node outside the graph view",
                                (unsigned long long)i);
            CN_TRY(status);
            CN_TRY(alg_set_u64(&sim->ranks, i, left));
            CN_TRY(alg_set_u64(&sim->targets, i, right));
        }
        sim->n_ids = sim->n_targets;
        sim->phase = SIM_PAIRS;
        return CN_OK;
    }
    if (!core->all_sources) CN_TRY(alg_sources(run, &sim->ranks, &sim->n_ranks));
    CN_TRY(alg_state_array(run, &sim->cand, sizeof(struct sim_elem), false));
    CN_TRY(alg_state_array(run, &sim->touched, 8, false));
    sim->phase = SIM_SPREAD;
    return CN_OK;
}

static double sim_term(uint8_t metric, uint64_t degree)
{
    if (metric == SIM_ADAMIC_ADAR) return degree > 1 ? 1.0 / cr_log((double)degree) : 0.0;
    return metric == SIM_RESOURCE ? 1.0 / (double)degree : 0.0;
}

static double sim_score(uint8_t metric, const struct sim_elem *elem, uint64_t deg_u, uint64_t deg_v)
{
    switch (metric) {
    case SIM_COMMON: return (double)elem->common;
    case SIM_JACCARD:
        return deg_u + deg_v == elem->common ? 0.0 : (double)elem->common / (double)(deg_u + deg_v - elem->common);
    case SIM_PREFERENTIAL: return (double)deg_u * (double)deg_v;
    default: return elem->acc;
    }
}

static cn_status sim_emit(struct alg_run *run, uint64_t lhs, uint64_t rhs, double score)
{
    struct alg_core *core = alg_core_of(run);
    val_ref row[3] = {{0}, {0}, val_float(score)};
    CN_TRY(alg_node_value(core, lhs, &row[0]));
    CN_TRY(alg_node_value(core, rhs, &row[1]));
    ALG_EMIT(run, row, 3);
    return CN_OK;
}

/* One pair, by merging the two sorted adjacency ranges. */
static cn_status sim_pair(struct alg_run *run, struct similarity *sim, bool *done)
{
    struct alg_core *core = alg_core_of(run);
    if (sim->at == sim->n_ids) {
        *done = true;
        return CN_OK;
    }
    uint64_t first, second;
    CN_TRY(alg_get_u64(&sim->ranks, sim->at, &first));
    CN_TRY(alg_get_u64(&sim->targets, sim->at, &second));
    uint64_t alo = 0, ahi = 0, blo = 0, bhi = 0;
    CN_TRY(alg_adj_range(core, 0, first, &alo, &ahi));
    CN_TRY(alg_adj_range(core, 0, second, &blo, &bhi));
    struct sim_elem elem = {0};
    while (alo < ahi && blo < bhi && sim->metric != SIM_PREFERENTIAL) {
        uint64_t lhs = 0, rhs = 0;
        CN_TRY(alg_adj_far(core, 0, alo, &lhs));
        CN_TRY(alg_adj_far(core, 0, blo, &rhs));
        if (lhs < rhs) {
            alo++;
        } else if (rhs < lhs) {
            blo++;
        } else {
            uint64_t low = 0, high = 0;
            CN_TRY(alg_adj_range(core, 0, lhs, &low, &high));
            elem.common++;
            elem.acc += sim_term(sim->metric, high - low);
            alo++;
            blo++;
        }
    }
    CN_TRY(alg_adj_range(core, 0, first, &alo, &ahi));
    CN_TRY(alg_adj_range(core, 0, second, &blo, &bhi));
    sim->at++;
    alg_unit_end(run);
    return sim_emit(run, first, second, sim_score(sim->metric, &elem, ahi - alo, bhi - blo));
}

static void sim_key(uint8_t out[16], double score, uint64_t rank)
{
    uint64_t bits = 0;
    memcpy(&bits, &score, 8);
    // Scores are never negative, so the largest score first is the smallest complement first.
    base_put_be64(out, ~bits);
    base_put_be64(out + 8, rank);
}

/* Spreads from the source through each neighbour v to the neighbours of v. i walks N(source) and j walks N(v). */
static cn_status sim_spread(const struct alg_run *run, struct similarity *sim)
{
    struct alg_core *core = alg_core_of(run);
    uint64_t low = 0, high = 0;
    CN_TRY(alg_adj_range(core, 0, sim->source, &low, &high));
    if (sim->j == sim->v_hi) {
        if (sim->i == high) {
            sim->phase = SIM_SCORE;
            sim->at = 0;
            return CN_OK;
        }
        uint64_t val = 0, vlo = 0;
        CN_TRY(alg_adj_far(core, 0, sim->i, &val));
        CN_TRY(alg_adj_range(core, 0, val, &vlo, &sim->v_hi));
        sim->j = vlo;
        sim->i++;
        return CN_OK;
    }
    uint64_t val = 0, wgt = 0, vlo = 0;
    CN_TRY(alg_adj_far(core, 0, sim->i - 1, &val));
    CN_TRY(alg_adj_far(core, 0, sim->j, &wgt));
    CN_TRY(alg_adj_range(core, 0, val, &vlo, &low));
    sim->j++;
    if (wgt == sim->source) return CN_OK;
    struct sim_elem elem;
    CN_TRY(alg_get(&sim->cand, wgt, &elem));
    if (elem.stamp != sim->emitted + 1) {
        elem = (struct sim_elem){.stamp = sim->emitted + 1};
        CN_TRY(alg_set_u64(&sim->touched, sim->n_touched++, wgt));
    }
    elem.common++;
    elem.acc += sim_term(sim->metric, sim->v_hi - vlo);
    return alg_set(&sim->cand, wgt, &elem);
}

static cn_status sim_source(struct alg_run *run, struct similarity *sim, bool *done)
{
    struct alg_core *core = alg_core_of(run);
    uint64_t total = core->all_sources ? core->n_nodes : sim->n_ranks;
    if (sim->emitted == total) {
        *done = true;
        return CN_OK;
    }
    sim->source = sim->emitted;
    if (!core->all_sources) CN_TRY(alg_get_u64(&sim->ranks, sim->emitted, &sim->source));
    uint64_t low = 0, high = 0;
    CN_TRY(alg_adj_range(core, 0, sim->source, &low, &high));
    sim->i = low;
    sim->j = sim->v_hi = 0;
    sim->n_touched = 0;
    sim->in_source = true;
    CN_TRY(alg_state_pq(run, &sim->top, 16));
    return CN_OK;
}

static cn_status sim_phase(struct alg_run *run, struct similarity *sim, bool *done)
{
    struct alg_core *core = alg_core_of(run);
    if (sim->phase == SIM_PAIRS) return sim_pair(run, sim, done);
    if (!sim->in_source) return sim_source(run, sim, done);
    if (sim->phase == SIM_SPREAD) return sim_spread(run, sim);
    if (sim->phase == SIM_SCORE) {
        if (sim->at == sim->n_touched) {
            sim->phase = SIM_TOP;
            sim->at = 0;
            return CN_OK;
        }
        uint64_t wgt = 0, low = 0, high = 0, wlo = 0, whi = 0;
        struct sim_elem elem;
        CN_TRY(alg_get_u64(&sim->touched, sim->at++, &wgt));
        CN_TRY(alg_get(&sim->cand, wgt, &elem));
        CN_TRY(alg_adj_range(core, 0, sim->source, &low, &high));
        CN_TRY(alg_adj_range(core, 0, wgt, &wlo, &whi));
        uint8_t key[16];
        sim_key(key, sim_score(sim->metric, &elem, high - low, whi - wlo), wgt);
        return pc_pq_push(&sim->top, key);
    }
    uint8_t key[16];
    cn_status status = sim->at < sim->k ? pc_pq_pop_min(&sim->top, key) : CN_EOF;
    if (status == CN_EOF) {
        alg_state_close(run, &sim->top);
        sim->in_source = false;
        sim->phase = SIM_SPREAD;
        sim->emitted++;
        alg_unit_end(run);
        return CN_OK;
    }
    CN_TRY(status);
    uint64_t bits = ~base_be64(key);
    double score = 0;
    memcpy(&score, &bits, 8);
    sim->at++;
    return sim_emit(run, sim->source, base_be64(key + 8), score);
}

static cn_status similarity_step(struct alg_run *run, struct sch_wait_desc *, bool *done)
{
    struct similarity *sim = alg_self(run);
    while (!*done && !alg_tick(alg_core_of(run))) CN_TRY(sim_phase(run, sim, done));
    return CN_OK;
}

static const struct func_column sim_cols[] = {ALG_COL("node1", FMT_TAG_NODE, false),
                                              ALG_COL("node2", FMT_TAG_NODE, false),
                                              ALG_COL("score", FMT_TAG_FLOAT, false)};
const struct alg_desc alg_similarity = {
    "similarity",   2, ALG_SIMPLE_VIEW, sim_cols, 3, sizeof(struct similarity), similarity_plan, similarity_start,
    similarity_step};
