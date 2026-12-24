package io.constellation;

import java.io.InputStream;
import java.io.OutputStream;

/** A host stream bound to a statement; the native callbacks call it and it keeps the stream's own failure. */
final class HostStream {
    private final InputStream in;
    private final OutputStream out;
    volatile Throwable failure;
    long ref; // the native global reference to this object
    private int holders;

    HostStream(InputStream in, OutputStream out) {
        this.in = in;
        this.out = out;
    }

    synchronized void retain() { holders++; }

    synchronized void release() {
        if (--holders == 0) Native.releaseRef(ref);
    }

    int read(byte[] b) {
        try {
            int n = in.read(b);
            return n < 0 ? 0 : n;
        } catch (Throwable e) {
            failure = e;
            return -1;
        }
    }

    boolean write(byte[] b) {
        try {
            out.write(b);
            return true;
        } catch (Throwable e) {
            failure = e;
            return false;
        }
    }

    boolean finish(boolean commit) {
        try {
            if (commit) out.flush();
            return true;
        } catch (Throwable e) {
            failure = e;
            return false;
        }
    }
}
