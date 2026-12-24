/* The check procedure. Level 1 walks the pages of the whole database, then level 2 checks the model of the statement's
 * graph. One row per problem. */
#include <stdio.h>
#include <string.h>

#include "alg_internal.h"

enum : uint32_t { CHECK_LEVEL_PAGES = 1, CHECK_LEVEL_FULL = 2, CHECK_DETAIL_BYTES = FMT_INLINE_VALUE_MAX };

struct check_op {
    struct store_check_pages pages;
    struct store_check walk;
    struct alg_run *run;
    char detail[CHECK_DETAIL_BYTES];
    uint64_t graph, from;
    uint32_t level;
    bool pages_done, graph_on, own_done, done;
    bool errors_only; /* no information row: the background check of an open counts its rows as problems */
};

static const char *const check_kinds[] = {
    [STORE_CHECK_ORDER] = "order",
    [STORE_CHECK_CORRUPT] = "corrupt",
    [STORE_CHECK_STAT] = "stat",
    [STORE_CHECK_TWIN] = "twin",
    [STORE_CHECK_DUPLICATE] = "duplicate",
    [STORE_CHECK_MISSING] = "missing",
    [STORE_CHECK_BOUND] = "bound",
    [STORE_CHECK_COUNT] = "count",
    [STORE_CHECK_PAGE_COUNT] = "pages",
    [STORE_CHECK_UNALLOCATED] = "unallocated",
    [STORE_CHECK_UNREACHED] = "unreached",
    [STORE_CHECK_INEXACT] = "inexact",
    [STORE_CHECK_ENTRY_MISSING] = "entry_missing",
    [STORE_CHECK_ENTRY_EXTRA] = "entry_extra",
    [STORE_CHECK_UNIQUE] = "unique",
    [STORE_CHECK_QUAD] = "quad",
    [STORE_CHECK_TERM] = "term",
    [STORE_CHECK_NAME] = "name",
};
static const char check_hex[] = "0123456789abcdef";
static const char check_inexact[] =
    "the allocation comparison was skipped because the database changed during the check";

static cn_status check_row(void *ctx, const struct store_check_problem *problem)
{
    struct check_op *op = ctx;
    if (problem->kind == STORE_CHECK_INEXACT) {
        if (op->errors_only) return CN_OK;
        const val_ref row[] = {
            {.tag = FMT_TAG_STRING, .u.s = {(const uint8_t *)"information", 11}},
            {.tag = FMT_TAG_STRING,
             .u.s = {(const uint8_t *)check_kinds[STORE_CHECK_INEXACT], strlen(check_kinds[STORE_CHECK_INEXACT])}},
            val_null(),
            val_int(0),
            {.tag = FMT_TAG_STRING, .u.s = {(const uint8_t *)check_inexact, sizeof check_inexact - 1}},
        };
        return alg_emit(op->run, row, 5);
    }
    const int prefix = snprintf(
        op->detail, sizeof op->detail, "graph %llu subject %llu stat %u expected %lld found %lld status %d key ",
        (unsigned long long)problem->graph, (unsigned long long)problem->subject, (unsigned)problem->stat,
        (long long)problem->expected, (long long)problem->found, (int)problem->status);
    const size_t head = (size_t)prefix;
    // A result cell holds FMT_INLINE_VALUE_MAX bytes, less than the longest key takes in hex.
    const size_t fits = (sizeof op->detail - head - 3) / 2;
    const size_t shown = problem->key.len < fits ? problem->key.len : fits;
    for (size_t i = 0; i < shown; i++) {
        op->detail[head + 2 * i] = check_hex[problem->key.ptr[i] >> 4];
        op->detail[head + 2 * i + 1] = check_hex[problem->key.ptr[i] & 15];
    }
    size_t len = head + 2 * shown;
    if (shown < problem->key.len) {
        memcpy(op->detail + len, "...", 3);
        len += 3;
    }
    const val_ref row[] = {
        {.tag = FMT_TAG_STRING, .u.s = {(const uint8_t *)"error", 5}},
        {.tag = FMT_TAG_STRING,
         .u.s = {(const uint8_t *)check_kinds[problem->kind], strlen(check_kinds[problem->kind])}},
        problem->page ? val_int((int64_t)problem->subject) : val_null(),
        val_int((int64_t)problem->keyspace),
        {.tag = FMT_TAG_STRING, .u.s = {(const uint8_t *)op->detail, len}},
    };
    return alg_emit(op->run, row, 5);
}

static cn_status check_plan(struct alg_run *run, struct alg_estimate *out)
{
    struct alg_core *core = alg_core_of(run);
    static const char *const names[] = {"level", "errors_only"};
    CN_TRY(alg_opts_check(core, names, 2));
    uint64_t level = 0;
    CN_TRY(alg_opt_u64(core, "level", 0, &level));
    if (level != CHECK_LEVEL_PAGES && level != CHECK_LEVEL_FULL)
        return alg_fail(core, CN_ERR_ARGUMENT, "the check level must be CN_CHECK_PAGES or CN_CHECK_FULL");
    uint64_t errors_only = 0;
    CN_TRY(alg_opt_u64(core, "errors_only", 0, &errors_only));
    // The run drops its options after the plan: they are kept here.
    ((struct check_op *)alg_self(run))->level = (uint32_t)level;
    ((struct check_op *)alg_self(run))->errors_only = errors_only != 0;
    out->state_bytes = sizeof(struct check_op);
    out->passes = 1;
    out->resumable_mid_run = true;
    return CN_OK;
}

static cn_status check_start(struct alg_run *)
{
    return CN_OK;
}

static cn_status check_step(struct alg_run *run, struct sch_wait_desc *wait, bool *done)
{
    (void)wait;
    struct alg_core *core = alg_core_of(run);
    struct check_op *op = alg_self(run);
    op->run = run;
    *done = false;
    if (!op->pages_done) {
        CN_TRY(store_check_pages(core->view, core->ctx, ALG_TURN_WORK, &op->pages, check_row, op, &op->pages_done));
        return CN_OK;
    }
    if (op->level == CHECK_LEVEL_PAGES) {
        *done = true;
        return CN_OK;
    }
    if (!op->graph_on) {
        if (!op->own_done) {
            op->graph = core->args.graph;
            op->own_done = true;
        } else {
            bool found = false;
            CN_TRY(store_check_next_graph(core->view, op->from, &op->graph, &found));
            if (!found) {
                *done = true;
                return CN_OK;
            }
            op->from = op->graph + 1;
            if (op->graph == core->args.graph) return CN_OK;
        }
        memset(&op->walk, 0, sizeof op->walk);
        op->graph_on = true;
        return CN_OK;
    }
    CN_TRY(store_check_graph(core->view, core->ctx, op->graph, ALG_TURN_WORK, &op->walk, core->home, check_row, op,
                             &op->done));
    if (op->done) {
        op->done = false;
        op->graph_on = false;
    }
    return CN_OK;
}

static const struct func_column check_cols[] = {
    ALG_COL("severity", FMT_TAG_STRING, false), ALG_COL("kind", FMT_TAG_STRING, false),
    ALG_COL("page", FMT_TAG_INTEGER, true),     ALG_COL("keyspace", FMT_TAG_INTEGER, false),
    ALG_COL("detail", FMT_TAG_STRING, false),
};

const struct alg_desc alg_check = {"check",    1,           0,         check_cols, 5, sizeof(struct check_op),
                                   check_plan, check_start, check_step};
