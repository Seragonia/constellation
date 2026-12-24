#include "refused.h"

#include <stdio.h>
#include <string.h>

#include "alg_internal.h"
#include "exec_internal.h"

struct refusal refusal;

/* A run keeps the status that ended it. */
static cn_status step_refused(struct alg_run *run, struct sch_wait_desc *wait, bool *done)
{
    const cn_status status = alg_run_step(run, wait, done);
    if (++refusal.calls != refusal.at) return status;
    *done = false;
    return alg_core_of(run)->status = CN_ERR_NO_FRAME;
}

static cn_status cells_refused(struct exec_ctx *ctx, const struct exec_batch *from, uint32_t row,
                               struct exec_batch *out, uint32_t first)
{
    return ++refusal.calls == refusal.at ? CN_ERR_NO_FRAME : exec_copy_cells(ctx, from, row, out, first);
}

#define alg_register    refused_alg_register
#define alg_run_step    step_refused
#define exec_copy_cells cells_refused

// The operator's source, not the test of that name beside this file.
#include <alg_op.c> // NOLINT(bugprone-suspicious-include)
