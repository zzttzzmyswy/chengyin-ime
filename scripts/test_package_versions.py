#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Check the ordering of versions actually generated for Debian previews."""
import subprocess

from version import Version, load


def older(left, right):
    subprocess.run(["dpkg", "--compare-versions", left, "lt", right], check=True)


if __name__ == "__main__":
    current = load()
    assert current.deb_version == f"{current.version}-2~preview{current.preview}"
    older(f"{current.version}-1", current.deb_version)
    older(Version(current.version, 9).deb_version, Version(current.version, 10).deb_version)
    older(current.deb_version, Version(current.version, current.preview + 1).deb_version)
    older(current.deb_version, f"{current.version}-2")
    print(f"Debian lifecycle ordering OK: {current.version}-1 < {current.deb_version} < {current.version}-2")
