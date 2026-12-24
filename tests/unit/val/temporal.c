/* Calendar conversion, temporal validity, temporal plus duration, and temporal keys in time order. */
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "cn_test.h"
#include "val_lit.h"

static struct val_ctx ctx;

static val_ref litf(const char *format, ...)
{
    static char text[16][128];
    static uint32_t next;
    char *slot = text[next++ % 16];
    va_list args;
    va_start(args, format);
    vsnprintf(slot, sizeof text[0], format, args);
    va_end(args);
    return lit(slot);
}

static int64_t days_of(int64_t year, uint32_t month, uint32_t day)
{
    int64_t days = 0;
    bool ok = val_date_from_civil(year, month, day, &days);
    CN_ASSERT(ok);
    return days;
}

static bool decodes(const char *text)
{
    uint8_t bytes[64];
    uint32_t len = 0;
    bool ok = lit_encode(text, bytes, sizeof bytes, &len);
    CN_ASSERT(ok);
    base_cursor cur = {bytes, bytes + len};
    val_ref value;
    return val_decode(&cur, &value);
}

static bool same(const val_ref *first, const val_ref *second)
{
    return first->tag == second->tag && memcmp(first->u.raw, second->u.raw, sizeof first->u.raw) == 0;
}

/* t + dur succeeds with want. */
static bool adds_to(val_ref temporal, val_ref dur, val_ref want)
{
    val_ref out;
    cn_status status = val_temporal_add(&temporal, &dur, nullptr, &out);
    if (status != CN_OK || !same(&out, &want)) printf("  add gave %u\n", status);
    return status == CN_OK && same(&out, &want);
}

static cn_status add_status(val_ref temporal, val_ref dur)
{
    val_ref out;
    return val_temporal_add(&temporal, &dur, nullptr, &out);
}

static void calendar(int *failed)
{
    CN_CHECK(days_of(1970, 1, 1) == 0 && days_of(1969, 12, 31) == -1 && days_of(2000, 3, 1) == 11017);
    CN_CHECK(days_of(-999999999, 1, 1) == VAL_DATE_DAYS_MIN && days_of(999999999, 12, 31) == VAL_DATE_DAYS_MAX);
    int64_t days = 7;
    CN_CHECK(!val_date_from_civil(1000000000, 1, 1, &days) && days == 0);
    CN_CHECK(!val_date_from_civil(-1000000000, 12, 31, &days));
    CN_CHECK(!val_date_from_civil(2001, 2, 29, &days) && !val_date_from_civil(1900, 2, 29, &days));
    CN_CHECK(val_date_from_civil(2000, 2, 29, &days) && val_date_from_civil(-4, 2, 29, &days));
    CN_CHECK(!val_date_from_civil(2001, 13, 1, &days) && !val_date_from_civil(2001, 0, 1, &days));
    CN_CHECK(!val_date_from_civil(2001, 4, 31, &days) && !val_date_from_civil(2001, 1, 0, &days));
    // Round trips across the whole range with a stride that visits every month and leap rule.
    for (int64_t at = VAL_DATE_DAYS_MIN; at <= VAL_DATE_DAYS_MAX; at += 7304519) {
        int64_t year = 0;
        uint32_t month = 0;
        uint32_t day = 0;
        val_date_to_civil(at, &year, &month, &day);
        CN_CHECK(days_of(year, month, day) == at);
        val_date_to_civil(at + 1, &year, &month, &day);
        CN_CHECK(days_of(year, month, day) == at + 1);
    }
    int64_t year = 0;
    uint32_t month = 0;
    uint32_t day = 0;
    val_date_to_civil(VAL_DATE_DAYS_MAX, &year, &month, &day);
    CN_CHECK(year == 999999999 && month == 12 && day == 31);
    val_date_to_civil(-1, &year, &month, &day);
    CN_CHECK(year == 1969 && month == 12 && day == 31);
}

static void validity(int *failed)
{
    CN_CHECK(decodes("date(-365243219162)") && decodes("date(365241780471)"));
    CN_CHECK(!decodes("date(-365243219163)") && !decodes("date(365241780472)"));
    CN_CHECK(decodes("lt(0)") && decodes("lt(86399999999999)") && !decodes("lt(86400000000000)") && !decodes("lt(-1)"));
    CN_CHECK(decodes("t(0,64800)") && decodes("t(0,-64800)") && !decodes("t(0,64801)") && !decodes("t(0,-64801)"));
    CN_CHECK(decodes("ldt(0,999999999)") && !decodes("ldt(0,1000000000)"));
    CN_CHECK(decodes("ldt(31556889832780799,0)") && !decodes("ldt(31556889832780800,0)"));
    CN_CHECK(decodes("ldt(-31557014135596800,0)") && !decodes("ldt(-31557014135596801,0)"));
    // The local time of a datetime at its offset stays in range, while its instant may lie just past it.
    CN_CHECK(decodes("dt(31556889832780799,0,0)") && !decodes("dt(31556889832780799,0,1)"));
    CN_CHECK(decodes("dt(31556889832784399,0,-3600)") && !decodes("dt(31556889832784400,0,-3600)"));
    CN_CHECK(!decodes("dt(0,0,64801)") && !decodes("dt(0,1000000000,0)") && !decodes("dt(9223372036854775807,0,-1)"));
    CN_CHECK(decodes("dur(0,0,-1,999999999)") && !decodes("dur(0,0,0,-1)") && !decodes("dur(0,0,0,1000000000)"));
}

/* openCypher TCK Temporal8 [1] to [5], rows 1 and 2, as sums and differences. */
static void tck_sums(int *failed)
{
    int64_t start_days = days_of(1984, 10, 11);
    int64_t start = start_days * 86400 + 45074;
    val_ref add1 = lit("dur(149,14,58390,2)");
    val_ref sub1 = lit("dur(-149,-14,-58391,999999998)");
    val_ref add2 = lit("dur(1,-14,56950,0)");
    val_ref sub2 = lit("dur(-1,14,-56950,0)");
    val_ref date = litf("date(%lld)", (long long)start_days);
    CN_CHECK(adds_to(date, add1, litf("date(%lld)", (long long)days_of(1997, 3, 25))));
    CN_CHECK(adds_to(date, sub1, litf("date(%lld)", (long long)days_of(1972, 4, 27))));
    CN_CHECK(adds_to(date, add2, litf("date(%lld)", (long long)days_of(1984, 10, 28))));
    CN_CHECK(adds_to(date, sub2, litf("date(%lld)", (long long)days_of(1984, 9, 25))));
    val_ref local_time = lit("lt(45074000000001)");
    CN_CHECK(adds_to(local_time, add1, lit("lt(17064000000003)")));
    CN_CHECK(adds_to(local_time, sub1, lit("lt(73083999999999)")));
    CN_CHECK(adds_to(local_time, add2, lit("lt(15624000000001)")));
    CN_CHECK(adds_to(local_time, sub2, lit("lt(74524000000001)")));
    val_ref time = lit("t(45074000000001,3600)");
    CN_CHECK(adds_to(time, add1, lit("t(17064000000003,3600)")));
    CN_CHECK(adds_to(time, sub1, lit("t(73083999999999,3600)")));
    val_ref local = litf("ldt(%lld,1)", (long long)start);
    long long sum1 = (long long)(days_of(1997, 3, 26) * 86400 + 17064);
    long long diff1 = (long long)(days_of(1972, 4, 26) * 86400 + 73083);
    long long sum2 = (long long)(days_of(1984, 10, 29) * 86400 + 15624);
    long long diff2 = (long long)(days_of(1984, 9, 24) * 86400 + 74524);
    CN_CHECK(adds_to(local, add1, litf("ldt(%lld,3)", sum1)));
    CN_CHECK(adds_to(local, sub1, litf("ldt(%lld,999999999)", diff1)));
    CN_CHECK(adds_to(local, add2, litf("ldt(%lld,1)", sum2)));
    CN_CHECK(adds_to(local, sub2, litf("ldt(%lld,1)", diff2)));
    val_ref zoned = litf("dt(%lld,1,3600)", (long long)start - 3600);
    CN_CHECK(adds_to(zoned, add1, litf("dt(%lld,3,3600)", sum1 - 3600)));
    CN_CHECK(adds_to(zoned, sub1, litf("dt(%lld,999999999,3600)", diff1 - 3600)));
    CN_CHECK(adds_to(zoned, add2, litf("dt(%lld,1,3600)", sum2 - 3600)));
    CN_CHECK(adds_to(zoned, sub2, litf("dt(%lld,1,3600)", diff2 - 3600)));
}

static void clamping_and_ranges(int *failed)
{
    val_ref month = lit("dur(1,0,0,0)");
    val_ref back = lit("dur(-1,0,0,0)");
    val_ref two = lit("dur(2,0,0,0)");
    val_ref jan31 = litf("date(%lld)", (long long)days_of(2001, 1, 31));
    CN_CHECK(adds_to(jan31, month, litf("date(%lld)", (long long)days_of(2001, 2, 28))));
    CN_CHECK(adds_to(jan31, two, litf("date(%lld)", (long long)days_of(2001, 3, 31))));
    val_ref feb28 = litf("date(%lld)", (long long)days_of(2001, 2, 28));
    CN_CHECK(adds_to(feb28, month, litf("date(%lld)", (long long)days_of(2001, 3, 28))));
    val_ref leap = litf("date(%lld)", (long long)days_of(2000, 3, 31));
    CN_CHECK(adds_to(leap, back, litf("date(%lld)", (long long)days_of(2000, 2, 29))));
    // A date takes the whole days of the time part, rounded toward zero.
    val_ref epoch = lit("date(0)");
    CN_CHECK(adds_to(epoch, lit("dur(0,0,-86400,1)"), epoch));
    CN_CHECK(adds_to(epoch, lit("dur(0,0,-86400,0)"), lit("date(-1)")));
    CN_CHECK(adds_to(epoch, lit("dur(0,0,-86401,0)"), lit("date(-1)")));
    CN_CHECK(adds_to(epoch, lit("dur(0,0,86399,999999999)"), epoch));
    CN_CHECK(adds_to(epoch, lit("dur(0,0,172800,0)"), lit("date(2)")));
    // Results outside the year range, and overflowing parts.
    val_ref last = litf("date(%lld)", (long long)VAL_DATE_DAYS_MAX);
    val_ref first = litf("date(%lld)", (long long)VAL_DATE_DAYS_MIN);
    CN_CHECK(add_status(last, month) == CN_ERR_ARGUMENT && add_status(last, lit("dur(0,1,0,0)")) == CN_ERR_ARGUMENT);
    CN_CHECK(add_status(first, lit("dur(0,-1,0,0)")) == CN_ERR_ARGUMENT);
    CN_CHECK(add_status(first, lit("dur(0,0,-86400,0)")) == CN_ERR_ARGUMENT);
    CN_CHECK(add_status(epoch, lit("dur(9223372036854775807,0,0,0)")) == CN_ERR_ARGUMENT);
    CN_CHECK(add_status(epoch, lit("dur(0,9223372036854775807,0,0)")) == CN_ERR_ARGUMENT);
    CN_CHECK(add_status(lit("ldt(0,0)"), lit("dur(0,0,9223372036854775807,999999999)")) == CN_ERR_ARGUMENT);
    CN_CHECK(add_status(lit("dt(0,0,0)"), lit("dur(-9223372036854775807,0,0,0)")) == CN_ERR_ARGUMENT);
    // Times wrap whatever size the duration is.
    CN_CHECK(
        adds_to(lit("lt(0)"), lit("dur(9223372036854775807,9223372036854775807,-1,0)"), lit("lt(86399000000000)")));
    // Named zones need the zone table, and other types are refused.
    CN_CHECK(add_status(lit("dt(0,0,0,7)"), month) == CN_ERR_UNKNOWN_ZONE);
    CN_CHECK(add_status(epoch, lit("1")) == CN_ERR_TYPE && add_status(lit("'a'"), month) == CN_ERR_TYPE);
    CN_CHECK(add_status(month, month) == CN_ERR_TYPE);
}

CN_TEST(u_val_temporal)
{
    calendar(failed);
    if (*failed) return;
    validity(failed);
    if (*failed) return;
    tck_sums(failed);
    if (*failed) return;
    clamping_and_ranges(failed);
}

/* Groups of equal temporal values in ascending order: by type rank first, then by time. */
static const char *const groups[][3] = {
    {"dt(-86401,0,0)"},
    {"dt(-1,999999999,0)", "dt(-1,999999999,-3600)"},
    {"dt(0,0,0)", "dt(0,0,3600)"},
    {"dt(0,1,-64800)"},
    {"ldt(-31557014135596800,0)"},
    {"ldt(-86400,0)"},
    {"ldt(-1,999999999)"},
    {"ldt(0,0)"},
    {"ldt(0,1)"},
    {"date(-365243219162)"},
    {"date(-365)"},
    {"date(-1)"},
    {"date(0)"},
    {"date(1)"},
    {"date(365241780471)"},
    {"t(0,3600)"},
    {"t(0,0)", "t(3600000000000,3600)", "t(64800000000000,64800)"},
    {"t(1,0)"},
    {"t(86399999999999,-64800)"},
    {"lt(0)"},
    {"lt(1)"},
    {"lt(86399999999999)"},
    {"dur(-1,0,0,0)"},
    {"dur(0,-1,0,0)"},
    {"dur(1,-31,0,0)"},
    {"dur(0,0,-1,0)"},
    {"dur(0,0,-1,500000000)"},
    {"dur(0,0,0,0)"},
    {"dur(0,0,0,1)"},
    {"dur(-1,31,0,0)"},
    {"dur(0,0,86400,0)"},
    {"dur(0,1,0,0)"},
    {"dur(0,0,86401,0)"},
    {"dur(0,30,20000,0)"},
    {"dur(1,0,0,0)"},
    {"dur(0,31,0,0)"},
};
enum { N_GROUPS = sizeof groups / sizeof groups[0] };

CN_TEST(u_val_temporal_key_order)
{
    static uint8_t left_key[256];
    static uint8_t right_key[256];
    for (uint32_t gi = 0; gi < N_GROUPS; gi++) {
        for (uint32_t i = 0; i < 3 && groups[gi][i] != nullptr; i++) {
            val_ref first = lit(groups[gi][i]);
            uint32_t left_len = lit_key(&first, left_key, sizeof left_key);
            for (uint32_t gj = 0; gj < N_GROUPS; gj++) {
                for (uint32_t j = 0; j < 3 && groups[gj][j] != nullptr; j++) {
                    val_ref second = lit(groups[gj][j]);
                    uint32_t right_len = lit_key(&second, right_key, sizeof right_key);
                    int want = (gi > gj) - (gi < gj);
                    int8_t ord = 0;
                    uint8_t rel = 0;
                    CN_CHECK(val_compare(&first, &second, VAL_CMP_CYPHER, &ctx, &ord, &rel) == CN_OK);
                    if (ord != want) printf("  %s vs %s: %d\n", groups[gi][i], groups[gj][j], ord);
                    CN_CHECK(ord == want && lit_bytes_order(left_key, left_len, right_key, right_len) == want);
                    bool duration = first.tag == FMT_TAG_DURATION && second.tag == FMT_TAG_DURATION;
                    uint8_t want_rel = first.tag != second.tag || duration ? VAL_REL_NULL
                                       : want < 0                          ? VAL_REL_LT
                                       : want > 0                          ? VAL_REL_GT
                                                                           : VAL_REL_EQ;
                    CN_CHECK(rel == want_rel);
                }
            }
        }
    }
}
