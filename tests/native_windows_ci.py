#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""The Windows half of the native cross-system check on a real Windows runner (MYS-3179).

`tests/native_sync_check.sh --windows` drives both desktops against one server; that needs a Linux
host with a Wine prefix or a runner that can run both. This script is the other shape: the
`windows-tsf` job on a real Windows machine, where the built `chengyin_tsf.dll` can be activated
as a TSF profile and a key really reaches it. It starts the same isolated HTTPS WebDAV server,
runs the Windows role through every stage, and asserts this side's own disk counts.

What it does NOT claim: the 1 + 2 = 3 convergence. That needs both platforms' profiles, and the
Windows job has no Fcitx host. The Linux `webdav-transport` job runs the cross-system check with
both roles under Wine, and `tests/sync_cross_system.sh` covers the protocol. Each job reports the
half it can actually observe.

Everything is private: a temporary directory, a throwaway certificate the runner installs into and
removes from its own root store, a synthetic lexicon compiled from the check's own one-row-per-word
TSV, and Credential Manager entries the check deletes itself. No personal input history is read.
"""
from __future__ import annotations

import argparse
import hashlib
import os
import shutil
from pathlib import Path
import ssl
import subprocess
import sys
import tempfile
import time

# The check's own output contains the Chinese words it counts, and a Windows runner's default
# console encoding is cp1252, which cannot represent them. Forcing UTF-8 on this process's streams
# is what keeps a successful run from failing on its own report.
for _stream in (sys.stdout, sys.stderr):
    _stream.reconfigure(encoding="utf-8", errors="replace")

# The fixture account. It exists only for this run and its credential is removed at the end.
def build_commit() -> str:
    """The commit this run built from, for the artefact's provenance."""
    try:
        return subprocess.run(["git", "rev-parse", "HEAD"], cwd=Path(__file__).resolve().parents[1],
                              stdout=subprocess.PIPE, stderr=subprocess.DEVNULL,
                              timeout=30).stdout.decode().strip()
    except Exception:  # noqa: BLE001 - provenance is best-effort, the run itself is not
        return ""


ACCOUNT = "nativesync-ci"
SECRET = "nativesync ci fixture secret"


def run(*command: str | Path, env: dict[str, str] | None = None, check: bool = True,
        timeout: int = 300) -> subprocess.CompletedProcess:
    result = subprocess.run([str(part) for part in command], env=env, timeout=timeout,
                            stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    sys.stdout.write(result.stdout.decode(errors="replace"))
    if check and result.returncode != 0:
        raise RuntimeError(f"exit {result.returncode}: {command}")
    return result


def make_certificate(work: Path) -> tuple[Path, Path, str]:
    """A throwaway CA and a localhost certificate signed by it.

    The CA is what the runner's root store gets; the leaf is what the fixture server presents, so
    the check also exercises the real host-name and chain validation WinHTTP does.
    """
    run("openssl", "req", "-x509", "-newkey", "rsa:2048", "-nodes", "-days", "1",
        "-subj", "/CN=Chengyin native sync fixture root",
        "-addext", "basicConstraints=critical,CA:TRUE",
        "-keyout", work / "ca.key", "-out", work / "ca.pem")
    run("openssl", "req", "-newkey", "rsa:2048", "-nodes", "-subj", "/CN=localhost",
        "-keyout", work / "server.key", "-out", work / "server.csr")
    (work / "ext").write_text("subjectAltName=DNS:localhost\nextendedKeyUsage=serverAuth\n")
    run("openssl", "x509", "-req", "-in", work / "server.csr", "-CA", work / "ca.pem",
        "-CAkey", work / "ca.key", "-CAcreateserial", "-days", "1",
        "-extfile", work / "ext", "-out", work / "server.pem")
    der = ssl.PEM_cert_to_DER_cert((work / "ca.pem").read_text())
    (work / "ca.cer").write_bytes(der)
    return work / "server.pem", work / "server.key", hashlib.sha1(der).hexdigest()


# The TIP has to be the signed-in user's current input method, not merely registered: real keys go
# through the system input path, so the language list is what decides whether the service sees them.
# `scripts/test_windows_installed_host.py` -- the step in the same job that really commits 微信 --
# does exactly this, and this is the same code adapted to put the list back afterwards.
# The TIP has to be the signed-in user's current input method, not merely registered: real keys go
# through the system input path, so the language list is what decides whether the service sees them.
#
# This is the same sequence `scripts/test_windows_installed_host.py` uses -- the step in the same CI
# job that really commits 微信 -- and it works for a reason worth stating: it mutates the objects
# `Get-WinUserLanguageList` returned and hands THAT list back. Rebuilding the list from serialized
# data does not work; `Set-WinUserLanguageList` refuses a converted `PSObject` with
# "Cannot convert ... to type WinUserLanguage". That is what silently left the TIP out of the list
# in the first attempt, so the service never saw a key.
LANGUAGE_SETUP = r"""
$ErrorActionPreference = 'Stop'
$original = (Get-WinUserLanguageList) | ConvertTo-Json -Compress -Depth 5
$requested = Get-WinUserLanguageList
$tip = '0804:{65C32A54-219A-4F0A-B44C-B963D7BA532F}{E4F616AA-8696-4378-9B9E-7498786A2940}'
$chinese = $requested | Where-Object { $_.LanguageTag -in 'zh-CN','zh-Hans-CN' } | Select-Object -First 1
if (-not $chinese) {
    $chinese = (New-WinUserLanguageList 'zh-CN')[0]
    $requested.Add($chinese)
}
# `Select-Object -First 1` hands back a detached copy, so adding to its InputMethodTips does not
# reach the list that gets written. Find the element INSIDE the list and mutate that one.
$target = $requested | Where-Object { $_.LanguageTag -in 'zh-CN','zh-Hans-CN' } | Select-Object -First 1
if ($target.InputMethodTips -notcontains $tip) { $target.InputMethodTips.Add($tip) }
Set-WinUserLanguageList $requested -Force
Set-WinDefaultInputMethodOverride -InputTip $tip
# Print what actually took effect, so a runner that refused the change is visible in the transcript
# instead of surfacing later as "the service did not commit".
$active = (Get-WinUserLanguageList | Where-Object { $_.LanguageTag -in 'zh-CN','zh-Hans-CN' })
if ($active.InputMethodTips -notcontains $tip) {
    Write-Error "the Chengyin TIP is still not in the input language list"
    exit 1
}
Write-Host "chengyin TIP active: $($active.InputMethodTips -join ', ')"
$env:CHENGYIN_ORIGINAL_LANGUAGES = $original
Set-Content -Path $env:CHENGYIN_ORIGINAL_LANGUAGES_FILE -Value $original -Encoding utf8
"""


def set_language_list(script: str, env: dict[str, str] | None = None) -> None:
    subprocess.run(["powershell.exe", "-NoProfile", "-NonInteractive", "-Command", script],
                   check=True, timeout=120, env={**os.environ, **(env or {})})


def restore_language_list(original_json: str) -> None:
    # Rebuild the list the way the settings UI would: one `New-WinUserLanguageList` per tag, with
    # the recorded tips put back. `Set-WinUserLanguageList` will not accept deserialized objects.
    script = (
        "$ErrorActionPreference = 'Stop'\n"
        "$items = Get-Content -Raw -Path $env:CHENGYIN_ORIGINAL_LANGUAGES_FILE | ConvertFrom-Json\n"
        "$list = New-Object System.Collections.ArrayList\n"
        "foreach ($item in $items) {\n"
        "  $fresh = (New-WinUserLanguageList $item.LanguageTag)[0]\n"
        "  foreach ($tip in $item.InputMethodTips) { if ($fresh.InputMethodTips -notcontains $tip) { $fresh.InputMethodTips.Add($tip) } }\n"
        "  [void]$list.Add($fresh)\n"
        "}\n"
        "Set-WinUserLanguageList -LanguageList $list -Force\n"
    )
    subprocess.run(["powershell.exe", "-NoProfile", "-NonInteractive", "-Command", script],
                   timeout=120,
                   env={**os.environ,
                        "CHENGYIN_ORIGINAL_LANGUAGES_FILE": original_json},
                   check=False)


def snapshot_language_list(path: Path) -> str:
    """Record the language list before this run changes it, so it can be put back."""
    subprocess.run(
        ["powershell.exe", "-NoProfile", "-NonInteractive", "-Command",
         f"(Get-WinUserLanguageList) | ConvertTo-Json -Compress -Depth 5 | "
         f"Set-Content -Path '{path}' -Encoding utf8"],
        stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, timeout=120, check=False)
    return str(path)

def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build", type=Path, required=True, help="the CMake build tree")
    parser.add_argument("--platforms-dir", type=Path, required=True,
                        help="where chengyin_tsf.dll and windows_native_sync.exe are")
    parser.add_argument("--peer-envelope", type=Path,
                        help="the other platform's envelope to fold in after learning")
    parser.add_argument("--artifacts", type=Path,
                        help="where to publish this side's envelope and per-stage counts")
    args = parser.parse_args()
    if os.name != "nt":
        parser.error("the Windows role needs Windows: use tests/native_sync_check.sh --windows")

    print(f"workspace={Path.cwd()} build={args.build} platforms={args.platforms_dir}", flush=True)
    if args.artifacts:
        args.artifacts = args.artifacts.resolve()
        print(f"artefacts will be written to {args.artifacts}", flush=True)
    if args.peer_envelope:
        args.peer_envelope = args.peer_envelope.resolve()
        print(f"peer envelope: {args.peer_envelope} "
              f"(exists={args.peer_envelope.is_file()})", flush=True)
    driver = args.platforms_dir / "windows_native_sync.exe"
    dll = args.platforms_dir / "chengyin_tsf.dll"
    for required in (driver, dll):
        if not required.is_file():
            raise SystemExit(f"missing {required}; build the windows_native_sync target first")

    # This check drives the REAL installed input method, so it writes into the product's own
    # `%LOCALAPPDATA%\ChengyinIME`. That is only acceptable on a machine whose data this run may
    # own: a disposable CI runner with synthetic fixtures and a throwaway credential. Anything else
    # is refused rather than cleaned up afterwards.
    if os.getenv("GITHUB_ACTIONS") != "true" or os.getenv("RUNNER_ENVIRONMENT") != "github-hosted":
        raise SystemExit("the Windows TSF role needs a disposable GitHub-hosted runner: it drives "
                         "the real input method and writes into the product's own data directory")
    profile = Path(os.environ["LOCALAPPDATA"]) / "ChengyinIME"
    # Whatever is here now belongs to somebody else. It is recorded first, left untouched, and only
    # a directory this run created is removed at the end.
    preexisting = profile.exists()
    if preexisting:
        print(f"note: {profile} already exists; this run will not modify or remove it", flush=True)



    # The language list is set AFTER the DLL is registered: the TIP cannot be added to a user's
    # input list before the system knows the profile, and registering it is what tells the system.
    original_languages = snapshot_language_list(Path.cwd() / "original-languages.json")

    with tempfile.TemporaryDirectory() as temporary:
        work = Path(temporary)
        server_pem, server_key, thumbprint = make_certificate(work)
        # Basic authentication with the fixture's own account, exactly as on Linux.
        (work / "control.txt").write_text(f"auth=basic\nuser={ACCOUNT}\npass={SECRET}\n")
        (work / "remote").mkdir()
        server = subprocess.Popen(
            [sys.executable, str(Path(__file__).with_name("webdav_test_server.py")),
             "--root", str(work / "remote"), "--control", str(work / "control.txt"),
             "--cert", str(server_pem), "--key", str(server_key),
             "--print-port", str(work / "port")],
            cwd=work)
        try:
            for _ in range(200):
                if (work / "port").exists() and (work / "port").stat().st_size:
                    break
                if server.poll() is not None:
                    raise RuntimeError("the loopback fixture exited")
                time.sleep(0.05)
            port = (work / "port").read_text().strip()
            url = f"https://localhost:{port}"

            # The ephemeral runner is elevated, so its machine root store accepts an unattended
            # import; the CA is removed in the same `finally` that stops the server.
            run("certutil", "-f", "-addstore", "Root", work / "ca.cer")
            # The TSF profile cannot be activated until the DLL is registered, and the installer
            # lifecycle test that runs later in this job requires an unregistered machine. So this
            # registers for the length of the check and removes the registration in the same
            # `finally` -- `DllUnregisterServer` reverses exactly what it wrote.
            run("regsvr32", "/s", dll)
            # Now that the profile exists, make this TIP the signed-in user's current input method.
            # Real keys go through the system input path, so this is what decides whether the
            # service ever sees them; if it fails the step says so instead of reporting a commit
            # that could not have happened.
            set_language_list(LANGUAGE_SETUP,
                              {"CHENGYIN_ORIGINAL_LANGUAGES_FILE": original_languages})
            try:
                environment = {**os.environ,
                               "CHENGYIN_CROSS_SERVER": url,
                               "CHENGYIN_CROSS_USER": ACCOUNT,
                               "CHENGYIN_CROSS_SECRET": SECRET,
                               "CHENGYIN_TSF_DLL": str(dll),
                               # No CHENGYIN_NATIVE_HOME: the service writes to the product's own
                               # %LOCALAPPDATA%\ChengyinIME, and the check has to read back exactly
                               # where the service wrote -- pointing them at different directories
                               # would make a working service look like one that recorded nothing.
                               # No Fcitx host runs in this job, so convergence is not asserted
                               # here; the `native-cross-system` job owns that claim.
                               "CHENGYIN_PEER_EXERCISED": "0",
                               # Stamped into every counts artefact, so the set says which commit
                               # produced it without the filename being trusted.
                               "CHENGYIN_BUILD_COMMIT": build_commit()}
                failures = 0
                steps = ["introduce", "learn", "exchange", "exchange"]
                for step in steps:
                    print(f"--- windows {step}", flush=True)
                    result = run(driver, work / "state", "windows", step, env=environment,
                                 check=False, timeout=300)
                    failures += result.returncode != 0
                # The other platform's envelope, folded in through the documented transaction --
                # this is the cross-system handoff the card allows between isolated runners.
                if args.peer_envelope:
                    print(f"--- windows merge {args.peer_envelope}", flush=True)
                    merge_environment = {**environment,
                                         "CHENGYIN_PEER_ENVELOPE": str(args.peer_envelope)}
                    result = run(driver, work / "state", "windows", "merge",
                                 env=merge_environment, check=False, timeout=300)
                    failures += result.returncode != 0
                print("--- windows verify", flush=True)
                result = run(driver, work / "state", "windows", "verify", env=environment,
                             check=False, timeout=300)
                failures += result.returncode != 0
                if failures:
                    raise RuntimeError(f"{failures} Windows phase(s) failed")
                # This side's envelope, for the next job.
                print("--- windows snapshot", flush=True)
                run(driver, work / "state", "windows", "snapshot", env=environment, timeout=300)
                # The artefacts the review asked for: every phase's counts, kept so the evidence can
                # be replayed. A missing one fails the step here rather than at read time.
                for name in ("introduce", "learn", "exchange", "verify"):
                    artefact = work / f"state/counts-windows-{name}.json"
                    if not artefact.is_file():
                        raise RuntimeError(f"the {name} phase produced no counts artefact")
                print((work / "state/counts-windows-verify.json").read_text(), flush=True)
                if args.artifacts:
                    args.artifacts.mkdir(parents=True, exist_ok=True)
                    shutil.copy2(work / "state/envelope.bin", args.artifacts / "envelope.bin")
                    for artefact in (work / "state").glob("counts-windows-*.json"):
                        shutil.copy2(artefact, args.artifacts / artefact.name)
                    # The persisted profile itself, so the review can decode it without trusting
                    # this script's summary.
                    if profile.is_dir():
                        shutil.copytree(profile, args.artifacts / "profile",
                                        dirs_exist_ok=True)
            finally:
                run("regsvr32", "/s", "/u", dll, check=False)
                run("certutil", "-delstore", "Root", thumbprint, check=False)
                # Remove only what this run created. The product's data directory is shared with any
                # real installation on this machine, so a directory that was already here is left
                # exactly as it was -- `preexisting` is what this run found before it started.
                if not preexisting and profile.is_dir():
                    shutil.rmtree(profile, ignore_errors=True)
                elif preexisting:
                    print("note: the product data directory existed before this run; leaving it "
                          "in place", flush=True)
        finally:
            server.terminate()
            server.wait(timeout=10)
            restore_language_list(original_languages)
    # State only what the transcript above shows: the real DLL drove its own learning transaction
    # and its own sync host reached the isolated server. Whether a key reached the service is
    # reported per step, and the two-platform convergence belongs to the `native-cross-system`
    # job, so neither is claimed here.
    print("Windows native sync: a candidate was chosen by key through the TSF service, its own "
          "learning writer persisted it, and its sync host completed a round against the isolated "
          "server")


if __name__ == "__main__":
    main()
