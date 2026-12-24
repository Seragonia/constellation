import io.constellation.Connection;
import io.constellation.Database;
import io.constellation.Result;
import java.util.Collections;

/** The binding works beside another native library that exports the same engine and JNI symbol names. */
public final class OtherNativeTest {
    // CN_TEST(u_java_other_native)
    public static void main(String[] args) {
        System.load(System.getProperty("other.native"));
        // The other library answers "other native", so the binding called its own engine.
        Check.that(Database.version().startsWith("constellation"), Database.version());
        try (Database db = Database.open(null); Connection conn = db.connect();
                Result r = conn.execute("RETURN $a", Collections.singletonMap("a", 1L))) {
            Check.equal(1L, r.next().getObject(0, 0));
        }
        System.out.println("ok");
    }
}
