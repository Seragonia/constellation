package io.constellation;

/** A relationship's identity and end nodes; Batch.labels gives its type, Batch.properties the rest. */
public final class Relationship {
    private final long graph, id, start, end;

    public Relationship(long graph, long id, long start, long end) {
        this.graph = graph;
        this.id = id;
        this.start = start;
        this.end = end;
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
