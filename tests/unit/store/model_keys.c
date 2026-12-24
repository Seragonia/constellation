/* The keyed parts of the model over a real delta and transaction manager, with a commit that stands in for ckpt's: RDF
 * quads and named graphs, Gremlin multi-properties past 2^32, foreign keys checked at the end of the statement, long
 * foreign-key tuples under one cut, and graph instances replaced under an old reader. */
#include <string.h>

#include "store_internal.h"
#include "txn_test.h"

#include "cn_test.h"

enum : uint64_t { G = 100, G_NEW = 101 };

static struct txn_test keys_test;

static cn_status test_commit(struct ckpt *ckpt, struct txn *txn, struct sch_wait_desc *)
{
    return txn_test_publish((struct txn_test *)(void *)ckpt, txn);
}

/* A body runs in one turn, so it waits for the interning task, on another worker, by spinning. */
static void spin(const struct sch_wait_desc *wait)
{
    while (atomic_load_explicit(wait->word, memory_order_acquire) == wait->value) cn_test_yield();
}

static struct txn *begin_stmt(struct txn_test *test)
{
    struct txn *txn = nullptr;
    uint32_t stmt_no = 0;
    if (txn_begin(test->mgr, 0, nullptr, 1, &txn) != CN_OK) return nullptr;
    if (txn_stmt_begin(txn, true, &stmt_no) != CN_OK || store_stmt_open(txn, &test->b.ctx) != CN_OK) return nullptr;
    return txn;
}

static bool end_commit(struct txn_test *test, struct txn *txn)
{
    return txn_stmt_end(txn, CN_OK) == CN_OK && txn_test_commit(test, txn) == CN_OK;
}

/* A refused statement ends its transaction here. */
static bool refused(struct txn *txn, cn_status status, cn_status want)
{
    txn_rollback(txn);
    return status == want;
}

static uint64_t name_id(struct txn *txn, uint8_t kind, const char *name)
{
    struct store_wstate wst = {0};
    struct sch_wait_desc wait = {0};
    const val_ref val = {.tag = FMT_TAG_STRING, .u.s = {(const uint8_t *)name, strlen(name)}};
    uint64_t id = 0;
    cn_status status = CN_OK;
    while ((status = store_intern_n(txn, &wst, &wait, FMT_KS_NAMES, kind, 0, 0, &val, 1, &id)) == CN_WAIT) spin(&wait);
    return status == CN_OK ? id : 0;
}

static uint64_t label_set(struct txn *txn, uint64_t label)
{
    struct store_wstate wst = {0};
    struct sch_wait_desc wait = {0};
    uint64_t id = 0;
    cn_status status = CN_OK;
    while ((status = store_intern_set(txn, &wst, &wait, FMT_NAME_LABEL_SET, &label, 1, &id)) == CN_WAIT) spin(&wait);
    return status == CN_OK ? id : 0;
}

static int64_t stat(struct txn *txn, uint64_t graph, uint8_t stat, uint64_t first, uint64_t second)
{
    int64_t val = -1;
    return store_stat_read(txn, graph, stat, (const uint64_t[]){first, second, 0}, &val) == CN_OK ? val : -1;
}

static val_ref text_of(const char *text)
{
    return (val_ref){.tag = FMT_TAG_STRING, .u.s = {(const uint8_t *)text, strlen(text)}};
}

static cn_status node_in(struct txn *txn, uint64_t graph, uint64_t labels, uint64_t *node)
{
    struct store_wstate wst = {0};
    struct sch_wait_desc wait = {0};
    return store_node_create(txn, &wst, &wait, graph, labels, node);
}

static cn_status set_prop(struct txn *txn, uint64_t node, uint64_t prop, const val_ref *value)
{
    struct store_wstate wst = {0};
    struct sch_wait_desc wait = {0};
    const struct store_owner owner = {.kind = FMT_TAG_NODE, .graph = G, .node = node};
    cn_status status = CN_OK;
    while ((status = store_prop_set(txn, &wst, &wait, &owner, prop, value)) == CN_WAIT) spin(&wait);
    return status;
}

static cn_status set_labels(struct txn *txn, uint64_t node, uint64_t labels)
{
    struct store_wstate wst = {0};
    struct sch_wait_desc wait = {0};
    return store_node_set_labels(txn, &wst, &wait, G, node, labels);
}

static cn_status delete_node(struct txn *txn, uint64_t node)
{
    struct store_wstate wst = {0};
    struct sch_wait_desc wait = {0};
    return store_node_delete(txn, &wst, &wait, G, node, false);
}

static void constant_hash(const uint8_t[16], struct fmt_hash_state *, cn_slice, bool last, uint8_t out[16])
{
    if (last) memset(out, 0x5A, 16);
}

/* The default graph, created in a system transaction as ckpt_create does, and the graph "g" at instance G. */
static bool graphs_ready(struct txn_test *test)
{
    struct store_wstate wst = {0};
    struct sch_wait_desc wait = {0};
    const cn_slice dname = {(const uint8_t *)"default", 7}, gname = {(const uint8_t *)"g", 1};
    const struct base_src dsrc = base_src_slice(&dname), gsrc = base_src_slice(&gname);
    struct txn *sys = nullptr;
    uint32_t sys_stmt = 0;
    if (txn_system_begin(test->mgr, &sys) != CN_OK || txn_stmt_begin(sys, true, &sys_stmt) != CN_OK) return false;
    bool ok = store_graph_create(sys, &wst, &wait, &dsrc, 1) == CN_OK && txn_stmt_end(sys, CN_OK) == CN_OK &&
              txn_test_publish(test, sys) == CN_OK;
    txn_system_end(sys);
    struct txn *txn = begin_stmt(test);
    if (!ok || txn == nullptr) return false;
    memset(&wst, 0, sizeof wst);
    cn_status status = CN_OK;
    while ((status = store_graph_replace(txn, &wst, &wait, &gsrc, G)) == CN_WAIT) spin(&wait);
    return status == CN_OK && end_commit(test, txn);
}

static bool keys_start(struct txn_test *test, struct store **store)
{
    const uint8_t key[FMT_KEY_HASH_BYTES] = {7, 8, 9};
    if (txn_test_start_n(test, 2, 0) != CN_OK) return false;
    if (store_open(test->b.s.base.runtime, test->mgr, key, 4, 64, store) != CN_OK) return false;
    if (store_start(*store) != CN_OK) return false;
    test->env.store = *store;
    test->env.commit = test_commit;
    test->env.stmt_clear = store_stmt_clear;
    return true;
}

/* The visible rows of [low, high), where an empty high means the end of the base tree. The key of the last one goes to
 * last. */
static uint32_t rows_in(struct txn *txn, uint16_t tag, uint64_t index, const struct store_key *low, cn_slice high,
                        struct store_key *last)
{
    static struct store_key from;
    static uint8_t val[STORE_DVAL_MAX];
    from = *low;
    uint32_t n = 0, len = 0;
    for (bool more = true, lob = false;; n++) {
        if (store_first_row(txn, tag, G, index, store_key_slice(&from), high, last, val, &len, &lob, &more) != CN_OK)
            return UINT32_MAX;
        if (!more) return n;
        from = *last;
        from.b[from.len++] = 0;
    }
}

/* Successor of every key starting with key. */
static struct store_key key_after(const struct store_key *key)
{
    struct store_key high = *key;
    while (high.b[high.len - 1] == 0xFF) high.len--;
    high.b[high.len - 1]++;
    return high;
}

/* ---- RDF quads and named graphs ---- */

static cn_status quad_put(struct txn *txn, uint64_t subj, uint64_t pred, uint64_t obj, uint64_t named, bool *fresh)
{
    struct store_wstate wst = {0};
    struct sch_wait_desc wait = {0};
    return store_quad_put(txn, &wst, &wait, G, (const uint64_t[]){subj, pred, obj, named}, fresh);
}

static cn_status quad_del(struct txn *txn, uint64_t subj, uint64_t pred, uint64_t obj, uint64_t named, bool *existed)
{
    struct store_wstate wst = {0};
    struct sch_wait_desc wait = {0};
    return store_quad_del(txn, &wst, &wait, G, (const uint64_t[]){subj, pred, obj, named}, existed);
}

static cn_status graph_op(struct txn *txn, uint64_t named, uint8_t action, bool silent)
{
    struct store_wstate wst = {0};
    struct sch_wait_desc wait = {0};
    return store_named_graph_op(txn, &wst, &wait, G, named, action, silent);
}

/* The quads of one order over the whole graph, or of one named graph in it (UINT64_MAX: all). */
static uint32_t order_count(struct txn *txn, uint16_t tag, uint64_t named)
{
    static struct store_key low, last;
    store_key_ids(&low, tag, (const uint64_t[]){G}, 1);
    static struct store_key from;
    static uint8_t val[STORE_DVAL_MAX];
    from = low;
    uint32_t n = 0, len = 0;
    for (bool more = true, lob = false;;) {
        if (store_first_row(txn, tag, G, 0, store_key_slice(&from), (cn_slice){nullptr, 0}, &last, val, &len, &lob,
                            &more) != CN_OK)
            return UINT32_MAX;
        if (!more) return n;
        uint64_t col = 0;
        for (uint32_t i = 0; i < 8; i++) col = col << 8 | last.b[34 + i];
        if (named == UINT64_MAX || col == named) n++;
        from = last;
        from.b[from.len++] = 0;
    }
}

/* Each quad sits once in each of the three orders. */
static bool orders_agree(struct txn *txn, uint64_t named, uint32_t want)
{
    return order_count(txn, FMT_KS_SPOG, named) == want && order_count(txn, FMT_KS_POSG, named) == want &&
           order_count(txn, FMT_KS_OSPG, named) == want;
}

/* The visible KS_GRAPHS row of a named graph: whether it is found, its flags and its generation. */
static bool graphs_row_is(struct txn *txn, uint64_t named, bool want_found, uint8_t flags, uint64_t generation)
{
    struct store_key key;
    store_key_ids(&key, FMT_KS_GRAPHS, (const uint64_t[]){G, named}, 2);
    uint8_t val[STORE_DVAL_MAX];
    uint32_t len = 0;
    bool lob = false, found = false;
    if (store_point_read(txn, FMT_KS_GRAPHS, G, 0, store_key_slice(&key), val, &len, &lob, &found) != CN_OK)
        return false;
    if (!found || !want_found) return found == want_found;
    struct fmt_graphs_row row;
    base_cursor cur = {val, val + len};
    return !lob && fmt_graphs_row_decode(&cur, &row) && row.flags == flags && row.generation == generation;
}

/* Loading the same quads again changes nothing and counts nothing. One triple in two named graphs is two quads. */
static void quads_duplicate(struct txn_test *test, int *failed)
{
    static const uint64_t load[4][4] = {{1, 7, 8, 0}, {2, 7, 8, 0}, {1, 7, 9, 5}, {3, 7, 8, 6}};
    struct txn *txn = begin_stmt(test);
    CN_CHECK(txn != nullptr);
    for (uint32_t round = 0; round < 3; round++) {
        if (round == 2) {
            CN_CHECK(end_commit(test, txn));
            txn = begin_stmt(test);
            CN_CHECK(txn != nullptr);
        }
        for (uint32_t i = 0; i < 4; i++) {
            bool fresh = round != 0;
            CN_CHECK(quad_put(txn, load[i][0], load[i][1], load[i][2], load[i][3], &fresh) == CN_OK);
            CN_CHECK(fresh == (round == 0));
        }
        CN_CHECK(stat(txn, G, STAT_QUADS, 0, 0) == 4 && stat(txn, G, STAT_QUADS, 7, 0) == 4);
        CN_CHECK(stat(txn, G, STAT_QUADS, 0, 5) == 1 && stat(txn, G, STAT_QUADS, 0, 6) == 1);
        CN_CHECK(orders_agree(txn, UINT64_MAX, 4));
    }
    bool fresh = false;
    CN_CHECK(quad_put(txn, 3, 7, 8, 5, &fresh) == CN_OK && fresh);
    CN_CHECK(stat(txn, G, STAT_QUADS, 0, 5) == 2 && stat(txn, G, STAT_QUADS, 0, 6) == 1);
    CN_CHECK(orders_agree(txn, 5, 2) && orders_agree(txn, 6, 1) && orders_agree(txn, UINT64_MAX, 5));
    bool existed = true;
    CN_CHECK(quad_del(txn, 3, 7, 8, 9, &existed) == CN_OK && !existed && stat(txn, G, STAT_QUADS, 0, 0) == 5);
    CN_CHECK(end_commit(test, txn));
}

/* CREATE, CLEAR and DROP with and without SILENT: an explicit graph survives CLEAR empty, an implicit one ends with its
 * last quad or a CLEAR, a drop keeps its row as DROPPED with its generation, and a re-create moves past it. */
static void quads_named_graphs(struct txn_test *test, int *failed)
{
    struct txn *txn = begin_stmt(test);
    CN_CHECK(txn != nullptr);
    bool fresh = false, existed = false;
    CN_CHECK(graph_op(txn, 20, STORE_GRAPH_CREATE, false) == CN_OK && graphs_row_is(txn, 20, true, 1, 1));
    CN_CHECK(graph_op(txn, 20, STORE_GRAPH_CREATE, false) == CN_ERR_SEMANTIC);
    CN_CHECK(graph_op(txn, 20, STORE_GRAPH_CREATE, true) == CN_OK && graphs_row_is(txn, 20, true, 1, 1));
    CN_CHECK(quad_put(txn, 1, 2, 3, 20, &fresh) == CN_OK && quad_put(txn, 4, 2, 3, 20, &fresh) == CN_OK);
    CN_CHECK(graph_op(txn, 20, STORE_GRAPH_CLEAR, false) == CN_OK && orders_agree(txn, 20, 0));
    CN_CHECK(stat(txn, G, STAT_QUADS, 0, 20) == 0 && graphs_row_is(txn, 20, true, 1, 1));
    CN_CHECK(graph_op(txn, 20, STORE_GRAPH_CREATE, false) == CN_ERR_SEMANTIC);
    CN_CHECK(end_commit(test, txn));

    txn = begin_stmt(test);
    CN_CHECK(txn != nullptr && graph_op(txn, 20, STORE_GRAPH_CREATE, false) == CN_ERR_SEMANTIC);
    txn_rollback(txn);
    txn = begin_stmt(test);
    CN_CHECK(txn != nullptr && quad_put(txn, 1, 2, 3, 20, &fresh) == CN_OK);
    CN_CHECK(graph_op(txn, 20, STORE_GRAPH_DROP, false) == CN_OK && orders_agree(txn, 20, 0));
    CN_CHECK(graphs_row_is(txn, 20, true, FMT_GRAPHS_DROPPED, 1));
    CN_CHECK(graph_op(txn, 20, STORE_GRAPH_DROP, false) == CN_ERR_ENTITY_NOT_FOUND);
    CN_CHECK(graph_op(txn, 20, STORE_GRAPH_DROP, true) == CN_OK);
    CN_CHECK(graph_op(txn, 20, STORE_GRAPH_CLEAR, false) == CN_ERR_ENTITY_NOT_FOUND);
    CN_CHECK(graph_op(txn, 20, STORE_GRAPH_CLEAR, true) == CN_OK);
    CN_CHECK(end_commit(test, txn));

    // A re-create and a first quad after a drop each move past the newest generation.
    txn = begin_stmt(test);
    CN_CHECK(txn != nullptr && graph_op(txn, 20, STORE_GRAPH_CREATE, false) == CN_OK);
    CN_CHECK(graphs_row_is(txn, 20, true, FMT_GRAPHS_EXPLICIT, 2) &&
             graph_op(txn, 20, STORE_GRAPH_DROP, false) == CN_OK);
    CN_CHECK(quad_put(txn, 1, 2, 3, 20, &fresh) == CN_OK && fresh && graphs_row_is(txn, 20, true, 0, 3));
    CN_CHECK(graph_op(txn, 20, STORE_GRAPH_CREATE, false) == CN_ERR_SEMANTIC);

    // An implicit graph exists while it has quads, and stops with the last one or a CLEAR.
    CN_CHECK(quad_put(txn, 1, 2, 3, 30, &fresh) == CN_OK && quad_put(txn, 5, 2, 3, 30, &fresh) == CN_OK);
    CN_CHECK(graphs_row_is(txn, 30, true, 0, 1) && graph_op(txn, 30, STORE_GRAPH_CREATE, false) == CN_ERR_SEMANTIC);
    CN_CHECK(quad_del(txn, 1, 2, 3, 30, &existed) == CN_OK && existed);
    CN_CHECK(graph_op(txn, 30, STORE_GRAPH_CREATE, false) == CN_ERR_SEMANTIC);
    CN_CHECK(quad_del(txn, 5, 2, 3, 30, &existed) == CN_OK && existed && orders_agree(txn, 30, 0));
    CN_CHECK(graph_op(txn, 30, STORE_GRAPH_DROP, false) == CN_ERR_ENTITY_NOT_FOUND);
    CN_CHECK(graph_op(txn, 30, STORE_GRAPH_CREATE, false) == CN_OK && graphs_row_is(txn, 30, true, 1, 2));
    CN_CHECK(quad_put(txn, 1, 2, 3, 31, &fresh) == CN_OK && graph_op(txn, 31, STORE_GRAPH_CLEAR, false) == CN_OK);
    CN_CHECK(graph_op(txn, 31, STORE_GRAPH_DROP, false) == CN_ERR_ENTITY_NOT_FOUND);
    // The default graph always exists: it can be cleared, but never created or dropped.
    CN_CHECK(quad_put(txn, 9, 9, 9, 0, &fresh) == CN_OK && graph_op(txn, 0, STORE_GRAPH_CLEAR, false) == CN_OK);
    CN_CHECK(orders_agree(txn, 0, 0) && stat(txn, G, STAT_QUADS, 0, 5) == 2);
    CN_CHECK(graph_op(txn, 0, STORE_GRAPH_CREATE, true) == CN_ERR_ARGUMENT);
    CN_CHECK(graph_op(txn, 0, STORE_GRAPH_DROP, true) == CN_ERR_ARGUMENT);
    CN_CHECK(orders_agree(txn, UINT64_MAX, 4));
    CN_CHECK(end_commit(test, txn));
}

/* A DROP and an insert into the same named graph conflict in both orders, and so do an earlier insert and a CLEAR,
 * whether the insert is active or committed after the snapshot. An insert into another graph does not conflict with an
 * active DROP. */
static void quads_drop_race(struct txn_test *test, int *failed)
{
    struct txn *txn = begin_stmt(test);
    bool fresh = false;
    CN_CHECK(txn != nullptr && graph_op(txn, 40, STORE_GRAPH_CREATE, false) == CN_OK);
    CN_CHECK(quad_put(txn, 1, 2, 3, 40, &fresh) == CN_OK && end_commit(test, txn));
    struct txn *dropper = begin_stmt(test), *loader = begin_stmt(test);
    CN_CHECK(dropper != nullptr && loader != nullptr);
    CN_CHECK(graph_op(dropper, 40, STORE_GRAPH_DROP, false) == CN_OK);
    CN_CHECK(quad_put(loader, 7, 2, 3, 41, &fresh) == CN_OK);
    CN_CHECK(refused(loader, quad_put(loader, 6, 2, 3, 40, &fresh), CN_ERR_CONFLICT));
    txn_rollback(dropper);

    for (uint8_t action = STORE_GRAPH_CLEAR; action <= STORE_GRAPH_DROP; action++) {
        loader = begin_stmt(test);
        dropper = begin_stmt(test);
        CN_CHECK(loader != nullptr && dropper != nullptr);
        CN_CHECK(quad_put(loader, 6, 2, 3, 40, &fresh) == CN_OK && fresh);
        CN_CHECK(refused(dropper, graph_op(dropper, 40, action, false), CN_ERR_CONFLICT));
        dropper = begin_stmt(test);
        CN_CHECK(dropper != nullptr && end_commit(test, loader));
        CN_CHECK(refused(dropper, graph_op(dropper, 40, action, false), CN_ERR_CONFLICT));
        txn = begin_stmt(test);
        CN_CHECK(txn != nullptr && quad_del(txn, 6, 2, 3, 40, &fresh) == CN_OK && fresh && end_commit(test, txn));
    }
    txn = begin_stmt(test);
    CN_CHECK(txn != nullptr && stat(txn, G, STAT_QUADS, 0, 40) == 1 && orders_agree(txn, 40, 1));
    CN_CHECK(end_commit(test, txn));
}

/* An RDF literal of a datatype, written as its value encoding and decoded in place. */
static val_ref literal(uint8_t *enc, const char *lexical, uint64_t datatype)
{
    const uint32_t n = (uint32_t)strlen(lexical);
    enc[0] = FMT_TAG_RDF_LITERAL;
    enc[1] = (uint8_t)n;
    memcpy(enc + 2, lexical, n);
    for (uint32_t i = 0; i < 8; i++) enc[2 + n + i] = (uint8_t)(datatype >> (8 * i));
    enc[10 + n] = 0;
    enc[11 + n] = 0;
    val_ref out = {0};
    base_cursor cur = {enc, enc + 12 + n};
    if (!val_decode(&cur, &out) || cur.p != cur.end) out.tag = FMT_TAG_NULL;
    return out;
}

struct enc_sink {
    struct val_sink sink;
    uint8_t buf[64];
    uint32_t len;
};

static cn_status enc_write(struct val_sink *sink, const uint8_t *bytes, uint32_t n)
{
    struct enc_sink *out = (struct enc_sink *)sink;
    if (n > sizeof out->buf - out->len) return CN_ERR_UNSUPPORTED;
    memcpy(out->buf + out->len, bytes, n);
    out->len += n;
    return CN_OK;
}

/* The id of a term gives back its exact encoding. */
static bool term_back(struct txn *txn, uint64_t id, const val_ref *term)
{
    struct enc_sink want = {{enc_write}, {0}, 0}, got = {{enc_write}, {0}, 0};
    return val_encode(term, &want.sink) == CN_OK && store_term_get(txn, G, id, &got.sink) == CN_OK &&
           got.len == want.len && memcmp(got.buf, want.buf, got.len) == 0;
}

/* "01"^^xsd:integer, "1"^^xsd:integer and the native 1 are three terms: the first two come from the dictionary, the
 * last is inline, and each is in its own quad. A datetime past the inline form is a dictionary term beside its inline
 * twin. */
static void quads_terms(struct txn_test *test, int *failed)
{
    struct txn *txn = begin_stmt(test);
    CN_CHECK(txn != nullptr);
    const val_ref xsd_int = {.tag = FMT_TAG_IRI,
                             .u.s = {(const uint8_t *)"http://www.w3.org/2001/XMLSchema#integer", 40}};
    uint64_t datatype = 0;
    struct store_wstate wst = {0};
    struct sch_wait_desc wait = {0};
    cn_status status = CN_OK;
    while ((status = store_intern_n(txn, &wst, &wait, FMT_KS_TERM2ID, 0, G, 0, &xsd_int, 1, &datatype)) == CN_WAIT)
        spin(&wait);
    CN_CHECK(status == CN_OK && datatype >> 63 == 0);
    static uint8_t enc[2][32];
    val_ref terms[5] = {literal(enc[0], "01", datatype),
                        literal(enc[1], "1", datatype),
                        {.tag = FMT_TAG_INTEGER, .u.i = 1},
                        {.tag = FMT_TAG_DATETIME},
                        {.tag = FMT_TAG_DATETIME}};
    terms[3].u.raw[0] = 1;
    terms[4].u.raw[0] = 1;
    terms[4].u.raw[12] = 60;
    CN_CHECK(terms[0].tag == FMT_TAG_RDF_LITERAL && terms[1].tag == FMT_TAG_RDF_LITERAL);
    uint64_t ids[5] = {0};
    memset(&wst, 0, sizeof wst);
    while ((status = store_intern_n(txn, &wst, &wait, FMT_KS_TERM2ID, 0, G, 0, terms, 5, ids)) == CN_WAIT) spin(&wait);
    CN_CHECK(status == CN_OK);
    CN_CHECK(ids[0] >> 63 == 0 && ids[1] >> 63 == 0 && ids[4] >> 63 == 0 && ids[2] >> 62 == 2 && ids[3] >> 62 == 3);
    for (uint32_t i = 0; i < 5; i++) {
        for (uint32_t j = 0; j < i; j++) CN_CHECK(ids[i] != ids[j]);
        bool found = false;
        uint64_t id = 0;
        CN_CHECK(store_term_find(txn, G, &terms[i], &found, &id) == CN_OK && found && id == ids[i]);
        CN_CHECK(term_back(txn, ids[i], &terms[i]));
        bool fresh = false;
        CN_CHECK(quad_put(txn, 60, 61, ids[i], 0, &fresh) == CN_OK && fresh);
    }
    CN_CHECK(stat(txn, G, STAT_QUADS, 61, 0) == 5);
    CN_CHECK(end_commit(test, txn));
}

static void quads_body(void *arg, uint32_t, int *failed)
{
    struct txn_test *test = arg;
    CN_CHECK(graphs_ready(test));
    quads_duplicate(test, failed);
    quads_named_graphs(test, failed);
    quads_drop_race(test, failed);
    quads_terms(test, failed);
}

CN_TEST(u_model_quads)
{
    struct txn_test *test = &keys_test;
    struct store *store = nullptr;
    CN_CHECK(keys_start(test, &store));
    CN_CHECK(buf_test_run(&test->b.s.base, 1, quads_body, test));
    store_close(store);
    txn_test_stop(test);
}

/* ---- Gremlin multi-properties and meta-properties ---- */

static struct store_owner node_owner(uint64_t node)
{
    return (struct store_owner){.kind = FMT_TAG_NODE, .graph = G, .node = node};
}

static struct store_owner rel_owner(uint64_t src, uint64_t type, uint64_t dst, uint64_t rel)
{
    return (struct store_owner){
        .kind = FMT_TAG_RELATIONSHIP, .graph = G, .node = src, .type = type, .dst = dst, .rel_id = rel};
}

static struct store_key pmeta_low(const struct store_owner *owner)
{
    struct store_key key;
    store_key_tag(&key, FMT_KS_PMETA);
    store_key_u64(&key, G);
    store_key_u8(&key, owner->kind);
    store_key_u64(&key, owner->kind == FMT_TAG_RELATIONSHIP ? owner->rel_id : owner->node);
    return key;
}

static cn_status pmeta_put(struct txn *txn, const struct store_owner *owner, uint64_t prop, uint64_t ordinal,
                           uint64_t meta, const char *text)
{
    const val_ref value = text_of(text);
    struct store_wstate wst = {0};
    struct sch_wait_desc wait = {0};
    cn_status status = CN_OK;
    while ((status = store_pmeta_put(txn, &wst, &wait, owner, prop, ordinal, meta, &value)) == CN_WAIT) spin(&wait);
    return status;
}

static cn_status pmeta_del(struct txn *txn, const struct store_owner *owner, uint64_t prop, uint64_t ordinal,
                           uint64_t meta)
{
    struct store_wstate wst = {0};
    struct sch_wait_desc wait = {0};
    cn_status status = CN_OK;
    while ((status = store_pmeta_del(txn, &wst, &wait, owner, prop, ordinal, meta)) == CN_WAIT) spin(&wait);
    return status;
}

/* The value at (ordinal, meta) is text, or absent when text is null. */
static bool pmeta_is(struct txn *txn, const struct store_owner *owner, uint64_t prop, uint64_t ordinal, uint64_t meta,
                     const char *text)
{
    struct store_key key = pmeta_low(owner);
    store_key_u64(&key, prop);
    store_key_u64(&key, ordinal);
    store_key_u64(&key, meta);
    uint8_t val[STORE_DVAL_MAX];
    uint32_t len = 0;
    bool lob = false, found = false;
    if (store_point_read(txn, FMT_KS_PMETA, G, 0, store_key_slice(&key), val, &len, &lob, &found) != CN_OK)
        return false;
    if (text == nullptr || !found) return text == nullptr && !found;
    val_ref got;
    base_cursor cur = {val, val + len};
    return !lob && val_decode(&cur, &got) && got.tag == FMT_TAG_STRING && got.u.s.len == strlen(text) &&
           memcmp(got.u.s.ptr, text, got.u.s.len) == 0;
}

/* The owner's entries of prop (0: of every prop) in key order, as (ordinal, meta) pairs. Returns their number, or
 * UINT32_MAX on an error. */
static uint32_t pmeta_list(struct txn *txn, const struct store_owner *owner, uint64_t prop, uint64_t pairs[][2],
                           uint32_t max)
{
    struct store_key low = pmeta_low(owner);
    if (prop != 0) store_key_u64(&low, prop);
    const struct store_key high = key_after(&low);
    static struct store_key from, last;
    static uint8_t val[STORE_DVAL_MAX];
    from = low;
    uint32_t n = 0, len = 0;
    for (bool more = true, lob = false;; n++) {
        if (store_first_row(txn, FMT_KS_PMETA, G, 0, store_key_slice(&from), store_key_slice(&high), &last, val, &len,
                            &lob, &more) != CN_OK)
            return UINT32_MAX;
        if (!more) return n;
        if (n < max && last.len == 2 + 8 + 1 + 8 * 4)
            for (uint32_t i = 0; i < 8; i++) {
                pairs[n][0] = pairs[n][0] << 8 | last.b[27 + i];
                pairs[n][1] = pairs[n][1] << 8 | last.b[35 + i];
            }
        from = last;
        from.b[from.len++] = 0;
    }
}

enum : uint64_t { META = 501, MULTI = 502 };

/* Ordinals around 2^32 stay apart: a sparse insertion, lookup and deletion at 2^32 - 1, 2^32 and 2^32 + 1 never touches
 * a neighbour, and the entries list in ordinal order. */
static void pmeta_ordinals(struct txn_test *test, const struct store_owner *owner, int *failed)
{
    static const uint64_t wide[3] = {(1ULL << 32) - 1, 1ULL << 32, (1ULL << 32) + 1};
    static const char *const texts[3] = {"below", "at", "above"};
    struct txn *txn = begin_stmt(test);
    CN_CHECK(txn != nullptr);
    for (uint32_t i = 0; i < 3; i++) CN_CHECK(pmeta_put(txn, owner, MULTI, wide[i], 0, texts[i]) == CN_OK);
    CN_CHECK(pmeta_put(txn, owner, MULTI, wide[1], META, "meta at 2^32") == CN_OK);
    for (uint32_t i = 0; i < 3; i++) CN_CHECK(pmeta_is(txn, owner, MULTI, wide[i], 0, texts[i]));
    // Neither the low 32 bits nor the next ordinal holds anything.
    CN_CHECK(pmeta_is(txn, owner, MULTI, 0, 0, nullptr) && pmeta_is(txn, owner, MULTI, 1, 0, nullptr));
    CN_CHECK(pmeta_is(txn, owner, MULTI, (1ULL << 32) + 2, 0, nullptr));
    CN_CHECK(end_commit(test, txn));
    txn = begin_stmt(test);
    CN_CHECK(txn != nullptr && pmeta_del(txn, owner, MULTI, wide[1], 0) == CN_OK);
    CN_CHECK(pmeta_is(txn, owner, MULTI, wide[1], 0, nullptr));
    CN_CHECK(pmeta_is(txn, owner, MULTI, wide[0], 0, texts[0]) && pmeta_is(txn, owner, MULTI, wide[2], 0, texts[2]));
    CN_CHECK(pmeta_is(txn, owner, MULTI, wide[1], META, "meta at 2^32"));
    uint64_t pairs[4][2] = {0};
    CN_CHECK(pmeta_list(txn, owner, MULTI, pairs, 4) == 3);
    CN_CHECK(pairs[0][0] == wide[0] && pairs[1][0] == wide[1] && pairs[1][1] == META && pairs[2][0] == wide[2]);
    CN_CHECK(end_commit(test, txn));
}

static cn_status owner_delete(struct txn *txn, const struct store_owner *owner)
{
    if (owner->kind == FMT_TAG_NODE) return delete_node(txn, owner->node);
    struct store_wstate wst = {0};
    struct sch_wait_desc wait = {0};
    return store_rel_delete(txn, &wst, &wait, G, owner->node, owner->type, owner->dst, owner->rel_id);
}

/* A meta write and the delete of its owner conflict in both orders, with the other side active or committed after the
 * snapshot. Once the owner is gone, no entry of it is left and a write to it finds no owner. */
static void pmeta_owner_race(struct txn_test *test, const struct store_owner *owner, int *failed)
{
    struct txn *meta = begin_stmt(test), *drop = begin_stmt(test);
    CN_CHECK(meta != nullptr && drop != nullptr && pmeta_put(meta, owner, MULTI, 1, 0, "racing") == CN_OK);
    CN_CHECK(refused(drop, owner_delete(drop, owner), CN_ERR_CONFLICT));
    txn_rollback(meta);
    drop = begin_stmt(test);
    meta = begin_stmt(test);
    CN_CHECK(drop != nullptr && meta != nullptr && owner_delete(drop, owner) == CN_OK);
    CN_CHECK(refused(meta, pmeta_put(meta, owner, MULTI, 1, 0, "racing"), CN_ERR_CONFLICT));
    txn_rollback(drop);

    drop = begin_stmt(test);
    meta = begin_stmt(test);
    CN_CHECK(drop != nullptr && meta != nullptr && pmeta_put(meta, owner, MULTI, 1, 0, "kept") == CN_OK);
    CN_CHECK(end_commit(test, meta));
    CN_CHECK(refused(drop, owner_delete(drop, owner), CN_ERR_CONFLICT));
    meta = begin_stmt(test);
    drop = begin_stmt(test);
    CN_CHECK(drop != nullptr && meta != nullptr && owner_delete(drop, owner) == CN_OK && end_commit(test, drop));
    CN_CHECK(refused(meta, pmeta_put(meta, owner, MULTI, 2, 0, "late"), CN_ERR_CONFLICT));

    struct txn *txn = begin_stmt(test);
    uint64_t pairs[2][2] = {0};
    CN_CHECK(txn != nullptr && pmeta_list(txn, owner, 0, pairs, 2) == 0);
    CN_CHECK(pmeta_put(txn, owner, MULTI, 1, 0, "orphan") == CN_ERR_ENTITY_NOT_FOUND);
    CN_CHECK(pmeta_list(txn, owner, 0, pairs, 2) == 0);
    txn_rollback(txn);
}

/* A second value with no meta-property, a meta-property on ordinal 0 and one on ordinal 2, beside the ordinary first
 * value. A relationship keeps its own. Deletes of the owners tombstone them all. */
static void gremlin_body(void *arg, uint32_t, int *failed)
{
    struct txn_test *test = arg;
    CN_CHECK(graphs_ready(test));
    struct txn *txn = begin_stmt(test);
    CN_CHECK(txn != nullptr);
    const uint64_t name = name_id(txn, FMT_NAME_PROPERTY, "name"), knows = name_id(txn, FMT_NAME_RTYPE, "KNOWS");
    CN_CHECK(name != 0 && knows != 0);
    uint64_t node = 0, other = 0, rel = 0;
    CN_CHECK(node_in(txn, G, 0, &node) == CN_OK && node_in(txn, G, 0, &other) == CN_OK);
    const val_ref first = text_of("first");
    CN_CHECK(set_prop(txn, node, name, &first) == CN_OK);
    const struct store_owner on_node = node_owner(node);
    CN_CHECK(pmeta_put(txn, &on_node, name, 1, 0, "second") == CN_OK);
    CN_CHECK(pmeta_put(txn, &on_node, name, 0, META, "meta of first") == CN_OK);
    CN_CHECK(pmeta_put(txn, &on_node, name, 2, 0, "third") == CN_OK);
    CN_CHECK(pmeta_put(txn, &on_node, name, 2, META, "meta of third") == CN_OK);
    struct store_wstate wst = {0};
    struct sch_wait_desc wait = {0};
    CN_CHECK(store_rel_create(txn, &wst, &wait, G, node, knows, other, &rel) == CN_OK);
    const struct store_owner on_rel = rel_owner(node, knows, other, rel), node_as_rel = node_owner(rel);
    CN_CHECK(pmeta_put(txn, &on_rel, name, 1ULL << 32, 0, "edge value") == CN_OK);
    CN_CHECK(end_commit(test, txn));

    txn = begin_stmt(test);
    CN_CHECK(txn != nullptr);
    CN_CHECK(pmeta_is(txn, &on_node, name, 1, 0, "second") && pmeta_is(txn, &on_node, name, 1, META, nullptr));
    CN_CHECK(pmeta_is(txn, &on_node, name, 0, META, "meta of first") && pmeta_is(txn, &on_node, name, 0, 0, nullptr));
    CN_CHECK(pmeta_is(txn, &on_node, name, 2, 0, "third") && pmeta_is(txn, &on_node, name, 2, META, "meta of third"));
    CN_CHECK(pmeta_is(txn, &on_rel, name, 1ULL << 32, 0, "edge value"));
    CN_CHECK(pmeta_is(txn, &node_as_rel, name, 1ULL << 32, 0, nullptr));
    uint64_t pairs[4][2] = {0};
    CN_CHECK(pmeta_list(txn, &on_node, name, pairs, 4) == 4);
    CN_CHECK(pairs[0][0] == 0 && pairs[0][1] == META && pairs[1][0] == 1 && pairs[1][1] == 0);
    CN_CHECK(pairs[2][0] == 2 && pairs[2][1] == 0 && pairs[3][0] == 2 && pairs[3][1] == META);
    CN_CHECK(end_commit(test, txn));

    pmeta_ordinals(test, &on_node, failed);

    txn = begin_stmt(test);
    CN_CHECK(txn != nullptr);
    memset(&wst, 0, sizeof wst);
    CN_CHECK(store_rel_delete(txn, &wst, &wait, G, node, knows, other, rel) == CN_OK);
    CN_CHECK(pmeta_list(txn, &on_rel, 0, pairs, 4) == 0);
    CN_CHECK(delete_node(txn, node) == CN_OK && pmeta_list(txn, &on_node, 0, pairs, 4) == 0);
    CN_CHECK(end_commit(test, txn));

    txn = begin_stmt(test);
    uint64_t lone = 0, src = 0, dst = 0, edge = 0;
    CN_CHECK(txn != nullptr && node_in(txn, G, 0, &lone) == CN_OK && node_in(txn, G, 0, &src) == CN_OK);
    memset(&wst, 0, sizeof wst);
    CN_CHECK(node_in(txn, G, 0, &dst) == CN_OK &&
             store_rel_create(txn, &wst, &wait, G, src, knows, dst, &edge) == CN_OK);
    CN_CHECK(end_commit(test, txn));
    const struct store_owner race_node = node_owner(lone), race_rel = rel_owner(src, knows, dst, edge);
    pmeta_owner_race(test, &race_rel, failed);
    pmeta_owner_race(test, &race_node, failed);
}

CN_TEST(u_model_gremlin_meta)
{
    struct txn_test *test = &keys_test;
    struct store *store = nullptr;
    CN_CHECK(keys_start(test, &store));
    CN_CHECK(buf_test_run(&test->b.s.base, 1, gremlin_body, test));
    store_close(store);
    txn_test_stop(test);
}

/* ---- foreign keys ---- */

/* A uniqueness constraint over props of label (parent 0), or a foreign key from them to the constraint parent, as the
 * catalog stores it. */
static bool put_constraint(struct txn *txn, uint64_t id, uint64_t label, uint64_t key_index, const uint64_t *props,
                           uint8_t n, uint64_t parent)
{
    uint8_t body[1 + 8 * 3 + 4 + 8 * CAT_PROPS_MAX + 2 + 8];
    uint8_t key[11] = {FMT_KS_CATALOG >> 8, FMT_KS_CATALOG & 0xFF, CAT_CONSTRAINT};
    base_wcursor out = {body, body + sizeof body};
    bool ok = base_wr_u8(&out, 0) && base_wr_u64le(&out, G) && base_wr_u64le(&out, label) &&
              base_wr_u64le(&out, key_index) &&
              base_wr_u8(&out, parent != 0 ? CAT_CONSTRAINT_FOREIGN_KEY : CAT_CONSTRAINT_UNIQUE) &&
              base_wr_u8(&out, CAT_ELEM_NODE) && base_wr_u8(&out, parent == 0 ? 1 : 0) && base_wr_u8(&out, n);
    for (uint32_t i = 0; i < n; i++) ok = ok && base_wr_u64le(&out, props[i]);
    ok = ok && base_wr_u16le(&out, parent != 0 ? 8 : 0) && (parent == 0 || base_wr_u64le(&out, parent));
    for (uint32_t i = 0; i < 8; i++) key[3 + i] = (uint8_t)(id >> (56 - 8 * i));
    struct store_wstate wst = {0};
    struct sch_wait_desc wait = {0};
    const val_ref val = {.tag = FMT_TAG_BYTES, .u.s = {body, (size_t)(out.p - body)}};
    return ok && store_put(txn, &wst, &wait, (cn_slice){key, sizeof key}, &val) == CN_OK;
}

/* The visible entries of tag's index for the tuple values[0..n). *owner is the owner of the last one. */
static uint32_t entries_of(struct txn *txn, uint16_t tag, uint64_t index, const val_ref *values, uint32_t n,
                           uint64_t *owner)
{
    static struct store_key low, last;
    uint8_t high[FMT_KEY_MAX];
    uint32_t low_len = 0, high_len = 0;
    if (store_index_range(txn, G, index, values, n, low.b, &low_len, high, &high_len) != CN_OK) return UINT32_MAX;
    // KS_KEY and KS_FKEY share the component of the tuple, so the range of the probe serves both.
    low.len = (uint16_t)low_len;
    low.b[0] = high[0] = (uint8_t)(tag >> 8);
    low.b[1] = high[1] = (uint8_t)tag;
    const uint32_t found = rows_in(txn, tag, index, &low, (cn_slice){high, high_len}, &last);
    *owner = 0;
    for (uint32_t i = last.len - 8u; found != 0 && found != UINT32_MAX && i < last.len; i++)
        *owner = *owner << 8 | last.b[i];
    return found;
}

enum : uint64_t { PARENT_KEY = 7101, CHILD_KEY = 7103 };

static bool names_constraint(const struct txn_test *test, const char *name)
{
    const struct base_error *err = test->b.ctx.error;
    return err->name_len == strlen(name) && memcmp(err->names[0], name, err->name_len) == 0;
}

struct fk_world {
    uint64_t members, orders, uid, ref, age;
    uint64_t ann, bob, cy, o1, o2, bare;
};

/* KS_FKEY holds one entry per child row whose referenced value is present, and none for a null or an unlabeled node.
 * The entry follows the changes, the label removal and the delete of the child. */
static void fk_entries(struct txn_test *test, struct fk_world *world, int *failed)
{
    const val_ref key_p = text_of("p"), key_q = text_of("q"), key_r = text_of("r");
    struct txn *txn = begin_stmt(test);
    uint64_t child = 0;
    CN_CHECK(txn != nullptr && node_in(txn, G, world->members, &world->ann) == CN_OK &&
             set_prop(txn, world->ann, world->uid, &key_p) == CN_OK);
    CN_CHECK(node_in(txn, G, world->members, &world->bob) == CN_OK &&
             set_prop(txn, world->bob, world->uid, &key_q) == CN_OK);
    CN_CHECK(node_in(txn, G, world->members, &world->cy) == CN_OK &&
             set_prop(txn, world->cy, world->uid, &key_r) == CN_OK);
    CN_CHECK(node_in(txn, G, world->orders, &world->o1) == CN_OK &&
             set_prop(txn, world->o1, world->ref, &key_p) == CN_OK);
    CN_CHECK(node_in(txn, G, world->orders, &world->o2) == CN_OK && node_in(txn, G, 0, &world->bare) == CN_OK);
    CN_CHECK(set_prop(txn, world->bare, world->ref, &key_p) == CN_OK);
    CN_CHECK(entries_of(txn, FMT_KS_FKEY, CHILD_KEY, &key_p, 1, &child) == 1 && child == world->o1);
    CN_CHECK(entries_of(txn, FMT_KS_KEY, PARENT_KEY, &key_p, 1, &child) == 1 && child == world->ann);
    CN_CHECK(store_stmt_check(txn) == CN_OK && end_commit(test, txn));

    // A second child of one value, then a move to another value.
    txn = begin_stmt(test);
    CN_CHECK(txn != nullptr && set_prop(txn, world->o2, world->ref, &key_p) == CN_OK);
    CN_CHECK(entries_of(txn, FMT_KS_FKEY, CHILD_KEY, &key_p, 1, &child) == 2);
    CN_CHECK(set_prop(txn, world->o1, world->ref, &key_q) == CN_OK &&
             entries_of(txn, FMT_KS_FKEY, CHILD_KEY, &key_p, 1, &child) == 1);
    CN_CHECK(child == world->o2 && entries_of(txn, FMT_KS_FKEY, CHILD_KEY, &key_q, 1, &child) == 1 &&
             child == world->o1);
    CN_CHECK(store_stmt_check(txn) == CN_OK && end_commit(test, txn));

    // A null, a lost label and a delete each take the entry away, and no check is left for them.
    for (uint32_t round = 0; round < 3; round++) {
        txn = begin_stmt(test);
        CN_CHECK(txn != nullptr);
        const cn_status status = round == 0   ? set_prop(txn, world->o2, world->ref, nullptr)
                                 : round == 1 ? set_labels(txn, world->o2, 0)
                                              : delete_node(txn, world->o2);
        CN_CHECK(status == CN_OK && entries_of(txn, FMT_KS_FKEY, CHILD_KEY, &key_p, 1, &child) == 0);
        CN_CHECK(delete_node(txn, world->ann) == CN_OK && store_stmt_check(txn) == CN_OK);
        txn_rollback(txn);
    }
}

/* At the end of the statement a visible child needs a visible parent (NO ACTION): an orphan child, and a parent deleted
 * or re-keyed under a child, are refused by name. Any order inside the statement that ends consistent is accepted. */
static void fk_statement_end(struct txn_test *test, const struct fk_world *world, int *failed)
{
    const val_ref key_p = text_of("p"), key_q = text_of("q"), none = text_of("none");
    uint64_t late = 0;
    // The write itself passes, and only the end refuses.
    struct txn *txn = begin_stmt(test);
    CN_CHECK(txn != nullptr && set_prop(txn, world->o2, world->ref, &none) == CN_OK);
    CN_CHECK(refused(txn, store_stmt_check(txn), CN_ERR_CONSTRAINT) && names_constraint(test, "order_member"));
    txn = begin_stmt(test);
    CN_CHECK(txn != nullptr && delete_node(txn, world->ann) == CN_OK);
    CN_CHECK(refused(txn, store_stmt_check(txn), CN_ERR_CONSTRAINT) && names_constraint(test, "order_member"));
    txn = begin_stmt(test);
    CN_CHECK(txn != nullptr && set_prop(txn, world->ann, world->uid, &none) == CN_OK);
    CN_CHECK(refused(txn, store_stmt_check(txn), CN_ERR_CONSTRAINT));
    txn = begin_stmt(test);
    CN_CHECK(txn != nullptr && set_labels(txn, world->ann, 0) == CN_OK);
    CN_CHECK(refused(txn, store_stmt_check(txn), CN_ERR_CONSTRAINT));
    // One of two parent changes leaves an orphan, and the end still finds it.
    txn = begin_stmt(test);
    CN_CHECK(txn != nullptr && delete_node(txn, world->ann) == CN_OK && delete_node(txn, world->o2) == CN_OK);
    CN_CHECK(delete_node(txn, world->bob) == CN_OK);
    CN_CHECK(refused(txn, store_stmt_check(txn), CN_ERR_CONSTRAINT));

    // A child before its parent, a parent gone before its child, a re-point before the old parent goes, and a parent
    // replaced by a new holder of its value.
    txn = begin_stmt(test);
    CN_CHECK(txn != nullptr && set_prop(txn, world->o2, world->ref, &none) == CN_OK);
    CN_CHECK(node_in(txn, G, world->members, &late) == CN_OK && set_prop(txn, late, world->uid, &none) == CN_OK);
    CN_CHECK(store_stmt_check(txn) == CN_OK);
    txn_rollback(txn);
    txn = begin_stmt(test);
    CN_CHECK(txn != nullptr && delete_node(txn, world->ann) == CN_OK && delete_node(txn, world->o2) == CN_OK);
    CN_CHECK(store_stmt_check(txn) == CN_OK);
    txn_rollback(txn);
    txn = begin_stmt(test);
    CN_CHECK(txn != nullptr && set_prop(txn, world->o1, world->ref, &key_p) == CN_OK &&
             delete_node(txn, world->bob) == CN_OK);
    CN_CHECK(store_stmt_check(txn) == CN_OK);
    txn_rollback(txn);
    txn = begin_stmt(test);
    CN_CHECK(txn != nullptr && delete_node(txn, world->ann) == CN_OK);
    CN_CHECK(node_in(txn, G, world->members, &late) == CN_OK && set_prop(txn, late, world->uid, &key_p) == CN_OK);
    CN_CHECK(store_stmt_check(txn) == CN_OK);
    txn_rollback(txn);
    // A node outside the child label references nothing, so its value needs no parent.
    txn = begin_stmt(test);
    CN_CHECK(txn != nullptr && set_prop(txn, world->bare, world->ref, &none) == CN_OK &&
             store_stmt_check(txn) == CN_OK);
    CN_CHECK(set_prop(txn, world->bob, world->uid, &key_q) == CN_OK && store_stmt_check(txn) == CN_OK);
    txn_rollback(txn);
}

/* A new child conflicts with the delete or re-key of its parent across writers, both while the other is active and when
 * it committed after the snapshot. A parent change that keeps the value does not conflict. */
static void fk_conflicts(struct txn_test *test, struct fk_world *world, int *failed)
{
    const val_ref key_p = text_of("p"), key_r = text_of("r"), gone = text_of("gone");
    const val_ref ten = {.tag = FMT_TAG_INTEGER, .u.i = 10};
    for (uint32_t round = 0; round < 4; round++) {
        struct txn *parent = begin_stmt(test), *child = begin_stmt(test);
        CN_CHECK(parent != nullptr && child != nullptr);
        const bool committed = round >= 2;
        if (round % 2 == 0) {
            // The parent goes first, and the child write meets its tombstone.
            CN_CHECK(delete_node(parent, world->cy) == CN_OK);
            if (committed) CN_CHECK(store_stmt_check(parent) == CN_OK && end_commit(test, parent));
            CN_CHECK(refused(child, set_prop(child, world->o2, world->ref, &key_r), CN_ERR_CONFLICT));
        } else {
            // child first, parent re-key meets entry.
            CN_CHECK(set_prop(child, world->o2, world->ref, &key_r) == CN_OK);
            if (committed) CN_CHECK(store_stmt_check(child) == CN_OK && end_commit(test, child));
            CN_CHECK(refused(parent, set_prop(parent, world->cy, world->uid, &gone), CN_ERR_CONFLICT));
        }
        if (!committed) txn_rollback(round % 2 == 0 ? parent : child);
        if (round == 2) {
            // cy is gone now, and a new holder of r takes its place for the last round.
            struct txn *txn = begin_stmt(test);
            uint64_t again = 0;
            CN_CHECK(txn != nullptr && node_in(txn, G, world->members, &again) == CN_OK);
            CN_CHECK(set_prop(txn, again, world->uid, &key_r) == CN_OK && end_commit(test, txn));
            world->cy = again;
        }
    }
    struct txn *parent = begin_stmt(test), *child = begin_stmt(test);
    CN_CHECK(parent != nullptr && child != nullptr && set_prop(child, world->o1, world->ref, &key_p) == CN_OK);
    CN_CHECK(set_prop(parent, world->ann, world->age, &ten) == CN_OK && store_stmt_check(child) == CN_OK);
    txn_rollback(child);
    txn_rollback(parent);
}

static void fk_body(void *arg, uint32_t, int *failed)
{
    struct txn_test *test = arg;
    CN_CHECK(graphs_ready(test));
    static struct fk_world world;
    struct txn *txn = begin_stmt(test);
    CN_CHECK(txn != nullptr);
    const uint64_t member = name_id(txn, FMT_NAME_LABEL, "Member"), order = name_id(txn, FMT_NAME_LABEL, "Order");
    world.uid = name_id(txn, FMT_NAME_PROPERTY, "uid");
    world.ref = name_id(txn, FMT_NAME_PROPERTY, "member");
    world.age = name_id(txn, FMT_NAME_PROPERTY, "age");
    const uint64_t con = name_id(txn, FMT_NAME_SCHEMA, "member_uid"),
                   fk_id = name_id(txn, FMT_NAME_SCHEMA, "order_member");
    world.members = label_set(txn, member);
    world.orders = label_set(txn, order);
    CN_CHECK(world.uid != 0 && world.ref != 0 && world.age != 0 && con != 0 && fk_id != 0 && world.members != 0 &&
             world.orders != 0);
    CN_CHECK(put_constraint(txn, con, member, PARENT_KEY, &world.uid, 1, 0));
    CN_CHECK(put_constraint(txn, fk_id, order, CHILD_KEY, &world.ref, 1, con) && end_commit(test, txn));
    fk_entries(test, &world, failed);
    fk_statement_end(test, &world, failed);
    fk_conflicts(test, &world, failed);
}

CN_TEST(u_model_foreign_key)
{
    struct txn_test *test = &keys_test;
    struct store *store = nullptr;
    CN_CHECK(keys_start(test, &store));
    CN_CHECK(buf_test_run(&test->b.s.base, 1, fk_body, test));
    store_close(store);
    txn_test_stop(test);
}

/* ---- long foreign-key tuples ---- */

enum : uint32_t { MIB = 1u << 20, CHUNK = 1u << 16 };
enum : uint64_t { TUPLE_KEY = 7201, TUPLE_FK = 7203 };
/* tag, graph and index, cut tuple, owner. */
enum : uint32_t { ENTRY_BYTES = 18 + FMT_KEY_CUT_PREFIX + 2 + FMT_KEY_HASH_BYTES + 8 };
static_assert(ENTRY_BYTES <= FMT_KEY_MAX);

/* A temp large string of MIB bytes of fill whose last byte is last. */
static val_ref mib_string(struct txn_test *test, struct val_builder *builder, uint8_t fill, uint8_t last)
{
    static uint8_t chunk[CHUNK];
    memset(chunk, fill, sizeof chunk);
    val_ref out = {0};
    if (val_builder_init(builder, &test->b.ctx, FMT_TAG_STRING) != CN_OK) return out;
    for (uint32_t at = 0; at < MIB; at += CHUNK) {
        chunk[CHUNK - 1] = at + CHUNK == MIB ? last : fill;
        if (val_builder_append(builder, (cn_slice){chunk, CHUNK}) != CN_OK) return out;
    }
    if (val_builder_finish(builder, &out) != CN_OK) out.tag = FMT_TAG_NULL;
    return out;
}

/* Puts every visible entry of tag's index, up to max, into keys. */
static uint32_t all_entries(struct txn *txn, uint16_t tag, uint64_t index, struct store_key *keys, uint32_t max)
{
    static struct store_key low, from;
    static uint8_t val[STORE_DVAL_MAX];
    store_key_ids(&low, tag, (const uint64_t[]){G, index}, 2);
    from = low;
    uint32_t n = 0, len = 0;
    for (bool more = true, lob = false;; n++) {
        struct store_key *out = &keys[n < max ? n : max - 1];
        if (store_first_row(txn, tag, G, index, store_key_slice(&from), (cn_slice){nullptr, 0}, out, val, &len, &lob,
                            &more) != CN_OK)
            return UINT32_MAX;
        if (!more) return n;
        from = *out;
        from.b[from.len++] = 0;
    }
}

static uint64_t key_owner(const struct store_key *key)
{
    uint64_t owner = 0;
    for (uint32_t i = key->len - 8u; i < key->len; i++) owner = owner << 8 | key->b[i];
    return owner;
}

/* The component of the tuple in an entry: past tag, graph and index, before the owner. */
static bool same_component(const struct store_key *lhs, const struct store_key *rhs)
{
    return lhs->len == rhs->len && memcmp(lhs->b + 18, rhs->b + 18, lhs->len - 18u - 8u) == 0;
}

/* Two parents keyed by two 1 MiB strings whose tuples share far more than 400 bytes, under a constant hash: each child
 * entry is cut to the same 418 bytes as the entries of the parents, and the end check finds the right parent by the
 * full tuple. */
static void long_tuple_body(void *arg, uint32_t, int *failed)
{
    struct txn_test *test = arg;
    CN_CHECK(graphs_ready(test));
    void (*saved)(const uint8_t[16], struct fmt_hash_state *, cn_slice, bool, uint8_t[16]) = fmt_key_hash;
    fmt_key_hash = constant_hash;
    static struct val_builder builders[4];
    memset(builders, 0, sizeof builders);
    const val_ref bank1 = mib_string(test, &builders[0], 'x', '1'), bank2 = mib_string(test, &builders[1], 'x', '2');
    const val_ref bank3 = mib_string(test, &builders[2], 'x', '3'), iban = mib_string(test, &builders[3], 'y', 'y');
    CN_CHECK(bank1.tag == FMT_TAG_LOB_REF && bank2.tag == FMT_TAG_LOB_REF && bank3.tag == FMT_TAG_LOB_REF &&
             iban.tag == FMT_TAG_LOB_REF);
    struct txn *txn = begin_stmt(test);
    CN_CHECK(txn != nullptr);
    const uint64_t parent = name_id(txn, FMT_NAME_LABEL, "Account"), child = name_id(txn, FMT_NAME_LABEL, "Transfer");
    const uint64_t keys[2] = {name_id(txn, FMT_NAME_PROPERTY, "bank"), name_id(txn, FMT_NAME_PROPERTY, "iban")};
    const uint64_t refs[2] = {name_id(txn, FMT_NAME_PROPERTY, "to_bank"), name_id(txn, FMT_NAME_PROPERTY, "to_iban")};
    const uint64_t pk_id = name_id(txn, FMT_NAME_SCHEMA, "account_key"),
                   fk_id = name_id(txn, FMT_NAME_SCHEMA, "transfer_to");
    const uint64_t parents = label_set(txn, parent), children = label_set(txn, child);
    CN_CHECK(keys[0] < keys[1] && refs[0] < refs[1] && pk_id != 0 && fk_id != 0 && parents != 0 && children != 0);
    CN_CHECK(put_constraint(txn, pk_id, parent, TUPLE_KEY, keys, 2, 0));
    CN_CHECK(put_constraint(txn, fk_id, child, TUPLE_FK, refs, 2, pk_id) && end_commit(test, txn));

    uint64_t acct1 = 0, acct2 = 0, xfer1 = 0, xfer2 = 0, xfer3 = 0;
    txn = begin_stmt(test);
    CN_CHECK(txn != nullptr && node_in(txn, G, parents, &acct1) == CN_OK && node_in(txn, G, parents, &acct2) == CN_OK);
    CN_CHECK(set_prop(txn, acct1, keys[0], &bank1) == CN_OK && set_prop(txn, acct1, keys[1], &iban) == CN_OK);
    CN_CHECK(set_prop(txn, acct2, keys[0], &bank2) == CN_OK && set_prop(txn, acct2, keys[1], &iban) == CN_OK);
    CN_CHECK(node_in(txn, G, children, &xfer1) == CN_OK && node_in(txn, G, children, &xfer2) == CN_OK);
    CN_CHECK(set_prop(txn, xfer1, refs[0], &bank1) == CN_OK && set_prop(txn, xfer1, refs[1], &iban) == CN_OK);
    CN_CHECK(set_prop(txn, xfer2, refs[0], &bank2) == CN_OK && set_prop(txn, xfer2, refs[1], &iban) == CN_OK);
    CN_CHECK(store_stmt_check(txn) == CN_OK && end_commit(test, txn));

    // Every entry is the 400 bytes, 0xFF 0xFF and the hash, then its owner: 444 bytes, all with one component.
    static struct store_key parent_keys[3], child_keys[3];
    txn = begin_stmt(test);
    CN_CHECK(txn != nullptr && all_entries(txn, FMT_KS_KEY, TUPLE_KEY, parent_keys, 3) == 2);
    CN_CHECK(all_entries(txn, FMT_KS_FKEY, TUPLE_FK, child_keys, 3) == 2);
    for (uint32_t i = 0; i < 2; i++) {
        CN_CHECK(child_keys[i].len == ENTRY_BYTES);
        CN_CHECK(same_component(&child_keys[i], &parent_keys[0]) && same_component(&child_keys[i], &parent_keys[1]));
        const uint8_t *cut = child_keys[i].b + 18 + FMT_KEY_CUT_PREFIX;
        CN_CHECK(cut[0] == 0xFF && cut[1] == 0xFF && cut[2] == 0x5A && cut[17] == 0x5A);
        CN_CHECK(child_keys[i].b[18] == FMT_RANK_LIST && child_keys[i].b[18 + FMT_KEY_CUT_PREFIX - 1] == 'x');
    }
    CN_CHECK(key_owner(&child_keys[0]) == xfer1 && key_owner(&child_keys[1]) == xfer2);
    // A tuple with no parent shares every cut byte with both parents, and is refused.
    CN_CHECK(node_in(txn, G, children, &xfer3) == CN_OK && set_prop(txn, xfer3, refs[0], &bank3) == CN_OK);
    CN_CHECK(set_prop(txn, xfer3, refs[1], &iban) == CN_OK);
    CN_CHECK(refused(txn, store_stmt_check(txn), CN_ERR_CONSTRAINT) && names_constraint(test, "transfer_to"));
    // Each child holds to its own parent: xfer2 is an orphan once acct2 goes, whatever acct1 shares with it.
    txn = begin_stmt(test);
    CN_CHECK(txn != nullptr && delete_node(txn, acct2) == CN_OK);
    CN_CHECK(refused(txn, store_stmt_check(txn), CN_ERR_CONSTRAINT));
    txn = begin_stmt(test);
    CN_CHECK(txn != nullptr && delete_node(txn, acct1) == CN_OK);
    CN_CHECK(refused(txn, store_stmt_check(txn), CN_ERR_CONSTRAINT));
    txn = begin_stmt(test);
    CN_CHECK(txn != nullptr && delete_node(txn, acct1) == CN_OK && delete_node(txn, xfer1) == CN_OK);
    CN_CHECK(store_stmt_check(txn) == CN_OK && end_commit(test, txn));
    fmt_key_hash = saved;
    const val_ref *const values[4] = {&bank1, &bank2, &bank3, &iban};
    for (uint32_t i = 0; i < 4; i++) {
        lob_drop_temp(&test->b.ctx, (const lob_loc *)(const void *)values[i]->u.raw);
        val_builder_close(&builders[i]);
    }
}

CN_TEST(u_model_fkey_long_tuple)
{
    struct txn_test *test = &keys_test;
    struct store *store = nullptr;
    CN_CHECK(keys_start(test, &store));
    CN_CHECK(buf_test_run(&test->b.s.base, 1, long_tuple_body, test));
    store_close(store);
    txn_test_stop(test);
}

/* ---- graph instances ---- */

struct prop_seen {
    uint32_t n;
    uint8_t value[16];
    uint32_t len;
};

static cn_status see_prop(void *ctx, uint64_t, cn_slice value, bool)
{
    struct prop_seen *seen = ctx;
    seen->n++;
    seen->len = value.len < sizeof seen->value ? (uint32_t)value.len : (uint32_t)sizeof seen->value;
    memcpy(seen->value, value.ptr, seen->len);
    return CN_OK;
}

/* The node of graph holds one property, text, or is not visible when text is null. */
static bool node_holds(struct txn *txn, uint64_t graph, uint64_t node, const char *text)
{
    const struct store_owner owner = {.kind = FMT_TAG_NODE, .graph = graph, .node = node};
    struct prop_seen seen = {0};
    const cn_status status = store_element_props(txn, &owner, see_prop, &seen);
    if (text == nullptr) return status == CN_ERR_ENTITY_NOT_FOUND;
    const uint32_t n = (uint32_t)strlen(text);
    return status == CN_OK && seen.n == 1 && seen.len == n + 2 && seen.value[0] == FMT_TAG_STRING &&
           memcmp(seen.value + 2, text, n) == 0;
}

static cn_status replace(struct txn *txn, const struct base_src *name, uint64_t instance)
{
    struct store_wstate wst = {0};
    struct sch_wait_desc wait = {0};
    cn_status status = CN_OK;
    while ((status = store_graph_replace(txn, &wst, &wait, name, instance)) == CN_WAIT) spin(&wait);
    return status;
}

/* Read-only, so its resolves fill the catalog cache. */
static struct txn *begin_read(struct txn_test *test)
{
    struct txn *txn = nullptr;
    uint32_t stmt_no = 0;
    if (txn_begin(test->mgr, 0, nullptr, 1, &txn) != CN_OK) return nullptr;
    return txn_stmt_begin(txn, false, &stmt_no) == CN_OK ? txn : nullptr;
}

static uint64_t resolved(struct txn *txn, const struct base_src *name)
{
    uint64_t graph = 0;
    const cn_status status = store_graph_resolve(txn, name, &graph);
    return status == CN_OK ? graph : status == CN_ERR_ENTITY_NOT_FOUND ? 0 : UINT64_MAX;
}

/* The instance's own KS_GRAPHS(instance, 0) row, with flags 0xFF when there is none. */
static struct fmt_graphs_row instance_row(struct txn *txn, uint64_t instance)
{
    struct fmt_graphs_row row = {.flags = 0xFF};
    struct store_key key;
    store_key_ids(&key, FMT_KS_GRAPHS, (const uint64_t[]){instance, 0}, 2);
    uint8_t val[STORE_DVAL_MAX];
    uint32_t len = 0;
    bool lob = false, found = false;
    if (store_point_read(txn, FMT_KS_GRAPHS, instance, 0, store_key_slice(&key), val, &len, &lob, &found) == CN_OK &&
        found && !lob) {
        base_cursor cur = {val, val + len};
        if (!fmt_graphs_row_decode(&cur, &row)) row.flags = 0xFF;
    }
    return row;
}

/* A transaction that began before a DROP and a re-create keeps resolving the old instance and reading its data whole,
 * whether it first resolves before or after them. A read-only resolve that began after the commit of the DROP finds no
 * graph, and one after the re-create finds the new instance, even with the old instance cached. The row of the old
 * instance turns DROPPED only at a snapshot after the commit. A write from a snapshot before the drop conflicts on the
 * catalog entry. */
static void instance_body(void *arg, uint32_t, int *failed)
{
    struct txn_test *test = arg;
    CN_CHECK(graphs_ready(test));
    const cn_slice gname = {(const uint8_t *)"g", 1};
    const struct base_src gsrc = base_src_slice(&gname);
    struct txn *txn = begin_stmt(test);
    CN_CHECK(txn != nullptr);
    const uint64_t name = name_id(txn, FMT_NAME_PROPERTY, "name");
    uint64_t old_node = 0, new_node = 0, late = 0;
    const val_ref old_v = text_of("old"), new_v = text_of("new");
    CN_CHECK(name != 0 && node_in(txn, G, 0, &old_node) == CN_OK && set_prop(txn, old_node, name, &old_v) == CN_OK);
    CN_CHECK(end_commit(test, txn));

    struct txn *old = begin_read(test), *early = begin_read(test), *stale = begin_stmt(test);
    CN_CHECK(old != nullptr && early != nullptr && stale != nullptr);
    CN_CHECK(resolved(old, &gsrc) == G && node_holds(old, G, old_node, "old"));
    const struct fmt_graphs_row before = instance_row(old, G);
    CN_CHECK(before.flags != 0xFF && (before.flags & FMT_GRAPHS_DROPPED) == 0);
    // A write into the old instance that has not ended would vanish with it.
    struct txn *busy = begin_stmt(test);
    uint64_t kept = 0;
    CN_CHECK(busy != nullptr && node_in(busy, G, 0, &kept) == CN_OK);
    txn = begin_stmt(test);
    CN_CHECK(txn != nullptr && refused(txn, replace(txn, &gsrc, 0), CN_ERR_CONFLICT));
    txn_rollback(busy);
    txn = begin_stmt(test);
    CN_CHECK(txn != nullptr && replace(txn, &gsrc, 0) == CN_OK);
    struct txn *during = begin_read(test);
    CN_CHECK(during != nullptr && resolved(during, &gsrc) == G);
    txn_rollback(during);
    CN_CHECK(end_commit(test, txn));
    struct txn *between = begin_read(test);
    CN_CHECK(between != nullptr && resolved(between, &gsrc) == 0);
    const struct fmt_graphs_row after = instance_row(between, G);
    CN_CHECK((after.flags & FMT_GRAPHS_DROPPED) != 0 && after.flags != 0xFF && after.catalog_id == before.catalog_id);
    CN_CHECK(instance_row(old, G).flags == before.flags && resolved(old, &gsrc) == G);
    txn_rollback(between);

    txn = begin_stmt(test);
    CN_CHECK(txn != nullptr && replace(txn, &gsrc, G_NEW) == CN_OK);
    CN_CHECK(node_in(txn, G_NEW, 0, &new_node) == CN_OK);
    struct store_wstate wst = {0};
    struct sch_wait_desc wait = {0};
    const struct store_owner fresh = {.kind = FMT_TAG_NODE, .graph = G_NEW, .node = new_node};
    CN_CHECK(store_prop_set(txn, &wst, &wait, &fresh, name, &new_v) == CN_OK && end_commit(test, txn));

    CN_CHECK(resolved(old, &gsrc) == G && node_holds(old, G, old_node, "old"));
    CN_CHECK(node_holds(old, G_NEW, new_node, nullptr));
    CN_CHECK(resolved(early, &gsrc) == G && node_holds(early, G, old_node, "old"));
    bool changed = false;
    CN_CHECK(store_graph_changed(old, G, &changed) == CN_OK && changed);
    txn_rollback(early);
    txn_rollback(old);
    for (uint32_t round = 0; round < 2; round++) {
        struct txn *now = begin_read(test);
        CN_CHECK(now != nullptr && resolved(now, &gsrc) == G_NEW && node_holds(now, G_NEW, new_node, "new"));
        CN_CHECK(store_graph_changed(now, G_NEW, &changed) == CN_OK && !changed);
        CN_CHECK((instance_row(now, G_NEW).flags & FMT_GRAPHS_DROPPED) == 0);
        txn_rollback(now);
    }
    CN_CHECK(refused(stale, node_in(stale, G, 0, &late), CN_ERR_CONFLICT));
}

CN_TEST(u_model_graph_instance)
{
    struct txn_test *test = &keys_test;
    struct store *store = nullptr;
    CN_CHECK(keys_start(test, &store));
    CN_CHECK(buf_test_run(&test->b.s.base, 1, instance_body, test));
    store_close(store);
    txn_test_stop(test);
}
