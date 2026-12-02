add_library(mem INTERFACE)
target_include_directories(mem INTERFACE ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(mem INTERFACE base os)
cn_unit_tests(mem)
