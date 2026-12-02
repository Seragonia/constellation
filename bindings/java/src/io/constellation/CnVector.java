package io.constellation;

import java.util.Arrays;

/** A vector: element kind (F16, F32, F64, I8), dimension and little-endian element bytes. */
public final class CnVector {
    public static final int F16 = 1, F32 = 2, F64 = 3, I8 = 4;
    private final int element, dimension;
    private final byte[] data;

    public CnVector(int element, int dimension, byte[] data) {
        this.element = element;
        this.dimension = dimension;
        this.data = data.clone();
    }

    public static CnVector of(float[] v) {
        java.nio.ByteBuffer b = java.nio.ByteBuffer.allocate(4 * v.length).order(java.nio.ByteOrder.LITTLE_ENDIAN);
        for (float f : v) b.putFloat(f);
        return new CnVector(F32, v.length, b.array());
    }

    public int element() { return element; }
    public int dimension() { return dimension; }
    public byte[] data() { return data.clone(); }

    @Override
    public boolean equals(Object o) {
        return o instanceof CnVector && element == ((CnVector) o).element && dimension == ((CnVector) o).dimension
                && Arrays.equals(data, ((CnVector) o).data);
    }

    @Override
    public int hashCode() { return 31 * (31 * element + dimension) + Arrays.hashCode(data); }
}
