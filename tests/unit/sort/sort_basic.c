/* The sorter's results at every grant against the reference order: plain, unique, combine, limit, edges, long keys,
 * many runs, and cancellation. */
#include "sort_test.h"

enum : uint32_t { SORT_BASIC_RECS = 2000, SORT_BASIC_GRANTS = 5 };
static struct sort_rec basic_in[SORT_TEST_RECS_MAX], basic_want[SORT_TEST_RECS_MAX], basic_got[SORT_TEST_RECS_MAX];

/* A combining test payload: a u32 that the combine adds. */
// cppcheck-suppress constParameterCallback -- the combine callback's type takes acc_len as a non-const pointer.
// NOLINTNEXTLINE(readability-non-const-parameter): sort_combine_fn takes non-const acc and acc_len
static cn_status sort_test_sum(void *ctx, uint8_t *acc, uint32_t *acc_len, const uint8_t *next, uint32_t next_len)
{
    (void)ctx;
    if (*acc_len != 4 || next_len != 4) return CN_ERR_INTERNAL;
    uint32_t key_a = 0, key_b = 0;
    memcpy(&key_a, acc, 4);
    memcpy(&key_b, next, 4);
    key_a += key_b;
    memcpy(acc, &key_a, 4);
    return CN_OK;
}

/* Fills basic_in with n records of a shape; each record's seq is its index. */
static void sort_basic_fill(const struct sort_shape *shape, uint32_t n)
{
    uint64_t rng = shape->seed;
    for (uint32_t idx = 0; idx < n; idx++) sort_test_make(shape, &rng, idx, &basic_in[idx]);
}

/* Feeds, finishes, collects, and checks against basic_want with n_want records. */
static bool sort_basic_run(struct sorter *srt, uint32_t n, uint64_t *got_n)
{
    for (uint32_t idx = 0; idx < n; idx++)
        if (sort_test_feed(srt, &basic_in[idx]) != CN_OK) return false;
    if (sort_test_finish(srt) != CN_OK) return false;
    return sort_test_collect(srt, basic_got, SORT_TEST_RECS_MAX, got_n) == CN_OK;
}

static void sort_basic_order_body(void *arg, uint32_t, int *failed)
{
    struct sort_test *test = arg;
    static const uint32_t slabs[SORT_BASIC_GRANTS] = {4, 5, 6, 8, 12};
    static const struct sort_shape shapes[] = {
        {.prefix_len = 3, .alphabet = 3, .long_keys = false, .payload_max = 40, .seed = 1},
        {.prefix_len = 20, .alphabet = 2, .long_keys = true, .payload_max = 10, .seed = 2},
    };
    for (uint32_t sh = 0; sh < sizeof(shapes) / sizeof(shapes[0]); sh++) {
        for (uint32_t grp = 0; grp < SORT_BASIC_GRANTS; grp++) {
            sort_basic_fill(&shapes[sh], SORT_BASIC_RECS);
            memcpy(basic_want, basic_in, sizeof(struct sort_rec) * SORT_BASIC_RECS);
            qsort(basic_want, SORT_BASIC_RECS, sizeof(struct sort_rec), sort_test_model_qsort);
            uint32_t grant =
                shapes[sh].long_keys && slabs[grp] < SORT_SLABS_LONG_MIN ? SORT_SLABS_LONG_MIN : slabs[grp];
            struct sort_spec spec = sort_test_spec(grant, shapes[sh].prefix_len);
            spec.long_keys = shapes[sh].long_keys;
            struct sorter srt = {0};
            CN_CHECK(sort_open(&srt, &test->base.ctx, &spec) == CN_OK);
            uint64_t n = 0;
            CN_CHECK(sort_basic_run(&srt, SORT_BASIC_RECS, &n));
            sort_close(&srt);
            CN_CHECK(sort_test_matches(basic_got, n, basic_want, SORT_BASIC_RECS));
            CN_CHECK(tmp_test_balanced(&test->base, 0));
            CN_CHECK(tmp_test_slabs(&test->base) == 1);
        }
    }
}

CN_TEST(u_sort_order_stable)
{
    static struct sort_test test;
    CN_CHECK(sort_test_start(&test, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, sort_basic_order_body, &test));
    sort_test_stop(&test);
}

static void sort_basic_variant_body(void *arg, uint32_t, int *failed)
{
    struct sort_test *test = arg;
    static const struct sort_shape shape = {
        .prefix_len = 4, .alphabet = 2, .long_keys = false, .payload_max = 0, .seed = 3};
    uint32_t n = 1500;
    static const uint32_t slabs[] = {4, 6, 9};
    for (uint32_t grant = 0; grant < 3; grant++) {
        /* unique: the first of each key in (key, seq) order */
        sort_basic_fill(&shape, n);
        for (uint32_t idx = 0; idx < n; idx++) basic_in[idx].payload_len = 8;
        memcpy(basic_want, basic_in, sizeof(struct sort_rec) * n);
        qsort(basic_want, n, sizeof(struct sort_rec), sort_test_model_qsort);
        uint32_t kept = 0;
        for (uint32_t idx = 0; idx < n; idx++)
            if (idx == 0 || !sort_test_same_key(&basic_want[idx], &basic_want[idx - 1]))
                basic_want[kept++] = basic_want[idx];
        struct sort_spec spec = sort_test_spec(slabs[grant], 4);
        spec.unique = true;
        struct sorter srt = {0};
        CN_CHECK(sort_open(&srt, &test->base.ctx, &spec) == CN_OK);
        uint64_t got = 0;
        CN_CHECK(sort_basic_run(&srt, n, &got));
        sort_close(&srt);
        CN_CHECK(sort_test_matches(basic_got, got, basic_want, kept));
        CN_CHECK(tmp_test_balanced(&test->base, 0));

        /* combine: the u32 payloads of each key add up under the first seq */
        static const struct sort_shape sums = {
            .prefix_len = 4, .alphabet = 2, .long_keys = false, .payload_max = 0, .seed = 4};
        sort_basic_fill(&sums, n);
        for (uint32_t idx = 0; idx < n; idx++) {
            uint32_t val = idx * 2654435761u;
            basic_in[idx].payload_len = 4;
            memcpy(basic_in[idx].payload, &val, 4);
        }
        memcpy(basic_want, basic_in, sizeof(struct sort_rec) * n);
        qsort(basic_want, n, sizeof(struct sort_rec), sort_test_model_qsort);
        kept = 0;
        for (uint32_t idx = 0; idx < n;) {
            uint32_t sum = 0;
            uint32_t j = idx;
            for (; j < n && sort_test_same_key(&basic_want[j], &basic_want[idx]); j++) {
                uint32_t val = 0;
                memcpy(&val, basic_want[j].payload, 4);
                sum += val;
            }
            basic_want[kept] = basic_want[idx];
            memcpy(basic_want[kept].payload, &sum, 4);
            kept++;
            idx = j;
        }
        spec = sort_test_spec(slabs[grant], 4);
        spec.combine = sort_test_sum;
        CN_CHECK(sort_open(&srt, &test->base.ctx, &spec) == CN_OK);
        got = 0;
        CN_CHECK(sort_basic_run(&srt, n, &got));
        sort_close(&srt);
        CN_CHECK(sort_test_matches(basic_got, got, basic_want, kept));
        CN_CHECK(tmp_test_balanced(&test->base, 0));

        /* limit: the first K records after the sort */
        sort_basic_fill(&shape, n);
        memcpy(basic_want, basic_in, sizeof(struct sort_rec) * n);
        qsort(basic_want, n, sizeof(struct sort_rec), sort_test_model_qsort);
        spec = sort_test_spec(slabs[grant], 4);
        spec.limit = 37;
        CN_CHECK(sort_open(&srt, &test->base.ctx, &spec) == CN_OK);
        got = 0;
        CN_CHECK(sort_basic_run(&srt, n, &got));
        sort_close(&srt);
        CN_CHECK(sort_test_matches(basic_got, got, basic_want, 37));
        CN_CHECK(tmp_test_balanced(&test->base, 0));
    }
}

CN_TEST(u_sort_unique_combine_limit)
{
    static struct sort_test test;
    CN_CHECK(sort_test_start(&test, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, sort_basic_variant_body, &test));
    sort_test_stop(&test);
}

static void sort_basic_edges_body(void *arg, uint32_t, int *failed)
{
    struct sort_test *test = arg;
    struct sort_spec spec = sort_test_spec(4, 4);
    struct sorter srt = {0};
    /* empty input */
    CN_CHECK(sort_open(&srt, &test->base.ctx, &spec) == CN_OK);
    uint64_t got = 0;
    CN_CHECK(sort_test_finish(&srt) == CN_OK);
    CN_CHECK(sort_test_collect(&srt, basic_got, SORT_TEST_RECS_MAX, &got) == CN_OK && got == 0);
    sort_close(&srt);
    CN_CHECK(tmp_test_balanced(&test->base, 0));
    /* one record */
    static const struct sort_shape shape = {
        .prefix_len = 4, .alphabet = 2, .long_keys = false, .payload_max = 0, .seed = 5};
    sort_basic_fill(&shape, 1);
    CN_CHECK(sort_open(&srt, &test->base.ctx, &spec) == CN_OK);
    CN_CHECK(sort_basic_run(&srt, 1, &got) && got == 1);
    sort_close(&srt);
    CN_CHECK(tmp_test_balanced(&test->base, 0));
    /* limit 0 keeps nothing, runs included */
    sort_basic_fill(&shape, 900);
    spec.limit = 0;
    CN_CHECK(sort_open(&srt, &test->base.ctx, &spec) == CN_OK);
    CN_CHECK(sort_basic_run(&srt, 900, &got) && got == 0);
    sort_close(&srt);
    CN_CHECK(tmp_test_balanced(&test->base, 0));
}

CN_TEST(u_sort_edges)
{
    static struct sort_test test;
    CN_CHECK(sort_test_start(&test, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, sort_basic_edges_body, &test));
    sort_test_stop(&test);
}

static void sort_basic_long_body(void *arg, uint32_t, int *failed)
{
    struct sort_test *test = arg;
    /* 20-byte prefixes shared by many keys, with long keys that differ only in their reference */
    static const struct sort_shape shape = {
        .prefix_len = 16, .alphabet = 1, .long_keys = true, .payload_max = 4, .seed = 7};
    uint32_t n = 1200;
    sort_basic_fill(&shape, n);
    memcpy(basic_want, basic_in, sizeof(struct sort_rec) * n);
    qsort(basic_want, n, sizeof(struct sort_rec), sort_test_model_qsort);
    struct sort_spec spec = sort_test_spec(6, 16);
    spec.long_keys = true;
    struct sorter srt = {0};
    CN_CHECK(sort_open(&srt, &test->base.ctx, &spec) == CN_OK);
    uint64_t got = 0;
    CN_CHECK(sort_basic_run(&srt, n, &got));
    sort_close(&srt);
    CN_CHECK(sort_test_matches(basic_got, got, basic_want, n));
    CN_CHECK(tmp_test_balanced(&test->base, 0));
}

CN_TEST(u_sort_long_keys)
{
    static struct sort_test test;
    CN_CHECK(sort_test_start(&test, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, sort_basic_long_body, &test));
    sort_test_stop(&test);
}

/* Streams a deterministic input of 400,000 records (4-byte keys, seq payloads) through 4 slabs: about 120 runs, 7
 * passes. The output is checked for order, count, and the seq sum and xor of the input. */
static void sort_basic_many_body(void *arg, uint32_t, int *failed)
{
    struct sort_test *test = arg;
    enum : uint64_t { MANY_RECS = 400000 };
    struct sort_spec spec = sort_test_spec(4, 4);
    struct sorter srt = {0};
    CN_CHECK(sort_open(&srt, &test->base.ctx, &spec) == CN_OK);
    uint64_t rng = 10, sum_in = 0, xor_in = 0;
    struct sort_rec rec = {0};
    rec.payload_len = 8;
    for (uint64_t idx = 0; idx < MANY_RECS; idx++) {
        uint64_t val = sort_test_rand(&rng);
        uint32_t key = (uint32_t)val;
        memcpy(rec.key, &key, 4);
        rec.key_len = 4;
        rec.seq = idx;
        memcpy(rec.payload, &rec.seq, 8);
        sum_in += idx;
        xor_in ^= idx;
        CN_CHECK(sort_test_feed(&srt, &rec) == CN_OK);
    }
    {
        bool ready = false;
        cn_status status = CN_OK;
        while (!ready && status == CN_OK) status = sort_finish_step(&srt, &ready);
        CN_CHECK(status == CN_OK);
    }
    uint64_t count = 0, sum_out = 0, xor_out = 0;
    uint8_t prev[4] = {0};
    bool first = true;
    for (;;) {
        cn_slice key = {nullptr, 0}, payload = {nullptr, 0};
        cn_status status = sort_next(&srt, &key, &payload);
        if (status == CN_EOF) break;
        CN_CHECK(status == CN_OK && key.len == 4 && payload.len == 8);
        CN_CHECK(first || memcmp(prev, key.ptr, 4) <= 0);
        memcpy(prev, key.ptr, 4);
        first = false;
        uint64_t seq = 0;
        memcpy(&seq, payload.ptr, 8);
        sum_out += seq;
        xor_out ^= seq;
        count++;
    }
    sort_close(&srt);
    CN_CHECK(count == MANY_RECS && sum_out == sum_in && xor_out == xor_in);
    CN_CHECK(tmp_test_balanced(&test->base, 0));
}

CN_TEST(u_sort_many_runs)
{
    static struct sort_test test;
    CN_CHECK(sort_test_start(&test, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, sort_basic_many_body, &test));
    sort_test_stop(&test);
}

static void sort_basic_cancel_body(void *arg, uint32_t, int *failed)
{
    struct sort_test *test = arg;
    static const struct sort_shape shape = {
        .prefix_len = 4, .alphabet = 3, .long_keys = false, .payload_max = 60, .seed = 9};
    uint32_t n = 2000;
    sort_basic_fill(&shape, n);
    struct sort_spec spec = sort_test_spec(4, 4);
    struct sorter srt = {0};
    CN_CHECK(sort_open(&srt, &test->base.ctx, &spec) == CN_OK);
    /* Cancel before the first add: the add refuses and the error is sticky. */
    atomic_store(&test->cancel, 1);
    bool stored = false;
    CN_CHECK(sort_add(&srt, basic_in[0].key, basic_in[0].key_len, basic_in[0].seq, basic_in[0].payload,
                      basic_in[0].payload_len, &stored) == CN_ERR_CANCELLED);
    CN_CHECK(sort_finish_step(&srt, &stored) == CN_ERR_CANCELLED);
    sort_close(&srt);
    atomic_store(&test->cancel, 0);
    CN_CHECK(tmp_test_balanced(&test->base, 0));
    /* Cancel inside a merge: the feed completes, then the flag set after the first finish turn stops the merge. */
    CN_CHECK(sort_open(&srt, &test->base.ctx, &spec) == CN_OK);
    for (uint32_t idx = 0; idx < n; idx++) CN_CHECK(sort_test_feed(&srt, &basic_in[idx]) == CN_OK);
    bool ready = false;
    CN_CHECK(sort_finish_step(&srt, &ready) == CN_OK);
    atomic_store(&test->cancel, 1);
    cn_status status = CN_OK;
    for (uint32_t kx = 0; kx < 100000 && !ready && status == CN_OK; kx++) status = sort_finish_step(&srt, &ready);
    CN_CHECK(status == CN_ERR_CANCELLED);
    sort_close(&srt);
    atomic_store(&test->cancel, 0);
    CN_CHECK(tmp_test_balanced(&test->base, 0));
}

CN_TEST(u_sort_cancel)
{
    static struct sort_test test;
    CN_CHECK(sort_test_start(&test, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, sort_basic_cancel_body, &test));
    sort_test_stop(&test);
}
