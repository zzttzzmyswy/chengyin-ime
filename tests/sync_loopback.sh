#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Repeated default clears, the first enable after them, and the cross-process round state, against
# a real HTTPS WebDAV server on the loopback interface (MYS-3178).
#
# The second review's two cases both end in "and then a real round has to work", which no
# network-free suite can show. This script starts the same isolated server the transport's own
# end-to-end test uses and drives `sync::Host` -- the class the Fcitx plugin and the Windows service
# both run -- from separate processes, so the status one of them reports is genuinely another
# process's work and not this one's memory.
#
#   bash tests/sync_loopback.sh
#
# Requirements: a C++17 compiler, libcurl with its headers, python3, openssl, and the Rust static
# library the repo builds. A missing piece skips (exit 77) rather than failing.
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

work=$(mktemp -d "${TMPDIR:-/tmp}/chengyin-loopback.XXXXXX")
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

echo "== building the loopback driver"
c++ -std=c++17 -Wall -Wextra -Werror -O2 \
    -Iinclude -Iplatforms/common \
    tests/sync_loopback.cpp \
    platforms/common/sync_host.cpp \
    platforms/common/sync_settings.cpp \
    platforms/common/webdav_sync.cpp \
    platforms/common/webdav_crypto.cpp \
    platforms/common/webdav_curl.cpp \
    -Ltarget/release -lchengyin_ime -lcurl \
    -Wl,-rpath,"$root/target/release" \
    -pthread -o "$work/sync-loopback"

echo "== generating a throwaway TLS certificate for 127.0.0.1"
openssl req -x509 -newkey rsa:2048 -nodes -days 2 \
    -subj "/CN=127.0.0.1" \
    -addext "subjectAltName=IP:127.0.0.1,DNS:localhost" \
    -keyout "$work/key.pem" -out "$work/cert.pem" >/dev/null 2>&1

mkdir -p "$work/server" "$work/installation"
control="$work/control.txt"
# A fixture account and a fixture password. Not a real credential, and it never leaves this run.
printf 'auth=basic\nuser=tester\npass=loopback fixture\n' > "$control"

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

export CHENGYIN_LOOPBACK_SECRET="loopback fixture"
installation="$work/installation"
server="https://127.0.0.1:$port"

# Each role runs in its own process. The seed is a CI-generated peer export
# containing two synthetic selections of 微信.
for order in exit reload; do
    trial="$work/$order"
    devices="$work/server/$order/b/devices"
    mkdir -p "$trial" "$devices"
    cp tests/fixtures/scope/*.sync "$devices/"
    driver=("$work/sync-loopback" "$trial" "$server" "$work/cert.pem")
    "${driver[@]}" "queue-$order" &
    queued=$!
    for _ in $(seq 1 300); do
        [[ -e "$trial/ready" ]] && break
        sleep 0.05
    done
    "${driver[@]}" select-b
    touch "$trial/release"
    wait "$queued"
    for _ in 1 2; do
        "${driver[@]}" sync-b
        PYTHONPATH=tests/helpers python3 - "$devices" <<'PYHITS'
from pathlib import Path
import sys
from native_evidence import exported_hits
counts = [exported_hits(path) for path in Path(sys.argv[1]).glob("*.sync")]
assert counts == [2, 2], counts
print("B peer and device hits:", counts)
PYHITS
    done
    "${driver[@]}" return-a
done

# The enable role is a long-lived owner: it holds the session's worker exclusion while the reporting
# role runs, which is the state the review cared about -- a settings program or a status command
# asking while the input method is the one syncing. Each role is a separate process.
release="$work/installation/release"
echo "== role: prepare (learn, clear, learn, clear -- sync never configured)"
"$work/sync-loopback" "$installation" "$server" "$work/cert.pem" prepare
echo "== role: enable (first configuration, then one real HTTPS round; stays the owner)"
"$work/sync-loopback" "$installation" "$server" "$work/cert.pem" enable &
enable_pid=$!
# The owner signals readiness by writing the round record; the reporter then runs while it holds the
# exclusion. A bounded wait, so a failure to start is reported rather than hanging.
for _ in $(seq 1 600); do
    if [[ -s "$installation/profile.bin.sync.round" ]]; then break; fi
    if ! kill -0 "$enable_pid" 2>/dev/null; then break; fi
    sleep 0.05
done
echo "== role: report (no worker; the state a command line sees while the owner runs)"
"$work/sync-loopback" "$installation" "$server" "$work/cert.pem" report
wait "$enable_pid"

echo "== what the owner wrote down for the other processes"
cat "$installation/profile.bin.sync.round"

# A directory left by the previous candidate: a queue naming a throwaway identity and no identity
# file beside the profile. The upgraded client has to adopt that identity rather than mint a second
# one and then refuse its own queue. Each phase is its own process, as an upgrade is.
legacy="$work/legacy"
mkdir -p "$legacy"
echo "== role: legacy (leave a directory the way fdf0ac14 did)"
"$work/sync-loopback" "$legacy" "$server" "$work/cert.pem" legacy
echo "== role: upgrade (first clear, then first enable and a real round)"
"$work/sync-loopback" "$legacy" "$server" "$work/cert.pem" upgrade

# Directory A succeeds, then B and a second account must not inherit A's round.
scoped="$work/scoped"
mkdir -p "$scoped"
echo "== role: scope (A succeeds; B and a second account must not inherit it)"
"$work/sync-loopback" "$scoped" "$server" "$work/cert.pem" scope

# MYS-3186: a status read must not recover a finished clear transaction over the word the user
# re-learned, and the first enable must upload the re-learned word rather than the empty history.
# Two processes, like the review's upgraded host plus `chengyin-sync state`.
recover="$work/recover"
mkdir -p "$recover"
echo "== role: recover (clear + relearn twice with sync off, then first enable)"
"$work/sync-loopback" "$recover" "$server" "$work/cert.pem" recover
# What the server actually holds for this relationship: the list has one entry, the file this
# device wrote. A separate process decodes it, so the count is the server's rather than the disk's.
recover_remote=$(python3 - "$work/server/chengyin/recover/devices" <<'PY'
import pathlib, sys
files = sorted(p for p in pathlib.Path(sys.argv[1]).glob("*.sync") if p.is_file())
print(files[0] if len(files) == 1 else "")
PY
)
if [[ -z "$recover_remote" ]]; then
    echo "the recover relationship did not upload exactly one envelope:" >&2
    ls -la "$work/server/chengyin/recover/devices" >&2 || true
    exit 1
fi
cp "$recover_remote" "$recover/recover-envelope"
echo "== role: recover-remote (decode the uploaded envelope as a peer would)"
"$work/sync-loopback" "$recover" "$server" "$work/cert.pem" recover-remote
# A legitimate v1 to-do queue must be parsed by its own version (it ends at 88 bytes) and upgraded by
# the next commit, with the remote clear and the re-learned word both reaching the server.
v1="$work/v1"
mkdir -p "$v1"
echo "== role: v1 (a legitimate v1 queue is read, then upgraded, cleared and uploaded)"
"$work/sync-loopback" "$v1" "$server" "$work/cert.pem" v1

echo "== role: recover-read (a separate status reader; the profile must not change)"
"$work/sync-loopback" "$recover" "$server" "$work/cert.pem" recover-read

# The reviewer's live-host flow: one long-lived owner process with sync on, and a separate CLI
# process that asks for a round ("now") and then reads the state. The first round runs while the
# service is NOT yet listening -- "offline, waiting to send" -- and the second, once it is up, has to
# be run by the owner and end as synced.
live="$work/live"
mkdir -p "$live"
mkdir -p "$work/live-server"
live_control="$work/live-control.txt"
printf 'auth=basic\nuser=tester\npass=loopback fixture\n' > "$live_control"
# A port nothing is listening on yet: the owner is configured against it, so its first rounds have
# nowhere to go. The server is started on that same port after the offline check.
live_port=$(python3 - <<'PYPORT'
import socket
s = socket.socket()
s.bind(("127.0.0.1", 0))
print(s.getsockname()[1])
s.close()
PYPORT
)
live_server="https://127.0.0.1:$live_port"
echo "== role: owner (a long-lived host with sync on, holding the worker; service not yet listening)"
CHENGYIN_LOOPBACK_SECRET="$CHENGYIN_LOOPBACK_SECRET" \
    "$work/sync-loopback" "$live" "$live_server" "$work/cert.pem" owner &
owner_pid=$!
for _ in $(seq 1 600); do
    if [[ -s "$live/sync.conf" ]]; then break; fi
    if ! kill -0 "$owner_pid" 2>/dev/null; then break; fi
    sleep 0.05
done
echo "== role: offline (the client asks for a round while the service is down)"
CHENGYIN_LOOPBACK_SECRET="$CHENGYIN_LOOPBACK_SECRET" \
    "$work/sync-loopback" "$live" "$live_server" "$work/cert.pem" offline

echo "== starting the service the owner is configured against, on port $live_port"
python3 tests/webdav_test_server.py \
    --root "$work/live-server" \
    --control "$live_control" \
    --cert "$work/cert.pem" \
    --key "$work/key.pem" \
    --port "$live_port" \
    --print-port "$work/live-port" \
    >"$work/live-server.out" 2>"$work/live-server.err" &
live_pid=$!
for _ in $(seq 1 200); do
    if [[ -s "$work/live-port" ]]; then break; fi
    if ! kill -0 "$live_pid" 2>/dev/null; then
        echo "the live fixture server exited:" >&2
        cat "$work/live-server.err" >&2
        exit 1
    fi
    sleep 0.05
done
echo "== role: online (the client asks again now that the service is up)"
CHENGYIN_LOOPBACK_SECRET="$CHENGYIN_LOOPBACK_SECRET" \
    "$work/sync-loopback" "$live" "$live_server" "$work/cert.pem" online
touch "$live/owner-done"
wait "$owner_pid"
if [[ -n "${live_pid:-}" ]] && kill -0 "$live_pid" 2>/dev/null; then
    kill "$live_pid" 2>/dev/null || true
    wait "$live_pid" 2>/dev/null || true
fi

echo "PASS: repeated default clears work, the first enable completes a real round, a separate"
echo "      process reports that round, an upgraded candidate directory clears and uploads, a"
echo "      status read leaves a re-learned word alone while the first round uploads it, a"
echo "      round never leaks to another directory or account, and a client's now is served by"
echo "      the live host through offline and online"
