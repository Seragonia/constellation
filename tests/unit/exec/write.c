#include "cn_test.h"
#include "exec_test.h"
#include "store_double.h"

enum : uint64_t {
    GRAPH = 3,
    L_A = 5,
    L_B = 6,
    L_SET = 11,
    T_R = 9,
    K_NAME = 7,
    K_SEQ = 8,
    K_ID = 10,
    LONG_NAME = 1500,
    INDEX = 42,
    CONSTRAINT = 43,
    FTS = 44
};
enum : uint32_t {
    NODE_TAGS = 1u << FMT_TAG_NODE,
    REL_TAGS = 1u << FMT_TAG_RELATIONSHIP,
    BOOL_TAGS = 1u << FMT_TAG_TRUE | 1u << FMT_TAG_FALSE
};

static struct exec_test fixture;
static uint8_t fake_txn;

static plan_ref label(uint64_t id)
{
    return exec_test_expr(&fixture, PLAN_EXPR_LABEL, 0, id, 0, 0);
}

static plan_ref prop(uint64_t key, plan_ref value)
{
    return exec_test_expr(&fixture, PLAN_EXPR_PROP, 0, key, 0, 1, value);
}

static plan_ref create_item(uint8_t element, uint32_t out, uint32_t from, uint32_t dest, plan_ref labels,
                            plan_ref props)
{
    struct plan_create_item chr = {.element = element,
                                   .direction = PLAN_DIR_OUT,
                                   .out_col = out,
                                   .from_col = from,
                                   .to_col = dest,
                                   .labels = labels,
                                   .properties = props};
    return exec_test_object(&fixture, &chr, sizeof chr);
}

static plan_ref write_item(uint8_t oper, uint32_t target, uint64_t key, plan_ref value)
{
    struct plan_write_item item = {.op = oper, .target_col = target, .key = key, .value = value};
    return exec_test_object(&fixture, &item, sizeof item);
}

/* Declares the write of catalog id in slot of node's effects. */
static plan_ref index_write(plan_ref node, uint32_t slot, uint64_t id)
{
    struct plan_node *pinned = nullptr;
    if (plan_node_pin(&fixture.arena, node, &pinned) != CN_OK) return 0;
    pinned->writes.inline_entries[slot] = (struct plan_effect){.kind = PLAN_EFFECT_INDEX, .id = id};
    plan_node_unpin(&fixture.arena, node);
    return node;
}

static plan_ref writes(uint16_t kind, plan_ref child, plan_ref item, uint32_t n_cols, const uint32_t *tags)
{
    struct plan_writes ptr = {.items = exec_test_list(&fixture, 1, &item), .graph = GRAPH};
    return exec_test_node(&fixture, kind, child, &ptr, sizeof ptr, n_cols, tags);
}

/* VALUES (1, 'a'), (2, 'b')
 * CREATE (a:A {name: col1}), (b:A:B), (a)-[:R {seq: col0}]->(b)
 * SET a.id = col0, b:SET  REMOVE b:A, a.name  DELETE r, b  RETURN col0, col1 */
static plan_ref plan(void)
{
    const uint32_t tags[] = {1u << FMT_TAG_INTEGER, 1u << FMT_TAG_STRING, NODE_TAGS, NODE_TAGS, REL_TAGS};
    const plan_ref cells[] = {exec_test_int(&fixture, 1), exec_test_str(&fixture, "a"), exec_test_int(&fixture, 2),
                              exec_test_str(&fixture, "b")};
    plan_ref root = exec_test_values(&fixture, 2, 2, cells, tags);
    plan_ref a_labels = exec_test_list(&fixture, 1, (plan_ref[]){label(L_A)});
    plan_ref b_labels = exec_test_list(&fixture, 2, (plan_ref[]){label(L_B), label(L_A)});
    const plan_ref items[] = {
        create_item(PLAN_ELEMENT_NODE, 2, 0, 0, a_labels,
                    exec_test_expr(&fixture, PLAN_EXPR_MAP, 0, 0, 0, 1, prop(K_NAME, exec_test_col(&fixture, 1)))),
        create_item(PLAN_ELEMENT_NODE, 3, 0, 0, b_labels, 0),
        create_item(PLAN_ELEMENT_RELATIONSHIP, 4, 2, 3, exec_test_list(&fixture, 1, (plan_ref[]){label(T_R)}),
                    exec_test_expr(&fixture, PLAN_EXPR_MAP, 0, 0, 0, 1, prop(K_SEQ, exec_test_col(&fixture, 0)))),
    };
    struct plan_writes create = {.items = exec_test_list(&fixture, 3, items), .graph = GRAPH};
    /* A value index and a constraint store keeps itself; one full-text index, declared twice, registered once. */
    root = exec_test_node(&fixture, PLAN_OP_CREATE, root, &create, sizeof create, 5, tags);
    root = index_write(index_write(root, 0, INDEX), 1, CONSTRAINT);
    const struct func_entry *entry;
    if (exec_func_find(fixture.ctx.funcs, 1, (cn_slice){(const uint8_t *)"property:value", 14}, 1, &entry) != CN_OK)
        return 0;
    plan_ref value = exec_test_expr(&fixture, PLAN_EXPR_CALL, 0, exec_func_id(fixture.ctx.funcs, entry), 0, 1,
                                    exec_test_col(&fixture, 0));
    root = writes(PLAN_OP_SET_PROPERTY, root, write_item(PLAN_WRITE_PROPERTY, 2, K_ID, value), 5, tags);
    root = index_write(index_write(root, 0, FTS), 1, PLAN_ID_ANY); /* every index: names none to register */
    root = writes(PLAN_OP_SET_LABELS, root, write_item(PLAN_WRITE_LABEL, 3, L_SET, 0), 5, tags);
    if (store_dbl.second_fts_id) root = index_write(root, 0, store_dbl.second_fts_id);
    root = writes(PLAN_OP_REMOVE_LABELS, root, write_item(PLAN_WRITE_LABEL, 3, L_A, 0), 5, tags);
    root = index_write(writes(PLAN_OP_REMOVE_PROPERTY, root, write_item(PLAN_WRITE_PROPERTY, 2, K_NAME, 0), 5, tags), 0,
                       FTS);
    root = exec_test_node(&fixture, PLAN_OP_EAGER, root, nullptr, 0, 5, tags); /* flushes the postings */
    struct plan_delete del = {
        .targets = exec_test_list(&fixture, 2, (plan_ref[]){exec_test_col(&fixture, 4), exec_test_col(&fixture, 3)}),
        .graph = GRAPH};
    root = exec_test_node(&fixture, PLAN_OP_DELETE, root, &del, sizeof del, 5, tags);
    return exec_test_result(&fixture, root, 2, tags);
}

static bool set_is(uint64_t set, const uint64_t *ids, uint32_t n)
{
    return set != 0 && store_dbl.set[set - 1].n == n && memcmp(store_dbl.set[set - 1].ids, ids, n * sizeof *ids) == 0;
}

/* Two a nodes left with labels {A} and id = col0, no name; both b nodes and both relationships deleted. */
static void check_store(int *failed)
{
    CN_CHECK(store_dbl.n_nodes == 4 && sd_live_nodes() == 2 && store_dbl.n_rels == 2 && sd_live_rels() == 0);
    for (uint32_t row = 0; row < 2; row++) {
        const struct sd_node *node_a = &store_dbl.node[(size_t)2 * row];
        const struct sd_node *node = &store_dbl.node[2 * row + 1];
        CN_CHECK(node_a->live && node_a->graph == GRAPH && set_is(node_a->set, (const uint64_t[]){L_A}, 1));
        CN_CHECK(!node->live && set_is(node->set, (const uint64_t[]){L_B, L_SET}, 2));
        const struct sd_prop *id = sd_prop_get(FMT_TAG_NODE, node_a->id, K_ID);
        CN_CHECK(id != nullptr && id->v.tag == FMT_TAG_INTEGER && id->v.u.i == row + 1);
        CN_CHECK(sd_prop_get(FMT_TAG_NODE, node_a->id, K_NAME) == nullptr);
        const struct sd_prop *seq = sd_prop_get(FMT_TAG_RELATIONSHIP, store_dbl.rel[row].id, K_SEQ);
        CN_CHECK(seq != nullptr && seq->v.u.i == row + 1);
        CN_CHECK(store_dbl.rel[row].src == node_a->id && store_dbl.rel[row].dst == node->id &&
                 store_dbl.rel[row].type == T_R);
    }
    CN_CHECK(store_dbl.registered == (store_dbl.second_fts_id ? 2u : 1u) && store_dbl.flushed == 2 && store_dbl.stmt_opens == 1);
    CN_CHECK(store_dbl.stmt_checks == 1);
}

static void run(bool wait, int *failed)
{
    char text[256];
    uint32_t batches = 0;
    sd_reset();
    store_dbl.index_id = INDEX;
    store_dbl.constraint_id = CONSTRAINT;
    store_dbl.fts_id = FTS;
    store_dbl.wait = wait;
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    fixture.ctx.txn = (struct txn *)(void *)&fake_txn;
    plan_ref root = plan();
    CN_CHECK(root != 0);
    cn_status status = exec_test_rows(&fixture, root, 40, text, sizeof text, &batches);
    CN_CHECK(status == CN_OK);
    CN_CHECK(strcmp(text, "1,a;2,b;") == 0 && batches == 1);
    CN_CHECK(wait == (store_dbl.waits > 0));
    CN_CHECK(store_dbl.update_batches > 0);
    check_store(failed);
    CN_CHECK(exec_test_close(&fixture));
}

/* What this version does not write is refused at open, with the store untouched. */
static void refusals(int *failed)
{
    char text[64];
    uint32_t batches = 0;
    const uint32_t tags[] = {NODE_TAGS | 1u << FMT_TAG_INTEGER};
    sd_reset();
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    fixture.ctx.txn = (struct txn *)(void *)&fake_txn;
    plan_ref root = exec_test_values(&fixture, 1, 1, (plan_ref[]){exec_test_int(&fixture, 1)}, tags);
    root = writes(PLAN_OP_SET_PROPERTY, root, write_item(PLAN_WRITE_PROPERTY, 0, K_ID, exec_test_col(&fixture, 0)), 1,
                  tags);
    CN_CHECK(exec_test_rows(&fixture, exec_test_result(&fixture, root, 1, tags), 40, text, sizeof text, &batches) ==
             CN_ERR_TYPE);
    CN_CHECK(store_dbl.n_nodes == 0 && store_dbl.n_props == 0);
    /* A foreign key the statement left without its parent fails the statement at its end. */
    store_dbl.orphan = true;
    const uint32_t made_tags[] = {1u << FMT_TAG_INTEGER, NODE_TAGS};
    root = exec_test_values(&fixture, 1, 1, (plan_ref[]){exec_test_int(&fixture, 1)}, made_tags);
    root = writes(PLAN_OP_CREATE, root, create_item(PLAN_ELEMENT_NODE, 1, 0, 0, 0, 0), 2, made_tags);
    CN_CHECK(exec_test_rows(&fixture, exec_test_result(&fixture, root, 1, made_tags), 40, text, sizeof text,
                            &batches) == CN_ERR_CONSTRAINT);
    CN_CHECK(store_dbl.stmt_checks == 1);
    CN_CHECK(exec_test_close(&fixture));
}

static plan_ref name_rec(const char *text)
{
    struct plan_name name = {.len = strlen(text), .bytes = exec_test_object(&fixture, text, (uint32_t)strlen(text))};
    return exec_test_object(&fixture, &name, sizeof name);
}

static plan_ref named_item(uint8_t oper, uint32_t target, plan_ref name, plan_ref key_expr, plan_ref value)
{
    struct plan_write_item item = {
        .op = oper, .target_col = target, .key = PLAN_ID_ANY, .name = name, .value = value, .key_expr = key_expr};
    return exec_test_object(&fixture, &item, sizeof item);
}

/* VALUES (1, 'k1'), (2, 'k2')  CREATE (a:NewL {newp: col0})-[:NewT]->(b:A)  SET a[col1] = col0, a:NewL2, a.newq = 5,
 * a.<1,500 x's> = 6: every name is new, so each operator interns it at its first row, the key a row names and a name
 * stored as a large value included. */
static plan_ref new_names_plan(plan_ref long_name)
{
    const uint32_t tags[] = {1u << FMT_TAG_INTEGER, 1u << FMT_TAG_STRING, NODE_TAGS, NODE_TAGS, REL_TAGS};
    const plan_ref cells[] = {exec_test_int(&fixture, 1), exec_test_str(&fixture, "k1"), exec_test_int(&fixture, 2),
                              exec_test_str(&fixture, "k2")};
    plan_ref root = exec_test_values(&fixture, 2, 2, cells, tags);
    plan_ref new_label = exec_test_expr(&fixture, PLAN_EXPR_LABEL, 0, PLAN_ID_ANY, name_rec("NewL"), 0);
    plan_ref new_type = exec_test_expr(&fixture, PLAN_EXPR_LABEL, 0, PLAN_ID_ANY, name_rec("NewT"), 0);
    plan_ref new_prop =
        exec_test_expr(&fixture, PLAN_EXPR_PROP, 0, PLAN_ID_ANY, name_rec("newp"), 1, exec_test_col(&fixture, 0));
    const plan_ref items[] = {
        create_item(PLAN_ELEMENT_NODE, 2, 0, 0, exec_test_list(&fixture, 1, &new_label),
                    exec_test_expr(&fixture, PLAN_EXPR_MAP, 0, 0, 0, 1, new_prop)),
        create_item(PLAN_ELEMENT_NODE, 3, 0, 0, exec_test_list(&fixture, 1, (plan_ref[]){label(L_A)}), 0),
        create_item(PLAN_ELEMENT_RELATIONSHIP, 4, 2, 3, exec_test_list(&fixture, 1, &new_type), 0),
    };
    struct plan_writes create = {.items = exec_test_list(&fixture, 3, items), .graph = GRAPH};
    root = exec_test_node(&fixture, PLAN_OP_CREATE, root, &create, sizeof create, 5, tags);
    root =
        writes(PLAN_OP_SET_PROPERTY, root,
               named_item(PLAN_WRITE_PROPERTY, 2, 0, exec_test_col(&fixture, 1), exec_test_col(&fixture, 0)), 5, tags);
    root = writes(PLAN_OP_SET_LABELS, root, named_item(PLAN_WRITE_LABEL, 2, name_rec("NewL2"), 0, 0), 5, tags);
    root = writes(PLAN_OP_SET_PROPERTY, root,
                  named_item(PLAN_WRITE_PROPERTY, 2, name_rec("newq"), 0, exec_test_int(&fixture, 5)), 5, tags);
    root = writes(PLAN_OP_SET_PROPERTY, root,
                  named_item(PLAN_WRITE_PROPERTY, 2, long_name, 0, exec_test_int(&fixture, 6)), 5, tags);
    return exec_test_result(&fixture, root, 2, tags);
}

static bool int_prop(uint64_t node, uint64_t key, int64_t want)
{
    const struct sd_prop *found = sd_prop_get(FMT_TAG_NODE, node, key);
    return key != 0 && found != nullptr && found->v.tag == FMT_TAG_INTEGER && found->v.u.i == want;
}

static void new_names(bool wait, int *failed)
{
    char text[64];
    uint32_t batches = 0;
    const uint32_t tags[] = {1u << FMT_TAG_INTEGER, NODE_TAGS};
    sd_reset();
    store_dbl.wait = wait;
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    fixture.ctx.txn = (struct txn *)(void *)&fake_txn;
    static char long_text[LONG_NAME + 1];
    memset(long_text, 'x', LONG_NAME);
    val_ref long_value;
    CN_CHECK(exec_lob_spill(&fixture.ctx,
                            &(val_ref){.tag = FMT_TAG_STRING, .u.s = {(const uint8_t *)long_text, LONG_NAME}},
                            &long_value) == CN_OK);
    struct plan_name long_rec = {
        .len = LONG_NAME, .is_lob = 1, .bytes = exec_test_object(&fixture, long_value.u.raw, sizeof(lob_loc))};
    plan_ref long_name = exec_test_object(&fixture, &long_rec, sizeof long_rec);
    CN_CHECK(exec_test_rows(&fixture, new_names_plan(long_name), 40, text, sizeof text, &batches) == CN_OK);
    CN_CHECK(strcmp(text, "1,k1;2,k2;") == 0 && store_dbl.n_names == 8);
    const uint64_t labels[] = {sd_name_id(FMT_NAME_LABEL, "NewL"), sd_name_id(FMT_NAME_LABEL, "NewL2")};
    for (uint32_t row = 0; row < 2; row++) {
        const struct sd_node *node = &store_dbl.node[(size_t)2 * row];
        CN_CHECK(set_is(node->set, labels, 2) && store_dbl.rel[row].type == sd_name_id(FMT_NAME_RTYPE, "NewT"));
        CN_CHECK(int_prop(node->id, sd_name_id(FMT_NAME_PROPERTY, "newp"), row + 1));
        CN_CHECK(int_prop(node->id, sd_name_id(FMT_NAME_PROPERTY, row == 0 ? "k1" : "k2"), row + 1));
        CN_CHECK(int_prop(node->id, sd_name_id(FMT_NAME_PROPERTY, "newq"), 5));
        CN_CHECK(int_prop(node->id, sd_name_id(FMT_NAME_PROPERTY, long_text), 6));
    }
    /* A key that is not a string is a type error. */
    plan_ref root =
        exec_test_values(&fixture, 1, 2, (plan_ref[]){exec_test_int(&fixture, 1), exec_test_int(&fixture, 2)},
                         (const uint32_t[]){1u << FMT_TAG_INTEGER, 1u << FMT_TAG_INTEGER});
    root = exec_test_node(
        &fixture, PLAN_OP_CREATE, root,
        &(struct plan_writes){
            .items = exec_test_list(&fixture, 1, (plan_ref[]){create_item(PLAN_ELEMENT_NODE, 2, 0, 0, 0, 0)}),
            .graph = GRAPH},
        sizeof(struct plan_writes), 3, (const uint32_t[]){1u << FMT_TAG_INTEGER, 1u << FMT_TAG_INTEGER, NODE_TAGS});
    root = writes(PLAN_OP_SET_PROPERTY, root,
                  named_item(PLAN_WRITE_PROPERTY, 2, 0, exec_test_col(&fixture, 1), exec_test_col(&fixture, 0)), 3,
                  (const uint32_t[]){1u << FMT_TAG_INTEGER, 1u << FMT_TAG_INTEGER, NODE_TAGS});
    CN_CHECK(exec_test_rows(&fixture, exec_test_result(&fixture, root, 1, tags), 40, text, sizeof text, &batches) ==
             CN_ERR_TYPE);
    CN_CHECK(exec_test_close(&fixture));
}

static plan_ref element(uint8_t tag, const uint64_t *ids, uint32_t n)
{
    const val_ref value = exec_element(tag, ids, n);
    return exec_test_const(&fixture, &value);
}

static plan_ref null_v(void)
{
    return exec_test_const(&fixture, &(val_ref){.tag = FMT_TAG_NULL});
}

static plan_ref named_prop(const char *key, plan_ref value)
{
    return exec_test_expr(&fixture, PLAN_EXPR_PROP, 0, PLAN_ID_ANY, name_rec(key), 1, value);
}

static plan_ref map_of(plan_ref first, plan_ref second)
{
    return exec_test_expr(&fixture, PLAN_EXPR_MAP, 0, 0, 0, 2, first, second);
}

static plan_ref whole(uint8_t oper, uint32_t target, plan_ref value)
{
    return write_item(oper, target, 0, value);
}

/* VALUES (1), (2)  CREATE (a {name: col0, seq: 7}), (b [{id: col0, newk: 1}][0]), (a)-[r:R]->(b)
 * SET a += {seq: null, extra: col0}, b = a, b = b, a = {only: 1}, r += {w: col0} */
static plan_ref whole_maps_plan(void)
{
    const uint32_t tags[] = {1u << FMT_TAG_INTEGER, NODE_TAGS, NODE_TAGS, REL_TAGS};
    plan_ref root =
        exec_test_values(&fixture, 2, 1, (plan_ref[]){exec_test_int(&fixture, 1), exec_test_int(&fixture, 2)}, tags);
    const plan_ref col = exec_test_col(&fixture, 0);
    const plan_ref computed =
        exec_test_expr(&fixture, PLAN_EXPR_INDEX, 0, 0, 0, 2,
                       exec_test_expr(&fixture, PLAN_EXPR_LIST, 0, 0, 0, 1,
                                      map_of(named_prop("id", col), named_prop("newk", exec_test_int(&fixture, 1)))),
                       exec_test_int(&fixture, 0));
    const plan_ref items[] = {
        create_item(PLAN_ELEMENT_NODE, 1, 0, 0, 0,
                    map_of(named_prop("name", col), named_prop("seq", exec_test_int(&fixture, 7)))),
        create_item(PLAN_ELEMENT_NODE, 2, 0, 0, 0, computed),
        create_item(PLAN_ELEMENT_RELATIONSHIP, 3, 1, 2, exec_test_list(&fixture, 1, (plan_ref[]){label(T_R)}), 0),
    };
    struct plan_writes create = {.items = exec_test_list(&fixture, 3, items), .graph = GRAPH};
    root = exec_test_node(&fixture, PLAN_OP_CREATE, root, &create, sizeof create, 4, tags);
    const plan_ref sets[] = {
        whole(PLAN_WRITE_PROPS_MERGE, 1, map_of(named_prop("seq", null_v()), named_prop("extra", col))),
        whole(PLAN_WRITE_PROPS_REPLACE, 2, exec_test_col(&fixture, 1)),
        whole(PLAN_WRITE_PROPS_REPLACE, 2, exec_test_col(&fixture, 2)),
        whole(PLAN_WRITE_PROPS_REPLACE, 1,
              exec_test_expr(&fixture, PLAN_EXPR_MAP, 0, 0, 0, 1, named_prop("only", exec_test_int(&fixture, 1)))),
        whole(PLAN_WRITE_PROPS_MERGE, 3, exec_test_expr(&fixture, PLAN_EXPR_MAP, 0, 0, 0, 1, named_prop("w", col))),
    };
    for (uint32_t i = 0; i < 5; i++) root = writes(PLAN_OP_SET_PROPERTY, root, sets[i], 4, tags);
    return exec_test_result(&fixture, root, 1, tags);
}

static bool has_int(uint8_t tag, uint64_t owner, const char *key, int64_t want)
{
    const struct sd_prop *found = sd_prop_get(tag, owner, sd_name_id(FMT_NAME_PROPERTY, key));
    return found != nullptr && found->v.tag == FMT_TAG_INTEGER && found->v.u.i == want;
}

static bool lacks(uint64_t node, const char *key)
{
    return sd_prop_get(FMT_TAG_NODE, node, sd_name_id(FMT_NAME_PROPERTY, key)) == nullptr;
}

static void whole_maps(bool wait, int *failed)
{
    char text[64];
    uint32_t batches = 0;
    sd_reset();
    store_dbl.wait = wait;
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    fixture.ctx.txn = (struct txn *)(void *)&fake_txn;
    CN_CHECK(exec_test_rows(&fixture, whole_maps_plan(), 40, text, sizeof text, &batches) == CN_OK);
    CN_CHECK(strcmp(text, "1;2;") == 0 && wait == (store_dbl.waits > 0));
    for (uint32_t row = 0; row < 2; row++) {
        const uint64_t node_a = store_dbl.node[(size_t)2 * row].id, node_b = store_dbl.node[2 * row + 1].id;
        CN_CHECK(has_int(FMT_TAG_NODE, node_a, "only", 1) && lacks(node_a, "name") && lacks(node_a, "extra") &&
                 lacks(node_a, "seq"));
        CN_CHECK(has_int(FMT_TAG_NODE, node_b, "name", row + 1) && has_int(FMT_TAG_NODE, node_b, "extra", row + 1) &&
                 lacks(node_b, "id") && lacks(node_b, "newk") && lacks(node_b, "seq"));
        CN_CHECK(has_int(FMT_TAG_RELATIONSHIP, store_dbl.rel[row].id, "w", row + 1));
    }
    /* SET n = 5 is a type error; SET n = null removes every property. */
    const uint32_t tags[] = {NODE_TAGS};
    const uint64_t first = store_dbl.node[0].id;
    for (uint32_t i = 0; i < 2; i++) {
        plan_ref root = exec_test_values(
            &fixture, 1, 1, (plan_ref[]){element(FMT_TAG_NODE, (const uint64_t[]){GRAPH, first}, 2)}, tags);
        root = writes(PLAN_OP_SET_PROPERTY, root,
                      whole(PLAN_WRITE_PROPS_REPLACE, 0, i == 0 ? exec_test_int(&fixture, 5) : null_v()), 1, tags);
        CN_CHECK(exec_test_rows(&fixture, exec_test_result(&fixture, root, 1, tags), 40, text, sizeof text, &batches) ==
                 (i == 0 ? CN_ERR_TYPE : CN_OK));
    }
    CN_CHECK(lacks(first, "only"));
    CN_CHECK(exec_test_close(&fixture));
}

static void whole_body(void *, uint32_t, int *failed)
{
    whole_maps(false, failed);
    if (!*failed) whole_maps(true, failed);
}

CN_TEST(u_exec_write_whole_maps)
{
    CN_CHECK(exec_test_start(&fixture, 0) == CN_OK);
    bool ok = exec_test_run(&fixture, whole_body);
    exec_test_stop(&fixture);
    CN_CHECK(ok);
}

/* Rows of (n, r) values, then DELETE of the given columns, one clause per entry of clauses. */
static cn_status delete_rows(uint32_t n_rows, const plan_ref *cells, const uint32_t *clauses, uint32_t n_clauses)
{
    char text[64];
    uint32_t batches = 0;
    const uint32_t tags[] = {NODE_TAGS, REL_TAGS};
    plan_ref root = exec_test_values(&fixture, n_rows, 2, cells, tags);
    for (uint32_t i = 0; i < n_clauses; i++) {
        plan_ref cols[2] = {0};
        uint32_t n = 0;
        for (uint32_t col = 0; col < 2; col++)
            if (clauses[i] & 1u << col) cols[n++] = exec_test_col(&fixture, col);
        struct plan_delete del = {.targets = exec_test_list(&fixture, n, cols), .graph = GRAPH};
        root = exec_test_node(&fixture, PLAN_OP_DELETE, root, &del, sizeof del, 2, tags);
    }
    return exec_test_rows(&fixture, exec_test_result(&fixture, root, 1, tags), 40, text, sizeof text, &batches);
}

/* D-DELETE-CHECK: a deleted node's leftover relationships are checked once, at the statement's end. */
static void delete_check(int *failed)
{
    sd_reset();
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    fixture.ctx.txn = (struct txn *)(void *)&fake_txn;
    for (uint64_t id = 1; id <= 3; id++) sd_node_add(GRAPH, id);
    uint64_t rel1_id = sd_rel_add(GRAPH, 1, T_R, 2);
    uint64_t rel2_id = sd_rel_add(GRAPH, 3, T_R, 1);
    plan_ref node1 = element(FMT_TAG_NODE, (const uint64_t[]){GRAPH, 1}, 2);
    plan_ref rel1 = element(FMT_TAG_RELATIONSHIP, (const uint64_t[]){GRAPH, 1, T_R, 2, rel1_id}, 5);
    plan_ref rel2 = element(FMT_TAG_RELATIONSHIP, (const uint64_t[]){GRAPH, 3, T_R, 1, rel2_id}, 5);
    /* x_cypher_delete_row_order: MATCH (n)-[r]-() DELETE n, r over two rows, the node first. */
    CN_CHECK(delete_rows(2, (plan_ref[]){node1, rel1, node1, rel2}, (const uint32_t[]){3}, 1) == CN_OK);
    CN_CHECK(sd_live_nodes() == 2 && sd_live_rels() == 0 && store_dbl.stmt_checks == 1);
    /* x_cypher_delete_two_clauses: the node in one clause, its relationship in a later one. */
    sd_reset();
    for (uint64_t id = 1; id <= 2; id++) sd_node_add(GRAPH, id);
    rel1_id = sd_rel_add(GRAPH, 1, T_R, 2);
    rel1 = element(FMT_TAG_RELATIONSHIP, (const uint64_t[]){GRAPH, 1, T_R, 2, rel1_id}, 5);
    CN_CHECK(delete_rows(1, (plan_ref[]){node1, rel1}, (const uint32_t[]){1, 2}, 2) == CN_OK);
    CN_CHECK(sd_live_nodes() == 1 && sd_live_rels() == 0);
    /* Delete1[7]: a node deleted with a relationship left fails at the end, before the deferred constraints. */
    sd_reset();
    for (uint64_t id = 1; id <= 2; id++) sd_node_add(GRAPH, id);
    (void)sd_rel_add(GRAPH, 1, T_R, 2);
    CN_CHECK(delete_rows(1, (plan_ref[]){node1, rel1}, (const uint32_t[]){1}, 1) == CN_ERR_CONSTRAINT);
    CN_CHECK(fixture.ctx.run.error->detail == EXEC_DETAIL_DELETE_CONNECTED && store_dbl.stmt_checks == 0);
    CN_CHECK(exec_test_close(&fixture));
}

/* Apply(INNER, one outer row per run) of outer over inner, passing the first n_args outer columns. */
static plan_ref merge_apply(plan_ref outer, uint32_t n_args, plan_ref inner, uint32_t n_out, const uint32_t *tags)
{
    struct plan_apply params = {.arguments = exec_test_list(&fixture, n_args, (plan_ref[]){0, 1}),
                                .mark_col = PLAN_COL_NONE};
    plan_ref node = exec_test_node(&fixture, PLAN_OP_APPLY, outer, &params, sizeof params, n_out, tags);
    struct plan_node *pinned = nullptr;
    if (plan_node_child_add(&fixture.arena, node, inner) != CN_OK ||
        plan_node_pin(&fixture.arena, node, &pinned) != CN_OK)
        return 0;
    pinned->join_kind = PLAN_JOIN_INNER;
    pinned->flags = PLAN_NODE_ONE_ROW_PER_CHUNK;
    plan_node_unpin(&fixture.arena, node);
    return node;
}

/* Merge over its match plan, with ERROR as its null target. */
static plan_ref merge_node(plan_ref match, const struct plan_merge *params, uint32_t n_out, const uint32_t *tags)
{
    plan_ref node = exec_test_node(&fixture, PLAN_OP_MERGE, match, params, sizeof *params, n_out, tags);
    struct plan_node *pinned = nullptr;
    if (plan_node_pin(&fixture.arena, node, &pinned) != CN_OK) return 0;
    pinned->null_target = PLAN_NULL_ERROR;
    plan_node_unpin(&fixture.arena, node);
    return node;
}

/* VALUES (1), (2), (3)  CALL { MERGE (n:A {name: value}) ON CREATE SET n.id = col0 ON MATCH SET n.seq = col0 }, the
 * match a label scan over the Argument; with mark, the ON actions are left to later writes and Merge marks its rows.
 */
static plan_ref merge_plan(plan_ref value, bool mark)
{
    const uint32_t tags[] = {1u << FMT_TAG_INTEGER, NODE_TAGS, BOOL_TAGS};
    const plan_ref cells[] = {exec_test_int(&fixture, 1), exec_test_int(&fixture, 2), exec_test_int(&fixture, 3)};
    plan_ref outer = exec_test_values(&fixture, 3, 1, cells, tags);
    plan_ref match = exec_test_node(&fixture, PLAN_OP_ARGUMENT, 0, nullptr, 0, 1, tags);
    struct plan_scan scan = {.element = PLAN_ELEMENT_NODE, .out_col = 1, .graph = GRAPH, .labels = label(L_A)};
    match = exec_test_node(&fixture, PLAN_OP_SCAN, match, &scan, sizeof scan, 2, tags);
    struct plan_project project = {.items = exec_test_list(&fixture, 1, (plan_ref[]){exec_test_col(&fixture, 1)})};
    match = exec_test_node(&fixture, PLAN_OP_PROJECT, match, &project, sizeof project, 1, tags + 1);
    plan_ref labels = exec_test_list(&fixture, 1, (plan_ref[]){label(L_A)});
    plan_ref props = exec_test_expr(&fixture, PLAN_EXPR_MAP, 0, 0, 0, 1, prop(K_NAME, value));
    plan_ref pattern =
        exec_test_list(&fixture, 1, (plan_ref[]){create_item(PLAN_ELEMENT_NODE, 1, 0, 0, labels, props)});
    struct plan_merge params = {.pattern = pattern, .graph = GRAPH, .created_col = 2, .flags = PLAN_MERGE_MARK};
    if (!mark) {
        plan_ref on_create = write_item(PLAN_WRITE_PROPERTY, 1, K_ID, exec_test_col(&fixture, 0));
        plan_ref on_match = write_item(PLAN_WRITE_PROPERTY, 1, K_SEQ, exec_test_col(&fixture, 0));
        params = (struct plan_merge){.pattern = pattern,
                                     .on_create = exec_test_list(&fixture, 1, &on_create),
                                     .on_match = exec_test_list(&fixture, 1, &on_match),
                                     .graph = GRAPH,
                                     .created_col = PLAN_COL_NONE};
    }
    uint32_t n_out = mark ? 2 : 1;
    plan_ref root = merge_apply(outer, 1, merge_node(match, &params, n_out, tags + 1), 1 + n_out, tags);
    return exec_test_result(&fixture, root, 1 + n_out, tags);
}

/* VALUES (n1, n2)  CALL { MERGE (a)-[r:R {seq: 4}]->(b) } over a match that finds no r: the endpoints come from
 * the outer row. */
static plan_ref merge_rel_plan(void)
{
    const uint32_t tags[] = {NODE_TAGS, NODE_TAGS, REL_TAGS};
    const plan_ref cells[] = {element(FMT_TAG_NODE, (const uint64_t[]){GRAPH, 1}, 2),
                              element(FMT_TAG_NODE, (const uint64_t[]){GRAPH, 2}, 2)};
    plan_ref outer = exec_test_values(&fixture, 1, 2, cells, tags);
    plan_ref match = exec_test_node(&fixture, PLAN_OP_ARGUMENT, 0, nullptr, 0, 2, tags);
    const val_ref never = {.tag = FMT_TAG_FALSE};
    struct plan_filter filter = {.predicate = exec_test_const(&fixture, &never)};
    match = exec_test_node(&fixture, PLAN_OP_FILTER, match, &filter, sizeof filter, 2, tags);
    const val_ref none = {.tag = FMT_TAG_NULL};
    struct plan_project project = {.items =
                                       exec_test_list(&fixture, 1, (plan_ref[]){exec_test_const(&fixture, &none)})};
    match = exec_test_node(&fixture, PLAN_OP_PROJECT, match, &project, sizeof project, 1, tags + 2);
    plan_ref props = exec_test_expr(&fixture, PLAN_EXPR_MAP, 0, 0, 0, 1, prop(K_SEQ, exec_test_int(&fixture, 4)));
    plan_ref type = exec_test_list(&fixture, 1, (plan_ref[]){label(T_R)});
    struct plan_merge params = {
        .pattern =
            exec_test_list(&fixture, 1, (plan_ref[]){create_item(PLAN_ELEMENT_RELATIONSHIP, 2, 0, 1, type, props)}),
        .graph = GRAPH,
        .created_col = PLAN_COL_NONE};
    plan_ref root = merge_apply(outer, 2, merge_node(match, &params, 1, tags + 2), 3, tags);
    return exec_test_result(&fixture, root, 3, tags);
}

static void merge_run(bool wait, int *failed)
{
    char text[128];
    uint32_t batches = 0;
    sd_reset();
    store_dbl.wait = wait;
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    fixture.ctx.txn = (struct txn *)(void *)&fake_txn;
    /* The first row creates, the later ones match what it made. */
    CN_CHECK(exec_test_rows(&fixture, merge_plan(exec_test_str(&fixture, "x"), false), 40, text, sizeof text,
                            &batches) == CN_OK);
    char want[64];
    uint64_t made = store_dbl.node[0].id;
    (void)snprintf(want, sizeof want, "1,n%llu;2,n%llu;3,n%llu;", (unsigned long long)made, (unsigned long long)made,
                   (unsigned long long)made);
    CN_CHECK(strcmp(text, want) == 0 && store_dbl.n_nodes == 1);
    CN_CHECK(set_is(store_dbl.node[0].set, (const uint64_t[]){L_A}, 1) && int_prop(made, K_ID, 1) &&
             int_prop(made, K_SEQ, 3));
    const struct sd_prop *name = sd_prop_get(FMT_TAG_NODE, made, K_NAME);
    CN_CHECK(name != nullptr && name->v.tag == FMT_TAG_STRING && strcmp(name->text, "x") == 0);
    CN_CHECK(wait == (store_dbl.waits > 0));
    sd_reset();
    CN_CHECK(exec_test_rows(&fixture, merge_plan(exec_test_str(&fixture, "x"), true), 40, text, sizeof text,
                            &batches) == CN_OK);
    made = store_dbl.node[0].id;
    (void)snprintf(want, sizeof want, "1,n%llu,t;2,n%llu,f;3,n%llu,f;", (unsigned long long)made,
                   (unsigned long long)made, (unsigned long long)made);
    CN_CHECK(strcmp(text, want) == 0 && store_dbl.n_nodes == 1);
    /* Merge1[17]: a null property in the pattern fails. */
    sd_reset();
    const val_ref null = {.tag = FMT_TAG_NULL};
    CN_CHECK(exec_test_rows(&fixture, merge_plan(exec_test_const(&fixture, &null), false), 40, text, sizeof text,
                            &batches) == CN_ERR_SEMANTIC);
    CN_CHECK(fixture.ctx.run.error->detail == EXEC_DETAIL_MERGE_NULL);
    sd_reset();
    sd_node_add(GRAPH, 1);
    sd_node_add(GRAPH, 2);
    CN_CHECK(exec_test_rows(&fixture, merge_rel_plan(), 40, text, sizeof text, &batches) == CN_OK);
    CN_CHECK(store_dbl.n_rels == 1 && store_dbl.rel[0].src == 1 && store_dbl.rel[0].dst == 2 &&
             store_dbl.rel[0].type == T_R);
    (void)snprintf(want, sizeof want, "n1,n2,r%llu;", (unsigned long long)store_dbl.rel[0].id);
    CN_CHECK(strcmp(text, want) == 0);
    const struct sd_prop *seq = sd_prop_get(FMT_TAG_RELATIONSHIP, store_dbl.rel[0].id, K_SEQ);
    CN_CHECK(seq != nullptr && seq->v.u.i == 4);
    CN_CHECK(exec_test_close(&fixture));
}

static void merge_body(void *, uint32_t, int *failed)
{
    merge_run(false, failed);
    if (!*failed) merge_run(true, failed);
}

CN_TEST(u_exec_merge_ops)
{
    CN_CHECK(exec_test_start(&fixture, 0) == CN_OK);
    bool ok = exec_test_run(&fixture, merge_body);
    exec_test_stop(&fixture);
    CN_CHECK(ok);
}

static void write_body(void *, uint32_t, int *failed)
{
    run(false, failed);
    if (!*failed) run(true, failed);
    if (!*failed) refusals(failed);
    if (!*failed) delete_check(failed);
}

static void names_body(void *, uint32_t, int *failed)
{
    new_names(false, failed);
    if (!*failed) new_names(true, failed);
}

CN_TEST(u_exec_write_new_names)
{
    CN_CHECK(exec_test_start(&fixture, 0) == CN_OK);
    bool ok = exec_test_run(&fixture, names_body);
    exec_test_stop(&fixture);
    CN_CHECK(ok);
}

static void park_writes(void *, uint32_t, int *failed)
{
    sd_reset();
    store_dbl.index_id = INDEX;
    store_dbl.constraint_id = CONSTRAINT;
    store_dbl.fts_id = FTS;
    store_dbl.second_fts_id = FTS + 1;
    store_dbl.wait = true;
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    fixture.ctx.txn = (struct txn *)(void *)&fake_txn;
    plan_ref root = plan();
    struct run_ctx *run_ctx = &fixture.ctx.run;
    struct exec_stmt stmt;
    const uint32_t start = mem_used_of(run_ctx->runtime, run_ctx->account);
    CN_CHECK(exec_stmt_open(&stmt, &fixture.ctx, root, 40) == CN_OK);
    uint32_t turns = 0, rows = 0, peak = 0;
    cn_status status = CN_OK;
    while (status == CN_OK || status == CN_WAIT) {
        status = exec_stmt_turn(&stmt);
        if (status == CN_PENDING) {
            mem_slab slab;
            status = exec_result_take(&stmt, &slab);
            CN_CHECK(status == CN_OK);
            rows += ((struct exec_batch *)slab.ptr)->rows;
            exec_batch_unref(fixture.ctx.lobs, slab.ptr);
            mem_slab_put(run_ctx->runtime, run_ctx->account, slab);
        }
        bool done = false;
        while (!done) CN_CHECK(exec_stmt_park_step(&stmt, &done) == CN_OK);
        const uint32_t held = mem_used_of(run_ctx->runtime, run_ctx->account) - start;
        if (held > peak) peak = held;
        turns++;
    }
    exec_stmt_close(&stmt);
    CN_CHECK(status == CN_EOF && turns > 2 && rows == 2);
    check_store(failed);
    CN_CHECK(exec_test_close(&fixture));
    CN_CHECK(peak <= 1);
}

CN_TEST(u_exec_segmented_spool)
{
    CN_CHECK(exec_test_start(&fixture, 0) == CN_OK);
    bool ok = exec_test_run(&fixture, park_writes);
    exec_test_stop(&fixture);
    CN_CHECK(ok);
}

CN_TEST(u_exec_write_ops)
{
    CN_CHECK(exec_test_start(&fixture, 0) == CN_OK);
    bool ok = exec_test_run(&fixture, write_body);
    exec_test_stop(&fixture);
    CN_CHECK(ok);
}
