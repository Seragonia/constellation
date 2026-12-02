add_library(tgen STATIC tgen_edges.c tgen_rng.c tgen_values.c)
target_include_directories(tgen PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(tgen PUBLIC base)
cn_trap_ubsan(tgen)
cn_unit_tests(tgen)

add_executable(tgen_cli tgen_main.c)
target_link_libraries(tgen_cli PRIVATE tgen)
set_target_properties(tgen_cli PROPERTIES OUTPUT_NAME tgen)
