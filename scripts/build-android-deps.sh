#!/usr/bin/env bash
# Cross-compiles all native Android arm64-v8a dependencies into out/android-arm64/:
#   SDL3, OpenSSL (libcrypto), libpng, FreeType2, Pixman, Cairo, FFmpeg, DXVK-Native
#
# Usage: ./scripts/build-android-deps.sh [all|cross|sdl3|openssl|freetype|cairo|ffmpeg|dxvk]
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
ANDROID_ABI="${ANDROID_ABI:-arm64-v8a}"
if [[ "${ANDROID_ABI}" == "x86_64" ]]; then
  PREFIX="${ROOT_DIR}/out/android-x86_64"
  WORK="${ROOT_DIR}/build-android-deps-x86_64"
  TRIPLE="x86_64-linux-android"
  MESON_CPU_FAMILY="x86_64"
  MESON_CPU="x86_64"
  OPENSSL_TARGET="android-x86_64"
  FFMPEG_ARCH_ARGS=(--arch=x86_64 --disable-x86asm)
  CROSS_FILE="${PREFIX}/android-x86_64.cross"
else
  PREFIX="${ROOT_DIR}/out/android-arm64"
  WORK="${ROOT_DIR}/build-android-deps"
  TRIPLE="aarch64-linux-android"
  MESON_CPU_FAMILY="aarch64"
  MESON_CPU="aarch64"
  OPENSSL_TARGET="android-arm64"
  FFMPEG_ARCH_ARGS=(--arch=aarch64 --cpu=armv8-a)
  CROSS_FILE="${PREFIX}/android-arm64.cross"
fi
SRC_CACHE="${ROOT_DIR}/.android-ndk/src-cache"
ANDROID_API="${ANDROID_API:-31}"
JOBS="$(nproc)"
TARGET="${1:-all}"

if [[ -z "${ANDROID_NDK_HOME:-}" ]]; then
  ANDROID_NDK_HOME="$(ls -d "${ROOT_DIR}"/.android-ndk/android-ndk-* 2>/dev/null | head -n 1 || true)"
fi
if [[ -z "${ANDROID_NDK_HOME}" || ! -d "${ANDROID_NDK_HOME}" ]]; then
  echo "ERROR: Android NDK not found in .android-ndk/ or ANDROID_NDK_HOME" >&2
  exit 1
fi

LLVM_BIN="${ANDROID_NDK_HOME}/toolchains/llvm/prebuilt/linux-x86_64/bin"
SYSROOT="${ANDROID_NDK_HOME}/toolchains/llvm/prebuilt/linux-x86_64/sysroot"
CC="${LLVM_BIN}/${TRIPLE}${ANDROID_API}-clang"
CXX="${LLVM_BIN}/${TRIPLE}${ANDROID_API}-clang++"
AR="${LLVM_BIN}/llvm-ar"
RANLIB="${LLVM_BIN}/llvm-ranlib"
STRIP="${LLVM_BIN}/llvm-strip"

mkdir -p "${PREFIX}/lib/pkgconfig" "${PREFIX}/include" "${SRC_CACHE}" "${WORK}"

export PKG_CONFIG_LIBDIR="${PREFIX}/lib/pkgconfig"
export PKG_CONFIG_PATH="${PREFIX}/lib/pkgconfig"

write_cross_file() {
  cat > "${CROSS_FILE}" <<EOF
[binaries]
c = '${CC}'
cpp = '${CXX}'
ar = '${AR}'
strip = '${STRIP}'
pkg-config = 'pkg-config'

[built-in options]
c_args = ['-fPIC', '-I${PREFIX}/include', '-I${PREFIX}/include/freetype2', '-I${PREFIX}/include/pixman-1']
cpp_args = ['-fPIC', '-I${PREFIX}/include', '-I${PREFIX}/include/freetype2', '-I${PREFIX}/include/pixman-1']
c_link_args = ['-L${PREFIX}/lib']
cpp_link_args = ['-L${PREFIX}/lib', '-static-libstdc++']

[properties]
pkg_config_libdir = '${PREFIX}/lib/pkgconfig'
needs_exe_wrapper = true

[host_machine]
system = 'android'
cpu_family = '${MESON_CPU_FAMILY}'
cpu = '${MESON_CPU}'
endian = 'little'
EOF
  echo "==> Wrote Meson cross-file: ${CROSS_FILE}"
}

fetch_tarball() {
  local url="$1" file="$2"
  if [[ ! -f "${SRC_CACHE}/${file}" ]]; then
    echo "==> Downloading ${file}..."
    curl -fL --progress-bar "${url}" -o "${SRC_CACHE}/${file}.part"
    mv "${SRC_CACHE}/${file}.part" "${SRC_CACHE}/${file}"
  fi
}

build_sdl3() {
  if [[ -f "${PREFIX}/lib/libSDL3.so" && -f "${PREFIX}/lib/pkgconfig/sdl3.pc" ]]; then
    echo "==> [skip] SDL3 already built"
    return
  fi
  echo "==> Building SDL3 (Android ${ANDROID_ABI})..."
  local bdir="${WORK}/sdl3"
  rm -rf "${bdir}"
  cmake -S "${ROOT_DIR}/third_party/SDL" -B "${bdir}" -G Ninja \
    -DCMAKE_TOOLCHAIN_FILE="${ANDROID_NDK_HOME}/build/cmake/android.toolchain.cmake" \
    -DANDROID_ABI="${ANDROID_ABI}" \
    -DANDROID_PLATFORM="android-${ANDROID_API}" \
    -DANDROID_STL=c++_static \
    -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_INSTALL_PREFIX="${PREFIX}" \
    -DSDL_SHARED=ON \
    -DSDL_STATIC=OFF \
    -DSDL_TEST_LIBRARY=OFF \
    -DSDL_TESTS=OFF \
    -DSDL_EXAMPLES=OFF
  cmake --build "${bdir}" -j "${JOBS}"
  cmake --install "${bdir}"
}

build_openssl() {
  if [[ -f "${PREFIX}/lib/libcrypto.a" && -f "${PREFIX}/lib/pkgconfig/libcrypto.pc" ]]; then
    echo "==> [skip] OpenSSL already built"
    return
  fi
  echo "==> Building OpenSSL 3.5.0 (libcrypto.a for Android arm64-v8a)..."
  local ver="3.5.0"
  fetch_tarball "https://github.com/openssl/openssl/releases/download/openssl-${ver}/openssl-${ver}.tar.gz" "openssl-${ver}.tar.gz"
  local sdir="${WORK}/openssl-${ver}"
  rm -rf "${sdir}"
  tar -xzf "${SRC_CACHE}/openssl-${ver}.tar.gz" -C "${WORK}"
  (
    cd "${sdir}"
    export ANDROID_NDK_ROOT="${ANDROID_NDK_HOME}"
    export PATH="${LLVM_BIN}:${PATH}"
    ./Configure "${OPENSSL_TARGET}" -D__ANDROID_API__=${ANDROID_API} \
      no-shared no-tests no-apps no-docs no-ui-console \
      --prefix="${PREFIX}" --libdir=lib
    make -j "${JOBS}" build_libs
    make install_dev
  )
}

build_freetype() {
  if [[ -f "${PREFIX}/lib/libfreetype.a" && -f "${PREFIX}/lib/pkgconfig/freetype2.pc" ]]; then
    echo "==> [skip] FreeType2 already built"
    return
  fi
  echo "==> Building libpng + FreeType2 (Android arm64-v8a)..."
  local png_ver="1.6.47"
  fetch_tarball "https://downloads.sourceforge.net/project/libpng/libpng16/${png_ver}/libpng-${png_ver}.tar.xz" "libpng-${png_ver}.tar.xz"
  rm -rf "${WORK}/libpng-${png_ver}"
  tar -xJf "${SRC_CACHE}/libpng-${png_ver}.tar.xz" -C "${WORK}"
  cmake -S "${WORK}/libpng-${png_ver}" -B "${WORK}/libpng-build" -G Ninja \
    -DCMAKE_TOOLCHAIN_FILE="${ANDROID_NDK_HOME}/build/cmake/android.toolchain.cmake" \
    -DANDROID_ABI="${ANDROID_ABI}" -DANDROID_PLATFORM="android-${ANDROID_API}" \
    -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX="${PREFIX}" \
    -DPNG_SHARED=OFF -DPNG_STATIC=ON -DPNG_TESTS=OFF -DPNG_TOOLS=OFF
  cmake --build "${WORK}/libpng-build" -j "${JOBS}"
  cmake --install "${WORK}/libpng-build"

  local ft_ver="2.13.3"
  fetch_tarball "https://download.savannah.gnu.org/releases/freetype/freetype-${ft_ver}.tar.xz" "freetype-${ft_ver}.tar.xz"
  rm -rf "${WORK}/freetype-${ft_ver}" "${WORK}/ft-build"
  tar -xJf "${SRC_CACHE}/freetype-${ft_ver}.tar.xz" -C "${WORK}"
  meson setup "${WORK}/ft-build" "${WORK}/freetype-${ft_ver}" \
    --cross-file "${CROSS_FILE}" --prefix="${PREFIX}" --libdir=lib \
    --default-library=static --buildtype=release \
    -Dbrotli=disabled -Dbzip2=disabled -Dharfbuzz=disabled -Dpng=enabled -Dzlib=system -Dtests=disabled
  meson compile -C "${WORK}/ft-build" -j "${JOBS}"
  meson install -C "${WORK}/ft-build"
}

build_cairo() {
  if [[ -f "${PREFIX}/lib/libcairo.a" && -f "${PREFIX}/lib/pkgconfig/cairo.pc" ]]; then
    echo "==> [skip] Cairo already built"
    return
  fi
  echo "==> Building Pixman + Cairo (Android arm64-v8a)..."
  local pix_ver="0.44.2"
  fetch_tarball "https://cairographics.org/releases/pixman-${pix_ver}.tar.gz" "pixman-${pix_ver}.tar.gz"
  rm -rf "${WORK}/pixman-${pix_ver}" "${WORK}/pixman-build"
  tar -xzf "${SRC_CACHE}/pixman-${pix_ver}.tar.gz" -C "${WORK}"
  meson setup "${WORK}/pixman-build" "${WORK}/pixman-${pix_ver}" \
    --cross-file "${CROSS_FILE}" --prefix="${PREFIX}" --libdir=lib \
    --default-library=static --buildtype=release \
    -Dtests=disabled -Ddemos=disabled -Dgtk=disabled -Dlibpng=disabled -Dopenmp=disabled
  meson compile -C "${WORK}/pixman-build" -j "${JOBS}"
  meson install -C "${WORK}/pixman-build"

  local cairo_ver="1.18.4"
  fetch_tarball "https://cairographics.org/releases/cairo-${cairo_ver}.tar.xz" "cairo-${cairo_ver}.tar.xz"
  rm -rf "${WORK}/cairo-${cairo_ver}" "${WORK}/cairo-build"
  tar -xJf "${SRC_CACHE}/cairo-${cairo_ver}.tar.xz" -C "${WORK}"
  meson setup "${WORK}/cairo-build" "${WORK}/cairo-${cairo_ver}" \
    --cross-file "${CROSS_FILE}" --prefix="${PREFIX}" --libdir=lib \
    --default-library=static --buildtype=release \
    -Dfreetype=enabled -Dfontconfig=disabled -Dpng=enabled -Dzlib=enabled \
    -Dglib=disabled -Dxcb=disabled -Dxlib=disabled -Dquartz=disabled -Dtee=disabled \
    -Dtests=disabled -Dspectre=disabled -Dsymbol-lookup=disabled -Ddwrite=disabled
  meson compile -C "${WORK}/cairo-build" -j "${JOBS}"
  meson install -C "${WORK}/cairo-build"
}

build_ffmpeg() {
  if [[ -f "${PREFIX}/lib/libavcodec.a" && -f "${PREFIX}/lib/pkgconfig/libavformat.pc" ]]; then
    echo "==> [skip] FFmpeg already built"
    return
  fi
  echo "==> Building FFmpeg 7.1.1 (static libs for Android arm64-v8a)..."
  local ff_ver="7.1.1"
  fetch_tarball "https://ffmpeg.org/releases/ffmpeg-${ff_ver}.tar.xz" "ffmpeg-${ff_ver}.tar.xz"
  local sdir="${WORK}/ffmpeg-${ff_ver}"
  rm -rf "${sdir}"
  tar -xJf "${SRC_CACHE}/ffmpeg-${ff_ver}.tar.xz" -C "${WORK}"
  (
    cd "${sdir}"
    ./configure \
      --prefix="${PREFIX}" \
      --libdir="${PREFIX}/lib" \
      "${FFMPEG_ARCH_ARGS[@]}" --target-os=android \
      --enable-cross-compile \
      --cc="${CC}" --cxx="${CXX}" --ar="${AR}" --ranlib="${RANLIB}" --strip="${STRIP}" \
      --nm="${LLVM_BIN}/llvm-nm" \
      --extra-cflags="-fPIC" \
      --enable-static --disable-shared --enable-pic \
      --disable-programs --disable-doc --disable-debug \
      --disable-avdevice --disable-postproc --disable-avfilter --disable-vulkan \
      --disable-network --disable-iconv --disable-bzlib --disable-lzma \
      --enable-zlib
    make -j "${JOBS}"
    make install
  )
}

build_dxvk() {
  if [[ -f "${PREFIX}/lib/libdxvk_d3d11.so" && -f "${PREFIX}/lib/libdxvk_dxgi.so" && -f "${PREFIX}/lib/libdxvk_d3d9.so" ]]; then
    echo "==> [skip] DXVK-Native Android already built"
    return
  fi
  echo "==> Building DXVK-Native (SDL3 WSI for Android arm64-v8a)..."
  # Android ships unversioned libSDL3.so rather than libSDL3.so.0
  python3 - "${ROOT_DIR}/third_party/dxvk/src/wsi/sdl3/wsi_platform_sdl3.cpp" <<'PY'
import sys
p = sys.argv[1]
s = open(p, 'r', encoding='utf-8').read()
if '__ANDROID__' not in s and '"libSDL3.so.0"' in s:
    s = s.replace('#else\n        "libSDL3.so.0"', '#elif defined(__ANDROID__)\n        "libSDL3.so"\n#else\n        "libSDL3.so.0"')
    open(p, 'w', encoding='utf-8').write(s)
PY
  local bdir="${WORK}/dxvk-android"
  rm -rf "${bdir}"
  meson setup "${bdir}" "${ROOT_DIR}/third_party/dxvk" \
    --cross-file "${CROSS_FILE}" \
    --prefix="${PREFIX}" --libdir=lib --bindir=bin --buildtype=release \
    -Denable_d3d8=false -Denable_d3d9=true -Denable_d3d10=false -Denable_d3d11=true -Denable_dxgi=true \
    -Dnative_sdl3=enabled -Dnative_sdl2=disabled -Dnative_glfw=disabled \
    --force-fallback-for=libdisplay-info
  meson compile -C "${bdir}" -j "${JOBS}"
  meson install -C "${bdir}"
}

write_cross_file
case "${TARGET}" in
  cross)    ;;
  sdl3)     build_sdl3 ;;
  openssl)  build_openssl ;;
  freetype) build_freetype ;;
  cairo)    build_cairo ;;
  ffmpeg)   build_ffmpeg ;;
  dxvk)     build_dxvk ;;
  all)
    build_sdl3
    build_openssl
    build_freetype
    build_cairo
    build_ffmpeg
    build_dxvk
    ;;
  *) echo "Unknown target: ${TARGET}" >&2; exit 1 ;;
esac
echo "==> Done (${TARGET})!"
