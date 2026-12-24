package io.constellation;

import java.lang.ref.Reference;
import java.nio.ByteBuffer;
import java.nio.channels.ClosedChannelException;
import java.nio.channels.NonWritableChannelException;
import java.nio.channels.SeekableByteChannel;

/** A large value read in place, as a read-only channel. */
public final class Lob extends Handle implements SeekableByteChannel {
    private long position;

    Lob(long handle, Object parent) { super(7, handle, parent); }

    @Override
    public int read(ByteBuffer dst) throws ClosedChannelException {
        if (isClosed()) throw new ClosedChannelException();
        try {
            if (position >= size()) return -1;
            byte[] buf = new byte[Math.min(dst.remaining(), 1 << 16)];
            int n = Native.lobRead(handle, position, buf, 0, buf.length);
            dst.put(buf, 0, n);
            position += n;
            return n;
        } finally {
            Reference.reachabilityFence(this);
        }
    }

    @Override
    public int write(ByteBuffer src) { throw new NonWritableChannelException(); }

    @Override
    public long position() { return position; }

    @Override
    public Lob position(long newPosition) {
        if (newPosition < 0) throw new IllegalArgumentException("negative position");
        position = newPosition;
        return this;
    }

    @Override
    public long size() {
        try {
            return Native.lobSize(handle);
        } finally {
            Reference.reachabilityFence(this);
        }
    }

    @Override
    public Lob truncate(long size) { throw new NonWritableChannelException(); }

    @Override
    public boolean isOpen() { return !isClosed(); }

    /** The whole value, if it is at most max bytes. */
    byte[] readAll(long max) {
        long size = size(), limit = Math.min(max, Integer.MAX_VALUE - 8); // the longest array
        if (size > limit)
            throw new ValueTooLargeException("value of " + size + " bytes is above the limit of " + limit);
        ByteBuffer b = ByteBuffer.allocate((int) size);
        try {
            while (b.hasRemaining() && read(b) > 0) {}
        } catch (ClosedChannelException e) {
            throw new ConstellationException(ConstellationException.ERR_HANDLE_CLOSED, "lob closed");
        }
        return b.array();
    }
}
