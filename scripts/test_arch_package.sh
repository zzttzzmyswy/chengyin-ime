#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Build a local sync repository and upgrade in a disposable, unprivileged Docker
# container. The caller's /etc/pacman.conf, package database and home stay outside.
set -euo pipefail
export LC_ALL=C

if [[ ${1:-} != --container ]]; then
  if [[ $# != 2 ]]; then
    echo 'usage: test_arch_package.sh old-preview.pkg.tar.zst candidate.pkg.tar.zst' >&2
    exit 2
  fi
  old=$(realpath -e "$1")
  candidate=$(realpath -e "$2")
  exec docker run --rm --platform linux/amd64 \
    --mount "type=bind,src=$old,dst=/fixture/old.pkg.tar.zst,readonly" \
    --mount "type=bind,src=$candidate,dst=/fixture/candidate.pkg.tar.zst,readonly" \
    --mount "type=bind,src=$(realpath "$0"),dst=/fixture/test.sh,readonly" \
    archlinux:base-devel bash /fixture/test.sh --container
fi
[[ -f /.dockerenv && -r /fixture/old.pkg.tar.zst && -r /fixture/candidate.pkg.tar.zst ]]
# Arch's minimized Docker image normally skips documentation at extraction. Use
# its resolved repositories, keys and policies, but install the complete payload
# in this disposable test so -Qkk and the README ownership assertion are meaningful.
fixture_config=/tmp/chengyin-pacman.conf
pacman-conf | sed -E '/^[[:space:]]*NoExtract[[:space:]]*=/d' > "$fixture_config"
pacman() { command pacman --config "$fixture_config" "$@"; }
old=/fixture/old.pkg.tar.zst
candidate=/fixture/candidate.pkg.tar.zst
name=fcitx5-chengyin
old_version=$(pacman -Qp "$old" | cut -d' ' -f2)
version=$(pacman -Qp "$candidate" | cut -d' ' -f2)
[[ $(pacman -Qp "$old") == "$name $old_version" ]]
[[ $(pacman -Qp "$candidate") == "$name $version" ]]
[[ $(vercmp "$version" "$old_version") == 1 ]]

# The two packages are built locally from checked immutable inputs. SigLevel
# is relaxed only for this file:// repository. Standard Arch mirrors still use
# the system verification policy, and pacman resolves normal runtime dependencies.
pacman -Syu --noconfirm
repository=/var/tmp/chengyin-repository
mkdir -p "$repository"
printf '\n[chengyin-fixture]\nSigLevel = Never\nServer = file://%s\n' "$repository" >> "$fixture_config"
publish() {
  local package=$1 version=$2
  local artifact="$repository/$name-$version-x86_64.pkg.tar.zst"
  cp "$package" "$artifact"
  repo-add "$repository/chengyin-fixture.db.tar.gz" "$artifact"
  # Old and new databases can share a one-second mtime on a fast runner.
  pacman -Syy --noconfirm
}

home=/home/chengyin-fixture
config="$home/.config/fcitx5/conf/chengyin.conf"
mkdir -p "$(dirname "$config")"
printf 'DictionaryPath=%s/private.tsv\n' "$home" > "$config"
printf "ni'hao\t私有词\t9\n" > "$home/private.tsv"
sha256sum "$config" "$home/private.tsv" > /tmp/private.sha256
dict=/usr/share/chengyin/daily.tsv
publish "$old" "$old_version"
pacman -S --noconfirm "$name"
[[ $(pacman -Q "$name") == "$name $old_version" ]]
bsdtar -xOf "$old" "${dict#/}" | cmp - "$dict"
old_hash=$(sha256sum "$dict")

publish "$candidate" "$version"
# No package argument: ALPM must select the candidate by repository version.
pacman -Su --noconfirm
[[ $(pacman -Q "$name") == "$name $version" ]]
bsdtar -xOf "$candidate" "${dict#/}" | cmp - "$dict"
[[ $(sha256sum "$dict") != "$old_hash" ]]
grep -Fx $'wei\x27xin\t微信\t288' "$dict"
pacman -Qkk "$name"
for path in /usr/lib/fcitx5/chengyin.so /usr/share/fcitx5/addon/chengyin.conf \
            /usr/share/fcitx5/inputmethod/chengyin.conf /usr/share/doc/"$name"/README.arch \
            /usr/share/chengyin/daily.mswydict /usr/bin/chengyin-dictionary \
            /usr/bin/chengyin-sync \
            /usr/libexec/chengyin-dictionary-validate /usr/lib/systemd/user/chengyin-dictionary-update.timer \
            /usr/lib/systemd/user/chengyin-dictionary-update.service /usr/share/chengyin/licenses/LICENSE.rime-pinyin-simp; do
  [[ -f $path && $(pacman -Qoq "$path") == "$name" ]]
done
# The sync entry point ships with the package, is executable, and links the Secret Service: a
# package that installed the file but not its library would fail only when a user first saved a
# password, which is exactly the kind of breakage this test exists to catch.
[[ -x /usr/bin/chengyin-sync ]]
ldd /usr/bin/chengyin-sync | grep -q 'libsecret-1\.so'
ldd /usr/lib/fcitx5/chengyin.so | grep -q 'libsecret-1\.so'
# Its own help must run on a bare system: no keyring, no configuration, no network. The usage exit
# status is 2 by design, so it is captured rather than allowed to fail the pipeline under `pipefail`.
usage=$(/usr/bin/chengyin-sync 2>&1) && usage_status=0 || usage_status=$?
[[ $usage_status -eq 2 ]]
grep -q '密码' <<<"$usage"
[[ ! -e /usr/bin/chengyin-sync.tmp ]]
export XDG_CONFIG_HOME="$home/.config" XDG_CACHE_HOME="$home/.cache"
cli=/usr/bin/chengyin-dictionary
"$cli" check
[[ ! -e "$XDG_CONFIG_HOME/chengyin/dictionary-subscription" ]]
"$cli" enable --manual
"$cli" status
"$cli" rollback
PATH=/nonexistent "$cli" disable
"$cli" check
[[ ! -e "$XDG_CACHE_HOME/chengyin/official" ]]
grep -Fx '0 0 0 -' "$XDG_CONFIG_HOME/chengyin/dictionary-subscription/state"
sha256sum --check /tmp/private.sha256

pacman -S --noconfirm "$name"
sha256sum --check /tmp/private.sha256
pacman -R --noconfirm "$name"
[[ ! -e $dict && ! -e /usr/lib/fcitx5/chengyin.so ]]
sha256sum --check /tmp/private.sha256
echo "PASS: isolated Arch sync repository $old_version -> $version via pacman -Su"
