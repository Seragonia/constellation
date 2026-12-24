package io.constellation;

import java.util.HashMap;
import java.util.Map;

/**
 * Host streams by parameter: the ones bound to a statement, or the ones a result runs on. The engine reaches them from
 * a result, a batch or a call on another thread also after a close: the last holder gives them back.
 */
final class StreamRefs {
    private final Map<String, HostStream> streams = new HashMap<>();
    private int holders;

    synchronized void put(String name, HostStream s) {
        s.retain();
        HostStream before = streams.put(name, s);
        if (before != null) before.release();
    }

    synchronized StreamRefs copy() {
        StreamRefs copy = new StreamRefs();
        streams.forEach(copy::put);
        return copy;
    }

    /** Adds the host streams' own failures to an engine error. */
    synchronized ConstellationException withFailures(ConstellationException e) {
        for (HostStream s : streams.values()) {
            if (s.failure != null) e.addSuppressed(s.failure);
            s.failure = null;
        }
        return e;
    }

    synchronized void retain() { holders++; }

    synchronized void release() {
        if (--holders > 0) return;
        streams.values().forEach(HostStream::release);
        streams.clear();
    }
}
