# Reuse and licenses

## Responsibilities

- List every piece of outside code, data or test material the project uses, with its version, its license, the required notice, how it is used, and how it is checked.
- Ensure Constellation stays MIT-distributable with correct notices.
- Keep outside code inside the engine's rules: its allocations go through `mem`, it never recurses on input depth, and it is fuzzed like the engine's own code.

## Rules

1. Nothing is ported or copied before its row here is complete (D-REUSE).
2. Allowed licenses for shipped code: public domain, MIT, BSD-2, BSD-3, ISC, zlib, Apache-2.0, Unicode license. Not allowed: GPL, LGPL, AGPL, SSPL, BSL-1.1 (Business Source), and anything unclear. Dual-licensed code is taken under its permissive option, which the row states.
3. A ported file keeps its original license header and gains a line stating that it was modified by the Constellation project and how. A generated file names, in its first line, its source and the script that wrote it.
4. `LICENSES/` holds the full text of every license in use, one file per SPDX identifier. `NOTICE` lists every component with its version, source, license, copyright line and files, and carries the part of an Apache-2.0 component's own NOTICE that applies to the files used. Both are kept by hand: a change that adds, updates or removes outside code or data updates them in the same commit.
5. Outside code is changed to take its memory from `mem_tp_alloc` or a `mem_chunk`, to return errors instead of calling `exit` or `abort`, to use bounded cursors, and to drop any recursion on input depth and any file or network access. A component that cannot be changed this way is not used.
6. Ideas from papers and from reading other engines' source are not "reuse" in the license sense. The source is credited in comments where an algorithm is recognisably someone's. Text from documentation under CC-BY-SA is not copied.
7. The product never calls itself or its language "Cypher" or "openCypher" (openCypher NOTICE; Cypher is a trademark of Neo4j).
8. Before a component is used, its known advisories at the pinned version and the release notes of later versions are read, and the project fuzzes its own use of it.

## Shipped code

| Component | Version | License; notice | Use | Checked by |
|---|---|---|---|---|
| SQLite FTS5 tokenizers (`fts5_tokenize.c`, `fts5_unicode2.c`) | sqlite `5af112c` | Public domain; keep a source note | Ported to streaming input and our allocator in `src/fts/fts_porter.c` and `src/fts/fts_unicode.c`: `unicode61`, `porter`, `trigram` | `u_fts_tokenizer_oracle` |
| CORE-MATH `cr_log` (`log.c` and its `dint.h` helper) | commit `670adf37` | MIT; keep the notice | Copied into `src/third_party/` as it is: the correctly rounded natural logarithm of BM25 (18-search.md), so scores and tie orders are equal on every platform and in the oracle | Advisories at the pinned commit; `u_fts_score_formula` |
| SQLite `ext/misc/regexp.c` | sqlite `5af112c` | Public domain | Idea only: simulate the automaton instead of backtracking. The matcher of 13-parser-binder.md is ours, because it must cover the whole `java.util.regex` and XPath syntaxes and have no state cap | — |
| SQLite test ideas (failure VFS, malloc failure), `vdbesort` merge staging, WAL salts | sqlite `5af112c` | Public domain | Ideas only | — |
| Carquet | `d61c669` (v0.9.0) | MIT | Not used: Thrift, the Parquet encodings, Snappy, LZ4, CRC-32 and XXH are our own code from the format descriptions | — |
| zlib | 1.4 | zlib license; keep the notice, mark changes | Copied into `src/third_party/zlib/` unchanged (`adler32.c`, `crc32.c`, `deflate.c`, `inffast.c`, `inflate.c`, `inftrees.c`, `trees.c`, `zutil.c` and their headers), built with `Z_SOLO` and `ZLIB_CONST`: inflate and deflate for gzip through the `zalloc`/`zfree` hooks `mem_tp_alloc` and `mem_tp_free`; deflate with `windowBits = 14`, `memLevel = 7` so that no piece exceeds one slab | `u_io_codec_pieces`, `u_io_codec_roundtrip`, `z_io_gzip` |
| zstd educational decoder (`doc/educational_decoder/zstd_decompress.c`) | 1.6.0 | BSD (chosen over GPLv2); keep the notice | Modified port in `src/third_party/zstd/` (`zstd_block.c`, `zstd_block.h`), Meta's header kept and marked as changed: it decodes one block from a sealed temp stream through callbacks, with literals and matches written through `io_hist`, Huffman streams read in 32 KiB segments, and its tables in one workspace slab; frames, skippable frames, block headers and the XXH64 content checksum are in `io_zstd.c`; `exit` and `malloc` are replaced by error returns. The zstd library itself is not used: its decoder and encoder need contiguous buffers of the window size | `u_io_codec_roundtrip`, `u_io_codec_sizes` |
| Serd | 0.32.10 | ISC | Not used: Turtle and TriG are our own code on the shared scanner | — |
| Unicode Character Database | 17.0.0 | Unicode-3.0; keep the notice | `tools/ucd_gen.py` writes `src/base/ucd_table.h` from the UCD files: XID classes, case folding and mappings, categories, scripts, blocks and normalization data | `tools/ucd_gen.py --check` |
| IANA time zone data | 2025c, read from PyPI tzdata 2025.3 | Public domain | `src/val/val_tz_table.py` writes the embedded read-only table `src/val/val_tz_table.bin`, with `backward`, without `backzone` | Temporal2's Stockholm offset from the built table |
| TinkerPop `Gremlin.g4` and feature files | 3.8.3 | Apache-2.0; keep TinkerPop's NOTICE header | `src/lang/gremlin/gen_grammar.py` writes `gremlin_grammar.c` and `gremlin_grammar.h` from `Gremlin.g4`; the compile messages of `gremlin_internal.h` and `names.c` are copied from the feature files; `gen_features.py` writes the test table `tests/unit/lang_gremlin/features.inc` | `c_gremlin_features` |
| openGQL grammar | `16ea71b` | Apache-2.0 | Production names in `src/lang/gql/gq_grammar.c`; the rule text is not copied | — |
| utf8proc | 2.12.0 (Unicode 18) | MIT + Unicode data license | Not used: the Unicode tables are generated from the UCD | — |
| SipHash reference | — | CC0 | Not used: `src/base/siphash.c` is our own code from the paper | — |
| FSST, ALP, FastPFOR/simdcomp, streamvbyte | Not pinned | MIT; Apache-2.0; BSD-3 | Not used. Encoding ids are reserved | — |
| SimSIMD | 6.2.1 | Apache-2.0 | Not used | — |
| isocline | `8d6dc1e` | MIT, Copyright 2021 Daan Leijen | Not used: the CLI has its own line editor (X26-editor) | — |

## Test and build material, not shipped

| Material | Version | License | Use | Needs |
|---|---|---|---|---|
| openCypher TCK, grammar, CIPs, PDF | `677cbaf` | Apache-2.0; NOTICE restricts the names | Conformance input, read unmodified | Keep LICENSE and NOTICE beside any copy |
| openGQL TCK | `d5f9e882` | Apache-2.0 | GQL adapter | — |
| W3C `rdf-tests` | `c68f2340` | W3C test suite license and BSD-3 | SPARQL and RDF adapters, unmodified | A claim follows the rules of 16-languages.md |
| W3C XML test suite | — | W3C | Input of experiment X22 only | — |
| TinkerPop feature files and toy graphs | 3.8.3 | Apache-2.0 | Gremlin adapter, read from the release | Licence of each toy graph |
| ISO/IEC 39075 | — | Paid, ISO licence | Not used (D-LANGV1) | No parser is generated from ISO's BNF files |
| Parquet test files | — | Apache-2.0 | Input of experiment X21 only | — |
| Reference engines (Kuzu 0.11.3, Ladybug 0.23.1, Grafeo 0.6.3, NeuG 0.4.0, DuckDB 2.0.1) | As named | MIT, Apache-2.0 | Benchmarks and differential tests; never linked | — |
| LLVM 23.1.6, CMake 4.5.1, Ninja 1.13.2 | As named | Apache-2.0 with LLVM exception; BSD-3; Apache-2.0 | Toolchain | Sanitizer runtimes are linked only into test builds |
| Python 3.11 standard library, Java 19 | Installed | PSF; GPLv2 with Classpath exception (runtime only, nothing linked into the engine) | Harness, binding tests | — |
| Datasets (SNB SF1, SF10, Graph500, LiveJournal, datagen) | registry.md | As published with each data set | Benchmarks | — |

## Not reused

| Candidate | Reason |
|---|---|
| DuckDB, Kuzu, Ladybug, NeuG code | C++; linking or porting large parts would add a second runtime and their memory models. Ideas only (radix partitioning, group commit, operator properties), credited |
| Grafeo code | Rust; ideas only. Its NOTICE text is carried only if code is ever translated |
| NeuG's ART port | Lacks DuckDB's notice; not copied |
| STXXL, TPIE | License not cleared (BSL-1.0 Boost is permissive, but not needed: the external sorter and paged containers are ours) |
| TurboPFor | GPL |
| Brotli decoder | Needs one contiguous ring buffer of the stream's window (up to 16 MiB) and addresses it directly, so it can neither live in slabs nor be redirected to `io_hist`. Brotli-compressed Parquet pages are refused (D-CODECS); supporting them means writing a Brotli decoder against `io_hist` |
| zstd library (decoder and encoder) | Contiguous window and hash-table buffers above one slab |
| Expat | Open security items in its change log; attributes cannot spill |
| yyjson | Needs the whole document in one buffer and builds a tree |
| RE2, Arrow C++, DuckDB's Parquet reader, fast_float, ANTLR, PEG parsers | C++ or far larger than the need |
| nanoarrow, mpdecimal, CRoaring, mimalloc, jemalloc, TLSF | Not needed by this design: the Arrow C structs are a few declarations of ours; decimals, bitmaps and allocation are ours |
| Lemon | The parsers are hand-written (D-PARSER) |

## Interface

None. `NOTICE` and `LICENSES/` are the shipped record of this file's "Shipped code" table.

## Data structures

None in the engine. The tables in this file are the data.

## Memory and spill

Every shipped component takes its memory from `mem` (rule 5). Its worst-case workspace is stated in the subsystem file that uses it (19-import-export.md for codecs, 18-search.md for tokenizers).

## Invariants

1. Every file that contains outside code or data names its origin in the header, and has a row in "Shipped code", and an entry in `NOTICE`.
2. The shipped binary does not include any code from "Test and build material".
3. Every license listed in `NOTICE` has the full text in `LICENSES/`.

## Failure modes

A component with an unclear license or an unread advisory does not ship. The feature that needs it is then reported as not available.

## Tests

None of its own. The ported code is covered by the tests named in its row and by the fuzz targets named per component in 19-import-export.md and 18-search.md.

## Lessons applied

40 (licences and names), 38 (codec workspaces inside the budget).

## Open experiments

| Experiment | Decision rule | Default |
|---|---|---|
| X1 size of each ported component in the stripped library | A component above 100 KiB of object code is reported with a smaller alternative | — |
| X21, X22, X25-parser, X26-editor | In their subsystem files | — |
