# SPDX-FileCopyrightText: Copyright (c) Marcus Holland-Moritz
# SPDX-License-Identifier: MIT

cmake_minimum_required(VERSION 3.28)

set(args --progress --output-on-failure --output-junit ctest.xml)
if(NOT "$ENV{CTEST_PARALLEL_LEVEL}" STREQUAL "")
  list(APPEND args "-j$ENV{CTEST_PARALLEL_LEVEL}")
else()
  list(APPEND args -j)
endif()
if(NOT TEST_CONFIG STREQUAL "")
  list(APPEND args -C "${TEST_CONFIG}")
endif()

if(SEED_DIR)
  execute_process(
    COMMAND "${PYTHON_EXECUTABLE}" "${CMAKE_CURRENT_LIST_DIR}/ctest_cost.py"
      --seed "${SEED_DIR}/${TEST_CONFIG}/CTestCostData.txt"
      --ctest-version "${CTEST_VERSION}"
      -- "${CTEST_COMMAND}" ${args}
    COMMAND_ERROR_IS_FATAL ANY
  )
else()
  execute_process(COMMAND "${CTEST_COMMAND}" ${args} COMMAND_ERROR_IS_FATAL ANY)
endif()
