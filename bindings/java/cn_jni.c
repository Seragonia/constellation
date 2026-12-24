/* JNI glue of the Java binding: only argument conversion, calls into constellation.h and error translation. Every
 * entry returns immediately when an exception is pending, and creates its own exception after the engine call has
 * returned. */
#include "cn_handle.h"
#include "cn_record.h"
#include "constellation.h"
#include "constellation_arrow.h"

#include <jni.h>
#include <stdlib.h>
#include <string.h>

/* JNI entry points are discovered at run time by name; jni.h cannot declare them. */
#pragma clang diagnostic ignored "-Wmissing-prototypes"

static JavaVM *g_vm;
static jclass g_exception, g_thread, g_bytes_class;
static jmethodID g_exception_init, g_current_thread, g_is_interrupted, g_stream_read, g_stream_write, g_stream_finish;

#define ENTRY(fail_value)                                                                                              \
    if ((*env)->ExceptionCheck(env)) return fail_value

static jbyteArray new_bytes(JNIEnv *env, const void *p, uint64_t n)
{
    if (n > INT32_MAX) return nullptr;
    jbyteArray a = (*env)->NewByteArray(env, (jsize)n);
    if (a && n) (*env)->SetByteArrayRegion(env, a, 0, (jsize)n, p);
    return a;
}

static jbyteArray new_cstring(JNIEnv *env, const char *s)
{
    return new_bytes(env, s, s ? strlen(s) : 0);
}

/* Throws ConstellationException for status s; e may be null when the call has no cn_error. Returns true if an exception
 * was thrown. */
static bool throw_status(JNIEnv *env, cn_status s, const cn_error *e)
{
    if (s == CN_OK || (*env)->ExceptionCheck(env)) return s != CN_OK;
    char name[65];
    uint32_t n = 0;
    jbyteArray lang = nullptr, message = nullptr, jname = nullptr, token = nullptr;
    jobjectArray suggestions = (*env)->NewObjectArray(env, 0, g_bytes_class, nullptr);
    uint32_t detail = 0, phase = 0, kind = 0, retryable = 0;
    uint64_t position = UINT64_MAX;
    if (e && cn_error_code(e) == s) {
        detail = cn_error_detail(e);
        phase = cn_error_phase(e);
        position = cn_error_position(e);
        retryable = cn_error_retryable(e);
        kind = cn_error_kind(e);
        lang = new_cstring(env, cn_error_language_code(e));
        message = new_cstring(env, cn_error_message(e));
        if (cn_error_name(e, name, sizeof name - 1, &n) == CN_OK) jname = new_bytes(env, name, n);
        uint32_t count = 0;
        char buf[256];
        while (cn_error_suggestion(e, count, buf, sizeof buf, &n) == CN_OK) count++;
        suggestions = (*env)->NewObjectArray(env, (jsize)count, g_bytes_class, nullptr);
        for (uint32_t i = 0; suggestions && i < count; i++) {
            if (cn_error_suggestion(e, i, buf, sizeof buf, &n) != CN_OK) break;
            jbyteArray one = new_bytes(env, buf, n);
            (*env)->SetObjectArrayElement(env, suggestions, (jsize)i, one);
            (*env)->DeleteLocalRef(env, one);
        }
        uint8_t raw[32];
        if (cn_error_token(e, raw) == CN_OK) token = new_bytes(env, raw, 32);
    }
    jclass cls = (*env)->ExceptionCheck(env) ? nullptr : (*env)->NewLocalRef(env, g_exception);
    if (!cls) return true;
    jobject ex = (*env)->NewObject(env, cls, g_exception_init, (jint)s, (jint)detail, (jint)phase, (jlong)position,
                                   (jboolean)(retryable != 0), lang, message, (jint)kind, jname, suggestions, token);
    if (ex) (*env)->Throw(env, ex);
    return true;
}

struct jbytes {
    jbyteArray array;
    jbyte *p;
    uint64_t n;
};

static bool bytes_get(JNIEnv *env, jbyteArray a, struct jbytes *b)
{
    *b = (struct jbytes){a, nullptr, 0};
    if (!a) return true;
    b->n = (uint64_t)(*env)->GetArrayLength(env, a);
    b->p = (*env)->GetByteArrayElements(env, a, nullptr);
    return b->p != nullptr;
}

static void bytes_put(JNIEnv *env, struct jbytes *b)
{
    if (b->p) (*env)->ReleaseByteArrayElements(env, b->array, b->p, JNI_ABORT);
    b->p = nullptr;
}

static jlongArray new_longs(JNIEnv *env, const uint64_t *v, jsize n)
{
    jlongArray a = (*env)->NewLongArray(env, n);
    if (a) (*env)->SetLongArrayRegion(env, a, 0, n, (const jlong *)v);
    return a;
}

/* The interrupt poll, called on the Java thread that is parked inside a call. Thread.isInterrupted() never clears the
 * flag. */
static uint32_t interrupt_poll(void *ctx)
{
    (void)ctx;
    JNIEnv *env = nullptr;
    if ((*g_vm)->GetEnv(g_vm, (void **)&env, JNI_VERSION_1_8) != JNI_OK || (*env)->ExceptionCheck(env)) return 0;
    jobject t = (*env)->CallStaticObjectMethod(env, g_thread, g_current_thread);
    jboolean interrupted = JNI_FALSE;
    if (!(*env)->ExceptionCheck(env)) interrupted = (*env)->CallBooleanMethod(env, t, g_is_interrupted);
    if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
    (*env)->DeleteLocalRef(env, t);
    return interrupted;
}

JNIEXPORT jint JNICALL JNI_OnLoad(JavaVM *vm, void *reserved)
{
    (void)reserved;
    JNIEnv *env = nullptr;
    if ((*vm)->GetEnv(vm, (void **)&env, JNI_VERSION_1_8) != JNI_OK) return JNI_ERR;
    g_vm = vm;
    const char *names[] = {"io/constellation/ConstellationException", "java/lang/Thread", "[B"};
    jclass *slots[] = {&g_exception, &g_thread, &g_bytes_class};
    for (int i = 0; i < 3; i++) {
        jclass local = (*env)->FindClass(env, names[i]);
        if (!local) return JNI_ERR;
        /* A strong reference to one of the binding's own classes would keep its class loader, and so this library,
         * loaded forever. */
        *slots[i] = i == 0 ? (*env)->NewWeakGlobalRef(env, local) : (*env)->NewGlobalRef(env, local);
        (*env)->DeleteLocalRef(env, local);
    }
    jclass stream = (*env)->FindClass(env, "io/constellation/HostStream");
    if (!stream) return JNI_ERR;
    g_exception_init = (*env)->GetMethodID(env, g_exception, "<init>", "(IIIJZ[B[BI[B[[B[B)V");
    g_current_thread = (*env)->GetStaticMethodID(env, g_thread, "currentThread", "()Ljava/lang/Thread;");
    g_is_interrupted = (*env)->GetMethodID(env, g_thread, "isInterrupted", "()Z");
    g_stream_read = (*env)->GetMethodID(env, stream, "read", "([B)I");
    g_stream_write = (*env)->GetMethodID(env, stream, "write", "([B)Z");
    g_stream_finish = (*env)->GetMethodID(env, stream, "finish", "(Z)Z");
    (*env)->DeleteLocalRef(env, stream);
    return (*env)->ExceptionCheck(env) ? JNI_ERR : JNI_VERSION_1_8;
}

JNIEXPORT void JNICALL JNI_OnUnload(JavaVM *vm, void *reserved)
{
    (void)reserved;
    JNIEnv *env = nullptr;
    if ((*vm)->GetEnv(vm, (void **)&env, JNI_VERSION_1_8) != JNI_OK) return;
    (*env)->DeleteWeakGlobalRef(env, g_exception);
    (*env)->DeleteGlobalRef(env, g_thread);
    (*env)->DeleteGlobalRef(env, g_bytes_class);
}

#define FN(ret, name) JNIEXPORT ret JNICALL Java_io_constellation_Native_##name

/* Version */
FN(jint, abiVersion)(JNIEnv *env, jclass c)
{
    (void)env;
    (void)c;
    return (jint)cn_abi_version();
}

FN(jbyteArray, versionString)(JNIEnv *env, jclass c)
{
    (void)c;
    ENTRY(nullptr);
    return new_cstring(env, cn_version_string());
}

/* Database. opts: flags, memory_limit, threads, temp_max_bytes, max_file_bytes, log_bytes, accept_log_loss_block,
 * page_size, file_access, busy_timeout_ms, max_snapshot_age_ms, max_txn_age_ms, durability. */
FN(jlong, open)(JNIEnv *env, jclass c, jbyteArray path, jbyteArray temp_dir, jlongArray opts)
{
    (void)c;
    ENTRY(0);
    jlong o[13];
    if ((*env)->GetArrayLength(env, opts) != 13) return throw_status(env, CN_ERR_ARGUMENT, nullptr), 0;
    (*env)->GetLongArrayRegion(env, opts, 0, 13, o);
    struct jbytes p, t;
    if (!bytes_get(env, path, &p)) return 0;
    if (!bytes_get(env, temp_dir, &t)) return bytes_put(env, &p), 0;
    cn_open_options options = {
        .struct_size = sizeof options,
        .flags = (uint32_t)o[0],
        .memory_limit = (uint64_t)o[1],
        .threads = (uint32_t)o[2],
        .limit_scope = CN_LIMIT_ENGINE,
        .temp_dir = (const char *)t.p,
        .temp_dir_len = t.n,
        .temp_max_bytes = (uint64_t)o[3],
        .max_file_bytes = (uint64_t)o[4],
        .log_bytes = (uint64_t)o[5],
        .accept_log_loss_block = (uint64_t)o[6],
        .page_size = (uint32_t)o[7],
        .file_access = (uint32_t)o[8],
        .busy_timeout_ms = (uint32_t)o[9],
        .max_snapshot_age_ms = (uint32_t)o[10],
        .max_txn_age_ms = (uint32_t)o[11],
        .durability = (uint32_t)o[12],
    };
    cn_db db;
    cn_error e;
    cn_status s = cn_open((const char *)p.p, p.n, &options, &db, &e);
    bytes_put(env, &p);
    bytes_put(env, &t);
    return throw_status(env, s, &e) ? 0 : (jlong)db.v;
}

FN(void, close)(JNIEnv *env, jclass c, jint kind, jlong h)
{
    (void)env;
    (void)c;
    (void)cn_handle_close((uint32_t)kind, (uint64_t)h);
}

/* which: 0 memory statistics, 1 health, 2 recovery information. Returns the struct as longs, starting after
 * struct_size. */
FN(jlongArray, stats)(JNIEnv *env, jclass c, jint which, jlong h)
{
    (void)c;
    ENTRY(nullptr);
    cn_db db = {(uint64_t)h};
    uint64_t out[32] = {0};
    cn_status s;
    jsize n;
    if (which == 0) {
        struct cn_memory_stats m = {.struct_size = sizeof m};
        s = cn_memory_stats(db, &m);
        uint64_t v[] = {
            m.scope,         m.limit,           m.arena_bytes,        m.arena_committed,        m.engine_peak,
            m.image_bytes,   m.stack_bytes,     m.cache_bytes,        m.result_bytes,           m.statement_bytes,
            m.reserve_bytes, m.commit_failures, m.admissions_waiting, m.process_private_bytes,  m.process_peak_bytes,
            m.temp_bytes,    m.temp_max_bytes,  m.oldest_view_age_ms, m.oldest_view_held_bytes, m.oldest_txn_age_ms,
            m.durable_pins};
        n = (jsize)(sizeof v / sizeof v[0]);
        memcpy(out, v, sizeof v);
    } else if (which == 1) {
        struct cn_db_health m = {.struct_size = sizeof m};
        s = cn_db_health(db, &m);
        uint64_t v[] = {m.halted, m.check_state, m.check_problems, m.corruption_page};
        n = 4;
        memcpy(out, v, sizeof v);
    } else {
        cn_recovery_info m = {.struct_size = sizeof m};
        s = cn_db_recovery_info(db, &m);
        uint64_t v[] = {m.slot_used,         m.batches,           m.txns,
                        m.tail_blocks,       m.unreadable_blocks, m.dropped_from_block,
                        m.corruption_page,   m.slots_repaired,    m.repair_pending,
                        m.lost_acknowledged, m.log_ignored};
        n = 11;
        memcpy(out, v, sizeof v);
    }
    return throw_status(env, s, nullptr) ? nullptr : new_longs(env, out, n);
}

FN(jintArray, openHandles)(JNIEnv *env, jclass c, jlong h)
{
    (void)c;
    ENTRY(nullptr);
    uint32_t counts[CN_KINDS];
    if (throw_status(env, cn_db_open_handles((cn_db){(uint64_t)h}, counts, CN_KINDS), nullptr)) return nullptr;
    jintArray a = (*env)->NewIntArray(env, CN_KINDS);
    if (a) (*env)->SetIntArrayRegion(env, a, 0, CN_KINDS, (const jint *)counts);
    return a;
}

FN(void, grant)(JNIEnv *env, jclass c, jlong h, jbyteArray dir, jint rights)
{
    (void)c;
    ENTRY();
    struct jbytes d;
    if (!bytes_get(env, dir, &d)) return;
    cn_error e;
    cn_status s = cn_fs_grant((cn_db){(uint64_t)h}, (const char *)d.p, d.n, (uint32_t)rights, &e);
    bytes_put(env, &d);
    throw_status(env, s, &e);
}

FN(void, revokeAll)(JNIEnv *env, jclass c, jlong h)
{
    (void)c;
    ENTRY();
    throw_status(env, cn_fs_revoke_all((cn_db){(uint64_t)h}), nullptr);
}

FN(jlongArray, commitOutcome)(JNIEnv *env, jclass c, jlong h, jbyteArray token)
{
    (void)c;
    ENTRY(nullptr);
    uint8_t raw[32];
    if ((*env)->GetArrayLength(env, token) != 32) return throw_status(env, CN_ERR_ARGUMENT, nullptr), nullptr;
    (*env)->GetByteArrayRegion(env, token, 0, 32, (jbyte *)raw);
    uint32_t outcome = 0;
    uint64_t csn = 0;
    cn_error e;
    cn_status s = cn_commit_outcome((cn_db){(uint64_t)h}, raw, &outcome, &csn, &e);
    uint64_t out[2] = {outcome, csn};
    return throw_status(env, s, &e) ? nullptr : new_longs(env, out, 2);
}

/* Events as 11 longs each (version, kind, outcome, source, exec_id, time_ns, then the counters),
 * followed by the lost count. */
FN(jlongArray, readEvents)(JNIEnv *env, jclass c, jlong h, jint cap)
{
    (void)c;
    ENTRY(nullptr);
    cn_event ev[16];
    uint32_t n = 0;
    uint64_t lost = 0, out[16 * 11 + 1];
    uint32_t want = cap > 0 && cap < 16 ? (uint32_t)cap : 16;
    if (throw_status(env, cn_events_read((cn_db){(uint64_t)h}, ev, want, &n, &lost), nullptr)) return nullptr;
    for (uint32_t i = 0; i < n; i++) {
        uint64_t *o = &out[i * 11];
        o[0] = ev[i].version;
        o[1] = ev[i].kind;
        o[2] = ev[i].outcome;
        o[3] = ev[i].source;
        o[4] = ev[i].exec_id;
        o[5] = ev[i].time_ns;
        memcpy(&o[6], ev[i].counters, sizeof ev[i].counters);
    }
    out[n * 11] = lost;
    return new_longs(env, out, (jsize)(n * 11 + 1));
}

FN(void, addTemplate)(JNIEnv *env, jclass c, jlong h, jbyteArray name, jint lang, jbyteArray text)
{
    (void)c;
    ENTRY();
    struct jbytes n, t;
    if (!bytes_get(env, name, &n)) return;
    if (!bytes_get(env, text, &t)) {
        bytes_put(env, &n);
        return;
    }
    cn_error e;
    cn_status s =
        cn_template_add((cn_db){(uint64_t)h}, (const char *)n.p, n.n, (uint32_t)lang, (const char *)t.p, t.n, &e);
    bytes_put(env, &n);
    bytes_put(env, &t);
    throw_status(env, s, &e);
}

/* Connections */
FN(jlong, connect)(JNIEnv *env, jclass c, jlong h)
{
    (void)c;
    ENTRY(0);
    cn_conn conn;
    cn_error e;
    if (throw_status(env, cn_connect((cn_db){(uint64_t)h}, &conn, &e), &e)) return 0;
    cn_status s = cn_conn_set_interrupt(conn, 100, interrupt_poll, nullptr);
    if (s != CN_OK) {
        (void)cn_disconnect(conn);
        return throw_status(env, s, nullptr), 0;
    }
    return (jlong)conn.v;
}

FN(void, cancel)(JNIEnv *env, jclass c, jlong h)
{
    (void)c;
    ENTRY();
    throw_status(env, cn_cancel((cn_conn){(uint64_t)h}), nullptr);
}

FN(void, restrict)(JNIEnv *env, jclass c, jlong h, jint mode)
{
    (void)c;
    ENTRY();
    throw_status(env, cn_conn_restrict((cn_conn){(uint64_t)h}, (uint32_t)mode), nullptr);
}

FN(jlongArray, progress)(JNIEnv *env, jclass c, jlong h)
{
    (void)c;
    ENTRY(nullptr);
    struct cn_progress p = {.struct_size = sizeof p};
    if (throw_status(env, cn_progress((cn_conn){(uint64_t)h}, &p), nullptr)) return nullptr;
    uint64_t out[] = {p.state,      p.rows,       p.pages_read,  p.temp_bytes_written,
                      p.elapsed_us, p.units_done, p.units_total, p.cancel_pending};
    return new_longs(env, out, 8);
}

FN(jlong, prepare)(JNIEnv *env, jclass c, jlong h, jint lang, jbyteArray text, jint flags)
{
    (void)c;
    ENTRY(0);
    struct jbytes t;
    if (!bytes_get(env, text, &t)) return 0;
    cn_stmt st;
    cn_error e;
    cn_status s = cn_prepare((cn_conn){(uint64_t)h}, (uint32_t)lang, (const char *)t.p, t.n, (uint32_t)flags, &st, &e);
    bytes_put(env, &t);
    return throw_status(env, s, &e) ? 0 : (jlong)st.v;
}

FN(jlong, templatePrepare)(JNIEnv *env, jclass c, jlong h, jbyteArray name)
{
    (void)c;
    ENTRY(0);
    struct jbytes n;
    if (!bytes_get(env, name, &n)) return 0;
    cn_stmt st;
    cn_error e;
    cn_status s = cn_template_prepare((cn_conn){(uint64_t)h}, (const char *)n.p, n.n, &st, &e);
    bytes_put(env, &n);
    return throw_status(env, s, &e) ? 0 : (jlong)st.v;
}

/* which: 0 cn_check(level arg), 1 cn_grammar_export(lang arg), 2 cn_template_list. */
FN(jlong, catalog)(JNIEnv *env, jclass c, jlong h, jint which, jint arg)
{
    (void)c;
    ENTRY(0);
    cn_conn conn = {(uint64_t)h};
    cn_result r;
    cn_error e;
    cn_status s = which == 0   ? cn_check(conn, (uint32_t)arg, &r, &e)
                  : which == 1 ? cn_grammar_export(conn, (uint32_t)arg, &r, &e)
                               : cn_template_list(conn, &r, &e);
    return throw_status(env, s, &e) ? 0 : (jlong)r.v;
}

FN(void, begin)(JNIEnv *env, jclass c, jlong h, jint flags)
{
    (void)c;
    ENTRY();
    cn_error e;
    throw_status(env, cn_begin((cn_conn){(uint64_t)h}, (uint32_t)flags, &e), &e);
}

FN(jlong, commit)(JNIEnv *env, jclass c, jlong h)
{
    (void)c;
    ENTRY(0);
    cn_commit_info info = {.struct_size = sizeof info};
    cn_error e;
    return throw_status(env, cn_commit((cn_conn){(uint64_t)h}, &info, &e), &e) ? 0 : (jlong)info.csn;
}

FN(void, rollback)(JNIEnv *env, jclass c, jlong h)
{
    (void)c;
    ENTRY();
    throw_status(env, cn_rollback((cn_conn){(uint64_t)h}), nullptr);
}

FN(jbyteArray, txnToken)(JNIEnv *env, jclass c, jlong h)
{
    (void)c;
    ENTRY(nullptr);
    uint8_t token[32];
    return throw_status(env, cn_txn_token((cn_conn){(uint64_t)h}, token), nullptr) ? nullptr
                                                                                   : new_bytes(env, token, 32);
}

/* Statements */
FN(jobjectArray, paramNames)(JNIEnv *env, jclass c, jlong h)
{
    (void)c;
    ENTRY(nullptr);
    cn_stmt st = {(uint64_t)h};
    uint32_t count = 0;
    if (throw_status(env, cn_stmt_param_count(st, &count), nullptr)) return nullptr;
    jobjectArray out = (*env)->NewObjectArray(env, (jsize)count, g_bytes_class, nullptr);
    for (uint32_t i = 0; out && i < count; i++) {
        char buf[256];
        uint32_t n = 0;
        uint64_t len = 0;
        if (throw_status(env, cn_stmt_param_name(st, i, 0, buf, sizeof buf, &n, &len), nullptr)) return nullptr;
        jbyteArray name = (*env)->NewByteArray(env, (jsize)len);
        if (!name) return nullptr;
        for (uint64_t off = 0; off < len; off += n) {
            if (throw_status(env, cn_stmt_param_name(st, i, off, buf, sizeof buf, &n, &len), nullptr) || n == 0)
                return nullptr;
            (*env)->SetByteArrayRegion(env, name, (jsize)off, (jsize)n, (const jbyte *)buf);
        }
        (*env)->SetObjectArrayElement(env, out, (jsize)i, name);
        (*env)->DeleteLocalRef(env, name);
    }
    return out;
}

FN(void, setOption)(JNIEnv *env, jclass c, jlong h, jint option, jlong value)
{
    (void)c;
    ENTRY();
    throw_status(env, cn_stmt_set_u64((cn_stmt){(uint64_t)h}, (uint32_t)option, (uint64_t)value), nullptr);
}

FN(void, setTextOption)(JNIEnv *env, jclass c, jlong h, jint option, jbyteArray value)
{
    (void)c;
    ENTRY();
    struct jbytes v;
    if (!bytes_get(env, value, &v)) return;
    cn_error e;
    cn_status s = cn_stmt_set_text((cn_stmt){(uint64_t)h}, (uint32_t)option, (const char *)v.p, v.n, &e);
    bytes_put(env, &v);
    throw_status(env, s, &e);
}

/* Decodes a record from Java. Raises CN_ERR_ARGUMENT for a malformed record. */
static bool record_get(JNIEnv *env, struct jbytes *rec, jbyteArray a, cn_value *v)
{
    if (!bytes_get(env, a, rec)) return false;
    if (cn_record_get((const uint8_t *)rec->p, rec->n, v)) return true;
    bytes_put(env, rec);
    throw_status(env, CN_ERR_ARGUMENT, nullptr);
    return false;
}

FN(void, bindRecord)(JNIEnv *env, jclass c, jlong h, jbyteArray name, jbyteArray record)
{
    (void)c;
    ENTRY();
    struct jbytes n, r;
    cn_value v;
    if (!bytes_get(env, name, &n)) return;
    if (!record_get(env, &r, record, &v)) {
        bytes_put(env, &n);
        return;
    }
    cn_status s = cn_bind_value((cn_stmt){(uint64_t)h}, (const char *)n.p, n.n, &v);
    bytes_put(env, &r);
    bytes_put(env, &n);
    throw_status(env, s, nullptr);
}

FN(void, bindText)(JNIEnv *env, jclass c, jlong h, jbyteArray name, jint type, jbyteArray text)
{
    (void)c;
    ENTRY();
    struct jbytes n, t;
    if (!bytes_get(env, name, &n)) return;
    if (!bytes_get(env, text, &t)) {
        bytes_put(env, &n);
        return;
    }
    cn_error e;
    cn_status s =
        cn_bind_text((cn_stmt){(uint64_t)h}, (const char *)n.p, n.n, (uint32_t)type, (const char *)t.p, t.n, &e);
    bytes_put(env, &n);
    bytes_put(env, &t);
    throw_status(env, s, &e);
}

FN(jlong, bindWriter)(JNIEnv *env, jclass c, jlong h, jbyteArray name)
{
    (void)c;
    ENTRY(0);
    struct jbytes n;
    if (!bytes_get(env, name, &n)) return 0;
    cn_value_writer w;
    cn_status s = cn_bind_value_begin((cn_stmt){(uint64_t)h}, (const char *)n.p, n.n, &w);
    bytes_put(env, &n);
    return throw_status(env, s, nullptr) ? 0 : (jlong)w.v;
}

FN(void, writerScalar)(JNIEnv *env, jclass c, jlong h, jbyteArray record)
{
    (void)c;
    ENTRY();
    struct jbytes r;
    cn_value v;
    if (!record_get(env, &r, record, &v)) return;
    cn_status s = cn_value_writer_scalar((cn_value_writer){(uint64_t)h}, &v);
    bytes_put(env, &r);
    throw_status(env, s, nullptr);
}

FN(void, writerScalars)(JNIEnv *env, jclass c, jlong h, jbyteArray records, jint len)
{
    (void)c;
    ENTRY();
    struct jbytes r;
    if (!bytes_get(env, records, &r)) return;
    cn_value v[64];
    const uint32_t cap = sizeof v / sizeof v[0];
    cn_status s = len < 0 || (uint64_t)len > r.n ? CN_ERR_ARGUMENT : CN_OK;
    struct cn_rec_in in = {(const uint8_t *)r.p, (const uint8_t *)r.p + (s == CN_OK ? len : 0), true};
    while (s == CN_OK && in.p < in.end) {
        uint32_t n = 0;
        for (; n < cap && s == CN_OK && in.p < in.end; n++) {
            const uint64_t size = cn_rec_get(&in, 4);
            const uint8_t *record = cn_rec_get_bytes(&in, size);
            if (record == nullptr || !cn_record_get(record, size, &v[n])) s = CN_ERR_ARGUMENT;
        }
        if (s == CN_OK) s = cn_value_writer_scalars((cn_value_writer){(uint64_t)h}, v, n);
    }
    bytes_put(env, &r);
    throw_status(env, s, nullptr);
}

FN(void, writerBytes)(JNIEnv *env, jclass c, jlong h, jbyteArray buf, jint off, jint len)
{
    (void)c;
    ENTRY();
    struct jbytes b;
    if (off < 0 || len < 0 || off > (*env)->GetArrayLength(env, buf) - len) {
        throw_status(env, CN_ERR_ARGUMENT, nullptr);
        return;
    }
    if (!bytes_get(env, buf, &b)) return;
    cn_status s = cn_value_writer_bytes((cn_value_writer){(uint64_t)h}, b.p + off, (uint32_t)len);
    bytes_put(env, &b);
    throw_status(env, s, nullptr);
}

/* A large string or bytes scalar of the declared length, sent with writerBytes. A length of -1 (UINT64_MAX) means that
 * writerEnd ends it. */
FN(void, writerLarge)(JNIEnv *env, jclass c, jlong h, jint type, jlong length)
{
    (void)c;
    ENTRY();
    cn_value v = {.type = (uint32_t)type, .flags = CN_VALUE_LARGE, .u.bytes.len = (uint64_t)length};
    throw_status(env, cn_value_writer_scalar((cn_value_writer){(uint64_t)h}, &v), nullptr);
}

FN(void, writerBegin)(JNIEnv *env, jclass c, jlong h, jint event)
{
    (void)c;
    ENTRY();
    throw_status(env, cn_value_writer_begin((cn_value_writer){(uint64_t)h}, (cn_value_event)event), nullptr);
}

FN(void, writerEnd)(JNIEnv *env, jclass c, jlong h)
{
    (void)c;
    ENTRY();
    throw_status(env, cn_value_writer_end((cn_value_writer){(uint64_t)h}), nullptr);
}

/* Host streams: ctx is a global reference to a HostStream, which catches the exceptions of the Java stream itself. The
 * callbacks run on the calling Java thread, inside cn_execute or cn_result_next. */
static JNIEnv *callback_env(void)
{
    JNIEnv *env = nullptr;
    return (*g_vm)->GetEnv(g_vm, (void **)&env, JNI_VERSION_1_8) == JNI_OK && !(*env)->ExceptionCheck(env) ? env
                                                                                                           : nullptr;
}

static cn_status source_read(void *ctx, uint8_t *dst, uint32_t cap, uint32_t *n)
{
    *n = 0;
    JNIEnv *env = callback_env();
    if (!env) return CN_ERR_IO;
    jsize want = cap < 65536 ? (jsize)cap : 65536;
    jbyteArray buf = (*env)->NewByteArray(env, want);
    jint got = buf ? (*env)->CallIntMethod(env, (jobject)ctx, g_stream_read, buf) : -1;
    if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env), got = -1;
    if (got > 0 && got <= want) (*env)->GetByteArrayRegion(env, buf, 0, got, (jbyte *)dst);
    (*env)->DeleteLocalRef(env, buf);
    if (got < 0 || got > want) return CN_ERR_IO;
    *n = (uint32_t)got;
    return CN_OK;
}

static cn_status sink_write(void *ctx, const uint8_t *src, uint32_t n)
{
    JNIEnv *env = callback_env();
    if (!env) return CN_ERR_IO;
    jbyteArray buf = new_bytes(env, src, n);
    jboolean ok = buf ? (*env)->CallBooleanMethod(env, (jobject)ctx, g_stream_write, buf) : JNI_FALSE;
    if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env), ok = JNI_FALSE;
    (*env)->DeleteLocalRef(env, buf);
    return ok ? CN_OK : CN_ERR_IO;
}

static cn_status sink_finish(void *ctx, uint32_t commit)
{
    JNIEnv *env = callback_env();
    if (!env) return CN_ERR_IO;
    jboolean ok = (*env)->CallBooleanMethod(env, (jobject)ctx, g_stream_finish, (jboolean)(commit != 0));
    if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env), ok = JNI_FALSE;
    return ok ? CN_OK : CN_ERR_IO;
}

/* Returns the global reference, which StreamRefs gives back (releaseRef) once nothing can call the stream. */
FN(jlong, bindStream)(JNIEnv *env, jclass c, jlong h, jbyteArray name, jobject stream, jboolean sink)
{
    (void)c;
    ENTRY(0);
    struct jbytes n;
    if (!bytes_get(env, name, &n)) return 0;
    jobject ref = (*env)->NewGlobalRef(env, stream);
    cn_status s;
    if (sink) {
        cn_sink k = {.struct_size = sizeof k, .write = sink_write, .finish = sink_finish, .ctx = ref};
        s = cn_bind_sink((cn_stmt){(uint64_t)h}, (const char *)n.p, n.n, &k);
    } else {
        cn_source src = {.struct_size = sizeof src, .read = source_read, .ctx = ref};
        s = cn_bind_source((cn_stmt){(uint64_t)h}, (const char *)n.p, n.n, &src);
    }
    bytes_put(env, &n);
    if (throw_status(env, s, nullptr)) {
        (*env)->DeleteGlobalRef(env, ref);
        return 0;
    }
    return (jlong)(intptr_t)ref;
}

FN(void, releaseRef)(JNIEnv *env, jclass c, jlong ref)
{
    (void)c;
    if (ref) (*env)->DeleteGlobalRef(env, (jobject)(intptr_t)ref);
}

FN(jlong, execute)(JNIEnv *env, jclass c, jlong h)
{
    (void)c;
    ENTRY(0);
    cn_result r;
    cn_error e;
    return throw_status(env, cn_execute((cn_stmt){(uint64_t)h}, &r, &e), &e) ? 0 : (jlong)r.v;
}

/* Results */
FN(jobjectArray, columnNames)(JNIEnv *env, jclass c, jlong h)
{
    (void)c;
    ENTRY(nullptr);
    cn_result r = {(uint64_t)h};
    uint32_t count = 0;
    if (throw_status(env, cn_result_column_count(r, &count), nullptr)) return nullptr;
    jobjectArray out = (*env)->NewObjectArray(env, (jsize)count, g_bytes_class, nullptr);
    for (uint32_t i = 0; out && i < count; i++) {
        uint64_t len = 0;
        uint32_t type = 0, n = 0;
        if (throw_status(env, cn_result_column(r, i, &len, &type), nullptr)) return nullptr;
        jbyteArray name = (*env)->NewByteArray(env, (jsize)len);
        if (!name) return nullptr;
        for (uint64_t off = 0; off < len; off += n) {
            char buf[256];
            if (throw_status(env, cn_result_column_name(r, i, off, buf, sizeof buf, &n), nullptr) || n == 0)
                return nullptr;
            (*env)->SetByteArrayRegion(env, name, (jsize)off, (jsize)n, (const jbyte *)buf);
        }
        (*env)->SetObjectArrayElement(env, out, (jsize)i, name);
        (*env)->DeleteLocalRef(env, name);
    }
    return out;
}

FN(jintArray, columnTypes)(JNIEnv *env, jclass c, jlong h)
{
    (void)c;
    ENTRY(nullptr);
    cn_result r = {(uint64_t)h};
    uint32_t count = 0;
    if (throw_status(env, cn_result_column_count(r, &count), nullptr)) return nullptr;
    jintArray out = (*env)->NewIntArray(env, (jsize)count);
    for (uint32_t i = 0; out && i < count; i++) {
        uint64_t len = 0;
        uint32_t type = 0;
        if (throw_status(env, cn_result_column(r, i, &len, &type), nullptr)) return nullptr;
        (*env)->SetIntArrayRegion(env, out, (jsize)i, 1, (const jint *)&type);
    }
    return out;
}

/* The next batch; 0 at the end. */
FN(jlong, next)(JNIEnv *env, jclass c, jlong h)
{
    (void)c;
    ENTRY(0);
    cn_batch b;
    cn_error e;
    cn_status s = cn_result_next((cn_result){(uint64_t)h}, &b, &e);
    return s == CN_EOF || throw_status(env, s, &e) ? 0 : (jlong)b.v;
}

FN(jlongArray, summary)(JNIEnv *env, jclass c, jlong h)
{
    (void)c;
    ENTRY(nullptr);
    cn_summary m = {.struct_size = sizeof m};
    if (throw_status(env, cn_result_summary((cn_result){(uint64_t)h}, &m), nullptr)) return nullptr;
    uint64_t out[] = {m.rows,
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
    return new_longs(env, out, 14);
}

static void *host_alloc(void *ctx, uint64_t bytes)
{
    (void)ctx;
    return bytes <= SIZE_MAX ? malloc((size_t)bytes) : nullptr;
}

static void host_free(void *ctx, void *p, uint64_t bytes)
{
    (void)ctx;
    (void)bytes;
    free(p);
}

static const cn_arrow_allocator g_host_allocator = {host_alloc, host_free, nullptr};

FN(void, arrowStream)(JNIEnv *env, jclass c, jlong h, jlong address, jint large_values)
{
    (void)c;
    ENTRY();
    if (!address) {
        throw_status(env, CN_ERR_ARGUMENT, nullptr);
        return;
    }
    cn_arrow_options o = {.struct_size = sizeof o,
                          .large_values = (uint32_t)large_values,
                          .allocator = large_values == CN_ARROW_HOST ? &g_host_allocator : nullptr};
    cn_error e;
    throw_status(env,
                 cn_result_arrow_stream((cn_result){(uint64_t)h}, &o, (struct ArrowArrayStream *)(intptr_t)address, &e),
                 &e);
}

/* Batches */
FN(jint, rows)(JNIEnv *env, jclass c, jlong h)
{
    (void)c;
    ENTRY(0);
    uint32_t n = 0;
    return throw_status(env, cn_batch_rows((cn_batch){(uint64_t)h}, &n), nullptr) ? 0 : (jint)n;
}

static jbyteArray record_new(JNIEnv *env, uint32_t event, const cn_value *v, bool with_value)
{
    struct cn_rec_out o = {nullptr, 4};
    if (with_value && !cn_record_put(v, &o)) return throw_status(env, CN_ERR_INTERNAL, nullptr), nullptr;
    if (o.n > INT32_MAX) return throw_status(env, CN_ERR_TYPE_UNREPRESENTABLE, nullptr), nullptr;
    jbyteArray a = (*env)->NewByteArray(env, (jsize)o.n);
    jbyte *p = a ? (*env)->GetByteArrayElements(env, a, nullptr) : nullptr;
    if (!p) return nullptr;
    o = (struct cn_rec_out){(uint8_t *)p, 0};
    cn_rec_put(&o, event, 4);
    if (with_value) (void)cn_record_put(v, &o);
    (*env)->ReleaseByteArrayElements(env, a, p, 0);
    return a;
}

/* A cell as [u32 0][record]. */
FN(jbyteArray, value)(JNIEnv *env, jclass c, jlong h, jint col, jint row)
{
    (void)c;
    ENTRY(nullptr);
    cn_value v;
    if (throw_status(env, cn_batch_value((cn_batch){(uint64_t)h}, (uint32_t)col, (uint32_t)row, &v), nullptr))
        return nullptr;
    return record_new(env, 0, &v, true);
}

/* kind: 0 int64 into long[], 1 double into double[], 2 bool into boolean[]. nulls[row] is set for each null. */
FN(void, column)(JNIEnv *env, jclass c, jlong h, jint kind, jint col, jarray dst, jbooleanArray nulls)
{
    (void)c;
    ENTRY();
    cn_batch b = {(uint64_t)h};
    uint32_t rows = 0;
    const void *data = nullptr;
    const uint8_t *valid = nullptr;
    if (throw_status(env, cn_batch_rows(b, &rows), nullptr)) return;
    cn_status s = kind == 0   ? cn_batch_column_int64(b, (uint32_t)col, (const int64_t **)&data, &valid)
                  : kind == 1 ? cn_batch_column_double(b, (uint32_t)col, (const double **)&data, &valid)
                              : cn_batch_column_bool(b, (uint32_t)col, (const uint8_t **)&data, &valid);
    if (throw_status(env, s, nullptr)) return;
    if ((*env)->GetArrayLength(env, dst) < (jsize)rows || (*env)->GetArrayLength(env, nulls) < (jsize)rows) {
        throw_status(env, CN_ERR_ARGUMENT, nullptr);
        return;
    }
    for (uint32_t i = 0; i < rows; i++) {
        jboolean null = !valid[i];
        (*env)->SetBooleanArrayRegion(env, nulls, (jsize)i, 1, &null);
    }
    if (kind == 0)
        (*env)->SetLongArrayRegion(env, (jlongArray)dst, 0, (jsize)rows, data);
    else if (kind == 1)
        (*env)->SetDoubleArrayRegion(env, (jdoubleArray)dst, 0, (jsize)rows, data);
    else
        (*env)->SetBooleanArrayRegion(env, (jbooleanArray)dst, 0, (jsize)rows, data);
}

FN(jlong, lobOpen)(JNIEnv *env, jclass c, jlong h, jint col, jint row)
{
    (void)c;
    ENTRY(0);
    cn_lob l;
    cn_error e;
    return throw_status(env, cn_lob_open((cn_batch){(uint64_t)h}, (uint32_t)col, (uint32_t)row, &l, &e), &e)
               ? 0
               : (jlong)l.v;
}

FN(jlong, lobSize)(JNIEnv *env, jclass c, jlong h)
{
    (void)c;
    ENTRY(0);
    uint64_t n = 0;
    return throw_status(env, cn_lob_size((cn_lob){(uint64_t)h}, &n), nullptr) ? 0 : (jlong)n;
}

FN(jint, lobRead)(JNIEnv *env, jclass c, jlong h, jlong offset, jbyteArray buf, jint off, jint len)
{
    (void)c;
    ENTRY(0);
    if (off < 0 || len < 0 || off > (*env)->GetArrayLength(env, buf) - len)
        return throw_status(env, CN_ERR_ARGUMENT, nullptr), 0;
    jbyte *p = (*env)->GetByteArrayElements(env, buf, nullptr);
    if (!p) return 0;
    uint32_t n = 0;
    cn_error e;
    cn_status s = cn_lob_read((cn_lob){(uint64_t)h}, (uint64_t)offset, p + off, (uint32_t)len, &n, &e);
    (*env)->ReleaseByteArrayElements(env, buf, p, 0);
    return throw_status(env, s, &e) ? 0 : (jint)n;
}

FN(jlong, readerOpen)(JNIEnv *env, jclass c, jlong h, jint col, jint row)
{
    (void)c;
    ENTRY(0);
    cn_value_reader r;
    cn_error e;
    cn_status s = cn_value_reader_open((cn_batch){(uint64_t)h}, (uint32_t)col, (uint32_t)row, &r, &e);
    return throw_status(env, s, &e) ? 0 : (jlong)r.v;
}

FN(jlong, elementOpen)(JNIEnv *env, jclass c, jlong h, jbyteArray element, jint part, jbyteArray key)
{
    (void)c;
    ENTRY(0);
    struct jbytes rec, k;
    cn_value v;
    if (!record_get(env, &rec, element, &v)) return 0;
    if (!bytes_get(env, key, &k)) return bytes_put(env, &rec), 0;
    cn_value_reader r;
    cn_error e;
    cn_status s = cn_element_open((cn_batch){(uint64_t)h}, &v, (uint32_t)part, (const char *)k.p, k.n, &r, &e);
    bytes_put(env, &k);
    bytes_put(env, &rec);
    return throw_status(env, s, &e) ? 0 : (jlong)r.v;
}

/* The next event as [u32 event][record if it carries a value]; null after CN_VE_END. */
FN(jbyteArray, readerNext)(JNIEnv *env, jclass c, jlong h)
{
    (void)c;
    ENTRY(nullptr);
    cn_value_event ev = 0;
    cn_value v;
    cn_error e;
    cn_status s = cn_value_reader_next((cn_value_reader){(uint64_t)h}, &ev, &v, &e);
    if (s == CN_EOF || throw_status(env, s, &e)) return nullptr;
    return record_new(env, ev, &v, v.type != 0);
}

FN(void, readerSkip)(JNIEnv *env, jclass c, jlong h)
{
    (void)c;
    ENTRY();
    throw_status(env, cn_value_reader_skip((cn_value_reader){(uint64_t)h}), nullptr);
}

FN(jlong, readerLob)(JNIEnv *env, jclass c, jlong h)
{
    (void)c;
    ENTRY(0);
    cn_lob l;
    return throw_status(env, cn_value_reader_lob((cn_value_reader){(uint64_t)h}, &l), nullptr) ? 0 : (jlong)l.v;
}
