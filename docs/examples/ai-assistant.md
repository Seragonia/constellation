# Knowledge graph for an AI assistant

An assistant answers better when it gets the right facts with the question. This program stores documents, their chunks and the products they mention. For a question it finds chunks by meaning and by words, then follows the graph to add what is related.

The vectors here have 3 numbers, written by hand. In your program they come from an embedding model.

```python
import constellation as cn

CHUNKS = [
    {"id": 1, "doc": "Install guide", "text": "The X100 router needs firmware 2.1 for mesh mode.",
     "vector": [0.9, 0.1, 0.1], "mentions": ["X100"]},
    {"id": 2, "doc": "Install guide", "text": "Hold the reset button for ten seconds to restore the X100.",
     "vector": [0.2, 0.9, 0.1], "mentions": ["X100"]},
    {"id": 3, "doc": "Release notes", "text": "Firmware 2.1 fixes the mesh dropouts seen with the E20 extender.",
     "vector": [0.8, 0.2, 0.3], "mentions": ["X100", "E20"]},
    {"id": 4, "doc": "Store page", "text": "The E20 extender covers 120 square meters.",
     "vector": [0.1, 0.1, 0.9], "mentions": ["E20"]},
]

LOAD = """
UNWIND $chunks AS row
MERGE (d:Document {title: row.doc})
CREATE (c:Chunk {id: row.id, text: row.text, embedding: vector(row.vector, 'f32')})-[:PART_OF]->(d)
WITH c, row
UNWIND row.mentions AS name
MERGE (p:Product {name: name})
CREATE (c)-[:MENTIONS]->(p)
"""

BY_MEANING = """
CALL vector.search_exact('Chunk', 'embedding', $vector, 2, 'cosine') YIELD node
RETURN node.id
"""

BY_WORDS = """
CALL fts.search('chunk_text', $words, 2) YIELD node
RETURN node.id
"""

CONTEXT = """
MATCH (c:Chunk)-[:PART_OF]->(d:Document)
WHERE c.id IN $ids
RETURN d.title, c.text, COLLECT { MATCH (c)-[:MENTIONS]->(p:Product) RETURN p.name ORDER BY p.name }
ORDER BY c.id
"""

RELATED = """
MATCH (c:Chunk)-[:MENTIONS]->(:Product)<-[:MENTIONS]-(other:Chunk)
WHERE c.id IN $ids AND NOT other.id IN $ids
RETURN DISTINCT other.text
"""

with cn.open("assistant.db", memory_limit=256 << 20) as db, db.connect() as conn:
    conn.execute(LOAD, {"chunks": CHUNKS}).close()
    conn.execute("CREATE FULLTEXT INDEX chunk_text FOR (c:Chunk) ON EACH [c.text]").close()

    # The question: "Why does mesh mode drop?"
    question = {"vector": [0.85, 0.15, 0.2], "words": "mesh dropouts"}
    ids = set()
    with conn.execute(BY_MEANING, {"vector": question["vector"]}) as result:
        ids |= {row[0] for row in result.fetchall()}
    with conn.execute(BY_WORDS, {"words": question["words"]}) as result:
        ids |= {row[0] for row in result.fetchall()}

    with conn.execute(CONTEXT, {"ids": sorted(ids)}) as result:
        for title, text, products in result.fetchall():
            print(f"[{title}] {text} {products}")
    with conn.execute(RELATED, {"ids": sorted(ids)}) as result:
        for (text,) in result.fetchall():
            print("related:", text)
```

```text
[Install guide] The X100 router needs firmware 2.1 for mesh mode. ['X100']
[Release notes] Firmware 2.1 fixes the mesh dropouts seen with the E20 extender. ['E20', 'X100']
related: Hold the reset button for ten seconds to restore the X100.
related: The E20 extender covers 120 square meters.
```

The printed lines are what you put in the prompt.

## Let the model write queries

A model can write openCypher itself. Give it a connection that cannot change anything, and return the error message to it when a query fails. The message has the position and close names.

```python
import constellation as cn

def run_generated(conn, text):
    try:
        with conn.execute(text) as result:
            return result.fetchall(max_rows=100)
    except cn.Error as error:
        return f"{error}. Did you mean {', '.join(error.suggestions)}?" if error.suggestions else str(error)

with cn.open("assistant.db", memory_limit=256 << 20) as db, db.connect() as conn:
    conn.restrict(cn.CONN_READ_ONLY)
    print(run_generated(conn, "MATCH (p:Product)<-[:MENTIONS]-(chunk) RETURN p.name, count(chnk)"))
    print(run_generated(conn, "MATCH (p:Product)<-[:MENTIONS]-(chunk) RETURN p.name, count(chunk) ORDER BY p.name"))
```

```text
CN_ERR_SEMANTIC: variable not defined. Did you mean chunk?
[('E20', 2), ('X100', 3)]
```

[Restricting access](../access.md) has more settings for statements you do not trust.
