#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""An isolated HTTPS WebDAV server for the desktop sync integration test.

This is a test fixture, not a product. It exists so the transport can be exercised against a
real TLS endpoint with a real challenge/response exchange, and so failures that a real server
produces only by accident -- a 5xx, a stall, a lost write acknowledgement, an oversized file --
can be produced on purpose and deterministically.

The client under test is `platforms/common/webdav_sync.cpp`. What this server implements is
exactly the slice that client uses:

    MKCOL      create a collection (405 when it already exists)
    PROPFIND   Depth: 1, answering 207 with one <d:href> per child
    GET        200 with the file
    PUT        201 after replacing the file

Authentication is Basic or Digest (RFC 7616, qop=auth, MD5), selected by the control file. The
control file is re-read before every request, so a test changes behaviour between two rounds
without restarting the server.

Usage:
    python3 tests/webdav_test_server.py --root DIR --control FILE --cert PEM --key PEM
                                        [--port N] [--print-port FILE]
"""

from __future__ import annotations

import argparse
import hashlib
import http.server
import os
import re
import socket
import ssl
import sys
import threading
import time
import urllib.parse
import uuid
from pathlib import Path

DIGEST_REALM = "chengyin-test"
DIGEST_OPAQUE = "0123456789abcdef"


def control(path: Path) -> dict[str, str]:
    """The current directives. Absent or malformed lines are ignored."""
    try:
        text = path.read_text(encoding="utf-8")
    except OSError:
        return {}
    values: dict[str, str] = {}
    for line in text.splitlines():
        line = line.strip()
        if not line or line.startswith("#") or "=" not in line:
            continue
        key, _, value = line.partition("=")
        values[key.strip()] = value.strip()
    return values


class Server(http.server.ThreadingHTTPServer):
    daemon_threads = True
    allow_reuse_address = True

    def __init__(self, address, handler, root: Path, control_path: Path):
        super().__init__(address, handler)
        self.root = root
        self.control_path = control_path
        self.lock = threading.Lock()

    # A counter across requests, so "the nth request" can be faulted deliberately.
    def bump(self, name: str) -> int:
        with self.lock:
            path = self.control_path.with_suffix(self.control_path.suffix + "." + name)
            try:
                value = int(path.read_text(encoding="utf-8").strip() or "0")
            except (OSError, ValueError):
                value = 0
            value += 1
            path.write_text(str(value), encoding="utf-8")
            return value

    def reset(self, name: str) -> None:
        with self.lock:
            path = self.control_path.with_suffix(self.control_path.suffix + "." + name)
            path.write_text("0", encoding="utf-8")

    def log_line(self, line: str) -> None:
        with self.lock:
            path = self.control_path.with_suffix(self.control_path.suffix + ".log")
            with path.open("a", encoding="utf-8") as handle:
                handle.write(line + "\n")


class Handler(http.server.BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"
    server_version = "ChengyinTestWebDAV/1"
    sys_version = ""

    # ---------------------------------------------------------------- plumbing

    def log_message(self, fmt: str, *args) -> None:  # noqa: A003 - base signature
        # Nothing the client sends is logged: a request line carries a path, and a test must be
        # able to prove that credentials and input content never reach a log.
        self.server.log_line(f"{self.command} {self.path.split('?')[0]} (message suppressed)")

    def directives(self) -> dict[str, str]:
        return control(self.server.control_path)

    def reply(self, status: int, body: bytes = b"", headers: dict[str, str] | None = None) -> None:
        self.send_response(status)
        for name, value in (headers or {}).items():
            self.send_header(name, value)
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        if body:
            self.wfile.write(body)

    def read_body(self) -> bytes:
        length = int(self.headers.get("Content-Length") or 0)
        if length <= 0:
            return b""
        return self.rfile.read(length)

    def local_path(self, url_path: str) -> Path:
        decoded = urllib.parse.unquote(url_path.split("?")[0])
        relative = decoded.lstrip("/")
        # Refuse an escape from the served root instead of resolving one.
        target = (self.server.root / relative).resolve()
        root = self.server.root.resolve()
        if target != root and root not in target.parents:
            raise PermissionError(decoded)
        return target

    # ---------------------------------------------------------------- auth

    def authorized(self) -> bool:
        ctl = self.directives()
        mode = ctl.get("auth", "basic")
        user = ctl.get("user", "")
        password = ctl.get("pass", "")
        header = self.headers.get("Authorization", "")
        if mode == "none":
            return True
        if not header:
            self.challenge(mode)
            return False
        scheme, _, value = header.partition(" ")
        if mode == "basic":
            if scheme.lower() != "basic":
                self.challenge(mode)
                return False
            import base64

            try:
                decoded = base64.b64decode(value, validate=True).decode("utf-8")
            except Exception:  # noqa: BLE001 - any malformed header is a rejection
                self.challenge(mode)
                return False
            got_user, _, got_password = decoded.partition(":")
            if got_user != user or got_password != password:
                self.challenge(mode)
                return False
            return True
        if mode == "digest":
            if scheme.lower() != "digest":
                self.challenge(mode)
                return False
            return self.check_digest(value, user, password)
        self.challenge("basic")
        return False

    def challenge(self, mode: str, stale: bool = False) -> None:
        if mode == "digest":
            nonce = self.directives().get("nonce", "testnonce")
            value = (
                f'Digest realm="{DIGEST_REALM}", qop="auth", algorithm=MD5, '
                f'nonce="{nonce}", opaque="{DIGEST_OPAQUE}"'
            )
            if stale:
                value += ", stale=true"
        else:
            value = f'Basic realm="{DIGEST_REALM}"'
        self.reply(401, b"", {"WWW-Authenticate": value})

    @staticmethod
    def md5(text: str) -> str:
        return hashlib.md5(text.encode("utf-8")).hexdigest()

    def check_digest(self, value: str, user: str, password: str) -> bool:
        fields: dict[str, str] = {}
        for match in re.finditer(r'(\w+)\s*=\s*(?:"([^"]*)"|([^,\s]+))', value):
            fields[match.group(1).lower()] = match.group(2) if match.group(2) is not None else match.group(3)
        nonce = self.directives().get("nonce", "testnonce")
        if fields.get("username") != user or fields.get("uri") != self.path:
            self.challenge("digest")
            return False
        if fields.get("nonce") != nonce:
            self.challenge("digest", stale=True)
            return False
        ha1 = self.md5(f"{user}:{DIGEST_REALM}:{password}")
        ha2 = self.md5(f"{self.command}:{self.path}")
        qop = fields.get("qop")
        if qop:
            expected = self.md5(
                f"{ha1}:{nonce}:{fields.get('nc', '')}:{fields.get('cnonce', '')}:{qop}:{ha2}"
            )
        else:
            expected = self.md5(f"{ha1}:{nonce}:{ha2}")
        if fields.get("response") != expected:
            self.challenge("digest")
            return False
        return True

    # ---------------------------------------------------------------- faults

    def maybe_fault(self, method: str) -> bool:
        """Answers the request and returns True when a directive intercepted it.

        Each handler drains the request body before calling this: the server speaks HTTP/1.1
        with keep-alive, and leaving unread bytes in the socket would make the next request on
        the same connection start mid-body.
        """
        ctl = self.directives()
        count = int(ctl.get("fail_count", "0") or "0")
        status = int(ctl.get("fail_status", "0") or "0")
        scoped = ctl.get("fail_method", "")
        if status and count > 0 and (not scoped or scoped.upper() == method):
            with self.server.lock:
                path = self.server.control_path
                remaining = count - 1
                text = path.read_text(encoding="utf-8")
                text = re.sub(r"^fail_count=.*$", f"fail_count={remaining}", text, flags=re.M)
                path.write_text(text, encoding="utf-8")
            self.reply(status, b"injected")
            return True
        stall = float(ctl.get("stall_ms", "0") or "0")
        if stall > 0 and method == "PUT":
            # Signal "a write is in flight", so a test can make a local change at exactly that
            # moment, then finish the write. This is how "a confirmation made during an upload"
            # is produced deterministically.
            marker = self.server.control_path.with_suffix(self.server.control_path.suffix + ".inflight")
            marker.write_text("1", encoding="utf-8")
            try:
                time.sleep(stall / 1000.0)
            finally:
                marker.unlink(missing_ok=True)
        return False

    # ---------------------------------------------------------------- methods

    def do_MKCOL(self) -> None:  # noqa: N802 - BaseHTTPRequestHandler naming
        self.read_body()
        if not self.authorized():
            return
        if self.maybe_fault("MKCOL"):
            return
        try:
            target = self.local_path(self.path)
        except PermissionError:
            self.reply(403)
            return
        if target.exists():
            self.reply(405)
            return
        # Each case URL is a separately provisioned service root. Below that
        # root a DAV server requires parents to exist before accepting MKCOL.
        parts = target.relative_to(self.server.root).parts
        if parts:
            (self.server.root / parts[0]).mkdir(exist_ok=True)
        try:
            target.mkdir()
        except FileNotFoundError:
            self.reply(409)
            return
        except FileExistsError:
            # A top-level collection is created by the line above for a client whose URL root has no
            # path prefix, so the request that then names it finds it already present. RFC 4918 says
            # that is 405, the same answer the earlier check gives; before this it escaped as an
            # uncaught exception and killed the request.
            self.reply(405)
            return
        self.reply(201)

    def do_PUT(self) -> None:  # noqa: N802
        body = self.read_body()
        if not self.authorized():
            return
        try:
            target = self.local_path(self.path)
        except PermissionError:
            self.reply(403)
            return
        if self.maybe_fault("PUT"):
            return
        ctl = self.directives()
        limit = int(ctl.get("max_bytes", "0") or "0")
        if limit and len(body) > limit:
            self.reply(413)
            return
        target.parent.mkdir(parents=True, exist_ok=True)
        temporary = target.with_suffix(target.suffix + ".part")
        temporary.write_bytes(body)
        os.replace(temporary, target)
        # Count every write that actually landed, so a test can prove a retry reconciled with
        # the remote instead of writing the same snapshot twice.
        self.server.bump("puts")
        if ctl.get("drop_put_receipt") == "1":
            # The write landed and the answer did not: exactly the lost-acknowledgement case.
            self.reply(500, b"receipt lost")
            return
        etag = '"' + hashlib.sha256(body).hexdigest()[:32] + '"'
        self.reply(201, b"", {"ETag": etag})

    def do_GET(self) -> None:  # noqa: N802
        self.read_body()
        if not self.authorized():
            return
        if self.maybe_fault("GET"):
            return
        time.sleep(float(self.directives().get("stall_get_ms", "0")) / 1000.0)
        try:
            target = self.local_path(self.path)
        except PermissionError:
            self.reply(403)
            return
        if not target.is_file():
            self.reply(404)
            return
        body = target.read_bytes()
        ctl = self.directives()
        pad = int(ctl.get("pad_bytes", "0") or "0")
        if pad:
            # An oversized snapshot: a peer file larger than the client's cap.
            body = body + b"\0" * pad
        self.reply(200, body, {"Content-Type": "application/octet-stream"})

    def do_PROPFIND(self) -> None:  # noqa: N802
        self.read_body()
        if not self.authorized():
            return
        if self.maybe_fault("PROPFIND"):
            return
        try:
            target = self.local_path(self.path)
        except PermissionError:
            self.reply(403)
            return
        if not target.is_dir():
            self.reply(404)
            return
        depth = self.headers.get("Depth", "1")
        children = [target] if depth == "0" else [target, *sorted(target.iterdir())]
        entries = []
        for child in children:
            name = "/" + child.relative_to(self.server.root.resolve()).as_posix()
            encoded = urllib.parse.quote(name)
            href = encoded + ("/" if child.is_dir() else "")
            kind = "<d:collection/>" if child.is_dir() else "<d:resource/>"
            length = 0 if child.is_dir() else child.stat().st_size
            entries.append(
                "<d:response>"
                f"<d:href>{href}</d:href>"
                "<d:propstat><d:prop>"
                f"<d:resourcetype>{kind}</d:resourcetype>"
                f"<d:getcontentlength>{length}</d:getcontentlength>"
                "</d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat>"
                "</d:response>"
            )
        body = (
            '<?xml version="1.0" encoding="utf-8"?>'
            '<d:multistatus xmlns:d="DAV:">' + "".join(entries) + "</d:multistatus>"
        ).encode("utf-8")
        self.reply(207, body, {"Content-Type": "application/xml; charset=utf-8"})

    def do_DELETE(self) -> None:  # noqa: N802
        if not self.authorized():
            return
        try:
            target = self.local_path(self.path)
        except PermissionError:
            self.reply(403)
            return
        if not target.exists():
            self.reply(404)
            return
        if target.is_dir():
            for child in target.iterdir():
                child.unlink()
            target.rmdir()
        else:
            target.unlink()
        self.reply(204)

    def do_HEAD(self) -> None:  # noqa: N802
        if not self.authorized():
            return
        try:
            target = self.local_path(self.path)
        except PermissionError:
            self.reply(403)
            return
        if not target.exists():
            self.reply(404)
            return
        self.reply(200)


def free_port() -> int:
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as probe:
        probe.bind(("127.0.0.1", 0))
        return probe.getsockname()[1]


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--root", required=True, type=Path)
    parser.add_argument("--control", required=True, type=Path)
    parser.add_argument("--cert", required=True, type=Path)
    parser.add_argument("--key", required=True, type=Path)
    parser.add_argument("--port", type=int, default=0)
    parser.add_argument("--print-port", type=Path, default=None)
    parser.add_argument("--print-ca", type=Path, default=None)
    args = parser.parse_args()

    args.root.mkdir(parents=True, exist_ok=True)
    port = args.port or free_port()
    server = Server(("127.0.0.1", port), Handler, args.root.resolve(), args.control)
    context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    context.minimum_version = ssl.TLSVersion.TLSv1_2
    context.load_cert_chain(str(args.cert), str(args.key))
    server.socket = context.wrap_socket(server.socket, server_side=True)
    if args.print_port is not None:
        args.print_port.write_text(str(port), encoding="utf-8")
    if args.print_ca is not None:
        args.print_ca.write_text(str(args.cert), encoding="utf-8")
    print(f"listening on https://127.0.0.1:{port}", flush=True)
    try:
        server.serve_forever()
    except KeyboardInterrupt:
        pass
    finally:
        server.server_close()
    return 0


if __name__ == "__main__":
    sys.exit(main())
