#!/usr/bin/env bash
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
DXVK_SRC="${ROOT_DIR}/third_party/dxvk"
BUILD_DIR="${ROOT_DIR}/build-dxvk"
OUT_DIR="${ROOT_DIR}/out/dxvk-native"

CC="${CC:-clang}"
CXX="${CXX:-clang++}"

if [ ! -d "${BUILD_DIR}" ]; then
  CC="${CC}" CXX="${CXX}" meson setup "${BUILD_DIR}" "${DXVK_SRC}" \
    --buildtype=release \
    --prefix="${OUT_DIR}" \
    --libdir="lib" \
    --bindir="bin" \
    -Denable_dxgi=true \
    -Denable_d3d11=true \
    -Denable_d3d9=true \
    -Denable_d3d10=false \
    -Denable_d3d8=false \
    -Dnative_sdl3=enabled \
    -Dnative_sdl2=disabled \
    -Dnative_glfw=disabled \
    --force-fallback-for=libdisplay-info
fi

meson compile -C "${BUILD_DIR}"
meson install -C "${BUILD_DIR}"
echo "DXVK-Native installed to ${OUT_DIR}/lib"
