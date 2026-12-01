#!/usr/bin/env bash
# Restore Fcitx and the loopback DAV store, then verify both runners' persisted output.
set -euo pipefail
cross=$(realpath "${1:?missing stage directory}")
export CHENGYIN_FCITX_STAGE="$cross/fcitx" CHENGYIN_PEER_STAGE="$cross/windows"
export CHENGYIN_PUBLISH_DIR="$cross/final"
bash tests/native_sync_check.sh --required --handoff --platform=verify
PYTHONPATH=tests/helpers python3 - "$cross" <<'PY'
import json
from pathlib import Path
import subprocess
import sys
from native_evidence import exported_hits
from profile_row import frequency

cross = Path(sys.argv[1])
commit = subprocess.check_output(["git", "rev-parse", "HEAD"], text=True).strip()
def check_record(side, phase, count):
    role = "windows" if side == "windows" else "fcitx"
    host = "windows-tsf" if role == "windows" else "fcitx5-engine"
    path = cross / side / f"counts-{role}-{phase}.json"
    record = json.loads(path.read_bytes())
    assert (record["commit"], record["host"], record["phase"], record["shared"]) == (commit, host, phase, count), path
    return record


def check_exports(directory, expected, key="weixin", text="微信"):
    actual = sorted(exported_hits(p, key, text) for p in directory.rglob("*.sync"))
    assert actual == sorted(expected), (directory, actual, expected)


for stage, disk, server, committed in [
    ("introduce", 0, [0,0], None), ("learn", 1, [0,1], "微信"),
    ("exchange", 3, [2,3], "你"), ("offline", 4, [2,3], "微信"),
    ("reconnect", 4, [2,4], None), ("clear-offline", 0, [2,4], None),
    ("clear-upload", 0, [2,0], None), ("relearn", 1, [2,1], "微信"),
    ("local-clear", 0, [2,1], None),
]:
    record = check_record("windows", stage, disk)
    if committed:
        assert (record["control"], record["route"], record["committed"]) == ("Edit", "SendInput", committed)
    directory = cross / "windows" / ("remote" if stage == "exchange" else stage)
    check_exports(directory, server)
    assert frequency(cross / "windows" / (stage + ".profile"), "weixin", "微信") == disk

for phase, count in [("introduce", 0), ("learn", 2), ("exchange", 2), ("offline", 2), ("reconnect", 2)]:
    check_record("fcitx", phase, count)
for phase, disk, uploaded in [("learn",1,1), ("offline",2,1), ("reconnect",2,2)]:
    profile = cross / "fcitx" / (phase + ".profile")
    assert frequency(profile, "wu", "吴") == disk
    assert frequency(profile, "weixin", "微信") == 2
    check_exports(cross / "fcitx" / ("remote" if phase == "reconnect" else phase), [uploaded], "wu", "吴")
check_exports(cross / "fcitx/empty", [0])
check_exports(cross / "fcitx/remote", [2])
check_record("final", "verify", 3)
for stage, count in [("final", 3), ("clear-upload", 0), ("relearn", 1)]:
    assert frequency(cross / "final" / (stage + ".profile"), "weixin", "微信") == count
    check_exports(cross / "final" / ("remote" if stage == "final" else stage), [count,count])
def files(directory):
    return {p.relative_to(directory): p.read_bytes() for p in directory.rglob("*.sync")}

assert files(cross / "windows/relearn") == files(cross / "windows/local-clear"), "device-only clear altered DAV"
assert files(cross / "fcitx/learn") == files(cross / "fcitx/offline"), "offline selection altered DAV"
assert frequency(cross / "final/final.profile", "wu", "吴") == 3
assert frequency(cross / "windows/exchange.profile", "ni", "你") == 1
assert frequency(cross / "final/final.profile", "ni", "你") == 1
print("Windows 1, Fcitx 2; both persisted profiles and both remote exports hold 3")
PY
