# Imports and exports

## Responsibilities

- Read and write all of the formats below in bounded memory. No record, field, page, dictionary, row group, footer, document or codec window needs to be completely in RAM.
- Load in two ways: row-wise through ordinary statements for small inputs, and with the bulk loader for large ones, published by one atomic commit.
- Never drop, retype or reorder input silently, and never write a lossy export without an error.

## Formats

| Format | Read | Write |
|---|---|---|
| CSV, TSV, edge lists (SNAP style) | Yes | Yes |
| JSON Lines, JSON documents and arrays | Yes | Yes |
| Parquet | Yes, envelope below | Uncompressed, Snappy, gzip |
| N-Triples, N-Quads | Yes | Yes |
| Arrow C stream; Arrow IPC stream and file | Yes | Yes |
| Turtle, TriG | Yes | Yes, unabbreviated |
| GraphML | Yes | Yes |
| RDF/XML | Yes | Yes, when every predicate is a valid XML name; else an error before writing |
| JSON-LD | Yes, inline contexts only | Expanded form |
| gzip and zstd around text formats | Read both | gzip |

Encrypted Parquet, Brotli- and LZO-compressed Parquet pages and RDF 1.2 syntax are detected and refused by name (D-CODECS).

## Sources, sinks and codec history

All readers are state machines that are fed from an `io_source` and all writers feed an `io_sink`.

- A source may be seekable (host-granted file, host-opened file) or it may be a stream (host callback, Arrow stream, pipe, decompressor's output). Formats that require random access (Parquet, Arrow IPC files) open it with `io_seekable_open`, which gives a seekable source back as it is and first copies a stream whole to a `TMP_REWINDABLE` temp stream, read with `tmp_stream_read_at`.
- Host callbacks run on the calling host thread through the scheduler's handoff slot (09-scheduler.md), one slab at a time.
- The `io_hist` interface adds decoded bytes to a `TMP_FORWARD` stream and releases full extents beyond the format window by calling `tmp_stream_release_below`. A kept stream keeps all the output. The stream requires two slabs, and `io_hist` has 256 bytes of state. For Parquet zstd matches that are farther back than one slab, and for a Parquet column's dictionary lookups, which follow the order of the indexes, a row group can borrow up to 64 slabs of spare grant or request growth to cache complete slabs of the stream (`io_cache_read`). A miss reads through `tmp_stream_read_at`. If neither is available, the decoder reads the stream directly. Closing the decoder returns the extra slabs.
- `io_hist_copy` checks `distance ≥ 1`, `distance ≤` the bytes produced and, for a windowed format, `distance ≤` the window, before any temp call, and fails with `CN_ERR_IMPORT_CORRUPT` and the input offset otherwise. A match with `distance < length` copies in pieces of `distance` bytes. The history stream is read only through `tmp_stream_read_at`; decoded bytes reach the consumer through the codec's `dst`, never through a `tmp_reader` of that stream, whose forward reads would free extents inside the window.
- At bind, `io_source_open_path` opens, checks and closes each source (23-security.md). The job opens each again when it reads it, one file at a time, with the same checks, so a load of many files holds one file handle and a file replaced in between is checked as itself.

| Codec | Read | Write | Workspace (every piece at most one slab) |
|---|---|---|---|
| gzip (zlib) | Yes | Yes, with `windowBits = 14`, `memLevel = 7` | Inflate: a 32 KiB window and 7 KiB of state. Deflate: five pieces of at most 32 KiB, about 140 KiB together |
| Snappy | Yes | Yes, 32 KiB blocks | Read: `io_hist`. Write: a 16 KiB hash table and one block |
| LZ4_RAW and legacy LZ4 framing | Yes | No | `io_hist` |
| zstd | Yes, by the ported educational decoder writing through `io_hist` | No | `io_hist`, each compressed block staged in a `TMP_REWINDABLE` temp stream (1 slab), and one workspace slab holding the entropy tables (at most 48 KiB): 4 slabs |
| Brotli | No | No | Its decoder needs one contiguous ring buffer of the window size (up to 16 MiB); refused (D-CODECS) |

gzip is zlib 1.4's inflate and deflate and zstd the 1.6.0 educational decoder, both ported (26-reuse.md). Snappy, LZ4, the Thrift compact codec, the Parquet encodings, CRC-32, XXH32 and XXH64 are Constellation's own code from the format descriptions, private to `io`. Every declared size is checked against the bytes produced, and never used to allocate: the Snappy preamble, Parquet `uncompressed_page_size` and `compressed_page_size`, zstd `Frame_Content_Size`, the gzip `ISIZE` (mod 2^32), LZ4 block sizes. Checksums are verified when present: gzip CRC-32, zstd XXH64, LZ4 frame XXH32, Parquet page CRC-32. A gzip file is every member to its end, and a zstd file every frame, skippable frames included. Other bytes after the last member or frame are `CN_ERR_IMPORT_CORRUPT`. Output goes to the consumer or to temp as it is produced, so a decompression bomb is bounded by the temp limit (`CN_ERR_TEMP_FULL`) and by cancellation, checked every 1 MiB of output. There is no ratio cap.

Long values go into `val_builder`s that spill. Nesting uses a paged stack. Every error carries the file name, byte offset, line or row number, column, and an escaped sample of at most 80 bytes, laid out in `message` as `<source>:<row>:<column>: <reason> at byte <offset>: "<sample>"`. The source is the path's last 96 bytes, or `source #n` for a host source. The sample is 80 bytes after escaping. Both are cut on character boundaries. `position` holds the byte offset.

The loader counts the tag and length in the 1,000-byte inline limit. A value that fits a reader cell but exceeds that limit when encoded goes into a temporary large value. This applies to node and relationship properties and to RDF terms.

## Text formats

Declared local and zoned datetime fields in CSV and TSV accept a single space or `T` between date and time.

`LOAD CSV` evaluates its file path once per input row under the connection's file grants. It streams records in order, appending a list of text fields or, with `WITH HEADERS`, a map keyed by the header names. The CSV null rules apply. `FIELDTERMINATOR` takes one ASCII delimiter. CSV headers must have distinct, nonempty UTF-8 names. In `COPY`, two columns in one source cannot name the same property after renaming. Without `header` or `columns`, `COPY` reads the first record as data and assigns `column1`, `column2` and so on.

- CSV: options `delimiter`, `quote`, `escape`, `header`, `null_text`, `encoding` (UTF-8 with or without BOM, UTF-16, ISO-8859-1 and Windows-1252 through a streaming decoder; a text file read as UTF-8, the default, that starts with a UTF-16 byte order mark is read as that UTF-16), `comment`. A "was quoted" flag distinguishes `""` (empty string) from an empty unquoted field (null). Types come from the user's declaration or from sampling the first 1,024 rows; a later value that does not fit the sampled type is an error naming the row and column, unless the caller asked for all-text. Declared types for CSV are BOOLEAN, INTEGER, FLOAT, STRING, DATE, LOCAL TIME, ZONED TIME, LOCAL DATETIME, ZONED DATETIME and DURATION, given in `COPY` by the `types` map; sampling infers only BOOLEAN, INTEGER, FLOAT and STRING. The sample is read again from the source's start, through the codec again; a stream source is first staged to temp with `io_seekable_open`, so no row is lost and no replay stream is held. Quoting alone does not determine the type. Sampling keeps integers outside the signed 64-bit range and multi-digit integers starting with zero after an optional sign as STRING. A leading zero in such an integer after the sample fails an inferred INTEGER column. A declared INTEGER accepts it. FLOAT uses a decimal point independent of the host locale. Sampling recognizes a decimal point, an exponent, `NaN`, `Infinity`, `-Infinity` or `INF` as float forms. An empty node source without a key loads zero rows.
- CSV parallelism applies to unquoted newline-delimited ranges with nonempty inline fields. Workers use the declared or inferred column types. A mixed batch keeps string bytes in the batch heap. The caller and idle workers convert into disjoint column slices in input order. A chunk outside this form goes through the full dialect parser from its original byte position. The parser drops a partial row on a rejected field. The splitter applies the reader's dialect, including the default `#` comment for edge lists. With `on_error: 'skip'`, a quote inside an unquoted field or text after a closing quote rejects the record through its next unquoted line end. A quoted field still open at end of input stops the import. A decoded field of 2 GiB or more gives `CN_ERR_IMPORT_LIMIT`.
- Bad rows: the load stops by default. With `on_error = 'skip'`, rejected rows go to a reject stream (file, row, offset, reason, raw bytes); the row after the `reject_limit`-th rejected one fails the load with `CN_ERR_IMPORT_LIMIT`; the exact counts are returned. Nothing is skipped silently.
- JSON Lines: the CSV reader frames the lines, one field per line, so encodings, codecs, long lines through temp and rejects work as for CSV. A row is a line, and blank lines are skipped. Each line is one object, checked whole before any cell is set, and no tree is built. A repeated key, a lone surrogate, bad UTF-8, a control character in a string and a float past the double range are errors. The columns are the keys of the first 1,024 objects, in the order they are first seen, so `COPY` refuses a `columns` key on a JSON item. A key that is not a column rejects the line. A missing key is null. A value is null, a boolean, an INTEGER when it fits in int64 and a DECIMAL beyond, a FLOAT when it has a fraction or an exponent, a STRING, a LIST for an array or a MAP for an object; one above 1,000 bytes is a temp large value. A declared type takes a value of its kind, and a temporal type takes a string. Output writes 64-bit integers as numbers; NaN and the infinities are `CN_ERR_EXPORT_LOSSY`.
- JSON documents: the document is converted to JSON Lines in a temp stream, one line per element of a top-level array or one line for a top-level object, and the JSON Lines reader reads that stream. A row is an element. A document that is not an array or an object, text after the document, and a document cut inside a value fail the source with their offset.
- N-Triples and N-Quads: line-based, with exact IRIs, lexical forms, datatypes and language tags, and fresh blank node ids for each import. The CSV reader frames the lines, one field per line, so encodings, codecs and long lines through temp work as for CSV. A row is a line, and blank and comment lines are skipped. Each statement is a row of the columns `s`, `p`, `o`, `datatype`, `lang` and `g`: an IRI is an IRI value, a blank node its label as a bytes value, a literal its lexical form, and a language tag is lower-cased. A column whose term the statement lacks is null. An IRI must be absolute and must not hold a character that IRIs exclude, written or escaped. The loader turns these rows into stored terms.
- Turtle and TriG: a grammar on the CSV reader's framing, with the rows of N-Triples and N-Quads. A record is one statement: a directive, the triples up to a top-level `.`, a TriG graph's opening `label {`, or the triples before its `}`. Each record is checked whole before its first triple is sent, so a bad statement sends none. `[ ]` and `( )` give generated blank nodes, scoped to the source like written labels. Prefixes and the base sit in the window's names area and the reader's state in its column area. A relative IRI resolves (RFC 3986 section 5.2, `base_iri_resolve` in `src/base`) against the last `@base` or `BASE`, else the item's `base_iri`; with neither it is an error, and a `base_iri` that is not an absolute IRI is `CN_ERR_ARGUMENT`. A statement longer than the window is held in temp as a long CSV record is, and one with more triples than a batch resumes at the triple the batch ended on. A row's sequence is its triple's ordinal and an error names its line. A source that ends inside a TriG graph fails with `the source ends inside a graph`. A triple term `<<` is refused by name with `CN_ERR_UNSUPPORTED_RDF12`.
- XML tokenizer (GraphML, RDF/XML): a pull tokenizer for XML 1.0 and Namespaces 1.0 as a non-validating processor (`src/io/io_xml.c`): UTF-8, UTF-16 and ISO-8859-1 found by the byte order mark or the declaration, CDATA, comments, processing instructions, character references, attribute normalization, the internal subset's entities and attribute defaults, every well-formedness check. A name, value or text of any length is a span of the event's text, in a slab or a temp stream; open elements and declared names live in paged structures, so neither nesting nor length has a limit. External entities are refused with `CN_ERR_UNSUPPORTED`; internal entities are expanded as a stream with limits on count (10,000), depth (8) and total expansion (16 MiB per document), each set by the options.
- GraphML: converted to JSON Lines, then read as JSON Lines. A node item reads the `<node>` elements of the file and a relationship item its `<edge>` elements, at any nesting of graphs. The columns are `id`, then for edges `source`, `target`, `directed`, `sourceport` and `targetport`, then every key declared for that kind of element, in declaration order. A key's values have the type of its `attr.type` (a `float` or `double` is a float also when it is written `5`). An element without data for a key takes the key's default, or null when it has none, so the first row names every column. Hyperedges are refused with `CN_ERR_UNSUPPORTED`, and elements of other namespaces are skipped. Keys declared for `graphml`, `port`, `hyperedge` and `endpoint` are accepted and give no column.
- RDF/XML: converted to N-Triples lines and read as N-Quads in the default graph, by the grammar of the RDF 1.1 XML Syntax: node and property elements, property attributes, `rdf:parseType` Resource, Literal (exclusive canonical XML) and Collection, `rdf:li`, reification by `rdf:ID`, `xml:base` against the item's `base_iri`, and `xml:lang`. `rdf:nodeID` labels are renamed per document.
- JSON-LD: converted to N-Quads by JSON-LD 1.1 algorithms (context processing, expansion and deserialization to RDF: `rdfDirection` is null) and read as N-Quads. The document is copied into a temp stream and walked by position with an explicit stack; no tree in RAM. A `@context` may stand after the other members of its object, and nesting has no limit; only inline contexts load: a `@context` that is an address, or an `@import`, is `CN_ERR_IMPORT_CORRUPT` (`only inline contexts load, not the remote context <address>`, the address resolved against the base and cut after 200 bytes), and no file or network request is made. Put the context's content in the document to load it. A context is processed once over each context it extends, and the nodes that share it share the result.

## Parquet envelope

A DECIMAL annotation must have a positive precision and a scale between zero and the precision inclusive. An invalid annotation fails schema validation before any value is read.

"Parquet support" means exactly this list. Anything else in a file is an error that names the feature.

| Aspect | Accepted |
|---|---|
| Physical types | BOOLEAN, INT32, INT64, INT96, FLOAT, DOUBLE, BYTE_ARRAY, FIXED_LEN_BYTE_ARRAY |
| Logical types | STRING, ENUM, UUID, INT (all widths, signed and unsigned; unsigned 64-bit above int64 becomes decimal), DECIMAL (any precision), DATE, TIME (ms, µs, ns), TIMESTAMP (ms, µs, ns; adjusted or not), INTERVAL, FLOAT16, JSON and BSON (as string and bytes), GEOMETRY and GEOGRAPHY (as their WKB bytes), NULL, LIST, MAP, nested structs, legacy LIST and MAP layouts by the format's backward-compatibility rules; a logical type this list does not know is read by the column's converted type, else by its physical type |
| VARIANT | Unshredded and shredded columns, top-level or inside a nested column, decoded natively; see below |
| Not accepted | VARIANT on a primitive column: error naming it; `ColumnChunk.file_path` set (column data in another file): error naming it, invariant 5 |
| Encodings | PLAIN, PLAIN_DICTIONARY, RLE_DICTIONARY, RLE, BIT_PACKED, DELTA_BINARY_PACKED, DELTA_LENGTH_BYTE_ARRAY, DELTA_BYTE_ARRAY, BYTE_STREAM_SPLIT |
| Pages | Data page v1 and v2, dictionary pages; index pages skipped; page CRC verified when present |
| Codecs | UNCOMPRESSED, SNAPPY, GZIP, ZSTD, LZ4_RAW, LZ4 (legacy framing, both Hadoop-framed and raw variants detected per page). BROTLI, LZO: refused by name. `LZ4` (codec 5) is read as Hadoop-framed only when its block headers cover the page exactly and the decoded total equals `uncompressed_page_size`, otherwise as raw LZ4, which must also give that size |
| Encryption | Detected and refused |
| Statistics | Not read: `io_reader_open` takes no filter, so no row group or page is skipped |

- The source is made seekable first. A streaming Thrift compact reader then parses the footer: it checks every length, count and nesting depth against the remaining bytes and spools the row-group and column metadata to a temp stream. Nesting deeper than 64 (`IO_THRIFT_DEPTH_MAX`) is `CN_ERR_IMPORT_CORRUPT`. Lists, maps and schema trees are walked with explicit stacks.
- A page is decoded in windows, with separate cursors for repetition levels, definition levels and values. A page or dictionary larger than the grant is decompressed to a temp stream first. The dictionary keeps its record offsets and then its records in a temp stream. The offset pass checks the size of every decoded record. If all the sizes agree, a lookup multiplies the index by the size to find the record directly. Lookups read the dictionary through the slab cache of `io_hist`, so a dictionary of up to 64 slabs is read from temp once per column chunk.
- Flat columns (maximum repetition level 0) are read per row group without a sort: each leaf column in turn is decompressed and decoded into one temp stream of decoded cells for the row group, with the start offset of each column kept in a `pc_array`; batches are then assembled by reading each column's cells at its own offset with `tmp_stream_read_at`, each column through its own share of one read-ahead slab, so taking one cell of each column in turn does not load the stream's window from disk again for every cell; the stream is dropped at the row group's end. Nested columns (a group: lists, maps, structs) are decoded the same way, each record carrying its definition and repetition levels. Each nested leaf's records are then read in file order and keyed by the row, then, for each list above the leaf that holds an item there, the list's first leaf rank and the item's index, then the leaf's rank; ranks number the column's leaves in output order, and the item indexes come from the leaf's own repetition levels (one counter per list, reset when a list above it repeats), so no other column is needed. One external sort of every nested leaf's records writes the row group in document order to a temp stream: the leaves are read one after another and the sort interleaves them, so memory does not grow with the leaf count and no value is read at random. A key is 12 bytes plus 12 per list level; keys up to 480 bytes (39 list levels) sort as short keys in 4 slabs, longer ones as long keys in 6. Past 681 list levels a key passes the window's 8 KiB: the records then go to a spill stream first, with their full keys, and sort in one pass per 8 KiB chunk of key, the last chunk first, each pass keeping the order of the one before for equal chunks, so the last pass leaves them in key order; the cells stream waits as saved bytes meanwhile. The assembler keeps the key it expects in the window for its first 8 KiB and in a `pc_array` past that, and compares a record's key from where the two last differed. A leaf whose levels give more or fewer rows than its row group, or a repetition level with no list item before it, is `CN_ERR_IMPORT_CORRUPT`.
- A VARIANT value is decoded by the Parquet Variant encoding spec: an object becomes a MAP keyed by its field names, an array a LIST, and each primitive the engine's scalar of the same meaning, with decimals exact (DECIMAL), timestamps exact to the nanosecond (DATETIME at offset 0 when adjusted to UTC, else LOCAL_DATETIME), time as LOCAL_TIME, binary as BYTES, UUID as UUID and the Variant null as null. Nesting has no depth limit: the tree is walked twice with an explicit `pc_stack`, once to check it and measure each container, once to write it, and a value above 1,000 bytes goes to a temp large value. The metadata version must be 1 and a primitive id at most 20, else `CN_ERR_UNSUPPORTED`; a cut element, an offset outside its element, object keys that repeat or are out of order, a string that is not UTF-8, a time outside a day, bytes after the top element, or elements that share bytes (a container whose children take more bytes than its fields, which the encoding forbids) give `CN_ERR_IMPORT_CORRUPT` with the row. Since no element is shared, the decoded value is a bounded multiple of the binaries plus the dictionary keys it repeats, and it streams to temp like any large value. A column declared as BYTES in `io_options.schema` reads raw: a 2-item LIST `[metadata, value]` of BYTES.
- A shredded VARIANT (VariantShredding.md: a `typed_value` beside an optional `value`), and any VARIANT inside a list, map or struct, is read as a nested column: the group's `metadata`, `value` and `typed_value` become its leaves, the outermost group's metadata serving every value under it. A row's value is rebuilt as the spec's reconstruction gives it: a set `typed_value` wins, a shredded object becomes a MAP of its shredded fields merged in key order with the fields its `value` object holds, a shredded array a LIST, a shredded primitive the engine's scalar of the column's type, else the `value` binary is decoded; a field set in neither is missing from its object, and a VARIANT set in neither is null. The two binaries of a nested VARIANT stay in the cells stream. A `value` that is not an object beside a set `typed_value`, a shredded field also present in `value`, a `typed_value` list that is not 3-level, a MAP-annotated `typed_value`, a field other than `metadata`, `value` and `typed_value`, and a missing or null metadata are `CN_ERR_IMPORT_CORRUPT`. Declared as BYTES, every VARIANT in the column, shredded, nested or plain, reads as its `[metadata, value]`: the outermost metadata as it is, and a value binary of the Variant encoding, its unshredded parts copied as they are and its shredded ones re-encoded (an integer as int64, a float as double, a decimal in the narrowest of 4, 8 and 16 bytes, a timestamp in microseconds when it has no finer part, an object's fields under the metadata's ids in key order, each container's offsets and ids in the fewest bytes). The first walk measures each item, so a container's offsets are known before its items are written. A shredded field name missing from the metadata, a `typed_value` the Variant encoding cannot hold (a time adjusted to UTC or finer than a microsecond), and a container above 4 GiB, which its offsets cannot reach, are `CN_ERR_IMPORT_CORRUPT`.
- The assembler builds each nested cell from that stream in two walks over the column's schema tree with an explicit `pc_stack`: the first checks each record's key and levels against the tree and measures each container into a paged array, the second writes. A record's definition level tells, for each ancestor, whether it is present, null (below the ancestor's optional level) or an empty list (defined, with no item); every leaf under a null or empty ancestor carries the same marker, which is checked for each leaf and written once. Leaves that disagree on a row's shape give `CN_ERR_IMPORT_CORRUPT` with the row and column. A struct becomes a MAP keyed by its field names, which must be UTF-8 and unique, else `CN_ERR_IMPORT_CORRUPT`; a null field stays as a null value. A MAP whose keys are strings stays a MAP, so its entries must be in key order: when the map closes in the first walk its entries are sorted by key, in the reader's window when they fit, else by one sorter with long keys (6 slabs) reused from map to map, and keys that tie on their first 16,384 bytes compare their rest; the second walk writes the entries in that order. A repeated or null key is `CN_ERR_IMPORT_CORRUPT` with the row. A MAP with keys of another type becomes a LIST of `[key, value]` LISTs in file order, with null for a missing value, since an engine MAP has string keys. A cell above 1,000 bytes goes to a temp large value.

Writing: a Parquet export is three operators. `ParquetTranspose` cuts the query's rows into row groups, a new one at 128 MiB of values or 1,000,000 rows, and gives each non-null cell as a row `(group, column, row, value)`, a cell above an inline value as its temp large value, and each group's size as `(group, -1, rows, null)`; at the end it gives each column's note as `(-1, column, 0, note)`: the largest decimal scale among its values, and whether a time or datetime has a part finer than a microsecond or lies outside int64 nanoseconds or microseconds; a `Sort` on the first three columns makes them column-major, the notes first and each group's size first; `ParquetWrite`, the `FileWrite` operator with the Parquet writer, takes them in that order, finishes each page in a temp stream (data page v1, PLAIN values, RLE definition levels, its codec in the same pass), writes it to the sink and spools the column chunk metadata. A new page starts at 1 MiB of values or 16 KiB of definition levels, and the footer metadata is written last; a value too large for a page's 32-bit sizes is an error and the export is not published. A column takes the physical and logical type of its declared type, or of its first value when it is declared any: a later value of another type, a time or datetime with an offset other than 0 or a zone, and a duration, IRI, list or map are `CN_ERR_EXPORT_LOSSY`; a column with no value is an INT32 of logical type UNKNOWN. A decimal column takes its note's scale and every value is raised to it, exactly; a negative scale counts as 0. Times and datetimes are written in microseconds, or in nanoseconds when the note shows a finer part; a datetime outside the unit's int64 range is `CN_ERR_EXPORT_LOSSY`. Each column also carries the older ConvertedType for readers that predate LogicalType: UTF8 for a string, DECIMAL with its scale and precision, DATE, and TIME_MICROS and TIMESTAMP_MICROS for a time and a datetime; a nanosecond column, a local time or local datetime (the converted time types mean UTC), a UUID and a column with no value carry none. The Arrow IPC writer takes the same notes for its decimal128 scale and its time and timestamp unit. The Sort stages the cells in temp, spilling as any sort does; the writer holds one page and the footer metadata. A file sink writes under a staged name and is renamed only after the footer, and a host sink that fails or meets an error gets `finish(false)`, so a failure after the first row group publishes nothing.

## Bulk loader

The loader holds its vectors in slabs while the grant grows. Each vector moves to pages when growth fails. The copy works in runs ending at a slab or page boundary and skips zero runs. A sort returns only the extra grant for its merge and run area. Vectors and key maps keep their own grant until they spill or close. Forward streams feeding the property, label and relationship sorts can keep a prefix in granted slabs. The first spill sends the remaining bytes to temp. The reader releases each slab as it consumes the prefix, then reads the suffix from temp. The integer key map saves whole sort and merge passes, so when its grant cannot grow, every prefix being written moves to temp ahead of its stream's bytes already there and its slabs go to the map, whose grant they stay in, since a freed slab can go to the cache at once; what the map leaves of them at the end of parsing goes to merging. A reader of a sealed stream in temp reads ahead in `TMP_DEPTH` slabs when the grant grows by them, and gives them back at its close.

`COPY … FROM` runs inside its statement, on the statement's grant, in these stages, over paths and bound host sources. `bulk` is true by default; `bulk: false` uses the append path below on any graph, an empty one included. A pass that joins into a sorter needs more than a statement's smallest grant of 19 slabs, so the load first grows a smaller grant towards 31, a slab at a time while growth is given. A resident fixed-width run may perform stable least-significant-byte radix passes over normalized keys. Workers first count their local buckets, then scatter references to the original records at offsets determined in chunk order. Constant digits and an already sorted suffix require no pass. Runs with large values, spills, or too little workspace use the external sorter. Nothing of the load is visible before its commit: until then the database file holds only unreferenced pages of it. After a crash before the commit the load is run again from the start: a partial load is not resumed.

For sorted integer node keys, a contiguous label domain maps directly to its first assigned ID plus the key offset. A rank bitmap handles bounded gaps. When all the nodes have such keys and their labels are constant, the loader places their side ranges by rank within each label. A sparse map uses a flat table sized from the key count, with a sort and merge when the grant is insufficient.

On an empty graph without declarations the driver can defer resident runs. It opens each builder on the statement worker, hands independent runs to available workers and publishes the completed references together. When the grant is sufficient, large resident runs of small records are split at offset slab boundaries into four sorted ranges. The workers build leaves independently and save their separators, summaries and counts in the idle radix bank. The parent feeds these cells to the inner builder in range order. Every range but the first starts with its full first key. The load transaction takes the checkpoint commit path from the start and keeps no redo stream. Interning names and sets uses separate system transactions, as specified in 07-mvcc.md.

The loader releases the node runs before resolving relationships. For ends resolved in input order by rank, a compact record holds source, type and destination as three big-endian 32-bit ids and a four-byte payload length. Only edges with properties carry side offsets. Stable ordering preserves the input sequence for equal triples. The outgoing rank supplies the relationship id. A stable sort by type gives the type index, then a stable sort by destination gives the incoming index. Property records carry two ids and one encoded value. Wider ids use full keys. The external sorter uses the input ordinal to break ties when a compact run spills.

One load takes any number of sources together, in one `COPY … FROM [source, …]` list. A source is a granted path or a bound host source (20-c-api.md). A node source names its label set or a label column, its key label and its key columns (the key label is one of its labels and names the ID space of its keys). A relationship source names its type or a type column, its source and target key columns, and the node label each key belongs to. Formats may differ between sources. Together they form one job, one set of sorted streams and one commit: relationships resolve their ends against the node map of the same load (stage 3), and on the append path also against existing nodes, so a graph split over many node and relationship files is published or refused as a whole. Input order across sources is list order, then byte offset.

1. Parse and stage. Each node row gets an input sequence, the pair `(source ordinal, row ordinal)`, a 12-byte key (`u32` BE, then `u64` BE). A reader's batches carry the row ordinal in column 0; the job keeps each pair in a paged array and uses its input-order index in the sorters. Each sorter key carries up to 464 bytes followed for longer keys by the position of its tail in a paged byte array. Tied prefixes compare through the end of the keys. Each property value is staged once, as `(input sequence, property key, value)` in the job's side stream, in input order; a value above 1,000 bytes travels as a temp large value. After stage 2 (nodes) and stage 4 (relationships), the `(input sequence → id)` map, sorted by input sequence, is merged with the side stream, and the joined `(property key, id, value)` records are sorted into `KS_NPROP` and `KS_EPROP` order. Relationship rows are staged as `(source key, target key, type, input sequence)` with their properties alongside. Names and RDF terms are interned as below.
2. Resolve node keys. The first node key for a label determines the type of each key component across sources in the load. Later keys and their stored properties use those types. A failed cast gives `CN_ERR_CONSTRAINT`. Sort nodes by `(key label, typed key)`, comparing full keys. Duplicates are adjacent: error by default, or keep first or last by input order (file list order, then byte offset). The kept row is the node, whole: its labels and properties, none of the dropped rows'. Assign node ids in this order from 0; nodes without key columns follow, in `(key label, input sequence)` order. The sorted `(key → id)` stream is the node map.
3. Resolve relationships. Sort relationships by source key and merge with the node map; sort the result by target key and merge again. A missing end is an error by default, or the row goes to the reject stream, or the node is created, as the caller chose. A relationship end names a key label and key columns; its key is cast to the type of that key label's key columns, and a value that does not cast is a row error. A created end node gets the key label and, as properties, the key columns the key label's node sources map to properties, or in append mode the properties of the label's declared key; a label with neither gets nodes with no property. Under `create` the relationship rows are parsed before the node rows' join, so each end joins the node sorter as a candidate row of its key label: the id pass keeps a candidate only when no load row and no graph node holds its key, keeps one candidate per key, and does not count the others as duplicates. Created nodes take ids from the same sequence as loaded ones and count in `nodes_created`. When the grant allows, the node keys of the load are held in an in-memory key map (`ld_keymap.c`), in slabs the grant gives beyond the job's minimum, so each end costs two hash lookups while its row is read; when a grow is refused, the merges above run instead. For strictly increasing single integer keys grouped by label, a bitmap stores the key offsets and the number of earlier keys before each word. A lookup counts earlier bits in that word and adds the label's starting id. With static relationship types and this map, the parser resolves both endpoints during conversion. Source positions occupy one entry per consecutive run.
4. Order relationships by `(src, type, dst, input sequence)`. On an empty graph the key map checks this order as it resolves the ends. Ordered input goes straight to the builder. Otherwise the final merge feeds the builder. Number relationships consecutively from zero in this order. Each installed outgoing row supplies the records for `KS_IN` in `(dst, type, src, rel_id)` order and `KS_RTYPE` in `(type, src, rel_id)` order. Sort each stream before building its tree, except that a single type already has the required type order. At open the job requests 16 extra slabs for an eligible integer key map and 30 for merging up to 32 inputs. When the merge grant is unavailable, short-key sorts request growth individually. At minimum grant fixed keys merge two inputs and keys with referenced tails merge four. Each sorter releases unused growth above its opening grant at close.
5. Publish, by one of two paths.

A key column is also stored as a property of its node. A graph holds no data when it has no node and no quad. On the append path, a key that already exists follows the duplicate policy, like a duplicate inside the load. A reject record is the reader's record plus the reason and, for a duplicate, the input sequence of the row it collides with. The new instance gets its id from the catalog sequence in the publishing transaction. Node ids and `rel_id`s are the first value of the new instance's sequence plus the rank, so "from 0" in this document means from that first value.

The options and items of `COPY` that the loader takes are these. The statement options are `graph`; `bulk`; `silent`; `duplicates` with `'error'`, `'first'` or `'last'`; `missing` with `'error'`, `'reject'` or `'create'`; `on_error` with `'stop'` or `'skip'`; `reject`, a path or a parameter bound with `cn_bind_sink`; `reject_limit`; `batch_rows`, an integer of at least 1. The item keys are `format` (with none, a path whose extension names another format than CSV is `CN_ERR_ARGUMENT`, as for `COPY TO`) with `csv`, `tsv`, `edges`, `jsonl`, `json`, `graphml`, `parquet`, `ntriples`, `nquads`, `turtle`, `trig`, `rdfxml`, `jsonld`, `arrow_c`, `arrow_stream` or `arrow_file`; `header`, `all_text`, `null_text`, `base_iri`, `delimiter`, `quote`, `escape` and `comment`, where a `jsonl` or `json` item with any of these but `base_iri` is `CN_ERR_SEMANTIC`; `encoding` with `utf8`, `utf-8`, `utf16le`, `utf-16le`, `utf16be`, `utf-16be`, `latin1`, `windows-1252` or `cp1252`; `outer_codec` with `none`, `gzip` or `zstd`; `columns`, `types`, `properties`, `skip`, `key`, `key_label`, `label_column`, `type_column`, `from`, `to`, `from_label`, `to_label` and `rdf_graph`. `types` applies to text formats only and takes the ten type names `BOOLEAN`, `INTEGER`, `FLOAT`, `STRING`, `DATE`, `LOCAL TIME`, `ZONED TIME`, `LOCAL DATETIME`, `ZONED DATETIME` and `DURATION`; another type text is `CN_ERR_SEMANTIC`. A relationship item named `_` takes its type from `type_column`, and without that key the name `_` is `CN_ERR_SEMANTIC`. A `label_column` value is split on `;`, the separator of `:LABEL` in Neo4j's import and in the CSV pair `COPY GRAPH ... TO` writes: each part is a label, and an empty part gives none, so `'A;B'` gives two labels and `'D;;E;'` two. A `;` is always a separator, never part of a label; the exporter refuses a label holding `;` with `CN_ERR_EXPORT_LOSSY`, so an exported pair reloads with the labels it was written from.

A `reject` parameter bound with `cn_bind_sink` receives the bytes a reject file would get. The job writes them to a `TMP_FORWARD` temp stream. When the load has run, the operator passes that stream to the host, one slab per `write`, then calls `finish(1)`. Each call is made on the host thread inside `cn_execute` or `cn_result_next`, before the result row. A load with no rejected row only calls `finish(1)`. A failing `write` or `finish` fails the statement with its status, and nothing the load wrote is committed. A load that fails, at `reject_limit` or on any other error, gives the sink no `write` and one `finish(0)`, from the host thread.

A name or text of an item has no length limit: a label, type, property name, key column, end label, `null_text`, `base_iri` or `rdf_graph` IRI longer than 65,520 bytes is kept as a temp large value of the statement and compared and stored piece by piece.

CSV and TSV compare an unquoted field to `null_text` byte for byte, including when sampling a record staged in temp. A match or an unquoted empty field is null. When the source has one column, a blank record represents one null. Quoted fields never match the null marker. Export writes the marker in pieces and refuses a marker containing the delimiter, quote, escape, CR or LF with `CN_ERR_ARGUMENT`. Export writes every field, a string, a number, a temporal value, a label or a node id, through one encoder: CSV quotes a scalar whose text equals the marker or holds the delimiter, the quote character, CR or LF, and escapes its quotes and escapes as a string's. In an unquoted format such a value gives `CN_ERR_EXPORT_LOSSY`.

An undefined Windows-1252 byte gives `CN_ERR_IMPORT_CORRUPT`. An encoding outside the list gives `CN_ERR_UNSUPPORTED`. A source is a path, a parameter bound with `cn_bind_source` or `cn_bind_arrow_source`, or a list mixing them.

`format: 'arrow_c'` reads a parameter bound with `cn_bind_arrow_source` (11-values-api.md), and only such a parameter takes it; either mismatch, and a path with that format, is `CN_ERR_SEMANTIC`. The IPC formats `arrow_stream` and `arrow_file` read a path or a parameter bound with `cn_bind_source`. A forward source is staged in temp. The reader checks the message and buffer lengths, the stream end marker and, for files, the magic, footer bounds and batch blocks. It converts the little-endian record batches to the same row stream as `arrow_c`, including dictionaries, nested values, LZ4 and zstd buffer compression and the `arrow.uuid` extension. Invalid framing fails the source with `CN_ERR_IMPORT_CORRUPT`. A big-endian schema or unknown compression codec gives `CN_ERR_UNSUPPORTED`. In all three formats the schema names and types the columns, so `columns` and `types` are refused as for Parquet. Arrow rows count from 1 in messages and rejects, as a CSV file's do.

Names never take ids in arrival order. Labels, types and property keys named by the load's spec or by column headers, including JSON object keys, are interned when the job opens, in spec order, then column order. Names found in data (label and type columns) are collected in a unique sorter during parsing, then interned in byte order in one batch. Records carry the name until then, and a merge on it rewrites them. Node ids, `rel_id`s and every key order are therefore the same at every `N`.

Each pass reads at most two inputs and writes its outputs. A slab count is the peak of its pass. Streams `R` (staged rows), `S` (properties and rejects, tagged, in input order), `K` (node map and node rows, one stream in key order) and `E` (relationship rows after numbering) are temp streams of the job. At a larger grant, adjacent passes fuse. The records and their `(key, seq)` stay the same, so results do not change.

| Pass | Reads | Writes | Slabs at the minimum |
|---|---|---|---|
| P0 expand | A compressed source that P1 cannot hold with its codec, or a stream source that needs sampling | One uncompressed temp copy | input 1 + codec up to 4 + stream 1 + job 1 = 7 |
| P0 Parquet | Each row group of a Parquet source, column by column | One stream of decoded cells per row group, each column's start offset in a `pc_array`, as the flat reader does; temp holds the decoded cells | zstd column chunks first, decompressed into one page stream: input 1 + zstd 4 + page stream 1 + offsets 1 + job 1 = 8; then each column decoded from the input or the page stream: 1 + codec up to 2 + dictionary 1 + cells 1 + offsets 1 + job 1 = 7; nested leaves decoded the same way into the cells, then all of them through one sorter into the nested stream: sorter 4 (6 past 39 list levels) + cells 1 + nested 1 + job 1 = 7 (9) |
| P1 parse | Each source in list order (parallel ranges when the grant allows) | `R` (node rows or relationship rows, typed keys), `S`; distinct data-driven names to a unique sorter only when label or type columns exist | window 1 + batch 1 + codec up to 2 (a zstd source is expanded by P0) + `R` 1 + `S` 1 + job 1 = 7; a Parquet source zips its P0 cell streams with `tmp_stream_read_at` through one cache slab: 1 + batch 1 + `R` 1 + `S` 1 + job 1 = 5 |
| P1n names | The names sorter | Interned names in byte order (I10) | sorter 4 + job 1 = 5 |
| P2 nodes | `R` nodes into a sorter keyed `(key label, typed key)` | `K`: `(key label, key, node id, seq, label set, prop set)`; duplicates resolved; ids from 0 in that order | run forming: reader 1 + sorter 4 or 6 + job 1; merge: sorter 4 or 6 + `K` 1 + job 1 = at most 8 |
| P3 source ends | `R` relationships sorted by `(src key label, src key)`, merged with `K` | `E1`: `(dst key label, dst key, src id, src label set, type, seq)`; misses tagged | at most 8 |
| P4 target ends | `E1` sorted by `(dst key label, dst key)`, merged with `K` | `E2`: `(src, type, dst, seq, end label sets)`; misses tagged | at most 8 |
| P4c created ends | With `create`, before P2: each relationship end, written by P1 to an ends stream, joins the P2 sorter as a candidate row | A candidate that no load row and no graph node keys becomes a node of P2, with the next id | the P2 sorter + ends stream 1 + job 1 |
| P5 order | `E2` sorted by `(src, type, dst, seq)`, fixed 32-byte keys | `KS_OUT` (builder), `rel_id` from 0 in order, `E3`: `(dst, type, src, rel_id)`, `(type, src, rel_id)`, `(seq, rel_id)` tagged | sorter 4 + builder 2 + `E3` 1 + job 1 = 8 |
| P6 to P8 | `E3`, one tag per pass | `KS_IN`, `KS_RTYPE`, the `(seq, rel_id)` map | run forming 1 + 4 + 1; merge 4 + builder 2 + 1 = 7 |
| P9 node trees | `K` in id order, then the `(label, node)` sorter | `KS_NODE`, `KS_LABEL` | 1 + builder 2 + sorter 4 + 1 = 8 |
| P10 rekey | The `(seq, id)` map of nodes, then of relationships, merged with `S` in seq order | `(prop, id, value)` into a sorter, then `KS_NPROP` and `KS_EPROP` | merge-join: map sorter 4 + `S` 1 + out stream 1 + job 1 = 7; build 4 + 2 + 1 = 7 |
| P11 statistics | The counts (`combine` sorter) | `KS_STATDELTA` pairs `(sum, 0)` | 6 + 2 = 8 |
| P12 publish | — | One checkpoint-path commit | job 1 |

The append path runs P1 to P4c with the merge against the existing nodes added to P3 and P4, then applies the rows through `store` in one transaction.

Fast path, when the target graph holds no data and declares no index and no constraint (a graph that declares one takes the append path, which maintains and checks them row by row): first, the gate check and snapshot registration of the append path below, in the same single hold and before `mem_admit`. Replacing a graph instance is a covered write of every index and constraint of that graph (07-mvcc.md), so a load never starts while a build of that graph holds a gate, and a build whose gate is added later waits for the load in its step 2 and then scans the published instance. Then the loader builds the base trees of a new graph instance directly from the sorted streams (`KS_NODE`, `KS_LABEL`, `KS_NPROP`, `KS_OUT`, `KS_EPROP`, `KS_IN`, `KS_RTYPE`, statistics as `MERGE_SUM` base pairs). Every run it allocates gets its `KS_STAGED` owner row under the load's staging owner (a fresh id of sequence 11) in the same hold that sets its space-map bits (05-tree.md rule 10), so a checkpoint during the build never captures a page without its owner; an abort, a failure or a crash before publication leaves an unpublished owner whose rows the reclaim task frees (at the abort, or after the next open). At every pass boundary the job reads the catalog entry of the empty instance the name held at open, at the latest committed state (`store_graph_changed`); if a version newer than its snapshot exists, it fails with `CN_ERR_CONFLICT` at once instead of at its commit. The publish step names only the trees that hold entries, so a tree with none (`KS_EPROP` of relationships without properties) is not published. The loader then verifies counts (nodes staged = nodes built, relationships staged − rejected = entries in `KS_OUT` = entries in `KS_IN`) and commits one transaction on the checkpoint path that points the graph's catalog entry to the new instance, writes the node, relationship and term sequences, whose ranges the load took with `txn_seq_take`, above every loaded id, and publishes the staging owner (`bt_meta_publish`) in the same edit as the catalog entry's install, so that edit touches a bounded number of pages for any build size; the owner's `KS_STAGED` rows are retired afterwards, 64 per background step, without touching their bits. By the conflict rule of 07-mvcc.md the commit fails with `CN_ERR_CONFLICT` if any transaction wrote into the old instance meanwhile, and every transaction that wrote there concurrently conflicts with it. Readers that began earlier keep resolving the name to the old, empty instance; the new data becomes visible to snapshots at or after the commit, in one step, after both roots are synced. The commit's own checkpoint writes `KS_SEQ = next` in its C1 (08-log-recovery.md), so after a clean or unclean reopen no loaded `rel_id` or node id is issued again.

Append path, when the target graph already holds data: the sorted streams are applied through the ordinary write operations of `store`, in key order, in one transaction that commits on the checkpoint path. After parsing, the job takes one range of `n` values from the instance's relationship-id sequence (`ckpt_seq_take`), `n` the relationship rows staged; a row's `rel_id` is `first +` its relationship row ordinal (sources in list order, rows in input order), so it never meets an existing `rel_id`. Rejected rows leave unused values; ids are never reused, so gaps are harmless. Every row is an ordinary version in the delta with ordinary conflict checks, so snapshot isolation and serializable validation hold without any special rule. Each transaction of the load, one per batch of a batched load, registers the full-text and vector indexes its snapshot declares (`store_search_register`) and flushes them before it commits. Existing keys are resolved by merging the sorted input with the existing nodes of each key label whose keys the load holds. Where the graph declares a uniqueness or node key constraint on exactly the label's key properties, in their order, each key of the load (a node row's key and each relationship end's) probes the constraint's `KS_KEY` entries, so only the nodes those keys name are read and the work follows the load's size, not the graph's. Otherwise the key of every node of the label is read, which costs time in proportion to the label's nodes for every load and every batch of a batched load; declaring the key as a constraint avoids it. A key label none of whose keys the load holds reads no existing node, unless the load has relationship sources and no constraint: its relationship rows are then read after the node join, and every key label reads its existing nodes. A key that the graph already holds follows the duplicate policy: `error` fails with `CN_ERR_CONSTRAINT` (`already exists in the graph`), `first` keeps the graph's node and counts the load's rows for it in `duplicates_dropped`, and `last` keeps the graph's node, its id and its relationships, and gives it the load's last row of the key: the row's properties replace all of the node's, as the last row replaces the earlier ones inside a load, and the row's labels are added to the node's, since its other labels may come from sources and statements the load does not see. That row counts in `nodes_loaded` and the key's other load rows in `duplicates_dropped`, and the load's relationships with that key as an end attach to the node. A relationship end whose key label has no node source in the load and no declared key in the graph is `CN_ERR_CONSTRAINT` (`its end's label … has no declared key in the graph, so nodes already in the graph cannot be matched`), and a missing end is `CN_ERR_CONSTRAINT` as well (`has no source node`, or `has no target node`). The drain later folds the rows into the base trees. This path writes each row twice (delta, then base) and is slower than the fast path.

RDF load: an N-Triples, N-Quads, Turtle, TriG, RDF/XML or JSON-LD item, named `_`, loads quads into a graph that exists, else `CN_ERR_ENTITY_NOT_FOUND` (`an RDF load needs an existing graph: create the graph first`); any other name, and a key that shapes columns or a dialect, is `CN_ERR_SEMANTIC`. Its terms go to the sorter with their quad's place and are made unique. Each distinct term becomes its RDF value once: an IRI as is; a blank node label a new blank node id, taken from the term sequence a block at a time, the label scoped to its source; a literal the term a SPARQL constant of it is, so `"42"^^xsd:integer` is the integer 42 and `"1.80"^^xsd:decimal`, not canonical, keeps its exact literal. The values are interned in one batch, in term byte order, into the graph's term dictionary; the occurrences are joined with their ids and sorted by quad, and each quad is written through `store` in the statement's transaction, as the append path writes rows. A quad the graph already holds, or one the input repeats, counts in `duplicates_dropped`; `quads_loaded` counts the others. A term of any length loads: a term with a part in a large value (an IRI, a lexical form, a datatype or a language tag above 1,000 bytes) is keyed by its place, so each occurrence is its own name, its parts are copied into large values the loader owns, and the dictionary finds the equal ones when they are interned; the copies are dropped once the dictionary holds them. A blank node label longer than a sorter record is keyed by its first bytes, its length and its 128-bit SipHash. The item key `rdf_graph`, an IRI, is the graph of every statement that names none; `base_iri`, an IRI or a string, is the base of a Turtle, TriG, RDF/XML or JSON-LD document. A source may be a `file:` IRI, read as the path it names. Under `silent: true` a document that cannot be opened, is not well formed or holds a refused term loads nothing and the statement succeeds; a cancel, temp full, and an I/O error once the document is open still fail. SPARQL `LOAD [SILENT] <file:…> [INTO GRAPH <g>]` is this `COPY` with the format from the file's extension (`.nt`, `.nq`, `.ttl`, `.trig`, `.rdf`, `.jsonld`; another extension is `CN_ERR_UNSUPPORTED` when the statement compiles), `rdf_graph` from `INTO`, `silent` from `SILENT` and `base_iri` from the document's IRI; an IRI that is not a `file:` IRI is `CN_ERR_SEMANTIC` when the statement compiles, so nothing is fetched (23-security.md). Under `SILENT` those two loads do nothing.

Row-wise load (`bulk: false`): the job takes the append path whatever the graph holds. Every row is then an ordinary version written in the statement's transaction, with ordinary conflict checks, and the result is the same as the bulk load's.

Batched load (`batch_rows: n`): a row-wise load that commits every `n` rows in a transaction of its own. The sources are read in their order, node sources before relationship sources as always, and each batch takes the next `n` rows the readers emit (a row a reader rejects is not one of them); the source being read when a batch ends stays open, and the next batch goes on from the row after. Each batch is one append-path job: its rows, the end-of-statement checks and the index maintenance commit together, then the statement goes on in a new transaction, and the last batch commits before the result row is returned. A key a batch repeats from an earlier batch is a key the graph holds, under the duplicate policy; a relationship end is found among the nodes of its own batch and of the batches before, never of a later one. The counts in the result row are the sums over the batches. A failure, including a failed commit, leaves the batches before it committed and the rows of its own batch unwritten, and its message ends with `N rows were committed in K batches before this failure`. The reject records of those batches are published with them. `batch_rows` with `bulk: true` is `CN_ERR_ARGUMENT`; inside an explicit transaction, or under `PROFILE`, where the statement cannot commit as it goes, it is `CN_ERR_NOT_ALLOWED`; with an RDF item it is `CN_ERR_ARGUMENT`, because a blank node label is scoped to its document and a split would give one label two nodes. A batch holds one more slab than a row-wise load: the reader's batch with the rows the next batch takes.

## Export

`COPY (query) TO`, to a path or a bound host sink: any statement result to CSV, JSON Lines, JSON, Parquet, Arrow; `COPY GRAPH ... TO`: whole graphs to CSV pairs (nodes, relationships), GraphML, N-Quads, Turtle, TriG, RDF/XML, JSON-LD. Before writing, the exporter checks that every column type has an exact representation in the target format; if not, it fails with `CN_ERR_EXPORT_LOSSY` naming the column, unless the caller chose a documented tagged form. Output buffers are reserved before writers start. A file named by a statement is created, written and published through the directory-handle protocol of 23-security.md: staged under a random name in the target directory and published onto the final name on success; publication never replaces an existing file, on every OS: an existing target fails the export with `CN_ERR_FILE_ACCESS_DENIED` naming the file, and the staging file is deleted. There is no overwrite option (23-security.md). A value found unrepresentable after output began (an `ANY` cell, an oversized value) fails the export: a file sink's staging file is deleted and nothing is published; a host sink gets `finish(false)`, and the host contract (20-c-api.md) is that it discards everything it received. A closed pipe cancels the statement.

The statement is `COPY (query) TO target [map]`, the only clause of its statement. The target is a string path or a parameter bound with `cn_bind_sink`; the map takes `format` (default `'csv'`; with no `format`, a path whose extension, past a `.gz` or `.zst`, is that of another format, such as `.parquet`, `.arrow`, `.jsonl` or `.nt`, is `CN_ERR_ARGUMENT` naming that format, as it is for a `COPY ... FROM` source), `header` (default true), `delimiter`, `quote`, `escape` and `null_text` as `COPY ... FROM` reads them, which only CSV and TSV use, and `outer_codec`: `'none'` or `'gzip'`, for Parquet also `'snappy'`, and for Arrow only `'none'`. Its one result row is `rows_written`. The writers are CSV, TSV, JSON Lines, JSON, Parquet, Arrow IPC stream and file, and the RDF formats N-Triples, N-Quads, Turtle, TriG, RDF/XML and JSON-LD (three or four columns: subject, predicate, object and graph; a statement in a named graph is `CN_ERR_EXPORT_LOSSY` in a format without graphs, and an RDF/XML predicate must end in an XML name and be none of the `rdf:` names of the syntax, such as `rdf:li`); GraphML is written by `COPY GRAPH` only; `'edges'` is only read, `CN_ERR_UNSUPPORTED`, and `'arrow_c'` names the result's own stream, `cn_result_arrow_stream`. JSON Lines writes one object per row, its keys the column names, and JSON the same objects as the elements of one array: null, booleans, integers, floats (NaN and the infinities are `CN_ERR_EXPORT_LOSSY`), strings, lists as arrays and maps as objects to any depth, which the JSON Lines reader reads back as they were; a date, time or duration column is its ISO 8601 text, read back when the column is declared, as in CSV, and inside a list or map it is `CN_ERR_EXPORT_LOSSY`, as are a set and any other type. Arrow IPC (columnar format version 5, little-endian) writes a schema message, a record batch per row group of the Parquet plan above, and the end-of-stream marker; the file format puts `ARROW1` and its padding before that stream and the footer, with the schema and the batches' blocks, after it. Booleans are `bool`, integers `int64`, floats `float64`, strings `large_utf8`, bytes `large_binary`, UUIDs `fixed_size_binary(16)` with the canonical extension `arrow.uuid`, dates `date32`, local times `time64`, local datetimes `timestamp`, datetimes with offset 0 and no zone `timestamp` with zone `UTC`, each in microseconds or, when the column's note shows a finer part, nanoseconds, decimals `decimal128(38, s)` with the column note's scale, every value raised to it; a date beyond `date32`, a datetime beyond the unit's int64 range or with another offset or a zone, a decimal of more than 38 digits at that scale, and any other type are `CN_ERR_EXPORT_LOSSY`. A column takes its declared type, else the type of its first value in the first record batch; one with no value there is of type `null`, and a value in a later batch is `CN_ERR_EXPORT_LOSSY`. Nothing is written before the first batch is complete. The columns are the query's, named as it returns them, typed by the plan when it knows one type. The plan depends on the format, so Parquet and Arrow are named by a string literal; `'parquet'`, `'arrow_stream'` or `'arrow_file'` from a parameter is `CN_ERR_ARGUMENT`. A host sink cannot wait in the middle of a writer's value, so the writer fills a `TMP_FORWARD` temp stream; when the query's rows end, the operator gives that stream to the host a slab per `write`, then calls `finish(1)`, each call on the host thread inside `cn_execute` or `cn_result_next`. A failing `write` or `finish` fails the statement with its status. A sink the statement took and did not finish gets `finish(0)` from the host thread when the statement fails or closes.

`COPY GRAPH [name] TO target [map]` writes a whole graph: the graph object named, `CN_ERR_ENTITY_NOT_FOUND` when there is none, else the statement's. Its map is the export's, with `format` a string literal, since the plan depends on it: `'csv'` (the default), `'graphml'`, or an RDF format; any other is `CN_ERR_SEMANTIC`. An RDF format writes the graph's quads, its default graph's first. CSV and GraphML write its nodes, then its relationships, and `rows_written` counts both. A CSV pair is two outputs, the nodes at the target and the relationships at the target in `relationships`, each a path under the write grant or a parameter bound with `cn_bind_sink`; one sink bound to both, or one path given for both, is `CN_ERR_ARGUMENT`. Two host sinks get all their bytes, the nodes' first, before either gets `finish(1)`. Their headers follow Neo4j's import: `:ID`, `:LABEL` (labels joined by `;`) and one column per node property key; `:START_ID`, `:END_ID`, `:TYPE` and one per relationship property key; keys sorted by their bytes, and an absent property an empty field. The relationships output is published only when the nodes output was. GraphML declares a key per property, its id `n` or `e` and the key's bytes in hex, with its type (`boolean`, `long`, `double` or `string`), and the keys `labels` and `type` (named `:LABEL` and `:TYPE`). Before the nodes, the plan gives every property of every element as a (key, value) row, sorted by key, so each key's type is checked before any element is written: a key holding values of two types, a value the format cannot hold (a list, a map, a date in GraphML), a label holding `;` and a property named like one of the export's own columns are `CN_ERR_EXPORT_LOSSY` naming the property, and nothing is published. A property key is at most 16 KiB (`CN_ERR_IMPORT_LIMIT`). In `COPY GRAPH FROM`, `GRAPH` is a label.

## Interface

```c
/* Layer 14: sources, sinks, codecs, decompression history, and the format readers and writers. Engine workers, one
 * task at a time per object; host callbacks run on the host thread through the statement's handoff slot. */

struct exec_ctx;
struct exec_batch;

enum : uint32_t {
    IO_PATH_MAX = 32767,
    IO_SAMPLE_ROWS = 1024,
    IO_ERROR_SAMPLE_BYTES = 80,
    IO_THRIFT_DEPTH_MAX = 64,
    IO_XML_ENTITIES_MAX = 10000,
    IO_XML_DEPTH_MAX = 8,
    IO_XML_EXPANSION_MAX = 16777216,
    IO_PARQUET_PAGE_BYTES = 1048576,
    IO_PARQUET_GROUP_ROWS = 1000000,
    IO_PARQUET_GROUP_BYTES = 134217728,
    IO_HANDLE_BYTES = 1024,
    IO_HIST_BYTES = 256,
    IO_FILE_BYTES = 1024,
};

enum io_format : uint8_t {
    IO_FMT_CSV = 1,
    IO_FMT_TSV,
    IO_FMT_EDGES,
    IO_FMT_JSONL,
    IO_FMT_JSON,
    IO_FMT_PARQUET,
    IO_FMT_NTRIPLES,
    IO_FMT_NQUADS,
    IO_FMT_TURTLE,
    IO_FMT_TRIG,
    IO_FMT_ARROW_C,
    IO_FMT_ARROW_STREAM,
    IO_FMT_ARROW_FILE,
    IO_FMT_GRAPHML,
    IO_FMT_RDFXML,
    IO_FMT_JSONLD,
    IO_FMT_CSV_PAIR, /* written only: a whole graph's nodes and relationships files */
};

/* Parquet's CompressionCodec numbers, then the codecs of other formats. */
enum io_codec_id : uint8_t {
    IO_CODEC_NONE = 0,
    IO_CODEC_SNAPPY = 1,
    IO_CODEC_GZIP = 2,
    IO_CODEC_LZO = 3,
    IO_CODEC_BROTLI = 4,
    IO_CODEC_LZ4_HADOOP = 5,
    IO_CODEC_ZSTD = 6,
    IO_CODEC_LZ4_RAW = 7,
    IO_CODEC_LZ4_FRAME = 8,
};

enum io_on_error : uint8_t { IO_ON_ERROR_STOP = 0, IO_ON_ERROR_SKIP = 1 };
enum io_text_encoding : uint8_t { IO_ENC_UTF8 = 0, IO_ENC_UTF16LE, IO_ENC_UTF16BE, IO_ENC_LATIN1, IO_ENC_CP1252 };
enum : uint8_t { IO_COL_NOT_NULL = 1u << 0, IO_COL_RAW_BYTES = 1u << 1 };

/* read: CN_EOF with *n 0 only at the end. read_at and size are null for streams. close is called once and never
 * fails. ordinal is the source's place in its statement's list, named in errors when there is no path. */
struct io_source {
    cn_status (*read)(void *ctx, uint8_t *dst, uint32_t cap, uint32_t *n);
    cn_status (*read_at)(void *ctx, uint64_t off, uint8_t *dst, uint32_t cap, uint32_t *n);
    cn_status (*size)(void *ctx, uint64_t *bytes);
    void (*close)(void *ctx);
    void *ctx;
    uint32_t ordinal;
    uint8_t format; /* a host source whose binding fixes its format: that IO_FMT_*; else 0 */
};

/* finish is called exactly once; commit false: discard every byte written. */
struct io_sink {
    cn_status (*write)(void *ctx, const uint8_t *src, uint32_t n);
    cn_status (*finish)(void *ctx, bool commit);
    void *ctx;
};

/* Declared columns, read one at a time; name is borrowed until the next call. tag FMT_TAG_NULL means sample. */
struct io_column {
    cn_slice name;
    uint8_t tag;
    uint8_t flags;
    uint8_t pad[6];
};

struct io_schema {
    uint64_t n_columns;
    cn_status (*column)(void *ctx, uint64_t index, struct io_column *out);
    void *ctx;
};

/* Every pointer and slice is borrowed until the reader or writer closes. Code points 0 mean none. */
struct io_options {
    const struct io_schema *schema; /* null: the header or the file's own schema */
    struct io_sink *reject;         /* with IO_ON_ERROR_SKIP: file, row, offset, reason, raw bytes */
    struct base_src null_text;
    struct base_src base_iri;
    uint64_t reject_limit;
    uint64_t xml_expansion_max;
    uint32_t xml_entities_max;
    uint32_t delimiter;
    uint32_t quote;
    uint32_t escape;
    uint32_t comment;
    uint8_t xml_depth_max;
    uint8_t encoding;
    uint8_t on_error;
    uint8_t outer_codec; /* text formats: IO_CODEC_NONE, IO_CODEC_GZIP or IO_CODEC_ZSTD; writers: also the Parquet codec */
    bool header;
    bool all_text;
    bool graphml_edges; /* GraphML: the rows are the edges, else the nodes */
};

struct io_counts {
    uint64_t rows_read;
    uint64_t rows_emitted;
    uint64_t rows_rejected;
    uint64_t bytes_read;
};

struct io_file {
    alignas(8) uint8_t state[IO_FILE_BYTES];
};
struct io_seekable {
    alignas(8) uint8_t state[IO_HANDLE_BYTES];
};
struct io_hist {
    alignas(8) uint8_t state[IO_HIST_BYTES];
};
struct io_codec {
    alignas(8) uint8_t state[IO_HANDLE_BYTES];
};
struct io_reader {
    alignas(8) uint8_t state[IO_HANDLE_BYTES];
};
struct io_writer {
    alignas(8) uint8_t state[IO_HANDLE_BYTES];
};

/* A database's file-access setting and grant table (see 23-security.md): file_access is CN_FS_NONE, CN_FS_GRANTED_ONLY
 * or CN_FS_ALL; rights are CN_FS_READ | CN_FS_WRITE. Host threads may grant and revoke while
 * workers open files. */
enum : uint32_t { IO_GRANTS_MAX = 32, IO_GRANT_PATH = 512 };
enum : uint32_t { IO_FS_NONE = 0, IO_FS_GRANTED_ONLY = 1, IO_FS_ALL = 2, IO_FS_READ = 1, IO_FS_WRITE = 2 };
/* The setting of the statements of a restricted connection, its own statements (20-c-api.md): no file,
 * CN_ERR_NOT_ALLOWED. */
enum : uint32_t { IO_FS_RESTRICTED = 3 };
struct io_fs {
    os_mutex lock;
    uint32_t file_access;
    uint32_t n_grants;
    os_file_id db_id; /* the open database file: never readable through a statement, whatever name leads to it */
    struct io_grant {
        uint32_t len;
        uint32_t rights;
        char dir[IO_GRANT_PATH];
    } *grants; /* IO_GRANTS_MAX entries, the owner's memory */
};
void io_fs_init(struct io_fs *fs, uint32_t file_access, struct io_grant *grants);
void io_fs_deinit(struct io_fs *fs);
/* Opens dir and stores its canonical path. CN_ERR_ARGUMENT for rights outside read and write, a path of 3,000 bytes or
 * more or a canonical path of IO_GRANT_PATH bytes or more; CN_ERR_MISUSE for a grant past IO_GRANTS_MAX. */
cn_status io_fs_grant(struct io_fs *fs, const char *dir, uint64_t len, uint32_t rights, struct base_error *error);
/* Opens that start after it see no grant. */
void io_fs_revoke_all(struct io_fs *fs);
/* Paths named by a statement, through the protocol of 23-security.md; file holds the open file's state. A sink never
 * replaces a file. */
cn_status io_source_open_path(struct exec_ctx *ctx, cn_slice path, struct io_file *file, struct io_source *out);
cn_status io_sink_open_path(struct exec_ctx *ctx, cn_slice path, struct io_file *file, struct io_sink *out);
/* A COPY path given with no format: CN_ERR_ARGUMENT when its extension, past a .gz or .zst, is that of a format other
 * than CSV, so such a file is neither read nor written as CSV unasked. */
cn_status io_path_format_check(struct exec_ctx *ctx, cn_slice path);

/* out is in itself when it has read_at; otherwise the stream is copied into a TMP_REWINDABLE temp stream, one slab per
 * step, and out reads that. Close in with in->close as usual; io_seekable_close drops the copy. */
cn_status io_seekable_open(struct io_seekable *s, struct run_ctx *ctx, struct io_source *in);
cn_status io_seekable_step(struct io_seekable *s, bool *done);
void io_seekable_source(struct io_seekable *s, struct io_source *out);
void io_seekable_close(struct io_seekable *s);

/* Decompression history: window 0 keeps the whole output. copy appends n bytes from distance back and writes them to
 * dst; CN_ERR_IMPORT_CORRUPT for distance 0, past the output or past the window. The stream's 2 slabs. */
cn_status io_hist_open(struct io_hist *h, struct run_ctx *ctx, uint64_t window);
cn_status io_hist_append(struct io_hist *h, const uint8_t *src, uint32_t n);
cn_status io_hist_copy(struct io_hist *h, uint64_t distance, uint32_t n, uint8_t *dst);
uint64_t io_hist_length(const struct io_hist *h);
void io_hist_close(struct io_hist *h);

/* expect_len is the declared output length, UINT64_MAX when none; it is checked, never used to allocate. in_end marks
 * the last input. done when the output ended and every size and checksum matched. */
bool io_codec_available(uint8_t codec, bool decompress);
cn_status io_codec_open(struct io_codec *c, struct run_ctx *ctx, uint8_t codec, bool decompress, uint64_t expect_len);
cn_status io_codec_run(struct io_codec *c, cn_slice in, bool in_end, uint8_t *dst, uint32_t cap, uint32_t *in_used,
                       uint32_t *out_len, bool *done);
void io_codec_close(struct io_codec *c);

/* text as a value of tag, read as a declared text column reads it (FMT_TAG_TRUE for booleans); out may borrow the
 * text. CN_ERR_IMPORT_CORRUPT if it does not fit the type. */
struct val_ref;
cn_status io_text_cast(uint8_t tag, cn_slice text, struct val_ref *out);

/* next fills out and returns CN_EOF after the last row, CN_WAIT with the exec_ctx's
 * descriptor armed (host source), or an error with position; a rejected row under IO_ON_ERROR_SKIP goes to the reject
 * sink and is counted. Every row carries its input sequence in the batch. schema is valid after open for
 * self-describing formats and after the first next otherwise. */
cn_status io_reader_open(struct io_reader *r, struct exec_ctx *ctx, uint8_t format, const struct io_options *options,
                         struct io_source *src);
cn_status io_reader_next(struct io_reader *r, struct exec_batch *out);
cn_status io_reader_schema(struct io_reader *r, struct io_schema *out);
void io_reader_counts(const struct io_reader *r, struct io_counts *out);
/* Between two batches of a CSV reader over a seekable, uncompressed UTF-8 source: parked it holds no slab, and unpark
 * reads the text again from the next record. */
cn_status io_reader_park(struct io_reader *r);
cn_status io_reader_unpark(struct io_reader *r);
void io_reader_close(struct io_reader *r);

/* close with commit false, or after any error, calls finish(false); a path sink then removes its staging file. */
cn_status io_writer_open(struct io_writer *w, struct exec_ctx *ctx, uint8_t format, const struct io_options *options,
                         struct io_sink *sink, const struct io_schema *schema);
cn_status io_writer_push(struct io_writer *w, const struct exec_batch *in);
cn_status io_writer_close(struct io_writer *w, bool commit);
/* The relationships file of a CSV pair, after open and before the first push. close finishes it, and keeps it only if
 * the nodes file was kept. */
void io_writer_pair(struct io_writer *w, struct io_sink *relationships);
/* The rows pushed so far; for Parquet, the rows of the groups begun; for a whole graph, its nodes and relationships. */
uint64_t io_writer_rows(const struct io_writer *w);

/* What Parquet and Arrow IPC need to know of a column's values before the first byte: the largest decimal scale (a
 * negative one as 0) in the low 32 bits, and the flags below for its times and datetimes. */
enum : uint64_t {
    IO_NOTE_SCALE = 0xFFFFFFFFu,
    IO_NOTE_SUB_MICROS = 1ull << 32,  /* a time or datetime with a part finer than a microsecond */
    IO_NOTE_PAST_NANOS = 1ull << 33,  /* a datetime outside int64 nanoseconds */
    IO_NOTE_PAST_MICROS = 1ull << 34, /* a datetime outside int64 microseconds */
};
uint64_t io_columnar_note(uint64_t note, const struct val_ref *value);
```

```c
/* Layer 14: the bulk loader. There is one job per COPY … FROM with bulk. The job runs inside the statement that issued
 * it: its operator drives ld_bulk_step turn by turn under the statement's grant and exec context. Nothing of it is
 * visible before its commit. A job runs one task at a time. */

struct exec_ctx;
struct sch_wait_desc;

enum : uint32_t {
    LD_JOB_BYTES = 20000,
};

/* The names and texts of a spec are either short or long. A long one (more than LD_TEXT_SHORT_MAX bytes) is a temp
 * large value of text: its cn_slice contains the length of the text and points at the value's lob_loc. Paths are always
 * short. */
enum : uint32_t { LD_TEXT_SHORT_MAX = 65520 };

enum ld_kind : uint8_t { LD_NODES = 1, LD_RELS = 2, LD_QUADS = 3 };
enum ld_role : uint8_t {
    LD_COL_SKIP = 0,
    LD_COL_PROPERTY,
    LD_COL_KEY,   /* nodes: a key column of the key label; also stored as a property under its name */
    LD_COL_LABEL, /* nodes: label names from data */
    LD_COL_TYPE,  /* relationships: the type from data */
    LD_COL_SRC_KEY,
    LD_COL_DST_KEY,
};
enum ld_duplicate : uint8_t { LD_DUP_ERROR = 0, LD_DUP_FIRST, LD_DUP_LAST };
enum ld_missing : uint8_t { LD_MISSING_ERROR = 0, LD_MISSING_REJECT, LD_MISSING_CREATE };
enum ld_path : uint8_t { LD_PATH_FAST = 1, LD_PATH_APPEND = 2 };

/* Names read one at a time; each is borrowed until the next call. */
struct ld_names {
    uint64_t n;
    cn_status (*get)(void *ctx, uint64_t index, cn_slice *out);
    void *ctx;
};

/* property is the stored name of a LD_COL_PROPERTY or LD_COL_KEY column. Empty means the column's header name. Borrowed
 * until the next call. */
struct ld_column {
    cn_slice property;
    uint8_t role;
    uint8_t pad[7];
};

/* One source. input is opened by the host, or is null with path set; the job opens a path when it reads it. Slices and
 * pointers stay valid until ld_job_close. */
struct ld_source {
    struct io_source *input;
    cn_slice path;
    const struct io_options *options;
    struct ld_names labels; /* LD_NODES: the label set, unless an LD_COL_LABEL column gives it */
    cn_slice key_label;     /* LD_NODES: one of labels, the ID space of its keys; empty: no key */
    cn_slice type;          /* LD_RELS: empty when an LD_COL_TYPE column gives it */
    cn_slice src_label;     /* LD_RELS: key labels of the ends */
    cn_slice dst_label;
    cn_slice rdf_graph;     /* LD_QUADS: the graph IRI of a statement without one; empty: the default graph */
    uint64_t n_columns;
    cn_status (*column)(void *ctx, uint64_t index, struct ld_column *out);
    void *column_ctx;
    uint8_t kind;
    uint8_t format;
    uint8_t pad[6];
};

struct ld_spec {
    cn_slice graph; /* the target graph's name */
    uint32_t n_sources;
    cn_status (*source)(void *ctx, uint32_t index, struct ld_source *out);
    void *ctx;
    struct io_sink *reject; /* with IO_ON_ERROR_SKIP or LD_MISSING_REJECT */
    uint64_t reject_limit;
    uint8_t duplicates;
    uint8_t missing;
    uint8_t on_error;
    bool rowwise; /* bulk: false: the rows are written as ordinary versions (the append path) on any graph */
    bool silent;  /* LD_QUADS: a document that cannot be read loads nothing and is no error (SPARQL LOAD SILENT) */
    uint8_t pad[3];
    uint64_t batch_rows; /* rowwise: a job stops after this many rows and the next batch goes on (ld_job_next); 0: none */
};

/* The execution context of the issuing statement: its run_ctx (account, temp, pool), its transaction and its lob cache.
 * Borrowed for the job's lifetime. */
struct ld_env {
    struct exec_ctx *exec;
};

/* rows_read = loaded + rejected + duplicates_dropped (invariant 1). */
struct ld_result {
    uint64_t rows_read;
    uint64_t nodes_loaded;
    uint64_t rels_loaded;
    uint64_t quads_loaded;
    uint64_t rows_rejected;
    uint64_t duplicates_dropped;
    uint64_t nodes_created;
    uint8_t path;
    uint8_t pad[7];
};

struct ld_job {
    alignas(8) uint8_t state[LD_JOB_BYTES];
};

/* Reads nothing yet: checks the shape of the spec (CN_ERR_ARGUMENT naming the source) and keeps the pointers. */
cn_status ld_job_open(struct ld_job *job, const struct ld_env *env, const struct ld_spec *spec);
/* One turn of the current stage: a whole pass, or the part of it up to a wait. Returns CN_WAIT with ld_job_wait armed;
 * any other error ends the job with nothing published. done is set after the commit. After a wait, call it again with
 * the same job. */
cn_status ld_bulk_step(struct ld_job *job, bool *done);
struct sch_wait_desc *ld_job_wait(struct ld_job *job);
/* The counts of the job, or of its last batch. */
void ld_job_result(const struct ld_job *job, struct ld_result *out);
/* After done with spec.batch_rows: the batch stopped at batch_rows rows, and there may be more input. The caller
 * commits. ld_job_next then starts the next batch where this one stopped, with the source it was reading still open,
 * and ld_bulk_step runs it. */
bool ld_job_more(const struct ld_job *job);
cn_status ld_job_next(struct ld_job *job);
/* May be called in any state and never fails. The staged owner of an unpublished load is left to the reclaim, and every
 * stream and sorter is dropped. */
void ld_job_close(struct ld_job *job);

/* For tests (u_ld_parallel_past_2_32): while n is not 0, a fast-path load takes, in place of relationship sources, n
 * relationships of type `type` from its node of rank src to its node of rank dst. They come as the sorted runs that the
 * relationship passes read, generated as they are read and never staged in temp. */
struct ld_synthetic {
    uint64_t n, src, dst;
    cn_slice type;
};
extern struct ld_synthetic ld_test_synthetic;

/* Registers the bulk COPY operator. Called by api/modules.c before the workers start. */
cn_status ld_register(void);
```

## Data structures

| Structure | Size |
|---|---|
| Reader state, CSV, TSV, N-Triples, N-Quads | window 1 + codec (0, or 1 for inflate) + output batch 1 + side stream 1 (rejects) |
| Reader state, JSON Lines | the same + growable work arrays (the JSON nesting, the column index by name, the row's cells), open only inside one read call |
| Reader state, JSON document | first pass: window 1 + codec + the JSON Lines temp stream 1; then the JSON Lines reader over that stream, which temp holds whole until the reader closes |
| Reader state, Turtle, TriG | the same + a growable work array (the graph label, resolved IRIs, open brackets) + a temp stream for a statement longer than the window |
| Reader state, XML, JSON-LD | the same + a `pc_stack` page |
| Reader state, any text format over zstd | two phases: the whole source is decompressed into the zstd history, a `TMP_FORWARD` temp stream kept whole and never copied out (window 1 + zstd 4 = 5, nothing else open but the output batch), then parsed from that stream (window 1 + stream 1 + output batch 1 + side stream 1 = 4, + a `pc_stack` page for Turtle, TriG, XML and JSON-LD); temp holds the decompressed file, bounded by the temp limit and refused with `CN_ERR_TEMP_FULL` like any spill |
| Reader state, Parquet zstd page phase | window 1 + zstd 4 = 5: the page is decompressed into the zstd history, kept whole as its own temp stream, with no dictionary or cells stream open |
| Reader state, Parquet decode phase | window 1 + codec up to 2 + dictionary stream 1 (sealed, its cache) + decoded-cells stream 1 (its tail) ≤ 5; a zstd page, its `io_hist` and workspace released, is read from its decompressed stream: stream 1 + dictionary 1 + cells 1 = 3 |
| Reader state, Parquet zip phase | cells cache 1 + read-ahead 1 + output batch 1 |
| Reader state, Parquet nested phase | phase minimum 10, whatever the data size: sort, window 1 + cells cache 1 + sorter 4 (6 past 39 list levels) + nested stream tail 1 + output batch 1 ≤ 10, and past 681 list levels a pass holds window 1 + sorter 6 + spill cache 1 + order stream cache or tail 1 + output batch 1 = 10; assembly, window 1 + cells cache 1 + nested cache 1 + output batch 1, and the sorter's 6 while a string-keyed MAP whose entries pass the window sorts, = 10 |
| Reader state, Arrow IPC | window 1 + codec up to 4 + output batch 1 ≤ 6 |
| `io_hist` | 256 bytes + the stream's tail and cache slabs; no pinned frame |
| Codec workspace | The table above, through `mem_tp_alloc` or chunks of the statement's grant |
| Bulk pass | at most 8 slabs, by the pass plan of Bulk loader |
| Writer, `FileWrite` | state 1 + buffer 1 + gzip output 1 + a host sink's spool tail 1, + for GraphML its graph state 1, for JSON its walk state 1 and, past two large nested levels, 80 bytes per level in a paged stack = 5; a CSV pair: state 1 + buffer 1 + gzip output 1 + graph state 1 + its header names' tail, then their read slab, 1 = 5; while the spool goes to the host: state 1 + spool cache 1 + handoff piece 1 |
| Writer, `ParquetWrite` | state 1 + buffer 1 + Parquet state 1 + page codec output 1 + values, compressed page and footer streams 3 + a host sink's spool tail 1 = 8; Arrow: state 1 + buffer 1 + Arrow state 1 + body, validity, values and offsets streams 4 + a host sink's spool tail 1 = 8 |
| `ParquetTranspose` | its output batch and its columns' notes, a `pc_array` of 8 bytes a column, paged when parked = 2 |
| `LOAD CSV` | state 1 + the reader's window 1 + its batch 1 + the path and header text 1 + a free slab = 5; parked: state 1, + its batch when it holds a large value. The names and types of the window go to pages, and the file is read again from the next record |
| `COPY ... FROM` with a host reject sink | the job's slabs + the spool tail 1 while the load runs; then the spool cache 1 + the operator's batch slab as the handoff piece |

Each operator declares its `min_slabs`, at most `EXEC_OP_MIN_MAX` (9): `CopyFrom` 1, `LOAD CSV` 5, `FileWrite` 5, `ParquetWrite` 8 and `ParquetTranspose` 2. The loader grows its statement's grant for its readers and passes.

## Invariants

1. Every input row is loaded, rejected into the reject stream with a reason, or dropped as a duplicate by the chosen policy and counted. Otherwise the load fails. The returned counts add up to the number of rows read.
2. Results do not depend on thread count. Row order, duplicate resolution and `rel_id` assignment follow input order.
3. A bulk load is either entirely visible or not visible at all, even after a crash. It never changes what a transaction that began before its commit reads.
4. An export followed by an import of the same format reproduces every value exactly, or the export failed.
5. No reader opens any path or URL that was found inside a file.
6. No codec, in either direction, needs a contiguous buffer larger than one slab.

## Memory and spill

A load runs on its statement's grant. Each pass seals its outputs and frees every slab before the next pass opens; P1 always stages parsed rows into temp, and the sorts run from those streams, so a long-key sorter, a zstd codec and the side streams never meet in one pass. At 32 MiB the bulk loader runs one parser and one sorter at a time; more workers are used only when each one's buffers fit. Temp peak for the declared 10-billion workload is in 25-benchmarks.md.

## Failure modes

| Failure | Result |
|---|---|
| Malformed input | Error with position; nothing published |
| Type mismatch after sampling | Error naming row and column |
| Unsupported Parquet feature or codec, encrypted file, RDF 1.2 syntax | Named error before any row is loaded |
| Temp or disk full, cancel, crash | Nothing published; temp runs are gone; the load starts again |
| Wrong page CRC, bad footer length, codec error | `CN_ERR_IMPORT_CORRUPT` with the file offset |
| Conflict at the load's commit | `CN_ERR_CONFLICT`; nothing published |

## Tests

- `u_ld_nodes_csv`: a CSV node source loaded on the fast path into an empty graph: nodes, labels, properties and statistics read back; 100,000 rows.
- `u_ld_rels_csv`: the example's relationships read back in both directions with their type tree, property and statistics; a relationship to a missing target fails the load and leaves no graph.
- `u_ld_rels_scale`: 100,000 nodes and 500,000 relationships on a 24-slab account; the forward, reverse and type trees hold every row.
- `u_ld_rank_unstage`: with three free slabs, all taken by a staged property stream, a rank map of three slabs takes them from the stream, and the stream reads back in order; the grant ends as it began.
- `u_ld_reader_ahead`: a reader of a sealed twelve-extent stream reads ahead in `TMP_DEPTH` slabs the grant grew by, reads the stream back whole, and gives them back at its close.
- `u_ld_huge_values`: a 5 MiB string property on a node and on a relationship, read back in full.
- `u_ld_long_key`: a 2,000-byte node key loads, reads back and collides on append. Keys differing after 100,000 bytes order the nodes and resolve both ends. Input positions span 32-bit sources and 64-bit rows.
- `u_ld_wide_rels`: one relationship source with 3,200 properties, read back by name and value.
- `u_ld_wide_props`: a node source of 6,000 columns and 2,000 rows, nearly all cells empty, loads; the node count and the counts of two far properties read back.
- `u_ld_multi_sources`: two Person sources, a third sharing their key label, a Company source and two relationship sources, one listed first: counts, both types in both directions and a property of each read back; the source list reversed gives the same node ids.
- `u_ld_composite_key`: a node key of an integer and a string column with relationships naming both; a duplicate pair is the duplicate error and rows equal on one column are different nodes.
- `u_ld_unkeyed_nodes`: nodes of a source without a key take ids after the keyed ones, in input order.
- `u_ld_empty_sources`: sources with zero rows load nothing and publish nothing; an empty node source beside one with rows loads; a load of relationships only fails with the missing-end error and leaves no graph.
- `u_ld_label_column`: label columns give zero, one and two labels per row. The counts per label and `KS_LABEL` are read back, and the reversed rows give the same label ids.
- `u_ld_type_column`: three types from a type column, read back in both directions with the type tree and statistics; an empty type cell fails the load and leaves no graph; the rows reversed give the same type ids.
- `u_ld_append_nodes`: 1,000 Person rows are loaded on the fast path, then 500 more, with a KNOWS relationship among them, into the same graph. The test checks the totals, the relationship in both directions with its property, the statistics, and that the second load takes the append path.
- `u_ld_append_duplicate`: a second load, into a graph that already holds nodes, has a duplicate key in its own source. It fails with the duplicate error and the graph keeps the first load.
- `u_ld_append_existing_ends`: 10 new Person rows, 2,000 KNOWS rows between persons the graph already holds and 20 KNOWS rows between a new person and an existing one, both ways: the totals, the relationships read back in both directions with their real end ids, and the statistics.
- `u_ld_append_existing_duplicate`: a second load with a Person key the graph already holds fails with the duplicate error, which says the key already exists in the graph, and the graph keeps the first load.
- `u_ld_append_probe`: over 1,000 persons, an append of 10 new persons, 20 KNOWS rows between a new and an existing person both ways and 5 between existing persons: with a uniqueness constraint on `Person(id)`, with a declared index on it and with neither, the load reads the key of exactly the 20 existing persons its ends name, each once, and the three graphs are equal row for row in `KS_NODE`, `KS_LABEL`, `KS_NPROP`, `KS_OUT` and `KS_IN`; a load repeating an existing key fails with the duplicate error each time.
- `u_ld_append_tail`: over 100,000 persons in key order and no index, 10 persons with higher keys walk less than a quarter of the key's values and read no key; one more with a relationship to the person in the middle walks less than three quarters of them and reads one key; a key the graph holds fails with the duplicate error. Over 1,000 persons whose text keys share their first 14 bytes, a load that names one of them reads one key.
- `u_ld_append_no_key`: a second load whose only source is a KNOWS source from Person, with no Person node in the load and no key constraint on Person in the graph, fails with the error that its end's label has no declared key, and the graph keeps the first load.
- `z_io_reader_nt`: the N-Triples and N-Quads reader over any bytes in the format and error mode the first byte picks: it ends with rows or a row error, its strings are UTF-8 of at most 1,000 bytes, every row is emitted or rejected once, and every slab and temp page goes back.
- `u_io_arrow_ipc_types` compares every row and cell of a pyarrow stream and file, including dictionaries, nested values, run ends and dense unions.
- `u_io_arrow_ipc_compressed` checks the same cells with LZ4 and zstd compression.
- `u_io_arrow_ipc_long` reads a million rows across twenty batches and checks a five-million-byte string.
- `u_io_arrow_ipc_deep` reads a list nested 5,000 levels deep.
- `u_io_arrow_ipc_errors` checks invalid lengths, offsets, magic, footer, end marker, UTF-8 and unsupported encodings. It reads a 9,000-byte fixed binary value, a list view and a timestamp at +01:30. It rejects a negative large-list offset and malformed or out-of-range time zone offsets.
- `u_io_arrow_ipc_edges` reads two columns that share a dictionary, whose keys differ between batches, and a timestamp, a duration and an interval of the smallest int64. It cancels a list of 2^40 nulls while it is converted, and refuses unions nested 60 deep that name each child twice and a schema of 65,535 columns.
- `u_io_malformed_text`: truncated records and invalid UTF-8 in every text format, invalid UTF-8 in inline and staged CSV headers with the row and column, and unfinished nested documents and collections.
- `z_io_thrift`: the Thrift compact reader skips any input as one struct and fails only with `CN_ERR_IMPORT_CORRUPT` at an offset inside it.
- `u_io_csv_records`: CSV and TSV record ends at LF, CRLF and a lone CR, a CR at the end of the bytes given, doubled and backslash escapes, quoted line ends, `""` against an empty field, comment lines; a quote inside an unquoted field, text after a closing quote and an unclosed quote each fail with the offset; options giving one character two roles or above ASCII are refused.
- `z_io_csv`: CSV records under the dialect the first byte picks: a record found in the whole input is never found shorter in a cut of it, and unescaping never yields more bytes than it read.
- `u_io_csv_reader`: a 9,000-row CSV with a BOM, quoted commas, doubled quotes, quoted line ends, CRLF and nulls reads to the generator's totals, with the header's names and sampled types, plain and through gzip with only the window and inflate held; every row carries its input sequence.
- `u_io_csv_reader_errors`: `""` against an empty field, `null_text`, booleans in any case, edge lists with comments, integers and floats sampled together as floats, codes with leading zeros and integers past int64 kept as text, all-text, and decimals under a German numeric locale. A short row and a value that does not fit its sampled type stop the read with row, column and offset. Skipped rows go to the reject sink up to the limit, whole when longer than the window; a quote inside an unquoted field and text after a closing quote reject their record. An unclosed quote stops the read. A value above 1,000 bytes with doubled quotes is a temp large value, and one with bad UTF-8 fails. A record longer than the window goes through temp, in the sample and after it, and a long value in an integer column fails. Declared types read a stream source, which without them is refused, at source ordinal 2^32 − 1. UTF-16 both ways with a BOM and a surrogate pair, ISO-8859-1 and Windows-1252 are read, and so is a BOM before a quoted name; an unpaired surrogate and a cut unit fail. A field of 2 GiB is `CN_ERR_IMPORT_LIMIT`, and an unknown format is refused.
- `u_io_nt_terms`: N-Triples and N-Quads with every term form, ECHAR and UCHAR escapes, a language tag, a datatype, comment and blank lines, CRLF and no space between terms read to the expected rows, over a seekable and a stream source. Each row has its line as sequence. A graph label in N-Triples and declared column types are refused.
- `u_io_nt_reject`: the invalid lines are a relative IRI, an unclosed literal, a literal predicate, a missing `.`, a bad language tag, a bad escape, text after the `.`, a bad blank node label, a space in an IRI (written or escaped), bad UTF-8, a surrogate escape and a literal subject. Each goes to the reject sink in line order with its reason, up to the limit. Without `skip` the first one stops the read with line, term, offset and sample.
- `u_io_nt_long`: a 2,009-byte IRI and a 5,000-character escaped literal become temp large values; a 120,000-byte literal in a line longer than the window reads whole between short lines; a long rejected line reaches the sink whole; 4,000 lines read across several batches.
- `u_io_ttl_terms`: Turtle with prefixes, `@base` and `BASE`, relative IRIs against `base_iri`, `a`, numbers, booleans, the four string forms, nested `[ ]`, lists and an empty list read to the expected rows, over a seekable and a stream source.
- `u_io_ttl_reject`: an undeclared prefix, a literal predicate, a missing `.`, a literal subject, a space in an IRI and a graph in Turtle go to the reject sink with their lines, the statement after a bad one still reads, stop mode fails with the first reason, and a triple term is `CN_ERR_UNSUPPORTED_RDF12`.
- `u_io_ttl_long`: statements of 3,000 and 20,000 objects over seekable and stream sources give every triple once and in order. A 1,011-byte subject, a 1,110-byte predicate and a 5,000-byte literal are temp large values.
- `u_io_trig_graphs`: TriG graphs named by an IRI, by `GRAPH` or by a blank node, the default graph and an empty graph give each triple its graph. A source that ends inside a graph fails.
- `u_io_ttl_w3c`: every case of the W3C RDF 1.1 Turtle, TriG, N-Triples and N-Quads suites is run. Positive cases read, negative cases fail, and evaluation cases read the graph of their N-Triples or N-Quads file, with blank nodes matched by isomorphism.
- `u_io_nt_rdf12_refused`: a triple term and a base direction are refused by name with `CN_ERR_UNSUPPORTED_RDF12`, even under `on_error = 'skip'`.
- `u_io_csv_declared_temporal`: declared DATE, LOCAL DATETIME and DURATION columns read back with their own tags and values. Empty fields stay null, and a bad date stops the read with "not a date".
- `u_io_json_check`: every value form and whitespace is read to its end and kind. Each malformed text fails with its reason and the offending byte: a bad literal, number, escape or surrogate, a control character, bad UTF-8, an unclosed string or container, a missing colon or comma, a repeated key, and a float beyond the double range. Nesting 10,000 deep is checked.
- `u_io_json_values`: null, booleans, the int64 bounds, integers past them as decimals, floats, strings and escapes give their values. A 4,000-digit integer, a 1,100-byte string and a list of 300 strings become temp large values. Lists and maps read back through `val_items`, with map keys in byte order. Nesting 10,000 deep builds. A float beyond the double range anywhere in a value makes it fail.
- `u_io_json_members`: each member of an object gives its key, value start and value end. An empty object gives no member.
- `u_io_json_strings`: every escape, a surrogate pair and raw UTF-8 decode to the same bytes in pieces of 1, 3 and 4,096 bytes, none above the cap.
- `u_io_jsonl_rows`: JSON Lines with CRLF, blank lines and spaces around objects read to the sampled columns in first-seen order. Each value has its JSON type, a missing key is null, and the sequence of a row is its line. A key first seen past the 1,024-object sample fails and names its line. An empty file reads no row. A stream source without a schema is `CN_ERR_ARGUMENT`.
- `u_io_jsonl_declared`: declared columns read a stream source. A value not of its declared type, a key that is not a column, a line that is not an object, text after the object, a repeated key, a bad key and a float out of range each go to the reject sink with their reason, in line order, up to the limit. Without `skip` the first one stops the read and names its line, column and byte.
- `u_io_jsonl_long`: a line longer than the window is sampled and read through temp. Its 70,000-byte string and its 300-item list are temp large values, and the next line still reads.
- `u_io_jsonl_wide`: 600 columns (more than a batch has columns of its own), with the second line's keys in reverse order, are read back, cell by cell, through the overflow iterator.
- `u_io_json_documents`: a JSON array over several lines with a BOM and CRLF, read from a stream, gives the rows of the same JSON Lines, and a top-level object gives one row. An empty array and an empty file give none. A missing element, a trailing comma, text after the document, a document that is neither array nor object and a cut document fail with their byte. An element that is not an object and a line end inside a string fail as their row.
- `u_api_copy_jsonl`: `COPY` of JSON Lines nodes and relationships loads lists, maps, floats and strings as properties. A relationship whose `since` does not fit its declared INTEGER is rejected. A CSV dialect key or a `columns` key on a JSON item is refused. A JSON array written over several lines loads one node per element.
- `u_io_xml_events`: declarations, comments, PIs, a DOCTYPE, nested and empty elements, default and prefixed namespaces, references, CDATA and mixed content give the expected list of events, whether fed 1 byte at a time or in larger pieces.
- `u_io_xml_encodings`: UTF-8 with a BOM, UTF-16 both ways with and without a BOM, and ISO-8859-1 give the same events. Line ends are normalized. Another encoding, bad UTF-8 and a lone surrogate are refused.
- `u_io_xml_entities`: internal and parameter entities, markup in replacement text and attribute defaults are read. External, undeclared and recursive entities are refused, and so is anything past each limit. Billion laughs is refused within a few slabs.
- `u_io_xml_errors`: each document that is not well formed fails with its reason and offset.
- `u_io_xml_long`, `u_io_xml_long_many`: a 3 MB attribute, a 5 MB text in pieces of at most 32 KiB, nesting 100,000 deep, 1,000,000 siblings and 100,000 attributes are read within 8 slabs and bounded temp.
- `u_io_graphml_rows`, `u_io_graphml_late_key`: nodes and edges with keys of every type, defaults, nested graphs and ports are read as rows. A key whose only data is on the last of 2,000 nodes is a column. A cancelled conversion stops.
- `u_io_graphml_networkx`: graphs written by networkx are read to the values it wrote.
- `u_io_graphml_errors`, `u_io_graphml_long`: invalid documents and hyperedges fail with their reason, a double written `5` stays a float, and keys of ports and of the document are taken. A 3 MB value and 600,000 elements are read within 10 slabs.
- `u_io_rdfxml_w3c`: every case of the W3C RDF 1.1 XML suite passes. Evaluation cases equal their N-Triples file, with blank nodes matched by isomorphism.
- `u_io_rdfxml_type_attribute`: `rdf:type` as an attribute of a node or a property element gives an IRI.
- `u_io_rdfxml_errors`, `u_io_rdfxml_long`: invalid documents fail with their reason and offset. A 5 MB literal, a 2 MB relative IRI, deep nesting and 1,000,000 triples are read within 10 slabs.
- `u_io_jsonld_expand`, `u_io_jsonld_rdf`, `u_io_jsonld_contexts`, `u_io_jsonld_errors`, `u_io_jsonld_long`: each hand-written JSON-LD 1.1 case gives its N-Quads, with blank nodes matched by isomorphism. A context given by address is refused with that address. The context of a type of 5,000 nodes is processed once. A cancelled conversion stops. Each error of the specification fails with its reason. Deep nesting, a 3 MB string and 200,000 nodes are each read within 10 slabs.
- `u_api_copy_types`: `COPY` with `types: {born: 'DATE'}` loads dates that a `date()` comparison counts. An unknown type name and an unknown column are each `CN_ERR_SEMANTIC` naming them, and load nothing.
- `u_api_copy_name_columns`: `label_column` gives each node its labels from a column, and `type_column` gives each relationship its type from a column, on relationships without any property. The following are semantic errors that load nothing: a name that is not a column, a label or type column that is also a key, end, skipped or renamed property, and `type_column` with an item name other than `_`.
- `z_io_reader_csv`: the CSV reader runs over any bytes with the options picked by the first byte. It ends with rows or a row error, its strings are UTF-8 of at most 1,000 bytes, every row is emitted or rejected once, and every slab and temp page goes back.
- `z_io_reader_parquet`: the Parquet reader runs over any bytes, from seeds of each codec, page version and encoding, a nested file, a VARIANT column and shredded VARIANTs. It ends with rows or a named error, its strings are UTF-8 of at most 1,000 bytes, it holds at most 6 slabs including the batch, and every slab and temp page goes back.
- `u_io_thrift`: what the Thrift writer emits reads back value for value. Non-shortest varints, sets, maps and bool lists from other writers are read. Nesting 64 deep reads and 65 fails. A count or length past the end, a varint too long or out of range, an unknown type, a stop with a delta, a cut struct and a source shorter than its range each fail alone, with the offset.
- `z_io_snappy`, `z_io_lz4_raw`, `z_io_lz4_hadoop`, `z_io_lz4_frame`, `z_io_gzip`, `z_io_zstd`: one libFuzzer target per decoder, read in small pieces. The decoder always progresses, stays within its slabs and gives back every slab and temp page. What the Snappy and gzip writers produce from the input decodes back to it.
- `u_io_checksums`: CRC-32, XXH32 and XXH64 give their published check values, both in one call and when split at any byte.
- `u_io_codec_roundtrip`: each decoder reads what an independent encoder wrote (pyarrow, zstandard, Python gzip), in input and output pieces of 1 byte to 64 KiB, within its slabs. Snappy also reads back what it wrote.
- `u_io_codec_refuse`: Brotli and LZO, and writing zstd or LZ4, are refused before any byte with `CN_ERR_UNSUPPORTED` naming the codec.
- `u_io_zstd_phases`: a text source over zstd and a Parquet file with zstd pages are read at the minimum. The account never exceeds 6 slabs, in the decompression phase and in the parse or decode phase. The same files are bulk loaded at 8 slabs: P0 peaks at 8 at most and P1 at 7, or at 5 for the Parquet file.
- `u_io_parquet_refuse`: each refused feature and codec gives its named error. Bad magic, truncation, an oversized footer, a footer that repeats its schema and a TIME value that would wrap when scaled to nanoseconds are corrupt.
- `u_io_parquet_read`: every accepted flat type, nulls and values above 1,000 bytes, through each codec, data page v1 and v2, dictionary pages and every value encoding, with page checksums, equal to pyarrow's values; a zstd file stays within 6 slabs with the batch; GEOMETRY and a logical type newer than the reader read as their WKB bytes, INT96 timestamps before 1677 keep their nanoseconds, and TIMESTAMP(MILLIS) at both ends of int64 reads exactly.
- `u_io_codec_pieces`: the allocator hook of each codec never sees a request above one slab. Gzip written with the stated parameters is read by an independent inflater.
- `u_ld_constraints_equal_rowwise`: into an empty graph that declares a uniqueness constraint and an index, a bulk load and a row-wise load give the same result row, the index finds a loaded value and the constraint refuses a later duplicate; a load that breaks the constraint fails with `CN_ERR_CONSTRAINT` on both and leaves the graph empty.
- `u_ld_parallel_past_2_32`: synthetic sorted runs with 2^32 + 5 parallel relationships between one pair (generated, never written as text) take the fast path with the `rel_id`s of ranks 0 to 2^32 + 4, which are 1 to 2^32 + 5 as a new instance's sequence starts at 1; then a row-wise insert between the same pair gets `rel_id` 2^32 + 6, and an append-path load gets the following ones. The entry is `ld_test_synthetic` (ld.h), for tests only: a fast-path load takes its relationships from it in place of relationship sources, as the sorted relationship order, which `KS_OUT` numbers, and as the reverse and type runs, which `KS_IN` and `KS_RTYPE` are built from; each record is generated when it is read and the reverse and type records the numbering writes are checked against the generated ones, so no temp holds them (staged, the three runs would take more than 450 GB). The full count runs when `CN_TEST_PAST_2_32` is set, in about 40 minutes in a release build (a database of about 2 GB, deleted after); otherwise the same steps run over 2^22 + 5 relationships, as the full count passes ctest's 300 s.
- `u_ld_key_types_across_sources` and `u_ld_key_properties` check duplicate detection, invalid casts and the types of stored keys.
- `u_ld_multi_source`: one load takes three node files (CSV, Parquet, JSON Lines, two labels) and two relationship files whose ends name nodes of the other files and of existing data, in one job and one commit. A missing end in the last relationship file fails the whole load with nothing visible. With the reject option the counts add up across sources. Thread count does not change `rel_id`s or node ids. A row-wise insert after the load gets a `rel_id` above every loaded `rel_id`. This is repeated with a clean close and reopen, and with a crash and reopen, between the load and the insert: the insert's `rel_id` is above every loaded `rel_id` and no adjacency record is overwritten.
- `u_ld_duplicates_order`: the first and last policies are independent of `N`.
- `u_ld_duplicates_policy`: the input is 1,000 Person rows with 100 keys three times each, 50 keys repeated in a second source, and a KNOWS source. Under first, the first row of each key is kept, and under last, the last one. The node count is the number of distinct keys, `duplicates_dropped` is the number of rows minus those, the rows read add up, and relationships attach to the kept nodes. Under error the load fails. On append, first drops every load row of a key the graph holds, and last gives the graph's node the last load row of the key.
- `u_api_copy_rowwise`: `bulk: false` from a host source writes three nodes into the empty graph as ordinary versions. A second row-wise `COPY` adds a node and two relationships whose ends resolve against nodes already in the graph.
- `u_api_copy_meets_writer`: a `COPY` into an empty graph where another transaction has created a node is `CN_ERR_CONFLICT`; after that transaction commits, the same `COPY` loads, and the node is still there.
- `u_api_copy_batch_rows`: 3,000 nodes in batches of 700, cut inside the reader's batches, load every row once; four nodes and five relationships in batches of 3 resolve ends against the nodes of earlier batches; a duplicate key in the fourth batch of 2 fails with the first three batches (6 rows) committed and named in the message; a row the reader rejected is not counted as committed; `bulk: true`, `batch_rows: 0` and an explicit transaction are refused.
- `u_api_copy_from`: `COPY` through the C API under a granted directory: one statement with a node item and a relationship item gives the result row and the graph; a second `COPY` into the loaded graph, a file outside the grant, a missing file and a label column the file lacks each fail and load nothing.
- `u_api_copy_large_list`: a node with a list of 200 strings and a map of 100 keys, and a relationship with a list of 200 integers, all too large for an inline value, load through the bulk path from JSON Lines host sources served 997 bytes per read. They read back whole: the sizes, the last items and a map key are checked.
- `u_api_copy_long_names`: a label of 1,300 bytes and a source path of 1,800 bytes (`./` repeated) load a CSV with `on_error: 'skip'`: 4 rows read, 3 loaded, 1 rejected, and the 3 nodes match the long label.
- `u_api_copy_long_values`: a 100,000-byte label that is the key label and both end labels, a 100,000-byte type and a 100,000-byte property name load with the same counts as short names and read back with their full length. `LOAD ... INTO GRAPH` with a 100,010-byte graph IRI loads the triple into that graph. A 100,000-byte key that names no column is `CN_ERR_SEMANTIC`. A 100,000-byte null marker round-trips through CSV, keeps a quoted match and a last-byte mismatch distinct from null, and leaves numeric inference intact. Turtle, TriG, RDF/XML and JSON-LD resolve a relative subject against a base longer than 100,000 bytes.
- `u_api_copy_documents`: GraphML nodes and edges load with a default property value, an `encoding` key on a GraphML item is refused, RDF/XML and JSON-LD documents load as quads, and a JSON-LD document whose context is an address is refused with that address in the message.
- `u_api_copy_arrow_roundtrip` reloads nodes from an Arrow IPC stream and edges from an Arrow IPC file, checks properties and nulls, and joins the same rows from independent pyarrow stream and file fixtures.
- `u_api_copy_reject_sink`: the rejects a load sends to a parameter bound with `cn_bind_sink` are the bytes of the same load's reject file, followed by one `finish(1)`, and the load commits. A load with no reject only gives `finish(1)`. A parameter bound to a string names a reject file. Past `reject_limit` the sink gets no write and one `finish(0)`. A sink whose first write fails makes the statement fail with its status and gets `finish(0)`. In both cases nothing is loaded.
- `u_api_copy_header_names`, `u_ld_header_repeats` and `u_ld_rel_columns_repeat` cover duplicate names, empty names and property collisions. `u_ld_header_names` and `u_ld_header_unset` check quoted names, Windows-1252 aliases and generated column names.
- `u_ld_load_csv_stalled`: at the smallest limit, two connections each read one batch of a `LOAD CSV` of 200,000 rows and stop; a third statement finishes; each load then gives its other rows in order. With and without `WITH HEADERS`.
- `u_ld_quoted_lines_every_n` checks 20,000 rows at 1, 4 and 16 threads. `u_ld_copy_rollback_beside_writer` checks another writer's commit across rollback and duplicate failure.
- `u_api_copy_reexecute`, `u_api_copy_jsonl_empty_list` and `u_api_copy_failed_releases_temp` check repeated execution, an empty list cell and resource release on failure.
- `u_api_copy_label_pair`: nodes with 0, 1 and 3 labels and a relationship with a property, written by `COPY GRAPH ... TO` as a CSV pair and loaded into a new graph with `label_column: ':LABEL'` and `type_column: ':TYPE'`, come back with their labels, properties and relationship; a label holding `;` is `CN_ERR_EXPORT_LOSSY` with no file left, and a cell `'D;;E;'` gives the labels `D` and `E`; a cell of 70 labels of 1,000 bytes and a type of 1,500 bytes load.
- `u_api_copy_rdf`: N-Triples and then N-Quads from host sources read seven bytes at a time: the result rows count the repeated quad as a duplicate; after a reopen SPARQL finds every quad, `"42"^^xsd:integer` as the integer 42, the non-canonical decimal by its exact literal, the language tag lower-cased and the blank node joined to its quads; the second source's `_:b1` is another blank node than the first's; three IRIs of 461 bytes that share their first 460 load as three terms, each found by its exact IRI; another item name, a `columns` key and a missing graph are refused and load nothing.
- `u_api_copy_rdf_many`: 4,096 N-Quads of distinct terms load and read back; their term values fill more than one temp extent and the dictionary reads them twice from the first.
- `u_api_copy_turtle`: `COPY` of Turtle with prefixes, lists, a nested blank node and relative IRIs against `base_iri`, then TriG with named graphs, read back through SPARQL; a relative IRI without a base and a `base_iri` that is not absolute fail; `LOAD` of a `.ttl` file resolves `<#me>` against the file's IRI.
- `u_api_sparql_dataset_size`: 300 named graphs of one triple each, at 100 MiB and 512 MiB: 255, 256 and 257 graphs under `FROM NAMED`, the first named again, give one row per graph for `GRAPH ?g`, for a path under it and for one constant graph, and under `FROM` one row per graph of the merged default graph.
- `u_api_copy_rdf_long`: an IRI of 3,010 bytes, literals of 5,000, 2,000 (language-tagged) and 3,000 (typed) bytes, a datatype IRI of 1,510 bytes and a blank node label of 2,000 bytes load from N-Triples and read back whole after a reopen; the repeated quad of long terms is a duplicate, the same terms from Turtle add none, and blank node labels of 70,000 bytes that differ only in their last byte stay two nodes.
- `u_api_sparql_load`: SPARQL `LOAD` of a granted N-Triples file into the default graph and `INTO GRAPH`, each load's blank nodes its own; a document with a bad line fails with `CN_ERR_IMPORT_CORRUPT` and loads nothing, under `SILENT` it and a missing file load nothing and succeed, a missing file without `SILENT` is `CN_ERR_IO`, an unknown extension is `CN_ERR_UNSUPPORTED` and an `http:` IRI `CN_ERR_SEMANTIC`, and under `SILENT` both succeed and load nothing. The same relative subject from sibling `.rdf` and `.jsonld` files joins across the default and named graphs.
- `u_api_copy_duplicates_last_existing`: a graph with persons and relationships, one person with a second label; a `COPY` under `duplicates: 'last'` with keys repeated inside the load and against the graph, and relationships to those keys: the result row counts one loaded node per key and the other rows as dropped, a replaced node has the last row's properties alone and its old labels plus the row's, an untouched node keeps everything, the old relationships are still there beside the new ones; with `batch_rows: 2` the same graph results, every row loaded and none dropped, as each batch's keys are ones the graph holds.
- `u_api_copy_duplicates`: `COPY` runs with `OPTIONS {duplicates: 'first'}` and `'last'` on a CSV with a repeated key. The result row counts the dropped rows, and `MATCH` reads back the kept property.
- `u_io_write_roundtrip`: CSV with a header and gzip, TSV, Arrow IPC stream and file including UUIDs, Parquet with no, Snappy and gzip codecs, N-Quads and N-Triples are written and read back with their values; decimals of three scales in one column come back at the largest, in Parquet and Arrow; a datetime before 1677 is written in microseconds and a column with a finer part in nanoseconds; the footer carries the ConvertedType of each column class, with a decimal's scale and precision; a tab in a TSV string, a list column or mixed types in a Parquet column, and a `<` in an IRI for N-Triples are refused with `CN_ERR_EXPORT_LOSSY`, and no file is committed.
- `u_io_write_parquet_groups`: 1,000,050 rows of an integer column and a string column, with every third string null, are written with Snappy in two row groups and read back with the same values and the same count.
- `u_api_export_formats` (`tests/unit/api_engine/export.c`): 500 rows of integers, strings with commas and quotes, floats, booleans, dates and nulls go to a file and to a bound sink as CSV, TSV with a null text, gzipped CSV with another delimiter, Parquet with Snappy and with gzip, JSON Lines, and gzipped JSON; the file and the sink get the same bytes, the sink one `finish(1)`, and `COPY ... FROM` the file and the sink's bytes as a bound source gives the same rows.
- `u_api_export_text`: the exact CSV text of three rows with nulls; a tab in a TSV string is `CN_ERR_EXPORT_LOSSY` and the sink gets `finish(0)`; an empty result writes the header only. CSV round trips include non-finite floats and null marker collisions. `u_api_export_numeric_text` checks quoted numbers, booleans and leading zeros. `u_api_export_delimiter_in_value`: a float, a negative integer, a local time and a date exported with `.`, `-` or `:` as the delimiter, or `5` as the quote, read back with the same dialect as one row of four exact values; a label holding a tab in a tab-delimited CSV pair is `CN_ERR_EXPORT_LOSSY` with no file left.
- `u_api_export_failures`: an existing target is `CN_ERR_FILE_ACCESS_DENIED`; a node column, and a string after integers in a Parquet column, are `CN_ERR_EXPORT_LOSSY` with no file left; to a sink each gives no write and one `finish(0)`; a sink whose first write fails fails the statement with its status and gets `finish(0)`; a key of `COPY ... FROM` and a target that is no string are `CN_ERR_SEMANTIC`; `'parquet'` from a parameter is `CN_ERR_ARGUMENT` naming the string literal and writes nothing; no staged file stays in the directory.
- `u_api_export_named_files`: with no `format`, a `.parquet` or `.JSONL.gz` target and a `.parquet` source are `CN_ERR_ARGUMENT` naming the format, and `format: 'csv'` writes and reads them; a corrupt CSV source's error has phase runtime and no position; a folder denying new files gives `CN_ERR_FILE_ACCESS_DENIED` without the staging name; the executed plan of `COPY (MATCH ...) TO` holds no `Argument`.
- `u_api_export_parquet_groups`: 1,000,001 rows to Parquet with Snappy are two row groups, and `COPY ... FROM` the file gives the same count, sum, nulls and a string's size.
- `u_api_export_json`: rows with nested lists and maps, a quote in a string, a null and a date give the exact JSON Lines to a file and JSON to a sink, an empty result `[]`; a list above an inline value with a large list inside, and four large levels with items after the inner ones, give their exact text; NaN, a date in a list and a node are `CN_ERR_EXPORT_LOSSY` with no file left.
- `u_api_export_arrow`: the exact Arrow stream of an integer and a string column with a null (read back by pyarrow when written); the file holds that stream between `ARROW1` and its footer, the same bytes to a host sink; every type above to a stream and a file (read back by pyarrow when written); an empty result ends with the end-of-stream marker; a duration, two types in a column, a column null in the first of two batches and gzip are refused with no file left.
- `u_api_export_graph`: `COPY GRAPH` of two nodes and a relationship gives the exact CSV pair and GraphML; the pair also to two host sinks, each finished after both got their bytes, and to a host sink and a path, and the GraphML to a host sink; a triple with a language tag gives the exact Turtle, RDF/XML and JSON-LD, and after a quad in a named graph, the exact N-Quads (read back by `COPY ... FROM`), TriG and JSON-LD while Turtle and RDF/XML are `CN_ERR_EXPORT_LOSSY`; a CSV pair without `relationships` or with one sink for both is `CN_ERR_ARGUMENT`, a format parameter or `'parquet'` `CN_ERR_SEMANTIC`, an unknown graph `CN_ERR_ENTITY_NOT_FOUND`, GraphML from `COPY (query) TO` `CN_ERR_UNSUPPORTED`; a property with an integer and a string, and a list property in GraphML, are `CN_ERR_EXPORT_LOSSY` naming it with no file left; `COPY GRAPH FROM` loads label `GRAPH`.
- `u_io_hist_bounds`: distance 0, past the output, past the window, overlapping copies of every length up to 3 × distance, a copy split across the tail and an evicted extent; a forward reader is never opened on the history stream.
- `u_io_codec_sizes`: each declared size one too high and one too low, each checksum one bit off: `CN_ERR_IMPORT_CORRUPT` with the offset; a multi-member gzip, a multi-frame zstd with skippable frames, trailing garbage, invalid gzip and zstd magic and an overlong Snappy length.
- `u_io_parquet_variant`: unshredded VARIANT files of every primitive, objects and arrays of 300 items, nesting 2,000 deep, an unsorted dictionary and values above 1,000 bytes, with the two binaries in both orders, equal to the values the Variant spec gives (the files read back by pyarrow as their binaries); the same file declared as BYTES gives each `[metadata, value]`; each broken value gives its named error.
- `u_io_parquet_nested`: lists, lists of lists, string-keyed maps, a map in a map with keys out of order at both levels, an int-keyed map as pairs, structs with null fields, lists of structs, nulls and empty lists at each level and a list above 1,000 bytes, in data page v1 with dictionaries and v2 with zstd; the legacy 2-level lists, a bare repeated field and MAP_KEY_VALUE; a list 50 deep (long sort keys); shredded VARIANTs (an object with a typed field, a typed list of strings and other fields in its value, a VARIANT that is not an object, a missing field, a null element), a list of unshredded VARIANTs and a VARIANT shredded as an integer, and an object shredded with each primitive type; each of the two shredded files declared as BYTES gives the binaries that, unshredded in a plain file, read as the shredded file does; lists 700 deep, whose keys pass 8 KiB, with two leaves under the deepest and a list empty halfway down; a map past the window and long keys that tie on their first 16,384 bytes; each equal to pyarrow's values; a repeated field name, a repeated map key, leaves that disagree, a repetition level without its list, a value object repeating a shredded field (also with the fields unsorted in the schema) and, read raw, a metadata without a shredded field's name give their named errors.
- `u_io_parquet_pages`: files written by the test: pages of nulls without a value byte read in each encoding and codec, and so does a file without rows; levels that promise a value the page lacks, and delta lengths in one block of 2^62 values, are corrupt; a VARIANT timestamp of the smallest int64 reads back; a cancelled read stops at the next page.
- `u_io_parquet_nested_wide`: a list of structs of 1,000 leaves reads the same rows within 9 slabs as with 40, and reads at most 4 times the bytes that a 1-leaf flat file of equal size reads.
- `u_io_parquet_lz4_frames`: a page valid as raw LZ4 whose first 8 bytes also parse as a Hadoop header is read as raw; the same block in a Hadoop frame is read as Hadoop.
- `u_io_parquet_flat_zip`: 2, 2,000 and 10,000 flat columns read at the minimum with no sorter opened; values equal an independent reader. A dictionary of 20,000 values looked up again in shuffled order gives the right sum with fewer than 6,000 temp submits for its 20,000 shuffled lookups.
- `u_io_csv_wide`: a 2,000-column CSV, plain, with rows longer than the input area, and with a header of 100-byte names longer than the input area, a 10,000-column CSV, and a 3-column CSV of 20,000 rows, each read back cell by cell under a 6 to 7 slab account, parked after every batch and then holding no slab.
- `u_ld_ids_deterministic`: label and type columns at `N` = 1, 4 and 16 give the same node ids and `rel_id`s.
- `u_ld_ids_deterministic_json`: JSON keys at `N` = 1, 4 and 16 give the same node ids, `rel_id`s and set ids.
- `u_ld_key_label`: `{A}` key 1 and `{A, B}` key 1 in one ID space are duplicates; an end `(A, 1)` matches one node; a string key end against an integer key casts, and one that does not cast fails the load.
- `u_ld_reject_limit`: a load with one rejected row more than `reject_limit` fails with `CN_ERR_IMPORT_LIMIT` and publishes nothing; one at the limit loads, and without a sink its rejected rows are still counted.
- `u_ld_fail_early`: after the load's snapshot, a commit points the empty target graph's name at another instance. The load fails with `CN_ERR_CONFLICT` at its first pass boundary, before any parse. The same load without such a commit publishes.
- `u_ld_keymap_equal`: two Person nodes and a Company with a composite key, and KNOWS, WORKS_AT and LIKES sources with 5,000 relationships, are loaded once with the key map and once with it refused. Every keyspace of the two graphs is equal row for row, and only the load with the map resolves its ends through it.
- `u_api_copy_missing_create`: under `missing: 'create'`, each end that matches no node row gets one node with the key label and key property, and the ends of loaded rows get none. Appending relationships alone fails until a uniqueness constraint declares the label's key. It then creates only the ends the graph lacks, and a repeated end is created once and not counted as a duplicate. Relationships alone loaded into a new graph create every end once, with no property. With `batch_rows`, an end created in one batch is an existing node for the next.
- `u_ld_keymap_missing_end`: a relationship with a missing source, and a missing target, fail the load with the same message with the key map and with it refused, and leave no graph; so do string keys whose missing ends come after 2,000 rows that spill.
- `u_ld_reject_rows`: with the reject policy, rows that cannot load are rejected and counted, and the nodes and relationships that do load match the expected counts, both with the key map on and with it refused.
- `u_ld_reject_big`: the same reject policies at 1,500 persons, with every 100th person row short of fields and relationships with missing ends, with the key map refused.
- `u_ld_empty_source`: an empty CSV or JSON Lines file loads no row, in bulk and row by row.
- `u_ld_load_csv`: `LOAD CSV` with and without headers, a separator, missing and extra cells, and its errors, with the refusal of its own database file and of another database open in the process, for writing and read-only.
- `u_ld_load_csv_smallest`: `COPY` of 200,000 nodes and 200,000 relationships from CSV files at the smallest limit of 1, 4 and 16 workers. Counts and sums read back, and `COPY (query) TO` writes the bytes of the input files.
- `u_ld_load_csv_clients`: eight connections load one file at once: each commits whole or fails with a conflict.
- `u_ld_string_header`: a CSV value of 1,000 bytes loads as one string property.
- `u_ld_rebuild`: a write that changes many rows of a loaded graph rebuilds the leaves it touches and no others, after a rollback too: sums, counts, indexes and a long value are right, also after a reopen, the log is not used, and the full check finds nothing.
- `u_ld_rebuild_empty`: twice, a load of rows is drained and one statement then deletes every node: the counts are 0, the full check finds nothing, and the next rows are drained into the emptied trees, also after a reopen.
- `u_ld_bulk_writers`: a connection writes while another rebuilds a loaded graph, in autocommit and in a transaction: no row of either is lost, or the transaction conflicts.
- `u_ld_staged_stream`: a loader stream takes values across the end of its slab and gives its memory back.
- `u_ld_vector_grant`: the loader's vectors give their slabs back when they close.
- `u_ld_sort_grant`: the loader's sorters stay within a capped account and give their slabs back.
- `z_io_reader_conv`: Arrow streams and files, GraphML nodes and edges, RDF/XML and JSON-LD over any bytes, as the first byte picks: rows or a named error, UTF-8 strings of at most 1,000 bytes, and every slab and temp page given back.
- `f_ld_crash` (`tests/unit/api_sim/crash.c`): the machine stops at every third write, sync or resize of a bulk load, for some runs again in the recovery: the graph has every row or none, every row once the load was acknowledged; the full check finds nothing and the load runs again.

## Lessons applied

12 (untrusted lengths), 17 (bulk load inside the atomic commit), 19, 20 (never drop or retype silently), 21 (release stream buffers), 38 (decoder windows within the budget or on disk).

## Open experiments

| Experiment | Decision rule | Default |
|---|---|---|
| X20 bulk load: sort-based stages; append path against a bulk merge of sorted input into existing base trees | Hash joins or compressed runs only if a full load is 20% faster or uses 20% less temp with the same checked graph. A direct merge into non-empty base trees only with a design that keeps the rows versioned until the merge horizon passes them, its model case, and a 2x gain over the append path | Sort-merge, uncompressed runs; fast path and append path |
| X21 large pages and wide files | A codec stays in the envelope only if every output and error is correct under the limit at `G_MIN` | Envelope above |
| X22 XML tokenizer | The tokenizer of `io` stays only if every supported W3C case passes and 24 CPU hours of fuzzing find nothing | The tokenizer of `io` |
| X20 bulk threshold | Bytes at which the bulk path is faster than row-wise | The bulk path at every size |
