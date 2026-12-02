# The per-database engine (api_engine.c) joins once ckpt lands; until then the unit tests link a double of it.
add_library(api STATIC api_conn.c api_error.c api_handle.c api_runtime.c)
target_include_directories(api PUBLIC ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_CURRENT_SOURCE_DIR}/../../include)
target_compile_definitions(api PUBLIC CN_BUILDING)
target_link_libraries(api PUBLIC sch mem os base)
cn_trap_ubsan(api)
cn_unit_tests(api)

# The public headers as C11 -pedantic and as C++17 (u_api_header_c11_cxx17).
set(CN_HEADER_CHECK ${CMAKE_CURRENT_SOURCE_DIR}/../../tests/unit/api/header/header_check.c)
add_library(api_header_c11 OBJECT ${CN_HEADER_CHECK})
target_include_directories(api_header_c11 PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../../include)
target_compile_options(api_header_c11 PRIVATE -std=c11 -Wpedantic)
add_library(api_header_cxx17 OBJECT ${CN_HEADER_CHECK})
target_include_directories(api_header_cxx17 PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../../include)
target_compile_options(api_header_cxx17 PRIVATE -x c++ -std=c++17 -Wpedantic)
if(TARGET unit_api)
  add_dependencies(unit_api api_header_c11 api_header_cxx17)
endif()
