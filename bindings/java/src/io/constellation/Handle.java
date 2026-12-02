package io.constellation;

import java.lang.ref.Cleaner;

/** One engine handle, its parent and a closed flag. A forgotten close is reclaimed by the cleaner, which can never
 * run during a call: every call holds a reachability fence on its object. */
abstract class Handle implements AutoCloseable {
    private static final Cleaner CLEANER = Cleaner.create();
    final long handle;
    final Object parent;
    private final Cleaner.Cleanable cleanable;
    private volatile boolean closed;

    Handle(int kind, long handle, Object parent) {
        this.handle = handle;
        this.parent = parent;
        this.cleanable = CLEANER.register(this, new Release(kind, handle));
    }

    private static final class Release implements Runnable {
        private final int kind;
        private final long handle;

        Release(int kind, long handle) {
            this.kind = kind;
            this.handle = handle;
        }

        @Override
        public void run() { Native.close(kind, handle); }
    }

    /** Closes the handle; safe twice, from another thread, and before or after its children. */
    @Override
    public void close() {
        closed = true;
        cleanable.clean();
    }

    boolean isClosed() { return closed; }

    static byte[] utf8(String s) { return Values.utf8(s); }
}
