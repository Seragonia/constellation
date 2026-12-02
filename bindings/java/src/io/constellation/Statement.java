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
    private final List<HostStream> streams = new ArrayList<>();
    private final List<Long> refs = new ArrayList<>();

    Statement(long handle, Connection connection) { super(3, handle, connection); }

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

    /** Binds a Java value by its type; a List or Map goes through a ValueWriter. */
    public void bind(String name, Object value) {
        byte[] record = Values.encode(value);
        if (record == null) {
            try (ValueWriter w = bindWriter(name)) {
                w.value(value).end();
            }
            return;
        }
        try {
            Native.bindRecord(handle, utf8(name), record);
        } finally {
            Reference.reachabilityFence(this);
        }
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
            w.scalar(type == CnType.STRING ? "" : new byte[0]);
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
        try {
            refs.add(Native.bindStream(handle, utf8(name), s, sink));
            streams.add(s);
        } finally {
            Reference.reachabilityFence(this);
        }
    }

    /** Adds the host streams' own failures to an engine error. */
    ConstellationException withStreams(ConstellationException e) {
        for (HostStream s : streams) if (s.failure != null) e.addSuppressed(s.failure);
        return e;
    }

    public Result execute() {
        try {
            return new Result(Native.execute(handle), this);
        } catch (ConstellationException e) {
            throw withStreams(e);
        } finally {
            Reference.reachabilityFence(this);
        }
    }

    /** Cancels the call running now on this statement's connection. */
    public void cancel() { ((Connection) parent).cancel(); }

    @Override
    public void close() {
        super.close();
        synchronized (this) {
            for (long ref : refs) Native.releaseRef(ref);
            refs.clear();
        }
    }
}
