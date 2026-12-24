/* os_sim schedules: tasks that take and free extents while trunks spill and load under them, with a stream beside
 * them. */
#include "os_sim.h"
#include "tmp_test.h"

enum : uint32_t { SCHED_SEEDS = 40, SCHED_TASKS = 3, SCHED_HELD = 700 };

struct sched_run {
    struct tmp_test test;
    _Atomic uint8_t owner[4096];
};

static void sched_body(void *arg, uint32_t index, int *failed)
{
    struct sched_run *run = arg;
    static uint64_t held[SCHED_TASKS][SCHED_HELD];
    uint64_t rng = index + 1;
    if (index == SCHED_TASKS - 1) {
        static uint8_t bytes[TMP_EXTENT_BYTES];
        struct tmp_stream stream;
        CN_CHECK(tmp_stream_create(&run->test.ctx, TMP_FORWARD, &stream) == CN_OK);
        CN_CHECK(tmp_test_append(&stream, 9, 10ull * TMP_PAYLOAD_BYTES, TMP_PAYLOAD_BYTES, bytes) == CN_OK);
        CN_CHECK(tmp_stream_seal(&stream) == CN_OK && tmp_test_read_all(&stream, 9, TMP_EXTENT_BYTES, bytes));
        tmp_stream_drop(&stream);
        return;
    }
    for (uint32_t round = 0; round < 3; round++) {
        uint32_t count = TMP_RAM_IDS / 2 + (uint32_t)(tmp_test_next(&rng) % (SCHED_HELD - TMP_RAM_IDS / 2));
        for (uint32_t i = 0; i < count; i++) {
            uint64_t *extent = &held[index][i];
            uint8_t none = 0;
            CN_CHECK(tmp_extent_take(run->test.space, &run->test.error, extent) == CN_OK && *extent < 4096);
            CN_CHECK(atomic_compare_exchange_strong(&run->owner[*extent], &none, 1));
        }
        for (uint32_t i = 0; i < count; i++) {
            atomic_store(&run->owner[held[index][i]], 0);
            tmp_extent_give(run->test.space, held[index][i]);
        }
    }
}

CN_TEST(u_tmp_trunk_schedules)
{
    static struct sched_run run;
    for (uint64_t seed = 1; seed <= SCHED_SEEDS; seed++) {
        os_sim_reset(seed);
        memset(&run, 0, sizeof(run));
        CN_CHECK(tmp_test_start(&run.test, 2, 0) == CN_OK);
        CN_CHECK(buf_test_run(&run.test.base, SCHED_TASKS, sched_body, &run));
        CN_CHECK(tmp_test_balanced(&run.test, 0) && run.test.space->trunk_seq > 0);
        tmp_test_stop(&run.test);
    }
}

enum : uint32_t { PING_SEEDS = 200, PING_TASKS = 2, PING_ROUNDS = 60 };

/* Once a spill leaves one id in ram, taking two loads a trunk and giving two spills it again. */
static void ping_body(void *arg, uint32_t index, int *failed)
{
    struct tmp_test *test = arg;
    static uint64_t held[PING_TASKS][TMP_RAM_IDS + 1];
    uint64_t *mine = held[index];
    uint64_t anchor;
    CN_CHECK(tmp_extent_take(test->space, &test->error, &anchor) == CN_OK);
    uint32_t setup = index == 0 ? TMP_RAM_IDS + 1 : 0;
    for (uint32_t i = 0; i < setup; i++) CN_CHECK(tmp_extent_take(test->space, &test->error, &mine[i]) == CN_OK);
    for (uint32_t i = 0; i < setup; i++) tmp_extent_give(test->space, mine[i]);
    for (uint32_t round = 0; round < PING_ROUNDS; round++) {
        for (uint32_t i = 0; i < 2; i++) CN_CHECK(tmp_extent_take(test->space, &test->error, &mine[i]) == CN_OK);
        for (uint32_t i = 0; i < 2; i++) tmp_extent_give(test->space, mine[i]);
    }
    tmp_extent_give(test->space, anchor);
}

/* A transfer starts as soon as the handler of the last one has run, while its collector may still hold the request. */
CN_TEST(u_tmp_trunk_reuse_schedules)
{
    static struct tmp_test test;
    for (uint64_t seed = 1; seed <= PING_SEEDS; seed++) {
        os_sim_reset(seed);
        CN_CHECK(tmp_test_start(&test, 3, 0) == CN_OK);
        CN_CHECK(buf_test_run(&test.base, PING_TASKS, ping_body, &test));
        CN_CHECK(tmp_test_balanced(&test, 0) && test.space->trunk_seq > PING_ROUNDS);
        tmp_test_stop(&test);
    }
}
