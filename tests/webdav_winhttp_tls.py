# SPDX-License-Identifier: GPL-3.0-or-later
"""Exercise the compiled WinHTTP backend on an ephemeral Windows CI runner."""
import hashlib
import os
from pathlib import Path
import ssl
import subprocess
import sys
import tempfile
import time


def main():
    if os.name != "nt" or os.environ.get("RUNNER_ENVIRONMENT") != "github-hosted":
        sys.exit("This trust-store fixture requires a GitHub-hosted Windows runner")
    probe = Path(sys.argv[1]).resolve()
    server = Path(__file__).with_name("webdav_test_server.py").resolve()
    with tempfile.TemporaryDirectory() as work:
        def run(*args):
            subprocess.run(args, cwd=work, check=True, timeout=30)

        root = Path(work)
        run("openssl", "req", "-x509", "-newkey", "rsa:2048", "-nodes", "-days", "1",
            "-subj", "/CN=Chengyin fixture root", "-addext", "basicConstraints=critical,CA:TRUE",
            "-keyout", "ca.key", "-out", "ca.pem")
        run("openssl", "req", "-newkey", "rsa:2048", "-nodes", "-subj", "/CN=localhost",
            "-keyout", "server.key", "-out", "server.csr")
        (root / "ext").write_text("subjectAltName=DNS:localhost\nextendedKeyUsage=serverAuth\n")
        run("openssl", "x509", "-req", "-in", "server.csr", "-CA", "ca.pem", "-CAkey", "ca.key",
            "-CAcreateserial", "-days", "1", "-extfile", "ext", "-out", "server.pem")
        der = ssl.PEM_cert_to_DER_cert((root / "ca.pem").read_text())
        (root / "ca.cer").write_bytes(der)
        thumbprint = hashlib.sha1(der).hexdigest()
        (root / "control").write_text("auth=basic\n")
        proc = subprocess.Popen([sys.executable, server, "--root", "remote", "--control", "control",
                                 "--cert", "server.pem", "--key", "server.key",
                                 "--print-port", "port"], cwd=work)
        try:
            for _ in range(200):
                if (root / "port").exists() and (root / "port").stat().st_size:
                    break
                if proc.poll() is not None:
                    raise RuntimeError("loopback fixture exited")
                time.sleep(0.05)
            port = (root / "port").read_text().strip()
            url = f"https://localhost:{port}/"
            run(probe, "--untrusted", url)
            # The ephemeral runner is elevated. Its machine root store permits an
            # unattended import; the current-user store can require an interactive prompt.
            try:
                run("certutil", "-f", "-addstore", "Root", "ca.cer")
                run(probe, "--trusted", url)
                run(probe, "--untrusted", f"https://127.0.0.1:{port}/")
            finally:
                run("certutil", "-delstore", "Root", thumbprint)
        finally:
            proc.terminate()
            proc.wait(timeout=10)
    print("WinHTTP TLS: untrusted chain rejected, trusted chain accepted, wrong hostname rejected")


if __name__ == "__main__":
    main()
