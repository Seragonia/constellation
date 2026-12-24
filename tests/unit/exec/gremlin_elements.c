#include "cn_test.h"
#include "exec_test.h"
#include "store_double.h"

/* u_exec_gremlin_elements: the Gremlin element steps over a store double. Labels joined with "::", a relationship's
 * type, property items and their keys, values, elements, the value, property and element maps, and the mergeV and
 * mergeE match tests. */

enum : uint64_t { GRAPH = 3 };

static struct exec_test fixture;
static uint8_t fake_txn;

static cn_status eval(plan_ref expr_ref, val_ref *out)
{
    struct exec_expr compiled;
    CN_TRY(exec_expr_open(&compiled, &fixture.ctx, expr_ref));
    cn_status status = exec_expr_eval(&compiled, nullptr, 0, out);
    exec_expr_close(&compiled);
    return status;
}

static bool gives(plan_ref expr_ref, const char *want)
{
    val_ref value;
    char got[128];
    if (eval(expr_ref, &value) != CN_OK) return false;
    switch (value.tag) {
    case FMT_TAG_INTEGER: snprintf(got, sizeof got, "%lld", (long long)value.u.i); break;
    case FMT_TAG_STRING: snprintf(got, sizeof got, "%.*s", (int)value.u.s.len, (const char *)value.u.s.ptr); break;
    case FMT_TAG_NULL: snprintf(got, sizeof got, "-"); break;
    default: return false;
    }
    return strcmp(got, want) == 0;
}

static bool fails(plan_ref expr_ref, cn_status code, uint32_t detail)
{
    val_ref value;
    return eval(expr_ref, &value) == code && fixture.ctx.run.error->detail == detail;
}

/* A registry call of lang Gremlin (4) with argc arguments. */
static plan_ref gcall(const char *name, uint32_t argc, const plan_ref *args)
{
    struct exec_funcs *funcs = (struct exec_funcs *)(uintptr_t)fixture.ctx.funcs;
    const struct func_entry *entry = nullptr;
    if (exec_func_find(funcs, 4, (cn_slice){(const uint8_t *)name, strlen(name)}, argc, &entry) != CN_OK) return 0;
    const uint64_t id = exec_func_id(funcs, entry);
    if (argc == 1) return exec_test_expr(&fixture, PLAN_EXPR_CALL, 0, id, 0, 1, args[0]);
    if (argc == 3) return exec_test_expr(&fixture, PLAN_EXPR_CALL, 0, id, 0, 3, args[0], args[1], args[2]);
    return exec_test_expr(&fixture, PLAN_EXPR_CALL, 0, id, 0, 2, args[0], args[1]);
}

static plan_ref g1(const char *name, plan_ref a)
{
    const plan_ref args[1] = {a};
    return gcall(name, 1, args);
}

static plan_ref g2(const char *name, plan_ref a, plan_ref b)
{
    const plan_ref args[2] = {a, b};
    return gcall(name, 2, args);
}

/* valueMap takes its tokens and unfold bits before the keys: here no tokens and no unfold. */
static plan_ref g_value_map(plan_ref element)
{
    const plan_ref args[3] = {element, exec_test_int(&fixture, 0), exec_test_int(&fixture, 0)};
    return gcall("valueMap", 3, args);
}

static plan_ref index_of(plan_ref subject, plan_ref index)
{
    return exec_test_expr(&fixture, PLAN_EXPR_INDEX, 0, 0, 0, 2, subject, index);
}

static plan_ref element_const(uint8_t tag, const uint64_t *ids, uint32_t n)
{
    const val_ref value = exec_element(tag, ids, n);
    return exec_test_const(&fixture, &value);
}

static plan_ref null_const(void)
{
    return exec_test_const(&fixture, &(val_ref){.tag = FMT_TAG_NULL});
}

static uint64_t intern(uint8_t kind, const char *text)
{
    struct store_wstate wstate = {0};
    val_ref name = {.tag = FMT_TAG_STRING, .u.s = {(const uint8_t *)text, strlen(text)}};
    uint64_t id = 0;
    return store_intern_n(nullptr, &wstate, nullptr, FMT_KS_NAMES, kind, 0, 0, &name, 1, &id) == CN_OK ? id : 0;
}

static cn_status set_prop(const struct store_owner *owner, uint64_t key, const val_ref *value)
{
    struct store_wstate wstate = {0};
    return store_prop_set(nullptr, &wstate, nullptr, owner, key, value);
}

static bool holds(plan_ref expr_ref, bool want)
{
    val_ref value = {.tag = FMT_TAG_NULL};
    return eval(expr_ref, &value) == CN_OK && value.tag == (want ? FMT_TAG_TRUE : FMT_TAG_FALSE);
}

/* A map key: the name record of text, which the PROP of a map entry holds in aux. */
static plan_ref name_record(const char *text)
{
    struct plan_name name = {.len = strlen(text), .kind = FMT_NAME_PROPERTY};
    name.bytes = exec_test_object(&fixture, text, (uint32_t)name.len);
    return exec_test_object(&fixture, &name, sizeof name);
}

static plan_ref prop_pair(const char *key, plan_ref value)
{
    return exec_test_expr(&fixture, PLAN_EXPR_PROP, 0, PLAN_ID_ANY, name_record(key), 1, value);
}

static plan_ref map1(const char *key, plan_ref value)
{
    return exec_test_expr(&fixture, PLAN_EXPR_MAP, 0, 0, 0, 1, prop_pair(key, value));
}

static plan_ref map2(const char *key1, plan_ref value1, const char *key2, plan_ref value2)
{
    plan_ref first = prop_pair(key1, value1), second = prop_pair(key2, value2);
    return exec_test_expr(&fixture, PLAN_EXPR_MAP, 0, 0, 0, 2, first, second);
}

static void elements(int *failed)
{
    sd_reset();
    const uint64_t admin = intern(FMT_NAME_LABEL, "Admin"), person = intern(FMT_NAME_LABEL, "Person"),
                   ghost = intern(FMT_NAME_LABEL, "Ghost");
    const uint64_t knows = intern(FMT_NAME_RTYPE, "KNOWS");
    const uint64_t age = intern(FMT_NAME_PROPERTY, "age"), bio = intern(FMT_NAME_PROPERTY, "bio"),
                   name = intern(FMT_NAME_PROPERTY, "name"), since = intern(FMT_NAME_PROPERTY, "since");
    CN_CHECK(admin != 0 && person != 0 && ghost != 0 && knows != 0 && age != 0 && bio != 0 && name != 0 && since != 0);
    const uint64_t a = 1, b = 2, c = 3, d = 4;
    sd_node_add(GRAPH, a);
    sd_node_add(GRAPH, b);
    sd_node_add(GRAPH, c);
    sd_node_add(GRAPH, d);
    const uint64_t c_labels[] = {admin, person, ghost};
    sd_node_labels(GRAPH, b, &person, 1);
    sd_node_labels(GRAPH, c, c_labels, 3);
    const uint64_t rel = sd_rel_add(GRAPH, b, knows, c);
    const struct store_owner c_owner = {.kind = FMT_TAG_NODE, .graph = GRAPH, .node = c};
    const struct store_owner rel_owner = {
        .kind = FMT_TAG_RELATIONSHIP, .graph = GRAPH, .node = b, .type = knows, .dst = c, .rel_id = rel};
    const val_ref age_v = {.tag = FMT_TAG_INTEGER, .u.i = 41};
    const val_ref name_v = {.tag = FMT_TAG_STRING, .u.s = {(const uint8_t *)"Ann", 3}};
    const val_ref bio_v = {.tag = FMT_TAG_STRING, .u.s = {(const uint8_t *)"abcdefghijklmnopqrstuvwxyz01234", 31}};
    const val_ref since_v = {.tag = FMT_TAG_INTEGER, .u.i = 1999};
    CN_CHECK(set_prop(&c_owner, age, &age_v) == CN_OK && set_prop(&c_owner, name, &name_v) == CN_OK &&
             set_prop(&c_owner, bio, &bio_v) == CN_OK && set_prop(&rel_owner, since, &since_v) == CN_OK);
    struct store_wstate wstate = {0};
    CN_CHECK(store_node_delete(nullptr, &wstate, nullptr, GRAPH, d, true) == CN_OK);

    const uint64_t ids_a[] = {GRAPH, a}, ids_b[] = {GRAPH, b}, ids_c[] = {GRAPH, c}, ids_d[] = {GRAPH, d};
    const uint64_t ids_r[] = {GRAPH, b, knows, c, rel};
    const plan_ref node_a = element_const(FMT_TAG_NODE, ids_a, 2), node_b = element_const(FMT_TAG_NODE, ids_b, 2),
                   node_c = element_const(FMT_TAG_NODE, ids_c, 2), node_d = element_const(FMT_TAG_NODE, ids_d, 2),
                   rel_r = element_const(FMT_TAG_RELATIONSHIP, ids_r, 5);
    const plan_ref item_age = index_of(g1("properties", node_c), exec_test_int(&fixture, 0));
    const plan_ref item_name = index_of(g1("properties", node_c), exec_test_int(&fixture, 2));
    const plan_ref nothing = null_const();

    /* label: a node's labels joined with "::", or a relationship's type. With none, the text is empty */
    CN_CHECK(gives(g1("label", node_b), "Person"));
    CN_CHECK(gives(g1("label", node_c), "Admin::Person::Ghost"));
    CN_CHECK(gives(g1("label", node_a), ""));
    CN_CHECK(gives(g1("label", rel_r), "KNOWS"));
    CN_CHECK(gives(g1("label", nothing), "-"));
    CN_CHECK(fails(g1("label", exec_test_int(&fixture, 1)), CN_ERR_TYPE, EXEC_DETAIL_ARG_TYPE));
    CN_CHECK(fails(g1("label", node_d), CN_ERR_ENTITY_NOT_FOUND, EXEC_DETAIL_DELETED_ENTITY));

    /* property items: the key, the value and the element they belong to */
    CN_CHECK(gives(g1("key", item_age), "age"));
    CN_CHECK(gives(g1("value", item_age), "41"));
    CN_CHECK(gives(g1("key", item_name), "name"));
    CN_CHECK(gives(g1("value", item_name), "Ann"));
    CN_CHECK(gives(g1("label", g1("element", item_age)), "Admin::Person::Ghost"));
    CN_CHECK(gives(g1("key", nothing), "-"));
    CN_CHECK(fails(g1("key", node_c), CN_ERR_TYPE, EXEC_DETAIL_ARG_TYPE));
    CN_CHECK(fails(g1("value", exec_test_int(&fixture, 1)), CN_ERR_TYPE, EXEC_DETAIL_ARG_TYPE));
    CN_CHECK(gives(g1("label", g1("element", node_c)), "Admin::Person::Ghost"));
    CN_CHECK(fails(g1("element", exec_test_int(&fixture, 1)), CN_ERR_TYPE, EXEC_DETAIL_ARG_TYPE));

    /* values: the values in name order, or only the named ones */
    CN_CHECK(gives(index_of(g1("values", node_c), exec_test_int(&fixture, 0)), "41"));
    CN_CHECK(gives(index_of(g1("values", node_c), exec_test_int(&fixture, 2)), "Ann"));
    CN_CHECK(gives(index_of(g2("values", node_c, exec_test_str(&fixture, "name")), exec_test_int(&fixture, 0)), "Ann"));
    CN_CHECK(gives(g1("values", nothing), "-"));
    CN_CHECK(fails(g1("values", exec_test_int(&fixture, 1)), CN_ERR_TYPE, EXEC_DETAIL_ARG_TYPE));
    CN_CHECK(fails(g1("values", node_d), CN_ERR_ENTITY_NOT_FOUND, EXEC_DETAIL_DELETED_ENTITY));

    /* properties: the items, by name when named */
    CN_CHECK(gives(g1("key", index_of(g1("properties", node_c), exec_test_int(&fixture, 0))), "age"));
    CN_CHECK(gives(
        g1("key", index_of(g2("properties", node_c, exec_test_str(&fixture, "name")), exec_test_int(&fixture, 0))),
        "name"));
    CN_CHECK(fails(g1("properties", node_d), CN_ERR_ENTITY_NOT_FOUND, EXEC_DETAIL_DELETED_ENTITY));

    /* valueMap groups vertex values and returns a single value per edge property. */
    CN_CHECK(gives(index_of(index_of(g_value_map(node_c), exec_test_str(&fixture, "age")), exec_test_int(&fixture, 0)),
                   "41"));
    CN_CHECK(gives(index_of(index_of(g_value_map(node_c), exec_test_str(&fixture, "name")), exec_test_int(&fixture, 0)),
                   "Ann"));
    CN_CHECK(gives(index_of(g_value_map(node_c), exec_test_str(&fixture, "nope")), "-"));
    CN_CHECK(gives(index_of(g_value_map(rel_r), exec_test_str(&fixture, "since")), "1999"));
    CN_CHECK(fails(g_value_map(node_d), CN_ERR_ENTITY_NOT_FOUND, EXEC_DETAIL_DELETED_ENTITY));

    /* propertyMap: each name maps to the list of its items */
    CN_CHECK(gives(g1("key", index_of(index_of(g1("propertyMap", node_c), exec_test_str(&fixture, "age")),
                                      exec_test_int(&fixture, 0))),
                   "age"));
    CN_CHECK(gives(g1("value", index_of(index_of(g1("propertyMap", node_c), exec_test_str(&fixture, "name")),
                                        exec_test_int(&fixture, 0))),
                   "Ann"));

    /* elementMap: the id and the label as ~id and ~label, and one value for each property. An edge also has ~in and
     * ~out */
    CN_CHECK(gives(index_of(g1("elementMap", node_c), exec_test_str(&fixture, "~id")), "3"));
    CN_CHECK(gives(index_of(g1("elementMap", node_c), exec_test_str(&fixture, "~label")), "Admin::Person::Ghost"));
    CN_CHECK(gives(index_of(g1("elementMap", node_c), exec_test_str(&fixture, "name")), "Ann"));
    CN_CHECK(gives(index_of(g1("elementMap", node_a), exec_test_str(&fixture, "~id")), "1"));
    CN_CHECK(gives(index_of(g1("elementMap", node_a), exec_test_str(&fixture, "~label")), ""));
    CN_CHECK(gives(index_of(g1("elementMap", rel_r), exec_test_str(&fixture, "~label")), "KNOWS"));
    CN_CHECK(gives(index_of(g1("elementMap", rel_r), exec_test_str(&fixture, "since")), "1999"));
    CN_CHECK(gives(
        index_of(index_of(g1("elementMap", rel_r), exec_test_str(&fixture, "~in")), exec_test_str(&fixture, "~label")),
        "Admin::Person::Ghost"));
    CN_CHECK(gives(
        index_of(index_of(g1("elementMap", rel_r), exec_test_str(&fixture, "~in")), exec_test_str(&fixture, "~id")),
        "3"));
    CN_CHECK(gives(
        index_of(index_of(g1("elementMap", rel_r), exec_test_str(&fixture, "~out")), exec_test_str(&fixture, "~label")),
        "Person"));
    CN_CHECK(gives(
        index_of(index_of(g1("elementMap", rel_r), exec_test_str(&fixture, "~out")), exec_test_str(&fixture, "~id")),
        "2"));
    CN_CHECK(fails(g1("elementMap", node_d), CN_ERR_ENTITY_NOT_FOUND, EXEC_DETAIL_DELETED_ENTITY));
    CN_CHECK(gives(g1("elementMap", nothing), "-"));

    /* mergeV:match and mergeE:match: every key of the map holds for the element */
    const plan_ref ann = exec_test_str(&fixture, "Ann");
    CN_CHECK(holds(g2("mergeV:match", node_c, map1("name", ann)), true));
    CN_CHECK(holds(g2("mergeV:match", node_c, map1("name", exec_test_str(&fixture, "Bob"))), false));
    CN_CHECK(holds(g2("mergeV:match", node_c, map2("name", ann, "age", exec_test_int(&fixture, 41))), true));
    CN_CHECK(holds(g2("mergeV:match", node_c, map2("name", ann, "age", exec_test_int(&fixture, 40))), false));
    CN_CHECK(holds(g2("mergeV:match", node_a, map1("name", ann)), false));
    CN_CHECK(holds(g2("mergeV:match", node_c, map1("~id", exec_test_int(&fixture, 3))), true));
    CN_CHECK(holds(g2("mergeV:match", node_c, map1("~label", exec_test_str(&fixture, "Person"))), true));
    CN_CHECK(holds(g2("mergeV:match", node_c, map1("~label", exec_test_str(&fixture, "Nope"))), false));
    CN_CHECK(holds(g2("mergeV:match", node_b, map1("~label", exec_test_str(&fixture, "Admin"))), false));
    CN_CHECK(holds(g2("mergeE:match", rel_r, map1("~label", exec_test_str(&fixture, "KNOWS"))), true));
    CN_CHECK(holds(g2("mergeE:match", rel_r, map1("~label", exec_test_str(&fixture, "K"))), false));
    CN_CHECK(holds(g2("mergeE:match", rel_r, map1("~out", node_b)), true));
    CN_CHECK(holds(g2("mergeE:match", rel_r, map1("~out", exec_test_int(&fixture, 2))), true));
    CN_CHECK(holds(g2("mergeE:match", rel_r, map1("~out", node_c)), false));
    CN_CHECK(holds(g2("mergeE:match", rel_r, map1("~in", node_c)), true));
    CN_CHECK(holds(g2("mergeE:match", rel_r, map2("~in", node_c, "since", exec_test_int(&fixture, 1999))), true));
    CN_CHECK(holds(g2("mergeE:match", rel_r, map1("~in", node_a)), false));
    CN_CHECK(fails(g2("mergeV:match", node_d, map1("name", ann)), CN_ERR_ENTITY_NOT_FOUND, EXEC_DETAIL_DELETED_ENTITY));
}

static void element_body(void *, uint32_t, int *failed)
{
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    fixture.ctx.txn = (struct txn *)(void *)&fake_txn;
    elements(failed);
    CN_CHECK(exec_test_close(&fixture));
}

CN_TEST(u_exec_gremlin_elements)
{
    CN_CHECK(exec_test_start(&fixture, 0) == CN_OK);
    bool ok = exec_test_run(&fixture, element_body);
    exec_test_stop(&fixture);
    CN_CHECK(ok);
}
