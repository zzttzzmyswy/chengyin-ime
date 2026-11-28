#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Build or verify the independently versioned official dictionary distribution."""
import argparse
import hashlib
import io
import json
import os
from pathlib import Path
import subprocess
import tarfile
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DATA = ROOT / "data"
MANIFEST = DATA / "dictionary-release.json"
NOTICES = DATA / "dictionary-notices.txt"


def text_bytes(path):
    return path.read_text(encoding="utf-8").encode("utf-8")


def artifacts():
    notices = [text_bytes(DATA / "README.md")]
    for source in sorted((DATA / "sources").glob("*/SOURCE.json")):
        for name in ("SOURCE.json", "LICENSE", "README.md"):
            path = source.with_name(name)
            notices.extend([f"\n--- {path.relative_to(DATA).as_posix()} ---\n".encode(), text_bytes(path)])
    return {"daily.mswydict": (DATA / "daily.mswydict").read_bytes(),
            "daily.tsv": text_bytes(DATA / "daily.tsv"), NOTICES.name: b"".join(notices)}


def describe(files):
    return {name: {"bytes": len(blob), "sha256": hashlib.sha256(blob).hexdigest()}
            for name, blob in files.items()}


def verify_transition(previous, candidate):
    previous_data = {k: v for k, v in previous.items() if k != "revision"}
    candidate_data = {k: v for k, v in candidate.items() if k != "revision"}
    expected = previous["revision"] + int(previous_data != candidate_data)
    if candidate["revision"] != expected:
        raise ValueError(f"Expected revision {expected} relative to the base branch, got {candidate['revision']}")


def update_manifest(refresh):
    files = artifacts()
    old = json.loads(MANIFEST.read_text(encoding="utf-8")) if MANIFEST.exists() else {}
    revision = old.get("revision", 0)
    body = {"schema": 1, "format": 2, "revision": revision, "files": describe(files)}
    if old != body:
        if not refresh:
            raise SystemExit("Dictionary release is stale; rebuild, then run --refresh")
        body["revision"] += 1
        MANIFEST.write_text(json.dumps(body, indent=2) + "\n", encoding="utf-8", newline="\n")
    if refresh:
        NOTICES.write_bytes(files[NOTICES.name])
    elif text_bytes(NOTICES) != files[NOTICES.name]:
        raise SystemExit("Dictionary notices are stale")
    if not 1 <= body["revision"] <= 2147483647:
        raise ValueError("data revision outside supported range")
    return body, files


def arch_package(out, revision, files):
    # makepkg accepts a PKGBUILD that sources the approved payload by immutable
    # release tag and verifies the same digest as the Windows channel.
    names = ["daily.tsv", NOTICES.name]
    hashes = describe(files)
    pkgbuild = f"""pkgname=chengyin-dictionary
pkgver={revision}
pkgrel=1
pkgdesc='Official Chengyin offline vocabulary'
arch=('any')
url='https://github.com/zzttzzmyswy/chengyin-ime'
license=('Apache-2.0' 'MIT')
source=({" ".join('"$url/releases/download/dictionary-r$pkgver/'+name+'"' for name in names)})
sha256sums=({" ".join("'" + hashes[name]["sha256"] + "'" for name in names)})
package() {{
  install -Dm644 daily.tsv "$pkgdir/usr/share/chengyin/official/daily.tsv"
  printf '%s\\n' "$pkgver" > "$pkgdir/usr/share/chengyin/official/revision"
  install -Dm644 dictionary-notices.txt "$pkgdir/usr/share/licenses/$pkgname/NOTICE"
}}
"""
    data = pkgbuild.encode()
    with tarfile.open(out / f"chengyin-dictionary-{revision}-PKGBUILD.tar", "w") as archive:
        info = tarfile.TarInfo("PKGBUILD")
        info.mode = 0o644
        info.size = len(data)
        archive.addfile(info, io.BytesIO(data))


def deb_package(out, revision, files):
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        base = root / "usr/share/chengyin/official"
        base.mkdir(parents=True)
        (base / "daily.tsv").write_bytes(files["daily.tsv"])
        (base / "revision").write_bytes(f"{revision}\n".encode())
        doc = root / "usr/share/doc/chengyin-dictionary"
        doc.mkdir(parents=True)
        (doc / "copyright").write_bytes(files[NOTICES.name])
        control = root / "DEBIAN"
        control.mkdir()
        (control / "control").write_text(
            f"Package: chengyin-dictionary\nVersion: {revision}-1\nArchitecture: all\n"
            "Maintainer: Chengyin contributors <maintainer@example.invalid>\n"
            "Section: utils\nPriority: optional\nDescription: Chengyin official offline vocabulary\n",
            encoding="utf-8")
        root.chmod(0o755)
        for path in root.rglob("*"):
            path.chmod(0o755 if path.is_dir() else 0o644)
        subprocess.run(["dpkg-deb", "--root-owner-group", "--build", root,
                        out / f"chengyin-dictionary_{revision}-1_all.deb"], check=True,
                       env={**os.environ, "SOURCE_DATE_EPOCH": "1"})


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--refresh", action="store_true")
    parser.add_argument("--against", type=Path, help="verify revision ordering against the base commit's manifest")
    parser.add_argument("--output", type=Path, help="write verified release payloads")
    parser.add_argument("--deb", action="store_true", help="also build the data-only Debian package")
    args = parser.parse_args()
    if args.deb and not args.output:
        parser.error("--deb requires --output")
    manifest, files = update_manifest(args.refresh)
    if args.against:
        verify_transition(json.loads(args.against.read_bytes()), manifest)
    if args.output:
        out = args.output
        out.mkdir(parents=True, exist_ok=True)
        for name, blob in files.items():
            (out / name).write_bytes(blob)
        (out / MANIFEST.name).write_bytes(text_bytes(MANIFEST))
        arch_package(out, manifest["revision"], files)
        if args.deb:
            deb_package(out, manifest["revision"], files)
    print(f"Official dictionary r{manifest['revision']}: {len(files)} verified artifacts")


if __name__ == "__main__":
    main()
