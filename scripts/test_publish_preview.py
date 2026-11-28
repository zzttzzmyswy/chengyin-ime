#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Offline regression for GitHub's draft and asset visibility lag."""
import copy
import hashlib
import os
from pathlib import Path
import subprocess
import unittest
from unittest.mock import patch
from urllib.parse import parse_qs, urlparse

import publish_preview as preview


class Publication(unittest.TestCase):
    sha = "a" * 40
    repo = "fixture/chengyin"
    release_id = 461303549

    def setUp(self):
        version = preview.load()
        self.tag = "v" + version.tag
        self.marker = f"<!-- chengyin-preview source={self.sha} -->"
        self.draft = {"id": self.release_id, "tag_name": self.tag, "target_commitish": self.sha,
                      "draft": True, "prerelease": True, "body": self.marker + "\nOld notes", "assets": []}
        self.path = f"repos/{self.repo}/releases/{self.release_id}"
        self.expected = {"test.exe": (4, "sha256:" + hashlib.sha256(b"test").hexdigest())}
        self.asset = {"name": "test.exe", "size": 4, "digest": self.expected["test.exe"][1], "state": "uploaded"}

    def publish_fixture(self, existing, stale_placeholder=False):
        release = copy.deepcopy(self.draft)
        uploaded = []
        records = {}

        def fetch(repo, run_id, packages, dest):
            for _, _, name in packages:
                (dest / name).write_bytes(name.encode())
            if existing:
                name = packages[0][2]
                records[name] = {"id": 19, "name": name, "size": (dest / name).stat().st_size,
                                 "digest": preview.digest(dest / name), "state": "uploaded"}
                release["assets"] = [dict(records[name], state="starter", size=0, digest=None)
                                     if stale_placeholder else records[name]]

        def api(endpoint, *options):
            if endpoint == f"repos/{self.repo}/releases":
                self.assertFalse(existing)
                self.assertIn("POST", options)
                path = next(option.removeprefix("body=@") for option in options if option.startswith("body=@"))
                body = Path(path).read_text(encoding="utf-8")
                self.assertTrue(body.startswith(self.marker + "\n"))
                self.assertIn("\n\n", body)
                return release
            if endpoint.startswith("https://uploads.github.com/"):
                url = urlparse(endpoint)
                self.assertEqual(url.path, "/" + self.path + "/assets")
                name = parse_qs(url.query)["name"][0]
                file = Path(options[options.index("--input") + 1])
                self.assertIn(f"Content-Length: {file.stat().st_size}", options)
                self.assertNotIn(name, records)
                uploaded.append(name)
                records[name] = {"name": name, "size": file.stat().st_size,
                                 "digest": preview.digest(file), "state": "uploaded"}
                return records[name]
            if endpoint == f"repos/{self.repo}/releases/assets/19":
                self.assertTrue(stale_placeholder)
                return next(iter(records.values()))
            self.assertEqual(endpoint, self.path)
            return dict(release, assets=list(records.values()), draft="PATCH" not in options)

        with patch.dict(os.environ, {"GITHUB_REPOSITORY": self.repo, "CHECKS_RUN_ID": "1", "TESTED_SHA": self.sha}), \
                patch.object(preview, "run", return_value=self.sha), \
                patch.object(preview.subprocess, "run", return_value=subprocess.CompletedProcess([], 1)), \
                patch.object(preview, "fetch_packages", side_effect=fetch), patch.object(preview, "check_versions"), \
                patch.object(preview, "find_release", return_value=release if existing else None) as lookup, \
                patch.object(preview, "api", side_effect=api):
            self.assertEqual(preview.publish(False), 0)
            lookup.assert_called_once_with(self.repo, self.tag)
        self.assertEqual(len(uploaded), 3 if existing else 4)

    def test_create_and_resume_use_the_returned_release_id(self):
        for existing in (False, True):
            with self.subTest(existing=existing):
                self.publish_fixture(existing)
        self.publish_fixture(True, stale_placeholder=True)

    def wait(self, observations):
        with patch.object(preview, "api", side_effect=observations) as api, patch.object(preview.time, "sleep"):
            preview.wait_for_assets(self.repo, self.release_id, self.tag, self.sha, self.expected)
            return api.call_count

    def test_assets_can_be_absent_or_have_a_pending_digest(self):
        self.assertEqual(self.wait([subprocess.CalledProcessError(1, ["gh"]), self.draft,
                                    dict(self.draft, assets=[dict(self.asset, digest=None)]),
                                    dict(self.draft, assets=[self.asset])]), 4)
        with self.assertRaisesRegex(ValueError, "in time"):
            self.wait([self.draft] * 7)

    def test_conflicting_assets_and_drafts_fail_without_retry(self):
        for items in ([dict(self.asset, name="foreign")], [self.asset, self.asset],
                      [dict(self.asset, digest="sha256:" + "0" * 64)], [dict(self.asset, size=1)]):
            with self.subTest(assets=items), self.assertRaises(ValueError):
                self.wait([dict(self.draft, assets=items)])
        for key, value in (("id", 1), ("tag_name", "other"), ("body", "foreign notes"),
                           ("draft", False), ("prerelease", False), ("target_commitish", "main")):
            with self.subTest(key=key), self.assertRaises(ValueError):
                self.wait([dict(self.draft, **{key: value})])


if __name__ == "__main__":
    unittest.main()
