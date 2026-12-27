#!/usr/bin/env bash
# Helper to push large commits/batches to GitHub in the background without blocking.
# Usage: ./scripts/sync_github_large.sh [commit-message]
set -euo pipefail

REPO_ROOT="$(cd "$(dirname "$0")/.." && pwd)"
LOG_FILE="${TMPDIR:-/tmp}/gt1030_gh_upload_$(date +%Y%m%d_%H%M%S).log"
MSG="${1:-chore: sync driver updates}"

cd "$REPO_ROOT"
{
    echo "[$(date)] Starting background GitHub sync..."
    git status -s
    if ! git diff --quiet || ! git diff --cached --quiet || [ -n "$(git ls-files --others --exclude-standard)" ]; then
        git add -A
        git commit -m "$MSG"
    fi
    git push origin HEAD
    echo "[$(date)] Sync complete."
} >"$LOG_FILE" 2>&1 &

PID=$!
echo "Background upload started (pid=$PID). Log: $LOG_FILE"
