#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Two REAL desktops exchanging learning through one isolated WebDAV server (stage 2, MYS-3179).
#
# `tests/sync_cross_system.sh` already covers the protocol layer: it runs one shared-library driver
# twice, writing selections straight into `FileStore` with a fixture credential. What it cannot
# show -- and what the second review asked for -- is the part each desktop owns:
#
#   * the Windows side commits through the real TSF service (a key event, a confirmed candidate,
#     the host's own learning writer) with its password in Credential Manager;
#   * the Fcitx side selects a candidate with a digit through the real engine and its
#     `ProfileStore`, with its password in a Secret Service on a private session bus;
#   * each side's own background worker talks to the server, and each side reads its counts back
#     off its own persisted profile.
#
#   bash tests/native_sync_check.sh [--windows]
#
# `--windows` adds the Windows TSF role. It needs a Windows host -- a Wine prefix with the MinGW
# build, named by CHENGYIN_WINDOWS_BUILD -- and reports 77 when there is none. Without `--windows`,
# or without a build, the Fcitx half still runs and the transcript says the Windows role was not
# exercised, so no report of this check can imply a two-platform convergence it did not observe.
#
# Everything is private: a throwaway XDG tree, a private session bus and keyring, an isolated
# Windows profile directory, a loopback HTTPS server with a throwaway certificate, and synthetic
# words. The synthetic snapshot the two sides exchange contains only the rows this check counts.
set -euo pipefail
cd "$(dirname "$0")/.."
root=$PWD

with_windows=0
for argument in "$@"; do
    case "$argument" in
        --windows) with_windows=1 ;;
        *) echo "usage: $0 [--windows]" >&2; exit 2 ;;
    esac
done

for tool in python3 openssl cargo cmake; do
    if ! command -v "$tool" >/dev/null 2>&1; then
        echo "SKIP: $tool is not available" >&2
        exit 77
    fi
done

# Both roles need a POSIX shell to be driven from: the Fcitx role runs the engine directly, and the
# Windows role is started through `tests/native_windows_sync.sh`. On Windows itself only that second
# script is useful, and it is invoked by CI on its own (`tests/native_windows_ci.py`).
case "$(uname -s)" in
    MINGW* | MSYS* | CYGWIN*)
        echo "SKIP: this driver runs the two platforms from one POSIX host; on Windows use" >&2
        echo "      tests/native_windows_ci.py (the windows-tsf CI job does)" >&2
        exit 77
        ;;
esac

work=$(mktemp -d "${TMPDIR:-/tmp}/chengyin-native-sync.XXXXXX")
server_pid=""
keyring_pid=""
cleanup() {
    for pid in "$server_pid" "$keyring_pid"; do
        if [[ -n "$pid" ]] && kill -0 "$pid" 2>/dev/null; then
            kill "$pid" 2>/dev/null || true
            wait "$pid" 2>/dev/null || true
        fi
    done
    if [[ "${CHENGYIN_KEEP_FIXTURE:-0}" != "1" ]]; then
        rm -rf "$work"
    else
        echo "fixture kept in $work" >&2
    fi
}
trap cleanup EXIT

echo "== building the Rust core the hosts link"
cargo build --release -p chengyin-ffi --locked

echo "== generating a throwaway TLS certificate for 127.0.0.1"
openssl req -x509 -newkey rsa:2048 -nodes -days 2 \
    -subj "/CN=127.0.0.1" \
    -addext "subjectAltName=IP:127.0.0.1,DNS:localhost" \
    -keyout "$work/key.pem" -out "$work/cert.pem" >/dev/null 2>&1

mkdir -p "$work/server"
control="$work/control.txt"
printf 'auth=basic\nuser=nativesync\npass=nativesync fixture secret\n' > "$control"

echo "== starting the isolated HTTPS WebDAV server"
python3 tests/webdav_test_server.py \
    --root "$work/server" \
    --control "$control" \
    --cert "$work/cert.pem" \
    --key "$work/key.pem" \
    --print-port "$work/port" \
    >"$work/server.out" 2>"$work/server.err" &
server_pid=$!
for _ in $(seq 1 200); do
    [[ -s "$work/port" ]] && break
    if ! kill -0 "$server_pid" 2>/dev/null; then
        echo "the fixture server exited:" >&2
        cat "$work/server.err" >&2
        exit 1
    fi
    sleep 0.05
done
[[ -s "$work/port" ]] || { echo "the fixture server did not report a port" >&2; exit 1; }
port=$(cat "$work/port")

export CHENGYIN_CROSS_SERVER="https://127.0.0.1:$port"
export CHENGYIN_CROSS_USER="nativesync"
export CHENGYIN_CROSS_SECRET="nativesync fixture secret"
# The Fcitx host trusts the system store on a real desktop; the fixture's throwaway certificate is
# handed to it through the same seam the shared host already exposed for the loopback end-to-end
# test. A shipped build passes nothing and keeps the system store.
export CHENGYIN_TEST_CA="$work/cert.pem"

echo "== building the Fcitx driver"
cmake -S platforms/fcitx5 -B "$work/fcitx-build" -G Ninja \
    -DCMAKE_BUILD_TYPE=Release >/dev/null
cmake --build "$work/fcitx-build" --target chengyin-native-fcitx >/dev/null
fcitx_driver="$work/fcitx-build/chengyin-native-fcitx"

# The Fcitx role runs inside one private session bus with its own keyring: that is what makes the
# credential really the Secret Service's rather than a fixture object. Both `gnome-keyring-daemon`
# and `dbus-run-session` are host packages; a machine without them reports the gap instead of
# pretending the credential path ran.
if ! command -v dbus-run-session >/dev/null 2>&1 || ! command -v gnome-keyring-daemon >/dev/null 2>&1; then
    echo "SKIP: dbus-run-session and gnome-keyring-daemon are required for the Fcitx role" >&2
    exit 77
fi

cat >"$work/fcitx-role.sh" <<'INSIDE'
set -euo pipefail
export XDG_DATA_HOME="$work/data"
export XDG_RUNTIME_DIR="$work/run"
export HOME="$work/home"
mkdir -p "$XDG_DATA_HOME" "$XDG_RUNTIME_DIR" "$HOME"
chmod 700 "$XDG_RUNTIME_DIR"
printf '\n' | gnome-keyring-daemon --unlock --components=secrets >/dev/null 2>&1 || true
eval "$(gnome-keyring-daemon --start --components=secrets)" >/dev/null 2>&1 || true
sleep 1
for step in "$@"; do
    echo "--- fcitx $step"
    "$fcitx_driver" "$work/fcitx" fcitx "$step" | sed 's/^/    /'
done
INSIDE

export work fcitx_driver
failures=0
run_fcitx() {
    local step
    for step in "$@"; do
        dbus-run-session -- bash "$work/fcitx-role.sh" "$step" || failures=$((failures + 1))
    done
}
# The Windows role reports 77 when this machine has no Windows build to run. That is the same
# "this runner cannot host that half" answer the Fcitx and WebDAV scripts give: it is recorded in
# the transcript and stops the Windows stages, but it is not a failure of the code under test.
windows_skipped=0
windows_status() {
    local status=0
    "$@" || status=$?
    case "$status" in
        0) return 0 ;;
        77) windows_skipped=1; echo "note: the Windows role was not exercised on this machine" >&2; return 1 ;;
        *) failures=$((failures + 1)); return 1 ;;
    esac
}
run_windows() {
    windows_status bash tests/native_windows_sync.sh "$work" "$@" || return 0
}

# Both sides meet while their profiles are empty, before either has learned anything. That is the
# documented first-meeting step (`docs/PROFILE_SYNC.md`): two installations that have never
# exchanged cannot tell how much of their history they already shared, so the first envelope from a
# peer is folded as a shared base. Skipping it would measure the migration rule, not the merge.
echo "== Fcitx role: first meeting while the profile is empty"
run_fcitx introduce
if [[ "$with_windows" == 1 ]]; then
    echo "== Windows role: first meeting while the profile is empty"
    windows_status bash tests/native_windows_sync.sh "$work" introduce || true
    if [[ "$windows_skipped" == 1 ]]; then
        echo "note: the two-platform convergence is not asserted on this machine" >&2
    fi
fi

echo "== Fcitx role: two confirmations through its own key path, then exchange"
run_fcitx learn exchange exchange

if [[ "$with_windows" == 1 ]]; then
    if [[ "$windows_skipped" == 0 ]]; then
        echo "== Windows role: one confirmation through the TSF service, then exchange"
        run_windows learn exchange exchange
    fi
fi

# Two more stages the card asks for, both on the host that can run them without a display: an
# unreachable server (the confirmation still lands, the upload stays owed), and a restart (the
# rows are still on disk and the installation identity is the same one).
# The `offline` stage is given an address nothing listens on, so "unreachable" is a property of the
# run rather than of the fixture's luck.
export CHENGYIN_OFFLINE_SERVER="https://127.0.0.1:9"
echo "== Fcitx role: an offline confirmation, then a restart"
run_fcitx offline reload

# Each side reads its own persisted profile last, once both have exchanged. The Fcitx side is told
# whether the other platform was actually driven, so its `verify` asserts convergence only when a
# convergence was possible.
export CHENGYIN_PEER_EXERCISED=$([[ "$with_windows" == 1 && "$windows_skipped" == 0 ]] && echo 1 || echo 0)
echo "== Fcitx role: verify its own persisted profile"
run_fcitx verify
if [[ "$with_windows" == 1 && "$windows_skipped" == 0 ]]; then
    echo "== Windows role: verify its own persisted profile"
    run_windows verify
fi

echo "== persisted profiles as each side reported them"
for file in "$work"/counts-*.json; do
    [[ -f "$file" ]] || continue
    echo "--- $(basename "$file")"
    sed 's/^/    /' "$file"
done

if [[ "$failures" != 0 ]]; then
    echo "FAIL: $failures phase(s) reported a failure" >&2
    exit 1
fi
if [[ "$with_windows" == 1 && "$windows_skipped" == 0 ]]; then
    echo "PASS: both hosts learned through their own entry points and converged through one server"
else
    echo "PASS: the Fcitx host learned through its own key path and its own stored credential"
    echo "note: the Windows role was not exercised here, so no two-platform convergence is claimed"
fi
