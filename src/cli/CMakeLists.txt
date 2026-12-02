# The program's engine-free parts; the constellation executable joins once the engine behind api lands.
add_library(cli STATIC cli_args.c cli_split.c cli_text.c)
target_include_directories(cli PUBLIC ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_CURRENT_SOURCE_DIR}/../../include)
cn_trap_ubsan(cli)
cn_unit_tests(cli)
