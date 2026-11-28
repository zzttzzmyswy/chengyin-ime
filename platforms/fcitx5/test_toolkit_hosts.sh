#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Called inside a private Xvfb and session bus, after a real Debian package upgrade.
set -euo pipefail
backend=${1:-x11}
subscription=${2:-}
check_compounds=${CHENGYIN_TEST_COMPOUNDS:-0}
subscription_revision=0
if [[ -n "$subscription" ]]; then
    read -r _ _ subscription_revision _ < "$subscription/config/chengyin/dictionary-subscription/state"
    [[ "$subscription_revision" =~ ^[0-9]+$ ]]
    if (( subscription_revision >= 4 )); then check_compounds=1; fi
fi
case "$backend" in x11|wayland) ;; *) echo "usage: $0 [x11|wayland]" >&2; exit 2 ;; esac
work=$(mktemp -d "${RUNNER_TEMP:-${TMPDIR:-/tmp}}/chengyin-toolkit.XXXXXX")
export XDG_CONFIG_HOME="$work/config" XDG_DATA_HOME="$work/data" XDG_CACHE_HOME="$work/cache" XDG_RUNTIME_DIR="$work/run"
export GTK_IM_MODULE=fcitx QT_IM_MODULE=fcitx QT_QPA_PLATFORM=xcb GDK_BACKEND=x11
export LC_ALL=C.UTF-8
unset WAYLAND_DISPLAY
mkdir -p "$XDG_CONFIG_HOME/fcitx5" "$XDG_DATA_HOME" "$XDG_RUNTIME_DIR"
chmod 700 "$XDG_RUNTIME_DIR"
cat > "$work/profile" <<'PROFILE'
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
daemon=
editor=
monitor=
compositor=
cleanup() {
    status=$?
    set +e
    if (( status != 0 )); then
        echo "Toolkit failure evidence: $work" >&2
        xdotool getactivewindow getwindowname >&2
        xdotool getwindowfocus getwindowname >&2
        if [[ -n "$daemon" ]] && kill -0 "$daemon" 2>/dev/null; then
            fcitx5-remote -n >&2
            gdbus call --session --dest org.fcitx.Fcitx5 --object-path /controller \
                --method org.fcitx.Fcitx.Controller1.DebugInfo >&2
        fi
        for log in "$work"/*.log "$work"/*/*.log; do
            [[ -f "$log" ]] && { echo "--- $log" >&2; tail -100 "$log" >&2; }
        done
    fi
    if [[ -n "$monitor" ]]; then kill "$monitor" 2>/dev/null || true; fi
    if [[ -n "$editor" ]]; then kill "$editor" 2>/dev/null || true; fi
    if [[ -n "$daemon" ]]; then kill "$daemon" 2>/dev/null || true; fi
    if [[ -n "$compositor" ]]; then kill "$compositor" 2>/dev/null || true; fi
    kill "$wm" 2>/dev/null || true
    wait || true
    if (( status == 0 )); then rm -rf "$work"; fi
}
trap cleanup EXIT
if [[ "$backend" == wayland ]]; then
    # The outer X display receives XTEST events. Weston forwards those over
    # its Wayland seat to the real client running inside its kiosk shell.
    export WAYLAND_DISPLAY=chengyin-test-wayland
    weston --backend=x11-backend.so --shell=kiosk-shell.so --socket="$WAYLAND_DISPLAY" \
        --width=640 --height=480 --renderer=pixman --no-config --idle-time=0 >"$work/weston.log" 2>&1 &
    compositor=$!
    # Weston's X11 backend reports the host window it actually created; its
    # localized title and WM_CLASS vary across compositor releases.
    window=
    for _ in {1..100}; do
        window=$(sed -nE 's/.*x11 output [0-9]+x[0-9]+, window id ([0-9]+).*/\1/p' "$work/weston.log")
        if [[ -n "$window" ]]; then break; fi
        kill -0 "$compositor" || exit 1
        sleep 0.1
    done
    [[ "$window" =~ ^[0-9]+$ ]]
    timeout 10 xdotool windowmap --sync "$window" windowfocus --sync "$window"
    export GDK_BACKEND=wayland QT_QPA_PLATFORM=wayland
fi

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
    # Each toolkit is the first client of a newly started daemon, with a
    # separate configuration, vocabulary load and empty learning file.
    export XDG_CONFIG_HOME="$dir/config" XDG_DATA_HOME="$dir/data" XDG_CACHE_HOME="$dir/cache"
    mkdir -p "$XDG_CONFIG_HOME/fcitx5" "$XDG_DATA_HOME"
    if [[ -n "$subscription" ]]; then
        mkdir -p "$XDG_CACHE_HOME" "$XDG_DATA_HOME/fcitx5"
        cp -R "$subscription/config/chengyin" "$XDG_CONFIG_HOME/"
        cp -R "$subscription/cache/chengyin" "$XDG_CACHE_HOME/"
        cp -R "$subscription/config/fcitx5/conf" "$XDG_CONFIG_HOME/fcitx5/"
        cp -R "$subscription/data/fcitx5/chengyin" "$XDG_DATA_HOME/fcitx5/"
    fi
    cp "$work/profile" "$XDG_CONFIG_HOME/fcitx5/profile"
    fcitx5 -D --disable=all --enable=dbus,dbusfrontend,xcb,keyboard,chengyin >"$dir/daemon.log" 2>&1 &
    daemon=$!
    gdbus wait --session --timeout 10 org.fcitx.Fcitx5
    dbus-monitor --session "interface='org.fcitx.Fcitx.InputContext1'" >"$dir/bus.log" 2>&1 &
    monitor=$!
    /usr/bin/python3 platforms/fcitx5/test_toolkit_editor.py "$toolkit" "$dir" "$backend" >"$dir/editor.log" 2>&1 &
    editor=$!
    if [[ "$backend" == x11 ]]; then
        window=$(timeout 20 xdotool search --sync --onlyvisible --name "^Chengyin $toolkit editor$")
        timeout 10 xdotool windowactivate --sync "$window"
        xdotool mousemove --window "$window" 30 12 click 1
    fi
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
    # The very first composition after activating the packaged addon must
    # already use its full dictionary. A temporary demo result fails here.
    xdotool key --delay 60 w e i x i n
    wait_field preedit weixin
    wait_field text ''
    xdotool key space
    wait_field text 微信
    wait_field preedit ''
    grep -F "$toolkit backend " "$dir/editor.log"
    echo "$toolkit ($backend) accepted a raw key, displayed preedit weixin and committed 微信 in its first composition"
    if [[ -n "$subscription" ]]; then
        # preview38 loads its bundled dictionary synchronously and the subscription
        # on a worker. It exposes no ready signal for the second dictionary.
        for attempt in 1 2 3; do
            xdotool key Escape ctrl+a BackSpace
            wait_field text ''
            xdotool key --delay 60 t o u p i n g
            wait_field preedit touping
            xdotool key space
            wait_field preedit ''
            if wait_field text 投屏; then break; fi
            if (( attempt == 3 )); then exit 1; fi
        done
        echo "$toolkit ($backend) committed 投屏 with the subscribed dictionary in public preview38"
        xdotool key --delay 60 l a n j i n g b e n
        wait_field preedit lanjingben
        xdotool key space
        wait_field text 投屏蓝鲸本
        wait_field preedit ''
    fi
    if [[ "$check_compounds" == 1 ]]; then
        xdotool key Escape ctrl+a BackSpace
        wait_field text ''
        xdotool type --delay 60 genggaishouhuodizhi
        wait_field preedit genggaishouhuodizhi
        xdotool key 2
        wait_field preedit 更改shouhuodizhi
        wait_field text ''
        xdotool key 1
        wait_field text 更改收货地址
        wait_field preedit ''
        echo "$toolkit ($backend) selected 更改 mid-composition and committed 更改收货地址"
    fi
    if [[ "${CHENGYIN_TEST_CONTEXT:-0}" == 1 ]]; then
        xdotool key Escape ctrl+a BackSpace
        wait_field text ''
        xdotool type --delay 60 danduqingxi
        wait_field preedit danduqingxi
        xdotool key 1
        wait_field text 单独清洗
        wait_field preedit ''
        echo "$toolkit ($backend) committed 单独清洗 from continuous pinyin"
    fi
    if [[ "${CHENGYIN_TEST_CONTEXT:-0}" == 1 ]] || (( subscription_revision >= 5 )); then
        xdotool key Escape ctrl+a BackSpace
        wait_field text ''
        xdotool type --delay 60 huanshuriqi
        wait_field preedit huanshuriqi
        xdotool key 2
        wait_field preedit 还书riqi
        xdotool key 1
        wait_field text 还书日期
        wait_field preedit ''
        echo "$toolkit ($backend) selected 还书 and committed 还书日期 after rematching riqi"
    fi
    kill "$editor"
    wait "$editor" || true
    editor=
    kill "$monitor"
    wait "$monitor" || true
    monitor=
    grep -F 'Chengyin packaged dictionary ready:' "$dir/daemon.log"
    fcitx5-remote -e
    wait "$daemon"
    daemon=
    if [[ -n "$subscription" ]]; then
        cmp "$subscription/data/fcitx5/chengyin/profile.bin" "$XDG_DATA_HOME/fcitx5/chengyin/profile.bin"
        cmp "$subscription/config/fcitx5/conf/chengyin.conf" "$XDG_CONFIG_HOME/fcitx5/conf/chengyin.conf"
    fi
done
