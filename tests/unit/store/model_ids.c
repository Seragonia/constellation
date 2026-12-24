/* Ids at their limits and past 2^32, counters summed once and without guards, and reads across a fold, over the real
 * delta, transaction manager and store. */
#include <string.h>

#include "store_internal.h"
#include "txn_test.h"

#include "cn_test.h"

enum : uint64_t { G = 100, ID_TOP = 1ull << 63, PAST_32 = (1ull << 32) + 5, BIG_G = (1ull << 32) + 9 };

static struct txn_test ids_test;
static _Atomic uint32_t commit_lock;

static void lock_commits(void)
{
    uint32_t free = 0;
    while (!atomic_compare_exchange_weak_explicit(&commit_lock, &free, 1, memory_order_acquire, memory_order_relaxed)) {
        free = 0;
        cn_test_yield();
    }
}

static void unlock_commits(void)
{
    atomic_store_explicit(&commit_lock, 0, memory_order_release);
}

/* The stand-in for ckpt's commit leader, which runs one group at a time. */
static cn_status test_commit(struct ckpt *ckpt, struct txn *txn, struct sch_wait_desc *)
{
    lock_commits();
    cn_status status = txn_test_publish((struct txn_test *)(void *)ckpt, txn);
    unlock_commits();
    return status;
}

/* The sequences of the fixture, with the bound of ckpt_seq_take: nothing past 2^63 - 1, and a refused take moves
 * nothing. */
static cn_status seq_take(struct ckpt *ckpt, uint16_t seq, uint64_t graph, uint64_t n, struct sch_wait_desc *wait,
                          uint64_t *first)
{
    const struct txn_test *test = (const struct txn_test *)(void *)ckpt;
    if (n > ID_TOP - test->seq_next[seq]) return CN_ERR_ID_SPACE;
    return txn_test_seq_take(ckpt, seq, graph, n, wait, first);
}

/* A body runs in one turn, so it waits for the interning task, on another worker, by spinning. */
static void spin(const struct sch_wait_desc *wait)
{
    while (atomic_load_explicit(wait->word, memory_order_acquire) == wait->value) cn_test_yield();
}

static bool stmt_open(struct txn_test *test, struct txn *txn)
{
    uint32_t stmt_no = 0;
    return txn_stmt_begin(txn, true, &stmt_no) == CN_OK && store_stmt_open(txn, &test->b.ctx) == CN_OK;
}

static struct txn *begin_stmt(struct txn_test *test)
{
    struct txn *txn = nullptr;
    if (txn_begin(test->mgr, 0, nullptr, 1, &txn) != CN_OK) return nullptr;
    return stmt_open(test, txn) ? txn : nullptr;
}

static bool end_commit(struct txn_test *test, struct txn *txn)
{
    if (txn_stmt_end(txn, CN_OK) != CN_OK) return false;
    lock_commits();
    cn_status status = txn_test_commit(test, txn);
    unlock_commits();
    return status == CN_OK;
}

static bool start(struct txn_test *test, uint32_t workers, struct store **store)
{
    const uint8_t key[FMT_KEY_HASH_BYTES] = {7, 8, 9};
    if (txn_test_start_n(test, workers, 0) != CN_OK) return false;
    if (store_open(test->b.s.base.runtime, test->mgr, key, 4, 64, store) != CN_OK) return false;
    if (store_start(*store) != CN_OK) return false;
    test->env.store = *store;
    test->env.commit = test_commit;
    test->env.stmt_clear = store_stmt_clear;
    test->env.seq_take = seq_take;
    return true;
}

static void stop(struct txn_test *test, struct store *store)
{
    store_close(store);
    txn_test_stop(test);
}

static cn_status name_status(struct txn *txn, uint8_t kind, const char *name, uint64_t *id)
{
    struct store_wstate wst = {0};
    struct sch_wait_desc wait = {0};
    const val_ref val = {.tag = FMT_TAG_STRING, .u.s = {(const uint8_t *)name, (uint32_t)strlen(name)}};
    cn_status status = CN_OK;
    while ((status = store_intern_n(txn, &wst, &wait, FMT_KS_NAMES, kind, 0, 0, &val, 1, id)) == CN_WAIT) spin(&wait);
    return status;
}

static uint64_t name_id(struct txn *txn, uint8_t kind, const char *name)
{
    uint64_t id = 0;
    return name_status(txn, kind, name, &id) == CN_OK ? id : 0;
}

static cn_status set_status(struct txn *txn, const uint64_t *ids, uint32_t n, uint64_t *id)
{
    struct store_wstate wst = {0};
    struct sch_wait_desc wait = {0};
    cn_status status = CN_OK;
    while ((status = store_intern_set(txn, &wst, &wait, FMT_NAME_LABEL_SET, ids, n, id)) == CN_WAIT) spin(&wait);
    return status;
}

static uint64_t set_id(struct txn *txn, const uint64_t *ids, uint32_t n)
{
    uint64_t id = 0;
    return set_status(txn, ids, n, &id) == CN_OK ? id : 0;
}

static cn_status node_create(struct txn *txn, uint64_t graph, uint64_t label_set, uint64_t *node)
{
    struct store_wstate wst = {0};
    struct sch_wait_desc wait = {0};
    return store_node_create(txn, &wst, &wait, graph, label_set, node);
}

static cn_status rel_create(struct txn *txn, uint64_t graph, uint64_t src, uint64_t type, uint64_t dst, uint64_t *rel)
{
    struct store_wstate wst = {0};
    struct sch_wait_desc wait = {0};
    return store_rel_create(txn, &wst, &wait, graph, src, type, dst, rel);
}

static cn_status prop_set(struct txn *txn, const struct store_owner *owner, uint64_t prop, const val_ref *value)
{
    struct store_wstate wst = {0};
    struct sch_wait_desc wait = {0};
    cn_status status = CN_OK;
    while ((status = store_prop_set(txn, &wst, &wait, owner, prop, value)) == CN_WAIT) spin(&wait);
    return status;
}

static int64_t stat(struct txn *txn, uint64_t graph, uint8_t stat, uint64_t first, uint64_t second)
{
    int64_t val = -1;
    return store_stat_read(txn, graph, stat, (const uint64_t[]){first, second, 0}, &val) == CN_OK ? val : -1;
}

static bool make_graph(struct txn_test *test, uint64_t graph)
{
    struct txn *txn = begin_stmt(test);
    if (txn == nullptr) return false;
    const cn_slice name = {(const uint8_t *)"g", 1};
    const struct base_src src = base_src_slice(&name);
    struct store_wstate wst = {0};
    struct sch_wait_desc wait = {0};
    cn_status status = CN_OK;
    while ((status = store_graph_replace(txn, &wst, &wait, &src, graph)) == CN_WAIT) spin(&wait);
    return status == CN_OK && end_commit(test, txn);
}

static uint64_t delta_entries(const struct txn_test *test)
{
    return test->mgr->delta.ref.n_entries;
}

/* A statement refused with want left the delta as it was. Its end gives the refusal back, and the transaction rolls
 * back. */
static bool refused_whole(const struct txn_test *test, struct txn *txn, cn_status got, cn_status want, uint64_t entries)
{
    const bool ok = got == want && delta_entries(test) == entries && txn_stmt_end(txn, got) == got;
    txn_rollback(txn);
    return ok;
}

/* ---- ids at 2^63 ---- */

static void near_body(void *arg, uint32_t, int *failed)
{
    struct txn_test *test = arg;
    CN_CHECK(make_graph(test, G));
    struct txn *txn = begin_stmt(test);
    CN_CHECK(txn != nullptr);
    const uint64_t person = name_id(txn, FMT_NAME_LABEL, "Person"), knows = name_id(txn, FMT_NAME_RTYPE, "KNOWS");
    CN_CHECK(person != 0 && knows != 0 && end_commit(test, txn));

    test->seq_next[FMT_SEQ_NODE] = test->seq_next[FMT_SEQ_REL_ID] = test->seq_next[FMT_SEQ_SET] = ID_TOP - 2;
    test->seq_next[FMT_SEQ_CATALOG] = ID_TOP - 1;
    // Two nodes and one relationship take the last ids of their sequences.
    txn = begin_stmt(test);
    CN_CHECK(txn != nullptr);
    const uint64_t labels = set_id(txn, &person, 1);
    uint64_t node_a = 0, node_b = 0, rel = 0, id = 0;
    CN_CHECK(labels == ID_TOP - 2 && node_create(txn, G, labels, &node_a) == CN_OK && node_a == ID_TOP - 2);
    CN_CHECK(node_create(txn, G, labels, &node_b) == CN_OK && node_b == ID_TOP - 1);
    CN_CHECK(rel_create(txn, G, node_a, knows, node_b, &rel) == CN_OK && rel == ID_TOP - 2);
    CN_CHECK(end_commit(test, txn));

    // The next node is refused whole, and its transaction rolls back.
    txn = begin_stmt(test);
    CN_CHECK(txn != nullptr);
    CN_CHECK(refused_whole(test, txn, node_create(txn, G, labels, &id), CN_ERR_ID_SPACE, delta_entries(test)));
    // A relationship takes the last id, and the one after it is refused.
    txn = begin_stmt(test);
    CN_CHECK(txn != nullptr && rel_create(txn, G, node_b, knows, node_a, &rel) == CN_OK && rel == ID_TOP - 1);
    CN_CHECK(txn_stmt_end(txn, CN_OK) == CN_OK && stmt_open(test, txn));
    CN_CHECK(
        refused_whole(test, txn, rel_create(txn, G, node_a, knows, node_a, &id), CN_ERR_ID_SPACE, delta_entries(test)));
    // So does a label set.
    const uint64_t both[2] = {person < knows ? person : knows, person < knows ? knows : person};
    txn = begin_stmt(test);
    CN_CHECK(txn != nullptr && set_id(txn, both, 2) == ID_TOP - 1 && end_commit(test, txn));
    txn = begin_stmt(test);
    CN_CHECK(txn != nullptr);
    CN_CHECK(refused_whole(test, txn, set_status(txn, &knows, 1, &id), CN_ERR_ID_SPACE, delta_entries(test)));

    // What committed is whole: two nodes and one relationship, with both nodes in the set of the label.
    txn = begin_stmt(test);
    CN_CHECK(txn != nullptr);
    CN_CHECK(stat(txn, G, STAT_NODES, 0, 0) == 2 && stat(txn, G, STAT_NODES, person, 0) == 2);
    CN_CHECK(stat(txn, G, STAT_RELS, 0, 0) == 1 && stat(txn, G, STAT_RELS, knows, 0) == 1);
    for (uint64_t node = ID_TOP - 2; node < ID_TOP; node++) {
        bool found = false;
        struct fmt_node_row row = {0};
        CN_CHECK(store_node_row(txn, G, node, &found, &row) == CN_OK && found && row.label_set == labels);
    }
    CN_CHECK(end_commit(test, txn));

    // The catalog's last id is that of @id, so a new label is refused and never interned.
    txn = begin_stmt(test);
    CN_CHECK(txn != nullptr);
    CN_CHECK(refused_whole(test, txn, name_status(txn, FMT_NAME_LABEL, "City", &id), CN_ERR_CATALOG_FULL,
                           delta_entries(test)));
    txn = begin_stmt(test);
    CN_CHECK(txn != nullptr);
    const cn_slice city = {(const uint8_t *)"City", 4};
    const struct base_src csrc = base_src_slice(&city);
    bool found = true;
    CN_CHECK(store_name_find(txn, FMT_NAME_LABEL, &csrc, &found, &id) == CN_OK && !found);
    CN_CHECK(end_commit(test, txn));
}

/* With the node, rel_id and label-set sequences at 2^63 - 2, a CREATE of two nodes and one relationship takes their
 * last ids. The next create of each is refused with CN_ERR_ID_SPACE, and, with the catalog sequence at 2^63 - 1, a new
 * label is refused with CN_ERR_CATALOG_FULL. Nothing is installed, and each transaction rolls back. */
CN_TEST(u_model_ids_near_limit)
{
    struct txn_test *test = &ids_test;
    struct store *store = nullptr;
    CN_CHECK(start(test, 2, &store));
    CN_CHECK(buf_test_run(&test->b.s.base, 1, near_body, test));
    stop(test, store);
}

/* ---- ids past 2^32 ---- */

struct seen {
    uint32_t n;
    uint64_t id;
    uint8_t value[16];
    uint32_t len;
};

static cn_status see_label(void *ctx, uint64_t label)
{
    struct seen *seen = ctx;
    seen->n++;
    seen->id = label;
    return CN_OK;
}

static cn_status see_prop(void *ctx, uint64_t prop, cn_slice value, bool)
{
    struct seen *seen = ctx;
    seen->n++;
    seen->id = prop;
    seen->len = value.len < sizeof seen->value ? (uint32_t)value.len : (uint32_t)sizeof seen->value;
    memcpy(seen->value, value.ptr, seen->len);
    return CN_OK;
}

struct test_sink {
    struct val_sink sink;
    uint8_t buf[700];
    uint32_t len;
};

static cn_status test_write(struct val_sink *sink, const uint8_t *bytes, uint32_t n)
{
    struct test_sink *out = (struct test_sink *)sink;
    if (n > sizeof out->buf - out->len) return CN_ERR_ARGUMENT;
    memcpy(out->buf + out->len, bytes, n);
    out->len += n;
    return CN_OK;
}

static void stat_key(struct store_key *key, uint64_t graph, uint8_t kind, uint64_t subject)
{
    store_key_tag(key, FMT_KS_STATDELTA);
    store_key_u64(key, graph);
    store_key_u8(key, kind);
    store_key_u64(key, subject);
    store_key_u64(key, 0);
    store_key_u64(key, 0);
}

static cn_status add(struct txn *txn, cn_slice key, int64_t delta)
{
    struct store_wstate wst = {0};
    struct sch_wait_desc wait = {0};
    return store_add(txn, &wst, &wait, key, delta);
}

/* The nodes of label in the KS_LABEL range of graph, in key order, or 0 past n. */
static uint32_t label_scan(struct txn_test *test, struct txn *txn, uint64_t graph, uint64_t label, uint64_t *nodes,
                           uint32_t n)
{
    static struct store_iter iter;
    memset(&iter, 0, sizeof iter);
    struct store_key low, high;
    store_key_ids(&low, FMT_KS_LABEL, (const uint64_t[]){graph, label}, 2);
    store_key_ids(&high, FMT_KS_LABEL, (const uint64_t[]){graph, label + 1}, 2);
    if (store_iter_open(&iter, txn, &test->b.ctx, FMT_KS_LABEL, graph, 0, store_key_slice(&low), store_key_slice(&high),
                        nullptr) != CN_OK)
        return UINT32_MAX;
    uint32_t got = 0;
    const struct store_rows *rows = nullptr;
    cn_status status = CN_OK;
    while ((status = store_iter_next_rows(&iter, &rows)) == CN_OK)
        for (uint32_t i = 0; i < rows->n; i++, got++) {
            const cn_slice key = rows->row[i].key;
            uint64_t node = 0;
            for (size_t byte = key.len - 8; byte < key.len; byte++) node = node << 8 | key.ptr[byte];
            if (got < n) nodes[got] = node;
        }
    store_iter_close(&iter);
    return status == CN_EOF ? got : UINT32_MAX;
}

static void past_body(void *arg, uint32_t, int *failed)
{
    struct txn_test *test = arg;
    // Each sequence starts past 2^32 at its own place, so no id can pass for another.
    const uint16_t seqs[] = {FMT_SEQ_CATALOG, FMT_SEQ_NODE, FMT_SEQ_REL_ID, FMT_SEQ_TERM, FMT_SEQ_SET};
    for (uint32_t i = 0; i < sizeof seqs / sizeof seqs[0]; i++) test->seq_next[seqs[i]] = PAST_32 + 1000 * (uint64_t)i;
    CN_CHECK(make_graph(test, BIG_G));

    struct txn *txn = begin_stmt(test);
    CN_CHECK(txn != nullptr);
    const uint64_t person = name_id(txn, FMT_NAME_LABEL, "Person"), knows = name_id(txn, FMT_NAME_RTYPE, "KNOWS");
    const uint64_t pname = name_id(txn, FMT_NAME_PROPERTY, "name");
    CN_CHECK(person > PAST_32 && knows > PAST_32 && pname > PAST_32);
    const uint64_t labels = set_id(txn, &person, 1);
    CN_CHECK(labels >= PAST_32 + 4000);
    uint64_t node_a = 0, node_b = 0, rel = 0;
    CN_CHECK(node_create(txn, BIG_G, labels, &node_a) == CN_OK && node_create(txn, BIG_G, labels, &node_b) == CN_OK);
    CN_CHECK(node_a == PAST_32 + 1000 && node_b == node_a + 1);
    CN_CHECK(rel_create(txn, BIG_G, node_a, knows, node_b, &rel) == CN_OK && rel == PAST_32 + 2000);
    const struct store_owner owner_a = {.kind = FMT_TAG_NODE, .graph = BIG_G, .node = node_a};
    const val_ref ann = {.tag = FMT_TAG_STRING, .u.s = {(const uint8_t *)"Ann", 3}};
    CN_CHECK(prop_set(txn, &owner_a, pname, &ann) == CN_OK);
    const val_ref iri = {.tag = FMT_TAG_IRI, .u.s = {(const uint8_t *)"http://x/big", 12}};
    uint64_t term = 0;
    struct store_wstate wst = {0};
    struct sch_wait_desc wait = {0};
    cn_status status = CN_OK;
    while ((status = store_intern_n(txn, &wst, &wait, FMT_KS_TERM2ID, 0, BIG_G, 0, &iri, 1, &term)) == CN_WAIT)
        spin(&wait);
    CN_CHECK(status == CN_OK && term == PAST_32 + 3000);
    // A count past 2^32.
    struct store_key count;
    stat_key(&count, BIG_G, STAT_INDEX_KEYS, 77);
    CN_CHECK(add(txn, store_key_slice(&count), (int64_t)PAST_32) == CN_OK);
    CN_CHECK(add(txn, store_key_slice(&count), 3) == CN_OK);
    CN_CHECK(end_commit(test, txn));

    // Everything reads back with its 64-bit ids in a later transaction.
    txn = begin_stmt(test);
    CN_CHECK(txn != nullptr);
    const cn_slice gname = {(const uint8_t *)"g", 1};
    const struct base_src gsrc = base_src_slice(&gname);
    uint64_t graph = 0, id = 0;
    bool found = false;
    CN_CHECK(store_graph_resolve(txn, &gsrc, &graph) == CN_OK && graph == BIG_G);
    CN_CHECK(store_name_find(txn, FMT_NAME_GRAPH, &gsrc, &found, &id) == CN_OK && found && id == PAST_32);
    const cn_slice pers = {(const uint8_t *)"Person", 6};
    const struct base_src psrc = base_src_slice(&pers);
    CN_CHECK(store_name_find(txn, FMT_NAME_LABEL, &psrc, &found, &id) == CN_OK && found && id == person);
    uint8_t text[8];
    uint32_t text_n = 0;
    uint64_t text_len = 0;
    CN_CHECK(store_name_prefix(txn, FMT_NAME_LABEL, person, text, 6, &text_n, &text_len) == CN_OK);
    CN_CHECK(text_n == 6 && text_len == 6 && memcmp(text, "Person", 6) == 0);
    static struct store_set set;
    CN_CHECK(store_set_open(txn, FMT_NAME_LABEL_SET, labels, &set) == CN_OK && set.n == 1);
    CN_CHECK(store_set_at(txn, &set, 0, &id) == CN_OK && id == person);
    struct fmt_node_row row = {0};
    CN_CHECK(store_node_row(txn, BIG_G, node_a, &found, &row) == CN_OK && found && row.label_set == labels);
    CN_CHECK(row.prop_set > labels && row.prop_set < PAST_32 + 5000);
    CN_CHECK(store_set_open(txn, FMT_NAME_PROP_SET, row.prop_set, &set) == CN_OK && set.n == 1);
    CN_CHECK(store_set_at(txn, &set, 0, &id) == CN_OK && id == pname);
    struct seen seen = {0};
    CN_CHECK(store_element_labels(txn, &owner_a, see_label, &seen) == CN_OK && seen.n == 1 && seen.id == person);
    bool has = false;
    CN_CHECK(store_node_has_label(txn, BIG_G, node_a, person, &has) == CN_OK && has);
    CN_CHECK(store_node_has_label(txn, BIG_G, node_a, person + 1, &has) == CN_OK && !has);
    CN_CHECK(store_node_has_label(txn, BIG_G, node_b + 1000, person, &has) == CN_ERR_ENTITY_NOT_FOUND);
    seen = (struct seen){0};
    CN_CHECK(store_element_props(txn, &owner_a, see_prop, &seen) == CN_OK && seen.n == 1 && seen.id == pname);
    CN_CHECK(seen.len == 5 && seen.value[0] == FMT_TAG_STRING && memcmp(seen.value + 2, "Ann", 3) == 0);
    const struct store_owner owner_r = {
        .kind = FMT_TAG_RELATIONSHIP, .graph = BIG_G, .node = node_a, .type = knows, .dst = node_b, .rel_id = rel};
    seen = (struct seen){0};
    CN_CHECK(store_element_labels(txn, &owner_r, see_label, &seen) == CN_OK && seen.n == 1 && seen.id == knows);
    uint64_t rel_props = UINT64_MAX;
    CN_CHECK(store_rel_props(txn, &owner_r, &found, &rel_props) == CN_OK && found && rel_props == 0);
    CN_CHECK(stat(txn, BIG_G, STAT_NODES, person, 0) == 2 && stat(txn, BIG_G, STAT_RELS, knows, 0) == 1);
    CN_CHECK(stat(txn, BIG_G, STAT_PROP_VALUES, pname, 1) == 1);
    CN_CHECK(stat(txn, BIG_G, STAT_INDEX_KEYS, 77, 0) == (int64_t)PAST_32 + 3);
    CN_CHECK(store_term_find(txn, BIG_G, &iri, &found, &id) == CN_OK && found && id == term);
    static struct test_sink want, got;
    want = (struct test_sink){.sink = {test_write}};
    got = (struct test_sink){.sink = {test_write}};
    CN_CHECK(val_encode(&iri, &want.sink) == CN_OK && store_term_get(txn, BIG_G, term, &got.sink) == CN_OK);
    CN_CHECK(got.len == want.len && memcmp(got.buf, want.buf, got.len) == 0);
    uint64_t nodes[2] = {0};
    CN_CHECK(label_scan(test, txn, BIG_G, person, nodes, 2) == 2 && nodes[0] == node_a && nodes[1] == node_b);
    CN_CHECK(label_scan(test, txn, BIG_G, person & 0xFFFFFFFF, nodes, 2) == 0);
    CN_CHECK(end_commit(test, txn));
}

/* Catalog, node, rel_id, term and set ids, a graph instance and a count past 2^32 are stored, read back, resolved and
 * scanned by label whole, never cut to 32 bits. */
CN_TEST(u_model_ids_past_2_32)
{
    struct txn_test *test = &ids_test;
    struct store *store = nullptr;
    CN_CHECK(start(test, 2, &store));
    CN_CHECK(buf_test_run(&test->b.s.base, 1, past_body, test));
    stop(test, store);
}

/* ---- counters ---- */

/* The KS_TREEDIR rows and the owner publication that a checkpoint commit installs, as ckpt's leader would. */
static bool install_published(struct txn_test *test, struct txn *txn)
{
    uint64_t owner = 0, n = 0;
    txn_tree_fn *tree = nullptr;
    void *ctx = nullptr;
    txn_publish_get(txn, &owner, &n, &tree, &ctx);
    if (owner == 0 || n == 0) return false;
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

/* A committed base tree of the KS_STATDELTA of graph that holds one counter: (sum, folded_csn). */
static bool publish_sum(struct txn_test *test, cn_slice key, uint64_t graph, int64_t sum, uint64_t folded)
{
    struct txn *txn = begin_stmt(test);
    if (txn == nullptr) return false;
    static struct store_tree_build build;
    static struct store_tree_ref ref;
    uint8_t val[17] = {FMT_TAG_MERGE_SUM};
    for (uint32_t i = 0; i < 8; i++) {
        val[1 + i] = (uint8_t)((uint64_t)sum >> (8 * i));
        val[9 + i] = (uint8_t)(folded >> (8 * i));
    }
    struct sch_wait_desc wait = {0};
    cn_status status = store_tree_build_open(txn, FMT_KS_STATDELTA, graph, 0, &build);
    while (status == CN_OK &&
           (status = store_tree_build_add(&build, &wait, key, (cn_slice){val, 17}, false)) == CN_WAIT)
        spin(&wait);
    while (status == CN_OK && (status = store_tree_build_end(&build, &wait, &ref)) == CN_WAIT) spin(&wait);
    if (status != CN_OK || ref.ref.n_entries != 1 || store_tree_publish(txn, &ref, 1) != CN_OK ||
        !install_published(test, txn))
        return false;
    return end_commit(test, txn);
}

static int64_t sum_of(struct txn *txn, uint64_t graph)
{
    return stat(txn, graph, STAT_INDEX_KEYS, 5, 0);
}

static void no_double_body(void *arg, uint32_t, int *failed)
{
    struct txn_test *test = arg;
    struct store_key key;
    stat_key(&key, G, STAT_INDEX_KEYS, 5);
    CN_CHECK(make_graph(test, G) && publish_sum(test, store_key_slice(&key), G, 10, 0));
    struct txn *txn = begin_stmt(test);
    CN_CHECK(txn != nullptr && sum_of(txn, G) == 10 && add(txn, store_key_slice(&key), 1) == CN_OK);
    CN_CHECK(sum_of(txn, G) == 11 && end_commit(test, txn));
    const uint64_t folded = test->next_csn;
    txn = begin_stmt(test);
    CN_CHECK(txn != nullptr && sum_of(txn, G) == 11 && end_commit(test, txn));
    // The state that a drain leaves before its trim: the base holds the increment, folded at its commit, and the delta
    // still holds it too.
    const uint64_t entries = delta_entries(test);
    CN_CHECK(publish_sum(test, store_key_slice(&key), G, 11, folded));
    txn = begin_stmt(test);
    CN_CHECK(txn != nullptr && delta_entries(test) >= entries && sum_of(txn, G) == 11);
    // Increments after the fold, including the reader's own uncommitted one, still count once.
    CN_CHECK(add(txn, store_key_slice(&key), 2) == CN_OK && sum_of(txn, G) == 13);
    txn_rollback(txn);
    txn = begin_stmt(test);
    CN_CHECK(txn != nullptr && add(txn, store_key_slice(&key), 5) == CN_OK && end_commit(test, txn));
    txn = begin_stmt(test);
    CN_CHECK(txn != nullptr && sum_of(txn, G) == 16 && end_commit(test, txn));
}

/* The base (10, folded 0) of a counter and a committed +1 read 11. Once the base holds (11, the increment's csn) while
 * the delta keeps the increment, as before a trim, it still reads 11, and later increments add once. */
CN_TEST(u_store_sum_no_double)
{
    struct txn_test *test = &ids_test;
    struct store *store = nullptr;
    CN_CHECK(start(test, 2, &store));
    CN_CHECK(buf_test_run(&test->b.s.base, 1, no_double_body, test));
    stop(test, store);
}

enum : uint32_t { WRITERS = 16 };
static struct store_key guard_key;
/* 1 while the holder has the key guard of the counter, 2 once it has let it go. */
static _Atomic uint32_t held, added, added_held;

static void sum_key(void)
{
    stat_key(&guard_key, G, STAT_INDEX_KEYS, 9);
}

/* Sixteen transactions add while all are active at once: none is refused, so none waits on another. */
static void open_writers_body(void *arg, uint32_t, int *failed)
{
    struct txn_test *test = arg;
    CN_CHECK(make_graph(test, G));
    static struct txn *txns[WRITERS];
    for (uint32_t i = 0; i < WRITERS; i++) {
        txns[i] = begin_stmt(test);
        CN_CHECK(txns[i] != nullptr && add(txns[i], store_key_slice(&guard_key), i + 1) == CN_OK);
    }
    for (uint32_t i = 0; i < WRITERS; i++) CN_CHECK(end_commit(test, txns[i]));
}

static void writer_body(void *arg, uint32_t index, int *failed)
{
    struct txn_test *test = arg;
    struct txn *txn = begin_stmt(test);
    CN_CHECK(txn != nullptr && add(txn, store_key_slice(&guard_key), index + 1) == CN_OK);
    if (atomic_load(&held) == 1) atomic_fetch_add(&added_held, 1);
    atomic_fetch_add(&added, 1);
    CN_CHECK(end_commit(test, txn));
}

/* Holds the counter's key guard until every writer added: a writer that needs the guard waits it out. */
static int hold_guard(void *arg)
{
    struct txn_test *test = arg;
    txn_key_guard(test->mgr, store_key_slice(&guard_key));
    atomic_store(&held, 1);
    while (atomic_load(&added) < WRITERS) cn_test_yield();
    atomic_store(&held, 2);
    txn_key_unguard(test->mgr, store_key_slice(&guard_key));
    return 0;
}

static void sum_read_body(void *arg, uint32_t, int *failed)
{
    struct txn_test *test = arg;
    struct txn *txn = begin_stmt(test);
    CN_CHECK(txn != nullptr && stat(txn, G, STAT_INDEX_KEYS, 9, 0) == 2 * ((int64_t)WRITERS * (WRITERS + 1) / 2));
    CN_CHECK(end_commit(test, txn));
}

/* Sixteen writers add to one KS_STATDELTA key, all active at once and then on four workers while the test holds the
 * key's guard: every add finishes under the held guard, no key-guard wait is counted, and the committed sum is exact.
 */
CN_TEST(u_store_sum_no_guard)
{
    struct txn_test *test = &ids_test;
    struct store *store = nullptr;
    sum_key();
    atomic_store(&held, 0);
    atomic_store(&added, 0);
    atomic_store(&added_held, 0);
    CN_CHECK(start(test, 4, &store));
    CN_CHECK(buf_test_run(&test->b.s.base, 1, open_writers_body, test));
    static struct os_counters before, after;
    os_counters_read(&before);
    cn_test_thread *holder = cn_test_thread_start(hold_guard, test);
    CN_CHECK(holder != nullptr);
    while (atomic_load(&held) == 0) cn_test_yield();
    const bool ran = buf_test_run(&test->b.s.base, WRITERS, writer_body, test);
    (void)cn_test_thread_wait(holder, UINT32_MAX, nullptr);
    os_counters_read(&after);
    CN_CHECK(ran && atomic_load(&added) == WRITERS && atomic_load(&added_held) == WRITERS);
    // Sixteen writers on four workers would wait on any guard that they shared, and the rank checker counts none.
    CN_CHECK(after.lock_waits[OS_RANK_KEY_GUARD - 1] == before.lock_waits[OS_RANK_KEY_GUARD - 1]);
    CN_CHECK(buf_test_run(&test->b.s.base, 1, sum_read_body, test));
    stop(test, store);
}

/* ---- a fold under a read-write scan ---- */

enum : uint64_t { FOLD_G = 7, KEY_A = 1, KEY_I = 2, KEY_J = 3, KEY_K = 4, KEY_Z = 5, W_K = 30, W_J = 31, W_I = 32 };

static struct bt_test fold_test;
static struct store_merge fold_merge;

struct fold_run {
    struct bt_test *test;
    bt_tree *delta, *base;
    const bt_tree *current, *folded; /* with a lookup: the base the tree directory names, and the splice's */
    _Atomic uint64_t gen;
    uint32_t tick, splice_at, trim_at;
    cn_status edit;
    bool spliced, trimmed, in_read, trimmed_in_read;
};

static struct store_key fold_key(uint64_t id)
{
    struct store_key key;
    store_key_ids(&key, FMT_KS_NPROP, (const uint64_t[]){FOLD_G, 5, id}, 3);
    return key;
}

/* The encoding of an integer value, behind the flag byte of the delta when flagged is set. */
static cn_slice fold_value(uint8_t *buf, int64_t value, bool flagged)
{
    uint32_t len = 0;
    if (flagged) buf[len++] = FMT_DELTA_VALUE;
    buf[len++] = FMT_TAG_INTEGER;
    for (uint32_t i = 0; i < 8; i++) buf[len++] = (uint8_t)((uint64_t)value >> (8 * i));
    return (cn_slice){buf, len};
}

static cn_status tree_put(struct fold_run *run, bt_tree *tree, uint64_t id, int64_t value)
{
    const struct store_key key = fold_key(id);
    const uint32_t prefix = store_base_prefix(FMT_KS_NPROP);
    uint8_t buf[16];
    return bt_test_put(run->test, tree, (cn_slice){key.b + prefix, key.len - prefix}, fold_value(buf, value, false),
                       BT_PUT_UPSERT);
}

static cn_status base_put(struct fold_run *run, uint64_t id, int64_t value)
{
    return tree_put(run, run->base, id, value);
}

static struct store_key fold_dkey(uint64_t id, uint64_t writer)
{
    struct store_key key = fold_key(id);
    store_key_suffix(&key, writer, 1);
    return key;
}

/* One point of the script: the splice of the drain (fold_gen first, then the base gets k = 1 in a new epoch, or the
 * tree directory names the folded base) and the trim (fold_gen first, then the delta entry goes), each at its own
 * point. */
static void fold_tick(struct fold_run *run)
{
    const uint32_t tick = run->tick++;
    if (tick == run->splice_at) {
        bt_test_publish(run->test);
        atomic_fetch_add_explicit(&run->gen, 1, memory_order_release);
        if (run->folded != nullptr)
            run->current = run->folded;
        else if (run->edit == CN_OK)
            run->edit = base_put(run, KEY_K, 1);
        run->spliced = true;
    }
    if (tick == run->trim_at) {
        bt_test_publish(run->test);
        atomic_fetch_add_explicit(&run->gen, 1, memory_order_release);
        const struct store_key key = fold_dkey(KEY_K, W_K);
        if (run->edit == CN_OK) run->edit = bt_test_del(run->test, run->delta, store_key_slice(&key));
        run->trimmed = true;
        run->trimmed_in_read = run->in_read;
    }
}

/* Snapshot S: the writers of j and k committed at or below it, and that of i is still active. Each status read is a
 * point of the script. */
static cn_status fold_vis(void *ctx, uint64_t writer, uint32_t, bool *visible, uint64_t *csn)
{
    struct fold_run *run = ctx;
    run->in_read = true;
    fold_tick(run);
    run->in_read = false;
    *visible = writer != W_I;
    *csn = *visible ? 5 : 0;
    return CN_OK;
}

/* The lookup of the tree directory: the base that it names when read, then a point of the script. */
static cn_status fold_rebase(void *ctx, const bt_tree **base)
{
    struct fold_run *run = ctx;
    *base = run->current;
    fold_tick(run);
    return CN_OK;
}

static struct fold_run script;

/* One scripted run over fresh trees. False when the rows differ from a, j, k = 1, z or an edit failed. With lookup, the
 * merge finds its base through the tree directory, and the splice names a new base there. */
static bool fold_once(struct bt_test *test, uint32_t splice_at, uint32_t trim_at, bool lookup)
{
    static const struct fmt_tree_ref empty = {.leaf_kind = FMT_PAGE_LEAF_SLOTTED};
    static bt_tree delta, base, folded;
    bt_tree_init(&delta, &empty, BT_TREE_ID_DELTA, 0);
    bt_tree_init(&base, &empty, 60, FMT_KS_NPROP);
    bt_tree_init(&folded, &empty, 61, FMT_KS_NPROP);
    script =
        (struct fold_run){.test = test, .delta = &delta, .base = &base, .splice_at = splice_at, .trim_at = trim_at};
    if (lookup) {
        script.current = &base;
        script.folded = &folded;
        if (tree_put(&script, &folded, KEY_A, 0) != CN_OK || tree_put(&script, &folded, KEY_K, 1) != CN_OK ||
            tree_put(&script, &folded, KEY_Z, 0) != CN_OK)
            return false;
    }
    uint8_t buf[16];
    const struct store_key delta_k = fold_dkey(KEY_K, W_K), delta_j = fold_dkey(KEY_J, W_J),
                           delta_i = fold_dkey(KEY_I, W_I);
    if (base_put(&script, KEY_A, 0) != CN_OK || base_put(&script, KEY_K, 0) != CN_OK ||
        base_put(&script, KEY_Z, 0) != CN_OK ||
        bt_test_put(test, &delta, store_key_slice(&delta_i), fold_value(buf, 8, true), BT_PUT_UPSERT) != CN_OK ||
        bt_test_put(test, &delta, store_key_slice(&delta_j), fold_value(buf, 9, true), BT_PUT_UPSERT) != CN_OK ||
        bt_test_put(test, &delta, store_key_slice(&delta_k), fold_value(buf, 1, true), BT_PUT_UPSERT) != CN_OK)
        return false;
    const struct store_key low = fold_key(0);
    fold_tick(&script);
    cn_status status = store_merge_open(&fold_merge, bt_test_pool(test), test->s.sm, &delta, lookup ? nullptr : &base,
                                        nullptr, store_key_slice(&low), (cn_slice){nullptr, 0}, false, nullptr,
                                        fold_vis, &script, &script.gen, lookup ? fold_rebase : nullptr, &script);
    const uint64_t want[4][2] = {{KEY_A, 0}, {KEY_J, 9}, {KEY_K, 1}, {KEY_Z, 0}};
    uint32_t n = 0;
    bool ok = status == CN_OK;
    while (ok) {
        fold_tick(&script);
        cn_slice key, value;
        bool lob = true;
        status = store_merge_next(&fold_merge, &key, &value, &lob);
        if (status != CN_OK) break;
        const struct store_key wkey = fold_key(want[n][0]);
        ok = n < 4 && !lob && store_key_cmp(key, store_key_slice(&wkey)) == 0 &&
             store_key_cmp(value, fold_value(buf, (int64_t)want[n][1], false)) == 0;
        n++;
    }
    store_merge_close(&fold_merge);
    return ok && status == CN_EOF && n == 4 && script.edit == CN_OK;
}

static bool fold_lookup;

static void fold_body(void *arg, uint32_t, int *failed)
{
    struct bt_test *test = arg;
    CN_CHECK(fold_once(test, UINT32_MAX, UINT32_MAX, fold_lookup));
    const uint32_t ticks = script.tick;
    uint32_t in_read = 0;
    // The splice and the trim at every pair of points, the trim never before the splice. Past the last point an edit
    // does not happen, which leaves the state between the two, or before both.
    for (uint32_t splice_at = 0; splice_at <= ticks; splice_at++)
        for (uint32_t trim_at = splice_at; trim_at <= ticks; trim_at++) {
            const bool same = fold_once(test, splice_at, trim_at, fold_lookup);
            if (!same) printf("  splice at %u, trim at %u of %u\n", splice_at, trim_at, ticks);
            CN_CHECK(same);
            CN_CHECK(script.spliced == (splice_at < ticks));
            in_read += script.trimmed_in_read;
        }
    CN_CHECK(ticks > 6 && in_read > 0);
}

/* At snapshot S the base holds k = 0 and the delta a visible k = 1. The splice of a drain folds k = 1 into the base and
 * its trim removes the delta entry, each at every point of a read-write scan, between calls and, inside one call,
 * between the decode of the base row and the delta read. The scan returns k = 1 exactly once. */
CN_TEST(u_store_iter_fold_resume)
{
    struct bt_test *test = &fold_test;
    fold_lookup = false;
    CN_CHECK(bt_test_start(test, 1, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test->s.base, 1, fold_body, test));
    bt_test_stop(test);
}

/* The same with the base found through the tree directory, as on the current view, where the splice names a new base.
 * The splice and the trim also fall between that lookup and the first read of fold_gen by the open, and the scan still
 * returns k = 1 exactly once. */
CN_TEST(u_store_iter_open_fold)
{
    struct bt_test *test = &fold_test;
    fold_lookup = true;
    CN_CHECK(bt_test_start(test, 1, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test->s.base, 1, fold_body, test));
    bt_test_stop(test);
}

/* ---- ranges over cut keys ---- */

enum : uint64_t { CUT_INDEX = 7101, HASHED_INDEX = 7102, CUT_N = 6 };

static void constant_hash(const uint8_t[16], struct fmt_hash_state *, cn_slice, bool last, uint8_t out[16])
{
    if (last) memset(out, 0x5A, 16);
}

/* A value index on one node property, as the catalog stores it. */
static bool put_index(struct txn *txn, uint64_t id, uint64_t label, uint64_t key_index, uint64_t prop)
{
    uint8_t body[1 + 8 * 3 + 4 + 8 + 2], key[11] = {FMT_KS_CATALOG >> 8, FMT_KS_CATALOG & 0xFF, CAT_INDEX};
    base_wcursor out = {body, body + sizeof body};
    bool ok = base_wr_u8(&out, 0) && base_wr_u64le(&out, G) && base_wr_u64le(&out, label) &&
              base_wr_u64le(&out, key_index) && base_wr_u8(&out, CAT_INDEX_VALUE) && base_wr_u8(&out, CAT_ELEM_NODE) &&
              base_wr_u8(&out, 0) && base_wr_u8(&out, 1) && base_wr_u64le(&out, prop) && base_wr_u16le(&out, 0);
    for (uint32_t i = 0; i < 8; i++) key[3 + i] = (uint8_t)(id >> (56 - 8 * i));
    struct store_wstate wst = {0};
    struct sch_wait_desc wait = {0};
    const val_ref val = {.tag = FMT_TAG_BYTES, .u.s = {body, (uint32_t)(out.p - body)}};
    return ok && store_put(txn, &wst, &wait, (cn_slice){key, sizeof key}, &val) == CN_OK;
}

struct range_rows {
    uint32_t n;
    uint64_t owner[CUT_N + 2];
    struct store_key key[CUT_N + 2];
};

/* Every KS_KEY row of key_index in [low, high), with its owner. */
static bool range_scan(struct txn_test *test, struct txn *txn, uint64_t key_index, cn_slice low, cn_slice high,
                       struct range_rows *out)
{
    static struct store_iter iter;
    memset(&iter, 0, sizeof iter);
    out->n = 0;
    if (store_iter_open(&iter, txn, &test->b.ctx, FMT_KS_KEY, G, key_index, low, high, nullptr) != CN_OK) return false;
    const struct store_rows *rows = nullptr;
    cn_status status = CN_OK;
    bool ok = true;
    while ((status = store_iter_next_rows(&iter, &rows)) == CN_OK)
        for (uint32_t i = 0; i < rows->n && ok; i++) {
            const cn_slice key = rows->row[i].key;
            ok = out->n < CUT_N + 2 && key.len <= STORE_DKEY_MAX;
            if (!ok) break;
            uint64_t owner = 0;
            for (size_t byte = key.len - 8; byte < key.len; byte++) owner = owner << 8 | key.ptr[byte];
            out->owner[out->n] = owner;
            out->key[out->n].len = (uint16_t)key.len;
            memcpy(out->key[out->n].b, key.ptr, key.len);
            out->n++;
        }
    store_iter_close(&iter);
    return ok && status == CN_EOF;
}

/* The rows of equality probe over value. */
static bool probe_scan(struct txn_test *test, struct txn *txn, uint64_t key_index, const val_ref *value,
                       struct range_rows *out)
{
    static uint8_t low[FMT_KEY_MAX], high[FMT_KEY_MAX];
    uint32_t low_len = 0, high_len = 0;
    return store_index_range(txn, G, key_index, value, 1, low, &low_len, high, &high_len) == CN_OK &&
           range_scan(test, txn, key_index, (cn_slice){low, low_len}, (cn_slice){high, high_len}, out);
}

struct full_check {
    const val_ref *want;
    uint64_t prop;
    bool same;
};

static cn_status compare_prop(void *ctx, uint64_t prop, cn_slice value, bool lob)
{
    struct full_check *check = ctx;
    if (prop != check->prop) return CN_OK;
    static struct test_sink want;
    want = (struct test_sink){.sink = {test_write}};
    CN_TRY(val_encode(check->want, &want.sink));
    check->same = !lob && value.len == want.len && memcmp(value.ptr, want.buf, want.len) == 0;
    return CN_OK;
}

/* The owners among rows whose property equals value. */
static uint32_t matches(struct txn *txn, const struct range_rows *rows, uint64_t prop, const val_ref *value,
                        uint64_t *owner)
{
    uint32_t n = 0;
    for (uint32_t i = 0; i < rows->n; i++) {
        struct full_check check = {value, prop, false};
        const struct store_owner who = {.kind = FMT_TAG_NODE, .graph = G, .node = rows->owner[i]};
        if (store_element_props(txn, &who, compare_prop, &check) != CN_OK) return UINT32_MAX;
        if (check.same) owner[n++] = rows->owner[i];
    }
    return n;
}

static void cut_body(void *arg, uint32_t, int *failed)
{
    struct txn_test *test = arg;
    CN_CHECK(make_graph(test, G));
    struct txn *txn = begin_stmt(test);
    CN_CHECK(txn != nullptr);
    const uint64_t label = name_id(txn, FMT_NAME_LABEL, "Doc"), hashed = name_id(txn, FMT_NAME_PROPERTY, "hashed");
    const uint64_t cut = name_id(txn, FMT_NAME_PROPERTY, "cut");
    const uint64_t idx_a = name_id(txn, FMT_NAME_SCHEMA, "doc_hashed"),
                   idx_b = name_id(txn, FMT_NAME_SCHEMA, "doc_cut");
    const uint64_t labels = set_id(txn, &label, 1);
    CN_CHECK(label != 0 && hashed != 0 && cut != 0 && idx_a != 0 && idx_b != 0 && labels != 0);
    CN_CHECK(put_index(txn, idx_a, label, HASHED_INDEX, hashed) && put_index(txn, idx_b, label, CUT_INDEX, cut));
    CN_CHECK(end_commit(test, txn));

    // Six values that share their first 300 bytes: four of 600 bytes, one of 300 that is never cut, and one of 401.
    // Owners 0 and 1 share value 0.
    static uint8_t text[CUT_N][600];
    static val_ref values[CUT_N];
    for (uint32_t i = 0; i < CUT_N; i++) {
        memset(text[i], 'k', sizeof text[i]);
        text[i][599] = (uint8_t)('0' + i);
        const uint32_t len = i == 4 ? 300 : i == 5 ? 401 : 600;
        values[i] = (val_ref){.tag = FMT_TAG_STRING, .u.s = {text[i], len}};
    }
    const uint32_t value_of[CUT_N] = {0, 0, 1, 2, 4, 5};
    uint64_t nodes[CUT_N] = {0};
    void (*saved)(const uint8_t[16], struct fmt_hash_state *, cn_slice, bool, uint8_t[16]) = fmt_key_hash;
    txn = begin_stmt(test);
    CN_CHECK(txn != nullptr);
    for (uint32_t i = 0; i < CUT_N; i++) {
        CN_CHECK(node_create(txn, G, labels, &nodes[i]) == CN_OK);
        const struct store_owner who = {.kind = FMT_TAG_NODE, .graph = G, .node = nodes[i]};
        CN_CHECK(prop_set(txn, &who, hashed, &values[value_of[i]]) == CN_OK);
        // The keys of the second index are written with one hash for every value, so its cut values form one group.
        fmt_key_hash = constant_hash;
        const cn_status status = prop_set(txn, &who, cut, &values[value_of[i]]);
        fmt_key_hash = saved;
        CN_CHECK(status == CN_OK);
    }
    CN_CHECK(end_commit(test, txn));

    txn = begin_stmt(test);
    CN_CHECK(txn != nullptr);
    static struct range_rows rows;
    uint64_t found[CUT_N + 2] = {0};
    // With the real hash, the range of a cut value holds exactly its own owners.
    CN_CHECK(probe_scan(test, txn, HASHED_INDEX, &values[0], &rows) && rows.n == 2);
    CN_CHECK(rows.owner[0] == nodes[0] && rows.owner[1] == nodes[1]);
    CN_CHECK(matches(txn, &rows, hashed, &values[0], found) == 2);
    CN_CHECK(probe_scan(test, txn, HASHED_INDEX, &values[2], &rows) && rows.n == 1 && rows.owner[0] == nodes[3]);
    CN_CHECK(probe_scan(test, txn, HASHED_INDEX, &values[3], &rows) && rows.n == 0);
    CN_CHECK(probe_scan(test, txn, HASHED_INDEX, &values[4], &rows) && rows.n == 1 && rows.owner[0] == nodes[4]);
    CN_CHECK(probe_scan(test, txn, HASHED_INDEX, &values[5], &rows) && rows.n == 1 && rows.owner[0] == nodes[5]);
    // One cut group: every 600- and 401-byte value is a candidate of the probe, and the full values pick its owners.
    fmt_key_hash = constant_hash;
    const bool probed = probe_scan(test, txn, CUT_INDEX, &values[1], &rows);
    fmt_key_hash = saved;
    CN_CHECK(probed && rows.n == 5);
    for (uint32_t i = 0; i < rows.n; i++) CN_CHECK(rows.owner[i] == nodes[i < 4 ? i : 5]);
    CN_CHECK(matches(txn, &rows, cut, &values[1], found) == 1 && found[0] == nodes[2]);
    // Bounds that fall between the entries of the group return exactly the entries between them.
    static struct range_rows group, inner;
    group = rows;
    CN_CHECK(range_scan(test, txn, CUT_INDEX, store_key_slice(&group.key[1]), store_key_slice(&group.key[3]), &inner));
    CN_CHECK(inner.n == 2 && inner.owner[0] == group.owner[1] && inner.owner[1] == group.owner[2]);
    struct store_key mid = group.key[2];
    mid.b[mid.len++] = 0;
    CN_CHECK(range_scan(test, txn, CUT_INDEX, store_key_slice(&mid), (cn_slice){nullptr, 0}, &inner));
    CN_CHECK(inner.n == 2 && inner.owner[0] == group.owner[3] && inner.owner[1] == group.owner[4]);
    CN_CHECK(matches(txn, &inner, cut, &values[5], found) == 1 && found[0] == nodes[5]);
    CN_CHECK(end_commit(test, txn));
}

/* Ranges over KS_KEY whose bounds fall inside cut groups, with the real hash and with every cut value in one group:
 * each returns exactly the entries between its bounds, and the full values pick the matching owners. */
CN_TEST(u_store_key_cut_range)
{
    struct txn_test *test = &ids_test;
    struct store *store = nullptr;
    CN_CHECK(start(test, 2, &store));
    CN_CHECK(buf_test_run(&test->b.s.base, 1, cut_body, test));
    stop(test, store);
}
