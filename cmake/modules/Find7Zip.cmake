# SPDX-FileCopyrightText: Copyright (c) Marcus Holland-Moritz
# SPDX-License-Identifier: MIT
#
# Find the 7-Zip command-line executable (7zz or 7z).
#
# 7Zip_EXECUTABLE - path to the executable
# 7Zip_VERSION    - version reported by the executable
# 7Zip_FOUND      - whether a usable executable was found
# 7Zip::7Zip      - imported executable target

include(FindPackageHandleStandardArgs)

function(_7zip_get_version executable version)
  execute_process(
    COMMAND "${executable}" i
    RESULT_VARIABLE result
    OUTPUT_VARIABLE output
    ERROR_QUIET
    TIMEOUT 10)

  unset(found_version)
  if(result STREQUAL "0" AND output MATCHES "Formats:")
    if(output MATCHES "7-Zip([ \t]+\\([^)]*\\)|[ \t]+\\[[^]]*\\])?[ \t]+([0-9]+\\.[0-9]+(\\.[0-9]+)?)")
      set(found_version "${CMAKE_MATCH_2}")
    endif()
  endif()

  set(${version} "${found_version}" PARENT_SCOPE)
endfunction()

function(_7zip_validate result executable)
  _7zip_get_version("${executable}" version)
  if(version)
    find_package_check_version("${version}" suitable HANDLE_VERSION_RANGE)
    if(suitable)
      return()
    endif()
  endif()
  set(${result} FALSE PARENT_SCOPE)
endfunction()

set(_7zip_hints)
if(CMAKE_HOST_WIN32)
  foreach(dir "$ENV{ProgramFiles}" "$ENV{ProgramW6432}")
    if(dir)
      list(APPEND _7zip_hints "${dir}/7-Zip")
    endif()
  endforeach()
endif()

find_program(7Zip_EXECUTABLE NAMES 7zz 7z
  NO_CMAKE_FIND_ROOT_PATH NO_CMAKE_PATH
  HINTS ${_7zip_hints}
  VALIDATOR _7zip_validate
  DOC "7-Zip command-line executable")
unset(_7zip_hints)

unset(7Zip_VERSION)
if(7Zip_EXECUTABLE)
  # find_program does not validate cached or explicitly supplied paths.
  _7zip_get_version("${7Zip_EXECUTABLE}" 7Zip_VERSION)
endif()

find_package_handle_standard_args(7Zip
  REQUIRED_VARS 7Zip_EXECUTABLE 7Zip_VERSION
  VERSION_VAR 7Zip_VERSION
  HANDLE_VERSION_RANGE)

mark_as_advanced(7Zip_EXECUTABLE)

if(7Zip_FOUND AND NOT TARGET 7Zip::7Zip)
  add_executable(7Zip::7Zip IMPORTED)
  set_target_properties(7Zip::7Zip PROPERTIES
    IMPORTED_LOCATION "${7Zip_EXECUTABLE}")
endif()
