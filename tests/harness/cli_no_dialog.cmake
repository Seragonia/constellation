# CN_TEST(u_cli_no_dialog): a failed assertion and a closed pipe end the program with their exit codes and no window.
include(${CMAKE_CURRENT_LIST_DIR}/cli_common.cmake)

execute_process(COMMAND ${WATCH} plain ${ASSERT_CLI} ${common} ${db} "RETURN 1"
                RESULT_VARIABLE code OUTPUT_VARIABLE out ERROR_VARIABLE err)
if(NOT "${code}" STREQUAL "0" OR NOT "${out}" MATCHES "exit 0xC000001D")
  message(SEND_ERROR "assertion: exit code ${code}, want 0 and exit 0xC000001D\nstdout: ${out}\nstderr: ${err}")
endif()

execute_process(COMMAND ${WATCH} closed-pipe ${CLI} ${common} --format csv ${db}
                        "UNWIND range(1, 100000) AS a UNWIND range(1, 100000) AS b RETURN a, b"
                RESULT_VARIABLE code OUTPUT_VARIABLE out ERROR_VARIABLE err)
if(NOT "${code}" STREQUAL "0" OR NOT "${out}" MATCHES "exit 0x00000001")
  message(SEND_ERROR "closed pipe: exit code ${code}, want 0 and exit 0x00000001\nstdout: ${out}\nstderr: ${err}")
endif()

file(REMOVE ${db})
