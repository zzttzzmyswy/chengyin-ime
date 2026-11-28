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
import time
from urllib.parse import urlencode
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


def verify_release(release, tag, sha, draft=True, release_id=None):
    marker = f"<!-- chengyin-preview source={sha} -->"
    if (type(release.get("id")) is not int or release["id"] <= 0
            or (release_id is not None and release["id"] != release_id)
            or release.get("tag_name") != tag or release.get("target_commitish") != sha
            or release.get("draft") is not draft or release.get("prerelease") is not True
            or marker not in (release.get("body") or "").splitlines()):
        raise ValueError(f"Release {tag} does not match the expected source or publication state")


def create_draft(repo, tag, sha, notes_file):
    release = api(f"repos/{repo}/releases", "--method", "POST", "-f", f"tag_name={tag}",
                  "-f", f"target_commitish={sha}", "-f", f"name=澄音输入法 {tag}",
                  "-F", f"body=@{notes_file}", "-F", "draft=true", "-F", "prerelease=true",
                  "-f", "make_latest=false")
    verify_release(release, tag, sha)
    return release


def wait_for_assets(repo, release_id, tag, sha, expected):
    # A successful upload can precede the release endpoint's view of its assets.
    # Retry absent records/digests; a conflicting nonempty record is definitive.
    for delay in (0, 1, 2, 4, 8, 15, 30):
        if delay:
            time.sleep(delay)
        try:
            release = api(f"repos/{repo}/releases/{release_id}")
        except subprocess.CalledProcessError:
            if delay == 30:
                raise
            continue
        verify_release(release, tag, sha, release_id=release_id)
        visible, ready = set(), set()
        for asset in release["assets"]:
            name = asset["name"]
            if name not in expected or name in visible:
                raise ValueError(f"Unexpected or duplicate draft asset: {name}")
            visible.add(name)
            if asset["state"] == "starter" and asset["size"] == 0 and not asset.get("digest"):
                continue
            size, checksum = expected[name]
            if (asset["state"] != "uploaded" or asset["size"] != size
                    or (asset.get("digest") and asset["digest"] != checksum)):
                raise ValueError(f"Release upload differs from CI: {name}")
            if asset.get("digest"):
                ready.add(name)
        if ready == set(expected):
            return
    raise ValueError(f"Release {release_id} did not expose all uploaded assets and SHA-256 digests in time")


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
    if release:
        verify_release(release, tag, sha)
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
            release = create_draft(repo, tag, sha, notes_file)
        release_id = release["id"]
        expected = {name: ((dest / name).stat().st_size, digest(dest / name)) for name in names}
        previous = {a["name"]: a for a in release["assets"]}
        if len(previous) != len(release["assets"]) or set(previous) - set(expected):
            raise ValueError("The draft contains unexpected or duplicate assets")
        for name, old in previous.items():
            if old["state"] == "starter" and old["size"] == 0 and not old.get("digest"):
                continue
            if old["state"] != "uploaded" or (old["size"], old.get("digest")) != expected[name]:
                raise ValueError(f"Refusing to replace a conflicting draft asset: {name}")
        for name in names:
            old = previous.get(name)
            if old and old["state"] == "starter":
                # A failed upload can leave this empty placeholder in our own draft.
                live = api(f"repos/{repo}/releases/assets/{old['id']}")
                if live["id"] != old["id"] or live["name"] != name:
                    raise ValueError(f"Unexpected draft asset identity: {name}")
                if live["state"] == "uploaded" and (live["size"], live.get("digest")) == expected[name]:
                    continue
                if live["state"] != "starter" or live["size"] != 0 or live.get("digest"):
                    raise ValueError(f"Refusing to delete a changed draft asset: {name}")
                subprocess.run(["gh", "api", "--method", "DELETE",
                                f"repos/{repo}/releases/assets/{old['id']}"], check=True)
            elif old:
                continue
            upload = f"https://uploads.github.com/repos/{repo}/releases/{release_id}/assets?" + urlencode({"name": name})
            api(upload, "--method", "POST", "-H", "Content-Type: application/octet-stream",
                "-H", f"Content-Length: {expected[name][0]}", "--input", str(dest / name))
        wait_for_assets(repo, release_id, tag, sha, expected)
        published = api(f"repos/{repo}/releases/{release_id}", "--method", "PATCH", "-F", "draft=false",
                        "-F", "prerelease=true", "-f", "make_latest=false")
        verify_release(published, tag, sha, draft=False, release_id=release_id)
        print(f"Published {tag} from checks run {run_id} at {sha}")
    return 0


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--needs-assets", action="store_true", help="return 10 for an existing complete release")
    raise SystemExit(publish(parser.parse_args().needs_assets))
