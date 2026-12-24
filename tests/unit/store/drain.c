/* Drain, trim and purge steps over a real delta, transaction manager and store: base shapes, readers across a drain
 * and its trim, counters, large values, the begin gate, maintenance claims and the purge of dropped graph instances. */
#include <string.h>

#include "refused.h"
#include "store_internal.h"
#include "txn_test.h"

#include "cn_test.h"

enum : uint64_t { G = 100, G2 = 101, G3 = 102, STEPS_MAX = 100000 };

static struct txn_test drain_test;
static struct store *drain_store;
static struct store_maint tasks[2];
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

/* A body runs in one turn, so it waits for another worker by spinning. */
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

/* Read-only: it references the current view, which the next drain freezes where it stands. */
static struct txn *begin_ro(struct txn_test *test)
{
    struct txn *txn = nullptr;
    uint32_t stmt_no = 0;
    if (txn_begin(test->mgr, TXN_READ_ONLY, nullptr, 1, &txn) != CN_OK) return nullptr;
    return txn_stmt_begin(txn, false, &stmt_no) == CN_OK ? txn : nullptr;
}

static bool end_commit(struct txn_test *test, struct txn *txn)
{
    if (txn_stmt_end(txn, CN_OK) != CN_OK) return false;
    lock_commits();
    const uint64_t csn = test->next_csn + 1;
    cn_status status = txn_commit_prepare(txn);
    if (status == CN_OK) status = txn_validate_final(txn, csn);
    // The edit of the status row is turned away while the freeze of a drain is pending.
    while (status == CN_OK && txn_id(txn) != 0 &&
           (status = txn_test_status_row(test, txn_id(txn), csn, txn_nonce(txn), 0)) == CN_WAIT) {
        spin(&test->b.wait);
        status = CN_OK;
    }
    if (status == CN_OK) {
        test->next_csn = csn;
        txn_committing(txn, csn);
        txn_publish(test->mgr, &txn, 1);
        txn_end(txn);
    }
    unlock_commits();
    return status == CN_OK;
}

static bool start(struct txn_test *test, uint32_t workers)
{
    const uint8_t key[FMT_KEY_HASH_BYTES] = {7, 8, 9};
    memset(tasks, 0, sizeof tasks);
    if (txn_test_start_n(test, workers, 0) != CN_OK) return false;
    if (store_open(test->b.s.base.runtime, test->mgr, key, 4, 64, &drain_store) != CN_OK) return false;
    if (store_start(drain_store) != CN_OK) return false;
    test->env.store = drain_store;
    test->env.commit = test_commit;
    test->env.stmt_clear = store_stmt_clear;
    return true;
}

static void stop(struct txn_test *test)
{
    store_close(drain_store);
    txn_test_stop(test);
}

static cn_status replace(struct txn *txn, cn_slice name, uint64_t instance)
{
    const struct base_src src = base_src_slice(&name);
    struct store_wstate wst = {0};
    struct sch_wait_desc wait = {0};
    cn_status status = CN_OK;
    while ((status = store_graph_replace(txn, &wst, &wait, &src, instance)) == CN_WAIT) spin(&wait);
    return status;
}

static cn_slice name_of(const char *name)
{
    return (cn_slice){(const uint8_t *)name, strlen(name)};
}

static bool make_graph(struct txn_test *test, uint64_t graph, const char *name)
{
    struct txn *txn = begin_stmt(test);
    return txn != nullptr && replace(txn, name_of(name), graph) == CN_OK && end_commit(test, txn);
}

/* ---- steps ---- */

typedef cn_status step_fn(struct store *, const struct run_ctx *, struct store_maint *, struct sch_wait_desc *);

static cn_status step(step_fn *func, uint32_t task)
{
    struct sch_wait_desc wait = {0};
    cn_status status = CN_OK;
    while ((status = func(drain_store, &drain_test.b.ctx, &tasks[task], &wait)) == CN_WAIT) spin(&wait);
    return status;
}

/* Steps until one reports anything but progress: CN_EOF once nothing is left. */
static cn_status run_out(step_fn *func, uint32_t task)
{
    for (uint64_t i = 0; i < STEPS_MAX; i++) {
        const cn_status status = step(func, task);
        if (status != CN_OK) return status;
    }
    return CN_ERR_BUSY;
}

static cn_status drain_all(void)
{
    return run_out(store_drain_step, 0);
}

static uint64_t rd64(const uint8_t *src)
{
    uint64_t val = 0;
    for (uint32_t i = 0; i < 8; i++) val = val << 8 | src[i];
    return val;
}

static uint32_t rd16le(const uint8_t *src)
{
    return (uint32_t)src[0] | (uint32_t)src[1] << 8;
}

/* The rows of meta under tag (KS_TREEDIR or KS_DRAIN), of the trees of keyspace and graph when they are not 0. */
static uint64_t meta_rows(struct txn_test *test, uint16_t tag, uint16_t keyspace, uint64_t graph)
{
    static bt_cursor cur;
    const uint8_t prefix[2] = {(uint8_t)(tag >> 8), (uint8_t)tag};
    uint64_t n = 0;
    cn_status status =
        bt_seek(&cur, bt_test_pool(&test->b), test->b.s.sm, &test->b.meta.tree, (cn_slice){prefix, 2}, BT_GE);
    for (; status == CN_OK; status = bt_next(&cur)) {
        cn_slice key, val;
        bool lob = false;
        if (bt_entry(&cur, &key, &val, &lob) != CN_OK || key.len < 12 || memcmp(key.ptr, prefix, 2) != 0) break;
        n +=
            (keyspace == 0 || (key.ptr[2] << 8 | key.ptr[3]) == keyspace) && (graph == 0 || rd64(key.ptr + 4) == graph);
    }
    bt_cursor_close(&cur);
    return n;
}

/* Entries of the live delta in graph's base trees, of keyspace alone when it is not 0. */
static uint64_t delta_rows(struct txn_test *test, uint16_t keyspace, uint64_t graph)
{
    static bt_cursor cur;
    const uint8_t none = 0;
    uint64_t n = 0;
    cn_status status =
        bt_seek(&cur, bt_test_pool(&test->b), test->b.s.sm, &test->mgr->delta, (cn_slice){&none, 0}, BT_GE);
    for (; status == CN_OK; status = bt_next(&cur)) {
        cn_slice key, val;
        bool lob = false;
        if (bt_entry(&cur, &key, &val, &lob) != CN_OK) return UINT64_MAX;
        const uint16_t tag = (uint16_t)(key.ptr[0] << 8 | key.ptr[1]);
        const struct fmt_keyspace_info *info = fmt_keyspace(tag);
        if (info == nullptr || info->ks_class == FMT_KS_CLASS_M || store_base_prefix(tag) < 10) continue;
        n += (keyspace == 0 || tag == keyspace) && rd64(key.ptr + 2) == graph;
    }
    bt_cursor_close(&cur);
    return status == CN_EOF ? n : UINT64_MAX;
}

/* ---- rows: KS_HIST keys of a graph, pad bytes then an id, holding integers ---- */

static struct store_key row_key(uint64_t graph, uint64_t id, uint32_t pad)
{
    struct store_key key;
    store_key_tag(&key, FMT_KS_HIST);
    store_key_u64(&key, graph);
    for (uint32_t i = 0; i < pad; i++) store_key_u8(&key, 'P');
    store_key_u64(&key, id);
    return key;
}

/* A put of value, or a delete when it is null. */
static cn_status put_at(struct txn *txn, cn_slice key, const val_ref *value)
{
    struct store_wstate wst = {0};
    struct sch_wait_desc wait = {0};
    cn_status status = CN_OK;
    while ((status = value == nullptr ? store_del(txn, &wst, &wait, key) : store_put(txn, &wst, &wait, key, value)) ==
           CN_WAIT)
        spin(&wait);
    return status;
}

static cn_status put_int(struct txn *txn, uint64_t graph, uint64_t id, uint32_t pad, int64_t value)
{
    const struct store_key key = row_key(graph, id, pad);
    const val_ref val = {.tag = FMT_TAG_INTEGER, .u.i = value};
    return put_at(txn, store_key_slice(&key), &val);
}

static cn_status del_row(struct txn *txn, uint64_t graph, uint64_t id, uint32_t pad)
{
    const struct store_key key = row_key(graph, id, pad);
    return put_at(txn, store_key_slice(&key), nullptr);
}

/* One committed transaction: id * 10 + version at every every-th id of [from, until), or deletes when version is -1. */
static bool write_ids(struct txn_test *test, uint64_t graph, uint64_t from, uint64_t until, uint64_t every,
                      uint32_t pad, int64_t version)
{
    struct txn *txn = begin_stmt(test);
    if (txn == nullptr) return false;
    for (uint64_t id = from; id < until; id += every) {
        const cn_status status =
            version < 0 ? del_row(txn, graph, id, pad) : put_int(txn, graph, id, pad, (int64_t)id * 10 + version);
        if (status != CN_OK) {
            txn_rollback(txn);
            return false;
        }
    }
    return end_commit(test, txn);
}

/* The visible integer of a row, -1 when there is none, -2 on an error. */
static int64_t int_at(struct txn *txn, uint64_t graph, uint64_t id, uint32_t pad)
{
    const struct store_key key = row_key(graph, id, pad);
    uint8_t val[STORE_DVAL_MAX];
    uint32_t len = 0;
    bool lob = false, found = false;
    if (store_point_read(txn, FMT_KS_HIST, graph, 0, store_key_slice(&key), val, &len, &lob, &found) != CN_OK || lob)
        return -2;
    if (!found) return -1;
    val_ref got;
    base_cursor cur = {val, val + len};
    return val_decode(&cur, &got) && got.tag == FMT_TAG_INTEGER ? got.u.i : -2;
}

/* Every id of [from, until) reads version, but each multiple of every reads other (-1: absent). */
static bool ids_are(struct txn *txn, uint64_t graph, uint64_t from, uint64_t until, uint32_t pad, int64_t version,
                    uint64_t every, int64_t other)
{
    for (uint64_t id = from; id < until; id++) {
        const int64_t want = every != 0 && id % every == 0 ? other : version;
        if (int_at(txn, graph, id, pad) != (want < 0 ? -1 : (int64_t)id * 10 + want)) return false;
    }
    return true;
}

static struct store_shape shape_of(struct txn_test *test, uint64_t graph)
{
    struct store_shape shape = {.entries = UINT64_MAX};
    struct txn *txn = begin_ro(test);
    if (txn == nullptr) return shape;
    if (store_tree_shape(txn, FMT_KS_HIST, graph, 0, &shape) != CN_OK) shape.entries = UINT64_MAX;
    txn_rollback(txn);
    return shape;
}

static bool reads(struct txn_test *test, uint64_t graph, uint64_t from, uint64_t until, uint32_t pad, int64_t version,
                  uint64_t every, int64_t other)
{
    struct txn *txn = begin_ro(test);
    const bool ok = txn != nullptr && ids_are(txn, graph, from, until, pad, version, every, other);
    if (txn != nullptr) txn_rollback(txn);
    return ok;
}

/* ---- u_store_drain_shapes ---- */

/* The range end of the first KS_DRAIN row of meta, a base key, when the row is of the KS_HIST tree of graph. */
static bool drain_end(struct txn_test *test, uint64_t graph, uint8_t *end, uint32_t *len)
{
    static bt_cursor cur;
    const uint8_t prefix[2] = {FMT_KS_DRAIN >> 8, FMT_KS_DRAIN & 0xFF};
    bool ok = false;
    cn_slice key, val;
    bool lob = false;
    if (bt_seek(&cur, bt_test_pool(&test->b), test->b.s.sm, &test->b.meta.tree, (cn_slice){prefix, 2}, BT_GE) ==
            CN_OK &&
        bt_entry(&cur, &key, &val, &lob) == CN_OK && key.len >= 12 && memcmp(key.ptr, prefix, 2) == 0 &&
        (key.ptr[2] << 8 | key.ptr[3]) == FMT_KS_HIST && rd64(key.ptr + 4) == graph) {
        struct fmt_drain_row row;
        base_cursor body = {val.ptr, val.ptr + val.len};
        ok = fmt_drain_row_decode(&body, &row);
        *len = (uint32_t)row.range_end.len;
        if (ok) memcpy(end, row.range_end.ptr, row.range_end.len);
    }
    bt_cursor_close(&cur);
    return ok;
}

/* Walks the KS_HIST base tree of graph: version 2 exactly below end (empty: the whole tree), and version 1 above.
 * straddles is set when a leaf holds keys on both sides of end, so the step stopped inside it. */
static bool base_split(struct txn_test *test, uint64_t graph, uint32_t pad, cn_slice end, bool *straddles)
{
    static bt_cursor cur;
    static bt_tree tree;
    struct store_key dir;
    store_key_treedir(&dir, FMT_KS_HIST, graph, 0);
    cn_slice key, val;
    bool lob = false;
    struct fmt_tree_ref ref;
    bool found = bt_seek(&cur, bt_test_pool(&test->b), test->b.s.sm, &test->b.meta.tree, store_key_slice(&dir),
                         BT_GE) == CN_OK &&
                 bt_entry(&cur, &key, &val, &lob) == CN_OK && store_key_cmp(key, store_key_slice(&dir)) == 0;
    if (found) {
        base_cursor body = {val.ptr, val.ptr + val.len};
        found = fmt_tree_ref_decode(&body, &ref);
    }
    bt_cursor_close(&cur);
    if (!found) return false;
    bt_tree_init(&tree, &ref, base_crc32c(0, dir.b, dir.len), FMT_KS_HIST);
    *straddles = false;
    bool ok = true, below_here = false;
    uint64_t leaf = 0;
    const uint8_t none = 0;
    cn_status status = bt_seek(&cur, bt_test_pool(&test->b), test->b.s.sm, &tree, (cn_slice){&none, 0}, BT_GE);
    for (; status == CN_OK && ok; status = bt_next(&cur)) {
        ok = bt_entry(&cur, &key, &val, &lob) == CN_OK && !lob && key.len == pad + 8;
        if (!ok) break;
        if (bt_cursor_leaf(&cur) != leaf) {
            leaf = bt_cursor_leaf(&cur);
            below_here = false;
        }
        const bool below = end.len == 0 || store_key_cmp(key, end) < 0;
        val_ref got;
        base_cursor vin = {val.ptr, val.ptr + val.len};
        ok = val_decode(&vin, &got) && got.tag == FMT_TAG_INTEGER &&
             got.u.i == (int64_t)rd64(key.ptr + pad) * 10 + (below ? 2 : 1);
        if (below)
            below_here = true;
        else if (below_here)
            *straddles = true;
    }
    bt_cursor_close(&cur);
    return ok && status == CN_EOF;
}

/* The pages below the root that bt counts as underfull: an inner page with fewer than 3 children, or a slotted leaf
 * whose slots and cells use less than a quarter of its cell area. */
static uint32_t underfull(struct txn_test *test, const bt_tree *tree, fmt_pref pref, uint32_t level, bool root)
{
    enum : uint32_t { LEVELS = 8, LEAF_SLOTS = 34, INNER_SLOTS = 32 };
    static uint8_t copies[LEVELS][FMT_PAGE_SIZE];
    buf_frame *frame = nullptr;
    if (level >= LEVELS ||
        buf_fix(bt_test_pool(&test->b), test->b.s.file.slot, pref, level > 0 ? FMT_PAGE_INNER : tree->ref.leaf_kind,
                tree->tree_id, BUF_SHARED, &frame) != CN_OK)
        return UINT32_MAX / 2;
    uint8_t *page = copies[level];
    memcpy(page, buf_data(frame), FMT_PAGE_SIZE);
    buf_unfix(bt_test_pool(&test->b), frame, BUF_SHARED);
    const uint32_t n = rd16le(page + 28);
    if (level == 0) {
        uint32_t used = 0;
        for (uint32_t i = 0; i < n; i++) {
            struct fmt_leaf_cell cell;
            const uint8_t *pos = page + rd16le(page + LEAF_SLOTS + 2 * (size_t)i);
            base_cursor cur = {pos, page + FMT_PAGE_SIZE};
            if (!fmt_leaf_cell_decode(&cur, &cell)) return UINT32_MAX / 2;
            used += 2 + (uint32_t)(cur.p - pos);
        }
        return !root && used < (FMT_PAGE_SIZE - LEAF_SLOTS) / 4;
    }
    uint32_t bad = !root && n < 3;
    for (uint32_t i = 0; i < n; i++) {
        struct fmt_inner_cell cell;
        base_cursor cur = {page + rd16le(page + INNER_SLOTS + 2 * (size_t)i), page + FMT_PAGE_SIZE};
        if (!fmt_inner_cell_decode(&cur, &cell)) return UINT32_MAX / 2;
        bad += underfull(test, tree, cell.child, level - 1, false);
    }
    return bad;
}

static uint32_t delta_underfull(struct txn_test *test)
{
    const bt_tree *delta = &test->mgr->delta;
    if (delta->ref.root.page_id == 0) return 0;
    return underfull(test, delta, delta->ref.root, delta->ref.height - 1u, true);
}

enum : uint32_t { LONG_PAD = 400, LONG_N = 200, SHORT_N = 2001 };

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

/* A bulk-built KS_HIST tree of graph that holds version 1 at ids [0, n). */
static bool built(struct txn_test *test, uint64_t graph, uint64_t n)
{
    static struct store_tree_build build;
    static struct store_tree_ref ref;
    struct txn *txn = begin_stmt(test);
    if (txn == nullptr) return false;
    struct sch_wait_desc wait = {0};
    cn_status status = store_tree_build_open(txn, FMT_KS_HIST, graph, 0, &build);
    for (uint64_t id = 0; id < n && status == CN_OK; id++) {
        const struct store_key key = row_key(graph, id, 0);
        uint8_t val[9] = {FMT_TAG_INTEGER};
        for (uint32_t i = 0; i < 8; i++) val[1 + i] = (uint8_t)((id * 10 + 1) >> (8 * i));
        while ((status = store_tree_build_add(&build, &wait, store_key_slice(&key), (cn_slice){val, 9}, false)) ==
               CN_WAIT)
            spin(&wait);
    }
    while (status == CN_OK && (status = store_tree_build_end(&build, &wait, &ref)) == CN_WAIT) spin(&wait);
    return status == CN_OK && store_tree_publish(txn, &ref, 1) == CN_OK && install_published(test, txn) &&
           end_commit(test, txn);
}

/* A bulk-built tree of height 1 is drained through updates, deletes and inserts, then emptied, and drained again from
 * no root. */
static void small_tree(struct txn_test *test, int *failed)
{
    CN_CHECK(make_graph(test, G, "g") && built(test, G, 50) && drain_all() == CN_EOF);
    struct store_shape shape = shape_of(test, G);
    CN_CHECK(shape.entries == 50 && shape.height == 1 && reads(test, G, 0, 50, 0, 1, 0, 0));
    CN_CHECK(write_ids(test, G, 0, 50, 5, 0, 2) && write_ids(test, G, 3, 50, 7, 0, -1));
    CN_CHECK(write_ids(test, G, 50, 60, 1, 0, 2) && drain_all() == CN_EOF);
    shape = shape_of(test, G);
    CN_CHECK(shape.entries == 53 && shape.height == 2 && delta_rows(test, 0, G) == 0);
    CN_CHECK(meta_rows(test, FMT_KS_DRAIN, 0, 0) == 0);
    struct txn *txn = begin_ro(test);
    CN_CHECK(txn != nullptr);
    for (uint64_t id = 0; id < 60; id++) {
        const int64_t want = id >= 50      ? (int64_t)id * 10 + 2
                             : id % 7 == 3 ? -1
                             : id % 5 == 0 ? (int64_t)id * 10 + 2
                                           : (int64_t)id * 10 + 1;
        CN_CHECK(int_at(txn, G, id, 0) == want);
    }
    txn_rollback(txn);
    CN_CHECK(write_ids(test, G, 0, 60, 1, 0, -1) && drain_all() == CN_EOF);
    CN_CHECK(shape_of(test, G).entries == 0 && meta_rows(test, FMT_KS_TREEDIR, FMT_KS_HIST, G) == 0);
    CN_CHECK(write_ids(test, G, 7, 10, 1, 0, 1) && drain_all() == CN_EOF);
    CN_CHECK(shape_of(test, G).entries == 3 && reads(test, G, 7, 10, 0, 1, 0, 0) && reads(test, G, 0, 7, 0, -1, 0, 0));
}

/* Keys of 418 bytes whose separators keep their length: a step's cells fill bt_splice's room after a few leaves, so
 * steps stop inside input leaves and copy the rest unchanged. */
static void long_tree(struct txn_test *test, int *failed)
{
    CN_CHECK(make_graph(test, G2, "long") && write_ids(test, G2, 0, LONG_N, 1, LONG_PAD, 1) && drain_all() == CN_EOF);
    const struct store_shape shape = shape_of(test, G2);
    CN_CHECK(shape.entries == LONG_N && shape.height >= 3);
    CN_CHECK(write_ids(test, G2, 0, LONG_N, 1, LONG_PAD, 2));
    static uint8_t end[FMT_KEY_MAX];
    uint32_t steps = 0, inside = 0, len = 0;
    for (cn_status status = CN_OK; status == CN_OK; steps++) {
        CN_CHECK(steps < 10000);
        status = step(store_drain_step, 0);
        CN_CHECK(status == CN_OK || status == CN_EOF);
        if (status != CN_OK || !drain_end(test, G2, end, &len)) continue;
        bool straddles = false;
        CN_CHECK(base_split(test, G2, LONG_PAD, (cn_slice){end, len}, &straddles));
        inside += straddles;
    }
    CN_CHECK(inside > 0 && steps > 4 && meta_rows(test, FMT_KS_DRAIN, 0, 0) == 0);
    bool straddles = false;
    CN_CHECK(base_split(test, G2, LONG_PAD, (cn_slice){end, 0}, &straddles));
    CN_CHECK(delta_rows(test, 0, G2) == 0 && reads(test, G2, 0, LONG_N, LONG_PAD, 2, 0, 0));
    CN_CHECK(write_ids(test, G2, 0, LONG_N, 3, LONG_PAD, -1) && drain_all() == CN_EOF);
    CN_CHECK(shape_of(test, G2).entries == LONG_N - (LONG_N + 2) / 3);
    CN_CHECK(reads(test, G2, 0, LONG_N, LONG_PAD, 2, 3, -1));
}

/* A trim that leaves one entry in eight, those of a writer still open, merges the leaves that it touches: no page below
 * the delta's root is underfull. */
static void sparse_trim(struct txn_test *test, int *failed)
{
    CN_CHECK(make_graph(test, G3, "sparse") && write_ids(test, G3, 0, SHORT_N, 1, 0, 1));
    CN_CHECK(test->mgr->delta.ref.height >= 2);
    struct txn *open = begin_stmt(test);
    CN_CHECK(open != nullptr);
    for (uint64_t id = 0; id < SHORT_N; id += 8) CN_CHECK(put_int(open, G3, id, 0, (int64_t)id * 10 + 2) == CN_OK);
    CN_CHECK(drain_all() == CN_EOF && meta_rows(test, FMT_KS_DRAIN, 0, 0) == 0);
    CN_CHECK(delta_rows(test, FMT_KS_HIST, G3) == (SHORT_N + 7) / 8 && delta_underfull(test) == 0);
    CN_CHECK(reads(test, G3, 0, SHORT_N, 0, 1, 0, 0) && end_commit(test, open) && drain_all() == CN_EOF);
    CN_CHECK(delta_rows(test, 0, G3) == 0 && reads(test, G3, 0, SHORT_N, 0, 1, 8, 2));
}

static void shapes_body(void *arg, uint32_t, int *failed)
{
    struct txn_test *test = arg;
    small_tree(test, failed);
    if (*failed == 0) long_tree(test, failed);
    if (*failed == 0) sparse_trim(test, failed);
}

/* A bulk-built base tree of height 1 is drained through updates, deletes and inserts, emptied, and drained from no
 * root. A tree of height 3 with full-length separators is drained in steps that stop inside input leaves, each leaving
 * version 2 below its range end and version 1 at and above it in the same leaf. A trim that leaves one entry in eight
 * leaves no page below the delta's root underfull. */
CN_TEST(u_store_drain_shapes)
{
    struct txn_test *test = &drain_test;
    CN_CHECK(start(test, 2));
    CN_CHECK(buf_test_run(&test->b.s.base, 1, shapes_body, test));
    stop(test);
}

/* ---- readers across a drain and its trim ---- */

/* At S a read-only transaction reads j and d, and no k. A later commit inserts k, updates j and deletes d, and a drain
 * folds it. Before and after the trim, the reader reads what it read before, while a new one reads the commit. */
static void pinned_body(void *arg, uint32_t, int *failed)
{
    struct txn_test *test = arg;
    enum : uint64_t { K = 1, J = 2, D = 3 };
    CN_CHECK(make_graph(test, G, "g") && write_ids(test, G, J, D + 1, 1, 0, 1) && drain_all() == CN_EOF);
    struct txn *old = begin_ro(test);
    CN_CHECK(old != nullptr && int_at(old, G, K, 0) == -1 && int_at(old, G, J, 0) == J * 10 + 1);
    CN_CHECK(int_at(old, G, D, 0) == D * 10 + 1);
    struct txn *txn = begin_stmt(test);
    CN_CHECK(txn != nullptr && put_int(txn, G, K, 0, K * 10 + 2) == CN_OK &&
             put_int(txn, G, J, 0, J * 10 + 2) == CN_OK);
    CN_CHECK(del_row(txn, G, D, 0) == CN_OK && end_commit(test, txn));
    CN_CHECK(step(store_drain_step, 0) == CN_OK && meta_rows(test, FMT_KS_DRAIN, FMT_KS_HIST, G) == 1);
    for (uint32_t round = 0; round < 2; round++) {
        CN_CHECK(int_at(old, G, K, 0) == -1 && int_at(old, G, J, 0) == J * 10 + 1 &&
                 int_at(old, G, D, 0) == D * 10 + 1);
        struct txn *now = begin_ro(test);
        CN_CHECK(now != nullptr && int_at(now, G, K, 0) == K * 10 + 2 && int_at(now, G, J, 0) == J * 10 + 2);
        CN_CHECK(int_at(now, G, D, 0) == -1);
        txn_rollback(now);
        if (round == 0) CN_CHECK(run_out(store_trim_step, 0) == CN_EOF && delta_rows(test, 0, G) == 0);
    }
    txn_rollback(old);
    CN_CHECK(shape_of(test, G).entries == 2);
}

CN_TEST(s_drain_pinned_current_view)
{
    struct txn_test *test = &drain_test;
    CN_CHECK(start(test, 2));
    CN_CHECK(buf_test_run(&test->b.s.base, 1, pinned_body, test));
    stop(test);
}

/* k exists only in the delta when a read-only transaction begins. After the drain and the trim of the current view, and
 * a later update drained in turn, that reader still reads its k from the delta that its view froze. */
static void old_view_body(void *arg, uint32_t, int *failed)
{
    struct txn_test *test = arg;
    CN_CHECK(make_graph(test, G, "g") && write_ids(test, G, 1, 2, 1, 0, 1));
    struct txn *old = begin_ro(test);
    CN_CHECK(old != nullptr && int_at(old, G, 1, 0) == 11);
    CN_CHECK(drain_all() == CN_EOF && delta_rows(test, 0, G) == 0 && shape_of(test, G).entries == 1);
    CN_CHECK(int_at(old, G, 1, 0) == 11 && write_ids(test, G, 1, 2, 1, 0, 2) && drain_all() == CN_EOF);
    CN_CHECK(int_at(old, G, 1, 0) == 11 && reads(test, G, 1, 2, 0, 2, 0, 0));
    txn_rollback(old);
}

CN_TEST(s_trim_old_view)
{
    struct txn_test *test = &drain_test;
    CN_CHECK(start(test, 2));
    CN_CHECK(buf_test_run(&test->b.s.base, 1, old_view_body, test));
    stop(test);
}

enum : uint32_t { ROUNDS = 20, UNDER_N = 100, PIN_ROUND = 8 };
static _Atomic uint32_t writes_done, drain_done, drain_steps;

static void graph_body(void *arg, uint32_t, int *failed)
{
    CN_CHECK(make_graph(arg, G, "g"));
}

/* Worker 0 drains while worker 1 rewrites the range round after round, from its first step on; a reader pinned at
 * round 8 checks its values once every round is drained and trimmed. */
static void under_writes_body(void *arg, uint32_t index, int *failed)
{
    struct txn_test *test = arg;
    if (index == 0) {
        while (atomic_load(&writes_done) == 0) {
            const cn_status status = step(store_drain_step, 0);
            CN_CHECK(status == CN_OK || status == CN_EOF);
            if (status == CN_OK) atomic_fetch_add(&drain_steps, 1);
        }
        CN_CHECK(drain_all() == CN_EOF);
        atomic_store(&drain_done, 1);
        return;
    }
    struct txn *pinned = nullptr;
    for (uint32_t round = 1; round <= ROUNDS; round++) {
        CN_CHECK(write_ids(test, G, 0, UNDER_N, 1, 0, round));
        while (round == 1 && atomic_load(&drain_steps) == 0) cn_test_yield();
        if (round != PIN_ROUND) continue;
        pinned = begin_ro(test);
        CN_CHECK(pinned != nullptr);
    }
    atomic_store(&writes_done, 1);
    while (atomic_load(&drain_done) == 0) cn_test_yield();
    CN_CHECK(ids_are(pinned, G, 0, UNDER_N, 0, PIN_ROUND, 0, 0));
    txn_rollback(pinned);
}

static void under_check_body(void *arg, uint32_t, int *failed)
{
    struct txn_test *test = arg;
    CN_CHECK(delta_rows(test, 0, G) == 0 && meta_rows(test, FMT_KS_DRAIN, 0, 0) == 0);
    CN_CHECK(shape_of(test, G).entries == UNDER_N && reads(test, G, 0, UNDER_N, 0, ROUNDS, 0, 0));
}

/* Writers update the range that is being drained. Once the trim of every step has run, a reader pinned between rounds
 * reads its round and a new one reads the last. */
CN_TEST(s_drain_under_writes)
{
    struct txn_test *test = &drain_test;
    atomic_store(&writes_done, 0);
    atomic_store(&drain_done, 0);
    atomic_store(&drain_steps, 0);
    CN_CHECK(start(test, 3));
    CN_CHECK(buf_test_run(&test->b.s.base, 1, graph_body, test));
    CN_CHECK(buf_test_run(&test->b.s.base, 2, under_writes_body, test));
    CN_CHECK(buf_test_run(&test->b.s.base, 1, under_check_body, test));
    stop(test);
}

/* ---- counters ---- */

static void stat_key(struct store_key *key, uint64_t graph, uint64_t subject)
{
    store_key_tag(key, FMT_KS_STATDELTA);
    store_key_u64(key, graph);
    store_key_u8(key, STAT_INDEX_KEYS);
    store_key_u64(key, subject);
    store_key_u64(key, 0);
    store_key_u64(key, 0);
}

static cn_status add(struct txn *txn, uint64_t subject, int64_t delta)
{
    struct store_key key;
    stat_key(&key, G, subject);
    struct store_wstate wst = {0};
    struct sch_wait_desc wait = {0};
    cn_status status = CN_OK;
    while ((status = store_add(txn, &wst, &wait, store_key_slice(&key), delta)) == CN_WAIT) spin(&wait);
    return status;
}

static int64_t sum_of(struct txn *txn, uint64_t subject)
{
    int64_t val = -1;
    return store_stat_read(txn, G, STAT_INDEX_KEYS, (const uint64_t[]){subject, 0, 0}, &val) == CN_OK ? val : -1;
}

static bool add_commit(struct txn_test *test, uint64_t subject, int64_t delta)
{
    struct txn *txn = begin_stmt(test);
    return txn != nullptr && add(txn, subject, delta) == CN_OK && end_commit(test, txn);
}

static int64_t sum_now(struct txn_test *test, uint64_t subject)
{
    struct txn *txn = begin_ro(test);
    const int64_t sum = txn == nullptr ? -1 : sum_of(txn, subject);
    if (txn != nullptr) txn_rollback(txn);
    return sum;
}

static void no_double_body(void *arg, uint32_t, int *failed)
{
    struct txn_test *test = arg;
    CN_CHECK(make_graph(test, G, "g") && add_commit(test, 5, 10) && drain_all() == CN_EOF);
    CN_CHECK(delta_rows(test, FMT_KS_STATDELTA, G) == 0 && sum_now(test, 5) == 10);
    // The size of the delta follows its pages: it grows with 2,000 committed keys and shrinks once they are drained and
    // trimmed. The cap of a small file is 4 MiB.
    uint64_t before = 0, grown = 0, drained = 0, cap = 0;
    store_delta_size(drain_store, &before, &cap);
    for (uint64_t subject = 1000; subject < 3000; subject++) CN_CHECK(add_commit(test, subject, 1));
    store_delta_size(drain_store, &grown, &cap);
    CN_CHECK(grown > before && grown % FMT_PAGE_SIZE == 0 && cap == 4u << 20);
    CN_CHECK(drain_all() == CN_EOF && run_out(store_trim_step, 0) == CN_EOF);
    store_delta_size(drain_store, &drained, &cap);
    CN_CHECK(drained < grown);
    CN_CHECK(add_commit(test, 5, 1) && sum_now(test, 5) == 11);
    // Between the splice and the trim, the increment is in the base, folded at its commit, and still in the delta.
    CN_CHECK(step(store_drain_step, 0) == CN_OK && meta_rows(test, FMT_KS_DRAIN, FMT_KS_STATDELTA, G) == 1);
    CN_CHECK(delta_rows(test, FMT_KS_STATDELTA, G) == 1 && sum_now(test, 5) == 11);
    struct txn *txn = begin_stmt(test);
    CN_CHECK(txn != nullptr && sum_of(txn, 5) == 11 && add(txn, 5, 2) == CN_OK && sum_of(txn, 5) == 13);
    txn_rollback(txn);
    CN_CHECK(run_out(store_trim_step, 0) == CN_EOF && delta_rows(test, FMT_KS_STATDELTA, G) == 0);
    CN_CHECK(sum_now(test, 5) == 11 && add_commit(test, 5, 5) && sum_now(test, 5) == 16);
    CN_CHECK(drain_all() == CN_EOF && sum_now(test, 5) == 16);
}

/* A counter drained to (10, c1), then a committed +1: one drain step folds it, and the sum reads 11 before the trim,
 * with a reader's own uncommitted +2 on top, and after it. A later +5 reads 16 before and after its drain. */
CN_TEST(u_store_sum_no_double_drain)
{
    struct txn_test *test = &drain_test;
    CN_CHECK(start(test, 2));
    CN_CHECK(buf_test_run(&test->b.s.base, 1, no_double_body, test));
    stop(test);
}

enum : uint32_t { WRITERS = 16 };

/* Bodies 0 to 15 add index + 1, while body 16 runs drain steps. */
static void adders_body(void *arg, uint32_t index, int *failed)
{
    if (index < WRITERS) {
        struct txn_test *test = arg;
        CN_CHECK(add_commit(test, 9, index + 1));
        return;
    }
    for (uint32_t i = 0; i < 200; i++) {
        const cn_status status = step(store_drain_step, 0);
        CN_CHECK(status == CN_OK || status == CN_EOF);
        cn_test_yield();
    }
}

static void sum_check_body(void *arg, uint32_t, int *failed)
{
    struct txn_test *test = arg;
    const int64_t want = 2 * ((int64_t)WRITERS * (WRITERS + 1) / 2);
    CN_CHECK(sum_now(test, 9) == want && drain_all() == CN_EOF);
    CN_CHECK(delta_rows(test, FMT_KS_STATDELTA, G) == 0 && sum_now(test, 9) == want);
}

/* Sixteen writers add to one KS_STATDELTA key twice over on four workers while drain steps run beside them: after the
 * last drain and trim the base alone holds the exact sum. */
CN_TEST(u_store_sum_no_guard_drain)
{
    struct txn_test *test = &drain_test;
    CN_CHECK(start(test, 4));
    CN_CHECK(buf_test_run(&test->b.s.base, 1, graph_body, test));
    CN_CHECK(buf_test_run(&test->b.s.base, WRITERS + 1, adders_body, test));
    CN_CHECK(buf_test_run(&test->b.s.base, WRITERS + 1, adders_body, test));
    CN_CHECK(buf_test_run(&test->b.s.base, 1, sum_check_body, test));
    stop(test);
}

/* ---- a read-write scan across drain steps ---- */

enum : uint32_t { SCAN_N = 1000 };

static struct store_key prop_key(uint64_t node)
{
    struct store_key key;
    store_key_ids(&key, FMT_KS_NPROP, (const uint64_t[]){G, node, 5}, 3);
    return key;
}

static bool props_commit(struct txn_test *test, int64_t value)
{
    struct txn *txn = begin_stmt(test);
    if (txn == nullptr) return false;
    const val_ref val = {.tag = FMT_TAG_INTEGER, .u.i = value};
    for (uint64_t node = 1; node <= SCAN_N; node++) {
        const struct store_key key = prop_key(node);
        if (put_at(txn, store_key_slice(&key), &val) != CN_OK) return false;
    }
    return end_commit(test, txn);
}

static void scan_body(void *arg, uint32_t, int *failed)
{
    struct txn_test *test = arg;
    static struct store_iter iter;
    CN_CHECK(make_graph(test, G, "g") && props_commit(test, 0) && drain_all() == CN_EOF && props_commit(test, 1));
    // The updates are folded before the scan opens, and trimmed under it.
    CN_CHECK(step(store_drain_step, 0) == CN_OK && meta_rows(test, FMT_KS_DRAIN, FMT_KS_NPROP, G) == 1);
    CN_CHECK(delta_rows(test, FMT_KS_NPROP, G) == SCAN_N);
    struct txn *txn = begin_stmt(test);
    const struct store_key low = prop_key(0);
    const uint8_t none = 0;
    CN_CHECK(txn != nullptr && store_iter_open(&iter, txn, &test->b.ctx, FMT_KS_NPROP, G, 0, store_key_slice(&low),
                                               (cn_slice){&none, 0}, nullptr) == CN_OK);
    uint64_t next = 1, steps = 0;
    cn_status status = CN_OK;
    for (;;) {
        const cn_status stepped = step(store_trim_step, 0);
        CN_CHECK(stepped == CN_OK || stepped == CN_EOF);
        steps += stepped == CN_OK;
        const struct store_rows *rows = nullptr;
        status = store_iter_next_rows(&iter, &rows);
        CN_CHECK(buf_pins_held(test->b.ctx.pool) == 0);
        if (status != CN_OK) break;
        for (uint32_t i = 0; i < rows->n; i++, next++) {
            const struct store_key want = prop_key(next);
            val_ref got;
            base_cursor cur = {rows->row[i].value.ptr, rows->row[i].value.ptr + rows->row[i].value.len};
            CN_CHECK(store_key_cmp(rows->row[i].key, store_key_slice(&want)) == 0 && !rows->row[i].value_is_lob);
            CN_CHECK(val_decode(&cur, &got) && got.tag == FMT_TAG_INTEGER && got.u.i == 1);
        }
    }
    store_iter_close(&iter);
    CN_CHECK(status == CN_EOF && next == SCAN_N + 1 && steps > 0 && end_commit(test, txn));
    CN_CHECK(delta_rows(test, FMT_KS_NPROP, G) == 0 && drain_all() == CN_EOF);
}

/* A read-write scan of 1,000 packed rows whose visible update of each a drain step folded just before it opened:
 * trim steps between its batches remove the updates from the delta, and the scan returns every row once with the
 * update. */
CN_TEST(u_store_iter_fold_resume_drain)
{
    struct txn_test *test = &drain_test;
    CN_CHECK(start(test, 2));
    CN_CHECK(buf_test_run(&test->b.s.base, 1, scan_body, test));
    stop(test);
}

/* ---- reads of the current view at every drain step ---- */

enum : uint64_t { DURING_N = 600 };

/* The next batch of the scan: ids in order from *next, each id * 10 + version. */
static bool batch_is(struct store_iter *iter, uint64_t *next, int64_t version, cn_status *status)
{
    const struct store_rows *rows = nullptr;
    *status = store_iter_next_rows(iter, &rows);
    if (*status != CN_OK) return *status == CN_EOF;
    for (uint32_t i = 0; i < rows->n; i++, (*next)++) {
        const struct store_key want = row_key(G, *next, 0);
        val_ref got;
        base_cursor cur = {rows->row[i].value.ptr, rows->row[i].value.ptr + rows->row[i].value.len};
        if (store_key_cmp(rows->row[i].key, store_key_slice(&want)) != 0 || rows->row[i].value_is_lob ||
            !val_decode(&cur, &got) || got.tag != FMT_TAG_INTEGER || got.u.i != (int64_t)*next * 10 + version) {
            printf("  row %llu of version %lld\n", (unsigned long long)*next, (long long)version);
            return false;
        }
    }
    return true;
}

/* One drain or trim step, then a point read in a new transaction. *end is set once the drain has nothing left. */
static bool step_read(struct txn_test *test, int64_t version, bool *end)
{
    const cn_status status = step(store_drain_step, 0);
    *end = status == CN_EOF;
    return (status == CN_OK || *end) && reads(test, G, DURING_N / 2, DURING_N / 2 + 1, 0, version, 0, 0);
}

/* Round at: an update of every row, a scan opened on the current view, at steps after its first batch, then one step
 * per batch, with a point read after each step. The rounds end once at passes the last step of the drain. */
static void during_body(void *arg, uint32_t, int *failed)
{
    struct txn_test *test = arg;
    static struct store_iter iter;
    const struct store_key low = row_key(G, 0, 0);
    const uint8_t none = 0;
    CN_CHECK(make_graph(test, G, "g") && write_ids(test, G, 0, DURING_N, 1, 0, 0) && drain_all() == CN_EOF);
    bool covered = false;
    for (int64_t at = 0; !covered; at++) {
        const int64_t version = at + 1;
        CN_CHECK(write_ids(test, G, 0, DURING_N, 1, 0, version));
        struct txn *txn = begin_ro(test);
        CN_CHECK(txn != nullptr && store_iter_open(&iter, txn, &test->b.ctx, FMT_KS_HIST, G, 0, store_key_slice(&low),
                                                   (cn_slice){&none, 0}, nullptr) == CN_OK);
        uint64_t next = 0;
        cn_status status = CN_OK;
        bool end = false;
        CN_CHECK(batch_is(&iter, &next, version, &status));
        for (int64_t i = 0; i < at && !end; i++) CN_CHECK(step_read(test, version, &end));
        covered = end;
        while (status == CN_OK) {
            if (!end) CN_CHECK(step_read(test, version, &end));
            CN_CHECK(batch_is(&iter, &next, version, &status));
        }
        store_iter_close(&iter);
        txn_rollback(txn);
        CN_CHECK(next == DURING_N);
        while (!end) CN_CHECK(step_read(test, version, &end));
    }
}

/* A scan is opened on the current view before a drain, which freezes that view under it, folds the rows, splices the
 * base and trims the delta. With any number of steps between its first two batches, it reads the last update of every
 * row, and so does a point read in a new transaction after each step. */
CN_TEST(u_store_read_during_drain)
{
    struct txn_test *test = &drain_test;
    CN_CHECK(start(test, 2));
    CN_CHECK(buf_test_run(&test->b.s.base, 1, during_body, test));
    stop(test);
}

/* ---- the versions of a key trimmed over several steps ---- */

enum : uint32_t { HOT_VERSIONS = 1000, HOT_PAD = 400, HOT_ID = 7 };

static void hot_body(void *arg, uint32_t, int *failed)
{
    struct txn_test *test = arg;
    CN_CHECK(make_graph(test, G, "g") && drain_all() == CN_EOF);
    for (int64_t version = 1; version <= HOT_VERSIONS; version++)
        CN_CHECK(write_ids(test, G, HOT_ID, HOT_ID + 1, 1, HOT_PAD, version));
    CN_CHECK(step(store_drain_step, 0) == CN_OK && meta_rows(test, FMT_KS_DRAIN, FMT_KS_HIST, G) == 1);
    uint64_t steps = 0;
    for (;;) {
        const cn_status stepped = step(store_trim_step, 0);
        CN_CHECK(stepped == CN_OK || stepped == CN_EOF);
        CN_CHECK(reads(test, G, HOT_ID, HOT_ID + 1, HOT_PAD, HOT_VERSIONS, 0, 0));
        if (stepped == CN_EOF) break;
        steps++;
    }
    CN_CHECK(steps > 2 && delta_rows(test, FMT_KS_HIST, G) == 0);
}

/* One key with 1,000 committed versions of 400-byte keys, folded by one drain step and trimmed in many steps: a read on
 * the current view after each step reads the newest version. */
CN_TEST(u_store_trim_newest_last)
{
    struct txn_test *test = &drain_test;
    CN_CHECK(start(test, 2));
    CN_CHECK(buf_test_run(&test->b.s.base, 1, hot_body, test));
    stop(test);
}

/* ---- a read-only scan whose view a drain froze under it ---- */

static void past_freeze_body(void *arg, uint32_t, int *failed)
{
    struct txn_test *test = arg;
    static struct store_iter iter;
    const struct store_key low = row_key(G, 0, 0);
    const uint8_t none = 0;
    CN_CHECK(make_graph(test, G, "g") && write_ids(test, G, 0, DURING_N, 1, 0, 1) && drain_all() == CN_EOF);
    CN_CHECK(write_ids(test, G, 0, DURING_N, 1, 0, 2));
    struct txn *txn = begin_ro(test);
    CN_CHECK(txn != nullptr && store_iter_open(&iter, txn, &test->b.ctx, FMT_KS_HIST, G, 0, store_key_slice(&low),
                                               (cn_slice){&none, 0}, nullptr) == CN_OK);
    uint64_t next = 0;
    cn_status status = CN_OK;
    CN_CHECK(batch_is(&iter, &next, 2, &status) && status == CN_OK);
    CN_CHECK(write_ids(test, G, 0, DURING_N, 1, 0, 3) && drain_all() == CN_EOF && delta_rows(test, 0, G) == 0);
    while (status == CN_OK) CN_CHECK(batch_is(&iter, &next, 2, &status));
    store_iter_close(&iter);
    CN_CHECK(next == DURING_N && ids_are(txn, G, 0, DURING_N, 0, 2, 0, 0));
    txn_rollback(txn);
    CN_CHECK(reads(test, G, 0, DURING_N, 0, 3, 0, 0));
}

/* A read-only scan is opened on the current view at S, then a commit above S is folded and trimmed by a drain. The rest
 * of the scan, and point reads in the same transaction, read the rows as of S. */
CN_TEST(u_store_ro_scan_past_freeze)
{
    struct txn_test *test = &drain_test;
    CN_CHECK(start(test, 2));
    CN_CHECK(buf_test_run(&test->b.s.base, 1, past_freeze_body, test));
    stop(test);
}

/* Every row of a KS_NPROP scan through store_iter_next_block, checked against its values, and the number of rows that
 * it took whole. */
static bool block_scan(struct txn_test *test, uint64_t moved, uint64_t added, uint64_t *whole, bool compact)
{
    static struct store_iter iter;
    static struct fmt_block block;
    struct txn *txn = begin_ro(test);
    const struct store_key low = prop_key(0);
    const uint8_t none = 0;
    if (txn == nullptr || store_iter_open(&iter, txn, &test->b.ctx, FMT_KS_NPROP, G, 0, store_key_slice(&low),
                                          (cn_slice){&none, 0}, nullptr) != CN_OK)
        return false;
    uint64_t next = 1, seen = 0;
    bool ok = true, extra = false;
    cn_status status = CN_OK;
    struct fmt_numbers numbers = {0};
    bool borrowed = false;
    while (ok && (status = store_iter_next_column(&iter, &block, compact ? &numbers : nullptr)) == CN_OK) {
        ok = buf_pins_held(test->b.ctx.pool) == 0;
        if (numbers.tag) {
            borrowed = true;
            for (uint32_t i = 0; i < block.n_rows; i++) block.values[i] = fmt_value_at(&numbers, i);
        }
        for (uint32_t i = 0; ok && i < block.n_rows; i++, seen++) {
            const bool is_added = !extra && next == added + 1 && block.columns[1][i] == 6;
            const int64_t want = is_added ? 9 : next == moved ? 7 : 0;
            int64_t got = block.values[i].body.len ? 0 : (int64_t)block.values[i].scalar;
            for (uint32_t b = 0; b < 8 && block.values[i].body.len == 8; b++)
                got |= (int64_t)((uint64_t)block.values[i].body.ptr[b] << (8 * b));
            ok = block.values[i].tag == FMT_TAG_INTEGER &&
                 (block.values[i].body.len == 0 || (moved && block.values[i].body.len == 8)) && got == want &&
                 // A borrowed column supplies only the owner. The full scan checks both key columns.
                 (numbers.tag || block.columns[0][i] == (is_added ? added : next)) &&
                 block.columns[1][i] == (is_added ? 6u : 5u);
            if (is_added)
                extra = true;
            else
                next++;
        }
    }
    *whole = store_iter_block_rows(&iter);
    store_iter_close(&iter);
    txn_rollback(txn);
    return ok && borrowed == compact && status == CN_EOF && next == SCAN_N + 1 && seen == SCAN_N + (added != 0);
}

static void block_body(void *arg, uint32_t, int *failed)
{
    struct txn_test *test = arg;
    CN_CHECK(make_graph(test, G, "g") && props_commit(test, 0) && drain_all() == CN_EOF);
    uint64_t whole = 0;
    CN_CHECK(block_scan(test, 0, 0, &whole, false) && whole == SCAN_N);
    CN_CHECK(block_scan(test, 0, 0, &whole, true) && whole == SCAN_N);
    // One row is changed and one added in the delta: only the rows of their blocks, from those rows on, go row by row.
    struct txn *txn = begin_stmt(test);
    const struct store_key moved = prop_key(300);
    struct store_key extra;
    store_key_ids(&extra, FMT_KS_NPROP, (const uint64_t[]){G, 700, 6}, 3);
    CN_CHECK(txn != nullptr &&
             put_at(txn, store_key_slice(&moved), &(val_ref){.tag = FMT_TAG_INTEGER, .u.i = 7}) == CN_OK);
    CN_CHECK(put_at(txn, store_key_slice(&extra), &(val_ref){.tag = FMT_TAG_INTEGER, .u.i = 9}) == CN_OK &&
             end_commit(test, txn));
    CN_CHECK(block_scan(test, 300, 700, &whole, false) && whole < SCAN_N && whole + 2 * FMT_BLOCK_ROWS_MAX >= SCAN_N);
    CN_CHECK(block_scan(test, 300, 700, &whole, true) && whole < SCAN_N && whole + 2 * FMT_BLOCK_ROWS_MAX >= SCAN_N);
}

/* A KS_NPROP scan of 1,000 drained rows through store_iter_next_block takes every row a block at a time. With one row
 * changed and one added in the delta, it gives every row and the two delta rows, and only the rows of their blocks,
 * from those rows on, go through the per-row merge. */
CN_TEST(u_store_block_rest)
{
    struct txn_test *test = &drain_test;
    CN_CHECK(start(test, 2));
    CN_CHECK(buf_test_run(&test->b.s.base, 1, block_body, test));
    stop(test);
}

enum : uint64_t { REFUSED_NODES = 260, REFUSED_CHANGED = 100, REFUSED_ADDED = 201 };

/* The rows of the node properties: owner, key and integer in one number each. With a call refused, the iterator is the
 * one over cursors that are refused, and a refused call is made again. */
static uint32_t refused_walk(struct txn_test *test, struct txn *txn, bool columns, uint32_t at, uint64_t *out,
                             uint32_t cap)
{
    static struct store_iter iter;
    static struct fmt_block block;
    const struct store_key low = prop_key(0);
    const uint8_t none = 0;
    uint32_t n = 0;
    refusal = (struct refusal){.at = at};
    cn_status status;
    do
        status = refused_iter_open(&iter, txn, &test->b.ctx, FMT_KS_NPROP, G, 0, store_key_slice(&low),
                                   (cn_slice){&none, 0}, nullptr);
    while (status == CN_ERR_NO_FRAME);
    if (status != CN_OK) return 0;
    for (;;) {
        const struct store_rows *rows = nullptr;
        status = columns ? refused_iter_next_column(&iter, &block, nullptr) : refused_iter_next_rows(&iter, &rows);
        if (status == CN_ERR_NO_FRAME) continue;
        if (status != CN_OK) break;
        for (uint32_t i = 0; i < (columns ? block.n_rows : rows->n) && n < cap; i++) {
            uint64_t node, key;
            int64_t value;
            if (columns) {
                const struct fmt_value_ref *ref = &block.values[i];
                node = block.columns[0][i], key = block.columns[1][i];
                value = ref->body.len ? (int64_t)base_le64(ref->body.ptr) : (int64_t)ref->scalar;
            } else {
                const struct store_row *row = &rows->row[i];
                node = base_be64(row->key.ptr + 10), key = base_be64(row->key.ptr + 18);
                value = (int64_t)base_le64(row->value.ptr + 1);
            }
            out[n++] = node << 32 | key << 16 | (uint64_t)value;
        }
    }
    store_iter_close(&iter);
    return status == CN_EOF && buf_pins_held(test->b.ctx.pool) == 0 ? n : 0;
}

static void refused_body(void *arg, uint32_t, int *failed)
{
    struct txn_test *test = arg;
    static uint64_t want[2 * REFUSED_NODES], got[2 * REFUSED_NODES];
    CN_CHECK(make_graph(test, G, "g") && props_commit(test, 0) && drain_all() == CN_EOF);
    // Beside the packed rows: values changed, properties added, and rows deleted.
    struct txn *txn = begin_stmt(test);
    CN_CHECK(txn != nullptr);
    for (uint64_t node = 1; node <= SCAN_N; node++) {
        const struct store_key key = prop_key(node);
        struct store_key extra;
        store_key_ids(&extra, FMT_KS_NPROP, (const uint64_t[]){G, node, 6}, 3);
        if (node > REFUSED_NODES || node % 50 == 7)
            CN_CHECK(put_at(txn, store_key_slice(&key), nullptr) == CN_OK);
        else if (node % REFUSED_CHANGED == 0)
            CN_CHECK(put_at(txn, store_key_slice(&key), &(val_ref){.tag = FMT_TAG_INTEGER, .u.i = 7}) == CN_OK);
        if (node <= REFUSED_NODES && node >= REFUSED_ADDED)
            CN_CHECK(put_at(txn, store_key_slice(&extra), &(val_ref){.tag = FMT_TAG_INTEGER, .u.i = 9}) == CN_OK);
    }
    CN_CHECK(end_commit(test, txn));
    CN_CHECK((txn = begin_ro(test)) != nullptr);
    uint32_t n_want = 0;
    for (uint64_t node = 1; node <= REFUSED_NODES; node++) {
        if (node % 50 != 7) want[n_want++] = node << 32 | 5 << 16 | (node % REFUSED_CHANGED == 0 ? 7 : 0);
        if (node >= REFUSED_ADDED) want[n_want++] = node << 32 | 6 << 16 | 9;
    }
    for (uint32_t columns = 0; columns < 2; columns++) {
        uint32_t at = 0;
        do {
            const uint32_t n = refused_walk(test, txn, columns, at, got, 2 * REFUSED_NODES);
            const bool same = n == n_want && memcmp(got, want, n * sizeof *got) == 0;
            if (!same) printf("  columns %u call %u refused: %u rows of %u\n", columns, at, n, n_want);
            CN_CHECK(same);
            at++;
        } while (refusal.calls >= at && *failed == 0);
        CN_CHECK(at > 100);
    }
    txn_rollback(txn);
}

/* A walk over packed rows with changed, added and deleted ones in the delta, once per call to a cursor, that call
 * refused: every row is given once, by rows and by columns. */
CN_TEST(u_store_iter_refused)
{
    struct txn_test *test = &drain_test;
    CN_CHECK(start(test, 2));
    CN_CHECK(buf_test_run(&test->b.s.base, 1, refused_body, test));
    stop(test);
}

static void block_range_body(void *arg, uint32_t, int *failed)
{
    struct txn_test *test = arg;
    static struct store_iter iter;
    static struct fmt_block block;
    CN_CHECK(make_graph(test, G, "g") && props_commit(test, 0) && drain_all() == CN_EOF);
    struct txn *txn = begin_ro(test);
    const struct store_key low = prop_key(37), high = prop_key(936);
    CN_CHECK(txn && store_iter_open(&iter, txn, &test->b.ctx, FMT_KS_NPROP, G, 0, store_key_slice(&low),
                                    store_key_slice(&high), nullptr) == CN_OK);
    uint64_t next = 37;
    cn_status status;
    while ((status = store_iter_next_block(&iter, &block)) == CN_OK) {
        for (uint32_t i = 0; i < block.n_rows; i++, next++)
            CN_CHECK(block.columns[0][i] == next && block.columns[1][i] == 5 &&
                     block.values[i].tag == FMT_TAG_INTEGER && block.values[i].scalar == 0);
    }
    CN_CHECK(status == CN_EOF && next == 936 && store_iter_block_rows(&iter) >= 6 * FMT_BLOCK_ROWS_MAX);
    CN_CHECK(store_iter_range(&iter, store_key_slice(&low), store_key_slice(&high)) == CN_OK);
    CN_CHECK(store_iter_next_block(&iter, &block) == CN_OK);
    next = 37 + block.n_rows;
    const struct store_rows *rows;
    CN_CHECK(store_iter_next_rows(&iter, &rows) == CN_OK);
    for (uint32_t i = 0; i < rows->n; i++, next++) {
        const struct store_key want = prop_key(next);
        CN_CHECK(store_key_cmp(rows->row[i].key, store_key_slice(&want)) == 0);
    }
    CN_CHECK(store_iter_next_block(&iter, &block) == CN_OK && block.columns[0][0] == next);
    next += block.n_rows;
    CN_CHECK(props_commit(test, 3) && drain_all() == CN_EOF);
    while ((status = store_iter_next_block(&iter, &block)) == CN_OK) {
        for (uint32_t i = 0; i < block.n_rows; i++, next++)
            CN_CHECK(block.columns[0][i] == next && block.values[i].tag == FMT_TAG_INTEGER &&
                     block.values[i].scalar == 0);
    }
    CN_CHECK(status == CN_EOF && next == 936);
    store_iter_close(&iter);
    txn_rollback(txn);
}

CN_TEST(u_store_block_range)
{
    struct txn_test *test = &drain_test;
    CN_CHECK(start(test, 2));
    CN_CHECK(buf_test_run(&test->b.s.base, 1, block_range_body, test));
    stop(test);
}

/* ---- u_store_block_keyspaces ---- */

enum : uint32_t { KB_NODES = 600, KB_RELS = 3000, KB_CHUNK = 500, KB_ROWS_MAX = 8192 };

struct kb_rel {
    uint64_t src, type, dst, rel;
};

/* One row of a relationship or label keyspace: its key columns, then its payload column for KS_OUT. */
struct kb_row {
    uint64_t c[5];
};

static uint64_t kb_node[KB_NODES + 1], kb_label[3], kb_type[2], kb_set[5];
static struct kb_rel kb_rels[KB_RELS];
static struct kb_row kb_rows[KB_ROWS_MAX];
static struct store_iter kb_row_iter, kb_block_iter;
static struct fmt_block kb_block;

static uint64_t rd64le(const uint8_t *src)
{
    uint64_t val = 0;
    for (uint32_t i = 0; i < 8; i++) val |= (uint64_t)src[i] << (8 * i);
    return val;
}

/* The columns of a keyspace: the arity, and the number of key columns among them. */
static void kb_shape(uint16_t keyspace, uint32_t *arity, uint32_t *key_cols)
{
    *arity = keyspace == FMT_KS_OUT ? 5 : keyspace == FMT_KS_IN ? 4 : 2;
    *key_cols = keyspace == FMT_KS_OUT ? 4 : *arity;
}

static val_ref kb_text(const char *text)
{
    return (val_ref){.tag = FMT_TAG_STRING, .u.s = {(const uint8_t *)text, (uint32_t)strlen(text)}};
}

static cn_status kb_intern(struct txn *txn, uint8_t kind, const val_ref *names, uint32_t n, uint64_t *ids)
{
    struct store_wstate wst = {0};
    struct sch_wait_desc wait = {0};
    cn_status status = CN_OK;
    while ((status = store_intern_n(txn, &wst, &wait, FMT_KS_NAMES, kind, 0, 0, names, n, ids)) == CN_WAIT) spin(&wait);
    return status;
}

static uint64_t kb_set_of(struct txn *txn, const uint64_t *ids, uint32_t n)
{
    struct store_wstate wst = {0};
    struct sch_wait_desc wait = {0};
    uint64_t id = 0;
    cn_status status = CN_OK;
    while ((status = store_intern_set(txn, &wst, &wait, FMT_NAME_LABEL_SET, ids, n, &id)) == CN_WAIT) spin(&wait);
    return status == CN_OK ? id : 0;
}

static cn_status kb_node_create(struct txn *txn, uint64_t label_set, uint64_t *node)
{
    struct store_wstate wst = {0};
    struct sch_wait_desc wait = {0};
    cn_status status = CN_OK;
    while ((status = store_node_create(txn, &wst, &wait, G, label_set, node)) == CN_WAIT) spin(&wait);
    return status;
}

static cn_status kb_set_labels(struct txn *txn, uint64_t node, uint64_t label_set)
{
    struct store_wstate wst = {0};
    struct sch_wait_desc wait = {0};
    cn_status status = CN_OK;
    while ((status = store_node_set_labels(txn, &wst, &wait, G, node, label_set)) == CN_WAIT) spin(&wait);
    return status;
}

static cn_status kb_relate(struct txn *txn, uint64_t src, uint64_t type, uint64_t dst, uint64_t *rel)
{
    struct store_wstate wst = {0};
    struct sch_wait_desc wait = {0};
    cn_status status = CN_OK;
    while ((status = store_rel_create(txn, &wst, &wait, G, src, type, dst, rel)) == CN_WAIT) spin(&wait);
    return status;
}

static cn_status kb_unrelate(struct txn *txn, const struct kb_rel *rel)
{
    struct store_wstate wst = {0};
    struct sch_wait_desc wait = {0};
    cn_status status = CN_OK;
    while ((status = store_rel_delete(txn, &wst, &wait, G, rel->src, rel->type, rel->dst, rel->rel)) == CN_WAIT)
        spin(&wait);
    return status;
}

/* Commits the statement when done has filled a chunk, and opens the next one. */
static bool kb_chunk(struct txn_test *test, struct txn **txn, uint32_t done)
{
    if (done % KB_CHUNK != 0) return true;
    if (!end_commit(test, *txn)) return false;
    *txn = begin_stmt(test);
    return *txn != nullptr;
}

/* Three names, two types, five label sets (one label each, then L0 with L1, then L0 with L2), 600 labelled nodes
 * (node i carries label i % 3), and 3,000 relationships of two types, several from each source node. */
static bool kb_build(struct txn_test *test)
{
    static const char *const label_text[3] = {"L0", "L1", "L2"};
    static const char *const type_text[2] = {"T0", "T1"};
    val_ref names[3];
    struct txn *txn = begin_stmt(test);
    if (txn == nullptr) return false;
    for (uint32_t i = 0; i < 3; i++) names[i] = kb_text(label_text[i]);
    if (kb_intern(txn, FMT_NAME_LABEL, names, 3, kb_label) != CN_OK) return false;
    for (uint32_t i = 0; i < 2; i++) names[i] = kb_text(type_text[i]);
    if (kb_intern(txn, FMT_NAME_RTYPE, names, 2, kb_type) != CN_OK) return false;
    for (uint32_t i = 0; i < 3; i++) kb_set[i] = kb_set_of(txn, (const uint64_t[]){kb_label[i]}, 1);
    kb_set[3] = kb_set_of(txn, (const uint64_t[]){kb_label[0], kb_label[1]}, 2);
    kb_set[4] = kb_set_of(txn, (const uint64_t[]){kb_label[0], kb_label[2]}, 2);
    if (!end_commit(test, txn)) return false;
    for (uint32_t i = 0; i < 5; i++)
        if (kb_set[i] == 0) return false;

    txn = begin_stmt(test);
    if (txn == nullptr) return false;
    for (uint32_t i = 1; i <= KB_NODES; i++) {
        if (kb_node_create(txn, kb_set[i % 3], &kb_node[i]) != CN_OK || !kb_chunk(test, &txn, i)) return false;
    }
    if (!end_commit(test, txn)) return false;

    txn = begin_stmt(test);
    if (txn == nullptr) return false;
    for (uint32_t k = 0; k < KB_RELS; k++) {
        struct kb_rel *rel = &kb_rels[k];
        *rel = (struct kb_rel){
            .src = kb_node[1 + k % KB_NODES], .type = kb_type[k % 2], .dst = kb_node[1 + (k * 131 + 17) % KB_NODES]};
        if (kb_relate(txn, rel->src, rel->type, rel->dst, &rel->rel) != CN_OK || !kb_chunk(test, &txn, k + 1))
            return false;
    }
    return end_commit(test, txn);
}

static bool kb_has_rel(uint64_t n, uint64_t rel)
{
    for (uint64_t i = 0; i < n; i++)
        if (kb_rows[i].c[3] == rel) return true;
    return false;
}

static bool kb_has_pair(uint64_t n, uint64_t label, uint64_t node)
{
    for (uint64_t i = 0; i < n; i++)
        if (kb_rows[i].c[0] == label && kb_rows[i].c[1] == node) return true;
    return false;
}

/* The rows of one keyspace over [low, high), read row at a time and as blocks. rows is the row count, and whole is the
 * number of rows that the block read took without the per-row merge. Both reads must give the same rows in the same
 * order, and the rows of the row read are left in kb_rows. */
static bool blocks_equal_rows(struct txn_test *test, uint16_t keyspace, cn_slice low, cn_slice high, uint64_t *rows,
                              uint64_t *whole)
{
    uint32_t arity = 0, key_cols = 0;
    kb_shape(keyspace, &arity, &key_cols);
    struct txn *txn = begin_ro(test);
    if (txn == nullptr) return false;
    *rows = 0;
    *whole = 0;
    bool ok = store_iter_open(&kb_row_iter, txn, &test->b.ctx, keyspace, G, 0, low, high, nullptr) == CN_OK &&
              store_iter_open(&kb_block_iter, txn, &test->b.ctx, keyspace, G, 0, low, high, nullptr) == CN_OK;
    uint64_t n = 0;
    cn_status status = CN_OK;
    const struct store_rows *page = nullptr;
    while (ok && (status = store_iter_next_rows(&kb_row_iter, &page)) == CN_OK)
        for (uint32_t i = 0; ok && i < page->n; i++) {
            const struct store_row *in = &page->row[i];
            ok = n < KB_ROWS_MAX && !in->value_is_lob && in->key.len == 10 + 8 * key_cols &&
                 (arity == key_cols || in->value.len == 8 * (arity - key_cols));
            if (!ok) break;
            struct kb_row *out = &kb_rows[n++];
            for (uint32_t col = 0; col < key_cols; col++) out->c[col] = rd64(in->key.ptr + 10 + 8 * col);
            for (uint32_t col = key_cols; col < arity; col++)
                out->c[col] = rd64le(in->value.ptr + 8 * (col - key_cols));
        }
    ok = ok && status == CN_EOF;
    *rows = n;

    uint64_t pos = 0;
    status = CN_OK;
    while (ok && (status = store_iter_next_block(&kb_block_iter, &kb_block)) == CN_OK) {
        ok = kb_block.n_rows >= 1 && kb_block.n_rows <= FMT_BLOCK_ROWS_MAX && kb_block.arity == arity &&
             kb_block.key_cols == key_cols && !kb_block.has_value;
        for (uint32_t row = 0; ok && row < kb_block.n_rows; row++, pos++)
            for (uint32_t col = 0; ok && col < arity; col++)
                ok = pos < n && kb_block.columns[col][row] == kb_rows[pos].c[col];
    }
    *whole = store_iter_block_rows(&kb_block_iter);
    ok = ok && status == CN_EOF && pos == n;
    store_iter_close(&kb_row_iter);
    store_iter_close(&kb_block_iter);
    txn_rollback(txn);
    return ok;
}

/* The rows of a keyspace under the lead ids (the graph first), as blocks_equal_rows reads them. The range of a prefix
 * ends at the next value of its last id, and the whole keyspace has no end. */
static bool kb_prefix(struct txn_test *test, uint16_t keyspace, const uint64_t *lead, uint32_t n, uint64_t *rows,
                      uint64_t *whole)
{
    struct store_key low, high;
    uint64_t next[2];
    memcpy(next, lead, n * sizeof next[0]);
    next[n - 1]++;
    store_key_ids(&low, keyspace, lead, n);
    store_key_ids(&high, keyspace, next, n);
    const cn_slice end = n == 1 ? (cn_slice){nullptr, 0} : store_key_slice(&high);
    return blocks_equal_rows(test, keyspace, store_key_slice(&low), end, rows, whole);
}

/* Rows go one at a time only from the base blocks that a delta key touches: at most 2 * FMT_BLOCK_ROWS_MAX per delta
 * key. */
static bool kb_mostly_whole(uint64_t rows, uint64_t whole, uint64_t delta_keys)
{
    return whole < rows && whole + delta_keys * 2 * FMT_BLOCK_ROWS_MAX >= rows;
}

static void keyspaces_body(void *arg, uint32_t, int *failed)
{
    struct txn_test *test = arg;
    uint64_t rows = 0, whole = 0;
    CN_CHECK(make_graph(test, G, "g") && kb_build(test) && drain_all() == CN_EOF);

    // The whole keyspaces of the drained graph, with every row read a block at a time.
    CN_CHECK(kb_prefix(test, FMT_KS_OUT, (const uint64_t[]){G}, 1, &rows, &whole) && rows == KB_RELS && whole == rows);
    CN_CHECK(kb_prefix(test, FMT_KS_IN, (const uint64_t[]){G}, 1, &rows, &whole) && rows == KB_RELS && whole == rows);
    CN_CHECK(kb_prefix(test, FMT_KS_LABEL, (const uint64_t[]){G}, 1, &rows, &whole) && rows == KB_NODES &&
             whole == rows);

    // The relationships of one node and the nodes of one label. Node 300 has five relationships from it (k % 600 ==
    // 299).
    CN_CHECK(kb_prefix(test, FMT_KS_OUT, (const uint64_t[]){G, kb_node[300]}, 2, &rows, &whole) && rows == 5);
    CN_CHECK(kb_prefix(test, FMT_KS_IN, (const uint64_t[]){G, kb_node[300]}, 2, &rows, &whole) && rows > 0);
    CN_CHECK(kb_prefix(test, FMT_KS_LABEL, (const uint64_t[]){G, kb_label[1]}, 2, &rows, &whole) &&
             rows == KB_NODES / 3);

    // Committed and not drained: three relationships deleted and five created (two from node 5, two from node 9, one
    // from a new node). KS_LABEL nets +1: node 30 gains L1, the new node has L1, and node 20 loses L2.
    uint32_t gone[3] = {0, 1000, 2000};
    uint64_t fresh[5] = {0}, newbie = 0;
    struct txn *txn = begin_stmt(test);
    CN_CHECK(txn != nullptr);
    for (uint32_t i = 0; i < 3; i++) CN_CHECK(kb_unrelate(txn, &kb_rels[gone[i]]) == CN_OK);
    CN_CHECK(kb_relate(txn, kb_node[5], kb_type[0], kb_node[10], &fresh[0]) == CN_OK);
    CN_CHECK(kb_relate(txn, kb_node[5], kb_type[1], kb_node[11], &fresh[1]) == CN_OK);
    CN_CHECK(kb_relate(txn, kb_node[9], kb_type[0], kb_node[12], &fresh[2]) == CN_OK);
    CN_CHECK(kb_relate(txn, kb_node[9], kb_type[1], kb_node[13], &fresh[3]) == CN_OK);
    CN_CHECK(kb_node_create(txn, kb_set[1], &newbie) == CN_OK);
    CN_CHECK(kb_relate(txn, newbie, kb_type[0], kb_node[14], &fresh[4]) == CN_OK);
    CN_CHECK(kb_set_labels(txn, kb_node[30], kb_set[3]) == CN_OK && kb_set_labels(txn, kb_node[20], 0) == CN_OK);
    CN_CHECK(end_commit(test, txn));

    CN_CHECK(kb_prefix(test, FMT_KS_OUT, (const uint64_t[]){G}, 1, &rows, &whole) && rows == KB_RELS + 5 - 3 &&
             kb_mostly_whole(rows, whole, 8));
    for (uint32_t i = 0; i < 3; i++) CN_CHECK(!kb_has_rel(rows, kb_rels[gone[i]].rel));
    for (uint32_t i = 0; i < 5; i++) CN_CHECK(kb_has_rel(rows, fresh[i]));
    CN_CHECK(kb_prefix(test, FMT_KS_IN, (const uint64_t[]){G}, 1, &rows, &whole) && rows == KB_RELS + 5 - 3 &&
             kb_mostly_whole(rows, whole, 8));
    CN_CHECK(kb_prefix(test, FMT_KS_LABEL, (const uint64_t[]){G}, 1, &rows, &whole) && rows == KB_NODES + 1 &&
             kb_mostly_whole(rows, whole, 3));
    CN_CHECK(!kb_has_pair(rows, kb_label[2], kb_node[20]) && kb_has_pair(rows, kb_label[1], kb_node[30]) &&
             kb_has_pair(rows, kb_label[1], newbie));

    // A transaction left open: its relationship and label are not visible to the reader beside it.
    struct txn *open = begin_stmt(test);
    uint64_t late = 0;
    CN_CHECK(open != nullptr && kb_relate(open, kb_node[40], kb_type[1], kb_node[41], &late) == CN_OK);
    CN_CHECK(kb_set_labels(open, kb_node[47], kb_set[4]) == CN_OK);
    CN_CHECK(kb_prefix(test, FMT_KS_OUT, (const uint64_t[]){G}, 1, &rows, &whole) && rows == KB_RELS + 5 - 3 &&
             !kb_has_rel(rows, late) && kb_mostly_whole(rows, whole, 8));
    CN_CHECK(kb_prefix(test, FMT_KS_IN, (const uint64_t[]){G}, 1, &rows, &whole) && rows == KB_RELS + 5 - 3 &&
             kb_mostly_whole(rows, whole, 8));
    CN_CHECK(kb_prefix(test, FMT_KS_LABEL, (const uint64_t[]){G}, 1, &rows, &whole) && rows == KB_NODES + 1 &&
             !kb_has_pair(rows, kb_label[0], kb_node[47]) && kb_mostly_whole(rows, whole, 3));
    txn_rollback(open);
    CN_CHECK(kb_prefix(test, FMT_KS_OUT, (const uint64_t[]){G}, 1, &rows, &whole) && rows == KB_RELS + 5 - 3);
}

/* The block reads of KS_OUT, KS_IN and KS_LABEL equal their row reads: the whole drained keyspaces and the range of a
 * node, then with a delta on top, committed and open, with the deleted rows gone and the new ones present. */
CN_TEST(u_store_block_keyspaces)
{
    struct txn_test *test = &drain_test;
    CN_CHECK(start(test, 2));
    CN_CHECK(buf_test_run(&test->b.s.base, 1, keyspaces_body, test));
    stop(test);
}

static uint64_t range_hits[2];

static uint64_t pool_hits(struct txn_test *test)
{
    struct buf_stats stats;
    buf_stats_read(bt_test_pool(&test->b), &stats);
    return stats.hits;
}

/* The rows of nodes [node, node + width) through a range of the open iterator and through a fresh one. */
static bool range_same(struct txn_test *test, struct txn *txn, struct store_iter *kept, uint64_t node, uint64_t width,
                       uint64_t *n_rows)
{
    static struct store_iter fresh;
    const struct store_key low = prop_key(node), high = prop_key(node + width);
    uint64_t before = pool_hits(test);
    if (store_iter_range(kept, store_key_slice(&low), store_key_slice(&high)) != CN_OK) return false;
    range_hits[0] += pool_hits(test) - before;
    before = pool_hits(test);
    if (store_iter_open(&fresh, txn, &test->b.ctx, FMT_KS_NPROP, G, 0, store_key_slice(&low), store_key_slice(&high),
                        nullptr) != CN_OK)
        return false;
    range_hits[1] += pool_hits(test) - before;
    bool ok = true;
    for (;;) {
        const struct store_rows *lhs = nullptr, *rhs = nullptr;
        const cn_status got = store_iter_next_rows(kept, &lhs), want = store_iter_next_rows(&fresh, &rhs);
        ok = got == want && (want == CN_OK || want == CN_EOF);
        if (!ok || want == CN_EOF) break;
        ok = lhs->n == rhs->n;
        for (uint32_t i = 0; ok && i < rhs->n; i++) {
            const struct store_row *left = &lhs->row[i], *right = &rhs->row[i];
            ok = left->key.len == right->key.len && memcmp(left->key.ptr, right->key.ptr, right->key.len) == 0 &&
                 left->value.len == right->value.len &&
                 memcmp(left->value.ptr, right->value.ptr, right->value.len) == 0 &&
                 left->value_is_lob == right->value_is_lob;
        }
        if (!ok) break;
        *n_rows += rhs->n;
    }
    store_iter_close(&fresh);
    return ok;
}

static void range_body(void *arg, uint32_t, int *failed)
{
    struct txn_test *test = arg;
    static struct store_iter kept;
    CN_CHECK(make_graph(test, G, "g") && props_commit(test, 0) && drain_all() == CN_EOF);
    struct txn *txn = begin_stmt(test);
    const struct store_key moved = prop_key(300);
    struct store_key extra;
    store_key_ids(&extra, FMT_KS_NPROP, (const uint64_t[]){G, 700, 6}, 3);
    CN_CHECK(txn != nullptr &&
             put_at(txn, store_key_slice(&moved), &(val_ref){.tag = FMT_TAG_INTEGER, .u.i = 7}) == CN_OK);
    CN_CHECK(put_at(txn, store_key_slice(&extra), &(val_ref){.tag = FMT_TAG_INTEGER, .u.i = 9}) == CN_OK &&
             end_commit(test, txn));
    // A frozen view: ascending ranges, then ranges behind the place of the iterator and past the end.
    txn = begin_ro(test);
    const struct store_key first = prop_key(1), second = prop_key(2);
    CN_CHECK(txn != nullptr &&
             store_iter_range(&kept, store_key_slice(&first), store_key_slice(&second)) == CN_ERR_ARGUMENT);
    CN_CHECK(store_iter_open(&kept, txn, &test->b.ctx, FMT_KS_NPROP, G, 0, store_key_slice(&first),
                             store_key_slice(&second), nullptr) == CN_OK);
    uint64_t rows = 0;
    range_hits[0] = range_hits[1] = 0;
    for (uint64_t node = 1; node < SCAN_N + 20; node += 7) CN_CHECK(range_same(test, txn, &kept, node, 3, &rows));
    CN_CHECK(rows == 3 * 143 && range_hits[0] * 2 < range_hits[1]);
    CN_CHECK(range_same(test, txn, &kept, 500, 250, &rows) && range_same(test, txn, &kept, 10, 1, &rows));
    CN_CHECK(range_same(test, txn, &kept, 299, 2, &rows) && range_same(test, txn, &kept, 2 * SCAN_N, 5, &rows));
    store_iter_close(&kept);
    txn_rollback(txn);
    // The current view across a fold: the iterator finds the new base, and the rows of its snapshot.
    txn = begin_stmt(test);
    CN_CHECK(txn != nullptr && store_iter_open(&kept, txn, &test->b.ctx, FMT_KS_NPROP, G, 0, store_key_slice(&first),
                                               store_key_slice(&second), nullptr) == CN_OK);
    rows = 0;
    CN_CHECK(range_same(test, txn, &kept, 100, 3, &rows) && range_same(test, txn, &kept, 2 * SCAN_N, 5, &rows));
    CN_CHECK(rows == 3 && props_commit(test, 3) && drain_all() == CN_EOF);
    for (uint64_t node = 90; node < SCAN_N; node += 97) CN_CHECK(range_same(test, txn, &kept, node, 4, &rows));
    CN_CHECK(rows == 3 + 4 * 10);
    store_iter_close(&kept);
    txn_rollback(txn);
}

/* store_iter_range against a fresh iterator on every range: drained rows with one changed and one added in the delta,
 * ascending ranges with fewer than half the page fixes, ranges behind the iterator and past the end, and the current
 * view across a drain. A closed iterator gives CN_ERR_ARGUMENT. */
CN_TEST(u_store_iter_range)
{
    struct txn_test *test = &drain_test;
    CN_CHECK(start(test, 2));
    CN_CHECK(buf_test_run(&test->b.s.base, 1, range_body, test));
    stop(test);
}

/* ---- conflicts across a drain ---- */

static void conflict_body(void *arg, uint32_t, int *failed)
{
    struct txn_test *test = arg;
    enum : uint64_t { K = 1, J = 2 };
    CN_CHECK(make_graph(test, G, "g") && write_ids(test, G, K, J + 1, 1, 0, 1));
    struct txn *open = begin_stmt(test);
    CN_CHECK(open != nullptr && int_at(open, G, K, 0) == K * 10 + 1);
    CN_CHECK(write_ids(test, G, K, K + 1, 1, 0, 2) && drain_all() == CN_EOF);
    // The versions at or below the snapshot of the open writer are folded and trimmed, and the newer one of k stays.
    CN_CHECK(shape_of(test, G).entries == 2 && delta_rows(test, FMT_KS_HIST, G) == 1);
    CN_CHECK(put_int(open, G, J, 0, J * 10 + 3) == CN_OK);
    CN_CHECK(put_int(open, G, K, 0, K * 10 + 3) == CN_ERR_CONFLICT);
    txn_rollback(open);
    CN_CHECK(reads(test, G, K, K + 1, 0, 2, 0, 0) && reads(test, G, J, J + 1, 0, 1, 0, 0));
}

/* A writer open across a drain: the version that it did not see stays in the delta, so its write of that key conflicts,
 * while its write of a key whose versions were all drained does not. */
CN_TEST(u_txn_merge_horizon_writer)
{
    struct txn_test *test = &drain_test;
    CN_CHECK(start(test, 2));
    CN_CHECK(buf_test_run(&test->b.s.base, 1, conflict_body, test));
    stop(test);
}

/* ---- large values ---- */

enum : uint32_t { BIG_LEN = 5000 };
static uint8_t big[2][BIG_LEN];

/* The row holds big[which] whole, read through its large value. */
static bool big_at(struct txn_test *test, uint32_t which)
{
    const struct store_key key = row_key(G, 1, 0);
    uint8_t val[STORE_DVAL_MAX];
    uint32_t len = 0;
    bool lob = false, found = false;
    struct txn *txn = begin_ro(test);
    if (txn == nullptr) return false;
    bool ok = store_point_read(txn, FMT_KS_HIST, G, 0, store_key_slice(&key), val, &len, &lob, &found) == CN_OK &&
              found && lob;
    lob_loc loc = {0};
    base_cursor cur = {val, val + len};
    ok = ok && fmt_lob_decode(&cur, &loc.lob) && loc.lob.len == BIG_LEN + 2;
    const struct txn_env *env = txn_env(txn);
    loc.file = env->sm->slot;
    loc.lease = buf_file_lease(env->pool, loc.file);
    static uint8_t back[BIG_LEN + 2];
    uint32_t got = 0;
    for (uint32_t part = 0; ok && got < sizeof back; got += part)
        ok = lob_read(env->pool, nullptr, &loc, got, back + got, sizeof back - got, &part) == CN_OK && part > 0;
    txn_rollback(txn);
    return ok && memcmp(back + 2, big[which], BIG_LEN) == 0;
}

static uint64_t freed_lobs(struct txn_test *test)
{
    uint64_t rows = 0, lobs = 0;
    return bt_test_freed(&test->b, &rows, &lobs) == CN_OK ? lobs : UINT64_MAX;
}

static void lob_body(void *arg, uint32_t, int *failed)
{
    struct txn_test *test = arg;
    static struct val_builder builders[2];
    val_ref large[2];
    for (uint32_t i = 0; i < 2; i++) {
        memset(big[i], 'a' + (int)i, BIG_LEN);
        big[i][BIG_LEN - 1] = 'z';
        CN_CHECK(val_builder_init(&builders[i], &test->b.ctx, FMT_TAG_BYTES) == CN_OK);
        CN_CHECK(val_builder_append(&builders[i], (cn_slice){big[i], BIG_LEN}) == CN_OK);
        CN_CHECK(val_builder_finish(&builders[i], &large[i]) == CN_OK && large[i].tag == FMT_TAG_LOB_REF);
    }
    const struct store_key key = row_key(G, 1, 0);
    // The graph's own rows drain first, so the next step drains the large value.
    CN_CHECK(make_graph(test, G, "g") && drain_all() == CN_EOF);
    const uint64_t freed = freed_lobs(test);
    struct txn *txn = begin_stmt(test);
    CN_CHECK(txn != nullptr && put_at(txn, store_key_slice(&key), &large[0]) == CN_OK && end_commit(test, txn));
    // The drain copies the value for the base. The copy of the delta still belongs to its entry until the trim frees
    // it.
    CN_CHECK(step(store_drain_step, 0) == CN_OK && big_at(test, 0) && freed_lobs(test) == freed);
    CN_CHECK(run_out(store_trim_step, 0) == CN_EOF && big_at(test, 0) && freed_lobs(test) == freed + 1);
    txn = begin_stmt(test);
    CN_CHECK(txn != nullptr && put_at(txn, store_key_slice(&key), &large[1]) == CN_OK);
    CN_CHECK(txn_stmt_end(txn, CN_ERR_CONSTRAINT) == CN_ERR_CONSTRAINT);
    txn_rollback(txn);
    // The entry of the failed statement stays in the delta until a trim of a drained range that covers it.
    CN_CHECK(big_at(test, 0) && freed_lobs(test) == freed + 1 && delta_rows(test, FMT_KS_HIST, G) == 1);
    CN_CHECK(write_ids(test, G, 1, 2, 1, 0, 1) && drain_all() == CN_EOF && freed_lobs(test) == freed + 3);
    CN_CHECK(reads(test, G, 1, 2, 0, 1, 0, 0));
    for (uint32_t i = 0; i < 2; i++) {
        lob_loc temp;
        memcpy(&temp, large[i].u.raw, sizeof temp);
        lob_drop_temp(&test->b.ctx, &temp);
        val_builder_close(&builders[i]);
    }
}

/* A large value is drained into the base and its delta entry is trimmed, a newer version is written by a failed
 * statement, and a small value is drained over it. Each of the three large values reads whole while it is visible and
 * is freed exactly once: the delta's by the trim, the failed statement's by the trim after the next drain, and the
 * base's by the splice that replaced it. */
CN_TEST(u_lob_single_owner)
{
    struct txn_test *test = &drain_test;
    CN_CHECK(start(test, 2));
    CN_CHECK(buf_test_run(&test->b.s.base, 1, lob_body, test));
    stop(test);
}

/* ---- the begin gate ---- */

enum : uint32_t { GATE_N = 10000, GATE_VALUE = 900 };

static cn_status writer_begins(struct txn_test *test, const _Atomic uint32_t *cancel)
{
    struct sch_wait_desc wait = {0};
    struct txn *txn = nullptr;
    const cn_status status = txn_begin_task(test->mgr, 0, test->b.account, cancel, &wait, &txn);
    if (status == CN_OK) txn_rollback(txn);
    return status;
}

static bool reader_begins(struct txn_test *test)
{
    struct sch_wait_desc wait = {0};
    struct txn *txn = nullptr;
    if (txn_begin_task(test->mgr, TXN_READ_ONLY, 0, nullptr, &wait, &txn) != CN_OK) return false;
    txn_rollback(txn);
    return true;
}

static uint64_t delta_bytes(const struct txn_test *test)
{
    return atomic_load(&test->mgr->delta.n_pages) * FMT_PAGE_SIZE;
}

static void gate_body(void *arg, uint32_t, int *failed)
{
    struct txn_test *test = arg;
    static uint8_t fill[GATE_VALUE];
    memset(fill, 'v', sizeof fill);
    const val_ref value = {.tag = FMT_TAG_BYTES, .u.s = {fill, sizeof fill}};
    CN_CHECK(make_graph(test, G, "g") && drain_all() == CN_EOF);
    struct txn *holder = begin_stmt(test);
    CN_CHECK(holder != nullptr);
    for (uint64_t from = 0; from < GATE_N; from += 500) {
        struct txn *txn = begin_stmt(test);
        CN_CHECK(txn != nullptr);
        for (uint64_t id = from; id < from + 500; id++) {
            const struct store_key key = row_key(G, id, 0);
            CN_CHECK(put_at(txn, store_key_slice(&key), &value) == CN_OK);
        }
        CN_CHECK(end_commit(test, txn));
    }
    // The delta is past twice the cap, but the snapshot of the holder keeps every version above the horizon, so nothing
    // can fold.
    CN_CHECK(delta_bytes(test) > 2 * (4u << 20) && drain_all() == CN_EOF && writer_begins(test, nullptr) == CN_OK);
    CN_CHECK(atomic_load(&drain_store->delta_gate) == 0);
    txn_rollback(holder);
    CN_CHECK(step(store_drain_step, 0) == CN_OK && delta_bytes(test) > 2 * (4u << 20));
    CN_CHECK(writer_begins(test, nullptr) == CN_WAIT && reader_begins(test));
    const _Atomic uint32_t cancel = 1;
    CN_CHECK(writer_begins(test, &cancel) == CN_ERR_CANCELLED);
    // A failed step ends the task that would have reopened the gate, so the step reopens it, and the next good step
    // shuts it.
    store_drain_test_fail = CN_ERR_IO;
    CN_CHECK(step(store_drain_step, 0) == CN_ERR_IO && atomic_load(&drain_store->delta_gate) == 0);
    CN_CHECK(writer_begins(test, nullptr) == CN_OK);
    CN_CHECK(step(store_drain_step, 0) == CN_OK && writer_begins(test, nullptr) == CN_WAIT);
    uint32_t steps = 0;
    cn_status status = CN_OK;
    bool disk_full = false;
    for (; status == CN_OK && writer_begins(test, nullptr) == CN_WAIT; steps++) {
        if (!disk_full && delta_bytes(test) <= 2 * (4u << 20)) {
            store_drain_test_fail = CN_ERR_DISK_FULL;
            CN_CHECK(step(store_drain_step, 0) == CN_ERR_DISK_FULL);
            CN_CHECK(writer_begins(test, nullptr) == CN_ERR_DISK_FULL && reader_begins(test));
            disk_full = true;
        }
        status = step(store_drain_step, 0);
    }
    CN_CHECK(disk_full);
    CN_CHECK(status == CN_OK || status == CN_EOF);
    CN_CHECK(steps > 2 && delta_bytes(test) < 2 * (4u << 20) && drain_all() == CN_EOF);
    CN_CHECK(writer_begins(test, nullptr) == CN_OK && delta_rows(test, 0, G) == 0 &&
             shape_of(test, G).entries == GATE_N);
}

/* The delta passes twice the cap while a read-write transaction holds the horizon: drain finds nothing to fold and a
 * new writer begins. Once the holder ends, the first drain step sets the gate: a new writer waits, a reader does not,
 * a cancelled one stops; a step that fails opens the gate, and the next one that works shuts it again; the gate opens
 * for good once drain brings the delta below the cap. */
CN_TEST(u_drain_begin_wait)
{
    struct txn_test *test = &drain_test;
    CN_CHECK(start(test, 2));
    CN_CHECK(buf_test_run(&test->b.s.base, 1, gate_body, test));
    stop(test);
}

/* ---- maintenance claims ---- */

static void claim_body(void *arg, uint32_t, int *failed)
{
    struct txn_test *test = arg;
    CN_CHECK(make_graph(test, G, "g") && make_graph(test, G2, "h") && drain_all() == CN_EOF);
    CN_CHECK(write_ids(test, G, 0, 300, 1, 0, 1) && write_ids(test, G2, 0, 300, 1, 0, 1));
    CN_CHECK(step(store_drain_step, 0) == CN_OK && meta_rows(test, FMT_KS_DRAIN, FMT_KS_HIST, G) == 1);
    uint32_t slot = 0;
    CN_CHECK(store_claim_take(drain_store->claims, drain_store->n_claims, FMT_KS_HIST, G, 0, &slot));
    // The trim of G waits for the claim, while drain passes G by and drains G2.
    CN_CHECK(step(store_trim_step, 0) == CN_ERR_BUSY);
    for (uint32_t i = 0; i < 50; i++) CN_CHECK(step(store_drain_step, 0) == CN_OK);
    CN_CHECK(meta_rows(test, FMT_KS_DRAIN, FMT_KS_HIST, G) == 1 && delta_rows(test, FMT_KS_HIST, G2) == 0);
    CN_CHECK(shape_of(test, G2).entries == 300 && delta_rows(test, FMT_KS_HIST, G) == 300);
    store_claim_drop(drain_store->claims, slot);
    CN_CHECK(drain_all() == CN_EOF && shape_of(test, G).entries == 300 && delta_rows(test, 0, G) == 0);
    // A purge of G2 finds its KS_HIST tree claimed.
    struct txn *txn = begin_stmt(test);
    CN_CHECK(txn != nullptr && replace(txn, name_of("h"), 0) == CN_OK && end_commit(test, txn));
    CN_CHECK(write_ids(test, G, 0, 1, 1, 0, 2));
    CN_CHECK(store_claim_take(drain_store->claims, drain_store->n_claims, FMT_KS_HIST, G2, 0, &slot));
    CN_CHECK(run_out(store_purge_step, 1) == CN_ERR_BUSY && meta_rows(test, FMT_KS_TREEDIR, FMT_KS_HIST, G2) == 1);
    store_claim_drop(drain_store->claims, slot);
    CN_CHECK(run_out(store_purge_step, 1) == CN_EOF && meta_rows(test, FMT_KS_TREEDIR, 0, G2) == 0);
    CN_CHECK(write_ids(test, G, 0, 300, 1, 0, 2) && make_graph(test, G3, "s") && write_ids(test, G3, 0, 300, 1, 0, 2));
}

/* Two tasks drain on two workers at once, each step on a tree that the other does not hold. A step that claimed a
 * tree from a scan older than the other task's trim of it finds no delta left and answers CN_ERR_BUSY: try later
 * (store.h). */
static void parallel_body(void *arg, uint32_t index, int *failed)
{
    (void)arg;
    cn_status status = CN_ERR_BUSY;
    while (status == CN_ERR_BUSY) status = run_out(store_drain_step, index);
    CN_CHECK(status == CN_EOF);
}

static void parallel_check_body(void *arg, uint32_t, int *failed)
{
    struct txn_test *test = arg;
    CN_CHECK(meta_rows(test, FMT_KS_DRAIN, 0, 0) == 0 && delta_rows(test, 0, G) == 0 && delta_rows(test, 0, G3) == 0);
    CN_CHECK(reads(test, G, 0, 300, 0, 2, 0, 0) && reads(test, G3, 0, 300, 0, 2, 0, 0));
}

/* The trim of a claimed tree is refused, and the drain passes it by to the next tree, then drains it once the claim
 * goes. A purge step meets the claim of the dropped instance's tree and purges it after. Two tasks drain two graphs on
 * two workers at once. */
CN_TEST(u_tree_maintenance_exclusive)
{
    struct txn_test *test = &drain_test;
    CN_CHECK(start(test, 3));
    CN_CHECK(buf_test_run(&test->b.s.base, 1, claim_body, test));
    CN_CHECK(buf_test_run(&test->b.s.base, 2, parallel_body, test));
    CN_CHECK(buf_test_run(&test->b.s.base, 1, parallel_check_body, test));
    stop(test);
}

/* ---- purge ---- */

/* The default graph, created in a system transaction as ckpt_create does. */
static bool default_graph(struct txn_test *test)
{
    struct store_wstate wst = {0};
    struct sch_wait_desc wait = {0};
    const cn_slice name = name_of("default");
    const struct base_src src = base_src_slice(&name);
    struct txn *sys = nullptr;
    uint32_t sys_stmt = 0;
    if (txn_system_begin(test->mgr, &sys) != CN_OK || txn_stmt_begin(sys, true, &sys_stmt) != CN_OK) return false;
    const bool ok = store_graph_create(sys, &wst, &wait, &src, 1) == CN_OK && txn_stmt_end(sys, CN_OK) == CN_OK &&
                    txn_test_publish(test, sys) == CN_OK;
    txn_system_end(sys);
    return ok;
}

static uint64_t resolved(struct txn *txn, const char *name)
{
    const cn_slice text = name_of(name);
    const struct base_src src = base_src_slice(&text);
    uint64_t graph = 0;
    const cn_status status = store_graph_resolve(txn, &src, &graph);
    return status == CN_OK ? graph : status == CN_ERR_ENTITY_NOT_FOUND ? 0 : UINT64_MAX;
}

/* A commit in the default graph, so that the merge horizon passes the commit before it. */
static bool bump(struct txn_test *test)
{
    return write_ids(test, 1, 0, 1, 1, 0, 1);
}

/* A graph instance with base trees and newer delta rows. */
static bool filled(struct txn_test *test, uint64_t graph, const char *name)
{
    return make_graph(test, graph, name) && write_ids(test, graph, 0, 100, 1, 0, 1) && drain_all() == CN_EOF &&
           write_ids(test, graph, 0, 100, 3, 0, 2);
}

static bool purged(struct txn_test *test, uint64_t graph)
{
    return run_out(store_purge_step, 1) == CN_EOF && meta_rows(test, FMT_KS_TREEDIR, 0, graph) == 0 &&
           delta_rows(test, 0, graph) == 0;
}

static void purge_body(void *arg, uint32_t, int *failed)
{
    struct txn_test *test = arg;
    CN_CHECK(default_graph(test) && filled(test, G, "g"));
    const uint64_t trees = meta_rows(test, FMT_KS_TREEDIR, 0, G), rows = delta_rows(test, 0, G);
    CN_CHECK(trees >= 2 && rows > 0);
    struct txn *old = begin_ro(test), *holder = begin_stmt(test);
    CN_CHECK(old != nullptr && holder != nullptr && resolved(old, "g") == G && ids_are(old, G, 0, 100, 0, 1, 3, 2));
    struct txn *txn = begin_stmt(test);
    CN_CHECK(txn != nullptr && replace(txn, name_of("g"), 0) == CN_OK && end_commit(test, txn) && bump(test));
    // The holder's snapshot is below the drop, so the instance stays whole.
    CN_CHECK(run_out(store_purge_step, 1) == CN_EOF && meta_rows(test, FMT_KS_TREEDIR, 0, G) == trees);
    CN_CHECK(delta_rows(test, 0, G) > rows);
    txn_rollback(holder);
    CN_CHECK(purged(test, G));
    CN_CHECK(resolved(old, "g") == G && ids_are(old, G, 0, 100, 0, 1, 3, 2));
    txn_rollback(old);
    struct txn *now = begin_ro(test);
    CN_CHECK(now != nullptr && resolved(now, "g") == 0);
    txn_rollback(now);
    // The DROPPED row is drained into the base before the purge.
    CN_CHECK(filled(test, G2, "h"));
    txn = begin_stmt(test);
    CN_CHECK(txn != nullptr && replace(txn, name_of("h"), 0) == CN_OK && end_commit(test, txn) && bump(test));
    CN_CHECK(drain_all() == CN_EOF && delta_rows(test, 0, G2) == 0 && purged(test, G2));
    CN_CHECK(meta_rows(test, FMT_KS_TREEDIR, 0, 1) >= 1 && reads(test, 1, 0, 1, 0, 1, 0, 0));
}

/* A dropped instance with base trees and delta rows: a read-write transaction older than the drop holds the purge back.
 * Once it ends, the purge removes every tree and delta row of the instance, while an older read-only reader still
 * resolves and reads it whole. The same holds once the DROPPED row itself has been drained into the base. */
CN_TEST(u_model_graph_instance_purge)
{
    struct txn_test *test = &drain_test;
    CN_CHECK(start(test, 2));
    CN_CHECK(buf_test_run(&test->b.s.base, 1, purge_body, test));
    stop(test);
}

static void pinned_purge_body(void *arg, uint32_t, int *failed)
{
    struct txn_test *test = arg;
    CN_CHECK(default_graph(test) && filled(test, G, "g"));
    struct txn *old = begin_ro(test);
    CN_CHECK(old != nullptr && resolved(old, "g") == G && ids_are(old, G, 0, 100, 0, 1, 3, 2));
    struct txn *txn = begin_stmt(test);
    CN_CHECK(txn != nullptr && replace(txn, name_of("g"), G2) == CN_OK && put_int(txn, G2, 7, 0, 79) == CN_OK);
    CN_CHECK(end_commit(test, txn) && bump(test) && purged(test, G));
    CN_CHECK(resolved(old, "g") == G && ids_are(old, G, 0, 100, 0, 1, 3, 2));
    txn_rollback(old);
    struct txn *now = begin_ro(test);
    CN_CHECK(now != nullptr && resolved(now, "g") == G2 && int_at(now, G2, 7, 0) == 79);
    txn_rollback(now);
}

/* A read-only transaction pins the view and reads graph g. A replacement of g commits and a later commit raises the
 * horizon. The purge of the old instance runs to its end, and the second read of the reader returns the same rows. */
CN_TEST(s_purge_pinned_reader)
{
    struct txn_test *test = &drain_test;
    CN_CHECK(start(test, 2));
    CN_CHECK(buf_test_run(&test->b.s.base, 1, pinned_purge_body, test));
    stop(test);
}

/* ---- purge of dropped indexes ---- */

static struct store_key index_key(uint64_t index, uint64_t id)
{
    struct store_key key;
    store_key_ids(&key, FMT_KS_KEY, (const uint64_t[]){G, index, id}, 3);
    return key;
}

/* n rows of the index's tree in one commit. */
static bool index_rows(struct txn_test *test, uint64_t index, uint64_t n)
{
    struct txn *txn = begin_stmt(test);
    const val_ref null = {.tag = FMT_TAG_NULL};
    for (uint64_t id = 0; txn != nullptr && id < n; id++) {
        const struct store_key key = index_key(index, id);
        if (put_at(txn, store_key_slice(&key), &null) != CN_OK) return false;
    }
    return txn != nullptr && end_commit(test, txn);
}

/* The catalog entry of an index (unique: a constraint) with the trees of index, or its removal. */
static cn_status index_entry(struct txn *txn, uint64_t index, bool unique, bool drop)
{
    uint8_t body[1 + 8 * 3 + 4 + 8 + 2];
    base_wcursor out = {body, body + sizeof body};
    if (!base_wr_u8(&out, 0) || !base_wr_u64le(&out, G) || !base_wr_u64le(&out, 5) || !base_wr_u64le(&out, index) ||
        !base_wr_u8(&out, unique ? CAT_CONSTRAINT_UNIQUE : CAT_INDEX_VALUE) || !base_wr_u8(&out, CAT_ELEM_NODE) ||
        !base_wr_u8(&out, unique ? 1 : 0) || !base_wr_u8(&out, 1) || !base_wr_u64le(&out, 6) || !base_wr_u16le(&out, 0))
        return CN_ERR_INTERNAL;
    struct store_key key;
    store_key_tag(&key, FMT_KS_CATALOG);
    store_key_u8(&key, unique ? CAT_CONSTRAINT : CAT_INDEX);
    store_key_u64(&key, index + 1000);
    const val_ref value = {.tag = FMT_TAG_BYTES, .u.s = {body, sizeof body}};
    return put_at(txn, store_key_slice(&key), drop ? nullptr : &value);
}

static bool index_change(struct txn_test *test, uint64_t index, bool unique, bool drop)
{
    struct txn *txn = begin_stmt(test);
    return txn != nullptr && index_entry(txn, index, unique, drop) == CN_OK && end_commit(test, txn);
}

/* Rows of the index that txn reads, from its base tree and the delta. */
static uint64_t index_reads(struct txn *txn, uint64_t index, uint64_t n)
{
    uint64_t found_n = 0;
    for (uint64_t id = 0; id < n; id++) {
        const struct store_key key = index_key(index, id);
        uint8_t val[STORE_DVAL_MAX];
        uint32_t len = 0;
        bool lob = false, found = false;
        if (store_point_read(txn, FMT_KS_KEY, G, index, store_key_slice(&key), val, &len, &lob, &found) != CN_OK)
            return UINT64_MAX;
        found_n += found;
    }
    return found_n;
}

static uint64_t index_pages(struct txn_test *test, uint64_t index)
{
    struct store_shape shape = {.pages = UINT64_MAX};
    struct txn *txn = begin_ro(test);
    if (txn == nullptr) return UINT64_MAX;
    if (store_tree_shape(txn, FMT_KS_KEY, G, index, &shape) != CN_OK) shape.pages = UINT64_MAX;
    txn_rollback(txn);
    return shape.pages;
}

static void index_purge_body(void *arg, uint32_t, int *failed)
{
    enum : uint64_t { KEPT = 900, UNIQUE = 901, DROPPED = 902, BUILDING = 903, ROWS = 300, BIG = 60000 };
    struct txn_test *test = arg;
    CN_CHECK(default_graph(test) && make_graph(test, G, "g"));
    CN_CHECK(index_change(test, KEPT, false, false) && index_change(test, UNIQUE, true, false));
    CN_CHECK(index_change(test, DROPPED, false, false));
    CN_CHECK(index_rows(test, KEPT, ROWS) && index_rows(test, UNIQUE, ROWS) && index_rows(test, DROPPED, BIG));
    CN_CHECK(drain_all() == CN_EOF && index_rows(test, DROPPED, ROWS));
    CN_CHECK(meta_rows(test, FMT_KS_TREEDIR, FMT_KS_KEY, G) == 3 && delta_rows(test, FMT_KS_KEY, G) == ROWS);
    // The entry of a dropped index is gone, but a writer from before the drop still uses the index.
    struct txn *old = begin_ro(test), *holder = begin_stmt(test);
    CN_CHECK(old != nullptr && holder != nullptr && index_reads(old, DROPPED, ROWS) == ROWS);
    CN_CHECK(index_change(test, DROPPED, false, true) && bump(test));
    CN_CHECK(run_out(store_purge_step, 1) == CN_EOF && meta_rows(test, FMT_KS_TREEDIR, FMT_KS_KEY, G) == 3);
    CN_CHECK(delta_rows(test, FMT_KS_KEY, G) == ROWS);
    txn_rollback(holder);
    // Another build has written its graph's entry and committed rows of its own, but no entry yet names its index.
    struct txn *builder = begin_stmt(test);
    CN_CHECK(builder != nullptr && index_entry(builder, 1, false, false) == CN_OK);
    CN_CHECK(index_rows(test, BUILDING, ROWS) && bump(test));
    CN_CHECK(run_out(store_purge_step, 1) == CN_EOF && meta_rows(test, FMT_KS_TREEDIR, FMT_KS_KEY, G) == 3);
    txn_rollback(builder);
    // The purge stops in the middle of the tree, and a new one, which knows nothing of it, ends it.
    CN_CHECK(bump(test) && drain_all() == CN_EOF);
    CN_CHECK(meta_rows(test, FMT_KS_TREEDIR, FMT_KS_KEY, G) == 4 && delta_rows(test, FMT_KS_KEY, G) == 0);
    const uint64_t pages = index_pages(test, DROPPED);
    uint64_t left = pages;
    for (uint32_t i = 0; i < 8 && left == pages; i++) {
        CN_CHECK(step(store_purge_step, 1) == CN_OK);
        left = index_pages(test, DROPPED);
    }
    CN_CHECK(left != 0 && left < pages);
    store_maint_drop(&tasks[1]);
    memset(&tasks[1], 0, sizeof tasks[1]);
    CN_CHECK(run_out(store_purge_step, 1) == CN_EOF && meta_rows(test, FMT_KS_TREEDIR, FMT_KS_KEY, G) == 2);
    CN_CHECK(index_reads(old, DROPPED, ROWS) == ROWS);
    txn_rollback(old);
    struct txn *now = begin_ro(test);
    CN_CHECK(now != nullptr && index_reads(now, KEPT, ROWS) == ROWS && index_reads(now, UNIQUE, ROWS) == ROWS);
    txn_rollback(now);
}

/* Only the trees of an index that no catalog entry names go, once no writer is older than its drop and no writer of a
 * catalog entry is active; an older reader still reads them. */
CN_TEST(u_store_index_purge)
{
    struct txn_test *test = &drain_test;
    CN_CHECK(start(test, 2));
    CN_CHECK(buf_test_run(&test->b.s.base, 1, index_purge_body, test));
    stop(test);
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

static cn_status intern(struct txn *txn, uint64_t graph, const val_ref *term, uint64_t *id)
{
    struct store_wstate wst = {0};
    struct sch_wait_desc wait = {0};
    cn_status status = CN_OK;
    while ((status = store_intern_n(txn, &wst, &wait, FMT_KS_TERM2ID, 0, graph, 0, term, 1, id)) == CN_WAIT)
        spin(&wait);
    return status;
}

/* The term of the datatype in graph 0 reads back as its exact encoding. */
static bool term_is(struct txn_test *test, uint64_t id, const val_ref *term)
{
    struct txn *txn = begin_ro(test);
    if (txn == nullptr) return false;
    struct enc_sink want = {{enc_write}, {0}, 0}, got = {{enc_write}, {0}, 0};
    const bool same = val_encode(term, &want.sink) == CN_OK && store_term_get(txn, 0, id, &got.sink) == CN_OK &&
                      got.len == want.len && memcmp(got.buf, want.buf, got.len) == 0;
    txn_rollback(txn);
    return same;
}

static void datatype_body(void *arg, uint32_t, int *failed)
{
    struct txn_test *test = arg;
    static const char lexical[] = "7";
    const val_ref iri = {.tag = FMT_TAG_IRI, .u.s = {(const uint8_t *)"http://example.org/dt", 21}};
    CN_CHECK(default_graph(test) && make_graph(test, G, "g"));
    struct txn *txn = begin_stmt(test);
    uint64_t datatype = 0, id = 0;
    CN_CHECK(txn != nullptr && intern(txn, 0, &iri, &datatype) == CN_OK && datatype >> 63 == 0);
    // The literal "7"^^<dt> in G, with its datatype id taken from graph 0.
    uint8_t enc[12 + sizeof lexical];
    enc[0] = FMT_TAG_RDF_LITERAL;
    enc[1] = 1;
    enc[2] = (uint8_t)lexical[0];
    for (uint32_t i = 0; i < 8; i++) enc[3 + i] = (uint8_t)(datatype >> (8 * i));
    enc[11] = enc[12] = 0;
    val_ref literal = {0};
    base_cursor cur = {enc, enc + 13};
    CN_CHECK(val_decode(&cur, &literal) && cur.p == cur.end && literal.tag == FMT_TAG_RDF_LITERAL);
    CN_CHECK(intern(txn, G, &literal, &id) == CN_OK && end_commit(test, txn) && drain_all() == CN_EOF);
    CN_CHECK(meta_rows(test, FMT_KS_TREEDIR, FMT_KS_TERM2ID, G) == 1 && term_is(test, datatype, &iri));
    txn = begin_stmt(test);
    CN_CHECK(txn != nullptr && replace(txn, name_of("g"), 0) == CN_OK && end_commit(test, txn) && bump(test));
    CN_CHECK(purged(test, G) && term_is(test, datatype, &iri));
}

/* A literal of G names a datatype interned in graph 0. Dropping G and purging it to the end leaves the term of the
 * datatype in graph 0. */
CN_TEST(u_store_datatype_survives_purge)
{
    struct txn_test *test = &drain_test;
    CN_CHECK(start(test, 2));
    CN_CHECK(buf_test_run(&test->b.s.base, 1, datatype_body, test));
    stop(test);
}

/* ---- statistic reads inside a long transaction ---- */

enum : uint32_t { STAT_STMTS = 10000 };

/* The pages that a statistic read fixes, and its value. */
static uint64_t stat_fixes(struct txn_test *test, struct txn *txn, uint64_t subject, int64_t *sum)
{
    struct buf_stats before, after;
    buf_stats_read(bt_test_pool(&test->b), &before);
    *sum = sum_of(txn, subject);
    buf_stats_read(bt_test_pool(&test->b), &after);
    return after.hits + after.misses - before.hits - before.misses;
}

static void stat_stmts_body(void *arg, uint32_t, int *failed)
{
    struct txn_test *test = arg;
    int64_t sum = 0;
    uint32_t stmt_no = 0;
    CN_CHECK(make_graph(test, G, "g") && add_commit(test, 6, 1));
    struct txn *txn = begin_stmt(test);
    CN_CHECK(txn != nullptr && add(txn, 6, 1) == CN_OK);
    const uint64_t first = stat_fixes(test, txn, 6, &sum);
    CN_CHECK(sum == 2);
    for (uint32_t stmt = 1; stmt < STAT_STMTS && *failed == 0; stmt++) {
        CN_CHECK(txn_stmt_end(txn, CN_OK) == CN_OK && txn_stmt_begin(txn, true, &stmt_no) == CN_OK);
        CN_CHECK(store_stmt_open(txn, &test->b.ctx) == CN_OK && add(txn, 6, 1) == CN_OK);
    }
    const uint64_t last = stat_fixes(test, txn, 6, &sum);
    CN_CHECK(sum == STAT_STMTS + 1);
    if (last != first)
        printf("  a statistic read fixed %llu pages after one statement, %llu after %u\n", (unsigned long long)first,
               (unsigned long long)last, STAT_STMTS);
    CN_CHECK(last == first);
    txn_rollback(txn);
    CN_CHECK(sum_now(test, 6) == 1);
}

/* One transaction adds 1 to a counter in each of 10,000 statements. A statistic read fixes as many pages after the last
 * statement as after the first and reads the exact sum. After the rollback, only the committed increment counts. */
CN_TEST(u_store_stat_read_long_txn)
{
    struct txn_test *test = &drain_test;
    CN_CHECK(start(test, 2));
    CN_CHECK(buf_test_run(&test->b.s.base, 1, stat_stmts_body, test));
    stop(test);
}

/* ---- u_store_drain_block_rows ---- */

enum : uint32_t { BLOCK_NODES = 300, BLOCK_RELS = 11 };

static bool key_after(const uint64_t *a, const uint64_t *b)
{
    for (uint32_t col = 0; col < 4; col++)
        if (a[col] != b[col]) return a[col] > b[col];
    return false;
}

/* The blocks store_iter_next_block hands out for graph's KS_OUT, their rows, and whether those rows are in key order.
 */
static bool out_blocks(struct txn_test *test, uint64_t graph, uint64_t *blocks, uint64_t *rows, bool *ordered)
{
    static struct store_iter iter;
    static struct fmt_block block;
    struct store_key low;
    const uint8_t none = 0;
    struct txn *txn = begin_ro(test);
    if (txn == nullptr) return false;
    store_key_ids(&low, FMT_KS_OUT, (const uint64_t[]){graph}, 1);
    bool ok = store_iter_open(&iter, txn, &test->b.ctx, FMT_KS_OUT, graph, 0, store_key_slice(&low),
                              (cn_slice){&none, 0}, nullptr) == CN_OK;
    uint64_t prev[4] = {0};
    cn_status status = CN_OK;
    *blocks = 0;
    *rows = 0;
    *ordered = true;
    while (ok && (status = store_iter_next_block(&iter, &block)) == CN_OK) {
        *blocks += 1;
        for (uint32_t i = 0; i < block.n_rows; i++, (*rows)++) {
            uint64_t cur[4];
            for (uint32_t col = 0; col < 4; col++) cur[col] = block.columns[col][i];
            if (*rows != 0 && !key_after(cur, prev)) *ordered = false;
            memcpy(prev, cur, sizeof prev);
        }
    }
    ok = ok && status == CN_EOF;
    store_iter_close(&iter);
    txn_rollback(txn);
    return ok;
}

/* Creates nodes in one commit, then the relationships of each node in a commit of their own. Drains after every commit
 * when each is set, else once after the last. */
static void block_rows(struct txn_test *test, bool each, int *failed)
{
    uint64_t type = 0, blocks = 0, rows = 0;
    bool ordered = false;
    val_ref name = kb_text("T0");
    CN_CHECK(make_graph(test, G, "g"));
    struct txn *txn = begin_stmt(test);
    CN_CHECK(txn != nullptr && kb_intern(txn, FMT_NAME_RTYPE, &name, 1, &type) == CN_OK);
    for (uint32_t i = 1; i <= BLOCK_NODES; i++) CN_CHECK(kb_node_create(txn, 0, &kb_node[i]) == CN_OK);
    CN_CHECK(end_commit(test, txn) && drain_all() == CN_EOF);
    for (uint32_t i = 1; i <= BLOCK_NODES; i++) {
        txn = begin_stmt(test);
        CN_CHECK(txn != nullptr);
        for (uint32_t j = 1; j <= BLOCK_RELS; j++) {
            uint64_t rel = 0;
            CN_CHECK(kb_relate(txn, kb_node[i], type, kb_node[1 + (i + j) % BLOCK_NODES], &rel) == CN_OK);
        }
        CN_CHECK(end_commit(test, txn) && (!each || drain_all() == CN_EOF));
    }
    CN_CHECK(each || drain_all() == CN_EOF);
    CN_CHECK(out_blocks(test, G, &blocks, &rows, &ordered));
    CN_CHECK(rows == BLOCK_NODES * BLOCK_RELS && ordered && blocks <= rows / 64 + 8);
}

static void block_rows_body(void *arg, uint32_t, int *failed)
{
    block_rows(arg, false, failed);
}

static void block_rows_each_body(void *arg, uint32_t, int *failed)
{
    block_rows(arg, true, failed);
}

/* 300 nodes, then 11 relationships from each in a commit of its own, all drained at the end: the steps fold many rows
 * each, and the drained KS_OUT comes back in key order, in blocks averaging more than 64 rows. */
CN_TEST(u_store_drain_block_rows)
{
    struct txn_test *test = &drain_test;
    CN_CHECK(start(test, 2));
    CN_CHECK(buf_test_run(&test->b.s.base, 1, block_rows_body, test));
    stop(test);
}

/* The same with every commit drained before the next, in a pool that nothing cleans: the cache fills with dirty pages,
 * and a read that needs two missing pages in turn still ends. */
CN_TEST(u_store_drain_dirty_pool)
{
    struct txn_test *test = &drain_test;
    CN_CHECK(start(test, 2));
    CN_CHECK(buf_test_run(&test->b.s.base, 1, block_rows_each_body, test));
    stop(test);
}

/* ---- u_store_drain_wide_values ---- */

enum : uint32_t { WIDE_N = 200, WIDE_LEN = 990 };
static uint8_t wide_vals[WIDE_N][WIDE_LEN];

/* Fills the value of node's property with letters, each derived from the node and its position: a string must be UTF-8.
 */
static void wide_fill(uint64_t node)
{
    uint8_t *val = wide_vals[node - 1];
    for (uint32_t i = 0; i < WIDE_LEN; i++) val[i] = (uint8_t)('a' + (node * 2654435761u + i * 40503u) / 65536 % 26);
}

/* The property of node reads back inline, as the string it was written with. */
static bool wide_at(struct txn *txn, uint64_t node)
{
    const struct store_key key = prop_key(node);
    uint8_t val[STORE_DVAL_MAX];
    uint32_t len = 0;
    bool lob = false, found = false;
    if (store_point_read(txn, FMT_KS_NPROP, G, 0, store_key_slice(&key), val, &len, &lob, &found) != CN_OK || !found ||
        lob)
        return false;
    val_ref got;
    base_cursor cur = {val, val + len};
    return val_decode(&cur, &got) && got.tag == FMT_TAG_STRING && got.u.s.len == WIDE_LEN &&
           memcmp(got.u.s.ptr, wide_vals[node - 1], WIDE_LEN) == 0;
}

static void wide_body(void *arg, uint32_t, int *failed)
{
    struct txn_test *test = arg;
    CN_CHECK(make_graph(test, G, "g"));
    struct txn *txn = begin_stmt(test);
    CN_CHECK(txn != nullptr);
    for (uint64_t node = 1; node <= WIDE_N; node++) {
        wide_fill(node);
        const val_ref value = {.tag = FMT_TAG_STRING, .u.s = {wide_vals[node - 1], WIDE_LEN}};
        const struct store_key key = prop_key(node);
        CN_CHECK(put_at(txn, store_key_slice(&key), &value) == CN_OK);
    }
    CN_CHECK(end_commit(test, txn) && drain_all() == CN_EOF);
    struct txn *ro = begin_ro(test);
    CN_CHECK(ro != nullptr);
    for (uint64_t node = 1; node <= WIDE_N; node++) CN_CHECK(wide_at(ro, node));
    txn_rollback(ro);
}

/* 200 nodes, each with a 990-byte string property, written in one commit: the drain returns no error and every value
 * reads back byte for byte. */
CN_TEST(u_store_drain_wide_values)
{
    struct txn_test *test = &drain_test;
    CN_CHECK(start(test, 2));
    CN_CHECK(buf_test_run(&test->b.s.base, 1, wide_body, test));
    stop(test);
}

/* Properties of 40 nodes, bytes on the odd ones and strings on the even ones: the drain builds leaves whose rows have
 * no bounds, and every value reads back. */
static void unordered_body(void *arg, uint32_t, int *failed)
{
    struct txn_test *test = arg;
    CN_CHECK(make_graph(test, G, "g"));
    struct txn *txn = begin_stmt(test);
    CN_CHECK(txn != nullptr);
    for (uint64_t node = 1; node <= 40; node++) {
        const uint8_t body[4] = {0xFF, 0x00, (uint8_t)node, 'x'};
        const val_ref value = {.tag = node % 2 == 1 ? FMT_TAG_BYTES : FMT_TAG_STRING, .u.s = {body + 3, 1}};
        const val_ref bytes = {.tag = FMT_TAG_BYTES, .u.s = {body, 3}};
        const struct store_key key = prop_key(node);
        CN_CHECK(put_at(txn, store_key_slice(&key), node % 2 == 1 ? &bytes : &value) == CN_OK);
    }
    CN_CHECK(end_commit(test, txn) && drain_all() == CN_EOF && delta_rows(test, FMT_KS_NPROP, G) == 0);
    struct txn *ro = begin_ro(test);
    CN_CHECK(ro != nullptr);
    for (uint64_t node = 1; node <= 40; node++) {
        const struct store_key key = prop_key(node);
        uint8_t val[STORE_DVAL_MAX];
        uint32_t len = 0;
        bool lob = false, found = false;
        CN_CHECK(store_point_read(ro, FMT_KS_NPROP, G, 0, store_key_slice(&key), val, &len, &lob, &found) == CN_OK);
        val_ref got;
        base_cursor cur = {val, val + len};
        CN_CHECK(found && !lob && val_decode(&cur, &got));
        if (node % 2 == 1)
            CN_CHECK(got.tag == FMT_TAG_BYTES && got.u.s.len == 3 && got.u.s.ptr[2] == (uint8_t)node);
        else
            CN_CHECK(got.tag == FMT_TAG_STRING && got.u.s.len == 1 && got.u.s.ptr[0] == 'x');
    }
    txn_rollback(ro);
}

CN_TEST(u_store_drain_unordered_values)
{
    struct txn_test *test = &drain_test;
    CN_CHECK(start(test, 2));
    CN_CHECK(buf_test_run(&test->b.s.base, 1, unordered_body, test));
    stop(test);
}
