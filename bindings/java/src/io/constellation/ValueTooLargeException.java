package io.constellation;

/** A value above the caller's size limit for building a Java object; read it as a stream or with a ValueReader. */
public final class ValueTooLargeException extends RuntimeException {
    private static final long serialVersionUID = 1L;

    public ValueTooLargeException(String message) { super(message); }
}
