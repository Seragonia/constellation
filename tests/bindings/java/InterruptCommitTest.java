import io.constellation.Connection;
import io.constellation.ConstellationException;
import io.constellation.Database;

/** Thread.interrupt() never loses a queued commit's outcome, and stops a parked call with an interrupted cause. */
public final class InterruptCommitTest {
    // CN_TEST(u_java_interrupt_commit)
    public static void main(String[] args) throws Exception {
        try (Database db = Database.open(null); Connection conn = db.connect()) {
            // The stub's markers hold a commit until the interrupt or lose its outcome; the engine has no such hook.
            if (Database.version().startsWith("constellation-stub")) {
                conn.begin();
                conn.execute("CREATE ()").close();
                conn.prepare("RETURN $a /* stub:slow_commit */").close();
                interruptRunning(conn, Thread.currentThread());
                Check.that(conn.commit() > 0, "the commit returns its csn");
                Check.that(Thread.interrupted(), "the interrupt stays set");

                conn.begin();
                conn.prepare("RETURN $a /* stub:slow_commit stub:commit_unknown */").close();
                interruptRunning(conn, Thread.currentThread());
                ConstellationException unknown = Check.fails(ConstellationException.COMMIT_UNKNOWN, conn::commit);
                Check.that(Thread.interrupted(), "the interrupt stays set");
                Check.equal(1L, db.commitOutcome(unknown.token())[0]);
            }

            interruptRunning(conn, Thread.currentThread());
            ConstellationException cancelled = Check.fails(ConstellationException.ERR_CANCELLED,
                    () -> conn.execute("UNWIND range(1, 1000000000000000) AS i RETURN count(i)").next());
            Check.that(cancelled.getCause() instanceof InterruptedException, "interrupted cause");
            Check.that(Thread.interrupted(), "the interrupt stays set");
        }
        System.out.println("ok");
    }

    /** Interrupts target once a call runs on conn, so the interrupt lands inside that call. */
    private static void interruptRunning(Connection conn, Thread target) {
        Thread t = new Thread(() -> {
            while (conn.progress().get("state") == 0) Thread.yield();
            target.interrupt();
        });
        t.setDaemon(true);
        t.start();
    }
}
