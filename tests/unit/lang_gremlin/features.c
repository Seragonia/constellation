/* u_gremlin_feature_syntax: the traversal of every 3.8.3 feature scenario passes the check phase, except those that
 * expect an error the front end raises at compile time, which fail with a message containing the expected text. */
#include "gremlin_test.h"

struct gremlin_feature {
    const char *name;
    const char *text;
    const char *error; /* the expected message text; null when the scenario expects no error */
};

#include "features.inc"

/* Errors TinkerPop raises while building the traversal, which this front end raises in its check phase. */
static const char *const compile_time_errors[] = {
    GREMLIN_MSG_READ_ONLY,
    GREMLIN_MSG_REPEAT_UNDEFINED,
    GREMLIN_MSG_INJECT_IN_REPEAT,
    GREMLIN_MSG_PICK_TRAVERSAL,
    GREMLIN_MSG_COMPUTER,
    GREMLIN_MSG_EDGE_LABEL,
    "step can only have one by modulator",
    "asNumber() requires a numeric type token",
};

static bool compile_time(const char *error)
{
    for (size_t i = 0; i < sizeof compile_time_errors / sizeof compile_time_errors[0]; i++)
        if (error != nullptr && *error != '\0' &&
            (strstr(compile_time_errors[i], error) != nullptr || strstr(error, compile_time_errors[i]) != nullptr))
            return true;
    return false;
}

static void features_body(void *arg, uint32_t, int *failed)
{
    struct plan_test *test = arg;
    struct gremlin_state state;
    uint32_t checked = 0, raised = 0;
    for (size_t i = 0; i < sizeof gremlin_features / sizeof gremlin_features[0]; i++) {
        const struct gremlin_feature *row = &gremlin_features[i];
        cn_status status = gremlin_test_run(test, row->text, false, &state);
        bool matches = status != CN_OK && strstr(test->base.error.message, row->error ? row->error : "") != nullptr;
        bool ok = row->error == nullptr      ? status == CN_OK
                  : compile_time(row->error) ? matches
                                             : status == CN_OK || matches;
        if (!ok) {
            printf("  %s: status %u '%s', want '%s': %s\n", row->name, status, test->base.error.message,
                   row->error ? row->error : "", row->text);
            *failed = 1;
        }
        raised += row->error != nullptr && status != CN_OK;
        checked++;
    }
    CN_CHECK(checked == 2084 && raised > 0);
}

CN_TEST(u_gremlin_feature_syntax)
{
    struct plan_test test;
    CN_CHECK(plan_test_start(&test, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, features_body, &test));
    CN_CHECK(plan_test_close(&test));
    plan_test_stop(&test);
}

/* The compile-only registry has no host services, graph computer or file grants. */
static bool expected_refusal(const char *text, bool multi, cn_status status, const char *message)
{
    if (status == CN_ERR_NOT_ALLOWED && strstr(text, ".io("))
        return strstr(message, "io() reads and writes files") != nullptr;
    if (status == CN_ERR_SEMANTIC && (strstr(text, "tinker.search") || strstr(text, "tinker.degree.centrality")))
        return strstr(message, "call() names no procedure with these parameters") != nullptr;
    if (status != CN_ERR_UNSUPPORTED) return false;
    if (strstr(message, "needs a GraphComputer"))
        return strstr(text, "shortestPath(") || strstr(text, "pageRank(") || strstr(text, "connectedComponent(") ||
               strstr(text, "peerPressure(");
    return multi && (strstr(message, "registry function property:list") ||
                     (strstr(text, "Cardinality.") && strstr(message, "this Gremlin value is not supported")));
}

static void features_lower_body(void *arg, uint32_t, int *failed)
{
    struct plan_test *test = arg;
    struct exec_funcs *funcs = nullptr;
    CN_CHECK(exec_funcs_open(&funcs, test->base.ctx.runtime, test->base.ctx.account) == CN_OK);
    struct gremlin_state state;
    uint32_t lowered = 0, refused = 0;
    for (size_t i = 0; i < sizeof gremlin_features / sizeof gremlin_features[0]; i++) {
        const struct gremlin_feature *row = &gremlin_features[i];
        if (compile_time(row->error)) continue;
        cn_status status = gremlin_test_run_funcs(test, funcs, row->text, true, &state);
        if (status == CN_OK) {
            lowered++;
            continue;
        }
        if (row->error != nullptr && strstr(test->base.error.message, row->error) != nullptr) continue;
        if (expected_refusal(row->text, multi_properties[i], status, test->base.error.message)) continue;
        if (refused++ < 1000)
            printf("  %s: status %u '%s': %s\n", row->name, status, test->base.error.message, row->text);
    }
    printf("  %u lowered, %u refused\n", lowered, refused);
    exec_funcs_close(funcs);
    if (refused != 0) *failed = 1;
}

CN_TEST(u_gremlin_feature_lower)
{
    struct plan_test test;
    CN_CHECK(plan_test_start(&test, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, features_lower_body, &test));
    CN_CHECK(plan_test_close(&test));
    plan_test_stop(&test);
}
