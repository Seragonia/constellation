# CN_TEST(f_mem_process_cap): every CLI script run under the CLI's own process cap of 64 MiB, then a load, two sorts
# and a streamed result under the cap, whose .memory shows the process claim in force, a process peak within the cap and
# no engine memory that the OS refused at it.
set(CAPPED 1)
foreach(script run restrict param_types no_file_access pipe_closed open_repair)
  include(${CMAKE_CURRENT_LIST_DIR}/cli_${script}.cmake)
endforeach()

include(${CMAKE_CURRENT_LIST_DIR}/cli_common.cmake)
set(script ${SCRATCH}/cli_${tag}_cap.cy)
file(WRITE ${script} "UNWIND range(1, 50000) AS i CREATE (:N {i: i, s: toString(i)});\n"
                     "MATCH (n:N) RETURN n.i ORDER BY n.s DESC LIMIT 1;\n"
                     "UNWIND range(1, 400000) AS i RETURN i ORDER BY -i LIMIT 1;\n"
                     "UNWIND range(1, 300000) AS i RETURN i, toString(i) AS s;\n"
                     ".memory\n")
run(${common} --format csv -o ${SCRATCH}/cli_${tag}_cap.csv -f ${script} ${db})
expect("capped workload" 0 "-")
file(READ ${SCRATCH}/cli_${tag}_cap.csv out)
if(NOT out MATCHES "\nprocess_peak_bytes=([0-9]+)" )
  message(SEND_ERROR "capped workload: no process_peak_bytes in the output")
elseif(CMAKE_MATCH_1 GREATER 67108864)
  message(SEND_ERROR "capped workload: process peak ${CMAKE_MATCH_1} bytes above the 64 MiB cap")
endif()
if(NOT out MATCHES "scope=1\r?\nlimit=67108864\r?\n" OR NOT out MATCHES "\ncommit_failures=0\r?\n")
  message(SEND_ERROR "capped workload: no process claim of 64 MiB, or the OS refused engine memory under it")
endif()
file(REMOVE ${script} ${SCRATCH}/cli_${tag}_cap.csv ${db})

# u_api_in_memory's process clause: an in-memory database of about 1.5 times the cap, in pages through its temp file.
string(REPEAT "x" 900 pad)
file(WRITE ${script} "UNWIND range(1, 100000) AS i CREATE (:N {i: i, s: toString(i) + '${pad}'});\n"
                     "MATCH (n:N) RETURN count(n) AS c;\n"
                     ".memory\n")
run(${common} --temp-dir ${SCRATCH} --format csv -o ${SCRATCH}/cli_${tag}_cap.csv -f ${script} :memory:)
expect("capped in-memory database" 0 "-")
file(READ ${SCRATCH}/cli_${tag}_cap.csv out)
if(NOT out MATCHES "^c\r?\n100000\r?\n")
  message(SEND_ERROR "capped in-memory database: the count is not 100000")
endif()
if(NOT out MATCHES "\nprocess_peak_bytes=([0-9]+)" )
  message(SEND_ERROR "capped in-memory database: no process_peak_bytes in the output")
elseif(CMAKE_MATCH_1 GREATER 67108864)
  message(SEND_ERROR "capped in-memory database: process peak ${CMAKE_MATCH_1} bytes above the 64 MiB cap")
endif()
if(NOT out MATCHES "scope=1\r?\nlimit=67108864\r?\n" OR NOT out MATCHES "\ncommit_failures=0\r?\n")
  message(SEND_ERROR "capped in-memory database: no process claim of 64 MiB, or the OS refused engine memory under it")
endif()
file(REMOVE ${script} ${SCRATCH}/cli_${tag}_cap.csv)
