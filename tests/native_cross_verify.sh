#!/usr/bin/env bash
# Restore Fcitx and the loopback DAV store, then verify both runners' persisted output.
set -euo pipefail
cross=$(realpath "${1:?missing stage directory}")
if [[ -d "$cross/final" ]]; then
    # Check a downloaded evidence bundle before replaying it. Keep its original bytes intact.
    python3 tests/helpers/verify_native_stages.py "$cross"
    replay=$(mktemp -d)
    trap 'rm -rf "$replay"' EXIT
    ln -s "$cross/fcitx" "$cross/windows" "$replay/"
    cross=$replay
fi
export CHENGYIN_FCITX_STAGE="$cross/fcitx" CHENGYIN_PEER_STAGE="$cross/windows"
export CHENGYIN_PUBLISH_DIR="$cross/final"
bash tests/native_sync_check.sh --required --handoff --platform=verify
python3 tests/helpers/verify_native_stages.py "$cross"
