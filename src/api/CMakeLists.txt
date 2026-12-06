# unit_api links a double of api_engine.c, which therefore holds no function another api file calls.
add_library(api STATIC api_admin.c api_builder.c api_check.c api_cli.c api_conn.c api_engine.c api_error.c api_grammar.c api_handle.c api_lob.c api_prepare.c api_runtime.c api_source.c api_stmt.c api_template.c api_value.c api_value_text.c api_value_w.c)
target_include_directories(api PUBLIC ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_CURRENT_SOURCE_DIR}/../../include)
target_compile_definitions(api PUBLIC CN_BUILDING)
target_link_libraries(api PUBLIC lang lang_frontends opt exec alg io ld fts vec ckpt store txn tmp buf sch mem os base)
cn_trap_ubsan(api)
cn_unit_tests(api)

# The public headers as C11 -pedantic and as C++17 (u_api_header_c11_cxx17).
set(CN_HEADER_CHECK ${CMAKE_CURRENT_SOURCE_DIR}/../../tests/unit/api/header/header_check.c)
add_library(api_header_c11 OBJECT ${CN_HEADER_CHECK})
target_include_directories(api_header_c11 PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../../include)
target_compile_options(api_header_c11 PRIVATE -std=c11 -Wpedantic)
add_library(api_header_cxx17 OBJECT ${CN_HEADER_CHECK})
target_include_directories(api_header_cxx17 PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../../include)
target_compile_options(api_header_cxx17 PRIVATE -x c++ -std=c++17 -Wpedantic)
if(TARGET unit_api)
  add_dependencies(unit_api api_header_c11 api_header_cxx17)
endif()

# The real engine on real files: tests/unit/api_engine.
file(GLOB CN_API_ENGINE_TESTS CONFIGURE_DEPENDS ${CMAKE_SOURCE_DIR}/tests/unit/api_engine/*.c)
if(CN_API_ENGINE_TESTS)
  add_executable(unit_api_engine ${CN_API_ENGINE_TESTS} ${CMAKE_SOURCE_DIR}/tests/unit/cn_test.c)
  target_include_directories(unit_api_engine PRIVATE ${CMAKE_SOURCE_DIR}/tests/unit)
  target_compile_definitions(unit_api_engine PRIVATE CN_SCRATCH_DIR="${CMAKE_SOURCE_DIR}/out/api_scratch")
  target_link_libraries(unit_api_engine PRIVATE api)
  cn_add_test(unit_api_engine)
endif()

# The benchmark program of docs/bench/first-numbers.md: built with the tree, run by hand, not a test.
if(WIN32)
  add_executable(bench_api ${CMAKE_SOURCE_DIR}/tests/bench/bench_api.c)
  target_link_libraries(bench_api PRIVATE api dbghelp winmm)
endif()
