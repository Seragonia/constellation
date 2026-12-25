# Fraud detection

Fraud often shows in the links between accounts: one phone behind several accounts, or money that comes back to where it started.

## Data

```cypher
CREATE (a1:Account {id: 1, owner: 'Ada'}), (a2:Account {id: 2, owner: 'Bo'}), (a3:Account {id: 3, owner: 'Cy'}),
       (a4:Account {id: 4, owner: 'Di'}), (a5:Account {id: 5, owner: 'Ed'}),
       (d1:Device {id: 'phone-1'}), (d2:Device {id: 'phone-2'}), (d3:Device {id: 'phone-3'}),
       (a1)-[:USES]->(d1), (a2)-[:USES]->(d2), (a3)-[:USES]->(d2), (a4)-[:USES]->(d2), (a5)-[:USES]->(d3),
       (a1)-[:SENT {amount: 40, day: 1}]->(a5),
       (a2)-[:SENT {amount: 900, day: 2}]->(a3),
       (a3)-[:SENT {amount: 880, day: 3}]->(a4),
       (a4)-[:SENT {amount: 870, day: 4}]->(a2),
       (a5)-[:SENT {amount: 15, day: 5}]->(a1)
```

## Devices with several accounts

```cypher
MATCH (d:Device)<-[:USES]-(a:Account)
WITH d, collect(a.owner) AS owners
WHERE size(owners) > 1
RETURN d.id AS device, owners
```

```text
device  | owners
phone-2 | ["Bo","Cy","Di"]
```

## Money that comes back

Cycles of three transfers where each one is later than the last and nearly as large:

```cypher
MATCH (a:Account)-[t1:SENT]->(b:Account)-[t2:SENT]->(c:Account)-[t3:SENT]->(a)
WHERE t1.day < t2.day AND t2.day < t3.day AND t2.amount > 0.9 * t1.amount AND t3.amount > 0.9 * t2.amount
RETURN [a.owner, b.owner, c.owner] AS ring, t1.amount AS sent, t3.amount AS returned
```

```text
ring             | sent | returned
["Bo","Cy","Di"] | 900  | 870
```

## Groups of linked accounts

Accounts are in one group when a chain of devices or transfers joins them.

```cypher
CALL algo.wcc(['Account', 'Device'], ['USES', 'SENT']) YIELD node, component
WITH component, node WHERE node:Account
WITH component, collect(node.owner) AS owners
RETURN owners, size(owners) AS accounts
ORDER BY accounts DESC
```

```text
owners           | accounts
["Bo","Cy","Di"] | 3
["Ada","Ed"]     | 2
```

## Check a new transfer

Run this before you accept a transfer. It asks how close the receiver is to an account you have marked.

```cypher
MATCH (a:Account {id: 3}) SET a:Flagged
```

```sh
constellation --param to=int:4 people.db "
MATCH p = shortestPath((:Account {id: \$to})-[:USES|SENT*..4]-(f:Flagged))
RETURN f.owner AS flagged, length(p) AS steps"
```

```text
flagged | steps
Cy      | 1
```

With many accounts, create a constraint on `Account.id`, so that the lookup does not read them all.
