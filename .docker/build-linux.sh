#!/bin/bash

# SPDX-FileCopyrightText: Copyright (c) Marcus Holland-Moritz
# SPDX-License-Identifier: MIT

set -ex

export CCACHE_CONFIGPATH=/workspace/.docker/ccache.conf

if [[ -n "$GITHUB_RUN_ID" ]]; then
    WORKFLOW_LOG_DIR="/artifacts/workflow-logs/${GITHUB_RUN_ID}.${GITHUB_RUN_ATTEMPT}"
    NINJA_LOG_FILE="${WORKFLOW_LOG_DIR}/ninja-${BUILD_ARCH},${CROSS_ARCH},${BUILD_DIST},${BUILD_TYPE}.log"
    BUILD_LOG_FILE="${WORKFLOW_LOG_DIR}/build-${BUILD_ARCH},${CROSS_ARCH},${BUILD_DIST},${BUILD_TYPE}.log"
    mkdir -p "$WORKFLOW_LOG_DIR"

    log() {
        local event="$1"
        # log timestamp (with microsecond resolution) + tab + event
        echo "$(python3 - <<<'from datetime import datetime; print(datetime.now().isoformat())')	$event" >> "$BUILD_LOG_FILE"
    }

    retry() {
      local attempt=1 max=5 delay=15
      while true; do
        if "$@"; then return 0; fi
        if [ "$attempt" -ge "$max" ]; then
          echo "'$*' still failing after $attempt attempts, giving up." >&2
          return 1
        fi
        echo "'$*' failed (attempt $attempt/$max), retrying in ${delay}s..." >&2
        sleep "$delay"
        attempt=$((attempt + 1))
        delay=$((delay * 2))
      done
    }

    REPO_LIST=(
      google/googletest
      greg7mdp/parallel-hashmap
      fmtlib/fmt
      # ericniebler/range-v3
    )

    LOCAL_REPO_PATH=/local/repos
    UPDATE_LOCK_FILE="$LOCAL_REPO_PATH/.update.lock"
    REPO_STAMP_DIR="$LOCAL_REPO_PATH/.last-update"

    mkdir -p "$LOCAL_REPO_PATH" "$REPO_STAMP_DIR"

    (
      flock -w 900 9 || { echo "Timed out waiting for repo lock." >&2; exit 1; }

      log "begin:repo-update"

      declare -A WANTED=()
      for repo in "${REPO_LIST[@]}"; do
        reponame=$(basename "$repo")
        [ -n "$reponame" ] || { echo "Empty repo name in REPO_LIST." >&2; exit 1; }
        WANTED[$reponame]=$repo
      done

      # drop clones that are no longer in the list
      for dir in "$LOCAL_REPO_PATH"/*/; do
        [ -d "$dir/.git" ] || continue  # don't touch what we didn't clone
        reponame=$(basename "$dir")
        if [ -z "${WANTED[$reponame]+set}" ]; then
          echo "Removing $reponame: no longer in REPO_LIST."
          rm -rf "$dir" "$REPO_STAMP_DIR/$reponame"
        fi
      done

      for repo in "${REPO_LIST[@]}"; do
        reponame=$(basename "$repo")
        repodir="$LOCAL_REPO_PATH/$reponame"
        stamp="$REPO_STAMP_DIR/$reponame"

        if [ ! -d "$repodir/.git" ]; then
          echo "Cloning $repo."
          rm -rf "$repodir.tmp" "$repodir"
          time retry git clone "https://github.com/$repo.git" "$repodir.tmp"
          mv "$repodir.tmp" "$repodir"
          touch "$stamp"
        elif [ -f "$stamp" ] && [ -n "$(find "$stamp" -mmin -180)" ]; then
          echo "Skipping $reponame: updated in the last three hours."
        else
          echo "Fetching $reponame."
          time retry git -C "$repodir" fetch --prune
          touch "$stamp"
        fi
      done

      log "end:repo-update"
    ) 9>"$UPDATE_LOCK_FILE"

    export DWARFS_LOCAL_REPO_PATH="$LOCAL_REPO_PATH"

    if [[ "-$BUILD_TYPE-" == *-debug-* ]] && [[ "-$BUILD_TYPE-" != *-coverage-* ]] &&
       [[ "-$BUILD_TYPE-" != *-[atm]san-* ]] && [[ "-$BUILD_TYPE-" != *-ubsan-* ]]; then
      export DWARFS_SKIP_SLOW_TESTS=1
    fi

    cd "$HOME"

    rm -rf dwarfs dwarfs-*

    if [[ "$BUILD_FROM_TARBALL" == "1" ]]; then
      log "begin:tarball-extract"
      tar xf "/artifacts/cache/dwarfs-source-${GITHUB_RUN_NUMBER}.tar.zst"
      ln -s dwarfs-* dwarfs
      log "end:tarball-extract"
    else
      git config --global --add safe.directory /workspace
      ln -s /workspace dwarfs
    fi

    rm -rf build
    mkdir build
    cd build
else
    BUILD_SPEC="$1"
    BUILD_TYPE="$2"

    if [[ -z "$BUILD_SPEC" ]] || [[ -z "$BUILD_TYPE" ]]; then
        echo "Usage: $0 <build-spec> <build-type>"
        exit 1
    fi

    # decompose BUILD_SPEC ("BUILD_ARCH-BUILD_DIST[-CROSS_ARCH]")
    BUILD_ARCH="$(echo "$BUILD_SPEC" | cut -d- -f1)"
    BUILD_DIST="$(echo "$BUILD_SPEC" | cut -d- -f2)"
    CROSS_ARCH="$(echo "$BUILD_SPEC" | cut -d- -f3)"

    log() {
        return
    }
fi

ARCH="$(uname -m)"

if [[ "$BUILD_DIST" == "alpine" ]]; then
  GCC_VERSION=
  CLANG_VERSION=-23
elif [[ "$BUILD_DIST" == "ubuntu-2204" ]]; then
  GCC_VERSION=-12
  CLANG_VERSION=-15
elif [[ "$BUILD_DIST" == "ubuntu" ]]; then
  GCC_VERSION=-16
  CLANG_VERSION=-22
elif [[ "$BUILD_DIST" == "debian-testing" ]]; then
  GCC_VERSION=-16
  CLANG_VERSION=-21
else
  GCC_VERSION=-14
  CLANG_VERSION=-19
fi

case "-$BUILD_TYPE-" in
  *-ninja-*)
    CMAKE_TOOL_ARGS="-GNinja"
    SAVE_BUILD_LOG="cp -a .ninja_log $NINJA_LOG_FILE"
    ;;
  *-make-*)
    CMAKE_TOOL_ARGS=
    SAVE_BUILD_LOG=
    ;;
  *)
    echo "missing build tool in: $BUILD_TYPE"
    exit 1
esac

case "$RUNNER_NAME" in
  *-gandalf*|*-sauron*)
    PARALLEL_JOBS=$(( 3 * $(nproc) / 4 ))
    ;;
  *)
    PARALLEL_JOBS=$(( $(nproc) + 2 ))
    ;;
esac

if [[ "$BUILD_ARCH" == "arm64v8" ]] && [[ "-$BUILD_TYPE-" == *-lto-* ]] && [[ "-$BUILD_TYPE-" == *-ninja-* ]]; then
    LINKER_JOBS=$(( $PARALLEL_JOBS / 2 ))
    CMAKE_TOOL_ARGS="${CMAKE_TOOL_ARGS} -DCMAKE_JOB_POOLS=link=${LINKER_JOBS} -DCMAKE_JOB_POOL_LINK=link"
fi

echo "Using $PARALLEL_JOBS parallel jobs for building on ${RUNNER_NAME:-local machine}"

BUILD_TOOL="cmake --build . -j$PARALLEL_JOBS"
BUILD_TARGET="$BUILD_TOOL --target"

CMAKE_ARGS="${CMAKE_TOOL_ARGS}"

case "-$BUILD_TYPE-" in
  *-gcc-*)
    case "-$BUILD_DIST-" in
      *-ubuntu-*|*-debian-*)
        export CC=gcc$GCC_VERSION CXX=g++$GCC_VERSION
        ;;
      *)
        export CC=gcc CXX=g++
        ;;
    esac
    export COMPILER=gcc
    ;;
  *-oldgcc-*)
    export CC=gcc-12 CXX=g++-12
    ;;
  *-clang-*)
    case "-$BUILD_DIST-" in
      *-ubuntu-*|*-debian-*|*-alpine-*)
        export CC=clang$CLANG_VERSION CXX=clang++$CLANG_VERSION
        ;;
      *)
        export CC=clang CXX=clang++
        ;;
    esac
    export COMPILER=clang
    ;;
  *-oldclang-*)
    export CC=clang-18 CXX=clang++-18
    ;;
  *)
    echo "missing compiler in: $BUILD_TYPE"
    exit 1
esac

# Sanitizers that need *everything* to be instrumented, including the C++
# standard library, use dedicated variants of the musl toolchain.
TOOLCHAIN_SANITIZER=
case "-$BUILD_TYPE-" in
  *-msan-*)
    if [[ "$BUILD_DIST" != "alpine" ]]; then
      echo "MSan builds are only supported with the Alpine toolchain" >&2
      exit 1
    fi
    TOOLCHAIN_SANITIZER=msan
    ;;
esac

# Static builds and toolchain sanitizer builds both use the musl toolchain.
USE_MUSL_TOOLCHAIN=
if [[ "-$BUILD_TYPE-" == *-static-* ]] || [[ -n "$TOOLCHAIN_SANITIZER" ]]; then
  USE_MUSL_TOOLCHAIN=1
fi

unset CFLAGS
unset CXXFLAGS
unset LDFLAGS

case "-$BUILD_TYPE-" in
  *-debug-*)
    CMAKE_ARGS="${CMAKE_ARGS} -DCMAKE_BUILD_TYPE=Debug"
    ;;
  *-release-*)
    CMAKE_ARGS="${CMAKE_ARGS} -DCMAKE_BUILD_TYPE=Release"
    if [[ "-$BUILD_TYPE-" != *-minimal-* ]]; then
      # CMAKE_ARGS="${CMAKE_ARGS} -DWITH_BENCHMARKS=1"
      if [[ "-$BUILD_TYPE-" != *-lto-* ]]; then
        CMAKE_ARGS="${CMAKE_ARGS} -DWITH_ALL_BENCHMARKS=1"
      fi
    fi
    if [[ "-$BUILD_TYPE-" == *-static-* ]]; then
      export CFLAGS="-ffunction-sections -fdata-sections -fvisibility=hidden -fmerge-all-constants"
      export CXXFLAGS="${CFLAGS}"
      export LDFLAGS="-Wl,--gc-sections"
    fi
    ;;
  *-relsize-*)
    CMAKE_ARGS="${CMAKE_ARGS} -DCMAKE_BUILD_TYPE=MinSizeRel"
    if [[ "-$BUILD_TYPE-" != *-minimal-* ]]; then
      # CMAKE_ARGS="${CMAKE_ARGS} -DWITH_BENCHMARKS=1"
      if [[ "-$BUILD_TYPE-" != *-small-* ]] && [[ "-$BUILD_TYPE-" != *-noub-* ]]; then
        CMAKE_ARGS="${CMAKE_ARGS} -DWITH_ALL_BENCHMARKS=1"
      fi
    fi
    if [[ "-$BUILD_TYPE-" == *-static-* ]]; then
      export CFLAGS="-ffunction-sections -fdata-sections -fvisibility=hidden -fmerge-all-constants"
      export CXXFLAGS="${CFLAGS}"
      export LDFLAGS="-Wl,--gc-sections"
    fi
    export COMPILER="${COMPILER}-minsize"
    ;;
  *-reldbg-*)
    CMAKE_ARGS="${CMAKE_ARGS} -DCMAKE_BUILD_TYPE=RelWithDebInfo"
    ;;
  *)
    echo "missing build type: $BUILD_TYPE"
    exit 1
esac

case "-$BUILD_TYPE-" in
  *-static-*)
    case "$CROSS_ARCH" in
      ppc64)
         # https://github.com/rui314/mold/issues/1498
         # https://github.com/rui314/mold/issues/1699
         CMAKE_ARGS="${CMAKE_ARGS} -DDISABLE_MOLD=1"
         export LDFLAGS="${LDFLAGS} -fuse-ld=lld"
         ;;
      *)
         export LDFLAGS="${LDFLAGS} -fuse-ld=mold -Wl,--thread-count=$PARALLEL_JOBS"
         ;;
    esac
    ;;
esac

_MARCH="${CROSS_ARCH}"
if [[ -z "$CROSS_ARCH" ]]; then
  _MARCH="${ARCH}"
fi

case "-$BUILD_TYPE-" in
  *-lto-*)
    # -DFMT_HEADER_ONLY=1 increases uncompressed binary size, but reduces
    # compressed binary size, albeit by a tiny amount.
    export CFLAGS="${CFLAGS} -flto=auto -DFMT_HEADER_ONLY=1"
    export CXXFLAGS="${CXXFLAGS} -flto=auto -DFMT_HEADER_ONLY=1"
    export LDFLAGS="${LDFLAGS} -flto=auto"
    export LDFLAGS="${LDFLAGS} -Wl,--icf=all"
    if [[ "-$BUILD_TYPE-" != *-gcc-* ]]; then
      export COMPILER="${COMPILER}-lto"
    fi
    ;;
esac

case "-$BUILD_TYPE-" in
  *-small-*)
    CMAKE_ARGS="${CMAKE_ARGS} -DENABLE_PERFMON=0 -DENABLE_DEBUG_LOGGING=0 -DTRY_ENABLE_BROTLI=0"
    CMAKE_ARGS="${CMAKE_ARGS} -DDISABLE_CXA_DEMANGLE=1 -DTRY_ENABLE_LIBMAGIC=0"
    ;;
  *-minimal-*)
    CMAKE_ARGS="${CMAKE_ARGS} -DENABLE_PERFMON=0 -DENABLE_DEBUG_LOGGING=0 -DWITH_MAN_OPTION=0"
    CMAKE_ARGS="${CMAKE_ARGS} -DTRY_ENABLE_BROTLI=0 -DTRY_ENABLE_LZ4=0 -DTRY_ENABLE_FLAC=0"
    CMAKE_ARGS="${CMAKE_ARGS} -DENABLE_RICEPP=0 -DDISABLE_FILESYSTEM_EXTRACTOR_FORMAT=1"
    CMAKE_ARGS="${CMAKE_ARGS} -DDISABLE_CXA_DEMANGLE=1 -DTRY_ENABLE_LIBMAGIC=0"
    ;;
  *-dev-*)
    CMAKE_ARGS="${CMAKE_ARGS} -DWITH_DEV_TOOLS=1"
    ;;
esac

if [[ "-$BUILD_TYPE-" == *-static-* ]] && [[ "-$BUILD_TYPE-" != *-zxc-* ]]; then
  CMAKE_ARGS="${CMAKE_ARGS} -DTRY_ENABLE_ZXC=0"
fi

case "-$BUILD_TYPE-" in
  *-asan-*)
    CMAKE_ARGS="${CMAKE_ARGS} -DENABLE_ASAN=1"
    ;;
  *-tsan-*)
    CMAKE_ARGS="${CMAKE_ARGS} -DENABLE_TSAN=1"
    ;;
  *-msan-*)
    CMAKE_ARGS="${CMAKE_ARGS} -DENABLE_MSAN=1"
    ;;
  *-ubsan-*)
    CMAKE_ARGS="${CMAKE_ARGS} -DENABLE_UBSAN=1"
    ;;
  *-coverage-*)
    CMAKE_ARGS="${CMAKE_ARGS} -DENABLE_COVERAGE=1"
    ;;
esac

case "-$BUILD_TYPE-" in
  *-asan-*|*-tsan-*|*-msan-*|*-ubsan-*|*-coverage-*)
    CMAKE_ARGS="${CMAKE_ARGS} -DWITH_UNIVERSAL_BINARY=1 -DWITH_FUSE_EXTRACT_BINARY=1 -DWITH_LEGACY_FUSE=1"
    ;;
esac

if [[ "-$BUILD_TYPE-" == *-O2-* ]]; then
  CMAKE_ARGS="${CMAKE_ARGS} -DDWARFS_OPTIMIZE=2"
fi

if [[ "-$BUILD_TYPE-" == *-nojemalloc-* ]]; then
  CMAKE_ARGS="${CMAKE_ARGS} -DUSE_JEMALLOC=0"
fi

if [[ "-$BUILD_TYPE-" == *-mimalloc-* ]]; then
  CMAKE_ARGS="${CMAKE_ARGS} -DUSE_JEMALLOC=0 -DUSE_MIMALLOC=1"
fi

if [[ "-$BUILD_TYPE-" == *-noperfmon-* ]]; then
  CMAKE_ARGS="${CMAKE_ARGS} -DENABLE_PERFMON=0"
fi

if [[ "-$BUILD_TYPE-" == *-noman-* ]]; then
  CMAKE_ARGS="${CMAKE_ARGS} -DWITH_MAN_OPTION=0"
fi

if [[ "-$BUILD_TYPE-" == *-stacktrace-* ]]; then
  CMAKE_ARGS="${CMAKE_ARGS} -DENABLE_STACKTRACE=ON"
fi

if [[ "-$BUILD_TYPE-" == *-source-* ]]; then
  CMAKE_ARGS="${CMAKE_ARGS} -DDWARFS_OPTIMIZE=0"
fi

if [[ -n "$USE_MUSL_TOOLCHAIN" ]]; then
  CMAKE_ARGS="${CMAKE_ARGS} -DWITH_LEGACY_FUSE=1 -DFORCE_BUNDLED_BLAKE3=1"
fi

if [[ "-$BUILD_TYPE-" == *-notest-* ]]; then
  CMAKE_ARGS="${CMAKE_ARGS} -DWITH_TESTS=0"
  RUN_TESTS="echo 'skipping tests'"
  COPY_TEST_LOGS="echo 'no test logs to copy'"
else
  CMAKE_ARGS="${CMAKE_ARGS} -DWITH_TESTS=1"
  RUN_TESTS="ctest --output-on-failure -j$(nproc) --output-junit ctest.xml"
  COPY_TEST_LOGS="${BUILD_TARGET} copy_test_logs"
  if [[ -n "$GITHUB_RUN_ID" ]]; then
    CMAKE_ARGS="${CMAKE_ARGS} -DDWARFS_GTEST_USE_SHARDS=ON"
    COST_DIR="/local/ctest-cost/${RUNNER_NAME}/${BUILD_ARCH}-${BUILD_DIST}/${CROSS_ARCH:-native}/${BUILD_TYPE}"
    COST_DIR="${COST_DIR}/slow-${DWARFS_SKIP_SLOW_TESTS:-0}_fuse-${DWARFS_SKIP_FUSE_TESTS:-0}"
    CMAKE_ARGS="${CMAKE_ARGS} -DDWARFS_CTEST_COST_DIR=${COST_DIR}"
    RUN_TESTS="env CTEST_PARALLEL_LEVEL=$(nproc) cmake --build . --target test_ci"
  fi
fi

CMAKE_ARGS="${CMAKE_ARGS} -DDWARFS_ARTIFACTS_DIR=/artifacts"
TEST_LOG_ID="linux-${BUILD_ARCH}-${BUILD_DIST}-${CROSS_ARCH:-native}-${BUILD_TYPE}"
CMAKE_ARGS="${CMAKE_ARGS} -DDWARFS_TEST_LOG_ID=${TEST_LOG_ID}"

SUFFIX=""

if [[ "$BUILD_DIST" == "alpine" ]]; then
  SUFFIX="-musl"

  if [[ "-$BUILD_TYPE-" == *-minimal-* ]]; then
    SUFFIX="${SUFFIX}-minimal"
  fi

  if [[ "-$BUILD_TYPE-" == *-small-* ]]; then
    SUFFIX="${SUFFIX}-small"
  fi

  if [[ "-$BUILD_TYPE-" == *-mimalloc-* ]]; then
    SUFFIX="${SUFFIX}-mimalloc"
  fi

  if [[ "-$BUILD_TYPE-" == *-libressl-* ]]; then
    SUFFIX="${SUFFIX}-libressl"
  fi

  if [[ "-$BUILD_TYPE-" == *-zxc-* ]]; then
    SUFFIX="${SUFFIX}-zxc"
  fi

  if [[ "-$BUILD_TYPE-" == *-lto-* ]]; then
    SUFFIX="${SUFFIX}-lto"
  fi
fi

if [[ -n "$SUFFIX" ]]; then
  CMAKE_ARGS="${CMAKE_ARGS} -DDWARFS_ARTIFACT_SUFFIX=$SUFFIX"
fi

if [[ "-$BUILD_TYPE-" == *-shared-* ]]; then
  CMAKE_ARGS="${CMAKE_ARGS} -DBUILD_SHARED_LIBS=1 -DCMAKE_POSITION_INDEPENDENT_CODE=1"
fi

if [[ -n "$USE_MUSL_TOOLCHAIN" ]]; then
  if [[ "$COMPILER" != clang* ]]; then
    echo "Static/Sanitizer builds require Clang" >&2
    exit 1
  fi
  if [[ -n "$TOOLCHAIN_SANITIZER" ]]; then
    export COMPILER="${COMPILER}-${TOOLCHAIN_SANITIZER}"
  fi
  # Keep using the existing -O2 musl toolchain.
  _TOOLCHAIN="/opt/cross/O2"
  if [[ "$_MARCH" == "arm" ]]; then
    _TARGET="${_MARCH}-linux-musleabihf"
  else
    _TARGET="${_MARCH}-alpine-linux-musl"
  fi
  _SYSROOT="$_TOOLCHAIN/sysroots/$_TARGET"
  export CC="${_TARGET}-${CC}"
  export CXX="${_TARGET}-${CXX}"
  export STRIP_TOOL="${_TARGET}-strip"
  export ELFEDIT_TOOL="${_TARGET}-elfedit"
  export PATH="$_TOOLCHAIN/usr/bin:$PATH"

  if [[ "$BUILD_DIST" == "alpine" ]]; then
    export PATH="/usr/lib/ninja-build/bin:$PATH"
  fi

  _staticprefix="/opt/static-libs/$COMPILER/$_TARGET"
  if [[ ! -f "$_staticprefix/clang.cfg" ]]; then
    echo "No static libraries for $COMPILER/$_TARGET" >&2
    exit 1
  fi
  if [[ -n "$TOOLCHAIN_SANITIZER" ]]; then
    # The sanitizer runtime provides the allocator.
    _jemallocprefix=
    CMAKE_ARGS="${CMAKE_ARGS} -DUSE_JEMALLOC=0"
  elif [[ "$BUILD_TYPE" == *-minimal-* ]] || [[ "$BUILD_TYPE" == *-small-* ]]; then
    _jemallocprefix="/opt/static-libs/$COMPILER-jemalloc-minimal/$_TARGET"
    CMAKE_ARGS="${CMAKE_ARGS} -DJEMALLOC_HAS_STATS=OFF -DOPTIMIZE_FOR_SIZE=ON"
  else
    _jemallocprefix="/opt/static-libs/$COMPILER-jemalloc-full/$_TARGET"
    CMAKE_ARGS="${CMAKE_ARGS} -DJEMALLOC_HAS_STATS=ON"
  fi
  if [[ "$BUILD_TYPE" == *-libressl-* ]]; then
    _sslprefix="/opt/static-libs/$COMPILER-libressl/$_TARGET"
  else
    _sslprefix="/opt/static-libs/$COMPILER-openssl/$_TARGET"
  fi

  # Use exactly the same LLVM runtimes as the third-party libraries.
  export CC="$CC --no-default-config --config=$_staticprefix/clang.cfg"
  export CXX="$CXX --no-default-config --config=$_staticprefix/clang++.cfg"

  export LDFLAGS="${LDFLAGS} -L$_sslprefix/lib"
  if [[ -z "$TOOLCHAIN_SANITIZER" ]]; then
    export LDFLAGS="${LDFLAGS} -static"
  fi
  export CFLAGS="${CFLAGS} -g -isystem $_staticprefix/include"
  export CXXFLAGS="${CXXFLAGS} -g -isystem $_staticprefix/include"

  case "$_MARCH" in
    i386|s390x)
      export LDFLAGS="${LDFLAGS} -lucontext"
      ;;
  esac

  _have_universal_binary=false
  _have_fuse_extract_binary=false
  _have_binary_tarball=false

  if [[ "$BUILD_TYPE" == *-ubonly-* ]] || [[ "$BUILD_TYPE" == *-small-* ]]; then
    CMAKE_ARGS="${CMAKE_ARGS} -DONLY_UNIVERSAL_BINARIES=1 -DONLY_TOOLS_TEST=1 -DWITH_UNIVERSAL_BINARY=1"
    _have_universal_binary=true
  elif [[ "$BUILD_TYPE" == *-feonly-* ]] || [[ "$BUILD_TYPE" == *-minimal-* ]]; then
    CMAKE_ARGS="${CMAKE_ARGS} -DONLY_UNIVERSAL_BINARIES=1 -DONLY_TOOLS_TEST=1 -DWITH_FUSE_EXTRACT_BINARY=1"
    _have_fuse_extract_binary=true
  elif [[ "$BUILD_TYPE" == *-noub-* ]]; then
    CMAKE_ARGS="${CMAKE_ARGS} -DWITH_PXATTR=1"
    _have_binary_tarball=true
  else
    CMAKE_ARGS="${CMAKE_ARGS} -DWITH_UNIVERSAL_BINARY=1 -DWITH_FUSE_EXTRACT_BINARY=1 -DWITH_PXATTR=1"
    _have_universal_binary=true
    _have_fuse_extract_binary=true
    _have_binary_tarball=true
  fi

  _prefixes="$_staticprefix;$_sslprefix"
  if [[ -n "$_jemallocprefix" ]]; then
    _prefixes="$_prefixes;$_jemallocprefix"
  fi

  CMAKE_ARGS="${CMAKE_ARGS} -DCMAKE_SYSROOT=$_SYSROOT -DCMAKE_FIND_ROOT_PATH=$_prefixes -DCMAKE_PREFIX_PATH=$_prefixes -DCMAKE_FIND_ROOT_PATH_MODE_LIBRARY=ONLY -DCMAKE_FIND_ROOT_PATH_MODE_INCLUDE=ONLY -DSTATIC_BUILD_DO_NOT_USE=1"

  if [[ -n "$CROSS_ARCH" ]]; then
    CMAKE_ARGS="${CMAKE_ARGS} -DCMAKE_SYSTEM_NAME=Linux -DCMAKE_SYSTEM_PROCESSOR=$_MARCH -DCMAKE_CROSSCOMPILING_EMULATOR=/usr/bin/qemu-$_MARCH"
    # Limit emulated parallelism to 4 threads, otherwise the slowdown is substantial
    export DWARFS_OVERRIDE_HARDWARE_CONCURRENCY=4
  fi

  # Dump all environment variables for building in local docker container
  _cmake_args_quoted="$(printf ' %q' $CMAKE_ARGS -DWITH_EXAMPLE=1)"

  cat <<EOF
#################################################################################
#################################################################################
#################################################################################

export PATH='$PATH'
export CC='$CC'
export CXX='$CXX'
export STRIP_TOOL='$STRIP_TOOL'
export ELFEDIT_TOOL='$ELFEDIT_TOOL'
export CFLAGS='$CFLAGS'
export CXXFLAGS='$CXXFLAGS'
export LDFLAGS='$LDFLAGS'

cmake /workspace $_cmake_args_quoted

#################################################################################
#################################################################################
#################################################################################
EOF

  if [[ -z "$GITHUB_RUN_ID" ]]; then
    # If we're running in a local container, we'll stop after printing the environment and CMake command
    exit 0
  fi
fi

if [[ -n "$GITHUB_RUN_ID" ]]; then
  SOURCE_DIR="../dwarfs"
else
  SOURCE_DIR="/workspace"
fi

if [[ -n "$GITHUB_RUN_ID" ]]; then
  INSTALLDIR="$HOME/install"
  PREFIXPATH="$INSTALLDIR/usr/local"
  rm -rf "$INSTALLDIR"

  if [[ "-$BUILD_TYPE-" == *-shared-* ]]; then
    LDLIBPATH="$(readlink -m "$PREFIXPATH/lib/$(gcc -print-multi-os-directory)")"
    if [[ ":$LD_LIBRARY_PATH:" != *":$LDLIBPATH:"* ]]; then
      export "LD_LIBRARY_PATH=${LD_LIBRARY_PATH:+${LD_LIBRARY_PATH}:}$LDLIBPATH"
    fi
  fi
fi

case "-$BUILD_TYPE-" in
  *-full-*)
    log "begin:cmake"
    cmake "$SOURCE_DIR" $CMAKE_ARGS -DWITH_EXAMPLE=1
    log "end:cmake"
    if [[ -n "$GITHUB_RUN_ID" ]]; then
      log "begin:build"
      time $BUILD_TOOL
      log "end:build"
      $SAVE_BUILD_LOG
      log "begin:test"
      $RUN_TESTS
      log "end:test"
      $COPY_TEST_LOGS
    fi
    ;;

  *-split-*)
    if [[ -z "$GITHUB_RUN_ID" ]]; then
      echo "split builds are currently only supported in the GitHub Actions workflow"
      exit 1
    fi

    # ==== libdwarfs ====
    cmake "$SOURCE_DIR" $CMAKE_ARGS -DWITH_LIBDWARFS=ON -DWITH_TOOLS=OFF -DWITH_FUSE_DRIVER=OFF
    time $BUILD_TOOL
    $RUN_TESTS
    $COPY_TEST_LOGS
    DESTDIR="$INSTALLDIR" $BUILD_TARGET install
    # $BUILD_TARGET distclean
    rm -rf *

    # ==== example binary ====
    cmake "$SOURCE_DIR/example" $CMAKE_TOOL_ARGS -DCMAKE_PREFIX_PATH="$PREFIXPATH"
    time $BUILD_TOOL
    rm -rf *

    # ==== dwarfs tools ====
    cmake "$SOURCE_DIR" $CMAKE_ARGS -DWITH_LIBDWARFS=OFF -DWITH_TOOLS=ON -DWITH_FUSE_DRIVER=OFF -DCMAKE_PREFIX_PATH="$PREFIXPATH"
    time $BUILD_TOOL
    $RUN_TESTS
    $COPY_TEST_LOGS
    DESTDIR="$INSTALLDIR" $BUILD_TARGET install
    # $BUILD_TARGET distclean
    rm -rf *

    # ==== dwarfs fuse driver ====
    cmake "$SOURCE_DIR" $CMAKE_ARGS -DWITH_LIBDWARFS=OFF -DWITH_TOOLS=OFF -DWITH_FUSE_DRIVER=ON -DCMAKE_PREFIX_PATH="$PREFIXPATH"
    time $BUILD_TOOL
    $RUN_TESTS
    $COPY_TEST_LOGS
    DESTDIR="$INSTALLDIR" $BUILD_TARGET install
    # $BUILD_TARGET distclean

    # That's it for split builds, we are done
    exit 0
    ;;

  *)
    log "begin:cmake"
    if [[ "-$BUILD_TYPE-" == *-static-* ]]; then
      cmake "$SOURCE_DIR" $CMAKE_ARGS
    else
      cmake "$SOURCE_DIR" $CMAKE_ARGS -DWITH_EXAMPLE=1
    fi
    log "end:cmake"
    if [[ -n "$GITHUB_RUN_ID" ]]; then
      log "begin:build"
      time $BUILD_TOOL
      log "end:build"
      $SAVE_BUILD_LOG
      log "begin:test"
      $RUN_TESTS
      log "end:test"
      $COPY_TEST_LOGS
    fi
    ;;
esac

if [[ -z "$GITHUB_RUN_ID" ]]; then
  # If we're running in a local container, we'll stop after configuring the build
  exit 0
fi

if [[ "-$BUILD_TYPE-" == *-coverage-* ]]; then
  rm -f /tmp-runner/dwarfs-coverage.txt
  rm -f /tmp-runner/dwarfs-coverage.info
  _objects="$(for i in mkdwarfs dwarfs dwarfsck dwarfsextract *_test *_tests ricepp/ricepp_test; do echo $i; done | sed -e's/^/-object=/')"
  llvm-profdata$CLANG_VERSION merge -sparse profile/* -o dwarfs.profdata
  llvm-cov$CLANG_VERSION export -format=lcov -compilation-dir="${GITHUB_WORKSPACE}" -instr-profile=dwarfs.profdata \
      -skip-branches -ignore-filename-regex='(^|/)(fsst)/' $_objects >/tmp-runner/dwarfs-coverage.lcov
fi

if [[ "-$BUILD_TYPE-" == *-static-* ]]; then
  # for release and relsize builds, strip the binaries
  if [[ "-$BUILD_TYPE-" =~ -(release|relsize)- ]]; then
    $BUILD_TARGET strip
  fi

  if [[ "$_have_binary_tarball" == "true" ]]; then
    log "begin:package"
    $BUILD_TARGET package
    log "end:package"
  fi
  log "begin:upx"
  $BUILD_TARGET universal_upx
  log "end:upx"

  log "begin:copy-artifacts"
  $BUILD_TARGET copy_artifacts
  log "end:copy-artifacts"

  rm -rf /tmp-runner/artifacts
  mkdir -p /tmp-runner/artifacts
  cp artifacts.env /tmp-runner
  [[ "$_have_universal_binary" == "true" ]] && cp dwarfs-universal-* /tmp-runner/artifacts
  [[ "$_have_fuse_extract_binary" == "true" ]] && cp dwarfs-fuse-extract-* /tmp-runner/artifacts
  [[ "$_have_binary_tarball" == "true" ]] && cp dwarfs-*-Linux*.tar.zst /tmp-runner/artifacts
elif [[ "-$BUILD_TYPE-" == *-source-* ]]; then
  log "begin:package-source"
  $BUILD_TARGET package_source
  log "end:package-source"
  log "begin:copy-artifacts"
  $BUILD_TARGET copy_source_artifacts
  log "end:copy-artifacts"
fi

if [[ "-$BUILD_TYPE-" != *-[atm]san-* ]] && \
   [[ "-$BUILD_TYPE-" != *-ubsan-* ]] && \
   [[ "-$BUILD_TYPE-" != *-source-* ]] && \
   [[ "-$BUILD_TYPE-" != *-static-* ]]; then
  DESTDIR="$INSTALLDIR" $BUILD_TARGET install
  # $BUILD_TARGET distclean
  rm -rf *

  cmake ../dwarfs/example $CMAKE_TOOL_ARGS -DCMAKE_PREFIX_PATH="$INSTALLDIR/usr/local"
  $BUILD_TOOL
  $BUILD_TARGET clean
fi
