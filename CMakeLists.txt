#
# Copyright (c) Marcus Holland-Moritz
#
# This file is part of dwarfs.
#
# Permission is hereby granted, free of charge, to any person obtaining a copy
# of this software and associated documentation files (the “Software”), to deal
# in the Software without restriction, including without limitation the rights
# to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
# copies of the Software, and to permit persons to whom the Software is
# furnished to do so, subject to the following conditions:
#
# The above copyright notice and this permission notice shall be included in
# all copies or substantial portions of the Software.
#
# THE SOFTWARE IS PROVIDED “AS IS”, WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
# IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
# FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
# AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
# LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
# OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
# SOFTWARE.
#
# SPDX-License-Identifier: MIT
#

cmake_minimum_required(VERSION 3.28.0)

# Enable CMAKE_MSVC_RUNTIME_LIBRARY
cmake_policy(SET CMP0091 NEW)

project(dwarfs LANGUAGES CXX C)

include(ExternalProject)
include(CheckCXXSourceCompiles)

option(WITH_LIBDWARFS "build with libdwarfs" ON)
option(WITH_TOOLS "build with tools" ON)
option(WITH_FUSE_DRIVER "build with FUSE driver" ON)
option(WITH_DESKTOP_INTEGRATION "install mimetype and desktop integration" ON)
option(WITH_TESTS "build with tests" OFF)
option(WITH_BENCHMARKS "build with benchmarks" OFF)
option(WITH_ALL_BENCHMARKS "build with *all* benchmarks" OFF)
option(WITH_FUZZ "build with fuzzing binaries" OFF)
option(WITH_MAN_OPTION "build with --man option" ON)
option(ENABLE_PERFMON "enable performance monitor in all tools" ON)
option(TRY_ENABLE_FLAC "build with FLAC support" ON)
option(ENABLE_RICEPP "build with RICEPP compression support" ON)
option(TRY_ENABLE_BROTLI "build with BROTLI compression support" ON)
option(TRY_ENABLE_LZ4 "build with LZ4 compression support" ON)
option(TRY_ENABLE_LZMA "build with LZMA compression support" ON)
option(TRY_ENABLE_LIBMAGIC "build with libmagic support" ON)
option(TRY_ENABLE_ZXC "build with ZXC compression support" ON)
option(WITH_UNIVERSAL_BINARY "build with universal binary" OFF)
option(WITH_FUSE_EXTRACT_BINARY "build with fuse-extract binary" OFF)
option(WITH_PXATTR "build with pxattr binary" OFF)
option(WITH_EXAMPLE "build with example binary" OFF)
option(WITH_DEV_TOOLS "build with developer tools" OFF)
option(ENABLE_STACKTRACE "build with stack trace support" OFF)
option(ENABLE_DEBUG_LOGGING "enable debug/trace log levels in all tools" ON)
option(DISABLE_FILESYSTEM_EXTRACTOR_FORMAT "disable filesystem extractor format support" OFF)
option(DISABLE_CXA_DEMANGLE "disable cxa_demangle support" OFF)
option(BUILD_FSST_MAIN "build fsst_main application (dev-only)" OFF)
option(USE_SUBDIR_LIBARCHIVE "use local libarchive subdir (dev-only)" OFF)
option(ENABLE_BUILD_TIME_TRACE "enable Clang -ftime-trace" OFF)
option(FORCE_BUNDLED_BLAKE3 "always use the bundled BLAKE3 copy" OFF)
option(OPTIMIZE_FOR_SIZE "aggressively optimize for size" OFF)
if(APPLE)
  option(USE_HOMEBREW_LIBARCHIVE "use libarchive from homebrew" ON)
endif()
if(NOT WIN32)
  option(WITH_LEGACY_FUSE "build fuse2 driver even if we have fuse3" OFF)
  option(WITH_MAN_PAGES "build man pages" ON)
  option(ENABLE_ASAN "enable address sanitizer" OFF)
  option(ENABLE_TSAN "enable thread sanitizer" OFF)
  option(ENABLE_MSAN "enable memory sanitizer (requires fully instrumented dependencies)" OFF)
  option(ENABLE_UBSAN "enable undefined behaviour sanitizer" OFF)
  option(ENABLE_COVERAGE "enable code coverage" OFF)
  option(USE_JEMALLOC "build with jemalloc if available" ON)
  option(JEMALLOC_HAS_STATS "jemalloc was built with statistics support" ON)
  option(USE_MIMALLOC "build with mimalloc if available" OFF)
  option(PREFER_SYSTEM_GTEST "use system gtest if available" OFF)
  option(DISABLE_CCACHE "disable ccache" OFF)
  option(DISABLE_MOLD "disable mold" OFF)
  option(STATIC_BUILD_DO_NOT_USE "try static build (experimental)" OFF)
endif()

if(STATIC_BUILD_DO_NOT_USE AND NOT(WITH_LIBDWARFS AND WITH_TOOLS AND WITH_FUSE_DRIVER))
  message(FATAL_ERROR "STATIC_BUILD_DO_NOT_USE requires WITH_LIBDWARFS, WITH_TOOLS and WITH_FUSE_DRIVER")
endif()

if(USE_JEMALLOC AND USE_MIMALLOC)
  message(FATAL_ERROR "USE_JEMALLOC and USE_MIMALLOC are mutually exclusive")
endif()

if(WITH_ALL_BENCHMARKS)
  set(WITH_BENCHMARKS ON)
endif()

if(NOT WIN32)
  set(BASH_INSTALL_PATH "bash-completion/completions" CACHE STRING "Bash completion install dir")
  set(ZSH_INSTALL_PATH "zsh/site-functions" CACHE STRING "Zsh completion install dir")
endif()

set(DWARFS_CXX_STANDARD 23)

# Libraries that we can fetch on demand if necessary
#
# All of these libraries are header-only and not strictly required once
# libdwarfs is built. Only the range-v3 library is used to implement
# string splitting, but there's plenty of alternatives for that.
#
# We only use these libraries for building the binary targets, we won't
# install them.

set(BLAKE3_REQUIRED_VERSION 1.5.1)

set(GOOGLETEST_REQUIRED_VERSION 1.13.0)
set(GOOGLETEST_PREFERRED_VERSION 1.17.0)

set(RANGE_V3_REQUIRED_VERSION 0.12.0)
set(RANGE_V3_PREFERRED_VERSION 0.12.0)

set(PARALLEL_HASHMAP_REQUIRED_VERSION 1.3.8)
set(PARALLEL_HASHMAP_PREFERRED_VERSION 2.0.0)

set(BOOST_REQUIRED_VERSION 1.67.0)
set(LIBCRYPTO_REQUIRED_VERSION 3.0.0)
set(LIBLZ4_REQUIRED_VERSION 1.9.3)
set(LIBLZMA_REQUIRED_VERSION 5.2.5)
set(LIBBROTLI_REQUIRED_VERSION 1.0.9)
set(LIBZXC_REQUIRED_VERSION 1.0.1)
set(LIBARCHIVE_REQUIRED_VERSION 3.6.0)
set(LIBMAGIC_REQUIRED_VERSION 5.38)
set(ZSTD_REQUIRED_VERSION 1.4.8)
set(XXHASH_REQUIRED_VERSION 0.8.1)
set(FLAC_REQUIRED_VERSION 1.4.2)
set(JEMALLOC_REQUIRED_VERSION 5.2.1)
set(MIMALLOC_REQUIRED_VERSION 3.2)

if(DEFINED ENV{DWARFS_LOCAL_REPO_PATH})
  set(GOOGLETEST_GIT_REPO $ENV{DWARFS_LOCAL_REPO_PATH}/googletest)
  set(RANGE_V3_GIT_REPO $ENV{DWARFS_LOCAL_REPO_PATH}/range-v3)
  set(PARALLEL_HASHMAP_GIT_REPO $ENV{DWARFS_LOCAL_REPO_PATH}/parallel-hashmap)
else()
  set(GOOGLETEST_GIT_REPO https://github.com/google/googletest.git)
  set(RANGE_V3_GIT_REPO https://github.com/ericniebler/range-v3.git)
  set(PARALLEL_HASHMAP_GIT_REPO https://github.com/greg7mdp/parallel-hashmap.git)
endif()

if(APPLE)
  set(HOMEBREW_PREFIX_PATH "/opt/homebrew")
  set(TRY_RUN_INCLUDE_DIRECTORIES ${HOMEBREW_PREFIX_PATH}/include)
endif()

include(${CMAKE_SOURCE_DIR}/cmake/compile.cmake)
include(${CMAKE_SOURCE_DIR}/cmake/version.cmake)
include(${CMAKE_SOURCE_DIR}/cmake/detect_libstdcpp_version.cmake)

if(NOT PRJ_VERSION_FULL)
  message(FATAL_ERROR "PRJ_VERSION_FULL is not set")
endif()

set(CMAKE_MODULE_PATH ${CMAKE_MODULE_PATH} "${CMAKE_SOURCE_DIR}/cmake/modules")

if(ENABLE_BUILD_TIME_TRACE)
  add_compile_options(
    $<$<COMPILE_LANG_AND_ID:CXX,Clang,AppleClang>:-ftime-trace>
  )
endif()

detect_libstdcpp_version(LIBSTDCXX_VERSION)

if(LIBSTDCXX_VERSION)
  if(LIBSTDCXX_VERSION VERSION_LESS "13")
    message(FATAL_ERROR "DwarFS requires libstdc++ 13 or newer, but found only version ${LIBSTDCXX_VERSION}")
  else()
    message(STATUS "Found libstdc++ version ${LIBSTDCXX_VERSION}")
  endif()
endif()

find_package(PkgConfig)

if(STATIC_BUILD_DO_NOT_USE)
  set(CMAKE_FIND_LIBRARY_SUFFIXES
      ".a"
      CACHE STRING "please look for static libs")
  set(Boost_USE_STATIC_LIBS
      ON
      CACHE BOOL "only static boost libs")
  set(BOOST_LINK_STATIC
      "ON"
      CACHE STRING "yes, really")
  set(USE_STATIC_DEPS_ON_UNIX
      ON
      CACHE BOOL "yes")

  set(CMAKE_FIND_LIBRARY_SUFFIXES .a)
  list(APPEND PKG_CONFIG_EXECUTABLE "--static")

  if(DISABLE_CXA_DEMANGLE)
    add_library(wrap_cxa_demangle STATIC ${CMAKE_SOURCE_DIR}/cmake/wrap_cxa_demangle.c)
    target_link_options(wrap_cxa_demangle INTERFACE -Wl,--wrap=__cxa_demangle)
  endif()
endif()

if(WITH_MAN_PAGES)
  include("${CMAKE_SOURCE_DIR}/cmake/manpage.cmake")
  if(WITH_LIBDWARFS)
    list(APPEND DWARFS_MANPAGES dwarfs-format.5 dwarfs-frozen-format.5 dwarfs-env.7)
  endif()
  if(WITH_TOOLS)
    list(APPEND DWARFS_MANPAGES mkdwarfs.1 dwarfsck.1 dwarfsextract.1)
  endif()
  if(WITH_FUSE_DRIVER)
    list(APPEND DWARFS_MANPAGES dwarfs.1)
  endif()
  foreach(man ${DWARFS_MANPAGES})
    add_manpage(${man})
  endforeach()
endif()

include(FetchContent)
include(GNUInstallDirs)

if(WITH_TESTS)
  set(CMAKE_CTEST_ARGUMENTS "-j" "--progress" "--output-on-failure" "--output-junit" "ctest.xml")
  include(${CMAKE_SOURCE_DIR}/cmake/need_gtest.cmake)
  include(${CMAKE_SOURCE_DIR}/cmake/ctest_cost.cmake)
endif()

include(${CMAKE_SOURCE_DIR}/cmake/need_blake3.cmake)
include(${CMAKE_SOURCE_DIR}/cmake/need_range_v3.cmake)

find_package(fmt 9.1 REQUIRED CONFIG)

# Work around https://github.com/fmtlib/fmt/issues/4807
if(CMAKE_CXX_COMPILER_ID MATCHES "Clang"
   AND CMAKE_CXX_COMPILER_VERSION VERSION_GREATER_EQUAL 20
   AND fmt_VERSION VERSION_LESS 11.1.0)
  message(WARNING "working around fmt issue #4807")
  add_compile_options("$<$<COMPILE_LANGUAGE:CXX>:-DFMT_CONSTEVAL=>")
endif()

if(WITH_LIBDWARFS)
  set(DWARFS_FILESYSTEM_EXTRACTOR_NO_OPEN_FORMAT ${DISABLE_FILESYSTEM_EXTRACTOR_FORMAT})
else()
  find_package(dwarfs ${PRJ_VERSION_MAJOR}.${PRJ_VERSION_MINOR}.${PRJ_VERSION_PATCH} EXACT REQUIRED CONFIG)
endif()

if(NOT DWARFS_FILESYSTEM_EXTRACTOR_NO_OPEN_FORMAT AND NOT TARGET PkgConfig::LIBARCHIVE AND
   (WITH_LIBDWARFS OR (WITH_TESTS AND WITH_TOOLS AND NOT ONLY_TOOLS_TEST)))
  if(APPLE)
    if(USE_HOMEBREW_LIBARCHIVE)
      find_program(HOMEBREW_EXE NAMES brew)
      execute_process(
        COMMAND ${HOMEBREW_EXE} --prefix libarchive
        OUTPUT_VARIABLE LIBARCHIVE_PREFIX
        OUTPUT_STRIP_TRAILING_WHITESPACE)
      list(PREPEND CMAKE_PREFIX_PATH ${LIBARCHIVE_PREFIX})
    endif()
  endif()

  if(USE_SUBDIR_LIBARCHIVE)
    add_compile_definitions(LIBARCHIVE_STATIC)
    add_subdirectory(libarchive EXCLUDE_FROM_ALL)
    add_library(PkgConfig::LIBARCHIVE ALIAS archive_static)
  else()
    pkg_check_modules(LIBARCHIVE REQUIRED IMPORTED_TARGET libarchive>=${LIBARCHIVE_REQUIRED_VERSION})
  endif()
endif()

if(WITH_LIBDWARFS OR WITH_TESTS)
  pkg_check_modules(XXHASH REQUIRED IMPORTED_TARGET libxxhash>=${XXHASH_REQUIRED_VERSION})
endif()

if(WITH_LIBDWARFS)
  include(${CMAKE_SOURCE_DIR}/cmake/need_phmap.cmake)

  find_package(Threads REQUIRED)
  find_package(Boost ${BOOST_REQUIRED_VERSION} REQUIRED CONFIG
               COMPONENTS chrono)

  if(ENABLE_STACKTRACE)
    find_package(cpptrace REQUIRED CONFIG)
  endif()

  pkg_check_modules(LIBCRYPTO REQUIRED IMPORTED_TARGET libcrypto>=${LIBCRYPTO_REQUIRED_VERSION})

  include(cmake/check_zstd_estimate_size_by_params.cmake)
  pkg_check_modules(ZSTD REQUIRED IMPORTED_TARGET libzstd>=${ZSTD_REQUIRED_VERSION})
  add_library(zstd::preferred INTERFACE IMPORTED)
  if(BUILD_SHARED_LIBS)
    target_link_libraries(zstd::preferred INTERFACE PkgConfig::ZSTD)
  elseif(WIN32)
    # We're usually explicitly building with static dependencies on Windows
    target_link_libraries(zstd::preferred INTERFACE PkgConfig::ZSTD)
    target_compile_definitions(zstd::preferred INTERFACE ZSTD_STATIC_LINKING_ONLY)
    check_zstd_estimate_size_by_cctx_params(zstd::preferred ZSTD_SUPPORTS_ESTIMATE_SIZE_BY_CCTX_PARAMS)
  else()
    # Try to find static archive in pkg-config lib dirs
    find_library(ZSTD_STATIC_LIB libzstd.a HINTS ${ZSTD_LIBRARY_DIRS})
    if(ZSTD_STATIC_LIB)
      message(STATUS "Found static zstd library: ${ZSTD_STATIC_LIB}")
      add_library(zstd::staticlib INTERFACE IMPORTED)
      target_link_libraries(zstd::staticlib INTERFACE "${ZSTD_STATIC_LIB}")
      target_include_directories(zstd::staticlib INTERFACE ${ZSTD_INCLUDE_DIRS})
      target_compile_definitions(zstd::staticlib INTERFACE ZSTD_STATIC_LINKING_ONLY)
      target_link_directories(zstd::staticlib INTERFACE ${ZSTD_STATIC_LIBRARY_DIRS})
      target_link_options(zstd::staticlib INTERFACE ${ZSTD_STATIC_LDFLAGS_OTHER})
      check_zstd_estimate_size_by_cctx_params(zstd::staticlib ZSTD_SUPPORTS_ESTIMATE_SIZE_BY_CCTX_PARAMS)
      if(ZSTD_SUPPORTS_ESTIMATE_SIZE_BY_CCTX_PARAMS)
        target_link_libraries(zstd::preferred INTERFACE zstd::staticlib)
      else()
        # Fall back to whatever pkg-config gives us if static linking won't give
        # us the functionality we want.
        target_link_libraries(zstd::preferred INTERFACE PkgConfig::ZSTD)
      endif()
    else()
      # Assume that we only have the shared library available
      target_link_libraries(zstd::preferred INTERFACE PkgConfig::ZSTD)
    endif()
  endif()

  if(TRY_ENABLE_LZ4)
    pkg_check_modules(LIBLZ4 IMPORTED_TARGET liblz4>=${LIBLZ4_REQUIRED_VERSION})
  endif()
  if(TRY_ENABLE_LZMA)
    pkg_check_modules(LIBLZMA IMPORTED_TARGET liblzma>=${LIBLZMA_REQUIRED_VERSION})
  endif()
  if(TRY_ENABLE_BROTLI)
    pkg_check_modules(LIBBROTLIDEC IMPORTED_TARGET libbrotlidec>=${LIBBROTLI_REQUIRED_VERSION})
    pkg_check_modules(LIBBROTLIENC IMPORTED_TARGET libbrotlienc>=${LIBBROTLI_REQUIRED_VERSION})
  endif()
  if(TRY_ENABLE_LIBMAGIC)
    pkg_check_modules(LIBMAGIC IMPORTED_TARGET libmagic>=${LIBMAGIC_REQUIRED_VERSION})
  endif()
  if(TRY_ENABLE_ZXC)
    pkg_check_modules(LIBZXC IMPORTED_TARGET libzxc>=${LIBZXC_REQUIRED_VERSION})
  endif()
  if(TRY_ENABLE_FLAC)
    pkg_check_modules(FLAC IMPORTED_TARGET flac++>=${FLAC_REQUIRED_VERSION})
  endif()

  if(USE_JEMALLOC)
    pkg_check_modules(JEMALLOC IMPORTED_TARGET jemalloc>=${JEMALLOC_REQUIRED_VERSION})
  endif()

  if(USE_MIMALLOC)
    pkg_check_modules(MIMALLOC IMPORTED_TARGET mimalloc>=${MIMALLOC_REQUIRED_VERSION})
  endif()

  include(${CMAKE_SOURCE_DIR}/cmake/thrift_lite_library.cmake)

  if(ENABLE_RICEPP)
    # TODO: support FetchContent
    add_subdirectory(ricepp)
  endif()

  if(LIBMAGIC_FOUND AND (STATIC_BUILD_DO_NOT_USE OR WIN32))
    find_program(XZ_EXECUTABLE NAMES xz)
    if(NOT XZ_EXECUTABLE)
      message(FATAL_ERROR "xz executable not found, required to embed magic.mgc")
    endif()
    pkg_get_variable(LIBMAGIC_PREFIX libmagic prefix)
    message(STATUS "libmagic prefix: ${LIBMAGIC_PREFIX}")
    find_file(DWARFS_MAGIC_MGC magic.mgc
      PATHS "${LIBMAGIC_PREFIX}"
      PATH_SUFFIXES share/misc
                    share/file/misc
                    share/libmagic/misc
                    ../share/libmagic/misc
                    lib/file
                    misc
      NO_DEFAULT_PATH
      REQUIRED)
    message(STATUS "Found magic.mgc: ${DWARFS_MAGIC_MGC}")
    set(EMBED_MAGIC_MGC ON)
  endif()

  include(${CMAKE_SOURCE_DIR}/cmake/libdwarfs.cmake)

  set(DWARFS_HAVE_CPPTRACE ${cpptrace_FOUND})
  set(DWARFS_HAVE_LIBZSTD ON)
  set(DWARFS_HAVE_RICEPP ${ENABLE_RICEPP})
  set(DWARFS_HAVE_LIBMAGIC ${LIBMAGIC_FOUND})
  set(DWARFS_HAVE_LIBLZ4 ${LIBLZ4_FOUND})
  set(DWARFS_HAVE_LIBLZMA ${LIBLZMA_FOUND})
  if(${LIBBROTLIDEC_FOUND} AND ${LIBBROTLIENC_FOUND})
    set(DWARFS_HAVE_LIBBROTLI ON)
  else()
    set(DWARFS_HAVE_LIBBROTLI OFF)
  endif()
  set(DWARFS_HAVE_FLAC ${FLAC_FOUND})
  set(DWARFS_HAVE_LIBZXC ${LIBZXC_FOUND})
  set(DWARFS_BUILTIN_MANPAGE ${WITH_MAN_OPTION})
  set(DWARFS_PERFMON_ENABLED ${ENABLE_PERFMON})
  set(DWARFS_STACKTRACE_ENABLED ${ENABLE_STACKTRACE})
  set(DWARFS_DEBUG_LOGGING_ENABLED ${ENABLE_DEBUG_LOGGING})

  configure_file(cmake/config.h.in include/dwarfs/config.h @ONLY)
else()
  add_library(dwarfs_common ALIAS dwarfs::dwarfs_common)
  add_library(dwarfs_reader ALIAS dwarfs::dwarfs_reader)
  add_library(dwarfs_writer ALIAS dwarfs::dwarfs_writer)
  add_library(dwarfs_rewrite ALIAS dwarfs::dwarfs_rewrite)
  add_library(dwarfs_extractor ALIAS dwarfs::dwarfs_extractor)
endif()

include(${CMAKE_SOURCE_DIR}/cmake/libdwarfs_tool.cmake)

if(WITH_TOOLS)
  foreach(tgt mkdwarfs dwarfsck dwarfsextract)
    add_library(${tgt}_main OBJECT tools/src/${tgt}_main.cpp)
    list(APPEND MAIN_TARGETS ${tgt}_main)

    if(ONLY_UNIVERSAL_BINARIES)
      if(NOT (WITH_UNIVERSAL_BINARY OR WITH_FUSE_EXTRACT_BINARY))
        message(FATAL_ERROR "ONLY_UNIVERSAL_BINARIES is set but no universal binary is enabled")
      endif()
    else()
      add_executable(${tgt} tools/src/${tgt}.cpp)
      target_link_libraries(${tgt} PRIVATE ${tgt}_main)
      list(APPEND BINARY_TARGETS ${tgt})

      install(TARGETS ${tgt} RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})

      if(WIN32)
        install(FILES $<TARGET_PDB_FILE:${tgt}> DESTINATION ${CMAKE_INSTALL_BINDIR} OPTIONAL)
      else()
        install(FILES ${CMAKE_CURRENT_SOURCE_DIR}/doc/completions/bash/${tgt}
                DESTINATION ${CMAKE_INSTALL_DATAROOTDIR}/${BASH_INSTALL_PATH})
        install(FILES ${CMAKE_CURRENT_SOURCE_DIR}/doc/completions/zsh/_${tgt}
                DESTINATION ${CMAKE_INSTALL_DATAROOTDIR}/${ZSH_INSTALL_PATH})
      endif()
    endif()
  endforeach()

  target_link_libraries(mkdwarfs_main PRIVATE dwarfs_reader dwarfs_writer dwarfs_rewrite)
  target_link_libraries(dwarfsck_main PRIVATE dwarfs_reader)
  target_link_libraries(dwarfsextract_main PRIVATE dwarfs_extractor)

  if(WITH_UNIVERSAL_BINARY)
    add_executable(dwarfsuniversal tools/src/universal.cpp)
    list(APPEND BINARY_TARGETS dwarfsuniversal)

    target_compile_definitions(dwarfsuniversal PRIVATE
            DWARFS_UNIVERSAL_NAME=\"dwarfs-universal\"
            DWARFS_UNIVERSAL_MKDWARFS
            DWARFS_UNIVERSAL_DWARFSCK
            DWARFS_UNIVERSAL_DWARFSEXTRACT
    )
    target_link_libraries(dwarfsuniversal PRIVATE
            mkdwarfs_main dwarfsck_main dwarfsextract_main
    )
    set_target_properties(dwarfsuniversal PROPERTIES
            RUNTIME_OUTPUT_DIRECTORY universal
            OUTPUT_NAME dwarfs-universal
    )
  endif()

  if(WITH_FUSE_EXTRACT_BINARY)
    add_executable(dwarfsfuseextract tools/src/universal.cpp)
    list(APPEND BINARY_TARGETS dwarfsfuseextract)

    target_compile_definitions(dwarfsfuseextract PRIVATE
            DWARFS_UNIVERSAL_NAME=\"dwarfs-fuse-extract\"
            DWARFS_UNIVERSAL_DWARFSEXTRACT
    )
    target_link_libraries(dwarfsfuseextract PRIVATE
            dwarfsextract_main
    )
    set_target_properties(dwarfsfuseextract PROPERTIES
            RUNTIME_OUTPUT_DIRECTORY universal
            OUTPUT_NAME dwarfs-fuse-extract
    )
  endif()
endif()

if(WITH_PXATTR)
  add_executable(pxattr tools/src/pxattr.cpp)
  list(APPEND BINARY_TARGETS pxattr)
  install(TARGETS pxattr RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
  if(WIN32)
    install(FILES $<TARGET_PDB_FILE:pxattr> DESTINATION ${CMAKE_INSTALL_BINDIR} OPTIONAL)
  endif()
endif()

if(WITH_EXAMPLE)
  add_executable(example example/example.cpp)
  target_link_libraries(example PRIVATE dwarfs_reader dwarfs_extractor)
  list(APPEND BINARY_TARGETS example)
endif()

if(WITH_FUSE_DRIVER)
  include(${CMAKE_SOURCE_DIR}/cmake/need_fuse.cmake)

  file(RELATIVE_PATH relative_sbindir_to_bindir "${CMAKE_INSTALL_FULL_SBINDIR}" "${CMAKE_INSTALL_FULL_BINDIR}")

  if(FUSE3_FOUND OR WINFSP OR APPLE)
    add_library(dwarfs_main OBJECT tools/src/dwarfs_main.cpp)
    target_compile_definitions(dwarfs_main PRIVATE _FILE_OFFSET_BITS=64)
    target_link_libraries(dwarfs_main PRIVATE dwarfs_reader)
    list(APPEND MAIN_TARGETS dwarfs_main)
    if(NOT ONLY_UNIVERSAL_BINARIES)
      add_executable(dwarfs-bin tools/src/dwarfs.cpp)
      target_link_libraries(dwarfs-bin PRIVATE dwarfs_main)
      set_target_properties(dwarfs-bin PROPERTIES OUTPUT_NAME dwarfs)
    endif()
    if(WINFSP)
      target_compile_definitions(dwarfs_main PRIVATE FUSE_USE_VERSION=32
                                                     DWARFS_FUSE_LOWLEVEL=0)
      target_include_directories(dwarfs_main SYSTEM PRIVATE "${WINFSP_PATH}/inc")
      target_link_libraries(dwarfs_main PRIVATE ${WINFSP})
      if(NOT ONLY_UNIVERSAL_BINARIES)
        target_link_libraries(dwarfs-bin PRIVATE delayimp.lib)
        target_link_options(dwarfs-bin PRIVATE /DELAYLOAD:winfsp-x64.dll)
      endif()
      if(TARGET dwarfsuniversal)
        target_link_libraries(dwarfsuniversal PRIVATE delayimp.lib)
        target_link_options(dwarfsuniversal PRIVATE /DELAYLOAD:winfsp-x64.dll)
        target_compile_definitions(dwarfsuniversal PRIVATE DWARFS_UNIVERSAL_FUSE_DRIVER)
      endif()
      if(TARGET dwarfsfuseextract)
        target_link_libraries(dwarfsfuseextract PRIVATE delayimp.lib)
        target_link_options(dwarfsfuseextract PRIVATE /DELAYLOAD:winfsp-x64.dll)
        target_compile_definitions(dwarfsfuseextract PRIVATE DWARFS_UNIVERSAL_FUSE_DRIVER)
      endif()
    elseif(APPLE)
      target_compile_definitions(dwarfs_main PRIVATE FUSE_USE_VERSION=29)
      target_link_libraries(dwarfs_main PRIVATE PkgConfig::FUSE)
    else()
      if(FUSE3_VERSION VERSION_GREATER_EQUAL "3.12.0")
        set(DWARFS_FUSE_API_VERSION 312)
      else()
        set(DWARFS_FUSE_API_VERSION 310)
      endif()
      target_compile_definitions(dwarfs_main PRIVATE FUSE_USE_VERSION=${DWARFS_FUSE_API_VERSION})
      target_link_libraries(dwarfs_main PRIVATE PkgConfig::FUSE3)
    endif()
    if(TARGET dwarfsuniversal)
      target_link_libraries(dwarfsuniversal PRIVATE dwarfs_main)
      target_compile_definitions(dwarfsuniversal PRIVATE DWARFS_UNIVERSAL_FUSE_DRIVER)
    endif()
    if(TARGET dwarfsfuseextract)
      target_link_libraries(dwarfsfuseextract PRIVATE dwarfs_main)
      target_compile_definitions(dwarfsfuseextract PRIVATE DWARFS_UNIVERSAL_FUSE_DRIVER)
    endif()
    if(NOT ONLY_UNIVERSAL_BINARIES)
      if(WINFSP)
        install(TARGETS dwarfs-bin RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
        install(FILES $<TARGET_PDB_FILE:dwarfs-bin> DESTINATION ${CMAKE_INSTALL_BINDIR} OPTIONAL)
      else()
        install(TARGETS dwarfs-bin RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
        install(CODE "\
          file(MAKE_DIRECTORY \"\$ENV{DESTDIR}\${CMAKE_INSTALL_PREFIX}/${CMAKE_INSTALL_SBINDIR}\")
          file(CREATE_LINK \"${relative_sbindir_to_bindir}/dwarfs\"
                           \"\$ENV{DESTDIR}\${CMAKE_INSTALL_PREFIX}/${CMAKE_INSTALL_SBINDIR}/mount.dwarfs\"
                           SYMBOLIC)")
        install(FILES ${CMAKE_CURRENT_SOURCE_DIR}/doc/completions/bash/dwarfs
                DESTINATION ${CMAKE_INSTALL_DATAROOTDIR}/${BASH_INSTALL_PATH})
        install(FILES ${CMAKE_CURRENT_SOURCE_DIR}/doc/completions/zsh/_dwarfs
                DESTINATION ${CMAKE_INSTALL_DATAROOTDIR}/${ZSH_INSTALL_PATH})
      endif()
      list(APPEND BINARY_TARGETS dwarfs-bin)
    endif()
  endif()

  if(FUSE_FOUND AND (NOT APPLE) AND (WITH_LEGACY_FUSE OR NOT FUSE3_FOUND) AND (NOT ONLY_UNIVERSAL_BINARIES))
    add_library(dwarfs2_main OBJECT tools/src/dwarfs_main.cpp)
    target_compile_definitions(dwarfs2_main PRIVATE _FILE_OFFSET_BITS=64
                                                    FUSE_USE_VERSION=29)
    target_link_libraries(dwarfs2_main PRIVATE PkgConfig::FUSE)
    add_executable(dwarfs2-bin tools/src/dwarfs.cpp)
    target_link_libraries(dwarfs2-bin PRIVATE dwarfs2_main)
    if(TARGET dwarfsuniversal AND (NOT FUSE3_FOUND))
      target_link_libraries(dwarfsuniversal PRIVATE dwarfs2_main)
      target_compile_definitions(dwarfsuniversal PRIVATE DWARFS_UNIVERSAL_FUSE_DRIVER)
    endif()
    if(TARGET dwarfsfuseextract AND (NOT FUSE3_FOUND))
      target_link_libraries(dwarfsfuseextract PRIVATE dwarfs2_main)
      target_compile_definitions(dwarfsfuseextract PRIVATE DWARFS_UNIVERSAL_FUSE_DRIVER)
    endif()
    set_target_properties(dwarfs2-bin PROPERTIES OUTPUT_NAME dwarfs2)
    install(TARGETS dwarfs2-bin RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
    install(CODE "\
      file(MAKE_DIRECTORY \"\$ENV{DESTDIR}\${CMAKE_INSTALL_PREFIX}/${CMAKE_INSTALL_SBINDIR}\")
      file(CREATE_LINK \"${relative_sbindir_to_bindir}/dwarfs2\"
                       \"\$ENV{DESTDIR}\${CMAKE_INSTALL_PREFIX}/${CMAKE_INSTALL_SBINDIR}/mount.dwarfs2\"
                       SYMBOLIC)")
    list(APPEND BINARY_TARGETS dwarfs2-bin)
    list(APPEND MAIN_TARGETS dwarfs2_main)
    target_link_libraries(dwarfs2_main PRIVATE dwarfs_reader)
  endif()
endif()

if(WITH_MAN_OPTION)
  if(DWARFS_GIT_BUILD)
    include(${CMAKE_SOURCE_DIR}/cmake/render_manpage.cmake)
    file(MAKE_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/tools/src")
    set(DWARFS_MANPAGE_SOURCE_DIR ${CMAKE_CURRENT_BINARY_DIR})
  else()
    set(DWARFS_MANPAGE_SOURCE_DIR ${CMAKE_CURRENT_SOURCE_DIR})
  endif()

  foreach(man mkdwarfs dwarfs dwarfsck dwarfsextract)
    if(DWARFS_GIT_BUILD)
      file(MAKE_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/tools/src")
      add_manpage_source(doc/${man}.md NAME ${man}
        OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/tools/src/${man}_manpage.cpp)
    endif()

    if(TARGET ${man}_main)
      target_sources(${man}_main PRIVATE ${DWARFS_MANPAGE_SOURCE_DIR}/tools/src/${man}_manpage.cpp)
    endif()
  endforeach()

  if(TARGET dwarfs2_main)
    target_sources(dwarfs2_main PRIVATE ${DWARFS_MANPAGE_SOURCE_DIR}/tools/src/dwarfs_manpage.cpp)
  endif()
endif()

if(WITH_DESKTOP_INTEGRATION AND NOT WIN32)
  install(FILES "data/dwarfs.xml" DESTINATION ${CMAKE_INSTALL_DATADIR}/mime/packages)
  if(WITH_FUSE_DRIVER)
    install(FILES "data/dwarfs-mount-handler.desktop" DESTINATION ${CMAKE_INSTALL_DATADIR}/applications)
  endif()
endif()

if(WITH_TESTS OR WITH_BENCHMARKS OR WITH_FUZZ OR WITH_DEV_TOOLS)
  add_library(dwarfs_test_helpers
    test/subprocess.cpp
    test/compare_directories.cpp
    test/mmap_mock.cpp
    test/sparse_file_builder.cpp
    test/test_helpers.cpp
    test/test_iolayer.cpp
    test/loremipsum.cpp
    test/test_dirtree.cpp
    test/filter_test_data.cpp
    test/test_file_data.cpp
  )
  if(WITH_BENCHMARKS)
    target_sources(dwarfs_test_helpers PRIVATE test/test_strings.cpp)
  endif()
  target_link_libraries(dwarfs_test_helpers PUBLIC dwarfs_reader dwarfs_writer dwarfs_tool PkgConfig::XXHASH)
  target_compile_definitions(dwarfs_test_helpers
       PUBLIC TEST_DATA_DIR=\"${CMAKE_SOURCE_DIR}/test\"
              TOOLS_BIN_DIR=\"${CMAKE_CURRENT_BINARY_DIR}\")
  if(WITH_DEV_TOOLS)
    add_executable(treediff test/treediff.cpp)
    target_link_libraries(treediff PRIVATE dwarfs_test_helpers)

    add_executable(sparsedump test/sparsedump.cpp)
    target_link_libraries(treediff PRIVATE dwarfs_common)

    if(ZSTD_SUPPORTS_ESTIMATE_SIZE_BY_CCTX_PARAMS)
      add_executable(zstd_memory test/zstd_memory.cpp)
      target_link_libraries(zstd_memory PRIVATE dwarfs_common dwarfs_compressor)
      list(APPEND BINARY_TARGETS zstd_memory)
    endif()

    list(APPEND BINARY_TARGETS treediff sparsedump)
  endif()
endif()

if(WITH_TESTS AND WITH_TOOLS)
  add_library(dwarfs_tool_main_tester
    test/test_tool_main_checks.cpp
    test/test_tool_main_tester.cpp
  )
  target_link_libraries(dwarfs_tool_main_tester PUBLIC dwarfs_test_helpers GTest::gtest)
  target_link_libraries(dwarfs_tool_main_tester PRIVATE mkdwarfs_main dwarfsck_main dwarfsextract_main)
  if(USE_JEMALLOC AND JEMALLOC_FOUND)
    target_compile_definitions(dwarfs_tool_main_tester PUBLIC DWARFS_USE_JEMALLOC)
    if(NOT JEMALLOC_HAS_STATS)
      target_compile_definitions(dwarfs_tool_main_tester PUBLIC DWARFS_JEMALLOC_NO_STATS)
    endif()
    target_link_libraries(dwarfs_tool_main_tester PUBLIC PkgConfig::JEMALLOC)
  endif()
endif()

if(WITH_LIBDWARFS)
  # need to build this for packaging even if we don't run any test
  add_thrift_lite_library(test/thrift_lite_test.thrift
                          TARGET dwarfs_thrift_lite_test_thrift OUTPUT_PATH dwarfs)
  list(APPEND THRIFT_LITE_LIB_TARGETS dwarfs_thrift_lite_test_thrift)

  add_thrift_lite_library(frozen/thrift/lib/cpp2/frozen/test/Example.thrift FROZEN
                          TARGET frozen_example_thrift OUTPUT_PATH lib/cpp2/frozen/test)
  list(APPEND THRIFT_LITE_LIB_TARGETS frozen_example_thrift)

  add_thrift_lite_library(frozen/thrift/lib/cpp2/frozen/test/Compatibility.thrift FROZEN
                          TARGET frozen_compat_thrift OUTPUT_PATH lib/cpp2/frozen/test)
  list(APPEND THRIFT_LITE_LIB_TARGETS frozen_compat_thrift)
endif()

if(WITH_TESTS)
  if(WITH_LIBDWARFS AND NOT ONLY_TOOLS_TEST)
    add_executable(dwarfs_unit_tests
      test/align_advise_range_test.cpp
      test/block_cache_internal_test.cpp
      test/block_merger_test.cpp
      test/block_range_test.cpp
      test/chmod_transformer_test.cpp
      test/command_line_test.cpp
      test/console_writer_test.cpp
      test/entry_test.cpp
      test/error_test.cpp
      $<$<BOOL:${ENABLE_STACKTRACE}>:test/event_tracer_test.cpp>
      test/file_reader_test.cpp
      test/filesystem_test.cpp
      test/fragment_category_test.cpp
      test/global_metadata_test.cpp
      test/input_entry_reader_test.cpp
      test/metadata_requirements_test.cpp
      test/nilsimsa_test.cpp
      test/os_access_generic_test.cpp
      test/superblock_editor_test.cpp
      test/terminal_test.cpp
      test/utils_test.cpp
    )

    add_executable(dwarfs_utility_unit_tests
      test/bits_test.cpp
      test/byte_buffer_test.cpp
      test/checksum_test.cpp
      test/compare_directories_test.cpp
      test/completion_gate_test.cpp
      test/conv_test.cpp
      test/device_number_test.cpp
      test/directory_walker_test.cpp
      test/file_access_test.cpp
      test/file_range_utils_test.cpp
      test/file_utils_test.cpp
      test/file_view_test.cpp
      test/fsst_library_test.cpp
      test/fsst_test.cpp
      test/glob_matcher_test.cpp
      test/integral_value_parser_test.cpp
      test/lazy_value_test.cpp
      test/mappable_file_test.cpp
      test/io_ops_test.cpp
      test/native_disk_writer_test.cpp
      test/option_map_test.cpp
      test/options_test.cpp
      test/ordered_preparation_queue_test.cpp
      test/packed_ptr_test.cpp
      test/pcm_sample_transformer_test.cpp
      test/scoped_env_test.cpp
      test/scoped_output_capture_test.cpp
      test/sparse_chunk_codec_test.cpp
      test/sparse_file_seeker_test.cpp
      test/semver_test.cpp
      test/speedometer_test.cpp
      test/string_test.cpp
      test/synchronized_test.cpp
      test/test_iolayer_test.cpp
      test/test_logger_test.cpp
      test/thread_pool_test.cpp
      test/time_resolution_converter_test.cpp
      test/unicode_test.cpp
      test/value_stream_quantile_estimator_test.cpp
      test/worker_group_test.cpp
      test/xattr_test.cpp

      # categorizers
      test/binary_categorizer_test.cpp
      test/cd_ecc_coder_test.cpp
      test/cdimage_categorizer_test.cpp
      test/cdimage_content_test.cpp
      test/cdimage_ecc_samples_test.cpp
      test/cdimage_metadata_test.cpp
      test/cdimage_cue_index_test.cpp
      test/cdimage_sniffer_test.cpp
      test/cdimage_layout_test.cpp
      test/fits_categorizer_test.cpp
      test/incompressible_categorizer_test.cpp
      test/pcmaudio_categorizer_test.cpp
      $<$<BOOL:${LIBMAGIC_FOUND}>:test/libmagic_categorizer_test.cpp>

      # compressors
      $<$<BOOL:${FLAC_FOUND}>:test/flac_compressor_test.cpp>
      $<$<BOOL:${ENABLE_RICEPP}>:test/ricepp_compressor_test.cpp>
      test/zstd_compressor_test.cpp
    )

    target_link_libraries(dwarfs_utility_unit_tests PRIVATE dwarfs_extractor)
    target_include_directories(dwarfs_utility_unit_tests SYSTEM PRIVATE $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/fsst>)

    add_executable(dwarfs_container_tests
      test/associative_vector_types_test.cpp
      test/bit_view_test.cpp
      test/chunked_append_only_vector_test.cpp
      test/compile_time_sort_test.cpp
      test/dense_map_index_test.cpp
      test/dense_value_index_test.cpp
      test/endian_test.cpp
      test/index_based_span_test.cpp
      test/lru_cache_test.cpp
      test/map_utils_test.cpp
      test/packed_int_vec_auto_typed_test.cpp
      test/packed_int_vec_core_typed_test.cpp
      test/packed_int_vec_tmpl_typed_test.cpp
      test/packed_int_vec_tuple_typed_test.cpp
      test/packed_int_vec_typed_test.cpp
      test/packed_int_vector_test.cpp
      test/pinned_byte_span_store_test.cpp
      test/small_fifo_test.cpp
      test/sorted_array_map_test.cpp
      test/sorted_array_set_test.cpp
      test/stable_jagged_vector_test.cpp
    )
    target_link_libraries(dwarfs_container_tests PRIVATE phmap)

    add_executable(dwarfs_expensive_tests
      test/compat_test.cpp
      test/compute_fs_digests_test.cpp
      test/dwarfs_test.cpp
      test/filesystem_writer_test.cpp
      test/metadata_test.cpp
    )

    add_executable(dwarfs_thrift_tests
      frozen/thrift/lib/cpp2/frozen/test/CompatibilityTest.cpp
      frozen/thrift/lib/cpp2/frozen/test/FrozenAssociativeTest.cpp
      frozen/thrift/lib/cpp2/frozen/test/FrozenDataValidationTest.cpp
      frozen/thrift/lib/cpp2/frozen/test/FrozenEndianTest.cpp
      frozen/thrift/lib/cpp2/frozen/test/FrozenHintTest.cpp
      frozen/thrift/lib/cpp2/frozen/test/FrozenIntegralTest.cpp
      frozen/thrift/lib/cpp2/frozen/test/FrozenRangeTest.cpp
      frozen/thrift/lib/cpp2/frozen/test/FrozenSchemaTest.cpp
      frozen/thrift/lib/cpp2/frozen/test/FrozenTest.cpp
      frozen/thrift/lib/cpp2/frozen/test/FrozenUtilTest.cpp
      frozen/thrift/lib/cpp2/frozen/test/FrozenVectorAssociativeTest.cpp
      test/thrift_lite_assert_test.cpp
      test/thrift_lite_codegen_compat_test.cpp
      test/thrift_lite_codegen_debug_test.cpp
      test/thrift_lite_codegen_json_test.cpp
      test/thrift_lite_codegen_roundtrip_test.cpp
      test/thrift_lite_compact_reader_test.cpp
      test/thrift_lite_compact_writer_test.cpp
      test/thrift_lite_debug_writer_test.cpp
      test/thrift_lite_enum_test.cpp
      test/thrift_lite_field_ref_test.cpp
      test/thrift_lite_json_writer_test.cpp
      test/thrift_lite_test_message.cpp
      test/thrift_lite_test_message_data.cpp
      test/thrift_lite_varint_test.cpp
    )

    target_link_libraries(dwarfs_thrift_tests PRIVATE dwarfs_thrift_lite_test_thrift frozen_example_thrift frozen_compat_thrift)
    target_compile_definitions(dwarfs_thrift_tests PRIVATE FROZEN_COMPAT_DATA_DIR=\"${CMAKE_SOURCE_DIR}/frozen/thrift/lib/cpp2/frozen/test/compatibility\")

    list(APPEND DWARFS_TESTS
      dwarfs_expensive_tests
      dwarfs_container_tests
      dwarfs_unit_tests
      dwarfs_utility_unit_tests
      dwarfs_thrift_tests
    )
  endif()

  if(WITH_TOOLS AND NOT ONLY_TOOLS_TEST)
    add_executable(tool_main_test
      test/block_cache_test.cpp
      test/tool_main_cmdline_test.cpp
      test/tool_main_logging_test.cpp
      test/tool_main_perfmon_test.cpp
      test/tool_dwarfsck_main_badfs_test.cpp
      test/tool_dwarfsck_main_basic_test.cpp
      test/tool_dwarfsextract_main_basic_test.cpp
    )

    add_executable(tool_mkdwarfs_main_test
      test/tool_mkdwarfs_main_basic_test.cpp
      test/tool_mkdwarfs_main_build_test.cpp
      test/tool_mkdwarfs_main_dereference_test.cpp
      test/tool_mkdwarfs_main_input_list_test.cpp
      test/tool_mkdwarfs_main_metadata_test.cpp
      test/tool_mkdwarfs_main_rebuild_test.cpp
      test/tool_mkdwarfs_main_recompress_test.cpp
      test/tool_mkdwarfs_main_sparse_test.cpp
      test/tool_mkdwarfs_main_superblock_test.cpp
      test/tool_mkdwarfs_main_time_resolution_test.cpp
    )

    list(APPEND DWARFS_TESTS
      tool_mkdwarfs_main_test
      tool_main_test
    )
  endif()

  if(WITH_TOOLS OR WITH_FUSE_DRIVER)
    if(NOT WITH_TOOLS)
      find_program(MKDWARFS_EXE NAMES mkdwarfs mkdwarfs.exe)
      find_program(DWARFSCK_EXE NAMES dwarfsck dwarfsck.exe)
      find_program(DWARFSEXTRACT_EXE NAMES dwarfsextract dwarfsextract.exe)
    endif()
    if(WITH_TOOLS OR (MKDWARFS_EXE AND DWARFSCK_EXE AND DWARFSEXTRACT_EXE))
      list(APPEND DWARFS_TESTS tools_test)
      if(WITH_MAN_OPTION)
        list(APPEND DWARFS_TESTS pager_test)
        add_executable(pager_test_helper test/pager_test_helper.cpp)
      endif()
    endif()
    if(WITH_MAN_OPTION AND NOT ONLY_TOOLS_TEST)
      if(TARGET tool_main_test)
        target_sources(tool_main_test PRIVATE test/manpage_test.cpp)
      else()
        list(APPEND DWARFS_TESTS manpage_test)
      endif()
    endif()
  endif()

  list(APPEND DWARFS_TESTS subprocess_test)
  add_executable(subprocess_test_helper test/subprocess_test_helper.cpp)

  add_library(dwarfs_test_main OBJECT test/test_main.cpp)
  target_link_libraries(dwarfs_test_main PUBLIC GTest::gtest GTest::gmock dwarfs_common)
  if(DWARFS_STACKTRACE_ENABLED)
    target_link_libraries(dwarfs_test_main PRIVATE cpptrace::cpptrace)
  endif()

  foreach (test ${DWARFS_TESTS})
    if(NOT TARGET ${test})
      add_executable(${test} test/${test}.cpp)
    endif()

    if(CMAKE_CROSSCOMPILING)
      target_compile_definitions(${test} PRIVATE DWARFS_TEST_CROSS_COMPILE)
    endif()

    target_link_libraries(
      ${test} PRIVATE dwarfs_test_helpers dwarfs_test_main
    )

    if(NOT PREFER_SYSTEM_GTEST)
      ### This is a wild hack. At least on macOS, gtest and basically everything
      ### Homebrew is installed in /usr/local, and /usr/local/include can end up
      ### in the compiler's include path *before* the include path of our local
      ### gtest/gmock. The following code tries to ensure that the gtest/gmock
      ### include paths are searched first.
      get_target_property(gmock_include_dirs gmock INTERFACE_INCLUDE_DIRECTORIES)
      get_target_property(gtest_include_dirs gtest INTERFACE_INCLUDE_DIRECTORIES)
      target_include_directories(${test} SYSTEM BEFORE PRIVATE ${gmock_include_dirs} ${gtest_include_dirs})
    endif()

    if(WIN32)
      target_compile_options(${test} PRIVATE /bigobj)
    endif()

    target_compile_definitions(${test} PRIVATE
      $<$<BOOL:${CMAKE_CROSSCOMPILING}>:DWARFS_CROSSCOMPILING_EMULATOR=\"${CMAKE_CROSSCOMPILING_EMULATOR}\">
    )

    list(APPEND TEST_TARGETS ${test})
  endforeach()

  target_sources(subprocess_test PRIVATE test/process_guard.cpp)
  target_link_libraries(subprocess_test_helper PRIVATE Threads::Threads)
  target_compile_definitions(subprocess_test PRIVATE
    SUBPROCESS_TEST_HELPER="$<TARGET_FILE:subprocess_test_helper>")
  add_dependencies(subprocess_test subprocess_test_helper)

  if(TARGET tool_mkdwarfs_main_test)
    target_link_libraries(tool_mkdwarfs_main_test PRIVATE dwarfs_tool_main_tester)
  endif()

  if(TARGET tool_main_test)
    target_link_libraries(tool_main_test PRIVATE dwarfs_tool_main_tester)
    if(NOT DWARFS_FILESYSTEM_EXTRACTOR_NO_OPEN_FORMAT)
      target_link_libraries(tool_main_test PRIVATE PkgConfig::LIBARCHIVE)
    endif()
    if(WITH_TOOLS)
      target_compile_definitions(tool_main_test PRIVATE DWARFS_WITH_TOOLS)
    endif()
    if(TARGET dwarfs_main)
      target_compile_definitions(tool_main_test PRIVATE DWARFS_WITH_FUSE_DRIVER)
      target_link_libraries(tool_main_test PRIVATE dwarfs_main)
    endif()
  endif()

  if(TARGET manpage_test AND TARGET dwarfs_main)
    target_compile_definitions(manpage_test PRIVATE DWARFS_WITH_FUSE_DRIVER)
    target_link_libraries(manpage_test PRIVATE dwarfs_main)
  endif()

  if(TARGET dwarfs_unit_tests)
    target_link_libraries(dwarfs_unit_tests PRIVATE phmap dwarfs_internal)
  endif()

  if(TARGET dwarfs_expensive_tests)
    target_link_libraries(dwarfs_expensive_tests PRIVATE phmap dwarfs_internal)
  endif()

  if(TARGET tools_test AND NOT DWARFS_FILESYSTEM_EXTRACTOR_NO_OPEN_FORMAT)
    # External archive tools run on the host, without the emulator prefix.
    find_program(TAR_EXE NAMES tar NO_CMAKE_FIND_ROOT_PATH NO_CMAKE_PATH)
    find_program(GTAR_EXE NAMES gtar NO_CMAKE_FIND_ROOT_PATH NO_CMAKE_PATH)
    find_program(BSDTAR_EXE NAMES bsdtar NO_CMAKE_FIND_ROOT_PATH NO_CMAKE_PATH)

    set(archive_tar_kinds)
    foreach(tar_exe IN ITEMS "${TAR_EXE}" "${GTAR_EXE}" "${BSDTAR_EXE}")
      if(NOT tar_exe)
        continue()
      endif()

      execute_process(COMMAND "${tar_exe}" --version
        RESULT_VARIABLE tar_result OUTPUT_VARIABLE tar_version
        ERROR_QUIET TIMEOUT 10)
      if(tar_result STREQUAL "0" AND tar_version MATCHES "GNU tar")
        set(tar_kind GNUTAR)
      elseif(tar_result STREQUAL "0" AND tar_version MATCHES "bsdtar|libarchive")
        set(tar_kind BSDTAR)
      else()
        message(STATUS "Ignoring unrecognized tar implementation: ${tar_exe}")
        continue()
      endif()

      # tar and bsdtar may be aliases
      if(tar_kind IN_LIST archive_tar_kinds)
        continue()
      endif()

      execute_process(
        COMMAND "${tar_exe}" -tf "${CMAKE_SOURCE_DIR}/test/archive_interop/ustar.archive"
        RESULT_VARIABLE tar_result OUTPUT_QUIET ERROR_QUIET TIMEOUT 10)
      if(NOT tar_result STREQUAL "0")
        message(STATUS "Ignoring ${tar_exe}: failed archive sanity check")
        continue()
      endif()

      list(APPEND archive_tar_kinds ${tar_kind})
      target_compile_definitions(tools_test PRIVATE ${tar_kind}_BINARY=\"${tar_exe}\")
      message(STATUS "Found ${tar_kind}: ${tar_exe}")
    endforeach()

    # 25.01 supports -snld10 for relative links containing '..'.
    find_package(7Zip 25.01 QUIET)
    if(7Zip_FOUND)
      target_compile_definitions(tools_test PRIVATE SEVENZIP_BINARY=\"${7Zip_EXECUTABLE}\")
      message(STATUS "Found 7-Zip: ${7Zip_EXECUTABLE} (${7Zip_VERSION})")
    else()
      message(STATUS "7-Zip interop tests disabled: 7-Zip >= 25.01 not found")
    endif()
  endif()

  if(TARGET tools_test)
    target_sources(tools_test PRIVATE test/driver_runner.cpp test/process_guard.cpp)
    target_compile_definitions(tools_test PRIVATE
      $<$<AND:$<BOOL:${WITH_UNIVERSAL_BINARY}>,$<BOOL:${WITH_TOOLS}>>:DWARFS_HAVE_UNIVERSAL_BINARY>
      $<$<AND:$<BOOL:${WITH_FUSE_EXTRACT_BINARY}>,$<BOOL:${WITH_TOOLS}>>:DWARFS_HAVE_FUSE_EXTRACT_BINARY>
      $<$<AND:$<BOOL:${WITH_TOOLS}>,$<NOT:$<BOOL:${ONLY_UNIVERSAL_BINARIES}>>>:DWARFS_WITH_TOOLS>
      $<$<AND:$<BOOL:${WITH_FUSE_DRIVER}>,$<NOT:$<BOOL:${ONLY_UNIVERSAL_BINARIES}>>>:DWARFS_WITH_FUSE_DRIVER>
      $<$<BOOL:${MKDWARFS_EXE}>:MKDWARFS_BINARY=\"${MKDWARFS_EXE}\">
      $<$<BOOL:${DWARFSCK_EXE}>:DWARFSCK_BINARY=\"${DWARFSCK_EXE}\">
      $<$<BOOL:${DWARFSEXTRACT_EXE}>:DWARFSEXTRACT_BINARY=\"${DWARFSEXTRACT_EXE}\">
      $<$<BOOL:${CMAKE_CROSSCOMPILING}>:DWARFS_CROSSCOMPILING_EMULATOR=\"${CMAKE_CROSSCOMPILING_EMULATOR}\">
    )
    if(NOT WIN32)
      string(REPLACE ";" ":" DWARFS_CMAKE_PREFIX_PATH "${CMAKE_PREFIX_PATH}")
      target_compile_definitions(tools_test PRIVATE
        DWARFS_SOURCE_DIR=\"${CMAKE_SOURCE_DIR}\"
        $<$<BOOL:${CMAKE_PREFIX_PATH}>:DWARFS_CMAKE_PREFIX_PATH=\"${DWARFS_CMAKE_PREFIX_PATH}\">
      )
    endif()
  endif()

  if(TARGET pager_test)
    target_compile_definitions(pager_test PRIVATE
      $<$<BOOL:${CMAKE_CROSSCOMPILING}>:DWARFS_CROSSCOMPILING_EMULATOR=\"${CMAKE_CROSSCOMPILING_EMULATOR}\">
    )
  endif()

  foreach(tgt tool_mkdwarfs_main_test tool_main_test)
    if(TARGET ${tgt})
      target_link_libraries(${tgt} PRIVATE dwarfs_writer)
    endif()
  endforeach()

  if(ENABLE_COVERAGE)
    list(APPEND GTEST_COMMON_ENVIRONMENT
         "LLVM_PROFILE_FILE=${CMAKE_BINARY_DIR}/profile/%32m.profraw")
  endif()

  if(ENABLE_TSAN)
    list(APPEND GTEST_COMMON_ENVIRONMENT
         "TSAN_OPTIONS=suppressions=${CMAKE_SOURCE_DIR}/tsan.supp")
  endif()

  if(ENABLE_MSAN)
    # The default slow unwinder cannot unwind through signal frames with
    # musl, so reports for fatal signals would only show MSan's own signal
    # handler. Everything is built with frame pointers, so use those.
    list(APPEND GTEST_COMMON_ENVIRONMENT "MSAN_OPTIONS=fast_unwind_on_fatal=1")
  endif()

  include(${CMAKE_SOURCE_DIR}/cmake/gtest_shards.cmake)

  foreach(tgt ${TEST_TARGETS})
    dwarfs_discover_tests(${tgt} "")
  endforeach()

  foreach(tgt tools_test)
    if(TARGET ${tgt})
      dwarfs_discover_tests(${tgt} ".iolayer-read" "DWARFS_IOLAYER_OPTS=open_mode=read")
      dwarfs_discover_tests(${tgt} ".iolayer-map-size" "DWARFS_IOLAYER_OPTS=max_eager_map_size=4k,max_eager_read_size=0")
    endif()
  endforeach()
endif()

if(WITH_LIBDWARFS AND WITH_BENCHMARKS)
  find_package(benchmark 1.8)
  if(benchmark_FOUND)
    add_executable(dwarfs_benchmark test/dwarfs_benchmark.cpp)
    target_link_libraries(dwarfs_benchmark PRIVATE dwarfs_test_helpers benchmark::benchmark)
    target_link_libraries(dwarfs_benchmark PRIVATE dwarfs_reader dwarfs_writer dwarfs_frozen)
    list(APPEND BENCHMARK_TARGETS dwarfs_benchmark)

    add_executable(segmenter_benchmark test/segmenter_benchmark.cpp)
    target_link_libraries(segmenter_benchmark PRIVATE dwarfs_test_helpers benchmark::benchmark)
    target_link_libraries(segmenter_benchmark PRIVATE dwarfs_writer dwarfs_internal)
    list(APPEND BENCHMARK_TARGETS segmenter_benchmark)

    if(WITH_ALL_BENCHMARKS)
      add_executable(multiversioning_benchmark test/multiversioning_benchmark.cpp)
      target_link_libraries(multiversioning_benchmark PRIVATE benchmark::benchmark)
      target_link_libraries(multiversioning_benchmark PRIVATE dwarfs_writer)
      list(APPEND BENCHMARK_TARGETS multiversioning_benchmark)

      add_executable(converter_benchmark test/converter_benchmark.cpp)
      target_link_libraries(converter_benchmark PRIVATE dwarfs_test_helpers benchmark::benchmark)
      list(APPEND BENCHMARK_TARGETS converter_benchmark)

      add_executable(dense_map_index_benchmark test/dense_map_index_benchmark.cpp)
      target_link_libraries(dense_map_index_benchmark PRIVATE dwarfs_common benchmark::benchmark phmap)
      list(APPEND BENCHMARK_TARGETS dense_map_index_benchmark)

      add_executable(dense_value_index_benchmark test/dense_value_index_benchmark.cpp)
      target_link_libraries(dense_value_index_benchmark PRIVATE dwarfs_common benchmark::benchmark phmap)
      list(APPEND BENCHMARK_TARGETS dense_value_index_benchmark)

      add_executable(packed_int_vector_benchmark test/packed_int_vector_benchmark.cpp)
      target_link_libraries(packed_int_vector_benchmark PRIVATE dwarfs_common benchmark::benchmark)
      list(APPEND BENCHMARK_TARGETS packed_int_vector_benchmark)

      add_executable(sorted_array_map_benchmark test/sorted_array_map_benchmark.cpp)
      target_link_libraries(sorted_array_map_benchmark PRIVATE benchmark::benchmark)
      list(APPEND BENCHMARK_TARGETS sorted_array_map_benchmark)

      add_executable(nilsimsa_benchmark test/nilsimsa_benchmark.cpp)
      target_link_libraries(nilsimsa_benchmark PRIVATE benchmark::benchmark)
      target_link_libraries(nilsimsa_benchmark PRIVATE dwarfs_writer dwarfs_metadata_thrift)
      list(APPEND BENCHMARK_TARGETS nilsimsa_benchmark)

      add_executable(frozen_benchmark frozen/thrift/lib/cpp2/frozen/test/FrozenBench.cpp)
      target_link_libraries(frozen_benchmark PRIVATE benchmark::benchmark dwarfs_frozen)
      list(APPEND BENCHMARK_TARGETS frozen_benchmark)

      add_executable(frozen_serialization_benchmark frozen/thrift/lib/cpp2/frozen/test/FrozenSerializationBench.cpp)
      target_link_libraries(frozen_serialization_benchmark PRIVATE benchmark::benchmark frozen_example_thrift)
      list(APPEND BENCHMARK_TARGETS frozen_serialization_benchmark)

      add_executable(checksum_benchmark test/checksum_benchmark.cpp)
      target_link_libraries(checksum_benchmark PRIVATE dwarfs_common benchmark::benchmark)
      list(APPEND BENCHMARK_TARGETS checksum_benchmark)
    endif()

    list(APPEND BINARY_TARGETS ${BENCHMARK_TARGETS})

    foreach(tgt ${BENCHMARK_TARGETS})
      if(CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
        # <benchmark.h> currently triggers this by using __COUNTER__
        target_compile_options(${tgt} PRIVATE -Wno-c2y-extensions)
      endif()
    endforeach()
  endif()
endif()

if(WITH_LIBDWARFS AND WITH_FUZZ)
  add_executable(fuzz_categorizers test/fuzz_categorizers.cpp)
  target_link_libraries(fuzz_categorizers PRIVATE dwarfs_writer)
  list(APPEND BINARY_TARGETS fuzz_categorizers)

  add_executable(fuzz_mkdwarfs test/fuzz_mkdwarfs.cpp)
  target_link_libraries(fuzz_mkdwarfs PRIVATE mkdwarfs_main dwarfs_test_helpers)
  list(APPEND BINARY_TARGETS fuzz_mkdwarfs)

  add_executable(fuzz_reader test/fuzz_reader.cpp)
  target_link_libraries(fuzz_reader PRIVATE dwarfs_reader)
  list(APPEND BINARY_TARGETS fuzz_reader)
endif()

if(BUILD_FSST_MAIN)
  add_executable(fsst_main fsst/fsst.cpp)
  target_link_libraries(fsst_main PRIVATE dwarfs_fsst)
endif()

foreach(tgt ${LIBDWARFS_TARGETS})
  target_include_directories(${tgt} SYSTEM PRIVATE
    $<BUILD_INTERFACE:$<TARGET_PROPERTY:phmap,INTERFACE_INCLUDE_DIRECTORIES>>
  )
endforeach()

foreach(tgt ${LIBDWARFS_TARGETS} ${LIBDWARFS_OBJECT_TARGETS}
            ${THRIFT_LITE_LIB_TARGETS}
            dwarfs_test_helpers dwarfs_test_main
            ${BINARY_TARGETS} ${TEST_TARGETS} ${MAIN_TARGETS})
  if(NOT TARGET ${tgt})
    continue()
  endif()

  set_target_properties(${tgt} PROPERTIES EXPORT_COMPILE_COMMANDS ON)

  target_link_libraries(${tgt} PUBLIC Threads::Threads Boost::boost)

  if(WITH_LIBDWARFS)
    target_include_directories(${tgt} PUBLIC
      $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
      $<INSTALL_INTERFACE:include>
    )
  else()
    # This is a workaround to *enforce* the include path in case we're in a
    # setup where libdwarfs is installed in a local path but some of its
    # dependencies are installed in a system path *AND* there's a different
    # version of libdwarfs *ALSO* installed in the system path.
    target_include_directories(${tgt} BEFORE PUBLIC ${DWARFS_INCLUDE_DIR})
  endif()

  target_include_directories(${tgt} SYSTEM PUBLIC
    $<BUILD_INTERFACE:$<TARGET_PROPERTY:range-v3::range-v3,INTERFACE_INCLUDE_DIRECTORIES>>
  )

  if("${CMAKE_CXX_COMPILER_ID}" STREQUAL "GNU" OR
     "${CMAKE_CXX_COMPILER_ID}" STREQUAL "Clang")
    target_compile_options(${tgt} PRIVATE -Wall -Wextra -pedantic)
  endif()

  if("${CMAKE_CXX_COMPILER_ID}" STREQUAL "GNU")
    target_compile_options(${tgt} PRIVATE -Wno-stringop-overflow)
  endif()

  if(NOT ${tgt} MATCHES "fsst")
    if("${CMAKE_CXX_COMPILER_ID}" STREQUAL "GNU" OR
       "${CMAKE_CXX_COMPILER_ID}" STREQUAL "Clang")
      target_compile_options(${tgt} PRIVATE
        $<$<COMPILE_LANGUAGE:CXX>:
          -Wold-style-cast
          -Wnon-virtual-dtor
          -Wsuggest-override
          -Wpessimizing-move
        >
        -Wfloat-equal
        -Wcast-align
        -Wpointer-arith
        -Wformat=2
      )
      # if(DWARFS_GIT_BUILD)
      #   target_compile_options(${tgt} PRIVATE -Werror)
      # endif()
    endif()

    if("${CMAKE_CXX_COMPILER_ID}" STREQUAL "Clang")
      target_compile_options(${tgt} PRIVATE
        -Wnull-dereference  # this is too flaky with GCC
        -Wno-c2y-extensions # TODO: remove once https://github.com/llvm/llvm-project/pull/196689 is released
      )
    endif()

    if("${CMAKE_CXX_COMPILER_ID}" STREQUAL "GNU")
      target_compile_options(${tgt} PRIVATE
        -Wlogical-op
        -Wduplicated-cond
        -Wduplicated-branches
        -Wmisleading-indentation
      )
      if(NOT ${tgt} MATCHES "frozen")
        target_compile_options(${tgt} PRIVATE
          $<$<COMPILE_LANGUAGE:CXX>:-Wuseless-cast>
        )
      endif()
      if("${CMAKE_CXX_COMPILER_VERSION}" VERSION_GREATER_EQUAL "14")
        if(NOT ${tgt} MATCHES "frozen")
          target_compile_options(${tgt} PRIVATE $<$<COMPILE_LANGUAGE:CXX>:-Wnrvo -Wno-error=nrvo>)
        endif()
      endif()
    endif()

    if("${CMAKE_CXX_COMPILER_ID}" STREQUAL "MSVC")
      target_compile_definitions(${tgt} PRIVATE _CRT_SECURE_NO_WARNINGS)

      # See: https://github.com/cpp-best-practices/cppbestpractices/blob/master/02-Use_the_Tools_Available.md
      target_compile_options(${tgt} PRIVATE
        /W4 # Baseline reasonable warnings
        # Too noisy:
        # /w14242 # 'identifier': conversion from 'type1' to 'type2', possible loss of data
        /w14254 # 'operator': conversion from 'type1:field_bits' to 'type2:field_bits', possible loss of data
        /w14263 # 'function': member function does not override any base class virtual member function
        /w14265 # 'classname': class has virtual functions, but destructor is not virtual instances of this class may not
                # be destructed correctly
        /w14287 # 'operator': unsigned/negative constant mismatch
        /we4289 # nonstandard extension used: 'variable': loop control variable declared in the for-loop is used outside
                # the for-loop scope
        /w14296 # 'operator': expression is always 'boolean_value'
        /w14311 # 'variable': pointer truncation from 'type1' to 'type2'
        /w14545 # expression before comma evaluates to a function which is missing an argument list
        /w14546 # function call before comma missing argument list
        /w14547 # 'operator': operator before comma has no effect; expected operator with side-effect
        /w14549 # 'operator': operator before comma has no effect; did you intend 'operator'?
        /w14555 # expression has no effect; expected expression with side- effect
        /w14619 # pragma warning: there is no warning number 'number'
        /w14640 # Enable warning on thread un-safe static member initialization
        /w14826 # Conversion from 'type1' to 'type2' is sign-extended. This may cause unexpected runtime behavior.
        /w14905 # wide string literal cast to 'LPSTR'
        /w14906 # string literal cast to 'LPWSTR'
        /w14928 # illegal copy-initialization; more than one user-defined conversion has been implicitly applied

        /wd4456 # declaration hides previous local declaration
        /wd4324 # structure was padded due to alignment specifier
        /wd4996 # the POSIX name for this item is deprecated
        /wd4702 # unreachable code
      )
      if(DWARFS_GIT_BUILD)
        target_compile_options(${tgt} PRIVATE /WX)
      endif()
    endif()
  endif()

  if(${tgt} MATCHES "fuzz_")
    target_compile_options(${tgt} PRIVATE
      -Wno-gnu-statement-expression-from-macro-expansion
      -Wno-old-style-cast
    )
  endif()

  if(ENABLE_COVERAGE)
    if("${CMAKE_CXX_COMPILER_ID}" STREQUAL "GNU")
      target_compile_options(${tgt} PRIVATE --coverage -fno-omit-frame-pointer)
      target_link_options(${tgt} PRIVATE --coverage)
    elseif("${CMAKE_CXX_COMPILER_ID}" STREQUAL "Clang")
      target_compile_options(
        ${tgt} PRIVATE -fprofile-instr-generate -fcoverage-mapping
                       -fno-omit-frame-pointer)
      target_link_options(${tgt} PRIVATE -fprofile-instr-generate
                          -fcoverage-mapping)
      if(DEFINED ENV{GITHUB_WORKSPACE})
        target_compile_options(${tgt} PRIVATE -fcoverage-prefix-map=${CMAKE_SOURCE_DIR}=$ENV{GITHUB_WORKSPACE}
                                              -ffile-compilation-dir=$ENV{GITHUB_WORKSPACE})
        target_link_options(${tgt} PRIVATE -fcoverage-prefix-map=${CMAKE_SOURCE_DIR}=$ENV{GITHUB_WORKSPACE}
                                           -ffile-compilation-dir=$ENV{GITHUB_WORKSPACE})
      endif()
    endif()
    target_compile_definitions(${tgt} PRIVATE DWARFS_COVERAGE_ENABLED=1)
  endif()

  if(WIN32)
    target_link_libraries(${tgt} PRIVATE ntdll.lib dbghelp.lib psapi.lib shlwapi.lib)
  endif()
endforeach()

if(ENABLE_COVERAGE)
  foreach(tgt ${BINARY_TARGETS} ${TEST_TARGETS})
    list(APPEND _PROFILE_OBJECTS -object=$<TARGET_FILE:${tgt}>)
  endforeach()
  # TODO: try `--unify-instantiations` instead of `-skip-branches` once we're on LLVM 21
  add_custom_target(
    coverage
    COMMAND ${CMAKE_COMMAND} -E remove_directory ${CMAKE_BINARY_DIR}/coverage
    COMMAND ${CMAKE_COMMAND} -E make_directory ${CMAKE_BINARY_DIR}/coverage
    COMMAND llvm-profdata merge -sparse ${CMAKE_BINARY_DIR}/profile/*.profraw -o ${CMAKE_BINARY_DIR}/coverage/dwarfs.profdata
    COMMAND llvm-cov export -instr-profile=${CMAKE_BINARY_DIR}/coverage/dwarfs.profdata
                -skip-branches -ignore-filename-regex="\(fsst\|build[^/]*\)/"
                -format=lcov ${_PROFILE_OBJECTS} > ${CMAKE_BINARY_DIR}/coverage/coverage.info
    COMMAND llvm-cov export -instr-profile=${CMAKE_BINARY_DIR}/coverage/dwarfs.profdata
                -skip-branches -ignore-filename-regex="\(fsst\|build[^/]*\)/"
                -format=text ${_PROFILE_OBJECTS} > ${CMAKE_BINARY_DIR}/coverage/coverage.json
    COMMAND genhtml -o ${CMAKE_BINARY_DIR}/coverage/html
                --no-branch-coverage --missed --show-details
                --rc derive_function_end_line=1
                --ignore-errors inconsistent
                --ignore-errors corrupt
                --ignore-errors range
                ${CMAKE_BINARY_DIR}/coverage/coverage.info
    WORKING_DIRECTORY ${CMAKE_BINARY_DIR}
  )
endif()

if(CMAKE_BUILD_TYPE STREQUAL Release)
  # not sure why exactly, copied from fsst/CMakeLists.txt
  set_source_files_properties(fsst/fsst_avx512.cpp PROPERTIES COMPILE_FLAGS -O1)
endif()

foreach(tgt dwarfs_test_helpers thrift1
            ${LIBDWARFS_TARGETS} ${LIBDWARFS_OBJECT_TARGETS}
            ${BINARY_TARGETS} ${TEST_TARGETS} ${MAIN_TARGETS})
  if(TARGET ${tgt})
    if(ENABLE_ASAN)
      target_compile_options(${tgt} PRIVATE -fsanitize=address
                                            -fno-omit-frame-pointer)
      target_link_options(${tgt} PRIVATE -fsanitize=address)
    endif()

    if(ENABLE_TSAN)
      target_compile_options(${tgt} PRIVATE -fsanitize=thread
                                            -fno-omit-frame-pointer)
      target_link_options(${tgt} PRIVATE -fsanitize=thread)
    endif()

    if(ENABLE_MSAN)
      target_compile_options(${tgt} PRIVATE -fsanitize=memory
                                            -fsanitize-memory-track-origins
                                            -fno-omit-frame-pointer)
      target_link_options(${tgt} PRIVATE -fsanitize=memory)
    endif()

    if(ENABLE_UBSAN)
      target_compile_options(${tgt} PRIVATE -fsanitize=undefined
                                            -fno-omit-frame-pointer)
      target_link_options(${tgt} PRIVATE -fsanitize=undefined)
    endif()

    if(ENABLE_SANITIZER)
      target_compile_options(${tgt} PRIVATE -fsanitize=${ENABLE_SANITIZER}
                                            -fno-omit-frame-pointer)
      target_link_options(${tgt} PRIVATE -fsanitize=${ENABLE_SANITIZER})
    endif()

  endif()
endforeach()

foreach(tgt ${MAIN_TARGETS} ${BINARY_TARGETS} ${TEST_TARGETS})
  target_link_libraries(${tgt} PRIVATE dwarfs_tool)
  if(STATIC_BUILD_DO_NOT_USE AND USE_MIMALLOC)
    target_link_options(${tgt} BEFORE PRIVATE -lmimalloc)
  endif()
  if(STATIC_BUILD_DO_NOT_USE AND DISABLE_CXA_DEMANGLE)
    target_link_libraries(${tgt} PRIVATE wrap_cxa_demangle)
  endif()
endforeach()

foreach(tgt ${TEST_TARGETS})
  target_link_libraries(${tgt} PRIVATE dwarfs_writer dwarfs_rewrite dwarfs_extractor)
endforeach()

if(STATIC_BUILD_DO_NOT_USE)
  if(WITH_UNIVERSAL_BINARY OR WITH_FUSE_EXTRACT_BINARY)
    # Build stub for self-extracting universal binary.
    add_executable(sfxstub_zstd sfx/stub.c)
    target_compile_options(sfxstub_zstd PRIVATE -O2)

    add_executable(sfxstub_zstd_minimal sfx/stub.c)
    target_compile_options(sfxstub_zstd_minimal PRIVATE -Oz)
    target_compile_definitions(sfxstub_zstd_minimal PRIVATE
      DYNAMIC_BMI2=0
      HUF_FORCE_DECOMPRESS_X1=1
      ZSTD_FORCE_DECOMPRESS_SEQUENCES_SHORT=1
      ZSTD_DECODER_INTERNAL_BUFFER=131072
      # ZSTD_NO_INLINE=1
      # HUF_DISABLE_FAST_DECODE=1
    )

    if(LIBLZ4_FOUND)
      add_executable(sfxstub_lz4 sfx/stub.c)
      target_compile_definitions(sfxstub_lz4 PRIVATE DWARFS_SFX_STUB_USE_LZ4=1)
      target_link_libraries(sfxstub_lz4 PRIVATE PkgConfig::XXHASH PkgConfig::LIBLZ4)
    endif()

    foreach(tgt sfxstub_zstd sfxstub_zstd_minimal sfxstub_lz4)
      if(TARGET ${tgt})
        target_compile_definitions(${tgt} PRIVATE
          NANOPRINTF_USE_FIELD_WIDTH_FORMAT_SPECIFIERS=1
          NANOPRINTF_USE_PRECISION_FORMAT_SPECIFIERS=0
          NANOPRINTF_USE_FLOAT_FORMAT_SPECIFIERS=0
          NANOPRINTF_USE_LARGE_FORMAT_SPECIFIERS=1
          NANOPRINTF_USE_SMALL_FORMAT_SPECIFIERS=0
          NANOPRINTF_USE_BINARY_FORMAT_SPECIFIERS=0
          NANOPRINTF_USE_WRITEBACK_FORMAT_SPECIFIERS=0
          NANOPRINTF_USE_ALT_FORM_FLAG=0
          NANOPRINTF_VISIBILITY_STATIC=1
          NANOPRINTF_IMPLEMENTATION=1
        )
        target_compile_options(${tgt} PRIVATE -fno-stack-protector -fno-asynchronous-unwind-tables)
        target_link_options(${tgt} PRIVATE -Wl,--build-id=none)
        list(APPEND BINARY_TARGETS ${tgt})
        list(APPEND SFXSTUB_TARGETS ${tgt})
      endif()
    endforeach()
  endif()
endif(STATIC_BUILD_DO_NOT_USE)

foreach(tgt ${TEST_TARGETS})
  foreach(num IN ITEMS 1 2 3)
    list(APPEND REALCLEAN_FILES "${tgt}[${num}]_include.cmake")
  endforeach()
endforeach()

foreach(tgt ${BINARY_TARGETS} ${TEST_TARGETS})
  list(APPEND REALCLEAN_FILES $<TARGET_FILE:${tgt}>.manifest)
  if(WIN32)
    list(APPEND REALCLEAN_FILES ${tgt}.ilk ${tgt}.pdb)
  endif()
endforeach()

add_custom_target(
  realclean
  COMMAND ${CMAKE_MAKE_PROGRAM} clean
  COMMAND ${CMAKE_COMMAND} -E rm -rf
      cmake_install.cmake install_manifest.txt
      dwarfs_install.cmake package_version.cmake
      CPackConfig.cmake CPackSourceConfig.cmake _CPack_Packages
      CTestTestfile.cmake Testing gtest-shards
      zstd ricepp tools
      include src thrift universal bin lib man1 man5 man7
      vcpkg-manifest-install.log
      Makefile compile_commands.json
      artifacts.env source-artifacts.env
      default.profraw profile
      dwarfs-config-version.cmake
      dwarfs-config.cmake
      dwarfs.ilk dwarfs.pdb
      .ninja_deps .ninja_log build.ninja
      CMakeCache.txt
      ${REALCLEAN_FILES}
)

add_custom_target(
  distclean
  COMMAND ${CMAKE_MAKE_PROGRAM} realclean
  COMMAND ${CMAKE_COMMAND} -E rm -rf _deps
  COMMAND ${CMAKE_COMMAND} -E rm -rf CMakeFiles
)

file(GLOB_RECURSE ALL_SOURCES LIST_DIRECTORIES false
        ${CMAKE_CURRENT_SOURCE_DIR}/frozen/*.h
        ${CMAKE_CURRENT_SOURCE_DIR}/frozen/*.cpp
        ${CMAKE_CURRENT_SOURCE_DIR}/ricepp/*.h
        ${CMAKE_CURRENT_SOURCE_DIR}/ricepp/*.cpp
        ${CMAKE_CURRENT_SOURCE_DIR}/include/*.h
        ${CMAKE_CURRENT_SOURCE_DIR}/src/*.h
        ${CMAKE_CURRENT_SOURCE_DIR}/src/*.cpp
        ${CMAKE_CURRENT_SOURCE_DIR}/tools/include/*.h
        ${CMAKE_CURRENT_SOURCE_DIR}/tools/src/*.cpp
        ${CMAKE_CURRENT_SOURCE_DIR}/sfx/stub.c
        ${CMAKE_CURRENT_SOURCE_DIR}/test/*.h
        ${CMAKE_CURRENT_SOURCE_DIR}/test/*.cpp)

add_custom_target(
  format
  COMMAND clang-format -i ${ALL_SOURCES})

add_custom_target(
  check-format
  COMMAND clang-format --dry-run --Werror ${ALL_SOURCES})

set(_TIDY_SOURCES "-source-filter='.*/(src/.*|ricepp/[^/]*\.cpp|frozen/thrift/lib/cpp2/frozen/[^/]*\.cpp|frozen/thrift/lib/cpp2/frozen/schema/[^/]*\.cpp)'")

add_custom_target(
  tidy
  COMMAND run-clang-tidy -p ${CMAKE_BINARY_DIR} -quiet -use-color ${_TIDY_SOURCES}
  USES_TERMINAL)

add_custom_target(
  tidy-fix
  COMMAND run-clang-tidy -p ${CMAKE_BINARY_DIR} -quiet -use-color -fix ${_TIDY_SOURCES}
  USES_TERMINAL)

if(STATIC_BUILD_DO_NOT_USE OR APPLE)
  if(CMAKE_BUILD_TYPE MATCHES "Release|MinSizeRel")
    foreach(tgt ${BINARY_TARGETS})
      brand_elf_linux(${tgt})
      list(APPEND FILES_TO_STRIP $<TARGET_FILE:${tgt}>)
    endforeach()
    if(APPLE)
      add_custom_target(strip COMMAND strip ${FILES_TO_STRIP})
    else()
      set(STRIP_TOOL strip)
      if(DEFINED ENV{STRIP_TOOL})
        set(STRIP_TOOL $ENV{STRIP_TOOL})
      endif()
      add_custom_target(strip COMMAND ${STRIP_TOOL} $<IF:$<BOOL:${ENABLE_STACKTRACE}>,--strip-debug,--strip-all> --preserve-dates ${FILES_TO_STRIP})
    endif()
  endif()
endif()

set(DWARFS_ARTIFACT_ID "${PRJ_VERSION_FULL}-${CMAKE_SYSTEM_NAME}-${CMAKE_SYSTEM_PROCESSOR}")
if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
  set(DWARFS_ARTIFACT_ID "${DWARFS_ARTIFACT_ID}-gcc")
elseif(CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
  set(DWARFS_ARTIFACT_ID "${DWARFS_ARTIFACT_ID}-clang")
endif()
if(DWARFS_OPTIMIZE)
  set(DWARFS_ARTIFACT_ID "${DWARFS_ARTIFACT_ID}-O${DWARFS_OPTIMIZE}")
endif()
if(CMAKE_BUILD_TYPE STREQUAL "RelWithDebInfo")
  set(DWARFS_ARTIFACT_ID "${DWARFS_ARTIFACT_ID}-reldbg")
elseif(CMAKE_BUILD_TYPE STREQUAL "MinSizeRel")
  set(DWARFS_ARTIFACT_ID "${DWARFS_ARTIFACT_ID}-minsize")
elseif(CMAKE_BUILD_TYPE STREQUAL "Debug")
  set(DWARFS_ARTIFACT_ID "${DWARFS_ARTIFACT_ID}-debug")
endif()
if(ENABLE_STACKTRACE)
  set(DWARFS_ARTIFACT_ID "${DWARFS_ARTIFACT_ID}-stacktrace")
endif()
if(DWARFS_ARTIFACT_SUFFIX)
  set(DWARFS_ARTIFACT_ID "${DWARFS_ARTIFACT_ID}${DWARFS_ARTIFACT_SUFFIX}")
endif()
if(CMAKE_CROSSCOMPILING)
  set(DWARFS_ARTIFACT_ID "${DWARFS_ARTIFACT_ID}-cross-${CMAKE_HOST_SYSTEM_PROCESSOR}")
endif()

if(STATIC_BUILD_DO_NOT_USE OR WIN32)
  if(TARGET dwarfsuniversal)
    list(APPEND UNIVERSAL_TARGETS dwarfsuniversal)
  endif()

  if(TARGET dwarfsfuseextract)
    list(APPEND UNIVERSAL_TARGETS dwarfsfuseextract)
  endif()

  # ppc64le/ppc64 are theoretically supported by UPX, but they currently crash
  #### skip for everything but Windows and use our own sfx stub
  #### we can always prepare a upx-compressed version for release
  # if(${CMAKE_SYSTEM_PROCESSOR} MATCHES "^(i386|x86_64|AMD64|aarch64|arm)$")
  if(WIN32)
    find_program(UPX_EXE NAMES upx upx.exe PATHS "c:/bin" DOC "ultimate packer for executables")
  endif()

  foreach(tgt ${UNIVERSAL_TARGETS})
    get_target_property(TARGET_FILENAME ${tgt} OUTPUT_NAME)
    get_filename_component(TARGET_FILENAME ${TARGET_FILENAME} NAME_WLE)
    set(UNIVERSAL_OUT ${TARGET_FILENAME}-${DWARFS_ARTIFACT_ID}${CMAKE_EXECUTABLE_SUFFIX})
    message(STATUS "Creating universal binary for ${tgt} -> ${UNIVERSAL_OUT}")

    if(ENABLE_STACKTRACE)
      message(WARNING "UPX compression is disabled with ENABLE_STACKTRACE")

      add_custom_command(
        OUTPUT ${UNIVERSAL_OUT}
        COMMAND ${CMAKE_COMMAND} -E copy $<TARGET_FILE:${tgt}> ${UNIVERSAL_OUT}
        WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}
      )
    else()
      if(UPX_EXE)
        # upx -9 is a good compromise between compression ratio and speed
        # also, anything above --best increases the startup time of the compressed
        # executable significantly
        add_custom_command(
          OUTPUT ${UNIVERSAL_OUT}
          COMMAND ${UPX_EXE} -9 --best -o ${UNIVERSAL_OUT} $<TARGET_FILE:${tgt}>
          WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}
        )
      elseif(TARGET sfxstub_lz4 OR TARGET sfxstub_zstd_minimal)
        # Fallback if UPX is not found or doesn't support the target architecture.
        # Prefer lz4 if available (as it is faster), otherwise use zstd.
        if(TARGET sfxstub_zstd_minimal)
          set(_sfx_stub_target sfxstub_zstd_minimal)
          # Sweet spot between compression ratio and decompression speed.
          # set(_sfx_options "--level=16")
          # We'll use the default (`--level=19`, i.e. maximum compression)
          # for now and will potentially re-pack for release.
        else()
          set(_sfx_stub_target sfxstub_lz4)
          set(_sfx_options "--lz4")
        endif()
        add_custom_command(
          OUTPUT ${UNIVERSAL_OUT}
          COMMAND ${CMAKE_SOURCE_DIR}/sfx/pack.py
                      ${_sfx_options}
                      --stub $<TARGET_FILE:${_sfx_stub_target}>
                      --input $<TARGET_FILE:${tgt}>
                      --output ${UNIVERSAL_OUT}
          COMMAND ${CMAKE_CROSSCOMPILING_EMULATOR} ${CMAKE_CURRENT_BINARY_DIR}/${UNIVERSAL_OUT}
                      --extract-wrapped-binary ${UNIVERSAL_OUT}.extracted
          COMMAND ${CMAKE_COMMAND} -E compare_files ${UNIVERSAL_OUT}.extracted $<TARGET_FILE:${tgt}>
          COMMAND ${CMAKE_COMMAND} -E remove ${UNIVERSAL_OUT}.extracted
          WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}
          COMMENT "UPX not found/supported, using ${_sfx_stub_target} for universal binary"
          DEPENDS ${CMAKE_SOURCE_DIR}/sfx/pack.py
                  ${_sfx_stub_target} ${tgt}
        )
      else()
        add_custom_command(
          OUTPUT ${UNIVERSAL_OUT}
          COMMAND ${CMAKE_COMMAND} -E copy $<TARGET_FILE:${tgt}> ${UNIVERSAL_OUT}
          WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}
          COMMENT "UPX not found/supported, copying binary without compression"
        )
      endif()
    endif()

    list(APPEND COPYABLE_ARTIFACTS ${CMAKE_CURRENT_BINARY_DIR}/${UNIVERSAL_OUT})
    set(ARTIFACT_ENV_LIST "${ARTIFACT_ENV_LIST}${tgt}_binary=${UNIVERSAL_OUT}\n")
  endforeach()

  add_custom_target(universal_upx DEPENDS ${COPYABLE_ARTIFACTS})
endif()

if(DEFINED ENV{GITHUB_REF_TYPE})
  message(STATUS "GITHUB_REF_TYPE: $ENV{GITHUB_REF_TYPE}")
  message(STATUS "GITHUB_REF_NAME: $ENV{GITHUB_REF_NAME}")
  message(STATUS "GITHUB_RUN_ID: $ENV{GITHUB_RUN_ID}")
  message(STATUS "GITHUB_RUN_NUMBER: $ENV{GITHUB_RUN_NUMBER}")
  message(STATUS "GITHUB_RUN_ATTEMPT: $ENV{GITHUB_RUN_ATTEMPT}")

  if("$ENV{GITHUB_REF_TYPE}" STREQUAL "tag")
    set(ARTIFACTS_SUBDIR "releases/$ENV{GITHUB_REF_NAME}@${PRJ_GIT_REV}")
  else()
    set(ARTIFACTS_SUBDIR "builds/$ENV{GITHUB_RUN_NUMBER}.$ENV{GITHUB_RUN_ATTEMPT}-${PRJ_VERSION_FULL}")
  endif()

  set(ARTIFACTS_FULL_PATH "${DWARFS_ARTIFACTS_DIR}/${ARTIFACTS_SUBDIR}")

  if(WIN32)
    set(PACKAGE_EXT ".7z")
  else()
    set(PACKAGE_EXT ".tar.zst")
  endif()

  set(SOURCE_TARBALL "${CMAKE_PROJECT_NAME}-${PRJ_VERSION_FULL}${PACKAGE_EXT}")

  add_custom_target(copy_source_artifacts
    COMMAND ${CMAKE_COMMAND} -E make_directory ${ARTIFACTS_FULL_PATH}
    COMMAND ${CMAKE_COMMAND} -E copy ${CMAKE_CURRENT_BINARY_DIR}/${SOURCE_TARBALL} ${ARTIFACTS_FULL_PATH}
    COMMAND ${CMAKE_COMMAND} -E make_directory ${DWARFS_ARTIFACTS_DIR}/cache
    COMMAND ${CMAKE_COMMAND} -E create_symlink ../${ARTIFACTS_SUBDIR}/${SOURCE_TARBALL}
                ${DWARFS_ARTIFACTS_DIR}/cache/dwarfs-source-$ENV{GITHUB_RUN_NUMBER}${PACKAGE_EXT}
  )

  set(DWARFS_TEST_LOG_ID "" CACHE STRING "Unique CI config id for test logs")

  if(WITH_TESTS AND DWARFS_ARTIFACTS_DIR)
    if(NOT DWARFS_TEST_LOG_ID MATCHES "^[A-Za-z0-9][A-Za-z0-9_.-]*$")
      message(FATAL_ERROR "DWARFS_TEST_LOG_ID must be a nonempty filename-safe CI config id")
    endif()

    set(TEST_LOG_PHASE "")
    if(WITH_LIBDWARFS)
      string(APPEND TEST_LOG_PHASE "-lib")
    endif()
    if(WITH_TOOLS)
      string(APPEND TEST_LOG_PHASE "-tools")
    endif()
    if(WITH_FUSE_DRIVER)
      string(APPEND TEST_LOG_PHASE "-fuse")
    endif()

    add_custom_target(copy_test_logs
      COMMAND ${CMAKE_COMMAND} -E make_directory "${ARTIFACTS_FULL_PATH}"
      COMMAND ${CMAKE_COMMAND} -E copy
          "${CMAKE_CURRENT_BINARY_DIR}/ctest.xml"
          "${ARTIFACTS_FULL_PATH}/${CMAKE_PROJECT_NAME}-${PRJ_VERSION_FULL}-${DWARFS_TEST_LOG_ID}${TEST_LOG_PHASE}-ctest.xml"
      VERBATIM
    )
  endif()

  if(STATIC_BUILD_DO_NOT_USE OR WIN32)
    if(NOT ONLY_UNIVERSAL_BINARIES)
      set(ARTIFACT_ENV_LIST "${ARTIFACT_ENV_LIST}binary_tarball=${CMAKE_PROJECT_NAME}-${DWARFS_ARTIFACT_ID}${PACKAGE_EXT}\n")
      list(APPEND COPYABLE_ARTIFACTS ${CMAKE_CURRENT_BINARY_DIR}/${CMAKE_PROJECT_NAME}-${DWARFS_ARTIFACT_ID}${PACKAGE_EXT})
    endif()

    file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/artifacts.env" "${ARTIFACT_ENV_LIST}")

    add_custom_command(
      OUTPUT _copy_artifacts
      COMMAND ${CMAKE_COMMAND} -E make_directory ${ARTIFACTS_FULL_PATH}
      COMMAND ${CMAKE_COMMAND} -E copy -t ${ARTIFACTS_FULL_PATH} ${COPYABLE_ARTIFACTS}
    )

    foreach(tgt ${SFXSTUB_TARGETS})
      add_custom_command(
        OUTPUT _copy_artifacts APPEND
        COMMAND ${CMAKE_COMMAND} -E copy
            ${CMAKE_CURRENT_BINARY_DIR}/${tgt}
            ${ARTIFACTS_FULL_PATH}/${tgt}-${DWARFS_ARTIFACT_ID}
      )
    endforeach()

    if(WITH_BENCHMARKS)
      foreach(tgt ${BENCHMARK_TARGETS})
        add_custom_command(
          OUTPUT _copy_artifacts APPEND
          COMMAND ${CMAKE_COMMAND} -E copy
              ${CMAKE_CURRENT_BINARY_DIR}/${tgt}${CMAKE_EXECUTABLE_SUFFIX}
              ${ARTIFACTS_FULL_PATH}/${tgt}-${DWARFS_ARTIFACT_ID}${CMAKE_EXECUTABLE_SUFFIX}
        )
      endforeach()

      if (ENABLE_RICEPP AND benchmark_FOUND)
        add_custom_command(
          OUTPUT _copy_artifacts APPEND
          COMMAND ${CMAKE_COMMAND} -E copy
              ${CMAKE_CURRENT_BINARY_DIR}/ricepp/ricepp_benchmark_fits${CMAKE_EXECUTABLE_SUFFIX}
              ${ARTIFACTS_FULL_PATH}/ricepp_benchmark_fits-${DWARFS_ARTIFACT_ID}${CMAKE_EXECUTABLE_SUFFIX}
        )
      endif()
    endif()

    add_custom_target(copy_artifacts DEPENDS _copy_artifacts)
    set_source_files_properties(_copy_artifacts PROPERTIES SYMBOLIC ON)
  endif()
endif()

configure_file("${PROJECT_SOURCE_DIR}/cmake/dwarfs_install.cmake.in" dwarfs_install.cmake @ONLY)
set(CPACK_INSTALL_SCRIPT "${CMAKE_CURRENT_BINARY_DIR}/dwarfs_install.cmake")

if(WIN32)
  set(CPACK_GENERATOR "7Z")
  set(CPACK_ARCHIVE_COMPRESSION_LEVEL 3)
else()
  # use TZST and later re-pack as TXZ
  set(CPACK_GENERATOR "TZST")
  set(CPACK_ARCHIVE_COMPRESSION_LEVEL 11)
endif()
set(CPACK_SOURCE_GENERATOR "${CPACK_GENERATOR}")
set(CPACK_THREADS 0)
set(CPACK_PACKAGE_VERSION_MAJOR "${PRJ_VERSION_MAJOR}")
set(CPACK_PACKAGE_VERSION_MINOR "${PRJ_VERSION_MINOR}")
set(CPACK_PACKAGE_VERSION_PATCH "${PRJ_VERSION_PATCH}")
set(CPACK_SOURCE_PACKAGE_FILE_NAME "${CMAKE_PROJECT_NAME}-${PRJ_VERSION_FULL}")
set(CPACK_PACKAGE_FILE_NAME "${CMAKE_PROJECT_NAME}-${DWARFS_ARTIFACT_ID}")
set(CPACK_PACKAGE_DESCRIPTION_SUMMARY "dwarfs - A high compression read-only file system")
set(CPACK_PACKAGE_VENDOR "Marcus Holland-Moritz <github@mhxnet.de>")
set(CPACK_PACKAGE_DESCRIPTION_FILE "${CMAKE_CURRENT_SOURCE_DIR}/README.md")
set(CPACK_RESOURCE_FILE_LICENSE "${CMAKE_CURRENT_SOURCE_DIR}/LICENSE")
list(APPEND CPACK_SOURCE_IGNORE_FILES
  "\\.git/"
  "${CMAKE_SOURCE_DIR}/build.*"
  "${CMAKE_SOURCE_DIR}/@"
  "/\\."
  ".*~$"
  "${CMAKE_SOURCE_DIR}/doc/.*\\.png$"
  "${CMAKE_SOURCE_DIR}/doc/.*\\.gif$"
)
set(CPACK_VERBATIM_VARIABLES YES)

include(CPack)
