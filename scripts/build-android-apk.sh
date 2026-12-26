#!/usr/bin/env bash
# Builds liburn_android.so (arm64-v8a), stages native libraries + SDL3 Java bridge,
# packages android/app/build/outputs/apk/debug/app-debug.apk, and optionally installs via ADB.
#
# Usage: ./scripts/build-android-apk.sh [--install]
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
SDK_DIR="${ANDROID_HOME:-${ANDROID_SDK_ROOT:-${ROOT_DIR}/.android-ndk/sdk}}"
if [[ -z "${GRADLE:-}" ]]; then
  if [[ -x "${ROOT_DIR}/.android-ndk/gradle-8.11.1/bin/gradle" ]]; then
    GRADLE="${ROOT_DIR}/.android-ndk/gradle-8.11.1/bin/gradle"
  else
    GRADLE="$(command -v gradle || true)"
  fi
fi
ADB="${ROOT_DIR}/.android-ndk/sdk/platform-tools/adb"
ANDROID_ABI="${ANDROID_ABI:-arm64-v8a}"
if [[ "${ANDROID_ABI}" == "x86_64" ]]; then
  BUILD_DIR="${ROOT_DIR}/build-android-x86_64"
  DEPS_DIR="${ROOT_DIR}/out/android-x86_64/lib"
else
  BUILD_DIR="${ROOT_DIR}/build-android"
  DEPS_DIR="${ROOT_DIR}/out/android-arm64/lib"
fi
JNI_DIR="${ROOT_DIR}/android/app/src/main/jniLibs/${ANDROID_ABI}"
SDL_JAVA_SRC="${ROOT_DIR}/third_party/SDL/android-project/app/src/main/java/org/libsdl/app"
SDL_JAVA_DST="${ROOT_DIR}/android/app/src/main/java/org/libsdl/app"

echo "==> Building Android ${ANDROID_ABI} native core (liburn_android.so)..."
meson compile -C "${BUILD_DIR}" -j "$(nproc)"

echo "==> Staging ${ANDROID_ABI} shared libraries & SDL3 Java bridge..."
rm -rf "${ROOT_DIR}/android/app/src/main/jniLibs"
mkdir -p "${JNI_DIR}" "${SDL_JAVA_DST}"
cp -f "${BUILD_DIR}/liburn_android.so"          "${JNI_DIR}/"
cp -f "${DEPS_DIR}/libSDL3.so"                  "${JNI_DIR}/"
cp -f "${DEPS_DIR}/libdxvk_dxgi.so"             "${JNI_DIR}/"
cp -f "${DEPS_DIR}/libdxvk_d3d11.so"            "${JNI_DIR}/"
cp -f "${DEPS_DIR}/libdxvk_d3d9.so"             "${JNI_DIR}/"
if [[ -f "${DEPS_DIR}/libdxvk_d3d8.so" ]]; then
  cp -f "${DEPS_DIR}/libdxvk_d3d8.so"           "${JNI_DIR}/"
fi
cp -f "${SDL_JAVA_SRC}"/*.java                  "${SDL_JAVA_DST}/"

# Strip debug info from staged .so files to keep APK lean and fast to push!
STRIP=""
if [[ -n "${ANDROID_NDK_HOME:-}" && -x "${ANDROID_NDK_HOME}/toolchains/llvm/prebuilt/linux-x86_64/bin/llvm-strip" ]]; then
  STRIP="${ANDROID_NDK_HOME}/toolchains/llvm/prebuilt/linux-x86_64/bin/llvm-strip"
else
  STRIP="$(ls "${ROOT_DIR}"/.android-ndk/android-ndk-*/toolchains/llvm/prebuilt/linux-x86_64/bin/llvm-strip 2>/dev/null | head -n 1 || true)"
fi
if [[ -n "${STRIP}" && -x "${STRIP}" ]]; then
  "${STRIP}" --strip-unneeded "${JNI_DIR}"/*.so
fi
ls -lh "${JNI_DIR}"

BUILD_VARIANT="Release"
APK_REL="release/app-release.apk"
DO_INSTALL=0
for arg in "$@"; do
  case "${arg}" in
    --debug)   BUILD_VARIANT="Debug"; APK_REL="debug/app-debug.apk" ;;
    --release) BUILD_VARIANT="Release"; APK_REL="release/app-release.apk" ;;
    --install) DO_INSTALL=1 ;;
  esac
done

echo "==> Building Urn Android APK (assemble${BUILD_VARIANT}, abi=${ANDROID_ABI})..."
echo "sdk.dir=${SDK_DIR}" > "${ROOT_DIR}/android/local.properties"
GRADLE_ARGS=("-PurnAbis=${ANDROID_ABI}" "--no-daemon")
if [[ -n "${URN_VERSION_NAME:-}" ]]; then
  GRADLE_ARGS+=("-PurnVersionName=${URN_VERSION_NAME}")
fi
if [[ -n "${URN_VERSION_CODE:-}" ]]; then
  GRADLE_ARGS+=("-PurnVersionCode=${URN_VERSION_CODE}")
fi
ANDROID_HOME="${SDK_DIR}" ANDROID_SDK_ROOT="${SDK_DIR}" \
  "${GRADLE}" -p "${ROOT_DIR}/android" "assemble${BUILD_VARIANT}" "${GRADLE_ARGS[@]}"

APK="${ROOT_DIR}/android/app/build/outputs/apk/${APK_REL}"
ls -lh "${APK}"

if [[ "${DO_INSTALL}" == "1" ]]; then
  echo "==> Installing APK onto connected Android device..."
  "${ADB}" install -r "${APK}"
  echo "==> Launching Urn..."
  "${ADB}" shell monkey -p moe.shinon71.urn -c android.intent.category.LAUNCHER 1
fi
