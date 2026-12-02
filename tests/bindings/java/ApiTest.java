import io.constellation.Batch;
import io.constellation.CnDuration;
import io.constellation.CnType;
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
import io.constellation.ValueWriter;
import java.io.ByteArrayInputStream;
import java.io.ByteArrayOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.math.BigDecimal;
import java.math.BigInteger;
import java.nio.charset.StandardCharsets;
import java.time.LocalDate;
import java.time.LocalDateTime;
import java.time.LocalTime;
import java.time.OffsetDateTime;
import java.time.OffsetTime;
import java.time.ZoneId;
import java.time.ZoneOffset;
import java.time.ZonedDateTime;
import java.util.Arrays;
import java.util.Collections;
import java.util.LinkedHashMap;
import java.util.Map;
import java.util.UUID;

/** The Java binding against the engine's C API, on every JDK the suite runs on. */
public final class ApiTest {
    // CN_TEST(x_api_roundtrip) CN_TEST(u_java_min_version)
    public static void main(String[] args) throws IOException {
        try (Database db = Database.open(null); Connection conn = db.connect()) {
            values(conn);
            largeValues(conn);
            writer(conn);
            results(conn);
            elements(conn);
            transactions(db, conn);
            streams(conn);
            catalog(db, conn);
            reports(db, conn);
        }
        closeOrder();
        System.out.println("ok " + Database.version() + " on " + System.getProperty("java.version"));
    }

    private static Object echo(Connection conn, Object value) {
        try (Result r = conn.execute("RETURN $a", Collections.singletonMap("a", value)); Batch b = r.next()) {
            return b.getObject(0, 0);
        }
    }

    private static void values(Connection conn) {
        Map<String, Object> map = new LinkedHashMap<>();
        map.put("k", Arrays.asList(1L, "two", null));
        map.put("", Collections.emptyMap());
        Object[] same = {null, true, Long.MIN_VALUE, Long.MAX_VALUE, 1.5, "", "été", new BigDecimal("-12.340"),
            BigDecimal.ZERO, LocalDate.of(2024, 2, 29), LocalTime.of(23, 59, 59, 999_999_999),
            OffsetTime.of(1, 2, 0, 1, ZoneOffset.ofHours(-5)), LocalDateTime.of(-50_000, 1, 1, 0, 0),
            OffsetDateTime.of(2024, 3, 31, 2, 30, 0, 0, ZoneOffset.ofHours(2)),
            ZonedDateTime.ofLocal(LocalDateTime.of(2024, 10, 27, 2, 30), ZoneId.of("Europe/Paris"), ZoneOffset.ofHours(1)),
            new CnDuration(14, -3, 7, 500), UUID.fromString("01234567-89ab-cdef-0123-456789abcdef"),
            CnVector.of(new float[] {1f, -2.5f}), new Node(1, 42), new Relationship(1, 7, 42, 43),
            new RdfTerm(RdfTerm.LITERAL, "chat", "", "fr", RdfTerm.DIR_NONE), Arrays.asList(1L, Arrays.asList(2.0)), map};
        for (Object v : same) Check.equal(v, echo(conn, v));
        Check.that(Arrays.equals(new byte[] {0, -1}, (byte[]) echo(conn, new byte[] {0, -1})), "bytes");
        Check.equal(7L, echo(conn, 7));
        Check.equal(new BigDecimal(BigInteger.TEN.pow(30)), echo(conn, BigInteger.TEN.pow(30)));
        try {
            echo(conn, new Object());
            throw new AssertionError("an Object was bound");
        } catch (IllegalArgumentException expected) {
            // no engine type for it
        }
    }

    private static void largeValues(Connection conn) throws IOException {
        StringBuilder text = new StringBuilder();
        for (int i = 0; i < 5000; i++) text.append('x');
        text.append('é');
        Check.equal(text.toString(), echo(conn, text.toString()));
        Check.equal(Arrays.asList("a", text.toString()), echo(conn, Arrays.asList("a", text.toString())));
        try (Statement st = conn.prepare("RETURN $a")) {
            byte[] data = new byte[3000];
            Arrays.fill(data, (byte) 1);
            st.bindStream("a", new ByteArrayInputStream(data), CnType.BYTES);
            try (Result r = st.execute(); Batch b = r.next()) {
                try {
                    b.getObject(0, 0, 100);
                    throw new AssertionError("no limit");
                } catch (ValueTooLargeException expected) {
                    // read it as a stream instead
                }
                try (InputStream in = b.openStream(0, 0)) {
                    Check.that(Arrays.equals(data, in.readAllBytes()), "stream");
                }
                Check.that(Arrays.equals(data, b.getBytes(0, 0)), "getBytes");
            }
        }
        try (Result r = conn.execute("RETURN $a", Collections.singletonMap("a", Arrays.asList(text.toString())));
                Batch b = r.next(); ValueReader reader = b.openReader(0, 0)) {
            Check.equal(ValueReader.LIST_BEGIN, reader.next());
            Check.equal(ValueReader.LARGE_SCALAR, reader.next());
            Check.that(reader.isLarge() && reader.value() == null, "large item");
            try (InputStream in = reader.openStream()) {
                Check.equal(text.toString(), new String(in.readAllBytes(), StandardCharsets.UTF_8));
            }
            Check.equal(ValueReader.LIST_END, reader.next());
            Check.equal(ValueReader.END, reader.next());
            Check.equal(0, reader.next());
        }
    }

    private static void writer(Connection conn) throws IOException {
        try (Statement st = conn.prepare("RETURN $m")) {
            try (ValueWriter w = st.bindWriter("m")) {
                w.beginMap().keyStream(new ByteArrayInputStream("clé".getBytes(StandardCharsets.UTF_8)))
                        .scalar(new BigDecimal("1.5")).key("n").beginList().end().end().end();
            }
            Map<String, Object> expected = new LinkedHashMap<>();
            expected.put("clé", new BigDecimal("1.5"));
            expected.put("n", Collections.emptyList());
            try (Result r = st.execute(); Batch b = r.next()) {
                Check.equal(expected, b.getObject(0, 0));
            }
        }
    }

    private static void results(Connection conn) {
        try (Statement st = conn.prepare("RETURN $a, $b")) {
            Check.equal(Arrays.asList("a", "b"), st.parameterNames());
            st.bindText("a", CnType.INT64, "-17");
            st.bindText("b", CnType.STRING, "17");
            try (Result r = st.execute(); Batch b = r.next()) {
                Check.equal(Arrays.asList("a", "b"), r.columnNames());
                Check.equal(-17L, b.getLong(0, 0));
                Check.equal("17", b.getString(1, 0));
                Check.fails(ConstellationException.ERR_TYPE, () -> b.getLong(1, 0));
                Check.that(r.next() == null, "one batch");
            }
            Check.fails(ConstellationException.ERR_ARGUMENT, () -> st.bindText("a", CnType.INT64, "x"));
            st.setOption(Statement.PRIORITY, 1);
            Check.fails(ConstellationException.ERR_ARGUMENT, () -> st.setOption(99, 0));
        }
        try (Result r = conn.execute("UNWIND range(1, 2500) AS i RETURN i")) {
            Check.that(Arrays.equals(new int[] {CnType.INT64}, r.columnTypes()), "declared type");
            Batch first = r.next();
            Batch second = r.next();
            Check.fails(ConstellationException.ERR_RESULT_CREDIT, r::next);
            long[] values = new long[first.rows()];
            boolean[] nulls = new boolean[first.rows()];
            first.getLongs(0, values, nulls);
            Check.equal(1024L, values[1023]);
            Check.that(!nulls[0], "not null");
            first.close();
            second.close();
            try (Batch last = r.next()) {
                Check.equal(452, last.rows());
            }
            Check.that(r.next() == null, "end");
            Check.equal(2500L, r.summary().get("rows"));
        }
        Statement owned;
        Batch kept;
        try (Result r = conn.execute("RETURN $a", Collections.singletonMap("a", "kept"))) {
            kept = r.next();
        }
        Check.equal("kept", kept.getObject(0, 0));
        kept.close();
        Check.fails(ConstellationException.ERR_HANDLE_CLOSED, () -> kept.getObject(0, 0));
        owned = conn.prepare("RETURN $a");
        owned.close();
        owned.close();
        Check.fails(ConstellationException.ERR_HANDLE_CLOSED, owned::execute);
    }

    private static void elements(Connection conn) {
        Node node = new Node(1, 9);
        try (Result r = conn.execute("RETURN $n", Collections.singletonMap("n", node)); Batch b = r.next()) {
            Check.equal(Collections.singletonList("Person"), b.labels(node));
            Check.equal(Collections.singletonMap("id", 9L), b.properties(node));
            Check.equal(9L, b.property(node, "id"));
            Check.equal(null, b.property(node, "missing"));
            Check.equal(Collections.singletonList("KNOWS"), b.labels(new Relationship(1, 2, 3, 4)));
        }
    }

    private static void transactions(Database db, Connection conn) {
        conn.begin();
        Check.equal(32, conn.transactionToken().bytes().length);
        Check.that(conn.commit() > 0, "csn");
        conn.begin();
        conn.prepare("RETURN $a /* stub:commit_unknown */").close();
        ConstellationException e = Check.fails(ConstellationException.COMMIT_UNKNOWN, conn::commit);
        Check.that(e.token() != null, "token");
        Check.equal(1L, db.commitOutcome(e.token())[0]);
        conn.begin(Connection.TXN_READ_ONLY);
        conn.rollback();
        Check.fails(ConstellationException.ERR_MISUSE, conn::commit);
    }

    private static void streams(Connection conn) {
        try (Statement st = conn.prepare("COPY x FROM $src")) {
            st.bindSource("src", new ByteArrayInputStream(new byte[2500]));
            try (Result r = st.execute(); Batch b = r.next()) {
                Check.equal(2500L, b.getLong(0, 0));
            }
        }
        ByteArrayOutputStream sink = new ByteArrayOutputStream();
        try (Statement st = conn.prepare("COPY (x) TO $out")) {
            st.bindSink("out", sink);
            st.execute().close();
        }
        Check.equal("stub export\nstub export\nstub export\n", sink.toString(StandardCharsets.UTF_8));
        IOException broken = new IOException("disk gone");
        try (Statement st = conn.prepare("COPY x FROM $src")) {
            st.bindSource("src", new InputStream() {
                @Override
                public int read() throws IOException { throw broken; }

                @Override
                public int read(byte[] b, int off, int len) throws IOException { throw broken; }
            });
            ConstellationException e = Check.fails(ConstellationException.ERR_IO, st::execute);
            Check.equal(broken, e.getSuppressed()[0]);
        }
    }

    private static void catalog(Database db, Connection conn) {
        db.addTemplate("echo", "RETURN $a");
        try (Statement st = conn.template("echo")) {
            st.bind("a", 5L);
            try (Result r = st.execute(); Batch b = r.next()) {
                Check.equal(5L, b.getObject(0, 0));
            }
        }
        try (Result r = conn.templates(); Batch b = r.next()) {
            Check.equal("RETURN $a", b.getObject(2, 0));
        }
        try (Result r = conn.grammar(Database.LANG_OPENCYPHER)) {
            Check.equal(Arrays.asList("kind", "name", "text"), r.columnNames());
        }
        try (Result r = conn.check(Connection.CHECK_PAGES)) {
            Check.that(r.next() == null, "no problems");
        }
    }

    private static void reports(Database db, Connection conn) {
        Check.equal(256L << 20, db.memoryStats().get("limit"));
        Check.equal(0L, db.health().get("halted"));
        Check.equal(0L, db.recoveryInfo().get("batches"));
        Check.equal(7L, db.readEvents()[0][4]);
        Check.that(db.openHandles()[2] >= 1, "one connection");
        Check.equal(0L, conn.progress().get("state"));
        db.grant(".", 1);
        db.revokeAll();
        Check.fails(ConstellationException.ERR_ARGUMENT, () -> db.grant("", 1));
        ConstellationException e = Check.fails(ConstellationException.ERR_SYNTAX, () -> conn.prepare("RETRUN 1"));
        Check.equal("RETRUN", e.name());
        Check.equal(Arrays.asList("RETURN", "UNWIND"), e.suggestions());
        Check.equal(0L, e.position());
        Check.equal("42001", e.languageCode());
        Check.that(e.getMessage().startsWith("CN_ERR_SYNTAX: "), e.getMessage());
        Check.fails(ConstellationException.ERR_ARGUMENT,
                () -> Database.open(null, new Database.Options().flags(0x02 | 0x04)));
    }

    private static void closeOrder() {
        Database db = Database.open(null);
        Connection conn = db.connect();
        Statement st = conn.prepare("RETURN $a");
        db.close();
        db.close();
        st.close();
        conn.close();
        Check.fails(ConstellationException.ERR_HANDLE_CLOSED, () -> conn.prepare("RETURN $a"));
    }
}
