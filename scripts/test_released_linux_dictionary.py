#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Update the installed public preview38 subscriber inside fresh XDG directories."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import subprocess

from upgrade_fixtures import PRIVATE_TSV, legacy_learning_profile

def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("manifest", type=Path)
    parser.add_argument("fixture", type=Path, help="an unused path under the disposable runner's temporary directory")
    args = parser.parse_args()
    manifest = json.loads(args.manifest.read_bytes())
    revision = manifest["revision"]
    if revision <= 2:
        raise ValueError("the released preview38 already has r2")
    root = args.fixture.resolve()
    root.mkdir(mode=0o700)
    paths = {name: root / kind for name, kind in (
        ("XDG_CONFIG_HOME", "config"), ("XDG_DATA_HOME", "data"), ("XDG_CACHE_HOME", "cache"))}
    for path in paths.values():
        path.mkdir()
    environment = {**os.environ, **{key: str(path) for key, path in paths.items()}}

    def run(action, *options):
        return subprocess.check_output(["/usr/bin/chengyin-dictionary", action, *options], env=environment, text=True)

    if "内置 r2，独立包 r0" not in run("status"):
        raise RuntimeError("expected the published preview38 with only its original bundled r2")
    private_tsv = root / "data/private.tsv"
    private = {
        root / "data/fcitx5/chengyin/profile.bin": legacy_learning_profile(),
        private_tsv: PRIVATE_TSV,
        root / "config/fcitx5/conf/chengyin.conf":
            f"Learning=False\n[Dictionaries/0]\nName=Fixture\nPath={private_tsv}\nEnabled=True\n".encode(),
    }
    for path, payload in private.items():
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(payload)
        path.chmod(0o600)
    run("enable", "--manual")
    print(run("check").strip())
    state = root / "config/chengyin/dictionary-subscription/state"
    digest = manifest["files"]["daily.tsv"]["sha256"]
    if state.read_text().split() != ["1", str(revision), str(revision), digest]:
        raise RuntimeError("public subscriber did not activate the tested revision")
    cache = root / f"cache/chengyin/official/r{revision}-{digest}"
    for name in ("daily.tsv", "dictionary-notices.txt"):
        contents = (cache / name).read_bytes()
        expected = manifest["files"][name]
        if len(contents) != expected["bytes"] or hashlib.sha256(contents).hexdigest() != expected["sha256"]:
            raise RuntimeError(f"public subscriber cached different {name} data")
    if any(path.read_bytes() != payload for path, payload in private.items()):
        raise RuntimeError("updating the dictionary mutated personal data")
    print(run("status").strip())


if __name__ == "__main__":
    main()
