package io.constellation;

import java.lang.ref.Cleaner;
import java.util.concurrent.atomic.AtomicInteger;

/** One engine handle, its parent and a closed flag. A forgotten close is reclaimed by the cleaner, which can never
 * run during a call: every call holds a reachability fence on its object. */
abstract class Handle implements AutoCloseable {
    private static final Cleaner CLEANER = Cleaner.create();
    final long handle;
    final Object parent;
    final StreamRefs streams;
    private static final int CLOSED = Integer.MIN_VALUE;
    private final Cleaner.Cleanable cleanable;
    private final Handle root;
    private final AtomicInteger state = new AtomicInteger(); // the threads borrowing, and CLOSED

    Handle(int kind, long handle, Object parent) {
        this(kind, handle, parent, parent instanceof Handle ? ((Handle) parent).streams : null);
    }

    Handle(int kind, long handle, Object parent, StreamRefs streams) {
        this.handle = handle;
        this.parent = parent;
        this.streams = streams;
        this.root = parent instanceof Handle ? ((Handle) parent).root : this;
        if (streams != null) streams.retain();
        this.cleanable = CLEANER.register(this, new Release(kind, handle, streams));
    }

    private static final class Release implements Runnable {
        private final int kind;
        private final long handle;
        private final StreamRefs streams;

        Release(int kind, long handle, StreamRefs streams) {
            this.kind = kind;
            this.handle = handle;
            this.streams = streams;
        }

        @Override
        public void run() {
            Native.close(kind, handle);
            if (streams != null) streams.release();
        }
    }

    /** Closes the handle; safe twice, from another thread, and before or after its children. */
    @Override
    public void close() {
        if (state.getAndUpdate(s -> s | CLOSED) == 0) cleanable.clean();
    }

    boolean isClosed() { return state.get() < 0; }

    /**
     * The engine lends a value until its batch or reader closes, alone or with the database, and another thread may
     * close either before the value is copied: between borrow and giveBack such a close waits.
     */
    final void borrow() {
        hold();
        try {
            root.hold();
        } catch (ConstellationException e) {
            letGo();
            throw e;
        }
    }

    final void giveBack() {
        root.letGo();
        letGo();
    }

    private void hold() {
        int s;
        do {
            s = state.get();
            if (s < 0)
                throw new ConstellationException(ConstellationException.ERR_HANDLE_CLOSED,
                        getClass().getSimpleName() + " is closed");
        } while (!state.compareAndSet(s, s + 1));
    }

    private void letGo() {
        if (state.decrementAndGet() == CLOSED) cleanable.clean();
    }

    static byte[] utf8(String s) { return Values.utf8(s); }
}
