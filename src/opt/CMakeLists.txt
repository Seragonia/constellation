set(OPT_SOURCES opt_analyze.c opt_cols.c opt_cost.c opt_est.c opt_expr.c opt_fresh.c opt_hist.c opt_legal.c opt_order.c opt_plan.c opt_rewrite.c)
add_library(opt STATIC ${OPT_SOURCES})
target_include_directories(opt PUBLIC ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_SOURCE_DIR}/src/exec)
# Store's headers only: the unit tests stand in for the few store calls opt makes, so opt builds while store changes.
target_link_libraries(opt PUBLIC plan exec val)
target_include_directories(opt PUBLIC $<TARGET_PROPERTY:store,INTERFACE_INCLUDE_DIRECTORIES>)
# One statement gets one plan on every platform: no fused multiply-add changes a cost's rounding.
target_compile_options(opt PRIVATE -ffp-contract=off)
cn_unit_tests(opt)
if(TARGET unit_opt)
  target_include_directories(unit_opt PRIVATE ${CMAKE_SOURCE_DIR}/tests/unit/plan ${CMAKE_SOURCE_DIR}/tests/unit/buf
                                              ${CMAKE_SOURCE_DIR}/tests/unit/tmp ${CMAKE_SOURCE_DIR}/tests/unit
                                              ${CMAKE_SOURCE_DIR}/src/plan ${CMAKE_SOURCE_DIR}/src/tmp
                                              ${CMAKE_SOURCE_DIR}/src/buf)
endif()
# ANALYZE end to end: exec and the real store, delta and transaction manager.
file(GLOB OPT_STORE_TESTS CONFIGURE_DEPENDS ${CMAKE_SOURCE_DIR}/tests/unit/opt_store/*.c)
if(OPT_STORE_TESTS AND TARGET txn AND TARGET unit_opt)
  add_executable(unit_opt_store ${OPT_STORE_TESTS} ${CMAKE_SOURCE_DIR}/tests/unit/cn_test.c)
  target_include_directories(unit_opt_store PRIVATE ${CMAKE_SOURCE_DIR}/tests/unit ${CMAKE_SOURCE_DIR}/tests/unit/buf
                                                   ${CMAKE_SOURCE_DIR}/tests/unit/sm ${CMAKE_SOURCE_DIR}/tests/unit/bt
                                                   ${CMAKE_SOURCE_DIR}/tests/unit/txn ${CMAKE_SOURCE_DIR}/src/buf
                                                   ${CMAKE_SOURCE_DIR}/src/txn)
  target_link_libraries(unit_opt_store PRIVATE opt store txn)
  cn_add_test(unit_opt_store)
endif()
