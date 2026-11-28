#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Called inside a private Xvfb and session bus, after a real Debian package upgrade.
set -euo pipefail
work=$(mktemp -d "${RUNNER_TEMP:-${TMPDIR:-/tmp}}/chengyin-toolkit.XXXXXX")
export XDG_CONFIG_HOME="$work/config" XDG_DATA_HOME="$work/data" XDG_CACHE_HOME="$work/cache" XDG_RUNTIME_DIR="$work/run"
export GTK_IM_MODULE=fcitx QT_IM_MODULE=fcitx QT_QPA_PLATFORM=xcb GDK_BACKEND=x11
export LC_ALL=C.UTF-8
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
monitor=
cleanup() {
    status=$?
    set +e
    if (( status != 0 )); then
        echo "Toolkit failure evidence: $work" >&2
        xdotool getactivewindow getwindowname >&2
        xdotool getwindowfocus getwindowname >&2
        fcitx5-remote -n >&2
        gdbus call --session --dest org.fcitx.Fcitx5 --object-path /controller \
            --method org.fcitx.Fcitx.Controller1.DebugInfo >&2
        for log in "$work"/*.log "$work"/*/*.log; do
            [[ -f "$log" ]] && { echo "--- $log" >&2; tail -100 "$log" >&2; }
        done
    fi
    if [[ -n "$monitor" ]]; then kill "$monitor" 2>/dev/null || true; fi
    if [[ -n "$editor" ]]; then kill "$editor" 2>/dev/null || true; fi
    kill "$daemon" "$wm" 2>/dev/null || true
    wait || true
    if (( status == 0 )); then rm -rf "$work"; fi
}
trap cleanup EXIT
gdbus wait --session --timeout 10 org.fcitx.Fcitx5

wait_field() {
    local field=$1 expected=$2
    for _ in {1..70}; do
        if [[ -f "$dir/$field" && $(< "$dir/$field") == "$expected" ]]; then return 0; fi
        kill -0 "$editor" || return 1
        sleep 0.1
    done
    echo "$toolkit expected $field '$expected', observed '$(cat "$dir/$field" 2>/dev/null || true)'" >&2
    return 1
}

for toolkit in GTK3 Qt5; do
    dir="$work/$toolkit"
    mkdir "$dir"
    dbus-monitor --session "interface='org.fcitx.Fcitx.InputContext1'" >"$dir/bus.log" 2>&1 &
    monitor=$!
    /usr/bin/python3 platforms/fcitx5/test_toolkit_editor.py "$toolkit" "$dir" >"$dir/editor.log" 2>&1 &
    editor=$!
    window=$(timeout 20 xdotool search --sync --onlyvisible --name "^Chengyin $toolkit editor$")
    timeout 10 xdotool windowactivate --sync "$window"
    xdotool mousemove --window "$window" 30 12 click 1
    wait_field focus in
    # A visible, focused widget can still be waiting for its D-Bus IM context.
    # Switching the daemon at that point can address its fallback context.
    for _ in {1..70}; do
        if grep -q 'member=FocusIn' "$dir/bus.log"; then break; fi
        sleep 0.1
    done
    grep -q 'member=FocusIn' "$dir/bus.log" || { echo "$toolkit has no focused Fcitx client" >&2; exit 1; }

    # This literal edit exercises X focus, raw keys and the toolkit's fallback
    # path before the IM test. Clear it through the same real keyboard.
    fcitx5-remote -c
    xdotool key x
    wait_field text x
    xdotool key BackSpace
    wait_field text ''
    fcitx5-remote -s chengyin
    fcitx5-remote -o
    test "$(fcitx5-remote -n)" = chengyin
    # The addon starts with its embedded demo while the packaged dictionary
    # loads on a worker. A composition already started on the demo can select
    # only a prefix. Cancel that unfinished attempt before retrying on the
    # loaded dictionary. A wrong committed value is always a test failure.
    for attempt in {1..8}; do
        xdotool key --delay 60 w e i x i n
        wait_field preedit weixin
        wait_field text ''
        xdotool key space
        for _ in {1..40}; do
            if [[ -s "$dir/text" || $(< "$dir/preedit") != weixin ]]; then break; fi
            sleep 0.05
        done
        if [[ -s "$dir/text" ]]; then break; fi
        partial=$(< "$dir/preedit")
        if [[ -z "$partial" || "$partial" == weixin ]]; then break; fi
        echo "$toolkit attempt $attempt selected a prefix '$partial' while loading" >&2
        xdotool key Escape
        wait_field preedit ''
        wait_field text ''
    done
    wait_field text 微信
    wait_field preedit ''
    echo "$toolkit accepted a raw key, displayed preedit weixin and committed 微信 in the focused editor"
    kill "$editor"
    wait "$editor" || true
    editor=
    kill "$monitor"
    wait "$monitor" || true
    monitor=
done
