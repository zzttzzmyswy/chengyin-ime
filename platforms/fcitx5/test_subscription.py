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
        enabled, high, active, digest = client.state(self.path)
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
        self.assertEqual(client.state(self.path), (True, 3, 0, "-"))
        self.publish(2)
        self.check()
        self.assertEqual(self.calls, [self.head, self.raw])
        self.publish(4)
        self.check()
        self.assertEqual(client.state(self.path)[1:3], (4, 4))
        self.assertEqual(private.read_bytes(), b"personal")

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


if __name__ == "__main__":
    if len(sys.argv) == 2:
        validator = sys.argv.pop()
        subprocess.run([validator], input="wei'xin\t微信\t99\n".encode(), check=True)
        assert subprocess.run([validator], input=b"bad\n").returncode != 0
    unittest.main()
