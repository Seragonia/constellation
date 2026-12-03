#include "cn_test.h"
#include "exec_test.h"

static struct exec_test fixture;

enum : uint32_t { HG_KEYS = 9000, HG_KEY_BYTES = 40, HG_NK_KEYS = 40, HG_NK_LEN = 30000 };
static const uint64_t HG_SEED = 0x2545F4914F6CDD1Dull;
static const uint64_t HG_SEED2 = 0x94D049BB133111EBull;

struct hg_out {
    uint64_t key;
    uint64_t count;
    uint64_t sum;
    uint64_t hash;
    uint64_t seq;
};

static struct hg_out out_a[HG_KEYS];
static struct hg_out out_b[HG_KEYS];
static struct hg_out out_c[HG_KEYS];
static struct hg_out out_d[HG_KEYS];
static bool m_hit[HG_KEYS];
static uint64_t m_count[HG_KEYS];
static uint64_t m_sum[HG_KEYS];
static uint64_t m_seq[HG_KEYS];
static uint64_t m_distinct;
static uint8_t nk_key[HG_NK_KEYS][HG_NK_LEN];

static uint64_t xs_next(uint64_t *state)
{
    uint64_t x = *state;
    x ^= x << 13;
    x ^= x >> 7;
    x ^= x << 17;
    *state = x;
    return x;
}

/* Key k: 1 to 40 bytes. Keys of one length differ in their first byte, which is injective in k / 40 below 256. */
static uint32_t key_bytes(uint32_t k, uint8_t *buf)
{
    uint32_t j = k / 40;
    uint32_t len = 1 + k % 40;
    for (uint32_t i = 0; i < len; i++) buf[i] = (uint8_t)(j * 13 + i * 29 + 7);
    return len;
}

static uint32_t key_number(const uint8_t *buf, uint32_t len)
{
    uint32_t j = (uint8_t)((uint8_t)(buf[0] - 7) * 197u); /* 13 * 197 is 1 mod 256 */
    return j * 40 + (len - 1);
}

static cn_status hg_merge(void *ctx, struct exec_hg_rec *acc, const struct exec_hg_rec *next)
{
    (void)ctx;
    uint64_t *a = (uint64_t *)(void *)exec_hg_body(acc);
    const uint64_t *b = (const uint64_t *)(const void *)exec_hg_body((struct exec_hg_rec *)(void *)next);
    a[0] += b[0];
    a[1] += b[1];
    return CN_OK;
}

static cn_status hg_merge_count(void *ctx, struct exec_hg_rec *acc, const struct exec_hg_rec *next)
{
    (void)ctx;
    uint64_t *a = (uint64_t *)(void *)exec_hg_body(acc);
    const uint64_t *b = (const uint64_t *)(const void *)exec_hg_body((struct exec_hg_rec *)(void *)next);
    a[0] += b[0];
    return CN_OK;
}

/* The key of a record kept without it: its body holds the count, then the key. */
static cn_status hg_rekey_body(void *ctx, const struct exec_hg_rec *rec, uint8_t *buf, uint32_t *len)
{
    (void)ctx;
    memcpy(buf, (const uint8_t *)rec + EXEC_HG_REC_BYTES + 8, HG_NK_LEN);
    *len = HG_NK_LEN;
    return CN_OK;
}

/* The plain model of the ops: the keys hit, their totals and the arrival number of each key's first op. */
static void model_build(uint32_t keys, uint32_t ops, uint64_t seed)
{
    uint64_t st = seed;
    memset(m_hit, 0, sizeof m_hit);
    memset(m_count, 0, sizeof m_count);
    memset(m_sum, 0, sizeof m_sum);
    memset(m_seq, 0, sizeof m_seq);
    m_distinct = 0;
    for (uint32_t op = 0; op < ops; op++) {
        uint32_t k = (uint32_t)(xs_next(&st) % keys);
        uint64_t v = xs_next(&st) % 1000;
        if (!m_hit[k]) {
            m_hit[k] = true;
            m_seq[k] = m_distinct++;
        }
        m_count[k]++;
        m_sum[k] += v;
    }
}

static cn_status model_feed(struct exec_hg *hg, uint32_t keys, uint32_t ops, uint64_t seed)
{
    uint64_t st = seed;
    uint8_t buf[HG_KEY_BYTES];
    for (uint32_t op = 0; op < ops; op++) {
        uint32_t k = (uint32_t)(xs_next(&st) % keys);
        uint64_t v = xs_next(&st) % 1000;
        uint32_t len = key_bytes(k, buf);
        uint64_t hash = exec_hg_hash(buf, len);
        struct exec_hg_rec *rec = nullptr;
        CN_TRY(exec_hg_find(hg, hash, buf, len, &rec));
        if (rec == nullptr) CN_TRY(exec_hg_insert(hg, hash, buf, len, true, 16, &rec));
        uint64_t *body = (uint64_t *)(void *)exec_hg_body(rec);
        body[0]++;
        body[1] += v;
    }
    return CN_OK;
}

static void model_copy(struct exec_hg_rec *rec, struct hg_out *dst)
{
    const uint64_t *body = (const uint64_t *)(const void *)exec_hg_body(rec);
    dst->key = key_number(exec_hg_key(rec), rec->key_len);
    dst->count = body[0];
    dst->sum = body[1];
    dst->hash = rec->hash;
    dst->seq = rec->seq;
}

/* Every record in order; after park_at records (when not 0) the table is parked. */
static cn_status model_collect(struct exec_hg *hg, uint64_t park_at, struct hg_out *out, uint64_t *n)
{
    struct exec_hg_rec *rec = nullptr;
    *n = 0;
    cn_status status = exec_hg_next(hg, &rec);
    while (status == CN_OK) {
        if (*n == HG_KEYS) return CN_ERR_INTERNAL;
        model_copy(rec, &out[*n]);
        (*n)++;
        if (*n == park_at) {
            CN_TRY(exec_hg_park(hg));
            CN_TRY(exec_hg_park(hg));
        }
        status = exec_hg_next(hg, &rec);
    }
    return status == CN_EOF ? CN_OK : status;
}

static cn_status model_pass(uint32_t min_slabs, uint32_t keys, uint32_t ops, uint64_t seed, uint64_t park_at,
                            struct hg_out *out, uint64_t *n, uint64_t *spills)
{
    struct exec_hg *hg = nullptr;
    struct exec_hg_spec spec = {.min_slabs = min_slabs, .merge = hg_merge};
    cn_status status = exec_hg_open(&hg, &fixture.ctx.run, &spec);
    if (status == CN_OK) status = model_feed(hg, keys, ops, seed);
    if (status == CN_OK) status = exec_hg_finish(hg);
    if (status == CN_OK) status = model_collect(hg, park_at, out, n);
    if (status == CN_OK) *spills = exec_hg_spills(hg);
    exec_hg_close(hg);
    return status;
}

/* The records against the model: the keys hit, their count and sum, and seq when check_seq, in (hash, seq) order. */
static bool model_check(const struct hg_out *out, uint64_t n, bool check_seq)
{
    if (n != m_distinct) return false;
    for (uint64_t i = 0; i < n; i++) {
        uint64_t k = out[i].key;
        if (k >= HG_KEYS || !m_hit[k]) return false;
        if (out[i].count != m_count[k] || out[i].sum != m_sum[k]) return false;
        if (check_seq && out[i].seq != m_seq[k]) return false;
        uint8_t buf[HG_KEY_BYTES];
        uint32_t len = key_bytes((uint32_t)k, buf);
        if (out[i].hash != (exec_hg_hash(buf, len) & exec_hg_test_mask)) return false;
        if (i > 0 &&
            !(out[i - 1].hash < out[i].hash || (out[i - 1].hash == out[i].hash && out[i - 1].seq < out[i].seq)))
            return false;
    }
    return true;
}

static void model_body(void *, uint32_t, int *failed)
{
    uint64_t n_a = 0, n_b = 0, spills_a = 0, spills_b = 0;
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    model_build(HG_KEYS, 60000, HG_SEED);
    exec_hg_test_fixed = true;
    CN_CHECK(model_pass(EXEC_HG_MIN_SLABS, HG_KEYS, 60000, HG_SEED, 0, out_a, &n_a, &spills_a) == CN_OK);
    exec_hg_test_fixed = false;
    CN_CHECK(model_pass(4096, HG_KEYS, 60000, HG_SEED, 0, out_b, &n_b, &spills_b) == CN_OK);
    CN_CHECK(spills_a > 0 && spills_b == 0);
    // A key met again after a spill takes a new arrival number, so only the unspilled run's are the model's.
    CN_CHECK(model_check(out_a, n_a, false));
    CN_CHECK(model_check(out_b, n_b, true));
    bool same = n_a == n_b;
    for (uint64_t i = 0; i < n_a && same; i++)
        same = out_a[i].key == out_b[i].key && out_a[i].count == out_b[i].count && out_a[i].sum == out_b[i].sum &&
               out_a[i].hash == out_b[i].hash;
    CN_CHECK(same);
    CN_CHECK(exec_test_close(&fixture));
}

CN_TEST(u_exec_hg_model)
{
    CN_CHECK(exec_test_start(&fixture, 0) == CN_OK);
    bool ok = exec_test_run(&fixture, model_body);
    exec_test_stop(&fixture);
    exec_hg_test_fixed = false;
    exec_hg_test_mask = UINT64_MAX;
    CN_CHECK(ok);
}

static void same_hash_body(void *, uint32_t, int *failed)
{
    uint64_t n_a = 0, n_b = 0, spills = 0;
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    model_build(3000, 20000, HG_SEED2);
    exec_hg_test_fixed = true;
    exec_hg_test_mask = 0;
    CN_CHECK(model_pass(EXEC_HG_MIN_SLABS, 3000, 20000, HG_SEED2, 0, out_a, &n_a, &spills) == CN_OK);
    CN_CHECK(model_check(out_a, n_a, false));
    exec_hg_test_mask = 0xF000000000000000ull;
    CN_CHECK(model_pass(EXEC_HG_MIN_SLABS, 3000, 20000, HG_SEED2, 0, out_b, &n_b, &spills) == CN_OK);
    CN_CHECK(model_check(out_b, n_b, false));
    CN_CHECK(exec_test_close(&fixture));
}

CN_TEST(u_exec_hg_same_hash)
{
    CN_CHECK(exec_test_start(&fixture, 0) == CN_OK);
    bool ok = exec_test_run(&fixture, same_hash_body);
    exec_test_stop(&fixture);
    exec_hg_test_fixed = false;
    exec_hg_test_mask = UINT64_MAX;
    CN_CHECK(ok);
}

static uint32_t nk_index(const uint8_t *key)
{
    for (uint32_t k = 0; k < HG_NK_KEYS; k++)
        if (memcmp(key, nk_key[k], HG_NK_LEN) == 0) return k;
    return HG_NK_KEYS;
}

static void no_key_body(void *, uint32_t, int *failed)
{
    struct exec_hg *hg = nullptr;
    struct exec_hg_spec spec = {.min_slabs = EXEC_HG_MIN_SLABS + 1, .merge = hg_merge_count, .rekey = hg_rekey_body};
    struct exec_hg_rec *rec = nullptr;
    uint64_t seen = 0;
    uint64_t n = 0;
    bool big_refused = false;
    cn_status status = CN_OK;
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    for (uint32_t k = 0; k < HG_NK_KEYS; k++)
        for (uint32_t i = 0; i < HG_NK_LEN; i++) nk_key[k][i] = (uint8_t)(k * 31 + i * 7);
    exec_hg_test_fixed = true;
    status = exec_hg_open(&hg, &fixture.ctx.run, &spec);
    for (uint32_t round = 0; status == CN_OK && round < 3; round++) {
        for (uint32_t k = 0; status == CN_OK && k < HG_NK_KEYS; k++) {
            uint64_t hash = exec_hg_hash(nk_key[k], HG_NK_LEN);
            status = exec_hg_find(hg, hash, nk_key[k], HG_NK_LEN, &rec);
            if (status == CN_OK && rec == nullptr) {
                status = exec_hg_insert(hg, hash, nk_key[k], HG_NK_LEN, false, 8 + HG_NK_LEN, &rec);
                if (status == CN_OK) memcpy(exec_hg_body(rec) + 8, nk_key[k], HG_NK_LEN);
            }
            if (status == CN_OK) ((uint64_t *)(void *)exec_hg_body(rec))[0]++;
        }
    }
    if (status == CN_OK)
        big_refused = exec_hg_insert(hg, 1, nk_key[0], HG_NK_LEN, true, 40000, &rec) == CN_ERR_INTERNAL;
    if (status == CN_OK) status = exec_hg_finish(hg);
    uint64_t prev_hash = 0;
    uint64_t prev_seq = 0;
    bool ordered = true;
    bool counts_ok = true;
    bool keys_ok = true;
    while (status == CN_OK) {
        status = exec_hg_next(hg, &rec);
        if (status != CN_OK || rec == nullptr) break;
        uint32_t k = nk_index(exec_hg_body(rec) + 8);
        if (k == HG_NK_KEYS || (seen >> k) & 1)
            keys_ok = false;
        else
            seen |= 1ull << k;
        if (((const uint64_t *)(const void *)exec_hg_body(rec))[0] != 3) counts_ok = false;
        if (n > 0 && !(prev_hash < rec->hash || (prev_hash == rec->hash && prev_seq < rec->seq))) ordered = false;
        prev_hash = rec->hash;
        prev_seq = rec->seq;
        n++;
    }
    if (status == CN_EOF) status = CN_OK;
    exec_hg_close(hg);
    exec_hg_test_fixed = false;
    CN_CHECK(status == CN_OK);
    CN_CHECK(big_refused);
    CN_CHECK(n == HG_NK_KEYS && keys_ok && counts_ok && ordered);
    CN_CHECK(exec_test_close(&fixture));
}

CN_TEST(u_exec_hg_no_key)
{
    CN_CHECK(exec_test_start(&fixture, 0) == CN_OK);
    bool ok = exec_test_run(&fixture, no_key_body);
    exec_test_stop(&fixture);
    exec_hg_test_fixed = false;
    CN_CHECK(ok);
}

static void park_body(void *, uint32_t, int *failed)
{
    uint64_t n_a = 0, n_b = 0, n_c = 0, n_d = 0, spills = 0;
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    model_build(HG_KEYS, 60000, HG_SEED);
    CN_CHECK(model_pass(4096, HG_KEYS, 60000, HG_SEED, 0, out_a, &n_a, &spills) == CN_OK);
    CN_CHECK(model_pass(4096, HG_KEYS, 60000, HG_SEED, 1000, out_b, &n_b, &spills) == CN_OK);
    CN_CHECK(n_a == n_b && memcmp(out_a, out_b, n_a * sizeof out_a[0]) == 0);
    exec_hg_test_fixed = true;
    CN_CHECK(model_pass(EXEC_HG_MIN_SLABS, HG_KEYS, 60000, HG_SEED, 0, out_c, &n_c, &spills) == CN_OK);
    CN_CHECK(model_pass(EXEC_HG_MIN_SLABS, HG_KEYS, 60000, HG_SEED, 1000, out_d, &n_d, &spills) == CN_OK);
    CN_CHECK(n_c == n_d && memcmp(out_c, out_d, n_c * sizeof out_c[0]) == 0);
    CN_CHECK(exec_test_close(&fixture));
}

CN_TEST(u_exec_hg_park)
{
    CN_CHECK(exec_test_start(&fixture, 0) == CN_OK);
    bool ok = exec_test_run(&fixture, park_body);
    exec_test_stop(&fixture);
    exec_hg_test_fixed = false;
    CN_CHECK(ok);
}

static void close_early_body(void *, uint32_t, int *failed)
{
    struct exec_hg *hg = nullptr;
    struct exec_hg_spec spec = {.min_slabs = EXEC_HG_MIN_SLABS, .merge = hg_merge};
    struct exec_hg_rec *rec = nullptr;
    uint64_t spilled = 0;
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    exec_hg_test_fixed = true;
    cn_status status = exec_hg_open(&hg, &fixture.ctx.run, &spec);
    if (status == CN_OK) status = model_feed(hg, HG_KEYS, 3000, HG_SEED);
    if (hg != nullptr) spilled = exec_hg_spills(hg);
    exec_hg_close(hg);
    CN_CHECK(status == CN_OK && spilled > 0);
    hg = nullptr;
    status = exec_hg_open(&hg, &fixture.ctx.run, &spec);
    if (status == CN_OK) status = model_feed(hg, HG_KEYS, 500, HG_SEED);
    if (status == CN_OK) status = exec_hg_finish(hg);
    for (uint32_t i = 0; status == CN_OK && i < 10; i++) status = exec_hg_next(hg, &rec);
    exec_hg_close(hg);
    exec_hg_test_fixed = false;
    CN_CHECK(status == CN_OK);
    CN_CHECK(exec_test_close(&fixture));
}

CN_TEST(u_exec_hg_close_early)
{
    CN_CHECK(exec_test_start(&fixture, 0) == CN_OK);
    bool ok = exec_test_run(&fixture, close_early_body);
    exec_test_stop(&fixture);
    exec_hg_test_fixed = false;
    CN_CHECK(ok);
}
