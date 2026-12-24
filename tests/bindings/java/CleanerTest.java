import io.constellation.Connection;
import io.constellation.ConstellationException;
import io.constellation.Database;
import java.util.concurrent.atomic.AtomicReference;

/** A forgotten handle is reclaimed by the cleaner, and the cleaner never closes a handle a call is using. */
public final class CleanerTest {
    // CN_TEST(u_java_cleaner)
    public static void main(String[] args) throws Exception {
        try (Database db = Database.open(null)) {
            forget(db);
            Check.that(db.openHandles()[3] == 100, "100 statements open");
            while (db.openHandles()[3] > 0) {
                System.gc();
                Thread.sleep(20);
            }
            Check.equal(0, db.openHandles()[3]);

            AtomicReference<Throwable> outcome = new AtomicReference<>();
            Thread worker = new Thread(() -> {
                try {
                    // Never ends on its own: only the interrupt, before or during the call, stops it.
                    db.connect().execute("UNWIND range(1, 1000000000000000) AS i RETURN count(i)").next();
                } catch (Throwable t) {
                    outcome.set(t);
                }
            });
            worker.start();
            for (int i = 0; i < 25; i++) {
                System.gc();
                Thread.sleep(20);
            }
            worker.interrupt();
            worker.join();
            Throwable t = outcome.get();
            Check.that(t instanceof ConstellationException, String.valueOf(t));
            Check.equal(ConstellationException.ERR_CANCELLED, ((ConstellationException) t).code());
        }
        System.out.println("ok");
    }

    private static void forget(Database db) {
        Connection conn = db.connect();
        for (int i = 0; i < 100; i++) conn.prepare("RETURN $a");
    }
}
