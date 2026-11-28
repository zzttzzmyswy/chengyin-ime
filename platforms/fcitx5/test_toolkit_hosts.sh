#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Called inside a private Xvfb and session bus, after a real Debian package upgrade.
set -euo pipefail
work=$(mktemp -d)
export XDG_CONFIG_HOME="$work/config" XDG_DATA_HOME="$work/data" XDG_CACHE_HOME="$work/cache" XDG_RUNTIME_DIR="$work/run"
export GTK_IM_MODULE=fcitx QT_IM_MODULE=fcitx QT_QPA_PLATFORM=xcb GDK_BACKEND=x11
unset WAYLAND_DISPLAY
mkdir -p "$XDG_CONFIG_HOME/fcitx5" "$XDG_DATA_HOME" "$XDG_RUNTIME_DIR"
chmod 700 "$XDG_RUNTIME_DIR"
cat > "$XDG_CONFIG_HOME/fcitx5/profile" <<'PROFILE'
[Groups/0]
Name=Default
Default Layout=us
DefaultIM=chengyin

[Groups/0/Items/0]
Name=keyboard-us

[Groups/0/Items/1]
Name=chengyin

[GroupOrder]
0=Default
PROFILE
openbox >"$work/wm.log" 2>&1 &
wm=$!
fcitx5 -D --disable=all --enable=dbus,dbusfrontend,xcb,keyboard,chengyin >"$work/daemon.log" 2>&1 &
daemon=$!
editor=
cleanup() {
    status=$?
    if (( status != 0 )); then cat "$work"/{daemon,wm}.log >&2; fi
    if [[ -n "$editor" ]]; then kill "$editor" 2>/dev/null || true; fi
    kill "$daemon" "$wm" 2>/dev/null || true
    wait || true
    rm -rf "$work"
}
trap cleanup EXIT
for toolkit in GTK3 Qt5; do
    file="$work/$toolkit.txt"
    /usr/bin/python3 platforms/fcitx5/test_toolkit_editor.py "$toolkit" "$file" &
    editor=$!
    window=$(timeout 20 xdotool search --sync --onlyvisible --name "^Chengyin $toolkit editor$")
    xdotool windowactivate --sync "$window"
    for _ in {1..100}; do
        if fcitx5-remote -s chengyin && [[ $(fcitx5-remote -n) == chengyin ]]; then break; fi
        sleep 0.1
    done
    test "$(fcitx5-remote -n)" = chengyin
    xdotool type --clearmodifiers --delay 80 weixin
    xdotool key 1
    for _ in {1..100}; do
        if [[ -f "$file" && $(cat "$file") == 微信 ]]; then break; fi
        sleep 0.1
    done
    observed=$(cat "$file" 2>/dev/null || true)
    if [[ "$observed" != 微信 ]]; then
        echo "$toolkit committed '$observed', expected 微信" >&2
        exit 1
    fi
    echo "$toolkit accepted weixin and committed 微信 in the focused field"
    kill "$editor"
    wait "$editor" || true
    editor=
done
