#include "refused.h"

#include <stddef.h>
#include <string.h>

#include "alg_internal.h"
#include "ckpt.h"

struct refusal refusal;

static cn_status refused(cn_status status)
{
    return ++refusal.calls == refusal.at ? CN_ERR_NO_FRAME : status;
}

static bool refuse(void)
{
    return refused(CN_OK) != CN_OK;
}

// Calls that only the task of a job makes. The run's have moved it on when they are refused.
#define alg_run_step(...)        refused(alg_run_step(__VA_ARGS__))
#define alg_run_save(...)        refused(alg_run_save(__VA_ARGS__))
#define alg_run_open(...)        (refuse() ? CN_ERR_NO_FRAME : alg_run_open(__VA_ARGS__))
#define store_del(...)           (refuse() ? CN_ERR_NO_FRAME : store_del(__VA_ARGS__))
#define txn_begin_task(...)      (refuse() ? CN_ERR_NO_FRAME : txn_begin_task(__VA_ARGS__))
#define txn_begin_view_task(...) (refuse() ? CN_ERR_NO_FRAME : txn_begin_view_task(__VA_ARGS__))

// NOLINTNEXTLINE(bugprone-suspicious-include)
#include <alg_job.c>
