import io.constellation.Connection;
import io.constellation.ConstellationException;
import io.constellation.Database;
import io.constellation.Result;
import io.constellation.Statement;
import java.io.ByteArrayInputStream;
import java.io.ByteArrayOutputStream;
import java.io.InputStream;
import java.io.ObjectInputStream;
import java.io.ObjectOutputStream;
import java.io.OutputStream;

/** Engine errors become ConstellationException after the native call returns, with every field of cn_error. */
public final class ExceptionsTest {
    // CN_TEST(u_java_exceptions)
    public static void main(String[] args) throws Exception {
        try (Database db = Database.open(null); Connection conn = db.connect()) {
            ConstellationException e = Check.fails(ConstellationException.ERR_SYNTAX, () -> conn.prepare("RETRUN 1"));
            Check.equal(ConstellationException.PHASE_COMPILE, e.phase());
            Check.equal(ConstellationException.DIAG_SYNTAX, e.kind());
            Check.that(!e.retryable() && e.token() == null && e.getCause() == null, "plain syntax error");
            Check.equal("CN_ERR_SYNTAX", ConstellationException.codeName(e.code()));
            Check.equal("CN_COMMIT_UNKNOWN", ConstellationException.codeName(ConstellationException.COMMIT_UNKNOWN));
            Check.equal("CN_ERROR_9999", ConstellationException.codeName(9999));

            ByteArrayOutputStream bytes = new ByteArrayOutputStream();
            try (ObjectOutputStream out = new ObjectOutputStream(bytes)) {
                out.writeObject(e);
            }
            try (ObjectInputStream in = new ObjectInputStream(new ByteArrayInputStream(bytes.toByteArray()))) {
                ConstellationException copy = (ConstellationException) in.readObject();
                Check.equal(e.code(), copy.code());
                Check.equal(e.getMessage(), copy.getMessage());
            }

            ConstellationException unbound = Check.fails(ConstellationException.ERR_SEMANTIC, () -> {
                try (Statement st = conn.prepare("RETURN $missing")) {
                    st.execute();
                }
            });
            Check.equal("missing", unbound.name());

            RuntimeException thrown = new IllegalStateException("host bug");
            try (Statement st = conn.prepare("COPY P FROM $src {key: 'id', header: true}")) {
                st.bindSource("src", new InputStream() {
                    @Override
                    public int read() { throw thrown; }

                    @Override
                    public int read(byte[] b, int off, int len) { throw thrown; }
                });
                ConstellationException io = Check.fails(ConstellationException.ERR_IO, st::execute);
                Check.equal(thrown, io.getSuppressed()[0]);
            }
            if (Database.version().startsWith("constellation-stub")) {
                // The stub's own statement; EngineTest exports a query.
                try (Statement st = conn.prepare("COPY (x) TO $out")) {
                    st.bindSink("out", new OutputStream() {
                        @Override
                        public void write(int b) { throw thrown; }
                    });
                    Check.fails(ConstellationException.ERR_IO, st::execute);
                }
            }
            // The connection is still usable after host failures.
            try (Result r = conn.execute("UNWIND range(1, 3) AS i RETURN i")) {
                Check.equal(3, r.next().rows());
            }
            Check.fails(ConstellationException.ERR_RESULT_CREDIT, () -> {
                try (Result r = conn.execute("UNWIND range(1, 5000) AS i RETURN i")) {
                    for (int i = 0; i < 3; i++) r.next();
                }
            });
        }
        System.out.println("ok");
    }
}
