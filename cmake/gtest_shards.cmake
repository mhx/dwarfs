# SPDX-FileCopyrightText: Copyright (c) Marcus Holland-Moritz
# SPDX-License-Identifier: MIT

option(DWARFS_GTEST_USE_SHARDS "Enable the default Google Test shard filter" OFF)
set(DWARFS_GTEST_SHARD_FILTER "" CACHE STRING
    "Custom positive Google Test shard filter (overrides the default if nonempty)")

if(DWARFS_GTEST_USE_SHARDS AND "${DWARFS_GTEST_SHARD_FILTER}" STREQUAL "")
  set(default_shard_patterns
    # short-lived, high frequency tests
    "*packed_int_vec*.*"
    "index_based_span*.*"
    "dwarfs/dwarfsck_badfs.*"

    # cheap unit tests
    "checksum_test/*.*"
    "superblock_editor_test.*"
    "boxed_endian_test/*.*"
    "convert_test/*.*"
    "chunked_append_only_vector_test.*"
    "dense_map_index_test/*.*"
    "glob_matcher_test.*"
    "small_fifo_test/*.*"
    "stable_jagged_vector.*"
    "string_keyed_map_test/*.*"
    "dense_value_index_string_policy_test/*.*"
    "global_metadata_test.*"

    # a few more cheap tests
    "compact_reader.*"
    "compact_writer.*"
    "field_ref.*"
    "optional_field_ref.*"
    "json_writer.*"
    "varint*.*"
    "FrozenDataInspection.*"
    "FrozenSchema.*"
    "pcmaudio_error_test*.*"
  )

  list(JOIN default_shard_patterns ":" DWARFS_GTEST_SHARD_FILTER)
  unset(default_shard_patterns)
endif()

# https://gitlab.kitware.com/cmake/cmake/-/work_items/27939
if(CMAKE_VERSION VERSION_EQUAL 4.4.0)
  set(CMAKE_GTEST_DISCOVER_TESTS_DISCOVERY_MODE PRE_TEST)
elseif(NOT CMAKE_GTEST_DISCOVER_TESTS_DISCOVERY_MODE)
  set(CMAKE_GTEST_DISCOVER_TESTS_DISCOVERY_MODE POST_BUILD)
endif()

get_property(multi_config GLOBAL PROPERTY GENERATOR_IS_MULTI_CONFIG)
if(multi_config)
  set(CMAKE_GTEST_DISCOVER_TESTS_DISCOVERY_MODE PRE_TEST)
endif()

if(NOT "${DWARFS_GTEST_SHARD_FILTER}" STREQUAL "")
  if(NOT DWARFS_GTEST_SHARD_FILTER MATCHES "^[a-zA-Z0-9_./*?]+(:[a-zA-Z0-9_./*?]+)*$")
    message(FATAL_ERROR "DWARFS_GTEST_SHARD_FILTER must be a colon-separated positive Google Test filter")
  endif()

  find_package(Python3 3.8 REQUIRED COMPONENTS Interpreter)

  # never inherit an external gtest shard assignment
  set(setup "${CMAKE_CURRENT_BINARY_DIR}/gtest-shards/setup.cmake")
  file(WRITE "${setup}" "set(ENV{GTEST_TOTAL_SHARDS} 1)\nset(ENV{GTEST_SHARD_INDEX} 0)\n")
  set_property(DIRECTORY APPEND PROPERTY TEST_INCLUDE_FILES "${setup}")
endif()

if(NOT Python3_Interpreter_FOUND)
  find_package(Python3 3.8 QUIET COMPONENTS Interpreter)
endif()

# Generate a test summary if Python is available.
if(Python3_Interpreter_FOUND)
  add_custom_target(test_summary
    COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_LIST_DIR}/gtest_shards.py"
      summary -- "${CMAKE_CTEST_COMMAND}" -C "$<CONFIG>"
    WORKING_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}"
    USES_TERMINAL
    VERBATIM
  )
endif()

function(dwarfs_discover_tests target suffix)
  set(env ${GTEST_COMMON_ENVIRONMENT} ${ARGN})
  set(filter_args)
  set(suffix_args)

  if(NOT "${suffix}" STREQUAL "")
    list(APPEND suffix_args TEST_SUFFIX "${suffix}")
  endif()

  set(extra_properties)

  if(NOT "${DWARFS_GTEST_SHARD_FILTER}" STREQUAL "")
    list(APPEND filter_args TEST_FILTER "*-${DWARFS_GTEST_SHARD_FILTER}")
    list(APPEND extra_properties FAIL_REGULAR_EXPRESSION "Running 0 tests from 0 test suites")
    list(APPEND env GTEST_TOTAL_SHARDS=1 GTEST_SHARD_INDEX=0)
  endif()

  # Keep standard CMake discovery and display names for individual cases.
  if(env)
    # Older GoogleTestAddTests.cmake expands the property list once more,
    # CMake 4.4+ joins the parsed property arguments instead.
    if(CMAKE_VERSION VERSION_LESS 4.4)
      string(REPLACE ";" "\\\\;" env_arg "${env}")
    else()
      string(REPLACE ";" "\\;" env_arg "${env}")
    endif()
    list(APPEND extra_properties ENVIRONMENT "${env_arg}")
  endif()

  gtest_discover_tests(${target}
    DISCOVERY_MODE ${CMAKE_GTEST_DISCOVER_TESTS_DISCOVERY_MODE}
    DISCOVERY_TIMEOUT 120
    ${suffix_args}
    ${filter_args}
    PROPERTIES ${extra_properties})

  set(base "${CMAKE_CURRENT_BINARY_DIR}/gtest-shards/${target}${suffix}")
  set(discover_script "${base}-$<CONFIG>-discover.cmake")
  set(shard_file "${base}-$<CONFIG>-tests.cmake")
  set(stamp "${base}-$<CONFIG>-post-build.stamp")
  set(helper "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/gtest_shards.py")
  set(discover_content "# ${CMAKE_GTEST_DISCOVER_TESTS_DISCOVERY_MODE}\n")
  set(dependencies "${discover_script}")
  set(byproducts "${stamp}")

  if(NOT "${DWARFS_GTEST_SHARD_FILTER}" STREQUAL "")
    # Match CMake's normal test launcher and cross-compilation handling.
    set(executor "$<TARGET_PROPERTY:${target},TEST_LAUNCHER>")

    if(CMAKE_CROSSCOMPILING)
      list(APPEND executor "$<TARGET_PROPERTY:${target},CROSSCOMPILING_EMULATOR>")
    endif()

    list(APPEND executor "$<TARGET_FILE:${target}>")

    string(APPEND discover_content
"set(executor [==[${executor}]==])
execute_process(COMMAND [==[${Python3_EXECUTABLE}]==] [==[${helper}]==] discover
  [==[${DWARFS_GTEST_SHARD_FILTER}]==] [==[${target}]==] [==[${suffix}]==] [==[${env}]==]
  [==[${shard_file}]==] -- \${executor}
  WORKING_DIRECTORY [==[${CMAKE_CURRENT_BINARY_DIR}]==]
  COMMAND_ERROR_IS_FATAL ANY)
")

    list(APPEND dependencies "${helper}")
    list(APPEND byproducts "${shard_file}")
  endif()

  if(CMAKE_GTEST_DISCOVER_TESTS_DISCOVERY_MODE STREQUAL "POST_BUILD")
    # The stamp is written only after ordinary discovery and batching both
    # succeed. Do this even with an empty filter, to catch stale complements
    # when batching is switched off without rebuilding.
    string(APPEND discover_content "file(TOUCH [==[${stamp}]==])\n")
    add_custom_command(TARGET ${target} POST_BUILD
      BYPRODUCTS ${byproducts}
      COMMAND "${CMAKE_COMMAND}" -P "${discover_script}"
      VERBATIM)
    set_property(TARGET ${target} APPEND PROPERTY LINK_DEPENDS ${dependencies})

    set(include_content
"if(NOT EXISTS [==[${stamp}]==] OR
   NOT [==[${stamp}]==] IS_NEWER_THAN [==[${discover_script}]==] OR
   NOT [==[${stamp}]==] IS_NEWER_THAN [==[$<TARGET_FILE:${target}>]==])
  message(FATAL_ERROR \"Stale Google Test discovery for ${target}${suffix}; rebuild before running CTest.\")
endif()
")

    if(NOT "${DWARFS_GTEST_SHARD_FILTER}" STREQUAL "")
      string(APPEND include_content
"if(NOT EXISTS [==[${shard_file}]==] OR
   NOT [==[${stamp}]==] IS_NEWER_THAN [==[${helper}]==])
  message(FATAL_ERROR \"Stale Google Test shards for ${target}${suffix}; rebuild before running CTest.\")
endif()
include([==[${shard_file}]==])
")
    endif()
  elseif(NOT "${DWARFS_GTEST_SHARD_FILTER}" STREQUAL "")
    set(include_content
"if(NOT EXISTS [==[${shard_file}]==] OR
   NOT [==[${shard_file}]==] IS_NEWER_THAN [==[$<TARGET_FILE:${target}>]==] OR
   NOT [==[${shard_file}]==] IS_NEWER_THAN [==[${discover_script}]==] OR
   NOT [==[${shard_file}]==] IS_NEWER_THAN [==[${helper}]==])
  include([==[${discover_script}]==])
endif()
include([==[${shard_file}]==])
")
  else()
    set(include_content "")
  endif()

  file(GENERATE OUTPUT "${discover_script}" CONTENT "${discover_content}")

  if(multi_config)
    set(include_file "${base}-$<CONFIG>-include.cmake")
    file(WRITE "${base}-include.cmake"
      "include(\"${base}-\${CTEST_CONFIGURATION_TYPE}-include.cmake\")\n")
  else()
    set(include_file "${base}-include.cmake")
  endif()

  file(GENERATE OUTPUT "${include_file}" CONTENT "${include_content}")
  set_property(DIRECTORY APPEND PROPERTY TEST_INCLUDE_FILES "${base}-include.cmake")
endfunction()
