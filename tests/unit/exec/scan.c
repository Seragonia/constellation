#include "cn_test.h"
#include "exec_test.h"
#include "store_double.h"

enum : uint64_t { GRAPH = 3, L_A = 5, L_B = 6, T1 = 21, T2 = 22, INDEX = 42, CONSTRAINT = 43 };
enum : uint32_t {
    INT_TAGS = 1u << FMT_TAG_INTEGER,
    NODE_TAGS = 1u << FMT_TAG_NODE,
    REL_TAGS = 1u << FMT_TAG_RELATIONSHIP
};

static struct exec_test fixture;
static uint8_t fake_txn;

/* Nodes 1 {A}, 2 {A, B}, 3 {B}, 4 {}, 5 {A}. Relationships as in expand.c, with ids from 500 on. Index entries 7 -> 2,
 * 5 and 8 -> 3. */
static void graph(void)
{
    sd_reset();
    for (uint64_t id = 1; id <= 5; id++) sd_node_add(GRAPH, id);
    sd_node_labels(GRAPH, 1, (const uint64_t[]){L_A}, 1);
    sd_node_labels(GRAPH, 2, (const uint64_t[]){L_A, L_B}, 2);
    sd_node_labels(GRAPH, 3, (const uint64_t[]){L_B}, 1);
    sd_node_labels(GRAPH, 5, (const uint64_t[]){L_A}, 1);
    sd_rel_add(GRAPH, 1, T1, 2);
    sd_rel_add(GRAPH, 1, T1, 3);
    sd_rel_add(GRAPH, 1, T1, 3);
    sd_rel_add(GRAPH, 1, T2, 3);
    sd_rel_add(GRAPH, 1, T1, 1);
    sd_rel_add(GRAPH, 1, T1, 4);
    sd_rel_add(GRAPH, 4, T1, 1);
    store_dbl.index_id = INDEX;
    sd_key_add(GRAPH, INDEX + SD_KEY_INDEX_BASE, 7, 2);
    sd_key_add(GRAPH, INDEX + SD_KEY_INDEX_BASE, 8, 3);
    sd_key_add(GRAPH, INDEX + SD_KEY_INDEX_BASE, 7, 5);
    store_dbl.constraint_id = CONSTRAINT;
    sd_key_add(GRAPH, CONSTRAINT + SD_KEY_INDEX_BASE, 9, 4);
}

static plan_ref label(uint64_t id)
{
    return exec_test_expr(&fixture, PLAN_EXPR_LABEL, 0, id, 0, 0);
}

static bool rows_are(plan_ref root, const char *want)
{
    static char text[2048];
    uint32_t batches = 0;
    cn_status status = exec_test_rows(&fixture, root, 40, text, sizeof text, &batches);
    bool same = status == CN_OK && store_dbl.open_iters == 0 && strcmp(text, want) == 0;
    if (!same) printf("  status %d got %s\n  want %s\n", (int)status, text, want);
    // The larger graphs take minutes at one run per read.
    return same && (store_dbl.n_nodes > 100 || exec_test_refused(&fixture, root, 40, want));
}

/* A Scan of element over child (0 for none) with n_in input columns, then Result. */
static plan_ref scan(plan_ref child, uint32_t n_in, uint8_t element, plan_ref labels, plan_ref predicate)
{
    const uint32_t tags[] = {INT_TAGS, element == PLAN_ELEMENT_NODE ? NODE_TAGS : REL_TAGS};
    struct plan_scan params = {
        .element = element, .out_col = n_in, .graph = GRAPH, .labels = labels, .predicate = predicate};
    plan_ref root = exec_test_node(&fixture, PLAN_OP_SCAN, child, &params, sizeof params, n_in + 1, tags + 1 - n_in);
    return exec_test_result(&fixture, root, n_in + 1, tags + 1 - n_in);
}

static plan_ref seek(plan_ref child, uint32_t n_in, uint16_t keyspace, uint64_t index, uint32_t n_keys,
                     const plan_ref *keys, uint32_t out_tags)
{
    const uint32_t tags[] = {INT_TAGS, out_tags};
    struct plan_seek params = {.keyspace = keyspace,
                               .out_col = n_in,
                               .index = index,
                               .keys = exec_test_list(&fixture, n_keys, keys),
                               .graph = GRAPH};
    plan_ref root = exec_test_node(&fixture, PLAN_OP_SEEK, child, &params, sizeof params, n_in + 1, tags + 1 - n_in);
    return exec_test_result(&fixture, root, n_in + 1, tags + 1 - n_in);
}

static plan_ref ints(uint32_t n, const int64_t *values)
{
    static plan_ref cells[400];
    for (uint32_t i = 0; i < n; i++) cells[i] = exec_test_int(&fixture, values[i]);
    return exec_test_values(&fixture, n, 1, cells, (const uint32_t[]){INT_TAGS});
}

static void node_scans(int *failed)
{
    CN_CHECK(rows_are(scan(0, 0, PLAN_ELEMENT_NODE, 0, 0), "n1;n2;n3;n4;n5;"));
    CN_CHECK(rows_are(scan(0, 0, PLAN_ELEMENT_NODE, label(L_A), 0), "n1;n2;n5;"));
    plan_ref both = exec_test_expr(&fixture, PLAN_EXPR_AND, 0, 0, 0, 2, label(L_B), label(L_A));
    CN_CHECK(rows_are(scan(0, 0, PLAN_ELEMENT_NODE, both, 0), "n2;"));
    plan_ref either = exec_test_expr(&fixture, PLAN_EXPR_OR, 0, 0, 0, 2, label(L_A), label(L_B));
    CN_CHECK(rows_are(scan(0, 0, PLAN_ELEMENT_NODE, either, 0), "n1;n2;n3;n5;"));
    plan_ref not_a = exec_test_expr(&fixture, PLAN_EXPR_NOT, 0, 0, 0, 1, label(L_A));
    CN_CHECK(rows_are(scan(0, 0, PLAN_ELEMENT_NODE, not_a, 0), "n3;n4;"));
    plan_ref unknown = exec_test_expr(&fixture, PLAN_EXPR_LABEL, 0, PLAN_ID_ANY, 0, 0);
    CN_CHECK(rows_are(scan(0, 0, PLAN_ELEMENT_NODE, unknown, 0), ""));
    plan_ref after_two = exec_test_expr(&fixture, PLAN_EXPR_COMPARE, PLAN_CMP_GT, 0, 0, 2, exec_test_col(&fixture, 0),
                                        exec_test_int(&fixture, 15));
    CN_CHECK(rows_are(scan(ints(2, (const int64_t[]){10, 20}), 1, PLAN_ELEMENT_NODE, label(L_A), after_two),
                      "20,n1;20,n2;20,n5;"));
    CN_CHECK(rows_are(scan(ints(2, (const int64_t[]){10, 20}), 1, PLAN_ELEMENT_NODE, label(L_B), 0),
                      "10,n2;10,n3;20,n2;20,n3;"));
}

/* A label that the plan knows only by name: the scanned range is the id that the name has in the database. */
static void named_label_scans(int *failed)
{
    store_dbl.name[store_dbl.n_names] = (struct sd_name){.kind = FMT_NAME_LABEL, .len = 3, .text = "Tag"};
    uint64_t tag = SD_NAME_BASE + store_dbl.n_names++;
    sd_node_labels(GRAPH, 4, (const uint64_t[]){L_B, tag}, 2);
    sd_node_labels(GRAPH, 5, (const uint64_t[]){tag}, 1);
    struct plan_name name = {.len = 3, .bytes = exec_test_object(&fixture, "Tag", 3)};
    plan_ref named =
        exec_test_expr(&fixture, PLAN_EXPR_LABEL, 0, PLAN_ID_ANY, exec_test_object(&fixture, &name, sizeof name), 0);
    CN_CHECK(rows_are(scan(0, 0, PLAN_ELEMENT_NODE, named, 0), "n4;n5;"));
    plan_ref not_a = exec_test_expr(&fixture, PLAN_EXPR_NOT, 0, 0, 0, 1, label(L_A));
    plan_ref both = exec_test_expr(&fixture, PLAN_EXPR_AND, 0, 0, 0, 3, not_a, label(L_B), named);
    CN_CHECK(rows_are(scan(0, 0, PLAN_ELEMENT_NODE, both, 0), "n4;"));
    name = (struct plan_name){.len = 4, .bytes = exec_test_object(&fixture, "None", 4)};
    plan_ref missing =
        exec_test_expr(&fixture, PLAN_EXPR_LABEL, 0, PLAN_ID_ANY, exec_test_object(&fixture, &name, sizeof name), 0);
    both = exec_test_expr(&fixture, PLAN_EXPR_AND, 0, 0, 0, 2, label(L_B), missing);
    CN_CHECK(rows_are(scan(0, 0, PLAN_ELEMENT_NODE, both, 0), ""));
}

static void rel_scans(int *failed)
{
    CN_CHECK(rows_are(scan(0, 0, PLAN_ELEMENT_RELATIONSHIP, 0, 0), "r504;r500;r501;r502;r505;r503;r506;"));
    CN_CHECK(rows_are(scan(0, 0, PLAN_ELEMENT_RELATIONSHIP, label(T1), 0), "r504;r500;r501;r502;r505;r506;"));
    plan_ref not_t1 = exec_test_expr(&fixture, PLAN_EXPR_NOT, 0, 0, 0, 1, label(T1));
    CN_CHECK(rows_are(scan(0, 0, PLAN_ELEMENT_RELATIONSHIP, not_t1, 0), "r503;"));
}

static void seeks(int *failed)
{
    CN_CHECK(rows_are(seek(0, 0, FMT_KS_NODE, 0, 1, (const plan_ref[]){exec_test_int(&fixture, 3)}, NODE_TAGS), "n3;"));
    CN_CHECK(rows_are(seek(0, 0, FMT_KS_NODE, 0, 1, (const plan_ref[]){exec_test_int(&fixture, 9)}, NODE_TAGS), ""));
    const plan_ref out_keys[] = {exec_test_int(&fixture, 1), exec_test_int(&fixture, T1), exec_test_int(&fixture, 3)};
    CN_CHECK(rows_are(seek(0, 0, FMT_KS_OUT, 0, 3, out_keys, REL_TAGS), "r501;r502;"));
    const plan_ref rtype_keys[] = {exec_test_int(&fixture, T1), exec_test_int(&fixture, 4)};
    CN_CHECK(rows_are(seek(0, 0, FMT_KS_RTYPE, 0, 2, rtype_keys, REL_TAGS), "r506;"));
    CN_CHECK(rows_are(seek(ints(3, (const int64_t[]){2, 6, 4}), 1, FMT_KS_NODE, 0, 1,
                           (const plan_ref[]){exec_test_col(&fixture, 0)}, NODE_TAGS),
                      "2,n2;4,n4;"));
    CN_CHECK(rows_are(seek(0, 0, FMT_KS_KEY, INDEX, 1, (const plan_ref[]){exec_test_int(&fixture, 7)}, NODE_TAGS),
                      "n2;n5;"));
    /* The KS_KEY entries of a unique constraint, named by the constraint's catalog id. */
    CN_CHECK(rows_are(seek(0, 0, FMT_KS_KEY, CONSTRAINT, 1, (const plan_ref[]){exec_test_int(&fixture, 9)}, NODE_TAGS),
                      "n4;"));
}

static plan_ref term(const char *text)
{
    return text == nullptr ? 0 : exec_test_str(&fixture, text);
}

/* A quad Scan of s, p, o (nullptr for a variable) in graph g: nullptr for the default graph, "*" for any named one. */
static plan_ref quads(const char *subject, const char *predicate, const char *object, const char *graph_name,
                      uint32_t n_dataset, const char *const *dataset)
{
    const uint32_t tags[] = {1u << FMT_TAG_STRING, 1u << FMT_TAG_STRING, 1u << FMT_TAG_STRING, 1u << FMT_TAG_STRING};
    plan_ref graph_expr = graph_name == nullptr          ? 0
                          : strcmp(graph_name, "*") == 0 ? exec_test_expr(&fixture, PLAN_EXPR_WILDCARD, 0, 0, 0, 0)
                                                         : term(graph_name);
    struct plan_quad quad = {term(subject), term(predicate), term(object), graph_expr};
    plan_ref names[4] = {0};
    for (uint32_t i = 0; i < n_dataset; i++) names[i] = term(dataset[i]);
    struct plan_scan params = {.element = PLAN_ELEMENT_QUAD,
                               .graph = GRAPH,
                               .quad = exec_test_object(&fixture, &quad, sizeof quad),
                               .dataset = n_dataset == 0 ? 0 : exec_test_list(&fixture, n_dataset, names)};
    plan_ref root = exec_test_node(&fixture, PLAN_OP_SCAN, 0, &params, sizeof params, 4, tags);
    return exec_test_result(&fixture, root, 4, tags);
}

/* Terms a b knows likes g1 g2 c are ids 1 to 7. */
static void quad_scans(int *failed)
{
    const char *names[] = {"a", "b", "knows", "likes", "g1", "g2", "c"};
    for (uint32_t i = 0; i < 7; i++) sd_term_add(FMT_TAG_STRING, names[i]);
    sd_quad_add(GRAPH, 1, 3, 2, 0);
    sd_quad_add(GRAPH, 1, 4, 7, 0);
    sd_quad_add(GRAPH, 2, 3, 7, 5);
    sd_quad_add(GRAPH, 1, 3, 2, 5);
    sd_quad_add(GRAPH, 1, 3, 2, 6);
    sd_quad_add(GRAPH, 7, 3, 1, 6);
    CN_CHECK(rows_are(quads(nullptr, "knows", nullptr, nullptr, 0, nullptr), "a,knows,b,-;"));
    CN_CHECK(rows_are(quads(nullptr, "knows", nullptr, "*", 0, nullptr),
                      "c,knows,a,g2;a,knows,b,g1;a,knows,b,g2;b,knows,c,g1;"));
    CN_CHECK(rows_are(quads(nullptr, "knows", nullptr, nullptr, 2, (const char *const[]){"g1", "g2"}),
                      "a,knows,b,-;b,knows,c,-;c,knows,a,-;"));
    CN_CHECK(
        rows_are(quads(nullptr, nullptr, nullptr, "*", 1, (const char *const[]){"g2"}), "a,knows,b,g2;c,knows,a,g2;"));
    CN_CHECK(rows_are(quads("a", nullptr, nullptr, "g1", 0, nullptr), "a,knows,b,g1;"));
    CN_CHECK(rows_are(quads("a", nullptr, nullptr, "g1", 1, (const char *const[]){"g2"}), ""));
    CN_CHECK(rows_are(quads("zzz", nullptr, nullptr, nullptr, 0, nullptr), ""));
}

/* 400 input rows of three matches each fill several output batches, and each batch resumes at its kept key. */
static void resume(int *failed)
{
    enum : uint32_t { ROWS = 400 };
    const int64_t values[ROWS] = {0};
    static char text[ROWS * 3 * 12];
    uint32_t batches = 0;
    CN_CHECK(exec_test_rows(&fixture, scan(ints(ROWS, values), 1, PLAN_ELEMENT_NODE, label(L_A), 0), 40, text,
                            sizeof text, &batches) == CN_OK);
    CN_CHECK(batches > 1 && store_dbl.open_iters == 0);
    const char *one = "0,n1;0,n2;0,n5;";
    size_t len = strlen(one);
    bool same = strlen(text) == len * ROWS;
    for (uint32_t i = 0; i < ROWS && same; i++) same = memcmp(text + i * len, one, len) == 0;
    CN_CHECK(same);
}

/* The property columns of a node Scan. */

enum : uint64_t { K_NUM = 61, K_TEXT = 62, K_EVERY = 63, DISTANT = 400 };

static void prop_add(uint8_t kind, uint64_t id, uint64_t key, const char *text, int64_t num)
{
    CN_ASSERT(store_dbl.n_props < SD_PROPS);
    struct sd_prop *prop = &store_dbl.prop[store_dbl.n_props++];
    *prop =
        (struct sd_prop){.owner = {.kind = kind, .graph = GRAPH, .node = id, .rel_id = id}, .key = key, .live = true};
    prop->v = (val_ref){.tag = FMT_TAG_INTEGER, .u.i = num};
    if (text == nullptr) return;
    memcpy(prop->text, text, strlen(text));
    prop->v = (val_ref){.tag = FMT_TAG_STRING, .u.s = {(const uint8_t *)prop->text, strlen(text)}};
}

/* A node Scan whose columns after the element are the values of keys. predicate reads the output row. */
static plan_ref prop_scan(plan_ref labels, plan_ref predicate, uint32_t n, const uint64_t *keys)
{
    const uint32_t tags[] = {NODE_TAGS, PLAN_TYPE_ANY_TAGS, PLAN_TYPE_ANY_TAGS};
    struct plan_scan params = {.element = PLAN_ELEMENT_NODE, .graph = GRAPH, .labels = labels, .predicate = predicate};
    for (uint32_t i = 0; i < n; i++) CN_ASSERT(plan_list_append(&fixture.arena, &params.props, keys[i]) == CN_OK);
    plan_ref root = exec_test_node(&fixture, PLAN_OP_SCAN, 0, &params, sizeof params, n + 1, tags);
    // The slabs that opt gives such a Scan: its own two, the list of cursors, and for each cursor its state and its
    // iterator.
    struct plan_physical physical = {.min_slabs = (uint16_t)(2 + 1 + 2 * n)};
    struct plan_node *pinned = nullptr;
    CN_ASSERT(plan_node_pin(&fixture.arena, root, &pinned) == CN_OK);
    pinned->physical = exec_test_object(&fixture, &physical, sizeof physical);
    plan_node_unpin(&fixture.arena, root);
    return exec_test_result(&fixture, root, n + 1, tags);
}

/* 1 {num 10, text a}, 2 {num 20}, 3 {text c}, 5 {num 50, text e}, the num of a relationship, node 4's num left behind
 * by its deletion, nums of ids 6 to 8 that no node has, and node DISTANT {A, num 40} past a gap that the cursor seeks
 * over. */
static void prop_graph(void)
{
    graph();
    prop_add(FMT_TAG_NODE, 1, K_NUM, nullptr, 10);
    prop_add(FMT_TAG_NODE, 1, K_TEXT, "a", 0);
    prop_add(FMT_TAG_NODE, 2, K_NUM, nullptr, 20);
    prop_add(FMT_TAG_NODE, 3, K_TEXT, "c", 0);
    prop_add(FMT_TAG_NODE, 5, K_NUM, nullptr, 50);
    prop_add(FMT_TAG_NODE, 5, K_TEXT, "e", 0);
    prop_add(FMT_TAG_RELATIONSHIP, 500, K_NUM, nullptr, 99);
    prop_add(FMT_TAG_NODE, 4, K_NUM, nullptr, 44);
    store_dbl.node[3].live = false;
    for (uint64_t id = 6; id <= 8; id++) prop_add(FMT_TAG_NODE, id, K_NUM, nullptr, (int64_t)id);
    sd_node_add(GRAPH, DISTANT);
    sd_node_labels(GRAPH, DISTANT, (const uint64_t[]){L_A}, 1);
    prop_add(FMT_TAG_NODE, DISTANT, K_NUM, nullptr, 40);
}

static void prop_scans(int *failed)
{
    const uint64_t both[] = {K_NUM, K_TEXT}, num[] = {K_NUM}, text_key[] = {K_TEXT};
    CN_CHECK(rows_are(prop_scan(label(L_A), 0, 2, both), "n1,10,a;n2,20,-;n5,50,e;n400,40,-;"));
    CN_CHECK(rows_are(prop_scan(0, 0, 1, text_key), "n1,a;n2,-;n3,c;n5,e;n400,-;"));
    plan_ref above = exec_test_expr(&fixture, PLAN_EXPR_COMPARE, PLAN_CMP_GT, 0, 0, 2, exec_test_col(&fixture, 1),
                                    exec_test_int(&fixture, 15));
    CN_CHECK(rows_are(prop_scan(0, above, 1, num), "n2,20;n5,50;n400,40;"));
    // Node 3's text is made longer than a key: its body is copied out of the block with its tag.
    static char want[512];
    char *text = store_dbl.prop[3].text;
    memset(text, 'c', 300);
    store_dbl.prop[3].v.u.s.len = 300;
    snprintf(want, sizeof want, "n1,a;n2,-;n3,%.300s;n5,e;n400,-;", text);
    // One descent per cursor, and one more across the gap to node 400, never one per node.
    uint32_t opens = store_dbl.nprop_opens;
    CN_CHECK(rows_are(prop_scan(0, 0, 1, text_key), want) && store_dbl.nprop_opens == opens + 2);
    opens = store_dbl.nprop_opens;
    CN_CHECK(rows_are(prop_scan(0, 0, 1, num), "n1,10;n2,20;n3,-;n5,50;n400,40;") &&
             store_dbl.nprop_opens == opens + 2);
    CN_CHECK(store_dbl.prop_reads == 0);
}

struct key_sink {
    struct val_sink base;
    uint8_t key[64];
    uint32_t len;
};

static cn_status key_write(struct val_sink *sink, const uint8_t *bytes, uint32_t n)
{
    struct key_sink *out = (struct key_sink *)(void *)sink;
    for (uint32_t i = 0; i < n && out->len < sizeof out->key; i++) out->key[out->len++] = bytes[i];
    return CN_OK;
}

/* A bound on the property gives its cursor a zone-map predicate: 15 <= num, keyed as openCypher keys the value. The
 * double keeps every row, as a base leaf that the bound does not refuse would. */
static void prop_bounds(int *failed)
{
    const struct plan_scan_bound bound = {.prop = 0, .op = PLAN_CMP_GE, .value = exec_test_int(&fixture, 15)};
    const uint32_t tags[] = {NODE_TAGS, PLAN_TYPE_ANY_TAGS};
    struct plan_scan params = {.element = PLAN_ELEMENT_NODE, .graph = GRAPH};
    CN_ASSERT(plan_list_append(&fixture.arena, &params.props, K_NUM) == CN_OK);
    CN_ASSERT(plan_list_append(&fixture.arena, &params.prop_bounds, exec_test_object(&fixture, &bound, sizeof bound)) ==
              CN_OK);
    plan_ref root = exec_test_node(&fixture, PLAN_OP_SCAN, 0, &params, sizeof params, 2, tags);
    struct plan_physical physical = {.min_slabs = 2 + 1 + 2};
    struct plan_node *pinned = nullptr;
    CN_ASSERT(plan_node_pin(&fixture.arena, root, &pinned) == CN_OK);
    pinned->physical = exec_test_object(&fixture, &physical, sizeof physical);
    plan_node_unpin(&fixture.arena, root);
    const uint32_t preds = store_dbl.nprop_preds;
    CN_CHECK(rows_are(exec_test_result(&fixture, root, 2, tags), "n1,10;n2,20;n3,-;n5,50;n400,40;"));
    struct key_sink sink = {{key_write}, {0}, 0};
    CN_CHECK(val_key(&(val_ref){.tag = FMT_TAG_INTEGER, .u.i = 15}, VAL_CMP_CYPHER, nullptr, &sink.base) == CN_OK);
    uint8_t want[8] = {0};
    memcpy(want, sink.key, sink.len < 8 ? sink.len : 8);
    CN_CHECK(store_dbl.nprop_preds > preds && store_dbl.pred_low_len == 8 && store_dbl.pred_high_len == 0 &&
             memcmp(store_dbl.pred_low, want, 8) == 0);
}

/* Enough nodes for several output batches: each one resumes its cursor at the next node. */
static void prop_resume(int *failed)
{
    enum : uint64_t { NODES = 3000, EVERY = 37 };
    static char text[NODES * 16], want[NODES * 16];
    size_t len = 0;
    uint32_t batches = 0;
    sd_reset();
    for (uint64_t id = 1; id <= NODES; id++) {
        sd_node_add(GRAPH, id);
        if (id % EVERY == 0) prop_add(FMT_TAG_NODE, id, K_NUM, nullptr, (int64_t)id);
        exec_test_put(want, sizeof want, &len, id % EVERY == 0 ? "n%llu,%llu;" : "n%llu,-;", (unsigned long long)id,
                      (unsigned long long)id);
    }
    fixture.ctx.read_only = 1;
    CN_CHECK(exec_test_rows(&fixture, prop_scan(0, 0, 1, (const uint64_t[]){K_NUM}), 40, text, sizeof text, &batches) ==
             CN_OK);
    fixture.ctx.read_only = 0;
    CN_CHECK(batches > 1 && store_dbl.open_iters == 0 && store_dbl.prop_reads == 0 && strcmp(text, want) == 0);
    CN_CHECK(store_dbl.nprop_opens == 1);
}

static void prop_body(void *, uint32_t, int *failed)
{
    prop_graph();
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    fixture.ctx.txn = (struct txn *)(void *)&fake_txn;
    prop_scans(failed);
    prop_bounds(failed);
    prop_resume(failed);
    CN_CHECK(exec_test_close(&fixture));
}

CN_TEST(u_exec_scan_props)
{
    CN_CHECK(exec_test_start(&fixture, 0) == CN_OK);
    bool ok = exec_test_run(&fixture, prop_body);
    exec_test_stop(&fixture);
    CN_CHECK(ok);
}

static void cuts_body(void *, uint32_t, int *failed)
{
    sd_reset();
    for (uint64_t id = 1; id <= 2400; id++) {
        sd_node_add(GRAPH, id);
        if (!(id % 3)) sd_node_labels(GRAPH, id, (const uint64_t[]){L_A}, 1);
    }
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    fixture.ctx.txn = (struct txn *)(void *)&fake_txn;
    struct exec_stmt stmt;
    plan_ref root = scan(0, 0, PLAN_ELEMENT_NODE, label(L_A), 0);
    CN_CHECK(exec_stmt_open(&stmt, &fixture.ctx, root, 40) == CN_OK);
    uint64_t cuts[5];
    CN_CHECK(exec_scan_cuts(exec_stmt_source(&stmt), 4, cuts) == CN_OK);
    exec_stmt_close(&stmt);
    CN_CHECK(exec_test_close(&fixture));
    for (uint32_t i = 0; i < 4; i++) {
        uint32_t rows = 0;
        for (uint64_t id = 3; id <= 2400; id += 3) rows += id >= cuts[i] && (!cuts[i + 1] || id < cuts[i + 1]);
        if (rows < 198 || rows > 202) printf("range %u got %u rows\n", i, rows);
        CN_CHECK(rows >= 198 && rows <= 202);
    }
}

CN_TEST(u_exec_scan_sparse_cuts)
{
    CN_CHECK(exec_test_start(&fixture, 0) == CN_OK);
    bool ok = exec_test_run(&fixture, cuts_body);
    exec_test_stop(&fixture);
    CN_CHECK(ok);
}

static void scan_body(void *, uint32_t, int *failed)
{
    graph();
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    fixture.ctx.txn = (struct txn *)(void *)&fake_txn;
    node_scans(failed);
    rel_scans(failed);
    seeks(failed);
    quad_scans(failed);
    resume(failed);
    named_label_scans(failed);
    CN_CHECK(exec_test_close(&fixture));
}

CN_TEST(u_exec_scan_ops)
{
    CN_CHECK(exec_test_start(&fixture, 0) == CN_OK);
    bool ok = exec_test_run(&fixture, scan_body);
    exec_test_stop(&fixture);
    CN_CHECK(ok);
}

/* Column Scans: a label of every node, the same scan with a label program that holds for every node (so the row path
 * runs it), and the three property columns integer, float and string. */

enum : uint64_t { K_FLT = 63, BIG = 3100 };
enum : uint32_t { TEXT_MAX = 1 << 18 };

static void prop_float(uint64_t id, uint64_t key, double value)
{
    CN_ASSERT(store_dbl.n_props < SD_PROPS);
    struct sd_prop *prop = &store_dbl.prop[store_dbl.n_props++];
    *prop = (struct sd_prop){
        .owner = {.kind = FMT_TAG_NODE, .graph = GRAPH, .node = id, .rel_id = id}, .key = key, .live = true};
    prop->v = (val_ref){.tag = FMT_TAG_FLOAT, .u.f = value};
}

/* Nodes 1 to n, all {A}: an integer 2 * id on each, a float id / 2 on those not divisible by 3, and a string s<id> on
 * those divisible by 5. */
static void column_graph(uint64_t n)
{
    sd_reset();
    for (uint64_t id = 1; id <= n; id++) {
        sd_node_add(GRAPH, id);
        sd_node_labels(GRAPH, id, (const uint64_t[]){L_A}, 1);
        prop_add(FMT_TAG_NODE, id, K_NUM, nullptr, (int64_t)(2 * id));
        if (id % 3 != 0) prop_float(id, K_FLT, (double)id / 2);
        char text[24];
        snprintf(text, sizeof text, "s%llu", (unsigned long long)id);
        if (id % 5 == 0) prop_add(FMT_TAG_NODE, id, K_TEXT, text, 0);
    }
}

/* 1100 nodes {A} with integer 2 * id, except node 1001, whose value is the string q: an integer, then a string, then
 * integers again. */
static uint64_t mixed_turn = 1001; /* the node whose K_NUM is a string */

static void mixed_graph(void)
{
    sd_reset();
    for (uint64_t id = 1; id <= 1100; id++) {
        sd_node_add(GRAPH, id);
        sd_node_labels(GRAPH, id, (const uint64_t[]){L_A}, 1);
        prop_add(FMT_TAG_NODE, id, K_EVERY, nullptr, (int64_t)(7 * id));
        if (id == mixed_turn)
            prop_add(FMT_TAG_NODE, id, K_NUM, "q", 0);
        else
            prop_add(FMT_TAG_NODE, id, K_NUM, nullptr, (int64_t)(2 * id));
    }
}

static plan_ref any_label(void)
{
    return exec_test_expr(&fixture, PLAN_EXPR_OR, 0, 0, 0, 2, label(L_A),
                          exec_test_expr(&fixture, PLAN_EXPR_NOT, 0, 0, 0, 1, label(L_A)));
}

/* A node Scan of labels and predicate with the keys as property columns, as the root (result false) or under a Result.
 */
static plan_ref column_scan_bound(plan_ref labels, plan_ref predicate, uint32_t n, const uint64_t *keys, bool result,
                                  const struct plan_scan_bound *bound)
{
    const uint32_t tags[] = {NODE_TAGS, PLAN_TYPE_ANY_TAGS, PLAN_TYPE_ANY_TAGS, PLAN_TYPE_ANY_TAGS};
    struct plan_scan params = {.element = PLAN_ELEMENT_NODE, .graph = GRAPH, .labels = labels, .predicate = predicate};
    if (bound != nullptr) {
        params.early_bounds = 1;
        plan_ref ref = exec_test_object(&fixture, bound, sizeof *bound);
        CN_ASSERT(plan_list_append(&fixture.arena, &params.prop_bounds, ref) == CN_OK);
    }
    for (uint32_t i = 0; i < n; i++) CN_ASSERT(plan_list_append(&fixture.arena, &params.props, keys[i]) == CN_OK);
    plan_ref root = exec_test_node(&fixture, PLAN_OP_SCAN, 0, &params, sizeof params, n + 1, tags);
    struct plan_physical physical = {.min_slabs = (uint16_t)(2 + 1 + 2 * n)};
    struct plan_node *pinned = nullptr;
    CN_ASSERT(plan_node_pin(&fixture.arena, root, &pinned) == CN_OK);
    pinned->physical = exec_test_object(&fixture, &physical, sizeof physical);
    plan_node_unpin(&fixture.arena, root);
    return result ? exec_test_result(&fixture, root, n + 1, tags) : root;
}

static plan_ref column_scan(plan_ref labels, plan_ref predicate, uint32_t n, const uint64_t *keys, bool result)
{
    return column_scan_bound(labels, predicate, n, keys, result, nullptr);
}

/* The rows of the column path and those of the row path for the same scan, equal in order and status. */
static bool same_rows(plan_ref column, plan_ref row, uint32_t *batches)
{
    static char got[TEXT_MAX], want[TEXT_MAX];
    uint32_t want_batches = 0;
    cn_status status = exec_test_rows(&fixture, column, 40, got, sizeof got, batches);
    cn_status want_status = exec_test_rows(&fixture, row, 40, want, sizeof want, &want_batches);
    bool same = status == want_status && strcmp(got, want) == 0 && store_dbl.open_iters == 0;
    if (!same)
        printf("  status %d/%d got %zu bytes, want %zu bytes\n", (int)status, (int)want_status, strlen(got),
               strlen(want));
    return same;
}

/* Runs a plan as exec_test_rows does, handing each output batch to check. */
static cn_status batches_each(plan_ref root, void (*check)(struct exec_batch *, int *), int *failed, uint32_t *batches)
{
    struct exec_stmt stmt;
    cn_status status = exec_stmt_open(&stmt, &fixture.ctx, root, 40);
    while (status == CN_OK || status == CN_PENDING || status == CN_WAIT) {
        status = exec_stmt_turn(&stmt);
        if (status != CN_PENDING) continue;
        mem_slab slab;
        status = exec_result_take(&stmt, &slab);
        if (status != CN_OK) break;
        check(slab.ptr, failed);
        exec_batch_unref(fixture.ctx.lobs, slab.ptr);
        mem_slab_put(fixture.ctx.run.runtime, fixture.ctx.run.account, slab);
        (*batches)++;
    }
    exec_stmt_close(&stmt);
    return status == CN_EOF ? CN_OK : status;
}

static uint64_t kind_rows;

/* The column kinds of a label Scan over column_graph: node, integer, float and string columns. The float is null on the
 * nodes divisible by 3, and the string is null on the nodes not divisible by 5. */
static void kinds_check(struct exec_batch *b, int *failed)
{
    CN_CHECK(exec_col_kind_of(b, 0) == EXEC_COL_NODE);
    CN_CHECK(exec_col_kind_of(b, 1) == EXEC_COL_FIXED8 &&
             exec_col_flags_of(b, 1) >> EXEC_COL_TAG_SHIFT == FMT_TAG_INTEGER);
    CN_CHECK(exec_col_kind_of(b, 2) == EXEC_COL_FIXED8 &&
             exec_col_flags_of(b, 2) >> EXEC_COL_TAG_SHIFT == FMT_TAG_FLOAT);
    CN_CHECK(exec_col_kind_of(b, 3) == EXEC_COL_CELL);
    if (!kind_rows) {
        val_ref a, c;
        exec_cell_get(b, 3, 4, &a);
        exec_cell_get(b, 3, 9, &c);
        CN_CHECK(a.tag == FMT_TAG_STRING && c.tag == a.tag && a.u.s.ptr == c.u.s.ptr);
    }
    for (uint32_t row = 0; row < b->rows; row++) {
        const uint64_t id = exec_col_node(b, 0)[row].id;
        val_ref num, flt, text;
        exec_cell_get(b, 1, row, &num);
        exec_cell_get(b, 2, row, &flt);
        exec_cell_get(b, 3, row, &text);
        CN_CHECK(num.tag == FMT_TAG_INTEGER && num.u.i == (int64_t)(2 * id));
        CN_CHECK((flt.tag == FMT_TAG_NULL) == (id % 3 == 0));
        CN_CHECK((text.tag == FMT_TAG_NULL) == (id % 5 != 0));
    }
    kind_rows += b->rows;
}

static uint32_t mixed_fixed, mixed_cell;

/* The integer column stays FIXED8 until the string, and is a cell column from that batch on. */
static void mixed_check(struct exec_batch *b, int *failed)
{
    const uint8_t kind = exec_col_kind_of(b, 1);
    CN_CHECK(kind == EXEC_COL_FIXED8 || kind == EXEC_COL_CELL);
    if (kind == EXEC_COL_FIXED8) {
        CN_CHECK(mixed_cell == 0);
        mixed_fixed++;
    } else {
        mixed_cell++;
    }
}

static void columns_plain(int *failed)
{
    enum : uint32_t { SETS = 3 };
    const uint64_t all[] = {K_NUM, K_FLT, K_TEXT}, two[] = {K_NUM, K_FLT}, one[] = {K_NUM};
    const uint64_t *sets[SETS] = {all, two, one};
    const uint32_t counts[SETS] = {3, 2, 1};
    for (uint32_t i = 0; i < SETS; i++) {
        uint32_t batches = 0;
        CN_CHECK(same_rows(column_scan(label(L_A), 0, counts[i], sets[i], true),
                           column_scan(any_label(), 0, counts[i], sets[i], true), &batches));
        CN_CHECK(batches > 1);
    }
}

static void columns_kinds(int *failed)
{
    const uint64_t all[] = {K_NUM, K_FLT, K_TEXT};
    uint32_t batches = 0;
    kind_rows = 0;
    for (uint32_t i = 0; i < store_dbl.n_props; i++)
        if (store_dbl.prop[i].key == K_TEXT && store_dbl.prop[i].owner.node == 10)
            store_dbl.prop[i].v.u.s = (cn_slice){(const uint8_t *)"s5", 2};
    CN_CHECK(batches_each(column_scan(label(L_A), 0, 3, all, false), kinds_check, failed, &batches) == CN_OK);
    CN_CHECK(batches > 1 && kind_rows == BIG);
}

static void columns_mixed(int *failed)
{
    const uint64_t num[] = {K_NUM};
    uint32_t batches = 0;
    mixed_fixed = mixed_cell = 0;
    CN_CHECK(batches_each(column_scan(label(L_A), 0, 1, num, false), mixed_check, failed, &batches) == CN_OK);
    CN_CHECK(mixed_fixed > 0 && mixed_cell > 0);
    CN_CHECK(same_rows(column_scan(label(L_A), 0, 1, num, true), column_scan(any_label(), 0, 1, num, true), &batches));
    // A column read before the one that turns: its cursor stood past the rows left out of the short batch.
    const uint64_t both[] = {K_EVERY, K_NUM};
    CN_CHECK(
        same_rows(column_scan(label(L_A), 0, 2, both, true), column_scan(any_label(), 0, 2, both, true), &batches));
}

/* Predicates over the columns: that of the batch evaluator (integer comparison), that of the row interpreter (a
 * string), one that overflows on a row, and a Scan that ends its stage, which runs the row path. */
static void columns_pred(int *failed)
{
    const uint64_t all[] = {K_NUM, K_FLT, K_TEXT};
    uint32_t batches = 0;
    plan_ref below = exec_test_expr(&fixture, PLAN_EXPR_COMPARE, PLAN_CMP_LT, 0, 0, 2, exec_test_col(&fixture, 1),
                                    exec_test_int(&fixture, 1000));
    CN_CHECK(same_rows(column_scan(label(L_A), below, 3, all, true), column_scan(any_label(), below, 3, all, true),
                       &batches));
    const struct plan_scan_bound bound = {.prop = 2, .op = PLAN_CMP_EQ, .value = exec_test_str(&fixture, "s10")};
    plan_ref text_is =
        exec_test_expr(&fixture, PLAN_EXPR_COMPARE, PLAN_CMP_EQ, 0, 0, 2, exec_test_col(&fixture, 3), bound.value);
    uint32_t start = store_dbl.iter_calls;
    CN_CHECK(rows_are(column_scan(label(L_A), text_is, 3, all, true), "n10,20,5.0,s10;"));
    uint32_t full = store_dbl.iter_calls - start;
    const struct plan_scan_bound small = {.prop = 0, .op = PLAN_CMP_LT, .value = exec_test_int(&fixture, 4)};
    plan_ref first =
        exec_test_expr(&fixture, PLAN_EXPR_COMPARE, PLAN_CMP_LT, 0, 0, 2, exec_test_col(&fixture, 1), small.value);
    start = store_dbl.iter_calls;
    CN_CHECK(rows_are(column_scan_bound(label(L_A), first, 3, all, true, &small), "n1,2,0.5,-;"));
    CN_CHECK(store_dbl.iter_calls - start < full);
    start = store_dbl.iter_calls;
    CN_CHECK(rows_are(column_scan_bound(label(L_A), text_is, 3, all, true, &bound), "n10,20,5.0,s10;"));
    CN_CHECK(store_dbl.iter_calls - start < full);
    plan_ref both = exec_test_expr(&fixture, PLAN_EXPR_AND, 0, 0, 0, 2, below, text_is);
    start = store_dbl.iter_calls;
    CN_CHECK(rows_are(column_scan_bound(label(L_A), both, 3, all, true, &bound), "n10,20,5.0,s10;"));
    CN_CHECK(store_dbl.iter_calls - start < full);
    CN_CHECK(same_rows(column_scan(label(L_A), text_is, 3, all, true), column_scan(any_label(), text_is, 3, all, true),
                       &batches));
    plan_ref sum = exec_test_expr(&fixture, PLAN_EXPR_ARITH, PLAN_ARITH_ADD, 0, 0, 2, exec_test_col(&fixture, 1),
                                  exec_test_int(&fixture, INT64_MAX));
    plan_ref overflow =
        exec_test_expr(&fixture, PLAN_EXPR_COMPARE, PLAN_CMP_GT, 0, 0, 2, sum, exec_test_int(&fixture, 0));
    CN_CHECK(same_rows(column_scan(label(L_A), overflow, 3, all, true),
                       column_scan(any_label(), overflow, 3, all, true), &batches));
    CN_CHECK(same_rows(column_scan(label(L_A), below, 3, all, false), column_scan(any_label(), below, 3, all, false),
                       &batches));
}

/* Output batches that fill up and are handed on, with a predicate that fills some and empties others: each row comes
 * once. */
static void columns_resume_rows(int *failed)
{
    const uint64_t num[] = {K_NUM};
    plan_ref below = exec_test_expr(&fixture, PLAN_EXPR_COMPARE, PLAN_CMP_LT, 0, 0, 2, exec_test_col(&fixture, 1),
                                    exec_test_int(&fixture, 6000));
    uint32_t batches = 0;
    CN_CHECK(same_rows(column_scan(label(L_A), below, 1, num, true), column_scan(any_label(), below, 1, num, true),
                       &batches));
    CN_CHECK(batches > 1);
}

/* Column scans with one of their reads refused. A third of the nodes is outside the label, so a block of a property
 * ends within a block of the label's nodes. */
static void columns_refused(void *, uint32_t, int *failed)
{
    const uint64_t all[] = {K_NUM, K_FLT, K_TEXT};
    column_graph(200);
    for (uint64_t id = 3; id <= 200; id += 3) sd_node_labels(GRAPH, id, (const uint64_t[]){L_B}, 1);
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    fixture.ctx.txn = (struct txn *)(void *)&fake_txn;
    const struct plan_scan_bound bound = {.prop = 0, .op = PLAN_CMP_LT, .value = exec_test_int(&fixture, 300)};
    plan_ref below =
        exec_test_expr(&fixture, PLAN_EXPR_COMPARE, PLAN_CMP_LT, 0, 0, 2, exec_test_col(&fixture, 1), bound.value);
    const plan_ref plans[] = {column_scan(label(L_A), 0, 3, all, true), column_scan(label(L_A), below, 3, all, true),
                              column_scan_bound(label(L_A), below, 3, all, true, &bound)};
    for (uint32_t i = 0; i < 3; i++) {
        static char want[8192];
        uint32_t batches = 0;
        CN_CHECK(exec_test_rows(&fixture, plans[i], 40, want, sizeof want, &batches) == CN_OK && want[0] != 0);
        CN_CHECK(exec_test_refused(&fixture, plans[i], 40, want));
    }
    CN_CHECK(exec_test_close(&fixture));
}

CN_TEST(u_exec_scan_columns_refused)
{
    CN_CHECK(exec_test_start(&fixture, 0) == CN_OK);
    bool ok = exec_test_run(&fixture, columns_refused);
    exec_test_stop(&fixture);
    CN_CHECK(ok);
}

static void (*column_case)(int *failed);

static void column_body(void *, uint32_t, int *failed)
{
    column_graph(BIG);
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    fixture.ctx.txn = (struct txn *)(void *)&fake_txn;
    column_case(failed);
    CN_CHECK(exec_test_close(&fixture));
}

CN_TEST(u_exec_scan_columns)
{
    CN_CHECK(exec_test_start(&fixture, 0) == CN_OK);
    column_case = columns_plain;
    bool ok = exec_test_run(&fixture, column_body);
    exec_test_stop(&fixture);
    CN_CHECK(ok);
}

static void mixed_body(void *, uint32_t, int *failed)
{
    mixed_graph();
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    fixture.ctx.txn = (struct txn *)(void *)&fake_txn;
    columns_mixed(failed);
    CN_CHECK(exec_test_close(&fixture));
}

CN_TEST(u_exec_scan_columns_mixed)
{
    CN_CHECK(exec_test_start(&fixture, 0) == CN_OK);
    bool ok = exec_test_run(&fixture, mixed_body);
    // The string at every place around the end of the first batch (929 rows of a node and two FIXED8 columns), the
    // first row of the second among them: there the batch that ends before it is empty, and the cursors of the columns
    // read before it must go back.
    for (mixed_turn = 920; ok && mixed_turn <= 940; mixed_turn++) ok = exec_test_run(&fixture, mixed_body);
    mixed_turn = 1001;
    exec_test_stop(&fixture);
    CN_CHECK(ok);
}

CN_TEST(u_exec_scan_columns_kinds)
{
    CN_CHECK(exec_test_start(&fixture, 0) == CN_OK);
    column_case = columns_kinds;
    bool ok = exec_test_run(&fixture, column_body);
    exec_test_stop(&fixture);
    CN_CHECK(ok);
}

CN_TEST(u_exec_scan_columns_pred)
{
    CN_CHECK(exec_test_start(&fixture, 0) == CN_OK);
    column_case = columns_pred;
    bool ok = exec_test_run(&fixture, column_body);
    exec_test_stop(&fixture);
    CN_CHECK(ok);
}

CN_TEST(u_exec_scan_columns_resume)
{
    CN_CHECK(exec_test_start(&fixture, 0) == CN_OK);
    column_case = columns_resume_rows;
    bool ok = exec_test_run(&fixture, column_body);
    exec_test_stop(&fixture);
    CN_CHECK(ok);
}
