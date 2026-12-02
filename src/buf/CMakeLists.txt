add_library(buf INTERFACE)
target_include_directories(buf INTERFACE ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(buf INTERFACE base os fmt mem sch)
cn_unit_tests(buf)
