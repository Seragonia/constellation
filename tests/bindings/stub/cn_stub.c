/* The smallest engine behind constellation.h that the binding tests need, answering as src/api does. Statements:
 *   RETURN $a, $b AS b ...                one row echoing the bound parameters, one column each, named as written
 *   UNWIND range(1, N) AS i RETURN i      N int64 rows in batches of 1,024; N >= 10^9 runs until cancelled
 *   CREATE ...                            a write with no rows
 *   COPY x FROM $src / COPY (...) TO $out read every bound source and count its lines after the header as rows and
 *                                         nodes, or write three lines to the sink
 *   anything else                         CN_ERR_SYNTAX at position 0
 * Markers in a statement run inside a transaction: "stub:commit_unknown" and "stub:slow_commit" (the commit waits until
 * the interrupt poll fires and then ignores it, as a queued commit does). A value reader's next() on the string
 * "stub:held_value" waits for a cancel, and the bytes it lends are gone if the reader or the database closed meanwhile.
 * Objects are never freed, only their slots, so a stale handle stays harmless. */
#include "cn_arrow_abi.h"
#include "cn_record.h"
#include "constellation.h"
#include "constellation_arrow.h"

#include <ctype.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <windows.h>
static void stub_sleep_ms(uint32_t ms)
{
    Sleep(ms);
}
static uint64_t stub_now_ms(void)
{
    return GetTickCount64();
}
#else
#include <time.h>
static void stub_sleep_ms(uint32_t ms)
{
    struct timespec t = {.tv_sec = ms / 1000, .tv_nsec = (long)(ms % 1000) * 1000000L};
    nanosleep(&t, nullptr);
}
static uint64_t stub_now_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000u + (uint64_t)t.tv_nsec / 1000000u;
}
#endif

#define STUB_ABI     0x00000001u /* 0.1 */
#define SLOTS        4096u
#define MAX_PARAMS   16u
#define NAME_MAX_LEN 63u
#define BATCH_ROWS   1024u
#define LONG_RANGE   1000000000ull
#define SLAB         65536u

static void *stub_alloc(size_t n)
{
    void *p = calloc(1, n ? n : 1);
    if (!p) abort();
    return p;
}

/* Errors: the stub's layout inside the opaque cn_error. */
struct stub_err {
    uint32_t code, detail, phase, retryable, kind, has_token;
    uint64_t position;
    int64_t os;
    uint8_t token[32];
    char lang[64];
    char name[65];
    char sugg[3][24];
    char msg[256];
};
static_assert(sizeof(struct stub_err) <= sizeof(cn_error));

static cn_status fail(cn_error *e, cn_status code, uint32_t phase, const char *msg)
{
    if (e) {
        struct stub_err s = {0};
        s.code = code;
        s.phase = phase;
        s.position = UINT64_MAX;
        s.retryable = code == CN_ERR_BUSY || code == CN_ERR_CONFLICT;
        snprintf(s.msg, sizeof s.msg, "%s", msg);
        memset(e, 0, sizeof *e);
        memcpy(e, &s, sizeof s);
    }
    return code;
}

static struct stub_err err_of(const cn_error *e)
{
    struct stub_err s;
    memcpy(&s, e, sizeof s);
    return s;
}

uint32_t cn_error_code(const cn_error *e)
{
    return err_of(e).code;
}
uint32_t cn_error_detail(const cn_error *e)
{
    return err_of(e).detail;
}
uint32_t cn_error_phase(const cn_error *e)
{
    return err_of(e).phase;
}
uint64_t cn_error_position(const cn_error *e)
{
    return err_of(e).position;
}
int64_t cn_error_os(const cn_error *e)
{
    return err_of(e).os;
}
const char *cn_error_message(const cn_error *e)
{
    return (const char *)e + offsetof(struct stub_err, msg);
}
const char *cn_error_language_code(const cn_error *e)
{
    return (const char *)e + offsetof(struct stub_err, lang);
}
uint32_t cn_error_retryable(const cn_error *e)
{
    return err_of(e).retryable;
}
uint32_t cn_error_kind(const cn_error *e)
{
    return err_of(e).kind;
}

cn_status cn_error_token(const cn_error *e, uint8_t token[32])
{
    struct stub_err s = err_of(e);
    memcpy(token, s.token, 32);
    return s.has_token ? CN_OK : CN_ERR_MISUSE;
}

static cn_status copy_out(const char *s, char *buf, uint32_t cap, uint32_t *n)
{
    size_t len = strlen(s);
    *n = (uint32_t)len;
    if (len > cap) return CN_ERR_ARGUMENT;
    memcpy(buf, s, len);
    return CN_OK;
}

cn_status cn_error_name(const cn_error *e, char *buf, uint32_t cap, uint32_t *n)
{
    return copy_out((const char *)e + offsetof(struct stub_err, name), buf, cap, n);
}

cn_status cn_error_suggestion(const cn_error *e, uint32_t i, char *buf, uint32_t cap, uint32_t *n)
{
    struct stub_err s = err_of(e);
    *n = 0;
    if (i >= 3 || !s.sugg[i][0]) return CN_EOF;
    return copy_out(s.sugg[i], buf, cap, n);
}

uint32_t cn_abi_version(void)
{
    return STUB_ABI;
}
const char *cn_version_string(void)
{
    return "constellation-stub 0.1";
}

/* Handles */
struct slot {
    uint32_t gen;
    uint32_t kind;
    void *obj;
};
static struct slot g_slots[SLOTS];
static atomic_flag g_lock = ATOMIC_FLAG_INIT;
static uint64_t g_csn = 100;

static void lock(void)
{
    while (atomic_flag_test_and_set_explicit(&g_lock, memory_order_acquire)) {
    }
}
static void unlock(void)
{
    atomic_flag_clear_explicit(&g_lock, memory_order_release);
}

static uint64_t slot_new(uint32_t kind, void *obj)
{
    lock();
    for (uint32_t i = 1; i < SLOTS; i++) {
        if (!g_slots[i].obj) {
            g_slots[i] = (struct slot){g_slots[i].gen + 1, kind, obj};
            uint64_t v = (uint64_t)g_slots[i].gen << 20 | (uint64_t)i << 4 | kind;
            unlock();
            return v;
        }
    }
    unlock();
    abort();
}

static void *slot_get(uint64_t v, uint32_t kind)
{
    uint32_t i = (uint32_t)(v >> 4) & (SLOTS - 1);
    void *obj = nullptr;
    lock();
    if ((v & 15u) == kind && g_slots[i].obj && g_slots[i].gen == (uint32_t)(v >> 20)) obj = g_slots[i].obj;
    unlock();
    return obj;
}

static cn_status slot_close(uint64_t v, uint32_t kind)
{
    uint32_t i = (uint32_t)(v >> 4) & (SLOTS - 1);
    lock();
    if ((v & 15u) == kind && g_slots[i].obj && g_slots[i].gen == (uint32_t)(v >> 20)) g_slots[i].obj = nullptr;
    unlock();
    return CN_OK;
}

/* Values: a cell is a list of reader events, each of which owns a copy of its scalar. */
struct item {
    uint32_t ev;
    cn_value v;
    uint8_t *mem;
};
struct vlist {
    struct item *it;
    uint32_t n, cap;
};

static bool vlist_push(struct vlist *l, uint32_t ev, const cn_value *v)
{
    struct cn_rec_out o = {nullptr, 0};
    if (v && !cn_record_put(v, &o)) return false;
    if (l->n == l->cap) {
        l->cap = l->cap ? 2 * l->cap : 4;
        struct item *grown = realloc(l->it, l->cap * sizeof *grown);
        if (!grown) abort();
        l->it = grown;
    }
    struct item *it = &l->it[l->n++];
    memset(it, 0, sizeof *it);
    it->ev = ev;
    if (v) {
        it->mem = stub_alloc((size_t)o.n);
        o = (struct cn_rec_out){it->mem, 0};
        (void)cn_record_put(v, &o);
        (void)cn_record_get(it->mem, o.n, &it->v);
    }
    return true;
}

static void vlist_free(struct vlist *l)
{
    for (uint32_t i = 0; i < l->n; i++) free(l->it[i].mem);
    free(l->it);
    *l = (struct vlist){0};
}

static void vlist_copy(struct vlist *dst, const struct vlist *src)
{
    *dst = (struct vlist){0};
    for (uint32_t i = 0; i < src->n; i++)
        (void)vlist_push(dst, src->it[i].ev, src->it[i].mem ? &src->it[i].v : nullptr);
}

static cn_value str_value(const char *s, uint64_t len)
{
    cn_value v = {.type = CN_TYPE_STRING};
    v.u.bytes.ptr = (const uint8_t *)s;
    v.u.bytes.len = len;
    return v;
}

static bool is_large(const cn_value *v)
{
    return (v->type == CN_TYPE_STRING || v->type == CN_TYPE_BYTES) && v->u.bytes.len > 1000;
}

/* The value that a cell shows in a batch: the scalar, or the type and direct item count of a container. */
static void cell_value(const struct vlist *l, cn_value *out)
{
    memset(out, 0, sizeof *out);
    const struct item *first = &l->it[0];
    if (first->ev == CN_VE_SCALAR) {
        *out = first->v;
        if (is_large(out)) out->flags = CN_VALUE_LARGE, out->u.bytes.ptr = nullptr;
        return;
    }
    out->type = first->ev == CN_VE_MAP_BEGIN      ? CN_TYPE_MAP
                : first->ev == CN_VE_TRIPLE_BEGIN ? CN_TYPE_RDF_TRIPLE
                : first->ev == CN_VE_PATH_BEGIN   ? CN_TYPE_PATH
                                                  : CN_TYPE_LIST;
    uint32_t depth = 0;
    for (uint32_t i = 1; i < l->n && depth != UINT32_MAX; i++) {
        uint32_t ev = l->it[i].ev;
        bool begin = ev == CN_VE_LIST_BEGIN || ev == CN_VE_MAP_BEGIN || ev == CN_VE_TRIPLE_BEGIN;
        bool end = ev == CN_VE_LIST_END || ev == CN_VE_MAP_END || ev == CN_VE_TRIPLE_END;
        if (depth == 0 && !end && (out->type == CN_TYPE_MAP ? ev == CN_VE_MAP_KEY : true)) out->u.container.count++;
        if (begin) depth++;
        if (end) depth--;
    }
}

/* Objects */
struct db {
    char templates[8][2][128];
    uint32_t n_templates;
    uint64_t memory_limit;
    uint64_t ended; /* executions not yet read as STMT_END events */
    _Atomic uint32_t closed;
};

struct conn {
    struct db *db;
    _Atomic uint32_t running, cancel;
    uint32_t period;
    cn_poll_fn poll;
    void *poll_ctx;
    uint32_t restrict_mode;
    bool in_txn, wrote, commit_unknown, slow_commit;
    uint8_t token[32];
};

enum { Q_ECHO, Q_RANGE, Q_WRITE, Q_COPY_FROM, Q_COPY_TO, Q_TABLE };

struct param {
    char name[NAME_MAX_LEN + 1];
    struct vlist v;
    bool bound;
    cn_source source;
    cn_sink sink;
};

struct stmt {
    struct conn *conn;
    uint32_t kind, n_params;
    uint64_t range, credit;
    bool result_open;
    struct param p[MAX_PARAMS];
    char col[MAX_PARAMS][NAME_MAX_LEN + 1]; /* an echo's column names: the item's text, or its alias */
};

struct result {
    struct stmt *st;
    uint32_t kind, ncols, nrows;
    char col[MAX_PARAMS][NAME_MAX_LEN + 1];
    struct vlist *cells; /* nrows * ncols */
    uint64_t next_row, total, credit;
    _Atomic uint32_t outstanding;
    bool eof;
    cn_summary sum;
};

struct batch {
    struct result *r;
    uint32_t ncols, nrows;
    struct vlist *cells;
    int64_t i64[BATCH_ROWS];
    uint8_t valid[BATCH_ROWS];
};

struct reader {
    struct conn *conn;
    struct vlist l;
    uint32_t pos;
    int32_t current; /* the large item cn_value_reader_lob opens, or -1 */
    bool done;
};

struct lob {
    uint8_t *bytes;
    uint64_t len, size;
};

struct writer {
    struct stmt *st;
    uint32_t param;
    struct vlist l;
    uint32_t stack[64], depth;
    char *pending; /* a string, bytes or key still receiving pieces */
    uint64_t pending_len;
    uint64_t pending_left; /* bytes a large scalar still takes; UINT64_MAX: until cn_value_writer_end */
    uint32_t pending_type, pending_ev;
    bool has_pending;
};

#define GET(type, kind, h)                                                                                             \
    type *obj = slot_get((h).v, kind);                                                                                 \
    if (!obj) return CN_ERR_HANDLE_CLOSED

/* Database */
cn_status cn_open(const char *path, uint64_t path_len, const cn_open_options *o, cn_db *out, cn_error *e)
{
    (void)path;
    (void)path_len;
    out->v = 0;
    if (o && o->struct_size < 8) return fail(e, CN_ERR_MISUSE, CN_PHASE_OPEN, "struct_size too small");
    if (o && (o->flags & CN_OPEN_CREATE) && (o->flags & CN_OPEN_MUST_EXIST))
        return fail(e, CN_ERR_ARGUMENT, CN_PHASE_OPEN, "CN_OPEN_CREATE with CN_OPEN_MUST_EXIST");
    struct db *db = stub_alloc(sizeof *db);
    db->memory_limit = o && o->memory_limit ? o->memory_limit : 256u << 20;
    out->v = slot_new(CN_KIND_DB, db);
    return CN_OK;
}

cn_status cn_close(cn_db db)
{
    struct db *obj = slot_get(db.v, CN_KIND_DB);
    if (obj) atomic_store_explicit(&obj->closed, 1, memory_order_release);
    return slot_close(db.v, CN_KIND_DB);
}

cn_status cn_db_recovery_info(cn_db h, cn_recovery_info *out)
{
    GET(struct db, CN_KIND_DB, h);
    (void)obj;
    uint32_t size = out->struct_size;
    memset(out, 0, size < sizeof *out ? size : sizeof *out);
    out->struct_size = size;
    return CN_OK;
}

cn_status cn_db_health(cn_db h, struct cn_db_health *out)
{
    GET(struct db, CN_KIND_DB, h);
    (void)obj;
    uint32_t size = out->struct_size;
    memset(out, 0, size < sizeof *out ? size : sizeof *out);
    out->struct_size = size;
    out->check_state = CN_HEALTH_CHECK_NONE;
    return CN_OK;
}

cn_status cn_db_open_handles(cn_db h, uint32_t *counts, uint32_t cap)
{
    GET(struct db, CN_KIND_DB, h);
    (void)obj;
    memset(counts, 0, cap * sizeof *counts);
    lock();
    for (uint32_t i = 0; i < SLOTS; i++)
        if (g_slots[i].obj && g_slots[i].kind < cap) counts[g_slots[i].kind]++;
    unlock();
    return CN_OK;
}

static _Atomic uint64_t g_arrow_live;

cn_status cn_memory_stats(cn_db h, struct cn_memory_stats *out)
{
    GET(struct db, CN_KIND_DB, h);
    uint32_t size = out->struct_size;
    memset(out, 0, size < sizeof *out ? size : sizeof *out);
    out->struct_size = size;
    out->limit = obj->memory_limit;
    out->result_bytes = atomic_load_explicit(&g_arrow_live, memory_order_relaxed) * SLAB;
    return CN_OK;
}

cn_status cn_fs_grant(cn_db h, const char *dir, uint64_t len, uint32_t rights, cn_error *e)
{
    GET(struct db, CN_KIND_DB, h);
    (void)obj;
    (void)dir;
    if (len == 0 || len >= 512 || !rights || (rights & ~(CN_FS_READ | CN_FS_WRITE)))
        return fail(e, CN_ERR_ARGUMENT, CN_PHASE_RUNTIME, "bad grant");
    return CN_OK;
}

cn_status cn_fs_revoke_all(cn_db h)
{
    GET(struct db, CN_KIND_DB, h);
    (void)obj;
    return CN_OK;
}

static uint8_t g_unknown_token[32], g_committed_token[32];
static uint64_t g_committed_csn;

cn_status cn_commit_outcome(cn_db h, const uint8_t token[32], uint32_t *outcome, uint64_t *csn, cn_error *e)
{
    GET(struct db, CN_KIND_DB, h);
    (void)obj;
    (void)e;
    bool unknown = memcmp(token, g_unknown_token, 32) == 0, committed = memcmp(token, g_committed_token, 32) == 0;
    *outcome = unknown || committed ? CN_OUTCOME_COMMITTED : CN_OUTCOME_NOT_COMMITTED;
    *csn = unknown ? 77 : committed ? g_committed_csn : 0;
    return CN_OK;
}

cn_status cn_events_read(cn_db h, cn_event *out, uint32_t cap, uint32_t *n, uint64_t *lost)
{
    GET(struct db, CN_KIND_DB, h);
    *n = 0;
    *lost = 0;
    for (; *n < cap && obj->ended > 0; obj->ended--) {
        memset(&out[*n], 0, sizeof *out);
        out[*n].version = 1;
        out[*n].kind = CN_EVENT_STMT_END;
        out[(*n)++].exec_id = obj->ended;
    }
    return CN_OK;
}

cn_status cn_template_add(cn_db h, const char *name, uint64_t name_len, uint32_t lang, const char *text, uint64_t len,
                          cn_error *e)
{
    GET(struct db, CN_KIND_DB, h);
    if (lang != CN_LANG_OPENCYPHER || name_len == 0 || name_len > 127 || len > 127 || obj->n_templates == 8)
        return fail(e, CN_ERR_ARGUMENT, CN_PHASE_COMPILE, "bad template");
    for (uint32_t i = 0; i < obj->n_templates; i++)
        if (strlen(obj->templates[i][0]) == name_len && !memcmp(obj->templates[i][0], name, name_len))
            return fail(e, CN_ERR_ARGUMENT, CN_PHASE_COMPILE, "template name in use");
    memcpy(obj->templates[obj->n_templates][0], name, name_len);
    memcpy(obj->templates[obj->n_templates][1], text, len);
    obj->n_templates++;
    return CN_OK;
}

/* Connections */
cn_status cn_connect(cn_db h, cn_conn *out, cn_error *e)
{
    out->v = 0;
    struct db *db = slot_get(h.v, CN_KIND_DB);
    if (!db) return fail(e, CN_ERR_HANDLE_CLOSED, CN_PHASE_RUNTIME, "database closed");
    struct conn *c = stub_alloc(sizeof *c);
    c->db = db;
    out->v = slot_new(CN_KIND_CONN, c);
    return CN_OK;
}

cn_status cn_disconnect(cn_conn c)
{
    return slot_close(c.v, CN_KIND_CONN);
}

cn_status cn_cancel(cn_conn h)
{
    GET(struct conn, CN_KIND_CONN, h);
    if (atomic_load_explicit(&obj->running, memory_order_acquire))
        atomic_store_explicit(&obj->cancel, 1, memory_order_release);
    return CN_OK;
}

cn_status cn_conn_set_interrupt(cn_conn h, uint32_t period_ms, cn_poll_fn poll, void *ctx)
{
    GET(struct conn, CN_KIND_CONN, h);
    obj->period = period_ms ? period_ms : 100;
    obj->poll = poll;
    obj->poll_ctx = ctx;
    return CN_OK;
}

cn_status cn_conn_restrict(cn_conn h, uint32_t mode)
{
    GET(struct conn, CN_KIND_CONN, h);
    if (mode & ~(CN_CONN_READ_ONLY | CN_CONN_TEMPLATES_ONLY)) return CN_ERR_ARGUMENT;
    obj->restrict_mode |= mode;
    return CN_OK;
}

cn_status cn_progress(cn_conn h, struct cn_progress *out)
{
    GET(struct conn, CN_KIND_CONN, h);
    uint32_t size = out->struct_size;
    memset(out, 0, size < sizeof *out ? size : sizeof *out);
    out->struct_size = size;
    out->state = atomic_load_explicit(&obj->running, memory_order_acquire) ? CN_PROGRESS_RUNNING : CN_PROGRESS_IDLE;
    return CN_OK;
}

/* Waits until the interrupt poll fires or, with honor, cn_cancel: honored, the call ends cancelled; ignored, it ends
 * normally. Without a poll an ignoring wait ends at once. */
static cn_status conn_wait(struct conn *c, bool honor, cn_error *e)
{
    uint64_t last_poll = stub_now_ms();
    while (honor || c->poll) {
        stub_sleep_ms(2);
        if (c->poll && stub_now_ms() - last_poll >= c->period) {
            last_poll = stub_now_ms();
            if (c->poll(c->poll_ctx)) {
                if (!honor) break;
                atomic_store_explicit(&c->cancel, 1, memory_order_release);
            }
        }
        if (honor && atomic_load_explicit(&c->cancel, memory_order_acquire))
            return fail(e, CN_ERR_CANCELLED, CN_PHASE_RUNTIME, "statement cancelled");
    }
    return CN_OK;
}

static void call_begin(struct conn *c)
{
    atomic_store_explicit(&c->cancel, 0, memory_order_release);
    atomic_store_explicit(&c->running, 1, memory_order_release);
}
static void call_end(struct conn *c)
{
    atomic_store_explicit(&c->running, 0, memory_order_release);
}

/* Statements */
static bool starts(const char *text, uint64_t len, const char *word)
{
    size_t n = strlen(word);
    if (len < n) return false;
    for (size_t i = 0; i < n; i++)
        if (toupper((unsigned char)text[i]) != word[i]) return false;
    return true;
}

static bool contains(const char *text, uint64_t len, const char *needle)
{
    size_t n = strlen(needle);
    for (uint64_t i = 0; i + n <= len; i++)
        if (!memcmp(text + i, needle, n)) return true;
    return false;
}

/* The column names of RETURN item, item AS alias, ...: the alias, otherwise the text of the item. */
static void echo_columns(struct stmt *st, const char *text, uint64_t len)
{
    uint64_t at = 6, end = len;
    for (uint64_t i = 0; i + 1 < len; i++)
        if (text[i] == '/' && text[i + 1] == '*') end = i < end ? i : end;
    for (uint32_t col = 0; col < MAX_PARAMS && at < end; col++) {
        uint64_t stop = at;
        while (stop < end && text[stop] != ',') stop++;
        uint64_t from = at, to = stop;
        for (uint64_t i = from; i + 4 <= to; i++)
            if (!memcmp(text + i, " AS ", 4)) from = i + 4;
        while (from < to && isspace((unsigned char)text[from])) from++;
        while (to > from && isspace((unsigned char)text[to - 1])) to--;
        uint64_t n = to - from < NAME_MAX_LEN ? to - from : NAME_MAX_LEN;
        memcpy(st->col[col], text + from, n);
        at = stop + 1;
    }
}

static cn_status syntax_error(cn_error *e)
{
    fail(e, CN_ERR_SYNTAX, CN_PHASE_COMPILE, "stub: unsupported statement");
    if (e) {
        struct stub_err s = err_of(e);
        s.position = 0;
        s.kind = CN_DIAG_SYNTAX;
        memcpy(s.lang, "SyntaxError.UnexpectedSyntax", 29);
        memcpy(s.name, "RETRUN", 7);
        memcpy(s.sugg[0], "RETURN", 7);
        memcpy(e, &s, sizeof s);
    }
    return CN_ERR_SYNTAX;
}

cn_status cn_prepare(cn_conn h, uint32_t lang, const char *text, uint64_t len, uint32_t flags, cn_stmt *out,
                     cn_error *e)
{
    out->v = 0;
    struct conn *c = slot_get(h.v, CN_KIND_CONN);
    if (!c) return fail(e, CN_ERR_HANDLE_CLOSED, CN_PHASE_COMPILE, "connection closed");
    if (lang != CN_LANG_OPENCYPHER || flags > CN_PROFILE)
        return fail(e, CN_ERR_UNSUPPORTED, CN_PHASE_COMPILE, "stub: openCypher only");
    struct stmt st = {.conn = c, .credit = 2};
    if (starts(text, len, "RETURN"))
        st.kind = Q_ECHO;
    else if (starts(text, len, "UNWIND RANGE(1, ")) {
        st.kind = Q_RANGE;
        for (uint64_t i = 16; i < len && isdigit((unsigned char)text[i]); i++)
            st.range = st.range * 10 + (uint64_t)(text[i] - '0');
    } else if (starts(text, len, "COPY"))
        st.kind = contains(text, len, " TO $") ? Q_COPY_TO : Q_COPY_FROM;
    else if (starts(text, len, "CREATE"))
        st.kind = Q_WRITE;
    else
        return syntax_error(e);
    if (st.kind == Q_ECHO) echo_columns(&st, text, len);
    for (uint64_t i = 0; i < len; i++) {
        if (text[i] != '$') continue;
        uint64_t j = i + 1;
        while (j < len && (isalnum((unsigned char)text[j]) || text[j] == '_')) j++;
        if (j - i - 1 > NAME_MAX_LEN || st.n_params == MAX_PARAMS)
            return fail(e, CN_ERR_UNSUPPORTED, CN_PHASE_COMPILE, "stub: too many or too long parameters");
        bool seen = false;
        for (uint32_t k = 0; k < st.n_params; k++)
            seen |= strlen(st.p[k].name) == j - i - 1 && !memcmp(st.p[k].name, text + i + 1, j - i - 1);
        if (!seen && j > i + 1) memcpy(st.p[st.n_params++].name, text + i + 1, j - i - 1);
        i = j - 1;
    }
    if (c->in_txn && contains(text, len, "stub:commit_unknown")) c->commit_unknown = true;
    if (c->in_txn && contains(text, len, "stub:slow_commit")) c->slow_commit = true;
    struct stmt *s = stub_alloc(sizeof *s);
    *s = st;
    out->v = slot_new(CN_KIND_STMT, s);
    return CN_OK;
}

cn_status cn_template_prepare(cn_conn h, const char *name, uint64_t name_len, cn_stmt *out, cn_error *e)
{
    out->v = 0;
    struct conn *c = slot_get(h.v, CN_KIND_CONN);
    if (!c) return fail(e, CN_ERR_HANDLE_CLOSED, CN_PHASE_COMPILE, "connection closed");
    for (uint32_t i = 0; i < c->db->n_templates; i++)
        if (strlen(c->db->templates[i][0]) == name_len && !memcmp(c->db->templates[i][0], name, name_len))
            return cn_prepare(h, CN_LANG_OPENCYPHER, c->db->templates[i][1], strlen(c->db->templates[i][1]), 0, out, e);
    return fail(e, CN_ERR_ARGUMENT, CN_PHASE_COMPILE, "no such template");
}

cn_status cn_stmt_param_count(cn_stmt h, uint32_t *n)
{
    GET(struct stmt, CN_KIND_STMT, h);
    *n = obj->n_params;
    return CN_OK;
}

cn_status cn_stmt_param_name(cn_stmt h, uint32_t i, uint64_t offset, char *buf, uint32_t cap, uint32_t *n,
                             uint64_t *len)
{
    GET(struct stmt, CN_KIND_STMT, h);
    if (i >= obj->n_params) return CN_ERR_ARGUMENT;
    uint64_t total = strlen(obj->p[i].name);
    *len = total;
    if (offset > total) return CN_ERR_ARGUMENT;
    *n = (uint32_t)(total - offset < cap ? total - offset : cap);
    memcpy(buf, obj->p[i].name + offset, *n);
    return CN_OK;
}

cn_status cn_stmt_close(cn_stmt h)
{
    return slot_close(h.v, CN_KIND_STMT);
}

/* The stub prepares openCypher only, which has no operation to name. */
cn_status cn_stmt_set_text(cn_stmt h, uint32_t option, const char *text, uint64_t len, cn_error *e)
{
    (void)option, (void)text, (void)len;
    if (!slot_get(h.v, CN_KIND_STMT)) return fail(e, CN_ERR_HANDLE_CLOSED, CN_PHASE_RUNTIME, "statement closed");
    return fail(e, CN_ERR_ARGUMENT, CN_PHASE_RUNTIME, "stub: not a GraphQL statement");
}

cn_status cn_stmt_set_u64(cn_stmt h, uint32_t option, uint64_t value)
{
    GET(struct stmt, CN_KIND_STMT, h);
    if (option == CN_STMT_RESULT_CREDIT_BYTES) {
        if (value < SLAB || value > (uint64_t)CN_CREDIT_BATCHES_MAX * SLAB) return CN_ERR_ARGUMENT;
        obj->credit = value / SLAB;
        return CN_OK;
    }
    if (option == CN_STMT_PRIORITY) return value >= 10 && value <= 1000 ? CN_OK : CN_ERR_ARGUMENT;
    return option >= CN_STMT_PRIORITY && option <= CN_STMT_EXPLAIN_GRANT_BYTES ? CN_OK : CN_ERR_ARGUMENT;
}

static struct param *param_find(struct stmt *s, const char *name, uint64_t len)
{
    for (uint32_t i = 0; i < s->n_params; i++)
        if (strlen(s->p[i].name) == len && !memcmp(s->p[i].name, name, len)) return &s->p[i];
    return nullptr;
}

#define GET_PARAM(h, name, len)                                                                                        \
    GET(struct stmt, CN_KIND_STMT, h);                                                                                 \
    struct param *p = param_find(obj, name, len);                                                                      \
    if (!p) return CN_ERR_ARGUMENT

/* What the engine refuses to bind with CN_ERR_UNSUPPORTED: elements, containers and triples. */
static bool unbindable(const cn_value *v)
{
    return v->type == CN_TYPE_NODE || v->type == CN_TYPE_RELATIONSHIP || cn_rec_is_count(v->type);
}

cn_status cn_bind_value(cn_stmt h, const char *name, uint64_t name_len, const cn_value *v)
{
    GET_PARAM(h, name, name_len);
    if (v->flags || !cn_record_valid(v)) return CN_ERR_ARGUMENT;
    if (unbindable(v)) return CN_ERR_UNSUPPORTED;
    vlist_free(&p->v);
    (void)vlist_push(&p->v, CN_VE_SCALAR, v);
    p->bound = true;
    return CN_OK;
}

cn_status cn_bind_text(cn_stmt h, const char *name, uint64_t name_len, uint32_t type, const char *text, uint64_t len,
                       cn_error *e)
{
    GET(struct stmt, CN_KIND_STMT, h);
    struct param *p = param_find(obj, name, name_len);
    if (!p) return fail(e, CN_ERR_ARGUMENT, CN_PHASE_RUNTIME, "no such parameter");
    cn_value v = str_value(text, len);
    if (type == CN_TYPE_INT64) {
        char buf[32] = {0};
        char *end = nullptr;
        if (len == 0 || len >= sizeof buf) return fail(e, CN_ERR_ARGUMENT, CN_PHASE_RUNTIME, "not an integer");
        memcpy(buf, text, len);
        v = (cn_value){.type = CN_TYPE_INT64};
        v.u.i64 = strtoll(buf, &end, 10);
        if (*end) return fail(e, CN_ERR_ARGUMENT, CN_PHASE_RUNTIME, "not an integer");
    } else if (type != CN_TYPE_STRING) {
        return fail(e, CN_ERR_UNSUPPORTED, CN_PHASE_RUNTIME, "stub: int64 and string text only");
    }
    vlist_free(&p->v);
    (void)vlist_push(&p->v, CN_VE_SCALAR, &v);
    p->bound = true;
    return CN_OK;
}

cn_status cn_bind_source(cn_stmt h, const char *name, uint64_t name_len, const cn_source *src)
{
    GET_PARAM(h, name, name_len);
    p->source = *src;
    p->bound = true;
    return CN_OK;
}

cn_status cn_bind_sink(cn_stmt h, const char *name, uint64_t name_len, const cn_sink *sink)
{
    GET_PARAM(h, name, name_len);
    p->sink = *sink;
    p->bound = true;
    return CN_OK;
}

/* Value writer */
cn_status cn_bind_value_begin(cn_stmt h, const char *name, uint64_t name_len, cn_value_writer *out)
{
    out->v = 0;
    GET_PARAM(h, name, name_len);
    struct writer *w = stub_alloc(sizeof *w);
    w->st = obj;
    w->param = (uint32_t)(p - obj->p);
    out->v = slot_new(CN_KIND_VALUE_WRITER, w);
    return CN_OK;
}

static void writer_flush(struct writer *w)
{
    if (!w->has_pending) return;
    cn_value v = str_value(w->pending, w->pending_len);
    v.type = w->pending_type;
    (void)vlist_push(&w->l, w->pending_ev, &v);
    free(w->pending);
    w->pending = nullptr;
    w->pending_len = 0;
    w->has_pending = false;
}

static void writer_append(struct writer *w, const void *p, uint64_t n)
{
    char *grown = realloc(w->pending, (size_t)(w->pending_len + n + 1));
    if (!grown) abort();
    w->pending = grown;
    if (n) memcpy(w->pending + w->pending_len, p, (size_t)n);
    w->pending_len += n;
}

cn_status cn_value_writer_scalar(cn_value_writer h, const cn_value *v)
{
    GET(struct writer, CN_KIND_VALUE_WRITER, h);
    // As the engine: a large string or bytes scalar declares its length and takes its bytes from
    // cn_value_writer_bytes; any other scalar is whole at once.
    bool large = v->flags == CN_VALUE_LARGE && (v->type == CN_TYPE_STRING || v->type == CN_TYPE_BYTES);
    if ((v->flags && !large) || cn_rec_is_count(v->type) || !cn_record_valid(v)) return CN_ERR_ARGUMENT;
    if (unbindable(v)) return CN_ERR_UNSUPPORTED;
    if (obj->has_pending && obj->pending_ev == CN_VE_MAP_KEY) {
        if (v->type != CN_TYPE_STRING || large) return CN_ERR_TYPE;
        writer_append(obj, v->u.bytes.ptr, v->u.bytes.len);
        return CN_OK;
    }
    if (obj->has_pending) return CN_ERR_MISUSE;
    if (v->type == CN_TYPE_STRING || v->type == CN_TYPE_BYTES) {
        obj->has_pending = true;
        obj->pending_type = v->type;
        obj->pending_ev = CN_VE_SCALAR;
        obj->pending_left = large ? v->u.bytes.len : 0;
        if (!large) writer_append(obj, v->u.bytes.ptr, v->u.bytes.len);
        if (obj->pending_left == 0) writer_flush(obj);
        return CN_OK;
    }
    (void)vlist_push(&obj->l, CN_VE_SCALAR, v);
    return CN_OK;
}

cn_status cn_value_writer_scalars(cn_value_writer h, const cn_value *v, uint32_t n)
{
    cn_status status = CN_OK;
    for (uint32_t i = 0; i < n && status == CN_OK; i++) status = cn_value_writer_scalar(h, &v[i]);
    return status;
}

cn_status cn_value_writer_bytes(cn_value_writer h, const void *p, uint32_t n)
{
    GET(struct writer, CN_KIND_VALUE_WRITER, h);
    if (!obj->has_pending) return CN_ERR_MISUSE;
    if (obj->pending_ev == CN_VE_MAP_KEY || obj->pending_left == UINT64_MAX) {
        writer_append(obj, p, n);
        return CN_OK;
    }
    if (n > obj->pending_left) return CN_ERR_ARGUMENT;
    writer_append(obj, p, n);
    obj->pending_left -= n;
    if (obj->pending_left == 0) writer_flush(obj);
    return CN_OK;
}

cn_status cn_value_writer_begin(cn_value_writer h, cn_value_event container)
{
    GET(struct writer, CN_KIND_VALUE_WRITER, h);
    if (obj->has_pending) return CN_ERR_MISUSE;
    if (container == CN_VE_MAP_KEY) {
        if (!obj->depth || obj->stack[obj->depth - 1] != CN_VE_MAP_BEGIN) return CN_ERR_MISUSE;
        obj->has_pending = true;
        obj->pending_type = CN_TYPE_STRING;
        obj->pending_ev = CN_VE_MAP_KEY;
        return CN_OK;
    }
    if (container != CN_VE_LIST_BEGIN && container != CN_VE_MAP_BEGIN) return CN_ERR_ARGUMENT;
    if (obj->depth == 64) return CN_ERR_UNSUPPORTED;
    obj->stack[obj->depth++] = container;
    (void)vlist_push(&obj->l, container, nullptr);
    return CN_OK;
}

cn_status cn_value_writer_end(cn_value_writer h)
{
    GET(struct writer, CN_KIND_VALUE_WRITER, h);
    if (obj->has_pending && obj->pending_ev == CN_VE_MAP_KEY) {
        writer_flush(obj);
        return CN_OK;
    }
    if (obj->has_pending && obj->pending_left != UINT64_MAX) return CN_ERR_ARGUMENT;
    writer_flush(obj);
    if (obj->depth) {
        uint32_t open = obj->stack[--obj->depth];
        (void)vlist_push(&obj->l, open == CN_VE_MAP_BEGIN ? CN_VE_MAP_END : CN_VE_LIST_END, nullptr);
        if (obj->depth) return CN_OK;
    }
    if (obj->l.n == 0) return CN_ERR_MISUSE;
    struct param *p = &obj->st->p[obj->param];
    vlist_free(&p->v);
    p->v = obj->l;
    p->bound = true;
    obj->l = (struct vlist){0};
    return slot_close(h.v, CN_KIND_VALUE_WRITER);
}

cn_status cn_value_writer_close(cn_value_writer h)
{
    return slot_close(h.v, CN_KIND_VALUE_WRITER);
}

/* Execution */
static struct result *result_new(struct stmt *st, uint32_t kind, uint32_t ncols, uint32_t nrows)
{
    struct result *r = stub_alloc(sizeof *r);
    r->st = st;
    r->kind = kind;
    r->ncols = ncols;
    r->nrows = nrows;
    r->credit = st ? st->credit : 2;
    r->cells = stub_alloc((size_t)ncols * nrows * sizeof *r->cells + 1);
    return r;
}

static void table_cell(struct result *r, uint32_t row, uint32_t col, const char *s)
{
    cn_value v = str_value(s, strlen(s));
    (void)vlist_push(&r->cells[row * r->ncols + col], CN_VE_SCALAR, &v);
}

static cn_status run_copy(struct stmt *st, struct result **out, cn_error *e)
{
    uint64_t total = 0, lines = 0;
    for (uint32_t i = 0; i < st->n_params; i++) {
        struct param *p = &st->p[i];
        if (st->kind == Q_COPY_FROM && p->source.read) {
            uint8_t buf[1024];
            for (;;) {
                uint32_t n = 0;
                cn_status s = p->source.read(p->source.ctx, buf, sizeof buf, &n);
                if (s) return fail(e, s, CN_PHASE_RUNTIME, "host source failed");
                if (n == 0) break;
                total += n;
                for (uint32_t k = 0; k < n; k++) lines += buf[k] == '\n';
            }
        } else if (st->kind == Q_COPY_TO && p->sink.write) {
            static const char line[] = "stub export\n";
            cn_status s = CN_OK;
            for (int k = 0; k < 3 && !s; k++) s = p->sink.write(p->sink.ctx, (const uint8_t *)line, sizeof line - 1);
            cn_status f = p->sink.finish(p->sink.ctx, s == CN_OK);
            if (s || f) return fail(e, s ? s : f, CN_PHASE_RUNTIME, "host sink failed");
            total += 3 * (sizeof line - 1);
        }
    }
    if (st->kind == Q_COPY_TO) {
        struct result *r = result_new(st, Q_TABLE, 1, 1);
        memcpy(r->col[0], "bytes", 6);
        cn_value v = {.type = CN_TYPE_INT64};
        v.u.i64 = (int64_t)total;
        (void)vlist_push(&r->cells[0], CN_VE_SCALAR, &v);
        *out = r;
        return CN_OK;
    }
    // The engine's COPY row: every line after the header is a row and a node.
    static const char *const cols[] = {"rows_read",     "nodes_loaded",       "rels_loaded",  "quads_loaded",
                                       "rows_rejected", "duplicates_dropped", "nodes_created"};
    struct result *r = result_new(st, Q_TABLE, 7, 1);
    for (uint32_t i = 0; i < 7; i++) {
        memcpy(r->col[i], cols[i], strlen(cols[i]) + 1);
        cn_value v = {.type = CN_TYPE_INT64};
        v.u.i64 = i < 2 && lines > 0 ? (int64_t)lines - 1 : 0;
        (void)vlist_push(&r->cells[i], CN_VE_SCALAR, &v);
    }
    *out = r;
    return CN_OK;
}

static cn_status execute(struct stmt *st, struct result **out, cn_error *e)
{
    if (st->kind == Q_RANGE) {
        if (st->range >= LONG_RANGE) return conn_wait(st->conn, true, e);
        struct result *r = result_new(st, Q_RANGE, 1, 0);
        memcpy(r->col[0], "i", 2);
        r->total = st->range;
        *out = r;
        return CN_OK;
    }
    for (uint32_t i = 0; i < st->n_params; i++)
        if (!st->p[i].bound) {
            fail(e, CN_ERR_SEMANTIC, CN_PHASE_RUNTIME, "parameter not bound");
            if (e) {
                struct stub_err s = err_of(e);
                s.kind = CN_DIAG_UNKNOWN_NAME;
                memcpy(s.name, st->p[i].name, strlen(st->p[i].name) + 1);
                memcpy(e, &s, sizeof s);
            }
            return CN_ERR_SEMANTIC;
        }
    if (st->kind == Q_WRITE) {
        st->conn->wrote |= st->conn->in_txn;
        *out = result_new(st, Q_TABLE, 0, 0);
        return CN_OK;
    }
    if (st->kind != Q_ECHO) return run_copy(st, out, e);
    struct result *r = result_new(st, Q_TABLE, st->n_params, 1);
    for (uint32_t i = 0; i < st->n_params; i++) {
        memcpy(r->col[i], st->col[i], sizeof r->col[i]);
        vlist_copy(&r->cells[i], &st->p[i].v);
    }
    *out = r;
    return CN_OK;
}

cn_status cn_execute(cn_stmt h, cn_result *out, cn_error *e)
{
    out->v = 0;
    struct stmt *st = slot_get(h.v, CN_KIND_STMT);
    if (!st) return fail(e, CN_ERR_HANDLE_CLOSED, CN_PHASE_RUNTIME, "statement closed");
    if (st->result_open) return fail(e, CN_ERR_MISUSE, CN_PHASE_RUNTIME, "a result of this statement is open");
    call_begin(st->conn);
    struct result *r = nullptr;
    cn_status s = execute(st, &r, e);
    call_end(st->conn);
    st->conn->db->ended++;
    if (s) return s;
    st->result_open = true;
    out->v = slot_new(CN_KIND_RESULT, r);
    return CN_OK;
}

static cn_status internal_result(cn_conn h, struct result *r, cn_result *out, cn_error *e)
{
    out->v = 0;
    if (!slot_get(h.v, CN_KIND_CONN)) return fail(e, CN_ERR_HANDLE_CLOSED, CN_PHASE_RUNTIME, "connection closed");
    out->v = slot_new(CN_KIND_RESULT, r);
    return CN_OK;
}

cn_status cn_check(cn_conn h, uint32_t level, cn_result *report, cn_error *e)
{
    if (level != CN_CHECK_PAGES && level != CN_CHECK_FULL) return fail(e, CN_ERR_ARGUMENT, 0, "bad level");
    struct result *r = result_new(nullptr, Q_TABLE, 5, 0);
    static const char *const cols[] = {"severity", "kind", "page", "keyspace", "detail"};
    for (uint32_t i = 0; i < 5; i++) memcpy(r->col[i], cols[i], strlen(cols[i]));
    return internal_result(h, r, report, e);
}

cn_status cn_grammar_export(cn_conn h, uint32_t lang, cn_result *out, cn_error *e)
{
    if (lang != CN_LANG_OPENCYPHER && lang != CN_LANG_SPARQL)
        return fail(e, CN_ERR_UNSUPPORTED, 0, "stub: openCypher and SPARQL only");
    // As the engine: productions (none yet for openCypher), then the names of an empty graph, which are only the
    // reserved @id key.
    bool sparql = lang == CN_LANG_SPARQL;
    struct result *r = result_new(nullptr, Q_TABLE, 3, sparql ? 2 : 1);
    memcpy(r->col[0], "kind", 5);
    memcpy(r->col[1], "name", 5);
    memcpy(r->col[2], "text", 5);
    static const char *const rows[2][3] = {{"production", "Query", "Query ::= Prologue SelectQuery"},
                                           {"property", "@id", "`@id`"}};
    for (uint32_t i = sparql ? 0 : 1, row = 0; i < 2; i++, row++)
        for (uint32_t j = 0; j < 3; j++) table_cell(r, row, j, rows[i][j]);
    return internal_result(h, r, out, e);
}

cn_status cn_template_list(cn_conn h, cn_result *out, cn_error *e)
{
    struct conn *c = slot_get(h.v, CN_KIND_CONN);
    if (!c) return fail(e, CN_ERR_HANDLE_CLOSED, CN_PHASE_RUNTIME, "connection closed");
    struct result *r = result_new(nullptr, Q_TABLE, 3, c->db->n_templates);
    memcpy(r->col[0], "name", 5);
    memcpy(r->col[1], "language", 9);
    memcpy(r->col[2], "text", 5);
    for (uint32_t i = 0; i < c->db->n_templates; i++) {
        table_cell(r, i, 0, c->db->templates[i][0]);
        table_cell(r, i, 1, "opencypher");
        table_cell(r, i, 2, c->db->templates[i][1]);
    }
    return internal_result(h, r, out, e);
}

cn_status cn_result_column_count(cn_result h, uint32_t *n)
{
    GET(struct result, CN_KIND_RESULT, h);
    *n = obj->ncols;
    return CN_OK;
}

cn_status cn_result_column(cn_result h, uint32_t i, uint64_t *name_len, uint32_t *declared_type)
{
    GET(struct result, CN_KIND_RESULT, h);
    if (i >= obj->ncols) return CN_ERR_ARGUMENT;
    *name_len = strlen(obj->col[i]);
    *declared_type = obj->kind == Q_RANGE ? CN_TYPE_INT64 : CN_TYPE_ANY;
    return CN_OK;
}

cn_status cn_result_column_name(cn_result h, uint32_t i, uint64_t offset, char *buf, uint32_t cap, uint32_t *n)
{
    GET(struct result, CN_KIND_RESULT, h);
    if (i >= obj->ncols) return CN_ERR_ARGUMENT;
    uint64_t len = strlen(obj->col[i]);
    if (offset > len) return CN_ERR_ARGUMENT;
    *n = (uint32_t)(len - offset < cap ? len - offset : cap);
    memcpy(buf, obj->col[i] + offset, *n);
    return CN_OK;
}

/* Builds the next batch of r. Returns null at the end. */
static struct batch *result_batch(struct result *r)
{
    uint64_t rows = r->kind == Q_RANGE ? r->total : r->nrows;
    if (r->next_row >= rows) return nullptr;
    uint32_t n = (uint32_t)(rows - r->next_row < BATCH_ROWS ? rows - r->next_row : BATCH_ROWS);
    struct batch *b = stub_alloc(sizeof *b);
    b->r = r;
    b->ncols = r->ncols;
    b->nrows = n;
    b->cells = stub_alloc((size_t)n * r->ncols * sizeof *b->cells + 1);
    for (uint32_t row = 0; row < n; row++) {
        for (uint32_t col = 0; col < r->ncols; col++) {
            struct vlist *cell = &b->cells[row * r->ncols + col];
            if (r->kind == Q_RANGE) {
                cn_value v = {.type = CN_TYPE_INT64};
                v.u.i64 = (int64_t)(r->next_row + row + 1);
                (void)vlist_push(cell, CN_VE_SCALAR, &v);
            } else {
                vlist_copy(cell, &r->cells[(r->next_row + row) * r->ncols + col]);
            }
        }
    }
    r->next_row += n;
    return b;
}

cn_status cn_result_next(cn_result h, cn_batch *out, cn_error *e)
{
    out->v = 0;
    struct result *r = slot_get(h.v, CN_KIND_RESULT);
    if (!r) return fail(e, CN_ERR_HANDLE_CLOSED, CN_PHASE_RUNTIME, "result closed");
    if (atomic_load_explicit(&r->outstanding, memory_order_acquire) >= r->credit)
        return fail(e, CN_ERR_RESULT_CREDIT, CN_PHASE_RUNTIME, "release earlier batches");
    struct batch *b = result_batch(r);
    if (!b) {
        r->eof = true;
        r->sum.rows = r->next_row;
        return CN_EOF;
    }
    atomic_fetch_add_explicit(&r->outstanding, 1, memory_order_acq_rel);
    out->v = slot_new(CN_KIND_BATCH, b);
    return CN_OK;
}

cn_status cn_result_summary(cn_result h, cn_summary *out)
{
    GET(struct result, CN_KIND_RESULT, h);
    if (!obj->eof) return CN_ERR_MISUSE;
    uint32_t size = out->struct_size;
    memset(out, 0, size < sizeof *out ? size : sizeof *out);
    out->struct_size = size;
    out->rows = obj->sum.rows;
    return CN_OK;
}

cn_status cn_result_close(cn_result h)
{
    struct result *r = slot_get(h.v, CN_KIND_RESULT);
    if (r && r->st) r->st->result_open = false;
    return slot_close(h.v, CN_KIND_RESULT);
}

/* Batches */
cn_status cn_batch_rows(cn_batch h, uint32_t *n)
{
    GET(struct batch, CN_KIND_BATCH, h);
    *n = obj->nrows;
    return CN_OK;
}

static struct vlist *batch_cell(struct batch *b, uint32_t col, uint32_t row)
{
    return col < b->ncols && row < b->nrows ? &b->cells[row * b->ncols + col] : nullptr;
}

cn_status cn_batch_value(cn_batch h, uint32_t col, uint32_t row, cn_value *out)
{
    GET(struct batch, CN_KIND_BATCH, h);
    struct vlist *cell = batch_cell(obj, col, row);
    if (!cell) return CN_ERR_ARGUMENT;
    cell_value(cell, out);
    return CN_OK;
}

static cn_status column_fixed(struct batch *b, uint32_t col, uint32_t type, const uint8_t **valid)
{
    if (col >= b->ncols) return CN_ERR_ARGUMENT;
    for (uint32_t row = 0; row < b->nrows; row++) {
        cn_value v;
        cell_value(batch_cell(b, col, row), &v);
        if (v.type != type && v.type != CN_TYPE_NULL) return CN_ERR_TYPE;
        b->valid[row] = v.type == type;
        b->i64[row] = type == CN_TYPE_INT64 ? v.u.i64 : 0;
        if (type == CN_TYPE_FLOAT64) memcpy(&b->i64[row], &v.u.f64, 8);
        if (type == CN_TYPE_BOOL) ((uint8_t *)b->i64)[row] = v.u.boolean;
    }
    *valid = b->valid;
    return CN_OK;
}

cn_status cn_batch_column_int64(cn_batch h, uint32_t col, const int64_t **data, const uint8_t **valid)
{
    GET(struct batch, CN_KIND_BATCH, h);
    *data = obj->i64;
    return column_fixed(obj, col, CN_TYPE_INT64, valid);
}

cn_status cn_batch_column_double(cn_batch h, uint32_t col, const double **data, const uint8_t **valid)
{
    GET(struct batch, CN_KIND_BATCH, h);
    *data = (const double *)obj->i64;
    return column_fixed(obj, col, CN_TYPE_FLOAT64, valid);
}

cn_status cn_batch_column_bool(cn_batch h, uint32_t col, const uint8_t **data, const uint8_t **valid)
{
    GET(struct batch, CN_KIND_BATCH, h);
    *data = (const uint8_t *)obj->i64;
    return column_fixed(obj, col, CN_TYPE_BOOL, valid);
}

cn_status cn_batch_release(cn_batch h)
{
    struct batch *b = slot_get(h.v, CN_KIND_BATCH);
    if (!b) return CN_OK;
    slot_close(h.v, CN_KIND_BATCH);
    atomic_fetch_sub_explicit(&b->r->outstanding, 1, memory_order_acq_rel);
    for (uint32_t i = 0; i < b->ncols * b->nrows; i++) vlist_free(&b->cells[i]);
    return CN_OK;
}

/* Large values */
static cn_status lob_new(const cn_value *v, cn_lob *out)
{
    if (v->type != CN_TYPE_STRING && v->type != CN_TYPE_BYTES) return CN_ERR_TYPE;
    struct lob *l = stub_alloc(sizeof *l);
    l->len = v->u.bytes.len;
    l->bytes = stub_alloc((size_t)l->len);
    if (l->len) memcpy(l->bytes, v->u.bytes.ptr, (size_t)l->len);
    // A value of any size without its memory: what begins with these bytes says it is 3 GiB.
    l->size = l->len >= 5 && memcmp(l->bytes, "3 GiB", 5) == 0 ? 3ull << 30 : l->len;
    out->v = slot_new(CN_KIND_LOB, l);
    return CN_OK;
}

cn_status cn_lob_open(cn_batch h, uint32_t col, uint32_t row, cn_lob *out, cn_error *e)
{
    out->v = 0;
    struct batch *b = slot_get(h.v, CN_KIND_BATCH);
    if (!b) return fail(e, CN_ERR_HANDLE_CLOSED, CN_PHASE_RUNTIME, "batch released");
    struct vlist *cell = batch_cell(b, col, row);
    if (!cell || cell->it[0].ev != CN_VE_SCALAR) return fail(e, CN_ERR_ARGUMENT, CN_PHASE_RUNTIME, "not a scalar");
    return lob_new(&cell->it[0].v, out);
}

cn_status cn_lob_size(cn_lob h, uint64_t *bytes)
{
    GET(struct lob, CN_KIND_LOB, h);
    *bytes = obj->size;
    return CN_OK;
}

cn_status cn_lob_read(cn_lob h, uint64_t offset, void *buf, uint32_t cap, uint32_t *n, cn_error *e)
{
    *n = 0;
    struct lob *l = slot_get(h.v, CN_KIND_LOB);
    if (!l) return fail(e, CN_ERR_HANDLE_CLOSED, CN_PHASE_RUNTIME, "lob closed");
    if (offset > l->len) return fail(e, CN_ERR_ARGUMENT, CN_PHASE_RUNTIME, "offset past the end");
    *n = (uint32_t)(l->len - offset < cap ? l->len - offset : cap);
    if (*n) memcpy(buf, l->bytes + offset, *n);
    return CN_OK;
}

cn_status cn_lob_close(cn_lob h)
{
    return slot_close(h.v, CN_KIND_LOB);
}

/* Value readers */
static cn_status reader_new(const struct batch *b, const struct vlist *l, cn_value_reader *out)
{
    struct reader *r = stub_alloc(sizeof *r);
    r->conn = b->r->st ? b->r->st->conn : nullptr;
    vlist_copy(&r->l, l);
    r->current = -1;
    out->v = slot_new(CN_KIND_VALUE_READER, r);
    return CN_OK;
}

cn_status cn_value_reader_open(cn_batch h, uint32_t col, uint32_t row, cn_value_reader *out, cn_error *e)
{
    out->v = 0;
    struct batch *b = slot_get(h.v, CN_KIND_BATCH);
    if (!b) return fail(e, CN_ERR_HANDLE_CLOSED, CN_PHASE_RUNTIME, "batch released");
    struct vlist *cell = batch_cell(b, col, row);
    if (!cell) return fail(e, CN_ERR_ARGUMENT, CN_PHASE_RUNTIME, "no such cell");
    return reader_new(b, cell, out);
}

static void reader_hold(cn_value_reader h, struct reader *r, struct item *it)
{
    const cn_value *v = &it->v;
    if (!r->conn || v->type != CN_TYPE_STRING) return;
    if (!contains((const char *)v->u.bytes.ptr, v->u.bytes.len, "stub:held_value")) return;
    call_begin(r->conn);
    (void)conn_wait(r->conn, true, nullptr);
    call_end(r->conn);
    if (!slot_get(h.v, CN_KIND_VALUE_READER) || atomic_load_explicit(&r->conn->db->closed, memory_order_acquire))
        memset(it->mem + (v->u.bytes.ptr - it->mem), '?', (size_t)v->u.bytes.len);
}

cn_status cn_value_reader_next(cn_value_reader h, cn_value_event *ev, cn_value *scalar, cn_error *e)
{
    memset(scalar, 0, sizeof *scalar);
    *ev = 0;
    struct reader *r = slot_get(h.v, CN_KIND_VALUE_READER);
    if (!r) return fail(e, CN_ERR_HANDLE_CLOSED, CN_PHASE_RUNTIME, "reader closed");
    r->current = -1;
    if (r->pos >= r->l.n) {
        if (r->done) return CN_EOF;
        r->done = true;
        *ev = CN_VE_END;
        return CN_OK;
    }
    struct item *it = &r->l.it[r->pos];
    *ev = it->ev;
    if (it->mem) {
        reader_hold(h, r, it);
        *scalar = it->v;
        if (is_large(scalar)) {
            scalar->flags = CN_VALUE_LARGE;
            scalar->u.bytes.ptr = nullptr;
            r->current = (int32_t)r->pos;
            if (it->ev == CN_VE_SCALAR) *ev = CN_VE_LARGE_SCALAR;
        }
    }
    r->pos++;
    return CN_OK;
}

cn_status cn_value_reader_skip(cn_value_reader h)
{
    GET(struct reader, CN_KIND_VALUE_READER, h);
    uint32_t depth = 1;
    while (obj->pos < obj->l.n && depth) {
        uint32_t ev = obj->l.it[obj->pos++].ev;
        if (ev == CN_VE_LIST_BEGIN || ev == CN_VE_MAP_BEGIN || ev == CN_VE_TRIPLE_BEGIN) depth++;
        if (ev == CN_VE_LIST_END || ev == CN_VE_MAP_END || ev == CN_VE_TRIPLE_END) depth--;
    }
    return CN_OK;
}

cn_status cn_value_reader_lob(cn_value_reader h, cn_lob *out)
{
    out->v = 0;
    GET(struct reader, CN_KIND_VALUE_READER, h);
    if (obj->current < 0) return CN_ERR_MISUSE;
    return lob_new(&obj->l.it[obj->current].v, out);
}

cn_status cn_value_reader_close(cn_value_reader h)
{
    return slot_close(h.v, CN_KIND_VALUE_READER);
}

/* Elements: every node has the label "Person" and one property, id. */
cn_status cn_element_open(cn_batch h, const cn_value *element, uint32_t part, const char *key, uint64_t key_len,
                          cn_value_reader *out, cn_error *e)
{
    out->v = 0;
    const struct batch *b = slot_get(h.v, CN_KIND_BATCH);
    if (!b) return fail(e, CN_ERR_HANDLE_CLOSED, CN_PHASE_RUNTIME, "batch released");
    if (element->type != CN_TYPE_NODE && element->type != CN_TYPE_RELATIONSHIP)
        return fail(e, CN_ERR_ARGUMENT, CN_PHASE_RUNTIME, "not an element");
    struct vlist l = {0};
    cn_value id = {.type = CN_TYPE_INT64};
    id.u.i64 = (int64_t)element->u.node.id;
    cn_value label =
        str_value(element->type == CN_TYPE_NODE ? "Person" : "KNOWS", element->type == CN_TYPE_NODE ? 6 : 5);
    cn_value key_id = str_value("id", 2);
    cn_value null = {.type = CN_TYPE_NULL};
    if (part == CN_PART_LABELS) {
        (void)vlist_push(&l, CN_VE_LIST_BEGIN, nullptr);
        (void)vlist_push(&l, CN_VE_SCALAR, &label);
        (void)vlist_push(&l, CN_VE_LIST_END, nullptr);
    } else if (part == CN_PART_PROPERTIES) {
        (void)vlist_push(&l, CN_VE_MAP_BEGIN, nullptr);
        (void)vlist_push(&l, CN_VE_MAP_KEY, &key_id);
        (void)vlist_push(&l, CN_VE_SCALAR, &id);
        (void)vlist_push(&l, CN_VE_MAP_END, nullptr);
    } else if (part == CN_PART_PROPERTY) {
        (void)vlist_push(&l, CN_VE_SCALAR, key_len == 2 && !memcmp(key, "id", 2) ? &id : &null);
    } else {
        return fail(e, CN_ERR_ARGUMENT, CN_PHASE_RUNTIME, "bad part");
    }
    cn_status s = reader_new(b, &l, out);
    vlist_free(&l);
    return s;
}

/* Transactions */
cn_status cn_begin(cn_conn h, uint32_t flags, cn_error *e)
{
    struct conn *c = slot_get(h.v, CN_KIND_CONN);
    if (!c) return fail(e, CN_ERR_HANDLE_CLOSED, CN_PHASE_RUNTIME, "connection closed");
    if (c->in_txn) return fail(e, CN_ERR_MISUSE, CN_PHASE_RUNTIME, "a transaction is open");
    if (flags & ~(CN_TXN_READ_ONLY | CN_TXN_SERIALIZABLE)) return fail(e, CN_ERR_ARGUMENT, 0, "bad flags");
    c->in_txn = true;
    c->wrote = c->commit_unknown = c->slow_commit = false;
    for (uint32_t i = 0; i < 32; i++) c->token[i] = (uint8_t)(i + (uint32_t)g_csn);
    return CN_OK;
}

cn_status cn_commit(cn_conn h, cn_commit_info *info, cn_error *e)
{
    struct conn *c = slot_get(h.v, CN_KIND_CONN);
    if (!c) return fail(e, CN_ERR_HANDLE_CLOSED, CN_PHASE_COMMIT, "connection closed");
    if (!c->in_txn) return fail(e, CN_ERR_MISUSE, CN_PHASE_COMMIT, "no transaction is open");
    call_begin(c);
    if (c->slow_commit) (void)conn_wait(c, false, e);
    call_end(c);
    c->in_txn = false;
    if (c->commit_unknown) {
        fail(e, CN_COMMIT_UNKNOWN, CN_PHASE_COMMIT, "commit outcome unknown");
        memcpy(g_unknown_token, c->token, 32);
        if (e) {
            struct stub_err s = err_of(e);
            s.has_token = 1;
            memcpy(s.token, c->token, 32);
            memcpy(e, &s, sizeof s);
        }
        return CN_COMMIT_UNKNOWN;
    }
    // As the engine: a transaction that wrote nothing commits with csn 0.
    lock();
    uint64_t csn = c->wrote ? ++g_csn : 0;
    if (c->wrote) {
        memcpy(g_committed_token, c->token, 32);
        g_committed_csn = csn;
    }
    unlock();
    if (info) {
        uint32_t size = info->struct_size;
        memset(info, 0, size < sizeof *info ? size : sizeof *info);
        info->struct_size = size;
        info->csn = csn;
        memcpy(info->token, c->token, 32);
    }
    return CN_OK;
}

cn_status cn_rollback(cn_conn h)
{
    GET(struct conn, CN_KIND_CONN, h);
    obj->in_txn = false;
    return CN_OK;
}

cn_status cn_txn_token(cn_conn h, uint8_t token[32])
{
    GET(struct conn, CN_KIND_CONN, h);
    // As the engine: a transaction has a token from its first write onwards.
    if (!obj->in_txn || !obj->wrote) return CN_ERR_MISUSE;
    memcpy(token, obj->token, 32);
    return CN_OK;
}

/* Arrow: int64 and string columns only. With REFERENCE, a string column is the struct {value, handle, length}, and all
 * its values are inline. */
struct arrow_stream {
    struct result *r;
    uint32_t ncols;
    uint32_t types[MAX_PARAMS];
    uint32_t large_values;
    cn_arrow_allocator alloc;
    char error[128];
};

struct arrow_array {
    struct ArrowArray *children[MAX_PARAMS];
    struct ArrowArray child[MAX_PARAMS];
    const void *buffers[MAX_PARAMS + 1][3];
    void *mem[MAX_PARAMS][2];
    struct ArrowArray *ref_children[MAX_PARAMS][3];
    struct ArrowArray ref[MAX_PARAMS][3];
    const void *ref_buffers[MAX_PARAMS][3][2];
    void *ref_mem[MAX_PARAMS][2]; /* handle validity and data, lengths */
    cn_arrow_allocator alloc;
    uint64_t host_bytes[MAX_PARAMS];
};

static void schema_release(struct ArrowSchema *s)
{
    for (int64_t i = 0; i < s->n_children; i++) s->children[i]->release(s->children[i]);
    free(s->private_data);
    s->release = nullptr;
}

static int stream_schema(struct ArrowArrayStream *st, struct ArrowSchema *out)
{
    struct arrow_stream *a = st->private_data;
    struct block {
        struct ArrowSchema *ptrs[MAX_PARAMS];
        struct ArrowSchema child[MAX_PARAMS];
        struct ArrowSchema *ref_ptrs[MAX_PARAMS][3];
        struct ArrowSchema ref[MAX_PARAMS][3];
    } *blk = stub_alloc(sizeof *blk);
    static const char *const ref_formats[3] = {"U", "L", "l"}, *const ref_names[3] = {"value", "handle", "length"};
    for (uint32_t i = 0; i < a->ncols; i++) {
        const bool ref = a->types[i] == CN_TYPE_STRING && a->large_values == CN_ARROW_REFERENCE;
        blk->ptrs[i] = &blk->child[i];
        blk->child[i] = (struct ArrowSchema){.format = a->types[i] == CN_TYPE_INT64 ? "l"
                                                       : ref                        ? "+s"
                                                                                    : "U",
                                             .name = a->r->col[i],
                                             .flags = ARROW_FLAG_NULLABLE,
                                             .n_children = ref ? 3 : 0,
                                             .children = ref ? blk->ref_ptrs[i] : nullptr,
                                             .release = schema_release};
        for (uint32_t k = 0; ref && k < 3; k++) {
            blk->ref_ptrs[i][k] = &blk->ref[i][k];
            blk->ref[i][k] = (struct ArrowSchema){.format = ref_formats[k],
                                                  .name = ref_names[k],
                                                  .flags = ARROW_FLAG_NULLABLE,
                                                  .release = schema_release};
        }
    }
    *out = (struct ArrowSchema){.format = "+s",
                                .name = "",
                                .n_children = a->ncols,
                                .children = blk->ptrs,
                                .release = schema_release,
                                .private_data = blk};
    return 0;
}

static void array_release(struct ArrowArray *arr)
{
    struct arrow_array *p = arr->private_data;
    for (int64_t i = 0; i < arr->n_children; i++) {
        free(p->mem[i][0]);
        if (p->host_bytes[i])
            p->alloc.free(p->alloc.ctx, p->mem[i][1], p->host_bytes[i]);
        else
            free(p->mem[i][1]);
        free(p->ref_mem[i][0]);
        free(p->ref_mem[i][1]);
    }
    free(p);
    arr->release = nullptr;
    atomic_fetch_sub_explicit(&g_arrow_live, 1, memory_order_relaxed);
}

/* Importers move the children out and release them on their own. Their memory belongs to the parent. */
static void child_release(struct ArrowArray *arr)
{
    arr->release = nullptr;
}

static int stream_next(struct ArrowArrayStream *st, struct ArrowArray *out)
{
    struct arrow_stream *a = st->private_data;
    memset(out, 0, sizeof *out);
    struct batch *b = result_batch(a->r);
    if (!b) return 0;
    struct arrow_array *p = stub_alloc(sizeof *p);
    p->alloc = a->alloc;
    for (uint32_t c = 0; c < a->ncols; c++) {
        bool str = a->types[c] == CN_TYPE_STRING;
        int64_t *data = stub_alloc((size_t)(b->nrows + 1) * 8);
        uint64_t total = 0;
        for (uint32_t row = 0; row < b->nrows; row++) {
            const cn_value *v = &b->cells[row * b->ncols + c].it[0].v;
            if (str)
                data[row + 1] = (int64_t)(total += v->u.bytes.len);
            else
                data[row] = v->u.i64;
        }
        uint8_t *chars = nullptr;
        if (str) {
            bool host = a->large_values == CN_ARROW_HOST;
            chars = host ? a->alloc.alloc(a->alloc.ctx, total + 1) : stub_alloc((size_t)total + 1);
            if (!chars) {
                snprintf(a->error, sizeof a->error, "host allocator failed at column %u", c);
                return 12; /* ENOMEM */
            }
            p->host_bytes[c] = host ? total + 1 : 0;
            for (uint32_t row = 0; row < b->nrows; row++) {
                const cn_value *v = &b->cells[row * b->ncols + c].it[0].v;
                if (v->u.bytes.len) memcpy(chars + data[row], v->u.bytes.ptr, (size_t)v->u.bytes.len);
            }
        }
        p->mem[c][0] = data;
        p->mem[c][1] = chars;
        p->buffers[c][0] = nullptr;
        p->buffers[c][1] = data;
        p->buffers[c][2] = chars;
        p->children[c] = &p->child[c];
        p->child[c] = (struct ArrowArray){
            .length = b->nrows, .n_buffers = str ? 3 : 2, .buffers = p->buffers[c], .release = child_release};
        if (str && a->large_values == CN_ARROW_REFERENCE) {
            // Every value fits, so the handle column is all null and the length column holds the byte lengths.
            uint8_t *none = stub_alloc((size_t)b->nrows / 8 + 1 + (size_t)b->nrows * 8);
            int64_t *lengths = stub_alloc((size_t)b->nrows * 8 + 8);
            for (uint32_t row = 0; row < b->nrows; row++) lengths[row] = data[row + 1] - data[row];
            p->ref_mem[c][0] = none;
            p->ref_mem[c][1] = lengths;
            p->ref[c][0] = p->child[c];
            p->ref_buffers[c][1][0] = none;
            p->ref_buffers[c][1][1] = none + b->nrows / 8 + 1;
            p->ref_buffers[c][2][0] = nullptr;
            p->ref_buffers[c][2][1] = lengths;
            p->ref[c][1] = (struct ArrowArray){.length = b->nrows,
                                               .null_count = b->nrows,
                                               .n_buffers = 2,
                                               .buffers = p->ref_buffers[c][1],
                                               .release = child_release};
            p->ref[c][2] = (struct ArrowArray){
                .length = b->nrows, .n_buffers = 2, .buffers = p->ref_buffers[c][2], .release = child_release};
            for (uint32_t k = 0; k < 3; k++) p->ref_children[c][k] = &p->ref[c][k];
            p->child[c] = (struct ArrowArray){.length = b->nrows,
                                              .n_buffers = 1,
                                              .n_children = 3,
                                              .buffers = p->buffers[MAX_PARAMS],
                                              .children = p->ref_children[c],
                                              .release = child_release};
        }
    }
    p->buffers[MAX_PARAMS][0] = nullptr;
    *out = (struct ArrowArray){.length = b->nrows,
                               .n_buffers = 1,
                               .n_children = a->ncols,
                               .buffers = p->buffers[MAX_PARAMS],
                               .children = p->children,
                               .release = array_release,
                               .private_data = p};
    for (uint32_t i = 0; i < b->ncols * b->nrows; i++) vlist_free(&b->cells[i]);
    atomic_fetch_add_explicit(&g_arrow_live, 1, memory_order_relaxed);
    return 0;
}

static const char *stream_error(struct ArrowArrayStream *st)
{
    return ((struct arrow_stream *)st->private_data)->error;
}

static void stream_release(struct ArrowArrayStream *st)
{
    free(st->private_data);
    st->release = nullptr;
    atomic_fetch_sub_explicit(&g_arrow_live, 1, memory_order_relaxed);
}

cn_status cn_result_arrow_stream(cn_result h, const cn_arrow_options *o, struct ArrowArrayStream *out, cn_error *e)
{
    struct result *r = slot_get(h.v, CN_KIND_RESULT);
    if (!r) return fail(e, CN_ERR_HANDLE_CLOSED, CN_PHASE_RUNTIME, "result closed");
    if (o && o->large_values == CN_ARROW_HOST && !o->allocator)
        return fail(e, CN_ERR_ARGUMENT, CN_PHASE_RUNTIME, "HOST needs an allocator");
    struct arrow_stream *a = stub_alloc(sizeof *a);
    a->r = r;
    a->ncols = r->ncols;
    a->large_values = o ? o->large_values : CN_ARROW_ERROR;
    if (o && o->allocator) a->alloc = *o->allocator;
    for (uint32_t c = 0; c < r->ncols; c++) {
        cn_value v = {.type = CN_TYPE_INT64};
        if (r->kind != Q_RANGE && r->nrows) cell_value(&r->cells[c], &v);
        if (v.type != CN_TYPE_INT64 && (v.type != CN_TYPE_STRING || v.flags)) {
            free(a);
            return fail(e, CN_ERR_ARROW_SCHEMA, CN_PHASE_RUNTIME, "stub: int64 and string columns only");
        }
        a->types[c] = v.type;
    }
    *out = (struct ArrowArrayStream){stream_schema, stream_next, stream_error, stream_release, a};
    atomic_fetch_add_explicit(&g_arrow_live, 1, memory_order_relaxed);
    return CN_OK;
}

cn_status cn_bind_arrow_source(cn_stmt h, const char *name, uint64_t name_len, struct ArrowArrayStream *in)
{
    GET_PARAM(h, name, name_len);
    (void)p;
    (void)in;
    return CN_ERR_UNSUPPORTED;
}
