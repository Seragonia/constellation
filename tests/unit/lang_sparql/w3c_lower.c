/* c_sparql_w3c_lower: every query and update of the W3C rdf-tests evaluation cases compiles through the SPARQL front
 * end to a valid plan, listed from the unmodified manifests by tests/harness/adapters/w3c.py. A SPARQL function the
 * registry lacks yet is stood in for by a stub, and those cases are counted. A case may instead need the network
 * (SERVICE, outside the claim) or meet a refusal named "not supported yet", which is printed; any other status fails
 * the case. */
#include "sparql_test.h"

#ifdef CN_W3C_EVALUATION_LIST
enum : uint32_t { LINE_MAX_BYTES = 4096 };

static void w3c_body(void *arg, uint32_t, int *failed)
{
    struct plan_test *test = arg;
    struct exec_funcs *funcs = nullptr;
    const char *list_path = CN_W3C_EVALUATION_LIST;
    FILE *list = fopen(list_path, "rb");
    if (list == nullptr || exec_funcs_open(&funcs, test->base.ctx.runtime, test->base.ctx.account) != CN_OK) {
        printf("  no case list at %s, or no registry\n", list_path);
        if (list != nullptr) fclose(list);
        *failed = 1;
        return;
    }
    static char line[LINE_MAX_BYTES];
    uint32_t cases = 0, compiled = 0, pending = 0, network = 0, later = 0, wrong = 0;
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
        uint32_t stubs = 0;
        cn_status status = sparql_test_compile_stubbed(test, funcs, text, len, &root, &stubs);
        free(text);
        if (status == CN_OK && root != 0 && stubs != 0) {
            pending++;
        } else if (status == CN_OK && root != 0) {
            compiled++;
        } else if (status == CN_ERR_UNSUPPORTED && strstr(test->base.error.message, "network access") != nullptr) {
            network++;
        } else if (status == CN_ERR_UNSUPPORTED && strstr(test->base.error.message, "not supported yet") != nullptr) {
            later++;
            printf("  %s: %s\n", name, test->base.error.message);
        } else {
            wrong++;
            printf("  %s %s: status %u: %s\n", kind, name, status, test->base.error.message);
        }
        plan_arena_unpin_all(&test->arena);
    }
    fclose(list);
    exec_funcs_close(funcs);
    printf("  %u W3C evaluation cases: %u compiled, %u with stub functions, %u need the network, %u not "
           "supported yet, %u wrong\n",
           cases, compiled, pending, network, later, wrong);
    if (cases == 0 || wrong != 0) *failed = 1;
}
#endif

CN_TEST(c_sparql_w3c_lower)
{
#ifndef CN_W3C_EVALUATION_LIST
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
