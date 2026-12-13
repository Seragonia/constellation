# CN_TEST(x_cli_escape): data, column names, errors and file names with ESC sequences, OSC 52, OSC 8, bidirectional
# overrides and NUL: on a pseudo-terminal the captured bytes hold none of the attack sequences raw and show their escaped
# forms; the same data to a pipe or an -o file is byte-exact, and --escape-controls escapes it there too. Run as
#   cmake -DCLI=<program> -DSCRATCH=<directory> -DPTY=<cn_pty program> -P cli_escape.cmake
include(${CMAKE_CURRENT_LIST_DIR}/cli_common.cmake)

# The attack bytes as CMake holds them. A name keeps its bytes (a backquoted name is not unescaped), so names carry the
# raw bytes; a string literal is ASCII and the engine turns its escapes into the bytes. NUL cannot be a CMake byte, so
# it only appears as a literal escape.
string(ASCII 27 esc)
string(ASCII 7 bel)
string(ASCII 226 128 174 rlo)
string(ASCII 226 129 166 lri)
string(ASCII 226 129 167 rli)
string(ASCII 226 129 168 fsi)
string(ASCII 226 129 169 pdi)
set(raw_csi "${esc}[2J${esc}[31m")
set(raw_name "${raw_csi}${rlo}${lri}")
set(lit_csi [==[\u001b[2J\u001b[31m]==])
set(lit_osc [==[\u001b]52;c;QUJD\u0007\u001b]8;;http://x\u001b\\text\u001b]8;;\u001b\\]==])
set(lit_bidi [==[\u202e\u2066\u2067\u2068\u2069\u0000]==])
set(lit_all "${lit_csi}${lit_osc}${lit_bidi}")

# The same attack data as the JSON encoder writes it: C0 controls as \u escapes, every other byte as it is stored.
set(j_csi [==[\u001b[2J\u001b[31m]==])
set(j_osc [==[\u001b]52;c;QUJD\u0007\u001b]8;;http://x\u001b\\text\u001b]8;;\u001b\\]==])
set(j_nul [==[\u0000]==])
set(expect_json "{\"${j_csi}${rlo}${lri}\":\"${j_csi}${j_osc}${rlo}${lri}${rli}${fsi}${pdi}${j_nul}\"}\n")

# The same data as hex, in the order the CSV writer puts it: header line, then the row, CRLF after each.
string(CONCAT hex_osc "1b5d35323b633b51554a4407" "1b5d383b3b687474703a2f2f78" "1b5c" "74657874" "1b5d383b3b" "1b5c")
set(hex_csi "1b5b324a1b5b33316d")
set(hex_bidi "e280aee281a6e281a7e281a8e281a900")
set(hex_name "1b5b324a1b5b33316de280aee281a6")
set(expect_csv "${hex_name}0d0a${hex_csi}${hex_osc}${hex_bidi}0d0a")

# Byte patterns of the attack, one space before each byte so a pattern matches whole bytes. The pseudo-console writes
# its own clear screen (ESC [ 2 J) once at the start, so the terminal runs are compared with a plain run.
set(attack_patterns
    " 1b 5b 32 4a"
    " 1b 5b 33 31 6d"
    " 1b 5d 35 32"
    " 1b 5d 38"
    " e2 80 ae"
    " e2 81 a6"
    " e2 81 a7"
    " e2 81 a8"
    " e2 81 a9"
    " 00")

function(spaced_hex hexdump out)
  string(REGEX REPLACE "([0-9a-f][0-9a-f])" " \\1" spaced "${hexdump}")
  set(${out} "${spaced}" PARENT_SCOPE)
endfunction()

# No attack pattern occurs in the dump more often than in the baseline dump.
function(check_raw what dump base)
  spaced_hex("${dump}" dump_s)
  spaced_hex("${base}" base_s)
  foreach(p IN LISTS attack_patterns)
    string(REGEX MATCHALL "${p}" hits "${dump_s}")
    string(REGEX MATCHALL "${p}" base_hits "${base_s}")
    list(LENGTH hits n)
    list(LENGTH base_hits b)
    if(n GREATER b)
      message(SEND_ERROR "${what}: attack bytes [${p}] occur ${n} times, the plain run ${b}")
    endif()
  endforeach()
endfunction()

function(need_text what text needle)
  string(FIND "${text}" "${needle}" at)
  if(at EQUAL -1)
    message(SEND_ERROR "${what}: [${needle}] is not in the output")
  endif()
endfunction()

# A pipe or file holds the attack as escapes with --escape-controls.
function(check_escaped what file_path)
  file(READ ${file_path} hex HEX)
  file(READ ${file_path} text)
  check_raw("${what}" "${hex}" "")
  need_text("${what}" "${text}" "\\u{1B}[2J")
  need_text("${what}" "${text}" "\\u{202E}")
endfunction()

# Runs the program under cn_pty with the options in pty_opts and the statement in pty_stmt, and reads the bytes.
macro(pty_run name want)
  execute_process(COMMAND ${PTY} ${empty_in} ${SCRATCH}/cli_${tag}_${name}.pty 60000 ${CLI} ${common} ${pty_opts} "${pty_stmt}"
                  RESULT_VARIABLE pty_code OUTPUT_QUIET ERROR_QUIET)
  file(READ ${SCRATCH}/cli_${tag}_${name}.pty pty_text)
  file(READ ${SCRATCH}/cli_${tag}_${name}.pty pty_hex HEX)
  if(NOT pty_code EQUAL ${want})
    message(SEND_ERROR "${name}: exit code ${pty_code}, want ${want}")
  endif()
endmacro()

file(MAKE_DIRECTORY ${SCRATCH})
set(empty_in ${SCRATCH}/cli_${tag}_in.txt)
file(WRITE ${empty_in} "")
run(${common} --create ${db} "CREATE (:E {n: 1})")
expect("create" 0 "")

set(pty_opts --format table ${db})

# The plain run is the baseline: what the pseudo-console writes without any attack data.
set(pty_stmt "RETURN 'plain' AS s")
pty_run(base 0)
set(base_hex "${pty_hex}")

set(pty_stmt "RETURN '${lit_csi}' AS s")
pty_run(csi 0)
check_raw("csi value" "${pty_hex}" "${base_hex}")
need_text("csi value" "${pty_text}" "\\u{1B}[2J\\u{1B}[31m")

set(pty_stmt "RETURN '${lit_osc}' AS s")
pty_run(osc 0)
check_raw("osc value" "${pty_hex}" "${base_hex}")
need_text("osc value" "${pty_text}" "\\u{1B}]52;c;QUJD\\u{07}")
need_text("osc value" "${pty_text}" "\\u{1B}]8;;http://x\\u{1B}\\text")

set(pty_stmt "RETURN '${lit_bidi}' AS s")
pty_run(bidi 0)
check_raw("bidi and NUL value" "${pty_hex}" "${base_hex}")
need_text("bidi and NUL value" "${pty_text}" "\\u{202E}\\u{2066}\\u{2067}\\u{2068}\\u{2069}\\u{00}")

set(pty_stmt "RETURN 1 AS `${raw_name}`")
pty_run(colname 0)
check_raw("column name" "${pty_hex}" "${base_hex}")
need_text("column name" "${pty_text}" "\\u{1B}[2J\\u{1B}[31m\\u{202E}\\u{2066}")

set(pty_stmt "RETURN `${raw_csi}${rlo}` AS y")
pty_run(error 1)
check_raw("error" "${pty_hex}" "${base_hex}")
need_text("error" "${pty_text}" "near: \\u{1B}[2J\\u{1B}[31m\\u{202E}")

# A file name the OS accepts (ESC is not one) with a bidirectional override, in an error that prints it.
set(pty_opts --allow-read "${SCRATCH}/cli_${tag}_${rlo}name" ${db})
set(pty_stmt "RETURN 1 AS s")
pty_run(filename 3)
check_raw("file name" "${pty_hex}" "${base_hex}")
need_text("file name" "${pty_text}" "_\\u{202E}name")

# Pipes and files: the same data as stored, one statement with the attack in the value and in the column name.
set(pipe_stmt "RETURN '${lit_all}' AS `${raw_name}`")
set(out_csv ${SCRATCH}/cli_${tag}_pipe.csv)
execute_process(COMMAND ${CLI} ${common} --format csv ${db} "${pipe_stmt}"
                RESULT_VARIABLE pipe_code OUTPUT_FILE ${out_csv} ERROR_QUIET)
file(READ ${out_csv} csv_hex HEX)
if(NOT pipe_code EQUAL 0)
  message(SEND_ERROR "csv pipe: exit code ${pipe_code}, want 0")
endif()
if(NOT "${csv_hex}" STREQUAL "${expect_csv}")
  message(SEND_ERROR "csv pipe: bytes [${csv_hex}], want [${expect_csv}]")
endif()

set(out_file ${SCRATCH}/cli_${tag}_file.csv)
execute_process(COMMAND ${CLI} ${common} --format csv -o "${out_file}" ${db} "${pipe_stmt}"
                RESULT_VARIABLE file_code ERROR_QUIET OUTPUT_QUIET)
file(READ ${out_file} file_hex HEX)
if(NOT file_code EQUAL 0)
  message(SEND_ERROR "csv -o: exit code ${file_code}, want 0")
endif()
if(NOT "${file_hex}" STREQUAL "${expect_csv}")
  message(SEND_ERROR "csv -o: bytes [${file_hex}], want [${expect_csv}]")
endif()

set(out_json ${SCRATCH}/cli_${tag}_pipe.jsonl)
execute_process(COMMAND ${CLI} ${common} --format jsonl ${db} "${pipe_stmt}"
                RESULT_VARIABLE json_code OUTPUT_FILE ${out_json} ERROR_QUIET)
file(READ ${out_json} json_text)
if(NOT json_code EQUAL 0)
  message(SEND_ERROR "jsonl pipe: exit code ${json_code}, want 0")
endif()
if(NOT "${json_text}" STREQUAL "${expect_json}")
  message(SEND_ERROR "jsonl pipe: text [${json_text}], want [${expect_json}]")
endif()

set(out_esc ${SCRATCH}/cli_${tag}_esc.csv)
execute_process(COMMAND ${CLI} ${common} --format csv --escape-controls ${db} "${pipe_stmt}"
                RESULT_VARIABLE esc_code OUTPUT_FILE ${out_esc} ERROR_QUIET)
if(NOT esc_code EQUAL 0)
  message(SEND_ERROR "escape pipe: exit code ${esc_code}, want 0")
endif()
check_escaped("escape pipe" ${out_esc})

set(out_esc_file ${SCRATCH}/cli_${tag}_esc_file.csv)
execute_process(COMMAND ${CLI} ${common} --format csv --escape-controls -o "${out_esc_file}" ${db} "${pipe_stmt}"
                RESULT_VARIABLE esc_file_code ERROR_QUIET OUTPUT_QUIET)
if(NOT esc_file_code EQUAL 0)
  message(SEND_ERROR "escape -o: exit code ${esc_file_code}, want 0")
endif()
check_escaped("escape -o" ${out_esc_file})

set(out_esc_json ${SCRATCH}/cli_${tag}_esc.jsonl)
execute_process(COMMAND ${CLI} ${common} --format jsonl --escape-controls ${db} "${pipe_stmt}"
                RESULT_VARIABLE esc_json_code OUTPUT_FILE ${out_esc_json} ERROR_QUIET)
if(NOT esc_json_code EQUAL 0)
  message(SEND_ERROR "escape jsonl: exit code ${esc_json_code}, want 0")
endif()
check_escaped("escape jsonl" ${out_esc_json})

# Remove every file this script made.
file(GLOB leftovers "${SCRATCH}/cli_${tag}*")
file(REMOVE ${leftovers} ${db})
