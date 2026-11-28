#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Offline checks for the upstream update and licensing boundary."""
import json
import tempfile
import unittest
from pathlib import Path
from unittest.mock import patch

import import_daily
import refresh_dictionary_sources as updater


class UpdateTest(unittest.TestCase):
    def setUp(self):
        staging = tempfile.TemporaryDirectory()
        self.addCleanup(staging.cleanup)
        root = Path(staging.name)
        self.directory = root / 'jieba'
        self.directory.mkdir()
        self.source_files = {'dict.txt': b'old text\n', 'LICENSE': b'allowed\n', 'README.md': b'origin\n'}
        for name, raw in self.source_files.items():
            (self.directory / name).write_bytes(raw)
        record = {
            'repository': 'https://github.com/fxsjy/jieba', 'commit': '1' * 40, 'license': 'MIT',
            'files': {name: updater.fingerprint(raw) for name, raw in self.source_files.items()},
        }
        self.manifest = self.directory / 'SOURCE.json'
        self.manifest.write_text(json.dumps(record), encoding='utf-8')
        self.enterContext(patch.object(import_daily, 'SOURCES', root))
        self.enterContext(patch.object(updater, 'REPOS', {'jieba': 'fxsjy/jieba'}))
        self.new_head = '2' * 40
        self.enterContext(patch.object(updater.subprocess, 'check_output', return_value=self.new_head + '\tHEAD\n'))
        self.fetch = self.enterContext(patch.object(updater, 'fetch', side_effect=lambda s, r, rev, name: self.source_files[name]))

    def test_unrelated_upstream_commit_keeps_the_existing_revision(self):
        previous = self.manifest.read_bytes()
        self.assertFalse(updater.refresh(check=False))
        self.assertEqual(self.manifest.read_bytes(), previous)

    def test_check_then_update_then_repeat(self):
        self.source_files['dict.txt'] = b'changed text\n'
        self.assertTrue(updater.refresh(check=True))
        self.assertEqual((self.directory / 'dict.txt').read_bytes(), b'old text\n')
        self.assertTrue(updater.refresh(check=False))
        import_daily.verified('jieba')
        self.assertEqual(json.loads(self.manifest.read_bytes())['commit'], self.new_head)
        self.fetch.reset_mock()
        self.assertFalse(updater.refresh(check=False))
        self.fetch.assert_not_called()

    def test_license_or_provenance_change_does_not_apply_partial_update(self):
        old_manifest = self.manifest.read_bytes()
        self.source_files['dict.txt'] = b'changed text'
        for name in ('LICENSE', 'README.md'):
            original = self.source_files[name]
            self.source_files[name] = b'changed license or provenance'
            with self.assertRaisesRegex(ValueError, 'review licensing'):
                updater.refresh(check=False)
            self.source_files[name] = original
            self.assertEqual((self.directory / 'dict.txt').read_bytes(), b'old text\n')
            self.assertEqual(self.manifest.read_bytes(), old_manifest)

    def test_failed_manifest_replace_restores_previous_words(self):
        self.source_files['dict.txt'] = b'changed text\n'
        replace = updater.os.replace

        def fail_manifest(new, destination):
            if destination == self.manifest:
                raise OSError('simulated file lock')
            replace(new, destination)

        with patch.object(updater.os, 'replace', side_effect=fail_manifest):
            with self.assertRaisesRegex(OSError, 'file lock'):
                updater.refresh(check=False)
        import_daily.verified('jieba')
        self.assertEqual((self.directory / 'dict.txt').read_bytes(), b'old text\n')

    def test_unlisted_thuocl_input_cannot_enter_dictionary(self):
        directory = self.directory.parent / 'thuocl'
        (directory / 'data').mkdir(parents=True)
        tracked = '甲乙\t1\n'.encode()
        (directory / 'data/approved.txt').write_bytes(tracked)
        (directory / 'data/local.txt').write_text('乙甲\t80\n', encoding='utf-8')
        (directory / 'SOURCE.json').write_text(json.dumps({'files': {'data/approved.txt': updater.fingerprint(tracked)}}))
        readings = {'甲': {'jia'}, '乙': {'yi'}}
        self.assertEqual(list(import_daily.load_thuocl(readings)), [("jia'yi", '甲乙', 1)])


if __name__ == '__main__':
    unittest.main()
