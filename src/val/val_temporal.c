/* Calendar arithmetic, temporal ranges and temporal plus duration. */
#include "val_internal.h"

enum : int64_t {
    YEAR_MAX = 999999999,
    DAY_SECONDS = 86400,
    SECOND_NANOS = 1000000000,
    LOCAL_SECONDS_MIN = VAL_DATE_DAYS_MIN * DAY_SECONDS,
    LOCAL_SECONDS_MAX = (VAL_DATE_DAYS_MAX + 1) * DAY_SECONDS - 1,
};

static int64_t floor_div(int64_t value, int64_t divisor)
{
    int64_t quotient = value / divisor;
    return quotient - (value % divisor < 0);
}

static int64_t floor_mod(int64_t value, int64_t divisor)
{
    int64_t rest = value % divisor;
    return rest < 0 ? rest + divisor : rest;
}

static bool is_leap(int64_t year)
{
    return year % 4 == 0 && (year % 100 != 0 || year % 400 == 0);
}

uint32_t val_month_days(int64_t year, uint32_t month)
{
    static const uint8_t days[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    return month == 2 && is_leap(year) ? 29 : days[month - 1];
}

/* Days from 1970-01-01 by eras of 400 years (H. Hinnant's algorithm); exact for the whole year range. */
bool val_date_from_civil(int64_t year, uint32_t month, uint32_t day, int64_t *days)
{
    *days = 0;
    if (year < -YEAR_MAX || year > YEAR_MAX || month < 1 || month > 12 || day < 1 || day > val_month_days(year, month))
        return false;
    int64_t shifted = month <= 2 ? year - 1 : year;
    int64_t era = floor_div(shifted, 400);
    int64_t year_of_era = shifted - era * 400;
    int64_t day_of_year = (153 * (month > 2 ? month - 3 : month + 9) + 2) / 5 + day - 1;
    int64_t day_of_era = year_of_era * 365 + year_of_era / 4 - year_of_era / 100 + day_of_year;
    *days = era * 146097 + day_of_era - 719468;
    return true;
}

void val_date_to_civil(int64_t days, int64_t *year, uint32_t *month, uint32_t *day)
{
    int64_t shifted = days + 719468;
    int64_t era = floor_div(shifted, 146097);
    int64_t day_of_era = shifted - era * 146097;
    int64_t year_of_era = (day_of_era - day_of_era / 1460 + day_of_era / 36524 - day_of_era / 146096) / 365;
    int64_t day_of_year = day_of_era - (365 * year_of_era + year_of_era / 4 - year_of_era / 100);
    int64_t month_index = (5 * day_of_year + 2) / 153;
    *day = (uint32_t)(day_of_year - (153 * month_index + 2) / 5 + 1);
    *month = (uint32_t)(month_index < 10 ? month_index + 3 : month_index - 9);
    *year = year_of_era + era * 400 + (*month <= 2);
}

static bool days_valid(int64_t days)
{
    return days >= VAL_DATE_DAYS_MIN && days <= VAL_DATE_DAYS_MAX;
}

static bool day_nanos_valid(int64_t nanos)
{
    return nanos >= 0 && nanos < VAL_DAY_NANOS;
}

static bool offset_valid(int32_t offset)
{
    return offset >= -VAL_OFFSET_SECONDS_MAX && offset <= VAL_OFFSET_SECONDS_MAX;
}

static bool local_valid(int64_t seconds, uint32_t nanos)
{
    return seconds >= LOCAL_SECONDS_MIN && seconds <= LOCAL_SECONDS_MAX && nanos < SECOND_NANOS;
}

bool val_temporal_valid(uint8_t tag, const uint8_t *fixed)
{
    int64_t first = val_rd_i64(fixed);
    switch (tag) {
    case FMT_TAG_DATE: return days_valid(first);
    case FMT_TAG_LOCAL_TIME: return day_nanos_valid(first);
    case FMT_TAG_TIME: return day_nanos_valid(first) && offset_valid((int32_t)val_rd_u32(fixed + 8));
    case FMT_TAG_LOCAL_DATETIME: return local_valid(first, val_rd_u32(fixed + 8));
    // The local datetime at the offset must lie in the year range too.
    case FMT_TAG_DATETIME: {
        int32_t offset = (int32_t)val_rd_u32(fixed + 12);
        return offset_valid(offset) && first >= LOCAL_SECONDS_MIN - VAL_OFFSET_SECONDS_MAX &&
               first <= LOCAL_SECONDS_MAX + VAL_OFFSET_SECONDS_MAX &&
               local_valid(first + offset, val_rd_u32(fixed + 8));
    }
    case FMT_TAG_DURATION: {
        int32_t nanos = (int32_t)val_rd_u32(fixed + 24);
        return nanos >= 0 && nanos < SECOND_NANOS;
    }
    default: return false;
    }
}

struct duration {
    int64_t months;
    int64_t days;
    int64_t seconds;
    int64_t nanos;
};

/* Adds months on the calendar, the day kept or clamped to the last day of the new month. */
static bool add_months(int64_t *days, int64_t months)
{
    int64_t year = 0;
    uint32_t month = 0;
    uint32_t day = 0;
    int64_t total = 0;
    if (months == 0) return true;
    val_date_to_civil(*days, &year, &month, &day);
    if (ckd_add(&total, year * 12 + (month - 1), months)) return false;
    int64_t new_year = floor_div(total, 12);
    if (new_year < -YEAR_MAX || new_year > YEAR_MAX) return false;
    uint32_t new_month = (uint32_t)floor_mod(total, 12) + 1;
    uint32_t last = val_month_days(new_year, new_month);
    return val_date_from_civil(new_year, new_month, day < last ? day : last, days);
}

/* Whole days of the time part, rounded toward zero: nanoseconds lie in [0, 10^9), so a negative part with a fraction
 * is one second short of its magnitude. */
static int64_t time_part_days(const struct duration *dur)
{
    if (dur->seconds >= 0) return dur->seconds / DAY_SECONDS;
    uint64_t magnitude = dur->nanos == 0 ? 0 - (uint64_t)dur->seconds : (uint64_t)(-(dur->seconds + 1));
    return -(int64_t)(magnitude / DAY_SECONDS);
}

/* A date and nanoseconds of day plus the duration's months, days and time part. */
static bool date_time_add(int64_t *days, int64_t *day_nanos, const struct duration *dur)
{
    int64_t total = *day_nanos + floor_mod(dur->seconds, DAY_SECONDS) * SECOND_NANOS + dur->nanos;
    int64_t carry = floor_div(dur->seconds, DAY_SECONDS) + total / VAL_DAY_NANOS;
    *day_nanos = total % VAL_DAY_NANOS;
    return add_months(days, dur->months) && !ckd_add(days, *days, dur->days) && !ckd_add(days, *days, carry) &&
           days_valid(*days);
}

static int64_t wrap_day(int64_t day_nanos, const struct duration *dur)
{
    return (day_nanos + floor_mod(dur->seconds, DAY_SECONDS) * SECOND_NANOS + dur->nanos) % VAL_DAY_NANOS;
}

static void put_i64(uint8_t *raw, int64_t value)
{
    for (uint32_t i = 0; i < 8; i++) raw[i] = (uint8_t)((uint64_t)value >> (8 * i));
}

static void put_u32(uint8_t *raw, uint32_t value)
{
    for (uint32_t i = 0; i < 4; i++) raw[i] = (uint8_t)(value >> (8 * i));
}

static cn_status local_add(int64_t seconds, uint32_t nanos, const struct duration *dur, int64_t *out_seconds,
                           uint32_t *out_nanos)
{
    int64_t days = floor_div(seconds, DAY_SECONDS);
    int64_t day_nanos = floor_mod(seconds, DAY_SECONDS) * SECOND_NANOS + nanos;
    if (!date_time_add(&days, &day_nanos, dur)) return CN_ERR_ARGUMENT;
    *out_seconds = days * DAY_SECONDS + day_nanos / SECOND_NANOS;
    *out_nanos = (uint32_t)(day_nanos % SECOND_NANOS);
    return CN_OK;
}

/* One calendar step (months or days) of a zoned datetime: the local time moves, then the zone resolves it. A zero
 * step keeps the instant, as java.time's plusMonths(0) does, also when the zone table changed since the value was
 * written. */
static cn_status zoned_step(const struct val_tz *zones, uint16_t zone, const struct duration *step, int64_t *utc,
                            uint32_t nanos, int32_t *offset)
{
    int64_t local = 0;
    uint32_t local_nanos = 0;
    if (step->months == 0 && step->days == 0) return CN_OK;
    CN_TRY(local_add(*utc + *offset, nanos, step, &local, &local_nanos));
    return val_tz_local(zones, zone, local, *offset, utc, offset);
}

static cn_status zoned_add(const uint8_t *raw, const struct duration *amount, const struct val_tz *zones,
                           uint8_t *result)
{
    uint16_t zone = (uint16_t)(raw[16] | raw[17] << 8);
    int64_t utc = val_rd_i64(raw);
    uint32_t nanos = val_rd_u32(raw + 8);
    int32_t offset = (int32_t)val_rd_u32(raw + 12);
    CN_TRY(zoned_step(zones, zone, &(struct duration){.months = amount->months}, &utc, nanos, &offset));
    CN_TRY(zoned_step(zones, zone, &(struct duration){.days = amount->days}, &utc, nanos, &offset));
    // The time part moves the instant; the UTC datetime may lie past the year range where the local one does not.
    int64_t sum = (int64_t)nanos + amount->nanos;
    if (ckd_add(&utc, utc, amount->seconds) || ckd_add(&utc, utc, sum / SECOND_NANOS)) return CN_ERR_ARGUMENT;
    nanos = (uint32_t)(sum % SECOND_NANOS);
    CN_TRY(val_tz_offset(zones, zone, utc, &offset));
    put_i64(result, utc);
    put_u32(result + 8, nanos);
    put_u32(result + 12, (uint32_t)offset);
    return val_temporal_valid(FMT_TAG_DATETIME, result) ? CN_OK : CN_ERR_ARGUMENT;
}

cn_status val_temporal_add(const val_ref *temporal, const val_ref *dur, const struct val_tz *zones, val_ref *out)
{
    *out = (val_ref){0};
    if (dur->tag != FMT_TAG_DURATION) return CN_ERR_TYPE;
    const uint8_t *raw = temporal->u.raw;
    struct duration amount = {val_rd_i64(dur->u.raw), val_rd_i64(dur->u.raw + 8), val_rd_i64(dur->u.raw + 16),
                              (int32_t)val_rd_u32(dur->u.raw + 24)};
    val_ref result = *temporal;
    int64_t days = val_rd_i64(raw);
    int64_t seconds = 0;
    uint32_t nanos = 0;
    switch (temporal->tag) {
    case FMT_TAG_DATE:
        if (!add_months(&days, amount.months) || ckd_add(&days, days, amount.days) ||
            ckd_add(&days, days, time_part_days(&amount)) || !days_valid(days))
            return CN_ERR_ARGUMENT;
        put_i64(result.u.raw, days);
        break;
    case FMT_TAG_LOCAL_TIME:
    case FMT_TAG_TIME: put_i64(result.u.raw, wrap_day(val_rd_i64(raw), &amount)); break;
    case FMT_TAG_LOCAL_DATETIME:
        CN_TRY(local_add(val_rd_i64(raw), val_rd_u32(raw + 8), &amount, &seconds, &nanos));
        put_i64(result.u.raw, seconds);
        put_u32(result.u.raw + 8, nanos);
        break;
    // Offset only: the arithmetic runs on the local datetime and the offset stays.
    case FMT_TAG_DATETIME: {
        int32_t offset = (int32_t)val_rd_u32(raw + 12);
        if (raw[16] != 0 || raw[17] != 0) {
            CN_TRY(zoned_add(raw, &amount, zones, result.u.raw));
            break;
        }
        CN_TRY(local_add(val_rd_i64(raw) + offset, val_rd_u32(raw + 8), &amount, &seconds, &nanos));
        put_i64(result.u.raw, seconds - offset);
        put_u32(result.u.raw + 8, nanos);
        break;
    }
    default: return CN_ERR_TYPE;
    }
    *out = result;
    return CN_OK;
}
