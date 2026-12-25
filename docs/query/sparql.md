# SPARQL

Constellation runs SPARQL 1.1 Query and Update over its RDF dataset. The examples run with `-l sparql`.

## Insert

```sparql
PREFIX ex: <http://example.org/>
PREFIX foaf: <http://xmlns.com/foaf/0.1/>
INSERT DATA {
  ex:ada   a foaf:Person ; foaf:name "Ada" ;   foaf:age 36 ; foaf:knows ex:alan .
  ex:alan  a foaf:Person ; foaf:name "Alan" ;  foaf:age 41 ; foaf:knows ex:grace .
  ex:grace a foaf:Person ; foaf:name "Grace" ; foaf:age 45 .
}
```

To load files, see [RDF](../rdf.md).

## Select

```sparql
PREFIX foaf: <http://xmlns.com/foaf/0.1/>
SELECT ?name ?age WHERE {
  ?person a foaf:Person ; foaf:name ?name ; foaf:age ?age .
  FILTER (?age > 40)
}
ORDER BY ?name
```

```text
name  | age
Alan  | 41
Grace | 45
```

## Paths

```sparql
PREFIX ex: <http://example.org/>
PREFIX foaf: <http://xmlns.com/foaf/0.1/>
SELECT ?name WHERE { ex:ada foaf:knows+/foaf:name ?name } ORDER BY ?name
```

```text
name
Alan
Grace
```

## Optional parts and aggregates

```sparql
PREFIX foaf: <http://xmlns.com/foaf/0.1/>
SELECT ?name (COUNT(?friend) AS ?friends) WHERE {
  ?person foaf:name ?name .
  OPTIONAL { ?person foaf:knows ?friend }
}
GROUP BY ?name ORDER BY ?name
```

```text
name  | friends
Ada   | 1
Alan  | 1
Grace | 0
```

## Other query forms

`ASK` returns one column, `boolean`.

```sparql
ASK { ?person <http://xmlns.com/foaf/0.1/name> "Ada" }
```

```text
boolean
true
```

`CONSTRUCT` and `DESCRIBE` return the columns `subject`, `predicate` and `object`.

## Update

```sparql
PREFIX foaf: <http://xmlns.com/foaf/0.1/>
DELETE { ?person foaf:age ?age }
INSERT { ?person foaf:age 37 }
WHERE  { ?person foaf:name "Ada" ; foaf:age ?age }
```

`LOAD`, `CLEAR`, `CREATE`, `DROP`, `COPY`, `MOVE`, `ADD` and `DELETE DATA` work too. A request with several operations is one transaction.

## Not supported

- `SERVICE` is refused, because the engine never opens a network connection. `SERVICE SILENT` gives one empty solution.
- SPARQL 1.2 and RDF 1.2 syntax are refused.
- Only simple entailment is available.
- Full-text search, vector search and graph algorithms work on the property graph only.
- 4 of the 539 W3C query evaluation tests fail. They are listed in [`w3c_eval_known.txt`](https://github.com/Seragonia/constellation/blob/main/tests/harness/adapters/w3c_eval_known.txt).
