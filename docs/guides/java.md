---
graph: true
---

# Java

The binding runs on Java 11 or later and loads the engine through JNI. [Installation](../installation.md#java-package) says how to build the jar.

## Open and query

```java
import io.constellation.*;
import java.util.Map;

public class Example {
    public static void main(String[] args) {
        Database.Options options = new Database.Options().memoryLimit(256L << 20);
        try (Database db = Database.open("people.db", options);
             Connection conn = db.connect();
             Result result = conn.execute(
                 "MATCH (p:Person) WHERE p.age > $age RETURN p.name, p.age ORDER BY p.age", Map.of("age", 37))) {
            for (Batch batch; (batch = result.next()) != null; batch.close())
                for (int row = 0; row < batch.rows(); row++)
                    System.out.println(batch.getString(0, row) + " " + batch.getLong(1, row));
        }
    }
}
```

```text
Margaret 38
Alan 41
Grace 45
```

```console
java -cp constellation.jar Example.java
```

A result comes in batches. Columns and rows count from 0. Close each batch: it holds memory of the engine.

## Values

| Value | Java type |
|---|---|
| Integer, float, boolean | `long`, `double`, `boolean` with `getLong`, `getDouble`, `getBoolean` |
| String, bytes | `String`, `byte[]` with `getString`, `getBytes` |
| Date and time | The `java.time` classes, through `getObject` |
| List, map | `List`, `Map`, through `getObject` |
| Node, relationship | `Node`, `Relationship`. `batch.labels(node)` and `batch.properties(node)` read the content |

## Transactions

```java
import io.constellation.*;

public class Example {
    public static void main(String[] args) {
        Database.Options options = new Database.Options().memoryLimit(256L << 20);
        try (Database db = Database.open("people.db", options); Connection conn = db.connect()) {
            conn.begin();
            conn.execute("MATCH (p:Person {name: 'Ada'}) SET p.age = 37").close();
            conn.rollback();
            try (Result result = conn.execute("MATCH (p:Person {name: 'Ada'}) RETURN p"); Batch batch = result.next()) {
                System.out.println(batch.properties(batch.getObject(0, 0)));
            }
        }
    }
}
```

```text
{id=1, name=Ada, age=36}
```

`commit()` makes the changes permanent. `begin(Connection.TXN_SERIALIZABLE)` asks for serializable isolation.

## Other languages

```java
import io.constellation.*;

public class Example {
    public static void main(String[] args) {
        Database.Options options = new Database.Options().memoryLimit(256L << 20);
        try (Database db = Database.open("people.db", options);
             Connection conn = db.connect();
             Statement stmt = conn.prepare(Database.LANG_GREMLIN, "g.V().hasLabel('Person').count()", 0);
             Result result = stmt.execute();
             Batch batch = result.next()) {
            System.out.println(batch.getLong(0, 0));
        }
    }
}
```

```text
5
```

## Errors

A failure throws `ConstellationException`, an unchecked exception. `code()` compares with the `ERR_` constants, `retryable()` says that the same transaction may succeed when you run it again, and `suggestions()` holds close names for a misspelled one.

`Thread.interrupt()` and `conn.cancel()` stop a running call. Give each thread its own connection.

## Options

`Database.Options` has `memoryLimit`, `threads`, `tempDir`, `tempMaxBytes`, `fileAccess`, `busyTimeoutMillis`, `maxFileBytes`, `logBytes`, `flags` and others. They have the meaning and the defaults of the [Python options](python.md#options-of-open). The limit does not cover the Java heap.
