package io.constellation;

/** Value types (CN_TYPE_*), as Result.columnTypes() and ValueWriter report them. */
public final class CnType {
    private CnType() {}

    public static final int ANY = 0;
    public static final int NULL = 1;
    public static final int BOOL = 2;
    public static final int INT64 = 3;
    public static final int FLOAT64 = 4;
    public static final int DECIMAL = 5;
    public static final int STRING = 6;
    public static final int BYTES = 7;
    public static final int DATE = 8;
    public static final int LOCAL_TIME = 9;
    public static final int TIME = 10;
    public static final int LOCAL_DATETIME = 11;
    public static final int DATETIME = 12;
    public static final int DURATION = 13;
    public static final int UUID = 14;
    public static final int VECTOR = 15;
    public static final int NODE = 16;
    public static final int RELATIONSHIP = 17;
    public static final int PATH = 18;
    public static final int LIST = 19;
    public static final int SET = 20;
    public static final int MAP = 21;
    public static final int RDF_TERM = 22;
    public static final int RDF_TRIPLE = 23;
    public static final int UNBOUND = 24;
    public static final int JSON = 25;
}
