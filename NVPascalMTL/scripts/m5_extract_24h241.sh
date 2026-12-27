#!/usr/bin/env bash
set -euo pipefail

TARGET="${1:-<user>@<target-ip>}"
OUT_DIR="${2:-./m5_target_abi_24h241}"
mkdir -p "${OUT_DIR}"

echo "==> Capturing macOS 24H241 IORegistry + IOAcceleratorFamily2 metadata from ${TARGET}..."
ssh "${TARGET}" '
  set -e
  echo "=== sw_vers ==="
  sw_vers
  echo "=== IOAcceleratorFamily2 Info.plist ==="
  plutil -p /System/Library/Extensions/IOAcceleratorFamily2.kext/Contents/Info.plist 2>/dev/null || \
  plutil -p /System/Library/Extensions/IOAcceleratorFamily2.kext/Info.plist 2>/dev/null || true
  echo "=== IOGPU / MetalPrivate exports ==="
  /usr/bin/nm -g /System/Library/Extensions/AppleParavirtGPUMetalIOGPUFamily.bundle/Contents/MacOS/AppleParavirtGPUMetalIOGPUFamily 2>/dev/null | head -40 || true
  echo "=== ioreg display & NVPascalCore ==="
  ioreg -r -c NVPascalCore -d 2
' > "${OUT_DIR}/target_24h241_probe.txt"

echo "Saved ${OUT_DIR}/target_24h241_probe.txt"
