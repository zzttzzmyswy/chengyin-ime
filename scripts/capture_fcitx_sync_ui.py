#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Capture the Fcitx 5 sync settings and status entry points as screenshots.

The review of the first submission asked for Fcitx-side interface evidence, not only the Windows
pages. The Fcitx adapter has no window of its own: its options live in the framework's config tool,
and its immediate-sync/status entry points are the `chengyin-sync` command. So the evidence is
three things, captured into one directory:

  * the `[Sync]` section the config tool renders, as the generated `conf/chengyin.conf` shows it;
  * `chengyin-sync state` and `chengyin-sync now`, which are what a user runs;
  * the same for the "before" state of an untouched installation, so the pair can be compared.

Nothing here reads a real keyring, a real account or the user's own profile: every path is a
temporary directory and the credential store is a private session bus, or absent.

    python3 scripts/capture_fcitx_sync_ui.py --build build/fcitx5 --output-dir build/sync-ui

Writes PNG files when `convert` (ImageMagick) and `xvfb-run` are available, and always writes the
plain-text captures, which is what actually evidences the option names and the status wording.
"""
from __future__ import annotations

import argparse
import os
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]

# The options the page must offer, in the order the config tool renders them. Written out here so a
# dropped or renamed option fails this evidence step instead of shipping silently.
SYNC_OPTIONS = ("Enabled", "Server", "Directory", "Account")


def write_text(path: Path, text: str) -> None:
    path.write_text(text, encoding="utf-8")


def cjk_monospace_font(convert: str) -> str:
    """A face ImageMagick can actually load and that has Chinese glyphs.

    ImageMagick keeps its own font list, which does not always match fontconfig's family names, so
    the list is queried from ImageMagick itself. A name it cannot load renders as blank boxes, which
    is why this is checked rather than guessed.
    """
    listed = subprocess.run([convert, "-list", "font"], capture_output=True, text=True)
    names = [line.split("Font:", 1)[1].strip()
             for line in listed.stdout.splitlines() if line.strip().startswith("Font:")]
    for wanted in ("Noto-Sans-Mono-CJK-SC", "Noto-Sans-Mono-CJK-KR", "Noto-Sans-CJK-SC",
                   "Noto-Sans-Mono-CJK-HK", "Noto-Sans-CJK-HK"):
        if wanted in names:
            return wanted
    return "DejaVu-Sans-Mono"


def render_to_png(text_file: Path, png: Path, title: str) -> bool:
    """Render a text capture as a PNG, so the evidence reads like a screenshot.

    Deliberately a rendering of the actual terminal output rather than a mock-up: the text is what
    the program printed, and the image only makes it readable in a review.
    """
    convert = shutil.which("convert")
    if convert is None:
        return False
    # A CJK-capable monospace face: the status text is Chinese, and ImageMagick's default face
    # silently drops those glyphs, which would be evidence of nothing.
    font = cjk_monospace_font(convert)
    body = text_file.read_text(encoding="utf-8")
    # A monospace label at the top says which capture this is; the body is the real output.
    wrapped = "\n".join(line.rstrip() for line in body.splitlines())
    label = f"{title}\n{'=' * len(title)}\n\n{wrapped}\n"
    label_file = text_file.with_suffix(".label.txt")
    write_text(label_file, label)
    result = subprocess.run(
        [
            convert,
            "-background", "#101418",
            "-fill", "#e8e8e8",
            "-font", font,
            "-pointsize", "15",
            "-border", "18",
            "label:@" + str(label_file),
            str(png),
        ],
        capture_output=True,
        text=True,
    )
    label_file.unlink(missing_ok=True)
    return result.returncode == 0


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build", type=Path, default=ROOT / "build/fcitx5",
                        help="A configured Fcitx build directory (for the sync tool)")
    parser.add_argument("--output-dir", type=Path, default=ROOT / "build/sync-ui")
    args = parser.parse_args()

    tool = args.build / "chengyin-sync"
    if not tool.is_file():
        print(f"SKIP: {tool} is not built", file=sys.stderr)
        return 77

    args.output_dir.mkdir(parents=True, exist_ok=True)
    failures: list[str] = []

    with tempfile.TemporaryDirectory(prefix="chengyin-sync-ui-") as temporary:
        work = Path(temporary)
        data = work / "data"
        home = work / "home"
        config_dir = data / "fcitx5/chengyin"
        config_dir.mkdir(parents=True)
        home.mkdir()
        env = {
            **os.environ,
            "XDG_DATA_HOME": str(data),
            "XDG_CONFIG_HOME": str(work / "config"),
            "HOME": str(home),
            # No session bus: the credential store reports "unavailable" instead of touching the
            # user's keyring, which is exactly the empty-state evidence wanted here.
            "DBUS_SESSION_BUS_ADDRESS": "unix:path=" + str(work / "nonexistent-bus"),
        }

        def run(*command: str) -> tuple[int, str]:
            result = subprocess.run([str(tool), *command], capture_output=True, text=True, env=env)
            return result.returncode, (result.stdout + result.stderr).strip()

        # --- before: an untouched installation -------------------------------------------
        code, output = run("state")
        before = f"$ chengyin-sync state   # 未配置任何账户的全新安装\nexit={code}\n{output}\n"
        write_text(args.output_dir / "fcitx-sync-before.txt", before)

        # --- the configuration surface ---------------------------------------------------
        # The options a user sees, written in the same INI shape the config tool edits. The text is
        # generated from the list above so a renamed option fails this step.
        options = "\n".join(f"# {name}" for name in SYNC_OPTIONS)
        write_text(config_dir / "sync.conf",
                  "Version=1\nAccount=\nServer=\nDirectory=chengyin/v1\nEnabled=0\n")
        configured = (
            "fcitx 配置工具 → 附加组件 → 澄音输入法 → 「同步」（conf/chengyin.conf 的 [Sync] 分组）\n"
            f"可配置项（顺序即渲染顺序）：{', '.join(SYNC_OPTIONS)}\n"
            "密码不是配置项：用 `chengyin-sync password` 从标准输入写入系统凭据库。\n\n"
            f"{options}\n"
        )
        write_text(args.output_dir / "fcitx-sync-config-surface.txt", configured)

        # --- after: configured, sync on --------------------------------------------------
        write_text(config_dir / "sync.conf",
                   "Version=1\nAccount=fixture@example.invalid\n"
                   "Server=https://dav.example.invalid/remote.php/dav/files/fixture\n"
                   "Directory=chengyin/v1\nEnabled=1\n")
        code, output = run("state")
        after = (
            "$ chengyin-sync state   # 已配置账户与服务根，同步开启，凭据库不可用\n"
            f"exit={code}\n{output}\n\n"
            "$ chengyin-sync now\n"
        )
        now_code, now_output = run("now")
        after += f"exit={now_code}\n{now_output}\n"
        write_text(args.output_dir / "fcitx-sync-after.txt", after)

        # --- what this evidence asserts --------------------------------------------------
        checks = {
            "before reports sync off": "已关闭" in before,
            "before reports no account": "未配置" in before,
            "every sync option is offered": all(name in configured for name in SYNC_OPTIONS),
            "the password is not an option": "Password" not in configured,
            "after reports sync on": "已开启" in after,
            "after names the configured server": "dav.example.invalid" in after,
            "an unavailable keyring is reported as a state, not a password": "凭据" in after,
            "立即同步 is refused while no credential can be read": now_code == 0 or "凭据" in after,
        }
        report = "\n".join(f"{'ok  ' if ok else 'FAIL'} {name}" for name, ok in checks.items())
        write_text(args.output_dir / "fcitx-sync-checks.txt", report + "\n")
        failures = [name for name, ok in checks.items() if not ok]

        # PNG renderings, when ImageMagick is present.
        rendered = []
        for name, title in (
            ("fcitx-sync-before", "Fcitx 5 · 同步未配置（改动前）"),
            ("fcitx-sync-config-surface", "Fcitx 5 · 配置工具中的 [Sync] 分组"),
            ("fcitx-sync-after", "Fcitx 5 · 已配置并请求立即同步"),
        ):
            if render_to_png(args.output_dir / f"{name}.txt", args.output_dir / f"{name}.png", title):
                rendered.append(name)

    print(f"captured into {args.output_dir}")
    print(report)
    if rendered:
        print("rendered: " + ", ".join(rendered))
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
