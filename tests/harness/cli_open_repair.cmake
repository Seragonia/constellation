# CN_TEST(u_cli_open_repair): a database left with a committed batch in its log, the process killed before any
# checkpoint; the read-only open refused, the image read without replay, the replaying opens.
include(${CMAKE_CURRENT_LIST_DIR}/cli_common.cmake)

set(script ${SCRATCH}/cli_${tag}_kill.cy)
file(WRITE ${script} "CREATE (:P {id: 1});\nUNWIND range(1, 1000000000000) AS a UNWIND range(1, 1000000000000) AS b WITH a WHERE a < 0 RETURN count(*);\n")
run(${common} ${db} "CREATE (:Q)")
expect("create" 0 "-")
# The second statement never ends; the timeout, far above the time the first one takes to commit, kills the process
# before the checkpoint that empties the log 60 s after the commit.
if(WIN32)
  execute_process(COMMAND ${CLI} ${common} -f ${script} ${db} TIMEOUT 20 RESULT_VARIABLE run_code OUTPUT_QUIET ERROR_QUIET)
else()
  # The TIMEOUT of some CMake versions leaves the process running here; 137 is the status of a killed one.
  execute_process(COMMAND sh -c "\"$0\" \"$@\" & sleep 20; kill -9 $!; wait $!; test $? -ne 137" ${CLI} ${common} -f ${script} ${db}
                  RESULT_VARIABLE run_code OUTPUT_QUIET ERROR_QUIET)
endif()
if(run_code EQUAL 0)
  message(SEND_ERROR "the long statement ended before the timeout")
endif()

run(${common} --read-only --format csv ${db} "MATCH (n:P) RETURN count(n) AS c")
expect("read-only open of a log that holds commits" 3 "")
expect_err("read-only open of a log that holds commits" "error 114: the log holds commits to replay")
run(${common} --image-only --format csv ${db} "MATCH (n:P) RETURN count(n) AS c")
expect("image only" 0 "c\r\n0\r\n")
run(${common} --accept-log-loss 7 --format csv ${db} "MATCH (n:P) RETURN count(n) AS c")
expect("a block that is not unreadable opens as without the option" 0 "c\r\n1\r\n")
run(${common} --format csv ${db} "MATCH (n:P) RETURN count(n) AS c")
expect("replayed" 0 "c\r\n1\r\n")

file(REMOVE ${script} ${db})
