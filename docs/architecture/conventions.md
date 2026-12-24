# Conventions

## Language and compiler

- The language is C23, compiled with Clang 23 (`-std=c23`) on every target, with the headers and libraries of the target OS. MSVC and GCC are not build targets. Public headers also compile as C11 and as C++17, which the build checks.
- Used features of C23: `nullptr` and keywords `bool`/`true`/`false`, `static_assert`, `constexpr` objects, `typeof` (only in the macros of `base/`), `[[nodiscard]]`, `[[maybe_unused]]`, `[[fallthrough]]`, `<stdckdint.h>`, enums with a fixed underlying type (only in memory), `#embed` (time-zone table, Unicode tables).
- Not used: `_BitInt`, `<threads.h>`, `<stdbit.h>`, VLAs, `alloca`, `setjmp`/`longjmp`, `goto` into a scope, bit-fields in any struct that reaches disk or the ABI, `long`, `long double`, `<locale.h>` state, `errno` as an interface, and thread-local storage outside `os/`.
- Atomics: `<stdatomic.h>` with `uint32_t` and `uint64_t` only, also for flags and hint bits, which share a 32-bit word. `static_assert(ATOMIC_LLONG_LOCK_FREE == 2)`. Every atomic access names its memory order. A field that two threads can write at once is atomic, and no plain store races with another access.
- A feature that any target lacks is not used on any target.

## Build flags

- All builds: `-std=c23 -Wall -Wextra -Wpedantic -Werror -Wconversion -Wsign-conversion -Wshadow -Wstrict-prototypes -Wmissing-prototypes -Wvla -Wframe-larger-than=4096 -fno-strict-aliasing -fno-common -fvisibility=hidden -fstack-usage`.
- Release: `-O2 -fstack-protector-strong -fPIC -ftrivial-auto-var-init=zero -D_FORTIFY_SOURCE=2` (where the libc supports it), Control Flow Guard on Windows (`-Xclang -cfguard`, linked with `/guard:cf`), `-fcf-protection=full` on x64 Linux, `-mbranch-protection=standard` on ARM64, and full RELRO and `-z noexecstack` on ELF. Trap-mode UBSan (`-fsanitize=signed-integer-overflow,bounds,shift -fsanitize-trap`) stays on in every module. Each module that reads the bytes of a file, a statement or a host also has `pointer-overflow` (`cn_trap_ubsan(<module> DECODER)`), except the unpacking loops of `fmt_packed.c`, whose arrays are measured first.
- Sanitizer builds: ASan+UBSan and libFuzzer+ASan. They poison freed arena chunks and add 16-byte redzones between chunks.
- `-DCN_PROFILE=ON` adds `-g -fno-omit-frame-pointer` to the release flags, for a sampling profiler. It is never the shipped build.
- `opt` files are built with `-ffp-contract=off`, so cost arithmetic gives one plan on every platform (14-optimizer.md, Determinism).
- The exact flags per target live in one file, `build/flags.cmake`. No other file sets a flag.

## Names

- Public API: `cn_` functions, `cn_` types and `CN_` constants, in one header, `constellation.h`, plus `constellation_arrow.h` (trusted callers only).
- Internal: `<module>_<noun>_<verb>` for functions (`os_mutex_lock`), `<module>_<noun>` for types (`buf_frame`), `<MODULE>_<NAME>` for constants. Module prefixes: `base os mem sch buf fmt sm bt tmp sort pc val lob log txn ckpt store exec plan opt lang alg fts vec ld io api cli`.
- There is one module per directory under `src/`. The only public header of a module is `src/<module>/<module>.h`. Other headers in the directory are private to it.
- A module includes only the public headers of modules below it in the layer list of 00-overview.md. The build checks this with an include lint.
- File-scope functions are `static`. No global mutable variable exists outside `os/os_runtime.c` (the process-wide runtime pointer and the fork pid), with two exceptions. The first is the test hooks a subsystem file names (`fmt_key_hash`), which only unit tests reassign. The second is `os_sim`, the test double of `os`, whose simulated machine is one global with a thread-local slot per thread. `os_sim` runs on Windows only.

## Types and sizes

- Integers: `uint8_t`…`uint64_t`, `int32_t`, `int64_t`, `size_t` only for in-memory byte counts. Every id, count, offset and length that can exceed 2^32 is `uint64_t`: node ids, term ids, catalog ids (labels, relationship types, property keys, graph instances, indexes), transaction ids, commit numbers, page ids, file offsets, row counts, value lengths, degrees.
- Any addition, multiplication or subtraction on a length, count or offset that is read from a file, an import, the API or a query uses `ckd_add`, `ckd_mul` and `ckd_sub` and checks the result. Narrowing conversions use `base_narrow_u32(uint64_t, uint32_t *)`, which returns false when the value does not fit.
- On-disk and ABI structs are never cast from bytes. Decoders use `base_rd_u16le`, `base_rd_u32le`, `base_rd_u64le`, `base_rd_u64be` on a `base_cursor {const uint8_t *p, *end;}` and return an error when fewer bytes remain than needed. Encoders use the matching `base_wr_` functions and write every padding byte as zero.
- `cn_slice {const uint8_t *ptr; uint64_t len;}` passes borrowed bytes whose length is bounded by a stated constant. They are a key (at most 512 bytes, or 520 for a sorter key: a 480-byte prefix and a 40-byte reference), an inline value (at most 1,000 bytes), one chunk of a stream (at most one slab), a statement path (at most 32,767 bytes, refused above that at bind time), or host memory at the public API, which the engine reads in place and never copies whole.

## Values at interfaces

- Every value that can come from a user, a file or the database (statement text, names and identifiers, literals, parameters, map keys, paths, search queries, documents, vectors) crosses every interface as a stream, a paged reference or a large-value handle, never as one contiguous buffer above a slab.
- Streams: `base_src` for bytes read by position, `val_reader` and `val_builder` for values, `tmp_stream`, `io_source` and `io_sink`. Paged references: `plan_ref` into the compile arena. Handles: a `val_ref` holding a `lob_loc` (the on-disk `fmt_lob` bound to its file slot and lease, 05-tree.md), and `cn_lob`, `cn_value_reader` and `cn_value_writer` at the public API.
- `base_src` is the one borrowed byte source: `struct base_src { uint64_t len; cn_status (*read_at)(const struct base_src *src, uint64_t off, uint8_t *dst, uint32_t cap, uint32_t *n); void *ctx; }`. `base_src_slice` wraps a bounded `cn_slice` or host memory. `val_src_open` (06-model.md) wraps any value, inline or large, in temp or in the database. A callee reads it in pieces of at most one slab, and compares or hashes it by streaming.
- A function with an argument that can break this rule is not accepted, and neither is a contiguous allocation above a slab.

## Errors

- Every fallible function returns `cn_status` (a `uint32_t` code, 0 = `CN_OK`) and is `[[nodiscard]]`. Results come back through out-parameters, which are set to a null or zero value on entry. Readers and writers over a byte cursor (`base_rd_*`, `fmt_*_decode`, `fmt_*_encode`) return `bool` instead, and on false leave the cursor unchanged. Their caller turns false into the `CN_ERR_CORRUPT_*` or `CN_ERR_INTERNAL` code of its context.
- Error detail goes into the caller's `struct base_error` (792 bytes: code, detail, OS error, phase, position, token, language code, message, and the diagnostics block of 13-parser-binder.md), which the public API copies into its opaque `cn_error`. There is no global or thread-local error state. Filling the struct never allocates.
- Errors propagate with `CN_TRY(expr)`, which returns the status if it is not `CN_OK`. Cleanup uses one `cleanup:` label at the end of the function. There is no other `goto`.
- `CN_PENDING` is not an error. It is returned only by `exec` operators at a morsel boundary and by host-facing waits.
- `CN_WAIT` is not an error. The callee has armed the task's wait descriptor (09-scheduler.md), and the turn ends with `SCH_WAIT`. It never reaches the host.
- A failed database or log write or sync sets the engine's halted flag once (08-log-recovery.md). After that, every write path returns `CN_ERR_IO_HALTED`.
- Assertions: `CN_ASSERT(cond)` documents an internal invariant and compiles to a trap in every build. It never checks input: untrusted input is validated and returns an error.

## Ownership

- Every byte comes from `mem_` (01-memory.md). `malloc`, `calloc`, `realloc`, `free`, `strdup`, `aligned_alloc`, `HeapAlloc`, `VirtualAlloc` and `mmap` are called only in `os/os_mem.c`. A link-time lint fails the build if any other object file references them.
- A function that returns memory names its release function in its header comment. Each `xxx_open`/`xxx_init` has exactly one `xxx_close`/`xxx_deinit`, which is safe on a zeroed or half-built object.
- Borrowed pointers into a page are valid only while the page is fixed. No pointer into a buffer frame is stored across a morsel boundary.
- Structs passed across modules are either opaque (pointer only) or plain data with documented field ownership. Reference counts are `uint32_t` atomics and are used only for API handle slots and views.

## Forbidden

- Allocation that is not reserved first, and any allocation path exempt from the budget.
- Recursion whose depth is not bounded by a constant: depth that follows the input uses an explicit stack in charged memory. `tools/stackcheck.py` lists the few functions that call themselves, each with its bound.
- A contiguous allocation larger than one slab (64 KiB).
- Unchecked lengths, counts, offsets, nesting depths or ids from files, imports, queries or the API.
- Blocking while holding a latch, except a blocking acquire of a higher-ranked latch (09-scheduler.md lists the ranks). Waiting for I/O, memory, a host thread or a transaction while holding any latch.
- Threads, timers, or signal handlers created outside `os/`. OS calls outside `os/` (an import lint specifies allowed OS symbols for each object file).
- File mapping calls (`mmap` with a file descriptor, `CreateFileMapping`, `MapViewOfFile`).
- Network calls, `dlopen`/`LoadLibrary` after runtime initialization, `system`, `exec*`, `popen`, and environment reads outside `os/`.
- `printf`-family functions with non-literal format, `strcpy`/`strcat`/`sprintf`/`gets`/`strtok`/`atoi`/`rand`.
- Fixed limits that are not in the limits table of 00-overview.md. Each limit there has an error code and a test.
- Floating-point reductions whose order depends on thread count or RAM (10-operators.md gives the fixed order).
- Hash tables keyed by untrusted bytes without the per-open SipHash-1-3 key.
- Text from the database, an import or a query written to a terminal without escaping (22-cli.md).
- Stubs, `TODO` code paths, disabled tests, and an operator without a spill path.

## Names and tools

- Names say what a thing is: `committed_csn`, not `c`, and `page_count`, not `pc`. Files are named after what they hold. One-letter names are used only for the loop counters `i` and `j`, and `n` only for a count.
- Functions, variables, types and fields are lowercase with underscores. Macros and enum constants are uppercase.
- `build\lint.cmd` must print `OK: lint clean` before a commit. It runs `clang-format` (`.clang-format`), `clang-tidy` over `src`, every finding an error (`.clang-tidy`), and `ruff` for Python (`ruff.toml`). A suppression names the check and gives the reason on the same line.

## Comments

- Density target: about 4% of lines. A comment states a reason the code cannot show, in one line. No comment restates the code, names a ticket, or describes history. No comment names a document (`.md` file, section or row of the architecture), and no file starts with a header block: at most one short line saying what the file holds.
- A public function in `<module>.h` gets one short comment line, only for what its name and types do not show: who owns or releases a pointer, the errors a caller must handle, or a thread rule other than `any thread` (`engine worker only`, `caller holds <latch>`, `single owner`).
- Each on-disk layout appears once, as a table in 04-format.md, and the decoder cites that table by name.
- A shortcut with a known limit is marked `// shortcut: <limit>, <when to upgrade>`.

## Tests in code

- Every new branch, loop, parser or codec comes with its test in the shared harness (24-testing.md). Test ids are `<suite>_<module>_<case>` with suites `u` (unit), `f` (fault), `s` (spill), `m` (model), `z` (fuzz), `c` (conformance), `x` (cross-check against a reference) and `b` (benchmark).
- A test is accepted only after the code it guards has been broken on purpose and the test has failed.

## Commits

- Each commit is one logical change, complete with its tests. It passes the build, `clang-tidy`, the include and symbol lints, and the tests of the modules it touches under ASan+UBSan.
- The subject is one line, `<module>: <what changed>`, of at most 72 characters. The body says why the change was made and names the tests that cover it.
- A commit does not mix format changes and behaviour changes. A commit that changes 04-format.md, a `<module>.h` or `constellation.h` is a commit of its own.

## Reused code

- Code copied or translated from a reference project keeps its license header, is listed in 26-reuse.md and is marked as changed where the license requires it.

## Tests

- `u_base_crc32c`: the CRC-32C matches the check value and a published 32-byte vector, and seeded calls chain.
- `u_base_crc32c_hw_table`: the default CRC-32C equals the table version at every offset and length up to 300 bytes.
- `u_base_cursor_round_trip`: each fixed-width write and each byte write reads back its value, and together they fill the buffer exactly.
- `u_base_cursor_short`: reads and writes that run past the end fail and leave the cursor where it was.
- `u_base_leb128`: LEB128 sizes and round trips hold at the boundary values, and a cut encoding fails.
- `u_base_leb128_reject`: overlong, overflowing and too-long LEB128 encodings are refused.
- `u_base_iri_resolve`: every normal and abnormal example of RFC 3986 section 5.4 resolves as written. So do a merge whose path spans the base and the reference, and an absolute path with dot segments.
- `u_base_narrow`: narrowing to 32 bits succeeds at the maximum and fails one above it.
- `u_base_try`: the try macro returns the first non-OK status and skips the rest.
- `u_base_error_set`: setting an error fills every field, and a null target or message is tolerated.
- `u_base_error_cut`: a message longer than the limit is cut without splitting a two-byte UTF-8 character.
- `u_base_events`: reads return events in order up to the cap. A lapped reader gets the last 910 and counts the rest as lost. A slot still being written stops the read until it is whole. An emitter whose slot is still held by a stalled emitter drops its event without waiting. A null ring emits nothing.
- `u_base_events_threads`: with four emitters and two readers, every event reaches exactly one reader whole or one reader's lost count, and the events of each emitter arrive in order.
- `u_base_siphash_24`: the 64-bit output of SipHash-2-4 matches the reference vectors.
- `u_base_siphash_24_128`: the 128-bit output of SipHash-2-4 matches the reference vectors.
- `u_base_siphash_13`: SipHash-1-3 output matches its reference vectors.
- `u_base_siphash_pieces`: hashing a message split into pieces in any way gives the same result as one call.
- `u_base_src_slice`: a source over a slice returns the bytes requested, a short read at the end, and nothing past it.
- `u_base_utf8`: the UTF-8 check returns where valid text stops, or the start of a truncated last character.
