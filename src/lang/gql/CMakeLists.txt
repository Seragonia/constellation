add_library(lang_gql STATIC gq_names.c gq_program.c gq_frontend.c gq_grammar.c)
target_include_directories(lang_gql PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(lang_gql PUBLIC lang_opencypher)
cn_trap_ubsan(lang_gql DECODER)
cn_unit_tests(lang_gql lang_frontends)
if(TARGET unit_lang_gql)
  target_include_directories(unit_lang_gql PRIVATE ${CMAKE_SOURCE_DIR}/tests/unit/plan ${CMAKE_SOURCE_DIR}/tests/unit/buf
                                                  ${CMAKE_SOURCE_DIR}/src/plan ${CMAKE_SOURCE_DIR}/src/tmp
                                                  ${CMAKE_SOURCE_DIR}/src/buf)
  target_compile_definitions(unit_lang_gql PRIVATE CN_GQL_SAMPLES="${CMAKE_SOURCE_DIR}/refs/opengql/samples")
endif()
