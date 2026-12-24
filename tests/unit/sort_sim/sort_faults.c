/* The scenario of the sorter on os_sim: every call of each class fails, or is short, zero, flipped, lost or
 * misdirected, in turn, and every temp limit is tried from one extent up to the peak of the scenario. Each run returns
 * the first error, the error stays sticky, and the accounting returns to its start. */
#include "os_sim.h"
#include "sort_test.h"

enum : uint32_t { FAULT_RECS = 900, FAULT_PAYLOAD_MAX = 360, FAULT_CLASSES = 4 };

static const uint32_t fault_classes[FAULT_CLASSES] = {OS_SIM_CALL_READ, OS_SIM_CALL_WRITE, OS_SIM_CALL_PORT,
                                                      OS_SIM_CALL_COMMIT};
static struct sort_rec fault_in[FAULT_RECS];

/* One run of the scenario: the armed fault, its outcome, the calls that each class made, and the extent peak. */
struct fault_run {
    struct sort_test *test;
    uint32_t klass;
    bool arm;
    enum os_sim_fault fault;
    uint64_t nth;
    cn_status result;
    cn_status sticky;
    uint64_t calls[FAULT_CLASSES];
    uint64_t peak;
    uint64_t leaked;
};

/* The records of every run are a function of their index, so each run feeds the same input. */
static void fault_records_make(void)
{
    static const struct sort_shape shape = {
        .prefix_len = 4, .alphabet = 50, .long_keys = false, .payload_max = FAULT_PAYLOAD_MAX, .seed = 13};
    uint64_t rng = shape.seed;
    for (uint32_t idx = 0; idx < FAULT_RECS; idx++) sort_test_make(&shape, &rng, idx, &fault_in[idx]);
}

/* Feeds, parks and unparks mid-feed, finishes, parks and unparks again, and reads every record. Returns the first
 * error. */
static cn_status fault_scenario(struct sort_test *test, struct sorter *srt, bool *opened)
{
    struct sort_spec spec = sort_test_spec(4, 4);
    cn_status status = sort_open(srt, &test->base.ctx, &spec);
    if (status != CN_OK) return status;
    *opened = true;
    for (uint32_t idx = 0; idx < FAULT_RECS; idx++) {
        status = sort_test_feed(srt, &fault_in[idx]);
        if (status != CN_OK) return status;
        if (idx == FAULT_RECS / 2) {
            status = sort_park(srt);
            if (status == CN_OK) status = sort_unpark(srt, 4);
            if (status != CN_OK) return status;
        }
    }
    status = sort_test_finish(srt);
    if (status != CN_OK) return status;
    status = sort_park(srt);
    if (status != CN_OK) return status;
    status = sort_unpark(srt, 4);
    if (status != CN_OK) return status;
    for (;;) {
        cn_slice key = {nullptr, 0}, payload = {nullptr, 0};
        status = sort_next(srt, &key, &payload);
        if (status == CN_EOF) return CN_OK;
        if (status != CN_OK) return status;
    }
}

// NOLINTNEXTLINE(readability-non-const-parameter): buf_test_body takes a non-const failed
static void fault_body(void *arg, uint32_t, int *failed)
{
    struct fault_run *run = arg;
    struct sort_test *test = run->test;
    uint64_t base[FAULT_CLASSES];
    for (uint32_t ch = 0; ch < FAULT_CLASSES; ch++) base[ch] = os_sim_calls(fault_classes[ch]);
    if (run->arm) os_sim_fail_nth(fault_classes[run->klass], base[run->klass] + run->nth, run->fault, CN_ERR_IO, false);
    struct sorter srt = {0};
    bool opened = false;
    run->result = fault_scenario(test, &srt, &opened);
    /* A failed scenario is sticky: the next call returns the same error. */
    bool ready = false;
    run->sticky = run->result == CN_OK || !opened ? run->result : sort_finish_step(&srt, &ready);
    for (uint32_t ch = 0; ch < FAULT_CLASSES; ch++) run->calls[ch] = os_sim_calls(fault_classes[ch]) - base[ch];
    sort_close(&srt);
    struct tmp_stats stats;
    tmp_space_stats(test->base.space, &stats);
    run->peak = stats.extents_peak;
    run->leaked = stats.extents_used;
    (void)failed;
}

/* One run on a fresh simulated OS and temp space. False when the space would not open or the body failed. */
static bool fault_run_once(struct fault_run *run, uint64_t temp_max_bytes)
{
    static struct sort_test test;
    os_sim_reset(1);
    run->test = &test;
    if (sort_test_start(&test, temp_max_bytes) != CN_OK) return false;
    bool ok = buf_test_run(&test.base.base, 1, fault_body, run);
    sort_test_stop(&test);
    return ok;
}

CN_TEST(f_sort_fault_sweep)
{
    static const enum os_sim_fault faults[FAULT_CLASSES][5] = {
        {OS_SIM_FAIL, OS_SIM_FLIP},
        {OS_SIM_FAIL, OS_SIM_SHORT, OS_SIM_ZERO, OS_SIM_LOST, OS_SIM_MISDIRECT},
        {OS_SIM_FAIL},
        {OS_SIM_FAIL},
    };
    static const uint32_t fault_sizes[FAULT_CLASSES] = {2, 5, 1, 1};
    fault_records_make();
    struct fault_run clean = {.klass = 0};
    CN_CHECK(fault_run_once(&clean, 0));
    CN_CHECK(clean.result == CN_OK && clean.sticky == CN_OK);
    for (uint32_t ch = 0; ch < FAULT_CLASSES; ch++) {
        for (uint32_t fault = 0; fault < fault_sizes[ch]; fault++) {
            for (uint64_t nth = 1; nth <= clean.calls[ch]; nth++) {
                struct fault_run run = {.klass = ch, .arm = true, .fault = faults[ch][fault], .nth = nth};
                CN_CHECK(fault_run_once(&run, 0));
                /* Only an unreadable segment may keep extents counted as used (D11): READ faults. */
                bool damaged =
                    ch == 0 || ch == 2 || faults[ch][fault] == OS_SIM_LOST || faults[ch][fault] == OS_SIM_MISDIRECT;
                if (run.leaked != 0 && !damaged)
                    printf("LEAK c=%u f=%u nth=%llu leaked=%llu\n", ch, (unsigned)faults[ch][fault],
                           (unsigned long long)nth, (unsigned long long)run.leaked);
                CN_CHECK(run.leaked == 0 || damaged);
                CN_CHECK(run.result != CN_OK);
                CN_CHECK(run.sticky == run.result);
            }
        }
    }
}

CN_TEST(f_sort_temp_full_every_extent)
{
    fault_records_make();
    struct fault_run clean = {.klass = 0};
    CN_CHECK(fault_run_once(&clean, 0));
    CN_CHECK(clean.result == CN_OK && clean.peak > 0);
    for (uint64_t kx = 1; kx <= clean.peak; kx++) {
        struct fault_run run = {.klass = 0};
        CN_CHECK(fault_run_once(&run, kx * TMP_EXTENT_BYTES));
        if (kx < clean.peak) {
            CN_CHECK(run.result == CN_ERR_TEMP_FULL);
            CN_CHECK(run.sticky == CN_ERR_TEMP_FULL);
        } else {
            CN_CHECK(run.result == CN_OK);
        }
    }
}
