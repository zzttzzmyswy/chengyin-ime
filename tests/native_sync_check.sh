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

: "${with_windows:=0}"
: "${required:=0}"
: "${handoff:=0}"
: "${platform:=}"
for argument in "$@"; do
    case "$argument" in
        --windows) with_windows=1 ;;
        --required) required=1; with_windows=1 ;;
        --handoff) handoff=1 ;;
        --platform=*) platform="${argument#*=}" ;;
        *) echo "usage: $0 [--windows] [--required]" >&2; exit 2 ;;
    esac
done

for tool in python3 openssl cargo cmake; do
    if ! command -v "$tool" >/dev/null 2>&1; then
        if [[ "$required" == 1 ]]; then
            echo "FAIL: $tool is required and this host does not have it" >&2
            exit 1
        fi
        echo "SKIP: $tool is not available" >&2
        exit 77
    fi
done

# Both roles need a POSIX shell to be driven from: the Fcitx role runs the engine directly, and the
# Windows role is started through `tests/native_windows_sync.sh`. On Windows itself only that second
# script is useful, and it is invoked by CI on its own (`tests/native_windows_ci.py`).
case "$(uname -s)" in
    MINGW* | MSYS* | CYGWIN*)
        echo "this driver runs both platforms from one POSIX host; refusing to pretend otherwise" >&2
        exit 1
        ;;
esac

# `--required` is the CI form: every stage must run and every assertion must hold, on both
# platforms. A host that cannot host one of them is then a FAILURE, not a skip -- which is what
# makes a green run mean something.
#
# `--handoff` is the CI arrangement the card allows: the two desktops run on DIFFERENT runners and
# hand each other a synthetic snapshot, because one machine cannot host both. `--platform` says
# which side this job owns; the envelopes travel as build artefacts.
#
# These are defaulted with `:-` rather than assigned: the flags above set them, and an assignment
# here would silently undo every one of those.
: "${required:=0}"
: "${handoff:=0}"
: "${windows_skipped:=0}"
: "${platform:=}"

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
start_server() {
    local requested_port=$1
    rm -f "$work/port"
    python3 tests/webdav_test_server.py \
        --port "$requested_port" --root "$work/server" \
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
}
resume_port=0
if [[ "$platform" == verify ]]; then
    resume_port=$(cat "$CHENGYIN_FCITX_STAGE/port")
fi
start_server "$resume_port"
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
cmake --build "$work/fcitx-build" --target chengyin-native-fcitx chengyin-sync >/dev/null
fcitx_driver="$work/fcitx-build/chengyin-native-fcitx"

# The Fcitx role runs inside one private session bus with its own keyring: that is what makes the
# credential really the Secret Service's rather than a fixture object. Both `gnome-keyring-daemon`
# and `dbus-run-session` are host packages; a machine without them reports the gap instead of
# pretending the credential path ran.
if ! command -v dbus-run-session >/dev/null 2>&1 || ! command -v gnome-keyring-daemon >/dev/null 2>&1; then
    if [[ "$required" == 1 ]]; then
        echo "FAIL: the Fcitx role needs a session bus and a keyring, and this host has neither" >&2
        exit 1
    fi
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
    if [[ "$step" == introduce ]]; then
        # Prepare the credential through the shipped command, with the password only on stdin.
        install_data="$work/fcitx/data"
        conf="$install_data/fcitx5/chengyin/sync.conf"
        mkdir -p "$(dirname "$conf")"
        if [[ ! -f "$conf" ]]; then
            printf 'Version=1\nEnabled=0\nServer=%s\nDirectory=chengyin/v1\nAccount=%s\n' \
                "$CHENGYIN_CROSS_SERVER" "$CHENGYIN_CROSS_USER" > "$conf"
        fi
        printf '%s\n' "$CHENGYIN_CROSS_SECRET" | env -u CHENGYIN_CROSS_SECRET XDG_DATA_HOME="$install_data" \
            "${CHENGYIN_SYNC_TOOL:-$work/fcitx-build/chengyin-sync}" password
    fi
    env -u CHENGYIN_CROSS_SECRET "$fcitx_driver" "$work/fcitx" fcitx "$step" | sed 's/^/    /'
done
INSIDE

export work fcitx_driver
# Every counts artefact records the commit it came from, so a set of files says what produced it.
: "${CHENGYIN_BUILD_COMMIT:=$(git rev-parse HEAD 2>/dev/null || true)}"
export CHENGYIN_BUILD_COMMIT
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
        77)
            if [[ "$required" == 1 ]]; then
                echo "FAIL: this job must exercise the Windows role and this host cannot" >&2
                failures=$((failures + 1))
            else
                windows_skipped=1
                echo "note: the Windows role was not exercised on this machine" >&2
            fi
            return 1
            ;;
        *) failures=$((failures + 1)); return 1 ;;
    esac
}
run_windows() {
    windows_status bash tests/native_windows_sync.sh "$work" "$@" || return 0
}

# ---------------------------------------------------------------------------------------------
# The CI arrangement: one platform per job, synthetic snapshots handed between them.
#
# What each job does is exactly what a user's installation does -- confirm through the host's own
# entry point, let the host's own worker talk to the isolated server, and read the row's frequency
# out of the persisted profile -- and then publishes the envelope the other job folds in through the
# documented transaction. Nothing about the assertions weakens; only the transport of the snapshot
# changes, which the card explicitly allows.
# ---------------------------------------------------------------------------------------------
if [[ "$handoff" == 1 ]]; then
    echo "=== handoff: ${platform} role"
    case "$platform" in
        fcitx)
            echo "== Fcitx: first meeting, two confirmations, then its own round"
            publish=${CHENGYIN_PUBLISH_DIR:-$root/build/native-cross/fcitx}
            install_dir="$work/fcitx/data/fcitx5/chengyin"
            mkdir -p "$publish"
            run_fcitx introduce
            cp -r "$work/server" "$publish/empty"
            cp -r "$install_dir" "$publish/empty-installation"
            run_fcitx learn exchange
            cp "$install_dir/profile.bin" "$publish/learn.profile"
            cp -r "$work/server" "$publish/learn"
            cp "$work/port" "$publish/port"
            kill "$server_pid"
            wait "$server_pid" || true
            server_pid=""
            run_fcitx offline
            cp "$install_dir/profile.bin" "$publish/offline.profile"
            cp -r "$work/server" "$publish/offline"
            start_server "$port"
            run_fcitx reconnect
            cp "$install_dir/profile.bin" "$publish/reconnect.profile"
            cp -r "$work/server" "$publish/remote"
            cp "$work/fcitx"/counts-*.json "$publish/"
            ;;
        verify)
            cp -r "$CHENGYIN_PEER_STAGE/introduce/." "$work/server/"
            install_dir="$work/fcitx/data/fcitx5/chengyin"
            mkdir -p "$install_dir"
            cp -r "$CHENGYIN_FCITX_STAGE/empty-installation/." "$install_dir/"
            run_fcitx introduce learn exchange
            kill "$server_pid"
            wait "$server_pid" || true
            server_pid=""
            run_fcitx offline
            start_server "$port"
            run_fcitx reconnect
            # Replay on the original identity after receiving the real Windows empty snapshot.
            # An extra empty meeting advances the publication counter at offset 48.
            # Identity, clock, generations, every contributor and the body CRC must match.
            devices=("$CHENGYIN_FCITX_STAGE"/remote/chengyin/v1/devices/*.sync)
            [[ ${#devices[@]} == 1 ]]
            own_file=$(basename "${devices[0]}")
            python3 - "${devices[0]}" "$work/server/chengyin/v1/devices/$own_file" <<'PYTHON'
from pathlib import Path
import sys
actual, replay = [Path(name).read_bytes() for name in sys.argv[1:]]
assert actual[:48] == replay[:48] and actual[52:] == replay[52:], "Fcitx replay changed learning history"
PYTHON
            peers=("$CHENGYIN_PEER_STAGE"/remote/chengyin/v1/devices/*.sync)
            [[ ${#peers[@]} == 2 ]]
            for peer in "${peers[@]}"; do
                if [[ $(basename "$peer") != "$own_file" ]]; then peer_file=$(basename "$peer"); fi
            done
            transfer_peer() {
                cp "$CHENGYIN_PEER_STAGE/$1/chengyin/v1/devices/$peer_file" "$work/server/chengyin/v1/devices/"
            }
            transfer_peer remote
            cp "$control" "$work/healthy"
            printf 'stall_ms=2000\n' >> "$control"
            CHENGYIN_PUT_INFLIGHT="$control.inflight" run_fcitx interleave
            cp "$work/healthy" "$control"
            run_fcitx exchange verify
            mkdir -p "$CHENGYIN_PUBLISH_DIR"
            cp "$install_dir/profile.bin" "$CHENGYIN_PUBLISH_DIR/final.profile"
            cp -r "$work/server" "$CHENGYIN_PUBLISH_DIR/remote"
            for stage in clear-upload relearn; do
                transfer_peer "$stage"
                run_fcitx exchange
                cp "$install_dir/profile.bin" "$CHENGYIN_PUBLISH_DIR/$stage.profile"
                cp -r "$work/server" "$CHENGYIN_PUBLISH_DIR/$stage"
            done
            cp "$work/fcitx"/counts-*.json "$CHENGYIN_PUBLISH_DIR/"
            ;;
        windows)
            echo "== Windows: first meeting, one confirmation, then its own round"
            bash tests/native_windows_sync.sh "$work" introduce learn exchange
            ;;
        *)
            echo "usage: --handoff --platform=fcitx|windows" >&2
            exit 2
            ;;
    esac
    (( failures == 0 ))
    exit
fi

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

echo "== Fcitx role: an offline confirmation, then reconnection, then a restart"
kill "$server_pid"
wait "$server_pid" || true
server_pid=""
run_fcitx offline
start_server "$port"
run_fcitx reconnect reload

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
# The artefact set is part of the evidence: a stage that reported no numbers did not report, and a
# missing one fails the run instead of being quietly absent from the transcript.
present=0
for file in "$work"/counts-*.json; do
    [[ -f "$file" ]] || continue
    present=$((present + 1))
    echo "--- $(basename "$file")"
    sed 's/^/    /' "$file"
done
if [[ "$present" == 0 ]]; then
    echo "FAIL: no stage produced a counts artefact" >&2
    failures=$((failures + 1))
fi
if [[ ! -f "$work/counts-fcitx-verify.json" ]]; then
    echo "FAIL: the Fcitx verify stage produced no counts artefact" >&2
    failures=$((failures + 1))
fi

if [[ "$required" == 1 && "$windows_skipped" != 0 ]]; then
    echo "FAIL: --required was given and the Windows role did not run" >&2
    exit 1
fi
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
