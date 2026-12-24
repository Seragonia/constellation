# Values and large values through the C API, Arrow, Java and Python

## Responsibilities

- Carry every value type of 06-model.md across the public boundary without loss, in bounded memory, in both directions.
- Give the host one streaming path for any value larger than a batch, with equivalents in each binding.
- Define how long an exported batch stays readable, the Arrow mapping, and the credit rule that bounds how much of the engine's memory the host can hold.

## Result batches

- A result is a sequence of batches. A batch has a schema (column names exactly as the language defines them, a declared type or `ANY` per column: the plan's type of the column when its values, null aside, are all of one `CN_TYPE_*`, else `ANY`) and at most 1,024 rows in one slab charged to its statement's account.
- A cell is read with typed accessors. Every type has one: null, boolean, int64, float64, decimal (sign, 64-bit scale and the unscaled magnitude as digits, with its text through `cn_value_text`), string, bytes, the six temporal types as structs, UUID, vector, node (graph and id, with labels and properties through `cn_element_open`), relationship (identity, with type name and properties through `cn_element_open`), path (a cursor over its steps), list and map (a cursor over items), RDF term (kind, lexical form, datatype IRI, language, direction), and unbound.
- A cell whose value exceeds 1,000 encoded bytes is a large value. Scalars (string, bytes, decimal, vector) are read through `cn_lob`, and containers (list, map, path) through `cn_value_reader`. Small values can be read through the same two interfaces, so a caller can use one code path.
- Credit: a statement may have at most `result_credit_bytes` of exported memory outstanding (default 131,072: two batches; minimum one batch; set per statement, at most `CN_CREDIT_BATCHES_MAX` (16) batches, 1 MiB; a larger value is `CN_ERR_ARGUMENT`; Arrow arrays count as batches, except in `HOST` mode, whose arrays are host memory). Each batch counts one slab. A batch's object in the engine holds one `cn_lob`, one `cn_value_reader`, and the `cn_lob` that this reader opens on a large scalar inside a container (`cn_value_reader_lob`). So one reader per held batch, and the large scalar it meets at any depth, never need credit, also at the minimum credit of one batch. A second reader open at once on the same batch takes a slab of its own from the statement's grant, or fails with `CN_ERR_RESULT_CREDIT`; so does a second `cn_lob` on the same batch or reader. `cn_result_next` beyond the credit returns `CN_ERR_RESULT_CREDIT`; nothing is lost and the call can be repeated after a release. The default credit is part of `G_MIN` (01-memory.md).
- One request of `cn_result_next` on an autocommit read makes up to 1, 2, 4, then 8 batches, so the requests that follow need no worker turn. It stops once it has run 200 µs, and goes past the credit only with slabs the grant can grow by; the credit still bounds what the host holds. A failure met after the first batch is reported by the request that finds no batch left. A released batch's slab goes back at the result's next worker turn or its close.

## Batch lease

A batch keeps what it needs alive until `cn_batch_release`:

- Its own slab, and one reference on every temp-backed large value it holds (10-operators.md, Temp large values). These are given back when the batch is released, even when its statement and result were closed long before.
- For a read-only statement (autocommit or inside a read-only transaction): a reference on the statement's view and snapshot. Large values stored in the database and element labels and properties (`cn_element_open`) stay readable from the batch until it is released.
- For a statement inside a read-write transaction: a large value stored in the database is copied as a stream into a temp large value when the batch is built, so the batch owns it and no later rollback or trim can free what it references. Element labels and properties are readable while the transaction is open. After it commits or rolls back, those reads return `CN_ERR_HANDLE_CLOSED`, while everything in the batch and every temp-backed value stays readable until release. Such a read on a batch of a read-write transaction is a call on its connection: it returns `CN_ERR_BUSY_CONNECTION` while another call runs there.
- When a statement with outstanding batches is closed, it gives back its grant except the batches' slabs and one control page.

## Interface

The value calls are declared in `constellation.h` (20-c-api.md, Interface): `cn_value` and the `CN_TYPE_*` constants, `cn_value_text`, the bind calls, the value writer, `cn_bind_source` and `cn_bind_sink`, batches, `cn_lob`, `cn_value_reader` with its `cn_value_event` tokens (`CN_VE_SCALAR` … `CN_VE_END`, with `CN_VE_TRIPLE_BEGIN` and `CN_VE_TRIPLE_END` around an RDF 1.2 triple term), and `cn_element_open`.

- `cn_value` is 48 bytes, and its `type` is a `CN_TYPE_*`. A list, set, map, path or triple term comes back from `cn_batch_value` with only its type and item count, and is read through `cn_value_reader`. A decimal is `negative`, `scale` and its unscaled magnitude as ASCII digits without leading zeros, so a value with scale −2^62 needs no 2^62-byte text. A datetime is local days and nanoseconds, an offset and an optional zone name.
- Borrowed pointers in a `cn_value` from `cn_batch_value` stay valid until the batch is released. Those from `cn_value_reader_next` stay valid until the next call on that reader, and those passed to `cn_bind_value` are needed for the call only.
- Binding: `cn_bind_value` takes any scalar in `cn_value` form, of any length, and copies it (a string or bytes value above 1,000 bytes goes through the statement's value writer into a temp large value the statement keeps until it is closed, entered in each execution's large-value table as foreign); it accepts exactly what `cn_batch_value` returns, through one validator of type, flags and pads, and refuses a leading zero in decimal digits or a nonzero pad. `cn_bind_text` parses typed text with the engine's own parsers as the `CN_TYPE_*` the caller names (int, float, bool, decimal, the temporals, and JSON lists or maps as `CN_TYPE_JSON`), never guessing. A `CN_TYPE_JSON` text is one JSON array or object (RFC 8259), with whitespace around it allowed. An integer binds as int64 when it fits and as a decimal otherwise, any other number as float64. An object's members are stored in the order of their decoded keys, and a repeated key is `CN_ERR_ARGUMENT`, as is any text that is not one array or object. The text is parsed and written in one worker task, in turns of about 1 ms: `cn_cancel`, the connection's poll and `CN_STMT_TIMEOUT_MS` end it with `CN_ERR_CANCELLED`, and on any failure the parameter keeps the value it had. The value writer streams a value of any size or depth. `cn_bind_source` and `cn_bind_sink` bind host streams for `COPY` (20-c-api.md).
- Inside the engine, `val_items` (06-model.md) reads a bound list, set or map, inline or large, one item per call (a map's key with its value) in 6,144 bytes. A key or value too long for an inline value comes with its length only. `val_items_read` reads its bytes in pieces, and `val_items_open_item` opens a long list, set or map as its own items. The reader holds no page between calls, so one stopped by `CN_WAIT` calls again later. GraphQL variable inputs are read through it.
- Items of a large value have no length or depth limit. `val` keeps the last 32 levels of a large value's long containers in memory and finds the levels above them again by reading the value from its start up to the current item, so a value nested d levels deep is read at most 1 + (d − 1) / 32 times when keyed, compared or walked; values both wide and deep pay that again each time the walk climbs 32 levels. Comparison keeps one running outcome, not one per level, so its memory does not grow with depth either.
- `cn_value_text` formats a scalar that is not large, in the plain or JSON style, from a byte offset in pieces. The CLI and the bindings therefore never duplicate `val`'s number and temporal text.
- `cn_element_open(batch, element, part, key, key_len, reader, error)`: `element` is a node or relationship `cn_value` taken from that batch at any depth (a cell, a path step, a list item); `part` is `CN_PART_LABELS` (a list of strings: a node's labels, or a relationship's type), `CN_PART_PROPERTIES` (a map, in stored property-id order, a name with several values once per value) or `CN_PART_PROPERTY` (the value of `key`, null when absent); large values come through the reader as everywhere else. The view it reads at is in 20-c-api.md.

`cn_value` has inline storage for every fixed-size type and a borrowed pointer and length for small strings and bytes. Gremlin result maps can have typed keys and object paths can contain any value (20-c-api.md). A string key is read like any other string. At `CN_VE_MAP_KEY` a key above 1,000 encoded bytes comes flagged large with only its length, and `cn_value_reader_lob` reads it in pieces. A writer starts a key with `cn_value_writer_begin(w, CN_VE_MAP_KEY)`, sends it in pieces with `cn_value_writer_bytes`, and ends it with `cn_value_writer_end`; the next call writes the key's value. A key above 1,000 bytes goes to a temp large value like any parameter value. A parameter is never typed by guessing from its content: a string that looks like JSON is a string. Parameter values built through the writer go straight into a temp large value when they pass 1,000 bytes; the host's buffers are the host's memory.

The position stack of a reader or writer (one entry per open container) is a `pc_stack` on temp pages, with one page fixed per call and none between calls. A value nested a million levels deep costs the reader one page of the statement's memory, like the compiler's stacks.

A value reader walks a large list, set or map through `val_items`, one worker task per call. A container that comes whole (at most an inline value) is walked from its bytes. A longer one is a level of its own: the two innermost levels stay in the reader (6,144 bytes each, in the batch's object), and each level below them waits in the reader's `pc_stack` as 80 bytes that say where its items stand, so the depth of long containers costs no memory. A string, bytes value or map key above an inline value comes as `CN_VE_LARGE_SCALAR` (a key as `CN_VE_MAP_KEY` flagged large) with its length, and `cn_value_reader_lob` reads it in pieces through the level it belongs to; the reader does not move while that lob is open (`CN_ERR_MISUSE`). `cn_batch_value` gives a large container its type with `CN_VALUE_LARGE` and no count.

## Arrow

Header `constellation_arrow.h`, for trusted callers only: the engine dereferences pointers that the caller supplies and hands out pointers that the caller must release. Nothing in a query can reach these functions. It declares exactly:

```c
#include "constellation.h"
struct ArrowArrayStream;
typedef struct cn_arrow_allocator {
    void *(*alloc)(void *ctx, uint64_t bytes);          /* consumer's thread, inside get_next */
    void (*free)(void *ctx, void *ptr, uint64_t bytes);   /* any thread, from a release */
    void *ctx;                                          /* outlives the stream, its schemas and its arrays */
} cn_arrow_allocator;
#define CN_ARROW_ERROR 0u
#define CN_ARROW_REFERENCE 1u
#define CN_ARROW_HOST 2u
typedef struct cn_arrow_options {
    uint32_t struct_size;
    uint32_t large_values;                   /* CN_ARROW_*; HOST needs allocator */
    const cn_arrow_allocator *allocator;     /* copied at the call */
} cn_arrow_options;
CN_API cn_status cn_result_arrow_stream(cn_result, const cn_arrow_options *, struct ArrowArrayStream *out, cn_error *);
CN_API cn_status cn_bind_arrow_source(cn_stmt, const char *name, uint64_t name_len, struct ArrowArrayStream *stream);
```

Export, `cn_result_arrow_stream`:

| Engine type | Arrow type |
|---|---|
| boolean, int64, float64 | `bool`, `int64`, `float64` |
| string, bytes | `large_utf8`, `large_binary` |
| decimal | `utf8` text with field metadata `cn:type=decimal` |
| date, local time, local datetime | `date32` when in range else `int64` days with metadata `cn:type=date`; `time64[ns]`; `timestamp[ns]` when in range else struct `{seconds int64, nanos int32}` with metadata `cn:type=local datetime` |
| time, datetime | struct `{…, offset_seconds int32, zone utf8}` with metadata `cn:type=time` or `cn:type=datetime` |
| duration | struct `{months int64, days int64, seconds int64, nanos int32}` with metadata `cn:type=duration` |
| uuid | `fixed_size_binary(16)` with metadata `cn:type=uuid` |
| list, set | `large_list<dense_union>` or `large_list<T>` when homogeneous |
| map | `map<utf8, dense_union>` or `map<utf8, T>` when homogeneous |
| node, relationship | struct of identity fields plus `labels list<utf8>` or `type utf8`; properties are not included unless the query projected them |
| path | `list<struct>` of alternating steps |
| vector | `fixed_size_list<T>[dim]` |
| RDF term | struct `{kind uint8, value utf8, datatype utf8, lang utf8, direction uint8}` with metadata `cn:type=rdf` |
| RDF triple term | none: a triple term can hold triple terms to any depth, which no fixed Arrow schema holds, so a column holding one is `CN_ERR_ARROW_SCHEMA` naming the column and row |
| column of mixed types | `dense_union` over the types present and null, fixed at `get_schema` from the plan's inferred type set, and where the plan infers any, from the types of the result's first batch; a later value of a type outside the set is `CN_ERR_ARROW_SCHEMA` |

- The consumer calls `get_next` on its own thread. The engine side of the stream runs as a statement and exchanges batches through the handoff slot (09-scheduler.md).
- In `ERROR` and `REFERENCE` modes each exported array is charged to the statement until its `release` is called, and counts against `result_credit_bytes`. At the credit, `get_next` returns `EAGAIN` with the message "release earlier batches", and the stream stays usable. In `HOST` mode each array is one block from `alloc` and takes no credit, so a consumer can keep a whole result, such as a pyarrow table.
- An Arrow schema nests at most 256 levels, in export and import. A column with a deeper type is `CN_ERR_ARROW_SCHEMA`.
- An Arrow buffer must be contiguous and the engine has no contiguous block above one slab. A map key that cannot fit one slab ends the stream as in `ERROR` mode, in both modes, since a key has no handle column. An exported array is cut so that all its buffers together fit one slab, so one array always fits the minimum credit. The structs of its columns are in the same slab, so in `ERROR` and `REFERENCE` modes a result of more than about 370 columns, or fewer of nested types, ends the stream with `CN_ERR_ARROW_SCHEMA`; `HOST` has no such limit. A single value that cannot fit (a string above about 60,000 bytes) follows the stream option `large_values`, which `get_schema` already reflects, so the schema never changes during the stream: `ERROR` (default) declares `large_utf8` and `large_binary`; at such a value `get_next` returns `EINVAL` naming the column and row and ends the stream, and the caller continues on the same result with `cn_result_next`, whose next batch starts at that row. `REFERENCE` declares every string and bytes column as struct `{value large_utf8 or large_binary, handle uint64, length int64}`: `value` holds the cell when it fits, else it is null and `handle` is a `cn_lob` valid while the array is unreleased; a batch has one lob at a time (20-c-api.md), so a second oversized cell of the same batch waits with `EAGAIN` until the array holding the first is released. `HOST` declares `large_utf8` and `large_binary` and needs a host allocator in the options (`cn_arrow_allocator`, whose `alloc` is called on the consumer's thread): an array is cut at about one slab of buffers, a row above that is an array of its own, and its block is sized from the values' exact lengths, so a value of any length is exported whole and the stream never ends early. The state of a stream of thousands of columns takes blocks from `alloc` too, freed when the stream, its schemas and its arrays in the engine's memory are released. These blocks are host memory, outside the engine's limit like any memory the host owns (D-BUDGET); the array's `release` returns its block with `free`. Neither function may call the API. An `alloc` that returns null ends the stream with `ENOMEM` naming the column and row, and `cn_result_next` continues from that row as in `ERROR` mode.
- A stream that ends with an error, or is released before its end, gives the rows it did not export back to the result, and the next `cn_result_next` starts at the first of them. In `REFERENCE` mode, a stream released while an array still holds a lob of the current batch drops the rest of that batch.
- Released arrays return their slabs at once. Arrays may outlive the stream and stay charged until released; they hold the batch lease described above. With `CN_ARROW_HOST` every array is the host's own memory, so it holds no lease and is not charged.
- `get_next` maps `CN_ERR_RESULT_CREDIT` to `EAGAIN`, `CN_ERR_BUSY_CONNECTION` to `EBUSY`, `CN_ERR_CANCELLED` to `ECANCELED`, a host allocator's null to `ENOMEM`, a value too large in `ERROR` mode to `EINVAL`, and everything else to `EIO`. `get_last_error` gives the engine's message. After an error, `get_next` never returns an empty end.

Import, `cn_bind_arrow_source(stmt, name, name_len, in)`: binds the stream as the source parameter `$name` of a `COPY … FROM $name {format: 'arrow_c', …}` item (19-import-export.md). The call moves the stream: on success `in->release` is null and the statement owns it. Binding the name again before an execution releases the earlier stream, and closing the statement releases one never executed. The next execution reads it; a later execution without a new bind fails with `CN_ERR_ARGUMENT`. `get_schema`, `get_next`, `get_last_error` and `release` are called on the host thread inside that statement's `cn_execute` or `cn_result_next`: each array is converted, row by row, into the slab the handoff slot gives the host, and no pointer into the caller's memory is kept after the call. Lengths, offsets and children are checked against each other; buffer sizes cannot be checked because the C interface does not carry them, which is why this header is trusted-only.

| Arrow type | Engine type |
|---|---|
| null, bool | null, boolean |
| int8 to int64, uint8 to uint64 | int64 |
| float16, float32, float64 | float64 |
| decimal32 to decimal256; utf8 with `cn:type=decimal` | decimal |
| utf8, large_utf8, utf8_view | string |
| binary, large_binary, binary_view, fixed_size_binary | bytes; `fixed_size_binary(16)` with `cn:type=uuid` or `ARROW:extension:name=arrow.uuid` is uuid |
| date32, date64; int64 with `cn:type=date` | date |
| time32, time64 | local time |
| timestamp without zone; with a zone | local datetime; datetime, with the IANA zone or the `±HH:MM` offset it names |
| duration; the three intervals | duration |
| list, large_list, list_view, large_list_view | list, or set with `cn:type=set` |
| fixed_size_list | vector when its items are float16, float32, float64 or int8, else list |
| map with utf8 keys | map, its keys sorted |
| struct | map of its fields, or the type its `cn:type` names in the export table above |
| dense and sparse union, run-end encoded, dictionary | the type of each value |

- The type of the stream is a struct, and its fields are the columns of the source, which give their names.
- A value that the engine cannot hold is a row error that names the source, row and column (`source #0:2:2: a uint64 value above the integer range`). Such values are a uint64 above the integer range, a timestamp outside the engine's range, a map key that is null, repeated or not UTF-8, a string that is not UTF-8, a vector with a null item, a decimal text that does not parse, and an RDF blank node or literal (`CN_ERR_TYPE_UNREPRESENTABLE`, while an IRI is read). The COPY stops there, or under `on_error: 'skip'` the row goes to the rejects.
- A column of an Arrow type outside the table, a struct with a field name twice, and an unknown zone in the schema are `CN_ERR_ARROW_SCHEMA` or `CN_ERR_UNKNOWN_ZONE`. An array that breaks its layout or does not match the schema is `CN_ERR_IMPORT_CORRUPT`. A failing `get_schema` or `get_next` is `CN_ERR_IO` with the text of `get_last_error`. Each ends the COPY, which loads nothing.

## Java

- `Result.next()` returns a `Batch` (`AutoCloseable`). Scalars are copied into Java values on each column call (`getLong`, `getString`, …), and bulk getters fill the caller's arrays.
- Large scalars: `Batch.openStream(col, row)` returns an `InputStream`; `Batch.openChannel` a `SeekableByteChannel`. Containers: `Batch.openReader(col, row)` returns a `ValueReader` with `next()` events mirroring `cn_value_reader`; a large map key, like a large scalar, is read through `ValueReader.openStream()`. `Batch.getObject` builds a Java object only for values under a caller-set size limit (default 1 MiB of Java heap) and throws `ValueTooLargeException` above it. A Gremlin map keeps its typed keys: a number, an element, or a `List` or `Map` for a container key.
- Parameters: `Statement.bind(name, value)` takes boxed types, and `bindStream(name, InputStream, type)` and `bindWriter(name)` take large ones. `ValueWriter.keyStream(InputStream)` writes a map key of any length.
- Arrow: `Result.exportArrowStream(long structAddress)` fills an `ArrowArrayStream` for Arrow Java's C data interface. Arrow Java is not a dependency. With `exportArrowStream(address, Result.ARROW_HOST)`, the binding passes an allocator over the `malloc` and `free` of its JNI library, so a value larger than one slab is exported whole in native memory, which the array's release frees.
- Decimal maps to `BigDecimal`, the temporal types to `java.time`, and datetimes with a named zone to `ZonedDateTime`. Durations map to `CnDuration`, a final class with four fields (months, days, seconds, nanos), since `java.time.Duration` cannot hold months. No language feature newer than the minimum Java version (21-bindings.md) is used.

## Python

- `Result` is an iterator of `Batch` objects and also offers `fetchmany`, `fetchall` (bounded by an argument, default 10,000 rows, never unbounded by default).
- Large scalars: `batch.open(col, row)` returns a file-like object (`read`, `seek`, `readinto`) over the value. Containers: `batch.reader(col, row)` returns an iterator of events, where a large scalar or map key has an `open()` that returns a file-like object; `batch.value(col, row, max_bytes=1 << 20)` returns a Python object or raises `ValueTooLargeError`. A Gremlin map keeps its typed keys; a key that is a list is a tuple, and a key that is a map a tuple of its (key, value) pairs, so that it can be a `dict` key.
- Parameters: a Python `int` binds as int64 when it fits and as decimal otherwise, `float` as float64, `decimal.Decimal` as decimal, and `str`, `bytes`, `datetime` types, `list` and `dict` by type. `datetime.timedelta` binds as a duration of its days, seconds and microseconds, with no months. `bind_stream(name, fileobj, type)` is for large values. `bind_writer(name)` mirrors `cn_value_writer`, and its `key_stream(fileobj)` writes a map key of any length.
- Arrow: `Result.__arrow_c_stream__()` returns the `arrow_array_stream` capsule. Its destructor is C code that releases an unconsumed stream.
- Python `int` results greater than int64 come from decimals with a scale of 0. Temporal values that Python's types cannot hold are returned as `Temporal` objects with the value's fields, never truncated.

## Data structures

| Structure | Size | Account |
|---|---|---|
| `cn_value` | 48 bytes, 8-aligned | Caller memory |
| Batch | 1 slab | Statement's account; counted against the credit |
| Readers of a batch | One `cn_lob`, one `cn_value_reader` and the `cn_lob` opened from it, inside the batch's object | Statement's control memory; no credit |
| A second reader of one batch | 1 slab | Statement grant |
| `cn_value_writer` object | One per parameter, kept for its later writers, + a paged position stack, one page fixed per call | Statement grant |
| Arrow array | A 256-byte header, its structs and its buffers in 1 slab; in `HOST` mode, one block from `alloc` | Statement's account until released; in `HOST` mode, the host's memory |

## Invariants

1. Every value written through any binding reads back through any binding with the same type and bits.
2. The engine never holds more than `result_credit_bytes` of exported memory per statement.
3. No accessor requires that a value's engine memory be contiguous, and no accessor's engine memory scales with the size or nesting depth of a value.
4. A failed call leaves its output handle zero and changes no state.
5. A type that the target cannot represent exactly is an error that names the column, never a conversion.
6. Whatever a batch can still read is kept alive by its lease. Whatever it can no longer read returns `CN_ERR_HANDLE_CLOSED`, never stale or freed data.

## Memory and spill

Batches and Arrow arrays: slabs of the statement's grant. Large values stay in temp or database pages, and `cn_lob_read` copies at most `cap` bytes per call through one pinned page. A statement whose host holds its full credit parks (10-operators.md).

## Failure modes

| Failure | Result |
|---|---|
| Credit exhausted | `CN_ERR_RESULT_CREDIT` or Arrow `EAGAIN`; retry after release |
| Value too large for Arrow in `ERROR` mode | `EINVAL` with column and row; the stream ends; the row is not skipped: `cn_result_next` on the same result continues from that row |
| Arrow stream used in a forked child | `EIO`; the releases of the stream, its schemas and its arrays do nothing there. A schema and an array outside `HOST` mode are in engine memory, which a child cannot read; a `HOST` array is the host's memory and stays readable |
| Lazy read after its transaction ended | `CN_ERR_HANDLE_CLOSED` |
| Type not representable in the target | `CN_ERR_TYPE_UNREPRESENTABLE` |
| A host stream bound as a source fails | The statement fails with the status the host's `read` returned, or `CN_ERR_IO` for an Arrow stream |

## Tests

- `x_api_roundtrip`: every type, nulls, nested values, and boundary values (int64 ends, −0.0, NaN payloads, year ±999,999,999, empty strings) through C, Java and Python, from the scenario file of `x_api_scenarios`; a 1,000,000-digit decimal bound, returned, stored and read back after a reopen, as its lob text in C (`tests/unit/api_engine/roundtrip.c`), as `BigDecimal` in Java (`EngineTest`) and as `decimal.Decimal` in Python (`test_engine.py`); a string past 2^32 bytes is `x_api_engine_string_4g`.
- `s_api_value_over_limit`: one string, one list and one path each larger than the engine limit, read with earlier batches still held; then released after the statement is closed; account returns to zero.
- `s_api_large_map_key`: at a 32 MiB limit, a map whose one key is 64 MiB, written with `cn_value_writer` key pieces, returned and read back through `cn_value_reader_lob` at `CN_VE_MAP_KEY` in C, Java and Python; Arrow export ends with `EINVAL` at that row and `cn_result_next` continues.
- `u_api_nested_lob_credit`: at a credit of one batch, a list holding a 100 MiB string: open the value reader, reach `CN_VE_LARGE_SCALAR`, open its `cn_lob` and read it whole, with no `CN_ERR_RESULT_CREDIT` and no release of the batch.
- `s_api_bind_at_min_limit`: at the smallest memory limit, a 3,000-byte string and an RDF literal of 3,000 bytes bound by `cn_bind_value` read back whole.
- `s_api_deep_value`: a list nested 1,000,000 deep written with `cn_value_writer` and read with `cn_value_reader` at `G_MIN`.
- `u_api_batch_lease`: a batch kept after its autocommit statement and result are closed still reads a stored large value and an element property. A batch from a read-write transaction returns `CN_ERR_HANDLE_CLOSED` for an element property after commit and still reads its large values, even after a rollback and the trim of the versions they came from.
- `s_api_arrow_credit`: a consumer holds arrays until `EAGAIN`, releases them and continues. A value above a slab is exported in both `large_values` modes at a credit of one batch: `REFERENCE` reads it through the handle, and `ERROR` continues through `cn_result_next`. A batch held at the minimum credit opens a reader on its oversized cell and reads it whole.
- `u_api_param_no_guess`: strings that look like JSON, numbers and dates stay strings.
- `u_api_mixed_union`: a property column that holds six types exports as one `dense_union`.
- `u_api_engine_arrow_ints`, `u_api_engine_arrow_types`, `u_api_engine_arrow_more_types`, `u_api_engine_arrow_union`, `u_api_engine_arrow_outside_schema`: each type's Arrow form read back from the exported buffers, a date and a local datetime past `date32` and `timestamp[ns]`, a vector above an inline value, and a value outside the schema in a later batch. That value ends the stream with the engine's message, while `cn_result_next` continues at its row.
- `u_api_engine_arrow_large_error`, `u_api_engine_arrow_large_reference`, `u_api_engine_arrow_large_host`: a 70,000-byte string between small ones, in each `large_values` mode. `ERROR`: `EINVAL` naming the column and row, then `cn_result_next` from that row. `REFERENCE`: the lob handle is read while its array lives, and `EAGAIN` comes at the credit. `HOST`: the whole value is in host buffers, freed at release; `ENOMEM` naming the row when `alloc` returns null; a call to the API from `alloc` is `CN_ERR_MISUSE`.
- `u_api_engine_arrow_wide`: 9,000 columns, half of them lists, exported in `HOST` mode with their names, types and values, every host byte freed; in `ERROR` mode 500 and 9,000 columns end the stream with a message naming their number, and `cn_result_next` returns every row.
- `u_api_engine_arrow_released_early`: after a stream released at the first of the batch's arrays, `cn_result_next` starts at the row after it.
- `u_api_engine_arrow_host_keeps`: in `HOST` mode, 8,000 rows read with every array kept, past the credit; the arrays read back after the stream, the result and the database are closed, and their release frees every host byte.
- `u_api_engine_arrow_references`, `u_api_engine_arrow_elements`: in `REFERENCE` mode, oversized cells of two batches held as live lob handles at once, and a second one of the same batch that waits for the release of the first; a node's labels and a relationship's type and end nodes.
- `u_api_engine_arrow_copy_types`, `u_api_engine_arrow_copy_uuid`, `u_api_engine_arrow_copy_failures`: exported arrays of the scalar, temporal, list and map types replayed through `cn_bind_arrow_source` into COPY and read back equal; a `fixed_size_binary(16)` column with the extension name `arrow.uuid` loads as UUIDs; a failing `get_schema` or `get_next`, a column type the engine has no form for, and an array shorter than its rows each fail the COPY with a message, load nothing and release the stream.
- `u_api_engine_arrow_copy_depth`: a value inside 255 lists exported, copied and read back equal; one more list, and a schema that is its own child, are refused.
- `u_api_engine_arrow_path_decimal`: a path column of two steps as its list of step structs, with each step's start, end, type and labels, and a 3,000-digit decimal parameter as its exact text.
- `u_api_engine_arrow_outlives`, `u_api_engine_arrow_options`: an array and a schema outlive their stream, result and statement, and hold the result until released. Options are checked at the call.
- `s_api_arrow_host_alloc`: at a 32 MiB limit, a 100 MiB string, a 300 MiB bytes value and small values exported in `HOST` mode with a counting host allocator: every value equals the one the batch API returns; pyarrow reads a 100 MiB string column; the engine's peak stays within its limit; every host buffer is freed exactly once by `release`, also for an array released after the stream; an allocator that fails on its second call ends the stream with `ENOMEM` at that row, and `cn_result_next` continues.
- `x_api_arrow_independent`: exported streams read by pyarrow in a separate process equal the batch API's values.
- `u_api_value_text`: all scalar types in both styles, decimals at scale ±2^62 in scientific form, a datetime with a zone, and a 3,000-digit decimal read in pieces.
- `u_api_bind_text`: text of each type that `cn_bind_text` takes, with JSON lists and maps nested up to five deep, and texts it refuses. `cn_bind_value` accepts every value `cn_batch_value` returns, and refuses a leading zero and a nonzero pad.
- `u_api_credit_cap`: 16 batches held at once, each with a value reader on a large string and the lob that reader opened, fit a credit of 16 batches. `u_api_stmt_set_u64` refuses a credit of 17.

## Lessons applied

3 (stream results, page large values), 20 (never retype or drop silently), 21, 37 (first-class bindings). No value has to fit in RAM.

## Open experiments

| Experiment | Decision rule | Default |
|---|---|---|
| X26 batch rows and credit for bindings | Raise the default credit only if Python or Java scan throughput improves by 20% and `u_api_engine_held_results_busy`, `u_api_engine_held_batch` still passes; raise `CN_CREDIT_BATCHES_MAX` only with the handle-table formula of 20-c-api.md | 2 batches, at most 16 |
| X26 contiguous multi-slab export buffers | Offer them only if a user-relevant Arrow workload fails in `ERROR` mode and adjacent free slabs are available at least 90% of the time in the benchmark mix | Not built |
