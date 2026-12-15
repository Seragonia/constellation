import java.io.File;
import java.lang.ref.WeakReference;
import java.lang.reflect.InvocationTargetException;
import java.net.URL;
import java.net.URLClassLoader;
import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.Paths;
import java.util.stream.Stream;

/** The jar extracts its library to the cache, and a class loader that used it can unload and load it again. */
public final class UnloadTest {
    // CN_TEST(u_java_unload)
    public static void main(String[] args) throws Exception {
        System.clearProperty("constellation.library.path");
        // A non-ASCII cache directory: the library loads from a path that is not in the ANSI code page.
        System.setProperty("constellation.cache.dir",
                Paths.get(System.getProperty("constellation.cache.dir"), "é").toString());
        URL jar = new File(System.getProperty("constellation.jar")).toURI().toURL();
        WeakReference<ClassLoader> first = use(jar);
        long deadline = System.nanoTime() + 60_000_000_000L;
        while (first.get() != null && System.nanoTime() < deadline) collect();
        Check.that(first.get() == null, "the first class loader was unloaded");
        for (;;) {
            try {
                use(jar);
                break;
            } catch (UnsatisfiedLinkError e) {
                // The library unloads one collection after its class loader.
                if (System.nanoTime() > deadline) throw e;
                collect();
            }
        }
        Path cache = Paths.get(System.getProperty("constellation.cache.dir"), "native");
        try (Stream<Path> files = Files.walk(cache)) {
            Check.that(files.anyMatch(p -> p.getFileName().toString().equals(System.mapLibraryName("constellation_jni"))),
                    "the library is in the cache");
        }
        System.out.println("ok");
    }

    private static void collect() throws InterruptedException {
        System.gc();
        System.runFinalization();
        Thread.sleep(20);
    }

    /** Opens a database and runs a query through a new class loader, then drops everything. */
    private static WeakReference<ClassLoader> use(URL jar) throws Exception {
        try (URLClassLoader loader = new URLClassLoader(new URL[] {jar}, ClassLoader.getPlatformClassLoader())) {
            Class<?> database = loader.loadClass("io.constellation.Database");
            try {
                try (AutoCloseable db = (AutoCloseable) database.getMethod("open", String.class).invoke(null,
                        (Object) null); AutoCloseable conn = (AutoCloseable) database.getMethod("connect").invoke(db);
                        AutoCloseable result = (AutoCloseable) conn.getClass().getMethod("execute", String.class)
                                .invoke(conn, "UNWIND range(1, 10) AS i RETURN i")) {
                    Object batch = result.getClass().getMethod("next").invoke(result);
                    Check.equal(10, batch.getClass().getMethod("rows").invoke(batch));
                    ((AutoCloseable) batch).close();
                }
            } catch (InvocationTargetException e) {
                Throwable cause = e.getCause() instanceof ExceptionInInitializerError ? e.getCause().getCause()
                        : e.getCause();
                if (cause instanceof UnsatisfiedLinkError) throw (UnsatisfiedLinkError) cause;
                throw e;
            }
            return new WeakReference<>(loader);
        }
    }
}
