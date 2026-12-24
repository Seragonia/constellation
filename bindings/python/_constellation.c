/* The extension of the Python binding: handles, the GIL, errors and the fast scalar paths. The constellation package
 * subclasses these types for its idioms and decodes the value records of other types (bindings/common/cn_record.h).
 * Built against the limited API of 3.11 (abi3; the build defines Py_LIMITED_API). Every call that can block, do I/O or
 * take a long time goes through UNLOCKED, which releases the GIL. The objects behind its inputs are immutable (str,
 * bytes) and held by the caller. */
#define PY_SSIZE_T_CLEAN
/* A debug build of the extension still uses the release interpreter (python3.lib), while _DEBUG would require
 * python3_d. */
#ifdef _DEBUG
#undef _DEBUG
#include <Python.h>
#define _DEBUG
#else
#include <Python.h>
#endif

#include "cn_arrow_abi.h"
#include "cn_handle.h"
#include "cn_record.h"
#include "constellation.h"
#include "constellation_arrow.h"

#include <stdlib.h>
#include <string.h>

/* The engine ABI this extension is built for (major << 16 | minor). */
#define BINDING_ABI 0x00000001u

#define UNLOCKED(statement)                                                                                            \
    do {                                                                                                               \
        PyThreadState *unlocked_state = PyEval_SaveThread();                                                           \
        statement;                                                                                                     \
        PyEval_RestoreThread(unlocked_state);                                                                          \
    } while (0)

/* Set once by the package and kept for the life of the process, so no destructor runs after shutdown. */
static PyObject *g_error, *g_classes[CN_KINDS];
static uint32_t g_forks; /* the forks between the process that imported the package and this one */

typedef struct {
    PyObject_HEAD uint64_t h;
    PyObject *parent;
    PyObject *keep; /* host streams by parameter: the ones bound to a statement, or the ones a result runs on */
    uint64_t late;  /* a handle closed while lent, closed by the last borrower */
    uint32_t kind, lent;
    uint32_t forks; /* g_forks when it was made: in a child, an object of its parent has a smaller one */
} Obj;

/* Errors */
static PyObject *error_new(cn_status s, const cn_error *e)
{
    char name[65] = "", buf[256];
    uint32_t n = 0;
    PyObject *suggestions = PyList_New(0), *token = Py_None, *kw = PyDict_New();
    Py_INCREF(token);
    const char *message = "", *lang = "";
    uint32_t detail = 0, phase = 0, kind = 0, retryable = 0;
    unsigned long long position = UINT64_MAX;
    if (e && cn_error_code(e) == s) {
        message = cn_error_message(e);
        lang = cn_error_language_code(e);
        detail = cn_error_detail(e);
        phase = cn_error_phase(e);
        kind = cn_error_kind(e);
        retryable = cn_error_retryable(e);
        position = cn_error_position(e);
        if (cn_error_name(e, name, sizeof name - 1, &n) == CN_OK) name[n] = 0;
        for (uint32_t i = 0; suggestions && cn_error_suggestion(e, i, buf, sizeof buf, &n) == CN_OK; i++) {
            PyObject *one = PyUnicode_DecodeUTF8(buf, (Py_ssize_t)n, "replace");
            if (one) PyList_Append(suggestions, one);
            Py_XDECREF(one);
        }
        uint8_t raw[32];
        if (cn_error_token(e, raw) == CN_OK) {
            Py_DECREF(token);
            token = PyBytes_FromStringAndSize((const char *)raw, 32);
        }
    }
    PyObject *exc = nullptr;
    if (suggestions && token && kw && !PyErr_Occurred()) {
        PyObject *args = Py_BuildValue("(s)", message);
        PyObject *values[] = {PyLong_FromUnsignedLong((unsigned long)s),
                              PyLong_FromUnsignedLong(detail),
                              PyLong_FromUnsignedLong(phase),
                              position == UINT64_MAX ? (Py_INCREF(Py_None), Py_None)
                                                     : PyLong_FromUnsignedLongLong(position),
                              PyBool_FromLong((long)retryable),
                              PyUnicode_FromString(lang),
                              PyLong_FromUnsignedLong(kind),
                              PyUnicode_DecodeUTF8(name, (Py_ssize_t)strlen(name), "replace"),
                              PyList_AsTuple(suggestions),
                              token};
        static const char *const keys[] = {"code",          "detail", "phase", "position",    "retryable",
                                           "language_code", "kind",   "name",  "suggestions", "token"};
        Py_INCREF(token);
        bool ok = args != nullptr;
        for (int i = 0; i < 10; i++) {
            ok = ok && values[i] && PyDict_SetItemString(kw, keys[i], values[i]) == 0;
            Py_XDECREF(values[i]);
        }
        if (ok) exc = PyObject_Call(g_error, args, kw);
        Py_XDECREF(args);
    }
    Py_XDECREF(suggestions);
    Py_XDECREF(token);
    Py_XDECREF(kw);
    return exc;
}

/* Raises the error for status s and returns null. An exception left pending by a host callback or the interrupt poll
 * wins: a KeyboardInterrupt is raised as is, and a host stream's exception becomes the cause of the engine error. */
static PyObject *fail(cn_status s, const cn_error *e)
{
    if (PyErr_Occurred()) {
        if (!PyErr_ExceptionMatches(PyExc_Exception)) return nullptr;
        PyObject *type, *value, *tb;
        PyErr_Fetch(&type, &value, &tb);
        PyErr_NormalizeException(&type, &value, &tb);
        PyObject *exc = error_new(s, e);
        if (exc) {
            PyException_SetCause(exc, value);
            value = nullptr;
            PyErr_SetObject((PyObject *)Py_TYPE(exc), exc);
            Py_DECREF(exc);
        }
        Py_XDECREF(type);
        Py_XDECREF(value);
        Py_XDECREF(tb);
        return nullptr;
    }
    PyObject *exc = error_new(s, e);
    if (exc) {
        PyErr_SetObject((PyObject *)Py_TYPE(exc), exc);
        Py_DECREF(exc);
    }
    return nullptr;
}

static bool inherited(const Obj *o)
{
    return o->forks != g_forks;
}

static bool live(const Obj *o)
{
    if (!g_error) return PyErr_SetString(PyExc_RuntimeError, "import the constellation package"), false;
    if (o && inherited(o)) return fail(CN_ERR_FORKED, nullptr), false;
    return true;
}

#define ENTER(self)                                                                                                    \
    Obj *o = (Obj *)(self);                                                                                            \
    if (!live(o)) return nullptr

/* Wraps a new handle in the package's class for its kind. Closes the handle if that fails or an interrupt is
 * pending. */
static PyObject *wrap(uint32_t kind, uint64_t h, PyObject *parent)
{
    if (PyErr_Occurred()) {
        UNLOCKED((void)cn_handle_close(kind, h));
        return nullptr;
    }
    PyObject *obj = PyObject_CallNoArgs(g_classes[kind]);
    if (!obj) {
        UNLOCKED((void)cn_handle_close(kind, h));
        return nullptr;
    }
    Obj *o = (Obj *)obj;
    o->h = h;
    o->kind = kind;
    o->forks = g_forks;
    o->parent = parent;
    Py_XINCREF(parent);
    return obj;
}

/* Type plumbing */
static int obj_traverse(PyObject *self, visitproc visit, void *arg)
{
    Obj *o = (Obj *)self;
    Py_VISIT(o->parent);
    Py_VISIT(o->keep);
    Py_VISIT(Py_TYPE(self));
    return 0;
}

static int obj_clear(PyObject *self)
{
    Obj *o = (Obj *)self;
    Py_CLEAR(o->keep);
    Py_CLEAR(o->parent);
    return 0;
}

static void obj_release(Obj *o)
{
    uint64_t h = o->h;
    o->h = 0;
    if (h && o->lent)
        o->late = h;
    else if (h && !inherited(o))
        UNLOCKED((void)cn_handle_close(o->kind, h));
}

/* The engine lends a value until its batch or reader closes, alone or with the database, and another thread may close
 * either before the value is copied: between borrow and give_back such a close waits. */
static Obj *obj_root(Obj *o)
{
    while (o->parent) o = (Obj *)o->parent;
    return o;
}

static bool borrow(Obj *o)
{
    Obj *root = obj_root(o);
    if (!o->h || !root->h) return fail(CN_ERR_HANDLE_CLOSED, nullptr), false;
    o->lent++;
    root->lent++;
    return true;
}

static void give_back_one(Obj *o)
{
    uint64_t h = o->late;
    if (--o->lent || !h) return;
    o->late = 0;
    UNLOCKED((void)cn_handle_close(o->kind, h));
}

static void give_back(Obj *o)
{
    give_back_one(o);
    give_back_one(obj_root(o));
}

static void obj_dealloc(PyObject *self)
{
    PyTypeObject *tp = Py_TYPE(self);
    PyObject_GC_UnTrack(self);
    obj_release((Obj *)self);
    obj_clear(self);
    freefunc free_slot = (freefunc)PyType_GetSlot(tp, Py_tp_free);
    free_slot(self);
    Py_DECREF(tp);
}

/* close(): idempotent, safe to call from any thread and in any order. */
static PyObject *obj_close(PyObject *self, PyObject *unused)
{
    (void)unused;
    Obj *o = (Obj *)self;
    if (!inherited(o)) obj_release(o);
    o->h = 0;
    Py_RETURN_NONE;
}

static PyObject *obj_closed(PyObject *self, void *unused)
{
    (void)unused;
    return PyBool_FromLong(((Obj *)self)->h == 0);
}

static PyObject *obj_parent(PyObject *self, void *unused)
{
    (void)unused;
    PyObject *p = ((Obj *)self)->parent;
    return Py_NewRef(p ? p : Py_None);
}

static PyGetSetDef obj_getset[] = {
    {"closed", obj_closed, nullptr, nullptr, nullptr},
    {"parent", obj_parent, nullptr, nullptr, nullptr},
    {nullptr, nullptr, nullptr, nullptr, nullptr},
};

/* "O&" converters of unsigned arguments: "I" and "K" would wrap a value that does not fit. */
static int u64_in(PyObject *x, void *out)
{
    PyObject *i = PyNumber_Index(x);
    if (!i) return 0;
    unsigned long long v = PyLong_AsUnsignedLongLong(i);
    Py_DECREF(i);
    if (PyErr_Occurred()) return 0;
    *(uint64_t *)out = v;
    return 1;
}

static int u32_in(PyObject *x, void *out)
{
    uint64_t v;
    if (!u64_in(x, &v)) return 0;
    if (v > UINT32_MAX) return PyErr_SetString(PyExc_OverflowError, "value above 4294967295"), 0;
    *(uint32_t *)out = (uint32_t)v;
    return 1;
}

/* Values out: the fast scalars are returned as Python objects, anything else as a 1-tuple holding its record. */
static PyObject *value_out(const cn_value *v)
{
    if (!v->flags) {
        switch (v->type) {
        case CN_TYPE_NULL: Py_RETURN_NONE;
        case CN_TYPE_BOOL: return PyBool_FromLong(v->u.boolean);
        case CN_TYPE_INT64: return PyLong_FromLongLong(v->u.i64);
        case CN_TYPE_FLOAT64: return PyFloat_FromDouble(v->u.f64);
        case CN_TYPE_STRING:
            if (v->u.bytes.len <= PY_SSIZE_T_MAX)
                return PyUnicode_DecodeUTF8((const char *)v->u.bytes.ptr, (Py_ssize_t)v->u.bytes.len, "strict");
            break;
        case CN_TYPE_BYTES:
            if (v->u.bytes.len <= PY_SSIZE_T_MAX)
                return PyBytes_FromStringAndSize((const char *)v->u.bytes.ptr, (Py_ssize_t)v->u.bytes.len);
            break;
        default: break;
        }
    }
    struct cn_rec_out out = {nullptr, 0};
    if (!cn_record_put(v, &out) || out.n > PY_SSIZE_T_MAX) return fail(CN_ERR_TYPE_UNREPRESENTABLE, nullptr);
    PyObject *rec = PyBytes_FromStringAndSize(nullptr, (Py_ssize_t)out.n);
    if (!rec) return nullptr;
    out = (struct cn_rec_out){(uint8_t *)PyBytes_AsString(rec), 0};
    (void)cn_record_put(v, &out);
    PyObject *t = PyTuple_Pack(1, rec);
    Py_DECREF(rec);
    return t;
}

/* Values in: the fast scalars, or bytes holding a record. False with no exception: not a fast type. */
static bool value_in(PyObject *x, cn_value *v, bool *bad)
{
    memset(v, 0, sizeof *v);
    *bad = false;
    if (x == Py_None) return v->type = CN_TYPE_NULL, true;
    if (PyBool_Check(x)) return v->type = CN_TYPE_BOOL, v->u.boolean = x == Py_True, true;
    if (PyLong_CheckExact(x) || (PyLong_Check(x) && !PyBool_Check(x))) {
        int overflow = 0;
        long long i = PyLong_AsLongLongAndOverflow(x, &overflow);
        if (overflow) return false;
        if (i == -1 && PyErr_Occurred()) return *bad = true, false;
        return v->type = CN_TYPE_INT64, v->u.i64 = i, true;
    }
    if (PyFloat_Check(x)) return v->type = CN_TYPE_FLOAT64, v->u.f64 = PyFloat_AsDouble(x), true;
    if (PyUnicode_Check(x)) {
        Py_ssize_t n = 0;
        const char *p = PyUnicode_AsUTF8AndSize(x, &n);
        if (!p) return *bad = true, false;
        v->type = CN_TYPE_STRING;
        v->u.bytes.ptr = (const uint8_t *)p;
        v->u.bytes.len = (uint64_t)n;
        return true;
    }
    if (PyBytes_Check(x)) {
        char *p = nullptr;
        Py_ssize_t n = 0;
        if (PyBytes_AsStringAndSize(x, &p, &n) < 0) return *bad = true, false;
        v->type = CN_TYPE_BYTES;
        v->u.bytes.ptr = (const uint8_t *)p;
        v->u.bytes.len = (uint64_t)n;
        return true;
    }
    return false;
}

static bool record_in(PyObject *rec, cn_value *v)
{
    char *p = nullptr;
    Py_ssize_t n = 0;
    if (!PyBytes_Check(rec) || PyBytes_AsStringAndSize(rec, &p, &n) < 0) {
        if (!PyErr_Occurred()) PyErr_SetString(PyExc_TypeError, "a value record is bytes");
        return false;
    }
    if (!cn_record_get((const uint8_t *)p, (uint64_t)n, v)) return fail(CN_ERR_ARGUMENT, nullptr), false;
    return true;
}

/* Module functions */
static PyObject *m_abi_version(PyObject *m, PyObject *unused)
{
    (void)m;
    (void)unused;
    return PyLong_FromUnsignedLong(cn_abi_version());
}

static PyObject *m_version(PyObject *m, PyObject *unused)
{
    (void)m;
    (void)unused;
    return PyUnicode_FromString(cn_version_string());
}

/* _init(Error, classes): the package's exception class and its subclasses, indexed by CN_KIND_*. */
static PyObject *m_init(PyObject *m, PyObject *args)
{
    (void)m;
    PyObject *error, *classes;
    if (!PyArg_ParseTuple(args, "OO", &error, &classes)) return nullptr;
    if (!PySequence_Check(classes) || PySequence_Size(classes) != CN_KINDS)
        return PyErr_SetString(PyExc_TypeError, "classes: one per handle kind"), nullptr;
    for (uint32_t k = 1; k < CN_KINDS; k++) {
        PyObject *cls = PySequence_GetItem(classes, k);
        if (!cls) return nullptr;
        Py_XDECREF(g_classes[k]);
        g_classes[k] = cls;
    }
    Py_XDECREF(g_error);
    g_error = Py_NewRef(error);
    Py_RETURN_NONE;
}

static PyObject *m_mark_forked(PyObject *m, PyObject *unused)
{
    (void)m;
    (void)unused;
    g_forks++;
    Py_RETURN_NONE;
}

/* open(path, temp_dir, options): the same options as in the Java binding, 13 integers. */
static PyObject *m_open(PyObject *m, PyObject *args)
{
    (void)m;
    const char *path = nullptr, *temp = nullptr;
    Py_ssize_t path_len = 0, temp_len = 0;
    PyObject *values;
    if (!PyArg_ParseTuple(args, "z#z#O!", &path, &path_len, &temp, &temp_len, &PyTuple_Type, &values)) return nullptr;
    uint64_t o[13];
    for (int i = 0; i < 13; i++) {
        PyObject *x = PyTuple_GetItem(values, i);
        const bool wide = i == 1 || (i >= 3 && i <= 6);
        uint32_t narrow = 0;
        if (!x || !(wide ? u64_in(x, &o[i]) : u32_in(x, &narrow))) return nullptr;
        if (!wide) o[i] = narrow;
    }
    if (!live(nullptr)) return nullptr;
    cn_open_options options = {
        .struct_size = sizeof options,
        .flags = (uint32_t)o[0],
        .memory_limit = o[1],
        .threads = (uint32_t)o[2],
        .limit_scope = CN_LIMIT_ENGINE,
        .temp_dir = temp,
        .temp_dir_len = (uint64_t)temp_len,
        .temp_max_bytes = o[3],
        .max_file_bytes = o[4],
        .log_bytes = o[5],
        .accept_log_loss_block = o[6],
        .page_size = (uint32_t)o[7],
        .file_access = (uint32_t)o[8],
        .busy_timeout_ms = (uint32_t)o[9],
        .max_snapshot_age_ms = (uint32_t)o[10],
        .max_txn_age_ms = (uint32_t)o[11],
        .durability = (uint32_t)o[12],
    };
    cn_db db;
    cn_error e;
    cn_status s;
    UNLOCKED(s = cn_open(path, (uint64_t)path_len, &options, &db, &e));
    return s ? fail(s, &e) : wrap(CN_KIND_DB, db.v, nullptr);
}

/* Database */
static PyObject *db_connect(PyObject *self, PyObject *unused);

static uint32_t interrupt_poll(void *ctx)
{
    (void)ctx;
    PyGILState_STATE g = PyGILState_Ensure();
    uint32_t stop = PyErr_Occurred() != nullptr || PyErr_CheckSignals() < 0;
    PyGILState_Release(g);
    return stop;
}

static PyObject *db_connect(PyObject *self, PyObject *unused)
{
    (void)unused;
    ENTER(self);
    cn_conn c;
    cn_error e;
    cn_status s;
    UNLOCKED(s = cn_connect((cn_db){o->h}, &c, &e));
    if (s) return fail(s, &e);
    s = cn_conn_set_interrupt(c, 100, interrupt_poll, nullptr);
    if (s) {
        UNLOCKED((void)cn_disconnect(c));
        return fail(s, nullptr);
    }
    return wrap(CN_KIND_CONN, c.v, self);
}

static PyObject *db_add_template(PyObject *self, PyObject *args)
{
    ENTER(self);
    const char *name, *text;
    Py_ssize_t name_len, len;
    uint32_t lang;
    if (!PyArg_ParseTuple(args, "s#O&s#", &name, &name_len, u32_in, &lang, &text, &len)) return nullptr;
    cn_error e;
    cn_status s;
    UNLOCKED(s = cn_template_add((cn_db){o->h}, name, (uint64_t)name_len, lang, text, (uint64_t)len, &e));
    return s ? fail(s, &e) : Py_NewRef(Py_None);
}

static PyObject *db_grant(PyObject *self, PyObject *args)
{
    ENTER(self);
    const char *dir;
    Py_ssize_t len;
    uint32_t rights;
    if (!PyArg_ParseTuple(args, "s#O&", &dir, &len, u32_in, &rights)) return nullptr;
    cn_error e;
    cn_status s;
    UNLOCKED(s = cn_fs_grant((cn_db){o->h}, dir, (uint64_t)len, rights, &e));
    return s ? fail(s, &e) : Py_NewRef(Py_None);
}

static PyObject *db_revoke_all(PyObject *self, PyObject *unused)
{
    (void)unused;
    ENTER(self);
    cn_status s = cn_fs_revoke_all((cn_db){o->h});
    return s ? fail(s, nullptr) : Py_NewRef(Py_None);
}

static PyObject *db_commit_outcome(PyObject *self, PyObject *args)
{
    ENTER(self);
    const char *token;
    Py_ssize_t len;
    if (!PyArg_ParseTuple(args, "y#", &token, &len)) return nullptr;
    if (len != 32) return PyErr_SetString(PyExc_ValueError, "a commit token has 32 bytes"), nullptr;
    uint32_t outcome = 0;
    uint64_t csn = 0;
    cn_error e;
    cn_status s;
    UNLOCKED(s = cn_commit_outcome((cn_db){o->h}, (const uint8_t *)token, &outcome, &csn, &e));
    return s ? fail(s, &e) : Py_BuildValue("(IK)", outcome, (unsigned long long)csn);
}

static PyObject *db_read_events(PyObject *self, PyObject *unused)
{
    (void)unused;
    ENTER(self);
    cn_event ev[16];
    uint32_t n = 0;
    uint64_t lost = 0;
    cn_status s = cn_events_read((cn_db){o->h}, ev, 16, &n, &lost);
    if (s) return fail(s, nullptr);
    PyObject *list = PyList_New(0);
    for (uint32_t i = 0; list && i < n; i++) {
        PyObject *t = Py_BuildValue("(IIIIKK(KKKKK))", ev[i].version, ev[i].kind, ev[i].outcome, ev[i].source,
                                    (unsigned long long)ev[i].exec_id, (unsigned long long)ev[i].time_ns,
                                    (unsigned long long)ev[i].counters[0], (unsigned long long)ev[i].counters[1],
                                    (unsigned long long)ev[i].counters[2], (unsigned long long)ev[i].counters[3],
                                    (unsigned long long)ev[i].counters[4]);
        if (!t || PyList_Append(list, t) < 0) Py_CLEAR(list);
        Py_XDECREF(t);
    }
    if (!list) return nullptr;
    PyObject *out = Py_BuildValue("(OK)", list, (unsigned long long)lost);
    Py_DECREF(list);
    return out;
}

static PyObject *u64_tuple(const uint64_t *v, int n)
{
    PyObject *t = PyTuple_New(n);
    for (int i = 0; t && i < n; i++) {
        PyObject *x = PyLong_FromUnsignedLongLong(v[i]);
        if (!x || PyTuple_SetItem(t, i, x) < 0) Py_CLEAR(t);
    }
    return t;
}

/* _stats(which): 0 memory statistics, 1 health, 2 recovery information, as a tuple in struct order. */
static PyObject *db_stats(PyObject *self, PyObject *args)
{
    ENTER(self);
    int which;
    if (!PyArg_ParseTuple(args, "i", &which)) return nullptr;
    cn_db db = {o->h};
    cn_status s;
    if (which == 0) {
        struct cn_memory_stats m = {.struct_size = sizeof m};
        s = cn_memory_stats(db, &m);
        uint64_t v[] = {
            m.scope,         m.limit,           m.arena_bytes,        m.arena_committed,        m.engine_peak,
            m.image_bytes,   m.stack_bytes,     m.cache_bytes,        m.result_bytes,           m.statement_bytes,
            m.reserve_bytes, m.commit_failures, m.admissions_waiting, m.process_private_bytes,  m.process_peak_bytes,
            m.temp_bytes,    m.temp_max_bytes,  m.oldest_view_age_ms, m.oldest_view_held_bytes, m.oldest_txn_age_ms,
            m.durable_pins};
        return s ? fail(s, nullptr) : u64_tuple(v, 21);
    }
    if (which == 1) {
        struct cn_db_health m = {.struct_size = sizeof m};
        s = cn_db_health(db, &m);
        uint64_t v[] = {m.halted, m.check_state, m.check_problems, m.corruption_page};
        return s ? fail(s, nullptr) : u64_tuple(v, 4);
    }
    cn_recovery_info m = {.struct_size = sizeof m};
    s = cn_db_recovery_info(db, &m);
    uint64_t v[] = {m.slot_used,          m.batches,         m.txns,           m.tail_blocks,    m.unreadable_blocks,
                    m.dropped_from_block, m.corruption_page, m.slots_repaired, m.repair_pending, m.lost_acknowledged,
                    m.log_ignored};
    return s ? fail(s, nullptr) : u64_tuple(v, 11);
}

static PyObject *db_open_handles(PyObject *self, PyObject *unused)
{
    (void)unused;
    ENTER(self);
    uint32_t counts[CN_KINDS];
    cn_status s = cn_db_open_handles((cn_db){o->h}, counts, CN_KINDS);
    if (s) return fail(s, nullptr);
    uint64_t v[CN_KINDS];
    for (uint32_t i = 0; i < CN_KINDS; i++) v[i] = counts[i];
    return u64_tuple(v, CN_KINDS);
}

/* Connection */
static PyObject *conn_prepare(PyObject *self, PyObject *args)
{
    ENTER(self);
    const char *text;
    Py_ssize_t len;
    uint32_t lang, flags;
    if (!PyArg_ParseTuple(args, "s#O&O&", &text, &len, u32_in, &lang, u32_in, &flags)) return nullptr;
    cn_stmt st;
    cn_error e;
    cn_status s;
    UNLOCKED(s = cn_prepare((cn_conn){o->h}, lang, text, (uint64_t)len, flags, &st, &e));
    return s ? fail(s, &e) : wrap(CN_KIND_STMT, st.v, self);
}

static PyObject *conn_template(PyObject *self, PyObject *args)
{
    ENTER(self);
    const char *name;
    Py_ssize_t len;
    if (!PyArg_ParseTuple(args, "s#", &name, &len)) return nullptr;
    cn_stmt st;
    cn_error e;
    cn_status s;
    UNLOCKED(s = cn_template_prepare((cn_conn){o->h}, name, (uint64_t)len, &st, &e));
    return s ? fail(s, &e) : wrap(CN_KIND_STMT, st.v, self);
}

static PyObject *conn_begin(PyObject *self, PyObject *args)
{
    ENTER(self);
    uint32_t flags;
    if (!PyArg_ParseTuple(args, "O&", u32_in, &flags)) return nullptr;
    cn_error e;
    cn_status s;
    UNLOCKED(s = cn_begin((cn_conn){o->h}, flags, &e));
    return s || PyErr_Occurred() ? fail(s, &e) : Py_NewRef(Py_None);
}

/* Sets the attribute name on the pending exception to value (stolen). The exception stays raised. */
static PyObject *attach(const char *name, PyObject *value)
{
    PyObject *type, *exc, *tb;
    PyErr_Fetch(&type, &exc, &tb);
    PyErr_NormalizeException(&type, &exc, &tb);
    if (exc && value) PyObject_SetAttrString(exc, name, value);
    Py_XDECREF(value);
    PyErr_Restore(type, exc, tb);
    return nullptr;
}

/* commit() -> csn. If the commit has already been queued, return the real outcome. An exception that a signal handler
 * raised meanwhile will be raised after it with commit_csn, or, a KeyboardInterrupt, with commit_error. */
static PyObject *conn_commit(PyObject *self, PyObject *unused)
{
    (void)unused;
    ENTER(self);
    cn_commit_info info = {.struct_size = sizeof info};
    cn_error e;
    cn_status s;
    UNLOCKED(s = cn_commit((cn_conn){o->h}, &info, &e));
    if (PyErr_Occurred() && (s == CN_OK || !PyErr_ExceptionMatches(PyExc_Exception))) {
        if (s == CN_OK) return attach("commit_csn", PyLong_FromUnsignedLongLong(info.csn));
        PyObject *type, *exc, *tb;
        PyErr_Fetch(&type, &exc, &tb);
        PyObject *outcome = error_new(s, &e);
        PyErr_Restore(type, exc, tb);
        return attach("commit_error", outcome);
    }
    return s ? fail(s, &e) : PyLong_FromUnsignedLongLong(info.csn);
}

static PyObject *conn_rollback(PyObject *self, PyObject *unused)
{
    (void)unused;
    ENTER(self);
    cn_status s;
    UNLOCKED(s = cn_rollback((cn_conn){o->h}));
    return s ? fail(s, nullptr) : Py_NewRef(Py_None);
}

static PyObject *conn_txn_token(PyObject *self, PyObject *unused)
{
    (void)unused;
    ENTER(self);
    uint8_t token[32];
    cn_status s = cn_txn_token((cn_conn){o->h}, token);
    return s ? fail(s, nullptr) : PyBytes_FromStringAndSize((const char *)token, 32);
}

static PyObject *conn_cancel(PyObject *self, PyObject *unused)
{
    (void)unused;
    ENTER(self);
    cn_status s = cn_cancel((cn_conn){o->h});
    return s ? fail(s, nullptr) : Py_NewRef(Py_None);
}

static PyObject *conn_restrict(PyObject *self, PyObject *args)
{
    ENTER(self);
    uint32_t mode;
    if (!PyArg_ParseTuple(args, "O&", u32_in, &mode)) return nullptr;
    cn_status s = cn_conn_restrict((cn_conn){o->h}, mode);
    return s ? fail(s, nullptr) : Py_NewRef(Py_None);
}

static PyObject *conn_progress(PyObject *self, PyObject *unused)
{
    (void)unused;
    ENTER(self);
    struct cn_progress p = {.struct_size = sizeof p};
    cn_status s = cn_progress((cn_conn){o->h}, &p);
    uint64_t v[] = {p.state,      p.rows,       p.pages_read,  p.temp_bytes_written,
                    p.elapsed_us, p.units_done, p.units_total, p.cancel_pending};
    return s ? fail(s, nullptr) : u64_tuple(v, 8);
}

/* _catalog(which, arg): 0 cn_check(level), 1 cn_grammar_export(lang), 2 cn_template_list. */
static PyObject *conn_catalog(PyObject *self, PyObject *args)
{
    ENTER(self);
    int which;
    uint32_t arg;
    if (!PyArg_ParseTuple(args, "iO&", &which, u32_in, &arg)) return nullptr;
    cn_conn c = {o->h};
    cn_result r;
    cn_error e;
    cn_status s;
    if (which == 0)
        UNLOCKED(s = cn_check(c, arg, &r, &e));
    else if (which == 1)
        UNLOCKED(s = cn_grammar_export(c, arg, &r, &e));
    else
        UNLOCKED(s = cn_template_list(c, &r, &e));
    return s ? fail(s, &e) : wrap(CN_KIND_RESULT, r.v, self);
}

/* Statement */
static PyObject *stmt_param_names(PyObject *self, PyObject *unused)
{
    (void)unused;
    ENTER(self);
    cn_stmt st = {o->h};
    uint32_t count = 0;
    cn_status s = cn_stmt_param_count(st, &count);
    if (s) return fail(s, nullptr);
    PyObject *list = PyList_New(0);
    for (uint32_t i = 0; list && i < count; i++) {
        char first[64], *buf = nullptr;
        uint32_t n = 0;
        uint64_t len = 0;
        s = cn_stmt_param_name(st, i, 0, first, sizeof first, &n, &len);
        if (!s && !(buf = len < PY_SSIZE_T_MAX ? PyMem_Malloc(len + 1) : nullptr)) {
            Py_DECREF(list);
            return PyErr_NoMemory();
        }
        for (uint64_t at = 0; !s && at < len; at += n) {
            uint32_t cap = len - at < UINT32_MAX ? (uint32_t)(len - at) : UINT32_MAX;
            s = cn_stmt_param_name(st, i, at, buf + at, cap, &n, &len);
            if (!s && n == 0) s = CN_ERR_INTERNAL;
        }
        PyObject *name = s ? nullptr : PyUnicode_DecodeUTF8(buf, (Py_ssize_t)len, "strict");
        PyMem_Free(buf);
        if (s) {
            Py_DECREF(list);
            return fail(s, nullptr);
        }
        if (!name || PyList_Append(list, name) < 0) Py_CLEAR(list);
        Py_XDECREF(name);
    }
    return list;
}

static PyObject *stmt_set_option(PyObject *self, PyObject *args)
{
    ENTER(self);
    uint32_t option;
    uint64_t value;
    PyObject *object;
    if (!PyArg_ParseTuple(args, "O&O", u32_in, &option, &object)) return nullptr;
    if (PyUnicode_Check(object)) {
        Py_ssize_t len;
        const char *text = PyUnicode_AsUTF8AndSize(object, &len);
        if (!text) return nullptr;
        cn_error e;
        cn_status set;
        UNLOCKED(set = cn_stmt_set_text((cn_stmt){o->h}, option, text, (uint64_t)len, &e));
        return set ? fail(set, &e) : Py_NewRef(Py_None);
    }
    if (!u64_in(object, &value)) return nullptr;
    cn_status s = cn_stmt_set_u64((cn_stmt){o->h}, option, value);
    return s ? fail(s, nullptr) : Py_NewRef(Py_None);
}

/* _bind(name, value) -> True if value was a fast scalar and is bound, False if the package must encode it. */
static PyObject *stmt_bind(PyObject *self, PyObject *args)
{
    ENTER(self);
    const char *name;
    Py_ssize_t len;
    PyObject *x;
    if (!PyArg_ParseTuple(args, "s#O", &name, &len, &x)) return nullptr;
    cn_value v;
    bool bad;
    if (!value_in(x, &v, &bad)) return bad ? nullptr : Py_NewRef(Py_False);
    cn_status s;
    UNLOCKED(s = cn_bind_value((cn_stmt){o->h}, name, (uint64_t)len, &v));
    return s ? fail(s, nullptr) : Py_NewRef(Py_True);
}

static PyObject *stmt_bind_record(PyObject *self, PyObject *args)
{
    ENTER(self);
    const char *name;
    Py_ssize_t len;
    PyObject *rec;
    cn_value v;
    if (!PyArg_ParseTuple(args, "s#O", &name, &len, &rec) || !record_in(rec, &v)) return nullptr;
    cn_status s;
    UNLOCKED(s = cn_bind_value((cn_stmt){o->h}, name, (uint64_t)len, &v));
    return s ? fail(s, nullptr) : Py_NewRef(Py_None);
}

static PyObject *stmt_bind_text(PyObject *self, PyObject *args)
{
    ENTER(self);
    const char *name, *text;
    Py_ssize_t name_len, len;
    uint32_t type;
    if (!PyArg_ParseTuple(args, "s#O&s#", &name, &name_len, u32_in, &type, &text, &len)) return nullptr;
    cn_error e;
    cn_status s;
    UNLOCKED(s = cn_bind_text((cn_stmt){o->h}, name, (uint64_t)name_len, type, text, (uint64_t)len, &e));
    return s ? fail(s, &e) : Py_NewRef(Py_None);
}

static PyObject *stmt_writer(PyObject *self, PyObject *args)
{
    ENTER(self);
    const char *name;
    Py_ssize_t len;
    if (!PyArg_ParseTuple(args, "s#", &name, &len)) return nullptr;
    cn_value_writer w;
    cn_status s;
    UNLOCKED(s = cn_bind_value_begin((cn_stmt){o->h}, name, (uint64_t)len, &w));
    return s ? fail(s, nullptr) : wrap(CN_KIND_VALUE_WRITER, w.v, self);
}

/* The Host streams are processed on the thread inside cn_execute or cn_result_next with the GIL taken back. The
 * exception they raise is pending and is set as the cause of the statement error. ctx is the file object, which the
 * statement keeps while it is bound and each result as long as it lives. */
static cn_status source_read(void *ctx, uint8_t *dst, uint32_t cap, uint32_t *n)
{
    *n = 0;
    PyGILState_STATE g = PyGILState_Ensure();
    cn_status s = CN_ERR_IO;
    if (!PyErr_Occurred()) {
        PyObject *chunk = PyObject_CallMethod((PyObject *)ctx, "read", "I", cap);
        char *p = nullptr;
        Py_ssize_t len = 0;
        if (chunk && !PyBytes_Check(chunk))
            PyErr_SetString(PyExc_TypeError, "a source's read() must return bytes");
        else if (chunk && PyBytes_AsStringAndSize(chunk, &p, &len) == 0 && (uint64_t)len <= cap) {
            if (len) memcpy(dst, p, (size_t)len);
            *n = (uint32_t)len;
            s = CN_OK;
        } else if (chunk)
            PyErr_SetString(PyExc_ValueError, "a source's read() returned more than asked");
        Py_XDECREF(chunk);
    }
    PyGILState_Release(g);
    return s;
}

/* A raw file's write() may take part of the bytes and return how many; one that returns no int took all of them. */
static cn_status sink_write(void *ctx, const uint8_t *src, uint32_t n)
{
    PyGILState_STATE g = PyGILState_Ensure();
    for (uint32_t at = 0; at < n && !PyErr_Occurred();) {
        PyObject *r = PyObject_CallMethod((PyObject *)ctx, "write", "y#", src + at, (Py_ssize_t)(n - at));
        if (!r) break;
        long long wrote = PyLong_Check(r) ? PyLong_AsLongLong(r) : n - at;
        Py_DECREF(r);
        if (PyErr_Occurred()) break;
        if (wrote <= 0 || wrote > n - at) {
            PyErr_Format(PyExc_ValueError, "a sink's write() returned %lld for %u bytes", wrote, n - at);
            break;
        }
        at += (uint32_t)wrote;
    }
    bool ok = !PyErr_Occurred();
    PyGILState_Release(g);
    return ok ? CN_OK : CN_ERR_IO;
}

static cn_status sink_finish(void *ctx, uint32_t commit)
{
    PyGILState_STATE g = PyGILState_Ensure();
    PyObject *r = Py_NewRef(Py_None);
    if (commit && !PyErr_Occurred() && PyObject_HasAttrString((PyObject *)ctx, "flush")) {
        Py_DECREF(r);
        r = PyObject_CallMethod((PyObject *)ctx, "flush", nullptr);
    }
    Py_XDECREF(r);
    PyGILState_Release(g);
    return r ? CN_OK : CN_ERR_IO;
}

static PyObject *stmt_bind_stream(PyObject *self, PyObject *args, bool sink)
{
    ENTER(self);
    const char *name;
    Py_ssize_t len;
    PyObject *file;
    if (!PyArg_ParseTuple(args, "s#O", &name, &len, &file)) return nullptr;
    if (!o->keep && !(o->keep = PyDict_New())) return nullptr;
    PyObject *key = PyUnicode_FromStringAndSize(name, len);
    if (!key) return nullptr;
    PyObject *before = Py_XNewRef(PyDict_GetItemWithError(o->keep, key));
    if (PyErr_Occurred() || PyDict_SetItem(o->keep, key, file) < 0) {
        Py_DECREF(key);
        Py_XDECREF(before);
        return nullptr;
    }
    cn_status s;
    if (sink) {
        cn_sink k = {.struct_size = sizeof k, .write = sink_write, .finish = sink_finish, .ctx = file};
        s = cn_bind_sink((cn_stmt){o->h}, name, (uint64_t)len, &k);
    } else {
        cn_source src = {.struct_size = sizeof src, .read = source_read, .ctx = file};
        s = cn_bind_source((cn_stmt){o->h}, name, (uint64_t)len, &src);
    }
    if (s) (void)(before ? PyDict_SetItem(o->keep, key, before) : PyDict_DelItem(o->keep, key));
    Py_DECREF(key);
    Py_XDECREF(before);
    return s ? fail(s, nullptr) : Py_NewRef(Py_None);
}

static PyObject *stmt_bind_source(PyObject *self, PyObject *args)
{
    return stmt_bind_stream(self, args, false);
}
static PyObject *stmt_bind_sink(PyObject *self, PyObject *args)
{
    return stmt_bind_stream(self, args, true);
}

/* bind_arrow(name, data): the stream of data's __arrow_c_stream__() capsule, which the statement takes over. */
static PyObject *stmt_bind_arrow(PyObject *self, PyObject *args)
{
    ENTER(self);
    const char *name;
    Py_ssize_t len;
    PyObject *data;
    if (!PyArg_ParseTuple(args, "s#O", &name, &len, &data)) return nullptr;
    PyObject *capsule = PyObject_CallMethod(data, "__arrow_c_stream__", nullptr);
    if (!capsule) return nullptr;
    struct ArrowArrayStream *stream = PyCapsule_GetPointer(capsule, "arrow_array_stream");
    cn_status s = CN_OK;
    if (stream) s = cn_bind_arrow_source((cn_stmt){o->h}, name, (uint64_t)len, stream);
    Py_DECREF(capsule);
    if (!stream) return nullptr;
    return s ? fail(s, nullptr) : Py_NewRef(Py_None);
}

static PyObject *stmt_execute(PyObject *self, PyObject *unused)
{
    (void)unused;
    ENTER(self);
    cn_result r;
    cn_error e;
    cn_status s;
    PyObject *streams = o->keep ? PyDict_Copy(o->keep) : nullptr;
    if (o->keep && !streams) return nullptr;
    UNLOCKED(s = cn_execute((cn_stmt){o->h}, &r, &e));
    PyObject *result = s ? fail(s, &e) : wrap(CN_KIND_RESULT, r.v, self);
    if (result)
        ((Obj *)result)->keep = streams;
    else
        Py_XDECREF(streams);
    return result;
}

/* Result */
static PyObject *result_columns(PyObject *self, PyObject *unused)
{
    (void)unused;
    ENTER(self);
    cn_result r = {o->h};
    uint32_t count = 0;
    cn_status s = cn_result_column_count(r, &count);
    if (s) return fail(s, nullptr);
    PyObject *list = PyList_New(0);
    for (uint32_t i = 0; list && i < count; i++) {
        uint64_t len = 0;
        uint32_t type = 0, n = 0;
        s = cn_result_column(r, i, &len, &type);
        if (s) {
            Py_DECREF(list);
            return fail(s, nullptr);
        }
        char *buf = len < PY_SSIZE_T_MAX ? PyMem_Malloc(len + 1) : nullptr;
        if (!buf) {
            Py_DECREF(list);
            return PyErr_NoMemory();
        }
        for (uint64_t at = 0; !s && at < len; at += n) {
            s = cn_result_column_name(r, i, at, buf + at, len - at < UINT32_MAX ? (uint32_t)(len - at) : UINT32_MAX,
                                      &n);
            if (!s && n == 0) s = CN_ERR_INTERNAL;
        }
        PyObject *t = s ? nullptr : Py_BuildValue("(s#I)", buf, (Py_ssize_t)len, type);
        PyMem_Free(buf);
        if (s) {
            Py_DECREF(list);
            return fail(s, nullptr);
        }
        if (!t || PyList_Append(list, t) < 0) Py_CLEAR(list);
        Py_XDECREF(t);
    }
    return list;
}

/* next() -> Batch, None at the end. */
static PyObject *result_next(PyObject *self, PyObject *unused)
{
    (void)unused;
    ENTER(self);
    cn_batch b;
    cn_error e;
    cn_status s;
    UNLOCKED(s = cn_result_next((cn_result){o->h}, &b, &e));
    if (s == CN_EOF && !PyErr_Occurred()) Py_RETURN_NONE;
    return s ? fail(s == CN_EOF ? CN_ERR_CANCELLED : s, &e) : wrap(CN_KIND_BATCH, b.v, self);
}

static PyObject *result_summary(PyObject *self, PyObject *unused)
{
    (void)unused;
    ENTER(self);
    cn_summary m = {.struct_size = sizeof m};
    cn_status s = cn_result_summary((cn_result){o->h}, &m);
    uint64_t v[] = {m.rows,
                    m.nodes_created,
                    m.nodes_deleted,
                    m.relationships_created,
                    m.relationships_deleted,
                    m.properties_set,
                    m.labels_added,
                    m.labels_removed,
                    m.triples_added,
                    m.triples_removed,
                    m.compile_us,
                    m.execute_us,
                    m.commit_us,
                    m.csn};
    return s ? fail(s, nullptr) : u64_tuple(v, 14);
}

static void *host_alloc(void *ctx, uint64_t bytes)
{
    (void)ctx;
    return bytes <= PY_SSIZE_T_MAX ? malloc((size_t)bytes) : nullptr;
}

static void host_free(void *ctx, void *p, uint64_t bytes)
{
    (void)ctx;
    (void)bytes;
    free(p);
}

static const cn_arrow_allocator g_host_allocator = {host_alloc, host_free, nullptr};

/* A result's Arrow stream, which holds the result: a consumer may keep the stream alone, on any thread. */
struct result_stream {
    struct ArrowArrayStream inner;
    PyObject *result;
};

static int stream_schema(struct ArrowArrayStream *s, struct ArrowSchema *out)
{
    struct result_stream *r = s->private_data;
    return r->inner.get_schema(&r->inner, out);
}

static int stream_next(struct ArrowArrayStream *s, struct ArrowArray *out)
{
    struct result_stream *r = s->private_data;
    return r->inner.get_next(&r->inner, out);
}

static const char *stream_error(struct ArrowArrayStream *s)
{
    struct result_stream *r = s->private_data;
    return r->inner.get_last_error(&r->inner);
}

static void stream_release(struct ArrowArrayStream *s)
{
    struct result_stream *r = s->private_data;
    s->release = nullptr;
    r->inner.release(&r->inner);
    if (Py_IsInitialized()) {
        PyGILState_STATE g = PyGILState_Ensure();
        Py_DECREF(r->result);
        PyGILState_Release(g);
    }
    free(r);
}

static void stream_capsule_free(PyObject *capsule)
{
    struct ArrowArrayStream *stream = PyCapsule_GetPointer(capsule, "arrow_array_stream");
    if (!stream) {
        PyErr_Clear();
        return;
    }
    if (stream->release) stream->release(stream);
    free(stream);
}

/* _arrow_stream(large_values): the "arrow_array_stream" capsule of PyCapsule interface. */
static PyObject *result_arrow_stream(PyObject *self, PyObject *args)
{
    ENTER(self);
    uint32_t large;
    if (!PyArg_ParseTuple(args, "O&", u32_in, &large)) return nullptr;
    struct ArrowArrayStream *stream = calloc(1, sizeof *stream);
    struct result_stream *held = calloc(1, sizeof *held);
    if (!stream || !held) {
        free(stream);
        free(held);
        return PyErr_NoMemory();
    }
    cn_arrow_options opts = {.struct_size = sizeof opts,
                             .large_values = large,
                             .allocator = large == CN_ARROW_HOST ? &g_host_allocator : nullptr};
    cn_error e;
    cn_status s;
    UNLOCKED(s = cn_result_arrow_stream((cn_result){o->h}, &opts, &held->inner, &e));
    if (s) {
        free(stream);
        free(held);
        return fail(s, &e);
    }
    held->result = Py_NewRef(self);
    *stream = (struct ArrowArrayStream){stream_schema, stream_next, stream_error, stream_release, held};
    PyObject *capsule = PyCapsule_New(stream, "arrow_array_stream", stream_capsule_free);
    if (!capsule) {
        stream->release(stream);
        free(stream);
    }
    return capsule;
}

/* Batch */
static PyObject *batch_rows(PyObject *self, PyObject *unused)
{
    (void)unused;
    ENTER(self);
    uint32_t n = 0;
    cn_status s = cn_batch_rows((cn_batch){o->h}, &n);
    return s ? fail(s, nullptr) : PyLong_FromUnsignedLong(n);
}

/* _cell(col, row): fast scalar, or (record,). */
static PyObject *batch_cell(PyObject *self, PyObject *args)
{
    ENTER(self);
    uint32_t col, row;
    if (!PyArg_ParseTuple(args, "O&O&", u32_in, &col, u32_in, &row)) return nullptr;
    cn_value v;
    if (!borrow(o)) return nullptr;
    cn_status s = cn_batch_value((cn_batch){o->h}, col, row, &v);
    PyObject *value = s ? fail(s, nullptr) : value_out(&v);
    give_back(o);
    return value;
}

static PyObject *column_list(cn_batch b, uint32_t col)
{
    uint32_t rows = 0;
    const int64_t *i64 = nullptr;
    const double *f64 = nullptr;
    const uint8_t *bools = nullptr, *valid = nullptr;
    cn_status s = cn_batch_rows(b, &rows);
    cn_value first = {.type = CN_TYPE_NULL};
    if (!s && rows) s = cn_batch_value(b, col, 0, &first);
    if (s) return fail(s, nullptr);
    uint32_t type = first.type;
    for (uint32_t r = 1; type == CN_TYPE_NULL && r < rows && !s; r++) {
        s = cn_batch_value(b, col, r, &first);
        type = first.type;
    }
    if (!s) {
        if (type == CN_TYPE_FLOAT64)
            s = cn_batch_column_double(b, col, &f64, &valid);
        else if (type == CN_TYPE_BOOL)
            s = cn_batch_column_bool(b, col, &bools, &valid);
        else
            s = cn_batch_column_int64(b, col, &i64, &valid);
    }
    if (s) return fail(s, nullptr);
    PyObject *list = PyList_New(rows);
    for (uint32_t r = 0; list && r < rows; r++) {
        PyObject *x = !valid[r] ? Py_NewRef(Py_None)
                      : f64     ? PyFloat_FromDouble(f64[r])
                      : bools   ? PyBool_FromLong(bools[r])
                                : PyLong_FromLongLong(i64[r]);
        if (!x || PyList_SetItem(list, r, x) < 0) Py_CLEAR(list);
    }
    return list;
}

/* column(col) -> list of int, float or bool (None for null), for an int64, float64 or bool column. */
static PyObject *batch_column(PyObject *self, PyObject *args)
{
    ENTER(self);
    uint32_t col;
    if (!PyArg_ParseTuple(args, "O&", u32_in, &col) || !borrow(o)) return nullptr;
    PyObject *list = column_list((cn_batch){o->h}, col);
    give_back(o);
    return list;
}

static PyObject *batch_lob(PyObject *self, PyObject *args)
{
    ENTER(self);
    uint32_t col, row;
    if (!PyArg_ParseTuple(args, "O&O&", u32_in, &col, u32_in, &row)) return nullptr;
    cn_lob l;
    cn_error e;
    cn_status s;
    UNLOCKED(s = cn_lob_open((cn_batch){o->h}, col, row, &l, &e));
    return s ? fail(s, &e) : wrap(CN_KIND_LOB, l.v, self);
}

static PyObject *batch_reader(PyObject *self, PyObject *args)
{
    ENTER(self);
    uint32_t col, row;
    if (!PyArg_ParseTuple(args, "O&O&", u32_in, &col, u32_in, &row)) return nullptr;
    cn_value_reader r;
    cn_error e;
    cn_status s;
    UNLOCKED(s = cn_value_reader_open((cn_batch){o->h}, col, row, &r, &e));
    return s ? fail(s, &e) : wrap(CN_KIND_VALUE_READER, r.v, self);
}

/* _element(record, part, key) -> ValueReader over the labels or properties of a node or relationship. */
static PyObject *batch_element(PyObject *self, PyObject *args)
{
    ENTER(self);
    PyObject *rec;
    uint32_t part;
    const char *key = nullptr;
    Py_ssize_t key_len = 0;
    cn_value v;
    if (!PyArg_ParseTuple(args, "OO&z#", &rec, u32_in, &part, &key, &key_len) || !record_in(rec, &v)) return nullptr;
    cn_value_reader r;
    cn_error e;
    cn_status s;
    UNLOCKED(s = cn_element_open((cn_batch){o->h}, &v, part, key, (uint64_t)key_len, &r, &e));
    return s ? fail(s, &e) : wrap(CN_KIND_VALUE_READER, r.v, self);
}

/* Value reader: next() -> (event, value), where value is a fast scalar, (record,) or None. Returns None after the
 * end. */
static PyObject *reader_next(PyObject *self, PyObject *unused)
{
    (void)unused;
    ENTER(self);
    cn_value_event ev = 0;
    cn_value v;
    cn_error e;
    cn_status s;
    if (!borrow(o)) return nullptr;
    cn_value_reader reader = {o->h};
    UNLOCKED(s = cn_value_reader_next(reader, &ev, &v, &e));
    PyObject *value = s && s != CN_EOF ? fail(s, &e) : !s && v.type ? value_out(&v) : Py_NewRef(Py_None);
    give_back(o);
    if (!value || s == CN_EOF) return value;
    PyObject *t = Py_BuildValue("(IO)", ev, value);
    Py_DECREF(value);
    return t;
}

static PyObject *reader_skip(PyObject *self, PyObject *unused)
{
    (void)unused;
    ENTER(self);
    cn_status s;
    UNLOCKED(s = cn_value_reader_skip((cn_value_reader){o->h}));
    return s ? fail(s, nullptr) : Py_NewRef(Py_None);
}

static PyObject *reader_lob(PyObject *self, PyObject *unused)
{
    (void)unused;
    ENTER(self);
    cn_lob l;
    cn_status s;
    UNLOCKED(s = cn_value_reader_lob((cn_value_reader){o->h}, &l));
    return s ? fail(s, nullptr) : wrap(CN_KIND_LOB, l.v, self);
}

/* Value writer */
static PyObject *writer_scalar(PyObject *self, PyObject *args)
{
    ENTER(self);
    PyObject *x;
    if (!PyArg_ParseTuple(args, "O", &x)) return nullptr;
    cn_value v;
    bool bad = false;
    if (PyTuple_Check(x) ? PyTuple_Size(x) != 1 || !record_in(PyTuple_GetItem(x, 0), &v) : !value_in(x, &v, &bad)) {
        if (!PyErr_Occurred()) PyErr_SetString(PyExc_TypeError, "a scalar or (record,)");
        return nullptr;
    }
    cn_status s;
    UNLOCKED(s = cn_value_writer_scalar((cn_value_writer){o->h}, &v));
    return s ? fail(s, nullptr) : Py_NewRef(Py_None);
}

/* _scalars(list, at) -> the index from at of the first item that is no fast scalar, or the list's length. The list is
 * the caller's own, so its items live while the GIL is released. */
static PyObject *writer_scalars(PyObject *self, PyObject *args)
{
    ENTER(self);
    PyObject *list;
    Py_ssize_t at;
    if (!PyArg_ParseTuple(args, "O!n", &PyList_Type, &list, &at)) return nullptr;
    cn_value v[64];
    const uint32_t cap = sizeof v / sizeof v[0];
    uint32_t n = cap;
    for (; n == cap; at += n) {
        bool bad = false;
        for (n = 0; n < cap && at + n < PyList_Size(list); n++)
            if (!value_in(PyList_GetItem(list, at + n), &v[n], &bad)) break;
        if (bad) return nullptr;
        cn_status s = CN_OK;
        if (n) UNLOCKED(s = cn_value_writer_scalars((cn_value_writer){o->h}, v, n));
        if (s) return fail(s, nullptr);
    }
    return PyLong_FromSsize_t(at);
}

/* A large string or bytes scalar of the declared length, sent with write(). A length of UINT64_MAX means that end()
 * ends it. */
static PyObject *writer_large(PyObject *self, PyObject *args)
{
    ENTER(self);
    uint32_t type;
    uint64_t length;
    if (!PyArg_ParseTuple(args, "O&O&", u32_in, &type, u64_in, &length)) return nullptr;
    cn_value v = {.type = type, .flags = CN_VALUE_LARGE, .u.bytes.len = length};
    cn_status s;
    UNLOCKED(s = cn_value_writer_scalar((cn_value_writer){o->h}, &v));
    return s ? fail(s, nullptr) : Py_NewRef(Py_None);
}

static PyObject *writer_write(PyObject *self, PyObject *args)
{
    ENTER(self);
    const char *p;
    Py_ssize_t len;
    if (!PyArg_ParseTuple(args, "y#", &p, &len)) return nullptr;
    cn_status s = CN_OK;
    for (Py_ssize_t off = 0; off < len && !s;) {
        uint32_t n = len - off > (1 << 30) ? (1u << 30) : (uint32_t)(len - off);
        UNLOCKED(s = cn_value_writer_bytes((cn_value_writer){o->h}, p + off, n));
        off += n;
    }
    return s ? fail(s, nullptr) : Py_NewRef(Py_None);
}

static PyObject *writer_begin(PyObject *self, PyObject *args)
{
    ENTER(self);
    uint32_t ev;
    if (!PyArg_ParseTuple(args, "O&", u32_in, &ev)) return nullptr;
    cn_status s;
    UNLOCKED(s = cn_value_writer_begin((cn_value_writer){o->h}, ev));
    return s ? fail(s, nullptr) : Py_NewRef(Py_None);
}

static PyObject *writer_end(PyObject *self, PyObject *unused)
{
    (void)unused;
    ENTER(self);
    cn_status s;
    UNLOCKED(s = cn_value_writer_end((cn_value_writer){o->h}));
    return s ? fail(s, nullptr) : Py_NewRef(Py_None);
}

/* Lob */
static PyObject *lob_size(PyObject *self, PyObject *unused)
{
    (void)unused;
    ENTER(self);
    uint64_t n = 0;
    cn_status s = cn_lob_size((cn_lob){o->h}, &n);
    return s ? fail(s, nullptr) : PyLong_FromUnsignedLongLong(n);
}

/* read_at(offset, n) -> bytes, shorter than n only at the end. */
static PyObject *lob_read_at(PyObject *self, PyObject *args)
{
    ENTER(self);
    uint64_t offset;
    Py_ssize_t want;
    if (!PyArg_ParseTuple(args, "O&n", u64_in, &offset, &want)) return nullptr;
    if (want < 0) return PyErr_SetString(PyExc_ValueError, "negative size"), nullptr;
    uint64_t size = 0;
    cn_status s = cn_lob_size((cn_lob){o->h}, &size);
    if (s) return fail(s, nullptr);
    const uint64_t left = offset < size ? size - offset : 0;
    if ((uint64_t)want > left) want = (Py_ssize_t)left;
    PyObject *buf = PyBytes_FromStringAndSize(nullptr, want);
    if (!buf) return nullptr;
    char *p = PyBytes_AsString(buf);
    for (Py_ssize_t at = 0; at < want;) {
        uint32_t cap = want - at > (1 << 30) ? (1u << 30) : (uint32_t)(want - at), n = 0;
        cn_error e;
        UNLOCKED(s = cn_lob_read((cn_lob){o->h}, offset + (uint64_t)at, p + at, cap, &n, &e));
        if (s || n == 0) {
            Py_DECREF(buf);
            return fail(s ? s : CN_ERR_INTERNAL, s ? &e : nullptr);
        }
        at += n;
    }
    return buf;
}

/* Types */
#define M(name, fn, flags) {name, (PyCFunction)(void (*)(void))fn, flags, nullptr}
#define M_END              {nullptr, nullptr, 0, nullptr}

static PyMethodDef db_methods[] = {
    M("close", obj_close, METH_NOARGS),
    M("connect", db_connect, METH_NOARGS),
    M("_add_template", db_add_template, METH_VARARGS),
    M("_grant", db_grant, METH_VARARGS),
    M("revoke_all", db_revoke_all, METH_NOARGS),
    M("_commit_outcome", db_commit_outcome, METH_VARARGS),
    M("_read_events", db_read_events, METH_NOARGS),
    M("_stats", db_stats, METH_VARARGS),
    M("_open_handles", db_open_handles, METH_NOARGS),
    M_END,
};
static PyMethodDef conn_methods[] = {
    M("close", obj_close, METH_NOARGS),          M("_prepare", conn_prepare, METH_VARARGS),
    M("template", conn_template, METH_VARARGS),  M("_begin", conn_begin, METH_VARARGS),
    M("commit", conn_commit, METH_NOARGS),       M("rollback", conn_rollback, METH_NOARGS),
    M("txn_token", conn_txn_token, METH_NOARGS), M("cancel", conn_cancel, METH_NOARGS),
    M("restrict", conn_restrict, METH_VARARGS),  M("_progress", conn_progress, METH_NOARGS),
    M("_catalog", conn_catalog, METH_VARARGS),   M_END,
};
static PyMethodDef stmt_methods[] = {
    M("close", obj_close, METH_NOARGS),
    M("param_names", stmt_param_names, METH_NOARGS),
    M("set_option", stmt_set_option, METH_VARARGS),
    M("_bind", stmt_bind, METH_VARARGS),
    M("_bind_record", stmt_bind_record, METH_VARARGS),
    M("_bind_text", stmt_bind_text, METH_VARARGS),
    M("bind_writer", stmt_writer, METH_VARARGS),
    M("bind_source", stmt_bind_source, METH_VARARGS),
    M("bind_sink", stmt_bind_sink, METH_VARARGS),
    M("bind_arrow", stmt_bind_arrow, METH_VARARGS),
    M("_execute", stmt_execute, METH_NOARGS),
    M_END,
};
static PyMethodDef result_methods[] = {
    M("close", obj_close, METH_NOARGS),
    M("_columns", result_columns, METH_NOARGS),
    M("next_batch", result_next, METH_NOARGS),
    M("_summary", result_summary, METH_NOARGS),
    M("_arrow_stream", result_arrow_stream, METH_VARARGS),
    M_END,
};
static PyMethodDef batch_methods[] = {
    M("close", obj_close, METH_NOARGS),
    M("release", obj_close, METH_NOARGS),
    M("_rows", batch_rows, METH_NOARGS),
    M("_cell", batch_cell, METH_VARARGS),
    M("column", batch_column, METH_VARARGS),
    M("_lob", batch_lob, METH_VARARGS),
    M("_reader", batch_reader, METH_VARARGS),
    M("_element", batch_element, METH_VARARGS),
    M_END,
};
static PyMethodDef reader_methods[] = {
    M("close", obj_close, METH_NOARGS),
    M("_next", reader_next, METH_NOARGS),
    M("skip", reader_skip, METH_NOARGS),
    M("_lob", reader_lob, METH_NOARGS),
    M_END,
};
static PyMethodDef writer_methods[] = {
    M("close", obj_close, METH_NOARGS),          M("_scalar", writer_scalar, METH_VARARGS),
    M("_scalars", writer_scalars, METH_VARARGS), M("_large", writer_large, METH_VARARGS),
    M("write", writer_write, METH_VARARGS),      M("_begin", writer_begin, METH_VARARGS),
    M("end", writer_end, METH_NOARGS),           M_END,
};
static PyMethodDef lob_methods[] = {
    M("close", obj_close, METH_NOARGS),
    M("size", lob_size, METH_NOARGS),
    M("read_at", lob_read_at, METH_VARARGS),
    M_END,
};

static PyObject *type_new(const char *name, PyMethodDef *methods)
{
    PyType_Slot slots[] = {
        {Py_tp_dealloc, (void *)obj_dealloc},
        {Py_tp_traverse, (void *)obj_traverse},
        {Py_tp_clear, (void *)obj_clear},
        {Py_tp_methods, methods},
        {Py_tp_getset, obj_getset},
        {Py_tp_new, (void *)PyType_GenericNew},
        {0, nullptr},
    };
    PyType_Spec spec = {name, sizeof(Obj), 0, Py_TPFLAGS_DEFAULT | Py_TPFLAGS_BASETYPE | Py_TPFLAGS_HAVE_GC, slots};
    return PyType_FromSpec(&spec);
}

static int module_exec(PyObject *m)
{
    if (PyInterpreterState_GetID(PyInterpreterState_Get()) != 0) {
        PyErr_SetString(PyExc_ImportError, "_constellation does not support sub-interpreters");
        return -1;
    }
    PyObject *gil = PySys_GetObject("_is_gil_enabled");
    if (gil) {
        PyObject *on = PyObject_CallNoArgs(gil);
        int enabled = on ? PyObject_IsTrue(on) : -1;
        Py_XDECREF(on);
        if (enabled == 0)
            PyErr_SetString(PyExc_ImportError, "_constellation needs the GIL (an abi3t build is separate)");
        if (enabled != 1) return -1;
    }
    if (cn_abi_version() != BINDING_ABI) {
        PyErr_Format(PyExc_ImportError, "_constellation: engine ABI %u.%u, this extension needs %u.%u",
                     cn_abi_version() >> 16, cn_abi_version() & 0xffffu, BINDING_ABI >> 16, BINDING_ABI & 0xffffu);
        return -1;
    }
    static const struct {
        const char *attr, *name;
        PyMethodDef *methods;
    } types[] = {
        {"Database", "_constellation.Database", db_methods},
        {"Connection", "_constellation.Connection", conn_methods},
        {"Statement", "_constellation.Statement", stmt_methods},
        {"Result", "_constellation.Result", result_methods},
        {"Batch", "_constellation.Batch", batch_methods},
        {"ValueReader", "_constellation.ValueReader", reader_methods},
        {"ValueWriter", "_constellation.ValueWriter", writer_methods},
        {"Lob", "_constellation.Lob", lob_methods},
    };
    for (size_t i = 0; i < sizeof types / sizeof types[0]; i++) {
        PyObject *t = type_new(types[i].name, types[i].methods);
        int added = t ? PyModule_AddObjectRef(m, types[i].attr, t) : -1;
        Py_XDECREF(t);
        if (added < 0) return -1;
    }
    return PyModule_AddIntConstant(m, "ABI", BINDING_ABI);
}

static PyMethodDef module_methods[] = {
    M("abi_version", m_abi_version, METH_NOARGS),
    M("version", m_version, METH_NOARGS),
    M("_init", m_init, METH_VARARGS),
    M("_mark_forked", m_mark_forked, METH_NOARGS),
    M("_open", m_open, METH_VARARGS),
    M_END,
};

static PyModuleDef_Slot module_slots[] = {{Py_mod_exec, (void *)module_exec}, {0, nullptr}};

static PyModuleDef module_def = {
    PyModuleDef_HEAD_INIT, "_constellation", nullptr, 0, module_methods, module_slots, nullptr, nullptr, nullptr,
};

PyMODINIT_FUNC PyInit__constellation(void);
PyMODINIT_FUNC PyInit__constellation(void)
{
    return PyModuleDef_Init(&module_def);
}
