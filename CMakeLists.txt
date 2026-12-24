cmake_minimum_required(VERSION 3.28)
# The LLVM Windows archive ships the archiver only as llvm-lib, the same program under another name.
set(CN_LLVM_BIN ${CMAKE_SOURCE_DIR}/tools/llvm/bin)
if(WIN32 AND NOT EXISTS ${CN_LLVM_BIN}/llvm-ar.exe AND EXISTS ${CN_LLVM_BIN}/llvm-lib.exe)
  file(COPY_FILE ${CN_LLVM_BIN}/llvm-lib.exe ${CN_LLVM_BIN}/llvm-ar.exe)
endif()
if(EXISTS ${CN_LLVM_BIN}/llvm-ar.exe)
  set(CMAKE_AR ${CN_LLVM_BIN}/llvm-ar.exe CACHE FILEPATH "" FORCE)
endif()
project(constellation C)
set(CN_SANITIZE "" CACHE STRING "Sanitizer build: empty or asan")
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
include(build/flags.cmake)
enable_testing()

# Tests get the sanitizer DLL directory on PATH, so Windows never shows a missing-DLL dialog.
file(GLOB CN_SANITIZER_DLL_DIR ${CMAKE_SOURCE_DIR}/tools/llvm/lib/clang/*/lib/windows)
# cn_add_test(name [COMMAND ... other add_test arguments]): every test goes through here, for the PATH and timeout.
function(cn_add_test name)
  if(ARGN)
    add_test(NAME ${name} ${ARGN})
  else()
    add_test(NAME ${name} COMMAND ${name})
  endif()
  # A hang fails within 15 minutes; hosted CI machines run some suites several times slower than a desktop.
  set_tests_properties(${name} PROPERTIES TIMEOUT 900)
  if(CN_SANITIZER_DLL_DIR)
    set_tests_properties(${name} PROPERTIES ENVIRONMENT_MODIFICATION "PATH=path_list_prepend:${CN_SANITIZER_DLL_DIR}")
  endif()
endfunction()

# cn_timed_test(name COMMAND ...): with -DCN_BENCH=ON only, a b_ entry that runs a suite with CN_TIMED set, so its
# elapsed-time bounds are checked (cn_test_timed); a default run never depends on how busy the machine is.
option(CN_BENCH "Register the b_ tests, which check elapsed-time bounds" OFF)
function(cn_timed_test name)
  if(CN_BENCH)
    cn_add_test(${name} ${ARGN})
    set_tests_properties(${name} PROPERTIES ENVIRONMENT CN_TIMED=1 RUN_SERIAL TRUE)
  endif()
endfunction()

# Unit tests: tests/unit/<module>/*.c build one executable per module, linked to the module.
set(CN_TEST_MAIN ${CMAKE_SOURCE_DIR}/tests/unit/cn_test.c ${CMAKE_SOURCE_DIR}/tests/unit/cn_test_os.c)
function(cn_unit_tests module)
  file(GLOB srcs CONFIGURE_DEPENDS ${CMAKE_SOURCE_DIR}/tests/unit/${module}/*.c)
  if(srcs)
    add_executable(unit_${module} ${srcs} ${CN_TEST_MAIN})
    target_include_directories(unit_${module} PRIVATE ${CMAKE_SOURCE_DIR}/tests/unit)
    target_link_libraries(unit_${module} PRIVATE ${module} ${ARGN})
    cn_add_test(unit_${module})
  endif()
endfunction()

# One library per module directory under src/, added once the module exists.
set(CN_MODULES third_party base os os_sim mem sch buf fmt sm bt tmp sort pc val lob log txn store ckpt exec plan opt lang alg fts vec ld io api cli)
foreach(m IN LISTS CN_MODULES)
  if(EXISTS ${CMAKE_SOURCE_DIR}/src/${m}/CMakeLists.txt)
    add_subdirectory(src/${m})
  endif()
endforeach()


# Models: each tests/models/<name>.c runs twice; the CN_MODEL_BROKEN build must fail.
file(GLOB CN_MODEL_SRCS CONFIGURE_DEPENDS ${CMAKE_SOURCE_DIR}/tests/models/*.c)
foreach(src IN LISTS CN_MODEL_SRCS)
  get_filename_component(name ${src} NAME_WE)
  add_executable(model_${name} ${src})
  target_compile_definitions(model_${name} PRIVATE CN_MODEL_BROKEN=0)
  cn_add_test(model_${name})
  add_executable(model_${name}_broken ${src})
  target_compile_definitions(model_${name}_broken PRIVATE CN_MODEL_BROKEN=1)
  cn_add_test(model_${name}_broken)
  set_tests_properties(model_${name}_broken PROPERTIES WILL_FAIL TRUE)
endforeach()
# checkpoint_recovery also breaks each rule of its unreadable-sector and halt cases alone; each twin must fail.
foreach(rule RANGE 2 8)
  add_executable(model_checkpoint_recovery_broken${rule} ${CMAKE_SOURCE_DIR}/tests/models/checkpoint_recovery.c)
  target_compile_definitions(model_checkpoint_recovery_broken${rule} PRIVATE CN_MODEL_BROKEN=${rule})
  cn_add_test(model_checkpoint_recovery_broken${rule})
  set_tests_properties(model_checkpoint_recovery_broken${rule} PROPERTIES WILL_FAIL TRUE)
endforeach()

# Test data generator, used by unit tests and the harness.
if(EXISTS ${CMAKE_SOURCE_DIR}/tests/harness/gen/CMakeLists.txt)
  add_subdirectory(tests/harness/gen)
endif()

# Conformance adapters (TCK and others); per-feature TCK tests only with -DCN_TCK=ON.
if(EXISTS ${CMAKE_SOURCE_DIR}/tests/harness/adapters/CMakeLists.txt)
  add_subdirectory(tests/harness/adapters)
endif()

# Java and Python bindings, built when a JDK or Python 3.11 is found.
add_subdirectory(bindings)
