add_library(lang STATIC lang_bind.c lang_columns.c lang_compile.c lang_expr.c lang_rewrite.c lang_scan.c lang_signature.c)
target_include_directories(lang PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_include_directories(lang PRIVATE ${CMAKE_SOURCE_DIR}/src/exec)
target_link_libraries(lang PRIVATE exec store txn val)
target_link_libraries(lang PUBLIC plan bt)
cn_trap_ubsan(lang DECODER)
cn_unit_tests(lang)
if(TARGET unit_lang)
  target_include_directories(unit_lang PRIVATE ${CMAKE_SOURCE_DIR}/tests/unit/buf ${CMAKE_SOURCE_DIR}/src/tmp
                                               ${CMAKE_SOURCE_DIR}/src/buf ${CMAKE_SOURCE_DIR}/src/exec)
  target_link_libraries(unit_lang PRIVATE store txn val)
endif()

# Each front end owns its directory and its CMakeLists.
foreach(frontend opencypher gremlin sparql graphql gql)
  if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/${frontend}/CMakeLists.txt)
    add_subdirectory(${frontend})
  endif()
endforeach()

# lang_frontend_find: a front end is listed once its directory defines its frontend object.
add_library(lang_frontends STATIC frontends.c)
target_link_libraries(lang_frontends PUBLIC lang)
set(CN_FRONTEND_FILES opencypher/cy_frontend.c gremlin/frontend.c sparql/frontend.c graphql/frontend.c gql/gq_frontend.c)
foreach(frontend opencypher gremlin sparql graphql gql)
  list(POP_FRONT CN_FRONTEND_FILES file)
  string(TOUPPER ${frontend} upper)
  if(TARGET lang_${frontend} AND EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/${file})
    target_compile_definitions(lang_frontends PRIVATE CN_FRONTEND_${upper})
    target_link_libraries(lang_frontends PUBLIC lang_${frontend})
  endif()
endforeach()
# lang calls lang_frontend_find and the front ends call lang: a cycle of static libraries the linker walks twice.
target_link_libraries(lang PRIVATE lang_frontends)
set_property(TARGET lang PROPERTY LINK_INTERFACE_MULTIPLICITY 3)
# The front-end table tests link every built front end, so a front end mid-edit cannot break unit_lang.
add_executable(unit_lang_frontends ${CMAKE_SOURCE_DIR}/tests/unit/lang_frontends/frontends.c ${CMAKE_SOURCE_DIR}/tests/unit/cn_test.c)
target_include_directories(unit_lang_frontends PRIVATE ${CMAKE_SOURCE_DIR}/tests/unit)
target_link_libraries(unit_lang_frontends PRIVATE lang lang_frontends exec store txn val bt)
target_include_directories(unit_lang_frontends PRIVATE ${CMAKE_SOURCE_DIR}/tests/unit/plan ${CMAKE_SOURCE_DIR}/tests/unit/buf
                                                       ${CMAKE_SOURCE_DIR}/src/tmp ${CMAKE_SOURCE_DIR}/src/buf ${CMAKE_SOURCE_DIR}/src/exec)
cn_add_test(unit_lang_frontends)
# Statements end to end: lang, opt and exec over exec's store test double; store_stubs.c stands in for the store and
# transaction calls the double lacks, so no real store object is linked beside it.
file(GLOB CN_EXEC_LANG_TESTS CONFIGURE_DEPENDS ${CMAKE_SOURCE_DIR}/tests/unit/exec_lang/*.c)
if(CN_EXEC_LANG_TESTS AND TARGET lang_opencypher)
  add_executable(unit_exec_lang ${CN_EXEC_LANG_TESTS} ${CMAKE_SOURCE_DIR}/tests/unit/exec/store_double.c
                                ${CMAKE_SOURCE_DIR}/tests/unit/cn_test.c)
  target_include_directories(unit_exec_lang PRIVATE ${CMAKE_SOURCE_DIR}/tests/unit ${CMAKE_SOURCE_DIR}/tests/unit/exec
                                                    ${CMAKE_SOURCE_DIR}/tests/unit/buf ${CMAKE_SOURCE_DIR}/src/tmp
                                                    ${CMAKE_SOURCE_DIR}/src/buf)
  target_link_libraries(unit_exec_lang PRIVATE lang lang_frontends opt exec)
  target_compile_definitions(unit_exec_lang PRIVATE EXEC_TEST_STORE_DOUBLE)
  cn_add_test(unit_exec_lang)
endif()
