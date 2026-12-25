---
graph: true
---

# Shell

`constellation` runs statements against a database file, from the command line, a script or a prompt.

```console
constellation [options] DB [STATEMENT]
```

`DB` is a file, created when it does not exist, or `:memory:` for a database that is gone when the shell closes.

## Run one statement

```sh
constellation people.db "MATCH (p:Person) RETURN count(*) AS people"
```

```text
people
5
```

## Work at a prompt

`constellation people.db` with no statement starts a prompt. End a statement with `;` in openCypher and GQL, and with a blank line in the other languages. A line that starts with a dot is a command:

| Command | Effect |
|---|---|
| `.help` | List the commands |
| `.schema [NAME]` | Show labels, types, property keys and indexes |
| `.language NAME` | Change the language |
| `.format NAME` | Change the output format |
| `.param NAME=TYPE:VALUE`, `.params` | Bind a parameter, list them |
| `.timer on` | Print the time of each statement |
| `.memory` | Show how much memory is in use |
| `.read PATH` | Run the statements of a file |
| `.output [PATH]` | Send results to a new file, or back to the screen |
| `.open PATH` | Open another database |
| `.run NAME`, `.templates` | Run a [template](../access.md#templates), list them |
| `.grammar [LANGUAGE]` | Print the grammar of a language |
| `.operation [NAME]` | Pick the operation of a GraphQL document |
| `.quit` | Leave |

```sh
printf '.schema\n' | constellation people.db
```

```text
kind     | name     | text
label    | Company  | `Company`
label    | Person   | `Person`
type     | KNOWS    | `KNOWS`
type     | WORKS_AT | `WORKS_AT`
property | @id      | `@id`
property | age      | `age`
property | city     | `city`
property | id       | `id`
property | name     | `name`
property | role     | `role`
property | since    | `since`
```

`Ctrl+C` stops the statement that is running. History is kept in `%LOCALAPPDATA%\constellation\history` on Windows and in `$XDG_STATE_HOME/constellation/history` elsewhere. `--no-history` turns it off.

## Run a script

```cypher title="report.cypher"
MATCH (c:Company)<-[:WORKS_AT]-(p) RETURN c.name AS company, count(*) AS people ORDER BY company;
MATCH (p:Person) RETURN min(p.age) AS youngest, max(p.age) AS oldest;
```

```sh
constellation -f report.cypher people.db
```

```text
company | people
Acme    | 2
Globex  | 2
youngest | oldest
30       | 45
```

Statements can also come from standard input. The run stops at the first error, unless you pass `--continue-on-error`.

## Choose the output

The format is `table` on a terminal and `jsonl` in a pipe or a file. `--format` takes `table`, `csv`, `tsv`, `json` or `jsonl`.

```sh
constellation --format csv people.db "MATCH (p:Person) RETURN p.id AS id, p.name AS name ORDER BY id LIMIT 2"
constellation --format json people.db "MATCH (p:Person {name: 'Ada'}) RETURN p"
```

```text
id,name
1,Ada
2,Alan
[{"p":{"id":1,"labels":["Person"],"properties":{"id":1,"name":"Ada","age":36}}}]
```

`-o FILE` writes to a file. It refuses a file that exists.

## Pass parameters

```sh
constellation --param name=string:Ada --param 'ids=json:[1, 2]' people.db \
  "MATCH (p:Person) WHERE p.name = \$name OR p.id IN \$ids RETURN p.name AS name ORDER BY name"
```

```text
name
Ada
Alan
```

The types are `int`, `float`, `bool`, `string`, `decimal`, `date`, `datetime`, `uuid`, `json` and `null`.

## Options

| Option | Default | Effect |
|---|---|---|
| `-m`, `--memory SIZE` | A quarter of the RAM | The [memory limit](../memory.md), such as `512m` or `4g` |
| `--memory-scope SCOPE` | `process` | `process` covers the whole process, `engine` the engine only |
| `-t`, `--threads N` | Physical cores | Worker threads, 1 to 64 |
| `--temp-dir DIR` | The directory of the database | Where temp files go |
| `--temp-limit SIZE` | The free disk space | The most bytes of temp files |
| `--create` | | Fail when the file exists |
| `--must-exist` | | Fail when the file does not exist |
| `--read-only` | | Open for reading |
| `--busy-timeout MS` | 30000 | How long a statement waits for another transaction |
| `-l`, `--language NAME` | `opencypher` | `opencypher`, `gql`, `gremlin`, `sparql` or `graphql` |
| `-f`, `--file PATH` | | Run the statements of a file |
| `--param NAME=TYPE:VALUE` | | Bind a parameter |
| `--explain`, `--profile` | | Print [the plan](../query/index.md#see-the-plan) |
| `--format NAME` | `table` or `jsonl` | The output format |
| `-o`, `--output PATH` | | Write the results to a new file |
| `--read-only-statements` | | Refuse statements that write |
| `--no-file-access` | | Statements read and write no file |
| `--allow-read DIR`, `--allow-write DIR` | | Limit [file access](../access.md#files) to a directory |

`constellation --help` prints them all.

## Exit codes

| Code | Meaning |
|---|---|
| 0 | Every statement ran |
| 1 | A statement failed, or a file could not be read or written |
| 2 | The command line is wrong |
| 3 | The database could not be opened |
| 130 | Stopped with `Ctrl+C` |
