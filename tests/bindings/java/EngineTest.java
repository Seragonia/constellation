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
import java.math.BigInteger;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.Paths;
import java.time.LocalDate;
import java.time.LocalDateTime;
import java.time.LocalTime;
import java.time.OffsetDateTime;
import java.time.ZoneId;
import java.time.ZoneOffset;
import java.time.ZonedDateTime;
import java.util.ArrayList;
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
            listBatches(conn);
            largeValues(conn);
            elements(conn);
            gremlinKeys(conn);
            graphqlOperation(conn);
            transactions(db, conn);
            errors(conn);
            arrowStream(conn);
            events(db, conn);
            readerContainers(conn);
            closedStreams(conn);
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

    private static void graphqlOperation(Connection conn) {
        String schema = "type Person @node(label: \"Person\") { id: ID! @id name: String }";
        try (Statement st = conn.prepare(Database.LANG_GRAPHQL, schema, 0)) {
            st.execute().close();
        }
        String document = "query One { __typename } query Two { again: __typename }";
        try (Statement st = conn.prepare(Database.LANG_GRAPHQL, document, 0)) {
            Check.fails(ConstellationException.ERR_SEMANTIC, st::execute);
            String[][] operations = {{"One", "__typename"}, {"Two", "again"}};
            for (String[] operation : operations) {
                st.setOption(Statement.GRAPHQL_OPERATION, operation[0]);
                try (Result r = st.execute(); Batch b = r.next()) {
                    Check.equal("{\"data\":{\"" + operation[1] + "\":\"Query\"}}", b.getObject(0, 0));
                }
            }
        }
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
            // A map is not a property value in openCypher: the map goes out and back as a parameter.
            try (Statement stmt = conn.prepare("RETURN $m")) {
                stmt.bindWriter("m").beginMap().keyStream(new KeyStream()).scalar(1L).end();
                try (Result r = stmt.execute(); Batch b = r.next(); ValueReader reader = b.openReader(0, 0)) {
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
        }
        Files.delete(file);
    }

    static native long streamNew();
    static native long streamSum(long address);

    private static void arrowStream(Connection conn) {
        System.load(System.getProperty("other.native"));
        long stream = streamNew();
        try (Result r = conn.execute("UNWIND range(1, 5000) AS x RETURN x")) {
            Check.fails(ConstellationException.ERR_ARGUMENT, () -> r.exportArrowStream(0));
            r.exportArrowStream(stream);
            Check.equal(12502500L, streamSum(stream));
        }
    }

    private static void events(Database db, Connection conn) {
        conn.execute("UNWIND range(1, 100) AS x RETURN count(x)").close();
        long[][] events = db.readEvents();
        for (int i = 0; i < events.length - 1; i++) Check.equal(11, events[i].length);
        Check.that(events.length > 1 && events[events.length - 1].length == 1, "events, then the lost count");
    }

    private static void readerContainers(Connection conn) {
        try (Result r = conn.execute("RETURN [x IN range(1, 100000) | x], null, 1"); Batch b = r.next()) {
            Check.that(!b.isNull(0, 0) && b.isNull(1, 0) && !b.isNull(2, 0), "null cells");
            try (ValueReader reader = b.openReader(0, 0)) {
                Check.equal(ValueReader.LIST_BEGIN, reader.next());
                Check.that(!reader.isLarge() && reader.value() == null, "a list's begin carries no value");
                Check.equal(ValueReader.SCALAR, reader.next());
                Check.equal(1L, reader.value());
            }
            Throwable thrown = null;
            try {
                b.getLongs(2, null, null);
            } catch (NullPointerException e) {
                thrown = e;
            }
            Check.that(thrown != null, "a null array");
        }
    }

    /** The statement closes on another thread while its execution reads or writes the host's stream. */
    private static void closedStreams(Connection conn) throws IOException {
        Statement in = conn.prepare("COPY Closed FROM $src {key: 'id', header: true, format: 'csv'}");
        byte[] text = "id\n1\n2\n3\n".getBytes(StandardCharsets.UTF_8);
        in.bindSource("src", new InputStream() {
            private int at;

            @Override
            public int read() { throw new AssertionError("read by the byte"); }

            @Override
            public int read(byte[] b, int off, int len) {
                closeElsewhere(in);
                if (at == text.length) return -1;
                b[off] = text[at++];
                return 1;
            }
        });
        try (Result r = in.execute(); Batch b = r.next()) {
            Check.equal(3L, b.getLong(0, 0));
        }
        Statement out = conn.prepare("COPY (MATCH (n:Closed) RETURN n.id AS id) TO $out");
        java.io.ByteArrayOutputStream sink = new java.io.ByteArrayOutputStream() {
            @Override
            public void write(byte[] b, int off, int len) {
                closeElsewhere(out);
                super.write(b, off, len);
            }
        };
        out.bindSink("out", sink);
        try (Result r = out.execute()) {
            for (Batch b = r.next(); b != null; b = r.next()) b.close();
        }
        Check.equal(4L, sink.toString(StandardCharsets.UTF_8).lines().count());
    }

    private static void closeElsewhere(Statement st) {
        Thread other = new Thread(st::close);
        other.start();
        try {
            other.join();
        } catch (InterruptedException e) {
            throw new IllegalStateException(e);
        }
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
        // Nanos below zero carry into the seconds, and the text keeps nine digits after the point.
        CnDuration negative = new CnDuration(0, 0, 0, -5);
        Check.equal(new CnDuration(0, 0, -1, 999_999_995), echo(conn, negative));
        Check.equal("P0M0DT-0.000000005S", negative.toString());
        Check.equal("P14M3DT5.000000007S", new CnDuration(14, 3, 5, 7).toString());
        Check.equal(new CnDuration(0, 0, 90, 5), echo(conn, java.time.Duration.ofSeconds(90, 5)));
        ZonedDateTime gmt = ZonedDateTime.of(2024, 1, 1, 0, 0, 0, 0, ZoneId.of("GMT+2"));
        Check.equal(gmt.toOffsetDateTime(), echo(conn, gmt));
    }

    // CN_TEST(u_java_list_batches)
    /** Scalars of every size around nested values, over many batches, keep their order. */
    private static void listBatches(Connection conn) {
        List<Object> items = new ArrayList<>();
        for (int i = 0; i < 3000; i++) {
            items.add((long) i);
            if (i % 7 == 0) items.add(null);
            if (i % 100 == 0) items.add("x".repeat(i * 3));
            if (i % 500 == 0) items.add(Arrays.asList("in", (long) i, Collections.singletonMap("k", i % 1000 == 0)));
            if (i % 900 == 0) items.add(new BigDecimal("1.50"));
        }
        Check.equal(items, echo(conn, items));
        long[] numbers = new long[5000];
        Arrays.setAll(numbers, i -> i - 2500L);
        List<Object> boxed = new ArrayList<>();
        for (long n : numbers) boxed.add(n);
        Check.equal(boxed, echo(conn, numbers));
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

    /**
     * A negative decimal of 1,000,000 digits, 123456789 over and over, 3 of them after the point. Not parsed: that takes
     * the JDK a minute.
     */
    private static BigDecimal millionDigits() {
        BigInteger ones = BigInteger.TEN.pow(1_000_008).subtract(BigInteger.ONE).divide(BigInteger.valueOf(999_999_999));
        BigInteger digits = ones.multiply(BigInteger.valueOf(123_456_789)).divide(BigInteger.TEN.pow(8));
        return new BigDecimal(digits.negate(), 3);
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

    private static Object gremlin(Connection conn, String text) {
        try (Statement st = conn.prepare(Database.LANG_GREMLIN, text, 0); Result r = st.execute(); Batch b = r.next()) {
            return b.getObject(0, 0);
        }
    }

    private static void gremlinKeys(Connection conn) {
        conn.execute("CREATE (:G {name: 'a', age: 1}), (:G {name: 'b', age: 2})").close();
        Map<Object, Object> byAge = new LinkedHashMap<>();
        byAge.put(1L, 1L);
        byAge.put(2L, 1L);
        Check.equal(byAge, gremlin(conn, "g.V().hasLabel('G').groupCount().by('age')"));
        Map<Object, Object> byNames = new LinkedHashMap<>();
        byNames.put(Collections.singletonList("a"), 1L);
        byNames.put(Collections.singletonList("b"), 1L);
        Check.equal(byNames, gremlin(conn, "g.V().hasLabel('G').groupCount().by(values('name').fold())"));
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
        ConstellationException unbound = Check.fails(ConstellationException.ERR_SEMANTIC, () -> {
            try (Statement st = conn.prepare("RETURN $missing")) {
                st.execute().close();
            }
        });
        Check.that(unbound.getMessage().contains("$missing"), unbound.getMessage());
        // The engine's bind calls return a code only: the binding names the parameter and the reason.
        ConstellationException extra = Check.fails(ConstellationException.ERR_ARGUMENT,
                () -> conn.execute("RETURN $x", Map.of("x", 1L, "extra", 2L)).close());
        Check.equal("CN_ERR_ARGUMENT: parameter 'extra': the statement has no such parameter", extra.getMessage());
        Check.equal("extra", extra.name());
        ConstellationException node = Check.fails(ConstellationException.ERR_UNSUPPORTED,
                () -> conn.execute("RETURN $n", Map.of("n", new Node(1, 1))).close());
        Check.that(node.getMessage().endsWith("a node, relationship or path cannot be a parameter"), node.getMessage());
    }

    private static void cancel(Connection conn) throws InterruptedException {
        String endless = "UNWIND range(1, 5000) AS a UNWIND range(1, 5000) AS b UNWIND range(1, 5000) AS c "
                + "RETURN count(*)";
        int[] second = {0};
        // Once the endless statement runs: a second call meets a busy connection, and a cancel reaches only the running
        // call, so not before its prepare (state 1) has ended.
        Thread canceller = new Thread(() -> {
            while (conn.progress().get("state") < 2) Thread.yield();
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
