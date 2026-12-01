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
for side, host, phase, count in [
    ("fcitx", "fcitx5-engine", "introduce", 0), ("fcitx", "fcitx5-engine", "learn", 2),
    ("fcitx", "fcitx5-engine", "offline", 2), ("fcitx", "fcitx5-engine", "reconnect", 2),
    ("windows", "windows-tsf", "introduce", 0), ("windows", "windows-tsf", "learn", 1),
    ("windows", "windows-tsf", "exchange", 3), ("final", "fcitx5-engine", "verify", 3),
]:
    role = "windows" if side == "windows" else "fcitx"
    path = cross / side / f"counts-{role}-{phase}.json"
    data = json.loads(path.read_bytes())
    assert (data["commit"], data["host"], data["phase"], data["shared"]) == (commit, host, phase, count), path
for name, count in [("fcitx/learn.profile", 2), ("windows/learn.profile", 1),
                    ("windows/exchange.profile", 3), ("final/final.profile", 3),
                    ("windows/offline.profile", 4), ("windows/reconnect.profile", 4),
                    ("windows/clear-offline.profile", 0), ("windows/clear-upload.profile", 0),
                    ("windows/relearn.profile", 1), ("windows/local-clear.profile", 0),
                    ("final/clear-upload.profile", 0), ("final/relearn.profile", 1)]:
    actual = frequency(cross / name, "weixin", "微信")
    assert actual == count, (name, actual, count)
for stage, expected in [("fcitx/empty", [0]), ("fcitx/remote", [2]), ("windows/learn", [0,1]),
                        ("windows/remote", [2,3]), ("final/remote", [3,3]), ("final/clear-upload", [0,0]),
                        ("final/relearn", [1,1])]:
    actual = sorted(exported_hits(p) for p in (cross / stage).rglob("*.sync"))
    assert actual == expected, (stage, actual, expected)
assert frequency(cross / "final/final.profile", "wu", "吴") == 3
assert frequency(cross / "windows/exchange.profile", "ni", "你") == 1
assert frequency(cross / "final/final.profile", "ni", "你") == 1
print("Windows 1, Fcitx 2; both persisted profiles and both remote exports hold 3")
PY
