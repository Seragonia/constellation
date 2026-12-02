/* The embedded IANA zone table (val_tz_table.py writes it): offsets at an instant, and instants of a local time. */
#include "val_internal.h"

static const uint8_t table_bytes[] = {
#embed "val_tz_table.bin"
};

struct val_tz {
    const uint8_t *bytes;
};

static const struct val_tz embedded = {table_bytes};

/* Past the year range by far, and far from overflow when offsets are added. */
enum : int64_t { SECONDS_MAX = INT64_C(1) << 56 };

enum : uint32_t {
    HEADER_BYTES = 20,
    NAME_BYTES = 8,
    RULE_DATE_BYTES = 12,
    ZONE_BYTES = 20 + 2 * RULE_DATE_BYTES,
    TRANSITION_BYTES = 12,
};

const struct val_tz *val_tz_table(void)
{
    return &embedded;
}

static uint32_t names_count(const struct val_tz *zones)
{
    return val_rd_u32(zones->bytes + 12);
}

static const uint8_t *name_row(const struct val_tz *zones, uint32_t index)
{
    return zones->bytes + HEADER_BYTES + (size_t)NAME_BYTES * index;
}

static cn_slice name_text(const struct val_tz *zones, uint32_t index)
{
    const uint8_t *row = name_row(zones, index);
    return (cn_slice){zones->bytes + val_rd_u32(row), (uint64_t)row[4] | (uint64_t)row[5] << 8};
}

cn_slice val_tz_version(const struct val_tz *zones)
{
    uint64_t len = 0;
    while (len < 8 && zones->bytes[4 + len] != 0) len++;
    return (cn_slice){zones->bytes + 4, len};
}

bool val_tz_find(const struct val_tz *zones, cn_slice name, uint16_t *id)
{
    uint32_t low = 0;
    uint32_t high = names_count(zones);
    *id = 0;
    while (low < high) {
        uint32_t middle = low + (high - low) / 2;
        int order = val_bytes_order(name_text(zones, middle), name);
        if (order == 0) {
            *id = (uint16_t)(middle + 1);
            return true;
        }
        if (order < 0)
            low = middle + 1;
        else
            high = middle;
    }
    return false;
}

bool val_tz_name(const struct val_tz *zones, uint16_t id, cn_slice *name)
{
    *name = (cn_slice){0};
    if (id == 0 || id > names_count(zones)) return false;
    *name = name_text(zones, id - 1u);
    return true;
}

static const uint8_t *zone_row(const struct val_tz *zones, uint16_t id)
{
    const uint8_t *row = name_row(zones, id - 1u);
    uint32_t zone = (uint32_t)row[6] | (uint32_t)row[7] << 8;
    return zones->bytes + HEADER_BYTES + (size_t)NAME_BYTES * names_count(zones) + (size_t)ZONE_BYTES * zone;
}

static int32_t rd_i32(const uint8_t *bytes)
{
    return (int32_t)val_rd_u32(bytes);
}

/* Local seconds of a rule date Mm.w.d in year, week 5 being the last; the generator refuses the Jn and n forms. */
static bool rule_date(const uint8_t *date, int64_t year, int64_t *local)
{
    int64_t days = 0;
    uint32_t month = date[1];
    if (!val_date_from_civil(year, month, 1, &days)) return false;
    int64_t first_weekday = ((days + 4) % 7 + 7) % 7;
    int64_t day = 1 + (date[3] - first_weekday + 7) % 7 + 7 * ((int64_t)date[2] - 1);
    while (day > val_month_days(year, month)) day -= 7;
    *local = (days + day - 1) * 86400 + rd_i32(date + 8);
    return true;
}

/* The rule after the last transition: daylight time between its start (in standard time) and end (in daylight time). */
static int32_t rule_offset(const uint8_t *zone, int64_t utc)
{
    int32_t standard = rd_i32(zone + 12);
    int32_t daylight = rd_i32(zone + 16);
    const uint8_t *start_date = zone + 20;
    if (start_date[0] == 0) return standard;
    int64_t year = 0;
    uint32_t month = 0;
    uint32_t day = 0;
    int64_t start = 0;
    int64_t end = 0;
    val_date_to_civil((utc + standard - ((utc + standard) % 86400 + 86400) % 86400) / 86400, &year, &month, &day);
    if (!rule_date(start_date, year, &start) || !rule_date(start_date + RULE_DATE_BYTES, year, &end)) return standard;
    start -= standard;
    end -= daylight;
    bool in_daylight = start < end ? utc >= start && utc < end : utc < end || utc >= start;
    return in_daylight ? daylight : standard;
}

static int32_t zone_offset(const struct val_tz *zones, const uint8_t *zone, int64_t utc)
{
    uint32_t first = val_rd_u32(zone);
    uint32_t count = val_rd_u32(zone + 4);
    const uint8_t *transitions = zones->bytes + HEADER_BYTES + (size_t)NAME_BYTES * names_count(zones) +
                                 (size_t)ZONE_BYTES * val_rd_u32(zones->bytes + 16) + (size_t)TRANSITION_BYTES * first;
    if (count == 0 || utc >= val_rd_i64(transitions + (size_t)TRANSITION_BYTES * (count - 1)))
        return rule_offset(zone, utc);
    if (utc < val_rd_i64(transitions)) return rd_i32(zone + 8);
    uint32_t low = 0;
    uint32_t high = count - 1;
    // The last transition at or before utc lies in [low, high).
    while (high - low > 1) {
        uint32_t middle = low + (high - low) / 2;
        if (val_rd_i64(transitions + (size_t)TRANSITION_BYTES * middle) <= utc)
            low = middle;
        else
            high = middle;
    }
    return rd_i32(transitions + (size_t)TRANSITION_BYTES * low + 8);
}

cn_status val_tz_offset(const struct val_tz *zones, uint16_t id, int64_t utc_seconds, int32_t *offset)
{
    *offset = 0;
    if (zones == nullptr || id == 0 || id > names_count(zones)) return CN_ERR_UNKNOWN_ZONE;
    if (utc_seconds < -SECONDS_MAX || utc_seconds > SECONDS_MAX) return CN_ERR_ARGUMENT;
    *offset = zone_offset(zones, zone_row(zones, id), utc_seconds);
    return CN_OK;
}

/* Offsets lie within 18 hours, so any transition that touches a local time lies within 18 hours of it. */
cn_status val_tz_local(const struct val_tz *zones, uint16_t id, int64_t local_seconds, int32_t preferred,
                       int64_t *utc_seconds, int32_t *offset)
{
    *utc_seconds = 0;
    *offset = 0;
    if (zones == nullptr || id == 0 || id > names_count(zones)) return CN_ERR_UNKNOWN_ZONE;
    if (local_seconds < -SECONDS_MAX || local_seconds > SECONDS_MAX) return CN_ERR_ARGUMENT;
    const uint8_t *zone = zone_row(zones, id);
    int32_t before = zone_offset(zones, zone, local_seconds - VAL_OFFSET_SECONDS_MAX - 1);
    int32_t after = zone_offset(zones, zone, local_seconds + VAL_OFFSET_SECONDS_MAX);
    bool before_valid = zone_offset(zones, zone, local_seconds - before) == before;
    bool after_valid = zone_offset(zones, zone, local_seconds - after) == after;
    // In an overlap the preferred offset wins, else the earlier one; in a gap the time moves later by its length.
    int32_t chosen = before_valid && (!after_valid || preferred != after) ? before : after;
    *offset = chosen;
    *utc_seconds = local_seconds - (before_valid || after_valid ? chosen : before);
    return CN_OK;
}
