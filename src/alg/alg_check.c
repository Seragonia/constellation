/* The check procedure: the store's model checks of the statement's graph, one row per problem (cn_check at
 * CN_CHECK_FULL). The walk is resumable: a sink that returns CN_PENDING ends the step, and the next step goes on. */
#include <stdio.h>
#include <string.h>

#include "alg_internal.h"

enum : uint32_t { CHECK_LEVEL_PAGES = 1, CHECK_LEVEL_FULL = 2, CHECK_DETAIL_BYTES = 1408 };

struct check_op {
    struct store_check walk;
    struct alg_run *run;
    char detail[CHECK_DETAIL_BYTES];
    bool done;
};

static const char *const check_kinds[] = {
    [STORE_CHECK_ORDER] = "order", [STORE_CHECK_CORRUPT] = "corrupt",     [STORE_CHECK_STAT] = "stat",
    [STORE_CHECK_TWIN] = "twin",   [STORE_CHECK_DUPLICATE] = "duplicate", [STORE_CHECK_MISSING] = "missing",
};
static const char check_hex[] = "0123456789abcdef";

static cn_status check_row(void *ctx, const struct store_check_problem *problem)
{
    struct check_op *op = ctx;
    const int prefix = snprintf(
        op->detail, sizeof op->detail, "graph %llu subject %llu stat %u expected %lld found %lld status %d key ",
        (unsigned long long)problem->graph, (unsigned long long)problem->subject, (unsigned)problem->stat,
        (long long)problem->expected, (long long)problem->found, (int)problem->status);
    const size_t head = (size_t)prefix;
    for (size_t i = 0; i < problem->key.len; i++) {
        op->detail[head + 2 * i] = check_hex[problem->key.ptr[i] >> 4];
        op->detail[head + 2 * i + 1] = check_hex[problem->key.ptr[i] & 15];
    }
    const size_t len = head + 2 * problem->key.len;
    const val_ref row[] = {
        {.tag = FMT_TAG_STRING, .u.s = {(const uint8_t *)"error", 5}},
        {.tag = FMT_TAG_STRING,
         .u.s = {(const uint8_t *)check_kinds[problem->kind], strlen(check_kinds[problem->kind])}},
        alg_null_value(),
        alg_int_value((int64_t)problem->keyspace),
        {.tag = FMT_TAG_STRING, .u.s = {(const uint8_t *)op->detail, len}},
    };
    return alg_emit(op->run, row, 5);
}

static cn_status check_plan(struct alg_run *run, struct alg_estimate *out)
{
    struct alg_core *core = alg_core_of(run);
    static const char *const names[] = {"level"};
    CN_TRY(alg_opts_check(core, names, 1));
    uint64_t level = 0;
    CN_TRY(alg_opt_u64(core, "level", 0, &level));
    if (level == CHECK_LEVEL_PAGES)
        return alg_fail(core, CN_ERR_UNSUPPORTED, "the structure check of CN_CHECK_PAGES is not implemented yet");
    if (level != CHECK_LEVEL_FULL)
        return alg_fail(core, CN_ERR_ARGUMENT, "the check level must be CN_CHECK_PAGES or CN_CHECK_FULL");
    out->state_bytes = sizeof(struct check_op);
    out->passes = 1;
    out->resumable_mid_run = true;
    return CN_OK;
}

static cn_status check_start(struct alg_run *run)
{
    (void)run;
    return CN_OK;
}

static cn_status check_step(struct alg_run *run, struct sch_wait_desc *wait, bool *done)
{
    (void)wait;
    struct alg_core *core = alg_core_of(run);
    struct check_op *op = alg_self(run);
    op->run = run;
    CN_TRY(store_check_graph(core->view, core->ctx, core->args.graph, ALG_TURN_WORK, &op->walk, core->homes, check_row,
                             op, &op->done));
    *done = op->done;
    return CN_OK;
}

static const struct func_column check_cols[] = {
    ALG_COL("severity", FMT_TAG_STRING, false), ALG_COL("kind", FMT_TAG_STRING, false),
    ALG_COL("page", FMT_TAG_INTEGER, true),     ALG_COL("keyspace", FMT_TAG_INTEGER, false),
    ALG_COL("detail", FMT_TAG_STRING, false),
};

const struct alg_desc alg_check = {"check",    1,           ALG_EXACT, check_cols, 5, sizeof(struct check_op),
                                   check_plan, check_start, check_step};
