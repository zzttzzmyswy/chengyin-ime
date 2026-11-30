#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
set -euo pipefail
cd "$(dirname "$0")/.."
# A stale or hand-edited release version must fail here rather than ship (R13).
python3 scripts/version.py --check
cargo fmt --all -- --check
cargo clippy --workspace --all-targets -- -D warnings
cargo test --workspace --locked
cargo build --release --workspace --locked
cc -std=c11 -Wall -Wextra -Werror -Iinclude tests/ffi_smoke.c \
    -Ltarget/release -lchengyin_ime -Wl,-rpath,"$PWD/target/release" -o target/ffi-smoke
target/ffi-smoke
c++ -std=c++17 -Wall -Wextra -Werror -Iinclude tests/learning_selection.cpp \
    -Ltarget/release -lchengyin_ime -Wl,-rpath,"$PWD/target/release" -o target/learning-selection
target/learning-selection
c++ -std=c++17 -Wall -Wextra -Werror -Iinclude tests/sync_merge_abi.cpp \
    -Ltarget/release -lchengyin_ime -Wl,-rpath,"$PWD/target/release" -o target/sync-merge-abi
target/sync-merge-abi
# The desktop WebDAV transport (stage 2). Its network-free half runs everywhere; the two-device
# exchange needs libcurl, python3 and openssl, and reports a skip (77) when one is missing.
if pkg-config --exists libcurl; then
    c++ -std=c++17 -Wall -Wextra -Werror -Iinclude -Iplatforms/common \
        tests/webdav_sync_unit.cpp \
        platforms/common/webdav_sync.cpp \
        platforms/common/webdav_crypto.cpp \
        platforms/common/webdav_curl.cpp \
        -Ltarget/release -lchengyin_ime -lcurl -Wl,-rpath,"$PWD/target/release" \
        -pthread -o target/webdav-sync-test
    target/webdav-sync-test
    # The host layer both desktops share (stage 2, MYS-3170): saved settings, the installation
    # identity, the session-wide worker election, parked per-account queues and the two clear
    # scopes. No network, no credential store, no personal data.
    c++ -std=c++17 -Wall -Wextra -Werror -UNDEBUG -Iinclude -Iplatforms/common \
        tests/sync_host_unit.cpp \
        platforms/common/sync_host.cpp \
        platforms/common/sync_settings.cpp \
        platforms/common/webdav_sync.cpp \
        platforms/common/webdav_crypto.cpp \
        platforms/common/webdav_curl.cpp \
        -Ltarget/release -lchengyin_ime -lcurl -Wl,-rpath,"$PWD/target/release" \
        -pthread -o target/sync-host-test
    target/sync-host-test
    bash tests/webdav_sync_e2e.sh
    # The cross-system half (stage 2, MYS-3170): the Windows and Fcitx roles exchange through one
    # isolated server and each reads the converged count back from its own profile.
    bash tests/sync_cross_system.sh
    # Repeated default clears, the first enable after them, and the cross-process round state, with
    # the real HTTPS transport and a status command that runs in its own process (MYS-3178).
    bash tests/sync_loopback.sh
else
    echo "libcurl development files are absent; skipping the desktop WebDAV sync tests" >&2
fi
target/release/chengyin --query nihao
target/release/chengyin --query "xi'an"
