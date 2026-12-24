# Page and file format

## Responsibilities

- Be the one place where bytes are defined: root records, log blocks and records, tree pages, packed leaves, large-value pages, space-map pages, key and value encodings, the keyspace tags and the sequence ids. No other file restates a layout: the others refer to the names defined here.
- Provide pure encode and decode functions over byte ranges (`fmt.h`). They take a cursor with an end pointer, allocate nothing, and never trust a length.

All integers are little-endian unless marked BE. All padding and reserved bytes are written as zero and refused on read if they are not zero, so every structure has exactly one byte form. `PS` is the page size of the database. `format_major` is 0, and files with this value are not portable between builds.

## File layout

Offsets are always in bytes, and do not depend on `PS`.

| Bytes | Content |
|---|---|
| 0 – 65,535 | Slot A: the 4,096-byte root record, zero-padded to the slot transfer size `max(4,096, sector)`; the rest zero |
| 65,536 – 262,143 | Zero, never used |
| 262,144 – 327,679 | Slot B, as slot A |
| 327,680 – 524,287 | Zero, never used |
| 524,288 – 524,287 + `log_blocks × PS` | The log run. Its place and length are fixed when the database is created and never change |
| after the log run | Pages handed out by the space map: tree pages, large-value pages, space-map pages |

From creation until the default graph's first checkpoint writes the roots, each slot holds the creation record instead of a root: the 64-byte prologue of the root record with `magic` `43 4E 53 54 4E 45 57 00` ("CNSTNEW"), the current `format_major` and `format_minor`, the new file's `db_id`, `page_size` 4,096, no feature bit and its `prologue_crc`; the rest of the slot is zero. It is written to slot A and synced before the file grows, then to slot B. A file whose slots hold no valid root is restarted as a new database only when a slot holds a valid creation record or the file is all zero and no longer than one slot transfer (08-log-recovery.md).

Both root records can be found and checked without knowing `PS`. A slot is always read and written as one transfer of `max(4,096, sector)` bytes, where `sector` is the physical sector size of 02-os.md; a device with a sector above 65,536 bytes is refused with `CN_ERR_UNSUPPORTED_DEVICE`. `log_blocks` is a creation option (`cn_open_options.log_bytes`, default 8 MiB, minimum 262,144 bytes, maximum 1 GiB, rounded down to a multiple of `PS`). A page id is a byte offset divided by `PS`; ids below `(524,288 + log_blocks × PS) / PS` are never allocated. A new database with the default log is 9.2 MiB.

### Temp file

| Extent use | Bytes | Content |
|---|---|---|
| Stream extent | 0 – 3 | CRC32C of bytes 4 to 65,535, seeded with the stream id (u64) and the extent's ordinal in the stream (u64) |
| | 4 – 7 | Zero |
| | 8 – 15 | The stream's next extent, written when the next one is complete |
| | 16 – 65,535 | 65,520 payload bytes; the last extent of a sealed stream is zero after its payload |
| Free-list trunk (first 4 KiB of a free extent) | 0 – 3 | CRC32C of bytes 4 to 4,095, seeded with the trunk's sequence (u64), unique per spill |
| | 4 – 7 | Zero |
| | 8 – 15 | The next trunk's extent |
| | 16 – 23 | The next trunk's sequence |
| | 24 – 4,095 | 509 free extents |
| Index page | 0 – 4,095 | A `TEMP_INDEX` page at page `e × 16`, the only page of its extent, with the low 32 bits of the stream id as `tree_id`; after the header, 507 u64 entries, each an extent plus one, 0 for none, then the stream id u64 |
| Temp pages | 0 – 65,535 | Up to 16 `TEMP_DATA` pages from `tmp_pages_alloc` |

| Saved stream (104 bytes) | Content |
|---|---|
| 0 – 7 | Stream id, u64 |
| 8 – 15 | Length in bytes, u64 |
| 16 – 23 | Extents released, u64 |
| 24 – 31 | Extents completed, u64 |
| 32 – 95 | The 8 root entries, u64 each: an extent plus one, 0 for none |
| 96 | Index height, 0 to 3 |
| 97 | Mode: 0 `TMP_REWINDABLE`, 1 `TMP_FORWARD` |
| 98 | 1: sealed |
| 99 – 103 | Zero |

| Temp structure | Layout |
|---|---|
| Sorter record | `key_len u16`, `payload_len u16`, `seq` LEB128 (shortest form), key, payload; total at most 65,536 bytes |
| Run descriptor (112 bytes) | A saved stream (104 bytes), `records u64` |
| Run-list segment | The previous segment's saved stream (104 bytes), or 0 bytes for none, then `count u32`, then `count` run descriptors; nothing after. The two forms differ by length, since 104 is not a multiple of 112 |
| Sorter park stream | `phase u8`, 7 zero bytes, the sorter's counters (`u64` each), the two run-list buffers as segments, `pending u32`, then `pending` × (run descriptor, `offset u64`); nothing after |
| pc extent header page | `TEMP_DATA` page 0 of each extent of a container, tree id = the low 32 bits of the container id, the whole container id as `u64` in the last 8 bytes; `prev u64` (extent + 1, 0 for none), zero to the end |
| pc inner page | `TEMP_INDEX`, the layout of a tmp index page: 507 × `u64` (page + 1, 0 for none), then the container id as `u64`, which pc checks with the tree id on every fix |
| pc leaf page | `TEMP_DATA`; `⌊4,056 / elem_size⌋` elements, zero to the end, then the whole container id as `u64` in the last 8 bytes |

Extent `e` of the temp file (10-operators.md) starts at byte `e × 65,536`, and its integers are little-endian. The file is never read after a crash, so this layout holds for one open only.

## Root record

4,096 bytes. Bytes 0–63 are the prologue; its layout never changes in any future version.

| Offset | Size | Field | Rule |
|---:|---:|---|---|
| 0 | 8 | `magic` | `43 4E 53 54 4C 44 42 00` |
| 8 | 4 | `format_major` | Unknown value: refuse to open with `CN_ERR_FORMAT_VERSION`, write nothing |
| 12 | 4 | `format_minor` | Higher than known is accepted if the feature bits allow |
| 16 | 16 | `db_id` | Random, from `os_random` at creation |
| 32 | 4 | `page_size` | 4,096; any other value is refused with `CN_ERR_FORMAT_FEATURE` |
| 36 | 4 | `feature_incompat` | Any unknown bit: refuse to open with `CN_ERR_FORMAT_VERSION` |
| 40 | 4 | `feature_ro_compat` | Any unknown bit: a read-write open fails with `CN_ERR_FORMAT_FEATURE` before any write, recovery included; a read-only open proceeds, or fails with `CN_ERR_RECOVERY_REQUIRED` if the log holds a complete batch |
| 44 | 4 | `feature_compat` | Unknown bits ignored |
| 48 | 12 | reserved | must be 0 |
| 60 | 4 | `prologue_crc` | CRC32C of bytes 0–59, seed 0 |

| Offset | Size | Field |
|---:|---:|---|
| 64 | 8 | `generation`: root sequence number, +1 for every published root |
| 72 | 8 | `epoch`: buffer epoch at the freeze; every reachable page has `write_gen ≤ epoch` |
| 80 | 8 | `ckpt_csn`: last commit number contained in this image |
| 88 | 8 | `file_pages`: file size this root relies on |
| 96 | 8 | `catalog_version` |
| 104 | 8 | `log_epoch`: the only epoch whose blocks may follow this root |
| 112 | 8 | `log_start_page` (always `524,288 / PS`) |
| 120 | 4 | `log_blocks` |
| 124 | 4 | `flags`: reserved, must be 0. Overwrite capability belongs to the volume, not the file, and is computed at every open (08-log-recovery.md R11) |
| 128 | 40 | `meta` tree reference |
| 168 | 40 | `delta` tree reference |
| 208 | 16 | `sm_root` (`fmt_pref`) |
| 224 | 8 | `sm_height u8`, 7 bytes pad |
| 232 | 8 | `sm_free_pages` |
| 240 | 32 | reserved, must be 0 |
| 272 | 8 | `freed_runs`: rows in `KS_FREED` |
| 280 | 8 | `txn_id_bound`: every transaction id in this image is below it |
| 288 | 8 | `outcome_floor_txn`: a token below it with no status entry is expired, not "not committed" |
| 296 | 8 | 2 bytes reserved, must be 0; `n_pins u16` (0–4), 4 bytes pad |
| 304 | 16 | 8 bytes reserved, must be 0; `maint_reserve_pages u64` |
| 320 | 16 | `created_wall_ns`, `written_wall_ns` |
| 336 | 32 | `writer_version`: printable ASCII (`0x20`–`0x7E`), then zero bytes to the end |
| 368 | 256 | reserved, must be 0 |
| 624 | 416 | 4 × durable pin `{job u64, epoch u64, csn u64, meta tree reference, delta tree reference}` (104 bytes each) |
| 1,040 | 8 | `floor_hold_csn`: no checkpoint raises `outcome_floor_txn` before `ckpt_csn` reaches it |
| 1,048 | 8 | `corruption_page`: 0 when no corruption is recorded, else the page id of the first verification failure recorded since the last clean full check (05-tree.md, Corruption). Any page id is accepted, as a bad reference can name a page outside the file |
| 1,056 | 3,036 | reserved, must be 0 |
| 4,092 | 4 | `body_crc`: CRC32C of bytes 64–4,091, seed = `prologue_crc` |

Tree reference (40 bytes): `root fmt_pref` (16), `height u8`, `leaf_kind u8`, `arity u8`, `flags u8`, `key_cols u8` (packed leaves: the first `key_cols` columns are the key, the others are payload), 3 bytes of padding, `n_pages u64`, `n_entries u64`. A reference with root page 0 names no tree and is all zero. In any other reference, `leaf_kind` is 4 (`LEAF_SLOTTED`) or 5 (`LEAF_PACKED`), the page type of its leaves. `height` is 1 to 35, the levels of 05-tree.md. `flags` is 0, since no flag is defined. For slotted leaves `arity` and `key_cols` are 0, and for packed leaves 1 ≤ `key_cols` ≤ `arity` ≤ 6. `fmt_tree_ref_encode` and `fmt_tree_ref_decode` refuse any other reference.

Page reference `fmt_pref` (16 bytes): `page_id u64` (0 means none), `write_gen u64` (the full `write_gen` of the referenced page image).

A slot is valid if the prologue CRC, the body CRC, `page_size`, the version and feature rules, and these checks all pass: every byte of the slot after the 4,096-byte record zero; every reserved field and `flags` zero; every tree reference valid; `file_pages` at most 367,416,000,000, the largest file (`FMT_SM_PAGES_MAX`); `log_start_page × PS = 524,288`; `log_blocks × PS` within the log size limits (262,144 bytes to 1 GiB); the log run inside `file_pages`; `sm_height` 1 to 4; `n_pins` at most 4; every page reference, and every pin reference below `n_pins`, either 0 or a page after the log run and inside `file_pages`, never one in the slot or log area; every pin at or above `n_pins` all zero; `writer_version` as its row says; `file_pages × PS ≤` actual file size in bytes. Padding bytes are written as zero and refused when not zero, as reserved bytes are. `fmt_root_encode` checks every rule but the file size with the decoder's own function and returns `false` for a root that breaks one, so it never writes a record its decoder refuses. `fmt_root_decode` and `fmt_prologue_check` return `CN_ERR_CORRUPT_ROOT` for a bad magic, checksum or rule, `CN_ERR_FORMAT_VERSION` for the version and `feature_incompat` rules, and `CN_ERR_FORMAT_FEATURE` for `page_size`; unknown `feature_ro_compat` bits are the caller's to judge, since only it knows whether the open writes. If both prologues are valid, their `db_id`, `page_size` and `format_major` must be equal (`fmt_prologues_agree`), else the file is `CN_ERR_CORRUPT_ROOT`. A newer `format_major` or an unknown `feature_incompat` bit is refused from the prologue alone, before any body rule, since a newer body may have another layout. `generation`, `epoch`, `catalog_version` and `log_epoch` are at most `UINT64_MAX − 2`, and `ckpt_csn` and `txn_id_bound` at most 2^63, so no step of recovery wraps when it adds to them.

## Page header

Every page handed out by the space map starts with 32 bytes.

| Offset | Size | Field |
|---:|---:|---|
| 0 | 4 | `crc`: CRC32C of bytes 4 to `PS` − 1, seed = low 32 bits of `db_id` |
| 4 | 1 | `page_type` |
| 5 | 1 | `flags`: no flag is defined, must be 0 |
| 6 | 2 | `level`: for `INNER` pages the height above the leaves, 1 to 34; 0 for every other page type |
| 8 | 8 | `page_id`: this page's own id |
| 16 | 8 | `write_gen`: buffer epoch in which this image was created |
| 24 | 4 | `tree_id`: CRC32C of the owning tree's `KS_TREEDIR` key (tag, graph instance, index), or the low 32 bits of the stream id in a temp file. A check field only, never an id: it is never allocated, so it cannot run out, and a collision is harmless because `page_id`, `write_gen` and the page type are checked too (03-buffer.md "Read verification") |
| 28 | 2 | `n_entries` |
| 30 | 2 | `free_off`: offset of the unused gap, 32 to `PS` |

Page types: 3 `INNER`, 4 `LEAF_SLOTTED`, 5 `LEAF_PACKED`, 7 `LOB_DATA`, 8 `SM_INDEX`, 9 `SM_LEAF`, 11 `TEMP_DATA`, 12 `LOB_INDEX`, 13 `TEMP_INDEX`. Types 1, 2, 6 and 10 are reserved. `fmt_page_check` refuses a bad checksum, a reserved type, a non-zero `flags`, a `level` that its page type does not allow, and a `free_off` outside 32 to `PS`, each with `CN_ERR_CORRUPT_PAGE`. `fmt_page_hdr_encode` applies the same header rules through the same function, at `PS` = 4,096.

## Inner page

After the header comes a slot array of `n_entries` × `u16` cell offsets, growing upward from byte 32, while cells grow downward from the end of the page. Entry `i` covers keys `≥ key_i` and `< key_{i+1}`. Entry 0 has an empty key.

Cell: `key_len u16`, `sum_len u16`, `child fmt_pref` (16), `rows u64` (entries below this child), `key` (`key_len` bytes, at most 524), `summary` (`sum_len` bytes, at most 40). `sum_len` is exactly the encoded size of one summary of a known kind, so a child without a summary has the 1-byte kind 0 and never `sum_len` 0. A summary of an unknown kind may have any length from 1 to 40.

The key is the shortest prefix of the first key of the child that is greater than the last key of the left sibling. It is never cut further, so it always separates the two children, also inside a long run of versions of one logical key. A full-length separator is 524 bytes (a 512-byte logical key plus the 12-byte version suffix), so an inner cell is at most 592 bytes. A full inner page holds at least 6 children at `PS` = 4,096, and after a split each half holds at least 3 (05-tree.md); typical separators are 8 to 24 bytes and give about 90.

Summary (zone map), first byte `kind`:

| `kind` | Payload | Used by |
|---:|---|---|
| 0 | none | slotted trees |
| 1 | `type_mask u16`, `min i64`, `max i64` | integer and temporal value columns |
| 2 | `type_mask u16`, `min f64`, `max f64`, `has_nan u8` | float columns |
| 3 | `type_mask u16`, `min[8]`, `max[8]` (first 8 bytes of the normalized key) | strings and mixed columns |
| 4 | `sig u64`: bit `(id mod 64)` set for each value of the summarized column below this child | `KS_SPOG`, `KS_OSPG` (predicate) |

`type_mask` has one bit per value tag class (boolean, integer, float, decimal, string, bytes, list, map, temporal, RDF term, vector, other). An inner page's summary for a child is the union of the summaries inside that child. A reader may skip a child only when the summary proves that no row can match for the predicate's own type and order. Kind 0 or an unknown kind never allows a skip. An unknown kind decodes as its kind byte alone and is never written. Bits 12 to 15 of `type_mask` name no class, and the summary codecs refuse them.

## Slotted leaf

After the header: `prefix_len u16` at byte 32, then the slot array (`n_entries` × `u16`) from byte 34, cells from the page end downward. The shared prefix bytes are stored once as the last `prefix_len` bytes of the page.

Cell: `key_len u16` (the suffix after the shared prefix), `val_len u16` (if bit 15 is set, the value is a 32-byte `fmt_lob`), `key`, `value`. An inline value is at most 1,000 bytes, and a larger one is stored as a large value. In the delta tree the value is preceded by its flag byte. `CELL_MAX` = 4 + 524 + 1,001 = 1,529 bytes. A decoder refuses a `key_len` above 524 (`FMT_LEAF_KEY_MAX`), an inline `val_len` above 1,001, and a large-value `val_len` (without bit 15) other than 32, or 33 with the delta flag byte.

## Packed leaf

Holds tuples of `arity` unsigned 64-bit columns (1 to 6, from the tree reference), sorted by their first `key_cols` columns, and, if the tree has values, one value per tuple. After the header come `n_blocks u16`, then `n_blocks` × `{off u16, n u16}`, then the blocks. A block holds 1 to 128 tuples. `n_entries` in the header is the number of blocks. A block stores neither its `n` nor its length: the reader passes `fmt_packed_block_decode` the directory's `n` as `n_rows`, and a cursor that spans exactly the block, whose length the page directory gives. A byte after the last part of the block is refused.

Block: the first tuple as `arity` LEB128 integers, then, for each column `c` in order, one column body for the remaining `n − 1` rows, then the value vector if present.

| `enc u8` | Column body |
|---:|---|
| 0 `CONST` | empty: all rows equal the first tuple's value |
| 1 `FOR` | `base` LEB128, `width u8` (1–64), `⌈(n−1) × width / 8⌉` bytes, values packed low bits first as `v − base` |
| 2 `DFOR` | `min_delta` LEB128, `width u8` (0–64), packed `(v_i − v_{i−1}) − min_delta`; allowed only when the column never decreases inside the block |
| 3 `RLE` | pairs `value` LEB128, `run` LEB128 (at least 1) until exactly `n − 1` rows are covered |

| `venc u8` | Value vector for the `n` rows |
|---:|---|
| 1 `INT_FOR` | `min i64`, `width u8` (0–64), packed `v − min`; every value is an integer |
| 2 `F64_RAW` | `n` × 8 bytes |
| 3 `BOOL_BITS` | `⌈n / 8⌉` bytes |
| 4 `FIXED` | `tag u8`, `w u8`, `n × w` bytes: temporal values, UUIDs and `MERGE_SUM` pairs in their value-encoding body; `w` is the tag's fixed body size |
| 5 `VAR` | `(n + 1)` × `u16` offsets from the first value byte (the first is 0, each value 1 to 1,000 bytes), then value encodings; a value above 1,000 bytes is a `LOB_REF` |
| 6 `DICT` | `n_dict u16` (1 to `n`), `(n_dict + 1)` × `u16` offsets as in `VAR`, dictionary bytes as value encodings in first-use order, `width u8`, `n` packed codes, each below `n_dict` |

Each packed keyspace has exactly one payload form, so `fmt` and `bt` cannot choose different wrappers for one row. `fmt_packed_block_encode` and `fmt_packed_block_decode` take the keyspace: `arity` and `key_cols` are the row's column counts (the columns below, `key_cols` first), a block has a value vector exactly when its row names one, the encoder picks the smallest of the encodings its row names, and every value must carry a tag the row names; a large-value reference (`0x1A`) counts as the tag of its content, so a value above 1,000 bytes can live wherever its inline form can. Decoders refuse any other encoding or tag there, even where `DICT` would be smaller. A keyspace without a row has no packed leaves, and both functions refuse it. Key components that the tree reference implies (`graph`, and `index` for index keyspaces) are not stored.

| Keyspace | Columns (`key_cols` first) | Value vector |
|---|---|---|
| `KS_NODE` | `node`; `label_set`, `prop_set` | none |
| `KS_OUT`, `KS_IN` | 4 key columns; `KS_OUT` adds `prop_set` | none |
| `KS_LABEL`, `KS_RTYPE` | key columns | none |
| `KS_NPROP`, `KS_EPROP` | key columns | the property value, including null, excluding unbound, the RDF triple term, `MERGE_SUM` and row-only containers: `INT_FOR`, `F64_RAW`, `BOOL_BITS`, `FIXED`, `VAR` or `DICT` |
| quad orders | 4 key columns | none |
| `KS_ID2TERM` | `term` | `VAR` or `DICT` of the term value: an IRI, a blank node or an RDF literal (tags `0x13`–`0x15`); a term past 1,000 bytes is a large-value reference to the term |
| `KS_FT_POST` | `term_id`, `doc` | `VAR` of a bytes value (tag `0x06`) whose body is the posting of the registry; a posting above 1,000 bytes is a large-value reference to bytes |
| `KS_FT_DOC` | `doc` | `VAR` of a bytes value (tag `0x06`) whose body is the registry's value: owner value, `prop u64`, token count LEB128; above 1,000 bytes, a large-value reference to bytes |
| `KS_STATDELTA`, `KS_FT_STAT` | key columns | `FIXED` with tag `0x1D`, `w` 16 |

Encodings 7 (`PFOR`), 8 (`ALP`) and 9 (`FSST`) are reserved. A writer chooses, for each column body and for the value vector, the smallest encoding that holds the values (for the vector, among those its keyspace's payload row names), the lower number on a tie. Each encoding keeps every bit of what it holds: `INT_FOR` takes integers only, so −0.0, NaN payloads and integral floats keep their bits in `F64_RAW`, `VAR` or `DICT`. Two values are the same when their tags and value-encoding bodies are byte-equal, an integer or float given as `scalar` counting as its 8 body bytes. One block has one byte form: `FOR` and `INT_FOR` start from the minimum, every width is the smallest that holds the values (`FOR` at least 1), RLE runs are maximal, and `DICT` holds each distinct value once, in first-use order, with codes of width `bit_width(n_dict − 1)`. Every `VAR` and `DICT` entry is a value encoding: a tag allowed in the keyspace, with null allowed in property columns, its head, and exactly the body that head implies for fixed-size values, strings, bytes, IRIs, lists, sets, maps, decimals, vectors, RDF literals and properties. A list, set or map holds no more items than its byte length, and no items exactly when its byte length is 0; a decimal's limbs are below 10^9, zero has no limbs and sign 0, and any other decimal has a non-zero top limb; a property's owner is a node or a relationship value; a large-value reference follows the `fmt_lob` rules, has `len` at least 1,000 (`len` counts the content's encoding after its tag, so a value of 1,000 encoded bytes or fewer is inline), and no two rows of a block name the same root page. Paths are walked by `val`. `fmt_packed_block_encode` returns `CN_ERR_INTERNAL` for unsorted keys, a bad shape, a value that is not a value encoding, that lacks its keyspace's tag or that no allowed encoding holds, or a short buffer. A decoder checks `n`, every width, every offset and every LEB128 against the block end before use, rejects a byte after the block's last part, rejects unused bits of a packed array's last byte that are not zero, a sum `base + v`, `v_{i−1} + min_delta + v` or `min + v` that overflows, an `arity`, `key_cols` or value vector other than the keyspace's row, a block whose key columns are not strictly increasing, an entry that is not a value encoding, a large value in two rows, and any byte form the writer would not produce, all with `CN_ERR_CORRUPT_PAGE` and the failed rule in its error.

## Large values

`fmt_lob` (32 bytes): `root fmt_pref`, `len u64`, `depth u8`, `inner_tag u8` (value tag of the content), 6 bytes pad. Depth 0: `root` is a `LOB_DATA` page. Depth `d > 0`: `root` is a `LOB_INDEX` page. `len` is at least 1. `depth` is the smallest `d` with `len ≤ (PS − 32) × 254^d`, so 0 up to 4,064 bytes and at most 7 for any `len`; `inner_tag` is the tag of a value whose encoding can pass 1,000 bytes: string, bytes, list, map, path, decimal, IRI, RDF literal, vector or set, or in temp space a value-keyed map or object path, never a fixed-size value, null, unbound or `0x1A` (a large value never holds a large-value reference); the pad bytes must be 0. The content is the value's encoding after its tag, the same bytes as inline: a string, bytes or IRI is its LEB128 length, then the bytes; a list, set or map its count and byte length, then the items; a path, decimal, RDF literal or vector its head and body. Items, map keys and nested values inside it are encoded in place at any length, never as large-value references. These rules hold wherever a reference appears. Two more hold only for a large value in the database file: `len` is at least 1,000, since 1,000 bytes or fewer are stored inline, and `root` is never page 0, a root slot. A temp large value (06-model.md, 10-operators.md) may hold fewer bytes and start at temp page 0, so the value head checks only the rules that hold everywhere. `fmt_lob_encode` and `fmt_lob_decode` check the database form, for references in leaf cells, and packed `VAR` and `DICT` entries are checked with them. A `KS_FREED` row is the one exception to the depth and length rules: release shortens a freed large value from its end and keeps its index pages (05-tree.md rule 4), so its `len` may fall below 1,000 and its `depth` is any from the smallest that holds `len` up to 7, the depth of the largest `len`; its `root` is still never page 0.

`LOB_DATA`: header, then `PS − 32` content bytes; the used length is `free_off − 32`. `LOB_INDEX`: header, then `n_entries` × `fmt_pref`; fan-out `(PS − 32) / 16` = 254 at `PS` = 4,096. Every data page except the last is full, so byte `o` is in data page `o / (PS − 32)`: random access costs `depth` reads. Depth grows as needed; depth 7 already covers 2^64 bytes, within `FMT_LOB_DEPTH_MAX` (8). A large value belongs to exactly one tree entry. It is never shared (`fmt` refuses two rows of one packed block that name the same root; across entries `bt` keeps them apart): drain copies it page by page as a stream into new pages owned by the base entry (05-tree.md), and it is freed with its entry.

## Space map and freed runs

- `SM_LEAF`: header, `free_count u32`, `first_free u32` (each at most 32,256, `first_free` 32,256 when no page is free; `fmt_sm_leaf_hdr_decode` refuses more), 24 bytes reserved, then a bitmap of `(PS − 64) × 8` bits (32,256 at `PS` = 4,096): bit `i` set means page `base + i` is allocated. Leaf `m` covers pages `m × 32,256` onward.
- `SM_INDEX`: header, then 18-byte entries (225 per page, the last 14 bytes zero): `child fmt_pref`, `free_hint u16`. The hint is never below the free pages of any `SM_LEAF` under the child, so a pass reads only children whose hint covers its need and skips full leaves; it is at most 32,256, and 0 in an entry whose child is page 0 (`fmt_sm_index_entry_decode` refuses any other), and how it is kept is 05-tree.md rule 1. `sm_height` is 1 to 4; three index levels above the leaves cover 225^3 × 32,256 = 367,416,000,000 pages, which is 1,504,935,936,000,000 bytes (about 1.34 PiB) at `PS` = 4,096. That is the largest database file; growth past it fails with `CN_ERR_DISK_FULL` naming the limit (05-tree.md rule 6).
- Freed runs are rows of `KS_FREED` in `meta`. The key is `(epoch, seq)`. The value starts with `kind u8` and `write_gen u64`, the oldest `write_gen` among the freed pages. A view whose epoch is below it never reached them, so 05-tree.md rule 4 releases the row once no referenced view has an epoch in `[write_gen, epoch)`. For kind 0, `{start_page u64, n_pages u64}` follows: a run of at least one page inside one `SM_LEAF`, starting at page `524,288 / PS` or later and below 367,416,000,000, so inside the largest file. `fmt_freed_row_decode` refuses any other run. Whether the run misses the log run needs the root, so `sm` checks that. For kind 1, a `fmt_lob` follows: every page of a large value's first `len` bytes and the index pages that reach them (05-tree.md rule 4). Keys only grow, so appending one touches the right edge of the range, and rows are deleted from the left when released. No page is ever edited outside copy-on-write.
- A page that is freed stays set in the bitmap and gets a `KS_FREED` row. Its bit is cleared only when the row is released (05-tree.md).
- Pages written before any tree owns them (a bulk build, the output of a drain step, a large value before its entry is installed) are rows of `KS_STAGED` under a staging owner, so a checkpoint that captures their bits also captures their owner. A `KS_OWNER` row marks the owner as published: its rows then own nothing (05-tree.md rule 10).

## Log block

One block is `PS` bytes at page `log_start_page + block_seq`.

| Offset | Size | Field |
|---:|---:|---|
| 0 | 4 | `crc`: CRC32C of bytes 4 to `PS` − 1, seed = low 32 bits of `db_id` XOR low 32 bits of `epoch` |
| 4 | 4 | `magic` `43 4E 4C 47` |
| 8 | 8 | `epoch` |
| 16 | 4 | `block_seq`: index in the run, from 0 |
| 20 | 4 | `batch_seq`: batch number in the epoch, from 1 |
| 24 | 2 | `block_in_batch`: from 0 |
| 26 | 2 | `blocks_in_batch` |
| 28 | 2 | `flags`: must be 0 |
| 30 | 2 | `payload_len` (0 to `PS` − 40) |
| 32 | 4 | `prev_crc`: `crc` of block `block_seq − 1` of this epoch; 0 for block 0 |
| 36 | 4 | reserved, must be 0 |
| 40 | `PS` − 40 | payload, zero after `payload_len` |

`fmt_log_block_check` also refuses `batch_seq` 0, `block_in_batch ≥ blocks_in_batch`, and a non-zero byte after `payload_len`, all with `CN_ERR_CORRUPT_LOG`. The caller must check the expected epoch and sequence. `fmt_log_hdr_encode` applies the same header rules through the same function, at `PS` = 4,096.

Records form one byte stream over the payloads of one batch. A record may cross a block boundary inside a batch. No record and no transaction crosses a batch.

| Type | Body | Encoded size |
|---:|---|---|
| `0x01 TXN_BEGIN` | `txn_id u64`, `nonce u64` | 17 |
| `0x02 PUT` | `key_len` LEB128, key, `val_len` LEB128, value encoding (complete, never a page reference) | 1 + leb(k) + k + leb(v) + v |
| `0x03 DEL` | `key_len` LEB128, key | 1 + leb(k) + k |
| `0x04 SEQ` | `seq u16`, `graph u64`, `next u64`: the sequence's next value when the record was encoded (08-log-recovery.md, Sequences) | 19 |
| `0x05 TXN_COMMIT` | `txn_id u64`, `csn u64`, `n_changes u64`, `txn_crc u32`: CRC32C of this transaction's bytes from its `TXN_BEGIN` type byte to the byte before `txn_crc` | 29 |
| `0x06 ADD` | `key_len` LEB128, key, `delta i64` (a `MERGE_SUM` increment) | 1 + leb(k) + k + 8 |
| `0x00` | end of records in this batch | 1 |

Keys in `PUT`, `DEL` and `ADD` are logical keys without the version suffix, 2 to 512 bytes. A `PUT`'s `val_len` is at least 1 (a value encoding has its tag byte), and the whole record is at most `BATCH_PAYLOAD_MAX` at the largest batch, 1,038,320 (`FMT_BATCH_PAYLOAD_MAX`). A `SEQ` record's `seq` is a sequence id, 1 to 11. `fmt_log_record_decode` and `fmt_log_record_encode` refuse other lengths and ids. `fmt_log_record_size` returns 0 for a record that no batch can hold (an unknown type, a key outside 2 to 512 bytes, a `PUT` value of 0 bytes, a record above `FMT_BATCH_PAYLOAD_MAX`), and reads `val_len` for `PUT` only. A `PUT` for a keyspace with no value carries the null value: `val_len` 1 and the byte `0x00`. The records of one transaction are contiguous and belong to a transaction none of whose writing statements failed. No record stands outside a transaction.

- `BATCH_BLOCKS_MAX = min(256, log_blocks / 4)`.
- `BATCH_PAYLOAD_MAX = BATCH_BLOCKS_MAX × (PS − 40) − 16`. The end byte and padding always fit. At `PS` = 4,096 and with the default log: 1,038,320 bytes.
- `txn_log_bytes(T) = 17 + Σ encoded sizes of its change and `SEQ` records + 29`. A transaction is eligible for the log path only if `txn_log_bytes(T) ≤ BATCH_PAYLOAD_MAX`; the transaction keeps this sum as it writes.
- No module computes these three sizes in any other way.

## Key encoding

A logical key is `keyspace u16 BE` followed by components. Components are self-delimiting, so no key is a prefix of another, and byte order equals logical order.

| Component | Encoding |
|---|---|
| Unsigned id (graph, node, `rel_id`, term, label, type, property, label set, index, job, document) | 8 bytes BE; ids declared 32-bit in the keyspace registry: 4 bytes BE; `u8` fields: 1 byte |
| Boolean | `0x00` or `0x01` |
| Number (integer, float, decimal in one order) | Order-preserving, following SQLite4's key encoding. Class byte: `0x10` −infinity, `0x11` negative, `0x12` zero, `0x13` positive, `0x14` +infinity, `0x15` NaN, so −infinity < negatives < 0 < positives < +infinity < NaN. −0.0 folds to zero; every NaN, whatever its sign and payload, is the one byte `0x15`, so all NaNs are equal; zero, the infinities and NaN are their class byte alone. A finite non-zero `x` is `0.d1d2…dk × 100^e` with base-100 digits, `d1 ≠ 0` and `dk ≠ 0` (trailing zero digits dropped), so `1`, `1.0` and decimal `1.00` give the same bytes. After the class byte: the exponent, one byte `0x80 + n` for `e ≥ 0` or `0x7F − n` for `e < 0`, where `n` (1–8) is the number of bytes of `|e|` (1 when `e = 0`), then `|e|` in `n` bytes BE, complemented when `e < 0`; then one byte per digit, `2 × d + 1`, the last as `2 × d`, so a shorter mantissa sorts before any longer one it prefixes. For negative `x` every byte after the class byte is complemented. `fmt_key_number_begin(number_class, exp_negative, exp_abs)` covers all six classes: it writes the class byte and, for negative and positive numbers only, the exponent; `fmt_key_number_digits` then writes the digits in pieces, `last` on the final piece, which holds at least one digit. An exponent of minus zero is the exponent zero. A zero first or last digit, a digit above 99, a call after `last`, an unknown class or a short buffer returns `CN_ERR_INTERNAL` |
| String, IRI | UTF-8 bytes with `0x00` written as `0x00 0xFF`, then `0x00 0x00` |
| Temporal | Every signed field is big-endian with its sign bit flipped, every unsigned field big-endian, so `memcmp` order equals time order across the epoch. Instant types: `i64` seconds, `u32` nanoseconds. Date: `i64` days. Local time: `i64` nanoseconds. Time with offset: `i64` local nanoseconds of day minus the offset in nanoseconds, not wrapped into one day, as `java.time` and XSD order times, so times with the same local time minus offset are equivalent, as datetimes at one instant are. Duration: approximate length in nanoseconds as a number component, then `i64` months, `i64` days, `i64` seconds, `i32` nanoseconds |
| List | `0x01` + element (with its rank byte) per item, then `0x00` |
| Map | `0x01` + key as a string component + value (with its rank byte) per entry, in key order, then `0x00` |
| Node | `graph u64`, `node u64` |
| Relationship | `graph`, `rel_id`, each `u64`: its identity; its endpoints and type take no part |
| Path | `0x01` + node or relationship (with its rank byte) per element in walk order, without step directions, then `0x00` |
| Any value in a mixed position | Rank byte, then the component: `0x20` map, `0x21` node, `0x22` relationship, `0x23` list, `0x24` path, `0x25` datetime, `0x26` local datetime, `0x27` date, `0x28` time, `0x29` local time, `0x2A` duration, `0x2B` string, `0x2C` boolean, `0x2D` number (NaN has class `0x15` inside it), `0x2F` null |
| Rank bytes in `CMP_SQL` | `0x10` boolean, `0x11` number, `0x12` string, `0x13` bytes, `0x14` date, `0x15` local time, `0x16` time, `0x17` local datetime, `0x18` datetime, `0x19` duration, `0x1A` list, `0x1B` node, `0x1C` relationship, `0x2F` null |
| Rank bytes in `CMP_GREMLIN` | `0x10` null, `0x11` boolean, `0x12` number, `0x13` date, `0x14` local time, `0x15` time, `0x16` local datetime, `0x17` datetime, `0x18` duration, `0x19` string, `0x1A` UUID, `0x1B` node, `0x1C` relationship, `0x1D` property value, `0x1E` path, `0x1F` set, `0x20` list, `0x21` map, `0x22` bytes |
| Rank bytes in `CMP_SPARQL_TERM` | `0x10` unbound, `0x11` blank node, `0x12` IRI, `0x13` boolean, `0x14` integer, `0x15` decimal, `0x16` float, `0x17` date, `0x18` datetime, `0x19` local datetime, `0x1A` time, `0x1B` local time, `0x1C` duration, `0x1D` string, `0x1E` RDF literal |
| Rank bytes in `CMP_SPARQL_VALUE` | `0x10` unbound, `0x11` blank node, `0x12` IRI, `0x13` boolean, `0x14` number, `0x15` date, `0x16` datetime and local datetime, `0x17` time and local time, `0x18` duration, `0x19` string, `0x1A` RDF literal |
| Components that differ by mode | `CMP_GREMLIN`: a number is followed by its value tag byte, so `1` and `1.0` differ. `CMP_SPARQL_TERM`: a float is followed by `0x00` for −0.0 and `0x01` otherwise; a decimal by its `i64` scale; a time is its local nanoseconds of day and a datetime its instant, each followed by its `i32` offset. `CMP_SPARQL_VALUE`: each temporal type but date is followed by `0x00` with an offset or `0x01` without. In `CMP_SQL`, `CMP_SPARQL_TERM` and `CMP_SPARQL_VALUE` a duration is an interval: a class byte (`0x01` negative year-month, `0x02` negative day-time, `0x03` zero, `0x04` positive year-month, `0x05` positive day-time, and in the SPARQL modes `0x06` both parts, which have no `CMP_SQL` key), the `i64` months, then the day-time length as a number component. Blank node: `u64` id. UUID: its 16 bytes. Bytes: as a string. RDF literal: lexical form and language as string components, `u64` datatype id, direction byte. Property value: owner tag byte, then the owner's identity (a node's `graph` and `node`, a relationship's `graph` and `rel_id`), the key and the ordinal, each `u64` |

Long keys. A stored key has at most one component that can be long: its value component (the indexed value in `KS_KEY` and `KS_USERID`, the referenced tuple in `KS_FKEY`, the term in `KS_TERM2ID` and `KS_FT_TERM`, the name in `KS_NAMES`). A key of several columns is one value component: the list encoding of its column values in declaration order, in `KS_KEY` and in `KS_FKEY` alike, so two long columns are cut once, together, and a child's tuple and its parent's key cut to the same bytes. If that component's encoding exceeds 400 bytes it is stored as: its first 400 bytes, `0xFF 0xFF`, the 16-byte SipHash-2-4-128 of the whole component under the database's key (derived from `db_id`), and, in dictionary keyspaces, a 4-byte BE disambiguator. The components after it follow unchanged. `0xFF` never occurs at that position in a component, so a cut key sorts after every uncut key with the same 400 bytes. A stored key is therefore at most 512 bytes. `fmt_key_cut` takes exactly the first 400 bytes and returns `CN_ERR_INTERNAL` for any other length or a short buffer.

- Equality on a cut key: all entries with the same 400 bytes and hash are candidates. One streamed lookup walks them in key order and, for each candidate visible to the reader, compares the probe chunk by chunk with the full value read from its source below. The first equal one wins. A uniqueness check treats a candidate that it cannot see (active, or committed after its snapshot) as equal, which is a retryable conflict (07-mvcc.md).

| Keyspace | Cut component | Full-value source | Two values with equal 400 bytes and hash |
|---|---|---|---|
| `KS_KEY` | Indexed value | The owner's property (owner is in the key) | Differ in the owner component |
| `KS_FKEY` | Referenced tuple | The child node's properties of the key's columns (child is in the key) | Differ in the child component |
| `KS_USERID` | User id | The `@id` property of the element in the value | Disambiguator |
| `KS_TERM2ID` | Term | `KS_ID2TERM[term]`, the id in the value | Disambiguator |
| `KS_FT_TERM` | Term | The entry's own value, which holds the full term when the key was cut | Disambiguator |
| `KS_NAMES` | Name or id list | `KS_NAMEID[kind, id]`, the id in the value | Disambiguator |

- A disambiguator is a 4-byte BE number after the hash: the next free one in the group, chosen under the key guard of 07-mvcc.md and never changed.
- Range bounds: a bound longer than 400 bytes is widened to its 400-byte prefix (lower bounds) or to the end of that prefix's group (upper bounds). Entries in a cut group at either bound are rechecked against the full value. Inside a cut group the order is by hash, so an index scan gives value order only for indexes whose count of cut keys (`STAT_INDEX_KEYS`) is zero.

In the delta tree, each entry key is the logical key followed by a 12-byte version suffix: `~txn_id` as 8 bytes BE, then `~stmt_seq` as 4 bytes BE (complemented, so the newest version of a key sorts first). The value of a delta entry starts with one flag byte: `0x00` a value follows (possibly empty), `0x01` tombstone, `0x02` a signed 64-bit increment for a `MERGE_SUM` keyspace. Other flag values are corruption. A keyspace whose value is none in the registry (`KS_IN`, `KS_KEY`, `KS_FKEY`, `KS_LABEL`, `KS_RTYPE`, the quad orders) still writes one value: the null value byte `0x00` after flag `0x00`.

## Value encoding

One tag byte, then the body. Used in slotted cells, `VAR`/`DICT` vectors, log records, temp rows, and the wire form of the C API.

| Tag | Type | Body |
|---:|---|---|
| `0x00` | null | none (including a present null property) |
| `0x01`, `0x02` | false, true | none |
| `0x03` | integer | `i64` |
| `0x04` | float | IEEE binary64 |
| `0x05`, `0x06` | string, bytes | length LEB128, bytes |
| `0x07`, `0x19` | list, set | count LEB128, byte length LEB128, items |
| `0x08` | map | count LEB128, byte length LEB128, entries sorted by key bytes: key as string body, value |
| `0x09` | node | `graph u64`, `id u64` |
| `0x0A` | relationship | `graph u64`, `src u64`, `type u64`, `dst u64`, `rel_id u64`. `rel_id` is unique in its graph instance and is the relationship's identity; the endpoints and type let a value reach its `KS_OUT` and `KS_IN` entries without a lookup |
| `0x0B` | path | count LEB128, first node, then per step: relationship, `reversed u8`, node |
| `0x0C` | date | `i64` days since 1970-01-01 |
| `0x0D` | local time | `i64` nanoseconds of day |
| `0x0E` | time | `i64` nanoseconds of day (local), `i32` offset seconds |
| `0x0F` | local datetime | `i64` seconds, `u32` nanoseconds |
| `0x10` | datetime | `i64` UTC seconds, `u32` nanoseconds, `i32` offset seconds, `u16` zone id (0 = offset only) |
| `0x11` | duration | `i64` months, `i64` days, `i64` seconds, `i32` nanoseconds |
| `0x12` | decimal | `sign u8` (0 zero or positive, 1 negative), `scale i64`, limb count LEB128, limbs `u32` in base 10^9, least significant first. The scale lies in `[−(2^63 − 1), 2^63 − 1]`; the value-head codecs refuse another sign byte and the scale −2^63 |
| `0x13` | IRI | string body |
| `0x14` | blank node | `u64` id |
| `0x15` | RDF literal | lexical form (string body), datatype term id `u64`, language tag (string body), `direction u8`: 0 none, 1 left to right, 2 right to left; not 0 only with a language tag; the datatype id is always graph 0's `KS_TERM2ID` id of the datatype IRI, `rdf:langString` for a language-tagged literal, whatever graph holds the literal, so it compares and copies across graphs unchanged |
| `0x16` | RDF triple term | reserved for RDF 1.2; rejected |
| `0x17` | UUID | 16 bytes |
| `0x18` | vector | `elem u8` (1 f16, 2 f32, 3 f64, 4 i8), `dim u32`, raw values |
| `0x1A` | large-value reference | `fmt_lob` |
| `0x1B` | property as value (Gremlin) | owner as a node, relationship or vertex property value, `key u64`, `ordinal u64` |
| `0x1C` | unbound | none (rows only; SPARQL) |
| `0x1D` | `MERGE_SUM` pair (base trees only) | `sum i64`, `folded_csn u64` |
| `0x1E` | value-keyed map (rows only) | entry count LEB128, byte length LEB128, then per entry a whole key value and a whole mapped value. Writers emit keys in strictly increasing `CMP_GREMLIN` key order and use `0x08` when every key is a string |
| `0x1F` | object path (rows only) | object count LEB128, byte length LEB128, then one whole value per object in traversal order |

`fmt_value_head_encode` and `fmt_value_head_decode` handle the tag and everything before a value's variable body. The body itself is streamed by `val` (06-model.md). Both refuse a `0x1A` head whose 32 bytes break a `fmt_lob` rule that holds everywhere. A `len` below 1,000 and `root` page 0 pass, since temp rows hold temp large values, and are refused where the value lands in the database file. Strings, IRIs, and an RDF literal's lexical form and language tag are well-formed UTF-8 (`base_utf8_check`). `fmt` checks them in every value encoding that it checks whole, and `val` checks them in the items of lists, sets and maps and in paths, whose bodies it walks.

| Tag | `fixed` (body bytes) | `count` (LEB128) | `byte_len` (LEB128) |
|---|---|---|---|
| null, false, true, unbound | 0 | — | — |
| integer, float, date, local time, blank node | 8 | — | — |
| time, local datetime | 12 | — | — |
| node, UUID, `MERGE_SUM` pair | 16 | — | — |
| datetime | 18 | — | — |
| duration | 28 | — | — |
| large-value reference | 32 (`fmt_lob`) | — | — |
| relationship | 40 | — | — |
| decimal | 9 (`sign`, `scale`) | limb count | — |
| vector | 5 (`elem`, `dim`); `dim` raw values follow | — | — |
| string, bytes, IRI | — | byte length | — |
| list, set, map, value-keyed map, object path | — | item or entry count | byte length |
| path | — | count | — |
| RDF literal | — | byte length of the lexical form; the datatype `u64`, the language tag (string body) and `direction u8` follow the lexical bytes | — |
| property as value | — | — | — (the owner follows as its own value, then `key u64`, `ordinal u64`) |
| RDF triple term | decoding fails | | |

Lists and maps nest without a depth limit, and decoders walk them with an explicit paged stack. A value whose encoded size exceeds 1,000 bytes is written as a large value and referenced with tag `0x1A`.

## Tree classes

| Class | Where entries live |
|---|---|
| `D` | Versioned: in the delta and in one base tree per `(tag, graph)`, or per `(tag, graph, index)` for the index keyspaces `KS_KEY`, `KS_FKEY` (index = `fk`) and `0x04xx` |
| `DICT` | Dictionary: versioned like `D`, written only by interning transactions, never changed after commit, read at the latest committed state |
| `M` | Unversioned, in `meta` |
| `SUM`, added to `D` | The values are `MERGE_SUM` pairs |

## Keyspace registry

| Tag | Name | Key after the tag | Value | Tree class, base leaf |
|---:|---|---|---|---|
| `0x0101` | `KS_NODE` | `graph`, `node u64` | `label_set u64`, `prop_set u64` | D, packed |
| `0x0102` | `KS_NPROP` | `graph`, `prop u64`, `node u64` | property value | D, packed, summaries 1–3 |
| `0x0103` | `KS_OUT` | `graph`, `src u64`, `type u64`, `dst u64`, `rel_id u64` | `prop_set u64` (0 = no properties) | D, packed |
| `0x0104` | `KS_IN` | `graph`, `dst u64`, `type u64`, `src u64`, `rel_id u64` | none | D, packed |
| `0x0105` | `KS_EPROP` | `graph`, `prop u64`, `rel_id u64` | property value | D, packed |
| `0x0106` | `KS_KEY` | `graph`, `index u64`, value component, owner (`node u64`, or `src`, `type u64`, `dst`, `rel_id`) | none | D, slotted |
| `0x0107` | `KS_PMETA` | `graph`, owner kind `u8`, owner fields, `prop u64`, `ordinal u64`, `meta_prop u64` (0 = the value of that ordinal) | property value | D, slotted |
| `0x0108` | `KS_USERID` | `graph`, kind `u8`, value component (cut keys carry a disambiguator) | node or relationship value | D, slotted |
| `0x0109` | `KS_FKEY` | `graph`, `fk u64`, the referenced tuple as one value component, `child u64` | none | D, slotted. A row with a null component is not stored, so a null never references anything |
| `0x010A` | `KS_LABEL` | `graph`, `label u64`, `node u64` | none | D, packed |
| `0x010B` | `KS_RTYPE` | `graph`, `type u64`, `src u64`, `rel_id u64` | none | D, packed |
| `0x0201` | `KS_SPOG` | `graph`, `s`, `p`, `o`, `g` (`u64` each) | none | D, packed, summary 4 on `p` |
| `0x0202` | `KS_POSG` | `graph`, `p`, `o`, `s`, `g` | none | D, packed |
| `0x0203` | `KS_OSPG` | `graph`, `o`, `s`, `p`, `g` | none | D, packed, summary 4 on `p` |
| `0x0204` | reserved | | | |
| `0x0205` | `KS_GRAPHS` | `graph`, `g u64` | `flags u8` (bit 0 `EXPLICIT`, bit 1 `DROPPED`), `generation u64`, `catalog_id u64` (the graph's `KS_CATALOG` descriptor) | D, slotted. A drop writes a version with `DROPPED` and the same generation; a re-create writes generation + 1. The instance's own row `(graph, 0)` takes `DROPPED` when `DROP` or a replacement ends the instance, and only the purge's last step removes it (05-tree.md, Purge); no other row is ever tombstoned |
| `0x0206` | `KS_TERM2ID` | `graph`, term kind `u8`, value component | `term u64` | DICT, slotted |
| `0x0207` | `KS_ID2TERM` | `graph`, `term u64` | term value (tags `0x13`–`0x15`) | DICT, packed |
| `0x0301` | `KS_CATALOG` | kind `u8`, `id u64` | descriptor | D, slotted |
| `0x0302` | `KS_NAMES` | kind `u8`, value component (the name, or the sorted id list of a label set or property set) | `id u64` | DICT, slotted |
| `0x0303` | `KS_NAMEID` | kind `u8`, `id u64` | the name or id list | DICT, slotted |
| `0x0304` | `KS_STATDELTA` | `graph`, `stat u8` from the `STAT_*` ids of `store.h`, `a u64`, `b u64`, `c u64` (the subject; 14-optimizer.md lists each statistic's dimensions, unused ones are 0) | base: `MERGE_SUM` pair; delta: increment | D SUM, packed |
| `0x0305` | `KS_HIST` | `graph`, `stat u8` from `HIST_*` of 14-optimizer.md, `a u64`, `b u64`, `c u64`, `bucket u32` as 14-optimizer.md lists (at most 1,024 buckets) | histogram or sketch bytes | D, slotted |
| `0x0401` | `KS_FT_TERM` | `graph`, `index u64`, value component | `term_id u64`, then the full term when the key was cut; past 1,000 bytes, a large-value reference to bytes (`0x06`) holding that `term_id` and term, as `KS_FT_POST` and `KS_FT_DOC` do | DICT, slotted |
| `0x0402` | `KS_FT_POST` | `graph`, `index u64`, `term_id u64`, `doc u64` | `tf` LEB128 (64-bit), the document's token count LEB128, the `tf` positions as delta-coded LEB128 | D, packed |
| `0x0403` | `KS_FT_DOC` | `graph`, `index u64`, `doc u64` | owner value, `prop u64`, token count LEB128 (64-bit) | D, packed |
| `0x0404` | `KS_FT_OWNER` | `graph`, `index u64`, owner kind `u8`, owner fields, `prop u64` | `doc u64` | D, slotted |
| `0x0405` | `KS_FT_STAT` | `graph`, `index u64`, `stat u8`, `term_id u64` | base: `MERGE_SUM` pair; delta: increment | D SUM, packed |
| `0x0411` | `KS_VEC_CENT` | `graph`, `index u64`, `level u8`, `parent u64`, `centroid u64` | vector value, member count `u64`, flags `u8` (bit 0 `NO_SPLIT`, 18-search.md) | D, slotted |
| `0x0412` | `KS_VEC_LIST` | `graph`, `index u64`, `cluster u64`, `vec u64` | RaBitQ code of `ceil(dimensions / 8)` bytes (`dimensions` from the index's catalog entry), its two `f32` correction factors, owner value | D, slotted |
| `0x0413` | `KS_VEC_OWNER` | `graph`, `index u64`, owner kind `u8`, owner fields | `cluster u64`, `vec u64` | D, slotted |
| `0x0501` | `KS_JOB` | `job u64` | job row | D, slotted |
| `0x0502` | `KS_JOBSTATE` | `job u64`, name (string component) | state bytes (a large value) | D, slotted |
| `0x0503` | `KS_JOBOUT` | `job u64`, `major u64`, `minor u64` (the stream position of 17-algorithms.md) | result row | D, slotted |
| `0x8001` | `KS_STATUS` | `txn u64` | `csn u64`, `nonce u64`, `flags u8` (bit 0 `OUTCOME_ONLY`). Key and value take at most 10 + 17 = 27 bytes | M |
| `0x8002` | `KS_TREEDIR` | tag `u16`, `graph u64`, `index u64` (0 outside index keyspaces) | tree reference (40 bytes) | M |
| `0x8003` | `KS_SEQ` | `seq u16`, `graph u64` | `next u64` | M |
| `0x8004` | `KS_FREED` | `epoch u64`, `seq u64` | `kind u8`, `write_gen u64`, then `start_page u64`, `n_pages u64` (kind 0) or a `fmt_lob` (kind 1) | M |
| `0x8005` | `KS_STAGED` | `owner u64` (a staging id of sequence 11), `build u64` (one build under the owner, 0 for large values and single builds), `first_page u64` | `n_pages u64`; the run lies in one `SM_LEAF` | M |
| `0x8006` | `KS_DRAIN` | tag `u16`, `graph u64`, `index u64` (0 outside index keyspaces), range start (key bytes) | range end (key bytes, at most 524), horizon `M u64` | M |
| `0x8007` | `KS_OWNER` | `owner u64` | `state u8`: 1 `PUBLISHED` | M |

In keys, `graph` is the 64-bit graph instance id (06-model.md). Owner fields (`KS_PMETA`, `KS_FT_OWNER`, `KS_VEC_OWNER`) are an owner kind `u8`, the owner's value tag (`0x09` node, `0x0A` relationship), then `node u64` or `rel_id u64`: these entries are reached from their owner, which knows its id. A `KS_KEY` entry is reached from its value, so a relationship owner there keeps its endpoints and type, and the relationship is read without a scan.

`KS_NAMES` and `KS_NAMEID` keys start with a kind `u8`: 1 label, 2 relationship type, 3 property key, 4 graph name, 5 label set, 6 property set, 7 constraint or index name. A graph, constraint or index has as catalog id the id of its name, from the catalog sequence. In `KS_NAMES` a name is the string key component (UTF-8 with `0x00` as `0x00 0xFF`, then `0x00 0x00`), and a label or property set is `0x01` and the id as `u64` BE per id, ids strictly ascending, then `0x00`, the list component of unsigned ids; both are prefix-free and order as their values. In `KS_NAMEID` the value is a string value for a name and a list of integers, ascending, for a set.

`KS_CATALOG` kind 8, `CAT_GRAPHQL_SCHEMA` in `fmt.h`, follows kinds 1 to 7 of 06-model.md. Its `id` is the catalog id of the graph that the schema belongs to, the default LPG graph. Its descriptor is the GraphQL SDL text as a bytes value (`0x06`), or as a large value (`0x1A` `LOB_REF`) when the SDL is longer than the inline limit.

`fmt_keyspace(tag)` returns this table's row as data, so `store`, `bt` and the packed codec read one table: the tree class, `MERGE_SUM` values, one tree per index (`KS_KEY`, `KS_FKEY`, the `0x04xx` keyspaces), the base leaf, the packed shape (arity, key columns, value vector), and the summaries and their column. The key guard of 07-mvcc.md is the whole logical key, except where it is the graph and one key column: `node` in `KS_NODE`, `src` in `KS_OUT`, `dst` in `KS_IN`, and the node or relationship after the label or type in `KS_LABEL` and `KS_RTYPE`.

`KS_LABEL` holds one entry per label of each node and `KS_RTYPE` one entry per relationship; each entry is written and deleted with its node's label or its relationship, so two transactions never write one entry unless they change the same element. `MATCH (n:L)` reads the range `(L)` of `KS_LABEL`. A scan of one relationship type reads the range `(T)` of `KS_RTYPE`, then the `(src, T)` range of `KS_OUT` for each `src` in turn. An ordered scan of `KS_OUT` or `KS_IN` for one type can skip a leaf whose kind 4 summary excludes the type. The scan tests each surviving entry because types with the same low six bits share a bit. In a bulk-loaded graph `rel_id`s follow `KS_OUT` order, so a `KS_RTYPE` block stores both `src` and `rel_id` as `DFOR`, whose widths follow the gaps between relationships of one type: with random endpoints, 16 types and 9 relationships per node, `src` takes about 4 bits and `rel_id` about 7, as the relationships of the other types lie between two of one type, about 1.6 bytes per relationship with block and page overhead. A `KS_LABEL` block stores node ids as `DFOR` the same way, its width following the gaps between nodes of the label. Sequence ids (`seq`): 1 transaction ids (`graph` 0), 2 catalog ids (`graph` 0, 64-bit: labels, types, property keys, graph instances, indexes, constraints), 3 node ids, 4 relationship ids (`rel_id`, 64-bit; a bulk load numbers relationships in `KS_OUT` order and sets `next` past the largest, 19-import-export.md), 5 term ids, 6 document ids, 7 vector ids, 8 full-text term ids, 9 job ids (`graph` 0), 10 label-set and property-set ids (`graph` 0, 64-bit), 11 staging owners (`graph` 0, 05-tree.md rule 10). Sequences 3 to 8 are per graph instance. Label-set and property-set ids are 64-bit everywhere they appear, so a graph with a distinct set per element never runs out of them.

## Interface

Keyspace row values have one codec per layout, listed in registry order. All integers are little-endian:

| Value | Codec | Encoded bytes |
|---|---|---|
| `KS_NODE` | `fmt_node_row` | 16 |
| `KS_GRAPHS` | `fmt_graphs_row` | 17 |
| `KS_STATUS` | `fmt_status_row` | 17 |
| `KS_FREED` | `fmt_freed_row` | 25 (kind 0) or 41 (kind 1) |
| `KS_DRAIN` | `fmt_drain_row`: the range end is every byte before the trailing 8-byte horizon, at most 524 bytes | variable |
| `KS_VEC_OWNER` | `fmt_vec_owner_row` | 16 |
| `KS_FT_POST` | `fmt_posting_head` (`tf`, the document's token count), then the `tf` positions with `base_rd_leb128` | variable |
| `KS_FT_DOC` | the owner value, then `fmt_ft_doc_tail` (`prop`, token count) | variable |
| `KS_VEC_CENT` | the vector value, then `fmt_vec_cent_tail` (member count, flags) | value + 9 |
| `KS_TREEDIR` | `fmt_tree_ref` | 40 |
| `KS_OUT`, `KS_TERM2ID`, `KS_NAMES`, `KS_FT_OWNER`, `KS_SEQ`, `KS_STAGED`; `KS_FT_TERM` before its optional full term | one `u64` with `base_rd_u64le` | 8 |
| `KS_OWNER` | one byte with `base_rd_u8` | 1 |
| Property values, `KS_USERID`, `KS_ID2TERM`, `KS_NAMEID`, `MERGE_SUM` pairs | a value encoding (`fmt_value_head`) | variable |
| `KS_CATALOG`, `KS_HIST`, `KS_JOB`, `KS_JOBSTATE`, `KS_JOBOUT`, `KS_VEC_LIST` | bytes defined by their owning module (06-model.md, 14-optimizer.md, 17-algorithms.md, 18-search.md) | variable |

The `KS_GRAPHS`, `KS_STATUS` and `KS_VEC_CENT` codecs refuse flag bits the registry does not name. fmt has no codec for a `KS_OWNER` state or a delta entry's flag byte, so the tree layer that reads them refuses a state other than 1 and a flag other than 0, 1 or 2.

`fmt.h` names every constant of this file's tables with the `FMT_` prefix (`KS_NODE` is `FMT_KS_NODE`, page type `INNER` is `FMT_PAGE_INNER`, `PUT` is `FMT_REC_PUT`, value tag `0x03` is `FMT_TAG_INTEGER`). The sub-structure codecs (`fmt_pref`, `fmt_lob`, `fmt_tree_ref`, headers, log records, value heads, cells) follow `base_rd_*`: `false` on a short buffer or a broken rule with the cursor unchanged, and the caller reports the `CN_ERR_CORRUPT_*` of its context. A log record's encoding stops after `val_len`, so a `PUT` value of any length is written and read by the log as a stream; a record head that crosses a block boundary is reassembled by the log reader into at most 533 bytes before decoding.

```c
/* fmt.h — layer 1. Pure functions. Any thread. The constants are the tables above, as FMT_ names. */
/* page_id 0 means none. */
typedef struct fmt_pref {
    uint64_t page_id;
    uint64_t write_gen;
} fmt_pref;

struct fmt_lob {
    fmt_pref root;
    uint64_t len;
    uint8_t depth;
    uint8_t inner_tag;
    uint8_t pad[6];
};

struct fmt_tree_ref {
    fmt_pref root;
    uint8_t height;
    uint8_t leaf_kind;
    uint8_t arity;
    uint8_t flags;
    uint8_t key_cols;
    uint8_t pad[3];
    uint64_t n_pages;
    uint64_t n_entries;
};

struct fmt_durable_pin {
    uint64_t job;
    uint64_t epoch;
    uint64_t csn;
    struct fmt_tree_ref meta;
    struct fmt_tree_ref delta;
};

/* Root record bytes 0-63; this layout never changes. */
struct fmt_prologue {
    uint64_t magic;
    uint32_t format_major;
    uint32_t format_minor;
    uint8_t db_id[16];
    uint32_t page_size;
    uint32_t feature_incompat;
    uint32_t feature_ro_compat;
    uint32_t feature_compat;
    uint8_t reserved_48[12];
    uint32_t prologue_crc;
};

/* Root record bytes 0-1,055 decoded; the rest up to body_crc is reserved zero. */
struct fmt_root {
    struct fmt_prologue prologue;
    uint64_t generation;
    uint64_t epoch;
    uint64_t ckpt_csn;
    uint64_t file_pages;
    uint64_t catalog_version;
    uint64_t log_epoch;
    uint64_t log_start_page;
    uint32_t log_blocks;
    uint32_t flags;
    struct fmt_tree_ref meta;
    struct fmt_tree_ref delta;
    fmt_pref sm_root;
    uint8_t sm_height;
    uint8_t sm_height_pad[7];
    uint64_t sm_free_pages;
    uint8_t reserved_240[32];
    uint64_t freed_runs;
    uint64_t txn_id_bound;
    uint64_t outcome_floor_txn;
    uint8_t reserved_296[2];
    uint16_t n_pins;
    uint8_t n_pins_pad[4];
    uint8_t reserved_304[8];
    uint64_t maint_reserve_pages;
    uint64_t created_wall_ns;
    uint64_t written_wall_ns;
    char writer_version[32];
    uint8_t reserved_368[256];
    struct fmt_durable_pin pins[FMT_DURABLE_PINS];
    uint64_t floor_hold_csn;
    uint64_t corruption_page;
};

struct fmt_page_hdr {
    uint32_t crc;
    uint8_t page_type;
    uint8_t flags;
    uint16_t level;
    uint64_t page_id;
    uint64_t write_gen;
    uint32_t tree_id;
    uint16_t n_entries;
    uint16_t free_off;
};

struct fmt_log_hdr {
    uint32_t crc;
    uint32_t magic;
    uint64_t epoch;
    uint32_t block_seq;
    uint32_t batch_seq;
    uint16_t block_in_batch;
    uint16_t blocks_in_batch;
    uint16_t flags;
    uint16_t payload_len;
    uint32_t prev_crc;
    uint32_t reserved;
};

/* One row's value in a packed block: the value-encoding body borrowed from the page (VAR, DICT, FIXED), or scalar
 * when body is empty (INT_FOR integer, F64_RAW bits; BOOL_BITS is the tag alone). */
struct fmt_value_ref {
    cn_slice body;
    uint64_t scalar;
    uint8_t tag;
};

/* One decoded packed block, in caller memory (too large for a stack frame). */
struct fmt_block {
    uint32_t n_rows;
    uint16_t keyspace;
    uint8_t arity;
    uint8_t key_cols;
    bool has_value;
    uint64_t columns[FMT_ARITY_MAX][FMT_BLOCK_ROWS_MAX];
    struct fmt_value_ref values[FMT_BLOCK_ROWS_MAX];
};

/* SM_LEAF bytes 32-63; bytes 40-63 are reserved zero. */
struct fmt_sm_leaf_hdr {
    uint32_t free_count;
    uint32_t first_free;
};

/* One SM_INDEX entry: the child page and the free hint, never below the free pages of any leaf under it. */
struct fmt_sm_index_entry {
    fmt_pref child;
    uint16_t free_hint;
};

/* min and max: kind 1 the i64, kind 2 the f64 bits, kind 3 the 8 key bytes read BE; sig only for kind 4. */
struct fmt_summary {
    uint64_t min;
    uint64_t max;
    uint64_t sig;
    uint16_t type_mask;
    uint8_t kind;
    bool has_nan;
};

/* Row values of the keyspace registry with a layout of their own; single-u64 values use base_rd_u64le. */
struct fmt_node_row {
    uint64_t label_set;
    uint64_t prop_set;
};

struct fmt_graphs_row {
    uint64_t generation;
    uint8_t flags;
    uint64_t catalog_id; /* the graph's KS_CATALOG descriptor */
};

struct fmt_status_row {
    uint64_t csn;
    uint64_t nonce;
    uint8_t flags;
};

/* kind FMT_FREED_RUN uses start_page and n_pages, FMT_FREED_LOB uses lob; write_gen is the oldest page's. */
struct fmt_freed_row {
    struct fmt_lob lob;
    uint64_t write_gen;
    uint64_t start_page;
    uint64_t n_pages;
    uint8_t kind;
};

/* range_end is every byte before the trailing horizon, borrowed. */
struct fmt_drain_row {
    cn_slice range_end;
    uint64_t horizon;
};

struct fmt_vec_owner_row {
    uint64_t cluster;
    uint64_t vec;
};

/* KS_FT_POST value up to its tf delta-coded positions, which the caller reads with base_rd_leb128. */
struct fmt_posting_head {
    uint64_t tf;
    uint64_t doc_tokens;
};

/* KS_FT_DOC value after its leading owner value. */
struct fmt_ft_doc_tail {
    uint64_t prop;
    uint64_t token_count;
};

/* KS_VEC_CENT value after its leading vector value. */
struct fmt_vec_cent_tail {
    uint64_t member_count;
    uint8_t flags;
};

/* Streaming number-key encoder state. */
struct fmt_numkey {
    uint8_t complement_mask;
    bool finished;
    bool has_digits;
};

/* Fields a record type does not carry stay zero. key is borrowed; a PUT's value_len value bytes follow the head. */
struct fmt_log_record {
    cn_slice key;
    uint64_t value_len;
    uint64_t txn_id;
    uint64_t nonce;
    uint64_t csn;
    uint64_t n_changes;
    uint64_t graph;
    uint64_t next;
    int64_t delta;
    uint32_t txn_crc;
    uint16_t seq;
    uint8_t type;
};

/* What precedes a value's variable body: fixed is a fixed-size body (borrowed), count a LEB128 length or item count,
 * byte_len the LEB128 byte length of a list, set or map. */
struct fmt_value_head {
    cn_slice fixed;
    uint64_t count;
    uint64_t byte_len;
    uint8_t tag;
};

/* key and summary are borrowed from the page. */
struct fmt_inner_cell {
    fmt_pref child;
    uint64_t rows;
    cn_slice key;
    cn_slice summary;
};

/* key is the suffix after the page's shared prefix; key and value are borrowed from the page. */
struct fmt_leaf_cell {
    cn_slice key;
    cn_slice value;
    bool value_is_lob;
};

/* Streaming SipHash-2-4-128 of one long key component. */
struct fmt_hash_state {
    base_siphash sip;
    bool started;
};

/* Pure functions. Any thread. Every pointer is borrowed for the call. */
[[nodiscard]] cn_status fmt_prologue_check(base_cursor input, struct fmt_prologue *out);
/* Two valid prologues of one file must agree on db_id, page_size and format_major. */
bool fmt_prologues_agree(const struct fmt_prologue *slot_a, const struct fmt_prologue *slot_b);
/* input holds one slot; checks both CRCs, version, features and that references lie inside file_size. */
[[nodiscard]] cn_status fmt_root_decode(base_cursor input, uint64_t file_size, struct fmt_root *out,
                                        struct base_error *err);
/* false, rec then undefined, for a root its decoder would refuse whatever the file size. */
[[nodiscard]] bool fmt_root_encode(const struct fmt_root *root, uint8_t rec[FMT_ROOT_BYTES]);
/* Decode errors name the failed rule in err (may be nullptr); the caller sets its position to the page id or block. */
[[nodiscard]] cn_status fmt_page_check(const uint8_t *page, uint32_t page_size, uint32_t db_seed,
                                       struct fmt_page_hdr *out, struct base_error *err);
/* Writes the crc last. */
void fmt_page_seal(uint8_t *page, uint32_t page_size, uint32_t db_seed);
[[nodiscard]] cn_status fmt_log_block_check(const uint8_t *block, uint32_t page_size, uint32_t seed,
                                            struct fmt_log_hdr *out, struct base_error *err);
void fmt_log_block_seal(uint8_t *block, uint32_t page_size, uint32_t seed);
/* 0 for a record no batch can hold: an unknown type, a key outside 2 to 512 bytes, a PUT value of 0 bytes, or a
 * record above FMT_BATCH_PAYLOAD_MAX bytes. val_len counts only for PUT. */
uint64_t fmt_log_record_size(uint8_t type, uint64_t key_len, uint64_t val_len);
uint32_t fmt_batch_blocks_max(uint32_t log_blocks);
uint64_t fmt_batch_payload_max(uint32_t page_size, uint32_t log_blocks);
/* input spans exactly the block and n_rows is its n, both from the page directory. out borrows value bytes from the
 * page under input; only its first n_rows rows are set. CN_ERR_CORRUPT_PAGE on any broken rule, including a keyspace
 * without packed leaves, arity, key_cols or has_value other than its payload row's, a byte after the block's last part
 * and bytes the encoder would not write. */
[[nodiscard]] cn_status fmt_packed_block_decode(base_cursor input, uint16_t keyspace, uint32_t n_rows, uint8_t arity,
                                                uint8_t key_cols, bool has_value, struct fmt_block *out,
                                                struct base_error *err);
/* Writes each column and the value vector in its smallest encoding, the lower number on a tie; the vector only in the
 * encodings and with the tags that the keyspace's payload row names, a large-value reference by its content's tag.
 * CN_ERR_INTERNAL on an invalid block or value, a keyspace, arity, key_cols or has_value its row does not allow, a value
 * no allowed encoding holds, two rows naming one large value, or a short dst. */
[[nodiscard]] cn_status fmt_packed_block_encode(const struct fmt_block *block, uint8_t *dst, uint32_t cap,
                                                uint32_t *len);
/* Writes the class byte, then for NEGATIVE and POSITIVE the base-100 exponent; the other classes take no digits. */
[[nodiscard]] cn_status fmt_key_number_begin(struct fmt_numkey *state, enum fmt_number_class number_class,
                                             bool exp_negative, uint64_t exp_abs, uint8_t *dst, uint32_t cap,
                                             uint32_t *len);
[[nodiscard]] cn_status fmt_key_number_digits(struct fmt_numkey *state, const uint8_t *base100, uint32_t n, bool last,
                                              uint8_t *dst, uint32_t cap, uint32_t *len);
[[nodiscard]] cn_status fmt_key_cut(cn_slice head400, const uint8_t hash[FMT_KEY_HASH_BYTES], bool with_disamb,
                                    uint32_t disamb, uint8_t *dst, uint32_t cap, uint32_t *len);
/* Sub-structure codecs: false on a short buffer or a broken rule, cursor then unchanged; the caller reports the
 * CN_ERR_CORRUPT_* of its context. Decoders borrow from input. */
[[nodiscard]] bool fmt_pref_encode(const fmt_pref *pref, base_wcursor *out);
[[nodiscard]] bool fmt_pref_decode(base_cursor *input, fmt_pref *out);
[[nodiscard]] bool fmt_lob_encode(const struct fmt_lob *lob, base_wcursor *out);
[[nodiscard]] bool fmt_lob_decode(base_cursor *input, struct fmt_lob *out);
[[nodiscard]] bool fmt_tree_ref_encode(const struct fmt_tree_ref *ref, base_wcursor *out);
[[nodiscard]] bool fmt_tree_ref_decode(base_cursor *input, struct fmt_tree_ref *out);
/* crc is written as given; fmt_page_seal and fmt_log_block_seal stamp it. */
[[nodiscard]] bool fmt_page_hdr_encode(const struct fmt_page_hdr *hdr, base_wcursor *out);
[[nodiscard]] bool fmt_log_hdr_encode(const struct fmt_log_hdr *hdr, base_wcursor *out);
/* A PUT's encoding stops after value_len; the caller writes or reads the value bytes. */
[[nodiscard]] bool fmt_log_record_encode(const struct fmt_log_record *record, base_wcursor *out);
[[nodiscard]] bool fmt_log_record_decode(base_cursor *input, struct fmt_log_record *out);
/* Value head layout per tag: the fixed body length in the low byte, then flags for what follows it. */
enum : uint16_t { FMT_HEAD_FIXED_MASK = 0xFF, FMT_HEAD_KNOWN = 0x100, FMT_HEAD_COUNT = 0x200, FMT_HEAD_BYTE_LEN = 0x400 };
uint16_t fmt_value_head_layout(uint8_t tag);
/* Leaves the cursor at the first byte of the variable body. */
[[nodiscard]] bool fmt_value_head_encode(const struct fmt_value_head *head, base_wcursor *out);
[[nodiscard]] bool fmt_value_head_decode(base_cursor *input, struct fmt_value_head *out);
[[nodiscard]] bool fmt_inner_cell_encode(const struct fmt_inner_cell *cell, base_wcursor *out);
[[nodiscard]] bool fmt_inner_cell_decode(base_cursor *input, struct fmt_inner_cell *out);
[[nodiscard]] bool fmt_leaf_cell_encode(const struct fmt_leaf_cell *cell, base_wcursor *out);
[[nodiscard]] bool fmt_leaf_cell_decode(base_cursor *input, struct fmt_leaf_cell *out);
[[nodiscard]] bool fmt_sm_leaf_hdr_encode(const struct fmt_sm_leaf_hdr *hdr, base_wcursor *out);
[[nodiscard]] bool fmt_sm_leaf_hdr_decode(base_cursor *input, struct fmt_sm_leaf_hdr *out);
enum fmt_ks_class : uint8_t { FMT_KS_CLASS_D = 1, FMT_KS_CLASS_DICT, FMT_KS_CLASS_M };
enum fmt_ks_summary : uint8_t { FMT_KS_SUMMARY_NONE, FMT_KS_SUMMARY_VALUE, FMT_KS_SUMMARY_SIGNATURE };
/* leaf_kind: the base tree's leaf page type. arity, key_cols, has_value: the packed shape, 0 for slotted leaves.
 * summary_col: the packed column of kind 4. */
struct fmt_keyspace_info { uint16_t tag; uint8_t ks_class; bool merge_sum; bool per_index; uint8_t leaf_kind;
    uint8_t arity; uint8_t key_cols; bool has_value; uint8_t summary; uint8_t summary_col; };
const struct fmt_keyspace_info *fmt_keyspace(uint16_t tag); /* nullptr for a tag outside the registry */
enum : uint8_t { CAT_GRAPHQL_SCHEMA = 8 };
enum fmt_name_kind : uint8_t { FMT_NAME_LABEL = 1, FMT_NAME_RTYPE, FMT_NAME_PROPERTY, FMT_NAME_GRAPH, FMT_NAME_LABEL_SET, FMT_NAME_PROP_SET, FMT_NAME_SCHEMA };
[[nodiscard]] bool fmt_sm_index_entry_encode(const struct fmt_sm_index_entry *entry, base_wcursor *out);
[[nodiscard]] bool fmt_sm_index_entry_decode(base_cursor *input, struct fmt_sm_index_entry *out);
[[nodiscard]] bool fmt_summary_encode(const struct fmt_summary *summary, base_wcursor *out);
[[nodiscard]] bool fmt_summary_decode(base_cursor *input, struct fmt_summary *out);
[[nodiscard]] bool fmt_node_row_encode(const struct fmt_node_row *row, base_wcursor *out);
[[nodiscard]] bool fmt_node_row_decode(base_cursor *input, struct fmt_node_row *out);
[[nodiscard]] bool fmt_graphs_row_encode(const struct fmt_graphs_row *row, base_wcursor *out);
[[nodiscard]] bool fmt_graphs_row_decode(base_cursor *input, struct fmt_graphs_row *out);
[[nodiscard]] bool fmt_status_row_encode(const struct fmt_status_row *row, base_wcursor *out);
[[nodiscard]] bool fmt_status_row_decode(base_cursor *input, struct fmt_status_row *out);
[[nodiscard]] bool fmt_freed_row_encode(const struct fmt_freed_row *row, base_wcursor *out);
[[nodiscard]] bool fmt_freed_row_decode(base_cursor *input, struct fmt_freed_row *out);
/* Decoding takes the whole value as input. */
[[nodiscard]] bool fmt_drain_row_encode(const struct fmt_drain_row *row, base_wcursor *out);
[[nodiscard]] bool fmt_drain_row_decode(base_cursor *input, struct fmt_drain_row *out);
[[nodiscard]] bool fmt_vec_owner_row_encode(const struct fmt_vec_owner_row *row, base_wcursor *out);
[[nodiscard]] bool fmt_vec_owner_row_decode(base_cursor *input, struct fmt_vec_owner_row *out);
[[nodiscard]] bool fmt_posting_head_encode(const struct fmt_posting_head *head, base_wcursor *out);
[[nodiscard]] bool fmt_posting_head_decode(base_cursor *input, struct fmt_posting_head *out);
[[nodiscard]] bool fmt_ft_doc_tail_encode(const struct fmt_ft_doc_tail *tail, base_wcursor *out);
[[nodiscard]] bool fmt_ft_doc_tail_decode(base_cursor *input, struct fmt_ft_doc_tail *out);
[[nodiscard]] bool fmt_vec_cent_tail_encode(const struct fmt_vec_cent_tail *tail, base_wcursor *out);
[[nodiscard]] bool fmt_vec_cent_tail_decode(base_cursor *input, struct fmt_vec_cent_tail *out);
/* Replaced in unit tests to force collisions; out is written when last is true. */
extern void (*fmt_key_hash)(const uint8_t key16[16], struct fmt_hash_state *state, cn_slice bytes, bool last,
                            uint8_t out[16]);
```

## Data structures

| Decoded in-memory form, plain data in caller memory | Size |
|---|---|
| `fmt_pref` | 16 bytes |
| `fmt_lob` | 32 bytes |
| `fmt_tree_ref` | 40 bytes |
| `fmt_page_hdr` | 32 bytes |
| `fmt_log_hdr` | 40 bytes |
| `fmt_root` | 1,056 bytes |
| `fmt_prologue` | 64 bytes, the prologue table |
| `fmt_durable_pin` | 104 bytes |
| `fmt_value_ref` | 32 bytes: `body` (`cn_slice`, the value-encoding body borrowed from the page for `VAR`, `DICT` and `FIXED`), `scalar u64` (the `INT_FOR` integer or the `F64_RAW` bits when `body` is empty), `tag u8` (`BOOL_BITS` is the tag alone) |
| `fmt_block` (one decoded packed block) | `n_rows`, `keyspace`, `arity`, `key_cols`, `has_value` (16 bytes with padding), 6 × 128 × 8 bytes of columns, 128 value references: 10,256 bytes, inside the caller's slab |
| `fmt_log_record` | 88 bytes: the fields of every record type, zero where a type has none; `key` borrowed, `value_len` for a `PUT` |
| `fmt_value_head` | 40 bytes: `fixed`, `count`, `byte_len`, `tag` (value head table) |
| `fmt_inner_cell` | 56 bytes: `child`, `rows`, `key`, `summary`, both borrowed |
| `fmt_sm_leaf_hdr` | `free_count`, `first_free`; 32 bytes on disk after the page header, the last 24 reserved zero |
| `fmt_sm_index_entry` | 24 bytes: `child`, `free_hint`; 18 on disk |
| `fmt_keyspace_info` | 12 bytes, one constant row per keyspace |
| `fmt_summary` | `kind`, `type_mask`, `min`, `max`, `has_nan`, `sig`; on disk 1 (kind 0), 19 (kinds 1 and 3), 20 (kind 2) or 9 (kind 4) bytes |
| `fmt_leaf_cell` | 40 bytes: `key` (suffix after the shared prefix), `value`, `value_is_lob` (bit 15 of `val_len`) |

## Invariants

1. A decoder reads no byte past the end pointer it was given and derives no allocation size from an unchecked field.
2. For every structure in this file, encoding and then decoding returns the input bit for bit.
3. A reference (`fmt_pref`) names where a page is and exactly which image of it is expected.
4. If either slot's valid prologue has an unknown `format_major` or unknown `feature_incompat` bits, the open fails and no byte of the file is written.
5. Equal logical values in one comparison mode have equal key bytes, and key byte order equals the mode's sort order, with two exceptions. Inside a cut group, callers recheck. In `CMP_SPARQL_VALUE`, XPath equality promotes an integer or decimal compared with a double to double while the keys stay exact, so SPARQL `=` and `IN` use `val_equal`, never keys.
6. Every keyspace tag, sequence id, record type and size formula used anywhere in the architecture is defined in this file.

## Memory and spill

None: this module owns no memory. Number keys and hashes of long components are produced by streaming calls, so a decimal or string of any length is encoded with a fixed buffer.

## Failure modes

Every decode error maps to one of `CN_ERR_CORRUPT_ROOT`, `CN_ERR_CORRUPT_PAGE`, `CN_ERR_CORRUPT_LOG`, `CN_ERR_FORMAT_VERSION`, `CN_ERR_FORMAT_FEATURE`, each with the page id or block number and the name of the failed rule. `fmt_root_decode`, `fmt_page_check`, `fmt_log_block_check` and `fmt_packed_block_decode` write the rule into the caller's `base_error` (for example `page: free_off outside the page body`); the caller sets its position to the page id or block number. A sub-structure codec returns `false`, and its caller names the structure.

## Tests

- `u_fmt_roundtrip`: one case per structure, with generated inputs including every boundary width (0, 1, 63, 64 bits), empty and full pages; one case per row of the packed payload table, where the block that `bt` writes and the block that `fmt` encodes from the same rows are byte-identical; `KS_STATUS` values with and without `OUTCOME_ONLY`; `SEQ` records at `next = 2^64 − 1`; `KS_FREED` rows of both kinds.
- `z_fmt_root`, `z_fmt_page`, `z_fmt_log_block`, `z_fmt_packed_block`, `z_fmt_value`, `z_fmt_key`: libFuzzer targets in `tests/unit/fmt/fuzz`, built when the CMake option `CN_FUZZ` is on (the default in `asan` builds); `ctest` runs each for 200,000 inputs from a fresh copy of its valid seeds in `tests/unit/fmt/fuzz/seeds` (root records, inner, leaf and space-map pages, log blocks, packed blocks of every keyspace with packed leaves and every column and value vector encoding, value heads, rows and cells, and number keys), so the inputs reach the rules behind a valid structure. Inputs with an odd first byte get their checksums recomputed, so the rules behind them are reached. `z_fmt_packed_block` reads the row count and an index into the table of packed keyspaces from its first two bytes, and takes `arity`, `key_cols` and the value vector from that table. A packed block that decodes must be exactly the bytes the encoder writes for its rows, and every other structure that decodes, a summary of unknown kind included, must encode back to the bytes it was read from.
- `u_fmt_key_order`: `tests/unit/fmt/number_keys.py` ranks 2,700 numbers with Python's `decimal` (decimals of 1 to 120 digits with exponents up to ±9 × 10^17, integers next to 2^53 and the int64 ends, doubles as their exact expansions, the infinities and NaN) into `number_keys.inc`; every neighbour pair and one million random pairs order their keys as the ranks do. fmt owns the number mode only; strings, temporals and lists are encoded by `val` and tested there.
- `u_fmt_key_numeric_identity`: from C doubles and decimal text: `1`, `1.0`, decimal `1.00` give one key; `-0.0`, `0.0` and decimal `-0.00` the zero class; the doubles 2^53 − 1, 2^53 and 2^53 + 2 equal their integers and 2^53 + 1 lies between them; the ends of the int64 range against the double 2^63; the double 0.1 above the decimal 0.1.
- `u_fmt_key_big_exponent`: `10^70000`, `10^-70000`, their negatives, and a decimal with 100,000 digits are ordered against their neighbours.
- `u_fmt_key_cut_collision`: with `fmt_key_hash` replaced by a constant, two different long values coexist in each keyspace of the cut-key table (`KS_KEY`, `KS_FKEY`, `KS_USERID`, `KS_TERM2ID`, `KS_FT_TERM`, `KS_NAMES`). Their cut keys share every cut byte and differ in the owner or the disambiguator. The streamed equality lookup reads full values from trees, so the tree layer tests it.
- `u_fmt_root_bootstrap`: slot A torn, with 4,096-byte and 16,384-byte sectors: slot B is found at byte 262,144 and used; two valid slots with different `db_id`, and prologues with different `page_size` or `format_major`, do not agree.
- `u_fmt_version_refuse`: beside a valid current slot, a newer slot has a valid prologue with `format_major + 1` or an unknown `feature_incompat` bit, and a body that is not valid. The newer slot is refused with `CN_ERR_FORMAT_VERSION`, not as corrupt, and the current slot still decodes.
- `u_fmt_ids_past_2_32`: page ids, node ids, catalog ids (labels, relationship types, property keys, graph instances, indexes, constraints), label-set and property-set ids, Gremlin ordinals, statistic subjects, freed run starts, staging owners, decimal scales, counts, offsets and generations above 2^32 in every structure.
- `u_fmt_bit_exact_choice`: a block whose smallest encoding would lose a bit pattern (−0.0, NaN payloads, integer minimum) is encoded with the next one.
- `u_fmt_log_sizes`: `fmt_log_record_size` equals the encoder's output length for every record type up to the largest key and value, and is 0, without trapping, for a record that no batch can hold. A transaction of exactly `BATCH_PAYLOAD_MAX` bytes fits in one batch, while one byte more does not. A delta cell with a 1,000-byte value and a 524-byte key is exactly `CELL_MAX`.
- `u_fmt_truncation`: every prefix of a valid encoding is refused with the cursor unmoved, and every short output buffer fails.
- `u_fmt_codec_layout`: every encoded structure has the byte layout that its size constants state.
- `u_fmt_codec_rules`: encoded or decoded values that break a size, tag or range rule are refused. Each tree reference rule, the leaf-cell key bound and the inner-cell key and summary bounds are reached alone, with every byte present.
- `u_fmt_field_rules`: the encoder and the decoder both check the following fields and refuse bad ones: a large value's length, root page, depth, content tag and pad, a `KS_FREED` large value deeper than its length needs (accepted up to depth 7), a tree reference's pad, a large-value cell length, a decimal's sign and scale, sequence ids, key and `PUT` value lengths, `KS_GRAPHS`, `KS_STATUS` and `KS_VEC_CENT` flag bits, summary `type_mask` bits, an inner-cell `sum_len` other than its summary's size, a `0x1A` value head with a bad large value or one below 1,000 bytes, a `KS_DRAIN` range end above 524 bytes, an `SM_LEAF` count or `first_free` above 32,256, an `SM_INDEX` free hint above 32,256 or beside no child, tree references with a bad `leaf_kind`, `height`, `flags` or columns, and freed runs that break their rule (in the slot and log area, or past the largest file).
- `u_fmt_keyspace`: every row that `fmt_keyspace` returns follows the keyspace table: class M exactly from `0x8000` on, the dictionary keyspaces, the per-index keyspaces, `MERGE_SUM` only in `KS_STATDELTA` and `KS_FT_STAT`, the packed shapes and the summaries. A tag outside the table gives `nullptr`.
- `u_fmt_header`: the wire-format constants agree with each other, and the number class order holds.
- `u_fmt_key_hash`: the streamed key hash equals the SipHash of the whole component for every piece size, and one state hashes one component after another.
- `u_fmt_key_number_misuse`: the number-key encoder refuses bad classes, bad buffers and digit calls made in the wrong order.
- `u_fmt_roundtrip_packed`: packed leaf blocks round trip for every keyspace shape, and the chosen encoding is the expected one.
- `u_fmt_packed_columns`: each column encoding is chosen for its data and round trips at every width from 1 to 64, at row counts that put entries both where 8 bytes of the packed array follow them and in its last bytes.
- `u_fmt_packed_corrupt`: truncated, malformed and inconsistent packed blocks fail with a corrupt-page error naming the broken rule; each memory guard (a width above 64 with all its bytes present, an RLE run past the rows, a `DICT` code past the dictionary) is reached alone.
- `u_fmt_packed_canonical`: blocks that decode to valid rows in a form the writer would not produce (`FOR` or `RLE` where `CONST` applies, a base above the minimum, an over-wide width, a split run, `VAR` where `BOOL_BITS` applies, duplicate or unused `DICT` entries, codes out of first-use order, an `INT_FOR` minimum or width other than the writer's at the same size) and entries that are not value encodings (null, unbound, bad decimals, a list with more items than bytes, a map with no items in 3 bytes, a string, list, decimal, vector, RDF literal or property with one byte after its last part, a string, IRI, lexical form or language tag that is not UTF-8, and an RDF direction above 2 or without a language tag) are refused with the rule named; the writer's own forms of the same rows decode.
- `u_fmt_packed_one_form`: over blocks that between them take every column encoding, every single-byte change of the encoded block is refused or decodes to rows whose encoding is exactly the changed bytes. A column body is the writer's when it has the encoding and size the writer picks for the decoded column and, for `FOR` and `DFOR`, the writer's base and width; the test fails when either part of the check is dropped.
- `fmt_packed_block_decode_again` reads bytes that `fmt_packed_block_decode` already accepted and that have not changed since, without the canonical-form checks; `u_bt_block_checked_once` (05-tree.md) covers it. With a numeric view requested, it returns the packed integer offsets or raw float bytes in place of individual value references. The caller borrows those bytes for the same lifetime as the value bodies.
- `u_fmt_packed_payload_forms`: `KS_STATDELTA` and `KS_FT_STAT` keep `FIXED` `MERGE_SUM` pairs, which every other keyspace refuses; `KS_FT_POST` and `KS_FT_DOC` keep `VAR` bytes values and `KS_ID2TERM` keeps `VAR` or `DICT` of IRIs, blank nodes and RDF literals where another encoding would be smaller; a large-value reference passes where its content's tag does; the encoder refuses another tag, and the decoder refuses another encoding or tag with the rule named; a value vector in `KS_NODE`, none in `KS_NPROP`, an `arity` or `key_cols` other than the keyspace's, and a keyspace without packed leaves are refused; a large-value reference below 1,000 bytes or at page 0 (whose head alone round trips, as a temp one), with a byte after it, or named by two rows (also through one `DICT` entry) is refused; property entries follow their rules.
- `u_fmt_page_check`: a page passes its checksum and type check, and a wrong seed, a reserved type, a non-zero `flags`, a `level` its type does not allow or a `free_off` outside 32 to `PS` fails with its rule named; the header encoder refuses each of these headers and writes the bytes of a valid one.
- `u_fmt_log_block_check`: a log block seals and checks, and a wrong seed, bad header field or nonzero trailing byte fails with its rule named; the header encoder refuses each bad header and writes the bytes of a valid one.
- `u_fmt_root_decode`: a root record round trips, and a short record is refused.
- `u_fmt_creation_record`: the creation record checks as one and never as a root prologue; a short record, any changed bit and a root record fail its check.
- `u_fmt_root_bounds`: for `generation`, `epoch`, `catalog_version`, `log_epoch`, `ckpt_csn` and `txn_id_bound`, the largest allowed value decodes and one more is `CN_ERR_CORRUPT_ROOT` with its rule named.
- `u_fmt_root_rules`: each broken root rule is refused by the decoder with its own error code and by the encoder, including references into the slot and log area, a non-zero reserved or pad byte (`sm_height` and `n_pins` pads, tree reference pads), `file_pages` past the largest file, a pin past `n_pins` that is not zero, a `writer_version` with a byte outside printable ASCII or after its zero padding, and a non-zero slot byte after the record; the largest file and a 32-character `writer_version` are accepted.
- `u_fmt_string_code`: the dictionary code of a string in a packed column, for a short, an empty and a 128-byte string, and none for a string the block lacks.

## Lessons applied

8 (checksum and bound every record), 11 and 12 (64-bit, untrusted lengths), 16 (encodings only after a bit-exact check), 35 (version the format).

## Open experiments

| Experiment | Decision rule | Default |
|---|---|---|
| X6 page size | One size wins if no key workload is more than 10% slower than the best. A tie goes to the smaller size | 4,096 (lowest hop p99 at 32 MiB) |
| X7b column encodings (`PFOR`, Elias-Fano, Stream VByte) | Add one only if whole-database size drops by at least 10% and no weighted read is more than 5% slower | `CONST`, `FOR`, `DFOR`, `RLE` |
| X9 value encodings (`ALP`, `FSST`, compressed large values) | Same rule as X7b, per encoding | Encodings 1–6 |
| X1 checksum speed | Use the CPU's CRC32C instruction through one function pointer set at start if it is at least 2x the table version on that target | The instruction, 21x the table version on Windows x64. It is chosen at compile time, because every build targets x86-64-v2 or ARMv8.1 with CRC; the table remains for other targets |
| X4 log size | Smallest default at which the commit p99 target of X4 holds across checkpoints | 8 MiB |
