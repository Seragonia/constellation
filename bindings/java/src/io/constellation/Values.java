package io.constellation;

import java.math.BigDecimal;
import java.math.BigInteger;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.nio.CharBuffer;
import java.nio.charset.CharacterCodingException;
import java.nio.charset.CodingErrorAction;
import java.nio.charset.StandardCharsets;
import java.time.DateTimeException;
import java.time.LocalDate;
import java.time.LocalDateTime;
import java.time.LocalTime;
import java.time.OffsetDateTime;
import java.time.OffsetTime;
import java.time.ZoneId;
import java.time.ZoneOffset;
import java.time.ZonedDateTime;
import java.util.UUID;

/** Value records (bindings/common/cn_record.h) to Java objects and back; a value Java cannot hold exactly throws. */
final class Values {
    private Values() {}

    static final Object CONTAINER = new Object();
    static final Object LARGE = new Object();

    static String utf8(byte[] b) {
        if (b == null) return null;
        try {
            return StandardCharsets.UTF_8.newDecoder().onMalformedInput(CodingErrorAction.REPORT)
                    .onUnmappableCharacter(CodingErrorAction.REPORT).decode(ByteBuffer.wrap(b)).toString();
        } catch (CharacterCodingException e) {
            throw unrepresentable("invalid UTF-8 from the engine");
        }
    }

    static byte[] utf8(String s) {
        try {
            ByteBuffer b = StandardCharsets.UTF_8.newEncoder().onMalformedInput(CodingErrorAction.REPORT)
                    .onUnmappableCharacter(CodingErrorAction.REPORT).encode(CharBuffer.wrap(s));
            byte[] out = new byte[b.remaining()];
            b.get(out);
            return out;
        } catch (CharacterCodingException e) {
            throw new IllegalArgumentException("string is not valid Unicode (lone surrogate)", e);
        }
    }

    static ConstellationException unrepresentable(String what) {
        return new ConstellationException(ConstellationException.ERR_TYPE_UNREPRESENTABLE, what);
    }

    /** A large scalar from its lob bytes; a large decimal's lob is its text. */
    static Object large(int type, byte[] b) {
        if (type == CnType.STRING) return utf8(b);
        if (type == CnType.BYTES) return b;
        if (type == CnType.DECIMAL) return decimal(new String(b, StandardCharsets.US_ASCII));
        throw unrepresentable("large value of type " + type + " has no Java object; use openStream()");
    }

    private static BigDecimal decimal(String text) {
        int start = text.startsWith("-") ? 1 : 0, point = text.indexOf('.');
        String digits = point < 0 ? text.substring(start) : text.substring(start, point) + text.substring(point + 1);
        BigInteger unscaled = integer(digits, 0, digits.length());
        return new BigDecimal(start == 1 ? unscaled.negate() : unscaled, point < 0 ? 0 : text.length() - point - 1);
    }

    /** The JDK parses digits in quadratic time, a minute for a million; two halves and a product are not. */
    private static BigInteger integer(String digits, int from, int to) {
        if (to - from <= 1000) return new BigInteger(digits.substring(from, to));
        int low = (to - from) / 2;
        return integer(digits, from, to - low).multiply(BigInteger.TEN.pow(low)).add(integer(digits, to - low, to));
    }

    static int type(byte[] rec) {
        return ByteBuffer.wrap(rec, 4, 4).order(ByteOrder.LITTLE_ENDIAN).getInt();
    }

    private static boolean isContainer(int type) {
        return type == CnType.LIST || type == CnType.SET || type == CnType.MAP || type == CnType.PATH
                || type == CnType.RDF_TRIPLE;
    }

    /** A large scalar or key; a large container is read by its own events. */
    static boolean isLarge(byte[] rec) {
        return ByteBuffer.wrap(rec, 8, 4).order(ByteOrder.LITTLE_ENDIAN).getInt() != 0 && !isContainer(type(rec));
    }

    private static byte[] take(ByteBuffer b, long n) {
        if (n < 0 || n > b.remaining()) throw unrepresentable("malformed value record");
        byte[] out = new byte[(int) n];
        b.get(out);
        return out;
    }

    /** Decodes a record that follows a 4-byte event prefix; containers give CONTAINER. */
    static Object decode(byte[] rec) {
        ByteBuffer b = ByteBuffer.wrap(rec, 4, rec.length - 4).order(ByteOrder.LITTLE_ENDIAN);
        int type = b.getInt();
        if (b.getInt() != 0) return isContainer(type) ? CONTAINER : LARGE;
        try {
            switch (type) {
                case CnType.NULL:
                case CnType.UNBOUND:
                    return null;
                case CnType.BOOL:
                    return b.get() != 0;
                case CnType.INT64:
                    return b.getLong();
                case CnType.FLOAT64:
                    return Double.longBitsToDouble(b.getLong());
                case CnType.STRING:
                    return utf8(take(b, b.getLong()));
                case CnType.BYTES:
                    return take(b, b.getLong());
                case CnType.DECIMAL: {
                    long scale = b.getLong();
                    boolean negative = b.get() != 0;
                    BigInteger digits = new BigInteger(new String(take(b, b.getLong()), StandardCharsets.US_ASCII));
                    if (scale != (int) scale) throw unrepresentable("decimal scale " + scale + " exceeds BigDecimal");
                    return new BigDecimal(negative ? digits.negate() : digits, (int) scale);
                }
                case CnType.DURATION:
                    return new CnDuration(b.getLong(), b.getLong(), b.getLong(), b.getInt());
                case CnType.UUID:
                    return new UUID(b.order(ByteOrder.BIG_ENDIAN).getLong(), b.getLong());
                case CnType.VECTOR: {
                    int element = b.getInt();
                    int dim = b.getInt();
                    return new CnVector(element, dim, take(b, b.remaining()));
                }
                case CnType.NODE:
                    return new Node(b.getLong(), b.getLong());
                case CnType.RELATIONSHIP:
                    return new Relationship(b.getLong(), b.getLong(), b.getLong(), b.getLong(), b.getLong());
                case CnType.RDF_TERM: {
                    int kind = b.get();
                    int direction = b.get();
                    long lexical = b.getInt() & 0xffffffffL;
                    int datatype = b.getShort() & 0xffff;
                    int lang = b.getShort() & 0xffff;
                    return new RdfTerm(kind, utf8(take(b, lexical)), utf8(take(b, datatype)), utf8(take(b, lang)),
                            direction);
                }
                default:
                    if (type >= CnType.DATE && type <= CnType.DATETIME) return temporal(type, b);
                    return CONTAINER;
            }
        } catch (DateTimeException | ArithmeticException e) {
            throw unrepresentable("value out of the range of java.time: " + e.getMessage());
        }
    }

    private static Object temporal(int type, ByteBuffer b) {
        long days = b.getLong();
        long nanos = b.getLong();
        ZoneOffset offset = ZoneOffset.ofTotalSeconds(b.getInt());
        String zone = utf8(take(b, b.getInt() & 0xffffffffL));
        switch (type) {
            case CnType.DATE:
                return LocalDate.ofEpochDay(days);
            case CnType.LOCAL_TIME:
                return LocalTime.ofNanoOfDay(nanos);
            case CnType.TIME:
                return OffsetTime.of(LocalTime.ofNanoOfDay(nanos), offset);
            case CnType.LOCAL_DATETIME:
                return LocalDateTime.of(LocalDate.ofEpochDay(days), LocalTime.ofNanoOfDay(nanos));
            default: {
                LocalDateTime local = LocalDateTime.of(LocalDate.ofEpochDay(days), LocalTime.ofNanoOfDay(nanos));
                if (zone.isEmpty()) return OffsetDateTime.of(local, offset);
                ZonedDateTime zoned = ZonedDateTime.ofLocal(local, ZoneId.of(zone), offset);
                if (!zoned.getOffset().equals(offset) || !zoned.toLocalDateTime().equals(local))
                    throw unrepresentable("java.time has no offset " + offset + " in " + zone + " at " + local);
                return zoned;
            }
        }
    }

    /** The record of a scalar Java value, or null when value is a container. */
    static byte[] encode(Object v) {
        Rec r = new Rec();
        if (v == null) return r.head(CnType.NULL).done();
        if (v instanceof Boolean) return r.head(CnType.BOOL).u8((Boolean) v ? 1 : 0).done();
        if (v instanceof Long || v instanceof Integer || v instanceof Short || v instanceof Byte)
            return r.head(CnType.INT64).i64(((Number) v).longValue()).done();
        if (v instanceof Double || v instanceof Float)
            return r.head(CnType.FLOAT64).i64(Double.doubleToRawLongBits(((Number) v).doubleValue())).done();
        if (v instanceof String) return r.head(CnType.STRING).blob8(utf8((String) v)).done();
        if (v instanceof byte[]) return r.head(CnType.BYTES).blob8((byte[]) v).done();
        if (v instanceof BigInteger) {
            BigInteger i = (BigInteger) v;
            return i.bitLength() < 64 ? encode(i.longValue()) : encode(new BigDecimal(i));
        }
        if (v instanceof BigDecimal) {
            BigDecimal d = (BigDecimal) v;
            byte[] digits = d.unscaledValue().abs().toString().getBytes(StandardCharsets.US_ASCII);
            return r.head(CnType.DECIMAL).i64(d.scale()).u8(d.signum() < 0 ? 1 : 0).blob8(digits).done();
        }
        if (v instanceof LocalDate) return r.head(CnType.DATE).time(((LocalDate) v).toEpochDay(), 0, 0, "").done();
        if (v instanceof LocalTime)
            return r.head(CnType.LOCAL_TIME).time(0, ((LocalTime) v).toNanoOfDay(), 0, "").done();
        if (v instanceof OffsetTime) {
            OffsetTime t = (OffsetTime) v;
            return r.head(CnType.TIME).time(0, t.toLocalTime().toNanoOfDay(), t.getOffset().getTotalSeconds(), "")
                    .done();
        }
        if (v instanceof LocalDateTime) {
            LocalDateTime t = (LocalDateTime) v;
            return r.head(CnType.LOCAL_DATETIME).time(t.toLocalDate().toEpochDay(), t.toLocalTime().toNanoOfDay(), 0,
                    "").done();
        }
        if (v instanceof OffsetDateTime) {
            OffsetDateTime t = (OffsetDateTime) v;
            return r.head(CnType.DATETIME).time(t.toLocalDate().toEpochDay(), t.toLocalTime().toNanoOfDay(),
                    t.getOffset().getTotalSeconds(), "").done();
        }
        if (v instanceof ZonedDateTime) {
            ZonedDateTime t = (ZonedDateTime) v;
            // A fixed-offset id such as GMT+02:00 names no zone of the time zone database.
            ZoneId id = t.getZone();
            boolean offsetOnly = id instanceof ZoneOffset
                    || id.normalized() instanceof ZoneOffset && id.getId().matches("(GMT|UTC|UT)[+-].*");
            String zone = offsetOnly ? "" : id.getId();
            return r.head(CnType.DATETIME).time(t.toLocalDate().toEpochDay(), t.toLocalTime().toNanoOfDay(),
                    t.getOffset().getTotalSeconds(), zone).done();
        }
        if (v instanceof CnDuration) {
            CnDuration d = (CnDuration) v;
            // The engine keeps nanos in [0, 1e9); the carry into seconds keeps the value.
            long seconds = Math.addExact(d.seconds(), Math.floorDiv(d.nanos(), 1_000_000_000));
            return r.head(CnType.DURATION).i64(d.months()).i64(d.days()).i64(seconds)
                    .i32(Math.floorMod(d.nanos(), 1_000_000_000)).done();
        }
        if (v instanceof java.time.Duration) {
            java.time.Duration d = (java.time.Duration) v;
            return r.head(CnType.DURATION).i64(0).i64(0).i64(d.getSeconds()).i32(d.getNano()).done();
        }
        if (v instanceof UUID) {
            UUID u = (UUID) v;
            return r.head(CnType.UUID).be64(u.getMostSignificantBits()).be64(u.getLeastSignificantBits()).done();
        }
        if (v instanceof CnVector) {
            CnVector x = (CnVector) v;
            return r.head(CnType.VECTOR).i32(x.element()).i32(x.dimension()).raw(x.data()).done();
        }
        if (v instanceof Node) return r.head(CnType.NODE).i64(((Node) v).graph()).i64(((Node) v).id()).done();
        if (v instanceof Relationship) {
            Relationship x = (Relationship) v;
            return r.head(CnType.RELATIONSHIP).i64(x.graph()).i64(x.id()).i64(x.start()).i64(x.end()).i64(x.typeKey).done();
        }
        if (v instanceof RdfTerm) {
            RdfTerm t = (RdfTerm) v;
            byte[] lexical = utf8(t.lexical()), datatype = utf8(t.datatype()), lang = utf8(t.language());
            if (datatype.length > 0xffff || lang.length > 0xffff) throw new IllegalArgumentException("RDF term too long");
            return r.head(CnType.RDF_TERM).u8(t.kind()).u8(t.direction()).i32(lexical.length).i16(datatype.length)
                    .i16(lang.length).raw(lexical).raw(datatype).raw(lang).done();
        }
        if (v instanceof java.util.Collection || v instanceof java.util.Map || v.getClass().isArray()) return null;
        throw new IllegalArgumentException("no Constellation type for " + v.getClass().getName());
    }

    /** A little-endian record builder. */
    private static final class Rec {
        private ByteBuffer b = ByteBuffer.allocate(64).order(ByteOrder.LITTLE_ENDIAN);

        private Rec room(int n) {
            if (b.remaining() < n) {
                ByteBuffer grown = ByteBuffer.allocate(Math.max(2 * b.capacity(), b.position() + n))
                        .order(ByteOrder.LITTLE_ENDIAN);
                b.flip();
                grown.put(b);
                b = grown;
            }
            return this;
        }

        Rec head(int type) { return i32(type).i32(0); }
        Rec u8(int v) { room(1).b.put((byte) v); return this; }
        Rec i16(int v) { room(2).b.putShort((short) v); return this; }
        Rec i32(int v) { room(4).b.putInt(v); return this; }
        Rec i64(long v) { room(8).b.putLong(v); return this; }
        Rec be64(long v) { room(8).b.order(ByteOrder.BIG_ENDIAN).putLong(v).order(ByteOrder.LITTLE_ENDIAN); return this; }
        Rec raw(byte[] v) { room(v.length).b.put(v); return this; }
        Rec blob8(byte[] v) { return i64(v.length).raw(v); }

        Rec time(long days, long nanos, int offset, String zone) {
            byte[] z = utf8(zone);
            return i64(days).i64(nanos).i32(offset).i32(z.length).raw(z);
        }

        byte[] done() {
            byte[] out = new byte[b.position()];
            b.flip();
            b.get(out);
            return out;
        }
    }
}
