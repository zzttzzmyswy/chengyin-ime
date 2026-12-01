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


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build", type=Path, required=True, help="the CMake build tree")
    parser.add_argument("--platforms-dir", type=Path, required=True,
                        help="where chengyin_tsf.dll and windows_native_sync.exe are")
    args = parser.parse_args()
    if os.name != "nt":
        parser.error("the Windows role needs Windows: use tests/native_sync_check.sh --windows")

    driver = args.platforms_dir / "windows_native_sync.exe"
    dll = args.platforms_dir / "chengyin_tsf.dll"
    for required in (driver, dll):
        if not required.is_file():
            raise SystemExit(f"missing {required}; build the windows_native_sync target first")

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
            try:
                environment = {**os.environ,
                               "CHENGYIN_CROSS_SERVER": url,
                               "CHENGYIN_CROSS_USER": ACCOUNT,
                               "CHENGYIN_CROSS_SECRET": SECRET,
                               "CHENGYIN_TSF_DLL": str(dll),
                               # No CHENGYIN_NATIVE_HOME: the service writes to the product's own
                               # %LOCALAPPDATA%\ChengyinIME, and the check must read back exactly
                               # where the service wrote. The runner is a disposable VM.
                               # No Fcitx host runs in this job, so convergence is not asserted
                               # here; the `native-cross-system` job owns that claim.
                               "CHENGYIN_PEER_EXERCISED": "0"}
                failures = 0
                for step in ("introduce", "learn", "exchange", "exchange", "verify"):
                    print(f"--- windows {step}", flush=True)
                    result = run(driver, work / "state", "windows", step, env=environment,
                                 check=False, timeout=300)
                    failures += result.returncode != 0
                if failures:
                    raise RuntimeError(f"{failures} Windows phase(s) failed")
                counts = (work / "state/counts-windows-verify.json").read_text()
                print(counts, flush=True)
            finally:
                run("regsvr32", "/s", "/u", dll, check=False)
                run("certutil", "-delstore", "Root", thumbprint, check=False)
                # This step runs before the installer-lifecycle checks, and those require a runner
                # with no existing product or personal-data directory. The service wrote into the
                # product's own `%LOCALAPPDATA%\ChengyinIME` (that is the only directory whose
                # counts are the service's), so it has to go again here.
                profile = Path(os.environ["LOCALAPPDATA"]) / "ChengyinIME"
                shutil.rmtree(profile, ignore_errors=True)
        finally:
            server.terminate()
            server.wait(timeout=10)
    # State only what the transcript above shows: the real DLL drove its own learning transaction
    # and its own sync host reached the isolated server. Whether a key reached the service is
    # reported per step, and the two-platform convergence belongs to the `native-cross-system`
    # job, so neither is claimed here.
    print("Windows native sync: the real TSF DLL persisted a confirmation through its own learning "
          "transaction and its sync host completed a round against the isolated server")


if __name__ == "__main__":
    main()
