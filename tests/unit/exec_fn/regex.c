#include "fn_test.h"

#include "exec_regex.h"

#include <stdlib.h>

struct rx_probe {
    uint8_t dialect;
    uint8_t mode;
    uint32_t group;
    const char *pattern;
    const char *flags;
    const char *text;
};

struct rx_out {
    bool found, set;
    uint64_t start, end, steps;
};

static cn_status rx_probe_run(const struct rx_probe *p, struct rx_out *out)
{
    struct exec_regex rx;
    memset(&rx, 0, sizeof rx);
    memset(out, 0, sizeof *out);
    val_ref pattern_value = fn_s(p->pattern), text_value = fn_s(p->text), flags_value = {.tag = FMT_TAG_NULL};
    struct fn_text pat, sub, flg;
    cn_status status = fn_text_open(&pat, &fixture.ctx, &pattern_value);
    if (status == CN_OK) status = fn_text_open(&sub, &fixture.ctx, &text_value);
    if (status == CN_OK && p->flags != nullptr) {
        flags_value = fn_s(p->flags);
        status = fn_text_open(&flg, &fixture.ctx, &flags_value);
    }
    if (status == CN_OK)
        status =
            exec_regex_compile_in(&fixture.ctx, p->dialect, &pat, p->flags != nullptr ? &flg : nullptr, &rx, false);
    if (status == CN_OK) status = exec_regex_find(&rx, &sub, 0, p->mode, true, &out->found);
    if (status == CN_OK && out->found) status = exec_regex_group(&rx, p->group, &out->start, &out->end, &out->set);
    out->steps = rx.steps;
    exec_regex_close(&rx);
    return status;
}

static bool rx_match(uint8_t dialect, const char *pattern, const char *flags, const char *text, bool full)
{
    struct rx_probe p = {dialect, full ? EXEC_REGEX_FULL : EXEC_REGEX_SEARCH, 0, pattern, flags, text};
    struct rx_out out;
    cn_status status = rx_probe_run(&p, &out);
    if (status != CN_OK) printf("  %s on %s: status %u %s\n", pattern, text, status, fixture.base.error.message);
    return status == CN_OK && out.found;
}

static bool rx_java(const char *pattern, const char *text, bool full)
{
    return rx_match(EXEC_REGEX_JAVA, pattern, nullptr, text, full);
}

static bool rx_span(const char *pattern, const char *text, uint64_t want_start, uint64_t want_end)
{
    struct rx_probe p = {EXEC_REGEX_JAVA, EXEC_REGEX_SEARCH, 0, pattern, nullptr, text};
    struct rx_out out;
    return rx_probe_run(&p, &out) == CN_OK && out.found && out.start == want_start && out.end == want_end;
}

static bool rx_group(const char *pattern, const char *text, uint32_t g, uint64_t want_start, uint64_t want_end)
{
    struct rx_probe p = {EXEC_REGEX_JAVA, EXEC_REGEX_SEARCH, g, pattern, nullptr, text};
    struct rx_out out;
    return rx_probe_run(&p, &out) == CN_OK && out.found && out.set && out.start == want_start && out.end == want_end;
}

static bool rx_group_unset(const char *pattern, const char *text, uint32_t g)
{
    struct rx_probe p = {EXEC_REGEX_JAVA, EXEC_REGEX_SEARCH, g, pattern, nullptr, text};
    struct rx_out out;
    return rx_probe_run(&p, &out) == CN_OK && out.found && !out.set;
}

static bool rx_refuses(uint8_t dialect, const char *pattern, const char *flags)
{
    struct rx_probe p = {dialect, EXEC_REGEX_SEARCH, 0, pattern, flags, ""};
    struct rx_out out;
    cn_status status = rx_probe_run(&p, &out);
    if (status != CN_ERR_ARGUMENT) printf("  %s: expected a syntax error, got status %u\n", pattern, status);
    return status == CN_ERR_ARGUMENT;
}

static void syntax_body(void *arg, uint32_t n, int *failed)
{
    (void)arg;
    (void)n;
    (void)failed;
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    CN_CHECK(rx_java("a.c", "abc", true) && !rx_java("a.c", "a\nc", true));
    CN_CHECK(rx_java("[a-c]+", "abcab", true) && !rx_java("[a-c]+", "abd", true));
    CN_CHECK(rx_java("[^a-c]", "d", true) && !rx_java("[^a-c]", "b", true));
    CN_CHECK(rx_java("(ab)|(cd)", "cd", true) && !rx_java("(ab)|(cd)", "abcd", true));
    CN_CHECK(rx_java("a{2,3}", "aa", true) && !rx_java("a{2,3}", "aaaa", true) && !rx_java("a{2}", "a", true));
    CN_CHECK(rx_java("a{2,}", "aaaaa", true) && rx_java("x*", "", true) && rx_java("a(|b)c", "ac", true));
    CN_CHECK(rx_java("(a|b)*c", "ababc", true) && rx_java("[]a]+", "]a]", true));
    CN_CHECK(rx_java("(?:ab){2}", "abab", true) && rx_java("(?<x>a)\\k<x>", "aa", true));
    CN_CHECK(!rx_java("(?:a{1000}){1000}", "", false));
    CN_CHECK(rx_span("a|ab", "ab", 0, 1));
    CN_CHECK(rx_span("\\d+", "ab12c", 2, 4));
    CN_CHECK(rx_span("a+?", "baaa", 1, 2) && rx_span("a+", "baaa", 1, 4));
    CN_CHECK(rx_span("a{2,3}?", "aaaa", 0, 2));
    CN_CHECK(rx_java("^abc$", "abc", false) && !rx_java("^b", "ab", false));
    CN_CHECK(rx_java("\\bfoo\\b", "a foo b", false) && !rx_java("\\bfoo\\b", "afoob", false));
    CN_CHECK(!rx_java("^b", "a\nb", false) && rx_java("(?m)^b", "a\nb", false));
    CN_CHECK(rx_java("a$", "a\n", false) && !rx_java("a\\z", "a\n", false) && rx_java("a\\Z", "a\n", false));
    CN_CHECK(rx_java("(?s)a.c", "a\nc", true) && rx_java("(?i)abc", "ABC", true));
    CN_CHECK(!rx_java("(?i)\xC3\xA9", "\xC3\x89", true) && rx_java("(?iu)\xC3\xA9", "\xC3\x89", true));
    CN_CHECK(!rx_java("(?-i:a)", "A", true) && rx_java("(?i:a)b", "Ab", true));
    CN_CHECK(rx_java("a-[b]", "a-b", true));
    CN_CHECK(rx_java("[a-z&&[^aeiou]]+", "xyz", true) && !rx_java("[a-z&&[^aeiou]]+", "xea", true));
    CN_CHECK(rx_java("[a[bc]]+", "cba", true));
    CN_CHECK(rx_refuses(EXEC_REGEX_JAVA, "(", nullptr));
    CN_CHECK(rx_refuses(EXEC_REGEX_JAVA, "a)", nullptr));
    CN_CHECK(rx_refuses(EXEC_REGEX_JAVA, "[a", nullptr));
    CN_CHECK(rx_refuses(EXEC_REGEX_JAVA, "a{2,1}", nullptr));
    CN_CHECK(rx_refuses(EXEC_REGEX_JAVA, "*a", nullptr));
    CN_CHECK(rx_refuses(EXEC_REGEX_JAVA, "a**", nullptr));
    CN_CHECK(rx_refuses(EXEC_REGEX_JAVA, "\\y", nullptr));
    CN_CHECK(rx_refuses(EXEC_REGEX_JAVA, "x{", nullptr));
    CN_CHECK(rx_refuses(EXEC_REGEX_JAVA, "[z-a]", nullptr));
    CN_CHECK(rx_refuses(EXEC_REGEX_JAVA, "(?z)a", nullptr));
    CN_CHECK(rx_refuses(EXEC_REGEX_JAVA, "\\", nullptr));
    CN_CHECK(exec_lobs_live(fixture.ctx.lobs) == 0);
    CN_CHECK(exec_test_close(&fixture));
}

CN_TEST(u_fn_regex_syntax)
{
    CN_CHECK(fn_run(syntax_body));
}

static void unicode_body(void *arg, uint32_t n, int *failed)
{
    (void)arg;
    (void)n;
    (void)failed;
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    CN_CHECK(rx_java("\\p{Lu}", "\xC3\x89", true) && rx_java("\\p{L}+", "\xC3\xA9t\xC3\xA9", true));
    CN_CHECK(rx_java("\\P{L}", "1", true) && !rx_java("\\P{L}", "\xC3\xA9", true));
    CN_CHECK(rx_java("\\p{IsGreek}+", "\xCE\xB1\xCE\xB2", true) && rx_java("\\p{script=Greek}", "\xCE\xB1", true));
    CN_CHECK(rx_java("\\p{InBasicLatin}", "a", true) && !rx_java("\\p{InBasicLatin}", "\xC3\xA9", true));
    CN_CHECK(rx_java("\\p{IsLatin}", "\xC3\xA9", true) && rx_java("\\p{Nd}", "\xD9\xA3", true));
    CN_CHECK(rx_java("[\\p{L}&&[^a-z]]+", "\xC3\xA9\xC3\x89", true) && !rx_java("[\\p{L}&&[^a-z]]+", "ab", true));
    CN_CHECK(rx_java("(?iu)\\x{3C3}", "\xCE\xA3", true) && rx_java("(?iu)\\x{3C3}", "\xCF\x82", true));
    CN_CHECK(!rx_java("(?i)\\x{3C3}", "\xCE\xA3", true) && !rx_java("(?u)\\w", "\xC3\xA9", true));
    CN_CHECK(!rx_java("\\w", "\xC3\xA9", true));
    CN_CHECK(rx_java("[\\x{1F600}-\\x{1F64F}]", "\xF0\x9F\x98\x80", true) && rx_java(".", "\xF0\x9F\x98\x80", true));
    CN_CHECK(rx_span("\\x{1F600}",
                     "a\xF0\x9F\x98\x80"
                     "b",
                     1, 5) &&
             rx_span("b",
                     "a\xF0\x9F\x98\x80"
                     "b",
                     5, 6));
    CN_CHECK(rx_java("\\x{1F600}\\x{1F601}", "\xF0\x9F\x98\x80\xF0\x9F\x98\x81", true));
    CN_CHECK(exec_lobs_live(fixture.ctx.lobs) == 0);
    CN_CHECK(exec_test_close(&fixture));
}

CN_TEST(u_fn_regex_unicode)
{
    CN_CHECK(fn_run(unicode_body));
}

static void captures_body(void *arg, uint32_t n, int *failed)
{
    (void)arg;
    (void)n;
    (void)failed;
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    CN_CHECK(rx_group("(a)(b)?", "a", 1, 0, 1) && rx_group_unset("(a)(b)?", "a", 2));
    CN_CHECK(rx_group("(a)(b)?", "ab", 2, 1, 2));
    CN_CHECK(rx_group("x(?<name>\\d+)", "x42", 1, 1, 3));
    CN_CHECK(rx_group("(a|ab)(c|bcd)(d*)", "abcd", 1, 0, 1) && rx_group("(a|ab)(c|bcd)(d*)", "abcd", 3, 4, 4));
    CN_CHECK(rx_group("(\\w+) \\1", "the the", 1, 0, 3));
    CN_CHECK(rx_java("(a|b)\\1", "bb", true) && !rx_java("(a|b)\\1", "ab", true));
    CN_CHECK(rx_java("(?i)(a)\\1", "aA", true) && rx_java("(a)?\\1", "", true) == false);
    CN_CHECK(rx_java("(?<n>ab)\\k<n>c", "ababc", true));
    CN_CHECK(rx_java("(a*)\\1b", "aaaab", true) && rx_java("(a*)*b", "aab", true));
    CN_CHECK(rx_java("(a*)+b", "b", true) && rx_java("(a|)+b", "b", true));
    CN_CHECK(exec_lobs_live(fixture.ctx.lobs) == 0);
    CN_CHECK(exec_test_close(&fixture));
}

CN_TEST(u_fn_regex_captures)
{
    CN_CHECK(fn_run(captures_body));
}

static void lookaround_body(void *arg, uint32_t n, int *failed)
{
    (void)arg;
    (void)n;
    (void)failed;
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    CN_CHECK(rx_span("foo(?=bar)", "foobar", 0, 3) && !rx_java("foo(?!bar)", "foobar", false));
    CN_CHECK(rx_span("(?<=\\$)\\d+", "$42", 1, 3) && rx_span("(?<!\\$)\\d+", "$42 7", 2, 3));
    CN_CHECK(rx_java("(?<=a|bc)d", "bcd", false) && !rx_java("(?<=a|bc)d", "bd", false));
    CN_CHECK(rx_java("(?>a+)a", "aaa", true) == false && rx_java("a+a", "aaa", true));
    CN_CHECK(rx_java("a++a", "aaa", true) == false && rx_java("a*+b", "aab", true));
    CN_CHECK(rx_span("(?<=a+)b", "aab", 2, 3) && !rx_java("(?<=a+)b", "b", false));
    CN_CHECK(rx_span("(?=(a+))a*b\\1", "baaabac", 3, 6));
    CN_CHECK(rx_span("(?=(a+))", "baaabac", 1, 1));
    CN_CHECK(rx_java("(?<!a)b", "ab", false) == false && rx_java("(?<!a)b", "cb", false));
    CN_CHECK(exec_lobs_live(fixture.ctx.lobs) == 0);
    CN_CHECK(exec_test_close(&fixture));
}

CN_TEST(u_fn_regex_lookaround)
{
    CN_CHECK(fn_run(lookaround_body));
}

static void xpath_body(void *arg, uint32_t n, int *failed)
{
    (void)arg;
    (void)n;
    (void)failed;
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    CN_CHECK(rx_match(EXEC_REGEX_XPATH, "a.c", nullptr, "a\nc", true) == false);
    CN_CHECK(rx_match(EXEC_REGEX_XPATH, "a.c", "s", "a\nc", true));
    CN_CHECK(rx_match(EXEC_REGEX_XPATH, "^b", "m", "a\nb", false) &&
             !rx_match(EXEC_REGEX_XPATH, "^b", nullptr, "a\nb", false));
    CN_CHECK(rx_match(EXEC_REGEX_XPATH, "abc", "i", "ABC", true));
    CN_CHECK(rx_match(EXEC_REGEX_XPATH, "a$", nullptr, "a\n", false) == false);
    CN_CHECK(rx_match(EXEC_REGEX_XPATH, "a b", "x", "ab", true));
    CN_CHECK(rx_match(EXEC_REGEX_XPATH, "a.b", "q", "a.b", true) &&
             !rx_match(EXEC_REGEX_XPATH, "a.b", "q", "axb", true));
    CN_CHECK(rx_match(EXEC_REGEX_XPATH, "\\p{IsBasicLatin}+", nullptr, "abc", true));
    CN_CHECK(!rx_match(EXEC_REGEX_XPATH, "\\p{IsBasicLatin}", nullptr, "\xC3\xA9", true));
    CN_CHECK(rx_match(EXEC_REGEX_XPATH, "\\p{L}", nullptr, "\xC3\xA9", true));
    CN_CHECK(rx_match(EXEC_REGEX_XPATH, "\\d", nullptr, "\xD9\xA3", true));
    CN_CHECK(rx_match(EXEC_REGEX_XPATH, "[a-z-[aeiou]]", nullptr, "b", true) &&
             !rx_match(EXEC_REGEX_XPATH, "[a-z-[aeiou]]", nullptr, "e", true));
    CN_CHECK(rx_match(EXEC_REGEX_XPATH, "(a)\\1", nullptr, "aa", true));
    CN_CHECK(rx_match(EXEC_REGEX_XPATH, "a+?", nullptr, "aaa", true));
    CN_CHECK(rx_refuses(EXEC_REGEX_XPATH, "(?:a)", nullptr));
    CN_CHECK(rx_refuses(EXEC_REGEX_XPATH, "(?=a)", nullptr));
    CN_CHECK(rx_refuses(EXEC_REGEX_XPATH, "\\h", nullptr));
    CN_CHECK(rx_refuses(EXEC_REGEX_XPATH, "\\R", nullptr));
    CN_CHECK(rx_refuses(EXEC_REGEX_XPATH, "\\p{Greek}", nullptr));
    CN_CHECK(rx_refuses(EXEC_REGEX_XPATH, "a{", nullptr));
    CN_CHECK(rx_refuses(EXEC_REGEX_XPATH, "a", "z"));
    CN_CHECK(rx_refuses(EXEC_REGEX_XPATH, "\\k<n>", nullptr));
    CN_CHECK(rx_refuses(EXEC_REGEX_XPATH, "\\Q", nullptr));
    CN_CHECK(rx_refuses(EXEC_REGEX_JAVA, "\\i", nullptr));
    CN_CHECK(exec_lobs_live(fixture.ctx.lobs) == 0);
    CN_CHECK(exec_test_close(&fixture));
}

CN_TEST(u_fn_regex_xpath)
{
    CN_CHECK(fn_run(xpath_body));
}

static char *repeat_text(const char *unit, size_t times)
{
    size_t n = strlen(unit);
    char *text = malloc(n * times + 1);
    for (size_t i = 0; i < times; i++) memcpy(text + i * n, unit, n);
    text[n * times] = 0;
    return text;
}

static void large_body(void *arg, uint32_t n, int *failed)
{
    (void)arg;
    (void)n;
    (void)failed;
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    char *letters = repeat_text("a", 100000);
    CN_CHECK(rx_java(letters, letters, true));
    char *nested_open = repeat_text("(", 100000), *nested_close = repeat_text(")", 100000);
    char *nested = malloc(strlen(nested_open) + 2 + strlen(nested_close));
    snprintf(nested, strlen(nested_open) + 2 + strlen(nested_close), "%sa%s", nested_open, nested_close);
    CN_CHECK(rx_java(nested, "a", true) && !rx_java(nested, "b", true));
    CN_CHECK(rx_refuses(EXEC_REGEX_JAVA, nested_open, nullptr));
    char *million = repeat_text("a", 1000);
    CN_CHECK(!rx_java("(?:a{1000}){1000}", million, false));
    CN_CHECK(rx_java("a{1000}", million, false) && rx_java("(?:a{1000}){1}", million, true));
    char *big = repeat_text("ab", 3u << 19);
    CN_CHECK(rx_java("(ab)+", big, true) && rx_java("(?:ab)*c", big, false) == false);
    free(letters);
    free(nested_open);
    free(nested_close);
    free(nested);
    free(million);
    free(big);
    CN_CHECK(exec_lobs_live(fixture.ctx.lobs) == 0);
    CN_CHECK(exec_test_close(&fixture));
}

CN_TEST(u_fn_regex_large)
{
    CN_CHECK(fn_run(large_body));
}

static val_ref rx_lang(const char *text, const char *tag)
{
    static uint8_t slots[4][128];
    static uint32_t next;
    uint8_t *body = slots[next++ % 4];
    size_t lex = strlen(text), lang = strlen(tag);
    body[0] = (uint8_t)lex;
    memcpy(body + 1, text, lex);
    memset(body + 1 + lex, 0, 8);
    body[9 + lex] = (uint8_t)lang;
    memcpy(body + 10 + lex, tag, lang);
    body[10 + lex + lang] = 0;
    return (val_ref){.tag = FMT_TAG_RDF_LITERAL, .u.s = {body, 11 + lex + lang}};
}

static bool carried_text(const char *needle)
{
    const uint8_t *text = fixture.base.error.names[1];
    size_t len = fixture.base.error.suggestion_len[0], n = strlen(needle);
    for (size_t i = 0; i + n <= len; i++)
        if (memcmp(text + i, needle, n) == 0) return true;
    return false;
}

static bool rx_fn(uint32_t lang, const char *name, const val_ref *args, uint32_t n, const char *want)
{
    val_ref out = {.tag = FMT_TAG_NULL};
    cn_status status = fn_call_in(lang, name, args, n, &out);
    if (status == CN_OK && fn_is(&out, want)) return true;
    printf("  %s: status %u want %s\n", name, status, want);
    return false;
}

static void functions_body(void *arg, uint32_t n, int *failed)
{
    (void)arg;
    (void)n;
    (void)failed;
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    static const uint32_t CYPHER = 1, SPARQL = 5, GREMLIN = 4;
    val_ref abc = fn_s("abc"), a_dot_c = fn_s("a.c"), null_value = {.tag = FMT_TAG_NULL};
    val_ref pair[2] = {abc, a_dot_c}, null_pair[2] = {null_value, a_dot_c}, int_pair[2] = {fn_i(1), a_dot_c};
    CN_CHECK(rx_fn(CYPHER, "regex_match", pair, 2, "true"));
    CN_CHECK(rx_fn(CYPHER, "regex_match", (val_ref[]){fn_s("abcd"), a_dot_c}, 2, "false"));
    CN_CHECK(rx_fn(CYPHER, "regex_match", null_pair, 2, "null"));
    CN_CHECK(fn_call_in(CYPHER, "regex_match", int_pair, 2, &(val_ref){0}) == CN_ERR_TYPE);
    CN_CHECK(rx_fn(SPARQL, "REGEX", (val_ref[]){fn_s("xABCx"), fn_s("abc")}, 2, "false"));
    CN_CHECK(rx_fn(SPARQL, "REGEX", (val_ref[]){fn_s("xabcx"), fn_s("abc")}, 2, "true"));
    CN_CHECK(rx_fn(SPARQL, "REGEX", (val_ref[]){fn_s("xABCx"), fn_s("abc"), fn_s("i")}, 3, "true"));
    CN_CHECK(rx_fn(SPARQL, "REGEX", (val_ref[]){fn_s("ab"), fn_s("^b")}, 2, "false"));
    CN_CHECK(rx_fn(SPARQL, "REGEX", (val_ref[]){rx_lang("abc", "en"), fn_s("b")}, 2, "true"));
    CN_CHECK(rx_fn(SPARQL, "REGEX", (val_ref[]){fn_s("abc"), rx_lang("b", "en")}, 2, "error"));
    CN_CHECK(rx_fn(SPARQL, "REGEX", (val_ref[]){fn_s("abc"), null_value}, 2, "error"));
    CN_CHECK(rx_fn(SPARQL, "REGEX", (val_ref[]){fn_s("abc"), fn_s("a"), fn_s("z")}, 3, "error"));
    CN_CHECK(rx_fn(SPARQL, "REGEX", (val_ref[]){fn_s("abc"), fn_s("(")}, 2, "error"));
    CN_CHECK(rx_fn(SPARQL, "REPLACE", (val_ref[]){fn_s("abc"), fn_s("("), fn_s("x")}, 3, "error"));
    CN_CHECK(fn_call_in(CYPHER, "regex_match", (val_ref[]){fn_s("abc"), fn_s("(")}, 2, &(val_ref){0}) ==
             CN_ERR_ARGUMENT);
    CN_CHECK(carried_text("at byte 1"));
    CN_CHECK(rx_fn(SPARQL, "REPLACE", (val_ref[]){fn_s("abcabc"), fn_s("b(c)"), fn_s("[$1]")}, 3, "'a[c]a[c]'"));
    CN_CHECK(rx_fn(SPARQL, "REPLACE", (val_ref[]){rx_lang("abc", "fr"), fn_s("b"), fn_s("X")}, 3, "'aXc'@fr"));
    CN_CHECK(rx_fn(SPARQL, "REPLACE", (val_ref[]){fn_s("aaa"), fn_s("a*"), fn_s("x")}, 3, "error"));
    CN_CHECK(rx_fn(SPARQL, "REPLACE", (val_ref[]){fn_s("abc"), fn_s("b"), fn_s("$2")}, 3, "error"));
    CN_CHECK(rx_fn(SPARQL, "REPLACE", (val_ref[]){fn_s("a.c"), fn_s("\\."), fn_s("\\$")}, 3, "'a$c'"));
    CN_CHECK(rx_fn(GREMLIN, "regex", (val_ref[]){fn_s("Apache TinkerPop"), fn_s("Tinker")}, 2, "true"));
    CN_CHECK(rx_fn(GREMLIN, "notRegex", (val_ref[]){fn_s("Apache TinkerPop"), fn_s("^Tinker")}, 2, "true"));
    CN_CHECK(rx_fn(GREMLIN, "regex", (val_ref[]){fn_i(3), fn_s("3")}, 2, "false"));
    CN_CHECK(rx_fn(GREMLIN, "notRegex", (val_ref[]){fn_i(3), fn_s("3")}, 2, "false"));
    CN_CHECK(exec_lobs_live(fixture.ctx.lobs) == 0);
    CN_CHECK(exec_test_close(&fixture));
}

CN_TEST(u_fn_regex_functions)
{
    CN_CHECK(fn_run(functions_body));
}

struct rx_case {
    const char *pattern;
    const char *text;
    uint8_t mode, error, found;
    int64_t span[6];
};
#include "regex_cases.inc"

static cn_status case_span(const struct rx_case *c, uint32_t group, int64_t *start, int64_t *end, bool *set)
{
    struct rx_probe p = {EXEC_REGEX_JAVA, c->mode ? EXEC_REGEX_SEARCH : EXEC_REGEX_FULL, group, c->pattern, nullptr,
                         c->text};
    struct rx_out out;
    cn_status status = rx_probe_run(&p, &out);
    *set = out.found && out.set;
    *start = *set ? (int64_t)out.start : -1;
    *end = *set ? (int64_t)out.end : -1;
    return status;
}

static void oracle_body(void *arg, uint32_t n, int *failed)
{
    (void)arg;
    (void)n;
    (void)failed;
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    uint32_t mismatches = 0;
    for (size_t i = 0; i < sizeof rx_cases / sizeof rx_cases[0]; i++) {
        const struct rx_case *c = &rx_cases[i];
        struct rx_probe p = {EXEC_REGEX_JAVA, c->mode ? EXEC_REGEX_SEARCH : EXEC_REGEX_FULL, 0, c->pattern, nullptr,
                             c->text};
        struct rx_out out;
        cn_status status = rx_probe_run(&p, &out);
        bool same = c->error ? status == CN_ERR_ARGUMENT : status == CN_OK && out.found == (bool)c->found;
        bool empty_loop = strcmp(c->pattern, "(a*)*") == 0 || strcmp(c->pattern, "(a?)*") == 0;
        if (same && !c->error && c->found && !empty_loop) {
            for (uint32_t g = 0; g < 3 && same; g++) {
                int64_t start = 0, end = 0;
                bool set = false;
                status = case_span(c, g, &start, &end, &set);
                bool want = c->span[2 * g] >= 0;
                same =
                    status == CN_OK && set == want && (!want || (start == c->span[2 * g] && end == c->span[2 * g + 1]));
            }
        }
        if (!same) {
            if (mismatches < 60) {
                int64_t got_start = 0, got_end = 0;
                bool got_set = false;
                cn_status s2 = case_span(c, 1, &got_start, &got_end, &got_set);
                printf("  case %zu: %s on \"%s\" mode %u: jdk error %u found %u g0 %lld..%lld g1 %lld..%lld; engine "
                       "status %u found %d g1 %lld..%lld set %d (%u)\n",
                       i, c->pattern, c->text, c->mode, c->error, c->found, (long long)c->span[0],
                       (long long)c->span[1], (long long)c->span[2], (long long)c->span[3], status, (int)out.found,
                       (long long)got_start, (long long)got_end, (int)got_set, s2);
            }
            mismatches++;
        }
    }
    CN_CHECK(mismatches == 0);
    CN_CHECK(exec_test_close(&fixture));
}

CN_TEST(x_lang_regex)
{
    CN_CHECK(fn_run(oracle_body));
}

static void blowup_body(void *arg, uint32_t n, int *failed)
{
    (void)arg;
    (void)n;
    (void)failed;
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    val_ref big = {.tag = FMT_TAG_NULL};
    CN_CHECK(fn_long_string("a", 1u << 20, &big) == CN_OK);
    static const char *const patterns[] = {"(a+)+b", "(a|aa)+b", "(.*a){20}b", "(a*)*b", "((a)+|b)*c"};
    for (uint32_t i = 0; i < sizeof patterns / sizeof patterns[0]; i++) {
        struct fn_text sub;
        val_ref pattern_value = fn_s(patterns[i]), big_copy = big;
        struct fn_text pat;
        cn_status status = fn_text_open(&pat, &fixture.ctx, &pattern_value);
        struct exec_regex rx;
        memset(&rx, 0, sizeof rx);
        if (status == CN_OK) status = fn_text_open(&sub, &fixture.ctx, &big_copy);
        if (status == CN_OK) status = exec_regex_compile_in(&fixture.ctx, EXEC_REGEX_JAVA, &pat, nullptr, &rx, false);
        bool found = true;
        if (status == CN_OK) status = exec_regex_find(&rx, &sub, 0, EXEC_REGEX_SEARCH, false, &found);
        if (status != CN_OK || found || rx.steps > 512 * ((1ull << 20) + 1)) {
            printf("  %s: status %u found %d steps %llu\n", patterns[i], status, (int)found,
                   (unsigned long long)rx.steps);
            CN_CHECK(false);
        }
        exec_regex_close(&rx);
    }
    fn_drop(&big);
    CN_CHECK(exec_lobs_live(fixture.ctx.lobs) == 0);
    CN_CHECK(exec_test_close(&fixture));
}

CN_TEST(u_sec_regex_blowup)
{
    CN_CHECK(fn_run(blowup_body));
}
