add_library(lang_graphql STATIC parse.c names.c schema.c model.c validate.c introspect.c lower.c frontend.c grammar.c)
target_include_directories(lang_graphql PUBLIC ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_SOURCE_DIR}/src/exec
                                               ${CMAKE_SOURCE_DIR}/src/store ${CMAKE_SOURCE_DIR}/src/txn)
target_link_libraries(lang_graphql PUBLIC lang val store)
cn_trap_ubsan(lang_graphql DECODER)
cn_unit_tests(lang_graphql)
if(TARGET unit_lang_graphql)
  target_include_directories(unit_lang_graphql PRIVATE ${CMAKE_SOURCE_DIR}/tests/unit/plan ${CMAKE_SOURCE_DIR}/tests/unit/buf
                                                      ${CMAKE_SOURCE_DIR}/src/plan ${CMAKE_SOURCE_DIR}/src/tmp
                                                      ${CMAKE_SOURCE_DIR}/src/buf ${CMAKE_SOURCE_DIR}/tests/unit/val)
  target_sources(unit_lang_graphql PRIVATE ${CMAKE_SOURCE_DIR}/tests/unit/val/val_lit.c)
  cn_timed_test(b_graphql_lower_large COMMAND unit_lang_graphql u_graphql_lower_large)
endif()
