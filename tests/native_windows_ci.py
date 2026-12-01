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
    (work / "ext").write_text("subjectAltName=DNS:localhost,IP:127.0.0.1\nextendedKeyUsage=serverAuth\n")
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
        def start_server():
            port.unlink(missing_ok=True)
            process = subprocess.Popen([
                sys.executable, Path(__file__).with_name("webdav_test_server.py"),
                "--cert", pem, "--key", key, "--root", remote, "--control", control,
                "--port", (peer / "port").read_text().strip(), "--print-port", port])
            for _ in range(100):
                if port.exists() and port.stat().st_size:
                    return process
                if process.poll() is not None:
                    raise RuntimeError("fixture server exited")
                time.sleep(0.1)
            process.terminate()
            process.wait(timeout=10)
            raise RuntimeError("fixture server failed to listen")

        server = start_server()
        try:
            env = {**os.environ, "CHENGYIN_CROSS_SERVER": "https://127.0.0.1:" + port.read_text().strip(),
                   "CHENGYIN_CROSS_USER": "nativesync", "CHENGYIN_CROSS_SECRET": "nativesync fixture secret",
                   "CHENGYIN_TSF_DLL": str(dll)}
            def setup(action):
                subprocess.run([driver, work, "windows", action], env=env, check=True, timeout=30)

            run("certutil", "-f", "-addstore", "Root", work / "ca.cer")
            try:
                setup("configure")
                # (phase, expected disk frequency, expected own server export)
                stages = [("introduce", 0, 0), ("learn", 1, 1), ("exchange", 3, 3),
                          ("offline", 4, 3), ("reconnect", 4, 4), ("clear-offline", 0, 4),
                          ("clear-upload", 0, 0), ("relearn", 1, 1), ("local-clear", 0, 1)]
                for phase, expected, uploaded in stages:
                    stage = work / phase
                    stage.mkdir()
                    if phase in ("offline", "clear-offline"):
                        server.terminate()
                        server.wait(timeout=10)
                    if phase in ("reconnect", "clear-upload"):
                        server = start_server()
                    if phase in ("clear-offline", "local-clear"):
                        setup("clear" if phase == "clear-offline" else "local-clear")
                    select = phase in ("learn", "offline", "relearn")
                    if phase == "exchange":
                        source = peer / "remote" / peer_file.relative_to(remote)
                        if exported_hits(source) != 2:
                            raise RuntimeError("Fcitx remote export must contain two confirmations")
                        shutil.copyfile(source, peer_file)
                        healthy = control.read_text()
                        control.write_text(healthy + "stall_ms=3000\n")
                    child_env = {**env, "CHENGYIN_INSTALLED_SYNC": "1", "CHENGYIN_SYNC_STAGE": str(stage),
                                 "CHENGYIN_SYNC_INTERLEAVE": str(int(phase == "exchange")),
                                 "CHENGYIN_SYNC_LEARN": str(int(select))}
                    with ThreadPoolExecutor(1) as pool:
                        task = pool.submit(type_with_profile, host, dll, 0, False, child_env)
                        requested = False
                        previous = None
                        disk = profile / "learning.profile"
                        try:
                            deadline = time.monotonic() + (15 if select else 65)
                            while time.monotonic() < deadline:
                                if task.done():
                                    task.result()
                                    raise RuntimeError("installed host exited early")
                                if not (stage / "ready").exists():
                                    time.sleep(0.1)
                                    continue
                                # Restart alone must upload the offline selection and clear.
                                if phase in ("introduce", "exchange") and not requested:
                                    setup("now")
                                    requested = True
                                own = [f for f in remote.rglob("*.sync") if f != peer_file]
                                if phase == "exchange" and control.with_suffix(".inflight").exists():
                                    (stage / "select").touch()
                                    control.write_text(healthy)
                                committed = (not select and phase != "exchange") or (stage / "committed").exists()
                                own_file = own[0] if len(own) == 1 else None
                                remote_hits = exported_hits(own_file) if own_file else None
                                disk_hits = frequency(disk, "weixin", "微信") if disk.is_file() else None
                                concurrent_saved = (phase != "exchange" or
                                                    (own_file and exported_hits(own_file, "ni", "你") == 1))
                                observed = (committed, disk_hits, remote_hits, bool(concurrent_saved))
                                if observed != previous:
                                    print(f"{phase}: committed={committed} disk={disk_hits} "
                                          f"remote={remote_hits} interleave={bool(concurrent_saved)}", flush=True)
                                    previous = observed
                                if observed == (True, expected, uploaded, True):
                                    break
                                time.sleep(0.1)
                            else:
                                raise RuntimeError(f"{phase}: expected disk {expected} and remote {uploaded}")
                            output.mkdir(parents=True, exist_ok=True)
                            shutil.copy2(disk, output / (phase + ".profile"))
                            shutil.copytree(remote, output / ("remote" if phase == "exchange" else phase))
                            record = dict(host="windows-tsf", phase=phase, shared=disk_hits, remote=remote_hits,
                                          commit=subprocess.check_output(["git","rev-parse","HEAD"], text=True).strip())
                            if select or phase == "exchange":
                                record["control"] = "Edit"
                                record["route"] = "SendInput"
                                record["committed"] = (stage / "committed").read_text(encoding="utf-8")
                            (output / f"counts-windows-{phase}.json").write_text(json.dumps(record))
                            print(json.dumps(record, ensure_ascii=True), flush=True)
                        finally:
                            (stage / "observed").touch()
                        task.result()
                # A separate phase keeps settings-window focus out of SendInput stages.
                from helpers.settings_button import exercise_button, wait_for
                setup("configure")
                stage = work / "settings-button"
                stage.mkdir()
                child_env = {**env, "CHENGYIN_INSTALLED_SYNC": "1", "CHENGYIN_SYNC_STAGE": str(stage)}
                with ThreadPoolExecutor(1) as pool:
                    active = pool.submit(type_with_profile, host, dll, 0, False, child_env)
                    try:
                        wait_for(lambda: (stage / "ready").exists(), "installed TSF did not activate", 40)
                        exercise_button(dll.with_name("chengyin_settings.exe"), profile,
                                        env["CHENGYIN_CROSS_SERVER"], env["CHENGYIN_CROSS_USER"])
                    finally:
                        (stage / "observed").touch()
                    active.result()
            finally:
                try:
                    # Restore the scope whose fixture credential must be deleted.
                    setup("configure")
                    setup("forget")
                finally:
                    run("certutil", "-delstore", "Root", thumb)
        finally:
            server.terminate()
            server.wait(timeout=10)


if __name__ == "__main__":
    raise SystemExit("Run scripts/test_windows_installed_host.py with --sync-peer on the installed runner")
