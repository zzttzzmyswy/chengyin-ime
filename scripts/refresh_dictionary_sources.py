#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Check the four approved public sources; download data from immutable commits only."""
import argparse
import hashlib
import json
import os
import re
import subprocess
import tempfile
import urllib.request
from pathlib import Path

from import_daily import verified


REPOS = {
    'rime-pinyin-simp': 'rime/rime-pinyin-simp',
    'jieba': 'fxsjy/jieba',
    'thuocl': 'thunlp/THUOCL',
    'phrase-pinyin-data': 'mozillazg/phrase-pinyin-data',
}


def fingerprint(raw):
    return {'bytes': len(raw), 'sha256': hashlib.sha256(raw).hexdigest()}


def fetch(source, repository, revision, filename):
    # Only previously reviewed files are fetched. Upstream scripts and additions
    # (especially large_pinyin.txt, which mixes differently licensed inputs) stay out.
    upstream = 'jieba/dict.txt' if (source, filename) == ('jieba', 'dict.txt') else filename
    url = f'https://raw.githubusercontent.com/{repository}/{revision}/{upstream}'
    limit = 32 * 1024 * 1024
    with urllib.request.urlopen(url, timeout=45) as response:
        raw = response.read(limit + 1)
    if len(raw) > limit:
        raise ValueError(f'{source}/{filename}: exceeds {limit} bytes')
    return raw


def refresh(check):
    pending = {}
    for source, repository in REPOS.items():
        directory = verified(source)
        metadata = directory / 'SOURCE.json'
        record = json.loads(metadata.read_bytes())
        if record['repository'] != 'https://github.com/' + repository:
            raise ValueError(f'{source}: review repository origin')
        field = 'revision' if 'revision' in record else 'commit'
        old = record[field]
        latest = subprocess.check_output(
            ['git', 'ls-remote', '--exit-code', record['repository'] + '.git', 'HEAD'],
            text=True, timeout=60,
        ).split()[0]
        if not re.fullmatch('[0-9a-f]{40}', latest):
            raise ValueError(f'{source}: invalid revision {latest!r}')
        if latest == old:
            print(f'{source}: current {old}')
            continue
        print(f'{source}: https://github.com/{repository}/compare/{old}...{latest}')
        changed = False
        for name, expected in record['files'].items():
            raw = fetch(source, repository, latest, name)
            actual = fingerprint(raw)
            if actual == expected:
                continue
            if name in ('LICENSE', 'README.md'):
                raise ValueError(f'{source}/{name} changed at {latest}; review licensing and provenance before updating')
            record['files'][name] = actual
            changed = True
            pending[directory / name] = raw
            print(f'  {name}: {expected["bytes"]} -> {actual["bytes"]} bytes, sha256={actual["sha256"]}')
        if not changed:
            print(f'{source}: approved files unchanged; retaining {old}')
            continue
        record[field] = latest
        pending[metadata] = (json.dumps(record, ensure_ascii=False, indent=2) + '\n').encode()
    if pending and not check:
        # Stage all downloads on the same volume. A read/write error must not
        # strand a new word list next to the previous revision's checksum.
        with tempfile.TemporaryDirectory(dir=next(iter(pending)).parent) as work:
            stage = Path(work)
            pairs = []
            for i, (path, raw) in enumerate(pending.items()):
                new, old = stage / f'new-{i}', stage / f'old-{i}'
                new.write_bytes(raw)
                old.write_bytes(path.read_bytes())
                pairs.append((path, new, old))
            applied = []
            try:
                for path, new, old in pairs:
                    os.replace(new, path)
                    applied.append((old, path))
            except BaseException:
                for old, path in reversed(applied):
                    os.replace(old, path)
                raise
    return bool(pending)


def report(old_path, new_path):
    def read(path):
        values = {}
        for row in path.read_text(encoding='utf-8').splitlines():
            if row and not row.startswith('#'):
                key, text, weight = row.split('\t')
                values[key, text] = int(weight)
        return values

    old, new = read(old_path), read(new_path)
    print(f'Entries: {len(old)} -> {len(new)}')
    for label, changes in (
        ('added', new.keys() - old.keys()), ('removed', old.keys() - new.keys()),
        ('reweighted', {key for key in new.keys() & old.keys() if new[key] != old[key]}),
    ):
        print(f'\n{label}: {len(changes)}')
        for key, text in sorted(changes):
            print(f'{key}\t{text}\t{old.get((key, text), "-")} -> {new.get((key, text), "-")}')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    group = parser.add_mutually_exclusive_group()
    group.add_argument('--check', action='store_true', help='inspect upstream without writing')
    group.add_argument('--diff', type=Path, nargs=2, metavar=('OLD_TSV', 'NEW_TSV'))
    args = parser.parse_args()
    if args.diff:
        report(*args.diff)
    else:
        refresh(args.check)
