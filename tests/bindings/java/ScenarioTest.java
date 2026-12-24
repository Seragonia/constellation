import io.constellation.Batch;
import io.constellation.CnDuration;
import io.constellation.Connection;
import io.constellation.ConstellationException;
import io.constellation.Database;
import io.constellation.Result;
import io.constellation.Statement;
import java.io.ByteArrayInputStream;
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
import java.time.OffsetTime;
import java.time.ZoneOffset;
import java.time.ZonedDateTime;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.HashMap;
import java.util.List;
import java.util.Map;
import java.util.StringJoiner;
import java.util.zip.CRC32;

/** The Java runner of tests/bindings/scenarios.txt (x_api_scenarios), the script the C and Python runners also run. */
public final class ScenarioTest {
    private static final int LONG = 64;
    private static final Map<String, Integer> TYPES = Map.of("NULL", 1, "BOOL", 2, "INT64", 3, "FLOAT64", 4,
            "DECIMAL", 5, "STRING", 6, "DATE", 8, "DATETIME", 12, "JSON", 25);
    private static final String[] EVENTS = {"", "STMT_END", "GRANT_WAIT", "SPILL", "COMMIT", "CHECKPOINT"};
    private static final String[] KINDS = {"", "database", "connection", "statement", "builder", "result", "batch"};

    // CN_TEST(x_api_scenarios)
    public static void main(String[] args) throws Exception {
        if (Database.version().startsWith("constellation-stub")) {
            System.out.println("skipped: needs the engine");
            return;
        }
        Path script = Paths.get(System.getProperty("constellation.tests"), "scenarios.txt");
        Path dir = Files.createDirectories(
                Paths.get(System.getProperty("java.io.tmpdir"), "cn-scenario-" + ProcessHandle.current().pid()));
        Run run = null;
        int number = 0, steps = 0;
        for (String line : Files.readAllLines(script, StandardCharsets.UTF_8)) {
            number++;
            if (line.isEmpty() || line.startsWith("#")) continue;
            if (line.startsWith("scenario ")) {
                if (run != null) run.close();
                run = new Run(dir.resolve(line.substring(9) + ".cndb"));
                continue;
            }
            String error = null, step = line;
            if (line.startsWith("!")) {
                error = line.substring(1, line.indexOf(' '));
                step = line.substring(line.indexOf(' ') + 1);
            }
            steps++;
            try {
                run.step(step);
                Check.that(error == null, "line " + number + ": expected " + error);
            } catch (ConstellationException e) {
                int want = error == null ? -1 : ConstellationException.class.getField(error).getInt(null);
                if (e.code() != want) throw new AssertionError("line " + number + ": " + e, e);
                run.error = e;
            }
        }
        run.close();
        Check.that(steps > 100, "the script ran");
    }

    private static final class Run {
        private final Path file;
        private final Database database;
        private final Map<String, AutoCloseable> names = new HashMap<>();
        private final List<AutoCloseable> made = new ArrayList<>();
        private final List<Thread> cancellers = new ArrayList<>();
        private ConstellationException error;

        Run(Path file) throws Exception {
            Files.deleteIfExists(file);
            this.file = file;
            database = Database.open(file.toString(), new Database.Options().flags(Database.OPEN_CREATE | Database.OPEN_ALLOW_UNVERIFIED_FS));
        }

        private <T extends AutoCloseable> T name(String name, T handle) {
            names.put(name, handle);
            made.add(handle);
            return handle;
        }

        @SuppressWarnings("unchecked")
        private <T> T get(String name) {
            return (T) names.get(name);
        }

        void step(String line) throws Exception {
            String[] w = line.split(" ");
            switch (w[0]) {
                case "connect": name(w[1], database.connect()); break;
                case "begin": this.<Connection>get(w[1]).begin(); break;
                case "commit": this.<Connection>get(w[1]).commit(); break;
                case "rollback": this.<Connection>get(w[1]).rollback(); break;
                case "cancel": {
                    Connection conn = get(w[1]);
                    long ms = Long.parseLong(w[2]);
                    // The first statement to run on conn after ms: a cancel reaches only the running call, and the
                    // prepare (state 1) is one of its own.
                    Thread t = new Thread(() -> {
                        try {
                            Thread.sleep(ms);
                        } catch (InterruptedException e) {
                            return;
                        }
                        while (conn.progress().get("state") < 2) Thread.yield();
                        conn.cancel();
                    });
                    cancellers.add(t);
                    t.start();
                    break;
                }
                case "prepare": {
                    String[] p = line.split(" ", 4);
                    name(p[1], this.<Connection>get(p[2]).prepare(p[3]));
                    break;
                }
                case "bind": {
                    String[] p = line.split(" ", 5);
                    this.<Statement>get(p[1]).bindText(p[2], TYPES.get(p[3]), p[4]);
                    break;
                }
                case "execute": name(w[1], this.<Statement>get(w[2]).execute()); break;
                case "next": {
                    Batch b = this.<Result>get(w[2]).next();
                    Check.that(b != null, "a batch");
                    name(w[1], b);
                    if (w[3].equals("*")) Check.that(b.rows() > 0, "rows");
                    else Check.equal(Integer.parseInt(w[3]), b.rows());
                    break;
                }
                case "eof": Check.that(this.<Result>get(w[1]).next() == null, "the end"); break;
                case "value": {
                    String[] p = line.split(" ", 5);
                    Batch b = get(p[1]);
                    Check.equal(p[4], text(b.getObject(Integer.parseInt(p[2]), Integer.parseInt(p[3]))));
                    break;
                }
                case "labels":
                case "properties": {
                    String[] p = line.split(" ", 5);
                    Batch b = get(p[1]);
                    Object element = b.getObject(Integer.parseInt(p[2]), Integer.parseInt(p[3]));
                    Check.equal(p[4], text(w[0].equals("labels") ? b.labels(element) : b.properties(element)));
                    break;
                }
                case "read": {
                    String[] p = line.split(" ", 6);
                    Batch b = get(p[1]);
                    try (InputStream in = b.openStream(Integer.parseInt(p[2]), Integer.parseInt(p[3]))) {
                        Check.equal(Long.parseLong(p[4]), in.skip(Long.parseLong(p[4])));
                        Check.equal(p[5], "\"" + new String(in.readAllBytes(), StandardCharsets.UTF_8) + "\"");
                    }
                    break;
                }
                case "release":
                case "close": this.<AutoCloseable>get(w[1]).close(); break;
                case "template": {
                    String[] p = line.split(" ", 3);
                    database.addTemplate(p[1], p[2]);
                    break;
                }
                case "use": name(w[1], this.<Connection>get(w[2]).template(w[3])); break;
                case "templates": name(w[1], this.<Connection>get(w[2]).templates()); break;
                case "grammar": name(w[1], this.<Connection>get(w[2]).grammar(Database.LANG_OPENCYPHER)); break;
                case "restrict":
                    this.<Connection>get(w[1]).restrict(Connection.class.getField(w[2]).getInt(null));
                    break;
                case "source": {
                    String[] p = line.split(" ", 4);
                    byte[] data = p[3].replace("\\n", "\n").getBytes(StandardCharsets.UTF_8);
                    this.<Statement>get(p[1]).bindSource(p[2], new ByteArrayInputStream(data));
                    break;
                }
                case "diag":
                    Check.equal(ConstellationException.class.getField("DIAG_" + w[1]).getInt(null), error.kind());
                    Check.equal(w[2], error.name().isEmpty() ? "-" : error.name());
                    Check.equal(Arrays.asList(w).subList(3, w.length), error.suggestions());
                    break;
                case "events": {
                    int kind = Arrays.asList(EVENTS).indexOf(w[1]);
                    boolean found = false;
                    for (long[][] got = database.readEvents(); ; got = database.readEvents()) {
                        for (int i = 0; i < got.length - 1; i++) found |= got[i][1] == kind;
                        if (got.length - 1 < 16) break;
                    }
                    Check.that(kind > 0 && found, "an event " + w[1]);
                    break;
                }
                case "handles":
                    Check.equal(Integer.parseInt(w[2]), database.openHandles()[Arrays.asList(KINDS).indexOf(w[1])]);
                    break;
                default: throw new AssertionError("unknown verb " + w[0]);
            }
        }

        void close() throws Exception {
            for (Thread t : cancellers) t.join();
            for (int i = made.size() - 1; i >= 0; i--) made.get(i).close();
            database.close();
            Files.delete(file);
        }
    }

    private static String clock(long nanos) {
        long s = nanos / 1_000_000_000L;
        return String.format("%02d:%02d:%02d.%09d", s / 3600, s / 60 % 60, s % 60, nanos % 1_000_000_000L);
    }

    private static String day(LocalDate d) {
        return String.format("%04d-%02d-%02d", d.getYear(), d.getMonthValue(), d.getDayOfMonth());
    }

    private static String offset(ZoneOffset offset) {
        int s = offset.getTotalSeconds(), a = Math.abs(s);
        return String.format("%c%02d:%02d", s < 0 ? '-' : '+', a / 3600, a / 60 % 60);
    }

    private static String sized(String tag, byte[] raw, String small) {
        if (raw.length <= LONG) return small;
        CRC32 crc = new CRC32();
        crc.update(raw);
        return String.format("%s#%d:%08x", tag, raw.length, crc.getValue());
    }

    static String text(Object v) {
        if (v == null) return "null";
        if (v instanceof Boolean || v instanceof Long) return v.toString();
        if (v instanceof Double) return String.format("f:%016x", Double.doubleToRawLongBits((Double) v));
        if (v instanceof BigDecimal) return "d:" + ((BigDecimal) v).toPlainString();
        if (v instanceof String) {
            String s = (String) v;
            return sized("s", s.getBytes(StandardCharsets.UTF_8), "\"" + s + "\"");
        }
        if (v instanceof byte[]) {
            StringBuilder hex = new StringBuilder("x:");
            for (byte b : (byte[]) v) hex.append(String.format("%02x", b));
            return sized("x", (byte[]) v, hex.toString());
        }
        if (v instanceof LocalDate) return "date:" + day((LocalDate) v);
        if (v instanceof LocalTime) return "ltime:" + clock(((LocalTime) v).toNanoOfDay());
        if (v instanceof OffsetTime) {
            OffsetTime t = (OffsetTime) v;
            return "time:" + clock(t.toLocalTime().toNanoOfDay()) + offset(t.getOffset());
        }
        if (v instanceof LocalDateTime) {
            LocalDateTime t = (LocalDateTime) v;
            return "ldt:" + day(t.toLocalDate()) + "T" + clock(t.toLocalTime().toNanoOfDay());
        }
        if (v instanceof OffsetDateTime) {
            OffsetDateTime t = (OffsetDateTime) v;
            return "dt:" + day(t.toLocalDate()) + "T" + clock(t.toLocalTime().toNanoOfDay()) + offset(t.getOffset());
        }
        if (v instanceof ZonedDateTime) {
            ZonedDateTime t = (ZonedDateTime) v;
            return "dt:" + day(t.toLocalDate()) + "T" + clock(t.toLocalTime().toNanoOfDay()) + offset(t.getOffset()) + "["
                    + t.getZone().getId() + "]";
        }
        if (v instanceof CnDuration) {
            CnDuration d = (CnDuration) v;
            return "dur:" + d.months() + "," + d.days() + "," + d.seconds() + "," + d.nanos();
        }
        if (v instanceof List) {
            StringJoiner j = new StringJoiner(",", "[", "]");
            for (Object item : (List<?>) v) j.add(text(item));
            return j.toString();
        }
        if (v instanceof Map) {
            StringJoiner j = new StringJoiner(",", "{", "}");
            for (Map.Entry<?, ?> e : ((Map<?, ?>) v).entrySet()) j.add(e.getKey() + ":" + text(e.getValue()));
            return j.toString();
        }
        return "?" + v.getClass().getSimpleName();
    }
}
