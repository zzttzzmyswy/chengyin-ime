#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
#
# The Windows role of the native cross-system check (stage 2, MYS-3179).
#
# Called by `tests/native_sync_check.sh --windows`, which has already started the isolated HTTPS
# server and exported CHENGYIN_CROSS_{SERVER,USER,SECRET} and CHENGYIN_TEST_CA. This script only
# decides HOW to run the Windows binary:
#
#   * on a Windows host (a GitHub Windows runner), the built `windows_native_sync.exe` runs
#     directly and the throwaway CA is installed into and removed from the machine root store --
#     the same thing `tests/webdav_winhttp_tls.py` does for the WinHTTP trust check;
#   * on Linux, the same binary runs under Wine inside a dedicated, throwaway WINEPREFIX, and the
#     CA is installed into that prefix's root store through crypt32. The prefix IS the isolation:
#     nothing in the caller's own Wine environment is read or written.
#
# Both paths run the REAL chengyin_tsf.dll: the check is about the TSF service's own commit, its
# learning writer and its sync host, not about a stand-in for them.
set -euo pipefail
cd "$(dirname "$0")/.."

work=${1:-}
if [[ -z "$work" || ! -d "$work" ]]; then
    echo "usage: $0 <work-directory from native_sync_check.sh>" >&2
    exit 2
fi
: "${CHENGYIN_CROSS_SERVER:?the driver script must export the fixture server}"
: "${CHENGYIN_CROSS_USER:?}"
: "${CHENGYIN_CROSS_SECRET:?}"
: "${CHENGYIN_TEST_CA:?}"
shift

# Where the Windows build is. `CHENGYIN_WINDOWS_BUILD` points at a CMake build tree; its Release
# subdirectory is tried too, because that is where Build.ps1's MSVC generator puts the binaries.
build=${CHENGYIN_WINDOWS_BUILD:-build/windows-msvc}
find_in_build() {
    local name=$1
    for candidate in "$build/$name" "$build/Release/$name"; do
        [[ -f "$candidate" ]] && { printf '%s\n' "$candidate"; return 0; }
    done
    return 1
}
dll=${CHENGYIN_TSF_DLL:-$(find_in_build chengyin_tsf.dll || true)}
driver=${CHENGYIN_WINDOWS_DRIVER:-$(find_in_build windows_native_sync.exe || true)}
[[ -n "$dll" && -f "$dll" ]] || {
    echo "SKIP: no chengyin_tsf.dll; set CHENGYIN_WINDOWS_BUILD or CHENGYIN_TSF_DLL" >&2
    exit 77
}
[[ -n "$driver" && -f "$driver" ]] || {
    echo "SKIP: no windows_native_sync.exe in $build; build the windows_native_sync target" >&2
    exit 77
}

failures=0
# The steps are the caller's: both sides run their confirmations and their exchanges before
# either reads its profile back, so the two phases are separate invocations of this script.
steps=("$@")
if ((${#steps[@]} == 0)); then steps=(introduce learn exchange exchange verify); fi

if [[ "$(uname -s)" == MINGW* || "$(uname -s)" == MSYS* || "$(uname -s)" == CYGWIN* ]]; then
    echo "== Windows role: native host, Credential Manager, machine root store"
    der="$work/fixture-ca.cer"
    openssl x509 -in "$CHENGYIN_TEST_CA" -outform DER -out "$der"
    thumbprint=$(openssl x509 -in "$CHENGYIN_TEST_CA" -noout -fingerprint -sha1 | sed 's/^.*=//; s/://g')
    certutil -f -addstore Root "$der" >/dev/null
    for step in "${steps[@]}"; do
        echo "--- windows $step"
        CHENGYIN_NATIVE_HOME="$work/windows-home" CHENGYIN_TSF_DLL="$dll" \
            "$driver" "$work/windows" windows "$step" || failures=$((failures + 1))
    done
    certutil -delstore Root "$thumbprint" >/dev/null 2>&1 || true
    exit "$((failures == 0 ? 0 : 1))"
fi

for tool in wine wineboot Xvfb x86_64-w64-mingw32-g++ openssl; do
    command -v "$tool" >/dev/null 2>&1 || {
        echo "SKIP: $tool is required for the Windows role on Linux" >&2
        exit 77
    }
done

# Every path Wine sees is computed BEFORE the prefix is switched: `winepath` reflects the prefix in
# effect, and a path mapped through the caller's own prefix would not exist in the throwaway one.
win_path() { winepath -w "$1" | tr -d '\r'; }
trust_windows=$(win_path "$work/trust_ca.exe")
ca_windows=$(win_path "$CHENGYIN_TEST_CA")
dll_windows=$(win_path "$dll")
driver_windows=$(win_path "$driver")
home_windows=$(win_path "$work/windows-home")
work_windows=$(win_path "$work/windows")

echo "== Windows role: throwaway Wine prefix, Credential Manager, prefix root store"
export WINEPREFIX="$work/wine-prefix"
export WINEDEBUG=-all
export WINEDLLOVERRIDES="mscoree,mshtml="
mkdir -p "$WINEPREFIX"

# One X server for the whole role, started before the prefix and stopped with it. `xvfb-run` per
# command would give each step its own display while `wineserver` keeps running against the first
# one, and the second step's window creation then fails.
display_number=90
while [[ -e "/tmp/.X11-unix/X$display_number" ]]; do display_number=$((display_number + 1)); done
export DISPLAY=":$display_number"
Xvfb "$DISPLAY" -screen 0 1024x768x24 >"$work/xvfb.log" 2>&1 &
xvfb_pid=$!
stop_xvfb() {
    if [[ -n "${xvfb_pid:-}" ]] && kill -0 "$xvfb_pid" 2>/dev/null; then
        kill "$xvfb_pid" 2>/dev/null || true
        wait "$xvfb_pid" 2>/dev/null || true
    fi
}
trap stop_xvfb EXIT
for _ in $(seq 1 100); do
    [[ -e "/tmp/.X11-unix/X$display_number" ]] && break
    sleep 0.05
done

# A fresh prefix per run: no installed input method, no user profile, no credential of anyone's,
# and a root store this script is free to modify.
wineboot -i >/dev/null 2>&1 || true
# The Fcitx role may have written its counters here already; its profile is its own file and this
# side must start from an empty one when the caller asked it to.
for step in "${steps[@]}"; do
    if [[ "$step" == "introduce" ]]; then
        rm -f "$work"/counts-windows-*.json
        rm -rf "$work/windows-home" "$work/windows"
        break
    fi
done

trust="$work/trust_ca.exe"
# Statically linked: a Wine prefix has no MinGW runtime DLLs, and this helper must not depend on
# anything being installed in it.
x86_64-w64-mingw32-g++ -std=c++17 -O2 -Wall -Wextra -Werror -static \
    tests/helpers/trust_ca.cpp -o "$trust" -lcrypt32
# WinHTTP always uses the Windows certificate store, so the throwaway certificate is installed
# there instead of being injected: the same step the Windows trust check does on a real runner,
# scoped here to a disposable prefix.
wine "$trust_windows" "$ca_windows"

# The TSF profile this check activates has to exist for the process to activate it, and that is
# what an installation does. In a throwaway prefix it touches nothing else. An earlier run in the
# same prefix may have registered a different build path, and `registerService` refuses to
# overwrite a path it did not write, so any old registration is removed first -- the same order the
# installer uses for an upgrade.
wine regsvr32 /s /u "$dll_windows" >/dev/null 2>&1 || true
if ! wine regsvr32 /s "$dll_windows" >/dev/null 2>&1; then
    echo "the throwaway prefix refused the TSF registration; activation cannot be checked" >&2
    exit 1
fi

mkdir -p "$work/windows-home" "$work/windows"

# Can this host's WinHTTP actually validate the fixture's certificate? Some Wine builds do not
# consult the root store for WinHTTP at all, and every round would then report `transient` for a
# reason that has nothing to do with the code under test. Asking once, up front, is what lets the
# transcript say "this runner cannot do TLS" instead of turning it into a false failure -- or, worse,
# into a pass by skipping the assertion silently.
probe="$(CHENGYIN_NATIVE_HOME="$home_windows" CHENGYIN_TSF_DLL="$dll_windows" \
    wine "$driver_windows" "$work_windows" windows probe 2>&1 | tr -d '\r')"
printf '%s\n' "$probe" | sed 's/^/    /'
if ! grep -q 'probe reachable=1' <<<"$probe"; then
    echo "SKIP: this host's HTTPS transport cannot validate the fixture certificate" >&2
    echo "    (Wine's WinHTTP does not use the imported root store; the real Windows runner does)" >&2
    exit 77
fi

for step in "${steps[@]}"; do
    echo "--- windows $step"
    CHENGYIN_NATIVE_HOME="$home_windows" CHENGYIN_TSF_DLL="$dll_windows" \
        wine "$driver_windows" "$work_windows" windows "$step" \
        || failures=$((failures + 1))
done
exit "$((failures == 0 ? 0 : 1))"
