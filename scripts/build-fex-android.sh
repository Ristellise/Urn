#!/usr/bin/env bash
# Cross-compiles upstream third_party/FEX (FEXCore static library) for Android arm64-v8a
# using the NDK Clang toolchain directly with CMAKE_SYSTEM_NAME=Linux (no patches to FEX).
#
# Usage:
#   ./scripts/build-fex-android.sh
#   ANDROID_NDK_HOME=/path/to/ndk ANDROID_API=31 ./scripts/build-fex-android.sh
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
FEX_SRC="${ROOT_DIR}/third_party/FEX"
BUILD_DIR="${ROOT_DIR}/build-fex-arm64"
INSTALL_DIR="${ROOT_DIR}/out/fex-arm64"
ANDROID_API="${ANDROID_API:-31}"

if [[ -z "${ANDROID_NDK_HOME:-}" ]]; then
  LOCAL_NDK="$(ls -d "${ROOT_DIR}"/.android-ndk/android-ndk-* 2>/dev/null | head -n 1 || true)"
  if [[ -n "${LOCAL_NDK}" ]]; then
    ANDROID_NDK_HOME="${LOCAL_NDK}"
  else
    echo "ERROR: Set ANDROID_NDK_HOME or install NDK into .android-ndk/android-ndk-*" >&2
    exit 1
  fi
fi

LLVM_BIN="${ANDROID_NDK_HOME}/toolchains/llvm/prebuilt/linux-x86_64/bin"
CC_BIN="${LLVM_BIN}/aarch64-linux-android${ANDROID_API}-clang"
CXX_BIN="${LLVM_BIN}/aarch64-linux-android${ANDROID_API}-clang++"
AR_BIN="${LLVM_BIN}/llvm-ar"
RANLIB_BIN="${LLVM_BIN}/llvm-ranlib"

if [[ ! -x "${CXX_BIN}" ]]; then
  echo "ERROR: Missing NDK compiler ${CXX_BIN}" >&2
  exit 1
fi

rm -rf "${BUILD_DIR}"

echo "==> Configuring FEXCore for Android arm64-v8a (API ${ANDROID_API}) via ${CXX_BIN}..."
cmake -S "${FEX_SRC}" -B "${BUILD_DIR}" -G Ninja \
  -DCMAKE_SYSTEM_NAME=Linux \
  -DCMAKE_SYSTEM_PROCESSOR=aarch64 \
  -DCMAKE_C_COMPILER="${CC_BIN}" \
  -DCMAKE_CXX_COMPILER="${CXX_BIN}" \
  -DCMAKE_AR="${AR_BIN}" \
  -DCMAKE_RANLIB="${RANLIB_BIN}" \
  -DCMAKE_FIND_ROOT_PATH="${ANDROID_NDK_HOME}/toolchains/llvm/prebuilt/linux-x86_64/sysroot" \
  -DCMAKE_FIND_ROOT_PATH_MODE_LIBRARY=ONLY \
  -DCMAKE_FIND_ROOT_PATH_MODE_INCLUDE=ONLY \
  -DCMAKE_FIND_ROOT_PATH_MODE_PACKAGE=ONLY \
  -DCMAKE_CXX_FLAGS="-fPIC -include ${ROOT_DIR}/scripts/android_fex_compat.h" \
  -DCMAKE_C_FLAGS="-fPIC" \
  -DCMAKE_CXX_SCAN_FOR_MODULES=OFF \
  -DCMAKE_CXX_MODULE_STD=0 \
  -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_INSTALL_PREFIX="${INSTALL_DIR}" \
  -DBUILD_TESTING=OFF \
  -DBUILD_TESTS=OFF \
  -DBUILD_FEX_LINUX_TESTS=OFF \
  -DBUILD_FEXCONFIG=OFF \
  -DBUILD_THUNKS=OFF \
  -DTUNE_CPU=none \
  -DTUNE_ARCH=armv8-a \
  -DENABLE_LTO=OFF \
  -DENABLE_JEMALLOC=OFF \
  -DENABLE_JEMALLOC_GLIBC_ALLOC=OFF \
  -DENABLE_TERMUX_BUILD=ON \
  -DENABLE_OFFLINE_TELEMETRY=OFF \
  -DENABLE_VIXL_SIMULATOR=OFF \
  -DENABLE_GDB_SYMBOLS=OFF \
  -DENABLE_CCACHE=OFF \
  -DMINGW_TRIPLE=""

echo "==> Building libFEXCore.a + FEXCore_Base + static deps..."
cmake --build "${BUILD_DIR}" --target FEXCore FEXCore_Base -j "$(nproc)"

mkdir -p "${INSTALL_DIR}/lib" "${INSTALL_DIR}/include"
find "${BUILD_DIR}" -name "*.a" | while read -r f; do
  cp -v "$f" "${INSTALL_DIR}/lib/"
done
if [[ -d "${BUILD_DIR}/include/FEXCore" ]]; then
  cp -r "${BUILD_DIR}/include/FEXCore" "${INSTALL_DIR}/include/"
fi

echo "==> Done! FEXCore arm64-v8a libraries installed to ${INSTALL_DIR}"
