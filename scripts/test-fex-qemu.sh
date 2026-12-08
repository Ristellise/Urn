#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
VMDIR="$ROOT/.android-ndk/arm64-vm"

if [[ ! -f "$VMDIR/vmlinuz-virt" || ! -f "$VMDIR/urn-initrd.cpio.gz" ]]; then
  echo "ERROR: $VMDIR not initialized (missing vmlinuz-virt or urn-initrd.cpio.gz)" >&2
  exit 1
fi

STAGE="$(mktemp -d /tmp/urn_arm64_stage.XXXXXX)"
PAYLOAD="/tmp/urn_arm64_payload_$$.tar"
trap 'rm -rf "$STAGE" "$PAYLOAD"' EXIT

mkdir -p "$STAGE/lib"
cp -a "$ROOT/build-android/urn-run" "$STAGE/urn-run"
cp -a "$ROOT/android/app/src/main/jniLibs/arm64-v8a/"*.so "$STAGE/lib/"

EXTRA_CMD="${1:-/urn/urn-run --self-test}"
CMD_ENC="$(printf '%s' "$EXTRA_CMD" | tr ' ' '+')"

tar -cf "$PAYLOAD" -C "$STAGE" .

timeout -k 2 180 qemu-system-aarch64 \
  -M virt -cpu max -smp 4 -m 2048 \
  -kernel "$VMDIR/vmlinuz-virt" \
  -initrd "$VMDIR/urn-initrd.cpio.gz" \
  -append "console=ttyAMA0 quiet panic=-1 rdinit=/init urn_cmd=${CMD_ENC}" \
  -drive "file=${PAYLOAD},format=raw,if=virtio,readonly=on" \
  -nographic -no-reboot
