# CN_TEST(u_cli_pipe_closed): a reader that leaves the pipe ends a result of 10^24 rows, exit 1 and no message; a result
# that kept running would hang the test until its ctest timeout.
include(${CMAKE_CURRENT_LIST_DIR}/cli_common.cmake)

execute_process(COMMAND ${CLI} ${common} --format csv ${db}
                        "UNWIND range(1, 1000000000000) AS a UNWIND range(1, 1000000000000) AS b RETURN a, b"
                COMMAND ${CMAKE_COMMAND} -E true
                RESULTS_VARIABLE codes ERROR_VARIABLE run_err OUTPUT_QUIET)
list(GET codes 0 cli_code)
if(NOT cli_code EQUAL 1)
  message(SEND_ERROR "closed pipe: exit code ${cli_code}, want 1")
endif()
if(NOT "${run_err}" STREQUAL "")
  message(SEND_ERROR "closed pipe: stderr [${run_err}], want nothing")
endif()

file(REMOVE ${db})
