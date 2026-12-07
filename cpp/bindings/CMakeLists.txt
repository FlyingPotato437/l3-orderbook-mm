# nanobind bindings: builds python/lob_mm/_lob_core*.so (importable with PYTHONPATH=python).
find_package(Python 3.9 COMPONENTS Interpreter Development.Module REQUIRED)

execute_process(
  COMMAND "${Python_EXECUTABLE}" -m nanobind --cmake_dir
  OUTPUT_VARIABLE LOB_NB_CMAKE_DIR
  OUTPUT_STRIP_TRAILING_WHITESPACE
  COMMAND_ERROR_IS_FATAL ANY)
list(APPEND CMAKE_PREFIX_PATH "${LOB_NB_CMAKE_DIR}")
find_package(nanobind CONFIG REQUIRED)

nanobind_add_module(_lob_core NB_STATIC py_lob.cpp)
target_link_libraries(_lob_core PRIVATE lob_core)

set(LOB_PY_PKG_DIR "${CMAKE_SOURCE_DIR}/python/lob_mm")
set_target_properties(_lob_core PROPERTIES
  LIBRARY_OUTPUT_DIRECTORY "${LOB_PY_PKG_DIR}"
  LIBRARY_OUTPUT_DIRECTORY_RELEASE "${LOB_PY_PKG_DIR}"
  LIBRARY_OUTPUT_DIRECTORY_DEBUG "${LOB_PY_PKG_DIR}")
