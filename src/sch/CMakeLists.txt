add_library(sch INTERFACE)
target_include_directories(sch INTERFACE ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(sch INTERFACE base os fmt mem)
cn_unit_tests(sch)
