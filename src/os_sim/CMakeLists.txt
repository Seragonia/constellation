add_library(os_sim STATIC os_sim_dir.c os_sim_file.c os_sim_io.c os_sim_mem.c os_sim_path.c os_sim_runtime.c
            os_sim_store.c os_sim_thread.c)
# Engine modules include os.h from the real layer's directory and link either library unchanged.
target_include_directories(os_sim PUBLIC ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_SOURCE_DIR}/src/os)
target_link_libraries(os_sim PUBLIC base)
if(NOT WIN32)
  find_package(Threads REQUIRED)
  target_link_libraries(os_sim PUBLIC Threads::Threads)
endif()
cn_unit_tests(os_sim)
