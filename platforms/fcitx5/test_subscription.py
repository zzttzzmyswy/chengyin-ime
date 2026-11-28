# SPDX-License-Identifier: GPL-3.0-or-later
"""Offline regression for the Linux subscription trust and activation boundary."""
import hashlib
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from unittest import mock

import dictionary_update as client

PACKAGED_CLI = None

class Subscription(unittest.TestCase):
    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory()
        self.addCleanup(self.temporary.cleanup)
        root = Path(self.temporary.name)
        self.path = root / "config" / "state"
        self.path.parent.mkdir()
        self.cache = root / "cache"
        if os.name == "nt":  # directory fsync is Linux-specific
            sync = mock.patch.object(client, "sync_dir")
            sync.start()
            self.addCleanup(sync.stop)
        self.head = client.API + "/commits?sha=main&per_page=1"
        sha = "a" * 40
        self.raw = f"https://raw.githubusercontent.com/{client.REPO}/{sha}/data/dictionary-release.json"
        self.store = {self.head: [{"sha": sha, "commit": {"verification": {"verified": True, "reason": "valid"}}}]}
        self.calls = []
        self.validated = []
        self.publish(3)

    def publish(self, revision, tsv=b"ni\tword\t9\n"):
        tag = "dictionary-r" + str(revision)
        self.tag = client.API + "/releases/tags/" + tag
        self.store[self.tag] = {"tag_name": tag, "draft": False}
        self.assets = f"https://github.com/{client.REPO}/releases/download/{tag}/"
        self.manifest = {"schema": 1, "revision": revision, "format": 2, "files": {}}
        for name, content in (("daily.tsv", tsv), ("dictionary-notices.txt", b"License\n")):
            self.manifest["files"][name] = {"bytes": len(content), "sha256": hashlib.sha256(content).hexdigest()}
            self.store[self.assets + name] = content
        self.store[self.raw] = self.manifest

    def read(self, url, limit):
        self.calls.append(url)
        data = self.store[url]
        return data if isinstance(data, bytes) else json.dumps(data).encode()

    def check(self, system=0):
        self.calls.clear()
        return client.update(self.path, self.cache, 2, system, self.read, self.validated.append)

    def test_opt_in_recheck_repair_system_and_rollback(self):
        private = self.path.parent.parent / "private.tsv"
        private.write_bytes(b"personal")
        self.check()
        self.assertEqual(self.calls, [])
        self.assertFalse(self.cache.exists())
        client.set_state(self.path, True)
        self.check(system=3)
        self.assertEqual(self.calls, [self.head, self.raw])
        self.check()
        enabled, high, active, digest, _, _ = client.state(self.path)
        self.assertEqual((enabled, high, active), (True, 3, 3))
        cache = self.cache / ("r3-" + digest)
        self.assertEqual((cache / "dictionary-notices.txt").read_bytes(), b"License\n")
        self.assertEqual(self.validated, [self.store[self.assets + "daily.tsv"]])
        self.check()
        self.assertEqual(self.calls, [self.head, self.raw])
        (cache / "daily.tsv").write_bytes(b"ni\tfake\t9\n")
        self.check()
        self.assertEqual((cache / "daily.tsv").read_bytes(), self.store[self.assets + "daily.tsv"])
        self.publish(3, b"ni\tdifferent\t10\n")
        with self.assertRaisesRegex(ValueError, "changed content"):
            self.check()
        client.set_state(self.path, True, high)
        self.check()
        self.assertEqual(client.state(self.path), (True, 3, 0, "-", 0, "-"))
        self.publish(2)
        self.check()
        self.assertEqual(self.calls, [self.head, self.raw])
        self.publish(4)
        self.check()
        self.assertEqual(client.state(self.path)[1:3], (4, 4))
        self.assertEqual(private.read_bytes(), b"personal")

    def test_last_known_good_then_package_then_newer_release(self):
        client.set_state(self.path, True)
        self.check()
        r3 = client.state(self.path)[3]
        self.publish(4, b"ni\tnew\t10\n")
        self.check()
        r4 = client.state(self.path)[3]
        self.assertEqual(client.state(self.path), (True, 4, 4, r4, 3, r3))
        # Repairing current r4 keeps the previous slot.
        (self.cache / ("r4-" + r4) / "daily.tsv").unlink()
        self.check()
        self.assertEqual(client.state(self.path)[4:], (3, r3))
        self.assertIn("r3", client.rollback(self.path, self.cache, 2, 0, self.validated.append))
        self.assertEqual(client.state(self.path), (True, 4, 3, r3, 0, "-"))
        self.check()
        self.assertEqual(self.calls, [self.head, self.raw])
        self.assertEqual(client.state(self.path)[2], 3)
        client.rollback(self.path, self.cache, 2, 0, self.validated.append)
        self.assertEqual(client.state(self.path), (True, 4, 0, "-", 0, "-"))
        self.check()
        self.assertEqual(self.calls, [self.head, self.raw])
        self.publish(5)
        self.check()
        self.assertEqual(client.state(self.path)[1:3], (5, 5))

    def test_previous_corruption_or_package_tie_returns_to_package(self):
        for system in (0, 3):
            with self.subTest(system=system):
                client.set_state(self.path, True)
                self.publish(3)
                self.check()
                digest = client.state(self.path)[3]
                self.publish(4, b"ni\tnew\t10\n")
                self.check()
                if not system:
                    (self.cache / ("r3-" + digest) / "daily.tsv").write_bytes(b"ni\tchanged\t9\n")
                client.rollback(self.path, self.cache, 2, system, self.validated.append)
                self.assertEqual(client.state(self.path), (True, 4, 0, "-", 0, "-"))

    def test_failed_proofs_assets_and_parser_preserve_active_revision(self):
        client.set_state(self.path, True)
        self.check()
        before = self.path.read_bytes()
        self.publish(4)
        cases = [
            (self.store[self.head][0]["commit"]["verification"], "verified", False),
            (self.store[self.head][0]["commit"]["verification"], "reason", "unsigned"),
            (self.manifest, "format", 3), (self.manifest, "schema", 2),
            (self.manifest["files"]["daily.tsv"], "bytes", 65 << 20),
            (self.manifest["files"]["daily.tsv"], "sha256", "0" * 64),
            (self.store[self.tag], "draft", True), (self.store[self.tag], "tag_name", "other"),
            (self.store, self.assets + "dictionary-notices.txt", b"bad"),
        ]
        for target, key, bad in cases:
            with self.subTest(key=key, bad=bad), mock.patch.dict(target, {key: bad}):
                with self.assertRaises(ValueError):
                    self.check()
                self.assertEqual(before, self.path.read_bytes())
        with self.assertRaisesRegex(ValueError, "invalid TSV"):
            client.update(self.path, self.cache, 2, 0, self.read, mock.Mock(side_effect=ValueError("invalid TSV")))
        self.assertEqual(before, self.path.read_bytes())

    def test_timer_commands_require_explicit_opt_in(self):
        if PACKAGED_CLI is None:
            self.skipTest("requires configured Linux package")
        root = self.path.parent.parent
        control = root / "systemctl"
        log = root / "timer.log"
        control.write_text('#!/bin/sh\nprintf "%s\\n" "$*" >> "$TIMER_CALLS"\n')
        control.chmod(0o755)
        env = dict(os.environ, PATH=str(root), TIMER_CALLS=str(log), XDG_CONFIG_HOME=str(root / "xdg"),
                   XDG_CACHE_HOME=str(root / "cache"))
        def run(*args):
            subprocess.run([sys.executable, PACKAGED_CLI, *args], env=env, check=True, capture_output=True)
        run("status")
        run("check")
        run("enable", "--manual")
        self.assertFalse(log.exists())
        run("enable")
        run("rollback")
        run("disable")
        run("check")
        self.assertEqual(log.read_text().splitlines(), [
            "--user enable --now " + client.TIMER, "--user --no-block start " + client.SERVICE,
            "--user disable --now " + client.TIMER])
        self.assertFalse(self.cache.exists())

    @unittest.skipUnless(hasattr(os, "mkfifo"), "Linux special files")
    def test_damaged_cache_links_and_fifos_are_replaced_without_reading_them(self):
        client.set_state(self.path, True)
        self.check()
        digest = client.state(self.path)[3]
        tsv = self.cache / ("r3-" + digest) / "daily.tsv"
        private = self.path.parent.parent / "private"
        private.write_bytes(b"personal")
        tsv.unlink()
        tsv.symlink_to(private)
        self.check()
        self.assertFalse(tsv.is_symlink())
        self.assertEqual(private.read_bytes(), b"personal")
        tsv.unlink()
        os.mkfifo(tsv)
        self.check()
        self.assertTrue(tsv.is_file())
        self.assertEqual(tsv.read_bytes(), self.store[self.assets + "daily.tsv"])


if __name__ == "__main__":
    if len(sys.argv) == 3:
        PACKAGED_CLI = sys.argv.pop()
        validator = sys.argv.pop()
        subprocess.run([validator], input="wei'xin\t微信\t99\n".encode(), check=True)
        assert subprocess.run([validator], input=b"bad\n").returncode != 0
    unittest.main()
