add_library(fmt INTERFACE)
target_include_directories(fmt INTERFACE ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(fmt INTERFACE base)
cn_unit_tests(fmt)
