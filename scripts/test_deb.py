#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Exercise Debian package lifecycle in an empty temporary root, never on the host.

Dependencies are deliberately skipped in this file-only fixture; it does not
validate dependency installation, a running daemon or a real desktop session.
Run with fakeroot on an unprivileged host, so dpkg can simulate file ownership.
"""
import argparse
import hashlib
import os
from pathlib import Path
import subprocess
import sys
import tempfile

from version import load as load_version

BASE_FILES = {
    "usr/share/fcitx5/addon/chengyin.conf",
    "usr/share/fcitx5/inputmethod/chengyin.conf",
    "usr/share/doc/fcitx5-chengyin/copyright",
    "usr/share/doc/fcitx5-chengyin/README.Debian",
    # The sync password entry point (stage 2, MYS-3170). It is part of the base payload rather
    # than the lexicon's: it exists whenever the module does, and it is what puts a WebDAV
    # password into the Secret Service without it ever reaching conf/chengyin.conf.
    "usr/bin/chengyin-sync",
}
LEXICON_FILES = {
    "usr/share/chengyin/daily.tsv",
    "usr/share/chengyin/daily.mswydict",
    "usr/bin/chengyin-dictionary",
    "usr/libexec/chengyin-dictionary-validate",
    "usr/lib/systemd/user/chengyin-dictionary-update.service",
    "usr/lib/systemd/user/chengyin-dictionary-update.timer",
    "usr/share/chengyin/DICTIONARY.md",
} | {
    f"usr/share/chengyin/licenses/{filename}"
    for source in ("jieba", "rime-pinyin-simp", "thuocl", "phrase-pinyin-data")
    for filename in (f"LICENSE.{source}", f"SOURCE.{source}.json", f"README.{source}.md")
}


def run(command):
    result = subprocess.run(command, check=True, text=True, capture_output=True)
    return result.stdout


def test_package(package, require_full_lexicon=False, previous=None):
    with tempfile.TemporaryDirectory(prefix="chengyin-dpkg-test-") as temporary:
        work = Path(temporary)
        root = work / "root"
        (root / "var/lib/dpkg").mkdir(parents=True)
        (root / "var/lib/dpkg/status").touch()
        user_config = root / "home/test/.config/fcitx5/conf/chengyin.conf"
        user_config.parent.mkdir(parents=True)
        user_config.write_text("DictionaryPath=/home/test/private.tsv\n")
        user_dictionary = root / "home/test/private.tsv"
        user_dictionary.write_text("ni'hao\t私有词\t9\n", encoding="utf-8")
        # Container dpkg defaults often exclude documentation. Include the full
        # payload in THIS temporary root so the manifest check is meaningful.
        dpkg = ["dpkg", "--root=" + str(root), "--log=" + str(work / "dpkg.log"),
                "--force-not-root", "--force-bad-path",
                "--force-depends", "--path-include=*"]

        # Reject maintainer scripts before executing package management in a fixture.
        extracted = work / "extracted"
        run(["dpkg-deb", "--raw-extract", str(package), str(extracted)])
        assert {p.name for p in (extracted / "DEBIAN").iterdir()} == {"control", "md5sums"}
        metadata = run(["dpkg-deb", "--field", str(package)])
        assert "Package: fcitx5-chengyin\n" in metadata
        assert "Depends: fcitx5 (>= 5.1)," in metadata
        assert "libfcitx5core" in metadata and "libc6" in metadata
        sums = []
        for line in (extracted / "DEBIAN/md5sums").read_text().splitlines():
            digest, path = line.split("  ", 1)
            assert path.startswith("usr/") and ".." not in Path(path).parts
            sums.append((digest, path))
        paths = {path for _, path in sums}
        assert len(paths) == len(sums), "duplicate manifest paths"
        modules = {path for path in paths if path.endswith("/fcitx5/chengyin.so")}
        assert len(modules) == 1, modules
        includes_lexicon = "usr/share/chengyin/daily.tsv" in paths
        assert paths == BASE_FILES | modules | (LEXICON_FILES if includes_lexicon else set()), paths
        assert includes_lexicon or not require_full_lexicon, "daily vocabulary is missing"
        if includes_lexicon:
            for name in ("daily.tsv", "daily.mswydict"):
                assert (extracted / "usr/share/chengyin" / name).read_bytes() == (
                    Path(__file__).resolve().parents[1] / "data" / name
                ).read_bytes()
            assert "python3" in metadata and "ca-certificates" in metadata
            cli = extracted / "usr/bin/chengyin-dictionary"
            validator = extracted / "usr/libexec/chengyin-dictionary-validate"
            assert os.access(cli, os.X_OK) and os.access(validator, os.X_OK)
            # Hide systemctl and give the fixture a dedicated config/cache.
            env = dict(os.environ, PATH=str(work / "no-programs"), XDG_CONFIG_HOME=str(work / "config"),
                       XDG_CACHE_HOME=str(work / "cache"))
            for arguments in (["check"], ["enable", "--manual"], ["status"], ["rollback"], ["disable"], ["check"]):
                subprocess.run([str(cli), *arguments], env=env, check=True)
            assert not (work / "cache").exists()
            assert (work / "config/chengyin/dictionary-subscription/state").read_text() == "0 0 0 -\n"
        version = run(["dpkg-deb", "--field", str(package), "Version"]).strip()
        if require_full_lexicon:
            assert version == load_version().deb_version

        if previous:
            legacy = work / "legacy"
            run(["dpkg-deb", "--raw-extract", str(previous), str(legacy)])
            assert {p.name for p in (legacy / "DEBIAN").iterdir()} == {"control", "md5sums"}
            assert run(["dpkg-deb", "--field", str(previous), "Package"]).strip() == "fcitx5-chengyin"
            previous_version = run(["dpkg-deb", "--field", str(previous), "Version"]).strip()
            run(["dpkg", "--compare-versions", previous_version, "lt", version])
            run(dpkg + ["--install", str(previous)])

        run(dpkg + ["--install", str(package)])
        assert user_config.read_text() == "DictionaryPath=/home/test/private.tsv\n"
        assert user_dictionary.read_text(encoding="utf-8") == "ni'hao\t私有词\t9\n"
        for digest, path in sums:
            assert hashlib.md5((root / path).read_bytes()).hexdigest() == digest
        run(dpkg + ["--install", str(package)]) # reinstall

        # Build an identical payload with a higher version to exercise upgrades.
        control = extracted / "DEBIAN/control"
        control.write_text(control.read_text().replace(f"Version: {version}\n", f"Version: {version}+test1\n"))
        upgrade = work / "upgrade.deb"
        run(["dpkg-deb", "--root-owner-group", "--build", str(extracted), str(upgrade)])
        run(dpkg + ["--install", str(upgrade)])
        run(dpkg + ["--install", str(package)]) # rollback
        run(dpkg + ["--remove", "fcitx5-chengyin"])
        assert all(not (root / path).exists() for _, path in sums)
        assert user_config.read_text() == "DictionaryPath=/home/test/private.tsv\n"
        run(dpkg + ["--purge", "fcitx5-chengyin"])
        assert user_dictionary.read_text(encoding="utf-8") == "ni'hao\t私有词\t9\n"
    print(f"{package.name}: isolated-root install/reinstall/upgrade/rollback/remove/purge passed")


if __name__ == "__main__":
    try:
        parser = argparse.ArgumentParser(description=__doc__)
        parser.add_argument("--require-full-lexicon", action="store_true")
        parser.add_argument("--from-package", type=Path, help="upgrade from this released package first")
        parser.add_argument("packages", type=Path, nargs="+")
        args = parser.parse_args()
        for package in args.packages:
            test_package(package.resolve(), args.require_full_lexicon,
                         args.from_package.resolve() if args.from_package else None)
    except subprocess.CalledProcessError as error:
        print(error.stdout, file=sys.stderr)
        print(error.stderr, file=sys.stderr)
        raise
