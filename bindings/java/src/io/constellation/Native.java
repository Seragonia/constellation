package io.constellation;

import java.io.IOException;
import java.io.InputStream;
import java.nio.charset.StandardCharsets;
import java.nio.file.AccessDeniedException;
import java.nio.file.FileSystems;
import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.Paths;
import java.nio.file.StandardCopyOption;
import java.nio.file.attribute.PosixFilePermissions;
import java.security.MessageDigest;
import java.security.NoSuchAlgorithmException;
import java.util.Locale;

/** Loads the native library and declares its entry points. */
final class Native {
    private Native() {}

    /** The engine ABI (major << 16 | minor) this jar was built for. */
    static final int ABI = 0x00000001;
    static final String LIBRARY = System.mapLibraryName("constellation_jni");

    static {
        Path lib = System.getProperty("constellation.library.path") != null
                ? Paths.get(System.getProperty("constellation.library.path")) : extract();
        System.load(lib.toAbsolutePath().toString());
        int abi = abiVersion();
        if (abi != ABI)
            throw new UnsatisfiedLinkError("constellation: " + lib + " has engine ABI " + version(abi)
                    + ", this jar needs " + version(ABI));
    }

    private static String version(int abi) { return (abi >>> 16) + "." + (abi & 0xffff); }

    static String platform() {
        String os = System.getProperty("os.name").toLowerCase(Locale.ROOT);
        String arch = System.getProperty("os.arch").toLowerCase(Locale.ROOT);
        os = os.contains("win") ? "windows" : os.contains("mac") ? "macos" : "linux";
        arch = arch.equals("amd64") || arch.equals("x86_64") ? "x64" : arch.equals("aarch64") ? "arm64" : arch;
        return os + "-" + arch;
    }

    private static Path cacheRoot() {
        String explicit = System.getProperty("constellation.cache.dir");
        if (explicit != null) return Paths.get(explicit);
        String home = System.getProperty("user.home");
        if (platform().startsWith("windows") && System.getenv("LOCALAPPDATA") != null)
            return Paths.get(System.getenv("LOCALAPPDATA"), "constellation");
        if (platform().startsWith("macos")) return Paths.get(home, "Library", "Caches", "constellation");
        String xdg = System.getenv("XDG_CACHE_HOME");
        return xdg != null ? Paths.get(xdg, "constellation") : Paths.get(home, ".cache", "constellation");
    }

    static String sha256(byte[] data) {
        try {
            StringBuilder s = new StringBuilder();
            for (byte b : MessageDigest.getInstance("SHA-256").digest(data)) s.append(String.format("%02x", b & 0xff));
            return s.toString();
        } catch (NoSuchAlgorithmException e) {
            throw new AssertionError(e);
        }
    }

    private static byte[] resource(String name) throws IOException {
        try (InputStream in = Native.class.getResourceAsStream(name)) {
            if (in == null) throw new UnsatisfiedLinkError("constellation: no native library for " + platform());
            return in.readAllBytes();
        }
    }

    /** Extracts the jar's library into a private per-checksum directory and returns it once its checksum matches. */
    private static Path extract() {
        String base = "native/" + platform() + "/" + LIBRARY;
        try {
            String expected = new String(resource(base + ".sha256"), StandardCharsets.US_ASCII).trim();
            Path dir = cacheRoot().resolve("native").resolve(version(ABI) + "-" + expected.substring(0, 16));
            Path file = dir.resolve(LIBRARY);
            if (Files.isRegularFile(file) && sha256(Files.readAllBytes(file)).equals(expected)) return file;
            byte[] lib = resource(base);
            if (!sha256(lib).equals(expected))
                throw new UnsatisfiedLinkError("constellation: the jar's native library fails its checksum");
            boolean posix = FileSystems.getDefault().supportedFileAttributeViews().contains("posix");
            if (posix) Files.createDirectories(dir, PosixFilePermissions.asFileAttribute(
                    PosixFilePermissions.fromString("rwx------")));
            else Files.createDirectories(dir);
            Path tmp = posix ? Files.createTempFile(dir, "lib", ".tmp",
                    PosixFilePermissions.asFileAttribute(PosixFilePermissions.fromString("rw-------")))
                    : Files.createTempFile(dir, "lib", ".tmp");
            Files.write(tmp, lib);
            try {
                Files.move(tmp, file, StandardCopyOption.ATOMIC_MOVE, StandardCopyOption.REPLACE_EXISTING);
            } catch (AccessDeniedException e) {
                // Another process extracted the library first and loaded it, and Windows refuses to replace a loaded
                // library; the checksum below accepts that copy.
                Files.deleteIfExists(tmp);
                if (!Files.isRegularFile(file)) throw e;
            }
            if (!sha256(Files.readAllBytes(file)).equals(expected))
                throw new UnsatisfiedLinkError("constellation: " + file + " changed after extraction");
            return file;
        } catch (IOException e) {
            UnsatisfiedLinkError error = new UnsatisfiedLinkError("constellation: cannot extract " + base);
            error.initCause(e);
            throw error;
        }
    }

    static native int abiVersion();
    static native byte[] versionString();
    static native long open(byte[] path, byte[] tempDir, long[] options);
    static native void close(int kind, long handle);
    static native long[] stats(int which, long db);
    static native int[] openHandles(long db);
    static native void grant(long db, byte[] dir, int rights);
    static native void revokeAll(long db);
    static native long[] commitOutcome(long db, byte[] token);
    static native long[] readEvents(long db, int cap);
    static native void addTemplate(long db, byte[] name, int lang, byte[] text);
    static native long connect(long db);
    static native void cancel(long conn);
    static native void restrict(long conn, int mode);
    static native long[] progress(long conn);
    static native long prepare(long conn, int lang, byte[] text, int flags);
    static native long templatePrepare(long conn, byte[] name);
    static native long catalog(long conn, int which, int arg);
    static native void begin(long conn, int flags);
    static native long commit(long conn);
    static native void rollback(long conn);
    static native byte[] txnToken(long conn);
    static native byte[][] paramNames(long stmt);
    static native void setOption(long stmt, int option, long value);
    static native void setTextOption(long stmt, int option, byte[] value);
    static native void bindRecord(long stmt, byte[] name, byte[] record);
    static native void bindText(long stmt, byte[] name, int type, byte[] text);
    static native long bindWriter(long stmt, byte[] name);
    static native void writerScalar(long writer, byte[] record);
    /** The records in the first len bytes, each after its length in 4 bytes. */
    static native void writerScalars(long writer, byte[] records, int len);
    static native void writerBytes(long writer, byte[] buf, int off, int len);
    static native void writerLarge(long writer, int type, long length);
    static native void writerBegin(long writer, int event);
    static native void writerEnd(long writer);
    static native long bindStream(long stmt, byte[] name, HostStream stream, boolean sink);
    static native void releaseRef(long ref);
    static native long execute(long stmt);
    static native byte[][] columnNames(long result);
    static native int[] columnTypes(long result);
    static native long next(long result);
    static native long[] summary(long result);
    static native void arrowStream(long result, long address, int largeValues);
    static native int rows(long batch);
    static native byte[] value(long batch, int col, int row);
    static native void column(long batch, int kind, int col, Object dst, boolean[] nulls);
    static native long lobOpen(long batch, int col, int row);
    static native long lobSize(long lob);
    static native int lobRead(long lob, long offset, byte[] buf, int off, int len);
    static native long readerOpen(long batch, int col, int row);
    static native long elementOpen(long batch, byte[] element, int part, byte[] key);
    static native byte[] readerNext(long reader);
    static native void readerSkip(long reader);
    static native long readerLob(long reader);
}
