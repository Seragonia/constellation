/* Parks at random or at every call, plain and combining: the output keeps the reference order, a parked sorter holds
 * only the slab of the space, and a parked sorter closes without an unpark. */
#include "sort_test.h"

enum : uint32_t { PARK_RECS = 1500, PARK_ROUNDS = 2, DRAINED_ROUNDS = 16, DRAINED_RECS = PARK_RECS * DRAINED_ROUNDS };
static struct sort_rec park_in[PARK_RECS], park_want[PARK_RECS], park_got[PARK_RECS];

/* Parks, checks that only the slab of the space is held, and unparks at the same grant. */
static bool park_cycle(struct sort_test *test, struct sorter *srt, uint32_t slabs)
{
    cn_status park = sort_park(srt);
    if (park != CN_OK) return false;
    if (tmp_test_slabs(&test->base) != 1) return false;
    cn_status status = sort_unpark(srt, slabs);
    return status == CN_OK;
}

static void park_body(void *arg, uint32_t, int *failed)
{
    struct sort_test *test = arg;
    static const struct sort_shape shape = {
        .prefix_len = 6, .alphabet = 3, .long_keys = true, .payload_max = 24, .seed = 12};
    static const uint32_t grants[] = {6, 8};
    for (uint32_t variant = 0; variant < 3; variant++) {
        uint32_t slabs = grants[variant % 2];
        uint64_t rng = shape.seed + variant;
        uint64_t rnd = shape.seed;
        for (uint64_t idx = 0; idx < PARK_RECS; idx++) sort_test_make(&shape, &rnd, idx, &park_in[idx]);
        memcpy(park_want, park_in, sizeof(struct sort_rec) * PARK_RECS);
        qsort(park_want, PARK_RECS, sizeof(struct sort_rec), sort_test_model_qsort);
        struct sort_spec spec = sort_test_spec(slabs, 6);
        spec.long_keys = shape.long_keys;
        struct sorter srt = {0};
        CN_CHECK(sort_open(&srt, &test->base.ctx, &spec) == CN_OK);
        /* Feed, parking now and then. A variant with no park at all is the control. */
        for (uint32_t idx = 0; idx < PARK_RECS; idx++) {
            CN_CHECK(sort_test_feed(&srt, &park_in[idx]) == CN_OK);
            if (variant != 0 && !shape.long_keys && sort_test_rand(&rng) % 97 == 0)
                CN_CHECK(park_cycle(test, &srt, slabs));
        }
        bool ready = false;
        while (!ready) {
            CN_CHECK(sort_finish_step(&srt, &ready) == CN_OK);
            if (variant != 0 && !ready && sort_test_rand(&rng) % 5 == 0) CN_CHECK(park_cycle(test, &srt, slabs));
        }
        if (variant == 2) {
            /* A parked output closes without an unpark, and its runs are freed from the image. */
            CN_CHECK(sort_park(&srt) == CN_OK);
            CN_CHECK(tmp_test_slabs(&test->base) == 1);
            sort_close(&srt);
            CN_CHECK(tmp_test_balanced(&test->base, 0));
            continue;
        }
        uint64_t n = 0;
        for (;;) {
            cn_slice key = {nullptr, 0}, payload = {nullptr, 0};
            if (variant != 0 && sort_test_rand(&rng) % 61 == 0) CN_CHECK(park_cycle(test, &srt, slabs));
            cn_status status = sort_next(&srt, &key, &payload);
            if (status == CN_EOF) break;
            CN_CHECK(status == CN_OK && n < PARK_RECS);
            park_got[n].key_len = (uint32_t)key.len;
            memcpy(park_got[n].key, key.ptr, key.len);
            park_got[n].payload_len = (uint32_t)payload.len;
            memcpy(park_got[n].payload, payload.ptr, payload.len);
            n++;
        }
        sort_close(&srt);
        CN_CHECK(sort_test_matches(park_got, n, park_want, PARK_RECS));
        CN_CHECK(tmp_test_balanced(&test->base, 0));
    }
}

CN_TEST(u_sort_park_resume)
{
    static struct sort_test test;
    CN_CHECK(sort_test_start(&test, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, park_body, &test));
    sort_test_stop(&test);
}

/* Adds u64 payloads of equal keys. */
// NOLINTNEXTLINE(readability-non-const-parameter): sort_combine_fn takes non-const acc and acc_len
static cn_status park_sum(void *ctx, uint8_t *acc, uint32_t *acc_len, const uint8_t *next, uint32_t next_len)
{
    (void)ctx;
    if (*acc_len != 8 || next_len != 8) return CN_ERR_INTERNAL;
    uint64_t sum = 0, add = 0;
    memcpy(&sum, acc, 8);
    memcpy(&add, next, 8);
    sum += add;
    memcpy(acc, &sum, 8);
    return CN_OK;
}

static void park_combine_body(void *arg, uint32_t, int *failed)
{
    struct sort_test *test = arg;
    static const struct sort_shape shape = {.prefix_len = 3, .alphabet = 3, .payload_max = 0, .seed = 31};
    uint64_t rnd = shape.seed;
    for (uint64_t idx = 0; idx < PARK_RECS; idx++) {
        sort_test_make(&shape, &rnd, idx, &park_in[idx]);
        uint64_t val = idx + 1;
        memcpy(park_in[idx].payload, &val, 8);
    }
    memcpy(park_want, park_in, sizeof(struct sort_rec) * PARK_RECS);
    qsort(park_want, PARK_RECS, sizeof(struct sort_rec), sort_test_model_qsort);
    uint64_t kept = 0;
    for (uint32_t idx = 0; idx < PARK_RECS;) {
        uint64_t sum = 0;
        uint32_t end = idx;
        for (; end < PARK_RECS && sort_test_same_key(&park_want[end], &park_want[idx]); end++) {
            uint64_t val = 0;
            memcpy(&val, park_want[end].payload, 8);
            sum += val;
        }
        park_want[kept] = park_want[idx];
        sum *= PARK_ROUNDS;
        memcpy(park_want[kept].payload, &sum, 8);
        kept++;
        idx = end;
    }
    struct sort_spec spec = sort_test_spec(SORT_SLABS_MIN, 3);
    spec.combine = park_sum;
    struct sorter srt = {0};
    CN_CHECK(sort_open(&srt, &test->base.ctx, &spec) == CN_OK);
    // A park after every add, spill turn, finish turn and output record. Each park in the feed writes a run.
    for (uint64_t round = 0; round < PARK_ROUNDS; round++) {
        for (uint32_t idx = 0; idx < PARK_RECS; idx++) {
            const struct sort_rec *rec = &park_in[idx];
            uint64_t seq = rec->seq ^ round << 60;
            bool stored = false;
            CN_CHECK(sort_add(&srt, rec->key, rec->key_len, seq, rec->payload, rec->payload_len, &stored) == CN_OK);
            while (!stored) {
                bool done = false;
                while (!done) {
                    CN_CHECK(sort_spill_step(&srt, &done) == CN_OK);
                    CN_CHECK(park_cycle(test, &srt, SORT_SLABS_MIN));
                }
                CN_CHECK(sort_add(&srt, rec->key, rec->key_len, seq, rec->payload, rec->payload_len, &stored) == CN_OK);
            }
            CN_CHECK(park_cycle(test, &srt, SORT_SLABS_MIN));
        }
    }
    bool ready = false;
    while (!ready) {
        CN_CHECK(sort_finish_step(&srt, &ready) == CN_OK);
        CN_CHECK(park_cycle(test, &srt, SORT_SLABS_MIN));
    }
    uint64_t n = 0;
    for (;;) {
        cn_slice key = {nullptr, 0}, payload = {nullptr, 0};
        cn_status status = sort_next(&srt, &key, &payload);
        if (status == CN_EOF) break;
        CN_CHECK(status == CN_OK && n < PARK_RECS);
        park_got[n].key_len = (uint32_t)key.len;
        memcpy(park_got[n].key, key.ptr, key.len);
        park_got[n].payload_len = (uint32_t)payload.len;
        memcpy(park_got[n].payload, payload.ptr, payload.len);
        n++;
        CN_CHECK(park_cycle(test, &srt, SORT_SLABS_MIN));
    }
    sort_close(&srt);
    CN_CHECK(sort_test_matches(park_got, n, park_want, kept));
    CN_CHECK(tmp_test_balanced(&test->base, 0));
}

CN_TEST(u_sort_park_combine)
{
    static struct sort_test test;
    CN_CHECK(sort_test_start(&test, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, park_combine_body, &test));
    sort_test_stop(&test);
}

/* A sorter parked after its output ended, with every input read or, under a limit, some left unread, closes with no
 * extent used, whether or not it is unparked in between. */
static void park_drained_body(void *arg, uint32_t, int *failed)
{
    struct sort_test *test = arg;
    for (uint32_t variant = 0; variant < 4; variant++) {
        const struct sort_shape shape = {
            .prefix_len = 6, .alphabet = 3, .long_keys = (variant & 1) != 0, .payload_max = 24, .seed = 40 + variant};
        uint64_t rnd = shape.seed;
        for (uint64_t idx = 0; idx < PARK_RECS; idx++) sort_test_make(&shape, &rnd, idx, &park_in[idx]);
        struct sort_spec spec = sort_test_spec(SORT_SLABS_LONG_MIN, 6);
        spec.long_keys = shape.long_keys;
        spec.limit = variant < 2 ? UINT64_MAX : DRAINED_RECS / 3;
        struct sorter srt = {0};
        CN_CHECK(sort_open(&srt, &test->base.ctx, &spec) == CN_OK);
        // Enough rounds of the records that the output is a merge of runs on disk.
        for (uint64_t round = 0; round < DRAINED_ROUNDS; round++) {
            for (uint32_t idx = 0; idx < PARK_RECS; idx++) {
                struct sort_rec rec = park_in[idx];
                rec.seq ^= round << 60;
                CN_CHECK(sort_test_feed(&srt, &rec) == CN_OK);
            }
        }
        bool ready = false;
        while (!ready) {
            CN_CHECK(sort_finish_step(&srt, &ready) == CN_OK);
            // The first step leaves the last area half written behind the runs.
            if (!ready && variant == 1) CN_CHECK(park_cycle(test, &srt, SORT_SLABS_LONG_MIN));
        }
        uint64_t n = 0;
        cn_slice key = {nullptr, 0}, payload = {nullptr, 0};
        while (sort_next(&srt, &key, &payload) == CN_OK) n++;
        CN_CHECK(n == (variant < 2 ? DRAINED_RECS : DRAINED_RECS / 3));
        CN_CHECK(sort_park(&srt) == CN_OK && tmp_test_slabs(&test->base) == 1);
        if (variant % 2 == 0) {
            CN_CHECK(sort_unpark(&srt, SORT_SLABS_LONG_MIN) == CN_OK);
            CN_CHECK(sort_next(&srt, &key, &payload) == CN_EOF);
            CN_CHECK(sort_park(&srt) == CN_OK);
        }
        sort_close(&srt);
        CN_CHECK(tmp_test_balanced(&test->base, 0));
    }
}

CN_TEST(u_sort_park_drained)
{
    static struct sort_test test;
    CN_CHECK(sort_test_start(&test, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, park_drained_body, &test));
    sort_test_stop(&test);
}
