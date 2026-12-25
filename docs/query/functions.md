# Functions

These functions work in [openCypher](opencypher.md) and [GQL](gql.md). Names are not case-sensitive.

## Text

| Function | Result |
|---|---|
| `toUpper(s)`, `toLower(s)` | Changed case. `upper` and `lower` are the same |
| `trim(s)`, `ltrim(s)`, `rtrim(s)`, `btrim(s)` | Without white space at the ends, or without the characters of a second argument |
| `substring(s, start [, length])` | A part, counted from 0 |
| `left(s, n)`, `right(s, n)` | The first or last `n` characters |
| `replace(s, search, replacement)` | All occurrences replaced |
| `split(s, separator)` | A list of parts |
| `reverse(s)`, `size(s)`, `char_length(s)` | Reversed text, length in characters |
| `normalize(s [, NFC])` | A Unicode normal form: `NFC`, `NFD`, `NFKC` or `NFKD` |

`STARTS WITH`, `ENDS WITH`, `CONTAINS` and `=~` (a regular expression over the whole text) are operators.

```cypher
RETURN toUpper('ada') AS u, split('a,b,c', ',') AS parts, 'Grace' =~ 'Gr.*' AS matches
```

```text
u   | parts         | matches
ADA | ["a","b","c"] | true
```

## Numbers

| Function | Result |
|---|---|
| `abs`, `sign`, `sqrt`, `exp`, `log`, `log10` | As named |
| `floor`, `ceil`, `round(x [, precision [, mode]])` | Rounded values |
| `sin`, `cos`, `tan`, `cot`, `asin`, `acos`, `atan`, `atan2`, `sinh`, `cosh`, `tanh`, `coth`, `haversin`, `degrees`, `radians` | Trigonometry, in radians |
| `pi()`, `e()`, `rand()` | Constants, and a random number from 0 up to 1 |

Integer division gives an integer: `10 / 4` is `2`, `10 / 4.0` is `2.5`. Integer overflow and dividing an integer by zero are errors.

## Lists and maps

| Function | Result |
|---|---|
| `size(l)`, `isEmpty(l)` | The number of items, or whether there are none |
| `head(l)`, `last(l)`, `tail(l)`, `reverse(l)` | The first item, the last, all but the first, reversed |
| `range(from, to [, step])` | A list of integers, both ends included |
| `keys(m)`, `properties(m)` | The keys, or the map |
| `coalesce(a, b, …)` | The first value that is not null |
| `reduce(acc = start, x IN l | expression)` | One value from a list |

`[x IN l WHERE x > 1 | x * 2]` filters and maps. `any`, `all`, `none` and `single` test the items.

```cypher
RETURN [x IN range(1, 5) WHERE x % 2 = 1 | x * x] AS squares, reduce(sum = 0, x IN [1, 2, 3] | sum + x) AS total
```

```text
squares  | total
[1,9,25] | 6
```

## Nodes, relationships and paths

| Function | Result |
|---|---|
| `labels(n)`, `type(r)` | The labels of a node, the type of a relationship |
| `properties(x)`, `keys(x)` | The properties, or their names |
| `id(x)`, `elementId(x)` | The identifier, as an integer or a string |
| `startNode(r)`, `endNode(r)` | The ends of a relationship |
| `nodes(p)`, `relationships(p)`, `length(p)` | The parts of a path |

## Dates and times

`date`, `localtime`, `time`, `localdatetime` and `datetime` take a string, a map of parts, or nothing for the current time. `duration` takes a string or a map.

| Function | Result |
|---|---|
| `date.truncate('month', d)` | The start of a unit. Each type has this function |
| `datetime.fromepoch(s, ns)`, `datetime.fromepochmillis(ms)` | From Unix time |
| `duration.between(a, b)`, `duration.inMonths(a, b)`, `duration.inDays(a, b)`, `duration.inSeconds(a, b)` | The time between two values |
| `timestamp()` | Unix time in milliseconds |

```cypher
WITH date('2026-01-31') AS d
RETURN d.year AS year, d + duration('P1M') AS next, duration.inDays(date('2026-01-01'), d).days AS days
```

```text
year | next       | days
2026 | 2026-02-28 | 30
```

## Conversions

| Function | Result |
|---|---|
| `toString`, `toInteger`, `toFloat`, `toBoolean` | The converted value, or null for a text that does not convert |
| `toStringOrNull`, `toIntegerOrNull`, `toFloatOrNull`, `toBooleanOrNull` | Null also for a value of a type that does not convert |
| `toStringList`, `toIntegerList`, `toFloatList`, `toBooleanList` | Each item converted |
| `valueType(x)` | The name of the type |
| `nullIf(a, b)`, `isNaN(x)` | Null when the two are equal, a test for NaN |
| `randomUUID()` | A new UUID as a string |
| `vector(list [, type])` | A vector of `'f64'` (default), `'f32'`, `'f16'` or `'i8'` |

## Aggregates

| Function | Result |
|---|---|
| `count(*)`, `count(x)`, `count(DISTINCT x)` | Rows, values that are not null, different values |
| `sum`, `avg`, `min`, `max` | As named |
| `collect(x)` | A list of the values that are not null |
| `stDev`, `stDevP` | Standard deviation of a sample, of a population |
| `percentileCont(x, p)`, `percentileDisc(x, p)` | A percentile, `p` from 0 to 1 |
