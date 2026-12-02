package io.constellation;

/** A node's identity; Batch.labels and Batch.properties read the rest. */
public final class Node {
    private final long graph, id;

    public Node(long graph, long id) {
        this.graph = graph;
        this.id = id;
    }

    public long graph() { return graph; }
    public long id() { return id; }

    @Override
    public boolean equals(Object o) { return o instanceof Node && graph == ((Node) o).graph && id == ((Node) o).id; }

    @Override
    public int hashCode() { return Long.hashCode(graph * 31 + id); }

    @Override
    public String toString() { return "Node(" + graph + ", " + id + ")"; }
}
