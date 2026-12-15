set(FTS_SOURCES fts_expr.c fts_index.c fts_keys.c fts_schema.c fts_porter.c fts_proc.c fts_query.c fts_scan.c fts_score.c fts_tok.c fts_topk.c fts_unicode.c)
add_library(fts STATIC ${FTS_SOURCES})
target_include_directories(fts PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
# The search procedures register in exec's function table and report through its errors.
target_link_libraries(fts PUBLIC base bt fmt mem sort store val PRIVATE core_math exec pc)
cn_trap_ubsan(fts DECODER)
cn_unit_tests(fts core_math vec)
# The large-value tests run on the tmp tests' temp space and buffer pool, the index tests on the txn fixture.
target_include_directories(unit_fts PRIVATE ${CMAKE_SOURCE_DIR}/tests/unit/tmp ${CMAKE_SOURCE_DIR}/tests/unit/buf
                                            ${CMAKE_SOURCE_DIR}/tests/unit/sm ${CMAKE_SOURCE_DIR}/tests/unit/bt
                                            ${CMAKE_SOURCE_DIR}/tests/unit/txn ${CMAKE_SOURCE_DIR}/src/buf
                                            ${CMAKE_SOURCE_DIR}/src/txn
                                            $<TARGET_PROPERTY:exec,INTERFACE_INCLUDE_DIRECTORIES>)

# z_fts_query: the expression parser under libFuzzer, run briefly by ctest from its checked-in seeds.
if(CN_SANITIZE STREQUAL "asan")
  add_executable(z_fts_query ${CMAKE_SOURCE_DIR}/tests/unit/fts/fuzz/z_fts_query.c fts_expr.c)
  target_include_directories(z_fts_query PRIVATE ${CMAKE_CURRENT_SOURCE_DIR} $<TARGET_PROPERTY:store,INTERFACE_INCLUDE_DIRECTORIES>)
  target_link_libraries(z_fts_query PRIVATE base fmt sort val)
  target_compile_options(z_fts_query PRIVATE -fsanitize=fuzzer)
  target_link_options(z_fts_query PRIVATE -fsanitize=fuzzer)
  cn_add_test(z_fts_query
           COMMAND ${CMAKE_COMMAND} -DFUZZER=$<TARGET_FILE:z_fts_query> -DSEEDS=${CMAKE_SOURCE_DIR}/tests/unit/fts/fuzz/seeds
                   -DWORK=${CMAKE_CURRENT_BINARY_DIR}/corpus_fts_query -P ${CMAKE_SOURCE_DIR}/tests/unit/fmt/fuzz/run_fuzz.cmake
           WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})
endif()
