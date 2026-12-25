#include "cn_test.h"
#include "exec_test.h"
#include "refused.h"

#include <math.h>

enum : uint32_t { MANY = 5000, LARGE = 100000, TEXT = 1u << 17, ROW_BYTES = 1u << 18 };

static struct exec_test fixture;
static const uint32_t any1[] = {PLAN_TYPE_ANY_TAGS};
static const uint32_t any4[] = {PLAN_TYPE_ANY_TAGS, PLAN_TYPE_ANY_TAGS, PLAN_TYPE_ANY_TAGS, PLAN_TYPE_ANY_TAGS};
static const uint32_t any2[] = {PLAN_TYPE_ANY_TAGS, PLAN_TYPE_ANY_TAGS};
static const uint32_t str1[] = {1u << FMT_TAG_STRING};
static char want[TEXT];

static plan_ref name_of(const char *text)
{
    struct plan_name name = {.len = strlen(text), .kind = 0, .is_lob = 0};
    name.bytes = exec_test_object(&fixture, text, (uint32_t)name.len);
    return exec_test_object(&fixture, &name, sizeof name);
}

static plan_ref key_of(uint32_t n, const uint32_t *cols)
{
    plan_ref items[2] = {0, 0};
    for (uint32_t i = 0; i < n && i < 2; i++) items[i] = cols[i];
    return exec_test_list(&fixture, n, items);
}

static plan_ref field(const char *name, plan_ref value, uint32_t flags, plan_ref children, plan_ref item_key,
                      plan_ref condition)
{
    struct plan_tree_field f = {.name = name_of(name),
                                .value = value,
                                .children = children,
                                .flags = flags,
                                .condition = condition,
                                .item_key = item_key};
    return exec_test_object(&fixture, &f, sizeof f);
}

static plan_ref tree(plan_ref input, uint32_t n, const plan_ref *fields)
{
    struct plan_construct_tree params = {.fields = exec_test_list(&fixture, n, fields)};
    return exec_test_node(&fixture, PLAN_OP_CONSTRUCT_TREE, input, &params, sizeof params, 1, str1);
}

static plan_ref unbound_value(void)
{
    struct plan_expr e = {.kind = PLAN_EXPR_CASE, .op = PLAN_CASE_SEARCHED, .flags = PLAN_CASE_UNBOUND_ON_MISS};
    plan_ref test = exec_test_const(&fixture, &(val_ref){.tag = FMT_TAG_FALSE});
    plan_ref value = exec_test_int(&fixture, 1);
    if (plan_list_append(&fixture.arena, &e.children, test) != CN_OK) return 0;
    if (plan_list_append(&fixture.arena, &e.children, value) != CN_OK) return 0;
    e.child_count = 2;
    return exec_test_object(&fixture, &e, sizeof e);
}

static bool cell_is(const val_ref *cell, const char *text, size_t len)
{
    if (cell->tag == FMT_TAG_STRING) return cell->u.s.len == len && memcmp(cell->u.s.ptr, text, len) == 0;
    if (cell->tag != FMT_TAG_LOB_REF) return false;
    /* The body of a large text is its length, as a LEB128, then the bytes. */
    const lob_loc *loc = (const lob_loc *)(const void *)cell->u.raw;
    uint8_t chunk[512], head[10];
    uint32_t got = 0, n = 0;
    size_t at = 0;
    if (lob_read(fixture.ctx.run.pool, nullptr, loc, 0, head, sizeof head, &got) != CN_OK) return false;
    base_cursor cur = {head, head + got};
    uint64_t total = 0;
    if (!base_rd_leb128(&cur, &total) || total != len) return false;
    uint64_t skip = (uint64_t)(cur.p - head);
    for (uint64_t off = 0; off < len;) {
        if (lob_read(fixture.ctx.run.pool, nullptr, loc, skip + off, chunk, sizeof chunk, &n) != CN_OK || n == 0)
            return false;
        if (memcmp(chunk, text + at, n) != 0) return false;
        at += n;
        off += n;
    }
    return at == len;
}

static cn_status run(plan_ref root, uint32_t grant, const char *text, bool *matched)
{
    struct exec_stmt stmt;
    uint8_t buf[FMT_INLINE_VALUE_MAX];
    size_t len = strlen(text);
    *matched = false;
    if (len > 0 && text[len - 1] == ';') len--;
    cn_status status = exec_stmt_open(&stmt, &fixture.ctx, root, grant);
    while (status == CN_OK || status == CN_PENDING || status == CN_WAIT) {
        status = exec_stmt_turn(&stmt);
        if (status != CN_PENDING) continue;
        mem_slab slab;
        status = exec_result_take(&stmt, &slab);
        if (status != CN_OK) break;
        struct exec_batch *batch = slab.ptr;
        val_ref cell = {0};
        if (exec_cell_read(&fixture.ctx, batch, 0, exec_live_row(batch, 0), buf, &cell) == CN_OK) {
            *matched = cell_is(&cell, text, len);
        }
        exec_batch_unref(fixture.ctx.lobs, batch);
        mem_slab_put(fixture.ctx.run.runtime, fixture.ctx.run.account, slab);
    }
    exec_stmt_close(&stmt);
    return status == CN_EOF ? CN_OK : status;
}

static bool runs(plan_ref root, uint32_t grant, const char *text)
{
    bool matched = false;
    return run(root, grant, text, &matched) == CN_OK && matched;
}

static void flat_and_order(int *failed)
{
    plan_ref cells[6] = {exec_test_int(&fixture, 1), exec_test_str(&fixture, "Ann"), exec_test_int(&fixture, 30),
                         exec_test_int(&fixture, 2), exec_test_str(&fixture, "Bob"), exec_test_int(&fixture, 25)};
    plan_ref in = exec_test_values(&fixture, 2, 3, cells, any4);
    plan_ref fields[1];
    plan_ref rows[2] = {0, 0};
    rows[0] = field("name", exec_test_col(&fixture, 1), 0, 0, 0, 0);
    rows[1] = field("age", exec_test_col(&fixture, 2), 0, 0, 0, 0);
    plan_ref children = exec_test_list(&fixture, 2, rows);
    fields[0] = field("p", exec_test_col(&fixture, 0), PLAN_TREE_FIELD_LIST, children, key_of(1, (uint32_t[]){0}), 0);
    plan_ref root = tree(in, 1, fields);
    CN_CHECK(root != 0);
    if (!*failed) {
        CN_CHECK(runs(root, 40, "{\"data\":{\"p\":[{\"name\":\"Ann\",\"age\":30},{\"name\":\"Bob\",\"age\":25}]}};"));
        CN_CHECK(runs(root, 16, "{\"data\":{\"p\":[{\"name\":\"Ann\",\"age\":30},{\"name\":\"Bob\",\"age\":25}]}};"));
    }
}

static void deep_object(int *failed)
{
    plan_ref value = exec_test_int(&fixture, 1);
    plan_ref in = exec_test_values(&fixture, 1, 1, &value, any1);
    plan_ref item = field("v", value, 0, 0, 0, 0);
    plan_ref key = key_of(1, (uint32_t[]){0});
    size_t len = (size_t)snprintf(want, sizeof want, "{\"data\":{");
    for (uint32_t i = 0; i < 128; i++) {
        item = field("p", value, 0, exec_test_list(&fixture, 1, &item), key, 0);
        len += (size_t)snprintf(want + len, sizeof want - len, "\"p\":{");
    }
    len += (size_t)snprintf(want + len, sizeof want - len, "\"v\":1");
    memset(want + len, '}', 130);
    want[len + 130] = 0;
    CN_CHECK(runs(tree(in, 1, &item), 16, want));
}

/* The same nested items follow each other under two parents: rows (1, 7, 8), (1, 7, 9) and (2, 7, 9), with 40 objects
 * between the outer and the inner list, more than a slab of open objects holds. */
static void repeated_items(int *failed)
{
    static const int64_t ids[9] = {1, 7, 8, 1, 7, 9, 2, 7, 9};
    plan_ref cells[9];
    for (uint32_t i = 0; i < 9; i++) cells[i] = exec_test_int(&fixture, ids[i]);
    plan_ref in = exec_test_values(&fixture, 3, 3, cells, any4);
    plan_ref item = field("v", exec_test_col(&fixture, 2), 0, 0, 0, 0);
    item = field("i", exec_test_col(&fixture, 2), PLAN_TREE_FIELD_LIST, exec_test_list(&fixture, 1, &item),
                 key_of(1, (uint32_t[]){2}), 0);
    for (uint32_t i = 0; i < 40; i++)
        item = field("p", exec_test_col(&fixture, 1), 0, exec_test_list(&fixture, 1, &item), key_of(1, (uint32_t[]){1}),
                     0);
    plan_ref root = field("a", exec_test_col(&fixture, 0), PLAN_TREE_FIELD_LIST, exec_test_list(&fixture, 1, &item),
                          key_of(1, (uint32_t[]){0}), 0);
    static const char *const lists[] = {"{\"i\":[{\"v\":8},{\"v\":9}]}", "{\"i\":[{\"v\":9}]}"};
    size_t len = (size_t)snprintf(want, sizeof want, "{\"data\":{\"a\":[");
    for (uint32_t k = 0; k < 2; k++) {
        len += (size_t)snprintf(want + len, sizeof want - len, "%s{", k == 0 ? "" : ",");
        for (uint32_t i = 0; i < 39; i++) len += (size_t)snprintf(want + len, sizeof want - len, "\"p\":{");
        len += (size_t)snprintf(want + len, sizeof want - len, "\"p\":%s", lists[k]);
        memset(want + len, '}', 40);
        len += 40;
    }
    snprintf(want + len, sizeof want - len, "]}}");
    CN_CHECK(runs(tree(in, 1, &root), 16, want));
}

static void parallel_relationships(int *failed)
{
    /* Person 1 knows person 2 twice (two relationships) and person 3 once. */
    plan_ref cells[12] = {
        exec_test_int(&fixture, 1),     exec_test_int(&fixture, 2),     exec_test_int(&fixture, 10),
        exec_test_str(&fixture, "Bob"), exec_test_int(&fixture, 1),     exec_test_int(&fixture, 2),
        exec_test_int(&fixture, 11),    exec_test_str(&fixture, "Bob"), exec_test_int(&fixture, 1),
        exec_test_int(&fixture, 3),     exec_test_int(&fixture, 12),    exec_test_str(&fixture, "Cid")};
    plan_ref in = exec_test_values(&fixture, 3, 4, cells, any4);
    plan_ref name = field("name", exec_test_col(&fixture, 3), 0, 0, 0, 0);
    plan_ref knows_children = exec_test_list(&fixture, 1, &name);
    plan_ref knows = field("knows", exec_test_col(&fixture, 1), PLAN_TREE_FIELD_LIST, knows_children,
                           key_of(2, (uint32_t[]){1, 2}), 0);
    plan_ref p_children = exec_test_list(&fixture, 1, &knows);
    plan_ref p =
        field("p", exec_test_col(&fixture, 0), PLAN_TREE_FIELD_LIST, p_children, key_of(1, (uint32_t[]){0}), 0);
    plan_ref root = tree(in, 1, &p);
    CN_CHECK(root != 0);
    if (!*failed)
        CN_CHECK(runs(root, 40,
                      "{\"data\":{\"p\":[{\"knows\":[{\"name\":\"Bob\"},{\"name\":\"Bob\"},{\"name\":\"Cid\"}]}]}};"));
}

static void null_propagation(int *failed)
{
    /* A NON_NULL name that is null in the second item nulls that item, the nearest nullable parent. */
    plan_ref cells[6] = {exec_test_int(&fixture, 1),
                         exec_test_str(&fixture, "Ann"),
                         exec_test_int(&fixture, 30),
                         exec_test_int(&fixture, 2),
                         exec_test_const(&fixture, &(val_ref){.tag = FMT_TAG_NULL}),
                         exec_test_int(&fixture, 25)};
    plan_ref in = exec_test_values(&fixture, 2, 3, cells, any4);
    plan_ref children[2];
    children[0] = field("name", exec_test_col(&fixture, 1), PLAN_TREE_FIELD_NON_NULL, 0, 0, 0);
    children[1] = field("age", exec_test_col(&fixture, 2), 0, 0, 0, 0);
    plan_ref p = field("p", exec_test_col(&fixture, 0), PLAN_TREE_FIELD_LIST, exec_test_list(&fixture, 2, children),
                       key_of(1, (uint32_t[]){0}), 0);
    plan_ref root = tree(in, 1, &p);
    CN_CHECK(root != 0);
    if (!*failed)
        CN_CHECK(runs(root, 40,
                      "{\"data\":{\"p\":[{\"name\":\"Ann\",\"age\":30},null]},\"errors\":[{\"message\":"
                      "\"Cannot return null for non-nullable field.\",\"path\":[\"p\",1,\"name\"]}]};"));
    /* A NON_NULL object with no item fails the root: data is null. */
    plan_ref in1 = exec_test_values(
        &fixture, 1, 2,
        (plan_ref[]){exec_test_int(&fixture, 1), exec_test_const(&fixture, &(val_ref){.tag = FMT_TAG_NULL})}, any2);
    plan_ref one_children[1] = {field("name", exec_test_col(&fixture, 1), PLAN_TREE_FIELD_NON_NULL, 0, 0, 0)};
    plan_ref one = field("one", exec_test_col(&fixture, 0), PLAN_TREE_FIELD_NON_NULL,
                         exec_test_list(&fixture, 1, one_children), key_of(1, (uint32_t[]){0}), 0);
    plan_ref root1 = tree(in1, 1, &one);
    CN_CHECK(root1 != 0);
    if (!*failed)
        CN_CHECK(runs(root1, 40,
                      "{\"data\":null,\"errors\":[{\"message\":\"Cannot return null for non-nullable field.\","
                      "\"path\":[\"one\",\"name\"]}]};"));
    /* An item of a [Person!] list that fails nulls the list: [Person!]! then nulls Ann, and [Person!] only the list. */
    plan_ref null_cell = exec_test_const(&fixture, &(val_ref){.tag = FMT_TAG_NULL});
    plan_ref in2 = exec_test_values(&fixture, 2, 4,
                                    (plan_ref[]){exec_test_int(&fixture, 1), exec_test_str(&fixture, "Ann"),
                                                 exec_test_int(&fixture, 10), exec_test_str(&fixture, "Bob"),
                                                 exec_test_int(&fixture, 1), exec_test_str(&fixture, "Ann"),
                                                 exec_test_int(&fixture, 11), null_cell},
                                    any4);
    for (uint32_t non_null = 0; non_null < 2; non_null++) {
        plan_ref friend_name = field("name", exec_test_col(&fixture, 3), PLAN_TREE_FIELD_NON_NULL, 0, 0, 0);
        plan_ref person_children[2];
        person_children[0] = field("name", exec_test_col(&fixture, 1), 0, 0, 0, 0);
        person_children[1] =
            field("friends", exec_test_col(&fixture, 2),
                  PLAN_TREE_FIELD_LIST | PLAN_TREE_FIELD_ITEM_NON_NULL | (non_null ? PLAN_TREE_FIELD_NON_NULL : 0),
                  exec_test_list(&fixture, 1, &friend_name), key_of(1, (uint32_t[]){2}), 0);
        plan_ref person = field("person", exec_test_col(&fixture, 0), PLAN_TREE_FIELD_LIST,
                                exec_test_list(&fixture, 2, person_children), key_of(1, (uint32_t[]){0}), 0);
        plan_ref root2 = tree(in2, 1, &person);
        CN_CHECK(root2 != 0);
        if (*failed) return;
        CN_CHECK(runs(root2, 40,
                      non_null ? "{\"data\":{\"person\":[null]},\"errors\":[{\"message\":\"Cannot return null for "
                                 "non-nullable field.\",\"path\":[\"person\",0,\"friends\",1,\"name\"]}]};"
                               : "{\"data\":{\"person\":[{\"name\":\"Ann\",\"friends\":null}]},\"errors\":[{"
                                 "\"message\":\"Cannot return null for non-nullable field.\",\"path\":[\"person\",0,"
                                 "\"friends\",1,\"name\"]}]};"));
    }
    /* The same items without ITEM_NON_NULL keep the list and null only the item. */
    plan_ref plain_name = field("name", exec_test_col(&fixture, 3), PLAN_TREE_FIELD_NON_NULL, 0, 0, 0);
    plan_ref plain_friends = field("friends", exec_test_col(&fixture, 2), PLAN_TREE_FIELD_LIST,
                                   exec_test_list(&fixture, 1, &plain_name), key_of(1, (uint32_t[]){2}), 0);
    plan_ref plain = field("person", exec_test_col(&fixture, 0), PLAN_TREE_FIELD_LIST,
                           exec_test_list(&fixture, 1, &plain_friends), key_of(1, (uint32_t[]){0}), 0);
    plan_ref root3 = tree(in2, 1, &plain);
    CN_CHECK(root3 != 0);
    if (!*failed)
        CN_CHECK(runs(root3, 40,
                      "{\"data\":{\"person\":[{\"friends\":[{\"name\":\"Bob\"},null]}]},\"errors\":[{\"message\":"
                      "\"Cannot return null for non-nullable field.\",\"path\":[\"person\",0,\"friends\",1,"
                      "\"name\"]}]};"));
    /* An alias is the response key, so the error path names it: { p: person { n: name } }. */
    plan_ref alias_name = field("n", exec_test_col(&fixture, 3), PLAN_TREE_FIELD_NON_NULL, 0, 0, 0);
    plan_ref in4 = exec_test_values(&fixture, 1, 4,
                                    (plan_ref[]){exec_test_int(&fixture, 1), exec_test_str(&fixture, "Ann"),
                                                 exec_test_int(&fixture, 11), null_cell},
                                    any4);
    plan_ref alias = field("p", exec_test_col(&fixture, 0), PLAN_TREE_FIELD_LIST,
                           exec_test_list(&fixture, 1, &alias_name), key_of(1, (uint32_t[]){0}), 0);
    plan_ref root4 = tree(in4, 1, &alias);
    CN_CHECK(root4 != 0);
    if (!*failed)
        CN_CHECK(runs(root4, 40,
                      "{\"data\":{\"p\":[null]},\"errors\":[{\"message\":\"Cannot return null for non-nullable "
                      "field.\",\"path\":[\"p\",0,\"n\"]}]};"));
}

static void escaping_and_floats(int *failed)
{
    static const char text[] = "a\"b\\c\n\x01\t\xc3\xa9";
    plan_ref cells[3] = {exec_test_int(&fixture, 1), exec_test_str(&fixture, text),
                         exec_test_const(&fixture, &(val_ref){.tag = FMT_TAG_FLOAT, .u.f = INFINITY})};
    plan_ref in = exec_test_values(&fixture, 1, 3, cells, any4);
    plan_ref children[2];
    children[0] = field("s", exec_test_col(&fixture, 1), 0, 0, 0, 0);
    children[1] = field("x", exec_test_col(&fixture, 2), 0, 0, 0, 0);
    plan_ref p = field("p", exec_test_col(&fixture, 0), PLAN_TREE_FIELD_LIST, exec_test_list(&fixture, 2, children),
                       key_of(1, (uint32_t[]){0}), 0);
    plan_ref root = tree(in, 1, &p);
    CN_CHECK(root != 0);
    if (!*failed)
        CN_CHECK(runs(root, 40,
                      "{\"data\":{\"p\":[{\"s\":\"a\\\"b\\\\c\\n\\u0001\\t\xc3\xa9\",\"x\":null}]},"
                      "\"errors\":[{\"message\":\"Cannot represent a non-finite float in JSON.\","
                      "\"path\":[\"p\",0,\"x\"]}]};"));
}

static void unbound_and_conditions(int *failed)
{
    plan_ref cells[1] = {exec_test_int(&fixture, 1)};
    plan_ref in = exec_test_values(&fixture, 1, 1, cells, any1);
    plan_ref children[5];
    children[0] = field("u", unbound_value(), 0, 0, 0, 0);
    children[1] = field("v", unbound_value(), PLAN_TREE_FIELD_PER_ROW, 0, 0, 0);
    children[2] = field("hidden", exec_test_int(&fixture, 5), 0, 0, 0,
                        exec_test_const(&fixture, &(val_ref){.tag = FMT_TAG_FALSE}));
    children[3] =
        field("shown", exec_test_int(&fixture, 1), 0, 0, 0, exec_test_const(&fixture, &(val_ref){.tag = FMT_TAG_TRUE}));
    children[4] = field("w", exec_test_int(&fixture, 2), 0, 0, 0, 0);
    plan_ref p = field("p", exec_test_col(&fixture, 0), PLAN_TREE_FIELD_LIST, exec_test_list(&fixture, 5, children),
                       key_of(1, (uint32_t[]){0}), 0);
    plan_ref root = tree(in, 1, &p);
    CN_CHECK(root != 0);
    if (!*failed) CN_CHECK(runs(root, 40, "{\"data\":{\"p\":[{\"u\":null,\"shown\":1,\"w\":2}]}};"));
}

static void empty_list(int *failed)
{
    plan_ref cells[1] = {exec_test_const(&fixture, &(val_ref){.tag = FMT_TAG_NULL})};
    plan_ref in = exec_test_values(&fixture, 1, 1, cells, any1);
    plan_ref children[1] = {field("i", exec_test_col(&fixture, 0), 0, 0, 0, 0)};
    plan_ref p = field("p", exec_test_col(&fixture, 0), PLAN_TREE_FIELD_LIST, exec_test_list(&fixture, 1, children),
                       key_of(1, (uint32_t[]){0}), 0);
    plan_ref root = tree(in, 1, &p);
    CN_CHECK(root != 0);
    if (!*failed) CN_CHECK(runs(root, 40, "{\"data\":{\"p\":[]}};"));
    // NULL_ON_UNBOUND: null where the value is unbound, [] where it is not; a list with items passes over its entry.
    static const uint8_t flags = PLAN_TREE_FIELD_LIST | PLAN_TREE_FIELD_NULL_ON_UNBOUND;
    plan_ref row[2] = {exec_test_int(&fixture, 1), cells[0]};
    in = exec_test_values(&fixture, 1, 2, row, any2);
    plan_ref one = exec_test_int(&fixture, 1), none = key_of(1, (uint32_t[]){1}), some = key_of(1, (uint32_t[]){0});
    plan_ref items = exec_test_list(&fixture, 1, children);
    plan_ref lists[5] = {field("a", unbound_value(), flags, items, none, 0), field("b", one, flags, items, none, 0),
                         field("c", one, flags, items, some, 0), field("d", one, flags, items, none, 0),
                         field("e", unbound_value(), flags, items, none, 0)};
    root = tree(in, 5, lists);
    CN_CHECK(root != 0);
    if (!*failed) CN_CHECK(runs(root, 40, "{\"data\":{\"a\":null,\"b\":[],\"c\":[{\"i\":1}],\"d\":[],\"e\":null}};"));
}

static void many_items(int *failed)
{
    static plan_ref cells[2 * MANY];
    for (uint32_t i = 0; i < MANY; i++) {
        cells[2 * i] = exec_test_int(&fixture, i);
        cells[2 * i + 1] = exec_test_int(&fixture, i);
    }
    plan_ref in = exec_test_values(&fixture, MANY, 2, cells, any2);
    plan_ref children[1] = {field("i", exec_test_col(&fixture, 1), 0, 0, 0, 0)};
    plan_ref p = field("p", exec_test_col(&fixture, 0), PLAN_TREE_FIELD_LIST, exec_test_list(&fixture, 1, children),
                       key_of(1, (uint32_t[]){0}), 0);
    plan_ref root = tree(in, 1, &p);
    CN_CHECK(root != 0);
    if (*failed) return;
    static char items[ROW_BYTES];
    size_t len = (size_t)snprintf(items, sizeof items, "{\"data\":{\"p\":[");
    for (uint32_t i = 0; i < MANY; i++)
        len += (size_t)snprintf(items + len, sizeof items - len, "%s{\"i\":%u}", i == 0 ? "" : ",", i);
    snprintf(items + len, sizeof items - len, "]}};");
    CN_CHECK(runs(root, 40, items));
    CN_CHECK(runs(root, 16, items));
}

static cn_status big_param(void *ctx, uint32_t index, val_ref *out)
{
    if (index != 0) return CN_ERR_ARGUMENT;
    *out = *(const val_ref *)ctx;
    return CN_OK;
}

static void large_string(int *failed)
{
    static uint8_t body[LARGE];
    memset(body, 'a', sizeof body);
    val_ref whole = {.tag = FMT_TAG_STRING, .u.s = {body, sizeof body}};
    val_ref stored = {0};
    CN_CHECK(exec_lob_spill(&fixture.ctx, &whole, &stored) == CN_OK);
    if (*failed) return;
    fixture.ctx.param = big_param;
    fixture.ctx.param_ctx = &stored;
    plan_ref cells[2] = {exec_test_int(&fixture, 1), exec_test_expr(&fixture, PLAN_EXPR_PARAM, 0, 0, 0, 0)};
    plan_ref in = exec_test_values(&fixture, 1, 2, cells, any2);
    plan_ref children[1] = {field("s", exec_test_col(&fixture, 1), 0, 0, 0, 0)};
    plan_ref p = field("p", exec_test_col(&fixture, 0), PLAN_TREE_FIELD_LIST, exec_test_list(&fixture, 1, children),
                       key_of(1, (uint32_t[]){0}), 0);
    plan_ref root = tree(in, 1, &p);
    CN_CHECK(root != 0);
    if (!*failed) {
        size_t len = (size_t)snprintf(want, sizeof want, "{\"data\":{\"p\":[{\"s\":\"");
        memset(want + len, 'a', LARGE);
        snprintf(want + len + LARGE, sizeof want - len - LARGE, "\"}]}};");
        CN_CHECK(runs(root, 40, want));
    }
    exec_lob_unref(fixture.ctx.lobs, (const lob_loc *)(const void *)stored.u.raw);
}

static void tree_body(void *, uint32_t, int *failed)
{
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    uint32_t slabs = tmp_test_slabs(&fixture.base);
    flat_and_order(failed);
    deep_object(failed);
    repeated_items(failed);
    parallel_relationships(failed);
    null_propagation(failed);
    escaping_and_floats(failed);
    unbound_and_conditions(failed);
    empty_list(failed);
    many_items(failed);
    large_string(failed);
    CN_CHECK(tmp_test_slabs(&fixture.base) == slabs);
    CN_CHECK(exec_lobs_live(fixture.ctx.lobs) == 0);
    CN_CHECK(exec_test_close(&fixture));
}

CN_TEST(u_exec_construct_tree_ops)
{
    CN_CHECK(exec_test_start(&fixture, 0) == CN_OK);
    bool ok = exec_test_run(&fixture, tree_body);
    exec_test_stop(&fixture);
    CN_CHECK(ok);
}

/* A plan page refused at any read: the same text, or the statement ends. */
static void refused_body(void *, uint32_t, int *failed)
{
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    plan_ref cells[8] = {exec_test_int(&fixture, 1),  exec_test_int(&fixture, 10), exec_test_int(&fixture, 1),
                         exec_test_int(&fixture, 11), exec_test_int(&fixture, 2),  exec_test_int(&fixture, 12),
                         exec_test_int(&fixture, 2),  exec_test_int(&fixture, 13)};
    plan_ref in = exec_test_values(&fixture, 4, 2, cells, any2);
    plan_ref value = field("v", exec_test_col(&fixture, 1), 0, 0, 0, 0);
    plan_ref item = field("q", exec_test_col(&fixture, 1), PLAN_TREE_FIELD_LIST, exec_test_list(&fixture, 1, &value),
                          key_of(1, (uint32_t[]){1}), 0);
    plan_ref top = field("p", exec_test_col(&fixture, 0), PLAN_TREE_FIELD_LIST, exec_test_list(&fixture, 1, &item),
                         key_of(1, (uint32_t[]){0}), 0);
    plan_ref root = tree(in, 1, &top);
    const char *text = "{\"data\":{\"p\":[{\"q\":[{\"v\":10},{\"v\":11}]},{\"q\":[{\"v\":12},{\"v\":13}]}]}};";
    CN_CHECK(runs(root, 40, text));
    uint32_t ended = 0;
    for (uint32_t at = 0; exec_refuse_next(REFUSE_TREE, &at, UINT32_MAX);) {
        bool matched = false;
        const cn_status status = run(root, 40, text, &matched);
        CN_CHECK(status == CN_OK ? matched : status == CN_ERR_NO_FRAME || status == CN_ERR_MEMORY_LIMIT);
        ended += status == CN_ERR_MEMORY_LIMIT;
    }
    CN_CHECK(ended > 0);
    CN_CHECK(exec_test_close(&fixture));
}

CN_TEST(u_exec_tree_refused)
{
    CN_CHECK(exec_test_start(&fixture, 0) == CN_OK);
    bool ok = exec_test_run(&fixture, refused_body);
    exec_test_stop(&fixture);
    CN_CHECK(ok);
}
