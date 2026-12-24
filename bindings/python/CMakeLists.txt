# The abi3 extension inside the constellation package, copied into the build tree for the tests; the same package over
# the test stub goes to test-stub, for the tests only.
file(GLOB CN_PY_SRCS CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/constellation/*.py)
file(GLOB CN_PY_TESTS CONFIGURE_DEPENDS ${CN_BIND_TESTS}/python/test_*.py)
foreach(variant IN ITEMS engine stub)
  if(variant STREQUAL "engine")
    set(target _constellation)
    set(engine api)
    set(root ${CMAKE_CURRENT_BINARY_DIR})
  else()
    set(target _constellation_stub)
    set(engine cn_stub)
    set(root ${CMAKE_CURRENT_BINARY_DIR}/test-stub)
  endif()
  set(package ${root}/constellation)
  Python_add_library(${target} MODULE USE_SABI 3.11 WITH_SOABI _constellation.c)
  target_include_directories(${target} PRIVATE ${CN_BIND_COMMON} ${CMAKE_SOURCE_DIR}/include)
  target_link_libraries(${target} PRIVATE ${engine})
  set_target_properties(${target} PROPERTIES OUTPUT_NAME _constellation LIBRARY_OUTPUT_DIRECTORY ${package}
                                             RUNTIME_OUTPUT_DIRECTORY ${package})
  add_custom_command(
    OUTPUT ${package}/.copied
    COMMAND ${CMAKE_COMMAND} -E copy ${CN_PY_SRCS} ${package}
    COMMAND ${CMAKE_COMMAND} -E touch ${package}/.copied
    DEPENDS ${CN_PY_SRCS}
    VERBATIM)
  add_custom_target(constellation_py_${variant} ALL DEPENDS ${package}/.copied ${target})

  # One pytest run per test file; the wheel test also imports the abi3 wheel into Python 3.13 when it is installed.
  foreach(t IN LISTS CN_PY_TESTS)
    get_filename_component(name ${t} NAME_WE)
    set(test py_${name})
    if(variant STREQUAL "stub")
      set(test py_${name}_stub)
    endif()
    cn_add_test(${test} COMMAND ${Python_EXECUTABLE} -m pytest -q -p no:cacheprovider ${t} WORKING_DIRECTORY ${root})
    set_property(TEST ${test} APPEND PROPERTY ENVIRONMENT "PYTHONPATH=${root}" "PYTHONDONTWRITEBYTECODE=1")
    if(variant STREQUAL "stub")
      set_property(TEST ${test} APPEND PROPERTY ENVIRONMENT "CN_BINDINGS_STUB=1")
    endif()
  endforeach()
endforeach()
if(TARGET constellation_jni AND TEST py_test_wheel)
  set_property(TEST py_test_wheel APPEND PROPERTY ENVIRONMENT "CN_JNI_LIBRARY=$<TARGET_FILE:constellation_jni>")
endif()
# What the package and the jar write, another process and the CLI read back.
if(TEST py_test_process)
  set_property(TEST py_test_process APPEND PROPERTY ENVIRONMENT "CN_CLI=$<TARGET_FILE:constellation>")
  if(TARGET constellation_jar)
    set_property(TEST py_test_process APPEND PROPERTY ENVIRONMENT "CN_JAR=${CN_JAR}" "CN_JAVA=${Java_JAVA_EXECUTABLE}")
  endif()
endif()
