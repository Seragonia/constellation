package io.constellation;

import java.io.InputStream;
import java.lang.ref.Reference;
import java.nio.channels.Channels;
import java.util.List;
import java.util.Map;

/** One batch of rows. It stays readable until closed, also after its result and statement close. */
public final class Batch extends Handle {
    public static final long DEFAULT_MAX_BYTES = 1L << 20;
    private static final int PART_LABELS = 1, PART_PROPERTIES = 2, PART_PROPERTY = 3;

    Batch(long handle, Result result) { super(6, handle, result); }

    public int rows() {
        try {
            return Native.rows(handle);
        } finally {
            Reference.reachabilityFence(this);
        }
    }

    public Object getObject(int col, int row) { return getObject(col, row, DEFAULT_MAX_BYTES); }

    /** The cell as a Java object; throws ValueTooLargeException above max bytes of Java heap. */
    public Object getObject(int col, int row, long max) {
        byte[] record;
        try {
            record = Native.value(handle, col, row);
        } finally {
            Reference.reachabilityFence(this);
        }
        Object v = Values.decode(record);
        if (v == Values.LARGE) {
            try (Lob lob = openChannel(col, row)) {
                byte[] b = lob.readAll(max);
                int type = Values.type(record);
                if (type == CnType.STRING) return Values.utf8(b);
                if (type == CnType.BYTES) return b;
                throw Values.unrepresentable("large value of type " + type + " has no Java object; use openStream");
            }
        }
        if (v != Values.CONTAINER) return v;
        try (ValueReader r = openReader(col, row)) {
            return r.build(max);
        }
    }

    private <T> T typed(int col, int row, Class<T> type) {
        Object v = getObject(col, row);
        if (!type.isInstance(v))
            throw new ConstellationException(ConstellationException.ERR_TYPE, "column " + col + " row " + row
                    + " holds " + (v == null ? "null" : v.getClass().getSimpleName()) + ", not " + type.getSimpleName());
        return type.cast(v);
    }

    public boolean isNull(int col, int row) { return getObject(col, row) == null; }
    public long getLong(int col, int row) { return typed(col, row, Long.class); }
    public double getDouble(int col, int row) { return typed(col, row, Double.class); }
    public boolean getBoolean(int col, int row) { return typed(col, row, Boolean.class); }
    public String getString(int col, int row) { return typed(col, row, String.class); }
    public byte[] getBytes(int col, int row) { return typed(col, row, byte[].class); }

    private void column(int kind, int col, Object dst, boolean[] nulls) {
        try {
            Native.column(handle, kind, col, dst, nulls);
        } finally {
            Reference.reachabilityFence(this);
        }
    }

    /** Copies an int64 column into dst; nulls[row] is set for each null. */
    public void getLongs(int col, long[] dst, boolean[] nulls) { column(0, col, dst, nulls); }
    public void getDoubles(int col, double[] dst, boolean[] nulls) { column(1, col, dst, nulls); }
    public void getBooleans(int col, boolean[] dst, boolean[] nulls) { column(2, col, dst, nulls); }

    public Lob openChannel(int col, int row) {
        try {
            return new Lob(Native.lobOpen(handle, col, row), this);
        } finally {
            Reference.reachabilityFence(this);
        }
    }

    /** A string or bytes value of any size as a stream. */
    public InputStream openStream(int col, int row) { return Channels.newInputStream(openChannel(col, row)); }

    public ValueReader openReader(int col, int row) {
        try {
            return new ValueReader(Native.readerOpen(handle, col, row), this);
        } finally {
            Reference.reachabilityFence(this);
        }
    }

    /** Reads part of a Node or Relationship taken from this batch, at any depth. */
    public ValueReader openElement(Object element, int part, String key) {
        if (!(element instanceof Node) && !(element instanceof Relationship))
            throw new IllegalArgumentException("not a Node or Relationship");
        try {
            return new ValueReader(Native.elementOpen(handle, Values.encode(element), part,
                    key == null ? null : Values.utf8(key)), this);
        } finally {
            Reference.reachabilityFence(this);
        }
    }

    private Object element(Object element, int part, String key) {
        try (ValueReader r = openElement(element, part, key)) {
            return r.build(DEFAULT_MAX_BYTES);
        }
    }

    /** A node's labels, or a relationship's type as a one-item list. */
    @SuppressWarnings("unchecked")
    public List<String> labels(Object element) { return (List<String>) element(element, PART_LABELS, null); }

    @SuppressWarnings("unchecked")
    public Map<String, Object> properties(Object element) {
        return (Map<String, Object>) element(element, PART_PROPERTIES, null);
    }

    /** One property, null when absent. */
    public Object property(Object element, String key) { return element(element, PART_PROPERTY, key); }
}
