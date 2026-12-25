# Quick start

This page builds a small graph of people and companies in the shell and queries it. You need the shell from [Installation](installation.md) on your `PATH`.

## Load a graph

Save these three files.

```csv title="people.csv"
id,name,age
1,Ada,36
2,Alan,41
3,Grace,45
4,Linus,30
5,Margaret,38
```

```csv title="companies.csv"
id,name,city
1,Acme,London
2,Globex,Paris
```

```csv title="works_at.csv"
person,company,role
1,1,Engineer
2,1,Engineer
3,2,Director
4,2,Engineer
```

Load them into a new database, `people.db`. One `COPY` takes several files and commits once.

```sh
constellation people.db "
COPY Person FROM 'people.csv' {header: true, key: 'id'},
     Company FROM 'companies.csv' {header: true, key: 'id'},
     WORKS_AT FROM 'works_at.csv' {header: true, from: 'person', from_label: 'Person', to: 'company', to_label: 'Company'}"
```

```text
rows_read | nodes_loaded | rels_loaded | quads_loaded | rows_rejected | duplicates_dropped | nodes_created
11        | 7            | 4           | 0            | 0             | 0                  | 0
```

## Query it

Start the shell with `constellation people.db` and type a statement at the `cn>` prompt. End it with `;`.

```cypher
MATCH (p:Person)-[w:WORKS_AT]->(c:Company)
WHERE c.city = 'Paris'
RETURN p.name AS name, w.role AS role, c.name AS company
ORDER BY name
```

```text
name  | role     | company
Grace | Director | Globex
Linus | Engineer | Globex
```

## Change it

```cypher
MATCH (a:Person {name: 'Ada'}), (g:Person {name: 'Grace'})
CREATE (a)-[:KNOWS {since: 2019}]->(g)
```

```cypher
MATCH (a:Person {name: 'Ada'})-[:KNOWS]->(friend)-[:WORKS_AT]->(c)
RETURN friend.name, c.name
```

```text
friend.name | c.name
Grace       | Globex
```

Each statement is a transaction of its own. When it returns, its changes are on disk.

## Use it from Python

```python
import constellation as cn

with cn.open("people.db") as db, db.connect() as conn:
    with conn.execute("MATCH (p:Person) WHERE p.age > $age RETURN p.name, p.age", {"age": 37}) as result:
        for name, age in result.fetchall():
            print(name, age)
```

```text
Alan 41
Grace 45
Margaret 38
```

Close the shell first: one process at a time can write to a database file.

## Next steps

- [Data model](data-model.md): nodes, relationships and value types.
- [openCypher](query/opencypher.md): the main query language.
- [Import](import.md): Parquet, JSON, Arrow and RDF files.
- Complete examples: [AI assistant](examples/ai-assistant.md), [fraud](examples/fraud.md), [dependency impact](examples/dependency-impact.md).
