/* The merged stream of a delta and a base tree against a reference model of rules 1 to 3. */
#include "bt_test.h"
#include "cn_test.h"
#include "store_internal.h"

enum : uint32_t { KEYS = 300, VERSIONS_MAX = 70, TXNS = 400, ROUNDS = 60, GRAPH = 7, VAL_BYTES = 120 };
enum : uint8_t { T_COMMITTED, T_ABORTED, T_ACTIVE };

struct version {
    uint64_t txn;
    uint32_t stmt;
    uint8_t flag;
    int64_t add;
};
struct mkey {
    int64_t base_sum;
    uint64_t folded;
    struct version v[VERSIONS_MAX]; /* newest first: txn, then stmt, descending */
    uint32_t n;
    bool has_base;
};
struct reader {
    uint64_t snapshot, own;
    uint32_t stmt;
    uint32_t calls, bump_every, fail_at;
    _Atomic uint64_t gen;
};

static struct bt_test merge_test;
static struct mkey model[KEYS];
static uint8_t txn_state[TXNS];
static uint64_t txn_csn[TXNS];
static struct store_merge merge;

static struct store_key key_of(uint16_t tag, uint32_t id)
{
    struct store_key key;
    const uint64_t ids[3] = {GRAPH, id / 10, (uint64_t)id * 3};
    store_key_ids(&key, tag, ids, 3);
    return key;
}

static void value_of(uint8_t *buf, uint32_t id, uint64_t txn)
{
    buf[0] = FMT_TAG_BYTES;
    for (uint32_t i = 1; i < VAL_BYTES; i++) buf[i] = (uint8_t)((uint64_t)id * 31 + txn * 7 + i);
    // The id of the writer in clear, so that the values of two versions never collide.
    for (uint32_t i = 0; i < 2; i++) buf[1 + i] = (uint8_t)(txn >> (8 * i));
}

static cn_status vis(void *ctx, uint64_t writer, uint32_t stmt, bool *visible, uint64_t *csn)
{
    struct reader *rdr = ctx;
    if (++rdr->calls == rdr->fail_at) return CN_ERR_IO;
    if (rdr->bump_every != 0 && rdr->calls % rdr->bump_every == 0) atomic_fetch_add(&rdr->gen, 1);
    *csn = 0;
    if (writer == rdr->own) {
        *visible = stmt <= rdr->stmt;
    } else {
        *visible = txn_state[writer] == T_COMMITTED && txn_csn[writer] <= rdr->snapshot;
        *csn = *visible ? txn_csn[writer] : 0;
    }
    return CN_OK;
}

/* Rules 1 to 3 on the model: false when the key has no visible row. */
static bool expect(const struct mkey *mkey, const struct reader *rdr, bool sum, uint8_t *kind, int64_t *total,
                   uint64_t *txn)
{
    *total = mkey->base_sum;
    bool any = false;
    for (uint32_t i = 0; i < mkey->n; i++) {
        const struct version *ver = &mkey->v[i];
        bool visible = ver->txn == rdr->own ? ver->stmt <= rdr->stmt
                                            : txn_state[ver->txn] == T_COMMITTED && txn_csn[ver->txn] <= rdr->snapshot;
        uint64_t csn = ver->txn == rdr->own ? 0 : txn_csn[ver->txn];
        if (!visible) continue;
        if (sum) {
            if (csn == 0 || csn > mkey->folded) {
                *total += ver->add;
                any = true;
            }
            continue;
        }
        *kind = ver->flag;
        *txn = ver->txn;
        return ver->flag == FMT_DELTA_VALUE;
    }
    *kind = 0xFF;
    return sum ? mkey->has_base || any : mkey->has_base;
}

static bool fill(struct bt_test *test, bt_tree *delta, bt_tree *base, uint16_t tag, bool sum, uint64_t *seed)
{
    uint8_t val[STORE_DVAL_MAX];
    for (uint32_t id = 0; id < KEYS; id++) {
        struct mkey *mkey = &model[id];
        *mkey = (struct mkey){.has_base = bt_test_rand(seed) % 2 == 0};
        struct store_key key = key_of(tag, id);
        if (mkey->has_base) {
            uint32_t prefix = store_base_prefix(tag);
            cn_slice stripped = {key.b + prefix, key.len - prefix};
            uint32_t len = VAL_BYTES;
            if (sum) {
                mkey->base_sum = (int64_t)(bt_test_rand(seed) % 100);
                mkey->folded = bt_test_rand(seed) % TXNS;
                val[0] = FMT_TAG_MERGE_SUM;
                for (uint32_t i = 0; i < 8; i++) {
                    val[1 + i] = (uint8_t)((uint64_t)mkey->base_sum >> (8 * i));
                    val[9 + i] = (uint8_t)(mkey->folded >> (8 * i));
                }
                len = 17;
            } else {
                value_of(val, id, 0);
            }
            if (bt_test_put(test, base, stripped, (cn_slice){val, len}, BT_PUT_UPSERT) != CN_OK) return false;
        }
        // One key in thirty gets a long group of versions that spans leaves.
        mkey->n = id % 30 == 7 ? VERSIONS_MAX : (uint32_t)(bt_test_rand(seed) % 5);
        uint64_t txn = TXNS;
        for (uint32_t i = 0; i < mkey->n; i++) {
            struct version *ver = &mkey->v[i];
            txn -= 1 + bt_test_rand(seed) % (TXNS / VERSIONS_MAX / 2);
            ver->txn = txn;
            ver->stmt = 1 + (uint32_t)(bt_test_rand(seed) % 3);
            uint32_t len = 1;
            if (sum) {
                ver->flag = FMT_DELTA_INCREMENT;
                ver->add = (int64_t)(bt_test_rand(seed) % 9) - 4;
                for (uint32_t byte = 0; byte < 8; byte++) val[1 + byte] = (uint8_t)((uint64_t)ver->add >> (8 * byte));
                len = 9;
            } else {
                ver->flag = bt_test_rand(seed) % 4 == 0 ? FMT_DELTA_TOMBSTONE : FMT_DELTA_VALUE;
                if (ver->flag == FMT_DELTA_VALUE) {
                    value_of(val + 1, id, txn);
                    len += VAL_BYTES;
                }
            }
            val[0] = ver->flag;
            struct store_key dkey = key;
            store_key_suffix(&dkey, ver->txn, ver->stmt);
            if (bt_test_put(test, delta, store_key_slice(&dkey), (cn_slice){val, len}, BT_PUT_UPSERT) != CN_OK)
                return false;
        }
    }
    return true;
}

static void states(uint64_t *seed)
{
    for (uint32_t i = 0; i < TXNS; i++) {
        uint64_t roll = bt_test_rand(seed) % 10;
        txn_state[i] = roll < 6 ? T_COMMITTED : roll < 9 ? T_ABORTED : T_ACTIVE;
        txn_csn[i] = 1 + bt_test_rand(seed) % 1000;
    }
}

/* One read of [low, high) compared with the model, key by key. */
static bool round_ok(struct bt_test *test, const bt_tree *delta, const bt_tree *base, uint16_t tag, bool sum,
                     struct reader *rdr, uint32_t low, uint32_t high)
{
    struct store_key klo = key_of(tag, low), khi = key_of(tag, high);
    cn_slice hi_slice = high >= KEYS ? (cn_slice){nullptr, 0} : store_key_slice(&khi);
    const _Atomic uint64_t *gen = rdr->bump_every != 0 ? &rdr->gen : nullptr;
    cn_status status = store_merge_open(&merge, bt_test_pool(test), test->s.sm, delta, base, nullptr,
                                        store_key_slice(&klo), hi_slice, sum, nullptr, vis, rdr, gen, nullptr, nullptr);
    bool ok = status == CN_OK;
    uint32_t id = low;
    while (ok) {
        cn_slice key, value;
        bool lob = true;
        status = store_merge_next(&merge, &key, &value, &lob);
        if (status != CN_OK) break;
        uint8_t kind = 0;
        int64_t total = 0;
        uint64_t txn = 0;
        while (id < high && id < KEYS && !expect(&model[id], rdr, sum, &kind, &total, &txn)) id++;
        struct store_key want = key_of(tag, id);
        ok = id < high && id < KEYS && !lob && store_key_cmp(key, store_key_slice(&want)) == 0;
        if (ok && sum) {
            ok = value.len == 9 && value.ptr[0] == FMT_TAG_INTEGER;
            int64_t got = 0;
            for (uint32_t i = 0; ok && i < 8; i++) got |= (int64_t)((uint64_t)value.ptr[1 + i] << (8 * i));
            ok = ok && got == total;
        } else if (ok) {
            uint8_t buf[VAL_BYTES];
            value_of(buf, id, kind == FMT_DELTA_VALUE ? txn : 0);
            ok = value.len == VAL_BYTES && memcmp(value.ptr, buf, VAL_BYTES) == 0;
            // A row read from the base names its leaf, and one read from the delta names none.
            ok = ok && (kind == FMT_DELTA_VALUE) == (merge.out_leaf == 0);
        }
        id++;
    }
    uint8_t kind = 0;
    int64_t total = 0;
    uint64_t txn = 0;
    while (ok && rdr->fail_at == 0 && id < high && id < KEYS) ok = !expect(&model[id++], rdr, sum, &kind, &total, &txn);
    store_merge_close(&merge);
    return ok && (rdr->fail_at != 0 ? status == CN_ERR_IO : status == CN_EOF);
}

static void merge_body(void *arg, uint32_t, int *failed)
{
    struct bt_test *test = arg;
    static const struct fmt_tree_ref empty = {.leaf_kind = FMT_PAGE_LEAF_SLOTTED};
    uint64_t seed = 12345;
    for (uint32_t pass = 0; pass < 2; pass++) {
        const bool sum = pass == 1;
        const uint16_t tag = sum ? FMT_KS_STATDELTA : FMT_KS_NPROP;
        bt_tree delta, base;
        bt_tree_init(&delta, &empty, BT_TREE_ID_DELTA, 0);
        bt_tree_init(&base, &empty, 50 + pass, tag);
        states(&seed);
        CN_CHECK(fill(test, &delta, &base, tag, sum, &seed));
        CN_CHECK(delta.ref.height >= 2);
        for (uint32_t round = 0; round < ROUNDS; round++) {
            struct reader rdr = {.snapshot = bt_test_rand(&seed) % 1100, .stmt = (uint32_t)(bt_test_rand(&seed) % 4)};
            rdr.own = bt_test_rand(&seed) % TXNS;
            if (txn_state[rdr.own] != T_ACTIVE) rdr.own = UINT64_MAX;
            // Longer than any group, so a reader that restarts a group after a bump still progresses.
            rdr.bump_every = round % 3 == 0 ? 0 : VERSIONS_MAX + 2 + round % 11 * 13;
            uint32_t low = (uint32_t)(bt_test_rand(&seed) % KEYS), high = KEYS;
            if (round % 2 == 0) high = low + (uint32_t)(bt_test_rand(&seed) % (KEYS - low + 1));
            if (round % 4 == 1) low = 0;
            CN_CHECK(round_ok(test, &delta, &base, tag, sum, &rdr, low, high));
        }
        // A failed status read fails the read, and never ends it early.
        struct reader rdr = {.snapshot = 600, .own = UINT64_MAX, .fail_at = 40};
        CN_CHECK(round_ok(test, &delta, &base, tag, sum, &rdr, 0, KEYS));
    }
}

CN_TEST(u_store_merge_model)
{
    struct bt_test *test = &merge_test;
    CN_CHECK(bt_test_start(test, 1, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test->s.base, 1, merge_body, test));
    bt_test_stop(test);
}
