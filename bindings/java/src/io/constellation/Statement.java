package io.constellation;

import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.lang.ref.Reference;
import java.util.ArrayList;
import java.util.List;

/** A prepared statement. Binds are copied when made; one result is open at a time. */
public final class Statement extends Handle {
    public static final int RESULT_CREDIT_BYTES = 1, PRIORITY = 2, TIMEOUT_MS = 3, EXPLAIN_GRANT_BYTES = 4;
    public static final int GRAPHQL_OPERATION = 1;

    Statement(long handle, Connection connection) { super(3, handle, connection, new StreamRefs()); }

    public List<String> parameterNames() {
        try {
            List<String> out = new ArrayList<>();
            for (byte[] n : Native.paramNames(handle)) out.add(Values.utf8(n));
            return out;
        } finally {
            Reference.reachabilityFence(this);
        }
    }

    public void setOption(int option, long value) {
        try {
            Native.setOption(handle, option, value);
        } finally {
            Reference.reachabilityFence(this);
        }
    }

    /** Sets {@link #GRAPHQL_OPERATION}: the operation to run of a GraphQL document with several, or "" for none. */
    public void setOption(int option, String value) {
        try {
            Native.setTextOption(handle, option, Values.utf8(value));
        } finally {
            Reference.reachabilityFence(this);
        }
    }

    /** Binds a Java value by its type; a List or Map goes through a ValueWriter. */
    public void bind(String name, Object value) {
        byte[] record = Values.encode(value);
        try {
            if (record == null) {
                try (ValueWriter w = bindWriter(name)) {
                    w.value(value);
                }
                return;
            }
            Native.bindRecord(handle, utf8(name), record);
        } catch (ConstellationException e) {
            throw bindFailed(e, name);
        } finally {
            Reference.reachabilityFence(this);
        }
    }

    /** The engine's bind calls return a code only, so the reason is told here. */
    private ConstellationException bindFailed(ConstellationException e, String name) {
        if (!e.name().isEmpty()) return e;
        String detail = e.getMessage().contains(": ") ? e.getMessage().substring(e.getMessage().indexOf(": ") + 2) : "";
        if (e.code() == ConstellationException.ERR_UNSUPPORTED)
            detail = "a node, relationship or path cannot be a parameter";
        else if (e.code() == ConstellationException.ERR_UNKNOWN_ZONE)
            detail = "the engine does not know the time zone of the value";
        else if (e.code() == ConstellationException.ERR_ARGUMENT && !parameterNames().contains(name))
            detail = "the statement has no such parameter";
        String message = "parameter '" + name + "'" + (detail.isEmpty() ? "" : ": " + detail);
        return new ConstellationException(e.code(), 0, 0, -1, false, null, utf8(message), 0, utf8(name), null, null);
    }

    /** Binds text parsed by the engine as the given CnType, never guessed. */
    public void bindText(String name, int type, String text) {
        try {
            Native.bindText(handle, utf8(name), type, utf8(text));
        } finally {
            Reference.reachabilityFence(this);
        }
    }

    /** Binds a string (CnType.STRING, UTF-8 bytes) or bytes value of any length from a stream. */
    public void bindStream(String name, InputStream in, int type) throws IOException {
        if (type != CnType.STRING && type != CnType.BYTES) throw new IllegalArgumentException("STRING or BYTES");
        try (ValueWriter w = bindWriter(name)) {
            w.large(type, -1L);
            w.copy(in);
            w.end();
        }
    }

    public ValueWriter bindWriter(String name) {
        try {
            return new ValueWriter(Native.bindWriter(handle, utf8(name)), this);
        } finally {
            Reference.reachabilityFence(this);
        }
    }

    /** Binds a host source for COPY ... FROM $name; it is read on the thread that executes. */
    public void bindSource(String name, InputStream in) { bindStream(name, new HostStream(in, null), false); }

    /** Binds a host sink for COPY ... TO $name; it is written on the thread that executes. */
    public void bindSink(String name, OutputStream out) { bindStream(name, new HostStream(null, out), true); }

    private void bindStream(String name, HostStream s, boolean sink) {
        streams.retain();
        try {
            s.ref = Native.bindStream(handle, utf8(name), s, sink);
            streams.put(name, s);
        } finally {
            streams.release();
            Reference.reachabilityFence(this);
        }
    }

    public Result execute() {
        StreamRefs run = streams.copy();
        run.retain();
        try {
            return new Result(Native.execute(handle), this, run);
        } catch (ConstellationException e) {
            throw run.withFailures(e);
        } finally {
            run.release();
            Reference.reachabilityFence(this);
        }
    }

    /** Cancels the call running now on this statement's connection. */
    public void cancel() { ((Connection) parent).cancel(); }
}
