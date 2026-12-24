package io.constellation;

import java.io.IOException;
import java.io.InputStream;
import java.lang.ref.Reference;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.util.Arrays;
import java.util.Collection;
import java.util.Iterator;
import java.util.Map;
import java.util.Objects;
import java.util.TreeMap;
import java.util.stream.IntStream;

/** Writes one parameter value of any size and depth (cn_value_writer); the final end() binds it. */
public final class ValueWriter extends Handle {
    private static final int BATCH_BYTES = 4096;

    ValueWriter(long handle, Statement statement) { super(9, handle, statement); }

    /** A scalar. */
    public ValueWriter scalar(Object v) {
        byte[] record = Values.encode(v);
        if (record == null) throw new IllegalArgumentException("not a scalar: " + v.getClass().getName());
        return record(record);
    }

    private ValueWriter record(byte[] record) {
        try {
            Native.writerScalar(handle, record);
            return this;
        } finally {
            Reference.reachabilityFence(this);
        }
    }

    /** A string or bytes value whose bytes follow by bytes(); a length of -1 is unknown and end() ends it. */
    ValueWriter large(int type, long length) {
        try {
            Native.writerLarge(handle, type, length);
            return this;
        } finally {
            Reference.reachabilityFence(this);
        }
    }

    /** The next bytes of an open map key or large value. */
    public ValueWriter bytes(byte[] b, int off, int len) {
        Objects.requireNonNull(b);
        try {
            Native.writerBytes(handle, b, off, len);
            return this;
        } finally {
            Reference.reachabilityFence(this);
        }
    }

    ValueWriter copy(InputStream in) throws IOException {
        byte[] buf = new byte[1 << 16];
        for (int n = in.read(buf); n >= 0; n = in.read(buf)) bytes(buf, 0, n);
        return this;
    }

    private ValueWriter begin(int event) {
        try {
            Native.writerBegin(handle, event);
            return this;
        } finally {
            Reference.reachabilityFence(this);
        }
    }

    public ValueWriter beginList() { return begin(ValueReader.LIST_BEGIN); }
    public ValueWriter beginMap() { return begin(ValueReader.MAP_BEGIN); }

    public ValueWriter key(String key) {
        byte[] k = Values.utf8(key);
        return begin(ValueReader.MAP_KEY).bytes(k, 0, k.length).end();
    }

    /** A map key of any length, from a stream of UTF-8 bytes. */
    public ValueWriter keyStream(InputStream in) throws IOException { return begin(ValueReader.MAP_KEY).copy(in).end(); }

    /** Ends the open key or container; the end of the outermost container, or after a scalar, binds the value and
     * closes the writer. */
    public ValueWriter end() {
        try {
            Native.writerEnd(handle);
            return this;
        } finally {
            Reference.reachabilityFence(this);
        }
    }

    /** A list; the scalars that follow each other go to the engine in batches, one call for each. */
    private ValueWriter list(Iterator<?> items) {
        beginList();
        ByteBuffer batch = null;
        while (items.hasNext()) {
            Object item = items.next();
            byte[] record = Values.encode(item);
            boolean fits = record != null && record.length <= BATCH_BYTES - 4;
            if (batch != null && (!fits || record.length > batch.remaining() - 4)) flush(batch);
            if (record == null) {
                value(item);
            } else if (!fits) {
                record(record);
            } else {
                if (batch == null) batch = ByteBuffer.allocate(BATCH_BYTES).order(ByteOrder.LITTLE_ENDIAN);
                batch.putInt(record.length).put(record);
            }
        }
        if (batch != null) flush(batch);
        return end();
    }

    private void flush(ByteBuffer batch) {
        try {
            Native.writerScalars(handle, batch.array(), batch.position());
            batch.clear();
        } finally {
            Reference.reachabilityFence(this);
        }
    }

    /** Writes a scalar, a collection or array as a list, or a map with string keys. byte[] is a scalar. */
    public ValueWriter value(Object v) {
        if (v instanceof Map) {
            TreeMap<byte[], Object> sorted = new TreeMap<>(Arrays::compareUnsigned);
            for (Map.Entry<?, ?> e : ((Map<?, ?>) v).entrySet()) {
                if (!(e.getKey() instanceof String)) throw new IllegalArgumentException("map keys must be strings");
                sorted.put(Values.utf8((String) e.getKey()), e.getValue());
            }
            // The engine stores a map's entries in key byte order and expects them in the same order.
            beginMap();
            for (Map.Entry<byte[], Object> e : sorted.entrySet())
                begin(ValueReader.MAP_KEY).bytes(e.getKey(), 0, e.getKey().length).end().value(e.getValue());
            return end();
        }
        if (v instanceof Collection) return list(((Collection<?>) v).iterator());
        if (v != null && v.getClass().isArray() && !(v instanceof byte[]))
            return list(IntStream.range(0, java.lang.reflect.Array.getLength(v))
                    .mapToObj(i -> java.lang.reflect.Array.get(v, i)).iterator());
        return scalar(v);
    }
}
