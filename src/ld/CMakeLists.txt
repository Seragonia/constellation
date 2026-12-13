set(LD_SOURCES ld_append.c ld_export.c ld_job.c ld_keymap.c ld_names.c ld_op.c ld_pass_nodes.c ld_pass_parse.c ld_pass_quads.c ld_pass_rels.c ld_publish.c ld_sort.c ld_spec.c ld_stream.c)
add_library(ld STATIC ${LD_SOURCES})
target_include_directories(ld PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(ld PUBLIC io store txn sort tmp exec val)
cn_trap_ubsan(ld)
cn_unit_tests(ld)
# The store and transaction fixtures of the index tests: a real store over the simulated file system.
if(TARGET unit_ld)
  target_include_directories(unit_ld PRIVATE ${CMAKE_SOURCE_DIR}/tests/unit/buf ${CMAKE_SOURCE_DIR}/tests/unit/sm
                                             ${CMAKE_SOURCE_DIR}/tests/unit/bt ${CMAKE_SOURCE_DIR}/tests/unit/txn
                                             ${CMAKE_SOURCE_DIR}/tests/unit/tmp ${CMAKE_SOURCE_DIR}/src/txn
                                             $<TARGET_PROPERTY:exec,INTERFACE_INCLUDE_DIRECTORIES>
                                             $<TARGET_PROPERTY:io,INTERFACE_INCLUDE_DIRECTORIES>)
endif()
