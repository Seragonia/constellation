/* The C runner of tests/bindings/scenarios.txt (x_api_scenarios), the script that the Java and Python runners also
 * run. */
#include "engine_test.h"

#include <stdarg.h>
#include <stdlib.h>

#define TRY(call)                                                                                                      \
    do {                                                                                                               \
        const cn_status try_status = (call);                                                                           \
        if (try_status != CN_OK) return try_status;                                                                    \
    } while (0)

enum { NAMES_MAX = 64, CANON_MAX = 4096 };

struct name {
    char name[24];
    uint64_t handle;
    uint32_t kind;
};

struct run {
    char path[CN_TEST_PATH];
    cn_db database;
    bool open;
    struct name names[NAMES_MAX];
    uint32_t n_names;
    cn_test_thread *canceller;
    const char *scenario;
    uint32_t line;
    struct source {
        uint8_t bytes[CANON_MAX];
        uint32_t len, at;
    } source;
};

static cn_status source_read(void *ctx, uint8_t *dst, uint32_t cap, uint32_t *n)
{
    struct source *s = ctx;
    *n = s->len - s->at < cap ? s->len - s->at : cap;
    memcpy(dst, s->bytes + s->at, *n);
    s->at += *n;
    return CN_OK;
}

static const struct {
    const char *name;
    cn_status code;
} codes[] = {
    {"ERR_SYNTAX", CN_ERR_SYNTAX},
    {"ERR_SEMANTIC", CN_ERR_SEMANTIC},
    {"ERR_TYPE", CN_ERR_TYPE},
    {"ERR_ARGUMENT", CN_ERR_ARGUMENT},
    {"ERR_CONSTRAINT", CN_ERR_CONSTRAINT},
    {"ERR_CANCELLED", CN_ERR_CANCELLED},
    {"ERR_TXN_ABORTED", CN_ERR_TXN_ABORTED},
    {"ERR_MISUSE", CN_ERR_MISUSE},
    {"ERR_CONFLICT", CN_ERR_CONFLICT},
    {"ERR_UNSUPPORTED", CN_ERR_UNSUPPORTED},
    {"ERR_ENTITY_NOT_FOUND", CN_ERR_ENTITY_NOT_FOUND},
    {"ERR_NOT_ALLOWED", CN_ERR_NOT_ALLOWED},
    {"ERR_HANDLE_CLOSED", CN_ERR_HANDLE_CLOSED},
};

/* Names of CN_DIAG_*, CN_EVENT_* and CN_KIND_* by value. */
static const char *const diags[] = {"",          "SYNTAX",      "UNKNOWN_NAME", "TYPE",
                                    "ARGUMENTS", "UNSUPPORTED", "NOT_ALLOWED",  "OTHER"};
static const char *const events[] = {"", "STMT_END", "GRANT_WAIT", "SPILL", "COMMIT", "CHECKPOINT"};
static const char *const kinds[] = {"", "database", "connection", "statement", "builder", "result", "batch"};

static uint32_t index_of(const char *const *names, uint32_t n, const char *name)
{
    for (uint32_t i = 1; name != nullptr && i < n; i++)
        if (strcmp(names[i], name) == 0) return i;
    return 0;
}

static const struct {
    const char *name;
    uint32_t type;
} types[] = {
    {"NULL", CN_TYPE_NULL},       {"BOOL", CN_TYPE_BOOL},         {"INT64", CN_TYPE_INT64},
    {"FLOAT64", CN_TYPE_FLOAT64}, {"DECIMAL", CN_TYPE_DECIMAL},   {"STRING", CN_TYPE_STRING},
    {"DATE", CN_TYPE_DATE},       {"DATETIME", CN_TYPE_DATETIME}, {"JSON", CN_TYPE_JSON},
};

/* The handle named name. A kind other than 0 creates the name as a handle of that kind. */
static struct name *name_of(struct run *run, const char *name, uint32_t kind)
{
    if (name == nullptr) return nullptr;
    for (uint32_t i = 0; i < run->n_names; i++)
        if (strcmp(run->names[i].name, name) == 0) return &run->names[i];
    if (kind == 0 || run->n_names == NAMES_MAX || strlen(name) >= sizeof run->names[0].name) return nullptr;
    struct name *n = &run->names[run->n_names++];
    strcpy(n->name, name);
    n->handle = 0;
    n->kind = kind;
    return n;
}

static uint64_t *slot_of(struct run *run, const char *name, uint32_t kind)
{
    struct name *n = name_of(run, name, kind);
    return n != nullptr ? &n->handle : nullptr;
}

static cn_status close_name(const struct name *n)
{
    switch (n->kind) {
    case CN_KIND_BATCH: return cn_batch_release((cn_batch){n->handle});
    case CN_KIND_RESULT: return cn_result_close((cn_result){n->handle});
    case CN_KIND_STMT: return cn_stmt_close((cn_stmt){n->handle});
    default: return cn_disconnect((cn_conn){n->handle});
    }
}

/* Canonical text */

struct out {
    char text[CANON_MAX];
    size_t len;
    bool ok;
};

static void put(struct out *o, const char *format, ...) __attribute__((format(printf, 2, 3)));
static void put(struct out *o, const char *format, ...)
{
    va_list args;
    va_start(args, format);
    const int n = vsnprintf(o->text + o->len, sizeof o->text - o->len, format, args);
    va_end(args);
    if (n < 0 || (size_t)n >= sizeof o->text - o->len)
        o->ok = false;
    else
        o->len += (size_t)n;
}

static uint32_t crc_add(uint32_t crc, const uint8_t *bytes, uint64_t n)
{
    crc = ~crc;
    for (uint64_t i = 0; i < n; i++) {
        crc ^= bytes[i];
        for (int k = 0; k < 8; k++) crc = crc >> 1 ^ (0xEDB88320u & (0u - (crc & 1)));
    }
    return ~crc;
}

/* A large string or bytes value read through its lob: its length and CRC-32. */
static void put_lob(struct out *o, cn_lob lob, bool string)
{
    static uint8_t buf[4096];
    uint64_t at = 0;
    uint32_t crc = 0, n = 0;
    while (o->ok && cn_lob_read(lob, at, buf, sizeof buf, &n, nullptr) == CN_OK && n != 0) {
        crc = crc_add(crc, buf, n);
        at += n;
    }
    put(o, "%s#%llu:%08x", string ? "s" : "x", (unsigned long long)at, crc);
    (void)cn_lob_close(lob);
}

static void put_civil(struct out *o, int64_t days)
{
    // Converts days since 1970-01-01 to a proleptic Gregorian date (H. Hinnant's civil_from_days).
    const int64_t z = days + 719468, era = (z >= 0 ? z : z - 146096) / 146097;
    const int64_t doe = z - era * 146097, yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    const int64_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100), mp = (5 * doy + 2) / 153;
    const int64_t d = doy - (153 * mp + 2) / 5 + 1, m = mp < 10 ? mp + 3 : mp - 9, y = yoe + era * 400 + (m <= 2);
    put(o, "%04lld-%02lld-%02lld", (long long)y, (long long)m, (long long)d);
}

static void put_clock(struct out *o, int64_t nanos)
{
    const int64_t s = nanos / 1000000000;
    put(o, "%02lld:%02lld:%02lld.%09lld", (long long)(s / 3600), (long long)(s / 60 % 60), (long long)(s % 60),
        (long long)(nanos % 1000000000));
}

static void put_offset(struct out *o, const cn_value *v)
{
    const int32_t off = v->u.temporal.offset_seconds, a = off < 0 ? -off : off;
    put(o, "%c%02d:%02d", off < 0 ? '-' : '+', a / 3600, a / 60 % 60);
    if (v->u.temporal.zone_len != 0) put(o, "[%.*s]", (int)v->u.temporal.zone_len, v->u.temporal.zone);
}

static void put_scalar(struct out *o, const cn_value *v)
{
    switch (v->type) {
    case CN_TYPE_NULL: put(o, "null"); break;
    case CN_TYPE_BOOL: put(o, v->u.boolean ? "true" : "false"); break;
    case CN_TYPE_INT64: put(o, "%lld", (long long)v->u.i64); break;
    case CN_TYPE_FLOAT64: {
        uint64_t bits;
        memcpy(&bits, &v->u.f64, 8);
        put(o, "f:%016llx", (unsigned long long)bits);
        break;
    }
    case CN_TYPE_DECIMAL: {
        const char *digits = v->u.decimal.digits;
        const int64_t n = (int64_t)v->u.decimal.digits_len, scale = v->u.decimal.scale;
        put(o, "d:%s", v->u.decimal.negative ? "-" : "");
        if (scale <= 0) {
            put(o, "%.*s", (int)n, digits);
            for (int64_t i = 0; i < -scale; i++) put(o, "0");
        } else if (scale >= n) {
            put(o, "0.");
            for (int64_t i = 0; i < scale - n; i++) put(o, "0");
            put(o, "%.*s", (int)n, digits);
        } else {
            put(o, "%.*s.%.*s", (int)(n - scale), digits, (int)scale, digits + n - scale);
        }
        break;
    }
    case CN_TYPE_STRING:
    case CN_TYPE_BYTES: {
        const bool string = v->type == CN_TYPE_STRING;
        if (v->u.bytes.len > 64) {
            put(o, "%s#%llu:%08x", string ? "s" : "x", (unsigned long long)v->u.bytes.len,
                crc_add(0, v->u.bytes.ptr, v->u.bytes.len));
        } else if (string) {
            put(o, "\"%.*s\"", (int)v->u.bytes.len, (const char *)v->u.bytes.ptr);
        } else {
            put(o, "x:");
            for (uint64_t i = 0; i < v->u.bytes.len; i++) put(o, "%02x", v->u.bytes.ptr[i]);
        }
        break;
    }
    case CN_TYPE_DATE:
        put(o, "date:");
        put_civil(o, v->u.temporal.days);
        break;
    case CN_TYPE_LOCAL_TIME:
        put(o, "ltime:");
        put_clock(o, v->u.temporal.nanos);
        break;
    case CN_TYPE_TIME:
        put(o, "time:");
        put_clock(o, v->u.temporal.nanos);
        put_offset(o, v);
        break;
    case CN_TYPE_LOCAL_DATETIME:
    case CN_TYPE_DATETIME:
        put(o, v->type == CN_TYPE_DATETIME ? "dt:" : "ldt:");
        put_civil(o, v->u.temporal.days);
        put(o, "T");
        put_clock(o, v->u.temporal.nanos);
        if (v->type == CN_TYPE_DATETIME) put_offset(o, v);
        break;
    case CN_TYPE_DURATION:
        put(o, "dur:%lld,%lld,%lld,%d", (long long)v->u.duration.months, (long long)v->u.duration.days,
            (long long)v->u.duration.seconds, v->u.duration.nanos);
        break;
    default: put(o, "?type%u", v->type); break;
    }
}

/* A list or map through the value reader that opening returned. */
static void put_reader(struct out *o, cn_status opened, cn_value_reader reader)
{
    bool first[64] = {true};
    uint32_t depth = 0;
    if (opened != CN_OK) {
        o->ok = false;
        return;
    }
    for (bool done = false; !done && o->ok;) {
        cn_value_event event = 0;
        cn_value v;
        if (cn_value_reader_next(reader, &event, &v, nullptr) != CN_OK || depth >= 63) {
            o->ok = false;
            break;
        }
        const bool item = event == CN_VE_SCALAR || event == CN_VE_LARGE_SCALAR || event == CN_VE_LIST_BEGIN ||
                          event == CN_VE_MAP_BEGIN || event == CN_VE_MAP_KEY;
        if (item && depth > 0 && !first[depth]) put(o, ",");
        if (item && depth > 0) first[depth] = false;
        switch (event) {
        case CN_VE_SCALAR: put_scalar(o, &v); break;
        case CN_VE_LARGE_SCALAR: {
            cn_lob lob;
            if (cn_value_reader_lob(reader, &lob) != CN_OK)
                o->ok = false;
            else
                put_lob(o, lob, v.type == CN_TYPE_STRING);
            break;
        }
        case CN_VE_LIST_BEGIN:
        case CN_VE_MAP_BEGIN:
            put(o, event == CN_VE_LIST_BEGIN ? "[" : "{");
            first[++depth] = true;
            break;
        case CN_VE_MAP_KEY:
            put(o, "%.*s:", (int)v.u.bytes.len, (const char *)v.u.bytes.ptr);
            // The key's value follows without a comma.
            first[depth] = true;
            break;
        case CN_VE_LIST_END:
        case CN_VE_MAP_END:
            put(o, event == CN_VE_LIST_END ? "]" : "}");
            first[--depth] = false;
            break;
        case CN_VE_END: done = true; break;
        default: o->ok = false; break;
        }
    }
    (void)cn_value_reader_close(reader);
}

/* A cell or, when part is not 0, that part of the node or relationship in the cell. */
static void put_cell(struct out *o, cn_batch batch, uint32_t col, uint32_t row, uint32_t part)
{
    cn_value v;
    cn_value_reader reader = {0};
    if (cn_batch_value(batch, col, row, &v) != CN_OK) {
        o->ok = false;
        return;
    }
    if (part != 0) {
        put_reader(o, cn_element_open(batch, &v, part, nullptr, 0, &reader, nullptr), reader);
    } else if (v.type == CN_TYPE_LIST || v.type == CN_TYPE_MAP) {
        put_reader(o, cn_value_reader_open(batch, col, row, &reader, nullptr), reader);
    } else if ((v.type == CN_TYPE_STRING || v.type == CN_TYPE_BYTES) && v.flags & CN_VALUE_LARGE) {
        cn_lob lob;
        if (cn_lob_open(batch, col, row, &lob, nullptr) != CN_OK)
            o->ok = false;
        else
            put_lob(o, lob, v.type == CN_TYPE_STRING);
    } else {
        put_scalar(o, &v);
    }
}

/* Steps */

struct cancel_arg {
    cn_conn conn;
    uint32_t ms;
};

static int cancel_later(void *arg)
{
    struct cancel_arg *c = arg;
    cn_test_sleep(c->ms);
    struct cn_progress progress = {.struct_size = sizeof progress};
    while (cn_progress(c->conn, &progress) == CN_OK && progress.state < CN_PROGRESS_RUNNING) cn_test_yield();
    (void)cn_cancel(c->conn);
    free(c);
    return 0;
}

/* The next space-separated word of *at. rest takes the whole remainder. */
static char *word(char **at, bool rest)
{
    char *w = *at;
    if (w == nullptr || *w == 0) return nullptr;
    if (rest) {
        *at = nullptr;
        return w;
    }
    char *space = strchr(w, ' ');
    if (space != nullptr) *space++ = 0;
    *at = space;
    return w;
}

static cn_status step(struct run *run, char *at, cn_error *error)
{
    const char *verb = word(&at, false);
    char *a = word(&at, false);
    if (strcmp(verb, "connect") == 0) {
        uint64_t *c = slot_of(run, a, CN_KIND_CONN);
        return c == nullptr ? CN_ERR_ARGUMENT : cn_connect(run->database, (cn_conn *)c, error);
    }
    if (strcmp(verb, "begin") == 0 || strcmp(verb, "commit") == 0 || strcmp(verb, "rollback") == 0 ||
        strcmp(verb, "cancel") == 0) {
        uint64_t *c = slot_of(run, a, 0);
        if (c == nullptr) return CN_ERR_ARGUMENT;
        const cn_conn conn = {*c};
        if (verb[0] == 'b') return cn_begin(conn, 0, error);
        if (verb[0] == 'r') return cn_rollback(conn);
        if (verb[1] == 'o') {
            cn_commit_info info = {.struct_size = sizeof info};
            return cn_commit(conn, &info, error);
        }
        struct cancel_arg *arg = malloc(sizeof *arg);
        if (arg == nullptr) return CN_ERR_ARGUMENT;
        *arg = (struct cancel_arg){conn, (uint32_t)atoi(word(&at, false))};
        run->canceller = cn_test_thread_start(cancel_later, arg);
        return run->canceller != nullptr ? CN_OK : CN_ERR_ARGUMENT;
    }
    if (strcmp(verb, "prepare") == 0) {
        uint64_t *s = slot_of(run, a, CN_KIND_STMT), *c = slot_of(run, word(&at, false), 0);
        const char *text = word(&at, true);
        if (s == nullptr || c == nullptr || text == nullptr) return CN_ERR_ARGUMENT;
        return cn_prepare((cn_conn){*c}, CN_LANG_OPENCYPHER, text, strlen(text), 0, (cn_stmt *)s, error);
    }
    if (strcmp(verb, "bind") == 0) {
        uint64_t *s = slot_of(run, a, 0);
        const char *name = word(&at, false), *type = word(&at, false), *text = word(&at, true);
        if (s == nullptr || name == nullptr || type == nullptr || text == nullptr) return CN_ERR_ARGUMENT;
        for (size_t i = 0; i < sizeof types / sizeof types[0]; i++)
            if (strcmp(types[i].name, type) == 0)
                return cn_bind_text((cn_stmt){*s}, name, strlen(name), types[i].type, text, strlen(text), error);
        return CN_ERR_ARGUMENT;
    }
    if (strcmp(verb, "execute") == 0) {
        uint64_t *r = slot_of(run, a, CN_KIND_RESULT), *s = slot_of(run, word(&at, false), 0);
        return r == nullptr || s == nullptr ? CN_ERR_ARGUMENT : cn_execute((cn_stmt){*s}, (cn_result *)r, error);
    }
    if (strcmp(verb, "next") == 0 || strcmp(verb, "eof") == 0) {
        const bool eof = verb[0] == 'e';
        uint64_t *b = eof ? nullptr : slot_of(run, a, CN_KIND_BATCH), *r = slot_of(run, eof ? a : word(&at, false), 0);
        cn_batch batch;
        if (r == nullptr || (!eof && b == nullptr)) return CN_ERR_ARGUMENT;
        cn_status status = cn_result_next((cn_result){*r}, &batch, error);
        if (eof) {
            if (status == CN_OK) cn_batch_release(batch);
            return status == CN_EOF ? CN_OK : status == CN_OK ? CN_ERR_ARGUMENT : status;
        }
        if (status != CN_OK) return status;
        *b = batch.v;
        uint32_t rows = 0;
        const char *want = word(&at, false);
        TRY(cn_batch_rows(batch, &rows));
        if (want != nullptr && (strcmp(want, "*") == 0 ? rows > 0 : rows == (uint32_t)atoi(want))) return CN_OK;
        printf("  %s:%u: %u rows\n", run->scenario, run->line, rows);
        return CN_ERR_ARGUMENT;
    }
    if (strcmp(verb, "value") == 0 || strcmp(verb, "read") == 0 || strcmp(verb, "labels") == 0 ||
        strcmp(verb, "properties") == 0) {
        uint64_t *b = slot_of(run, a, 0);
        const uint32_t col = (uint32_t)atoi(word(&at, false)), row = (uint32_t)atoi(word(&at, false));
        const bool read = verb[0] == 'r';
        const uint64_t offset = read ? strtoull(word(&at, false), nullptr, 10) : 0;
        const char *want = word(&at, true);
        static struct out o;
        o.len = 0;
        o.ok = true;
        o.text[0] = 0;
        if (b == nullptr || want == nullptr) return CN_ERR_ARGUMENT;
        if (read) {
            cn_lob lob;
            static char buf[CANON_MAX];
            uint32_t n = 0;
            TRY(cn_lob_open((cn_batch){*b}, col, row, &lob, error));
            const cn_status status = cn_lob_read(lob, offset, buf, sizeof buf, &n, error);
            (void)cn_lob_close(lob);
            TRY(status);
            put(&o, "\"%.*s\"", (int)n, buf);
        } else {
            const uint32_t part = verb[0] == 'l' ? CN_PART_LABELS : verb[0] == 'p' ? CN_PART_PROPERTIES : 0;
            put_cell(&o, (cn_batch){*b}, col, row, part);
        }
        if (o.ok && strcmp(o.text, want) == 0) return CN_OK;
        printf("  %s:%u: got %s\n", run->scenario, run->line, o.ok ? o.text : "(no text)");
        return CN_ERR_ARGUMENT;
    }
    if (strcmp(verb, "close") == 0 || strcmp(verb, "release") == 0) {
        const struct name *n = name_of(run, a, 0);
        return n == nullptr ? CN_ERR_ARGUMENT : close_name(n);
    }
    if (strcmp(verb, "template") == 0) {
        const char *text = word(&at, true);
        if (a == nullptr || text == nullptr) return CN_ERR_ARGUMENT;
        return cn_template_add(run->database, a, strlen(a), CN_LANG_OPENCYPHER, text, strlen(text), error);
    }
    if (strcmp(verb, "use") == 0) {
        uint64_t *s = slot_of(run, a, CN_KIND_STMT), *c = slot_of(run, word(&at, false), 0);
        const char *name = word(&at, false);
        if (s == nullptr || c == nullptr || name == nullptr) return CN_ERR_ARGUMENT;
        return cn_template_prepare((cn_conn){*c}, name, strlen(name), (cn_stmt *)s, error);
    }
    if (strcmp(verb, "templates") == 0 || strcmp(verb, "grammar") == 0) {
        uint64_t *r = slot_of(run, a, CN_KIND_RESULT), *c = slot_of(run, word(&at, false), 0);
        if (r == nullptr || c == nullptr) return CN_ERR_ARGUMENT;
        if (verb[0] == 't') return cn_template_list((cn_conn){*c}, (cn_result *)r, error);
        return cn_grammar_export((cn_conn){*c}, CN_LANG_OPENCYPHER, (cn_result *)r, error);
    }
    if (strcmp(verb, "restrict") == 0) {
        uint64_t *c = slot_of(run, a, 0);
        const char *mode = word(&at, false);
        if (c == nullptr || mode == nullptr) return CN_ERR_ARGUMENT;
        return cn_conn_restrict((cn_conn){*c}, strcmp(mode, "READ_ONLY") == 0        ? CN_CONN_READ_ONLY
                                               : strcmp(mode, "TEMPLATES_ONLY") == 0 ? CN_CONN_TEMPLATES_ONLY
                                                                                     : 0);
    }
    if (strcmp(verb, "source") == 0) {
        uint64_t *s = slot_of(run, a, 0);
        const char *name = word(&at, false), *text = word(&at, true);
        if (s == nullptr || name == nullptr || text == nullptr) return CN_ERR_ARGUMENT;
        run->source.len = 0;
        run->source.at = 0;
        for (const char *p = text; *p != 0 && run->source.len < sizeof run->source.bytes; p++) {
            const bool newline = p[0] == '\\' && p[1] == 'n';
            run->source.bytes[run->source.len++] = newline ? '\n' : (uint8_t)*p;
            p += newline;
        }
        const cn_source source = {.struct_size = sizeof source, .read = source_read, .ctx = &run->source};
        return cn_bind_source((cn_stmt){*s}, name, strlen(name), &source);
    }
    if (strcmp(verb, "diag") == 0) {
        // The error of the previous step, which this verb does not overwrite.
        static char buf[CANON_MAX];
        uint32_t n = 0;
        const char *name = word(&at, false);
        if (index_of(diags, sizeof diags / sizeof diags[0], a) != cn_error_kind(error) || name == nullptr ||
            cn_error_name(error, buf, sizeof buf, &n) != CN_OK)
            return CN_ERR_ARGUMENT;
        bool same = n == (strcmp(name, "-") == 0 ? 0 : strlen(name)) && memcmp(buf, name, n) == 0;
        uint32_t i = 0;
        for (const char *want = word(&at, false); same && want != nullptr; want = word(&at, false), i++)
            same = cn_error_suggestion(error, i, buf, sizeof buf, &n) == CN_OK && n == strlen(want) &&
                   memcmp(buf, want, n) == 0;
        return same && cn_error_suggestion(error, i, buf, sizeof buf, &n) == CN_EOF ? CN_OK : CN_ERR_ARGUMENT;
    }
    if (strcmp(verb, "events") == 0) {
        static cn_event got[64];
        const uint32_t kind = index_of(events, sizeof events / sizeof events[0], a);
        bool found = false;
        for (uint32_t n = sizeof got / sizeof got[0]; n == sizeof got / sizeof got[0];) {
            uint64_t lost = 0;
            TRY(cn_events_read(run->database, got, sizeof got / sizeof got[0], &n, &lost));
            for (uint32_t i = 0; i < n; i++) found = found || got[i].kind == kind;
        }
        return kind != 0 && found ? CN_OK : CN_ERR_ARGUMENT;
    }
    if (strcmp(verb, "handles") == 0) {
        uint32_t counts[16] = {0};
        const uint32_t kind = index_of(kinds, sizeof kinds / sizeof kinds[0], a);
        const char *want = word(&at, false);
        TRY(cn_db_open_handles(run->database, counts, 16));
        if (kind != 0 && want != nullptr && counts[kind] == (uint32_t)atoi(want)) return CN_OK;
        printf("  %s:%u: %u open\n", run->scenario, run->line, counts[kind]);
        return CN_ERR_ARGUMENT;
    }
    return CN_ERR_ARGUMENT;
}

static bool scenario_end(struct run *run)
{
    if (!run->open) return true;
    if (run->canceller != nullptr) {
        cn_test_thread_wait(run->canceller, UINT32_MAX, nullptr);
        run->canceller = nullptr;
    }
    for (uint32_t i = run->n_names; i-- > 0;) (void)close_name(&run->names[i]);
    run->open = false;
    run->n_names = 0;
    const bool closed = all_closed(run->database);
    return cn_close(run->database) == CN_OK && cn_test_remove(run->path) && closed;
}

static char *script(void)
{
    char path[CN_TEST_PATH];
    snprintf(path, sizeof path, "%s/../../tests/bindings/scenarios.txt", CN_SCRATCH_DIR);
    FILE *file = fopen(path, "rb");
    if (file == nullptr) return nullptr;
    char *text = nullptr;
    if (fseek(file, 0, SEEK_END) == 0) {
        const long size = ftell(file);
        text = size > 0 ? malloc((size_t)size + 1) : nullptr;
        if (text != nullptr && (fseek(file, 0, SEEK_SET) != 0 || fread(text, 1, (size_t)size, file) != (size_t)size)) {
            free(text);
            text = nullptr;
        }
        if (text != nullptr) text[size] = 0;
    }
    fclose(file);
    return text;
}

CN_TEST(x_api_scenarios)
{
    char *text = script();
    static struct run run;
    static cn_error error;
    uint32_t steps = 0, wrong = 0;
    CN_CHECK(text != nullptr);
    char *next = text;
    for (uint32_t line = 1; next != nullptr && *next != 0; line++) {
        char *at = next, *end = strchr(next, '\n');
        next = end != nullptr ? end + 1 : nullptr;
        if (end != nullptr) *end = 0;
        if (end != nullptr && end > at && end[-1] == '\r') end[-1] = 0;
        if (*at == 0 || *at == '#') continue;
        if (strncmp(at, "scenario ", 9) == 0) {
            CN_CHECK(scenario_end(&run));
            run.scenario = at + 9;
            scratch_path(run.path, sizeof run.path, "scenario");
            CN_CHECK(db_open_at(run.path, &run.database) == CN_OK);
            run.open = true;
            continue;
        }
        run.line = line;
        cn_status want = CN_OK;
        if (*at == '!') {
            const char *code = word(&at, false) + 1;
            want = CN_ERR_INTERNAL;
            for (size_t i = 0; i < sizeof codes / sizeof codes[0]; i++)
                if (strcmp(codes[i].name, code) == 0) want = codes[i].code;
        }
        const cn_status got = step(&run, at, &error);
        steps++;
        if (got != want) {
            printf("  %s:%u: status %u, want %u\n", run.scenario, line, got, want);
            wrong++;
        }
    }
    CN_CHECK(scenario_end(&run));
    free(text);
    CN_CHECK(wrong == 0 && steps > 100);
}
