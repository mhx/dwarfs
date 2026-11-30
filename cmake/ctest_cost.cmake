# SPDX-FileCopyrightText: Copyright (c) Marcus Holland-Moritz
# SPDX-License-Identifier: MIT

set(DWARFS_CTEST_COST_DIR "" CACHE PATH "Directory for persistent CI test timing seeds (empty disables)")

set(_ctest_seed_dir "")
set(_ctest_seed_python "")

if(DWARFS_CTEST_COST_DIR)
  find_package(Python3 3.8 QUIET COMPONENTS Interpreter)
  if(Python3_Interpreter_FOUND)
    set(_ctest_seed_python "${Python3_EXECUTABLE}")
    # Split builds share a CI matrix entry but have different test inventories.
    # CI supplies a directory specific to the runner and matrix entry.
    set(_ctest_seed_dir "${DWARFS_CTEST_COST_DIR}/lib-${WITH_LIBDWARFS}_tools-${WITH_TOOLS}_fuse-${WITH_FUSE_DRIVER}")
  else()
    message(WARNING "Python 3.8+ not found; persistent CTest timing seeds disabled")
  endif()
endif()

add_custom_target(test_ci
  COMMAND "${CMAKE_COMMAND}"
    "-DCTEST_COMMAND=${CMAKE_CTEST_COMMAND}"
    "-DCTEST_VERSION=${CMAKE_VERSION}"
    "-DTEST_CONFIG=$<CONFIG>"
    "-DSEED_DIR=${_ctest_seed_dir}"
    "-DPYTHON_EXECUTABLE=${_ctest_seed_python}"
    -P "${CMAKE_CURRENT_LIST_DIR}/run_ci_tests.cmake"
  WORKING_DIRECTORY "${CMAKE_BINARY_DIR}"
  USES_TERMINAL
  VERBATIM
)
