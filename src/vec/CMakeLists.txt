add_library(vec STATIC vec.c vec_big.c vec_index.c vec_ivf.c vec_proc.c vec_schema.c vec_topk.c)
target_include_directories(vec PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
# The search procedures register in exec's function table and report through its errors.
target_link_libraries(vec PUBLIC base fmt fts mem pc sort store tmp val PRIVATE exec)
cn_trap_ubsan(vec DECODER)
cn_unit_tests(vec)
# The large-value tests run on the tmp tests' temp space and buffer pool.
target_include_directories(unit_vec PRIVATE ${CMAKE_SOURCE_DIR}/tests/unit/tmp ${CMAKE_SOURCE_DIR}/tests/unit/buf
                                            ${CMAKE_SOURCE_DIR}/src/buf)
