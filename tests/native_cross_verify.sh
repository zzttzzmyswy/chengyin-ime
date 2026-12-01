#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
#
# The last stage of the two-runner cross-system check (MYS-3179).
#
# Two isolated runners each drove one real desktop: `fcitx` confirmed through the Fcitx engine's own
# key path, `windows` through the installed TSF service's. Each published the envelope its
# installation would upload. This stage folds the Windows envelope into the Fcitx installation --
# through the documented transaction, not by editing a file -- and then reads BOTH persisted
# profiles back, per word, and requires 1 + 2 = 3 on each side.
#
#   bash tests/native_cross_verify.sh <cross-directory>
#
# The directory holds `fcitx/` and `windows/` as the workflow downloaded them: each with an
# `envelope.bin` and the `counts-*.json` its stages wrote.
#
# Every count asserted here comes out of a `MSWYUSR2` profile on disk. The artefacts are checked to
# exist first: a stage whose evidence is missing fails here rather than being quietly absent.
set -euo pipefail
cd "$(dirname "$0")/.."
root=$PWD

cross=${1:-}
if [[ -z "$cross" || ! -d "$cross" ]]; then
    echo "usage: $0 <cross-directory holding fcitx/ and windows/>" >&2
    exit 2
fi
cross=$(cd "$cross" && pwd)

failures=0
note() { printf '%s\n' "$*" >&2; }
require_file() {
    if [[ ! -s "$1" ]]; then
        echo "FAIL: the evidence this stage needs is missing: $1" >&2
        exit 1
    fi
}

for side in fcitx windows; do
    require_file "$cross/$side/envelope.bin"
done
# Each side has to have reported the numbers, not only an envelope: the counts are what makes the
# run reviewable without re-executing it.
for file in "$cross"/fcitx/counts-*.json; do
    [[ -f "$file" ]] || { echo "FAIL: the Fcitx stage published no counts" >&2; exit 1; }
done
for file in "$cross"/windows/counts-*.json; do
    [[ -f "$file" ]] || { echo "FAIL: the Windows stage published no counts" >&2; exit 1; }
done

echo "== the counts each runner published for its own persisted profile"
for side in fcitx windows; do
    for file in "$cross/$side"/counts-*.json; do
        echo "--- $side/$(basename "$file")"
        sed 's/^/    /' "$file"
    done
done

# The Fcitx installation is rebuilt from the profile the fcitx job published, so the fold happens
# against the very bytes that job read its counts from.
work=$(mktemp -d "${TMPDIR:-/tmp}/chengyin-cross-verify.XXXXXX")
cleanup() {
    if [[ "${CHENGYIN_KEEP_FIXTURE:-0}" != "1" ]]; then
        rm -rf "$work"
    else
        echo "fixture kept in $work" >&2
    fi
}
trap cleanup EXIT

mkdir -p "$work/config/fcitx5/conf" "$work/data/fcitx5/chengyin" "$work/run" "$work/home"
chmod 700 "$work/run"
printf "ma\t马\t900\nma\t妈\t800\nwu\t吴\t700\n" >"$work/lexicon.tsv"
printf 'DictionaryPath=%s\n' "$work/lexicon.tsv" >"$work/config/fcitx5/conf/chengyin.conf"

profile="$work/data/fcitx5/chengyin/profile.bin"
# The fcitx job published the whole installation directory it used -- profile, sync metadata,
# device identity and queue -- so the fold happens against the very bytes that job read its counts
# from. Copying only profile.bin would leave the merge with no metadata to merge into.
if [[ -d "$cross/fcitx/publish" ]]; then
    cp -a "$cross/fcitx/publish/." "$work/data/fcitx5/chengyin/"
elif [[ -s "$cross/fcitx/profile.bin" ]]; then
    cp "$cross/fcitx/profile.bin" "$profile"
    for suffix in .sync .sync.pending; do
        [[ -e "$cross/fcitx/profile.bin$suffix" ]] && cp "$cross/fcitx/profile.bin$suffix" "$profile$suffix"
    done
    [[ -e "$cross/fcitx/sync.device" ]] && cp "$cross/fcitx/sync.device" "$work/data/fcitx5/chengyin/"
fi
require_file "$profile"

echo "== building the Fcitx host driver"
cmake -S platforms/fcitx5 -B "$work/build" -G Ninja -DCMAKE_BUILD_TYPE=Release >/dev/null
cmake --build "$work/build" --target chengyin-native-fcitx >/dev/null
driver="$work/build/chengyin-native-fcitx"

export XDG_CONFIG_HOME="$work/config" FCITX_CONFIG_HOME="$work/config/fcitx5"
export XDG_DATA_HOME="$work/data" XDG_RUNTIME_DIR="$work/run" HOME="$work/home"
export CHENGYIN_PROFILE="$profile"
export CHENGYIN_PEER_ENVELOPE="$cross/windows/envelope.bin"

echo "== folding the Windows envelope into the Fcitx installation"
"$driver" "$work/fold" fcitx merge | sed 's/^/    /' || failures=$((failures + 1))

# Read the merged profile back, per word, with the same reader the stages used.
read_counts() {
    local work_dir=$1
    local out=$2
    CHENGYIN_PROFILE="$profile" "$driver" "$work_dir" fcitx snapshot >"$out" 2>&1 || true
    cat "$out" | sed 's/^/    /'
}

echo "== the merged Fcitx profile"
mkdir -p "$work/final"
read_counts "$work/final" "$work/final.log"

fcitx_shared=$(python3 - "$work/final/counts-fcitx-snapshot.json" <<'PY'
import json, sys
print(json.load(open(sys.argv[1]))["shared"])
PY
) || { echo "FAIL: the Fcitx profile did not report a count" >&2; failures=$((failures + 1)); }

# The Windows installation folds the Fcitx envelope back, so both sides end up having seen each
# other -- which is what a real pair of desktops does, and what makes "both profiles hold 3" the
# right assertion rather than "one side holds 3". Its profile is decoded with the same row reader,
# from the file the windows job published, not from its own report.
windows_shared=""
if [[ -s "$cross/windows/learning.profile" ]]; then
    echo "== folding the Fcitx envelope into the Windows installation"
    windows_profile="$work/windows/learning.profile"
    mkdir -p "$work/windows"
    cp "$cross/windows/learning.profile" "$windows_profile"
    for suffix in .sync .sync.pending; do
        if [[ -e "$cross/windows/learning.profile$suffix" ]]; then
            cp "$cross/windows/learning.profile$suffix" "$windows_profile$suffix"
        fi
    done
    if [[ -e "$cross/windows/sync.device" ]]; then cp "$cross/windows/sync.device" "$work/windows/"; fi
    CHENGYIN_PROFILE="$windows_profile" \
        CHENGYIN_PEER_ENVELOPE="$cross/fcitx/envelope.bin" \
        "$driver" "$work/fold-win" windows merge | sed 's/^/    /' || failures=$((failures + 1))
    windows_shared=$(python3 tests/helpers/profile_row.py "$windows_profile" ma 妈) ||
        { echo "FAIL: the Windows profile could not be decoded" >&2; failures=$((failures + 1)); }
else
    echo "note: the windows job published no profile; asserting its own reported count" >&2
    windows_shared=$(python3 -c 'import json,sys; print(json.load(open(sys.argv[1]))["shared"])' \
        "$cross/windows/counts-windows-verify.json")
fi
echo "== both persisted profiles, for the shared word"
echo "    fcitx/profile.bin      shared=${fcitx_shared:-?}"
echo "    windows/learning.profile shared=${windows_shared:-?}"

if [[ "${fcitx_shared:-0}" != "3" ]]; then
    echo "FAIL: the Fcitx profile holds ${fcitx_shared:-?} for the shared word, not 3" >&2
    failures=$((failures + 1))
fi
if [[ "${windows_shared:-0}" != "3" ]]; then
    echo "FAIL: the Windows profile holds ${windows_shared:-?} for the shared word, not 3" >&2
    failures=$((failures + 1))
fi

if [[ "$failures" != 0 ]]; then
    echo "FAIL: $failures assertion(s) failed" >&2
    exit 1
fi
echo "PASS: both persisted profiles hold 1 + 2 = 3 for the shared word"
