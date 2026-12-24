package io.constellation;

import java.lang.ref.Reference;
import java.util.ArrayList;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;

/** A result: a sequence of batches, one at a time. */
public final class Result extends Handle {
    public static final int ARROW_ERROR = 0, ARROW_REFERENCE = 1, ARROW_HOST = 2;
    boolean ownsStatement;

    Result(long handle, Connection connection) { super(5, handle, connection); }

    Result(long handle, Statement statement, StreamRefs streams) { super(5, handle, statement, streams); }

    public List<String> columnNames() {
        try {
            List<String> out = new ArrayList<>();
            for (byte[] n : Native.columnNames(handle)) out.add(Values.utf8(n));
            return out;
        } finally {
            Reference.reachabilityFence(this);
        }
    }

    /** Declared column types (CnType.*, ANY when mixed). */
    public int[] columnTypes() {
        try {
            return Native.columnTypes(handle);
        } finally {
            Reference.reachabilityFence(this);
        }
    }

    /** The next batch, or null at the end. Throws ERR_RESULT_CREDIT while too many batches are held. */
    public Batch next() {
        if (streams != null) streams.retain();
        try {
            long b = Native.next(handle);
            return b == 0 ? null : new Batch(b, this);
        } catch (ConstellationException e) {
            throw streams != null ? streams.withFailures(e) : e;
        } finally {
            if (streams != null) streams.release();
            Reference.reachabilityFence(this);
        }
    }

    /** Counts after the last batch. */
    public Map<String, Long> summary() {
        try {
            long[] v = Native.summary(handle);
            String[] names = {"rows", "nodesCreated", "nodesDeleted", "relationshipsCreated", "relationshipsDeleted",
                    "propertiesSet", "labelsAdded", "labelsRemoved", "triplesAdded", "triplesRemoved", "compileUs",
                    "executeUs", "commitUs", "csn"};
            Map<String, Long> out = new LinkedHashMap<>();
            for (int i = 0; i < names.length; i++) out.put(names[i], v[i]);
            return out;
        } finally {
            Reference.reachabilityFence(this);
        }
    }

    /** Fills a caller-allocated ArrowArrayStream (Arrow Java's C data interface gives its address). Keep the result
     * open until the stream is read. */
    public void exportArrowStream(long address) { exportArrowStream(address, ARROW_ERROR); }

    /** ARROW_HOST exports values above one slab whole, in native memory the array's release frees. */
    public void exportArrowStream(long address, int largeValues) {
        try {
            Native.arrowStream(handle, address, largeValues);
        } finally {
            Reference.reachabilityFence(this);
        }
    }

    @Override
    public void close() {
        super.close();
        if (ownsStatement) ((Statement) parent).close();
    }
}
