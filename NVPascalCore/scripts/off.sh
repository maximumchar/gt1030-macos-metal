#!/bin/sh
# off.sh — Single-command emergency disable for NVPascal GT 1030 driver artifacts.
#
# In macOS Recovery Terminal:
#   sh /Volumes/*/Users/<user>/off.sh
#
# On live booted macOS:
#   sudo sh ~/off.sh
#
# Options:
#   --dry-run      Print actions without moving files, clearing AuxKC, or rebooting
#   --no-reboot    Disable artifacts and clear AuxKC without rebooting
#   --revert-wifi  Also restore TahoeRealtekWiFi.kext from backup if available
#
# Safety: NEVER touches /System/Library/Extensions/, Apple kexts, HighPoint*,
#         AppleMobileDevice, or Boot/System Kernel Collections.

set -eu

DRY_RUN=0
NO_REBOOT=0
REVERT_WIFI=0

for arg in "$@"; do
    case "$arg" in
        --dry-run)     DRY_RUN=1 ;;
        --no-reboot)   NO_REBOOT=1 ;;
        --revert-wifi) REVERT_WIFI=1 ;;
        -h|--help)
            echo "Usage: sh off.sh [--dry-run] [--no-reboot] [--revert-wifi]"
            exit 0
            ;;
        */off.sh) ;;
        *)
            echo "off.sh: unknown option: $arg" >&2
            exit 2
            ;;
    esac
done

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
DATA=""
SYS=""

case "$SCRIPT_DIR" in
    /Volumes/*)
        # Extract /Volumes/<VolName> (works even with spaces like "Macintosh HD - Data")
        rest="${SCRIPT_DIR#/Volumes/}"
        vol_name="${rest%%/*}"
        DATA="/Volumes/${vol_name}"
        if [ -d "${DATA} - Data/Library/Extensions" ]; then
            SYS="$DATA"
            DATA="${DATA} - Data"
        fi
        candidate="${DATA% - Data}"
        if [ "$candidate" != "$DATA" ] && [ -d "$candidate/System/Library/CoreServices" ]; then
            SYS="$candidate"
        else
            for v in /Volumes/*; do
                if [ -f "$v/System/Library/CoreServices/SystemVersion.plist" ]; then
                    SYS="$v"
                    break
                fi
            done
        fi
        if [ -z "$SYS" ]; then
            SYS="$DATA"
        fi
        MODE="recovery"
        ;;
    *)
        DATA=""
        SYS="/"
        MODE="live"
        ;;
esac

PREFIX="$DATA"
USER_HOME="${PREFIX}/Users/${TARGET_USER:-${SUDO_USER:-$USER}}"
EXT_DIR="${PREFIX}/Library/Extensions"
GPU_DIR="${PREFIX}/Library/GPUBundles"
STAGE_DIR="${USER_HOME}/gt1030_stage"
TS="$(date +%Y%m%d_%H%M%S)"
BACKUP_DIR="${STAGE_DIR}/panic_backup/off_${TS}"
PANIC_DIR="${STAGE_DIR}/panics"
DIAG_DIR="${PREFIX}/Library/Logs/DiagnosticReports"

echo "=== NVPascal Emergency Disable (${MODE}) ==="
echo "DATA root : ${DATA:-/}"
echo "SYS root  : ${SYS}"
echo "Backup dir: ${BACKUP_DIR}"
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

run mkdir -p "$BACKUP_DIR"

moved=0
# 1. Move ONLY NVPascal*.kext from /Library/Extensions/
for kext in "${EXT_DIR}"/NVPascal*.kext; do
    if [ -e "$kext" ]; then
        echo "Disabling kext: $kext"
        run mv "$kext" "$BACKUP_DIR/"
        moved=$((moved + 1))
    fi
done

# 2. Move ONLY NVMTLDriver.bundle from /Library/GPUBundles/
if [ -e "${GPU_DIR}/NVMTLDriver.bundle" ]; then
    echo "Disabling Metal bundle: ${GPU_DIR}/NVMTLDriver.bundle"
    run mv "${GPU_DIR}/NVMTLDriver.bundle" "$BACKUP_DIR/"
    moved=$((moved + 1))
fi

# 3. Optionally revert TahoeRealtekWiFi.kext from backup
if [ "$REVERT_WIFI" -eq 1 ]; then
    WIFI_BAK_STAGE="${STAGE_DIR}/wifi_backup/TahoeRealtekWiFi.kext"
    WIFI_BAK_EXT="${EXT_DIR}/TahoeRealtekWiFi.kext.bak"
    WIFI_CUR="${EXT_DIR}/TahoeRealtekWiFi.kext"
    if [ -d "$WIFI_BAK_STAGE" ]; then
        echo "Reverting TahoeRealtekWiFi.kext from $WIFI_BAK_STAGE"
        if [ -e "$WIFI_CUR" ]; then
            run mv "$WIFI_CUR" "${BACKUP_DIR}/TahoeRealtekWiFi.kext.disabled"
        fi
        run cp -R "$WIFI_BAK_STAGE" "$WIFI_CUR"
        moved=$((moved + 1))
    elif [ -d "$WIFI_BAK_EXT" ]; then
        echo "Reverting TahoeRealtekWiFi.kext from $WIFI_BAK_EXT"
        if [ -e "$WIFI_CUR" ]; then
            run mv "$WIFI_CUR" "${BACKUP_DIR}/TahoeRealtekWiFi.kext.disabled"
        fi
        run cp -R "$WIFI_BAK_EXT" "$WIFI_CUR"
        moved=$((moved + 1))
    else
        echo "Note: --revert-wifi requested, but no TahoeRealtekWiFi.kext backup found."
    fi
fi

# 4. Preserve up to 3 most recent panic logs for debugging
if [ -d "$DIAG_DIR" ]; then
    recent_panics="$(ls -t "${DIAG_DIR}"/*panic* 2>/dev/null | head -n 3 || true)"
    if [ -n "$recent_panics" ]; then
        run mkdir -p "$PANIC_DIR"
        echo "$recent_panics" | while IFS= read -r pf; do
            if [ -n "$pf" ] && [ -f "$pf" ]; then
                echo "Saving panic log: $pf"
                run cp "$pf" "$PANIC_DIR/" || true
            fi
        done
    else
        echo "No panic logs found in ${DIAG_DIR}."
    fi
fi

# 5. Clear ONLY the third-party Auxiliary Kernel Collection (never Apple Boot/System KC)
echo "Clearing third-party Auxiliary Kernel Collection (AuxKC)..."
if [ "$DRY_RUN" -eq 1 ]; then
    if [ "$MODE" = "recovery" ]; then
        echo "[dry-run] kmutil trigger-panic-medic --volume-root \"$SYS\" (fallback: \"$DATA\")"
    else
        echo "[dry-run] kmutil trigger-panic-medic --volume-root /"
    fi
else
    if [ "$MODE" = "recovery" ]; then
        if kmutil trigger-panic-medic --volume-root "$SYS"; then
            echo "AuxKC cleared using --volume-root \"$SYS\"."
        else
            echo "Retrying AuxKC clear with --volume-root \"$DATA\"..."
            kmutil trigger-panic-medic --volume-root "$DATA" || echo "WARNING: kmutil returned non-zero; check output above."
        fi
    else
        kmutil trigger-panic-medic --volume-root / || echo "WARNING: kmutil returned non-zero; check output above."
    fi
fi

echo "=== Done: disabled ${moved} item(s). Apple kexts untouched. ==="
if [ "$DRY_RUN" -eq 1 ] || [ "$NO_REBOOT" -eq 1 ]; then
    echo "Reboot skipped. Run 'reboot' when ready."
else
    echo "Rebooting now..."
    reboot
fi
