/* Drain, trim and purge steps over a real delta, transaction manager and store: base shapes, readers across a drain
 * and its trim, counters, large values, the begin gate, maintenance claims and the purge of dropped graph instances. */
#include <windows.h>

#include <string.h>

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
        SwitchToThread();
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
    while (atomic_load_explicit(wait->word, memory_order_acquire) == wait->value) SwitchToThread();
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
    cn_status status = txn_test_commit(test, txn);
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

/* Rows of meta under tag (KS_TREEDIR or KS_DRAIN), of the trees of keyspace and graph when they are not 0. */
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

/* The range end of meta's first KS_DRAIN row, a base key, when the row is of graph's KS_HIST tree. */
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

/* Walks graph's KS_HIST base tree: version 2 exactly below end (empty: the whole tree), version 1 above; straddles when
 * a leaf holds keys on both sides of end, so the step stopped inside it. */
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

/* Pages below the root that bt counts as underfull: an inner page with fewer than 3 children, a slotted leaf whose
 * slots and cells use less than a quarter of its cell area. */
// NOLINTNEXTLINE(misc-no-recursion): one call per tree level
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

/* The KS_TREEDIR rows and owner publication a checkpoint commit installs, as ckpt's leader would. */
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

/* A bulk-built KS_HIST tree of graph holding version 1 at ids [0, n). */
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

/* A bulk-built tree of height 1 drained through updates, deletes and inserts; then emptied, and drained again from no
 * root. */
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

/* A trim that leaves one entry in eight, those of a writer still open, merges the leaves it touches: no page below the
 * delta's root is underfull. */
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

/* A bulk-built base tree of height 1 drained through updates, deletes and inserts, emptied, and drained from no root; a
 * tree of height 3 with full-length separators drained in steps that stop inside input leaves, each leaving version 2
 * below its range end and version 1 at and above it in the same leaf; and a trim that leaves one entry in eight leaves
 * no page below the delta's root underfull. */
CN_TEST(u_store_drain_shapes)
{
    struct txn_test *test = &drain_test;
    CN_CHECK(start(test, 2));
    CN_CHECK(buf_test_run(&test->b.s.base, 1, shapes_body, test));
    stop(test);
}

/* ---- readers across a drain and its trim ---- */

/* At S a read-only transaction reads j and d, and no k; a later commit inserts k, updates j and deletes d, and a drain
 * folds it: the reader reads what it read before, before and after the trim, while a new one reads the commit. */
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

/* k exists only in the delta when a read-only transaction begins; after the drain and the trim of the current view,
 * and a later update drained in turn, that reader still reads its k from the delta its view froze. */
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
static _Atomic uint32_t writes_done, drain_done;

static void graph_body(void *arg, uint32_t, int *failed)
{
    CN_CHECK(make_graph(arg, G, "g"));
}

/* Worker 0 drains while worker 1 rewrites the range round after round; a reader pinned at round 8 checks its values
 * once every round is drained and trimmed. */
static void under_writes_body(void *arg, uint32_t index, int *failed)
{
    struct txn_test *test = arg;
    const ULONGLONG deadline = GetTickCount64() + 120000;
    if (index == 0) {
        uint64_t steps = 0;
        while (atomic_load(&writes_done) == 0 && GetTickCount64() < deadline) {
            const cn_status status = step(store_drain_step, 0);
            CN_CHECK(status == CN_OK || status == CN_EOF);
            steps += status == CN_OK;
        }
        CN_CHECK(drain_all() == CN_EOF && steps > 0);
        atomic_store(&drain_done, 1);
        return;
    }
    struct txn *pinned = nullptr;
    for (uint32_t round = 1; round <= ROUNDS; round++) {
        CN_CHECK(write_ids(test, G, 0, UNDER_N, 1, 0, round));
        if (round != PIN_ROUND) continue;
        pinned = begin_ro(test);
        CN_CHECK(pinned != nullptr);
    }
    atomic_store(&writes_done, 1);
    while (atomic_load(&drain_done) == 0 && GetTickCount64() < deadline) SwitchToThread();
    CN_CHECK(atomic_load(&drain_done) == 1 && ids_are(pinned, G, 0, UNDER_N, 0, PIN_ROUND, 0, 0));
    txn_rollback(pinned);
}

static void under_check_body(void *arg, uint32_t, int *failed)
{
    struct txn_test *test = arg;
    CN_CHECK(delta_rows(test, 0, G) == 0 && meta_rows(test, FMT_KS_DRAIN, 0, 0) == 0);
    CN_CHECK(shape_of(test, G).entries == UNDER_N && reads(test, G, 0, UNDER_N, 0, ROUNDS, 0, 0));
}

/* Writers update the range being drained: once every step's trim ran, a reader pinned between rounds reads its round
 * and a new one the last. */
CN_TEST(s_drain_under_writes)
{
    struct txn_test *test = &drain_test;
    atomic_store(&writes_done, 0);
    atomic_store(&drain_done, 0);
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
    CN_CHECK(add_commit(test, 5, 1) && sum_now(test, 5) == 11);
    // Between the splice and the trim the increment is in the base, folded at its commit, and still in the delta.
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
 * with a reader's own uncommitted +2 on top, and after it; a later +5 reads 16 before and after its drain. */
CN_TEST(u_store_sum_no_double_drain)
{
    struct txn_test *test = &drain_test;
    CN_CHECK(start(test, 2));
    CN_CHECK(buf_test_run(&test->b.s.base, 1, no_double_body, test));
    stop(test);
}

enum : uint32_t { WRITERS = 16 };

/* Bodies 0 to 15 add index + 1; body 16 runs drain steps meanwhile. */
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
        SwitchToThread();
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

/* ---- conflicts across a drain ---- */

static void conflict_body(void *arg, uint32_t, int *failed)
{
    struct txn_test *test = arg;
    enum : uint64_t { K = 1, J = 2 };
    CN_CHECK(make_graph(test, G, "g") && write_ids(test, G, K, J + 1, 1, 0, 1));
    struct txn *open = begin_stmt(test);
    CN_CHECK(open != nullptr && int_at(open, G, K, 0) == K * 10 + 1);
    CN_CHECK(write_ids(test, G, K, K + 1, 1, 0, 2) && drain_all() == CN_EOF);
    // The versions at or below the open writer's snapshot are folded and trimmed; the newer one of k stays.
    CN_CHECK(shape_of(test, G).entries == 2 && delta_rows(test, FMT_KS_HIST, G) == 1);
    CN_CHECK(put_int(open, G, J, 0, J * 10 + 3) == CN_OK);
    CN_CHECK(put_int(open, G, K, 0, K * 10 + 3) == CN_ERR_CONFLICT);
    txn_rollback(open);
    CN_CHECK(reads(test, G, K, K + 1, 0, 2, 0, 0) && reads(test, G, J, J + 1, 0, 1, 0, 0));
}

/* A writer open across a drain: the version it did not see stays in the delta, so its write of that key conflicts,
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
    // The drain copies the value for the base; the delta's copy stays its entry's until the trim frees it.
    CN_CHECK(step(store_drain_step, 0) == CN_OK && big_at(test, 0) && freed_lobs(test) == freed);
    CN_CHECK(run_out(store_trim_step, 0) == CN_EOF && big_at(test, 0) && freed_lobs(test) == freed + 1);
    txn = begin_stmt(test);
    CN_CHECK(txn != nullptr && put_at(txn, store_key_slice(&key), &large[1]) == CN_OK);
    CN_CHECK(txn_stmt_end(txn, CN_ERR_CONSTRAINT) == CN_ERR_CONSTRAINT);
    txn_rollback(txn);
    // The failed statement's entry stays in the delta until a trim of a drained range covering it.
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

/* A large value drained into the base, its delta entry trimmed, a newer version written by a failed statement, and a
 * small value drained over it: each of the three large values reads whole while it is visible and is freed exactly
 * once: the delta's by the trim, the failed statement's by the trim after the next drain, and the base's by the
 * splice that replaced it. */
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
    // Past twice the cap, but the holder's snapshot keeps every version above the horizon: nothing can fold.
    CN_CHECK(delta_bytes(test) > 2 * (4u << 20) && drain_all() == CN_EOF && writer_begins(test, nullptr) == CN_OK);
    CN_CHECK(atomic_load(&drain_store->delta_gate) == 0);
    txn_rollback(holder);
    CN_CHECK(step(store_drain_step, 0) == CN_OK && delta_bytes(test) > 2 * (4u << 20));
    CN_CHECK(writer_begins(test, nullptr) == CN_WAIT && reader_begins(test));
    const _Atomic uint32_t cancel = 1;
    CN_CHECK(writer_begins(test, &cancel) == CN_ERR_CANCELLED);
    uint32_t steps = 0;
    cn_status status = CN_OK;
    for (; status == CN_OK && writer_begins(test, nullptr) == CN_WAIT; steps++) status = step(store_drain_step, 0);
    CN_CHECK(status == CN_OK || status == CN_EOF);
    CN_CHECK(steps > 2 && delta_bytes(test) < 2 * (4u << 20) && drain_all() == CN_EOF);
    CN_CHECK(writer_begins(test, nullptr) == CN_OK && delta_rows(test, 0, G) == 0 &&
             shape_of(test, G).entries == GATE_N);
}

/* The delta passes twice the cap while a read-write transaction holds the horizon: drain finds nothing to fold and a
 * new writer begins. Once the holder ends, the first drain step sets the gate: a new writer waits, a reader does not,
 * a cancelled one stops; the gate opens again once drain brings the delta below the cap. */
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
    // The trim of G waits for the claim; drain passes G by and drains G2.
    CN_CHECK(step(store_trim_step, 0) == CN_ERR_BUSY);
    for (uint32_t i = 0; i < 50; i++) CN_CHECK(step(store_drain_step, 0) == CN_OK);
    CN_CHECK(meta_rows(test, FMT_KS_DRAIN, FMT_KS_HIST, G) == 1 && delta_rows(test, FMT_KS_HIST, G2) == 0);
    CN_CHECK(shape_of(test, G2).entries == 300 && delta_rows(test, FMT_KS_HIST, G) == 300);
    store_claim_drop(drain_store->claims, slot);
    CN_CHECK(drain_all() == CN_EOF && shape_of(test, G).entries == 300 && delta_rows(test, 0, G) == 0);
    // A purge of G2 meets its KS_HIST tree claimed.
    struct txn *txn = begin_stmt(test);
    CN_CHECK(txn != nullptr && replace(txn, name_of("h"), 0) == CN_OK && end_commit(test, txn));
    CN_CHECK(write_ids(test, G, 0, 1, 1, 0, 2));
    CN_CHECK(store_claim_take(drain_store->claims, drain_store->n_claims, FMT_KS_HIST, G2, 0, &slot));
    CN_CHECK(run_out(store_purge_step, 1) == CN_ERR_BUSY && meta_rows(test, FMT_KS_TREEDIR, FMT_KS_HIST, G2) == 1);
    store_claim_drop(drain_store->claims, slot);
    CN_CHECK(run_out(store_purge_step, 1) == CN_EOF && meta_rows(test, FMT_KS_TREEDIR, 0, G2) == 0);
    CN_CHECK(write_ids(test, G, 0, 300, 1, 0, 2) && make_graph(test, G3, "s") && write_ids(test, G3, 0, 300, 1, 0, 2));
}

/* Two tasks drain on two workers at once, each step on a tree the other does not hold. */
static void parallel_body(void *arg, uint32_t index, int *failed)
{
    (void)arg;
    CN_CHECK(run_out(store_drain_step, index) == CN_EOF);
}

static void parallel_check_body(void *arg, uint32_t, int *failed)
{
    struct txn_test *test = arg;
    CN_CHECK(meta_rows(test, FMT_KS_DRAIN, 0, 0) == 0 && delta_rows(test, 0, G) == 0 && delta_rows(test, 0, G3) == 0);
    CN_CHECK(reads(test, G, 0, 300, 0, 2, 0, 0) && reads(test, G3, 0, 300, 0, 2, 0, 0));
}

/* A claimed tree's trim is refused and the drain passes it by to the next tree, then drains it once the claim goes;
 * a purge step meets the claim of the dropped instance's tree and purges it after; two tasks drain two graphs on two
 * workers at once. */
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

/* A commit in the default graph, so the merge horizon passes the commit before it. */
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
    // The holder's snapshot is below the drop: the instance stays whole.
    CN_CHECK(run_out(store_purge_step, 1) == CN_EOF && meta_rows(test, FMT_KS_TREEDIR, 0, G) == trees);
    CN_CHECK(delta_rows(test, 0, G) > rows);
    txn_rollback(holder);
    CN_CHECK(purged(test, G));
    CN_CHECK(resolved(old, "g") == G && ids_are(old, G, 0, 100, 0, 1, 3, 2));
    txn_rollback(old);
    struct txn *now = begin_ro(test);
    CN_CHECK(now != nullptr && resolved(now, "g") == 0);
    txn_rollback(now);
    // The DROPPED row drained into the base before the purge.
    CN_CHECK(filled(test, G2, "h"));
    txn = begin_stmt(test);
    CN_CHECK(txn != nullptr && replace(txn, name_of("h"), 0) == CN_OK && end_commit(test, txn) && bump(test));
    CN_CHECK(drain_all() == CN_EOF && delta_rows(test, 0, G2) == 0 && purged(test, G2));
    CN_CHECK(meta_rows(test, FMT_KS_TREEDIR, 0, 1) >= 1 && reads(test, 1, 0, 1, 0, 1, 0, 0));
}

/* A dropped instance with base trees and delta rows: a read-write transaction older than the drop holds the purge
 * back; once it ends, the purge removes every tree and delta row of the instance while an older read-only reader still
 * resolves and reads it whole. The same once the DROPPED row itself was drained into the base. */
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

/* A read-only transaction pins the view and reads graph g; a replacement of g commits and a later commit raises the
 * horizon; the purge of the old instance runs to its end, and the reader's second read returns the same rows. */
CN_TEST(s_purge_pinned_reader)
{
    struct txn_test *test = &drain_test;
    CN_CHECK(start(test, 2));
    CN_CHECK(buf_test_run(&test->b.s.base, 1, pinned_purge_body, test));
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

/* The datatype's term in graph 0 reads back as its exact encoding. */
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
    // The literal "7"^^<dt> in G, its datatype id taken from graph 0.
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

/* A literal of G names a datatype interned in graph 0; dropping G and purging it to the end leaves the datatype's
 * term in graph 0. */
CN_TEST(u_store_datatype_survives_purge)
{
    struct txn_test *test = &drain_test;
    CN_CHECK(start(test, 2));
    CN_CHECK(buf_test_run(&test->b.s.base, 1, datatype_body, test));
    stop(test);
}
