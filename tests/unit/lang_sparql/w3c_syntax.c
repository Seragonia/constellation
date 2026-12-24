/* c_sparql_w3c_syntax: the syntax tests of W3C rdf-tests (SPARQL 1.0 and 1.1, query and update), listed from the
 * unmodified manifests by tests/harness/adapters/w3c.py. A positive test must compile as its kind, and a negative one
 * must be refused at compile time. Every case counts, and none is skipped. */
#include "sparql_test.h"

#ifdef CN_W3C_SYNTAX_LIST
enum : uint32_t { LINE_MAX_BYTES = 4096 };

static void w3c_body(void *arg, uint32_t, int *failed)
{
    struct plan_test *test = arg;
    const char *list_path = CN_W3C_SYNTAX_LIST;
    FILE *list = fopen(list_path, "rb");
    if (list == nullptr) {
        printf("  no case list at %s\n", list_path);
        *failed = 1;
        return;
    }
    static char line[LINE_MAX_BYTES];
    uint32_t cases = 0, wrong = 0;
    while (fgets(line, sizeof line, list) != nullptr) {
        char *kind = nullptr, *path = nullptr, *name = nullptr;
        if (!sparql_test_case_fields(line, &kind, &path, &name)) continue;
        cases++;
        uint64_t len = 0;
        char *text = sparql_test_read_file(path, &len);
        if (text == nullptr) {
            printf("  cannot read %s\n", path);
            wrong++;
            continue;
        }
        plan_ref root = 0;
        cn_status status = sparql_test_parse_n(test, text, len, &root, nullptr);
        free(text);
        bool positive = kind[strlen(kind) - 1] == '+';
        bool query = strncmp(kind, "query", 5) == 0;
        bool ok = positive ? status == CN_OK && sparql_test_has_kind(test, root, SPARQL_P_QUERYFORM) == query
                           : status != CN_OK && test->base.error.phase == CN_PHASE_COMPILE;
        if (!positive && status == CN_OK) ok = sparql_test_has_kind(test, root, SPARQL_P_QUERYFORM) != query;
        if (!ok) {
            wrong++;
            printf("  %s %s: status %u at %llu: %s\n", kind, name, status,
                   (unsigned long long)test->base.error.position, status == CN_OK ? "" : test->base.error.message);
        }
    }
    fclose(list);
    printf("  %u W3C syntax cases, %u wrong\n", cases, wrong);
    if (cases == 0 || wrong != 0) *failed = 1;
}
#endif

CN_TEST(c_sparql_w3c_syntax)
{
#ifndef CN_W3C_SYNTAX_LIST
    printf("  rdf-tests not found under downloads\n");
    CN_CHECK(false);
#else
    struct plan_test test;
    CN_CHECK(plan_test_start(&test, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, w3c_body, &test));
    CN_CHECK(plan_test_close(&test));
    plan_test_stop(&test);
#endif
}
