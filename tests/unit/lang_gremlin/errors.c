/* u_gremlin_error_messages: the runtime error table gives TinkerPop's message for each step's check, with the strings
 * of the raising function in %1..%3, and the compile phase raises TinkerPop's construction-time messages.
 * u_gremlin_compile_errors: those messages, and syntax errors for a sign or range cut off by the end of the text. */
#include "gremlin_test.h"

#include "exec.h"

/* The message of the row for (detail, func), with each %n replaced by args. */
static bool format_row(uint32_t detail, const char *func, const char *const *args, char *out, size_t cap)
{
    const struct lang_error_map *row = lang_error_find(&lang_gremlin_frontend, detail, func);
    if (row == nullptr || row->message == nullptr) return false;
    size_t n = 0;
    for (const char *cursor = row->message; *cursor != '\0' && n + 1 < cap; cursor++) {
        if (cursor[0] == '%' && cursor[1] >= '1' && cursor[1] <= '3') {
            const char *arg = args[cursor[1] - '1'];
            for (; arg != nullptr && *arg != '\0' && n + 1 < cap; arg++) out[n++] = *arg;
            cursor++;
            continue;
        }
        out[n++] = *cursor;
    }
    out[n] = '\0';
    return true;
}

struct runtime_case {
    uint32_t detail;
    const char *func;
    const char *args[EXEC_ERROR_ARGS];
    const char *want; /* a feature file's expected text */
};

static const struct runtime_case runtime_cases[] = {
    {EXEC_DETAIL_ARG_TYPE, "asNumber", {"ArrayList"}, "Can't parse type ArrayList as number."},
    {EXEC_DETAIL_ARG_VALUE, "asNumber", {"1,000"}, "Can't parse string '1,000' as number."},
    {EXEC_DETAIL_NUMBER_OUT_OF_RANGE,
     "asNumber",
     {"Integer", "Short"},
     "Can't convert number of type Integer to Short due to overflow."},
    {EXEC_DETAIL_ARG_VALUE, "asBool", {"hello"}, "Can't parse hello as Boolean."},
    {EXEC_DETAIL_ARG_VALUE, "asBool", {"null"}, "Can't parse null as Boolean."},
    {EXEC_DETAIL_ARG_TYPE, "trim", {0}, "The trim() step can only take string as argument"},
    {EXEC_DETAIL_ARG_TYPE, "ltrim:local", {0}, "The lTrim(local) step can only take string or list of strings"},
    {EXEC_DETAIL_ARG_TYPE, "concat", {0}, "String concat() can only take string as argument"},
    {EXEC_DETAIL_ARG_TYPE,
     "product",
     {"Integer"},
     "product step can only take an array or an Iterable type for incoming traversers, encountered"},
    {EXEC_DETAIL_ARG_TYPE,
     "merge:argument",
     {"Integer"},
     "merge step can only take an array or an Iterable as an argument, encountered"},
    {EXEC_DETAIL_ARG_TYPE,
     "merge:traversal",
     {"Integer"},
     "traversal argument for merge step must yield an iterable type, encountered"},
    {EXEC_DETAIL_ARG_TYPE,
     "merge:map",
     {"ArrayList"},
     "merge step expected provided argument to evaluate to a Map, encountered"},
    {EXEC_DETAIL_ARG_TYPE, "merge:mismatch", {0}, "step type mismatch: expected argument to be Iterable but got Map"},
    {EXEC_DETAIL_ARG_VALUE, "conjoin", {0}, "Incoming traverser for conjoin step can't be null"},
    {EXEC_DETAIL_ARG_VALUE, "difference:argument", {0}, "Argument provided for difference step can't be null"},
    {EXEC_DETAIL_ARG_VALUE,
     "intersect:traversal",
     {0},
     "traversal argument for intersect step must yield an iterable type, not null"},
    {EXEC_DETAIL_ARG_VALUE, "range", {"3", "2"}, "Not a legal range: [3, 2]"},
    {EXEC_DETAIL_ARG_VALUE, "fail", {"msg"}, "msg"},
    {EXEC_DETAIL_ARG_VALUE, "property:hidden", {"~label"}, "Property key can not be a hidden key: ~label"},
    {EXEC_DETAIL_ARG_VALUE, "property:label", {"~vertex"}, "Label can not be a hidden key: ~vertex"},
    {EXEC_DETAIL_ARG_VALUE,
     "property:reserved",
     {"VertexProperty", "age"},
     "is setting a property key to a reserved word: age"},
    {EXEC_DETAIL_ARG_VALUE, "mergeE:outV", {0}, "Out Vertex not specified"},
    {EXEC_DETAIL_ARG_VALUE, "mergeE:id", {"100"}, "Vertex id could not be resolved from mergeE"},
    {EXEC_DETAIL_ARG_VALUE,
     "mergeE:vertex",
     {"100"},
     "must resolve to a Vertex or the ID of a Vertex present in the graph"},
    {EXEC_DETAIL_ARG_VALUE, "option:onCreate", {0}, "option(onCreate) cannot override values from merge() argument"},
};

CN_TEST(u_gremlin_error_messages)
{
    // Rows are sorted by (detail, func) and unique, and every one has a message and a code.
    for (uint32_t i = 0; i < GREMLIN_ERROR_COUNT; i++) {
        const struct lang_error_map *row = &gremlin_errors[i];
        CN_CHECK(row->message != nullptr && row->func != nullptr && row->code != CN_OK);
        CN_CHECK(row->detail > EXEC_DETAIL_NONE && row->detail < EXEC_DETAIL_COUNT);
        if (i > 0) {
            const struct lang_error_map *before = &gremlin_errors[i - 1];
            CN_CHECK(before->detail < row->detail ||
                     (before->detail == row->detail && strcmp(before->func, row->func) < 0));
        }
    }
    char text[256];
    for (size_t i = 0; i < sizeof runtime_cases / sizeof runtime_cases[0]; i++) {
        const struct runtime_case *want = &runtime_cases[i];
        bool found = format_row(want->detail, want->func, want->args, text, sizeof text);
        if (!found || strstr(text, want->want) == nullptr) printf("  %s: '%s'\n", want->func, found ? text : "no row");
        CN_CHECK(found && strstr(text, want->want) != nullptr);
    }
    // Each collection step's six checks.
    static const char *const steps[] = {"combine", "difference", "disjunct", "intersect", "merge", "product"};
    static const char *const variants[] = {"", ":argument", ":traversal"};
    for (size_t step = 0; step < sizeof steps / sizeof steps[0]; step++)
        for (size_t variant = 0; variant < sizeof variants / sizeof variants[0]; variant++) {
            char func[32];
            const char *args[EXEC_ERROR_ARGS] = {"Integer"};
            (void)snprintf(func, sizeof func, "%s%s", steps[step], variants[variant]);
            CN_CHECK(format_row(EXEC_DETAIL_ARG_TYPE, func, args, text, sizeof text));
            CN_CHECK(format_row(EXEC_DETAIL_ARG_VALUE, func, args, text, sizeof text));
        }
}

static void compile_errors_body(void *arg, uint32_t, int *failed)
{
    struct plan_test *test = arg;
    struct gremlin_state state;
    static const struct {
        const char *text;
        cn_status code;
        uint32_t detail;
        const char *want;
    } cases[] = {
        {"g.V().emit()", CN_ERR_SEMANTIC, GREMLIN_DETAIL_REPEAT_UNDEFINED, GREMLIN_MSG_REPEAT_UNDEFINED},
        {"g.V().times(2).out().repeat(out())", CN_ERR_SEMANTIC, GREMLIN_DETAIL_REPEAT_UNDEFINED,
         GREMLIN_MSG_REPEAT_UNDEFINED},
        {"g.V().repeat(inject('y')).times(2)", CN_ERR_SEMANTIC, GREMLIN_DETAIL_INJECT_IN_REPEAT,
         GREMLIN_MSG_INJECT_IN_REPEAT},
        {"g.V().dedup().by('lang').by('name')", CN_ERR_SEMANTIC, GREMLIN_DETAIL_BY_MODULATOR,
         "Dedup step can only have one by modulator"},
        {"g.inject(32768).asNumber(GType.VERTEX)", CN_ERR_ARGUMENT, GREMLIN_DETAIL_NUMERIC_TYPE,
         "asNumber() requires a numeric type token, got VERTEX"},
        {"g.withStrategies(ReadOnlyStrategy).addV('person')", CN_ERR_NOT_ALLOWED, GREMLIN_DETAIL_READ_ONLY,
         GREMLIN_MSG_READ_ONLY},
        {"g.withStrategies(EdgeLabelVerificationStrategy(throwException: true)).V().out()", CN_ERR_SEMANTIC,
         GREMLIN_DETAIL_EDGE_LABEL, GREMLIN_MSG_EDGE_LABEL},
        {"g.V().choose(values('name')).option(is('marko'), values('age'))", CN_ERR_ARGUMENT,
         GREMLIN_DETAIL_PICK_TRAVERSAL, GREMLIN_MSG_PICK_TRAVERSAL},
        {"g.V().out(1)", CN_ERR_SYNTAX, GREMLIN_DETAIL_ARGUMENTS, "out() does not take these arguments"},
        {"g.V().frobnicate()", CN_ERR_SYNTAX, GREMLIN_DETAIL_ARGUMENTS, "frobnicate() is not a traversal step"},
    };
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        cn_status status = gremlin_test_run(test, cases[i].text, false, &state);
        bool ok = status == cases[i].code && test->base.error.detail == cases[i].detail &&
                  strstr(test->base.error.message, cases[i].want) != nullptr;
        if (!ok)
            printf("  %s: status %u detail %u '%s'\n", cases[i].text, status, test->base.error.detail,
                   test->base.error.message);
        CN_CHECK(ok);
    }
    // A sign or a range cut off by the end of the text.
    static const struct {
        const char *text;
        const char *want;
    } cut[] = {
        {"g.inject(-", "expected a number after the sign"},
        {"g.inject(+", "expected a number after the sign"},
        {"g.inject(1..", "a range joins two integers or two strings"},
        {"g.inject('a'..", "a range joins two integers or two strings"},
        {"g.inject(..2)", "unexpected token"},
    };
    for (size_t i = 0; i < sizeof cut / sizeof cut[0]; i++) {
        cn_status status = gremlin_test_run(test, cut[i].text, false, &state);
        bool ok = status == CN_ERR_SYNTAX && strstr(test->base.error.message, cut[i].want) != nullptr;
        if (!ok) printf("  %s: status %u '%s'\n", cut[i].text, status, test->base.error.message);
        CN_CHECK(ok);
    }
}

CN_TEST(u_gremlin_compile_errors)
{
    struct plan_test test;
    CN_CHECK(plan_test_start(&test, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, compile_errors_body, &test));
    CN_CHECK(plan_test_close(&test));
    plan_test_stop(&test);
}
