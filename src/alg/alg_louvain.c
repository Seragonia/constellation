/* louvain and leiden: node-order moves with exact integer gains on each level, leiden's refinement, then contraction by
 * the sorter. */
#include <stdlib.h>

#include "alg_internal.h"

enum : uint32_t { LV_BUF = 1024 };
enum : uint8_t {
    LV_DEGREE,
    LV_MOVE,
    LV_HUB,
    LV_REXT,
    LV_REFINE,
    LV_RHUB,
    LV_RPICK,
    LV_RENUMBER,
    LV_CONTRACT,
    LV_SORT,
    LV_READ
};

struct lv_arc {
    uint64_t nbr, weight;
};

struct lv_count {
    uint64_t comm, weight;
};

enum : uint32_t { LV_K, LV_COMM, LV_TOT, LV_NEWIDX, LV_LABEL, LV_FIELDS };
/* Leiden's refined partition. By node, it holds the refined community. By refined community, it holds the total, the
 * links to the rest of its community and the size. By community, it holds the output label (pos + 1) and the first
 * refined index (+ 1). By next-level node, it holds the community the node starts in. */
enum : uint32_t { RF_COMM, RF_TOT, RF_EXT, RF_SIZE, RF_PLABEL, RF_PIDX, RF_INIT, RF_FIELDS };

/* One level's graph and partition. Level 0 reads its arcs from the simple view. */
struct lv_level {
    struct pc_array off, adj, self; /* not opened at level 0 */
    struct pc_array node;           /* lv_node per node; tot, newidx and label are indexed by community */
    uint64_t n;
};

struct louvain {
    struct lv_level lv[2];
    struct pc_array map; /* original rank -> node of the current level, from level 1 */
    struct sorter sort;
    struct pc_array refined;
    struct pc_queue cands; /* a refining hub's candidates */
    unsigned __int128 cand_sum, cand_target;
    uint64_t tot_comm, ext_own;
    uint64_t level, at, lo, hi, pos, two_m, moves, level_moves, next, n_arcs, next_node;
    uint64_t own, k_own, k_in_own;
    __int128 best_gain;
    uint64_t best;
    bool have_best, sorter_open, leiden, refined_open;
    bool *done;
    struct alg_core *core; /* both set by each step */
    uint8_t cur, phase;
    uint32_t n_buf;
    struct lv_count buf[LV_BUF];
};

static cn_status louvain_plan(struct alg_run *run, struct alg_estimate *out)
{
    struct alg_core *core = alg_core_of(run);
    CN_TRY(alg_opts_check(core, nullptr, 0));
    if (core->args.weight_prop != 0) return alg_fail(core, CN_ERR_ARGUMENT, "%s takes no weight", core->desc->name);
    out->state_bytes = 72 * core->est_nodes + 32 * core->est_rels;
    out->temp_bytes = 48 * core->est_rels;
    out->page_reads_per_pass = 2 * core->est_rels;
    out->passes = UINT64_MAX;
    out->rows_lo = core->est_nodes;
    out->resumable_mid_run = true;
    return CN_OK;
}

static cn_status leiden_plan(struct alg_run *run, struct alg_estimate *out)
{
    CN_TRY(louvain_plan(run, out));
    out->state_bytes += 8ull * RF_FIELDS * alg_core_of(run)->est_nodes;
    return CN_OK;
}

static cn_status level_open(struct alg_run *run, struct lv_level *level, uint64_t n)
{
    level->n = n;
    return alg_state_array(run, &level->node, 8 * LV_FIELDS, true);
}

static void level_close(struct alg_run *run, struct lv_level *level, bool arcs)
{
    if (arcs) {
        alg_state_close(run, &level->off);
        alg_state_close(run, &level->adj);
        alg_state_close(run, &level->self);
    }
    alg_state_close(run, &level->node);
}

static cn_status lv_get(struct louvain *louv, uint32_t field, uint64_t slot, uint64_t *out)
{
    uint64_t elem[LV_FIELDS];
    CN_TRY(alg_read(louv->core, &louv->lv[louv->cur].node, slot, elem));
    *out = elem[field];
    return CN_OK;
}

static cn_status lv_set(struct louvain *louv, uint32_t field, uint64_t slot, uint64_t value)
{
    struct pc_array *node = &louv->lv[louv->cur].node;
    uint64_t elem[LV_FIELDS];
    CN_TRY(alg_read(louv->core, node, slot, elem));
    elem[field] = value;
    return alg_write(louv->core, node, slot, elem);
}

static cn_status louvain_start(struct alg_run *run)
{
    const struct alg_core *core = alg_core_of(run);
    struct louvain *louv = alg_self(run);
    CN_TRY(alg_state_array(run, &louv->map, 8, true));
    return level_open(run, &louv->lv[0], core->n_nodes);
}

static cn_status leiden_start(struct alg_run *run)
{
    struct louvain *louv = alg_self(run);
    louv->leiden = true;
    return louvain_start(run);
}

static cn_status rf_get(struct louvain *louv, uint32_t field, uint64_t slot, uint64_t *out)
{
    uint64_t elem[RF_FIELDS];
    CN_TRY(alg_read(louv->core, &louv->refined, slot, elem));
    *out = elem[field];
    return CN_OK;
}

static cn_status rf_set(struct louvain *louv, uint32_t field, uint64_t slot, uint64_t value)
{
    uint64_t elem[RF_FIELDS];
    CN_TRY(alg_read(louv->core, &louv->refined, slot, elem));
    elem[field] = value;
    return alg_write(louv->core, &louv->refined, slot, elem);
}

static cn_status lv_range(struct louvain *louv, struct alg_core *core, uint64_t node, uint64_t *low, uint64_t *high)
{
    if (louv->level == 0) return alg_adj_range(core, 0, node, low, high);
    struct pc_array *off = &louv->lv[louv->cur].off;
    CN_TRY(alg_read(core, off, node, low));
    return alg_read(core, off, node + 1, high);
}

static cn_status lv_arc(struct louvain *louv, struct alg_core *core, uint64_t idx, struct lv_arc *out)
{
    if (louv->level > 0) return alg_read(core, &louv->lv[louv->cur].adj, idx, out);
    out->weight = 1;
    return alg_adj_far(core, 0, idx, &out->nbr);
}

static cn_status lv_self(struct louvain *louv, uint64_t node, uint64_t *out)
{
    *out = 0;
    return louv->level == 0 ? CN_OK : alg_read(louv->core, &louv->lv[louv->cur].self, node, out);
}

/* Degrees, starting communities and 2m, one node per call. Leiden's levels after the first start in the communities of
 * the level before. */
static cn_status lv_degree(struct alg_run *run, struct louvain *louv, struct alg_core *core)
{
    const struct lv_level *level = &louv->lv[louv->cur];
    if (louv->at == level->n) {
        if (louv->refined_open) alg_state_close(run, &louv->refined);
        louv->refined_open = false;
        louv->at = louv->moves = louv->level_moves = 0;
        louv->phase = LV_MOVE;
        return CN_OK;
    }
    uint64_t low = 0, high = 0, kdeg = 0;
    CN_TRY(lv_range(louv, core, louv->at, &low, &high));
    CN_TRY(lv_self(louv, louv->at, &kdeg));
    for (uint64_t i = low; i < high; i++) {
        struct lv_arc arc;
        CN_TRY(lv_arc(louv, core, i, &arc));
        kdeg += arc.weight;
    }
    uint64_t comm = louv->at, tot = 0;
    if (louv->refined_open) {
        CN_TRY(rf_get(louv, RF_INIT, louv->at, &comm));
        CN_TRY(lv_get(louv, LV_TOT, comm, &tot));
    }
    CN_TRY(lv_set(louv, LV_K, louv->at, kdeg));
    CN_TRY(lv_set(louv, LV_TOT, comm, tot + kdeg));
    CN_TRY(lv_set(louv, LV_COMM, louv->at, comm));
    if (louv->level == 0) louv->two_m += kdeg;
    louv->at++;
    return CN_OK;
}

/* The gain of joining c, times 2m^2: 2m * k_ic - k_i * tot(c). */
static __int128 lv_gain(const struct louvain *louv, uint64_t k_ic, uint64_t tot)
{
    return (__int128)louv->two_m * k_ic - (__int128)louv->k_own * tot;
}

/* Takes one neighbouring community with the node's links into it, and keeps the best community other than its own, with
 * the smallest id on ties. */
static cn_status lv_candidate(struct louvain *louv, uint64_t comm, uint64_t k_ic)
{
    if (comm == louv->own) {
        louv->k_in_own = k_ic;
        return CN_OK;
    }
    uint64_t tot = 0;
    CN_TRY(lv_get(louv, LV_TOT, comm, &tot));
    __int128 gain = lv_gain(louv, k_ic, tot);
    if (!louv->have_best || gain > louv->best_gain || (gain == louv->best_gain && comm < louv->best)) {
        louv->best = comm;
        louv->best_gain = gain;
        louv->have_best = true;
    }
    return CN_OK;
}

/* Moves the node when the best gain beats staying by more than 1e-12 of modularity. */
static cn_status lv_decide(struct alg_run *run, struct louvain *louv)
{
    const struct lv_level *level = &louv->lv[louv->cur];
    uint64_t tot_own = 0;
    CN_TRY(lv_get(louv, LV_TOT, louv->own, &tot_own));
    uint64_t target = louv->own;
    if (louv->have_best) {
        __int128 stay = lv_gain(louv, louv->k_in_own, tot_own);
        double margin = alg_i128_f64(louv->best_gain - stay);
        double scale = (double)louv->two_m * (double)louv->two_m / 2.0;
        if (margin > 1e-12 * scale) target = louv->best;
    }
    if (target != louv->own) {
        uint64_t tot = 0;
        CN_TRY(lv_get(louv, LV_TOT, target, &tot));
        CN_TRY(lv_set(louv, LV_TOT, target, tot + louv->k_own));
        CN_TRY(lv_set(louv, LV_COMM, louv->at, target));
        louv->moves++;
    } else {
        CN_TRY(lv_set(louv, LV_TOT, louv->own, tot_own + louv->k_own));
    }
    louv->at++;
    louv->pos = 0;
    if (louv->at < level->n) return CN_OK;
    // A pass is one unit.
    alg_unit_end(run);
    louv->at = 0;
    louv->level_moves += louv->moves;
    if (louv->moves > 0) {
        louv->moves = 0;
        return CN_OK;
    }
    // A level without a move ends the run. Level 0 still reports its singletons.
    if (louv->level_moves == 0 && louv->level > 0) {
        *louv->done = true;
        return CN_OK;
    }
    louv->next = 0;
    if (!louv->leiden) {
        louv->phase = LV_RENUMBER;
        return CN_OK;
    }
    louv->phase = LV_REXT;
    louv->refined_open = true;
    return alg_state_array(run, &louv->refined, 8 * RF_FIELDS, true);
}

static int count_cmp(const void *first, const void *second)
{
    uint64_t lhs = ((const struct lv_count *)first)->comm, rhs = ((const struct lv_count *)second)->comm;
    return (lhs > rhs) - (lhs < rhs);
}

/* The sorter sums equal weights. */
static cn_status open_sum_sorter(struct alg_run *run, struct louvain *louv, uint32_t key_len)
{
    const struct sort_spec spec = {
        .slabs = ALG_SORT_SLABS, .prefix_len = key_len, .limit = UINT64_MAX, .combine = alg_sum_u64};
    louv->sorter_open = true;
    return alg_state_sorter(run, &louv->sort, &spec);
}

/* One node's move: its links per neighbouring community are counted in the control block or, for a hub, by the
 * sorter. */
static cn_status lv_move(struct alg_run *run, struct louvain *louv, struct alg_core *core)
{
    if (louv->pos == 0) {
        CN_TRY(lv_range(louv, core, louv->at, &louv->lo, &louv->hi));
        CN_TRY(lv_get(louv, LV_COMM, louv->at, &louv->own));
        CN_TRY(lv_get(louv, LV_K, louv->at, &louv->k_own));
        uint64_t tot = 0;
        CN_TRY(lv_get(louv, LV_TOT, louv->own, &tot));
        CN_TRY(lv_set(louv, LV_TOT, louv->own, tot - louv->k_own));
        louv->have_best = false;
        louv->k_in_own = 0;
        louv->n_buf = 0;
        louv->pos = louv->lo + 1;
        if (louv->hi - louv->lo > LV_BUF) {
            CN_TRY(open_sum_sorter(run, louv, 8));
            louv->phase = LV_HUB;
        }
        return CN_OK;
    }
    if (louv->pos - 1 < louv->hi) {
        struct lv_arc arc;
        CN_TRY(lv_arc(louv, core, louv->pos - 1, &arc));
        louv->pos++;
        if (arc.nbr == louv->at) return CN_OK;
        CN_TRY(lv_get(louv, LV_COMM, arc.nbr, &louv->buf[louv->n_buf].comm));
        louv->buf[louv->n_buf++].weight = arc.weight;
        return CN_OK;
    }
    qsort(louv->buf, louv->n_buf, sizeof louv->buf[0], count_cmp);
    for (uint32_t i = 0; i < louv->n_buf;) {
        uint64_t comm = louv->buf[i].comm, sum = 0;
        for (; i < louv->n_buf && louv->buf[i].comm == comm; i++) sum += louv->buf[i].weight;
        CN_TRY(lv_candidate(louv, comm, sum));
    }
    return lv_decide(run, louv);
}

/* The hub's next (community, link weight) of the sorter once its arcs are in; CN_PENDING while the sort goes on, CN_EOF
 * past the last with the sorter closed. */
static cn_status hub_next(struct alg_run *run, struct louvain *louv, uint64_t *comm, uint64_t *weight)
{
    if (louv->pos - 1 == louv->hi) {
        bool ready = false;
        CN_TRY(sort_finish_step(&louv->sort, &ready));
        if (ready) louv->pos++;
        return CN_PENDING;
    }
    cn_slice key, payload;
    const cn_status status = sort_next(&louv->sort, &key, &payload);
    if (status == CN_EOF) {
        alg_state_close(run, &louv->sort);
        louv->sorter_open = false;
    }
    CN_TRY(status);
    *comm = base_be64(key.ptr);
    memcpy(weight, payload.ptr, 8);
    return CN_OK;
}

static cn_status lv_hub(struct alg_run *run, struct louvain *louv, struct alg_core *core)
{
    if (louv->pos - 1 < louv->hi) {
        struct lv_arc arc;
        CN_TRY(lv_arc(louv, core, louv->pos - 1, &arc));
        louv->pos++;
        if (arc.nbr == louv->at) return CN_OK;
        uint64_t comm = 0;
        uint8_t key[8];
        CN_TRY(lv_get(louv, LV_COMM, arc.nbr, &comm));
        base_put_be64(key, comm);
        return alg_sort_add(core, &louv->sort, key, 8, (const uint8_t *)&arc.weight, 8);
    }
    uint64_t comm = 0, weight = 0;
    const cn_status status = hub_next(run, louv, &comm, &weight);
    if (status == CN_PENDING) return CN_OK;
    if (status == CN_EOF) {
        louv->phase = LV_MOVE;
        return lv_decide(run, louv);
    }
    CN_TRY(status);
    return lv_candidate(louv, comm, weight);
}

/* Leiden's refinement: every node starts alone in its refined community, one node per call. */
static cn_status lv_rext(struct louvain *louv, struct alg_core *core)
{
    const struct lv_level *level = &louv->lv[louv->cur];
    if (louv->at == level->n) {
        louv->at = louv->pos = 0;
        louv->phase = LV_REFINE;
        return CN_OK;
    }
    uint64_t node = louv->at++, low = 0, high = 0, comm = 0, kdeg = 0, ext = 0;
    CN_TRY(lv_range(louv, core, node, &low, &high));
    CN_TRY(lv_get(louv, LV_COMM, node, &comm));
    CN_TRY(lv_get(louv, LV_K, node, &kdeg));
    for (uint64_t i = low; i < high; i++) {
        struct lv_arc arc;
        uint64_t other = 0;
        CN_TRY(lv_arc(louv, core, i, &arc));
        if (arc.nbr == node) continue;
        CN_TRY(lv_get(louv, LV_COMM, arc.nbr, &other));
        if (other == comm) ext += arc.weight;
    }
    CN_TRY(rf_set(louv, RF_COMM, node, node));
    CN_TRY(rf_set(louv, RF_TOT, node, kdeg));
    CN_TRY(rf_set(louv, RF_EXT, node, ext));
    return rf_set(louv, RF_SIZE, node, 1);
}

/* Well connected in its community: ext links to the rest of it, at least tot * (tot(community) - tot) / 2m. */
static bool rf_connected(const struct louvain *louv, uint64_t ext, uint64_t tot)
{
    return (unsigned __int128)louv->two_m * ext >= (unsigned __int128)tot * (louv->tot_comm - tot);
}

/* The gain of a neighbouring refined community when it is well connected and the gain is positive, else 0. */
static cn_status rf_gain(struct louvain *louv, uint64_t comm, uint64_t k_ic, unsigned __int128 *gain)
{
    uint64_t tot = 0, ext = 0;
    *gain = 0;
    CN_TRY(rf_get(louv, RF_TOT, comm, &tot));
    CN_TRY(rf_get(louv, RF_EXT, comm, &ext));
    __int128 val = lv_gain(louv, k_ic, tot);
    if (val > 0 && rf_connected(louv, ext, tot)) *gain = (unsigned __int128)val;
    return CN_OK;
}

/* The random word picks a candidate with probability proportional to its gain, through a target in [0, sum). The gains
 * add up to at most 2m * k < 2^128. */
static void rf_target(const struct alg_core *core, struct louvain *louv)
{
    unsigned __int128 word = alg_rng(core->args.seed, louv->level, louv->at);
    louv->cand_target = word * (uint64_t)(louv->cand_sum >> 64) + ((word * (uint64_t)louv->cand_sum) >> 64);
    louv->cand_sum = 0;
}

/* The second pass over the candidates: the node joins the one where the running sum passes the target. */
static cn_status rf_take(struct louvain *louv, uint64_t comm, uint64_t k_ic, bool *taken)
{
    unsigned __int128 gain = 0;
    *taken = false;
    CN_TRY(rf_gain(louv, comm, k_ic, &gain));
    louv->cand_sum += gain;
    if (gain == 0 || louv->cand_sum <= louv->cand_target) return CN_OK;
    *taken = true;
    uint64_t tot = 0, ext = 0, size = 0;
    CN_TRY(rf_get(louv, RF_TOT, comm, &tot));
    CN_TRY(rf_get(louv, RF_EXT, comm, &ext));
    CN_TRY(rf_get(louv, RF_SIZE, comm, &size));
    CN_TRY(rf_set(louv, RF_TOT, comm, tot + louv->k_own));
    CN_TRY(rf_set(louv, RF_EXT, comm, ext + louv->ext_own - 2 * k_ic));
    CN_TRY(rf_set(louv, RF_SIZE, comm, size + 1));
    CN_TRY(rf_set(louv, RF_COMM, louv->at, comm));
    return rf_set(louv, RF_SIZE, louv->at, 0);
}

static void rf_next(struct louvain *louv)
{
    louv->at++;
    louv->pos = 0;
    if (louv->at < louv->lv[louv->cur].n) return;
    louv->at = 0;
    louv->phase = LV_RENUMBER;
}

/* The next arc of the refining node. *keep is set when the neighbour is in the same community, and *comm is the
 * neighbour's refined community. */
static cn_status rf_arc(struct louvain *louv, struct alg_core *core, struct lv_arc *arc, uint64_t *comm, bool *keep)
{
    uint64_t other = 0;
    *keep = false;
    CN_TRY(lv_arc(louv, core, louv->pos - 1, arc));
    louv->pos++;
    if (arc->nbr == louv->at) return CN_OK;
    CN_TRY(lv_get(louv, LV_COMM, arc->nbr, &other));
    if (other != louv->own) return CN_OK;
    *keep = true;
    return rf_get(louv, RF_COMM, arc->nbr, comm);
}

/* One node: a node still alone and well connected joins a refined community of its community. Its links are counted in
 * the control block or, for a hub, by the sorter. */
static cn_status lv_refine(struct alg_run *run, struct louvain *louv, struct alg_core *core)
{
    const struct lv_level *level = &louv->lv[louv->cur];
    if (louv->at == level->n) {
        louv->phase = LV_RENUMBER;
        return CN_OK;
    }
    if (louv->pos == 0) {
        uint64_t comm = 0, size = 0;
        CN_TRY(rf_get(louv, RF_COMM, louv->at, &comm));
        CN_TRY(rf_get(louv, RF_SIZE, louv->at, &size));
        CN_TRY(rf_get(louv, RF_EXT, louv->at, &louv->ext_own));
        CN_TRY(lv_get(louv, LV_COMM, louv->at, &louv->own));
        CN_TRY(lv_get(louv, LV_K, louv->at, &louv->k_own));
        CN_TRY(lv_get(louv, LV_TOT, louv->own, &louv->tot_comm));
        if (comm != louv->at || size != 1 || !rf_connected(louv, louv->ext_own, louv->k_own)) {
            rf_next(louv);
            return CN_OK;
        }
        CN_TRY(lv_range(louv, core, louv->at, &louv->lo, &louv->hi));
        louv->n_buf = 0;
        louv->cand_sum = 0;
        louv->pos = louv->lo + 1;
        if (louv->hi - louv->lo > LV_BUF) {
            CN_TRY(open_sum_sorter(run, louv, 8));
            CN_TRY(alg_state_queue(run, &louv->cands, sizeof(struct lv_count)));
            louv->phase = LV_RHUB;
        }
        return CN_OK;
    }
    if (louv->pos - 1 < louv->hi) {
        struct lv_arc arc;
        uint64_t comm = 0;
        bool keep = false;
        CN_TRY(rf_arc(louv, core, &arc, &comm, &keep));
        if (keep) louv->buf[louv->n_buf++] = (struct lv_count){comm, arc.weight};
        return CN_OK;
    }
    qsort(louv->buf, louv->n_buf, sizeof louv->buf[0], count_cmp);
    uint32_t kept = 0;
    for (uint32_t i = 0; i < louv->n_buf;) {
        uint64_t comm = louv->buf[i].comm, sum = 0;
        unsigned __int128 gain = 0;
        for (; i < louv->n_buf && louv->buf[i].comm == comm; i++) sum += louv->buf[i].weight;
        louv->buf[kept++] = (struct lv_count){comm, sum};
        CN_TRY(rf_gain(louv, comm, sum, &gain));
        louv->cand_sum += gain;
    }
    if (louv->cand_sum > 0) {
        rf_target(core, louv);
        bool taken = false;
        for (uint32_t i = 0; i < kept && !taken; i++)
            CN_TRY(rf_take(louv, louv->buf[i].comm, louv->buf[i].weight, &taken));
    }
    rf_next(louv);
    return CN_OK;
}

/* A hub's refinement: the sorter sums its links per refined community, and the queue keeps the candidates for the
 * pick. */
static cn_status lv_rhub(struct alg_run *run, struct louvain *louv, struct alg_core *core)
{
    if (louv->pos - 1 < louv->hi) {
        struct lv_arc arc;
        uint64_t comm = 0;
        bool keep = false;
        CN_TRY(rf_arc(louv, core, &arc, &comm, &keep));
        if (!keep) return CN_OK;
        uint8_t key[8];
        base_put_be64(key, comm);
        return alg_sort_add(core, &louv->sort, key, 8, (const uint8_t *)&arc.weight, 8);
    }
    uint64_t comm = 0, weight = 0;
    const cn_status status = hub_next(run, louv, &comm, &weight);
    if (status == CN_PENDING) return CN_OK;
    if (status == CN_EOF) {
        louv->phase = LV_RPICK;
        if (louv->cand_sum > 0) rf_target(core, louv);
        return CN_OK;
    }
    CN_TRY(status);
    const struct lv_count cand = {comm, weight};
    unsigned __int128 gain = 0;
    CN_TRY(rf_gain(louv, cand.comm, cand.weight, &gain));
    if (gain == 0) return CN_OK;
    louv->cand_sum += gain;
    return pc_queue_push(&louv->cands, &cand);
}

static cn_status lv_rpick(struct alg_run *run, struct louvain *louv)
{
    struct lv_count cand;
    bool taken = false;
    cn_status status = pc_queue_pop(&louv->cands, &cand);
    if (status != CN_EOF) {
        CN_TRY(status);
        CN_TRY(rf_take(louv, cand.comm, cand.weight, &taken));
        if (!taken) return CN_OK;
    }
    alg_state_close(run, &louv->cands);
    louv->phase = LV_REFINE;
    rf_next(louv);
    return CN_OK;
}

/* The community of each original node at this level, numbered by its smallest original node, one node per call. */
static cn_status lv_renumber(struct alg_run *run, struct louvain *louv, struct alg_core *core, bool *done)
{
    const struct lv_level *level = &louv->lv[louv->cur];
    if (louv->at == core->n_nodes) {
        alg_unit_end(run);
        louv->at = 0;
        if (louv->level_moves == 0 || louv->next == level->n) {
            *done = true;
            return CN_OK;
        }
        louv->phase = LV_CONTRACT;
        return CN_OK;
    }
    uint64_t pos = louv->at++, cur = pos, comm = 0, group = 0, idx = 0, label = 0, id = 0;
    if (louv->level > 0) CN_TRY(alg_get_u64(&louv->map, pos, &cur));
    CN_TRY(lv_get(louv, LV_COMM, cur, &comm));
    group = comm;
    if (louv->leiden) CN_TRY(rf_get(louv, RF_COMM, cur, &group));
    CN_TRY(lv_get(louv, LV_NEWIDX, group, &idx));
    if (idx == 0) {
        idx = ++louv->next;
        CN_TRY(lv_set(louv, LV_NEWIDX, group, idx));
        CN_TRY(lv_set(louv, LV_LABEL, idx - 1, pos));
    }
    CN_TRY(alg_set_u64(&louv->map, pos, idx - 1));
    CN_TRY(lv_get(louv, LV_LABEL, idx - 1, &label));
    if (louv->leiden) {
        // Leiden aggregates by refined community but outputs the name of the community.
        CN_TRY(rf_get(louv, RF_PLABEL, comm, &label));
        if (label == 0) {
            label = pos + 1;
            CN_TRY(rf_set(louv, RF_PLABEL, comm, label));
        }
        label--;
    }
    CN_TRY(alg_core_id(core, label, &id));
    val_ref row[3] = {{0}, val_int((int64_t)id), val_int((int64_t)louv->level)};
    CN_TRY(alg_node_value(core, pos, &row[0]));
    ALG_EMIT(run, row, 3);
    return CN_OK;
}

/* The next-level node of a node: that of its community or, under leiden, that of its refined community. */
static cn_status lv_newidx(struct louvain *louv, uint64_t node, uint64_t *out)
{
    uint64_t group = 0;
    CN_TRY(lv_get(louv, LV_COMM, node, &group));
    if (louv->leiden) CN_TRY(rf_get(louv, RF_COMM, node, &group));
    return lv_get(louv, LV_NEWIDX, group, out);
}

/* A leiden next-level node starts in the community that its first refined community belongs to. */
static cn_status rf_inherit(struct louvain *louv, uint64_t node, uint64_t idx)
{
    uint64_t comm = 0, first = 0;
    CN_TRY(lv_get(louv, LV_COMM, node, &comm));
    CN_TRY(rf_get(louv, RF_PIDX, comm, &first));
    if (first == 0) {
        first = idx;
        CN_TRY(rf_set(louv, RF_PIDX, comm, first));
    }
    return rf_set(louv, RF_INIT, idx - 1, first - 1);
}

static cn_status contract_add(struct alg_core *core, struct louvain *louv, uint64_t lhs, uint64_t rhs, uint64_t weight)
{
    uint8_t key[16];
    base_put_be64(key, lhs);
    base_put_be64(key + 8, rhs);
    return alg_sort_add(core, &louv->sort, key, 16, (const uint8_t *)&weight, 8);
}

/* Writes a summed pair: offsets up to its first node, then a self weight or an arc. */
static cn_status contract_put(struct louvain *louv, struct lv_level *next, uint64_t from, uint64_t dest,
                              uint64_t weight)
{
    while (louv->next_node <= from) CN_TRY(alg_write_u64(louv->core, &next->off, louv->next_node++, louv->n_arcs));
    if (from == dest) return alg_write_u64(louv->core, &next->self, from, weight);
    const struct lv_arc arc = {dest, weight};
    return alg_write(louv->core, &next->adj, louv->n_arcs++, &arc);
}

/* Contraction: every arc and self weight to its communities' pair, summed by the sorter, then read as the next
 * level's arcs (a != b) and self weights (a == b). */
static cn_status lv_contract(struct alg_run *run, struct louvain *louv, struct alg_core *core)
{
    struct lv_level *level = &louv->lv[louv->cur];
    struct lv_level *next = &louv->lv[louv->cur ^ 1];
    if (louv->phase == LV_CONTRACT) {
        // Opened after the renumbering's unit end, so a stop there holds no sorter.
        if (!louv->sorter_open) return open_sum_sorter(run, louv, 16);
        if (louv->at == level->n) {
            louv->phase = LV_SORT;
            return CN_OK;
        }
        uint64_t xval = louv->at, lhs = 0, low = 0, high = 0, self = 0;
        CN_TRY(lv_newidx(louv, xval, &lhs));
        if (louv->pos == 0) {
            if (louv->leiden) CN_TRY(rf_inherit(louv, xval, lhs));
            CN_TRY(lv_self(louv, xval, &self));
            if (self > 0) CN_TRY(contract_add(core, louv, lhs - 1, lhs - 1, self));
            CN_TRY(lv_range(louv, core, xval, &low, &high));
            louv->pos = low + 1;
            louv->hi = high;
            return CN_OK;
        }
        if (louv->pos - 1 == louv->hi) {
            louv->at++;
            louv->pos = 0;
            return CN_OK;
        }
        struct lv_arc arc;
        uint64_t rhs = 0;
        CN_TRY(lv_arc(louv, core, louv->pos - 1, &arc));
        louv->pos++;
        CN_TRY(lv_newidx(louv, arc.nbr, &rhs));
        return contract_add(core, louv, lhs - 1, rhs - 1, arc.weight);
    }
    if (louv->phase == LV_SORT) {
        bool ready = false;
        CN_TRY(sort_finish_step(&louv->sort, &ready));
        if (!ready) return CN_OK;
        CN_TRY(alg_state_array(run, &next->off, 8, true));
        CN_TRY(alg_state_array(run, &next->adj, sizeof(struct lv_arc), true));
        CN_TRY(alg_state_array(run, &next->self, 8, true));
        louv->n_arcs = louv->next_node = 0;
        louv->phase = LV_READ;
        return CN_OK;
    }
    cn_slice key, payload;
    cn_status status = sort_next(&louv->sort, &key, &payload);
    if (status != CN_EOF) {
        CN_TRY(status);
        uint64_t weight = 0;
        memcpy(&weight, payload.ptr, 8);
        return contract_put(louv, next, base_be64(key.ptr), base_be64(key.ptr + 8), weight);
    }
    while (louv->next_node <= louv->next) CN_TRY(alg_write_u64(core, &next->off, louv->next_node++, louv->n_arcs));
    alg_state_close(run, &louv->sort);
    louv->sorter_open = false;
    level_close(run, level, louv->level > 0);
    CN_TRY(level_open(run, next, louv->next));
    louv->cur ^= 1;
    louv->level++;
    louv->at = louv->pos = 0;
    louv->phase = LV_DEGREE;
    return CN_OK;
}

static cn_status louvain_step(struct alg_run *run, struct sch_wait_desc *, bool *done)
{
    struct alg_core *core = alg_core_of(run);
    struct louvain *louv = alg_self(run);
    louv->done = done;
    louv->core = core;
    while (!*done && !alg_tick(core)) {
        switch (louv->phase) {
        case LV_DEGREE: CN_TRY(lv_degree(run, louv, core)); break;
        case LV_MOVE: CN_TRY(lv_move(run, louv, core)); break;
        case LV_HUB: CN_TRY(lv_hub(run, louv, core)); break;
        case LV_REXT: CN_TRY(lv_rext(louv, core)); break;
        case LV_REFINE: CN_TRY(lv_refine(run, louv, core)); break;
        case LV_RHUB: CN_TRY(lv_rhub(run, louv, core)); break;
        case LV_RPICK: CN_TRY(lv_rpick(run, louv)); break;
        case LV_RENUMBER: CN_TRY(lv_renumber(run, louv, core, done)); break;
        default: CN_TRY(lv_contract(run, louv, core));
        }
    }
    return CN_OK;
}

static const struct func_column louvain_cols[] = {ALG_COL("node", FMT_TAG_NODE, false),
                                                  ALG_COL("community", FMT_TAG_INTEGER, false),
                                                  ALG_COL("level", FMT_TAG_INTEGER, false)};
const struct alg_desc alg_louvain = {
    "louvain", 1, ALG_SIMPLE_VIEW, louvain_cols, 3, sizeof(struct louvain), louvain_plan, louvain_start, louvain_step};
const struct alg_desc alg_leiden = {
    "leiden", 1, ALG_SIMPLE_VIEW, louvain_cols, 3, sizeof(struct louvain), leiden_plan, leiden_start, louvain_step};
