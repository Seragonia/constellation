# RDF

A database holds an RDF 1.1 dataset beside its property graph. [SPARQL](query/sparql.md) queries it.

## Load files

```turtle title="people.ttl"
@prefix ex: <http://example.org/> .
@prefix foaf: <http://xmlns.com/foaf/0.1/> .

ex:ada  a foaf:Person ; foaf:name "Ada" ;  foaf:knows ex:alan .
ex:alan a foaf:Person ; foaf:name "Alan" ; foaf:knows ex:grace .
ex:grace a foaf:Person ; foaf:name "Grace" .
```

```cypher
COPY _ FROM 'people.ttl' {format: 'turtle'}
```

```text
rows_read | nodes_loaded | rels_loaded | quads_loaded | rows_rejected | duplicates_dropped | nodes_created
8         | 0            | 0           | 8            | 0             | 0                  | 0
```

`quads_loaded` counts the triples. `rdf_graph: 'http://example.org/g'` puts them in a named graph.

| Format | `format` |
|---|---|
| N-Triples, N-Quads | `ntriples`, `nquads` |
| Turtle, TriG | `turtle`, `trig` |
| RDF/XML | `rdfxml` |
| JSON-LD | `jsonld`. The context must be in the file |

SPARQL's own `LOAD <file:people.ttl>` works too.

## Query

```sparql
PREFIX foaf: <http://xmlns.com/foaf/0.1/>
SELECT ?name (COUNT(?friend) AS ?friends) WHERE {
  ?person foaf:name ?name .
  OPTIONAL { ?person foaf:knows+ ?friend }
}
GROUP BY ?name ORDER BY ?name
```

```text
name  | friends
Ada   | 2
Alan  | 1
Grace | 0
```

## Named graphs

```sparql
INSERT DATA { GRAPH <http://example.org/hr> { <http://example.org/ada> <http://example.org/salary> 5000 } }
```

```sparql
SELECT ?g ?person ?salary WHERE { GRAPH ?g { ?person <http://example.org/salary> ?salary } }
```

```text
g                     | person                 | salary
http://example.org/hr | http://example.org/ada | 5000
```

## Export

`COPY GRAPH` with an RDF format writes the dataset.

```sh
constellation people.db "COPY GRAPH TO 'data.nq' {format: 'nquads'}"
grep hr data.nq
```

```text
rows_written
9
<http://example.org/ada> <http://example.org/salary> "5000"^^<http://www.w3.org/2001/XMLSchema#integer> <http://example.org/hr> .
```

## Limits

RDF 1.2 is refused. Literals keep their exact text, so `"01"^^xsd:integer` comes back as it was written. The property graph and the RDF dataset do not see each other: to use the graph algorithms on RDF data, load it into the property graph as well.
