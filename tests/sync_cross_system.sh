#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
#
# The cross-system half of desktop learning sync, in one command (stage 2, MYS-3170).
#
# The task card allows the two desktops to be joined by handing a synthetic snapshot between CI
# jobs instead of running both on one machine. This script is the local form of that: it starts one
# isolated HTTPS WebDAV server, then runs the same driver twice from the same source -- once as the
# Windows role with one confirmation, once as the Fcitx role with two -- and finally asks each side
# to verify that its OWN PERSISTED PROFILE now holds 1 + 2 = 3 for the shared row and carries the
# row the other side learned.
#
#   bash tests/sync_cross_system.sh
#
# Nothing here is a stand-in for the real hosts' settings pages or credential stores: those have
# their own suites (`windows_sync_test`, `fcitx5-sync-credentials`). What this proves is the part
# that must hold across the two systems -- the envelope and the host's exchange -- and it reads the
# counts back off disk, which is what the first review asked for.
#
# Requirements: a C++17 compiler, libcurl, python3, openssl, and the Rust static library the repo
# builds. A missing piece skips (exit 77) rather than failing.
set -euo pipefail
cd "$(dirname "$0")/.."
root=$PWD

for tool in python3 openssl c++ pkg-config cargo; do
    if ! command -v "$tool" >/dev/null 2>&1; then
        echo "SKIP: $tool is not available" >&2
        exit 77
    fi
done
if ! pkg-config --exists libcurl; then
    echo "SKIP: libcurl development files are not available" >&2
    exit 77
fi

work=$(mktemp -d "${TMPDIR:-/tmp}/chengyin-cross.XXXXXX")
server_pid=""
cleanup() {
    if [[ -n "$server_pid" ]] && kill -0 "$server_pid" 2>/dev/null; then
        kill "$server_pid" 2>/dev/null || true
        wait "$server_pid" 2>/dev/null || true
    fi
    if [[ "${CHENGYIN_KEEP_FIXTURE:-0}" != "1" ]]; then
        rm -rf "$work"
    else
        echo "fixture kept in $work" >&2
    fi
}
trap cleanup EXIT

echo "== building the C ABI library"
cargo build --release -p chengyin-ffi --locked

echo "== building the cross-system driver"
c++ -std=c++17 -Wall -Wextra -Werror -O2 \
    -Iinclude -Iplatforms/common \
    tests/sync_cross_system.cpp \
    platforms/common/sync_host.cpp \
    platforms/common/sync_settings.cpp \
    platforms/common/webdav_sync.cpp \
    platforms/common/webdav_crypto.cpp \
    platforms/common/webdav_curl.cpp \
    -Ltarget/release -lchengyin_ime -lcurl \
    -Wl,-rpath,"$root/target/release" \
    -pthread -o "$work/sync-cross-system"

echo "== generating a throwaway TLS certificate for 127.0.0.1"
openssl req -x509 -newkey rsa:2048 -nodes -days 2 \
    -subj "/CN=127.0.0.1" \
    -addext "subjectAltName=IP:127.0.0.1,DNS:localhost" \
    -keyout "$work/key.pem" -out "$work/cert.pem" >/dev/null 2>&1

mkdir -p "$work/server"
control="$work/control.txt"
printf 'auth=basic\nuser=tester\npass=cross-system fixture\n' > "$control"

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
    if [[ -s "$work/port" ]]; then break; fi
    if ! kill -0 "$server_pid" 2>/dev/null; then
        echo "the fixture server exited:" >&2
        cat "$work/server.err" >&2
        exit 1
    fi
    sleep 0.05
done
if [[ ! -s "$work/port" ]]; then
    echo "the fixture server did not report a port" >&2
    exit 1
fi
port=$(cat "$work/port")

export CHENGYIN_TEST_CA="$work/cert.pem"
export CHENGYIN_CROSS_SERVER="https://127.0.0.1:$port"
export CHENGYIN_CROSS_USER="tester"
export CHENGYIN_CROSS_SECRET="cross-system fixture"

# The first-meeting step comes first, exactly as it does for two real installations: their very
# first sync happens while neither has learned anything, which is what registers each peer. Without
# it the first envelope from a peer is folded as shared history and 1 + 2 collapses to 2 -- the
# documented migration boundary (`docs/PROFILE_SYNC.md`), not a merge failure.
echo "== both meet while their profiles are empty"
"$work/sync-cross-system" "$work/windows-profile" windows introduce
"$work/sync-cross-system" "$work/fcitx-profile" fcitx introduce
"$work/sync-cross-system" "$work/windows-profile" windows introduce
"$work/sync-cross-system" "$work/fcitx-profile" fcitx introduce

# One confirmation on the Windows side, two on the Fcitx side: the card's 1 + 2 example. Learning
# happens once per installation; a second `learn` on the same directory would add another
# confirmation and destroy the arithmetic, which is why the driver separates it from `exchange`.
echo "== Windows role: learn one confirmation"
"$work/sync-cross-system" "$work/windows-profile" windows learn
echo "== Fcitx role: learn two confirmations"
"$work/sync-cross-system" "$work/fcitx-profile" fcitx learn

echo "== both exchange, twice, so order cannot matter"
"$work/sync-cross-system" "$work/windows-profile" windows exchange
"$work/sync-cross-system" "$work/fcitx-profile" fcitx exchange
"$work/sync-cross-system" "$work/windows-profile" windows exchange
"$work/sync-cross-system" "$work/fcitx-profile" fcitx exchange

echo "== each side verifies its own persisted profile"
"$work/sync-cross-system" "$work/windows-profile" windows verify
"$work/sync-cross-system" "$work/fcitx-profile" fcitx verify

echo "== counts as each side reported them"
for role in windows fcitx; do
    cat "$work/$role-profile/counts-$role.json"
done

echo "PASS: the two platforms' profiles converged to 1 + 2 = 3 and each carries the other's row"
