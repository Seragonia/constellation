/* The built front ends as lang core sees them: one per language or none, their error tables, and a compile abandoned or
 * cancelled in each, which gives back every slab and temp extent. */
#include "cn_test.h"
#include "exec.h"
#include "lang.h"
#include "plan_test.h"

#include <stdio.h>
#include <string.h>

CN_TEST(u_lang_frontend_table)
{
    for (cn_lang lang = CN_LANG_OPENCYPHER; lang <= CN_LANG_GRAPHQL; lang++) {
        const struct lang_frontend *frontend = lang_frontend_find(lang);
        if (frontend == nullptr) continue;
        CN_CHECK(frontend->lang == lang && frontend->step != nullptr && frontend->name != nullptr);
        CN_CHECK(frontend->state_bytes <= LANG_FRONTEND_STATE_MAX);
        CN_CHECK(frontend->scan.ident_class != 0 &&
                 (frontend->scan.punct_count == 0 || frontend->scan.puncts != nullptr));
    }
    CN_CHECK(lang_frontend_find(0) == nullptr && lang_frontend_find(CN_LANG_GRAPHQL + 1) == nullptr);
}

CN_TEST(u_lang_error_maps)
{
    for (cn_lang lang = CN_LANG_OPENCYPHER; lang <= CN_LANG_GRAPHQL; lang++) {
        const struct lang_frontend *frontend = lang_frontend_find(lang);
        if (frontend == nullptr) continue;
        for (uint32_t i = 0; i < frontend->error_count; i++) {
            const struct lang_error_map *row = &frontend->errors[i];
            bool filled = row->func != nullptr && row->language_code != nullptr &&
                          strlen(row->language_code) < BASE_LANGUAGE_CODE_BYTES;
            if (!filled)
                printf("  %s: row %u (detail %u, func %s, language_code %s) incomplete\n", frontend->name, i,
                       row->detail, row->func != nullptr ? row->func : "null",
                       row->language_code != nullptr ? row->language_code : "null");
            CN_CHECK(filled);
            CN_CHECK(row->code != CN_OK);
            if (i == 0) continue;
            const struct lang_error_map *prev = &frontend->errors[i - 1];
            // Sorted by (detail, func), with each pair once, as the binary search of lang_error_find needs.
            bool ordered =
                prev->detail < row->detail || (prev->detail == row->detail && strcmp(prev->func, row->func) < 0);
            if (!ordered)
                printf("  %s: row %u (detail %u, func %s) out of order\n", frontend->name, i, row->detail, row->func);
            CN_CHECK(ordered);
            CN_CHECK(lang_error_find(frontend, row->detail, row->func) == row);
        }
    }
}

/* For each language, a text long enough to need several turns (abandon) or holding one long token (cancel). */
static uint64_t sample(cn_lang lang, bool long_token, char *text, uint64_t cap)
{
    static const char *const heads[][2] = {
        [CN_LANG_OPENCYPHER] = {"RETURN 0", "RETURN '"},
        [CN_LANG_GQL] = {"RETURN 0", "RETURN '"},
        [CN_LANG_GREMLIN] = {"g.V()", "g.V('"},
        [CN_LANG_SPARQL] = {"SELECT * { ?s ?p ?o", "SELECT * { ?s ?p \""},
        [CN_LANG_GRAPHQL] = {"{ a", "{ a(x: \""},
    };
    static const char *const units[] = {[CN_LANG_OPENCYPHER] = "+0",
                                        [CN_LANG_GQL] = "+0",
                                        [CN_LANG_GREMLIN] = ".out()",
                                        [CN_LANG_SPARQL] = " . ?s ?p ?o",
                                        [CN_LANG_GRAPHQL] = " a"};
    static const char *const tails[][2] = {
        [CN_LANG_OPENCYPHER] = {"", "'"},  [CN_LANG_GQL] = {"", "'"},           [CN_LANG_GREMLIN] = {"", "')"},
        [CN_LANG_SPARQL] = {" }", "\" }"}, [CN_LANG_GRAPHQL] = {" }", "\") }"},
    };
    const char *unit = long_token ? "a" : units[lang];
    uint64_t len = (uint64_t)snprintf(text, cap, "%s", heads[lang][long_token]);
    const char *tail = tails[lang][long_token];
    while (len + strlen(unit) + strlen(tail) + 1 < cap)
        for (const char *unit_byte = unit; *unit_byte != 0; unit_byte++) text[len++] = *unit_byte;
    return len + (uint64_t)snprintf(text + len, cap - len, "%s", tail);
}

enum compile_mode : uint8_t { MODE_ABANDON, MODE_CANCEL, MODE_WHOLE };

struct compile_case {
    struct plan_test test;
    cn_lang lang;
    uint8_t mode;
    cn_status status;
    uint64_t peak;
};

/* Abandon: one turn, then close. Cancel: the flag is set before the first turn and stops the scan inside the long
 * token. Whole: every turn, keeping the status and the peak temp extents. */
static void compile_body(void *arg, uint32_t, int *failed)
{
    struct compile_case *tcase = arg;
    struct plan_test *test = &tcase->test;
    static char text[4u << 20];         // the scanner checks cancel once per MB scanned
    static struct lang_compile compile; // holds the scanner and parser, larger than a test frame may be
    struct exec_funcs *funcs = nullptr;
    CN_CHECK(exec_funcs_open(&funcs, test->base.ctx.runtime, test->base.ctx.account) == CN_OK);
    _Atomic(uint32_t) flag = tcase->mode == MODE_CANCEL ? 1 : 0;
    static struct exec_ctx ctx; // larger than a test frame may be
    ctx = (struct exec_ctx){.run = test->base.ctx, .arena = &test->arena, .funcs = funcs};
    ctx.run.cancel = &flag;
    uint64_t cap = tcase->mode == MODE_WHOLE ? 2048 : sizeof text;
    cn_slice bytes = {(const uint8_t *)text, sample(tcase->lang, tcase->mode == MODE_CANCEL, text, cap)};
    struct base_src src = base_src_slice(&bytes);
    // Under a temp limit the open itself may fail, which the sweep counts like any other failure.
    cn_status status = lang_compile_open(&compile, &ctx, tcase->lang, &src, nullptr);
    bool done = false;
    if (status == CN_OK) status = lang_compile_step(&compile, &done);
    if (tcase->mode != MODE_ABANDON)
        while (status == CN_OK && !done) status = lang_compile_step(&compile, &done);
    tcase->status = status;
    if (tcase->mode == MODE_CANCEL && status != CN_ERR_CANCELLED)
        printf("  %s: cancel gave %u: %s\n", compile.frontend->name, status, test->base.error.message);
    if (tcase->mode == MODE_ABANDON && (status != CN_OK || done))
        printf("  %s: first turn gave %u, done %d\n", compile.frontend->name, status, done);
    lang_compile_close(&compile);
    exec_funcs_close(funcs);
    struct tmp_stats stats;
    tmp_space_stats(test->base.space, &stats);
    tcase->peak = stats.extents_peak;
}

/* Runs one compile under a temp limit. False when an extent stays held. A slab that is still held traps when the
 * account closes. */
static bool compile_run(struct compile_case *tcase, cn_lang lang, uint8_t mode, uint64_t temp_max_bytes)
{
    tcase->lang = lang;
    tcase->mode = mode;
    if (plan_test_start(&tcase->test, temp_max_bytes) != CN_OK) return false;
    bool ok = buf_test_run(&tcase->test.base.base, 1, compile_body, tcase);
    bool balanced = plan_test_close(&tcase->test);
    tmp_test_stop(&tcase->test.base);
    return ok && balanced;
}

CN_TEST(u_lang_frontend_cancel)
{
    for (cn_lang lang = CN_LANG_OPENCYPHER; lang <= CN_LANG_GRAPHQL; lang++) {
        if (lang_frontend_find(lang) == nullptr) continue;
        static struct compile_case tcase;
        CN_CHECK(compile_run(&tcase, lang, MODE_ABANDON, 0) && tcase.status == CN_OK);
        CN_CHECK(compile_run(&tcase, lang, MODE_CANCEL, 0) && tcase.status == CN_ERR_CANCELLED);
    }
}

CN_TEST(f_lang_frontend_sweep)
{
    for (cn_lang lang = CN_LANG_OPENCYPHER; lang <= CN_LANG_GRAPHQL; lang++) {
        const struct lang_frontend *frontend = lang_frontend_find(lang);
        if (frontend == nullptr) continue;
        static struct compile_case clean, run;
        CN_CHECK(compile_run(&clean, lang, MODE_WHOLE, 0));
        for (uint64_t k = 1; k <= clean.peak; k++) {
            bool balanced = compile_run(&run, lang, MODE_WHOLE, k * TMP_EXTENT_BYTES);
            bool expected = run.status == (k < clean.peak ? CN_ERR_TEMP_FULL : clean.status);
            if (!balanced || !expected)
                printf("  %s: limit %llu of %llu extents gave %u, balanced %d\n", frontend->name, (unsigned long long)k,
                       (unsigned long long)clean.peak, run.status, balanced);
            CN_CHECK(balanced && expected);
        }
    }
}
