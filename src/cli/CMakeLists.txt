# The program's engine-free parts; the constellation executable joins once the engine behind api lands.
add_library(cli STATIC cli_args.c cli_dot.c cli_edit.c cli_history.c cli_split.c cli_text.c)
target_link_libraries(cli PUBLIC os)
target_include_directories(cli PUBLIC ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_CURRENT_SOURCE_DIR}/../../include)
cn_trap_ubsan(cli DECODER)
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
foreach(script restrict param_types no_file_access pipe_closed open_repair export)
  cn_add_test(u_cli_${script} COMMAND ${CMAKE_COMMAND} -DCLI=$<TARGET_FILE:constellation>
              -DSCRATCH=${CMAKE_SOURCE_DIR}/out/api_scratch -P ${CMAKE_SOURCE_DIR}/tests/harness/cli_${script}.cmake)
endforeach()
cn_add_test(x_cli_formats COMMAND ${CMAKE_COMMAND} -DCLI=$<TARGET_FILE:constellation>
            -DSCRATCH=${CMAKE_SOURCE_DIR}/out/api_scratch -P ${CMAKE_SOURCE_DIR}/tests/harness/cli_formats.cmake)
# Three 1 GiB strings go through the temp file: 33 minutes to an hour and a half in a debug build, with the disk busy.
set_tests_properties(x_cli_formats PROPERTIES TIMEOUT 10800)
# u_cli_read_error: Windows refuses a read of a byte range another handle locked, a read failure a test can place.
find_package(Python3 3.11 COMPONENTS Interpreter)
if(WIN32 AND Python3_Interpreter_FOUND)
  cn_add_test(u_cli_read_error COMMAND ${Python3_EXECUTABLE} -I ${CMAKE_SOURCE_DIR}/tests/harness/cli_read_error.py
              $<TARGET_FILE:constellation> ${CMAKE_SOURCE_DIR}/out/api_scratch)
endif()
# cn_pty runs the program under a pseudo-console for the terminal tests.
add_executable(cn_pty ${CMAKE_SOURCE_DIR}/tests/harness/cn_pty.c)
if(WIN32)
  target_link_libraries(cn_pty PRIVATE shell32)
endif()
foreach(script options escape)
  cn_add_test(x_cli_${script} COMMAND ${CMAKE_COMMAND} -DCLI=$<TARGET_FILE:constellation> -DPTY=$<TARGET_FILE:cn_pty>
              -DSCRATCH=${CMAKE_SOURCE_DIR}/out/api_scratch -P ${CMAKE_SOURCE_DIR}/tests/harness/cli_${script}.cmake)
endforeach()
# u_cli_no_dialog: the program built with an assertion that fails at start, run with a closed pipe as well, under a
# watcher of the desktop's windows.
if(WIN32 AND EXISTS ${CMAKE_SOURCE_DIR}/tests/harness/cn_nodialog.c)
  add_executable(cli_assert cli_main.c)
  target_link_libraries(cli_assert PRIVATE cli api os)
  target_compile_definitions(cli_assert PRIVATE CN_CLI_TEST_ASSERT)
  add_executable(cn_nodialog ${CMAKE_SOURCE_DIR}/tests/harness/cn_nodialog.c)
  target_link_libraries(cn_nodialog PRIVATE user32)
  cn_add_test(u_cli_no_dialog COMMAND ${CMAKE_COMMAND} -DCLI=$<TARGET_FILE:constellation>
              -DASSERT_CLI=$<TARGET_FILE:cli_assert> -DWATCH=$<TARGET_FILE:cn_nodialog>
              -DSCRATCH=${CMAKE_SOURCE_DIR}/out/api_scratch -P ${CMAKE_SOURCE_DIR}/tests/harness/cli_no_dialog.cmake)
endif()
# u_cli_os_calls: the program's own objects import only the os calls of its module map row, and its files stay bounded
# under --memory 32m.
if(WIN32 AND EXISTS ${CMAKE_SOURCE_DIR}/tests/harness/cli_os_calls.cmake)
  cn_add_test(u_cli_os_calls COMMAND ${CMAKE_COMMAND} -DCLI=$<TARGET_FILE:constellation> -DPTY=$<TARGET_FILE:cn_pty>
              -DNM=${CMAKE_SOURCE_DIR}/tools/llvm/bin/llvm-nm.exe
              "-DOBJECTS=$<JOIN:$<TARGET_OBJECTS:cli>,|>|$<JOIN:$<TARGET_OBJECTS:constellation>,|>"
              -DSCRATCH=${CMAKE_SOURCE_DIR}/out/api_scratch -P ${CMAKE_SOURCE_DIR}/tests/harness/cli_os_calls.cmake)
  # A 200 MiB script and a 1 GiB result in a debug build.
  set_tests_properties(u_cli_os_calls PROPERTIES TIMEOUT 10800)
endif()
# A sanitizer's own memory does not fit under the cap, and macOS has no cap.
if(NOT CN_SANITIZE AND NOT APPLE)
  cn_add_test(f_mem_process_cap COMMAND ${CMAKE_COMMAND} -DCLI=$<TARGET_FILE:constellation>
              -DSCRATCH=${CMAKE_SOURCE_DIR}/out/api_scratch -P ${CMAKE_SOURCE_DIR}/tests/harness/cli_process_cap.cmake)
endif()
