package io.constellation;

import java.lang.ref.Reference;
import java.nio.charset.StandardCharsets;
import java.util.LinkedHashMap;
import java.util.Map;

/** A database. The engine's memory limit covers its arena, stacks and image and the batches Java has not closed; it
 * does not cover the JVM heap, direct memory or Java copies of values. The binding always opens with the engine
 * scope (CN_LIMIT_ENGINE). */
public final class Database extends Handle {
    public static final int OPEN_READ_ONLY = 0x01, OPEN_CREATE = 0x02, OPEN_MUST_EXIST = 0x04,
            OPEN_REQUIRE_SERIALIZABLE = 0x08, OPEN_ALLOW_UNVERIFIED_FS = 0x10, OPEN_ACCEPT_LOG_LOSS = 0x20,
            OPEN_IMAGE_ONLY = 0x40;
    public static final int FS_NONE = 0, FS_GRANTED_ONLY = 1, FS_ALL = 2, FS_READ = 1, FS_WRITE = 2;
    public static final int OUTCOME_COMMITTED = 1, OUTCOME_NOT_COMMITTED = 2, OUTCOME_IN_PROGRESS = 3,
            OUTCOME_EXPIRED = 4;
    public static final int LANG_OPENCYPHER = 1, LANG_GQL = 2, LANG_SQLPGQ = 3, LANG_GREMLIN = 4, LANG_SPARQL = 5,
            LANG_GRAPHQL = 6;

    /** Open options; zero means the engine's default for every field. */
    public static final class Options {
        final long[] values = new long[13];
        String tempDir;

        public Options flags(int v) { values[0] = v; return this; }
        public Options memoryLimit(long bytes) { values[1] = bytes; return this; }
        public Options threads(int v) { values[2] = v; return this; }
        public Options tempDir(String dir) { tempDir = dir; return this; }
        public Options tempMaxBytes(long v) { values[3] = v; return this; }
        public Options maxFileBytes(long v) { values[4] = v; return this; }
        public Options logBytes(long v) { values[5] = v; return this; }
        public Options acceptLogLossBlock(long v) { values[6] = v; return this; }
        public Options pageSize(int v) { values[7] = v; return this; }
        public Options fileAccess(int v) { values[8] = v; return this; }
        public Options busyTimeoutMillis(long v) { values[9] = v; return this; }
        public Options maxSnapshotAgeMillis(long v) { values[10] = v; return this; }
        public Options maxTransactionAgeMillis(long v) { values[11] = v; return this; }
        public Options durability(int v) { values[12] = v; return this; }
    }

    private Database(long handle) { super(1, handle, null); }

    /** Opens a database file; null or ":memory:" opens a private in-memory database. */
    public static Database open(String path) { return open(path, new Options()); }

    public static Database open(String path, Options options) {
        return new Database(Native.open(path == null ? null : utf8(path),
                options.tempDir == null ? null : utf8(options.tempDir), options.values.clone()));
    }

    public static String version() { return new String(Native.versionString(), StandardCharsets.UTF_8); }

    public Connection connect() {
        try {
            return new Connection(Native.connect(handle), this);
        } finally {
            Reference.reachabilityFence(this);
        }
    }

    public void addTemplate(String name, String text) { addTemplate(name, LANG_OPENCYPHER, text); }

    public void addTemplate(String name, int language, String text) {
        try {
            Native.addTemplate(handle, utf8(name), language, utf8(text));
        } finally {
            Reference.reachabilityFence(this);
        }
    }

    public void grant(String directory, int rights) {
        try {
            Native.grant(handle, utf8(directory), rights);
        } finally {
            Reference.reachabilityFence(this);
        }
    }

    public void revokeAll() {
        try {
            Native.revokeAll(handle);
        } finally {
            Reference.reachabilityFence(this);
        }
    }

    /** {outcome (OUTCOME_*), csn} of the transaction a token names. */
    public long[] commitOutcome(CommitToken token) {
        try {
            return Native.commitOutcome(handle, token.bytes());
        } finally {
            Reference.reachabilityFence(this);
        }
    }

    /** Pending observation events, each {version, kind, outcome, source, execId, timeNs, counters 0-3}; the last
     * element of the returned array is {lost}. */
    public long[][] readEvents() {
        try {
            long[] flat = Native.readEvents(handle, 16);
            int n = flat.length / 10;
            long[][] out = new long[n + 1][];
            for (int i = 0; i < n; i++) out[i] = java.util.Arrays.copyOfRange(flat, i * 10, i * 10 + 10);
            out[n] = new long[] {flat[flat.length - 1]};
            return out;
        } finally {
            Reference.reachabilityFence(this);
        }
    }

    private Map<String, Long> stats(int which, String... names) {
        try {
            long[] v = Native.stats(which, handle);
            Map<String, Long> out = new LinkedHashMap<>();
            for (int i = 0; i < names.length; i++) out.put(names[i], v[i]);
            return out;
        } finally {
            Reference.reachabilityFence(this);
        }
    }

    public Map<String, Long> memoryStats() {
        return stats(0, "scope", "limit", "arenaBytes", "arenaCommitted", "enginePeak", "imageBytes", "stackBytes",
                "cacheBytes", "resultBytes", "planCacheBytes", "statementBytes", "reserveBytes", "commitFailures",
                "osCapHits", "admissionsWaiting", "processPrivateBytes", "processPeakBytes", "tempBytes",
                "tempMaxBytes", "oldestViewAgeMs", "oldestViewHeldBytes", "oldestTxnAgeMs", "durablePins");
    }

    public Map<String, Long> health() { return stats(1, "halted", "checkState", "checkProblems", "corruptionPage"); }

    public Map<String, Long> recoveryInfo() {
        return stats(2, "slotUsed", "batches", "txns", "tailBlocks", "unreadableBlocks", "droppedFromBlock",
                "corruptionPage", "slotsRepaired", "repairPending", "lostAcknowledged", "logIgnored");
    }

    /** Open handles by kind (index CN_KIND_*). */
    public int[] openHandles() {
        try {
            return Native.openHandles(handle);
        } finally {
            Reference.reachabilityFence(this);
        }
    }
}
