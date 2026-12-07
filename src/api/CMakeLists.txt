# unit_api links a double of api_engine.c, which therefore holds no function another api file calls.
add_library(api STATIC api_admin.c api_builder.c api_check.c api_cli.c api_conn.c api_engine.c api_error.c api_grammar.c api_handle.c api_lob.c api_prepare.c api_runtime.c api_source.c api_stmt.c api_template.c api_value.c api_value_text.c api_value_w.c api_host.c api_json.c api_arrow.c api_arrow_in.c)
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
  target_include_directories(unit_api_engine PRIVATE ${CMAKE_SOURCE_DIR}/tests/unit ${CMAKE_SOURCE_DIR}/bindings/common)
  target_compile_definitions(unit_api_engine PRIVATE CN_SCRATCH_DIR="${CMAKE_SOURCE_DIR}/out/api_scratch")
  target_link_libraries(unit_api_engine PRIVATE api)
  cn_add_test(unit_api_engine)
endif()

# The benchmark program of docs/bench/first-numbers.md: built with the tree, run by hand, not a test.
if(WIN32)
  add_executable(bench_api ${CMAKE_SOURCE_DIR}/tests/bench/bench_api.c)
  target_link_libraries(bench_api PRIVATE api dbghelp winmm)
endif()

# z_lang_parsers, z_api_calls, z_recovery: libFuzzer over the public API, run briefly by ctest from
# tests/unit/api_engine/fuzz/seeds.
if(CN_FUZZ)
  foreach(name z_lang_parsers z_api_calls z_recovery)
    add_executable(${name} ${CMAKE_SOURCE_DIR}/tests/unit/api_engine/fuzz/${name}.c)
    target_link_libraries(${name} PRIVATE api)
    target_compile_options(${name} PRIVATE -fsanitize=fuzzer)
    # libFuzzer links the static CRT; these two, imported by the api's objects, are used by nothing that pulls them in.
    target_link_options(${name} PRIVATE -fsanitize=fuzzer -Wl,/include:__stdio_common_vsscanf -Wl,/include:_fdclass)
    string(REPLACE "z_" "" corpus ${name})
    # A call sequence runs statements, about 170 inputs a second under asan, so it gets a tenth of the runs.
    set(runs 200000)
    if(name STREQUAL "z_api_calls")
      set(runs 20000)
    elseif(name STREQUAL "z_recovery")
      # Each input writes a 1 MiB file, recovers it and checks every page: about 5 a second under asan.
      set(runs 1000)
    endif()
    cn_add_test(${name}
             COMMAND ${CMAKE_COMMAND} -DFUZZER=$<TARGET_FILE:${name}> -DRUNS=${runs} -DSEEDS=${CMAKE_SOURCE_DIR}/tests/unit/api_engine/fuzz/seeds/${corpus}
                     -DWORK=${CMAKE_CURRENT_BINARY_DIR}/corpus_${corpus} -P ${CMAKE_SOURCE_DIR}/tests/unit/fmt/fuzz/run_fuzz.cmake
             WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})
  endforeach()
endif()
