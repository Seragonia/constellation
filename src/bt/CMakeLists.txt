set(BT_SOURCES bt_page.c bt_write.c bt_cursor.c bt_meta.c bt_build.c bt_maint.c lob.c bt_check.c)
add_library(bt STATIC ${BT_SOURCES})
target_include_directories(bt PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(bt PUBLIC base os fmt mem sch buf sm tmp)
cn_trap_ubsan(bt DECODER)
cn_unit_tests(bt)
if(TARGET unit_bt)
  target_include_directories(unit_bt PRIVATE ${CMAKE_SOURCE_DIR}/tests/unit/buf ${CMAKE_SOURCE_DIR}/tests/unit/sm
                                             ${CMAKE_SOURCE_DIR}/src/buf)
endif()

# Fault tests: mem, sch, buf, sm, tmp and bt built again on the simulated OS.
file(GLOB sim_srcs CONFIGURE_DEPENDS ${CMAKE_SOURCE_DIR}/tests/unit/bt_sim/*.c)
if(sim_srcs)
  set(sim_libs)
  foreach(lib mem sch buf sm)
    get_target_property(lib_srcs ${lib} SOURCES)
    list(TRANSFORM lib_srcs PREPEND ${CMAKE_SOURCE_DIR}/src/${lib}/)
    list(APPEND sim_libs ${lib_srcs})
  endforeach()
  # tmp is configured after bt, so its sources are listed here.
  file(GLOB tmp_srcs CONFIGURE_DEPENDS ${CMAKE_SOURCE_DIR}/src/tmp/*.c)
  list(APPEND sim_libs ${tmp_srcs})
  add_executable(unit_bt_sim ${sim_srcs} ${CMAKE_SOURCE_DIR}/tests/unit/cn_test.c ${BT_SOURCES} ${sim_libs})
  target_include_directories(unit_bt_sim PRIVATE ${CMAKE_SOURCE_DIR}/tests/unit ${CMAKE_SOURCE_DIR}/tests/unit/buf
                                                 ${CMAKE_SOURCE_DIR}/tests/unit/sm ${CMAKE_SOURCE_DIR}/tests/unit/bt
                                                 ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_SOURCE_DIR}/src/buf
                                                 ${CMAKE_SOURCE_DIR}/src/mem ${CMAKE_SOURCE_DIR}/src/sch
                                                 ${CMAKE_SOURCE_DIR}/src/sm ${CMAKE_SOURCE_DIR}/src/tmp)
  target_link_libraries(unit_bt_sim PRIVATE base fmt os_sim)
  target_compile_definitions(unit_bt_sim PRIVATE BUF_TEST_SIM)
  cn_add_test(unit_bt_sim)
endif()
