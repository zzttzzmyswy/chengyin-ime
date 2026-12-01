#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
#
# The Fcitx 5 sync suite against a real Secret Service (stage 2, MYS-3170).
#
# The plain `ctest` run of `fcitx5-sync` skips its credential section when the session has no
# provider, which is the right answer for a developer machine but not for a gate: a gate that
# skips cannot tell "the keyring round trip works" from "the code was never reached". This script
# starts a throwaway keyring on a private session bus and then *requires* the section to run.
#
#   bash scripts/test_fcitx_sync_credentials.sh build/fcitx5/chengyin-sync-test
#
# Everything is private: a temporary HOME, XDG_DATA_HOME and XDG_RUNTIME_DIR, and a freshly
# created unencrypted collection, so the caller's own secrets are never read or written. The
# variable that carries the test binary is never interpolated into a nested `bash -c` string, so
# no quoting layer can lose it.
set -euo pipefail
cd "$(dirname "$0")/.."

binary=${1:-build/fcitx5/chengyin-sync-test}
if [[ ! -x "$binary" ]]; then
    echo "SKIP: $binary is not built" >&2
    exit 77
fi
for tool in dbus-run-session gnome-keyring-daemon; do
    if ! command -v "$tool" >/dev/null 2>&1; then
        echo "SKIP: $tool is not installed" >&2
        exit 77
    fi
done

work=$(mktemp -d "${TMPDIR:-/tmp}/chengyin-sync-creds.XXXXXX")
cleanup() {
    if [[ "${CHENGYIN_KEEP_FIXTURE:-0}" == "1" ]]; then
        echo "fixture kept in $work" >&2
    else
        rm -rf "$work"
    fi
}
trap cleanup EXIT

# The body that runs *inside* the session bus. Passing it as a file rather than as a quoted string
# is what makes it readable and keeps the variable above visible.
cat > "$work/inside.sh" <<'INSIDE'
set -euo pipefail
export XDG_DATA_HOME="$CHENGYIN_SYNC_WORK/data"
export XDG_RUNTIME_DIR="$CHENGYIN_SYNC_WORK/run"
export HOME="$CHENGYIN_SYNC_WORK/home"
mkdir -p "$XDG_DATA_HOME" "$XDG_RUNTIME_DIR" "$HOME"
chmod 700 "$XDG_RUNTIME_DIR"
# An empty password is what makes `--unlock` create an unencrypted default collection. Without a
# default collection a headless daemon can answer a lookup with "nothing stored" and then refuse
# the write, which is the failure mode this script must not mistake for a pass.
printf '\n' | gnome-keyring-daemon --unlock --components=secrets >/dev/null 2>&1 || true
eval "$(gnome-keyring-daemon --start --components=secrets)" >/dev/null 2>&1 || true
sleep 1
INSIDE

export CHENGYIN_SYNC_WORK="$work"
export CHENGYIN_SYNC_BINARY="$binary"
dbus-run-session -- bash -c '
    set -euo pipefail
    bash "$CHENGYIN_SYNC_WORK/inside.sh"
    "$CHENGYIN_SYNC_BINARY"
    python3 tests/fcitx_cli_credentials.py "$(dirname "$CHENGYIN_SYNC_BINARY")/chengyin-sync"
' | tee "$work/log"
status=${PIPESTATUS[0]}

if grep -q "SKIP the Secret Service" "$work/log"; then
    echo "the Secret Service was not usable in the private session; credential round trips did not run" >&2
    exit 1
fi
# The last credential assertion, so "the section ran" is not inferred from the absence of a skip.
grep -q "2.12 two accounts hold two independent secrets" "$work/log"
if [[ "$status" -ne 0 ]]; then
    echo "the sync suite failed (exit $status)" >&2
    exit "$status"
fi
echo "credential round trips verified on a private session bus"
