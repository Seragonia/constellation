package io.constellation;

import java.lang.reflect.Field;
import java.lang.reflect.Modifier;
import java.util.ArrayList;
import java.util.Collections;
import java.util.List;

/** An engine error: code, detail, phase, position, retryable flag, language code and diagnostics. */
public final class ConstellationException extends RuntimeException {
    private static final long serialVersionUID = 1L;

    public static final int ERR_LOCKED = 101;
    public static final int ERR_ALREADY_OPEN = 102;
    public static final int ERR_RUNTIME_MISMATCH = 103;
    public static final int ERR_NOT_LOCAL = 104;
    public static final int ERR_FS_UNVERIFIED = 105;
    public static final int ERR_SECTOR_SIZE = 106;
    public static final int ERR_UNSUPPORTED_DEVICE = 107;
    public static final int ERR_FORMAT_VERSION = 108;
    public static final int ERR_FORMAT_FEATURE = 109;
    public static final int ERR_CORRUPT_ROOT = 110;
    public static final int ERR_CORRUPT_LOG = 111;
    public static final int ERR_CORRUPT_PAGE = 112;
    public static final int ERR_CORRUPT_TRUNCATED = 113;
    public static final int ERR_RECOVERY_REQUIRED = 114;
    public static final int ERR_LIMIT_TOO_SMALL = 115;
    public static final int ERR_OS_COMMIT = 116;
    public static final int ERR_NO_ENTROPY = 117;
    public static final int ERR_IO = 118;
    public static final int ERR_FILE_EXISTS = 119;
    public static final int ERR_MEMORY_LIMIT = 201;
    public static final int ERR_TEMP_FULL = 202;
    public static final int ERR_CORRUPT_TEMP = 203;
    public static final int ERR_DISK_FULL = 204;
    public static final int ERR_BUSY = 205;
    public static final int ERR_RESULT_CREDIT = 206;
    public static final int ERR_CATALOG_FULL = 207;
    public static final int ERR_ID_SPACE = 208;
    public static final int ERR_CONFLICT = 301;
    public static final int ERR_SERIALIZATION = 302;
    public static final int ERR_TXN_ABORTED = 303;
    public static final int ERR_SNAPSHOT_EXPIRED = 304;
    public static final int COMMIT_UNKNOWN = 305;
    public static final int ERR_IO_HALTED = 306;
    public static final int ERR_FOREIGN_TOKEN = 307;
    public static final int ERR_SYNTAX = 401;
    public static final int ERR_SEMANTIC = 402;
    public static final int ERR_TYPE = 403;
    public static final int ERR_ARGUMENT = 404;
    public static final int ERR_CONSTRAINT = 405;
    public static final int ERR_ENTITY_NOT_FOUND = 406;
    public static final int ERR_UNSUPPORTED = 407;
    public static final int ERR_UNKNOWN_ZONE = 408;
    public static final int ERR_INDEX_VERSION = 409;
    public static final int ERR_JOB_VERSION = 410;
    public static final int ERR_CANCELLED = 411;
    public static final int ERR_FILE_ACCESS_DENIED = 412;
    public static final int ERR_HANDLE_CLOSED = 501;
    public static final int ERR_MISUSE = 502;
    public static final int ERR_FORKED = 503;
    public static final int ERR_BUSY_CONNECTION = 504;
    public static final int ERR_ARROW_SCHEMA = 505;
    public static final int ERR_TYPE_UNREPRESENTABLE = 506;
    public static final int ERR_NOT_ALLOWED = 507;
    public static final int ERR_IMPORT_CORRUPT = 601;
    public static final int ERR_IMPORT_LIMIT = 602;
    public static final int ERR_EXPORT_LOSSY = 603;
    public static final int ERR_UNSUPPORTED_RDF12 = 604;
    public static final int ERR_INTERNAL = 901;
    public static final int PHASE_COMPILE = 1;
    public static final int PHASE_RUNTIME = 2;
    public static final int PHASE_COMMIT = 3;
    public static final int PHASE_OPEN = 4;
    public static final int DIAG_SYNTAX = 1;
    public static final int DIAG_UNKNOWN_NAME = 2;
    public static final int DIAG_TYPE = 3;
    public static final int DIAG_ARGUMENTS = 4;
    public static final int DIAG_UNSUPPORTED = 5;
    public static final int DIAG_NOT_ALLOWED = 6;
    public static final int DIAG_OTHER = 7;

    private final int code, detail, phase, kind;
    private final long position;
    private final boolean retryable;
    private final String languageCode, name;
    private final transient List<String> suggestions;
    private final transient CommitToken token;

    /** Called by the native code after the engine call returned. */
    ConstellationException(int code, int detail, int phase, long position, boolean retryable, byte[] languageCode,
            byte[] message, int kind, byte[] name, byte[][] suggestions, byte[] token) {
        super(message(code, message == null ? "" : Values.utf8(message)));
        this.code = code;
        this.detail = detail;
        this.phase = phase;
        this.position = position;
        this.retryable = retryable;
        this.languageCode = languageCode == null ? "" : Values.utf8(languageCode);
        this.kind = kind;
        this.name = name == null ? "" : Values.utf8(name);
        List<String> list = new ArrayList<>();
        for (byte[] s : suggestions == null ? new byte[0][] : suggestions) list.add(Values.utf8(s));
        this.suggestions = Collections.unmodifiableList(list);
        this.token = token == null ? null : new CommitToken(token);
        // Thread.interrupt() ends a parked call with CN_ERR_CANCELLED; the flag stays set for the caller.
        if (code == ERR_CANCELLED && Thread.currentThread().isInterrupted())
            initCause(new InterruptedException("thread interrupted"));
    }

    ConstellationException(int code, String message) {
        this(code, 0, 0, -1, false, null, Values.utf8(message), 0, null, null, null);
    }

    private static String message(int code, String message) {
        String n = codeName(code);
        return message.isEmpty() ? n : n + ": " + message;
    }

    /** The CN_ name of a status code, such as "CN_ERR_HANDLE_CLOSED". */
    public static String codeName(int code) {
        for (Field f : ConstellationException.class.getFields()) {
            try {
                if (Modifier.isStatic(f.getModifiers()) && f.getType() == int.class && !f.getName().startsWith("PHASE_")
                        && !f.getName().startsWith("DIAG_") && f.getInt(null) == code)
                    return "CN_" + f.getName();
            } catch (IllegalAccessException e) {
                throw new AssertionError(e);
            }
        }
        return "CN_ERROR_" + code;
    }

    public int code() { return code; }
    public int detail() { return detail; }
    public int phase() { return phase; }
    /** Byte offset in the statement, the log block of a refused open, or -1. */
    public long position() { return position; }
    public boolean retryable() { return retryable; }
    public String languageCode() { return languageCode; }
    /** The diagnostic kind (DIAG_*), or 0. */
    public int kind() { return kind; }
    /** The offending name, or "". */
    public String name() { return name; }
    public List<String> suggestions() { return suggestions; }
    /** The transaction's token after COMMIT_UNKNOWN, else null. */
    public CommitToken token() { return token; }
}
