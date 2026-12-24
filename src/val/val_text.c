/* Scalars as text, in a plain style and as JSON, and temporal text back to values: ISO 8601 extended forms, a zone name
 * in brackets after the offset, and durations as P..Y..M..DT..H..M..S. */
#include "val_internal.h"

enum : int64_t { DAY_SECONDS = 86400, SECOND_NANOS = 1000000000 };

static void put_text(struct val_out *out, const char *text)
{
    val_out_put(out, (const uint8_t *)text, strlen(text));
}

/* At least width digits. */
static void put_uint(struct val_out *out, uint64_t value, uint32_t width)
{
    uint8_t text[20];
    uint32_t n = 0;
    do text[sizeof text - ++n] = (uint8_t)('0' + value % 10);
    while ((value /= 10) != 0 || n < width);
    val_out_put(out, text + sizeof text - n, n);
}

static void put_int(struct val_out *out, int64_t value)
{
    if (value < 0) val_out_byte(out, '-');
    put_uint(out, value < 0 ? 0 - (uint64_t)value : (uint64_t)value, 1);
}

/* Four digits from 0 to 9999, else a sign and at least four. */
static void put_date(struct val_out *out, int64_t days)
{
    int64_t year = 0;
    uint32_t month = 0;
    uint32_t day = 0;
    val_date_to_civil(days, &year, &month, &day);
    if (year < 0 || year > 9999) val_out_byte(out, year < 0 ? '-' : '+');
    put_uint(out, year < 0 ? 0 - (uint64_t)year : (uint64_t)year, 4);
    val_out_byte(out, '-');
    put_uint(out, month, 2);
    val_out_byte(out, '-');
    put_uint(out, day, 2);
}

/* Nanoseconds as a point and up to nine digits without trailing zeros. Writes nothing for 0. */
static void put_fraction(struct val_out *out, uint32_t nanos)
{
    if (nanos == 0) return;
    uint32_t width = 9;
    for (; nanos % 10 == 0; nanos /= 10) width--;
    val_out_byte(out, '.');
    put_uint(out, nanos, width);
}

static void put_time(struct val_out *out, int64_t day_nanos)
{
    uint64_t seconds = (uint64_t)(day_nanos / SECOND_NANOS);
    put_uint(out, seconds / 3600, 2);
    val_out_byte(out, ':');
    put_uint(out, seconds / 60 % 60, 2);
    val_out_byte(out, ':');
    put_uint(out, seconds % 60, 2);
    put_fraction(out, (uint32_t)(day_nanos % SECOND_NANOS));
}

static void put_offset(struct val_out *out, int32_t offset)
{
    if (offset == 0) {
        val_out_byte(out, 'Z');
        return;
    }
    uint32_t seconds = offset < 0 ? (uint32_t)-offset : (uint32_t)offset;
    val_out_byte(out, offset < 0 ? '-' : '+');
    put_uint(out, seconds / 3600, 2);
    val_out_byte(out, ':');
    put_uint(out, seconds / 60 % 60, 2);
    if (seconds % 60 != 0) {
        val_out_byte(out, ':');
        put_uint(out, seconds % 60, 2);
    }
}

static void put_local(struct val_out *out, int64_t seconds, uint32_t nanos)
{
    int64_t days = base_floor_div(seconds, DAY_SECONDS);
    put_date(out, days);
    val_out_byte(out, 'T');
    put_time(out, (seconds - days * DAY_SECONDS) * SECOND_NANOS + nanos);
}

/* Each part has its own sign, as java.time prints them. PT0S when all are zero. */
static void put_duration(struct val_out *out, const uint8_t *raw)
{
    int64_t months = val_rd_i64(raw);
    int64_t days = val_rd_i64(raw + 8);
    int64_t seconds = val_rd_i64(raw + 16);
    int64_t nanos = val_rd_u32(raw + 24);
    // Rounds toward zero, so every part of the time has the sign of the whole.
    if (seconds < 0 && nanos > 0) {
        seconds++;
        nanos -= SECOND_NANOS;
    }
    val_out_byte(out, 'P');
    const struct {
        int64_t amount;
        char unit;
    } parts[] = {
        {months / 12, 'Y'}, {months % 12, 'M'}, {days, 'D'}, {seconds / 3600, 'H'}, {seconds % 3600 / 60, 'M'}};
    bool time = seconds != 0 || nanos != 0;
    for (uint32_t i = 0; i < 5; i++) {
        if (i == 3 && !time && (months != 0 || days != 0)) return;
        if (i == 3) val_out_byte(out, 'T');
        if (parts[i].amount == 0) continue;
        put_int(out, parts[i].amount);
        val_out_byte(out, (uint8_t)parts[i].unit);
    }
    int64_t rest = seconds % 60;
    if (rest == 0 && nanos == 0 && time) return;
    if (rest < 0 || nanos < 0) val_out_byte(out, '-');
    put_uint(out, rest < 0 ? (uint64_t)-rest : (uint64_t)rest, 1);
    put_fraction(out, (uint32_t)(nanos < 0 ? -nanos : nanos));
    val_out_byte(out, 'S');
}

static void put_hex(struct val_out *out, const uint8_t *bytes, uint64_t n)
{
    static const char digits[] = "0123456789abcdef";
    for (uint64_t i = 0; i < n; i++) {
        val_out_byte(out, (uint8_t)digits[bytes[i] >> 4]);
        val_out_byte(out, (uint8_t)digits[bytes[i] & 15]);
    }
}

/* RFC 8259: quotes, backslashes and control characters are escaped. The rest is already UTF-8. */
static void put_json_string(struct val_out *out, cn_slice text)
{
    val_out_byte(out, '"');
    for (uint64_t i = 0; i < text.len; i++) {
        uint8_t byte = text.ptr[i];
        const char *escape = byte == '"'    ? "\\\""
                             : byte == '\\' ? "\\\\"
                             : byte == '\n' ? "\\n"
                             : byte == '\r' ? "\\r"
                             : byte == '\t' ? "\\t"
                                            : nullptr;
        if (escape != nullptr) {
            put_text(out, escape);
        } else if (byte < 0x20) {
            put_text(out, "\\u00");
            put_hex(out, &byte, 1);
        } else {
            val_out_byte(out, byte);
        }
    }
    val_out_byte(out, '"');
}

/* A sink that collects a short text, so that JSON can quote and escape it. */
struct short_sink {
    struct val_sink sink;
    uint32_t len;
    uint8_t bytes[128];
};

static cn_status short_write(struct val_sink *sink, const uint8_t *bytes, uint32_t n)
{
    struct short_sink *text = (struct short_sink *)sink;
    CN_ASSERT(n <= sizeof text->bytes - text->len);
    memcpy(text->bytes + text->len, bytes, n);
    text->len += n;
    return CN_OK;
}

/* The plain text of a scalar that is not a string. JSON quotes those that are not numbers or booleans. */
static cn_status scalar_text(const val_ref *value, struct val_out *out)
{
    const uint8_t *raw = value->u.raw;
    cn_slice zone = {0};
    switch (value->tag) {
    case FMT_TAG_DATE: put_date(out, val_rd_i64(raw)); break;
    case FMT_TAG_LOCAL_TIME: put_time(out, val_rd_i64(raw)); break;
    case FMT_TAG_TIME:
        put_time(out, val_rd_i64(raw));
        put_offset(out, (int32_t)val_rd_u32(raw + 8));
        break;
    case FMT_TAG_LOCAL_DATETIME: put_local(out, val_rd_i64(raw), val_rd_u32(raw + 8)); break;
    case FMT_TAG_DATETIME: {
        int32_t offset = (int32_t)val_rd_u32(raw + 12);
        uint16_t id = (uint16_t)(raw[16] | raw[17] << 8);
        if (id != 0 && !val_tz_name(val_tz_table(), id, &zone)) return CN_ERR_UNKNOWN_ZONE;
        put_local(out, val_rd_i64(raw) + offset, val_rd_u32(raw + 8));
        put_offset(out, offset);
        if (id != 0) {
            val_out_byte(out, '[');
            val_out_put(out, zone.ptr, zone.len);
            val_out_byte(out, ']');
        }
        break;
    }
    case FMT_TAG_DURATION: put_duration(out, raw); break;
    case FMT_TAG_UUID:
        for (uint32_t i = 0; i < 16; i++) {
            if (i == 4 || i == 6 || i == 8 || i == 10) val_out_byte(out, '-');
            put_hex(out, raw + i, 1);
        }
        break;
    case FMT_TAG_BLANK_NODE:
        put_text(out, "_:b");
        put_uint(out, (uint64_t)val_rd_i64(raw), 1);
        break;
    default: return CN_ERR_TYPE;
    }
    return CN_OK;
}

static cn_status quoted(const val_ref *value, uint8_t style, struct val_sink *sink)
{
    struct short_sink text = {.sink.write = short_write};
    struct val_out out = {.sink = style == VAL_TEXT_JSON ? &text.sink : sink};
    CN_TRY(scalar_text(value, &out));
    CN_TRY(val_out_flush(&out));
    if (style != VAL_TEXT_JSON) return CN_OK;
    out = (struct val_out){.sink = sink};
    put_json_string(&out, (cn_slice){text.bytes, text.len});
    return val_out_flush(&out);
}

cn_status val_text(const val_ref *value, uint8_t style, struct val_sink *sink)
{
    if (style != VAL_TEXT_PLAIN && style != VAL_TEXT_JSON) return CN_ERR_ARGUMENT;
    bool json = style == VAL_TEXT_JSON;
    struct val_out out = {.sink = sink};
    switch (value->tag) {
    case FMT_TAG_NULL:
    case FMT_TAG_UNBOUND: put_text(&out, "null"); break;
    case FMT_TAG_FALSE: put_text(&out, "false"); break;
    case FMT_TAG_TRUE: put_text(&out, "true"); break;
    case FMT_TAG_INTEGER:
    case FMT_TAG_DECIMAL: return val_dec_sci_text(value, sink);
    case FMT_TAG_FLOAT:
        // JSON has no NaN or infinities, so they become the strings that float text reads back.
        if (json && !__builtin_isfinite(value->u.f)) {
            put_text(&out, __builtin_isnan(value->u.f) ? "\"NaN\"" : value->u.f > 0 ? "\"Infinity\"" : "\"-Infinity\"");
            break;
        }
        return val_float_text(value->u.f, sink);
    case FMT_TAG_STRING:
    case FMT_TAG_IRI:
    case FMT_TAG_RDF_LITERAL: {
        cn_slice text = value->u.s;
        if (value->tag == FMT_TAG_RDF_LITERAL) {
            base_cursor body = {text.ptr, text.ptr + text.len};
            bool ok = base_rd_leb128(&body, &text.len) && base_cursor_remaining(&body) >= text.len;
            CN_ASSERT(ok);
            text.ptr = body.p;
        }
        if (json)
            put_json_string(&out, text);
        else
            val_out_put(&out, text.ptr, text.len);
        break;
    }
    case FMT_TAG_BYTES:
        if (json) val_out_byte(&out, '"');
        put_hex(&out, value->u.s.ptr, value->u.s.len);
        if (json) val_out_byte(&out, '"');
        break;
    case FMT_TAG_LOB_REF: return CN_ERR_UNSUPPORTED;
    default: return quoted(value, style, sink);
    }
    return val_out_flush(&out);
}

/* Temporal text back to a value. */
struct scan {
    const uint8_t *p;
    const uint8_t *end;
};

static bool take(struct scan *scan, uint8_t byte)
{
    if (scan->p == scan->end || *scan->p != byte) return false;
    scan->p++;
    return true;
}

/* Reads between min and max digits. false on fewer digits or on overflow. */
static bool digits(struct scan *scan, uint32_t min, uint32_t max, uint64_t *value, uint32_t *n)
{
    *value = 0;
    for (*n = 0; *n < max && scan->p != scan->end && *scan->p >= '0' && *scan->p <= '9'; (*n)++, scan->p++)
        *value = *value * 10 + (uint64_t)(*scan->p - '0');
    return *n >= min;
}

static bool exact(struct scan *scan, uint32_t count, uint64_t *value)
{
    uint32_t n = 0;
    return digits(scan, count, count, value, &n);
}

static bool date_read(struct scan *scan, int64_t *days)
{
    bool negative = take(scan, '-');
    bool sign = negative || take(scan, '+');
    uint64_t year = 0;
    uint64_t month = 0;
    uint64_t day = 0;
    uint32_t n = 0;
    if (!digits(scan, 4, sign ? 9 : 4, &year, &n) || !take(scan, '-') || !exact(scan, 2, &month) || !take(scan, '-') ||
        !exact(scan, 2, &day))
        return false;
    return val_date_from_civil(negative ? -(int64_t)year : (int64_t)year, (uint32_t)month, (uint32_t)day, days);
}

/* HH:MM, then :SS and a fraction of one to nine digits. */
static bool time_read(struct scan *scan, int64_t *day_nanos)
{
    uint64_t hour = 0;
    uint64_t minute = 0;
    uint64_t second = 0;
    uint64_t fraction = 0;
    uint32_t n = 9;
    if (!exact(scan, 2, &hour) || !take(scan, ':') || !exact(scan, 2, &minute)) return false;
    if (take(scan, ':') && (!exact(scan, 2, &second) || (take(scan, '.') && !digits(scan, 1, 9, &fraction, &n))))
        return false;
    for (; n < 9; n++) fraction *= 10;
    *day_nanos = (int64_t)((hour * 3600 + minute * 60 + second) * SECOND_NANOS + fraction);
    return hour < 24 && minute < 60 && second < 60;
}

static bool offset_read(struct scan *scan, int32_t *offset)
{
    *offset = 0;
    if (take(scan, 'Z')) return true;
    bool negative = take(scan, '-');
    if (!negative && !take(scan, '+')) return false;
    uint64_t hour = 0;
    uint64_t minute = 0;
    uint64_t second = 0;
    if (!exact(scan, 2, &hour) || !take(scan, ':') || !exact(scan, 2, &minute)) return false;
    if (take(scan, ':') && !exact(scan, 2, &second)) return false;
    uint64_t total = hour * 3600 + minute * 60 + second;
    *offset = negative ? -(int32_t)total : (int32_t)total;
    return minute < 60 && second < 60;
}

/* [-]digits and a unit, the units in order; only seconds take a fraction. */
static bool duration_read(struct scan *scan, uint8_t *raw)
{
    static const char units[] = "YMDHMS";
    int64_t parts[6] = {0};
    int64_t fraction = 0;
    bool time = false;
    uint32_t next = 0;
    if (!take(scan, 'P') || scan->p == scan->end) return false;
    while (scan->p != scan->end) {
        if (!time && take(scan, 'T')) {
            time = true;
            next = next < 3 ? 3 : next;
            continue;
        }
        bool negative = take(scan, '-');
        uint64_t whole = 0;
        uint64_t nanos = 0;
        uint32_t n = 0;
        uint32_t width = 9;
        if (!digits(scan, 1, 18, &whole, &n)) return false;
        bool point = take(scan, '.') && digits(scan, 1, 9, &nanos, &width);
        for (; width < 9; width++) nanos *= 10;
        uint32_t unit = next;
        while (unit < (time ? 6u : 3u) && (scan->p == scan->end || *scan->p != (uint8_t)units[unit])) unit++;
        if (unit == (time ? 6u : 3u) || (point && unit != 5)) return false;
        scan->p++;
        parts[unit] = negative ? -(int64_t)whole : (int64_t)whole;
        fraction = unit == 5 && negative ? -(int64_t)nanos : unit == 5 ? (int64_t)nanos : fraction;
        next = unit + 1;
    }
    if (time && next == 3) return false;
    int64_t months = 0;
    int64_t seconds = 0;
    bool ok = !ckd_mul(&months, parts[0], 12) && !ckd_add(&months, months, parts[1]) &&
              !ckd_mul(&parts[3], parts[3], 3600) && !ckd_mul(&parts[4], parts[4], 60) &&
              !ckd_add(&seconds, parts[3], parts[4]) && !ckd_add(&seconds, seconds, parts[5]) &&
              (fraction >= 0 || !ckd_sub(&seconds, seconds, 1));
    base_put_le_n(raw, (uint64_t)months, 8);
    base_put_le_n(raw + 8, (uint64_t)parts[2], 8);
    base_put_le_n(raw + 16, (uint64_t)seconds, 8);
    base_put_le_n(raw + 24, (uint64_t)(fraction < 0 ? fraction + SECOND_NANOS : fraction), 4);
    return ok;
}

/* Datetime's instant from local time and offset, with zone, offset must be the zone's there. A zone with no offset
 * takes the zone's, as datetime() does: the earlier one in an overlap, past a gap. */
static cn_status zoned_read(struct scan *scan, int64_t local, bool has_offset, int32_t offset, uint8_t *raw)
{
    uint16_t id = 0;
    int64_t utc = local - offset;
    if (take(scan, '[')) {
        const uint8_t *name = scan->p;
        while (scan->p != scan->end && *scan->p != ']') scan->p++;
        if (!val_tz_find(val_tz_table(), (cn_slice){name, (uint64_t)(scan->p - name)}, &id) || !take(scan, ']'))
            return CN_ERR_ARGUMENT;
        int32_t actual = 0;
        CN_TRY(val_tz_local(val_tz_table(), id, local, has_offset ? offset : INT32_MIN, &utc, &actual));
        if (has_offset && actual != offset) return CN_ERR_ARGUMENT;
        offset = actual;
    } else if (!has_offset) {
        return CN_ERR_ARGUMENT;
    }
    base_put_le_n(raw, (uint64_t)utc, 8);
    base_put_le_n(raw + 12, (uint64_t)(uint32_t)offset, 4);
    base_put_le_n(raw + 16, id, 2);
    return CN_OK;
}

cn_status val_temporal_parse(uint8_t tag, cn_slice text, struct val_sink *sink)
{
    struct scan scan = {text.ptr, text.ptr + text.len};
    val_ref value = {.tag = tag};
    uint8_t *raw = value.u.raw;
    int64_t days = 0;
    int64_t day_nanos = 0;
    int32_t offset = 0;
    bool ok = false;
    switch (tag) {
    case FMT_TAG_DATE:
        ok = date_read(&scan, &days);
        base_put_le_n(raw, (uint64_t)days, 8);
        break;
    case FMT_TAG_LOCAL_TIME:
    case FMT_TAG_TIME:
        ok = time_read(&scan, &day_nanos) && (tag == FMT_TAG_LOCAL_TIME || offset_read(&scan, &offset));
        base_put_le_n(raw, (uint64_t)day_nanos, 8);
        base_put_le_n(raw + 8, (uint64_t)(uint32_t)offset, 4);
        break;
    case FMT_TAG_LOCAL_DATETIME:
    case FMT_TAG_DATETIME: {
        ok = date_read(&scan, &days) && take(&scan, 'T') && time_read(&scan, &day_nanos);
        int64_t local = days * DAY_SECONDS + day_nanos / SECOND_NANOS;
        base_put_le_n(raw + 8, (uint64_t)(day_nanos % SECOND_NANOS), 4);
        if (tag == FMT_TAG_LOCAL_DATETIME) {
            base_put_le_n(raw, (uint64_t)local, 8);
            break;
        }
        const bool has_offset = scan.p == scan.end || *scan.p != '[';
        ok = ok && (!has_offset || offset_read(&scan, &offset));
        if (ok) CN_TRY(zoned_read(&scan, local, has_offset, offset, raw));
        break;
    }
    case FMT_TAG_DURATION: ok = duration_read(&scan, raw); break;
    default: return CN_ERR_TYPE;
    }
    if (!ok || scan.p != scan.end || !val_temporal_valid(tag, raw)) return CN_ERR_ARGUMENT;
    return val_encode(&value, sink);
}
