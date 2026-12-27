#!/bin/sh
# wifioff.sh — Standalone emergency revert/disable for TahoeRealtekWiFi on OpenCore EFI.
# Kept completely separate from off.sh (never touches NVPascal*, AuxKC, or /Library/Extensions).
#
# In macOS Recovery Terminal:
#   sh /Volumes/*/Users/<user>/wifioff.sh
#
# On live booted macOS:
#   sudo sh ~/wifioff.sh
#
# Options:
#   --disable    Move TahoeRealtekWiFi.kext out of EFI/OC/Kexts/ instead of restoring backup
#   --dry-run    Print actions without mounting, editing EFI, or rebooting
#   --no-reboot  Finish without rebooting
#
# Safety: NEVER touches NVPascal*, /Library/Extensions, /System/Library/Extensions,
#         AuxKC, or EFI/OC/config.plist.

set -eu

DRY_RUN=0
NO_REBOOT=0
DISABLE_ONLY=0

for arg in "$@"; do
    case "$arg" in
        --dry-run)   DRY_RUN=1 ;;
        --no-reboot) NO_REBOOT=1 ;;
        --disable)   DISABLE_ONLY=1 ;;
        -h|--help)
            echo "Usage: sh wifioff.sh [--disable] [--dry-run] [--no-reboot]"
            exit 0
            ;;
        */wifioff.sh) ;;
        *)
            echo "wifioff.sh: unknown option: $arg" >&2
            exit 2
            ;;
    esac
done

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
DATA=""

case "$SCRIPT_DIR" in
    /Volumes/*)
        rest="${SCRIPT_DIR#/Volumes/}"
        vol_name="${rest%%/*}"
        DATA="/Volumes/${vol_name}"
        if [ -d "${DATA} - Data/Library/Extensions" ]; then
            DATA="${DATA} - Data"
        fi
        MODE="recovery"
        ;;
    *)
        DATA=""
        MODE="live"
        ;;
esac

PREFIX="$DATA"
USER_HOME="${PREFIX}/Users/${TARGET_USER:-${SUDO_USER:-$USER}}"
STAGE_DIR="${USER_HOME}/gt1030_stage"
WIFI_BAK="${STAGE_DIR}/wifi_backup/TahoeRealtekWiFi.kext"
TS="$(date +%Y%m%d_%H%M%S)"
SAVE_DIR="${STAGE_DIR}/wifi_backup/disabled_${TS}"

echo "=== TahoeRealtekWiFi Recovery (${MODE}) ==="
echo "DATA root : ${DATA:-/}"
echo "Backup    : ${WIFI_BAK}"
[ "$DISABLE_ONLY" -eq 1 ] && echo "Action    : disable (move out of EFI/OC/Kexts/)"
[ "$DISABLE_ONLY" -eq 0 ] && echo "Action    : restore backup (fallback: disable)"
[ "$DRY_RUN" -eq 1 ] && echo "DRY RUN   : enabled (no changes will be made)"

run() {
    if [ "$DRY_RUN" -eq 1 ]; then
        echo "[dry-run] $*"
    else
        "$@"
    fi
}

if [ "$MODE" = "live" ] && [ "$DRY_RUN" -eq 0 ] && [ "$(id -u)" -ne 0 ]; then
    echo "ERROR: On live macOS, run with sudo: sudo sh $0" >&2
    exit 1
fi

find_efi_dir() {
    for d in /Volumes/*/EFI/OC/Kexts; do
        if [ -d "$d" ]; then
            echo "$d"
            return 0
        fi
    done
    return 1
}

EFI_KEXTS=""
MOUNTED_DEV=""

if EFI_KEXTS="$(find_efi_dir)"; then
    echo "Found mounted EFI kexts: ${EFI_KEXTS}"
else
    if [ "$DRY_RUN" -eq 1 ]; then
        CANDIDATES="disk0s3"
        if command -v diskutil >/dev/null 2>&1; then
            EXTRA="$(diskutil list 2>/dev/null | awk '/ EFI /{print $NF}' | tr '\n' ' ')"
            CANDIDATES="disk0s3 ${EXTRA}"
        fi
        echo "[dry-run] Would search/mount EFI partitions: ${CANDIDATES}"
        EFI_KEXTS="<EFI_MOUNT>/EFI/OC/Kexts"
    else
        # Try disk0s3 first, then any other EFI partition reported by diskutil.
        EFI_DEVS="disk0s3 $(diskutil list 2>/dev/null | awk '/ EFI /{print $NF}' | tr '\n' ' ')"
        for dev in $EFI_DEVS; do
            [ -n "$dev" ] || continue
            case "$dev" in
                disk[0-9]*s[0-9]*) ;;
                *) continue ;;
            esac
            if diskutil mount "$dev" >/dev/null 2>&1; then
                MNT="$(diskutil info "$dev" 2>/dev/null | awk -F': *' '/Mount Point/{print $2}')"
                if [ -n "$MNT" ] && [ -d "${MNT}/EFI/OC/Kexts" ]; then
                    EFI_KEXTS="${MNT}/EFI/OC/Kexts"
                    MOUNTED_DEV="$dev"
                    echo "Mounted OpenCore EFI (${dev}) at ${MNT}"
                    break
                else
                    diskutil unmount "$dev" >/dev/null 2>&1 || true
                fi
            fi
        done
        if [ -z "$EFI_KEXTS" ]; then
            echo "ERROR: Could not locate an EFI partition containing EFI/OC/Kexts." >&2
            echo "Run 'diskutil list' to check the EFI partition identifier." >&2
            exit 1
        fi
    fi
fi

TARGET="${EFI_KEXTS}/TahoeRealtekWiFi.kext"

if [ "$DISABLE_ONLY" -eq 1 ] || [ ! -d "$WIFI_BAK" ]; then
    if [ "$DISABLE_ONLY" -eq 0 ] && [ ! -d "$WIFI_BAK" ]; then
        echo "Note: Backup not found at ${WIFI_BAK}; disabling TahoeRealtekWiFi.kext instead."
    fi
    if [ "$DRY_RUN" -eq 1 ] || [ -e "$TARGET" ]; then
        run mkdir -p "$SAVE_DIR"
        echo "Moving ${TARGET} -> ${SAVE_DIR}/TahoeRealtekWiFi.kext"
        run mv "$TARGET" "${SAVE_DIR}/TahoeRealtekWiFi.kext"
    else
        echo "TahoeRealtekWiFi.kext is already absent from ${EFI_KEXTS}."
    fi
else
    if [ "$DRY_RUN" -eq 1 ] || [ -e "$TARGET" ]; then
        run mkdir -p "$SAVE_DIR"
        echo "Saving current kext to ${SAVE_DIR}/TahoeRealtekWiFi.kext"
        run mv "$TARGET" "${SAVE_DIR}/TahoeRealtekWiFi.kext"
    fi
    echo "Restoring backup: ${WIFI_BAK} -> ${TARGET}"
    run cp -R "$WIFI_BAK" "$TARGET"
fi

if [ -n "$MOUNTED_DEV" ]; then
    echo "Unmounting ${MOUNTED_DEV}..."
    run diskutil unmount "$MOUNTED_DEV" >/dev/null 2>&1 || true
fi

echo "=== Done. GPU kexts, AuxKC, and config.plist untouched. ==="
if [ "$DRY_RUN" -eq 1 ] || [ "$NO_REBOOT" -eq 1 ]; then
    echo "Reboot skipped. Run 'reboot' when ready."
else
    echo "Rebooting now..."
    reboot
fi
