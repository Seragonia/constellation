#include "exec_internal.h"

/* openCypher's temporal functions: constructors from text, maps, other temporals and the clock, truncation, epoch forms
 * and durations, and the field access and arithmetic that the evaluator calls. Calendar math uses integers. A duration
 * with fractions is summed exactly in 256-bit totals of 2^-64 nanoseconds before it is split into months, days, seconds
 * and nanoseconds. */

enum : uint32_t {
    CY = 1u << 1 | 1u << 2, /* openCypher and GQL */
    T_INT = 1u << FMT_TAG_INTEGER,
    T_NUM = 1u << FMT_TAG_INTEGER | 1u << FMT_TAG_FLOAT,
    T_STR = 1u << FMT_TAG_STRING,
    T_MAP = 1u << FMT_TAG_MAP,
    T_NULL = 1u << FMT_TAG_NULL,
    T_DATE = 1u << FMT_TAG_DATE,
    T_LTIME = 1u << FMT_TAG_LOCAL_TIME,
    T_TIME = 1u << FMT_TAG_TIME,
    T_LDT = 1u << FMT_TAG_LOCAL_DATETIME,
    T_DT = 1u << FMT_TAG_DATETIME,
    T_DUR = 1u << FMT_TAG_DURATION,
    T_TEMPORAL = T_DATE | T_LTIME | T_TIME | T_LDT | T_DT,
    WIDE_LIMBS = 4,
};

enum : int64_t {
    YEAR_MAX = 999999999,
    DAY_SECONDS = 86400,
    SECOND_NANOS = 1000000000,
    HOUR_NANOS = 3600000000000,
    MINUTE_NANOS = 60000000000,
    /* Instants beyond this many seconds lie outside the year range in every zone. */
    INSTANT_MAX = (VAL_DATE_DAYS_MAX + 2) * DAY_SECONDS,
    NO_OFFSET = INT32_MIN,
};

/* Nanoseconds per unit of each part of a duration; one month is 30.436875 days. */
enum : uint64_t {
    MONTH_NS = 2629746000000000,
    DAY_NS = 86400000000000,
    HOUR_NS = 3600000000000,
    MINUTE_NS = 60000000000,
    SECOND_NS = 1000000000,
};

static uint64_t magnitude(int64_t value)
{
    return value < 0 ? 0 - (uint64_t)value : (uint64_t)value;
}

static uint32_t bit(uint32_t field)
{
    return 1u << field;
}

static bool is_temporal(uint8_t tag)
{
    return tag < 32 && (T_TEMPORAL & 1u << tag) != 0;
}

static bool has_date_tag(uint8_t tag)
{
    return tag == FMT_TAG_DATE || tag == FMT_TAG_LOCAL_DATETIME || tag == FMT_TAG_DATETIME;
}

/* ASCII letters compared without case. */
static bool name_is(cn_slice text, const char *name)
{
    size_t len = strlen(name);
    if (text.len != len) return false;
    for (size_t i = 0; i < len; i++) {
        uint8_t left = text.ptr[i], right = (uint8_t)name[i];
        if ((left | 0x20) != (right | 0x20) || ((left | 0x20) < 'a') != ((right | 0x20) < 'a')) return false;
    }
    return true;
}

static int64_t get64(const uint8_t *raw)
{
    return (int64_t)base_le64(raw);
}

static void put64(uint8_t *raw, int64_t value)
{
    base_put_le64(raw, (uint64_t)value);
}

/* Errors */

static cn_status range_error(struct exec_ctx *ctx)
{
    return exec_error(ctx, CN_ERR_ARGUMENT, EXEC_DETAIL_TEMPORAL_RANGE, nullptr, 0);
}

static cn_status operand_error(struct exec_ctx *ctx)
{
    return exec_error(ctx, CN_ERR_TYPE, EXEC_DETAIL_OPERAND_TYPE, nullptr, 0);
}

/* Turns a val status into the statement's error: a result out of range, or a zone id that the table lacks. */
static cn_status val_failed(struct exec_ctx *ctx, cn_status status)
{
    if (status == CN_ERR_ARGUMENT) return range_error(ctx);
    if (status == CN_ERR_UNKNOWN_ZONE) return exec_error(ctx, status, EXEC_DETAIL_UNKNOWN_ZONE, nullptr, 0);
    if (status == CN_ERR_TYPE) return operand_error(ctx);
    return status;
}

/* Calendar */

static bool leap(int64_t year)
{
    return year % 4 == 0 && (year % 100 != 0 || year % 400 == 0);
}

static int64_t month_days(int64_t year, int64_t month)
{
    static const uint8_t days[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    return month == 2 && leap(year) ? 29 : days[month - 1];
}

/* Days since 1970-01-01, without the year range check that val_date_from_civil makes (H. Hinnant's algorithm). */
static int64_t civil(int64_t year, int64_t month, int64_t day)
{
    int64_t shifted = month <= 2 ? year - 1 : year;
    int64_t era = base_floor_div(shifted, 400);
    int64_t year_of_era = shifted - era * 400;
    int64_t day_of_year = (153 * (month > 2 ? month - 3 : month + 9) + 2) / 5 + day - 1;
    return era * 146097 + year_of_era * 365 + year_of_era / 4 - year_of_era / 100 + day_of_year - 719468;
}

struct ymd {
    int64_t year;
    int64_t month;
    int64_t day;
};

static struct ymd ymd_of(int64_t days)
{
    int64_t year = 0;
    uint32_t month = 0, day = 0;
    val_date_to_civil(days, &year, &month, &day);
    return (struct ymd){year, month, day};
}

static int64_t weekday(int64_t days)
{
    return base_floor_mod(days + 3, 7) + 1;
}

/* The Monday of ISO week 1: the week holding January 4. */
static int64_t week_one(int64_t year)
{
    int64_t jan4 = civil(year, 1, 4);
    return jan4 - weekday(jan4) + 1;
}

static int64_t week_year(int64_t days)
{
    int64_t year = ymd_of(days).year;
    if (days >= week_one(year + 1)) return year + 1;
    if (days < week_one(year)) return year - 1;
    return year;
}

/* Points in time */

struct zone {
    int32_t offset; /* seconds east of UTC; a named zone's once placed */
    uint16_t id;    /* a named zone, 0 for an offset only */
};

/* A temporal broken down into its local date in days since 1970-01-01, its local time of day and its zone. */
struct point {
    int64_t days;
    int64_t nanos;
    struct zone zone;
    bool has_date;
    bool has_time;
    bool has_zone;
};

static const struct val_tz *zones_of(const struct exec_ctx *ctx)
{
    return ctx->vals != nullptr && ctx->vals->zones != nullptr ? ctx->vals->zones : val_tz_table();
}

static struct zone default_zone(const struct exec_ctx *ctx)
{
    return (struct zone){ctx->clock_offset_s, ctx->clock_zone};
}

static void set_local(struct point *point, int64_t seconds, int64_t frac)
{
    point->days = base_floor_div(seconds, DAY_SECONDS);
    point->nanos = base_floor_mod(seconds, DAY_SECONDS) * SECOND_NANOS + frac;
    point->has_date = true;
    point->has_time = true;
}

static int64_t local_seconds(const struct point *point)
{
    return point->days * DAY_SECONDS + point->nanos / SECOND_NANOS;
}

static struct point decode(const val_ref *value)
{
    struct point point = {0};
    const uint8_t *raw = value->u.raw;
    switch (value->tag) {
    case FMT_TAG_DATE:
        point.days = get64(raw);
        point.has_date = true;
        break;
    case FMT_TAG_TIME:
        point.zone.offset = (int32_t)base_le32(raw + 8);
        point.has_zone = true;
        [[fallthrough]];
    case FMT_TAG_LOCAL_TIME:
        point.nanos = get64(raw);
        point.has_time = true;
        break;
    case FMT_TAG_DATETIME:
        point.zone = (struct zone){(int32_t)base_le32(raw + 12), (uint16_t)(raw[16] | raw[17] << 8)};
        point.has_zone = true;
        set_local(&point, get64(raw) + point.zone.offset, base_le32(raw + 8));
        break;
    case FMT_TAG_LOCAL_DATETIME: set_local(&point, get64(raw), base_le32(raw + 8)); break;
    default: break;
    }
    return point;
}

static cn_status encode(struct exec_ctx *ctx, uint8_t tag, const struct point *point, val_ref *out)
{
    val_ref value = {.tag = tag};
    uint8_t *raw = value.u.raw;
    if (has_date_tag(tag) && (point->days < VAL_DATE_DAYS_MIN || point->days > VAL_DATE_DAYS_MAX))
        return range_error(ctx);
    int64_t seconds = local_seconds(point);
    uint32_t frac = (uint32_t)(point->nanos % SECOND_NANOS);
    switch (tag) {
    case FMT_TAG_DATE: put64(raw, point->days); break;
    case FMT_TAG_TIME:
        base_put_le32(raw + 8, (uint32_t)point->zone.offset);
        put64(raw, point->nanos);
        break;
    case FMT_TAG_LOCAL_TIME: put64(raw, point->nanos); break;
    case FMT_TAG_DATETIME:
        put64(raw, seconds - point->zone.offset);
        base_put_le32(raw + 8, frac);
        base_put_le32(raw + 12, (uint32_t)point->zone.offset);
        raw[16] = (uint8_t)point->zone.id;
        raw[17] = (uint8_t)(point->zone.id >> 8);
        break;
    case FMT_TAG_LOCAL_DATETIME:
        put64(raw, seconds);
        base_put_le32(raw + 8, frac);
        break;
    default: return CN_ERR_INTERNAL;
    }
    *out = value;
    return CN_OK;
}

/* Places the local time in a zone. A named zone gives the offset it has at that time, and a time in a gap is moved
 * later, as val_tz_local does. */
static cn_status place(struct exec_ctx *ctx, struct point *point, struct zone zone, int32_t preferred)
{
    point->zone = zone;
    point->has_zone = true;
    if (zone.id == 0) return CN_OK;
    int64_t utc = 0, frac = point->nanos % SECOND_NANOS;
    cn_status status = val_tz_local(zones_of(ctx), zone.id, local_seconds(point), preferred, &utc, &point->zone.offset);
    if (status != CN_OK) return val_failed(ctx, status);
    set_local(point, utc + point->zone.offset, frac);
    return CN_OK;
}

/* The same instant in another zone. */
static cn_status move_zone(struct exec_ctx *ctx, struct point *point, struct zone zone)
{
    int64_t utc = local_seconds(point) - point->zone.offset, frac = point->nanos % SECOND_NANOS;
    if (zone.id != 0) {
        cn_status status = val_tz_offset(zones_of(ctx), zone.id, utc, &zone.offset);
        if (status != CN_OK) return val_failed(ctx, status);
    }
    point->zone = zone;
    point->has_zone = true;
    set_local(point, utc + zone.offset, frac);
    return CN_OK;
}

/* An instant as a value of type tag, as seen in zone. */
static cn_status instant_value(struct exec_ctx *ctx, uint8_t tag, int64_t utc, int64_t frac, struct zone zone,
                               val_ref *out)
{
    if (utc < -INSTANT_MAX || utc > INSTANT_MAX) return range_error(ctx);
    if (zone.id != 0) {
        cn_status status = val_tz_offset(zones_of(ctx), zone.id, utc, &zone.offset);
        if (status != CN_OK) return val_failed(ctx, status);
    }
    struct point point = {.zone = zone, .has_zone = true};
    set_local(&point, utc + zone.offset, frac);
    return encode(ctx, tag, &point, out);
}

static cn_status clock_value(struct exec_ctx *ctx, uint8_t tag, struct zone zone, bool realtime, val_ref *out)
{
    int64_t nanos = realtime ? (int64_t)os_now_wall_ns() : ctx->clock_utc_ns;
    return instant_value(ctx, tag, base_floor_div(nanos, SECOND_NANOS), base_floor_mod(nanos, SECOND_NANOS), zone, out);
}

/* Text */

struct scan {
    const uint8_t *cur;
    const uint8_t *end;
};

static bool at(const struct scan *scan, char want)
{
    return scan->cur < scan->end && *scan->cur == (uint8_t)want;
}

static bool take(struct scan *scan, char want)
{
    if (!at(scan, want)) return false;
    scan->cur++;
    return true;
}

static uint32_t digit_run(const struct scan *scan)
{
    uint32_t len = 0;
    while (scan->cur + len < scan->end && scan->cur[len] >= '0' && scan->cur[len] <= '9') len++;
    return len;
}

/* len digits the caller has seen. */
static int64_t digits(struct scan *scan, uint32_t len)
{
    int64_t value = 0;
    for (uint32_t i = 0; i < len; i++) value = value * 10 + (*scan->cur++ - '0');
    return value;
}

static bool two(struct scan *scan, int64_t *value)
{
    if (digit_run(scan) < 2) return false;
    *value = digits(scan, 2);
    return true;
}

/* Z, or +hh, +hhmm, +hh:mm, +hhmmss and +hh:mm:ss up to 18 hours; -00:00 is UTC. */
static bool scan_offset(struct scan *scan, int32_t *offset)
{
    int64_t hours = 0, minutes = 0, seconds = 0;
    if (take(scan, 'Z')) {
        *offset = 0;
        return true;
    }
    bool neg = at(scan, '-');
    if ((!take(scan, '+') && !take(scan, '-')) || !two(scan, &hours)) return false;
    bool ext = take(scan, ':');
    if (ext || digit_run(scan) >= 2) {
        if (!two(scan, &minutes)) return false;
        if ((ext ? take(scan, ':') : digit_run(scan) >= 2) && !two(scan, &seconds)) return false;
    }
    int64_t total = hours * 3600 + minutes * 60 + seconds;
    if (minutes > 59 || seconds > 59 || total > VAL_OFFSET_SECONDS_MAX) return false;
    *offset = (int32_t)(neg ? -total : total);
    return true;
}

/* A timezone argument: an offset, or a zone name from the embedded table. */
static cn_status zone_of_text(struct exec_ctx *ctx, const val_ref *value, struct zone *zone)
{
    *zone = (struct zone){0};
    if (fn_tag(value) != FMT_TAG_STRING) return fn_type_error(ctx);
    if (value->tag != FMT_TAG_STRING) return exec_error(ctx, CN_ERR_ARGUMENT, EXEC_DETAIL_UNKNOWN_ZONE, nullptr, 0);
    struct scan scan = {value->u.s.ptr, value->u.s.ptr + value->u.s.len};
    if (at(&scan, '+') || at(&scan, '-') || (value->u.s.len == 1 && at(&scan, 'Z'))) {
        if (scan_offset(&scan, &zone->offset) && scan.cur == scan.end) return CN_OK;
        return fn_value_error(ctx);
    }
    if (val_tz_find(zones_of(ctx), value->u.s, &zone->id)) return CN_OK;
    return exec_error(ctx, CN_ERR_ARGUMENT, EXEC_DETAIL_UNKNOWN_ZONE, &value->u.s, 1);
}

/* Construction */

enum field : uint8_t {
    F_YEAR,
    F_QUARTER,
    F_MONTH,
    F_WEEK,
    F_DAY,
    F_ORDINAL_DAY,
    F_DAY_OF_QUARTER,
    F_DAY_OF_WEEK,
    F_HOUR,
    F_MINUTE,
    F_SECOND,
    F_MILLISECOND,
    F_MICROSECOND,
    F_NANOSECOND,
    F_EPOCH_SECONDS,
    F_EPOCH_MILLIS,
    F_COUNT,
    K_TIMEZONE = F_COUNT,
    K_DATE,
    K_TIME,
    K_DATETIME,
};

enum : uint32_t {
    G_DATE = (1u << F_HOUR) - 1,
    G_TIME = (1u << F_EPOCH_SECONDS) - (1u << F_HOUR),
    G_SUB = (1u << F_EPOCH_SECONDS) - (1u << F_MILLISECOND),
    G_EPOCH = (1u << F_COUNT) - (1u << F_EPOCH_SECONDS),
};

struct key_name {
    const char *name;
    uint8_t key;
};

static const struct key_name map_keys[] = {
    {"year", F_YEAR},
    {"quarter", F_QUARTER},
    {"month", F_MONTH},
    {"week", F_WEEK},
    {"day", F_DAY},
    {"ordinalDay", F_ORDINAL_DAY},
    {"dayOfQuarter", F_DAY_OF_QUARTER},
    {"dayOfWeek", F_DAY_OF_WEEK},
    {"weekDay", F_DAY_OF_WEEK},
    {"hour", F_HOUR},
    {"minute", F_MINUTE},
    {"second", F_SECOND},
    {"millisecond", F_MILLISECOND},
    {"microsecond", F_MICROSECOND},
    {"nanosecond", F_NANOSECOND},
    {"epochSeconds", F_EPOCH_SECONDS},
    {"epochMillis", F_EPOCH_MILLIS},
    {"timezone", K_TIMEZONE},
    {"date", K_DATE},
    {"time", K_TIME},
    {"datetime", K_DATETIME},
};

/* What a constructor or truncation builds from: the base parts that its sources give, the fields that override them,
 * and the zone named by a timezone key or by the text. */
struct build {
    int64_t field[F_COUNT];
    uint32_t given;
    uint8_t sources; /* bit per K_DATE, K_TIME, K_DATETIME */
    bool tz_given;
    bool convert;           /* a constructor moves the instant into tz; truncation and text set tz on the local time */
    bool text_offset_given; /* text with both an offset and a zone name: the zone must have that offset */
    int32_t text_offset;
    struct zone tz;
    struct point base;
    val_ref source[3];
};

static void set_field(struct build *build, uint32_t field, int64_t value)
{
    build->field[field] = value;
    build->given |= bit(field);
}

static cn_status for_each_entry(struct exec_ctx *ctx, const val_ref *map, void *state,
                                cn_status (*entry)(struct exec_ctx *, void *, const val_ref *, const val_ref *))
{
    struct fn_iter iter;
    val_ref key, value;
    cn_status status = fn_iter_open(&iter, ctx, map);
    if (status == CN_ERR_TYPE) return fn_type_error(ctx);
    while (status == CN_OK && (status = fn_iter_next(&iter, &key, &value)) == CN_OK)
        status = fn_is_null(&value) ? CN_OK : entry(ctx, state, &key, &value);
    fn_iter_close(&iter);
    return status == CN_EOF ? CN_OK : status;
}

static cn_status map_entry(struct exec_ctx *ctx, void *state, const val_ref *key, const val_ref *value)
{
    struct build *build = state;
    uint32_t which = UINT32_MAX;
    for (size_t i = 0; i < sizeof map_keys / sizeof map_keys[0]; i++)
        if (name_is(key->u.s, map_keys[i].name)) which = map_keys[i].key;
    if (which == UINT32_MAX) return fn_value_error(ctx);
    if (which < F_COUNT) {
        if (value->tag != FMT_TAG_INTEGER) return fn_type_error(ctx);
        set_field(build, which, value->u.i);
        return CN_OK;
    }
    if (which == K_TIMEZONE) {
        build->tz_given = true;
        return zone_of_text(ctx, value, &build->tz);
    }
    if (!is_temporal(value->tag)) return fn_type_error(ctx);
    build->source[which - K_DATE] = *value;
    build->sources |= (uint8_t)bit(which - K_DATE);
    return CN_OK;
}

/* date takes the date of a source, time takes its time and zone, and datetime takes all three. */
static cn_status apply_sources(struct exec_ctx *ctx, struct build *build)
{
    enum : uint8_t { S_DATE = 1, S_TIME = 2, S_DATETIME = 4 };
    if ((build->sources & S_DATETIME) && (build->sources & (S_DATE | S_TIME))) return fn_value_error(ctx);
    if (build->sources & S_DATETIME) {
        struct point point = decode(&build->source[2]);
        if (!point.has_date) return fn_type_error(ctx);
        build->base = point;
    }
    if (build->sources & S_DATE) {
        struct point point = decode(&build->source[0]);
        if (!point.has_date) return fn_type_error(ctx);
        build->base.days = point.days;
        build->base.has_date = true;
    }
    if (build->sources & S_TIME) {
        struct point point = decode(&build->source[1]);
        if (!point.has_time) return fn_type_error(ctx);
        build->base.nanos = point.nanos;
        build->base.has_time = true;
        build->base.zone = point.zone;
        build->base.has_zone = point.has_zone;
    }
    return CN_OK;
}

/* The date given by the fields over the base date. The fields take one form: calendar, week, ordinal or quarter; in the
 * week form, the year is the week year. A part may be left out only when the base gives it or no smaller part is given.
 * A day that comes from the base is clamped to the month. */
static cn_status resolve_date(struct exec_ctx *ctx, const struct build *build, int64_t *days)
{
    uint32_t given = build->given;
    const int64_t *field = build->field;
    bool base = build->base.has_date;
    struct ymd from = base ? ymd_of(build->base.days) : (struct ymd){0};
    bool week_form = given & (bit(F_WEEK) | bit(F_DAY_OF_WEEK));
    bool ordinal_form = given & bit(F_ORDINAL_DAY);
    bool quarter_form = given & (bit(F_QUARTER) | bit(F_DAY_OF_QUARTER));
    bool month_form = given & (bit(F_MONTH) | bit(F_DAY));
    if ((int)week_form + (int)ordinal_form + (int)quarter_form + (int)month_form > 1) return fn_value_error(ctx);
    if (!base && !(given & bit(F_YEAR))) return fn_value_error(ctx);
    int64_t year = (given & bit(F_YEAR)) ? field[F_YEAR] : week_form ? week_year(build->base.days) : from.year;
    if (year < -YEAR_MAX || year > YEAR_MAX) return range_error(ctx);
    if (week_form) {
        if (!base && !(given & bit(F_WEEK))) return fn_value_error(ctx);
        int64_t week =
            (given & bit(F_WEEK)) ? field[F_WEEK] : (build->base.days - week_one(week_year(build->base.days))) / 7 + 1;
        int64_t dow = (given & bit(F_DAY_OF_WEEK)) ? field[F_DAY_OF_WEEK] : base ? weekday(build->base.days) : 1;
        if (week < 1 || week > (week_one(year + 1) - week_one(year)) / 7 || dow < 1 || dow > 7)
            return fn_value_error(ctx);
        *days = week_one(year) + (week - 1) * 7 + dow - 1;
    } else if (ordinal_form) {
        int64_t ordinal = field[F_ORDINAL_DAY];
        if (ordinal < 1 || ordinal > (leap(year) ? 366 : 365)) return fn_value_error(ctx);
        *days = civil(year, 1, 1) + ordinal - 1;
    } else if (quarter_form) {
        if (!base && !(given & bit(F_QUARTER))) return fn_value_error(ctx);
        int64_t quarter = (given & bit(F_QUARTER)) ? field[F_QUARTER] : (from.month - 1) / 3 + 1;
        if (quarter < 1 || quarter > 4) return fn_value_error(ctx);
        int64_t first = civil(year, quarter * 3 - 2, 1);
        int64_t next = quarter == 4 ? civil(year + 1, 1, 1) : civil(year, quarter * 3 + 1, 1);
        int64_t month = quarter * 3 - 2 + (from.month + 2) % 3;
        if (given & bit(F_DAY_OF_QUARTER)) {
            int64_t ordinal = field[F_DAY_OF_QUARTER];
            if (ordinal < 1 || ordinal > next - first) return fn_value_error(ctx);
            *days = first + ordinal - 1;
        } else {
            /* the month in the quarter and the day are kept, as java.time's QUARTER_OF_YEAR does */
            *days = base ? civil(year, month, from.day < month_days(year, month) ? from.day : month_days(year, month))
                         : first;
        }
    } else {
        if (!base && !(given & bit(F_MONTH)) && (given & bit(F_DAY))) return fn_value_error(ctx);
        int64_t month = (given & bit(F_MONTH)) ? field[F_MONTH] : base ? from.month : 1;
        if (month < 1 || month > 12) return fn_value_error(ctx);
        int64_t last = month_days(year, month);
        int64_t day = (given & bit(F_DAY)) ? field[F_DAY] : base ? (from.day < last ? from.day : last) : 1;
        if (day < 1 || day > last) return fn_value_error(ctx);
        *days = civil(year, month, day);
    }
    return CN_OK;
}

/* millisecond, microsecond and nanosecond add up; each must be below 1,000 when a larger one is given. */
static cn_status sub_second(struct exec_ctx *ctx, uint32_t given, const int64_t *field, int64_t *frac)
{
    bool milli = given & bit(F_MILLISECOND), micro = given & bit(F_MICROSECOND);
    int64_t millis = milli ? field[F_MILLISECOND] : 0;
    int64_t micros = micro ? field[F_MICROSECOND] : 0;
    int64_t nanos = (given & bit(F_NANOSECOND)) ? field[F_NANOSECOND] : 0;
    int64_t micros_max = milli ? 1000 : 1000000;
    int64_t nanos_max = micro ? 1000 : milli ? 1000000 : SECOND_NANOS;
    if (millis < 0 || millis >= 1000 || micros < 0 || micros >= micros_max || nanos < 0 || nanos >= nanos_max)
        return fn_value_error(ctx);
    *frac = millis * 1000000 + micros * 1000 + nanos;
    return CN_OK;
}

static cn_status resolve_time(struct exec_ctx *ctx, const struct build *build, int64_t *nanos)
{
    uint32_t given = build->given;
    const int64_t *field = build->field;
    int64_t from = build->base.has_time ? build->base.nanos : 0;
    if (!build->base.has_time && (((given & (bit(F_MINUTE) | bit(F_SECOND) | G_SUB)) && !(given & bit(F_HOUR))) ||
                                  ((given & (bit(F_SECOND) | G_SUB)) && !(given & bit(F_MINUTE))) ||
                                  ((given & G_SUB) && !(given & bit(F_SECOND)))))
        return fn_value_error(ctx);
    int64_t hour = (given & bit(F_HOUR)) ? field[F_HOUR] : from / HOUR_NANOS;
    int64_t minute = (given & bit(F_MINUTE)) ? field[F_MINUTE] : from / MINUTE_NANOS % 60;
    int64_t second = (given & bit(F_SECOND)) ? field[F_SECOND] : from / SECOND_NANOS % 60;
    int64_t frac = from % SECOND_NANOS;
    if (given & G_SUB) CN_TRY(sub_second(ctx, given, field, &frac));
    if (hour < 0 || hour > 23 || minute < 0 || minute > 59 || second < 0 || second > 59) return fn_value_error(ctx);
    *nanos = hour * HOUR_NANOS + minute * MINUTE_NANOS + second * SECOND_NANOS + frac;
    return CN_OK;
}

/* A named zone gives a time the offset that the zone has on the base date, or at the statement's clock when there is no
 * base date. */
static cn_status time_offset(struct exec_ctx *ctx, const struct build *build, int64_t nanos, struct zone zone,
                             int32_t *offset)
{
    int64_t utc = 0;
    cn_status status = CN_OK;
    *offset = zone.offset;
    if (zone.id == 0) return CN_OK;
    if (build->base.has_date)
        status = val_tz_local(zones_of(ctx), zone.id, build->base.days * DAY_SECONDS + nanos / SECOND_NANOS,
                              (int32_t)NO_OFFSET, &utc, offset);
    else
        status = val_tz_offset(zones_of(ctx), zone.id, base_floor_div(ctx->clock_utc_ns, SECOND_NANOS), offset);
    return status == CN_OK ? CN_OK : val_failed(ctx, status);
}

/* A zoned source keeps its zone, and the offset of a named zone is taken at the new local time. A timezone key then
 * moves the instant (constructors) or replaces the zone (truncation). Without a zoned source, the zone is the one of
 * the key or the default one. */
static cn_status zone_datetime(struct exec_ctx *ctx, const struct build *build, struct point *point)
{
    if (build->base.has_zone && (build->convert || !build->tz_given)) {
        CN_TRY(place(ctx, point, build->base.zone, build->base.zone.offset));
        return build->tz_given ? move_zone(ctx, point, build->tz) : CN_OK;
    }
    struct zone zone = build->tz_given ? build->tz : default_zone(ctx);
    int32_t preferred = build->text_offset_given ? build->text_offset
                        : build->base.has_zone   ? build->base.zone.offset
                                                 : (int32_t)NO_OFFSET;
    CN_TRY(place(ctx, point, zone, preferred));
    if (build->text_offset_given && point->zone.offset != build->text_offset) return fn_value_error(ctx);
    return CN_OK;
}

static cn_status zone_time(struct exec_ctx *ctx, const struct build *build, struct point *point)
{
    struct zone zone = build->tz_given ? build->tz : default_zone(ctx);
    point->zone.id = 0;
    if (build->base.has_zone && (build->convert || !build->tz_given)) {
        int32_t offset = build->base.zone.offset;
        point->zone.offset = offset;
        if (!build->tz_given) return CN_OK;
        CN_TRY(time_offset(ctx, build, point->nanos, zone, &point->zone.offset));
        point->nanos =
            base_floor_mod(point->nanos + (int64_t)(point->zone.offset - offset) * SECOND_NANOS, VAL_DAY_NANOS);
        return CN_OK;
    }
    return time_offset(ctx, build, point->nanos, zone, &point->zone.offset);
}

static cn_status finish(struct exec_ctx *ctx, const struct build *build, uint8_t tag, val_ref *out)
{
    bool dated = has_date_tag(tag), timed = tag != FMT_TAG_DATE;
    bool zoned = tag == FMT_TAG_TIME || tag == FMT_TAG_DATETIME;
    if ((!dated && (build->given & G_DATE)) || (!timed && (build->given & G_TIME)) || (!zoned && build->tz_given) ||
        (build->given & G_EPOCH))
        return fn_value_error(ctx);
    struct point point = {.has_date = dated, .has_time = timed};
    if (dated) CN_TRY(resolve_date(ctx, build, &point.days));
    if (timed) CN_TRY(resolve_time(ctx, build, &point.nanos));
    if (tag == FMT_TAG_TIME) CN_TRY(zone_time(ctx, build, &point));
    if (tag == FMT_TAG_DATETIME) CN_TRY(zone_datetime(ctx, build, &point));
    return encode(ctx, tag, &point, out);
}

/* {epochSeconds[, millisecond, microsecond, nanosecond]} or {epochMillis}, with a timezone or in UTC. */
static cn_status from_epoch(struct exec_ctx *ctx, uint8_t tag, const struct build *build, val_ref *out)
{
    uint32_t given = build->given;
    bool seconds = given & bit(F_EPOCH_SECONDS), millis = given & bit(F_EPOCH_MILLIS);
    if (tag != FMT_TAG_DATETIME || build->sources != 0 || seconds == millis ||
        (given & ~(G_EPOCH | (seconds ? G_SUB : 0))) != 0)
        return fn_value_error(ctx);
    struct zone zone = build->tz_given ? build->tz : (struct zone){0};
    if (millis)
        return instant_value(ctx, tag, base_floor_div(build->field[F_EPOCH_MILLIS], 1000),
                             base_floor_mod(build->field[F_EPOCH_MILLIS], 1000) * 1000000, zone, out);
    int64_t frac = 0;
    CN_TRY(sub_second(ctx, given, build->field, &frac));
    return instant_value(ctx, tag, build->field[F_EPOCH_SECONDS], frac, zone, out);
}

static cn_status from_map(struct exec_ctx *ctx, uint8_t tag, const val_ref *map, val_ref *out)
{
    struct build build = {.convert = true};
    CN_TRY(for_each_entry(ctx, map, &build, map_entry));
    if (build.given == 0 && build.sources == 0 && build.tz_given) return clock_value(ctx, tag, build.tz, false, out);
    if (build.given & G_EPOCH) return from_epoch(ctx, tag, &build, out);
    CN_TRY(apply_sources(ctx, &build));
    return finish(ctx, &build, tag, out);
}

/* Calendar, week (W), ordinal and quarter (Q) dates, extended or basic, down to the year alone. A year outside 0000 to
 * 9999 has a sign and uses the extended form. */
static bool scan_date(struct scan *scan, struct build *build)
{
    int64_t value = 0;
    bool neg = at(scan, '-'), sign = neg || at(scan, '+');
    if (sign) {
        scan->cur++;
        uint32_t len = digit_run(scan);
        if (len < 4 || len > 9) return false;
        value = digits(scan, len);
        set_field(build, F_YEAR, neg ? -value : value);
    } else {
        if (digit_run(scan) < 4) return false;
        set_field(build, F_YEAR, digits(scan, 4));
    }
    bool ext = take(scan, '-');
    if (sign && !ext) return scan->cur == scan->end || at(scan, 'T');
    if (take(scan, 'W')) {
        if (!two(scan, &value)) return false;
        set_field(build, F_WEEK, value);
        if (!(ext ? take(scan, '-') : digit_run(scan) == 1)) return true;
        if (digit_run(scan) < 1) return false;
        set_field(build, F_DAY_OF_WEEK, digits(scan, 1));
        return true;
    }
    if (take(scan, 'Q')) {
        if (digit_run(scan) < 1) return false;
        set_field(build, F_QUARTER, digits(scan, 1));
        if (!(ext ? take(scan, '-') : digit_run(scan) == 2)) return true;
        if (!two(scan, &value)) return false;
        set_field(build, F_DAY_OF_QUARTER, value);
        return true;
    }
    uint32_t len = digit_run(scan);
    if (len == 3) {
        set_field(build, F_ORDINAL_DAY, digits(scan, 3));
        return true;
    }
    if (len == 0 && !ext) return true;
    if (len != 2 && (ext || len != 4)) return false;
    set_field(build, F_MONTH, digits(scan, 2));
    if (ext ? !take(scan, '-') : len == 2) return true;
    if (!two(scan, &value)) return false;
    set_field(build, F_DAY, value);
    return true;
}

/* hh, hh:mm, hhmm, hh:mm:ss or hhmmss; the seconds may have a fraction after a dot or a comma. */
static bool scan_time(struct scan *scan, struct build *build)
{
    int64_t value = 0;
    if (!two(scan, &value)) return false;
    set_field(build, F_HOUR, value);
    bool ext = take(scan, ':');
    if (!ext && digit_run(scan) < 2) return true;
    if (!two(scan, &value)) return false;
    set_field(build, F_MINUTE, value);
    if (ext ? !take(scan, ':') : digit_run(scan) < 2) return true;
    if (!two(scan, &value)) return false;
    set_field(build, F_SECOND, value);
    if (!take(scan, '.') && !take(scan, ',')) return true;
    uint32_t len = digit_run(scan);
    if (len < 1 || len > 9) return false;
    value = digits(scan, len);
    for (uint32_t i = len; i < 9; i++) value *= 10;
    set_field(build, F_NANOSECOND, value);
    return true;
}

/* Reads text as a value of type tag. A time of day may carry an offset, and a datetime may also carry a zone name in
 * brackets that must agree with the offset. */
static cn_status from_text(struct exec_ctx *ctx, uint8_t tag, const val_ref *text, val_ref *out)
{
    if (text->tag != FMT_TAG_STRING) return fn_value_error(ctx);
    struct scan scan = {text->u.s.ptr, text->u.s.ptr + text->u.s.len};
    struct build build = {0};
    bool dated = has_date_tag(tag), zoned = tag == FMT_TAG_TIME || tag == FMT_TAG_DATETIME;
    bool ok = !dated || scan_date(&scan, &build);
    bool timed = ok && tag != FMT_TAG_DATE && (!dated || take(&scan, 'T'));
    if (timed) ok = scan_time(&scan, &build);
    if (ok && timed && zoned && scan.cur < scan.end && !at(&scan, '[')) {
        ok = scan_offset(&scan, &build.text_offset);
        build.text_offset_given = true;
        build.tz = (struct zone){build.text_offset, 0};
        build.tz_given = true;
    }
    if (ok && timed && tag == FMT_TAG_DATETIME && take(&scan, '[')) {
        const uint8_t *name = scan.cur;
        while (scan.cur < scan.end && *scan.cur != ']') scan.cur++;
        cn_slice zone_name = {name, (uint64_t)(scan.cur - name)};
        ok = take(&scan, ']');
        if (ok && !val_tz_find(zones_of(ctx), zone_name, &build.tz.id))
            return exec_error(ctx, CN_ERR_ARGUMENT, EXEC_DETAIL_UNKNOWN_ZONE, &zone_name, 1);
        build.tz_given = true;
    }
    if (!ok || scan.cur != scan.end) return fn_value_error(ctx);
    return finish(ctx, &build, tag, out);
}

/* date, localtime, time, localdatetime and datetime: built from the clock, text, a map or another temporal. */
static cn_status construct(struct exec_ctx *ctx, uint8_t tag, const val_ref *args, uint32_t n, val_ref *out)
{
    if (n == 0) return clock_value(ctx, tag, default_zone(ctx), false, out);
    uint8_t kind = fn_tag(&args[0]);
    if (kind == FMT_TAG_STRING) return from_text(ctx, tag, &args[0], out);
    if (kind == FMT_TAG_MAP) return from_map(ctx, tag, &args[0], out);
    if (!is_temporal(kind)) return fn_type_error(ctx);
    struct build build = {.convert = true};
    uint32_t key = tag == FMT_TAG_DATE ? K_DATE : has_date_tag(tag) ? K_DATETIME : K_TIME;
    build.source[key - K_DATE] = args[0];
    build.sources = (uint8_t)bit(key - K_DATE);
    CN_TRY(apply_sources(ctx, &build));
    return finish(ctx, &build, tag, out);
}

/* <type>.transaction, .statement and .realtime, in the default zone or in the one given. */
static cn_status clock_call(struct exec_ctx *ctx, uint8_t tag, const val_ref *args, uint32_t n, bool realtime,
                            val_ref *out)
{
    struct zone zone = default_zone(ctx);
    if (n == 1) CN_TRY(zone_of_text(ctx, &args[0], &zone));
    return clock_value(ctx, tag, zone, realtime, out);
}

/* timestamp(): the statement's clock, in milliseconds since the epoch. */
static cn_status fn_timestamp(struct exec_ctx *ctx, const val_ref *, uint32_t, val_ref *out)
{
    *out = (val_ref){.tag = FMT_TAG_INTEGER, .u.i = base_floor_div(ctx->clock_utc_ns, 1000000)};
    return CN_OK;
}

/* Truncation */

enum unit : uint8_t {
    U_MILLENNIUM,
    U_CENTURY,
    U_DECADE,
    U_YEAR,
    U_WEEK_YEAR,
    U_QUARTER,
    U_MONTH,
    U_WEEK,
    U_DAY,
    U_HOUR,
    U_MINUTE,
    U_SECOND,
    U_MILLISECOND,
    U_MICROSECOND,
    U_COUNT,
};

static const char *const unit_names[] = {"millennium", "century", "decade",      "year",       "weekYear",
                                         "quarter",    "month",   "week",        "day",        "hour",
                                         "minute",     "second",  "millisecond", "microsecond"};

static int64_t truncate_days(uint32_t unit, int64_t days)
{
    static const int64_t years[] = {1000, 100, 10, 1};
    struct ymd ymd = ymd_of(days);
    switch (unit) {
    case U_WEEK_YEAR: return week_one(week_year(days));
    case U_QUARTER: return civil(ymd.year, (ymd.month - 1) / 3 * 3 + 1, 1);
    case U_MONTH: return civil(ymd.year, ymd.month, 1);
    case U_WEEK: return days - weekday(days) + 1;
    case U_DAY: return days;
    default: return civil(base_floor_div(ymd.year, years[unit]) * years[unit], 1, 1);
    }
}

/* <type>.truncate(unit, temporal[, map]): the map's fields then fill in the parts below the unit, and its timezone
 * replaces the zone while the local time is kept. */
static cn_status truncate_to(struct exec_ctx *ctx, uint8_t tag, const val_ref *args, uint32_t n, val_ref *out)
{
    static const int64_t unit_nanos[] = {HOUR_NANOS, MINUTE_NANOS, SECOND_NANOS, 1000000, 1000};
    if (fn_tag(&args[0]) != FMT_TAG_STRING || !is_temporal(args[1].tag) || (n == 3 && fn_tag(&args[2]) != FMT_TAG_MAP))
        return fn_type_error(ctx);
    uint32_t unit = U_COUNT;
    for (uint32_t i = 0; i < U_COUNT && args[0].tag == FMT_TAG_STRING; i++)
        if (name_is(args[0].u.s, unit_names[i])) unit = i;
    bool dated = has_date_tag(tag);
    struct point point = decode(&args[1]);
    if (unit == U_COUNT || (!dated && unit < U_DAY) || (tag == FMT_TAG_DATE && unit > U_DAY) ||
        (dated ? !point.has_date : !point.has_time))
        return fn_value_error(ctx);
    if (unit <= U_DAY) {
        point.days = point.has_date ? truncate_days(unit, point.days) : 0;
        point.nanos = 0;
    } else {
        point.nanos -= point.nanos % unit_nanos[unit - U_HOUR];
    }
    point.has_time = true;
    struct build build = {.base = point};
    if (n == 3) CN_TRY(for_each_entry(ctx, &args[2], &build, map_entry));
    CN_TRY(apply_sources(ctx, &build));
    /* a smaller sub-second field keeps the truncated one above it, as Neo4j does */
    int64_t frac = build.base.nanos % SECOND_NANOS;
    if (unit == U_MILLISECOND && (build.given & (bit(F_MICROSECOND) | bit(F_NANOSECOND))) &&
        !(build.given & bit(F_MILLISECOND)))
        set_field(&build, F_MILLISECOND, frac / 1000000);
    if (unit == U_MICROSECOND && (build.given & bit(F_NANOSECOND)) && !(build.given & bit(F_MICROSECOND)))
        set_field(&build, F_MICROSECOND, frac / 1000);
    return finish(ctx, &build, tag, out);
}

/* Durations */

/* Sign and magnitude in 256 bits. Values stay below 2^250, so the sum of a few of them never overflows. */
struct wide {
    uint64_t limb[WIDE_LIMBS];
    bool neg;
};

static struct wide wide_of(uint64_t value, bool neg)
{
    return (struct wide){.limb = {value}, .neg = neg && value != 0};
}

static bool wide_zero(const struct wide *num)
{
    return (num->limb[0] | num->limb[1] | num->limb[2] | num->limb[3]) == 0;
}

static uint32_t wide_bits(const struct wide *num)
{
    for (uint32_t i = WIDE_LIMBS; i-- > 0;)
        for (uint32_t pos = 64; pos-- > 0;)
            if (num->limb[i] >> pos & 1) return i * 64 + pos + 1;
    return 0;
}

static bool wide_mul(struct wide *num, uint64_t factor)
{
    unsigned __int128 carry = 0;
    for (uint32_t i = 0; i < WIDE_LIMBS; i++) {
        carry += (unsigned __int128)num->limb[i] * factor;
        num->limb[i] = (uint64_t)carry;
        carry >>= 64;
    }
    if (wide_zero(num)) num->neg = false;
    return carry == 0 && wide_bits(num) < 250;
}

/* Rounds the magnitude toward zero. The target has no 128-bit division, so the long division goes bit by bit. */
static void wide_div(struct wide *num, uint64_t divisor)
{
    unsigned __int128 rest = 0;
    for (uint32_t i = WIDE_LIMBS; i-- > 0;) {
        uint64_t quotient = 0;
        for (uint32_t pos = 64; pos-- > 0;) {
            rest = rest << 1 | (num->limb[i] >> pos & 1);
            quotient <<= 1;
            if (rest >= divisor) {
                rest -= divisor;
                quotient |= 1;
            }
        }
        num->limb[i] = quotient;
    }
    if (wide_zero(num)) num->neg = false;
}

/* Multiplies by 2^bits, rounding toward zero when bits is negative. */
static bool wide_shift(struct wide *num, int32_t bits)
{
    uint64_t moved[WIDE_LIMBS] = {0};
    uint32_t count = (uint32_t)(bits < 0 ? -(int64_t)bits : bits);
    if (wide_zero(num)) return true;
    if (bits > 0 && wide_bits(num) + count >= 250) return false;
    for (uint32_t i = 0; i < WIDE_LIMBS && count < 64 * WIDE_LIMBS; i++) {
        uint32_t words = count / 64, rest = count % 64;
        if (bits > 0 && i >= words) {
            moved[i] = num->limb[i - words] << rest;
            if (rest != 0 && i > words) moved[i] |= num->limb[i - words - 1] >> (64 - rest);
        } else if (bits <= 0 && i + words < WIDE_LIMBS) {
            moved[i] = num->limb[i + words] >> rest;
            if (rest != 0 && i + words + 1 < WIDE_LIMBS) moved[i] |= num->limb[i + words + 1] << (64 - rest);
        }
    }
    memcpy(num->limb, moved, sizeof moved);
    if (wide_zero(num)) num->neg = false;
    return true;
}

static int wide_cmp(const struct wide *left, const struct wide *right)
{
    for (uint32_t i = WIDE_LIMBS; i-- > 0;)
        if (left->limb[i] != right->limb[i]) return left->limb[i] < right->limb[i] ? -1 : 1;
    return 0;
}

/* acc = acc - sub on the magnitudes; requires acc >= sub. */
static void mag_sub(struct wide *acc, const struct wide *sub)
{
    uint64_t borrow = 0;
    for (uint32_t i = 0; i < WIDE_LIMBS; i++) {
        unsigned __int128 diff = (unsigned __int128)acc->limb[i] - sub->limb[i] - borrow;
        acc->limb[i] = (uint64_t)diff;
        borrow = (uint64_t)(diff >> 64) & 1;
    }
}

static void wide_add(struct wide *acc, const struct wide *add)
{
    if (acc->neg == add->neg) {
        unsigned __int128 carry = 0;
        for (uint32_t i = 0; i < WIDE_LIMBS; i++) {
            carry += (unsigned __int128)acc->limb[i] + add->limb[i];
            acc->limb[i] = (uint64_t)carry;
            carry >>= 64;
        }
    } else if (wide_cmp(acc, add) >= 0) {
        mag_sub(acc, add);
    } else {
        struct wide larger = *add;
        mag_sub(&larger, acc);
        *acc = larger;
    }
    if (wide_zero(acc)) acc->neg = false;
}

static bool wide_to_i64(const struct wide *num, int64_t *out)
{
    uint64_t value = num->limb[0];
    if ((num->limb[1] | num->limb[2] | num->limb[3]) != 0 || value > (uint64_t)INT64_MAX + num->neg) return false;
    *out = num->neg ? (int64_t)(0 - value) : (int64_t)value;
    return true;
}

/* Takes the whole units, each of unit nanoseconds, out of total (in 2^-64 nanoseconds), rounding toward zero, and
 * leaves the rest in total. */
static bool split(struct wide *total, uint64_t unit, int64_t *whole)
{
    struct wide part = *total;
    (void)wide_shift(&part, -64);
    wide_div(&part, unit);
    if (!wide_to_i64(&part, whole)) return false;
    part.neg = !part.neg && !wide_zero(&part);
    if (!wide_mul(&part, unit) || !wide_shift(&part, 64)) return false;
    wide_add(total, &part);
    return true;
}

enum group : uint8_t { G_MONTHS, G_DAYS, G_SECONDS, G_NANOS, G_COUNT };

struct dur {
    int64_t months;
    int64_t days;
    int64_t seconds;
    int64_t nanos;
};

static struct dur dur_of(const val_ref *value)
{
    const uint8_t *raw = value->u.raw;
    return (struct dur){get64(raw), get64(raw + 8), get64(raw + 16), (int32_t)base_le32(raw + 24)};
}

/* Normalizes the nanoseconds into [0, 10^9) and carries the excess into the seconds. */
static cn_status dur_value(struct exec_ctx *ctx, const struct dur *dur, val_ref *out)
{
    int64_t seconds = 0;
    if (ckd_add(&seconds, dur->seconds, base_floor_div(dur->nanos, SECOND_NANOS))) return range_error(ctx);
    val_ref value = {.tag = FMT_TAG_DURATION};
    put64(value.u.raw, dur->months);
    put64(value.u.raw + 8, dur->days);
    put64(value.u.raw + 16, seconds);
    base_put_le32(value.u.raw + 24, (uint32_t)base_floor_mod(dur->nanos, SECOND_NANOS));
    *out = value;
    return CN_OK;
}

/* The fraction of each group carries into the next, as in Neo4j's duration building: months, then days, then seconds,
 * each rounded toward zero. Anything below a nanosecond is cut. */
static cn_status cascade(struct exec_ctx *ctx, struct wide *groups, val_ref *out)
{
    struct dur dur = {0};
    int64_t more = 0;
    bool ok = split(&groups[G_MONTHS], MONTH_NS, &dur.months);
    wide_add(&groups[G_DAYS], &groups[G_MONTHS]);
    ok = ok && split(&groups[G_DAYS], DAY_NS, &dur.days);
    wide_add(&groups[G_SECONDS], &groups[G_DAYS]);
    ok = ok && split(&groups[G_SECONDS], SECOND_NS, &dur.seconds);
    wide_add(&groups[G_NANOS], &groups[G_SECONDS]);
    ok = ok && split(&groups[G_NANOS], SECOND_NS, &more) && wide_shift(&groups[G_NANOS], -64) &&
         wide_to_i64(&groups[G_NANOS], &dur.nanos) && !ckd_add(&dur.seconds, dur.seconds, more);
    if (!ok) return range_error(ctx);
    return dur_value(ctx, &dur, out);
}

/* Splits a double into its sign, integer mantissa and binary exponent; false for NaN and the infinities. */
static bool float_parts(double value, uint64_t *mantissa, int32_t *exponent, bool *neg)
{
    uint64_t bits = 0;
    memcpy(&bits, &value, sizeof bits);
    uint32_t biased = (uint32_t)(bits >> 52 & 0x7ff);
    if (biased == 0x7ff) return false;
    *mantissa = bits & ((1ull << 52) - 1);
    if (biased != 0) *mantissa |= 1ull << 52;
    *exponent = (int32_t)(biased == 0 ? 1 : biased) - 1075;
    *neg = bits >> 63 != 0;
    return true;
}

/* Adds a number of units, each of unit nanoseconds, to a group, exactly. */
static cn_status term_number(struct exec_ctx *ctx, struct wide *group, const val_ref *value, uint64_t unit)
{
    struct wide part = wide_of(0, false);
    int32_t exponent = 0;
    if (value->tag == FMT_TAG_INTEGER) {
        part = wide_of(magnitude(value->u.i), value->u.i < 0);
    } else if (value->tag == FMT_TAG_FLOAT) {
        uint64_t mantissa = 0;
        bool neg = false;
        if (!float_parts(value->u.f, &mantissa, &exponent, &neg)) return fn_value_error(ctx);
        part = wide_of(mantissa, neg);
    } else {
        return fn_type_error(ctx);
    }
    if (!wide_mul(&part, unit) || !wide_shift(&part, 64 + exponent)) return range_error(ctx);
    wide_add(group, &part);
    return CN_OK;
}

static const struct {
    const char *name;
    uint8_t group;
    uint64_t unit;
} dur_keys[] = {
    {"years", G_MONTHS, 12 * MONTH_NS}, {"quarters", G_MONTHS, 3 * MONTH_NS},
    {"months", G_MONTHS, MONTH_NS},     {"weeks", G_DAYS, 7 * DAY_NS},
    {"days", G_DAYS, DAY_NS},           {"hours", G_SECONDS, HOUR_NS},
    {"minutes", G_SECONDS, MINUTE_NS},  {"seconds", G_SECONDS, SECOND_NS},
    {"milliseconds", G_NANOS, 1000000}, {"microseconds", G_NANOS, 1000},
    {"nanoseconds", G_NANOS, 1},
};

static cn_status dur_entry(struct exec_ctx *ctx, void *state, const val_ref *key, const val_ref *value)
{
    struct wide *groups = state;
    for (size_t i = 0; i < sizeof dur_keys / sizeof dur_keys[0]; i++)
        if (name_is(key->u.s, dur_keys[i].name))
            return term_number(ctx, &groups[dur_keys[i].group], value, dur_keys[i].unit);
    return fn_value_error(ctx);
}

/* [+-]digits[(.|,)digits] in a duration's text. */
struct number {
    uint64_t whole;
    uint64_t frac;
    uint32_t frac_len;
    bool neg;
};

static bool scan_number(struct scan *scan, struct number *num)
{
    *num = (struct number){.neg = at(scan, '-')};
    if (!take(scan, '-')) (void)take(scan, '+');
    uint32_t len = digit_run(scan);
    if (len == 0 || len > 19) return false;
    for (uint32_t i = 0; i < len; i++)
        if (ckd_mul(&num->whole, num->whole, 10u) || ckd_add(&num->whole, num->whole, (uint64_t)(*scan->cur++ - '0')))
            return false;
    if (!take(scan, '.') && !take(scan, ',')) return true;
    num->frac_len = digit_run(scan);
    if (num->frac_len == 0 || num->frac_len > 18) return false;
    num->frac = (uint64_t)digits(scan, num->frac_len);
    return true;
}

static bool term_text(struct wide *group, const struct number *num, bool neg, uint64_t unit)
{
    uint64_t scale = 1;
    for (uint32_t i = 0; i < num->frac_len; i++) scale *= 10;
    struct wide part = wide_of(num->whole, false), frac = wide_of(num->frac, false);
    if (!wide_mul(&part, scale)) return false;
    wide_add(&part, &frac);
    if (!wide_mul(&part, unit) || !wide_shift(&part, 64)) return false;
    wide_div(&part, scale);
    part.neg = num->neg != neg && !wide_zero(&part);
    wide_add(group, &part);
    return true;
}

/* nY nM nW nD, then T nH nM nS, in that order and with at least one part; each part may have a sign and a fraction. */
static bool scan_duration_parts(struct scan *scan, struct wide *groups, bool neg)
{
    static const char designators[] = "YMWDHMS";
    static const uint8_t groups_of[] = {G_MONTHS, G_MONTHS, G_DAYS, G_DAYS, G_SECONDS, G_SECONDS, G_SECONDS};
    static const uint64_t units[] = {12 * MONTH_NS, MONTH_NS, 7 * DAY_NS, DAY_NS, HOUR_NS, MINUTE_NS, SECOND_NS};
    uint32_t next = 0, parts = 0, end = 4;
    for (;;) {
        if (scan->cur == scan->end) return parts > 0 && !(end == 7 && next == 4);
        if (end == 4 && take(scan, 'T')) {
            next = 4;
            end = 7;
            continue;
        }
        struct number num;
        if (!scan_number(scan, &num)) return false;
        uint32_t idx = next;
        while (idx < end && !at(scan, designators[idx])) idx++;
        if (idx == end) return false;
        scan->cur++;
        next = idx + 1;
        parts++;
        if (!term_text(&groups[groups_of[idx]], &num, neg, units[idx])) return false;
    }
}

/* PYYYY-MM-DDThh:mm:ss[.fff] */
static bool scan_duration_date(struct scan *scan, struct wide *groups, bool neg)
{
    static const uint8_t groups_of[] = {G_MONTHS, G_MONTHS, G_DAYS, G_SECONDS, G_SECONDS, G_SECONDS};
    static const uint64_t units[] = {12 * MONTH_NS, MONTH_NS, DAY_NS, HOUR_NS, MINUTE_NS, SECOND_NS};
    static const uint8_t widths[] = {4, 2, 2, 2, 2, 2};
    static const char after[] = "--T::";
    static const int64_t limits[] = {9999, 12, 31, 23, 59, 59};
    for (uint32_t i = 0; i < 6; i++) {
        struct number num = {0};
        if ((i > 0 && !take(scan, after[i - 1])) || digit_run(scan) < widths[i]) return false;
        num.whole = (uint64_t)digits(scan, widths[i]);
        if (i == 5 && (take(scan, '.') || take(scan, ','))) {
            num.frac_len = digit_run(scan);
            if (num.frac_len == 0 || num.frac_len > 9) return false;
            num.frac = (uint64_t)digits(scan, num.frac_len);
        }
        if (num.whole > (uint64_t)limits[i] || !term_text(&groups[groups_of[i]], &num, neg, units[i])) return false;
    }
    return true;
}

static cn_status duration_text(struct exec_ctx *ctx, const val_ref *text, val_ref *out)
{
    struct wide groups[G_COUNT] = {0};
    if (text->tag != FMT_TAG_STRING) return fn_value_error(ctx);
    struct scan scan = {text->u.s.ptr, text->u.s.ptr + text->u.s.len};
    bool neg = take(&scan, '-');
    if (!neg) (void)take(&scan, '+');
    if (!take(&scan, 'P')) return fn_value_error(ctx);
    bool date_like = digit_run(&scan) == 4 && scan.end - scan.cur > 4 && scan.cur[4] == '-';
    bool ok = date_like ? scan_duration_date(&scan, groups, neg) : scan_duration_parts(&scan, groups, neg);
    if (!ok || scan.cur != scan.end) return fn_value_error(ctx);
    return cascade(ctx, groups, out);
}

static cn_status fn_duration(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    uint8_t kind = fn_tag(&args[0]);
    if (kind == FMT_TAG_DURATION) {
        *out = args[0];
        return CN_OK;
    }
    if (kind == FMT_TAG_STRING) return duration_text(ctx, &args[0], out);
    if (kind != FMT_TAG_MAP) return fn_type_error(ctx);
    struct wide groups[G_COUNT] = {0};
    CN_TRY(for_each_entry(ctx, &args[0], groups, dur_entry));
    return cascade(ctx, groups, out);
}

/* Durations between */

/* Makes two temporals comparable: a value without a zone takes the zone of the other, a value without a date takes the
 * other's date, and a missing time is midnight. */
static cn_status share(struct exec_ctx *ctx, struct point *left, struct point *right)
{
    struct point *both[2] = {left, right};
    for (uint32_t i = 0; i < 2; i++) {
        struct point *own = both[i];
        const struct point *other = both[1 - i];
        if (!own->has_date && other->has_date) {
            own->days = other->days;
            own->has_date = true;
        }
    }
    for (uint32_t i = 0; i < 2; i++) {
        struct point *own = both[i];
        const struct point *other = both[1 - i];
        if (own->has_zone || !other->has_zone) continue;
        if (other->zone.id != 0) CN_TRY(place(ctx, own, other->zone, (int32_t)NO_OFFSET));
        own->zone = other->zone.id != 0 ? own->zone : other->zone;
        own->has_zone = true;
    }
    return CN_OK;
}

/* The end date to which java.time's LocalDateTime.until counts: one day back or on when the time of day has not come
 * round. */
static int64_t end_date(const struct point *from, const struct point *upto)
{
    if (upto->days > from->days && upto->nanos < from->nanos) return upto->days - 1;
    if (upto->days < from->days && upto->nanos > from->nanos) return upto->days + 1;
    return upto->days;
}

static int64_t until_months(const struct point *from, const struct point *upto)
{
    struct ymd start = ymd_of(from->days), stop = ymd_of(end_date(from, upto));
    int64_t packed_start = (start.year * 12 + start.month - 1) * 32 + start.day;
    int64_t packed_stop = (stop.year * 12 + stop.month - 1) * 32 + stop.day;
    return (packed_stop - packed_start) / 32;
}

/* from plus months and days on the calendar, computed by val_temporal_add so that a named zone resolves as it does
 * there. */
static cn_status add_calendar(struct exec_ctx *ctx, struct point *point, int64_t months, int64_t days)
{
    val_ref value, moved, amount = {.tag = FMT_TAG_DURATION};
    put64(amount.u.raw, months);
    put64(amount.u.raw + 8, days);
    CN_TRY(encode(ctx, point->has_zone ? FMT_TAG_DATETIME : FMT_TAG_LOCAL_DATETIME, point, &value));
    cn_status status = val_temporal_add(&value, &amount, zones_of(ctx), &moved);
    if (status != CN_OK) return val_failed(ctx, status);
    bool zoned = point->has_zone;
    *point = decode(&moved);
    point->has_zone = zoned;
    return CN_OK;
}

/* The exact time from one instant (or local time) to the other. */
static void elapsed(const struct point *from, const struct point *upto, struct dur *dur)
{
    int64_t offsets = (int64_t)upto->zone.offset - from->zone.offset;
    if (!upto->has_zone) offsets = 0;
    dur->seconds =
        (upto->days - from->days) * DAY_SECONDS + upto->nanos / SECOND_NANOS - from->nanos / SECOND_NANOS - offsets;
    dur->nanos = upto->nanos % SECOND_NANOS - from->nanos % SECOND_NANOS;
}

enum span : uint8_t { SPAN_ALL, SPAN_MONTHS, SPAN_DAYS, SPAN_SECONDS };

/* duration.between: months, then days, then the remaining time, counted as java.time's until does, with the calendar
 * parts in the zone of the first value. */
static cn_status between(struct exec_ctx *ctx, const val_ref *args, uint8_t span, val_ref *out)
{
    if (!is_temporal(args[0].tag) || !is_temporal(args[1].tag)) return fn_type_error(ctx);
    struct point from = decode(&args[0]), upto = decode(&args[1]);
    struct dur dur = {0};
    CN_TRY(share(ctx, &from, &upto));
    if (from.has_date && from.has_zone) CN_TRY(move_zone(ctx, &upto, from.zone));
    if (from.has_date && span == SPAN_DAYS) dur.days = end_date(&from, &upto) - from.days;
    if (from.has_date && (span == SPAN_ALL || span == SPAN_MONTHS)) dur.months = until_months(&from, &upto);
    if (from.has_date && span == SPAN_ALL) {
        CN_TRY(add_calendar(ctx, &from, dur.months, 0));
        dur.days = end_date(&from, &upto) - from.days;
        CN_TRY(add_calendar(ctx, &from, 0, dur.days));
    }
    if (span == SPAN_ALL || span == SPAN_SECONDS) elapsed(&from, &upto, &dur);
    return dur_value(ctx, &dur, out);
}

static cn_status fn_between(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    return between(ctx, args, SPAN_ALL, out);
}

static cn_status fn_in_months(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    return between(ctx, args, SPAN_MONTHS, out);
}

static cn_status fn_in_days(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    return between(ctx, args, SPAN_DAYS, out);
}

static cn_status fn_in_seconds(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    return between(ctx, args, SPAN_SECONDS, out);
}

/* Epoch */

static cn_status fn_from_epoch(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    int64_t seconds = 0;
    if (args[0].tag != FMT_TAG_INTEGER || args[1].tag != FMT_TAG_INTEGER) return fn_type_error(ctx);
    if (ckd_add(&seconds, args[0].u.i, base_floor_div(args[1].u.i, SECOND_NANOS))) return range_error(ctx);
    return instant_value(ctx, FMT_TAG_DATETIME, seconds, base_floor_mod(args[1].u.i, SECOND_NANOS), (struct zone){0},
                         out);
}

static cn_status fn_from_epoch_millis(struct exec_ctx *ctx, const val_ref *args, uint32_t, val_ref *out)
{
    if (args[0].tag != FMT_TAG_INTEGER) return fn_type_error(ctx);
    return instant_value(ctx, FMT_TAG_DATETIME, base_floor_div(args[0].u.i, 1000),
                         base_floor_mod(args[0].u.i, 1000) * 1000000, (struct zone){0}, out);
}

/* Fields */

static cn_status offset_text(struct exec_ctx *ctx, int32_t offset, val_ref *out)
{
    uint8_t text[16] = {'Z'};
    int64_t abs = offset < 0 ? -(int64_t)offset : offset;
    const int64_t parts[] = {abs / 3600, abs / 60 % 60, abs % 60};
    uint32_t len = 1;
    if (offset != 0) text[0] = offset < 0 ? '-' : '+';
    for (uint32_t i = 0; offset != 0 && i < (abs % 60 != 0 ? 3u : 2u); i++) {
        if (i > 0) text[len++] = ':';
        text[len++] = (uint8_t)('0' + parts[i] / 10);
        text[len++] = (uint8_t)('0' + parts[i] % 10);
    }
    return fn_string(ctx, text, len, out);
}

enum accessor : uint8_t {
    A_YEAR,
    A_QUARTER,
    A_MONTH,
    A_WEEK,
    A_WEEK_YEAR,
    A_DAY,
    A_ORDINAL_DAY,
    A_DAY_OF_WEEK,
    A_DAY_OF_QUARTER,
    A_HOUR,
    A_MINUTE,
    A_SECOND,
    A_MILLISECOND,
    A_MICROSECOND,
    A_NANOSECOND,
    A_TIMEZONE,
    A_OFFSET,
    A_OFFSET_MINUTES,
    A_OFFSET_SECONDS,
    A_EPOCH_SECONDS,
    A_EPOCH_MILLIS,
    A_COUNT,
};

static const struct key_name accessors[] = {
    {"year", A_YEAR},
    {"quarter", A_QUARTER},
    {"month", A_MONTH},
    {"week", A_WEEK},
    {"weekYear", A_WEEK_YEAR},
    {"day", A_DAY},
    {"ordinalDay", A_ORDINAL_DAY},
    {"dayOfWeek", A_DAY_OF_WEEK},
    {"weekDay", A_DAY_OF_WEEK},
    {"dayOfQuarter", A_DAY_OF_QUARTER},
    {"hour", A_HOUR},
    {"minute", A_MINUTE},
    {"second", A_SECOND},
    {"millisecond", A_MILLISECOND},
    {"microsecond", A_MICROSECOND},
    {"nanosecond", A_NANOSECOND},
    {"timezone", A_TIMEZONE},
    {"offset", A_OFFSET},
    {"offsetMinutes", A_OFFSET_MINUTES},
    {"offsetSeconds", A_OFFSET_SECONDS},
    {"epochSeconds", A_EPOCH_SECONDS},
    {"epochMillis", A_EPOCH_MILLIS},
};

static cn_status point_field(struct exec_ctx *ctx, const val_ref *value, uint32_t which, val_ref *out)
{
    struct point point = decode(value);
    struct ymd ymd = ymd_of(point.days);
    int64_t result = 0, quarter = (ymd.month - 1) / 3 + 1;
    bool known = which <= A_DAY_OF_QUARTER   ? point.has_date
                 : which <= A_NANOSECOND     ? point.has_time
                 : which <= A_OFFSET_SECONDS ? point.has_zone
                                             : value->tag == FMT_TAG_DATETIME;
    if (!known) return CN_ERR_NOT_FOUND;
    int64_t utc = local_seconds(&point) - point.zone.offset;
    switch (which) {
    case A_YEAR: result = ymd.year; break;
    case A_QUARTER: result = quarter; break;
    case A_MONTH: result = ymd.month; break;
    case A_WEEK: result = (point.days - week_one(week_year(point.days))) / 7 + 1; break;
    case A_WEEK_YEAR: result = week_year(point.days); break;
    case A_DAY: result = ymd.day; break;
    case A_ORDINAL_DAY: result = point.days - civil(ymd.year, 1, 1) + 1; break;
    case A_DAY_OF_WEEK: result = weekday(point.days); break;
    case A_DAY_OF_QUARTER: result = point.days - civil(ymd.year, quarter * 3 - 2, 1) + 1; break;
    case A_HOUR: result = point.nanos / HOUR_NANOS; break;
    case A_MINUTE: result = point.nanos / MINUTE_NANOS % 60; break;
    case A_SECOND: result = point.nanos / SECOND_NANOS % 60; break;
    case A_MILLISECOND: result = point.nanos % SECOND_NANOS / 1000000; break;
    case A_MICROSECOND: result = point.nanos % SECOND_NANOS / 1000; break;
    case A_NANOSECOND: result = point.nanos % SECOND_NANOS; break;
    case A_TIMEZONE: {
        cn_slice name = {0};
        if (point.zone.id == 0) return offset_text(ctx, point.zone.offset, out);
        if (!val_tz_name(zones_of(ctx), point.zone.id, &name)) return val_failed(ctx, CN_ERR_UNKNOWN_ZONE);
        return fn_string(ctx, name.ptr, name.len, out);
    }
    case A_OFFSET: return offset_text(ctx, point.zone.offset, out);
    case A_OFFSET_MINUTES: result = point.zone.offset / 60; break;
    case A_OFFSET_SECONDS: result = point.zone.offset; break;
    case A_EPOCH_SECONDS: result = utc; break;
    default:
        if (ckd_mul(&result, utc, 1000) || ckd_add(&result, result, point.nanos % SECOND_NANOS / 1000000))
            return exec_error(ctx, CN_ERR_ARGUMENT, EXEC_DETAIL_INT_OVERFLOW, nullptr, 0);
        break;
    }
    *out = (val_ref){.tag = FMT_TAG_INTEGER, .u.i = result};
    return CN_OK;
}

static const char *const dur_fields[] = {
    "years",
    "quarters",
    "months",
    "weeks",
    "days",
    "hours",
    "minutes",
    "seconds",
    "milliseconds",
    "microseconds",
    "nanoseconds",
    "quartersOfYear",
    "monthsOfQuarter",
    "monthsOfYear",
    "daysOfWeek",
    "minutesOfHour",
    "secondsOfMinute",
    "millisecondsOfSecond",
    "microsecondsOfSecond",
    "nanosecondsOfSecond",
};

/* Reads each group on its own, as Neo4j's accessors do: totals and remainders round toward zero, and sub-second totals
 * are exact. */
static cn_status dur_field(struct exec_ctx *ctx, const val_ref *value, uint32_t which, val_ref *out)
{
    static const int64_t scales[] = {1000, 1000000, SECOND_NANOS};
    struct dur dur = dur_of(value);
    int64_t result = 0;
    switch (which) {
    case 0: result = dur.months / 12; break;
    case 1: result = dur.months / 3; break;
    case 2: result = dur.months; break;
    case 3: result = dur.days / 7; break;
    case 4: result = dur.days; break;
    case 5: result = dur.seconds / 3600; break;
    case 6: result = dur.seconds / 60; break;
    case 7: result = dur.seconds; break;
    case 8:
    case 9:
    case 10:
        if (ckd_mul(&result, dur.seconds, scales[which - 8]) ||
            ckd_add(&result, result, dur.nanos / (SECOND_NANOS / scales[which - 8])))
            return exec_error(ctx, CN_ERR_ARGUMENT, EXEC_DETAIL_INT_OVERFLOW, nullptr, 0);
        break;
    case 11: result = dur.months / 3 % 4; break;
    case 12: result = dur.months % 3; break;
    case 13: result = dur.months % 12; break;
    case 14: result = dur.days % 7; break;
    case 15: result = dur.seconds / 60 % 60; break;
    case 16: result = dur.seconds % 60; break;
    case 17: result = dur.nanos / 1000000; break;
    case 18: result = dur.nanos / 1000; break;
    default: result = dur.nanos; break;
    }
    *out = (val_ref){.tag = FMT_TAG_INTEGER, .u.i = result};
    return CN_OK;
}

cn_status fn_temporal_field(struct exec_ctx *ctx, const val_ref *value, cn_slice name, val_ref *out)
{
    if (value->tag == FMT_TAG_DURATION) {
        for (uint32_t i = 0; i < sizeof dur_fields / sizeof dur_fields[0]; i++)
            if (name_is(name, dur_fields[i])) return dur_field(ctx, value, i, out);
        return CN_ERR_NOT_FOUND;
    }
    if (!is_temporal(value->tag)) return fn_type_error(ctx);
    for (size_t i = 0; i < sizeof accessors / sizeof accessors[0]; i++)
        if (name_is(name, accessors[i].name)) return point_field(ctx, value, accessors[i].key, out);
    return CN_ERR_NOT_FOUND;
}

/* Arithmetic */

static cn_status dur_combine(struct exec_ctx *ctx, const val_ref *left, const val_ref *right, bool subtract,
                             val_ref *out)
{
    struct dur lhs = dur_of(left), rhs = dur_of(right), sum = {0};
    bool overflow = subtract ? ckd_sub(&sum.months, lhs.months, rhs.months) || ckd_sub(&sum.days, lhs.days, rhs.days) ||
                                   ckd_sub(&sum.seconds, lhs.seconds, rhs.seconds)
                             : ckd_add(&sum.months, lhs.months, rhs.months) || ckd_add(&sum.days, lhs.days, rhs.days) ||
                                   ckd_add(&sum.seconds, lhs.seconds, rhs.seconds);
    if (overflow) return range_error(ctx);
    sum.nanos = subtract ? lhs.nanos - rhs.nanos : lhs.nanos + rhs.nanos;
    return dur_value(ctx, &sum, out);
}

cn_status fn_temporal_add(struct exec_ctx *ctx, const val_ref *left, const val_ref *right, val_ref *out)
{
    bool dur_left = left->tag == FMT_TAG_DURATION, dur_right = right->tag == FMT_TAG_DURATION;
    if (dur_left && dur_right) return dur_combine(ctx, left, right, false, out);
    const val_ref *point = dur_left ? right : left;
    if (dur_left == dur_right || !is_temporal(point->tag)) return operand_error(ctx);
    cn_status status = val_temporal_add(point, dur_left ? left : right, zones_of(ctx), out);
    return status == CN_OK ? CN_OK : val_failed(ctx, status);
}

cn_status fn_temporal_sub(struct exec_ctx *ctx, const val_ref *left, const val_ref *right, val_ref *out)
{
    if (right->tag != FMT_TAG_DURATION) return operand_error(ctx);
    if (left->tag == FMT_TAG_DURATION) return dur_combine(ctx, left, right, true, out);
    if (!is_temporal(left->tag)) return operand_error(ctx);
    struct dur dur = dur_of(right), neg = {0, 0, 0, dur.nanos == 0 ? 0 : SECOND_NANOS - dur.nanos};
    if (ckd_sub(&neg.months, 0, dur.months) || ckd_sub(&neg.days, 0, dur.days) ||
        ckd_sub(&neg.seconds, dur.nanos == 0 ? 0 : -1, dur.seconds))
        return range_error(ctx);
    val_ref amount;
    CN_TRY(dur_value(ctx, &neg, &amount));
    cn_status status = val_temporal_add(left, &amount, zones_of(ctx), out);
    return status == CN_OK ? CN_OK : val_failed(ctx, status);
}

/* Multiplies each part by the number, or divides it, exactly; the result then cascades down as the fractions of a
 * constructor do. */
static cn_status dur_scale(struct exec_ctx *ctx, const val_ref *value, const val_ref *factor, bool divide, val_ref *out)
{
    static const uint64_t units[] = {MONTH_NS, DAY_NS, SECOND_NS, 1};
    struct dur dur = dur_of(value);
    const int64_t parts[] = {dur.months, dur.days, dur.seconds, dur.nanos};
    struct wide groups[G_COUNT];
    uint64_t mantissa = 0;
    int32_t exponent = 0;
    bool neg = false;
    if (factor->tag == FMT_TAG_INTEGER) {
        mantissa = magnitude(factor->u.i);
        neg = factor->u.i < 0;
    } else if (factor->tag != FMT_TAG_FLOAT) {
        return operand_error(ctx);
    } else if (!float_parts(factor->u.f, &mantissa, &exponent, &neg)) {
        return fn_value_error(ctx);
    }
    if (divide && mantissa == 0) return exec_error(ctx, CN_ERR_ARGUMENT, EXEC_DETAIL_DIV_ZERO, nullptr, 0);
    for (uint32_t i = 0; i < G_COUNT; i++) {
        struct wide *group = &groups[i];
        *group = wide_of(magnitude(parts[i]), parts[i] < 0);
        bool ok = wide_mul(group, units[i]) && wide_shift(group, 64);
        if (divide) {
            ok = ok && wide_shift(group, -exponent);
            wide_div(group, mantissa);
        } else {
            ok = ok && wide_mul(group, mantissa) && wide_shift(group, exponent);
        }
        if (!ok) return range_error(ctx);
        if (neg && !wide_zero(group)) group->neg = !group->neg;
    }
    return cascade(ctx, groups, out);
}

cn_status fn_duration_mul(struct exec_ctx *ctx, const val_ref *left, const val_ref *right, val_ref *out)
{
    if (left->tag == FMT_TAG_DURATION) return dur_scale(ctx, left, right, false, out);
    if (right->tag == FMT_TAG_DURATION) return dur_scale(ctx, right, left, false, out);
    return operand_error(ctx);
}

cn_status fn_duration_div(struct exec_ctx *ctx, const val_ref *left, const val_ref *right, val_ref *out)
{
    if (left->tag != FMT_TAG_DURATION) return operand_error(ctx);
    return dur_scale(ctx, left, right, true, out);
}

/* Registry */

#define TEMPORAL_FNS(prefix, tag)                                                                                      \
    static cn_status prefix##_new(struct exec_ctx *ctx, const val_ref *args, uint32_t n, val_ref *out)                 \
    {                                                                                                                  \
        return construct(ctx, tag, args, n, out);                                                                      \
    }                                                                                                                  \
    static cn_status prefix##_statement(struct exec_ctx *ctx, const val_ref *args, uint32_t n, val_ref *out)           \
    {                                                                                                                  \
        return clock_call(ctx, tag, args, n, false, out);                                                              \
    }                                                                                                                  \
    static cn_status prefix##_realtime(struct exec_ctx *ctx, const val_ref *args, uint32_t n, val_ref *out)            \
    {                                                                                                                  \
        return clock_call(ctx, tag, args, n, true, out);                                                               \
    }                                                                                                                  \
    static cn_status prefix##_truncate(struct exec_ctx *ctx, const val_ref *args, uint32_t n, val_ref *out)            \
    {                                                                                                                  \
        return truncate_to(ctx, tag, args, n, out);                                                                    \
    }

TEMPORAL_FNS(date, FMT_TAG_DATE)
TEMPORAL_FNS(local_time, FMT_TAG_LOCAL_TIME)
TEMPORAL_FNS(time, FMT_TAG_TIME)
TEMPORAL_FNS(local_datetime, FMT_TAG_LOCAL_DATETIME)
TEMPORAL_FNS(datetime, FMT_TAG_DATETIME)

enum : uint8_t {
    PURE = FUNC_DETERMINISTIC | FUNC_NULL_IN_NULL_OUT,
    CLOCK = FUNC_DETERMINISTIC | FUNC_READS_CLOCK | FUNC_NULL_IN_NULL_OUT, /* the statement's clock or default zone */
    LIVE = FUNC_READS_CLOCK | FUNC_NULL_IN_NULL_OUT,
};

#define ROW(fname, fn, low, high, result, extra, ...)                                                                  \
    {.name = (fname),                                                                                                  \
     .impl = (const void *)(uintptr_t)(fn),                                                                            \
     .name_len = sizeof(fname) - 1,                                                                                    \
     .langs = CY,                                                                                                      \
     .arg_types = {__VA_ARGS__},                                                                                       \
     .result_types = (result) | T_NULL,                                                                                \
     .argc_min = (low),                                                                                                \
     .argc_max = (high),                                                                                               \
     .kind = FUNC_SCALAR,                                                                                              \
     .error_rule = FUNC_ERR_ON_ARGUMENT,                                                                               \
     .flags = (extra)}

#define TYPE_ROWS(name, prefix, result)                                                                                \
    ROW(name, prefix##_new, 0, 1, result, CLOCK, T_STR | T_MAP | T_TEMPORAL),                                          \
        ROW(name ".transaction", prefix##_statement, 0, 1, result, CLOCK, T_STR),                                      \
        ROW(name ".statement", prefix##_statement, 0, 1, result, CLOCK, T_STR),                                        \
        ROW(name ".realtime", prefix##_realtime, 0, 1, result, LIVE, T_STR),                                           \
        ROW(name ".truncate", prefix##_truncate, 2, 3, result, CLOCK, T_STR, T_TEMPORAL, T_MAP)

static const struct func_entry rows[] = {
    TYPE_ROWS("date", date, T_DATE),
    TYPE_ROWS("localtime", local_time, T_LTIME),
    TYPE_ROWS("time", time, T_TIME),
    TYPE_ROWS("localdatetime", local_datetime, T_LDT),
    TYPE_ROWS("datetime", datetime, T_DT),
    ROW("timestamp", fn_timestamp, 0, 0, T_INT, FUNC_DETERMINISTIC | FUNC_READS_CLOCK, 0),
    ROW("datetime.fromepoch", fn_from_epoch, 2, 2, T_DT, PURE, T_INT, T_INT),
    ROW("datetime.fromepochmillis", fn_from_epoch_millis, 1, 1, T_DT, PURE, T_INT),
    ROW("duration", fn_duration, 1, 1, T_DUR, PURE, T_STR | T_MAP | T_DUR),
    ROW("duration.between", fn_between, 2, 2, T_DUR, PURE, T_TEMPORAL, T_TEMPORAL),
    ROW("duration.inMonths", fn_in_months, 2, 2, T_DUR, PURE, T_TEMPORAL, T_TEMPORAL),
    ROW("duration.inDays", fn_in_days, 2, 2, T_DUR, PURE, T_TEMPORAL, T_TEMPORAL),
    ROW("duration.inSeconds", fn_in_seconds, 2, 2, T_DUR, PURE, T_TEMPORAL, T_TEMPORAL),
};

const struct func_entry *exec_fn_time_rows(uint32_t *n)
{
    *n = sizeof rows / sizeof rows[0];
    return rows;
}
