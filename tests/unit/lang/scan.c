/* The scanner core: token forms, the window, identifier classes, the parenthesis scan-ahead, the SPARQL prepass and
 * GraphQL strings. */
#include "lang_test.h"

struct scan_case {
    struct lang_test *t;
    struct lang_scan_table table;
    struct lang_scanner *s;
};

static void scan_start(struct scan_case *tcase, struct lang_test *test, const struct base_src *src, uint32_t flags,
                       uint8_t ident_class)
{
    tcase->t = test;
    tcase->s = &test->scanner;
    tcase->table = lang_test_table(flags, ident_class);
    lang_scan_open(tcase->s, &test->base.ctx, &test->arena, src, &tcase->table);
}

/* Scans text and prints each token as kind:text, with the text resolved by lang_token_text. An error prints
 * !detail@pos. */
static void scan_print(struct lang_test *test, const char *text, uint32_t flags, uint8_t ident_class,
                       struct lang_test_text *out)
{
    cn_slice slice = {(const uint8_t *)text, strlen(text)};
    struct base_src src = base_src_slice(&slice);
    struct scan_case tcase;
    scan_start(&tcase, test, &src, flags, ident_class);
    out->len = 0;
    out->text[0] = 0;
    for (;;) {
        struct lang_token token;
        cn_status status = lang_scan_next(tcase.s, &token);
        char line[160];
        if (status != CN_OK) {
            snprintf(line, sizeof line, "%s!%u@%llu", out->len ? " " : "", test->base.error.detail,
                     (unsigned long long)test->base.error.position);
            lang_test_puts(out, line);
            break;
        }
        if (token.kind == LANG_TOK_END) break;
        uint8_t value[96];
        uint64_t len = 0;
        if (token.kind < LANG_TOK_PUNCT && token.kind != LANG_TOK_BLANK_LINE) {
            if (lang_token_text(tcase.s, &token, value, sizeof value - 1, &len) != CN_OK) len = 0;
        } else {
            uint32_t n = 0;
            (void)lang_scan_read(tcase.s, token.offset, value, (uint32_t)(token.len < 95 ? token.len : 95), &n);
            len = n;
        }
        snprintf(line, sizeof line, "%s%u%s:%.*s", out->len ? " " : "", token.kind,
                 token.paren == LANG_PAREN_PATTERN ? "p" : "", (int)len, (const char *)value);
        lang_test_puts(out, line);
    }
    lang_scan_close(tcase.s);
}

static bool scan_is(struct lang_test *test, const char *text, uint32_t flags, uint8_t ident_class, const char *want)
{
    struct lang_test_text *out = &test->out[0];
    scan_print(test, text, flags, ident_class, out);
    if (strcmp(out->text, want) == 0) return true;
    printf("  text:  %s\n  got:   %s\n  want:  %s\n", text, out->text, want);
    return false;
}

#define CY LANG_TEST_CYPHER_FLAGS

static void forms_body(void *arg, uint32_t, int *failed)
{
    struct lang_test *test = arg;
    // Names, keywords whose words are joined across space and comments, and a reserved keyword whose text is kept.
    CN_CHECK(scan_is(test, "match x is  /* c */ NOT\n null", CY, LANG_IDENT_XID,
                     "262:match 2:x 260:is  /* c */ NOT\n null"));
    CN_CHECK(scan_is(test, "is foo", CY, LANG_IDENT_XID, "2:is 2:foo"));
    CN_CHECK(scan_is(test, "a STARTS  WITH b ends with", CY, LANG_IDENT_XID, "2:a 266:STARTS  WITH 2:b 258:ends with"));
    // Numbers: ranges are not fractions, .5 is a float, radix prefixes, a leading zero, and a letter after digits.
    CN_CHECK(scan_is(test, "1..3 .5 1.5e-3 0x1F 0o17 0", CY, LANG_IDENT_XID,
                     "4:1 32:.. 4:3 5:.5 5:1.5e-3 4:0x1F 4:0o17 4:0"));
    CN_CHECK(scan_is(test, "012", CY, LANG_IDENT_XID, "!3@0"));
    CN_CHECK(scan_is(test, "01.5", CY, LANG_IDENT_XID, "5:01.5"));
    CN_CHECK(scan_is(test, "12abc", CY, LANG_IDENT_XID, "!3@0"));
    CN_CHECK(scan_is(test, "1e", CY, LANG_IDENT_XID, "!3@0"));
    // Strings and names: escapes resolved, a doubled backtick, and no doubled quote in Cypher strings.
    CN_CHECK(
        scan_is(test, "'a\\tb\\u00e9\\U01F600' `x``y`", CY, LANG_IDENT_XID, "6:a\tb\xc3\xa9\xf0\x9f\x98\x80 3:x`y"));
    CN_CHECK(scan_is(test, "'it''s'", CY, LANG_IDENT_XID, "6:it 6:s"));
    CN_CHECK(scan_is(test, "'it''s'", CY & ~(uint32_t)LANG_SCAN_NO_DOUBLED_QUOTE, LANG_IDENT_XID, "6:it's"));
    CN_CHECK(scan_is(test, "'\\q'", CY, LANG_IDENT_XID, "!2@1"));
    CN_CHECK(scan_is(test, "'\\uD800'", CY, LANG_IDENT_XID, "!4@1"));
    CN_CHECK(scan_is(test, "'\\uD83D\\uDE00'", CY, LANG_IDENT_XID, "6:\xf0\x9f\x98\x80"));
    CN_CHECK(scan_is(test, "'\\uDE00'", CY, LANG_IDENT_XID, "!4@1"));
    CN_CHECK(scan_is(test, "'\\uD83D\\u0041'", CY, LANG_IDENT_XID, "!4@1"));
    CN_CHECK(scan_is(test, "'abc", CY, LANG_IDENT_XID, "!2@0"));
    CN_CHECK(scan_is(test, "$p $`a b` $1", CY, LANG_IDENT_XID, "7:p 7:a b 7:1"));
    CN_CHECK(scan_is(test, "a // c\n/* x */b", CY, LANG_IDENT_XID, "2:a 2:b"));
    CN_CHECK(scan_is(test, "a /* x", CY, LANG_IDENT_XID, "2:a !2@2"));
    CN_CHECK(scan_is(test, "a # b", CY, LANG_IDENT_XID, "2:a !2@2"));
    CN_CHECK(scan_is(test,
                     "a\xc2\xa0"
                     "b\xe3\x80\x80"
                     "c",
                     CY, LANG_IDENT_XID, "2:a 2:b 2:c"));
    CN_CHECK(scan_is(test, "x\xff", CY, LANG_IDENT_XID, "!1@1"));
    // Gremlin: suffixes, C octal, underscores, Java escapes, and only plain white space and // comments.
    uint32_t gremlin = LANG_SCAN_NUMBER_SUFFIX | LANG_SCAN_NUMBER_OCTAL_0 | LANG_SCAN_NUMBER_HEX |
                       LANG_SCAN_NUMBER_UNDERSCORE | LANG_SCAN_ESCAPE_JAVA | LANG_SCAN_SPACE_PLAIN |
                       LANG_SCAN_COMMENT_SLASH | LANG_SCAN_QUOTE_SINGLE | LANG_SCAN_QUOTE_DOUBLE |
                       LANG_SCAN_NO_DOUBLED_QUOTE;
    CN_CHECK(scan_is(test, "1L 2.0d 3f 1d 5b 017 0_17 0x1_F 1_000", gremlin, LANG_IDENT_GREMLIN,
                     "4:1L 5:2.0d 5:3f 5:1d 4:5b 4:017 4:0_17 4:0x1_F 4:1_000"));
    CN_CHECK(scan_is(test, "018", gremlin, LANG_IDENT_GREMLIN, "!3@0"));
    CN_CHECK(scan_is(test, "1.0L", gremlin, LANG_IDENT_GREMLIN, "!3@0"));
    CN_CHECK(scan_is(test, "1__", gremlin, LANG_IDENT_GREMLIN, "!3@0"));
    CN_CHECK(scan_is(test, "'\\101\\7\\uuu0041\\\nz' $x", gremlin, LANG_IDENT_GREMLIN, "6:A\aAz 2:$x"));
    CN_CHECK(scan_is(test, "'\\U00000041'", gremlin, LANG_IDENT_GREMLIN, "!2@1"));
    CN_CHECK(scan_is(test, "a\xc2\xa0", gremlin, LANG_IDENT_GREMLIN, "2:a !2@1"));
    CN_CHECK(scan_is(test, "a /* b */", gremlin, LANG_IDENT_GREMLIN, "2:a 49:/ 48:* 2:b 48:* 49:/"));
    // Case-sensitive keywords, a blank line that ends a statement, and the dash, hash and colon forms.
    CN_CHECK(scan_is(test, "match MATCH", LANG_SCAN_QUOTE_SINGLE, LANG_IDENT_XID, "2:match 262:MATCH"));
    CN_CHECK(scan_is(test, "a\n \nb\n", LANG_SCAN_BLANK_LINE_END, LANG_IDENT_XID, "2:a 10:\n 2:b"));
    CN_CHECK(scan_is(test, "a -- x\nb # y\n:p", LANG_SCAN_COMMENT_DASH | LANG_SCAN_COMMENT_HASH | LANG_SCAN_PARAM_COLON,
                     LANG_IDENT_ASCII, "2:a 2:b 7:p"));
    CN_CHECK(scan_is(test, "caf\xc3\xa9", LANG_SCAN_QUOTE_SINGLE, LANG_IDENT_ASCII, "2:caf !2@3"));
    CN_CHECK(scan_is(test, "Ab", LANG_SCAN_NAMES_FOLD, LANG_IDENT_XID, "2:ab"));
}

CN_TEST(u_lang_scan_forms)
{
    static struct lang_test test;
    CN_CHECK(lang_test_start(&test) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, forms_body, &test));
    CN_CHECK(lang_test_stop(&test));
}

static void ident_body(void *arg, uint32_t, int *failed)
{
    struct lang_test *test = arg;
    // XID takes any XID name. SPARQL names take PN_CHARS, and variables have their own rule. GraphQL is ASCII only.
    CN_CHECK(scan_is(test, "\xce\xb1\xce\xb2 _x \xe2\x84\xae", CY, LANG_IDENT_XID,
                     "2:\xce\xb1\xce\xb2 2:_x 2:\xe2\x84\xae"));
    uint32_t sparql = LANG_SCAN_VAR_QUESTION | LANG_SCAN_IRI_MODE | LANG_SCAN_COMMENT_HASH | LANG_SCAN_QUOTE_DOUBLE;
    CN_CHECK(scan_is(test, "ex-a ?x1 $y <http://a/b> ?a<?b", sparql, LANG_IDENT_SPARQL_PN,
                     "2:ex-a 8:x1 8:y 9:http://a/b 8:a 53:< 8:b"));
    CN_CHECK(scan_is(test, "\xc3\x97", sparql, LANG_IDENT_SPARQL_PN, "!2@0"));
    CN_CHECK(scan_is(test, "\xce\xb1", LANG_SCAN_QUOTE_DOUBLE, LANG_IDENT_ASCII, "!2@0"));
    CN_CHECK(scan_is(test, "$a b$ \xce\xb1", 0, LANG_IDENT_GREMLIN, "2:$a 2:b$ 2:\xce\xb1"));
}

CN_TEST(u_lang_ident_classes)
{
    static struct lang_test test;
    CN_CHECK(lang_test_start(&test) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, ident_body, &test));
    CN_CHECK(lang_test_stop(&test));
}

/* A text of filler spaces, then one token whose bytes straddle the 4 KiB window at every split point. */
struct split_text {
    const char *token;
    uint64_t pad;
};

static uint8_t split_gen(uint64_t off, uint64_t arg)
{
    const struct split_text *split = (const struct split_text *)(uintptr_t)arg;
    return off < split->pad ? ' ' : (uint8_t)split->token[off - split->pad];
}

static void split_body(void *arg, uint32_t, int *failed)
{
    struct lang_test *test = arg;
    static const char *const tokens[] = {"'\\u00e9\xf0\x9f\x98\x80\\U01F600x'", "`a\xe2\x82\xac``b`",
                                         "\xf0\x9f\x98\x80", "IS   NOT NULL", "0x7FFF_FFFF"};
    static const uint16_t kinds[] = {LANG_TOK_STRING, LANG_TOK_QUOTED_NAME, 0, K_IS_NOT_NULL, LANG_TOK_INTEGER};
    for (uint32_t k = 0; k < sizeof tokens / sizeof tokens[0]; k++) {
        uint64_t n = strlen(tokens[k]);
        for (uint64_t cut = 0; cut <= n; cut++) {
            struct split_text split = {tokens[k], LANG_WINDOW_BYTES - cut};
            struct lang_test_gen gen = {split_gen, (uint64_t)(uintptr_t)&split};
            struct base_src src = lang_test_gen_src(&gen, split.pad + n);
            struct scan_case tcase;
            uint32_t flags = CY | LANG_SCAN_NUMBER_UNDERSCORE;
            scan_start(&tcase, test, &src, flags, LANG_IDENT_XID);
            struct lang_token token;
            cn_status status = lang_scan_next(tcase.s, &token);
            if (kinds[k] == 0) {
                // A 4-byte character that does not start an identifier is an error at its first byte, wherever the cut
                // is.
                CN_CHECK(status == CN_ERR_SYNTAX && test->base.error.position == split.pad);
            } else {
                CN_CHECK(status == CN_OK && token.kind == kinds[k] && token.offset == split.pad && token.len == n);
                CN_CHECK(lang_scan_next(tcase.s, &token) == CN_OK && token.kind == LANG_TOK_END);
            }
            lang_scan_close(tcase.s);
        }
    }
    // Invalid UTF-8 is reported at its exact offset, also past the first window.
    struct split_text bad = {"\xe2\x82", LANG_WINDOW_BYTES * 3 + 1};
    struct lang_test_gen gen = {split_gen, (uint64_t)(uintptr_t)&bad};
    struct base_src src = lang_test_gen_src(&gen, bad.pad + 2);
    struct scan_case tcase;
    scan_start(&tcase, test, &src, CY, LANG_IDENT_XID);
    struct lang_token token;
    CN_CHECK(lang_scan_next(tcase.s, &token) == CN_ERR_SYNTAX && test->base.error.detail == LANG_DETAIL_INVALID_UTF8 &&
             test->base.error.position == bad.pad);
    lang_scan_close(tcase.s);
}

CN_TEST(u_lang_source_window_split)
{
    static struct lang_test test;
    CN_CHECK(lang_test_start(&test) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, split_body, &test));
    CN_CHECK(lang_test_stop(&test));
}

static void paren_body(void *arg, uint32_t, int *failed)
{
    struct lang_test *test = arg;
    // An edge or a juxtaposed path group continues a pattern.
    CN_CHECK(scan_is(test, "(a)((b))", CY, LANG_IDENT_XID, "37p:( 2:a 38:) 37:( 37:( 2:b 38:) 38:)"));
    CN_CHECK(
        scan_is(test, "(a)-[r]->(b)", CY, LANG_IDENT_XID, "37p:( 2:a 38:) 47:- 39:[ 2:r 40:] 47:- 54:> 37:( 2:b 38:)"));
    CN_CHECK(scan_is(test, "((a)<--(b)) - (1)", CY, LANG_IDENT_XID,
                     "37:( 37p:( 2:a 38:) 53:< 47:- 47:- 37:( 2:b 38:) 38:) 47:- 37:( 4:1 38:)"));
    // A content no node pattern holds keeps a comparison or a subtraction with a negative number an expression.
    CN_CHECK(scan_is(test, "(n.x) < -3", CY, LANG_IDENT_XID, "37:( 2:n 44:. 2:x 38:) 53:< 47:- 4:3"));
    CN_CHECK(scan_is(test, "(1) - -3", CY, LANG_IDENT_XID, "37:( 4:1 38:) 47:- 47:- 4:3"));
    CN_CHECK(scan_is(test, "(n + 1) <-3", CY, LANG_IDENT_XID, "37:( 2:n 46:+ 4:1 38:) 53:< 47:- 4:3"));
    CN_CHECK(
        scan_is(test, "(n:A) <-- (m)", CY, LANG_IDENT_XID, "37p:( 2:n 45:: 2:A 38:) 53:< 47:- 47:- 37:( 2:m 38:)"));
}

/* ((((…1…)))) of depth d, then ")-->()" to make the outermost a pattern. Every '(' is decided once. */
static uint8_t nest_gen(uint64_t off, uint64_t depth)
{
    if (off < depth) return '(';
    if (off == depth) return '1';
    return ')';
}

static void ambiguity_body(void *arg, uint32_t, int *failed)
{
    struct lang_test *test = arg;
    paren_body(arg, 0, failed);
    uint64_t depth = 100000;
    struct lang_test_gen gen = {nest_gen, depth};
    struct base_src src = lang_test_gen_src(&gen, 2 * depth + 1);
    struct scan_case tcase;
    scan_start(&tcase, test, &src, CY, LANG_IDENT_XID);
    uint64_t tokens = 0;
    for (;;) {
        struct lang_token token;
        CN_CHECK(lang_scan_next(tcase.s, &token) == CN_OK);
        if (token.kind == LANG_TOK_END) break;
        tokens++;
    }
    CN_CHECK(tokens == 2 * depth + 1);
    // One scan-ahead decided every parenthesis.
    CN_CHECK(tcase.s->paren_decided == depth && tcase.s->paren_next == depth);
    lang_scan_close(tcase.s);
}

CN_TEST(u_lang_ambiguity_linear)
{
    static struct lang_test test;
    CN_CHECK(lang_test_start(&test) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, ambiguity_body, &test));
    CN_CHECK(lang_test_stop(&test));
}

static void prepass_body(void *arg, uint32_t, int *failed)
{
    struct lang_test *test = arg;
    uint32_t sparql = LANG_SCAN_ESCAPE_PREPASS | LANG_SCAN_VAR_QUESTION | LANG_SCAN_IRI_MODE | LANG_SCAN_COMMENT_HASH |
                      LANG_SCAN_QUOTE_DOUBLE | LANG_SCAN_QUOTE_SINGLE | LANG_SCAN_QUOTE_TRIPLE;
    // Escapes outside strings and IRIs become their characters. Inside them, the string and IRI rules apply.
    CN_CHECK(scan_is(test, "?\\u0061b \\u0028 \"\\u0022\" <ex:\\u00e9>", sparql, LANG_IDENT_SPARQL_PN,
                     "8:ab 37:( 6:\" 9:ex:\xc3\xa9"));
    CN_CHECK(scan_is(test, "# \\u0028\n'''a\\u0027''' x", sparql, LANG_IDENT_SPARQL_PN, "6:a' 2:x"));
    // An error after a replaced escape reports its offset in the original text.
    CN_CHECK(scan_is(test, "\\U00000061 \\u0062 \xff", sparql, LANG_IDENT_SPARQL_PN, "2:a 2:b !1@18"));
    CN_CHECK(scan_is(test, "\\u00", sparql, LANG_IDENT_SPARQL_PN, "!2@0"));
}

CN_TEST(u_lang_escape_prepass)
{
    static struct lang_test test;
    CN_CHECK(lang_test_start(&test) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, prepass_body, &test));
    CN_CHECK(lang_test_stop(&test));
}

static void graphql_body(void *arg, uint32_t, int *failed)
{
    struct lang_test *test = arg;
    uint32_t graphql = LANG_SCAN_ESCAPE_GRAPHQL | LANG_SCAN_QUOTE_DOUBLE | LANG_SCAN_QUOTE_TRIPLE |
                       LANG_SCAN_COMMENT_HASH | LANG_SCAN_NO_DOUBLED_QUOTE;
    CN_CHECK(scan_is(test, "\"a\\/b\\u{1F600}\\uD83D\\uDE00\\u00e9\"", graphql, LANG_IDENT_ASCII,
                     "6:a/b\xf0\x9f\x98\x80\xf0\x9f\x98\x80\xc3\xa9"));
    CN_CHECK(scan_is(test, "\"\\uD83D\"", graphql, LANG_IDENT_ASCII, "!4@1"));
    CN_CHECK(scan_is(test, "\"\\u{110000}\"", graphql, LANG_IDENT_ASCII, "!4@1"));
    CN_CHECK(scan_is(test, "\"\\U00000041\"", graphql, LANG_IDENT_ASCII, "!2@1"));
    CN_CHECK(scan_is(test, "\"\\'\"", graphql, LANG_IDENT_ASCII, "!2@1"));
    // Numbers: an integer part without a leading zero, and nothing after it that reads on as a number.
    uint32_t numbers = graphql | LANG_SCAN_NUMBER_GRAPHQL;
    CN_CHECK(scan_is(test, "0 10 0.5 1.5e3", numbers, LANG_IDENT_ASCII, "4:0 4:10 5:0.5 5:1.5e3"));
    // A number never starts at '.', so this gives the '.' of the table and 5. GraphQL has no '.' token, so its parser
    // refuses it.
    CN_CHECK(scan_is(test, ".5", numbers, LANG_IDENT_ASCII, "44:. 4:5"));
    CN_CHECK(scan_is(test, "01", numbers, LANG_IDENT_ASCII, "!3@0"));
    CN_CHECK(scan_is(test, "01.5", numbers, LANG_IDENT_ASCII, "!3@0"));
    CN_CHECK(scan_is(test, "1.", numbers, LANG_IDENT_ASCII, "!3@0"));
    CN_CHECK(scan_is(test, "1.5.", numbers, LANG_IDENT_ASCII, "!3@0"));
    // Block strings: the common indent is removed, blank first and last lines are dropped, \""" is kept as """, and
    // there is no other escape.
    CN_CHECK(scan_is(test, "\"\"\"\n    Hello,\n      World!\n\n    Yours,\n      \\\"\"\" \\n\n  \"\"\"", graphql,
                     LANG_IDENT_ASCII, "6:Hello,\n  World!\n\nYours,\n  \"\"\" \\n"));
    CN_CHECK(scan_is(test, "\"\"\"  one line  \"\"\"", graphql, LANG_IDENT_ASCII, "6:  one line  "));
    CN_CHECK(scan_is(test, "\"\"\"\n  \n\"\"\"", graphql, LANG_IDENT_ASCII, "6:"));
    // White space is tab, space, LF, CR and comma. A form feed is not white space. A BOM is skipped only at the start.
    uint32_t space = graphql | LANG_SCAN_SPACE_GRAPHQL | LANG_SCAN_BOM;
    CN_CHECK(scan_is(test,
                     "\xef\xbb\xbf"
                     "a,\tb ,,\r\nc",
                     space, LANG_IDENT_ASCII, "2:a 2:b 2:c"));
    CN_CHECK(scan_is(test, "a\fb", space, LANG_IDENT_ASCII, "2:a !2@1"));
    CN_CHECK(scan_is(test, "a \xef\xbb\xbf", space, LANG_IDENT_ASCII, "2:a !2@2"));
    CN_CHECK(scan_is(test,
                     "\xef\xbb\xbf"
                     "a",
                     graphql, LANG_IDENT_ASCII, "!2@0"));
}

CN_TEST(u_lang_graphql_strings)
{
    static struct lang_test test;
    CN_CHECK(lang_test_start(&test) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, graphql_body, &test));
    CN_CHECK(lang_test_stop(&test));
}

/* Reads the content of the first token in pieces of size piece and compares it with the whole. */
static bool pieces_match(struct lang_test *test, const char *text, uint32_t flags, uint32_t piece)
{
    cn_slice slice = {(const uint8_t *)text, strlen(text)};
    struct base_src src = base_src_slice(&slice);
    struct scan_case tcase;
    scan_start(&tcase, test, &src, flags, LANG_IDENT_ASCII);
    struct lang_token token;
    uint64_t whole = 0;
    bool ok = lang_scan_next(tcase.s, &token) == CN_OK &&
              lang_token_text(tcase.s, &token, (uint8_t *)test->out[0].text, sizeof test->out[0].text, &whole) == CN_OK;
    uint64_t off = 0;
    for (uint32_t got = 1; ok && got != 0; off += got) {
        ok = lang_token_text_at(tcase.s, &token, off, (uint8_t *)test->out[1].text + off, piece, &got) == CN_OK;
        if (off + got > whole) ok = false;
    }
    ok = ok && off == whole && memcmp(test->out[0].text, test->out[1].text, whole) == 0;
    // Out of order: last byte, then first.
    uint8_t byte = 0;
    uint32_t n = 0;
    if (ok && whole > 0) {
        ok = lang_token_text_at(tcase.s, &token, whole - 1, &byte, 1, &n) == CN_OK && n == 1 &&
             byte == (uint8_t)test->out[0].text[whole - 1];
        ok = ok && lang_token_text_at(tcase.s, &token, 0, &byte, 1, &n) == CN_OK && n == 1 &&
             byte == (uint8_t)test->out[0].text[0];
    }
    lang_scan_close(tcase.s);
    if (!ok) printf("  pieces of %u: %s\n", piece, text);
    return ok;
}

/* A string of count copies of "éx" between single quotes. */
static uint8_t escaped_gen(uint64_t off, uint64_t count)
{
    if (off == 0 || off == 7 * count + 1) return '\'';
    return (uint8_t)"\\u00e9x"[(off - 1) % 7];
}

static void pieces_body(void *arg, uint32_t, int *failed)
{
    struct lang_test *test = arg;
    uint32_t graphql = LANG_SCAN_ESCAPE_GRAPHQL | LANG_SCAN_QUOTE_DOUBLE | LANG_SCAN_QUOTE_TRIPLE |
                       LANG_SCAN_COMMENT_HASH | LANG_SCAN_NO_DOUBLED_QUOTE;
    for (uint32_t piece = 1; piece <= 5; piece++) {
        CN_CHECK(pieces_match(test, "'a\\tb\\u00e9\\U01F600c'", CY, piece));
        CN_CHECK(pieces_match(test, "`x``y\xe2\x82\xac`", CY, piece));
        CN_CHECK(pieces_match(test, "\"\"\"\n    Hello,\n      World!\n\n    \\\"\"\" end\n  \"\"\"", graphql, piece));
        CN_CHECK(pieces_match(test, "\"a\\u{1F600}\\/b\"", graphql, piece));
    }
    // 100,000 escapes read in pieces that break up the characters they decode into.
    uint64_t count = 100000;
    struct lang_test_gen gen = {escaped_gen, count};
    struct base_src src = lang_test_gen_src(&gen, 7 * count + 2);
    struct scan_case tcase;
    scan_start(&tcase, test, &src, CY, LANG_IDENT_XID);
    struct lang_token token;
    CN_CHECK(lang_scan_next(tcase.s, &token) == CN_OK && token.kind == LANG_TOK_STRING);
    uint8_t *buf = (uint8_t *)test->out[0].text;
    uint64_t off = 0, wrong = 0;
    for (uint32_t got = 1; got != 0; off += got) {
        CN_CHECK(lang_token_text_at(tcase.s, &token, off, buf, 1021, &got) == CN_OK);
        for (uint32_t i = 0; i < got; i++)
            if (buf[i] != (uint8_t)"\xc3\xa9x"[(off + i) % 3]) wrong++;
    }
    CN_CHECK(off == 3 * count && wrong == 0);
    lang_scan_close(tcase.s);
}

CN_TEST(u_lang_token_text_pieces)
{
    static struct lang_test test;
    CN_CHECK(lang_test_start(&test) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, pieces_body, &test));
    CN_CHECK(lang_test_stop(&test));
}
