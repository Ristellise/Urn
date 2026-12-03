#!/usr/bin/env bash
# Cross-compiles upstream third_party/FEX (FEXCore static library) for Android arm64-v8a.
#
# Usage:
#   ANDROID_NDK_HOME=/path/to/android-ndk-r27 ./scripts/build-fex-android.sh
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
FEX_SRC="${ROOT_DIR}/third_party/FEX"
BUILD_DIR="${ROOT_DIR}/build-fex-arm64"
INSTALL_DIR="${ROOT_DIR}/out/fex-arm64"
ANDROID_API="${ANDROID_API:-31}"

if [[ -z "${ANDROID_NDK_HOME:-}" ]]; then
  echo "ERROR: Set ANDROID_NDK_HOME to your Android NDK root (e.g. ~/Android/Sdk/ndk/27.x.x)." >&2
  exit 1
fi

TOOLCHAIN="${ANDROID_NDK_HOME}/build/cmake/android.toolchain.cmake"
if [[ ! -f "${TOOLCHAIN}" ]]; then
  echo "ERROR: Missing NDK CMake toolchain at ${TOOLCHAIN}" >&2
  exit 1
fi

echo "==> Configuring FEXCore for Android arm64-v8a (API ${ANDROID_API})..."
cmake -S "${FEX_SRC}" -B "${BUILD_DIR}" -G Ninja \
  -DCMAKE_TOOLCHAIN_FILE="${TOOLCHAIN}" \
  -DANDROID_ABI=arm64-v8a \
  -DANDROID_PLATFORM="android-${ANDROID_API}" \
  -DANDROID_STL=c++_static \
  -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_INSTALL_PREFIX="${INSTALL_DIR}" \
  -DBUILD_TESTS=OFF \
  -DBUILD_FEX_LINUX_TESTS=OFF \
  -DENABLE_LTO=OFF \
  -DENABLE_JEMALLOC=OFF \
  -DENABLE_JEMALLOC_GLIBC_ALLOC=OFF \
  -DENABLE_TERMUX_BUILD=OFF \
  -DENABLE_OFFLINE_TELEMETRY=OFF \
  -DENABLE_VIXL_SIMULATOR=OFF \
  -DMINGW_TRIPLE=""

echo "==> Building libFEXCore.a..."
cmake --build "${BUILD_DIR}" --target FEXCore -j "$(nproc)"

mkdir -p "${INSTALL_DIR}/lib"
find "${BUILD_DIR}" -name "libFEXCore.a" -o -name "libCommon.a" -o -name "libfmt.a" | while read -r f; do
  cp -v "$f" "${INSTALL_DIR}/lib/"
done

echo "==> Done! FEXCore arm64-v8a libraries installed to ${INSTALL_DIR}/lib"
