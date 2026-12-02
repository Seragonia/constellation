add_library(os STATIC os_clock.c os_dir.c os_entropy.c os_file.c os_io.c os_machine.c os_mem.c os_path.c os_process.c os_runtime.c
            os_std.c os_thread.c)
target_include_directories(os PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(os PUBLIC base PRIVATE ntdll bcrypt synchronization)
cn_unit_tests(os)
if(TARGET unit_os)
  target_compile_definitions(unit_os PRIVATE CN_OS_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
  # The tests read security descriptors back; the module itself never links advapi32.
  target_link_libraries(unit_os PRIVATE advapi32)
endif()
