/* Park and unpark at random points of feed, finish and output: the output equals the reference order, a parked sorter
 * holds only the space's slab, and a parked sorter closes without an unpark. */
#include "sort_test.h"

enum : uint32_t { PARK_RECS = 1500 };
static struct sort_rec park_in[PARK_RECS], park_want[PARK_RECS], park_got[PARK_RECS];

/* Parks, checks that only the space's slab is held, and unparks at the same grant. */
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
        /* Feed, parking now and then; a variant with no park at all is the control. */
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
            /* A parked output closes without an unpark: its runs are freed from the image. */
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
