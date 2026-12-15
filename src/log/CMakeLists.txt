set(LOG_SOURCES log_scan.c log_write.c)
add_library(log STATIC ${LOG_SOURCES})
target_include_directories(log PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(log PUBLIC base os fmt mem sch)
cn_trap_ubsan(log DECODER)
cn_unit_tests(log)

# Fault, crash and schedule tests: mem, sch and log built again on the simulated OS, which mem and sch cannot pick.
file(GLOB sim_srcs CONFIGURE_DEPENDS ${CMAKE_SOURCE_DIR}/tests/unit/log_sim/*.c)
if(sim_srcs)
  get_target_property(mem_srcs mem SOURCES)
  get_target_property(sch_srcs sch SOURCES)
  list(TRANSFORM mem_srcs PREPEND ${CMAKE_SOURCE_DIR}/src/mem/)
  list(TRANSFORM sch_srcs PREPEND ${CMAKE_SOURCE_DIR}/src/sch/)
  add_executable(unit_log_sim ${sim_srcs} ${CMAKE_SOURCE_DIR}/tests/unit/cn_test.c ${LOG_SOURCES} ${mem_srcs}
                              ${sch_srcs})
  target_include_directories(unit_log_sim PRIVATE ${CMAKE_SOURCE_DIR}/tests/unit ${CMAKE_SOURCE_DIR}/tests/unit/log
                                                  ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_SOURCE_DIR}/src/mem
                                                  ${CMAKE_SOURCE_DIR}/src/sch)
  target_link_libraries(unit_log_sim PRIVATE base fmt os_sim)
  target_compile_definitions(unit_log_sim PRIVATE LOG_TEST_SIM)
  cn_add_test(unit_log_sim)
endif()
