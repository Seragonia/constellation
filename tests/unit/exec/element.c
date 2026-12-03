#include "cn_test.h"
#include "exec_test.h"
#include "store_double.h"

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
    char got[64];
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

static plan_ref call(const char *name, plan_ref arg)
{
    // NOLINTNEXTLINE(performance-no-int-to-ptr): the test reads its own registry
    struct exec_funcs *funcs = (struct exec_funcs *)(uintptr_t)fixture.ctx.funcs;
    const struct func_entry *entry = nullptr;
    if (exec_func_find(funcs, 1, (cn_slice){(const uint8_t *)name, strlen(name)}, 1, &entry) != CN_OK) return 0;
    return exec_test_expr(&fixture, PLAN_EXPR_CALL, 0, exec_func_id(funcs, entry), 0, 1, arg);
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

    CN_CHECK(gives(call("size", call("labels", node_a)), "0"));
    CN_CHECK(gives(index_of(call("labels", node_b), exec_test_int(&fixture, 0)), "Person"));
    CN_CHECK(gives(call("size", call("labels", node_c)), "3"));
    CN_CHECK(gives(index_of(call("labels", node_c), exec_test_int(&fixture, 0)), "Admin"));
    CN_CHECK(gives(index_of(call("labels", node_c), exec_test_int(&fixture, 2)), "Ghost"));
    CN_CHECK(gives(call("labels", null_const()), "-"));
    CN_CHECK(fails(call("labels", rel_r), CN_ERR_TYPE, EXEC_DETAIL_ARG_TYPE));
    CN_CHECK(fails(call("labels", exec_test_int(&fixture, 1)), CN_ERR_TYPE, EXEC_DETAIL_ARG_TYPE));
    CN_CHECK(fails(call("labels", node_d), CN_ERR_ENTITY_NOT_FOUND, EXEC_DETAIL_DELETED_ENTITY));

    CN_CHECK(gives(call("type", rel_r), "KNOWS"));
    CN_CHECK(gives(call("type", null_const()), "-"));
    CN_CHECK(fails(call("type", node_b), CN_ERR_TYPE, EXEC_DETAIL_ARG_TYPE));
    CN_CHECK(fails(call("type", exec_test_int(&fixture, 1)), CN_ERR_TYPE, EXEC_DETAIL_ARG_TYPE));

    CN_CHECK(gives(call("size", call("keys", node_c)), "3"));
    CN_CHECK(gives(index_of(call("keys", node_c), exec_test_int(&fixture, 0)), "age"));
    CN_CHECK(gives(index_of(call("keys", node_c), exec_test_int(&fixture, 1)), "bio"));
    CN_CHECK(gives(index_of(call("keys", node_c), exec_test_int(&fixture, 2)), "name"));
    CN_CHECK(gives(index_of(call("properties", node_c), exec_test_str(&fixture, "age")), "41"));
    CN_CHECK(
        gives(index_of(call("properties", node_c), exec_test_str(&fixture, "bio")), "abcdefghijklmnopqrstuvwxyz01234"));
    CN_CHECK(gives(index_of(call("properties", node_c), exec_test_str(&fixture, "name")), "Ann"));
    CN_CHECK(gives(index_of(call("properties", node_c), exec_test_str(&fixture, "nope")), "-"));
    CN_CHECK(gives(call("size", call("keys", node_a)), "0"));
    CN_CHECK(gives(call("size", call("keys", node_b)), "0"));
    CN_CHECK(gives(call("size", call("keys", rel_r)), "1"));
    CN_CHECK(gives(index_of(call("keys", rel_r), exec_test_int(&fixture, 0)), "since"));
    CN_CHECK(gives(index_of(call("properties", rel_r), exec_test_str(&fixture, "since")), "1999"));
    CN_CHECK(gives(call("keys", null_const()), "-"));
    CN_CHECK(gives(call("properties", null_const()), "-"));
    CN_CHECK(fails(call("keys", exec_test_int(&fixture, 1)), CN_ERR_TYPE, EXEC_DETAIL_ARG_TYPE));
    CN_CHECK(fails(call("properties", exec_test_int(&fixture, 1)), CN_ERR_TYPE, EXEC_DETAIL_ARG_TYPE));
    CN_CHECK(fails(call("keys", node_d), CN_ERR_ENTITY_NOT_FOUND, EXEC_DETAIL_DELETED_ENTITY));
    CN_CHECK(fails(call("properties", node_d), CN_ERR_ENTITY_NOT_FOUND, EXEC_DETAIL_DELETED_ENTITY));

    const uint32_t element_tags[] = {1u << FMT_TAG_NODE, 1u << FMT_TAG_RELATIONSHIP};
    const plan_ref row[] = {node_c, rel_r};
    plan_ref root = exec_test_values(&fixture, 1, 2, row, element_tags);
    const uint32_t str_tags[] = {1u << FMT_TAG_STRING, 1u << FMT_TAG_STRING, 1u << FMT_TAG_STRING};
    const plan_ref items[] = {index_of(call("labels", exec_test_col(&fixture, 0)), exec_test_int(&fixture, 1)),
                              call("type", exec_test_col(&fixture, 1)),
                              index_of(call("keys", exec_test_col(&fixture, 0)), exec_test_int(&fixture, 1))};
    struct plan_project project = {.items = exec_test_list(&fixture, 3, items)};
    root = exec_test_node(&fixture, PLAN_OP_PROJECT, root, &project, sizeof project, 3, str_tags);
    root = exec_test_result(&fixture, root, 3, str_tags);
    char text[128];
    uint32_t batches = 0;
    CN_CHECK(exec_test_rows(&fixture, root, 40, text, sizeof text, &batches) == CN_OK);
    CN_CHECK(strcmp(text, "Person,KNOWS,bio;") == 0);
}

static void element_body(void *, uint32_t, int *failed)
{
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    fixture.ctx.txn = (struct txn *)(void *)&fake_txn;
    elements(failed);
    CN_CHECK(exec_test_close(&fixture));
}

CN_TEST(u_exec_element_functions)
{
    CN_CHECK(exec_test_start(&fixture, 0) == CN_OK);
    bool ok = exec_test_run(&fixture, element_body);
    exec_test_stop(&fixture);
    CN_CHECK(ok);
}
