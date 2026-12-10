#!/bin/bash

# SPDX-FileCopyrightText: Copyright (c) Marcus Holland-Moritz
# SPDX-License-Identifier: MIT

# Usage: compiler-rt-install.sh <arch> [<opt-level> [builtins|sanitizers [<sanitizer>,...]]]
#
# The `builtins` component (the default) is built as part of the toolchain,
# before musl is fully installed. The `sanitizers` component needs the full
# musl sysroot and is built afterwards.

set -ex

source "$(dirname "$0")/static-libs-versions.sh"

CARCH="$1"
LLVM_MAJOR=${LLVM_VERSION%%.*}
TOOLCHAIN="/opt/cross/O${2:-2}"
COMPONENT="${3:-builtins}"
SANITIZERS="${4//,/;}"
TARGET="$CARCH-alpine-linux-musl"
if [[ "$CARCH" == arm ]]; then
    TARGET=arm-linux-musleabihf
fi

SYSROOT="$TOOLCHAIN/sysroots/$TARGET"
export PATH="$TOOLCHAIN/usr/bin:/usr/lib/ninja-build/bin:$PATH"
RESOURCE_DIR="$TOOLCHAIN/clang/$TARGET"
CC="$TARGET-clang"
CXX="$TARGET-clang++"

case "$COMPONENT" in
    builtins)
        # Keep Clang's builtin headers, but use our own target-specific runtime files.
        mkdir -p "$RESOURCE_DIR"
        HOST_RESOURCE_DIR="$(clang-$LLVM_MAJOR -print-resource-dir)"
        test -d "$HOST_RESOURCE_DIR/include"
        ln -s "$HOST_RESOURCE_DIR/include" "$RESOURCE_DIR/include"
        ;;
    sanitizers)
        if [[ -z "$SANITIZERS" ]]; then
            echo "No sanitizers to build" >&2
            exit 1
        fi
        # The sanitizer runtimes are linked against the full musl sysroot.
        test -f "$SYSROOT/usr/lib/libc.so"
        ;;
    *)
        echo "Unknown compiler-rt component: $COMPONENT" >&2
        exit 1
        ;;
esac

cd "$HOME/pkgs"
tar xf "$LLVM_TARBALL"
cd "llvm-project-${LLVM_VERSION}.src"

# Normalize Alpine's PowerPC architecture names for compiler-rt.
sed -i '/list(GET .* 0 COMPILER_RT_DEFAULT_TARGET_ARCH)/a\
  string(REGEX REPLACE "^ppc" "powerpc" COMPILER_RT_DEFAULT_TARGET_ARCH "${COMPILER_RT_DEFAULT_TARGET_ARCH}")' \
    compiler-rt/cmake/Modules/CompilerRTUtils.cmake

# Set the sysroot in CMAKE_*_FLAGS as well as CMAKE_SYSROOT: compiler-rt
# has a few custom compile-only probes that use CMAKE_C_FLAGS directly.
FLAGS="--no-default-config --config=$RESOURCE_DIR/target.cfg --sysroot=$SYSROOT -ffunction-sections -fdata-sections"

COMMON_ARGS=(
    -GNinja
    -DCMAKE_BUILD_TYPE=Release
    -DCMAKE_SYSTEM_NAME=Linux
    -DCMAKE_SYSTEM_PROCESSOR="$CARCH"
    -DCMAKE_SYSROOT="$SYSROOT"
    -DCMAKE_C_COMPILER="$CC"
    -DCMAKE_CXX_COMPILER="$CXX"
    -DCMAKE_ASM_COMPILER="$CC"
    -DCMAKE_C_COMPILER_TARGET="$TARGET"
    -DCMAKE_CXX_COMPILER_TARGET="$TARGET"
    -DCMAKE_ASM_COMPILER_TARGET="$TARGET"
    -DCMAKE_C_FLAGS="$FLAGS"
    -DCMAKE_CXX_FLAGS="$FLAGS -nostdinc++"
    -DCMAKE_ASM_FLAGS="$FLAGS"
    -DCMAKE_AR=/usr/bin/llvm${LLVM_MAJOR}-ar
    -DCMAKE_RANLIB=/usr/bin/llvm${LLVM_MAJOR}-ranlib
    -DCMAKE_OBJDUMP="$TOOLCHAIN/usr/bin/$TARGET-objdump"
    -DCMAKE_INSTALL_PREFIX="$RESOURCE_DIR"
    -DCOMPILER_RT_INSTALL_PATH="$RESOURCE_DIR"
    -DCOMPILER_RT_DEFAULT_TARGET_ONLY=ON
    -DLLVM_ENABLE_PER_TARGET_RUNTIME_DIR=ON
    -DCOMPILER_RT_INCLUDE_TESTS=OFF
)

DRIVER=("$CC" --no-default-config --config="$RESOURCE_DIR/target.cfg")

case "$COMPONENT" in
    builtins)
        # A standalone builtins build also produces the compiler-rt CRT objects.
        # No target C++ runtime or libgcc is required for the compile-only probes.
        cmake -S compiler-rt/lib/builtins -B build-builtins "${COMMON_ARGS[@]}" \
            -DCMAKE_TRY_COMPILE_TARGET_TYPE=STATIC_LIBRARY \
            -DCOMPILER_RT_BUILD_CRT=ON \
            -DCOMPILER_RT_EXCLUDE_ATOMIC_BUILTIN=OFF \
            -DCOMPILER_RT_ARM_OPTIMIZED_FP=OFF
        ninja -C build-builtins -j$(nproc) -l$(nproc)
        ninja -C build-builtins install

        # Clang silently falls back to GCC's CRT if the LLVM objects aren't found.
        # Check the actual driver-selected builtins and adjacent CRT objects.
        BUILTINS="$("${DRIVER[@]}" -print-libgcc-file-name)"
        [[ "$BUILTINS" == "$RESOURCE_DIR/"* ]]
        test -f "$BUILTINS"
        test -f "$(dirname "$BUILTINS")/clang_rt.crtbegin.o"
        test -f "$(dirname "$BUILTINS")/clang_rt.crtend.o"
        ;;

    sanitizers)
        # Enable interceptors that compiler-rt only enables for glibc, but
        # which musl also needs. Without them, MSan reports false positives
        # for e.g. every `struct stat` filled in by fstat().
        patch -p1 < "$(dirname "$0")/compiler-rt-musl-sanitizers.patch"

        # The sanitizer runtimes do not depend on a C++ standard library.
        # The unwinder is only needed when linking the final programs.
        cmake -S compiler-rt -B build-sanitizers "${COMMON_ARGS[@]}" \
            -DCMAKE_EXE_LINKER_FLAGS=-nostdlib++ \
            -DCMAKE_SHARED_LINKER_FLAGS=-nostdlib++ \
            -DCMAKE_NM=/usr/bin/llvm${LLVM_MAJOR}-nm \
            -DCOMPILER_RT_USE_BUILTINS_LIBRARY=ON \
            -DCOMPILER_RT_BUILD_BUILTINS=OFF \
            -DCOMPILER_RT_BUILD_CRT=OFF \
            -DCOMPILER_RT_BUILD_SANITIZERS=ON \
            -DCOMPILER_RT_SANITIZERS_TO_BUILD="$SANITIZERS" \
            -DCOMPILER_RT_BUILD_CTX_PROFILE=OFF \
            -DCOMPILER_RT_BUILD_GWP_ASAN=OFF \
            -DCOMPILER_RT_BUILD_LIBFUZZER=OFF \
            -DCOMPILER_RT_BUILD_MEMPROF=OFF \
            -DCOMPILER_RT_BUILD_ORC=OFF \
            -DCOMPILER_RT_BUILD_PROFILE=OFF \
            -DCOMPILER_RT_BUILD_XRAY=OFF
        ninja -C build-sanitizers -j$(nproc) -l$(nproc)
        ninja -C build-sanitizers install

        # Make sure the driver picks up the runtimes we just built.
        RUNTIME_DIR="$("${DRIVER[@]}" -print-runtime-dir)"
        [[ "$RUNTIME_DIR" == "$RESOURCE_DIR/"* ]]
        for sanitizer in ${SANITIZERS//;/ }; do
            test -f "$RUNTIME_DIR/libclang_rt.$sanitizer.a"
        done
        ;;
esac

cd "$HOME/pkgs"
rm -rf "llvm-project-${LLVM_VERSION}.src"
