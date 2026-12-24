/* Record bounds (traps in a child process), the largest legal records, and spill turns with a cancel between them. */
#include "sort_internal.h"
#include "sort_test.h"

#include <string.h>

/* One add that the bounds refuse. It must trap, so the child never returns. */
static void sort_limits_add(struct sort_test *test, uint32_t key_len, uint32_t payload_len)
{
    static uint8_t key[SORT_PREFIX_MAX + SORT_REF_BYTES], payload[SORT_RECORD_MAX];
    memset(key, 1, sizeof(key));
    memset(payload, 2, sizeof(payload));
    struct sort_spec spec = sort_test_spec(4, 4);
    struct sorter srt = {0};
    (void)sort_open(&srt, &test->base.ctx, &spec);
    bool stored = false;
    (void)sort_add(&srt, key, key_len, 0, payload, payload_len, &stored);
    sort_close(&srt);
}

// NOLINTNEXTLINE(readability-non-const-parameter): sort_combine_fn takes non-const acc and acc_len
static cn_status limits_combine(void *ctx, uint8_t *acc, uint32_t *acc_len, const uint8_t *next, uint32_t next_len)
{
    (void)ctx;
    (void)acc;
    (void)acc_len;
    (void)next;
    (void)next_len;
    return CN_OK;
}

static void sort_limits_body(void *arg, uint32_t, int *failed)
{
    struct sort_test *test = arg;
    const char *mode = buf_test_mode();
    if (strcmp(mode, "") != 0) {
        /* The child: one refused record, which traps. */
        if (strcmp(mode, "key_over") == 0) sort_limits_add(test, 5, 0);
        if (strcmp(mode, "rec_over") == 0) sort_limits_add(test, 4, 65535);
        if (strcmp(mode, "combine_over") == 0) {
            struct sort_spec spec = sort_test_spec(4, 4);
            spec.combine = limits_combine;
            struct sorter srt = {0};
            CN_CHECK(sort_open(&srt, &test->base.ctx, &spec) == CN_OK);
            static uint8_t payload[SORT_COMBINE_MAX + 1];
            uint8_t key[4] = {0};
            bool stored = false;
            (void)sort_add(&srt, key, 4, 0, payload, SORT_COMBINE_MAX + 1, &stored);
            sort_close(&srt);
        }
        return;
    }
    /* The largest legal record sorts: a 5-byte header, a 4-byte key and a 65,527-byte payload are SORT_RECORD_MAX. */
    static uint8_t big[SORT_RECORD_MAX];
    memset(big, 7, sizeof(big));
    struct sort_spec spec = sort_test_spec(4, 4);
    struct sorter srt = {0};
    CN_CHECK(sort_open(&srt, &test->base.ctx, &spec) == CN_OK);
    uint8_t key[4] = {3, 0, 0, 0};
    bool stored = false;
    CN_CHECK(sort_add(&srt, key, 4, 0, big, 65527, &stored) == CN_OK && stored);
    CN_CHECK(sort_test_finish(&srt) == CN_OK);
    cn_slice key_x = {nullptr, 0}, pos = {nullptr, 0};
    CN_CHECK(sort_next(&srt, &key_x, &pos) == CN_OK && pos.len == 65527 && key_x.len == 4);
    CN_CHECK(sort_next(&srt, &key_x, &pos) == CN_EOF);
    sort_close(&srt);
    CN_CHECK(tmp_test_balanced(&test->base, 0));
}

CN_TEST(u_sort_record_bounds)
{
    static struct sort_test test;
    if (strcmp(buf_test_mode(), "") == 0) {
        CN_CHECK(buf_test_child("u_sort_record_bounds", "key_over") != 0);
        CN_CHECK(buf_test_child("u_sort_record_bounds", "rec_over") != 0);
        CN_CHECK(buf_test_child("u_sort_record_bounds", "combine_over") != 0);
    }
    CN_CHECK(sort_test_start(&test, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, sort_limits_body, &test));
    sort_test_stop(&test);
}

/* Fills the area of the sorter until it refuses, and returns how many records it took. */
static uint32_t sort_turns_fill(struct sorter *srt, const struct sort_shape *shape, uint64_t *rng)
{
    static struct sort_rec rec;
    uint32_t idx = 0;
    for (;; idx++) {
        sort_test_make(shape, rng, idx, &rec);
        bool stored = false;
        if (sort_add(srt, rec.key, rec.key_len, rec.seq, rec.payload, rec.payload_len, &stored) != CN_OK || !stored)
            break;
    }
    return idx;
}

static void sort_turns_body(void *arg, uint32_t, int *failed)
{
    struct sort_test *test = arg;
    static const struct sort_shape shape = {
        .prefix_len = 4, .alphabet = 200, .long_keys = false, .payload_max = 0, .seed = 11};
    struct sort_spec spec = sort_test_spec(4, 4);
    struct sorter srt = {0};
    /* A cancel between two turns of a spill stops it, and the error is sticky. */
    uint64_t rng = shape.seed;
    CN_CHECK(sort_open(&srt, &test->base.ctx, &spec) == CN_OK);
    CN_CHECK(sort_turns_fill(&srt, &shape, &rng) > 0);
    bool done = false;
    CN_CHECK(sort_spill_step(&srt, &done) == CN_OK && !done);
    atomic_store(&test->cancel, 1);
    CN_CHECK(sort_spill_step(&srt, &done) == CN_ERR_CANCELLED);
    atomic_store(&test->cancel, 0);
    sort_close(&srt);
    CN_CHECK(tmp_test_balanced(&test->base, 0));
    /* Uncancelled, a full area spills in several turns, the add after it stores its record, and the output has every
     * record. */
    rng = shape.seed;
    CN_CHECK(sort_open(&srt, &test->base.ctx, &spec) == CN_OK);
    uint32_t filled = sort_turns_fill(&srt, &shape, &rng);
    CN_CHECK(filled > 0);
    uint32_t turns = 0;
    done = false;
    while (!done) {
        CN_CHECK(sort_spill_step(&srt, &done) == CN_OK);
        turns++;
    }
    CN_CHECK(turns >= 2);
    CN_CHECK(sort_test_finish(&srt) == CN_OK);
    uint64_t out = 0;
    for (;;) {
        cn_slice key_x = {nullptr, 0}, pos = {nullptr, 0};
        cn_status status = sort_next(&srt, &key_x, &pos);
        if (status == CN_EOF) break;
        CN_CHECK(status == CN_OK);
        out++;
    }
    CN_CHECK(out == filled);
    sort_close(&srt);
    CN_CHECK(tmp_test_balanced(&test->base, 0));
}

CN_TEST(u_sort_turns)
{
    static struct sort_test test;
    CN_CHECK(sort_test_start(&test, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, sort_turns_body, &test));
    sort_test_stop(&test);
}

static void refused_body(void *arg, uint32_t, int *failed)
{
    struct sort_test *test = arg;
    const struct sort_spec spec = sort_test_spec(4, 8);
    const struct sort_shape shape = {.prefix_len = 8, .alphabet = 4, .payload_max = 300, .seed = 5};
    uint64_t rng = 5;
    struct sorter srt = {0};
    CN_CHECK(sort_open(&srt, &test->base.ctx, &spec) == CN_OK && sort_turns_fill(&srt, &shape, &rng) > 0);
    // The spill has begun and is refused a page.
    bool done = false, stored = false;
    CN_CHECK(sort_spill_step(&srt, &done) == CN_OK && !done);
    CN_CHECK(sort_fail((struct sort_state *)srt.state, CN_ERR_NO_FRAME) == CN_ERR_NO_FRAME);
    const uint8_t key = 1;
    cn_slice got, payload;
    CN_CHECK(sort_spill_step(&srt, &done) == CN_ERR_MEMORY_LIMIT);
    CN_CHECK(sort_add(&srt, &key, 1, 1, &key, 1, &stored) == CN_ERR_MEMORY_LIMIT && !stored);
    CN_CHECK(sort_finish_step(&srt, &done) == CN_ERR_MEMORY_LIMIT);
    sort_close(&srt);
    CN_CHECK(sort_open(&srt, &test->base.ctx, &spec) == CN_OK);
    CN_CHECK(sort_add(&srt, &key, 1, 1, &key, 1, &stored) == CN_OK && stored);
    CN_CHECK(sort_test_finish(&srt) == CN_OK && sort_next(&srt, &got, &payload) == CN_OK && got.len == 1);
    sort_close(&srt);
}

/* A sorter that gave the refusal of a page ends the statement when it is called again; a new one sorts. */
CN_TEST(u_sort_refused)
{
    static struct sort_test test;
    CN_CHECK(sort_test_start(&test, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, refused_body, &test));
    sort_test_stop(&test);
}

/* Cross the inline directory with short keys. */
static void short_run_body(void *arg, uint32_t, int *failed)
{
    struct sort_test *test = arg;
    static uint8_t payload[40000];
    struct sort_spec spec = sort_test_spec(4, 1);
    struct sorter srt = {0};
    CN_CHECK(sort_open(&srt, &test->base.ctx, &spec) == CN_OK);
    uint8_t key = 1;
    bool stored = false;
    enum { LAST = 512 };
    for (uint32_t i = 0; i <= LAST; i++) {
        memcpy(payload, &i, sizeof i);
        CN_CHECK(sort_add(&srt, &key, 1, LAST - i, payload, sizeof payload, &stored) == CN_OK);
        if (!stored) break;
    }
    if (stored) {
        CN_CHECK(sort_test_finish(&srt) == CN_OK);
        cn_slice k, v;
        for (uint32_t i = 0; i <= LAST; i++) {
            CN_CHECK(sort_next(&srt, &k, &v) == CN_OK && v.len == sizeof payload);
            uint32_t row;
            memcpy(&row, v.ptr, sizeof row);
            CN_CHECK(row == LAST - i);
        }
        CN_CHECK(sort_next(&srt, &k, &v) == CN_EOF);
    }
    sort_close(&srt);
    CN_CHECK(stored && tmp_test_balanced(&test->base, 0));
}

CN_TEST(u_sort_short_run)
{
    static struct sort_test test;
    CN_CHECK(sort_test_start(&test, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, short_run_body, &test));
    sort_test_stop(&test);
}

/* Every run-area offset (slab index << 16 | offset) fits the u32 of the entry at the largest run area. */
// NOLINTNEXTLINE(readability-non-const-parameter): cn_test_fn takes a non-const failed
CN_TEST(u_sort_offset_cap)
{
    static_assert((uint64_t)SORT_RUN_SLABS_MAX * MEM_SLAB_BYTES <= (1ull << 32));
    (void)failed;
}

static void wide_merge_body(void *arg, uint32_t, int *failed)
{
    struct sort_test *test = arg;
    struct run_ctx *ctx = &test->base.ctx;
    struct sorter srt = {0};
    struct sort_spec spec = sort_test_spec(4, 8);
    spec.share = 140;
    CN_CHECK(mem_grant_grow(ctx->runtime, ctx->account, spec.share));
    CN_CHECK(sort_open(&srt, ctx, &spec) == CN_OK);
    for (uint32_t run = 0; run < 101; run++) {
        uint32_t n = run ? 1 : 70000;
        for (uint32_t i = n; i; i--) {
            uint32_t value = run ? run - 1 : i + 99;
            uint64_t key = __builtin_bswap64(value / 2);
            bool stored = false;
            CN_CHECK(sort_add(&srt, (uint8_t *)&key, 8, value, (uint8_t *)&value, 4, &stored) == CN_OK && stored);
        }
        bool done = false;
        while (!done) CN_CHECK(sort_spill_step(&srt, &done) == CN_OK);
    }
    CN_CHECK(sort_test_finish(&srt) == CN_OK);
    CN_CHECK(tmp_test_stats(&test->base).extents_used >= 101);
    cn_slice k, v;
    for (uint32_t i = 0; i < 70100; i++) {
        if (i == 13) {
            CN_CHECK(sort_park(&srt) == CN_OK);
            CN_CHECK(sort_unpark(&srt, 4) == CN_OK);
        }
        CN_CHECK(sort_next(&srt, &k, &v) == CN_OK && k.len == 8 && v.len == 4);
        CN_CHECK(__builtin_bswap64(base_le64(k.ptr)) == i / 2 && base_le32(v.ptr) == i);
    }
    CN_CHECK(sort_next(&srt, &k, &v) == CN_EOF);
    sort_close(&srt);
    CN_CHECK(tmp_test_balanced(&test->base, 0));
}

CN_TEST(u_sort_wide_merge)
{
    static struct sort_test test;
    CN_CHECK(sort_test_start(&test, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, wide_merge_body, &test));
    sort_test_stop(&test);
}

/* Nine runs over the fan: the pass merges the ten runs it pops first and moves the others as they are, so the large
 * run popped later is written once, and the output keeps its order. */
static void excess_merge_body(void *arg, uint32_t, int *failed)
{
    struct sort_test *test = arg;
    struct run_ctx *ctx = &test->base.ctx;
    struct sorter srt = {0};
    struct sort_spec spec = sort_test_spec(4, 8);
    spec.share = 30;
    // The list gives back its last 6 runs, then runs 0 to 34: run 20 is the 27th, after the first ten.
    enum : uint32_t { RUNS = 41, BIG_RUN = 20, BIG = 40000 };
    CN_CHECK(mem_grant_grow(ctx->runtime, ctx->account, spec.share));
    CN_CHECK(sort_open(&srt, ctx, &spec) == CN_OK);
    struct base_obs spilled = {0}, merged = {0};
    uint64_t sum = 0;
    for (uint32_t run = 0; run < RUNS; run++) {
        base_obs_now = run == BIG_RUN ? &spilled : nullptr;
        for (uint32_t i = 0; i < (run == BIG_RUN ? BIG : 1); i++) {
            uint32_t value = run == BIG_RUN ? i * 2 + 1 : run * 2;
            uint64_t key = __builtin_bswap64(value);
            bool stored = false;
            CN_CHECK(sort_add(&srt, (uint8_t *)&key, 8, value, (uint8_t *)&value, 4, &stored) == CN_OK && stored);
            sum += value;
        }
        bool done = false;
        while (!done) CN_CHECK(sort_spill_step(&srt, &done) == CN_OK);
    }
    base_obs_now = &merged;
    CN_CHECK(sort_test_finish(&srt) == CN_OK);
    base_obs_now = nullptr;
    CN_CHECK(merged.n[BASE_OBS_TEMP_WRITTEN] * 2 < spilled.n[BASE_OBS_TEMP_WRITTEN]);
    cn_slice k, v;
    uint32_t last = 0;
    for (uint32_t i = 0; i < RUNS - 1 + BIG; i++) {
        CN_CHECK(sort_next(&srt, &k, &v) == CN_OK && (i == 0 || base_le32(v.ptr) > last));
        last = base_le32(v.ptr);
        sum -= last;
    }
    CN_CHECK(sort_next(&srt, &k, &v) == CN_EOF && sum == 0);
    sort_close(&srt);
    CN_CHECK(tmp_test_balanced(&test->base, 0));
}

CN_TEST(u_sort_excess_merge)
{
    static struct sort_test test;
    CN_CHECK(sort_test_start(&test, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, excess_merge_body, &test));
    sort_test_stop(&test);
}

/* Long keys that are proper prefixes of one another sort in the order of their lengths after the common part: the
 * complete key, then the shorter long key, then the longer one, then the key that differs at byte 20. Streams 32,000
 * records through run formation and merges and checks the group order and the seq order within each group. */
static void sort_long_prefix_body(void *arg, uint32_t, int *failed)
{
    struct sort_test *test = arg;
    static const struct {
        uint32_t len;
        uint8_t tail;
    } keys[] = {{4, 'z'}, {24, 'x'}, {34, 'x'}, {25, 'y'}};
    enum : uint32_t { PER_KEY = 8000 };
    struct sorter srt = {0};
    struct sort_spec spec = sort_test_spec(6, 4);
    spec.long_keys = true;
    CN_CHECK(sort_open(&srt, &test->base.ctx, &spec) == CN_OK);
    struct sort_rec rec = {0};
    rec.payload_len = 8;
    for (uint32_t key_x = 0; key_x < 4; key_x++) {
        for (uint32_t rep = 0; rep < PER_KEY; rep++) {
            memset(rec.key, keys[key_x].tail, sizeof(rec.key));
            memcpy(rec.key, "abcd", 4);
            rec.key_len = keys[key_x].len;
            rec.seq = key_x * PER_KEY + rep;
            memcpy(rec.payload, &rec.seq, 8);
            CN_CHECK(sort_test_feed(&srt, &rec) == CN_OK);
        }
    }
    CN_CHECK(sort_test_finish(&srt) == CN_OK);
    bool started = false;
    uint32_t group = 0, in_group = 0;
    uint64_t prev_seq = 0;
    for (;;) {
        cn_slice key = {nullptr, 0}, payload = {nullptr, 0};
        cn_status status = sort_next(&srt, &key, &payload);
        if (status == CN_EOF) break;
        CN_CHECK(status == CN_OK && payload.len == 8);
        uint64_t seq = 0;
        memcpy(&seq, payload.ptr, 8);
        uint32_t key_x = (uint32_t)(seq / PER_KEY);
        CN_CHECK(key.len == keys[key_x].len && memcmp(key.ptr, "abcd", 4) == 0);
        for (uint32_t ch = 4; ch < key.len; ch++) CN_CHECK(key.ptr[ch] == keys[key_x].tail);
        if (!started || key_x != group) {
            CN_CHECK(!started || key_x > group);
            CN_CHECK(!started || in_group == PER_KEY);
            group = key_x;
            in_group = 0;
            started = true;
        } else {
            CN_CHECK(seq > prev_seq);
        }
        prev_seq = seq;
        in_group++;
    }
    CN_CHECK(started && group == 3 && in_group == PER_KEY);
    sort_close(&srt);
    CN_CHECK(tmp_test_balanced(&test->base, 0));
    (void)failed;
}

CN_TEST(u_sort_long_prefix_keys)
{
    static struct sort_test test;
    CN_CHECK(sort_test_start(&test, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, sort_long_prefix_body, &test));
    sort_test_stop(&test);
}
