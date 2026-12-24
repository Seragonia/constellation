/* c_gremlin_grammar_cov: the accepted statement of every method production passes the check phase through that
 * production, or through an earlier form of the same method that takes the same arguments. Its rejected statement fails
 * with a syntax error. */
#include "gremlin_test.h"

static void grammar_cov_body(void *arg, uint32_t, int *failed)
{
    struct plan_test *test = arg;
    struct gremlin_state state;
    for (uint32_t i = 0; i < GREMLIN_PRODUCTION_COUNT; i++) {
        const struct lang_production *row = &gremlin_grammar[i];
        cn_status status = gremlin_test_run(test, row->accepted, false, &state);
        bool reached = false;
        for (uint32_t alt = 0; alt <= i && !reached; alt++)
            reached = gremlin_alts[alt].keyword == gremlin_alts[i].keyword &&
                      gremlin_alts[alt].family == gremlin_alts[i].family && gremlin_test_has_alt(test, state.tree, alt);
        if (status != CN_OK || !reached) {
            printf("  %s accepted: status %u %s: %s\n", row->name, status, test->base.error.message, row->accepted);
            *failed = 1;
        }
        status = gremlin_test_run(test, row->rejected, false, &state);
        if (status != CN_ERR_SYNTAX) {
            printf("  %s rejected: status %u: %s\n", row->name, status, row->rejected);
            *failed = 1;
        }
    }
}

CN_TEST(c_gremlin_grammar_cov)
{
    struct plan_test test;
    CN_CHECK(plan_test_start(&test, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, grammar_cov_body, &test));
    CN_CHECK(plan_test_close(&test));
    plan_test_stop(&test);
}
