#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
set -euo pipefail
distribution=$(realpath "${1:?supply the verified distribution directory}")
docker run --rm -v "$distribution:/release" archlinux:base-devel bash -euo pipefail -c '
  useradd --create-home builder
  cd /home/builder
  bsdtar xf /release/*-PKGBUILD.tar
  cp /release/{daily.tsv,dictionary-notices.txt} .
  chown builder:builder PKGBUILD daily.tsv dictionary-notices.txt
  runuser -u builder -- makepkg --cleanbuild --noconfirm
  packages=(chengyin-dictionary-*-any.pkg.tar.zst)
  test "${#packages[@]}" = 1
  package=${packages[0]}
  sed -E "/^[[:space:]]*NoExtract[[:space:]]*=/d" /etc/pacman.conf > /tmp/chengyin-pacman.conf
  pacman --config /tmp/chengyin-pacman.conf -U --noconfirm "$package"
  cmp /release/daily.tsv /usr/share/chengyin/official/daily.tsv
  cmp /release/dictionary-notices.txt /usr/share/licenses/chengyin-dictionary/NOTICE
  test "$(cat /usr/share/chengyin/official/revision)" = "$(pacman -Q chengyin-dictionary | cut -d" " -f2 | cut -d- -f1)"
  cp "$package" /release/
  pacman -R --noconfirm chengyin-dictionary
  test ! -e /usr/share/chengyin/official/daily.tsv
'
