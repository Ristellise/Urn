#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
export ANDROID_SDK_ROOT="$ROOT/.android-ndk/sdk"
export ANDROID_HOME="$ANDROID_SDK_ROOT"
export ANDROID_AVD_HOME="$ROOT/.android-ndk/avd"
export PATH="$ANDROID_SDK_ROOT/emulator:$ANDROID_SDK_ROOT/platform-tools:$ANDROID_SDK_ROOT/cmdline-tools/latest/bin:$PATH"

AVD_NAME="${URN_AVD_NAME:-urn_x86_64}"
PORT="${URN_AVD_PORT:-5554}"
SERIAL="emulator-${PORT}"
PIDFILE="/tmp/urn_avd_${AVD_NAME}.pid"
LOGFILE="/tmp/urn_avd_${AVD_NAME}.log"

create_avd() {
  mkdir -p "$ANDROID_AVD_HOME"
  if [[ ! -d "$ANDROID_AVD_HOME/${AVD_NAME}.avd" ]]; then
    echo "no" | avdmanager create avd -n "$AVD_NAME" \
      -k "system-images;android-34;google_apis;x86_64" --force
    CFG="$ANDROID_AVD_HOME/${AVD_NAME}.avd/config.ini"
    cat >> "$CFG" <<'EOF'
hw.ramSize=4096
hw.cpu.ncore=4
hw.lcd.width=1280
hw.lcd.height=720
hw.lcd.density=240
hw.gpu.enabled=yes
hw.gpu.mode=host
hw.keyboard=yes
disk.dataPartition.size=4G
EOF
    echo "Created AVD '$AVD_NAME' in $ANDROID_AVD_HOME"
  fi
}

wait_boot() {
  adb -s "$SERIAL" wait-for-device
  for _ in $(seq 1 180); do
    boot=$(adb -s "$SERIAL" shell getprop sys.boot_completed 2>/dev/null | tr -d '\r' || true)
    if [[ "$boot" == "1" ]]; then
      echo "AVD $SERIAL booted!"
      return 0
    fi
    sleep 2
  done
  echo "Timed out waiting for $SERIAL boot!" >&2
  return 1
}

case "${1:-help}" in
  start)
    create_avd
    if adb devices | grep -q "^${SERIAL}[[:space:]]"; then
      echo "AVD $SERIAL already running."
      exit 0
    fi
    nohup emulator -avd "$AVD_NAME" -port "$PORT" \
      -no-window -no-audio -no-boot-anim \
      -gpu swiftshader_indirect \
      -feature Vulkan > "$LOGFILE" 2>&1 &
    echo $! > "$PIDFILE"
    wait_boot
    ;;
  stop)
    adb -s "$SERIAL" emu kill >/dev/null 2>&1 || true
    if [[ -f "$PIDFILE" ]]; then
      kill "$(cat "$PIDFILE")" >/dev/null 2>&1 || true
      rm -f "$PIDFILE"
    fi
    ;;
  install)
    adb -s "$SERIAL" install -r "$ROOT/android/app/build/outputs/apk/debug/app-debug.apk"
    ;;
  selftest)
    adb -s "$SERIAL" shell mkdir -p /data/local/tmp/urn/lib
    adb -s "$SERIAL" push "$ROOT/build-android/urn-run" /data/local/tmp/urn/urn-run >/dev/null
    adb -s "$SERIAL" push "$ROOT/out/android-arm64/lib/"*.so* /data/local/tmp/urn/lib/ >/dev/null 2>&1 || true
    adb -s "$SERIAL" shell chmod +x /data/local/tmp/urn/urn-run
    adb -s "$SERIAL" shell "LD_LIBRARY_PATH=/data/local/tmp/urn/lib DXVK_LOG_LEVEL=none /data/local/tmp/urn/urn-run --self-test"
    ;;
  shot)
    OUT="${2:-/tmp/urn_avd_shot.png}"
    adb -s "$SERIAL" exec-out screencap -p > "$OUT"
    ls -lh "$OUT"
    ;;
  launch)
    adb -s "$SERIAL" shell am start -n moe.shinon71.urn/.UrnLibraryActivity
    ;;
  logcat)
    adb -s "$SERIAL" logcat -d -s UrnNative:V SDL:V AndroidRuntime:E | tail -n 80
    ;;
  *)
    echo "Usage: $0 {start|stop|install|selftest|launch|shot [out.png]|logcat}"
    ;;
esac
