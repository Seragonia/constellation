package io.constellation;

/** A duration with months, which java.time.Duration cannot hold. */
public final class CnDuration {
    private final long months, days, seconds;
    private final int nanos;

    public CnDuration(long months, long days, long seconds, int nanos) {
        this.months = months;
        this.days = days;
        this.seconds = seconds;
        this.nanos = nanos;
    }

    public long months() { return months; }
    public long days() { return days; }
    public long seconds() { return seconds; }
    public int nanos() { return nanos; }

    @Override
    public boolean equals(Object o) {
        if (!(o instanceof CnDuration)) return false;
        CnDuration d = (CnDuration) o;
        return months == d.months && days == d.days && seconds == d.seconds && nanos == d.nanos;
    }

    @Override
    public int hashCode() { return java.util.Objects.hash(months, days, seconds, nanos); }

    @Override
    public String toString() {
        java.math.BigDecimal s = java.math.BigDecimal.valueOf(seconds).add(java.math.BigDecimal.valueOf(nanos, 9));
        return "P" + months + "M" + days + "DT" + s.stripTrailingZeros().toPlainString() + "S";
    }
}
