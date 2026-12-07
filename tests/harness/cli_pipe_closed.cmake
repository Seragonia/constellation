# CN_TEST(u_cli_pipe_closed): a reader that leaves the pipe ends a long result at once, exit 1 and no message.
include(${CMAKE_CURRENT_LIST_DIR}/cli_common.cmake)

string(TIMESTAMP start "%s")
execute_process(COMMAND ${CLI} ${common} --format csv ${db}
                        "UNWIND range(1, 100000) AS a UNWIND range(1, 100000) AS b RETURN a, b"
                COMMAND ${CMAKE_COMMAND} -E true
                RESULTS_VARIABLE codes ERROR_VARIABLE run_err OUTPUT_QUIET)
string(TIMESTAMP stop "%s")
list(GET codes 0 cli_code)
if(NOT cli_code EQUAL 1)
  message(SEND_ERROR "closed pipe: exit code ${cli_code}, want 1")
endif()
if(NOT "${run_err}" STREQUAL "")
  message(SEND_ERROR "closed pipe: stderr [${run_err}], want nothing")
endif()
# 10^10 rows would take hours: the statement was cancelled, not run to its end.
math(EXPR took "${stop} - ${start}")
if(took GREATER 60)
  message(SEND_ERROR "closed pipe: the program ran ${took} s after its reader left")
endif()

file(REMOVE ${db})
