#!/usr/bin/env bash
# Fetch the standalone Arch client and its missing dependencies without modifying the system.
set -euo pipefail
cd "$(dirname "$0")/.."
if command -v foot >/dev/null; then exit 0; fi
cache=$(mktemp -d)
trap 'rm -rf "$cache"' EXIT
mkdir -p .runtime
packages=$(pacman -Sp --print-format '%n %l %h' foot)
while read -r name url sha; do
    case "$name" in
        foot|fcft|resvg) ;;
        *) echo "Install missing dependency $name with pacman first" >&2; exit 1 ;;
    esac
    curl -fLsS --max-time 45 "$url" -o "$cache/$name" ||
        curl -fLsS --max-time 45 "https://geo.mirror.pkgbuild.com/extra/os/x86_64/${url##*/}" -o "$cache/$name"
    echo "$sha  $cache/$name" | sha256sum -c -
    bsdtar -xf "$cache/$name" -C .runtime usr/
done <<< "$packages"
LD_LIBRARY_PATH="$PWD/.runtime/usr/lib" .runtime/usr/bin/foot --version
