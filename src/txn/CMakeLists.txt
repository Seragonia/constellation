set(TXN_SOURCES txn_mgr.c txn_status.c txn_redo.c)
add_library(txn STATIC ${TXN_SOURCES})
target_include_directories(txn PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(txn PUBLIC base os fmt mem sch buf sm bt tmp)
cn_trap_ubsan(txn)
cn_unit_tests(txn)
if(TARGET unit_txn)
  target_include_directories(unit_txn PRIVATE ${CMAKE_SOURCE_DIR}/tests/unit/buf ${CMAKE_SOURCE_DIR}/tests/unit/sm
                                              ${CMAKE_SOURCE_DIR}/tests/unit/bt ${CMAKE_SOURCE_DIR}/src/buf)
  # The threaded test alone, for ctest --repeat.
  cn_add_test(unit_txn_install_race COMMAND unit_txn u_txn_install_race)
endif()

# Read errors and fault sweeps: every layer below txn built again on the simulated OS.
file(GLOB sim_srcs CONFIGURE_DEPENDS ${CMAKE_SOURCE_DIR}/tests/unit/txn_sim/*.c)
if(sim_srcs)
  set(sim_libs)
  foreach(m mem sch buf sm bt tmp)
    get_target_property(m_srcs ${m} SOURCES)
    list(TRANSFORM m_srcs PREPEND ${CMAKE_SOURCE_DIR}/src/${m}/)
    list(APPEND sim_libs ${m_srcs})
  endforeach()
  add_executable(unit_txn_sim ${sim_srcs} ${CMAKE_SOURCE_DIR}/tests/unit/cn_test.c ${TXN_SOURCES} ${sim_libs})
  target_include_directories(unit_txn_sim PRIVATE ${CMAKE_SOURCE_DIR}/tests/unit ${CMAKE_SOURCE_DIR}/tests/unit/buf
                                                  ${CMAKE_SOURCE_DIR}/tests/unit/sm ${CMAKE_SOURCE_DIR}/tests/unit/bt
                                                  ${CMAKE_SOURCE_DIR}/tests/unit/txn ${CMAKE_CURRENT_SOURCE_DIR}
                                                  ${CMAKE_SOURCE_DIR}/src/buf ${CMAKE_SOURCE_DIR}/src/mem
                                                  ${CMAKE_SOURCE_DIR}/src/sch ${CMAKE_SOURCE_DIR}/src/sm
                                                  ${CMAKE_SOURCE_DIR}/src/bt ${CMAKE_SOURCE_DIR}/src/tmp)
  target_link_libraries(unit_txn_sim PRIVATE base fmt os_sim)
  target_compile_definitions(unit_txn_sim PRIVATE BUF_TEST_SIM)
  cn_add_test(unit_txn_sim)
endif()
