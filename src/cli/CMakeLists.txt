# The program's engine-free parts; the constellation executable joins once the engine behind api lands.
add_library(cli STATIC cli_args.c cli_dot.c cli_edit.c cli_history.c cli_split.c cli_text.c)
target_link_libraries(cli PUBLIC os)
target_include_directories(cli PUBLIC ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_CURRENT_SOURCE_DIR}/../../include)
cn_trap_ubsan(cli)
cn_unit_tests(cli)

# The program, and u_cli_run: it runs on a scratch database under out/.
add_executable(constellation cli_main.c)
target_link_libraries(constellation PRIVATE cli api os)
# Arguments reach main as UTF-8 only under the UTF-8 code page.
if(WIN32)
  target_link_options(constellation PRIVATE "LINKER:/MANIFEST:EMBED"
                      "LINKER:/MANIFESTINPUT:${CMAKE_CURRENT_SOURCE_DIR}/constellation.manifest")
  set_property(TARGET constellation APPEND PROPERTY LINK_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/constellation.manifest)
endif()
cn_add_test(u_cli_run COMMAND ${CMAKE_COMMAND} -DCLI=$<TARGET_FILE:constellation>
            -DSCRATCH=${CMAKE_SOURCE_DIR}/out/api_scratch -DSANITIZE=${CN_SANITIZE}
            -P ${CMAKE_SOURCE_DIR}/tests/harness/cli_run.cmake)
foreach(script restrict param_types no_file_access pipe_closed open_repair)
  cn_add_test(u_cli_${script} COMMAND ${CMAKE_COMMAND} -DCLI=$<TARGET_FILE:constellation>
              -DSCRATCH=${CMAKE_SOURCE_DIR}/out/api_scratch -P ${CMAKE_SOURCE_DIR}/tests/harness/cli_${script}.cmake)
endforeach()
# cn_pty runs the program under a pseudo-console for the terminal tests.
if(WIN32)
  add_executable(cn_pty ${CMAKE_SOURCE_DIR}/tests/harness/cn_pty.c)
  target_link_libraries(cn_pty PRIVATE shell32)
endif()
# A sanitizer's own memory does not fit under the cap.
if(NOT CN_SANITIZE)
  cn_add_test(f_mem_process_cap COMMAND ${CMAKE_COMMAND} -DCLI=$<TARGET_FILE:constellation>
              -DSCRATCH=${CMAKE_SOURCE_DIR}/out/api_scratch -P ${CMAKE_SOURCE_DIR}/tests/harness/cli_process_cap.cmake)
endif()
