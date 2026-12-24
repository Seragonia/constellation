/* u_fn_aggregates: count, sum, avg, min, max, collect, stDev, stDevP and the percentiles over short inputs, over no
 * rows, and with nulls skipped, then collect and the percentiles over inputs past an inline value. */
#include "fn_test.h"

static _Alignas(16) uint8_t agg_state[4096];

/* Runs name over n_rows rows of argc arguments each. No rows gives the aggregate's empty value. */
static cn_status agg_run(const char *name, uint32_t argc, const val_ref *rows, uint32_t n_rows, val_ref *out)
{
    const struct func_entry *entry = fn_find(1, name, argc);
    if (entry == nullptr || (entry->kind != FUNC_AGGREGATE && entry->kind != FUNC_AGGREGATE_COLLECTING))
        return CN_ERR_NOT_FOUND;
    const struct exec_agg_vtab *vtab = entry->impl;
    if (n_rows == 0) return vtab->empty(&fixture.ctx, out);
    vtab->init(&fixture.ctx, agg_state);
    cn_status status = CN_OK;
    for (uint32_t i = 0; i < n_rows && status == CN_OK; i++)
        status = vtab->step(&fixture.ctx, agg_state, argc > 0 ? &rows[(size_t)i * argc] : rows, argc);
    if (status == CN_OK) status = vtab->finalize(&fixture.ctx, agg_state, out);
    return status;
}

static void agg_close(const char *name, uint32_t argc)
{
    const struct exec_agg_vtab *vtab = fn_find(1, name, argc)->impl;
    if (vtab->close != nullptr) vtab->close(&fixture.ctx, agg_state);
}

/* Runs name and checks the rendered result. collect hands its list over, and the others borrow their state. */
static bool agg_gives(const char *name, uint32_t argc, const val_ref *rows, uint32_t n_rows, const char *want)
{
    val_ref out;
    cn_status status = agg_run(name, argc, rows, n_rows, &out);
    bool good = status == CN_OK && fn_is(&out, want);
    if (status != CN_OK) printf("  %s: status %u %s\n", name, status, fixture.base.error.message);
    if (status == CN_OK && strcmp(name, "collect") == 0) fn_drop(&out);
    if (n_rows > 0) agg_close(name, argc);
    return good;
}

static bool agg_fails(const char *name, uint32_t argc, const val_ref *rows, uint32_t n_rows, cn_status code)
{
    val_ref out;
    cn_status status = agg_run(name, argc, rows, n_rows, &out);
    agg_close(name, argc);
    if (status == code) return true;
    printf("  %s: status %u, want %u\n", name, status, code);
    return false;
}

static void aggregates_body(void *, uint32_t, int *failed)
{
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    const val_ref null = {.tag = FMT_TAG_NULL};
    val_ref ints[] = {fn_i(3), null, fn_i(1), fn_i(2)}, mixed[] = {fn_i(1), fn_f(2.5)};
    CN_CHECK(agg_gives("count", 1, ints, 4, "3") && agg_gives("count", 0, ints, 4, "4"));
    CN_CHECK(agg_gives("count", 1, ints, 0, "0"));
    CN_CHECK(agg_gives("sum", 1, ints, 4, "6") && agg_gives("sum", 1, mixed, 2, "3.5"));
    CN_CHECK(agg_gives("sum", 1, ints, 0, "0"));
    val_ref large[] = {fn_f(1.7e308), fn_f(1.7e308)}, result;
    CN_CHECK(agg_run("avg", 1, large, 2, &result) == CN_OK && result.tag == FMT_TAG_FLOAT && result.u.f == 1.7e308);
    const struct exec_agg_vtab *avg = fn_find(1, "avg", 1)->impl;
    CN_CHECK(avg->merge(&fixture.ctx, agg_state, agg_state) == CN_OK);
    CN_CHECK(avg->finalize(&fixture.ctx, agg_state, &result) == CN_OK && result.u.f == 1.7e308);
    val_ref decs[] = {fn_dec("1.5"), fn_dec("2.5")};
    CN_CHECK(agg_gives("avg", 1, decs, 2, "2.0"));
    CN_CHECK(agg_gives("stDev", 1, decs, 2, "0.7071067811865476"));
    CN_CHECK(agg_gives("stDevP", 1, decs, 2, "0.5"));
    val_ref money[] = {decs[0], fn_f(0.5), decs[1], fn_f(0.5)};
    CN_CHECK(agg_gives("percentileCont", 2, money, 2, "2.0"));
    CN_CHECK(agg_gives("percentileDisc", 2, money, 2, "1.5"));
    CN_CHECK(agg_gives("avg", 1, (val_ref[]){fn_f(1e308), fn_f(1e308)}, 2, "1.0E308"));
    CN_CHECK(agg_gives("percentileCont", 2, (val_ref[]){fn_i(1), fn_f(0.5)}, 1, "1.0"));
    val_ref times[2];
    CN_CHECK(fn_call("duration", (val_ref[]){fn_s("P1D")}, 1, times) == CN_OK);
    CN_CHECK(fn_call("duration", (val_ref[]){fn_s("PT1H")}, 1, times + 1) == CN_OK);
    CN_CHECK(agg_gives("sum", 1, times, 2, "P1DT1H") && agg_gives("avg", 1, times, 2, "PT12H30M"));
    val_ref huge[] = {fn_i(INT64_MAX), fn_i(1), fn_i(-1)};
    CN_CHECK(agg_gives("sum", 1, huge, 3, "9223372036854775807"));
    CN_CHECK(agg_fails("sum", 1, huge, 2, CN_ERR_ARGUMENT));
    CN_CHECK(agg_fails("sum", 1, (val_ref[]){fn_s("x")}, 1, CN_ERR_TYPE));
    CN_CHECK(agg_gives("avg", 1, ints, 4, "2.0") && agg_gives("avg", 1, ints, 0, "null"));
    CN_CHECK(agg_gives("min", 1, ints, 4, "1") && agg_gives("max", 1, mixed, 2, "2.5"));
    CN_CHECK(agg_gives("min", 1, ints, 0, "null"));
    CN_CHECK(agg_gives("collect", 1, ints, 4, "[3, 1, 2]") && agg_gives("collect", 1, ints, 0, "[]"));
    val_ref spread[] = {fn_i(2), fn_i(4), fn_i(4), fn_i(4), fn_i(5), fn_i(5), fn_i(7), fn_i(9)};
    CN_CHECK(agg_gives("stDevP", 1, spread, 8, "2.0") && agg_gives("stDev", 1, spread, 8, "2.138089935299395"));
    CN_CHECK(agg_gives("stDev", 1, spread, 0, "0.0") && agg_gives("stDev", 1, spread, 1, "0.0"));
    /* percentiles: Aggregation6's values, the bounds, and a percentile out of range */
    val_ref prices[] = {fn_f(30.0), fn_f(0.5), fn_f(10.0), fn_f(0.5), fn_f(20.0), fn_f(0.5)};
    CN_CHECK(agg_gives("percentileDisc", 2, prices, 3, "20.0") && agg_gives("percentileCont", 2, prices, 3, "20.0"));
    prices[1] = prices[3] = prices[5] = fn_f(0.25);
    CN_CHECK(agg_gives("percentileDisc", 2, prices, 3, "10.0") && agg_gives("percentile_cont", 2, prices, 3, "15.0"));
    prices[1] = prices[3] = prices[5] = fn_i(1);
    CN_CHECK(agg_gives("percentileDisc", 2, prices, 3, "30.0") && agg_gives("percentileCont", 2, prices, 3, "30.0"));
    prices[1] = fn_f(1.1);
    CN_CHECK(agg_fails("percentileDisc", 2, prices, 3, CN_ERR_ARGUMENT));
    CN_CHECK(agg_gives("percentileDisc", 2, prices, 0, "null"));
    /* 2,000 values in a scattered order: the list is a temp large value and the passes select from it */
    static val_ref many[4000];
    for (uint32_t i = 0; i < 2000; i++) {
        many[2 * (size_t)i] = fn_i((int64_t)(i * 7919u % 2000u) + 1);
        many[2 * (size_t)i + 1] = fn_f(0.5);
    }
    CN_CHECK(agg_gives("percentileDisc", 2, many, 2000, "1000") &&
             agg_gives("percentileCont", 2, many, 2000, "1000.5"));
    static val_ref words[300];
    for (uint32_t i = 0; i < 300; i++) words[i] = fn_s("abcdefghij");
    val_ref list;
    CN_CHECK(agg_run("collect", 1, words, 300, &list) == CN_OK && list.tag == FMT_TAG_LOB_REF);
    CN_CHECK(fn_gives("size", &list, 1, "300"));
    fn_drop(&list);
    agg_close("collect", 1);
    CN_CHECK(exec_lobs_live(fixture.ctx.lobs) == 0);
    CN_CHECK(exec_test_close(&fixture));
}

CN_TEST(u_fn_aggregates)
{
    CN_CHECK(fn_run(aggregates_body));
}
