/* u_gremlin_long_names: labels, property keys, step labels, map keys and parameter names of 100,000 bytes lower to
 * plans that validate, and the name record of a parameter keeps its length. */
#include "gremlin_test.h"

#include <stdlib.h>

enum : size_t { LONG_NAME = 100000 };

/* The template with every '@' replaced by a name of LONG_NAME fill bytes. Freed by the caller. */
static char *expand(const char *templ, char fill)
{
    size_t holes = 0;
    for (const char *p = templ; *p != '\0'; p++)
        if (*p == '@') holes++;
    char *text = malloc(strlen(templ) + holes * (LONG_NAME - 1) + 1);
    if (text == nullptr) return nullptr;
    char *out = text;
    for (const char *p = templ; *p != '\0'; p++) {
        if (*p == '@') {
            memset(out, fill, LONG_NAME);
            out += LONG_NAME;
        } else {
            *out++ = *p;
        }
    }
    *out = '\0';
    return text;
}

static void long_names_body(void *arg, uint32_t, int *failed)
{
    struct plan_test *test = arg;
    struct exec_funcs *funcs = nullptr;
    CN_CHECK(exec_funcs_open(&funcs, test->base.ctx.runtime, test->base.ctx.account) == CN_OK);
    static const char *const templates[] = {
        "g.addV('@')",        "g.V().hasLabel('@')",  "g.V().has('@', 1).values('@')", "g.V().as('@').select('@')",
        "g.inject(['@': 1])", "g.V().has('name', @)",
    };
    for (size_t i = 0; i < sizeof templates / sizeof templates[0]; i++) {
        char *text = expand(templates[i], 'k');
        if (text == nullptr) {
            *failed = 1;
            break;
        }
        struct gremlin_state state;
        cn_status status = exec_lobs_open(&gremlin_test_lobs, &test->base.ctx);
        if (status == CN_OK) status = gremlin_test_run_funcs(test, funcs, text, true, &state);
        struct base_error error;
        bool valid = status == CN_OK && plan_place_eager(&test->arena, state.plan) == CN_OK &&
                     lang_columns(&test->arena, &test->base.ctx, state.plan) == CN_OK &&
                     plan_validate(&test->arena, state.plan, &error) == CN_OK;
        if (!valid) printf("  %s: status %u %s\n", templates[i], status, test->base.error.message);
        if (!valid) *failed = 1;
        if (valid && i == sizeof templates / sizeof templates[0] - 1) {
            uint64_t count = 0;
            plan_ref param = 0;
            struct plan_name name = {0};
            void *ptr = nullptr;
            CN_CHECK(plan_list_count(&test->arena, state.params, &count) == CN_OK && count == 1);
            CN_CHECK(plan_list_get(&test->arena, state.params, 0, &param) == CN_OK);
            CN_CHECK(plan_arena_pin(&test->arena, param, &ptr) == CN_OK);
            memcpy(&name, ptr, sizeof name);
            plan_arena_unpin(&test->arena, param);
            CN_CHECK(name.len == LONG_NAME);
        }
        if (gremlin_test_lobs != nullptr) exec_lobs_close(gremlin_test_lobs);
        gremlin_test_lobs = nullptr;
        free(text);
    }
    exec_funcs_close(funcs);
}

CN_TEST(u_gremlin_long_names)
{
    struct plan_test test;
    CN_CHECK(plan_test_start(&test, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, long_names_body, &test));
    CN_CHECK(plan_test_close(&test));
    plan_test_stop(&test);
}
