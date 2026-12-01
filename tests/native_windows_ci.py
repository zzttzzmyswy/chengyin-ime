"""Coordinate installed TSF input and observe its disk profile and HTTPS uploads."""
from concurrent.futures import ThreadPoolExecutor
import hashlib
import json
import os
from pathlib import Path
import shutil
import ssl
import subprocess
import sys
import tempfile
import time

from helpers.native_evidence import exported_hits
from helpers.profile_row import frequency


def run(*args):
    subprocess.run(args, check=True, timeout=120)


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



def exercise(profile, host, dll, driver, peer, output, type_with_profile):
    with tempfile.TemporaryDirectory() as tmp:
        work = Path(tmp)
        remote = work / "remote"
        shutil.copytree(peer / "empty", remote)
        peer_file, = remote.rglob("*.sync")
        if exported_hits(peer_file) != 0:
            raise RuntimeError("expected empty Fcitx introduction")
        pem, key, thumb = make_certificate(work)
        control = work / "control"
        control.write_text("auth=basic\nuser=nativesync\npass=nativesync fixture secret\n")
        port = work / "port"
        server = subprocess.Popen([sys.executable, Path(__file__).with_name("webdav_test_server.py"),
                                   "--cert", pem, "--key", key, "--root", remote, "--control", control,
                                   "--print-port", port])
        try:
            for _ in range(100):
                if port.exists() and port.stat().st_size:
                    break
                time.sleep(0.1)
            env = {**os.environ, "CHENGYIN_CROSS_SERVER": "https://localhost:" + port.read_text().strip(),
                   "CHENGYIN_CROSS_USER": "nativesync", "CHENGYIN_CROSS_SECRET": "nativesync fixture secret",
                   "CHENGYIN_TSF_DLL": str(dll)}
            def setup(action):
                subprocess.run([driver, work, "windows", action], env=env, check=True, timeout=30)

            run("certutil", "-f", "-addstore", "Root", work / "ca.cer")
            try:
                setup("configure")
                for phase, expected in (("introduce", 0), ("learn", 1), ("exchange", 3)):
                    stage = work / phase
                    stage.mkdir()
                    if phase == "exchange":
                        source = peer / "remote" / peer_file.relative_to(remote)
                        if exported_hits(source) != 2:
                            raise RuntimeError("Fcitx remote export must contain two confirmations")
                        shutil.copyfile(source, peer_file)
                    child_env = {**env, "CHENGYIN_INSTALLED_SYNC": "1", "CHENGYIN_SYNC_STAGE": str(stage),
                                 "CHENGYIN_SYNC_LEARN": str(int(phase == "learn"))}
                    with ThreadPoolExecutor(1) as pool:
                        task = pool.submit(type_with_profile, host, dll, 0, False, child_env)
                        requested = False
                        disk = profile / "learning.profile"
                        try:
                            deadline = time.monotonic() + 65
                            while time.monotonic() < deadline:
                                if task.done():
                                    task.result()
                                    raise RuntimeError("installed host exited early")
                                if not (stage / "ready").exists():
                                    time.sleep(0.1)
                                    continue
                                if phase != "learn" and not requested:
                                    setup("now")
                                    requested = True
                                own = [f for f in remote.rglob("*.sync") if f != peer_file]
                                committed = phase != "learn" or (stage / "committed").exists()
                                if committed and len(own) == 1 and exported_hits(own[0]) == expected and (
                                    frequency(disk, "weixin", "微信") if disk.exists() else 0
                                ) == expected:
                                    break
                                time.sleep(0.1)
                            else:
                                raise RuntimeError(f"{phase}: expected disk and HTTPS export {expected}")
                            output.mkdir(parents=True, exist_ok=True)
                            if disk.exists():
                                shutil.copy2(disk, output / (phase + ".profile"))
                            shutil.copytree(remote, output / ("remote" if phase == "exchange" else phase))
                            record = dict(host="windows-tsf", phase=phase, shared=expected,
                                          commit=subprocess.check_output(["git","rev-parse","HEAD"], text=True).strip())
                            (output / f"counts-windows-{phase}.json").write_text(json.dumps(record))
                            print(record, flush=True)
                        finally:
                            (stage / "observed").touch()
                        task.result()
            finally:
                try:
                    setup("forget")
                finally:
                    run("certutil", "-delstore", "Root", thumb)
        finally:
            server.terminate()
            server.wait(timeout=10)
