/* u_fn_temporal_construct: date, localtime, time, localdatetime and datetime built from maps, from other temporals,
 * from the epoch and from the clock, with the zone rules and the errors for bad components. u_fn_temporal_parse: the
 * ISO 8601 text forms that the TCK uses, and malformed text. u_fn_temporal_truncate: <type>.truncate for each unit,
 * with and without a map of fields. u_fn_temporal_fields: fn_temporal_field over every accessor of a temporal and a
 * duration. u_fn_temporal_arith: temporal plus and minus duration, duration plus and minus duration, and duration times
 * and over a number. u_fn_duration: durations from maps and text, with fractions cascading down, duration.between and
 * the in* forms. Rows are TCK rows (Temporal1-10) written as step programs. Steps are separated by ';', and each is
 * "name|arg|arg", where an argument is a literal, a flat map of literals, or $n for the result of step n. The names +,
 * -, * and / are the arithmetic helpers, and .name is a field. A want of !type, !arg or !none is a failure with
 * CN_ERR_TYPE, CN_ERR_ARGUMENT or CN_ERR_NOT_FOUND. */
#include "fn_test.h"

#include <stdlib.h>

struct row {
    const char *want;
    const char *program;
};

enum : uint32_t { STEPS_MAX = 8, ARGS_MAX = 4 };

static val_ref results[STEPS_MAX];

static const char *literal_end(const char *pos)
{
    if (*pos == '\'') {
        const char *close = strchr(pos + 1, '\'');
        return close == nullptr ? pos + strlen(pos) : close + 1;
    }
    while (*pos != 0 && strchr(",}|;", *pos) == nullptr) pos++;
    return pos;
}

/* One literal or $n. Its text points into the program, which outlives the call. */
static val_ref scalar(const char *pos, const char *end)
{
    if (*pos == '$') return results[strtol(pos + 1, nullptr, 10)];
    if (*pos == '\'')
        return (val_ref){.tag = FMT_TAG_STRING, .u.s = {(const uint8_t *)pos + 1, (uint64_t)(end - pos - 2)}};
    if (strncmp(pos, "null", 4) == 0) return (val_ref){.tag = FMT_TAG_NULL};
    bool real = false;
    for (const char *cur = pos; cur < end; cur++) real = real || *cur == '.';
    return real ? fn_f(strtod(pos, nullptr)) : fn_i(strtoll(pos, nullptr, 10));
}

/* {key: literal, ...} as a map value. */
static bool map_of(const char **pos, val_ref *out)
{
    struct fn_out map;
    const char *cur = *pos + 1;
    bool ok = true;
    fn_out_init(&map, &fixture.ctx, FMT_TAG_MAP);
    while (ok && *cur != '}' && *cur != 0) {
        const char *colon = strchr(cur, ':');
        ok = colon != nullptr && fn_out_key(&map, (const uint8_t *)cur, (uint64_t)(colon - cur)) == CN_OK;
        if (!ok) break;
        cur = colon + 2;
        const char *end = literal_end(cur);
        val_ref value = scalar(cur, end);
        ok = fn_out_item(&map, &value) == CN_OK;
        cur = *end == ',' ? end + 2 : end;
    }
    *pos = *cur == '}' ? cur + 1 : cur;
    if (ok) return fn_out_end(&map, out) == CN_OK;
    fn_out_close(&map);
    return false;
}

static cn_status step(const char *name, size_t len, const val_ref *args, uint32_t n, val_ref *out)
{
    char fname[64] = {0};
    memcpy(fname, name, len < sizeof fname - 1 ? len : sizeof fname - 1);
    if (fname[0] == '.')
        return fn_temporal_field(&fixture.ctx, &args[0], (cn_slice){(const uint8_t *)name + 1, len - 1}, out);
    if (strcmp(fname, "+") == 0) return fn_temporal_add(&fixture.ctx, &args[0], &args[1], out);
    if (strcmp(fname, "-") == 0) return fn_temporal_sub(&fixture.ctx, &args[0], &args[1], out);
    if (strcmp(fname, "*") == 0) return fn_duration_mul(&fixture.ctx, &args[0], &args[1], out);
    if (strcmp(fname, "/") == 0) return fn_duration_div(&fixture.ctx, &args[0], &args[1], out);
    return fn_call(fname, args, n, out);
}

/* Runs the steps. *last is the result of the last step. */
static cn_status run_steps(const char *pos, const val_ref **last)
{
    cn_status status = CN_OK;
    uint32_t count = 0;
    while (status == CN_OK && *pos != 0 && count < STEPS_MAX) {
        const char *name = pos;
        val_ref args[ARGS_MAX];
        uint32_t n = 0;
        while (*pos != 0 && *pos != '|' && *pos != ';') pos++;
        size_t len = (size_t)(pos - name);
        while (*pos == '|' && n < ARGS_MAX) {
            pos++;
            if (*pos == '{') {
                if (!map_of(&pos, &args[n++])) return CN_ERR_INTERNAL;
                continue;
            }
            const char *end = literal_end(pos);
            args[n++] = scalar(pos, end);
            pos = end;
        }
        status = step(name, len, args, n, &results[count]);
        *last = &results[count++];
        if (*pos == ';') pos++;
    }
    return status;
}

static void render(const val_ref *value, char *text, size_t cap)
{
    struct fn_render out = {{fn_render_write}, text, 0, cap};
    text[0] = 0;
    if (fn_render_value(&out, value) != CN_OK) fn_put(&out, "<render failed>");
}

/* The TCK writes a temporal as text in its shortest form ('12:00' for 12:00:00), so want is that text as read by the
 * constructor of the result's own type. */
static bool same_temporal(const val_ref *got, const char *want)
{
    static const char *const names[] = {[FMT_TAG_DATE] = "date",         [FMT_TAG_LOCAL_TIME] = "localtime",
                                        [FMT_TAG_TIME] = "time",         [FMT_TAG_LOCAL_DATETIME] = "localdatetime",
                                        [FMT_TAG_DATETIME] = "datetime", [FMT_TAG_DURATION] = "duration"};
    char got_text[160], want_text[160] = {0};
    size_t len = strlen(want) - 2;
    val_ref text = {.tag = FMT_TAG_STRING, .u.s = {(const uint8_t *)want + 1, len}}, value;
    render(got, got_text, sizeof got_text);
    if (strlen(got_text) == len && memcmp(got_text, want + 1, len) == 0) return true;
    const char *name = got->tag < sizeof names / sizeof names[0] ? names[got->tag] : nullptr;
    if (name != nullptr && fn_call(name, &text, 1, &value) == CN_OK) render(&value, want_text, sizeof want_text);
    if (strcmp(got_text, want_text) == 0) return true;
    printf("  got %s, want %s\n", got_text, want);
    return false;
}

static bool result_is(cn_status status, const val_ref *got, const char *want)
{
    if (want[0] == '!') {
        cn_status code = strcmp(want, "!type") == 0   ? CN_ERR_TYPE
                         : strcmp(want, "!none") == 0 ? CN_ERR_NOT_FOUND
                                                      : CN_ERR_ARGUMENT;
        if (status == code) return true;
        printf("  status %u, want %s\n", status, want);
        return false;
    }
    if (status != CN_OK) {
        printf("  status %u %s\n", status, fixture.base.error.message);
        return false;
    }
    if (want[0] == '\'' && fn_tag(got) != FMT_TAG_STRING) return same_temporal(got, want);
    return fn_is(got, want);
}

/* One row in one evaluation, so each step's result keeps its bytes until the row is checked. */
static cn_status row_body(const void *arg, val_ref *out)
{
    const struct row *row = arg;
    const val_ref *last = nullptr;
    cn_status status = run_steps(row->program, &last);
    *out = fn_i(result_is(status, last, row->want));
    return CN_OK;
}

static bool check_rows(const struct row *rows, size_t n)
{
    bool ok = true;
    for (size_t i = 0; i < n; i++) {
        val_ref good;
        if (fn_in_eval(row_body, &rows[i], &good) == CN_OK && good.u.i != 0) continue;
        printf("  in %s\n", rows[i].program);
        ok = false;
    }
    return ok;
}

#define CHECK_ROWS(rows) check_rows(rows, sizeof(rows) / sizeof((rows)[0]))

static const struct row *current_rows;
static size_t current_n;

static void rows_body(void *, uint32_t, int *failed)
{
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    CN_CHECK(check_rows(current_rows, current_n));
    CN_CHECK(exec_test_close(&fixture));
}

static bool run_rows(const struct row *rows, size_t n)
{
    current_rows = rows;
    current_n = n;
    return fn_run(rows_body);
}

#define RUN_ROWS(rows) run_rows(rows, sizeof(rows) / sizeof((rows)[0]))

static const struct row construct_rows[] = {
    {"'1816-01-01'", "date|{year: 1816, week: 1}"},
    {"'1817-12-22'", "date|{year: 1817, week: 52}"},
    {"'1819-01-04'", "date|{year: 1819, week: 1}"},
    {"'1817-01-07'", "date|'1816-12-31';date|{date: $0, year: 1817, week: 2}"},
    {"'1816-01-01T00:00'", "localdatetime|{year: 1816, week: 1}"},
    {"'1817-12-22T00:00'", "localdatetime|{year: 1817, week: 52}"},
    {"'1819-01-04T00:00'", "localdatetime|{year: 1819, week: 1}"},
    {"'1817-01-07T00:00'", "date|'1816-12-31';localdatetime|{date: $0, year: 1817, week: 2}"},
    {"'1816-01-01T00:00Z'", "datetime|{year: 1816, week: 1}"},
    {"'1817-12-22T00:00Z'", "datetime|{year: 1817, week: 52}"},
    {"'1819-01-04T00:00Z'", "datetime|{year: 1819, week: 1}"},
    {"'1817-01-07T00:00Z'", "date|'1816-12-31';datetime|{date: $0, year: 1817, week: 2}"},
    {"'1984-10-11'", "date|{year: 1984, month: 10, day: 11}"},
    {"'1984-03-07'", "date|{year: 1984, week: 10, dayOfWeek: 3}"},
    {"'1984-07-20'", "date|{year: 1984, ordinalDay: 202}"},
    {"'1984-07-01'", "date|{year: 1984, quarter: 3}"},
    {"'12:31:14.123456789'",
     "localtime|{hour: 12, minute: 31, second: 14, nanosecond: 789, millisecond: 123, microsecond: 456}"},
    {"'12:31:14.645876'", "localtime|{hour: 12, minute: 31, second: 14, microsecond: 645876}"},
    {"'12:31:14'", "localtime|{hour: 12, minute: 31, second: 14}"},
    {"'12:00'", "localtime|{hour: 12}"},
    {"'12:31:14.123456789Z'",
     "time|{hour: 12, minute: 31, second: 14, nanosecond: 789, millisecond: 123, microsecond: 456}"},
    {"'12:31:14.645Z'", "time|{hour: 12, minute: 31, second: 14, millisecond: 645}"},
    {"'12:31:14.645876+01:00'", "time|{hour: 12, minute: 31, second: 14, microsecond: 645876, timezone: '+01:00'}"},
    {"'12:00+01:00'", "time|{hour: 12, timezone: '+01:00'}"},
    {"'1984-10-11T12:31:14.123456789'", "localdatetime|{year: 1984, month: 10, day: 11, hour: 12, minute: 31, second: "
                                        "14, nanosecond: 789, millisecond: 123, microsecond: 456}"},
    {"'1984-03-07T12:31:14.645876'",
     "localdatetime|{year: 1984, week: 10, dayOfWeek: 3, hour: 12, minute: 31, second: 14, microsecond: 645876}"},
    {"'1984-07-20T12:31'", "localdatetime|{year: 1984, ordinalDay: 202, hour: 12, minute: 31}"},
    {"'1984-01-01T00:00'", "localdatetime|{year: 1984}"},
    {"'1984-10-11T12:31:14.123456789Z'", "datetime|{year: 1984, month: 10, day: 11, hour: 12, minute: 31, second: 14, "
                                         "nanosecond: 789, millisecond: 123, microsecond: 456}"},
    {"'1984-03-07T12:31:14.645Z'",
     "datetime|{year: 1984, week: 10, dayOfWeek: 3, hour: 12, minute: 31, second: 14, millisecond: 645}"},
    {"'1984-07-20T12:31Z'", "datetime|{year: 1984, ordinalDay: 202, hour: 12, minute: 31}"},
    {"'1984-01-01T00:00Z'", "datetime|{year: 1984}"},
    {"'1984-10-11T12:31:14.645876123+01:00'", "datetime|{year: 1984, month: 10, day: 11, hour: 12, minute: 31, second: "
                                              "14, nanosecond: 645876123, timezone: '+01:00'}"},
    {"'1984-03-07T12:31:14.645+01:00'", "datetime|{year: 1984, week: 10, dayOfWeek: 3, hour: 12, minute: 31, second: "
                                        "14, millisecond: 645, timezone: '+01:00'}"},
    {"'1984-07-20T12:00+01:00'", "datetime|{year: 1984, ordinalDay: 202, hour: 12, timezone: '+01:00'}"},
    {"'1984-01-01T00:00+01:00'", "datetime|{year: 1984, timezone: '+01:00'}"},
    {"'1984-10-11T12:31:14.645876123+01:00[Europe/Stockholm]'",
     "datetime|{year: 1984, month: 10, day: 11, hour: 12, minute: 31, second: 14, nanosecond: 645876123, timezone: "
     "'Europe/Stockholm'}"},
    {"'1984-03-07T12:31:14.645+01:00[Europe/Stockholm]'",
     "datetime|{year: 1984, week: 10, dayOfWeek: 3, hour: 12, minute: 31, second: 14, millisecond: 645, timezone: "
     "'Europe/Stockholm'}"},
    {"'1984-07-20T12:00+02:00[Europe/Stockholm]'",
     "datetime|{year: 1984, ordinalDay: 202, hour: 12, timezone: 'Europe/Stockholm'}"},
    {"'1984-01-01T00:00+01:00[Europe/Stockholm]'", "datetime|{year: 1984, timezone: 'Europe/Stockholm'}"},
    {"'1984-11-11'", "date|{year: 1984, month: 11, day: 11};date|$0"},
    {"'1984-11-11'",
     "localdatetime|{year: 1984, month: 11, day: 11, hour: 12, minute: 31, second: 14, nanosecond: 645876123};date|$0"},
    {"'1984-08-11'", "localdatetime|{year: 1984, month: 11, day: 11, hour: 12, minute: 31, second: 14, nanosecond: "
                     "645876123};date|{date: $0, quarter: 3}"},
    {"'1984-08-11'",
     "datetime|{year: 1984, month: 11, day: 11, hour: 12, timezone: '+01:00'};date|{date: $0, quarter: 3}"},
    {"'12:31:14.645876123'", "localtime|{hour: 12, minute: 31, second: 14, nanosecond: 645876123};localtime|$0"},
    {"'12:31:14.645876'",
     "time|{hour: 12, minute: 31, second: 14, microsecond: 645876, timezone: '+01:00'};localtime|{time: $0}"},
    {"'12:31:14.645'", "localdatetime|{year: 1984, week: 10, dayOfWeek: 3, hour: 12, minute: 31, second: 14, "
                       "millisecond: 645};localtime|{time: $0}"},
    {"'12:00:42'",
     "datetime|{year: 1984, month: 10, day: 11, hour: 12, timezone: '+01:00'};localtime|{time: $0, second: 42}"},
    {"'12:31:14.645876123Z'", "localtime|{hour: 12, minute: 31, second: 14, nanosecond: 645876123};time|$0"},
    {"'12:31:14.645876+01:00'",
     "time|{hour: 12, minute: 31, second: 14, microsecond: 645876, timezone: '+01:00'};time|{time: $0}"},
    {"'12:31:42.645Z'", "localdatetime|{year: 1984, week: 10, dayOfWeek: 3, hour: 12, minute: 31, second: 14, "
                        "millisecond: 645};time|{time: $0, second: 42}"},
    {"'16:00:42+05:00'", "datetime|{year: 1984, month: 10, day: 11, hour: 12, timezone: "
                         "'Europe/Stockholm'};time|{time: $0, second: 42, timezone: '+05:00'}"},
    {"'1984-10-11T10:10:10'",
     "date|{year: 1984, month: 10, day: 11};localdatetime|{date: $0, hour: 10, minute: 10, second: 10}"},
    {"'1984-03-07T10:10:10'", "localdatetime|{year: 1984, week: 10, dayOfWeek: 3, hour: 12, minute: 31, second: 14, "
                              "millisecond: 645};localdatetime|{date: $0, hour: 10, minute: 10, second: 10}"},
    {"'1984-03-28T10:10:10'", "localdatetime|{year: 1984, week: 10, dayOfWeek: 3, hour: 12, minute: 31, second: 14, "
                              "millisecond: 645};localdatetime|{date: $0, day: 28, hour: 10, minute: 10, second: 10}"},
    {"'1984-10-28T10:10:10'", "datetime|{year: 1984, month: 10, day: 11, hour: 12, timezone: "
                              "'+01:00'};localdatetime|{date: $0, day: 28, hour: 10, minute: 10, second: 10}"},
    {"'1984-10-11T12:31:14.645876123'", "localtime|{hour: 12, minute: 31, second: 14, nanosecond: "
                                        "645876123};localdatetime|{year: 1984, month: 10, day: 11, time: $0}"},
    {"'1984-10-11T12:31:14.645876'", "time|{hour: 12, minute: 31, second: 14, microsecond: 645876, timezone: "
                                     "'+01:00'};localdatetime|{year: 1984, month: 10, day: 11, time: $0}"},
    {"'1984-10-11T12:31:42.645'",
     "localdatetime|{year: 1984, week: 10, dayOfWeek: 3, hour: 12, minute: 31, second: 14, millisecond: "
     "645};localdatetime|{year: 1984, month: 10, day: 11, time: $0, second: 42}"},
    {"'1984-10-11T12:00:42'", "datetime|{year: 1984, month: 10, day: 11, hour: 12, timezone: "
                              "'+01:00'};localdatetime|{year: 1984, month: 10, day: 11, time: $0, second: 42}"},
    {"'1984-10-11T12:31:14.645876123'", "date|{year: 1984, month: 10, day: 11};localtime|{hour: 12, minute: 31, "
                                        "second: 14, nanosecond: 645876123};localdatetime|{date: $0, time: $1}"},
    {"'1984-03-07T12:31:14.645876123'",
     "localdatetime|{year: 1984, week: 10, dayOfWeek: 3, hour: 12, minute: 31, second: 14, millisecond: "
     "645};localtime|{hour: 12, minute: 31, second: 14, nanosecond: 645876123};localdatetime|{date: $0, time: $1}"},
    {"'1984-03-28T12:00:42'", "localdatetime|{year: 1984, week: 10, dayOfWeek: 3, hour: 12, minute: 31, second: 14, "
                              "millisecond: 645};datetime|{year: 1984, month: 10, day: 11, hour: 12, timezone: "
                              "'+01:00'};localdatetime|{date: $0, time: $1, day: 28, second: 42}"},
    {"'1984-10-28T12:00:42'",
     "datetime|{year: 1984, month: 10, day: 11, hour: 12, timezone: '+01:00'};datetime|{year: 1984, month: 10, day: "
     "11, hour: 12, timezone: '+01:00'};localdatetime|{date: $0, time: $1, day: 28, second: 42}"},
    {"'1984-03-07T12:31:14.645'", "localdatetime|{year: 1984, week: 10, dayOfWeek: 3, hour: 12, minute: 31, second: "
                                  "14, millisecond: 645};localdatetime|$0"},
    {"'1984-03-28T12:31:42.645'", "localdatetime|{year: 1984, week: 10, dayOfWeek: 3, hour: 12, minute: 31, second: "
                                  "14, millisecond: 645};localdatetime|{datetime: $0, day: 28, second: 42}"},
    {"'1984-10-11T12:00'", "datetime|{year: 1984, month: 10, day: 11, hour: 12, timezone: '+01:00'};localdatetime|$0"},
    {"'1984-10-28T12:00:42'", "datetime|{year: 1984, month: 10, day: 11, hour: 12, timezone: "
                              "'+01:00'};localdatetime|{datetime: $0, day: 28, second: 42}"},
    {"'1984-10-11T10:10:10Z'",
     "date|{year: 1984, month: 10, day: 11};datetime|{date: $0, hour: 10, minute: 10, second: 10}"},
    {"'1984-03-07T10:10:10Z'", "localdatetime|{year: 1984, week: 10, dayOfWeek: 3, hour: 12, minute: 31, second: 14, "
                               "millisecond: 645};datetime|{date: $0, hour: 10, minute: 10, second: 10}"},
    {"'1984-03-28T10:10:10-10:00[Pacific/Honolulu]'",
     "localdatetime|{year: 1984, week: 10, dayOfWeek: 3, hour: 12, minute: 31, second: 14, millisecond: "
     "645};datetime|{date: $0, day: 28, hour: 10, minute: 10, second: 10, timezone: 'Pacific/Honolulu'}"},
    {"'1984-10-28T10:10:10-10:00[Pacific/Honolulu]'",
     "datetime|{year: 1984, month: 10, day: 11, hour: 12, timezone: '+01:00'};datetime|{date: $0, day: 28, hour: 10, "
     "minute: 10, second: 10, timezone: 'Pacific/Honolulu'}"},
    {"'1984-10-11T12:31:14.645876123Z'", "localtime|{hour: 12, minute: 31, second: 14, nanosecond: "
                                         "645876123};datetime|{year: 1984, month: 10, day: 11, time: $0}"},
    {"'1984-10-11T16:31:14.645876+05:00'",
     "time|{hour: 12, minute: 31, second: 14, microsecond: 645876, timezone: '+01:00'};datetime|{year: 1984, month: "
     "10, day: 11, time: $0, timezone: '+05:00'}"},
    {"'1984-10-11T12:31:42.645Z'",
     "localdatetime|{year: 1984, week: 10, dayOfWeek: 3, hour: 12, minute: 31, second: 14, millisecond: "
     "645};datetime|{year: 1984, month: 10, day: 11, time: $0, second: 42}"},
    {"'1984-10-11T01:00:42-10:00[Pacific/Honolulu]'",
     "datetime|{year: 1984, month: 10, day: 11, hour: 12, timezone: 'Europe/Stockholm'};datetime|{year: 1984, month: "
     "10, day: 11, time: $0, second: 42, timezone: 'Pacific/Honolulu'}"},
    {"'1984-10-11T12:31:14.645876123Z'", "date|{year: 1984, month: 10, day: 11};localtime|{hour: 12, minute: 31, "
                                         "second: 14, nanosecond: 645876123};datetime|{date: $0, time: $1}"},
    {"'1984-03-07T12:31:14.645876123Z'",
     "localdatetime|{year: 1984, week: 10, dayOfWeek: 3, hour: 12, minute: 31, second: 14, millisecond: "
     "645};localtime|{hour: 12, minute: 31, second: 14, nanosecond: 645876123};datetime|{date: $0, time: $1}"},
    {"'1984-03-28T00:00:42-10:00[Pacific/Honolulu]'",
     "localdatetime|{year: 1984, week: 10, dayOfWeek: 3, hour: 12, minute: 31, second: 14, millisecond: "
     "645};datetime|{year: 1984, month: 10, day: 11, hour: 12, timezone: 'Europe/Stockholm'};datetime|{date: $0, time: "
     "$1, day: 28, second: 42, timezone: 'Pacific/Honolulu'}"},
    {"'1984-10-28T01:00:42-10:00[Pacific/Honolulu]'",
     "datetime|{year: 1984, month: 10, day: 11, hour: 12, timezone: '+01:00'};datetime|{year: 1984, month: 10, day: "
     "11, hour: 12, timezone: 'Europe/Stockholm'};datetime|{date: $0, time: $1, day: 28, second: 42, timezone: "
     "'Pacific/Honolulu'}"},
    {"'1984-03-07T12:31:14.645Z'", "localdatetime|{year: 1984, week: 10, dayOfWeek: 3, hour: 12, minute: 31, second: "
                                   "14, millisecond: 645};datetime|$0"},
    {"'1984-03-28T12:31:42.645Z'", "localdatetime|{year: 1984, week: 10, dayOfWeek: 3, hour: 12, minute: 31, second: "
                                   "14, millisecond: 645};datetime|{datetime: $0, day: 28, second: 42}"},
    {"'1984-10-11T12:00+01:00[Europe/Stockholm]'",
     "datetime|{year: 1984, month: 10, day: 11, hour: 12, timezone: 'Europe/Stockholm'};datetime|{datetime: $0}"},
    {"'1984-10-28T01:00:42-10:00[Pacific/Honolulu]'",
     "datetime|{year: 1984, month: 10, day: 11, hour: 12, timezone: 'Europe/Stockholm'};datetime|{datetime: $0, day: "
     "28, second: 42, timezone: 'Pacific/Honolulu'}"},
    {"'1970-01-05T19:46:19.999999999Z'", "datetime.fromepoch|416779|999999999"},
    {"'1977-07-15T13:34:33.987Z'", "datetime.fromepochmillis|237821673987"},
    {"'1970-01-05T19:46:19.999999999Z'", "datetime|{epochSeconds: 416779, nanosecond: 999999999}"},
    {"'1977-07-15T14:34:33.987+01:00[Europe/Stockholm]'",
     "datetime|{epochMillis: 237821673987, timezone: 'Europe/Stockholm'}"},
    {"'1969-12-31T23:59:59.999Z'", "datetime.fromepochmillis|-1"},
    {"'1969-12-31T23:59:58.5Z'", "datetime.fromepochmillis|-1500"},
    {"-500", "datetime|'1969-12-31T23:59:59.5Z';.epochMillis|$0"},
    {"'2021-02-28'", "date|'2020-02-29';date|{date: $0, year: 2021}"},
    {"'2020-12-28'", "date|'2020-W53-1'"},
    {"!arg", "date|'2021-W53-1'"},
    {"!arg", "datetime|{epochSeconds: 9223372036854775807}"},
    {"null", "date|null"},
    {"null", "datetime.truncate|'day'|null"},
    {"null", "duration.between|null|null"},
    {"!arg", "date|{year: 1984, month: 13}"},
    {"!arg", "date|{year: 1984, month: 2, day: 30}"},
    {"!arg", "date|{year: 1984, day: 11}"},
    {"!arg", "date|{month: 1}"},
    {"!arg", "date|{year: 1984, week: 1, month: 2}"},
    {"!arg", "date|{year: 1984, week: 53}"},
    {"!arg", "date|{year: 1984, ordinalDay: 367}"},
    {"!arg", "date|{year: 1984, quarter: 5}"},
    {"!arg", "date|{year: 1984, hour: 1}"},
    {"!arg", "date|{year: 1000000000}"},
    {"!arg", "date|{year: 1984, flavour: 1}"},
    {"!type", "date|{year: '1984'}"},
    {"!type", "date|1984"},
    {"!arg", "localtime|{minute: 1}"},
    {"!arg", "localtime|{hour: 12, second: 1}"},
    {"!arg", "localtime|{hour: 24}"},
    {"!arg", "localtime|{hour: 12, minute: 0, second: 0, millisecond: 1, microsecond: 1000}"},
    {"!arg", "localtime|{hour: 12, timezone: '+01:00'}"},
    {"!arg", "localtime|{hour: 12, year: 1984}"},
    {"!arg", "datetime|{year: 1984, timezone: 'Mars/Olympus'}"},
    {"!arg", "datetime|{year: 1984, timezone: '+19:00'}"},
    {"!arg", "localdatetime|{epochSeconds: 1}"},
    {"!arg", "date|{year: 1984};datetime|{datetime: $0, date: $0}"},
    {"!type", "localtime|{hour: 1};date|{date: $0}"},
    {"!arg", "datetime.fromepoch|9223372036854775807|0"},
};

/* The clock and default zone of the statement: 1984-11-11T11:31:14.645876123Z in Europe/Stockholm. */
static const struct row clock_rows[] = {
    {"'1984-11-11T12:31:14.645876123+01:00[Europe/Stockholm]'", "datetime"},
    {"'1984-11-11'", "date.statement"},
    {"'1984-11-11T12:31:14.645876123'", "localdatetime.transaction"},
    {"'16:31:14.645876123'", "localtime.transaction|'+05:00'"},
    {"'08:31:14.645876123-03:00'", "time|{timezone: '-03:00'}"},
    {"'12:00+01:00'", "time|{hour: 12, timezone: 'Europe/Stockholm'}"},
    {"'1984-07-20T00:00+02:00[Europe/Stockholm]'", "datetime|{year: 1984, month: 7, day: 20}"},
    {"!arg", "date.statement|'Mars/Olympus'"},
};

static void construct_body(void *, uint32_t, int *failed)
{
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    CN_CHECK(CHECK_ROWS(construct_rows));
    fixture.ctx.clock_utc_ns = 469020674645876123;
    fixture.ctx.clock_offset_s = 3600;
    CN_CHECK(val_tz_find(val_tz_table(), (cn_slice){(const uint8_t *)"Europe/Stockholm", 16}, &fixture.ctx.clock_zone));
    CN_CHECK(CHECK_ROWS(clock_rows));
    val_ref now, year;
    CN_CHECK(fn_call("date.realtime", nullptr, 0, &now) == CN_OK);
    CN_CHECK(fn_temporal_field(&fixture.ctx, &now, (cn_slice){(const uint8_t *)"year", 4}, &year) == CN_OK);
    CN_CHECK(year.u.i >= 2026);
    CN_CHECK(exec_test_close(&fixture));
}

CN_TEST(u_fn_temporal_construct)
{
    CN_CHECK(fn_run(construct_body));
}

static const struct row parse_rows[] = {
    {"'12:34:56+02:05'", "time|{hour: 12, minute: 34, second: 56, timezone: '+02:05:00'}"},
    {"'12:34:56+02:05:59'", "time|{hour: 12, minute: 34, second: 56, timezone: '+02:05:59'}"},
    {"'12:34:56-02:05:07'", "time|{hour: 12, minute: 34, second: 56, timezone: '-02:05:07'}"},
    {"'1984-10-11T12:34:56+02:05:59'",
     "datetime|{year: 1984, month: 10, day: 11, hour: 12, minute: 34, second: 56, timezone: '+02:05:59'}"},
    {"'2015-07-21'", "date|'2015-07-21'"},
    {"'2015-07-01'", "date|'201507'"},
    {"'2015-07-20'", "date|'2015W30'"},
    {"'2015-01-01'", "date|'2015'"},
    {"'21:40:32.142'", "localtime|'21:40:32.142'"},
    {"'21:40:32'", "localtime|'21:40:32'"},
    {"'21:40'", "localtime|'21:40'"},
    {"'21:00'", "localtime|'21'"},
    {"'21:40:32.142+01:00'", "time|'21:40:32.142+0100'"},
    {"'21:40:32+01:00'", "time|'21:40:32+01:00'"},
    {"'21:40Z'", "time|'2140-00:00'"},
    {"'22:00+18:00'", "time|'22+18:00'"},
    {"'2015-07-21T21:40:32.142'", "localdatetime|'2015-07-21T21:40:32.142'"},
    {"'2015-07-21T21:40:32'", "localdatetime|'2015-202T21:40:32'"},
    {"'2015-07-21T21:40'", "localdatetime|'20150721T21:40'"},
    {"'2015-07-21T21:00'", "localdatetime|'2015202T21'"},
    {"'2015-07-21T21:40:32.142+01:00'", "datetime|'2015-07-21T21:40:32.142+0100'"},
    {"'2015-07-21T21:40:32+01:00'", "datetime|'2015-202T21:40:32+01:00'"},
    {"'2015-07-20T21:40Z'", "datetime|'2015-W30T2140-00:00'"},
    {"'2015-07-21T21:00+18:00'", "datetime|'2015202T21+18:00'"},
    {"'2015-07-21T21:40:32.142+02:00[Europe/Stockholm]'", "datetime|'2015-07-21T21:40:32.142+02:00[Europe/Stockholm]'"},
    {"'2015-07-21T21:40:32.142+08:45[Australia/Eucla]'", "datetime|'2015-07-21T21:40:32.142+0845[Australia/Eucla]'"},
    {"'2015-07-21T21:40:32.142+01:00[Europe/London]'", "datetime|'2015-07-21T21:40:32.142[Europe/London]'"},
    {"'1818-07-21T21:40:32.142+00:53:28[Europe/Stockholm]'", "datetime|'1818-07-21T21:40:32.142[Europe/Stockholm]'"},
    {"'P14DT16H12M'", "duration|'P14DT16H12M'"},
    {"'P22DT19H51M49.5S'", "duration|'P0.75M'"},
    {"'P17DT12H'", "duration|'P2.5W'"},
    {"'P2012Y2M2DT14H37M21.545S'", "duration|'P2012-02-02T14:37:21.545'"},
    {"'2015-07-21'", "date|'2015-W30-2'"},
    {"'2015-07-21'", "date|'2015W302'"},
    {"'2015-07-01'", "date|'2015-Q3'"},
    {"'2015-08-14'", "date|'2015Q345'"},
    {"'2015-07-21T21:40:32.142+08:45[Australia/Eucla]'", "datetime|'2015-07-21T21:40:32,142+0845[Australia/Eucla]'"},
    {"!arg", "date|'2015-13-01'"},
    {"!arg", "date|'2015-02-29'"},
    {"!arg", "date|'2015-W54'"},
    {"!arg", "date|'15-07-21'"},
    {"!arg", "date|'2015-07-21T21:40'"},
    {"!arg", "localtime|'21:40+01:00'"},
    {"!arg", "time|'25:00'"},
    {"!arg", "time|'21:40:32.1234567890'"},
    {"!arg", "localdatetime|'2015-07-21T'"},
    {"!arg", "time|'21:40[Europe/London]'"},
    {"!arg", "datetime|'2015-07-21T21:40:32+02:00[Europe/London]'"},
    {"!arg", "datetime|'2015-07-21T21:40[Mars/Base]'"},
    {"!arg", "datetime|'2015-07-21T21:40+18:01'"},
};

CN_TEST(u_fn_temporal_parse)
{
    CN_CHECK(RUN_ROWS(parse_rows));
}

static const struct row truncate_rows[] = {
    {"'2000-01-02'", "date|{year: 2017, month: 10, day: 11};date.truncate|'millennium'|$0|{day: 2}"},
    {"'1900-01-02'", "date|{year: 1984, month: 10, day: 11};date.truncate|'century'|$0|{day: 2}"},
    {"'1980-01-02'", "date|{year: 1984, month: 10, day: 11};date.truncate|'decade'|$0|{day: 2}"},
    {"'1984-01-02'", "date|{year: 1984, month: 10, day: 11};date.truncate|'year'|$0|{day: 2}"},
    {"'1984-01-05'", "date|{year: 1984, month: 2, day: 1};date.truncate|'weekYear'|$0|{day: 5}"},
    {"'1984-10-02'", "date|{year: 1984, month: 11, day: 11};date.truncate|'quarter'|$0|{day: 2}"},
    {"'1984-10-02'", "date|{year: 1984, month: 10, day: 11};date.truncate|'month'|$0|{day: 2}"},
    {"'1984-10-09'", "date|{year: 1984, month: 10, day: 11};date.truncate|'week'|$0|{dayOfWeek: 2}"},
    {"'1984-10-11'", "date|{year: 1984, month: 10, day: 11};date.truncate|'day'|$0|{}"},
    {"'2000-01-02T00:00Z'", "date|{year: 2017, month: 10, day: 11};datetime.truncate|'millennium'|$0|{day: 2}"},
    {"'1900-01-02T00:00Z'", "date|{year: 1984, month: 10, day: 11};datetime.truncate|'century'|$0|{day: 2}"},
    {"'1980-01-02T00:00Z'", "date|{year: 1984, month: 10, day: 11};datetime.truncate|'decade'|$0|{day: 2}"},
    {"'1984-01-02T00:00Z'", "date|{year: 1984, month: 10, day: 11};datetime.truncate|'year'|$0|{day: 2}"},
    {"'1984-01-05T00:00Z'", "date|{year: 1984, month: 2, day: 1};datetime.truncate|'weekYear'|$0|{day: 5}"},
    {"'1984-10-02T00:00Z'", "date|{year: 1984, month: 11, day: 11};datetime.truncate|'quarter'|$0|{day: 2}"},
    {"'1984-10-02T00:00Z'", "date|{year: 1984, month: 10, day: 11};datetime.truncate|'month'|$0|{day: 2}"},
    {"'1984-10-09T00:00Z'", "date|{year: 1984, month: 10, day: 11};datetime.truncate|'week'|$0|{dayOfWeek: 2}"},
    {"'1984-10-11T00:00:00.000000002Z'",
     "date|{year: 1984, month: 10, day: 11};datetime.truncate|'day'|$0|{nanosecond: 2}"},
    {"'1984-10-11T12:00:00.000000002-01:00'",
     "datetime|{year: 1984, month: 10, day: 11, hour: 12, minute: 31, second: 14, nanosecond: 645876123, timezone: "
     "'-01:00'};datetime.truncate|'hour'|$0|{nanosecond: 2}"},
    {"'1984-10-11T12:31:00.000000002-01:00'",
     "datetime|{year: 1984, month: 10, day: 11, hour: 12, minute: 31, second: 14, nanosecond: 645876123, timezone: "
     "'-01:00'};datetime.truncate|'minute'|$0|{nanosecond: 2}"},
    {"'1984-10-11T12:31:14.000000002+01:00'",
     "datetime|{year: 1984, month: 10, day: 11, hour: 12, minute: 31, second: 14, nanosecond: 645876123, timezone: "
     "'+01:00'};datetime.truncate|'second'|$0|{nanosecond: 2}"},
    {"'1984-10-11T12:31:14.645000002+01:00'",
     "datetime|{year: 1984, month: 10, day: 11, hour: 12, minute: 31, second: 14, nanosecond: 645876123, timezone: "
     "'+01:00'};datetime.truncate|'millisecond'|$0|{nanosecond: 2}"},
    {"'1984-10-11T12:31:14.645876002+01:00'",
     "datetime|{year: 1984, month: 10, day: 11, hour: 12, minute: 31, second: 14, nanosecond: 645876123, timezone: "
     "'+01:00'};datetime.truncate|'microsecond'|$0|{nanosecond: 2}"},
    {"'2000-01-02T00:00'", "date|{year: 2017, month: 10, day: 11};localdatetime.truncate|'millennium'|$0|{day: 2}"},
    {"'1900-01-02T00:00'", "date|{year: 1984, month: 10, day: 11};localdatetime.truncate|'century'|$0|{day: 2}"},
    {"'1980-01-02T00:00'", "date|{year: 1984, month: 10, day: 11};localdatetime.truncate|'decade'|$0|{day: 2}"},
    {"'1984-01-02T00:00'", "date|{year: 1984, month: 10, day: 11};localdatetime.truncate|'year'|$0|{day: 2}"},
    {"'1984-01-05T00:00'", "date|{year: 1984, month: 2, day: 1};localdatetime.truncate|'weekYear'|$0|{day: 5}"},
    {"'1984-10-02T00:00'", "date|{year: 1984, month: 11, day: 11};localdatetime.truncate|'quarter'|$0|{day: 2}"},
    {"'1984-10-02T00:00'", "date|{year: 1984, month: 10, day: 11};localdatetime.truncate|'month'|$0|{day: 2}"},
    {"'1984-10-09T00:00'", "date|{year: 1984, month: 10, day: 11};localdatetime.truncate|'week'|$0|{dayOfWeek: 2}"},
    {"'1984-10-11T00:00:00.000000002'",
     "date|{year: 1984, month: 10, day: 11};localdatetime.truncate|'day'|$0|{nanosecond: 2}"},
    {"'1984-10-11T12:00:00.000000002'",
     "datetime|{year: 1984, month: 10, day: 11, hour: 12, minute: 31, second: 14, nanosecond: 645876123, timezone: "
     "'+01:00'};localdatetime.truncate|'hour'|$0|{nanosecond: 2}"},
    {"'1984-10-11T12:31:00.000000002'",
     "datetime|{year: 1984, month: 10, day: 11, hour: 12, minute: 31, second: 14, nanosecond: 645876123, timezone: "
     "'+01:00'};localdatetime.truncate|'minute'|$0|{nanosecond: 2}"},
    {"'1984-10-11T12:31:14.000000002'",
     "datetime|{year: 1984, month: 10, day: 11, hour: 12, minute: 31, second: 14, nanosecond: 645876123, timezone: "
     "'+01:00'};localdatetime.truncate|'second'|$0|{nanosecond: 2}"},
    {"'1984-10-11T12:31:14.645000002'",
     "datetime|{year: 1984, month: 10, day: 11, hour: 12, minute: 31, second: 14, nanosecond: 645876123, timezone: "
     "'+01:00'};localdatetime.truncate|'millisecond'|$0|{nanosecond: 2}"},
    {"'1984-10-11T12:31:14.645876002'",
     "datetime|{year: 1984, month: 10, day: 11, hour: 12, minute: 31, second: 14, nanosecond: 645876123, timezone: "
     "'+01:00'};localdatetime.truncate|'microsecond'|$0|{nanosecond: 2}"},
    {"'00:00:00.000000002'", "datetime|{year: 1984, month: 10, day: 11, hour: 12, minute: 31, second: 14, nanosecond: "
                             "645876123, timezone: '+01:00'};localtime.truncate|'day'|$0|{nanosecond: 2}"},
    {"'12:00:00.000000002'", "datetime|{year: 1984, month: 10, day: 11, hour: 12, minute: 31, second: 14, nanosecond: "
                             "645876123, timezone: '+01:00'};localtime.truncate|'hour'|$0|{nanosecond: 2}"},
    {"'12:31:00.000000002'", "datetime|{year: 1984, month: 10, day: 11, hour: 12, minute: 31, second: 14, nanosecond: "
                             "645876123, timezone: '+01:00'};localtime.truncate|'minute'|$0|{nanosecond: 2}"},
    {"'12:31:14.000000002'", "datetime|{year: 1984, month: 10, day: 11, hour: 12, minute: 31, second: 14, nanosecond: "
                             "645876123, timezone: '+01:00'};localtime.truncate|'second'|$0|{nanosecond: 2}"},
    {"'12:31:14.645000002'", "datetime|{year: 1984, month: 10, day: 11, hour: 12, minute: 31, second: 14, nanosecond: "
                             "645876123, timezone: '+01:00'};localtime.truncate|'millisecond'|$0|{nanosecond: 2}"},
    {"'12:31:14.645876002'", "datetime|{year: 1984, month: 10, day: 11, hour: 12, minute: 31, second: 14, nanosecond: "
                             "645876123, timezone: '+01:00'};localtime.truncate|'microsecond'|$0|{nanosecond: 2}"},
    {"'00:00:00.000000002+01:00'", "datetime|{year: 1984, month: 10, day: 11, hour: 12, minute: 31, second: 14, "
                                   "nanosecond: 645876123, timezone: '+01:00'};time.truncate|'day'|$0|{nanosecond: 2}"},
    {"'12:00:00.000000002-01:00'",
     "datetime|{year: 1984, month: 10, day: 11, hour: 12, minute: 31, second: 14, nanosecond: 645876123, timezone: "
     "'-01:00'};time.truncate|'hour'|$0|{nanosecond: 2}"},
    {"'12:31:00.000000002-01:00'",
     "datetime|{year: 1984, month: 10, day: 11, hour: 12, minute: 31, second: 14, nanosecond: 645876123, timezone: "
     "'-01:00'};time.truncate|'minute'|$0|{nanosecond: 2}"},
    {"'12:31:14.000000002+01:00'",
     "datetime|{year: 1984, month: 10, day: 11, hour: 12, minute: 31, second: 14, nanosecond: 645876123, timezone: "
     "'+01:00'};time.truncate|'second'|$0|{nanosecond: 2}"},
    {"'12:31:14.645000002+01:00'",
     "datetime|{year: 1984, month: 10, day: 11, hour: 12, minute: 31, second: 14, nanosecond: 645876123, timezone: "
     "'+01:00'};time.truncate|'millisecond'|$0|{nanosecond: 2}"},
    {"'12:31:14.645876002+01:00'",
     "datetime|{year: 1984, month: 10, day: 11, hour: 12, minute: 31, second: 14, nanosecond: 645876123, timezone: "
     "'+01:00'};time.truncate|'microsecond'|$0|{nanosecond: 2}"},
    {"'1983-01-05'", "date|'1984-01-01';date.truncate|'weekYear'|$0|{day: 5}"},
    {"'12:31:14.645000002'", "localtime|'12:31:14.645876123';localtime.truncate|'millisecond'|$0|{nanosecond: 2}"},
    {"!arg", "date|'1984-01-01';date.truncate|'hour'|$0"},
    {"!arg", "localtime|'12:00';localtime.truncate|'year'|$0"},
    {"!arg", "date|'1984-01-01';date.truncate|'fortnight'|$0"},
    {"!arg", "localtime|'12:00';date.truncate|'day'|$0"},
    {"!arg", "date|'1984-01-01';date.truncate|'year'|$0|{month: 13}"},
    {"!type", "date.truncate|'year'|1984"},
};

CN_TEST(u_fn_temporal_truncate)
{
    CN_CHECK(RUN_ROWS(truncate_rows));
}

/* A source program, then field names and the values they give, separated by spaces. */
struct field_row {
    const char *program;
    const char *names;
    const char *wants;
};

static const struct field_row field_rows[] = {
    {"date|{year: 1984, month: 10, day: 11}", "year quarter month week weekYear day ordinalDay weekDay dayOfQuarter",
     "1984 4 10 41 1984 11 285 4 11"},
    {"date|{year: 1984, month: 1, day: 1}", "year weekYear week weekDay", "1984 1983 52 7"},
    {"localtime|{hour: 12, minute: 31, second: 14, nanosecond: 645876123}",
     "hour minute second millisecond microsecond nanosecond", "12 31 14 645 645876 645876123"},
    {"time|{hour: 12, minute: 31, second: 14, nanosecond: 645876123, timezone: '+01:00'}",
     "hour minute second millisecond microsecond nanosecond timezone offset offsetMinutes offsetSeconds",
     "12 31 14 645 645876 645876123 '+01:00' '+01:00' 60 3600"},
    {"localdatetime|{year: 1984, month: 11, day: 11, hour: 12, minute: 31, second: 14, nanosecond: 645876123}",
     "year quarter month week weekYear day ordinalDay weekDay dayOfQuarter hour minute second millisecond microsecond "
     "nanosecond",
     "1984 4 11 45 1984 11 316 7 42 12 31 14 645 645876 645876123"},
    {"datetime|{year: 1984, month: 11, day: 11, hour: 12, minute: 31, second: 14, nanosecond: 645876123, timezone: "
     "'Europe/Stockholm'}",
     "year quarter month week weekYear day ordinalDay weekDay dayOfQuarter hour minute second millisecond microsecond "
     "nanosecond timezone offset offsetMinutes offsetSeconds epochSeconds epochMillis",
     "1984 4 11 45 1984 11 316 7 42 12 31 14 645 645876 645876123 'Europe/Stockholm' '+01:00' 60 3600 469020674 "
     "469020674645"},
    {"duration|{years: 1, months: 4, days: 10, hours: 1, minutes: 1, seconds: 1, nanoseconds: 111111111}",
     "years quarters months weeks days hours minutes seconds milliseconds microseconds nanoseconds quartersOfYear "
     "monthsOfQuarter monthsOfYear daysOfWeek minutesOfHour secondsOfMinute millisecondsOfSecond microsecondsOfSecond "
     "nanosecondsOfSecond",
     "1 5 16 1 10 1 61 3661 3661111 3661111111 3661111111111 1 1 4 3 1 1 111 111111 111111111"},
    {"datetime|{year: 1818, month: 7, day: 1, timezone: 'Europe/Stockholm'}", "offset offsetMinutes offsetSeconds",
     "'+00:53:28' 53 3208"},
    {"time|{hour: 1, timezone: 'Z'}", "timezone offset", "'Z' 'Z'"},
    {"time|{hour: 1, timezone: '-01:30'}", "timezone offsetMinutes", "'-01:30' -90"},
};

/* Reads the next space-separated word of *text into word. */
static size_t next_word(const char **text, char *word, size_t cap)
{
    size_t len = 0;
    for (; **text != 0 && **text != ' '; (*text)++)
        if (len + 1 < cap) word[len++] = **text;
    word[len] = 0;
    if (**text == ' ') (*text)++;
    return len;
}

static cn_status fields_row_body(const void *arg, val_ref *out);

static bool check_fields(const struct field_row *row)
{
    val_ref good;
    return fn_in_eval(fields_row_body, row, &good) == CN_OK && good.u.i != 0;
}

static cn_status fields_row_body(const void *arg, val_ref *out)
{
    const struct field_row *row = arg;
    const val_ref *source = nullptr;
    bool ok = run_steps(row->program, &source) == CN_OK;
    const char *names = row->names, *wants = row->wants;
    while (ok && *names != 0) {
        char name[32], want[32];
        val_ref value;
        size_t len = next_word(&names, name, sizeof name);
        (void)next_word(&wants, want, sizeof want);
        ok = fn_temporal_field(&fixture.ctx, source, (cn_slice){(const uint8_t *)name, len}, &value) == CN_OK &&
             fn_is(&value, want);
        if (!ok) printf("  field %s of %s\n", name, row->program);
    }
    *out = fn_i(ok);
    return CN_OK;
}

static const struct row field_error_rows[] = {
    {"'PT22H'", "localdatetime|'2018-01-01T12:00';localdatetime|'2018-01-02T10:00';duration.between|$0|$1"},
    {"0", "localdatetime|'2018-01-01T12:00';localdatetime|'2018-01-02T10:00';duration.between|$0|$1;.days|$2"},
    {"79200", "localdatetime|'2018-01-01T12:00';localdatetime|'2018-01-02T10:00';duration.between|$0|$1;.seconds|$2"},
    {"0", "localdatetime|'2018-01-01T12:00';localdatetime|'2018-01-02T10:00';duration.between|$0|$1;."
          "nanosecondsOfSecond|$2"},
    {"'PT-22H'", "localdatetime|'2018-01-02T10:00';localdatetime|'2018-01-01T12:00';duration.between|$0|$1"},
    {"0", "localdatetime|'2018-01-02T10:00';localdatetime|'2018-01-01T12:00';duration.between|$0|$1;.days|$2"},
    {"-79200", "localdatetime|'2018-01-02T10:00';localdatetime|'2018-01-01T12:00';duration.between|$0|$1;.seconds|$2"},
    {"0", "localdatetime|'2018-01-02T10:00';localdatetime|'2018-01-01T12:00';duration.between|$0|$1;."
          "nanosecondsOfSecond|$2"},
    {"'PT23H59M59.9S'",
     "localdatetime|'2018-01-01T10:00:00.2';localdatetime|'2018-01-02T10:00:00.1';duration.between|$0|$1"},
    {"0",
     "localdatetime|'2018-01-01T10:00:00.2';localdatetime|'2018-01-02T10:00:00.1';duration.between|$0|$1;.days|$2"},
    {"86399",
     "localdatetime|'2018-01-01T10:00:00.2';localdatetime|'2018-01-02T10:00:00.1';duration.between|$0|$1;.seconds|$2"},
    {"900000000", "localdatetime|'2018-01-01T10:00:00.2';localdatetime|'2018-01-02T10:00:00.1';duration.between|$0|$1;."
                  "nanosecondsOfSecond|$2"},
    {"'PT-23H-59M-59.9S'",
     "localdatetime|'2018-01-02T10:00:00.1';localdatetime|'2018-01-01T10:00:00.2';duration.between|$0|$1"},
    {"0",
     "localdatetime|'2018-01-02T10:00:00.1';localdatetime|'2018-01-01T10:00:00.2';duration.between|$0|$1;.days|$2"},
    {"-86400",
     "localdatetime|'2018-01-02T10:00:00.1';localdatetime|'2018-01-01T10:00:00.2';duration.between|$0|$1;.seconds|$2"},
    {"100000000", "localdatetime|'2018-01-02T10:00:00.1';localdatetime|'2018-01-01T10:00:00.2';duration.between|$0|$1;."
                  "nanosecondsOfSecond|$2"},
    {"'PT6H'", "datetime|'2017-10-28T23:00+02:00[Europe/Stockholm]';datetime|'2017-10-29T04:00+01:00[Europe/"
               "Stockholm]';duration.between|$0|$1"},
    {"0", "datetime|'2017-10-28T23:00+02:00[Europe/Stockholm]';datetime|'2017-10-29T04:00+01:00[Europe/"
          "Stockholm]';duration.between|$0|$1;.days|$2"},
    {"21600", "datetime|'2017-10-28T23:00+02:00[Europe/Stockholm]';datetime|'2017-10-29T04:00+01:00[Europe/"
              "Stockholm]';duration.between|$0|$1;.seconds|$2"},
    {"0", "datetime|'2017-10-28T23:00+02:00[Europe/Stockholm]';datetime|'2017-10-29T04:00+01:00[Europe/"
          "Stockholm]';duration.between|$0|$1;.nanosecondsOfSecond|$2"},
    {"'PT-6H'", "datetime|'2017-10-29T04:00+01:00[Europe/Stockholm]';datetime|'2017-10-28T23:00+02:00[Europe/"
                "Stockholm]';duration.between|$0|$1"},
    {"0", "datetime|'2017-10-29T04:00+01:00[Europe/Stockholm]';datetime|'2017-10-28T23:00+02:00[Europe/"
          "Stockholm]';duration.between|$0|$1;.days|$2"},
    {"-21600", "datetime|'2017-10-29T04:00+01:00[Europe/Stockholm]';datetime|'2017-10-28T23:00+02:00[Europe/"
               "Stockholm]';duration.between|$0|$1;.seconds|$2"},
    {"0", "datetime|'2017-10-29T04:00+01:00[Europe/Stockholm]';datetime|'2017-10-28T23:00+02:00[Europe/"
          "Stockholm]';duration.between|$0|$1;.nanosecondsOfSecond|$2"},
    {"!none", "date|'1984-10-11';.hour|$0"},
    {"!none", "localtime|'12:00';.year|$0"},
    {"!none", "localdatetime|'1984-10-11T12:00';.epochSeconds|$0"},
    {"!none", "localdatetime|'1984-10-11T12:00';.timezone|$0"},
    {"!none", "duration|'P1D';.year|$0"},
    {"!none", "date|'1984-10-11';.flavour|$0"},
    {"!type", ".year|1984"},
};

static void fields_body(void *, uint32_t, int *failed)
{
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    for (size_t i = 0; i < sizeof field_rows / sizeof field_rows[0]; i++) CN_CHECK(check_fields(&field_rows[i]));
    CN_CHECK(CHECK_ROWS(field_error_rows));
    CN_CHECK(exec_test_close(&fixture));
}

CN_TEST(u_fn_temporal_fields)
{
    CN_CHECK(fn_run(fields_body));
}

static const struct row arith_rows[] = {
    {"'-PT1H'", "duration|'-PT2H';/|$0|2"},
    {"'-PT30M'", "duration|'-PT1H';/|$0|2"},
    {"'1997-03-25'", "date|{year: 1984, month: 10, day: 11};duration|{years: 12, months: 5, days: 14, hours: 16, "
                     "minutes: 12, seconds: 70, nanoseconds: 2};+|$0|$1"},
    {"'1972-04-27'", "date|{year: 1984, month: 10, day: 11};duration|{years: 12, months: 5, days: 14, hours: 16, "
                     "minutes: 12, seconds: 70, nanoseconds: 2};-|$0|$1"},
    {"'1984-10-28'", "date|{year: 1984, month: 10, day: 11};duration|{months: 1, days: -14, hours: 16, minutes: -12, "
                     "seconds: 70};+|$0|$1"},
    {"'1984-09-25'", "date|{year: 1984, month: 10, day: 11};duration|{months: 1, days: -14, hours: 16, minutes: -12, "
                     "seconds: 70};-|$0|$1"},
    {"'1997-10-11'", "date|{year: 1984, month: 10, day: 11};duration|{years: 12.5, months: 5.5, days: 14.5, hours: "
                     "16.5, minutes: 12.5, seconds: 70.5, nanoseconds: 3};+|$0|$1"},
    {"'1971-10-12'", "date|{year: 1984, month: 10, day: 11};duration|{years: 12.5, months: 5.5, days: 14.5, hours: "
                     "16.5, minutes: 12.5, seconds: 70.5, nanoseconds: 3};-|$0|$1"},
    {"'04:44:24.000000003'", "localtime|{hour: 12, minute: 31, second: 14, nanosecond: 1};duration|{years: 12, months: "
                             "5, days: 14, hours: 16, minutes: 12, seconds: 70, nanoseconds: 2};+|$0|$1"},
    {"'20:18:03.999999999'", "localtime|{hour: 12, minute: 31, second: 14, nanosecond: 1};duration|{years: 12, months: "
                             "5, days: 14, hours: 16, minutes: 12, seconds: 70, nanoseconds: 2};-|$0|$1"},
    {"'04:20:24.000000001'", "localtime|{hour: 12, minute: 31, second: 14, nanosecond: 1};duration|{months: 1, days: "
                             "-14, hours: 16, minutes: -12, seconds: 70};+|$0|$1"},
    {"'20:42:04.000000001'", "localtime|{hour: 12, minute: 31, second: 14, nanosecond: 1};duration|{months: 1, days: "
                             "-14, hours: 16, minutes: -12, seconds: 70};-|$0|$1"},
    {"'22:29:27.500000004'",
     "localtime|{hour: 12, minute: 31, second: 14, nanosecond: 1};duration|{years: 12.5, months: 5.5, days: 14.5, "
     "hours: 16.5, minutes: 12.5, seconds: 70.5, nanoseconds: 3};+|$0|$1"},
    {"'02:33:00.499999998'",
     "localtime|{hour: 12, minute: 31, second: 14, nanosecond: 1};duration|{years: 12.5, months: 5.5, days: 14.5, "
     "hours: 16.5, minutes: 12.5, seconds: 70.5, nanoseconds: 3};-|$0|$1"},
    {"'04:44:24.000000003+01:00'",
     "time|{hour: 12, minute: 31, second: 14, nanosecond: 1, timezone: '+01:00'};duration|{years: 12, months: 5, days: "
     "14, hours: 16, minutes: 12, seconds: 70, nanoseconds: 2};+|$0|$1"},
    {"'20:18:03.999999999+01:00'",
     "time|{hour: 12, minute: 31, second: 14, nanosecond: 1, timezone: '+01:00'};duration|{years: 12, months: 5, days: "
     "14, hours: 16, minutes: 12, seconds: 70, nanoseconds: 2};-|$0|$1"},
    {"'04:20:24.000000001+01:00'",
     "time|{hour: 12, minute: 31, second: 14, nanosecond: 1, timezone: '+01:00'};duration|{months: 1, days: -14, "
     "hours: 16, minutes: -12, seconds: 70};+|$0|$1"},
    {"'20:42:04.000000001+01:00'",
     "time|{hour: 12, minute: 31, second: 14, nanosecond: 1, timezone: '+01:00'};duration|{months: 1, days: -14, "
     "hours: 16, minutes: -12, seconds: 70};-|$0|$1"},
    {"'22:29:27.500000004+01:00'",
     "time|{hour: 12, minute: 31, second: 14, nanosecond: 1, timezone: '+01:00'};duration|{years: 12.5, months: 5.5, "
     "days: 14.5, hours: 16.5, minutes: 12.5, seconds: 70.5, nanoseconds: 3};+|$0|$1"},
    {"'02:33:00.499999998+01:00'",
     "time|{hour: 12, minute: 31, second: 14, nanosecond: 1, timezone: '+01:00'};duration|{years: 12.5, months: 5.5, "
     "days: 14.5, hours: 16.5, minutes: 12.5, seconds: 70.5, nanoseconds: 3};-|$0|$1"},
    {"'1997-03-26T04:44:24.000000003'",
     "localdatetime|{year: 1984, month: 10, day: 11, hour: 12, minute: 31, second: 14, nanosecond: 1};duration|{years: "
     "12, months: 5, days: 14, hours: 16, minutes: 12, seconds: 70, nanoseconds: 2};+|$0|$1"},
    {"'1972-04-26T20:18:03.999999999'",
     "localdatetime|{year: 1984, month: 10, day: 11, hour: 12, minute: 31, second: 14, nanosecond: 1};duration|{years: "
     "12, months: 5, days: 14, hours: 16, minutes: 12, seconds: 70, nanoseconds: 2};-|$0|$1"},
    {"'1984-10-29T04:20:24.000000001'",
     "localdatetime|{year: 1984, month: 10, day: 11, hour: 12, minute: 31, second: 14, nanosecond: "
     "1};duration|{months: 1, days: -14, hours: 16, minutes: -12, seconds: 70};+|$0|$1"},
    {"'1984-09-24T20:42:04.000000001'",
     "localdatetime|{year: 1984, month: 10, day: 11, hour: 12, minute: 31, second: 14, nanosecond: "
     "1};duration|{months: 1, days: -14, hours: 16, minutes: -12, seconds: 70};-|$0|$1"},
    {"'1997-10-11T22:29:27.500000004'",
     "localdatetime|{year: 1984, month: 10, day: 11, hour: 12, minute: 31, second: 14, nanosecond: 1};duration|{years: "
     "12.5, months: 5.5, days: 14.5, hours: 16.5, minutes: 12.5, seconds: 70.5, nanoseconds: 3};+|$0|$1"},
    {"'1971-10-12T02:33:00.499999998'",
     "localdatetime|{year: 1984, month: 10, day: 11, hour: 12, minute: 31, second: 14, nanosecond: 1};duration|{years: "
     "12.5, months: 5.5, days: 14.5, hours: 16.5, minutes: 12.5, seconds: 70.5, nanoseconds: 3};-|$0|$1"},
    {"'1997-03-26T04:44:24.000000003+01:00'", "datetime|{year: 1984, month: 10, day: 11, hour: 12, minute: 31, second: "
                                              "14, nanosecond: 1, timezone: '+01:00'};duration|{years: 12, months: 5, "
                                              "days: 14, hours: 16, minutes: 12, seconds: 70, nanoseconds: 2};+|$0|$1"},
    {"'1972-04-26T20:18:03.999999999+01:00'", "datetime|{year: 1984, month: 10, day: 11, hour: 12, minute: 31, second: "
                                              "14, nanosecond: 1, timezone: '+01:00'};duration|{years: 12, months: 5, "
                                              "days: 14, hours: 16, minutes: 12, seconds: 70, nanoseconds: 2};-|$0|$1"},
    {"'1984-10-29T04:20:24.000000001+01:00'",
     "datetime|{year: 1984, month: 10, day: 11, hour: 12, minute: 31, second: 14, nanosecond: 1, timezone: "
     "'+01:00'};duration|{months: 1, days: -14, hours: 16, minutes: -12, seconds: 70};+|$0|$1"},
    {"'1984-09-24T20:42:04.000000001+01:00'",
     "datetime|{year: 1984, month: 10, day: 11, hour: 12, minute: 31, second: 14, nanosecond: 1, timezone: "
     "'+01:00'};duration|{months: 1, days: -14, hours: 16, minutes: -12, seconds: 70};-|$0|$1"},
    {"'1997-10-11T22:29:27.500000004+01:00'",
     "datetime|{year: 1984, month: 10, day: 11, hour: 12, minute: 31, second: 14, nanosecond: 1, timezone: "
     "'+01:00'};duration|{years: 12.5, months: 5.5, days: 14.5, hours: 16.5, minutes: 12.5, seconds: 70.5, "
     "nanoseconds: 3};+|$0|$1"},
    {"'1971-10-12T02:33:00.499999998+01:00'",
     "datetime|{year: 1984, month: 10, day: 11, hour: 12, minute: 31, second: 14, nanosecond: 1, timezone: "
     "'+01:00'};duration|{years: 12.5, months: 5.5, days: 14.5, hours: 16.5, minutes: 12.5, seconds: 70.5, "
     "nanoseconds: 3};-|$0|$1"},
    {"'P24Y10M28DT32H26M20.000000002S'",
     "duration|{years: 12, months: 5, days: 14, hours: 16, minutes: 12, seconds: 70, nanoseconds: 1};duration|{years: "
     "12, months: 5, days: 14, hours: 16, minutes: 12, seconds: 70, nanoseconds: 1};+|$0|$1"},
    {"'PT0S'",
     "duration|{years: 12, months: 5, days: 14, hours: 16, minutes: 12, seconds: 70, nanoseconds: 1};duration|{years: "
     "12, months: 5, days: 14, hours: 16, minutes: 12, seconds: 70, nanoseconds: 1};-|$0|$1"},
    {"'P12Y6MT32H2M20.000000001S'",
     "duration|{years: 12, months: 5, days: 14, hours: 16, minutes: 12, seconds: 70, nanoseconds: 1};duration|{months: "
     "1, days: -14, hours: 16, minutes: -12, seconds: 70};+|$0|$1"},
    {"'P12Y4M28DT24M0.000000001S'",
     "duration|{years: 12, months: 5, days: 14, hours: 16, minutes: 12, seconds: 70, nanoseconds: 1};duration|{months: "
     "1, days: -14, hours: 16, minutes: -12, seconds: 70};-|$0|$1"},
    {"'P25Y4M43DT50H11M23.500000004S'",
     "duration|{years: 12, months: 5, days: 14, hours: 16, minutes: 12, seconds: 70, nanoseconds: 1};duration|{years: "
     "12.5, months: 5.5, days: 14.5, hours: 16.5, minutes: 12.5, seconds: 70.5, nanoseconds: 3};+|$0|$1"},
    {"'P-6M-15DT-17H-45M-3.500000002S'",
     "duration|{years: 12, months: 5, days: 14, hours: 16, minutes: 12, seconds: 70, nanoseconds: 1};duration|{years: "
     "12.5, months: 5.5, days: 14.5, hours: 16.5, minutes: 12.5, seconds: 70.5, nanoseconds: 3};-|$0|$1"},
    {"'P12Y6MT32H2M20.000000001S'",
     "duration|{months: 1, days: -14, hours: 16, minutes: -12, seconds: 70};duration|{years: 12, months: 5, days: 14, "
     "hours: 16, minutes: 12, seconds: 70, nanoseconds: 1};+|$0|$1"},
    {"'P-12Y-4M-28DT-24M-0.000000001S'",
     "duration|{months: 1, days: -14, hours: 16, minutes: -12, seconds: 70};duration|{years: 12, months: 5, days: 14, "
     "hours: 16, minutes: 12, seconds: 70, nanoseconds: 1};-|$0|$1"},
    {"'P2M-28DT31H38M20S'", "duration|{months: 1, days: -14, hours: 16, minutes: -12, seconds: 70};duration|{months: "
                            "1, days: -14, hours: 16, minutes: -12, seconds: 70};+|$0|$1"},
    {"'PT0S'", "duration|{months: 1, days: -14, hours: 16, minutes: -12, seconds: 70};duration|{months: 1, days: -14, "
               "hours: 16, minutes: -12, seconds: 70};-|$0|$1"},
    {"'P13Y15DT49H47M23.500000003S'",
     "duration|{months: 1, days: -14, hours: 16, minutes: -12, seconds: 70};duration|{years: 12.5, months: 5.5, days: "
     "14.5, hours: 16.5, minutes: 12.5, seconds: 70.5, nanoseconds: 3};+|$0|$1"},
    {"'P-12Y-10M-43DT-18H-9M-3.500000003S'",
     "duration|{months: 1, days: -14, hours: 16, minutes: -12, seconds: 70};duration|{years: 12.5, months: 5.5, days: "
     "14.5, hours: 16.5, minutes: 12.5, seconds: 70.5, nanoseconds: 3};-|$0|$1"},
    {"'P25Y4M43DT50H11M23.500000004S'",
     "duration|{years: 12.5, months: 5.5, days: 14.5, hours: 16.5, minutes: 12.5, seconds: 70.5, nanoseconds: "
     "3};duration|{years: 12, months: 5, days: 14, hours: 16, minutes: 12, seconds: 70, nanoseconds: 1};+|$0|$1"},
    {"'P6M15DT17H45M3.500000002S'",
     "duration|{years: 12.5, months: 5.5, days: 14.5, hours: 16.5, minutes: 12.5, seconds: 70.5, nanoseconds: "
     "3};duration|{years: 12, months: 5, days: 14, hours: 16, minutes: 12, seconds: 70, nanoseconds: 1};-|$0|$1"},
    {"'P13Y15DT49H47M23.500000003S'",
     "duration|{years: 12.5, months: 5.5, days: 14.5, hours: 16.5, minutes: 12.5, seconds: 70.5, nanoseconds: "
     "3};duration|{months: 1, days: -14, hours: 16, minutes: -12, seconds: 70};+|$0|$1"},
    {"'P12Y10M43DT18H9M3.500000003S'",
     "duration|{years: 12.5, months: 5.5, days: 14.5, hours: 16.5, minutes: 12.5, seconds: 70.5, nanoseconds: "
     "3};duration|{months: 1, days: -14, hours: 16, minutes: -12, seconds: 70};-|$0|$1"},
    {"'P25Y10M58DT67H56M27.000000006S'", "duration|{years: 12.5, months: 5.5, days: 14.5, hours: 16.5, minutes: 12.5, "
                                         "seconds: 70.5, nanoseconds: 3};duration|{years: 12.5, months: 5.5, days: "
                                         "14.5, hours: 16.5, minutes: 12.5, seconds: 70.5, nanoseconds: 3};+|$0|$1"},
    {"'PT0S'", "duration|{years: 12.5, months: 5.5, days: 14.5, hours: 16.5, minutes: 12.5, seconds: 70.5, "
               "nanoseconds: 3};duration|{years: 12.5, months: 5.5, days: 14.5, hours: 16.5, minutes: 12.5, seconds: "
               "70.5, nanoseconds: 3};-|$0|$1"},
    {"'P12Y5M14DT16H13M10.000000001S'",
     "duration|{years: 12, months: 5, days: 14, hours: 16, minutes: 12, seconds: 70, nanoseconds: 1};*|$0|1"},
    {"'P12Y5M14DT16H13M10.000000001S'",
     "duration|{years: 12, months: 5, days: 14, hours: 16, minutes: 12, seconds: 70, nanoseconds: 1};/|$0|1"},
    {"'P24Y10M28DT32H26M20.000000002S'",
     "duration|{years: 12, months: 5, days: 14, hours: 16, minutes: 12, seconds: 70, nanoseconds: 1};*|$0|2"},
    {"'P6Y2M22DT13H21M8S'",
     "duration|{years: 12, months: 5, days: 14, hours: 16, minutes: 12, seconds: 70, nanoseconds: 1};/|$0|2"},
    {"'P6Y2M22DT13H21M8S'",
     "duration|{years: 12, months: 5, days: 14, hours: 16, minutes: 12, seconds: 70, nanoseconds: 1};*|$0|0.5"},
    {"'P24Y10M28DT32H26M20.000000002S'",
     "duration|{years: 12, months: 5, days: 14, hours: 16, minutes: 12, seconds: 70, nanoseconds: 1};/|$0|0.5"},
    {"'PT-0.4S'", "duration|'PT0.6S';duration|'PT1S';-|$0|$1"},
    {"'P-1M'", "duration|'P1M';duration|'-P2M';+|$0|$1"},
    {"'2016-02-29T23:00+01:00[Europe/Stockholm]'",
     "datetime|'2016-03-29T23:00[Europe/Stockholm]';duration|'P1M';-|$0|$1"},
    {"!arg", "duration|{days: 1};/|$0|0"},
    {"!arg", "duration|{days: 1};/|$0|0.0"},
    {"!arg", "duration|{seconds: 9223372036854775807};+|$0|$0"},
    {"!arg", "duration|{years: 1};*|$0|9223372036854775807"},
    {"!arg", "date|'1984-10-11';duration|{years: 999999999};+|$0|$1"},
    {"!type", "duration|{days: 1};*|$0|$0"},
    {"!type", "date|'1984-10-11';+|$0|$0"},
    {"!type", "date|'1984-10-11';duration|{days: 1};-|$1|$0"},
    {"!type", "duration|{days: 1};/|2|$0"},
};

CN_TEST(u_fn_temporal_arith)
{
    CN_CHECK(RUN_ROWS(arith_rows));
}

static const struct row duration_rows[] = {
    {"!arg", "duration|{hours: 9223372036854775807, minutes: 1.5}"},
    {"'P14DT16H12M'", "duration|{days: 14, hours: 16, minutes: 12}"},
    {"'P17DT12H'", "duration|{weeks: 2.5}"},
    {"'P14DT1M10.001S'", "duration|{days: 14, seconds: 70, milliseconds: 1}"},
    {"'PT1M31S'", "duration|{minutes: 1.5, seconds: 1}"},
    {"'P30Y8M13D'", "date|'1984-10-11';date|'2015-06-24';duration.between|$0|$1"},
    {"'PT2H'", "localtime|'14:30';localtime|'16:30';duration.between|$0|$1"},
    {"'P1YT4M50S'",
     "localdatetime|'2015-07-21T21:40:32.142';localdatetime|'2016-07-21T21:45:22.142';duration.between|$0|$1"},
    {"'PT-4H-10M-36.143S'", "datetime|'2014-07-21T21:40:36.143+0200';time|'16:30+0100';duration.between|$0|$1"},
    {"'P30Y8M'", "date|'1984-10-11';date|'2015-06-24';duration.inMonths|$0|$1"},
    {"'PT0S'", "localtime|'14:30';datetime|'2015-07-21T21:40:32.142+0100';duration.inMonths|$0|$1"},
    {"'PT0S'",
     "localdatetime|'2015-07-21T21:40:32.142';datetime|'2015-07-21T21:40:32.142+0100';duration.inMonths|$0|$1"},
    {"'PT0S'", "datetime|'2014-07-21T21:40:36.143+0200';time|'16:30+0100';duration.inMonths|$0|$1"},
    {"'P11213D'", "date|'1984-10-11';date|'2015-06-24';duration.inDays|$0|$1"},
    {"'PT0S'", "localtime|'14:30';datetime|'2015-07-21T21:40:32.142+0100';duration.inDays|$0|$1"},
    {"'PT0S'", "localdatetime|'2015-07-21T21:40:32.142';datetime|'2015-07-21T21:40:32.142+0100';duration.inDays|$0|$1"},
    {"'PT0S'", "datetime|'2014-07-21T21:40:36.143+0200';time|'16:30+0100';duration.inDays|$0|$1"},
    {"'PT269112H'", "date|'1984-10-11';date|'2015-06-24';duration.inSeconds|$0|$1"},
    {"'PT2H'", "localtime|'14:30';localtime|'16:30';duration.inSeconds|$0|$1"},
    {"'PT8784H4M50S'",
     "localdatetime|'2015-07-21T21:40:32.142';localdatetime|'2016-07-21T21:45:22.142';duration.inSeconds|$0|$1"},
    {"'PT-4H-10M-36.143S'", "datetime|'2014-07-21T21:40:36.143+0200';time|'16:30+0100';duration.inSeconds|$0|$1"},
    {"'P-1Y-8M'", "date|'2018-03-11';date|'2016-06-24';duration.inMonths|$0|$1"},
    {"'P-1Y-11M'", "date|'2018-07-21';datetime|'2016-07-21T21:40:32.142+0100';duration.inMonths|$0|$1"},
    {"'P-2Y'",
     "datetime|'2018-07-21T21:40:36.143+0200';localdatetime|'2016-07-21T21:40:36.143';duration.inMonths|$0|$1"},
    {"'P-33Y-11M'",
     "datetime|'2018-07-21T21:40:36.143+0500';datetime|'1984-07-21T22:40:36.143+0200';duration.inMonths|$0|$1"},
    {"'PT5H'", "datetime|{year: 2017, month: 10, day: 29, hour: 0, timezone: 'Europe/Stockholm'};localdatetime|{year: "
               "2017, month: 10, day: 29, hour: 4};duration.inSeconds|$0|$1"},
    {"'PT5H'", "datetime|{year: 2017, month: 10, day: 29, hour: 0, timezone: 'Europe/Stockholm'};localtime|{hour: "
               "4};duration.inSeconds|$0|$1"},
    {"'PT5H'", "localdatetime|{year: 2017, month: 10, day: 29, hour: 0};datetime|{year: 2017, month: 10, day: 29, "
               "hour: 4, timezone: 'Europe/Stockholm'};duration.inSeconds|$0|$1"},
    {"'PT5H'", "localtime|{hour: 0};datetime|{year: 2017, month: 10, day: 29, hour: 4, timezone: "
               "'Europe/Stockholm'};duration.inSeconds|$0|$1"},
    {"'PT5H'", "date|{year: 2017, month: 10, day: 29};datetime|{year: 2017, month: 10, day: 29, hour: 4, timezone: "
               "'Europe/Stockholm'};duration.inSeconds|$0|$1"},
    {"'PT25H'", "datetime|{year: 2017, month: 10, day: 29, hour: 0, timezone: 'Europe/Stockholm'};date|{year: 2017, "
                "month: 10, day: 30};duration.inSeconds|$0|$1"},
    {"'PT-0.4S'", "localtime|'12:34:54.7';localtime|'12:34:54.3';duration.inSeconds|$0|$1"},
    {"'PT0.4S'", "localtime|'12:34:54.3';localtime|'12:34:54.7';duration.inSeconds|$0|$1"},
    {"'PT0.6S'", "localtime|'12:34:54.7';localtime|'12:34:55.3';duration.inSeconds|$0|$1"},
    {"'PT10M0.6S'", "localtime|'12:34:54.7';localtime|'12:44:55.3';duration.inSeconds|$0|$1"},
    {"'PT-9M-59.4S'", "localtime|'12:44:54.7';localtime|'12:34:55.3';duration.inSeconds|$0|$1"},
    {"'PT-0.3S'", "localtime|'12:34:56';localtime|'12:34:55.7';duration.inSeconds|$0|$1"},
    {"'PT9M59.7S'", "localtime|'12:34:56';localtime|'12:44:55.7';duration.inSeconds|$0|$1"},
    {"'PT-10M-0.3S'", "localtime|'12:44:56';localtime|'12:34:55.7';duration.inSeconds|$0|$1"},
    {"'PT-1.6S'", "localtime|'12:34:56.3';localtime|'12:34:54.7';duration.inSeconds|$0|$1"},
    {"'PT1.6S'", "localtime|'12:34:54.7';localtime|'12:34:56.3';duration.inSeconds|$0|$1"},
    {"'P22DT19H51M49.5S'", "duration|{months: 0.75}"},
    {"'P17DT12H'", "duration|{weeks: 2.5}"},
    {"'PT1M31S'", "duration|{minutes: 1.5, seconds: 1}"},
    {"'P2012Y2M2DT14H37M21.545S'", "duration|'P2012-02-02T14:37:21.545'"},
    {"'PT45S'", "duration|'PT0.75M'"},
    {"'P-1Y-2M'", "duration|'-P1Y2M'"},
    {"'PT1H'", "duration|'PT1H';duration|$0"},
    {"'PT-0.001S'",
     "localdatetime|'2014-07-21T21:40:36.143';localdatetime|'2014-07-21T21:40:36.142';duration.inSeconds|$0|$1"},
    {"'P1999999998Y11M30D'", "date|'-999999999-01-01';date|'+999999999-12-31';duration.between|$0|$1"},
    {"'PT17531639991215H59M59S'",
     "localdatetime|'-999999999-01-01';localdatetime|'+999999999-12-31T23:59:59';duration.inSeconds|$0|$1"},
    {"!arg", "duration|'P'"},
    {"!arg", "duration|'PT'"},
    {"!arg", "duration|'P1Y2'"},
    {"!arg", "duration|'PT1H2D'"},
    {"!arg", "duration|'P1D1Y'"},
    {"!arg", "duration|'P2012-13-02T14:37:21'"},
    {"!arg", "duration|{weeks: 1, fortnights: 1}"},
    {"!arg", "duration|{years: 9223372036854775807}"},
    {"!type", "duration|{days: '1'}"},
    {"!type", "duration|1"},
};

CN_TEST(u_fn_duration)
{
    CN_CHECK(RUN_ROWS(duration_rows));
}
