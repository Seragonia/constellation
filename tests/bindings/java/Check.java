import io.constellation.ConstellationException;

/** Assertions for the binding tests, which run as plain mains under java -Xcheck:jni. */
final class Check {
    private Check() {}

    static void that(boolean condition, String what) {
        if (!condition) throw new AssertionError(what);
    }

    static void equal(Object expected, Object actual) {
        if (expected == null ? actual != null : !expected.equals(actual))
            throw new AssertionError("expected " + expected + ", got " + actual);
    }

    /** Runs body and returns the ConstellationException it throws with the given code. */
    static ConstellationException fails(int code, Runnable body) {
        try {
            body.run();
        } catch (ConstellationException e) {
            if (e.code() != code) throw new AssertionError("expected code " + code + ", got " + e, e);
            return e;
        }
        throw new AssertionError("expected " + ConstellationException.codeName(code));
    }
}
