/* c_sparql_grammar_cov: the accepted statement of every production parses and reaches the production, and its rejected
 * one fails with a syntax error. */
#include "sparql_test.h"

static void grammar_cov_body(void *arg, uint32_t, int *failed)
{
    struct plan_test *test = arg;
    for (uint32_t i = 0; i < SPARQL_PRODUCTION_COUNT; i++) {
        const struct lang_production *row = &sparql_grammar[i];
        plan_ref root = 0;
        cn_status status = sparql_test_parse(test, row->accepted, &root);
        if (status != CN_OK || !sparql_test_has_kind(test, root, (uint16_t)(LANG_AST_FRONTEND + i))) {
            printf("  %s accepted: status %u %s: %s\n", row->name, status, test->base.error.message, row->accepted);
            *failed = 1;
        }
        status = sparql_test_parse(test, row->rejected, &root);
        if (status != CN_ERR_SYNTAX) {
            printf("  %s rejected: status %u: %s\n", row->name, status, row->rejected);
            *failed = 1;
        }
    }
}

CN_TEST(c_sparql_grammar_cov)
{
    struct plan_test test;
    CN_CHECK(plan_test_start(&test, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, grammar_cov_body, &test));
    CN_CHECK(plan_test_close(&test));
    plan_test_stop(&test);
}
