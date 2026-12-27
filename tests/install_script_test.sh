#!/usr/bin/env bash
# Runs site/install.sh against a fake fork nightly release signed with a throwaway key.
set -euo pipefail

root=$(cd "${1:-$(dirname "$0")/..}" && pwd)
script=$root/site/install.sh
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

fail() {
  echo "FAIL: $*" >&2
  exit 1
}

bash -n "$script"
# The key in the script has to be the one this fork releases are signed with.
grep -Fq "$(sed -n 2p "$root/packaging/release/nightcap-release.pub")" "$script" ||
  fail "install.sh does not carry the release key"
grep -Fq 'randomstuffhere1/nightcap-enhanced' "$script" ||
  fail "install.sh does not target this fork"
if grep -Fq 'CoderDayton/nightcap' "$script"; then
  fail "install.sh still points at upstream"
fi

openssl genpkey -algorithm ed25519 -out "$tmp/key" 2>/dev/null
openssl pkey -in "$tmp/key" -pubout -out "$tmp/pub" 2>/dev/null

dir=$tmp/releases/download/nightly
mkdir -p "$dir" "$tmp/bin"
assets=(Nightcap-x86_64.AppImage nightcap-nightly-x86_64.pkg.tar.zst
  nightcap-nightly_amd64.deb nightcap-nightly_arm64.deb
  nightcap-nightly-fc44-x86_64.rpm nightcap-nightly-fc44-aarch64.rpm
  nightcap-nightly-fc45-x86_64.rpm nightcap-nightly-fc45-aarch64.rpm)
for asset in "${assets[@]}"; do
  printf '#!/bin/sh\n' >"$dir/$asset"
done
printf 'ID=debian\nPRETTY_NAME=Test\n' >"$tmp/os-release"
# Keeps the host's flatpak and architecture out of the run.
# shellcheck disable=SC2016
printf '#!/bin/sh\necho "${FAKE_ARCH:-x86_64}"\n' >"$tmp/bin/uname"
printf '#!/bin/sh\nexit 1\n' >"$tmp/bin/flatpak"
chmod +x "$tmp/bin/uname" "$tmp/bin/flatpak"

write_api() {
  printf '{"tag_name":"nightly","draft":false,"prerelease":true,"body":"<!-- nightcap nightly.%s -->\\n\\nAutomated build.\\n"}\n' \
    "$1" >"$tmp/release.json"
}

# sign BUILD: writes the sums and their signature the way packages.yml does.
sign() {
  (cd "$dir" && sha256sum "${assets[@]}" >SHA256SUMS)
  { printf 'nightcap nightly.%s\n' "$1" && cat "$dir/SHA256SUMS"; } >"$tmp/signed"
  openssl pkeyutl -sign -inkey "$tmp/key" -rawin -in "$tmp/signed" -out "$dir/SHA256SUMS.sig"
  write_api "$1"
}

install_it() {
  rm -rf "${tmp:?}/home"
  mkdir -p "$tmp/home"
  env -u XDG_CONFIG_HOME -u XDG_DATA_HOME -u XDG_STATE_HOME -u XDG_CACHE_HOME \
    HOME="$tmp/home" PATH="$tmp/bin:$PATH" \
    NIGHTCAP_INSTALL_RELEASES="file://$dir" \
    NIGHTCAP_INSTALL_RELEASE_API="file://$tmp/release.json" \
    NIGHTCAP_INSTALL_OS_RELEASE="$tmp/os-release" NIGHTCAP_INSTALL_OSTREE="$tmp/none" \
    NIGHTCAP_INSTALL_PUBLIC_KEY="$(cat "$tmp/pub")" \
    bash "$script" --yes "$@" >"$tmp/out" 2>&1
}

installed=$tmp/home/Applications/Nightcap.AppImage

sign 1
install_it --method appimage || fail "a signed nightly did not install: $(cat "$tmp/out")"
[[ -x $installed && -L $tmp/home/.local/bin/nightcap ]] || fail "AppImage or link missing"
grep -q 'Nightcap nightly.1' "$tmp/out" || fail "wrong nightly build: $(cat "$tmp/out")"

mkdir -p "$tmp/home/.config/mocktail"
env -u XDG_CONFIG_HOME -u XDG_DATA_HOME HOME="$tmp/home" PATH="$tmp/bin:$PATH" \
  bash "$script" --uninstall --yes >"$tmp/out" 2>&1 || fail "uninstall failed: $(cat "$tmp/out")"
[[ ! -e $installed && -d $tmp/home/.config/mocktail ]] || fail "uninstall kept the app or lost the settings"

printf '#!/bin/sh\n' >"$dir/Nightcap-x86_64.AppImage"
sign 1
echo changed >>"$dir/Nightcap-x86_64.AppImage"
install_it --method appimage && fail "a file that does not match the sums installed"
[[ ! -e $installed ]] || fail "a bad file was left installed"

printf '#!/bin/sh\n' >"$dir/Nightcap-x86_64.AppImage"
sign 2
write_api 1
install_it --method appimage && fail "another nightly's signature was accepted"
grep -q 'not signed by the Nightcap release key' "$tmp/out" || fail "wrong error: $(cat "$tmp/out")"

sign 1
install_it --method deb && fail "a .deb was accepted on a system it does not fit"

# A nightly build can be pinned, and Debian on aarch64 has no package.
install_it --dry-run --method source && fail "source was offered where packages exist"
FAKE_ARCH=aarch64 install_it --dry-run || fail "no source build on aarch64: $(cat "$tmp/out")"
grep -q -- '--branch nightly' "$tmp/out" || fail "source build does not clone the nightly tag"
grep -q 'randomstuffhere1/nightcap-enhanced.git' "$tmp/out" || fail "source build does not clone this fork"
FAKE_ARCH=aarch64 install_it --dry-run --method appimage && fail "an x86_64 package was accepted on aarch64"

# A pinned build uses that build number when checking the signature.
install_it --dry-run --method appimage --version nightly.1 ||
  fail "a pinned nightly was rejected: $(cat "$tmp/out")"
install_it --dry-run --method appimage --version 1.2.3 && fail "a non-nightly version was accepted"

echo "install script: ok"
