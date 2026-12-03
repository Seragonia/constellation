# u_cli_run: the constellation program on a scratch database. Run as
#   cmake -DCLI=<program> -DSCRATCH=<directory> [-DSANITIZE=asan] -P cli_run.cmake
file(MAKE_DIRECTORY ${SCRATCH})
string(RANDOM LENGTH 8 tag)
set(db ${SCRATCH}/cli_${tag}.cndb)
set(script ${SCRATCH}/cli_${tag}.cypher)
set(common --memory-scope engine --memory 64m --threads 2)

# execute_process gives the output without its carriage returns, so CSV's line ends are compared as newlines.
function(expect what code out_want)
  string(REPLACE "\r" "" out_want "${out_want}")
  if(NOT "${run_code}" STREQUAL "${code}")
    message(SEND_ERROR "${what}: exit code ${run_code}, want ${code}\nstdout: ${run_out}\nstderr: ${run_err}")
  endif()
  if(NOT "${out_want}" STREQUAL "-" AND NOT "${run_out}" STREQUAL "${out_want}")
    message(SEND_ERROR "${what}: stdout [${run_out}], want [${out_want}]\nstderr: ${run_err}")
  endif()
endfunction()

macro(run)
  execute_process(COMMAND ${CLI} ${ARGN} RESULT_VARIABLE run_code OUTPUT_VARIABLE run_out ERROR_VARIABLE run_err)
endmacro()

# A statement argument creates the database and writes to it; nothing is printed for a statement without rows.
run(${common} --create ${db} "CREATE (:P {name: 'Ann', age: 30}), (:P {name: 'Bob', age: 25})")
expect("create" 0 "")

# Rows as CSV, JSON lines and a table, read back from the committed file.
run(${common} --must-exist --format csv ${db} "MATCH (n:P) RETURN n.name AS name, n.age AS age ORDER BY name")
expect("csv" 0 "name,age\r\nAnn,30\r\nBob,25\r\n")
run(${common} --format jsonl ${db} "MATCH (n:P) RETURN n.name AS name, [n.age, null] AS l, {k: 1.5} AS m ORDER BY name")
expect("jsonl" 0 "{\"name\":\"Ann\",\"l\":[30,null],\"m\":{\"k\":1.5}}\n{\"name\":\"Bob\",\"l\":[25,null],\"m\":{\"k\":1.5}}\n")
run(${common} --format table ${db} "MATCH (n:P) RETURN count(*) AS c, 'x' AS s")
expect("table" 0 "c | s\n2 | x\n")

# A typed parameter, parsed by the engine.
run(${common} --format csv --param min=int:26 ${db} "MATCH (n:P) WHERE n.age > $min RETURN n.name")
expect("param" 0 "n.name\r\nAnn\r\n")

# --explain prints the plan the statement would run, as rows, and runs nothing.
run(${common} --format csv --explain ${db} "MATCH (n) WHERE id(n) = 1 RETURN n.name")
expect("explain" 0 "-")
if(NOT run_out MATCHES "^id,parent,operator,rows,pages,temp_bytes,min_slabs,eager\n0,[^\n]*,Result," OR
   NOT run_out MATCHES ",Seek,")
  message(SEND_ERROR "explain: no plan rows in [${run_out}]")
endif()
run(${common} --format csv --explain ${db} "CREATE (:Z)")
expect("explain a write" 0 "-")
run(${common} --format csv ${db} "MATCH (n:Z) RETURN count(*) AS c")
expect("explained write" 0 "c\r\n0\r\n")

# Several statements from a file: each ends at its semicolon, and a semicolon inside a string does not end one.
file(WRITE ${script} "CREATE (:Q {s: 'a;b'});\nMATCH (n:Q) RETURN n.s;\n")
run(${common} --format csv -f ${script} ${db})
expect("file" 0 "n.s\r\na;b\r\n")

# Exit codes: a refused statement 1, a bad command line 2, a database that cannot be opened 3.
run(${common} ${db} "MATCH (n) RETRUN n")
expect("syntax error" 1 "")
if(NOT run_err MATCHES "at byte 10")
  message(SEND_ERROR "syntax error: no position in [${run_err}]")
endif()
run(--no-such-option ${db})
expect("bad option" 2 "")
run(${common} --must-exist ${db}.none "RETURN 1")
expect("missing database" 3 "")
if(NOT run_err MATCHES "does not exist")
  message(SEND_ERROR "missing database: no cause in [${run_err}]")
endif()

# The default invocation: no memory option, so the process claim under its own cap; a missing file is created. A
# sanitizer's own memory does not fit under the cap, so those builds create the file under the engine bound.
if(SANITIZE)
  run(${common} ${db}.new "RETURN 1")
else()
  run(--format csv ${db}.new "RETURN 1 AS one")
  expect("default options" 0 "one\r\n1\r\n")
  run(--memory 256M --format csv ${db}.new "RETURN 2 AS two")
  expect("process cap" 0 "two\r\n2\r\n")
  run(--memory 64m --format csv ${db}.new "RETURN 3 AS three")
  expect("process cap at 64m and every core" 0 "three\r\n3\r\n")
endif()
run(${common} --create ${db}.new "RETURN 1")
expect("create over a database" 3 "")
if(NOT run_err MATCHES "already exists")
  message(SEND_ERROR "create over a database: no cause in [${run_err}]")
endif()

# A creation that fails leaves no file, so the next open is not refused for one.
run(${common} --temp-dir ${SCRATCH}/cli_${tag}_none ${db}.failed "RETURN 1")
expect("failed creation" 3 "")
if(EXISTS ${db}.failed OR NOT run_err MATCHES "temp directory does not exist")
  message(SEND_ERROR "failed creation: file left, or no cause in [${run_err}]")
endif()
run(${common} --format csv ${db}.failed "RETURN 4 AS four")
expect("creation after a failed one" 0 "four\r\n4\r\n")

# A limit below the minimum names the minimum.
run(--memory-scope engine --memory 1m ${db}.small "RETURN 1")
expect("limit too small" 3 "")
if(EXISTS ${db}.small OR NOT run_err MATCHES "below the minimum of [0-9]+ bytes")
  message(SEND_ERROR "limit too small: file left, or no minimum in [${run_err}]")
endif()

file(REMOVE ${db} ${script} ${db}.new ${db}.failed)
