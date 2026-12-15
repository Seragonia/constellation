/* SPARQL's functions: terms, strings with language tags, numbers with XPath rounding, date parts, hashes, SAMPLE and
 * GROUP_CONCAT. An error renders as "error". */
#include "fn_test.h"

static bool sp_gives(const char *name, const val_ref *args, uint32_t n, const char *want)
{
    val_ref out;
    cn_status status = fn_call_in(5, name, args, n, &out);
    if (status == CN_OK) return fn_is(&out, want);
    printf("  %s: status %u %s\n", name, status, fixture.base.error.message);
    return false;
}

/* "text"@tag, in one of a few static slots. */
static val_ref sp_lang(const char *text, const char *tag)
{
    static uint8_t slots[8][128];
    static uint32_t next;
    uint8_t *body = slots[next++ % 8];
    size_t lex = strlen(text), lang = strlen(tag);
    body[0] = (uint8_t)lex;
    memcpy(body + 1, text, lex);
    memset(body + 1 + lex, 0, 8);
    body[9 + lex] = (uint8_t)lang;
    memcpy(body + 10 + lex, tag, lang);
    body[10 + lex + lang] = 0;
    return (val_ref){.tag = FMT_TAG_RDF_LITERAL, .u.s = {body, 11 + lex + lang}};
}

static val_ref sp_iri(const char *text)
{
    return (val_ref){.tag = FMT_TAG_IRI, .u.s = {(const uint8_t *)text, strlen(text)}};
}

static val_ref sp_dec(const char *text)
{
    static uint8_t slots[4][64];
    static uint32_t next;
    uint8_t *bytes = slots[next++ % 4];
    const cn_slice slice = {(const uint8_t *)text, strlen(text)};
    struct base_src src = base_src_slice(&slice);
    /* the render sink keeps the encoding's bytes as they come */
    struct fn_render render = {{fn_render_write}, (char *)bytes, 0, 64};
    val_ref out = {.tag = FMT_TAG_NULL};
    if (val_dec_parse(&src, &render.base) != CN_OK) return out;
    base_cursor cur = {bytes, bytes + render.len};
    return val_decode(&cur, &out) ? out : (val_ref){.tag = FMT_TAG_NULL};
}

static void terms_body(void *, uint32_t, int *failed)
{
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    const val_ref unbound = {.tag = FMT_TAG_UNBOUND}, yes = {.tag = FMT_TAG_TRUE};
    val_ref blank = {.tag = FMT_TAG_BLANK_NODE}, iri = sp_iri("http://example.org/a"), chat = sp_lang("chat", "fr");
    CN_CHECK(sp_gives("STR", &iri, 1, "'http://example.org/a'") && sp_gives("STR", &chat, 1, "'chat'"));
    val_ref numbers[] = {fn_i(-7), fn_f(1500.0), fn_f(0.25), sp_dec("2"), sp_dec("-0.50")};
    CN_CHECK(sp_gives("STR", &numbers[0], 1, "'-7'") && sp_gives("STR", &numbers[1], 1, "'1.5E3'"));
    CN_CHECK(sp_gives("STR", &numbers[2], 1, "'2.5E-1'") && sp_gives("STR", &numbers[3], 1, "'2.0'"));
    CN_CHECK(sp_gives("STR", &numbers[4], 1, "'-0.50'") && sp_gives("STR", &yes, 1, "'true'"));
    CN_CHECK(sp_gives("STR", &blank, 1, "error") && sp_gives("STR", &unbound, 1, "error"));
    CN_CHECK(sp_gives("LANG", &chat, 1, "'fr'") && sp_gives("LANG", &numbers[0], 1, "''"));
    CN_CHECK(sp_gives("LANG", &iri, 1, "error"));
    val_ref text = fn_s("http://example.org/b");
    CN_CHECK(sp_gives("IRI", &text, 1, "<http://example.org/b>") && sp_gives("IRI", &iri, 1, "<http://example.org/a>"));
    CN_CHECK(sp_gives("IRI", &numbers[0], 1, "error"));
    CN_CHECK(sp_gives("ISIRI", &iri, 1, "true") && sp_gives("ISIRI", &chat, 1, "false"));
    CN_CHECK(sp_gives("ISBLANK", &blank, 1, "true") && sp_gives("ISBLANK", &iri, 1, "false"));
    CN_CHECK(sp_gives("ISLITERAL", &chat, 1, "true") && sp_gives("ISLITERAL", &blank, 1, "false"));
    CN_CHECK(sp_gives("ISNUMERIC", &numbers[4], 1, "true") && sp_gives("ISNUMERIC", &text, 1, "false"));
    CN_CHECK(sp_gives("ISIRI", &unbound, 1, "error") && sp_gives("BOUND", &unbound, 1, "false"));
    val_ref same[] = {fn_i(1), sp_dec("1")}, twin[] = {sp_lang("a", "en"), sp_lang("a", "en")};
    CN_CHECK(sp_gives("SAMETERM", same, 2, "false") && sp_gives("SAMETERM", twin, 2, "true"));
    val_ref firsts[] = {unbound, unbound, fn_i(3), fn_i(4)};
    CN_CHECK(sp_gives("COALESCE", firsts, 4, "3") && sp_gives("COALESCE", firsts, 2, "error"));
    val_ref branch[] = {fn_s(""), fn_i(1), fn_i(2)};
    CN_CHECK(sp_gives("IF", branch, 3, "2"));
    branch[0] = sp_dec("0.5");
    CN_CHECK(sp_gives("IF", branch, 3, "1"));
    branch[0] = iri;
    CN_CHECK(sp_gives("IF", branch, 3, "error"));
    CN_CHECK(exec_test_close(&fixture));
}

CN_TEST(u_fn_sparql_terms)
{
    CN_CHECK(fn_run(terms_body));
}

static void strings_body(void *, uint32_t, int *failed)
{
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    val_ref word = fn_s("foobar"), tagged = sp_lang("foobar", "en"), one = fn_i(1);
    CN_CHECK(sp_gives("STRLEN", &word, 1, "6") && sp_gives("STRLEN", &tagged, 1, "6"));
    CN_CHECK(sp_gives("STRLEN", &one, 1, "error"));
    val_ref sub[] = {word, fn_i(4), fn_i(1)};
    CN_CHECK(sp_gives("SUBSTR", sub, 2, "'bar'") && sp_gives("SUBSTR", sub, 3, "'b'"));
    val_ref digits[] = {fn_s("12345"), fn_f(1.5), fn_f(2.6)};
    CN_CHECK(sp_gives("SUBSTR", digits, 3, "'234'"));
    digits[1] = fn_i(0);
    digits[2] = fn_i(3);
    CN_CHECK(sp_gives("SUBSTR", digits, 3, "'12'"));
    digits[1] = fn_f(NAN);
    CN_CHECK(sp_gives("SUBSTR", digits, 3, "''"));
    val_ref sub_tagged[] = {tagged, fn_i(4)};
    CN_CHECK(sp_gives("SUBSTR", sub_tagged, 2, "'bar'@en"));
    val_ref pair[] = {word, fn_s("foo")};
    CN_CHECK(sp_gives("STRSTARTS", pair, 2, "true") && sp_gives("STRENDS", pair, 2, "false"));
    CN_CHECK(sp_gives("CONTAINS", pair, 2, "true"));
    pair[0] = tagged;
    CN_CHECK(sp_gives("STRSTARTS", pair, 2, "true"));
    pair[1] = sp_lang("foo", "fr");
    CN_CHECK(sp_gives("STRSTARTS", pair, 2, "error"));
    pair[0] = word;
    pair[1] = sp_lang("foo", "en");
    CN_CHECK(sp_gives("CONTAINS", pair, 2, "error"));
    val_ref before[] = {fn_s("abc"), fn_s("b")};
    CN_CHECK(sp_gives("STRBEFORE", before, 2, "'a'") && sp_gives("STRAFTER", before, 2, "'c'"));
    before[0] = sp_lang("abc", "en");
    before[1] = fn_s("bc");
    CN_CHECK(sp_gives("STRBEFORE", before, 2, "'a'@en"));
    before[1] = fn_s("xyz");
    CN_CHECK(sp_gives("STRBEFORE", before, 2, "''"));
    before[1] = fn_s("");
    CN_CHECK(sp_gives("STRAFTER", before, 2, "'abc'@en"));
    val_ref parts[] = {sp_lang("foo", "en"), sp_lang("bar", "en"), fn_s("!")};
    CN_CHECK(sp_gives("CONCAT", parts, 2, "'foobar'@en") && sp_gives("CONCAT", parts, 3, "'foobar!'"));
    CN_CHECK(sp_gives("CONCAT", parts, 0, "''"));
    parts[1] = one;
    CN_CHECK(sp_gives("CONCAT", parts, 2, "error"));
    val_ref uri[] = {fn_s("Los Angeles"), fn_s("caf\xc3\xa9~")};
    CN_CHECK(sp_gives("ENCODE_FOR_URI", &uri[0], 1, "'Los%20Angeles'"));
    CN_CHECK(sp_gives("ENCODE_FOR_URI", &uri[1], 1, "'caf%C3%A9~'"));
    val_ref match[] = {fn_s("fr-be"), fn_s("FR")};
    CN_CHECK(sp_gives("LANGMATCHES", match, 2, "true"));
    match[0] = fn_s("frx");
    CN_CHECK(sp_gives("LANGMATCHES", match, 2, "false"));
    match[1] = fn_s("*");
    CN_CHECK(sp_gives("LANGMATCHES", match, 2, "true"));
    match[0] = fn_s("");
    CN_CHECK(sp_gives("LANGMATCHES", match, 2, "false"));
    /* a 3,000-byte string: a temp large value in and out */
    val_ref big, cut[3];
    CN_CHECK(fn_long_string("ab", 3000, &big) == CN_OK);
    CN_CHECK(sp_gives("STRLEN", &big, 1, "3000"));
    cut[0] = big;
    cut[1] = fn_i(2);
    cut[2] = fn_i(1500);
    CN_CHECK(sp_gives("SUBSTR", cut, 3, "<1500 bytes>"));
    cut[1] = fn_s("ba");
    CN_CHECK(sp_gives("STRAFTER", cut, 2, "<2997 bytes>"));
    fn_drop(&big);
    CN_CHECK(exec_test_close(&fixture));
}

CN_TEST(u_fn_sparql_strings)
{
    CN_CHECK(fn_run(strings_body));
}

static void case_body(void *, uint32_t, int *failed)
{
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    val_ref word = fn_s("ab"), digraph = fn_s("\xC7\x84");
    val_ref german = sp_lang("stra\xC3\x9F"
                             "e",
                             "de"),
            french = sp_lang("\xC3\x80"
                             "B",
                             "fr");
    val_ref greek = sp_lang("\xCE\xB1\xCE\xB2", "el"), unbound = {.tag = FMT_TAG_UNBOUND},
            nothing = {.tag = FMT_TAG_NULL};
    CN_CHECK(sp_gives("UCASE", &german, 1, "'STRASSE'@de") && sp_gives("LCASE", &french, 1,
                                                                       "'\xC3\xA0"
                                                                       "b'@fr"));
    CN_CHECK(sp_gives("UCASE", &greek, 1, "'\xCE\x91\xCE\x92'@el") && sp_gives("UCASE", &word, 1, "'AB'"));
    CN_CHECK(sp_gives("LCASE", &digraph, 1, "'\xC7\x86'") && sp_gives("UCASE", &digraph, 1, "'\xC7\x84'"));
    CN_CHECK(sp_gives("UCASE", &unbound, 1, "error") && sp_gives("LCASE", &nothing, 1, "error"));
    val_ref number = fn_i(1), iri = sp_iri("http://example.org/a");
    CN_CHECK(sp_gives("UCASE", &number, 1, "error") && sp_gives("LCASE", &iri, 1, "error"));
    val_ref big, upper;
    CN_CHECK(fn_long_string("\xC3\x9F", 3000, &big) == CN_OK);
    CN_CHECK(fn_call_in(5, "UCASE", &big, 1, &upper) == CN_OK && fn_is(&upper, "<3000 bytes>"));
    fn_drop(&upper);
    fn_drop(&big);
    CN_CHECK(exec_test_close(&fixture));
}

CN_TEST(u_fn_sparql_case)
{
    CN_CHECK(fn_run(case_body));
}

static void numbers_body(void *, uint32_t, int *failed)
{
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    val_ref values[] = {fn_i(-2), fn_f(2.5), fn_f(-2.5), fn_f(-0.4), sp_dec("-2.5"), sp_dec("1.2"), sp_dec("-1.2")};
    CN_CHECK(sp_gives("ABS", &values[0], 1, "2") && sp_gives("ROUND", &values[1], 1, "3.0"));
    CN_CHECK(sp_gives("ROUND", &values[2], 1, "-2.0") && sp_gives("ROUND", &values[3], 1, "-0.0"));
    CN_CHECK(sp_gives("CEIL", &values[2], 1, "-2.0") && sp_gives("FLOOR", &values[2], 1, "-3.0"));
    CN_CHECK(sp_gives("ROUND", &values[4], 1, "-2") && sp_gives("ABS", &values[4], 1, "2.5"));
    CN_CHECK(sp_gives("CEIL", &values[5], 1, "2") && sp_gives("FLOOR", &values[5], 1, "1"));
    CN_CHECK(sp_gives("CEIL", &values[6], 1, "-1") && sp_gives("FLOOR", &values[6], 1, "-2"));
    val_ref text = fn_s("1");
    CN_CHECK(sp_gives("ABS", &text, 1, "error"));
    val_ref out;
    CN_CHECK(fn_call_in(5, "RAND", nullptr, 0, &out) == CN_OK && out.tag == FMT_TAG_FLOAT && out.u.f >= 0 &&
             out.u.f < 1);
    CN_CHECK(exec_test_close(&fixture));
}

CN_TEST(u_fn_sparql_numbers)
{
    CN_CHECK(fn_run(numbers_body));
}

static void dates_body(void *, uint32_t, int *failed)
{
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    val_ref text = fn_s("2011-01-10T14:45:13.815-05:00"), when, local, utc;
    CN_CHECK(fn_call("datetime", &text, 1, &when) == CN_OK);
    text = fn_s("2011-01-10T14:45:13");
    CN_CHECK(fn_call("localdatetime", &text, 1, &local) == CN_OK);
    text = fn_s("2011-01-10T14:45:13Z");
    CN_CHECK(fn_call("datetime", &text, 1, &utc) == CN_OK);
    CN_CHECK(sp_gives("YEAR", &when, 1, "2011") && sp_gives("MONTH", &when, 1, "1") && sp_gives("DAY", &when, 1, "10"));
    CN_CHECK(sp_gives("HOURS", &when, 1, "14") && sp_gives("MINUTES", &when, 1, "45"));
    CN_CHECK(sp_gives("SECONDS", &when, 1, "13.815000000"));
    CN_CHECK(sp_gives("TZ", &when, 1, "'-05:00'") && sp_gives("TZ", &utc, 1, "'Z'") && sp_gives("TZ", &local, 1, "''"));
    CN_CHECK(sp_gives("TIMEZONE", &local, 1, "error"));
    CN_CHECK(sp_gives("YEAR", &text, 1, "error"));
    val_ref now;
    CN_CHECK(fn_call_in(5, "NOW", nullptr, 0, &now) == CN_OK && now.tag == FMT_TAG_DATETIME);
    CN_CHECK(exec_test_close(&fixture));
}

CN_TEST(u_fn_sparql_dates)
{
    CN_CHECK(fn_run(dates_body));
}

static void hashes_body(void *, uint32_t, int *failed)
{
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    val_ref abc = fn_s("abc"), empty = fn_s(""), tagged = sp_lang("abc", "en"), big;
    CN_CHECK(sp_gives("MD5", &abc, 1, "'900150983cd24fb0d6963f7d28e17f72'"));
    CN_CHECK(sp_gives("MD5", &empty, 1, "'d41d8cd98f00b204e9800998ecf8427e'"));
    CN_CHECK(sp_gives("SHA1", &abc, 1, "'a9993e364706816aba3e25717850c26c9cd0d89d'"));
    CN_CHECK(sp_gives("SHA256", &abc, 1, "'ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad'"));
    CN_CHECK(
        sp_gives("SHA384", &abc, 1,
                 "'cb00753f45a35e8bb5a03d699ac65007272c32ab0eded1631a8b605a43ff5bed8086072ba1e7cc2358baeca134c825a7'"));
    CN_CHECK(
        sp_gives("SHA512", &abc, 1,
                 "'ddaf35a193617abacc417349ae20413112e6fa4e89a97ea20a9eeee64b55d39a2192992a274fc1a836ba3c23a3feebbd4"
                 "54d4423643ce80e2a9ac94fa54ca49f'"));
    CN_CHECK(sp_gives("MD5", &tagged, 1, "error"));
    /* a million 'a': the FIPS 180 long message, read from a temp large value */
    CN_CHECK(fn_long_string("a", 1000000, &big) == CN_OK);
    CN_CHECK(sp_gives("SHA256", &big, 1, "'cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0'"));
    CN_CHECK(sp_gives("SHA1", &big, 1, "'34aa973cd4c4daa4f61eeb2bdbad27316534016f'"));
    fn_drop(&big);
    val_ref first, second;
    CN_CHECK(fn_call_in(5, "STRUUID", nullptr, 0, &first) == CN_OK && first.u.s.len == 36 && first.u.s.ptr[14] == '4');
    CN_CHECK(fn_call_in(5, "UUID", nullptr, 0, &second) == CN_OK && second.tag == FMT_TAG_IRI && second.u.s.len == 45 &&
             memcmp(second.u.s.ptr, "urn:uuid:", 9) == 0);
    CN_CHECK(exec_test_close(&fixture));
}

CN_TEST(u_fn_sparql_hashes)
{
    CN_CHECK(fn_run(hashes_body));
}

static _Alignas(16) uint8_t sp_state[4096];

static bool sp_agg_out(const char *name, uint32_t argc, const val_ref *rows, uint32_t n_rows, val_ref *out)
{
    const struct func_entry *entry = fn_find(5, name, argc);
    if (entry == nullptr) return false;
    const struct exec_agg_vtab *vtab = entry->impl;
    cn_status status = CN_OK;
    if (n_rows == 0) {
        status = vtab->empty(&fixture.ctx, out);
    } else {
        vtab->init(&fixture.ctx, sp_state);
        for (uint32_t i = 0; i < n_rows && status == CN_OK; i++)
            status = vtab->step(&fixture.ctx, sp_state, &rows[(size_t)i * argc], argc);
        if (status == CN_OK) status = vtab->finalize(&fixture.ctx, sp_state, out);
    }
    if (status != CN_OK) printf("  %s: status %u %s\n", name, status, fixture.base.error.message);
    if (n_rows > 0 && vtab->close != nullptr) vtab->close(&fixture.ctx, sp_state);
    return status == CN_OK;
}

static bool sp_agg(const char *name, uint32_t argc, const val_ref *rows, uint32_t n_rows, const char *want)
{
    val_ref out;
    return sp_agg_out(name, argc, rows, n_rows, &out) && fn_is(&out, want);
}

static void aggregates_body(void *, uint32_t, int *failed)
{
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    const val_ref unbound = {.tag = FMT_TAG_UNBOUND};
    val_ref samples[] = {unbound, fn_i(4), fn_i(5)};
    CN_CHECK(sp_agg("SAMPLE", 1, samples, 3, "4") && sp_agg("SAMPLE", 1, samples, 1, "error"));
    CN_CHECK(sp_agg("SAMPLE", 1, samples, 0, "error"));
    val_ref words[] = {fn_s("a"), sp_lang("b", "en"), unbound, fn_s("c")};
    CN_CHECK(sp_agg("GROUP_CONCAT", 1, words, 4, "'a b c'") && sp_agg("GROUP_CONCAT", 1, words, 0, "''"));
    val_ref joined[] = {fn_s("a"), fn_s(", "), fn_s("b"), fn_s(", ")};
    CN_CHECK(sp_agg("GROUP_CONCAT", 2, joined, 2, "'a, b'"));
    val_ref mixed[] = {fn_s("a"), fn_i(1)};
    CN_CHECK(sp_agg("GROUP_CONCAT", 1, mixed, 2, "error"));
    CN_CHECK(exec_test_close(&fixture));
}

CN_TEST(u_fn_sparql_aggregates)
{
    CN_CHECK(fn_run(aggregates_body));
}

static _Alignas(16) uint8_t sp_other[4096];

static void typed_aggregates_body(void *, uint32_t, int *failed)
{
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    const val_ref unbound = {.tag = FMT_TAG_UNBOUND};
    val_ref counted[] = {unbound, fn_i(4), fn_s("x")};
    CN_CHECK(sp_agg("COUNT", 1, counted, 3, "2") && sp_agg("COUNT", 0, counted, 3, "3"));
    CN_CHECK(sp_agg("COUNT", 1, counted, 0, "0"));
    val_ref ints[] = {fn_i(4), fn_i(5)}, mixed[] = {fn_i(1), sp_dec("2.5")}, scales[] = {sp_dec("1.50"), fn_i(2)};
    CN_CHECK(sp_agg("SUM", 1, ints, 2, "9") && sp_agg("SUM", 1, mixed, 2, "3.5") &&
             sp_agg("SUM", 1, scales, 2, "3.50"));
    const struct exec_agg_vtab *cy_sum = fn_find(1, "sum", 1)->impl;
    val_ref price = sp_dec("1.25"), total;
    cy_sum->init(&fixture.ctx, sp_state);
    CN_CHECK(cy_sum->step(&fixture.ctx, sp_state, &price, 1) == CN_OK);
    CN_CHECK(cy_sum->finalize(&fixture.ctx, sp_state, &total) == CN_OK && total.tag == FMT_TAG_DECIMAL &&
             fn_is(&total, "1.25"));
    cy_sum->close(&fixture.ctx, sp_state);
    val_ref floats[] = {fn_i(1), fn_f(0.5), sp_dec("0.25")};
    CN_CHECK(sp_agg("SUM", 1, floats, 2, "1.5") && sp_agg("SUM", 1, floats, 3, "1.75"));
    CN_CHECK(sp_agg("SUM", 1, ints, 0, "0") && sp_agg("SUM", 1, (val_ref[]){unbound, fn_i(4)}, 2, "4"));
    CN_CHECK(sp_agg("SUM", 1, (val_ref[]){fn_i(1), fn_s("a")}, 2, "error"));
    CN_CHECK(sp_agg("SUM", 1, (val_ref[]){fn_i(1), sp_iri("http://a")}, 2, "error"));
    val_ref halves[] = {fn_i(1), fn_i(2)}, thirds[] = {fn_i(1), fn_i(2), fn_i(2)}, fours[] = {fn_i(2), fn_i(4)};
    CN_CHECK(sp_agg("AVG", 1, halves, 2, "1.5") && sp_agg("AVG", 1, thirds, 3, "1.666666666666666666666667"));
    CN_CHECK(sp_agg("AVG", 1, fours, 2, "3") && sp_agg("AVG", 1, ints, 0, "0"));
    val_ref mixed_avg[] = {fn_i(1), fn_f(2.0)}, mixed_out;
    val_ref texty[] = {fn_i(1), fn_s("a")};
    CN_CHECK(sp_agg_out("AVG", 1, mixed_avg, 2, &mixed_out) && mixed_out.tag == FMT_TAG_FLOAT && mixed_out.u.f == 1.5);
    CN_CHECK(sp_agg("AVG", 1, texty, 2, "error"));
    /* two partial states merge: the integers of one join the decimal total of the other */
    const struct exec_agg_vtab *sum = fn_find(5, "SUM", 1)->impl;
    val_ref left[] = {fn_i(1), sp_dec("0.5")}, right[] = {fn_i(2)}, merged;
    sum->init(&fixture.ctx, sp_state);
    sum->init(&fixture.ctx, sp_other);
    CN_CHECK(sum->step(&fixture.ctx, sp_state, &left[0], 1) == CN_OK);
    CN_CHECK(sum->step(&fixture.ctx, sp_state, &left[1], 1) == CN_OK);
    CN_CHECK(sum->step(&fixture.ctx, sp_other, &right[0], 1) == CN_OK);
    CN_CHECK(sum->merge(&fixture.ctx, sp_state, sp_other) == CN_OK);
    CN_CHECK(sum->finalize(&fixture.ctx, sp_state, &merged) == CN_OK && fn_is(&merged, "3.5"));
    val_ref order[] = {fn_i(3), sp_dec("2.5"), fn_f(2.75)};
    CN_CHECK(sp_agg("MIN", 1, order, 3, "2.5") && sp_agg("MAX", 1, order, 3, "3"));
    val_ref lone[] = {unbound};
    CN_CHECK(sp_agg("MIN", 1, order, 0, "error") && sp_agg("MAX", 1, lone, 1, "error"));
    val_ref across[] = {fn_s("b"), fn_i(1)};
    CN_CHECK(sp_agg("MIN", 1, across, 2, "1") && sp_agg("MAX", 1, across, 2, "'b'"));
    /* the minimum is a 3,000-byte string: the state keeps it as a temp large value */
    val_ref big, letters[2];
    CN_CHECK(fn_long_string("a", 3000, &big) == CN_OK);
    letters[0] = big;
    letters[1] = fn_s("b");
    CN_CHECK(sp_agg("MIN", 1, letters, 2, "<3000 bytes>") && sp_agg("MAX", 1, letters, 2, "'b'"));
    fn_drop(&big);
    CN_CHECK(exec_test_close(&fixture));
}

CN_TEST(u_fn_sparql_typed_aggregates)
{
    CN_CHECK(fn_run(typed_aggregates_body));
}

#define XSD "http://www.w3.org/2001/XMLSchema#"

static void casts_body(void *, uint32_t, int *failed)
{
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    val_ref values[] = {fn_i(3), fn_f(2.5), sp_dec("1.50"), fn_s("x"), sp_lang("a", "en"), sp_iri("http://a")};
    CN_CHECK(sp_gives("DATATYPE", &values[0], 1, "<" XSD "integer>") &&
             sp_gives("DATATYPE", &values[1], 1, "<" XSD "double>"));
    CN_CHECK(sp_gives("DATATYPE", &values[2], 1, "<" XSD "decimal>") &&
             sp_gives("DATATYPE", &values[3], 1, "<" XSD "string>"));
    CN_CHECK(sp_gives("DATATYPE", &values[4], 1, "<http://www.w3.org/1999/02/22-rdf-syntax-ns#langString>"));
    CN_CHECK(sp_gives("DATATYPE", &values[5], 1, "error"));
    val_ref texts[] = {fn_s("-012"),     fn_s("1.5"),  fn_s("1e3"), fn_s("INF"),
                       fn_s("Infinity"), fn_s("true"), fn_s("0"),   fn_s("2011-01-10T14:45:13-05:00"),
                       fn_s("abc")};
    CN_CHECK(sp_gives(XSD "integer", &texts[0], 1, "-12") && sp_gives(XSD "integer", &texts[1], 1, "error"));
    CN_CHECK(sp_gives(XSD "integer", (val_ref[]){fn_s(" \t1\r\n")}, 1, "1"));
    CN_CHECK(sp_gives(XSD "integer", (val_ref[]){fn_s("1 2")}, 1, "error"));
    CN_CHECK(sp_gives(XSD "boolean", (val_ref[]){fn_s(" true ")}, 1, "true"));
    CN_CHECK(sp_gives(XSD "integer", &values[1], 1, "2") && sp_gives(XSD "integer", &values[2], 1, "1"));
    CN_CHECK(sp_gives(XSD "decimal", &texts[1], 1, "1.5") && sp_gives(XSD "decimal", &texts[2], 1, "error"));
    CN_CHECK(sp_gives(XSD "decimal", &values[0], 1, "3") && sp_gives(XSD "decimal", &values[1], 1, "2.5"));
    CN_CHECK(sp_gives(XSD "double", &texts[2], 1, "1000.0") && sp_gives(XSD "double", &texts[3], 1, "Infinity"));
    CN_CHECK(sp_gives(XSD "double", &texts[4], 1, "error") && sp_gives(XSD "double", &values[2], 1, "1.5"));
    CN_CHECK(sp_gives(XSD "boolean", &texts[5], 1, "true") && sp_gives(XSD "boolean", &texts[6], 1, "false"));
    CN_CHECK(sp_gives(XSD "boolean", &values[1], 1, "true") && sp_gives(XSD "boolean", &texts[8], 1, "error"));
    CN_CHECK(sp_gives(XSD "string", &values[5], 1, "'http://a'") && sp_gives(XSD "string", &values[1], 1, "'2.5E0'"));
    CN_CHECK(sp_gives(XSD "dateTime", &texts[7], 1, "2011-01-10T14:45:13-05:00"));
    CN_CHECK(sp_gives(XSD "dateTime", &texts[8], 1, "error") && sp_gives(XSD "integer", &values[4], 1, "error"));
    val_ref dates[] = {fn_s("2011-01-10"), fn_s("2011-02-30"), fn_s("2011-01-10T14:45:13"), fn_i(3)}, day, big;
    CN_CHECK(sp_gives(XSD "date", &dates[0], 1, "2011-01-10") && sp_gives(XSD "date", &dates[1], 1, "error"));
    CN_CHECK(sp_gives(XSD "date", &dates[2], 1, "error") && sp_gives(XSD "date", &dates[3], 1, "error"));
    CN_CHECK(fn_call_in(5, XSD "date", &dates[0], 1, &day) == CN_OK);
    CN_CHECK(sp_gives(XSD "date", &day, 1, "2011-01-10") && sp_gives("DATATYPE", &day, 1, "<" XSD "date>"));
    val_ref local_text = fn_s("2011-01-10T14:45:13"), local_moment;
    CN_CHECK(fn_call_in(5, XSD "dateTime", &local_text, 1, &local_moment) == CN_OK);
    CN_CHECK(sp_gives(XSD "date", &local_moment, 1, "2011-01-10"));
    CN_CHECK(fn_long_string("1", 3000, &big) == CN_OK && sp_gives(XSD "date", &big, 1, "error"));
    fn_drop(&big);
    CN_CHECK(exec_test_close(&fixture));
}

CN_TEST(u_fn_sparql_casts)
{
    CN_CHECK(fn_run(casts_body));
}

/* RFC 3986 5.4's normal and abnormal examples against its base. */
static void iri_body(void *, uint32_t, int *failed)
{
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    static const char *const cases[][2] = {
        {"g", "http://a/b/c/g"},
        {"./g", "http://a/b/c/g"},
        {"g/", "http://a/b/c/g/"},
        {"/g", "http://a/g"},
        {"//g", "http://g"},
        {"?y", "http://a/b/c/d;p?y"},
        {"#s", "http://a/b/c/d;p?q#s"},
        {"g;x?y#s", "http://a/b/c/g;x?y#s"},
        {"", "http://a/b/c/d;p?q"},
        {".", "http://a/b/c/"},
        {"../g", "http://a/b/g"},
        {"../..", "http://a/"},
        {"../../../g", "http://a/g"},
        {"/./g", "http://a/g"},
        {"g/../h", "http://a/b/c/h"},
        {"g:h", "g:h"},
        {"./g/.", "http://a/b/c/g/"},
    };
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        val_ref args[2] = {fn_s(cases[i][0]), sp_iri("http://a/b/c/d;p?q")};
        char want[64];
        (void)snprintf(want, sizeof want, "<%s>", cases[i][1]);
        CN_CHECK(sp_gives("IRI", args, 2, want));
    }
    CN_CHECK(exec_test_close(&fixture));
}

CN_TEST(u_fn_sparql_iri)
{
    CN_CHECK(fn_run(iri_body));
}
