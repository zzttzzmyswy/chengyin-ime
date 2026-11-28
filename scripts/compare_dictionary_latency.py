#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Compare two dictionaries on the same machine and authored input sequences."""
import argparse
import hashlib
import os
from pathlib import Path
import platform
import re
import statistics
import subprocess


def cpu_name():
    if os.name == "nt":
        import winreg
        with winreg.OpenKey(winreg.HKEY_LOCAL_MACHINE, r"HARDWARE\DESCRIPTION\System\CentralProcessor\0") as cpu:
            return winreg.QueryValueEx(cpu, "ProcessorNameString")[0].strip()
    cpuinfo = Path("/proc/cpuinfo")
    if cpuinfo.is_file():
        for line in cpuinfo.read_text().splitlines():
            if line.startswith("model name"):
                return line.split(":", 1)[1].strip()
    return platform.machine()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("baseline", type=Path)
    parser.add_argument("candidate", type=Path)
    parser.add_argument("--baseline-executable", type=Path,
                        help="prior core's latency_scenarios executable when both code and data change")
    args = parser.parse_args()
    inputs = {"baseline": args.baseline.resolve(), "candidate": args.candidate.resolve()}
    root = Path(__file__).resolve().parents[1]
    subprocess.run(["cargo", "build", "--release", "--locked", "-p", "chengyin-core", "--example",
                    "latency_scenarios"], cwd=root, check=True)
    target = Path(os.environ.get("CARGO_TARGET_DIR", "target"))
    binary = root / target / "release/examples" / ("latency_scenarios.exe" if os.name == "nt" else "latency_scenarios")
    binaries = {"baseline": (args.baseline_executable or binary).resolve(), "candidate": binary.resolve()}
    scenarios = ("target-correction", "target-daily")
    p99s = {name: {side: [] for side in inputs} for name in scenarios}
    print("CPU:", cpu_name(), "OS:", platform.platform())
    print("Core per-key processing and candidate annotations in incremental mode; excludes host, UI and file I/O.")
    print("Six correction inputs with all matching enabled; five daily inputs with default matching.")
    for side, path in inputs.items():
        print(side, "data", hashlib.sha256(path.read_bytes()).hexdigest(),
              "executable", hashlib.sha256(binaries[side].read_bytes()).hexdigest())
    for trial in range(3):
        for side in (("baseline", "candidate") if trial % 2 == 0 else ("candidate", "baseline")):
            env = {**os.environ, "CHENGYIN_BENCH_DICTIONARY": str(inputs[side]), "CHENGYIN_BENCH_ROUNDS": "75"}
            lines = subprocess.check_output([str(binaries[side]), *scenarios], cwd=root, env=env, text=True).splitlines()
            if len(lines) != len(scenarios):
                raise ValueError(f"Unexpected benchmark output: {lines}")
            for name, line in zip(scenarios, lines):
                if not line.startswith(name + ":"):
                    raise ValueError(line)
                print(trial + 1, side, line, flush=True)
                p99s[name][side].append(int(re.search(r"\bp99=(\d+)ns\b", line).group(1)))
    failed = False
    for name, values in p99s.items():
        old, new = values["baseline"], values["candidate"]
        ratio = statistics.median(new) / statistics.median(old)
        print(f"{name} median P99 change: {(ratio - 1) * 100:+.1f}%")
        if all(candidate > 1.10 * baseline for baseline, candidate in zip(old, new)):
            print(f"{name}: all three paired candidate P99s exceeded baseline by over 10%")
            failed = True
    return int(failed)


if __name__ == "__main__":
    raise SystemExit(main())
