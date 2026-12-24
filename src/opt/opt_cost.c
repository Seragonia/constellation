/* Cost arithmetic, the one chooser among candidates, and the staleness test of recorded counts. */
#include "opt_internal.h"

double opt_clamp(double value)
{
    if (!(value >= 0)) return value < 0 ? 0 : OPT_CLAMP_MAX; // NaN counts as the top: never chosen by accident
    return value > OPT_CLAMP_MAX ? OPT_CLAMP_MAX : value;
}

double opt_mul(double lhs, double rhs)
{
    return opt_clamp(lhs * rhs);
}

double opt_add(double lhs, double rhs)
{
    return opt_clamp(lhs + rhs);
}

double opt_min(double lhs, double rhs)
{
    return lhs < rhs ? lhs : rhs;
}

double opt_max(double lhs, double rhs)
{
    return lhs > rhs ? lhs : rhs;
}

static double opt_div(double lhs, double rhs)
{
    return opt_clamp(rhs > 0 ? lhs / rhs : lhs);
}

double opt_cost(const struct opt_costs *costs, const struct opt_work *work)
{
    double depth = work->qd_eff >= 1 ? work->qd_eff : 1;
    double cost = opt_div(opt_mul(work->pages_random, costs->t_rand_us), depth);
    cost = opt_add(cost, opt_div(work->bytes_seq, costs->seq_bytes_per_us));
    cost = opt_add(cost, opt_mul(work->rows, work->t_row_us));
    double per_byte = opt_add(opt_div(1, costs->write_bytes_per_us), opt_div(work->passes, costs->seq_bytes_per_us));
    return opt_add(cost, opt_mul(work->temp_bytes, per_byte));
}

static bool opt_before(double lhs, uint64_t lhs_ordinal, double rhs, uint64_t rhs_ordinal)
{
    return lhs < rhs || (lhs == rhs && lhs_ordinal < rhs_ordinal);
}

uint32_t opt_pick(const struct opt_cand *cands, uint32_t n)
{
    CN_ASSERT(n > 0);
    uint32_t best = 0;
    for (uint32_t i = 1; i < n; i++)
        if (opt_before(cands[i].cost, cands[i].ordinal, cands[best].cost, cands[best].ordinal)) best = i;
    double cheapest = cands[best].cost;
    if (!(cands[best].upper > opt_mul(100, cheapest))) return best;
    // The estimate may be badly wrong, so among the near-cheapest, take the one whose worst case is smallest.
    uint32_t safe = best;
    for (uint32_t i = 0; i < n; i++)
        if (cands[i].cost <= opt_mul(2, cheapest) &&
            opt_before(cands[i].upper, cands[i].ordinal, cands[safe].upper, cands[safe].ordinal))
            safe = i;
    return safe;
}

void opt_spill(uint16_t kind, double rows, uint64_t width, double *temp_bytes, double *passes)
{
    *temp_bytes = 0;
    *passes = 0;
    const struct exec_op_decl *decl = exec_op_decl_get(kind);
    bool sorts = kind == PLAN_OP_JOIN || kind == PLAN_OP_AGGREGATE || kind == PLAN_OP_DISTINCT;
    if (decl == nullptr || (!(decl->flags & EXEC_OP_BLOCKING) && !sorts)) return;
    double bytes = opt_mul(rows, opt_mul((double)(width > 0 ? width : 1), OPT_ROW_BYTES));
    double memory = (double)(decl->want_slabs > 0 ? decl->want_slabs : 1) * (double)MEM_SLAB_BYTES;
    if (bytes <= memory) return;
    *temp_bytes = bytes;
    // Runs of one memory load each, merged fanout at a time. This is a loop rather than log(), so every platform counts
    // the same.
    double runs = bytes / memory, fanout = decl->want_slabs > 2 ? decl->want_slabs - 1 : 2;
    while (runs > 1 && *passes < 64) {
        runs = runs / fanout;
        *passes += 1;
    }
}

static int opt_cand_cmp(double lhs, uint64_t lhs_ordinal, double rhs, uint64_t rhs_ordinal)
{
    if (lhs != rhs) return lhs < rhs ? -1 : 1;
    return lhs_ordinal < rhs_ordinal ? -1 : lhs_ordinal > rhs_ordinal;
}

void opt_pick_min(struct opt_pick_run *run, const struct opt_cand *cand, uint64_t pos)
{
    if (!run->any || opt_cand_cmp(cand->cost, cand->ordinal, run->best.cost, run->best.ordinal) < 0) {
        run->best = *cand;
        run->safe = *cand;
        run->safe_at = pos;
    }
    run->any = true;
}

void opt_pick_safe(struct opt_pick_run *run, const struct opt_cand *cand, uint64_t pos)
{
    if (!(run->best.upper > opt_mul(100, run->best.cost))) return;
    if (cand->cost <= opt_mul(2, run->best.cost) &&
        opt_cand_cmp(cand->upper, cand->ordinal, run->safe.upper, run->safe.ordinal) < 0) {
        run->safe = *cand;
        run->safe_at = pos;
    }
}

uint64_t opt_pick_result(const struct opt_pick_run *run)
{
    return run->safe_at;
}

bool opt_count_moved(int64_t then, int64_t now)
{
    unsigned __int128 before = (uint64_t)(then < 0 ? 0 : then) + 1u, after = (uint64_t)(now < 0 ? 0 : now) + 1u;
    unsigned __int128 small = before < after ? before : after, large = before < after ? after : before;
    return large > small * OPT_STALE_FACTOR;
}
