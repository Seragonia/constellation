/* The identity and scan rules of the graph model over a real delta, transaction manager and store: rel_id allocation
 * and element lookup, label and type scans against a reference model, and the type scan under racing deleters. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "store_internal.h"
#include "txn_test.h"

#include "cn_test.h"

enum : uint64_t { G = 100 };

static struct txn_test graph_test;

/* Commits of the bodies and of the interning task go one at a time, as ckpt's commit queue sends them. */
static atomic_flag commit_lock = ATOMIC_FLAG_INIT;

static cn_status publish_locked(struct txn_test *test, struct txn *txn)
{
    while (atomic_flag_test_and_set_explicit(&commit_lock, memory_order_acquire)) cn_test_yield();
    const cn_status status = txn_test_publish(test, txn);
    atomic_flag_clear_explicit(&commit_lock, memory_order_release);
    return status;
}

static cn_status test_commit(struct ckpt *ckpt, struct txn *txn, struct sch_wait_desc *)
{
    return publish_locked((struct txn_test *)(void *)ckpt, txn);
}

/* The sequences of the fixture are not atomic, and two workers that create relationships at once need ckpt's
 * guarantee. */
static _Atomic uint64_t seq_next[16];

static cn_status seq_take(struct ckpt *, uint16_t seq, uint64_t, uint64_t n, struct sch_wait_desc *, uint64_t *first)
{
    *first = atomic_fetch_add(&seq_next[seq], n);
    return CN_OK;
}

static void spin(const struct sch_wait_desc *wait)
{
    while (atomic_load_explicit(wait->word, memory_order_acquire) == wait->value) cn_test_yield();
}

static struct txn *begin_stmt(struct txn_test *test)
{
    struct txn *txn = nullptr;
    uint32_t stmt_no = 0;
    if (txn_begin(test->mgr, 0, nullptr, 0, &txn) != CN_OK) return nullptr;
    if (txn_stmt_begin(txn, true, &stmt_no) != CN_OK || store_stmt_open(txn, &test->b.ctx) != CN_OK) return nullptr;
    return txn;
}

static struct txn *begin_reader(struct txn_test *test)
{
    struct txn *txn = nullptr;
    return txn_begin(test->mgr, TXN_READ_ONLY, nullptr, 0, &txn) == CN_OK ? txn : nullptr;
}

static bool end_commit(struct txn_test *test, struct txn *txn)
{
    if (txn_stmt_end(txn, CN_OK) != CN_OK || publish_locked(test, txn) != CN_OK) return false;
    txn_end(txn);
    return true;
}

static cn_status intern_names(struct txn *txn, uint8_t kind, const val_ref *names, uint32_t n, uint64_t *ids)
{
    struct store_wstate wst = {0};
    struct sch_wait_desc wait = {0};
    cn_status status = CN_OK;
    while ((status = store_intern_n(txn, &wst, &wait, FMT_KS_NAMES, kind, 0, 0, names, n, ids)) == CN_WAIT) spin(&wait);
    return status;
}

static uint64_t name_id(struct txn *txn, uint8_t kind, const char *name)
{
    const val_ref val = {.tag = FMT_TAG_STRING, .u.s = {(const uint8_t *)name, (uint32_t)strlen(name)}};
    uint64_t id = 0;
    return intern_names(txn, kind, &val, 1, &id) == CN_OK ? id : 0;
}

static uint64_t set_id(struct txn *txn, const uint64_t *ids, uint32_t n)
{
    struct store_wstate wst = {0};
    struct sch_wait_desc wait = {0};
    uint64_t id = 0;
    cn_status status = CN_OK;
    while ((status = store_intern_set(txn, &wst, &wait, FMT_NAME_LABEL_SET, ids, n, &id)) == CN_WAIT) spin(&wait);
    return status == CN_OK ? id : 0;
}

static cn_status node_create(struct txn *txn, uint64_t label_set, uint64_t *node)
{
    struct store_wstate wst = {0};
    struct sch_wait_desc wait = {0};
    cn_status status = CN_OK;
    while ((status = store_node_create(txn, &wst, &wait, G, label_set, node)) == CN_WAIT) spin(&wait);
    return status;
}

static cn_status set_labels(struct txn *txn, uint64_t node, uint64_t label_set)
{
    struct store_wstate wst = {0};
    struct sch_wait_desc wait = {0};
    cn_status status = CN_OK;
    while ((status = store_node_set_labels(txn, &wst, &wait, G, node, label_set)) == CN_WAIT) spin(&wait);
    return status;
}

static cn_status node_delete(struct txn *txn, uint64_t node)
{
    struct store_wstate wst = {0};
    struct sch_wait_desc wait = {0};
    cn_status status = CN_OK;
    while ((status = store_node_delete(txn, &wst, &wait, G, node, true)) == CN_WAIT) spin(&wait);
    return status;
}

static cn_status relate(struct txn *txn, uint64_t src, uint64_t type, uint64_t dst, uint64_t *rel)
{
    struct store_wstate wst = {0};
    struct sch_wait_desc wait = {0};
    cn_status status = CN_OK;
    while ((status = store_rel_create(txn, &wst, &wait, G, src, type, dst, rel)) == CN_WAIT) spin(&wait);
    return status;
}

static cn_status unrelate(struct txn *txn, uint64_t src, uint64_t type, uint64_t dst, uint64_t rel)
{
    struct store_wstate wst = {0};
    struct sch_wait_desc wait = {0};
    cn_status status = CN_OK;
    while ((status = store_rel_delete(txn, &wst, &wait, G, src, type, dst, rel)) == CN_WAIT) spin(&wait);
    return status;
}

/* The default graph in a system transaction, as ckpt_create makes it, then graph G under the name "g". */
static bool graph_setup(struct txn_test *test)
{
    struct store_wstate wst = {0};
    struct sch_wait_desc wait = {0};
    const cn_slice dname = {(const uint8_t *)"default", 7}, gname = {(const uint8_t *)"g", 1};
    const struct base_src dsrc = base_src_slice(&dname), gsrc = base_src_slice(&gname);
    struct txn *sys = nullptr;
    uint32_t sys_stmt = 0;
    if (txn_system_begin(test->mgr, &sys) != CN_OK || txn_stmt_begin(sys, true, &sys_stmt) != CN_OK ||
        store_graph_create(sys, &wst, &wait, &dsrc, 1) != CN_OK || txn_stmt_end(sys, CN_OK) != CN_OK ||
        publish_locked(test, sys) != CN_OK)
        return false;
    txn_system_end(sys);
    memset(&wst, 0, sizeof wst);
    struct txn *txn = begin_stmt(test);
    if (txn == nullptr) return false;
    cn_status status = CN_OK;
    while ((status = store_graph_replace(txn, &wst, &wait, &gsrc, G)) == CN_WAIT) spin(&wait);
    return status == CN_OK && end_commit(test, txn);
}

static uint64_t be64(const uint8_t *ptr)
{
    uint64_t val = 0;
    for (uint32_t i = 0; i < 8; i++) val = val << 8 | ptr[i];
    return val;
}

/* Rows of one scan: the key columns after the graph, at most four. */
enum : uint32_t { ROWS_MAX = 8192 };
struct cols {
    uint64_t c[4];
};
static struct cols got[ROWS_MAX];
static struct store_iter iter;

/* The visible rows of tag whose key starts with lead[0..n) (lead[0] is the graph), in key order, into got. */
static cn_status scan(struct txn_test *test, struct txn *txn, uint16_t tag, const uint64_t *lead, uint32_t n,
                      uint32_t *n_rows)
{
    struct store_key low, high;
    store_key_ids(&low, tag, lead, n);
    uint64_t next[5];
    memcpy(next, lead, n * sizeof next[0]);
    next[n - 1]++;
    store_key_ids(&high, tag, next, n);
    const cn_slice end = n == 1 ? (cn_slice){nullptr, 0} : store_key_slice(&high);
    *n_rows = 0;
    CN_TRY(store_iter_open(&iter, txn, &test->b.ctx, tag, G, 0, store_key_slice(&low), end, nullptr));
    const struct store_rows *rows = nullptr;
    cn_status status = CN_OK;
    while (status == CN_OK && (status = store_iter_next_rows(&iter, &rows)) == CN_OK)
        for (uint32_t i = 0; i < rows->n && status == CN_OK; i++) {
            const cn_slice key = rows->row[i].key;
            const uint32_t cols = (uint32_t)(key.len - 10) / 8;
            if (key.len < 18 || (key.len - 10) % 8 != 0 || cols > 4 || *n_rows == ROWS_MAX) {
                status = CN_ERR_CORRUPT_PAGE;
                break;
            }
            struct cols *out = &got[(*n_rows)++];
            *out = (struct cols){0};
            for (uint32_t col = 0; col < cols; col++) out->c[col] = be64(key.ptr + 10 + (size_t)8 * col);
        }
    store_iter_close(&iter);
    return status == CN_EOF ? CN_OK : status;
}

static struct fmt_block block;

/* The same range read as packed blocks gives the key columns of got[0..n_rows), the rows that scan has just made. */
static bool blocks_equal(struct txn_test *test, struct txn *txn, uint16_t tag, const uint64_t *lead, uint32_t n,
                         uint32_t n_rows)
{
    struct store_key low, high;
    store_key_ids(&low, tag, lead, n);
    uint64_t next[5];
    memcpy(next, lead, n * sizeof next[0]);
    next[n - 1]++;
    store_key_ids(&high, tag, next, n);
    const cn_slice end = n == 1 ? (cn_slice){nullptr, 0} : store_key_slice(&high);
    if (store_iter_open(&iter, txn, &test->b.ctx, tag, G, 0, store_key_slice(&low), end, nullptr) != CN_OK)
        return false;
    uint32_t pos = 0;
    bool same = true;
    cn_status status = CN_OK;
    while (same && (status = store_iter_next_block(&iter, &block)) == CN_OK)
        for (uint32_t row = 0; row < block.n_rows && same; row++, pos++)
            for (uint32_t col = 0; col < block.key_cols && same; col++)
                same = pos < n_rows && block.columns[col][row] == got[pos].c[col];
    store_iter_close(&iter);
    return same && status == CN_EOF && pos == n_rows;
}

static int u64_cmp(const void *lhs, const void *rhs)
{
    const uint64_t left = *(const uint64_t *)lhs, right = *(const uint64_t *)rhs;
    return left < right ? -1 : left > right;
}

static int cols_cmp(const void *lhs, const void *rhs)
{
    const struct cols *left = lhs, *right = rhs;
    for (uint32_t i = 0; i < 4; i++)
        if (left->c[i] != right->c[i]) return left->c[i] < right->c[i] ? -1 : 1;
    return 0;
}

/* ---- u_model_rel_identity ---- */

enum : uint32_t { RACE_TXNS = 40, PER_TXN = 2, BULK_SIDE = 10, BULK_RELS = BULK_SIDE * BULK_SIDE };
enum : uint64_t { REL_SEQ_START = (1ull << 32) - 3 };

static uint64_t node_a, node_b, knows, bulk_type, bulk_first;
static uint64_t bulk_nodes[BULK_SIDE];
static uint64_t race_ids[2][RACE_TXNS * PER_TXN];
static uint64_t all_ids[ROWS_MAX];

/* The KS_TREEDIR rows and the owner publication that a checkpoint commit installs, as ckpt's leader would. */
static bool install_published(struct txn_test *test, struct txn *txn, uint64_t want)
{
    uint64_t owner = 0, n = 0;
    txn_tree_fn *tree = nullptr;
    void *ctx = nullptr;
    txn_publish_get(txn, &owner, &n, &tree, &ctx);
    if (owner == 0 || n != want) return false;
    for (uint64_t i = 0; i < n; i++) {
        uint16_t tag = 0;
        uint64_t graph = 0, index = 0;
        struct fmt_tree_ref ref;
        if (tree(ctx, i, &tag, &graph, &index, &ref) != CN_OK) return false;
        struct store_key key;
        store_key_treedir(&key, tag, graph, index);
        uint8_t val[64];
        base_wcursor out = {val, val + sizeof val};
        if (!fmt_tree_ref_encode(&ref, &out) ||
            bt_test_put(&test->b, &test->b.meta.tree, store_key_slice(&key), (cn_slice){val, (size_t)(out.p - val)},
                        BT_PUT_UPSERT) != CN_OK)
            return false;
    }
    return bt_test_publish_owner(&test->b, owner) == CN_OK;
}

static cn_status build_add(struct store_tree_build *build, uint16_t tag, const uint64_t *ids, uint32_t n,
                           cn_slice value)
{
    struct store_key key;
    store_key_ids(&key, tag, ids, n);
    struct sch_wait_desc wait = {0};
    cn_status status = CN_OK;
    while ((status = store_tree_build_add(build, &wait, store_key_slice(&key), value, false)) == CN_WAIT) spin(&wait);
    return status;
}

static cn_status build_end(struct store_tree_build *build, struct store_tree_ref *ref)
{
    struct sch_wait_desc wait = {0};
    cn_status status = CN_OK;
    while ((status = store_tree_build_end(build, &wait, ref)) == CN_WAIT) spin(&wait);
    return status;
}

/* A fast-path load of the relationships of graph G: the all-pairs graph of the bulk nodes, numbered in KS_OUT order
 * from one take of the rel_id sequence, written as base trees of KS_OUT, KS_IN and KS_RTYPE and published by the
 * commit. */
static bool bulk_load(struct txn_test *test)
{
    struct txn *txn = begin_stmt(test);
    struct sch_wait_desc wait = {0};
    if (txn == nullptr || txn_seq_take(txn, FMT_SEQ_REL_ID, G, BULK_RELS, &wait, &bulk_first) != CN_OK) return false;
    static struct store_tree_build out_tree, in_tree, rtype_tree;
    static struct store_tree_ref refs[3];
    static const uint8_t no_props[8] = {0};
    if (store_tree_build_open(txn, FMT_KS_OUT, G, 0, &out_tree) != CN_OK ||
        store_tree_build_open(txn, FMT_KS_IN, G, 0, &in_tree) != CN_OK ||
        store_tree_build_open(txn, FMT_KS_RTYPE, G, 0, &rtype_tree) != CN_OK)
        return false;
    // Ids come in KS_OUT order. KS_IN lists the same pairs by target.
    for (uint32_t src = 0; src < BULK_SIDE; src++)
        for (uint32_t dst = 0; dst < BULK_SIDE; dst++) {
            const uint64_t rel = bulk_first + (uint64_t)src * BULK_SIDE + dst;
            const uint64_t out_key[5] = {G, bulk_nodes[src], bulk_type, bulk_nodes[dst], rel};
            const uint64_t rtype_key[4] = {G, bulk_type, bulk_nodes[src], rel};
            if (build_add(&out_tree, FMT_KS_OUT, out_key, 5, (cn_slice){no_props, 8}) != CN_OK ||
                build_add(&rtype_tree, FMT_KS_RTYPE, rtype_key, 4, (cn_slice){nullptr, 0}) != CN_OK)
                return false;
        }
    for (uint32_t dst = 0; dst < BULK_SIDE; dst++)
        for (uint32_t src = 0; src < BULK_SIDE; src++) {
            const uint64_t in_key[5] = {G, bulk_nodes[dst], bulk_type, bulk_nodes[src],
                                        bulk_first + (uint64_t)src * BULK_SIDE + dst};
            if (build_add(&in_tree, FMT_KS_IN, in_key, 5, (cn_slice){nullptr, 0}) != CN_OK) return false;
        }
    return build_end(&out_tree, &refs[0]) == CN_OK && build_end(&in_tree, &refs[1]) == CN_OK &&
           build_end(&rtype_tree, &refs[2]) == CN_OK && refs[0].ref.n_entries == BULK_RELS &&
           store_tree_publish(txn, refs, 3) == CN_OK && install_published(test, txn, 3) && end_commit(test, txn);
}

/* How many KS_OUT rows of G, or of the range of src when src is not 0, carry rel_id. The columns of the last one go to
 * *hit. */
static uint32_t rel_hits(struct txn_test *test, struct txn *txn, uint64_t src, uint64_t rel_id, struct cols *hit)
{
    uint32_t n = 0, hits = 0;
    if (scan(test, txn, FMT_KS_OUT, (const uint64_t[]){G, src}, src == 0 ? 1 : 2, &n) != CN_OK) return UINT32_MAX;
    for (uint32_t i = 0; i < n; i++)
        if (got[i].c[3] == rel_id) hits++, *hit = got[i];
    return hits;
}

static cn_status type_seen(void *ctx, uint64_t label)
{
    *(uint64_t *)ctx = label;
    return CN_OK;
}

static void identity_setup(void *arg, uint32_t, int *failed)
{
    struct txn_test *test = arg;
    CN_CHECK(graph_setup(test));
    struct txn *txn = begin_stmt(test);
    CN_CHECK(txn != nullptr);
    knows = name_id(txn, FMT_NAME_RTYPE, "KNOWS");
    bulk_type = name_id(txn, FMT_NAME_RTYPE, "BULK");
    CN_CHECK(knows != 0 && bulk_type != 0);
    CN_CHECK(node_create(txn, 0, &node_a) == CN_OK && node_create(txn, 0, &node_b) == CN_OK);
    for (uint32_t i = 0; i < BULK_SIDE; i++) CN_CHECK(node_create(txn, 0, &bulk_nodes[i]) == CN_OK);
    // Parallel relationships and self-loops in one statement: every create takes its own id.
    uint64_t ids[6];
    for (uint32_t i = 0; i < 3; i++) CN_CHECK(relate(txn, node_a, knows, node_b, &ids[i]) == CN_OK);
    for (uint32_t i = 3; i < 5; i++) CN_CHECK(relate(txn, node_a, knows, node_a, &ids[i]) == CN_OK);
    CN_CHECK(relate(txn, node_b, knows, node_a, &ids[5]) == CN_OK);
    qsort(ids, 6, sizeof ids[0], u64_cmp);
    for (uint32_t i = 0; i < 6; i++) CN_CHECK(ids[i] >= REL_SEQ_START && (i == 0 || ids[i] != ids[i - 1]));
    CN_CHECK(end_commit(test, txn));

    // Two open transactions add the same parallel relationship. Neither waits for the other nor conflicts with it.
    struct txn *one = begin_stmt(test), *two = begin_stmt(test);
    CN_CHECK(one != nullptr && two != nullptr);
    uint64_t id_one = 0, id_two = 0;
    CN_CHECK(relate(one, node_a, knows, node_b, &id_one) == CN_OK);
    CN_CHECK(relate(two, node_a, knows, node_b, &id_two) == CN_OK);
    CN_CHECK(id_one != id_two && end_commit(test, two) && end_commit(test, one));
}

/* Two workers create parallel relationships at once, each in its own transactions. */
static void identity_race(void *arg, uint32_t index, int *failed)
{
    struct txn_test *test = arg;
    for (uint32_t round = 0; round < RACE_TXNS; round++) {
        struct txn *txn = begin_stmt(test);
        CN_CHECK(txn != nullptr);
        for (uint32_t i = 0; i < PER_TXN; i++)
            CN_CHECK(relate(txn, node_a, knows, node_b, &race_ids[index][round * PER_TXN + i]) == CN_OK);
        CN_CHECK(end_commit(test, txn));
    }
}

static void identity_check(void *arg, uint32_t, int *failed)
{
    struct txn_test *test = arg;
    CN_CHECK(bulk_load(test));
    struct txn *txn = begin_stmt(test);
    CN_CHECK(txn != nullptr);
    // The bulk ids and those of later inserts beside a bulk relationship never meet.
    uint64_t later = 0;
    CN_CHECK(relate(txn, bulk_nodes[0], bulk_type, bulk_nodes[1], &later) == CN_OK);
    CN_CHECK(later >= bulk_first + BULK_RELS);
    const uint32_t delta_rels = 6 + 2 + 2 * RACE_TXNS * PER_TXN + 1, total = delta_rels + BULK_RELS;
    uint32_t n = 0;
    CN_CHECK(scan(test, txn, FMT_KS_OUT, (const uint64_t[]){G}, 1, &n) == CN_OK && n == total);
    for (uint32_t i = 0; i < n; i++) all_ids[i] = got[i].c[3];
    qsort(all_ids, n, sizeof all_ids[0], u64_cmp);
    for (uint32_t i = 1; i < n; i++) CN_CHECK(all_ids[i] != all_ids[i - 1]);
    // The id of each racing create is one of them, and KS_IN and KS_RTYPE hold every relationship once too.
    for (uint32_t worker = 0; worker < 2; worker++)
        for (uint32_t i = 0; i < RACE_TXNS * PER_TXN; i++)
            CN_CHECK(bsearch(&race_ids[worker][i], all_ids, n, sizeof all_ids[0], u64_cmp) != nullptr);
    CN_CHECK(scan(test, txn, FMT_KS_IN, (const uint64_t[]){G}, 1, &n) == CN_OK && n == total);
    CN_CHECK(scan(test, txn, FMT_KS_RTYPE, (const uint64_t[]){G}, 1, &n) == CN_OK && n == total);

    // An id finds its relationship once, over the whole graph or in the range of its source. The key of the element id
    // is one point read of KS_OUT, from the base tree or the delta.
    const struct cols want[3] = {{{bulk_nodes[2], bulk_type, bulk_nodes[7], bulk_first + 27}},
                                 {{bulk_nodes[0], bulk_type, bulk_nodes[1], later}},
                                 {{node_a, knows, node_b, race_ids[1][5]}}};
    for (uint32_t i = 0; i < 3; i++) {
        struct cols hit = {0};
        CN_CHECK(rel_hits(test, txn, 0, want[i].c[3], &hit) == 1 && cols_cmp(&hit, &want[i]) == 0);
        CN_CHECK(rel_hits(test, txn, want[i].c[0], want[i].c[3], &hit) == 1 && cols_cmp(&hit, &want[i]) == 0);
        struct store_owner owner = {.kind = FMT_TAG_RELATIONSHIP,
                                    .graph = G,
                                    .node = want[i].c[0],
                                    .type = want[i].c[1],
                                    .dst = want[i].c[2],
                                    .rel_id = want[i].c[3]};
        bool found = false;
        uint64_t props = 1, type = 0;
        CN_CHECK(store_rel_props(txn, &owner, &found, &props) == CN_OK && found && props == 0);
        CN_CHECK(store_element_labels(txn, &owner, type_seen, &type) == CN_OK && type == want[i].c[1]);
        // The same parts with another rel_id, or the id with another end, name nothing.
        owner.rel_id = all_ids[n - 1] + 1;
        CN_CHECK(store_rel_props(txn, &owner, &found, &props) == CN_OK && !found);
        owner.rel_id = want[i].c[3];
        owner.dst = node_a == want[i].c[2] ? node_b : node_a;
        CN_CHECK(store_rel_props(txn, &owner, &found, &props) == CN_OK && !found);
        CN_CHECK(store_element_labels(txn, &owner, type_seen, &type) == CN_ERR_ENTITY_NOT_FOUND);
    }
    CN_CHECK(end_commit(test, txn));

    // The id of a deleted relationship is never handed out again.
    txn = begin_stmt(test);
    CN_CHECK(txn != nullptr);
    CN_CHECK(unrelate(txn, bulk_nodes[0], bulk_type, bulk_nodes[1], later) == CN_OK);
    struct cols hit = {0};
    CN_CHECK(rel_hits(test, txn, 0, later, &hit) == 0);
    uint64_t again = 0;
    CN_CHECK(relate(txn, bulk_nodes[0], bulk_type, bulk_nodes[1], &again) == CN_OK && again > later);
    CN_CHECK(end_commit(test, txn));
}

/* Starts the fixture with workers for the bodies and the interning task. */
static bool graph_start(struct txn_test *test, uint32_t workers, struct store **store)
{
    if (txn_test_start_n(test, workers, 0) != CN_OK) return false;
    for (uint32_t i = 0; i < 16; i++) atomic_store(&seq_next[i], 1);
    atomic_store(&seq_next[FMT_SEQ_REL_ID], REL_SEQ_START);
    const uint8_t key[FMT_KEY_HASH_BYTES] = {5, 6, 7};
    if (store_open(test->b.s.base.runtime, test->mgr, key, 4, 64, store) != CN_OK) return false;
    test->env.store = *store;
    test->env.commit = test_commit;
    test->env.stmt_clear = store_stmt_clear;
    test->env.seq_take = seq_take;
    return store_start(*store) == CN_OK;
}

/* Parallel relationships, self-loops, inserts racing in two open transactions and on two workers, a bulk-loaded graph
 * and later inserts all get distinct rel_ids, and an id or an element id finds its one relationship. */
CN_TEST(u_model_rel_identity)
{
    struct txn_test *test = &graph_test;
    struct store *store = nullptr;
    CN_CHECK(graph_start(test, 3, &store));
    CN_CHECK(buf_test_run(&test->b.s.base, 1, identity_setup, test));
    CN_CHECK(buf_test_run(&test->b.s.base, 2, identity_race, test));
    CN_CHECK(buf_test_run(&test->b.s.base, 1, identity_check, test));
    store_close(store);
    txn_test_stop(test);
}

/* ---- u_model_label_scan_equiv ---- */

enum : uint32_t {
    NODES = 3000,
    LABELS = 14,
    CLUSTERS = 4,
    TYPES = 200,
    INIT_RELS = 3000,
    RELS_MAX = 6000,
    ROUNDS = 12,
    OPS = 40,
    CHUNK = 500,
};

struct mrel {
    uint32_t src, dst, type; /* model indices */
    uint64_t id;
};
/* One state of the graph. The endpoints and ids of the relationships live in rels, which only grows. */
struct model {
    uint16_t mask[NODES + 1];
    bool node_alive[NODES + 1];
    bool rel_alive[RELS_MAX];
    uint32_t n_rels;
};
struct snap {
    struct txn *txn;
    struct model model;
};

static uint64_t node_ids[NODES + 1], label_ids[LABELS], type_ids[TYPES];
static uint64_t set_ids[1u << LABELS];
static struct mrel rels[RELS_MAX];
static struct model work, saved;
static struct snap snaps[ROUNDS + 1];
static struct cols ref_rows[ROWS_MAX];
static uint64_t rng = 0x9E3779B97F4A7C15ull;

static uint32_t rand_below(uint32_t n)
{
    rng = rng * 6364136223846793005ull + 1442695040888963407ull;
    return (uint32_t)((rng >> 33) % n);
}

/* Each node has one clustered label (a contiguous id range) and a scattered mix of ten others. Three nodes share a set,
 * so the 3,000 nodes hold 1,000 distinct sets. */
static uint16_t initial_mask(uint32_t node)
{
    const uint32_t set = (node - 1) / 3, cluster = set / 250, rest = set % 250;
    return (uint16_t)(1u << cluster | ((rest * 97 + 13) & 1023) << CLUSTERS);
}

static uint64_t label_set(struct txn *txn, uint16_t mask)
{
    if (mask == 0 || set_ids[mask] != 0) return set_ids[mask];
    uint64_t ids[LABELS] = {0};
    uint32_t n = 0;
    for (uint32_t label = 0; label < LABELS; label++)
        if ((mask >> label & 1) != 0) ids[n++] = label_ids[label];
    set_ids[mask] = set_id(txn, ids, n);
    return set_ids[mask];
}

/* The label scans, the type scans and the whole-graph scans of KS_RTYPE, KS_OUT and KS_IN at the view of txn equal
 * model, as rows and, for the keyspaces without a value, as packed blocks. */
static bool scans_equal(struct txn_test *test, struct txn *txn, const struct model *model)
{
    uint32_t n = 0, n_want = 0;
    for (uint32_t label = 0; label < LABELS; label++) {
        if (scan(test, txn, FMT_KS_LABEL, (const uint64_t[]){G, label_ids[label]}, 2, &n) != CN_OK) return false;
        n_want = 0;
        for (uint32_t i = 1; i <= NODES; i++)
            if (model->node_alive[i] && (model->mask[i] >> label & 1) != 0) ref_rows[n_want++].c[0] = node_ids[i];
        if (n != n_want) return false;
        for (uint32_t i = 0; i < n; i++)
            if (got[i].c[0] != label_ids[label] || got[i].c[1] != ref_rows[i].c[0]) return false;
        if (!blocks_equal(test, txn, FMT_KS_LABEL, (const uint64_t[]){G, label_ids[label]}, 2, n)) return false;
    }
    // KS_RTYPE order: type, source, rel_id.
    n_want = 0;
    for (uint32_t rel = 0; rel < model->n_rels; rel++)
        if (model->rel_alive[rel])
            ref_rows[n_want++] = (struct cols){{type_ids[rels[rel].type], node_ids[rels[rel].src], rels[rel].id}};
    qsort(ref_rows, n_want, sizeof ref_rows[0], cols_cmp);
    if (scan(test, txn, FMT_KS_RTYPE, (const uint64_t[]){G}, 1, &n) != CN_OK || n != n_want) return false;
    for (uint32_t i = 0; i < n; i++)
        if (cols_cmp(&got[i], &ref_rows[i]) != 0) return false;
    if (!blocks_equal(test, txn, FMT_KS_RTYPE, (const uint64_t[]){G}, 1, n)) return false;
    uint32_t pos = 0;
    for (uint32_t type = 0; type < TYPES; type++) {
        if (scan(test, txn, FMT_KS_RTYPE, (const uint64_t[]){G, type_ids[type]}, 2, &n) != CN_OK) return false;
        for (uint32_t i = 0; i < n; i++, pos++)
            if (pos == n_want || cols_cmp(&got[i], &ref_rows[pos]) != 0) return false;
    }
    if (pos != n_want) return false;
    n_want = 0;
    for (uint32_t rel = 0; rel < model->n_rels; rel++)
        if (model->rel_alive[rel])
            ref_rows[n_want++] = (struct cols){
                {node_ids[rels[rel].src], type_ids[rels[rel].type], node_ids[rels[rel].dst], rels[rel].id}};
    qsort(ref_rows, n_want, sizeof ref_rows[0], cols_cmp);
    if (scan(test, txn, FMT_KS_OUT, (const uint64_t[]){G}, 1, &n) != CN_OK || n != n_want) return false;
    for (uint32_t i = 0; i < n; i++)
        if (cols_cmp(&got[i], &ref_rows[i]) != 0) return false;
    // KS_IN order: target, type, source, rel_id.
    n_want = 0;
    for (uint32_t rel = 0; rel < model->n_rels; rel++)
        if (model->rel_alive[rel])
            ref_rows[n_want++] = (struct cols){
                {node_ids[rels[rel].dst], type_ids[rels[rel].type], node_ids[rels[rel].src], rels[rel].id}};
    qsort(ref_rows, n_want, sizeof ref_rows[0], cols_cmp);
    if (scan(test, txn, FMT_KS_IN, (const uint64_t[]){G}, 1, &n) != CN_OK || n != n_want) return false;
    for (uint32_t i = 0; i < n; i++)
        if (cols_cmp(&got[i], &ref_rows[i]) != 0) return false;
    return blocks_equal(test, txn, FMT_KS_IN, (const uint64_t[]){G}, 1, n);
}

static uint32_t alive_node(const struct model *model)
{
    for (;;) {
        const uint32_t node = 1 + rand_below(NODES);
        if (model->node_alive[node]) return node;
    }
}

static bool add_rel(struct txn *txn, struct model *model, uint32_t src, uint32_t type, uint32_t dst)
{
    struct mrel *rel = &rels[model->n_rels];
    *rel = (struct mrel){src, dst, type, 0};
    if (model->n_rels == RELS_MAX || relate(txn, node_ids[src], type_ids[type], node_ids[dst], &rel->id) != CN_OK)
        return false;
    model->rel_alive[model->n_rels++] = true;
    return true;
}

static bool drop_rel(struct txn *txn, struct model *model, uint32_t rel)
{
    model->rel_alive[rel] = false;
    return unrelate(txn, node_ids[rels[rel].src], type_ids[rels[rel].type], node_ids[rels[rel].dst], rels[rel].id) ==
           CN_OK;
}

/* A relationship that is the last of its type from its source, or RELS_MAX when none is left. */
static uint32_t last_of_type(const struct model *model)
{
    const uint32_t start = rand_below(model->n_rels);
    for (uint32_t step = 0; step < model->n_rels; step++) {
        const uint32_t rel = (start + step) % model->n_rels;
        if (!model->rel_alive[rel]) continue;
        uint32_t same = 0;
        for (uint32_t other = 0; other < model->n_rels; other++)
            same += model->rel_alive[other] && rels[other].src == rels[rel].src && rels[other].type == rels[rel].type;
        if (same == 1) return rel;
    }
    return RELS_MAX;
}

/* One random change of the round: SET n:L, REMOVE n:L, the last relationship of a type from a node deleted, a new
 * relationship, or a node deleted with its relationships. */
static bool random_op(struct txn *txn, struct model *model)
{
    const uint32_t kind = rand_below(10), node = alive_node(model);
    if (kind < 4) {
        const uint32_t label = rand_below(LABELS);
        const bool add = kind < 3;
        const uint16_t mask =
            add ? (uint16_t)(model->mask[node] | 1u << label) : (uint16_t)(model->mask[node] & ~(1u << label));
        model->mask[node] = mask;
        const uint64_t set = label_set(txn, mask);
        return (mask == 0 || set != 0) && set_labels(txn, node_ids[node], set) == CN_OK;
    }
    if (kind < 6) {
        const uint32_t rel = last_of_type(model);
        return rel == RELS_MAX || drop_rel(txn, model, rel);
    }
    if (kind < 9) return add_rel(txn, model, node, rand_below(TYPES), alive_node(model));
    model->node_alive[node] = false;
    for (uint32_t rel = 0; rel < model->n_rels; rel++)
        if (rels[rel].src == node || rels[rel].dst == node) model->rel_alive[rel] = false;
    return node_delete(txn, node_ids[node]) == CN_OK;
}

static void scan_build(struct txn_test *test, int *failed)
{
    struct txn *txn = begin_stmt(test);
    CN_CHECK(txn != nullptr);
    static val_ref names[TYPES];
    static char text[TYPES][8];
    for (uint32_t i = 0; i < TYPES; i++) {
        const uint32_t len = (uint32_t)snprintf(text[i], sizeof text[i], "T%u", i);
        names[i] = (val_ref){.tag = FMT_TAG_STRING, .u.s = {(const uint8_t *)text[i], len}};
    }
    CN_CHECK(intern_names(txn, FMT_NAME_RTYPE, names, TYPES, type_ids) == CN_OK);
    for (uint32_t i = 0; i < LABELS; i++) {
        const uint32_t len = (uint32_t)snprintf(text[i], sizeof text[i], "L%u", i);
        names[i] = (val_ref){.tag = FMT_TAG_STRING, .u.s = {(const uint8_t *)text[i], len}};
    }
    CN_CHECK(intern_names(txn, FMT_NAME_LABEL, names, LABELS, label_ids) == CN_OK);
    // New ids come in submission order, so the labels of a mask are already ascending.
    for (uint32_t i = 1; i < LABELS; i++) CN_CHECK(label_ids[i] > label_ids[i - 1]);
    for (uint32_t i = 1; i <= NODES; i++) {
        work.mask[i] = initial_mask(i);
        const uint64_t set = label_set(txn, work.mask[i]);
        CN_CHECK(set != 0 && node_create(txn, set, &node_ids[i]) == CN_OK);
        work.node_alive[i] = true;
        if (i % CHUNK == 0) {
            CN_CHECK(end_commit(test, txn));
            txn = begin_stmt(test);
            CN_CHECK(txn != nullptr);
        }
    }
    // A tenth of the relationships leave ten nodes with groups of one type, and the rest spread over all types.
    for (uint32_t k = 0; k < INIT_RELS; k++) {
        const bool grouped = k < INIT_RELS / 10;
        const uint32_t src = grouped ? 1 + k % 10 : 1 + (k * 7919) % NODES;
        CN_CHECK(add_rel(txn, &work, src, grouped ? k % 20 : k % TYPES, 1 + (k * 104729 + 17) % NODES));
        if ((k + 1) % CHUNK == 0) {
            CN_CHECK(end_commit(test, txn));
            txn = begin_stmt(test);
            CN_CHECK(txn != nullptr);
        }
    }
    CN_CHECK(end_commit(test, txn));
    uint32_t sets = 0;
    for (uint32_t mask = 0; mask < (1u << LABELS); mask++) sets += set_ids[mask] != 0;
    CN_CHECK(sets == 1000);
}

static void scan_body(void *arg, uint32_t, int *failed)
{
    struct txn_test *test = arg;
    CN_CHECK(graph_setup(test));
    memset(set_ids, 0, sizeof set_ids);
    memset(&work, 0, sizeof work);
    scan_build(test, failed);
    if (*failed) return;
    snaps[0].txn = begin_reader(test);
    snaps[0].model = work;
    CN_CHECK(snaps[0].txn != nullptr && scans_equal(test, snaps[0].txn, &work));
    for (uint32_t round = 1; round <= ROUNDS; round++) {
        saved = work;
        struct txn *txn = begin_stmt(test);
        CN_CHECK(txn != nullptr);
        for (uint32_t op = 0; op < OPS; op++) CN_CHECK(random_op(txn, &work));
        // The writer sees its own changes, and an older snapshot still sees what it saw.
        CN_CHECK(scans_equal(test, txn, &work));
        CN_CHECK(scans_equal(test, snaps[round - 1].txn, &snaps[round - 1].model));
        if (round % 4 == 2) {
            txn_rollback(txn);
            work = saved;
        } else {
            CN_CHECK(end_commit(test, txn));
        }
        snaps[round].txn = begin_reader(test);
        snaps[round].model = work;
        CN_CHECK(snaps[round].txn != nullptr && scans_equal(test, snaps[round].txn, &work));
    }
    for (uint32_t round = 0; round <= ROUNDS; round++) {
        CN_CHECK(scans_equal(test, snaps[round].txn, &snaps[round].model));
        txn_rollback(snaps[round].txn);
    }
}

/* Label scans of KS_LABEL and type scans of KS_RTYPE equal a reference model over 1,000 label sets with clustered and
 * scattered labels and 200 relationship types, through SET and REMOVE of labels, deletes of a node's last relationship
 * of a type and node deletes, at the writer's view and at every snapshot kept open, an aborted round included. */
CN_TEST(u_model_label_scan_equiv)
{
    struct txn_test *test = &graph_test;
    struct store *store = nullptr;
    CN_CHECK(graph_start(test, 2, &store));
    CN_CHECK(buf_test_run(&test->b.s.base, 1, scan_body, test));
    store_close(store);
    txn_test_stop(test);
}

/* ---- u_model_label_type_race ---- */

enum : uint32_t { EVENTS = 6, ORDERS = 90 };

static uint8_t orders[ORDERS][EVENTS];

/* Every order of the six events (install, then commit, of three transactions) that keeps each install before its
 * commit. */
static uint32_t orders_fill(void)
{
    uint32_t n = 0;
    uint8_t events[EVENTS] = {0, 1, 2, 3, 4, 5};
    // Heap's algorithm, iteratively: event 2w is the install of writer w, and 2w + 1 is its commit.
    uint32_t counter[EVENTS] = {0};
    for (uint32_t level = 0;;) {
        bool ok = true;
        uint8_t pos[EVENTS];
        for (uint32_t event = 0; event < EVENTS; event++) pos[events[event]] = (uint8_t)event;
        for (uint32_t writer = 0; writer < 3; writer++)
            ok = ok && pos[(size_t)2 * writer] < pos[(size_t)2 * writer + 1];
        if (ok && n < ORDERS) memcpy(orders[n], events, EVENTS);
        n += ok;
        while (level < EVENTS && counter[level] >= level) counter[level++] = 0;
        if (level == EVENTS) break;
        const uint32_t swap = level % 2 == 0 ? 0 : counter[level];
        const uint8_t moved = events[swap];
        events[swap] = events[level];
        events[level] = moved;
        counter[level]++;
        level = 0;
    }
    return n;
}

/* The type scan of type at the view of txn lists node once per relationship, exactly as KS_OUT holds want visible
 * relationships of type from node. want is what the events so far leave visible. */
static bool type_scan_is(struct txn_test *test, struct txn *txn, uint64_t type, uint64_t node, uint32_t want)
{
    uint32_t n = 0;
    if (scan(test, txn, FMT_KS_RTYPE, (const uint64_t[]){G, type}, 2, &n) != CN_OK || n != want) return false;
    for (uint32_t i = 0; i < n; i++)
        if (got[i].c[0] != type || got[i].c[1] != node) return false;
    return scan(test, txn, FMT_KS_OUT, (const uint64_t[]){G, node, type}, 3, &n) == CN_OK && n == want;
}

static void race_body(void *arg, uint32_t, int *failed)
{
    struct txn_test *test = arg;
    CN_CHECK(graph_setup(test));
    CN_CHECK(orders_fill() == ORDERS);
    struct txn *txn = begin_stmt(test);
    CN_CHECK(txn != nullptr);
    static val_ref names[ORDERS];
    static char text[ORDERS][8];
    static uint64_t types[ORDERS];
    for (uint32_t i = 0; i < ORDERS; i++) {
        const uint32_t len = (uint32_t)snprintf(text[i], sizeof text[i], "t%u", i);
        names[i] = (val_ref){.tag = FMT_TAG_STRING, .u.s = {(const uint8_t *)text[i], len}};
    }
    CN_CHECK(intern_names(txn, FMT_NAME_RTYPE, names, ORDERS, types) == CN_OK);
    uint64_t node = 0, ends[3] = {0};
    CN_CHECK(node_create(txn, 0, &node) == CN_OK);
    for (uint32_t i = 0; i < 3; i++) CN_CHECK(node_create(txn, 0, &ends[i]) == CN_OK);
    CN_CHECK(end_commit(test, txn));
    for (uint32_t order = 0; order < ORDERS; order++) {
        const uint64_t type = types[order];
        uint64_t rel[3] = {0};
        txn = begin_stmt(test);
        CN_CHECK(txn != nullptr);
        CN_CHECK(relate(txn, node, type, ends[0], &rel[0]) == CN_OK &&
                 relate(txn, node, type, ends[1], &rel[1]) == CN_OK);
        CN_CHECK(end_commit(test, txn));
        // Writers 0 and 1 delete the two relationships, and writer 2 creates a third. All begin before any event.
        struct txn *writer[3];
        bool installed[3] = {false}, committed[3] = {false};
        for (uint32_t who = 0; who < 3; who++) {
            writer[who] = begin_stmt(test);
            CN_CHECK(writer[who] != nullptr);
        }
        for (uint32_t event = 0; event < EVENTS; event++) {
            const uint32_t who = orders[order][event] / 2;
            if (orders[order][event] % 2 == 0) {
                const cn_status status = who < 2 ? unrelate(writer[who], node, type, ends[who], rel[who])
                                                 : relate(writer[who], node, type, ends[2], &rel[2]);
                CN_CHECK(status == CN_OK && txn_stmt_end(writer[who], status) == CN_OK);
                installed[who] = true;
            } else {
                CN_CHECK(publish_locked(test, writer[who]) == CN_OK);
                txn_end(writer[who]);
                committed[who] = true;
            }
            struct txn *reader = begin_reader(test);
            CN_CHECK(reader != nullptr);
            const uint32_t now = !committed[0] + !committed[1] + committed[2];
            CN_CHECK(type_scan_is(test, reader, type, node, now));
            txn_rollback(reader);
            // A writer still open sees only the start state and its own change.
            for (uint32_t other = 0; other < 3; other++)
                if (!committed[other])
                    CN_CHECK(
                        type_scan_is(test, writer[other], type, node, installed[other] ? (other == 2 ? 3u : 1u) : 2u));
        }
        CN_CHECK(rel[2] != rel[0] && rel[2] != rel[1]);
    }
}

/* Two transactions delete the last two relationships of a type from v while a third creates one, in all 90 orders of
 * their installs and commits. The type scan lists v exactly when a relationship of the type from v is visible, at a new
 * snapshot and in each open writer, and no writer conflicts. */
CN_TEST(u_model_label_type_race)
{
    struct txn_test *test = &graph_test;
    struct store *store = nullptr;
    CN_CHECK(graph_start(test, 2, &store));
    CN_CHECK(buf_test_run(&test->b.s.base, 1, race_body, test));
    store_close(store);
    txn_test_stop(test);
}
