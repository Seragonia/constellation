# The abi3 extension inside the constellation package, copied into the build tree for the tests.
set(CN_PY_PACKAGE ${CMAKE_CURRENT_BINARY_DIR}/constellation)
Python_add_library(_constellation MODULE USE_SABI 3.11 WITH_SOABI _constellation.c)
target_include_directories(_constellation PRIVATE ${CN_BIND_COMMON} ${CMAKE_SOURCE_DIR}/include)
target_link_libraries(_constellation PRIVATE ${CN_ENGINE})
set_target_properties(_constellation PROPERTIES LIBRARY_OUTPUT_DIRECTORY ${CN_PY_PACKAGE}
                                                RUNTIME_OUTPUT_DIRECTORY ${CN_PY_PACKAGE})
file(GLOB CN_PY_SRCS CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/constellation/*.py)
add_custom_command(
  OUTPUT ${CN_PY_PACKAGE}/.copied
  COMMAND ${CMAKE_COMMAND} -E copy ${CN_PY_SRCS} ${CN_PY_PACKAGE}
  COMMAND ${CMAKE_COMMAND} -E touch ${CN_PY_PACKAGE}/.copied
  DEPENDS ${CN_PY_SRCS}
  VERBATIM)
add_custom_target(constellation_py ALL DEPENDS ${CN_PY_PACKAGE}/.copied _constellation)

# One pytest run per test file; the wheel test also imports the abi3 wheel into Python 3.13 when it is installed.
file(GLOB CN_PY_TESTS CONFIGURE_DEPENDS ${CN_BIND_TESTS}/python/test_*.py)
foreach(t IN LISTS CN_PY_TESTS)
  get_filename_component(name ${t} NAME_WE)
  cn_add_test(py_${name} COMMAND ${Python_EXECUTABLE} -m pytest -q -p no:cacheprovider ${t})
  set_property(TEST py_${name} APPEND PROPERTY ENVIRONMENT
               "PYTHONPATH=${CMAKE_CURRENT_BINARY_DIR}" "PYTHONDONTWRITEBYTECODE=1")
endforeach()
if(TARGET constellation_jni AND TEST py_test_wheel)
  set_property(TEST py_test_wheel APPEND PROPERTY ENVIRONMENT "CN_JNI_LIBRARY=$<TARGET_FILE:constellation_jni>")
endif()
