package io.constellation;

/** A relationship's identity and end nodes; Batch.labels gives its type, Batch.properties the rest. */
public final class Relationship {
    private final long graph, id, start, end;
    final long typeKey; // the engine's key for the type, which Batch.labels and Batch.properties need

    public Relationship(long graph, long id, long start, long end) { this(graph, id, start, end, 0); }

    Relationship(long graph, long id, long start, long end, long typeKey) {
        this.graph = graph;
        this.id = id;
        this.start = start;
        this.end = end;
        this.typeKey = typeKey;
    }

    public long graph() { return graph; }
    public long id() { return id; }
    public long start() { return start; }
    public long end() { return end; }

    @Override
    public boolean equals(Object o) {
        if (!(o instanceof Relationship)) return false;
        Relationship r = (Relationship) o;
        return graph == r.graph && id == r.id && start == r.start && end == r.end;
    }

    @Override
    public int hashCode() { return java.util.Objects.hash(graph, id, start, end); }
}
