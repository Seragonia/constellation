set(EXEC_SOURCES exec_batch.c exec_lobs.c exec_spool.c exec_hg.c exec_hj.c exec_expr.c exec_vec.c exec_value.c exec_inline.c exec_func.c exec_ops.c exec_stmt.c exec_write.c exec_expand.c exec_adj.c exec_scan.c exec_join.c exec_agg.c exec_apply.c exec_path.c exec_proc.c exec_fn_util.c exec_fn_core.c exec_fn_time.c exec_fn_graphql.c exec_fn_sparql.c exec_fn_hash.c exec_agg_core.c exec_quads.c exec_fn_gremlin.c exec_fn_element.c exec_union.c exec_minus.c exec_repeat.c exec_construct.c exec_catalog.c exec_schema.c exec_tree.c exec_regex_parse.c exec_regex_vm.c exec_effect.c exec_fn_gtype.c exec_fn_gby.c exec_agg_gremlin.c)
add_library(exec STATIC ${EXEC_SOURCES})
target_include_directories(exec PUBLIC ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_SOURCE_DIR}/src/store ${CMAKE_SOURCE_DIR}/src/txn)
target_link_libraries(exec PUBLIC base os fmt mem sch buf sm bt tmp sort pc val plan store)
cn_trap_ubsan(exec)
cn_unit_tests(exec)
if(TARGET unit_exec)
  # The aggregate and Apply size cases run past 300 s under asan on a loaded machine.
  set_tests_properties(unit_exec PROPERTIES TIMEOUT 1500)
  target_include_directories(unit_exec PRIVATE ${CMAKE_SOURCE_DIR}/tests/unit/buf ${CMAKE_SOURCE_DIR}/src/tmp
                                               ${CMAKE_SOURCE_DIR}/src/buf)
  target_compile_definitions(unit_exec PRIVATE EXEC_TEST_STORE_DOUBLE)
endif()
# The builtin library's tests: tests/unit/exec_fn, on exec's test fixture.
file(GLOB CN_EXEC_FN_TESTS CONFIGURE_DEPENDS ${CMAKE_SOURCE_DIR}/tests/unit/exec_fn/*.c)
if(CN_EXEC_FN_TESTS)
  add_executable(unit_exec_fn ${CN_EXEC_FN_TESTS} ${CMAKE_SOURCE_DIR}/tests/unit/cn_test.c)
  target_include_directories(unit_exec_fn PRIVATE ${CMAKE_SOURCE_DIR}/tests/unit ${CMAKE_SOURCE_DIR}/tests/unit/buf
                                                  ${CMAKE_SOURCE_DIR}/src/tmp ${CMAKE_SOURCE_DIR}/src/buf)
  target_link_libraries(unit_exec_fn PRIVATE exec lang)
  cn_add_test(unit_exec_fn)
endif()
