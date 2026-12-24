package io.constellation;

import java.io.InputStream;
import java.lang.ref.Reference;
import java.nio.channels.Channels;
import java.util.ArrayDeque;
import java.util.ArrayList;
import java.util.Deque;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;

/** Reads one value of any size and depth as events (cn_value_reader). */
public final class ValueReader extends Handle {
    public static final int SCALAR = 1, LARGE_SCALAR = 2, LIST_BEGIN = 3, LIST_END = 4, MAP_BEGIN = 5, MAP_KEY = 6,
            MAP_END = 7, PATH_BEGIN = 8, PATH_NODE = 9, PATH_REL = 10, PATH_END = 11, END = 12, TRIPLE_BEGIN = 13,
            TRIPLE_END = 14;
    private byte[] record;

    ValueReader(long handle, Object parent) { super(8, handle, parent); }

    /** The next event; 0 after END. */
    public int next() {
        borrow();
        try {
            record = Native.readerNext(handle);
            return record == null ? 0 : java.nio.ByteBuffer.wrap(record, 0, 4).order(java.nio.ByteOrder.LITTLE_ENDIAN)
                    .getInt();
        } finally {
            giveBack();
        }
    }

    /** The value the last event carries (a scalar, a map key, a path step); null for a large one or none. */
    public Object value() {
        if (record == null || record.length == 4) return null;
        Object v = Values.decode(record);
        return v == Values.LARGE || v == Values.CONTAINER ? null : v;
    }

    /** True when the last event carries a large value: read it with openStream(). */
    public boolean isLarge() { return record != null && record.length > 4 && Values.isLarge(record); }

    /** Skips the container just begun. */
    public void skip() {
        try {
            Native.readerSkip(handle);
        } finally {
            Reference.reachabilityFence(this);
        }
    }

    public Lob openChannel() {
        try {
            return new Lob(Native.readerLob(handle), this);
        } finally {
            Reference.reachabilityFence(this);
        }
    }

    /** The large scalar or map key of the last event, as a stream. */
    public InputStream openStream() { return Channels.newInputStream(openChannel()); }

    private Object large(long max) {
        try (Lob lob = openChannel()) {
            return Values.large(Values.type(record), lob.readAll(max));
        }
    }

    private static long cost(Object v) {
        return 16 + (v instanceof String ? 2L * ((String) v).length() : v instanceof byte[] ? ((byte[]) v).length : 0);
    }

    private static final Object NO_KEY = new Object();

    /**
     * Builds the whole value as Java objects (List, Map, scalars), within max bytes of Java heap. A Gremlin map key is
     * typed, and a key that is a list or a map comes as the container itself, in the key's place.
     */
    @SuppressWarnings("unchecked")
    Object build(long max) {
        Deque<Object> open = new ArrayDeque<>();
        List<Object> keys = new ArrayList<>(); // per open map, its key read and not yet given a value
        Object root = null;
        long used = 0;
        for (int ev = next(); ev != END && ev != 0; ev = next()) {
            Object item;
            if (ev == LIST_BEGIN || ev == PATH_BEGIN || ev == TRIPLE_BEGIN) {
                open.push(new ArrayList<>());
                continue;
            } else if (ev == MAP_BEGIN) {
                open.push(new LinkedHashMap<>());
                keys.add(NO_KEY);
                continue;
            } else if (ev == LIST_END || ev == MAP_END || ev == PATH_END || ev == TRIPLE_END) {
                item = open.pop();
                if (ev == MAP_END) keys.remove(keys.size() - 1);
            } else {
                item = isLarge() ? large(max - used) : value();
            }
            used += cost(item);
            if (used > max) throw new ValueTooLargeException("value is above the limit of " + max + " bytes");
            if (open.isEmpty()) {
                root = item;
            } else if (open.peek() instanceof Map) {
                int at = keys.size() - 1;
                if (ev == MAP_KEY || keys.get(at) == NO_KEY) {
                    keys.set(at, item);
                } else {
                    ((Map<Object, Object>) open.peek()).put(keys.get(at), item);
                    keys.set(at, NO_KEY);
                }
            } else {
                ((List<Object>) open.peek()).add(item);
            }
        }
        return root;
    }
}
