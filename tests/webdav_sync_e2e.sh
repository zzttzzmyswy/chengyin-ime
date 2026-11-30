#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
#
# One reproducible command for the desktop WebDAV transport (MYS-3164).
#
# It builds the shared module and the C ABI library, generates a throwaway certificate, starts
# an isolated HTTPS WebDAV server on the loopback interface, runs every scenario from the card
# against it, and tears the server down again. Nothing here touches an installed input method,
# a personal profile, a real server or a real credential.
#
#   bash tests/webdav_sync_e2e.sh
#
# Requirements on Linux: a C++17 compiler, libcurl with its headers, python3, openssl, and the
# Rust static library the repo already builds. A missing piece skips (exit 77) rather than
# failing, the same rule the Fcitx e2e test follows.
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

work=$(mktemp -d "${TMPDIR:-/tmp}/chengyin-webdav.XXXXXX")
server_pid=""
cleanup() {
    if [[ -n "$server_pid" ]] && kill -0 "$server_pid" 2>/dev/null; then
        kill "$server_pid" 2>/dev/null || true
        wait "$server_pid" 2>/dev/null || true
    fi
    # Keep the directory only when a failure needs inspecting.
    if [[ "${CHENGYIN_KEEP_FIXTURE:-0}" != "1" ]]; then
        rm -rf "$work"
    else
        echo "fixture kept in $work" >&2
    fi
}
trap cleanup EXIT

echo "== building the C ABI library"
cargo build --release -p chengyin-ffi --locked

echo "== building the transport module and its end-to-end test"
c++ -std=c++17 -Wall -Wextra -Werror -O2 \
    -Iinclude -Iplatforms/common \
    tests/webdav_sync_e2e.cpp \
    platforms/common/webdav_sync.cpp \
    platforms/common/webdav_crypto.cpp \
    platforms/common/webdav_curl.cpp \
    -Ltarget/release -lchengyin_ime -lcurl \
    -Wl,-rpath,"$root/target/release" \
    -pthread -o "$work/webdav-sync-e2e"

echo "== generating a throwaway TLS certificate for 127.0.0.1"
openssl req -x509 -newkey rsa:2048 -nodes -days 2 \
    -subj "/CN=127.0.0.1" \
    -addext "subjectAltName=IP:127.0.0.1,DNS:localhost" \
    -keyout "$work/key.pem" -out "$work/cert.pem" >/dev/null 2>&1

mkdir -p "$work/server" "$work/devices"
control="$work/control.txt"
printf 'auth=basic\nuser=tester\npass=correct horse battery staple\n' > "$control"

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

echo "== running every scenario against https://127.0.0.1:$port"
export CHENGYIN_TEST_CA="$work/cert.pem"
export CHENGYIN_TEST_CONTROL="$control"
# The server's document root, so the peer-side assertions can read the envelopes a peer actually
# receives instead of trusting what a device reports about itself (MYS-3190).
export CHENGYIN_TEST_SERVER_ROOT="$work/server"
"$work/webdav-sync-e2e" "https://127.0.0.1:$port" "$work/devices"
