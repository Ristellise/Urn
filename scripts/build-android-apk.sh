#!/usr/bin/env bash
# Builds liburn_android.so (arm64-v8a), stages native libraries + SDL3 Java bridge,
# packages android/app/build/outputs/apk/debug/app-debug.apk, and optionally installs via ADB.
#
# Usage: ./scripts/build-android-apk.sh [--install]
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
SDK_DIR="${ANDROID_HOME:-${ROOT_DIR}/.android-ndk/sdk}"
GRADLE="${ROOT_DIR}/.android-ndk/gradle-8.11.1/bin/gradle"
ADB="${ROOT_DIR}/.android-ndk/platform-tools/adb"
JNI_DIR="${ROOT_DIR}/android/app/src/main/jniLibs/arm64-v8a"
SDL_JAVA_SRC="${ROOT_DIR}/third_party/SDL/android-project/app/src/main/java/org/libsdl/app"
SDL_JAVA_DST="${ROOT_DIR}/android/app/src/main/java/org/libsdl/app"

echo "==> Building Android arm64-v8a native core (liburn_android.so)..."
meson compile -C "${ROOT_DIR}/build-android" -j "$(nproc)"

echo "==> Staging arm64-v8a shared libraries & SDL3 Java bridge..."
mkdir -p "${JNI_DIR}" "${SDL_JAVA_DST}"
cp -f "${ROOT_DIR}/build-android/liburn_android.so"          "${JNI_DIR}/"
cp -f "${ROOT_DIR}/out/android-arm64/lib/libSDL3.so"         "${JNI_DIR}/"
cp -f "${ROOT_DIR}/out/android-arm64/lib/libdxvk_dxgi.so"    "${JNI_DIR}/"
cp -f "${ROOT_DIR}/out/android-arm64/lib/libdxvk_d3d11.so"   "${JNI_DIR}/"
cp -f "${ROOT_DIR}/out/android-arm64/lib/libdxvk_d3d9.so"    "${JNI_DIR}/"
cp -f "${SDL_JAVA_SRC}"/*.java                               "${SDL_JAVA_DST}/"

# Strip debug info from staged .so files to keep APK lean and fast to push!
STRIP="$(ls "${ROOT_DIR}"/.android-ndk/android-ndk-*/toolchains/llvm/prebuilt/linux-x86_64/bin/llvm-strip | head -n 1)"
if [[ -x "${STRIP}" ]]; then
  "${STRIP}" --strip-unneeded "${JNI_DIR}"/*.so
fi
ls -lh "${JNI_DIR}"

echo "==> Building Urn Android APK (assembleDebug)..."
echo "sdk.dir=${SDK_DIR}" > "${ROOT_DIR}/android/local.properties"
ANDROID_HOME="${SDK_DIR}" ANDROID_SDK_ROOT="${SDK_DIR}" \
  "${GRADLE}" -p "${ROOT_DIR}/android" assembleDebug --no-daemon

APK="${ROOT_DIR}/android/app/build/outputs/apk/debug/app-debug.apk"
ls -lh "${APK}"

if [[ "${1:-}" == "--install" ]]; then
  echo "==> Installing APK onto connected Android device..."
  "${ADB}" install -r "${APK}"
  echo "==> Launching Urn..."
  "${ADB}" shell monkey -p moe.shinon71.urn -c android.intent.category.LAUNCHER 1
fi
