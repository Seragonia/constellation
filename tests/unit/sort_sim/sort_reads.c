/* Long keys tied on prefix and length, on os_sim so that extent reads can be counted: groups of one key fed together,
 * and a few distinct keys fed interleaved. Equal keys are read about once, not once per comparison. */
#include "os_sim.h"
#include "sort_test.h"

enum : uint32_t { READS_RECS = 16000, READS_KEYS = 8, READS_KEY_LEN = 40 };

struct reads_run {
    struct sort_test *test;
    bool interleaved;
    uint64_t reads;
};

/* The key of record idx. Interleaved: one of READS_KEYS keys that differ in their last byte. Otherwise: four groups fed
 * in turn, of lengths 24, 34, 25 and 24, that differ after the prefix. */
static void reads_key(bool interleaved, uint64_t idx, struct sort_rec *rec)
{
    memset(rec->key, 'k', READS_KEY_LEN);
    memcpy(rec->key, "abcd", 4);
    if (interleaved) {
        rec->key_len = READS_KEY_LEN;
        rec->key[READS_KEY_LEN - 1] = (uint8_t)('a' + (idx * 5) % READS_KEYS);
        return;
    }
    static const uint32_t lens[4] = {24, 34, 25, 24};
    uint64_t group = idx * 4 / READS_RECS;
    rec->key_len = lens[group];
    rec->key[20] = (uint8_t)('a' + group);
}

static void reads_body(void *arg, uint32_t, int *failed)
{
    struct reads_run *run = arg;
    struct sort_spec spec = sort_test_spec(SORT_SLABS_LONG_MIN, 4);
    spec.long_keys = true;
    struct sorter srt = {0};
    CN_CHECK(sort_open(&srt, &run->test->base.ctx, &spec) == CN_OK);
    uint64_t base = os_sim_calls(OS_SIM_CALL_READ);
    struct sort_rec rec = {0};
    rec.payload_len = 8;
    for (uint64_t idx = 0; idx < READS_RECS; idx++) {
        reads_key(run->interleaved, idx, &rec);
        rec.seq = idx;
        memcpy(rec.payload, &idx, 8);
        CN_CHECK(sort_test_feed(&srt, &rec) == CN_OK);
    }
    CN_CHECK(sort_test_finish(&srt) == CN_OK);
    struct sort_rec prev = {0}, want = {0};
    uint64_t count = 0;
    for (;;) {
        cn_slice key = {nullptr, 0}, payload = {nullptr, 0};
        cn_status status = sort_next(&srt, &key, &payload);
        if (status == CN_EOF) break;
        CN_CHECK(status == CN_OK && payload.len == 8);
        uint64_t seq = 0;
        memcpy(&seq, payload.ptr, 8);
        reads_key(run->interleaved, seq, &want);
        CN_CHECK(key.len == want.key_len && memcmp(key.ptr, want.key, key.len) == 0);
        want.seq = seq;
        if (count > 0) {
            int cmp = sort_test_model_cmp(&prev, &want);
            CN_CHECK(cmp < 0 || (cmp == 0 && prev.seq < seq));
        }
        prev = want;
        count++;
    }
    CN_CHECK(count == READS_RECS);
    run->reads = os_sim_calls(OS_SIM_CALL_READ) - base;
    sort_close(&srt);
    CN_CHECK(tmp_test_balanced(&run->test->base, 0));
    (void)failed;
}

CN_TEST(s_sort_long_tie_reads)
{
    static struct sort_test test;
    for (uint32_t interleaved = 0; interleaved < 2; interleaved++) {
        struct reads_run run = {.test = &test, .interleaved = interleaved != 0};
        os_sim_reset(1);
        CN_CHECK(sort_test_start(&test, 0) == CN_OK);
        CN_CHECK(buf_test_run(&test.base.base, 1, reads_body, &run));
        sort_test_stop(&test);
        /* Runs and merges read their own extents too. A tie that reads both keys on every comparison reads 3 to 20
         * times more. */
        CN_CHECK(run.reads < (uint64_t)(interleaved != 0 ? 1 : 2) * READS_RECS);
    }
}
