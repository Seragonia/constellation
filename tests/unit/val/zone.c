/* The embedded zone table against Python's zoneinfo, the rules past the last transition, and zoned arithmetic. */
#include <stdio.h>
#include <string.h>

#include "cn_test.h"
#include "val_lit.h"
#include "zone_cases.inc"

static const struct {
    const char *name;
    int64_t utc;
    int32_t offset;
} offset_cases[] = {ZONE_OFFSET_CASES};

static const struct {
    const char *name;
    int64_t local;
    int64_t utc;
    int32_t offset;
} local_cases[] = {ZONE_LOCAL_CASES};

static uint16_t zone_id(const char *name)
{
    uint16_t id = 0;
    bool found = val_tz_find(val_tz_table(), (cn_slice){(const uint8_t *)name, strlen(name)}, &id);
    CN_ASSERT(found);
    return id;
}

static int64_t local_of(int64_t year, uint32_t month, uint32_t day, int64_t hour, int64_t minute)
{
    int64_t days = 0;
    bool ok = val_date_from_civil(year, month, day, &days);
    CN_ASSERT(ok);
    return days * 86400 + hour * 3600 + minute * 60;
}

static int32_t offset_at(const char *name, int64_t utc)
{
    int32_t offset = 0;
    cn_status status = val_tz_offset(val_tz_table(), zone_id(name), utc, &offset);
    CN_ASSERT(status == CN_OK);
    return offset;
}

static val_ref zoned(const char *name, int64_t local, int32_t offset)
{
    static char text[16][96];
    static uint32_t next;
    char *slot = text[next++ % 16];
    snprintf(slot, sizeof text[0], "dt(%lld,0,%d,%u)", (long long)(local - offset), offset, zone_id(name));
    return lit(slot);
}

static val_ref zoned_at(const char *name, int64_t utc, uint32_t nanos, int32_t offset)
{
    static char text[96];
    snprintf(text, sizeof text, "dt(%lld,%u,%d,%u)", (long long)utc, nanos, offset, zone_id(name));
    return lit(text);
}

static bool adds_to(val_ref temporal, const char *dur, val_ref want)
{
    val_ref out;
    val_ref amount = lit(dur);
    cn_status status = val_temporal_add(&temporal, &amount, val_tz_table(), &out);
    bool same = status == CN_OK && out.tag == want.tag && memcmp(out.u.raw, want.u.raw, sizeof out.u.raw) == 0;
    if (!same) {
        int64_t utc = 0;
        int32_t offset = 0;
        memcpy(&utc, out.u.raw, sizeof utc);
        memcpy(&offset, out.u.raw + 12, sizeof offset);
        printf("  %s: status %d, utc %lld offset %d\n", dur, (int)status, (long long)utc, (int)offset);
    }
    return same;
}

CN_TEST(u_val_zones)
{
    const struct val_tz *zones = val_tz_table();
    cn_slice version = val_tz_version(zones);
    CN_CHECK(version.len == 5 && memcmp(version.ptr, "2025c", 5) == 0);
    // Every name finds its own id; names match exactly.
    cn_slice name;
    uint16_t id = 1;
    for (; val_tz_name(zones, id, &name); id++) {
        uint16_t found = 0;
        CN_CHECK(val_tz_find(zones, name, &found) && found == id);
    }
    CN_CHECK(id == 599 && !val_tz_name(zones, 0, &name));
    static const char *const missing[] = {"europe/paris", "Europe/Pari", "Europe/Paris ", "", "Zulu/", "~"};
    for (uint32_t i = 0; i < sizeof missing / sizeof missing[0]; i++)
        CN_CHECK(!val_tz_find(zones, (cn_slice){(const uint8_t *)missing[i], strlen(missing[i])}, &id) && id == 0);
    for (uint32_t i = 0; i < sizeof offset_cases / sizeof offset_cases[0]; i++) {
        int32_t offset = offset_at(offset_cases[i].name, offset_cases[i].utc);
        if (offset != offset_cases[i].offset)
            printf("  %s at %lld: %d\n", offset_cases[i].name, (long long)offset_cases[i].utc, offset);
        CN_CHECK(offset == offset_cases[i].offset);
    }
    for (uint32_t i = 0; i < sizeof local_cases / sizeof local_cases[0]; i++) {
        int64_t utc = 0;
        int32_t offset = 0;
        CN_CHECK(val_tz_local(zones, zone_id(local_cases[i].name), local_cases[i].local, INT32_MIN, &utc, &offset) ==
                 CN_OK);
        if (utc != local_cases[i].utc || offset != local_cases[i].offset)
            printf("  %s local %lld: %lld %d\n", local_cases[i].name, (long long)local_cases[i].local, (long long)utc,
                   offset);
        CN_CHECK(utc == local_cases[i].utc && offset == local_cases[i].offset);
    }
    // Far years follow the last rule, in both hemispheres.
    CN_CHECK(offset_at("Europe/Paris", local_of(3000, 7, 1, 12, 0)) == 7200);
    CN_CHECK(offset_at("Europe/Paris", local_of(3000, 1, 1, 12, 0)) == 3600);
    CN_CHECK(offset_at("Europe/Paris", local_of(999999999, 7, 1, 12, 0)) == 7200);
    CN_CHECK(offset_at("Europe/Paris", local_of(-999999999, 7, 1, 12, 0)) == 561);
    CN_CHECK(offset_at("Australia/Sydney", local_of(100000000, 1, 15, 0, 0)) == 39600);
    CN_CHECK(offset_at("Australia/Sydney", local_of(100000000, 7, 15, 0, 0)) == 36000);
    CN_CHECK(offset_at("America/New_York", local_of(2400, 3, 11, 6, 59)) == -18000);
    CN_CHECK(offset_at("America/New_York", local_of(2400, 3, 12, 7, 0)) == -14400);
    // An overlap takes the preferred offset when it is one of the two, else the earlier one.
    int64_t utc = 0;
    int32_t offset = 0;
    uint16_t paris = zone_id("Europe/Paris");
    int64_t overlap = local_of(2021, 10, 31, 2, 30);
    CN_CHECK(val_tz_local(zones, paris, overlap, 3600, &utc, &offset) == CN_OK && offset == 3600 &&
             utc == overlap - 3600);
    CN_CHECK(val_tz_local(zones, paris, overlap, 7200, &utc, &offset) == CN_OK && offset == 7200 &&
             utc == overlap - 7200);
    CN_CHECK(val_tz_local(zones, paris, overlap, 0, &utc, &offset) == CN_OK && offset == 7200);
    int64_t gap = local_of(2021, 3, 28, 2, 30);
    CN_CHECK(val_tz_local(zones, paris, gap, 7200, &utc, &offset) == CN_OK && offset == 7200 && utc == gap - 3600);
    // Unknown ids and a missing table.
    CN_CHECK(val_tz_offset(zones, 0, 0, &offset) == CN_ERR_UNKNOWN_ZONE);
    CN_CHECK(val_tz_offset(zones, 599, 0, &offset) == CN_ERR_UNKNOWN_ZONE);
    CN_CHECK(val_tz_offset(nullptr, 1, 0, &offset) == CN_ERR_UNKNOWN_ZONE);
    CN_CHECK(val_tz_local(zones, 599, 0, 0, &utc, &offset) == CN_ERR_UNKNOWN_ZONE);
    CN_CHECK(val_tz_offset(zones, paris, INT64_MAX, &offset) == CN_ERR_ARGUMENT);
    CN_CHECK(val_tz_offset(zones, paris, INT64_C(1) << 56, &offset) == CN_OK);
    CN_CHECK(val_tz_offset(zones, paris, -(INT64_C(1) << 56) - 1, &offset) == CN_ERR_ARGUMENT);
    CN_CHECK(val_tz_local(zones, paris, INT64_MIN, 0, &utc, &offset) == CN_ERR_ARGUMENT);
    CN_CHECK(val_tz_local(zones, paris, INT64_MAX, 0, &utc, &offset) == CN_ERR_ARGUMENT);
    CN_CHECK(val_tz_local(zones, paris, -(INT64_C(1) << 56) - 1, 0, &utc, &offset) == CN_ERR_ARGUMENT);
    // Calendar steps move the local time and resolve it, keeping the offset where it is still valid; the time part
    // moves the instant.
    const char *stockholm = "Europe/Stockholm";
    CN_CHECK(adds_to(zoned(stockholm, local_of(2021, 3, 27, 12, 0), 3600), "dur(0,1,0,0)",
                     zoned(stockholm, local_of(2021, 3, 28, 12, 0), 7200)));
    CN_CHECK(adds_to(zoned(stockholm, local_of(2021, 3, 27, 12, 0), 3600), "dur(0,0,86400,0)",
                     zoned(stockholm, local_of(2021, 3, 28, 13, 0), 7200)));
    CN_CHECK(adds_to(zoned(stockholm, local_of(2021, 3, 27, 2, 30), 3600), "dur(0,1,0,0)",
                     zoned(stockholm, local_of(2021, 3, 28, 3, 30), 7200)));
    CN_CHECK(adds_to(zoned(stockholm, local_of(2021, 2, 28, 2, 30), 3600), "dur(1,0,0,0)",
                     zoned(stockholm, local_of(2021, 3, 28, 3, 30), 7200)));
    CN_CHECK(adds_to(zoned(stockholm, local_of(2021, 10, 30, 2, 30), 7200), "dur(0,1,0,0)",
                     zoned(stockholm, local_of(2021, 10, 31, 2, 30), 7200)));
    CN_CHECK(adds_to(zoned(stockholm, local_of(2021, 11, 1, 2, 30), 3600), "dur(0,-1,0,0)",
                     zoned(stockholm, local_of(2021, 10, 31, 2, 30), 3600)));
    CN_CHECK(adds_to(zoned(stockholm, local_of(2021, 9, 30, 2, 30), 7200), "dur(1,1,3600,5)",
                     zoned_at(stockholm, local_of(2021, 10, 31, 2, 30) - 7200 + 3600, 5, 3600)));
    // A zone id the table lacks, or no table.
    val_ref lost = lit("dt(0,0,0,599)");
    val_ref day = lit("dur(0,1,0,0)");
    val_ref out;
    CN_CHECK(val_temporal_add(&lost, &day, zones, &out) == CN_ERR_UNKNOWN_ZONE);
    val_ref paris_now = zoned("Europe/Paris", local_of(2021, 1, 1, 0, 0), 3600);
    CN_CHECK(val_temporal_add(&paris_now, &day, nullptr, &out) == CN_ERR_UNKNOWN_ZONE);
    // The year range still holds.
    val_ref late = zoned("Europe/Paris", local_of(999999999, 12, 31, 12, 0), 3600);
    CN_CHECK(val_temporal_add(&late, &day, zones, &out) == CN_ERR_ARGUMENT);
    // A local datetime in range whose UTC one is past it still takes a time part.
    int64_t last_evening = local_of(999999999, 12, 31, 20, 0);
    CN_CHECK(adds_to(zoned("America/New_York", last_evening, -18000), "dur(0,0,1,0)",
                     zoned("America/New_York", last_evening + 1, -18000)));
    // An offset the zone table no longer gives: a zero duration keeps the instant and takes the zone's offset.
    int64_t winter = local_of(2021, 1, 1, 12, 0);
    CN_CHECK(adds_to(zoned("Europe/Paris", winter, 18000), "dur(0,0,0,0)",
                     zoned_at("Europe/Paris", winter - 18000, 0, 3600)));
}
