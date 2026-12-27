#!/bin/bash
set -euo pipefail

if [ "$(id -u)" -ne 0 ]; then
    echo "Run with sudo: sudo bash \$HOME/gt1030_stage/rescue_nv.sh [--core-only] [--dry-run] [--reboot]"
    exit 1
fi

CORE_ONLY=0
DO_REBOOT=0
DRY_RUN=0
for arg in "$@"; do
    case "$arg" in
        --core-only) CORE_ONLY=1 ;;
        --dry-run)   DRY_RUN=1 ;;
        --reboot)    DO_REBOOT=1 ;;
    esac
done

KDK="/Library/Developer/KDKs/KDK_15.8.3_24H241.kdk"
STAGE="${STAGE:-$HOME/gt1030_stage}"

KEXT_ARGS=()
if [ "$CORE_ONLY" -eq 1 ]; then
    KEXT_ARGS+=(-p /Library/Extensions/NVPascalCore.kext)
fi
for extra in \
    /Library/Extensions/TahoeRealtekWiFi.kext \
    /Library/Extensions/HeadlessConsoleFix.kext \
    /Library/Extensions/HighPointRR.kext \
    /Library/Extensions/HighPointIOP.kext \
    /Library/Apple/System/Library/Extensions/AppleMobileDevice.kext; do
    if [ -d "$extra" ]; then
        KEXT_ARGS+=(-p "$extra")
    fi
done

if [ "$DRY_RUN" -eq 1 ]; then
    echo "[DRY-RUN] Would remove /Library/GPUBundles/NVMTLDriver.bundle"
    echo "[DRY-RUN] Would remove NVPascalAccel.kext, NVPascalFB.kext (core_only=$CORE_ONLY)"
    echo "[DRY-RUN] Would preserve kexts in AuxiliaryKernelExtensions.kc:"
    for arg in "${KEXT_ARGS[@]}"; do
        [ "$arg" = "-p" ] && continue
        echo "  - $arg"
    done
    echo "[DRY-RUN] Command: kmutil create -V release -z --new aux --no-variant-extension --kdk $KDK -B /System/Library/KernelCollections/BootKernelExtensions.kc -S /System/Library/KernelCollections/SystemKernelExtensions.kc -A /Library/KernelCollections/AuxiliaryKernelExtensions.kc ${KEXT_ARGS[*]} -x"
    exit 0
fi

echo "[1/3] Removing NVMTLDriver.bundle from /Library/GPUBundles..."
rm -rf /Library/GPUBundles/NVMTLDriver.bundle /Library/GPUBundles/NVMTLDriver.Bundle.m5bad

echo "[2/3] Updating /Library/Extensions NVPascal kexts (core_only=$CORE_ONLY)..."
rm -rf /Library/Extensions/NVPascalAccel.kext /Library/Extensions/NVPascalFB.kext
if [ "$CORE_ONLY" -eq 1 ]; then
    rm -rf /Library/Extensions/NVPascalCore.kext
    cp -R "$STAGE/NVPascalCore.kext" /Library/Extensions/NVPascalCore.kext
    xattr -cr /Library/Extensions/NVPascalCore.kext 2>/dev/null || true
    chown -R root:wheel /Library/Extensions/NVPascalCore.kext
    chmod -R 755 /Library/Extensions/NVPascalCore.kext
else
    rm -rf /Library/Extensions/NVPascalCore.kext
fi

echo "[3/3] Rebuilding AuxiliaryKernelExtensions.kc..."
if [ "${#KEXT_ARGS[@]}" -gt 0 ]; then
    kmutil create -V release -z --new aux --no-variant-extension \
        --kdk "$KDK" \
        -B /System/Library/KernelCollections/BootKernelExtensions.kc \
        -S /System/Library/KernelCollections/SystemKernelExtensions.kc \
        -A /Library/KernelCollections/AuxiliaryKernelExtensions.kc \
        "${KEXT_ARGS[@]}" -x
else
    rm -f /Library/KernelCollections/AuxiliaryKernelExtensions.kc
fi
kmutil inspect --auxiliary-path /Library/KernelCollections/AuxiliaryKernelExtensions.kc 2>&1 || true

if [ "$DO_REBOOT" -eq 1 ]; then
    sync
    reboot
fi
