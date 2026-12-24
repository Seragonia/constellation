/* u_fn_graphql: cursors round-trip through graphql_after in ascending and descending order, with nulls and with keys
 * past an inline value. Text that no cursor call writes is refused. GraphQL's id and string filters are the openCypher
 * ones. */
#include "fn_test.h"

static cn_status cursor(const val_ref *keys, uint32_t n, val_ref *out)
{
    return fn_call_in(6, "graphql_cursor", keys, n, out);
}

/* graphql_after over (cursor, key, descending, ...), rendered as true or false. */
static bool after_is(const val_ref *args, uint32_t n, const char *want)
{
    val_ref out;
    cn_status status = fn_call_in(6, "graphql_after", args, n, &out);
    if (status == CN_OK) return fn_is(&out, want);
    printf("  graphql_after: status %u %s\n", status, fixture.base.error.message);
    return false;
}

static cn_status after_status(const val_ref *args, uint32_t n)
{
    val_ref out;
    return fn_call_in(6, "graphql_after", args, n, &out);
}

static void graphql_body(void *, uint32_t, int *failed)
{
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    const val_ref yes = {.tag = FMT_TAG_TRUE}, nay = {.tag = FMT_TAG_FALSE}, null = {.tag = FMT_TAG_NULL};
    val_ref keys[2] = {fn_s("b"), fn_i(5)}, text;
    CN_CHECK(cursor(keys, 2, &text) == CN_OK && fn_tag(&text) == FMT_TAG_STRING);
    val_ref args[5] = {text, fn_s("b"), nay, fn_i(5), nay};
    CN_CHECK(after_is(args, 5, "false"));
    args[3] = fn_i(6);
    CN_CHECK(after_is(args, 5, "true"));
    args[1] = fn_s("a");
    args[3] = fn_i(9);
    CN_CHECK(after_is(args, 5, "false"));
    args[2] = yes;
    CN_CHECK(after_is(args, 5, "true"));
    /* a null key sorts where the Sort operator puts it, and is equal to itself */
    keys[0] = null;
    CN_CHECK(cursor(keys, 2, &text) == CN_OK);
    val_ref nulls[5] = {text, null, nay, fn_i(5), nay};
    CN_CHECK(after_is(nulls, 5, "false"));
    nulls[3] = fn_i(6);
    CN_CHECK(after_is(nulls, 5, "true"));
    /* refusals: a cursor for other keys, broken base64, and bytes that are not a list */
    CN_CHECK(after_status(nulls, 3) == CN_ERR_ARGUMENT);
    nulls[0] = fn_s("abc");
    CN_CHECK(after_status(nulls, 5) == CN_ERR_ARGUMENT);
    nulls[0] = fn_s("AAAA");
    CN_CHECK(after_status(nulls, 5) == CN_ERR_ARGUMENT);
    nulls[0] = fn_s("AgEH");
    CN_CHECK(after_status(nulls, 5) == CN_ERR_ARGUMENT);
    nulls[0] = null;
    CN_CHECK(after_is(nulls, 5, "true"));
    /* a 3,000-byte key: the list and its cursor text are temp large values */
    val_ref big, big_text;
    CN_CHECK(fn_long_string("key", 3000, &big) == CN_OK);
    val_ref big_keys[2] = {big, fn_i(1)};
    CN_CHECK(cursor(big_keys, 2, &big_text) == CN_OK && big_text.tag == FMT_TAG_LOB_REF);
    val_ref big_args[5] = {big_text, big, nay, fn_i(1), nay};
    CN_CHECK(after_is(big_args, 5, "false"));
    big_args[3] = fn_i(2);
    CN_CHECK(after_is(big_args, 5, "true"));
    fn_drop(&big_text);
    fn_drop(&big);
    /* keys past the sorter's 32,000-byte window that differ only after it, in both directions */
    val_ref long_key, longer;
    CN_CHECK(fn_long_string("z", 40000, &long_key) == CN_OK && fn_long_string("z", 40001, &longer) == CN_OK);
    val_ref long_keys[2] = {long_key, fn_i(1)};
    CN_CHECK(cursor(long_keys, 2, &big_text) == CN_OK);
    val_ref long_args[5] = {big_text, longer, nay, fn_i(0), nay};
    CN_CHECK(after_is(long_args, 5, "true"));
    long_args[2] = yes;
    CN_CHECK(after_is(long_args, 5, "false"));
    long_args[1] = long_key;
    CN_CHECK(after_is(long_args, 5, "false"));
    long_args[3] = fn_i(2);
    long_args[4] = yes;
    CN_CHECK(after_is(long_args, 5, "false"));
    long_args[4] = nay;
    CN_CHECK(after_is(long_args, 5, "true"));
    fn_drop(&big_text);
    fn_drop(&longer);
    fn_drop(&long_key);
    CN_CHECK(exec_lobs_live(fixture.ctx.lobs) == 0);
    /* the filters that GraphQL lowers to are the openCypher functions under GraphQL's names */
    CN_CHECK(fn_find(6, "id", 1) != nullptr && fn_find(6, "id", 1)->impl == fn_find(1, "id", 1)->impl);
    CN_CHECK(fn_find(6, "startsWith", 2)->impl == fn_find(1, "starts_with", 2)->impl);
    CN_CHECK(fn_find(6, "endsWith", 2)->impl == fn_find(1, "ends_with", 2)->impl);
    CN_CHECK(fn_find(6, "contains", 2)->impl == fn_find(1, "contains", 2)->impl);
    CN_CHECK(fn_find(1, "graphql_cursor", 1) == nullptr);
    CN_CHECK(exec_test_close(&fixture));
}

CN_TEST(u_fn_graphql)
{
    CN_CHECK(fn_run(graphql_body));
}
