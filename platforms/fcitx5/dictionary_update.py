#!/usr/bin/python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Opt-in official dictionary subscription. No Fcitx profile or private lexicon is opened."""
import argparse
import errno
import hashlib
import json
import os
from pathlib import Path
import re
import stat
import subprocess
import sys
import tempfile
import urllib.request
from urllib.parse import urlparse

REPO = "zzttzzmyswy/chengyin-ime"
API = "https://api.github.com/repos/" + REPO
TIMER = "chengyin-dictionary-update.timer"
SERVICE = "chengyin-dictionary-update.service"
SHA = re.compile(r"[0-9a-f]{64}")
MAX_REV = 2**31 - 1


def xdg(variable, fallback):
    value = os.getenv(variable, "")
    return Path(value) if os.path.isabs(value) else Path.home() / fallback


class OfficialRedirect(urllib.request.HTTPRedirectHandler):
    def redirect_request(self, req, fp, code, msg, headers, newurl):
        target = urlparse(newurl)
        if target.scheme != "https" or not (target.hostname in ("github.com", "api.github.com")
                                            or (target.hostname or "").endswith(".githubusercontent.com")):
            raise ValueError("unexpected download origin")
        return super().redirect_request(req, fp, code, msg, headers, newurl)


def fetch(url, limit):
    request = urllib.request.Request(url, headers={"User-Agent": "Chengyin-Dictionary/1"})
    with urllib.request.build_opener(OfficialRedirect()).open(request, timeout=30) as reply:
        raw = reply.read(limit + 1)
    if len(raw) > limit:
        raise ValueError("download exceeds limit")
    return raw


def integer(value, maximum):
    if type(value) is not int or not 1 <= value <= maximum:
        raise ValueError("invalid manifest number")
    return value


def read_regular(path, limit):
    flags = os.O_RDONLY | getattr(os, "O_NONBLOCK", 0) | getattr(os, "O_NOFOLLOW", 0) | getattr(os, "O_BINARY", 0)
    with os.fdopen(os.open(path, flags), "rb") as handle:
        if not stat.S_ISREG(os.fstat(handle.fileno()).st_mode):
            raise ValueError("expected a regular file")
        return handle.read(limit)


def state(path):
    try:
        raw = read_regular(path, 193)
    except FileNotFoundError:
        return False, 0, 0, "-", 0, "-"
    match = re.fullmatch(rb"([01]) (\d{1,10}) (\d{1,10}) (-|[a-f0-9]{64})(?: (\d{1,10}) ([a-f0-9]{64}))?\n", raw)
    if not match:
        raise ValueError("invalid subscription state")
    flag, high, active, digest, previous, prior_digest = match.groups()
    high, active, previous = int(high), int(active), int(previous or 0)
    if (not 0 <= active <= high <= MAX_REV or (active == 0) != (digest == b"-")
            or (prior_digest is not None and not 0 < previous < active)):
        raise ValueError("invalid subscription index")
    return flag == b"1", high, active, digest.decode(), previous, (prior_digest or b"-").decode()


def sync_dir(directory):
    fd = os.open(directory, os.O_RDONLY | os.O_DIRECTORY)
    try:
        os.fsync(fd)
    finally:
        os.close(fd)


def replace(path, raw):
    file = tempfile.NamedTemporaryFile(dir=path.parent, delete=False)
    staged = Path(file.name)
    try:
        with file:
            file.write(raw)
            file.flush()
            os.fsync(file.fileno())
        os.replace(staged, path)
        sync_dir(path.parent)
    finally:
        staged.unlink(missing_ok=True)


def set_state(path, enabled, high=0, active=0, digest="-", previous=0, prior_digest="-"):
    prior = f" {previous} {prior_digest}" if previous else ""
    replace(path, f"{int(enabled)} {high} {active} {digest}{prior}\n".encode())


def discard(cache, revision, digest):
    directory = cache / f"r{revision}-{digest}"
    if revision and not directory.is_symlink():
        try:
            for name in ("daily.tsv", "dictionary-notices.txt"):
                (directory / name).unlink(missing_ok=True)
            directory.rmdir()
        except OSError:
            pass


def rollback(path, cache, bundled, system_revision, validate):
    enabled, high, active, digest, previous, prior_digest = state(path)
    prior = cache / f"r{previous}-{prior_digest}"
    if previous > max(bundled, system_revision) and not prior.is_symlink():
        try:
            raw = read_regular(prior / "daily.tsv", (64 << 20) + 1)
            notices = read_regular(prior / "dictionary-notices.txt", (2 << 20) + 1)
            if not 0 < len(notices) <= (2 << 20) or len(raw) > (64 << 20) or hashlib.sha256(raw).hexdigest() != prior_digest:
                raise ValueError("unusable previous dictionary")
            validate(raw)
        except (OSError, ValueError, subprocess.SubprocessError):
            pass
        else:
            set_state(path, enabled, high, previous, prior_digest)
            discard(cache, active, digest)
            return f"已回退到上一个已验证的用户词库 r{previous}。"
    set_state(path, enabled, high)
    discard(cache, previous, prior_digest)
    discard(cache, active, digest)
    return "已回退到包管理版本。"


def update(path, cache, bundled, system_revision, reader, validate):
    enabled, high, active, current_hash, previous, prior_hash = state(path)
    if not enabled:
        return "订阅已关闭。"
    commits = json.loads(reader(API + "/commits?sha=main&per_page=1", 128 * 1024))
    if not isinstance(commits, list) or len(commits) != 1:
        raise ValueError("invalid main head")
    commit = commits[0]
    proof = commit["commit"]["verification"]
    sha = commit["sha"]
    if proof["verified"] is not True or proof["reason"] != "valid" or not re.fullmatch("[0-9a-f]{40}", sha):
        raise ValueError("unverified main head")
    url = f"https://raw.githubusercontent.com/{REPO}/{sha}/data/dictionary-release.json"
    manifest = json.loads(reader(url, 16384))
    if integer(manifest["schema"], 1) != 1 or integer(manifest["format"], 2) != 2:
        raise ValueError("unsupported dictionary manifest")
    revision = integer(manifest["revision"], MAX_REV)
    if revision <= max(bundled, system_revision) or revision < high or (revision == high and active != high):
        return "使用已安装版本或保留手动回退。"
    files = manifest["files"]
    tag = f"dictionary-r{revision}"
    expected = {}
    for name, limit in (("daily.tsv", 64 << 20), ("dictionary-notices.txt", 2 << 20)):
        item = files[name]
        size = integer(item["bytes"], limit)
        digest = item["sha256"]
        if not SHA.fullmatch(digest):
            raise ValueError("invalid SHA-256")
        expected[name] = (size, digest)
    digest = expected["daily.tsv"][1]
    if revision == active and digest != current_hash:
        raise ValueError("published revision changed content")
    directory = cache / f"r{revision}-{digest}"
    if directory.is_symlink():
        raise ValueError("unexpected cache directory link")
    def matches(name):
        length, wanted = expected[name]
        try:
            raw = read_regular(directory / name, length + 1)
            return len(raw) == length and hashlib.sha256(raw).hexdigest() == wanted
        except ValueError:
            return False
        except OSError as error:
            if error.errno in (errno.ENOENT, errno.ELOOP):
                return False
            raise
    if revision == active and all(matches(name) for name in expected):
        return f"用户缓存 r{revision} 已校验。"
    release = json.loads(reader(API + "/releases/tags/" + tag, 512 * 1024))
    if release["tag_name"] != tag or release["draft"] is not False:
        raise ValueError("release has not been published")
    data = {}
    for name, (size, wanted) in expected.items():
        raw = reader(f"https://github.com/{REPO}/releases/download/{tag}/{name}", size)
        if len(raw) != size or hashlib.sha256(raw).hexdigest() != wanted:
            raise ValueError("download checksum mismatch: " + name)
        data[name] = raw
    validate(data["daily.tsv"])
    directory.mkdir(parents=True, exist_ok=True, mode=0o700)
    for name, raw in data.items():
        replace(directory / name, raw)
    sync_dir(cache)
    if revision == active:
        set_state(path, True, high, active, digest, previous, prior_hash)
    else:
        set_state(path, True, revision, revision, digest, active, current_hash)
        discard(cache, previous, prior_hash)
    return f"官方词库 r{revision} 已就绪。"


def system_version(directory):
    try:
        with (directory / "official/revision").open("rb") as file:
            raw = file.read(24)
        return int(raw) if re.fullmatch(rb"[1-9][0-9]{0,9}\n", raw) and int(raw) <= MAX_REV else 0
    except OSError:
        return 0


def main():
    import fcntl
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("action", choices=["enable", "check", "status", "disable", "rollback"])
    parser.add_argument("--manual", action="store_true", help="enable without a systemd user timer")
    args = parser.parse_args()
    if args.manual and args.action != "enable":
        parser.error("--manual requires enable")
    path = xdg("XDG_CONFIG_HOME", ".config") / "chengyin/dictionary-subscription/state"
    cache = xdg("XDG_CACHE_HOME", ".cache") / "chengyin/official"
    bundled = int("@CHENGYIN_BUNDLED_DICTIONARY_REVISION@")
    system = system_version(Path("@CMAKE_INSTALL_FULL_DATADIR@/chengyin"))
    if args.action == "status":
        enabled, high, active, _, previous, _ = state(path)
        print(f"订阅={'开启' if enabled else '关闭'}，内置 r{bundled}，独立包 r{system}，用户缓存 r{active}，上一版 r{previous}，已见 r{high}。")
        return
    if args.action == "check" and not path.exists():
        print("订阅已关闭。")
        return
    path.parent.mkdir(parents=True, exist_ok=True, mode=0o700)
    with (path.parent / "lock").open("a+b") as lock:
        fcntl.flock(lock, fcntl.LOCK_EX)
        def validate(raw):
            subprocess.run(["@CMAKE_INSTALL_FULL_LIBEXECDIR@/chengyin-dictionary-validate"], input=raw, check=True)
        if args.action == "disable":
            set_state(path, False)
        elif args.action == "rollback":
            print(rollback(path, cache, bundled, system, validate))
        elif args.action == "enable":
            _, high, active, digest, previous, prior_digest = state(path)
            if not args.manual:
                subprocess.run(["systemctl", "--user", "enable", "--now", TIMER], check=True)
            set_state(path, True, high, active, digest, previous, prior_digest)
        elif args.action == "check":
            print(update(path, cache, bundled, system, fetch, validate))
    if args.action == "disable":
        try:
            subprocess.run(["systemctl", "--user", "disable", "--now", TIMER], check=False, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        except FileNotFoundError:
            pass
        print("已关闭订阅，恢复由软件包管理。")
    if args.action == "enable" and not args.manual:
        subprocess.run(["systemctl", "--user", "--no-block", "start", SERVICE], check=True)


if __name__ == "__main__":
    try:
        main()
    except (OSError, ValueError, KeyError, TypeError, subprocess.SubprocessError) as error:
        sys.exit(f"官方词库更新失败，保留当前版本：{error}")
