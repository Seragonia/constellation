import io.constellation.Batch;
import io.constellation.CnDuration;
import io.constellation.CnVector;
import io.constellation.Connection;
import io.constellation.ConstellationException;
import io.constellation.Database;
import io.constellation.Node;
import io.constellation.RdfTerm;
import io.constellation.Relationship;
import io.constellation.Result;
import io.constellation.Statement;
import io.constellation.ValueReader;
import io.constellation.ValueTooLargeException;
import java.io.IOException;
import java.io.InputStream;
import java.math.BigDecimal;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.Paths;
import java.time.LocalDate;
import java.time.LocalDateTime;
import java.time.LocalTime;
import java.time.OffsetDateTime;
import java.time.ZoneOffset;
import java.util.Arrays;
import java.util.Collections;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;
import java.util.UUID;

/** The binding against the engine itself: statements the engine runs, not the test stub's. */
public final class EngineTest {
    // CN_TEST(u_java_engine)
    public static void main(String[] args) throws Exception {
        if (Database.version().startsWith("constellation-stub")) {
            System.out.println("skipped: needs the engine");
            return;
        }
        // Named by the process id: a random name would seed SecureRandom, which -Xcheck:jni reports on.
        Path dir = Files.createDirectories(
                Paths.get(System.getProperty("java.io.tmpdir"), "cn-engine-" + ProcessHandle.current().pid()));
        Path file = dir.resolve("été.cndb");
        Database.Options create = new Database.Options().flags(Database.OPEN_CREATE | Database.OPEN_ALLOW_UNVERIFIED_FS);
        try (Database db = Database.open(file.toString(), create); Connection conn = db.connect()) {
            parameters(conn);
            largeValues(conn);
            elements(conn);
            transactions(db, conn);
            errors(conn);
            cancel(conn);
        }
        Database.Options mustExist = new Database.Options().flags(Database.OPEN_MUST_EXIST | Database.OPEN_ALLOW_UNVERIFIED_FS);
        try (Database db = Database.open(file.toString(), mustExist); Connection conn = db.connect();
                Result r = conn.execute("MATCH (t:T) RETURN t.v"); Batch b = r.next()) {
            Check.equal(2L, b.getObject(0, 0));
        }
        try (Database db = Database.open(file.toString(), mustExist); Connection conn = db.connect();
                Result r = conn.execute("MATCH (n:D) RETURN n.d"); Batch b = r.next()) {
            Check.equal(millionDigits(), b.getObject(0, 0));
        }
        Files.delete(file);
        largeMapKey(dir.resolve("key.cndb"));
        Files.delete(dir);
        System.out.println("ok");
    }

    private static final int KEY_BYTES = 64 << 20;

    /** Byte i of the 64 MiB key: the alphabet over and over. */
    private static final class KeyStream extends InputStream {
        private int pos;

        @Override
        public int read() { return pos < KEY_BYTES ? 'a' + pos++ % 26 : -1; }

        @Override
        public int read(byte[] b, int off, int len) {
            if (pos == KEY_BYTES) return -1;
            int n = Math.min(len, KEY_BYTES - pos);
            for (int i = 0; i < n; i++) b[off + i] = (byte) ('a' + pos++ % 26);
            return n;
        }
    }

    // CN_TEST(s_api_large_map_key)
    private static void largeMapKey(Path file) throws IOException {
        Database.Options limited = new Database.Options().flags(Database.OPEN_CREATE | Database.OPEN_ALLOW_UNVERIFIED_FS)
                .memoryLimit(32L << 20);
        try (Database db = Database.open(file.toString(), limited); Connection conn = db.connect()) {
            try (Statement stmt = conn.prepare("CREATE (:K {m: $m})")) {
                stmt.bindWriter("m").beginMap().keyStream(new KeyStream()).scalar(1L).end();
                stmt.execute().close();
            }
            try (Result r = conn.execute("MATCH (k:K) RETURN k.m"); Batch b = r.next();
                    ValueReader reader = b.openReader(0, 0)) {
                Check.equal(ValueReader.MAP_BEGIN, reader.next());
                Check.equal(ValueReader.MAP_KEY, reader.next());
                Check.that(reader.isLarge(), "large key");
                try (InputStream in = reader.openStream()) {
                    InputStream want = new KeyStream();
                    byte[] got = new byte[1 << 16], expected = new byte[1 << 16];
                    long total = 0;
                    for (int n = in.read(got); n > 0; n = in.read(got)) {
                        Check.equal(n, want.readNBytes(expected, 0, n));
                        Check.that(Arrays.equals(got, 0, n, expected, 0, n), "key bytes at " + total);
                        total += n;
                    }
                    Check.equal((long) KEY_BYTES, total);
                }
                Check.equal(ValueReader.SCALAR, reader.next());
                Check.equal(1L, reader.value());
                Check.equal(ValueReader.MAP_END, reader.next());
                Check.equal(ValueReader.END, reader.next());
            }
        }
        Files.delete(file);
    }

    private static Object echo(Connection conn, Object value) {
        try (Result r = conn.execute("RETURN $a", Collections.singletonMap("a", value)); Batch b = r.next()) {
            return b.getObject(0, 0);
        }
    }

    private static void parameters(Connection conn) {
        Map<String, Object> map = new LinkedHashMap<>();
        map.put("z", 1L);
        map.put("a", Arrays.asList(1L, "two", null));
        map.put("", Collections.emptyMap());
        Object[] same = {null, true, Long.MIN_VALUE, Long.MAX_VALUE, 1.5, "", "été", new BigDecimal("-12.340"),
            LocalDate.of(2024, 2, 29), LocalTime.of(23, 59, 59, 999_999_999), LocalDateTime.of(-50_000, 1, 1, 0, 0),
            OffsetDateTime.of(2024, 3, 31, 2, 30, 0, 0, ZoneOffset.ofHours(2)), new CnDuration(14, -3, 7, 500),
            UUID.fromString("01234567-89ab-cdef-0123-456789abcdef"), CnVector.of(new float[] {1f, -2.5f}),
            new RdfTerm(RdfTerm.IRI, "http://example.org/a", "", "", RdfTerm.DIR_NONE),
            Arrays.asList(1L, Arrays.asList(2.0)), map};
        for (Object v : same) Check.equal(v, echo(conn, v));
        Check.equal(Arrays.asList(1.0, 2.0), echo(conn, new float[] {1f, 2f}));
        Check.equal(List.of(List.of(1L, 2L)), echo(conn, new long[][] {{1, 2}}));
        Check.that(Arrays.equals(new byte[] {0, -1}, (byte[]) echo(conn, new byte[] {0, -1})), "bytes");
    }

    private static void largeValues(Connection conn) throws IOException {
        StringBuilder text = new StringBuilder();
        for (int i = 0; i < 70_000; i++) text.append('x');
        text.append('é');
        String big = text.toString();
        Check.equal(big, echo(conn, big));
        Check.equal(Arrays.asList("a", big), echo(conn, Arrays.asList("a", big)));
        Check.equal(Collections.singletonMap("k", big), echo(conn, Collections.singletonMap("k", big)));
        try (Result r = conn.execute("RETURN $a", Collections.singletonMap("a", big)); Batch b = r.next()) {
            try {
                b.getObject(0, 0, 10);
                throw new AssertionError("no limit");
            } catch (ValueTooLargeException expected) {
                // read it as a stream instead
            }
            try (InputStream in = b.openStream(0, 0)) {
                Check.equal(big, new String(in.readAllBytes(), StandardCharsets.UTF_8));
            }
        }
        // CN_TEST(x_api_roundtrip)
        BigDecimal wide = millionDigits();
        Check.equal(wide, echo(conn, wide));
        Check.equal(Arrays.asList(wide), echo(conn, Arrays.asList(wide)));
        conn.execute("CREATE (:D {d: $d})", Collections.singletonMap("d", wide)).close();
    }

    /** A negative decimal of 1,000,000 digits, 3 of them after the point. */
    private static BigDecimal millionDigits() {
        StringBuilder digits = new StringBuilder("-");
        for (int i = 0; i < 1_000_000; i++) digits.append((char) ('1' + i % 9));
        return new BigDecimal(digits.toString()).movePointLeft(3);
    }

    private static void elements(Connection conn) {
        conn.execute("CREATE (:Person {name: 'a'})-[:KNOWS {since: 2020}]->(:Person {name: 'b'})").close();
        try (Result r = conn.execute("MATCH p = (x:Person)-[r:KNOWS]->(y) RETURN x, r, y, p, x.name, r.since");
                Batch b = r.next()) {
            Node x = (Node) b.getObject(0, 0);
            Relationship rel = (Relationship) b.getObject(1, 0);
            Node y = (Node) b.getObject(2, 0);
            Check.equal(x.id(), rel.start());
            Check.equal(y.id(), rel.end());
            Check.equal(Arrays.asList(x, rel, y), (List<?>) b.getObject(3, 0));
            Check.equal("a", b.getObject(4, 0));
            Check.equal(2020L, b.getObject(5, 0));
            Check.equal(Collections.singletonList("Person"), b.labels(x));
            Check.equal(Collections.singletonMap("name", "a"), b.properties(x));
            Check.equal("a", b.property(x, "name"));
            Check.equal(null, b.property(x, "missing"));
            Check.equal(Collections.singletonList("KNOWS"), b.labels(rel));
            Check.equal(Collections.singletonMap("since", 2020L), b.properties(rel));
        }
    }

    private static void transactions(Database db, Connection conn) {
        conn.begin();
        Check.equal(0L, conn.commit());
        conn.begin();
        conn.execute("CREATE (:T {v: 1})").close();
        conn.rollback();
        conn.begin();
        conn.execute("CREATE (:T {v: 2})").close();
        try (Connection other = db.connect(); Result r = other.execute("MATCH (t:T) RETURN count(t)");
                Batch b = r.next()) {
            Check.equal(0L, b.getObject(0, 0));
        }
        Check.that(conn.commit() > 0, "a commit sequence");
        try (Result r = conn.execute("MATCH (t:T) RETURN t.v"); Batch b = r.next()) {
            Check.equal(1, b.rows());
            Check.equal(2L, b.getObject(0, 0));
        }
    }

    private static void errors(Connection conn) {
        ConstellationException syntax = Check.fails(ConstellationException.ERR_SYNTAX, () -> conn.prepare("RETRUN 1"));
        Check.that(syntax.getMessage().startsWith("CN_ERR_SYNTAX: "), syntax.getMessage());
        try {
            conn.execute("RETURN 1 / $z", Collections.singletonMap("z", 0L)).close();
            throw new AssertionError("divided by zero");
        } catch (ConstellationException e) {
            Check.that(e.code() != ConstellationException.ERR_SYNTAX && e.getMessage().contains(": "), e.getMessage());
        }
        Check.fails(ConstellationException.ERR_SEMANTIC, () -> {
            try (Statement st = conn.prepare("RETURN $missing")) {
                st.execute().close();
            }
        });
    }

    private static void cancel(Connection conn) throws InterruptedException {
        String endless = "UNWIND range(1, 5000) AS a UNWIND range(1, 5000) AS b UNWIND range(1, 5000) AS c "
                + "RETURN count(*)";
        int[] second = {0};
        Thread canceller = new Thread(() -> {
            try {
                Thread.sleep(300);
            } catch (InterruptedException e) {
                return;
            }
            try {
                echo(conn, 1L);
            } catch (ConstellationException e) {
                second[0] = e.code();
            }
            conn.cancel();
        });
        canceller.start();
        Check.fails(ConstellationException.ERR_CANCELLED, () -> conn.execute(endless).close());
        canceller.join();
        Check.equal(ConstellationException.ERR_BUSY_CONNECTION, second[0]);
        Check.equal(2L, echo(conn, 2L));
    }
}
