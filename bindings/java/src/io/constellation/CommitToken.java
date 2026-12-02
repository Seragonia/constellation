package io.constellation;

import java.util.Arrays;

/** The 32-byte token of a transaction, for Database.commitOutcome after an unknown commit outcome. */
public final class CommitToken {
    private final byte[] bytes;

    public CommitToken(byte[] bytes) {
        if (bytes.length != 32) throw new IllegalArgumentException("a commit token has 32 bytes");
        this.bytes = bytes.clone();
    }

    public byte[] bytes() { return bytes.clone(); }

    @Override
    public boolean equals(Object o) { return o instanceof CommitToken && Arrays.equals(bytes, ((CommitToken) o).bytes); }

    @Override
    public int hashCode() { return Arrays.hashCode(bytes); }

    @Override
    public String toString() {
        StringBuilder s = new StringBuilder();
        for (byte b : bytes) s.append(String.format("%02x", b & 0xff));
        return s.toString();
    }
}
