#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Publish the immutable application packages from one successful main-push CI run."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile
from zipfile import ZipFile

from version import load


def run(*args):
    return subprocess.check_output(args, text=True).strip()


def api(path, *options):
    return json.loads(run("gh", "api", *options, path))


def digest(path):
    with path.open("rb") as source:
        return "sha256:" + hashlib.file_digest(source, "sha256").hexdigest()


def find_release(repo, tag):
    # The authenticated list includes drafts. A network/permissions failure must
    # never be interpreted as an absent release.
    pages = api(f"repos/{repo}/releases?per_page=100", "--paginate", "--slurp")
    matches = [r for page in pages for r in page if r["tag_name"] == tag]
    if len(matches) > 1:
        raise ValueError(f"Ambiguous release for {tag}")
    return matches[0] if matches else None


def verify_assets(assets, names):
    if len(assets) != len(names) or {a["name"] for a in assets} != set(names):
        raise ValueError("Unexpected public release asset set")
    if any(a["state"] != "uploaded" or a["size"] <= 0 or
           not re.fullmatch(r"sha256:[0-9a-f]{64}", a.get("digest") or "") for a in assets):
        raise ValueError("Incomplete release asset or missing GitHub SHA-256")


def unpack(archive, expected_name, output):
    with ZipFile(archive) as artifact:
        if artifact.namelist() != [expected_name]:
            raise ValueError(f"CI artifact must contain exactly {expected_name}")
        with artifact.open(expected_name) as source, output.open("wb") as target:
            shutil.copyfileobj(source, target)


def fetch_packages(repo, run_id, expected, dest):
    endpoint = f"repos/{repo}/actions/runs/{run_id}/artifacts"
    pages = api(f"{endpoint}?per_page=100", "--paginate", "--slurp")
    artifacts = [a for page in pages for a in page["artifacts"]]
    for artifact_name, source_name, release_name in expected:
        matches = [a for a in artifacts if a["name"] == artifact_name and not a["expired"]]
        if len(matches) != 1:
            raise ValueError(f"Expected one live {artifact_name} in run {run_id}")
        record = matches[0]
        archive = dest / "artifact.zip"
        with archive.open("wb") as target:
            subprocess.run(["gh", "api", f"repos/{repo}/actions/artifacts/{record['id']}/zip"],
                           stdout=target, check=True)
        if digest(archive) != record.get("digest"):
            raise ValueError(f"Actions archive digest mismatch: {artifact_name}")
        unpack(archive, source_name, dest / release_name)
        archive.unlink()


def check_versions(exe, deb, arch, version):
    import pefile

    with pefile.PE(str(exe)) as image:
        info = image.VS_FIXEDFILEINFO[0]
        numeric = (info.ProductVersionMS >> 16, info.ProductVersionMS & 65535,
                   info.ProductVersionLS >> 16, info.ProductVersionLS & 65535)
        tags = {table.entries.get(b"FileVersion") for group in image.FileInfo for entry in group
                if entry.Key == b"StringFileInfo" for table in entry.StringTable}
        if ".".join(map(str, numeric)) != version.numeric or tags != {version.tag.encode()}:
            raise ValueError("Windows installer version resource differs from version.json")
    metadata = run("dpkg-deb", "--show", "--showformat=${Package}\t${Version}\t${Architecture}", str(deb))
    if metadata != f"fcitx5-chengyin\t{version.deb_version}\tamd64":
        raise ValueError(f"Unexpected Debian control metadata: {metadata}")
    fields = run("bsdtar", "-xOf", str(arch), ".PKGINFO").splitlines()
    expected = {"pkgname = fcitx5-chengyin", f"pkgver = {version.arch_pkgver}-1", "arch = x86_64"}
    if not expected.issubset(fields):
        raise ValueError("Arch package metadata differs from version.json")


def publish(needs_assets):
    repo = os.environ["GITHUB_REPOSITORY"]
    sha, run_id = os.environ["TESTED_SHA"], os.environ["CHECKS_RUN_ID"]
    if not run_id.isdecimal() or not re.fullmatch(r"[0-9a-f]{40}", sha) or run("git", "rev-parse", "HEAD") != sha:
        raise ValueError("Checkout does not identify the upstream checks commit")
    version = load()
    tag, exe = "v" + version.tag, version.package_name("msvc")
    ci_deb = f"fcitx5-chengyin_{version.deb_version}_amd64.deb"
    # A URL-safe release filename; dpkg's internal upgrade ordering still uses '~'.
    deb = f"fcitx5-chengyin_{version.tag}_amd64.deb"
    arch = f"fcitx5-chengyin-{version.arch_pkgver}-1-x86_64.pkg.tar.zst"
    packages = [exe, deb, arch]
    names = [*packages, "SHA256SUMS"]
    release = find_release(repo, tag)
    if release and not release["draft"]:
        verify_assets(release["assets"], names)
        if not release["prerelease"]:
            raise ValueError(f"{tag} is not a prerelease")
        tag_commit = run("git", "rev-parse", "--verify", f"refs/tags/{tag}^{{commit}}")
        subprocess.run(["git", "merge-base", "--is-ancestor", tag_commit, sha], check=True)
        at_tag = json.loads(run("git", "show", f"{tag_commit}:version.json"))
        if at_tag["version"] != version.version or at_tag["preview"] != version.preview:
            raise ValueError(f"Published tag {tag} points to a different application version")
        assets = {a["name"]: a for a in release["assets"]}
        sums = assets["SHA256SUMS"]
        body = subprocess.check_output(["gh", "api", "-H", "Accept: application/octet-stream",
                                        f"repos/{repo}/releases/assets/{sums['id']}"])
        expected = "".join(f"{assets[n]['digest'][7:]}  {n}\n" for n in packages).encode("ascii")
        if body != expected or "sha256:" + hashlib.sha256(body).hexdigest() != sums["digest"]:
            raise ValueError("Published checksums do not match the release assets")
        print(f"{tag} is already published from {tag_commit}; keeping its assets.")
        return 10 if needs_assets else 0
    marker = f"<!-- chengyin-preview source={sha} -->"
    if release and (release["target_commitish"] != sha or marker not in (release["body"] or "")):
        raise ValueError(f"Draft {tag} belongs to another source; rerun the release job for its original commit")
    existing = subprocess.run(["git", "show-ref", "--verify", "--quiet", f"refs/tags/{tag}"])
    if existing.returncode not in (0, 1):
        raise ValueError("Cannot inspect the release tag")
    if existing.returncode == 0 and run("git", "rev-parse", f"refs/tags/{tag}^{{commit}}") != sha:
        raise ValueError(f"Existing tag {tag} points to a different commit")
    if needs_assets:
        return 0

    with tempfile.TemporaryDirectory(prefix="chengyin-preview-") as directory:
        dest = Path(directory)
        fetch_packages(repo, run_id, [
            ("chengyin-windows-x64-msvc-preview", exe, exe),
            ("chengyin-ubuntu-24.04-amd64-preview", ci_deb, deb),
            ("chengyin-arch-x86_64", arch, arch),
        ], dest)
        check_versions(dest / exe, dest / deb, dest / arch, version)
        (dest / "SHA256SUMS").write_text("".join(
            f"{digest(dest / name)[7:]}  {name}\n" for name in packages), encoding="ascii", newline="\n")
        if not release:
            notes = (f"{marker}\nWindows x64 安装器、Ubuntu 24.04 amd64 和 Arch x86_64 软件包来自"
                     f"[同一次通过的 CI](https://github.com/{repo}/actions/runs/{run_id})。"
                     "下载后可用 SHA256SUMS 核对文件。")
            changelog = Path("platforms/windows/CHANGELOG.md").read_text(encoding="utf-8")
            section = re.search(r"^## " + re.escape(version.tag) + r"[^\n]*\n(.*?)(?=^## |\Z)",
                                changelog, re.MULTILINE | re.DOTALL)
            if section:
                notes += "\n\n" + section.group(1).strip()
            notes_file = dest / "preview-notes.md"
            notes_file.write_text(notes, encoding="utf-8")
            subprocess.run(["gh", "release", "create", tag, "--draft", "--prerelease", "--latest=false",
                            "--target", sha, "--title", f"澄音输入法 {tag}", "--notes-file", str(notes_file)], check=True)
            release = find_release(repo, tag)
        if not release or not release["draft"] or release["target_commitish"] != sha:
            raise ValueError("Cannot identify the draft for this commit")
        previous = {a["name"]: a for a in release["assets"]}
        if set(previous) - set(names):
            raise ValueError("The draft contains unexpected assets")
        for name in names:
            old = previous.get(name)
            if old and old["state"] == "starter" and old["size"] == 0:
                # A failed upload can leave this empty placeholder in our own draft.
                subprocess.run(["gh", "api", "--method", "DELETE",
                                f"repos/{repo}/releases/assets/{old['id']}"], check=True)
            elif old:
                if old["state"] != "uploaded" or old.get("digest") != digest(dest / name):
                    raise ValueError(f"Refusing to replace a conflicting draft asset: {name}")
                continue
            subprocess.run(["gh", "release", "upload", tag, str(dest / name)], check=True)
        draft = api(f"repos/{repo}/releases/{release['id']}")
        verify_assets(draft["assets"], names)
        for asset in draft["assets"]:
            file = dest / asset["name"]
            if asset["digest"] != digest(file) or asset["size"] != file.stat().st_size:
                raise ValueError(f"Release upload differs from CI: {file.name}")
        subprocess.run(["gh", "release", "edit", tag, "--draft=false", "--prerelease", "--latest=false"], check=True)
        print(f"Published {tag} from checks run {run_id} at {sha}")
    return 0


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--needs-assets", action="store_true", help="return 10 for an existing complete release")
    raise SystemExit(publish(parser.parse_args().needs_assets))
