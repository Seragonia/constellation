/* Helpers for the sorter tests: records from a seed, the reference order, and a driver over the calls of the sorter. */
#ifndef CN_SORT_TEST_H
#define CN_SORT_TEST_H

#include "sort.h"
#include "tmp/tmp_test.h"

#include <stdio.h>
#include <stdlib.h>

enum : uint32_t { SORT_TEST_PAYLOAD_MAX = 400, SORT_TEST_RECS_MAX = 4000 };

struct sort_test {
    struct tmp_test base;
    _Atomic uint32_t cancel;
};

static inline cn_status sort_test_start(struct sort_test *test, uint64_t temp_max_bytes)
{
    *test = (struct sort_test){0};
    CN_TRY(tmp_test_start(&test->base, 1, temp_max_bytes));
    test->base.ctx.runtime = test->base.base.runtime;
    test->base.ctx.cancel = &test->cancel;
    return CN_OK;
}

static inline void sort_test_stop(struct sort_test *test)
{
    tmp_test_stop(&test->base);
}

struct sort_rec {
    uint8_t key[SORT_PREFIX_MAX + SORT_REF_BYTES];
    uint32_t key_len;
    uint64_t seq;
    uint8_t payload[SORT_TEST_PAYLOAD_MAX];
    uint32_t payload_len;
};

struct sort_shape {
    uint32_t prefix_len; /* keys of up to prefix_len bytes, plus long keys of prefix_len + 40 when long_keys */
    uint32_t alphabet;   /* key bytes are 0 to alphabet - 1, so keys repeat */
    bool long_keys;
    uint32_t payload_max; /* payloads are 8 seq bytes then up to this many more */
    uint64_t seed;
};

static inline uint64_t sort_test_rand(uint64_t *state)
{
    return tmp_test_next(state);
}

/* A record of index i. Its seq is i scrambled, distinct for every i below 2^32. */
static inline void sort_test_make(const struct sort_shape *shape, uint64_t *rng, uint64_t idx, struct sort_rec *rec)
{
    uint64_t roll = sort_test_rand(rng);
    bool long_key = shape->long_keys && roll % 4 == 0;
    uint32_t prefix = shape->prefix_len;
    uint32_t len = long_key ? prefix + SORT_REF_BYTES : (uint32_t)(roll >> 8) % (prefix + 1);
    for (uint32_t kb = 0; kb < len; kb++) {
        uint64_t val = sort_test_rand(rng);
        rec->key[kb] = kb < prefix || !long_key ? (uint8_t)(val % shape->alphabet) : (uint8_t)(val % 2);
    }
    rec->key_len = len;
    rec->seq = idx * 0x9E3779B97F4A7C15ull + shape->seed;
    uint32_t extra = shape->payload_max == 0 ? 0 : (uint32_t)(sort_test_rand(rng) % (shape->payload_max + 1));
    rec->payload_len = 8 + extra;
    memcpy(rec->payload, &rec->seq, 8);
    for (uint32_t kb = 8; kb < rec->payload_len; kb++) rec->payload[kb] = (uint8_t)sort_test_rand(rng);
}

/* The reference order: memcmp over the common length, the shorter key first, then seq. */
static inline int sort_test_model_cmp(const struct sort_rec *key_a, const struct sort_rec *key_b)
{
    uint32_t common = key_a->key_len < key_b->key_len ? key_a->key_len : key_b->key_len;
    int chr = memcmp(key_a->key, key_b->key, common);
    if (chr != 0) return chr < 0 ? -1 : 1;
    if (key_a->key_len != key_b->key_len) return key_a->key_len < key_b->key_len ? -1 : 1;
    return key_a->seq < key_b->seq ? -1 : key_a->seq > key_b->seq;
}

static inline bool sort_test_same_key(const struct sort_rec *key_a, const struct sort_rec *key_b)
{
    return key_a->key_len == key_b->key_len && memcmp(key_a->key, key_b->key, key_a->key_len) == 0;
}

static inline int sort_test_model_qsort(const void *key_a, const void *key_b)
{
    return sort_test_model_cmp(key_a, key_b);
}

/* Feeds one record, spilling while the area is full. */
static inline cn_status sort_test_feed(struct sorter *srt, const struct sort_rec *rec)
{
    bool stored = false;
    CN_TRY(sort_add(srt, rec->key, rec->key_len, rec->seq, rec->payload, rec->payload_len, &stored));
    while (!stored) {
        bool done = false;
        while (!done) CN_TRY(sort_spill_step(srt, &done));
        CN_TRY(sort_add(srt, rec->key, rec->key_len, rec->seq, rec->payload, rec->payload_len, &stored));
    }
    return CN_OK;
}

static inline cn_status sort_test_finish(struct sorter *srt)
{
    bool ready = false;
    while (!ready) CN_TRY(sort_finish_step(srt, &ready));
    return CN_OK;
}

/* Reads every record, at most cap. Keys and payloads are copied out, but seq is not returned. */
static inline cn_status sort_test_collect(struct sorter *srt, struct sort_rec *out, uint64_t cap, uint64_t *count)
{
    *count = 0;
    for (;;) {
        cn_slice key = {nullptr, 0}, payload = {nullptr, 0};
        cn_status status = sort_next(srt, &key, &payload);
        if (status == CN_EOF) return CN_OK;
        CN_TRY(status);
        if (*count >= cap) return CN_ERR_INTERNAL;
        struct sort_rec *rec = &out[*count];
        rec->key_len = (uint32_t)key.len;
        memcpy(rec->key, key.ptr, key.len);
        rec->payload_len = (uint32_t)payload.len;
        memcpy(rec->payload, payload.ptr, payload.len);
        (*count)++;
    }
}

/* Matches the output against the expected records: keys and payloads, in order. */
static inline bool sort_test_matches(const struct sort_rec *got, uint64_t n_got, const struct sort_rec *want,
                                     uint64_t n_want)
{
    if (n_got != n_want) return false;
    for (uint64_t idx = 0; idx < n_got; idx++) {
        if (got[idx].key_len != want[idx].key_len || memcmp(got[idx].key, want[idx].key, got[idx].key_len) != 0)
            return false;
        if (got[idx].payload_len != want[idx].payload_len ||
            memcmp(got[idx].payload, want[idx].payload, got[idx].payload_len) != 0)
            return false;
    }
    return true;
}

/* The default sort spec of the tests. */
static inline struct sort_spec sort_test_spec(uint32_t slabs, uint32_t prefix)
{
    return (struct sort_spec){.slabs = slabs, .prefix_len = prefix, .limit = UINT64_MAX};
}

#endif
