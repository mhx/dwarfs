#!/bin/sh

# SPDX-FileCopyrightText: Copyright (c) Marcus Holland-Moritz
# SPDX-License-Identifier: MIT

set -eux

export HOME=/root
export PATH=/usr/local/bin:/usr/local/sbin:/bin:/usr/bin:/sbin:/usr/sbin
export CCACHE_DIR=/ccache
export RUNNER_TEMP=/runner_temp
export RUNNER_WORKSPACE=/work
export GITHUB_RUN_NUMBER="${GITHUB_RUN_NUMBER:-0}"
export BUILD_MODE="${BUILD_MODE:-Release}"
export CMAKE_ARGS="${CMAKE_ARGS:-}"

if [ "${GITHUB_ACTIONS:-}" = true ]; then
  CMAKE_ARGS="${CMAKE_ARGS} -DDWARFS_GTEST_USE_SHARDS=ON"
  CMAKE_ARGS="${CMAKE_ARGS} -DDWARFS_CTEST_COST_DIR=/work/.dwarfs-ctest-cost/freebsd/${BUILD_MODE}"
  CMAKE_ARGS="${CMAKE_ARGS} -DDWARFS_ARTIFACTS_DIR=/mnt/opensource/artifacts/dwarfs"
  CMAKE_ARGS="${CMAKE_ARGS} -DDWARFS_TEST_LOG_ID=freebsd-$(uname -m)-${BUILD_MODE}"
fi

# Source tarball path (NFS is nullfs-mounted from host)
SRC_TARBALL="/mnt/opensource/artifacts/dwarfs/cache/dwarfs-source-${GITHUB_RUN_NUMBER}.tar.zst"
test -r "${SRC_TARBALL}"

cd "$HOME"
rm -rf dwarfs dwarfs-*
tar xf "${SRC_TARBALL}"
ln -sfn dwarfs-* dwarfs

rm -rf "${RUNNER_TEMP}/build"
cmake --fresh \
  -B"${RUNNER_TEMP}/build" \
  -S"${HOME}/dwarfs" \
  -DCMAKE_BUILD_TYPE="${BUILD_MODE}" \
  -DWITH_TESTS=ON \
  -DWITH_PXATTR=ON \
  ${CMAKE_ARGS}

cmake --build "${RUNNER_TEMP}/build" -j"$(sysctl -n hw.ncpu)"
if [ "${GITHUB_ACTIONS:-}" = true ]; then
  CTEST_PARALLEL_LEVEL="$(sysctl -n hw.ncpu)" \
    cmake --build "${RUNNER_TEMP}/build" --target test_ci
  cmake --build "${RUNNER_TEMP}/build" --target copy_test_logs
else
  ctest --test-dir "${RUNNER_TEMP}/build" --output-on-failure -j"$(sysctl -n hw.ncpu)"
fi
cmake --build "${RUNNER_TEMP}/build" --target realclean
