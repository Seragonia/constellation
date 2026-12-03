# The program's engine-free parts; the constellation executable joins once the engine behind api lands.
add_library(cli STATIC cli_args.c cli_dot.c cli_split.c cli_text.c)
target_include_directories(cli PUBLIC ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_CURRENT_SOURCE_DIR}/../../include)
cn_trap_ubsan(cli)
cn_unit_tests(cli)

# The program, and u_cli_run: it runs on a scratch database under out/.
add_executable(constellation cli_main.c)
target_link_libraries(constellation PRIVATE cli api os)
cn_add_test(u_cli_run COMMAND ${CMAKE_COMMAND} -DCLI=$<TARGET_FILE:constellation>
            -DSCRATCH=${CMAKE_SOURCE_DIR}/out/api_scratch -DSANITIZE=${CN_SANITIZE}
            -P ${CMAKE_SOURCE_DIR}/tests/harness/cli_run.cmake)
