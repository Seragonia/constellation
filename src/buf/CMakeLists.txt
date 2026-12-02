set(BUF_SOURCES buf_fix.c buf_io.c buf_pool.c)
add_library(buf STATIC ${BUF_SOURCES})
target_include_directories(buf PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(buf PUBLIC base os fmt mem sch)
cn_trap_ubsan(buf)
cn_unit_tests(buf)

# The latch-wait timing runs alone, so the other tests' threads never add to its waits.
add_executable(unit_buf_wait ${CMAKE_SOURCE_DIR}/tests/unit/buf_wait/latch_wait.c ${CMAKE_SOURCE_DIR}/tests/unit/cn_test.c)
target_include_directories(unit_buf_wait PRIVATE ${CMAKE_SOURCE_DIR}/tests/unit ${CMAKE_SOURCE_DIR}/tests/unit/buf)
target_link_libraries(unit_buf_wait PRIVATE buf)
cn_add_test(unit_buf_wait)

# Fault, crash and schedule tests: mem, sch and buf built again on the simulated OS, which mem and sch cannot pick.
file(GLOB sim_srcs CONFIGURE_DEPENDS ${CMAKE_SOURCE_DIR}/tests/unit/buf_sim/*.c)
if(sim_srcs)
  get_target_property(mem_srcs mem SOURCES)
  get_target_property(sch_srcs sch SOURCES)
  list(TRANSFORM mem_srcs PREPEND ${CMAKE_SOURCE_DIR}/src/mem/)
  list(TRANSFORM sch_srcs PREPEND ${CMAKE_SOURCE_DIR}/src/sch/)
  add_executable(unit_buf_sim ${sim_srcs} ${CMAKE_SOURCE_DIR}/tests/unit/cn_test.c ${BUF_SOURCES} ${mem_srcs} ${sch_srcs})
  target_include_directories(unit_buf_sim PRIVATE ${CMAKE_SOURCE_DIR}/tests/unit ${CMAKE_SOURCE_DIR}/tests/unit/buf
                                                  ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_SOURCE_DIR}/src/mem
                                                  ${CMAKE_SOURCE_DIR}/src/sch)
  target_link_libraries(unit_buf_sim PRIVATE base fmt os_sim)
  target_compile_definitions(unit_buf_sim PRIVATE BUF_TEST_SIM)
  cn_add_test(unit_buf_sim)
endif()
