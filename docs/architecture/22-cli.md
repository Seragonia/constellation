# CLI

## Responsibilities

- One program, `constellation`, that opens a database, runs statements from an argument, a file, standard input or an interactive prompt, and prints results. No UI beyond the terminal.
- Keep the whole process under `--memory`, with the process as the limit scope.
- Never let data reach a terminal as control sequences.

The CLI is a statically linked client of `constellation.h` and contains no engine logic. Imports, exports, indexes, checkpoints, settings, `EXPLAIN` and algorithms are statements, and the CLI sends them like any other.

## Invocation

`constellation [options] DB [STATEMENT]`

| Option | Meaning |
|---|---|
| `-m`, `--memory SIZE` | The limit. The CLI asks for the process claim (`CN_LIMIT_PROCESS`): it sets an OS cap on itself and sizes the arena from what the process already uses. Where no cap can be set (macOS, or a failed platform call) it exits with code 3 and says so, unless `--memory-scope engine` is given (D-LIMITSCOPE). Default 1/4 of RAM. Below the minimum: exit 3 with the minimum in the message |
| `--memory-scope process\|engine` | `process` (default): the process claim under an OS cap. `engine`: the engine bound only (01-memory.md), for platforms without a cap; the CLI prints which one is in force |
| `-t`, `--threads N` | Workers |
| `--temp-dir DIR`, `--temp-limit SIZE` | Spill location and limit |
| `--read-only`, `--create`, `--must-exist` | Open flags |
| `--allow-unverified-fs` | Allow creation where the new name has no verified durability guarantee: on Windows a file system other than NTFS or ReFS, such as FAT, exFAT or a removable drive (02-os.md) |
| `--busy-timeout MS` | Waits for slots, gates and locks; default 30,000, 0 for no wait |
| `--accept-log-loss BLOCK` | Repair a refused open by dropping the log from `BLOCK` on, the block the refused open printed (`CN_OPEN_ACCEPT_LOG_LOSS`, 08-log-recovery.md) |
| `--commit-memory` | Commit all engine memory at start (`CN_OPEN_COMMIT_ARENA`, 01-memory.md), so no later commit can fail; without it memory is committed as it is first used |
| `--image-only` | Read the checkpointed image without replay (`CN_OPEN_IMAGE_ONLY`); implies `--read-only` |
| `--no-history` | Do not read or write the history file |
| `-l`, `--language NAME` | `opencypher` (default), `gql`, `gremlin`, `sparql`, `graphql` |
| `--operation NAME` | The operation a GraphQL document with several runs (`CN_STMT_GRAPHQL_OPERATION`, 20-c-api.md); statements of other languages ignore it |
| `-f`, `--file PATH` | Read statements from a file (read in 64 KiB blocks) |
| `--format NAME` | `table`, `csv`, `tsv`, `json`, `jsonl`. Default: `table` on a terminal, `jsonl` otherwise |
| `--json-typed` | In `json` and `jsonl`, decimals, out-of-range temporal values, NaN and infinities as typed wrappers |
| `-o`, `--output PATH` | Write results to a file through the directory-handle protocol of 23-security.md (staged, renamed on success; an existing file is never replaced) |
| `--param name=type:value` | Repeatable typed parameter parsed by `cn_bind_text`. The types are `int`, `float`, `bool`, `string`, `decimal`, `date`, `datetime`, `uuid`, `json` (a list or map) and `null`. Avoid secrets because process lists show the arguments. |
| `--no-file-access`, `--allow-read DIR`, `--allow-write DIR` | File access for statements. Default: all paths (`CN_FS_ALL`), because the CLI user is the local user. `--no-file-access` sets `CN_FS_NONE` and also disables `.read` and `.output` |
| `--allow-read`, `--allow-write` grants | Each directory is granted with `cn_fs_grant` after the open; a grant the engine refuses exits 3 |
| `--continue-on-error` | Batch mode keeps going; the exit code is still non-zero |
| `--escape-controls` | Escape control characters in file and pipe output too (lossy; never implied) |
| `--read-only-statements` | Restrict the connection to read-only statements (`CN_CONN_READ_ONLY`); its own statements then access no file, whatever the file-access options (20-c-api.md) |
| `--template NAME=PATH` | Register the statement in `PATH` as template `NAME`; repeatable. Registered after the open, read in blocks through `cn_template_add_begin`, `cn_template_add_append` and `cn_template_add_end`; a file that cannot be read or a template the engine refuses stops the program with exit 1 |
| `--templates-only` | Restrict the connection to templates; `.run NAME` runs one with the `.param` values |
| `--explain`, `--profile` | Prefix every statement |
| `--version`, `--help` | Print the version, or the options and the interactive commands, and exit |

Sizes accept `k`, `m`, `g`, `t` (powers of 1,024). Unknown options exit 2.

## Interactive commands

`.help`, `.open PATH`, `.read PATH`, `.output [PATH]`, `.format NAME`, `.language NAME`, `.operation [NAME]` (as `--operation`; without a name, none), `.schema [NAME]` (catalog rows of `cn_grammar_export` and their indexes, filtered by name), `.param name=type:value`, `.params`, `.timer on|off`, `.memory` (prints `cn_memory_stats`), `.templates` (prints `cn_template_list`), `.run NAME`, `.grammar [LANGUAGE]` (prints the grammar export), `.quit`. There is no `.shell` and no other way to run a program.

- A statement ends at `;` outside strings and comments (per language scanner) for openCypher and GQL, and at a blank line for Gremlin, GraphQL and SPARQL. After `.language` the next statement ends by the new language's rule.
- Ctrl+C during a statement cancels it. While the engine runs a call, the interrupt poll the CLI sets with `cn_conn_set_interrupt` ends that call. While rows stream, batches already queued come back without running the engine, so the CLI checks the interrupt before each row: it stops fetching, reports `statement: error 411: the statement was cancelled` and closes the result, which cancels the run. At an empty prompt Ctrl+C clears the line; twice at an empty prompt exits. The Ctrl+C that cancelled a statement is not one of the two.
- History: `%LOCALAPPDATA%\constellation\history` or `$XDG_STATE_HOME/constellation/history`, owner-only permissions, a fixed file of 1,000 slots of 1,024 bytes used as a ring and written in place (a slot is its sequence number and length, 4 bytes each little-endian, then the entry; an entry above 1,016 bytes is not saved; a shorter file, whose creation was cut off, is completed, and a longer one is not used), not followed through symbolic links, off for non-interactive runs and with `--no-history`. `.param` lines are never saved.
- Line editing: a built-in minimal editor written against the terminal directly, used when standard input and output are both a terminal and neither a statement nor `-f` is given. The prompt is `cn> `, and `...> ` while a statement is open. Keys: left and right, Home and End (also Ctrl+A and Ctrl+E), Backspace, Delete, Ctrl+K and Ctrl+U to erase to the end or the start, up and down through the history, Enter to send the line, Ctrl+D at an empty line to end the input. The terminal is in raw mode only while a line is read, so Ctrl+C during a statement cancels it; a cancelled statement or a failed one ends neither the session nor the input. A line longer than the terminal's row shows the part around the cursor while it is edited, and whole once it is sent; a wide character counts two columns, a combining mark none, and a tab shows as a space. A pasted text is taken line by line. A line longer than the editor's slab is passed on in pieces as it is typed, the last piece editable.
- A dot command starts at the first non-blank character of a line when no statement is pending; inside a statement a dot is text. Its argument is the rest of the line without trailing blanks. Every command but `.param` takes a line of at most 65,528 bytes (one slab); a longer line is refused.
- `.param NAME=TYPE:VALUE` binds the parameter for every later statement and `.run` that has a parameter of that name, until another `.param` of that name replaces it. A name of any length works: the CLI compares a statement's parameter names with it piece by piece and binds by position. A string value of any length is bound through the value writer. A value of another type must fit in one slab. The texts of the parameters share one chain of slabs, so any number of them fits in the memory they take. A replaced text is rewritten away once dead bytes pass both one slab and the live bytes. `.params` lists the bound parameters. `.run NAME` prepares the template with `cn_template_prepare` and runs it with the bound parameters.
- `.read PATH` executes the statements in the file at this point, then the input goes on after the `.read` line. Files can nest to the depth allowed by the CLI account. A UTF-8 byte order mark at the start of a script, a template file or a piped input is skipped.
- `.output PATH` or `-o PATH` writes the results to `PATH.partial`, a staging file in the directory of `PATH`. When the output closes, it is synced and renamed to `PATH` (at `.output` with no path or at the end of the input). The final name must not exist: if a file exists, it is refused and never replaced; if a file failed to be published, its staging file is deleted. A staging file that a killed program left is refused too, until it is deleted. With `--allow-write`, the created staging file must be under a granted directory.
- `.open PATH` opens the database with the same options, registers the grants and templates of the command line on it, and connects. Only then does it close the current database, so the runtime and the CLI's memory stay. When any step fails, the current database stays in use and the command fails.
- `.templates` prints all rows of `cn_template_list` in the current format.
- `.schema` prints the label, type and property key rows of `cn_grammar_export` for the statement language, then one row per index of any kind from `db.indexes` (18-search.md). An index row has kind `index`, its name, and its type, element, label or type and properties as text, such as `FULLTEXT NODE Doc (t, u)`. `.schema NAME` prints only the rows of that name.
- `.grammar` prints all rows of `cn_grammar_export` for the statement language, and `.grammar LANGUAGE` those of that language. An unknown language fails the command.

## Output

- Standard output is used for result data only. Errors, timings, progress and prompts are written to standard error. A refused statement is reported with its error code, its message and its byte position, then the offending name (`near: NAME`) and the suggestions (`did you mean: a, b, c`). A statement read from `-f`, `.read` or a piped standard input is reported with the line it starts on, as `line N: statement: error …`.
- For `table`, column widths are taken from column names and rows of the first batch of results, counted in characters as they are printed, and printed before a further batch of results is fetched. If a cell is wider than its column, it wraps onto further lines, each line containing the next width's worth of characters for every cell of that row. Columns are separated by ` | ` and the last column is not padded. Rows are printed as they arrive, and the result is never buffered whole. `table` is a preview: if a cell value is longer than 256 characters, it is cut at 256 with a marker indicating its full length. For all other formats, each value is streamed in full, large values are streamed in pieces through `cn_lob`.
- Scalars are turned into text by `cn_value_text`, so the CLI has no number or temporal formatting of its own.
- `csv`/`tsv`: RFC 4180 quoting. Null is an empty unquoted field, an empty string is `""`, and nested values are JSON text.
- `json` writes one array of the rows of all statements to standard output, and one to each file of `.output`; `.format` to another format ends the array.
- `json`/`jsonl`: a map key that is not a string (a Gremlin map's number, date, element, list or map key) is the JSON string of its text, an element or a container as its JSON. A 64-bit integer is a number. Decimals, and dates and datetimes whose year is outside 0 to 9999, are strings, or with `--json-typed` typed wrappers `{"$type": …, "value": …}`. NaN and the infinities are an error unless `--json-typed` is set. `$type` is `decimal`, `float` for NaN and the infinities, `date`, `localdatetime` or `datetime`, and `value` is the plain text that `cn_value_text` gives.
- Graph values: nodes are written as `{"id", "labels", "properties"}`, relationships with `"start"`, `"end"` and `"type"`, and paths as arrays.
- Terminal safety: when the destination is a terminal, every C0 and C1 control character, DEL, ESC, and every bidirectional and zero-width control is shown as a visible escape (`\u{1B}`) in data, column names, error messages, file names and prompts. OSC, clipboard, title and hyperlink sequences can therefore never be emitted from data. Output to a file or pipe is unchanged data in the chosen format unless `--escape-controls` is given. In that case the same escapes replace those characters before the format encodes the text, and inside the JSON text of a nested value they are JSON's own `\uXXXX` (`\ufffd` for an ill-formed byte). Error messages, names and paths are escaped on standard error when it is a terminal.
- A closed output pipe cancels the statement and exits 1 without further messages. Any other failed write to standard output does the same, because its reader is then gone.
- A row whose cell fails is not printed when its bytes are still in the output buffer, so the formats never hold half a row. A cell larger than the buffer has already been written when it fails.

## Exit codes

| Code | Meaning |
|---:|---|
| 0 | Success |
| 1 | A statement, import, export, output or I/O error occurred |
| 2 | Bad command line |
| 3 | The database could not be opened (locked by another process, not found, corrupt, limit too small, network path), `--memory` is at or below the private memory the program already holds, or no process cap could be set without `--memory-scope engine` |
| 130 | Interrupted by Ctrl+C in a non-interactive run |

A refused open prints its error with the log block when one is known, and the repair option for it (`--accept-log-loss BLOCK`, or `--image-only` to read without replay). A run stops at the first failed statement, unless `--continue-on-error` is passed. On Windows the codes are verified as seen by PowerShell and `cmd`.

## Memory and spill

- The CLI allocates only through the engine: its row formatter, line buffer, history and argument copies use a `cn_` allocation call reserved for the CLI (`cn_cli_alloc`, exported only in the CLI build) and charged to an account of 4 slabs. The C runtime's heap is not used after start-up. Standard streams are written with the OS layer's write call, not `stdio`.
- With the process claim, the baseline measured at open includes the CLI's own image and every start-up allocation, and the cap is set before anything else runs. `.memory` shows which of the two statements of 01-memory.md is in force.
- Result credit is 1 batch.
- Every statement is streamed to the engine through `cn_prepare_begin`, `cn_prepare_append` and `cn_prepare_end` as its text is read, so a statement of any size needs no room in the CLI account.
- A big string or bytes cell is printed out in chunks that are read with `cn_lob`, and a large list or map is read with `cn_value_reader`. A large vector is read using `cn_lob` in chunks of 32 elements, each chunk is printed with `cn_value_text` as a small vector. A large decimal or RDF literal is printed from the text its `cn_lob` gives. A string or JSON parameter of any length is bound from the pieces it is kept in, via the value writer.
- Before anything else, `main` calls `os_cli_init`. It sets the Windows error mode so that no critical-error, fault or open-file box and no abort message box appears, installs the Ctrl+C handler that counts presses into the word the CLI's interrupt poll reads, and ignores `SIGPIPE` on POSIX. A failed assertion therefore ends the process with no window, and a closed pipe is an error, never a signal. `os_state_dir` names the history directory.
- On Windows, the program's embedded manifest sets the UTF-8 active code page, so arguments, parameter values and paths reach `main` as UTF-8, as on POSIX.

## Interface

None beyond the command line. The source of the CLI is `src/cli/`. It links `constellation.h` and, from `os.h`, only the standard-stream, terminal, process-cap, CLI set-up (`os_cli_init`, `os_state_dir`), file and directory-publication calls named in the module map of 00-overview.md. The include lint enforces that list. The CLI uses those calls directly for its own files. `-f` and `.read` open with `os_file_open(OS_READ)` and read 64 KiB blocks with `os_file_read_at`. The history file is opened with `OS_NO_FOLLOW`, and each entry is one `os_file_write_at` into its slot. `-o` and `.output` create a staging file with `os_dir_create_file`, write it with `os_file_write_at`, sync it with `os_file_sync` and publish it with `os_dir_publish`. Every path goes through the local walk of 02-os.md.

## Data structures

| Structure | Size |
|---|---|
| Line and statement buffer | Chunk chain, 1 slab to start; a statement larger than the CLI account is passed to the engine in pieces through `cn_prepare_begin`, `cn_prepare_append`, `cn_prepare_end` |
| Row formatter | 1 slab |
| History | 1,024,000 bytes on disk (1,000 slots), 1 slab in memory |
| CLI account | 4 slabs |

## Invariants

1. Under an OS cap, the process's private memory never exceeds `--memory`. Without one, the CLI runs only if the user passed `--memory-scope engine`, and then the engine bound holds.
2. No byte of database, import or error text reaches a terminal unescaped.
3. Standard output contains only result data.
4. A partial result is never reported as success: any error gives a non-zero exit code.

## Failure modes

| Failure | Result |
|---|---|
| Database locked by another process | Exit 3, message names the file; no read-only bypass |
| Output file exists | Exit 1; the file is unchanged |
| Statement error in a script | Stop (or continue) as configured; exit 1 |
| Terminal lost | Statement cancelled; exit 1 |
| Read error on standard input, a `-f` file, a `.read` file or the terminal | That input stops, even with `--continue-on-error`; the statement it left open is dropped, not run; the error is printed; exit 1. Only the input's end runs a statement left without its terminator |

## Tests

- `u_cli_run` (`tests/harness/cli_run.cmake`): the program on a scratch database: a statement argument that creates and writes, rows as `csv`, `jsonl` and `table`, SPARQL decimals, typed literals and blank nodes as text, decimals as JSON strings and with `--json-typed` as typed wrappers, as are NaN and a signed year, NaN without it an error, a typed `--param`, a JSON `--param` holding a non-ASCII string and a 80,000-byte JSON `.param`, a 200-element vector as `csv` and `jsonl`, a list nested 600 levels deep, Gremlin map keys that are numbers, vertices and lists, `--explain` printing the plan's rows and running nothing, statements from `-f` split at `;`, the exit codes 0, 1 with the error's byte position, 2 and 3, the default invocation under its own process cap, creating the file on NTFS without `--allow-unverified-fs` (no option, `--memory 256M`, `--memory 64m` with every core; not in sanitizer builds, whose own memory does not fit under the cap), `--create` over an existing database, a creation that fails and leaves no file, a limit below the minimum naming it, `.templates`, `.open`, `.schema` with and without a name and with a full-text and a value index, `.grammar` of another language and of an unknown one.
- `u_cli_restrict` (`tests/harness/cli_restrict.cmake`): with `--read-only-statements` a `CREATE` exits non-zero with `CN_ERR_NOT_ALLOWED` and the database unchanged; with `--templates-only` and two `--template` files, `.run` runs each with `.param` values and any typed statement is refused; a misspelt function prints its `did you mean` line on standard error only.
- `x_cli_options`: every option and dot-command through a scripted pseudo-terminal and through pipes, Ctrl+C on a running count and on rows that stream; exit codes 0, 1, 2, 3, 130 as seen by PowerShell, `cmd` and a POSIX shell.
- `x_cli_escape`: data, column names, errors and file names containing ESC sequences, OSC 52, OSC 8, bidirectional overrides and NUL, on a pseudo-terminal: the captured byte stream contains none of them raw; the same data to a pipe is byte-exact.
- `x_cli_formats`: each format round-trips through the import of the same format; a 1 GiB string streams to CSV and JSON at 32 MiB, and in `table` prints its first 256 characters and its full length; a 512-column result whose first batch holds 3 rows prints at those rows' widths and wraps wider cells of later batches, holding one batch at a time.
- `f_mem_process_cap` (01-memory.md; `tests/harness/cli_process_cap.cmake`, not in sanitizer builds) runs the full CLI test set under the CLI's own cap equal to `--memory` (64 MiB), then a load, two sorts and a streamed result under that cap, and an in-memory database of 100,000 nodes of about 900 bytes (1.5 times the cap), each of whose `.memory` shows `process_peak_bytes` at or below the cap, the process claim in force (`scope=1`, `limit=67108864`) and `commit_failures=0`.
- `u_cli_read_error` (`tests/harness/cli_read_error.py`, Windows): a script whose first 64 KiB block ends in `CREATE (:Prefix)` with no terminator, its next block locked by another handle so the read fails: from `-f` and from redirected standard input, with and without `--continue-on-error`, the program exits non-zero and creates no node; the script cut at that block's end runs the statement each time.
- `u_cli_pipe_closed` (`tests/harness/cli_pipe_closed.cmake`): a reader that exits without reading ends a result of 10^24 rows, exit code 1 and nothing on standard error.
- `u_cli_no_file_access` (`tests/harness/cli_no_file_access.cmake`): with `--no-file-access` a `COPY` from a file fails with `CN_ERR_FILE_ACCESS_DENIED` and loads nothing, `-o` and `.output` are refused and write no file; the same `COPY` without the option loads.
- `u_cli_history_private` (`tests/unit/cli/edit.c`): 1,003 entries leave the newest 1,000 in a file of 1,024,000 bytes, an entry of 1,017 bytes is not saved and one of 1,016 is, and after a reopen the entries are read back newest first and newer again; a file cut off in its sixth slot keeps five entries and gets its size back, and a longer file is refused.
- `u_cli_line_draw` (`tests/unit/cli/edit.c`): a line longer than the row drawn with the cursor at its end, inside it and at its start, on a row narrower than the prompt, and whole; a tab, a wide character and a combining accent in the cursor's column.
- `u_cli_line_edit` (`tests/unit/cli/edit.c`): insertion at the cursor, left and right, Home, End, Backspace, Delete, Ctrl+K, Ctrl+U and Ctrl+D over a two-byte character, the drawing's cursor move in characters, up and down as history events, Ctrl+C clearing a line and exiting only when pressed twice at an empty line, and a full buffer passed on whole.
- `u_cli_open_repair` (`tests/harness/cli_open_repair.cmake`): a database whose process was killed after a commit and before any checkpoint: `--read-only` exits 3 with `CN_ERR_RECOVERY_REQUIRED`, `--image-only` reads the checkpointed image without the commit, `--accept-log-loss` naming a block that is not unreadable opens as without it and replays, a plain open replays. Only a log block whose read fails refuses an open with its block (08-log-recovery.md R6), which a file on disk cannot be made to do; `f_recover_accept_log_loss` covers that path under `os_sim`.
- `u_cli_no_dialog` (`tests/harness/cli_no_dialog.cmake`, `tests/harness/cn_nodialog.c`): `cli_assert`, the program built with an assertion that fails right after `os_cli_init`, ends with `0xC000001D`, and a reader that closes the pipe at once ends a long result with exit code 1; a watcher that starts each under a no-dialog error mode sees no visible window of the program or of a crash reporter started meanwhile.
- `u_cli_param_types` (`tests/harness/cli_param_types.cmake`): `--param` of every type through `cn_bind_text`, a later `--param` of the same name winning, text that is not a value of the type a statement error, `null` with a value and an unknown type a bad command line, 10,000 `.param` lines with one replaced all bound by one statement.
- `u_cli_export` (`tests/harness/cli_export.cmake`): `COPY (query) TO` a CSV file prints its one `rows_written` row and writes the exact text, to a Parquet file with Snappy the same, onto a file that exists fails with exit code 1 and names the file, and both files read back by `COPY ... FROM` give the same rows.
- `u_cli_sparql_split`: an update request `INSERT DATA {…}; DELETE WHERE {…}` is sent as one statement; a blank line inside a triple-quoted string does not end it.
- `u_cli_statement_end`: `;` inside strings, quoted names, line and block comments (`--` in GQL only) does not end an openCypher or GQL statement; a blank line ends a Gremlin or GraphQL one; every case fed in pieces of every size; comments before a statement's text are not part of it.
- `u_cli_options`: each option, its defaults and refusals, sizes with suffixes and their overflow, `--image-only` implying `--read-only`.
- `u_cli_dot_parse`: a dot word and its argument as `cli_dot_parse` splits them: blanks before the dot and after the word, trailing blanks dropped, every command word mapped to its kind, and a capitalised word, a word with a further dot and a lone dot each unknown.
- `u_cli_param_parse`: `name=type:value` split at the first `=` and `:`, each type name mapped, `null` with an empty value only; repeatable options reach the caller in command-line order.
- `u_cli_output_text` checks the terminal escapes of C0, C1, DEL, bidirectional and zero-width controls and ill-formed bytes, RFC 4180 quoting, JSON strings, and the same text under `--escape-controls` in CSV, JSON strings and JSON text. A failed flush stops all later output.
- The CLI's test ids run under the trace word `cli`.
- `u_cli_os_calls` (`tests/harness/cli_os_calls.cmake`): according to `llvm-nm`, the program's own objects import only the `os` calls of its row in 00-overview.md. A 200 MiB script through `-f`, 1,500 statements typed on a pseudo-terminal and a 1 GiB result through `-o` run under `--memory 32m`, and the history file stays at 1,024,000 bytes.

## Lessons applied

From the Kuzu issue tracker: private bounded history (kuzu#5771), no unsafe read-only bypass (kuzu#3872), streaming output, control-character escaping.

## Open experiments

| Experiment | Decision rule | Default |
|---|---|---|
| X2 CLI baseline `B` per target | Sets the CLI's minimum `--memory`; if above 32 MiB at `N = 1`, the image is cut before the limit is raised | 32 MiB |
| X26-editor: built-in editor against isocline | Use isocline only if its review finds no open vulnerability and it accepts the engine allocator | Built-in editor |
