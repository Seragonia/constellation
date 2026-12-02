package io.constellation;

import java.lang.ref.Reference;
import java.util.LinkedHashMap;
import java.util.Map;

/** A connection: one call at a time; cancel() and Thread.interrupt() stop the call that is running. */
public final class Connection extends Handle {
    public static final int READ_ONLY = 1, TEMPLATES_ONLY = 2;
    public static final int TXN_READ_ONLY = 1, TXN_SERIALIZABLE = 2;
    public static final int EXPLAIN = 1, PROFILE = 2;
    public static final int CHECK_PAGES = 1, CHECK_FULL = 2;

    Connection(long handle, Database db) { super(2, handle, db); }

    public Statement prepare(String text) { return prepare(Database.LANG_OPENCYPHER, text, 0); }

    public Statement prepare(int language, String text, int flags) {
        try {
            return new Statement(Native.prepare(handle, language, utf8(text), flags), this);
        } finally {
            Reference.reachabilityFence(this);
        }
    }

    public Statement template(String name) {
        try {
            return new Statement(Native.templatePrepare(handle, utf8(name)), this);
        } finally {
            Reference.reachabilityFence(this);
        }
    }

    /** Prepares, binds and executes; closing the result also closes its statement. */
    public Result execute(String text, Map<String, ?> params) {
        Statement st = prepare(text);
        try {
            if (params != null) for (Map.Entry<String, ?> p : params.entrySet()) st.bind(p.getKey(), p.getValue());
            Result r = st.execute();
            r.ownsStatement = true;
            return r;
        } catch (RuntimeException e) {
            st.close();
            throw e;
        }
    }

    public Result execute(String text) { return execute(text, null); }

    public void begin() { begin(0); }

    public void begin(int flags) {
        try {
            Native.begin(handle, flags);
        } finally {
            Reference.reachabilityFence(this);
        }
    }

    /** Commits and returns the commit number. CN_COMMIT_UNKNOWN throws with token(); an interrupt never replaces
     * the outcome. */
    public long commit() {
        try {
            return Native.commit(handle);
        } finally {
            Reference.reachabilityFence(this);
        }
    }

    public void rollback() {
        try {
            Native.rollback(handle);
        } finally {
            Reference.reachabilityFence(this);
        }
    }

    public CommitToken transactionToken() {
        try {
            return new CommitToken(Native.txnToken(handle));
        } finally {
            Reference.reachabilityFence(this);
        }
    }

    /** Cancels the call running now on this connection, from any thread. */
    public void cancel() {
        try {
            Native.cancel(handle);
        } finally {
            Reference.reachabilityFence(this);
        }
    }

    /** READ_ONLY or TEMPLATES_ONLY; restrictions accumulate and are never lifted. */
    public void restrict(int mode) {
        try {
            Native.restrict(handle, mode);
        } finally {
            Reference.reachabilityFence(this);
        }
    }

    public Map<String, Long> progress() {
        try {
            long[] v = Native.progress(handle);
            String[] names = {"state", "rows", "pagesRead", "tempBytesWritten", "elapsedUs", "unitsDone",
                    "unitsTotal", "cancelPending"};
            Map<String, Long> out = new LinkedHashMap<>();
            for (int i = 0; i < names.length; i++) out.put(names[i], v[i]);
            return out;
        } finally {
            Reference.reachabilityFence(this);
        }
    }

    private Result catalog(int which, int arg) {
        try {
            return new Result(Native.catalog(handle, which, arg), this);
        } finally {
            Reference.reachabilityFence(this);
        }
    }

    /** Rows (severity, kind, page, keyspace, detail). */
    public Result check(int level) { return catalog(0, level); }

    /** Rows (kind, name, text) of a language's grammar and catalog. */
    public Result grammar(int language) { return catalog(1, language); }

    /** Rows (name, language, text). */
    public Result templates() { return catalog(2, 0); }
}
